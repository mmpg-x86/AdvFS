// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_ftx.c -- FTX operational transaction engine.
 *
 * Phase 3.1a: in-memory transaction lifecycle (start/done/fail/pin_page).
 * Uses Phase 2 physical journal as bridge for persistence.
 * Phase 3.1b replaces the bridge with Tru64 log format.
 *
 * Locking: txn_lock is held across a root transaction, so there is one
 * transaction at a time. ftx_lock (level 3) held only during slot
 * alloc/free. Slots owned by calling thread.
 */

#include "advfs_internal.h"

/* ------------------------------------------------------------------ */
/* Agent registration (global, not per-mount)                         */
/* ------------------------------------------------------------------ */

/*
 * advfs_ftx_register_agent -- register redo/undo/rootdone callbacks.
 *
 * CONTRACT: redo and undo callbacks MUST use advfs_io_ops_t (io.read /
 * io.write) for all disk I/O, never buffer_head directly.  This is
 * required because the FTX commit path writes pinned pages as two
 * separate 4K buffer_heads (on x86_64 where ADVFS_PGSZ > PAGE_SIZE).
 * A crash between the two mark_buffer_dirty calls leaves a torn page.
 * Recovery replays the redo via io.read which always returns the full
 * 8K page, making the torn state self-healing.  If a callback used
 * buffer_head directly, it would see only one 4K half and produce
 * incorrect results.
 */
int advfs_ftx_register_agent(struct advfs_ftx_state *ftx,
    uint32_t agent_id, const char *name,
    advfs_ftx_redo_fn redo_fn, advfs_ftx_undo_fn undo_fn,
    advfs_ftx_rootdone_fn rootdone_fn)
{
	if (agent_id >= ADVFS_FTX_MAX_AGENTS)
		return -EINVAL;
	if (ftx->agents[agent_id].redo_fn)
		return -EEXIST;

	ftx->agents[agent_id].agent_id = agent_id;
	ftx->agents[agent_id].name = name;
	ftx->agents[agent_id].redo_fn = redo_fn;
	ftx->agents[agent_id].undo_fn = undo_fn;
	ftx->agents[agent_id].rootdone_fn = rootdone_fn;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Per-mount init/destroy                                             */
/* ------------------------------------------------------------------ */

int advfs_ftx_init(struct advfs_sb_info *sbi)
{
	struct advfs_ftx_state *ftx = &sbi->ftx;
	uint32_t i;

	mutex_init(&ftx->txn_lock);
	mutex_init(&ftx->ftx_lock);
	for (i = 0; i < FTX_MAX_SLOTS; i++) {
		ftx->slots[i].slot_id = i;
		ftx->slots[i].active = false;
	}
	ftx->next_txn_id = 1;
	ftx->initialized = true;
	return 0;
}

void advfs_ftx_destroy(struct advfs_sb_info *sbi)
{
	struct advfs_ftx_state *ftx = &sbi->ftx;
	uint32_t i;

	if (!ftx->initialized)
		return;

	for (i = 0; i < FTX_MAX_SLOTS; i++) {
		ADVFS_ASSERT(!ftx->slots[i].active);
	}

	ftx->initialized = false;
}

/* ------------------------------------------------------------------ */
/* Slot allocation                                                    */
/* ------------------------------------------------------------------ */

static struct advfs_ftx_slot *
alloc_slot(struct advfs_ftx_state *ftx)
{
	uint32_t i;

	for (i = 0; i < FTX_MAX_SLOTS; i++) {
		if (!ftx->slots[i].active) {
			struct advfs_ftx_slot *s = &ftx->slots[i];

			memset(s, 0, sizeof(*s));
			s->slot_id = i;
			s->txn_id = ftx->next_txn_id++;
			s->active = true;
			return s;
		}
	}
	return NULL;
}

static void
free_slot(struct advfs_ftx_state *ftx, struct advfs_ftx_slot *slot)
{
	slot->active = false;
}

static void
free_records(struct advfs_ftx_slot *slot)
{
	uint32_t i;

	for (i = 0; i < slot->nr_records; i++) {
		kfree(slot->records[i].redo_data);
		kfree(slot->records[i].undo_data);
	}
	slot->nr_records = 0;

	kfree(slot->rootdone_data);
	slot->rootdone_data = NULL;
	slot->rootdone_len = 0;
}

/*
 * End of a root transaction, committed or not. Allocations inside one must
 * not enter filesystem reclaim: evicting an inode there starts a transaction.
 */
static void
ftx_end(struct advfs_sb_info *sbi, struct advfs_ftx_slot *slot)
{
	unsigned int nofs_flags = slot->nofs_flags;

	free_records(slot);
	mutex_lock(&sbi->ftx.ftx_lock);
	free_slot(&sbi->ftx, slot);
	mutex_unlock(&sbi->ftx.ftx_lock);

	memalloc_nofs_restore(nofs_flags);
	mutex_unlock(&sbi->ftx.txn_lock);
}

/* Release a single pin: free merged buffer, brelse both bh's.
 * NULLs all pointers for use-after-free safety. */
static void
release_pin(struct advfs_ftx_pin *p)
{
	kfree(p->merged);
	p->merged = NULL;
	brelse(p->bh);
	p->bh = NULL;
	if (p->bh2) {
		brelse(p->bh2);
		p->bh2 = NULL;
	}
}

/*
 * Release pins after FTX abort (ftx_fail path).
 *
 * D1 fix (review): undo callbacks may have written to disk via io.write
 * (raw block I/O), bypassing the buffer cache.  The pinned buffer_heads
 * still sit in the page cache with potentially stale modified data that
 * was never marked dirty.  Without clearing uptodate, the next __bread
 * of that block returns the stale in-memory buffer instead of re-reading
 * the io.write-restored on-disk state.
 *
 * NOTE: one review disagrees this is a real bug (argues undo is a harmless
 * no-op double-write of already-correct on-disk data).  Another review says it
 * IS a corruption vector.  We add clear_buffer_uptodate defensively —
 * it is correct regardless of who is right: if the on-disk state matches
 * the buffer, the re-read just returns the same data; if it doesn't, the
 * re-read returns the correct on-disk state.
 */
static void
release_pins_clean(struct advfs_ftx_slot *slot)
{
	uint32_t i;

	for (i = 0; i < slot->nr_pins; i++) {
		struct advfs_ftx_pin *p = &slot->pins[i];

		kfree(p->merged);
		p->merged = NULL;
		clear_buffer_uptodate(p->bh);
		brelse(p->bh);
		p->bh = NULL;
		if (p->bh2) {
			clear_buffer_uptodate(p->bh2);
			brelse(p->bh2);
			p->bh2 = NULL;
		}
	}
	slot->nr_pins = 0;
}

/* ------------------------------------------------------------------ */
/* Transaction lifecycle                                              */
/* ------------------------------------------------------------------ */

int advfs_ftx_start(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *parent,
    struct advfs_ftx_handle *handle_out)
{
	struct advfs_ftx_state *ftx = &sbi->ftx;

	memset(handle_out, 0, sizeof(*handle_out));

	if (parent == FTX_NILH) {
		/* Root transaction: allocate slot */
		struct advfs_ftx_slot *slot;
		unsigned int nofs_flags;

		mutex_lock(&ftx->txn_lock);
		nofs_flags = memalloc_nofs_save();

		mutex_lock(&ftx->ftx_lock);
		slot = alloc_slot(ftx);
		mutex_unlock(&ftx->ftx_lock);

		if (!slot) {
			memalloc_nofs_restore(nofs_flags);
			mutex_unlock(&ftx->txn_lock);
			return -EBUSY;	/* all FTX slots in use */
		}

		slot->nofs_flags = nofs_flags;
		handle_out->slot = slot;
		handle_out->level = 0;
		return 0;
	}

	/* Child transaction */
	if (parent->slot->cur_level + 1 >= FTX_MX_NEST) {
		ADVFS_ASSERT(0);	/* nesting too deep */
		return -ENOMEM;
	}

	handle_out->slot = parent->slot;
	handle_out->level = parent->slot->cur_level + 1;
	parent->slot->cur_level++;
	parent->slot->open_children++;
	return 0;
}

static int
buffer_record(struct advfs_ftx_slot *slot, uint32_t agent_id,
    uint32_t level, const void *redo, uint32_t redo_len,
    const void *undo, uint32_t undo_len)
{
	struct advfs_ftx_rec *rec;

	if (slot->nr_records >= FTX_MAX_RECORDS)
		return -ENOMEM;

	rec = &slot->records[slot->nr_records++];
	rec->agent_id = agent_id;
	rec->level = level;
	rec->redo_data = NULL;
	rec->redo_len = 0;
	rec->undo_data = NULL;
	rec->undo_len = 0;

	if (redo && redo_len > 0) {
		rec->redo_data = kmalloc(redo_len, GFP_NOFS);
		if (!rec->redo_data) {
			slot->nr_records--;
			return -ENOMEM;
		}
		memcpy(rec->redo_data, redo, redo_len);
		rec->redo_len = redo_len;
	}

	if (undo && undo_len > 0) {
		rec->undo_data = kmalloc(undo_len, GFP_NOFS);
		if (!rec->undo_data) {
			kfree(rec->redo_data);
			rec->redo_data = NULL;
			slot->nr_records--;
			return -ENOMEM;
		}
		memcpy(rec->undo_data, undo, undo_len);
		rec->undo_len = undo_len;
	}

	return 0;
}

/* Write pinned pages to final locations */
static void
ftx_apply_pins(struct advfs_ftx_slot *slot)
{
	uint32_t i;

	for (i = 0; i < slot->nr_pins; i++) {
		struct advfs_ftx_pin *p = &slot->pins[i];

		if (p->dirty && p->merged) {
			/* Copy merged 8K buffer back to the bh, or to both
			 * bh halves if the page spans two blocks.
			 *
			 * Torn-write note: if the system crashes between
			 * the two mark_buffer_dirty calls, only the first
			 * 4K half reaches disk.  This is safe because the
			 * FTX log was already committed (advfs_log_commit_
			 * transaction completed above) — recovery replays
			 * redo records via the appropriate FTA callback.
			 * All FTX redo/undo callbacks MUST use
			 * advfs_io_ops_t (io.read/io.write) for I/O, not
			 * buffer_head — this guarantees full 8K page reads
			 * during recovery.  The torn state is self-healing.
			 */
			uint32_t bsz = p->bh->b_size;

			memcpy(p->bh->b_data, p->merged, bsz);
			mark_buffer_dirty(p->bh);
			if (p->bh2) {
				memcpy(p->bh2->b_data,
				    p->merged + bsz, bsz);
				mark_buffer_dirty(p->bh2);
			}
		} else if (p->dirty) {
			mark_buffer_dirty(p->bh);
		}

		release_pin(p);
	}
	slot->nr_pins = 0;
}

int advfs_ftx_done(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle, uint32_t agent_id,
    const void *redo_rec, uint32_t redo_len,
    const void *undo_rec, uint32_t undo_len)
{
	struct advfs_ftx_slot *slot = handle->slot;
	int err;

	handle->agent_id = agent_id;
	handle->done = true;

	/* Buffer this level's records */
	err = buffer_record(slot, agent_id, handle->level,
	    redo_rec, redo_len, undo_rec, undo_len);
	if (err) {
		/* A root transaction ends here whatever happens; the caller
		 * of a child fails the root. */
		if (handle->level == 0)
			advfs_ftx_fail(sbi, handle);
		return err;
	}

	if (handle->level > 0) {
		/* Child: just buffer, parent's level restored */
		slot->cur_level--;
		slot->open_children--;
		return 0;
	}

	/* ROOT COMMIT */
	ADVFS_ASSERT(slot->open_children == 0);

	/*
	 * Batch-commit all records + commit marker + flush atomically.
	 * advfs_log_commit_transaction holds log_lock internally across
	 * the entire sequence, preventing record interleaving between
	 * concurrent ftx_done calls (review R2 fix).
	 */
	err = advfs_log_commit_transaction(sbi, slot->txn_id,
	    slot->records, slot->nr_records, ftx_apply_pins, slot);
	if (err)
		goto commit_fail;

	goto commit_ok;

commit_fail:
	release_pins_clean(slot);
	ftx_end(sbi, slot);
	return -EIO;

commit_ok:

	/* Dispatch root-done callback */
	if (slot->rootdone_agent_id > 0 &&
	    slot->rootdone_agent_id < ADVFS_FTX_MAX_AGENTS) {
		struct advfs_ftx_agent *ag =
		    &sbi->ftx.agents[slot->rootdone_agent_id];
		if (ag->rootdone_fn)
			ag->rootdone_fn(sbi->sb,
			    slot->rootdone_data, slot->rootdone_len);
	}

	ftx_end(sbi, slot);
	return 0;
}

int advfs_ftx_fail(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle)
{
	struct advfs_ftx_slot *slot = handle->slot;
	uint32_t i;

	/*
	 * R6 fix (review): level-aware abort.
	 *
	 * Child transactions (level > 0) share the parent's slot.
	 * If we destroy the slot here, the parent's subsequent ftx_fail
	 * is a use-after-free on the (possibly reallocated) slot.
	 *
	 * For children: undo only this level's records, unwind nesting,
	 * and return.  The parent's ftx_fail (or ftx_done → commit_fail)
	 * handles pins and slot cleanup.
	 *
	 * For root (level == 0): full cleanup as before.
	 */
	if (handle->level > 0) {
		/* Child abort: undo records at this level, remove them */
		for (i = slot->nr_records; i > 0; i--) {
			struct advfs_ftx_rec *rec = &slot->records[i - 1];

			if (rec->level < handle->level)
				break;	/* reached parent's records, stop */

			if (rec->agent_id < ADVFS_FTX_MAX_AGENTS) {
				struct advfs_ftx_agent *ag =
				    &sbi->ftx.agents[rec->agent_id];
				if (ag->undo_fn && rec->undo_data)
					ag->undo_fn(sbi->sb,
					    rec->undo_data, rec->undo_len);
			}

			kfree(rec->redo_data);
			kfree(rec->undo_data);
			rec->redo_data = NULL;
			rec->undo_data = NULL;
			slot->nr_records--;
		}

		/* Restore nesting state (mirrors ftx_done child path) */
		slot->cur_level--;
		slot->open_children--;
		return 0;
	}

	/* Root abort: undo everything, release pins, free slot */
	for (i = slot->nr_records; i > 0; i--) {
		struct advfs_ftx_rec *rec = &slot->records[i - 1];

		if (rec->agent_id < ADVFS_FTX_MAX_AGENTS) {
			struct advfs_ftx_agent *ag =
			    &sbi->ftx.agents[rec->agent_id];
			if (ag->undo_fn && rec->undo_data)
				ag->undo_fn(sbi->sb,
				    rec->undo_data, rec->undo_len);
		}
	}

	/* Release pinned pages WITHOUT marking dirty */
	release_pins_clean(slot);

	ftx_end(sbi, slot);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Pin-page                                                           */
/* ------------------------------------------------------------------ */

/*
 * advfs_ftx_pin_page -- pin an AdvFS page (8K) for modification.
 *
 * When ADVFS_PGSZ > sb->s_blocksize (e.g. 8K pages with 4K blocks on
 * x86_64), the page spans two linux blocks.  This function pins both
 * blocks and allocates a merged 8K buffer.  Callers MUST use the
 * returned buffer_head's b_data only for the first s_blocksize bytes;
 * for full-page access, use pin->merged via advfs_ftx_pin_buf().
 *
 * On commit, the merged buffer is split back into both buffer_heads
 * and both are marked dirty.
 */
struct buffer_head *advfs_ftx_pin_page(
    struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle,
    struct block_device *bdev, uint32_t blk)
{
	struct advfs_ftx_slot *slot = handle->slot;
	struct super_block *sb = sbi->sb;
	struct buffer_head *bh, *bh2 = NULL;
	uint8_t *merged = NULL;
	uint64_t off = (uint64_t)blk * ADVFS_PGSZ;
	uint32_t i;
	uint32_t bsz = sb->s_blocksize;

	/* Check if already pinned (must compare both offset AND bdev —
	 * two volumes can have metadata at the same page offset). */
	for (i = 0; i < slot->nr_pins; i++) {
		if (slot->pins[i].disk_offset == off &&
		    slot->pins[i].bh->b_bdev == bdev)
			return slot->pins[i].bh;
	}

	if (slot->nr_pins >= FTX_MAX_PINS) {
		ADVFS_ASSERT(0);
		return NULL;
	}

	{
		sector_t lin = advfs_blk_to_lin(blk, sb);

		bh = __bread(bdev, lin, bsz);
		if (!bh)
			return NULL;

		/* Pin second half when AdvFS page spans two linux blocks.
		 * Only 2:1 ratio (8K page, 4K block) is supported.  Other
		 * ratios (e.g. 16K pages with 4K blocks) would need a loop
		 * over N blocks instead of this two-block fast path. */
		if (ADVFS_PGSZ > bsz) {
			/* C16 (review): hard error instead of WARN_ON_ONCE
			 * so subsequent calls don't silently misbehave. */
			if (ADVFS_PGSZ != 2 * bsz) {
				brelse(bh);
				return NULL;
			}

			bh2 = __bread(bdev, lin + 1, bsz);
			if (!bh2) {
				brelse(bh);
				return NULL;
			}
		} else if (bsz != ADVFS_PGSZ) {
			brelse(bh);
			return NULL;
		}

		/* The transaction works on a copy in every case: what it
		 * changes must not be in the buffer cache, where writeback
		 * can take it to disk, before the commit record is. */
		merged = kmalloc(ADVFS_PGSZ, GFP_NOFS);
		if (!merged) {
			brelse(bh2);
			brelse(bh);
			return NULL;
		}

		memcpy(merged, bh->b_data, bsz);
		if (bh2)
			memcpy(merged + bsz, bh2->b_data, bsz);
	}

	slot->pins[slot->nr_pins].bh = bh;
	slot->pins[slot->nr_pins].bh2 = bh2;
	slot->pins[slot->nr_pins].merged = merged;
	slot->pins[slot->nr_pins].disk_offset = off;
	slot->pins[slot->nr_pins].dirty = false;
	slot->nr_pins++;

	return bh;
}

/*
 * advfs_ftx_pin_buf -- return the full 8K page buffer for a pinned page.
 *
 * This is the private copy of the page that the transaction changes;
 * bh->b_data stays as it is until the commit.
 * Callers that need to access beyond the first s_blocksize bytes of
 * the AdvFS page MUST use this function instead of bh->b_data.
 *
 * TODO(v2): O(n) linear scan over pins on every call.  With FTX_MAX_PINS
 * == 16 this is acceptable, but a future redesign should return the
 * merged buffer directly from advfs_ftx_pin_page() to avoid repeated
 * lookups in write-heavy paths.
 */
void *advfs_ftx_pin_buf(struct advfs_ftx_handle *handle,
    struct buffer_head *bh)
{
	struct advfs_ftx_slot *slot = handle->slot;
	uint32_t i;

	for (i = 0; i < slot->nr_pins; i++) {
		if (slot->pins[i].bh == bh)
			return slot->pins[i].merged;
	}
	/* bh was not pinned by this transaction — programming error.
	 * Return NULL instead of bh->b_data: the 4K buffer is wrong
	 * for 8K AdvFS pages on x86_64, and returning it after WARN
	 * re-introduces the Bug 3 class OOB on second call.
	 * Callers must check for NULL return (R2: review H1). */
	ADVFS_ASSERT(0);
	return NULL;
}

void advfs_ftx_mark_dirty(struct advfs_ftx_handle *handle,
    struct buffer_head *bh)
{
	struct advfs_ftx_slot *slot = handle->slot;
	uint32_t i;

	for (i = 0; i < slot->nr_pins; i++) {
		if (slot->pins[i].bh == bh) {
			slot->pins[i].dirty = true;
			return;
		}
	}
	ADVFS_ASSERT(0);	/* bh not pinned */
}

int advfs_ftx_set_rootdone(struct advfs_ftx_handle *handle,
    uint32_t agent_id, const void *rec, uint32_t len)
{
	struct advfs_ftx_slot *slot = handle->slot;

	kfree(slot->rootdone_data);
	slot->rootdone_data = NULL;

	if (rec && len > 0) {
		slot->rootdone_data = kmalloc(len, GFP_NOFS);
		if (!slot->rootdone_data)
			return -ENOMEM;
		memcpy(slot->rootdone_data, rec, len);
		slot->rootdone_len = len;
	}
	slot->rootdone_agent_id = agent_id;
	return 0;
}
