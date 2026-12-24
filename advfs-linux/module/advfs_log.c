// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_log.c -- Tru64-compatible operational log with safe-page protocol.
 *
 * Phase 3.1b: replaces Phase 2 physical journal (full-page redo images)
 * with compact operational records (~50 bytes per agent operation).
 *
 * Approach: Phase 2 journal kept as separate system until all callers
 * migrated (3.1g). This file handles the NEW operational log only.
 * No mixing of Phase 2 and Phase 3 records on same pages.
 *
 * Safe-page protocol: stamps thisPageLSN into first word of each 512B
 * sector to detect torn writes. Mandatory per 6-reviewer consensus.
 */

#include "advfs_internal.h"

/* ------------------------------------------------------------------ */
/* Safe-page protocol                                                 */
/* ------------------------------------------------------------------ */

void advfs_log_make_pg_safe(advfs_log_pg_t *pg)
{
	uint32_t lsn_val = pg->hdr.thisPageLSN.num;
	uint32_t *page_words = (uint32_t *)pg;
	int i;

	/* Save first word of sectors 1-15, replace with LSN */
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++) {
		uint32_t word_off = (i * ADVFS_BS_BLKSIZE) / 4;

		pg->trlr.lsnOverwriteVal[i - 1].num = page_words[word_off];
		page_words[word_off] = lsn_val;
	}
	pg->hdr.pgSafe = ADVFS_LOG_CLEAN;
}

void advfs_log_restore_pg(advfs_log_pg_t *pg)
{
	uint32_t *page_words = (uint32_t *)pg;
	int i;

	/* Restore saved words from trailer */
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++) {
		uint32_t word_off = (i * ADVFS_BS_BLKSIZE) / 4;

		page_words[word_off] = pg->trlr.lsnOverwriteVal[i - 1].num;
	}
	pg->hdr.pgSafe = ADVFS_LOG_DIRTY;
}

/* Verify safe-page LSN consistency. Returns true if page is valid. */
static bool
log_pg_is_valid(const advfs_log_pg_t *pg)
{
	const uint32_t *page_words = (const uint32_t *)pg;
	uint32_t lsn_val = pg->hdr.thisPageLSN.num;
	int i;

	if (pg->hdr.pgSafe != ADVFS_LOG_CLEAN)
		return false;
	if (lsn_val == 0)
		return false;

	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++) {
		uint32_t word_off = (i * ADVFS_BS_BLKSIZE) / 4;

		if (page_words[word_off] != lsn_val)
			return false;	/* torn write detected */
	}
	return true;
}

/* ------------------------------------------------------------------ */
/* Log page I/O                                                       */
/* ------------------------------------------------------------------ */

int advfs_log_read_page(struct advfs_sb_info *sbi, uint32_t pg_idx,
    advfs_log_pg_t *pg_out)
{
	struct advfs_volume *lv = advfs_log_vol(sbi);
	uint64_t off = (uint64_t)(sbi->journal.log_blk + pg_idx) * ADVFS_PGSZ;
	int rc;

	rc = lv->io.read(lv->io.ctx, off, pg_out, sizeof(*pg_out));
	if (rc != ADVFS_E_OK)
		return -EIO;

	if (!log_pg_is_valid(pg_out))
		return -EUCLEAN;

	advfs_log_restore_pg(pg_out);
	return 0;
}

static int advfs_log_write_page(struct advfs_sb_info *sbi, uint32_t pg_idx,
    advfs_log_pg_t *pg)
{
	struct advfs_volume *lv = advfs_log_vol(sbi);
	uint64_t off = (uint64_t)(sbi->journal.log_blk + pg_idx) * ADVFS_PGSZ;

	advfs_log_make_pg_safe(pg);

	if (!lv->io.write)
		return -EIO;
	if (lv->io.write(lv->io.ctx, off, pg, sizeof(*pg)) != ADVFS_E_OK)
		return -EIO;

	return 0;
}

/* ------------------------------------------------------------------ */
/* Log tail discovery                                                 */
/* ------------------------------------------------------------------ */

int advfs_log_find_tail(struct advfs_sb_info *sbi, uint32_t *tail_out)
{
	struct advfs_journal *j = &sbi->journal;
	struct advfs_volume *lv = advfs_log_vol(sbi);
	advfs_log_pg_t *pg;
	uint32_t p;
	uint32_t highest_lsn = 0;

	pg = kmalloc(sizeof(*pg), GFP_KERNEL);
	if (!pg)
		return -ENOMEM;

	/* Check page 0 first — clean shutdown writes marker here.
	 * Raw read (not log_read_page) because the clean marker has
	 * pgSafe=DIRTY and would fail safe-page validation. */
	{
		uint64_t off = (uint64_t)j->log_blk * ADVFS_PGSZ;
		int rc = lv->io.read(lv->io.ctx, off, pg, sizeof(*pg));

		if (rc == ADVFS_E_OK &&
		    pg->hdr.curLastRec == (int16_t)-1 &&
		    pg->hdr.pgType == ADVFS_PGT_FTXLOG &&
		    pg->hdr.pgSafe == ADVFS_LOG_DIRTY) {
			/* Clean log — start fresh from marker's LSN */
			*tail_out = 0;
			j->next_lsn = pg->hdr.thisPageLSN.num + 1;
			if (j->next_lsn == 0)
				j->next_lsn = 1;
			kfree(pg);
			return 0;
		}
	}

	/* Dirty log — scan for actual tail and track highest LSN */
	for (p = 0; p < j->log_pg_count; p++) {
		uint64_t off = (uint64_t)(j->log_blk + p) * ADVFS_PGSZ;
		int rc = lv->io.read(lv->io.ctx, off, pg, sizeof(*pg));

		if (rc != ADVFS_E_OK || !log_pg_is_valid(pg)) {
			*tail_out = p;
			j->next_lsn = highest_lsn + 1;
			if (j->next_lsn == 0)
				j->next_lsn = 1;
			kfree(pg);
			return 0;
		}

		if (pg->hdr.thisPageLSN.num > highest_lsn)
			highest_lsn = pg->hdr.thisPageLSN.num;
	}

	/* All pages valid (full log) — tail wraps to 0 */
	*tail_out = 0;
	j->next_lsn = highest_lsn + 1;
	if (j->next_lsn == 0)
		j->next_lsn = 1;
	kfree(pg);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Record writing                                                     */
/* ------------------------------------------------------------------ */

/*
 * Flush every volume: a transaction can change metadata on any of them, and
 * a commit record states which earlier commits are on disk (stable_lsn).
 */
static int advfs_log_flush(struct advfs_sb_info *sbi)
{
	uint32_t i;
	int err = 0;

	for (i = 1; i <= sbi->max_vd_index; i++) {
		struct advfs_volume *vol = advfs_extent_volume(sbi, i);

		if (vol && vol->io.flush &&
		    vol->io.flush(vol->io.ctx) != ADVFS_E_OK)
			err = -EIO;
	}
	return err;
}

/*
 * Internal: write one log record. Caller MUST hold j->log_lock.
 * The flush_after parameter triggers io->flush before returning.
 */
static int
advfs_log_write_record_locked(struct advfs_sb_info *sbi,
    uint32_t txn_id, uint32_t agent_id,
    const void *data, uint32_t data_len, bool is_redo,
    bool flush_after)
{
	struct advfs_journal *j = &sbi->journal;
	advfs_log_pg_t *pg;
	uint32_t payload_words, total_words;
	uint32_t *dest;
	int err;

	if (!j->active)
		return 0;

	payload_words = 2 + (data_len + 3) / 4;
	total_words = ADVFS_LOG_REC_HDR_WORDS + payload_words;

	if (total_words > ADVFS_DATA_WORDS_PG) {
		ADVFS_ASSERT(0);
		return -EINVAL;
	}

	pg = kmalloc(sizeof(*pg), GFP_NOFS);
	if (!pg)
		return -ENOMEM;

	memset(pg, 0, sizeof(*pg));
	pg->hdr.thisPageLSN.num = j->next_lsn;
	pg->hdr.pgType = ADVFS_PGT_FTXLOG;
	pg->hdr.curLastRec = 0;

	{
		advfs_log_rec_hdr_t *rh =
		    (advfs_log_rec_hdr_t *)&pg->data[0];

		memset(rh, 0, sizeof(*rh));
		rh->wordCnt = total_words;
		rh->clientWordCnt = payload_words;
		rh->lsn.num = j->next_lsn;
		rh->segment = 0;
	}

	dest = &pg->data[ADVFS_LOG_REC_HDR_WORDS];
	dest[0] = agent_id;
	dest[1] = is_redo ? 1 : 0;
	if (data_len > 0)
		memcpy(&dest[2], data, data_len);

	pg->hdr.curLastRec = 0;
	pg->trlr.pgType = ADVFS_PGT_FTXLOG;

	j->next_lsn++;

	err = advfs_log_write_page(sbi, j->tail_pg, pg);
	j->tail_pg = (j->tail_pg + 1) % j->log_pg_count;

	if (flush_after && !err)
		err = advfs_log_flush(sbi);

	kfree(pg);
	return err;
}

/*
 * advfs_log_write_record -- public wrapper, acquires log_lock.
 * Used by standalone callers (not ftx_done root commit).
 */
int advfs_log_write_record(struct advfs_sb_info *sbi,
    uint32_t txn_id, uint32_t agent_id,
    const void *data, uint32_t data_len, bool is_redo,
    bool flush_after)
{
	struct advfs_journal *j = &sbi->journal;
	int err;

	mutex_lock(&j->log_lock);
	err = advfs_log_write_record_locked(sbi, txn_id, agent_id,
	    data, data_len, is_redo, flush_after);
	mutex_unlock(&j->log_lock);
	return err;
}

/*
 * After an I/O error the log has a page missing, or a commit record that may
 * or may not be on disk, and with it a transaction that the caller is about
 * to drop from memory. Only recovery can tell which, so nothing more goes
 * into this log, and no clean marker either. Caller MUST hold j->log_lock.
 */
static void advfs_log_abort(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;

	if (!j->failed)
		pr_err("journal write failed, no further changes until the next mount\n",
		    sbi->sb->s_id);
	WRITE_ONCE(j->failed, true);
}

/*
 * Internal: write commit sentinel. Caller MUST hold j->log_lock.
 * Flushes to stable storage.
 */
static int
advfs_log_write_commit_locked(struct advfs_sb_info *sbi, uint32_t txn_id,
    uint32_t first_lsn)
{
	struct advfs_journal *j = &sbi->journal;
	uint32_t commit_data[ADVFS_LOG_COMMIT_WORDS];
	int err;

	if (!j->active)
		return 0;

	commit_data[0] = txn_id;
	commit_data[1] = 0xFFFFFFFFU;
	commit_data[2] = j->stable_lsn;
	commit_data[3] = first_lsn;

	err = advfs_log_write_record_locked(sbi, txn_id, 0,
	    commit_data, sizeof(commit_data), true, true);
	if (err)
		return err;

	/* The pages of every earlier commit were dirty before this flush
	 * started (advfs_log_commit_transaction), so they are on disk now.
	 * The pages of this commit are not. */
	j->stable_lsn = j->commit_lsn;
	j->commit_lsn = j->next_lsn - 1;
	return 0;
}

int advfs_log_write_commit(struct advfs_sb_info *sbi, uint32_t txn_id)
{
	struct advfs_journal *j = &sbi->journal;
	int err;

	mutex_lock(&j->log_lock);
	err = j->failed ? -EIO :
	    advfs_log_write_commit_locked(sbi, txn_id, j->next_lsn);
	if (err == -EIO)
		advfs_log_abort(sbi);
	mutex_unlock(&j->log_lock);
	return err;
}

/*
 * advfs_log_commit_transaction -- batch-write all records + commit + flush.
 *
 * Holds log_lock across the entire sequence to prevent interleaving
 * between concurrent ftx_done calls (review R2 fix). The lock scope is
 * entirely within this function — callers never manage log_lock.
 *
 * apply() puts the pages of the transaction into the buffer cache. It runs
 * under log_lock, so that the flush of the next commit covers them: recovery
 * relies on that to tell which commits it must not replay.
 */
int advfs_log_commit_transaction(struct advfs_sb_info *sbi,
    uint32_t txn_id,
    const struct advfs_ftx_rec *records, uint32_t nr_records,
    void (*apply)(struct advfs_ftx_slot *slot), struct advfs_ftx_slot *slot)
{
	struct advfs_journal *j = &sbi->journal;
	uint32_t i, first_lsn;
	int err = 0;

	/* Also when the log is closed already, during unmount */
	if (READ_ONCE(j->failed))
		return -EIO;
	if (!j->active) {
		apply(slot);
		return 0;
	}

	mutex_lock(&j->log_lock);
	if (READ_ONCE(j->failed)) {
		mutex_unlock(&j->log_lock);
		return -EIO;
	}
	first_lsn = j->next_lsn;

	for (i = 0; i < nr_records && !err; i++) {
		if (records[i].redo_data)
			err = advfs_log_write_record_locked(sbi, txn_id,
			    records[i].agent_id,
			    records[i].redo_data, records[i].redo_len,
			    true, false);
		if (!err && records[i].undo_data)
			err = advfs_log_write_record_locked(sbi, txn_id,
			    records[i].agent_id,
			    records[i].undo_data, records[i].undo_len,
			    false, false);
	}

	if (!err)
		err = advfs_log_write_commit_locked(sbi, txn_id, first_lsn);
	if (!err)
		apply(slot);
	else if (err == -EIO)
		advfs_log_abort(sbi);

	mutex_unlock(&j->log_lock);
	return err;
}

/* ------------------------------------------------------------------ */
/* Log lifecycle                                                      */
/* ------------------------------------------------------------------ */

/*
 * Zero a newly allocated log extent. The blocks can hold the journal of an
 * earlier filesystem, whose pages pass log_pg_is_valid() and would be
 * replayed onto this one.
 */
static int advfs_log_zero_extent(struct advfs_volume *lv, uint32_t log_blk,
    uint32_t log_pgs)
{
	advfs_log_pg_t *pg;
	uint32_t p;
	int err = 0;

	if (!lv->io.write)
		return -EIO;

	pg = kzalloc(sizeof(*pg), GFP_KERNEL);
	if (!pg)
		return -ENOMEM;

	for (p = 0; p < log_pgs; p++) {
		if (lv->io.write(lv->io.ctx,
		    (uint64_t)(log_blk + p) * ADVFS_PGSZ,
		    pg, sizeof(*pg)) != ADVFS_E_OK) {
			err = -EIO;
			break;
		}
	}
	kfree(pg);

	if (!err && lv->io.flush && lv->io.flush(lv->io.ctx) != ADVFS_E_OK)
		err = -EIO;
	return err;
}

/*
 * advfs_log_init -- discover or allocate the operational log.
 *
 * Reads RBMT cell 3 for an existing log extent. If not found, allocates
 * from SBM and updates RBMT. Then initializes the log state and finds
 * the write tail.
 *
 * Absorbs the log discovery logic from the deleted advfs_journal_init.
 */
#define ADVFS_LOG_DEFAULT_PGS	512

int advfs_log_init(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	struct advfs_volume *lv = advfs_log_vol(sbi);
	advfs_bmt_page_t *rbmt;
	const advfs_mcell_rec_t *xhdr;
	const advfs_extent_rec_t *xxr;
	int rc;

	/* Step 1: discover log extent from RBMT cell 3 */
	rbmt = kmalloc(sizeof(*rbmt), GFP_KERNEL);
	if (!rbmt)
		return -ENOMEM;

	rc = advfs_bmt_read_page(&lv->io, MSFS_RESERVED_BLKS, rbmt);
	if (rc != ADVFS_E_OK) {
		kfree(rbmt);
		return -EIO;
	}

	xhdr = advfs_mcell_find_rec(&rbmt->bsMCA[3], ADVFS_BSR_XTNTS);
	if (xhdr && xhdr->bCnt >=
	    sizeof(advfs_mcell_rec_t) + sizeof(advfs_extent_rec_t)) {
		xxr = (const advfs_extent_rec_t *)(xhdr + 1);
		if (ADVFS_R16(xxr->firstXtnt.xCnt) >= 2 &&
		    ADVFS_R32(xxr->firstXtnt.bsXA[0].vdBlk) != 0) {
			j->log_blk = ADVFS_R32(
			    xxr->firstXtnt.bsXA[0].vdBlk);
			j->log_pg_count = ADVFS_R32(
			    xxr->firstXtnt.bsXA[1].bfPage);
			kfree(rbmt);
			if (j->log_pg_count > 0)
				goto init_state;
		}
	}
	kfree(rbmt);

	/* Guard: if log extent was already set (from a previous mount that
	 * wrote RBMT but the check above failed due to stale read), don't
	 * re-allocate. Use the existing extent. */
	if (j->log_blk != 0 && j->log_pg_count != 0) {
		printk(KERN_WARNING
		    "advfs: log_init: RBMT check failed but log extent "
		    "already set at blk %u — using existing\n", j->log_blk);
		goto init_state;
	}

	/* Read-only mount: nothing to replay without a log extent, and
	 * nothing may be allocated for one. */
	if (sb_rdonly(sbi->sb) || !lv->io.write) {
		j->active = false;
		return 0;
	}

	/* Step 2: no log extent found — allocate from SBM */
	{
		static const uint32_t try_sizes[] = {
			ADVFS_LOG_DEFAULT_PGS, 256, 128, 64
		};
		advfs_bmt_page_t *rbmt2;
		advfs_extent_rec_t *xxr2;
		advfs_mcell_rec_t *xhdr2;
		uint32_t log_blk = 0, log_pgs = 0;
		int i;

		for (i = 0; i < (int)ARRAY_SIZE(try_sizes); i++) {
			rc = advfs_extent_alloc(sbi->sb,
			    try_sizes[i], &log_blk);
			if (rc == 0) {
				log_pgs = try_sizes[i];
				break;
			}
		}

		if (log_pgs == 0) {
			printk(KERN_WARNING
			    "advfs: no space for log, WAL disabled\n");
			j->active = false;
			return 0;
		}

		/* Must be on disk before RBMT cell 3 points at the extent */
		rc = advfs_log_zero_extent(lv, log_blk, log_pgs);
		if (rc) {
			advfs_extent_free(sbi->sb, log_blk, log_pgs);
			j->active = false;
			return rc;
		}

		/* Update RBMT cell 3 with the new log extent */
		rbmt2 = kmalloc(sizeof(*rbmt2), GFP_KERNEL);
		if (!rbmt2) {
			j->active = false;
			return -ENOMEM;
		}

		rc = advfs_bmt_read_page(&lv->io, MSFS_RESERVED_BLKS, rbmt2);
		if (rc != ADVFS_E_OK) {
			kfree(rbmt2);
			j->active = false;
			return -EIO;
		}

		xhdr2 = (advfs_mcell_rec_t *)advfs_mcell_find_rec(
		    &rbmt2->bsMCA[3], ADVFS_BSR_XTNTS);
		if (xhdr2) {
			xxr2 = (advfs_extent_rec_t *)(xhdr2 + 1);
			xxr2->firstXtnt.xCnt = ADVFS_W16(2);
			xxr2->firstXtnt.bsXA[0].bfPage = ADVFS_W32(0);
			xxr2->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(log_blk);
			xxr2->firstXtnt.bsXA[1].bfPage = ADVFS_W32(log_pgs);
			xxr2->firstXtnt.bsXA[1].vdBlk =
			    ADVFS_W32(ADVFS_XTNT_TERM);
		}

		if (!lv->io.write) {
			kfree(rbmt2);
			j->active = false;
			return 0;
		}
		rc = lv->io.write(lv->io.ctx,
		    (uint64_t)MSFS_RESERVED_BLKS * ADVFS_PGSZ,
		    rbmt2, sizeof(*rbmt2));
		kfree(rbmt2);
		if (rc != ADVFS_E_OK) {
			printk(KERN_WARNING
			    "advfs: log_init: RBMT write failed: %d\n", rc);
			j->active = false;
			return -EIO;
		}

		if (lv->io.flush)
			lv->io.flush(lv->io.ctx);

		j->log_blk = log_blk;
		j->log_pg_count = log_pgs;

		printk(KERN_INFO
		    "advfs: log allocated %u pages at block %u\n",
		    log_pgs, log_blk);
	}

init_state:
	/* next_lsn is set by advfs_log_find_tail from on-disk state.
	 * Do NOT reset to 1 — that breaks LSN monotonicity across
	 * mount sessions and causes safe-page validation failures
	 * after ~80-100 mounts (ghost pages with duplicate LSNs). */
	j->tail_pg = 0;
	j->active = true;

	rc = advfs_log_find_tail(sbi, &j->tail_pg);
	/* Recovery moves these past the records it finds */
	j->commit_lsn = j->next_lsn - 1;
	j->stable_lsn = j->commit_lsn;
	return rc;
}

/* Take the pages of all commits to disk */
int advfs_log_sync(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	int err;

	mutex_lock(&j->log_lock);
	err = j->failed ? -EIO : j->active ? advfs_log_flush(sbi) : 0;
	mutex_unlock(&j->log_lock);
	return err;
}

void advfs_log_shutdown(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	struct advfs_volume *lv;
	advfs_log_pg_t *pg;

	if (!j->active)
		return;

	lv = advfs_log_vol(sbi);

	/* Write clean shutdown marker to PAGE 0 (not tail_pg).
	 * This invalidates the entire log — on next mount, find_tail
	 * sees curLastRec=-1 at page 0 and returns tail=0 immediately.
	 *
	 * Writing to tail_pg left stale valid pages from previous sessions,
	 * causing find_tail to advance past the log extent after ~80-100
	 * mount cycles → panic on unmapped I/O. */
	pg = kzalloc(sizeof(*pg), GFP_KERNEL);
	if (pg) {
		uint64_t off = (uint64_t)j->log_blk * ADVFS_PGSZ;

		pg->hdr.thisPageLSN.num = j->next_lsn;
		pg->hdr.pgType = ADVFS_PGT_FTXLOG;
		pg->hdr.pgSafe = ADVFS_LOG_DIRTY;
		pg->hdr.curLastRec = -1;	/* empty = clean */
		pg->trlr.pgType = ADVFS_PGT_FTXLOG;

		/* Write DIRECTLY via io.write — do NOT use advfs_log_write_page
		 * which calls make_pg_safe, overwriting pgSafe from DIRTY to
		 * CLEAN and stamping sector LSNs. The clean marker MUST have
		 * pgSafe=DIRTY so find_tail's raw read recognizes it as a
		 * shutdown marker, not a valid log page. */
		/* The marker says that no record is needed any more, so the
		 * pages of the last commits go to disk ahead of it. */
		if (lv->io.write && !j->failed && !advfs_log_flush(sbi))
			lv->io.write(lv->io.ctx, off, pg, sizeof(*pg));
		if (lv->io.flush)
			lv->io.flush(lv->io.ctx);
		kfree(pg);
	}
}
