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
	u32 next_vd, next_mcid, tag;
	u32 cells;			/* read so far */
	size_t off;			/* of the next record in mc */
	const u8 *data;			/* what is left of the entry in mc */
	size_t left;
	/* The entry */
	u32 namelen, valuelen;		/* the name has a NUL */
	char name[ALIGN(T64_PL_NAME_MAX + 1, 8)];
};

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
		if (!pl->cells++)
			pl->tag = le32_to_cpu(mc->tag.num);
		else if (le32_to_cpu(mc->tag.num) != pl->tag)
			return ERR_PTR(-EUCLEAN);
		pl->off = 0;
		pl->next_vd = le16_to_cpu(mc->next_vd);
		pl->next_mcid = le32_to_cpu(mc->next_mcid);
	}
}

/* The next bytes of the entry */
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
		memcpy(buf, pl->data, n);
		buf += n;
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

static int t64_xattr_get(const struct xattr_handler *handler,
    struct dentry *dentry, struct inode *inode, const char *name,
    void *buffer, size_t size)
{
	struct t64_pl *pl = t64_pl_open(inode);
	int err;

	if (!pl)
		return -ENOMEM;
	do {
		err = t64_pl_next(pl);
	} while (!err && strcmp(pl->name, name));
	if (!err && buffer) {
		if (pl->valuelen > size)
			err = -ERANGE;
		else
			err = t64_pl_copy(pl, buffer, pl->valuelen);
	}
	if (!err)
		err = pl->valuelen;
	else if (err == -EUCLEAN)
		advfs_err(inode->i_sb, "file %lu: damaged property list\n",
		    (unsigned long)inode->i_ino);
	t64_pl_close(pl);
	return err;
}

static const struct xattr_handler t64_xattr_user = {
	.prefix	= XATTR_USER_PREFIX,
	.get	= t64_xattr_get,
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
	if (err == -EUCLEAN)
		advfs_err(inode->i_sb, "file %lu: damaged property list\n",
		    (unsigned long)inode->i_ino);
	t64_pl_close(pl);
	return err == -ENODATA ? used : err;
}
