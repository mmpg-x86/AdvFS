/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * mkfs.h -- what the parts of mkfs_advfs know of each other
 */

#ifndef _MKFS_H_
#define _MKFS_H_

#include <stdbool.h>
#include <stdint.h>

/* A volume of version 5 that is to be made */
struct v5 {
	const char	*path;
	const char	*fileset;	/* names, shorter than 64 bytes; */
	const char	*name;		/* this one can be empty */
	uint64_t	 size;		/* bytes */
	uint64_t	 log_size;	/* bytes, 0: by the size */
	uint32_t	 blk_size;
	uint32_t	 sector;	/* of the device, 0: not known */
	bool		 keep;		/* do not discard the device */
	bool		 sparse;	/* do not write the whole log */
	/* From v5_plan(), in blocks */
	uint64_t	 nblk;
	uint32_t	 align;		/* bytes */
	uint32_t	 levels;	/* of the summary */
	uint64_t	 level[5];	/* blocks in each */
	uint64_t	 bitmap_cnt;
	uint64_t	 cells, filesets, files, root, summary, bitmap;
	uint64_t	 used;		/* all blocks in front of this one */
	uint64_t	 log, log_cnt;
	uint64_t	 meta_copy, far_copy;
};

/* Find a place for everything.  False, with a message, if there is none. */
bool v5_plan(struct v5 *m);

/*
 * Write the volume to fd, check it, and make it valid with the header.  0, or
 * -1 with a message, and then the header may have to be cleared.
 */
int v5_make(const struct v5 *m, int fd);

/* Random bytes.  False with a message if there are none. */
bool make_random(void *buf, uint32_t len);

#endif /* _MKFS_H_ */
