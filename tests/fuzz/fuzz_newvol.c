/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_newvol.c -- the metadata of a volume that is added
 *
 * Input: size of the blocks, number of blocks of the volume, and which blocks of its
 * metadata are made. All of them have to pass the checks of the readers, and the
 * summary has to have the numbers of the bitmap.
 */

#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"
#include "advfs5_hdr.h"
#include "advfs5_newvol.h"
#include "advfs5_space.h"
#include "fuzz.h"

static const uint8_t uuid[16] = { 5 };

static bool
in_use(const struct advfs5_newvol *v, uint64_t blk)
{
	return blk < v->used || blk == v->meta_copy || blk >= v->nblk ||
	    (blk >= v->far_copy && blk < v->far_copy +
	    ADVFS5_HDR_UNIT / v->blk_size);
}

/* The free blocks of a volume are in two runs */
static void
free_run(const struct advfs5_newvol *v, uint32_t i, uint64_t *from, uint64_t *to)
{
	*from = i ? v->far_copy + ADVFS5_HDR_UNIT / v->blk_size : v->used;
	*to = i ? v->nblk : v->meta_copy;
}

/* What the summary has to say about the blocks from a on, up to b: the free ones, and
 * the longest run that is inside of one block of the bitmap */
static void
count(const struct advfs5_newvol *v, uint64_t a, uint64_t b, advfs5_area_t *r,
    uint64_t *free)
{
	const uint64_t group = advfs5_group_blks(v->blk_size);
	uint32_t i, longest = 0, runs = 0;

	memset(r, 0, sizeof(*r));
	*free = 0;
	for (i = 0; i < 2; i++) {
		uint64_t from, to, cut;

		free_run(v, i, &from, &to);
		from = from < a ? a : from;
		to = to > b ? b : to;
		if (from >= to)
			continue;
		*free += to - from;
		runs++;
		if (from == a)
			r->head = ADVFS_W32((uint32_t)(to - from));
		if (to == b)
			r->tail = ADVFS_W32((uint32_t)(to - from));
		/* Its first part, one in the middle, and the last one */
		cut = (from / group + 1) * group;
		if (cut >= to) {
			cut = to;
		} else if (to - cut >= group) {
			longest = (uint32_t)group;
		} else if (to - cut > longest) {
			longest = (uint32_t)(to - cut);
		}
		if (cut - from > longest)
			longest = (uint32_t)(cut - from);
	}
	r->free = ADVFS_W32((uint32_t)*free);
	r->longest = ADVFS_W32(longest);
	r->runs = ADVFS_W32(runs);
}

/* Block nr of the summary, which begins with its header */
static void
check_summary(const struct advfs5_newvol *v, uint64_t nr, const uint8_t *p)
{
	const uint64_t group = advfs5_group_blks(v->blk_size);
	const advfs5_summary_t *s = (const advfs5_summary_t *)p;
	const advfs5_blk_t *h = (const advfs5_blk_t *)p - 1;
	uint64_t left = v->bitmap_cnt, each = 1, first, free;
	uint32_t level, k, n = 0;
	advfs5_area_t a;

	if (nr == 0) {
		FUZZ_CHECK(ADVFS_R32(s->version) == 1 && h->pos == 0 &&
		    s->levels == v->levels &&
		    ADVFS_R64(s->count) == v->bitmap_cnt);
		return;
	}
	nr--;
	for (level = 0;; level++) {
		n = (v->blk_size - 128) / (level ? 16 : 24);
		/* So many blocks has a level with an entry for all below */
		FUZZ_CHECK(v->level[level] == (left + n - 1) / n);
		if (nr < v->level[level])
			break;
		nr -= v->level[level];
		left = v->level[level];
		each *= n;
	}
	FUZZ_CHECK(ADVFS_R64(h->pos) == (((uint64_t)level + 1) << 32) + nr);
	for (k = 0; k < n; k++) {
		const advfs5_area_t *low = (const advfs5_area_t *)p + k;
		const advfs5_areas_t *up = (const advfs5_areas_t *)p + k;

		first = (nr * n + k) * each;
		if (nr * n + k < left) {
			uint64_t end = first + each;

			end = end > v->bitmap_cnt ? v->bitmap_cnt : end;
			count(v, first * group, end * group, &a, &free);
		} else {
			memset(&a, 0, sizeof(a));
			free = 0;
		}
		if (level == 0)
			FUZZ_CHECK(memcmp(low, &a, sizeof(a)) == 0);
		else
			FUZZ_CHECK(ADVFS_R64(up->free) == free &&
			    up->longest == a.longest && up->flags == 0);
	}
}

static void
check_blk(const struct advfs5_newvol *v, uint64_t i, uint8_t *blk)
{
	const uint8_t *p = blk + sizeof(advfs5_blk_t);
	uint64_t at = advfs5_newvol_blk(v, i, blk);
	const uint32_t magic = ADVFS_R32(((advfs5_blk_t *)blk)->magic);
	uint32_t n, type;

	FUZZ_CHECK(at < v->nblk && at >= ADVFS5_RESERVED / v->blk_size);
	FUZZ_CHECK(in_use(v, at));
	FUZZ_CHECK(advfs5_blk_check(blk, v->blk_size, uuid, advfs5_addr(v->vd,
	    at), NULL) == ADVFS5_BLK_OK);
	FUZZ_CHECK(ADVFS_R64(((advfs5_blk_t *)blk)->seq) == v->seq);
	/* The map of the cell file, two blocks of it, and so on */
	FUZZ_CHECK(magic == (at == v->cells ? ADVFS5_BLK_MAP :
	    at < v->summary || at == v->meta_copy ? ADVFS5_BLK_CELLS :
	    at < v->bitmap ? ADVFS5_BLK_SUMMARY : ADVFS5_BLK_BITMAP));
	if (magic == ADVFS5_BLK_CELLS) {
		/* The first one, and its copy, have the fixed cells */
		FUZZ_CHECK((((const advfs5_cell_t *)p)->kind ==
		    ADVFS5_CELL_FREE) == (at == v->cells + 2));

		for (n = 0; n < advfs5_cells_per_blk(v->blk_size); n++)
			FUZZ_CHECK(advfs5_cell_check((const advfs5_cell_t *)p +
			    n, v->blk_size, NULL, &type) == ADVFS5_CELL_OK);
	} else if (magic == ADVFS5_BLK_BITMAP) {
		const uint32_t group = advfs5_group_blks(v->blk_size);

		for (n = 0; n < group; n++)
			FUZZ_CHECK((p[n / 8] >> n % 8 & 1) == in_use(v,
			    (at - v->bitmap) * group + n));
	} else if (magic == ADVFS5_BLK_SUMMARY) {
		check_summary(v, at - v->summary, p);
	}
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct fuzz_in in = { data, size };
	struct advfs5_newvol v = { 0 };
	advfs5_hdr_t one, h;
	uint64_t i, dev, top;
	advfs5_area_t a;
	uint8_t *blk;
	bool right;

	v.blk_size = fuzz_blk_size(fuzz_u8(&in));
	v.vd = 2 + fuzz_u8(&in) % 254;
	v.nblk = fuzz_num(&in);
	v.member = 1 + fuzz_u16(&in);
	v.nr_vols = 2;
	v.sec = 1;
	v.uuid = uuid;
	v.seq = 77;
	right = v.nblk >= (1U << 20) / v.blk_size && v.nblk < 1ULL << 52;
	FUZZ_CHECK(advfs5_newvol_plan(&v) == right);
	/* The caller has the size of a device in bytes */
	if (!right || v.nblk > (1ULL << 63) / v.blk_size - 1)
		return 0;
	FUZZ_CHECK(v.cells < v.summary && v.summary < v.bitmap &&
	    v.bitmap < v.used && v.used < v.meta_copy &&
	    v.meta_copy < v.far_copy);
	FUZZ_CHECK(v.far_copy + ADVFS5_HDR_UNIT / v.blk_size <= v.nblk);
	count(&v, 0, v.nblk, &a, &i);
	FUZZ_CHECK(v.free == i && v.free < v.nblk && v.reserve ==
	    (v.nblk / 20 < (64U << 20) / v.blk_size ? v.nblk / 20 :
	    (64U << 20) / v.blk_size));

	blk = fuzz_alloc(v.blk_size);
	if (v.count <= 40) {
		for (i = 0; i < v.count; i++)
			check_blk(&v, i, blk);
	} else {
		check_blk(&v, 0, blk);
		check_blk(&v, 1, blk);
		check_blk(&v, 2, blk);
		check_blk(&v, 3, blk);
		check_blk(&v, v.count - 1, blk);
		/* The upper levels of the summary take long in a large one */
		top = v.bitmap - v.cells - (v.bitmap_cnt > 50000 ?
		    v.bitmap - v.summary - 1 - v.level[0] : 0);
		check_blk(&v, top - 1, blk);
		for (i = 0; i < 4 && in.n; i++) {
			check_blk(&v, 3 + fuzz_num(&in) % (top - 3), blk);
			check_blk(&v, v.bitmap - v.cells + fuzz_num(&in) %
			    v.bitmap_cnt, blk);
		}
	}
	free(blk);

	/* A header with all that volumes have in common */
	memset(&one, 0, sizeof(one));
	one.magic = ADVFS_W32(ADVFS_MAGIC_V5);
	one.layout_rev = ADVFS_W32(ADVFS5_LAYOUT_REV);
	memcpy(one.meta_uuid, uuid, 16);
	one.blk_size = ADVFS_W32(v.blk_size);
	one.align_size = ADVFS_W32(4096);
	one.log_blk = ADVFS_W64(64ULL);
	one.log_blk_cnt = ADVFS_W64(64ULL);
	one.hash_type = ADVFS_W16(ADVFS5_HASH_SIPHASH_2_4);
	dev = v.nblk * v.blk_size + fuzz_u16(&in) % v.blk_size;
	advfs5_newvol_hdr(&v, &one, dev, &h);
	for (i = 0; i < 3; i++) {
		const uint64_t pos = i == 0 ? ADVFS5_HDR_POS : i == 1 ?
		    ADVFS5_HDR_NEAR_POS : ADVFS_R64(h.far_pos);

		h.pos = ADVFS_W64(pos);
		advfs5_hdr_seal(&h);
		FUZZ_CHECK(advfs5_hdr_check(&h, pos) == ADVFS5_HDR_OK);
	}
	return 0;
}
