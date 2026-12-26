/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_tree.c -- one block of a tree of pieces or of the index of a folder
 *
 * Input: marks, a key, then the header of the tree block and entries.
 */

#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_index.h"
#include "advfs5_tree.h"
#include "fuzz.h"

static const uint8_t uuid[16] = { 5 };

/* The entry that a search has to find, one after the other */
static uint32_t
slow_find(const advfs5_extent_t *e, uint32_t n, uint64_t key)
{
	uint32_t i = 0;

	while (i + 1 < n && ADVFS_R64(e[i + 1].off) <= key)
		i++;
	return i;
}

static void
pieces(const uint8_t *blk, uint32_t bs, const advfs5_tree_t *t)
{
	const advfs5_extent_t *e = (const advfs5_extent_t *)(t + 1);
	uint32_t i, n = ADVFS_R32(t->count);
	struct advfs5_tree_want want;
	struct advfs5_extent x;
	uint64_t next = ADVFS_R64(t->first);

	want.level = t->level;
	want.first = ADVFS_R64(t->first);
	want.end = t->right ? ADVFS_R64(t->end) : ~0ULL;
	FUZZ_CHECK(advfs5_tree_fits(blk, &want) == ADVFS5_TREE_OK);
	for (i = 0; i < n; i++) {
		if (t->level) {
			uint64_t addr = advfs5_tree_child(blk, i, &want);

			FUZZ_CHECK(advfs5_addr_valid(addr));
			FUZZ_CHECK(want.level == t->level - 1U &&
			    want.first == next && want.end > want.first);
			next = want.end;
			continue;
		}
		FUZZ_CHECK(advfs5_tree_piece(blk, bs, i, &x));
		FUZZ_CHECK(x.off == next && x.len != 0);
		FUZZ_CHECK(x.off + x.len <= (1ULL << 63) / bs);
		FUZZ_CHECK(x.vd ? x.blk >= ADVFS5_RESERVED / bs :
		    x.blk == 0 && !x.unwritten);
		next = x.off + x.len;
	}
	FUZZ_CHECK(next == ADVFS_R64(t->end));
	FUZZ_CHECK(advfs5_tree_find(blk, 0) == slow_find(e, n, 0));
}

static void
names(const uint8_t *blk, const advfs5_tree_t *t, uint64_t key)
{
	struct advfs5_tree_want want = { t->level, 0, ~0ULL };
	const advfs5_extent_t *e = (const advfs5_extent_t *)(t + 1);
	uint32_t i = slow_find(e, ADVFS_R32(t->count), key);
	uint64_t at = 0;

	FUZZ_CHECK(t->first == 0 && t->end == 0 && t->right == 0);
	FUZZ_CHECK(advfs5_index_step(blk, key, &want, &at));
	if (t->level) {
		FUZZ_CHECK(at == ADVFS_R64(e[i].at));
		FUZZ_CHECK(want.level == t->level - 1U && want.first <= key);
		FUZZ_CHECK(key < want.end || key == ~0ULL);
	} else {
		FUZZ_CHECK(at == (ADVFS_R64(e[i].off) == key ?
		    ADVFS_R64(e[i].at) : ~0ULL));
	}
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	const struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_TREE,
		.fileset = 1, .file = 20 };
	struct fuzz_in in = { data, size };
	uint32_t bs = fuzz_blk_size(fuzz_u8(&in)), at = 0;
	uint64_t addr = advfs5_addr(1, 500), key = fuzz_num(&in);
	uint8_t *blk = fuzz_alloc(bs);
	const advfs5_tree_t *t = (const advfs5_tree_t *)(blk +
	    sizeof(advfs5_blk_t));
	enum advfs5_tree_state state;

	advfs5_blk_init(blk, bs, uuid, addr, &owner);
	if (in.n > bs - sizeof(advfs5_blk_t))
		in.n = bs - sizeof(advfs5_blk_t);
	memcpy(blk + sizeof(advfs5_blk_t), in.p, in.n);
	advfs5_blk_seal(blk, bs, 1);
	FUZZ_CHECK(advfs5_blk_check(blk, bs, uuid, addr, &owner) ==
	    ADVFS5_BLK_OK);

	state = advfs5_tree_check(blk, bs, &at);
	FUZZ_CHECK(advfs5_tree_strstate(state)[0] != '\0');
	FUZZ_CHECK(at < advfs5_tree_max(bs));
	if (state == ADVFS5_TREE_OK) {
		uint32_t n = ADVFS_R32(t->count);

		FUZZ_CHECK(n != 0 && n <= advfs5_tree_max(bs));
		FUZZ_CHECK(advfs5_tree_find(blk, key) == slow_find(
		    (const advfs5_extent_t *)(t + 1), n, key));
		if (ADVFS_R16(t->type) == ADVFS5_TREE_EXTENTS)
			pieces(blk, bs, t);
		else
			names(blk, t, key);
	}
	free(blk);
	return 0;
}
