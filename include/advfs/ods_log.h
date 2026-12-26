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

	/* wordCnt must cover at least the header itself and fit in data[].
	 * Do not add to it: it can be anything, and the sum would wrap. */
	if (rec->wordCnt < ADVFS_LOG_REC_HDR_WORDS ||
	    rec->wordCnt > ADVFS_DATA_WORDS_PG - (uint32_t)it->cur) {
		it->done = true;
		return NULL;
	}

	next_off = (uint32_t)it->cur + rec->wordCnt;
	it->cur  = (uint16_t)next_off;

	if (it->cur >= ADVFS_DATA_WORDS_PG)
		it->done = true;

	return rec;
}

/* ------------------------------------------------------------------ */
/* Records of the port's journal                                      */
/* ------------------------------------------------------------------ */
/*
 * The payload of a log record is the agent id, a word that is 1 for redo
 * and 0 for undo, and the record of that agent below.  Agent id 0 is the
 * commit record.  All fields are little-endian.
 */

/*
 * The LSN has 32 bits. Before it wraps around the log is zeroed and starts
 * again with 1. Logs that went past the end have been written by older modules:
 * they have LSNs above ADVFS_LOG_LSN_WRAPPED next to very small ones, which are
 * newer.
 */
#define ADVFS_LOG_LSN_LIMIT	0xE0000000U
#define ADVFS_LOG_LSN_WRAPPED	0xF0000000U

/*
 * firstLogRec.lsn of the page that marks the log as clean, if there is no older
 * record behind it: all other pages have been zeroed. Else 0. A crash in the
 * first write after the mark can leave the pages of that write there, but not
 * its first page, which replaces the mark. Then nothing old may be found.
 */
#define ADVFS_LOG_MARK_ZEROED	0x4B43484CU

/*
 * Data words of a commit record: the transaction id, 0xFFFFFFFF, the LSN up
 * to which earlier commits have all their pages on disk, and the LSN of the
 * first record of the transaction (the commit's own LSN if it has none).
 * Older records end after the second or the third word.
 *
 * There can be a fifth word. If it is not 0, the transactions behind this one
 * belong to it: without them blocks are in use that no file has. Recovery does
 * not end the log here unless it has to.
 *
 * There can be a sixth word, the LSN of the first page of the log that was
 * written together with this record. What is in front of it was on disk before
 * that write began. If it is missing now, it was lost later.
 */
#define ADVFS_LOG_COMMIT_WORDS	4
#define ADVFS_LOG_COMMIT_MORE	4	/* index of the fifth word */
#define ADVFS_LOG_COMMIT_WRITE	5	/* index of the sixth word */

/* FTA_FS_UPDATE_V1 agent (Phase 3.1c) */
#define FTA_FS_UPDATE_V1	44

/* FTA_BS_BMT agents (Phase 3.1d) */
#define FTA_BS_BMT_FREE_MCELL_V1	5
#define FTA_BS_BMT_PUT_REC_V1		6
#define FTA_BS_BMT_ALLOC_MCELL_V1	7
#define FTA_BS_BMT_DEL_REC_V1		8

struct ftx_mcell_rec {
	uint32_t version;		/* 1 */
	uint32_t bmt_page;		/* BMT page index (rel to bmt_blk) */
	uint32_t cell;			/* cell index within page */
	uint32_t prev_free_cell;	/* undo: previous nextfreeMCId.cell */
	uint32_t prev_free_count;	/* undo: previous freeMcellCnt */
	uint32_t prev_free_page;	/* undo: previous nextfreeMCId.page
					 * (may differ from bmt_page for
					 * cross-page free lists) */
};

/*
 * FTA_BS_BMT_PUT_REC_V1 redo: one mcell and the free list head of its BMT
 * page, as the transaction left them. Every change to a BMT page is logged
 * this way, so that replay needs nothing but the record.
 */
struct ftx_cell_rec {
	uint32_t		version;	/* 1 */
	uint32_t		vd_index;	/* volume of the BMT */
	uint32_t		bmt_page;	/* BMT page index (or RBMT) */
	uint32_t		cell;		/* cell index within page */
	advfs_mcell_id_t	nextfree;	/* page header nextfreeMCId */
	uint32_t		free_cnt;	/* page header freeMcellCnt */
	advfs_mcell_t		mc;
};

/*
 * The same for a cell of the RBMT, which has the extent maps of the BMT and
 * the tag directory. bmt_page is a page of the RBMT. Records behind this one
 * can be about pages that the maps did not have before.
 */
#define FTA_BS_RBMT_PUT_REC_V1		52

/* FTA_BS_TAG agent (Phase 3.1g) */
#define FTA_BS_TAG_WRITE_V1		40

struct ftx_tag_rec {
	uint32_t		version;	/* 1 */
	uint32_t		slot;		/* page * ADVFS_TD_TAGS_PG +
						 * slot: the tag number */
	advfs_tag_record_t	old_val;	/* 8B previous slot state */
	advfs_tag_record_t	new_val;	/* 8B new slot state */
};

/* FTA_BS_SBM agents (Phase 3.1e) */
#define FTA_BS_SBM_ALLOC_BITS_V1	33
#define FTA_BS_SBM_FREE_BITS_V1	36

struct ftx_sbm_rec {
	uint32_t version;		/* 1 */
	uint32_t vd_index;		/* volume index (1-based) */
	uint32_t start_cluster;
	uint32_t count;
	uint32_t _reserved[2];		/* Phase 5 COW */
};

/* FTA_BS_XTNT agents (Phase 3.1f) */
#define FTA_BS_XTNT_UPD_REC_V1		17
#define FTA_BS_XTNT_CRT_REC		18
#define FTA_BS_XTNT_DEL_REC		19

struct ftx_xtnt_rec {
	uint32_t	version;		/* 1 */
	uint32_t	tag_num;
	uint16_t	old_xcnt;
	uint16_t	new_xcnt;
	advfs_extent_t	old_xt[ADVFS_BMT_XTNTS];	/* 16B */
	advfs_extent_t	new_xt[ADVFS_BMT_XTNTS];	/* 16B */
};

/* FTA_FS directory entry agents (Phase 3.1g) */
#define FTA_FS_REMOVE_V1		43
#define FTA_FS_INSERT_V1		46
#define FTA_FS_LINK_V1			47
#define FTA_FS_CREATE_V1		48

struct ftx_dir_rec {
	uint32_t version;		/* 2; 1 ends before slot_size */
	uint32_t dir_tag;		/* parent directory tag.num */
	uint32_t page_idx;		/* directory page index */
	uint32_t entry_offset;		/* byte offset within page */
	uint16_t entry_size;		/* total entry size */
	uint16_t namecount;
	uint32_t child_tag;		/* entry's tag.num */
	uint32_t child_seq;		/* entry's tag.seq */
	char     name[256];		/* name bytes (fixed max) */
	uint32_t slot_size;		/* bytes at entry_offset that the
					 * entry and the free entry behind
					 * it take up; replay must not touch
					 * anything after them */
};

struct ftx_stat_rec {
	uint32_t version;
	uint32_t tag_num;
	uint64_t old_size;
	uint64_t new_size;
	uint32_t old_mode;
	uint32_t new_mode;
	uint32_t old_nlink;
	uint32_t new_nlink;
};

/* FTA_BS_VD agents (Phase 4.3 — online volume add/remove) */
#define FTA_BS_VD_ADD_V1		50
#define FTA_BS_VD_REMOVE_V1		51

struct ftx_vd_add_rec {
	uint32_t		version;	/* 1 */
	uint32_t		vd_index;
	uint32_t		old_vd_count;
	uint32_t		new_vd_count;
	advfs_vol_member_t	saved_member;	/* redo: write this entry */
};

struct ftx_vd_remove_rec {
	uint32_t		version;	/* 1 */
	uint32_t		vd_index;
	uint32_t		old_vd_count;
	uint32_t		new_vd_count;
	advfs_vol_member_t	saved_member;	/* undo: restore entry */
};

/* On disk: neither the compiler nor an edit may change these */
ADVFS_STATIC_ASSERT(sizeof(struct ftx_mcell_rec) == 24, ftx_mcell_rec_sz);
ADVFS_STATIC_ASSERT(sizeof(struct ftx_cell_rec) == 316, ftx_cell_rec_sz);
ADVFS_STATIC_ASSERT(sizeof(struct ftx_tag_rec) == 24, ftx_tag_rec_sz);
ADVFS_STATIC_ASSERT(sizeof(struct ftx_sbm_rec) == 24, ftx_sbm_rec_sz);
ADVFS_STATIC_ASSERT(sizeof(struct ftx_xtnt_rec) == 44, ftx_xtnt_rec_sz);
ADVFS_STATIC_ASSERT(sizeof(struct ftx_dir_rec) == 288, ftx_dir_rec_sz);
ADVFS_STATIC_ASSERT(sizeof(struct ftx_stat_rec) == 40, ftx_stat_rec_sz);
ADVFS_STATIC_ASSERT(sizeof(struct ftx_vd_add_rec) == 48, ftx_vd_add_rec_sz);
ADVFS_STATIC_ASSERT(sizeof(struct ftx_vd_remove_rec) == 48, ftx_vd_remove_rec_sz);

#endif /* _ADVFS_ODS_LOG_H_ */
