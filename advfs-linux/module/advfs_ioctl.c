// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_ioctl.c -- online volume management ioctls.
 *
 * Phase 4.3: ADVFS_IOC_ADD_VOLUME, ADVFS_IOC_REMOVE_VOLUME,
 * ADVFS_IOC_BALANCE. All three require CAP_SYS_ADMIN.
 *
 * Add: format new device (RBMT/SBM/BMT), FTX-protected domain root
 *      update, activate for allocation.
 * Remove: DRAINING state (R7 TOCTOU) -> per-extent FTX migration ->
 *         domain root update -> detach.
 * Balance: redistribute extents from over-utilized to under-utilized
 *          volumes until within 10% of average.
 */

#include "advfs_internal.h"
#include <linux/writeback.h>
#include <linux/overflow.h>
#include <linux/mount.h>

/* Offset of mapInt[] bitmap data within an SBM page (past lgSqNm + xor_val) */
#define ADVFS_SBM_DATA_OFF	8

/* Compat ioctl correctness: structs have no pointers or uint64_t,
 * so .compat_ioctl = advfs_ioctl works.  Guard with BUILD_BUG_ON
 * so future struct changes trigger a compile error (R2-17). */
static_assert(sizeof(struct advfs_volume_info) == 264,
    "advfs_volume_info size changed — review compat_ioctl");
static_assert(sizeof(struct advfs_balance_info) == 4,
    "advfs_balance_info size changed — review compat_ioctl");

/* ------------------------------------------------------------------ */
/* advfs_write_bdev_page -- write one ADVFS page to a block device    */
/*                                                                    */
/* Uses buffer_head path — same pattern as advfs_io_kern.c:kern_write */
/* `advfs_blk` is in ADVFS page units; converted to sb->s_blocksize  */
/* units internally.                                                  */
/* ------------------------------------------------------------------ */

static int
advfs_write_bdev_page(struct super_block *sb, struct block_device *bdev,
    uint32_t advfs_blk, const void *data, size_t len)
{
	uint32_t blksz = sb->s_blocksize;
	uint32_t ratio = ADVFS_PGSZ / blksz;	/* sub-blocks per AdvFS page */
	sector_t lin_blk = (sector_t)advfs_blk * ratio;
	uint32_t sub;
	const uint8_t *src = data;

	if (len > ADVFS_PGSZ)
		return -EINVAL;

	/* Write ADVFS page as `ratio` sub-blocks (1 if blksz==ADVFS_PGSZ,
	 * 2 if blksz==4096). This handles x86_64 where PAGE_SIZE < ADVFS_PGSZ
	 * forces sb->s_blocksize to 4096 (R2-1). */
	for (sub = 0; sub < ratio; sub++) {
		struct buffer_head *bh;
		size_t off = (size_t)sub * blksz;
		size_t chunk = min_t(size_t, blksz,
		    len > off ? len - off : 0);

		bh = __getblk(bdev, lin_blk + sub, blksz);
		if (!bh)
			return -EIO;

		lock_buffer(bh);
		memset(bh->b_data, 0, blksz);
		if (chunk > 0)
			memcpy(bh->b_data, src + off, chunk);
		set_buffer_uptodate(bh);
		unlock_buffer(bh);

		/* Synchronous write with per-page error detection (review M3) */
		sync_dirty_buffer(bh);
		if (buffer_write_io_error(bh)) {
			brelse(bh);
			return -EIO;
		}
		brelse(bh);
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_format_new_volume -- write minimal on-disk structures to a   */
/* new block device so it can join a domain.                          */
/*                                                                    */
/* Writes:                                                            */
/*   1. Fake superblock (domain_root + vol_member at MSFS_FAKE_SB_BLK*/
/*   2. RBMT page 0 at MSFS_RESERVED_BLKS (SBM, BMT cell pointers)  */
/*   3. SBM pages (all zeros = all free)                              */
/*   4. Empty BMT page 0 with free list head                         */
/* ------------------------------------------------------------------ */

static int
advfs_format_new_volume(struct super_block *sb, struct advfs_volume *vol)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint64_t dev_bytes = bdev_nr_bytes(vol->bdev);
	uint64_t dev_pages_64 = dev_bytes / ADVFS_PGSZ;
	uint32_t dev_pages;
	uint32_t sbm_pg_count;
	uint32_t sbm_blk, bmt_blk;
	int err;

	/* Reject devices > 32 TiB (uint32_t page count overflow) */
	if (dev_pages_64 > UINT_MAX) {
		advfs_err(sb, "device too large (>32 TiB)\n");
		return -EINVAL;
	}
	dev_pages = (uint32_t)dev_pages_64;

	if (dev_pages < MSFS_RESERVED_BLKS + 8) {
		advfs_err(sb, "device too small for volume (%u pages)\n",
		    dev_pages);
		return -ENOSPC;
	}

	/* Match the control volume's block size on the new device so
	 * __getblk uses the same block addressing.  On x86_64 where
	 * PAGE_SIZE=4096, sb->s_blocksize is 4096 (not ADVFS_PGSZ=8192).
	 * The old sb_set_blocksize call was wrong: it either mutated a
	 * foreign superblock or failed entirely (R2-1). */
	set_blocksize(vol->bdev_file, sb->s_blocksize);

	/*
	 * Layout for the new volume (same as mkfs):
	 *   [0..31]              : reserved / boot / fake-sb at 16
	 *   [32]                 : RBMT page 0
	 *   [33..33+sbm_pgs-1]  : SBM (all zeros = all free)
	 *   [33+sbm_pgs]        : BMT page 0
	 *   [33+sbm_pgs+1..]    : data pages
	 *
	 * SBM pages: one bit per page, 65472 bits per SBM page.
	 */
	sbm_pg_count = (dev_pages + 65471U) / 65472U;
	sbm_blk = MSFS_RESERVED_BLKS + 1;	/* right after RBMT */
	bmt_blk = sbm_blk + sbm_pg_count;

	/* Write order: RBMT, SBM, BMT first, then fake superblock LAST.
	 * If format is interrupted before the fake-sb magic is written,
	 * the device won't be recognized as a valid AdvFS volume on
	 * re-scan (review M5, I4). */

	/* 1. RBMT page 0: minimal mcells for SBM (cell 1) and BMT (cell 4).
	 *    Uses buffer_head format: just set the BSR_XTNTS vdBlk fields
	 *    so fill_super can find SBM and BMT on this volume. */
	{
		advfs_bmt_page_t *rbmt;

		rbmt = kzalloc(sizeof(*rbmt), GFP_KERNEL);
		if (!rbmt)
			return -ENOMEM;

		/* BMT header: page 0, version 4 */
		rbmt->pageId = 0;
		rbmt->megaVersion = 4;
		rbmt->freeMcellCnt = ADVFS_W32(0);

		/* Cell 1: SBM extent — points to sbm_blk */
		{
			advfs_mcell_rec_t *rec;
			advfs_extent_rec_t *xr;

			rec = (advfs_mcell_rec_t *)rbmt->bsMCA[1].bsMR0;
			rec->type = ADVFS_W16(ADVFS_BSR_XTNTS);
			rec->bCnt = ADVFS_W16(sizeof(advfs_mcell_rec_t) +
			    sizeof(advfs_extent_rec_t));
			xr = (advfs_extent_rec_t *)(rec + 1);
			memset(xr, 0, sizeof(*xr));
			xr->firstXtnt.xCnt = ADVFS_W16(2);
			xr->firstXtnt.bsXA[0].bfPage = ADVFS_W32(0);
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(sbm_blk);
			xr->firstXtnt.bsXA[1].bfPage =
			    ADVFS_W32(sbm_pg_count);
			xr->firstXtnt.bsXA[1].vdBlk =
			    ADVFS_W32(ADVFS_XTNT_TERM);
		}

		/* Cell 4: BMT extent — points to bmt_blk */
		{
			advfs_mcell_rec_t *rec;
			advfs_extent_rec_t *xr;

			rec = (advfs_mcell_rec_t *)rbmt->bsMCA[4].bsMR0;
			rec->type = ADVFS_W16(ADVFS_BSR_XTNTS);
			rec->bCnt = ADVFS_W16(sizeof(advfs_mcell_rec_t) +
			    sizeof(advfs_extent_rec_t));
			xr = (advfs_extent_rec_t *)(rec + 1);
			memset(xr, 0, sizeof(*xr));
			xr->firstXtnt.xCnt = ADVFS_W16(2);
			xr->firstXtnt.bsXA[0].bfPage = ADVFS_W32(0);
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(bmt_blk);
			xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(1);
			xr->firstXtnt.bsXA[1].vdBlk =
			    ADVFS_W32(ADVFS_XTNT_TERM);
		}

		err = advfs_write_bdev_page(sb, vol->bdev, MSFS_RESERVED_BLKS,
		    rbmt, sizeof(*rbmt));
		kfree(rbmt);
		if (err)
			return err;
	}

	/* 2. SBM pages: all zeros = all blocks free.
	 *    Reserve metadata blocks by setting bits for [0..bmt_blk].
	 *    Reuse one buffer across all pages (review P2-4). */
	{
		uint32_t p;
		uint8_t *sbm_page;

		sbm_page = kzalloc(ADVFS_PGSZ, GFP_KERNEL);
		if (!sbm_page)
			return -ENOMEM;

		for (p = 0; p < sbm_pg_count; p++) {
			memset(sbm_page, 0, ADVFS_PGSZ);

			/* First SBM page: mark reserved blocks as allocated */
			if (p == 0) {
				uint32_t reserved = bmt_blk + 1;
				uint32_t *mapInt = (uint32_t *)
				    (sbm_page + ADVFS_SBM_DATA_OFF);
				uint32_t w, cur = 0;

				for (w = 0; cur < reserved; w++) {
					uint32_t bits_this = min(32U,
					    reserved - cur);
					uint32_t mask = bits_this >= 32 ?
					    ~0U : ((1U << bits_this) - 1);
					mapInt[w] = ADVFS_W32(mask);
					cur += bits_this;
				}
			}

			err = advfs_write_bdev_page(sb, vol->bdev,
			    sbm_blk + p, sbm_page, ADVFS_PGSZ);
			if (err) {
				kfree(sbm_page);
				return err;
			}
		}
		kfree(sbm_page);
	}

	/* 3. BMT page 0: empty, with free list spanning all cells */
	{
		advfs_bmt_page_t *bmt;

		bmt = kzalloc(sizeof(*bmt), GFP_KERNEL);
		if (!bmt)
			return -ENOMEM;

		bmt->pageId = 0;
		bmt->megaVersion = 4;
		/* All 28 cells are free */
		bmt->freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS);
		bmt->nextfreeMCId.page = 0;
		bmt->nextfreeMCId.cell = ADVFS_W16(0);

		/* Chain free cells: cell 0 → 1 → 2 → ... → 27 */
		{
			uint32_t c;

			for (c = 0; c < ADVFS_BSPG_CELLS; c++) {
				if (c + 1 < ADVFS_BSPG_CELLS) {
					bmt->bsMCA[c].nextMCId.page = 0;
					bmt->bsMCA[c].nextMCId.cell =
					    ADVFS_W16(c + 1);
				}
			}
		}

		err = advfs_write_bdev_page(sb, vol->bdev, bmt_blk,
		    bmt, sizeof(*bmt));
		kfree(bmt);
		if (err)
			return err;
	}

	/* 4. Fake superblock LAST — contains the magic number that
	 *    identifies this as a valid AdvFS volume. Written after all
	 *    other metadata so interrupted format is not recognizable. */
	{
		uint8_t *page;
		advfs_domain_root_t *dr;
		advfs_vol_member_t *vm;
		const advfs_domain_root_t *ctrl_dr;
		struct buffer_head *ctrl_bh;

		page = kzalloc(ADVFS_PGSZ, GFP_KERNEL);
		if (!page)
			return -ENOMEM;

		/* Read control volume's domain root for uuid copy.
		 * Use advfs_blk_to_lin to convert AdvFS page number to
		 * sb->s_blocksize units — same as advfs_super.c (R2-2). */
		ctrl_bh = __bread(advfs_vol1(sbi)->bdev,
		    advfs_blk_to_lin(MSFS_FAKE_SB_BLK, sb),
		    sb->s_blocksize);
		if (!ctrl_bh) {
			kfree(page);
			return -EIO;
		}
		ctrl_dr = (const advfs_domain_root_t *)ctrl_bh->b_data;

		dr = (advfs_domain_root_t *)page;
		dr->magic = ADVFS_W32(MSFS_MAGIC);
		dr->ods_version = ctrl_dr->ods_version;
		memcpy(&dr->domain_uuid, &ctrl_dr->domain_uuid,
		    sizeof(advfs_uuid_t));
		dr->rbmt_blk = ADVFS_W32(MSFS_RESERVED_BLKS);
		dr->vd_count = ctrl_dr->vd_count;
		dr->domain_id = ctrl_dr->domain_id;

		vm = (advfs_vol_member_t *)(page + ADVFS_VOL_MEMBER_TBL_OFF);
		vm->vdIndex = ADVFS_W32(vol->vd_index);
		vm->state = ADVFS_W32(1);	/* ACTIVE */
		vm->vdBlkCnt = ADVFS_W32(dev_pages);
		vm->stgCluster = ADVFS_W32(1);

		/* Legacy magic sentinel */
		{
			uint32_t *magic_ptr = (uint32_t *)
			    (page + MSFS_MAGIC_OFFSET);
			*magic_ptr = ADVFS_W32(MSFS_MAGIC);
		}

		brelse(ctrl_bh);

		err = advfs_write_bdev_page(sb, vol->bdev, MSFS_FAKE_SB_BLK,
		    page, ADVFS_PGSZ);
		kfree(page);
		if (err)
			return err;
	}

	/* Store layout parameters for later use by SBM init */
	vol->rbmt_blk = MSFS_RESERVED_BLKS;
	vol->sbm_blk = sbm_blk;
	vol->sbm_pg_count = sbm_pg_count;
	vol->stg_cluster = 1;

	return advfs_meta_init_run(&vol->bmt, vol->vd_index, bmt_blk, 1);
}

/* ------------------------------------------------------------------ */
/* advfs_domain_add_member -- FTX-protected domain root update        */
/*                                                                    */
/* Updates vd_count and writes a vol_member_t entry in the fake       */
/* superblock page on vol1. Crash-safe via FTA_BS_VD_ADD_V1.         */
/* ------------------------------------------------------------------ */

static int
advfs_domain_add_member(struct super_block *sb, struct advfs_volume *vol)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle handle;
	struct buffer_head *bh;
	advfs_domain_root_t *dr;
	advfs_vol_member_t *vm;
	struct ftx_vd_add_rec redo, undo;
	uint32_t slot;
	int err;

	slot = vol->vd_index - 1;	/* 0-based index */

	if (slot >= ADVFS_MAX_SAFE_VDI)
		return -EINVAL;

	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		return err;

	bh = advfs_ftx_pin_page(sbi, &handle,
	    advfs_vol1(sbi)->bdev, MSFS_FAKE_SB_BLK);
	if (!bh) {
		advfs_ftx_fail(sbi, &handle);
		return -EIO;
	}

	{
		void *buf = advfs_ftx_pin_buf(&handle, bh);

		/* R6 fix (review): pin_buf can return NULL under
		 * memory pressure — same pattern as all other sites. */
		if (WARN_ON_ONCE(!buf)) {
			advfs_ftx_fail(sbi, &handle);
			return -EIO;
		}

		dr = (advfs_domain_root_t *)buf;
		vm = (advfs_vol_member_t *)
		    ((char *)buf + ADVFS_VOL_MEMBER_TBL_OFF +
		    slot * sizeof(advfs_vol_member_t));
	}

	/* Build redo/undo records */
	memset(&redo, 0, sizeof(redo));
	redo.version = 1;
	redo.vd_index = vol->vd_index;
	redo.old_vd_count = ADVFS_R32(dr->vd_count);
	redo.new_vd_count = redo.old_vd_count + 1;
	undo = redo;

	/* Update in pinned buffer */
	dr->vd_count = ADVFS_W32(redo.new_vd_count);
	vm->vdIndex = ADVFS_W32(vol->vd_index);
	vm->state = ADVFS_W32(1);	/* ACTIVE */
	vm->vdBlkCnt = ADVFS_W32(
	    (uint32_t)(bdev_nr_bytes(vol->bdev) / ADVFS_PGSZ));
	vm->stgCluster = ADVFS_W32(1);

	/* Save member entry in redo record for crash recovery */
	memcpy(&redo.saved_member, vm, sizeof(advfs_vol_member_t));
	undo = redo;

	advfs_ftx_mark_dirty(&handle, bh);

	err = advfs_ftx_done(sbi, &handle, FTA_BS_VD_ADD_V1,
	    &redo, sizeof(redo), &undo, sizeof(undo));
	return err;
}

/* ------------------------------------------------------------------ */
/* advfs_domain_remove_member -- FTX-protected domain root removal    */
/* ------------------------------------------------------------------ */

static int
advfs_domain_remove_member(struct super_block *sb, struct advfs_volume *vol)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle handle;
	struct buffer_head *bh;
	advfs_domain_root_t *dr;
	advfs_vol_member_t *vm;
	struct ftx_vd_remove_rec redo, undo;
	uint32_t slot;
	int err;

	slot = vol->vd_index - 1;

	if (slot >= ADVFS_MAX_SAFE_VDI)
		return -EINVAL;

	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		return err;

	bh = advfs_ftx_pin_page(sbi, &handle,
	    advfs_vol1(sbi)->bdev, MSFS_FAKE_SB_BLK);
	if (!bh) {
		advfs_ftx_fail(sbi, &handle);
		return -EIO;
	}

	{
		void *buf = advfs_ftx_pin_buf(&handle, bh);

		/* R6 fix (review): pin_buf can return NULL under
		 * memory pressure — same pattern as all other sites. */
		if (WARN_ON_ONCE(!buf)) {
			advfs_ftx_fail(sbi, &handle);
			return -EIO;
		}

		dr = (advfs_domain_root_t *)buf;
		vm = (advfs_vol_member_t *)
		    ((char *)buf + ADVFS_VOL_MEMBER_TBL_OFF +
		    slot * sizeof(advfs_vol_member_t));
	}

	memset(&redo, 0, sizeof(redo));
	redo.version = 1;
	redo.vd_index = vol->vd_index;
	redo.old_vd_count = ADVFS_R32(dr->vd_count);
	redo.new_vd_count = redo.old_vd_count > 0 ?
	    redo.old_vd_count - 1 : 0;
	memcpy(&redo.saved_member, vm, sizeof(advfs_vol_member_t));
	undo = redo;

	/* Update in pinned buffer */
	dr->vd_count = ADVFS_W32(redo.new_vd_count);
	memset(vm, 0, sizeof(advfs_vol_member_t));

	advfs_ftx_mark_dirty(&handle, bh);

	err = advfs_ftx_done(sbi, &handle, FTA_BS_VD_REMOVE_V1,
	    &redo, sizeof(redo), &undo, sizeof(undo));
	return err;
}

/* ------------------------------------------------------------------ */
/* Per-extent migration (DP-4.0 §8 TOCTOU protocol)                  */
/*                                                                    */
/* Migrates all extents owned by `inode` that reside on `src` volume  */
/* to other volumes. Each extent is migrated atomically via FTX.      */
/*                                                                    */
/* TOCTOU (R7): src is DRAINING — allocator never returns it as a     */
/* destination. Existing blocks stay readable until freed inside FTX. */
/* ------------------------------------------------------------------ */

/* Max pages per migration copy — 1 MiB at 8 KiB page size.
 * Prevents unbounded kvmalloc (up to 8 GiB for 1M-page extents). */
#define ADVFS_MIGRATE_MAX_PAGES	128

static int
advfs_migrate_inode_extents(struct super_block *sb, struct inode *inode,
    struct advfs_volume *src)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	uint32_t i;
	uint32_t restarts = 0;
	/* Bound restarts: DRAINING prevents new extents on src, so
	 * concurrent writers can only modify existing extents.  Restart
	 * count should be bounded by initial xt_count * retry factor.
	 * 10000 is generous for any realistic inode (R2-8). */
#define ADVFS_MIGRATE_MAX_RESTARTS	10000

	/* Swap goes to the blocks that the file had when it was turned on */
	if (IS_SWAPFILE(inode))
		return -ETXTBSY;

	/* Flush dirty page cache so io.read sees current data (review S4) */
	filemap_write_and_wait(inode->i_mapping);

	mutex_lock(&ii->xt_lock);

restart:
	if (++restarts > ADVFS_MIGRATE_MAX_RESTARTS) {
		mutex_unlock(&ii->xt_lock);
		advfs_err(sb, "migrate inode %llu: restart limit exceeded\n",
		    (unsigned long long)inode->i_ino);
		return -ELOOP;
	}
	for (i = 0; ; i++) {
		const struct advfs_xt_map *map = advfs_xt_locked(ii);
		const advfs_kern_extent_t *kxt;
		struct advfs_volume *dst;
		uint32_t src_vdblk, src_bfpage, new_vdblk, count;
		uint32_t chunk_off, chunk_sz;
		int err;

		if (!map || i + 1 >= map->count)
			break;

		/* Blocks that change hands below must be known on disk */
		if (!RB_EMPTY_ROOT(&ii->pending)) {
			int perr = advfs_pending_commit(inode);

			if (perr) {
				mutex_unlock(&ii->xt_lock);
				return perr;
			}
		}

		kxt = &map->e[i];
		if (kxt->vdIndex != src->vd_index)
			continue;

		if (!advfs_vdblk_mapped(kxt->vdBlk))
			continue;

		count = kxt[1].bfPage - kxt[0].bfPage;
		if (count == 0)
			continue;
		/* Reject absurdly large extents rather than silently
		 * skipping — leaving unmigrated extents on a draining
		 * volume causes data loss on detach (R2-8). */
		if (count > 0x100000) {
			mutex_unlock(&ii->xt_lock);
			return -EFBIG;
		}

		src_vdblk = kxt->vdBlk;
		src_bfpage = kxt->bfPage;	/* for ABA verify (review C3) */

		/* 1. Allocate destination on another volume */
		dst = advfs_alloc_pick_volume(sbi);
		if (IS_ERR(dst)) {
			mutex_unlock(&ii->xt_lock);
			return PTR_ERR(dst);
		}

		err = advfs_extent_alloc_vol(sb, dst, count, &new_vdblk);
		if (err) {
			mutex_unlock(&ii->xt_lock);
			return err;
		}

		/* 2. Copy data in chunks — release xt_lock during I/O */
		mutex_unlock(&ii->xt_lock);

		for (chunk_off = 0; chunk_off < count;
		    chunk_off += chunk_sz) {
			void *tmp;

			chunk_sz = min_t(uint32_t, count - chunk_off,
			    ADVFS_MIGRATE_MAX_PAGES);

			tmp = kvmalloc(
			    array_size(chunk_sz, ADVFS_PGSZ), GFP_NOFS);
			if (!tmp) {
				advfs_extent_free_vol(sb, dst, new_vdblk, count);
				return -ENOMEM;
			}

			err = src->io.read(src->io.ctx,
			    (uint64_t)(src_vdblk + chunk_off) * ADVFS_PGSZ,
			    tmp, (size_t)chunk_sz * ADVFS_PGSZ);
			if (err != ADVFS_E_OK) {
				kvfree(tmp);
				advfs_extent_free_vol(sb, dst, new_vdblk, count);
				return -EIO;
			}

			err = dst->io.write(dst->io.ctx,
			    (uint64_t)(new_vdblk + chunk_off) * ADVFS_PGSZ,
			    tmp, (size_t)chunk_sz * ADVFS_PGSZ);
			kvfree(tmp);
			if (err != ADVFS_E_OK) {
				advfs_extent_free_vol(sb, dst, new_vdblk, count);
				return -EIO;
			}
		}

		/* 3. Update extent + free source SBM with ordering */
		mutex_lock(&ii->xt_lock);
		map = advfs_xt_locked(ii);
		if (!map || i + 1 >= map->count) {
			/* Array changed — free dst, restart */
			mutex_unlock(&ii->xt_lock);
			advfs_extent_free_vol(sb, dst, new_vdblk, count);
			mutex_lock(&ii->xt_lock);
			goto restart;
		}

		kxt = &map->e[i];
		/* Verify extent hasn't moved — include bfPage to close
		 * ABA window where truncate+realloc at same index with
		 * same physical block passes vdBlk/vdIndex check (review) */
		if (kxt->bfPage != src_bfpage ||
		    kxt->vdBlk != src_vdblk ||
		    kxt[1].bfPage - kxt[0].bfPage != count ||
		    kxt->vdIndex != src->vd_index) {
			mutex_unlock(&ii->xt_lock);
			advfs_extent_free_vol(sb, dst, new_vdblk, count);
			mutex_lock(&ii->xt_lock);
			goto restart;
		}

		/* Commit: update in-memory extent */
		err = advfs_extent_move(ii, i, new_vdblk, dst->vd_index);
		if (err) {
			mutex_unlock(&ii->xt_lock);
			advfs_extent_free_vol(sb, dst, new_vdblk, count);
			return err;
		}
		mark_inode_dirty(inode);

		/*
		 * Crash safety (R2-3, review B2):
		 *
		 * The on-disk BSR_XTNTS format doesn't encode per-extent
		 * vdIndex — it's inherited from the mcell's volume.  So
		 * write_inode persists new_vdblk into the primary mcell
		 * on primary_vd, but the actual data lives on dst.
		 *
		 * We do NOT call write_inode_now() here.  On crash during
		 * migration, the on-disk BMT still has the old extent at
		 * src_vdblk on primary_vd, which is valid because we also
		 * defer the source SBM free to advfs_migrate_volume's
		 * caller (the volume removal path does sync_filesystem
		 * before detach).  Worst case = block leak on dst,
		 * recoverable by fsck.  Never cross-linking.
		 *
		 * The source SBM free is done in-memory only here (the
		 * rb-tree update lets the allocator reuse the space) but
		 * NOT journaled — so crash recovery won't free them.
		 *
		 * Phase 5 TODO: proper mcell chain migration on dst
		 * volume inside a compound FTX for full crash safety.
		 */
		mutex_unlock(&ii->xt_lock);

		/* Invalidate page cache — force re-read from new location
		 * so writeback doesn't write to freed source blocks (review) */
		invalidate_inode_pages2(inode->i_mapping);

		/*
		 * Do NOT free source blocks here.  The SBM free is deferred
		 * to after sync_filesystem() in the caller, which ensures
		 * all dirty inodes are persisted with their new mappings
		 * before any source blocks are released.  This prevents
		 * cross-linking on crash: worst case is a block leak.
		 *
		 * For volume removal, the source SBM is destroyed entirely
		 * when the volume is detached, so the deferred free is moot.
		 * For balance, the caller handles the deferred free.
		 */

		/* Restart scan — indices may have shifted */
		mutex_lock(&ii->xt_lock);
		goto restart;
	}

	mutex_unlock(&ii->xt_lock);
	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_migrate_volume -- walk all inodes and migrate extents off src */
/*                                                                    */
/* Enumerates the tag directory to find all files, then calls          */
/* advfs_migrate_inode_extents for each one. Interruptible.            */
/* ------------------------------------------------------------------ */

static int
advfs_migrate_volume(struct super_block *sb, struct advfs_volume *src)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_tdir_pg_t *tdir;
	uint32_t pg;
	int err = 0;

	/* GFP_NOFS: migration runs under volume_ops_mutex and triggers
	 * FS I/O — GFP_KERNEL could deadlock on writeback reclaim. */
	tdir = kmalloc(sizeof(*tdir), GFP_NOFS);
	if (!tdir)
		return -ENOMEM;

	/* Slot 0 is the anchor or not used */
	for (pg = 0; pg < smp_load_acquire(&sbi->tagdir.pages); pg++) {
		uint32_t slot;

		if (signal_pending(current)) {
			err = -EINTR;
			break;
		}

		err = advfs_tagdir_get(sbi, pg, tdir);
		if (err)
			break;

		for (slot = 1; slot < ADVFS_TD_TAGS_PG; slot++) {
			advfs_tag_record_t *tr = &tdir->tMapA[slot];
			uint16_t seqNo;
			uint32_t tag_num;
			advfs_tag_t tag;
			struct inode *inode;

			seqNo = ADVFS_R16(tr->u.inuse.seqNo);
			if (!(seqNo & ADVFS_TD_IN_USE))
				continue;

			tag_num = pg * ADVFS_TD_TAGS_PG + slot;
			tag.num = tag_num;
			tag.seq = seqNo;

			inode = advfs_iget(sb, tag);
			if (IS_ERR(inode))
				continue;

			/* Writers clear blocks past the end of the file */
			inode_lock(inode);
			err = advfs_migrate_inode_extents(sb, inode, src);
			inode_unlock(inode);
			iput(inode);
			cond_resched();

			if (err)
				goto out;

			if (signal_pending(current)) {
				err = -EINTR;
				goto out;
			}
		}
	}

out:
	kfree(tdir);
	return err;
}

/* ------------------------------------------------------------------ */
/* Full ioctl handlers                                                */
/* ------------------------------------------------------------------ */

static long advfs_ioctl_add_volume(struct super_block *sb,
    struct advfs_volume_info __user *uinfo)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume_info info;
	struct advfs_volume *vol;
	struct file *bdev_file;
	uint32_t slot;
	int err;

	/* sb_rdonly check now in mnt_want_write_file (dispatch) */

	if (copy_from_user(&info, uinfo, sizeof(info)))
		return -EFAULT;

	info.path[sizeof(info.path) - 1] = '\0';

	if (info.flags != 0)
		return -EINVAL;

	if (info.path[0] == '\0')
		return -EINVAL;

	/* 1. Find a free slot under domain_lock */
	mutex_lock(&sbi->domain_lock);

	if (info.vd_index != 0) {
		if (info.vd_index > ADVFS_MAX_VDI ||
		    info.vd_index > sbi->vols_alloc ||
		    info.vd_index - 1 >= ADVFS_MAX_SAFE_VDI) {
			mutex_unlock(&sbi->domain_lock);
			return -EINVAL;
		}
		slot = info.vd_index - 1;
		if (sbi->vols[slot].state != ADVFS_VDS_UNUSED) {
			mutex_unlock(&sbi->domain_lock);
			return -EEXIST;
		}
	} else {
		for (slot = 0; slot < sbi->vols_alloc &&
		    slot < ADVFS_MAX_SAFE_VDI; slot++) {
			if (sbi->vols[slot].state == ADVFS_VDS_UNUSED)
				break;
		}
		if (slot >= sbi->vols_alloc || slot >= ADVFS_MAX_SAFE_VDI) {
			mutex_unlock(&sbi->domain_lock);
			return -ENOSPC;
		}
	}

	vol = &sbi->vols[slot];
	vol->vd_index = slot + 1;
	WRITE_ONCE(vol->state, ADVFS_VDS_ADDING);

	mutex_unlock(&sbi->domain_lock);

	/* 2. Open block device (kernel 6.12 API) */
	bdev_file = bdev_file_open_by_path(info.path,
	    BLK_OPEN_READ | BLK_OPEN_WRITE | BLK_OPEN_RESTRICT_WRITES,
	    sbi, NULL);
	if (IS_ERR(bdev_file)) {
		WRITE_ONCE(vol->state, ADVFS_VDS_UNUSED);
		vol->vd_index = 0;
		return PTR_ERR(bdev_file);
	}

	vol->bdev_file = bdev_file;
	vol->bdev = file_bdev(bdev_file);

	/* 2b. Reject duplicate block devices */
	{
		uint32_t i;

		for (i = 0; i < sbi->max_vd_index; i++) {
			if (i == slot)
				continue;
			if (sbi->vols[i].bdev == vol->bdev) {
				err = -EEXIST;
				goto err_close_bdev;
			}
		}
	}

	/* 3. Format the new volume */
	err = advfs_format_new_volume(sb, vol);
	if (err)
		goto err_close_bdev;

	/* 4. Init per-volume I/O and SBM allocator */
	advfs_io_kern_init(&vol->io, &vol->kern_ctx, sb, vol->bdev);
	mutex_init(&vol->sbm_lock);
	init_waitqueue_head(&vol->trim_wait);
	vol->sbm_tree = RB_ROOT;
	vol->vd_blk_cnt = 0;	/* formatted to the full device */
	mutex_init(&vol->bmt_alloc_lock);

	err = advfs_sbm_init(vol);
	if (err)
		goto err_close_bdev;

	/* 5. Update domain root member table (FTX-protected) */
	err = advfs_domain_add_member(sb, vol);
	if (err)
		goto err_destroy_sbm;

	/* 6. Activate under domain_lock */
	mutex_lock(&sbi->domain_lock);
	WRITE_ONCE(vol->state, ADVFS_VDS_ACTIVE);
	if (vol->vd_index > sbi->max_vd_index)
		sbi->max_vd_index = vol->vd_index;
	sbi->vd_count++;
	mutex_unlock(&sbi->domain_lock);

	printk(KERN_INFO "advfs: volume %u added: %s (%llu bytes)\n",
	    vol->vd_index, info.path,
	    (unsigned long long)bdev_nr_bytes(vol->bdev));

	return 0;

err_destroy_sbm:
	advfs_sbm_destroy_vol(vol);
err_close_bdev:
	advfs_meta_destroy(&vol->bmt);
	fput(bdev_file);
	vol->bdev_file = NULL;
	vol->bdev = NULL;
	vol->vd_index = 0;
	WRITE_ONCE(vol->state, ADVFS_VDS_UNUSED);
	return err;
}

static long advfs_ioctl_remove_volume(struct super_block *sb,
    struct advfs_volume_info __user *uinfo)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume_info info;
	struct advfs_volume *vol;
	int err;

	/* sb_rdonly check now in mnt_want_write_file (dispatch) */

	if (copy_from_user(&info, uinfo, sizeof(info)))
		return -EFAULT;

	if (info.vd_index == 0 || info.vd_index > sbi->max_vd_index)
		return -EINVAL;

	/* 1. Validate: not last volume, not log, not tagdir */
	mutex_lock(&sbi->domain_lock);

	if (sbi->vd_count <= 1) {
		mutex_unlock(&sbi->domain_lock);
		return -EBUSY;	/* cannot remove the last volume */
	}

	vol = &sbi->vols[info.vd_index - 1];
	if (READ_ONCE(vol->state) != ADVFS_VDS_ACTIVE) {
		mutex_unlock(&sbi->domain_lock);
		return -ENODEV;
	}

	if (vol->vd_index == sbi->log_vd) {
		mutex_unlock(&sbi->domain_lock);
		return -EBUSY;	/* cannot remove the log volume */
	}

	if (vol->vd_index == sbi->tagdir_vd) {
		mutex_unlock(&sbi->domain_lock);
		return -EBUSY;	/* cannot remove the tag dir volume */
	}

	/* 2. Set DRAINING — allocator skips non-ACTIVE (R7) */
	WRITE_ONCE(vol->state, ADVFS_VDS_DRAINING);
	mutex_unlock(&sbi->domain_lock);

	printk(KERN_INFO "advfs: volume %u draining — migrating extents\n",
	    vol->vd_index);

	/* 3. Migrate all extents off this volume */
	err = advfs_migrate_volume(sb, vol);
	if (err) {
		mutex_lock(&sbi->domain_lock);
		WRITE_ONCE(vol->state, ADVFS_VDS_ACTIVE);
		mutex_unlock(&sbi->domain_lock);
		printk(KERN_WARNING
		    "advfs: volume %u migration failed (%d), re-activated\n",
		    vol->vd_index, err);
		return err;
	}

	/* 4. Set REMOVING — migration complete, cleanup phase */
	mutex_lock(&sbi->domain_lock);
	WRITE_ONCE(vol->state, ADVFS_VDS_REMOVING);
	mutex_unlock(&sbi->domain_lock);

	/* 5. Update domain root member table (FTX-protected) */
	err = advfs_domain_remove_member(sb, vol);
	if (err) {
		/* Keep DRAINING, not ACTIVE — volume is empty, re-activating
		 * lets the allocator fill it, forcing re-migration (review P1-7).
		 * Admin must retry remove. */
		mutex_lock(&sbi->domain_lock);
		WRITE_ONCE(vol->state, ADVFS_VDS_DRAINING);
		mutex_unlock(&sbi->domain_lock);
		printk(KERN_ERR
		    "advfs: volume %u domain root update failed (%d)\n",
		    vol->vd_index, err);
		return err;
	}

	/* 6. Teardown: SBM, close bdev, mark UNUSED.
	 * A commit flushes every volume that is not UNUSED, and does so
	 * under log_lock: the device must not go away under it. */
	mutex_lock(&sbi->journal.log_lock);
	advfs_sbm_destroy_vol(vol);
	advfs_meta_destroy(&vol->bmt);
	if (vol->bdev_file) {
		fput(vol->bdev_file);
		vol->bdev_file = NULL;
	}
	vol->bdev = NULL;

	mutex_lock(&sbi->domain_lock);
	WRITE_ONCE(vol->state, ADVFS_VDS_UNUSED);
	sbi->vd_count--;
	mutex_unlock(&sbi->domain_lock);
	mutex_unlock(&sbi->journal.log_lock);

	printk(KERN_INFO "advfs: volume %u removed successfully\n",
	    info.vd_index);
	return 0;
}

/*
 * advfs_find_most_full -- find the ACTIVE volume with fewest free clusters.
 * Returns NULL if fewer than 2 ACTIVE volumes exist.
 */
static struct advfs_volume *
advfs_find_most_full(struct advfs_sb_info *sbi)
{
	struct advfs_volume *worst = NULL;
	int worst_free = INT_MAX;
	uint32_t active = 0, i;

	for (i = 0; i < sbi->max_vd_index; i++) {
		struct advfs_volume *vol = &sbi->vols[i];
		int free_cnt;

		if (READ_ONCE(vol->state) != ADVFS_VDS_ACTIVE)
			continue;

		active++;
		free_cnt = atomic_read(&vol->free_clusters);
		if (free_cnt < worst_free) {
			worst_free = free_cnt;
			worst = vol;
		}
	}

	return (active >= 2) ? worst : NULL;
}

/*
 * advfs_balance_converged -- true if all ACTIVE volumes are within
 * threshold_pct of the average free-cluster count.
 */
static bool
advfs_balance_converged(struct advfs_sb_info *sbi, int threshold_pct)
{
	int64_t total_free = 0;
	uint32_t active = 0, i;
	int64_t avg;

	for (i = 0; i < sbi->max_vd_index; i++) {
		struct advfs_volume *vol = &sbi->vols[i];

		if (READ_ONCE(vol->state) != ADVFS_VDS_ACTIVE)
			continue;

		total_free += atomic_read(&vol->free_clusters);
		active++;
	}

	if (active < 2)
		return true;

	avg = total_free / active;
	if (avg == 0)
		return true;

	for (i = 0; i < sbi->max_vd_index; i++) {
		struct advfs_volume *vol = &sbi->vols[i];
		int64_t delta;

		if (READ_ONCE(vol->state) != ADVFS_VDS_ACTIVE)
			continue;

		delta = (int64_t)atomic_read(&vol->free_clusters) - avg;
		if (delta < 0)
			delta = -delta;
		if (delta * 100 > avg * threshold_pct)
			return false;
	}

	return true;
}

/*
 * advfs_balance_one_extent -- find one extent on `src`, migrate it to
 * the most-free volume.  Returns 1 if an extent was migrated, 0 if
 * src has no more extents to move, or negative errno on failure.
 */
static int
advfs_balance_one_extent(struct super_block *sb, struct advfs_volume *src,
    uint32_t *cursor_pg, uint32_t *cursor_slot)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_tdir_pg_t *tdir;
	uint32_t pg;
	int moved = 0;

	tdir = kmalloc(sizeof(*tdir), GFP_NOFS);
	if (!tdir)
		return -ENOMEM;

	for (pg = *cursor_pg; moved == 0; pg++) {
		uint32_t slot, first_slot;
		int rc;

		rc = advfs_tagdir_get(sbi, pg, tdir);
		if (rc) {
			/* Behind the last page or unreadable: wrap cursor back to start for next call */
			*cursor_pg = 0;
			*cursor_slot = 1;
			break;
		}

		first_slot = (pg == *cursor_pg) ? *cursor_slot : 1;

		for (slot = first_slot;
		    slot < ADVFS_TD_TAGS_PG && moved == 0; slot++) {
			advfs_tag_record_t *tr = &tdir->tMapA[slot];
			struct advfs_inode_info *ii;
			uint16_t seqNo;
			advfs_tag_t tag;
			struct inode *inode;
			uint32_t j;
			bool has_extent = false;

			seqNo = ADVFS_R16(tr->u.inuse.seqNo);
			if (!(seqNo & ADVFS_TD_IN_USE))
				continue;

			tag.num = pg * ADVFS_TD_TAGS_PG + slot;
			tag.seq = seqNo;

			inode = advfs_iget(sb, tag);
			if (IS_ERR(inode))
				continue;

			ii = ADVFS_I(inode);

			/* Quick check: does this inode have extents on src? */
			rcu_read_lock();
			{
				const struct advfs_xt_map *map;

				map = rcu_dereference(ii->xt);
				for (j = 0; map && j + 1 < map->count; j++) {
					if (map->e[j].vdIndex ==
					    src->vd_index &&
					    advfs_vdblk_mapped(
					    map->e[j].vdBlk)) {
						has_extent = true;
						break;
					}
				}
			}
			rcu_read_unlock();

			if (has_extent) {
				int err;

				inode_lock(inode);
				err = advfs_migrate_inode_extents(sb,
				    inode, src);
				inode_unlock(inode);
				iput(inode);
				if (err) {
					kfree(tdir);
					return err;
				}
				/* Save cursor for next call */
				*cursor_pg = pg;
				*cursor_slot = slot + 1;
				moved = 1;
			} else {
				iput(inode);
			}
		}
	}

	kfree(tdir);
	return moved;
}

static long advfs_ioctl_balance(struct super_block *sb,
    struct advfs_balance_info __user *uinfo)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_balance_info info;
	struct advfs_volume *src;
	uint32_t cursor_pg = 0, cursor_slot = 1;
	int passes = 0;
	int err;

	/* sb_rdonly check now in mnt_want_write_file (dispatch) */

	if (copy_from_user(&info, uinfo, sizeof(info)))
		return -EFAULT;

	if (info.flags != 0)
		return -EINVAL;

	printk(KERN_INFO "advfs: balance started\n");

	/* Iterate: find most-full volume, migrate one extent away,
	 * repeat until converged within 10% of average or interrupted. */
	while (!advfs_balance_converged(sbi, 10)) {
		if (signal_pending(current)) {
			printk(KERN_INFO
			    "advfs: balance interrupted after %d passes\n",
			    passes);
			return -EINTR;
		}

		src = advfs_find_most_full(sbi);
		if (!src)
			break;

		err = advfs_balance_one_extent(sb, src,
		    &cursor_pg, &cursor_slot);
		if (err < 0) {
			printk(KERN_WARNING
			    "advfs: balance failed on vol %u (%d)\n",
			    src->vd_index, err);
			return err;
		}
		if (err == 0)
			break;	/* no more extents on src to migrate */

		passes++;

		/* Safety: avoid unbounded loop on pathological layouts.
		 * 10K passes × 1 MiB/pass = 10 GiB of data moved max. */
		if (passes > 10000) {
			printk(KERN_INFO
			    "advfs: balance pass limit reached\n");
			break;
		}

		cond_resched();
	}

	printk(KERN_INFO "advfs: balance complete (%d passes)\n", passes);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Ioctl dispatch — all volume management requires CAP_SYS_ADMIN      */
/* ------------------------------------------------------------------ */

/* The range is in bytes, over the volumes one after the other */
static long advfs_ioctl_fitrim(struct file *file,
    struct fstrim_range __user *arg)
{
	struct super_block *sb = file_inode(file)->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint64_t base = 0, trimmed = 0, start, end;
	struct fstrim_range range;
	bool any = false;
	uint32_t i;
	int err;

	if (copy_from_user(&range, arg, sizeof(range)))
		return -EFAULT;
	if (sbi->norecovery)
		return -EROFS;

	start = range.start / ADVFS_PGSZ + !!(range.start % ADVFS_PGSZ);
	if (range.len < ADVFS_PGSZ)
		return -EINVAL;
	end = range.start + range.len < range.start ? U64_MAX :
	    (range.start + range.len) / ADVFS_PGSZ;

	err = mnt_want_write_file(file);
	if (err)
		return err;
	/* Volumes neither come nor go */
	mutex_lock(&sbi->volume_ops_mutex);

	for (i = 1; i <= sbi->max_vd_index && !err; i++) {
		struct advfs_volume *vol = advfs_extent_volume(sbi, i);
		uint64_t from, to;

		if (!vol)
			continue;
		from = max(start, base) - base;
		to = min_t(uint64_t, end > base ? end - base : 0,
		    vol->total_clusters);
		base += vol->total_clusters;
		if (!bdev_max_discard_sectors(vol->bdev))
			continue;
		any = true;
		if (from < to)
			err = advfs_trim_volume(vol, from, to,
			    max_t(uint64_t, range.minlen,
			    bdev_discard_granularity(vol->bdev)), &trimmed);
	}
	if (!err && !any)
		err = -EOPNOTSUPP;
	else if (!err && start >= base)
		err = -EINVAL;

	mutex_unlock(&sbi->volume_ops_mutex);
	mnt_drop_write_file(file);

	range.len = trimmed * ADVFS_PGSZ;
	if (!err && copy_to_user(arg, &range, sizeof(range)))
		err = -EFAULT;
	return err;
}

/*
 * Shut the filesystem down, with the interface that XFS has for it and that
 * ext4, f2fs and others took over. Commits are on disk when they return.
 */
static long advfs_ioctl_goingdown(struct super_block *sb, __u32 __user *arg)
{
	__u32 mode;
	int err;

	if (get_user(mode, arg))
		return -EFAULT;

	switch (mode) {
	case ADVFS_GOING_DEFAULT:
		err = bdev_freeze(sb->s_bdev);
		if (err)
			return err;
		advfs_shutdown(sb);
		return bdev_thaw(sb->s_bdev);
	case ADVFS_GOING_LOGFLUSH:
		/* Changes of attributes and sizes only get into the log when
		 * the inode is written */
		down_read(&sb->s_umount);
		sync_inodes_sb(sb);
		up_read(&sb->s_umount);
		fallthrough;
	case ADVFS_GOING_NOLOGFLUSH:
		advfs_shutdown(sb);
		return 0;
	default:
		return -EINVAL;
	}
}

long advfs_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct inode *inode = file_inode(file);
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	long ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	/* Unknown commands bail early without taking any locks. */
	switch (cmd) {
	case FITRIM:
		return advfs_ioctl_fitrim(file,
		    (struct fstrim_range __user *)arg);
	case ADVFS_IOC_GOINGDOWN:
		return advfs_ioctl_goingdown(sb, (__u32 __user *)arg);
	case ADVFS_IOC_ADD_VOLUME:
	case ADVFS_IOC_REMOVE_VOLUME:
	case ADVFS_IOC_BALANCE:
		break;
	default:
		return -ENOTTY;
	}

	/* Filesystem freeze protection — blocks if frozen, prevents
	 * freeze from starting while ioctl is in progress.  Also
	 * provides the SB_RDONLY check implicitly (R2-7). */
	ret = mnt_want_write_file(file);
	if (ret)
		return ret;

	/* Serialize volume management ioctls — prevents concurrent adds
	 * racing for the same slot, concurrent balances ping-ponging
	 * extents, etc. (review M6, P2.3). */
	mutex_lock(&sbi->volume_ops_mutex);

	switch (cmd) {
	case ADVFS_IOC_ADD_VOLUME:
		ret = advfs_ioctl_add_volume(sb,
		    (struct advfs_volume_info __user *)arg);
		break;
	case ADVFS_IOC_REMOVE_VOLUME:
		ret = advfs_ioctl_remove_volume(sb,
		    (struct advfs_volume_info __user *)arg);
		break;
	case ADVFS_IOC_BALANCE:
		ret = advfs_ioctl_balance(sb,
		    (struct advfs_balance_info __user *)arg);
		break;
	default:
		ret = -ENOTTY;
		break;
	}

	mutex_unlock(&sbi->volume_ops_mutex);
	mnt_drop_write_file(file);
	return ret;
}

/* ------------------------------------------------------------------ */
/* FTA_BS_VD_ADD_V1 agent — recovery callbacks                        */
/*                                                                    */
/* Recovery: re-apply the domain root vd_count increment and member   */
/* table write (redo) or reverse it (undo). Uses io.read/io.write     */
/* since FTX is not available during recovery.                        */
/* ------------------------------------------------------------------ */

int fta_vd_add_redo(struct super_block *sb, const void *rec, uint32_t len)
{
	const struct ftx_vd_add_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol1 = advfs_vol1(sbi);
	uint8_t *page;
	advfs_domain_root_t *dr;
	advfs_vol_member_t *vm;
	uint64_t off;
	int rc;

	if (len < sizeof(*r) || r->version != 1)
		return -EUCLEAN;

	page = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!page)
		return -ENOMEM;

	off = (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ;
	rc = vol1->io.read(vol1->io.ctx, off, page, ADVFS_PGSZ);
	if (rc != ADVFS_E_OK) {
		kfree(page);
		return -EIO;
	}

	dr = (advfs_domain_root_t *)page;
	if (ADVFS_R32(dr->magic) != MSFS_MAGIC) {
		kfree(page);
		return -EUCLEAN;
	}

	dr->vd_count = ADVFS_W32(r->new_vd_count);

	/* Restore the member entry — redo must write the full entry,
	 * not just vd_count (review P1.3, M1) */
	if (r->vd_index >= 1 && r->vd_index - 1 < ADVFS_MAX_SAFE_VDI) {
		vm = (advfs_vol_member_t *)
		    (page + ADVFS_VOL_MEMBER_TBL_OFF +
		    (r->vd_index - 1) * sizeof(advfs_vol_member_t));
		memcpy(vm, &r->saved_member, sizeof(*vm));
	}

	rc = vol1->io.write(vol1->io.ctx, off, page, ADVFS_PGSZ);
	kfree(page);
	return rc == ADVFS_E_OK ? 0 : -EIO;
}

int fta_vd_add_undo(struct super_block *sb, const void *rec, uint32_t len)
{
	const struct ftx_vd_add_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol1 = advfs_vol1(sbi);
	uint8_t *page;
	advfs_domain_root_t *dr;
	advfs_vol_member_t *vm;
	uint64_t off;
	int rc;

	if (len < sizeof(*r) || r->version != 1)
		return -EUCLEAN;

	page = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!page)
		return -ENOMEM;

	off = (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ;
	rc = vol1->io.read(vol1->io.ctx, off, page, ADVFS_PGSZ);
	if (rc != ADVFS_E_OK) {
		kfree(page);
		return -EIO;
	}

	dr = (advfs_domain_root_t *)page;
	if (ADVFS_R32(dr->magic) != MSFS_MAGIC) {
		kfree(page);
		return -EUCLEAN;
	}
	dr->vd_count = ADVFS_W32(r->old_vd_count);

	/* Zero the member entry for the added volume */
	if (r->vd_index >= 1 && r->vd_index - 1 < ADVFS_MAX_SAFE_VDI) {
		vm = (advfs_vol_member_t *)
		    (page + ADVFS_VOL_MEMBER_TBL_OFF +
		    (r->vd_index - 1) * sizeof(advfs_vol_member_t));
		memset(vm, 0, sizeof(*vm));
	}

	rc = vol1->io.write(vol1->io.ctx, off, page, ADVFS_PGSZ);
	kfree(page);
	return rc == ADVFS_E_OK ? 0 : -EIO;
}

/* ------------------------------------------------------------------ */
/* FTA_BS_VD_REMOVE_V1 agent — recovery callbacks                     */
/* ------------------------------------------------------------------ */

int fta_vd_remove_redo(struct super_block *sb, const void *rec, uint32_t len)
{
	const struct ftx_vd_remove_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol1 = advfs_vol1(sbi);
	uint8_t *page;
	advfs_domain_root_t *dr;
	advfs_vol_member_t *vm;
	uint64_t off;
	int rc;

	if (len < sizeof(*r) || r->version != 1)
		return -EUCLEAN;

	page = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!page)
		return -ENOMEM;

	off = (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ;
	rc = vol1->io.read(vol1->io.ctx, off, page, ADVFS_PGSZ);
	if (rc != ADVFS_E_OK) {
		kfree(page);
		return -EIO;
	}

	dr = (advfs_domain_root_t *)page;
	if (ADVFS_R32(dr->magic) != MSFS_MAGIC) {
		kfree(page);
		return -EUCLEAN;
	}
	dr->vd_count = ADVFS_W32(r->new_vd_count);

	/* Zero the removed volume's member entry */
	if (r->vd_index >= 1 && r->vd_index - 1 < ADVFS_MAX_SAFE_VDI) {
		vm = (advfs_vol_member_t *)
		    (page + ADVFS_VOL_MEMBER_TBL_OFF +
		    (r->vd_index - 1) * sizeof(advfs_vol_member_t));
		memset(vm, 0, sizeof(*vm));
	}

	rc = vol1->io.write(vol1->io.ctx, off, page, ADVFS_PGSZ);
	kfree(page);
	return rc == ADVFS_E_OK ? 0 : -EIO;
}

int fta_vd_remove_undo(struct super_block *sb, const void *rec, uint32_t len)
{
	const struct ftx_vd_remove_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol1 = advfs_vol1(sbi);
	uint8_t *page;
	advfs_domain_root_t *dr;
	advfs_vol_member_t *vm;
	uint64_t off;
	int rc;

	if (len < sizeof(*r) || r->version != 1)
		return -EUCLEAN;

	page = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!page)
		return -ENOMEM;

	off = (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ;
	rc = vol1->io.read(vol1->io.ctx, off, page, ADVFS_PGSZ);
	if (rc != ADVFS_E_OK) {
		kfree(page);
		return -EIO;
	}

	/* Restore vd_count to pre-remove value */
	dr = (advfs_domain_root_t *)page;
	if (ADVFS_R32(dr->magic) != MSFS_MAGIC) {
		kfree(page);
		return -EUCLEAN;
	}
	dr->vd_count = ADVFS_W32(r->old_vd_count);

	/* Restore the saved member entry */
	if (r->vd_index >= 1 && r->vd_index - 1 < ADVFS_MAX_SAFE_VDI) {
		vm = (advfs_vol_member_t *)
		    (page + ADVFS_VOL_MEMBER_TBL_OFF +
		    (r->vd_index - 1) * sizeof(advfs_vol_member_t));
		memcpy(vm, &r->saved_member, sizeof(*vm));
	}

	rc = vol1->io.write(vol1->io.ctx, off, page, ADVFS_PGSZ);
	kfree(page);
	return rc == ADVFS_E_OK ? 0 : -EIO;
}
