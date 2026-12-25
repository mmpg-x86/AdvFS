/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_tree.h -- blocks of trees of version 5
 *
 * For the kernel and for the tools. No I/O.
 */

#ifndef _ADVFS5_TREE_H
#define _ADVFS5_TREE_H

#include "advfs/advfs_compat.h"
#include "advfs/ods5_file.h"
#include "advfs5_cell.h"

/* What is wrong with a block, in the order of the checks */
enum advfs5_tree_state {
	ADVFS5_TREE_OK = 0,
	ADVFS5_TREE_BAD_TYPE,	/* or a version that this code does not know */
	ADVFS5_TREE_BAD_LEVEL,
	ADVFS5_TREE_BAD_COUNT,
	ADVFS5_TREE_BAD_KEYS,	/* do not go up from first to end */
	ADVFS5_TREE_BAD_ENTRY,	/* a piece or a child that cannot be */
	ADVFS5_TREE_BAD_RIGHT,	/* neighbour */
	ADVFS5_TREE_BAD_PARENT,	/* it has other keys or another level than its
				 * parent says */
	ADVFS5_TREE_STATES
};

/* What the parent says, or the root record */
struct advfs5_tree_want {
	uint32_t	level;
	uint64_t	first;		/* key, 0 for the root */
	uint64_t	end;		/* first key of the right neighbour, or all
					 * ones if there is none */
};

/* Entries that have room in a block */
uint32_t advfs5_tree_max(uint32_t blk_size);

/*
 * A block of size bytes, of which advfs5_blk_check() has checked the header and
 * the owner. This is true or not whatever its parent says, so it need not be
 * done again for a block that is in memory. at gets the number of the entry with
 * the error. Whether a volume has the blocks of a piece is up to the caller.
 */
enum advfs5_tree_state advfs5_tree_check(const void *blk, uint32_t size,
    uint32_t *at);

/* Does a block of the map of a file, that is right, belong here? ADVFS5_TREE_OK or
 * _BAD_PARENT. See advfs5_index.h for the index of a folder. */
enum advfs5_tree_state advfs5_tree_fits(const void *blk,
    const struct advfs5_tree_want *want);

/* The last entry whose key is not above key. Only in a block that is right, and
 * its first key is not above key. */
uint32_t advfs5_tree_find(const void *blk, uint64_t key);

/* An entry and where it ends: a piece of a leaf, or for another block the
 * address of the child and what that has to be */
bool advfs5_tree_piece(const void *blk, uint32_t size, uint32_t entry,
    struct advfs5_extent *x);
uint64_t advfs5_tree_child(const void *blk, uint32_t entry,
    struct advfs5_tree_want *want);

/* A few words for a message, never NULL */
const char *advfs5_tree_strstate(enum advfs5_tree_state state);

#endif /* _ADVFS5_TREE_H */
