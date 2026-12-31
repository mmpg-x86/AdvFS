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
#include <stdio.h>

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
	bool		 whole;		/* nothing is wrong with the pieces, but
					 * the root can have another number */
} advfs5_map_t;

/* The index of a folder */
typedef struct advfs5_names {
	struct advfs5_name_at {
		uint64_t	 key;
		uint64_t	 blk;	/* of the folder */
	}		*e;		/* in the order of the keys */
	size_t		 n, alloc;
	uint64_t	*tree;		/* addresses of its blocks */
	size_t		 ntree, tree_alloc;
} advfs5_names_t;

/* The last block of a value, with len bytes of it */
typedef struct advfs5_tail {
	uint32_t	 vd, len;
	uint64_t	 blk;
} advfs5_tail_t;

/* A folder, for a list of those with an index */
struct advfs5_folder_at {
	uint64_t	 fileset, file;
	uint64_t	 cell;		/* address of the first one */
	uint32_t	 reuse;
};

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
	struct advfs5_folder_at *index;	/* folders that have one */
	size_t		 nindex, index_alloc;
} advfs5_seen_t;

/* A block of a tree that was made again, and not written */
struct advfs5_again {
	uint64_t	 addr;
	uint8_t		*data;
	size_t		 next;		/* in the same chain, + 1, or 0 */
};

typedef struct advfs5_view {
	const advfs5_dev_t *vol[ADVFS5_MAX_VD + 1];	/* by number */
	uint32_t	 blk_size;
	advfs5_jrnl_t	 jrnl;		/* bad if its state or replay is */
	advfs5_map_t	 cells[ADVFS5_MAX_VD + 1];	/* of the cell files */
	struct advfs5_cell_blks *kept;	/* blocks with cells */
	struct advfs5_again *again;	/* these are read instead of the ones
					 * on the disk */
	size_t		 nagain;
	size_t		*again_hash;	/* chains, the newest first, + 1 */
	uint32_t	 again_bits;	/* 1 << this many of them */
	uint64_t	 newest;	/* number of a segment in the blocks
					 * that were read */
	uint64_t	 spare[8];	/* addresses of the first blocks that
					 * were read with a spare field that is
					 * not zero */
	uint32_t	 nspare;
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
 * The index with this record, of the folder whose first cell this is.  After an
 * error *ix has what was found before.
 */
int advfs5_fs_index(advfs5_view_t *fs, const advfs5_cell_t *c,
    const advfs5_root_t *root, advfs5_names_t *ix);
void advfs5_names_free(advfs5_names_t *ix);

/* The name of an entry in block blk of the folder, unless it is "." or "..".
 * Its key has position 0.  False without memory. */
bool advfs5_names_add(advfs5_names_t *l, const uint8_t seed[16],
    const advfs5_dirent_t *e, uint64_t blk);
/* By the key, and then by the block */
void advfs5_names_sort(advfs5_names_t *l);
/* What is wrong if the index does not have these names and no others, or NULL.
 * Afterwards both are sorted, and the keys have no positions any more. */
const char *advfs5_names_differ(advfs5_names_t *ix, advfs5_names_t *l);

/*
 * After an error of advfs5_fs_map(): blocks above the leaves say nothing that
 * the ones below do not say as well.  So make them again in fs->again if all
 * leaves are good.  first has the addresses of the nfirst blocks in use that
 * can be the first one of a level of this tree.  True if advfs5_fs_map() works
 * now.  Without that, or if there is more than one way or far too many blocks
 * in first, fs->again stays as it was.
 */
bool advfs5_fs_tree_again(advfs5_view_t *fs, const advfs5_cell_t *c,
    const uint64_t *first, size_t nfirst);

/* From now on the block at addr is this one, which is freed with fs.  False
 * without memory, and then data is freed, too. */
bool advfs5_fs_again(advfs5_view_t *fs, uint64_t addr, uint8_t *data);

/* That data, or NULL if the block is as it is on the disk or in the log */
const uint8_t *advfs5_fs_find_again(const advfs5_view_t *fs, uint64_t addr);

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

/*
 * The table of volumes: tab gets the entry of each volume, and zeros where there
 * is none.  ADVFS_E_CORRUPT also if it is not complete.
 */
int advfs5_fs_table(advfs5_view_t *fs, advfs5_vol_t tab[ADVFS5_MAX_VD + 1]);

/*
 * Leave out the volumes that do not belong to the filesystem: the last step of a
 * removal deletes their headers, and a power cut can come before that.  One that
 * is still being added has nothing yet.  Only the table of volume 1 can tell,
 * by the member number, which is never used again.  *n gets the number of those
 * that are left; the others are behind them in v, and have to be closed, too.
 * A line for each goes to out.  Without a good table all are left in.
 */
int advfs5_fs_pick(advfs5_dev_t *v, uint32_t *n, FILE *out);

/* The caller has written to the volumes */
void advfs5_fs_changed(advfs5_view_t *fs);

/*
 * For a volume whose cell file has lost its map: read the whole volume, and make
 * a map of the blocks of cells that say that they belong to it.  cnt is set to
 * their number.  Places without one are gaps in the map.  Only for a copy of the
 * files: who can write to a file could have made such a block there.  nbad: how
 * many blocks of the volume could not be read.
 */
int advfs5_fs_find_cells(advfs5_view_t *fs, uint32_t vd, uint64_t *cnt,
    uint64_t *nbad);

#endif /* _ADVFS5_FS_H_ */
