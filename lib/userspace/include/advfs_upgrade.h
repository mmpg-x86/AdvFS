/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade.h -- change a volume of version 4 into one of version 5.
 *
 * So far this tells whether a volume can be changed, and plans where everything
 * goes.  Nothing here writes to the volume.
 */

#ifndef _ADVFS_UPGRADE_H_
#define _ADVFS_UPGRADE_H_

#include <stdio.h>

#include "advfs5_build.h"
#include "advfs5_fs.h"
#include "advfs_dom.h"

/*
 * Find everything that version 5 cannot hold, or that forbids the upgrade for
 * another reason, and say so in out.  Nothing is written.  The domain must have
 * no changes in memory.
 *
 * ADVFS_E_OK: none.  ADVFS_E_CORRUPT: it cannot be upgraded as it is.
 * ADVFS_E_IO and ADVFS_E_NOMEM: this is not known.
 */
int advfs_upgrade_check(advfs_dom_t *dom, bool verbose, FILE *out);

/* Blocks have 4 KiB in version 5, so a page of version 4 is two of them */
#define ADVFS_UPGRADE_BLK	4096U

/* A block that will be written */
typedef struct advfs_upgrade_sum {
	uint64_t	blk;
	uint32_t	crc;		/* of all of it */
} advfs_upgrade_sum_t;

/*
 * Where the metadata of version 5 goes, and how much space that needs.  All of it
 * goes to blocks that are free in version 4: neither its bitmap nor a file or
 * its metadata has them.  Contents of files stay where they are.
 */
typedef struct advfs_upgrade_plan {
	struct advfs5_build_opt opt;
	advfs5_hdr_t	 h;		/* the new header, not on the volume */
	uint64_t	 nblk;		/* of the volume */
	uint64_t	 nfree;		/* blocks that are free now */
	uint64_t	 need;		/* blocks for what is new, with the log and
					 * the copy of the header */
	uint64_t	 log_cnt;	/* those of the log */
	uint64_t	 longest;	/* 0: there is a place for the log.  Else the
					 * largest free area, + 1 */
	bool		 enough;	/* it can be built */
	uint8_t		*blk;		/* a bit for each block with something
					 * new, also those of the log and of
					 * the copy of the header */
	advfs_upgrade_sum_t *sum;	/* all that get contents, but not the
					 * header, in the order in which they
					 * are made */
	uint64_t	 nsum;
	uint8_t		*old;		/* a bit for each block that version 4
					 * uses */
	uint8_t		 anchor[2][ADVFS_UPGRADE_BLK];	/* of the log: its
					 * first and its last block */
} advfs_upgrade_plan_t;

/*
 * Make a plan for a volume that advfs_upgrade_check() has no reason against.  A
 * lack of space is no error, and is said in out like all else that the user
 * should know.  log_size is in bytes, 0 for the usual size.  With index, large
 * folders get one, and the header the mark for that.
 *
 * ADVFS_E_CORRUPT: the volume is not as the check has seen it.
 */
int advfs_upgrade_plan(advfs_dom_t *dom, uint64_t log_size, bool index,
    advfs_upgrade_plan_t *plan, FILE *out);
void advfs_upgrade_plan_free(advfs_upgrade_plan_t *plan);

/*
 * Give all blocks of the plan to put, but not the header and its copies.  They
 * come in any order, each of them once.
 * One that is not in the plan, or has other contents there, is never given out:
 * this stops then with ADVFS_E_CORRUPT.  So it does at the end if one is missing.
 */
int advfs_upgrade_build(advfs_dom_t *dom, const advfs_upgrade_plan_t *plan,
    advfs5_put_t put, void *ctx);

/*
 * Compare all files with what an upgrade has made of them, by their names from
 * the root folder on: records, attributes, targets of links, the places of the
 * contents, and quotas.  *ndiff is the number of differences, which are said in
 * out.  That the new metadata makes sense in itself is up to advfs5_check().
 *
 * ADVFS_E_CORRUPT: the volume of version 4 is not in order.
 */
int advfs_upgrade_compare(advfs_dom_t *dom, advfs5_view_t *fs, FILE *out,
    uint64_t *ndiff);

/* The blocks of the empty log that the upgrade writes for this header.  They
 * depend on nothing else, so they show whether the log was ever used. */
int advfs_upgrade_log(const advfs5_hdr_t *h, int (*put)(void *ctx, uint64_t blk,
    const void *data), void *ctx);

#endif /* _ADVFS_UPGRADE_H_ */
