/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_regress_001 -- regression test for reviewer finding R2
 *
 * Bug (R2): advfs_bmt_walk_chain originally allocated advfs_bmt_page_t
 * (8 KiB) on the stack inside the function.  On NetBSD the kernel stack
 * is 8 KiB; one 8 KiB local variable leaves zero headroom and causes a
 * stack overflow on the first function call from any non-leaf context.
 *
 * Fix (see lib/extract-stage1, commit fee6103+): the function signature
 * was changed to require a caller-provided buffer:
 *
 *   int advfs_bmt_walk_chain(..., advfs_bmt_page_t *pg_buf);
 *
 * The caller controls allocation -- stack in userspace, kmem_alloc
 * in kernel.  This test verifies:
 *   1. The function signature compiles with the pg_buf parameter.
 *   2. Basic behavioral properties hold with the new API.
 *   3. A walk on a synthetic one-cell chain succeeds end-to-end.
 *
 * Bug found: reviewer R2, lib/extract-stage1, 2026-03-08
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "unity.h"

#include "advfs/ods.h"
#include "advfs/ods_validate.h"
#include "advfs/advfs_errno.h"
#include "advfs_bmt.h"

/* ------------------------------------------------------------------ */
/* Minimal memory-backed I/O (same pattern as test_lib.c)             */
/* ------------------------------------------------------------------ */

struct mem_ctx {
	const uint8_t *data;
	size_t         size;
};

static int
mem_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	const struct mem_ctx *m = (const struct mem_ctx *)ctx;
	if (len == 0 || off + len > m->size)
		return ADVFS_E_IO;
	memcpy(buf, m->data + off, len);
	return ADVFS_E_OK;
}

static void
mem_io_init(advfs_io_ops_t *io, struct mem_ctx *ctx,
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
/* Unity setUp / tearDown                                             */
/* ------------------------------------------------------------------ */

void setUp(void) {}
void tearDown(void) {}

/* ------------------------------------------------------------------ */
/* Regression tests                                                   */
/* ------------------------------------------------------------------ */

static int
noop_cb(const advfs_mcell_t *mc, uint32_t pg, uint32_t cell, void *arg)
{
	(void)mc; (void)pg; (void)cell; (void)arg;
	return ADVFS_E_OK;
}

/*
 * R2_1: single-cell chain on a valid synthetic page -> ADVFS_E_OK.
 *
 * This verifies the walk terminates correctly when nextVdIndex == 0
 * (end of chain) on the very first cell.  It also confirms the
 * function works without crashing in userspace (where the stack is
 * large enough to absorb the internal 8 KiB frame).
 */
void
test_walk_chain_single_cell_succeeds(void)
{
	advfs_bmt_page_t  pg;
	advfs_bmt_page_t  pg_buf;
	struct mem_ctx    ctx;
	advfs_io_ops_t    io;
	int               rc;

	memset(&pg, 0, sizeof(pg));
	pg.megaVersion  = 4U;
	pg.pageId       = 0U;
	pg.freeMcellCnt = 0U;
	/* Cell 0: nextVdIndex=0 -> end of chain; bsMR0 all zero (NIL rec) */

	mem_io_init(&io, &ctx, &pg, sizeof(pg));

	rc = advfs_bmt_walk_chain(&io, 0U, 0U, 0U,
	    noop_cb, NULL, 64U, &pg_buf);

	TEST_ASSERT_EQUAL_INT(ADVFS_E_OK, rc);
}

/*
 * R2_2: corrupt megaVersion (> LAST_VALID_FS_VERSION=4) -> error
 * returned before any cell is visited.
 */
void
test_walk_chain_corrupt_version_returns_error(void)
{
	advfs_bmt_page_t  pg;
	advfs_bmt_page_t  pg_buf;
	struct mem_ctx    ctx;
	advfs_io_ops_t    io;
	int               rc;

	memset(&pg, 0, sizeof(pg));
	pg.megaVersion = 31U; /* > LAST_VALID_FS_VERSION */

	mem_io_init(&io, &ctx, &pg, sizeof(pg));

	rc = advfs_bmt_walk_chain(&io, 0U, 0U, 0U,
	    noop_cb, NULL, 64U, &pg_buf);

	TEST_ASSERT(rc != ADVFS_E_OK);
}

/*
 * R2_3: max_depth=0 on a two-cell chain -> ADVFS_E_CORRUPT on first hop.
 *
 * Verifies the depth limit is enforced at depth >= max_depth.  With
 * max_depth=0, the depth check fires after the first cell is visited.
 */
static int g_visit_count;

static int
count_cb(const advfs_mcell_t *mc, uint32_t pg, uint32_t cell, void *arg)
{
	(void)mc; (void)pg; (void)cell; (void)arg;
	g_visit_count++;
	return ADVFS_E_OK;
}

void
test_walk_chain_depth_zero_rejects_hop(void)
{
	advfs_bmt_page_t  pg;
	advfs_bmt_page_t  pg_buf;
	struct mem_ctx    ctx;
	advfs_io_ops_t    io;
	int               rc;

	memset(&pg, 0, sizeof(pg));
	pg.megaVersion = 4U;
	pg.pageId      = 0U;
	/* Cell 0 -> cell 1 */
	pg.bsMCA[0].nextVdIndex   = 1U;
	pg.bsMCA[0].nextMCId.cell = 1U;
	pg.bsMCA[0].nextMCId.page = 0U;
	/* Cell 1 -> end */
	pg.bsMCA[1].nextVdIndex   = 0U;

	mem_io_init(&io, &ctx, &pg, sizeof(pg));

	g_visit_count = 0;
	rc = advfs_bmt_walk_chain(&io, 0U, 0U, 0U,
	    count_cb, NULL, 0U, &pg_buf);

	TEST_ASSERT_EQUAL_INT(ADVFS_E_CORRUPT, rc);
	/* Cell 0 visited then depth check fires -- only 1 visit */
	TEST_ASSERT_EQUAL_INT(1, g_visit_count);
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int
main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_walk_chain_single_cell_succeeds);
	RUN_TEST(test_walk_chain_corrupt_version_returns_error);
	RUN_TEST(test_walk_chain_depth_zero_rejects_hop);
	return UNITY_END();
}
