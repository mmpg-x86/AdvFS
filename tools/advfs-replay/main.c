/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs-replay -- AdvFS FTX journal scanner / verifier
 *
 * Commands:
 *   scan   -- locate the log via RBMT cell 3, read all log pages, print
 *             page sequence numbers and LSNs; detect wraparound.
 *   dump   -- walk every record on every log page and print its header
 *             fields: LSN, wordCnt, segment index.
 *   verify -- check log page CRCs, trailer consistency, detect torn writes.
 *
 * Usage: advfs-replay <image> <scan|dump|verify>
 *
 * All block numbers are in ADVFS_PGSZ (8192-byte) units.
 *
 * Navigation:
 *   RBMT cell 3 BSR_XTNTS -> FTX log extent(s)
 *   In a fresh mkfs image xCnt == 1 and bsXA[0].vdBlk == ADVFS_XTNT_TERM,
 *   meaning no log pages are allocated → log is clean / empty.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#include "advfs/ods.h"
#include "advfs/ods_validate.h"
#include "advfs/ods_log.h"
#include "advfs/advfs_errno.h"

/* Block number to byte offset */
#define BLK_OFF(blk)	((off_t)(blk) * (off_t)ADVFS_PGSZ)

/* RBMT cell that holds BSR_XTNTS for the FTX log (BFM_FTXLOG) */
#define RBMT_CELL_FTXLOG	3U

/* ------------------------------------------------------------------ */
/* I/O helpers                                                         */
/* ------------------------------------------------------------------ */

static int
read_blk(int fd, uint32_t blk, void *buf, size_t sz)
{
	ssize_t n = pread(fd, buf, sz, BLK_OFF(blk));
	if (n < 0 || (size_t)n != sz) {
		fprintf(stderr, "replay: pread block %u failed\n", blk);
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Record scanner (same pattern as advfsdb)                           */
/* ------------------------------------------------------------------ */

static const void *
find_record(const advfs_mcell_t *mc, uint8_t want)
{
	const uint8_t    *p   = mc->bsMR0;
	const uint8_t    *end = mc->bsMR0 + ADVFS_BSC_R_SZ;
	advfs_mcell_rec_t hdr;

	while (p + sizeof(hdr) <= end) {
		memcpy(&hdr, p, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL)
			break;
		if (hdr.bCnt < (uint16_t)sizeof(hdr))
			break;
		if (hdr.type == want)
			return p + sizeof(hdr);
		p += ((size_t)hdr.bCnt + 3U) & ~3U;
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* get_log_extents -- read RBMT cell 3 BSR_XTNTS                     */
/* ------------------------------------------------------------------ */

/*
 * Fills out_xr with the BSR_XTNTS record from RBMT cell 3 (BFM_FTXLOG).
 * Returns 0 on success, -1 on error.
 *
 * The caller inspects xr->firstXtnt.xCnt and bsXA[0].vdBlk to decide
 * whether any log pages are actually allocated.
 */
static int
get_log_xtnts(int fd, advfs_extent_rec_t *out_xr)
{
	advfs_bmt_page_t         rbmt;
	const advfs_extent_rec_t *xr;

	if (read_blk(fd, MSFS_RESERVED_BLKS, &rbmt, sizeof(rbmt)) != 0)
		return -1;

	xr = (const advfs_extent_rec_t *)(const void *)
	    find_record(&rbmt.bsMCA[RBMT_CELL_FTXLOG], ADVFS_BSR_XTNTS);
	if (xr == NULL) {
		fprintf(stderr,
		    "replay: no BSR_XTNTS in RBMT cell %u (FTX log)\n",
		    RBMT_CELL_FTXLOG);
		return -1;
	}

	memcpy(out_xr, xr, sizeof(*out_xr));
	return 0;
}

/* ------------------------------------------------------------------ */
/* cmd_scan                                                            */
/* ------------------------------------------------------------------ */

/*
 * Locate the log extent, enumerate every allocated log page, print its
 * page number, thisPageLSN, pgSafe state, and curLastRec.
 *
 * Wraparound detection: tracks the last LSN seen; if the current page's
 * LSN is lower, the log has wrapped.
 */
static int
cmd_scan(int fd)
{
	advfs_extent_rec_t xr;
	advfs_log_pg_t     pg;
	uint32_t           log_start_blk;
	uint32_t           log_npgs;
	uint32_t           pgno;
	uint32_t           prev_lsn_num;
	uint32_t           nclean, ndirty, nwrap;
	int                rc;

	if (get_log_xtnts(fd, &xr) != 0)
		return -1;

	/*
	 * Fresh mkfs image: xCnt == 1 and bsXA[0].vdBlk == ADVFS_XTNT_TERM
	 * meaning no log pages have been allocated yet.
	 */
	if (xr.firstXtnt.xCnt < 2U ||
	    xr.firstXtnt.bsXA[0].vdBlk == ADVFS_XTNT_TERM) {
		printf("log: 0 committed transactions, log is clean\n");
		return 0;
	}

	/*
	 * Extent map: bsXA[i].vdBlk = start block of run i,
	 * bsXA[i+1].vdBlk = end sentinel (ADVFS_XTNT_TERM) or next run.
	 * For Stage 1 (single-extent log) we only walk bsXA[0]..bsXA[xCnt-1].
	 * log_npgs = bsXA[xCnt-1].bfPage - bsXA[0].bfPage
	 * (the terminating entry's bfPage = total log page count).
	 */
	log_start_blk = xr.firstXtnt.bsXA[0].vdBlk;
	log_npgs      = xr.firstXtnt.bsXA[xr.firstXtnt.xCnt - 1U].bfPage;

	if (log_npgs == 0) {
		printf("log: 0 committed transactions, log is clean\n");
		return 0;
	}

	printf("log: start_blk=%u npgs=%u\n", log_start_blk, log_npgs);

	prev_lsn_num = 0;
	nclean = ndirty = nwrap = 0;

	for (pgno = 0; pgno < log_npgs; pgno++) {
		uint32_t blk     = log_start_blk + pgno;
		uint32_t cur_lsn;

		if (read_blk(fd, blk, &pg, sizeof(pg)) != 0)
			return -1;

		rc = advfs_log_header_validate(&pg.hdr);
		if (rc != ADVFS_E_OK) {
			printf("  page %5u  blk=%u  [invalid header rc=%d]\n",
			    pgno, blk, rc);
			continue;
		}

		if (pg.hdr.pgSafe == ADVFS_LOG_CLEAN)
			nclean++;
		else
			ndirty++;

		cur_lsn = pg.hdr.thisPageLSN.num;

		if (prev_lsn_num != 0 && cur_lsn < prev_lsn_num) {
			nwrap++;
			printf("  page %5u  blk=%-6u  lsn=%-10u  %s"
			    "  curLast=%-5d  <<WRAP>>\n",
			    pgno, blk, cur_lsn,
			    pg.hdr.pgSafe == ADVFS_LOG_CLEAN ? "CLEAN" : "DIRTY",
			    (int)pg.hdr.curLastRec);
		} else {
			printf("  page %5u  blk=%-6u  lsn=%-10u  %s"
			    "  curLast=%d\n",
			    pgno, blk, cur_lsn,
			    pg.hdr.pgSafe == ADVFS_LOG_CLEAN ? "CLEAN" : "DIRTY",
			    (int)pg.hdr.curLastRec);
		}

		prev_lsn_num = cur_lsn;
	}

	printf("scan: %u pages  clean=%u  dirty=%u  wraps=%u\n",
	    log_npgs, nclean, ndirty, nwrap);
	return 0;
}

/* ------------------------------------------------------------------ */
/* cmd_dump                                                            */
/* ------------------------------------------------------------------ */

/*
 * Walk every valid log page.  For each page walk its records with
 * advfs_log_iter_next() and print the record header fields.
 */
static int
cmd_dump(int fd)
{
	advfs_extent_rec_t xr;
	advfs_log_pg_t     pg;
	uint32_t           log_start_blk;
	uint32_t           log_npgs;
	uint32_t           pgno;
	uint64_t           total_recs;

	if (get_log_xtnts(fd, &xr) != 0)
		return -1;

	if (xr.firstXtnt.xCnt < 2U ||
	    xr.firstXtnt.bsXA[0].vdBlk == ADVFS_XTNT_TERM) {
		printf("dump: log is empty (no pages allocated)\n");
		return 0;
	}

	log_start_blk = xr.firstXtnt.bsXA[0].vdBlk;
	log_npgs      = xr.firstXtnt.bsXA[xr.firstXtnt.xCnt - 1U].bfPage;

	if (log_npgs == 0) {
		printf("dump: log is empty\n");
		return 0;
	}

	total_recs = 0;

	for (pgno = 0; pgno < log_npgs; pgno++) {
		uint32_t           blk = log_start_blk + pgno;
		advfs_log_iter_t   it;
		const advfs_log_rec_hdr_t *rec;
		uint32_t           rec_idx;

		if (read_blk(fd, blk, &pg, sizeof(pg)) != 0)
			return -1;

		if (advfs_log_header_validate(&pg.hdr) != ADVFS_E_OK)
			continue;

		/* Skip unwritten pages (curLastRec == -1, no records) */
		if (pg.hdr.curLastRec < 0)
			continue;

		advfs_log_iter_init(&it, &pg);
		rec_idx = 0;

		while ((rec = advfs_log_iter_next(&it)) != NULL) {
			printf("  pg=%u  rec=%u  lsn=%-10u"
			    "  wordCnt=%-5u  seg=%u%s\n",
			    pgno, rec_idx,
			    rec->lsn.num,
			    rec->wordCnt,
			    rec->segment & ~ADVFS_LOG_MORE_SEGS,
			    (rec->segment & ADVFS_LOG_MORE_SEGS) ? "+" : "");
			rec_idx++;
			total_recs++;
		}
	}

	printf("dump: %llu records across %u pages\n",
	    (unsigned long long)total_recs, log_npgs);
	return 0;
}

/* ------------------------------------------------------------------ */
/* cmd_verify                                                          */
/* ------------------------------------------------------------------ */

/*
 * For each log page:
 *   1. Validate header with advfs_log_header_validate().
 *   2. Check trailer pgType == ADVFS_PGT_FTXLOG.
 *   3. Compare trailer dmnId with header dmnId.
 *   4. Torn-write detection: on a CLEAN page, verify that the first word
 *      of each 512-byte sector (16 sectors × 512 = 8192) equals
 *      thisPageLSN.  (lgr_make_pg_safe() stamps it there.)
 *      Sector 0 carries the header so we check sectors 1-15.
 */
static int
cmd_verify(int fd)
{
	advfs_extent_rec_t xr;
	advfs_log_pg_t     pg;
	uint32_t           log_start_blk;
	uint32_t           log_npgs;
	uint32_t           pgno;
	uint32_t           errors;

	if (get_log_xtnts(fd, &xr) != 0)
		return -1;

	if (xr.firstXtnt.xCnt < 2U ||
	    xr.firstXtnt.bsXA[0].vdBlk == ADVFS_XTNT_TERM) {
		printf("[OK]  verify: log is empty, nothing to check\n");
		printf("verify: OK\n");
		return 0;
	}

	log_start_blk = xr.firstXtnt.bsXA[0].vdBlk;
	log_npgs      = xr.firstXtnt.bsXA[xr.firstXtnt.xCnt - 1U].bfPage;

	if (log_npgs == 0) {
		printf("[OK]  verify: log is empty, nothing to check\n");
		printf("verify: OK\n");
		return 0;
	}

	errors = 0;

	for (pgno = 0; pgno < log_npgs; pgno++) {
		uint32_t blk = log_start_blk + pgno;
		int      rc;

		if (read_blk(fd, blk, &pg, sizeof(pg)) != 0)
			return -1;

		/* 1. Header validation */
		rc = advfs_log_header_validate(&pg.hdr);
		if (rc != ADVFS_E_OK) {
			printf("[ERR] page %u blk %u: bad header (rc=%d)\n",
			    pgno, blk, rc);
			errors++;
			continue;
		}

		/* 2. Trailer pgType */
		if (pg.trlr.pgType != ADVFS_PGT_FTXLOG) {
			printf("[ERR] page %u blk %u: trailer pgType=%u"
			    " (want %u)\n",
			    pgno, blk, pg.trlr.pgType, ADVFS_PGT_FTXLOG);
			errors++;
		}

		/* 3. Trailer dmnId matches header dmnId */
		if (memcmp(&pg.hdr.dmnId, &pg.trlr.dmnId,
		    sizeof(pg.hdr.dmnId)) != 0) {
			printf("[ERR] page %u blk %u: dmnId mismatch"
			    " hdr vs trlr\n", pgno, blk);
			errors++;
		}

		/*
		 * 4. Torn-write check for CLEAN pages.
		 *
		 * lgr_make_pg_safe() stamps thisPageLSN into the first
		 * 4-byte word of each 512-byte block (sectors 1-15).
		 * The lsnOverwriteVal[] in the trailer holds the original
		 * values so we can detect a partial write.
		 *
		 * We check: the current first-word of sector i equals
		 * thisPageLSN for i in 1..15.  A mismatch means either
		 * the page was not made safe or a torn write occurred.
		 */
		if (pg.hdr.pgSafe == ADVFS_LOG_CLEAN) {
			const uint8_t *raw = (const uint8_t *)(const void *)&pg;
			uint32_t       sect;
			uint32_t       want_lsn = pg.hdr.thisPageLSN.num;

			for (sect = 1; sect < ADVFS_PGSZ_IN_BLKS; sect++) {
				uint32_t off = sect * 512U;
				uint32_t word;

				memcpy(&word, raw + off, sizeof(word));
				if (word != want_lsn) {
					printf("[ERR] page %u blk %u:"
					    " torn-write sector %u:"
					    " first_word=0x%08X want=0x%08X\n",
					    pgno, blk, sect, word, want_lsn);
					errors++;
				}
			}
		}
	}

	if (errors == 0) {
		printf("[OK]  all %u log pages verified\n", log_npgs);
		printf("verify: OK\n");
	} else {
		printf("[ERR] %u error(s) found in %u log pages\n",
		    errors, log_npgs);
		printf("verify: FAIL\n");
	}
	return (errors == 0) ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int
main(int argc, char *argv[])
{
	const char *imgpath;
	const char *cmd;
	int         fd;
	int         rc;

	if (argc != 3) {
		fprintf(stderr,
		    "usage: advfs-replay <image> <scan|dump|verify>\n");
		return 2;
	}
	imgpath = argv[1];
	cmd     = argv[2];

	fd = open(imgpath, O_RDONLY);
	if (fd < 0) {
		perror(imgpath);
		return 1;
	}

	if (strcmp(cmd, "scan") == 0)
		rc = cmd_scan(fd);
	else if (strcmp(cmd, "dump") == 0)
		rc = cmd_dump(fd);
	else if (strcmp(cmd, "verify") == 0)
		rc = cmd_verify(fd);
	else {
		fprintf(stderr,
		    "replay: unknown command '%s'"
		    " (scan|dump|verify)\n", cmd);
		rc = 2;
	}

	close(fd);
	return (rc != 0) ? 1 : 0;
}
