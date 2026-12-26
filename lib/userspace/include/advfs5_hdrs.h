/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_hdrs.h -- the header of a volume of version 5 and its copies
 *
 * Only reads.
 */

#ifndef _ADVFS5_HDRS_H_
#define _ADVFS5_HDRS_H_

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "advfs5_blk.h"
#include "advfs5_hdr.h"

enum {
	ADVFS5_COPY_MAIN,
	ADVFS5_COPY_NEAR,
	ADVFS5_COPY_FAR,
	ADVFS5_COPIES
};

/* One place that can have the header */
typedef struct advfs5_copy {
	uint64_t	 pos;		/* in bytes, 0: there is none */
	int		 err;		/* errno, if it could not be read */
	enum advfs5_hdr_state state;
	bool		 other;		/* good, but of another file system */
	bool		 conflict;	/* good, and contradicts the one that
					 * counts: no power cut leaves that */
	/* The first block of the metadata that it leads to, and the copy of
	 * that block, if state is OK */
	struct {
		int	 err;		/* errno, if it could not be read */
		enum advfs5_blk_state state;
	}		 meta[2];
	advfs5_hdr_t	 h;		/* only of use if state is OK */
} advfs5_copy_t;

typedef struct advfs5_hdrs {
	advfs5_copy_t	 copy[ADVFS5_COPIES];
	int		 best;		/* the one that counts, or -1 */
	bool		 lost;		/* the main one is not good, so that is
					 * a copy */
	bool		 conflict;	/* one of them contradicts it */
	bool		 unsure;	/* that is a copy, and its metadata is
					 * damaged or not its own: good enough
					 * to look at, but not for a repair */
	uint64_t	 size;		/* of the device */
	bool		 cut;		/* the volume is larger than that */
} advfs5_hdrs_t;

/*
 * Read the header and both copies of the open device or image fd, which has
 * size bytes.  If the header is good it counts, or a copy that is newer by one
 * generation: then a change of it was interrupted.  Else it is the newest copy
 * that leads to metadata of its own: the first block of it or the copy of that
 * one.  If the first two places are damaged, the far copy is looked for in the
 * last whole 64 KiB.  True if there is a good one.
 */
bool advfs5_hdrs_read(int fd, uint64_t size, advfs5_hdrs_t *hs);

/*
 * Look at the start of each 64 KiB from byte from on, for a volume whose copies
 * are all lost.  True: *c is the first good one, and the next search starts
 * behind it.  Places that cannot be read are added to *nerr.
 */
bool advfs5_hdrs_search(int fd, uint64_t size, uint64_t from,
    advfs5_copy_t *c, uint64_t *nerr);

/* Whether the copy in place n is equal to the one that counts */
bool advfs5_hdrs_equal(const advfs5_hdrs_t *hs, int n);

/* Whether each place that should have the header has a copy equal to it */
bool advfs5_hdrs_same(const advfs5_hdrs_t *hs);

/*
 * Whether a conflict has a clear answer: two places are equal, and the third
 * one is not newer.  A drive that lost some writes can leave that.
 */
bool advfs5_hdrs_clear(const advfs5_hdrs_t *hs);

/* Whether a volume has version 5 */
enum advfs5_kind {
	ADVFS5_KIND_NO,		/* an older one, or nothing of ours */
	ADVFS5_KIND_YES,
	ADVFS5_KIND_UNSURE	/* it can be an older one: only to read */
};

/*
 * Look at the first magic numbers of the header and of its copies, of a volume
 * that can be damaged.  A superblock of version 4 with a right checksum counts:
 * that is so until the last step of a change to version 5, and mkfs_advfs can
 * have written it later.  Without one, each copy of a version 5 header and each
 * place that cannot be read is a doubt.  The mark of a change that was not
 * finished is no proof of version 4, as the copies lose it after the last step.
 */
enum advfs5_kind advfs5_hdrs_kind(int fd, uint64_t size);

/*
 * Whether any 64 KiB of the device begin with a header of version 5, a damaged
 * one too, or cannot be read.  That is for a volume whose kind is
 * ADVFS5_KIND_NO without a good superblock, before something is written: the far
 * copy is not at the end after the device has grown.  Slow on a large one.  True:
 * *c is the place.
 */
bool advfs5_hdrs_any(int fd, uint64_t size, advfs5_copy_t *c);

/* One line for each place, and what is wrong with it */
void advfs5_hdrs_print(const advfs5_hdrs_t *hs, FILE *out);

/*
 * What these tools can do with the volume, see advfs5_hdr_access().  They know
 * the index of folders, which the module does not keep up yet.
 */
enum advfs5_access advfs5_hdrs_access(const advfs5_hdr_t *h, bool replay);

#endif /* _ADVFS5_HDRS_H_ */
