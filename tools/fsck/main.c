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
 * --repair is disabled until the new fsck is in: these checks can report a good
 * volume with more than about 500 files as damaged, and a repair would then
 * damage it. Nothing is ever written. The four repair functions are not called:
 *   R1. Free list rebuild: scan all tagdir slots, relink free chain
 *   R2. SBM rebuild: ensure all provably-allocated blocks have SBM bits set
 *   R3. Orphaned mcells: zero BMT mcells no file in the tagdir reaches
 *   R4. Stale IN_USE bits: clear tagdir IN_USE where mcell is zeroed/mismatch
 *
 * Each repair prints "[FIX]" lines and is idempotent (second run is a no-op).
 *
 * Usage:
 *   fsck_advfs <image>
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

/* Longest chain of extent mcells, ADVFS_MAX_CHAIN_DEPTH in the module */
#define FSCK_MAX_XTNT_CHAIN	10000U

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
	uint32_t	vdBlkCnt;	/* volume size in 8K blocks, as mkfs has it */
} fsck_ctx_t;

/* ------------------------------------------------------------------ */
/* Error / repair tracking                                             */
/* ------------------------------------------------------------------ */

static int g_errors  = 0;
static int g_repairs = 0;
static int g_repair  = 0;	/* always 0 while --repair is disabled */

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
 * Returns pointer to the record body (past the 4-byte header), or NULL if
 * there is none or its body is shorter than `min' bytes.
 */
static const void *
mc_rec_body(const advfs_mcell_t *mc, uint8_t want, size_t min)
{
	const uint8_t    *p   = mc->bsMR0;
	const uint8_t    *end = mc->bsMR0 + ADVFS_BSC_R_SZ;
	advfs_mcell_rec_t hdr;
	size_t            step;

	while ((size_t)(end - p) >= sizeof(hdr)) {
		memcpy(&hdr, p, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL)
			break;
		if (hdr.bCnt < sizeof(hdr) || hdr.bCnt > (size_t)(end - p))
			break;
		if (hdr.type == want)
			return hdr.bCnt - sizeof(hdr) >= min ?
			    p + sizeof(hdr) : NULL;
		step = ((size_t)hdr.bCnt + 3U) & ~(size_t)3U;
		if (step > (size_t)(end - p))
			break;
		p += step;
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Reserved bitfile extents                                           */
/* ------------------------------------------------------------------ */

/*
 * rsvd_extent -- the run of blocks of reserved bitfile `cell'.
 * The primary extent array has two entries, so there is one run and the
 * entry that ends it. Returns 1 and the run, 0 if the bitfile has no
 * storage, -1 if the map is damaged or leaves the volume.
 */
static int
rsvd_extent(const fsck_ctx_t *ctx, uint32_t cell, uint32_t *blk, uint32_t *cnt)
{
	const advfs_extent_rec_t *xr;
	const advfs_prim_xt_t    *xt;
	uint64_t                  end;

	xr = (const advfs_extent_rec_t *)mc_rec_body(&ctx->rbmt.bsMCA[cell],
	    ADVFS_BSR_XTNTS, sizeof(*xr));
	if (xr == NULL)
		return mc_rec_body(&ctx->rbmt.bsMCA[cell], ADVFS_BSR_XTNTS,
		    0) != NULL ? -1 : 0;
	xt = &xr->firstXtnt;
	if (xt->xCnt == 0 || xt->bsXA[0].vdBlk == ADVFS_XTNT_TERM)
		return 0;
	if (xt->xCnt != ADVFS_BMT_XTNTS || xt->bsXA[0].bfPage != 0 ||
	    xt->bsXA[1].bfPage == 0 || xt->bsXA[1].vdBlk != ADVFS_XTNT_TERM)
		return -1;
	/* Only the MISC bitfile owns the reserved blocks at the start */
	if (cell != FSCK_BFM_MISC && xt->bsXA[0].vdBlk < MSFS_FAKE_SB_BLK)
		return -1;
	end = (uint64_t)xt->bsXA[0].vdBlk + xt->bsXA[1].bfPage;
	if (end > UINT32_MAX || (ctx->img_size > 0 &&
	    end > (uint64_t)ctx->img_size / ADVFS_PGSZ) ||
	    (ctx->vdBlkCnt > 0 && end > ctx->vdBlkCnt))
		return -1;
	*blk = xt->bsXA[0].vdBlk;
	*cnt = xt->bsXA[1].bfPage;
	return 1;
}

/* ------------------------------------------------------------------ */
/* SBM bit test / set helpers                                         */
/* ------------------------------------------------------------------ */

/*
 * sbm_test_bit -- test whether AdvFS block `blk' is allocated.
 * One bit stands for one 8K page, the unit of every vdBlk, so the block
 * number is the bit number. `sbm' caches the last page read, `sbm_pg' is
 * its number.
 * Returns 1 if the bit is set, 0 if it is clear, -1 if the block is past
 * the end of the bitmap or the bitmap page cannot be read.
 */
static int
sbm_test_bit(fsck_ctx_t *ctx, uint32_t sbm_blk, uint32_t sbm_pgs,
    uint32_t *sbm, uint32_t *sbm_pg, uint32_t blk)
{
	uint32_t pg  = blk / FSCK_SBM_BITS_PG;
	uint32_t bit = blk % FSCK_SBM_BITS_PG;

	if (pg >= sbm_pgs)
		return -1;
	if (*sbm_pg != pg) {
		*sbm_pg = UINT32_MAX;
		if (read_blk(&ctx->io, sbm_blk + pg, sbm, ADVFS_PGSZ) != 0)
			return -1;
		*sbm_pg = pg;
	}
	return (int)((sbm[FSCK_SBM_HDR_WORDS + bit / 32U] >> (bit % 32U)) &
	    1U);
}

/*
 * sbm_set_run -- set the bits of `cnt' blocks from `blk' on that lie in
 * bitmap page `pg'.
 */
static void
sbm_set_run(uint32_t *sbm, uint32_t pg, uint32_t blk, uint32_t cnt)
{
	uint64_t first = (uint64_t)pg * FSCK_SBM_BITS_PG;
	uint64_t b     = blk > first ? blk : first;
	uint64_t end   = (uint64_t)blk + cnt;

	if (end > first + FSCK_SBM_BITS_PG)
		end = first + FSCK_SBM_BITS_PG;
	for (; b < end; b++)
		sbm[FSCK_SBM_HDR_WORDS + (b - first) / 32U] |=
		    1U << ((b - first) % 32U);
}

static uint32_t
sbm_xor(const uint32_t *sbm)
{
	uint32_t i, x = 0;

	for (i = 0; i < FSCK_SBM_LONGS_PG; i++)
		x ^= sbm[FSCK_SBM_HDR_WORDS + i];
	return x;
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
		    ADVFS_BSR_VD_ATTR, sizeof(advfs_vol_attr_t));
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

/* The fixed blocks: fake superblock and first RBMT page */
static const uint32_t fsck_fixed_blk[] = {
	MSFS_FAKE_SB_BLK, MSFS_RESERVED_BLKS
};
#define FSCK_FIXED_BLKS	(sizeof(fsck_fixed_blk) / sizeof(fsck_fixed_blk[0]))

/*
 * sbm_overlap -- whether the bitmap extent shares blocks with other
 * metadata, so that at least one of the two maps is wrong.
 */
static bool
sbm_overlap(const fsck_ctx_t *ctx, uint32_t sbm_blk, uint32_t sbm_pgs)
{
	uint32_t blk, cnt, cell;
	size_t   i;

	for (i = 0; i < FSCK_FIXED_BLKS; i++) {
		if (fsck_fixed_blk[i] >= sbm_blk &&
		    fsck_fixed_blk[i] - sbm_blk < sbm_pgs)
			return true;
	}
	for (cell = 0; cell < FSCK_BFM_RSVD; cell++) {
		if (cell != FSCK_BFM_SBM &&
		    rsvd_extent(ctx, cell, &blk, &cnt) == 1 &&
		    blk < sbm_blk + sbm_pgs && sbm_blk < blk + cnt)
			return true;
	}
	return false;
}

static void
check_sbm(fsck_ctx_t *ctx)
{
	uint32_t sbm[ADVFS_PGSZ / sizeof(uint32_t)];
	uint32_t sbm_pg = UINT32_MAX;
	uint32_t sbm_blk, sbm_pgs, blk, cnt, cell, pg, b;
	size_t   i;

	if (load_rbmt(ctx) != 0)
		return;

	if (rsvd_extent(ctx, FSCK_BFM_SBM, &sbm_blk, &sbm_pgs) != 1) {
		fsck_err("SBM: no valid extent in RBMT cell %u",
		    FSCK_BFM_SBM);
		return;
	}
	for (pg = 0; pg < sbm_pgs; pg++) {
		if (read_blk(&ctx->io, sbm_blk + pg, sbm, sizeof(sbm)) != 0)
			fsck_err(
			    "SBM: cannot read block %u (byte offset 0x%llX)",
			    sbm_blk + pg,
			    (unsigned long long)BLK_OFF(sbm_blk + pg));
	}
	fsck_ok("SBM: %u page(s) at block %u (byte offset 0x%llX)",
	    sbm_pgs, sbm_blk, (unsigned long long)BLK_OFF(sbm_blk));

	if (sbm_overlap(ctx, sbm_blk, sbm_pgs))
		fsck_err("SBM: blocks %u-%u are also claimed by other"
		    " metadata", sbm_blk, sbm_blk + sbm_pgs - 1U);

	for (cell = 0; cell < FSCK_BFM_RSVD; cell++) {
		int rc = rsvd_extent(ctx, cell, &blk, &cnt);

		if (rc < 0)
			fsck_err("RBMT cell %u: damaged extent map", cell);
		if (rc != 1)
			continue;
		for (b = 0; b < cnt; b++) {
			rc = sbm_test_bit(ctx, sbm_blk, sbm_pgs, sbm, &sbm_pg,
			    blk + b);
			if (rc == 1)
				continue;
			fsck_err(
			    "SBM: block %u (byte 0x%llX) claimed by"
			    " RBMT cell %u %s",
			    blk + b, (unsigned long long)BLK_OFF(blk + b),
			    cell, rc == 0 ? "but NOT allocated in SBM" :
			    "has no readable SBM bit");
			/* One error is enough for blocks without a bit */
			if (rc < 0)
				break;
		}
	}

	for (i = 0; i < FSCK_FIXED_BLKS; i++) {
		blk = fsck_fixed_blk[i];
		if (sbm_test_bit(ctx, sbm_blk, sbm_pgs, sbm, &sbm_pg,
		    blk) != 1)
			fsck_err(
			    "SBM: reserved block %u (byte 0x%llX) not"
			    " allocated", blk,
			    (unsigned long long)BLK_OFF(blk));
	}

	fsck_ok("SBM: consistency check complete");
}

/*
 * get_tagdir -- first block and number of pages of the tag directory.
 * The blocks behind them belong to somebody else.
 */
static bool
get_tagdir(fsck_ctx_t *ctx, uint32_t *blk, uint32_t *pgs)
{
	if (load_rbmt(ctx) != 0 ||
	    rsvd_extent(ctx, FSCK_BFM_BFSDIR, blk, pgs) != 1)
		return false;
	if (*pgs > FSCK_MAX_TDIR_PAGES)
		*pgs = FSCK_MAX_TDIR_PAGES;
	return true;
}

static bool
get_bmt(fsck_ctx_t *ctx, uint32_t *blk, uint32_t *pgs)
{
	return load_rbmt(ctx) == 0 &&
	    rsvd_extent(ctx, FSCK_BFM_BMT, blk, pgs) == 1;
}

/* ------------------------------------------------------------------ */
/* Mcells of one file                                                  */
/* ------------------------------------------------------------------ */

/*
 * walk_mcells -- visit the primary mcell `mcid' of tag `tag_num' and every
 * mcell with more of its extents: the first is named by chainMCId in the
 * BSR_XTNTS record, the others by nextMCId.
 * Marks them in `live', FSCK_MAX_BMT_PAGES * ADVFS_BSPG_CELLS entries, if
 * it is not NULL.
 * Returns NULL, or what is wrong and in `mcid' the mcell where it is.
 */
static const char *
walk_mcells(fsck_ctx_t *ctx, uint32_t bmt_blk, uint32_t bmt_pgs,
    uint32_t tag_num, advfs_mcell_id_t *mcid, uint8_t *live)
{
	const advfs_extent_rec_t *xr;
	const advfs_mcell_t      *mc;
	advfs_bmt_page_t          pg;
	advfs_mcell_id_t          next;
	uint32_t                  cur_pg = UINT32_MAX;
	uint32_t                  depth, next_vd;

	/* The primary mcell and up to FSCK_MAX_XTNT_CHAIN more */
	for (depth = 0; depth <= FSCK_MAX_XTNT_CHAIN; depth++) {
		if (mcid->cell >= ADVFS_BSPG_CELLS || mcid->page >= bmt_pgs)
			return "is not in the BMT";
		if (mcid->page != cur_pg) {
			if (read_blk(&ctx->io, bmt_blk + mcid->page, &pg,
			    sizeof(pg)) != 0)
				return "cannot be read";
			if (advfs_bmt_page_validate(&pg) != ADVFS_E_OK)
				return "is on an invalid BMT page";
			cur_pg = mcid->page;
		}
		mc = &pg.bsMCA[mcid->cell];
		if (mc->tag.num != tag_num)
			return "belongs to another tag";
		if (live != NULL && mcid->page < FSCK_MAX_BMT_PAGES)
			live[mcid->page * ADVFS_BSPG_CELLS + mcid->cell] = 1;

		if (depth == 0) {
			if (mc_rec_body(mc, ADVFS_BSR_XTNTS, 0) == NULL)
				return NULL;
			xr = (const advfs_extent_rec_t *)mc_rec_body(mc,
			    ADVFS_BSR_XTNTS, sizeof(*xr));
			if (xr == NULL)
				return "has a short extent record";
			next    = xr->chainMCId;
			next_vd = xr->chainVdIndex;
		} else {
			next    = mc->nextMCId;
			next_vd = mc->nextVdIndex;
		}
		if (next.page == 0 && next.cell == 0)
			return NULL;
		if (next_vd > 1U)
			return "continues on another volume";
		*mcid = next;
	}
	return "is in a chain without an end";
}

/* ------------------------------------------------------------------ */
/* Check 4 — Tag directory                                            */
/* ------------------------------------------------------------------ */

static void
check_tagdir(fsck_ctx_t *ctx)
{
	advfs_tdir_pg_t tdir;
	uint32_t        tagdir_blk, tagdir_pgs, pg, slot;
	uint32_t        in_use_count, dead_count, free_count, dead_listed;
	int             rc;

	if (load_rbmt(ctx) != 0)
		return;

	if (!get_tagdir(ctx, &tagdir_blk, &tagdir_pgs)) {
		fsck_err(
		    "tagdir: no valid extent in RBMT cell %u (BFM_BFSDIR)",
		    FSCK_BFM_BFSDIR);
		return;
	}

	for (pg = 0; pg < tagdir_pgs; pg++) {
		uint32_t page_blk = tagdir_blk + pg;

		if (read_blk(&ctx->io, page_blk, &tdir, sizeof(tdir)) != 0) {
			fsck_err(
			    "tagdir: cannot read page %u block %u"
			    " (byte 0x%llX)",
			    pg, page_blk,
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
		dead_count = 0;
		for (slot = 1; slot < ADVFS_TD_TAGS_PG; slot++) {
			const advfs_tag_record_t *tr = &tdir.tMapA[slot];

			if ((tr->u.inuse.seqNo & ADVFS_TD_IN_USE) == 0) {
				if (tr->u.free_slot.seqNo ==
				    ADVFS_TD_DEAD_SLOT)
					dead_count++;
				continue;
			}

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
		dead_listed = 0;
		{
			/*
			 * The anchor in slot 0 is what allocation follows.
			 * The copy in the header of page 0 is stale on volumes
			 * written by older modules, which is harmless.
			 */
			uint32_t next = pg == 0 ?
			    tdir.tMapA[0].u.anchor.freeListHead :
			    (uint32_t)tdir.tpPgHdr.nextFreeMap;
			bool     bad = false;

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
					bad = true;
					break;
				}
				/* The module does not take these off the list */
				if (tr->u.free_slot.seqNo ==
				    ADVFS_TD_DEAD_SLOT)
					dead_listed++;
				next = tr->u.free_slot.nextFreeMap;
				free_count++;
			}

			if (free_count > ADVFS_TD_TAGS_PG) {
				fsck_err(
				    "tagdir: page %u free list has more"
				    " than %u entries (possible cycle)",
				    pg, ADVFS_TD_TAGS_PG);
			} else if (!bad && next != 0) {
				fsck_err(
				    "tagdir: page %u free list leads to"
				    " slot %u, past the end of the page",
				    pg, next);
			} else if (!bad && in_use_count + dead_count +
			    free_count - dead_listed !=
			    ADVFS_TD_TAGS_PG - 1U) {
				fsck_err(
				    "tagdir: page %u has %u free slots but"
				    " %u on the free list",
				    pg, ADVFS_TD_TAGS_PG - 1U -
				    in_use_count - dead_count,
				    free_count - dead_listed);
			}
		}

		/* Dead slots count as allocated; the module only counts them
		 * when it rebuilds the page after a crash */
		if (tdir.tpPgHdr.numAllocTMaps != in_use_count &&
		    tdir.tpPgHdr.numAllocTMaps != in_use_count + dead_count) {
			fsck_err(
			    "tagdir: page %u numAllocTMaps=%u but"
			    " counted %u in-use and %u dead slots",
			    pg, tdir.tpPgHdr.numAllocTMaps, in_use_count,
			    dead_count);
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
	advfs_tdir_pg_t tdir;
	uint32_t        tagdir_blk, tagdir_pgs, bmt_blk, bmt_pgs;
	uint32_t        pg, slot;
	uint32_t        tags_checked = 0, errors_found = 0;
	int             rc;

	/* check_tagdir() has reported a bad tag directory extent */
	if (!get_tagdir(ctx, &tagdir_blk, &tagdir_pgs))
		return;
	if (!get_bmt(ctx, &bmt_blk, &bmt_pgs)) {
		fsck_err("tags: no valid extent in RBMT cell %u (BFM_BMT)",
		    FSCK_BFM_BMT);
		return;
	}

	for (pg = 0; pg < tagdir_pgs; pg++) {
		if (read_blk(&ctx->io, tagdir_blk + pg, &tdir,
		    sizeof(tdir)) != 0)
			break;

		rc = advfs_tdir_pg_hdr_validate(&tdir.tpPgHdr);
		if (rc != ADVFS_E_OK)
			break;

		for (slot = 1; slot < ADVFS_TD_TAGS_PG; slot++) {
			const advfs_tag_record_t *tr = &tdir.tMapA[slot];
			uint32_t tag_num;
			uint16_t vdIndex;
			advfs_mcell_id_t mcid;
			const char *why;

			if ((tr->u.inuse.seqNo & ADVFS_TD_IN_USE) == 0)
				continue;

			tag_num  = pg * ADVFS_TD_TAGS_PG + slot;
			vdIndex  = tr->u.inuse.vdIndex;
			mcid     = tr->u.inuse.bfMCId;

			if (vdIndex == 0 || vdIndex > ADVFS_MAX_VDI) {
				fsck_err(
				    "tag %u: vdIndex=%u out of range [1,%u]",
				    tag_num, vdIndex, ADVFS_MAX_VDI);
				errors_found++;
				continue;
			}

			why = walk_mcells(ctx, bmt_blk, bmt_pgs, tag_num,
			    &mcid, NULL);
			if (why != NULL) {
				fsck_err("tag %u: mcell {pg=%u cell=%u} %s",
				    tag_num, mcid.page, mcid.cell, why);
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
	uint32_t         tagdir_blk, tagdir_pgs, bmt_blk, bmt_pgs;
	uint32_t         pg, slot;

	if (!get_tagdir(ctx, &tagdir_blk, &tagdir_pgs) ||
	    !get_bmt(ctx, &bmt_blk, &bmt_pgs))
		return;

	for (pg = 0; pg < tagdir_pgs; pg++) {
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
			if (mcid.page >= bmt_pgs)
				continue;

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
 * mark_live_mcells -- mark every mcell that belongs to a file in the tag
 * directory.  Returns false if damage hides some of them.
 */
static bool
mark_live_mcells(fsck_ctx_t *ctx, uint32_t tagdir_blk, uint32_t tagdir_pgs,
    uint32_t bmt_blk, uint32_t bmt_pgs, uint8_t *live)
{
	advfs_tdir_pg_t tdir;
	uint32_t        pg, slot;

	for (pg = 0; pg < tagdir_pgs; pg++) {
		if (read_blk(&ctx->io, tagdir_blk + pg, &tdir,
		    sizeof(tdir)) != 0 ||
		    advfs_tdir_pg_hdr_validate(&tdir.tpPgHdr) != ADVFS_E_OK)
			return false;

		for (slot = 1; slot < ADVFS_TD_TAGS_PG; slot++) {
			const advfs_tag_record_t *tr = &tdir.tMapA[slot];
			advfs_mcell_id_t          mcid;

			if ((tr->u.inuse.seqNo & ADVFS_TD_IN_USE) == 0)
				continue;
			mcid = tr->u.inuse.bfMCId;
			if (tr->u.inuse.vdIndex != 1 ||
			    walk_mcells(ctx, bmt_blk, bmt_pgs,
			    pg * ADVFS_TD_TAGS_PG + slot, &mcid, live) != NULL)
				return false;
		}
	}
	return true;
}

/*
 * repair_orphan_mcells -- zero BMT mcells that no file reaches.
 *
 * An orphan has a tag number but is neither the primary mcell of an
 * in-use tag nor on the extent chain of one.  If any file cannot be
 * followed to its end, nothing is zeroed: the mcells that look lost may
 * be the rest of that file.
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
	static uint8_t   live[FSCK_MAX_BMT_PAGES * ADVFS_BSPG_CELLS];
	advfs_bmt_page_t bmt_pg;
	uint32_t         tagdir_blk, tagdir_pgs, bmt_blk, bmt_pgs;
	uint32_t         bmt_pg_num, cell;

	if (!get_tagdir(ctx, &tagdir_blk, &tagdir_pgs) ||
	    !get_bmt(ctx, &bmt_blk, &bmt_pgs))
		return;

	memset(live, 0, sizeof(live));
	if (!mark_live_mcells(ctx, tagdir_blk, tagdir_pgs, bmt_blk, bmt_pgs,
	    live)) {
		fsck_err("repair: some files cannot be followed to their last"
		    " mcell, orphan mcells are left alone");
		return;
	}

	for (bmt_pg_num = 0; bmt_pg_num < bmt_pgs &&
	    bmt_pg_num < FSCK_MAX_BMT_PAGES; bmt_pg_num++) {
		bool page_dirty = false;

		if (read_blk(&ctx->io, bmt_blk + bmt_pg_num,
		    &bmt_pg, sizeof(bmt_pg)) != 0)
			break;
		if (advfs_bmt_page_validate(&bmt_pg) != ADVFS_E_OK)
			break;

		for (cell = 0; cell < ADVFS_BSPG_CELLS; cell++) {
			advfs_mcell_t *mc = &bmt_pg.bsMCA[cell];

			if (mc->tag.num == 0 ||
			    live[bmt_pg_num * ADVFS_BSPG_CELLS + cell])
				continue;
			/* Extended attributes are in a chain of their own,
			 * which mark_live_mcells() does not follow */
			if (mc_rec_body(mc, ADVFS_BSR_PROPLIST_HEAD, 0) ||
			    mc_rec_body(mc, ADVFS_BSR_PROPLIST_DATA, 0))
				continue;
			/* Not a tag of this directory, or its anchor */
			if (mc->tag.num / ADVFS_TD_TAGS_PG >= tagdir_pgs ||
			    mc->tag.num % ADVFS_TD_TAGS_PG == 0)
				continue;

			fsck_fixed(
			    "BMT pg %u cell %u tag %u: orphan (no file"
			    " reaches it) — zeroing mcell",
			    bmt_pg_num, cell, mc->tag.num);

			memset(mc, 0, sizeof(*mc));
			page_dirty = true;
		}

		if (page_dirty &&
		    write_blk(ctx->fd, bmt_blk + bmt_pg_num,
		    &bmt_pg, sizeof(bmt_pg)) != 0)
			fsck_err(
			    "repair_orphan_mcells: write BMT pg %u failed",
			    bmt_pg_num);
	}
}

/* ------------------------------------------------------------------ */
/* Repair R1 — Free list rebuild                                      */
/* ------------------------------------------------------------------ */

/*
 * repair_freelist -- rebuild tag directory free list from scratch.
 *
 * For each page:
 *   1. Count in-use and dead slots → set numAllocTMaps, numDeadTMaps.
 *   2. Enumerate non-in-use, non-dead slots; link them as a chain.
 *   3. Set nextFreeMap in the page header and, on page 0, the anchor in
 *      slot 0 to the first free slot.
 *
 * Writes page back only if anything changed.
 * Idempotent: re-running on an already-correct image produces 0 writes.
 */
static void
repair_freelist(fsck_ctx_t *ctx)
{
	advfs_tdir_pg_t tdir;
	uint32_t        tagdir_blk, tagdir_pgs, pg;

	if (!get_tagdir(ctx, &tagdir_blk, &tagdir_pgs))
		return;

	for (pg = 0; pg < tagdir_pgs; pg++) {
		bool     page_dirty  = false;
		uint32_t page_blk    = tagdir_blk + pg;
		uint16_t in_use_cnt  = 0;
		uint16_t dead_cnt    = 0;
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
			if (tr->u.free_slot.seqNo == ADVFS_TD_DEAD_SLOT) {
				dead_cnt++;
				continue;
			}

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
		if (pg == 0 &&
		    tdir.tMapA[0].u.anchor.freeListHead != first_free) {
			tdir.tMapA[0].u.anchor.freeListHead = first_free;
			page_dirty = true;
		}
		if (tdir.tpPgHdr.numAllocTMaps != in_use_cnt + dead_cnt ||
		    tdir.tpPgHdr.numDeadTMaps != dead_cnt) {
			tdir.tpPgHdr.numAllocTMaps =
			    (uint16_t)(in_use_cnt + dead_cnt);
			tdir.tpPgHdr.numDeadTMaps = dead_cnt;
			page_dirty = true;
		}

		if (page_dirty)
			fsck_fixed(
			    "tagdir pg %u: free list rebuilt, %u in-use slots",
			    pg, in_use_cnt);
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
 * repair_sbm -- ensure the SBM has all provably-allocated bits set.
 *
 * Adds the bits of the reserved bitfiles and the fixed blocks to every
 * bitmap page and never clears one: allocations of user files are not
 * looked at here.
 *
 * Nothing is written if the SBM extent runs into other metadata. The page
 * checksum cannot tell whether a page is a bitmap page: the kernel module
 * does not update it when it allocates.
 * Idempotent: a correct SBM is not written.
 */
static void
repair_sbm(fsck_ctx_t *ctx)
{
	uint32_t old[ADVFS_PGSZ / sizeof(uint32_t)];
	uint32_t sbm[ADVFS_PGSZ / sizeof(uint32_t)];
	uint32_t sbm_blk, sbm_pgs, blk, cnt, cell, pg;
	size_t   i;

	if (load_rbmt(ctx) != 0 ||
	    rsvd_extent(ctx, FSCK_BFM_SBM, &sbm_blk, &sbm_pgs) != 1)
		return;
	if (sbm_overlap(ctx, sbm_blk, sbm_pgs)) {
		fsck_err("repair: SBM extent is damaged, not writing to it");
		return;
	}

	for (pg = 0; pg < sbm_pgs; pg++) {
		if (read_blk(&ctx->io, sbm_blk + pg, old, sizeof(old)) != 0)
			continue;
		memcpy(sbm, old, sizeof(sbm));

		for (i = 0; i < FSCK_FIXED_BLKS; i++)
			sbm_set_run(sbm, pg, fsck_fixed_blk[i], 1);
		for (cell = 0; cell < FSCK_BFM_RSVD; cell++) {
			if (rsvd_extent(ctx, cell, &blk, &cnt) == 1)
				sbm_set_run(sbm, pg, blk, cnt);
		}
		if (memcmp(sbm, old, sizeof(sbm)) == 0)
			continue;

		sbm[1] = sbm_xor(sbm);
		fsck_fixed(
		    "SBM block %u: missing allocations detected — rewriting"
		    " bitmap (XOR=0x%08X)", sbm_blk + pg, sbm[1]);
		if (write_blk(ctx->fd, sbm_blk + pg, sbm, sizeof(sbm)) != 0)
			fsck_err("repair_sbm: write SBM block %u failed",
			    sbm_blk + pg);
	}
}

/* ------------------------------------------------------------------ */
/* usage                                                               */
/* ------------------------------------------------------------------ */

static void
usage(const char *prog)
{
	fprintf(stderr,
	    "Usage: %s <image>\n"
	    "\n"
	    "Checks the volume and writes nothing. It can wrongly report a volume with\n"
	    "more than about 500 files as damaged.\n"
	    "\n"
	    "--repair is disabled until the new fsck is in.\n"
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

	/*
	 * Argument parsing: <image>. --repair is refused wherever it is.
	 */
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--repair") == 0) {
			fprintf(stderr, "fsck_advfs: --repair is disabled until"
			    " the new fsck is in, nothing was written\n");
			return 2;
		}
	}
	if (argc != 2) {
		usage(argv[0]);
		return 2;
	}
	imgpath = argv[1];

	memset(&ctx, 0, sizeof(ctx));
	ctx.imgpath    = imgpath;
	ctx.stgCluster = ADVFS_PGSZ_IN_BLKS;	/* safe default (=16) */

	ctx.fd = open(ctx.imgpath, O_RDONLY);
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

	/* ---- Repair pass (disabled) ---- */
	if (g_repair && (load_rbmt(&ctx) != 0 ||
	    advfs_bmt_page_validate(&ctx.rbmt) != ADVFS_E_OK)) {
		/* It says where everything else is */
		fsck_err("repair: RBMT page 0 is damaged, nothing is written");
	} else if (g_repair) {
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
	fprintf(stdout, "Note: this check can wrongly report a volume with more than"
	    " about 500 files as damaged.\n");
	return 1;
}
