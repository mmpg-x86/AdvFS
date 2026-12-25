// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_io_kern.c -- kernel I/O backend for advfs_io_ops_t.
 *
 * Implements the read callback using sb_bread.  Write and flush are
 * NULL for Phase 1 (read-only mount).
 *
 * The advfs_kern_ctx is embedded in advfs_sb_info (not static) to
 * support multiple concurrent mounts.
 */

#include "advfs_internal.h"

/* Has the page cache of bdev failed to write something since the mount? */
static bool advfs_write_lost(struct advfs_sb_info *sbi,
    struct block_device *bdev)
{
	uint32_t i;

	for (i = 0; sbi->vols && i < sbi->max_vd_index; i++) {
		struct advfs_volume *vol = &sbi->vols[i];

		if (vol->bdev == bdev && vol->io.ctx)
			return filemap_check_wb_err(bdev->bd_mapping,
			    vol->kern_ctx.wb_err);
	}
	return false;
}

/*
 * __bread() for metadata. A buffer that could not be written in the background
 * is not uptodate any more, or is gone, and __bread() would read what the disk
 * had before. Changes on top of that would lose the ones in between. So once a
 * write has failed, only what is still in memory can be used. The next
 * checkpoint ends the log, and the next mount replays it.
 */
struct buffer_head *advfs_bread(struct advfs_sb_info *sbi,
    struct block_device *bdev, sector_t blk)
{
	struct buffer_head *bh = __getblk(bdev, blk, ADVFS_BH_SIZE);
	bool uptodate;

	if (!bh)
		return NULL;
	uptodate = buffer_uptodate(bh);
	smp_rmb();	/* the error is noted before the flag is cleared */
	if ((!uptodate || buffer_write_io_error(bh)) &&
	    advfs_write_lost(sbi, bdev)) {
		pr_err_ratelimited("block %llu: metadata was not written, and the old one is not used\n",
		    sbi->sb->s_id, (unsigned long long)blk);
		brelse(bh);
		return NULL;
	}
	if (uptodate)
		return bh;
	brelse(bh);
	return __bread(bdev, blk, ADVFS_BH_SIZE);
}

/*
 * kern_read -- read len bytes at byte offset off into buf.
 *
 * Maps byte offset to blocks of ADVFS_BH_SIZE.
 * One advfs_bread() per block touched.  brelse immediately after memcpy.
 */
static int
kern_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	struct advfs_kern_ctx *kc = ctx;
	struct super_block *sb = kc->sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint8_t *dst = buf;

	/* Guard against corrupt on-disk bCnt requesting unbounded reads */
	if (len > ADVFS_PGSZ) {
		atomic64_inc(&sbi->stat_io_errors);
		return ADVFS_E_IO;
	}

	while (len > 0) {
		struct buffer_head *bh;
		sector_t blk = off / ADVFS_BH_SIZE;
		size_t blk_off = off % ADVFS_BH_SIZE;
		size_t chunk = ADVFS_BH_SIZE - blk_off;

		if (chunk > len)
			chunk = len;

		/* Bounds check: reject reads beyond device */
		if (blk >= (sector_t)(bdev_nr_sectors(kc->bdev) /
		    (ADVFS_BH_SIZE / 512))) {
			atomic64_inc(&sbi->stat_io_errors);
			return ADVFS_E_IO;
		}

		bh = advfs_bread(sbi, kc->bdev, blk);
		if (!bh) {
			atomic64_inc(&sbi->stat_io_errors);
			return ADVFS_E_IO;
		}

		memcpy(dst, bh->b_data + blk_off, chunk);
		brelse(bh);

		atomic64_inc(&sbi->stat_kern_reads);
		dst += chunk;
		off += chunk;
		len -= chunk;
	}
	return ADVFS_E_OK;
}

static int
kern_write(void *ctx, uint64_t off, const void *buf, size_t len)
{
	struct advfs_kern_ctx *kc = ctx;
	struct super_block *sb = kc->sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	const uint8_t *src = buf;

	if (len > ADVFS_PGSZ) {
		atomic64_inc(&sbi->stat_io_errors);
		return ADVFS_E_IO;
	}

	while (len > 0) {
		struct buffer_head *bh;
		sector_t blk = off / ADVFS_BH_SIZE;
		size_t blk_off = off % ADVFS_BH_SIZE;
		size_t chunk = ADVFS_BH_SIZE - blk_off;

		if (chunk > len)
			chunk = len;

		if (chunk == ADVFS_BH_SIZE && blk_off == 0)
			bh = __getblk(kc->bdev, blk, ADVFS_BH_SIZE);
		else
			bh = advfs_bread(sbi, kc->bdev, blk);

		if (!bh) {
			atomic64_inc(&sbi->stat_io_errors);
			return ADVFS_E_IO;
		}

		lock_buffer(bh);
		memcpy(bh->b_data + blk_off, src, chunk);
		set_buffer_uptodate(bh);
		mark_buffer_dirty(bh);
		unlock_buffer(bh);
		brelse(bh);

		src += chunk;
		off += chunk;
		len -= chunk;
	}
	return ADVFS_E_OK;
}

static int
kern_flush(void *ctx)
{
	struct advfs_kern_ctx *kc = ctx;

	/* sync_blockdev() only waits for the writes to complete. They can
	 * still sit in a volatile device cache, so flush that as well. */
	if (sync_blockdev(kc->bdev) || blkdev_issue_flush(kc->bdev))
		return ADVFS_E_IO;
	/* The error of a write that nobody waited for goes to who syncs the
	 * device first, and that can have been another program */
	if (filemap_check_wb_err(kc->bdev->bd_mapping, kc->wb_err))
		return ADVFS_E_IO;
	return ADVFS_E_OK;
}

void
advfs_io_kern_init(advfs_io_ops_t *io, struct advfs_kern_ctx *kc,
    struct super_block *sb, struct block_device *bdev)
{
	kc->sb = sb;
	kc->bdev = bdev;
	/* Older errors are not ours */
	kc->wb_err = 0;
	errseq_check_and_advance(&bdev->bd_mapping->wb_err, &kc->wb_err);
	io->read  = kern_read;
	/* A read-only mount still replays the log, and can become writable
	 * later, unless the device cannot be written to */
	if (bdev_read_only(bdev)) {
		io->write = NULL;
		io->flush = NULL;
	} else {
		io->write = kern_write;
		io->flush = kern_flush;
	}
	io->ctx   = kc;
}
