// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_recovery.c -- FTX crash recovery engine.
 *
 * Phase 3.2: scans the operational log at mount time, undoes incomplete
 * transactions, redoes committed ones, then checkpoints the log and
 * rebuilds the SBM free-run tree.
 *
 * Recovery callbacks use io.read/io.write directly (not FTX pin_page)
 * because FTX is not available for new transactions during recovery.
 *
 * All redo/undo callbacks are idempotent: crash during recovery is safe
 * because re-running recovery produces the same result.
 */

#include "advfs_internal.h"

#define RECOVERY_MAX_TXNS	1000
#define RECOVERY_MAX_RECS	4000

/* ------------------------------------------------------------------ */
/* Recovery record and transaction structures                         */
/* ------------------------------------------------------------------ */

struct advfs_rec_entry {
	uint32_t agent_id;
	bool     is_redo;
	void    *data;
	uint32_t data_len;
	uint32_t lsn;		/* for ordering */
};

struct advfs_txn_scan {
	uint32_t txn_id;
	bool     committed;
	struct advfs_rec_entry *records;
	uint32_t nr_records;
	uint32_t alloc_records;
};

struct advfs_log_scan {
	struct advfs_txn_scan *txns;
	uint32_t nr_txns;
	uint32_t highest_lsn;
};

/* ------------------------------------------------------------------ */
/* Clean shutdown detection                                           */
/* ------------------------------------------------------------------ */

static bool
advfs_log_is_clean_shutdown(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	advfs_log_pg_t *pg;
	bool clean = false;

	if (!j->active || j->log_pg_count == 0)
		return true;

	pg = kmalloc(sizeof(*pg), GFP_KERNEL);
	if (!pg)
		return false;	/* assume dirty on alloc failure */

	/*
	 * Check the tail page (the page BEFORE the write position).
	 * advfs_log_find_tail returns the first invalid page — the
	 * last valid page is tail_pg - 1 (or log_pg_count - 1 if
	 * tail_pg == 0).
	 *
	 * But on clean shutdown, advfs_log_shutdown writes a page AT
	 * tail_pg with curLastRec == -1. That page fails validation
	 * (pgSafe == DIRTY), so find_tail returns that page index.
	 * We need to check the page AT tail_pg with a raw read.
	 */
	{
		uint64_t off = (uint64_t)(j->log_blk + j->tail_pg) *
		    ADVFS_PGSZ;
		int rc;

		rc = advfs_log_vol(sbi)->io.read(advfs_log_vol(sbi)->io.ctx, off, pg, sizeof(*pg));
		if (rc == ADVFS_E_OK) {
			/* Clean shutdown marker: curLastRec == -1 and
			 * pgType == FTXLOG */
			if (pg->hdr.curLastRec == (int16_t)-1 &&
			    pg->hdr.pgType == ADVFS_PGT_FTXLOG)
				clean = true;
		}
	}

	/* Also check page 0 for freshly initialized log */
	if (!clean && j->tail_pg == 0) {
		uint64_t off = (uint64_t)j->log_blk * ADVFS_PGSZ;
		int rc;

		rc = advfs_log_vol(sbi)->io.read(advfs_log_vol(sbi)->io.ctx, off, pg, sizeof(*pg));
		if (rc == ADVFS_E_OK) {
			if (pg->hdr.curLastRec == (int16_t)-1 &&
			    pg->hdr.thisPageLSN.num == 0)
				clean = true;
		}
	}

	kfree(pg);
	return clean;
}

/* ------------------------------------------------------------------ */
/* Log scanning — collect all records grouped by transaction          */
/* ------------------------------------------------------------------ */

static struct advfs_txn_scan *
find_or_create_txn(struct advfs_log_scan *scan, uint32_t txn_id)
{
	uint32_t i;

	for (i = 0; i < scan->nr_txns; i++) {
		if (scan->txns[i].txn_id == txn_id)
			return &scan->txns[i];
	}

	if (scan->nr_txns >= RECOVERY_MAX_TXNS)
		return NULL;

	i = scan->nr_txns++;
	memset(&scan->txns[i], 0, sizeof(scan->txns[i]));
	scan->txns[i].txn_id = txn_id;
	return &scan->txns[i];
}

static int
txn_add_record(struct advfs_txn_scan *txn, uint32_t agent_id,
    bool is_redo, const void *data, uint32_t data_len, uint32_t lsn)
{
	struct advfs_rec_entry *rec;

	if (txn->nr_records >= txn->alloc_records) {
		uint32_t new_alloc = txn->alloc_records ?
		    txn->alloc_records * 2 : 8;
		struct advfs_rec_entry *new_recs;

		new_recs = krealloc(txn->records,
		    new_alloc * sizeof(*new_recs), GFP_KERNEL);
		if (!new_recs)
			return -ENOMEM;
		txn->records = new_recs;
		txn->alloc_records = new_alloc;
	}

	rec = &txn->records[txn->nr_records++];
	rec->agent_id = agent_id;
	rec->is_redo = is_redo;
	rec->lsn = lsn;
	rec->data_len = data_len;
	rec->data = NULL;

	if (data_len > 0) {
		rec->data = kmalloc(data_len, GFP_KERNEL);
		if (!rec->data) {
			txn->nr_records--;
			return -ENOMEM;
		}
		memcpy(rec->data, data, data_len);
	}

	return 0;
}

/*
 * advfs_log_scan_all -- read all valid log pages and group records by txn.
 *
 * Record layout per page (one record per page in Phase 3.1b):
 *   data[0..11]: advfs_log_rec_hdr_t (12 words)
 *   data[12]:    agent_id
 *   data[13]:    is_redo (1 or 0)
 *   data[14..N]: agent-specific payload
 *
 * Commit sentinel (agent_id == 0):
 *   data[14]:    txn_id
 *   data[15]:    0xFFFFFFFF
 *
 * Transaction grouping: records are written sequentially by ftx_done —
 * all redo/undo records for a txn, then the commit. We accumulate
 * records into a "pending" list and assign them to a txn_id when the
 * commit is seen. Records after the last commit are uncommitted.
 *
 * ASSUMPTION (review C1/R2, S1, R1, item 1):
 * Records for a single transaction are contiguous in the log. This
 * holds because ftx_done holds log_lock across the entire root commit
 * (all redo/undo records + commit sentinel written atomically under
 * one log_lock acquisition — review R2 fix). No interleaving between
 * concurrent transactions is possible.
 * If per-record log_lock is added in Phase 4, each record must carry
 * its txn_id and grouping must use that instead of the pending-list
 * approach.
 *
 * Phase 3.2: single forward redo pass (review S2, I1).
 * Correct because: (1) records within a txn replay in dependency
 * order, (2) transactions replay in LSN order, (3) no cross-fileset
 * dependencies. Phase 4 (clone filesets) requires 3-pass separation.
 */
static int
advfs_log_scan_all(struct advfs_sb_info *sbi, struct advfs_log_scan *scan)
{
	struct advfs_journal *j = &sbi->journal;
	advfs_log_pg_t *pg;
	uint32_t p;
	/* Pending records not yet assigned to a txn */
	struct advfs_rec_entry *pending = NULL;
	uint32_t nr_pending = 0, alloc_pending = 0;
	int err = 0;

	memset(scan, 0, sizeof(*scan));

	scan->txns = kcalloc(RECOVERY_MAX_TXNS,
	    sizeof(struct advfs_txn_scan), GFP_KERNEL);
	if (!scan->txns)
		return -ENOMEM;

	pg = kmalloc(sizeof(*pg), GFP_KERNEL);
	if (!pg) {
		kfree(scan->txns);
		scan->txns = NULL;
		return -ENOMEM;
	}

	for (p = 0; p < j->log_pg_count; p++) {
		advfs_log_rec_hdr_t *rh;
		uint32_t *payload;
		uint32_t agent_id, is_redo_flag;
		uint32_t payload_words, data_words, data_len;
		uint32_t lsn;
		int rc;

		rc = advfs_log_read_page(sbi, p, pg);
		if (rc == -EUCLEAN)
			break;	/* torn page = log tail */
		if (rc != 0)
			break;	/* I/O error = stop scanning */

		/* Empty page (clean shutdown marker) */
		if (pg->hdr.curLastRec == (int16_t)-1)
			break;

		rh = (advfs_log_rec_hdr_t *)&pg->data[0];
		lsn = rh->lsn.num;

		if (lsn > scan->highest_lsn)
			scan->highest_lsn = lsn;

		/* Extract payload after record header */
		if (rh->wordCnt <= ADVFS_LOG_REC_HDR_WORDS)
			continue; /* empty record */

		payload = &pg->data[ADVFS_LOG_REC_HDR_WORDS];
		payload_words = rh->clientWordCnt;
		/* H1 fix (review): bounds check untrusted on-disk value */
		if (payload_words > ADVFS_DATA_WORDS_PG ||
		    payload_words < 2)
			continue;

		agent_id = payload[0];
		is_redo_flag = payload[1];

		/* Check for commit sentinel */
		if (agent_id == 0 && payload_words >= 2) {
			uint32_t *commit_data = &payload[2];
			uint32_t txn_id;
			struct advfs_txn_scan *txn;
			uint32_t i;

			if (payload_words < 4)
				continue;

			txn_id = commit_data[0];
			if (commit_data[1] != 0xFFFFFFFFU)
				continue; /* not a commit sentinel */

			/* Assign all pending records to this txn */
			txn = find_or_create_txn(scan, txn_id);
			if (!txn) {
				err = -ENOMEM;
				goto out;
			}
			txn->committed = true;

			for (i = 0; i < nr_pending; i++) {
				err = txn_add_record(txn,
				    pending[i].agent_id,
				    pending[i].is_redo,
				    pending[i].data,
				    pending[i].data_len,
				    pending[i].lsn);
				kfree(pending[i].data);
				if (err)
					goto out;
			}
			nr_pending = 0;
			continue;
		}

		/* Non-commit record: add to pending list */
		data_words = payload_words - 2;
		data_len = data_words * 4;

		/* M3 fix (review): cap allocation from untrusted on-disk value */
		if (data_len > ADVFS_PGSZ) {
			WARN_ON_ONCE(1);
			continue;
		}

		if (nr_pending >= alloc_pending) {
			uint32_t new_alloc = alloc_pending ?
			    alloc_pending * 2 : 32;
			struct advfs_rec_entry *new_p;

			new_p = krealloc(pending,
			    new_alloc * sizeof(*pending), GFP_KERNEL);
			if (!new_p) {
				err = -ENOMEM;
				goto out;
			}
			pending = new_p;
			alloc_pending = new_alloc;
		}

		pending[nr_pending].agent_id = agent_id;
		pending[nr_pending].is_redo = (is_redo_flag == 1);
		pending[nr_pending].lsn = lsn;
		pending[nr_pending].data_len = data_len;
		pending[nr_pending].data = NULL;

		if (data_len > 0) {
			pending[nr_pending].data =
			    kmalloc(data_len, GFP_KERNEL);
			if (!pending[nr_pending].data) {
				err = -ENOMEM;
				goto out;
			}
			memcpy(pending[nr_pending].data,
			    &payload[2], data_len);
		}
		nr_pending++;
	}

	/* Any remaining pending records are uncommitted — create a
	 * synthetic uncommitted transaction for them */
	if (nr_pending > 0) {
		struct advfs_txn_scan *txn;
		uint32_t i;

		txn = find_or_create_txn(scan, 0xFFFFFFFEU);
		if (!txn) {
			err = -ENOMEM;
			goto out;
		}
		txn->committed = false;

		for (i = 0; i < nr_pending; i++) {
			err = txn_add_record(txn,
			    pending[i].agent_id,
			    pending[i].is_redo,
			    pending[i].data,
			    pending[i].data_len,
			    pending[i].lsn);
			kfree(pending[i].data);
			if (err)
				goto out;
		}
		nr_pending = 0;
	}

out:
	/* Free any remaining pending records on error */
	{
		uint32_t i;

		for (i = 0; i < nr_pending; i++)
			kfree(pending[i].data);
	}
	kfree(pending);
	kfree(pg);
	return err;
}

static void
advfs_log_scan_free(struct advfs_log_scan *scan)
{
	uint32_t i, j;

	if (!scan->txns)
		return;

	for (i = 0; i < scan->nr_txns; i++) {
		struct advfs_txn_scan *txn = &scan->txns[i];

		for (j = 0; j < txn->nr_records; j++)
			kfree(txn->records[j].data);
		kfree(txn->records);
	}
	kfree(scan->txns);
	scan->txns = NULL;
	scan->nr_txns = 0;
}

/* ------------------------------------------------------------------ */
/* Pass 0: Undo incomplete transactions                               */
/* ------------------------------------------------------------------ */

static int
advfs_recovery_undo_pass(struct advfs_sb_info *sbi,
    struct advfs_log_scan *scan)
{
	struct super_block *sb = sbi->sb;
	uint32_t i;
	int err;

	for (i = 0; i < scan->nr_txns; i++) {
		struct advfs_txn_scan *txn = &scan->txns[i];
		uint32_t r;

		if (txn->committed)
			continue;

		/* Walk records in REVERSE order */
		for (r = txn->nr_records; r > 0; r--) {
			struct advfs_rec_entry *rec = &txn->records[r - 1];
			struct advfs_ftx_agent *ag;

			if (rec->is_redo)
				continue; /* only process undo records */

			if (rec->agent_id >= ADVFS_FTX_MAX_AGENTS) {
				WARN_ON_ONCE(1);
				continue;
			}

			ag = &sbi->ftx.agents[rec->agent_id];
			if (!ag->undo_fn) {
				if (rec->agent_id != 0)
					WARN_ON_ONCE(1);
				continue;
			}

			err = ag->undo_fn(sb, rec->data, rec->data_len);
			if (err) {
				printk(KERN_WARNING
				    "advfs: recovery undo agent %u "
				    "failed: %d\n",
				    rec->agent_id, err);
				/* Continue — best effort */
			}
		}
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* Passes 1-3: Redo committed transactions                            */
/* ------------------------------------------------------------------ */

static int
advfs_recovery_redo_pass(struct advfs_sb_info *sbi,
    struct advfs_log_scan *scan)
{
	struct super_block *sb = sbi->sb;
	uint32_t i;
	int err;

	for (i = 0; i < scan->nr_txns; i++) {
		struct advfs_txn_scan *txn = &scan->txns[i];
		uint32_t r;

		if (!txn->committed)
			continue;

		/* Walk records in FORWARD order */
		for (r = 0; r < txn->nr_records; r++) {
			struct advfs_rec_entry *rec = &txn->records[r];
			struct advfs_ftx_agent *ag;

			if (!rec->is_redo)
				continue; /* only process redo records */

			if (rec->agent_id >= ADVFS_FTX_MAX_AGENTS) {
				WARN_ON_ONCE(1);
				continue;
			}

			ag = &sbi->ftx.agents[rec->agent_id];
			if (!ag->redo_fn)
				continue; /* root agents have no payload */

			err = ag->redo_fn(sb, rec->data, rec->data_len);
			if (err) {
				printk(KERN_WARNING
				    "advfs: recovery redo agent %u "
				    "failed: %d\n",
				    rec->agent_id, err);
			}
		}
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* Post-recovery finalize                                             */
/* ------------------------------------------------------------------ */

static int
advfs_recovery_finalize(struct advfs_sb_info *sbi)
{
	/* Write clean shutdown marker to log (same as advfs_log_shutdown) */
	advfs_log_shutdown(sbi);

	/* Rebuild SBM free-run tree on ALL active volumes.
	 * Phase 4.2: undo/redo callbacks may have modified SBM bits on
	 * any volume (routed via r->vd_index). Rescan each volume's
	 * on-disk bitmap to rebuild the in-memory rb-tree. */
	{
		uint32_t i;
		int rc = 0;

		for (i = 0; i < sbi->max_vd_index; i++) {
			struct advfs_volume *vol = &sbi->vols[i];

			if (vol->state != ADVFS_VDS_ACTIVE)
				continue;
			if (vol->sbm_pg_count == 0)
				continue;

			advfs_sbm_destroy_vol(vol);
			vol->sbm_tree = RB_ROOT;
			rc = advfs_sbm_init(vol);
			if (rc) {
				printk(KERN_ERR
				    "advfs: SBM rebuild failed vol %u: %d\n",
				    vol->vd_index, rc);
				return rc;
			}
		}
		return 0;
	}
}

/* ------------------------------------------------------------------ */
/* Top-level recovery entry point                                     */
/* ------------------------------------------------------------------ */

static uint32_t
count_committed(struct advfs_log_scan *scan)
{
	uint32_t i, n = 0;

	for (i = 0; i < scan->nr_txns; i++) {
		if (scan->txns[i].committed)
			n++;
	}
	return n;
}

int advfs_recovery(struct advfs_sb_info *sbi)
{
	struct advfs_log_scan scan = { };
	int err;

	if (!sbi->journal.active)
		return 0;

	/* Check clean shutdown */
	if (advfs_log_is_clean_shutdown(sbi))
		return 0;

	printk(KERN_INFO "advfs: dirty mount detected, starting recovery\n");

	/* Scan log */
	err = advfs_log_scan_all(sbi, &scan);
	if (err)
		goto fail;

	if (scan.nr_txns == 0) {
		advfs_log_scan_free(&scan);
		return 0;
	}

	printk(KERN_INFO "advfs: recovery: %u transactions found, "
	    "%u committed\n", scan.nr_txns, count_committed(&scan));

	/* Pass 0: undo incomplete transactions */
	err = advfs_recovery_undo_pass(sbi, &scan);
	if (err) {
		printk(KERN_ERR "advfs: undo pass failed: %d\n", err);
		goto fail;
	}

	/* Single forward redo pass (all agents are depth-1 children) */
	err = advfs_recovery_redo_pass(sbi, &scan);
	if (err) {
		printk(KERN_ERR "advfs: redo pass failed: %d\n", err);
		goto fail;
	}

	/* Finalize: checkpoint log + rebuild SBM */
	err = advfs_recovery_finalize(sbi);
	if (err)
		goto fail;

	/* Update LSN counter past recovered records */
	sbi->journal.next_lsn = scan.highest_lsn + 1;

	printk(KERN_INFO "advfs: recovery complete\n");
	advfs_log_scan_free(&scan);
	return 0;

fail:
	printk(KERN_ERR "advfs: recovery failed, mounting read-only\n");
	advfs_log_scan_free(&scan);
	return -EUCLEAN;
}
