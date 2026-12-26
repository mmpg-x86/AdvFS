/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_log5.h -- the log of version 5 in the kernel, see advfs_log5.c
 */
#ifndef _ADVFS_LOG5_H
#define _ADVFS_LOG5_H

#include <linux/buffer_head.h>

#include "advfs5_blk.h"
#include "advfs5_log.h"
#include "advfs5_run.h"

struct advfs_log5_blk;

/*
 * Commit, force and reclaim sleep, wait for I/O, and take tail_lock, lock and
 * the lock of a buffer, in this order. So their caller must not hold a buffer
 * lock, and no lock that is taken under one of these or in the end of a write.
 * That includes bdev_sem and the locks of the allocator, which gets blocks back
 * under tail_lock.
 *
 * The buffer of a block that is in the log has a checksum that is only right
 * once the block goes to its place. Whoever checks blocks must do that when they
 * are read from the disk, and not each time that a buffer is used.
 */

/* The contents of the buffer were checked. The log sets it for what it puts there
 * itself, which has no right checksum yet. */
#define BH_advfs_checked	(BH_PrivateStart + 1)
BUFFER_FNS(advfs_checked, advfs_checked)

/* As !memcmp() for whole numbers of 64 bits, without a branch for each of them. Most
 * of a large block is as it was. */
static inline bool advfs_log5_same(const void *a, const void *b, size_t len)
{
	const uint64_t *x = a, *y = b;
	size_t i, n = len / 8;

	for (i = 0; i + 8 <= n; i += 8)
		if ((x[i] ^ y[i]) | (x[i + 1] ^ y[i + 1]) |
		    (x[i + 2] ^ y[i + 2]) | (x[i + 3] ^ y[i + 3]) |
		    (x[i + 4] ^ y[i + 4]) | (x[i + 5] ^ y[i + 5]) |
		    (x[i + 6] ^ y[i + 6]) | (x[i + 7] ^ y[i + 7]))
			return false;
	for (; i < n; i++)
		if (x[i] != y[i])
			return false;
	return true;
}

/* A segment that is under way */
struct advfs_log5_seg {
	struct advfs_log5	*log;
	atomic_t		bios;		/* and one while they are sent */
	bool			done;
	uint8_t			**page;
	uint32_t		pages;
	struct advfs_log5_blk	**blk;		/* whole ones and freed ones */
	uint32_t		nr_blk;
};

/* What the log on the device was when this mount has seen or written it last. Kept
 * while nothing is written. */
struct advfs_log5_mark {
	uint64_t	generation, epoch;	/* of the anchors */
	uint64_t	tried;			/* to write this generation */
	uint64_t	seq, txn;		/* of the last segment */
	uint32_t	crc;
};

struct advfs_log5 {
	struct advfs_sb_info	*sbi;
	uint32_t		blk_size;
	struct advfs_volume	*vol;		/* that has it */
	uint64_t		start, end;	/* there, in bytes */
	struct advfs5_log_geo	geo;

	/* For everything below. Can be held during a wait for a write, but
	 * end_io functions do not take it. */
	struct mutex		lock;
	struct advfs5_run	run;
	struct advfs5_run_seg	*live;
	struct advfs_log5_seg	seg[ADVFS5_LOG_MAX_FLIGHT];

	/* Freed blocks can be used again. Under tail_lock. */
	void			(*give)(struct advfs_log5 *l, uint32_t vd,
				    uint64_t blk, uint32_t count);

	/* The open batch */
	bool			open;
	uint64_t		first_txn, last_txn;
	uint64_t		next_txn;
	uint64_t		batch_len;	/* most that it can have */
	uint32_t		nr_batch;
	struct list_head	batch;		/* blocks */
	struct delayed_work	batch_work;

	struct list_head	pinned;		/* blocks that are not in their
						 * place, by their pin */
	struct list_head	placing;	/* the same, being written */
	uint32_t		nr_placed;	/* in that list */
	struct list_head	freed;		/* advfs_log5_run, by seq */

	/* Only one thread moves the tail. Taken before lock. */
	struct mutex		tail_lock;
	struct delayed_work	tail_work;
	atomic_t		nr_placing;

	wait_queue_head_t	wait;		/* for writes */
	bool			io_error;	/* a write has failed */
	bool			failed;		/* nothing more is written */
	bool			read_only;	/* the blocks of the log are
						 * only in memory */
	bool			quiet;		/* see advfs_log5_quiet() */
	struct advfs_log5_mark	mark;		/* with one of these two */
};

/* A part of a block, in whole numbers of 64 bits */
struct advfs_log5_part {
	const struct buffer_head *bh;
	uint32_t		off, len;
};

/* A block that a transaction has changed */
struct advfs_log5_change {
	struct buffer_head	*bh;		/* with the size of a block */
	uint32_t		vd;
	const void		*data;		/* new contents */
	bool			fresh;		/* it was not metadata before,
						 * or of another owner */
	/* If this is not NULL, only the parts for bh in this list are the new
	 * contents. The rest of data does not matter. */
	const struct advfs_log5_part *part;
	uint32_t		nr_part;
};

/* Blocks that a transaction has freed */
struct advfs_log5_free {
	uint32_t		vd;
	bool			meta;
	uint64_t		blk;
	uint32_t		count;
};

/*
 * Find the log, replay it, and begin a new epoch. If the device cannot be
 * written, the blocks stay in the buffer cache until advfs_log5_close().
 * -EUCLEAN if the log is damaged, and -EIO or the error of the device if it
 * cannot be read, with a message.
 */
int advfs_log5_open(struct advfs_sb_info *sbi, struct advfs_log5 *l,
    const uint8_t uuid[16], struct advfs_volume *vol, uint64_t start,
    uint64_t len, uint32_t unit, uint32_t blk_size, bool read_only);

/* After it was opened read-only: write what was in it, and begin a new epoch.
 * Others can read the blocks meanwhile. After an error it is still read-only. */
int advfs_log5_make_writable(struct advfs_log5 *l);

/* Everything goes to its place, and the log is marked clean */
int advfs_log5_close(struct advfs_log5 *l);

/*
 * Commit a transaction, in memory. The buffers get the new contents. On an
 * error nothing has changed. The caller sees to it that no two transactions
 * change a block at the same time.
 */
int advfs_log5_commit(struct advfs_log5 *l, const struct advfs_log5_change *c,
    uint32_t nr, const struct advfs_log5_free *f, uint32_t nr_free);

/* The most blocks that one transaction can change, at least 64 if the ring has
 * the size that mkfs gives it. It can free any number. */
uint32_t advfs_log5_max_blocks(const struct advfs_log5 *l);

/* All commits and all data written before are durable */
int advfs_log5_force(struct advfs_log5 *l);

/* No new segments. What another thread has begun to write can still arrive, in
 * the right order, and the next mount replays what is durable. */
void advfs_log5_shutdown(struct advfs_log5 *l);

/* The allocator found nothing: get blocks back that were freed */
int advfs_log5_reclaim(struct advfs_log5 *l);
/* The same, and the log has no records any more that are from before this call: a
 * replay needs nothing but what is committed from now on. The caller has no lock of the
 * log and no transaction, and the log is writable. */
int advfs_log5_renew(struct advfs_log5 *l);

/* The number of the newest segment */
uint64_t advfs_log5_newest(struct advfs_log5 *l);

/* Has the log contents of blocks on this volume that are not in their place? */
bool advfs_log5_has_volume(struct advfs_log5 *l, const struct block_device *bdev);
/* Everything gets to its place, the log is as after an unmount, and nothing is
 * written any more, also not by advfs_log5_close(). The caller sees to it that
 * there is no commit before advfs_log5_go_on(). */
int advfs_log5_quiet(struct advfs_log5 *l);
int advfs_log5_go_on(struct advfs_log5 *l);

#endif /* _ADVFS_LOG5_H */
