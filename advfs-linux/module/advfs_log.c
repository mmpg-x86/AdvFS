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

	/* An LSN of 0 is only in a log that has wrapped around */
	if (pg->hdr.pgSafe != ADVFS_LOG_CLEAN ||
	    pg->hdr.pgType != ADVFS_PGT_FTXLOG)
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

/*
 * Read or write count pages of the ring from pg_idx on, which must not reach
 * beyond its end. A write flushes the device cache before and after.
 *
 * Nothing of the log is in the buffer cache, but somebody who reads the device
 * can bring it into the page cache of the device. Writes drop it from there.
 */
static int advfs_log_io(struct advfs_sb_info *sbi, uint32_t pg_idx,
    advfs_log_pg_t **pgs, uint32_t count, bool write)
{
	struct advfs_journal *j = &sbi->journal;
	struct block_device *bdev = advfs_log_vol(sbi)->bdev;
	loff_t off = (loff_t)(j->log_blk + pg_idx) * ADVFS_PGSZ;
	loff_t end = off + (loff_t)count * ADVFS_PGSZ;
	struct bio *bio;
	uint32_t i;
	int err;

	if (pg_idx >= j->log_pg_count || count > j->log_pg_count - pg_idx ||
	    end > bdev_nr_bytes(bdev))
		return -EIO;

	bio = bio_alloc(bdev, count, write ? REQ_OP_WRITE | REQ_SYNC |
	    REQ_META | REQ_PREFLUSH | REQ_FUA : REQ_OP_READ | REQ_META,
	    GFP_NOFS);
	bio->bi_iter.bi_sector = off >> SECTOR_SHIFT;
	for (i = 0; i < count; i++)
		__bio_add_page(bio, virt_to_page(pgs[i]), ADVFS_PGSZ,
		    offset_in_page(pgs[i]));
	err = submit_bio_wait(bio);
	bio_put(bio);
	if (write)
		invalidate_inode_pages2_range(bdev->bd_mapping,
		    off >> PAGE_SHIFT, (end - 1) >> PAGE_SHIFT);
	return err ? -EIO : 0;
}

/* Read a page as it is on disk */
int advfs_log_read_raw(struct advfs_sb_info *sbi, uint32_t pg_idx,
    advfs_log_pg_t *pg_out)
{
	return advfs_log_io(sbi, pg_idx, &pg_out, 1, false);
}

/* Read a page with a record. -EUCLEAN if it is not one. */
int advfs_log_read_page(struct advfs_sb_info *sbi, uint32_t pg_idx,
    advfs_log_pg_t *pg_out)
{
	int err = advfs_log_read_raw(sbi, pg_idx, pg_out);

	if (err)
		return err;
	if (!log_pg_is_valid(pg_out))
		return -EUCLEAN;

	advfs_log_restore_pg(pg_out);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Log tail discovery                                                 */
/* ------------------------------------------------------------------ */

/* The most pages in one write: the last transaction starts with the batch
 * nearly full */
#define LOG_BATCH_MAX	(ADVFS_LOG_GROUP_PAGES + ADVFS_LOG_TXN_PAGES)
static_assert(LOG_BATCH_MAX <= BIO_MAX_VECS);	/* advfs_log_io() */

/* The mount goes on read-only, with the metadata as it is on disk */
void advfs_log_unreadable(const struct advfs_sb_info *sbi, uint32_t pg_idx)
{
	pr_err("page %u of the log cannot be read, the log is not replayed. If that stays, copy the files from a read-only mount or with fsck_advfs -S\n",
	    sbi->sb->s_id, pg_idx);
}

/*
 * A page that cannot be read fails this: it can be the mark of a clean log, or
 * have a record, and nothing that is found without it can be relied on. Behind
 * the mark it has nothing that is needed, and the log starts again.
 */
int advfs_log_find_tail(struct advfs_sb_info *sbi, uint32_t *tail_out)
{
	struct advfs_journal *j = &sbi->journal;
	advfs_log_pg_t *pg;
	uint32_t p;
	uint32_t highest_lsn = 0;

	j->unused = false;
	j->restart = false;
	j->used_pgs = j->log_pg_count;
	pg = kmalloc(sizeof(*pg), GFP_KERNEL);
	if (!pg)
		return -ENOMEM;

	/* Check page 0 first — clean shutdown writes marker here.
	 * Raw read (not log_read_page) because the clean marker has
	 * pgSafe=DIRTY and would fail safe-page validation. */
	{
		p = 0;
		if (advfs_log_read_raw(sbi, 0, pg))
			goto unreadable;

		/* A torn page has something in it */
		j->unused = !memchr_inv(pg, 0, sizeof(*pg));
		if (pg->hdr.curLastRec == (int16_t)-1 &&
		    pg->hdr.pgType == ADVFS_PGT_FTXLOG &&
		    pg->hdr.pgSafe == ADVFS_LOG_DIRTY) {
			/* Clean log — start fresh from marker's LSN. The
			 * first batch after it can have got to the disk in
			 * part, without its first page, which would replace
			 * the marker. Do not use the same LSNs again. */
			*tail_out = 0;
			highest_lsn = pg->hdr.thisPageLSN.num;
			j->restart = highest_lsn >= ADVFS_LOG_LSN_LIMIT ||
			    pg->hdr.firstLogRec.lsn.num !=
			    ADVFS_LOG_MARK_ZEROED;
			/* It can also have got to the end of page 0 */
			for (p = 1; p < ADVFS_PGSZ_IN_BLKS; p++)
				j->restart |= ((uint32_t *)pg)[p *
				    ADVFS_BS_BLKSIZE / 4] != 0;
			for (p = 1; p < min(LOG_BATCH_MAX, j->log_pg_count);
			    p++) {
				if (advfs_log_read_raw(sbi, p, pg)) {
					j->restart = true;
					continue;
				}
				if (!memchr_inv(pg, 0, sizeof(*pg)))
					continue;
				/* A torn one has to go as well */
				j->restart = true;
				if (log_pg_is_valid(pg))
					highest_lsn = max(highest_lsn,
					    pg->hdr.thisPageLSN.num);
			}
			if (!j->restart)
				j->used_pgs = 0;
			j->next_lsn = highest_lsn + 1;
			if (j->next_lsn == 0)
				j->next_lsn = 1;
			kfree(pg);
			return 0;
		}
	}

	/* Dirty log — scan for actual tail and track highest LSN */
	for (p = 0; p < j->log_pg_count; p++) {
		if (advfs_log_read_raw(sbi, p, pg))
			goto unreadable;
		if (!log_pg_is_valid(pg)) {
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

unreadable:
	advfs_log_unreadable(sbi, p);
	kfree(pg);
	return -EIO;
}

/* ------------------------------------------------------------------ */
/* Commit and checkpoint                                              */
/* ------------------------------------------------------------------ */

/*
 * A commit puts the records of one transaction into the batch, the pages of the
 * log that are only in memory. One write takes the whole batch to stable
 * storage: when somebody needs that (fsync, sync), when the batch is large
 * enough, or a few seconds later. Until then a crash undoes these commits, all
 * or the last ones, as recovery ends in front of the first missing page. So
 * before the batch is written
 *
 * - the pages that its transactions changed must not get to their place on
 *   disk. They are in the buffer cache, but held: not dirty.
 * - nobody can have the blocks that its transactions freed. On disk they still
 *   belong to the old file. They wait on the list freed.
 *
 * After that, the changed pages get to the disk at any later time and in any
 * order. A checkpoint writes all of them.
 *
 * Every commit record has the LSN up to which commits have their pages on
 * disk (stable_lsn). Recovery replays the ones behind it, so their records
 * must stay in the log: before the ring gets there, there is a checkpoint.
 *
 * Some changes take more than one transaction, and a crash between them loses
 * blocks, which are in use but in no file. Such transactions are a group, see
 * advfs_log_group_begin(): if possible they get into the same batch, and
 * recovery takes all of them or none. Nothing else may depend on that. A group
 * can be larger than a batch, and nobody waits for long for one to end.
 *
 * Replay puts old contents over newer ones until it is through. That is safe
 * for metadata that stays metadata of the same kind. Where it does not, or
 * where a record can only be understood in the state it was written in, the
 * change has to wait for a checkpoint: see advfs_log_settle_dirs() and
 * meta_grow().
 */

/* A log has room for one more page than that, see advfs_log_make_room() */
#define LOG_MIN_PAGES	(ADVFS_LOG_TXN_PAGES + 1)
/* No log that anything makes comes near this */
#define LOG_MAX_PAGES	65536

#define LOG_TXN_BUFS	(2 * FTX_MAX_PINS)
#define LOG_HELD_MAX	(ADVFS_LOG_GROUP_PAGES * 4 + LOG_TXN_BUFS)

/* How long a commit can stay in memory */
#define LOG_BATCH_TIME	(5 * HZ)
/* How long a write of the batch waits for groups to end */
#define LOG_GROUP_TIME	(HZ / 20)

struct workqueue_struct *advfs_log_wq;

/* Write out every page that commits have changed, on all volumes */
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
 * After an I/O error the log has a page missing, or a commit record that may
 * or may not be on disk, and with it a transaction that the caller is about
 * to drop from memory. Only recovery can tell which, so nothing more goes
 * into this log, and no clean marker either. The same if a page of the
 * metadata was not written: the buffer cache does not try again, and only the
 * log still has it. Caller MUST hold j->log_lock.
 */
static void advfs_log_abort(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;

	if (!j->failed) {
		pr_err("writing the journal or metadata failed, no further changes until the next mount\n",
		    sbi->sb->s_id);
		advfs_report_error(sbi->sb, -EIO);
	}
	WRITE_ONCE(j->failed, true);
}

/* Pages of the log that recovery would read if the system stopped now */
static uint32_t advfs_log_used(const struct advfs_journal *j)
{
	return j->next_lsn - 1 - j->disk_stable_lsn;
}

/* The log page for one record. Free it with kfree(). */
static advfs_log_pg_t *advfs_log_page(uint32_t lsn, uint32_t agent_id,
    const void *data, uint32_t data_len)
{
	uint32_t payload_words = 2 + (data_len + 3) / 4;
	uint32_t total_words = ADVFS_LOG_REC_HDR_WORDS + payload_words;
	advfs_log_rec_hdr_t *rh;
	advfs_log_pg_t *pg;
	uint32_t *dest;

	if (WARN_ON_ONCE(total_words > ADVFS_DATA_WORDS_PG))
		return ERR_PTR(-EINVAL);
	pg = kzalloc(sizeof(*pg), GFP_NOFS);
	if (!pg)
		return ERR_PTR(-ENOMEM);

	pg->hdr.thisPageLSN.num = lsn;
	pg->hdr.pgType = ADVFS_PGT_FTXLOG;
	pg->hdr.curLastRec = 0;
	pg->trlr.pgType = ADVFS_PGT_FTXLOG;

	rh = (advfs_log_rec_hdr_t *)&pg->data[0];
	rh->wordCnt = total_words;
	rh->clientWordCnt = payload_words;
	rh->lsn.num = lsn;

	dest = &pg->data[ADVFS_LOG_REC_HDR_WORDS];
	dest[0] = agent_id;
	dest[1] = 1;		/* redo */
	if (data_len > 0)
		memcpy(&dest[2], data, data_len);

	advfs_log_make_pg_safe(pg);
	return pg;
}

/* Write count pages to the ring from tail_pg on */
static int advfs_log_append(struct advfs_sb_info *sbi, advfs_log_pg_t **pgs,
    uint32_t count)
{
	struct advfs_journal *j = &sbi->journal;
	uint32_t n = min(count, j->log_pg_count - j->tail_pg);
	int err;

	j->used_pgs = max(j->used_pgs, min(j->tail_pg + count,
	    j->log_pg_count));
	err = advfs_log_io(sbi, j->tail_pg, pgs, n, true);
	if (!err && n < count)
		err = advfs_log_io(sbi, 0, pgs + n, count - n, true);
	return err;
}

/*
 * What a transaction refers to is on disk before its commit record: data
 * that went to other volumes can still be in their caches. The caller holds
 * log_lock, which keeps them open.
 */
static int advfs_log_flush_others(struct advfs_sb_info *sbi)
{
	struct advfs_volume *lv = advfs_log_vol(sbi);
	uint32_t i;

	for (i = 1; i <= sbi->max_vd_index; i++) {
		struct advfs_volume *vol = advfs_extent_volume(sbi, i);

		if (vol && vol != lv && vol->io.flush &&
		    blkdev_issue_flush(vol->bdev))
			return -EIO;
	}
	return 0;
}

/* Add the records of a transaction and its commit record to the batch */
static int advfs_log_add_txn(struct advfs_sb_info *sbi, uint32_t txn_id,
    const struct advfs_ftx_rec *records, uint32_t nr_records)
{
	struct advfs_journal *j = &sbi->journal;
	advfs_log_pg_t **pgs = j->batch + j->batch_pages, *pg;
	uint32_t commit_data[ADVFS_LOG_COMMIT_WRITE + 1];
	uint32_t i, n = 0;

	lockdep_assert_held(&j->log_lock);

	/* Only redo: nothing of a transaction is written to its place before
	 * it is committed, so there is nothing to undo after a crash */
	for (i = 0; i < nr_records; i++) {
		if (!records[i].redo_data)
			continue;
		pg = advfs_log_page(j->next_lsn + n, records[i].agent_id,
		    records[i].redo_data, records[i].redo_len);
		if (IS_ERR(pg))
			goto fail;
		pgs[n++] = pg;
	}

	commit_data[0] = txn_id;
	commit_data[1] = 0xFFFFFFFFU;
	commit_data[2] = j->stable_lsn;
	commit_data[3] = j->next_lsn;
	commit_data[ADVFS_LOG_COMMIT_MORE] = j->groups != 0;
	commit_data[ADVFS_LOG_COMMIT_WRITE] = j->batch_pages ?
	    j->batch[0]->hdr.thisPageLSN.num : j->next_lsn;
	pg = advfs_log_page(j->next_lsn + n, 0, commit_data,
	    sizeof(commit_data));
	if (IS_ERR(pg))
		goto fail;
	pgs[n++] = pg;

	if (!j->batch_pages)
		queue_delayed_work(advfs_log_wq, &j->batch_work,
		    LOG_BATCH_TIME);
	j->batch_pages += n;
	j->batch_stable = j->stable_lsn;
	j->next_lsn += n;
	j->commit_lsn = j->next_lsn - 1;
	return 0;

fail:
	while (n)
		kfree(pgs[--n]);
	return PTR_ERR(pg);
}

/*
 * A buffer of a transaction that has just been added to the batch gets its new
 * contents. If it is dirty from an earlier one it must not be written any
 * more, and if it is being written, that has to end first.
 */
void advfs_log_hold(struct advfs_sb_info *sbi, struct buffer_head *bh,
    const void *data)
{
	struct advfs_journal *j = &sbi->journal;

	lockdep_assert_held(&j->log_lock);
	lock_buffer(bh);
	clear_buffer_dirty(bh);
	memcpy(bh->b_data, data, bh->b_size);
	if (!test_set_buffer_advfs_held(bh)) {
		get_bh(bh);
		j->held[j->nr_held++] = bh;
	}
	unlock_buffer(bh);
}

/* The batch is on disk, or lost */
static void advfs_log_end_batch(struct advfs_journal *j, bool written)
{
	uint32_t i;

	for (i = 0; i < j->batch_pages; i++)
		kfree(j->batch[i]);
	j->batch_pages = 0;

	for (i = 0; i < j->nr_held; i++) {
		clear_buffer_advfs_held(j->held[i]);
		if (written)
			mark_buffer_dirty(j->held[i]);
		brelse(j->held[i]);
	}
	j->nr_held = 0;
}

/* The batch is written as it is, so its last commit record must not say that
 * more belongs to it: somebody can rely on that this one is replayed */
static void advfs_log_close_batch(struct advfs_journal *j)
{
	advfs_log_pg_t *pg = j->batch[j->batch_pages - 1];

	advfs_log_restore_pg(pg);
	pg->data[ADVFS_LOG_REC_HDR_WORDS + 2 + ADVFS_LOG_COMMIT_MORE] = 0;
	advfs_log_make_pg_safe(pg);
}

/* Take all commits to stable storage. The caller holds log_lock. */
static int advfs_log_write_batch(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	int err;

	lockdep_assert_held(&j->log_lock);
	if (READ_ONCE(j->failed))
		return -EIO;
	if (!j->batch_pages)
		return 0;

	advfs_log_close_batch(j);
	err = advfs_log_flush_others(sbi);
	if (!err)
		err = advfs_log_append(sbi, j->batch, j->batch_pages);
	if (err) {
		advfs_log_abort(sbi);
		return err;
	}
	j->tail_pg = (j->tail_pg + j->batch_pages) % j->log_pg_count;
	j->disk_stable_lsn = j->batch_stable;
	advfs_log_end_batch(j, true);
	return 0;
}

/* Zero count pages of the ring from pg_idx on */
static int advfs_log_zero(struct advfs_sb_info *sbi, uint32_t pg_idx,
    uint32_t count)
{
	const uint32_t secs = ADVFS_PGSZ >> SECTOR_SHIFT;
	struct block_device *bdev = advfs_log_vol(sbi)->bdev;
	sector_t sector = (sector_t)(sbi->journal.log_blk + pg_idx) * secs;
	loff_t off = (loff_t)sector << SECTOR_SHIFT;

	if (!count)
		return 0;
	if (blkdev_issue_zeroout(bdev, sector, (sector_t)count * secs,
	    GFP_NOFS, 0))
		return -EIO;
	invalidate_inode_pages2_range(bdev->bd_mapping, off >> PAGE_SHIFT,
	    (off + (loff_t)count * ADVFS_PGSZ - 1) >> PAGE_SHIFT);
	return 0;
}

/* The LSNs start with 1 again. There is nothing in memory that has one. */
static void advfs_log_first_lsn(struct advfs_journal *j)
{
	j->next_lsn = 1;
	j->commit_lsn = 0;
	j->stable_lsn = 0;
	j->disk_stable_lsn = 0;
	j->batch_stable = 0;
	j->dir_lsn = 0;
}

static int advfs_log_write_marker(struct advfs_sb_info *sbi, bool zeroed)
{
	struct advfs_journal *j = &sbi->journal;
	advfs_log_pg_t *pg;
	int err;

	pg = kzalloc(sizeof(*pg), GFP_NOFS);
	if (!pg)
		return -ENOMEM;
	pg->hdr.thisPageLSN.num = j->next_lsn;
	pg->hdr.pgType = ADVFS_PGT_FTXLOG;
	pg->hdr.curLastRec = -1;	/* empty = clean */
	pg->trlr.pgType = ADVFS_PGT_FTXLOG;
	/* No advfs_log_make_pg_safe(): this tells it from a record */
	pg->hdr.pgSafe = ADVFS_LOG_DIRTY;
	if (zeroed)
		pg->hdr.firstLogRec.lsn.num = ADVFS_LOG_MARK_ZEROED;
	err = advfs_log_io(sbi, 0, &pg, 1, true);
	kfree(pg);
	return err;
}

/*
 * No record is needed any more, and recovery would see that without page 0, or
 * there is a marker in it already. The marker always goes to page 0, where
 * advfs_log_find_tail() looks first, and records after it start with page 0
 * again. If that first write is torn, the marker is gone, and recovery would
 * replay what it finds in the other pages. So these are zeroed, and then the
 * marker says so. All it has is in the first sector of the page, so there is
 * always one of the two on disk.
 */
static int advfs_log_mark_clean(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	int err;

	err = advfs_log_write_marker(sbi, false);
	if (!err && j->used_pgs > 1)
		err = advfs_log_zero(sbi, 1, j->used_pgs - 1);
	if (err)
		return err;
	if (j->next_lsn >= ADVFS_LOG_LSN_LIMIT)
		advfs_log_first_lsn(j);
	err = advfs_log_write_marker(sbi, true);
	if (err)
		return err;
	j->used_pgs = 0;
	j->restart = false;
	return 0;
}

/* All pages up to commit_lsn get to their place. The caller holds log_lock. */
static int advfs_log_checkpoint(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	int err;

	err = advfs_log_write_batch(sbi);
	if (err)
		return err;
	err = advfs_log_flush(sbi);
	if (err)
		advfs_log_abort(sbi);
	else
		j->stable_lsn = j->commit_lsn;
	return err;
}

/*
 * All pages of all commits get to their place, and a commit record says so. It
 * is not in page 0 but in *last. Then a write to any other page can be torn:
 * recovery needs nothing of them. The caller holds log_lock.
 */
static int advfs_log_write_end(struct advfs_sb_info *sbi, uint32_t *last)
{
	struct advfs_journal *j = &sbi->journal;
	int err;

	do {
		err = advfs_log_checkpoint(sbi);
		if (!err)
			err = advfs_log_add_txn(sbi, 0, NULL, 0);
		if (err)
			return err;
		*last = j->tail_pg;
		err = advfs_log_write_batch(sbi);
		if (err)
			return err;
	} while (!*last);
	return 0;
}

/*
 * Before the log goes on at tail_pg after a crash: pages of the write that has
 * not ended can be there in part, with the LSNs that come next. If the next
 * write is torn as well, the two together could look like a whole page. Older
 * modules also have left whole pages from before the last mount, which could
 * continue the next record. So all pages that the next write can get to and
 * that are not of this round get one without a record.
 *
 * It has the LSN in every sector that a record in its place would have. Page 0
 * needs that: it tells what is new, also if the next record there is torn, see
 * log_map_read(). So it always gets that if it has none or another one.
 */
int advfs_log_clear_torn(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	advfs_log_pg_t *pg, *empty;
	uint32_t i, p, lsn;
	int err = -ENOMEM;

	pg = kmalloc(sizeof(*pg), GFP_NOFS);
	empty = kzalloc(sizeof(*empty), GFP_NOFS);
	if (!pg || !empty)
		goto out;
	empty->hdr.pgType = ADVFS_PGT_FTXLOG;
	empty->trlr.pgType = ADVFS_PGT_FTXLOG;

	err = 0;
	for (i = 0; !err && i < j->log_pg_count; i++) {
		p = (j->tail_pg + i) % j->log_pg_count;
		lsn = j->next_lsn + i - j->log_pg_count;
		if (p ? i >= LOG_BATCH_MAX : !lsn)
			continue;
		/* It can be a record of this round, which is still needed */
		err = advfs_log_read_raw(sbi, p, pg);
		if (err) {
			advfs_log_unreadable(sbi, p);
			break;
		}
		if (log_pg_is_valid(pg) ? pg->hdr.thisPageLSN.num == lsn :
		    p && !memchr_inv(pg, 0, sizeof(*pg)))
			continue;
		empty->hdr.thisPageLSN.num = lsn;
		advfs_log_make_pg_safe(empty);
		empty->hdr.pgSafe = ADVFS_LOG_DIRTY;	/* no record */
		err = advfs_log_io(sbi, p, &empty, 1, true);
	}
out:
	kfree(empty);
	kfree(pg);
	return err;
}

/*
 * After a crash in the first write behind page 0 that has left nothing else:
 * the log is empty, but not marked clean. All of the old records go before
 * page 0, which tells that they are old, is written again.
 */
int advfs_log_forget(struct advfs_sb_info *sbi)
{
	return advfs_log_zero(sbi, 1, sbi->journal.log_pg_count - 1);
}

/*
 * Take old records out of the log before the LSNs come to their end, or if the
 * log has some that look newer than the next ones. If there is a crash in
 * between, recovery must find nothing to do, and must see that. So
 *
 * - advfs_log_write_end().
 * - the other pages are zeroed, but not page 0: what is there is from the time
 *   after the last mount, which tells recovery what is old and what is new.
 * - page 0 gets a commit record with the first LSN. Together with one above
 *   ADVFS_LOG_LSN_WRAPPED or without any other it is the newest, else the
 *   other one is. Both have nothing in front of them to replay.
 * - that other one is zeroed as well.
 *
 * The caller holds log_lock.
 */
static int advfs_log_restart(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	uint32_t last;
	int err;

	err = advfs_log_write_end(sbi, &last);
	if (err)
		return err;

	err = advfs_log_zero(sbi, 1, last - 1);
	if (!err)
		err = advfs_log_zero(sbi, last + 1, j->log_pg_count - last - 1);
	if (!err && j->commit_lsn >= ADVFS_LOG_LSN_LIMIT) {
		advfs_log_first_lsn(j);
		j->tail_pg = 0;
		err = advfs_log_add_txn(sbi, 0, NULL, 0);
		if (err)
			goto out;
		err = advfs_log_write_batch(sbi);
		if (!err)
			err = advfs_log_zero(sbi, last, 1);
		j->stable_lsn = j->commit_lsn;
	}
out:
	if (err)
		advfs_log_abort(sbi);
	else
		j->restart = false;
	return err;
}

static void advfs_log_lock(struct advfs_sb_info *sbi)
{
	mutex_lock(&sbi->journal.log_lock);
}

/* The same before the batch is written, if that can wait a moment */
static void advfs_log_lock_idle(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;

	if (READ_ONCE(j->groups))
		wait_event_timeout(j->group_wait, !READ_ONCE(j->groups),
		    LOG_GROUP_TIME);
	advfs_log_lock(sbi);
}

/* The allocator can have these blocks */
static void advfs_log_give(struct list_head *freed)
{
	struct advfs_run *r, *next;

	list_for_each_entry_safe(r, next, freed, list) {
		advfs_extent_discard_give(r->vol, r->start, r->count);
		atomic64_sub(r->count, &r->vol->freeing);
		kfree(r);
	}
}

static void advfs_log_give_work(struct work_struct *work)
{
	struct advfs_journal *j = container_of(work, struct advfs_journal,
	    give_work);
	LIST_HEAD(freed);

	mutex_lock(&j->log_lock);
	list_splice_init(&j->giving, &freed);
	mutex_unlock(&j->log_lock);
	advfs_log_give(&freed);
}

/* With no batch, the commits that have freed blocks are on disk: the allocator
 * can have them. If they are discarded first, that takes too long for the
 * locks that the caller may have. */
static void advfs_log_unlock(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	LIST_HEAD(freed);

	if (!j->batch_pages && !j->failed && !list_empty(&j->freed)) {
		if (READ_ONCE(sbi->discard)) {
			list_splice_tail_init(&j->freed, &j->giving);
			queue_work(advfs_log_wq, &j->give_work);
		} else {
			list_splice_init(&j->freed, &freed);
		}
	}
	mutex_unlock(&j->log_lock);

	advfs_log_give(&freed);
}

static void advfs_log_batch_work(struct work_struct *work)
{
	struct advfs_sb_info *sbi = container_of(to_delayed_work(work),
	    struct advfs_sb_info, journal.batch_work);

	advfs_log_lock_idle(sbi);
	advfs_log_write_batch(sbi);
	advfs_log_unlock(sbi);
}

/*
 * Let the allocator have blocks that a committed transaction has freed, now or
 * once the commit is on disk.
 */
void advfs_extent_release(struct advfs_volume *vol, advfs_blk_t start,
    uint32_t count)
{
	struct advfs_sb_info *sbi = ADVFS_SB(vol->kern_ctx.sb);
	struct advfs_journal *j = &sbi->journal;
	struct advfs_run *r;

	r = kmalloc(sizeof(*r), GFP_NOFS | __GFP_NOFAIL);
	r->vol = vol;
	r->start = start;
	r->count = count;
	atomic64_add(count, &vol->freeing);

	advfs_log_lock(sbi);
	list_add_tail(&r->list, &j->freed);
	advfs_log_unlock(sbi);
}

/*
 * The allocator found nothing on vol, or on any volume if that is NULL. True if
 * it is worth another try, as there were blocks that waited for their commit to
 * get to the disk. Others can be faster every time, so there is a limit. The
 * caller is not in a transaction.
 */
bool advfs_log_get_freed(struct advfs_sb_info *sbi, struct advfs_volume *vol,
    int *tries)
{
	int64_t freeing = 0;
	uint32_t i;

	if (vol)
		freeing = atomic64_read(&vol->freeing);
	for (i = 0; !vol && i < sbi->max_vd_index; i++)
		freeing += atomic64_read(&sbi->vols[i].freeing);
	if (!freeing || !*tries || READ_ONCE(sbi->journal.failed))
		return false;
	(*tries)--;

	advfs_log_lock(sbi);
	advfs_log_write_batch(sbi);
	advfs_log_unlock(sbi);
	flush_work(&sbi->journal.give_work);
	/* Another thread can be about to give them back */
	schedule_timeout_uninterruptible(1);
	return true;
}

/* Make sure that count more pages do not reach the records that recovery
 * needs */
static int advfs_log_make_room(struct advfs_sb_info *sbi, uint32_t count)
{
	struct advfs_journal *j = &sbi->journal;
	int err;

	if (unlikely(j->restart || j->next_lsn >= ADVFS_LOG_LSN_LIMIT)) {
		err = advfs_log_restart(sbi);
		if (err)
			return err;
	}
	if (advfs_log_used(j) + count <= j->log_pg_count / 4 * 3)
		return 0;

	err = advfs_log_checkpoint(sbi);
	if (err)
		return err;

	/* The next commit record tells recovery about the checkpoint. If the
	 * log is so small that the records in front of it could be
	 * overwritten before it is complete, an empty one goes first. */
	if (advfs_log_used(j) + count > j->log_pg_count) {
		err = advfs_log_add_txn(sbi, 0, NULL, 0);
		if (!err)
			err = advfs_log_write_batch(sbi);
		if (err)
			return err;
	}
	if (advfs_log_used(j) + count > j->log_pg_count) {
		pr_err_ratelimited("the log has %u pages, a transaction needs %u\n",
		    sbi->sb->s_id, j->log_pg_count, count);
		return -ENOSPC;
	}
	return 0;
}

/* The size at which a batch is written although it ends inside a group */
static uint32_t advfs_log_group_pages(const struct advfs_journal *j)
{
	return min(ADVFS_LOG_GROUP_PAGES, j->log_pg_count / 2);
}

/* Whether the batch has to be written now */
static bool advfs_log_batch_full(const struct advfs_journal *j)
{
	return j->batch_pages >= (j->groups ? advfs_log_group_pages(j) :
	    min(ADVFS_LOG_BATCH_PAGES, j->log_pg_count / 4)) ||
	    j->nr_held > LOG_HELD_MAX - LOG_TXN_BUFS;
}

/*
 * The transactions from here to advfs_log_group_end() should be replayed
 * together or not at all. Those of other threads in between are then part of
 * the group too. The caller is not in a transaction.
 */
void advfs_log_group_begin(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;

	advfs_log_lock(sbi);
	/* A checkpoint writes the batch, so better now than in the middle. The
	 * commit record makes the space in front of the checkpoint free. */
	if (!j->groups && j->active && !j->failed && advfs_log_used(j) +
	    advfs_log_group_pages(j) > j->log_pg_count / 4 * 3 &&
	    !advfs_log_checkpoint(sbi) &&
	    !advfs_log_add_txn(sbi, 0, NULL, 0))
		advfs_log_write_batch(sbi);
	WRITE_ONCE(j->groups, j->groups + 1);
	advfs_log_unlock(sbi);
}

void advfs_log_group_end(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	bool last;

	advfs_log_lock(sbi);
	last = j->groups == 1;
	WRITE_ONCE(j->groups, j->groups - 1);
	if (last && advfs_log_batch_full(j))
		advfs_log_write_batch(sbi);
	advfs_log_unlock(sbi);
	if (last)
		wake_up_all(&j->group_wait);
}

/*
 * advfs_log_commit_transaction -- add a transaction to the batch.
 *
 * apply() puts the pages of the transaction into the buffer cache, with
 * advfs_log_hold() if there is a log. It runs under log_lock, so that a
 * checkpoint covers the pages of every commit before it.
 */
int advfs_log_commit_transaction(struct advfs_sb_info *sbi,
    uint32_t txn_id,
    const struct advfs_ftx_rec *records, uint32_t nr_records,
    void (*apply)(struct advfs_sb_info *sbi, struct advfs_ftx_slot *slot),
    struct advfs_ftx_slot *slot)
{
	struct advfs_journal *j = &sbi->journal;
	uint32_t i, count = 1;
	bool dir = false;
	int err;

	/* Also when the log is closed already, during unmount */
	if (READ_ONCE(j->failed))
		return -EIO;
	if (!j->active) {
		apply(sbi, slot);
		return 0;
	}

	for (i = 0; i < nr_records; i++) {
		if (!records[i].redo_data)
			continue;
		count++;
		dir |= advfs_agent_is_dir(records[i].agent_id);
	}

	advfs_log_lock(sbi);
	err = j->failed ? -EIO : advfs_log_make_room(sbi, count);
	if (!err)
		err = advfs_log_add_txn(sbi, txn_id, records, nr_records);
	if (!err) {
		if (dir)
			j->dir_lsn = j->commit_lsn;
		apply(sbi, slot);
		/* An error ends the log. This transaction is in memory like
		 * the ones before it: whoever syncs it gets the error. */
		if (advfs_log_batch_full(j))
			advfs_log_write_batch(sbi);
	} else if (err == -EIO) {
		advfs_log_abort(sbi);
	}
	advfs_log_unlock(sbi);
	return err;
}

/* Wait until all commits are on stable storage, and all data that has been
 * written before */
int advfs_log_force(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	uint32_t i;
	int err = 0;

	advfs_log_lock_idle(sbi);
	if (j->failed) {
		err = -EIO;
	} else if (j->batch_pages) {
		/* That flushes all volumes, also ones that are being emptied */
		err = advfs_log_write_batch(sbi);
	} else if (!j->active) {
		/* No log: commits only went to the buffer cache */
		err = advfs_log_flush(sbi);
	} else {
		for (i = 1; i <= sbi->max_vd_index; i++) {
			struct advfs_volume *vol = advfs_extent_volume(sbi, i);

			if (vol && vol->bdev && blkdev_issue_flush(vol->bdev))
				err = -EIO;
		}
		/* Metadata can have been in that cache */
		if (err)
			advfs_log_abort(sbi);
	}
	advfs_log_unlock(sbi);
	return err;
}

/*
 * Before the blocks of a directory are freed. Replaying a name writes to the
 * page of the directory that the name was in. By then the page can have data
 * of a file, or belong to a new directory with the same tag, so records of
 * names must not be replayed any more once the directory is gone.
 */
int advfs_log_settle_dirs(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	int err = 0;

	advfs_log_lock(sbi);
	if (j->failed)
		err = -EIO;
	else if (j->active && j->dir_lsn > j->stable_lsn)
		err = advfs_log_checkpoint(sbi);
	advfs_log_unlock(sbi);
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
static int advfs_log_zero_extent(struct advfs_volume *lv, advfs_blk_t log_blk,
    uint32_t log_pgs)
{
	const uint32_t secs = ADVFS_PGSZ >> SECTOR_SHIFT;

	if (!lv->io.write)
		return -EIO;
	if (blkdev_issue_zeroout(lv->bdev, (sector_t)log_blk * secs,
	    (sector_t)log_pgs * secs, GFP_KERNEL, 0) ||
	    blkdev_issue_flush(lv->bdev))
		return -EIO;
	return 0;
}

/* Pages of a new log: a 256th of its volume. The larger it is, the more often
 * a page of metadata changes before a checkpoint writes it. */
#define LOG_NEW_MIN	64	/* on a full volume */
#define LOG_NEW_SMALL	512
#define LOG_NEW_LARGE	8192

/*
 * advfs_log_init -- discover or allocate the operational log.
 *
 * Reads RBMT cell 3 for an existing log extent. If not found, allocates
 * from SBM and updates RBMT. Then initializes the log state and finds
 * the write tail.
 *
 * Absorbs the log discovery logic from the deleted advfs_journal_init.
 */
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
		    "already set at blk %llu — using existing\n", j->log_blk);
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
		advfs_bmt_page_t *rbmt2;
		advfs_extent_rec_t *xxr2;
		advfs_mcell_rec_t *xhdr2;
		advfs_blk_t log_blk = 0;
		uint32_t log_pgs;
		uint64_t pgs;

		/* The device can be larger than the volume. The number has to
		 * be a multiple of 4. */
		pgs = lv->vd_blk_cnt ?:
		    (uint64_t)bdev_nr_bytes(lv->bdev) / ADVFS_PGSZ;
		log_pgs = clamp_t(uint64_t, pgs / 256, LOG_NEW_SMALL,
		    LOG_NEW_LARGE);
		log_pgs = rounddown_pow_of_two(log_pgs);
		while (advfs_extent_alloc(sbi->sb, log_pgs, &log_blk)) {
			log_pgs /= 2;
			if (log_pgs < LOG_NEW_MIN)
				break;
		}

		if (log_pgs < LOG_NEW_MIN) {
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
			advfs_extent_free(sbi->sb, log_blk, log_pgs);
			j->active = false;
			return -ENOMEM;
		}

		rc = advfs_bmt_read_page(&lv->io, MSFS_RESERVED_BLKS, rbmt2);
		if (rc != ADVFS_E_OK) {
			kfree(rbmt2);
			advfs_extent_free(sbi->sb, log_blk, log_pgs);
			j->active = false;
			return -EIO;
		}

		xhdr2 = (advfs_mcell_rec_t *)advfs_mcell_find_rec(
		    &rbmt2->bsMCA[3], ADVFS_BSR_XTNTS);
		if (xhdr2 && xhdr2->bCnt >=
		    sizeof(*xhdr2) + sizeof(*xxr2)) {
			xxr2 = (advfs_extent_rec_t *)(xhdr2 + 1);
			xxr2->firstXtnt.xCnt = ADVFS_W16(2);
			xxr2->firstXtnt.bsXA[0].bfPage = ADVFS_W32(0);
			xxr2->firstXtnt.bsXA[0].vdBlk =
			    ADVFS_W32(advfs_blk_to_disk(log_blk));
			xxr2->firstXtnt.bsXA[1].bfPage = ADVFS_W32(log_pgs);
			xxr2->firstXtnt.bsXA[1].vdBlk =
			    ADVFS_W32(ADVFS_XTNT_TERM);
		}

		/* If this fails nobody knows whether the page is on disk with
		 * the log in it, so the blocks stay allocated */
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
		    "advfs: log allocated %u pages at block %llu\n",
		    log_pgs, log_blk);
	}

init_state:
	j->batch = kcalloc(LOG_BATCH_MAX, sizeof(*j->batch), GFP_KERNEL);
	j->held = kcalloc(LOG_HELD_MAX, sizeof(*j->held), GFP_KERNEL);
	if (!j->batch || !j->held) {
		j->active = false;
		return -ENOMEM;
	}
	if (j->log_pg_count < LOG_MIN_PAGES ||
	    j->log_pg_count > LOG_MAX_PAGES ||
	    (j->log_blk + j->log_pg_count) * ADVFS_PGSZ >
	    bdev_nr_bytes(lv->bdev)) {
		pr_err("no valid log: %u pages at block %llu\n",
		    sbi->sb->s_id, j->log_pg_count, j->log_blk);
		j->active = false;
		return -EUCLEAN;
	}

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
	j->disk_stable_lsn = j->commit_lsn;
	if (!rc && j->restart && lv->io.write && !sbi->norecovery) {
		/* Records of an older module, or of a torn first write */
		rc = advfs_log_mark_clean(sbi);
		j->commit_lsn = j->next_lsn - 1;
		j->stable_lsn = j->commit_lsn;
		j->disk_stable_lsn = j->commit_lsn;
	}
	return rc;
}

/* Before anything else of sbi is initialized */
void advfs_log_setup(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;

	mutex_init(&j->log_lock);
	init_waitqueue_head(&j->group_wait);
	INIT_LIST_HEAD(&j->freed);
	INIT_LIST_HEAD(&j->giving);
	INIT_DELAYED_WORK(&j->batch_work, advfs_log_batch_work);
	INIT_WORK(&j->give_work, advfs_log_give_work);
}

int advfs_log_init_wq(void)
{
	/* Writeback can wait for it */
	advfs_log_wq = alloc_workqueue("advfs", WQ_MEM_RECLAIM | WQ_UNBOUND,
	    0);
	return advfs_log_wq ? 0 : -ENOMEM;
}

void advfs_log_destroy_wq(void)
{
	destroy_workqueue(advfs_log_wq);
}

/* Free what belongs to the log. A batch that is left could not be written. */
void advfs_log_destroy(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	struct advfs_run *r, *next;

	cancel_delayed_work_sync(&j->batch_work);
	flush_work(&j->give_work);
	j->active = false;
	advfs_log_end_batch(j, false);
	list_for_each_entry_safe(r, next, &j->freed, list)
		kfree(r);
	INIT_LIST_HEAD(&j->freed);
	kfree(j->batch);
	kfree(j->held);
	j->batch = NULL;
	j->held = NULL;
}

/* Take the pages of all commits to disk, and all else that was written. This
 * one is also for a caller whose locks can keep a group from ending. */
int advfs_log_sync_now(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	int err;

	advfs_log_lock(sbi);
	if (j->failed)
		err = -EIO;
	else if (j->active)
		err = advfs_log_checkpoint(sbi);
	else	/* no log: commits only went to the buffer cache */
		err = advfs_log_flush(sbi);
	advfs_log_unlock(sbi);
	/* Volumes can go away after this */
	flush_work(&j->give_work);
	return err;
}

int advfs_log_sync(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;

	wait_event_timeout(j->group_wait, !READ_ONCE(j->groups),
	    LOG_GROUP_TIME);
	return advfs_log_sync_now(sbi);
}

/*
 * End the log, at unmount and after a replay. A log that is marked clean is
 * not looked at by the next mount, and neither are files without links. If
 * there can be some, a commit record without changes ends the log instead.
 */
int advfs_log_shutdown(struct advfs_sb_info *sbi)
{
	struct advfs_journal *j = &sbi->journal;
	uint32_t last;
	int err;

	if (!j->active || j->failed || !advfs_log_vol(sbi)->io.write)
		return 0;

	if (READ_ONCE(sbi->orphans)) {
		advfs_log_lock(sbi);
		err = advfs_log_checkpoint(sbi);
		if (!err)
			err = advfs_log_add_txn(sbi, 0, NULL, 0);
		if (!err)
			err = advfs_log_write_batch(sbi);
		advfs_log_unlock(sbi);
		if (err)
			pr_err("the end of the log is not written (%d), the next mount replays all of it\n",
			    sbi->sb->s_id, err);
		return err;
	}

	advfs_log_lock(sbi);
	err = advfs_log_checkpoint(sbi);
	/* If nothing was written to the log, it still is marked clean */
	if (!err && j->used_pgs) {
		err = advfs_log_write_end(sbi, &last);
		if (!err)
			err = advfs_log_mark_clean(sbi);
	}
	advfs_log_unlock(sbi);
	if (err)
		pr_err("the log is not marked clean, the next mount replays it\n",
		    sbi->sb->s_id);
	return err;
}
