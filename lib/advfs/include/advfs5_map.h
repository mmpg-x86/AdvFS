/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_map.h -- change where the blocks of a file are, version 5
 *
 * A file has no pieces, a list of them in its first cell, or a tree of blocks.
 * All changes are made in copies: the caller gives out blocks that can be
 * changed, and throws them away together with the map after an error.
 */

#ifndef _ADVFS5_MAP_H
#define _ADVFS5_MAP_H

#include "advfs/advfs_compat.h"
#include "advfs/ods5_file.h"
#include "advfs5_cell.h"
#include "advfs5_tree.h"

/* Pieces in a list, if nothing else is in the cell */
#define ADVFS5_LIST_MAX		16U

/*
 * What a map is without its blocks. One of these: count is 0, height is 0 and
 * count entries and the end are in list, or root is the top of a tree.
 */
struct advfs5_map {
	uint64_t	count;		/* pieces, also holes */
	uint64_t	root;		/* address */
	uint32_t	height;
	advfs5_extent_t	list[ADVFS5_LIST_MAX + 1];
};

/*
 * Blocks of the tree. A block that was checked, and that the caller will write.
 * NULL is an error, which the caller knows about. Several blocks are in use at
 * the same time, and a second call for a block gives the same memory.
 */
struct advfs5_map_io {
	void		*ctx;
	uint32_t	blk_size;
	uint32_t	list_max;	/* pieces that the cell has room for */
	uint32_t	tree_max;	/* entries in a block, 4 or more, and 2
					 * more than list_max. Tests have fewer
					 * than advfs5_tree_max(). */
	void		*(*get)(void *ctx, uint64_t addr);
	/* A new one, with a header and zeros after that */
	void		*(*alloc)(void *ctx, uint64_t *addr);
	bool		(*free)(void *ctx, uint64_t addr);
	/* Only for an index: a block to read, as the change has left it so far. It
	 * is there until the next call of this one. */
	const void	*(*look)(void *ctx, uint64_t addr);
};

/* The most blocks that one change can take from the caller, and change */
#define ADVFS5_MAP_NEW_BLKS	(ADVFS5_TREE_MAX_HEIGHT + 1U)
#define ADVFS5_MAP_BLKS		(3U * ADVFS5_TREE_MAX_HEIGHT)

enum advfs5_map_state {
	ADVFS5_MAP_OK = 0,
	ADVFS5_MAP_IO,		/* the caller did not give a block */
	ADVFS5_MAP_DAMAGED,	/* a block does not fit to its parent */
	ADVFS5_MAP_RANGE,	/* the change is not in one piece, or no
				 * file can have it */
	ADVFS5_MAP_FULL,	/* the tree cannot get higher */
	ADVFS5_MAP_STATES
};

/*
 * The blocks from x->off on are x from now on: blocks of a volume, or a hole
 * with vd 0. What they were before must be in one piece, or behind the last one,
 * where a hole comes into being up to x->off. A hole behind the last piece changes
 * nothing. The caller frees the old blocks.
 * Neighbours that go on are joined, if they are in the same block of the tree.
 * After ADVFS5_MAP_RANGE the map says the same as before, but perhaps with other
 * blocks: the caller keeps all that was changed, or nothing.
 */
enum advfs5_map_state advfs5_map_set(struct advfs5_map *m,
    const struct advfs5_map_io *io, const struct advfs5_extent *x);

/*
 * The piece with the block off, as the map is with all changes. Behind the last one
 * there is a hole that goes on up to the largest number.
 */
enum advfs5_map_state advfs5_map_get(struct advfs5_map *m,
    const struct advfs5_map_io *io, uint64_t off, struct advfs5_extent *x);

/*
 * The piece *x, or a part of one, gets the place "to" in the file, and leaves a hole.
 * Only holes may be where it goes, but it may overlap with its old place. Often this
 * moves only the part that is nearest to the new place, so that there is a limit for
 * the blocks that change: *x is then what was moved, as it was before.
 * It is one change with advfs5_map_set() for the hole, and one for each hole that the
 * new place has in the map, which are one or two, or a few if they are at the ends of
 * blocks of the tree. After ADVFS5_MAP_RANGE nothing has changed. After another error
 * all changes have to be thrown away.
 */
enum advfs5_map_state advfs5_map_move(struct advfs5_map *m,
    const struct advfs5_map_io *io, struct advfs5_extent *x, uint64_t to);

/*
 * Shorten the map to end blocks, but only the last piece goes, or a part of it.
 * It is in *gone, with a length of 0 if there is nothing left to do. The caller
 * frees its blocks and calls this again.
 */
enum advfs5_map_state advfs5_map_cut(struct advfs5_map *m,
    const struct advfs5_map_io *io, uint64_t end, struct advfs5_extent *gone);

/* A few words for a message, never NULL */
const char *advfs5_map_strstate(enum advfs5_map_state state);

#endif /* _ADVFS5_MAP_H */
