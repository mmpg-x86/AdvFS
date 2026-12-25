// SPDX-License-Identifier: GPL-2.0-only
/*
 * log5.c -- a model of the log of version 5, see README.md
 *
 * One thread, one volume, blocks of 4 KiB, and one open batch. The code of the
 * module makes and reads the log (lib/advfs/advfs5_log.c), and it says what may
 * be written when (lib/advfs/advfs5_run.c). Here are the blocks and the writes.
 */
#include "log5.h"

#ifndef BUG
#define BUG 0			/* see mutants.sh */
#endif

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

static struct log5 logs[2];
struct log5 *const log5_main = &logs[0], *const log5_other = &logs[1];

uint32_t max_live = MAX_LIVE;

static uint8_t pages_mem[MAX_RING][PG];

/* The pages for a segment. What was in them has to be overwritten. */
static uint8_t **seg_pages(void)
{
	static uint8_t *page[MAX_RING];
	int i;

	for (i = 0; i < MAX_RING; i++)
		page[i] = pages_mem[i];
	memset(pages_mem, 0xAA, sizeof(pages_mem));
	return page;
}

static void write_anchors(const struct advfs5_log_geo *g,
    const struct advfs5_log_anchor *a, int first)
{
	uint8_t sector[512];
	int i;

	for (i = 0; i < (BUG == 11 ? 1 : 2); i++) {
		int which = i ? !first : first;

		advfs5_log_anchor_fill(sector, g, which, a);
		trace("anchor %c: generation %llu epoch %llu tail %llu at %u"
		    "%s\n", 'A' + which, (unsigned long long)a->generation,
		    (unsigned long long)a->epoch,
		    (unsigned long long)a->tail_seq, a->tail_pos,
		    a->clean ? " clean" : "");
		io_wait(io_write(advfs5_log_anchor_off(g, which), sector,
		    sizeof(sector), IO_FUA));
	}
}

/* need is as in advfs5_run_anchor() */
static void new_anchors(struct log5 *l, uint64_t need, bool clean)
{
	struct advfs5_log_anchor a;

	advfs5_run_anchor(&l->r, need, clean, &a);
	write_anchors(&l->r.geo, &a, 0);
	advfs5_run_anchor_done(&l->r, &a);
}

/* The next segment of the log. t->s has the transactions. */
static void write_segment(struct log5 *l, struct segment *t,
    struct advfs5_log_build *b, int flags)
{
	const struct advfs5_log_geo *g = &l->r.geo;
	struct advfs5_log_seg *s = &t->s;
	uint32_t first;

	advfs5_run_next(&l->r, s);
	if (BUG == 15)
		s->prev_crc = 0;
	CHECK(advfs5_log_finish(b, g, l->r.epoch, s));
	advfs5_run_add(&l->r, s);
	trace("segment %llu: %u pages at %u, transactions %llu to %llu, "
	    "%u records, durable up to %llu\n", (unsigned long long)s->seq,
	    s->pages, s->pos, (unsigned long long)s->first_txn,
	    (unsigned long long)s->last_txn, s->recs,
	    (unsigned long long)s->durable_seq);
	first = s->pages < g->ring - s->pos ? s->pages : g->ring - s->pos;
	t->io[0] = io_write(advfs5_log_ring_off(g, s->pos), pages_mem,
	    first * PG, flags);
	t->io[1] = first == s->pages ? -1 :
	    io_write(advfs5_log_ring_off(g, 0), pages_mem[first],
	    (s->pages - first) * PG, IO_FUA);
}

/* ------------------------------------------------------------------ */
/* Recovery                                                           */
/* ------------------------------------------------------------------ */

static struct advfs5_log_blk *get_block(void *ctx, uint32_t vd, uint64_t blk)
{
	struct advfs5_log_blk *b = ctx;

	return vd == 1 && blk < NBLK ? &b[blk] : NULL;
}

static uint8_t replay_mem[NBLK][BLKSZ];
static struct advfs5_log_blk replay_blk[NBLK];

/* Steps 6 and 7: put the blocks together */
static int replay(const struct advfs5_log_geo *g, const struct log5_scan *s)
{
	enum advfs5_log_state state;
	int b;

	for (b = 0; b < NBLK; b++)
		replay_blk[b] = (struct advfs5_log_blk){ .data = replay_mem[b] };
	state = advfs5_log_replay(log_io(), g, &s->scan, BLKSZ, get_block,
	    replay_blk);
	if (state != ADVFS5_LOG_OK) {
		trace("replay: %s\n", advfs5_log_strstate(state));
		return -EUCLEAN;
	}
	return 0;
}

/* Step 8: write them to their place */
static void place_all(const struct advfs5_log_geo *g)
{
	int b;

	for (b = 0; b < NBLK; b++) {
		const struct advfs5_log_blk *k = &replay_blk[b];

		if (!k->base)
			continue;
		advfs5_blk_seal(k->data, BLKSZ, BUG == 22 ? k->base : k->last);
		trace("replay block %d from segment %llu to %llu\n", b,
		    (unsigned long long)k->base, (unsigned long long)k->last);
		io_wait(io_write(BLK_OFF(g, b), k->data, BLKSZ, 0));
	}
}

/* The first segment and the anchors, after advfs5_run_start() */
static void start_epoch(struct log5 *l, uint64_t txn)
{
	struct segment *t = &l->live[l->r.next_seq % MAX_LIVE];
	struct advfs5_log_build b;

	memset(t, 0, sizeof(*t));
	t->s.first_txn = t->s.last_txn = txn;
	advfs5_log_begin(&b, seg_pages(), l->r.geo.max_seg);
	write_segment(l, t, &b, BUG == 3 ? 0 : IO_FUA);
	io_wait(t->io[0]);
	if (t->io[1] >= 0)
		io_wait(t->io[1]);
	advfs5_run_done(&l->r, t->s.seq);
	new_anchors(l, 0, false);
}

int log5_mount(struct log5 *l, const struct advfs5_log_geo *g, bool read_only,
    uint64_t *last_txn)
{
	struct advfs5_log_anchor a;
	int err, b, first;

	CHECK(!read_only);
	err = log5_scan(g, &log5_mounted);
	if (!err)
		err = replay(g, &log5_mounted);
	if (err)
		return err;
	*last_txn = log5_mounted.scan.last.last_txn;
	trace("mount: anchor %c, segments %llu to %llu\n", 'A' + log5_mounted.scan.best,
	    (unsigned long long)log5_mounted.seg[0].seq,
	    (unsigned long long)log5_mounted.scan.last.seq);

	/* What was read can be only in the cache of the device */
	if (BUG != 20)
		io_flush(1);
	first = advfs5_run_recover(&log5_mounted.scan, &a);
	if (BUG == 18)
		first = !first;
	if (BUG != 4 || !log5_mounted.scan.valid[0] || !log5_mounted.scan.valid[1])
		write_anchors(g, &a, first);
	else
		a.generation--;

	place_all(g);
	if (BUG != 5)
		io_flush(1);

	memset(l, 0, sizeof(*l));
	advfs5_run_after(&l->r, g, &log5_mounted.scan, &a, l->seg, max_live);
	if (BUG == 6)
		l->r.epoch--;
	start_epoch(l, *last_txn);
	for (b = 0; b < NBLK; b++)
		io_read(BLK_OFF(g, b), l->blk[b].mem, BLKSZ);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Writing                                                            */
/* ------------------------------------------------------------------ */

static bool room(const struct log5 *l)
{
	return BUG == 7 ? l->r.geo.ring - l->r.used >= l->r.geo.max_seg :
	    advfs5_run_room(&l->r);
}

/* Segment t is durable, and all before it */
static void segment_durable(struct log5 *l, const struct segment *t)
{
	int b;

	for (b = 0; b < NBLK; b++) {
		if (t->whole >> b & 1)
			l->blk[b].pin = t->s.seq;
		else if (t->freed >> b & 1)
			l->blk[b].pin = 0;
	}
}

/* See what has arrived */
void log5_poll(struct log5 *l)
{
	uint64_t seq, next = l->r.durable_seq + 1;
	int b, i;

	for (seq = next; seq < l->r.next_seq; seq++) {
		struct segment *t = &l->live[seq % MAX_LIVE];

		for (i = 0; i < 2; i++)
			if (t->io[i] >= 0 && io_done(t->io[i]))
				t->io[i] = -1;
		if (t->io[0] < 0 && t->io[1] < 0)
			advfs5_run_done(&l->r, seq);
	}
	for (; next <= l->r.durable_seq; next++)
		segment_durable(l, &l->live[next % MAX_LIVE]);
	for (b = 0; b < NBLK; b++) {
		if (l->blk[b].placing == 1 && io_done(l->blk[b].place_io))
			l->blk[b].placing = 2;
	}
}

static void wait_segment(struct log5 *l, uint64_t seq)
{
	while (l->r.durable_seq < seq) {
		struct segment *s = &l->live[(l->r.durable_seq + 1) %
		    MAX_LIVE];
		int i;

		for (i = 0; i < 2; i++)
			if (s->io[i] >= 0)
				io_wait(s->io[i]);
		log5_poll(l);
	}
}

/* If that is allowed now */
void log5_place(struct log5 *l, int b)
{
	struct block *k = &l->blk[b];

	log5_poll(l);
	if (!k->meta || !k->pin || k->open || k->placing == 1)
		return;
	if (!advfs5_run_may_place(&l->r, k->last) && BUG != 8 &&
	    (BUG != 16 || k->last > l->r.durable_seq))
		return;
	trace("block %d to its place, up to segment %llu\n", b,
	    (unsigned long long)k->last);
	advfs5_blk_seal(k->mem, BLKSZ, k->last);
	k->place_seq = k->last;
	k->placing = 1;
	/* A change from now on needs the whole block again */
	if (BUG != 9)
		k->base = 0;
	k->place_io = io_write(BLK_OFF(&l->r.geo, b), k->mem, BLKSZ, 0);
}

void log5_move_tail(struct log5 *l)
{
	bool flushed[NBLK];
	uint64_t need = 0;
	int b;

	log5_poll(l);
	for (b = 0; b < NBLK; b++)
		flushed[b] = l->blk[b].placing == 2;
	if (BUG != 10)
		io_flush(1);
	if (BUG == 21) {
		log5_poll(l);
		for (b = 0; b < NBLK; b++)
			flushed[b] = l->blk[b].placing == 2;
	}
	l->data_written = false;
	for (b = 0; b < NBLK; b++) {
		struct block *k = &l->blk[b];

		if (flushed[b]) {
			k->placing = 0;
			if (k->pin <= k->place_seq)
				k->pin = 0;
		}
	}
	for (b = 0; b < NBLK; b++)
		if (l->blk[b].pin && (!need || l->blk[b].pin < need))
			need = l->blk[b].pin;
	if ((need ? need : l->r.durable_seq) != l->r.tail_seq)
		new_anchors(l, need, false);
}

/* Nothing is open, so every block can go to its place */
static void make_room(struct log5 *l)
{
	int b;

	wait_segment(l, l->r.next_seq - 1);
	for (b = 0; b < NBLK; b++) {
		if (!advfs5_run_may_place(&l->r, l->blk[b].last)) {
			new_anchors(l, l->r.tail_seq, false);
			break;
		}
	}
	for (b = 0; b < NBLK; b++) {
		if (l->blk[b].placing == 1) {
			io_wait(l->blk[b].place_io);
			log5_poll(l);
		}
		log5_place(l, b);
	}
	for (b = 0; b < NBLK; b++)
		if (l->blk[b].placing == 1)
			io_wait(l->blk[b].place_io);
	log5_move_tail(l);
	CHECK(room(l));
}

/* The most bytes that the records of a block can have */
#define MAX_REC		advfs5_log_whole_len(BLKSZ)

void log5_begin(struct log5 *l, uint64_t txn, int nblk)
{
	int b, n = nblk;

	for (b = 0; b < NBLK; b++)
		n += l->blk[b].open;
	if (l->open && advfs5_log_pages(&l->r.geo, sizeof(advfs5_seg_t) +
	    n * MAX_REC) > l->r.geo.max_seg)
		log5_commit(l);
	if (!l->open) {
		if (!room(l))
			make_room(l);
		l->open = true;
		l->open_first = txn;
	}
	l->open_last = txn;
}

void log5_change(struct log5 *l, int b, unsigned int off, const void *p,
    unsigned int len)
{
	struct block *k = &l->blk[b];
	unsigned int i;

	CHECK(l->open && k->meta && off >= BLK_HDR && off + len <= BLKSZ);
	memcpy(k->mem + off, p, len);
	k->open = true;
	for (i = off / GRAIN; i <= (off + len - 1) / GRAIN; i++)
		k->changed[i / 64] |= 1ULL << (i % 64);
}

void log5_new(struct log5 *l, int b)
{
	const struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_CELLS };
	struct block *k = &l->blk[b];

	CHECK(l->open && !k->meta);
	advfs5_blk_init(k->mem, BLKSZ, l->r.geo.uuid, advfs5_addr(1, b), &owner);
	k->meta = k->open = k->whole = true;
	k->base = 0;
}

void log5_free(struct log5 *l, int b)
{
	struct block *k = &l->blk[b];

	CHECK(l->open);
	k->meta = k->open = k->whole = false;
	k->freed = true;
	k->base = 0;
	memset(k->changed, 0, sizeof(k->changed));
}

bool log5_free_for_data(const struct log5 *l, int b)
{
	const struct block *k = &l->blk[b];

	if (k->meta || k->freed || k->placing)
		return false;
	return advfs5_run_may_reuse(&l->r, k->free_seq, k->last) ||
	    BUG == 12 || (BUG == 19 && k->free_seq <= l->r.durable_seq &&
	    k->last < l->r.tail_seq);
}

/* File data go to their place before the transaction that shows them */
void log5_data(struct log5 *l, int b, const void *p)
{
	CHECK(log5_free_for_data(l, b) || BUG);
	io_wait(io_write(BLK_OFF(&l->r.geo, b), p, BLKSZ, 0));
	l->data_written = true;
}

static bool is_changed(const struct block *k, unsigned int i)
{
	return k->changed[i / 64] >> (i % 64) & 1;
}

void log5_commit(struct log5 *l)
{
	struct advfs5_log_build build;
	struct segment *s;
	uint64_t seq;
	unsigned int i, j;
	int b, flags;

	if (!l->open)
		return;
	log5_poll(l);
	while (BUG != 13 && !advfs5_run_may_write(&l->r))
		wait_segment(l, l->r.durable_seq + 1);

	seq = l->r.next_seq;
	s = &l->live[seq % MAX_LIVE];
	memset(s, 0, sizeof(*s));
	s->s.first_txn = l->open_first;
	s->s.last_txn = l->open_last;
	advfs5_log_begin(&build, seg_pages(), l->r.geo.max_seg);

	for (b = 0; b < NBLK; b++) {
		struct block *k = &l->blk[b];
		unsigned int n = 0, runs = 0;

		if (k->freed) {
			s->freed |= 1ULL << b;
			k->free_seq = seq;
			k->freed = false;
		}
		if (!k->open)
			continue;
		for (i = 0; i < BLKSZ / GRAIN; i++) {
			n += is_changed(k, i);
			runs += is_changed(k, i) && !(i && is_changed(k, i - 1));
		}
		advfs5_blk_seal(k->mem, BLKSZ, seq);
		if (k->whole || !k->base ||
		    n * GRAIN + runs * 40 > BLKSZ / 2) {
			CHECK(advfs5_log_add_whole(&build, 1, b, k->mem,
			    BLKSZ));
			k->base = seq;
			s->whole |= 1ULL << b;
		} else for (i = 0; i < BLKSZ / GRAIN; i = j) {
			for (j = i; j < BLKSZ / GRAIN && is_changed(k, j); j++)
				;
			if (j == i) {
				j++;
				continue;
			}
			CHECK(advfs5_log_add_piece(&build, 1, b, k->base,
			    i * GRAIN, k->mem + i * GRAIN, (j - i) * GRAIN));
		}
		k->last = seq;
		k->open = k->whole = false;
		memset(k->changed, 0, sizeof(k->changed));
	}

	flags = IO_FUA;
	if (l->data_written && BUG != 14)
		flags |= IO_PREFLUSH;
	l->data_written = false;
	write_segment(l, s, &build, flags);
	l->open = false;
}

void log5_sync(struct log5 *l)
{
	log5_commit(l);
	wait_segment(l, l->r.next_seq - 1);
}

void log5_unmount(struct log5 *l)
{
	log5_sync(l);
	make_room(l);
	CHECK(l->r.tail_seq == l->r.durable_seq);
	new_anchors(l, 0, true);
}

/* ------------------------------------------------------------------ */
/* The rest of log5.h                                                 */
/* ------------------------------------------------------------------ */

const bool log5_is_module = false;

void log5_read(struct log5 *l, int b, void *buf)
{
	io_read(BLK_OFF(&l->r.geo, b), buf, BLKSZ);
}

bool log5_has_failed(const struct log5 *l)
{
	(void)l;
	return false;
}

void log5_abandon(void)
{
}

void log5_set_block(struct log5 *l, int b, bool used, bool meta)
{
	l->blk[b].meta = used && meta;
}

uint64_t log5_next_seq(const struct log5 *l)
{
	return l->r.next_seq;
}

uint64_t log5_durable_txn(const struct log5 *l)
{
	return l->r.durable_txn;
}

void log5_end(struct log5 *l)
{
	(void)l;
}

bool log5_free_for_meta(const struct log5 *l, int b)
{
	return !l->blk[b].meta;
}
