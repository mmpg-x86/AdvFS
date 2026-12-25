// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_ioctl.c -- online volume management ioctls.
 *
 * Phase 4.3: ADVFS_IOC_ADD_VOLUME, ADVFS_IOC_REMOVE_VOLUME,
 * ADVFS_IOC_BALANCE. All three require CAP_SYS_ADMIN.
 *
 * Add: format new device (RBMT/SBM/BMT), FTX-protected domain root
 *      update, activate for allocation.
 * Remove: move all blocks and extent mcells to the other volumes, take the
 *         volume out of the domain root, close it.
 * Balance: move blocks from the fullest volume to the emptiest until the free
 *          space of all of them is within 10% of the average.
 */

#include "advfs_internal.h"
#include <linux/writeback.h>
#include <linux/overflow.h>
#include <linux/mount.h>
#include <linux/delay.h>
#include <linux/fsmap.h>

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
/* `advfs_blk` is in ADVFS page units; converted to ADVFS_BH_SIZE     */
/* units internally.                                                  */
/* ------------------------------------------------------------------ */

static int
advfs_write_bdev_page(struct super_block *sb, struct block_device *bdev,
    advfs_blk_t advfs_blk, const void *data, size_t len)
{
	uint32_t blksz = ADVFS_BH_SIZE;
	uint32_t ratio = ADVFS_PGSZ / blksz;	/* sub-blocks per AdvFS page */
	sector_t lin_blk = (sector_t)advfs_blk * ratio;
	uint32_t sub;
	const uint8_t *src = data;

	if (len > ADVFS_PGSZ)
		return -EINVAL;

	/* Write ADVFS page as `ratio` sub-blocks (1 if blksz==ADVFS_PGSZ,
	 * 2 if blksz==4096). This handles x86_64 where PAGE_SIZE < ADVFS_PGSZ
	 * makes ADVFS_BH_SIZE 4096. */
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
		mark_buffer_dirty(bh);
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

/* A mcell of a reserved file. The first pages of it, if it has any, are at
 * blk. */
static advfs_mcell_t *advfs_format_cell(advfs_bmt_page_t *rbmt, uint32_t cell,
    uint32_t vd_index, uint32_t pages, uint32_t blk)
{
	advfs_mcell_t *mc = &rbmt->bsMCA[cell];
	advfs_mcell_rec_t hdr = { };
	advfs_extent_rec_t *xr;

	memset(mc, 0, sizeof(*mc));
	mc->tag.num = ADVFS_W32(-vd_index);
	mc->tag.seq = ADVFS_W32(cell);
	mc->bfSetTag.num = ADVFS_W32(-2);	/* the tag directory */

	hdr.type = ADVFS_BSR_XTNTS;
	hdr.bCnt = sizeof(hdr) + sizeof(*xr);
	memcpy(mc->bsMR0, &hdr, sizeof(hdr));
	xr = (advfs_extent_rec_t *)(mc->bsMR0 + sizeof(hdr));
	xr->type = ADVFS_BSXMT_APPEND;
	xr->blksPerPage = ADVFS_W32(ADVFS_PGSZ_IN_BLKS);
	xr->firstXtnt.mcellCnt = ADVFS_W16(1);
	xr->firstXtnt.xCnt = ADVFS_W16(pages ? 2 : 1);
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	if (pages) {
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(blk);
		xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(pages);
		xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	}
	return mc;
}

/* The first and only page of the RBMT, from an empty one */
static void advfs_format_rbmt(advfs_bmt_page_t *rbmt, uint32_t vd_index,
    uint32_t sbm_blk, uint32_t sbm_pages, uint32_t bmt_blk,
    uint32_t dev_pages, advfs_domain_id_t domain_id)
{
	const uint32_t rsvd = 7, last = ADVFS_BSPG_CELLS - 1;
	advfs_mcell_rec_t hdr = { };
	advfs_vol_attr_t *va;
	advfs_mcell_t *mc;
	uint32_t c;

	rbmt->megaVersion = BFD_ODS_LAST_VERSION;

	mc = advfs_format_cell(rbmt, 0, vd_index, 1, MSFS_RESERVED_BLKS);
	mc->nextVdIndex = ADVFS_W16(vd_index);
	mc->nextMCId.cell = 6;
	advfs_format_cell(rbmt, 1, vd_index, sbm_pages, sbm_blk);
	advfs_format_cell(rbmt, 2, vd_index, 0, 0);
	advfs_format_cell(rbmt, 3, vd_index, 0, 0);
	advfs_format_cell(rbmt, 4, vd_index, 1, bmt_blk);
	advfs_format_cell(rbmt, 5, vd_index, 2, 0);

	/* More of cell 0: what volume this is */
	mc = advfs_format_cell(rbmt, 6, vd_index, 0, 0);
	mc->tag.seq = 0;
	mc->linkSegment = ADVFS_W16(1);
	memset(mc->bsMR0, 0, sizeof(mc->bsMR0));
	hdr.type = ADVFS_BSR_VD_ATTR;
	hdr.bCnt = sizeof(hdr) + sizeof(*va);
	memcpy(mc->bsMR0, &hdr, sizeof(hdr));
	va = (advfs_vol_attr_t *)(mc->bsMR0 + sizeof(hdr));
	va->vdMntId = domain_id;
	va->state = ADVFS_W32(ADVFS_VD_MOUNTED);
	va->vdIndex = ADVFS_W16(vd_index);
	va->vdBlkCnt = ADVFS_W32(dev_pages);
	va->stgCluster = ADVFS_W32(ADVFS_PGSZ_IN_BLKS);
	va->maxPgSz = ADVFS_W32(ADVFS_PGSZ_IN_BLKS);
	va->bmtXtntPgs = ADVFS_W32(128);
	va->serviceClass = ADVFS_W32(1);

	/* Reserved for a longer RBMT, and not on the free list */
	mc = advfs_format_cell(rbmt, last, vd_index, 0, 0);
	mc->tag.seq = 0;
	mc->linkSegment = ADVFS_W16(2);
	memset(mc->bsMR0, 0, sizeof(mc->bsMR0));

	rbmt->nextfreeMCId.cell = rsvd;
	rbmt->freeMcellCnt = last - rsvd;
	for (c = rsvd; c + 1 < last; c++)
		rbmt->bsMCA[c].nextMCId.cell = c + 1;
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
	struct buffer_head *ctrl_bh;
	advfs_domain_id_t domain_id;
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
	 * PAGE_SIZE=4096, ADVFS_BH_SIZE is 4096 (not ADVFS_PGSZ=8192).
	 * The old sb_set_blocksize call was wrong: it either mutated a
	 * foreign superblock or failed entirely (R2-1). */
	err = set_blocksize(vol->bdev_file, ADVFS_BH_SIZE);
	if (err)
		return err;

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
	if (bmt_blk >= 65472U)	/* only the first page has bits set below */
		return -EINVAL;

	ctrl_bh = __bread(advfs_vol1(sbi)->bdev,
	    advfs_blk_to_lin(MSFS_FAKE_SB_BLK), ADVFS_BH_SIZE);
	if (!ctrl_bh)
		return -EIO;
	domain_id = ((const advfs_domain_root_t *)ctrl_bh->b_data)->domain_id;
	brelse(ctrl_bh);

	/* 0. Nothing in front says any more that it is a volume of another
	 *    filesystem or domain, or one that Tru64 has written. mkfs does the
	 *    same. */
	err = sync_blockdev(vol->bdev);
	if (!err)
		err = blkdev_issue_zeroout(vol->bdev, 0,
		    (sector_t)MSFS_RESERVED_BLKS * (ADVFS_PGSZ >> SECTOR_SHIFT),
		    GFP_KERNEL, 0);
	if (err)
		return err;
	/* That went past the page cache */
	invalidate_bdev(vol->bdev);

	/* Write order: RBMT, SBM, BMT first, then fake superblock LAST.
	 * If format is interrupted before the fake-sb magic is written,
	 * the device won't be recognized as a valid AdvFS volume on
	 * re-scan (review M5, I4). */

	/* 1. RBMT page 0, as mkfs makes it. The tag directory and the log are
	 *    on volume 1, so their cells have no extents here. */
	{
		advfs_bmt_page_t *rbmt;

		rbmt = kzalloc(sizeof(*rbmt), GFP_KERNEL);
		if (!rbmt)
			return -ENOMEM;
		advfs_format_rbmt(rbmt, vol->vd_index, sbm_blk, sbm_pg_count,
		    bmt_blk, dev_pages, domain_id);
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

	/* 3. BMT page 0. Its first mcell cannot be used: the link to it, page
	 *    0 and cell 0, is the one that ends a chain. */
	{
		advfs_bmt_page_t *bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);

		if (!bmt)
			return -ENOMEM;
		advfs_meta_new_page(bmt, false, 0, true);
		bmt->nextfreeMCId = bmt->bsMCA[0].nextMCId;
		bmt->freeMcellCnt--;
		memset(&bmt->bsMCA[0], 0, sizeof(bmt->bsMCA[0]));
		bmt->bsMCA[0].tag.num = ADVFS_W32(-vol->vd_index);
		bmt->bsMCA[0].tag.seq = ADVFS_W32(4);
		bmt->bsMCA[0].bfSetTag.num = ADVFS_W32(-2);
		err = advfs_write_bdev_page(sb, vol->bdev, bmt_blk, bmt,
		    ADVFS_PGSZ);
		kfree(bmt);
		if (err)
			return err;
	}
	if (blkdev_issue_flush(vol->bdev))
		return -EIO;

	/* 4. Fake superblock LAST — contains the magic number that
	 *    identifies this as a valid AdvFS volume. Written after all
	 *    other metadata so interrupted format is not recognizable. */
	{
		uint8_t *page;
		advfs_domain_root_t *dr;
		advfs_vol_member_t *vm;
		const advfs_domain_root_t *ctrl_dr;

		page = kzalloc(ADVFS_PGSZ, GFP_KERNEL);
		if (!page)
			return -ENOMEM;

		/* Read control volume's domain root for uuid copy.
		 * Use advfs_blk_to_lin to convert AdvFS page number to
		 * ADVFS_BH_SIZE units — same as advfs_super.c (R2-2). */
		ctrl_bh = __bread(advfs_vol1(sbi)->bdev,
		    advfs_blk_to_lin(MSFS_FAKE_SB_BLK),
		    ADVFS_BH_SIZE);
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
		advfs_domain_root_seal(dr);

		vm = (advfs_vol_member_t *)(page + ADVFS_VOL_MEMBER_TBL_OFF);
		vm->vdIndex = ADVFS_W32(vol->vd_index);
		vm->state = ADVFS_W32(1);	/* ACTIVE */
		vm->vdBlkCnt = ADVFS_W32(dev_pages);
		vm->stgCluster = ADVFS_W32(ADVFS_PGSZ_IN_BLKS);
		vm->vdMntId = ctrl_dr->domain_id;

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
	/* Before the domain has it as a member */
	if (blkdev_issue_flush(vol->bdev))
		return -EIO;

	/* Store layout parameters for later use by SBM init */
	vol->rbmt_blk = MSFS_RESERVED_BLKS;
	vol->sbm_blk = sbm_blk;
	vol->sbm_pg_count = sbm_pg_count;
	vol->stg_cluster = ADVFS_PGSZ_IN_BLKS;
	vol->vd_blk_cnt = dev_pages;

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
	vm->stgCluster = ADVFS_W32(ADVFS_PGSZ_IN_BLKS);
	vm->vdMntId = dr->domain_id;
	advfs_domain_root_seal(dr);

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
	advfs_domain_root_seal(dr);

	advfs_ftx_mark_dirty(&handle, bh);

	err = advfs_ftx_done(sbi, &handle, FTA_BS_VD_REMOVE_V1,
	    &redo, sizeof(redo), &undo, sizeof(undo));
	return err;
}

/* -EBUSY if tag is still that of a file. Reads its page into tdir again. */
static int advfs_tag_in_use(struct advfs_sb_info *sbi, advfs_tag_t tag,
    advfs_tdir_pg_t *tdir)
{
	int err = advfs_tagdir_get(sbi, tag.num / ADVFS_TD_TAGS_PG, tdir);

	if (err)
		return err;
	return ADVFS_R16(tdir->tMapA[tag.num % ADVFS_TD_TAGS_PG].u.inuse.seqNo)
	    == tag.seq ? -EBUSY : 0;
}

/*
 * Move blocks of all files from src to the other volumes: as many as *budget
 * says, or everything there is if it is NULL. src must be DRAINING then, so
 * that files do not get new blocks there.
 */
static int advfs_migrate(struct super_block *sb, struct advfs_volume *src,
    uint32_t *budget)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint32_t page, slot;
	advfs_tdir_pg_t *tdir;
	int err = 0;

	tdir = kmalloc(sizeof(*tdir), GFP_KERNEL);
	if (!tdir)
		return -ENOMEM;

	for (page = 0; page < smp_load_acquire(&sbi->tagdir.pages); page++) {
		err = advfs_tagdir_get(sbi, page, tdir);
		if (err)
			break;

		for (slot = 1; slot < ADVFS_TD_TAGS_PG; slot++) {
			struct inode *inode;
			advfs_tag_t tag;
			int tries = 0;

			tag.num = page * ADVFS_TD_TAGS_PG + slot;
			tag.seq = ADVFS_R16(tdir->tMapA[slot].u.inuse.seqNo);
			if (!(tag.seq & ADVFS_TD_IN_USE) ||
			    tag.num <= sbi->root_tag.num)
				continue;
			if (budget && !*budget)
				goto out;
			if (signal_pending(current)) {
				err = -EINTR;
				goto out;
			}

retry:
			inode = advfs_iget(sb, tag);
			if (IS_ERR(inode)) {
				err = PTR_ERR(inode);
				/* Deleted meanwhile, just being made, or
				 * without links and left for fsck. The last
				 * one stays, and can have blocks on src. */
				if (err == -ESTALE) {
					err = 0;
					if (!budget)
						err = advfs_tag_in_use(sbi, tag,
						    tdir);
					if (err == -EBUSY && tries++ < 10) {
						msleep(20);
						goto retry;
					}
				}
				/* What cannot be read may be on src */
				if (err && !budget) {
					advfs_err(sb, "tag %u: cannot be moved off volume %u (%d)\n",
					    tag.num, src->vd_index, err);
					goto out;
				}
				err = 0;
				continue;
			}
			err = advfs_move_blocks(inode, src, budget);
			iput(inode);
			if (err)
				goto out;
			cond_resched();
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
	bdev_file = advfs_open_volume(sbi->sb, info.path,
	    BLK_OPEN_READ | BLK_OPEN_WRITE | BLK_OPEN_RESTRICT_WRITES);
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

	err = advfs_sbm_init(vol);
	if (err)
		goto err_close_bdev;

	/* 5. Update domain root member table (FTX-protected) */
	err = advfs_domain_add_member(sb, vol);
	if (err)
		goto err_destroy_sbm;

	/* Before any commit that is about the volume: a mount must not miss it */
	err = advfs_log_sync(sbi);
	if (err)
		goto err_destroy_sbm;

	/* Before a file can have blocks there, and not if the volume is not
	 * added after all */
	advfs_note_dio_align(sbi, vol->bdev);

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
	advfs_close_volume(sbi->sb, bdev_file);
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
	struct file *bdev_file;
	int err;

	/* sb_rdonly check now in mnt_want_write_file (dispatch) */

	if (copy_from_user(&info, uinfo, sizeof(info)))
		return -EFAULT;

	/* Not the opposite of what is asked for */
	if (info.flags & ADVFS_VOLUME_CANCEL)
		return -EINVAL;
	if (info.vd_index == 0 || info.vd_index > sbi->max_vd_index)
		return -EINVAL;

	/* 1. Validate: not last volume, not log, not tagdir */
	mutex_lock(&sbi->domain_lock);

	if (sbi->vd_count <= 1) {
		mutex_unlock(&sbi->domain_lock);
		return -EBUSY;	/* cannot remove the last volume */
	}

	vol = &sbi->vols[info.vd_index - 1];
	/* DRAINING: the last step has failed before */
	if (READ_ONCE(vol->state) != ADVFS_VDS_ACTIVE &&
	    READ_ONCE(vol->state) != ADVFS_VDS_DRAINING) {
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

	/* 2. Set DRAINING. sbm_lock: see advfs_extent_take() */
	mutex_lock(&vol->sbm_lock);
	WRITE_ONCE(vol->state, ADVFS_VDS_DRAINING);
	mutex_unlock(&vol->sbm_lock);
	mutex_unlock(&sbi->domain_lock);

	printk(KERN_INFO "advfs: volume %u draining — migrating extents\n",
	    vol->vd_index);

	/* 3. Migrate all extents off this volume */
	err = advfs_migrate(sb, vol, NULL);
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

	/* The domain has to be without it on disk before the device goes */
	err = advfs_log_sync(sbi);
	if (err)
		return err;

	/* 6. Teardown: SBM, close bdev, mark UNUSED.
	 * A commit flushes every volume that is not UNUSED, and does so
	 * under log_lock: the device must not go away under it. */
	down_write(&sbi->bdev_sem);
	mutex_lock(&sbi->journal.log_lock);
	mutex_lock(&vol->sbm_lock);
	WRITE_ONCE(vol->state, ADVFS_VDS_UNUSED);
	advfs_sbm_destroy_vol(vol);
	mutex_unlock(&vol->sbm_lock);
	advfs_meta_destroy(&vol->bmt);

	/* So that nobody takes it for a member. It is not needed any more. */
	if (blkdev_issue_zeroout(vol->bdev, (sector_t)MSFS_FAKE_SB_BLK *
	    (ADVFS_PGSZ >> SECTOR_SHIFT), ADVFS_PGSZ >> SECTOR_SHIFT,
	    GFP_NOFS, 0))
		advfs_warn(sb, "the removed volume %u could not be marked as unused\n",
		    info.vd_index);
	bdev_file = vol->bdev_file;
	vol->bdev_file = NULL;
	vol->bdev = NULL;

	mutex_lock(&sbi->domain_lock);
	sbi->vd_count--;
	mutex_unlock(&sbi->domain_lock);
	mutex_unlock(&sbi->journal.log_lock);
	up_write(&sbi->bdev_sem);

	/* This takes the inode lock of the device. volume_ops_mutex keeps
	 * the slot from being used again. */
	if (bdev_file)
		advfs_close_volume(sbi->sb, bdev_file);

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
	int64_t worst_free = S64_MAX;
	uint32_t active = 0, i;

	for (i = 0; i < sbi->max_vd_index; i++) {
		struct advfs_volume *vol = &sbi->vols[i];
		int64_t free_cnt;

		if (READ_ONCE(vol->state) != ADVFS_VDS_ACTIVE)
			continue;

		active++;
		free_cnt = atomic64_read(&vol->free_clusters);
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

		total_free += atomic64_read(&vol->free_clusters);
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

		delta = atomic64_read(&vol->free_clusters) - avg;
		if (delta < 0)
			delta = -delta;
		if (delta * 100 > avg * threshold_pct)
			return false;
	}

	return true;
}

static long advfs_ioctl_balance(struct super_block *sb,
    struct advfs_balance_info __user *uinfo)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_balance_info info;
	struct advfs_volume *src;
	int passes = 0;
	int err;

	/* sb_rdonly check now in mnt_want_write_file (dispatch) */

	if (copy_from_user(&info, uinfo, sizeof(info)))
		return -EFAULT;

	if (info.flags != 0)
		return -EINVAL;

	printk(KERN_INFO "advfs: balance started\n");

	/* Every pass takes the fullest volume to the average */
	while (!advfs_balance_converged(sbi, 10) &&
	    passes < 4 * ADVFS_MAX_SAFE_VDI) {
		uint32_t budget, left, active = 0, i;
		int64_t avg = 0;

		src = advfs_find_most_full(sbi);
		if (!src)
			break;
		for (i = 0; i < sbi->max_vd_index; i++) {
			if (READ_ONCE(sbi->vols[i].state) != ADVFS_VDS_ACTIVE)
				continue;
			avg += atomic64_read(&sbi->vols[i].free_clusters);
			active++;
		}
		avg = div_s64(avg, active) - atomic64_read(&src->free_clusters);
		if (avg <= 0)
			break;
		budget = left = min_t(int64_t, avg, U32_MAX);

		err = advfs_migrate(sb, src, &left);
		if (err == -EINTR)
			return err;
		if (err && err != -ENOSPC) {
			advfs_warn(sb, "balance failed on volume %u (%d)\n",
			    src->vd_index, err);
			return err;
		}
		if (left == budget)
			break;	/* nothing there that can move */
		passes++;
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

	start = advfs_to_blks_up(sbi, range.start);
	if (range.len < 1U << sbi->blk_bits)
		return -EINVAL;
	end = range.start + range.len < range.start ? U64_MAX :
	    advfs_to_blks(sbi, range.start + range.len);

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

	range.len = advfs_to_bytes(sbi, trimmed);
	if (!err && copy_to_user(arg, &range, sizeof(range)))
		err = -EFAULT;
	return err;
}

static bool advfs_fsmap_key_ok(struct advfs_sb_info *sbi,
    const struct fsmap *key)
{
	uint32_t i;

	if (memchr_inv(key->fmr_reserved, 0, sizeof(key->fmr_reserved)))
		return false;
	if (key->fmr_device == 0 || key->fmr_device == U32_MAX)
		return true;
	for (i = 1; i <= sbi->max_vd_index; i++) {
		struct advfs_volume *vol = advfs_extent_volume(sbi, i);

		if (vol && new_encode_dev(vol->bdev->bd_dev) ==
		    key->fmr_device)
			return true;
	}
	return false;
}

/* The volume with the lowest device number that is at least *dev */
static struct advfs_volume *advfs_fsmap_volume(struct advfs_sb_info *sbi,
    uint32_t *dev)
{
	struct advfs_volume *found = NULL;
	uint32_t found_dev = 0, i;

	for (i = 1; i <= sbi->max_vd_index; i++) {
		struct advfs_volume *vol = advfs_extent_volume(sbi, i);
		uint32_t d;

		if (!vol)
			continue;
		d = new_encode_dev(vol->bdev->bd_dev);
		if (d >= *dev && (!found || d < found_dev)) {
			found = vol;
			found_dev = d;
		}
	}
	*dev = found_dev;
	return found;
}

/*
 * Up to max records from byte *low of device *dev on, which both move, to the
 * key hi. Returns how many. *last is set if there are no more. The first record
 * starts with the page of *low, so that a call goes on where the last one
 * ended. Called with volume_ops_mutex, so that volumes neither come nor go.
 */
static uint32_t advfs_fsmap_some(struct advfs_sb_info *sbi, uint32_t *dev,
    uint64_t *low, const struct fsmap *hi, struct fsmap *recs, uint32_t max,
    bool *last)
{
	uint32_t n = 0;

	for (;;) {
		uint64_t pos, end, start, count;
		uint32_t want = *dev;
		struct advfs_volume *vol = advfs_fsmap_volume(sbi, dev);
		bool is_free = false;

		if (!vol || *dev > hi->fmr_device)
			break;
		if (*dev != want)
			*low = 0;
		if (*dev == hi->fmr_device && *low > hi->fmr_physical)
			break;
		end = vol->total_clusters;
		if (advfs_to_blks(sbi, *low) >= end) {
			if (*dev == U32_MAX)
				break;
			++*dev;
			*low = 0;
			continue;
		}
		if (n == max)
			return n;

		pos = advfs_to_blks(sbi, *low);
		if (advfs_free_run_get(vol, pos, &start, &count) &&
		    start < end) {
			is_free = start <= pos;
			end = is_free ? min(start + count, end) : start;
		}
		*low = advfs_to_bytes(sbi, end);
		recs[n++] = (struct fsmap) {
			.fmr_device = *dev,
			.fmr_flags = FMR_OF_SPECIAL_OWNER,
			.fmr_physical = advfs_to_bytes(sbi, pos),
			.fmr_owner = is_free ? FMR_OWN_FREE : FMR_OWN_UNKNOWN,
			.fmr_length = advfs_to_bytes(sbi, end - pos),
		};
	}
	*last = true;
	return n;
}

/* Records that are copied to the user at a time, without a lock */
#define ADVFS_FSMAP_RECS	(PAGE_SIZE / sizeof(struct fsmap))

/*
 * What the space of the volumes is used for: only free or not, as ext4 does it
 * for the space of files. The records are in the order of the device numbers.
 */
static long advfs_ioctl_getfsmap(struct advfs_sb_info *sbi,
    struct fsmap_head __user *arg)
{
	const struct fsmap *lo, *hi;
	struct fsmap_head head;
	uint32_t dev, total = 0;
	struct fsmap *recs;
	bool last = false;
	uint64_t low;
	int err = 0;

	if (copy_from_user(&head, arg, sizeof(head)))
		return -EFAULT;
	lo = &head.fmh_keys[0];
	hi = &head.fmh_keys[1];
	if (head.fmh_iflags != FMH_IF_VALID ||
	    memchr_inv(head.fmh_reserved, 0, sizeof(head.fmh_reserved)))
		return -EINVAL;
	/* No record has an offset in a file */
	if (lo->fmr_offset || (hi->fmr_offset && hi->fmr_offset != U64_MAX))
		return -EINVAL;
	/* The last record of a call is the low key of the next one */
	if (check_add_overflow(lo->fmr_physical, lo->fmr_length, &low))
		return -EINVAL;
	if (lo->fmr_device > hi->fmr_device ||
	    (lo->fmr_device == hi->fmr_device && low > hi->fmr_physical))
		return -EINVAL;
	dev = lo->fmr_device;

	recs = kmalloc_array(ADVFS_FSMAP_RECS, sizeof(*recs), GFP_KERNEL);
	if (!recs)
		return -ENOMEM;

	while (!err && !last && (!head.fmh_count || total < head.fmh_count)) {
		uint32_t n = ADVFS_FSMAP_RECS;

		if (head.fmh_count)
			n = min(n, head.fmh_count - total);
		err = mutex_lock_killable(&sbi->volume_ops_mutex);
		if (err)
			break;
		if (!total && (!advfs_fsmap_key_ok(sbi, lo) ||
		    !advfs_fsmap_key_ok(sbi, hi)))
			err = -EINVAL;
		else
			n = advfs_fsmap_some(sbi, &dev, &low, hi, recs, n,
			    &last);
		mutex_unlock(&sbi->volume_ops_mutex);
		if (err)
			break;

		if (last && n)
			recs[n - 1].fmr_flags |= FMR_OF_LAST;
		if (head.fmh_count && copy_to_user(&arg->fmh_recs[total],
		    recs, n * sizeof(*recs)))
			err = -EFAULT;
		total += n;
		cond_resched();
	}
	kfree(recs);
	if (err)
		return err;

	head.fmh_entries = total;
	head.fmh_oflags = FMH_OF_DEV_T;
	return copy_to_user(arg, &head, sizeof(head)) ? -EFAULT : 0;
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
		advfs_log_force(ADVFS_SB(sb));
		fallthrough;
	case ADVFS_GOING_NOLOGFLUSH:
		advfs_shutdown(sb);
		return 0;
	default:
		return -EINVAL;
	}
}

/* The label is the name of the fileset, in the first mcell of the BMT */
static advfs_fileset_entry_t *advfs_fileset_rec(advfs_bmt_page_t *bmt)
{
	advfs_mcell_rec_t *hdr = (advfs_mcell_rec_t *)advfs_mcell_find_rec(
	    &bmt->bsMCA[0], ADVFS_BSR_BFS_ATTR);
	advfs_fileset_entry_t *fs;

	if (!hdr || hdr->bCnt < sizeof(*hdr) + sizeof(*fs))
		return NULL;
	fs = (advfs_fileset_entry_t *)(hdr + 1);
	return advfs_fileset_entry_validate(fs) == ADVFS_E_OK ? fs : NULL;
}

static long advfs_ioctl_get_label(struct advfs_sb_info *sbi,
    char __user *arg)
{
	char label[FSLABEL_MAX] = { };
	const advfs_fileset_entry_t *fs;
	advfs_bmt_page_t *bmt;
	int err;

	BUILD_BUG_ON(sizeof(label) <= ADVFS_BFS_NAME_SZ);
	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;
	err = advfs_bmt_get(advfs_vol1(sbi), 0, bmt);
	fs = err ? NULL : advfs_fileset_rec(bmt);
	if (fs)
		memcpy(label, fs->setName, ADVFS_BFS_NAME_SZ);
	else if (!err)
		err = -EUCLEAN;
	kfree(bmt);
	if (err)
		return err;
	return copy_to_user(arg, label, sizeof(label)) ? -EFAULT : 0;
}

static long advfs_ioctl_set_label(struct file *file, const char __user *arg)
{
	struct advfs_sb_info *sbi = ADVFS_SB(file_inode(file)->i_sb);
	struct advfs_ftx_handle handle, child;
	/* One more than there is room for, to see that it is too long */
	char label[ADVFS_BFS_NAME_SZ + 1] = { };
	advfs_fileset_entry_t *fs;
	struct buffer_head *bh;
	advfs_bmt_page_t *bmt;
	long err;

	if (copy_from_user(label, arg, ADVFS_BFS_NAME_SZ))
		return -EFAULT;
	/* A fileset always has a name */
	if (!label[0] || strlen(label) >= ADVFS_BFS_NAME_SZ)
		return -EINVAL;

	err = mnt_want_write_file(file);
	if (err)
		return err;
	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		goto out;
	bmt = advfs_bmt_pin(sbi, &handle, advfs_vol1(sbi), 0, &bh);
	if (IS_ERR(bmt)) {
		err = PTR_ERR(bmt);
		goto fail;
	}
	fs = advfs_fileset_rec(bmt);
	if (!fs) {
		err = -EUCLEAN;
		goto fail;
	}
	strscpy_pad(fs->setName, label, ADVFS_BFS_NAME_SZ);
	advfs_ftx_mark_dirty(&handle, bh);

	err = advfs_ftx_start(sbi, &handle, &child);
	if (!err)
		err = advfs_ftx_done_cell(sbi, &child, advfs_vol1(sbi),
		    FTA_BS_BMT_PUT_REC_V1, 0, bmt, 0);
	if (err)
		goto fail;
	err = advfs_ftx_done(sbi, &handle, FTA_BS_BMT_PUT_REC_V1, NULL, 0,
	    NULL, 0);
	/* Tools read it from the device */
	if (!err)
		err = advfs_log_sync(sbi);
	goto out;
fail:
	advfs_ftx_fail(sbi, &handle);
out:
	mnt_drop_write_file(file);
	return err;
}

static long advfs_ioctl_defrag(struct file *file,
    struct advfs_defrag_info __user *uinfo)
{
	struct inode *inode = file_inode(file);
	const struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	struct advfs_defrag_info info;
	uint64_t end, moved;
	int err;

	if (!(file->f_mode & FMODE_WRITE) && !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(&info, uinfo, sizeof(info)))
		return -EFAULT;
	if (info.flags || !info.len)
		return -EINVAL;
	if (!S_ISREG(inode->i_mode))
		return -EINVAL;

	if (check_add_overflow(info.start, info.len, &end))
		end = U64_MAX;
	end = min_t(uint64_t, advfs_to_blks_up(sbi, end),
	    ADVFS_FOB_DISK_MAX);
	if (advfs_to_blks(sbi, info.start) >= end)
		return -EINVAL;

	err = mnt_want_write_file(file);
	if (err)
		return err;
	err = advfs_defrag(inode, advfs_to_blks(sbi, info.start), end,
	    &moved);
	mnt_drop_write_file(file);

	info.moved = advfs_to_bytes(sbi, moved);
	if (copy_to_user(uinfo, &info, sizeof(info)))
		return -EFAULT;
	return err;
}

long advfs_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct inode *inode = file_inode(file);
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	long ret;

	/* Programs try commands of other filesystems, and only take -ENOTTY for
	 * "there is no such thing". So this comes before the permission. */
	switch (cmd) {
	case FS_IOC_GETFSLABEL:
		if (advfs_is_shutdown(sb))
			return -EIO;
		return advfs_ioctl_get_label(sbi, (char __user *)arg);
	case FS_IOC_GETFSMAP:
		if (advfs_is_shutdown(sb))
			return -EIO;
		return advfs_ioctl_getfsmap(sbi,
		    (struct fsmap_head __user *)arg);
	case ADVFS_IOC_DEFRAG:
		return advfs_ioctl_defrag(file,
		    (struct advfs_defrag_info __user *)arg);
	case FS_IOC_SETFSLABEL:
	case FITRIM:
	case ADVFS_IOC_GOINGDOWN:
	case ADVFS_IOC_ADD_VOLUME:
	case ADVFS_IOC_REMOVE_VOLUME:
	case ADVFS_IOC_BALANCE:
		break;
	default:
		return -ENOTTY;
	}
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	switch (cmd) {
	case FS_IOC_SETFSLABEL:
		return advfs_ioctl_set_label(file, (char __user *)arg);
	case FITRIM:
		return advfs_ioctl_fitrim(file,
		    (struct fstrim_range __user *)arg);
	case ADVFS_IOC_GOINGDOWN:
		return advfs_ioctl_goingdown(sb, (__u32 __user *)arg);
	default:
		break;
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
	advfs_domain_root_seal(dr);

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
	advfs_domain_root_seal(dr);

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
	advfs_domain_root_seal(dr);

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
	advfs_domain_root_seal(dr);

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
