/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_cell.h -- cells of version 5, and where files are
 *
 * For the kernel and for the tools. No I/O. Block sizes are 4, 16 or 64 KiB.
 */

#ifndef _ADVFS5_CELL_H
#define _ADVFS5_CELL_H

#include "advfs/advfs_compat.h"
#include "advfs/ods5_file.h"
#include "advfs5_hdr.h"

/* ------------------------------------------------------------------ */
/* Places                                                             */
/* ------------------------------------------------------------------ */

/* Entries of size bytes in a block, after its header */
uint32_t advfs5_per_blk(uint32_t blk_size, uint32_t size);
uint32_t advfs5_cells_per_blk(uint32_t blk_size);

/* The cell file and the file directories have groups of so many blocks, and so
 * many blocks have their bits in one block of the bitmap */
uint32_t advfs5_group_blks(uint32_t blk_size);

/* Is this block of such a file the map of a group? */
bool advfs5_is_map(uint32_t blk_size, uint64_t blk);

/* The block of the file directory with the entry of a file, and which one */
uint64_t advfs5_filenum_blk(uint32_t blk_size, uint64_t file, uint32_t *entry);

struct advfs5_cell_pos {
	uint64_t	blk;		/* of the cell file */
	uint32_t	vd;
	uint32_t	cell;		/* in the block */
};

/* 0 if there is no such address */
uint64_t advfs5_cell_addr(uint32_t vd, uint64_t blk, uint32_t cell);

/* False if there can be no cell with this address */
bool advfs5_cell_pos(uint32_t blk_size, uint64_t addr,
    struct advfs5_cell_pos *pos);

/* ------------------------------------------------------------------ */
/* Pieces                                                             */
/* ------------------------------------------------------------------ */

struct advfs5_extent {
	uint64_t	off, len;	/* blocks */
	uint64_t	blk;
	uint32_t	vd;		/* 0 in a hole */
	bool		unwritten;
};

/* A piece that ends at end. False if it cannot be, but whether the volume has
 * these blocks, and whether they are in its log, is up to the caller. */
bool advfs5_extent_get(const advfs5_extent_t *e, uint64_t end,
    uint32_t blk_size, struct advfs5_extent *x);

/* ------------------------------------------------------------------ */
/* Cells                                                              */
/* ------------------------------------------------------------------ */

/* What is wrong with a cell, in the order of the checks */
enum advfs5_cell_state {
	ADVFS5_CELL_OK = 0,
	ADVFS5_CELL_BAD_KIND,
	ADVFS5_CELL_IS_FREE,	/* but it should have an owner */
	ADVFS5_CELL_OWNER,	/* another one, or one that cannot be */
	ADVFS5_CELL_PLACE,	/* another place in the chain */
	ADVFS5_CELL_NEXT,	/* no address of a cell */
	ADVFS5_CELL_USED,	/* the records do not end where they should */
	ADVFS5_CELL_REC_PLACE,	/* a record that cannot be here, or one is
				 * missing */
	ADVFS5_CELL_REC_LEN,
	ADVFS5_CELL_REC_VALUE,
	ADVFS5_CELL_STATES
};

struct advfs5_cell_owner {
	uint64_t	fileset;
	uint64_t	file;
	uint32_t	reuse;
	uint32_t	place;		/* of the cell in the chain */
};

/*
 * Check a cell of a block that has a right checksum. Without an owner a free
 * cell is right too. type gets the type of the record with the error, or of the
 * missing one. Records of an unknown type or version are no error, see
 * advfs5_cell_access().
 */
enum advfs5_cell_state advfs5_cell_check(const advfs5_cell_t *c,
    uint32_t blk_size, const struct advfs5_cell_owner *owner, uint32_t *type);

/* The record after prev, the first one with NULL. NULL if there is none. The
 * record is always inside of the cell. */
const advfs5_cellrec_t *advfs5_cellrec_next(const advfs5_cell_t *c,
    const advfs5_cellrec_t *prev);

/* The first record of this type and with a known version, or NULL. What follows
 * its 8 bytes has the right length if the cell is right. Only the reader of the
 * whole chain can check what goes on in the next cell: whether the parts of an
 * attribute or of contents, the entries of a list, or the parts of the volume
 * table fit together. */
const void *advfs5_cellrec_find(const advfs5_cell_t *c, uint32_t type);

/* Does this code know the type and the version? Others have to be reported. */
bool advfs5_cellrec_known(const advfs5_cellrec_t *r);

/* What may be done with the file, because of unknown records and marks, and of an
 * index that nothing would keep up. For the fixed cells that are not files: with the
 * filesystem. */
enum advfs5_access advfs5_cell_access(const advfs5_cell_t *c);

/*
 * Changes of a cell that is right. Pointers to other records do not stay valid.
 */

/* Make it the cell at a place in the chain of a file, without records */
void advfs5_cell_init(advfs5_cell_t *c, const struct advfs5_cell_owner *owner);

/* The bytes that a new record can have, after its first 8 */
uint32_t advfs5_cell_room(const advfs5_cell_t *c);

/* Add a record with version 1 behind the others. What follows its 8 bytes, all
 * zero, or NULL if there is no room. */
void *advfs5_cellrec_add(advfs5_cell_t *c, uint32_t type, uint32_t len);

/* The same right behind another record. The last one of a cell can go on in the
 * next cell, and then nothing may be added behind it. */
void *advfs5_cellrec_add_behind(advfs5_cell_t *c, const advfs5_cellrec_t *r,
    uint32_t type, uint32_t len);

/* Give a record another length, after its 8 bytes. Its bytes stay, and new ones
 * are zero. False if there is no room. */
bool advfs5_cellrec_resize(advfs5_cell_t *c, const advfs5_cellrec_t *r,
    uint32_t len);

void advfs5_cellrec_remove(advfs5_cell_t *c, const advfs5_cellrec_t *r);

/* A few words for a message, never NULL */
const char *advfs5_cell_strstate(enum advfs5_cell_state state);

#endif /* _ADVFS5_CELL_H */
