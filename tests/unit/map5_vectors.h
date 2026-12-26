/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * map5_vectors.h -- changes of the map of a file of version 5, against a simple
 * model of it
 *
 * For test_map5 and for the KUnit tests of the module. A history is a number.
 */

#ifndef _MAP5_VECTORS_H
#define _MAP5_VECTORS_H

#include "advfs/advfs_compat.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_map.h"

#define MAP5_SIZE	4096U
#define MAP5_POOL	1200U		/* blocks of trees */
#define MAP5_FIRST	1000U		/* address of the first one */
#define MAP5_FILE	1000U		/* blocks of the file */
#define MAP5_WALKS	40U		/* so often, all of it is compared */

struct map5_test {
	uint8_t		blk[MAP5_POOL][MAP5_SIZE];
	bool		used[MAP5_POOL];
	uint32_t	nr_used;
	uint32_t	news;		/* in this change */
	uint64_t	model[MAP5_FILE];	/* as on the disk, 0 is behind
						 * the end */
	uint64_t	rnd;
	uint32_t	line;		/* of the first failure */
	uint32_t	highest;
	bool		full;		/* the tree is as high as it can be */
};

static const uint8_t map5_uuid[16] = { 5, 5 };

#define MAP5_CHECK(t, x)						\
	do {								\
		if (!(x) && !(t)->line)					\
			(t)->line = __LINE__;				\
	} while (0)

static uint32_t
map5_rnd(struct map5_test *t, uint32_t n)
{
	t->rnd ^= t->rnd << 13;
	t->rnd ^= t->rnd >> 7;
	t->rnd ^= t->rnd << 17;
	return (uint32_t)(t->rnd >> 33) % n;
}

static void *
map5_get(void *ctx, uint64_t addr)
{
	struct map5_test *t = ctx;
	uint64_t i = advfs5_addr_blk(addr) - MAP5_FIRST;

	if (advfs5_addr_vd(addr) != 1 || i >= MAP5_POOL || !t->used[i]) {
		MAP5_CHECK(t, false);
		return NULL;
	}
	return t->blk[i];
}

static void *
map5_alloc(void *ctx, uint64_t *addr)
{
	struct map5_test *t = ctx;
	const struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_TREE,
		.fileset = 1, .file = 20 };
	uint32_t i;

	for (i = 0; i < MAP5_POOL && t->used[i]; i++)
		;
	if (i == MAP5_POOL) {
		MAP5_CHECK(t, false);
		return NULL;
	}
	t->used[i] = true;
	t->nr_used++;
	t->news++;
	*addr = advfs5_addr(1, MAP5_FIRST + i);
	advfs5_blk_init(t->blk[i], MAP5_SIZE, map5_uuid, *addr, &owner);
	return t->blk[i];
}

static bool
map5_free(void *ctx, uint64_t addr)
{
	struct map5_test *t = ctx;
	void *blk = map5_get(ctx, addr);

	if (blk == NULL)
		return false;
	memset(blk, 0xDD, MAP5_SIZE);
	t->used[advfs5_addr_blk(addr) - MAP5_FIRST] = false;
	t->nr_used--;
	return true;
}

/* A piece that was read, against the model. The next one begins at *off. */
static void
map5_piece(struct map5_test *t, const struct advfs5_extent *x, uint64_t *off)
{
	uint64_t i;

	MAP5_CHECK(t, x->off == *off && x->len && x->off + x->len <= MAP5_FILE);
	for (i = 0; i < x->len && !t->line; i++) {
		uint64_t at = x->vd ? advfs5_addr(x->vd, x->blk + i) |
		    (x->unwritten ? ADVFS5_EXT_UNWRITTEN : 0) :
		    ADVFS5_EXT_HOLE;

		MAP5_CHECK(t, t->model[x->off + i] == at);
	}
	*off += x->len;
}

/* Read all of the map, as somebody would who does not know how it was made */
static void
map5_compare(struct map5_test *t, const struct advfs5_map *m, uint32_t max)
{
	uint64_t next[ADVFS5_TREE_MAX_HEIGHT] = { 0 }, off = 0, pieces = 0;
	struct advfs5_tree_want want = { 0, 0, ~0ULL };
	uint32_t at[ADVFS5_TREE_MAX_HEIGHT] = { 0 }, blks = 0, level, i;
	const uint8_t *blk[ADVFS5_TREE_MAX_HEIGHT] = { NULL };
	struct advfs5_extent x;
	uint64_t addr = m->root;

	if (m->height > t->highest)
		t->highest = m->height;
	if (m->height == 0) {
		for (i = 0; i < m->count && !t->line; i++, pieces++) {
			MAP5_CHECK(t, advfs5_extent_get(&m->list[i],
			    ADVFS_R64(m->list[i + 1].off), MAP5_SIZE, &x));
			map5_piece(t, &x, &off);
		}
		MAP5_CHECK(t, !m->list[m->count].at &&
		    ADVFS_R64(m->list[m->count].off) == off);
		goto end;
	}
	level = m->height - 1;
	want.level = level;
	while (!t->line) {
		const advfs5_tree_t *h;
		uint32_t n;

		if (blk[level] == NULL) {
			blk[level] = map5_get(t, addr);
			if (blk[level] == NULL)
				return;
			MAP5_CHECK(t, advfs5_tree_check(blk[level], MAP5_SIZE,
			    &i) == ADVFS5_TREE_OK);
			MAP5_CHECK(t, advfs5_tree_fits(blk[level], &want) ==
			    ADVFS5_TREE_OK);
			h = (const advfs5_tree_t *)(blk[level] +
			    sizeof(advfs5_blk_t));
			/* The one on its left leads here */
			MAP5_CHECK(t, !next[level] || next[level] == addr);
			next[level] = ADVFS_R64(h->right);
			MAP5_CHECK(t, ADVFS_R32(h->count) <= max);
			at[level] = 0;
			blks++;
		}
		h = (const advfs5_tree_t *)(blk[level] + sizeof(advfs5_blk_t));
		n = ADVFS_R32(h->count);
		if (at[level] == n) {
			blk[level] = NULL;
			if (++level == m->height)
				break;
		} else if (level) {
			addr = advfs5_tree_child(blk[level], at[level]++,
			    &want);
			level--;
		} else {
			MAP5_CHECK(t, advfs5_tree_piece(blk[0], MAP5_SIZE,
			    at[0]++, &x));
			map5_piece(t, &x, &off);
			pieces++;
		}
	}
end:
	MAP5_CHECK(t, pieces == m->count && blks == t->nr_used);
	MAP5_CHECK(t, off == MAP5_FILE || !t->model[off]);
}

/* A piece for a place where the model has only one, or nothing */
static void
map5_choose(struct map5_test *t, struct advfs5_extent *x)
{
	uint32_t end = 0, i, len = 1 + map5_rnd(t, map5_rnd(t, 4) ? 4 : 40);

	while (end < MAP5_FILE && t->model[end])
		end++;
	i = map5_rnd(t, 3) ? map5_rnd(t, end + 1) :
	    end + map5_rnd(t, 3) * map5_rnd(t, 5);
	if (i >= MAP5_FILE)
		i = MAP5_FILE - 1;
	x->off = i;
	for (x->len = 1; x->len < len && i + x->len < MAP5_FILE; x->len++) {
		uint64_t a = t->model[i + x->len - 1], b = t->model[i + x->len];

		if (i >= end)
			continue;
		if (b != (a & ADVFS5_EXT_HOLE ? a : a + 1))
			break;
	}
	if (i < end && !(t->model[i] & ADVFS5_EXT_HOLE) &&
	    map5_rnd(t, 4) == 0) {
		/* The same blocks, after they were written, or the reverse */
		x->vd = advfs5_addr_vd(t->model[i] & ADVFS5_EXT_ADDR);
		x->blk = advfs5_addr_blk(t->model[i] & ADVFS5_EXT_ADDR);
		x->unwritten = !(t->model[i] & ADVFS5_EXT_UNWRITTEN);
		return;
	}
	x->vd = map5_rnd(t, 5) ? 1 + map5_rnd(t, 2) : 0;
	x->unwritten = x->vd && map5_rnd(t, 4) == 0;
	x->blk = 0;
	if (x->vd) {
		x->blk = 100000 + map5_rnd(t, 1000000);
		/* It can go on where the one before ends */
		if (i && !(t->model[i - 1] & ADVFS5_EXT_HOLE) &&
		    t->model[i - 1] && map5_rnd(t, 3) == 0) {
			uint64_t a = t->model[i - 1];

			x->vd = advfs5_addr_vd(a & ADVFS5_EXT_ADDR);
			x->blk = advfs5_addr_blk(a & ADVFS5_EXT_ADDR) + 1;
			x->unwritten = !!(a & ADVFS5_EXT_UNWRITTEN) ^
			    (map5_rnd(t, 4) == 0);
		}
	}
}

static void
map5_model_set(struct map5_test *t, const struct advfs5_extent *x)
{
	uint64_t i;

	if (!x->vd && !t->model[x->off])
		return;
	for (i = x->off; i && !t->model[i - 1]; i--)
		t->model[i - 1] = ADVFS5_EXT_HOLE;
	for (i = 0; i < x->len; i++)
		t->model[x->off + i] = !x->vd ? ADVFS5_EXT_HOLE :
		    advfs5_addr(x->vd, x->blk + i) |
		    (x->unwritten ? ADVFS5_EXT_UNWRITTEN : 0);
}

/*
 * What is one piece for the model can be two in a tree, one at the end of a
 * block and one at the start of the next. Then it takes two changes.
 */
static void
map5_set(struct map5_test *t, struct advfs5_map *m,
    const struct advfs5_map_io *io, const struct advfs5_extent *all)
{
	struct advfs5_extent x = *all;
	enum advfs5_map_state state;
	uint32_t refused = 0;

	while (x.len && !t->line) {
		t->news = 0;
		state = advfs5_map_set(m, io, &x);
		MAP5_CHECK(t, t->news <= ADVFS5_MAP_NEW_BLKS);
		if (state == ADVFS5_MAP_RANGE && m->height && x.len > 1) {
			MAP5_CHECK(t, refused++ < 1000);
			x.len--;
			continue;
		}
		t->full = state == ADVFS5_MAP_FULL &&
		    m->height == ADVFS5_TREE_MAX_HEIGHT;
		if (t->full)
			return;
		MAP5_CHECK(t, state == ADVFS5_MAP_OK);
		map5_model_set(t, &x);
		if (x.vd)
			x.blk += x.len;
		x.off += x.len;
		x.len = all->off + all->len - x.off;
	}
}

/* Shorten it to end, one piece at a time */
static void
map5_shorten(struct map5_test *t, struct advfs5_map *m,
    const struct advfs5_map_io *io, uint64_t end)
{
	struct advfs5_extent x;
	uint64_t i, last = MAP5_FILE;

	while (last && !t->model[last - 1])
		last--;
	while (!t->line) {
		MAP5_CHECK(t, advfs5_map_cut(m, io, end, &x) == ADVFS5_MAP_OK);
		if (!x.len)
			break;
		/* It has what the model has there */
		MAP5_CHECK(t, x.off + x.len == last && x.off >= end);
		i = x.off;
		map5_piece(t, &x, &i);
		for (i = x.off; i < last && !t->line; i++)
			t->model[i] = 0;
		last = x.off;
	}
	MAP5_CHECK(t, last <= end);
}

/* The piece with each block, and behind the end */
static void
map5_look(struct map5_test *t, struct advfs5_map *m,
    const struct advfs5_map_io *io)
{
	uint64_t off = map5_rnd(t, MAP5_FILE), i, end = 0;
	struct advfs5_extent x;

	while (end < MAP5_FILE && t->model[end])
		end++;
	MAP5_CHECK(t, advfs5_map_get(m, io, off, &x) == ADVFS5_MAP_OK);
	if (off >= end) {
		MAP5_CHECK(t, !x.vd && x.off == end && x.off + x.len == ~0ULL);
		return;
	}
	MAP5_CHECK(t, x.off <= off && off < x.off + x.len);
	i = x.off;
	map5_piece(t, &x, &i);
}

/*
 * Move everything from off on by a few blocks to the front, over what was there, or
 * to the back, as when a range is taken out of a file or put into it.
 */
static void
map5_shift(struct map5_test *t, struct advfs5_map *m,
    const struct advfs5_map_io *io)
{
	uint64_t by = 1 + map5_rnd(t, 30), off, end = 0, pos, skip;
	bool back = map5_rnd(t, 2) == 0;
	struct advfs5_extent x, hole = { 0 };
	enum advfs5_map_state state;

	while (end < MAP5_FILE && t->model[end])
		end++;
	if (end < 2 * by || (back && end + by > MAP5_FILE))
		return;
	off = by + map5_rnd(t, (uint32_t)(end - by));
	if (!back) {
		/* What goes away, in what the map has as one piece */
		hole.off = off - by;
		while (hole.off < off && !t->line) {
			MAP5_CHECK(t, advfs5_map_get(m, io, hole.off, &x) ==
			    ADVFS5_MAP_OK);
			hole.len = x.off + x.len - hole.off;
			if (hole.len > off - hole.off)
				hole.len = off - hole.off;
			state = advfs5_map_set(m, io, &hole);
			t->full = state == ADVFS5_MAP_FULL &&
			    m->height == ADVFS5_TREE_MAX_HEIGHT;
			if (t->full)
				return;
			MAP5_CHECK(t, state == ADVFS5_MAP_OK);
			map5_model_set(t, &hole);
			hole.off += hole.len;
		}
	}
	for (pos = back ? end : off; !t->line && (back ? pos > off :
	    pos < end);) {
		MAP5_CHECK(t, advfs5_map_get(m, io, back ? pos - 1 : pos, &x) ==
		    ADVFS5_MAP_OK);
		/* Only what is still to be done */
		skip = !back ? pos - x.off : x.off < off ? off - x.off : 0;
		x.len = (back ? pos : x.off + x.len) - x.off - skip;
		x.off += skip;
		if (x.vd) {
			x.blk += skip;
			if (map5_rnd(t, 8) == 0) {
				/* Further than any file, and nothing changes */
				struct advfs5_extent y = x;

				MAP5_CHECK(t, advfs5_map_move(m, io, &y,
				    (1ULL << 63) - x.off - 1) ==
				    ADVFS5_MAP_RANGE);
			}
			t->news = 0;
			state = advfs5_map_move(m, io, &x, back ? x.off + by :
			    x.off - by);
			MAP5_CHECK(t, t->news <= 3 * ADVFS5_MAP_NEW_BLKS);
			t->full = state == ADVFS5_MAP_FULL &&
			    m->height == ADVFS5_TREE_MAX_HEIGHT;
			if (t->full)
				return;
			MAP5_CHECK(t, state == ADVFS5_MAP_OK);
			hole.off = x.off;
			hole.len = x.len;
			map5_model_set(t, &hole);
			hole = x;
			hole.off = back ? x.off + by : x.off - by;
			map5_model_set(t, &hole);
			memset(&hole, 0, sizeof(hole));
		}
		pos = back ? x.off : x.off + x.len;
	}
}

/* Pieces that no file can have change nothing. *m is not empty. */
static void
map5_impossible(struct map5_test *t, struct advfs5_map *m,
    const struct advfs5_map_io *io)
{
	static const struct advfs5_extent no[] = {
		{ .off = 0, .len = 1, .vd = 256, .blk = 5000 },
		{ .off = 0, .len = 1, .vd = 257, .blk = 5000 },
		{ .off = 0, .len = 1, .vd = 1, .blk = 0 },
		{ .off = 0, .len = 1, .vd = 1, .blk = 63 },
		{ .off = 0, .len = 1, .vd = 1, .blk = 1ULL << 52 },
		{ .off = 0, .len = 4, .vd = 1, .blk = (1ULL << 52) - 2 },
		{ .off = 0, .len = 1, .unwritten = true },
		{ .off = 0, .len = 0, .vd = 1, .blk = 5000 },
		{ .off = 0, .len = ~0ULL, .vd = 1, .blk = 5000 },
		{ .off = 1ULL << 51, .len = 4, .vd = 1, .blk = 5000 },
		{ .off = ~0ULL, .len = 2, .vd = 1, .blk = 5000 },
	};
	uint32_t i;

	for (i = 0; i < sizeof(no) / sizeof(no[0]); i++)
		MAP5_CHECK(t, advfs5_map_set(m, io, &no[i]) ==
		    ADVFS5_MAP_RANGE);
}

/* Run a history. The line of the first failure, or 0. */
static uint32_t
map5_run(struct map5_test *t, uint32_t seed, uint32_t changes)
{
	struct advfs5_map_io io = {
		.ctx = t, .blk_size = MAP5_SIZE,
		.get = map5_get, .alloc = map5_alloc, .free = map5_free,
	};
	struct advfs5_map m;
	uint32_t i;

	memset(t, 0, sizeof(*t));
	memset(&m, 0, sizeof(m));
	t->rnd = seed * 0x9E3779B97F4A7C15ULL + 1;
	io.list_max = 1 + map5_rnd(t, map5_rnd(t, 2) ? 3 : ADVFS5_LIST_MAX);
	io.tree_max = io.list_max + 2 + map5_rnd(t, 5);
	if (io.tree_max < 4)
		io.tree_max = 4;
	for (i = 0; i < changes && !t->line; i++) {
		struct advfs5_extent x;

		t->news = 0;
		if (map5_rnd(t, 60) == 0) {
			map5_shorten(t, &m, &io, map5_rnd(t, 4) ?
			    map5_rnd(t, MAP5_FILE) : 0);
		} else if (map5_rnd(t, 60) == 0) {
			map5_shift(t, &m, &io);
			t->news = 0;
		} else {
			map5_choose(t, &x);
			map5_set(t, &m, &io, &x);
		}
		/* No file gets so far with real blocks, and the change is only
		 * half done then */
		if (t->full)
			return t->line;
		MAP5_CHECK(t, t->news <= ADVFS5_MAP_NEW_BLKS);
		map5_look(t, &m, &io);
		if (i % (changes / MAP5_WALKS + 1) == 0 || i + 1 == changes)
			map5_compare(t, &m, io.tree_max);
	}
	map5_impossible(t, &m, &io);
	map5_compare(t, &m, io.tree_max);
	/* The record of a root with a wrong number of pieces */
	if (m.height && !t->line) {
		uint64_t count = m.count;
		struct advfs5_extent x;

		if (seed % 3 == 0)
			m.count += 1000;
		else if (seed % 3 == 1)
			m.count = 0;
		else
			m.count = map5_rnd(t, (uint32_t)count);
		/* It is seen before a wrong piece is given back */
		while (advfs5_map_cut(&m, &io, 0, &x) == ADVFS5_MAP_OK) {
			uint64_t off = x.off;

			MAP5_CHECK(t, x.len && count);
			if (t->line)
				break;
			count--;
			map5_piece(t, &x, &off);
			while (off-- > x.off)
				t->model[off] = 0;
			MAP5_CHECK(t, x.off + x.len == MAP5_FILE ||
			    !t->model[x.off + x.len]);
		}
		return t->line;
	}
	map5_shorten(t, &m, &io, 0);
	MAP5_CHECK(t, !m.count && !m.height && !t->nr_used);
	return t->line;
}

#endif /* _MAP5_VECTORS_H */
