// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_tru64_write.c -- change files in domains written by Tru64 UNIX.
 *
 * Only with the mount option tru64_write. So far this can write to blocks that a
 * file has, and change its mode and times. It cannot get or free blocks, make
 * files or remove them. These calls get EOPNOTSUPP, or what the VFS returns
 * without a function for them.
 *
 * Data go to their blocks through the page cache, without the log. All metadata
 * are changed in transactions, see advfs_tru64_jnl.c.
 */

#include "advfs_tru64.h"
#include <linux/blkdev.h>
#include <linux/filelock.h>
#include <linux/iomap.h>
#include <linux/pagemap.h>
#include <linux/sort.h>
#include <linux/splice.h>
#include <linux/unaligned.h>
#include <linux/writeback.h>

/*
 * A record in the mcells of a file from @at on, to be changed by the current
 * transaction.
 */
static void *t64_txn_rec(struct super_block *sb, bool rsvd,
    struct t64_mcell_at at, u8 type, size_t min)
{
	advfs_tag_t set_tag, tag;
	struct t64_mcell *mc;
	const void *rec;
	size_t off;
	u8 *page;
	u32 blk;
	int err;

	mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	if (!mc)
		return ERR_PTR(-ENOMEM);
	rec = t64_find_rec_at(sb, rsvd, &at, type, min, NULL, mc);
	if (IS_ERR(rec)) {
		kfree(mc);
		return ERR_PTR(PTR_ERR(rec) == -ENODATA ? -EUCLEAN :
		    PTR_ERR(rec));
	}
	off = (const u8 *)rec - (const u8 *)mc;
	kfree(mc);

	err = t64_mcell_blk(sb, rsvd, at.vd, at.mcid, &blk);
	if (err)
		return ERR_PTR(err);
	set_tag.num = ADVFS_W32(T64_ROOT_SET);
	tag.num = ADVFS_W32(-(at.vd * T64_RSVD_TAGS + (rsvd ? T64_CELL_BMT0 :
	    T64_CELL_BMT)));
	set_tag.seq = tag.seq = 0;
	page = t64_txn_page(sb, t64_vol(sb, at.vd), blk, &set_tag, &tag,
	    at.mcid >> 5);
	return IS_ERR(page) ? page : page + T64_MCELL_OFF(at.mcid) + off;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

/* Tru64 logs the data of some files. That is not possible here yet. */
bool t64_can_overwrite(const struct t64_inode *ti)
{
	return T64_SB(ti->vfs_inode.i_sb)->jnl && !ti->logged &&
	    ti->file.map.stripes <= 1;
}

static ssize_t t64_writeback_range(struct iomap_writepage_ctx *wpc,
    struct folio *folio, u64 offset, unsigned int len, u64 end_pos)
{
	const struct iomap *iomap = &wpc->iomap;
	int err;

	if (iomap->type != IOMAP_MAPPED || offset < iomap->offset ||
	    offset >= iomap->offset + iomap->length) {
		wpc->iomap.flags = 0;
		err = t64_iomap_begin(wpc->inode, offset, len, 0, &wpc->iomap,
		    NULL);
		if (err)
			return err;
	}
	return iomap_add_to_ioend(wpc, folio, offset, end_pos, len);
}

static const struct iomap_writeback_ops t64_writeback_ops = {
	.writeback_range  = t64_writeback_range,
	.writeback_submit = iomap_ioend_writeback_submit,
};

static int t64_writepages(struct address_space *mapping,
    struct writeback_control *wbc)
{
	struct iomap_writepage_ctx wpc = {
		.inode = mapping->host,
		.wbc   = wbc,
		.ops   = &t64_writeback_ops,
	};

	return iomap_writepages(&wpc);
}

const struct address_space_operations t64_rw_aops = {
	.read_folio	= t64_read_folio,
	.readahead	= t64_readahead,
	.writepages	= t64_writepages,
	.dirty_folio	= iomap_dirty_folio,
	.release_folio	= iomap_release_folio,
	.invalidate_folio = iomap_invalidate_folio,
	.migrate_folio	= filemap_migrate_folio,
	.is_partially_uptodate = iomap_is_partially_uptodate,
	.error_remove_folio = generic_error_remove_folio,
};

static ssize_t t64_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	ssize_t ret;

	if (!t64_can_overwrite(T64_I(inode)))
		return -EOPNOTSUPP;
	inode_lock(inode);
	ret = generic_write_checks(iocb, from);
	if (ret <= 0)
		goto out;
	/* No blocks for a longer file yet */
	if (ret > i_size_read(inode) - iocb->ki_pos) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	ret = file_remove_privs(iocb->ki_filp);
	if (!ret)
		ret = file_update_time(iocb->ki_filp);
	if (!ret)
		ret = iomap_file_buffered_write(iocb, from, T64_IOMAP, NULL,
		    NULL);
out:
	inode_unlock(inode);
	return ret > 0 ? generic_write_sync(iocb, ret) : ret;
}

/* The inode lock can be held */
int t64_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct inode *inode = file->f_mapping->host;
	int err, ret;

	if (!T64_SB(inode->i_sb)->jnl)
		return 0;
	ret = file_write_and_wait_range(file, start, end);
	if (ret)
		return ret;
	ret = sync_inode_metadata(inode, 1);
	err = t64_jnl_sync(inode->i_sb);
	ret = ret ? ret : err;
	/* The inode can have been written before, with an error */
	err = file_check_and_advance_wb_err(file);
	return ret ? ret : err;
}

static vm_fault_t t64_page_mkwrite(struct vm_fault *vmf)
{
	struct file *file = vmf->vma->vm_file;
	struct super_block *sb = file_inode(file)->i_sb;
	vm_fault_t ret;

	sb_start_pagefault(sb);
	file_update_time(file);
	filemap_invalidate_lock_shared(file->f_mapping);
	ret = iomap_page_mkwrite(vmf, T64_IOMAP, NULL);
	filemap_invalidate_unlock_shared(file->f_mapping);
	sb_end_pagefault(sb);
	return ret;
}

static const struct vm_operations_struct t64_file_vm_ops = {
	.fault		= filemap_fault,
	.map_pages	= filemap_map_pages,
	.page_mkwrite	= t64_page_mkwrite,
};

static int t64_file_mmap(struct file *file, struct vm_area_struct *vma)
{
	if (!t64_can_overwrite(T64_I(file_inode(file)))) {
		if ((vma->vm_flags & VM_SHARED) &&
		    (vma->vm_flags & VM_MAYWRITE))
			return -EOPNOTSUPP;
		return generic_file_mmap(file, vma);
	}
	file_accessed(file);
	vma->vm_ops = &t64_file_vm_ops;
	return 0;
}

const struct file_operations t64_rw_file_fops = {
	.llseek		= t64_llseek,
	.read_iter	= generic_file_read_iter,
	.write_iter	= t64_write_iter,
	.mmap		= t64_file_mmap,
	.fsync		= t64_fsync,
	.splice_read	= filemap_splice_read,
	.splice_write	= iter_file_splice_write,
	.setlease	= generic_setlease,
};

/* The property list can have an ACL, which has a copy of the mode */
static int t64_no_properties(struct inode *inode)
{
	const struct t64_inode *ti = T64_I(inode);
	struct t64_mcell *mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	const void *rec;

	if (!mc)
		return -ENOMEM;
	rec = t64_find_in_chain(inode->i_sb, false, ti->vd, ti->mcid,
	    T64_BSR_PROPLIST_HEAD, 0, NULL, mc);
	kfree(mc);
	if (!IS_ERR(rec))
		return -EOPNOTSUPP;
	return PTR_ERR(rec) == -ENODATA ? 0 : PTR_ERR(rec);
}

int t64_setattr(advfs_idmap_t *idmap, struct dentry *dentry,
    struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	int err;

	err = setattr_prepare(idmap, dentry, attr);
	if (err)
		return err;
	if ((attr->ia_valid & ATTR_SIZE) &&
	    attr->ia_size != i_size_read(inode))
		return -EOPNOTSUPP;
	/* The owner has the blocks in the quota files, which stay the same */
	if (i_uid_needs_update(idmap, attr, inode) ||
	    i_gid_needs_update(idmap, attr, inode))
		return -EOPNOTSUPP;
	if ((attr->ia_valid & ATTR_MODE) && attr->ia_mode != inode->i_mode) {
		err = t64_no_properties(inode);
		if (err)
			return err;
	}
	setattr_copy(idmap, inode, attr);
	mark_inode_dirty(inode);
	return 0;
}

/* The stat data */
static int t64_store_inode(struct inode *inode)
{
	const struct t64_inode *ti = T64_I(inode);
	const struct t64_mcell_at at = { .vd = ti->vd, .mcid = ti->mcid };
	struct super_block *sb = inode->i_sb;
	struct timespec64 ts;
	struct t64_stat *st;
	int err;

	if (!T64_SB(sb)->jnl)
		return -EROFS;
	err = t64_txn_begin(sb, 1);
	if (err)
		return err;
	st = t64_txn_rec(sb, false, at, T64_BMTR_FS_STAT, sizeof(*st));
	if (IS_ERR(st)) {
		t64_txn_abort(sb);
		return PTR_ERR(st);
	}
	st->mode = cpu_to_le32(inode->i_mode);
	ts = inode_get_atime(inode);
	st->atime = cpu_to_le32(ts.tv_sec);
	st->uatime = cpu_to_le32(ts.tv_nsec);
	ts = inode_get_mtime(inode);
	st->mtime = cpu_to_le32(ts.tv_sec);
	st->umtime = cpu_to_le32(ts.tv_nsec);
	ts = inode_get_ctime(inode);
	st->ctime = cpu_to_le32(ts.tv_sec);
	st->uctime = cpu_to_le32(ts.tv_nsec);
	t64_txn_commit(sb);
	return 0;
}

int t64_write_inode(struct inode *inode, struct writeback_control *wbc)
{
	int err = t64_store_inode(inode);

	if (err) {
		/* See advfs_write_inode() */
		__filemap_set_wb_err(inode->i_mapping, err);
		errseq_set(&inode->i_sb->s_wb_err, err);
		if (err == -ENOMEM)
			mark_inode_dirty(inode);
	}
	return err;
}

/* ------------------------------------------------------------------ */
/* The domain                                                         */
/* ------------------------------------------------------------------ */

int t64_sync_fs(struct super_block *sb, int wait)
{
	return wait && T64_SB(sb)->jnl ? t64_jnl_sync(sb) : 0;
}

/* A copy of the volumes that is made now needs no recovery */
int t64_freeze_fs(struct super_block *sb)
{
	return T64_SB(sb)->jnl ? t64_jnl_clean(sb) : 0;
}

/*
 * The volume says if it is mounted, with a new number for each mount. As in
 * Tru64 this does not go through the log. Programs that find DISMOUNTED do not
 * look there, so with that all changes have to be in their places before, and
 * MOUNTED comes before the first one.
 */
static int t64_set_state(struct super_block *sb, u32 state)
{
	struct t64_mcell_at at = { .vd = 1, .mcid = T64_CELL_BMT0 };
	struct t64_vol *vol = t64_vol(sb, 1);
	struct t64_vd_attr *va;
	struct t64_mcell *mc;
	struct timespec64 now;
	struct t64_buf *b;
	const void *rec;
	void *page;
	size_t off;
	u32 blk;
	int err;

	err = T64_SB(sb)->jnl ? t64_jnl_clean(sb) : 0;
	if (err)
		return err;
	page = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	err = -ENOMEM;
	if (!page || !mc)
		goto out;
	rec = t64_find_rec_at(sb, true, &at, T64_BSR_VD_ATTR, sizeof(*va),
	    NULL, mc);
	err = PTR_ERR_OR_ZERO(rec);
	if (!err)
		err = t64_mcell_blk(sb, true, at.vd, at.mcid, &blk);
	if (err)
		goto out;
	b = t64_buf_get(vol, blk);
	err = PTR_ERR_OR_ZERO(b);
	if (err)
		goto out;
	off = T64_MCELL_OFF(at.mcid) + ((const u8 *)rec - (const u8 *)mc);
	ktime_get_real_ts64(&now);
	spin_lock(&b->lock);
	va = (struct t64_vd_attr *)(b->data + off);
	va->state = cpu_to_le32(state);
	if (state == T64_VD_MOUNTED) {
		va->mnt_id[0] = cpu_to_le32(now.tv_sec);
		va->mnt_id[1] = cpu_to_le32(now.tv_nsec / 1000);
	}
	memcpy(page, b->data, ADVFS_PGSZ);
	spin_unlock(&b->lock);
	t64_buf_put(b);
	err = bdev_rw_virt(vol->bdev, blk, page, ADVFS_PGSZ,
	    REQ_OP_WRITE | REQ_SYNC | REQ_META | REQ_PREFLUSH | REQ_FUA);
out:
	kfree(mc);
	kfree(page);
	if (err)
		advfs_err(sb, "cannot mark the volume as %smounted: %d\n",
		    state == T64_VD_MOUNTED ? "" : "un", err);
	return err;
}

static int t64_cmp_ext(const void *a, const void *b)
{
	return cmp_int(((const struct t64_ext *)a)->blk,
	    ((const struct t64_ext *)b)->blk);
}

/* A reserved file must have blocks for all of its pages, each only once */
static int t64_add_reserved(struct super_block *sb, u32 cell,
    struct t64_ext **all, u32 *count)
{
	struct t64_map map = {};
	const struct t64_list *l;
	struct t64_ext *e;
	u32 i;
	int err;

	err = t64_load_map(sb, true, 1, cell, &map);
	if (err)
		return err;
	err = -EUCLEAN;
	if (map.stripes != 1 || map.stripe->count < 2)
		goto out;
	l = map.stripe;
	e = kvrealloc(*all, array_size(*count + l->count, sizeof(*e)),
	    GFP_KERNEL);
	err = -ENOMEM;
	if (!e)
		goto out;
	*all = e;
	e += *count;
	for (i = 0; i < l->count - 1; i++, e++) {
		err = -EUCLEAN;
		if (l->e[i].blk == T64_XTNT_TERM ||
		    l->e[i].blk == T64_PERM_HOLE)
			goto out;
		e->blk = l->e[i].blk;
		e->page = l->e[i + 1].page - l->e[i].page;
		e->vd = cell;
		++*count;
	}
	err = 0;
out:
	t64_map_free(&map);
	return err;
}

/*
 * Can data of a file be written without damage to the reserved files? They were
 * checked when the domain became writable.
 */
int t64_check_data(struct super_block *sb, const struct t64_map *map)
{
	const struct t64_sb *ts = T64_SB(sb);
	u32 i, k;

	for (i = 0; i < map->stripes; i++) {
		const struct t64_list *l = &map->stripe[i];

		for (k = 0; k + 1 < l->count; k++) {
			u32 blk = l->e[k].blk, lo = 0, hi = ts->rsvd_count;
			u64 end = blk + (u64)(l->e[k + 1].page - l->e[k].page) *
			    T64_PG_BLKS;

			if (blk == T64_XTNT_TERM || blk == T64_PERM_HOLE)
				continue;
			/* The first one that ends behind the block */
			while (lo < hi) {
				u32 mid = (lo + hi) / 2;

				if (ts->rsvd[mid].blk +
				    (u64)ts->rsvd[mid].page * T64_PG_BLKS > blk)
					hi = mid;
				else
					lo = mid + 1;
			}
			if (lo < ts->rsvd_count && ts->rsvd[lo].blk < end)
				return -EUCLEAN;
		}
	}
	return 0;
}

static int t64_check_reserved(struct super_block *sb)
{
	const struct t64_vol *vol = t64_vol(sb, 1);
	struct t64_sb *ts = T64_SB(sb);
	struct t64_ext *all = NULL;
	u32 cell, i, count = 0;
	u64 end = 0;
	int err;

	for (cell = 0; cell < T64_RSVD_TAGS; cell++) {
		err = t64_add_reserved(sb, cell, &all, &count);
		if (err) {
			advfs_err(sb, "reserved file %u is damaged: %d\n", cell,
			    err);
			goto out;
		}
	}
	sort(all, count, sizeof(*all), t64_cmp_ext, NULL);
	for (i = 0; i < count; i++) {
		if (all[i].blk < end) {
			advfs_err(sb, "reserved files %u and %u have the same block %u\n",
			    all[i - 1].vd, all[i].vd, all[i].blk);
			err = -EUCLEAN;
			goto out;
		}
		end = all[i].blk + (u64)all[i].page * T64_PG_BLKS;
	}
	err = end > vol->blk_cnt ? -EUCLEAN : 0;
out:
	ts->rsvd = all;
	ts->rsvd_count = err ? 0 : count;
	for (i = 0; i < ts->set_count && !err; i++) {
		err = t64_check_data(sb, &ts->sets[i].frags.map);
		if (err)
			advfs_err(sb, "the frag file of %s has blocks of reserved files\n",
			    ts->sets[i].name);
	}
	return err;
}

/* Why the domain cannot be changed, NULL if it can */
static const char *t64_why_not(struct super_block *sb,
    const struct t64_log_end *end)
{
	const struct t64_sb *ts = T64_SB(sb);
	const struct t64_vol *vol = t64_vol(sb, 1);
	u32 i;

	if (ts->version != T64_LAST_VERSION)
		return "it is not of version 4";
	if (ts->vol_count != 1 || !vol)
		return "it has more than one volume";
	if (ts->norecovery)
		return "the log was not replayed";
	if (end->skipped)
		return "the end of its log is damaged";
	if (end->incomplete)
		return "only Tru64 can undo the changes that were not finished";
	if (ts->bad_sets)
		return "a fileset is damaged or was being deleted";
	for (i = 0; i < ts->set_count; i++) {
		if (ts->sets[i].orig_tag)
			return "it has a clone fileset";
	}
	if (bdev_logical_block_size(vol->bdev) > T64_BLK)
		return "the device cannot write blocks of 512 bytes";
	if ((u64)vol->blk_cnt * T64_BLK > bdev_nr_bytes(vol->bdev))
		return "the device is smaller than the volume";
	return NULL;
}

int t64_start_writing(struct super_block *sb, const struct t64_log_end *end)
{
	const char *why = t64_why_not(sb, end);
	int err;

	if (why) {
		advfs_err(sb, "this domain can only be mounted read-only: %s\n",
		    why);
		return -EROFS;
	}
	err = t64_check_reserved(sb);
	if (err)
		return err;
	/* The mount has read some blocks through it */
	invalidate_bdev(sb->s_bdev);
	err = t64_set_state(sb, T64_VD_MOUNTED);
	if (err)
		return err;
	err = t64_jnl_start(sb, end);
	if (err) {
		advfs_err(sb, "cannot write the log: %d\n", err);
		return err;
	}
	/* All of that is in its place now */
	T64_SB(sb)->replayed = false;
	return 0;
}

/* The unmount. After an error the volume stays marked as mounted. */
void t64_stop_writing(struct super_block *sb)
{
	bool write = !sb_rdonly(sb);

	if (!T64_SB(sb)->jnl)
		return;
	if (write)
		t64_set_state(sb, T64_VD_DISMOUNTED);
	t64_jnl_stop(sb, write);
}

int advfs_tru64_reconfigure(struct super_block *sb, bool rdonly)
{
	int err;

	if (rdonly == sb_rdonly(sb))
		return 0;
	if (!T64_SB(sb)->jnl) {
		advfs_err(sb, "unmount the domain first and mount it with tru64_write to write to it\n");
		return -EROFS;
	}
	if (!rdonly)
		return t64_set_state(sb, T64_VD_MOUNTED);
	err = sync_filesystem(sb);
	return err ? err : t64_set_state(sb, T64_VD_DISMOUNTED);
}
