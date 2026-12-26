/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_index.c -- changes of the index of a folder, also in a damaged tree
 *
 * Input: size of the blocks, then changes. One of them damages a block or the root.
 * Until then the index has to agree with a simple list of names.
 */

#include "pool.h"
#include "advfs5_index.h"

#define NAMES		400U

struct state {
	struct pool		pool;
	struct advfs5_index	ix;
	struct advfs5_map_io	io;
	struct {
		uint64_t	hash, blk;
	}			name[NAMES];
	uint32_t		n;
	uint32_t		ops;
	bool			damaged;
};

/* All blocks that the index has for a hash are those in the list */
static void
compare(struct state *s, uint64_t hash)
{
	uint32_t want = 0, got = 0, i;
	uint64_t sum = 0, blk;

	for (i = 0; i < s->n; i++) {
		if (s->name[i].hash == hash) {
			want++;
			sum += s->name[i].blk * s->name[i].blk + 1;
		}
	}
	pool_begin(&s->pool);
	for (;; got++) {
		FUZZ_CHECK(advfs5_index_find(&s->ix, &s->io, hash, got,
		    &blk) == ADVFS5_MAP_OK);
		if (blk == ~0ULL)
			break;
		sum -= blk * blk + 1;
	}
	FUZZ_CHECK(got == want && sum == 0 && s->ix.count == s->n);
	FUZZ_CHECK(s->pool.changed == 0 && !s->pool.is_free);
}

static void
damage(struct state *s, struct fuzz_in *in)
{
	uint8_t what = fuzz_u8(in);
	uint64_t x;

	if (s->ix.height == 0)
		return;
	if (what % 8) {
		s->damaged |= pool_damage(&s->pool, in, s->io.tree_max);
		return;
	}
	x = fuzz_num(in);
	switch (what >> 3 & 3) {
	case 0:
		s->ix.height = 1 + (uint32_t)x % ADVFS5_INDEX_MAX_HEIGHT;
		break;
	case 1:
		s->ix.root = advfs5_addr(1, POOL_FIRST + x % 16);
		break;
	default:
		s->ix.count = x ? x : 1;
		break;
	}
	s->damaged = true;
}

static void
one(struct state *s, struct fuzz_in *in)
{
	const struct advfs5_index before = s->ix;
	const uint8_t op = fuzz_u8(in);
	uint64_t hash = fuzz_u8(in), blk = 0;
	enum advfs5_map_state state;
	uint32_t i;

	if (op >= 0xF0) {
		damage(s, in);
		return;
	}
	/* A few names have the same one, and the bits above 48 do not count */
	hash = (hash * 0x9E3779B97F4A7C15ULL) >> (op & 8 ? 16 : 0) &
	    ((1ULL << 48) - 1);
	pool_begin(&s->pool);
	switch (op & 7) {
	case 0:
	case 1:
	case 2:
	case 3:
		if (s->n == NAMES)
			return;
		blk = 1 + fuzz_u8(in);
		state = advfs5_index_add(&s->ix, &s->io, hash, blk);
		FUZZ_CHECK(s->pool.news <= ADVFS5_INDEX_NEW_BLKS);
		FUZZ_CHECK(s->pool.changed <= ADVFS5_INDEX_NEW_BLKS +
		    ADVFS5_INDEX_MAX_HEIGHT);
		break;
	case 4:
	case 5:
		/* One that is there, or not */
		if (s->n && !(op & 0x10)) {
			i = (uint32_t)hash % s->n;
			hash = s->name[i].hash;
			blk = s->name[i].blk;
		}
		state = advfs5_index_remove(&s->ix, &s->io, hash, blk);
		FUZZ_CHECK(s->pool.news == 0);
		break;
	case 6:
		state = advfs5_index_find(&s->ix, &s->io, hash, fuzz_u8(in),
		    &blk);
		FUZZ_CHECK(s->pool.changed == 0);
		break;
	default:
		/* Rarely, as nothing is left to compare after it */
		if (op != 0x77)
			return;
		s->damaged = true;
		state = advfs5_index_cut(&s->ix, &s->io);
		FUZZ_CHECK(s->pool.news == 0);
		break;
	}
	FUZZ_CHECK(s->ix.height <= ADVFS5_INDEX_MAX_HEIGHT);
	/* Else the record is refused when it is read again */
	if (state == ADVFS5_MAP_OK && s->ix.count + 1 > 1)
		FUZZ_CHECK(s->ix.height != 0);
	else if (state == ADVFS5_MAP_OK)
		FUZZ_KNOWN(s->ix.height == 0 && s->ix.count == 0);
	pool_end(&s->pool, state == ADVFS5_MAP_OK);
	if (state != ADVFS5_MAP_OK)
		s->ix = before;
	if (s->damaged)
		return;
	if ((op & 7) < 4 && state == ADVFS5_MAP_OK) {
		s->name[s->n].hash = hash;
		s->name[s->n++].blk = blk;
	} else if ((op & 7) >= 4 && (op & 7) < 6) {
		for (i = 0; i < s->n && (s->name[i].hash != hash ||
		    s->name[i].blk != blk); i++)
			;
		FUZZ_CHECK((state == ADVFS5_MAP_OK) == (i < s->n));
		if (i < s->n)
			s->name[i] = s->name[--s->n];
	} else {
		FUZZ_CHECK(state != ADVFS5_MAP_DAMAGED);
	}
	if (s->ops++ % 4)
		return;
	compare(s, hash);
	if (s->n)
		compare(s, s->name[op % s->n].hash);
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct fuzz_in in = { data, size };
	struct state *s = calloc(1, sizeof(*s));
	uint32_t i;

	FUZZ_CHECK(s != NULL);
	s->io.ctx = &s->pool;
	s->io.blk_size = POOL_SIZE;
	s->io.tree_max = 4 + fuzz_u8(&in) % (advfs5_tree_max(POOL_SIZE) - 3);
	s->io.get = pool_get;
	s->io.alloc = pool_alloc;
	s->io.free = pool_free;
	s->io.look = pool_look;
	for (i = 0; i < 1000 && in.n; i++)
		one(s, &in);
	/* Freeing all of it ends, whatever is in it */
	for (i = 0; s->ix.height; i++) {
		enum advfs5_map_state state;

		FUZZ_CHECK(i <= POOL_BLKS);
		pool_begin(&s->pool);
		state = advfs5_index_cut(&s->ix, &s->io);
		if (state != ADVFS5_MAP_OK) {
			FUZZ_CHECK(s->damaged);
			break;
		}
		pool_end(&s->pool, true);
	}
	if (!s->damaged)
		FUZZ_CHECK(pool_used(&s->pool) == 0);
	pool_done(&s->pool);
	free(s);
	return 0;
}
