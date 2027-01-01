// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_tru64_attr.c -- property lists of domains written by Tru64 UNIX, as
 * extended attributes
 */

#include "advfs_tru64.h"
#include <linux/unaligned.h>
#include <linux/xattr.h>

/*
 * Tru64 has a list of properties for a file: names with values, ACLs too. An
 * entry is a head record, and data records in the mcells behind it if it does
 * not fit into one. First the name, then the value, each with padding to 8
 * bytes. Here an entry NAME is the extended attribute user.NAME, so programs
 * that copy files take it along.
 */
struct t64_pl {
	struct super_block *sb;
	struct t64_mcell *mc;
	struct t64_mcell_at at, prev;	/* mc, and the one before it */
	u32 next_vd, next_mcid;
	struct t64_tag tag, set_tag;	/* of the file */
	u32 cells;			/* read so far */
	size_t off;			/* of the next record in mc */
	const u8 *data;			/* what is left of the entry in mc */
	size_t left;
	/* The entry */
	struct t64_mcell_at head, head_prev;
	size_t head_off, head_len;	/* the record, with its header */
	u32 head_cell;			/* the value of cells there */
	u32 num;
	u64 user_flags;			/* they mean nothing here */
	bool large;			/* has mcells for itself */
	u32 namelen, valuelen;		/* the name has a NUL */
	char name[ALIGN(T64_PL_NAME_MAX + 1, 8)];
};

/* The names of the system begin like this, those for ACLs too: DEC_ACL_ACC */
static bool t64_pl_is_system(const char *name)
{
	return str_has_prefix(name, "DEC_");
}

/* Is this mcell of the file with these tags? */
static bool t64_pl_is_own(const struct t64_mcell *mc, const struct t64_tag *tag,
    const struct t64_tag *set_tag)
{
	return !memcmp(&mc->tag, tag, sizeof(*tag)) &&
	    !memcmp(&mc->set_tag, set_tag, sizeof(*set_tag));
}

/* The next record of this type, -ENODATA if there is none */
static const void *t64_pl_rec(struct t64_pl *pl, u8 type, size_t min,
    size_t *len)
{
	for (;;) {
		struct t64_mcell *mc = pl->mc;
		int err;

		while (pl->cells &&
		    pl->off + sizeof(struct t64_rec_hdr) <= sizeof(mc->rec)) {
			const struct t64_rec_hdr *rh =
			    (const void *)&mc->rec[pl->off];
			size_t n = le16_to_cpu(rh->bcnt);

			if (rh->type == T64_BSR_NIL)
				break;
			/* A record for a whole page of mcells was possible
			 * before version 4.0 of the system. */
			if (n < sizeof(*rh) || pl->off + n > sizeof(mc->rec))
				return ERR_PTR(-EUCLEAN);
			pl->off += ALIGN(n, 4);
			if (rh->type != type)
				continue;
			if (n - sizeof(*rh) < min)
				return ERR_PTR(-EUCLEAN);
			*len = n - sizeof(*rh);
			return rh + 1;
		}
		if (!pl->next_vd)
			return ERR_PTR(-ENODATA);
		if (fatal_signal_pending(current))
			return ERR_PTR(-EINTR);
		cond_resched();
		if (pl->cells == T64_MAX_CHAIN)
			return ERR_PTR(-EUCLEAN);
		err = t64_read_mcell(pl->sb, false, pl->next_vd,
		    pl->next_mcid, mc);
		if (err)
			return ERR_PTR(err);
		pl->prev = pl->at;
		pl->at.vd = pl->next_vd;
		pl->at.mcid = pl->next_mcid;
		if (!pl->cells++) {
			pl->tag = mc->tag;
			pl->set_tag = mc->set_tag;
		} else if (!t64_pl_is_own(mc, &pl->tag, &pl->set_tag)) {
			return ERR_PTR(-EUCLEAN);
		}
		pl->off = 0;
		pl->next_vd = le16_to_cpu(mc->next_vd);
		pl->next_mcid = le32_to_cpu(mc->next_mcid);
	}
}

/* The next bytes of the entry. Without @buf only go behind them. */
static int t64_pl_copy(struct t64_pl *pl, void *buf, size_t len)
{
	size_t num = T64_SB(pl->sb)->version >= T64_PL_NUM_VERSION ?
	    2 * sizeof(__le32) : 0;

	while (len) {
		size_t n;

		if (!pl->left) {
			const u8 *rec = t64_pl_rec(pl, T64_BSR_PROPLIST_DATA,
			    num + 1, &n);

			if (IS_ERR(rec))
				return PTR_ERR(rec) == -ENODATA ? -EUCLEAN :
				    PTR_ERR(rec);
			pl->data = rec + num;
			pl->left = n - num;
		}
		n = min(len, pl->left);
		if (buf) {
			memcpy(buf, pl->data, n);
			buf += n;
		}
		len -= n;
		pl->data += n;
		pl->left -= n;
	}
	return 0;
}

/* Go to the next entry and read its name. -ENODATA behind the last one. */
static int t64_pl_next(struct t64_pl *pl)
{
	bool num = T64_SB(pl->sb)->version >= T64_PL_NUM_VERSION;
	/* Flags, in version 4 two words that do not matter, two lengths */
	size_t len, head = num ? 24 : 16;
	const u8 *rec;
	int err;

	if (t64_is_shutdown(pl->sb))
		return -EIO;
	do {
		rec = t64_pl_rec(pl, T64_BSR_PROPLIST_HEAD, head, &len);
		if (IS_ERR(rec))
			return PTR_ERR(rec);
	} while (get_unaligned_le64(rec) & T64_PL_DELETED);
	pl->head = pl->at;
	pl->head_prev = pl->prev;
	pl->head_cell = pl->cells;
	pl->head_off = rec - sizeof(struct t64_rec_hdr) - pl->mc->rec;
	pl->head_len = len + sizeof(struct t64_rec_hdr);
	pl->large = get_unaligned_le64(rec) & T64_PL_LARGE;
	pl->user_flags = get_unaligned_le64(rec) & ~T64_PL_RESERVED;
	pl->num = num ? get_unaligned_le32(rec + 8) : 0;
	pl->namelen = get_unaligned_le32(rec + head - 8);
	pl->valuelen = get_unaligned_le32(rec + head - 4);
	if (!pl->namelen || pl->namelen > T64_PL_NAME_MAX + 1 ||
	    pl->valuelen > XATTR_SIZE_MAX)
		return -EUCLEAN;
	pl->data = rec + head;
	pl->left = len - head;
	err = t64_pl_copy(pl, pl->name, ALIGN(pl->namelen, 8));
	pl->name[pl->namelen - 1] = '\0';
	return err;
}

static struct t64_pl *t64_pl_open(struct inode *inode)
{
	struct t64_pl *pl = kzalloc(sizeof(*pl), GFP_KERNEL);

	if (!pl)
		return NULL;
	pl->mc = kmalloc(sizeof(*pl->mc), GFP_KERNEL);
	if (!pl->mc) {
		kfree(pl);
		return NULL;
	}
	pl->sb = inode->i_sb;
	pl->next_vd = T64_I(inode)->vd;
	pl->next_mcid = T64_I(inode)->mcid;
	return pl;
}

static void t64_pl_close(struct t64_pl *pl)
{
	kfree(pl->mc);
	kfree(pl);
}

/* Go to the entry with this name. -ENODATA if there is none. */
static int t64_pl_find(struct t64_pl *pl, const char *name)
{
	int err;

	do {
		err = t64_pl_next(pl);
	} while (!err && strcmp(pl->name, name));
	return err;
}

static void t64_pl_damaged(const struct inode *inode)
{
	advfs_err(inode->i_sb, "file %lu: damaged property list\n",
	    (unsigned long)inode->i_ino);
}

static int t64_xattr_get(const struct xattr_handler *handler,
    struct dentry *dentry, struct inode *inode, const char *name,
    void *buffer, size_t size)
{
	struct t64_pl *pl = t64_pl_open(inode);
	int err;

	if (!pl)
		return -ENOMEM;
	down_read(&T64_I(inode)->attr_sem);
	err = t64_pl_find(pl, name);
	if (!err && buffer) {
		if (pl->valuelen > size)
			err = -ERANGE;
		else
			err = t64_pl_copy(pl, buffer, pl->valuelen);
	}
	up_read(&T64_I(inode)->attr_sem);
	if (!err)
		err = pl->valuelen;
	else if (err == -EUCLEAN)
		t64_pl_damaged(inode);
	t64_pl_close(pl);
	return err;
}

/* ------------------------------------------------------------------ */
/* Changes                                                            */
/* ------------------------------------------------------------------ */

#define PL_HEAD		24U		/* bytes before the name */
#define PL_NUM		8U		/* bytes before the data in a data record */
#define PL_CELL		(T64_REC_BYTES - 2 * sizeof(struct t64_rec_hdr))
#define PL_MAX_SMALL	(PL_CELL / 2)
#define PL_MAX_ENTRY	(256 + 1292)	/* name and value, as in Tru64 */
#define PL_ENTRY_CELLS	(1 + DIV_ROUND_UP(PL_MAX_ENTRY - (PL_CELL - PL_HEAD), \
			    PL_CELL - PL_NUM))
#define PL_MAX_CELLS	1024U		/* of a file that gets another entry */

/* The mcells of the new and of the old entry, those before them, that with the
 * stat data, and the page with the list of free mcells */
#define PL_CHANGES	(2 * PL_ENTRY_CELLS + 4)

/* What a change of one entry does */
struct t64_pl_change {
	struct inode *inode;
	/* The old entry, without vd if there is none */
	struct t64_mcell_at old, old_prev;
	size_t old_off, old_len;	/* the head record */
	u32 old_cells;			/* that it has for itself, or 0 */
	/* The new one */
	const u8 *body;			/* name and value, NULL without one */
	size_t len;
	u32 namelen, valuelen;
	u32 num;
	u64 user_flags;			/* those of the old one stay */
	bool large;
	struct t64_mcell_at spot;	/* for a small one, or without vd */
	size_t spot_off;
	bool spot_new;			/* there is no record yet */
};

static struct t64_rec_hdr *t64_pl_at(struct t64_mcell *mc, size_t off)
{
	return (struct t64_rec_hdr *)&mc->rec[off];
}

/* Length of the head record of the new entry, with the header */
static size_t t64_pl_head_len(const struct t64_pl_change *c)
{
	return sizeof(struct t64_rec_hdr) +
	    (c->large ? PL_CELL : PL_HEAD + c->len);
}

/* Find the old entry */
static int t64_pl_find_old(struct t64_pl_change *c, const char *name)
{
	struct t64_pl *pl = t64_pl_open(c->inode);
	u32 first;
	int err;

	if (!pl)
		return -ENOMEM;
	err = t64_pl_find(pl, name);
	if (err)
		goto out;
	c->old = pl->head;
	c->old_prev = pl->head_prev;
	c->old_off = pl->head_off;
	c->old_len = pl->head_len;
	c->num = pl->num;
	c->user_flags = pl->user_flags;
	if (!pl->large)
		goto out;
	/* To the last record */
	first = pl->head_cell;
	err = t64_pl_copy(pl, NULL, ALIGN(pl->valuelen, 8));
	c->old_cells = pl->cells - first + 1;
	if (!err && (c->old_off || !c->old_prev.vd ||
	    c->old_cells > PL_ENTRY_CELLS))
		err = -EUCLEAN;
out:
	t64_pl_close(pl);
	return err == -ENODATA ? 0 : err;
}

/* Find a place for a small entry, and a number if there is none yet */
static int t64_pl_find_spot(struct t64_pl_change *c)
{
	struct super_block *sb = c->inode->i_sb;
	const size_t want = t64_pl_head_len(c);
	struct t64_mcell_at at = {
		.vd = T64_I(c->inode)->vd, .mcid = T64_I(c->inode)->mcid,
	};
	struct t64_mcell *mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	struct t64_tag tag = {}, set_tag = {};
	u32 cells = 0, most = 0;
	int err = 0;

	if (!mc)
		return -ENOMEM;
	while (at.vd) {
		size_t off = 0;
		bool own = false;	/* of a large entry */

		err = -ENOSPC;
		if (cells + PL_ENTRY_CELLS > PL_MAX_CELLS)
			break;
		err = t64_read_mcell(sb, false, at.vd, at.mcid, mc);
		if (err)
			break;
		if (!cells++) {
			tag = mc->tag;
			set_tag = mc->set_tag;
		} else if (!t64_pl_is_own(mc, &tag, &set_tag)) {
			err = -EUCLEAN;
		}
		while (!err && off + sizeof(struct t64_rec_hdr) <=
		    sizeof(mc->rec)) {
			const struct t64_rec_hdr *rh = t64_pl_at(mc, off);
			size_t n = le16_to_cpu(rh->bcnt);
			const u8 *rec = (const u8 *)(rh + 1);

			if (rh->type == T64_BSR_NIL)
				break;
			if (n < sizeof(*rh) || off + n > sizeof(mc->rec) ||
			    (rh->type == T64_BSR_PROPLIST_HEAD &&
			    n < sizeof(*rh) + PL_HEAD)) {
				err = -EUCLEAN;
				break;
			}
			own |= rh->type == T64_BSR_PROPLIST_DATA;
			if (rh->type == T64_BSR_PROPLIST_HEAD) {
				own |= get_unaligned_le64(rec) & T64_PL_LARGE;
				most = max(most, get_unaligned_le32(rec + 8));
				/* As in Tru64, only one of the same size */
				if ((get_unaligned_le64(rec) &
				    T64_PL_DELETED) && !c->large &&
				    n == want && (!c->spot.vd || c->spot_new)) {
					c->spot = at;
					c->spot_off = off;
					c->spot_new = false;
				}
			}
			off += ALIGN(n, 4);
		}
		if (err)
			break;
		if (!c->large && !own && !c->spot.vd && off + want +
		    sizeof(struct t64_rec_hdr) <= sizeof(mc->rec)) {
			c->spot = at;
			c->spot_off = off;
			c->spot_new = true;
		}
		at.vd = le16_to_cpu(mc->next_vd);
		at.mcid = le32_to_cpu(mc->next_mcid);
	}
	kfree(mc);
	if (!err && !c->old.vd) {
		c->num = most + 1;
		if (!c->num)
			err = -ENOSPC;
	}
	return err;
}

static void t64_pl_put_nil(struct t64_mcell *mc, size_t off)
{
	struct t64_rec_hdr *rh = t64_pl_at(mc, off);

	memset(rh, 0, sizeof(*rh));
	/* As in an empty mcell */
	rh->bcnt = cpu_to_le16(sizeof(*rh));
}

/* Write the head record. Returns how much of the entry is in it. */
static size_t t64_pl_put_head(const struct t64_pl_change *c,
    struct t64_mcell *mc, size_t off)
{
	const size_t len = t64_pl_head_len(c);
	struct t64_rec_hdr *rh = t64_pl_at(mc, off);
	size_t n = min(c->len, len - sizeof(*rh) - PL_HEAD);
	u8 *rec = (u8 *)(rh + 1);

	rh->bcnt = cpu_to_le16(len);
	rh->type = T64_BSR_PROPLIST_HEAD;
	rh->version = 0;
	put_unaligned_le64(c->user_flags | (c->large ? T64_PL_LARGE : 0), rec);
	put_unaligned_le32(c->num, rec + 8);
	put_unaligned_le32(0, rec + 12);
	put_unaligned_le32(c->namelen, rec + 16);
	put_unaligned_le32(c->valuelen, rec + 20);
	memcpy(rec + PL_HEAD, c->body, n);
	memset(rec + PL_HEAD + n, 0, len - sizeof(*rh) - PL_HEAD - n);
	return n;
}

/* Put a new mcell behind this one, which becomes the new one */
static struct t64_mcell *t64_pl_new_cell(struct super_block *sb,
    struct t64_mcell_at *at)
{
	struct t64_mcell *prev = t64_txn_mcell(sb, false, at), *mc;
	struct t64_mcell_at new;

	if (IS_ERR(prev))
		return prev;
	mc = t64_new_mcell(sb, false, 1, prev->tag, prev->set_tag, &new);
	if (IS_ERR(mc))
		return mc;
	mc->next_vd = prev->next_vd;
	mc->next_mcid = prev->next_mcid;
	mc->link_segment = cpu_to_le16(le16_to_cpu(prev->link_segment) + 1);
	prev->next_vd = cpu_to_le16(new.vd);
	prev->next_mcid = cpu_to_le32(new.mcid);
	*at = new;
	return mc;
}

/* The new entry gets mcells for itself, behind the first one of the file */
static int t64_pl_add_cells(struct t64_pl_change *c)
{
	const struct t64_inode *ti = T64_I(c->inode);
	struct t64_mcell_at at = { .vd = ti->vd, .mcid = ti->mcid };
	struct super_block *sb = c->inode->i_sb;
	struct t64_mcell *mc = t64_pl_new_cell(sb, &at);
	size_t done, n;
	u32 seg = 0;

	if (IS_ERR(mc))
		return PTR_ERR(mc);
	done = t64_pl_put_head(c, mc, 0);
	t64_pl_put_nil(mc, t64_pl_head_len(c));
	for (; done < c->len; done += n) {
		struct t64_rec_hdr *rh;
		u8 *rec;

		mc = t64_pl_new_cell(sb, &at);
		if (IS_ERR(mc))
			return PTR_ERR(mc);
		rh = t64_pl_at(mc, 0);
		rec = (u8 *)(rh + 1);
		n = min(c->len - done, PL_CELL - PL_NUM);
		rh->bcnt = cpu_to_le16(sizeof(*rh) + PL_CELL);
		rh->type = T64_BSR_PROPLIST_DATA;
		put_unaligned_le32(c->num, rec);
		put_unaligned_le32(seg++, rec + 4);
		memcpy(rec + PL_NUM, c->body + done, n);
		t64_pl_put_nil(mc, sizeof(*rh) + PL_CELL);
	}
	/* The mcells of the old entry may have been the next ones */
	if (c->old_prev.vd == ti->vd && c->old_prev.mcid == ti->mcid)
		c->old_prev = at;
	return 0;
}

/* Has this mcell nothing but deleted entries? Nobody has looked at those behind the
 * old one yet. */
static int t64_pl_all_deleted(struct t64_mcell *mc)
{
	size_t off = 0, n;

	while (off + sizeof(struct t64_rec_hdr) <= sizeof(mc->rec)) {
		const struct t64_rec_hdr *rh = t64_pl_at(mc, off);

		if (rh->type == T64_BSR_NIL)
			break;
		if (rh->type != T64_BSR_PROPLIST_HEAD)
			return 0;
		n = le16_to_cpu(rh->bcnt);
		if (n < sizeof(*rh) + PL_HEAD || off + n > sizeof(mc->rec))
			return -EUCLEAN;
		if (!(get_unaligned_le64(rh + 1) & T64_PL_DELETED))
			return 0;
		off += ALIGN(n, 4);
	}
	return 1;
}

/* Has this mcell one record, and that of this type? */
static bool t64_pl_is_only(struct t64_mcell *mc, u8 type)
{
	const struct t64_rec_hdr *rh = t64_pl_at(mc, 0);
	size_t n = ALIGN(le16_to_cpu(rh->bcnt), 4);

	return rh->type == type && n >= sizeof(*rh) &&
	    (n + sizeof(*rh) > sizeof(mc->rec) ||
	    t64_pl_at(mc, n)->type == T64_BSR_NIL);
}

static int t64_pl_del_old(struct t64_pl_change *c)
{
	struct super_block *sb = c->inode->i_sb;
	struct t64_mcell_at at = c->old;
	struct t64_mcell *prev, *mc;
	u32 cells = c->old_cells, i;
	int err;

	mc = t64_txn_mcell(sb, false, &at);
	if (IS_ERR(mc))
		return PTR_ERR(mc);
	if (!cells) {
		u8 *flags = (u8 *)(t64_pl_at(mc, c->old_off) + 1);

		put_unaligned_le64(get_unaligned_le64(flags) | T64_PL_DELETED,
		    flags);
		/* Tru64 leaves it there, and uses it again for an entry of the
		 * same size only */
		err = c->old_prev.vd ? t64_pl_all_deleted(mc) : 0;
		if (err <= 0)
			return err;
		cells = 1;
	}
	prev = t64_txn_mcell(sb, false, &c->old_prev);
	if (IS_ERR(prev))
		return PTR_ERR(prev);
	for (i = 0; i < cells; i++) {
		if (le16_to_cpu(prev->next_vd) != at.vd ||
		    le32_to_cpu(prev->next_mcid) != at.mcid)
			return -EUCLEAN;
		mc = t64_txn_mcell(sb, false, &at);
		if (IS_ERR(mc))
			return PTR_ERR(mc);
		if (c->old_cells && !t64_pl_is_only(mc, i ?
		    T64_BSR_PROPLIST_DATA : T64_BSR_PROPLIST_HEAD))
			return -EUCLEAN;
		prev->next_vd = mc->next_vd;
		prev->next_mcid = mc->next_mcid;
		err = t64_free_mcell(sb, &at);
		if (err)
			return err;
		at.vd = le16_to_cpu(prev->next_vd);
		at.mcid = le32_to_cpu(prev->next_mcid);
	}
	return 0;
}

/* All of it in one transaction */
static int t64_pl_change(struct t64_pl_change *c)
{
	struct super_block *sb = c->inode->i_sb;
	struct timespec64 now;
	struct t64_stat *st;
	struct t64_mcell *mc;
	int err;

	/* A small one that stays as long as it is needs no other place */
	if (c->body && c->old.vd && !c->old_cells && !c->large &&
	    c->old_len == t64_pl_head_len(c)) {
		c->spot = c->old;
		c->spot_off = c->old_off;
		c->spot_new = false;
		c->old.vd = 0;
	}
	err = t64_txn_begin_cells(sb, PL_CHANGES,
	    c->body && !c->spot.vd ? PL_ENTRY_CELLS : 0);
	if (err)
		return err;
	if (c->body && c->spot.vd) {
		mc = t64_txn_mcell(sb, false, &c->spot);
		err = PTR_ERR_OR_ZERO(mc);
		if (!err) {
			t64_pl_put_head(c, mc, c->spot_off);
			if (c->spot_new)
				t64_pl_put_nil(mc, c->spot_off +
				    t64_pl_head_len(c));
		}
	} else if (c->body) {
		err = t64_pl_add_cells(c);
	}
	if (!err && c->old.vd)
		err = t64_pl_del_old(c);
	if (!err) {
		st = t64_txn_stat(c->inode);
		err = PTR_ERR_OR_ZERO(st);
	}
	if (err) {
		t64_txn_abort(sb);
		return err;
	}
	now = inode_set_ctime_current(c->inode);
	st->ctime = cpu_to_le32(now.tv_sec);
	st->uctime = cpu_to_le32(now.tv_nsec);
	t64_txn_commit(sb);
	return 0;
}

static int t64_xattr_set(const struct xattr_handler *handler,
    advfs_idmap_t *idmap, struct dentry *dentry, struct inode *inode,
    const char *name, const void *value, size_t size, int flags)
{
	struct t64_pl_change c = { .inode = inode, .namelen = strlen(name) + 1 };
	const size_t namelen = ALIGN(c.namelen, 8);
	struct t64_sb *ts = T64_SB(inode->i_sb);
	u8 *body = NULL;
	int err;

	BUILD_BUG_ON(PL_CHANGES > T64_TXN_PAGES);
	if (t64_is_shutdown(inode->i_sb))
		return -EIO;
	if (!ts->jnl || ts->version < T64_PL_NUM_VERSION)
		return -EOPNOTSUPP;
	/* Tru64 would take what is in it for an ACL */
	if (t64_pl_is_system(name))
		return -EPERM;
	if (value) {
		if (size > PL_MAX_ENTRY || namelen + ALIGN(size, 8) >
		    PL_MAX_ENTRY)
			return -ENOSPC;		/* as the other filesystems do */
		c.valuelen = size;
		c.len = namelen + ALIGN(size, 8);
		c.large = c.len > PL_MAX_SMALL;
		body = kzalloc(c.len, GFP_KERNEL);
		if (!body)
			return -ENOMEM;
		memcpy(body, name, c.namelen);
		memcpy(body + namelen, value, size);
		c.body = body;
	}
	down_write(&T64_I(inode)->attr_sem);
	err = t64_pl_find_old(&c, name);
	if (!err && c.old.vd && (flags & XATTR_CREATE))
		err = -EEXIST;
	if (!err && !c.old.vd && (!value || (flags & XATTR_REPLACE)))
		err = -ENODATA;
	if (!err && value)
		err = t64_pl_find_spot(&c);
	if (!err)
		err = t64_pl_change(&c);
	up_write(&T64_I(inode)->attr_sem);
	kfree(body);
	if (err == -EUCLEAN)
		advfs_corrupt(inode->i_sb, "file %lu: damaged property list\n",
		    (unsigned long)inode->i_ino);
	return err;
}

static const struct xattr_handler t64_xattr_user = {
	.prefix	= XATTR_USER_PREFIX,
	.get	= t64_xattr_get,
	.set	= t64_xattr_set,
};

const struct xattr_handler * const t64_xattr_handlers[] = {
	&t64_xattr_user,
	NULL
};

ssize_t t64_listxattr(struct dentry *dentry, char *buffer, size_t size)
{
	struct inode *inode = d_inode(dentry);
	struct t64_pl *pl = t64_pl_open(inode);
	ssize_t used = 0;
	int err;

	if (!pl)
		return -ENOMEM;
	down_read(&T64_I(inode)->attr_sem);
	while (!(err = t64_pl_next(pl))) {
		size_t n = XATTR_USER_PREFIX_LEN + strlen(pl->name) + 1;

		/* Too long with the prefix. Nobody could ask for these. */
		if (!pl->name[0] || n > XATTR_NAME_MAX + 1)
			continue;
		if (buffer) {
			if (used + n > size) {
				err = -ERANGE;
				break;
			}
			memcpy(buffer + used, XATTR_USER_PREFIX,
			    XATTR_USER_PREFIX_LEN);
			memcpy(buffer + used + XATTR_USER_PREFIX_LEN, pl->name,
			    n - XATTR_USER_PREFIX_LEN);
		}
		used += n;
		if (used > XATTR_LIST_MAX) {
			err = -E2BIG;
			break;
		}
	}
	up_read(&T64_I(inode)->attr_sem);
	if (err == -EUCLEAN)
		t64_pl_damaged(inode);
	t64_pl_close(pl);
	return err == -ENODATA ? used : err;
}

/*
 * 0 if the file has no ACL, -EOPNOTSUPP if it has one. An ACL has a copy of the
 * mode, and that of a directory can be for new files. What is in it is not known.
 */
int t64_no_acl(struct inode *inode)
{
	struct t64_pl *pl = t64_pl_open(inode);
	int err;

	if (!pl)
		return -ENOMEM;
	down_read(&T64_I(inode)->attr_sem);
	do {
		err = t64_pl_next(pl);
	} while (!err && !t64_pl_is_system(pl->name));
	up_read(&T64_I(inode)->attr_sem);
	if (err == -EUCLEAN)
		t64_pl_damaged(inode);
	t64_pl_close(pl);
	if (!err)
		return -EOPNOTSUPP;
	return err == -ENODATA ? 0 : err;
}
