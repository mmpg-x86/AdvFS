/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_hdr.h -- checks of the volume header of version 5
 *
 * For the kernel and for the tools. No I/O.
 */

#ifndef _ADVFS5_HDR_H
#define _ADVFS5_HDR_H

#include "advfs/advfs_compat.h"
#include "advfs/ods5.h"

/* What is wrong with a header, in the order of the checks */
enum advfs5_hdr_state {
	ADVFS5_HDR_OK = 0,
	ADVFS5_HDR_NONE,	/* not a header of version 5 */
	ADVFS5_HDR_CRC,
	ADVFS5_HDR_REV,		/* of a layout that this code does not know */
	ADVFS5_HDR_POSITION,	/* belongs to another place */
	ADVFS5_HDR_UNFINISHED,	/* a copy, the volume is still of version 4 */
	ADVFS5_HDR_FLAGS,	/* that this code does not know */
	ADVFS5_HDR_BLK_SIZE,
	ADVFS5_HDR_VOLUME,	/* number or UUID */
	ADVFS5_HDR_SIZE,	/* of the volume */
	ADVFS5_HDR_LOG,
	ADVFS5_HDR_META,
	ADVFS5_HDR_FAR,
	ADVFS5_HDR_HASH,
	ADVFS5_HDR_STATES
};

/* How a volume may be used by code that knows the marks in ods5.h */
enum advfs5_access {
	ADVFS5_READ_WRITE,
	ADVFS5_READ_ONLY,
	ADVFS5_REFUSE
};

/* The header, or a copy of it, that was found at byte pos of a volume */
enum advfs5_hdr_state advfs5_hdr_check(const advfs5_hdr_t *h, uint64_t pos);

/* A copy of the header compared with the header, or with another copy. All parts of a
 * change get one number higher, and no change begins before the copies of the last one
 * are written, so a power cut leaves a difference of one. */
enum advfs5_hdr_order {
	ADVFS5_HDR_SAME,
	ADVFS5_HDR_OLDER,	/* the copy, and it can be written again */
	ADVFS5_HDR_NEWER,	/* the copy is the right one */
	ADVFS5_HDR_CONFLICT,	/* nobody knows which one is right */
	ADVFS5_HDR_OTHER	/* the copy is of another filesystem */
};

/* Both are ok by advfs5_hdr_check() */
enum advfs5_hdr_order advfs5_hdr_compare(const advfs5_hdr_t *h,
    const advfs5_hdr_t *copy);

/* A few words for a message, never NULL */
const char *advfs5_hdr_strstate(enum advfs5_hdr_state state);

/* replay: the log has to be replayed */
enum advfs5_access advfs5_hdr_access(const advfs5_hdr_t *h, bool replay);

/* Set the checksum */
void advfs5_hdr_seal(advfs5_hdr_t *h);

/* The size of a block as a power of 2. For a header that is ok. */
unsigned int advfs5_hdr_blk_bits(const advfs5_hdr_t *h);

/* Turn on features of a sealed header: its generation goes up by one, and it gets a
 * new checksum. False if all of them were on, then nothing is changed. */
bool advfs5_hdr_add_features(advfs5_hdr_t *h, uint64_t incompat,
    uint64_t ro_compat, uint64_t log_incompat);

#endif /* _ADVFS5_HDR_H */
