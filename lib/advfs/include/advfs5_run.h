/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_run.h -- the log of version 5: what may be written when
 *
 * Keeps the numbers of a log that is in use: which segments are durable, where
 * the next one goes, where the tail is. The caller writes, says what has
 * arrived, and asks before each step that has to wait for another. It holds
 * one lock around all of these functions, they do not sleep.
 */

#ifndef _ADVFS5_RUN_H
#define _ADVFS5_RUN_H

#include "advfs/advfs_compat.h"
#include "advfs5_log.h"

/* A segment from the tail on */
struct advfs5_run_seg {
	uint64_t	last_txn;
	uint64_t	durable_seq;	/* that it tells */
	uint32_t	pos;
	uint32_t	pages;
	bool		done;
};

struct advfs5_run {
	struct advfs5_log_geo geo;
	uint64_t	epoch;
	uint64_t	generation;	/* of the anchors */
	uint64_t	next_seq;
	uint64_t	tail_seq;
	uint64_t	durable_seq;	/* all segments up to it are durable */
	uint64_t	durable_txn;	/* the last one in them */
	uint64_t	known_seq;	/* a durable segment, or the anchors,
					 * tell that all up to it were
					 * durable. Not above durable_seq. */
	uint32_t	head;		/* page for the next segment */
	uint32_t	used;		/* pages from the tail to it */
	uint32_t	prev_crc;
	struct advfs5_run_seg *seg;	/* number n is at n % max_live */
	uint32_t	max_live;
};

/*
 * A new epoch. Its first segment has number seq and is at pos. It holds no
 * records. After it is durable, both anchors are written with
 * advfs5_run_anchor(), and only then may another segment be written.
 *
 * seg has room for max_live segments, a power of 2 that is above max_flight. If
 * more would be needed, the log counts as full.
 */
void advfs5_run_start(struct advfs5_run *r, const struct advfs5_log_geo *g,
    uint64_t epoch, uint64_t generation, uint64_t seq, uint32_t pos,
    struct advfs5_run_seg *seg, uint32_t max_live);

/* ------------------------------------------------------------------ */
/* Segments                                                           */
/* ------------------------------------------------------------------ */

/*
 * May a batch be opened? Only with room for the largest segment. Without a
 * batch every block can go to its place, so the tail can always move until
 * there is room. A block that an open batch has changed could hold the tail
 * forever.
 */
bool advfs5_run_room(const struct advfs5_run *r);

/* So much of the ring, or of the numbers of segments, is in use that the tail
 * should move, before somebody has to wait for that. */
bool advfs5_run_half_full(const struct advfs5_run *r);

/* May a segment be written, or are too many under way? */
bool advfs5_run_may_write(const struct advfs5_run *r);

/*
 * The next segment: sets seq, pos, durable_seq and prev_crc of s, for
 * advfs5_log_finish(). After that, and before the write,
 * advfs5_run_add().
 */
void advfs5_run_next(const struct advfs5_run *r, struct advfs5_log_seg *s);
void advfs5_run_add(struct advfs5_run *r, const struct advfs5_log_seg *s);

/* All of segment seq is durable. True if durable_seq has changed. */
bool advfs5_run_done(struct advfs5_run *r, uint64_t seq);

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

/*
 * May a block go to its place? last is the segment with its last change. It is
 * not enough that this one is durable. If it is damaged later and nothing knows
 * that it was durable, the log ends in front of it, and the block would be
 * newer than all others.
 */
bool advfs5_run_may_place(const struct advfs5_run *r, uint64_t last);

/*
 * May a freed block have file data? It was freed in segment freed, and last is
 * the last segment with a record of it, 0 if there is none. The caller also
 * waits for writes of the old contents.
 */
bool advfs5_run_may_reuse(const struct advfs5_run *r, uint64_t freed,
    uint64_t last);

/* ------------------------------------------------------------------ */
/* Anchors                                                            */
/* ------------------------------------------------------------------ */

/*
 * The anchors for a new tail. need is the oldest segment with a change that is
 * not in its place, and flushed, or 0. The tail is never behind the newest
 * durable segment. The caller writes both, each one durable before the next
 * step, and then calls advfs5_run_anchor_done(). Until then it does not ask for
 * another one, but segments can be added and arrive.
 */
void advfs5_run_anchor(struct advfs5_run *r, uint64_t need, bool clean,
    struct advfs5_log_anchor *a);
void advfs5_run_anchor_done(struct advfs5_run *r,
    const struct advfs5_log_anchor *a);

/*
 * The anchors that a mount writes, on a device that can be written. Returns
 * which one is first, 0 or 1.
 *
 * The replay in memory was without an error. Then the caller flushes the device
 * of the log: after a reset that has kept the drive running, the segments that
 * were read can be only in its cache, and these anchors say that they are
 * durable. After the anchors the blocks go to their place.
 *
 * There are two reasons for the anchors. The blocks must not become newer than
 * the log if the last segment is damaged before the next try. And if the anchors
 * differ, the older one can lead to a part of the ring where the new epoch
 * begins.
 */
int advfs5_run_recover(const struct advfs5_log_scan *scan,
    struct advfs5_log_anchor *a);

/* The new epoch, when the blocks are in their place and all volumes flushed */
void advfs5_run_after(struct advfs5_run *r, const struct advfs5_log_geo *g,
    const struct advfs5_log_scan *scan, const struct advfs5_log_anchor *a,
    struct advfs5_run_seg *seg, uint32_t max_live);

#endif /* _ADVFS5_RUN_H */
