/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * pool.h -- blocks of a tree for fuzz_map.c and fuzz_index.c
 *
 * It does what the module does: a block is checked when it is read, all changes are
 * made in copies, and they are thrown away together after an error.
 */

#ifndef _ADVFS_FUZZ_POOL_H
#define _ADVFS_FUZZ_POOL_H

#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_map.h"
#include "advfs5_tree.h"
#include "fuzz.h"

#define POOL_BLKS	96U
#define POOL_SIZE	4096U
#define POOL_FIRST	1000U		/* address of the first one */

static const uint8_t pool_uuid[16] = { 5 };

struct pool_blk {
	uint8_t		*data, *old;	/* old: before this change */
	bool		used, was_used;
	bool		changed;	/* given out by get or alloc */
};

struct pool {
	struct pool_blk	blk[POOL_BLKS];
	uint8_t		*look;		/* what look() gave out last */
	uint32_t	news, changed, calls;
	uint32_t	max;		/* entries in a block, as the user has
					 * told the library */
	bool		is_free;	/* get() for a block without an owner */
	bool		full;		/* alloc() had none, or something failed */
	bool		damaged;	/* a block of it */
	uint32_t	fail;		/* the call with this number fails */
};

static bool
pool_fails(struct pool *p)
{
	if (p->fail == 0 || --p->fail)
		return false;
	p->full = true;
	return true;
}

static struct pool_blk *
pool_at(struct pool *p, uint64_t addr)
{
	uint64_t i = advfs5_addr_blk(addr) - POOL_FIRST;

	FUZZ_CHECK(++p->calls < 2000000);
	return advfs5_addr_vd(addr) == 1 && i < POOL_BLKS && p->blk[i].data ?
	    &p->blk[i] : NULL;
}

static void
pool_save(struct pool *p, struct pool_blk *b)
{
	if (b->changed)
		return;
	b->changed = true;
	p->changed++;
	memcpy(b->old, b->data, POOL_SIZE);
}

static void *
pool_get(void *ctx, uint64_t addr)
{
	struct pool *p = ctx;
	struct pool_blk *b = pool_at(p, addr);

	/* It is still there after it was freed, as on a disk */
	if (b == NULL || pool_fails(p))
		return NULL;
	if (!b->used)
		p->is_free = true;
	pool_save(p, b);
	return b->data;
}

/* The caller has it only until the next call */
static inline const void *
pool_look(void *ctx, uint64_t addr)
{
	struct pool *p = ctx;
	struct pool_blk *b = pool_at(p, addr);

	if (b == NULL || pool_fails(p))
		return NULL;
	if (!b->used)
		p->is_free = true;
	/* The same memory for all of them, so nobody can use the last one */
	if (p->look == NULL)
		p->look = fuzz_alloc(POOL_SIZE);
	memcpy(p->look, b->data, POOL_SIZE);
	return p->look;
}

static void *
pool_alloc(void *ctx, uint64_t *addr)
{
	const struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_TREE,
		.fileset = 1, .file = 20 };
	struct pool *p = ctx;
	uint32_t i;

	if (pool_fails(p))
		return NULL;
	/* A block is not used again in the change that has freed it */
	for (i = 0; i < POOL_BLKS && (p->blk[i].used || p->blk[i].changed); i++)
		;
	if (i == POOL_BLKS) {
		p->full = true;
		return NULL;
	}
	if (p->blk[i].data == NULL) {
		p->blk[i].data = fuzz_alloc(POOL_SIZE);
		p->blk[i].old = fuzz_alloc(POOL_SIZE);
		memset(p->blk[i].data, 0, POOL_SIZE);
	}
	pool_save(p, &p->blk[i]);
	p->blk[i].used = true;
	p->news++;
	*addr = advfs5_addr(1, POOL_FIRST + i);
	advfs5_blk_init(p->blk[i].data, POOL_SIZE, pool_uuid, *addr, &owner);
	return p->blk[i].data;
}

/* The bitmap of a volume knows when a block is freed twice */
static bool
pool_free(void *ctx, uint64_t addr)
{
	struct pool *p = ctx;
	struct pool_blk *b = pool_at(p, addr);

	if (b == NULL || !b->used || pool_fails(p))
		return false;
	pool_save(p, b);
	b->used = false;
	return true;
}

static void
pool_begin(struct pool *p)
{
	uint32_t i;

	p->news = p->changed = p->calls = 0;
	p->is_free = p->full = false;
	for (i = 0; i < POOL_BLKS; i++) {
		p->blk[i].was_used = p->blk[i].used;
		p->blk[i].changed = false;
	}
}

/* Each block that was changed is right, and has no more entries than it may */
static void
pool_check(struct pool *p)
{
	const advfs5_tree_t *t;
	uint32_t i, at;

	for (i = 0; i < POOL_BLKS; i++) {
		const struct pool_blk *b = &p->blk[i];

		if (!b->changed || !b->used)
			continue;
		FUZZ_CHECK(advfs5_tree_check(b->data, POOL_SIZE, &at) ==
		    ADVFS5_TREE_OK);
		t = (const advfs5_tree_t *)(b->data + sizeof(advfs5_blk_t));
		FUZZ_CHECK(ADVFS_R32(t->count) <= p->max);
		/* Nothing old is left behind the entries */
		at = sizeof(advfs5_blk_t) + sizeof(*t) + ADVFS_R32(t->count) *
		    (uint32_t)sizeof(advfs5_extent_t);
		for (; at < POOL_SIZE && !p->damaged; at++)
			FUZZ_CHECK(!b->data[at]);
	}
}

/* Keep the changes, and then all has to be right, or throw them away */
static void
pool_end(struct pool *p, bool keep)
{
	uint32_t i;

	if (keep) {
		pool_check(p);
		return;
	}
	for (i = 0; i < POOL_BLKS; i++) {
		struct pool_blk *b = &p->blk[i];

		b->used = b->was_used;
		if (b->changed)
			memcpy(b->data, b->old, POOL_SIZE);
	}
}

/* Is all as it was before this change? */
static inline bool
pool_same(const struct pool *p)
{
	uint32_t i;

	for (i = 0; i < POOL_BLKS; i++)
		if (p->blk[i].used != p->blk[i].was_used || (p->blk[i].changed &&
		    memcmp(p->blk[i].old, p->blk[i].data, POOL_SIZE) != 0))
			return false;
	return true;
}

static uint32_t
pool_used(const struct pool *p)
{
	uint32_t i, n = 0;

	for (i = 0; i < POOL_BLKS; i++)
		n += p->blk[i].used;
	return n;
}

/* Blocks of a tree without damage, from the root on. Adds the entries of the leaves. */
static uint32_t
pool_count(struct pool *p, uint64_t addr, uint32_t height, uint64_t *entries)
{
	const struct pool_blk *b = pool_at(p, addr);
	const advfs5_tree_t *t;
	const advfs5_extent_t *e;
	uint32_t i, n = 1;

	FUZZ_CHECK(b != NULL && b->used);
	t = (const advfs5_tree_t *)(b->data + sizeof(advfs5_blk_t));
	e = (const advfs5_extent_t *)(t + 1);
	FUZZ_CHECK(t->level == height - 1);
	if (t->level == 0) {
		*entries += ADVFS_R32(t->count);
		return 1;
	}
	for (i = 0; i < ADVFS_R32(t->count); i++)
		n += pool_count(p, ADVFS_R64(e[i].at), height - 1, entries);
	return n;
}

/*
 * A tree that is as high as it can be with few blocks: only those on the way to its
 * first entry have four entries, and all others have one. It is made from its end on,
 * and *key is where the last block has begun. The pieces have 8 blocks each.
 */
static uint64_t
pool_tall(struct pool *p, uint16_t type, uint32_t level, bool first,
    uint64_t right[ADVFS5_TREE_MAX_HEIGHT], uint64_t *key)
{
	const uint32_t n = first ? 4 : 1;
	const bool names = type == ADVFS5_TREE_NAMES;
	uint64_t addr = 0, end = *key;
	uint8_t *blk = pool_alloc(p, &addr);
	advfs5_tree_t *t = (advfs5_tree_t *)(blk + sizeof(advfs5_blk_t));
	advfs5_extent_t *e = (advfs5_extent_t *)(t + 1);
	uint32_t i;

	FUZZ_CHECK(blk != NULL);
	t->type = ADVFS_W16(type);
	t->version = ADVFS5_TREE_VERSION;
	t->level = (uint8_t)level;
	t->count = ADVFS_W32(n);
	for (i = n; i--;) {
		if (level) {
			e[i].at = ADVFS_W64(pool_tall(p, type, level - 1,
			    first && i == 0, right, key));
		} else {
			*key -= names ? 1ULL << ADVFS5_INDEX_POS_BITS : 8;
			e[i].at = ADVFS_W64(names ?
			    *key >> ADVFS5_INDEX_POS_BITS :
			    advfs5_addr(1, 5000 + *key * 3));
		}
		e[i].off = ADVFS_W64(names && level && i == 0 ? 0 : *key);
	}
	if (!names) {
		t->first = e[0].off;
		t->right = ADVFS_W64(right[level]);
		t->end = ADVFS_W64(level && !right[level] ? ~0ULL : end);
		right[level] = addr;
	}
	return addr;
}

/* The entries of all leaves of such a tree */
static uint32_t
pool_tall_count(uint32_t height)
{
	return 4 + 3 * (height - 1);
}

/*
 * Damage a block, but only so that it is right by itself: every other one is refused
 * when it is read. True if there is something else in it now.
 */
static bool
pool_damage(struct pool *p, struct fuzz_in *in)
{
	struct pool_blk *b = &p->blk[fuzz_u8(in) % 16];
	uint8_t where = fuzz_u8(in) % p->max, how = fuzz_u8(in);
	uint64_t x = fuzz_num(in);
	const struct pool_blk *other = &p->blk[x % 16];
	advfs5_extent_t *e;
	advfs5_tree_t *t;
	uint32_t at;

	if (b->data == NULL || !b->used)
		return false;
	memcpy(b->old, b->data, POOL_SIZE);
	t = (advfs5_tree_t *)(b->data + sizeof(advfs5_blk_t));
	e = (advfs5_extent_t *)(t + 1);
	/* The first key of another block is just where this one can begin or end */
	if (how & 0x20 && other->data != NULL)
		x = ADVFS_R64(((const advfs5_extent_t *)(other->data +
		    sizeof(advfs5_blk_t) + sizeof(*t)))->off) + (how >> 6) - 1;
	switch (how % 16) {
	case 8:
		/* The same block in the other kind of tree */
		if (ADVFS_R16(t->type) == ADVFS5_TREE_NAMES) {
			t->type = ADVFS_W16(ADVFS5_TREE_EXTENTS);
			t->first = e[0].off;
			t->end = ADVFS_W64(~0ULL);
		} else {
			t->type = ADVFS_W16(ADVFS5_TREE_NAMES);
			t->first = t->end = t->right = 0;
		}
		break;
	case 0:
		t->level = (uint8_t)x;
		break;
	case 1:
		t->count = ADVFS_W32((uint32_t)x);
		break;
	case 2:
		t->first = ADVFS_W64(x);
		break;
	case 3:
		t->end = ADVFS_W64(where & 1 ? ~0ULL : x);
		break;
	case 4:
		t->right = where & 1 ? 0 : ADVFS_W64(advfs5_addr(1,
		    POOL_FIRST + x % 16));
		break;
	case 5:
	case 13:
		e[where].off = ADVFS_W64(x);
		if (where == 0)
			t->first = e[0].off;
		break;
	case 6:
	case 14:
		/* Another block of the tree, also the block itself */
		e[where].at = ADVFS_W64(advfs5_addr(1, POOL_FIRST + x % 16));
		break;
	case 7:
	case 15:
		e[where].at = ADVFS_W64(x);
		break;
	}
	if (advfs5_tree_check(b->data, POOL_SIZE, &at) == ADVFS5_TREE_OK &&
	    ADVFS_R32(t->count) <= p->max) {
		p->damaged |= memcmp(b->old, b->data, POOL_SIZE) != 0;
		return memcmp(b->old, b->data, POOL_SIZE) != 0;
	}
	memcpy(b->data, b->old, POOL_SIZE);
	return false;
}

static void
pool_done(struct pool *p)
{
	uint32_t i;

	for (i = 0; i < POOL_BLKS; i++) {
		free(p->blk[i].data);
		free(p->blk[i].old);
	}
	free(p->look);
}

#endif /* _ADVFS_FUZZ_POOL_H */
