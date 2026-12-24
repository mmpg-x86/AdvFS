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
					ferr = advfs_ftx_done(sbi, &free_handle,
					    FTA_FS_REMOVE_V1,
					    NULL, 0, NULL, 0);
				if (!ferr)
					advfs_xtra_free(sb, ii, tag.num);
			}
			/* R5-H1 fix: log free failures so admin knows
			 * fsck is needed. evict_inode cannot fail, so the
			 * leak is unavoidable — but silence is unacceptable. */
			if (ferr)
				pr_warn_ratelimited("evict tag %u: free failed (%d), leaked until fsck\n",
				    sb->s_id, tag.num, ferr);
		} else {
			/* What unlink could not free of the mcell chain */
			advfs_xtra_free(sb, ii, inode->i_ino);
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

	if (new_count > ADVFS_MAX_XTNTS)
		return -EFBIG;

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

	/* A free slot has no mcell: bfMCId is the free list link there */
	rc = (tdir->tMapA[tag_num].u.inuse.seqNo & ADVFS_TD_IN_USE) ?
	    0 : -ENOENT;
	*mcid_out = tdir->tMapA[tag_num].u.inuse.bfMCId;
	kfree(tdir);
	return rc;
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

/* A mcell of a file: its volume and its place in that volume's BMT */
struct advfs_cell_ref {
	uint32_t		vd;
	advfs_mcell_id_t	id;
};

static bool advfs_cell_set(const struct advfs_cell_ref *c)
{
	return c->id.page != 0 || c->id.cell != 0;
}

/*
 * The BSR_XTRA_XTNTS record of a mcell and the number of entries in it.
 * NULL if there is none or if it is too short for the count it states.
 */
static const advfs_xtra_xt_t *
advfs_xtra_rec(const advfs_mcell_t *mc, uint32_t *cnt)
{
	const advfs_mcell_rec_t *xhdr;
	const advfs_xtra_xt_t *xtra;
	uint32_t n, room;

	xhdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTRA_XTNTS);
	if (!xhdr || xhdr->bCnt < sizeof(*xhdr) +
	    offsetof(advfs_xtra_xt_t, bsXA))
		return NULL;

	xtra = (const advfs_xtra_xt_t *)(xhdr + 1);
	n = ADVFS_R16(xtra->xCnt);
	room = (xhdr->bCnt - sizeof(*xhdr) -
	    offsetof(advfs_xtra_xt_t, bsXA)) / sizeof(xtra->bsXA[0]);
	if (n > ADVFS_BMT_XTRA_XTNTS || n > room)
		return NULL;

	*cnt = n;
	return xtra;
}

/* Read the BMT page of a chain mcell into bmt and return the mcell */
static const advfs_mcell_t *
advfs_xtra_read(struct advfs_sb_info *sbi, const struct advfs_cell_ref *c,
    advfs_bmt_page_t *bmt, int *err)
{
	struct advfs_volume *vol = advfs_extent_volume(sbi, c->vd);

	if (!vol || c->id.cell >= ADVFS_BSPG_CELLS ||
	    c->id.page >= vol->bmt_pg_count) {
		*err = -EUCLEAN;
		return NULL;
	}
	if (advfs_bmt_read_page(&vol->io, vol->bmt_blk + c->id.page,
	    bmt) != ADVFS_E_OK) {
		*err = -EIO;
		return NULL;
	}
	return &bmt->bsMCA[c->id.cell];
}

/* The mcell that follows mc in a chain; a volume index of 0 means "same" */
static struct advfs_cell_ref
advfs_xtra_next(const advfs_mcell_t *mc, const struct advfs_cell_ref *c)
{
	struct advfs_cell_ref next;
	uint32_t vd = ADVFS_R16(mc->nextVdIndex);

	next.vd = vd ? vd : c->vd;
	next.id = mc->nextMCId;
	return next;
}

/* Make the record area of a chain mcell one BSR_XTRA_XTNTS record */
static void advfs_xtra_fill(advfs_mcell_t *mc, const advfs_kern_extent_t *xt,
    uint32_t n)
{
	advfs_mcell_rec_t hdr;
	advfs_xtra_xt_t *xtra;
	uint32_t i;

	memset(mc->bsMR0, 0, ADVFS_BSC_R_SZ);
	hdr.bCnt = sizeof(advfs_mcell_rec_t) + sizeof(advfs_xtra_xt_t);
	hdr.type = ADVFS_BSR_XTRA_XTNTS;
	hdr.version = 0;
	memcpy(mc->bsMR0, &hdr, sizeof(hdr));
	xtra = (advfs_xtra_xt_t *)(mc->bsMR0 + sizeof(hdr));
	xtra->blksPerPage = ADVFS_PGSZ_IN_BLKS;
	xtra->xCnt = ADVFS_W16(n);
	for (i = 0; i < n; i++) {
		xtra->bsXA[i].bfPage = ADVFS_W32(xt[i].bfPage);
		xtra->bsXA[i].vdBlk = ADVFS_W32(xt[i].vdBlk);
	}
}

/*
 * Put the inode attributes and the first ADVFS_BMT_XTNTS map entries into
 * the primary mcell, and the head of the mcell chain if chain is given.
 * -ENODATA: the mcell has no BMTR_FS_STAT, so there is nothing to persist.
 */
static int advfs_primary_fill(struct inode *inode, advfs_mcell_t *mc,
    const struct advfs_cell_ref *chain)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	const advfs_mcell_rec_t *stat_hdr, *xhdr;
	advfs_fs_stat_t *fst;
	struct timespec64 ts;
	uint32_t usec;

	stat_hdr = advfs_mcell_find_rec(mc, ADVFS_BMTR_FS_STAT);
	if (!stat_hdr || stat_hdr->bCnt < sizeof(advfs_mcell_rec_t) +
	    sizeof(advfs_fs_stat_t))
		return -ENODATA;

	fst = (advfs_fs_stat_t *)((advfs_mcell_rec_t *)stat_hdr + 1);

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

	xhdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
	if (xhdr && xhdr->bCnt >=
	    sizeof(advfs_mcell_rec_t) + sizeof(advfs_extent_rec_t)) {
		advfs_extent_rec_t *xr = (advfs_extent_rec_t *)
		    ((advfs_mcell_rec_t *)xhdr + 1);
		advfs_kern_extent_t *xt = rcu_dereference_protected(ii->xt,
		    lockdep_is_held(&ii->xt_lock));
		uint32_t xi;

		xr->firstXtnt.xCnt = ADVFS_W16(
		    min_t(uint32_t, ii->xt_count, ADVFS_BMT_XTNTS));
		for (xi = 0; xi < ii->xt_count && xi < ADVFS_BMT_XTNTS; xi++) {
			xr->firstXtnt.bsXA[xi].bfPage =
			    ADVFS_W32(xt[xi].bfPage);
			xr->firstXtnt.bsXA[xi].vdBlk =
			    ADVFS_W32(xt[xi].vdBlk);
		}
		if (chain) {
			xr->chainVdIndex = ADVFS_W32(chain->vd);
			xr->chainMCId = chain->id;
		}
	} else if (chain) {
		return -EUCLEAN;
	}
	return 0;
}

/* What the map in memory needs beyond the mcell chain that is on disk */
struct advfs_xtra_plan {
	struct advfs_cell_ref	tail;	/* last mcell of the chain, if any */
	bool			rewrite; /* tail gets entries from pos on */
	uint32_t		pos;	/* first map entry not on disk as is */
	uint32_t		depth;	/* mcells in the chain */
};

/*
 * Compare the mcell chain with xt[0..count). The map only grows at its end,
 * so every mcell but the last one must hold what the map has; the last one
 * may hold less and is then rewritten. Mcells take as many entries as they
 * have on disk, which need not be ADVFS_BMT_XTRA_XTNTS.
 */
static int advfs_xtra_plan(struct inode *inode, const advfs_kern_extent_t *xt,
    uint32_t count, struct advfs_xtra_plan *plan)
{
	struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_cell_ref cur = { ii->xtra_vd, ii->xtra_mcid };
	advfs_bmt_page_t *bmt;
	int err = 0;

	memset(plan, 0, sizeof(*plan));
	plan->pos = min_t(uint32_t, count, ADVFS_BMT_XTNTS);
	if (!advfs_cell_set(&cur))
		return 0;

	bmt = kmalloc(sizeof(*bmt), GFP_NOFS);
	if (!bmt)
		return -ENOMEM;

	for (;;) {
		const advfs_mcell_t *mc;
		const advfs_xtra_xt_t *xtra;
		struct advfs_cell_ref next;
		uint32_t n, i;

		if (plan->depth++ >= ADVFS_MAX_CHAIN_DEPTH) {
			err = -EUCLEAN;
			break;
		}
		mc = advfs_xtra_read(sbi, &cur, bmt, &err);
		if (!mc)
			break;
		xtra = advfs_xtra_rec(mc, &n);
		if (!xtra || mc->tag.num != ii->tag.num) {
			err = -EUCLEAN;
			break;
		}
		next = advfs_xtra_next(mc, &cur);

		for (i = 0; i < n && plan->pos + i < count; i++) {
			if (ADVFS_R32(xtra->bsXA[i].bfPage) !=
			    xt[plan->pos + i].bfPage ||
			    ADVFS_R32(xtra->bsXA[i].vdBlk) !=
			    xt[plan->pos + i].vdBlk)
				break;
		}

		if (!advfs_cell_set(&next)) {
			plan->tail = cur;
			if (i == n && plan->pos + n == count) {
				plan->pos = count;
				break;
			}
			/* The rewrite takes the whole record area */
			if ((const uint8_t *)xtra != mc->bsMR0 +
			    sizeof(advfs_mcell_rec_t) ||
			    advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS) ||
			    advfs_mcell_find_rec(mc, ADVFS_BMTR_FS_STAT))
				err = -EOPNOTSUPP;
			plan->rewrite = true;
			break;
		}
		if (i < n) {
			err = -EUCLEAN;
			break;
		}
		plan->pos += n;
		cur = next;
	}

	kfree(bmt);
	return err;
}

/* Free the chain of BSR_XTRA_XTNTS mcells that starts at *from. On return
 * *from is the first mcell that is still allocated and worth a retry. */
static int advfs_xtra_free_chain(struct super_block *sb,
    struct advfs_cell_ref *from, advfs_tag_t tag)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol = advfs_vol1(sbi);	/* as advfs_mcell_free() */
	struct advfs_cell_ref cur = *from;
	advfs_bmt_page_t *bmt;
	uint32_t depth = 0;
	int err = 0;

	bmt = kmalloc(sizeof(*bmt), GFP_NOFS);
	if (!bmt)
		return -ENOMEM;

	while (!err && advfs_cell_set(&cur)) {
		struct advfs_ftx_handle handle;
		uint32_t n;

		err = advfs_ftx_start(sbi, FTX_NILH, &handle);
		if (err)
			break;

		/* A few mcells per transaction: each one can pin a page */
		for (n = 0; n < FTX_MAX_PINS / 2 && advfs_cell_set(&cur);
		    n++) {
			const advfs_mcell_t *mc;
			uint32_t cnt;
			int rerr = -EUCLEAN;

			/* Only free what belongs to this file */
			mc = depth++ < ADVFS_MAX_CHAIN_DEPTH &&
			    cur.vd == vol->vd_index ?
			    advfs_xtra_read(sbi, &cur, bmt, &rerr) : NULL;
			if (!mc || mc->tag.num != tag.num ||
			    mc->tag.seq != tag.seq ||
			    !advfs_xtra_rec(mc, &cnt)) {
				err = rerr;
				break;
			}

			err = advfs_mcell_free(sb, &handle, cur.id);
			if (err)
				break;
			cur = advfs_xtra_next(mc, &cur);
		}

		if (err && err != -EUCLEAN) {
			advfs_ftx_fail(sbi, &handle);
			break;
		}
		/* Mcells freed before an unusable one stay freed */
		if (advfs_ftx_done(sbi, &handle, FTA_FS_REMOVE_V1,
		    NULL, 0, NULL, 0)) {
			err = -EIO;
			break;
		}
		*from = cur;
	}
	kfree(bmt);

	/* No retry gets past a mcell that is not this file's */
	if (err == -EUCLEAN)
		memset(from, 0, sizeof(*from));
	return err;
}

/*
 * Free the BSR_XTRA_XTNTS mcells of a removed file whose tag was tag_num.
 * The primary mcell and the tag are gone by now, so a crash leaves mcells
 * without an owner for fsck and never a file whose chain names freed mcells.
 * What could not be freed stays in ii for the next call.
 */
void advfs_xtra_free(struct super_block *sb, struct advfs_inode_info *ii,
    uint32_t tag_num)
{
	struct advfs_cell_ref head = { ii->xtra_vd, ii->xtra_mcid };
	advfs_tag_t tag = ii->tag;
	int err;

	if (!advfs_cell_set(&head))
		return;

	tag.num = tag_num;
	err = advfs_xtra_free_chain(sb, &head, tag);
	ii->xtra_vd = head.vd;
	ii->xtra_mcid = head.id;

	if (err)
		pr_warn_ratelimited("tag %u: extent mcells not freed (%d)\n",
		    sb->s_id, tag_num, err);
}

/*
 * Allocate mcells for xt[0..count) and chain them, the last one first, so
 * that every new mcell names its successor when it is written. Nothing
 * points at the new chain yet: a crash or an error leaves the file as it
 * was. *head is the first mcell of what has been allocated so far.
 */
static int advfs_xtra_grow(struct inode *inode, const advfs_kern_extent_t *xt,
    uint32_t count, struct advfs_cell_ref *head)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	/* advfs_mcell_alloc_xtra() allocates on volume 1 */
	struct advfs_volume *vol = advfs_vol1(sbi);
	uint32_t k = DIV_ROUND_UP(count, ADVFS_BMT_XTRA_XTNTS);

	while (k--) {
		uint32_t start = k * ADVFS_BMT_XTRA_XTNTS;
		struct advfs_ftx_handle handle, child;
		struct buffer_head *bh;
		advfs_bmt_page_t *bmt;
		advfs_mcell_id_t mcid;
		advfs_mcell_t *mc;
		int err;

		err = advfs_ftx_start(sbi, FTX_NILH, &handle);
		if (err)
			return err;

		err = advfs_mcell_alloc_xtra(sb, &handle, ii->tag, &mcid);
		if (err)
			goto fail;

		err = -EIO;
		bh = advfs_ftx_pin_page(sbi, &handle, vol->bdev,
		    vol->bmt_blk + mcid.page);
		if (!bh)
			goto fail;
		bmt = advfs_ftx_pin_buf(&handle, bh);
		if (!bmt)
			goto fail;

		mc = &bmt->bsMCA[mcid.cell];
		advfs_xtra_fill(mc, xt + start, min_t(uint32_t,
		    count - start, ADVFS_BMT_XTRA_XTNTS));
		if (advfs_cell_set(head)) {
			mc->nextVdIndex = ADVFS_W16(head->vd);
			mc->nextMCId = head->id;
		}
		advfs_ftx_mark_dirty(&handle, bh);

		err = advfs_ftx_start(sbi, &handle, &child);
		if (!err)
			err = advfs_ftx_done_cell(sbi, &child, vol, mcid.page,
			    bmt, mcid.cell);
		if (err)
			goto fail;

		err = advfs_ftx_done(sbi, &handle, FTA_BS_BMT_PUT_REC_V1,
		    NULL, 0, NULL, 0);
		if (err)
			return err;

		head->vd = vol->vd_index;
		head->id = mcid;
		continue;
fail:
		advfs_ftx_fail(sbi, &handle);
		return err;
	}
	return 0;
}

/*
 * One transaction for everything that makes the inode on disk the inode in
 * memory: the attributes and first map entries in the primary mcell, the
 * new entries of the last chain mcell, and the link to the mcells that
 * advfs_xtra_grow() prepared. The size never gets ahead of the map.
 */
static int advfs_inode_commit(struct inode *inode,
    const struct advfs_xtra_plan *plan, const advfs_kern_extent_t *xt,
    uint32_t n, const struct advfs_cell_ref *grown)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	bool has_tail = advfs_cell_set(&plan->tail);
	struct advfs_ftx_handle handle, child;
	struct advfs_volume *vol;
	struct buffer_head *bh;
	advfs_bmt_page_t *bmt;
	int err;

	if (!advfs_cell_set(grown))
		grown = NULL;

	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		return err;

	err = -EUCLEAN;
	vol = advfs_extent_volume(sbi, ii->primary_vd);
	if (!vol || ii->primary_mcid.cell >= ADVFS_BSPG_CELLS ||
	    ii->primary_mcid.page >= vol->bmt_pg_count)
		goto fail;

	err = -EIO;
	bh = advfs_ftx_pin_page(sbi, &handle, vol->bdev,
	    vol->bmt_blk + ii->primary_mcid.page);
	if (!bh)
		goto fail;
	bmt = advfs_ftx_pin_buf(&handle, bh);
	if (WARN_ON_ONCE(!bmt))
		goto fail;

	err = advfs_primary_fill(inode, &bmt->bsMCA[ii->primary_mcid.cell],
	    has_tail ? NULL : grown);
	if (err)
		goto fail;
	advfs_ftx_mark_dirty(&handle, bh);

	err = advfs_ftx_start(sbi, &handle, &child);
	if (!err)
		err = advfs_ftx_done_cell(sbi, &child, vol,
		    ii->primary_mcid.page, bmt, ii->primary_mcid.cell);
	if (err)
		goto fail;

	if (has_tail && (plan->rewrite || grown)) {
		advfs_mcell_t *mc;
		uint32_t cnt;

		err = -EUCLEAN;
		vol = advfs_extent_volume(sbi, plan->tail.vd);
		if (!vol)
			goto fail;

		err = -EIO;
		bh = advfs_ftx_pin_page(sbi, &handle, vol->bdev,
		    vol->bmt_blk + plan->tail.id.page);
		if (!bh)
			goto fail;
		bmt = advfs_ftx_pin_buf(&handle, bh);
		if (!bmt)
			goto fail;

		/* The mcell is still this file's and still the last one */
		mc = &bmt->bsMCA[plan->tail.id.cell];
		if (mc->tag.num != ii->tag.num || !advfs_xtra_rec(mc, &cnt) ||
		    mc->nextMCId.page || mc->nextMCId.cell) {
			err = -EUCLEAN;
			goto fail;
		}
		if (plan->rewrite)
			advfs_xtra_fill(mc, xt, n);
		if (grown) {
			mc->nextVdIndex = ADVFS_W16(grown->vd);
			mc->nextMCId = grown->id;
		}
		advfs_ftx_mark_dirty(&handle, bh);

		err = advfs_ftx_start(sbi, &handle, &child);
		if (!err)
			err = advfs_ftx_done_cell(sbi, &child, vol,
			    plan->tail.id.page, bmt, plan->tail.id.cell);
		if (err)
			goto fail;
	}

	return advfs_ftx_done(sbi, &handle, FTA_BS_BMT_PUT_REC_V1,
	    NULL, 0, NULL, 0);

fail:
	advfs_ftx_fail(sbi, &handle);
	return err;
}

int advfs_write_inode(struct inode *inode, struct writeback_control *wbc)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_cell_ref grown = { 0 };
	struct advfs_xtra_plan plan;
	const advfs_kern_extent_t *xt;
	uint32_t count, n = 0, i;
	int err;

	/* C10 (ko): RO mount has io.write=NULL; VFS should not call
	 * write_inode, but guard defensively. */
	if (sb_rdonly(sb))
		return 0;

	/* Serializes with extent growth, with another write of this inode
	 * and with unlink, which frees the mcells this function writes. */
	mutex_lock(&ii->xt_lock);

	/* Freed by unlink: the mcells can be another file's by now */
	if (smp_load_acquire(&ii->tag.num) == 0) {
		mutex_unlock(&ii->xt_lock);
		return 0;
	}

	xt = rcu_dereference_protected(ii->xt, lockdep_is_held(&ii->xt_lock));
	count = xt ? ii->xt_count : 0;

	/* The map on disk has no volume per extent. An extent is read back
	 * as being on the volume of the mcell that lists it, and new chain
	 * mcells are only allocated on volume 1. */
	for (i = 0; i + 1 < count; i++) {
		if (xt[i].vdBlk == ADVFS_XTNT_TERM ||
		    xt[i].vdBlk == ADVFS_PERM_HOLE_START ||
		    xt[i].vdIndex == advfs_vol1(ADVFS_SB(sb))->vd_index)
			continue;
		pr_warn_ratelimited("tag %u: extent on volume %u is stored as volume %u, unreadable after remount\n",
		    sb->s_id, ii->tag.num, xt[i].vdIndex,
		    advfs_vol1(ADVFS_SB(sb))->vd_index);
		break;
	}

	err = advfs_xtra_plan(inode, xt, count, &plan);
	if (!err) {
		uint32_t pos = plan.pos;

		if (plan.rewrite) {
			n = min_t(uint32_t, count - pos, ADVFS_BMT_XTRA_XTNTS);
			pos += n;
		}
		if (plan.depth + DIV_ROUND_UP(count - pos,
		    ADVFS_BMT_XTRA_XTNTS) > ADVFS_MAX_CHAIN_DEPTH)
			err = -EFBIG;
		else
			err = advfs_xtra_grow(inode, xt + pos, count - pos,
			    &grown);
	}
	if (!err)
		err = advfs_inode_commit(inode, &plan, xt + plan.pos, n,
		    &grown);

	if (err) {
		/* Nothing names the new mcells */
		if (advfs_cell_set(&grown) &&
		    advfs_xtra_free_chain(sb, &grown, ii->tag))
			pr_warn_ratelimited("tag %u: unused extent mcells not freed\n",
			    sb->s_id, ii->tag.num);
		if (err == -ENODATA)
			err = 0;
	} else if (advfs_cell_set(&grown) && !advfs_cell_set(&plan.tail)) {
		ii->xtra_vd = grown.vd;
		ii->xtra_mcid = grown.id;
	}
	mutex_unlock(&ii->xt_lock);

	if (err)
		pr_err_ratelimited("tag %u: inode not written (%d)\n",
		    sb->s_id, ii->tag.num, err);
	return err;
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
	ii->xtra_vd = 0;
	ii->xtra_mcid.page = 0;
	ii->xtra_mcid.cell = 0;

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
		ii->xtra_vd = chain_vd;
		ii->xtra_mcid = xr->chainMCId;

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
			const advfs_xtra_xt_t *xtra;
			uint32_t xcnt;
			uint32_t new_cap, xi;
			advfs_kern_extent_t *new_xt;
			int crc;

			cbmt = kmalloc(sizeof(*cbmt), GFP_NOFS);
			if (!cbmt) {
				err = -ENOMEM;
				break;
			}

			/* Phase 4.2: route to the correct volume using
			 * chainVdIndex from the previous mcell. */
			{
				struct advfs_volume *cvol;

				cvol = advfs_extent_volume(sbi, chain_vd);
				if (!cvol) {
					kfree(cbmt);
					err = -EUCLEAN;
					break;
				}
				crc = advfs_bmt_read_page(&cvol->io,
				    cvol->bmt_blk + chain_pg, cbmt);
			}
			if (crc != ADVFS_E_OK) {
				kfree(cbmt);
				err = -EIO;
				break;
			}

			if (chain_cell >= ADVFS_BSPG_CELLS) {
				kfree(cbmt);
				err = -EUCLEAN;
				break;
			}

			/* A record that is shorter than its count is not
			 * loaded in part: the map would lack extents. */
			cmc = &cbmt->bsMCA[chain_cell];
			xtra = advfs_xtra_rec(cmc, &xcnt);
			if (!xtra) {
				kfree(cbmt);
				err = -EUCLEAN;
				break;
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
				err = -ENOMEM;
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

		/* A map that is not complete must not be used: the next
		 * write of the inode would store it as the whole map. */
		if (!err && (chain_pg != 0 || chain_cell != 0))
			err = -EUCLEAN;
		if (err) {
			advfs_corrupt(sb,
			    "tag %u: extent mcell chain unreadable (%d)\n",
			    ii->tag.num, err);
			return err;
		}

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
