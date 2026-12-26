/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_fix.h -- changes that make a filesystem of version 5 right again
 *
 * The check collects them, and they are written through the log.
 */

#ifndef _ADVFS5_FIX_H_
#define _ADVFS5_FIX_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "advfs/ods5_file.h"
#include "advfs5_jrnl.h"
#include "advfs5_vol.h"

/* A block of the bitmap, and its entry in level 0 of the summary, which always
 * change together */
struct advfs5_fix_area {
	advfs5_change_t	 bits;
	uint32_t	 sum_vd;
	uint64_t	 sum_blk;
	uint32_t	 entry;		/* in it */
	advfs5_area_t	 sum;
};

/* A change of some bytes in a block of metadata */
struct advfs5_fix_patch {
	uint64_t	 addr;		/* of the block */
	size_t		 nr;		/* the later ones win */
	uint32_t	 off;		/* in the block */
	uint32_t	 len;		/* of data */
	uint32_t	 clear;		/* bytes behind those get zero */
	uint8_t		 data[16];
};

/* A file that has lost its name */
struct advfs5_fix_lost {
	uint64_t	 fileset, file;
	uint64_t	 cell;		/* address of the first one */
	uint32_t	 reuse;
	uint32_t	 nlink;		/* with one name */
	uint8_t		 type;		/* ADVFS5_FT_ */
};

typedef struct advfs5_fix {
	advfs5_change_t	*cells;		/* pairs: the fixed cells of a volume,
					 * and the copy of them */
	size_t		 ncells;
	advfs5_change_t	*first;		/* level 0 of the summary, before the
					 * areas are written */
	size_t		 nfirst;
	struct advfs5_fix_area *area;
	size_t		 narea;
	advfs5_change_t	*sum;		/* blocks of the levels above, which are
					 * only hints */
	size_t		 nsum;
	advfs5_change_t	*block;		/* new blocks for damaged ones */
	size_t		 nblock;
	struct advfs5_fix_patch *patch;	/* after those */
	size_t		 npatch;
	struct advfs5_fix_lost *lost;	/* not for advfs5_fix_write() */
	size_t		 nlost;
	struct advfs5_folder_at *index;	/* this neither */
	size_t		 nindex;
} advfs5_fix_t;

/* Add one, whose block of size bytes is copied.  False if there is no memory. */
bool advfs5_fix_area(advfs5_fix_t *fix, const struct advfs5_fix_area *a,
    uint32_t size);
bool advfs5_fix_cells(advfs5_fix_t *fix, const advfs5_change_t c[2],
    uint32_t size);
bool advfs5_fix_first(advfs5_fix_t *fix, const advfs5_change_t *c,
    uint32_t size);
bool advfs5_fix_sum(advfs5_fix_t *fix, const advfs5_change_t *c, uint32_t size);
bool advfs5_fix_block(advfs5_fix_t *fix, uint64_t addr, uint8_t *data,
    uint32_t size);
bool advfs5_fix_lost(advfs5_fix_t *fix, const struct advfs5_fix_lost *l);
bool advfs5_fix_index(advfs5_fix_t *fix, const struct advfs5_folder_at *x);

/* Add one with up to 16 bytes at data.  In a block of a folder the size of the
 * largest free entry is made right, too, so all can be 0 there. */
bool advfs5_fix_patch(advfs5_fix_t *fix, uint64_t addr, uint32_t off,
    const void *data, uint32_t len, uint32_t clear);
void advfs5_fix_free(advfs5_fix_t *fix);

/*
 * Write them to the nvol volumes at vol, which were opened to write and whose
 * log is clean.  A power cut can leave a part of them out, but nothing is wrong
 * then that was right before.  If the log is damaged and cut_log of volume 1 is
 * set, this makes a new one at the end, and until then no mount accepts the
 * volume.  The patches come after that, because they need a log.  newest is the
 * one of the check.  Returns ADVFS_E_IO, ADVFS_E_NOMEM or ADVFS_E_CORRUPT.
 */
int advfs5_fix_write(const advfs5_fix_t *fix, const advfs5_dev_t *vol,
    uint32_t nvol, uint64_t newest);

#endif /* _ADVFS5_FIX_H_ */
