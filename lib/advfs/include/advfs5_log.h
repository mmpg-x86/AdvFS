/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_log.h -- the log of version 5: make segments, find and replay them
 *
 * For the kernel, the tools and the simulator in tests/log5sim. The structures
 * on disk are in ods5_log.h. This code allocates nothing and does no I/O, the
 * caller has functions for that. When a segment may be written, and what has to
 * be durable before, is up to the caller too.
 */

#ifndef _ADVFS5_LOG_H
#define _ADVFS5_LOG_H

#include "advfs/advfs_compat.h"
#include "advfs/ods5_log.h"

/* What is wrong with a log */
enum advfs5_log_state {
	ADVFS5_LOG_OK = 0,
	ADVFS5_LOG_IO,		/* it could not be read, or not twice */
	ADVFS5_LOG_ANCHOR,	/* no anchor is valid */
	ADVFS5_LOG_NEWER,	/* something that this code does not know */
	ADVFS5_LOG_TAIL,	/* no segment where the anchor says */
	ADVFS5_LOG_GAP,		/* a segment that was durable is missing */
	ADVFS5_LOG_RECORD,	/* a record makes no sense */
	ADVFS5_LOG_BASE,	/* the whole block for a piece is missing */
	ADVFS5_LOG_CALLER,	/* a function of the caller failed */
	ADVFS5_LOG_STATES
};

/* A few words for a message, never NULL */
const char *advfs5_log_strstate(enum advfs5_log_state state);

/*
 * Pages have ADVFS5_LOG_PGSZ bytes. The first three are known from the header
 * of the volume, the others from the anchors.
 */
struct advfs5_log_geo {
	uint8_t		uuid[16];
	uint32_t	ring;		/* pages */
	uint32_t	unit;		/* pages in an alignment unit */
	uint32_t	max_seg;	/* pages of the largest segment */
	uint32_t	max_flight;	/* segments written at a time */
};

bool advfs5_log_geo_valid(const struct advfs5_log_geo *g);

/* Bytes from the start of the log to a page of the ring, and to anchor A or B */
uint64_t advfs5_log_ring_off(const struct advfs5_log_geo *g, uint32_t pos);
uint64_t advfs5_log_anchor_off(const struct advfs5_log_geo *g, int which);

/* ------------------------------------------------------------------ */
/* Anchors                                                            */
/* ------------------------------------------------------------------ */

struct advfs5_log_anchor {
	uint64_t	generation;
	uint64_t	epoch;
	uint64_t	tail_seq;
	uint64_t	durable_seq;
	uint32_t	tail_pos;
	bool		clean;
};

/* Fill a sector of 512 bytes, for A (0) or B (1) */
void advfs5_log_anchor_fill(void *sector, const struct advfs5_log_geo *g,
    int which, const struct advfs5_log_anchor *a);

/* ADVFS5_LOG_OK, _ANCHOR or _NEWER. Sets max_seg and max_flight. */
enum advfs5_log_state advfs5_log_anchor_check(const void *sector,
    struct advfs5_log_geo *g, int which, struct advfs5_log_anchor *a);

/* ------------------------------------------------------------------ */
/* Making a segment                                                   */
/* ------------------------------------------------------------------ */

struct advfs5_log_seg {
	uint64_t	seq;
	uint64_t	durable_seq;	/* all up to this one were durable */
	uint64_t	first_txn;
	uint64_t	last_txn;
	uint64_t	stream_len;
	uint32_t	pos;		/* first page in the ring */
	uint32_t	pages;
	uint32_t	recs;
	uint32_t	prev_crc;	/* crc of the segment before it, 0 in
					 * the first one of an epoch */
	uint32_t	crc;		/* of the last page */
};

/* A segment that is being filled, in pages that need not be next to another */
struct advfs5_log_build {
	uint8_t		**page;
	uint32_t	max;		/* how many there are */
	uint32_t	recs;
	uint64_t	len;		/* of the stream */
};

/* Pages for a stream of this length, a multiple of the alignment unit */
uint32_t advfs5_log_pages(const struct advfs5_log_geo *g, uint64_t stream_len);

void advfs5_log_begin(struct advfs5_log_build *b, uint8_t **page, uint32_t max);

/*
 * Add a record: a whole block of size bytes, or len bytes at off in it. base is
 * the number of the segment with the whole block. len and off are multiples
 * of 8. False if there is no room, or there cannot be such a record. Then nothing
 * was added.
 */
bool advfs5_log_add_whole(struct advfs5_log_build *b, uint32_t vd, uint64_t blk,
    const void *data, uint32_t size);
bool advfs5_log_add_piece(struct advfs5_log_build *b, uint32_t vd, uint64_t blk,
    uint64_t base, uint32_t off, const void *data, uint32_t len);

/* Bytes in the stream for such records */
uint32_t advfs5_log_whole_len(uint32_t size);
uint32_t advfs5_log_piece_len(uint32_t len);

/*
 * Finish the pages. s has seq, durable_seq, the transactions, pos and prev_crc,
 * and gets the rest. False if there are not enough pages for it.
 */
bool advfs5_log_finish(struct advfs5_log_build *b,
    const struct advfs5_log_geo *g, uint64_t epoch, struct advfs5_log_seg *s);

/* ------------------------------------------------------------------ */
/* Reading                                                            */
/* ------------------------------------------------------------------ */

struct advfs5_log_io {
	/* len bytes, whole pages, from off, which counts from the start of the
	 * log. 0 if they are there, and ADVFS5_LOG_MEDIUM only if the device
	 * says that it cannot read them any more. That can come from a torn
	 * write, so the log can end there. Everything else is an error of the
	 * caller, below 0, which says nothing about the log. */
	int		(*read)(void *ctx, uint64_t off, void *buf, size_t len);
	void		*ctx;
	uint8_t		*buf;
	uint32_t	buf_pages;	/* in buf, 1 or more */

	/* The pages of the ring that are in buf. n is 0 at first, and again if
	 * the log was written. */
	uint32_t	at, n;

	uint32_t	bad_page;	/* the last one of the ring that could
					 * not be read, set by the scan and the
					 * replay */
	int		error;		/* the first one of the caller, or 0.
					 * With one, both end with
					 * ADVFS5_LOG_IO. */
};

#define ADVFS5_LOG_MEDIUM	1
#define ADVFS5_LOG_NO_PAGE	0xFFFFFFFFU

/*
 * The segment at pos. ADVFS5_LOG_TAIL if there is none, or not all of it, or it
 * is of another epoch.
 */
enum advfs5_log_state advfs5_log_segment(struct advfs5_log_io *io,
    const struct advfs5_log_geo *g, uint64_t epoch, uint32_t pos,
    struct advfs5_log_seg *s);

struct advfs5_log_scan {
	struct advfs5_log_anchor anchor;	/* the one that counts */
	int		best;		/* it is A (0) or B (1) */
	bool		valid[2];
	bool		same;		/* both are valid and equal */
	struct advfs5_log_seg last;	/* the newest segment */
	uint32_t	used;		/* pages from the tail to its end */
	uint32_t	bad_page;	/* the log ends there, or cannot be used,
					 * as this page of the ring cannot be
					 * read. ADVFS5_LOG_NO_PAGE if there is
					 * none. */
};

/*
 * Which segments count? Only reads. With ADVFS5_LOG_GAP, last is the one before
 * the one that is missing.
 */
enum advfs5_log_state advfs5_log_scan(struct advfs5_log_io *io,
    struct advfs5_log_geo *g, struct advfs5_log_scan *scan);

/* A block during the replay */
struct advfs5_log_blk {
	uint8_t		*data;
	uint64_t	base;		/* segment with the whole block, 0 if
					 * there was none so far */
	uint64_t	last;		/* newest segment with a change of it */
};

/*
 * The block for a record, NULL if there cannot be such a block or there is no
 * memory. A new one has 0 in base and last. The result is used until the next
 * call.
 */
typedef struct advfs5_log_blk *advfs5_log_get_t(void *ctx, uint32_t vd,
    uint64_t blk);

/*
 * Bring the blocks of blk_size bytes up to date, in memory. This finds damage
 * that the scan did not see, so it comes before anything is written, also the
 * anchors. If it succeeds, the caller sets last in all blocks with a base and
 * writes them. Otherwise nothing may be written.
 */
enum advfs5_log_state advfs5_log_replay(struct advfs5_log_io *io,
    const struct advfs5_log_geo *g, const struct advfs5_log_scan *scan,
    uint32_t blk_size, advfs5_log_get_t *get, void *ctx);

#endif /* _ADVFS5_LOG_H */
