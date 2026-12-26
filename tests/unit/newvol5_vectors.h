/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * newvol5_vectors.h -- volumes that are added to a filesystem of version 5
 *
 * For test_newvol5 and for the KUnit tests of the module.
 */

#ifndef _NEWVOL5_VECTORS_H
#define _NEWVOL5_VECTORS_H

#include "advfs/advfs_compat.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"
#include "advfs5_hdr.h"
#include "advfs5_newvol.h"
#include "advfs5_space.h"

struct newvol5_vector {
	const char	*what;
	uint32_t	blk_size;
	uint64_t	nblk;
	uint32_t	levels;		/* of the summary, 0: too small */
};

static const struct newvol5_vector newvol5_vectors[] = {
	{ "nothing", 4096, 0, 0 },
	{ "1 MiB less a block", 4096, 255, 0 },
	{ "1 MiB", 4096, 256, 1 },
	{ "1 MiB of 64 KiB", 65536, 16, 1 },
	{ "an area less 16 blocks", 4096, 31744 - 16, 1 },
	{ "an area", 4096, 31744, 1 },
	{ "an area and a block", 4096, 31744 + 1, 1 },
	{ "an area and the last unit", 4096, 31744 + 16, 1 },
	{ "one block of areas", 4096, 31744ULL * 165, 1 },
	{ "a block of areas and an area", 4096, 31744ULL * 165 + 1, 2 },
	{ "100 GiB of 4 KiB", 4096, 26214400, 2 },
	{ "100 GiB of 16 KiB", 16384, 6553600, 1 },
	{ "100 GiB of 64 KiB", 65536, 1638400, 1 },
	{ "8 TiB and 5 blocks", 4096, (8ULL << 28) + 5, 3 },
	{ "64 TiB of 16 KiB", 16384, 4ULL << 30, 2 },
	{ "the most", 65536, ~0ULL, 0 },
};

#define NEWVOL5_VECTORS	(sizeof(newvol5_vectors) / sizeof(newvol5_vectors[0]))

struct newvol5_test {
	uint8_t		blk[65536], sum[65536];
	struct advfs5_newvol v;
	advfs5_hdr_t	one, h;
};

/* 0, or the line of the check that has failed. A large volume has many blocks of
 * bitmap, so only some of them are looked at. */
static uint32_t
newvol5_run(struct newvol5_test *t, const struct newvol5_vector *in)
{
	static const uint8_t uuid[16] = { 7, 1 };
	struct advfs5_newvol *v = &t->v;
	const uint32_t bs = in->blk_size;
	const uint32_t areas = advfs5_per_blk(bs, sizeof(advfs5_area_t));
	uint64_t i, at, want, free = 0;
	const advfs5_volume_t *r;
	const uint8_t *body = t->blk + sizeof(advfs5_blk_t);
	uint32_t type, k, bit;
	advfs5_area_t a;

	memset(v, 0, sizeof(*v));
	v->blk_size = bs;
	v->nblk = in->nblk;
	v->vd = 3;
	v->member = 77;
	v->nr_vols = 2;
	v->sec = 1700000000;
	v->uuid = uuid;
	v->seq = 4711;
	if (advfs5_newvol_plan(v) != (in->levels != 0))
		return __LINE__;
	if (in->levels == 0)
		return 0;
	if (v->levels != in->levels || (v->far_copy & (65536U / bs - 1U)) != 0 ||
	    v->far_copy + 65536U / bs > v->nblk || v->reserve > advfs_div64(v->nblk, 20U, &k))
		return __LINE__;

	for (i = 0; i < v->count; i++) {
		struct advfs5_blk_owner owner = {
			.file = ADVFS5_FIXED_FILE(3, ADVFS5_FIXED_CELLS),
			.magic = ADVFS5_BLK_CELLS, .pos = 1,
		};

		want = v->cells + i;
		/* All but the first and the last blocks of the bitmap */
		if (want > v->bitmap + 3U && want + 3U < v->used)
			continue;
		at = advfs5_newvol_blk(v, i, t->blk);
		if (i == v->count - 1U)
			want = v->meta_copy;
		if (at != want)
			return __LINE__;
		if (i < 3U) {
			owner.pos = i;
			owner.magic = i == 0 ? ADVFS5_BLK_MAP :
			    ADVFS5_BLK_CELLS;
		} else if (at < v->bitmap) {
			owner.magic = ADVFS5_BLK_SUMMARY;
			owner.file++;
			owner.file++;
			want = at - v->summary;
			owner.pos = 0;
			for (k = 0; want > 0; k++) {
				owner.pos = ADVFS5_SUM_BLK(k) + want - 1U;
				if (want <= v->level[k])
					break;
				want -= v->level[k];
			}
		} else if (at < v->used) {
			owner.magic = ADVFS5_BLK_BITMAP;
			owner.file++;
			owner.pos = at - v->bitmap;
		}
		if (advfs5_blk_check(t->blk, bs, uuid, advfs5_addr(3, at),
		    &owner) != ADVFS5_BLK_OK)
			return __LINE__;
		if (ADVFS_R64(((const advfs5_blk_t *)t->blk)->seq) != 4711U)
			return __LINE__;

		if (owner.magic == ADVFS5_BLK_CELLS) {
			for (k = 0; k < advfs5_cells_per_blk(bs); k++)
				if (advfs5_cell_check((const advfs5_cell_t *)
				    body + k, bs, NULL, &type) !=
				    ADVFS5_CELL_OK)
					return __LINE__;
			if (owner.pos == 2U)
				continue;
			r = advfs5_cellrec_find((const advfs5_cell_t *)body +
			    ADVFS5_FIXED_VOLUME, ADVFS5_CR_VOLUME);
			if (r == NULL || ADVFS_R64(r->member) != 77U ||
			    ADVFS_R16(r->vd_index) != 3U ||
			    ADVFS_R64(r->reserve) != v->reserve)
				return __LINE__;
		} else if (owner.magic == ADVFS5_BLK_BITMAP) {
			/* What the summary has must be what is there */
			want = advfs_div64(owner.pos, areas, &k);
			(void)advfs5_newvol_blk(v, v->summary + 1U - v->cells +
			    want, t->sum);
			memset(&a, 0, sizeof(a));
			advfs5_area_count(t->blk, bs, &a);
			if (memcmp(&a, t->sum + sizeof(advfs5_blk_t) +
			    k * sizeof(a), sizeof(a)) != 0)
				return __LINE__;
			for (k = 0; k < advfs5_group_blks(bs); k++) {
				at = owner.pos * advfs5_group_blks(bs) + k;
				bit = body[k / 8U] >> k % 8U & 1U;
				if (bit != (at < v->used || at >= v->nblk ||
				    (at >= v->meta_copy &&
				    at < v->far_copy + 65536U / bs)))
					return __LINE__;
			}
		} else if (owner.magic == ADVFS5_BLK_SUMMARY &&
		    owner.pos >= ADVFS5_SUM_BLK(v->levels - 1U)) {
			/* The highest level has everything */
			for (k = 0; k < areas; k++)
				free += v->levels == 1U ? ADVFS_R32(
				    ((const advfs5_area_t *)body)[k].free) : 0;
			for (k = 0; v->levels > 1U && k < advfs5_per_blk(bs,
			    sizeof(advfs5_areas_t)); k++)
				free += ADVFS_R64(
				    ((const advfs5_areas_t *)body)[k].free);
		}
	}
	if (free != v->free)
		return __LINE__;

	memset(&t->one, 0, sizeof(t->one));
	t->one.magic = ADVFS_W32(ADVFS_MAGIC_V5);
	t->one.layout_rev = ADVFS_W32(ADVFS5_LAYOUT_REV);
	t->one.blk_size = ADVFS_W32(bs);
	t->one.align_size = ADVFS_W32(4096);
	t->one.log_blk = ADVFS_W64(1000ULL);
	t->one.log_blk_cnt = ADVFS_W64(1000ULL);
	t->one.hash_type = ADVFS_W16(ADVFS5_HASH_SIPHASH_2_4);
	memcpy(t->one.meta_uuid, uuid, sizeof(uuid));
	advfs5_newvol_hdr(v, &t->one, v->nblk * bs, &t->h);
	t->h.pos = ADVFS_W64(v->far_copy * bs);
	advfs5_hdr_seal(&t->h);
	if (advfs5_hdr_check(&t->h, v->far_copy * bs) != ADVFS5_HDR_OK)
		return __LINE__;
	return 0;
}

#endif /* _NEWVOL5_VECTORS_H */
