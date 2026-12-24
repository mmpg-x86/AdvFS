// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_iomap.c -- iomap callbacks for buffered I/O, writeback, and mmap.
 *
 * Phase 2 Step 2.1: iomap_begin resolves cached extent map to physical
 * addresses for both reads and writes. Overwrite of existing blocks only;
 * allocation deferred to Step 2.2.
 *
 * Phase 4.2: per-extent I/O routing via advfs_kern_extent_t.vdIndex.
 * Each extent carries the volume it lives on; iomap->bdev is set
 * per-extent, not per-inode.
 *
 * Per DP-2.L: iomap_begin runs under i_rwsem (shared for writes).
 * Writeback iomap_begin runs WITHOUT i_rwsem — lockless extent lookup only.
 */

#include "advfs_internal.h"
#include <linux/iomap.h>

static int advfs_iomap_begin(struct inode *inode, loff_t pos, loff_t length,
    unsigned flags, struct iomap *iomap, struct iomap *srcmap)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	advfs_kern_extent_t *kxt = NULL;
	uint32_t fob;
	uint32_t base_vdblk = 0;
	uint32_t extent_vd = 0;
	loff_t extent_start = 0, extent_end = 0;
	loff_t hole_end = sb->s_maxbytes;

	fob = (uint32_t)(pos / ADVFS_PGSZ);

	/* Phase 4.2: RCU-protected extent lookup using advfs_kern_extent_t.
	 * Capture ALL extent bounds (base_vdblk, extent_start, extent_end,
	 * vdIndex) inside this single rcu_read_lock section.
	 * R2 fix (LT, review): eliminates the data race on the writeback
	 * path where i_rwsem is NOT held. */
	{
		advfs_kern_extent_t *xt;
		uint32_t xt_cnt;

		rcu_read_lock();
		xt = rcu_dereference(ii->xt);
		xt_cnt = xt ? READ_ONCE(ii->xt_count) : 0;
		kxt = advfs_kern_extent_lookup(xt, xt_cnt, fob);
		if (kxt) {
			uint32_t idx = (uint32_t)(kxt - xt);

			base_vdblk = kxt->vdBlk;
			extent_vd = kxt->vdIndex;

			/* Extent run boundaries — direct index from
			 * lookup pointer, O(1) instead of O(n) scan. */
			extent_start = (loff_t)xt[idx].bfPage * ADVFS_PGSZ;
			extent_end = (loff_t)xt[idx + 1].bfPage *
			    ADVFS_PGSZ;
		} else {
			uint32_t i;

			/* The hole ends at the next extent, if there is one.
			 * It must be reported as a whole: fiemap asks for
			 * all offsets a file can have, and a page at a time
			 * that never ends. */
			for (i = 0; i + 1 < xt_cnt; i++) {
				loff_t start = (loff_t)xt[i].bfPage *
				    ADVFS_PGSZ;

				if (start > pos && start < hole_end &&
				    xt[i].vdBlk != ADVFS_XTNT_TERM &&
				    xt[i].vdBlk != ADVFS_PERM_HOLE_START)
					hole_end = start;
			}
		}
		rcu_read_unlock();
	}

	if (!kxt) {
		if (flags & IOMAP_WRITE) {
			struct advfs_volume *vol;
			uint32_t new_vdblk;
			int err;

			/* R1 fix (review): pick + alloc with
			 * ENOSPC retry — chosen volume can drain
			 * between pick and lock (TOCTOU). */
			vol = advfs_alloc_pick_volume(sbi);
			if (IS_ERR(vol))
				return PTR_ERR(vol);
			err = advfs_extent_alloc_vol(sb, vol, NULL,
			    1, &new_vdblk);
			if (err == -ENOSPC) {
				vol = advfs_alloc_pick_volume(sbi);
				if (IS_ERR(vol))
					return PTR_ERR(vol);
				err = advfs_extent_alloc_vol(sb, vol,
				    NULL, 1, &new_vdblk);
			}
			if (err)
				return err;

			mutex_lock(&ii->xt_lock);

			/* C7 fix (review): NULL check before xt access */
			if (!rcu_dereference_protected(ii->xt,
			    lockdep_is_held(&ii->xt_lock))) {
				mutex_unlock(&ii->xt_lock);
				advfs_extent_free_vol(sb, vol, NULL,
				    new_vdblk, 1);
				return -EIO;
			}

			if (ii->xt_count < 2) {
				advfs_kern_extent_t *xt =
				    rcu_dereference_protected(ii->xt,
				    lockdep_is_held(&ii->xt_lock));

				if (unlikely(ii->xt_capacity < 2)) {
					advfs_kern_extent_t *grown;

					grown = kcalloc(2, sizeof(*grown),
					    GFP_NOFS);
					if (!grown) {
						mutex_unlock(&ii->xt_lock);
						advfs_extent_free_vol(sb, vol,
						    NULL, new_vdblk, 1);
						return -ENOMEM;
					}
					rcu_assign_pointer(ii->xt, grown);
					ii->xt_capacity = 2;
					kfree_rcu_mightsleep(xt);
					xt = grown;
				}

				xt[0].bfPage = fob;
				xt[0].vdBlk = new_vdblk;
				xt[0].vdIndex = vol->vd_index;
				xt[1].bfPage = fob + 1;
				xt[1].vdBlk = ADVFS_XTNT_TERM;
				xt[1].vdIndex = 0;
				WRITE_ONCE(ii->xt_count, 2);
			} else if (ii->xt_count >= 2) {
				advfs_kern_extent_t *xt =
				    rcu_dereference_protected(ii->xt,
				    lockdep_is_held(&ii->xt_lock));
				uint32_t last = ii->xt_count - 2;
				uint32_t delta = xt[last + 1].bfPage -
				    xt[last].bfPage;
				uint32_t end_vdblk;

				/* H5 fix (review): overflow guard */
				if (xt[last].vdBlk > U32_MAX - delta)
					goto noncontiguous;
				end_vdblk = xt[last].vdBlk + delta;

				/* Contiguous extend: same block AND same vol */
				if (new_vdblk == end_vdblk &&
				    vol->vd_index == xt[last].vdIndex &&
				    fob == xt[ii->xt_count - 1].bfPage) {
					xt[ii->xt_count - 1].bfPage++;
				} else {
noncontiguous:
					err = advfs_kern_extent_add(ii,
					    fob, new_vdblk, vol->vd_index);
					if (err) {
						mutex_unlock(&ii->xt_lock);
						advfs_extent_free_vol(sb, vol,
						    NULL, new_vdblk, 1);
						return err;
					}
				}
			}
			mutex_unlock(&ii->xt_lock);

			/* Queue inode for writeback → write_inode persists
			 * both BMTR_FS_STAT and BSR_XTNTS to mcell */
			mark_inode_dirty(inode);

			iomap->bdev = vol->bdev;
			iomap->type = IOMAP_MAPPED;
			iomap->addr = (u64)new_vdblk * ADVFS_PGSZ;
			iomap->offset = (loff_t)fob * ADVFS_PGSZ;
			iomap->length = ADVFS_PGSZ;
			iomap->flags |= IOMAP_F_NEW;
			return 0;
		}

		/* Fallback bdev for holes — use primary volume */
		{
			struct advfs_volume *vol;

			vol = advfs_extent_volume(sbi, ii->primary_vd);
			if (!vol)
				return -EUCLEAN;
			iomap->bdev = vol->bdev;
		}
		iomap->type = IOMAP_HOLE;
		iomap->addr = IOMAP_NULL_ADDR;
		iomap->offset = round_down(pos, ADVFS_PGSZ);
		iomap->length = hole_end - iomap->offset;
		return 0;
	}

	/* Guard: if extent loop didn't match, base_vdblk is still 0. */
	if (base_vdblk == 0 || extent_vd == 0) {
		ADVFS_ASSERT(0);	/* programmer bug — WARN_ON_ONCE */
		return -EIO;
	}

	/* Phase 4.2: route to the extent's volume */
	{
		struct advfs_volume *vol;

		vol = advfs_extent_volume(sbi, extent_vd);
		if (!vol) {
			advfs_corrupt(sb,
			    "ino %llu: corrupt vdIndex %u in extent\n",
			    (unsigned long long)inode->i_ino, extent_vd);
			return -EUCLEAN;
		}
		iomap->bdev = vol->bdev;
	}

	iomap->type = IOMAP_MAPPED;
	iomap->offset = extent_start;
	iomap->length = extent_end - extent_start;
	iomap->addr = (u64)base_vdblk * ADVFS_PGSZ;

	return 0;
}

static int advfs_iomap_end(struct inode *inode, loff_t pos, loff_t length,
    ssize_t written, unsigned flags, struct iomap *iomap)
{
	/* Update i_size if the write extended past EOF, and signal VFS
	 * that inode metadata needs writeback to persist the new size
	 * (and timestamps updated by file_update_time in write_iter). */
	if ((flags & IOMAP_WRITE) && written > 0) {
		loff_t new_size = pos + written;

		if (new_size > i_size_read(inode)) {
			i_size_write(inode, new_size);
			mark_inode_dirty(inode);
		}
	}
	return 0;
}

const struct iomap_ops advfs_iomap_ops = {
	.iomap_begin = advfs_iomap_begin,
	.iomap_end   = advfs_iomap_end,
};

/*
 * Non-allocating iomap ops for page_mkwrite (DP-2.L Rule R7).
 * page_mkwrite runs under folio lock — must NOT acquire sbm_lock.
 * Strip IOMAP_WRITE to prevent allocation path.
 */
static int advfs_iomap_begin_noalloc(struct inode *inode, loff_t pos,
    loff_t length, unsigned flags, struct iomap *iomap, struct iomap *srcmap)
{
	return advfs_iomap_begin(inode, pos, length,
	    flags & ~IOMAP_WRITE, iomap, srcmap);
}

const struct iomap_ops advfs_iomap_ops_noalloc = {
	.iomap_begin = advfs_iomap_begin_noalloc,
	.iomap_end   = advfs_iomap_end,
};

/* ------------------------------------------------------------------ */
/* writeback                                                          */
/* ------------------------------------------------------------------ */

/*
 * The mapping is kept in the writeback context and used for the folios that
 * follow. Extents stay where they are, but a write can fill a hole in the
 * meantime, so a hole is only good for the page it was looked up for.
 */
static int advfs_writeback_map(struct inode *inode, loff_t offset,
    unsigned int len, struct iomap *iomap)
{
	int err;

	err = advfs_iomap_begin(inode, offset, len, 0, iomap, NULL);
	if (!err && iomap->type == IOMAP_HOLE)
		iomap->length = min_t(u64, iomap->length, ADVFS_PGSZ);
	return err;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
static ssize_t advfs_writeback_range(struct iomap_writepage_ctx *wpc,
    struct folio *folio, u64 offset, unsigned int len, u64 end_pos)
{
	if (offset < wpc->iomap.offset ||
	    offset >= wpc->iomap.offset + wpc->iomap.length) {
		int err;

		err = advfs_writeback_map(wpc->inode, offset, len,
		    &wpc->iomap);
		if (err)
			return err;
	}

	return iomap_add_to_ioend(wpc, folio, offset, end_pos, len);
}

static const struct iomap_writeback_ops advfs_writeback_ops = {
	.writeback_range  = advfs_writeback_range,
	.writeback_submit = iomap_ioend_writeback_submit,
};

int advfs_writepages(struct address_space *mapping,
    struct writeback_control *wbc)
{
	struct iomap_writepage_ctx wpc = {
		.inode = mapping->host,
		.wbc   = wbc,
		.ops   = &advfs_writeback_ops,
	};

	return iomap_writepages(&wpc);
}
#else
static int advfs_map_blocks(struct iomap_writepage_ctx *wpc,
    struct inode *inode, loff_t offset, unsigned int len)
{
	if (offset >= wpc->iomap.offset &&
	    offset < wpc->iomap.offset + wpc->iomap.length)
		return 0;

	return advfs_writeback_map(inode, offset, len, &wpc->iomap);
}

static const struct iomap_writeback_ops advfs_writeback_ops = {
	.map_blocks = advfs_map_blocks,
};

int advfs_writepages(struct address_space *mapping,
    struct writeback_control *wbc)
{
	struct iomap_writepage_ctx wpc = { };

	return iomap_writepages(mapping, wbc, &wpc, &advfs_writeback_ops);
}
#endif
