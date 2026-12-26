/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * index5_vectors.h -- the index of a folder of version 5, against a list of names
 *
 * For test_index5 and for the KUnit tests of the module. A history is a number.
 */

#ifndef _INDEX5_VECTORS_H
#define _INDEX5_VECTORS_H

#include "advfs/advfs_compat.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_index.h"

#define INDEX5_SIZE	4096U
#define INDEX5_POOL	1200U		/* blocks of trees */
#define INDEX5_FIRST	1000U		/* address of the first one */
#define INDEX5_NAMES	900U
#define INDEX5_WALKS	40U		/* so often, all of it is compared */

struct index5_name {
	uint64_t	hash;
	uint64_t	blk;
};

struct index5_test {
	uint8_t		blk[INDEX5_POOL][INDEX5_SIZE];
	uint8_t		copy[INDEX5_SIZE];	/* of the last one to read */
	bool		used[INDEX5_POOL];
	bool		seen[INDEX5_POOL];	/* written in this change */
	uint32_t	nr_used, nr_seen, news;
	struct index5_name name[INDEX5_NAMES];
	uint32_t	names;
	uint32_t	nr_blk[8];	/* in a comparison */
	uint64_t	rnd;
	uint32_t	line;		/* of the first failure */
	uint32_t	highest, same;
};

struct index5_hash {
	const char	*name;
	uint32_t	len;
	uint64_t	hash, key;
};

static const uint8_t index5_seed[16] = {
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
};

static const struct index5_hash index5_hashes[] = {
	{ "", 0, 0x726FDB47DD0E0E31ULL, 0xDB47DD0E0E310000ULL },
	{ "a", 1, 0x2BA3E8E9A71148CAULL, 0xE8E9A71148CA0000ULL },
	{ "file1", 5, 0xE4CBC587E343BB0EULL, 0xC587E343BB0E0000ULL },
	{ "M\303\274ller", 7, 0x98991534CB37788CULL, 0x1534CB37788C0000ULL },
	{ "\0\1\2\3\4\5\6\7\10\11\12\13\14\15\16", 15,
		0xA129CA6149BE45E5ULL, 0xCA6149BE45E50000ULL },
	{ "0123456789abcdef", 16, 0xF1E5CC3E61B4ECBDULL,
		0xCC3E61B4ECBD0000ULL },
};

#define INDEX5_HASHES	(sizeof(index5_hashes) / sizeof(index5_hashes[0]))

#define INDEX5_CHECK(t, x)						\
	do {								\
		if (!(x) && !(t)->line)					\
			(t)->line = __LINE__;				\
	} while (0)

/* 0 if the hash of this name is right, or a line */
static uint32_t
index5_hash_run(const struct index5_hash *v)
{
	uint64_t hash = advfs5_name_hash(index5_seed, v->name, v->len);

	if (hash != v->hash)
		return __LINE__;
	return advfs5_index_key(hash, 0) == v->key ? 0 : __LINE__;
}

static uint32_t
index5_rnd(struct index5_test *t, uint32_t n)
{
	t->rnd ^= t->rnd << 13;
	t->rnd ^= t->rnd >> 7;
	t->rnd ^= t->rnd << 17;
	return (uint32_t)(t->rnd >> 33) % n;
}

static void *
index5_get(void *ctx, uint64_t addr)
{
	struct index5_test *t = ctx;
	uint64_t i = advfs5_addr_blk(addr) - INDEX5_FIRST;

	if (advfs5_addr_vd(addr) != 1 || i >= INDEX5_POOL || !t->used[i]) {
		INDEX5_CHECK(t, false);
		return NULL;
	}
	if (!t->seen[i]) {
		t->seen[i] = true;
		t->nr_seen++;
	}
	return t->blk[i];
}

/* Nothing may be written to it, and it is gone with the next one */
static const void *
index5_read(void *ctx, uint64_t addr)
{
	struct index5_test *t = ctx;
	uint64_t i = advfs5_addr_blk(addr) - INDEX5_FIRST;

	if (advfs5_addr_vd(addr) != 1 || i >= INDEX5_POOL || !t->used[i]) {
		INDEX5_CHECK(t, false);
		return NULL;
	}
	memcpy(t->copy, t->blk[i], INDEX5_SIZE);
	return t->copy;
}

static void *
index5_alloc(void *ctx, uint64_t *addr)
{
	struct index5_test *t = ctx;
	const struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_TREE,
		.fileset = 1, .file = 20 };
	uint32_t i;

	for (i = 0; i < INDEX5_POOL && (t->used[i] || t->seen[i]); i++)
		;
	if (i == INDEX5_POOL) {
		INDEX5_CHECK(t, false);
		return NULL;
	}
	t->used[i] = true;
	t->nr_used++;
	t->news++;
	*addr = advfs5_addr(1, INDEX5_FIRST + i);
	advfs5_blk_init(t->blk[i], INDEX5_SIZE, index5_seed, *addr, &owner);
	return t->blk[i];
}

static bool
index5_free(void *ctx, uint64_t addr)
{
	struct index5_test *t = ctx;
	void *blk = index5_get(ctx, addr);

	if (blk == NULL)
		return false;
	memset(blk, 0xDD, INDEX5_SIZE);
	t->used[advfs5_addr_blk(addr) - INDEX5_FIRST] = false;
	t->nr_used--;
	return true;
}

/* Before each change, for the limits of what it may ask for */
static void
index5_begin(struct index5_test *t)
{
	memset(t->seen, 0, sizeof(t->seen));
	t->nr_seen = 0;
	t->news = 0;
}

/* Read all of the index, as somebody would who does not know how it was made */
static void
index5_compare(struct index5_test *t, const struct advfs5_index *ix,
    uint32_t max)
{
	const uint8_t *blk[ADVFS5_INDEX_MAX_HEIGHT] = { NULL };
	struct advfs5_tree_want want[ADVFS5_INDEX_MAX_HEIGHT + 1];
	uint32_t at[ADVFS5_INDEX_MAX_HEIGHT] = { 0 }, blks = 0, i;
	uint32_t level = ix->height;
	uint64_t addr = ix->root, last = 0, entries = 0;

	if (ix->height > t->highest)
		t->highest = ix->height;
	INDEX5_CHECK(t, ix->count == t->names);
	if (ix->height == 0) {
		INDEX5_CHECK(t, !ix->count && !ix->root && !t->nr_used);
		return;
	}
	level--;
	want[level] = (struct advfs5_tree_want){ level, 0, ~0ULL };
	while (!t->line) {
		const advfs5_extent_t *e;
		const advfs5_tree_t *h;
		uint32_t n;
		uint64_t key;

		if (blk[level] == NULL) {
			struct advfs5_tree_want w = want[level];
			uint64_t to;

			blk[level] = index5_get(t, addr);
			if (blk[level] == NULL)
				return;
			INDEX5_CHECK(t, advfs5_tree_check(blk[level],
			    INDEX5_SIZE, &i) == ADVFS5_TREE_OK);
			INDEX5_CHECK(t, advfs5_index_step(blk[level],
			    want[level].first, &w, &to));
			/* It is not taken for the map of a file */
			INDEX5_CHECK(t, advfs5_tree_fits(blk[level],
			    &want[level]) == ADVFS5_TREE_BAD_PARENT);
			at[level] = 0;
			blks++;
		}
		h = (const advfs5_tree_t *)(blk[level] + sizeof(advfs5_blk_t));
		e = (const advfs5_extent_t *)(h + 1);
		n = ADVFS_R32(h->count);
		INDEX5_CHECK(t, n && n <= max);
		INDEX5_CHECK(t, level + 1 < ix->height || !level || n > 1);
		i = at[level];
		if (i == n) {
			INDEX5_CHECK(t, i == advfs5_tree_max(INDEX5_SIZE) ||
			    (!e[i].off && !e[i].at));
			blk[level] = NULL;
			if (++level == ix->height)
				break;
			continue;
		}
		at[level]++;
		key = ADVFS_R64(e[i].off);
		if (level) {
			want[level - 1] = want[level];
			want[level - 1].level--;
			if (i)
				want[level - 1].first = key;
			if (i + 1 < n)
				want[level - 1].end = ADVFS_R64(e[i + 1].off);
			addr = ADVFS_R64(e[i].at);
			level--;
			continue;
		}
		INDEX5_CHECK(t, !entries || key > last);
		INDEX5_CHECK(t, key >= want[0].first && key < want[0].end);
		/* No gap between those with the same hash */
		INDEX5_CHECK(t, !(key & 0xFFFF) || key == last + 1);
		last = key;
		entries++;
	}
	INDEX5_CHECK(t, entries == ix->count && blks == t->nr_used);
}

/* The index has the same blocks for a hash as the list */
static void
index5_look(struct index5_test *t, const struct advfs5_index *ix,
    const struct advfs5_map_io *io, uint64_t hash)
{
	uint32_t i, pos, names = 0;
	uint64_t blk;

	memset(t->nr_blk, 0, sizeof(t->nr_blk));
	for (i = 0; i < t->names; i++)
		if (!((t->name[i].hash ^ hash) << ADVFS5_INDEX_POS_BITS)) {
			t->nr_blk[t->name[i].blk % 8]++;
			names++;
		}
	if (names > t->same)
		t->same = names;
	for (pos = 0; !t->line; pos++) {
		INDEX5_CHECK(t, advfs5_index_find(ix, io, hash, pos, &blk) ==
		    ADVFS5_MAP_OK);
		if (blk == ~0ULL)
			break;
		INDEX5_CHECK(t, t->nr_blk[blk % 8]);
		t->nr_blk[blk % 8]--;
	}
	INDEX5_CHECK(t, pos == names);
}

static uint64_t
index5_new_hash(struct index5_test *t, uint32_t kinds)
{
	uint64_t x = index5_rnd(t, kinds);

	/* The same in the lowest 48 bits is the same for the index */
	switch (index5_rnd(t, 40)) {
	case 0:
		return ~0ULL;
	case 1:
		return (uint64_t)index5_rnd(t, 5) << 48;
	default:
		return x * 0x9E3779B97F4A7C15ULL;
	}
}

/* What the second child of the root is after the damage */
enum index5_damage {
	INDEX5_ROOT,		/* the root itself */
	INDEX5_FREED,		/* the first child */
	INDEX5_MAP,		/* a block of the folder's own map */
	INDEX5_LEAF,		/* a leaf, but the tree has three levels */
	INDEX5_DAMAGES
};

/* The first child of the root goes away, name by name. The other one is not on the way
 * to these names, but it would be the new root. */
static uint32_t
index5_damaged(struct index5_test *t, enum index5_damage kind)
{
	struct advfs5_map_io io = {
		.ctx = t, .blk_size = INDEX5_SIZE, .tree_max = 4,
		.get = index5_get, .alloc = index5_alloc, .free = index5_free,
		.look = index5_read,
	};
	const uint32_t height = kind == INDEX5_LEAF ? 3 : 2;
	enum advfs5_map_state state = ADVFS5_MAP_OK;
	struct advfs5_index ix = { 0 };
	uint32_t i, used, names = 0;
	advfs5_extent_t *e;
	uint64_t at = 0, root;
	void *blk;

	memset(t, 0, sizeof(*t));
	while (ix.height < height && !t->line)
		INDEX5_CHECK(t, advfs5_index_add(&ix, &io, ++names, 0) ==
		    ADVFS5_MAP_OK);
	root = ix.root;
	blk = t->blk[advfs5_addr_blk(root) - INDEX5_FIRST];
	e = (advfs5_extent_t *)((uint8_t *)blk + sizeof(advfs5_blk_t) +
	    sizeof(advfs5_tree_t));
	switch (kind) {
	case INDEX5_ROOT:
		at = root;
		break;
	case INDEX5_FREED:
		at = ADVFS_R64(e[0].at);
		break;
	case INDEX5_MAP:
		blk = index5_alloc(t, &at);
		memcpy(blk, t->blk[advfs5_addr_blk(ADVFS_R64(e[1].at)) -
		    INDEX5_FIRST], INDEX5_SIZE);
		((advfs5_tree_t *)((uint8_t *)blk + sizeof(advfs5_blk_t)))->type =
		    ADVFS_W16(ADVFS5_TREE_EXTENTS);
		break;
	default:
		/* The first of its children */
		blk = t->blk[advfs5_addr_blk(ADVFS_R64(e[1].at)) -
		    INDEX5_FIRST];
		at = ADVFS_R64(((advfs5_extent_t *)((uint8_t *)blk +
		    sizeof(advfs5_blk_t) + sizeof(advfs5_tree_t)))->at);
		break;
	}
	e[1].at = ADVFS_W64(at);
	used = t->nr_used;
	for (i = 1; i < names && state == ADVFS5_MAP_OK && !t->line; i++)
		state = advfs5_index_remove(&ix, &io, i, 0);
	INDEX5_CHECK(t, state == ADVFS5_MAP_DAMAGED);
	/* Only what was empty is gone, and not the root or what it leads to */
	INDEX5_CHECK(t, t->nr_used < used && ix.root == root &&
	    t->used[advfs5_addr_blk(root) - INDEX5_FIRST]);
	INDEX5_CHECK(t, kind == INDEX5_FREED || t->used[advfs5_addr_blk(at) -
	    INDEX5_FIRST]);
	return t->line;
}

/* Run a history. The line of the first failure, or 0. */
static uint32_t
index5_run(struct index5_test *t, uint32_t seed, uint32_t changes)
{
	struct advfs5_map_io io = {
		.ctx = t, .blk_size = INDEX5_SIZE,
		.get = index5_get, .alloc = index5_alloc, .free = index5_free,
		.look = index5_read,
	};
	struct advfs5_index ix = { 0 };
	uint32_t i, k, kinds, up = 0;

	memset(t, 0, sizeof(*t));
	t->rnd = seed * 0x9E3779B97F4A7C15ULL + 1;
	io.tree_max = 4 + index5_rnd(t, index5_rnd(t, 2) ? 3 : 60);
	kinds = seed % 3 ? 1U << 30 : 1 + index5_rnd(t, 60);
	for (i = 0; i < changes && !t->line; i++) {
		struct index5_name n;

		/* It gets larger and smaller in turns */
		if (i % 400 == 0)
			up = up == 7 ? 2 : 7;
		index5_begin(t);
		if (t->names < INDEX5_NAMES && index5_rnd(t, 10) < up) {
			enum advfs5_map_state state;

			n.hash = index5_new_hash(t, kinds);
			n.blk = index5_rnd(t, 8);
			state = advfs5_index_add(&ix, &io, n.hash, n.blk);
			/* No folder gets so far with real blocks */
			if (state == ADVFS5_MAP_FULL &&
			    ix.height == ADVFS5_INDEX_MAX_HEIGHT)
				return t->line;
			INDEX5_CHECK(t, state == ADVFS5_MAP_OK);
			INDEX5_CHECK(t, t->news <= ADVFS5_INDEX_NEW_BLKS);
			INDEX5_CHECK(t, t->nr_seen <= ADVFS5_INDEX_MAX_HEIGHT);
			t->name[t->names++] = n;
		} else if (t->names) {
			k = index5_rnd(t, t->names);
			n = t->name[k];
			if (index5_rnd(t, 20) == 0) {
				/* It is not in this block */
				INDEX5_CHECK(t, advfs5_index_remove(&ix, &io,
				    n.hash, 100) == ADVFS5_MAP_DAMAGED);
			}
			INDEX5_CHECK(t, advfs5_index_remove(&ix, &io, n.hash,
			    n.blk) == ADVFS5_MAP_OK);
			INDEX5_CHECK(t, t->news == 0);
			INDEX5_CHECK(t, t->nr_seen <= ADVFS5_INDEX_OLD_BLKS);
			t->name[k] = t->name[--t->names];
		} else {
			continue;
		}
		index5_begin(t);
		index5_look(t, &ix, &io, n.hash);
		index5_look(t, &ix, &io, index5_new_hash(t, kinds));
		INDEX5_CHECK(t, !t->nr_seen);
		if (i % (changes / INDEX5_WALKS + 1) == 0 || i + 1 == changes)
			index5_compare(t, &ix, io.tree_max);
	}
	index5_compare(t, &ix, io.tree_max);
	INDEX5_CHECK(t, advfs5_index_add(&ix, &io, 1,
	    ADVFS5_INDEX_MAX_BLK + 1) == ADVFS5_MAP_RANGE);
	/* This also has to work when the count is wrong */
	if (seed % 2)
		ix.count = index5_rnd(t, 2 * INDEX5_NAMES);
	for (i = 0; ix.height && !t->line; i++) {
		index5_begin(t);
		INDEX5_CHECK(t, advfs5_index_cut(&ix, &io) == ADVFS5_MAP_OK &&
		    !t->news && i < INDEX5_POOL && !ix.count == !ix.height &&
		    t->nr_seen <= ADVFS5_INDEX_OLD_BLKS);
	}
	INDEX5_CHECK(t, !ix.count && !ix.root && !t->nr_used);
	return t->line;
}

#endif /* _INDEX5_VECTORS_H */
