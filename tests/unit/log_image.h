/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * log_image.h -- put a journal into an image, for the tests.
 */

#ifndef _LOG_IMAGE_H_
#define _LOG_IMAGE_H_

#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_log.h"
#include "advfs_dom.h"
#include "advfs_jrnl.h"

/* A page of the journal with one record: words[] is the payload */
static int
log_page(advfs_dom_t *dom, uint32_t page, uint32_t lsn, const void *words,
    uint32_t n)
{
	uint8_t buf[ADVFS_PGSZ];
	advfs_log_pg_t *pg = (void *)buf;
	advfs_log_rec_hdr_t rh;
	uint32_t i, v32;

	memset(buf, 0, sizeof(buf));
	pg->hdr.thisPageLSN.num = ADVFS_W32(lsn);
	pg->hdr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	pg->hdr.pgSafe = ADVFS_W16(ADVFS_LOG_CLEAN);
	pg->trlr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	memset(&rh, 0, sizeof(rh));
	rh.wordCnt = ADVFS_W32(ADVFS_LOG_REC_HDR_WORDS + n);
	rh.clientWordCnt = ADVFS_W32(n);
	memcpy(buf + sizeof(pg->hdr), &rh, sizeof(rh));
	memcpy(buf + sizeof(pg->hdr) + sizeof(rh), words, n * 4U);
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++) {
		memcpy(&v32, buf + i * ADVFS_BS_BLKSIZE, 4);
		pg->trlr.lsnOverwriteVal[i - 1U].num = v32;
	}
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++) {
		v32 = ADVFS_W32(lsn);
		memcpy(buf + i * ADVFS_BS_BLKSIZE, &v32, 4);
	}
	return advfs_rsv_write(dom, 1, ADVFS_RSV_LOG, page, buf);
}

/* A new volume gets its journal with the first mount */
static inline int
make_log(advfs_dom_t *dom, uint32_t blk, uint32_t n)
{
	advfs_bmt_page_t pg;
	advfs_extent_rec_t *xr;
	int rc;

	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_RBMT, 0, &pg);
	xr = advfs_rec_find(&pg.bsMCA[ADVFS_RSV_LOG], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	if (rc != ADVFS_E_OK || xr == NULL)
		return ADVFS_E_CORRUPT;
	xr->firstXtnt.xCnt = ADVFS_W16(2);
	xr->firstXtnt.bsXA[0].bfPage = 0;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(blk);
	xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(n);
	xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	rc = advfs_rsv_write(dom, 1, ADVFS_RSV_RBMT, 0, &pg);
	rc |= advfs_sbm_modify(dom, 1, blk, n, true);
	advfs_dom_load(dom);
	return rc;
}

#endif /* _LOG_IMAGE_H_ */
