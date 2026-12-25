/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * log5.h -- a first model of the log of version 5, see README.md
 */
#ifndef LOG5_H
#define LOG5_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "advfs5_blk.h"
#include "advfs5_log.h"
#include "advfs5_run.h"

#define PG		ADVFS5_LOG_PGSZ
#define BLKSZ		4096		/* of a block of metadata */
#define BLK_HDR		((unsigned int)sizeof(advfs5_blk_t))
#define GRAIN		8		/* changes are noted in this unit */
#define NBLK		48		/* blocks of the volume */
#define MAX_RING	1024		/* pages */
#define MAX_LIVE	2048		/* segments in the ring, a power of 2 */

/* ---- the device, in sim.c. Writes can be under way at the same time. ---- */

#define IO_FUA		1
#define IO_PREFLUSH	2

int io_write(uint64_t off, const void *buf, size_t len, int flags);
bool io_done(int id);
void io_wait(int id);
void io_flush(void);
int io_read(uint64_t off, void *buf, size_t len);	/* or -EIO */

/* ---- the log ---- */

/* The log is at the start of the device, and the blocks are after it */
#define BLK_OFF(g, b)	((2ULL * (g)->unit + (g)->ring) * PG + \
			    (uint64_t)(b) * BLKSZ)

struct segment {
	struct advfs5_log_seg s;
	int io[2];			/* -1: it has arrived */
	/* What becomes true when it is durable */
	uint64_t whole, freed;		/* bitmaps of blocks */
};

struct block {
	uint8_t mem[BLKSZ];
	bool meta;
	/* In the open batch */
	bool open, whole, freed;
	uint64_t changed[BLKSZ / GRAIN / 64];
	uint64_t base;		/* segment with the whole block, for pieces. 0:
				 * the next change needs the whole block */
	uint64_t last;		/* last segment with a record of it */
	uint64_t pin;		/* the log is needed from this segment on, 0:
				 * the block is in its place */
	uint64_t free_seq;	/* it was freed in this segment */
	int placing;		/* 0: no, 1: the write is under way, 2: done,
				 * but not flushed */
	int place_io;
	uint64_t place_seq;	/* with the changes up to this segment */
};

struct log5 {
	struct advfs5_run r;
	struct advfs5_run_seg seg[MAX_LIVE];
	struct segment live[MAX_LIVE];	/* the one with number n is at n %
					 * MAX_LIVE */
	struct block blk[NBLK];
	bool open;
	uint64_t open_first, open_last;	/* transactions */
	bool data_written;		/* and not flushed */
};

/* What a look at the log says */
struct log5_scan {
	struct advfs5_log_scan scan;
	int nseg;
	struct advfs5_log_seg seg[MAX_LIVE];
};

extern struct log5_scan log5_mounted;	/* what the last mount has found */
extern int verbose;
extern uint32_t max_live;		/* segments, a power of 2 */
void trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void log5_format(const struct advfs5_log_geo *g);
int log5_scan(const struct advfs5_log_geo *g, struct log5_scan *s);
int log5_mount(struct log5 *l, const struct advfs5_log_geo *g, uint64_t *last_txn);
void log5_unmount(struct log5 *l);

void log5_begin(struct log5 *l, uint64_t txn, int nblk);
void log5_change(struct log5 *l, int b, unsigned int off, const void *p,
    unsigned int len);
void log5_new(struct log5 *l, int b);
void log5_free(struct log5 *l, int b);
void log5_data(struct log5 *l, int b, const void *p);
bool log5_free_for_data(const struct log5 *l, int b);

void log5_commit(struct log5 *l);	/* write the open batch */
void log5_sync(struct log5 *l);
void log5_poll(struct log5 *l);
void log5_place(struct log5 *l, int b);	/* if that is allowed now */
void log5_move_tail(struct log5 *l);
bool log5_is_known(const struct advfs5_log_geo *g, uint64_t epoch, uint64_t seq);

#endif
