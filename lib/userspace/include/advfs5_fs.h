/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_fs.h -- cells, files and folders of version 5, to read
 *
 * All blocks are as after a replay of the log, which is only done in memory.
 */

#ifndef _ADVFS5_FS_H_
#define _ADVFS5_FS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "advfs5_cell.h"
#include "advfs5_jrnl.h"
#include "advfs5_vol.h"

/* The pieces of a file.  They follow each other, from its block 0 to end. */
typedef struct advfs5_pieces {
	struct advfs5_extent *x;	/* holes have volume 0 */
	size_t		 n, alloc;
	uint64_t	 end;		/* blocks */
	uint64_t	*tree;		/* addresses of the blocks of its tree */
	size_t		 ntree, tree_alloc;
} advfs5_map_t;

/* The last block of a value, with len bytes of it */
typedef struct advfs5_tail {
	uint32_t	 vd, len;
	uint64_t	 blk;
} advfs5_tail_t;

/* A bit for each block of a volume, or for each cell */
typedef struct advfs5_seen {
	uint8_t		*meta[ADVFS5_MAX_VD + 1];	/* blocks of metadata,
					 * damaged ones too */
	uint8_t		*value[ADVFS5_MAX_VD + 1];	/* with values of
					 * attributes whose checksum is right */
	advfs5_tail_t	*tail;		/* where those end */
	size_t		 ntail, tail_alloc;
	uint64_t	 nother;	/* values and targets of links with
					 * blocks that can be anything */
	uint8_t		*more[ADVFS5_MAX_VD + 1];	/* cells where a list
					 * of the blocks of a value goes on */
	uint64_t	 nmore[ADVFS5_MAX_VD + 1];	/* cells that have a
					 * bit in more */
} advfs5_seen_t;

typedef struct advfs5_view {
	const advfs5_dev_t *vol[ADVFS5_MAX_VD + 1];	/* by number */
	uint32_t	 blk_size;
	advfs5_jrnl_t	 jrnl;		/* bad if its state or replay is */
	advfs5_map_t	 cells[ADVFS5_MAX_VD + 1];	/* of the cell files */
	struct advfs5_cell_blks *kept;	/* blocks with cells */
	uint64_t	 newest;	/* number of a segment in the blocks
					 * that were read */
	advfs5_seen_t	*seen;		/* gets what is read, or NULL */
	char		 why[200];	/* what was wrong, after an error */
} advfs5_view_t;

/*
 * Start with the nvol volumes at vol, which stay open.  If the log is bad, the
 * blocks are as they are on the disk.  The maps of the cell files are loaded as
 * far as they can be: without one, cells has end 0.  Returns the errors of
 * advfs5_jrnl_load(), and then *fs cannot be used.
 */
int advfs5_fs_open(advfs5_view_t *fs, const advfs5_dev_t *vol, uint32_t nvol);
void advfs5_fs_close(advfs5_view_t *fs);

/*
 * The functions below return ADVFS_E_OK, ADVFS_E_IO, ADVFS_E_NOMEM, or
 * ADVFS_E_CORRUPT, and fs->why has a few words then.  ADVFS_E_NOENT says that
 * the volume was not given.
 */

/* A block of the volume, without a look at what is in it */
int advfs5_fs_raw(advfs5_view_t *fs, uint32_t vd, uint64_t blk, void *buf);

/* A block of metadata with this owner */
int advfs5_fs_meta(advfs5_view_t *fs, uint64_t addr,
    const struct advfs5_blk_owner *owner, void *buf);

/* The block with the fixed cells of a volume, or if it is bad the copy of it */
int advfs5_fs_fixed(advfs5_view_t *fs, uint32_t vd, void *buf);

/* The piece with block blk of the file.  False behind the end. */
bool advfs5_map_find(const advfs5_map_t *map, uint64_t blk,
    struct advfs5_extent *x);
void advfs5_map_free(advfs5_map_t *map);

/* The pieces of the file whose first cell this is, which was checked */
int advfs5_fs_map(advfs5_view_t *fs, const advfs5_cell_t *c, advfs5_map_t *map);

/*
 * Block owner->pos of a metadata file with this map.  A hole is
 * ADVFS_E_CORRUPT.
 */
int advfs5_fs_block(advfs5_view_t *fs, const advfs5_map_t *map,
    const struct advfs5_blk_owner *owner, void *buf);

/*
 * A cell by its address, which has to belong to owner.  Blocks that were read
 * and are good are kept for the next cells, so what is written to the volume
 * later is not seen before advfs5_fs_changed().
 */
int advfs5_fs_cell(advfs5_view_t *fs, uint64_t addr,
    const struct advfs5_cell_owner *owner, advfs5_cell_t *c);

/* The caller has written to the volumes */
void advfs5_fs_changed(advfs5_view_t *fs);

#endif /* _ADVFS5_FS_H_ */
