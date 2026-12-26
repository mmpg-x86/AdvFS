/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_newvol.c -- the metadata of a volume that is added
 *
 * Input: size of the blocks, number of blocks of the volume, and which blocks of its
 * metadata are made. All of them have to pass the checks of the readers.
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
	if (magic == ADVFS5_BLK_CELLS) {
		for (n = 0; n < advfs5_cells_per_blk(v->blk_size); n++)
			FUZZ_CHECK(advfs5_cell_check((const advfs5_cell_t *)p +
			    n, v->blk_size, NULL, &type) == ADVFS5_CELL_OK);
	} else if (magic == ADVFS5_BLK_BITMAP) {
		const uint32_t group = advfs5_group_blks(v->blk_size);

		for (n = 0; n < group; n++)
			FUZZ_CHECK((p[n / 8] >> n % 8 & 1) == in_use(v,
			    (at - v->bitmap) * group + n));
	}
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct fuzz_in in = { data, size };
	struct advfs5_newvol v = { 0 };
	advfs5_hdr_t one, h;
	uint64_t i, dev;
	uint8_t *blk;

	v.blk_size = fuzz_blk_size(fuzz_u8(&in));
	v.vd = 2 + fuzz_u8(&in) % 254;
	v.nblk = fuzz_num(&in);
	v.member = 1 + fuzz_u16(&in);
	v.nr_vols = 2;
	v.sec = 1;
	v.uuid = uuid;
	/* The caller has the size of a device in bytes */
	if (v.nblk > (1ULL << 63) / v.blk_size - 1 || !advfs5_newvol_plan(&v))
		return 0;
	FUZZ_CHECK(v.cells < v.summary && v.summary < v.bitmap &&
	    v.bitmap < v.used && v.used < v.meta_copy &&
	    v.meta_copy < v.far_copy);
	FUZZ_CHECK(v.far_copy + ADVFS5_HDR_UNIT / v.blk_size <= v.nblk);
	FUZZ_CHECK(v.free < v.nblk && v.reserve <= v.nblk / 20);

	blk = fuzz_alloc(v.blk_size);
	if (v.count <= 40) {
		for (i = 0; i < v.count; i++)
			check_blk(&v, i, blk);
	} else {
		/* The upper levels of the summary take long in a large one */
		check_blk(&v, 0, blk);
		check_blk(&v, 1, blk);
		check_blk(&v, 2, blk);
		check_blk(&v, v.count - 1, blk);
		for (i = 0; i < 4 && in.n; i++)
			check_blk(&v, v.bitmap - v.cells + fuzz_num(&in) %
			    v.bitmap_cnt, blk);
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
