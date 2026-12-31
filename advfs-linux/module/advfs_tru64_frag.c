// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_tru64_frag.c -- give back the ends of files that are in the frag file of
 * domains written by Tru64 UNIX.
 *
 * The last page of a small file can be a frag: 1 to 7 KB in the frag file of the
 * fileset. The module makes no new ones. Before the page of a frag changes, or
 * the file gets longer, it moves to a page of the file, as Tru64 does it too. So
 * the data in the frag file are never written, only the headers of its groups,
 * which are in the log. A header is in one page with data of other files.
 *
 * What a free frag has in it stays there, so it can still be read by those who
 * have looked for it before.
 */

#include "advfs_tru64.h"
#include <linux/bio.h>
#include <linux/unaligned.h>

#define NO_GROUP	U32_MAX
#define BAD_GROUP	1U		/* Tru64 has found it damaged */

/* The groups with free frags of one size, by their first page */
struct t64_frag_list {
	__le32 first, last;
};

/* The header of a group, for the current transaction to change */
static advfs_t64_frag_hdr_t *t64_txn_group(struct super_block *sb,
    const struct t64_set *set, u32 page, u32 kb)
{
	const advfs_tag_t set_tag = {
		.num = ADVFS_W32(set->tag),
		.seq = ADVFS_W32(set->tag_seq),
	};
	const advfs_tag_t tag = {
		.num = ADVFS_W32(set->frag_tag),
		.seq = ADVFS_W32(set->frag_seq),
	};
	advfs_t64_frag_hdr_t *h;
	u32 vd, blk, count;

	if (page % ADVFS_T64_FRAG_GRP_PGS ||
	    !t64_file_lookup(&set->frags, page, &vd, &blk, &count))
		return ERR_PTR(-EUCLEAN);
	h = t64_txn_page(sb, t64_vol(sb, vd), blk, &set_tag, &tag, page);
	if (IS_ERR(h))
		return h;
	/* Version 0 has another list, and is not in domains of version 4 */
	if (ADVFS_R32(h->self) != page || ADVFS_R32(h->fragType) != kb ||
	    ADVFS_R32(h->version) != 1)
		return ERR_PTR(-EUCLEAN);
	return h;
}

/* Is the list of a group right, and is this frag not in it? */
static bool t64_frag_in_use(const advfs_t64_frag_hdr_t *h, u32 slot, u32 kb)
{
	u32 left = ADVFS_R32((u32)h->freeFrags);
	u32 at = ADVFS_R16(h->freeList[0]);

	if (!slot || slot + kb > ADVFS_T64_FRAG_GRP_KB ||
	    left >= (ADVFS_T64_FRAG_GRP_KB - 1) / kb)
		return false;
	for (; left; left--) {
		if (!at || at >= ADVFS_T64_FRAG_GRP_KB ||
		    (at < slot + kb && slot < at + kb))
			return false;
		at = ADVFS_R16(h->freeList[at]);
	}
	return at == ADVFS_T64_FRAG_NULL;
}

/* This group has a free frag now. It is the last one in the list for the size. */
static int t64_txn_add_group(struct super_block *sb, const struct t64_set *set,
    advfs_t64_frag_hdr_t *h, u32 kb)
{
	struct t64_frag_list *list;
	struct t64_bfs_attr *attr;
	advfs_t64_frag_hdr_t *last;

	attr = t64_txn_rec(sb, false, set->attr_at, T64_BSR_BFS_ATTR,
	    sizeof(*attr) + (ADVFS_T64_FRAG_MAX + 1) * sizeof(*list));
	if (IS_ERR(attr))
		return PTR_ERR(attr);
	list = (struct t64_frag_list *)(attr + 1) + kb;
	if (list->last == cpu_to_le32(NO_GROUP)) {
		list->first = cpu_to_le32(ADVFS_R32(h->self));
	} else {
		last = t64_txn_group(sb, set, le32_to_cpu(list->last), kb);
		if (IS_ERR(last))
			return PTR_ERR(last);
		if (last == h || last->nextFreeGrp != ADVFS_W32(NO_GROUP))
			return -EUCLEAN;
		last->nextFreeGrp = h->self;
	}
	list->last = cpu_to_le32(ADVFS_R32(h->self));
	h->nextFreeGrp = ADVFS_W32(NO_GROUP);
	return 0;
}

/*
 * The current transaction gives the frag of a file back. It changes
 * T64_FRAG_CHANGES pages: two groups, the fileset, the stat data, and those of
 * t64_txn_count(). The caller does the same in memory, see t64_frag_gone().
 */
int t64_txn_free_frag(struct inode *inode)
{
	const struct t64_inode *ti = T64_I(inode);
	const u32 kb = ti->frag_kb, slot = ti->frag % ADVFS_T64_FRAG_GRP_KB;
	const u32 page = ti->frag / ADVFS_T64_FRAG_GRP_KB *
	    ADVFS_T64_FRAG_GRP_PGS;
	struct super_block *sb = inode->i_sb;
	advfs_t64_frag_hdr_t *h;
	struct t64_stat *st;
	int err = 0;

	h = t64_txn_group(sb, ti->set, page, kb);
	if (IS_ERR(h)) {
		err = PTR_ERR(h);
	} else if (h->lastFreeFrag == ADVFS_W32(BAD_GROUP)) {
		;	/* nobody gets a frag of this one */
	} else if (!t64_frag_in_use(h, slot, kb)) {
		err = -EUCLEAN;
	} else {
		h->freeList[slot] = h->freeList[0];
		h->freeList[0] = ADVFS_W16(slot);
		if (!h->freeFrags)
			err = t64_txn_add_group(sb, ti->set, h, kb);
		h->freeFrags = ADVFS_W32(ADVFS_R32((u32)h->freeFrags) + 1);
	}
	if (err == -EUCLEAN)
		advfs_corrupt(sb, "the frag file of %s is damaged at %u, for file %lu\n",
		    ti->set->name, ti->frag, (unsigned long)inode->i_ino);
	if (!err)
		err = t64_txn_count(inode, -(s64)kb * (1024 / T64_BLK), 0);
	if (err)
		return err;
	st = t64_txn_stat(inode);
	if (IS_ERR(st))
		return PTR_ERR(st);
	st->frag = 0;
	st->frag_type = 0;
	st->frag_page = 0;
	return 0;
}

/* With map_lock, after the map has the page that the frag was moved to */
void t64_frag_gone(struct inode *inode)
{
	struct t64_inode *ti = T64_I(inode);

	inode_sub_bytes(inode, ti->frag_kb * 1024);
	/* With t64_frag_size() */
	smp_store_release(&ti->frag_kb, 0);
}

/* A page of the file at @blk gets what is in the frag, and zeros */
int t64_copy_frag(struct inode *inode, struct t64_vol *vol, u32 blk)
{
	const struct t64_inode *ti = T64_I(inode);
	struct super_block *sb = inode->i_sb;
	loff_t len = i_size_read(inode) - (loff_t)ti->frag_page * ADVFS_PGSZ;
	u32 kb, vd, from, count;
	u8 *buf;
	int err = 0;

	buf = kzalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	for (kb = 0; kb < ti->frag_kb && !err; kb++) {
		u32 slot = ti->frag + kb;

		if (t64_file_lookup(&ti->set->frags, slot / 8, &vd, &from,
		    &count))
			err = t64_page_read(t64_vol(sb, vd), from,
			    slot % 8 * 1024, buf + kb * 1024, 1024);
		else
			err = -EUCLEAN;
	}
	/* Not what is behind the end */
	len = clamp_t(loff_t, len, 0, ADVFS_PGSZ);
	memset(buf + len, 0, ADVFS_PGSZ - len);
	if (!err)
		err = bdev_rw_virt(vol->bdev, blk, buf, ADVFS_PGSZ,
		    REQ_OP_WRITE | REQ_SYNC);
	kfree(buf);
	return err;
}

/* The end of a file is cut off, and with it the frag. With map_lock. */
int t64_drop_frag(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct t64_stat *st;
	int err;

	err = t64_txn_begin(sb, T64_FRAG_CHANGES);
	if (err)
		return err;
	err = t64_txn_free_frag(inode);
	st = err ? ERR_PTR(err) : t64_txn_stat(inode);
	if (IS_ERR(st)) {
		t64_txn_abort(sb);
		return PTR_ERR(st);
	}
	T64_I(inode)->stored_size = t64_disk_size(inode);
	put_unaligned_le64(T64_I(inode)->stored_size, &st->size);
	t64_txn_commit(sb);
	t64_frag_gone(inode);
	return 0;
}

/*
 * A file whose frag has something at @end or before it gets a page for it. Called
 * with the inode lock, before a change of the size.
 */
int t64_move_frag(struct inode *inode, loff_t end)
{
	const struct t64_inode *ti = T64_I(inode);
	const u32 page = ti->frag_page;

	if (!t64_frag_size(ti) || end <= (loff_t)page * ADVFS_PGSZ)
		return 0;
	return t64_fill(inode, page, 1, (loff_t)page * ADVFS_PGSZ);
}
