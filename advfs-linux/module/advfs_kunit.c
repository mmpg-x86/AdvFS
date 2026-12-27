// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the functions that need no disk. They are part of the module
 * if it is built with CONFIG_ADVFS_KUNIT_TEST=y, and run when it is loaded.
 * tests/vm/kunit.sh looks at the results.
 */

#include <kunit/test.h>

#include "advfs_internal.h"
#include "blk5_vectors.h"
#include "cell5_vectors.h"
#include "log5_vectors.h"
#include "hdr5_vectors.h"
#include "tree5_vectors.h"
#include "map5_vectors.h"
#include "index5_vectors.h"
#include "edit5_vectors.h"
#include "newvol5_vectors.h"
#include "quota5_vectors.h"
#include "units_vectors.h"

/* ------------------------------------------------------------------ */
/* Block sizes                                                        */
/* ------------------------------------------------------------------ */

static void advfs_test_units(struct kunit *test)
{
	struct advfs_sb_info *sbi;
	size_t i;

	sbi = kunit_kzalloc(test, sizeof(*sbi), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sbi);

	for (i = 0; i < ARRAY_SIZE(units_vectors); i++) {
		const struct units_vector *v = &units_vectors[i];
		u64 whole = round_down(v->bytes, 1ULL << v->bits);

		sbi->blk_bits = v->bits;
		KUNIT_EXPECT_EQ_MSG(test, advfs_to_blks(sbi, v->bytes),
		    v->down, "%u bits, %llu bytes", v->bits, v->bytes);
		KUNIT_EXPECT_EQ_MSG(test, advfs_to_blks_up(sbi, v->bytes),
		    v->up, "%u bits, %llu bytes", v->bits, v->bytes);
		KUNIT_EXPECT_EQ_MSG(test, advfs_to_bytes(sbi, v->down),
		    whole, "%u bits, %llu bytes", v->bits, v->bytes);
		KUNIT_EXPECT_EQ_MSG(test, advfs_to_sectors(sbi, v->down),
		    whole >> SECTOR_SHIFT, "%u bits, %llu bytes", v->bits,
		    v->bytes);
	}
}

/* ------------------------------------------------------------------ */
/* Block numbers and page numbers on disk                             */
/* ------------------------------------------------------------------ */

static void advfs_test_blk_disk(struct kunit *test)
{
	static const struct {
		advfs_blk_t	blk;
		uint32_t	disk;
		bool		mapped;
	} v[] = {
		{ 0, 0, true },
		{ 1, 1, true },
		{ 0x80000000, 0x80000000, true },
		{ 0xFFFFFFFD, 0xFFFFFFFD, true },	/* the last one */
		{ ADVFS_BLK_PERM_HOLE, 0xFFFFFFFE, false },
		{ ADVFS_BLK_NONE, 0xFFFFFFFF, false },
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(v); i++) {
		KUNIT_EXPECT_EQ(test, advfs_blk_to_disk(v[i].blk), v[i].disk);
		KUNIT_EXPECT_EQ(test, advfs_blk_from_disk(v[i].disk),
		    v[i].blk);
		KUNIT_EXPECT_EQ(test, advfs_blk_mapped(v[i].blk), v[i].mapped);
	}
	/* Blocks that only a version with 64 bits on disk can have */
	KUNIT_EXPECT_TRUE(test, advfs_blk_mapped(0xFFFFFFFE));
	KUNIT_EXPECT_TRUE(test, advfs_blk_mapped(0xFFFFFFFF));
	KUNIT_EXPECT_TRUE(test, advfs_blk_mapped(1ULL << 48));

	/* Those have no place in versions 3 and 4 */
	KUNIT_EXPECT_TRUE(test, advfs_blk_fits(0xFFFFFFFD));
	KUNIT_EXPECT_FALSE(test, advfs_blk_fits(0xFFFFFFFE));
	KUNIT_EXPECT_FALSE(test, advfs_blk_fits(0xFFFFFFFF));
	KUNIT_EXPECT_FALSE(test, advfs_blk_fits(1ULL << 32));
	KUNIT_EXPECT_FALSE(test, advfs_blk_fits((1ULL << 32) + 5));
	KUNIT_EXPECT_TRUE(test, advfs_blk_fits(ADVFS_BLK_PERM_HOLE));
	KUNIT_EXPECT_TRUE(test, advfs_blk_fits(ADVFS_BLK_NONE));
	KUNIT_EXPECT_TRUE(test, advfs_fob_fits(ADVFS_FOB_DISK_MAX));
	/* The same number as on disk where a machine word has 32 bits */
	KUNIT_EXPECT_EQ(test, advfs_fob_fits(ADVFS_FOB_END),
	    BITS_PER_LONG == 32);

	KUNIT_EXPECT_EQ(test, advfs_fob_to_disk(0), 0);
	KUNIT_EXPECT_EQ(test, advfs_fob_to_disk(ADVFS_FOB_DISK_MAX),
	    0xFFFFFFFF);
}

/* ------------------------------------------------------------------ */
/* The bitmap of versions 3 and 4                                     */
/* ------------------------------------------------------------------ */

/* Blocks that a page of the bitmap has bits for */
#define PG_BITS		65472U

static void advfs_test_sbm_chunk(struct kunit *test)
{
	/* The last page that a volume can use begins at LAST */
	const advfs_blk_t last = 65600ULL * PG_BITS;

	KUNIT_EXPECT_EQ(test, advfs_sbm_chunk(0, 1), 1);
	KUNIT_EXPECT_EQ(test, advfs_sbm_chunk(0, PG_BITS + 1), PG_BITS);
	KUNIT_EXPECT_EQ(test, advfs_sbm_chunk(PG_BITS - 1, 2), 1);
	KUNIT_EXPECT_EQ(test, advfs_sbm_chunk(PG_BITS, 2), 2);
	KUNIT_EXPECT_EQ(test, advfs_sbm_chunk(last - 1, U64_MAX), 1);
	KUNIT_EXPECT_EQ(test, advfs_sbm_chunk(last, U64_MAX), PG_BITS);
	KUNIT_EXPECT_EQ(test, advfs_sbm_chunk((1ULL << 40) * PG_BITS + 5,
	    U64_MAX), PG_BITS - 5);

	KUNIT_EXPECT_EQ(test, advfs_sbm_last_chunk(0, 1), 1);
	KUNIT_EXPECT_EQ(test, advfs_sbm_last_chunk(0, PG_BITS), PG_BITS);
	KUNIT_EXPECT_EQ(test, advfs_sbm_last_chunk(0, PG_BITS + 1), 1);
	KUNIT_EXPECT_EQ(test, advfs_sbm_last_chunk(PG_BITS - 2, 1), 1);
	KUNIT_EXPECT_EQ(test, advfs_sbm_last_chunk(last - 7, 10), 3);
	KUNIT_EXPECT_EQ(test, advfs_sbm_last_chunk(0,
	    (1ULL << 40) * PG_BITS + 5), 5);
}

/* ------------------------------------------------------------------ */
/* Lookups in an extent map                                           */
/* ------------------------------------------------------------------ */

static void advfs_test_lookup(struct kunit *test)
{
	/* 10 pages, a hole of 5, and a run that ends with the last page that
	 * a file can have */
	static const advfs_kern_extent_t e[] = {
		{ .bfPage = 0, .vdBlk = 1000, .vdIndex = 1 },
		{ .bfPage = 10, .vdBlk = ADVFS_BLK_NONE },
		{ .bfPage = 15, .vdBlk = 0xFFFFFFF0, .vdIndex = 2 },
		{ .bfPage = ADVFS_FOB_DISK_MAX, .vdBlk = ADVFS_BLK_NONE },
	};
	static const struct {
		advfs_fob_t	fob;
		uint32_t	behind;		/* result of advfs_xt_behind */
		int		at;		/* -1: not mapped */
	} v[] = {
		{ 0, 1, 0 },
		{ 9, 1, 0 },
		{ 10, 2, -1 },
		{ 14, 2, -1 },
		{ 15, 3, 2 },
		{ ADVFS_FOB_DISK_MAX - 1, 3, 2 },
		{ ADVFS_FOB_DISK_MAX, 4, -1 },
		{ ADVFS_FOB_END, 4, -1 },
	};
	struct advfs_xt_map *map;
	size_t i;

	KUNIT_EXPECT_NULL(test, advfs_kern_extent_lookup(NULL, 0));

	map = kunit_kzalloc(test, struct_size(map, e, ARRAY_SIZE(e)),
	    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, map);
	KUNIT_EXPECT_EQ(test, advfs_xt_behind(map, 0), 0);
	KUNIT_EXPECT_NULL(test, advfs_kern_extent_lookup(map, 0));

	map->count = ARRAY_SIZE(e);
	memcpy(map->e, e, sizeof(e));
	for (i = 0; i < ARRAY_SIZE(v); i++) {
		KUNIT_EXPECT_EQ_MSG(test, advfs_xt_behind(map, v[i].fob),
		    v[i].behind, "page %lu", v[i].fob);
		KUNIT_EXPECT_PTR_EQ_MSG(test,
		    advfs_kern_extent_lookup(map, v[i].fob),
		    v[i].at < 0 ? NULL :
		    (const advfs_kern_extent_t *)&map->e[v[i].at],
		    "page %lu", v[i].fob);
	}
}

/* ------------------------------------------------------------------ */
/* The volume header of version 5                                     */
/* ------------------------------------------------------------------ */

static void advfs_test_hdr5(struct kunit *test)
{
	advfs5_hdr_t *h = kunit_kcalloc(test, 2, sizeof(*h), GFP_KERNEL);
	size_t i;

	KUNIT_ASSERT_NOT_NULL(test, h);
	for (i = 0; i < ARRAY_SIZE(hdr5_order_vectors); i++)
		KUNIT_EXPECT_EQ_MSG(test, hdr5_order(&hdr5_order_vectors[i], h,
		    h + 1), hdr5_order_vectors[i].want, "case %zu", i);
	for (i = 0; i < ARRAY_SIZE(hdr5_feature_vectors); i++) {
		const char *why = hdr5_feature(&hdr5_feature_vectors[i], h,
		    h + 1);

		KUNIT_EXPECT_NULL_MSG(test, why, "features, case %zu: %s", i,
		    why);
	}
	for (i = 0; i < ARRAY_SIZE(hdr5_vectors); i++)
		KUNIT_EXPECT_EQ_MSG(test, hdr5_run(&hdr5_vectors[i], h),
		    hdr5_vectors[i].want, "%s", hdr5_vectors[i].name);

	for (i = 0; i < ARRAY_SIZE(hdr5_access_vectors); i++) {
		const struct hdr5_access_vector *v = &hdr5_access_vectors[i];

		hdr5_base(h);
		h->incompat = ADVFS_W64(v->incompat);
		h->ro_compat = ADVFS_W64(v->ro_compat);
		h->log_incompat = ADVFS_W64(v->log_incompat);
		KUNIT_EXPECT_EQ_MSG(test, advfs5_hdr_access(h, false),
		    v->clean, "case %zu", i);
		KUNIT_EXPECT_EQ_MSG(test, advfs5_hdr_access(h, true),
		    v->replay, "case %zu", i);
	}
}

/* ------------------------------------------------------------------ */
/* The header of metadata blocks of version 5                         */
/* ------------------------------------------------------------------ */

static void advfs_test_blk5(struct kunit *test)
{
	uint8_t *blk = kunit_kzalloc(test, 65536, GFP_KERNEL);
	uint32_t size;
	size_t i;

	KUNIT_ASSERT_NOT_NULL(test, blk);
	for (size = 4096; size <= 65536; size *= 4) {
		for (i = 0; i < ARRAY_SIZE(blk5_vectors); i++) {
			const struct blk5_vector *v = &blk5_vectors[i];

			KUNIT_EXPECT_EQ_MSG(test,
			    blk5_run(v, blk, size, false), v->want,
			    "%s, %u bytes", v->name, size);
			KUNIT_EXPECT_EQ_MSG(test,
			    blk5_run(v, blk, size, true), v->scan,
			    "%s, %u bytes, scan", v->name, size);
		}
	}
	/* The kernel has its own function for the checksum */
	KUNIT_EXPECT_EQ(test, blk5_golden(blk), BLK5_GOLDEN_CRC);

	for (i = 0; i < ARRAY_SIZE(blk5_addr_vectors); i++) {
		const struct blk5_addr_vector *v = &blk5_addr_vectors[i];

		KUNIT_EXPECT_EQ_MSG(test, advfs5_addr(v->vd, v->blk), v->addr,
		    "case %zu", i);
	}
}

/* ------------------------------------------------------------------ */
/* The log of version 5                                               */
/* ------------------------------------------------------------------ */

static void advfs_test_log5(struct kunit *test)
{
	struct log5_mem *mem = kvmalloc(sizeof(*mem), GFP_KERNEL);
	size_t i;

	KUNIT_ASSERT_NOT_NULL(test, mem);
	for (i = 0; i < ARRAY_SIZE(log5_vectors); i++) {
		const char *why = log5_run(&log5_vectors[i], mem);

		KUNIT_EXPECT_NULL_MSG(test, why, "%s: %s",
		    log5_vectors[i].name, why);
	}
	KUNIT_EXPECT_EQ_MSG(test, log5_run_errors(mem), 0,
	    "this read can fail without notice");
	kvfree(mem);

	for (i = 0; i < ARRAY_SIZE(log5_geo_vectors); i++)
		KUNIT_EXPECT_EQ_MSG(test,
		    advfs5_log_geo_valid(&log5_geo_vectors[i].geo),
		    log5_geo_vectors[i].valid, "case %zu", i);

	KUNIT_EXPECT_EQ_MSG(test, log5_run_rules(), 0, "step");
}

/* ------------------------------------------------------------------ */
/* Cells, folders and trees of version 5                              */
/* ------------------------------------------------------------------ */

static void advfs_test_cell5(struct kunit *test)
{
	advfs5_cell_t *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	uint8_t *blk = kunit_kzalloc(test, 4096, GFP_KERNEL);
	const char *why;
	size_t i;

	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_NOT_NULL(test, blk);
	for (i = 0; i < ARRAY_SIZE(cell5_vectors); i++) {
		why = cell5_run(&cell5_vectors[i], c);
		KUNIT_EXPECT_NULL_MSG(test, why, "%s: %s",
		    cell5_vectors[i].name, why);
	}
	for (i = 0; i < ARRAY_SIZE(cell5_access_vectors); i++) {
		const struct cell5_access_vector *v = &cell5_access_vectors[i];

		cell5_make(c, v->base);
		cell5_change((uint8_t *)c, v->change);
		KUNIT_EXPECT_EQ_MSG(test, advfs5_cell_access(c), v->want,
		    "case %zu", i);
	}
	for (i = 0; i < ARRAY_SIZE(folder5_vectors); i++) {
		why = folder5_run(&folder5_vectors[i], blk);
		KUNIT_EXPECT_NULL_MSG(test, why, "%s: %s",
		    folder5_vectors[i].name, why);
	}
	KUNIT_EXPECT_EQ_MSG(test, cell5_run_owners(c), 0, "case");
	KUNIT_EXPECT_EQ_MSG(test, cell5_run_places(), 0, "line");
}

static void advfs_test_tree5(struct kunit *test)
{
	uint8_t *blk = kunit_kzalloc(test, 4096, GFP_KERNEL);
	const char *why;
	size_t i;

	KUNIT_ASSERT_NOT_NULL(test, blk);
	for (i = 0; i < ARRAY_SIZE(tree5_vectors); i++) {
		why = tree5_run(&tree5_vectors[i], blk);
		KUNIT_EXPECT_NULL_MSG(test, why, "%s: %s",
		    tree5_vectors[i].name, why);
	}
	KUNIT_EXPECT_EQ_MSG(test, tree5_run_finds(blk), 0, "line or case");
}

/* Random changes of bitmaps, folders and cells, against models of them */
static void advfs_test_edit5(struct kunit *test)
{
	struct edit5_test *t = kvzalloc(sizeof(*t), GFP_KERNEL);
	u32 seed;

	KUNIT_ASSERT_NOT_NULL(test, t);
	for (seed = 1; seed <= 10; seed++) {
		KUNIT_EXPECT_EQ_MSG(test, edit5_bits(t, seed, 20), 0,
		    "bits, history %u, line of edit5_vectors.h", seed);
		KUNIT_EXPECT_EQ_MSG(test, edit5_folder(t, seed, 200), 0,
		    "names, history %u, line of edit5_vectors.h", seed);
		KUNIT_EXPECT_EQ_MSG(test, edit5_cell(t, seed, 200), 0,
		    "records, history %u, line of edit5_vectors.h", seed);
		cond_resched();
	}
	kvfree(t);
}

/* Random changes of a map, against a model of it */
static void advfs_test_map5(struct kunit *test)
{
	struct map5_test *t = kvzalloc(sizeof(*t), GFP_KERNEL);
	u32 seed;

	KUNIT_ASSERT_NOT_NULL(test, t);
	for (seed = 1; seed <= 10; seed++) {
		KUNIT_EXPECT_EQ_MSG(test, map5_run(t, seed, 1000), 0,
		    "history %u, line of map5_vectors.h", seed);
		cond_resched();
	}
	kvfree(t);
}

/* Random names in the index of a folder, against a list of them */
static void advfs_test_index5(struct kunit *test)
{
	struct index5_test *t = kvzalloc(sizeof(*t), GFP_KERNEL);
	u32 seed;

	KUNIT_ASSERT_NOT_NULL(test, t);
	for (seed = 0; seed < INDEX5_HASHES; seed++)
		KUNIT_EXPECT_EQ_MSG(test, index5_hash_run(&index5_hashes[seed]),
		    0, "hash %u, line of index5_vectors.h", seed);
	for (seed = 0; seed < INDEX5_DAMAGES; seed++)
		KUNIT_EXPECT_EQ_MSG(test, index5_damaged(t, seed), 0,
		    "damage %u, line of index5_vectors.h", seed);
	for (seed = 1; seed <= 10; seed++) {
		KUNIT_EXPECT_EQ_MSG(test, index5_run(t, seed, 1000), 0,
		    "history %u, line of index5_vectors.h", seed);
		cond_resched();
	}
	kvfree(t);
}

/* The use of a user or group, and its limits */
static void advfs_test_quota5(struct kunit *test)
{
	size_t i;

	for (i = 0; i < QUOTA5_VECTORS; i++)
		KUNIT_EXPECT_EQ_MSG(test, quota5_run(&quota5_vectors[i]), 0,
		    "%s, line of quota5_vectors.h", quota5_vectors[i].what);
}

/* The metadata of a volume that is added */
static void advfs_test_newvol5(struct kunit *test)
{
	struct newvol5_test *t = kvzalloc(sizeof(*t), GFP_KERNEL);
	size_t i;

	KUNIT_ASSERT_NOT_NULL(test, t);
	for (i = 0; i < NEWVOL5_VECTORS; i++) {
		KUNIT_EXPECT_EQ_MSG(test, newvol5_run(t, &newvol5_vectors[i]),
		    0, "%s, line of newvol5_vectors.h",
		    newvol5_vectors[i].what);
		cond_resched();
	}
	kvfree(t);
}

static struct kunit_case advfs_test_cases[] = {
	KUNIT_CASE(advfs_test_units),
	KUNIT_CASE(advfs_test_blk_disk),
	KUNIT_CASE(advfs_test_sbm_chunk),
	KUNIT_CASE(advfs_test_lookup),
	KUNIT_CASE(advfs_test_hdr5),
	KUNIT_CASE(advfs_test_blk5),
	KUNIT_CASE(advfs_test_log5),
	KUNIT_CASE(advfs_test_cell5),
	KUNIT_CASE(advfs_test_tree5),
	KUNIT_CASE(advfs_test_map5),
	KUNIT_CASE(advfs_test_index5),
	KUNIT_CASE(advfs_test_edit5),
	KUNIT_CASE(advfs_test_newvol5),
	KUNIT_CASE(advfs_test_quota5),
	{}
};

static struct kunit_suite advfs_test_suite = {
	.name = "advfs",
	.test_cases = advfs_test_cases,
};

kunit_test_suite(advfs_test_suite);
