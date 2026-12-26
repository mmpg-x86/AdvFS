// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_log5.c -- the log of version 5
 *
 * Transactions go into a batch in memory. It becomes one segment of the log
 * when it is large enough, after a short time, or when somebody waits for it.
 * A segment has whole blocks, or only the changed pieces of a block that is in
 * the log already.
 *
 * The buffers of changed blocks have the newest contents. They are never marked
 * dirty, so that nobody else writes them. This file does it, once the log knows
 * for sure that their last change was durable, and moves the tail of the log
 * after that. What may be written when is in lib/advfs/advfs5_run.c.
 *
 * tests/log5sim runs this code outside the kernel, with power cuts.
 */

#include "advfs_internal.h"
#include "advfs_log5.h"

#define GRAIN		8U		/* changes are found in this unit */
#define CHUNK		8U		/* of these are looked at at once */
#define BATCH_PAGES	1024U		/* of a batch, 4 MiB */
#define BATCH_BLOCKS	64U		/* or more, so that these fit */
#define BATCH_TIME	(HZ / 2)
#define PLACE_TIME	(30 * HZ)	/* until all blocks are in their place,
					 * at the latest */
#ifndef PLACE_BLOCKS			/* the simulator has fewer */
#define PLACE_BLOCKS	128U		/* written with one hold of the lock */
#endif
#ifndef FIRST_BYTE
#define FIRST_BYTE	ADVFS5_RESERVED	/* that can have metadata */
#endif
#define MAX_LIVE	(1U << 15)	/* segments in the ring */
#define READ_PAGES	32U		/* at a time, for the scan */
#define LOG_MAX		(1ULL << 30)	/* bytes, mkfs makes none larger */

/* A block that is in the log, or in the open batch. The buffer has a reference
 * and leads here with b_private. */
struct advfs_log5_blk {
	struct buffer_head	*bh;
	struct advfs_log5	*log;
	uint32_t		vd;
	uint32_t		refs;	/* by segments under way */
	struct list_head	batch;
	struct list_head	list;	/* pinned or placing, if pin is set */
	uint64_t		base;	/* segment with the whole block, 0 if
					 * the next change needs it whole */
	uint64_t		last;	/* segment with the last change */
	uint64_t		pin;	/* the log is needed from this segment
					 * on, 0 if it is not */
	uint64_t		place_seq;	/* it is written as of then */
	bool			whole;	/* in the open batch */
	bool			gone;	/* freed */
	bool			charged;	/* in batch_len */
	bool			placing;
	unsigned long		changed[];	/* a bit for each GRAIN */
};

struct advfs_log5_run {
	struct list_head	list;
	uint64_t		seq;	/* segment that frees them */
	struct advfs_log5_free	f;
};

static void log5_fail(struct advfs_log5 *l)
{
	if (!xchg(&l->failed, true)) {
		pr_err("writing the journal or metadata failed, no further changes until the next mount\n",
		    l->sbi->sb->s_id);
		advfs_report_error(l->sbi->sb, -EIO);
	}
	wake_up_all(&l->wait);
}

/* Has something failed? An end_io function only sets a mark. */
static bool log5_failed(struct advfs_log5 *l)
{
	if (unlikely(READ_ONCE(l->io_error)))
		log5_fail(l);
	return READ_ONCE(l->failed);
}

/* One write less is under way. With the last one, sets done if that is not
 * NULL. Afterwards the log can be gone, see log5_free_all(). */
static void log5_io_done(struct advfs_log5 *l, atomic_t *count, bool *done)
{
	unsigned long flags;

	spin_lock_irqsave(&l->wait.lock, flags);
	if (atomic_dec_and_test(count)) {
		/* Pairs with log5_poll() */
		if (done)
			smp_store_release(done, true);
		wake_up_all_locked(&l->wait);
	}
	spin_unlock_irqrestore(&l->wait.lock, flags);
}

/* ------------------------------------------------------------------ */
/* I/O of the log                                                     */
/* ------------------------------------------------------------------ */

static int log5_rw(struct advfs_log5 *l, uint64_t off, void *buf, size_t len,
    blk_opf_t op)
{
	return bdev_rw_virt(l->vol->bdev, (l->start + off) >> SECTOR_SHIFT, buf,
	    len, op);
}

static int log5_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	int err;

	/* The mount reads all of the journal */
	if (fatal_signal_pending(current))
		return -EINTR;
	err = log5_rw(ctx, off, buf, len, REQ_OP_READ | REQ_META);

	/* BLK_STS_MEDIUM. A device with only -EIO for everything does not tell
	 * enough. */
	return err == -ENODATA ? ADVFS5_LOG_MEDIUM : err;
}

static int log5_flush(struct advfs_log5 *l, struct advfs_volume *but)
{
	uint32_t i;
	int err = 0;

	/* A volume that is removed has no blocks of the log any more, but its
	 * device must not go away here */
	down_read(&l->sbi->bdev_sem);
	for (i = 1; i <= l->sbi->max_vd_index; i++) {
		struct advfs_volume *vol = advfs_extent_volume(l->sbi, i);

		if (vol && vol != but && vol->bdev &&
		    blkdev_issue_flush(vol->bdev))
			err = -EIO;
	}
	up_read(&l->sbi->bdev_sem);
	return err;
}

/* Both anchors, one after the other. Each is durable before the next step. */
static int log5_write_anchors(struct advfs_log5 *l,
    const struct advfs5_log_geo *g, const struct advfs5_log_anchor *a,
    int first)
{
	/* A whole page, for devices with sectors of 4 KiB */
	void *buf = kzalloc(ADVFS5_LOG_PGSZ, GFP_NOFS | __GFP_NOFAIL);
	int i, err = 0;

	for (i = 0; i < 2 && !err; i++) {
		int which = i ? !first : first;

		advfs5_log_anchor_fill(buf, g, which, a);
		err = log5_rw(l, advfs5_log_anchor_off(g, which), buf,
		    ADVFS5_LOG_PGSZ, REQ_OP_WRITE | REQ_SYNC | REQ_META |
		    REQ_FUA);
	}
	kfree(buf);
	return err;
}

static void log5_seg_put(struct advfs_log5_seg *s)
{
	log5_io_done(s->log, &s->bios, &s->done);
}

static void log5_seg_end_io(struct bio *bio)
{
	struct advfs_log5_seg *s = bio->bi_private;

	if (bio->bi_status)
		WRITE_ONCE(s->log->io_error, true);
	bio_put(bio);
	log5_seg_put(s);
}

/* Write n pages of a segment to the ring from pos on */
static void log5_seg_submit(struct advfs_log5_seg *s, uint32_t from, uint32_t n,
    uint32_t pos, blk_opf_t flags)
{
	struct advfs_log5 *l = s->log;
	uint64_t off = l->start + advfs5_log_ring_off(&l->run.geo, pos);

	while (n) {
		uint32_t i, now = min(n, (uint32_t)BIO_MAX_VECS);
		struct bio *bio = bio_alloc(l->vol->bdev, now, REQ_OP_WRITE |
		    REQ_SYNC | REQ_META | REQ_FUA | flags, GFP_NOFS);

		bio->bi_iter.bi_sector = off >> SECTOR_SHIFT;
		bio->bi_end_io = log5_seg_end_io;
		bio->bi_private = s;
		for (i = 0; i < now; i++)
			__bio_add_page(bio, virt_to_page(s->page[from + i]),
			    ADVFS5_LOG_PGSZ,
			    offset_in_page(s->page[from + i]));
		atomic_inc(&s->bios);
		submit_bio(bio);
		from += now;
		n -= now;
		off += (uint64_t)now * ADVFS5_LOG_PGSZ;
		/* Without the first part the others do not count */
		flags = 0;
	}
}

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

static uint32_t log5_grains(const struct advfs_log5 *l)
{
	return l->blk_size / GRAIN;
}

static struct advfs_log5_blk *log5_blk_new(struct advfs_log5 *l,
    struct buffer_head *bh, uint32_t vd)
{
	struct advfs_log5_blk *b;

	b = kzalloc(struct_size(b, changed, BITS_TO_LONGS(log5_grains(l))),
	    GFP_NOFS | __GFP_NOFAIL);
	b->bh = bh;
	b->log = l;
	b->vd = vd;
	INIT_LIST_HEAD(&b->batch);
	INIT_LIST_HEAD(&b->list);
	get_bh(bh);
	bh->b_private = b;
	return b;
}

/* Forget a block if there is nothing left to do for it */
static void log5_blk_put(struct advfs_log5_blk *b)
{
	if (b->pin || b->refs || b->placing || !list_empty(&b->batch))
		return;
	list_del(&b->list);
	b->bh->b_private = NULL;
	brelse(b->bh);
	kfree(b);
}

/* The log is needed from seq on for this block. The list is in order. */
static void log5_blk_pin(struct advfs_log5 *l, struct advfs_log5_blk *b,
    uint64_t seq)
{
	struct list_head *at;

	b->pin = seq;
	list_del_init(&b->list);
	for (at = l->pinned.prev; at != &l->pinned; at = at->prev)
		if (list_entry(at, struct advfs_log5_blk, list)->pin <= seq)
			break;
	list_add(&b->list, at);
}

/* The memory of a segment */
static void log5_seg_free(struct advfs_log5_seg *s)
{
	uint32_t i;

	for (i = 0; i < s->pages; i++)
		free_page((unsigned long)s->page[i]);
	kvfree(s->page);
	kvfree(s->blk);
	s->page = NULL;
	s->blk = NULL;
	s->nr_blk = s->pages = 0;
}

/* A segment is durable, and all before it */
static void log5_seg_durable(struct advfs_log5 *l, struct advfs_log5_seg *s,
    uint64_t seq)
{
	uint32_t i;

	for (i = 0; i < s->nr_blk; i++) {
		struct advfs_log5_blk *b = s->blk[i];

		b->refs--;
		if (b->gone && b->last == seq && list_empty(&b->batch)) {
			/* This one frees it, so nobody needs its contents any
			 * more. An older one does not, and neither does the
			 * open batch: a replay can still end before that. */
			b->pin = 0;
			if (!b->placing)
				list_del_init(&b->list);
		} else if (b->placing) {
			/* Stays in that list until the flush */
			b->pin = seq;
		} else {
			log5_blk_pin(l, b, seq);
		}
		log5_blk_put(b);
	}
	log5_seg_free(s);
}

static struct advfs_log5_seg *log5_seg(struct advfs_log5 *l, uint64_t seq)
{
	return &l->seg[(uint32_t)seq % ADVFS5_LOG_MAX_FLIGHT];
}

/* See which segments have arrived. The caller holds lock. */
static void log5_poll(struct advfs_log5 *l)
{
	uint64_t seq, next = l->run.durable_seq + 1;

	lockdep_assert_held(&l->lock);
	for (seq = next; seq < l->run.next_seq; seq++) {
		/* After an error nobody knows what is durable */
		if (smp_load_acquire(&log5_seg(l, seq)->done) &&
		    !log5_failed(l))
			advfs5_run_done(&l->run, seq);
	}
	for (; next <= l->run.durable_seq; next++)
		log5_seg_durable(l, log5_seg(l, next), next);
}

/* Until all segments up to seq are durable. The caller holds lock. */
static int log5_wait(struct advfs_log5 *l, uint64_t seq)
{
	log5_poll(l);
	while (l->run.durable_seq < seq && !log5_failed(l)) {
		struct advfs_log5_seg *s = log5_seg(l, l->run.durable_seq + 1);

		wait_event(l->wait, smp_load_acquire(&s->done));
		log5_poll(l);
	}
	return log5_failed(l) ? -EIO : 0;
}

/* The same, but others can commit and write meanwhile */
static int log5_wait_unlocked(struct advfs_log5 *l, uint64_t seq)
{
	uint64_t next;

	log5_poll(l);
	while ((next = l->run.durable_seq + 1) <= seq && !log5_failed(l)) {
		struct advfs_log5_seg *s = log5_seg(l, next);

		mutex_unlock(&l->lock);
		/* If done is false, it can be for a later segment that has this
		 * place now. Pairs with log5_write_batch(). */
		wait_event(l->wait, smp_load_acquire(&s->done) ||
		    READ_ONCE(l->run.durable_seq) >= next);
		mutex_lock(&l->lock);
		log5_poll(l);
	}
	return log5_failed(l) ? -EIO : 0;
}

/* Until another segment may be written. The open batch can be another one then. */
static int log5_wait_flight(struct advfs_log5 *l)
{
	log5_poll(l);
	while (!advfs5_run_may_write(&l->run) && !log5_failed(l))
		log5_wait_unlocked(l, l->run.durable_seq + 1);
	return log5_failed(l) ? -EIO : 0;
}

/* ------------------------------------------------------------------ */
/* The batch                                                          */
/* ------------------------------------------------------------------ */

static uint32_t log5_batch_pages(const struct advfs_log5 *l)
{
	uint64_t len = sizeof(advfs5_seg_t) + (uint64_t)BATCH_BLOCKS *
	    advfs5_log_whole_len(l->blk_size);

	return min(l->run.geo.max_seg,
	    max(advfs5_log_pages(&l->run.geo, len), BATCH_PAGES));
}

uint32_t advfs_log5_max_blocks(const struct advfs_log5 *l)
{
	uint64_t room = (uint64_t)log5_batch_pages(l) *
	    (ADVFS5_LOG_PGSZ - sizeof(advfs5_logpg_t)) -
	    sizeof(advfs5_seg_t) - sizeof(advfs5_foot_t);

	return div_u64(room, advfs5_log_whole_len(l->blk_size));
}

/* Bytes in the log for the changes of a block, and whether it is cheaper to
 * have it whole */
static uint32_t log5_blk_len(struct advfs_log5 *l, struct advfs_log5_blk *b)
{
	uint32_t start, end, len = 0, n = log5_grains(l);
	uint32_t whole = advfs5_log_whole_len(l->blk_size);

	if (b->whole || !b->base) {
		b->whole = true;
		return whole;
	}
	for (start = find_first_bit(b->changed, n); start < n;
	    start = find_next_bit(b->changed, n, end)) {
		end = find_next_zero_bit(b->changed, n, start);
		len += advfs5_log_piece_len((end - start) * GRAIN);
	}
	/* Pieces need the older ones too, and a longer log to replay */
	if (len > whole / 2) {
		b->whole = true;
		return whole;
	}
	return len;
}

static bool log5_blk_add(struct advfs_log5 *l, struct advfs_log5_blk *b,
    struct advfs5_log_build *build, uint64_t seq)
{
	uint32_t start, end, n = log5_grains(l);
	const uint8_t *data = b->bh->b_data;

	if (b->whole) {
		b->base = seq;
		return advfs5_log_add_whole(build, b->vd, b->bh->b_blocknr,
		    data, l->blk_size);
	}
	for (start = find_first_bit(b->changed, n); start < n;
	    start = find_next_bit(b->changed, n, end)) {
		end = find_next_zero_bit(b->changed, n, start);
		if (!advfs5_log_add_piece(build, b->vd, b->bh->b_blocknr,
		    b->base, start * GRAIN, data + start * GRAIN,
		    (end - start) * GRAIN))
			return false;
	}
	return true;
}

/*
 * The open batch becomes a segment, which is durable some time later. The
 * caller holds lock.
 */
static int log5_write_batch(struct advfs_log5 *l)
{
	struct advfs5_log_seg s = { .first_txn = l->first_txn,
		.last_txn = l->last_txn };
	struct advfs_log5_blk *b, *next;
	struct advfs5_log_build build;
	uint64_t len = sizeof(advfs5_seg_t);
	struct advfs_log5_seg *seg;
	uint32_t i, first;
	bool ok = true;

	lockdep_assert_held(&l->lock);
	log5_poll(l);
	if (!l->open)
		return log5_failed(l) ? -EIO : 0;
	while (!advfs5_run_may_write(&l->run))
		if (log5_wait(l, l->run.durable_seq + 1))
			return -EIO;
	/* The data that it refers to. Those on this volume with the segment. */
	if (log5_failed(l) || log5_flush(l, l->vol)) {
		log5_fail(l);
		return -EIO;
	}

	advfs5_run_next(&l->run, &s);
	seg = log5_seg(l, s.seq);
	list_for_each_entry(b, &l->batch, batch)
		if (!b->gone)
			len += log5_blk_len(l, b);
	seg->pages = advfs5_log_pages(&l->run.geo, len);
	seg->page = kvcalloc(seg->pages, sizeof(*seg->page),
	    GFP_NOFS | __GFP_NOFAIL);
	seg->blk = kvcalloc(l->nr_batch + 1, sizeof(*seg->blk),
	    GFP_NOFS | __GFP_NOFAIL);
	for (i = 0; i < seg->pages; i++)
		seg->page[i] = (uint8_t *)__get_free_page(GFP_NOFS |
		    __GFP_NOFAIL);

	advfs5_log_begin(&build, seg->page, seg->pages);
	list_for_each_entry_safe(b, next, &l->batch, batch) {
		if (!b->gone)
			ok = ok && log5_blk_add(l, b, &build, s.seq);
		if (b->gone || b->whole) {
			seg->blk[seg->nr_blk++] = b;
			b->refs++;
		}
		b->last = s.seq;
		b->whole = b->charged = false;
		bitmap_zero(b->changed, log5_grains(l));
		list_del_init(&b->batch);
	}
	if (WARN_ON_ONCE(!ok || !advfs5_log_finish(&build, &l->run.geo,
	    l->run.epoch, &s) || s.pages != seg->pages)) {
		log5_fail(l);
		return -EIO;
	}
	advfs5_run_add(&l->run, &s);
	l->open = false;
	l->nr_batch = 0;
	l->batch_len = 0;

	/* Pairs with log5_wait_unlocked() */
	smp_store_release(&seg->done, false);
	atomic_set(&seg->bios, 1);
	first = min(s.pages, l->run.geo.ring - s.pos);
	log5_seg_submit(seg, 0, first, s.pos, REQ_PREFLUSH);
	log5_seg_submit(seg, first, s.pages - first, 0, 0);
	log5_seg_put(seg);

	if (advfs5_run_half_full(&l->run))
		mod_delayed_work(advfs_log_wq, &l->tail_work, 0);
	else
		queue_delayed_work(advfs_log_wq, &l->tail_work, PLACE_TIME);
	return 0;
}

static void log5_batch_work(struct work_struct *work)
{
	struct advfs_log5 *l = container_of(to_delayed_work(work),
	    struct advfs_log5, batch_work);

	mutex_lock(&l->lock);
	if (!log5_wait_flight(l))
		log5_write_batch(l);
	mutex_unlock(&l->lock);
}

/* ------------------------------------------------------------------ */
/* Blocks go to their place, and the tail moves                       */
/* ------------------------------------------------------------------ */

static void log5_place_end_io(struct bio *bio)
{
	struct advfs_log5_blk *b = bio->bi_private;
	struct advfs_log5 *l = b->log;

	if (bio->bi_status)
		WRITE_ONCE(l->io_error, true);
	unlock_buffer(b->bh);
	bio_put(bio);
	log5_io_done(l, &l->nr_placing, NULL);
}

static void log5_place(struct advfs_log5 *l, struct advfs_log5_blk *b)
{
	struct buffer_head *bh = b->bh;
	struct bio *bio;

	/* A change waits until it is written */
	lock_buffer(bh);
	advfs5_blk_seal(bh->b_data, l->blk_size, b->last);
	b->place_seq = b->last;
	b->placing = true;
	l->nr_placed++;
	b->base = 0;
	list_move_tail(&b->list, &l->placing);

	bio = bio_alloc(bh->b_bdev, 1, REQ_OP_WRITE | REQ_META, GFP_NOFS);
	bio->bi_iter.bi_sector = bh->b_blocknr *
	    (l->blk_size >> SECTOR_SHIFT);
	bio->bi_end_io = log5_place_end_io;
	bio->bi_private = b;
	bio_add_folio_nofail(bio, bh->b_folio, l->blk_size, bh_offset(bh));
	atomic_inc(&l->nr_placing);
	submit_bio(bio);
}

/*
 * Write some of the blocks that the log needs from upto on or before. True if
 * there can be more. The caller holds lock, and lets others have it in between:
 * the I/O can wait for the device.
 */
static bool log5_place_some(struct advfs_log5 *l, uint64_t upto)
{
	struct advfs_log5_blk *b, *next;
	struct blk_plug plug;
	uint32_t n = 0;

	blk_start_plug(&plug);
	list_for_each_entry_safe(b, next, &l->pinned, list) {
		if (b->pin > upto || n == PLACE_BLOCKS)
			break;
		if (b->gone)
			continue;
		if (!list_empty(&b->batch) ||
		    !advfs5_run_may_place(&l->run, b->last)) {
			/* A block that changes all the time would hold the
			 * tail. Its next change is whole, so that the log
			 * does not need the older segments for it. */
			b->base = 0;
			continue;
		}
		log5_place(l, b);
		n++;
	}
	blk_finish_plug(&plug);
	return n == PLACE_BLOCKS && !log5_failed(l);
}

/* Until the blocks are written. Pairs with log5_io_done(), so that an error of
 * one of them is seen after that. */
static void log5_wait_placed(struct advfs_log5 *l)
{
	wait_event(l->wait, !atomic_read_acquire(&l->nr_placing));
}

/* Give blocks back that nothing needs any more. The caller holds lock. */
static void log5_release(struct advfs_log5 *l, struct list_head *out)
{
	struct advfs_log5_run *r, *next;

	list_for_each_entry_safe(r, next, &l->freed, list) {
		/* The last record of a metadata block is older than that */
		if (!advfs5_run_may_reuse(&l->run, r->seq,
		    r->f.meta ? r->seq - 1 : 0))
			continue;
		list_move_tail(&r->list, out);
	}
}

static void log5_give(struct advfs_log5 *l, struct list_head *out)
{
	struct advfs_log5_run *r, *next;

	list_for_each_entry_safe(r, next, out, list) {
		if (l->give)
			l->give(l, r->f.vd, r->f.blk, r->f.count);
		kfree(r);
	}
}

/* Write anchors for the newest durable segment. The caller holds both locks,
 * lock is dropped for the write. */
static int log5_anchors(struct advfs_log5 *l, uint64_t need, bool clean)
{
	struct advfs5_log_anchor a;
	int err;

	advfs5_run_anchor(&l->run, need, clean, &a);
	mutex_unlock(&l->lock);
	err = log5_write_anchors(l, &l->run.geo, &a, 0);
	mutex_lock(&l->lock);
	if (err) {
		log5_fail(l);
		return err;
	}
	advfs5_run_anchor_done(&l->run, &a);
	return 0;
}

/*
 * Write blocks to their place, the oldest ones first, and move the tail. With
 * all, every block that is not in the open batch. The caller holds tail_lock.
 */
static int log5_checkpoint(struct advfs_log5 *l, bool all)
{
	struct advfs_log5_blk *b, *next;
	uint64_t upto, need = 0;
	LIST_HEAD(out);
	int err = 0;

	lockdep_assert_held(&l->tail_lock);
	mutex_lock(&l->lock);
	if (all) {
		err = log5_wait(l, l->run.next_seq - 1);
		/* The last segments are durable, but nothing tells it */
		if (!err && l->run.known_seq < l->run.durable_seq)
			err = log5_anchors(l, l->run.tail_seq, false);
	}
	log5_poll(l);
	if (err || log5_failed(l)) {
		mutex_unlock(&l->lock);
		return -EIO;
	}

	/* Half of the segments, if not all */
	upto = all ? l->run.known_seq : l->run.tail_seq +
	    (l->run.known_seq - l->run.tail_seq) / 2;
	/* No others come meanwhile. One that changes stays, and holds the tail
	 * until the next time. */
	while (log5_place_some(l, upto)) {
		mutex_unlock(&l->lock);
		cond_resched();
		mutex_lock(&l->lock);
	}
	mutex_unlock(&l->lock);

	log5_wait_placed(l);
	if (log5_failed(l) || log5_flush(l, NULL)) {
		log5_fail(l);
		return -EIO;
	}

	mutex_lock(&l->lock);
	log5_poll(l);
	if (log5_failed(l)) {
		mutex_unlock(&l->lock);
		return -EIO;
	}
	list_for_each_entry_safe(b, next, &l->placing, list) {
		b->placing = false;
		l->nr_placed--;
		if (b->pin > b->place_seq) {
			log5_blk_pin(l, b, b->pin);
			continue;
		}
		b->pin = 0;
		list_del_init(&b->list);
		log5_blk_put(b);
	}
	if (!list_empty(&l->pinned))
		need = list_first_entry(&l->pinned, struct advfs_log5_blk,
		    list)->pin;
	if ((need ? need : l->run.durable_seq) != l->run.tail_seq)
		err = log5_anchors(l, need, false);
	if (!err)
		log5_release(l, &out);
	mutex_unlock(&l->lock);
	log5_give(l, &out);
	return err;
}

static void log5_tail_work(struct work_struct *work)
{
	struct advfs_log5 *l = container_of(to_delayed_work(work),
	    struct advfs_log5, tail_work);
	bool all;

	mutex_lock(&l->tail_lock);
	mutex_lock(&l->lock);
	all = !advfs5_run_half_full(&l->run);
	mutex_unlock(&l->lock);
	/* The rest if no other segment comes */
	if (!log5_checkpoint(l, all) && !all)
		queue_delayed_work(advfs_log_wq, &l->tail_work, PLACE_TIME);
	mutex_unlock(&l->tail_lock);
}

int advfs_log5_reclaim(struct advfs_log5 *l)
{
	uint64_t seq;
	int err;

	mutex_lock(&l->tail_lock);
	mutex_lock(&l->lock);
	err = log5_write_batch(l);
	seq = l->run.next_seq - 1;
	/* A block that others change at the same time can hold the tail. Its
	 * next change is whole then, so this ends. */
	while (!err) {
		mutex_unlock(&l->lock);
		/* Also if the tail is there already: blocks of the last segment
		 * can still have no place, and a freeze needs all of them */
		err = log5_checkpoint(l, true);
		mutex_lock(&l->lock);
		if (err || l->run.tail_seq >= seq)
			break;
		err = log5_write_batch(l);
	}
	mutex_unlock(&l->lock);
	mutex_unlock(&l->tail_lock);
	return err;
}

/* The log as it is on the device now. An error if that is not what the mount has seen
 * there: then somebody else has written it, or has brought back older contents of the
 * device, and what is in memory does not fit any more. */
static int log5_scan_again(struct advfs_log5 *l, struct advfs5_log_scan *scan)
{
	struct advfs5_log_io io = { .read = log5_read, .ctx = l,
		.buf_pages = READ_PAGES };
	const struct advfs_log5_mark *m = &l->mark;
	struct advfs5_log_geo g = l->geo;
	enum advfs5_log_state state;

	io.buf = kmalloc_array(READ_PAGES, ADVFS5_LOG_PGSZ, GFP_KERNEL);
	if (!io.buf)
		return -ENOMEM;
	state = advfs5_log_scan(&io, &g, scan);
	kfree(io.buf);
	if (io.error)
		return io.error;
	if (state == ADVFS5_LOG_OK &&
	    (scan->anchor.generation == m->generation ||
	    scan->anchor.generation == m->tried) &&
	    scan->anchor.epoch == m->epoch && scan->last.seq == m->seq &&
	    scan->last.last_txn == m->txn && scan->last.crc == m->crc)
		return 0;
	pr_err("the device was changed since the mount, unmount it and mount it again\n",
	    l->sbi->sb->s_id);
	return -ESTALE;
}

bool advfs_log5_has_volume(struct advfs_log5 *l, const struct block_device *bdev)
{
	const struct advfs_log5_blk *b;
	bool found = false;

	mutex_lock(&l->lock);
	list_for_each_entry(b, &l->pinned, list)
		found |= b->bh->b_bdev == bdev;
	mutex_unlock(&l->lock);
	return found;
}

int advfs_log5_quiet(struct advfs_log5 *l)
{
	int err;

	if (l->read_only || l->quiet)
		return 0;
	err = advfs_log5_reclaim(l);
	cancel_delayed_work_sync(&l->batch_work);
	cancel_delayed_work_sync(&l->tail_work);
	if (err)
		return err;
	mutex_lock(&l->tail_lock);
	mutex_lock(&l->lock);
	err = log5_anchors(l, 0, true);
	l->mark = (struct advfs_log5_mark){ .generation = l->run.generation,
		.epoch = l->run.epoch, .seq = l->run.next_seq - 1,
		.txn = l->run.durable_txn, .crc = l->run.prev_crc };
	mutex_unlock(&l->lock);
	mutex_unlock(&l->tail_lock);
	l->quiet = !err;
	return err;
}

int advfs_log5_go_on(struct advfs_log5 *l)
{
	struct advfs5_log_scan scan;
	int err;

	if (!l->quiet)
		return 0;
	err = log5_scan_again(l, &scan);
	if (err)
		return err;
	mutex_lock(&l->tail_lock);
	mutex_lock(&l->lock);
	err = log5_anchors(l, 0, false);
	mutex_unlock(&l->lock);
	mutex_unlock(&l->tail_lock);
	l->quiet = err;
	return err;
}

/* ------------------------------------------------------------------ */
/* Transactions                                                       */
/* ------------------------------------------------------------------ */

/* Get lock with an open batch that has room for nr more blocks */
static int log5_batch_begin(struct advfs_log5 *l, uint32_t nr)
{
	uint64_t len = (uint64_t)nr * advfs5_log_whole_len(l->blk_size);

	mutex_lock(&l->lock);
	for (;;) {
		log5_poll(l);
		if (log5_failed(l)) {
			mutex_unlock(&l->lock);
			return -EIO;
		}
		if (l->open) {
			if (advfs5_log_pages(&l->run.geo, sizeof(advfs5_seg_t) +
			    l->batch_len + len) <= log5_batch_pages(l))
				return 0;
			if (advfs5_run_may_write(&l->run))
				log5_write_batch(l);
			else
				log5_wait_flight(l);
			continue;
		}
		if (advfs5_run_room(&l->run))
			break;
		/* Nothing is open, so this makes room */
		mutex_unlock(&l->lock);
		mutex_lock(&l->tail_lock);
		log5_checkpoint(l, true);
		mutex_unlock(&l->tail_lock);
		mutex_lock(&l->lock);
	}
	l->open = true;
	l->first_txn = l->next_txn;
	l->batch_len = 0;
	queue_delayed_work(advfs_log_wq, &l->batch_work, BATCH_TIME);
	return 0;
}

static void log5_batch_add(struct advfs_log5 *l, struct advfs_log5_blk *b)
{
	/* The log has nothing of a block that is only freed */
	if (!b->gone && !b->charged) {
		b->charged = true;
		l->batch_len += advfs5_log_whole_len(l->blk_size);
	}
	if (!list_empty(&b->batch))
		return;
	list_add_tail(&b->batch, &l->batch);
	l->nr_batch++;
}

/* The header only changes with a new owner. What log5_place() does to it is not a
 * change. Most of a large block is as before. */
static void log5_apply_part(struct advfs_log5_blk *b, uint64_t *old,
    const uint64_t *new, uint32_t from, uint32_t to)
{
	uint32_t i, k, n;

	for (i = from; i < to; i += n) {
		n = min(CHUNK, to - i);
		if (advfs_log5_same(new + i, old + i, n * GRAIN))
			continue;
		for (k = i; k < i + n; k++)
			if (new[k] != old[k] &&
			    k >= sizeof(advfs5_blk_t) / GRAIN)
				__set_bit(k, b->changed);
		memcpy(old + i, new + i, n * GRAIN);
	}
}

static void log5_apply(struct advfs_log5 *l, const struct advfs_log5_change *c)
{
	struct advfs_log5_blk *b = c->bh->b_private;
	uint32_t i;

	if (!b)
		b = log5_blk_new(l, c->bh, c->vd);
	/* If it is on the way to its place, that has to end */
	lock_buffer(c->bh);
	b->whole |= c->fresh || !b->base;
	b->gone = false;
	if (!c->part)
		log5_apply_part(b, (uint64_t *)c->bh->b_data, c->data, 0,
		    log5_grains(l));
	for (i = 0; c->part && i < c->nr_part; i++) {
		if (c->part[i].bh != c->bh)
			continue;
		WARN_ON_ONCE((c->part[i].off | c->part[i].len) % GRAIN);
		log5_apply_part(b, (uint64_t *)c->bh->b_data, c->data,
		    c->part[i].off / GRAIN,
		    (c->part[i].off + c->part[i].len) / GRAIN);
	}
	set_buffer_uptodate(c->bh);
	set_buffer_advfs_checked(c->bh);
	unlock_buffer(c->bh);
	log5_batch_add(l, b);
}

/* The last contents of a metadata block do not matter any more */
static void log5_forget(struct advfs_log5 *l, uint32_t vd, uint64_t blk)
{
	struct advfs_volume *vol = advfs_extent_volume(l->sbi, vd);
	struct advfs_log5_blk *b;
	struct buffer_head *bh;

	if (WARN_ON_ONCE(!vol || !vol->bdev))
		return;
	/* The other one does not find a buffer whose page is being moved, and
	 * then a replay could write old contents over the next file here */
	bh = __find_get_block_nonatomic(vol->bdev, blk, l->blk_size);
	if (!bh)
		return;
	b = bh->b_private;
	if (b) {
		/* If it is on the way to its place, that ends before the
		 * block has a new owner, see log5_release() */
		b->gone = true;
		b->whole = false;
		b->base = 0;
		bitmap_zero(b->changed, log5_grains(l));
		log5_batch_add(l, b);
	}
	brelse(bh);
}

int advfs_log5_commit(struct advfs_log5 *l, const struct advfs_log5_change *c,
    uint32_t nr, const struct advfs_log5_free *f, uint32_t nr_free)
{
	uint32_t i;
	uint64_t j;
	int err;

	if (l->read_only)
		return -EROFS;
	if (WARN_ON_ONCE(nr > advfs_log5_max_blocks(l)))
		return -ENOSPC;
	err = log5_batch_begin(l, nr);
	if (err)
		return err;

	for (i = 0; i < nr_free; i++) {
		struct advfs_log5_run *r = kmalloc(sizeof(*r),
		    GFP_NOFS | __GFP_NOFAIL);

		r->seq = l->run.next_seq;
		r->f = f[i];
		list_add_tail(&r->list, &l->freed);
		for (j = 0; f[i].meta && j < f[i].count; j++)
			log5_forget(l, f[i].vd, f[i].blk + j);
	}
	for (i = 0; i < nr; i++)
		log5_apply(l, &c[i]);
	l->last_txn = l->next_txn++;
	mutex_unlock(&l->lock);
	return 0;
}

/* Everything goes to its place, and then the log has nothing that was committed
 * before the call. The newest segment always stays in it, so an empty transaction
 * comes behind what was there. */
int advfs_log5_renew(struct advfs_log5 *l)
{
	int err = advfs_log5_reclaim(l);

	if (!err)
		err = advfs_log5_commit(l, NULL, 0, NULL, 0);
	return err ? err : advfs_log5_reclaim(l);
}

uint64_t advfs_log5_newest(struct advfs_log5 *l)
{
	uint64_t seq;

	mutex_lock(&l->lock);
	seq = l->run.next_seq - 1;
	mutex_unlock(&l->lock);
	return seq;
}

int advfs_log5_force(struct advfs_log5 *l)
{
	uint64_t seq;
	bool open;
	int err = 0;

	if (l->read_only)
		return 0;
	mutex_lock(&l->lock);
	open = l->open;
	/* The segment of the open batch, or the last one. While it waits for its
	 * turn others can still add to the batch, and share the segment. One of
	 * them can also write it. */
	seq = open ? l->run.next_seq : l->run.next_seq - 1;
	while (!err && l->run.next_seq <= seq) {
		err = log5_wait_flight(l);
		if (!err && l->run.next_seq <= seq)
			err = log5_write_batch(l);
	}
	if (!err)
		err = log5_wait_unlocked(l, seq);
	/* All segments before it count too, not only the last one */
	WARN_ON_ONCE(!err && l->run.durable_seq < seq);
	mutex_unlock(&l->lock);
	/* The segment has done that already */
	if (!err && !open)
		err = log5_flush(l, NULL);
	if (err)
		log5_fail(l);
	return err;
}

void advfs_log5_shutdown(struct advfs_log5 *l)
{
	WRITE_ONCE(l->failed, true);
	wake_up_all(&l->wait);
}

/* ------------------------------------------------------------------ */
/* Mount and unmount                                                  */
/* ------------------------------------------------------------------ */

/*
 * A block during the replay. Somebody else can read the device and fill a buffer
 * from the disk at any time, so the contents are in memory of their own until
 * they are complete.
 */
struct log5_replay_blk {
	struct advfs5_log_blk	b;	/* first. data is NULL if the contents
					 * are in the buffer. */
	struct advfs_log5	*log;
	struct buffer_head	*bh;
	struct list_head	list;
};

struct log5_replay {
	struct advfs_log5	*log;
	struct list_head	blks;
	uint64_t		room;		/* for so many blocks */
	int			err;
};

static struct advfs5_log_blk *log5_replay_get(void *ctx, uint32_t vd,
    uint64_t blk)
{
	struct log5_replay *rp = ctx;
	struct advfs_log5 *l = rp->log;
	struct advfs_volume *vol;
	struct log5_replay_blk *r;
	struct buffer_head *bh;

	vol = vd <= l->sbi->max_vd_index ? advfs_extent_volume(l->sbi, vd) :
	    NULL;
	if (!vol || !vol->bdev ||
	    blk >= div_u64(bdev_nr_bytes(vol->bdev), l->blk_size))
		return NULL;
	/* Nothing that is in the journal is there */
	if (blk < FIRST_BYTE / l->blk_size || (vol == l->vol &&
	    blk >= div_u64(l->start, l->blk_size) &&
	    blk < DIV_ROUND_UP_ULL(l->end, l->blk_size)))
		return NULL;
	if (fatal_signal_pending(current)) {
		rp->err = -EINTR;
		return NULL;
	}
	bh = __getblk(vol->bdev, blk, l->blk_size);
	if (!bh) {
		rp->err = -ENOMEM;
		return NULL;
	}
	r = bh->b_private;
	if (r) {
		brelse(bh);
		return &r->b;
	}
	r = rp->room ? kzalloc(sizeof(*r), GFP_KERNEL) : NULL;
	if (r)
		r->b.data = kmalloc(l->blk_size, GFP_KERNEL);
	if (!r || !r->b.data) {
		rp->err = -ENOMEM;
		kfree(r);
		brelse(bh);
		return NULL;
	}
	rp->room--;
	r->log = l;
	r->bh = bh;
	bh->b_private = r;
	list_add_tail(&r->list, &rp->blks);
	return &r->b;
}

/* The contents get into the buffer, which stays locked */
static void log5_replay_fill(struct log5_replay_blk *r)
{
	lock_buffer(r->bh);
	memcpy(r->bh->b_data, r->b.data, r->log->blk_size);
	set_buffer_uptodate(r->bh);
	kfree(r->b.data);
	r->b.data = NULL;
}

static void log5_replay_end_io(struct bio *bio)
{
	struct log5_replay_blk *r = bio->bi_private;
	struct advfs_log5 *l = r->log;

	if (bio->bi_status)
		WRITE_ONCE(l->io_error, true);
	unlock_buffer(r->bh);
	bio_put(bio);
	log5_io_done(l, &l->nr_placing, NULL);
}

/* Write all blocks to their place */
static int log5_replay_write(struct advfs_log5 *l, struct log5_replay *rp)
{
	struct log5_replay_blk *r;
	struct blk_plug plug;

	blk_start_plug(&plug);
	list_for_each_entry(r, &rp->blks, list) {
		struct bio *bio;

		if (!r->b.base)
			continue;
		log5_replay_fill(r);
		bio = bio_alloc(r->bh->b_bdev, 1, REQ_OP_WRITE | REQ_META,
		    GFP_KERNEL);
		bio->bi_iter.bi_sector = r->bh->b_blocknr *
		    (l->blk_size >> SECTOR_SHIFT);
		bio->bi_end_io = log5_replay_end_io;
		bio->bi_private = r;
		bio_add_folio_nofail(bio, r->bh->b_folio, l->blk_size,
		    bh_offset(r->bh));
		atomic_inc(&l->nr_placing);
		submit_bio(bio);
	}
	blk_finish_plug(&plug);
	log5_wait_placed(l);
	return log5_failed(l) || log5_flush(l, NULL) ? -EIO : 0;
}

/* The replay is over, and was good or not */
static void log5_replay_end(struct advfs_log5 *l, struct log5_replay *rp,
    bool ok)
{
	struct log5_replay_blk *r, *next;

	list_for_each_entry_safe(r, next, &rp->blks, list) {
		r->bh->b_private = NULL;
		/* Without a base, all pieces are in the block on the disk */
		if (ok && r->b.base && l->read_only) {
			/* The disk has older contents, so keep it */
			struct advfs_log5_blk *b;

			log5_replay_fill(r);
			unlock_buffer(r->bh);
			b = log5_blk_new(l, r->bh, 0);
			b->pin = 1;
			b->last = r->b.last;
			list_add_tail(&b->list, &l->pinned);
		} else if (!ok && !r->b.data) {
			/* Nobody knows what the disk has */
			lock_buffer(r->bh);
			clear_buffer_uptodate(r->bh);
			unlock_buffer(r->bh);
		}
		kfree(r->b.data);
		brelse(r->bh);
		kfree(r);
	}
}

/* The first segment of an epoch, and the anchors that lead to it */
static int log5_first_segment(struct advfs_log5 *l, uint64_t txn)
{
	int err;

	mutex_lock(&l->tail_lock);
	mutex_lock(&l->lock);
	l->open = true;
	l->first_txn = l->last_txn = txn;
	err = log5_write_batch(l);
	if (!err)
		err = log5_wait(l, l->run.next_seq - 1);
	if (!err)
		err = log5_anchors(l, 0, false);
	mutex_unlock(&l->lock);
	mutex_unlock(&l->tail_lock);
	return err;
}

/* Where a page of the ring is on the device, for messages */
static unsigned long long log5_page_at(const struct advfs_log5 *l,
    const struct advfs5_log_geo *g, uint32_t page)
{
	return l->start + advfs5_log_ring_off(g, page);
}

/* Everything is in its place, and the anchors begin a new epoch */
static int log5_begin(struct advfs_log5 *l, const struct advfs5_log_scan *scan,
    const struct advfs5_log_anchor *a)
{
	/* There are no more segments than units */
	const uint32_t max_live = clamp(roundup_pow_of_two(l->geo.ring /
	    l->geo.unit), 8U, MAX_LIVE);

	kvfree(l->live);	/* of a try that has failed */
	l->live = kvcalloc(max_live, sizeof(*l->live), GFP_KERNEL);
	if (!l->live)
		return -ENOMEM;
	advfs5_run_after(&l->run, &l->geo, scan, a, l->live, max_live);
	return log5_first_segment(l, scan->last.last_txn);
}

static int log5_recover(struct advfs_log5 *l)
{
	struct advfs5_log_geo *g = &l->geo;
	/* Each block is in memory twice, and takes at most half of it */
	struct log5_replay rp = { .log = l, .room = div_u64((uint64_t)
	    totalram_pages() << PAGE_SHIFT, 4 * l->blk_size) };
	struct advfs5_log_io io = { .read = log5_read, .ctx = l,
		.buf_pages = READ_PAGES };
	struct advfs5_log_scan scan;
	enum advfs5_log_state state;
	struct advfs5_log_anchor a;
	struct log5_replay_blk *r;
	int err = 0, first;

	INIT_LIST_HEAD(&rp.blks);
	io.buf = kmalloc_array(READ_PAGES, ADVFS5_LOG_PGSZ, GFP_KERNEL);
	if (!io.buf)
		return -ENOMEM;

	state = advfs5_log_scan(&io, g, &scan);
	/* An error must never look like the end of the log */
	if (state != ADVFS5_LOG_OK || io.error)
		goto bad;
	if (scan.bad_page != ADVFS5_LOG_NO_PAGE)
		pr_warn("page %u of the journal (byte %llu) cannot be read, and the journal ends in front of it\n",
		    l->sbi->sb->s_id, scan.bad_page,
		    log5_page_at(l, g, scan.bad_page));

	/* All in memory first. This finds the damage that the scan did not. */
	state = advfs5_log_replay(&io, g, &scan, l->blk_size, log5_replay_get,
	    &rp);
	if (state != ADVFS5_LOG_OK || io.error) {
		scan.bad_page = io.bad_page;
		log5_replay_end(l, &rp, false);
		if (rp.err) {
			err = rp.err;
			if (err == -ENOMEM)
				pr_err("not enough memory for what is in the journal\n",
				    l->sbi->sb->s_id);
			goto out;
		}
		goto bad;
	}
	list_for_each_entry(r, &rp.blks, list)
		if (r->b.base)
			advfs5_blk_seal(r->b.data, l->blk_size, r->b.last);
	if (!l->read_only) {
		/* What was read can be only in the cache of the device */
		first = advfs5_run_recover(&scan, &a);
		if (blkdev_issue_flush(l->vol->bdev) ||
		    log5_write_anchors(l, g, &a, first) ||
		    log5_replay_write(l, &rp))
			err = -EIO;
	}
	log5_replay_end(l, &rp, !err);
	l->next_txn = scan.last.last_txn + 1;
	l->mark = (struct advfs_log5_mark){
		.generation = scan.anchor.generation,
		.epoch = scan.anchor.epoch, .seq = scan.last.seq,
		.txn = scan.last.last_txn, .crc = scan.last.crc };
	if (!err && !l->read_only)
		err = log5_begin(l, &scan, &a);
	goto out;

bad:
	if (io.error == -EINTR) {
		err = -EINTR;
		goto out;
	}
	if (io.error) {
		/* That can be over the next time, so there is nothing to
		 * repair */
		if (scan.bad_page != ADVFS5_LOG_NO_PAGE)
			pr_err("reading page %u of the journal (byte %llu) failed with error %d, run fsck if it stays\n",
			    l->sbi->sb->s_id, scan.bad_page,
			    log5_page_at(l, g, scan.bad_page), io.error);
		else
			pr_err("reading the journal failed with error %d, run fsck if it stays\n",
			    l->sbi->sb->s_id, io.error);
		err = io.error;
		goto out;
	}
	if (state == ADVFS5_LOG_IO && scan.bad_page != ADVFS5_LOG_NO_PAGE)
		pr_err("page %u of the journal (byte %llu) cannot be read, run fsck\n",
		    l->sbi->sb->s_id, scan.bad_page,
		    log5_page_at(l, g, scan.bad_page));
	else
		pr_err("the journal cannot be used: %s, run fsck\n",
		    l->sbi->sb->s_id, advfs5_log_strstate(state));
	err = state == ADVFS5_LOG_IO ? -EIO : -EUCLEAN;
out:
	kfree(io.buf);
	return err;
}

static void log5_free_all(struct advfs_log5 *l)
{
	struct advfs_log5_blk *b, *next;
	struct advfs_log5_run *r, *nr;
	uint32_t i, j;

	/* Writes that are under way lead here. The last one can still have the
	 * lock when its count is 0. */
	log5_wait_placed(l);
	for (i = 0; i < ADVFS5_LOG_MAX_FLIGHT; i++)
		wait_event(l->wait, !atomic_read(&l->seg[i].bios));
	spin_lock_irq(&l->wait.lock);
	spin_unlock_irq(&l->wait.lock);

	/* After an error there can be blocks that are only in a segment, or
	 * only in the batch */
	list_for_each_entry(b, &l->placing, list)
		l->nr_placed--;
	/* A block that somebody forgot while it was on the way */
	WARN_ON_ONCE(l->nr_placed);
	list_splice_init(&l->placing, &l->pinned);
	for (i = 0; i < ADVFS5_LOG_MAX_FLIGHT; i++) {
		for (j = 0; j < l->seg[i].nr_blk; j++) {
			b = l->seg[i].blk[j];
			list_move_tail(&b->list, &l->pinned);
		}
		log5_seg_free(&l->seg[i]);
	}
	list_for_each_entry(b, &l->batch, batch)
		list_move_tail(&b->list, &l->pinned);
	list_for_each_entry_safe(b, next, &l->pinned, list) {
		/* The disk has something else, and whoever reads the block
		 * next has to see that */
		clear_buffer_uptodate(b->bh);
		list_del_init(&b->batch);
		b->pin = b->refs = 0;
		b->placing = false;
		log5_blk_put(b);
	}
	list_for_each_entry_safe(r, nr, &l->freed, list) {
		list_del(&r->list);
		kfree(r);
	}
	kvfree(l->live);
	l->live = NULL;
}

/* Whether the log can be where the volume header says, and buffers be used */
static bool log5_check_place(const struct advfs_log5 *l, uint64_t len,
    uint32_t unit)
{
	uint64_t size = bdev_nr_bytes(l->vol->bdev);
	uint32_t i;

	if ((unit != 4096 && unit != 16384 && unit != 65536) ||
	    (l->blk_size != 4096 && l->blk_size != 16384 &&
	    l->blk_size != 65536))
		return false;
	if (l->start % unit || len % unit || l->start > size ||
	    len > size - l->start)
		return false;
	for (i = 1; i <= l->sbi->max_vd_index; i++) {
		struct advfs_volume *vol = advfs_extent_volume(l->sbi, i);

		/* log5_forget() has to find what others have read */
		if (vol && vol->bdev &&
		    WARN_ON_ONCE(block_size(vol->bdev) != l->blk_size))
			return false;
	}
	return true;
}

/* A torn write of a segment would damage the one before it */
static bool log5_right_sectors(const struct advfs_log5 *l)
{
	const unsigned int size = bdev_physical_block_size(l->vol->bdev);

	if (size <= l->geo.unit * ADVFS5_LOG_PGSZ)
		return true;
	pr_err("the physical sectors have %u bytes, more than the journal is made for, so only a read-only mount is possible\n",
	    l->sbi->sb->s_id, size);
	return false;
}

int advfs_log5_open(struct advfs_sb_info *sbi, struct advfs_log5 *l,
    const uint8_t uuid[16], struct advfs_volume *vol, uint64_t start,
    uint64_t len, uint32_t unit, uint32_t blk_size, bool read_only)
{
	int i, err;

	memset(l, 0, sizeof(*l));
	l->sbi = sbi;
	l->vol = vol;
	l->start = start;
	l->end = start + len;
	l->blk_size = blk_size;
	l->read_only = read_only;
	l->geo.unit = unit / ADVFS5_LOG_PGSZ;
	mutex_init(&l->lock);
	mutex_init(&l->tail_lock);
	init_waitqueue_head(&l->wait);
	INIT_LIST_HEAD(&l->batch);
	INIT_LIST_HEAD(&l->pinned);
	INIT_LIST_HEAD(&l->placing);
	INIT_LIST_HEAD(&l->freed);
	INIT_DELAYED_WORK(&l->batch_work, log5_batch_work);
	INIT_DELAYED_WORK(&l->tail_work, log5_tail_work);
	for (i = 0; i < ADVFS5_LOG_MAX_FLIGHT; i++)
		l->seg[i].log = l;

	if (!log5_check_place(l, len, unit)) {
		pr_err("the journal has an impossible place or size, run fsck\n",
		    sbi->sb->s_id);
		return -EUCLEAN;
	}
	/* A mount can have all of it in memory */
	if (len > LOG_MAX) {
		pr_err("the journal has %llu MiB, and more than %llu are not supported\n",
		    sbi->sb->s_id, (unsigned long long)len >> 20,
		    LOG_MAX >> 20);
		return -EFBIG;
	}
	memcpy(l->geo.uuid, uuid, sizeof(l->geo.uuid));
	len /= ADVFS5_LOG_PGSZ;
	if (len < 6ULL * l->geo.unit) {
		pr_err("the journal has only %llu pages, run fsck\n",
		    sbi->sb->s_id, (unsigned long long)len);
		return -EUCLEAN;
	}
	l->geo.ring = (uint32_t)len - 2 * l->geo.unit;
	if (bdev_logical_block_size(vol->bdev) > ADVFS5_LOG_PGSZ) {
		pr_err("the journal has pages of %u bytes, but the device has sectors of %u\n",
		    sbi->sb->s_id, ADVFS5_LOG_PGSZ,
		    bdev_logical_block_size(vol->bdev));
		return -EINVAL;
	}
	if (!read_only && !log5_right_sectors(l))
		return -EINVAL;

	err = log5_recover(l);
	if (err) {
		cancel_delayed_work_sync(&l->tail_work);
		log5_free_all(l);
	}
	return err;
}

/* Write what the replay of a read-only mount has kept in memory */
static int log5_place_replayed(struct advfs_log5 *l)
{
	struct advfs_log5_blk *b, *next;
	struct blk_plug plug;
	int err;

	mutex_lock(&l->lock);
	blk_start_plug(&plug);
	list_for_each_entry_safe(b, next, &l->pinned, list)
		log5_place(l, b);
	blk_finish_plug(&plug);
	log5_wait_placed(l);
	err = log5_failed(l) || log5_flush(l, NULL) ? -EIO : 0;
	list_for_each_entry_safe(b, next, &l->placing, list) {
		b->placing = false;
		l->nr_placed--;
		if (err) {
			/* Only the memory is known to be right */
			list_move_tail(&b->list, &l->pinned);
			continue;
		}
		b->pin = 0;
		list_del_init(&b->list);
		log5_blk_put(b);
	}
	mutex_unlock(&l->lock);
	return err;
}

int advfs_log5_make_writable(struct advfs_log5 *l)
{
	struct advfs5_log_anchor a;
	struct advfs5_log_scan scan;
	int err, first;

	if (!log5_right_sectors(l))
		return -EINVAL;
	err = log5_scan_again(l, &scan);
	if (err)
		return err;
	/* The same as in log5_recover(), with blocks that are in memory */
	first = advfs5_run_recover(&scan, &a);
	/* Another try can find them, or one of them */
	l->mark.generation = scan.anchor.generation;
	l->mark.tried = a.generation;
	if (blkdev_issue_flush(l->vol->bdev) ||
	    log5_write_anchors(l, &l->geo, &a, first))
		return -EIO;
	err = log5_place_replayed(l);
	if (err)
		return err;
	err = log5_begin(l, &scan, &a);
	if (err) {
		cancel_delayed_work_sync(&l->tail_work);
		return err;
	}
	l->read_only = false;
	return 0;
}

int advfs_log5_close(struct advfs_log5 *l)
{
	int err = 0;

	if (!l->read_only && !l->quiet) {
		cancel_delayed_work_sync(&l->batch_work);
		err = advfs_log5_force(l);
		cancel_delayed_work_sync(&l->tail_work);
		if (!err) {
			mutex_lock(&l->tail_lock);
			err = log5_checkpoint(l, true);
			mutex_lock(&l->lock);
			if (!err)
				err = log5_anchors(l, 0, true);
			mutex_unlock(&l->lock);
			mutex_unlock(&l->tail_lock);
		}
	}
	log5_free_all(l);
	return err;
}
