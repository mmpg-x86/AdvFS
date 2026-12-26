/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_map.c -- change where the blocks of a file are, version 5
 */

#include "advfs/advfs_compat.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_map.h"

#define NO_END	(~0ULL)

/* The way from the root to a leaf, [0] is the leaf */
struct path {
	void		*blk[ADVFS5_TREE_MAX_HEIGHT];
	uint64_t	addr[ADVFS5_TREE_MAX_HEIGHT];
	uint32_t	at[ADVFS5_TREE_MAX_HEIGHT];	/* entry, not of the
							 * leaf */
};

static advfs5_tree_t *
head(void *blk)
{
	return (advfs5_tree_t *)((advfs5_blk_t *)blk + 1);
}

static advfs5_extent_t *
entries(void *blk)
{
	return (advfs5_extent_t *)(head(blk) + 1);
}

/* ------------------------------------------------------------------ */
/* Pieces next to each other                                          */
/* ------------------------------------------------------------------ */

struct piece {
	uint64_t	off, len;
	uint64_t	at;		/* as on the disk, in the numbers of the
					 * CPU */
};

static uint64_t
at_plus(uint64_t at, uint64_t blks)
{
	return at & ADVFS5_EXT_HOLE ? at : at + blks;
}

static bool
joins(const struct piece *p, const struct piece *next)
{
	/* The address behind the last block of a volume looks like something
	 * else */
	if ((next->at ^ p->at) & ADVFS5_EXT_HOLE)
		return false;
	return next->at == at_plus(p->at, p->len) &&
	    (next->at & ADVFS5_EXT_HOLE || advfs5_addr_vd(next->at &
	    ADVFS5_EXT_ADDR) == advfs5_addr_vd(p->at & ADVFS5_EXT_ADDR));
}

static uint64_t
end_of(const advfs5_extent_t *e, uint32_t i, uint32_t n, uint64_t end)
{
	return i + 1 < n ? ADVFS_R64(e[i + 1].off) : end;
}

/* Add a piece to out if it is not empty, or join it with the last one */
static uint32_t
add(struct piece *out, uint32_t n, uint64_t off, uint64_t end, uint64_t at)
{
	struct piece p = { off, end - off, at };

	if (off >= end)
		return n;
	if (n && joins(&out[n - 1], &p))
		out[n - 1].len += p.len;
	else
		out[n++] = p;
	return n;
}

/*
 * Put new into n entries that end at *end, which have room for two more. False
 * if it is not in one piece.
 */
static bool
splice(advfs5_extent_t *e, uint32_t *count, uint64_t *end,
    const struct piece *new)
{
	uint32_t n = *count, i, first, last, k = 0;
	uint64_t new_end = new->off + new->len;
	struct piece out[5];

	if (n == 0 || new->off >= *end) {
		/* Behind the last one, which can go on */
		first = last = n;
		if (n) {
			first = n - 1;
			k = add(out, k, ADVFS_R64(e[first].off), *end,
			    ADVFS_R64(e[first].at));
		}
		k = add(out, k, *end, new->off, ADVFS5_EXT_HOLE);
		k = add(out, k, new->off, new_end, new->at);
		*end = new_end;
	} else {
		uint64_t off, stop, at;

		for (i = 0; end_of(e, i, n, *end) <= new->off; i++)
			;
		off = ADVFS_R64(e[i].off);
		stop = end_of(e, i, n, *end);
		at = ADVFS_R64(e[i].at);
		if (new->off < off || new_end > stop)
			return false;
		first = i ? i - 1 : 0;
		last = i + 1 < n ? i + 2 : n;
		if (i)
			k = add(out, k, ADVFS_R64(e[first].off), off,
			    ADVFS_R64(e[first].at));
		k = add(out, k, off, new->off, at);
		k = add(out, k, new->off, new_end, new->at);
		k = add(out, k, new_end, stop, at_plus(at, new_end - off));
		if (i + 1 < n)
			k = add(out, k, stop, end_of(e, i + 1, n, *end),
			    ADVFS_R64(e[i + 1].at));
	}
	/* The entries from first to last - 1 become those in out */
	memmove(&e[first + k], &e[last], (n - last) * sizeof(*e));
	for (i = 0; i < k; i++) {
		e[first + i].off = ADVFS_W64(out[i].off);
		e[first + i].at = ADVFS_W64(out[i].at);
	}
	*count = n - (last - first) + k;
	return true;
}

/* Take what is behind end from the last entry */
static bool
cut_last(const advfs5_extent_t *e, uint32_t *count, uint64_t *end,
    uint64_t new_end, uint32_t blk_size, struct advfs5_extent *gone)
{
	uint64_t off = ADVFS_R64(e[*count - 1].off);
	struct advfs5_extent x;

	if (!advfs5_extent_get(&e[*count - 1], *end, blk_size, &x))
		return false;
	if (off >= new_end) {
		*gone = x;
		*end = off;
		--*count;
	} else {
		*gone = x;
		gone->off = new_end;
		gone->len = *end - new_end;
		if (x.vd)
			gone->blk += new_end - off;
		*end = new_end;
	}
	return true;
}

/* ------------------------------------------------------------------ */
/* The tree                                                           */
/* ------------------------------------------------------------------ */

static uint32_t
count_of(void *blk)
{
	return ADVFS_R32(head(blk)->count);
}

/* A new block of the tree without entries */
static void *
new_blk(const struct advfs5_map_io *io, uint32_t level, uint64_t *addr)
{
	void *blk = io->alloc(io->ctx, addr);
	advfs5_tree_t *t;

	if (blk == NULL)
		return NULL;
	t = head(blk);
	t->type = ADVFS_W16(ADVFS5_TREE_EXTENTS);
	t->version = ADVFS5_TREE_VERSION;
	t->level = (uint8_t)level;
	return blk;
}

/* A new root above the old one, which is its only child */
static enum advfs5_map_state
grow(struct advfs5_map *m, const struct advfs5_map_io *io, struct path *p)
{
	uint64_t addr;
	void *blk;

	if (m->height == ADVFS5_TREE_MAX_HEIGHT)
		return ADVFS5_MAP_FULL;
	blk = new_blk(io, m->height, &addr);
	if (blk == NULL)
		return ADVFS5_MAP_IO;
	head(blk)->count = ADVFS_W32(1);
	head(blk)->end = ADVFS_W64(NO_END);
	entries(blk)[0].at = ADVFS_W64(m->root);
	p->blk[m->height] = blk;
	p->addr[m->height] = addr;
	p->at[m->height] = 0;
	m->root = addr;
	m->height++;
	return ADVFS5_MAP_OK;
}

/*
 * The block at a level of the path gives some of its entries to a new one on
 * its right. Its parent has room. The path then leads to the one with key.
 */
static enum advfs5_map_state
split(const struct advfs5_map_io *io, struct path *p, uint32_t level,
    uint64_t key)
{
	void *left = p->blk[level], *up = p->blk[level + 1], *right;
	uint32_t n = count_of(left), keep = n / 2, at = p->at[level + 1];
	advfs5_extent_t *e = entries(left), *u = entries(up);
	uint64_t addr, first;

	/* Most files grow at the end, and then the blocks get full */
	if (!head(left)->right && key >= ADVFS_R64(e[n - 1].off))
		keep = n - 1;
	right = new_blk(io, level, &addr);
	if (right == NULL)
		return ADVFS5_MAP_IO;
	first = ADVFS_R64(e[keep].off);
	memcpy(entries(right), &e[keep], (n - keep) * sizeof(*e));
	head(right)->count = ADVFS_W32(n - keep);
	head(right)->first = ADVFS_W64(first);
	head(right)->end = head(left)->end;
	head(right)->right = head(left)->right;
	head(left)->count = ADVFS_W32(keep);
	head(left)->end = ADVFS_W64(first);
	head(left)->right = ADVFS_W64(addr);
	memset(&e[keep], 0, (n - keep) * sizeof(*e));

	n = count_of(up);
	memmove(&u[at + 2], &u[at + 1], (n - at - 1) * sizeof(*u));
	u[at + 1].off = ADVFS_W64(first);
	u[at + 1].at = ADVFS_W64(addr);
	head(up)->count = ADVFS_W32(n + 1);
	if (key >= first) {
		p->blk[level] = right;
		p->addr[level] = addr;
	}
	return ADVFS5_MAP_OK;
}

/*
 * Go down to the leaf with key. With room, each block on the way gets room for
 * one entry more, and the leaf for two.
 */
static enum advfs5_map_state
walk(struct advfs5_map *m, const struct advfs5_map_io *io, uint64_t key,
    bool room, struct path *p)
{
	struct advfs5_tree_want want = { m->height - 1, 0, NO_END };
	enum advfs5_map_state state;
	uint64_t addr = m->root;

	for (;;) {
		uint32_t level = want.level, at;
		void *blk = io->get(io->ctx, addr);

		if (blk == NULL)
			return ADVFS5_MAP_IO;
		if (advfs5_tree_fits(blk, &want) != ADVFS5_TREE_OK)
			return ADVFS5_MAP_DAMAGED;
		p->blk[level] = blk;
		p->addr[level] = addr;
		if (room && count_of(blk) + (level ? 1 : 2) > io->tree_max) {
			if (level + 1 == m->height) {
				state = grow(m, io, p);
				if (state != ADVFS5_MAP_OK)
					return state;
			}
			state = split(io, p, level, key);
			if (state != ADVFS5_MAP_OK)
				return state;
			blk = p->blk[level];
		}
		if (level == 0)
			return ADVFS5_MAP_OK;
		at = advfs5_tree_find(blk, key);
		p->at[level] = at;
		addr = advfs5_tree_child(blk, at, &want);
	}
}

/* Give the last entries of the path back that have nothing any more. What is
 * then at the end of each level has no right neighbour. */
static enum advfs5_map_state
trim(struct advfs5_map *m, const struct advfs5_map_io *io, struct path *p)
{
	struct advfs5_tree_want want = { 0, 0, NO_END };
	uint32_t level = 0, n;

	while (count_of(p->blk[level]) == 0) {
		if (!io->free(io->ctx, p->addr[level]))
			return ADVFS5_MAP_IO;
		if (++level == m->height) {
			m->height = 0;
			m->root = 0;
			return m->count ? ADVFS5_MAP_DAMAGED : ADVFS5_MAP_OK;
		}
		n = count_of(p->blk[level]) - 1;
		/* What is before it has ended here until now */
		want.end = ADVFS_R64(entries(p->blk[level])[n].off);
		memset(&entries(p->blk[level])[n], 0, sizeof(advfs5_extent_t));
		head(p->blk[level])->count = ADVFS_W32(n);
	}
	while (level) {
		void *up = p->blk[level--], *blk;
		const advfs5_extent_t *e = &entries(up)[count_of(up) - 1];
		uint64_t addr = ADVFS_R64(e->at);

		want.level = level;
		want.first = ADVFS_R64(e->off);
		blk = io->get(io->ctx, addr);
		if (blk == NULL)
			return ADVFS5_MAP_IO;
		if (advfs5_tree_fits(blk, &want) != ADVFS5_TREE_OK)
			return ADVFS5_MAP_DAMAGED;
		head(blk)->right = 0;
		if (level)
			head(blk)->end = ADVFS_W64(NO_END);
		p->blk[level] = blk;
		p->addr[level] = addr;
	}
	/* A root with one child is not needed */
	while (m->height > 1 && count_of(p->blk[m->height - 1]) == 1) {
		if (!io->free(io->ctx, m->root))
			return ADVFS5_MAP_IO;
		m->height--;
		m->root = p->addr[m->height - 1];
	}
	return ADVFS5_MAP_OK;
}

/* ------------------------------------------------------------------ */
/* Changes                                                            */
/* ------------------------------------------------------------------ */

static enum advfs5_map_state
set_in_list(struct advfs5_map *m, const struct advfs5_map_io *io,
    const struct piece *new)
{
	advfs5_extent_t e[ADVFS5_LIST_MAX + 2];
	uint32_t n = (uint32_t)m->count;
	uint64_t end = 0, addr;
	void *blk;

	if (n) {
		memcpy(e, m->list, n * sizeof(*e));
		end = ADVFS_R64(m->list[n].off);
	}
	if (!splice(e, &n, &end, new))
		return ADVFS5_MAP_RANGE;
	m->count = n;
	memset(m->list, 0, sizeof(m->list));
	if (n <= io->list_max) {
		memcpy(m->list, e, n * sizeof(*e));
		m->list[n].off = ADVFS_W64(end);
		return ADVFS5_MAP_OK;
	}
	blk = new_blk(io, 0, &addr);
	if (blk == NULL)
		return ADVFS5_MAP_IO;
	memcpy(entries(blk), e, n * sizeof(*e));
	head(blk)->count = ADVFS_W32(n);
	head(blk)->end = ADVFS_W64(end);
	m->root = addr;
	m->height = 1;
	return ADVFS5_MAP_OK;
}

/* The record of the root says how many pieces there are. That the leaves have
 * more or less is only seen when there is one leaf. One change adds two at
 * most. */
static bool
count_fits(const struct advfs5_map *m, uint32_t in_leaf)
{
	return m->height == 1 ? m->count == in_leaf : m->count > in_leaf &&
	    m->count <= ADVFS5_TREE_MAX_COUNT - 2;
}

/* Will a reader take this piece? Then it is in *p. */
static bool
piece_valid(const struct advfs5_extent *x, uint32_t blk_size, struct piece *p)
{
	struct advfs5_extent y;
	advfs5_extent_t e;

	if (x->len == 0 || x->off + x->len < x->off ||
	    x->vd > ADVFS5_MAX_VD || (x->vd == 0 && x->unwritten))
		return false;
	p->off = x->off;
	p->len = x->len;
	p->at = ADVFS5_EXT_HOLE;
	if (x->vd)
		p->at = advfs5_addr(x->vd, x->blk) |
		    (x->unwritten ? ADVFS5_EXT_UNWRITTEN : 0);
	e.off = ADVFS_W64(p->off);
	e.at = ADVFS_W64(p->at);
	return advfs5_extent_get(&e, x->off + x->len, blk_size, &y) &&
	    y.vd == x->vd && (!x->vd || y.blk == x->blk);
}

enum advfs5_map_state
advfs5_map_set(struct advfs5_map *m, const struct advfs5_map_io *io,
    const struct advfs5_extent *x)
{
	struct piece new;
	enum advfs5_map_state state;
	uint32_t n, before;
	struct path p;
	uint64_t end;

	if (!piece_valid(x, io->blk_size, &new) ||
	    io->list_max > ADVFS5_LIST_MAX || io->tree_max < 4 ||
	    io->tree_max < io->list_max + 2 ||
	    io->tree_max > advfs5_tree_max(io->blk_size))
		return ADVFS5_MAP_RANGE;
	if (m->height == 0) {
		if (!x->vd && (!m->count ||
		    x->off >= ADVFS_R64(m->list[m->count].off)))
			return ADVFS5_MAP_OK;
		return set_in_list(m, io, &new);
	}
	if (!x->vd) {
		/* Not even a block that is full is divided for nothing */
		state = walk(m, io, NO_END, false, &p);
		if (state != ADVFS5_MAP_OK)
			return state;
		if (x->off >= ADVFS_R64(head(p.blk[0])->end))
			return ADVFS5_MAP_OK;
	}
	state = walk(m, io, x->off, true, &p);
	if (state != ADVFS5_MAP_OK)
		return state;
	n = before = count_of(p.blk[0]);
	if (!count_fits(m, n))
		return ADVFS5_MAP_DAMAGED;
	end = ADVFS_R64(head(p.blk[0])->end);
	if (!splice(entries(p.blk[0]), &n, &end, &new))
		return ADVFS5_MAP_RANGE;
	if (n < before)
		memset(&entries(p.blk[0])[n], 0,
		    (before - n) * sizeof(advfs5_extent_t));
	head(p.blk[0])->count = ADVFS_W32(n);
	head(p.blk[0])->end = ADVFS_W64(end);
	m->count = m->count + n - before;
	return ADVFS5_MAP_OK;
}

enum advfs5_map_state
advfs5_map_get(struct advfs5_map *m, const struct advfs5_map_io *io,
    uint64_t off, struct advfs5_extent *x)
{
	const advfs5_extent_t *e = m->list;
	enum advfs5_map_state state;
	uint32_t n = (uint32_t)m->count, i;
	uint64_t end = 0;
	struct path p;

	memset(x, 0, sizeof(*x));
	if (m->height) {
		state = walk(m, io, off, false, &p);
		if (state != ADVFS5_MAP_OK)
			return state;
		e = entries(p.blk[0]);
		n = count_of(p.blk[0]);
		if (n == 0 || !count_fits(m, n))
			return ADVFS5_MAP_DAMAGED;
		end = ADVFS_R64(head(p.blk[0])->end);
	} else if (n) {
		end = ADVFS_R64(e[n].off);
	}
	if (off >= end) {
		x->off = end;
		x->len = NO_END - end;
		return ADVFS5_MAP_OK;
	}
	for (i = 0; end_of(e, i, n, end) <= off; i++)
		;
	return advfs5_extent_get(&e[i], end_of(e, i, n, end), io->blk_size, x) ?
	    ADVFS5_MAP_OK : ADVFS5_MAP_DAMAGED;
}

/* Pieces of a hole that can be where a piece goes: what was a hole before, on both
 * sides of the end of a block, the old place, and what is behind the end */
#define MOVE_PIECES	8

enum advfs5_map_state
advfs5_map_move(struct advfs5_map *m, const struct advfs5_map_io *io,
    struct advfs5_extent *x, uint64_t to)
{
	const uint64_t x_end = x->off + x->len, to_end = to + x->len;
	const bool back = to > x->off;
	enum advfs5_map_state state;
	struct advfs5_extent hole, y = *x;
	struct piece p;
	uint64_t n;
	int i;

	y.off = to;
	if (x->vd == 0 || !piece_valid(x, io->blk_size, &p) ||
	    !piece_valid(&y, io->blk_size, &p) || to == x->off)
		return ADVFS5_MAP_RANGE;
	/* Not further than the hole goes that is at the far end */
	state = advfs5_map_get(m, io, back ? to_end - 1 : to, &hole);
	if (state != ADVFS5_MAP_OK)
		return state;
	if (hole.vd != 0)
		return ADVFS5_MAP_RANGE;
	if (back && hole.off > x_end && hole.off > to) {
		n = hole.off - to;
		x->off += n;
		x->blk += n;
		x->len -= n;
		to += n;
	} else if (!back && hole.off + hole.len < x->off &&
	    hole.off + hole.len < to_end) {
		x->len = hole.off + hole.len - to;
	}

	hole.off = x->off;
	hole.len = x->len;
	hole.blk = 0;
	hole.unwritten = false;
	state = advfs5_map_set(m, io, &hole);
	y = *x;
	y.off = to;
	for (i = 0; state == ADVFS5_MAP_OK && y.off < to + x->len; i++) {
		if (i == MOVE_PIECES)
			return ADVFS5_MAP_DAMAGED;
		state = advfs5_map_get(m, io, y.off, &hole);
		if (state != ADVFS5_MAP_OK)
			return state;
		if (hole.vd != 0)
			return ADVFS5_MAP_RANGE;
		y.len = to + x->len - y.off;
		n = hole.off + hole.len - y.off;
		/* Behind the end it is the first piece of the hole */
		if (y.off >= hole.off && n < y.len)
			y.len = n;
		state = advfs5_map_set(m, io, &y);
		y.off += y.len;
		y.blk += y.len;
	}
	return state;
}

enum advfs5_map_state
advfs5_map_cut(struct advfs5_map *m, const struct advfs5_map_io *io,
    uint64_t new_end, struct advfs5_extent *gone)
{
	enum advfs5_map_state state;
	advfs5_extent_t *e = m->list;
	uint32_t n = (uint32_t)m->count, before;
	struct path p;
	uint64_t end;

	memset(gone, 0, sizeof(*gone));
	if (m->count == 0)
		return m->height ? ADVFS5_MAP_DAMAGED : ADVFS5_MAP_OK;
	if (m->height) {
		state = walk(m, io, NO_END, false, &p);
		if (state != ADVFS5_MAP_OK)
			return state;
		e = entries(p.blk[0]);
		n = count_of(p.blk[0]);
		if (!count_fits(m, n))
			return ADVFS5_MAP_DAMAGED;
		end = ADVFS_R64(head(p.blk[0])->end);
	} else {
		end = ADVFS_R64(e[n].off);
	}
	if (end <= new_end)
		return ADVFS5_MAP_OK;
	before = n;
	if (!cut_last(e, &n, &end, new_end, io->blk_size, gone))
		return ADVFS5_MAP_DAMAGED;
	m->count = m->count + n - before;
	memset(&e[n], 0, (before - n) * sizeof(*e));
	if (m->height == 0) {
		memset(&e[n], 0, (before - n + 1) * sizeof(*e));
		if (n)
			e[n].off = ADVFS_W64(end);
		return ADVFS5_MAP_OK;
	}
	head(p.blk[0])->count = ADVFS_W32(n);
	head(p.blk[0])->end = ADVFS_W64(end);
	state = trim(m, io, &p);
	if (state == ADVFS5_MAP_OK && m->height == 1 &&
	    m->count != count_of(p.blk[0]))
		return ADVFS5_MAP_DAMAGED;
	/* Back into the cell, with some room before it is a tree again */
	if (state == ADVFS5_MAP_OK && m->height == 1 &&
	    m->count <= io->list_max / 2) {
		n = (uint32_t)m->count;
		memcpy(m->list, entries(p.blk[0]), n * sizeof(*e));
		m->list[n].off = head(p.blk[0])->end;
		m->list[n].at = 0;
		if (!io->free(io->ctx, m->root))
			return ADVFS5_MAP_IO;
		m->root = 0;
		m->height = 0;
	}
	return state;
}

const char *
advfs5_map_strstate(enum advfs5_map_state state)
{
	static const char *const text[ADVFS5_MAP_STATES] = {
		[ADVFS5_MAP_OK] = "ok",
		[ADVFS5_MAP_IO] = "no block",
		[ADVFS5_MAP_DAMAGED] = "a block does not fit into the tree",
		[ADVFS5_MAP_RANGE] = "more than one piece, or an impossible one",
		[ADVFS5_MAP_FULL] = "too many pieces",
	};

	return (unsigned int)state < ADVFS5_MAP_STATES ? text[state] :
	    "unknown";
}
