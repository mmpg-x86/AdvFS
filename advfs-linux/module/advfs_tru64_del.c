// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_tru64_del.c -- delete files in domains written by Tru64 UNIX.
 *
 * The transaction that removes the last name of a file marks its tag as not in
 * use, and puts its first mcell on the deferred delete list of the volume. The
 * file can still be open, so it keeps all that it has. When nobody uses it any
 * more its blocks and mcells are freed, in as many transactions as that takes.
 * The last one takes the file off the list, and only then its tag can be used
 * again, with the next sequence number.
 *
 * After a crash the list has the files that were not finished. The next mount
 * for writing does that, and Tru64 does it too.
 *
 * A file from O_TMPFILE is made in this state, and leaves it if it gets a name.
 *
 * The list is doubly linked, from the record BSR_DEF_DEL_MCELL_LIST in the first
 * mcell of the BMT through the records BSR_XTNTS. 0 is the end.
 */

#include "advfs_tru64.h"
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>

#define MARK_CHANGES	4	/* pages: list, its first file, this file, tag */
#define CHAIN_MCELLS	10U	/* that one transaction frees */
#define FREE_CHANGES	(CHAIN_MCELLS + 10)

/* ------------------------------------------------------------------ */
/* The list                                                           */
/* ------------------------------------------------------------------ */

/* The next mcell and the one before, for the current transaction. 0: the head. */
static __le32 *t64_txn_links(struct super_block *sb, u32 mcid)
{
	const struct t64_mcell_at at = { .vd = 1, .mcid = mcid };
	struct t64_xtnts *xr;

	if (!mcid)
		return t64_txn_rec(sb, false, at, T64_BSR_DEL_LIST,
		    2 * sizeof(__le32));
	xr = t64_txn_rec(sb, false, at, T64_BSR_XTNTS, sizeof(*xr));
	return IS_ERR(xr) ? ERR_CAST(xr) : xr->del_link;
}

static int t64_txn_list_add(struct super_block *sb, u32 mcid)
{
	__le32 *head = t64_txn_links(sb, 0), *me, *next;

	if (IS_ERR(head))
		return PTR_ERR(head);
	me = t64_txn_links(sb, mcid);
	if (IS_ERR(me))
		return PTR_ERR(me);
	if (head[0]) {
		next = t64_txn_links(sb, le32_to_cpu(head[0]));
		if (IS_ERR(next))
			return PTR_ERR(next);
		next[1] = cpu_to_le32(mcid);
	}
	me[0] = head[0];
	me[1] = 0;
	head[0] = cpu_to_le32(mcid);
	return 0;
}

static int t64_txn_list_del(struct super_block *sb, u32 mcid)
{
	__le32 *me = t64_txn_links(sb, mcid), *prev, *next;

	if (IS_ERR(me))
		return PTR_ERR(me);
	prev = t64_txn_links(sb, le32_to_cpu(me[1]));
	if (IS_ERR(prev))
		return PTR_ERR(prev);
	if (prev[0] != cpu_to_le32(mcid))
		return -EUCLEAN;
	if (me[0]) {
		next = t64_txn_links(sb, le32_to_cpu(me[0]));
		if (IS_ERR(next))
			return PTR_ERR(next);
		if (next[1] != cpu_to_le32(mcid))
			return -EUCLEAN;
		next[1] = me[1];
	}
	prev[0] = me[0];
	return 0;
}

/* ------------------------------------------------------------------ */
/* One file                                                           */
/* ------------------------------------------------------------------ */

/* Can all that this file has be freed? */
int t64_can_delete(struct inode *inode)
{
	struct t64_inode *ti = T64_I(inode);
	struct t64_mcell_at at = { .vd = ti->vd, .mcid = ti->mcid };
	const struct t64_xtnts *xr;
	struct t64_mcell *mc;
	int err = 0;

	/* The fileset has its number */
	if (inode->i_ino == ti->set->tags_tag)
		return -EACCES;
	if (ti->doubtful)
		return -EUCLEAN;
	/* A part of a page could have more names */
	if (S_ISDIR(inode->i_mode) && i_size_read(inode) % ADVFS_PGSZ)
		return -EUCLEAN;
	/* The index of a directory cannot be freed yet */
	if (ti->file.map.stripes > 1 || ti->file.map.striped ||
	    ti->indexed || ti->vd != 1 || t64_is_quota(ti))
		return -EOPNOTSUPP;
	/* Its place on the list of deleted files is in that record, so the
	 * mcell with it has to be the last one that is freed */
	mc = kmalloc(sizeof(*mc), GFP_NOFS);
	if (!mc)
		return -ENOMEM;
	xr = t64_find_rec_at(inode->i_sb, false, &at, T64_BSR_XTNTS,
	    sizeof(*xr), NULL, mc);
	if (IS_ERR(xr))
		err = PTR_ERR(xr) == -ENODATA ? -EUCLEAN : PTR_ERR(xr);
	else if (at.mcid != ti->mcid)
		err = -EOPNOTSUPP;
	kfree(mc);
	if (err)
		return err;

	/* No block of a reserved file may get free. A write through a mapping
	 * can still give the file more blocks, but not such ones. */
	mutex_lock(&ti->map_lock);
	err = t64_check_data(inode->i_sb, &ti->file.map);
	mutex_unlock(&ti->map_lock);
	return err;
}

/* The last name of a file goes in this transaction. Changes MARK_CHANGES pages.
 * After its end the caller sets ti->deleting. */
int t64_txn_delete(struct inode *inode)
{
	const struct t64_inode *ti = T64_I(inode);
	const struct t64_mcell_at at = { .vd = ti->vd, .mcid = ti->mcid };
	struct super_block *sb = inode->i_sb;
	struct t64_bf_attr *attr;
	struct t64_xtnts *xr;
	int err;

	attr = t64_txn_rec(sb, false, at, T64_BSR_ATTR, sizeof(*attr));
	if (IS_ERR(attr))
		return PTR_ERR(attr);
	if (attr->state != cpu_to_le32(T64_BSRA_VALID))
		return -EUCLEAN;
	attr->state = cpu_to_le32(T64_BSRA_DELETING);
	xr = t64_txn_rec(sb, false, at, T64_BSR_XTNTS, sizeof(*xr));
	if (IS_ERR(xr))
		return PTR_ERR(xr);
	/* Tru64 begins there to free the blocks */
	memset(xr->del_rst, 0, sizeof(xr->del_rst));
	err = t64_txn_unuse_tag(sb, ti->set, inode->i_ino, inode->i_generation);
	return err ? err : t64_txn_list_add(sb, ti->mcid);
}

/*
 * A file from O_TMPFILE, or a whiteout, gets its first name in this transaction,
 * in @dir. Until now it was a deleted file that is open. Changes MARK_CHANGES pages. After its
 * end the caller clears ti->deleting.
 */
int t64_txn_undelete(struct inode *inode, struct inode *dir)
{
	const struct t64_inode *ti = T64_I(inode);
	const struct t64_mcell_at at = { .vd = ti->vd, .mcid = ti->mcid };
	struct super_block *sb = inode->i_sb;
	struct t64_bf_attr *attr;
	struct t64_stat *st;
	__le32 *me;
	int err;

	attr = t64_txn_rec(sb, false, at, T64_BSR_ATTR, sizeof(*attr));
	if (IS_ERR(attr))
		return PTR_ERR(attr);
	if (attr->state != cpu_to_le32(T64_BSRA_DELETING))
		return -EUCLEAN;
	attr->state = cpu_to_le32(T64_BSRA_VALID);
	err = t64_txn_list_del(sb, ti->mcid);
	if (err)
		return err;
	me = t64_txn_links(sb, ti->mcid);
	if (IS_ERR(me))
		return PTR_ERR(me);
	me[0] = me[1] = 0;
	/* It can have been opened in another directory */
	st = t64_txn_stat(inode);
	if (IS_ERR(st))
		return PTR_ERR(st);
	st->dir_tag.num = cpu_to_le32((u32)dir->i_ino);
	st->dir_tag.seq = cpu_to_le32(dir->i_generation);
	return t64_txn_reuse_tag(sb, ti->set, inode->i_ino,
	    inode->i_generation);
}

/* The blocks are free. Free the mcells, the last ones together with the tag. */
static int t64_free_some(struct inode *inode, bool *done)
{
	const struct t64_inode *ti = T64_I(inode);
	const struct t64_mcell_at first = { .vd = ti->vd, .mcid = ti->mcid };
	struct super_block *sb = inode->i_sb;
	const struct t64_mcell *more;
	struct t64_mcell_at at;
	struct t64_xtnts *xr;
	struct t64_mcell *mc;
	u32 n;
	int err;

	err = t64_txn_begin(sb, FREE_CHANGES);
	if (err)
		return err;
	mc = t64_txn_mcell(sb, false, &first);
	err = PTR_ERR_OR_ZERO(mc);
	for (n = 0; !err && n < CHAIN_MCELLS && mc->next_vd; n++) {
		at.vd = le16_to_cpu(mc->next_vd);
		at.mcid = le32_to_cpu(mc->next_mcid);
		more = t64_txn_mcell(sb, false, &at);
		err = PTR_ERR_OR_ZERO(more);
		/* A free one has no tag, so this also ends in a loop */
		if (!err && (at.mcid == first.mcid ||
		    memcmp(&more->tag, &mc->tag, sizeof(mc->tag)) ||
		    memcmp(&more->set_tag, &mc->set_tag, sizeof(mc->set_tag))))
			err = -EUCLEAN;
		if (err)
			break;
		mc->next_vd = more->next_vd;
		mc->next_mcid = more->next_mcid;
		err = t64_free_mcell(sb, &at);
	}
	*done = !err && !mc->next_vd;
	if (*done) {
		xr = t64_txn_rec(sb, false, first, T64_BSR_XTNTS, sizeof(*xr));
		err = PTR_ERR_OR_ZERO(xr);
		if (!err && xr->chain_vd) {
			/* Extent records without blocks, which t64_cut() did
			 * not have to change. They are freed like the rest. */
			mc->next_vd = cpu_to_le16(le32_to_cpu(xr->chain_vd));
			mc->next_mcid = xr->chain_mcid;
			xr->chain_vd = 0;
			xr->chain_mcid = 0;
			*done = false;
		}
	}
	if (*done) {
		if (!err)
			err = t64_txn_list_del(sb, first.mcid);
		if (!err)
			err = t64_free_mcell(sb, &first);
		if (!err)
			err = t64_txn_free_tag(sb, ti->set, inode->i_ino,
			    inode->i_generation);
		if (!err)
			err = t64_txn_count(inode, 0, -1);
	}
	if (err)
		t64_txn_abort(sb);
	else
		t64_txn_commit(sb);
	return err;
}

/* Nobody uses the deleted file any more, and the page cache has nothing of it */
void t64_delete_inode(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	unsigned int nofs;
	bool done = false;
	int err;

	/* This can be in the reclaim of memory */
	nofs = memalloc_nofs_save();
	sb_start_intwrite(sb);
	i_size_write(inode, 0);
	err = t64_cut(inode, 0);
	while (!err && !done) {
		err = t64_free_some(inode, &done);
		cond_resched();
	}
	sb_end_intwrite(sb);
	memalloc_nofs_restore(nofs);
	if (err == -EUCLEAN)
		advfs_corrupt(sb, "the deleted file %lu of %s is damaged\n",
		    (unsigned long)inode->i_ino, T64_I(inode)->set->name);
	if (err && !t64_is_shutdown(sb))
		advfs_err(sb, "the space of the deleted file %lu of %s is not free yet: %d\n",
		    (unsigned long)inode->i_ino, T64_I(inode)->set->name, err);
}

/* ------------------------------------------------------------------ */
/* After a crash                                                      */
/* ------------------------------------------------------------------ */

static struct t64_set *t64_find_set(struct super_block *sb, u32 tag)
{
	struct t64_sb *ts = T64_SB(sb);
	u32 i;

	for (i = 0; i < ts->set_count; i++) {
		if (ts->sets[i].tag == tag && !ts->sets[i].bad)
			return &ts->sets[i];
	}
	return NULL;
}

/* Tru64 also has files here whose tag is free already, and blocks that were cut
 * off from a file. Those stay for it. */
static int t64_finish_one(struct super_block *sb, u32 mcid,
    const struct t64_mcell *mc)
{
	struct t64_set *set = t64_find_set(sb, le32_to_cpu(mc->set_tag.num));
	const struct t64_bf_attr *attr;
	struct t64_mcell_at at = { .vd = 1, .mcid = mcid };
	struct t64_mcell *tmp;
	struct inode *inode;
	bool deleting;
	int err;

	if (!set)
		return -EUCLEAN;
	tmp = kmalloc(sizeof(*tmp), GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	attr = t64_find_rec_at(sb, false, &at, T64_BSR_ATTR, sizeof(*attr),
	    NULL, tmp);
	deleting = !IS_ERR(attr) &&
	    attr->state == cpu_to_le32(T64_BSRA_DELETING);
	kfree(tmp);
	if (!deleting)
		return -EOPNOTSUPP;

	inode = new_inode(sb);
	if (!inode)
		return -ENOMEM;
	T64_I(inode)->set = set;
	T64_I(inode)->deleting = true;
	inode->i_ino = le32_to_cpu(mc->tag.num);
	inode->i_generation = le32_to_cpu(mc->tag.seq);
	err = t64_fill_inode(inode, 1, mcid);
	if (!err)
		err = t64_can_delete(inode);
	if (err)
		T64_I(inode)->deleting = false;
	clear_nlink(inode);
	iput(inode);
	return err;
}

/* The files that were deleted before a crash. The domain is writable already. */
void t64_finish_deleted(struct super_block *sb)
{
	struct t64_mcell_at at = { .vd = 1, .mcid = 0 };
	const struct t64_xtnts *xr;
	const __le32 *head;
	struct t64_mcell *mc;
	u32 mcid, next, n, left = 0;
	int err;

	mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	if (!mc)
		return;
	head = t64_find_rec_at(sb, false, &at, T64_BSR_DEL_LIST,
	    2 * sizeof(*head), NULL, mc);
	err = PTR_ERR_OR_ZERO(head);
	mcid = err ? 0 : le32_to_cpu(head[0]);
	for (n = 0; mcid && !err; n++, mcid = next) {
		at.mcid = mcid;
		xr = t64_find_rec_at(sb, false, &at, T64_BSR_XTNTS, sizeof(*xr),
		    NULL, mc);
		err = PTR_ERR_OR_ZERO(xr);
		if (!err && (at.mcid != mcid || n > T64_SB(sb)->vol[1]->clusters))
			err = -EUCLEAN;
		if (!err && fatal_signal_pending(current))
			err = -EINTR;
		if (err)
			break;
		next = le32_to_cpu(xr->del_link[0]);
		if (t64_finish_one(sb, mcid, mc))
			left++;
		cond_resched();
	}
	kfree(mc);
	if (err)
		advfs_warn(sb, "the list of deleted files is damaged: %d. Their space stays in use\n",
		    err);
	else if (left)
		advfs_warn(sb, "%u deleted files keep their space, only Tru64 can free it\n",
		    left);
}
