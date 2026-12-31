// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_xattr.c -- Extended attributes and POSIX ACLs
 *
 * They are stored in the property lists that AdvFS has always had, see
 * advfs_pl_head_t. The name of an entry is the full name of the attribute,
 * such as "user.comment". Entries whose names are not of that form can come
 * from Tru64. They are kept, but nothing here shows them.
 *
 * This code gives every entry mcells of its own. It also reads lists where
 * entries share a mcell, and where deleted entries have been left behind.
 */

#include "advfs_internal.h"
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <linux/xattr.h>
#include <linux/fiemap.h>
#include <linux/security.h>

/* What the head record and each data record of a long entry hold */
#define PL_HEAD_BODY	(ADVFS_PL_REC - (uint32_t)sizeof(advfs_pl_head_t))
#define PL_DATA_BODY	(ADVFS_PL_REC - (uint32_t)sizeof(advfs_pl_data_t))
#define PL_ENTRY_CELLS	(1 + DIV_ROUND_UP(ADVFS_PL_ENTRY_MAX - PL_HEAD_BODY, \
			    PL_DATA_BODY))

/* Longest chain that gets another entry. Every operation reads all of it. */
#define PL_MAX_CELLS	2048

struct pl_cell {
	struct advfs_cell_ref	ref;
	advfs_mcell_t		mc;
};

/* The mcell chain of a file. The first one is the primary mcell. */
struct pl_chain {
	uint32_t		n;
	uint32_t		size;
	struct pl_cell		*c;
};

struct pl_entry {
	uint32_t		off;	/* of the head record in its mcell */
	uint32_t		namelen;
	uint32_t		valuelen;
	uint32_t		head_body;
	uint32_t		ncells;
	uint32_t		cell[PL_ENTRY_CELLS];	/* indexes in the chain */
};

static void pl_release(struct pl_chain *pl)
{
	kvfree(pl->c);
}

static int pl_load(struct inode *inode, struct pl_chain *pl)
{
	struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_cell_ref cur = { ii->primary_vd, ii->primary_mcid };
	struct advfs_cell_ref have = { 0 };
	advfs_bmt_page_t *bmt;
	int err = 0;

	memset(pl, 0, sizeof(*pl));
	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;

	do {
		struct advfs_volume *vol = advfs_extent_volume(sbi, cur.vd);
		const advfs_mcell_t *mc;

		err = -EUCLEAN;
		if (!vol || cur.id.cell >= ADVFS_BSPG_CELLS ||
		    pl->n >= ADVFS_MAX_CHAIN_DEPTH)
			break;
		if (have.vd != cur.vd || have.id.page != cur.id.page) {
			err = advfs_bmt_get(vol, cur.id.page, bmt);
			if (err)
				break;
			have = cur;
		}
		mc = &bmt->bsMCA[cur.id.cell];
		if (mc->tag.num != ii->tag.num || mc->tag.seq != ii->tag.seq) {
			err = -EUCLEAN;
			break;
		}

		if (pl->n == pl->size) {
			uint32_t size = pl->size ? pl->size * 2 : 8;
			struct pl_cell *c = kvmalloc_array(size, sizeof(*c),
			    GFP_KERNEL);

			err = -ENOMEM;
			if (!c)
				break;
			if (pl->n)
				memcpy(c, pl->c, pl->n * sizeof(*c));
			kvfree(pl->c);
			pl->c = c;
			pl->size = size;
		}
		pl->c[pl->n].ref = cur;
		pl->c[pl->n++].mc = *mc;

		err = 0;
		cur.vd = ADVFS_R16(mc->nextVdIndex);
		cur.id = mc->nextMCId;
	} while (advfs_cell_set(&cur));

	kfree(bmt);
	if (err) {
		pl_release(pl);
		if (err == -EUCLEAN) {
			pr_err_ratelimited("tag %u: damaged list of extended attributes\n",
			    inode->i_sb->s_id, ii->tag.num);
			advfs_report_error(inode->i_sb, err);
		}
	}
	return err;
}

/* The record at *off, or NULL at the end of the records. *len is without the
 * header, *next where the record behind it starts. */
static const advfs_mcell_rec_t *pl_rec(const advfs_mcell_t *mc, uint32_t off,
    uint32_t *len, uint32_t *next)
{
	const advfs_mcell_rec_t *rec;
	uint32_t cnt;

	if (off + sizeof(*rec) > ADVFS_BSC_R_SZ)
		return NULL;
	rec = (const advfs_mcell_rec_t *)(mc->bsMR0 + off);
	cnt = rec->bCnt;
	if (rec->type == ADVFS_BSR_NIL || cnt < sizeof(*rec) ||
	    cnt > ADVFS_BSC_R_SZ - off)
		return NULL;
	*len = cnt - sizeof(*rec);
	*next = off + ALIGN(cnt, 4);
	return rec;
}

/*
 * The first entry that is in use at or behind record *off of mcell *cell.
 * They are moved to the record behind the head of it. 1 if there is one, 0 at
 * the end of the list.
 */
static int pl_next(const struct pl_chain *pl, uint32_t *cell, uint32_t *off,
    struct pl_entry *e)
{
	const advfs_mcell_rec_t *rec;
	const advfs_pl_head_t *h;
	uint32_t len, next, total, have, i;

	for (;; *off = next) {
		if (*cell >= pl->n)
			return 0;
		rec = pl_rec(&pl->c[*cell].mc, *off, &len, &next);
		if (!rec) {
			(*cell)++;
			next = 0;
			continue;
		}
		if (rec->type != ADVFS_BSR_PROPLIST_HEAD)
			continue;
		h = (const advfs_pl_head_t *)(rec + 1);
		if (len < sizeof(*h))
			return -EUCLEAN;
		if (!(ADVFS_R64(h->flags) & ADVFS_PL_DELETED))
			break;
	}

	e->off = *off;
	e->namelen = ADVFS_R32(h->namelen);
	e->valuelen = ADVFS_R32(h->valuelen);
	e->ncells = 1;
	e->cell[0] = *cell;
	*off = next;
	if (!e->namelen || e->namelen > ADVFS_PL_NAME_MAX ||
	    e->valuelen > ADVFS_PL_ENTRY_MAX)
		return -EUCLEAN;
	total = ALIGN(e->namelen, 8) + ALIGN(e->valuelen, 8);
	if (total > ADVFS_PL_ENTRY_MAX)
		return -EUCLEAN;

	/* A deleted record can have been used again for a shorter entry */
	e->head_body = have = min_t(uint32_t, len, ADVFS_PL_REC) - sizeof(*h);
	for (i = *cell + 1; have < total; i++) {
		const advfs_pl_data_t *d;
		uint32_t o;

		if (e->head_body != PL_HEAD_BODY || i >= pl->n)
			return -EUCLEAN;
		for (o = 0; (rec = pl_rec(&pl->c[i].mc, o, &len, &next));
		    o = next) {
			d = (const advfs_pl_data_t *)(rec + 1);
			if (rec->type == ADVFS_BSR_PROPLIST_DATA &&
			    len >= sizeof(*d) && d->pl_num == h->pl_num)
				break;
		}
		if (!rec)
			continue;
		/* Data records take up their mcell */
		if (o || len < ADVFS_PL_REC ||
		    ADVFS_R32(d->pl_seg) != e->ncells - 1)
			return -EUCLEAN;
		e->cell[e->ncells++] = i;
		have += PL_DATA_BODY;
	}
	return 1;
}

/* Copy len bytes from pos on of the padded name and value */
static void pl_copy(const struct pl_chain *pl, const struct pl_entry *e,
    uint32_t pos, void *buf, uint32_t len)
{
	uint32_t start = 0, body = e->head_body, i;

	for (i = 0; i < e->ncells && len; i++) {
		const uint8_t *rec = pl->c[e->cell[i]].mc.bsMR0 +
		    sizeof(advfs_mcell_rec_t);

		rec += i ? sizeof(advfs_pl_data_t) :
		    e->off + sizeof(advfs_pl_head_t);
		if (pos < start + body) {
			uint32_t n = min(len, start + body - pos);

			memcpy(buf, rec + (pos - start), n);
			buf += n;
			pos += n;
			len -= n;
		}
		start += body;
		body = PL_DATA_BODY;
	}
}

static bool advfs_has_xattrs(struct super_block *sb)
{
	/* Version 3 has records without pl_num and pl_seg */
	return ADVFS_SB(sb)->ods_version >= 4;
}

/* Whether a part of an entry is in there */
static bool pl_cell_used(const advfs_mcell_t *mc)
{
	const advfs_mcell_rec_t *rec;
	uint32_t off, len, next;

	for (off = 0; (rec = pl_rec(mc, off, &len, &next)); off = next) {
		const advfs_pl_head_t *h = (const advfs_pl_head_t *)(rec + 1);

		if (rec->type == ADVFS_BSR_PROPLIST_DATA ||
		    (rec->type == ADVFS_BSR_PROPLIST_HEAD &&
		    len >= sizeof(*h) &&
		    !(ADVFS_R64(h->flags) & ADVFS_PL_DELETED)))
			return true;
	}
	return false;
}

/*
 * Where the attributes of a file are, for FIEMAP_FLAG_XATTR: every mcell with
 * a part of them is an extent, at the offset that it has in the chain.
 */
int advfs_xattr_fiemap(struct inode *inode,
    struct fiemap_extent_info *fieinfo, u64 start, u64 len)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct pl_chain pl;
	uint32_t i, last = 0;
	int ret;

	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;
	fieinfo->fi_flags &= ~FIEMAP_FLAG_XATTR;
	ret = fiemap_prep(inode, fieinfo, start, &len, 0);
	if (ret || !advfs_has_xattrs(inode->i_sb))
		return ret;

	down_read(&ii->xattr_sem);
	ret = pl_load(inode, &pl);
	up_read(&ii->xattr_sem);
	if (ret)
		return ret;

	for (i = 0; i < pl.n; i++)
		if (pl_cell_used(&pl.c[i].mc))
			last = i + 1;

	for (i = 0; i < last && !ret; i++) {
		const struct advfs_cell_ref *ref = &pl.c[i].ref;
		u64 off = (u64)i * sizeof(advfs_mcell_t);
		struct advfs_volume *vol;
		advfs_blk_t blk;

		if (off >= start + len)
			break;
		if (off + sizeof(advfs_mcell_t) <= start ||
		    !pl_cell_used(&pl.c[i].mc))
			continue;
		vol = advfs_extent_volume(ADVFS_SB(inode->i_sb), ref->vd);
		ret = vol ? advfs_meta_blk(&vol->bmt, ref->id.page, &blk) :
		    -EUCLEAN;
		if (ret)
			break;
		ret = fiemap_fill_next_extent(fieinfo, off,
		    blk * ADVFS_PGSZ +
		    offsetof(advfs_bmt_page_t, bsMCA) +
		    ref->id.cell * sizeof(advfs_mcell_t),
		    sizeof(advfs_mcell_t), FIEMAP_EXTENT_DATA_INLINE |
		    (i + 1 == last ? FIEMAP_EXTENT_LAST : 0));
	}
	pl_release(&pl);
	/* 1 is the end of the caller's array */
	return min(ret, 0);
}

/* The name with its NUL. False if it is no string of that length. */
static bool pl_name(const struct pl_chain *pl, const struct pl_entry *e,
    char name[ADVFS_PL_NAME_MAX])
{
	pl_copy(pl, e, 0, name, e->namelen);
	return strnlen(name, e->namelen) == e->namelen - 1;
}

/* 1 and *e if there is an entry with the name */
static int pl_find(const struct pl_chain *pl, const char *name,
    struct pl_entry *e)
{
	char buf[ADVFS_PL_NAME_MAX];
	uint32_t cell = 0, off = 0;
	int ret;

	while ((ret = pl_next(pl, &cell, &off, e)) > 0)
		if (pl_name(pl, e, buf) && !strcmp(buf, name))
			break;
	return ret;
}

/* ------------------------------------------------------------------ */
/* Reading                                                            */
/* ------------------------------------------------------------------ */

static int advfs_xattr_get(struct inode *inode, const char *name,
    void *buffer, size_t size)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct pl_chain pl;
	struct pl_entry e;
	int ret;

	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;
	if (!advfs_has_xattrs(inode->i_sb))
		return -EOPNOTSUPP;

	down_read(&ii->xattr_sem);
	ret = pl_load(inode, &pl);
	up_read(&ii->xattr_sem);
	if (ret)
		return ret;

	ret = pl_find(&pl, name, &e);
	if (!ret) {
		ret = -ENODATA;
	} else if (ret > 0) {
		ret = e.valuelen;
		if (buffer && size < e.valuelen)
			ret = -ERANGE;
		else if (buffer)
			pl_copy(&pl, &e, ALIGN(e.namelen, 8), buffer,
			    e.valuelen);
	}
	pl_release(&pl);
	return ret;
}

static bool advfs_xattr_listed(const char *name)
{
	if (!strncmp(name, XATTR_TRUSTED_PREFIX, XATTR_TRUSTED_PREFIX_LEN))
		return capable(CAP_SYS_ADMIN);
	return !strncmp(name, XATTR_USER_PREFIX, XATTR_USER_PREFIX_LEN) ||
	    !strncmp(name, XATTR_SECURITY_PREFIX,
	    XATTR_SECURITY_PREFIX_LEN) ||
	    !strcmp(name, XATTR_NAME_POSIX_ACL_ACCESS) ||
	    !strcmp(name, XATTR_NAME_POSIX_ACL_DEFAULT);
}

ssize_t advfs_listxattr(struct dentry *dentry, char *buffer, size_t size)
{
	struct inode *inode = d_inode(dentry);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	char name[ADVFS_PL_NAME_MAX];
	uint32_t cell = 0, off = 0;
	struct pl_chain pl;
	struct pl_entry e;
	ssize_t total = 0;
	int ret;

	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;
	if (!advfs_has_xattrs(inode->i_sb))
		return 0;

	down_read(&ii->xattr_sem);
	ret = pl_load(inode, &pl);
	up_read(&ii->xattr_sem);
	if (ret)
		return ret;

	while ((ret = pl_next(&pl, &cell, &off, &e)) > 0) {
		if (!pl_name(&pl, &e, name) || !advfs_xattr_listed(name))
			continue;
		if (buffer) {
			if (size - total < e.namelen) {
				ret = -ERANGE;
				break;
			}
			memcpy(buffer + total, name, e.namelen);
		}
		total += e.namelen;
	}
	pl_release(&pl);
	return ret < 0 ? ret : total;
}

/* ------------------------------------------------------------------ */
/* Changes                                                            */
/* ------------------------------------------------------------------ */

/* Put name and value into mc[], and return the number of mcells */
static uint32_t pl_build(advfs_mcell_t *mc, const char *name,
    const void *value, uint32_t valuelen, uint32_t pl_num)
{
	uint32_t namelen = strlen(name) + 1, vpos = ALIGN(namelen, 8);
	uint32_t total = vpos + ALIGN(valuelen, 8);
	bool large = total > ADVFS_PL_SMALL;
	uint32_t pos = 0, n = 0;

	do {
		advfs_mcell_rec_t *rec = (advfs_mcell_rec_t *)mc[n].bsMR0;
		uint32_t body, len, i;
		uint8_t *buf;

		memset(&mc[n], 0, sizeof(mc[n]));
		if (!n) {
			advfs_pl_head_t *h = (advfs_pl_head_t *)(rec + 1);

			h->flags = ADVFS_W64(large ? ADVFS_PL_LARGE : 0);
			h->pl_num = ADVFS_W32(pl_num);
			h->namelen = ADVFS_W32(namelen);
			h->valuelen = ADVFS_W32(valuelen);
			buf = h->buffer;
			body = large ? PL_HEAD_BODY : total;
			len = sizeof(*h) + body;
			rec->type = ADVFS_BSR_PROPLIST_HEAD;
		} else {
			advfs_pl_data_t *d = (advfs_pl_data_t *)(rec + 1);

			d->pl_num = ADVFS_W32(pl_num);
			d->pl_seg = ADVFS_W32(n - 1);
			buf = d->buffer;
			body = PL_DATA_BODY;
			len = ADVFS_PL_REC;
			rec->type = ADVFS_BSR_PROPLIST_DATA;
		}
		rec->bCnt = sizeof(*rec) + len;

		for (i = 0; i < body; i++, pos++) {
			if (pos < namelen)
				buf[i] = name[pos];
			else if (pos >= vpos && pos - vpos < valuelen)
				buf[i] = ((const uint8_t *)value)[pos - vpos];
		}
		n++;
	} while (pos < total);
	return n;
}

/* A change of one mcell that stays */
struct pl_change {
	uint32_t		cell;		/* index in the chain */
	bool			relink;
	struct advfs_cell_ref	next;
	bool			hide;		/* mark the entry at off deleted */
	uint32_t		off;
};

static int pl_apply(struct inode *inode, struct advfs_ftx_handle *parent,
    const struct advfs_cell_ref *ref, const struct pl_change *ch)
{
	struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	struct advfs_volume *vol = advfs_extent_volume(sbi, ref->vd);
	struct advfs_ftx_handle child;
	struct buffer_head *bh;
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	int err;

	if (!vol)
		return -EUCLEAN;
	bmt = advfs_bmt_pin(sbi, parent, vol, ref->id.page, &bh);
	if (IS_ERR(bmt))
		return PTR_ERR(bmt);
	mc = &bmt->bsMCA[ref->id.cell];
	if (mc->tag.num != ADVFS_I(inode)->tag.num)
		return -EUCLEAN;
	if (ch->relink) {
		mc->nextVdIndex = ADVFS_W16(ch->next.vd);
		mc->nextMCId = ch->next.id;
	}
	if (ch->hide) {
		advfs_pl_head_t *h = (advfs_pl_head_t *)(mc->bsMR0 + ch->off +
		    sizeof(advfs_mcell_rec_t));

		h->flags |= ADVFS_W64(ADVFS_PL_DELETED);
	}
	advfs_ftx_mark_dirty(parent, bh);

	err = advfs_ftx_start(sbi, parent, &child);
	if (err)
		return err;
	return advfs_ftx_done_cell(sbi, &child, vol, FTA_BS_BMT_PUT_REC_V1,
	    ref->id.page, bmt, ref->id.cell);
}

/* Is the entry at off all there is in the mcell? */
static bool pl_alone(const advfs_mcell_t *mc, uint32_t off)
{
	uint32_t len, next;

	return !off && pl_rec(mc, 0, &len, &next) &&
	    !pl_rec(mc, next, &len, &next);
}

/* Free mcells that nothing refers to any more, or in the transaction of
 * parent that takes the last reference away */
static int pl_free(struct inode *inode, struct advfs_ftx_handle *parent,
    const struct advfs_cell_ref *ref, uint32_t n)
{
	int err = 0;

	while (n-- && !err)
		err = advfs_mcell_free(inode->i_sb, parent,
		    advfs_vol1(ADVFS_SB(inode->i_sb)), ref[n].id,
		    ADVFS_I(inode)->tag.num);
	return err;
}

/*
 * Put the n mcells in new at the end of the chain, take out those of the entry
 * old, and write the attributes of the inode, all in one transaction. If that
 * is too much for one, old is only marked as deleted, and *left is set: its
 * mcells stay in the chain until another call takes them out.
 */
static int pl_commit(struct inode *inode, const struct pl_chain *pl,
    const struct pl_entry *old, advfs_mcell_t *new, uint32_t n, bool *left)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint32_t vd = advfs_vol1(sbi)->vd_index;	/* mcells come from there */
	struct pl_change ch[PL_ENTRY_CELLS + 2];
	struct advfs_cell_ref drop[PL_ENTRY_CELLS];
	uint32_t nch = 0, ndrop = 0, last = 0, i, k;
	int tries = ADVFS_ROOM_TRIES;
	struct advfs_ftx_handle handle;
	int err;

	*left = false;

	/* The mcells that stay, and what changes in them */
	for (i = 0, k = 0; i < pl->n; i++) {
		struct pl_change c = { .cell = i };

		if (old && k < old->ncells && old->cell[k] == i) {
			if (i && pl->c[i].ref.vd == vd &&
			    (k || pl_alone(&pl->c[i].mc, old->off))) {
				drop[ndrop++] = pl->c[i].ref;
				k++;
				continue;
			}
			if (k)
				return -EUCLEAN;
			c.hide = true;
			c.off = old->off;
			k++;
		}
		if (i && last != i - 1) {
			/* What was between the two goes away */
			if (!nch || ch[nch - 1].cell != last)
				ch[nch++] = (struct pl_change){ .cell = last };
			ch[nch - 1].relink = true;
			ch[nch - 1].next = pl->c[i].ref;
		}
		if (c.hide)
			ch[nch++] = c;
		last = i;
	}
	if (n || last != pl->n - 1) {
		if (!nch || ch[nch - 1].cell != last)
			ch[nch++] = (struct pl_change){ .cell = last };
		ch[nch - 1].relink = true;
	}
	/* Every mcell can be on a page of its own */
	if (n + nch + ndrop + 1 > FTX_MAX_PINS) {
		last = pl->n - 1;
		ndrop = 0;
		nch = 1;
		ch[0] = (struct pl_change){ .cell = old->cell[0], .hide = true,
		    .off = old->off };
		if (n && last != old->cell[0])
			ch[nch++] = (struct pl_change){ .cell = last };
		ch[nch - 1].relink = n;
		*left = true;
	}

	do {
		struct advfs_cell_ref next = { 0 };

		err = n ? advfs_make_xattr_room(sbi) : 0;
		if (err)
			return err;
		err = advfs_ftx_start(sbi, FTX_NILH, &handle);
		if (err)
			return err;

		for (i = n; i-- && !err; ) {
			new[i].nextVdIndex = ADVFS_W16(next.vd);
			new[i].nextMCId = next.id;
			new[i].linkSegment = ADVFS_W16((uint16_t)(ADVFS_R16(
			    pl->c[last].mc.linkSegment) + 1 + i));
			err = advfs_mcell_alloc_rec(sb, &handle,
			    ADVFS_I(inode)->tag, &new[i], &next.id);
			next.vd = vd;
		}
		if (n || last != pl->n - 1)
			ch[nch - 1].next = next;
		for (i = 0; i < nch && !err; i++)
			err = pl_apply(inode, &handle, &pl->c[ch[i].cell].ref,
			    &ch[i]);
		if (!err)
			err = advfs_log_attr(inode, &handle);
		if (!err)
			err = pl_free(inode, &handle, drop, ndrop);
		if (err)
			advfs_ftx_fail(sbi, &handle);
	} while (err == -ENOSPC && --tries);
	if (err)
		return err;
	return advfs_ftx_done(sbi, &handle, FTA_BS_BMT_PUT_REC_V1, NULL, 0,
	    NULL, 0);
}

/* Take the mcells of an entry that is marked as deleted out of the chain. If
 * that fails they stay in it, where they do no harm. */
static void pl_take_out(struct inode *inode, const struct pl_entry *old)
{
	struct pl_chain pl;
	bool left;
	int err;

	err = pl_load(inode, &pl);
	if (!err) {
		err = pl_commit(inode, &pl, old, NULL, 0, &left);
		pl_release(&pl);
	}
	if (err)
		pr_warn_ratelimited("tag %u: mcells of an old attribute not freed (%d)\n",
		    inode->i_sb->s_id, ADVFS_I(inode)->tag.num, err);
}

/*
 * Set the attribute, or remove it if value is NULL. mode becomes the mode of
 * the file in the same transaction, for ACLs. The caller has the inode lock,
 * or nobody else knows the inode.
 */
static int advfs_xattr_set(struct inode *inode, const char *name,
    const void *value, size_t size, int flags, umode_t mode)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct timespec64 ctime = inode_get_ctime(inode);
	size_t namelen = strlen(name) + 1;
	umode_t old_mode = inode->i_mode;
	advfs_mcell_t *new = NULL;
	uint32_t n = 0, num = 0, i;
	struct pl_chain pl;
	struct pl_entry e;
	int err, found;
	bool left;

	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;
	if (!advfs_has_xattrs(inode->i_sb))
		return -EOPNOTSUPP;
	if (namelen > ADVFS_PL_NAME_MAX)
		return -ERANGE;
	if (value && (size > ADVFS_PL_ENTRY_MAX ||
	    ALIGN(namelen, 8) + ALIGN(size, 8) > ADVFS_PL_ENTRY_MAX))
		return -ENOSPC;		/* as the other filesystems do */

	if (value) {
		new = kmalloc_array(PL_ENTRY_CELLS, sizeof(*new), GFP_KERNEL);
		if (!new)
			return -ENOMEM;
	}

	down_write(&ii->xattr_sem);
	err = pl_load(inode, &pl);
	if (err)
		goto out;
	found = pl_find(&pl, name, &e);
	err = found;
	if (found < 0)
		goto out_pl;
	err = -EEXIST;
	if (found && (flags & XATTR_CREATE))
		goto out_pl;
	err = -ENODATA;
	if (!found && (flags & XATTR_REPLACE))
		goto out_pl;
	err = 0;
	if (!found && !value && mode == old_mode)
		goto out_pl;

	if (value) {
		/* A number that no record has, not even a deleted one */
		for (i = 0; i < pl.n; i++) {
			const advfs_mcell_rec_t *rec;
			uint32_t off = 0, len;

			while ((rec = pl_rec(&pl.c[i].mc, off, &len, &off)))
				if (rec->type == ADVFS_BSR_PROPLIST_HEAD &&
				    len >= sizeof(advfs_pl_head_t))
					num = max(num, ADVFS_R32(
					    ((const advfs_pl_head_t *)
					    (rec + 1))->pl_num));
		}
		n = pl_build(new, name, value, size, num + 1);
		err = -ENOSPC;
		if (pl.n + n > PL_MAX_CELLS)
			goto out_pl;
	}

	inode->i_mode = mode;
	inode_set_ctime_current(inode);
	err = pl_commit(inode, &pl, found ? &e : NULL, new, n, &left);
	if (err) {
		inode->i_mode = old_mode;
		inode_set_ctime_to_ts(inode, ctime);
		/* Writeback can have come in between */
		mark_inode_dirty(inode);
	} else if (left) {
		pl_take_out(inode, &e);
	}
out_pl:
	pl_release(&pl);
out:
	up_write(&ii->xattr_sem);
	kfree(new);
	return err;
}

/*
 * Free the mcells behind the primary one, before the file is deleted. The
 * chain gets shorter from its start, so a crash leaves a file with fewer
 * attributes, which has no links and is deleted by the next mount.
 */
int advfs_xattr_delete(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct pl_change cut = { .relink = true };
	uint32_t vd = advfs_vol1(sbi)->vd_index;
	unsigned int nofs_flags;
	struct pl_chain pl;
	uint32_t done = 1;
	int err;

	/* Reclaim can drop the last reference to a deleted file */
	nofs_flags = memalloc_nofs_save();
	err = pl_load(inode, &pl);
	memalloc_nofs_restore(nofs_flags);
	if (err == -EUCLEAN)
		return 0;	/* must not keep the file; fsck has the rest */
	if (err)
		return err;

	while (done < pl.n && !err) {
		uint32_t n = min_t(uint32_t, pl.n - done, FTX_MAX_PINS / 2);
		struct advfs_ftx_handle handle;
		uint32_t i;

		err = advfs_ftx_start(sbi, FTX_NILH, &handle);
		if (err)
			break;
		cut.next = (struct advfs_cell_ref){ 0 };
		if (done + n < pl.n)
			cut.next = pl.c[done + n].ref;
		err = pl_apply(inode, &handle, &pl.c[0].ref, &cut);
		for (i = done; i < done + n && !err; i++)
			if (pl.c[i].ref.vd == vd)
				err = advfs_mcell_free(sb, &handle,
				    advfs_vol1(ADVFS_SB(sb)),
				    pl.c[i].ref.id,
				    ADVFS_I(inode)->tag.num);
		if (err)
			advfs_ftx_fail(sbi, &handle);
		else
			err = advfs_ftx_done(sbi, &handle, FTA_FS_REMOVE_V1,
			    NULL, 0, NULL, 0);
		done += n;
	}
	pl_release(&pl);
	return err;
}

/* ------------------------------------------------------------------ */
/* Handlers                                                           */
/* ------------------------------------------------------------------ */

static int advfs_xattr_handler_get(const struct xattr_handler *handler,
    struct dentry *dentry, struct inode *inode, const char *name,
    void *buffer, size_t size)
{
	return advfs_xattr_get(inode, xattr_full_name(handler, name), buffer,
	    size);
}

static int advfs_xattr_handler_set(const struct xattr_handler *handler,
    advfs_idmap_t *idmap, struct dentry *dentry, struct inode *inode,
    const char *name, const void *buffer, size_t size, int flags)
{
	return advfs_xattr_set(inode, xattr_full_name(handler, name), buffer,
	    size, flags, inode->i_mode);
}

static const struct xattr_handler advfs_xattr_user = {
	.prefix = XATTR_USER_PREFIX,
	.get	= advfs_xattr_handler_get,
	.set	= advfs_xattr_handler_set,
};

static const struct xattr_handler advfs_xattr_trusted = {
	.prefix = XATTR_TRUSTED_PREFIX,
	.get	= advfs_xattr_handler_get,
	.set	= advfs_xattr_handler_set,
};

static const struct xattr_handler advfs_xattr_security = {
	.prefix = XATTR_SECURITY_PREFIX,
	.get	= advfs_xattr_handler_get,
	.set	= advfs_xattr_handler_set,
};

const struct xattr_handler * const advfs_xattr_handlers[] = {
	&advfs_xattr_user,
	&advfs_xattr_trusted,
	&advfs_xattr_security,
	NULL
};

static int advfs_set_label(struct inode *inode, const struct xattr *xattrs,
    void *unused)
{
	const struct xattr *x;
	int err = 0;

	for (x = xattrs; x->name && !err; x++) {
		char *name = kasprintf(GFP_NOFS, "%s%s", XATTR_SECURITY_PREFIX,
		    x->name);

		err = name ? advfs_xattr_set(inode, name, x->value,
		    x->value_len, 0, inode->i_mode) : -ENOMEM;
		kfree(name);
	}
	return err;
}

/* Whether there is a security module that keeps labels of files */
bool advfs_has_labels(struct inode *inode)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
	ssize_t left = 0;
	char *buf = NULL;

	/* Goes down by the size of the names */
	return !security_inode_listsecurity(inode, &buf, &left) && left < 0;
#else
	return security_inode_listsecurity(inode, NULL, 0) > 0;
#endif
}

/* Give a new inode in dir the attributes of the security module */
int advfs_init_security(struct inode *inode, struct inode *dir,
    const struct qstr *name)
{
	return security_inode_init_security(inode, dir, name, advfs_set_label,
	    NULL);
}

/* ------------------------------------------------------------------ */
/* ACLs                                                               */
/* ------------------------------------------------------------------ */

struct posix_acl *advfs_get_acl(struct inode *inode, int type, bool rcu)
{
	const char *name = posix_acl_xattr_name(type);
	struct posix_acl *acl;
	void *value;
	int size;

	if (rcu)
		return ERR_PTR(-ECHILD);

	value = kmalloc(ADVFS_PL_ENTRY_MAX, GFP_KERNEL);
	if (!value)
		return ERR_PTR(-ENOMEM);
	size = advfs_xattr_get(inode, name, value, ADVFS_PL_ENTRY_MAX);
	if (size > 0)
		acl = posix_acl_from_xattr(&init_user_ns, value, size);
	else if (!size || size == -ENODATA || size == -EOPNOTSUPP)
		acl = NULL;
	else
		acl = ERR_PTR(size);
	kfree(value);
	return acl;
}

/* Also for an inode that has no name yet */
static int advfs_store_acl(struct inode *inode, struct posix_acl *acl,
    int type, umode_t mode)
{
	size_t size = 0;
	void *value = NULL;
	int err;

	if (acl) {
		value = advfs_acl_to_xattr(acl, &size);
		if (!value)
			return -ENOMEM;
	}
	err = advfs_xattr_set(inode, posix_acl_xattr_name(type), value, size,
	    0, mode);
	kfree(value);
	if (!err)
		set_cached_acl(inode, type, acl);
	return err;
}

int advfs_set_acl(advfs_idmap_t *idmap, struct dentry *dentry,
    struct posix_acl *acl, int type)
{
	struct inode *inode = d_inode(dentry);
	umode_t mode = inode->i_mode;
	int err;

	if (type == ACL_TYPE_ACCESS && acl) {
		err = posix_acl_update_mode(idmap, inode, &mode, &acl);
		if (err)
			return err;
	} else if (type == ACL_TYPE_DEFAULT && !S_ISDIR(mode)) {
		return acl ? -EACCES : 0;
	}
	return advfs_store_acl(inode, acl, type, mode);
}

/* Give a new inode what posix_acl_create() has found for it */
int advfs_init_acl(struct inode *inode, struct advfs_new_acl *acl)
{
	int err = 0;

	if (acl->dfl)
		err = advfs_store_acl(inode, acl->dfl, ACL_TYPE_DEFAULT,
		    inode->i_mode);
	if (!err && acl->access)
		err = advfs_store_acl(inode, acl->access, ACL_TYPE_ACCESS,
		    inode->i_mode);
	return err;
}
