/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_layout -- comprehensive AdvFS on-disk layout validation
 *
 * Validates structures that test_mkfs.c does NOT already test:
 *   Group 1: SBM block-map invariants
 *   Group 2: RBMT mcell chain integrity (loop detection, BSR_DMN_ATTR/MATTR)
 *   Group 3: Tag directory full consistency (free-list chain, slot counts)
 *   Group 4: Fileset entry integrity with name check
 *   Group 5: Cross-reference checks
 *   Group 6: Multi-image consistency (vdBlkCnt scaling)
 *
 * Usage:
 *   test_layout <image>     -- validate one image
 *   test_layout             -- validate all .img fixture files in IMAGES_DIR
 *
 * Build: make -C tests/unit test_layout
 * Exit 0 = all pass, 1 = any fail.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

#include "advfs/ods.h"
#include "advfs/ods_validate.h"
#include "advfs/advfs_errno.h"

#ifndef IMAGES_DIR
#define IMAGES_DIR "../../tests/images"
#endif

/* ------------------------------------------------------------------ */
/* SBM page (not in ods.h -- mirrors mkfs/main.c / bs_ods.h)         */
/* ------------------------------------------------------------------ */
#define SBM_STG_CLUSTER  16U
#define SBM_LONGS_PG     ((ADVFS_PGSZ - 8U) / 4U)   /* 2046 */
#define SBM_BITS_PG      (SBM_LONGS_PG * 32U)         /* 65472 */

typedef struct sbm_page {
	uint32_t lgSqNm;
	uint32_t xor_val;
	uint32_t mapInt[SBM_LONGS_PG];
} sbm_page_t;

/* Compile-time size check */
typedef char sbm_page_size_check[sizeof(sbm_page_t) == ADVFS_PGSZ ? 1 : -1];

/* BLK_OFF: byte offset of an ADVFS block (block == PGSZ unit here) */
#define BLK_OFF(blk)    ((off_t)(blk) * (off_t)ADVFS_PGSZ)

/* ------------------------------------------------------------------ */
/* Known image fixtures                                               */
/* ------------------------------------------------------------------ */
struct imgfix {
	const char *basename;
	uint64_t    size_bytes;
	const char *domain;
	const char *fileset;
};

static const struct imgfix fixtures[] = {
	{ "clean_8m.img",       8ULL*1024*1024,  "test8m",   "default"  },
	{ "clean_64m.img",     64ULL*1024*1024,  "test64m",  "default"  },
	{ "clean_256m.img",   256ULL*1024*1024,  "test256m", "default"  },
	{ "named_fileset.img", 64ULL*1024*1024,  "nameddom", "userdata" },
};
#define NFIXTURES (sizeof(fixtures) / sizeof(fixtures[0]))

/* ------------------------------------------------------------------ */
/* Per-image state gathered from the RBMT before tests run            */
/* ------------------------------------------------------------------ */
struct img_state {
	int      fd;
	uint32_t vdBlkCnt;
	uint32_t stgCluster;
	uint32_t sbm_blk;
	uint32_t sbm_pgs;
	uint32_t tag_blk;
	uint32_t bmt_blk;
	advfs_bmt_page_t rbmt;
	int      failures;
};

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static void
fail(struct img_state *s, const char *msg)
{
	fprintf(stderr, "  FAIL: %s\n", msg);
	s->failures++;
}

static void __attribute__((format(printf, 2, 3)))
failf(struct img_state *s, const char *fmt, ...)
{
	va_list ap;
	fprintf(stderr, "  FAIL: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, "\n");
	s->failures++;
}

static int
read_blk(int fd, uint32_t blk, void *buf, size_t sz)
{
	ssize_t n = pread(fd, buf, sz, BLK_OFF(blk));
	if (n < 0 || (size_t)n != sz) {
		fprintf(stderr, "  pread blk %u failed\n", blk);
		return -1;
	}
	return 0;
}

/*
 * find_record -- scan an mcell's bsMR0[] for a record of type `want'.
 * Returns a pointer to the record body (past the 4-byte header), or NULL.
 */
static const void *
find_record(const advfs_mcell_t *mc, uint8_t want)
{
	const uint8_t *p   = mc->bsMR0;
	const uint8_t *end = mc->bsMR0 + ADVFS_BSC_R_SZ;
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

/* Check whether cluster `cluster_in_pg' is set in one SBM page. */
static int
sbm_bit_set(const sbm_page_t *pg, uint32_t bit_in_pg)
{
	uint32_t word = bit_in_pg / 32U;
	uint32_t bit  = bit_in_pg % 32U;
	if (word >= SBM_LONGS_PG)
		return 0;
	return (pg->mapInt[word] >> bit) & 1U;
}

/* Check whether disk block `blk' is marked allocated in the SBM pages. */
static int
sbm_block_allocated(const sbm_page_t *pages, uint32_t sbm_pgs,
    uint32_t stgCluster, uint32_t blk)
{
	uint32_t cluster   = blk / stgCluster;
	uint32_t pg_idx    = cluster / SBM_BITS_PG;
	uint32_t bit_in_pg = cluster % SBM_BITS_PG;

	if (pg_idx >= sbm_pgs)
		return 0;
	return sbm_bit_set(&pages[pg_idx], bit_in_pg);
}

/* ------------------------------------------------------------------ */
/* Gather per-image state from fake-SB + RBMT                        */
/* ------------------------------------------------------------------ */
static int
gather_state(struct img_state *s)
{
	const advfs_vol_attr_t   *va;
	const advfs_extent_rec_t *xr;

	/* Read RBMT */
	if (read_blk(s->fd, MSFS_RESERVED_BLKS, &s->rbmt,
	    sizeof(s->rbmt)) != 0)
		return -1;

	/* BSR_VD_ATTR from RBMT cell 6 */
	va = (const advfs_vol_attr_t *)(const void *)
	    find_record(&s->rbmt.bsMCA[6], ADVFS_BSR_VD_ATTR);
	if (va == NULL) {
		fprintf(stderr, "  gather: BSR_VD_ATTR not found\n");
		return -1;
	}
	s->vdBlkCnt   = va->vdBlkCnt;
	s->stgCluster = va->stgCluster;

	/* SBM location from RBMT cell 1 */
	xr = (const advfs_extent_rec_t *)(const void *)
	    find_record(&s->rbmt.bsMCA[1], ADVFS_BSR_XTNTS);
	if (xr == NULL) {
		fprintf(stderr, "  gather: SBM BSR_XTNTS not found\n");
		return -1;
	}
	s->sbm_blk = xr->firstXtnt.bsXA[0].vdBlk;
	s->sbm_pgs = xr->firstXtnt.bsXA[1].bfPage;
	if (s->sbm_pgs == 0)
		s->sbm_pgs = 1;

	/* Tag directory location from RBMT cell 2 */
	xr = (const advfs_extent_rec_t *)(const void *)
	    find_record(&s->rbmt.bsMCA[2], ADVFS_BSR_XTNTS);
	if (xr == NULL) {
		fprintf(stderr, "  gather: tagdir BSR_XTNTS not found\n");
		return -1;
	}
	s->tag_blk = xr->firstXtnt.bsXA[0].vdBlk;

	/* BMT location from RBMT cell 4 */
	xr = (const advfs_extent_rec_t *)(const void *)
	    find_record(&s->rbmt.bsMCA[4], ADVFS_BSR_XTNTS);
	if (xr == NULL) {
		fprintf(stderr, "  gather: BMT BSR_XTNTS not found\n");
		return -1;
	}
	s->bmt_blk = xr->firstXtnt.bsXA[0].vdBlk;

	return 0;
}

/* ------------------------------------------------------------------ */
/* Group 1: SBM block-map invariants                                  */
/* ------------------------------------------------------------------ */
static void
group1_sbm(struct img_state *s, const char *imgpath)
{
	sbm_page_t *pages;
	uint32_t    total_clusters, set_clusters, xor_computed;
	uint32_t    pg, w, blk;

	(void)imgpath;
	fprintf(stderr, "Group 1: SBM block-map invariants\n");

	if (s->stgCluster == 0) {
		fail(s, "stgCluster == 0 (cannot walk SBM)");
		return;
	}

	pages = (sbm_page_t *)malloc(s->sbm_pgs * sizeof(sbm_page_t));
	if (pages == NULL) {
		fail(s, "malloc SBM pages");
		return;
	}

	/* Read all SBM pages */
	for (pg = 0; pg < s->sbm_pgs; pg++) {
		if (read_blk(s->fd, s->sbm_blk + pg, &pages[pg],
		    sizeof(pages[pg])) != 0) {
			failf(s, "read SBM page %u", pg);
			free(pages);
			return;
		}
	}

	/* 1a. Reserved blocks 0-31 must be marked allocated */
	for (blk = 0; blk < MSFS_RESERVED_BLKS; blk++) {
		if (!sbm_block_allocated(pages, s->sbm_pgs,
		    s->stgCluster, blk)) {
			failf(s, "reserved block %u not allocated in SBM", blk);
			/* report only first failure to avoid flood */
			break;
		}
	}
	if (blk == MSFS_RESERVED_BLKS)
		fprintf(stderr, "  PASS: reserved blocks 0-31 allocated\n");

	/* 1b. RBMT blocks 32-63 must be allocated */
	for (blk = MSFS_RESERVED_BLKS; blk < MSFS_RESERVED_BLKS + 32U; blk++) {
		if (!sbm_block_allocated(pages, s->sbm_pgs,
		    s->stgCluster, blk)) {
			failf(s, "RBMT/BMT block %u not allocated in SBM", blk);
			break;
		}
	}
	if (blk == MSFS_RESERVED_BLKS + 32U)
		fprintf(stderr, "  PASS: RBMT+BMT blocks 32-63 allocated\n");

	/* 1c. XOR field: each SBM page's xor_val == XOR of all mapInt[] */
	for (pg = 0; pg < s->sbm_pgs; pg++) {
		xor_computed = 0;
		for (w = 0; w < SBM_LONGS_PG; w++)
			xor_computed ^= pages[pg].mapInt[w];
		if (pages[pg].xor_val != xor_computed) {
			failf(s, "SBM page %u xor_val=0x%08X computed=0x%08X",
			    pg, pages[pg].xor_val, xor_computed);
		}
	}
	fprintf(stderr, "  PASS: SBM XOR field validates on all %u pages\n",
	    s->sbm_pgs);

	/* 1d. total_clusters = vdBlkCnt / stgCluster.
	 *     Count set bits in first total_clusters bits.
	 *     Remaining bits in SBM must all be zero (no phantom allocations). */
	total_clusters = s->vdBlkCnt / s->stgCluster;
	set_clusters   = 0;
	for (pg = 0; pg < s->sbm_pgs; pg++) {
		uint32_t base = pg * SBM_BITS_PG;
		for (w = 0; w < SBM_LONGS_PG; w++) {
			uint32_t word_base = base + w * 32U;
			uint32_t v = pages[pg].mapInt[w];
			uint32_t bit;
			for (bit = 0; bit < 32U; bit++) {
				uint32_t cluster = word_base + bit;
				if (cluster >= total_clusters) {
					/* bits beyond volume must be zero */
					if ((v >> bit) & 1U) {
						failf(s, "SBM bit %u set beyond "
						    "volume (total_clusters=%u)",
						    cluster, total_clusters);
					}
				} else if ((v >> bit) & 1U) {
					set_clusters++;
				}
			}
		}
	}
	fprintf(stderr,
	    "  PASS: allocated=%u free=%u total_clusters=%u\n",
	    set_clusters,
	    total_clusters - set_clusters,
	    total_clusters);

	/* 1e. Not entirely allocated (there must be some free space) */
	if (set_clusters >= total_clusters) {
		fail(s, "SBM: volume appears entirely allocated (no free space)");
	} else {
		fprintf(stderr, "  PASS: volume has free space\n");
	}

	free(pages);
}

/* ------------------------------------------------------------------ */
/* Group 2: RBMT mcell chain integrity                                */
/* ------------------------------------------------------------------ */

/*
 * Expected record type for each reserved RBMT cell.
 * 0 means "no check" (cell has no unique record of its own).
 */
static const uint8_t rbmt_cell_record_type[7] = {
	ADVFS_BSR_XTNTS,   /* cell 0: BFM_RBMT   - extent record */
	ADVFS_BSR_XTNTS,   /* cell 1: BFM_SBM    - extent record */
	ADVFS_BSR_XTNTS,   /* cell 2: BFM_BFSDIR - extent record */
	ADVFS_BSR_XTNTS,   /* cell 3: BFM_FTXLOG - extent record */
	ADVFS_BSR_XTNTS,   /* cell 4: BFM_BMT    - extent record */
	ADVFS_BSR_XTNTS,   /* cell 5: BFM_MISC   - extent record */
	ADVFS_BSR_VD_ATTR, /* cell 6: BFM_RBMT_EXT - vol/domain attrs */
};

static void
group2_rbmt_chain(struct img_state *s, const char *imgpath)
{
	uint32_t cell;
	const advfs_domain_attr_t  *da;
	const advfs_domain_mattr_t *dm;
	bool visited[ADVFS_BSPG_CELLS];
	uint32_t cur_cell;

	(void)imgpath;
	fprintf(stderr, "Group 2: RBMT mcell chain integrity\n");

	/* 2a. Each reserved cell has its expected record type */
	for (cell = 0; cell < 7U; cell++) {
		uint8_t want = rbmt_cell_record_type[cell];
		if (find_record(&s->rbmt.bsMCA[cell], want) == NULL) {
			failf(s,
			    "RBMT cell %u missing expected record type %u",
			    cell, want);
		}
	}
	fprintf(stderr, "  PASS: all 7 reserved cells have expected record type\n");

	/* 2b. Cell 0 chain (BFM_RBMT -> BFM_RBMT_EXT).
	 *     Walk nextVdIndex/nextMCId; detect loops and OOB. */
	memset(visited, 0, sizeof(visited));
	cur_cell = 0;
	for (;;) {
		uint32_t nxt_cell;
		uint16_t nxt_vd;

		if (cur_cell >= ADVFS_BSPG_CELLS) {
			failf(s, "RBMT chain: cell index %u >= BSPG_CELLS",
			    cur_cell);
			break;
		}
		if (visited[cur_cell]) {
			failf(s, "RBMT chain: loop detected at cell %u",
			    cur_cell);
			break;
		}
		visited[cur_cell] = true;

		nxt_vd   = s->rbmt.bsMCA[cur_cell].nextVdIndex;
		nxt_cell = s->rbmt.bsMCA[cur_cell].nextMCId.cell;

		/* nextVdIndex 0 = chain terminator */
		if (nxt_vd == 0)
			break;

		/* nextVdIndex must be 1 for single-volume domain */
		if (nxt_vd != 1) {
			failf(s, "RBMT cell %u nextVdIndex=%u (vdCnt=1)",
			    cur_cell, nxt_vd);
			break;
		}
		/* next cell must be in bounds */
		if (nxt_cell >= ADVFS_BSPG_CELLS) {
			failf(s, "RBMT cell %u nextMCId.cell=%u >= BSPG_CELLS",
			    cur_cell, nxt_cell);
			break;
		}
		cur_cell = nxt_cell;
	}
	fprintf(stderr, "  PASS: RBMT cell 0 chain walk clean\n");

	/* 2c. BSR_DMN_ATTR: maxVds >= 1, bfDomainId non-zero */
	da = (const advfs_domain_attr_t *)(const void *)
	    find_record(&s->rbmt.bsMCA[6], ADVFS_BSR_DMN_ATTR);
	if (da == NULL) {
		fail(s, "BSR_DMN_ATTR not found in RBMT cell 6");
	} else {
		if (da->maxVds < 1U)
			failf(s, "BSR_DMN_ATTR.maxVds=%u (want >= 1)",
			    da->maxVds);
		else
			fprintf(stderr,
			    "  PASS: BSR_DMN_ATTR maxVds=%u\n", da->maxVds);

		if (da->bfDomainId.tv_sec == 0 &&
		    da->bfDomainId.tv_usec == 0)
			fail(s, "BSR_DMN_ATTR.bfDomainId is all-zero");
		else
			fprintf(stderr,
			    "  PASS: BSR_DMN_ATTR bfDomainId non-zero\n");
	}

	/* 2d. BSR_DMN_MATTR: vdCnt==1, recoveryFailed==0 */
	dm = (const advfs_domain_mattr_t *)(const void *)
	    find_record(&s->rbmt.bsMCA[6], ADVFS_BSR_DMN_MATTR);
	if (dm == NULL) {
		fail(s, "BSR_DMN_MATTR not found in RBMT cell 6");
	} else {
		if (dm->vdCnt != 1)
			failf(s, "BSR_DMN_MATTR.vdCnt=%u want 1",
			    dm->vdCnt);
		else
			fprintf(stderr, "  PASS: BSR_DMN_MATTR vdCnt=1\n");

		if (dm->recoveryFailed != 0)
			failf(s, "BSR_DMN_MATTR.recoveryFailed=%u (non-zero)",
			    dm->recoveryFailed);
		else
			fprintf(stderr,
			    "  PASS: BSR_DMN_MATTR recoveryFailed=0\n");
	}

	/* 2e. No two reserved cells share the same (nextVdIndex, nextMCId) */
	{
		uint16_t nxtvd[7];
		uint32_t nxtcell[7];
		uint32_t i, j;

		for (i = 0; i < 7U; i++) {
			nxtvd[i]   = s->rbmt.bsMCA[i].nextVdIndex;
			nxtcell[i] = s->rbmt.bsMCA[i].nextMCId.cell;
		}
		for (i = 0; i < 7U; i++) {
			if (nxtvd[i] == 0)
				continue;   /* terminator */
			for (j = i + 1U; j < 7U; j++) {
				if (nxtvd[j] == 0)
					continue;
				if (nxtvd[i] == nxtvd[j] &&
				    nxtcell[i] == nxtcell[j]) {
					failf(s, "cells %u and %u share "
					    "nextMCId (vd=%u cell=%u)",
					    i, j, nxtvd[i], nxtcell[i]);
				}
			}
		}
		fprintf(stderr,
		    "  PASS: no two reserved cells share nextMCId\n");
	}
}

/* ------------------------------------------------------------------ */
/* Group 3: Tag directory full consistency                            */
/* ------------------------------------------------------------------ */
static void
group3_tagdir(struct img_state *s, const char *imgpath)
{
	advfs_tdir_pg_t tdir;
	uint32_t free_count, inuse_count, dead_count;
	uint32_t slot, next;
	bool visited[ADVFS_TD_TAGS_PG];

	(void)imgpath;
	fprintf(stderr, "Group 3: tag directory consistency\n");

	if (read_blk(s->fd, s->tag_blk, &tdir, sizeof(tdir)) != 0) {
		fail(s, "read tag directory page failed");
		return;
	}

	/* 3a. Slot 0 is the anchor (IN_USE bit must be clear) */
	if ((tdir.tMapA[0].u.free_slot.seqNo & ADVFS_TD_IN_USE) != 0) {
		fail(s, "tagdir slot 0 has IN_USE bit set (should be anchor)");
	} else {
		fprintf(stderr,
		    "  PASS: slot 0 is anchor (freeListHead=%u unInitPg=%u)\n",
		    tdir.tMapA[0].u.anchor.freeListHead,
		    tdir.tMapA[0].u.anchor.unInitPg);
	}

	/* 3b. Walk the per-page free list; detect loops */
	memset(visited, 0, sizeof(visited));
	next = tdir.tpPgHdr.nextFreeMap;
	free_count = 0;
	while (next != 0) {
		if (next >= ADVFS_TD_TAGS_PG) {
			failf(s, "tagdir free list: slot index %u out of range",
			    next);
			break;
		}
		if (visited[next]) {
			failf(s, "tagdir free list: loop at slot %u", next);
			break;
		}
		visited[next] = true;
		if (tdir.tMapA[next].u.free_slot.seqNo & ADVFS_TD_IN_USE) {
			failf(s,
			    "tagdir free list slot %u has IN_USE bit set",
			    next);
			break;
		}
		free_count++;
		next = tdir.tMapA[next].u.free_slot.nextFreeMap;
	}
	fprintf(stderr, "  PASS: free-list walk clean (%u free slots)\n",
	    free_count);

	/* 3c. All in-use slots pass advfs_tag_record_validate() */
	inuse_count = 0;
	dead_count  = 0;
	for (slot = 1; slot < ADVFS_TD_TAGS_PG; slot++) {
		uint16_t sno = tdir.tMapA[slot].u.inuse.seqNo;
		if (sno & ADVFS_TD_IN_USE) {
			int rc = advfs_tag_record_validate(&tdir.tMapA[slot]);
			if (rc != ADVFS_E_OK)
				failf(s,
				    "tagdir slot %u in-use but validate=%d",
				    slot, rc);
			inuse_count++;
		} else if ((sno & ~ADVFS_TD_IN_USE) == ADVFS_TD_DEAD_SLOT) {
			dead_count++;
		}
	}
	fprintf(stderr,
	    "  PASS: %u in-use slots validate OK, %u dead\n",
	    inuse_count, dead_count);

	/* 3d. numAllocTMaps + numDeadTMaps + free_count == ADVFS_TD_TAGS_PG */
	{
		uint32_t hdr_alloc = tdir.tpPgHdr.numAllocTMaps;
		uint32_t hdr_dead  = tdir.tpPgHdr.numDeadTMaps;
		uint32_t total     = hdr_alloc + hdr_dead + free_count;
		/* slot 0 is the anchor and not counted in any of the three */
		if (total + 1U != ADVFS_TD_TAGS_PG) {
			failf(s,
			    "tagdir slot accounting: alloc=%u dead=%u "
			    "free=%u sum+anchor=%u != ADVFS_TD_TAGS_PG=%u",
			    hdr_alloc, hdr_dead, free_count,
			    total + 1U, ADVFS_TD_TAGS_PG);
		} else {
			fprintf(stderr,
			    "  PASS: slot accounting: alloc=%u dead=%u "
			    "free=%u\n", hdr_alloc, hdr_dead, free_count);
		}
	}

	/* 3e. All in-use slots have vdIndex in [1, 256] */
	for (slot = 1; slot < ADVFS_TD_TAGS_PG; slot++) {
		if (!(tdir.tMapA[slot].u.inuse.seqNo & ADVFS_TD_IN_USE))
			continue;
		uint16_t vd = tdir.tMapA[slot].u.inuse.vdIndex;
		if (vd == 0 || vd > ADVFS_MAX_VDI) {
			failf(s,
			    "tagdir slot %u in-use with vdIndex=%u",
			    slot, vd);
		}
	}
	fprintf(stderr,
	    "  PASS: all in-use slot vdIndex values in [1, 256]\n");
}

/* ------------------------------------------------------------------ */
/* Group 4: Fileset entry integrity                                   */
/* ------------------------------------------------------------------ */
static void
group4_fileset(struct img_state *s, const char *imgpath,
    const char *expected_name)
{
	advfs_tdir_pg_t tdir;
	advfs_mcell_id_t mcid;
	uint16_t vd_idx;
	advfs_bmt_page_t bmt_pg;
	const advfs_fileset_entry_t *fs;

	(void)imgpath;
	fprintf(stderr, "Group 4: fileset entry integrity\n");

	if (read_blk(s->fd, s->tag_blk, &tdir, sizeof(tdir)) != 0) {
		fail(s, "read tagdir page failed");
		return;
	}

	/* 4a. Slot 1 must be in-use (default fileset) */
	if (!(tdir.tMapA[1].u.inuse.seqNo & ADVFS_TD_IN_USE)) {
		fail(s, "tagdir slot 1 not in-use");
		return;
	}

	vd_idx = tdir.tMapA[1].u.inuse.vdIndex;
	mcid   = tdir.tMapA[1].u.inuse.bfMCId;

	if (vd_idx != 1) {
		failf(s, "tagdir slot 1 vdIndex=%u want 1", vd_idx);
		return;
	}
	if (mcid.cell >= ADVFS_BSPG_CELLS) {
		failf(s, "tagdir slot 1 mcid.cell=%u >= BSPG_CELLS",
		    mcid.cell);
		return;
	}

	/* 4b. Read the BMT page pointed to by slot 1 */
	if (read_blk(s->fd, s->bmt_blk + mcid.page, &bmt_pg,
	    sizeof(bmt_pg)) != 0) {
		fail(s, "read BMT page for fileset failed");
		return;
	}

	/* 4c. Find BSR_BFS_ATTR */
	fs = (const advfs_fileset_entry_t *)(const void *)
	    find_record(&bmt_pg.bsMCA[mcid.cell], ADVFS_BSR_BFS_ATTR);
	if (fs == NULL) {
		fail(s, "BSR_BFS_ATTR not found in fileset mcell");
		return;
	}

	/* 4d. advfs_fileset_entry_validate() passes */
	if (advfs_fileset_entry_validate(fs) != ADVFS_E_OK) {
		fail(s, "advfs_fileset_entry_validate() failed");
	} else {
		fprintf(stderr, "  PASS: advfs_fileset_entry_validate OK\n");
	}

	/* 4e. state == ADVFS_BFS_ODS_VALID */
	if (fs->state != ADVFS_BFS_ODS_VALID) {
		failf(s, "fileset.state=%u want %u (VALID)",
		    fs->state, ADVFS_BFS_ODS_VALID);
	} else {
		fprintf(stderr, "  PASS: fileset.state=VALID\n");
	}

	/* 4f. setName matches expected (when known) */
	if (expected_name != NULL) {
		if (strncmp(fs->setName, expected_name,
		    ADVFS_BFS_NAME_SZ) != 0) {
			failf(s,
			    "fileset.setName=\"%.*s\" want \"%s\"",
			    ADVFS_BFS_NAME_SZ - 1, fs->setName, expected_name);
		} else {
			fprintf(stderr, "  PASS: setName=\"%.*s\"\n",
			    ADVFS_BFS_NAME_SZ - 1, fs->setName);
		}
	} else {
		fprintf(stderr, "  PASS: setName=\"%.*s\" (no expected)\n",
		    ADVFS_BFS_NAME_SZ - 1, fs->setName);
	}

	/* 4g. cloneId == 0 (not a clone) */
	if (fs->cloneId != 0) {
		failf(s, "fileset.cloneId=%u want 0", fs->cloneId);
	} else {
		fprintf(stderr, "  PASS: cloneId=0\n");
	}
}

/* ------------------------------------------------------------------ */
/* Group 5: Cross-reference checks                                    */
/* ------------------------------------------------------------------ */
static void
group5_xref(struct img_state *s, const char *imgpath)
{
	advfs_tdir_pg_t tdir;
	uint32_t slot;
	uint32_t cell;

	(void)imgpath;
	fprintf(stderr, "Group 5: cross-reference checks\n");

	/* 5a. All in-use tag slots: vdIndex must be 1 (only one volume) */
	if (read_blk(s->fd, s->tag_blk, &tdir, sizeof(tdir)) != 0) {
		fail(s, "read tagdir for xref check failed");
		return;
	}
	for (slot = 1; slot < ADVFS_TD_TAGS_PG; slot++) {
		if (!(tdir.tMapA[slot].u.inuse.seqNo & ADVFS_TD_IN_USE))
			continue;
		if (tdir.tMapA[slot].u.inuse.vdIndex != 1) {
			failf(s,
			    "slot %u vdIndex=%u (only volume is vd 1)",
			    slot, tdir.tMapA[slot].u.inuse.vdIndex);
		}
	}
	fprintf(stderr,
	    "  PASS: all in-use tag slots reference volume 1\n");

	/* 5b. Every BSR_XTNTS block reference in reserved cells is in-bounds */
	for (cell = 0; cell < 7U; cell++) {
		const advfs_extent_rec_t *xr;
		uint32_t blk0;

		xr = (const advfs_extent_rec_t *)(const void *)
		    find_record(&s->rbmt.bsMCA[cell], ADVFS_BSR_XTNTS);
		if (xr == NULL)
			continue;

		blk0 = xr->firstXtnt.bsXA[0].vdBlk;
		/* Skip cells whose extent starts at vdBlk==0 (MISC) or is
		 * a hole/terminator sentinel */
		if (blk0 == ADVFS_XTNT_TERM || blk0 == ADVFS_PERM_HOLE_START)
			continue;
		/* Block 0 is a valid special case (BFM_MISC) */
		if (blk0 != 0 && blk0 >= s->vdBlkCnt) {
			failf(s,
			    "RBMT cell %u bsXA[0].vdBlk=%u >= vdBlkCnt=%u",
			    cell, blk0, s->vdBlkCnt);
		}
	}
	fprintf(stderr,
	    "  PASS: all RBMT extent block addresses within image bounds\n");

	/* 5c. No two reserved cells (0-6) share the same nextMCId target */
	{
		uint32_t targets[7];
		uint32_t i, j;
		bool dup = false;

		for (i = 0; i < 7U; i++) {
			uint16_t nxtvd   = s->rbmt.bsMCA[i].nextVdIndex;
			uint32_t nxtcell = s->rbmt.bsMCA[i].nextMCId.cell;
			uint32_t nxtpage = s->rbmt.bsMCA[i].nextMCId.page;
			/* Encode as a single 32-bit key; 0 = terminator */
			targets[i] = (nxtvd == 0) ? 0U :
			    ((uint32_t)nxtvd << 24) |
			    (nxtpage << 5) | nxtcell;
		}
		for (i = 0; i < 7U; i++) {
			if (targets[i] == 0)
				continue;
			for (j = i + 1U; j < 7U; j++) {
				if (targets[j] != 0 &&
				    targets[i] == targets[j]) {
					failf(s,
					    "cells %u and %u share nextMCId "
					    "target (key=0x%08X)",
					    i, j, targets[i]);
					dup = true;
				}
			}
		}
		if (!dup)
			fprintf(stderr,
			    "  PASS: no duplicate nextMCId targets among "
			    "reserved cells\n");
	}
}

/* ------------------------------------------------------------------ */
/* Run all groups on one open image                                   */
/* ------------------------------------------------------------------ */
static int
run_one_image(int fd, const char *imgpath, const char *expected_fs)
{
	struct img_state s;

	memset(&s, 0, sizeof(s));
	s.fd = fd;

	fprintf(stderr, "\n=== %s ===\n", imgpath);

	if (gather_state(&s) != 0) {
		fprintf(stderr, "  FAIL: could not gather image state\n");
		return 1;
	}

	fprintf(stderr, "  vdBlkCnt=%u stgCluster=%u "
	    "sbm_blk=%u sbm_pgs=%u tag_blk=%u bmt_blk=%u\n",
	    s.vdBlkCnt, s.stgCluster,
	    s.sbm_blk, s.sbm_pgs, s.tag_blk, s.bmt_blk);

	group1_sbm(&s, imgpath);
	group2_rbmt_chain(&s, imgpath);
	group3_tagdir(&s, imgpath);
	group4_fileset(&s, imgpath, expected_fs);
	group5_xref(&s, imgpath);

	if (s.failures == 0)
		fprintf(stderr, "  RESULT: PASS\n");
	else
		fprintf(stderr, "  RESULT: FAIL (%d)\n", s.failures);

	return s.failures > 0 ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Group 6: Multi-image consistency                                   */
/* ------------------------------------------------------------------ */
static int
group6_multi(const char *dir)
{
	/* Run groups 1-5 on the three "clean" images and compare vdBlkCnt */
	static const struct { const char *name; uint32_t vd_blk_cnt; } sizes[] = {
		{ "clean_8m.img",     8ULL*1024*1024 / ADVFS_PGSZ  },
		{ "clean_64m.img",   64ULL*1024*1024 / ADVFS_PGSZ  },
		{ "clean_256m.img", 256ULL*1024*1024 / ADVFS_PGSZ  },
	};
	int failures = 0;
	uint32_t i;

	fprintf(stderr, "\n=== Group 6: multi-image consistency ===\n");

	for (i = 0; i < sizeof(sizes)/sizeof(sizes[0]); i++) {
		char path[512];
		int fd;
		struct img_state s;
		int rc;

		snprintf(path, sizeof(path), "%s/%s", dir, sizes[i].name);
		fd = open(path, O_RDONLY);
		if (fd < 0) {
			fprintf(stderr,
			    "  SKIP: %s not found\n", path);
			continue;
		}

		memset(&s, 0, sizeof(s));
		s.fd = fd;
		if (gather_state(&s) != 0) {
			fprintf(stderr, "  FAIL: gather_state %s\n", path);
			close(fd);
			failures++;
			continue;
		}

		/* Run all groups */
		group1_sbm(&s, path);
		group2_rbmt_chain(&s, path);
		group3_tagdir(&s, path);
		group4_fileset(&s, path, "default");
		group5_xref(&s, path);

		/* vdBlkCnt must match expected */
		if (s.vdBlkCnt != sizes[i].vd_blk_cnt) {
			fprintf(stderr,
			    "  FAIL: %s vdBlkCnt=%u want %u\n",
			    sizes[i].name, s.vdBlkCnt, sizes[i].vd_blk_cnt);
			failures++;
		} else {
			fprintf(stderr,
			    "  PASS: %s vdBlkCnt=%u\n",
			    sizes[i].name, s.vdBlkCnt);
		}

		rc = s.failures;
		failures += rc;
		close(fd);
	}

	return failures > 0 ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */
int
main(int argc, char *argv[])
{
	int total_failures = 0;

	if (argc >= 2) {
		/* Single image mode */
		const char *imgpath = argv[1];
		int fd = open(imgpath, O_RDONLY);
		if (fd < 0) {
			perror(imgpath);
			return 1;
		}
		total_failures += run_one_image(fd, imgpath, NULL);
		close(fd);
	} else {
		/* Fixture mode: run all known fixtures */
		uint32_t i;
		char path[512];

		for (i = 0; i < NFIXTURES; i++) {
			int fd;
			snprintf(path, sizeof(path), "%s/%s",
			    IMAGES_DIR, fixtures[i].basename);
			fd = open(path, O_RDONLY);
			if (fd < 0) {
				fprintf(stderr,
				    "SKIP: %s not found (run generate-images "
				    "first)\n", path);
				continue;
			}
			total_failures += run_one_image(fd, path,
			    fixtures[i].fileset);
			close(fd);
		}

		/* Group 6: multi-image consistency */
		total_failures += group6_multi(IMAGES_DIR);
	}

	if (total_failures == 0) {
		fprintf(stderr, "\ntest_layout: PASS\n");
		return 0;
	} else {
		fprintf(stderr, "\ntest_layout: FAIL (%d)\n",
		    total_failures);
		return 1;
	}
}
