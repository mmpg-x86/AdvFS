/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * log5.h -- between the simulator and what it runs, see README.md
 *
 * That is the model in log5.c, or the log of the module with module5.c.
 */
#ifndef LOG5_H
#define LOG5_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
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

#define CHECK(x)							\
	do {								\
		if (!(x)) {						\
			printf("CHECK %s:%d: %s\n", __FILE__, __LINE__, #x); \
			fflush(stdout);					\
			abort();					\
		}							\
	} while (0)

/* ---- the device, in sim.c. Writes can be under way at the same time. ---- */

#define IO_FUA		1
#define IO_PREFLUSH	2

int io_write(uint64_t off, const void *buf, size_t len, int flags);
int io_write_count(void);
bool io_done(int id);
bool io_durable(int id);
bool io_all_placed(void);		/* no block is only in a cache */
void io_wait(int id);
void io_flush(int vd);		/* the cache of one volume */
bool io_progress(void);		/* a write arrives, false if there is none */
int io_read(uint64_t off, void *buf, size_t len);	/* or -EIO */
/* Until the next call, reads find this there. NULL: what was written. */
void io_overlay(uint64_t off, const void *buf, size_t len);

/* The blocks from this one on are on volume 2. NBLK: there is only volume 1. */
extern int split;
#define BLK_VD(b)	((b) < split ? 1 : 2)

uint32_t rnd(uint32_t n);
void sim_crashed(void) __attribute__((noreturn));
void sim_empty_txn(void);

/* ---- the log on the device, in disk.c ---- */

/* The log is at the start of the device, and the blocks are after it */
#define BLK_OFF(g, b)	((2ULL * (g)->unit + (g)->ring) * PG + \
			    (uint64_t)(b) * BLKSZ)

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

struct advfs5_log_io *log_io(void);
void log5_format(const struct advfs5_log_geo *g);
int log5_scan(const struct advfs5_log_geo *g, struct log5_scan *s);
/* Reads find a log that somebody else has written since, until io_overlay(0, NULL, 0) */
void log5_alter(const struct advfs5_log_geo *g);
bool log5_is_known(const struct advfs5_log_geo *g, uint64_t epoch, uint64_t seq);

/* ---- what runs, in log5.c or module5.c ---- */

struct log5;
extern struct log5 *const log5_main, *const log5_other;

/* A crash: returns only to the stack of the simulator */
void log5_abandon(void);

/* The model has no read-only mounts and gets the same histories as always, so
 * that its seeds stay as they are */
extern const bool log5_is_module;
int log5_mount(struct log5 *l, const struct advfs5_log_geo *g, bool read_only,
    uint64_t *last_txn);
/* A block as programs see it */
void log5_read(struct log5 *l, int b, void *buf);
void log5_unmount(struct log5 *l);
/* What the simulator knows about a block, after a mount */
void log5_set_block(struct log5 *l, int b, bool used, bool meta);
/* A write has failed, so there are no more transactions */
bool log5_has_failed(const struct log5 *l);
uint64_t log5_next_seq(const struct log5 *l);
uint64_t log5_durable_txn(const struct log5 *l);

/* A transaction. It is in the log after log5_end(). */
void log5_begin(struct log5 *l, uint64_t txn, int nblk);
void log5_end(struct log5 *l);
void log5_change(struct log5 *l, int b, unsigned int off, const void *p,
    unsigned int len);
void log5_new(struct log5 *l, int b);
void log5_free(struct log5 *l, int b);
void log5_data(struct log5 *l, int b, const void *p);
bool log5_free_for_data(const struct log5 *l, int b);
bool log5_free_for_meta(const struct log5 *l, int b);

void log5_commit(struct log5 *l);	/* write the open batch */
void log5_sync(struct log5 *l);
void log5_poll(struct log5 *l);
void log5_place(struct log5 *l, int b);	/* if that is allowed now */
void log5_move_tail(struct log5 *l);

#endif
