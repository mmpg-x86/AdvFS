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
#include <linux/posix_acl.h>
#include <linux/falloc.h>
#include <linux/filelock.h>
#include <linux/fiemap.h>
#include <linux/iomap.h>
#include <linux/namei.h>
#include <linux/swap.h>

/* ------------------------------------------------------------------ */
/* address_space_operations — fully iomap-managed                     */
/* ------------------------------------------------------------------ */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
/* iomap adds to a bio what has the next sector number. It does not look if
 * that is on the same device. */
static int advfs_read_folio_range(const struct iomap_iter *iter,
    struct iomap_read_folio_ctx *ctx, size_t len)
{
	const struct bio *bio = ctx->read_ctx;

	if (bio && bio->bi_bdev != iter->iomap.bdev) {
		iomap_bio_read_ops.submit_read(iter, ctx);
		ctx->read_ctx = NULL;
	}
	return iomap_bio_read_folio_range(iter, ctx, len);
}

/* submit_read is only known to iomap, see advfs_file_init() */
static struct iomap_read_ops advfs_read_ops __ro_after_init;

void __init advfs_file_init(void)
{
	advfs_read_ops = iomap_bio_read_ops;
	advfs_read_ops.read_folio_range = advfs_read_folio_range;
}

int advfs_iomap_read_folio(struct folio *folio, advfs_iomap_cb_t cb)
{
	struct iomap_read_folio_ctx ctx = {
		.ops		= &advfs_read_ops,
		.cur_folio	= folio,
	};

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 1, 0)
	iomap_read_folio(cb, &ctx, NULL);
#else
	iomap_read_folio(cb, &ctx);
#endif
	return 0;
}

void advfs_iomap_readahead(struct readahead_control *rac, advfs_iomap_cb_t cb,
    bool many_volumes)
{
	struct iomap_read_folio_ctx ctx = {
		.ops	= &advfs_read_ops,
		.rac	= rac,
	};

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 1, 0)
	iomap_readahead(cb, &ctx, NULL);
#else
	iomap_readahead(cb, &ctx);
#endif
}
#else
void __init advfs_file_init(void)
{
}

int advfs_iomap_read_folio(struct folio *folio, advfs_iomap_cb_t cb)
{
	return iomap_read_folio(folio, cb);
}

void advfs_iomap_readahead(struct readahead_control *rac, advfs_iomap_cb_t cb,
    bool many_volumes)
{
	struct folio *folio;

	if (!many_volumes) {
		iomap_readahead(rac, cb);
		return;
	}
	/* iomap adds to a bio what has the next sector number. It does not
	 * look if that is on the same device, and nobody else can. So each
	 * page, which is in one block, gets a bio of its own. The block layer
	 * puts them together again. */
	while ((folio = readahead_folio(rac)))
		iomap_read_folio(folio, cb);
}
#endif

static int advfs_read_folio(struct file *file, struct folio *folio)
{
	return advfs_iomap_read_folio(folio, ADVFS_IOMAP);
}

static void advfs_readahead(struct readahead_control *rac)
{
	advfs_iomap_readahead(rac, ADVFS_IOMAP,
	    READ_ONCE(ADVFS_SB(rac->mapping->host->i_sb)->max_vd_index) > 1);
}

/* A swap file is written to its blocks directly. Whoever frees or moves blocks
 * looks for S_SWAPFILE with the inode lock, which the caller has. */
static int advfs_swap_activate(struct swap_info_struct *sis,
    struct file *swap_file, sector_t *span)
{
	struct inode *inode = file_inode(swap_file);
	int err;

	/* It has to survive a crash with the blocks that it has now */
	err = vfs_fsync(swap_file, 1);
	if (err)
		return err;
	sis->bdev = advfs_vol1(ADVFS_SB(inode->i_sb))->bdev;
	return iomap_swapfile_activate(sis, swap_file, span, ADVFS_IOMAP);
}

/* FIBMAP cannot say which volume a block is on */
static sector_t advfs_bmap(struct address_space *mapping, sector_t block)
{
	const struct advfs_sb_info *sbi = ADVFS_SB(mapping->host->i_sb);
	const unsigned int shift = sbi->blk_bits - sbi->bh_bits;

	/* FIBMAP counts blocks of s_blocksize, iomap those of the inode */
	if (READ_ONCE(sbi->vd_count) > 1 || block > U32_MAX)
		return 0;
	return iomap_bmap(mapping, block << shift, ADVFS_IOMAP) >> shift;
}

static int advfs_error_remove_folio(struct address_space *mapping,
    struct folio *folio)
{
	return advfs_uw_remove_folio(mapping, folio,
	    &ADVFS_I(mapping->host)->uw);
}

const struct address_space_operations advfs_aops = {
	.bmap             = advfs_bmap,
	.swap_activate    = advfs_swap_activate,
	.read_folio       = advfs_read_folio,
	.readahead        = advfs_readahead,
	.writepages       = advfs_writepages,
	.dirty_folio      = iomap_dirty_folio,
	.release_folio    = iomap_release_folio,
	.invalidate_folio = iomap_invalidate_folio,
	.migrate_folio    = filemap_migrate_folio,
	.is_partially_uptodate = iomap_is_partially_uptodate,
	.error_remove_folio = advfs_error_remove_folio,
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
		size_t behind = 0;
		ssize_t ret = 0;
		loff_t size;

		if (!iov_iter_count(to))
			return 0;
		file_accessed(iocb->ki_filp);
		/* So that truncate can wait for those that have started
		 * and none begins while it frees blocks */
		inode_lock_shared(inode);
		/* The block with the end of the file has zeros behind that.
		 * The next one can hold anything, and the device would put it
		 * into the buffer, behind the bytes that are reported. */
		size = i_size_read(inode);
		if (iocb->ki_pos < size) {
			size = round_up(size, i_blocksize(inode)) -
			    iocb->ki_pos;
			if (iov_iter_count(to) > size) {
				behind = iov_iter_count(to) - size;
				iov_iter_truncate(to, size);
			}
			ret = iomap_dio_rw(iocb, to, ADVFS_IOMAP, NULL,
			    0, NULL, 0);
			iov_iter_reexpand(to, iov_iter_count(to) + behind);
		}
		inode_unlock_shared(inode);
		return ret;
	}
	return generic_file_read_iter(iocb, to);
}

/* Write zeros through the page cache. Holes stay holes. */
static int advfs_zero_range(struct inode *inode, loff_t pos, loff_t len)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
	return iomap_zero_range(inode, pos, len, NULL, ADVFS_IOMAP,
	    &advfs_write_ops, NULL);
#else
	return iomap_zero_range(inode, pos, len, NULL, ADVFS_IOMAP);
#endif
}

/* Clear the blocks that the file has between pos and to on disk. What the page
 * cache has of them must be zeros. */
static int advfs_zero_blocks(struct inode *inode, loff_t pos, loff_t to)
{
	loff_t next;
	int err;

	for (; pos < to; pos = next) {
		struct iomap iomap = { };

		err = advfs_iomap_begin(inode, pos, to - pos, IOMAP_REPORT,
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
 * Make everything between the end of the file and to read as zeros, before
 * the file grows over it. Blocks past the end can hold anything: what was cut
 * off by a truncate, or what a write that ended inside a page did not cover.
 *
 * The page with the end in it can be in the page cache, so it is cleared
 * there. Those after it are not, unless a large folio has them too, with zeros
 * in them. Dirty ones would be thrown away by writeback, so the rest is cleared
 * on disk.
 */
static int advfs_clear_past_eof(struct inode *inode, loff_t to)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	loff_t pos = i_size_read(inode);
	loff_t next = round_up(pos, i_blocksize(inode));
	int err;

	/* A direct write to the page with the end in it can still be on its
	 * way, see advfs_dio_overwrite(). The page would be read from the
	 * disk before that, and written after it. */
	inode_dio_wait(inode);

	if (pos < next && pos < to) {
		loff_t len = min(next, to) - pos;

		err = advfs_zero_range(inode, pos, len);
		/* Not left to writeback if there can be something else on
		 * disk: an fsync of what is written further up takes the new
		 * size there, but not this page. Once is enough, writeback
		 * and direct writes leave zeros behind the end. */
		if (!err && !ii->tail_clear)
			err = filemap_write_and_wait_range(inode->i_mapping,
			    pos, pos + len - 1);
		if (err)
			return err;
		if (to >= next)
			ii->tail_clear = true;
	}

	return advfs_zero_blocks(inode, next, round_up(to, i_blocksize(inode)));
}

/*
 * The size moves once the data is on the device, not when the I/O is
 * submitted: until then the blocks can have old data in them. A write that
 * moves it waits for its I/O with the inode lock. The others, from
 * advfs_dio_overwrite(), can get here without: the file does not get shorter
 * before they are done.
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

/* Does the file have blocks for all of the range? */
static bool advfs_range_mapped(struct inode *inode, loff_t pos, size_t count)
{
	const struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	advfs_fob_t fob = advfs_to_blks(sbi, pos);
	advfs_fob_t last = advfs_to_blks(sbi, pos + count - 1);
	const struct advfs_xt_map *map;
	uint32_t i;

	rcu_read_lock();
	map = rcu_dereference(ADVFS_I(inode)->xt);
	i = map ? advfs_xt_behind(map, fob) : 0;
	while (i && i < map->count && fob <= last &&
	    advfs_blk_mapped(map->e[i - 1].vdBlk))
		fob = READ_ONCE(map->e[i++].bfPage);
	rcu_read_unlock();
	return fob > last;
}

/*
 * A direct write to blocks that the file has, which does not move its end.
 * Nothing but the data changes, so it can go along with others and need not
 * wait. Who changes the map has the inode lock and waits for direct I/O.
 * -EAGAIN if the write is not one of these.
 */
static ssize_t advfs_dio_overwrite(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	ssize_t ret = -EAGAIN;

	if ((iocb->ki_flags & (IOCB_APPEND | IOCB_ATOMIC)) ||
	    !iov_iter_count(from))
		return -EAGAIN;

	inode_lock_shared(inode);
	/* What file_remove_privs() would do needs the lock for itself */
	if (!IS_NOSEC(inode) || iocb->ki_pos < 0 ||
	    iocb->ki_pos >= i_size_read(inode) ||
	    iov_iter_count(from) > i_size_read(inode) - iocb->ki_pos ||
	    advfs_uw_any(&ADVFS_I(inode)->uw) ||
	    !advfs_range_mapped(inode, iocb->ki_pos, iov_iter_count(from)))
		goto out;

	/* For the limits. None of them makes this one longer. */
	ret = generic_write_checks(iocb, from);
	if (ret <= 0)
		goto out;
	ret = file_update_time(iocb->ki_filp);
	if (ret)
		goto out;
	ret = iomap_dio_rw(iocb, from, ADVFS_IOMAP, &advfs_dio_write_ops, 0,
	    NULL, 0);
	if (ret == -ENOTBLK)
		ret = -EAGAIN;
out:
	inode_unlock_shared(inode);
	return ret;
}

static ssize_t advfs_file_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	size_t count = iov_iter_count(from);
	bool sync = false;
	ssize_t ret;

	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;

	if (iocb->ki_flags & IOCB_DIRECT) {
		ret = advfs_dio_overwrite(iocb, from);
		if (ret != -EAGAIN)
			return ret;
	}

	inode_lock(inode);

	/* review P1: these checks must run for BOTH DIO and buffered.
	 * generic_write_checks: RLIMIT_FSIZE, O_APPEND positioning.
	 * file_remove_privs: clear setuid/setgid on write.
	 * file_update_time: update mtime/ctime. */
	ret = generic_write_checks(iocb, from);
	if (ret <= 0)
		goto out;
#ifdef ADVFS_ATOMIC_WRITES
	/* With the position and length that it has now. Aligned and not longer
	 * than a block it is in one block. */
	if (iocb->ki_flags & IOCB_ATOMIC) {
		const struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);

		ret = ret != count || count < READ_ONCE(sbi->atomic_min) ||
		    count > READ_ONCE(sbi->atomic_max) ? -EINVAL :
		    generic_atomic_write_valid(iocb, from);
		if (ret)
			goto out;
	}
#endif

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

	/* Blocks that could not be written are cleared with the page cache as
	 * the lock, so they are written through it, too */
	ret = -ENOTBLK;
	if (advfs_uw_any(&ADVFS_I(inode)->uw)) {
#ifdef ADVFS_ATOMIC_WRITES
		if (iocb->ki_flags & IOCB_ATOMIC)
			ret = -EAGAIN;
#endif
	} else if (iocb->ki_flags & IOCB_DIRECT) {
		/* A direct write up to the end of the file has zeros behind it
		 * for the rest of the block. This one can be there. */
		if (!IS_ALIGNED(i_size_read(inode), i_blocksize(inode)))
			inode_dio_wait(inode);
		ret = iomap_dio_rw(iocb, from, ADVFS_IOMAP,
		    &advfs_dio_write_ops,
		    IOMAP_DIO_FORCE_WAIT, NULL, 0);	/* syncs itself */
	}
	/* Also when a direct write could not drop the page cache */
	if (ret == -ENOTBLK) {
		/* The rest of a block that the write only covers a part of
		 * comes from the disk. A direct write to it must be there. */
		inode_dio_wait(inode);
		sync = true;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
		ret = iomap_file_buffered_write(iocb, from, ADVFS_IOMAP,
		    &advfs_write_ops, NULL);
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
	int err, ret;

	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;

	ret = file_write_and_wait_range(file, start, end);
	if (ret)
		return ret;

	/* The size and the extent map, also if that failed last time */
	ret = advfs_sync_inode(inode);

	/* The commit, and the data if there was nothing to commit */
	err = advfs_log_force(ADVFS_SB(inode->i_sb));
	ret = ret ? ret : err;

	/* Writeback can have written the inode in between, with an error, and
	 * it was clean for the call above */
	err = file_check_and_advance_wb_err(file);
	return ret ? ret : err;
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

	/* No page may get dirty while fallocate() moves or frees blocks */
	filemap_invalidate_lock_shared(file->f_mapping);

	/* Holes are filled here: writeback has no block to write to and
	 * nobody to report a full volume to. The allocation takes xt_lock
	 * and then the transaction lock under the folio lock. Nothing that
	 * holds one of these waits for a folio or touches user memory. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
	ret = iomap_page_mkwrite(vmf, ADVFS_IOMAP, NULL);
#else
	ret = iomap_page_mkwrite(vmf, ADVFS_IOMAP);
#endif
	filemap_invalidate_unlock_shared(file->f_mapping);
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
#ifdef ADVFS_ATOMIC_WRITES
	if (advfs_can_atomic_write(ADVFS_SB(inode->i_sb)))
		file->f_mode |= FMODE_CAN_ATOMIC_WRITE;
#endif
	return dquot_file_open(inode, file);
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

/* Move the end of the file down */
static int advfs_cut_off(struct inode *inode, loff_t size)
{
	loff_t end = min(round_up(size, i_blocksize(inode)),
	    i_size_read(inode));
	int err;

	/* What is behind the new end in its page can be seen through mmap().
	 * truncate_setsize() clears it, but not on disk, where the page comes
	 * from when it is needed again. */
	if (size < end) {
		err = advfs_zero_range(inode, size, end - size);
		if (err)
			return err;
	}
	return advfs_shrink(inode, size);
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

	if (is_quota_modification(idmap, inode, iattr)) {
		err = dquot_initialize(inode);
		if (err)
			return err;
	}
	if (i_uid_needs_update(idmap, iattr, inode) ||
	    i_gid_needs_update(idmap, iattr, inode)) {
		err = dquot_transfer(idmap, inode, iattr);
		if (err)
			return err;
	}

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
			err = advfs_cut_off(inode, iattr->ia_size);
		if (err)
			return err;
	}

	setattr_copy(idmap, inode, iattr);
	mark_inode_dirty(inode);
	if (iattr->ia_valid & ATTR_MODE)
		err = posix_acl_chmod(idmap, dentry, inode->i_mode);
	return err;
}

/* ------------------------------------------------------------------ */
/* fallocate                                                          */
/* ------------------------------------------------------------------ */

/* Give the range blocks with zeros in them where it has none */
static int advfs_fill_range(struct inode *inode, loff_t offset, loff_t len)
{
	const struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	advfs_fob_t fob = advfs_to_blks(sbi, offset);
	advfs_fob_t last = advfs_to_blks(sbi, offset + len - 1);

	while (fob <= last) {
		int n = advfs_extent_fill(inode, fob, last - fob + 1, NULL,
		    true);

		if (n < 0)
			return n;
		fob += max(n, 1);
		if (fatal_signal_pending(current))
			return -EINTR;
		cond_resched();
	}
	return 0;
}

static int advfs_preallocate(struct inode *inode, int mode, loff_t offset,
    loff_t len)
{
	loff_t old_size = i_size_read(inode);
	int err = 0;

	/* First, so that it only clears blocks that the file had before. The
	 * ones that are added are clear. */
	if (!(mode & FALLOC_FL_KEEP_SIZE) && offset + len > old_size)
		err = advfs_extend(inode, offset + len);
	if (!err)
		err = advfs_fill_range(inode, offset, len);
	if (err && i_size_read(inode) > old_size) {
		truncate_setsize(inode, old_size);
		advfs_size_cut(inode, old_size);
		ADVFS_I(inode)->tail_clear = false;
		mark_inode_dirty(inode);
	}
	return err;
}

/*
 * Make a range read as zeros. With punch set the pages that are inside it as
 * a whole lose their blocks, else the blocks are cleared. Called with the
 * invalidate lock.
 */
static int advfs_zero_file_range(struct inode *inode, loff_t start,
    loff_t end, bool punch)
{
	const struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	loff_t size = i_size_read(inode), bsize = 1LL << sbi->blk_bits;
	loff_t first = round_up(start, bsize);
	loff_t last = round_down(end, bsize);
	bool done;
	int err;

	/* What is behind the end of the file is cleared when it grows. A page
	 * of which only that is left can go as a whole. */
	if (end >= size)
		last = max(last, round_up(size, bsize));

	if (start < min(first, size)) {
		err = advfs_zero_range(inode, start,
		    min3(first, end, size) - start);
		if (err)
			return err;
	}
	if (last >= first && last < min(end, size)) {
		err = advfs_zero_range(inode, last, min(end, size) - last);
		if (err)
			return err;
	}
	if (first >= last)
		return 0;

	/* New blocks behind the end of the file on disk have what another file
	 * has left there until writeback. Once their pages are gone, the size
	 * can go to disk, and what follows can fail or be cut off by a crash.
	 * A folio that reaches out of the range stays, and must not be dirty
	 * in here, or writeback could go to blocks that are free by then. */
	err = filemap_write_and_wait_range(inode->i_mapping, first, last - 1);
	if (err)
		return err;
	truncate_pagecache_range(inode, first, last - 1);
	if (punch)
		return advfs_replace_pages(inode, advfs_to_blks(sbi, first),
		    advfs_to_blks(sbi, last),
		    advfs_to_blks(sbi, last - first), size, &done);
	return advfs_zero_blocks(inode, first, last);
}

/* Take a range out of the file, or put one in */
static int advfs_shift_range(struct inode *inode, int mode, loff_t offset,
    loff_t len)
{
	bool insert = mode & FALLOC_FL_INSERT_RANGE;
	loff_t size = i_size_read(inode);
	const struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	advfs_fob_t first = advfs_to_blks(sbi, offset);
	advfs_fob_t pages = advfs_to_blks(sbi, len);
	bool done;
	int err;

	/* Nothing of what moves may be in the page cache. A truncate would
	 * leave zeros in a folio that begins in front of it. */
	err = filemap_write_and_wait_range(inode->i_mapping, offset,
	    LLONG_MAX);
	/* The places of blocks that could not be written would be wrong */
	if (!err)
		err = advfs_uw_fix(inode, &ADVFS_I(inode)->uw,
		    &ADVFS_I(inode)->xt_lock, advfs_iomap_begin);
	if (!err)
		err = invalidate_inode_pages2_range(inode->i_mapping,
		    offset >> PAGE_SHIFT, -1);
	if (err)
		return err;

	return advfs_replace_pages(inode, first,
	    insert ? first : first + pages, insert ? pages : 0,
	    insert ? size + len : size - len, &done);
}

#ifdef FALLOC_FL_WRITE_ZEROES
/* Whether every volume can have zeros without writing them: the file can have
 * blocks on any of them */
static bool advfs_can_unmap_zeroes(struct advfs_sb_info *sbi)
{
	bool can = true;
	uint32_t i;

	/* Keeps the devices open */
	down_read(&sbi->bdev_sem);
	for (i = 1; i <= sbi->max_vd_index; i++) {
		struct advfs_volume *vol = advfs_extent_volume(sbi, i);

		if (vol && !bdev_write_zeroes_unmap_sectors(vol->bdev))
			can = false;
	}
	up_read(&sbi->bdev_sem);
	return can;
}
#endif

static long advfs_fallocate(struct file *file, int mode, loff_t offset,
    loff_t len)
{
	struct inode *inode = file_inode(file);
	loff_t bsize = 1LL << ADVFS_SB(inode->i_sb)->blk_bits;
	int op = mode & ~FALLOC_FL_KEEP_SIZE;
	loff_t new_size = 0;
	int err;

	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;

	inode_lock(inode);

	/* The VFS has looked without the lock, which swapon has until the file
	 * is a swap file */
	err = -ETXTBSY;
	if (IS_SWAPFILE(inode))
		goto out;

	/* vfs_fallocate() has checked the range against s_maxbytes, and that
	 * the flags go together */
	err = -EINVAL;
	switch (op) {
#ifdef FALLOC_FL_WRITE_ZEROES
	case FALLOC_FL_WRITE_ZEROES:
		/* Every kind of zeroing gives written blocks here. As with
		 * others, only if the device does not write them all. */
		if (!advfs_can_unmap_zeroes(ADVFS_SB(inode->i_sb))) {
			err = -EOPNOTSUPP;
			goto out;
		}
		op = FALLOC_FL_ZERO_RANGE;
		fallthrough;
#endif
	case 0:
	case FALLOC_FL_ZERO_RANGE:
		if (!(mode & FALLOC_FL_KEEP_SIZE))
			new_size = offset + len;
		break;
	case FALLOC_FL_PUNCH_HOLE:
		break;
	case FALLOC_FL_COLLAPSE_RANGE:
		if ((offset | len) & (bsize - 1) ||
		    offset + len >= i_size_read(inode))
			goto out;
		break;
	case FALLOC_FL_INSERT_RANGE:
		if ((offset | len) & (bsize - 1) ||
		    offset >= i_size_read(inode))
			goto out;
		new_size = i_size_read(inode) + len;
		break;
	default:
		err = -EOPNOTSUPP;
		goto out;
	}
	if (new_size > i_size_read(inode)) {
		err = inode_newsize_ok(inode, new_size);
		if (err)
			goto out;
	}
	err = file_modified(file);
	if (err)
		goto out;

	/* Before the invalidate lock, see advfs_shrink() */
	if (op)
		inode_dio_wait(inode);

	switch (op) {
	case FALLOC_FL_PUNCH_HOLE:
	case FALLOC_FL_ZERO_RANGE:
		filemap_invalidate_lock(inode->i_mapping);
		err = advfs_zero_file_range(inode, offset, offset + len,
		    op == FALLOC_FL_PUNCH_HOLE);
		filemap_invalidate_unlock(inode->i_mapping);
		if (!err && op == FALLOC_FL_ZERO_RANGE)
			err = advfs_preallocate(inode, mode, offset, len);
		break;
	case FALLOC_FL_COLLAPSE_RANGE:
	case FALLOC_FL_INSERT_RANGE:
		filemap_invalidate_lock(inode->i_mapping);
		err = advfs_shift_range(inode, op, offset, len);
		filemap_invalidate_unlock(inode->i_mapping);
		break;
	default:
		err = advfs_preallocate(inode, mode, offset, len);
	}
	if (!err && file->f_flags & O_SYNC)
		err = vfs_fsync(file, 0);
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
	if (fieinfo->fi_flags & FIEMAP_FLAG_XATTR)
		return advfs_xattr_fiemap(inode, fieinfo, start, len);
	return iomap_fiemap(inode, fieinfo, start, len, ADVFS_IOMAP);
}

/* Writes and write faults allocate at once, so the extent map alone says
 * where the holes are */
static loff_t advfs_file_llseek(struct file *file, loff_t offset, int whence)
{
	struct inode *inode = file->f_mapping->host;

	if (whence != SEEK_HOLE && whence != SEEK_DATA)
		return generic_file_llseek(file, offset, whence);
	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;

	inode_lock_shared(inode);
	if (whence == SEEK_HOLE)
		offset = iomap_seek_hole(inode, offset, ADVFS_IOMAP);
	else
		offset = iomap_seek_data(inode, offset, ADVFS_IOMAP);
	inode_unlock_shared(inode);
	if (offset < 0)
		return offset;
	return vfs_setpos(file, offset, inode->i_sb->s_maxbytes);
}

const struct file_operations advfs_file_fops = {
	.open        = advfs_file_open,
	.llseek      = advfs_file_llseek,
	.read_iter   = advfs_file_read_iter,
	.write_iter  = advfs_file_write_iter,
	.mmap        = advfs_file_mmap,
	.fsync       = advfs_fsync,
	.splice_read    = advfs_file_splice_read,
	.splice_write   = iter_file_splice_write,
	.fallocate      = advfs_fallocate,
	.setlease       = generic_setlease,
	.unlocked_ioctl = advfs_ioctl,
	.compat_ioctl   = advfs_ioctl,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
	/* Before, iomap left it to the file system to end the write in a task,
	 * and the page cache only drops pages there */
	.fop_flags      = FOP_DONTCACHE,
#endif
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

	generic_fillattr(idmap, request_mask, inode, stat);
	generic_fill_statx_attr(inode, stat);
	stat->attributes_mask |= STATX_ATTR_NODUMP;
	if (ADVFS_I(inode)->bsd_flags & ADVFS_UF_NODUMP)
		stat->attributes |= STATX_ATTR_NODUMP;
	stat->blksize = 1U << sbi->blk_bits;

	if ((request_mask & STATX_DIOALIGN) && S_ISREG(inode->i_mode)) {
		stat->dio_mem_align = READ_ONCE(sbi->dio_mem_align);
		stat->dio_offset_align = READ_ONCE(sbi->dio_offset_align);
		stat->result_mask |= STATX_DIOALIGN;
	}
#ifdef ADVFS_ATOMIC_WRITES
	if ((request_mask & STATX_WRITE_ATOMIC) && S_ISREG(inode->i_mode)) {
		/* A new volume can change them */
		uint32_t min = READ_ONCE(sbi->atomic_min);
		uint32_t max = READ_ONCE(sbi->atomic_max);

		if (min > max)
			min = max = 0;
		generic_fill_statx_atomic_writes(stat, min, max, 0);
	}
#endif
	return 0;
}

/* lsattr and chattr, as far as the flags on disk go */
#define ADVFS_FL_SUPPORTED	(FS_IMMUTABLE_FL | FS_APPEND_FL | FS_NODUMP_FL)

void advfs_set_inode_flags(struct inode *inode, uint32_t bsd)
{
	unsigned int flags = 0;

	if (bsd & (ADVFS_UF_IMMUTABLE | ADVFS_SF_IMMUTABLE))
		flags |= S_IMMUTABLE;
	if (bsd & (ADVFS_UF_APPEND | ADVFS_SF_APPEND))
		flags |= S_APPEND;
	inode_set_flags(inode, flags, S_IMMUTABLE | S_APPEND);
}

void advfs_fill_fileattr(const struct inode *inode, uint32_t bsd,
    advfs_fileattr_t *fa)
{
	u32 flags = 0;

	if (IS_IMMUTABLE(inode))
		flags |= FS_IMMUTABLE_FL;
	if (IS_APPEND(inode))
		flags |= FS_APPEND_FL;
	if (bsd & ADVFS_UF_NODUMP)
		flags |= FS_NODUMP_FL;
	fileattr_fill_flags(fa, flags);
}

/* What chattr wants, as the flags on disk. The others in @bsd stay. */
int advfs_take_fileattr(const advfs_fileattr_t *fa, uint32_t *bsd)
{
	if (fileattr_has_fsx(fa) || fa->flags & ~ADVFS_FL_SUPPORTED)
		return -EOPNOTSUPP;
	/* One that is set stays what it is, the owner's or that of root */
	if (!(fa->flags & FS_IMMUTABLE_FL))
		*bsd &= ~(ADVFS_UF_IMMUTABLE | ADVFS_SF_IMMUTABLE);
	else if (!(*bsd & ADVFS_UF_IMMUTABLE))
		*bsd |= ADVFS_SF_IMMUTABLE;
	if (!(fa->flags & FS_APPEND_FL))
		*bsd &= ~(ADVFS_UF_APPEND | ADVFS_SF_APPEND);
	else if (!(*bsd & ADVFS_UF_APPEND))
		*bsd |= ADVFS_SF_APPEND;
	*bsd &= ~ADVFS_UF_NODUMP;
	if (fa->flags & FS_NODUMP_FL)
		*bsd |= ADVFS_UF_NODUMP;
	return 0;
}

int advfs_fileattr_get(struct dentry *dentry, advfs_fileattr_t *fa)
{
	struct inode *inode = d_inode(dentry);

	advfs_fill_fileattr(inode, ADVFS_I(inode)->bsd_flags, fa);
	return 0;
}

/* The VFS has checked the permission to change these */
int advfs_fileattr_set(advfs_idmap_t *idmap, struct dentry *dentry,
    advfs_fileattr_t *fa)
{
	struct inode *inode = d_inode(dentry);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	uint32_t bsd = ii->bsd_flags;
	int err;

	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;
	err = advfs_take_fileattr(fa, &bsd);
	if (err)
		return err;
	/* A quota file that is in use stays immutable */
	if (IS_NOQUOTA(inode))
		return -EPERM;

	WRITE_ONCE(ii->bsd_flags, bsd);
	advfs_set_inode_flags(inode, bsd);
	inode_set_ctime_current(inode);
	mark_inode_dirty(inode);
	return 0;
}

const struct inode_operations advfs_file_iops = {
	.fileattr_get = advfs_fileattr_get,
	.fileattr_set = advfs_fileattr_set,
	.getattr  = advfs_getattr,
	.setattr  = advfs_setattr,
	.listxattr = advfs_listxattr,
	.get_inode_acl = advfs_get_acl,
	.set_acl  = advfs_set_acl,
	.fiemap   = advfs_fiemap,
};

/* Devices, pipes and sockets */
const struct inode_operations advfs_special_iops = {
	.getattr  = advfs_getattr,
	.setattr  = advfs_setattr,
	.listxattr = advfs_listxattr,
	.get_inode_acl = advfs_get_acl,
	.set_acl  = advfs_set_acl,
};

/* ------------------------------------------------------------------ */
/* Symlink support (Phase 3.9): target stored as file data            */
/* ------------------------------------------------------------------ */

static const char *advfs_get_link(struct dentry *dentry, struct inode *inode,
    struct delayed_call *done)
{
	loff_t size = i_size_read(inode);
	struct page *page;

	if (!dentry)
		return ERR_PTR(-ECHILD);	/* RCU-walk: bail to ref-walk */

	/* Here and not when the inode is read, so that it can be deleted */
	if (size <= 0 || size >= PAGE_SIZE) {
		advfs_corrupt(inode->i_sb, "ino %llu: symlink of %lld bytes\n",
		    (unsigned long long)inode->i_ino, size);
		return ERR_PTR(-EUCLEAN);
	}

	page = read_mapping_page(inode->i_mapping, 0, NULL);
	if (IS_ERR(page))
		return ERR_CAST(page);

	/* Nothing on disk says that the target ends with a zero */
	nd_terminate_link(page_address(page), size, PAGE_SIZE - 1);
	set_delayed_call(done, page_put_link, page);
	return page_address(page);
}

const struct inode_operations advfs_symlink_iops = {
	.get_link = advfs_get_link,
	.listxattr = advfs_listxattr,
	.setattr  = advfs_setattr,
	.getattr  = advfs_getattr,
};
