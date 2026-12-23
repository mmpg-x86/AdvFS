/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_lib -- unit tests for lib/advfs (advfs_bmt + advfs_extents)
 *             using Unity test framework
 *
 * Suite A: advfs_mcell_find_rec   (synthetic mcell, no image needed)
 * Suite B: advfs_bmt_walk_chain   (synthetic for edge cases, image for happy)
 * Suite C: advfs_extent_resolve   (synthetic second-extent, image for real)
 * Suite D: advfs_bmt_read_page    (image)
 *
 * Exit 0 = all pass, 77 = image not found (skip), 1 = any failure.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#include "unity.h"

#include "advfs/ods.h"
#include "advfs/ods_validate.h"
#include "advfs/advfs_errno.h"
#include "advfs_bmt.h"
#include "advfs_extents.h"
#include "advfs_io_posix.h"

#ifndef IMAGES_DIR
#define IMAGES_DIR "../../tests/images"
#endif

#define TEST_IMAGE  IMAGES_DIR "/clean_8m.img"

/* Image fd and io backend — set up in main() if image is available */
static int            g_fd = -1;
static advfs_io_ops_t g_img_io;

/* ------------------------------------------------------------------ */
/* Memory-backed I/O for synthetic tests                              */
/* ------------------------------------------------------------------ */

struct mem_io_ctx {
	const uint8_t *data;
	size_t         size;
};

static int
mem_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	const struct mem_io_ctx *m = (const struct mem_io_ctx *)ctx;
	if (len == 0 || off + len > m->size)
		return ADVFS_E_IO;
	memcpy(buf, m->data + off, len);
	return ADVFS_E_OK;
}

static void
mem_io_init(advfs_io_ops_t *io, struct mem_io_ctx *ctx,
    const void *data, size_t size)
{
	ctx->data  = (const uint8_t *)data;
	ctx->size  = size;
	io->read   = mem_read;
	io->write  = NULL;
	io->flush  = NULL;
	io->ctx    = ctx;
}

/* ------------------------------------------------------------------ */
/* Helpers: build synthetic BMT pages                                 */
/* ------------------------------------------------------------------ */

static void
make_bmt_page(advfs_bmt_page_t *pg, uint32_t page_id, uint32_t version)
{
	memset(pg, 0, sizeof(*pg));
	pg->megaVersion  = (uint32_t)(version & 0x1FU);
	pg->pageId       = page_id;
	pg->freeMcellCnt = 0;
}

static void
make_nil_cell(advfs_mcell_t *mc)
{
	memset(mc->bsMR0, 0, sizeof(mc->bsMR0));
}

/* chain_cell: cell points to next_cell on the same page (pg=0) */
static void
chain_cell(advfs_mcell_t *mc, uint32_t next_cell)
{
	make_nil_cell(mc);
	mc->nextVdIndex   = 1;
	mc->nextMCId.cell = (uint32_t)(next_cell & 0x1FU);
	mc->nextMCId.page = 0;
}

static void
end_cell(advfs_mcell_t *mc)
{
	make_nil_cell(mc);
	mc->nextVdIndex = 0;
}

/*
 * write_rec: write a packed record header into mc->bsMR0 at byte offset.
 * Returns next available offset after this record.
 */
static size_t
write_rec(advfs_mcell_t *mc, size_t off, uint16_t bcnt,
    uint8_t type, const void *body, size_t body_len)
{
	uint8_t *p = mc->bsMR0 + off;
	p[0] = (uint8_t)(bcnt & 0xFFU);
	p[1] = (uint8_t)((bcnt >> 8) & 0xFFU);
	p[2] = type;
	p[3] = 0;
	if (body != NULL && body_len > 0)
		memcpy(p + 4, body, body_len);
	return off + ((size_t)((bcnt + 3U) & ~3U));
}

struct xt_entry { uint32_t fob; uint32_t vdblk; };

/*
 * write_xtnts_rec: write a BSR_XTNTS record into mc->bsMR0 at offset 0.
 * n_extents: number of data extents (max ADVFS_BMT_XTNTS-1 = 1 for primary).
 * A terminator entry is appended automatically.
 *
 * On-disk layout (bCnt = 4 header + 74 body = 78 bytes):
 *   raw[0..3]   : advfs_mcell_rec_t header (bCnt=78 LE, type=1, version=0)
 *   raw[4..7]   : type (uint32)               advfs_extent_rec_t +0
 *   raw[8..11]  : chainVdIndex (uint32)                          +4
 *   raw[12..15] : chainMCId (4 bytes)                            +8
 *   raw[16..19] : rsvd1 (uint32)                                 +12
 *   raw[20..23] : rsvd2 (4 bytes)                                +16
 *   raw[24..27] : blksPerPage (uint32)                           +20
 *   raw[28..31] : segmentSize (uint32)                           +24
 *   raw[32..39] : delLink (8 bytes)                              +28
 *   raw[40..57] : delRst (18 bytes)                              +36
 *   raw[58..77] : firstXtnt (20 bytes):                          +54
 *     raw[58..59]: mcellCnt (uint16)
 *     raw[60..61]: xCnt (uint16)
 *     raw[62..69]: bsXA[0] bfPage(uint32) + vdBlk(uint32)
 *     raw[70..77]: bsXA[1] terminator
 */
static void
write_xtnts_rec(advfs_mcell_t *mc, const struct xt_entry *extents,
    uint32_t n_extents)
{
	uint8_t  raw[80];   /* 78 bytes used, padded to 80 */
	uint32_t xcnt  = n_extents + 1U; /* data + terminator */
	uint32_t i;

	memset(raw, 0, sizeof(raw));

	/* rec header at raw[0..3]: bCnt=78 LE (4 hdr + 74 body), type=BSR_XTNTS=1 */
	raw[0] = 78U;
	raw[1] = 0U;
	raw[2] = (uint8_t)ADVFS_BSR_XTNTS;
	raw[3] = 0U;

	/* mcellCnt at raw[58..59], xCnt at raw[60..61] */
	raw[58] = 1U;
	raw[59] = 0U;
	raw[60] = (uint8_t)(xcnt & 0xFFU);
	raw[61] = (uint8_t)((xcnt >> 8) & 0xFFU);

	/* bsXA[i] at raw[62 + i*8] */
	for (i = 0; i < n_extents && i < ADVFS_BMT_XTNTS; i++) {
		size_t   base  = 62U + (size_t)i * 8U;
		uint32_t fob   = extents[i].fob;
		uint32_t vdblk = extents[i].vdblk;
		if (base + 8U > sizeof(raw))
			break;
		raw[base+0] = (uint8_t)(fob   & 0xFFU);
		raw[base+1] = (uint8_t)((fob   >>  8) & 0xFFU);
		raw[base+2] = (uint8_t)((fob   >> 16) & 0xFFU);
		raw[base+3] = (uint8_t)((fob   >> 24) & 0xFFU);
		raw[base+4] = (uint8_t)(vdblk & 0xFFU);
		raw[base+5] = (uint8_t)((vdblk >>  8) & 0xFFU);
		raw[base+6] = (uint8_t)((vdblk >> 16) & 0xFFU);
		raw[base+7] = (uint8_t)((vdblk >> 24) & 0xFFU);
	}
	/* Terminator at bsXA[n_extents]: bfPage = last_fob+len, vdBlk = XTNT_TERM */
	{
		size_t   tbase = 62U + (size_t)n_extents * 8U;
		uint32_t tfob  = (n_extents > 0) ?
		    extents[n_extents - 1U].fob + 16U : 0U;
		uint32_t term  = ADVFS_XTNT_TERM;
		if (tbase + 8U <= sizeof(raw)) {
			raw[tbase+0] = (uint8_t)(tfob & 0xFFU);
			raw[tbase+1] = (uint8_t)((tfob >>  8) & 0xFFU);
			raw[tbase+2] = (uint8_t)((tfob >> 16) & 0xFFU);
			raw[tbase+3] = (uint8_t)((tfob >> 24) & 0xFFU);
			raw[tbase+4] = (uint8_t)(term & 0xFFU);
			raw[tbase+5] = (uint8_t)((term >>  8) & 0xFFU);
			raw[tbase+6] = (uint8_t)((term >> 16) & 0xFFU);
			raw[tbase+7] = (uint8_t)((term >> 24) & 0xFFU);
		}
	}
	memcpy(mc->bsMR0, raw, 78U);
}

/* ------------------------------------------------------------------ */
/* Unity setUp / tearDown                                             */
/* ------------------------------------------------------------------ */

void setUp(void) {}
void tearDown(void) {}

/* ================================================================== */
/* Suite A: advfs_mcell_find_rec                                      */
/* ================================================================== */

/* A1: type present → TEST_ASSERT_NOT_NULL */
void
test_mcell_find_rec_type_present(void)
{
	advfs_mcell_t mc;
	const advfs_mcell_rec_t *rec;

	memset(&mc, 0, sizeof(mc));
	write_rec(&mc, 0, 8U, (uint8_t)ADVFS_BSR_XTNTS, NULL, 0U);
	rec = advfs_mcell_find_rec(&mc, ADVFS_BSR_XTNTS);
	TEST_ASSERT_NOT_NULL(rec);
}

/* A2: type not present → TEST_ASSERT_NULL */
void
test_mcell_find_rec_type_absent(void)
{
	advfs_mcell_t mc;
	const advfs_mcell_rec_t *rec;

	memset(&mc, 0, sizeof(mc));
	write_rec(&mc, 0, 8U, (uint8_t)ADVFS_BSR_ATTR, NULL, 0U);
	rec = advfs_mcell_find_rec(&mc, ADVFS_BSR_XTNTS);
	TEST_ASSERT_NULL(rec);
}

/* A3: bCnt == 0 → terminates cleanly, returns NULL */
void
test_mcell_find_rec_zero_bcnt(void)
{
	advfs_mcell_t mc;
	const advfs_mcell_rec_t *rec;

	memset(&mc, 0, sizeof(mc));
	mc.bsMR0[0] = 0U;              /* bCnt LE byte 0 = 0 */
	mc.bsMR0[1] = 0U;              /* bCnt LE byte 1 = 0 */
	mc.bsMR0[2] = (uint8_t)ADVFS_BSR_XTNTS; /* type = target type */
	mc.bsMR0[3] = 0U;

	rec = advfs_mcell_find_rec(&mc, ADVFS_BSR_XTNTS);
	/* bcnt=0 < 4 → loop breaks before returning a match */
	TEST_ASSERT_NULL(rec);
}

/* A4: second record found when first type does not match */
void
test_mcell_find_rec_second_record(void)
{
	advfs_mcell_t mc;
	const advfs_mcell_rec_t *rec;
	size_t off;

	memset(&mc, 0, sizeof(mc));
	off = write_rec(&mc, 0,   8U, (uint8_t)ADVFS_BSR_ATTR,  NULL, 0U);
	      write_rec(&mc, off, 8U, (uint8_t)ADVFS_BSR_XTNTS, NULL, 0U);

	rec = advfs_mcell_find_rec(&mc, ADVFS_BSR_XTNTS);
	TEST_ASSERT_NOT_NULL(rec);
	/* Verify it is the SECOND record by checking its byte offset > 0 */
	TEST_ASSERT(((const uint8_t *)(const void *)rec) > mc.bsMR0);
}

/* ================================================================== */
/* Suite B: advfs_bmt_walk_chain                                      */
/* ================================================================== */

static int g_walk_visits;

static int
walk_count_cb(const advfs_mcell_t *mc, uint32_t pg,
    uint32_t cell, void *arg)
{
	(void)mc; (void)pg; (void)cell; (void)arg;
	g_walk_visits++;
	return ADVFS_E_OK;
}

/* B1: max_depth=1 on chain of 3 → ADVFS_E_CORRUPT before cell 2 */
void
test_walk_chain_max_depth(void)
{
	advfs_bmt_page_t  pg;
	struct mem_io_ctx ctx;
	advfs_io_ops_t    io;
	int               rc;

	make_bmt_page(&pg, 0U, 4U);
	chain_cell(&pg.bsMCA[0], 1U);
	chain_cell(&pg.bsMCA[1], 2U);
	end_cell  (&pg.bsMCA[2]);
	mem_io_init(&io, &ctx, &pg, sizeof(pg));

	g_walk_visits = 0;
	{
		advfs_bmt_page_t walk_buf;
		rc = advfs_bmt_walk_chain(&io, 0U, 0U, 0U,
		    walk_count_cb, NULL, 1U, &walk_buf);
	}

	TEST_ASSERT_EQUAL_INT(ADVFS_E_CORRUPT, rc);
	/* Cell 0 visited (depth=0 < 1, hop), cell 1 visited (depth=1 >= 1, error) */
	TEST_ASSERT_EQUAL_INT(2, g_walk_visits);
}

/* B2: corrupt BMT megaVersion → error returned immediately */
void
test_walk_chain_corrupt_magic(void)
{
	advfs_bmt_page_t  pg;
	struct mem_io_ctx ctx;
	advfs_io_ops_t    io;
	int               rc;

	/* megaVersion 31 > LAST_VALID_FS_VERSION=4 → ADVFS_E_BAD_VERSION */
	make_bmt_page(&pg, 0U, 31U);
	end_cell(&pg.bsMCA[0]);
	mem_io_init(&io, &ctx, &pg, sizeof(pg));

	g_walk_visits = 0;
	{
		advfs_bmt_page_t walk_buf;
		rc = advfs_bmt_walk_chain(&io, 0U, 0U, 0U,
		    walk_count_cb, NULL, 64U, &walk_buf);
	}

	TEST_ASSERT_EQUAL_INT(ADVFS_E_BAD_VERSION, rc);
	TEST_ASSERT_EQUAL_INT(0, g_walk_visits);
}

/* B3: happy path on real image — RBMT cells 0-6 all succeed */
void
test_walk_chain_rbmt_cells(void)
{
	uint32_t i;
	int      rc;

	for (i = 0U; i < 7U; i++) {
		g_walk_visits = 0;
		advfs_bmt_page_t walk_buf;
		rc = advfs_bmt_walk_chain(&g_img_io, MSFS_RESERVED_BLKS,
		    0U, i, walk_count_cb, NULL, 64U, &walk_buf);
		TEST_ASSERT_EQUAL_INT(ADVFS_E_OK, rc);
		TEST_ASSERT(g_walk_visits >= 1);
	}
}

/* B4: max_depth=2 on chain of 4 cells → depth exceeded at cell 3 */
void
test_walk_chain_max_depth2(void)
{
	advfs_bmt_page_t  pg;
	struct mem_io_ctx ctx;
	advfs_io_ops_t    io;
	advfs_bmt_page_t  walk_buf;
	int               rc;

	make_bmt_page(&pg, 0U, 4U);
	chain_cell(&pg.bsMCA[0], 1U);
	chain_cell(&pg.bsMCA[1], 2U);
	chain_cell(&pg.bsMCA[2], 3U);
	end_cell  (&pg.bsMCA[3]);
	mem_io_init(&io, &ctx, &pg, sizeof(pg));

	g_walk_visits = 0;
	rc = advfs_bmt_walk_chain(&io, 0U, 0U, 0U,
	    walk_count_cb, NULL, 2U, &walk_buf);

	/* max_depth=2: cell 0 ok, cell 1 ok, cell 2 is depth=2 → error */
	TEST_ASSERT_EQUAL_INT(ADVFS_E_CORRUPT, rc);
	TEST_ASSERT(g_walk_visits >= 2);
}

/* ================================================================== */
/* Suite C: advfs_extent_resolve                                      */
/* ================================================================== */

/* C1: fob that exists → correct vdblk returned (non-zero) */
void
test_extent_resolve_fob_exists(void)
{
	advfs_bmt_page_t pg_buf;
	uint32_t vdblk = 0;
	int      rc;

	rc = advfs_extent_resolve(&g_img_io, MSFS_RESERVED_BLKS,
	    0U, 2U, &pg_buf, 0U, &vdblk);
	TEST_ASSERT_EQUAL_INT(ADVFS_E_OK, rc);
	TEST_ASSERT(vdblk != 0U);
}

/* C2: fob that does not exist → ADVFS_E_NOENT */
void
test_extent_resolve_fob_noent(void)
{
	advfs_bmt_page_t pg_buf;
	uint32_t vdblk = 0;
	int      rc;

	rc = advfs_extent_resolve(&g_img_io, MSFS_RESERVED_BLKS,
	    0U, 2U, &pg_buf, 0xFFFF0000U, &vdblk);
	TEST_ASSERT_EQUAL_INT(ADVFS_E_NOENT, rc);
}

/*
 * C3: fob in second extent entry (synthetic two-cell chain).
 *
 * Cell 0 → cell 1: BSR_XTNTS covers fob 0..15 → vdblk 100
 * Cell 1 → end:    BSR_XTNTS covers fob 16..31 → vdblk 200
 * Resolving fob 17 → vdblk 200 + (17-16) = 201.
 */
void
test_extent_resolve_second_extent(void)
{
	advfs_bmt_page_t  pg;
	struct mem_io_ctx ctx;
	advfs_io_ops_t    io;
	struct xt_entry   xt;
	uint32_t          vdblk = 0;
	int               rc;

	make_bmt_page(&pg, 0U, 4U);

	chain_cell(&pg.bsMCA[0], 1U);
	xt.fob = 0U; xt.vdblk = 100U;
	write_xtnts_rec(&pg.bsMCA[0], &xt, 1U);

	end_cell(&pg.bsMCA[1]);
	xt.fob = 16U; xt.vdblk = 200U;
	write_xtnts_rec(&pg.bsMCA[1], &xt, 1U);

	mem_io_init(&io, &ctx, &pg, sizeof(pg));

	{
		advfs_bmt_page_t pg_buf;
		rc = advfs_extent_resolve(&io, 0U, 0U, 0U, &pg_buf, 17U, &vdblk);
	}
	TEST_ASSERT_EQUAL_INT(ADVFS_E_OK, rc);
	TEST_ASSERT_EQUAL_UINT32(201U, vdblk);
}

/* ================================================================== */
/* Suite D: advfs_bmt_read_page                                       */
/* ================================================================== */

/* D1: block beyond image size → I/O error, no crash */
void
test_bmt_read_page_beyond_size(void)
{
	advfs_bmt_page_t  pg;
	struct mem_io_ctx ctx;
	advfs_io_ops_t    io;
	int               rc;
	uint8_t           tiny[16]; /* < ADVFS_PGSZ */

	memset(tiny, 0, sizeof(tiny));
	mem_io_init(&io, &ctx, tiny, sizeof(tiny));

	rc = advfs_bmt_read_page(&io, 0U, &pg);
	TEST_ASSERT(rc != ADVFS_E_OK);
}

/* D2: block 32 on known-good image → valid megaVersion, pageId 0 */
void
test_bmt_read_page_rbmt(void)
{
	advfs_bmt_page_t pg;
	int              rc;

	rc = advfs_bmt_read_page(&g_img_io, MSFS_RESERVED_BLKS, &pg);
	TEST_ASSERT_EQUAL_INT(ADVFS_E_OK, rc);
	TEST_ASSERT(pg.megaVersion == 3U || pg.megaVersion == 4U);
	TEST_ASSERT_EQUAL_UINT32(0U, pg.pageId);
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int
main(void)
{
	int image_ok;

	g_fd = open(TEST_IMAGE, O_RDONLY);
	image_ok = (g_fd >= 0);
	if (image_ok)
		advfs_io_posix_init(&g_img_io, &g_fd);
	else
		fprintf(stderr,
		    "test_lib: %s not found — image tests skipped\n",
		    TEST_IMAGE);

	UNITY_BEGIN();

	/* Suite A: always run (no image needed) */
	RUN_TEST(test_mcell_find_rec_type_present);
	RUN_TEST(test_mcell_find_rec_type_absent);
	RUN_TEST(test_mcell_find_rec_zero_bcnt);
	RUN_TEST(test_mcell_find_rec_second_record);

	/* Suite B */
	RUN_TEST(test_walk_chain_max_depth);
	RUN_TEST(test_walk_chain_corrupt_magic);
	RUN_TEST(test_walk_chain_max_depth2);
	if (image_ok)
		RUN_TEST(test_walk_chain_rbmt_cells);

	/* Suite C */
	if (image_ok) {
		RUN_TEST(test_extent_resolve_fob_exists);
		RUN_TEST(test_extent_resolve_fob_noent);
	}
	RUN_TEST(test_extent_resolve_second_extent);

	/* Suite D */
	RUN_TEST(test_bmt_read_page_beyond_size);
	if (image_ok)
		RUN_TEST(test_bmt_read_page_rbmt);

	if (g_fd >= 0)
		close(g_fd);

	return UNITY_END();
}
