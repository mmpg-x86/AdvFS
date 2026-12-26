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

/* The way to a key, or to the last leaf, as the text says it: what each block may have
 * is known from those above it. counted: the number in the record is looked at too. */
static enum advfs5_map_state
slow_find(struct state *s, uint64_t key, bool counted, uint64_t *blk)
{
	uint64_t addr = s->ix.root, first = 0, end = ~0ULL, k;
	uint32_t level = s->ix.height, i, n, at;

	*blk = ~0ULL;
	if (level == 0)
		return s->ix.count ? ADVFS5_MAP_DAMAGED : ADVFS5_MAP_OK;
	if (level > 6)
		return ADVFS5_MAP_DAMAGED;
	for (;;) {
		const struct pool_blk *b = pool_at(&s->pool, addr);
		const advfs5_tree_t *t;
		const advfs5_extent_t *e;

		if (b == NULL)
			return ADVFS5_MAP_IO;
		t = (const advfs5_tree_t *)(b->data + sizeof(advfs5_blk_t));
		e = (const advfs5_extent_t *)(t + 1);
		n = ADVFS_R32(t->count);
		if (t->level != --level || ADVFS_R16(t->type) != 2)
			return ADVFS5_MAP_DAMAGED;
		for (i = at = 0; i < n; i++) {
			k = ADVFS_R64(e[i].off);
			/* The first one of an inner block is always 0 */
			if ((i || !level) && (k >= end ||
			    (level ? k <= first : k < first)))
				return ADVFS5_MAP_DAMAGED;
			if (k <= key)
				at = i;
		}
		addr = ADVFS_R64(e[at].at);
		if (level == 0) {
			if (counted && (s->ix.height == 1 ? s->ix.count != n :
			    s->ix.count < 2 || s->ix.count >> 60))
				return ADVFS5_MAP_DAMAGED;
			if (ADVFS_R64(e[at].off) == key)
				*blk = addr;
			return ADVFS5_MAP_OK;
		}
		if (at)
			first = ADVFS_R64(e[at].off);
		if (at + 1 < n)
			end = ADVFS_R64(e[at + 1].off);
	}
}

/* The root has the level that the record says */
static bool
root_fits(struct state *s)
{
	const struct pool_blk *b = pool_at(&s->pool, s->ix.root);
	const advfs5_tree_t *t;

	if (b == NULL)
		return false;
	t = (const advfs5_tree_t *)(b->data + sizeof(advfs5_blk_t));
	return t->level == s->ix.height - 1 && ADVFS_R16(t->type) == 2;
}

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
	/* No block is lost */
	sum = 0;
	FUZZ_CHECK(pool_used(&s->pool) == (s->ix.height ? pool_count(&s->pool,
	    s->ix.root, s->ix.height, &sum) : 0));
	FUZZ_CHECK(sum == s->n);
}

/* What can never be in an index is refused, and nothing changes */
static void
refuse(struct state *s, struct fuzz_in *in, uint64_t hash)
{
	const struct advfs5_index before = s->ix;
	const uint32_t max = advfs5_tree_max(POOL_SIZE);
	const uint8_t how = fuzz_u8(in);
	struct advfs5_map_io io = s->io;
	uint64_t blk = 1;

	if (how % 4 == 0)
		blk = (1ULL << 51) + fuzz_num(in) % (1ULL << 62);
	else
		io.tree_max = how & 1 ? how % 8 / 2 : max + how;
	FUZZ_CHECK(advfs5_index_add(&s->ix, &io, hash, blk) ==
	    ADVFS5_MAP_RANGE);
	FUZZ_CHECK(s->pool.changed == 0 && memcmp(&s->ix, &before,
	    sizeof(before)) == 0);
}

static void
damage(struct state *s, struct fuzz_in *in)
{
	uint8_t what = fuzz_u8(in);
	uint64_t x;

	if (s->ix.height == 0)
		return;
	if (what % 8) {
		s->damaged |= pool_damage(&s->pool, in);
		return;
	}
	x = fuzz_num(in);
	switch (what >> 3 & 3) {
	case 0:
		s->ix.height = 1 + (uint32_t)x % (ADVFS5_INDEX_MAX_HEIGHT + 2);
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
	uint64_t hash = fuzz_u8(in), blk = 0, slow;
	enum advfs5_map_state state, way;
	uint32_t i;

	if (op >= 0xF0 || (op & 7) == 7)
		s->pool.fail = 0;
	if (op >= 0xF0) {
		damage(s, in);
		return;
	}
	/* A few names have the same one, and the bits above 48 do not count */
	hash = (hash * 0x9E3779B97F4A7C15ULL) >> (op & 8 ? 16 : 0) &
	    ((1ULL << 48) - 1);
	pool_begin(&s->pool);
	/* Nothing works that needs a wrong block */
	way = slow_find(s, hash << 16, true, &slow);
	switch (op & 7) {
	case 0:
	case 1:
	case 2:
	case 3:
		if (s->n == NAMES)
			return;
		/* The highest one too */
		blk = 1 + fuzz_u8(in);
		if (blk == 256)
			blk = ADVFS5_INDEX_MAX_BLK;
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
		FUZZ_CHECK(s->pool.changed <= ADVFS5_INDEX_OLD_BLKS);
		way = ADVFS5_MAP_OK;
		break;
	case 6:
		if (op & 8) {
			/* The next change cannot have one of its blocks */
			s->pool.fail = 1 + fuzz_u8(in) % 32;
			return;
		}
		i = fuzz_u8(in);
		way = slow_find(s, hash << 16 | i, true, &slow);
		state = advfs5_index_find(&s->ix, &s->io, hash, i, &blk);
		FUZZ_CHECK(s->pool.full || (state == way && blk == slow));
		FUZZ_CHECK(s->pool.changed == 0);
		break;
	default:
		/* Rarely, as nothing is left to compare after it */
		if (op != 0x77) {
			refuse(s, in, hash);
			return;
		}
		/* The count can be wrong */
		way = s->ix.height ? slow_find(s, ~0ULL, false, &slow) :
		    ADVFS5_MAP_OK;
		s->damaged = true;
		state = advfs5_index_cut(&s->ix, &s->io);
		FUZZ_CHECK(s->pool.news == 0);
		break;
	}
	s->pool.fail = 0;
	FUZZ_CHECK(way == ADVFS5_MAP_OK || state == way || s->pool.full);
	FUZZ_CHECK(!s->pool.full || state == ADVFS5_MAP_IO ||
	    (s->damaged && state != ADVFS5_MAP_OK));
	if (state == ADVFS5_MAP_OK && s->ix.height)
		FUZZ_CHECK(s->ix.height <= ADVFS5_INDEX_MAX_HEIGHT &&
		    root_fits(s));
	/* Else the record is refused when it is read again */
	if (state == ADVFS5_MAP_OK)
		FUZZ_CHECK((s->ix.height != 0) == (s->ix.count != 0) &&
		    (s->ix.count <= 1ULL << 60 || op == 0x77));
	pool_end(&s->pool, state == ADVFS5_MAP_OK);
	if (state != ADVFS5_MAP_OK)
		s->ix = before;
	if (s->damaged)
		return;
	if ((op & 7) < 4 && state == ADVFS5_MAP_OK) {
		s->name[s->n].hash = hash;
		s->name[s->n++].blk = blk;
	} else if (state == ADVFS5_MAP_IO) {
		/* The pool is small */
		FUZZ_CHECK(s->pool.full);
	} else if ((op & 7) >= 4 && (op & 7) < 6) {
		for (i = 0; i < s->n && (s->name[i].hash != hash ||
		    s->name[i].blk != blk); i++)
			;
		FUZZ_CHECK((state == ADVFS5_MAP_OK) == (i < s->n));
		if (i < s->n)
			s->name[i] = s->name[--s->n];
	} else if (state == ADVFS5_MAP_FULL) {
		FUZZ_CHECK((op & 7) < 4 &&
		    s->ix.height == ADVFS5_INDEX_MAX_HEIGHT);
	} else {
		FUZZ_CHECK(state == ADVFS5_MAP_OK);
	}
	if (s->ops++ % 4)
		return;
	compare(s, hash);
	if (s->n)
		compare(s, s->name[op % s->n].hash);
}

/* Begin with a tree that is very high */
static void
tall(struct state *s, uint32_t height)
{
	uint64_t right[ADVFS5_TREE_MAX_HEIGHT] = { 0 }, key;

	s->n = pool_tall_count(height);
	key = (uint64_t)(s->n + 5) << ADVFS5_INDEX_POS_BITS;
	s->io.tree_max = s->pool.max = 4;
	pool_begin(&s->pool);
	s->ix.root = pool_tall(&s->pool, ADVFS5_TREE_NAMES, height - 1, true,
	    right, &key);
	s->ix.height = height;
	s->ix.count = s->n;
	pool_end(&s->pool, true);
	for (key = 0; key < s->n; key++) {
		s->name[key].hash = s->name[key].blk = key + 5;
		compare(s, key + 5);
	}
}

/* A root with two leaves loses one of them, and the other one becomes the root. Only
 * then somebody looks at that one, and it can be wrong. */
static void
one_child(struct state *s, uint8_t how)
{
	const uint64_t key = 7ULL << ADVFS5_INDEX_POS_BITS;
	uint8_t *blk[3];
	uint64_t addr[3];
	uint32_t i, k;

	pool_begin(&s->pool);
	for (i = 0; i < 3; i++) {
		advfs5_tree_t *t;
		advfs5_extent_t *e;

		blk[i] = pool_alloc(&s->pool, &addr[i]);
		t = (advfs5_tree_t *)(blk[i] + sizeof(advfs5_blk_t));
		e = (advfs5_extent_t *)(t + 1);
		t->type = ADVFS_W16(ADVFS5_TREE_NAMES);
		t->version = ADVFS5_TREE_VERSION;
		t->count = ADVFS_W32(i == 2 ? 2 : 1);
		t->level = i == 2;
		for (k = 0; k < (i == 2 ? 2U : 1U); k++) {
			e[k].off = ADVFS_W64((i == 2 ? k : i + 1) * key);
			e[k].at = ADVFS_W64(i == 2 ? addr[k] : 5);
		}
		if (i == 1 && how == 1) {
			/* Not a leaf */
			t->level = 1;
			e[0].off = 0;
			e[0].at = ADVFS_W64(addr[0]);
		} else if (i == 1 && how == 2) {
			/* A piece of a file */
			t->type = ADVFS_W16(ADVFS5_TREE_EXTENTS);
			t->first = e[0].off;
			t->end = ADVFS_W64(2 * key + 1);
			e[0].at = ADVFS_W64(advfs5_addr(1, 5000));
		} else if (i == 2 && how == 3) {
			/* The one that goes away */
			e[1].at = e[0].at;
		}
	}
	((advfs5_extent_t *)(blk[2] + sizeof(advfs5_blk_t) +
	    sizeof(advfs5_tree_t)))[1].off = ADVFS_W64(2 * key);
	s->ix.root = addr[2];
	s->ix.height = 2;
	s->ix.count = 2;
	pool_end(&s->pool, true);
	pool_begin(&s->pool);
	FUZZ_CHECK(advfs5_index_remove(&s->ix, &s->io, 7, 5) ==
	    (how ? ADVFS5_MAP_DAMAGED : ADVFS5_MAP_OK));
	FUZZ_CHECK(how || (s->ix.root == addr[1] && s->ix.height == 1 &&
	    s->ix.count == 1 && pool_used(&s->pool) == 1));
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct fuzz_in in = { data, size };
	struct state *s = calloc(1, sizeof(*s));
	uint8_t max = fuzz_u8(&in);
	uint32_t i;

	FUZZ_CHECK(s != NULL);
	s->io.ctx = &s->pool;
	s->io.blk_size = POOL_SIZE;
	s->io.tree_max = 4 + max % (advfs5_tree_max(POOL_SIZE) - 3);
	s->pool.max = s->io.tree_max;
	s->io.get = pool_get;
	s->io.alloc = pool_alloc;
	s->io.free = pool_free;
	s->io.look = pool_look;
	if (max >= 0xEC && max < 0xF0) {
		one_child(s, max & 3);
		pool_done(&s->pool);
		free(s);
		return 0;
	}
	if (max >= 0xF0)
		tall(s, ADVFS5_INDEX_MAX_HEIGHT - max % 3);
	pool_begin(&s->pool);
	FUZZ_CHECK(s->ix.height || advfs5_index_cut(&s->ix, &s->io) ==
	    ADVFS5_MAP_OK);
	for (i = 0; i < 1000 && in.n; i++)
		one(s, &in);
	s->pool.fail = 0;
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
