/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_map.c -- changes of the map of a file, also in a damaged tree
 *
 * Input: sizes of blocks and lists, then changes. One of them damages a block or the
 * root. Until then the map has to agree with a simple model, and refuses only what the
 * model refuses.
 */

#include "pool.h"

#define FILE_BLKS	512U

struct state {
	struct pool		pool;
	struct advfs5_map	m;
	struct advfs5_map_io	io;
	uint64_t		model[FILE_BLKS];	/* as on the disk */
	uint32_t		end;		/* of the last piece */
	uint32_t		ops;
	bool			damaged;
	bool			wrong_count;	/* and nothing else is */
};

static uint64_t
at_of(const struct advfs5_extent *x, uint64_t i)
{
	return !x->vd ? ADVFS5_EXT_HOLE : advfs5_addr(x->vd, x->blk + i) |
	    (x->unwritten ? ADVFS5_EXT_UNWRITTEN : 0);
}

/* After a change that has worked */
static void
model_set(struct state *s, const struct advfs5_extent *x)
{
	uint64_t i;

	if (!x->vd && x->off >= s->end)
		return;
	for (; s->end < x->off; s->end++)
		s->model[s->end] = ADVFS5_EXT_HOLE;
	for (i = 0; i < x->len; i++)
		s->model[x->off + i] = at_of(x, i);
	if (s->end < x->off + x->len)
		s->end = (uint32_t)(x->off + x->len);
}

static void
compare(struct state *s)
{
	struct advfs5_extent x;
	uint64_t off = 0, i, n = 0;
	uint32_t runs = 0, used = pool_used(&s->pool);

	s->pool.fail = 0;
	/* Pieces that go on where the last one ends are one, but for the ends of
	 * blocks of the tree */
	for (i = 0; i < s->end; i++)
		runs += i == 0 || s->model[i] != (s->model[i - 1] ==
		    ADVFS5_EXT_HOLE ? ADVFS5_EXT_HOLE : s->model[i - 1] + 1);
	FUZZ_CHECK(s->m.count >= runs && s->m.count <= runs +
	    (used ? used - 1 : 0));
	pool_begin(&s->pool);
	for (;;) {
		FUZZ_CHECK(advfs5_map_get(&s->m, &s->io, off, &x) ==
		    ADVFS5_MAP_OK);
		FUZZ_CHECK(x.off == off && x.len != 0);
		if (off == s->end) {
			FUZZ_CHECK(x.vd == 0 && x.off + x.len == ~0ULL);
			break;
		}
		FUZZ_CHECK(x.off + x.len <= s->end);
		for (i = 0; i < x.len; i++)
			FUZZ_CHECK(s->model[off + i] == at_of(&x, i));
		off += x.len;
	}
	FUZZ_CHECK(!s->pool.is_free);
	/* No block is lost, and the root knows the number of pieces */
	if (s->m.height == 0) {
		FUZZ_CHECK(used == 0);
		return;
	}
	FUZZ_CHECK(used == pool_count(&s->pool, s->m.root,
	    s->m.height, &n));
	FUZZ_CHECK(s->m.count == n);
}

/* The root has a number of pieces that cannot be */
static void
check_count(struct state *s)
{
	const struct advfs5_map before = s->m;
	struct advfs5_extent x = { .len = 1, .vd = 1, .blk = 5000 }, y;

	s->pool.fail = 0;
	pool_begin(&s->pool);
	FUZZ_CHECK(advfs5_map_get(&s->m, &s->io, 0, &y) == ADVFS5_MAP_DAMAGED);
	/* Not if the only leaf had no room, as then there are two */
	FUZZ_CHECK(advfs5_map_set(&s->m, &s->io, &x) == ADVFS5_MAP_DAMAGED ||
	    s->pool.full || before.height == ADVFS5_TREE_MAX_HEIGHT ||
	    s->m.height != before.height);
	s->m = before;
	pool_end(&s->pool, false);
	pool_begin(&s->pool);
	FUZZ_CHECK(advfs5_map_cut(&s->m, &s->io, 0, &y) == ADVFS5_MAP_DAMAGED);
	s->m = before;
	pool_end(&s->pool, false);
}

static void
damage(struct state *s, struct fuzz_in *in)
{
	uint8_t what = fuzz_u8(in);
	const bool first = !s->damaged;
	uint64_t x;

	if (s->m.height == 0)
		return;
	if (what % 8) {
		if (pool_damage(&s->pool, in)) {
			s->damaged = true;
			s->wrong_count = false;
		}
		return;
	}
	/* The record of the root, as far as it is not refused */
	x = fuzz_num(in);
	s->wrong_count = false;
	switch (what >> 3 & 3) {
	case 0:
		s->m.height = 1 + (uint32_t)x % ADVFS5_TREE_MAX_HEIGHT;
		break;
	case 1:
		s->m.root = advfs5_addr(1, POOL_FIRST + x % 16);
		break;
	default:
		if (!x || x == s->m.count)
			return;
		s->m.count = x;
		s->wrong_count = first;
		if (first && (s->m.height == 1 || x == 1))
			check_count(s);
		break;
	}
	s->damaged = true;
}

/* Is the range in one piece of the map, or behind the last one? Only then it can get
 * another place. */
static bool
in_one(struct state *s, const struct advfs5_extent *x)
{
	const uint32_t fail = s->pool.fail;
	struct advfs5_extent old;

	if (x->off >= s->end)
		return true;
	s->pool.fail = 0;
	FUZZ_CHECK(advfs5_map_get(&s->m, &s->io, x->off, &old) ==
	    ADVFS5_MAP_OK);
	s->pool.fail = fail;
	return x->len <= old.off + old.len - x->off;
}

/* Why should it not work? There is a limit for the height, and the pool is small. */
static void
judge(const struct state *s, enum advfs5_map_state state, bool right)
{
	if (state == ADVFS5_MAP_IO || s->pool.full)
		FUZZ_CHECK(s->pool.full && state == ADVFS5_MAP_IO);
	else if (state == ADVFS5_MAP_FULL)
		FUZZ_CHECK(s->m.height == ADVFS5_TREE_MAX_HEIGHT);
	else
		FUZZ_CHECK(state == (right ? ADVFS5_MAP_OK :
		    ADVFS5_MAP_RANGE));
}

/* What the caller must not ask for */
static void
refuse(struct state *s, uint8_t how)
{
	const struct advfs5_map before = s->m;
	struct advfs5_extent x = { .len = 1, .vd = 1, .blk = 5000 };
	struct advfs5_map_io io = s->io;
	enum advfs5_map_state state;
	uint64_t to = 5;

	pool_begin(&s->pool);
	switch (how % 8) {
	case 0:
		io.list_max = ADVFS5_LIST_MAX + 1;
		io.tree_max = 200;
		break;
	case 1:
		io.list_max = 1;
		io.tree_max = 3;
		break;
	case 2:
		io.list_max = 10;
		io.tree_max = 11;
		break;
	case 3:
		io.tree_max = advfs5_tree_max(POOL_SIZE) + 1;
		break;
	case 4:
		x.vd = 0;
		break;
	case 5:
		x.blk = 63;
		break;
	case 6:
		to = 0;
		break;
	case 7:
		to = 1ULL << 51;
		break;
	}
	if (how % 8 < 4)
		state = advfs5_map_set(&s->m, &io, &x);
	else
		state = advfs5_map_move(&s->m, &io, &x, to);
	FUZZ_CHECK(state == ADVFS5_MAP_RANGE && s->pool.changed == 0 &&
	    memcmp(&s->m, &before, sizeof(before)) == 0);
}

/* Any numbers in a map without damage. The model has no room for them, so what has
 * worked is thrown away after a look at it. */
static void
extreme(struct state *s, struct fuzz_in *in)
{
	const struct advfs5_map before = s->m;
	const uint8_t how = fuzz_u8(in);
	struct advfs5_extent x = { 0 }, y;
	enum advfs5_map_state state;
	bool right;

	if (how & 0x20) {
		refuse(s, how);
		return;
	}
	x.off = fuzz_num(in);
	x.len = fuzz_num(in);
	if (how & 7) {
		x.vd = how & 8 ? fuzz_u16(in) : 1;
		x.blk = fuzz_num(in);
	}
	x.unwritten = how & 0x10;
	right = x.len != 0 && x.off < 1ULL << 51 &&
	    x.len <= (1ULL << 51) - x.off;
	right = right && (x.vd ? x.vd <= 255 && x.blk >= 64 &&
	    x.blk < 1ULL << 52 && x.len <= (1ULL << 52) - x.blk :
	    !x.unwritten);
	pool_begin(&s->pool);
	right = right && in_one(s, &x);
	state = advfs5_map_set(&s->m, &s->io, &x);
	judge(s, state, right);
	if (state == ADVFS5_MAP_OK) {
		pool_check(&s->pool);
		FUZZ_CHECK(advfs5_map_get(&s->m, &s->io, x.off, &y) ==
		    ADVFS5_MAP_OK);
		FUZZ_CHECK(y.vd == x.vd && y.unwritten == x.unwritten);
		FUZZ_CHECK(y.off <= x.off && (!x.vd || y.off + y.len >=
		    x.off + x.len));
		FUZZ_CHECK(!x.vd || y.blk + (x.off - y.off) == x.blk);
	}
	pool_end(&s->pool, false);
	s->m = before;
}

static void
one(struct state *s, struct fuzz_in *in)
{
	const uint8_t op = fuzz_u8(in);
	const struct advfs5_map before = s->m;
	struct advfs5_extent x = { 0 }, was;
	enum advfs5_map_state state;
	uint64_t to = 0, far, i, saved[FILE_BLKS];
	bool right = true;

	if (op >= 0xF0) {
		s->pool.fail = 0;
		if (op & 8 && !s->damaged)
			extreme(s, in);
		else
			damage(s, in);
		return;
	}
	pool_begin(&s->pool);
	x.off = fuzz_u8(in) | (op & 1) << 8;
	x.len = 1 + (op >> 1 & 7);
	if (op & 0x80 && s->damaged) {
		/* Any numbers. The model does not matter any more. */
		x.off = fuzz_num(in);
		x.len = fuzz_num(in);
	} else if (x.off + x.len > FILE_BLKS) {
		x.len = FILE_BLKS - x.off;
	}
	switch (op >> 4 & 7) {
	case 0:
	case 1:
	case 2:
	case 3:
		x.vd = 1 + (op >> 4 & 1);
		x.blk = 5000 + fuzz_u16(in);
		x.unwritten = op >> 5 & 1;
		right = s->damaged || in_one(s, &x);
		state = advfs5_map_set(&s->m, &s->io, &x);
		break;
	case 4:
		right = s->damaged || in_one(s, &x);
		state = advfs5_map_set(&s->m, &s->io, &x);
		break;
	case 5:
		state = advfs5_map_cut(&s->m, &s->io, x.off, &was);
		break;
	case 6:
		/* A piece that is there, to a place not far away */
		state = advfs5_map_get(&s->m, &s->io, x.off, &x);
		if (state != ADVFS5_MAP_OK || x.vd == 0)
			break;
		if (x.len > 16)
			x.len = 16;
		to = x.off + (uint64_t)(int64_t)(int8_t)fuzz_u8(in);
		if (!s->damaged && (to >= FILE_BLKS ||
		    to + x.len > FILE_BLKS)) {
			pool_end(&s->pool, false);
			s->pool.fail = 0;
			return;
		}
		was = x;
		/* The end that is further away has to be in a hole */
		far = to > x.off ? to + x.len - 1 : to;
		right = to != x.off && (far >= s->end || s->damaged ||
		    s->model[far] == ADVFS5_EXT_HOLE);
		state = advfs5_map_move(&s->m, &s->io, &x, to);
		break;
	default:
		if (op & 8) {
			/* The next change cannot have one of its blocks */
			s->pool.fail = 1 + fuzz_u8(in) % 16;
			return;
		}
		state = advfs5_map_get(&s->m, &s->io, x.off, &was);
		if (state == ADVFS5_MAP_OK)
			FUZZ_CHECK(was.len != 0 && (was.off <= x.off));
		break;
	}
	s->pool.fail = 0;
	FUZZ_CHECK(advfs5_map_strstate(state)[0] != '\0');
	FUZZ_CHECK(s->m.height <= ADVFS5_TREE_MAX_HEIGHT);
	/* A record with a tree and no pieces is refused when it is read again */
	if (state == ADVFS5_MAP_OK && s->m.height)
		FUZZ_CHECK(s->m.count != 0 && (s->m.count <= 1ULL << 60 ||
		    s->m.count == before.count));
	if ((op >> 4 & 7) < 6) {
		FUZZ_CHECK(s->pool.news <= ADVFS5_MAP_NEW_BLKS);
		FUZZ_CHECK(s->pool.changed <= ADVFS5_MAP_BLKS);
	}
	if ((op >> 4 & 7) == 6 && state == ADVFS5_MAP_RANGE && !s->damaged)
		FUZZ_CHECK(pool_same(&s->pool) &&
		    memcmp(&s->m, &before, sizeof(before)) == 0);
	/* The caller keeps all changes, or none */
	pool_end(&s->pool, state == ADVFS5_MAP_OK);
	if (state != ADVFS5_MAP_OK)
		s->m = before;
	if (s->damaged)
		return;
	judge(s, state, right);
	/* When it is a list and when a tree. In between it stays as it is. */
	if (state == ADVFS5_MAP_OK && (op >> 4 & 7) < 5)
		FUZZ_CHECK(before.height || !s->m.height ==
		    (s->m.count <= s->io.list_max));
	if (state == ADVFS5_MAP_OK && (op >> 4 & 7) == 5 && was.len)
		FUZZ_CHECK(s->m.height != 1 ||
		    s->m.count > s->io.list_max / 2);
	if (state == ADVFS5_MAP_OK) {
		switch (op >> 4 & 7) {
		case 5:
			if (was.len == 0)
				break;
			FUZZ_CHECK(was.off + was.len == s->end &&
			    was.off >= x.off);
			for (i = 0; i < was.len; i++)
				FUZZ_CHECK(s->model[was.off + i] ==
				    at_of(&was, i));
			s->end = (uint32_t)was.off;
			break;
		case 6:
			if (x.vd == 0)
				break;
			/* What was moved is a part of the piece */
			FUZZ_CHECK(x.len != 0 && x.off >= was.off &&
			    x.off + x.len <= was.off + was.len &&
			    x.blk - was.blk == x.off - was.off);
			to += x.off - was.off;
			memcpy(saved, s->model, sizeof(saved));
			was = x;
			was.vd = 0;
			was.unwritten = false;
			model_set(s, &was);
			for (i = 0; i < x.len; i++)
				FUZZ_CHECK(to + i >= s->end ||
				    s->model[to + i] == ADVFS5_EXT_HOLE);
			was = x;
			was.off = to;
			model_set(s, &was);
			break;
		case 7:
			break;
		default:
			model_set(s, &x);
			break;
		}
	}
	/* This takes much longer than the change */
	if (s->ops++ % 16 == 0)
		compare(s);
}

/* Begin with a tree that is very high */
static void
tall(struct state *s, uint32_t height)
{
	const uint32_t n = pool_tall_count(height);
	uint64_t right[ADVFS5_TREE_MAX_HEIGHT] = { 0 }, key = n * 8, i;

	s->io.list_max = 2;
	s->io.tree_max = 4;
	s->pool.max = 4;
	s->end = n * 8;
	for (i = 0; i < s->end; i++)
		s->model[i] = advfs5_addr(1, 5000 + i / 8 * 24 + i % 8);
	pool_begin(&s->pool);
	s->m.root = pool_tall(&s->pool, ADVFS5_TREE_EXTENTS, height - 1, true,
	    right, &key);
	s->m.height = height;
	s->m.count = n;
	pool_end(&s->pool, true);
	compare(s);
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
	s->io.list_max = max % (ADVFS5_LIST_MAX + 1);
	s->io.tree_max = 4 + fuzz_u8(&in) % (advfs5_tree_max(POOL_SIZE) - 3);
	if (s->io.tree_max < s->io.list_max + 2)
		s->io.tree_max = s->io.list_max + 2;
	s->pool.max = s->io.tree_max;
	s->io.get = pool_get;
	s->io.alloc = pool_alloc;
	s->io.free = pool_free;
	if (max >= 0xF0)
		tall(s, ADVFS5_TREE_MAX_HEIGHT - max % 3);
	for (i = 0; i < 400 && in.n; i++)
		one(s, &in);
	if (!s->damaged)
		compare(s);
	s->pool.fail = 0;
	/* Cutting all of it off ends, whatever is in it */
	for (i = 0; s->m.count; i++) {
		struct advfs5_extent gone;
		enum advfs5_map_state state;

		FUZZ_CHECK(s->damaged || i <= FILE_BLKS);
		if (i > 4 * FILE_BLKS)
			break;
		pool_begin(&s->pool);
		state = advfs5_map_cut(&s->m, &s->io, 0, &gone);
		if (state != ADVFS5_MAP_OK) {
			FUZZ_CHECK(s->damaged && (!s->wrong_count ||
			    state == ADVFS5_MAP_DAMAGED));
			break;
		}
		FUZZ_CHECK(gone.len != 0);
		pool_end(&s->pool, true);
	}
	/* Somebody has to notice this before all is gone */
	FUZZ_CHECK(!s->wrong_count || s->m.height);
	if (!s->damaged)
		FUZZ_CHECK(s->m.height == 0 && pool_used(&s->pool) == 0);
	pool_done(&s->pool);
	free(s);
	return 0;
}
