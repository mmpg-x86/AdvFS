/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_jrnl.h -- the log of a file system of version 5
 *
 * advfs5_log.h finds and replays it, this gives it the volumes and the memory.
 * Only advfs5_jrnl_write() and the functions with advfs5_change_t change
 * something.
 */

#ifndef _ADVFS5_JRNL_H_
#define _ADVFS5_JRNL_H_

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "advfs5_log.h"
#include "advfs5_run.h"
#include "advfs5_vol.h"

/* A log with such a number of a segment or an epoch is not made again */
#define ADVFS5_JRNL_MAX		(1ULL << 62)

/* A block that the replay has put together */
typedef struct advfs5_jblk {
	struct advfs5_jblk *next;
	uint32_t	 vd;
	uint64_t	 blk;
	struct advfs5_log_blk b;	/* base is 0 if nothing is known */
} advfs5_jblk_t;

typedef struct advfs5_jrnl {
	const advfs5_dev_t *vol[ADVFS5_MAX_VD + 1];	/* by number */
	struct advfs5_log_geo geo;
	struct advfs5_log_io io;
	struct advfs5_log_scan scan;
	enum advfs5_log_state state;	/* of the scan */
	enum advfs5_log_state replay;	/* only if the scan is good */
	advfs5_jblk_t	**hash;
	uint64_t	 nblk;		/* that a replay would write */
	bool		 nomem;		/* so replay is ADVFS5_LOG_CALLER */
	uint32_t	 bad_vd;	/* that, because of this block */
	uint64_t	 bad_blk;
	bool		 missing;	/* a volume that has some of them */
	/* With cut_log of volume 1, if the scan was bad for this reason.  Then
	 * state is ADVFS5_LOG_OK, and only what comes before was replayed. */
	enum advfs5_log_state cut;
	uint64_t	 top;		/* no segment had a higher number */
	uint64_t	 top_epoch;
	uint32_t	*bad;		/* pages of the ring that cannot be
					 * read */
	uint32_t	 nbad;
	uint32_t	 behind;	/* segments of the newest epoch of which
					 * the first page is good, and that are
					 * not replayed */
	uint64_t	 nkept;		/* blocks that are newer on the disk */
	uint64_t	 nother;	/* the same, but with another owner or
					 * an impossible number, so they are
					 * replaced */
	/* Only between advfs5_jrnl_begin() and advfs5_jrnl_end() */
	struct advfs5_run run;
	struct advfs5_run_seg seg[2U * ADVFS5_LOG_MAX_FLIGHT];
} advfs5_jrnl_t;

/* The new contents of a block of metadata, with its header */
typedef struct advfs5_change {
	uint32_t	 vd;
	uint64_t	 blk;
	uint8_t		*data;
} advfs5_change_t;

/*
 * Read the log on volume 1, which is one of the nvol at vol, and replay it in
 * memory.  They stay open as long as *j is used.  state and replay say how that
 * went.  Returns ADVFS_E_NOENT if there is no volume 1, ADVFS_E_CORRUPT if two
 * volumes do not belong together, and then *j cannot be used.
 */
int advfs5_jrnl_load(advfs5_jrnl_t *j, const advfs5_dev_t *vol, uint32_t nvol);
void advfs5_jrnl_free(advfs5_jrnl_t *j);

/* The block as the replay has made it, or NULL if it did not change, or the log
 * is bad.  Its header and checksum are not up to date: that takes b.last. */
const advfs5_jblk_t *advfs5_jrnl_find(const advfs5_jrnl_t *j, uint32_t vd,
    uint64_t blk);

/* Call fn for each block that the log has */
void advfs5_jrnl_each(const advfs5_jrnl_t *j, void (*fn)(uint32_t vd,
    uint64_t blk, void *arg), void *arg);

/*
 * Whether all is in place, so that nothing has to be written.  False too if a
 * block cannot be read.
 */
bool advfs5_jrnl_clean(const advfs5_jrnl_t *j);

/* The newest number that one of the blocks in the log has on the disk now.  If
 * the log is clean, that can be no newer one than the log has.  Before a replay
 * it says nothing: a block that was a part of a file can have anything there. */
uint64_t advfs5_jrnl_newest(const advfs5_jrnl_t *j);

/*
 * NULL, or why the log cannot be replayed to the disk, also if the replay in
 * memory was good.
 */
const char *advfs5_jrnl_refuse(const advfs5_jrnl_t *j);

/*
 * The same, if the headers for which advfs5_vol_lost() is true are written
 * again before that.  Marks of the filesystem count only on volume 1, so this
 * has to be asked before the header of any volume is written.
 */
const char *advfs5_jrnl_refuse_lost(const advfs5_jrnl_t *j);

/*
 * Write the blocks, and leave the log as an unmount does.  Only if the function
 * above has nothing against it, and with volumes that were opened to write.  If
 * it is interrupted at any point, another run does the rest.  *j is old then.
 * Returns ADVFS_E_IO or ADVFS_E_NOMEM if it failed.
 */
int advfs5_jrnl_write(advfs5_jrnl_t *j);

/*
 * Change blocks through the log.  It has to be clean, and *j as it was loaded.
 * All changes of one commit are there after a power cut, or none of them.  A
 * commit takes up to advfs5_jrnl_room() blocks, each only once, and sets the
 * number and the checksum in their headers.  It returns when they are in their
 * place.  After the end the log is as an unmount leaves it.
 *
 * If the log was cut, a block that is newer on the disk than the replay makes it,
 * and has the same owner and kind, is not one of the replay: it was written from
 * a segment that is lost, and is the best that there is.  The start puts the others in their place, and a commit
 * does it without the log.  Until the end has made a new log, no mount accepts
 * the old one, so an interrupted repair starts again.  Before the end the caller
 * raises top to the newest number in any block of metadata, as the ring does not
 * always tell it.
 *
 * After an error, nothing more can be written with *j, and the log has to be
 * replayed.  ADVFS_E_CORRUPT means that a block cannot hold metadata, or
 * that the header in data has another address.
 */
int advfs5_jrnl_begin(advfs5_jrnl_t *j);
uint32_t advfs5_jrnl_room(const advfs5_jrnl_t *j);
int advfs5_jrnl_commit(advfs5_jrnl_t *j, const advfs5_change_t *c, uint32_t n);
int advfs5_jrnl_end(advfs5_jrnl_t *j);

/* The format allows 1 GiB, but a mount after a crash needs up to 8 times as much
 * memory as the log has */
#define ADVFS5_JRNL_NEW_MAX	(256U << 20)

/* The smallest log that mkfs_advfs makes with blocks of this size, and the usual one
 * for a volume of so many bytes */
uint64_t advfs5_jrnl_min(uint32_t blk_size);
uint64_t advfs5_jrnl_size(uint64_t bytes, uint32_t blk_size);

/* Write zeros to the whole place of the log.  On storage that allocates space with
 * the first write, a log that is full of holes could find none later. */
int advfs5_jrnl_fill(const advfs5_dev_t *v);

/*
 * Make an empty log where v->h says, which needs not be on the disk yet.  What
 * is in the place does not matter if the UUID of the metadata is a new one.
 * ADVFS_E_SIZE_OVERFLOW if there can be no log of this size.
 */
int advfs5_jrnl_format(const advfs5_dev_t *v);

/* The anchors, and with segs one line for each segment */
void advfs5_jrnl_print(advfs5_jrnl_t *j, bool segs, FILE *out);

/*
 * Whether each block of the replay has a header that fits to its place.  Prints
 * those that have none, and with all one line for each block.
 */
bool advfs5_jrnl_blocks(const advfs5_jrnl_t *j, bool all, FILE *out);

/* If the log was cut: why, the pages that cannot be read, and what is lost */
void advfs5_jrnl_lost(const advfs5_jrnl_t *j, FILE *out);

/* What is wrong with the log, or how much there is to replay */
void advfs5_jrnl_result(const advfs5_jrnl_t *j, FILE *out);

#endif /* _ADVFS5_JRNL_H_ */
