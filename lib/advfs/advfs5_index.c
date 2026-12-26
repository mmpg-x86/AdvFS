/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_index.c -- the index of a large folder, version 5
 */

#include "advfs/advfs_compat.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_index.h"

#define NO_END	(~0ULL)
#define NONE	(~0ULL)

/* The way from the root to a leaf, [0] is the leaf */
struct path {
	void		*blk[ADVFS5_INDEX_MAX_HEIGHT];
	uint64_t	addr[ADVFS5_INDEX_MAX_HEIGHT];
	uint32_t	at[ADVFS5_INDEX_MAX_HEIGHT];	/* entry on the way */
};

/* ------------------------------------------------------------------ */
/* The hash                                                           */
/* ------------------------------------------------------------------ */

static uint64_t
rotl(uint64_t x, uint32_t bits)
{
	return x << bits | x >> (64 - bits);
}

static void
sip_rounds(uint64_t v[4], uint32_t n)
{
	while (n--) {
		v[0] += v[1];
		v[1] = rotl(v[1], 13) ^ v[0];
		v[0] = rotl(v[0], 32);
		v[2] += v[3];
		v[3] = rotl(v[3], 16) ^ v[2];
		v[0] += v[3];
		v[3] = rotl(v[3], 21) ^ v[0];
		v[2] += v[1];
		v[1] = rotl(v[1], 17) ^ v[2];
		v[2] = rotl(v[2], 32);
	}
}

/* Up to 8 bytes as a number, the first one is the lowest */
static uint64_t
bytes(const uint8_t *p, size_t n)
{
	uint64_t x = 0;

	while (n--)
		x = x << 8 | p[n];
	return x;
}

uint64_t
advfs5_name_hash(const uint8_t seed[16], const void *name, size_t len)
{
	const uint64_t k0 = bytes(seed, 8), k1 = bytes(seed + 8, 8);
	const uint8_t *p = name;
	size_t left = len;
	uint64_t v[4] = {
		k0 ^ 0x736F6D6570736575ULL, k1 ^ 0x646F72616E646F6DULL,
		k0 ^ 0x6C7967656E657261ULL, k1 ^ 0x7465646279746573ULL,
	};
	uint64_t m;

	for (;;) {
		m = left >= 8 ? bytes(p, 8) :
		    bytes(p, left) | (uint64_t)len << 56;
		v[3] ^= m;
		sip_rounds(v, 2);
		v[0] ^= m;
		if (left < 8)
			break;
		p += 8;
		left -= 8;
	}
	v[2] ^= 0xFF;
	sip_rounds(v, 4);
	return v[0] ^ v[1] ^ v[2] ^ v[3];
}

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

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

static const advfs5_tree_t *
head_ro(const void *blk)
{
	return (const advfs5_tree_t *)((const advfs5_blk_t *)blk + 1);
}

static uint64_t
key_of(const void *blk, uint32_t i)
{
	return ADVFS_R64(((const advfs5_extent_t *)(head_ro(blk) + 1))[i].off);
}

static uint32_t
count_of(const void *blk)
{
	return ADVFS_R32(head_ro(blk)->count);
}

/* A block that is right by itself: does it belong here? */
static bool
fits(const void *blk, const struct advfs5_tree_want *want)
{
	const advfs5_tree_t *t = head_ro(blk);
	uint32_t n = count_of(blk);

	if (ADVFS_R16(t->type) != ADVFS5_TREE_NAMES || t->level != want->level)
		return false;
	if (t->level == 0)
		return key_of(blk, 0) >= want->first &&
		    key_of(blk, n - 1) < want->end;
	/* The first one begins where the parent says */
	return n == 1 || (key_of(blk, 1) > want->first &&
	    key_of(blk, n - 1) < want->end);
}

/* The entry on the way to key, and what the block there has to be */
static uint32_t
child(const void *blk, uint64_t key, struct advfs5_tree_want *want)
{
	uint32_t i = advfs5_tree_find(blk, key);

	want->level--;
	if (i)
		want->first = key_of(blk, i);
	if (i + 1 < count_of(blk))
		want->end = key_of(blk, i + 1);
	return i;
}

static uint64_t
value(const void *blk, uint32_t i)
{
	return ADVFS_R64(((const advfs5_extent_t *)(head_ro(blk) + 1))[i].at);
}

bool
advfs5_index_step(const void *blk, uint64_t key, struct advfs5_tree_want *want,
    uint64_t *at)
{
	uint32_t i;

	if (!fits(blk, want))
		return false;
	if (want->level) {
		*at = value(blk, child(blk, key, want));
		return true;
	}
	i = advfs5_tree_find(blk, key);
	*at = key_of(blk, i) == key ? value(blk, i) : NONE;
	return true;
}

static void *
new_blk(const struct advfs5_map_io *io, uint32_t level, uint64_t *addr)
{
	void *blk = io->alloc(io->ctx, addr);
	advfs5_tree_t *t;

	if (blk == NULL)
		return NULL;
	t = head(blk);
	t->type = ADVFS_W16(ADVFS5_TREE_NAMES);
	t->version = ADVFS5_TREE_VERSION;
	t->level = (uint8_t)level;
	return blk;
}

/* ------------------------------------------------------------------ */
/* The tree                                                           */
/* ------------------------------------------------------------------ */

/* A new root above the old one, which is its only child */
static enum advfs5_map_state
grow(struct advfs5_index *ix, const struct advfs5_map_io *io, struct path *p)
{
	uint64_t addr;
	void *blk;

	if (ix->height == ADVFS5_INDEX_MAX_HEIGHT)
		return ADVFS5_MAP_FULL;
	blk = new_blk(io, ix->height, &addr);
	if (blk == NULL)
		return ADVFS5_MAP_IO;
	head(blk)->count = ADVFS_W32(1);
	entries(blk)[0].at = ADVFS_W64(ix->root);
	p->blk[ix->height] = blk;
	p->addr[ix->height] = addr;
	p->at[ix->height] = 0;
	ix->root = addr;
	ix->height++;
	return ADVFS5_MAP_OK;
}

/* Half of a block goes to a new one behind it. Its parent has room. The path then
 * leads to the one for key. */
static enum advfs5_map_state
split(const struct advfs5_map_io *io, struct path *p, uint32_t level,
    uint64_t key)
{
	void *left = p->blk[level], *up = p->blk[level + 1], *right;
	uint32_t n = count_of(left), keep = n / 2, at = p->at[level + 1];
	advfs5_extent_t *e = entries(left), *u = entries(up);
	uint64_t addr, first = key_of(left, keep);

	right = new_blk(io, level, &addr);
	if (right == NULL)
		return ADVFS5_MAP_IO;
	memcpy(entries(right), &e[keep], (n - keep) * sizeof(*e));
	if (level)
		entries(right)[0].off = 0;
	head(right)->count = ADVFS_W32(n - keep);
	memset(&e[keep], 0, (n - keep) * sizeof(*e));
	head(left)->count = ADVFS_W32(keep);

	n = count_of(up);
	memmove(&u[at + 2], &u[at + 1], (n - at - 1) * sizeof(*u));
	u[at + 1].off = ADVFS_W64(first);
	u[at + 1].at = ADVFS_W64(addr);
	head(up)->count = ADVFS_W32(n + 1);
	if (key >= first) {
		p->blk[level] = right;
		p->addr[level] = addr;
		p->at[level + 1] = at + 1;
	}
	return ADVFS5_MAP_OK;
}

/* Go down to the leaf for key. With room, each block on the way gets room for one
 * entry more. */
static enum advfs5_map_state
walk(struct advfs5_index *ix, const struct advfs5_map_io *io, uint64_t key,
    bool room, struct path *p)
{
	struct advfs5_tree_want want = { ix->height - 1, 0, NO_END };
	enum advfs5_map_state state;
	uint64_t addr = ix->root;

	if (ix->height > ADVFS5_INDEX_MAX_HEIGHT)
		return ADVFS5_MAP_DAMAGED;
	for (;;) {
		uint32_t level = want.level;
		void *blk = io->get(io->ctx, addr);

		if (blk == NULL)
			return ADVFS5_MAP_IO;
		if (!fits(blk, &want))
			return ADVFS5_MAP_DAMAGED;
		p->blk[level] = blk;
		p->addr[level] = addr;
		if (room && count_of(blk) >= io->tree_max) {
			if (level + 1 == ix->height) {
				state = grow(ix, io, p);
				if (state != ADVFS5_MAP_OK)
					return state;
			}
			state = split(io, p, level, key);
			if (state != ADVFS5_MAP_OK)
				return state;
			blk = p->blk[level];
		}
		if (level == 0) {
			p->at[0] = advfs5_tree_find(blk, key);
			break;
		}
		p->at[level] = child(blk, key, &want);
		addr = value(blk, p->at[level]);
	}
	return ADVFS5_MAP_OK;
}

/* The leaf of the path loses its entry. A block that has none left is freed, and the
 * one next to it gets its keys, as only their parent knows about them. */
static enum advfs5_map_state
take_out(struct advfs5_index *ix, const struct advfs5_map_io *io,
    struct path *p)
{
	uint32_t level = 0, n, at;
	advfs5_extent_t *e;

	while ((n = count_of(p->blk[level])) == 1) {
		if (!io->free(io->ctx, p->addr[level]))
			return ADVFS5_MAP_IO;
		if (++level == ix->height) {
			ix->height = 0;
			ix->root = 0;
			return ADVFS5_MAP_OK;
		}
	}
	e = entries(p->blk[level]);
	at = p->at[level];
	memmove(&e[at], &e[at + 1], (n - at - 1) * sizeof(*e));
	memset(&e[n - 1], 0, sizeof(*e));
	head(p->blk[level])->count = ADVFS_W32(n - 1);
	if (level)
		e[0].off = 0;
	/* A root with one child is not needed. If the child is not on the path, nobody
	 * has looked at it. */
	while (ix->height > 1) {
		const struct advfs5_tree_want want = { ix->height - 2, 0,
			NO_END };
		const void *blk = io->look(io->ctx, ix->root);
		uint64_t addr;

		if (blk == NULL)
			return ADVFS5_MAP_IO;
		if (count_of(blk) > 1)
			break;
		addr = value(blk, 0);
		/* The one that was freed above */
		if (want.level < level && addr == p->addr[want.level])
			return ADVFS5_MAP_DAMAGED;
		blk = io->look(io->ctx, addr);
		if (blk == NULL)
			return ADVFS5_MAP_IO;
		if (!fits(blk, &want))
			return ADVFS5_MAP_DAMAGED;
		if (!io->free(io->ctx, ix->root))
			return ADVFS5_MAP_IO;
		ix->root = addr;
		ix->height--;
	}
	return ADVFS5_MAP_OK;
}

/* ------------------------------------------------------------------ */
/* Changes                                                            */
/* ------------------------------------------------------------------ */

/* The block of the folder for a key. This only reads. */
static enum advfs5_map_state
lookup(const struct advfs5_index *ix, const struct advfs5_map_io *io,
    uint64_t key, uint64_t *to)
{
	struct advfs5_tree_want want = { ix->height - 1, 0, NO_END };
	uint64_t addr = ix->root;

	*to = NONE;
	if (ix->height == 0)
		return ix->count ? ADVFS5_MAP_DAMAGED : ADVFS5_MAP_OK;
	if (ix->height > ADVFS5_INDEX_MAX_HEIGHT)
		return ADVFS5_MAP_DAMAGED;
	for (;;) {
		const void *blk = io->look(io->ctx, addr);
		bool leaf = want.level == 0;

		if (blk == NULL)
			return ADVFS5_MAP_IO;
		if (!advfs5_index_step(blk, key, &want, &addr))
			return ADVFS5_MAP_DAMAGED;
		if (!leaf)
			continue;
		/* That the leaves have more or less entries than the record says is
		 * only seen when there is one leaf */
		if (ix->height == 1 ? ix->count != count_of(blk) :
		    ix->count < 2 || ix->count >= ADVFS5_TREE_MAX_COUNT)
			return ADVFS5_MAP_DAMAGED;
		*to = addr;
		return ADVFS5_MAP_OK;
	}
}

enum advfs5_map_state
advfs5_index_find(const struct advfs5_index *ix, const struct advfs5_map_io *io,
    uint64_t hash, uint32_t pos, uint64_t *blk)
{
	return lookup(ix, io, advfs5_index_key(hash, pos), blk);
}

enum advfs5_map_state
advfs5_index_add(struct advfs5_index *ix, const struct advfs5_map_io *io,
    uint64_t hash, uint64_t blk)
{
	enum advfs5_map_state state;
	uint32_t pos, n, at = 0;
	advfs5_extent_t *e;
	struct path p;
	uint64_t key, old;

	if (blk > ADVFS5_INDEX_MAX_BLK || io->tree_max < 4 ||
	    io->tree_max > advfs5_tree_max(io->blk_size))
		return ADVFS5_MAP_RANGE;
	if (ix->count >= ADVFS5_TREE_MAX_COUNT - 1)
		return ADVFS5_MAP_FULL;
	for (pos = 0;; pos++) {
		if (pos == ADVFS5_INDEX_MAX_SAME)
			return ADVFS5_MAP_FULL;
		key = advfs5_index_key(hash, pos);
		state = lookup(ix, io, key, &old);
		if (state != ADVFS5_MAP_OK)
			return state;
		if (old == NONE)
			break;
	}
	if (ix->height == 0) {
		p.blk[0] = new_blk(io, 0, &ix->root);
		if (p.blk[0] == NULL)
			return ADVFS5_MAP_IO;
		ix->height = 1;
		n = 0;
	} else {
		state = walk(ix, io, key, true, &p);
		if (state != ADVFS5_MAP_OK)
			return state;
		n = count_of(p.blk[0]);
		at = advfs5_tree_find(p.blk[0], key);
		if (key_of(p.blk[0], at) < key)
			at++;
	}
	e = entries(p.blk[0]);
	memmove(&e[at + 1], &e[at], (n - at) * sizeof(*e));
	e[at].off = ADVFS_W64(key);
	e[at].at = ADVFS_W64(blk);
	head(p.blk[0])->count = ADVFS_W32(n + 1);
	ix->count++;
	return ADVFS5_MAP_OK;
}

enum advfs5_map_state
advfs5_index_remove(struct advfs5_index *ix, const struct advfs5_map_io *io,
    uint64_t hash, uint64_t blk)
{
	uint32_t pos, found = ADVFS5_INDEX_MAX_SAME;
	enum advfs5_map_state state;
	uint64_t old, last = NONE;
	struct path p;

	for (pos = 0; pos < ADVFS5_INDEX_MAX_SAME; pos++) {
		state = lookup(ix, io, advfs5_index_key(hash, pos), &old);
		if (state != ADVFS5_MAP_OK)
			return state;
		if (old == NONE)
			break;
		if (old == blk)
			found = pos;
		last = old;
	}
	if (found == ADVFS5_INDEX_MAX_SAME)
		return ADVFS5_MAP_DAMAGED;
	/* The last one gets the position */
	pos--;
	if (found != pos) {
		state = walk(ix, io, advfs5_index_key(hash, found), false, &p);
		if (state != ADVFS5_MAP_OK)
			return state;
		entries(p.blk[0])[p.at[0]].at = ADVFS_W64(last);
	}
	state = walk(ix, io, advfs5_index_key(hash, pos), false, &p);
	if (state != ADVFS5_MAP_OK)
		return state;
	ix->count--;
	state = take_out(ix, io, &p);
	if (state == ADVFS5_MAP_OK && ix->height == 0 && ix->count)
		return ADVFS5_MAP_DAMAGED;
	return state;
}

enum advfs5_map_state
advfs5_index_cut(struct advfs5_index *ix, const struct advfs5_map_io *io)
{
	enum advfs5_map_state state;
	struct path p;
	uint32_t n;

	if (ix->height == 0) {
		ix->count = 0;
		return ADVFS5_MAP_OK;
	}
	state = walk(ix, io, NO_END, false, &p);
	if (state != ADVFS5_MAP_OK)
		return state;
	/* As if it had one entry, which goes away */
	n = count_of(p.blk[0]);
	memset(&entries(p.blk[0])[1], 0, (n - 1) * sizeof(advfs5_extent_t));
	head(p.blk[0])->count = ADVFS_W32(1);
	state = take_out(ix, io, &p);
	if (state != ADVFS5_MAP_OK)
		return state;
	/* The record has a root as long as it has a count */
	if (ix->height == 0)
		ix->count = 0;
	else
		ix->count = ix->count > n ? ix->count - n : 1;
	return ADVFS5_MAP_OK;
}
