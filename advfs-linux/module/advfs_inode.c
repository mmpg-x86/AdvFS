// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_inode.c -- inode lifecycle for the advfs kernel module.
 *
 * Implements iget5_locked with generation check, tag directory lookup,
 * BMT mcell reading, extent caching, and type inference.
 *
 * Phase 1 Step 1.3.
 */

#include "advfs_internal.h"

/* ------------------------------------------------------------------ */
/* Slab cache                                                         */
/* ------------------------------------------------------------------ */

struct kmem_cache *advfs_inode_cache;

void advfs_init_once(void *foo)
{
	struct advfs_inode_info *ii = foo;

	inode_init_once(&ii->vfs_inode);
}

struct inode *advfs_alloc_inode(struct super_block *sb)
{
	struct advfs_inode_info *ii;

	ii = alloc_inode_sb(sb, advfs_inode_cache, GFP_NOFS);
	if (!ii)
		return NULL;
	return &ii->vfs_inode;
}

void advfs_free_inode(struct inode *inode)
{
	kmem_cache_free(advfs_inode_cache, ADVFS_I(inode));
}

void advfs_evict_inode(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);

	truncate_inode_pages_final(&inode->i_data);
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0)
	invalidate_inode_buffers(inode);
#endif

	/* When nlink drops to 0, free the file's on-disk resources:
	 * SBM blocks (extent data) and tag directory slot.
	 * Without this, deleted files leak SBM blocks permanently,
	 * and under heavy create+delete the allocator eventually
	 * hands out blocks that overlap live metadata. */
	if (!inode->i_nlink && !is_bad_inode(inode)) {
		uint32_t i;
		/* No concurrent readers during evict — safe to deref */
		advfs_kern_extent_t *xt =
		    rcu_dereference_protected(ii->xt, true);

		/* Free SBM blocks from cached extent map.
		 * Phase 4.2: route each extent's free to its volume.
		 *
		 * Invariant (C12: review): extent-free here is safe from
		 * double-free because advfs_unlink never frees extents.
		 * If unlink is later changed to eagerly free extents,
		 * a matching guard (like the mcell/tag guard below)
		 * must be added here. */
		if (xt && ii->xt_count >= 2) {
			for (i = 0; i + 1 < ii->xt_count; i++) {
				uint32_t blk = xt[i].vdBlk;
				uint32_t vdi = xt[i].vdIndex;
				uint32_t pages;
				struct advfs_volume *vol;

				if (blk == ADVFS_XTNT_TERM ||
				    blk == ADVFS_PERM_HOLE_START)
					continue;

				if (blk < (MSFS_RESERVED_BLKS + 128))
					continue;

				vol = advfs_extent_volume(sbi, vdi);
				if (!vol)
					continue;

				pages = xt[i + 1].bfPage - xt[i].bfPage;
				if (pages > 0 && pages < 0x100000)
					advfs_extent_free_vol(sb, vol,
					    NULL, blk, pages);
			}
		}

		/* Free mcell + tag directory slot.
		 * Guard: if advfs_unlink already freed these eagerly
		 * (Bug 4 fix), tag.num == 0 and mcid.cell >= BSPG_CELLS.
		 * C15 fix (review): smp_load_acquire
		 * pairs with smp_store_release in unlink — required for
		 * ARM64 where READ_ONCE does not provide acquire semantics,
		 * so a stale mcid.cell could be read alongside tag.num==0. */
		if (smp_load_acquire(&ii->tag.num) != 0) {
			struct advfs_ftx_handle free_handle;
			advfs_tag_t tag = ii->tag;
			int ferr;

			ferr = advfs_ftx_start(sbi, FTX_NILH,
			    &free_handle);
			if (!ferr) {
				ferr = advfs_tag_free(sb, &free_handle,
				    &tag);
				if (!ferr)
					ferr = advfs_mcell_free(sb,
					    &free_handle,
					    ii->primary_mcid);
				if (ferr)
					advfs_ftx_fail(sbi, &free_handle);
				else
					advfs_ftx_done(sbi, &free_handle,
					    FTA_FS_REMOVE_V1,
					    NULL, 0, NULL, 0);
			}
			/* R5-H1 fix: log free failures so admin knows
			 * fsck is needed. evict_inode cannot fail, so the
			 * leak is unavoidable — but silence is unacceptable. */
			if (ferr)
				pr_warn_ratelimited("evict tag %u: free failed (%d), leaked until fsck\n",
				    sb->s_id, tag.num, ferr);
		}
	}

	/* Free dynamic extent array */
	kfree(ii->xt);
	ii->xt = NULL;
	ii->xt_count = 0;
	ii->xt_capacity = 0;

	clear_inode(inode);
}

/* ------------------------------------------------------------------ */
/* Multi-extent: add a non-contiguous extent to the in-memory array   */
/*                                                                    */
/* ASSUMPTION (review #1, E7): append-at-EOF only.          */
/* Inserts new extent before the terminator. Correct for sequential   */
/* writes but NOT for sparse/random writes into holes. Phase 4 adds   */
/* sorted insertion with memmove for sparse write support.            */
/*                                                                    */
/* CONCURRENCY (review E2, review): not thread-safe. Called from      */
/* iomap_begin under i_rwsem. Phase 4 adds alloc_lock protection     */
/* for concurrent extent growth per DP-2.L R4.                        */
/*                                                                    */
/* GROWTH (review E1): O(n) krealloc per extent. Phase 4 switches  */
/* to capacity-doubling. Acceptable for Phase 3.5 (rare fragmentation)*/
/* ------------------------------------------------------------------ */

int advfs_kern_extent_add(struct advfs_inode_info *ii,
    uint32_t fob, uint32_t vdblk, uint32_t vd_index)
{
	uint32_t new_count = ii->xt_count + 1;
	advfs_kern_extent_t *old_xt;
	advfs_kern_extent_t *new_xt;

	/* C4 fix (review): allocate new array + RCU swap instead of
	 * krealloc. Writeback's iomap_begin reads ii->xt under RCU
	 * without i_rwsem — krealloc would free the old array while
	 * writeback is reading it. */
	new_xt = kmalloc(new_count * sizeof(advfs_kern_extent_t), GFP_NOFS);
	if (!new_xt)
		return -ENOMEM;

	old_xt = rcu_dereference_protected(ii->xt,
	    lockdep_is_held(&ii->xt_lock));
	if (old_xt)
		memcpy(new_xt, old_xt,
		    ii->xt_count * sizeof(advfs_kern_extent_t));

	/* Shift terminator right, insert new extent before it */
	new_xt[ii->xt_count] = new_xt[ii->xt_count - 1];
	new_xt[ii->xt_count - 1].bfPage = fob;
	new_xt[ii->xt_count - 1].vdBlk = vdblk;
	new_xt[ii->xt_count - 1].vdIndex = vd_index;
	new_xt[ii->xt_count].bfPage = fob + 1;

	rcu_assign_pointer(ii->xt, new_xt);
	/* Pair with READ_ONCE in iomap_begin writeback path */
	WRITE_ONCE(ii->xt_count, new_count);
	ii->xt_capacity = new_count;

	if (old_xt)
		kfree_rcu_mightsleep(old_xt);

	return 0;
}

/* ------------------------------------------------------------------ */
/* write_inode — persist VFS inode metadata to on-disk BMTR_FS_STAT   */
/*                                                                    */
/* Called by VFS writeback when inode is dirty (mark_inode_dirty).     */
/* Reads BMT page, updates BMTR_FS_STAT record, writes page back.    */
/* NOT crash-safe: pre-journal (Phase 2.3 wraps in transaction).      */
/* ------------------------------------------------------------------ */

/*
 * FTA_FS_UPDATE_V1 agent callbacks — registered in advfs_fill_super.
 */
/*
 * Recovery helper: find mcell for a given tag_num via tag dir lookup.
 * Uses io.read (no FTX — called at mount-time recovery).
 */
static int
recovery_find_mcell(struct advfs_sb_info *sbi, uint32_t tag_num,
    advfs_mcell_id_t *mcid_out)
{
	advfs_tdir_pg_t *tdir;
	int rc;

	if (tag_num >= ADVFS_TD_TAGS_PG)
		return -EINVAL;

	tdir = kmalloc(sizeof(*tdir), GFP_KERNEL);
	if (!tdir)
		return -ENOMEM;

	rc = advfs_tagdir_vol(sbi)->io.read(advfs_tagdir_vol(sbi)->io.ctx,
	    (uint64_t)sbi->tagdir_blk * ADVFS_PGSZ,
	    tdir, sizeof(*tdir));
	if (rc != ADVFS_E_OK) {
		kfree(tdir);
		return -EIO;
	}

	*mcid_out = tdir->tMapA[tag_num].u.inuse.bfMCId;
	kfree(tdir);
	return 0;
}

/*
 * Recovery helper: read BMT page, find and return pointer to BMTR_FS_STAT
 * record for the given mcell. Caller must kfree bmt.
 */
static advfs_fs_stat_t *
recovery_find_fstat(struct advfs_sb_info *sbi, advfs_mcell_id_t mcid,
    advfs_bmt_page_t **bmt_out)
{
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	const advfs_mcell_rec_t *stat_hdr;
	int rc;

	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return NULL;

	rc = advfs_bmt_read_page(&advfs_vol1(sbi)->io,
	    advfs_vol1(sbi)->bmt_blk + mcid.page, bmt);
	if (rc != ADVFS_E_OK) {
		kfree(bmt);
		return NULL;
	}

	if (mcid.cell >= ADVFS_BSPG_CELLS) {
		kfree(bmt);
		return NULL;
	}

	mc = &bmt->bsMCA[mcid.cell];
	stat_hdr = advfs_mcell_find_rec(mc, ADVFS_BMTR_FS_STAT);
	if (!stat_hdr ||
	    stat_hdr->bCnt < sizeof(advfs_mcell_rec_t) +
	    sizeof(advfs_fs_stat_t)) {
		kfree(bmt);
		return NULL;
	}

	*bmt_out = bmt;
	return (advfs_fs_stat_t *)((advfs_mcell_rec_t *)stat_hdr + 1);
}

int fta_fs_update_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_stat_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_mcell_id_t mcid;
	advfs_bmt_page_t *bmt;
	advfs_fs_stat_t *fst;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	err = recovery_find_mcell(sbi, r->tag_num, &mcid);
	if (err)
		return 0; /* tag not allocated — expected no-op */

	fst = recovery_find_fstat(sbi, mcid, &bmt);
	if (!fst)
		return 0;

	/* Apply new values (idempotent) */
	fst->advfs_st_size = ADVFS_W64(r->new_size);
	fst->advfs_st_mode = ADVFS_W32(r->new_mode);
	fst->advfs_st_nlink = ADVFS_W32(r->new_nlink);

	/* C8+M1: NULL guard (defense-in-depth for RO mount) + return check */
	if (!advfs_vol1(sbi)->io.write) {
		kfree(bmt);
		return -EROFS;
	}
	if (advfs_vol1(sbi)->io.write(advfs_vol1(sbi)->io.ctx,
	    (uint64_t)(advfs_vol1(sbi)->bmt_blk + mcid.page) * ADVFS_PGSZ,
	    bmt, sizeof(*bmt)) != ADVFS_E_OK) {
		kfree(bmt);
		return -EIO;
	}
	kfree(bmt);
	return 0;
}

int fta_fs_update_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_stat_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_mcell_id_t mcid;
	advfs_bmt_page_t *bmt;
	advfs_fs_stat_t *fst;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	err = recovery_find_mcell(sbi, r->tag_num, &mcid);
	if (err)
		return 0;

	fst = recovery_find_fstat(sbi, mcid, &bmt);
	if (!fst)
		return 0;

	/* Restore old values (idempotent) */
	fst->advfs_st_size = ADVFS_W64(r->old_size);
	fst->advfs_st_mode = ADVFS_W32(r->old_mode);
	fst->advfs_st_nlink = ADVFS_W32(r->old_nlink);

	/* C8+M1: NULL guard (defense-in-depth for RO mount) + return check */
	if (!advfs_vol1(sbi)->io.write) {
		kfree(bmt);
		return -EROFS;
	}
	if (advfs_vol1(sbi)->io.write(advfs_vol1(sbi)->io.ctx,
	    (uint64_t)(advfs_vol1(sbi)->bmt_blk + mcid.page) * ADVFS_PGSZ,
	    bmt, sizeof(*bmt)) != ADVFS_E_OK) {
		kfree(bmt);
		return -EIO;
	}
	kfree(bmt);
	return 0;
}

/*
 * FTA_BS_XTNT_UPD_REC_V1 agent callbacks.
 */
int fta_xtnt_upd_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_xtnt_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_mcell_id_t mcid;
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	const advfs_mcell_rec_t *xhdr;
	advfs_extent_rec_t *xr;
	uint32_t xi;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	err = recovery_find_mcell(sbi, r->tag_num, &mcid);
	if (err)
		return 0;

	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;

	err = advfs_bmt_read_page(&advfs_vol1(sbi)->io,
	    advfs_vol1(sbi)->bmt_blk + mcid.page, bmt);
	if (err != ADVFS_E_OK) {
		kfree(bmt);
		return 0;
	}

	mc = &bmt->bsMCA[mcid.cell];
	xhdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
	if (!xhdr) {
		kfree(bmt);
		return 0;
	}

	xr = (advfs_extent_rec_t *)((advfs_mcell_rec_t *)xhdr + 1);
	xr->firstXtnt.xCnt = ADVFS_W16(r->new_xcnt);
	for (xi = 0; xi < r->new_xcnt && xi < ADVFS_BMT_XTNTS; xi++) {
		xr->firstXtnt.bsXA[xi].bfPage =
		    ADVFS_W32(r->new_xt[xi].bfPage);
		xr->firstXtnt.bsXA[xi].vdBlk =
		    ADVFS_W32(r->new_xt[xi].vdBlk);
	}

	/* C8+M1: NULL guard (defense-in-depth for RO mount) + return check */
	if (!advfs_vol1(sbi)->io.write) {
		kfree(bmt);
		return -EROFS;
	}
	if (advfs_vol1(sbi)->io.write(advfs_vol1(sbi)->io.ctx,
	    (uint64_t)(advfs_vol1(sbi)->bmt_blk + mcid.page) * ADVFS_PGSZ,
	    bmt, sizeof(*bmt)) != ADVFS_E_OK) {
		kfree(bmt);
		return -EIO;
	}
	kfree(bmt);
	return 0;
}

int fta_xtnt_upd_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_xtnt_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_mcell_id_t mcid;
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	const advfs_mcell_rec_t *xhdr;
	advfs_extent_rec_t *xr;
	uint32_t xi;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	err = recovery_find_mcell(sbi, r->tag_num, &mcid);
	if (err)
		return 0;

	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;

	err = advfs_bmt_read_page(&advfs_vol1(sbi)->io,
	    advfs_vol1(sbi)->bmt_blk + mcid.page, bmt);
	if (err != ADVFS_E_OK) {
		kfree(bmt);
		return 0;
	}

	mc = &bmt->bsMCA[mcid.cell];
	xhdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
	if (!xhdr) {
		kfree(bmt);
		return 0;
	}

	xr = (advfs_extent_rec_t *)((advfs_mcell_rec_t *)xhdr + 1);
	xr->firstXtnt.xCnt = ADVFS_W16(r->old_xcnt);
	for (xi = 0; xi < r->old_xcnt && xi < ADVFS_BMT_XTNTS; xi++) {
		xr->firstXtnt.bsXA[xi].bfPage =
		    ADVFS_W32(r->old_xt[xi].bfPage);
		xr->firstXtnt.bsXA[xi].vdBlk =
		    ADVFS_W32(r->old_xt[xi].vdBlk);
	}

	/* C8+M1: NULL guard (defense-in-depth for RO mount) + return check */
	if (!advfs_vol1(sbi)->io.write) {
		kfree(bmt);
		return -EROFS;
	}
	if (advfs_vol1(sbi)->io.write(advfs_vol1(sbi)->io.ctx,
	    (uint64_t)(advfs_vol1(sbi)->bmt_blk + mcid.page) * ADVFS_PGSZ,
	    bmt, sizeof(*bmt)) != ADVFS_E_OK) {
		kfree(bmt);
		return -EIO;
	}
	kfree(bmt);
	return 0;
}

/*
 * FTA_BS_XTNT_DEL_REC (agent 19) — overflow extent mcell redo/undo.
 *
 * Phase 3.5: the overflow write passes NULL payload to ftx_done. The
 * pinned buffer_head carries the actual data. Recovery relies on the
 * WAL guarantee (log flushed before buffer writeback). These callbacks
 * are no-ops because there's no record data to replay — the page
 * either reached disk (redo unnecessary) or didn't (undo unnecessary
 * because the chain link in the primary wasn't committed either).
 *
 * RECOVERY GAP (review #3): if log commit succeeds but buffer
 * writeback doesn't complete, the chain link in BSR_XTNTS points to
 * an overflow mcell with uninitialized BSR_XTRA_XTNTS content.
 * Recovery has no redo data (NULL payload) to reconstruct it.
 * Phase 4 adds proper BSR_XTRA_XTNTS redo records with extent data.
 */
int fta_xtnt_overflow_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	return 0;
}

int fta_xtnt_overflow_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	return 0;
}

int advfs_write_inode(struct inode *inode, struct writeback_control *wbc)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_ftx_handle root_handle, child_handle;
	struct buffer_head *bh;
	advfs_mcell_t *mc;
	const advfs_mcell_rec_t *stat_hdr;
	advfs_fs_stat_t *fst;
	struct ftx_stat_rec redo, undo;
	struct timespec64 ts;
	uint32_t usec;
	int err;

	/* C10 (ko): RO mount has io.write=NULL; VFS should not call
	 * write_inode, but guard defensively. */
	if (sb_rdonly(sb))
		return 0;

	/* R6 fix (review): if unlink's eager-free already freed our
	 * tag+mcell, the mcell may have been reallocated to another file.
	 * Writing stale inode data into it would corrupt that file.
	 * Guard with the same smp_load_acquire that evict_inode uses. */
	if (smp_load_acquire(&ii->tag.num) == 0)
		return 0;

	/* Phase 3.1f: root transaction for stat update (agent 44) */
	err = advfs_ftx_start(sbi, FTX_NILH, &root_handle);
	if (err)
		return err;

	/* Pin the BMT page containing this inode's mcell */
	{
		struct advfs_volume *vol;

		vol = advfs_extent_volume(sbi, ii->primary_vd);
		if (!vol) {
			advfs_ftx_fail(sbi, &root_handle);
			return -EUCLEAN;
		}
		bh = advfs_ftx_pin_page(sbi, &root_handle, vol->bdev,
		    vol->bmt_blk + ii->primary_mcid.page);
	}
	if (!bh) {
		advfs_ftx_fail(sbi, &root_handle);
		return -EIO;
	}

	{
		void *pbuf = advfs_ftx_pin_buf(&root_handle, bh);

		if (WARN_ON_ONCE(!pbuf)) {
			advfs_ftx_fail(sbi, &root_handle);
			return -EIO;
		}
		mc = &((advfs_bmt_page_t *)pbuf)->bsMCA[ii->primary_mcid.cell];
	}
	stat_hdr = advfs_mcell_find_rec(mc, ADVFS_BMTR_FS_STAT);
	if (!stat_hdr ||
	    stat_hdr->bCnt < sizeof(advfs_mcell_rec_t) +
	    sizeof(advfs_fs_stat_t)) {
		advfs_ftx_fail(sbi, &root_handle);
		return 0;	/* no BMTR_FS_STAT — nothing to persist */
	}

	fst = (advfs_fs_stat_t *)((advfs_mcell_rec_t *)stat_hdr + 1);

	/* Build undo record (old values — idempotent, absolute) */
	memset(&undo, 0, sizeof(undo));
	undo.version = 1;
	undo.tag_num = ii->tag.num;
	undo.old_size = ADVFS_R64(fst->advfs_st_size);
	undo.old_mode = ADVFS_R32(fst->advfs_st_mode);
	undo.old_nlink = ADVFS_R32(fst->advfs_st_nlink);

	/* Modify BMTR_FS_STAT in the pinned buffer */
	fst->advfs_st_size  = ADVFS_W64(i_size_read(inode));
	fst->advfs_st_mode  = ADVFS_W32(inode->i_mode);
	fst->advfs_st_uid   = ADVFS_W32(i_uid_read(inode));
	fst->advfs_st_gid   = ADVFS_W32(i_gid_read(inode));
	fst->advfs_st_nlink = ADVFS_W32(inode->i_nlink);

	ts = inode_get_atime(inode);
	fst->advfs_st_atime  = ADVFS_W64(ts.tv_sec);
	usec = (ts.tv_nsec < 1000000000L) ? (uint32_t)(ts.tv_nsec / 1000) : 0;
	fst->advfs_st_uatime = ADVFS_W32(usec);

	ts = inode_get_mtime(inode);
	fst->advfs_st_mtime  = ADVFS_W64(ts.tv_sec);
	usec = (ts.tv_nsec < 1000000000L) ? (uint32_t)(ts.tv_nsec / 1000) : 0;
	fst->advfs_st_umtime = ADVFS_W32(usec);

	ts = inode_get_ctime(inode);
	fst->advfs_st_ctime  = ADVFS_W64(ts.tv_sec);
	usec = (ts.tv_nsec < 1000000000L) ? (uint32_t)(ts.tv_nsec / 1000) : 0;
	fst->advfs_st_uctime = ADVFS_W32(usec);

	/* Child transaction: persist extent map (agent 17, BSR_XTNTS) */
	{
		const advfs_mcell_rec_t *xhdr;

		xhdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
		if (xhdr && xhdr->bCnt >=
		    sizeof(advfs_mcell_rec_t) + sizeof(advfs_extent_rec_t)) {
			advfs_extent_rec_t *xr =
			    (advfs_extent_rec_t *)
			    ((advfs_mcell_rec_t *)xhdr + 1);
			struct ftx_xtnt_rec xredo, xundo;
			uint32_t xi;
			/* write_inode holds i_rwsem — safe deref */
			advfs_kern_extent_t *xt =
			    rcu_dereference_protected(ii->xt, true);

			err = advfs_ftx_start(sbi, &root_handle,
			    &child_handle);
			if (err) {
				advfs_ftx_fail(sbi, &root_handle);
				return err;
			}

			/* Build xtnt undo (old extent values) */
			memset(&xundo, 0, sizeof(xundo));
			xundo.version = 1;
			xundo.tag_num = ii->tag.num;
			xundo.old_xcnt = ADVFS_R16(xr->firstXtnt.xCnt);
			for (xi = 0; xi < xundo.old_xcnt &&
			    xi < ADVFS_BMT_XTNTS; xi++) {
				xundo.old_xt[xi].bfPage =
				    ADVFS_R32(xr->firstXtnt.bsXA[xi].bfPage);
				xundo.old_xt[xi].vdBlk =
				    ADVFS_R32(xr->firstXtnt.bsXA[xi].vdBlk);
			}

			/* Modify BSR_XTNTS in pinned buffer */
			xr->firstXtnt.xCnt = ADVFS_W16(
			    min_t(uint32_t, ii->xt_count, ADVFS_BMT_XTNTS));
			for (xi = 0; xi < ii->xt_count &&
			    xi < ADVFS_BMT_XTNTS; xi++) {
				xr->firstXtnt.bsXA[xi].bfPage =
				    ADVFS_W32(xt[xi].bfPage);
				xr->firstXtnt.bsXA[xi].vdBlk =
				    ADVFS_W32(xt[xi].vdBlk);
			}

			/* Build xtnt redo (new extent values) */
			memset(&xredo, 0, sizeof(xredo));
			xredo.version = 1;
			xredo.tag_num = ii->tag.num;
			xredo.new_xcnt = min_t(uint32_t, ii->xt_count,
			    ADVFS_BMT_XTNTS);
			for (xi = 0; xi < ii->xt_count &&
			    xi < ADVFS_BMT_XTNTS; xi++) {
				xredo.new_xt[xi].bfPage = xt[xi].bfPage;
				xredo.new_xt[xi].vdBlk = xt[xi].vdBlk;
			}

			/* pin_page is idempotent — returns same bh */
			advfs_ftx_mark_dirty(&child_handle, bh);

			err = advfs_ftx_done(sbi, &child_handle,
			    FTA_BS_XTNT_UPD_REC_V1,
			    &xredo, sizeof(xredo), &xundo, sizeof(xundo));
			if (err) {
				advfs_ftx_fail(sbi, &root_handle);
				return err;
			}
		}
	}

	/* Persist overflow extents to BSR_XTRA_XTNTS chain (Phase 3.5) */
	if (ii->xt_count > ADVFS_BMT_XTNTS) {
		const advfs_mcell_rec_t *xhdr2;
		advfs_kern_extent_t *xt =
		    rcu_dereference_protected(ii->xt, true);
		advfs_extent_rec_t *xr2;

		xhdr2 = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
		if (xhdr2) {
			xr2 = (advfs_extent_rec_t *)
			    ((advfs_mcell_rec_t *)xhdr2 + 1);

			/* Allocate overflow mcell if chain doesn't exist */
			if (xr2->chainMCId.page == 0 &&
			    xr2->chainMCId.cell == 0) {
				advfs_mcell_id_t overflow_mcid;
				advfs_tag_t overflow_tag = ii->tag;

				err = advfs_mcell_alloc(sb, &root_handle,
				    overflow_tag, &overflow_mcid);
				if (!err) {
					/* Phase 4.2: mcell_alloc is vol1-only;
					 * write the actual vd_index rather
					 * than a hardcoded literal.
					 * TODO(Phase 4.3): when mcell_alloc
					 * becomes volume-aware, return the
					 * allocation vd_index from it. */
					xr2->chainVdIndex =
					    advfs_vol1(sbi)->vd_index;
					xr2->chainMCId = overflow_mcid;
				}
			}

			/* Write overflow extents to chain mcell.
			 * Phase 4.2: route via chainVdIndex. */
			if (xr2->chainMCId.page != 0 ||
			    xr2->chainMCId.cell != 0) {
				struct advfs_ftx_handle ov_handle;
				struct buffer_head *ov_bh;
				struct advfs_volume *chain_vol;

				chain_vol = advfs_extent_volume(sbi,
				    xr2->chainVdIndex);
				if (!chain_vol)
					chain_vol = advfs_vol1(sbi);

				err = advfs_ftx_start(sbi, &root_handle,
				    &ov_handle);
				if (!err) {
					ov_bh = advfs_ftx_pin_page(sbi,
					    &ov_handle,
					    chain_vol->bdev,
					    chain_vol->bmt_blk +
					    xr2->chainMCId.page);
					if (ov_bh) {
						void *ov_pbuf;
						advfs_bmt_page_t *ov_bmt;
						advfs_mcell_t *ov_mc;
						uint8_t *p;
						advfs_mcell_rec_t ohdr;
						advfs_xtra_xt_t *xtra;
						uint32_t xi, ov_cnt;

						ov_pbuf = advfs_ftx_pin_buf(
						    &ov_handle, ov_bh);
						if (WARN_ON_ONCE(!ov_pbuf)) {
							advfs_ftx_fail(sbi,
							    &ov_handle);
							advfs_ftx_fail(sbi,
							    &root_handle);
							return -EIO;
						}
						ov_bmt = (advfs_bmt_page_t *)
						    ov_pbuf;
						ov_mc = &ov_bmt->bsMCA[
						    xr2->chainMCId.cell];
						p = ov_mc->bsMR0;

						ov_cnt = ii->xt_count -
						    ADVFS_BMT_XTNTS;
						if (ov_cnt >
						    ADVFS_BMT_XTRA_XTNTS)
							ov_cnt =
							    ADVFS_BMT_XTRA_XTNTS;

						ohdr.bCnt =
						    sizeof(advfs_mcell_rec_t) +
						    sizeof(advfs_xtra_xt_t);
						ohdr.type =
						    ADVFS_BSR_XTRA_XTNTS;
						ohdr.version = 0;
						memcpy(p, &ohdr, sizeof(ohdr));
						xtra = (advfs_xtra_xt_t *)
						    (p + sizeof(ohdr));
						memset(xtra, 0, sizeof(*xtra));
						xtra->blksPerPage =
						    ADVFS_PGSZ_IN_BLKS;
						xtra->xCnt =
						    ADVFS_W16(ov_cnt);

						for (xi = 0; xi < ov_cnt;
						    xi++) {
							uint32_t si =
							    ADVFS_BMT_XTNTS +
							    xi;
							xtra->bsXA[xi].bfPage =
							    ADVFS_W32(
							    xt[si].bfPage);
							xtra->bsXA[xi].vdBlk =
							    ADVFS_W32(
							    xt[si].vdBlk);
						}

						advfs_ftx_mark_dirty(
						    &ov_handle, ov_bh);
					}
					/* C2 fix (review): check return */
					err = advfs_ftx_done(sbi,
					    &ov_handle,
					    FTA_BS_XTNT_DEL_REC,
					    NULL, 0, NULL, 0);
					if (err) {
						advfs_ftx_fail(sbi,
						    &root_handle);
						return err;
					}
				}
			}
		}
	}

	advfs_ftx_mark_dirty(&root_handle, bh);

	/* Build redo record (new values) */
	memset(&redo, 0, sizeof(redo));
	redo.version = 1;
	redo.tag_num = ii->tag.num;
	redo.new_size = i_size_read(inode);
	redo.new_mode = inode->i_mode;
	redo.new_nlink = inode->i_nlink;

	/* Root commit: logs all records (child + root) to operational log,
	 * flushes, marks bh dirty for writeback, releases pin */
	return advfs_ftx_done(sbi, &root_handle, FTA_FS_UPDATE_V1,
	    &redo, sizeof(redo), &undo, sizeof(undo));
}

/* ------------------------------------------------------------------ */
/* iget5_locked callbacks                                             */
/* ------------------------------------------------------------------ */

struct advfs_iget_arg {
	advfs_tag_t tag;
};

static int advfs_inode_test(struct inode *inode, void *data)
{
	struct advfs_iget_arg *arg = data;
	struct advfs_inode_info *ii = ADVFS_I(inode);

	return ii->tag.num == arg->tag.num && ii->tag.seq == arg->tag.seq;
}

static int advfs_inode_set(struct inode *inode, void *data)
{
	struct advfs_iget_arg *arg = data;
	struct advfs_inode_info *ii = ADVFS_I(inode);

	ii->tag = arg->tag;
	inode->i_ino = arg->tag.num;
	inode->i_generation = arg->tag.seq;
	mutex_init(&ii->xt_lock);	/* C6 fix */
	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_fill_inode -- populate inode from on-disk structures          */
/* ------------------------------------------------------------------ */

static int advfs_fill_inode(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	advfs_tdir_pg_t *tdir;
	const advfs_mcell_t *mc;
	const advfs_mcell_rec_t *hdr;
	const advfs_extent_rec_t *xr;
	advfs_tag_record_t trec;
	advfs_fs_stat_t fst;
	uint32_t td_page, td_slot;
	uint32_t total_pages;
	int have_fst = 0;
	int err;

	td_page = ii->tag.num / ADVFS_TD_TAGS_PG;
	td_slot = ii->tag.num % ADVFS_TD_TAGS_PG;

	mutex_lock(&sbi->scratch_lock);

	/* Phase A: Tag directory lookup.
	 * tagdir_blk is in ADVFS page units from BSR_XTNTS.
	 * Each tag dir page is ADVFS_PGSZ bytes. */
	err = advfs_tagdir_vol(sbi)->io.read(advfs_tagdir_vol(sbi)->io.ctx,
	    (uint64_t)(sbi->tagdir_blk + td_page) * ADVFS_PGSZ,
	    sbi->scratch_buf, ADVFS_PGSZ);
	if (err != ADVFS_E_OK) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_err(sb, "tag dir read failed for tag %u\n", ii->tag.num);
		return -EIO;
	}

	tdir = (advfs_tdir_pg_t *)sbi->scratch_buf;
	if (advfs_tdir_pg_hdr_validate(&tdir->tpPgHdr) != ADVFS_E_OK) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_corrupt(sb, "tag dir page %u validation failed\n", td_page);
		return -EUCLEAN;
	}
	if (td_slot >= ADVFS_TD_TAGS_PG) {
		mutex_unlock(&sbi->scratch_lock);
		return -ESTALE;
	}

	trec = tdir->tMapA[td_slot];
	if (!(ADVFS_R16(trec.u.inuse.seqNo) & ADVFS_TD_IN_USE)) {
		mutex_unlock(&sbi->scratch_lock);
		return -ESTALE;
	}

	ii->primary_vd = ADVFS_R16(trec.u.inuse.vdIndex);
	ii->primary_mcid = trec.u.inuse.bfMCId;

	/* Phase B: BMT mcell read — use the inode's primary volume */
	{
		struct advfs_volume *vol;

		vol = advfs_extent_volume(sbi, ii->primary_vd);
		if (!vol) {
			mutex_unlock(&sbi->scratch_lock);
			advfs_corrupt(sb,
			    "inode %u: invalid vdIndex %u\n",
			    ii->tag.num, ii->primary_vd);
			return -EUCLEAN;
		}
		err = advfs_bmt_read_page(&vol->io,
		    vol->bmt_blk + ii->primary_mcid.page,
		    sbi->scratch_buf);
	}
	if (err != ADVFS_E_OK) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_err(sb, "BMT read failed for tag %u (page %u)\n",
		    ii->tag.num, ii->primary_mcid.page);
		return -EIO;
	}

	if (ii->primary_mcid.cell >= ADVFS_BSPG_CELLS) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_corrupt(sb, "invalid mcell index %u for tag %u\n",
		    ii->primary_mcid.cell, ii->tag.num);
		return -EUCLEAN;
	}

	mc = &sbi->scratch_buf->bsMCA[ii->primary_mcid.cell];

	/* Find BSR_XTNTS */
	hdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
	if (!hdr) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_corrupt(sb, "no BSR_XTNTS in mcell for tag %u\n",
		    ii->tag.num);
		return -EUCLEAN;
	}

	if (hdr->bCnt < sizeof(advfs_mcell_rec_t) + sizeof(advfs_extent_rec_t)) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_corrupt(sb, "BSR_XTNTS too small for tag %u\n",
		    ii->tag.num);
		return -EUCLEAN;
	}

	xr = (const advfs_extent_rec_t *)(hdr + 1);

	/* Allocate dynamic extent array for primary entries.
	 * Phase 4.2: use advfs_kern_extent_t with vdIndex from primary_vd.
	 * Primary mcell extents are always on the primary volume. */
	{
		uint32_t prim_cnt = ADVFS_R16(xr->firstXtnt.xCnt);
		uint32_t xi;

		if (prim_cnt > ADVFS_BMT_XTNTS)
			prim_cnt = ADVFS_BMT_XTNTS;

		{
			uint32_t alloc_cnt = max_t(uint32_t, prim_cnt,
			    ADVFS_BMT_XTNTS);
			advfs_kern_extent_t *init_xt;

			/* fill_inode is pre-publish (before unlock_new_inode),
			 * so no concurrent RCU readers exist. Always allocate
			 * at least ADVFS_BMT_XTNTS (2) slots so the first
			 * write in advfs_iomap_begin (which populates xt[0]
			 * and terminator xt[1]) never overflows a 1-slot
			 * empty-file allocation. */
			init_xt = kcalloc(alloc_cnt,
			    sizeof(advfs_kern_extent_t), GFP_NOFS);
			if (!init_xt) {
				mutex_unlock(&sbi->scratch_lock);
				return -ENOMEM;
			}

			for (xi = 0; xi < prim_cnt; xi++) {
				init_xt[xi].bfPage =
				    ADVFS_R32(xr->firstXtnt.bsXA[xi].bfPage);
				init_xt[xi].vdBlk =
				    ADVFS_R32(xr->firstXtnt.bsXA[xi].vdBlk);
				init_xt[xi].vdIndex = ii->primary_vd;
			}

			rcu_assign_pointer(ii->xt, init_xt);
			ii->xt_capacity = alloc_cnt;
		}
		ii->xt_count = prim_cnt;
	}

	/* Walk chained BSR_XTRA_XTNTS overflow mcells (Phase 3.5).
	 * Phase 4.2: read chainVdIndex to route I/O to correct volume
	 * and populate per-extent vdIndex. */
	if (xr->chainMCId.page != 0 || xr->chainMCId.cell != 0) {
		uint32_t chain_pg = xr->chainMCId.page;
		uint32_t chain_cell = xr->chainMCId.cell;
		uint32_t chain_vd = ADVFS_R32(xr->chainVdIndex);
		uint32_t depth = 0;

		/* Use primary_vd if chainVdIndex is 0 (legacy images) */
		if (chain_vd == 0)
			chain_vd = ii->primary_vd;

		/* S1 fix (review): release scratch_lock for chain walk.
		 * All data from scratch_buf was already copied to locals
		 * (chain_pg, chain_cell, ii->xt[]). Null pointers to
		 * prevent accidental use of stale scratch_buf. */
		mutex_unlock(&sbi->scratch_lock);
		xr = NULL;
		mc = NULL;
		hdr = NULL;

		while ((chain_pg != 0 || chain_cell != 0) &&
		    depth < 10000) {
			advfs_bmt_page_t *cbmt;
			const advfs_mcell_t *cmc;
			const advfs_mcell_rec_t *xhdr;
			const advfs_xtra_xt_t *xtra;
			uint16_t xcnt;
			uint32_t new_cap, xi;
			advfs_kern_extent_t *new_xt;
			int crc;

			cbmt = kmalloc(sizeof(*cbmt), GFP_NOFS);
			if (!cbmt)
				break;

			/* Phase 4.2: route to the correct volume using
			 * chainVdIndex from the previous mcell. */
			{
				struct advfs_volume *cvol;

				cvol = advfs_extent_volume(sbi, chain_vd);
				if (!cvol) {
					kfree(cbmt);
					break;
				}
				crc = advfs_bmt_read_page(&cvol->io,
				    cvol->bmt_blk + chain_pg, cbmt);
			}
			if (crc != ADVFS_E_OK) {
				kfree(cbmt);
				break;
			}

			if (chain_cell >= ADVFS_BSPG_CELLS) {
				kfree(cbmt);
				break;
			}

			cmc = &cbmt->bsMCA[chain_cell];
			xhdr = advfs_mcell_find_rec(cmc,
			    ADVFS_BSR_XTRA_XTNTS);
			if (!xhdr) {
				kfree(cbmt);
				break;
			}

			xtra = (const advfs_xtra_xt_t *)(xhdr + 1);
			xcnt = ADVFS_R16(xtra->xCnt);
			if (xcnt > ADVFS_BMT_XTRA_XTNTS)
				xcnt = ADVFS_BMT_XTRA_XTNTS;
			/* M4 fix (review): validate xCnt against actual
			 * record payload size to prevent OOB read */
			{
				uint32_t max_ent = (xhdr->bCnt -
				    sizeof(advfs_mcell_rec_t) - 4) /
				    sizeof(advfs_extent_t);
				if (xcnt > max_ent)
					xcnt = max_ent;
			}

			new_cap = ii->xt_count + xcnt;
			/* krealloc is safe here: fill_inode runs before
			 * unlock_new_inode(), so no concurrent RCU
			 * readers exist yet. Post-publish extent growth
			 * uses kmalloc + rcu_assign_pointer (see
			 * advfs_kern_extent_add). */
			new_xt = krealloc(
			    rcu_dereference_protected(ii->xt, true),
			    new_cap * sizeof(advfs_kern_extent_t),
			    GFP_NOFS);
			if (!new_xt) {
				kfree(cbmt);
				break;
			}
			rcu_assign_pointer(ii->xt, new_xt);
			ii->xt_capacity = new_cap;

			/* Overflow extents on same vol as the mcell
			 * (Tru64 convention: overflow mcell and its
			 * extents live on the same volume). */
			for (xi = 0; xi < xcnt; xi++) {
				new_xt[ii->xt_count].bfPage =
				    ADVFS_R32(xtra->bsXA[xi].bfPage);
				new_xt[ii->xt_count].vdBlk =
				    ADVFS_R32(xtra->bsXA[xi].vdBlk);
				new_xt[ii->xt_count].vdIndex = chain_vd;
				ii->xt_count++;
			}

			/* Follow chain: read nextVdIndex for next hop */
			chain_pg = cmc->nextMCId.page;
			chain_cell = cmc->nextMCId.cell;
			{
				uint16_t next_vd = ADVFS_R16(cmc->nextVdIndex);

				chain_vd = (next_vd != 0) ? next_vd : chain_vd;
			}
			kfree(cbmt);
			depth++;
		}

		/* H6 fix (review): warn if chain depth limit reached */
		if (depth >= 10000)
			printk(KERN_WARNING
			    "advfs: tag %u: extent chain exceeded "
			    "10000 depth — partial extents loaded\n",
			    ii->tag.num);

		/* Re-acquire scratch_lock for remaining fill_inode work.
		 * C1 fix (review): re-read BMT page because scratch_buf
		 * was released during chain walk — mc/xr/hdr are NULL. */
		mutex_lock(&sbi->scratch_lock);
		{
			struct advfs_volume *vol;

			vol = advfs_extent_volume(sbi, ii->primary_vd);
			if (!vol) {
				mutex_unlock(&sbi->scratch_lock);
				return -EUCLEAN;
			}
			err = advfs_bmt_read_page(&vol->io,
			    vol->bmt_blk + ii->primary_mcid.page,
			    sbi->scratch_buf);
		}
		if (err != ADVFS_E_OK) {
			mutex_unlock(&sbi->scratch_lock);
			return -EIO;
		}
		mc = &sbi->scratch_buf->bsMCA[ii->primary_mcid.cell];
	}

	/* Scan for BMTR_FS_STAT in the same mcell (before releasing lock) */
	{
		const advfs_mcell_rec_t *stat_hdr;

		stat_hdr = advfs_mcell_find_rec(mc, ADVFS_BMTR_FS_STAT);
		if (stat_hdr &&
		    stat_hdr->bCnt >= sizeof(advfs_mcell_rec_t) +
		    sizeof(advfs_fs_stat_t)) {
			const advfs_fs_stat_t *fst_p;

			fst_p = (const advfs_fs_stat_t *)(stat_hdr + 1);
			memcpy(&fst, fst_p, sizeof(fst));
			have_fst = 1;
		}
	}

	mutex_unlock(&sbi->scratch_lock);

	/* Compute size from extents (used for i_blocks and as fallback) */
	total_pages = 0;
	if (ii->xt_count >= 2) {
		advfs_kern_extent_t *fxt =
		    rcu_dereference_protected(ii->xt, true);
		uint32_t last_bf_page = fxt[ii->xt_count - 1].bfPage;

		if (last_bf_page > 0)
			total_pages = last_bf_page;
	}

	if (have_fst && advfs_fs_stat_validate(&fst) == ADVFS_E_OK) {
		/* Real attributes from BMTR_FS_STAT */
		struct timespec64 ts;

		inode->i_mode = ADVFS_R32(fst.advfs_st_mode);
		i_uid_write(inode, ADVFS_R32(fst.advfs_st_uid));
		i_gid_write(inode, ADVFS_R32(fst.advfs_st_gid));
		inode->i_size = (loff_t)ADVFS_R64(fst.advfs_st_size);
		set_nlink(inode, ADVFS_R32(fst.advfs_st_nlink));
		inode->i_blocks = total_pages * (ADVFS_PGSZ / 512);

		/* Sanity: warn if i_size exceeds extent-backed storage */
		if (total_pages > 0 &&
		    inode->i_size > (loff_t)total_pages * ADVFS_PGSZ)
			advfs_warn(sb,
			    "tag %u: i_size %lld > extent end %lld (sparse or corrupt?)\n",
			    ii->tag.num, inode->i_size,
			    (loff_t)total_pages * ADVFS_PGSZ);

		{
			uint32_t usec;

			ts.tv_sec = (time64_t)ADVFS_R64(fst.advfs_st_atime);
			usec = ADVFS_R32(fst.advfs_st_uatime);
			ts.tv_nsec = (usec < 1000000U) ? (long)usec * 1000L : 0L;
			inode_set_atime_to_ts(inode, ts);

			ts.tv_sec = (time64_t)ADVFS_R64(fst.advfs_st_mtime);
			usec = ADVFS_R32(fst.advfs_st_umtime);
			ts.tv_nsec = (usec < 1000000U) ? (long)usec * 1000L : 0L;
			inode_set_mtime_to_ts(inode, ts);

			ts.tv_sec = (time64_t)ADVFS_R64(fst.advfs_st_ctime);
			usec = ADVFS_R32(fst.advfs_st_uctime);
			ts.tv_nsec = (usec < 1000000U) ? (long)usec * 1000L : 0L;
			inode_set_ctime_to_ts(inode, ts);
		}
	} else {
		/* Fallback: no BMTR_FS_STAT (legacy image) */
		struct timespec64 ts;

		if (!have_fst)
			/* pr_fmt prepends "advfs (%s): " — sb->s_id fills
			 * that %s; ii->tag.num fills the format's %u. */
			pr_warn_once("tag %u has no BMTR_FS_STAT, using defaults\n",
			    sb->s_id, ii->tag.num);

		inode->i_mode = S_IFREG | 0444;
		set_nlink(inode, 1);
		inode->i_uid = GLOBAL_ROOT_UID;
		inode->i_gid = GLOBAL_ROOT_GID;
		inode->i_size = (loff_t)total_pages * ADVFS_PGSZ;
		inode->i_blocks = total_pages * (ADVFS_PGSZ / 512);

		ts = current_time(inode);
		ts.tv_sec -= ii->tag.num;
		inode_set_atime_to_ts(inode, ts);
		inode_set_mtime_to_ts(inode, ts);
		inode_set_ctime_to_ts(inode, ts);
	}

	/* Set inode operations based on file type */
	if (S_ISDIR(inode->i_mode)) {
		inode->i_op = &advfs_dir_iops;
		inode->i_fop = &advfs_dir_fops;
	} else if (S_ISREG(inode->i_mode)) {
		inode->i_op = &advfs_file_iops;
		inode->i_fop = &advfs_file_fops;
		inode->i_data.a_ops = &advfs_aops;
		mapping_set_gfp_mask(inode->i_mapping,
		    mapping_gfp_constraint(inode->i_mapping, ~__GFP_FS));
	} else if (S_ISLNK(inode->i_mode)) {
		inode->i_op = &advfs_symlink_iops;
		inode->i_data.a_ops = &advfs_aops;
		mapping_set_gfp_mask(inode->i_mapping,
		    mapping_gfp_constraint(inode->i_mapping, ~__GFP_FS));
	} else if (have_fst) {
		/* S_ISCHR, S_ISBLK, S_ISFIFO, S_ISSOCK */
		init_special_inode(inode, inode->i_mode,
		    new_decode_dev(ADVFS_R32(fst.advfs_st_rdev)));
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_iget                                                         */
/* ------------------------------------------------------------------ */

struct inode *advfs_iget(struct super_block *sb, advfs_tag_t tag)
{
	struct advfs_iget_arg arg = { .tag = tag };
	struct inode *inode;
	int err;

	inode = iget5_locked(sb, tag.num, advfs_inode_test,
	    advfs_inode_set, &arg);
	if (!inode)
		return ERR_PTR(-ENOMEM);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
	if (!(inode_state_read_once(inode) & I_NEW))
#else
	if (!(inode->i_state & I_NEW))
#endif
		return inode;

	err = advfs_fill_inode(inode);
	if (err) {
		iget_failed(inode);
		return ERR_PTR(err);
	}

	unlock_new_inode(inode);
	return inode;
}
