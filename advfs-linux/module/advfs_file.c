// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_file.c -- file operations and address_space_operations.
 *
 * Phase 2: entire address space is iomap-managed. Both reads and writes
 * go through advfs_iomap_begin(). This prevents the buffer_head vs iomap
 * folio state conflict that caused the writeback hang (review R1 finding).
 *
 * The old block_read_full_folio + mpage_readahead path is removed.
 * advfs_get_block is kept only for potential fallback; not wired.
 */

#include "advfs_internal.h"
#include <linux/falloc.h>
#include <linux/iomap.h>

/* ------------------------------------------------------------------ */
/* address_space_operations — fully iomap-managed                     */
/* ------------------------------------------------------------------ */

static int advfs_read_folio(struct file *file, struct folio *folio)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
	iomap_bio_read_folio(folio, ADVFS_IOMAP);
	return 0;
#else
	return iomap_read_folio(folio, ADVFS_IOMAP);
#endif
}

static void advfs_readahead(struct readahead_control *rac)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
	iomap_bio_readahead(rac, ADVFS_IOMAP);
#else
	iomap_readahead(rac, ADVFS_IOMAP);
#endif
}

const struct address_space_operations advfs_aops = {
	.read_folio       = advfs_read_folio,
	.readahead        = advfs_readahead,
	.writepages       = advfs_writepages,
	.dirty_folio      = iomap_dirty_folio,
	.release_folio    = iomap_release_folio,
	.invalidate_folio = iomap_invalidate_folio,
};

/* ------------------------------------------------------------------ */
/* file_operations                                                    */
/* ------------------------------------------------------------------ */

static ssize_t advfs_file_splice_read(struct file *in, loff_t *ppos,
    struct pipe_inode_info *pipe, size_t len, unsigned int flags)
{
	if (advfs_is_shutdown(file_inode(in)->i_sb))
		return -EIO;
	return filemap_splice_read(in, ppos, pipe, len, flags);
}

static ssize_t advfs_file_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	if (advfs_is_shutdown(file_inode(iocb->ki_filp)->i_sb))
		return -EIO;

	if (iocb->ki_flags & IOCB_DIRECT) {
		struct inode *inode = file_inode(iocb->ki_filp);
		ssize_t ret;

		/* So that truncate can wait for those that have started
		 * and none begins while it frees blocks */
		inode_lock_shared(inode);
		ret = iomap_dio_rw(iocb, to, ADVFS_IOMAP, NULL,
		    0, NULL, 0);
		inode_unlock_shared(inode);
		return ret;
	}
	return generic_file_read_iter(iocb, to);
}

/*
 * Make everything between the end of the file and to read as zeros, before
 * the file grows over it. Blocks past the end can hold anything: what was cut
 * off by a truncate, or what a write that ended inside a page did not cover.
 *
 * The page with the end in it can be in the page cache, so it is cleared
 * there. No page after it is, and dirty ones would be thrown away by
 * writeback, so the rest is cleared on disk.
 */
static int advfs_clear_past_eof(struct inode *inode, loff_t to)
{
	loff_t pos = i_size_read(inode);
	loff_t next = round_up(pos, i_blocksize(inode));
	int err;

	if (pos < next && pos < to) {
		loff_t len = min(next, to) - pos;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
		err = iomap_zero_range(inode, pos, len, NULL,
		    ADVFS_IOMAP, NULL, NULL);
#else
		err = iomap_zero_range(inode, pos, len, NULL,
		    ADVFS_IOMAP);
#endif
		/* Not left to writeback: an fsync of what is written further
		 * up takes the new size to disk, but not this page. */
		if (!err)
			err = filemap_write_and_wait_range(inode->i_mapping,
			    pos, pos + len - 1);
		if (err)
			return err;
	}

	to = round_up(to, i_blocksize(inode));
	for (pos = next; pos < to; pos = next) {
		struct iomap iomap = { };

		err = advfs_iomap_begin(inode, pos, to - pos, 0,
		    &iomap, NULL);
		if (err)
			return err;
		next = min_t(loff_t, to, iomap.offset + iomap.length);
		if (iomap.type != IOMAP_MAPPED)
			continue;

		err = blkdev_issue_zeroout(iomap.bdev,
		    (iomap.addr + (pos - iomap.offset)) >> SECTOR_SHIFT,
		    (next - pos) >> SECTOR_SHIFT, GFP_NOFS, 0);
		if (err)
			return err;
		cond_resched();
	}
	return 0;
}

/*
 * The size moves once the data is on the device, not when the I/O is
 * submitted: until then the blocks can have old data in them. Called with
 * the inode lock, since the write waits for its I/O.
 */
static int advfs_dio_write_end_io(struct kiocb *iocb, ssize_t size, int error,
    unsigned int flags)
{
	struct inode *inode = file_inode(iocb->ki_filp);

	if (error || !size)
		return error;
	if (iocb->ki_pos + size > i_size_read(inode)) {
		i_size_write(inode, iocb->ki_pos + size);
		mark_inode_dirty(inode);
	}
	return 0;
}

static const struct iomap_dio_ops advfs_dio_write_ops = {
	.end_io = advfs_dio_write_end_io,
};

static ssize_t advfs_file_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	bool sync = false;
	ssize_t ret;

	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;

	inode_lock(inode);

	/* review P1: these checks must run for BOTH DIO and buffered.
	 * generic_write_checks: RLIMIT_FSIZE, O_APPEND positioning.
	 * file_remove_privs: clear setuid/setgid on write.
	 * file_update_time: update mtime/ctime. */
	ret = generic_write_checks(iocb, from);
	if (ret <= 0)
		goto out;

	ret = file_remove_privs(iocb->ki_filp);
	if (ret)
		goto out;

	ret = file_update_time(iocb->ki_filp);
	if (ret)
		goto out;

	if (iocb->ki_pos > i_size_read(inode)) {
		ret = advfs_clear_past_eof(inode, iocb->ki_pos);
		if (ret)
			goto out;
	}

	ret = -ENOTBLK;
	if (iocb->ki_flags & IOCB_DIRECT)
		ret = iomap_dio_rw(iocb, from, ADVFS_IOMAP,
		    &advfs_dio_write_ops,
		    IOMAP_DIO_FORCE_WAIT, NULL, 0);	/* syncs itself */
	/* Also when a direct write could not drop the page cache */
	if (ret == -ENOTBLK) {
		sync = true;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
		ret = iomap_file_buffered_write(iocb, from, ADVFS_IOMAP,
		    NULL, NULL);
#else
		ret = iomap_file_buffered_write(iocb, from, ADVFS_IOMAP,
		    NULL);
#endif
	}
out:
	inode_unlock(inode);

	return ret > 0 && sync ? generic_write_sync(iocb, ret) : ret;
}

/* For files and directories. Must not take the inode lock: a direct write
 * that is synchronous gets here with it held. */
int advfs_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct inode *inode = file->f_mapping->host;
	struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	uint32_t i;
	int err, ret;

	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;

	ret = file_write_and_wait_range(file, start, end);
	if (ret)
		return ret;

	/* The size and the extent map */
	ret = sync_inode_metadata(inode, 1);

	/* The journal flushes volume 1 when it commits, but the data can be
	 * elsewhere, and there is no commit if the inode was clean. A volume
	 * that is being emptied still has data. log_lock keeps it open. */
	mutex_lock(&sbi->journal.log_lock);
	for (i = 0; i < sbi->max_vd_index; i++) {
		struct advfs_volume *vol = &sbi->vols[i];

		enum advfs_vd_state st = READ_ONCE(vol->state);

		if ((st != ADVFS_VDS_ACTIVE && st != ADVFS_VDS_DRAINING) ||
		    !vol->bdev)
			continue;
		err = blkdev_issue_flush(vol->bdev);
		if (err && !ret)
			ret = err;
	}
	mutex_unlock(&sbi->journal.log_lock);
	return ret;
}

/* ------------------------------------------------------------------ */
/* vm_operations for writable mmap                                    */
/* ------------------------------------------------------------------ */

static vm_fault_t advfs_page_mkwrite(struct vm_fault *vmf)
{
	struct file *file = vmf->vma->vm_file;
	struct super_block *sb = file_inode(file)->i_sb;
	vm_fault_t ret;

	if (advfs_is_shutdown(sb))
		return VM_FAULT_SIGBUS;

	sb_start_pagefault(sb);
	file_update_time(file);

	/* Holes are filled here: writeback has no block to write to and
	 * nobody to report a full volume to. The allocation takes xt_lock
	 * and then the transaction lock under the folio lock. Nothing that
	 * holds one of these waits for a folio or touches user memory. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
	ret = iomap_page_mkwrite(vmf, ADVFS_IOMAP, NULL);
#else
	ret = iomap_page_mkwrite(vmf, ADVFS_IOMAP);
#endif
	sb_end_pagefault(sb);
	return ret;
}

static const struct vm_operations_struct advfs_file_vm_ops = {
	.fault        = filemap_fault,
	.map_pages    = filemap_map_pages,
	.page_mkwrite = advfs_page_mkwrite,
};

static int advfs_file_open(struct inode *inode, struct file *file)
{
	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;
	file->f_mode |= FMODE_CAN_ODIRECT;
	return generic_file_open(inode, file);
}

static int advfs_file_mmap(struct file *file, struct vm_area_struct *vma)
{
	if (advfs_is_shutdown(file_inode(file)->i_sb))
		return -EIO;
	file_accessed(file);
	vma->vm_ops = &advfs_file_vm_ops;
	return 0;
}

/* Move the end of the file up */
static int advfs_extend(struct inode *inode, loff_t size)
{
	int err;

	err = advfs_clear_past_eof(inode, size);
	if (err)
		return err;
	truncate_setsize(inode, size);
	mark_inode_dirty(inode);
	return 0;
}

int advfs_setattr(advfs_idmap_t *idmap, struct dentry *dentry,
    struct iattr *iattr)
{
	struct inode *inode = d_inode(dentry);
	int err;

	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;

	err = setattr_prepare(idmap, dentry, iattr);
	if (err)
		return err;

	if (iattr->ia_valid & ATTR_SIZE) {
		inode_dio_wait(inode);

		/* truncate() leaves these to the filesystem, which knows
		 * whether the size changes */
		if (iattr->ia_size != i_size_read(inode) &&
		    !(iattr->ia_valid & (ATTR_CTIME | ATTR_MTIME))) {
			iattr->ia_ctime = current_time(inode);
			iattr->ia_mtime = iattr->ia_ctime;
			iattr->ia_valid |= ATTR_CTIME | ATTR_MTIME;
		}

		if (iattr->ia_size > i_size_read(inode))
			err = advfs_extend(inode, iattr->ia_size);
		else
			err = advfs_shrink(inode, iattr->ia_size);
		if (err)
			return err;
	}

	setattr_copy(idmap, inode, iattr);
	mark_inode_dirty(inode);
	return 0;
}

/* ------------------------------------------------------------------ */
/* fallocate (Phase 3.9): basic preallocation only                    */
/* ------------------------------------------------------------------ */

static long advfs_fallocate(struct file *file, int mode, loff_t offset,
    loff_t len)
{
	struct inode *inode = file_inode(file);
	uint32_t fob, last;
	loff_t old_size;
	int err;

	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;
	if (mode & ~FALLOC_FL_KEEP_SIZE)
		return -EOPNOTSUPP;

	inode_lock(inode);

	err = file_modified(file);
	if (err)
		goto out;
	if (!(mode & FALLOC_FL_KEEP_SIZE)) {
		err = inode_newsize_ok(inode, offset + len);
		if (err)
			goto out;
	}

	/* First, so that it only clears blocks that the file had before. The
	 * ones that are added are clear. */
	old_size = i_size_read(inode);
	if (!(mode & FALLOC_FL_KEEP_SIZE) && offset + len > old_size) {
		err = advfs_extend(inode, offset + len);
		if (err)
			goto undo;
	}

	/* vfs_fallocate() has checked the range against s_maxbytes */
	last = (uint32_t)((offset + len - 1) / ADVFS_PGSZ);
	for (fob = (uint32_t)(offset / ADVFS_PGSZ); fob <= last; fob++) {
		err = advfs_extent_fill(inode, fob, NULL, true);
		if (err < 0)
			goto undo;
		err = -EINTR;
		if (fatal_signal_pending(current))
			goto undo;
		cond_resched();
	}
	err = 0;
	goto out;

undo:
	if (i_size_read(inode) > old_size) {
		truncate_setsize(inode, old_size);
		mark_inode_dirty(inode);
	}
out:
	inode_unlock(inode);
	return err;
}

/* ------------------------------------------------------------------ */
/* fiemap (Phase 3.9): delegate to iomap_fiemap                       */
/* ------------------------------------------------------------------ */

static int advfs_fiemap(struct inode *inode,
    struct fiemap_extent_info *fieinfo, u64 start, u64 len)
{
	return iomap_fiemap(inode, fieinfo, start, len, ADVFS_IOMAP);
}

const struct file_operations advfs_file_fops = {
	.open        = advfs_file_open,
	.llseek      = generic_file_llseek,
	.read_iter   = advfs_file_read_iter,
	.write_iter  = advfs_file_write_iter,
	.mmap        = advfs_file_mmap,
	.fsync       = advfs_fsync,
	.splice_read    = advfs_file_splice_read,
	.splice_write   = iter_file_splice_write,
	.fallocate      = advfs_fallocate,
	.unlocked_ioctl = advfs_ioctl,
	.compat_ioctl   = advfs_ioctl,
};

/*
 * The block size of the VFS cannot be larger than a page on older kernels,
 * so it is 4096 where files are allocated in units of 8192. Programs want to
 * know the latter.
 */
int advfs_getattr(advfs_idmap_t *idmap, const struct path *path,
    struct kstat *stat, u32 request_mask, unsigned int flags)
{
	struct inode *inode = d_inode(path->dentry);
	struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	uint32_t i;

	generic_fillattr(idmap, request_mask, inode, stat);
	stat->blksize = ADVFS_PGSZ;

	if ((request_mask & STATX_DIOALIGN) && S_ISREG(inode->i_mode)) {
		/* The file can have extents on any of the volumes */
		for (i = 1; i <= sbi->max_vd_index; i++) {
			struct advfs_volume *vol =
			    advfs_extent_volume(sbi, i);

			if (!vol)
				continue;
			stat->dio_mem_align = max(stat->dio_mem_align,
			    bdev_dma_alignment(vol->bdev) + 1);
			stat->dio_offset_align = max(stat->dio_offset_align,
			    bdev_logical_block_size(vol->bdev));
		}
		stat->result_mask |= STATX_DIOALIGN;
	}
	return 0;
}

const struct inode_operations advfs_file_iops = {
	.getattr  = advfs_getattr,
	.setattr  = advfs_setattr,
	.fiemap   = advfs_fiemap,
};

/* ------------------------------------------------------------------ */
/* Symlink support (Phase 3.9): target stored as file data            */
/* ------------------------------------------------------------------ */

static const char *advfs_get_link(struct dentry *dentry, struct inode *inode,
    struct delayed_call *done)
{
	struct page *page;

	if (!dentry)
		return ERR_PTR(-ECHILD);	/* RCU-walk: bail to ref-walk */

	page = read_mapping_page(inode->i_mapping, 0, NULL);
	if (IS_ERR(page))
		return ERR_CAST(page);

	set_delayed_call(done, page_put_link, page);
	return page_address(page);
}

const struct inode_operations advfs_symlink_iops = {
	.get_link = advfs_get_link,
};
