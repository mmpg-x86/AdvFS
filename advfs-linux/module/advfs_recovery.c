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
	uint32_t commit_lsn;	/* LSN of the commit record */
	bool     committed;
	bool     partial;	/* some of its records are not in the log */
	struct advfs_rec_entry *records;
	uint32_t nr_records;
	uint32_t alloc_records;
};

struct advfs_log_scan {
	struct advfs_txn_scan *txns;
	uint32_t nr_txns;
	uint32_t max_txns;
	bool     empty;		/* no record at all */
	uint32_t highest_lsn;
	uint32_t highest_pg;	/* where it is */
	uint32_t stable_lsn;	/* from the newest commit record, with the
				 * bias of the map like commit_lsn */
};

/* ------------------------------------------------------------------ */
/* Clean shutdown detection                                           */
/* ------------------------------------------------------------------ */

bool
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
		if (advfs_log_read_raw(sbi, j->tail_pg, pg) == 0) {
			/* Clean shutdown marker: curLastRec == -1 and
			 * pgType == FTXLOG */
			if (pg->hdr.curLastRec == (int16_t)-1 &&
			    pg->hdr.pgType == ADVFS_PGT_FTXLOG)
				clean = true;
		}
	}

	/* Also check page 0 for freshly initialized log */
	if (!clean && j->tail_pg == 0) {
		if (advfs_log_read_raw(sbi, 0, pg) == 0) {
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

/* Transaction ids start again at every mount, so an id does not tell two
 * transactions in the log apart: every commit record gets an entry. */
static struct advfs_txn_scan *
create_txn(struct advfs_log_scan *scan, uint32_t txn_id)
{
	uint32_t i;

	if (scan->nr_txns >= scan->max_txns)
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

/* Forget the transactions collected so far */
static void
advfs_log_scan_reset(struct advfs_log_scan *scan)
{
	uint32_t i, j;

	for (i = 0; i < scan->nr_txns; i++) {
		struct advfs_txn_scan *txn = &scan->txns[i];

		for (j = 0; j < txn->nr_records; j++)
			kfree(txn->records[j].data);
		kfree(txn->records);
	}
	scan->nr_txns = 0;
	scan->stable_lsn = 0;
}

static void
advfs_log_scan_free(struct advfs_log_scan *scan)
{
	if (!scan->txns)
		return;

	advfs_log_scan_reset(scan);
	kvfree(scan->txns);
	scan->txns = NULL;
}

/* A transaction has at most this many log pages before its commit record */
#define RECOVERY_TXN_PAGES	(2 * FTX_MAX_RECORDS)

/* The valid pages of the log: lsns[p] is the LSN of ring page p, or 0 */
struct advfs_log_map {
	uint32_t *lsns;
	uint32_t bias;		/* see log_map_read() */
	uint32_t  nr;		/* pages in the ring */
	uint32_t  head;		/* page with the highest LSN */
	uint32_t  highest;
};

/*
 * One record takes one page and one LSN, and pages are written in ring
 * order, so the page with the highest LSN fixes where any other LSN of this
 * mount is. True if the log has that page; *pg_idx is where.
 */
static bool
log_map_has(const struct advfs_log_map *map, uint32_t lsn, uint32_t *pg_idx)
{
	uint32_t back = map->highest - lsn;

	if (lsn == 0 || lsn > map->highest || back >= map->nr)
		return false;
	*pg_idx = (map->head + map->nr - back) % map->nr;
	return map->lsns[*pg_idx] == lsn;
}

/*
 * Read which pages have a record. An older module can have let the LSNs wrap
 * around: then the high ones are the old ones. All LSNs get bias added to them,
 * so that newer ones are higher in any case.
 *
 * A log can also have very old records with low LSNs where the last mounts did
 * not get to. The records behind the last mount start in page 0, so that page
 * tells which it is.
 */
static int
log_map_read(struct advfs_sb_info *sbi, struct advfs_log_map *map,
    advfs_log_pg_t *pg)
{
	const uint32_t high = ADVFS_LOG_LSN_WRAPPED, low = -high;
	uint32_t p, lsn, start = 0, zero = map->nr;
	bool has_high = false, has_low = false, follows = false, first = false;

	for (p = 0; p < map->nr; p++) {
		if (advfs_log_read_page(sbi, p, pg) != 0)
			continue;
		lsn = pg->hdr.thisPageLSN.num;
		if (p == 0) {
			start = lsn;
			first = true;
		}
		if (lsn == 0)
			zero = p;
		map->lsns[p] = lsn;
		has_high |= lsn >= high;
		has_low |= lsn < low;
		follows |= lsn < low && lsn - start < map->nr;
	}

	if (has_low && has_high) {
		if (!first) {
			pr_err("the numbers of the log have wrapped around and its first page is missing\n",
			    sbi->sb->s_id);
			return -EUCLEAN;
		}
		if (start < low || (start >= high && follows))
			map->bias = 1U << 31;
		sbi->journal.restart = true;
	}
	for (p = 0; p < map->nr; p++) {
		if (map->lsns[p] || p == zero)
			map->lsns[p] += map->bias;
		if (map->lsns[p] > map->highest) {
			map->highest = map->lsns[p];
			map->head = p;
		}
	}
	return 0;
}

/* The data words of a commit record, NULL if pg holds another record. LSNs in
 * it get the bias of the map. */
static const uint32_t *
log_commit_words(const struct advfs_log_map *map, advfs_log_pg_t *pg,
    uint32_t *nr_words)
{
	const advfs_log_rec_hdr_t *rh =
	    (const advfs_log_rec_hdr_t *)&pg->data[0];
	uint32_t *payload = &pg->data[ADVFS_LOG_REC_HDR_WORDS];

	if (rh->wordCnt <= ADVFS_LOG_REC_HDR_WORDS ||
	    rh->clientWordCnt > ADVFS_DATA_WORDS_PG ||
	    rh->clientWordCnt < 4 ||
	    payload[0] != 0 || payload[3] != 0xFFFFFFFFU)
		return NULL;

	*nr_words = rh->clientWordCnt - 2;
	if (*nr_words > 2)
		payload[2 + 2] += map->bias;
	if (*nr_words > 3)
		payload[2 + 3] += map->bias;
	return &payload[2];
}

/*
 * Whether the log has every record of the transaction that the commit record
 * at lsn ends. Commit records that do not name their first record come from
 * a module that could not tell either; they count as complete.
 */
static bool
log_commit_complete(const struct advfs_log_map *map, uint32_t lsn,
    const uint32_t *words, uint32_t nr_words)
{
	uint32_t first, l, pg_idx;

	if (nr_words < ADVFS_LOG_COMMIT_WORDS)
		return true;

	first = words[3];
	if (first > lsn || lsn - first > RECOVERY_TXN_PAGES)
		return false;
	for (l = first; l < lsn; l++) {
		if (!log_map_has(map, l, &pg_idx))
			return false;
	}
	return true;
}

/*
 * Whether the log has everything from the last checkpoint before the commit
 * record at lsn up to it. The pages of several transactions are written at the
 * same time, so a crash can leave a gap with whole transactions behind it.
 * *gap is where the last call has found one, 0 at first.
 */
static bool
log_has_no_gap(const struct advfs_log_map *map, uint32_t lsn,
    const uint32_t *words, uint32_t nr_words, uint32_t *gap)
{
	uint32_t pg_idx;

	if (nr_words < 3)
		return true;
	if (*gap == 0 || *gap >= lsn) {
		*gap = lsn;
		while (log_map_has(map, *gap, &pg_idx))
			(*gap)--;
	}
	return *gap <= words[2];
}

/*
 * advfs_log_scan_all -- read all valid log pages and group records by txn.
 *
 * Phase 3.1 format: each log page contains one record with layout:
 *   advfs_log_rec_hdr_t (12 words) + payload:
 *     word[0]: agent_id
 *     word[1]: is_redo (1=redo, 0=undo)
 *     word[2..]: agent-specific data
 *
 * Commit sentinel: agent_id=0, data[0]=txn_id, data[1]=0xFFFFFFFF
 *
 * Transaction grouping (review S3):
 *   Phase 3.1 records do NOT carry an explicit txn_id per record.
 *   All records between two consecutive commit sentinels belong to
 *   the transaction identified by the later sentinel's data[0].
 *   This is correct because advfs_log_commit_transaction() holds
 *   log_lock across all record writes + commit sentinel, so no
 *   interleaving is possible.
 *
 * Page order is not record order: the log is a ring, and a clean unmount
 * only rewrites page 0, so pages behind the tail still hold valid records
 * of earlier mounts. What this mount wrote is found from the page with the
 * highest LSN (log_map_has).
 *
 * One write takes many transactions to the log, and if it does not end, its
 * pages can have reached the disk in any combination: a record can be missing
 * while a later one, or a whole transaction behind it, is there. No page of
 * these transactions was written to its place, and what comes behind a gap is
 * dropped. The newest commit record without a gap in front of it, back to the
 * checkpoint it names, ends the log, unless it says that what follows
 * belongs to it (ADVFS_LOG_COMMIT_MORE).
 *
 * Records of a transaction are replayed in the order they were made, and
 * transactions in the order of their commit records. Names in directories
 * come after everything else, see advfs_recovery_redo_pass().
 */
static int
advfs_log_scan_all(struct advfs_sb_info *sbi, struct advfs_log_scan *scan)
{
	struct advfs_journal *j = &sbi->journal;
	struct advfs_log_map map = { .nr = j->log_pg_count };
	advfs_log_pg_t *pg;
	uint32_t p, lsn, lo, top, end = 0, inside = 0, gap = 0;
	/* Pending records not yet assigned to a txn */
	struct advfs_rec_entry *pending = NULL;
	uint32_t nr_pending = 0, alloc_pending = 0;
	uint32_t i;
	int err = 0;

	memset(scan, 0, sizeof(*scan));
	scan->empty = true;

	/* Every page can be a commit record, and there can be records
	 * without one */
	scan->max_txns = map.nr + 1;
	scan->txns = kvcalloc(scan->max_txns, sizeof(*scan->txns), GFP_KERNEL);
	pg = kmalloc(sizeof(*pg), GFP_KERNEL);
	map.lsns = kvcalloc(map.nr, sizeof(*map.lsns), GFP_KERNEL);
	if (!scan->txns || !pg || !map.lsns) {
		kvfree(scan->txns);
		scan->txns = NULL;
		err = -ENOMEM;
		goto out;
	}

	err = log_map_read(sbi, &map, pg);
	if (err || map.highest == 0)
		goto out;
	scan->highest_lsn = map.highest - map.bias;
	scan->highest_pg = map.head;
	scan->empty = false;

	/* The newest commit record that has all its records */
	for (lsn = map.highest; lsn > 0 &&
	    map.highest - lsn <= ADVFS_LOG_GROUP_PAGES +
	    RECOVERY_TXN_PAGES + 1; lsn--) {
		const uint32_t *words;
		uint32_t nr_words;

		if (!log_map_has(&map, lsn, &p) ||
		    advfs_log_read_page(sbi, p, pg) != 0)
			continue;
		words = log_commit_words(&map, pg, &nr_words);
		if (!words || !log_commit_complete(&map, lsn, words, nr_words))
			continue;
		if (log_has_no_gap(&map, lsn, words, nr_words, &gap)) {
			if (nr_words > ADVFS_LOG_COMMIT_MORE &&
			    words[ADVFS_LOG_COMMIT_MORE]) {
				inside = inside ? inside : lsn;
				continue;
			}
			end = lsn;
			break;
		}
		/* A write that did not end is not that long: a page that was
		 * on disk has been lost */
		if (map.highest - gap > ADVFS_LOG_GROUP_PAGES +
		    RECOVERY_TXN_PAGES) {
			pr_err("the log has lost record %u, which it needs\n",
			    sbi->sb->s_id, gap);
			err = -EUCLEAN;
			goto out;
		}
	}

	/* No write ends inside a group, so this should not be. Better to lose
	 * blocks than transactions. */
	if (!end)
		end = inside;

	/* Without one, all there is are records of a transaction that did
	 * not commit, behind the highest LSN or in front of it */
	lo = top = end ? end : map.highest;
	while (log_map_has(&map, lo - 1, &p))
		lo--;
	while (log_map_has(&map, top + 1, &p))
		top++;

	for (lsn = lo; lsn - lo <= top - lo; lsn++) {
		advfs_log_rec_hdr_t *rh;
		const uint32_t *words;
		uint32_t *payload;
		uint32_t agent_id, is_redo_flag;
		uint32_t payload_words, nr_words, data_len;

		if (!log_map_has(&map, lsn, &p) ||
		    advfs_log_read_page(sbi, p, pg) != 0) {
			err = -EIO;
			goto out;
		}

		words = log_commit_words(&map, pg, &nr_words);
		if (words) {
			struct advfs_txn_scan *txn;
			uint32_t first = nr_words >= ADVFS_LOG_COMMIT_WORDS ?
			    words[3] : 0;

			/* Behind the end: a commit record without all its
			 * records, and those that are there */
			if (lsn > end) {
				for (i = 0; i < nr_pending; i++)
					kfree(pending[i].data);
				nr_pending = 0;
				break;
			}

			/* Assign all pending records to this txn */
			txn = create_txn(scan, words[0]);
			if (!txn) {
				err = -ENOMEM;
				goto out;
			}
			txn->committed = true;
			txn->commit_lsn = lsn;
			txn->partial = first != 0 &&
			    (first < lo || first > lsn);
			/* Commit records without the third word come from
			 * a module that did not track it: replay all. */
			scan->stable_lsn = nr_words >= 3 ? words[2] : 0;

			for (i = 0; i < nr_pending; i++) {
				/* Records in front of the first one are
				 * what a failed commit left behind */
				if (pending[i].lsn >= first)
					err = txn_add_record(txn,
					    pending[i].agent_id,
					    pending[i].is_redo,
					    pending[i].data,
					    pending[i].data_len,
					    pending[i].lsn);
				kfree(pending[i].data);
				pending[i].data = NULL;
				if (err)
					goto out;
			}
			nr_pending = 0;
			continue;
		}

		rh = (advfs_log_rec_hdr_t *)&pg->data[0];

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

		/* Agent 0 is the commit record's; anything else it has
		 * is not a record */
		if (agent_id == 0)
			continue;

		data_len = (payload_words - 2) * 4;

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

		txn = create_txn(scan, 0xFFFFFFFEU);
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
			pending[i].data = NULL;
			if (err)
				goto out;
		}
		nr_pending = 0;
	}

out:
	/* Free any remaining pending records on error */
	for (i = 0; i < nr_pending; i++)
		kfree(pending[i].data);
	kfree(pending);
	kfree(pg);
	kvfree(map.lsns);
	return err;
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
				return err;
			}
		}
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* Passes 1-3: Redo committed transactions                            */
/* ------------------------------------------------------------------ */

/*
 * The records of names (dirs), or all others. Names come last: a record has the
 * tag of the directory and the number of the page, and finds the page through
 * the extent map. In the middle of the replay a map can consist of mcells
 * from different times. At the end it is right, and it still has every page
 * that the records are about, as directories do not shrink and their pages do
 * not move (see advfs_log_settle_dirs() for the ones that are deleted).
 */
static int
advfs_recovery_redo_pass(struct advfs_sb_info *sbi,
    struct advfs_log_scan *scan, bool dirs)
{
	struct super_block *sb = sbi->sb;
	uint32_t i;
	int err;

	for (i = 0; i < scan->nr_txns; i++) {
		struct advfs_txn_scan *txn = &scan->txns[i];
		uint32_t r;

		if (!txn->committed)
			continue;

		/* All pages of this transaction are on disk, and later
		 * ones may have changed them or given their blocks to
		 * file data since. */
		if (txn->commit_lsn <= scan->stable_lsn)
			continue;

		/* Nothing overwrites the records of a transaction whose
		 * pages can still be missing; without them it cannot be
		 * replayed in part. */
		if (txn->partial) {
			printk(KERN_ERR
			    "advfs: recovery: records of the transaction at LSN %u are missing\n",
			    txn->commit_lsn);
			return -EUCLEAN;
		}

		/* Walk records in FORWARD order */
		for (r = 0; r < txn->nr_records; r++) {
			struct advfs_rec_entry *rec = &txn->records[r];
			struct advfs_ftx_agent *ag;

			if (!rec->is_redo ||
			    advfs_agent_is_dir(rec->agent_id) != dirs)
				continue;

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
				return err;
			}
		}
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* Post-recovery finalize                                             */
/* ------------------------------------------------------------------ */

/* More than the records before advfs_log_restart() has got to LSN 1 */
#define RECOVERY_LSN_SPARE	16

static int
advfs_recovery_finalize(struct advfs_sb_info *sbi,
    const struct advfs_log_scan *scan)
{
	struct advfs_journal *j = &sbi->journal;
	uint32_t skip;
	int err;

	/* Tag redo restores the slots; the free list links them */
	err = advfs_tag_rebuild_free_list(sbi);
	if (err)
		return err;

	/* The log goes on behind the last record found. What is in front of
	 * that must stay until the next record is on disk, or another recovery
	 * would replay only a part of it. It is not marked clean: files
	 * without links are deleted later in this mount, and if that does not
	 * get to its end the next mount has to look for them. */
	j->next_lsn = scan->highest_lsn + 1;
	j->tail_pg = (scan->highest_pg + 1) % j->log_pg_count;
	err = advfs_log_clear_torn(sbi);
	if (err)
		return err;
	/* Nor may the LSNs come to their end before the log can start again.
	 * Leave out the last ones and 0, which is none for older modules, and
	 * their pages as well. But page 0 must tell what is new. */
	skip = 1 - j->next_lsn;
	if (skip <= RECOVERY_LSN_SPARE) {
		j->next_lsn = 1;
		if (j->tail_pg && j->tail_pg + skip < j->log_pg_count)
			j->tail_pg += skip;
		else
			j->tail_pg = 0;
		j->restart = true;
	}
	j->commit_lsn = j->next_lsn - 1;
	sbi->orphans = true;
	err = advfs_log_shutdown(sbi);
	if (err)
		return err;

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

	/* No record at all: a log that was never written to */
	if (scan.empty) {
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

	err = advfs_recovery_redo_pass(sbi, &scan, false);
	if (!err)
		err = advfs_recovery_redo_pass(sbi, &scan, true);
	if (err) {
		printk(KERN_ERR "advfs: redo pass failed: %d\n", err);
		goto fail;
	}

	err = advfs_meta_check_maps(sbi);
	if (err)
		goto fail;

	/* Finalize: checkpoint log + rebuild SBM */
	err = advfs_recovery_finalize(sbi, &scan);
	if (err)
		goto fail;

	printk(KERN_INFO "advfs: recovery complete\n");
	advfs_log_scan_free(&scan);
	return 0;

fail:
	printk(KERN_ERR "advfs: recovery failed, mounting read-only\n");
	/* The log is still needed: keep unmount from marking it clean, and
	 * remount from making the volume writable */
	sbi->journal.failed = true;
	advfs_log_scan_free(&scan);
	return -EUCLEAN;
}
