/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_map.c -- changes of the map of a file, also in a damaged tree
 *
 * Input: sizes of blocks and lists, then changes. One of them damages a block or the
 * root. Until then the map has to agree with a simple model.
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
	uint64_t off = 0, i;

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
	/* At the root, a tree has 1 block, or 2 and more below it */
	FUZZ_CHECK(s->m.height ? pool_used(&s->pool) >= s->m.height :
	    pool_used(&s->pool) == 0);
}

static void
damage(struct state *s, struct fuzz_in *in)
{
	uint8_t what = fuzz_u8(in);
	uint64_t x;

	if (s->m.height == 0)
		return;
	if (what % 8) {
		s->damaged |= pool_damage(&s->pool, in, s->io.tree_max);
		return;
	}
	/* The record of the root, as far as it is not refused */
	x = fuzz_num(in);
	switch (what >> 3 & 3) {
	case 0:
		s->m.height = 1 + (uint32_t)x % ADVFS5_TREE_MAX_HEIGHT;
		break;
	case 1:
		s->m.root = advfs5_addr(1, POOL_FIRST + x % 16);
		break;
	default:
		s->m.count = x ? x : 1;
		break;
	}
	s->damaged = true;
}

static void
one(struct state *s, struct fuzz_in *in)
{
	const uint8_t op = fuzz_u8(in);
	const struct advfs5_map before = s->m;
	struct advfs5_extent x = { 0 }, was;
	enum advfs5_map_state state;
	uint64_t to = 0, i, saved[FILE_BLKS];

	if (op >= 0xF0) {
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
		state = advfs5_map_set(&s->m, &s->io, &x);
		break;
	case 4:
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
			return;
		}
		was = x;
		state = advfs5_map_move(&s->m, &s->io, &x, to);
		break;
	default:
		state = advfs5_map_get(&s->m, &s->io, x.off, &was);
		if (state == ADVFS5_MAP_OK)
			FUZZ_CHECK(was.len != 0 && (was.off <= x.off));
		break;
	}
	FUZZ_CHECK(advfs5_map_strstate(state)[0] != '\0');
	FUZZ_CHECK(s->m.height <= ADVFS5_TREE_MAX_HEIGHT);
	/* A record with a tree and no pieces is refused when it is read again */
	if (state == ADVFS5_MAP_OK && s->m.height)
		FUZZ_KNOWN(s->m.count != 0);
	if ((op >> 4 & 7) < 6) {
		FUZZ_CHECK(s->pool.news <= ADVFS5_MAP_NEW_BLKS);
		FUZZ_CHECK(s->pool.changed <= ADVFS5_MAP_BLKS);
	}
	/* The caller keeps all changes, or none */
	pool_end(&s->pool, state == ADVFS5_MAP_OK);
	if (state != ADVFS5_MAP_OK)
		s->m = before;
	if (s->damaged)
		return;
	FUZZ_CHECK(state != ADVFS5_MAP_DAMAGED);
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

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct fuzz_in in = { data, size };
	struct state *s = calloc(1, sizeof(*s));
	uint32_t i;

	FUZZ_CHECK(s != NULL);
	s->io.ctx = &s->pool;
	s->io.blk_size = POOL_SIZE;
	s->io.list_max = fuzz_u8(&in) % (ADVFS5_LIST_MAX + 1);
	s->io.tree_max = 4 + fuzz_u8(&in) % (advfs5_tree_max(POOL_SIZE) - 3);
	if (s->io.tree_max < s->io.list_max + 2)
		s->io.tree_max = s->io.list_max + 2;
	s->io.get = pool_get;
	s->io.alloc = pool_alloc;
	s->io.free = pool_free;
	for (i = 0; i < 400 && in.n; i++)
		one(s, &in);
	if (!s->damaged)
		compare(s);
	pool_done(&s->pool);
	free(s);
	return 0;
}
