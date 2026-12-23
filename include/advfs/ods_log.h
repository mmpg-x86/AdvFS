/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AdvFS FTX log helpers.
 *
 * Pure-C, inline helpers for inspecting and iterating log pages.
 * All functions are side-effect-free; no I/O, no malloc, no printf.
 *
 * Rules:
 *   - Only <stdint.h>, <stddef.h>, <stdbool.h> (via ods.h) are permitted.
 *   - No external library calls.
 *
 * The on-disk log types (advfs_log_pg_t, advfs_log_rec_hdr_t, etc.) are
 * defined in ods.h.  This header provides helpers to inspect a page
 * already loaded into memory and to walk its records sequentially.
 *
 * Reference: src/sys/external/gpl2/msfs/dist/bs/ms_logger.c
 *            (lgr_read, lgr_writev, page walking loops)
 */

#ifndef _ADVFS_ODS_LOG_H_
#define _ADVFS_ODS_LOG_H_

#include "ods.h"

/* ------------------------------------------------------------------ */
/* advfs_log_iter_t -- forward-walking iterator over a log page       */
/* ------------------------------------------------------------------ */
/*
 * Holds the iteration state for one pass over the records stored in
 * advfs_log_pg_t.data[].  The iterator returns one record header per
 * call to advfs_log_iter_next() and stops when:
 *   - wordCnt is 0 or implausibly large (corrupt / end sentinel), or
 *   - the next record would begin past the last word written on the
 *     page (cur >= ADVFS_DATA_WORDS_PG), or
 *   - done is set to true.
 *
 * The iterator does not perform I/O; it operates on a single in-memory
 * page.  Callers needing multi-page traversal must reload the page and
 * reinitialise the iterator.
 */
typedef struct advfs_log_iter {
	const advfs_log_pg_t *pg;	/* page being iterated (never NULL after init) */
	uint16_t              cur;	/* next record's word offset into data[] */
	bool                  done;	/* true when no more records remain */
} advfs_log_iter_t;

/* ------------------------------------------------------------------ */
/* advfs_log_is_clean -- true if log page header is in safe format    */
/* ------------------------------------------------------------------ */
/*
 * Returns true when pgSafe == ADVFS_LOG_CLEAN (1), meaning the page
 * has had lgr_make_pg_safe() applied and its thisPageLSN has been
 * stamped into the first word of every 512-byte block.
 *
 * A false return (pgSafe == ADVFS_LOG_DIRTY) indicates the page is
 * currently being written and must not be used for crash recovery.
 */
static inline bool
advfs_log_is_clean(const advfs_log_header_t *hdr)
{
	return (hdr != NULL && hdr->pgSafe == ADVFS_LOG_CLEAN);
}

/* ------------------------------------------------------------------ */
/* advfs_log_iter_init -- initialise a log page record iterator       */
/* ------------------------------------------------------------------ */
/*
 * Prepares *it to iterate over records in *pg starting from word
 * offset 0 of data[].  If either pointer is NULL the iterator is
 * marked done immediately.
 *
 * The page must already be in memory; the caller is responsible for
 * loading it from disk and validating it with advfs_log_header_validate()
 * before calling this function.
 */
static inline void
advfs_log_iter_init(advfs_log_iter_t *it, const advfs_log_pg_t *pg)
{
	if (it == NULL)
		return;

	if (pg == NULL) {
		it->pg   = NULL;
		it->cur  = 0;
		it->done = true;
		return;
	}

	it->pg   = pg;
	it->cur  = 0;
	it->done = false;
}

/* ------------------------------------------------------------------ */
/* advfs_log_iter_next -- advance iterator and return next rec header  */
/* ------------------------------------------------------------------ */
/*
 * Returns a pointer to the advfs_log_rec_hdr_t at the current offset,
 * then advances the cursor by wordCnt so the next call returns the
 * following record.
 *
 * Returns NULL when:
 *   - the iterator is done or was initialised with a NULL page,
 *   - there is not enough room at the current offset for a full header,
 *   - wordCnt is 0 (end-of-page sentinel written by lgr_writev), or
 *   - wordCnt would advance past the end of the data[] array.
 *
 * The returned pointer is valid only as long as the underlying page
 * buffer remains accessible.  Do not free or modify the page while
 * holding a pointer returned by this function.
 *
 * Callers should also check rec->nextRec against logEndOfRecords to
 * detect the true end of the log (as opposed to the end of one page).
 */
static inline const advfs_log_rec_hdr_t *
advfs_log_iter_next(advfs_log_iter_t *it)
{
	const advfs_log_rec_hdr_t *rec;
	uint32_t next_off;

	if (it == NULL || it->done || it->pg == NULL)
		return NULL;

	/* Guard: need at least ADVFS_LOG_REC_HDR_WORDS words remaining. */
	if ((uint32_t)it->cur + ADVFS_LOG_REC_HDR_WORDS > ADVFS_DATA_WORDS_PG) {
		it->done = true;
		return NULL;
	}

	/*
	 * Cast the data word array slot to a record header pointer.
	 * data[] is uint32_t; advfs_log_rec_hdr_t is __attribute__((packed))
	 * and word-aligned on-disk.  This cast matches the OG code pattern
	 * in ms_logger.c: (logRecHdrT *) &pgP->data[offset].
	 */
	rec = (const advfs_log_rec_hdr_t *)(const void *)&it->pg->data[it->cur];

	/* wordCnt == 0 is the end-of-written-data sentinel. */
	if (rec->wordCnt == 0) {
		it->done = true;
		return NULL;
	}

	/* wordCnt must cover at least the header itself and fit in data[]. */
	if (rec->wordCnt < ADVFS_LOG_REC_HDR_WORDS ||
	    (uint32_t)it->cur + rec->wordCnt > ADVFS_DATA_WORDS_PG) {
		it->done = true;
		return NULL;
	}

	next_off = (uint32_t)it->cur + rec->wordCnt;
	it->cur  = (uint16_t)next_off;

	if (it->cur >= ADVFS_DATA_WORDS_PG)
		it->done = true;

	return rec;
}

#endif /* _ADVFS_ODS_LOG_H_ */
