/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_tree.c -- blocks of trees of version 5
 */

#include "advfs/advfs_compat.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_tree.h"

#define NO_END	(~0ULL)

static const advfs5_tree_t *
head(const void *blk)
{
	return (const advfs5_tree_t *)((const advfs5_blk_t *)blk + 1);
}

static const advfs5_extent_t *
entries(const void *blk)
{
	return (const advfs5_extent_t *)(head(blk) + 1);
}

uint32_t
advfs5_tree_max(uint32_t blk_size)
{
	return (blk_size - (uint32_t)(sizeof(advfs5_blk_t) +
	    sizeof(advfs5_tree_t))) / (uint32_t)sizeof(advfs5_extent_t);
}

/* Where entry i ends, of n */
static uint64_t
end_of(const void *blk, uint32_t i, uint32_t n)
{
	return i + 1 < n ? ADVFS_R64(entries(blk)[i + 1].off) :
	    ADVFS_R64(head(blk)->end);
}

/* The address of a block of the tree */
static bool
is_addr(uint64_t addr, uint32_t size)
{
	return advfs5_addr_valid(addr) &&
	    advfs5_addr_blk(addr) >= ADVFS5_RESERVED / size;
}

/* A block of the index of a folder */
static enum advfs5_tree_state
names_check(const void *blk, uint32_t size, uint32_t *at)
{
	const advfs5_tree_t *t = head(blk);
	const advfs5_extent_t *e = entries(blk);
	uint32_t i, n = ADVFS_R32(t->count);

	if (t->level >= ADVFS5_INDEX_MAX_HEIGHT)
		return ADVFS5_TREE_BAD_LEVEL;
	if (n == 0 || n > advfs5_tree_max(size))
		return ADVFS5_TREE_BAD_COUNT;
	if (t->first || t->end || t->right)
		return ADVFS5_TREE_BAD_RIGHT;
	for (i = 0; i < n; i++) {
		uint64_t key = ADVFS_R64(e[i].off), to = ADVFS_R64(e[i].at);

		*at = i;
		if (i ? key <= ADVFS_R64(e[i - 1].off) : t->level && key)
			return ADVFS5_TREE_BAD_KEYS;
		if ((key & ADVFS5_INDEX_MAX_SAME) == ADVFS5_INDEX_MAX_SAME)
			return ADVFS5_TREE_BAD_KEYS;
		if (t->level ? !is_addr(to, size) : to > ADVFS5_INDEX_MAX_BLK)
			return ADVFS5_TREE_BAD_ENTRY;
	}
	*at = 0;
	return ADVFS5_TREE_OK;
}

enum advfs5_tree_state
advfs5_tree_check(const void *blk, uint32_t size, uint32_t *at)
{
	const advfs5_tree_t *t = head(blk);
	const advfs5_extent_t *e = entries(blk);
	uint32_t i, n = ADVFS_R32(t->count);
	uint64_t end = ADVFS_R64(t->end);

	*at = 0;
	if (ADVFS_R16(t->type) == ADVFS5_TREE_NAMES &&
	    t->version == ADVFS5_TREE_VERSION)
		return names_check(blk, size, at);
	if (ADVFS_R16(t->type) != ADVFS5_TREE_EXTENTS ||
	    t->version != ADVFS5_TREE_VERSION)
		return ADVFS5_TREE_BAD_TYPE;
	if (t->level >= ADVFS5_TREE_MAX_HEIGHT)
		return ADVFS5_TREE_BAD_LEVEL;
	if (n == 0 || n > advfs5_tree_max(size))
		return ADVFS5_TREE_BAD_COUNT;
	if (ADVFS_R64(e[0].off) != ADVFS_R64(t->first))
		return ADVFS5_TREE_BAD_KEYS;
	for (i = 0; i < n; i++) {
		struct advfs5_extent x;

		*at = i;
		if (ADVFS_R64(e[i].off) >= end_of(blk, i, n))
			return ADVFS5_TREE_BAD_KEYS;
		if (t->level ? !is_addr(ADVFS_R64(e[i].at), size) :
		    !advfs5_extent_get(&e[i], end_of(blk, i, n), size, &x))
			return ADVFS5_TREE_BAD_ENTRY;
	}
	*at = 0;
	if (t->right && !is_addr(ADVFS_R64(t->right), size))
		return ADVFS5_TREE_BAD_RIGHT;
	/* A leaf without a neighbour ends with its last piece */
	if (t->level ? !t->right != (end == NO_END) : end == NO_END)
		return ADVFS5_TREE_BAD_RIGHT;
	return ADVFS5_TREE_OK;
}

enum advfs5_tree_state
advfs5_tree_fits(const void *blk, const struct advfs5_tree_want *want)
{
	const advfs5_tree_t *t = head(blk);
	bool last = want->end == NO_END;

	if (ADVFS_R16(t->type) != ADVFS5_TREE_EXTENTS ||
	    t->level != want->level || ADVFS_R64(t->first) != want->first ||
	    !t->right != last)
		return ADVFS5_TREE_BAD_PARENT;
	/* The end of the last one was checked, or nobody else knows it */
	if (!last && ADVFS_R64(t->end) != want->end)
		return ADVFS5_TREE_BAD_PARENT;
	return ADVFS5_TREE_OK;
}

uint32_t
advfs5_tree_find(const void *blk, uint64_t key)
{
	const advfs5_extent_t *e = entries(blk);
	uint32_t lo = 0, hi = ADVFS_R32(head(blk)->count), mid;

	while (hi - lo > 1) {
		mid = lo + (hi - lo) / 2;
		if (ADVFS_R64(e[mid].off) <= key)
			lo = mid;
		else
			hi = mid;
	}
	return lo;
}

bool
advfs5_tree_piece(const void *blk, uint32_t size, uint32_t entry,
    struct advfs5_extent *x)
{
	return advfs5_extent_get(&entries(blk)[entry],
	    end_of(blk, entry, ADVFS_R32(head(blk)->count)), size, x);
}

uint64_t
advfs5_tree_child(const void *blk, uint32_t entry,
    struct advfs5_tree_want *want)
{
	const advfs5_extent_t *e = &entries(blk)[entry];

	want->level = head(blk)->level - 1U;
	want->first = ADVFS_R64(e->off);
	want->end = end_of(blk, entry, ADVFS_R32(head(blk)->count));
	return ADVFS_R64(e->at);
}

const char *
advfs5_tree_strstate(enum advfs5_tree_state state)
{
	static const char *const text[ADVFS5_TREE_STATES] = {
		[ADVFS5_TREE_OK] = "ok",
		[ADVFS5_TREE_BAD_TYPE] = "unknown type of tree",
		[ADVFS5_TREE_BAD_LEVEL] = "impossible level",
		[ADVFS5_TREE_BAD_COUNT] = "impossible number of entries",
		[ADVFS5_TREE_BAD_KEYS] = "keys in a wrong order",
		[ADVFS5_TREE_BAD_ENTRY] = "impossible entry",
		[ADVFS5_TREE_BAD_RIGHT] = "wrong right neighbour",
		[ADVFS5_TREE_BAD_PARENT] = "does not fit to its parent",
	};

	return (unsigned int)state < ADVFS5_TREE_STATES ? text[state] :
	    "unknown";
}
