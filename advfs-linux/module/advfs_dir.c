// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_dir.c -- directory operations for the advfs kernel module.
 *
 * Implements lookup and readdir (iterate_shared) using the inline
 * directory iterators from ods_dir.h and the cached extent array
 * from advfs_inode_info.
 *
 * Phase 1 Step 1.4.
 */

#include "advfs_internal.h"

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

/*
 * Read one directory page given the directory's cached extent map.
 * Returns 0 on success, -errno on failure.
 */
static int advfs_read_dir_page(struct inode *dir, uint32_t page_idx,
    void *buf)
{
	struct advfs_inode_info *ii = ADVFS_I(dir);
	struct advfs_sb_info *sbi = ADVFS_SB(dir->i_sb);
	advfs_kern_extent_t *kxt;
	struct advfs_volume *vol;

	rcu_read_lock();
	kxt = advfs_kern_extent_lookup(rcu_dereference(ii->xt),
	    READ_ONCE(ii->xt_count), page_idx);
	if (!kxt) {
		rcu_read_unlock();
		return -EIO;
	}

	vol = advfs_extent_volume(sbi, kxt->vdIndex);
	if (!vol) {
		rcu_read_unlock();
		return -EUCLEAN;
	}

	/* Capture fields before rcu_read_unlock — kxt points into the
	 * RCU-protected extent array which can be freed after unlock.
	 * vol comes from stable sbi->vols[] and remains valid. */
	{
		uint32_t vdblk = kxt->vdBlk;

		rcu_read_unlock();

		if (vol->io.read(vol->io.ctx,
		    (uint64_t)vdblk * ADVFS_PGSZ, buf, ADVFS_PGSZ) != ADVFS_E_OK)
			return -EIO;
	}

	return 0;
}

/*
 * Total directory pages from the cached extent array.
 * The terminator entry's bfPage gives the page count.
 */
static uint32_t advfs_dir_page_count(struct advfs_inode_info *ii)
{
	advfs_kern_extent_t *xt;
	uint32_t cnt;

	rcu_read_lock();
	xt = rcu_dereference(ii->xt);
	cnt = READ_ONCE(ii->xt_count);
	if (xt && cnt >= 2) {
		uint32_t pages = xt[cnt - 1].bfPage;
		rcu_read_unlock();
		return pages;
	}
	rcu_read_unlock();
	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_lookup                                                       */
/* ------------------------------------------------------------------ */

static struct dentry *advfs_lookup(struct inode *dir, struct dentry *dentry,
    unsigned int flags)
{
	struct super_block *sb = dir->i_sb;
	struct advfs_inode_info *dii = ADVFS_I(dir);
	uint32_t npages = advfs_dir_page_count(dii);
	uint8_t *page_buf;
	uint32_t pg;

	page_buf = kmalloc(ADVFS_PGSZ, GFP_NOFS);
	if (!page_buf)
		return ERR_PTR(-ENOMEM);

	for (pg = 0; pg < npages && pg < ADVFS_MAX_CHAIN_DEPTH; pg++) {
		advfs_dir_iter_t it;
		const advfs_dir_entry_t *e;
		int err;

		err = advfs_read_dir_page(dir, pg, page_buf);
		if (err) {
			advfs_warn(sb, "dir page %u read failed for ino %llu\n",
			    pg, (unsigned long long)dir->i_ino);
			continue;
		}

		advfs_dir_iter_init(&it, page_buf);
		while ((e = advfs_dir_iter_next(&it)) != NULL) {
			const advfs_tag_t *ftag;
			advfs_tag_t tag;
			struct inode *inode;

			if (ADVFS_R32(e->tag_num) == 0)
				continue;
			if (ADVFS_R16(e->namecount) != dentry->d_name.len)
				continue;
			if (memcmp(e->name, dentry->d_name.name,
			    ADVFS_R16(e->namecount)))
				continue;

			/* Match found */
			if (ADVFS_R16(e->size) < ADVFS_DIR_ENTRY_MIN_ACTIVE) {
				kfree(page_buf);
				return ERR_PTR(-EUCLEAN);
			}
			ftag = advfs_dir_entry_tag(e);
			tag.num = ADVFS_R32(ftag->num);
			tag.seq = ADVFS_R32(ftag->seq);

			kfree(page_buf);
			inode = advfs_iget(sb, tag);
			return d_splice_alias(inode, dentry);
		}
	}

	kfree(page_buf);
	return d_splice_alias(NULL, dentry);
}

/* ------------------------------------------------------------------ */
/* advfs_readdir                                                      */
/* ------------------------------------------------------------------ */

static int advfs_readdir(struct file *file, struct dir_context *ctx)
{
	struct inode *dir = file_inode(file);
	struct advfs_inode_info *dii = ADVFS_I(dir);
	uint32_t npages = advfs_dir_page_count(dii);
	uint32_t start_page, start_off;
	uint8_t *page_buf;
	uint32_t pg;

	if (!dir_emit_dots(file, ctx))
		return 0;

	/*
	 * Position encoding: ctx->pos 0 and 1 are used by dir_emit_dots.
	 * From pos >= 2, we encode: pos = 2 + page_idx * ADVFS_DIR_USABLE_SZ + byte_offset
	 */
	if (ctx->pos < 2)
		ctx->pos = 2;

	start_page = (ctx->pos - 2) / ADVFS_DIR_USABLE_SZ;
	start_off  = (ctx->pos - 2) % ADVFS_DIR_USABLE_SZ;

	page_buf = kmalloc(ADVFS_PGSZ, GFP_NOFS);
	if (!page_buf)
		return -ENOMEM;

	for (pg = start_page; pg < npages && pg < ADVFS_MAX_CHAIN_DEPTH; pg++) {
		advfs_dir_iter_t it;
		const advfs_dir_entry_t *e;
		int err;

		err = advfs_read_dir_page(dir, pg, page_buf);
		if (err) {
			kfree(page_buf);
			return err;
		}

		advfs_dir_iter_init(&it, page_buf);
		while ((e = advfs_dir_iter_next(&it)) != NULL) {
			uint32_t entry_off = it.offset - ADVFS_R16(e->size);
			loff_t entry_pos;

			if (ADVFS_R32(e->tag_num) == 0)
				continue;

			/* Skip . and .. — already emitted by dir_emit_dots */
			if (ADVFS_R16(e->namecount) == 1 && e->name[0] == '.')
				continue;
			if (ADVFS_R16(e->namecount) == 2 &&
			    e->name[0] == '.' && e->name[1] == '.')
				continue;

			entry_pos = 2 + (loff_t)pg * ADVFS_DIR_USABLE_SZ +
			    entry_off;
			if (entry_pos < ctx->pos)
				continue;

			if (!dir_emit(ctx, e->name, ADVFS_R16(e->namecount),
			    ADVFS_R32(e->tag_num), DT_UNKNOWN)) {
				kfree(page_buf);
				return 0;
			}
			ctx->pos = entry_pos + 1;
		}
	}

	/* Mark end of directory */
	ctx->pos = 2 + (loff_t)npages * ADVFS_DIR_USABLE_SZ;
	kfree(page_buf);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Tag directory alloc/free                                           */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* FTA_BS_TAG_WRITE_V1 agent callbacks (Phase 3.1g)                  */
/* ------------------------------------------------------------------ */

int fta_tag_write_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_tag_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_tdir_pg_t *tdir;
	int rc;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;
	if (r->slot >= ADVFS_TD_TAGS_PG)
		return 0;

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

	tdir->tMapA[r->slot] = r->new_val;

	/* C8 fix: NULL guard for RO mount with dirty log */
	if (!advfs_tagdir_vol(sbi)->io.write) {
		kfree(tdir);
		return -EROFS;
	}
	if (advfs_tagdir_vol(sbi)->io.write(advfs_tagdir_vol(sbi)->io.ctx,
	    (uint64_t)sbi->tagdir_blk * ADVFS_PGSZ,
	    tdir, sizeof(*tdir)) != ADVFS_E_OK) {
		kfree(tdir);
		return -EIO;
	}
	kfree(tdir);
	return 0;
}

int fta_tag_write_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_tag_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_tdir_pg_t *tdir;
	int rc;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;
	if (r->slot >= ADVFS_TD_TAGS_PG)
		return 0;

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

	tdir->tMapA[r->slot] = r->old_val;

	/* C8 fix: NULL guard for RO mount with dirty log */
	if (!advfs_tagdir_vol(sbi)->io.write) {
		kfree(tdir);
		return -EROFS;
	}
	if (advfs_tagdir_vol(sbi)->io.write(advfs_tagdir_vol(sbi)->io.ctx,
	    (uint64_t)sbi->tagdir_blk * ADVFS_PGSZ,
	    tdir, sizeof(*tdir)) != ADVFS_E_OK) {
		kfree(tdir);
		return -EIO;
	}
	kfree(tdir);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Tag directory alloc/free (Phase 3.1g: FTX pin_page)               */
/* ------------------------------------------------------------------ */

int advfs_tag_alloc(struct super_block *sb,
    struct advfs_ftx_handle *parent, advfs_tag_t *tag_out)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle handle;
	struct buffer_head *bh;
	advfs_tdir_pg_t *tdir;
	struct ftx_tag_rec redo, undo;
	uint32_t slot;
	int err;

	err = advfs_ftx_start(sbi, parent ? parent : FTX_NILH, &handle);
	if (err)
		return err;

	mutex_lock(&sbi->tagdir_lock);

	bh = advfs_ftx_pin_page(sbi, &handle,
	    advfs_tagdir_vol(sbi)->bdev, sbi->tagdir_blk);
	if (!bh) {
		mutex_unlock(&sbi->tagdir_lock);
		advfs_ftx_fail(sbi, &handle);
		return -EIO;
	}

	tdir = (advfs_tdir_pg_t *)advfs_ftx_pin_buf(&handle, bh);
	if (WARN_ON_ONCE(!tdir)) {
		mutex_unlock(&sbi->tagdir_lock);
		advfs_ftx_fail(sbi, &handle);
		return -EIO;
	}

	/* Follow free list from anchor slot 0 */
	slot = tdir->tMapA[0].u.anchor.freeListHead;
	if (slot == 0 || slot >= ADVFS_TD_TAGS_PG) {
		mutex_unlock(&sbi->tagdir_lock);
		advfs_ftx_fail(sbi, &handle);
		return -ENOSPC;
	}

	/* Build undo record (old slot state) */
	memset(&undo, 0, sizeof(undo));
	undo.version = 1;
	undo.slot = slot;
	undo.old_val = tdir->tMapA[slot];

	/* Allocate: mark in-use, advance free list */
	{
		uint16_t seq = tdir->tMapA[slot].u.free_slot.seqNo;
		uint32_t next_free = tdir->tMapA[slot].u.free_slot.nextFreeMap;

		seq = (seq + 1) | ADVFS_TD_IN_USE;
		tdir->tMapA[slot].u.inuse.seqNo = seq;
		tdir->tMapA[slot].u.inuse.vdIndex = 1;
		tdir->tMapA[slot].u.inuse.bfMCId.page = 0;
		tdir->tMapA[slot].u.inuse.bfMCId.cell = 0;

		tdir->tMapA[0].u.anchor.freeListHead = next_free;
		tdir->tpPgHdr.numAllocTMaps++;

		tag_out->num = slot;
		tag_out->seq = seq;
	}

	/* Build redo record (new slot state) */
	memset(&redo, 0, sizeof(redo));
	redo.version = 1;
	redo.slot = slot;
	redo.new_val = tdir->tMapA[slot];

	advfs_ftx_mark_dirty(&handle, bh);

	/* Release tagdir_lock BEFORE ftx_done (lock ordering: level 5 → 4) */
	mutex_unlock(&sbi->tagdir_lock);

	return advfs_ftx_done(sbi, &handle, FTA_BS_TAG_WRITE_V1,
	    &redo, sizeof(redo), &undo, sizeof(undo));
}

int advfs_tag_free(struct super_block *sb,
    struct advfs_ftx_handle *parent, advfs_tag_t *tag)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle handle;
	struct buffer_head *bh;
	advfs_tdir_pg_t *tdir;
	struct ftx_tag_rec redo, undo;
	uint32_t slot = tag->num;
	int err;

	if (slot >= ADVFS_TD_TAGS_PG)
		return -EINVAL;

	err = advfs_ftx_start(sbi, parent ? parent : FTX_NILH, &handle);
	if (err)
		return err;

	mutex_lock(&sbi->tagdir_lock);

	bh = advfs_ftx_pin_page(sbi, &handle,
	    advfs_tagdir_vol(sbi)->bdev, sbi->tagdir_blk);
	if (!bh) {
		mutex_unlock(&sbi->tagdir_lock);
		advfs_ftx_fail(sbi, &handle);
		return -EIO;
	}

	tdir = (advfs_tdir_pg_t *)advfs_ftx_pin_buf(&handle, bh);
	if (!tdir) {
		mutex_unlock(&sbi->tagdir_lock);
		advfs_ftx_fail(sbi, &handle);
		return -EIO;
	}

	/* Guard: if slot is not IN_USE, skip the free to prevent
	 * double-free creating a free-list cycle (C6: exploitable
	 * via crafted image). */
	if (!(tdir->tMapA[slot].u.inuse.seqNo & ADVFS_TD_IN_USE)) {
		mutex_unlock(&sbi->tagdir_lock);
		advfs_ftx_fail(sbi, &handle);
		return 0;	/* already free — idempotent */
	}

	/* Build undo record (old slot state) */
	memset(&undo, 0, sizeof(undo));
	undo.version = 1;
	undo.slot = slot;
	undo.old_val = tdir->tMapA[slot];

	/* Clear IN_USE, reinsert into free list */
	tdir->tMapA[slot].u.free_slot.seqNo =
	    tdir->tMapA[slot].u.inuse.seqNo & ~ADVFS_TD_IN_USE;
	tdir->tMapA[slot].u.free_slot.nextFreeMap =
	    tdir->tMapA[0].u.anchor.freeListHead;
	tdir->tMapA[0].u.anchor.freeListHead = slot;
	if (tdir->tpPgHdr.numAllocTMaps > 0)
		tdir->tpPgHdr.numAllocTMaps--;

	/* Build redo record (new slot state) */
	memset(&redo, 0, sizeof(redo));
	redo.version = 1;
	redo.slot = slot;
	redo.new_val = tdir->tMapA[slot];

	advfs_ftx_mark_dirty(&handle, bh);

	/* Release tagdir_lock BEFORE ftx_done */
	mutex_unlock(&sbi->tagdir_lock);

	return advfs_ftx_done(sbi, &handle, FTA_BS_TAG_WRITE_V1,
	    &redo, sizeof(redo), &undo, sizeof(undo));
}

/* ------------------------------------------------------------------ */
/* FTA_BS_BMT_ALLOC_MCELL_V1 agent callbacks (Phase 3.1d)            */
/* ------------------------------------------------------------------ */

int fta_bmt_alloc_mcell_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	/* Redo: the cell allocation already happened in-place via pin_page.
	 * The BMT page on disk may or may not reflect it (crash timing).
	 * Since we don't store the full cell contents in the redo record
	 * (only free-list metadata), redo is a no-op for the cell contents.
	 * The free-list state is embedded in the page written by ftx_done.
	 * If the page reached disk, redo is unnecessary. If not, we can't
	 * reconstruct the cell from just the mcell_rec. Acceptable: the
	 * cell init will be re-done by the next create operation. */
	return 0;
}

/*
 * Helper: read a BMT page via io.read with NULL-write defense.
 * Used by all BMT recovery callbacks.
 */
static int
bmt_recovery_read(struct advfs_sb_info *sbi, uint32_t bmt_page,
    advfs_bmt_page_t *bmt)
{
	struct advfs_volume *vol = advfs_vol1(sbi);

	return vol->io.read(vol->io.ctx,
	    (uint64_t)(vol->bmt_blk + bmt_page) * ADVFS_PGSZ,
	    bmt, sizeof(*bmt)) == ADVFS_E_OK ? 0 : -EIO;
}

static int
bmt_recovery_write(struct advfs_sb_info *sbi, uint32_t bmt_page,
    advfs_bmt_page_t *bmt)
{
	struct advfs_volume *vol = advfs_vol1(sbi);

	if (!vol->io.write)
		return -EROFS;
	return vol->io.write(vol->io.ctx,
	    (uint64_t)(vol->bmt_blk + bmt_page) * ADVFS_PGSZ,
	    bmt, sizeof(*bmt)) == ADVFS_E_OK ? 0 : -EIO;
}

int fta_bmt_alloc_mcell_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_mcell_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_bmt_page_t *bmt;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	/* Undo: restore BMT free list to pre-alloc state */
	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;

	err = bmt_recovery_read(sbi, r->bmt_page, bmt);
	if (err) {
		kfree(bmt);
		return err;
	}

	/* Restore free list head and count.
	 * Use prev_free_page (not bmt_page) for correct cross-page
	 * free list restoration (review C13). */
	bmt->nextfreeMCId.cell = r->prev_free_cell;
	bmt->nextfreeMCId.page = r->prev_free_page;
	bmt->freeMcellCnt = r->prev_free_count;

	err = bmt_recovery_write(sbi, r->bmt_page, bmt);
	kfree(bmt);
	return err;
}

/*
 * FTA_BS_BMT_FREE_MCELL_V1 redo/undo — real callbacks for mcell_free.
 *
 * C2 fix: mcell_free previously reused the alloc agent whose redo was a
 * no-op. If the system crashed after log commit but before buffer
 * writeback, the free was permanently lost (leaked mcell). This redo
 * callback re-executes the free-list push from the record.
 */
int fta_bmt_free_mcell_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_mcell_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;
	if (r->cell >= ADVFS_BSPG_CELLS)
		return -EUCLEAN;

	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;

	err = bmt_recovery_read(sbi, r->bmt_page, bmt);
	if (err) {
		kfree(bmt);
		return err;
	}

	/* Idempotency (review R5 fix): check free-list-head rather than
	 * tag content.  The old check (tag.num == 0) relied on an implicit
	 * invariant that tag 0 is always the anchor; this check directly
	 * tests whether this cell is already the free-list head with the
	 * expected incremented count — semantically cleaner and robust
	 * against future refactors of tag semantics. */
	mc = &bmt->bsMCA[r->cell];
	if (bmt->nextfreeMCId.cell == r->cell &&
	    bmt->nextfreeMCId.page == r->bmt_page &&
	    bmt->freeMcellCnt > r->prev_free_count) {
		kfree(bmt);
		return 0;
	}

	/* Re-execute the free-list push */
	mc->nextMCId.cell = r->prev_free_cell;
	mc->nextMCId.page = r->prev_free_page;
	bmt->nextfreeMCId.cell = r->cell;
	bmt->nextfreeMCId.page = r->bmt_page;
	bmt->freeMcellCnt = r->prev_free_count + 1;

	/* Clear cell metadata */
	memset(&mc->tag, 0, sizeof(mc->tag));
	memset(&mc->bfSetTag, 0, sizeof(mc->bfSetTag));
	memset(mc->bsMR0, 0, ADVFS_BSC_R_SZ);

	err = bmt_recovery_write(sbi, r->bmt_page, bmt);
	kfree(bmt);
	return err;
}

int fta_bmt_free_mcell_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_mcell_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_bmt_page_t *bmt;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	/* Undo free = restore free list to pre-free state.
	 * We cannot restore the cell contents (they were cleared),
	 * but that's acceptable: the undo path only runs during
	 * ftx_fail (before log commit), so the cell contents are
	 * still in the pinned buffer_head. */
	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;

	err = bmt_recovery_read(sbi, r->bmt_page, bmt);
	if (err) {
		kfree(bmt);
		return err;
	}

	bmt->nextfreeMCId.cell = r->prev_free_cell;
	bmt->nextfreeMCId.page = r->prev_free_page;
	bmt->freeMcellCnt = r->prev_free_count;

	err = bmt_recovery_write(sbi, r->bmt_page, bmt);
	kfree(bmt);
	return err;
}

/* ------------------------------------------------------------------ */
/* BMT mcell alloc (Phase 3.1d: FTX pin_page, no Phase 2 journal)    */
/* ------------------------------------------------------------------ */

int advfs_mcell_alloc(struct super_block *sb,
    struct advfs_ftx_handle *parent,
    advfs_tag_t tag, advfs_mcell_id_t *mcid_out)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_bmt_page_t *scan_buf;
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	advfs_mcell_id_t mcid;
	struct advfs_ftx_handle handle;
	struct buffer_head *bh;
	struct ftx_mcell_rec redo, undo;
	uint32_t bmt_pg_idx = 0;
	uint32_t old_free_cell, old_free_count, old_free_page;
	int rc, err;

	/* R2-1 fix (review): ftx_start BEFORE bmt_alloc_lock.
	 * ftx_start(root) briefly acquires ftx_lock(3) for slot alloc.
	 * bmt_alloc_lock is level 5. Ordering: ftx_lock(3) → released →
	 * bmt_alloc_lock(5) → released → log_lock(4) in ftx_done. Clean. */
	err = advfs_ftx_start(sbi, parent ? parent : FTX_NILH, &handle);
	if (err)
		return err;

	/* Phase 1: scan BMT pages via io.read to find one with free cells.
	 * Read-only scan — no modification, just locating the target. */
	scan_buf = kmalloc(sizeof(*scan_buf), GFP_NOFS);
	if (!scan_buf) {
		advfs_ftx_fail(sbi, &handle);
		return -ENOMEM;
	}

	mutex_lock(&advfs_vol1(sbi)->bmt_alloc_lock);

	{
		bool found = false;
		/* C5 (ko, sr): use actual BMT page count, not hardcoded 128.
		 * TODO (C4, review): follow nextFreePg chain instead of linear
		 * scan — the chain mkfs builds is currently dead metadata. */
		uint32_t bmt_limit = advfs_vol1(sbi)->bmt_pg_count;

		for (bmt_pg_idx = 0; bmt_pg_idx < bmt_limit; bmt_pg_idx++) {
			rc = advfs_bmt_read_page(&advfs_vol1(sbi)->io,
			    advfs_vol1(sbi)->bmt_blk + bmt_pg_idx, scan_buf);
			if (rc != ADVFS_E_OK)
				continue;  /* transient I/O error — try next */
			if (scan_buf->freeMcellCnt > 0) {
				found = true;
				break;
			}
		}
		if (!found) {
			mutex_unlock(&advfs_vol1(sbi)->bmt_alloc_lock);
			kfree(scan_buf);
			advfs_ftx_fail(sbi, &handle);
			return -ENOSPC;
		}
	}
	kfree(scan_buf);

	/* Phase 2: pin the target BMT page (FTX already started) */

	bh = advfs_ftx_pin_page(sbi, &handle,
	    advfs_vol1(sbi)->bdev,
	    advfs_vol1(sbi)->bmt_blk + bmt_pg_idx);
	if (!bh) {
		advfs_ftx_fail(sbi, &handle);
		mutex_unlock(&advfs_vol1(sbi)->bmt_alloc_lock);
		return -EIO;
	}

	/* Re-read state from pinned buffer (defense-in-depth:
	 * another thread could have consumed cells between scan and pin) */
	bmt = (advfs_bmt_page_t *)advfs_ftx_pin_buf(&handle, bh);
	if (!bmt) {
		advfs_ftx_fail(sbi, &handle);
		mutex_unlock(&advfs_vol1(sbi)->bmt_alloc_lock);
		return -EIO;
	}
	if (bmt->freeMcellCnt == 0) {
		advfs_ftx_fail(sbi, &handle);
		mutex_unlock(&advfs_vol1(sbi)->bmt_alloc_lock);
		return -ENOSPC;
	}

	/* Take next free cell */
	mcid = bmt->nextfreeMCId;
	if (mcid.cell >= ADVFS_BSPG_CELLS) {
		advfs_ftx_fail(sbi, &handle);
		mutex_unlock(&advfs_vol1(sbi)->bmt_alloc_lock);
		return -EUCLEAN;
	}

	/* Save old state for undo record (C13: store page for cross-page
	 * free list undo — review). */
	old_free_cell = mcid.cell;
	old_free_page = mcid.page;
	old_free_count = bmt->freeMcellCnt;

	mc = &bmt->bsMCA[mcid.cell];

	/* Advance free list */
	bmt->nextfreeMCId = mc->nextMCId;
	bmt->freeMcellCnt--;

	/* Initialize the cell in-place in pinned buffer */
	memset(mc, 0, sizeof(*mc));
	mc->tag = tag;
	mc->bfSetTag.num = 1;
	mc->bfSetTag.seq = (uint32_t)(ADVFS_TD_IN_USE | 1U);
	mc->nextVdIndex = 0;
	mc->nextMCId.cell = 0;
	mc->nextMCId.page = 0;

	/* Write BSR_XTNTS (empty) + BMTR_FS_STAT into the cell's record area */
	{
		uint8_t *p = mc->bsMR0;
		advfs_mcell_rec_t hdr;
		advfs_extent_rec_t *xr;
		advfs_fs_stat_t *fst;

		/* BSR_XTNTS */
		hdr.bCnt = sizeof(advfs_mcell_rec_t) + sizeof(advfs_extent_rec_t);
		hdr.type = ADVFS_BSR_XTNTS;
		hdr.version = 0;
		memcpy(p, &hdr, sizeof(hdr));
		xr = (advfs_extent_rec_t *)(p + sizeof(hdr));
		memset(xr, 0, sizeof(*xr));
		xr->type = ADVFS_BSXMT_APPEND;
		xr->blksPerPage = ADVFS_PGSZ_IN_BLKS;
		xr->firstXtnt.mcellCnt = 1;
		xr->firstXtnt.xCnt = 1;
		xr->firstXtnt.bsXA[0].bfPage = 0;
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_XTNT_TERM;
		p += ((size_t)hdr.bCnt + 3U) & ~3U;

		/* BMTR_FS_STAT */
		hdr.bCnt = sizeof(advfs_mcell_rec_t) + sizeof(advfs_fs_stat_t);
		hdr.type = ADVFS_BMTR_FS_STAT;
		hdr.version = 0;
		memcpy(p, &hdr, sizeof(hdr));
		fst = (advfs_fs_stat_t *)(p + sizeof(hdr));
		memset(fst, 0, sizeof(*fst));
		p += ((size_t)hdr.bCnt + 3U) & ~3U;

		/* NIL terminator */
		memset(p, 0, sizeof(advfs_mcell_rec_t));
	}

	/* Build redo/undo records */
	memset(&redo, 0, sizeof(redo));
	redo.version = 1;
	redo.bmt_page = bmt_pg_idx;
	redo.cell = mcid.cell;
	redo.prev_free_cell = old_free_cell;
	redo.prev_free_count = old_free_count;
	redo.prev_free_page = old_free_page;
	undo = redo;

	advfs_ftx_mark_dirty(&handle, bh);

	/* B2 fix (review): release bmt_alloc_lock BEFORE ftx_done.
	 * bmt_alloc_lock is level 5; ftx_done acquires log_lock (level 4).
	 * Holding 5 across 4 is a lock ordering violation.
	 * The pinned buffer modifications are in-memory only until ftx_done
	 * commits them. Another thread cannot see the modified page because
	 * pin_page holds the buffer_head ref. */
	mutex_unlock(&advfs_vol1(sbi)->bmt_alloc_lock);

	err = advfs_ftx_done(sbi, &handle, FTA_BS_BMT_ALLOC_MCELL_V1,
	    &redo, sizeof(redo), &undo, sizeof(undo));
	if (err)
		return err;

	/* Update tag dir bfMCId to point to this mcell (FTX pin_page) */
	{
		struct advfs_ftx_handle td_handle;
		struct buffer_head *td_bh;

		err = advfs_ftx_start(sbi,
		    parent ? parent : FTX_NILH, &td_handle);
		if (!err) {
			mutex_lock(&sbi->tagdir_lock);
			td_bh = advfs_ftx_pin_page(sbi, &td_handle,
			    advfs_tagdir_vol(sbi)->bdev,
			    sbi->tagdir_blk);
			if (td_bh) {
				advfs_tdir_pg_t *tdir =
				    (advfs_tdir_pg_t *)advfs_ftx_pin_buf(
				    &td_handle, td_bh);

				if (WARN_ON_ONCE(!tdir))
					td_bh = NULL; /* trigger fail path */
				else if (tag.num < ADVFS_TD_TAGS_PG) {
					mcid.page = bmt_pg_idx;
					tdir->tMapA[tag.num].u.inuse.bfMCId =
					    mcid;
					advfs_ftx_mark_dirty(&td_handle,
					    td_bh);
				}
			}
			mutex_unlock(&sbi->tagdir_lock);
			if (td_bh)
				advfs_ftx_done(sbi, &td_handle,
				    FTA_BS_TAG_WRITE_V1,
				    NULL, 0, NULL, 0);
			else
				advfs_ftx_fail(sbi, &td_handle);
		}
	}

	mcid.page = bmt_pg_idx;
	*mcid_out = mcid;
	return 0;
}

/* ------------------------------------------------------------------ */
/* BMT mcell free (returns mcell to BMT free list on unlink)          */
/* ------------------------------------------------------------------ */

int advfs_mcell_free(struct super_block *sb,
    struct advfs_ftx_handle *parent, advfs_mcell_id_t mcid)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle handle;
	struct buffer_head *bh;
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	struct ftx_mcell_rec redo, undo;
	uint32_t old_free_cell, old_free_count, old_free_page;
	int err;

	if (mcid.cell >= ADVFS_BSPG_CELLS)
		return -EINVAL;

	/* C11: bounds-check page index before pinning (ske, dv, sr) */
	if (mcid.page >= advfs_vol1(sbi)->bmt_pg_count) {
		pr_warn("mcell_free: page %u >= bmt_pg_count %u\n",
		    sb->s_id, mcid.page, advfs_vol1(sbi)->bmt_pg_count);
		return -EUCLEAN;
	}

	err = advfs_ftx_start(sbi, parent ? parent : FTX_NILH, &handle);
	if (err)
		return err;

	mutex_lock(&advfs_vol1(sbi)->bmt_alloc_lock);

	bh = advfs_ftx_pin_page(sbi, &handle,
	    advfs_vol1(sbi)->bdev,
	    advfs_vol1(sbi)->bmt_blk + mcid.page);
	if (!bh) {
		mutex_unlock(&advfs_vol1(sbi)->bmt_alloc_lock);
		advfs_ftx_fail(sbi, &handle);
		return -EIO;
	}

	bmt = (advfs_bmt_page_t *)advfs_ftx_pin_buf(&handle, bh);
	if (!bmt) {
		mutex_unlock(&advfs_vol1(sbi)->bmt_alloc_lock);
		advfs_ftx_fail(sbi, &handle);
		return -EIO;
	}

	/* Save old state for undo (including page for cross-page lists) */
	old_free_cell = bmt->nextfreeMCId.cell;
	old_free_page = bmt->nextfreeMCId.page;
	old_free_count = bmt->freeMcellCnt;

	mc = &bmt->bsMCA[mcid.cell];

	/* Push cell onto free list head */
	mc->nextMCId = bmt->nextfreeMCId;
	bmt->nextfreeMCId = mcid;
	bmt->freeMcellCnt++;

	/* Clear cell contents — tag, bfSetTag, and full record area.
	 * Clearing bsMR0 prevents stale records from appearing in
	 * advfsdb/fsck or being misinterpreted on realloc (C18: dv). */
	memset(&mc->tag, 0, sizeof(mc->tag));
	memset(&mc->bfSetTag, 0, sizeof(mc->bfSetTag));
	memset(mc->bsMR0, 0, ADVFS_BSC_R_SZ);

	/* Build redo/undo records with proper free agent (C2 fix) */
	memset(&redo, 0, sizeof(redo));
	redo.version = 1;
	redo.bmt_page = mcid.page;
	redo.cell = mcid.cell;
	redo.prev_free_cell = old_free_cell;
	redo.prev_free_count = old_free_count;
	redo.prev_free_page = old_free_page;
	undo = redo;

	advfs_ftx_mark_dirty(&handle, bh);

	mutex_unlock(&advfs_vol1(sbi)->bmt_alloc_lock);

	return advfs_ftx_done(sbi, &handle, FTA_BS_BMT_FREE_MCELL_V1,
	    &redo, sizeof(redo), &undo, sizeof(undo));
}

/* ------------------------------------------------------------------ */
/* Directory entry add/remove                                         */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* FTA_FS_INSERT/REMOVE agent callbacks (Phase 3.1g stubs)           */
/* ------------------------------------------------------------------ */

/*
 * Dir entry recovery helper: read a dir page by looking up the parent
 * directory's extent map from tag dir → mcell → BSR_XTNTS.
 */
static int
dir_recovery_read_page(struct advfs_sb_info *sbi, uint32_t dir_tag,
    uint32_t page_idx, void *buf)
{
	advfs_tdir_pg_t *tdir;
	advfs_bmt_page_t *bmt;
	advfs_mcell_id_t mcid;
	const advfs_mcell_rec_t *xhdr;
	const advfs_extent_rec_t *xxr;
	uint32_t vdblk;
	int rc;

	/* Step 1: tag dir → mcell location */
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
	if (dir_tag >= ADVFS_TD_TAGS_PG) {
		kfree(tdir);
		return -EINVAL;
	}
	mcid = tdir->tMapA[dir_tag].u.inuse.bfMCId;
	kfree(tdir);

	/* Step 2: mcell → BSR_XTNTS → vdblk for page_idx */
	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;
	rc = advfs_bmt_read_page(&advfs_vol1(sbi)->io,
	    advfs_vol1(sbi)->bmt_blk + mcid.page, bmt);
	if (rc != ADVFS_E_OK) {
		kfree(bmt);
		return -EIO;
	}
	xhdr = advfs_mcell_find_rec(&bmt->bsMCA[mcid.cell],
	    ADVFS_BSR_XTNTS);
	if (!xhdr) {
		kfree(bmt);
		return -EUCLEAN;
	}
	xxr = (const advfs_extent_rec_t *)(xhdr + 1);
	vdblk = advfs_extent_lookup(
	    (const advfs_extent_t *)xxr->firstXtnt.bsXA,
	    ADVFS_R16(xxr->firstXtnt.xCnt), page_idx);
	kfree(bmt);

	if (vdblk == ADVFS_XTNT_TERM || vdblk == ADVFS_PERM_HOLE_START)
		return -EUCLEAN;

	/* Step 3: read the dir page */
	rc = advfs_vol1(sbi)->io.read(advfs_vol1(sbi)->io.ctx,
	    (uint64_t)vdblk * ADVFS_PGSZ, buf, ADVFS_PGSZ);
	return rc == ADVFS_E_OK ? 0 : -EIO;
}

static int
dir_recovery_write_page(struct advfs_sb_info *sbi, uint32_t dir_tag,
    uint32_t page_idx, const void *buf)
{
	advfs_tdir_pg_t *tdir;
	advfs_bmt_page_t *bmt;
	advfs_mcell_id_t mcid;
	const advfs_mcell_rec_t *xhdr;
	const advfs_extent_rec_t *xxr;
	uint32_t vdblk;
	int rc;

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
	if (dir_tag >= ADVFS_TD_TAGS_PG) {
		kfree(tdir);
		return -EINVAL;
	}
	mcid = tdir->tMapA[dir_tag].u.inuse.bfMCId;
	kfree(tdir);

	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;
	rc = advfs_bmt_read_page(&advfs_vol1(sbi)->io,
	    advfs_vol1(sbi)->bmt_blk + mcid.page, bmt);
	if (rc != ADVFS_E_OK) {
		kfree(bmt);
		return -EIO;
	}
	xhdr = advfs_mcell_find_rec(&bmt->bsMCA[mcid.cell],
	    ADVFS_BSR_XTNTS);
	if (!xhdr) {
		kfree(bmt);
		return -EUCLEAN;
	}
	xxr = (const advfs_extent_rec_t *)(xhdr + 1);
	vdblk = advfs_extent_lookup(
	    (const advfs_extent_t *)xxr->firstXtnt.bsXA,
	    ADVFS_R16(xxr->firstXtnt.xCnt), page_idx);
	kfree(bmt);

	if (vdblk == ADVFS_XTNT_TERM || vdblk == ADVFS_PERM_HOLE_START)
		return -EUCLEAN;

	/* C8 defense-in-depth: guard against NULL io.write on RO mount.
	 * Normally unreachable because recovery is gated by j->active,
	 * but protects against future callers. */
	if (!advfs_vol1(sbi)->io.write)
		return -EROFS;
	rc = advfs_vol1(sbi)->io.write(advfs_vol1(sbi)->io.ctx,
	    (uint64_t)vdblk * ADVFS_PGSZ, buf, ADVFS_PGSZ);
	return rc == ADVFS_E_OK ? 0 : -EIO;
}

int fta_dir_insert_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_dir_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint8_t *page_buf;
	uint8_t *ep;
	uint32_t pad, entry_sz, tag_off;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;
	/* C3 fix (review): validate untrusted namecount from log record */
	if (r->namecount > ADVFS_DIR_MAX_NAME)
		return -EUCLEAN;
	if (r->entry_offset + r->entry_size > ADVFS_DIR_USABLE_SZ)
		return -EUCLEAN;

	page_buf = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!page_buf)
		return -ENOMEM;

	err = dir_recovery_read_page(sbi, r->dir_tag, r->page_idx, page_buf);
	if (err) {
		kfree(page_buf);
		return err;
	}

	/* Write entry at recorded offset (idempotent — absolute values).
	 *
	 * Invariant: r->entry_size carries the *post-absorb* expanded
	 * value (including any slack absorbed when the remainder was too
	 * small for a standalone entry).  The redo callback does NOT
	 * have its own absorb branch — it trusts entry_size to be final.
	 * If dir_add_entry's absorb logic ever changes, the redo record
	 * must continue to carry the expanded on-disk size.
	 *
	 * Ordering guarantee: FTX redo records are replayed in log-commit
	 * order.  The remainder idempotency check below depends on this —
	 * a later create's partial write cannot appear at the remainder
	 * position before this entry's redo has executed. */
	ep = page_buf + r->entry_offset;
	pad = 4U - ((uint32_t)r->namecount % 4U);
	entry_sz = r->entry_size;

	memset(ep, 0, entry_sz);
	{
		uint32_t tnum_le = ADVFS_W32(r->child_tag);
		uint16_t sz16_le = ADVFS_W16((uint16_t)entry_sz);
		uint16_t nc16_le = ADVFS_W16(r->namecount);

		memcpy(ep + 0, &tnum_le, 4);
		memcpy(ep + 4, &sz16_le, 2);
		memcpy(ep + 6, &nc16_le, 2);
	}
	memcpy(ep + 8, r->name, r->namecount);
	tag_off = 8U + (uint32_t)r->namecount + pad;
	{
		uint32_t tnum_le = ADVFS_W32(r->child_tag);
		uint32_t seq_le = ADVFS_W32(r->child_seq);

		memcpy(ep + tag_off, &tnum_le, 4);
		memcpy(ep + tag_off + 4, &seq_le, 4);
	}

	/* Write free-space remainder if leftover bytes exist after this
	 * entry.  Without this, a freshly-allocated page (all zeros) would
	 * have no valid entry header after the redo entry — the iterator
	 * stops early, making the rest of the page unreachable.
	 *
	 * C7 fix (ko): always write unconditionally — the previous
	 * idempotency check could read stale data from a recycled
	 * extent page (SBM allocator does not zero allocated blocks),
	 * causing a valid-looking stale size to skip the write and
	 * leave ghost directory entries. */
	{
		uint32_t end = r->entry_offset + entry_sz;
		uint32_t rem = ADVFS_DIR_USABLE_SZ > end ?
		    ADVFS_DIR_USABLE_SZ - end : 0;

		if (rem >= ADVFS_DIR_ENTRY_MIN) {
			uint8_t *rp = page_buf + end;
			uint32_t rem_tag = 0;
			uint16_t rem_sz = ADVFS_W16((uint16_t)rem);
			uint16_t rem_nc = 0;

			memset(rp, 0, rem);
			memcpy(rp + 0, &rem_tag, 4);
			memcpy(rp + 4, &rem_sz, 2);
			memcpy(rp + 6, &rem_nc, 2);
		}
	}

	err = dir_recovery_write_page(sbi, r->dir_tag, r->page_idx, page_buf);
	kfree(page_buf);
	return err;
}

int fta_dir_insert_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_dir_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint8_t *page_buf;
	uint32_t zero = 0;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;
	if (r->namecount > ADVFS_DIR_MAX_NAME)
		return -EUCLEAN;
	if (r->entry_offset + r->entry_size > ADVFS_DIR_USABLE_SZ)
		return -EUCLEAN;

	/* Undo insert = zero the tag_num (mark entry deleted) */
	page_buf = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!page_buf)
		return -ENOMEM;

	err = dir_recovery_read_page(sbi, r->dir_tag, r->page_idx, page_buf);
	if (err) {
		kfree(page_buf);
		return err;
	}

	memcpy(page_buf + r->entry_offset, &zero, 4);

	err = dir_recovery_write_page(sbi, r->dir_tag, r->page_idx, page_buf);
	kfree(page_buf);
	return err;
}

int fta_dir_remove_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_dir_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint8_t *page_buf;
	uint32_t zero = 0;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;
	if (r->entry_offset + r->entry_size > ADVFS_DIR_USABLE_SZ)
		return -EUCLEAN;

	/* Redo remove = zero the tag_num (mark entry deleted) */
	page_buf = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!page_buf)
		return -ENOMEM;

	err = dir_recovery_read_page(sbi, r->dir_tag, r->page_idx, page_buf);
	if (err) {
		kfree(page_buf);
		return err;
	}

	memcpy(page_buf + r->entry_offset, &zero, 4);

	err = dir_recovery_write_page(sbi, r->dir_tag, r->page_idx, page_buf);
	kfree(page_buf);
	return err;
}

int fta_dir_remove_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	/* Undo remove = re-insert the entry. Use insert_redo with the
	 * same record (the dir_rec stores the full entry content). */
	return fta_dir_insert_redo(sb, rec, len);
}

/* ------------------------------------------------------------------ */
/* Directory entry add (Phase 3.1g: scan-then-pin via FTX)           */
/* ------------------------------------------------------------------ */

int advfs_dir_add_entry(struct inode *dir,
    struct advfs_ftx_handle *parent,
    const char *name, int namelen, advfs_tag_t tag)
{
	struct advfs_sb_info *sbi = ADVFS_SB(dir->i_sb);
	struct advfs_inode_info *dii = ADVFS_I(dir);
	uint8_t *scan_buf;
	uint32_t npages = advfs_dir_page_count(dii);
	uint32_t pad, entry_sz, tag_off;
	uint32_t pg;
	uint32_t found_pg = 0, found_off = 0, found_sz = 0;
	uint32_t found_vdblk = ADVFS_XTNT_TERM;  /* C5 fix (review) */
	uint32_t found_vd = 0;
	bool found = false;
	int err;

	pad = 4U - ((uint32_t)namelen % 4U);
	entry_sz = 8U + (uint32_t)namelen + pad + 8U;

	/* Phase 1: scan dir pages via io.read to find a free slot */
	scan_buf = kmalloc(ADVFS_PGSZ, GFP_NOFS);
	if (!scan_buf)
		return -ENOMEM;

	for (pg = 0; pg < npages && !found; pg++) {
		advfs_dir_iter_t it;
		const advfs_dir_entry_t *e;

		err = advfs_read_dir_page(dir, pg, scan_buf);
		if (err)
			continue;

		advfs_dir_iter_init(&it, scan_buf);
		while ((e = advfs_dir_iter_next(&it)) != NULL) {
			uint32_t etag = ADVFS_R32(e->tag_num);
			uint16_t esz  = ADVFS_R16(e->size);

			if (etag == 0 && esz >= entry_sz) {
				advfs_kern_extent_t *kxt;

				/* C8 fix (review): guard underflow */
				if (esz > it.offset)
					continue;
				found_pg = pg;
				found_off = it.offset - esz;
				found_sz = esz;
				/* R1 fix (review/all): RCU-protect
				 * extent lookup — writeback can swap
				 * xt array via kfree_rcu without i_rwsem */
				rcu_read_lock();
				kxt = advfs_kern_extent_lookup(
				    rcu_dereference(dii->xt),
				    READ_ONCE(dii->xt_count), pg);
				if (kxt) {
					found_vdblk = kxt->vdBlk;
					found_vd = kxt->vdIndex;
				}
				rcu_read_unlock();
				found = true;
				break;
			}
		}
	}
	kfree(scan_buf);

	if (!found)
		return -ENOSPC;

	/* Phase 2: FTX pin the target dir page and write entry */
	{
		struct advfs_ftx_handle handle;
		struct buffer_head *bh;
		struct ftx_dir_rec redo;
		struct advfs_volume *vol;
		uint8_t *ep;

		/* C5 fix (review): validate vdblk before pin */
		if (found_vdblk == ADVFS_XTNT_TERM ||
		    found_vdblk == ADVFS_PERM_HOLE_START)
			return -EUCLEAN;

		vol = advfs_extent_volume(sbi, found_vd);
		if (!vol)
			return -EUCLEAN;

		err = advfs_ftx_start(sbi,
		    parent ? parent : FTX_NILH, &handle);
		if (err)
			return err;

		bh = advfs_ftx_pin_page(sbi, &handle,
		    vol->bdev, found_vdblk);
		if (!bh) {
			advfs_ftx_fail(sbi, &handle);
			return -EIO;
		}

		{
			void *pbuf = advfs_ftx_pin_buf(&handle, bh);

			if (WARN_ON_ONCE(!pbuf)) {
				advfs_ftx_fail(sbi, &handle);
				return -EIO;
			}
			ep = (uint8_t *)pbuf + found_off;
		}

		memset(ep, 0, found_sz);
		{
			uint32_t tnum_le = ADVFS_W32(tag.num);
			uint16_t sz16_le = ADVFS_W16((uint16_t)entry_sz);
			uint16_t nc16_le = ADVFS_W16((uint16_t)namelen);

			memcpy(ep + 0, &tnum_le, 4);
			memcpy(ep + 4, &sz16_le, 2);
			memcpy(ep + 6, &nc16_le, 2);
		}
		memcpy(ep + 8, name, namelen);
		tag_off = 8U + (uint32_t)namelen + pad;
		{
			uint32_t tnum_le = ADVFS_W32(tag.num);
			uint32_t seq_le = ADVFS_W32(tag.seq);

			memcpy(ep + tag_off, &tnum_le, 4);
			memcpy(ep + tag_off + 4, &seq_le, 4);
		}

		/*
		 * Write a free-space remainder entry if enough room.
		 * Minimum valid entry is ADVFS_DIR_ENTRY_MIN (12) bytes.
		 * If the remainder is too small, absorb it into the
		 * current entry by expanding entry_sz (the size field
		 * already written above stays as-is — the padding is
		 * invisible to the iterator which advances by `size`).
		 */
		if (found_sz >= entry_sz + ADVFS_DIR_ENTRY_MIN) {
			uint8_t *rem = ep + entry_sz;
			uint32_t rem_tag = 0;
			uint16_t rem_sz = ADVFS_W16(
			    (uint16_t)(found_sz - entry_sz));
			uint16_t rem_nc = 0;

			memset(rem, 0, found_sz - entry_sz);
			memcpy(rem + 0, &rem_tag, 4);	/* tag_num = 0 */
			memcpy(rem + 4, &rem_sz, 2);	/* size (LE) */
			memcpy(rem + 6, &rem_nc, 2);	/* namecount = 0 */
		} else if (found_sz > entry_sz) {
			/* Remainder too small for a valid entry.
			 * Expand this entry's size to absorb the slack.
			 * Re-write the size field at ep+4.
			 *
			 * Tag location is namecount-based, not size-based
			 * (ADVFS_DIR_ENTRY_TAG_OFF uses namecount), so
			 * expanding size does not invalidate the tag
			 * (review R2 observation). */
			entry_sz = found_sz;
			{
				uint16_t expanded = ADVFS_W16(
				    (uint16_t)entry_sz);
				memcpy(ep + 4, &expanded, 2);
			}
		}

		advfs_ftx_mark_dirty(&handle, bh);

		/* Build redo record — entry_sz reflects absorbed slack
		 * so crash recovery replays the correct (expanded) size
		 * and doesn't leave dead bytes between entries (R2 fix:
		 * review NEW-1, MUST-FIX). */
		memset(&redo, 0, sizeof(redo));
		redo.version = 1;
		redo.dir_tag = ADVFS_I(dir)->tag.num;
		redo.page_idx = found_pg;
		redo.entry_offset = found_off;
		redo.entry_size = (uint16_t)entry_sz;
		redo.namecount = (uint16_t)namelen;
		redo.child_tag = tag.num;
		redo.child_seq = tag.seq;
		memcpy(redo.name, name, min_t(int, namelen, 255));

		return advfs_ftx_done(sbi, &handle, FTA_FS_INSERT_V1,
		    &redo, sizeof(redo), &redo, sizeof(redo));
	}
}

/* ------------------------------------------------------------------ */
/* Directory entry remove (Phase 3.1g: scan-then-pin via FTX)        */
/* ------------------------------------------------------------------ */

int advfs_dir_remove_entry(struct inode *dir,
    struct advfs_ftx_handle *parent,
    const char *name, int namelen)
{
	struct advfs_sb_info *sbi = ADVFS_SB(dir->i_sb);
	struct advfs_inode_info *dii = ADVFS_I(dir);
	uint8_t *scan_buf;
	uint32_t npages = advfs_dir_page_count(dii);
	uint32_t pg;
	uint32_t found_pg = 0, found_off = 0;
	uint32_t found_vdblk = ADVFS_XTNT_TERM;  /* C5 fix (review) */
	uint32_t found_vd = 0;
	uint32_t found_tag = 0;
	uint32_t found_seq = 0;
	uint16_t found_entry_sz = 0;
	bool found = false;
	int err;

	/* Phase 1: scan dir pages via io.read to find the entry */
	scan_buf = kmalloc(ADVFS_PGSZ, GFP_NOFS);
	if (!scan_buf)
		return -ENOMEM;

	for (pg = 0; pg < npages && !found; pg++) {
		advfs_dir_iter_t it;
		const advfs_dir_entry_t *e;

		err = advfs_read_dir_page(dir, pg, scan_buf);
		if (err)
			continue;

		advfs_dir_iter_init(&it, scan_buf);
		while ((e = advfs_dir_iter_next(&it)) != NULL) {
			advfs_kern_extent_t *kxt;

			if (ADVFS_R32(e->tag_num) == 0)
				continue;
			if (ADVFS_R16(e->namecount) != (uint16_t)namelen)
				continue;
			if (memcmp(e->name, name, namelen))
				continue;

			/* C8 fix (review): guard underflow */
			if (ADVFS_R16(e->size) > it.offset)
				continue;
			found_pg = pg;
			found_off = it.offset - ADVFS_R16(e->size);
			found_entry_sz = ADVFS_R16(e->size);
			found_tag = ADVFS_R32(e->tag_num);
			/* Capture child_seq from the hidden tag so undo
			 * can re-insert with the correct generation
			 * (review INFO-2: seq=0 risks stale iget). */
			{
				const advfs_tag_t *ht =
				    advfs_dir_entry_tag(e);
				found_seq = ADVFS_R32(ht->seq);
			}
			/* R1 fix (review/all): RCU-protect
			 * extent lookup — writeback can swap
			 * xt array via kfree_rcu without i_rwsem */
			rcu_read_lock();
			kxt = advfs_kern_extent_lookup(
			    rcu_dereference(dii->xt),
			    READ_ONCE(dii->xt_count), pg);
			if (kxt) {
				found_vdblk = kxt->vdBlk;
				found_vd = kxt->vdIndex;
			}
			rcu_read_unlock();
			found = true;
			break;
		}
	}
	kfree(scan_buf);

	if (!found)
		return -ENOENT;

	/* C5 fix (review): validate vdblk before pin */
	if (found_vdblk == ADVFS_XTNT_TERM ||
	    found_vdblk == ADVFS_PERM_HOLE_START)
		return -EUCLEAN;

	/* Phase 2: FTX pin the target dir page and zero tag_num */
	{
		struct advfs_ftx_handle handle;
		struct buffer_head *bh;
		struct ftx_dir_rec undo;
		struct advfs_volume *vol;
		uint32_t zero = 0;

		vol = advfs_extent_volume(sbi, found_vd);
		if (!vol)
			return -EUCLEAN;

		err = advfs_ftx_start(sbi,
		    parent ? parent : FTX_NILH, &handle);
		if (err)
			return err;

		bh = advfs_ftx_pin_page(sbi, &handle,
		    vol->bdev, found_vdblk);
		if (!bh) {
			advfs_ftx_fail(sbi, &handle);
			return -EIO;
		}

		/* Zero the tag_num to mark as deleted */
		{
			void *pbuf = advfs_ftx_pin_buf(&handle, bh);

			if (WARN_ON_ONCE(!pbuf)) {
				advfs_ftx_fail(sbi, &handle);
				return -EIO;
			}
			memcpy((uint8_t *)pbuf + found_off, &zero, 4);
		}

		advfs_ftx_mark_dirty(&handle, bh);

		/* Build undo record (for restore on ftx_fail) */
		memset(&undo, 0, sizeof(undo));
		undo.version = 1;
		undo.dir_tag = ADVFS_I(dir)->tag.num;
		undo.page_idx = found_pg;
		undo.entry_offset = found_off;
		undo.entry_size = found_entry_sz;
		undo.namecount = (uint16_t)namelen;
		undo.child_tag = found_tag;
		undo.child_seq = found_seq;
		memcpy(undo.name, name, min_t(int, namelen, 255));

		return advfs_ftx_done(sbi, &handle, FTA_FS_REMOVE_V1,
		    &undo, sizeof(undo), &undo, sizeof(undo));
	}
}

/* ------------------------------------------------------------------ */
/* advfs_create                                                       */
/* ------------------------------------------------------------------ */

static int advfs_create(struct mnt_idmap *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode, bool excl)
{
	struct super_block *sb = dir->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle root_handle;
	advfs_tag_t tag;
	advfs_mcell_id_t mcid;
	struct inode *inode;
	int err;

	/* Root FTX: all child operations commit atomically */
	err = advfs_ftx_start(sbi, FTX_NILH, &root_handle);
	if (err)
		return err;

	err = advfs_tag_alloc(sb, &root_handle, &tag);
	if (err)
		goto fail;

	err = advfs_mcell_alloc(sb, &root_handle, tag, &mcid);
	if (err)
		goto fail;

	err = advfs_dir_add_entry(dir, &root_handle, dentry->d_name.name,
	    dentry->d_name.len, tag);
	if (err)
		goto fail;

	/* Commit all child records atomically */
	err = advfs_ftx_done(sbi, &root_handle, FTA_FS_CREATE_V1,
	    NULL, 0, NULL, 0);
	if (err)
		return err;

	/* Instantiate inode (after FTX commit — on-disk state is consistent) */
	inode = advfs_iget(sb, tag);
	if (IS_ERR(inode))
		return PTR_ERR(inode);

	inode->i_mode = mode;
	inode->i_uid = current_fsuid();
	inode->i_gid = current_fsgid();
	set_nlink(inode, 1);
	inode->i_size = 0;
	inode_init_owner(idmap, inode, dir, mode);
	mark_inode_dirty(inode);

	inode_set_mtime_to_ts(dir, current_time(dir));
	mark_inode_dirty(dir);

	d_instantiate(dentry, inode);
	return 0;

fail:
	advfs_ftx_fail(sbi, &root_handle);
	return err;
}

/* ------------------------------------------------------------------ */
/* advfs_unlink                                                       */
/* ------------------------------------------------------------------ */

static int advfs_unlink(struct inode *dir, struct dentry *dentry)
{
	struct advfs_sb_info *sbi = ADVFS_SB(dir->i_sb);
	struct advfs_ftx_handle root_handle;
	struct inode *inode = d_inode(dentry);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	int err;

	err = advfs_ftx_start(sbi, FTX_NILH, &root_handle);
	if (err)
		return err;

	err = advfs_dir_remove_entry(dir, &root_handle,
	    dentry->d_name.name, dentry->d_name.len);
	if (err) {
		advfs_ftx_fail(sbi, &root_handle);
		return err;
	}

	err = advfs_ftx_done(sbi, &root_handle, FTA_FS_REMOVE_V1,
	    NULL, 0, NULL, 0);
	if (err)
		return err;

	drop_nlink(inode);
	mark_inode_dirty(inode);

	inode_set_mtime_to_ts(dir, current_time(dir));
	mark_inode_dirty(dir);

	/* Eager free — best effort, errors are non-fatal (R5-B1 fix).
	 *
	 * The unlink itself already succeeded: directory entry is removed,
	 * nlink decremented, both inodes marked dirty.  Returning an error
	 * from the eager-free path is a VFS contract violation — userspace
	 * sees the error, retries, gets ENOENT.  evict_inode handles the
	 * cleanup if eager free fails here.
	 *
	 * C1 fix: both frees run as children of a single root FTX,
	 * making them crash-atomic.  Tag freed first so worst-case
	 * partial commit is a leaked mcell (fsck-recoverable) rather
	 * than a dangling tag→freed-mcell pointer (review interim). */
	if (!inode->i_nlink) {
		struct advfs_ftx_handle free_handle;
		advfs_tag_t tag = ii->tag;
		int ferr;

		ferr = advfs_ftx_start(sbi, FTX_NILH, &free_handle);
		if (ferr) {
			pr_warn_ratelimited("unlink eager-free start failed (%d)\n",
			    dir->i_sb->s_id, ferr);
			goto out_ok;
		}

		ferr = advfs_tag_free(dir->i_sb, &free_handle, &tag);
		if (ferr) {
			pr_warn_ratelimited("unlink eager-free tag_free failed (%d)\n",
			    dir->i_sb->s_id, ferr);
			advfs_ftx_fail(sbi, &free_handle);
			goto out_ok;
		}

		ferr = advfs_mcell_free(dir->i_sb, &free_handle,
		    ii->primary_mcid);
		if (ferr) {
			pr_warn_ratelimited("unlink eager-free mcell_free failed (%d)\n",
			    dir->i_sb->s_id, ferr);
			advfs_ftx_fail(sbi, &free_handle);
			goto out_ok;
		}

		ferr = advfs_ftx_done(sbi, &free_handle, FTA_FS_REMOVE_V1,
		    NULL, 0, NULL, 0);
		if (ferr) {
			pr_warn_ratelimited("unlink eager-free commit failed (%d)\n",
			    dir->i_sb->s_id, ferr);
			goto out_ok;
		}

		/* Mark as freed to prevent double-free in evict_inode.
		 * tag.num=0 is the primary guard; mcid sentinel is
		 * belt-and-suspenders.  smp_store_release ensures the
		 * guard writes are visible before any subsequent iput
		 * (C15: dv, KCSAN on ARM64).
		 * Note: mcid.cell is a 5-bit bitfield in advfs_mcell_id_t
		 * (uint32_t cell : 5), so WRITE_ONCE cannot be used —
		 * sizeof and typeof fail on bitfields. The plain store
		 * is safe here because smp_store_release on tag.num
		 * below provides the ordering barrier. */
		ii->primary_mcid.cell = ADVFS_BSPG_CELLS;
		smp_store_release(&ii->tag.num, 0);
	}

out_ok:
	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_mkdir / advfs_rmdir                                          */
/* ------------------------------------------------------------------ */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
static struct dentry *advfs_mkdir(struct mnt_idmap *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
#else
static int advfs_mkdir(struct mnt_idmap *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
#endif
{
	int err = advfs_create(idmap, dir, dentry, mode | S_IFDIR, false);

	if (!err) {
		struct inode *inode = d_inode(dentry);

		set_nlink(inode, 2);
		inc_nlink(dir);
		mark_inode_dirty(inode);
		mark_inode_dirty(dir);
	}
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
	return err ? ERR_PTR(err) : NULL;
#else
	return err;
#endif
}

static bool advfs_dir_is_empty(struct inode *dir)
{
	struct advfs_inode_info *dii = ADVFS_I(dir);
	uint32_t npages = advfs_dir_page_count(dii);
	uint8_t *buf;
	uint32_t pg;
	bool empty = true;

	buf = kmalloc(ADVFS_PGSZ, GFP_NOFS);
	if (!buf)
		return false;	/* fail safe: assume not empty */

	for (pg = 0; pg < npages && empty; pg++) {
		advfs_dir_iter_t it;
		const advfs_dir_entry_t *e;

		if (advfs_read_dir_page(dir, pg, buf))
			continue;

		advfs_dir_iter_init(&it, buf);
		while ((e = advfs_dir_iter_next(&it)) != NULL) {
			uint16_t nc;

			if (ADVFS_R32(e->tag_num) == 0)
				continue;
			nc = ADVFS_R16(e->namecount);
			if (nc == 1 && e->name[0] == '.')
				continue;
			if (nc == 2 && e->name[0] == '.' && e->name[1] == '.')
				continue;
			empty = false;
			break;
		}
	}

	kfree(buf);
	return empty;
}

static int advfs_rmdir(struct inode *dir, struct dentry *dentry)
{
	int err;

	if (!advfs_dir_is_empty(d_inode(dentry)))
		return -ENOTEMPTY;

	err = advfs_unlink(dir, dentry);
	if (!err) {
		drop_nlink(dir);
		mark_inode_dirty(dir);
	}
	return err;
}

/* ------------------------------------------------------------------ */
/* advfs_rename                                                       */
/* ------------------------------------------------------------------ */

static int advfs_rename(struct mnt_idmap *idmap,
    struct inode *old_dir, struct dentry *old_dentry,
    struct inode *new_dir, struct dentry *new_dentry,
    unsigned int flags)
{
	struct advfs_sb_info *sbi = ADVFS_SB(old_dir->i_sb);
	struct advfs_ftx_handle root_handle;
	struct inode *old_inode = d_inode(old_dentry);
	struct inode *new_inode = d_inode(new_dentry);
	int err;

	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;

	/* Root FTX: all rename steps commit atomically.
	 * Order: remove-target → add-new → remove-source (R2-1 fix). */
	err = advfs_ftx_start(sbi, FTX_NILH, &root_handle);
	if (err)
		return err;

	/* Step 1: Remove target if it exists */
	if (new_inode) {
		err = advfs_dir_remove_entry(new_dir, &root_handle,
		    new_dentry->d_name.name, new_dentry->d_name.len);
		if (err)
			goto fail;
	}

	/* Step 2: Add to new dir */
	err = advfs_dir_add_entry(new_dir, &root_handle,
	    new_dentry->d_name.name, new_dentry->d_name.len,
	    ADVFS_I(old_inode)->tag);
	if (err)
		goto fail;

	/* Step 3: Remove from old dir */
	err = advfs_dir_remove_entry(old_dir, &root_handle,
	    old_dentry->d_name.name, old_dentry->d_name.len);
	if (err)
		goto fail;

	err = advfs_ftx_done(sbi, &root_handle, FTA_FS_REMOVE_V1,
	    NULL, 0, NULL, 0);
	if (err)
		return err;

	if (new_inode) {
		drop_nlink(new_inode);
		mark_inode_dirty(new_inode);
	}

	inode_set_mtime_to_ts(old_dir, current_time(old_dir));
	inode_set_mtime_to_ts(new_dir, current_time(new_dir));
	mark_inode_dirty(old_dir);
	mark_inode_dirty(new_dir);

	return 0;

fail:
	advfs_ftx_fail(sbi, &root_handle);
	return err;
}

/* ------------------------------------------------------------------ */
/* advfs_link                                                         */
/* ------------------------------------------------------------------ */

static int advfs_link(struct dentry *old_dentry, struct inode *dir,
    struct dentry *dentry)
{
	struct advfs_sb_info *sbi = ADVFS_SB(dir->i_sb);
	struct advfs_ftx_handle root_handle;
	struct inode *inode = d_inode(old_dentry);
	int err;

	err = advfs_ftx_start(sbi, FTX_NILH, &root_handle);
	if (err)
		return err;

	err = advfs_dir_add_entry(dir, &root_handle, dentry->d_name.name,
	    dentry->d_name.len, ADVFS_I(inode)->tag);
	if (err) {
		advfs_ftx_fail(sbi, &root_handle);
		return err;
	}

	err = advfs_ftx_done(sbi, &root_handle, FTA_FS_LINK_V1,
	    NULL, 0, NULL, 0);
	if (err)
		return err;

	inc_nlink(inode);
	mark_inode_dirty(inode);
	ihold(inode);
	d_instantiate(dentry, inode);
	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_symlink                                                      */
/* ------------------------------------------------------------------ */

static int advfs_symlink(struct mnt_idmap *idmap, struct inode *dir,
    struct dentry *dentry, const char *symname)
{
	struct super_block *sb = dir->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle root_handle;
	advfs_tag_t tag;
	advfs_mcell_id_t mcid;
	struct inode *inode;
	uint32_t namelen = strlen(symname);
	uint32_t new_vdblk;
	int err;

	if (namelen >= ADVFS_PGSZ)
		return -ENAMETOOLONG;

	err = advfs_ftx_start(sbi, FTX_NILH, &root_handle);
	if (err)
		return err;

	err = advfs_tag_alloc(sb, &root_handle, &tag);
	if (err)
		goto fail;

	err = advfs_mcell_alloc(sb, &root_handle, tag, &mcid);
	if (err)
		goto fail;

	err = advfs_dir_add_entry(dir, &root_handle,
	    dentry->d_name.name, dentry->d_name.len, tag);
	if (err)
		goto fail;

	err = advfs_ftx_done(sbi, &root_handle, FTA_FS_CREATE_V1,
	    NULL, 0, NULL, 0);
	if (err)
		return err;

	inode = advfs_iget(sb, tag);
	if (IS_ERR(inode))
		return PTR_ERR(inode);

	inode->i_mode = S_IFLNK | 0777;
	inode_init_owner(idmap, inode, dir, S_IFLNK | 0777);
	set_nlink(inode, 1);

	/* Allocate 1 data page and write symlink target */
	{
		struct advfs_volume *vol;

		/* R1 fix (review): ENOSPC retry */
		vol = advfs_alloc_pick_volume(sbi);
		if (IS_ERR(vol)) {
			iput(inode);
			return PTR_ERR(vol);
		}
		err = advfs_extent_alloc_vol(sb, vol, NULL, 1, &new_vdblk);
		if (err == -ENOSPC) {
			vol = advfs_alloc_pick_volume(sbi);
			if (IS_ERR(vol)) {
				iput(inode);
				return PTR_ERR(vol);
			}
			err = advfs_extent_alloc_vol(sb, vol, NULL,
			    1, &new_vdblk);
		}
		if (err) {
			iput(inode);
			return err;
		}

		{
			struct advfs_inode_info *ii = ADVFS_I(inode);

			mutex_lock(&ii->xt_lock);
			{
				advfs_kern_extent_t *sxt =
				    rcu_dereference_protected(ii->xt,
				    lockdep_is_held(&ii->xt_lock));

				if (sxt && ii->xt_count < 2) {
					sxt[0].bfPage = 0;
					sxt[0].vdBlk = new_vdblk;
					sxt[0].vdIndex = vol->vd_index;
					sxt[1].bfPage = 1;
					sxt[1].vdBlk = ADVFS_XTNT_TERM;
					sxt[1].vdIndex = 0;
					WRITE_ONCE(ii->xt_count, 2);
				}
			}
			mutex_unlock(&ii->xt_lock);
		}

		/* Write target string to data page */
		{
			void *buf = kzalloc(ADVFS_PGSZ, GFP_NOFS);

			if (buf) {
				memcpy(buf, symname, namelen);
				vol->io.write(vol->io.ctx,
				    (uint64_t)new_vdblk * ADVFS_PGSZ,
				    buf, ADVFS_PGSZ);
				kfree(buf);
			}
		}
	}

	inode->i_size = namelen;
	mark_inode_dirty(inode);

	inode_set_mtime_to_ts(dir, current_time(dir));
	mark_inode_dirty(dir);

	d_instantiate(dentry, inode);
	return 0;

fail:
	advfs_ftx_fail(sbi, &root_handle);
	return err;
}

/* ------------------------------------------------------------------ */
/* advfs_tmpfile                                                      */
/* ------------------------------------------------------------------ */

static int advfs_tmpfile(struct mnt_idmap *idmap, struct inode *dir,
    struct file *file, umode_t mode)
{
	struct super_block *sb = dir->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle root_handle;
	advfs_tag_t tag;
	advfs_mcell_id_t mcid;
	struct inode *inode;
	int err;

	err = advfs_ftx_start(sbi, FTX_NILH, &root_handle);
	if (err)
		return err;

	err = advfs_tag_alloc(sb, &root_handle, &tag);
	if (err)
		goto fail;

	err = advfs_mcell_alloc(sb, &root_handle, tag, &mcid);
	if (err)
		goto fail;

	err = advfs_ftx_done(sbi, &root_handle, FTA_FS_CREATE_V1,
	    NULL, 0, NULL, 0);
	if (err)
		return err;

	inode = advfs_iget(sb, tag);
	if (IS_ERR(inode))
		return PTR_ERR(inode);

	inode->i_mode = mode;
	set_nlink(inode, 0);
	inode_init_owner(idmap, inode, dir, mode);
	inode->i_op = &advfs_file_iops;
	inode->i_fop = &advfs_file_fops;
	inode->i_data.a_ops = &advfs_aops;
	mark_inode_dirty(inode);

	d_tmpfile(file, inode);
	return finish_open_simple(file, 0);

fail:
	advfs_ftx_fail(sbi, &root_handle);
	return err;
}

/* ------------------------------------------------------------------ */
/* Operations structs                                                 */
/* ------------------------------------------------------------------ */

const struct inode_operations advfs_dir_iops = {
	.lookup  = advfs_lookup,
	.create  = advfs_create,
	.symlink = advfs_symlink,
	.unlink  = advfs_unlink,
	.mkdir   = advfs_mkdir,
	.rmdir   = advfs_rmdir,
	.rename  = advfs_rename,
	.link    = advfs_link,
	.tmpfile = advfs_tmpfile,
	.getattr = simple_getattr,
};

const struct file_operations advfs_dir_fops = {
	.llseek         = default_llseek,
	.read           = generic_read_dir,
	.iterate_shared = advfs_readdir,
	.unlocked_ioctl = advfs_ioctl,
	.compat_ioctl   = advfs_ioctl,
};
