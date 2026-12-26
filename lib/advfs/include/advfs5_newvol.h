/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_newvol.h -- the metadata of a volume that is added to a filesystem of
 * version 5
 *
 * For the kernel and for the tools. No I/O: the caller gets one block after the
 * other and writes them, and the header last.
 */

#ifndef _ADVFS5_NEWVOL_H
#define _ADVFS5_NEWVOL_H

#include "advfs/advfs_compat.h"
#include "advfs/ods5_file.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"

/* What the caller knows, and then where everything is, in blocks */
struct advfs5_newvol {
	uint32_t	blk_size;
	uint32_t	vd;
	uint64_t	nblk;
	uint64_t	member;
	uint32_t	nr_vols;	/* with this one */
	uint64_t	sec;		/* the time */
	uint32_t	nsec;
	const uint8_t	*uuid;		/* meta_uuid of the filesystem */
	uint64_t	seq;		/* newest segment of the log. None has
					 * these blocks, but a lost log can only
					 * be made again behind all numbers that
					 * are in use. */

	uint64_t	cells;		/* three blocks: the map of the cell
					 * file, the fixed cells, free ones */
	uint64_t	summary;	/* its header and all levels */
	uint32_t	levels;
	uint64_t	level[ADVFS5_SUM_MAX_LEVELS];	/* blocks in each */
	uint64_t	bitmap, bitmap_cnt;
	uint64_t	used;		/* all blocks before that */
	uint64_t	meta_copy;	/* of the block with the fixed cells */
	uint64_t	far_copy;	/* of the header */
	uint64_t	reserve;	/* blocks held back for metadata */
	uint64_t	free;
	uint64_t	count;		/* of blocks to write, but not the
					 * headers */
};

/* False if the volume is too small */
bool advfs5_newvol_plan(struct advfs5_newvol *v);

/* Make block i of count, ready to be written with the checksum. Where it
 * belongs. */
uint64_t advfs5_newvol_blk(const struct advfs5_newvol *v, uint64_t i,
    void *blk);

/* The header, for all three places: one has what all volumes have in common, and
 * size is that of the device in bytes. The caller sets pos and seals it. */
void advfs5_newvol_hdr(const struct advfs5_newvol *v, const advfs5_hdr_t *one,
    uint64_t size, advfs5_hdr_t *h);

#endif /* _ADVFS5_NEWVOL_H */
