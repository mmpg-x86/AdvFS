/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fsck_advfs -- AdvFS filesystem consistency checker
 *
 * Five checks, in order:
 *   1. Fake superblock: MSFS_MAGIC, domain_root CRC, vol_member fields
 *   2. RBMT integrity: page validates, records well-formed, chain acyclic
 *   3. SBM consistency: blocks claimed by RBMT extents are marked allocated
 *   4. Tag directory: page header valid, free list acyclic, in-use slots ok
 *   5. Tags: every in-use tag's primary mcell validates and tag matches
 *
 * Four repair functions (--repair flag required):
 *   R1. Free list rebuild: scan all tagdir slots, relink free chain
 *   R2. SBM rebuild: ensure all provably-allocated blocks have SBM bits set
 *   R3. Orphaned mcells: zero BMT mcells with no valid tagdir entry
 *   R4. Stale IN_USE bits: clear tagdir IN_USE where mcell is zeroed/mismatch
 *
 * Each repair prints "[FIX]" lines, is idempotent (second run is a no-op),
 * and requires the --repair flag.  Read-only by default.
 *
 * Usage:
 *   fsck_advfs <image>
 *   fsck_advfs --repair <image>
 *
 * Exit 0 = CLEAN, exit 1 = errors found, exit 2 = usage/I-O error.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <stdarg.h>
#include <unistd.h>

#include "advfs/ods.h"
#include "advfs/ods_validate.h"
#include "advfs/advfs_errno.h"
#include "advfs/advfs_io.h"
#include "advfs_bmt.h"
#include "advfs_io_posix.h"

/* ------------------------------------------------------------------ */
/* Layout helpers                                                      */
/* ------------------------------------------------------------------ */

/* Block number → byte offset (AdvFS block = ADVFS_PGSZ bytes) */
#define BLK_OFF(blk)	((off_t)(blk) * (off_t)ADVFS_PGSZ)

/*
 * RBMT reserved cell indices (V4 BFM_* from bs_ods.h).
 * Cell 6 and above are regular (non-reserved) mcells.
 */
#define FSCK_BFM_RBMT	0U	/* RBMT self-map */
#define FSCK_BFM_SBM	1U	/* Storage BitMap */
#define FSCK_BFM_BFSDIR	2U	/* BitFile-Set Directory (tag directory) */
#define FSCK_BFM_FTXLOG	3U	/* FTX transaction log */
#define FSCK_BFM_BMT	4U	/* BMT (user-fileset metadata) */
#define FSCK_BFM_MISC	5U	/* MISC (fake-superblock owner) */
#define FSCK_BFM_RSVD	6U	/* count of reserved cells (cells 0-5) */

/*
 * SBM page layout (from bs_ods.h bsStgBmT, not yet extracted to ods.h).
 *   off 0: lgSqNm (uint32_t)   log sequence number
 *   off 4: xor    (uint32_t)   XOR checksum of mapInt
 *   off 8: mapInt[]            bitmap words (LSB = lower-numbered cluster)
 * One SBM page covers SBM_BITS_PG clusters.
 */
#define FSCK_SBM_HDR_WORDS	2U
#define FSCK_SBM_LONGS_PG \
	((ADVFS_PGSZ / sizeof(uint32_t)) - FSCK_SBM_HDR_WORDS)	/* 2046 */
#define FSCK_SBM_BITS_PG	(FSCK_SBM_LONGS_PG * 32U)		/* 65472 */

/* Maximum mcell chain depth before we declare a cycle */
#define FSCK_MAX_CHAIN		64U

/* Maximum tag directory pages we will walk in check_tagdir */
#define FSCK_MAX_TDIR_PAGES	64U

/* Maximum BMT pages we will walk during repair */
#define FSCK_MAX_BMT_PAGES	64U

/* ------------------------------------------------------------------ */
/* Context                                                             */
/* ------------------------------------------------------------------ */

typedef struct fsck_ctx {
	int		fd;
	advfs_io_ops_t	io;
	const char     *imgpath;
	off_t		img_size;	/* total image bytes (0 if unknown) */
	/* lazily-loaded cached pages */
	uint8_t		fakesb[ADVFS_PGSZ];
	advfs_bmt_page_t rbmt;
	bool		fakesb_ok;
	bool		rbmt_ok;
	/* derived from BSR_VD_ATTR, set by check_rbmt */
	uint32_t	stgCluster;	/* 512-byte blocks per SBM bit */
	uint32_t	vdBlkCnt;	/* total 512-byte blocks on volume */
} fsck_ctx_t;

/* ------------------------------------------------------------------ */
/* Error / repair tracking                                             */
/* ------------------------------------------------------------------ */

static int g_errors  = 0;
static int g_repairs = 0;
static int g_repair  = 0;	/* set to 1 by --repair flag */

/* N5: forward declarations with attribute so Clang -Wformat-nonliteral accepts
 * vfprintf(stderr, fmt, ap) inside the definitions below. */
static void fsck_err(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));
static void fsck_ok(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));
static void fsck_fixed(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));

static void
fsck_err(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "[ERR] ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	g_errors++;
}

static void
fsck_ok(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stdout, "[OK]  ");
	vfprintf(stdout, fmt, ap);
	fprintf(stdout, "\n");
	va_end(ap);
}

static void
fsck_fixed(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stdout, "[FIX] ");
	vfprintf(stdout, fmt, ap);
	fprintf(stdout, "\n");
	va_end(ap);
	g_repairs++;
}

/* ------------------------------------------------------------------ */
/* I/O helpers                                                         */
/* ------------------------------------------------------------------ */

static int
read_blk(advfs_io_ops_t *io, uint32_t blk, void *buf, size_t sz)
{
	int rc = io->read(io->ctx, BLK_OFF(blk), buf, sz);
	if (rc != 0)
		return -1;
	return 0;
}

static int
write_blk(int fd, uint32_t blk, const void *buf, size_t sz)
{
	ssize_t n = pwrite(fd, buf, sz, BLK_OFF(blk));
	if (n < 0 || (size_t)n != sz)
		return -1;
	return 0;
}

static int
load_fakesb(fsck_ctx_t *ctx)
{
	if (ctx->fakesb_ok)
		return 0;
	if (read_blk(&ctx->io, MSFS_FAKE_SB_BLK, ctx->fakesb,
	    sizeof(ctx->fakesb)) != 0)
		return -1;
	ctx->fakesb_ok = true;
	return 0;
}

static int
load_rbmt(fsck_ctx_t *ctx)
{
	if (ctx->rbmt_ok)
		return 0;
	if (read_blk(&ctx->io, MSFS_RESERVED_BLKS, &ctx->rbmt,
	    sizeof(ctx->rbmt)) != 0)
		return -1;
	ctx->rbmt_ok = true;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Record scanner (shared with advfsdb pattern)                       */
/* ------------------------------------------------------------------ */

/*
 * mc_rec_body -- scan mcell bsMR0 for the first record of type `want'.
 * Returns pointer to the record body (past the 4-byte header), or NULL.
 */
static const void *
mc_rec_body(const advfs_mcell_t *mc, uint8_t want)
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
/* SBM bit test / set helpers                                         */
/* ------------------------------------------------------------------ */

/*
 * sbm_test_bit -- test whether AdvFS block `blk' is allocated in the SBM.
 * Returns true if the bit is set.
 */
static bool
sbm_test_bit(const uint8_t *sbm_page, uint32_t blk, uint32_t stgCluster)
{
	const uint32_t *mapInt;
	uint32_t        bit_idx, word_idx;

	if (stgCluster == 0)
		return false;

	bit_idx = blk / stgCluster;

	if (bit_idx >= FSCK_SBM_BITS_PG)
		return false;

	word_idx = bit_idx / 32U;

	mapInt = (const uint32_t *)(const void *)(sbm_page +
	    FSCK_SBM_HDR_WORDS * sizeof(uint32_t));

	return (mapInt[word_idx] >> (bit_idx % 32U)) & 1U;
}

/*
 * sbm_set_bit -- set the SBM bit for block `blk' in a writable SBM page.
 */
static void
sbm_set_bit(uint32_t *mapInt, uint32_t blk, uint32_t stgCluster)
{
	uint32_t bit_idx, word_idx;

	if (stgCluster == 0)
		return;
	bit_idx = blk / stgCluster;
	if (bit_idx >= FSCK_SBM_BITS_PG)
		return;
	word_idx = bit_idx / 32U;
	mapInt[word_idx] |= 1U << (bit_idx % 32U);
}

/* ------------------------------------------------------------------ */
/* Check 1 — Fake superblock                                          */
/* ------------------------------------------------------------------ */

static void
check_fakesb(fsck_ctx_t *ctx)
{
	const advfs_domain_root_t *root;
	const advfs_vol_member_t  *member;
	uint32_t                   magic;
	int                        rc;

	if (load_fakesb(ctx) != 0) {
		fsck_err("fake_sb: cannot read block %u (byte offset 0x%llX)",
		    MSFS_FAKE_SB_BLK,
		    (unsigned long long)BLK_OFF(MSFS_FAKE_SB_BLK));
		return;
	}

	/* MSFS_MAGIC at fixed offset within the fake-sb page */
	memcpy(&magic, &ctx->fakesb[MSFS_MAGIC_OFFSET], 4);
	if (magic != MSFS_MAGIC) {
		fsck_err(
		    "fake_sb+%u (byte 0x%llX): MSFS_MAGIC missing:"
		    " got 0x%08X want 0x%08X",
		    MSFS_MAGIC_OFFSET,
		    (unsigned long long)(BLK_OFF(MSFS_FAKE_SB_BLK) +
		    MSFS_MAGIC_OFFSET),
		    magic, MSFS_MAGIC);
	} else {
		fsck_ok("fake_sb: MSFS_MAGIC at byte +%u", MSFS_MAGIC_OFFSET);
	}

	/* domain_root at byte 0 of the fake-sb page */
	root = (const advfs_domain_root_t *)(const void *)
	    &ctx->fakesb[ADVFS_DOMAIN_ROOT_OFF];
	rc = advfs_domain_root_validate(root);
	if (rc == ADVFS_E_OK) {
		fsck_ok("fake_sb: domain_root magic=0x%08X version=%u"
		    " crc32c=ok", root->magic, root->ods_version);
	} else if (rc == ADVFS_E_LEGACY_IMAGE) {
		fsck_ok("fake_sb: legacy image (domain_root zero), using"
		    " BMT discovery");
	} else {
		fsck_err(
		    "fake_sb byte 0x%llX: domain_root invalid (code %d)",
		    (unsigned long long)BLK_OFF(MSFS_FAKE_SB_BLK), rc);
	}

	/* vol_member table starts at ADVFS_VOL_MEMBER_TBL_OFF */
	member = (const advfs_vol_member_t *)(const void *)
	    &ctx->fakesb[ADVFS_VOL_MEMBER_TBL_OFF];
	rc = advfs_vol_member_validate(member, 0);
	if (rc == ADVFS_E_OK) {
		fsck_ok("fake_sb: vol_member[0] vdIndex=%u vdBlkCnt=%u"
		    " stgCluster=%u",
		    member->vdIndex, member->vdBlkCnt, member->stgCluster);
	} else {
		fsck_err(
		    "fake_sb+%u (byte 0x%llX): vol_member[0] invalid"
		    " (code %d)",
		    ADVFS_VOL_MEMBER_TBL_OFF,
		    (unsigned long long)(BLK_OFF(MSFS_FAKE_SB_BLK) +
		    ADVFS_VOL_MEMBER_TBL_OFF),
		    rc);
	}
}

/* ------------------------------------------------------------------ */
/* Check 2 — RBMT integrity                                           */
/* ------------------------------------------------------------------ */

static int
check_mcell_records(const advfs_mcell_t *mc, uint32_t page, uint32_t cell,
    uint32_t rbmt_blk)
{
	const uint8_t    *p   = mc->bsMR0;
	const uint8_t    *end = mc->bsMR0 + ADVFS_BSC_R_SZ;
	advfs_mcell_rec_t hdr;
	int               count = 0;

	while (p + sizeof(hdr) <= end) {
		memcpy(&hdr, p, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL)
			break;
		if (hdr.bCnt < (uint16_t)sizeof(hdr)) {
			fsck_err(
			    "RBMT blk %u cell %u pg %u:"
			    " record at +%zu has bCnt %u < header size",
			    rbmt_blk, cell, page,
			    (size_t)(p - mc->bsMR0), hdr.bCnt);
			return -1;
		}
		if (hdr.type > ADVFS_BSR_MAX) {
			fsck_err(
			    "RBMT blk %u cell %u pg %u:"
			    " unknown record type %u at +%zu",
			    rbmt_blk, cell, page,
			    hdr.type, (size_t)(p - mc->bsMR0));
		}
		count++;
		p += ((size_t)hdr.bCnt + 3U) & ~3U;
	}
	return count;
}

static void
check_rbmt(fsck_ctx_t *ctx)
{
	const advfs_vol_attr_t *va;
	uint32_t                cell, va_cell;
	int                     rc;

	if (load_rbmt(ctx) != 0) {
		fsck_err(
		    "RBMT: cannot read block %u (byte offset 0x%llX)",
		    MSFS_RESERVED_BLKS,
		    (unsigned long long)BLK_OFF(MSFS_RESERVED_BLKS));
		return;
	}

	rc = advfs_bmt_page_validate(&ctx->rbmt);
	if (rc != ADVFS_E_OK) {
		fsck_err(
		    "RBMT block %u (byte 0x%llX): page header invalid"
		    " (code %d)",
		    MSFS_RESERVED_BLKS,
		    (unsigned long long)BLK_OFF(MSFS_RESERVED_BLKS), rc);
	} else {
		fsck_ok("RBMT block %u: megaVersion=%u freeMcellCnt=%u",
		    MSFS_RESERVED_BLKS,
		    ctx->rbmt.megaVersion, ctx->rbmt.freeMcellCnt);
	}

	for (cell = 0; cell <= FSCK_BFM_RSVD; cell++) {
		const advfs_mcell_t *mc = &ctx->rbmt.bsMCA[cell];
		advfs_mcell_rec_t    hdr;
		int                  nrec;

		memcpy(&hdr, mc->bsMR0, sizeof(hdr));
		if (mc->tag.num == 0 && mc->bfSetTag.num == 0 &&
		    hdr.type == ADVFS_BSR_NIL)
			continue;

		if (mc->nextMCId.cell >= ADVFS_BSPG_CELLS &&
		    mc->nextVdIndex != 0) {
			fsck_err(
			    "RBMT blk %u cell %u: nextMCId.cell=%u"
			    " out of range (>=%u)",
			    MSFS_RESERVED_BLKS, cell,
			    mc->nextMCId.cell, ADVFS_BSPG_CELLS);
		}

		nrec = check_mcell_records(mc, 0, cell, MSFS_RESERVED_BLKS);
		if (nrec < 0)
			continue;
		if (nrec == 0 && mc->tag.num != 0) {
			fsck_err(
			    "RBMT blk %u cell %u: tag.num=%u but no records",
			    MSFS_RESERVED_BLKS, cell, mc->tag.num);
		}
	}

	{
		advfs_bmt_page_t  pg;
		uint32_t          cur_page = 0, cur_cell = FSCK_BFM_RSVD;
		uint32_t          depth    = 0;

		while (depth < FSCK_MAX_CHAIN) {
			const advfs_mcell_t *mc;

			if (cur_cell >= ADVFS_BSPG_CELLS) {
				fsck_err(
				    "RBMT: chain at depth %u has bad"
				    " cell index %u",
				    depth, cur_cell);
				break;
			}

			if (read_blk(&ctx->io, MSFS_RESERVED_BLKS + cur_page,
			    &pg, sizeof(pg)) != 0) {
				fsck_err(
				    "RBMT: cannot read extension page %u"
				    " (block %u, byte 0x%llX)",
				    cur_page,
				    MSFS_RESERVED_BLKS + cur_page,
				    (unsigned long long)BLK_OFF(
				    MSFS_RESERVED_BLKS + cur_page));
				break;
			}
			mc = &pg.bsMCA[cur_cell];

			if (mc->nextVdIndex == 0)
				break;

			if (mc->nextMCId.cell >= ADVFS_BSPG_CELLS) {
				fsck_err(
				    "RBMT chain: cell {pg=%u cell=%u} nextMCId"
				    " cell %u out of range",
				    cur_page, cur_cell, mc->nextMCId.cell);
				break;
			}

			cur_page = mc->nextMCId.page;
			cur_cell = mc->nextMCId.cell;
			depth++;
		}

		if (depth >= FSCK_MAX_CHAIN) {
			fsck_err(
			    "RBMT: mcell chain depth >= %u (possible cycle)",
			    FSCK_MAX_CHAIN);
		}
	}

	va_cell = 0;
	va = NULL;
	for (cell = 0; cell <= FSCK_BFM_RSVD; cell++) {
		const void *body = mc_rec_body(&ctx->rbmt.bsMCA[cell],
		    ADVFS_BSR_VD_ATTR);
		if (body != NULL) {
			va = (const advfs_vol_attr_t *)(const void *)body;
			va_cell = cell;
			break;
		}
	}

	if (va != NULL) {
		rc = advfs_vol_attr_validate(va, 0);
		if (rc == ADVFS_E_OK) {
			ctx->stgCluster = va->stgCluster;
			ctx->vdBlkCnt   = va->vdBlkCnt;
			fsck_ok("RBMT: BSR_VD_ATTR cell %u stgCluster=%u"
			    " vdBlkCnt=%u", va_cell,
			    va->stgCluster, va->vdBlkCnt);
		} else {
			fsck_err(
			    "RBMT cell %u: BSR_VD_ATTR invalid (code %d)",
			    va_cell, rc);
			ctx->stgCluster = ADVFS_PGSZ_IN_BLKS;
		}
	} else {
		fsck_err(
		    "RBMT: BSR_VD_ATTR not found in cells 0-%u",
		    FSCK_BFM_RSVD);
		ctx->stgCluster = ADVFS_PGSZ_IN_BLKS;
	}

	fsck_ok("RBMT: structure check complete");
}

/* ------------------------------------------------------------------ */
/* Check 3 — SBM consistency                                          */
/* ------------------------------------------------------------------ */

static void
check_sbm(fsck_ctx_t *ctx)
{
	const advfs_extent_rec_t *xr;
	uint8_t                   sbm_page[ADVFS_PGSZ];
	uint32_t                  sbm_blk;
	uint32_t                  cell, xi, xcnt;
	uint32_t                  stgCluster;

	if (load_rbmt(ctx) != 0)
		return;

	xr = (const advfs_extent_rec_t *)(const void *)
	    mc_rec_body(&ctx->rbmt.bsMCA[FSCK_BFM_SBM], ADVFS_BSR_XTNTS);
	if (xr == NULL) {
		fsck_err(
		    "SBM: no BSR_XTNTS in RBMT cell %u", FSCK_BFM_SBM);
		return;
	}
	if (xr->firstXtnt.xCnt < 1U ||
	    xr->firstXtnt.bsXA[0].vdBlk == ADVFS_XTNT_TERM) {
		fsck_err("SBM: BSR_XTNTS in RBMT cell %u has no extents",
		    FSCK_BFM_SBM);
		return;
	}

	sbm_blk = xr->firstXtnt.bsXA[0].vdBlk;
	if (read_blk(&ctx->io, sbm_blk, sbm_page, sizeof(sbm_page)) != 0) {
		fsck_err(
		    "SBM: cannot read block %u (byte offset 0x%llX)",
		    sbm_blk, (unsigned long long)BLK_OFF(sbm_blk));
		return;
	}
	fsck_ok("SBM: page at block %u (byte offset 0x%llX)",
	    sbm_blk, (unsigned long long)BLK_OFF(sbm_blk));

	stgCluster = (ctx->stgCluster > 0)
	    ? ctx->stgCluster : ADVFS_PGSZ_IN_BLKS;

	for (cell = 0; cell < FSCK_BFM_RSVD; cell++) {
		xr = (const advfs_extent_rec_t *)(const void *)
		    mc_rec_body(&ctx->rbmt.bsMCA[cell], ADVFS_BSR_XTNTS);
		if (xr == NULL)
			continue;

		xcnt = xr->firstXtnt.xCnt;
		if (xcnt > ADVFS_BMT_XTNTS)
			xcnt = ADVFS_BMT_XTNTS;

		for (xi = 0; xi < xcnt; xi++) {
			uint32_t vblk = xr->firstXtnt.bsXA[xi].vdBlk;
			uint32_t fob  = xr->firstXtnt.bsXA[xi].bfPage;
			uint32_t len;

			if (vblk == ADVFS_XTNT_TERM)
				break;

			if (xi + 1U < xcnt &&
			    xr->firstXtnt.bsXA[xi + 1U].vdBlk !=
			    ADVFS_XTNT_TERM) {
				len = xr->firstXtnt.bsXA[xi + 1U].bfPage - fob;
			} else {
				len = 1U;
			}
			if (len == 0)
				len = 1U;

			{
				uint32_t b;
				for (b = 0; b < len; b++) {
					uint32_t blk = vblk + b;
					if (!sbm_test_bit(sbm_page, blk,
					    stgCluster)) {
						fsck_err(
						    "SBM: block %u (byte"
						    " 0x%llX) claimed by"
						    " RBMT cell %u extent[%u]"
						    " but NOT allocated in SBM",
						    blk,
						    (unsigned long long)
						    BLK_OFF(blk),
						    cell, xi);
					}
				}
			}
		}
	}

	if (!sbm_test_bit(sbm_page, MSFS_FAKE_SB_BLK, stgCluster)) {
		fsck_err(
		    "SBM: fake_sb block %u (byte 0x%llX) not allocated",
		    MSFS_FAKE_SB_BLK,
		    (unsigned long long)BLK_OFF(MSFS_FAKE_SB_BLK));
	}
	if (!sbm_test_bit(sbm_page, MSFS_RESERVED_BLKS, stgCluster)) {
		fsck_err(
		    "SBM: RBMT block %u (byte 0x%llX) not allocated",
		    MSFS_RESERVED_BLKS,
		    (unsigned long long)BLK_OFF(MSFS_RESERVED_BLKS));
	}

	fsck_ok("SBM: consistency check complete");
}

/* ------------------------------------------------------------------ */
/* Check 4 — Tag directory                                            */
/* ------------------------------------------------------------------ */

static void
check_tagdir(fsck_ctx_t *ctx)
{
	const advfs_extent_rec_t *xr;
	advfs_tdir_pg_t           tdir;
	uint32_t                  tagdir_blk, pg, slot;
	uint32_t                  in_use_count, free_count;
	int                       rc;

	if (load_rbmt(ctx) != 0)
		return;

	xr = (const advfs_extent_rec_t *)(const void *)
	    mc_rec_body(&ctx->rbmt.bsMCA[FSCK_BFM_BFSDIR], ADVFS_BSR_XTNTS);
	if (xr == NULL || xr->firstXtnt.xCnt < 1U ||
	    xr->firstXtnt.bsXA[0].vdBlk == ADVFS_XTNT_TERM) {
		fsck_err(
		    "tagdir: no extents in RBMT cell %u (BFM_BFSDIR)",
		    FSCK_BFM_BFSDIR);
		return;
	}

	tagdir_blk = xr->firstXtnt.bsXA[0].vdBlk;

	for (pg = 0; pg < FSCK_MAX_TDIR_PAGES; pg++) {
		uint32_t page_blk = tagdir_blk + pg;

		if (read_blk(&ctx->io, page_blk, &tdir, sizeof(tdir)) != 0) {
			if (pg == 0)
				fsck_err(
				    "tagdir: cannot read page 0 block %u"
				    " (byte 0x%llX)",
				    page_blk,
				    (unsigned long long)BLK_OFF(page_blk));
			break;
		}

		rc = advfs_tdir_pg_hdr_validate(&tdir.tpPgHdr);
		if (rc != ADVFS_E_OK) {
			fsck_err(
			    "tagdir: page %u (block %u, byte 0x%llX)"
			    " header invalid (code %d)",
			    pg, page_blk,
			    (unsigned long long)BLK_OFF(page_blk), rc);
			if (pg == 0)
				return;
			break;
		}

		in_use_count = 0;
		for (slot = 1; slot < ADVFS_TD_TAGS_PG; slot++) {
			const advfs_tag_record_t *tr = &tdir.tMapA[slot];

			if ((tr->u.inuse.seqNo & ADVFS_TD_IN_USE) == 0)
				continue;

			in_use_count++;
			rc = advfs_tag_record_validate(tr);
			if (rc != ADVFS_E_OK) {
				uint32_t tag_num = pg * ADVFS_TD_TAGS_PG + slot;
				fsck_err(
				    "tagdir: page %u slot %u tag %u"
				    " (byte 0x%llX): in-use slot invalid"
				    " (code %d)",
				    pg, slot, tag_num,
				    (unsigned long long)(BLK_OFF(page_blk) +
				    offsetof(advfs_tdir_pg_t, tMapA) +
				    slot * sizeof(advfs_tag_record_t)),
				    rc);
			}
		}

		free_count = 0;
		{
			uint32_t next = (uint32_t)tdir.tpPgHdr.nextFreeMap;

			while (next != 0 && next < ADVFS_TD_TAGS_PG &&
			    free_count <= ADVFS_TD_TAGS_PG) {
				const advfs_tag_record_t *tr =
				    &tdir.tMapA[next];

				if ((tr->u.free_slot.seqNo &
				    ADVFS_TD_IN_USE) != 0) {
					fsck_err(
					    "tagdir: page %u free list"
					    " at slot %u: slot has IN_USE"
					    " bit set (free list corrupt)",
					    pg, next);
					break;
				}
				next = tr->u.free_slot.nextFreeMap;
				free_count++;
			}

			if (free_count > ADVFS_TD_TAGS_PG) {
				fsck_err(
				    "tagdir: page %u free list has more"
				    " than %u entries (possible cycle)",
				    pg, ADVFS_TD_TAGS_PG);
			}
		}

		if (tdir.tpPgHdr.numAllocTMaps != in_use_count) {
			fsck_err(
			    "tagdir: page %u numAllocTMaps=%u but"
			    " counted %u in-use slots",
			    pg, tdir.tpPgHdr.numAllocTMaps, in_use_count);
		} else if (pg == 0) {
			fsck_ok("tagdir: page 0 block %u nextFreeMap=%u"
			    " numAllocTMaps=%u",
			    page_blk, tdir.tpPgHdr.nextFreeMap,
			    tdir.tpPgHdr.numAllocTMaps);
		}

		if (tdir.tpPgHdr.nextFreeMap == 0 &&
		    in_use_count < ADVFS_TD_TAGS_PG - 1U)
			break;
	}

	fsck_ok("tagdir: check complete");
}

/* ------------------------------------------------------------------ */
/* Check 5 — Every in-use tag's primary mcell validates               */
/* ------------------------------------------------------------------ */

static void
check_tags(fsck_ctx_t *ctx)
{
	const advfs_extent_rec_t *xr;
	advfs_tdir_pg_t           tdir;
	advfs_bmt_page_t          bmt_pg;
	uint32_t                  tagdir_blk, bmt_blk;
	uint32_t                  pg, slot;
	uint32_t                  tags_checked = 0, errors_found = 0;
	int                       rc;

	if (load_rbmt(ctx) != 0)
		return;

	xr = (const advfs_extent_rec_t *)(const void *)
	    mc_rec_body(&ctx->rbmt.bsMCA[FSCK_BFM_BFSDIR], ADVFS_BSR_XTNTS);
	if (xr == NULL || xr->firstXtnt.xCnt < 1U ||
	    xr->firstXtnt.bsXA[0].vdBlk == ADVFS_XTNT_TERM)
		return;
	tagdir_blk = xr->firstXtnt.bsXA[0].vdBlk;

	xr = (const advfs_extent_rec_t *)(const void *)
	    mc_rec_body(&ctx->rbmt.bsMCA[FSCK_BFM_BMT], ADVFS_BSR_XTNTS);
	if (xr == NULL || xr->firstXtnt.xCnt < 1U ||
	    xr->firstXtnt.bsXA[0].vdBlk == ADVFS_XTNT_TERM) {
		fsck_err("tags: no BMT extents in RBMT cell %u (BFM_BMT)",
		    FSCK_BFM_BMT);
		return;
	}
	bmt_blk = xr->firstXtnt.bsXA[0].vdBlk;

	for (pg = 0; pg < FSCK_MAX_TDIR_PAGES; pg++) {
		if (read_blk(&ctx->io, tagdir_blk + pg, &tdir,
		    sizeof(tdir)) != 0)
			break;

		rc = advfs_tdir_pg_hdr_validate(&tdir.tpPgHdr);
		if (rc != ADVFS_E_OK)
			break;

		for (slot = 1; slot < ADVFS_TD_TAGS_PG; slot++) {
			const advfs_tag_record_t *tr = &tdir.tMapA[slot];
			uint32_t tag_num;
			uint16_t seqNo;
			uint16_t vdIndex;
			advfs_mcell_id_t mcid;
			const advfs_mcell_t *mc;

			if ((tr->u.inuse.seqNo & ADVFS_TD_IN_USE) == 0)
				continue;

			tag_num  = pg * ADVFS_TD_TAGS_PG + slot;
			seqNo    = tr->u.inuse.seqNo;
			vdIndex  = tr->u.inuse.vdIndex;
			mcid     = tr->u.inuse.bfMCId;

			(void)seqNo;

			if (vdIndex == 0 || vdIndex > ADVFS_MAX_VDI) {
				fsck_err(
				    "tag %u: vdIndex=%u out of range [1,%u]",
				    tag_num, vdIndex, ADVFS_MAX_VDI);
				errors_found++;
				continue;
			}

			if (mcid.cell >= ADVFS_BSPG_CELLS) {
				fsck_err(
				    "tag %u: mcid.cell=%u >= BSPG_CELLS=%u",
				    tag_num, mcid.cell, ADVFS_BSPG_CELLS);
				errors_found++;
				continue;
			}

			if (read_blk(&ctx->io, bmt_blk + mcid.page, &bmt_pg,
			    sizeof(bmt_pg)) != 0) {
				fsck_err(
				    "tag %u: cannot read BMT page %u"
				    " (block %u, byte 0x%llX)",
				    tag_num, mcid.page,
				    bmt_blk + mcid.page,
				    (unsigned long long)BLK_OFF(
				    bmt_blk + mcid.page));
				errors_found++;
				continue;
			}

			rc = advfs_bmt_page_validate(&bmt_pg);
			if (rc != ADVFS_E_OK) {
				fsck_err(
				    "tag %u: BMT page %u (block %u,"
				    " byte 0x%llX) invalid (code %d)",
				    tag_num, mcid.page,
				    bmt_blk + mcid.page,
				    (unsigned long long)BLK_OFF(
				    bmt_blk + mcid.page), rc);
				errors_found++;
				continue;
			}

			mc = &bmt_pg.bsMCA[mcid.cell];

			if (mc->tag.num != tag_num) {
				fsck_err(
				    "tag %u: primary mcell {pg=%u cell=%u}"
				    " (byte 0x%llX) has tag.num=%u"
				    " (mismatch)",
				    tag_num, mcid.page, mcid.cell,
				    (unsigned long long)(BLK_OFF(
				    bmt_blk + mcid.page) +
				    offsetof(advfs_bmt_page_t, bsMCA) +
				    mcid.cell * sizeof(advfs_mcell_t)),
				    mc->tag.num);
				errors_found++;
				continue;
			}

			tags_checked++;
		}

		if (tdir.tpPgHdr.nextFreeMap == 0 &&
		    tdir.tpPgHdr.numAllocTMaps < ADVFS_TD_TAGS_PG - 1U)
			break;
	}

	if (errors_found == 0) {
		fsck_ok("tags: %u in-use tag(s) validated", tags_checked);
	} else {
		fsck_err("tags: %u of %u checked tags have mcell errors",
		    errors_found, tags_checked + errors_found);
	}
}

/* ================================================================== */
/* REPAIR FUNCTIONS                                                    */
/* ================================================================== */

/*
 * repair_get_tagdir_blk -- read tagdir first block from RBMT cell 2.
 * Returns 0 on failure (block 0 is never a valid tagdir block).
 */
static uint32_t
repair_get_tagdir_blk(fsck_ctx_t *ctx)
{
	const advfs_extent_rec_t *xr;

	if (load_rbmt(ctx) != 0)
		return 0;
	xr = (const advfs_extent_rec_t *)(const void *)
	    mc_rec_body(&ctx->rbmt.bsMCA[FSCK_BFM_BFSDIR], ADVFS_BSR_XTNTS);
	if (xr == NULL || xr->firstXtnt.xCnt < 1U ||
	    xr->firstXtnt.bsXA[0].vdBlk == ADVFS_XTNT_TERM)
		return 0;
	return xr->firstXtnt.bsXA[0].vdBlk;
}

/*
 * repair_get_bmt_blk -- read BMT first block from RBMT cell 4.
 * Returns 0 on failure.
 */
static uint32_t
repair_get_bmt_blk(fsck_ctx_t *ctx)
{
	const advfs_extent_rec_t *xr;

	if (load_rbmt(ctx) != 0)
		return 0;
	xr = (const advfs_extent_rec_t *)(const void *)
	    mc_rec_body(&ctx->rbmt.bsMCA[FSCK_BFM_BMT], ADVFS_BSR_XTNTS);
	if (xr == NULL || xr->firstXtnt.xCnt < 1U ||
	    xr->firstXtnt.bsXA[0].vdBlk == ADVFS_XTNT_TERM)
		return 0;
	return xr->firstXtnt.bsXA[0].vdBlk;
}

/* ------------------------------------------------------------------ */
/* Repair R4 — Stale IN_USE bits                                      */
/* ------------------------------------------------------------------ */

/*
 * repair_stale_inuse -- clear IN_USE from tagdir slots whose primary
 * mcell is zeroed or contains a mismatched tag.num.
 *
 * A slot is "stale" when seqNo has ADVFS_TD_IN_USE set but the BMT
 * mcell it points to has tag.num == 0 (zeroed) or tag.num != slot's
 * tag number.
 *
 * Repair: clear ADVFS_TD_IN_USE from seqNo; zero the remaining fields.
 * The free list is rebuilt by repair_freelist (run after this).
 * Idempotent: if IN_USE is already clear the slot is skipped.
 */
static void
repair_stale_inuse(fsck_ctx_t *ctx)
{
	advfs_tdir_pg_t  tdir;
	advfs_bmt_page_t bmt_pg;
	uint32_t         tagdir_blk, bmt_blk;
	uint32_t         pg, slot;

	tagdir_blk = repair_get_tagdir_blk(ctx);
	bmt_blk    = repair_get_bmt_blk(ctx);
	if (tagdir_blk == 0 || bmt_blk == 0)
		return;

	for (pg = 0; pg < FSCK_MAX_TDIR_PAGES; pg++) {
		bool page_dirty = false;
		uint32_t page_blk = tagdir_blk + pg;

		if (read_blk(&ctx->io, page_blk, &tdir, sizeof(tdir)) != 0)
			break;
		if (advfs_tdir_pg_hdr_validate(&tdir.tpPgHdr) != ADVFS_E_OK)
			break;

		for (slot = 1; slot < ADVFS_TD_TAGS_PG; slot++) {
			advfs_tag_record_t *tr = &tdir.tMapA[slot];
			uint32_t            tag_num;
			advfs_mcell_id_t    mcid;
			const advfs_mcell_t *mc;

			if ((tr->u.inuse.seqNo & ADVFS_TD_IN_USE) == 0)
				continue;

			/* Skip obviously invalid vdIndex / cell */
			if (tr->u.inuse.vdIndex == 0 ||
			    tr->u.inuse.vdIndex > ADVFS_MAX_VDI)
				continue;
			if (tr->u.inuse.bfMCId.cell >= ADVFS_BSPG_CELLS)
				continue;

			tag_num = pg * ADVFS_TD_TAGS_PG + slot;
			mcid    = tr->u.inuse.bfMCId;

			if (read_blk(&ctx->io, bmt_blk + mcid.page,
			    &bmt_pg, sizeof(bmt_pg)) != 0)
				continue;
			if (advfs_bmt_page_validate(&bmt_pg) != ADVFS_E_OK)
				continue;

			mc = &bmt_pg.bsMCA[mcid.cell];

			/* Stale if mcell is zeroed or tag.num mismatches */
			if (mc->tag.num != 0 && mc->tag.num == tag_num)
				continue;

			fsck_fixed(
			    "tagdir pg %u slot %u tag %u: IN_USE set but"
			    " mcell {pg=%u cell=%u} has tag.num=%u"
			    " — clearing IN_USE",
			    pg, slot, tag_num,
			    mcid.page, mcid.cell, mc->tag.num);

			tr->u.free_slot.seqNo =
			    tr->u.inuse.seqNo & (uint16_t)~ADVFS_TD_IN_USE;
			tr->u.free_slot._pad       = 0;
			tr->u.free_slot.nextFreeMap = 0;
			page_dirty = true;
		}

		if (page_dirty &&
		    write_blk(ctx->fd, page_blk, &tdir, sizeof(tdir)) != 0)
			fsck_err(
			    "repair_stale_inuse: write tagdir pg %u failed",
			    pg);

		if (tdir.tpPgHdr.nextFreeMap == 0 &&
		    tdir.tpPgHdr.numAllocTMaps < ADVFS_TD_TAGS_PG - 1U)
			break;
	}
}

/* ------------------------------------------------------------------ */
/* Repair R3 — Orphaned mcell recovery                                */
/* ------------------------------------------------------------------ */

/*
 * repair_orphan_mcells -- zero BMT mcells with no valid tagdir entry.
 *
 * An orphan is a mcell where mc->tag.num != 0 but the tagdir slot for
 * that tag number is either (a) not in-use, or (b) in-use but points
 * to a different page/cell.
 *
 * Repair: memset the mcell to zero.  The BMT free-list header is not
 * updated here (fsck does not validate it); a future pass may rebuild
 * it.
 * Idempotent: a zeroed mcell has tag.num == 0, so it is skipped on
 * subsequent runs.
 */
static void
repair_orphan_mcells(fsck_ctx_t *ctx)
{
	advfs_tdir_pg_t  tdir;
	advfs_bmt_page_t bmt_pg;
	uint32_t         tagdir_blk, bmt_blk;
	uint32_t         bmt_pg_num, cell;

	tagdir_blk = repair_get_tagdir_blk(ctx);
	bmt_blk    = repair_get_bmt_blk(ctx);
	if (tagdir_blk == 0 || bmt_blk == 0)
		return;

	for (bmt_pg_num = 0; bmt_pg_num < FSCK_MAX_BMT_PAGES; bmt_pg_num++) {
		bool page_dirty = false;

		if (read_blk(&ctx->io, bmt_blk + bmt_pg_num,
		    &bmt_pg, sizeof(bmt_pg)) != 0)
			break;
		if (advfs_bmt_page_validate(&bmt_pg) != ADVFS_E_OK)
			break;

		for (cell = 0; cell < ADVFS_BSPG_CELLS; cell++) {
			advfs_mcell_t            *mc = &bmt_pg.bsMCA[cell];
			const advfs_tag_record_t *tr;
			uint32_t                  tag_num;
			uint32_t                  tdir_pg, tdir_slot;

			if (mc->tag.num == 0)
				continue;

			tag_num   = mc->tag.num;
			tdir_pg   = tag_num / ADVFS_TD_TAGS_PG;
			tdir_slot = tag_num % ADVFS_TD_TAGS_PG;

			if (tdir_slot == 0)
				continue;  /* slot 0 is anchor, skip */

			/* Read the tagdir page for this tag */
			if (read_blk(&ctx->io, tagdir_blk + tdir_pg,
			    &tdir, sizeof(tdir)) != 0)
				continue;
			if (advfs_tdir_pg_hdr_validate(&tdir.tpPgHdr) !=
			    ADVFS_E_OK)
				continue;

			tr = &tdir.tMapA[tdir_slot];

			/*
			 * Valid if: tagdir slot is IN_USE and points exactly
			 * to this page/cell.  Anything else is an orphan.
			 */
			if ((tr->u.inuse.seqNo & ADVFS_TD_IN_USE) &&
			    tr->u.inuse.vdIndex >= 1 &&
			    tr->u.inuse.bfMCId.page == bmt_pg_num &&
			    tr->u.inuse.bfMCId.cell == cell)
				continue;

			fsck_fixed(
			    "BMT pg %u cell %u tag %u: orphan"
			    " (tagdir pg %u slot %u not in-use"
			    " or points elsewhere) — zeroing mcell",
			    bmt_pg_num, cell, tag_num, tdir_pg, tdir_slot);

			memset(mc, 0, sizeof(*mc));
			page_dirty = true;
		}

		if (page_dirty &&
		    write_blk(ctx->fd, bmt_blk + bmt_pg_num,
		    &bmt_pg, sizeof(bmt_pg)) != 0)
			fsck_err(
			    "repair_orphan_mcells: write BMT pg %u failed",
			    bmt_pg_num);

		/* Stop when the page is entirely free */
		if (bmt_pg.freeMcellCnt == ADVFS_BSPG_CELLS)
			break;
	}
}

/* ------------------------------------------------------------------ */
/* Repair R1 — Free list rebuild                                      */
/* ------------------------------------------------------------------ */

/*
 * repair_freelist -- rebuild tag directory free list from scratch.
 *
 * For each page:
 *   1. Count in-use slots → set numAllocTMaps.
 *   2. Enumerate non-in-use, non-dead slots; link them as a chain.
 *   3. Set nextFreeMap in the page header to the first free slot.
 *
 * Writes page back only if anything changed.
 * Idempotent: re-running on an already-correct image produces 0 writes.
 */
static void
repair_freelist(fsck_ctx_t *ctx)
{
	advfs_tdir_pg_t tdir;
	uint32_t        tagdir_blk, pg;

	tagdir_blk = repair_get_tagdir_blk(ctx);
	if (tagdir_blk == 0)
		return;

	for (pg = 0; pg < FSCK_MAX_TDIR_PAGES; pg++) {
		bool     page_dirty  = false;
		uint32_t page_blk    = tagdir_blk + pg;
		uint16_t in_use_cnt  = 0;
		uint32_t first_free  = 0;	/* first free slot in scan */
		uint32_t last_free   = 0;	/* previous free slot */
		uint32_t slot;

		if (read_blk(&ctx->io, page_blk, &tdir, sizeof(tdir)) != 0)
			break;
		if (advfs_tdir_pg_hdr_validate(&tdir.tpPgHdr) != ADVFS_E_OK)
			break;

		for (slot = 1; slot < ADVFS_TD_TAGS_PG; slot++) {
			advfs_tag_record_t *tr = &tdir.tMapA[slot];

			if (tr->u.inuse.seqNo & ADVFS_TD_IN_USE) {
				in_use_cnt++;
				continue;
			}

			/* Dead slot: not in-use, permanently dead */
			if ((tr->u.free_slot.seqNo & ~ADVFS_TD_IN_USE) ==
			    ADVFS_TD_DEAD_SLOT)
				continue;

			/* Free slot: wire into the chain */
			if (first_free == 0)
				first_free = slot;

			if (last_free != 0) {
				advfs_tag_record_t *prev =
				    &tdir.tMapA[last_free];
				if (prev->u.free_slot.nextFreeMap !=
				    (uint32_t)slot) {
					prev->u.free_slot.nextFreeMap = slot;
					page_dirty = true;
				}
			}
			last_free = slot;
		}

		/* Terminate the last free slot */
		if (last_free != 0) {
			advfs_tag_record_t *last = &tdir.tMapA[last_free];
			if (last->u.free_slot.nextFreeMap != 0) {
				last->u.free_slot.nextFreeMap = 0;
				page_dirty = true;
			}
		}

		/* Update page header */
		if (tdir.tpPgHdr.nextFreeMap != (uint16_t)first_free) {
			tdir.tpPgHdr.nextFreeMap = (uint16_t)first_free;
			page_dirty = true;
		}
		if (tdir.tpPgHdr.numAllocTMaps != in_use_cnt) {
			fsck_fixed(
			    "tagdir pg %u: numAllocTMaps %u → %u"
			    " (free list rebuilt, %u in-use slots)",
			    pg, tdir.tpPgHdr.numAllocTMaps,
			    in_use_cnt, in_use_cnt);
			tdir.tpPgHdr.numAllocTMaps = in_use_cnt;
			page_dirty = true;
		}

		if (page_dirty &&
		    write_blk(ctx->fd, page_blk, &tdir, sizeof(tdir)) != 0)
			fsck_err(
			    "repair_freelist: write tagdir pg %u failed", pg);

		if (tdir.tpPgHdr.nextFreeMap == 0 &&
		    in_use_cnt < ADVFS_TD_TAGS_PG - 1U)
			break;
	}
}

/* ------------------------------------------------------------------ */
/* Repair R2 — SBM rebuild                                            */
/* ------------------------------------------------------------------ */

/*
 * repair_sbm -- ensure SBM has all provably-allocated bits set.
 *
 * Builds a shadow SBM starting from the on-disk copy, then ORs in bits
 * for every block provably allocated by RBMT extents plus the fixed
 * fake-sb and RBMT blocks.  Because we start from on-disk and only add
 * bits (never clear), user-file allocations not visible from RBMT are
 * preserved.
 *
 * If shadow differs from on-disk, rewrites the SBM page (preserving
 * lgSqNm, recomputing XOR).
 * Idempotent: re-running on a correct SBM finds no differences and
 * writes nothing.
 */
static void
repair_sbm(fsck_ctx_t *ctx)
{
	const advfs_extent_rec_t *xr;
	uint8_t                   sbm_on_disk[ADVFS_PGSZ];
	uint8_t                   sbm_shadow[ADVFS_PGSZ];
	uint32_t                 *map_on_disk;
	uint32_t                 *map_shadow;
	uint32_t                  sbm_blk;
	uint32_t                  stgCluster;
	uint32_t                  cell, xi, xcnt;
	uint32_t                  xor_val, i;
	bool                      needs_write;

	if (load_rbmt(ctx) != 0)
		return;

	xr = (const advfs_extent_rec_t *)(const void *)
	    mc_rec_body(&ctx->rbmt.bsMCA[FSCK_BFM_SBM], ADVFS_BSR_XTNTS);
	if (xr == NULL || xr->firstXtnt.xCnt < 1U ||
	    xr->firstXtnt.bsXA[0].vdBlk == ADVFS_XTNT_TERM)
		return;
	sbm_blk = xr->firstXtnt.bsXA[0].vdBlk;

	if (read_blk(&ctx->io, sbm_blk, sbm_on_disk,
	    sizeof(sbm_on_disk)) != 0)
		return;

	stgCluster = (ctx->stgCluster > 0)
	    ? ctx->stgCluster : ADVFS_PGSZ_IN_BLKS;

	/*
	 * Start shadow as a copy of on-disk, then OR in provably-allocated
	 * bits.  This ensures we never accidentally clear live allocations.
	 */
	memcpy(sbm_shadow, sbm_on_disk, sizeof(sbm_shadow));
	map_shadow = (uint32_t *)(void *)
	    (sbm_shadow + FSCK_SBM_HDR_WORDS * sizeof(uint32_t));

	/* Fixed allocations: fake_sb block and RBMT block */
	sbm_set_bit(map_shadow, MSFS_FAKE_SB_BLK,    stgCluster);
	sbm_set_bit(map_shadow, MSFS_RESERVED_BLKS,   stgCluster);

	/* Walk RBMT cells 0-5 for their extents */
	for (cell = 0; cell < FSCK_BFM_RSVD; cell++) {
		xr = (const advfs_extent_rec_t *)(const void *)
		    mc_rec_body(&ctx->rbmt.bsMCA[cell], ADVFS_BSR_XTNTS);
		if (xr == NULL)
			continue;

		xcnt = xr->firstXtnt.xCnt;
		if (xcnt > ADVFS_BMT_XTNTS)
			xcnt = ADVFS_BMT_XTNTS;

		for (xi = 0; xi < xcnt; xi++) {
			uint32_t vblk = xr->firstXtnt.bsXA[xi].vdBlk;
			uint32_t fob  = xr->firstXtnt.bsXA[xi].bfPage;
			uint32_t len, b;

			if (vblk == ADVFS_XTNT_TERM)
				break;

			if (xi + 1U < xcnt &&
			    xr->firstXtnt.bsXA[xi + 1U].vdBlk !=
			    ADVFS_XTNT_TERM)
				len = xr->firstXtnt.bsXA[xi + 1U].bfPage - fob;
			else
				len = 1U;
			if (len == 0)
				len = 1U;

			for (b = 0; b < len; b++)
				sbm_set_bit(map_shadow, vblk + b, stgCluster);
		}
	}

	/* Compare shadow vs on-disk (bitmap words only) */
	map_on_disk = (uint32_t *)(void *)
	    (sbm_on_disk + FSCK_SBM_HDR_WORDS * sizeof(uint32_t));
	needs_write = false;
	for (i = 0; i < FSCK_SBM_LONGS_PG; i++) {
		if (map_shadow[i] != map_on_disk[i]) {
			needs_write = true;
			break;
		}
	}

	if (!needs_write)
		return;

	/* Recompute XOR of all mapInt words */
	xor_val = 0;
	for (i = 0; i < FSCK_SBM_LONGS_PG; i++)
		xor_val ^= map_shadow[i];

	/* Write XOR into shadow header word 1 (byte offset 4) */
	{
		uint32_t *hdr = (uint32_t *)(void *)sbm_shadow;
		hdr[1] = xor_val;
	}

	fsck_fixed(
	    "SBM block %u: missing allocations detected — rewriting"
	    " bitmap (XOR=0x%08X)",
	    sbm_blk, xor_val);

	if (write_blk(ctx->fd, sbm_blk, sbm_shadow,
	    sizeof(sbm_shadow)) != 0)
		fsck_err("repair_sbm: write SBM block %u failed", sbm_blk);
}

/* ------------------------------------------------------------------ */
/* usage                                                               */
/* ------------------------------------------------------------------ */

static void
usage(const char *prog)
{
	fprintf(stderr,
	    "Usage: %s [--repair] <image>\n"
	    "\n"
	    "  --repair   fix structural problems in-place (requires write access)\n"
	    "\n"
	    "  Repairs performed with --repair:\n"
	    "    R1 free-list rebuild  — recount in-use slots, relink free chain\n"
	    "    R2 SBM rebuild        — ensure allocated blocks have SBM bits set\n"
	    "    R3 orphan mcells      — zero BMT mcells with no tagdir entry\n"
	    "    R4 stale IN_USE bits  — clear IN_USE where mcell is zeroed\n"
	    "\n"
	    "Exit 0 = CLEAN, exit 1 = errors found, exit 2 = usage/I-O error\n",
	    prog);
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int
main(int argc, char *argv[])
{
	fsck_ctx_t  ctx;
	off_t       sz;
	const char *imgpath;
	int         open_flags;

	/*
	 * Argument parsing: [--repair] <image>
	 */
	if (argc == 2) {
		g_repair = 0;
		imgpath  = argv[1];
	} else if (argc == 3 && strcmp(argv[1], "--repair") == 0) {
		g_repair = 1;
		imgpath  = argv[2];
	} else {
		usage(argv[0]);
		return 2;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.imgpath    = imgpath;
	ctx.stgCluster = ADVFS_PGSZ_IN_BLKS;	/* safe default (=16) */

	open_flags = g_repair ? O_RDWR : O_RDONLY;
	ctx.fd = open(ctx.imgpath, open_flags);
	if (ctx.fd < 0) {
		perror(ctx.imgpath);
		return 2;
	}
	advfs_io_posix_init(&ctx.io, &ctx.fd);

	sz = lseek(ctx.fd, 0, SEEK_END);
	ctx.img_size = (sz > 0) ? sz : 0;
	(void)lseek(ctx.fd, 0, SEEK_SET);

	fprintf(stdout, "fsck_advfs: checking %s%s\n", ctx.imgpath,
	    g_repair ? " (repair mode)" : "");

	/* ---- Five structural checks ---- */
	check_fakesb(&ctx);
	check_rbmt(&ctx);
	check_sbm(&ctx);
	check_tagdir(&ctx);
	check_tags(&ctx);

	/* ---- Repair pass (--repair only) ---- */
	if (g_repair) {
		fprintf(stdout, "fsck_advfs: repair pass\n");

		/*
		 * Order matters:
		 *   R4 before R1 — stale IN_USE slots become free;
		 *                   free-list rebuild then sees them.
		 *   R3 before R1 — orphan mcells are zeroed; free-list
		 *                   rebuild counts correct in-use slots.
		 *   R2 last       — SBM reflects final extent state.
		 */
		repair_stale_inuse(&ctx);
		repair_orphan_mcells(&ctx);
		repair_freelist(&ctx);
		repair_sbm(&ctx);

		if (g_repairs == 0) {
			fprintf(stdout, "repair: nothing to fix\n");
		} else {
			fprintf(stdout, "repair: %d fix(es) applied\n",
			    g_repairs);
		}
	}

	close(ctx.fd);

	if (g_errors == 0) {
		fprintf(stdout, "CLEAN\n");
		return 0;
	}
	fprintf(stdout, "ERRORS FOUND: %d\n", g_errors);
	return 1;
}
