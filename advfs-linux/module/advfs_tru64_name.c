// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_tru64_name.c -- new files, directories and names in domains written by
 * Tru64 UNIX, and the end of them.
 *
 * All of a new file is in one transaction: its tag, its mcells, its name, and
 * what changes in the directory and in the quota files. The recovery finds the
 * page of a file with the tag directory, so that comes first in the record.
 *
 * A directory is a file whose pages go through the log. Its entries do not cross
 * a border of 512 bytes. A free one has the tag 0, and the last one of a page also
 * has the struct at the end of the page in its size. Tru64 gives a directory of
 * more than one page an index, but can also use one that has none. A directory
 * with an index cannot be changed here yet, as the index would get wrong.
 *
 * Locks: the inode lock of the directory, and then as in advfs_tru64_space.c.
 */

#include "advfs_tru64.h"
#include <linux/blkdev.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/unaligned.h>

#define NAME_CHANGES	14	/* pages that a new file changes */
#define LINK_CHANGES	6	/* and a new name for a file */
#define UNLINK_CHANGES	7	/* and the end of a name, or of a file */
#define RENAME_CHANGES	12	/* all of them if it replaces a file */
#define WHITEOUT_CHANGES 5	/* and a whiteout gets the old name */
#define ENTRY_MIN	20	/* no free entry is made that is smaller */
#define ATTR_BYTES	88	/* BSR_ATTR: t64_bf_attr has the first part */
#define ATTR_CLIENT	offsetof(struct t64_bf_attr, data_safety)

/* What new files in a directory get in BSR_ATTR, bsBfClAttrT in Tru64 */
struct t64_inherit {
	__le32 data_safety;
	__le32 req_services;
	__le32 rest[13];
};

struct t64_slot {
	u32 page, off;
};

/* What a new file has, besides what is in its inode */
struct t64_new {
	dev_t rdev;
	const char *target;		/* of a symbolic link */
	u32 len;
	u32 start, pages;		/* its blocks, in pages of 8 KB */
	struct t64_inherit inherit;
};

/* ------------------------------------------------------------------ */
/* Pages of directories                                               */
/* ------------------------------------------------------------------ */

static struct t64_dir_end *t64_dir_end(void *page)
{
	return page + ADVFS_PGSZ - sizeof(struct t64_dir_end);
}

void t64_init_dir_page(void *page)
{
	u32 off;

	memset(page, 0, ADVFS_PGSZ);
	for (off = 0; off < ADVFS_PGSZ; off += T64_DIR_BLK)
		((struct t64_dirent *)(page + off))->size =
		    cpu_to_le16(T64_DIR_BLK);
	t64_dir_end(page)->last = cpu_to_le32(ADVFS_PGSZ - T64_DIR_BLK);
	t64_dir_end(page)->type = cpu_to_le32(1);
}

/* The bytes that an entry needs: 1 to 4 zeros are behind the name */
static u32 t64_entry_need(u32 len)
{
	return sizeof(struct t64_dirent) + ALIGN_DOWN(len, 4) + 4 +
	    sizeof(struct t64_tag);
}

/* The size of the entry at @off, 0 if it is damaged */
static u32 t64_entry_size(const void *page, u32 off)
{
	const struct t64_dirent *de = page + off;
	u32 room = T64_DIR_BLK - off % T64_DIR_BLK, size;

	if (room < sizeof(*de) + 4)
		return 0;
	size = le16_to_cpu(de->size);
	return size > room || size % 4 || size < sizeof(*de) + 4 ? 0 : size;
}

/* A free entry with room for @need bytes. -ENOSPC: the page has none. */
static int t64_page_slot(void *page, u32 need, u32 *res)
{
	u32 last = le32_to_cpu(t64_dir_end(page)->last), off, size;

	for (off = 0; off < ADVFS_PGSZ; off += size) {
		const struct t64_dirent *de = page + off;
		u32 own = 0;

		size = t64_entry_size(page, off);
		if (!size || (off == last) != (off + size == ADVFS_PGSZ))
			return -EUCLEAN;
		if (off == last)
			own = sizeof(struct t64_dir_end);
		if (!de->tag && size >= need + own) {
			*res = off;
			return 0;
		}
	}
	return -ENOSPC;
}

/* Use a free entry that t64_page_slot() has found. What it does not need stays
 * free. */
static void t64_put_entry(void *page, u32 off, const char *name, u32 len,
    struct t64_tag tag)
{
	struct t64_dir_end *end = t64_dir_end(page);
	struct t64_dirent *de = page + off, *rest;
	u32 size = le16_to_cpu(de->size), real = size, need;
	bool last = off == le32_to_cpu(end->last);

	need = t64_entry_need(len);
	if (last)
		real -= sizeof(*end);
	if (real - need >= ENTRY_MIN) {
		rest = (void *)de + need;
		rest->tag = 0;
		rest->size = cpu_to_le16(size - need);
		rest->namelen = 0;
		if (last)
			end->last = cpu_to_le32(off + need);
		size = need;
	}
	de->tag = tag.num;
	de->size = cpu_to_le16(size);
	de->namelen = cpu_to_le16(len);
	memset(de->name, 0, need - sizeof(*de));
	memcpy(de->name, name, len);
	memcpy((void *)de + need - sizeof(tag), &tag, sizeof(tag));
}

/* The entry is free, together with free ones next to it */
static int t64_remove_entry(void *page, u32 off)
{
	struct t64_dir_end *end = t64_dir_end(page);
	u32 last = le32_to_cpu(end->last), at, size = 0, prev = off, next;
	struct t64_dirent *de;

	for (at = ALIGN_DOWN(off, T64_DIR_BLK); at < off; at += size) {
		size = t64_entry_size(page, at);
		if (!size)
			return -EUCLEAN;
		de = page + at;
		prev = de->tag ? off : at;
	}
	size = t64_entry_size(page, off);
	if (at != off || !size)
		return -EUCLEAN;
	next = off + size;
	if (next % T64_DIR_BLK) {
		de = page + next;
		at = t64_entry_size(page, next);
		if (!at)
			return -EUCLEAN;
		if (!de->tag) {
			size += at;
			if (last == next)
				last = off;
		}
	}
	if (last == off)
		last = prev;
	de = page + prev;
	de->tag = 0;
	de->size = cpu_to_le16(size + off - prev);
	de->namelen = 0;
	end->last = cpu_to_le32(last);
	return 0;
}

/* Is it an entry in use, with this name? */
static bool t64_entry_is(const struct t64_dirent *de, const char *name, u32 len)
{
	return de->tag && le16_to_cpu(de->namelen) == len &&
	    t64_entry_need(len) <= le16_to_cpu(de->size) &&
	    !memcmp(de->name, name, len);
}

static bool t64_entry_is_dots(const struct t64_dirent *de)
{
	return t64_entry_is(de, ".", 1) || t64_entry_is(de, "..", 2);
}

/* Can names be added to this directory? */
static int t64_can_change_dir(struct inode *dir)
{
	const struct t64_inode *ti = T64_I(dir);

	if (!T64_SB(dir->i_sb)->jnl)
		return -EROFS;
	/* On Tru64 the names in it are the numbers of files */
	if (dir->i_ino == ti->set->tags_tag)
		return -EACCES;
	if (ti->indexed || ti->doubtful || !ti->logged ||
	    ti->file.map.stripes != 1 || ti->file.map.striped)
		return -EOPNOTSUPP;
	if (i_size_read(dir) % ADVFS_PGSZ)
		return -EUCLEAN;
	return 0;
}

/*
 * Room for a name in a directory, which gets one more page if there is none. The
 * inode lock keeps the place free.
 */
static int t64_find_slot(struct inode *dir, u32 len, struct t64_slot *slot)
{
	struct t64_inode *ti = T64_I(dir);
	u32 need = t64_entry_need(len), i, pages;
	void *buf;
	int err;

	if (len > NAME_MAX)
		return -ENAMETOOLONG;
	err = t64_can_change_dir(dir);
	if (err)
		return err;
	buf = kvmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	/* The page where the last one was is a good place to begin */
	pages = i_size_read(dir) / ADVFS_PGSZ;
	err = -ENOSPC;
	for (i = 0; i < pages && err == -ENOSPC; i++) {
		slot->page = (ti->slot_page + i) % pages;
		err = fatal_signal_pending(current) ? -EINTR :
		    t64_dir_page(dir, slot->page, buf);
		if (!err)
			err = t64_page_slot(buf, need, &slot->off);
		cond_resched();
	}
	kvfree(buf);
	if (err == -ENOSPC) {
		slot->page = pages;
		slot->off = 0;
		err = t64_fill(dir, pages, 1, 0);
		if (!err && i_size_read(dir) <= (loff_t)pages * ADVFS_PGSZ)
			err = -EUCLEAN;
	}
	if (!err)
		ti->slot_page = slot->page;
	if (err == -EUCLEAN)
		advfs_corrupt(dir->i_sb, "directory %lu is damaged at page %u\n",
		    (unsigned long)dir->i_ino, slot->page);
	return err;
}

/*
 * Look at all entries that are in use, first at those in ti->slot_page: for the
 * one with this name, or with NULL for one that is not "." or "..". -ENOENT:
 * there is none.
 */
static int t64_find_entry(struct inode *dir, const struct qstr *name,
    struct t64_slot *slot)
{
	const u32 pages = i_size_read(dir) / ADVFS_PGSZ;
	struct t64_inode *ti = T64_I(dir);
	int err = -ENOENT;
	u32 i, size;
	void *buf;

	buf = kvmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	for (i = 0; i < pages && err == -ENOENT; i++) {
		slot->page = (ti->slot_page + i) % pages;
		err = fatal_signal_pending(current) ? -EINTR :
		    t64_dir_page(dir, slot->page, buf);
		if (err)
			break;
		for (slot->off = 0; slot->off < ADVFS_PGSZ; slot->off += size) {
			const struct t64_dirent *de = buf + slot->off;

			size = t64_entry_size(buf, slot->off);
			if (!size) {
				err = -EUCLEAN;
				break;
			}
			if (name ? t64_entry_is(de, name->name, name->len) :
			    de->tag && !t64_entry_is_dots(de))
				break;
		}
		if (!err && slot->off == ADVFS_PGSZ)
			err = -ENOENT;
		cond_resched();
	}
	kvfree(buf);
	if (!err)
		ti->slot_page = slot->page;
	if (err == -EUCLEAN)
		advfs_corrupt(dir->i_sb, "directory %lu is damaged at page %u\n",
		    (unsigned long)dir->i_ino, slot->page);
	return err;
}

/* ------------------------------------------------------------------ */
/* Parts of a transaction                                             */
/* ------------------------------------------------------------------ */

static struct t64_tag t64_tag_of(const struct inode *inode)
{
	return (struct t64_tag){ .num = cpu_to_le32((u32)inode->i_ino),
	    .seq = cpu_to_le32(inode->i_generation) };
}

/* A directory changes, and gets @links more links */
static int t64_txn_dir_stat(struct inode *dir, int links, struct timespec64 now)
{
	struct t64_stat *st = t64_txn_stat(dir);

	if (IS_ERR(st))
		return PTR_ERR(st);
	st->nlink = cpu_to_le32(dir->i_nlink + links);
	st->mtime = st->ctime = cpu_to_le32(now.tv_sec);
	st->umtime = st->uctime = cpu_to_le32(now.tv_nsec);
	return 0;
}

/* Add a name to a directory */
static int t64_txn_name(struct inode *dir, const struct t64_slot *slot,
    const struct qstr *name, struct inode *inode, int links,
    struct timespec64 now)
{
	void *page = t64_txn_file_page(dir, slot->page);

	if (IS_ERR_OR_NULL(page))
		return page ? PTR_ERR(page) : -EUCLEAN;
	t64_put_entry(page, slot->off, name->name, name->len,
	    t64_tag_of(inode));
	return t64_txn_dir_stat(dir, links, now);
}

/* A name is that of another file now */
static int t64_txn_replace(struct inode *dir, const struct t64_slot *slot,
    const struct inode *old, const struct inode *inode)
{
	void *page = t64_txn_file_page(dir, slot->page);
	const struct t64_tag tag = t64_tag_of(inode);
	struct t64_dirent *de;

	if (IS_ERR_OR_NULL(page))
		return page ? PTR_ERR(page) : -EUCLEAN;
	de = page + slot->off;
	if (old && de->tag != cpu_to_le32((u32)old->i_ino))
		return -EUCLEAN;
	de->tag = tag.num;
	memcpy((void *)de + t64_entry_need(le16_to_cpu(de->namelen)) -
	    sizeof(tag), &tag, sizeof(tag));
	return 0;
}

/* The name of @inode goes from its directory */
static int t64_txn_remove_name(struct inode *dir, const struct t64_slot *slot,
    const struct inode *inode)
{
	void *page = t64_txn_file_page(dir, slot->page);
	const struct t64_dirent *de;

	if (IS_ERR_OR_NULL(page))
		return page ? PTR_ERR(page) : -EUCLEAN;
	de = page + slot->off;
	if (de->tag != cpu_to_le32((u32)inode->i_ino))
		return -EUCLEAN;
	return t64_remove_entry(page, slot->off);
}

/* @inode has @nlink links now. Without one it is deleted. */
static int t64_txn_nlink(struct inode *inode, u32 nlink, struct timespec64 now)
{
	struct t64_stat *st = t64_txn_stat(inode);

	if (IS_ERR(st))
		return PTR_ERR(st);
	st->nlink = cpu_to_le32(nlink);
	st->ctime = cpu_to_le32(now.tv_sec);
	st->uctime = cpu_to_le32(now.tv_nsec);
	return nlink ? 0 : t64_txn_delete(inode);
}

/* The same in memory, before the end of the transaction */
static void t64_unnamed(struct inode *inode, u32 nlink, struct timespec64 now)
{
	inode_set_ctime_to_ts(inode, now);
	set_nlink(inode, nlink);
	T64_I(inode)->deleting = !nlink;
}

static void t64_dir_changed(struct inode *dir, int links, struct timespec64 now)
{
	inode_set_mtime_to_ts(dir, inode_set_ctime_to_ts(dir, now));
	set_nlink(dir, dir->i_nlink + links);
}

/* One more record in an mcell. The caller knows that there is room. */
static void *t64_put_rec(struct t64_mcell *mc, u8 type, size_t len)
{
	struct t64_rec_hdr *rh = (void *)mc->rec, *end;

	while (rh->type != T64_BSR_NIL)
		rh = (void *)rh + ALIGN(le16_to_cpu(rh->bcnt), 4);
	rh->bcnt = cpu_to_le16(sizeof(*rh) + len);
	rh->type = type;
	end = (void *)rh + ALIGN(sizeof(*rh) + len, 4);
	end->bcnt = cpu_to_le16(sizeof(*end));
	return rh + 1;
}

/* The records of a new file. The three in the first mcell just fit. */
static int t64_txn_new_records(struct inode *parent, struct inode *inode,
    struct t64_mcell *mc, const struct t64_new *new)
{
	const bool dir = S_ISDIR(inode->i_mode);
	struct t64_inherit cl = new->inherit;
	struct super_block *sb = inode->i_sb;
	struct t64_mcell_at at;
	struct t64_mcell *more;
	struct t64_bf_attr *a;
	struct t64_xtnts *x;
	struct t64_stat *st;

	BUILD_BUG_ON(sizeof(cl) != ATTR_BYTES - ATTR_CLIENT);
	BUILD_BUG_ON(4 * sizeof(struct t64_rec_hdr) + ATTR_BYTES + sizeof(*x) +
	    sizeof(*st) != T64_REC_BYTES);
	/* The log has the pages of a directory, and not those of a file. */
	cl.data_safety = dir ? cpu_to_le32(T64_SAFETY_AGENT) : 0;
	a = t64_put_rec(mc, T64_BSR_ATTR, ATTR_BYTES);
	a->state = cpu_to_le32(T64_BSRA_VALID);
	a->pg_blks = cpu_to_le32(T64_PG_BLKS);
	a->clone_cnt = T64_I(inode)->set->clone_cnt;
	memcpy((void *)a + ATTR_CLIENT, &cl, sizeof(cl));

	x = t64_put_rec(mc, T64_BSR_XTNTS, sizeof(*x));
	x->blks_per_page = cpu_to_le32(T64_PG_BLKS);
	x->mcell_cnt = cpu_to_le16(1);
	x->xcnt = cpu_to_le16(new->pages ? 2 : 1);
	x->x[0].blk = cpu_to_le32(new->pages ? new->start * T64_PG_BLKS :
	    T64_XTNT_TERM);
	if (new->pages) {
		x->x[1].page = cpu_to_le32(new->pages);
		x->x[1].blk = cpu_to_le32(T64_XTNT_TERM);
	}

	st = t64_put_rec(mc, T64_BMTR_FS_STAT, sizeof(*st));
	st->ino = mc->tag;
	st->mode = cpu_to_le32(inode->i_mode);
	st->uid = cpu_to_le32(i_uid_read(inode));
	st->gid = cpu_to_le32(i_gid_read(inode));
	st->rdev = cpu_to_le32(MAJOR(new->rdev) << 20 | MINOR(new->rdev));
	put_unaligned_le64(dir ? ADVFS_PGSZ : new->len, &st->size);
	t64_put_times(inode, st);
	st->dir_tag = t64_tag_of(parent);
	st->nlink = cpu_to_le32(dir ? 2 : 1);

	if (!dir && (!new->target || new->pages))
		return 0;
	more = t64_new_mcell(sb, false, 1, mc->tag, mc->set_tag, &at);
	if (IS_ERR(more))
		return PTR_ERR(more);
	more->link_segment = cpu_to_le16(1);
	mc->next_vd = cpu_to_le16(at.vd);
	mc->next_mcid = cpu_to_le32(at.mcid);
	if (dir)
		memcpy(t64_put_rec(more, T64_BSR_INHERIT, sizeof(cl)),
		    &new->inherit, sizeof(new->inherit));
	else
		memcpy(t64_put_rec(more, T64_BMTR_FS_DATA, new->len),
		    new->target, new->len);
	return 0;
}

/* All of a new file but its name. @inode has the mode, the owner and the times. */
static int t64_txn_new_file(struct inode *dir, struct inode *inode,
    const struct t64_new *new)
{
	const struct t64_set *set = T64_I(inode)->set;
	const struct t64_tag set_tag = { .num = cpu_to_le32(set->tag),
	    .seq = cpu_to_le32(set->tag_seq) };
	struct super_block *sb = inode->i_sb;
	struct t64_mcell_at at;
	struct t64_tagmap *map;
	struct t64_mcell *mc;
	struct t64_tag tag;
	int err;

	map = t64_txn_new_tag(sb, set, &tag);
	if (IS_ERR(map))
		return PTR_ERR(map);
	mc = t64_new_mcell(sb, false, 1, tag, set_tag, &at);
	if (IS_ERR(mc))
		return PTR_ERR(mc);
	map->vd = cpu_to_le16(at.vd);
	map->mcid = cpu_to_le32(at.mcid);
	err = t64_txn_new_records(dir, inode, mc, new);
	if (!err && new->pages)
		err = t64_sbm_change(sb, t64_vol(sb, 1), new->start, new->pages,
		    true);
	/* Nobody can look for this tag before the end of the transaction */
	if (!err)
		err = t64_hash_new(inode, le32_to_cpu(tag.num),
		    le32_to_cpu(tag.seq));
	if (err == -EBUSY) {
		advfs_corrupt(sb, "file %u of %s is in use, but its tag is free\n",
		    le32_to_cpu(tag.num), set->name);
		err = -EUCLEAN;
	}
	if (!err)
		err = t64_txn_count(inode, new->pages * T64_PG_BLKS, 1);
	if (err)
		return err;
	err = t64_fill_inode(inode, at.vd, at.mcid);
	if (!err && S_ISDIR(inode->i_mode)) {
		void *page = t64_txn_file_page(inode, 0);

		if (IS_ERR_OR_NULL(page))
			return page ? PTR_ERR(page) : -EUCLEAN;
		t64_init_dir_page(page);
		t64_put_entry(page, 0, ".", 1, tag);
		t64_put_entry(page, t64_entry_need(1), "..", 2,
		    t64_tag_of(dir));
	}
	return err;
}

/* ------------------------------------------------------------------ */
/* New files                                                          */
/* ------------------------------------------------------------------ */

static int t64_get_inherit(struct inode *dir, struct t64_inherit *res)
{
	const struct t64_inode *ti = T64_I(dir);
	struct t64_mcell *mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	const void *rec;
	int err = 0;

	if (!mc)
		return -ENOMEM;
	/* O_TMPFILE comes without the inode lock of the directory */
	down_read(&T64_I(dir)->attr_sem);
	rec = t64_find_in_chain(dir->i_sb, false, ti->vd, ti->mcid,
	    T64_BSR_INHERIT, sizeof(*res), NULL, mc);
	up_read(&T64_I(dir)->attr_sem);
	memset(res, 0, sizeof(*res));
	if (!IS_ERR(rec))
		memcpy(res, rec, sizeof(*res));
	else if (PTR_ERR(rec) == -ENODATA)
		res->req_services = cpu_to_le32(1);	/* as in Tru64 */
	else
		err = PTR_ERR(rec);
	kfree(mc);
	return err;
}

/* The first page of a new directory or of a long symbolic link. Its contents are
 * on the volume before the transaction. */
static int t64_first_page(struct inode *inode, struct t64_new *new)
{
	struct t64_vol *vol = t64_vol(inode->i_sb, 1);
	void *buf;
	int n, err;

	buf = kzalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	if (new->target)
		memcpy(buf, new->target, new->len);
	n = t64_take_file(inode->i_sb, vol, READ_ONCE(vol->cursor), 1,
	    &new->start);
	err = min(n, 0);
	if (!err) {
		new->pages = 1;
		err = bdev_rw_virt(vol->bdev, (sector_t)new->start *
		    T64_PG_BLKS, buf, ADVFS_PGSZ, REQ_OP_WRITE);
	}
	kfree(buf);
	return err;
}

/* Begin a transaction that needs a free tag */
static int t64_txn_begin_tag(struct super_block *sb, struct t64_set *set)
{
	for (;;) {
		int err = t64_txn_begin_cells(sb, NAME_CHANGES, 2);

		if (err)
			return err;
		err = t64_tag_is_free(sb, set);
		if (err > 0)
			return 0;
		t64_txn_abort(sb);
		if (!err)
			err = t64_grow_tags(sb, set);
		if (err)
			return err;
	}
}

/* @dentry: its name, or NULL for a file without one. The caller gets that in
 * @nameless, still new, and with a link that it has to take away. */
static int t64_new_file(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode, dev_t rdev, const char *target,
    struct inode **nameless)
{
	struct t64_new new = { .rdev = rdev, .target = target };
	const int links = S_ISDIR(mode) ? 1 : 0;
	struct super_block *sb = dir->i_sb;
	struct timespec64 now;
	struct t64_slot slot;
	struct inode *inode;
	unsigned int nofs;
	int err;

	if (target)
		new.len = strlen(target);
	if (new.len > T64_LINK_LEN)
		return -ENAMETOOLONG;
	/* An ACL that new files get can be in there */
	err = t64_no_acl(dir);
	if (!err)
		err = t64_get_inherit(dir, &new.inherit);
	if (!err && dentry)
		err = t64_find_slot(dir, dentry->d_name.len, &slot);
	if (err)
		return err;
	inode = new_inode(sb);
	if (!inode)
		return -ENOMEM;
	T64_I(inode)->set = T64_I(dir)->set;
	inode_init_owner(idmap, inode, dir, mode);
	now = simple_inode_init_ts(inode);

	nofs = memalloc_nofs_save();
	err = t64_owner_room(inode);
	if (!err && (S_ISDIR(mode) || new.len > T64_FAST_LINK))
		err = t64_first_page(inode, &new);
	memalloc_nofs_restore(nofs);
	if (!err)
		err = t64_txn_begin_tag(sb, T64_I(dir)->set);
	if (err)
		goto fail;
	err = t64_txn_new_file(dir, inode, &new);
	if (!err)
		err = dentry ? t64_txn_name(dir, &slot, &dentry->d_name, inode,
		    links, now) : t64_txn_nlink(inode, 0, now);
	if (err) {
		t64_txn_abort(sb);
		goto fail;
	}
	if (!dentry) {
		T64_I(inode)->deleting = true;
		t64_txn_commit(sb);
		*nameless = inode;
		return 0;
	}
	t64_dir_changed(dir, links, now);
	t64_txn_commit(sb);
	d_instantiate_new(dentry, inode);
	return IS_DIRSYNC(dir) ? t64_jnl_sync(sb) : 0;

fail:
	if (new.pages)
		t64_give(t64_vol(sb, 1), new.start, new.pages);
	if (inode_unhashed(inode))
		iput(inode);
	else
		iget_failed(inode);
	return err;
}

static int t64_new_name(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode, dev_t rdev, const char *target)
{
	return t64_new_file(idmap, dir, dentry, mode, rdev, target, NULL);
}

static int t64_tmpfile(advfs_idmap_t *idmap, struct inode *dir,
    struct file *file, umode_t mode)
{
	int err = T64_SB(dir->i_sb)->jnl ? 0 : -EROFS;
	struct inode *inode;

	if (!err)
		err = t64_new_file(idmap, dir, NULL, mode, 0, NULL, &inode);
	if (!err) {
		/* This takes the link away */
		d_tmpfile(file, inode);
		unlock_new_inode(inode);
	}
	return finish_open_simple(file, err);
}

static int t64_mknod(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode, dev_t rdev)
{
	/* Tru64 would take it for a number of the old kind */
	if (!MAJOR(rdev) && MINOR(rdev) > 0xff)
		return -EINVAL;
	return t64_new_name(idmap, dir, dentry, mode, rdev, NULL);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
static int t64_create(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
#else
static int t64_create(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode, bool excl)
#endif
{
	return t64_new_name(idmap, dir, dentry, mode, 0, NULL);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
static struct dentry *t64_mkdir(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
{
	return ERR_PTR(t64_new_name(idmap, dir, dentry, mode | S_IFDIR, 0,
	    NULL));
}
#else
static int t64_mkdir(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
{
	return t64_new_name(idmap, dir, dentry, mode | S_IFDIR, 0, NULL);
}
#endif

static int t64_symlink(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, const char *target)
{
	return t64_new_name(idmap, dir, dentry, S_IFLNK | 0777, 0, target);
}

static int t64_link(struct dentry *old, struct inode *dir,
    struct dentry *dentry)
{
	struct inode *inode = d_inode(old);
	struct super_block *sb = dir->i_sb;
	struct timespec64 now;
	struct t64_slot slot;
	int err;

	/* All filesets of a domain have the same super block */
	if (T64_I(inode)->set != T64_I(dir)->set)
		return -EXDEV;
	err = t64_find_slot(dir, dentry->d_name.len, &slot);
	if (!err)
		err = t64_txn_begin(sb, LINK_CHANGES);
	if (err)
		return err;
	now = current_time(dir);
	err = t64_txn_name(dir, &slot, &dentry->d_name, inode, 0, now);
	if (!err)
		err = t64_txn_nlink(inode, inode->i_nlink + 1, now);
	if (!err && !inode->i_nlink)
		err = t64_txn_undelete(inode, dir);
	if (err) {
		t64_txn_abort(sb);
		return err;
	}
	t64_dir_changed(dir, 0, now);
	inode_set_ctime_to_ts(inode, now);
	inc_nlink(inode);
	T64_I(inode)->deleting = false;
	t64_txn_commit(sb);
	ihold(inode);
	d_instantiate(dentry, inode);
	return IS_DIRSYNC(dir) ? t64_jnl_sync(sb) : 0;
}

/* ------------------------------------------------------------------ */
/* The end of names                                                   */
/* ------------------------------------------------------------------ */

/* Can a directory lose a subdirectory? Its link count can be too small for that
 * on a damaged volume. */
static int t64_can_lose_dir(const struct inode *dir)
{
	return dir->i_nlink < 3 ? -EUCLEAN : 0;
}

/* Can a name of this file go? *nlink is how many it has then. */
static int t64_can_unname(struct inode *inode, u32 *nlink)
{
	if (!inode->i_nlink)
		return -EUCLEAN;
	*nlink = S_ISDIR(inode->i_mode) ? 0 : inode->i_nlink - 1;
	return *nlink ? 0 : t64_can_delete(inode);
}

static int t64_remove(struct inode *dir, struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	const bool is_dir = S_ISDIR(inode->i_mode);
	const int links = is_dir ? -1 : 0;
	struct super_block *sb = dir->i_sb;
	struct timespec64 now;
	struct t64_slot slot;
	u32 nlink;
	int err;

	err = t64_can_change_dir(dir);
	if (!err && is_dir)
		err = t64_can_lose_dir(dir);
	if (!err)
		err = t64_can_unname(inode, &nlink);
	if (!err)
		err = t64_find_entry(dir, &dentry->d_name, &slot);
	if (!err)
		err = t64_txn_begin(sb, UNLINK_CHANGES);
	if (err)
		return err;
	now = current_time(dir);
	err = t64_txn_remove_name(dir, &slot, inode);
	if (!err)
		err = t64_txn_dir_stat(dir, links, now);
	if (!err)
		err = t64_txn_nlink(inode, nlink, now);
	if (err) {
		t64_txn_abort(sb);
		return err;
	}
	t64_dir_changed(dir, links, now);
	t64_unnamed(inode, nlink, now);
	t64_txn_commit(sb);
	return IS_DIRSYNC(dir) ? t64_jnl_sync(sb) : 0;
}

static int t64_dir_is_empty(struct inode *dir)
{
	struct t64_slot slot;
	int err = t64_find_entry(dir, NULL, &slot);

	return err == -ENOENT ? 0 : err ? err : -ENOTEMPTY;
}

static int t64_rmdir(struct inode *dir, struct dentry *dentry)
{
	int err = t64_dir_is_empty(d_inode(dentry));

	return err ? err : t64_remove(dir, dentry);
}

/* ------------------------------------------------------------------ */
/* Other names                                                        */
/* ------------------------------------------------------------------ */

/* One of the two files in a rename: where its name is, and its new directory */
struct t64_moved {
	struct inode *dir, *inode;
	struct t64_slot slot;
	struct inode *to;
	struct t64_slot parent;		/* its entry "..", if that changes */
	bool new_parent;
};

static int t64_find_moved(struct t64_moved *m, const struct qstr *name)
{
	int err = t64_find_entry(m->dir, name, &m->slot);

	m->new_parent = S_ISDIR(m->inode->i_mode) && m->dir != m->to;
	if (!err && m->new_parent)
		err = t64_can_change_dir(m->inode);
	if (!err && m->new_parent)
		err = t64_find_entry(m->inode, &(struct qstr)QSTR_INIT("..", 2),
		    &m->parent);
	return err == -ENOENT ? -EUCLEAN : err;
}

/* The file knows its directory */
static int t64_txn_moved(const struct t64_moved *m, struct timespec64 now)
{
	struct t64_stat *st = t64_txn_stat(m->inode);

	if (IS_ERR(st))
		return PTR_ERR(st);
	st->ctime = cpu_to_le32(now.tv_sec);
	st->uctime = cpu_to_le32(now.tv_nsec);
	st->dir_tag = t64_tag_of(m->to);
	return m->new_parent ? t64_txn_replace(m->inode, &m->parent, m->dir,
	    m->to) : 0;
}

/* Two files get the name of each other */
static int t64_exchange(struct t64_moved *a, struct t64_moved *b)
{
	const int links = S_ISDIR(b->inode->i_mode) - S_ISDIR(a->inode->i_mode);
	struct super_block *sb = a->dir->i_sb;
	const bool same = a->dir == b->dir;
	struct timespec64 now;
	int err = 0;

	if (!same && links)
		err = t64_can_lose_dir(links < 0 ? a->dir : b->dir);
	if (!err)
		err = t64_txn_begin(sb, RENAME_CHANGES);
	if (err)
		return err;
	now = current_time(a->dir);
	err = t64_txn_replace(a->dir, &a->slot, a->inode, b->inode);
	if (!err)
		err = t64_txn_replace(b->dir, &b->slot, b->inode, a->inode);
	if (!err)
		err = t64_txn_moved(a, now);
	if (!err)
		err = t64_txn_moved(b, now);
	if (!err)
		err = t64_txn_dir_stat(a->dir, same ? 0 : links, now);
	if (!err && !same)
		err = t64_txn_dir_stat(b->dir, -links, now);
	if (err) {
		t64_txn_abort(sb);
		return err;
	}
	t64_dir_changed(a->dir, same ? 0 : links, now);
	if (!same)
		t64_dir_changed(b->dir, -links, now);
	inode_set_ctime_to_ts(a->inode, now);
	inode_set_ctime_to_ts(b->inode, now);
	t64_txn_commit(sb);
	return 0;
}

/* @m gets the name @name at @slot, which was that of @old if there is one */
/* @old: what had the new name. @whiteout: a file without a name, which gets the
 * old one. Both can be NULL. */
static int t64_move(struct t64_moved *m, const struct qstr *name,
    const struct t64_slot *slot, struct inode *old, struct inode *whiteout)
{
	const bool is_dir = S_ISDIR(m->inode->i_mode), same = m->dir == m->to;
	struct super_block *sb = m->dir->i_sb;
	int links = is_dir && !same;
	struct timespec64 now;
	u32 nlink = 0;
	int err = 0;

	if (old) {
		if (S_ISDIR(old->i_mode)) {
			links--;
			err = t64_can_lose_dir(m->to);
			if (!err)
				err = t64_dir_is_empty(old);
		}
		if (!err)
			err = t64_can_unname(old, &nlink);
	}
	if (!err && is_dir && !same)
		err = t64_can_lose_dir(m->dir);
	if (!err)
		err = t64_txn_begin(sb, RENAME_CHANGES +
		    (whiteout ? WHITEOUT_CHANGES : 0));
	if (err)
		return err;
	now = current_time(m->dir);
	/* The new name first: without the old one the free entries are others */
	if (old) {
		err = t64_txn_replace(m->to, slot, old, m->inode);
		if (!err)
			err = t64_txn_dir_stat(m->to, links, now);
		if (!err)
			err = t64_txn_nlink(old, nlink, now);
	} else {
		err = t64_txn_name(m->to, slot, name, m->inode, links, now);
	}
	if (!err && !whiteout)
		err = t64_txn_remove_name(m->dir, &m->slot, m->inode);
	if (!err && whiteout)
		err = t64_txn_replace(m->dir, &m->slot, m->inode, whiteout);
	if (!err && whiteout)
		err = t64_txn_nlink(whiteout, 1, now);
	if (!err && whiteout)
		err = t64_txn_undelete(whiteout, m->dir);
	if (!err && !same)
		err = t64_txn_dir_stat(m->dir, is_dir ? -1 : 0, now);
	if (!err)
		err = t64_txn_moved(m, now);
	if (err) {
		t64_txn_abort(sb);
		return err;
	}
	t64_dir_changed(m->to, links, now);
	if (!same)
		t64_dir_changed(m->dir, is_dir ? -1 : 0, now);
	inode_set_ctime_to_ts(m->inode, now);
	if (old)
		t64_unnamed(old, nlink, now);
	if (whiteout) {
		inode_set_ctime_to_ts(whiteout, now);
		set_nlink(whiteout, 1);
		T64_I(whiteout)->deleting = false;
	}
	t64_txn_commit(sb);
	return 0;
}

static int t64_rename(advfs_idmap_t *idmap, struct inode *old_dir,
    struct dentry *old_dentry, struct inode *new_dir,
    struct dentry *new_dentry, unsigned int flags)
{
	struct inode *old = d_inode(new_dentry);
	struct t64_moved a = { .dir = old_dir, .to = new_dir,
	    .inode = d_inode(old_dentry) };
	struct t64_moved b = { .dir = new_dir, .to = old_dir, .inode = old };
	struct inode *whiteout = NULL;
	struct t64_slot slot;
	int err;

	if (flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE | RENAME_WHITEOUT))
		return -EINVAL;
	if (T64_I(old_dir)->set != T64_I(new_dir)->set)
		return -EXDEV;
	/* The fileset has its number, and Tru64 looks for it in the root */
	if (a.inode->i_ino == T64_I(old_dir)->set->tags_tag ||
	    (old && old->i_ino == T64_I(old_dir)->set->tags_tag))
		return -EACCES;
	err = t64_can_change_dir(old_dir);
	if (!err)
		err = t64_can_change_dir(new_dir);
	if (!err && !old)
		err = t64_find_slot(new_dir, new_dentry->d_name.len, &slot);
	if (!err && old && !(flags & RENAME_EXCHANGE))
		err = t64_find_entry(new_dir, &new_dentry->d_name, &slot);
	if (!err)
		err = t64_find_moved(&a, &old_dentry->d_name);
	if (!err && (flags & RENAME_EXCHANGE))
		err = t64_find_moved(&b, &new_dentry->d_name);
	/* For overlayfs. If the rename fails, it is deleted like any other file
	 * without a name. */
	if (!err && (flags & RENAME_WHITEOUT)) {
		err = t64_new_file(idmap, old_dir, NULL,
		    S_IFCHR | WHITEOUT_MODE, WHITEOUT_DEV, NULL, &whiteout);
		if (!err) {
			clear_nlink(whiteout);
			unlock_new_inode(whiteout);
		}
	}
	if (err)
		return err;
	err = flags & RENAME_EXCHANGE ? t64_exchange(&a, &b) :
	    t64_move(&a, &new_dentry->d_name, &slot, old, whiteout);
	iput(whiteout);
	if (!err && (IS_DIRSYNC(old_dir) || IS_DIRSYNC(new_dir)))
		err = t64_jnl_sync(old_dir->i_sb);
	return err;
}

const struct inode_operations t64_rw_dir_iops = {
	.lookup		= t64_lookup,
	.create		= t64_create,
	.link		= t64_link,
	.unlink		= t64_remove,
	.symlink	= t64_symlink,
	.mkdir		= t64_mkdir,
	.rmdir		= t64_rmdir,
	.rename		= t64_rename,
	.mknod		= t64_mknod,
	.tmpfile	= t64_tmpfile,
	.getattr	= t64_getattr,
	.setattr	= t64_setattr,
	.listxattr	= t64_listxattr,
};
