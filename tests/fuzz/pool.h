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
	bool		is_free;	/* get() for a block without an owner */
};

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
	if (b == NULL)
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

	if (b == NULL)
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

	/* A block is not used again in the change that has freed it */
	for (i = 0; i < POOL_BLKS && (p->blk[i].used || p->blk[i].changed); i++)
		;
	if (i == POOL_BLKS)
		return NULL;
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

	if (b == NULL || !b->used)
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
	p->is_free = false;
	for (i = 0; i < POOL_BLKS; i++) {
		p->blk[i].was_used = p->blk[i].used;
		p->blk[i].changed = false;
	}
}

/* Keep the changes, and then each block has to be right, or throw them away */
static void
pool_end(struct pool *p, bool keep)
{
	uint32_t i, at;

	for (i = 0; i < POOL_BLKS; i++) {
		struct pool_blk *b = &p->blk[i];

		if (!keep) {
			b->used = b->was_used;
			if (b->changed)
				memcpy(b->data, b->old, POOL_SIZE);
		} else if (b->changed && b->used) {
			FUZZ_CHECK(advfs5_tree_check(b->data, POOL_SIZE,
			    &at) == ADVFS5_TREE_OK);
		}
	}
}

static uint32_t
pool_used(const struct pool *p)
{
	uint32_t i, n = 0;

	for (i = 0; i < POOL_BLKS; i++)
		n += p->blk[i].used;
	return n;
}

/*
 * Damage a block, but only so that it is right by itself: every other one is refused
 * when it is read. True if there is something else in it now.
 */
static bool
pool_damage(struct pool *p, struct fuzz_in *in, uint32_t tree_max)
{
	struct pool_blk *b = &p->blk[fuzz_u8(in) % 16];
	uint8_t where = fuzz_u8(in) % tree_max, how = fuzz_u8(in);
	uint64_t x = fuzz_num(in);
	advfs5_extent_t *e;
	advfs5_tree_t *t;
	uint32_t at;

	if (b->data == NULL || !b->used)
		return false;
	memcpy(b->old, b->data, POOL_SIZE);
	t = (advfs5_tree_t *)(b->data + sizeof(advfs5_blk_t));
	e = (advfs5_extent_t *)(t + 1);
	switch (how % 8) {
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
		e[where].off = ADVFS_W64(x);
		if (where == 0)
			t->first = e[0].off;
		break;
	case 6:
		/* Another block of the tree, also the block itself */
		e[where].at = ADVFS_W64(advfs5_addr(1, POOL_FIRST + x % 16));
		break;
	case 7:
		e[where].at = ADVFS_W64(x);
		break;
	}
	if (advfs5_tree_check(b->data, POOL_SIZE, &at) == ADVFS5_TREE_OK &&
	    ADVFS_R32(t->count) <= tree_max)
		return memcmp(b->old, b->data, POOL_SIZE) != 0;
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
