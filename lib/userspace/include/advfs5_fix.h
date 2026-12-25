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
} advfs5_fix_t;

/* Add one, whose block of size bytes is copied.  False if there is no memory. */
bool advfs5_fix_area(advfs5_fix_t *fix, const struct advfs5_fix_area *a,
    uint32_t size);
bool advfs5_fix_cells(advfs5_fix_t *fix, const advfs5_change_t c[2],
    uint32_t size);
bool advfs5_fix_first(advfs5_fix_t *fix, const advfs5_change_t *c,
    uint32_t size);
bool advfs5_fix_sum(advfs5_fix_t *fix, const advfs5_change_t *c, uint32_t size);
void advfs5_fix_free(advfs5_fix_t *fix);

/*
 * Write them to the nvol volumes at vol, which were opened to write and whose
 * log is clean.  A power cut can leave a part of them out, but the filesystem
 * is right at every time.  If the log is damaged and cut_log of volume 1 is set,
 * this makes a new one at the end, and until then no mount accepts the volume.
 * newest is the one of the check.  Returns ADVFS_E_IO, ADVFS_E_NOMEM or
 * ADVFS_E_CORRUPT.
 */
int advfs5_fix_write(const advfs5_fix_t *fix, const advfs5_dev_t *vol,
    uint32_t nvol, uint64_t newest);

#endif /* _ADVFS5_FIX_H_ */
