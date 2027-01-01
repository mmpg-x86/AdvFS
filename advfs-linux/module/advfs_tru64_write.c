// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_tru64_write.c -- change files in domains written by Tru64 UNIX.
 *
 * Only with the mount option tru64_write.
 *
 * Data go to their blocks through the page cache, without the log. All metadata
 * are changed in transactions, see advfs_tru64_jnl.c.
 */

#include "advfs_tru64.h"
#include <linux/blkdev.h>
#include <linux/falloc.h>
#include <linux/filelock.h>
#include <linux/iomap.h>
#include <linux/swap.h>
#include <linux/pagemap.h>
#include <linux/sort.h>
#include <linux/splice.h>
#include <linux/unaligned.h>
#include <linux/writeback.h>

/*
 * A record in the mcells of a file from @at on, to be changed by the current
 * transaction.
 */
void *t64_txn_rec(struct super_block *sb, bool rsvd,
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

/* The stat data of a file, for the current transaction to change */
struct t64_stat *t64_txn_stat(struct inode *inode)
{
	const struct t64_mcell_at at = { .vd = T64_I(inode)->vd,
	    .mcid = T64_I(inode)->mcid };

	return t64_txn_rec(inode->i_sb, false, at, T64_BMTR_FS_STAT,
	    sizeof(struct t64_stat));
}

void t64_put_times(const struct inode *inode, struct t64_stat *st)
{
	struct timespec64 ts = inode_get_atime(inode);

	st->atime = cpu_to_le32(ts.tv_sec);
	st->uatime = cpu_to_le32(ts.tv_nsec);
	ts = inode_get_mtime(inode);
	st->mtime = cpu_to_le32(ts.tv_sec);
	st->umtime = cpu_to_le32(ts.tv_nsec);
	ts = inode_get_ctime(inode);
	st->ctime = cpu_to_le32(ts.tv_sec);
	st->uctime = cpu_to_le32(ts.tv_nsec);
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

/* Tru64 logs the data of some files. That is not possible here yet. Only the
 * module writes to the quota files. */
bool t64_can_overwrite(const struct t64_inode *ti)
{
	return T64_SB(ti->vfs_inode.i_sb)->jnl && !ti->logged &&
	    !ti->doubtful && !t64_is_quota(ti) && ti->file.map.stripes <= 1;
}

bool t64_can_resize(const struct t64_inode *ti)
{
	return t64_can_overwrite(ti) && !ti->file.map.striped;
}

/* The size that the volume may have. With map_lock. */
loff_t t64_disk_size(struct inode *inode)
{
	loff_t size = i_size_read(inode);

	return S_ISREG(inode->i_mode) ? min(size, T64_I(inode)->uw.safe_size) :
	    size;
}

/* Clear the blocks that the file has between pos and to on the volume. What the
 * page cache has of them must be zeros. */
static int t64_zero_blocks(struct inode *inode, loff_t pos, loff_t to)
{
	loff_t next;
	int err;

	for (; pos < to; pos = next) {
		struct iomap iomap = {};

		err = t64_iomap_begin(inode, pos, to - pos, IOMAP_REPORT,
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
 * Make everything between the end of the file and to read as zeros, before the
 * file grows over it. Its blocks behind the end can have anything in them. The
 * page with the end in it can be in the page cache, with something stored behind
 * the end with mmap, and is cleared there. It is behind safe_size or the end, so
 * it goes to the volume before the new size.
 * See advfs_clear_past_eof() for the others.
 */
static int t64_clear_past_eof(struct inode *inode, loff_t to)
{
	loff_t pos = i_size_read(inode);
	loff_t next = round_up(pos, PAGE_SIZE);

	/* See advfs_clear_past_eof() */
	inode_dio_wait(inode);
	if (pos < next && pos < to) {
		int err = iomap_zero_range(inode, pos, min(next, to) - pos,
		    NULL, T64_IOMAP, &t64_write_ops, NULL);

		if (err)
			return err;
	}
	/* Until the size changes, writeback only writes the block with the end
	 * and takes the page for clean, so the rest of its blocks too */
	return t64_zero_blocks(inode, round_up(pos, i_blocksize(inode)),
	    round_up(to, i_blocksize(inode)));
}

/* With the lookup that t64_writeback_range() has made */
struct t64_writepage_ctx {
	struct iomap_writepage_ctx wpc;
	u32 cuts;
};

static ssize_t t64_writeback_range(struct iomap_writepage_ctx *wpc,
    struct folio *folio, u64 offset, unsigned int len, u64 end_pos)
{
	struct t64_writepage_ctx *ctx =
	    container_of(wpc, struct t64_writepage_ctx, wpc);
	const struct iomap *iomap = &wpc->iomap;
	u32 cuts = READ_ONCE(T64_I(wpc->inode)->cuts);
	int err;

	/* iomap drops the dirty pages then */
	if (t64_is_shutdown(wpc->inode->i_sb))
		return -EIO;

	/* The file can have been cut off here, and have other blocks now. Not
	 * for this folio, which is locked. */
	if (iomap->type != IOMAP_MAPPED || offset < iomap->offset ||
	    offset >= iomap->offset + iomap->length || ctx->cuts != cuts) {
		ctx->cuts = cuts;
		wpc->iomap.flags = 0;
		err = t64_iomap_begin(wpc->inode, offset, len, IOMAP_REPORT,
		    &wpc->iomap, NULL);
		if (err) {
			advfs_uw_no_place(wpc->inode, &T64_I(wpc->inode)->uw,
			    offset);
			return err;
		}
	}
	return iomap_add_to_ioend(wpc, folio, offset, end_pos, len);
}

static void t64_written(struct bio *bio)
{
	advfs_uw_end_bio(bio, &T64_I(iomap_ioend_from_bio(bio)->io_inode)->uw);
}

static int t64_writeback_submit(struct iomap_writepage_ctx *wpc, int error)
{
	struct iomap_ioend *ioend = wpc->wb_ctx;

	if (advfs_uw_wants(&T64_I(wpc->inode)->uw, ioend))
		ioend->io_bio.bi_end_io = t64_written;
	return iomap_ioend_writeback_submit(wpc, error);
}

static const struct iomap_writeback_ops t64_writeback_ops = {
	.writeback_range  = t64_writeback_range,
	.writeback_submit = t64_writeback_submit,
};

static int t64_writepages(struct address_space *mapping,
    struct writeback_control *wbc)
{
	struct t64_writepage_ctx ctx = {
		.wpc.inode = mapping->host,
		.wpc.wbc   = wbc,
		.wpc.ops   = &t64_writeback_ops,
	};

	return iomap_writepages(&ctx.wpc);
}

static int t64_swap_activate(struct swap_info_struct *sis,
    struct file *swap_file, sector_t *span)
{
	struct inode *inode = file_inode(swap_file);
	struct t64_inode *ti = T64_I(inode);
	int err;

	if (t64_is_shutdown(inode->i_sb))
		return -EIO;
	if (!t64_can_overwrite(ti))
		return -EOPNOTSUPP;
	/* It has to survive a crash with the blocks that it has now */
	err = vfs_fsync(swap_file, 1);
	if (err)
		return err;
	/* Blocks that have to be cleared yet, or that have other files in them */
	if (advfs_uw_any(&ti->uw) || t64_frag_size(ti))
		return -EINVAL;
	sis->bdev = t64_vol(inode->i_sb, ti->vd)->bdev;
	return iomap_swapfile_activate(sis, swap_file, span, T64_IOMAP);
}

/* FIBMAP cannot say which volume a block is on */
static sector_t t64_bmap(struct address_space *mapping, sector_t block)
{
	if (T64_SB(mapping->host->i_sb)->vd_cnt > 1)
		return 0;
	return iomap_bmap(mapping, block, T64_IOMAP);
}

static int t64_error_remove_folio(struct address_space *mapping,
    struct folio *folio)
{
	return advfs_uw_remove_folio(mapping, folio, &T64_I(mapping->host)->uw);
}

const struct address_space_operations t64_rw_aops = {
	.bmap		= t64_bmap,
	.swap_activate	= t64_swap_activate,
	.read_folio	= t64_read_folio,
	.readahead	= t64_readahead,
	.writepages	= t64_writepages,
	.dirty_folio	= iomap_dirty_folio,
	.release_folio	= iomap_release_folio,
	.invalidate_folio = iomap_invalidate_folio,
	.migrate_folio	= filemap_migrate_folio,
	.is_partially_uptodate = iomap_is_partially_uptodate,
	.error_remove_folio = t64_error_remove_folio,
};

/* See advfs_dio_write_end_io() */
static int t64_dio_end_io(struct kiocb *iocb, ssize_t size, int error,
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

static const struct iomap_dio_ops t64_dio_write_ops = {
	.end_io = t64_dio_end_io,
};

/* Does the file have blocks for all of the range? Those of a frag do not count. */
static bool t64_range_mapped(struct t64_inode *ti, loff_t pos, size_t len)
{
	const u32 last = (pos + len - 1) >> ADVFS_PGSHIFT;
	u32 page = pos >> ADVFS_PGSHIFT, vd, blk, count;

	while (page <= last) {
		if (!t64_lookup_block(ti, page, &vd, &blk, &count))
			return false;
		if (count > last - page)
			break;
		page += count;
	}
	return true;
}

/* A direct write to blocks that the file has, together with others. -EAGAIN if
 * it is not one of these. See advfs_dio_overwrite(). */
static ssize_t t64_dio_overwrite(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct t64_inode *ti = T64_I(inode);
	const size_t len = iov_iter_count(from);
	const loff_t pos = iocb->ki_pos;
	ssize_t ret = -EAGAIN;

	if (iocb->ki_flags & IOCB_APPEND || !len)
		return -EAGAIN;
	inode_lock_shared(inode);
	/* What file_remove_privs() would do needs the lock for itself */
	if (!IS_NOSEC(inode) || pos < 0 || pos >= i_size_read(inode) ||
	    len > i_size_read(inode) - pos || advfs_uw_any(&ti->uw) ||
	    !t64_range_mapped(ti, pos, len))
		goto out;
	ret = generic_write_checks(iocb, from);
	if (ret <= 0)
		goto out;
	ret = file_update_time(iocb->ki_filp);
	if (ret)
		goto out;
	ret = iomap_dio_rw(iocb, from, T64_IOMAP, &t64_dio_write_ops, 0, NULL,
	    0);
	if (ret == -ENOTBLK)
		ret = -EAGAIN;
out:
	inode_unlock_shared(inode);
	return ret;
}

ssize_t t64_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	bool sync = true;
	loff_t size;
	ssize_t ret;

	if (t64_is_shutdown(inode->i_sb))
		return -EIO;
	if (!t64_can_overwrite(T64_I(inode)))
		return -EOPNOTSUPP;
	if (iocb->ki_flags & IOCB_DIRECT) {
		ret = t64_dio_overwrite(iocb, from);
		if (ret != -EAGAIN)
			return ret;
	}
	inode_lock(inode);
	/* It can have been waiting for the lock */
	ret = t64_is_shutdown(inode->i_sb) ? -EIO :
	    generic_write_checks(iocb, from);
	if (ret <= 0)
		goto out;
	size = i_size_read(inode);
	if (ret > size - iocb->ki_pos && !t64_can_resize(T64_I(inode))) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	ret = t64_move_frag(inode, iocb->ki_pos + ret);
	if (!ret)
		ret = file_remove_privs(iocb->ki_filp);
	if (!ret)
		ret = file_update_time(iocb->ki_filp);
	if (!ret && iocb->ki_pos > size)
		ret = t64_clear_past_eof(inode, iocb->ki_pos);
	if (ret)
		goto dirty;
	/* Blocks that could not be written are cleared with the page cache as the
	 * lock, so they are written through it too */
	ret = -ENOTBLK;
	if (iocb->ki_flags & IOCB_DIRECT && !advfs_uw_any(&T64_I(inode)->uw)) {
		/* A direct write up to the end of the file has zeros behind it
		 * for the rest of the block. This one can be there. */
		if (!IS_ALIGNED(size, i_blocksize(inode)))
			inode_dio_wait(inode);
		ret = iomap_dio_rw(iocb, from, T64_IOMAP, &t64_dio_write_ops,
		    IOMAP_DIO_FORCE_WAIT, NULL, 0);
		sync = false;			/* it has done that */
	}
	if (ret == -ENOTBLK) {
		/* What is in the block already has to be on the volume */
		inode_dio_wait(inode);
		sync = true;
		ret = iomap_file_buffered_write(iocb, from, T64_IOMAP,
		    &t64_write_ops, NULL);
	}
dirty:
	if (i_size_read(inode) != size)
		mark_inode_dirty(inode);
out:
	inode_unlock(inode);
	return ret > 0 && sync ? generic_write_sync(iocb, ret) : ret;
}

/* Has the file blocks that are not good yet, or another size on the volume? */
static bool t64_not_stored(struct inode *inode)
{
	const struct t64_inode *ti = T64_I(inode);

	return S_ISREG(inode->i_mode) && (advfs_uw_any(&ti->uw) ||
	    i_size_read(inode) != READ_ONCE(ti->stored_size));
}

/* The inode lock can be held */
int t64_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct inode *inode = file->f_mapping->host;
	struct super_block *sb = inode->i_sb;
	const u32 skips = READ_ONCE(T64_I(inode)->skips);
	const bool rdonly = sb_rdonly(sb);
	int err, ret;
	bool again;

	if (t64_is_shutdown(sb))
		return -EIO;
	if (!T64_SB(sb)->jnl)
		return 0;
	ret = file_write_and_wait_range(file, start, end);
	if (ret)
		return ret;
	/* See advfs_fsync(). The inode is clean after an error, too. A frozen
	 * file system has no dirty inodes, so this must wait then. */
	again = !rdonly && t64_not_stored(inode);
	if (again) {
		sb_start_intwrite(sb);
		mark_inode_dirty_sync(inode);
	}
	ret = sync_inode_metadata(inode, 1);
	if (again)
		sb_end_intwrite(sb);
	err = t64_jnl_sync(sb);
	ret = ret ? ret : err;
	/* It waits for a mount that writes. A remount can have been going on,
	 * from or to read-only: then nothing was stored either. */
	if (!ret && (rdonly || skips != READ_ONCE(T64_I(inode)->skips)) &&
	    t64_not_stored(inode))
		ret = -EIO;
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
	if (t64_is_shutdown(file_inode(file)->i_sb))
		return -EIO;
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

/* All of the file from @pos to @end gets blocks. The new ones are cleared, also
 * those behind the end of the file: Tru64 does not do that when it grows. */
static int t64_fill_range(struct inode *inode, loff_t pos, loff_t end)
{
	struct t64_inode *ti = T64_I(inode);
	u32 page = pos >> ADVFS_PGSHIFT;
	const u32 last = (end - 1) >> ADVFS_PGSHIFT;
	u32 vd, blk, count;
	int err;

	while (page <= last) {
		if (t64_lookup_block(ti, page, &vd, &blk, &count)) {
			if (count > last - page)
				break;
			page += count;
			continue;
		}
		err = t64_fill(inode, page, last - page + 1, end);
		if (err)
			return err;
		if (fatal_signal_pending(current))
			return -EINTR;
		cond_resched();
	}
	return 0;
}

/* Clear a part of a page, or up to the end of the file */
static int t64_zero_part(struct inode *inode, loff_t pos, loff_t end)
{
	end = min(end, i_size_read(inode));
	if (pos >= end)
		return 0;
	return iomap_zero_range(inode, pos, end - pos, NULL, T64_IOMAP,
	    &t64_write_ops, NULL);
}

/* Make the file from @pos to @end read as zeros. With @punch the pages that are
 * inside lose their blocks. Called with the invalidate lock. */
static int t64_zero_range(struct inode *inode, loff_t pos, loff_t end,
    bool punch)
{
	const loff_t bsize = punch ? ADVFS_PGSZ : PAGE_SIZE;
	struct address_space *mapping = inode->i_mapping;
	const loff_t size = i_size_read(inode);
	loff_t first = round_up(pos, bsize), last = round_down(end, bsize);
	int err;

	/* What is behind the end is cleared when the file grows */
	if (end >= size)
		last = punch ? max(last, round_up(size, bsize)) :
		    round_up(size, bsize);
	err = t64_zero_part(inode, pos, min(first, end));
	if (!err && last >= first)
		err = t64_zero_part(inode, last, end);
	if (err || first >= last)
		return err;

	/* New blocks behind the end of the file on disk have what another file
	 * has left there until writeback, see advfs_zero_file_range() */
	err = filemap_write_and_wait_range(mapping, first, last - 1);
	if (err)
		return err;
	truncate_pagecache_range(inode, first, last - 1);
	if (punch)
		return t64_punch(inode, first >> ADVFS_PGSHIFT,
		    last >> ADVFS_PGSHIFT);
	return t64_zero_blocks(inode, first, last);
}

/*
 * Tru64 has no mark for space without data, so there are zeros on the volume
 * for all of it. If that does not work and the file was to grow, the blocks that
 * are new behind its last one are freed. Holes that were filled in front of
 * that stay filled.
 */
static long t64_fallocate(struct file *file, int mode, loff_t offset,
    loff_t len)
{
	struct inode *inode = file_inode(file);
	const loff_t end = offset + len;
	const bool punch = mode & FALLOC_FL_PUNCH_HOLE;
	loff_t size;
	bool grows;
	int err;

	if (mode & ~(FALLOC_FL_KEEP_SIZE | FALLOC_FL_ZERO_RANGE |
	    FALLOC_FL_PUNCH_HOLE) ||
	    !t64_can_resize(T64_I(inode)))
		return -EOPNOTSUPP;
	inode_lock(inode);
	if (t64_is_shutdown(inode->i_sb)) {
		inode_unlock(inode);
		return -EIO;
	}
	/* The VFS has looked without the lock, which swapon has until the file
	 * is a swap file */
	if (IS_SWAPFILE(inode)) {
		inode_unlock(inode);
		return -ETXTBSY;
	}
	size = i_size_read(inode);
	grows = !(mode & FALLOC_FL_KEEP_SIZE) && end > size;
	err = grows ? inode_newsize_ok(inode, end) : 0;
	if (!err)
		err = file_modified(file);
	inode_dio_wait(inode);
	if (!err)
		err = t64_move_frag(inode, end);
	if (!err && mode & (FALLOC_FL_ZERO_RANGE | FALLOC_FL_PUNCH_HOLE)) {
		filemap_invalidate_lock(inode->i_mapping);
		err = t64_zero_range(inode, offset, end, punch);
		filemap_invalidate_unlock(inode->i_mapping);
	}
	/* First, so that it only clears blocks that the file had before */
	if (!err && grows)
		err = t64_clear_past_eof(inode, end);
	if (!err && !punch) {
		/* What was reserved before stays */
		const loff_t old = max(size,
		    (loff_t)t64_blocks_end(T64_I(inode)) << ADVFS_PGSHIFT);

		err = t64_fill_range(inode, offset, end);
		if (err && grows) {
			int undo;

			filemap_invalidate_lock(inode->i_mapping);
			undo = t64_cut(inode, old);
			filemap_invalidate_unlock(inode->i_mapping);
			err = undo ? undo : err;
		} else if (grows) {
			truncate_setsize(inode, end);
		}
	}
	mark_inode_dirty(inode);
	inode_unlock(inode);
	if (!err && (file->f_flags & O_DSYNC || IS_SYNC(inode)))
		err = vfs_fsync(file, 0);
	return err;
}

const struct file_operations t64_rw_file_fops = {
	.open		= t64_file_open,
	.llseek		= t64_llseek,
	.read_iter	= t64_read_iter,
	.write_iter	= t64_write_iter,
	.mmap		= t64_file_mmap,
	.fsync		= t64_fsync,
	.splice_read	= t64_splice_read,
	.splice_write	= iter_file_splice_write,
	.fallocate	= t64_fallocate,
	.setlease	= generic_setlease,
	.unlocked_ioctl	= t64_ioctl,
	.compat_ioctl	= t64_ioctl,
};

/* A file gets another size. Called with the inode lock. */
static int t64_set_size(struct inode *inode, loff_t size)
{
	struct address_space *mapping = inode->i_mapping;
	int err;

	if (!S_ISREG(inode->i_mode) || !t64_can_resize(T64_I(inode)))
		return -EOPNOTSUPP;
	inode_dio_wait(inode);
	err = t64_move_frag(inode, size);
	if (err)
		return err;
	if (size > i_size_read(inode)) {
		err = t64_clear_past_eof(inode, size);
		if (!err)
			truncate_setsize(inode, size);
	} else {
		loff_t next = min(round_up(size, i_blocksize(inode)),
		    i_size_read(inode));

		/* The rest of the block with the end can be seen with mmap */
		if (size < next) {
			err = iomap_zero_range(inode, size, next - size, NULL,
			    T64_IOMAP, &t64_write_ops, NULL);
			if (err)
				return err;
		}
		/* No page behind the new end can be read from blocks that are
		 * about to be another file's */
		filemap_invalidate_lock(mapping);
		truncate_setsize(inode, size);
		err = t64_cut(inode, size);
		filemap_invalidate_unlock(mapping);
	}
	mark_inode_dirty(inode);
	return err;
}

int t64_setattr(advfs_idmap_t *idmap, struct dentry *dentry,
    struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	kuid_t uid = inode->i_uid;
	kgid_t gid = inode->i_gid;
	bool resize = false;
	int err;

	if (t64_is_shutdown(inode->i_sb))
		return -EIO;
	err = setattr_prepare(idmap, dentry, attr);
	if (err)
		return err;
	if ((attr->ia_valid & ATTR_MODE) && attr->ia_mode != inode->i_mode) {
		err = t64_no_acl(inode);
		if (err)
			return err;
	}
	if (attr->ia_valid & ATTR_SIZE) {
		resize = attr->ia_size != i_size_read(inode);
		/* Also without a change: there can be blocks behind the end,
		 * but not behind a frag */
		if (resize || (t64_can_resize(T64_I(inode)) &&
		    !T64_I(inode)->frag_kb))
			err = t64_set_size(inode, attr->ia_size);
		if (err)
			return err;
	}
	if (i_uid_needs_update(idmap, attr, inode))
		uid = from_vfsuid(idmap, i_user_ns(inode), attr->ia_vfsuid);
	if (i_gid_needs_update(idmap, attr, inode))
		gid = from_vfsgid(idmap, i_user_ns(inode), attr->ia_vfsgid);
	if (!uid_eq(uid, inode->i_uid) || !gid_eq(gid, inode->i_gid)) {
		err = t64_chown(inode, uid, gid);
		if (err)
			return err;
	}
	setattr_copy(idmap, inode, attr);
	if (resize && !(attr->ia_valid & (ATTR_MTIME | ATTR_CTIME)))
		inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
	mark_inode_dirty(inode);
	return 0;
}

/*
 * The stat data. A crash after that must not show what was in new blocks before,
 * so what the file has for them goes to the volume before the size does. See
 * advfs_store_inode_free() for the loop.
 */
static int t64_store_inode(struct inode *inode)
{
	struct t64_inode *ti = T64_I(inode);
	struct super_block *sb = inode->i_sb;
	struct t64_stat *st;
	int err;

	if (!T64_SB(sb)->jnl)
		return -EROFS;
	if (t64_is_shutdown(sb))
		return -EIO;
	/* The volume is marked as unmounted then. What could not be stored
	 * before that waits for a mount that writes. */
	if (sb_rdonly(sb)) {
		WRITE_ONCE(ti->skips, READ_ONCE(ti->skips) + 1);
		return 0;
	}
	mutex_lock(&ti->map_lock);
	while (S_ISREG(inode->i_mode) &&
	    (i_size_read(inode) > ti->uw.safe_size || advfs_uw_any(&ti->uw))) {
		loff_t from = ti->uw.safe_size, size = i_size_read(inode);
		u32 cuts = ti->size_cuts;

		mutex_unlock(&ti->map_lock);
		if (size > from) {
			filemap_fdatawrite_range(inode->i_mapping, from,
			    size - 1);
			filemap_fdatawait_range_keep_errors(inode->i_mapping,
			    from, size - 1);
		}
		advfs_uw_fix(inode, &ti->uw, &ti->map_lock, t64_iomap_begin);
		mutex_lock(&ti->map_lock);
		if (cuts == ti->size_cuts) {
			advfs_uw_advance(&ti->uw, size);
			break;
		}
	}
	err = t64_txn_begin(sb, 1);
	if (err) {
		if (err == -EROFS) {	/* it has become read-only */
			WRITE_ONCE(ti->skips, READ_ONCE(ti->skips) + 1);
			err = 0;
		}
		goto out;
	}
	st = t64_txn_stat(inode);
	if (IS_ERR(st)) {
		t64_txn_abort(sb);
		err = PTR_ERR(st);
		goto out;
	}
	ti->stored_size = t64_disk_size(inode);
	put_unaligned_le64(ti->stored_size, &st->size);
	st->mode = cpu_to_le32(inode->i_mode);
	t64_put_times(inode, st);
	t64_txn_commit(sb);
out:
	mutex_unlock(&ti->map_lock);
	return err;
}

int t64_write_inode(struct inode *inode, struct writeback_control *wbc)
{
	const struct advfs_unwritten *uw = &T64_I(inode)->uw;
	int err = t64_store_inode(inode);

	if (!err && advfs_uw_any(uw))
		err = READ_ONCE(uw->err) == -ENOMEM ? -ENOMEM : -EIO;
	/* Once more, so no error yet */
	if (err == -ENOMEM) {
		mark_inode_dirty(inode);
	} else if (err) {
		/* See advfs_write_inode() */
		__filemap_set_wb_err(inode->i_mapping, err);
		errseq_set(&inode->i_sb->s_wb_err, err);
	}
	return err;
}

/* ------------------------------------------------------------------ */
/* The domain                                                         */
/* ------------------------------------------------------------------ */

int t64_sync_fs(struct super_block *sb, int wait)
{
	if (t64_is_shutdown(sb))
		return -EIO;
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
	struct t64_sb *ts = T64_SB(sb);
	int err = 0;
	u32 i, k;

	down_read(&ts->rsvd_sem);

	for (i = 0; i < map->stripes && !err; i++) {
		const struct t64_list *l = &map->stripe[i];

		for (k = 0; k + 1 < l->count && !err; k++) {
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
				err = -EUCLEAN;
		}
	}
	up_read(&ts->rsvd_sem);
	return err;
}

/* A reserved file has got more blocks */
int t64_add_rsvd(struct super_block *sb, u32 blk, u32 pages, u32 cell)
{
	struct t64_sb *ts = T64_SB(sb);
	struct t64_ext *all;
	int err = -ENOMEM;
	u32 i;

	down_write(&ts->rsvd_sem);
	all = kvrealloc(ts->rsvd, array_size(ts->rsvd_count + 1, sizeof(*all)),
	    GFP_KERNEL);
	if (all) {
		ts->rsvd = all;
		for (i = ts->rsvd_count++; i && all[i - 1].blk > blk; i--)
			all[i] = all[i - 1];
		all[i] = (struct t64_ext){ .blk = blk, .page = pages,
		    .vd = cell };
		err = 0;
	}
	up_write(&ts->rsvd_sem);
	return err;
}

/* No other file may have the blocks of this one */
int t64_reserve_map(struct super_block *sb, const struct t64_map *map)
{
	u32 i, k;
	int err = 0;

	for (i = 0; i < map->stripes && !err; i++) {
		const struct t64_list *l = &map->stripe[i];

		for (k = 0; k + 1 < l->count && !err; k++) {
			struct t64_ext one[2] = { l->e[k],
			    { .page = l->e[k + 1].page, .blk = T64_XTNT_TERM } };
			struct t64_list list = { .e = one, .count = 2 };
			const struct t64_map part = { .stripe = &list,
			    .stripes = 1 };

			if (!t64_has_blk(one[0].blk))
				continue;
			/* Also not twice in this one */
			err = t64_check_data(sb, &part);
			if (!err)
				err = t64_add_rsvd(sb, one[0].blk, one[1].page -
				    one[0].page, T64_NO_CELL);
		}
	}
	return err;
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
		err = t64_reserve_map(sb, &ts->sets[i].tagdir.map);
		if (!err)
			err = t64_reserve_map(sb, &ts->sets[i].frags.map);
		if (err)
			advfs_err(sb, "the tag directory or the frag file of %s has blocks of other files: %d\n",
			    ts->sets[i].name, err);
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
	if (!ts->end_known)
		return "it was never written to, and its log was not read. Mount it again with tru64_write";
	if (end->newer || end->unsure)
		return "its log is damaged, see fsck_advfs";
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
	if (vol->cluster != T64_PG_BLKS)
		return "its bitmap does not count pages";
	if (bdev_logical_block_size(vol->bdev) > T64_BLK)
		return "the device cannot write blocks of 512 bytes";
	if ((u64)vol->blk_cnt * T64_BLK > bdev_nr_bytes(vol->bdev))
		return "the device is smaller than the volume";
	return NULL;
}

/* Free what is only needed for writing */
static void t64_forget_space(struct super_block *sb)
{
	struct t64_sb *ts = T64_SB(sb);

	t64_stop_space(t64_vol(sb, 1));
	kvfree(ts->rsvd);
	ts->rsvd = NULL;
	ts->rsvd_count = 0;
}

/*
 * The domain gets writable, for a mount or for a remount. Nothing else writes
 * until this is over, but after a remount files can be open, and be read.
 */
int t64_start_writing(struct super_block *sb)
{
	struct t64_sb *ts = T64_SB(sb);
	const char *why = t64_why_not(sb, &ts->end);
	const bool rdonly = sb_rdonly(sb);
	int err;

	if (why) {
		advfs_err(sb, "this domain can only be mounted read-only: %s\n",
		    why);
		return -EROFS;
	}
	err = t64_check_reserved(sb);
	if (!err)
		err = t64_start_space(sb);
	if (!err) {
		/* The mount has read some blocks through it */
		invalidate_bdev(sb->s_bdev);
		err = t64_set_state(sb, T64_VD_MOUNTED);
	}
	if (!err) {
		err = t64_jnl_start(sb, &ts->end);
		if (err)
			advfs_err(sb, "cannot write the log: %d\n", err);
	}
	if (!ts->jnl) {
		t64_forget_space(sb);
		return err;
	}
	ts->stuck = true;
	if (err)
		return err;
	/* All of that is in its place now */
	WRITE_ONCE(ts->replayed, false);
	err = t64_start_quota(sb);
	if (err && !sb->s_root) {
		t64_stop_writing(sb);
	} else if (err) {
		t64_stop_quota(sb);
		t64_set_state(sb, T64_VD_DISMOUNTED);
	} else {
		/* Now it is known which blocks the quota files have */
		t64_use_all_blocks(sb);
		ts->stuck = false;
		/* t64_txn_begin() looks for it */
		sb->s_flags &= ~SB_RDONLY;
		t64_finish_deleted(sb);
		if (rdonly)
			advfs_info(sb, "WRITABLE now, which is not complete and only for tests\n");
	}
	return err;
}

/* The unmount. After an error the volume stays marked as mounted. */
void t64_stop_writing(struct super_block *sb)
{
	bool write = !sb_rdonly(sb);

	if (!T64_SB(sb)->jnl)
		return;
	t64_stop_quota(sb);
	if (write)
		t64_set_state(sb, T64_VD_DISMOUNTED);
	t64_jnl_stop(sb, write);
}

/* @may_write: with the option tru64_write */
int advfs_tru64_reconfigure(struct super_block *sb, bool rdonly,
    bool may_write)
{
	struct t64_sb *ts = T64_SB(sb);
	int err;

	if (rdonly == sb_rdonly(sb))
		return 0;
	if (!rdonly && t64_is_shutdown(sb))
		return -EIO;
	if (!rdonly && !ts->jnl) {
		if (!may_write) {
			advfs_err(sb, "the option tru64_write is needed to write to the domain\n");
			return -EROFS;
		}
		return t64_start_writing(sb);
	}
	if (!rdonly && ts->stuck) {
		advfs_err(sb, "unmount the domain first and mount it with tru64_write to write to it\n");
		return -EROFS;
	}
	if (!rdonly)
		return t64_set_state(sb, T64_VD_MOUNTED);
	err = sync_filesystem(sb);
	if (err)
		return err;
	/* The VFS only sets it after this. fsync() of a file that is open for
	 * reading does not wait for that, and could change something after the
	 * mark. t64_txn_begin() looks for it. */
	sb->s_flags |= SB_RDONLY;
	err = t64_set_state(sb, T64_VD_DISMOUNTED);
	if (err)
		sb->s_flags &= ~SB_RDONLY;
	return err;
}
