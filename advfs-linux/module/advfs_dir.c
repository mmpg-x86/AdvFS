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

/*
 * Recovery: FTA_BS_TAG_WRITE_V1 records carry the slot but not the free
 * list anchor in slot 0 or the count in the page header. Once all slots
 * are replayed, relink the free ones and count the others.
 */
int advfs_tag_rebuild_free_list(struct advfs_sb_info *sbi)
{
	struct advfs_volume *vol = advfs_tagdir_vol(sbi);
	uint64_t off = (uint64_t)sbi->tagdir_blk * ADVFS_PGSZ;
	advfs_tdir_pg_t *tdir;
	uint32_t slot, head = 0;
	uint16_t in_use = 0, dead = 0;
	int err = -EIO;

	if (!vol->io.write)
		return -EROFS;

	tdir = kmalloc(sizeof(*tdir), GFP_KERNEL);
	if (!tdir)
		return -ENOMEM;

	if (vol->io.read(vol->io.ctx, off, tdir, sizeof(*tdir)) != ADVFS_E_OK)
		goto out;
	if (advfs_tdir_pg_hdr_validate(&tdir->tpPgHdr) != ADVFS_E_OK) {
		err = -EUCLEAN;
		goto out;
	}

	for (slot = ADVFS_TD_TAGS_PG - 1; slot > 0; slot--) {
		advfs_tag_record_t *tr = &tdir->tMapA[slot];

		if (tr->u.inuse.seqNo & ADVFS_TD_IN_USE) {
			in_use++;
			continue;
		}
		if (tr->u.free_slot.seqNo == ADVFS_TD_DEAD_SLOT) {
			dead++;
			continue;
		}
		tr->u.free_slot.nextFreeMap = head;
		head = slot;
	}
	tdir->tMapA[0].u.anchor.freeListHead = head;
	tdir->tpPgHdr.nextFreeMap = head;
	/* Dead slots stay allocated for good (see advfs_tdir_pg_hdr_t) */
	tdir->tpPgHdr.numAllocTMaps = in_use + dead;
	tdir->tpPgHdr.numDeadTMaps = dead;

	if (vol->io.write(vol->io.ctx, off, tdir, sizeof(*tdir)) == ADVFS_E_OK)
		err = 0;
out:
	kfree(tdir);
	return err;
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

	/* The next slot becomes the new list head, also in the page header */
	if (tdir->tMapA[slot].u.free_slot.nextFreeMap >= ADVFS_TD_TAGS_PG) {
		mutex_unlock(&sbi->tagdir_lock);
		advfs_ftx_fail(sbi, &handle);
		return -EUCLEAN;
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
		tdir->tpPgHdr.nextFreeMap = next_free;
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
	tdir->tpPgHdr.nextFreeMap = slot;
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

/*
 * Finish a transaction level whose change is one mcell: log the mcell as it
 * is now in bmt, the pinned copy of BMT page bmt_page on vol.
 */
int advfs_ftx_done_cell(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle, struct advfs_volume *vol,
    uint32_t bmt_page, const advfs_bmt_page_t *bmt, uint32_t cell)
{
	struct ftx_cell_rec *r;
	int err;

	r = kzalloc(sizeof(*r), GFP_NOFS);
	if (!r) {
		advfs_ftx_fail(sbi, handle);
		return -ENOMEM;
	}
	r->version = 1;
	r->vd_index = vol->vd_index;
	r->bmt_page = bmt_page;
	r->cell = cell;
	r->nextfree = bmt->nextfreeMCId;
	r->free_cnt = bmt->freeMcellCnt;
	r->mc = bmt->bsMCA[cell];

	err = advfs_ftx_done(sbi, handle, FTA_BS_BMT_PUT_REC_V1,
	    r, sizeof(*r), NULL, 0);
	kfree(r);
	return err;
}

int fta_bmt_put_rec_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_cell_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol;
	advfs_bmt_page_t *bmt;
	uint64_t off;
	int err = -EIO;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	vol = advfs_extent_volume(sbi, r->vd_index);
	if (!vol || r->bmt_page >= vol->bmt_pg_count ||
	    r->cell >= ADVFS_BSPG_CELLS)
		return -EUCLEAN;
	/* mcell_alloc() takes nextfree without looking at the mcell */
	if (r->free_cnt > ADVFS_BSPG_CELLS ||
	    (r->free_cnt && r->nextfree.cell >= ADVFS_BSPG_CELLS))
		return -EUCLEAN;
	if (!vol->io.write)
		return -EROFS;

	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;

	off = (uint64_t)(vol->bmt_blk + r->bmt_page) * ADVFS_PGSZ;
	if (vol->io.read(vol->io.ctx, off, bmt, sizeof(*bmt)) != ADVFS_E_OK)
		goto out;

	bmt->nextfreeMCId = r->nextfree;
	bmt->freeMcellCnt = r->free_cnt;
	bmt->bsMCA[r->cell] = r->mc;

	/* Checked after the change: the record may be what repairs the
	 * page, but it must not leave one that no reader accepts. */
	if (advfs_bmt_page_validate(bmt) != ADVFS_E_OK)
		err = -EUCLEAN;
	else if (vol->io.write(vol->io.ctx, off, bmt,
	    sizeof(*bmt)) == ADVFS_E_OK)
		err = 0;
out:
	kfree(bmt);
	return err;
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

/*
 * A primary mcell holds BSR_XTNTS and BMTR_FS_STAT and becomes the mcell the
 * tag directory names for the tag. Any other mcell of the file holds an empty
 * BSR_XTRA_XTNTS record and leaves the tag directory alone.
 */
static int mcell_alloc(struct super_block *sb,
    struct advfs_ftx_handle *parent,
    advfs_tag_t tag, bool primary, advfs_mcell_id_t *mcid_out)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_bmt_page_t *scan_buf;
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	advfs_mcell_id_t mcid;
	struct advfs_ftx_handle handle;
	struct buffer_head *bh;
	uint32_t bmt_pg_idx = 0;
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

	if (!primary) {
		advfs_mcell_rec_t hdr;
		advfs_xtra_xt_t *xtra;

		hdr.bCnt = sizeof(advfs_mcell_rec_t) + sizeof(advfs_xtra_xt_t);
		hdr.type = ADVFS_BSR_XTRA_XTNTS;
		hdr.version = 0;
		memcpy(mc->bsMR0, &hdr, sizeof(hdr));
		xtra = (advfs_xtra_xt_t *)(mc->bsMR0 + sizeof(hdr));
		xtra->blksPerPage = ADVFS_PGSZ_IN_BLKS;
	} else {
		/* BSR_XTNTS (empty) + BMTR_FS_STAT */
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

	advfs_ftx_mark_dirty(&handle, bh);

	/* B2 fix (review): release bmt_alloc_lock BEFORE ftx_done.
	 * bmt_alloc_lock is level 5; ftx_done acquires log_lock (level 4).
	 * Holding 5 across 4 is a lock ordering violation.
	 * The pinned buffer modifications are in-memory only until ftx_done
	 * commits them. Another thread cannot see the modified page because
	 * pin_page holds the buffer_head ref. */
	mutex_unlock(&advfs_vol1(sbi)->bmt_alloc_lock);

	err = advfs_ftx_done_cell(sbi, &handle, advfs_vol1(sbi), bmt_pg_idx,
	    bmt, mcid.cell);
	if (err)
		return err;

	/* Update tag dir bfMCId to point to this mcell (FTX pin_page).
	 * The slot was logged with bfMCId 0/0 when the tag was allocated,
	 * so this change needs a redo record of its own. */
	if (primary) {
		struct advfs_ftx_handle td_handle;
		struct buffer_head *td_bh;
		struct ftx_tag_rec td_redo;

		if (tag.num >= ADVFS_TD_TAGS_PG)
			return -EINVAL;

		err = advfs_ftx_start(sbi,
		    parent ? parent : FTX_NILH, &td_handle);
		if (err)
			return err;

		mutex_lock(&sbi->tagdir_lock);
		td_bh = advfs_ftx_pin_page(sbi, &td_handle,
		    advfs_tagdir_vol(sbi)->bdev,
		    sbi->tagdir_blk);
		if (td_bh) {
			advfs_tdir_pg_t *tdir =
			    (advfs_tdir_pg_t *)advfs_ftx_pin_buf(
			    &td_handle, td_bh);

			if (WARN_ON_ONCE(!tdir)) {
				td_bh = NULL; /* trigger fail path */
			} else {
				mcid.page = bmt_pg_idx;
				tdir->tMapA[tag.num].u.inuse.bfMCId = mcid;
				advfs_ftx_mark_dirty(&td_handle, td_bh);

				memset(&td_redo, 0, sizeof(td_redo));
				td_redo.version = 1;
				td_redo.slot = tag.num;
				td_redo.new_val = tdir->tMapA[tag.num];
			}
		}
		mutex_unlock(&sbi->tagdir_lock);
		if (!td_bh) {
			advfs_ftx_fail(sbi, &td_handle);
			return -EIO;
		}
		err = advfs_ftx_done(sbi, &td_handle, FTA_BS_TAG_WRITE_V1,
		    &td_redo, sizeof(td_redo), NULL, 0);
		if (err)
			return err;
	}

	mcid.page = bmt_pg_idx;
	*mcid_out = mcid;
	return 0;
}

int advfs_mcell_alloc(struct super_block *sb,
    struct advfs_ftx_handle *parent,
    advfs_tag_t tag, advfs_mcell_id_t *mcid_out)
{
	return mcell_alloc(sb, parent, tag, true, mcid_out);
}

int advfs_mcell_alloc_xtra(struct super_block *sb,
    struct advfs_ftx_handle *parent,
    advfs_tag_t tag, advfs_mcell_id_t *mcid_out)
{
	return mcell_alloc(sb, parent, tag, false, mcid_out);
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

	advfs_ftx_mark_dirty(&handle, bh);

	mutex_unlock(&advfs_vol1(sbi)->bmt_alloc_lock);

	return advfs_ftx_done_cell(sbi, &handle, advfs_vol1(sbi), mcid.page,
	    bmt, mcid.cell);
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
dir_recovery_map(struct advfs_sb_info *sbi, uint32_t dir_tag,
    uint32_t page_idx, uint32_t *vdblk_out)
{
	advfs_tdir_pg_t *tdir;
	advfs_bmt_page_t *bmt;
	advfs_tag_record_t trec;
	advfs_mcell_id_t mcid;
	const advfs_mcell_rec_t *xhdr;
	const advfs_extent_rec_t *xxr;
	uint32_t vdblk, xcnt;
	int rc;

	if (dir_tag >= ADVFS_TD_TAGS_PG)
		return -EINVAL;

	/* Step 1: tag dir → mcell location */
	tdir = kmalloc(sizeof(*tdir), GFP_KERNEL);
	if (!tdir)
		return -ENOMEM;
	rc = advfs_tagdir_vol(sbi)->io.read(advfs_tagdir_vol(sbi)->io.ctx,
	    (uint64_t)sbi->tagdir_blk * ADVFS_PGSZ,
	    tdir, sizeof(*tdir));
	if (rc == ADVFS_E_OK)
		trec = tdir->tMapA[dir_tag];
	kfree(tdir);
	if (rc != ADVFS_E_OK)
		return -EIO;

	/* A free slot has no mcell: bfMCId is the free list link there */
	mcid = trec.u.inuse.bfMCId;
	if (!(trec.u.inuse.seqNo & ADVFS_TD_IN_USE) ||
	    mcid.cell >= ADVFS_BSPG_CELLS ||
	    mcid.page >= advfs_vol1(sbi)->bmt_pg_count)
		return -EUCLEAN;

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
	if (!xhdr || bmt->bsMCA[mcid.cell].tag.num != dir_tag ||
	    xhdr->bCnt < sizeof(*xhdr) + sizeof(*xxr)) {
		kfree(bmt);
		return -EUCLEAN;
	}
	xxr = (const advfs_extent_rec_t *)(xhdr + 1);
	xcnt = ADVFS_R16(xxr->firstXtnt.xCnt);
	vdblk = xcnt > ADVFS_BMT_XTNTS ? ADVFS_XTNT_TERM :
	    advfs_extent_lookup((const advfs_extent_t *)xxr->firstXtnt.bsXA,
	    xcnt, page_idx);
	kfree(bmt);

	/* The caller reads and writes the page on volume 1 */
	if (vdblk == ADVFS_XTNT_TERM || vdblk == ADVFS_PERM_HOLE_START ||
	    (advfs_vol1(sbi)->vd_blk_cnt &&
	    vdblk >= advfs_vol1(sbi)->vd_blk_cnt))
		return -EUCLEAN;

	*vdblk_out = vdblk;
	return 0;
}

static int
dir_recovery_read_page(struct advfs_sb_info *sbi, uint32_t dir_tag,
    uint32_t page_idx, void *buf)
{
	uint32_t vdblk;
	int rc;

	rc = dir_recovery_map(sbi, dir_tag, page_idx, &vdblk);
	if (rc)
		return rc;

	/* Step 3: read the dir page */
	rc = advfs_vol1(sbi)->io.read(advfs_vol1(sbi)->io.ctx,
	    (uint64_t)vdblk * ADVFS_PGSZ, buf, ADVFS_PGSZ);
	return rc == ADVFS_E_OK ? 0 : -EIO;
}

static int
dir_recovery_write_page(struct advfs_sb_info *sbi, uint32_t dir_tag,
    uint32_t page_idx, const void *buf)
{
	uint32_t vdblk;
	int rc;

	rc = dir_recovery_map(sbi, dir_tag, page_idx, &vdblk);
	if (rc)
		return rc;

	/* C8 defense-in-depth: guard against NULL io.write on RO mount.
	 * Normally unreachable because recovery is gated by j->active,
	 * but protects against future callers. */
	if (!advfs_vol1(sbi)->io.write)
		return -EROFS;
	rc = advfs_vol1(sbi)->io.write(advfs_vol1(sbi)->io.ctx,
	    (uint64_t)vdblk * ADVFS_PGSZ, buf, ADVFS_PGSZ);
	return rc == ADVFS_E_OK ? 0 : -EIO;
}

/*
 * Version 1 records end before slot_size. The entry has to lie inside the
 * page; every callback writes at least the tag at its start.
 */
static int dir_rec_check(const struct ftx_dir_rec *r, uint32_t len)
{
	if (len < offsetof(struct ftx_dir_rec, slot_size))
		return -EUCLEAN;
	if (r->version != 1 && (r->version != 2 || len < sizeof(*r)))
		return -EOPNOTSUPP;
	if (r->entry_offset > ADVFS_DIR_USABLE_SZ - 4 ||
	    r->entry_size > ADVFS_DIR_USABLE_SZ - r->entry_offset)
		return -EUCLEAN;
	return 0;
}

int fta_dir_insert_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_dir_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint8_t *page_buf, *ent = NULL;
	uint8_t *ep;
	uint32_t entry_sz, ent_len, tag_off, slot_sz;
	int err;

	err = dir_rec_check(r, len);
	if (err)
		return err;
	/* C3 fix (review): validate untrusted namecount from log record */
	if (r->namecount > ADVFS_DIR_MAX_NAME)
		return -EUCLEAN;

	/* Invariant: r->entry_size carries the *post-absorb* expanded
	 * value (including any slack absorbed when the remainder was too
	 * small for a standalone entry).  The redo callback does NOT
	 * have its own absorb branch — it trusts entry_size to be final.
	 * If dir_add_entry's absorb logic ever changes, the redo record
	 * must continue to carry the expanded on-disk size. */
	entry_sz = r->entry_size;
	tag_off = 8U + (uint32_t)r->namecount +
	    (4U - ((uint32_t)r->namecount % 4U));
	ent_len = tag_off + 8U;
	if (entry_sz < ent_len)
		return -EUCLEAN;

	page_buf = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	ent = kzalloc(ent_len, GFP_KERNEL);
	if (!page_buf || !ent) {
		err = -ENOMEM;
		goto out;
	}

	err = dir_recovery_read_page(sbi, r->dir_tag, r->page_idx, page_buf);
	if (err)
		goto out;

	/* The entry without the slack behind its hidden tag */
	{
		uint32_t tnum_le = ADVFS_W32(r->child_tag);
		uint32_t seq_le = ADVFS_W32(r->child_seq);
		uint16_t sz16_le = ADVFS_W16((uint16_t)entry_sz);
		uint16_t nc16_le = ADVFS_W16(r->namecount);

		memcpy(ent + 0, &tnum_le, 4);
		memcpy(ent + 4, &sz16_le, 2);
		memcpy(ent + 6, &nc16_le, 2);
		memcpy(ent + 8, r->name, r->namecount);
		memcpy(ent + tag_off, &tnum_le, 4);
		memcpy(ent + tag_off + 4, &seq_le, 4);
	}

	/* Write entry at recorded offset (idempotent — absolute values) */
	ep = page_buf + r->entry_offset;

	if (r->version == 1) {
		/* The record does not say how much of the page the insert
		 * took. A free entry that is still in place tells. */
		uint32_t half = ADVFS_PGSZ / 2;
		uint32_t etag;
		uint16_t esz;

		memcpy(&etag, ep, 4);
		memcpy(&esz, ep + 4, 2);
		slot_sz = ADVFS_R16(esz);
		if (etag != 0 || slot_sz < entry_sz) {
			/* Anything else means that the insert reached the
			 * disk, in full or, if the entry lies across the
			 * two blocks of the page, with its first part. */
			if (r->entry_offset < half &&
			    r->entry_offset + ent_len > half &&
			    !memcmp(ep, ent, half - r->entry_offset)) {
				memcpy(ep, ent, ent_len);
				err = dir_recovery_write_page(sbi, r->dir_tag,
				    r->page_idx, page_buf);
			}
			goto out;
		}
	} else {
		slot_sz = r->slot_size;
	}
	if (slot_sz < entry_sz ||
	    slot_sz > ADVFS_DIR_USABLE_SZ - r->entry_offset) {
		err = -EUCLEAN;
		goto out;
	}

	memset(ep, 0, slot_sz);
	memcpy(ep, ent, ent_len);

	/* What the slot had more than the entry needs is a free entry.
	 * The page behind the slot is not part of the insert: it can hold
	 * entries that no record in the log brings back. */
	if (slot_sz - entry_sz >= ADVFS_DIR_ENTRY_MIN) {
		uint16_t rem_sz = ADVFS_W16((uint16_t)(slot_sz - entry_sz));

		memcpy(ep + entry_sz + 4, &rem_sz, 2);
	}

	err = dir_recovery_write_page(sbi, r->dir_tag, r->page_idx, page_buf);
out:
	kfree(ent);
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

	err = dir_rec_check(r, len);
	if (err)
		return err;
	if (r->namecount > ADVFS_DIR_MAX_NAME)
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

	err = dir_rec_check(r, len);
	if (err)
		return err;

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
		redo.version = 2;
		redo.slot_size = found_sz;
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
		undo.version = 2;
		undo.slot_size = found_entry_sz;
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

	/* An empty directory has two links (its name and "."), and rmdir
	 * removes both. */
	if (S_ISDIR(inode->i_mode))
		clear_nlink(inode);
	else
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

		/* advfs_write_inode() writes these mcells under xt_lock.
		 * Once they are freed they can be another file's, so the
		 * lock is held until tag.num says that they are gone. */
		mutex_lock(&ii->xt_lock);

		ferr = advfs_ftx_start(sbi, FTX_NILH, &free_handle);
		if (ferr) {
			pr_warn_ratelimited("unlink eager-free start failed (%d)\n",
			    dir->i_sb->s_id, ferr);
			goto out_unlock;
		}

		ferr = advfs_tag_free(dir->i_sb, &free_handle, &tag);
		if (ferr) {
			pr_warn_ratelimited("unlink eager-free tag_free failed (%d)\n",
			    dir->i_sb->s_id, ferr);
			advfs_ftx_fail(sbi, &free_handle);
			goto out_unlock;
		}

		ferr = advfs_mcell_free(dir->i_sb, &free_handle,
		    ii->primary_mcid);
		if (ferr) {
			pr_warn_ratelimited("unlink eager-free mcell_free failed (%d)\n",
			    dir->i_sb->s_id, ferr);
			advfs_ftx_fail(sbi, &free_handle);
			goto out_unlock;
		}

		ferr = advfs_ftx_done(sbi, &free_handle, FTA_FS_REMOVE_V1,
		    NULL, 0, NULL, 0);
		if (ferr) {
			pr_warn_ratelimited("unlink eager-free commit failed (%d)\n",
			    dir->i_sb->s_id, ferr);
			goto out_unlock;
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

		advfs_xtra_free(dir->i_sb, ii, tag.num);
out_unlock:
		mutex_unlock(&ii->xt_lock);
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_mkdir / advfs_rmdir                                          */
/* ------------------------------------------------------------------ */

/* Write one entry at buf. Returns the entry size. */
static uint32_t advfs_dir_put_entry(uint8_t *buf, const char *name,
    uint32_t namelen, advfs_tag_t tag)
{
	uint32_t tag_off = ADVFS_DIR_ENTRY_TAG_OFF(namelen);
	uint32_t entry_sz = tag_off + sizeof(advfs_tag_t);
	uint32_t num_le = ADVFS_W32(tag.num);
	uint32_t seq_le = ADVFS_W32(tag.seq);
	uint16_t sz_le = ADVFS_W16((uint16_t)entry_sz);
	uint16_t nc_le = ADVFS_W16((uint16_t)namelen);

	memcpy(buf + 0, &num_le, 4);
	memcpy(buf + 4, &sz_le, 2);
	memcpy(buf + 6, &nc_le, 2);
	memcpy(buf + 8, name, namelen);
	memcpy(buf + tag_off, &num_le, 4);
	memcpy(buf + tag_off + 4, &seq_le, 4);
	return entry_sz;
}

/*
 * Give a new directory its first page: ".", ".." and one free entry that
 * covers the rest. Same layout as write_rootdir_page() in mkfs.
 *
 * The inode must not be reachable by name yet. On error the caller drops
 * the inode with nlink 0, and evict frees the page through the extent map.
 */
static int advfs_dir_init_page(struct inode *inode, struct inode *parent)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_inode_info *ii = ADVFS_I(inode);
	/* Journal replay of directory entries only knows volume 1, where
	 * the mcell lives too. */
	struct advfs_volume *vol = advfs_vol1(ADVFS_SB(sb));
	advfs_kern_extent_t *xt;
	advfs_dir_block_t trailer;
	uint32_t vdblk, off, last;
	uint16_t free_le;
	uint8_t *page;
	int err;

	page = kzalloc(ADVFS_PGSZ, GFP_NOFS);
	if (!page)
		return -ENOMEM;

	err = advfs_extent_alloc_vol(sb, vol, NULL, 1, &vdblk);
	if (err)
		goto out;

	mutex_lock(&ii->xt_lock);
	xt = rcu_dereference_protected(ii->xt, lockdep_is_held(&ii->xt_lock));
	if (WARN_ON_ONCE(!xt || ii->xt_capacity < 2 || ii->xt_count >= 2)) {
		mutex_unlock(&ii->xt_lock);
		advfs_extent_free_vol(sb, vol, NULL, vdblk, 1);
		err = -EUCLEAN;
		goto out;
	}
	xt[0].bfPage = 0;
	xt[0].vdBlk = vdblk;
	xt[0].vdIndex = vol->vd_index;
	xt[1].bfPage = 1;
	xt[1].vdBlk = ADVFS_XTNT_TERM;
	xt[1].vdIndex = 0;
	WRITE_ONCE(ii->xt_count, 2);
	mutex_unlock(&ii->xt_lock);

	last = advfs_dir_put_entry(page, ".", 1, ii->tag);
	off = last + advfs_dir_put_entry(page + last, "..", 2,
	    ADVFS_I(parent)->tag);
	free_le = ADVFS_W16((uint16_t)(ADVFS_DIR_USABLE_SZ - off));
	memcpy(page + off + 4, &free_le, 2);

	trailer.lastEntry_offset = ADVFS_W32(last);
	trailer.largestFreeSpace = ADVFS_W32(ADVFS_DIR_USABLE_SZ - off);
	trailer.pageType = ADVFS_W32(ADVFS_DIR_PAGE_SEQ);
	memcpy(page + ADVFS_DIR_BLOCK_OFF, &trailer, sizeof(trailer));

	if (vol->io.write(vol->io.ctx, (uint64_t)vdblk * ADVFS_PGSZ,
	    page, ADVFS_PGSZ) != ADVFS_E_OK) {
		err = -EIO;
		goto out;
	}

	i_size_write(inode, ADVFS_PGSZ);
	inode->i_blocks = ADVFS_PGSZ / 512;
out:
	kfree(page);
	return err;
}

/*
 * The directory is complete on disk before its name is added, so a crash
 * in between leaks an unnamed directory but never leaves a broken one.
 */
static int advfs_do_mkdir(struct mnt_idmap *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
{
	struct super_block *sb = dir->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle handle;
	advfs_tag_t tag;
	advfs_mcell_id_t mcid;
	struct inode *inode;
	struct timespec64 now;
	int err;

	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		return err;
	err = advfs_tag_alloc(sb, &handle, &tag);
	if (!err)
		err = advfs_mcell_alloc(sb, &handle, tag, &mcid);
	if (err) {
		advfs_ftx_fail(sbi, &handle);
		return err;
	}
	err = advfs_ftx_done(sbi, &handle, FTA_FS_CREATE_V1,
	    NULL, 0, NULL, 0);
	if (err)
		return err;

	inode = advfs_iget(sb, tag);
	if (IS_ERR(inode)) {
		/* Nothing names the tag yet, so nothing else can free it */
		if (!advfs_ftx_start(sbi, FTX_NILH, &handle)) {
			err = advfs_tag_free(sb, &handle, &tag);
			if (!err)
				err = advfs_mcell_free(sb, &handle, mcid);
			if (err)
				advfs_ftx_fail(sbi, &handle);
			else
				advfs_ftx_done(sbi, &handle, FTA_FS_REMOVE_V1,
				    NULL, 0, NULL, 0);
		}
		return PTR_ERR(inode);
	}

	/* The new mcell has mode 0, so iget could not tell this is a
	 * directory: set the operations and lock class here. */
	inode_init_owner(idmap, inode, dir, mode | S_IFDIR);
	inode->i_op = &advfs_dir_iops;
	inode->i_fop = &advfs_dir_fops;
	lockdep_annotate_inode_mutex_key(inode);
	set_nlink(inode, 2);
	now = current_time(inode);
	inode_set_atime_to_ts(inode, now);
	inode_set_mtime_to_ts(inode, now);
	inode_set_ctime_to_ts(inode, now);

	err = advfs_dir_init_page(inode, dir);
	if (err)
		goto discard;

	/* Log the mode and extent map ahead of any entry in this directory:
	 * replaying an entry looks the page up through that map. */
	err = advfs_write_inode(inode, NULL);
	if (err)
		goto discard;

	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		goto discard;
	err = advfs_dir_add_entry(dir, &handle, dentry->d_name.name,
	    dentry->d_name.len, tag);
	if (err) {
		advfs_ftx_fail(sbi, &handle);
		goto discard;
	}
	err = advfs_ftx_done(sbi, &handle, FTA_FS_CREATE_V1,
	    NULL, 0, NULL, 0);
	if (err)
		goto discard;

	inc_nlink(dir);
	inode_set_mtime_to_ts(dir, inode_set_ctime_to_ts(dir, now));
	mark_inode_dirty(dir);

	d_instantiate(dentry, inode);
	return 0;

discard:
	clear_nlink(inode);
	iput(inode);
	return err;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
static struct dentry *advfs_mkdir(struct mnt_idmap *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
{
	return ERR_PTR(advfs_do_mkdir(idmap, dir, dentry, mode));
}
#else
static int advfs_mkdir(struct mnt_idmap *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
{
	return advfs_do_mkdir(idmap, dir, dentry, mode);
}
#endif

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

		if (advfs_read_dir_page(dir, pg, buf)) {
			empty = false;	/* fail safe, as above */
			break;
		}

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

/* Point ".." of a directory that moves to another parent at that parent. */
static int advfs_dir_set_parent(struct inode *inode,
    struct advfs_ftx_handle *handle, struct inode *parent)
{
	struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	const advfs_dir_entry_t *e;
	advfs_kern_extent_t *kxt;
	advfs_dir_iter_t it;
	struct advfs_volume *vol = NULL;
	struct advfs_ftx_handle child;
	struct ftx_dir_rec redo;
	struct buffer_head *bh;
	uint32_t vdblk = 0, off, size;
	uint16_t size_le;
	uint8_t *page;
	int err;

	/* Directories from before mkdir allocated a page have no ".." */
	if (advfs_dir_page_count(ii) == 0)
		return 0;

	rcu_read_lock();
	kxt = advfs_kern_extent_lookup(rcu_dereference(ii->xt),
	    READ_ONCE(ii->xt_count), 0);
	if (kxt) {
		vdblk = kxt->vdBlk;
		vol = advfs_extent_volume(sbi, kxt->vdIndex);
	}
	rcu_read_unlock();
	if (!vol)
		return -EUCLEAN;

	bh = advfs_ftx_pin_page(sbi, handle, vol->bdev, vdblk);
	if (!bh)
		return -EIO;
	page = advfs_ftx_pin_buf(handle, bh);
	if (!page)
		return -EIO;

	advfs_dir_iter_init(&it, page);
	while ((e = advfs_dir_iter_next(&it)) != NULL) {
		if (ADVFS_R32(e->tag_num) == 0 ||
		    ADVFS_R16(e->namecount) != 2 ||
		    e->name[0] != '.' || e->name[1] != '.')
			continue;
		off = it.offset - ADVFS_R16(e->size);
		size = ADVFS_R16(e->size);
		if (size < ADVFS_DIR_ENTRY_TAG_OFF(2) + sizeof(advfs_tag_t))
			return -EUCLEAN;
		advfs_dir_put_entry(page + off, "..", 2,
		    ADVFS_I(parent)->tag);
		/* The entry can be padded: keep its size, or the iterator
		 * would go on inside the padding */
		size_le = ADVFS_W16((uint16_t)size);
		memcpy(page + off + 4, &size_le, 2);
		advfs_ftx_mark_dirty(handle, bh);

		/* Replayed as an insert that takes exactly this entry */
		memset(&redo, 0, sizeof(redo));
		redo.version = 2;
		redo.slot_size = size;
		redo.dir_tag = ii->tag.num;
		redo.entry_offset = off;
		redo.entry_size = (uint16_t)size;
		redo.namecount = 2;
		redo.child_tag = ADVFS_I(parent)->tag.num;
		redo.child_seq = ADVFS_I(parent)->tag.seq;
		memcpy(redo.name, "..", 2);

		err = advfs_ftx_start(sbi, handle, &child);
		if (err)
			return err;
		return advfs_ftx_done(sbi, &child, FTA_FS_INSERT_V1,
		    &redo, sizeof(redo), NULL, 0);
	}
	return -EUCLEAN;
}

static int advfs_rename(struct mnt_idmap *idmap,
    struct inode *old_dir, struct dentry *old_dentry,
    struct inode *new_dir, struct dentry *new_dentry,
    unsigned int flags)
{
	struct advfs_sb_info *sbi = ADVFS_SB(old_dir->i_sb);
	struct advfs_ftx_handle root_handle;
	struct inode *old_inode = d_inode(old_dentry);
	struct inode *new_inode = d_inode(new_dentry);
	bool is_dir = S_ISDIR(old_inode->i_mode);
	int err;

	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;

	if (is_dir && new_inode && !advfs_dir_is_empty(new_inode))
		return -ENOTEMPTY;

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

	if (is_dir && old_dir != new_dir) {
		err = advfs_dir_set_parent(old_inode, &root_handle, new_dir);
		if (err)
			goto fail;
	}

	err = advfs_ftx_done(sbi, &root_handle, FTA_FS_REMOVE_V1,
	    NULL, 0, NULL, 0);
	if (err)
		return err;

	if (new_inode) {
		if (is_dir) {
			clear_nlink(new_inode);
			drop_nlink(new_dir);
		} else {
			drop_nlink(new_inode);
		}
		mark_inode_dirty(new_inode);
	}
	if (is_dir && old_dir != new_dir) {
		drop_nlink(old_dir);
		inc_nlink(new_dir);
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
