// SPDX-License-Identifier: GPL-2.0-only
/*
 * sim.c -- random histories with power cuts for the model in log5.c, see
 * README.md
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "advfs/ods_endian.h"
#include "log5.h"

int verbose;
static uint64_t rng, seed;
static jmp_buf crashed;

void trace(const char *fmt, ...)
{
	va_list ap;

	if (!verbose)
		return;
	va_start(ap, fmt);
	printf("    ");
	vprintf(fmt, ap);
	va_end(ap);
}

static uint64_t mix(uint64_t x)
{
	x ^= x >> 30;
	x *= 0xBF58476D1CE4E5B9ULL;
	x ^= x >> 27;
	x *= 0x94D049BB133111EBULL;
	return x ^ x >> 31;
}

uint32_t rnd(uint32_t n)
{
	rng += 0x9E3779B97F4A7C15ULL;
	return mix(rng) % n;
}

/* ------------------------------------------------------------------ */
/* The device                                                         */
/* ------------------------------------------------------------------ */

#define MAX_DEV		((MAX_RING + 64ULL) * PG + NBLK * BLKSZ)
#define MAX_OPS		4096

struct op {
	int id;
	bool arrived;			/* it is in the cache */
	bool flushing;
	int flags;
	uint64_t off;
	size_t len;
	uint8_t *data;
};

static uint8_t disk[MAX_DEV], copy[MAX_DEV], before[MAX_DEV];
static struct op ops[MAX_OPS];		/* that are not durable, by age */
static int nr_ops, next_id;
static uint32_t sector, physical;	/* bytes */
static bool garbage;			/* a torn sector has any contents */
static struct advfs5_log_geo geo;
static uint64_t dev_len;
int split = NBLK;
static uint64_t bad_at = -1;		/* a physical sector of the log that
					 * cannot be read, -1: none */
static long steps, crash_at;		/* 0: never */

static struct counts {
	long mounts, segments, refused, limit, one_anchor;
	long different, resets;
} count;

static void drop(int i)
{
	free(ops[i].data);
	memmove(&ops[i], &ops[i + 1], (--nr_ops - i) * sizeof(ops[0]));
}

/* A write makes a sector good again */
static void written(uint64_t off, size_t len)
{
	if (bad_at != -1ULL && off < bad_at + physical && bad_at < off + len)
		bad_at = -1;
}

static void apply(int i)
{
	written(ops[i].off, ops[i].len);
	memcpy(disk + ops[i].off, ops[i].data, ops[i].len);
	drop(i);
}

static bool overlaps(const struct op *a, uint64_t off, size_t len)
{
	return a->off < off + len && off < a->off + a->len;
}

/* The power is gone. Each write is on the disk, or lost, or parts of it are. */
static void power_cut(void)
{
	while (nr_ops) {
		struct op *o = &ops[0];
		uint32_t how = rnd(4);
		uint64_t at, n;

		trace("  lost power: write of %zu at %llu%s: %s\n", o->len,
		    (unsigned long long)o->off, o->arrived ? " in the cache" :
		    "", how == 0 ? "lost" : how == 1 ? "there" : "torn");
		if (how == 0) {
			drop(0);
			continue;
		}
		if (how == 1) {
			apply(0);
			continue;
		}
		written(o->off, o->len);
		for (at = 0; at < o->len; at += n) {
			n = o->len - at < sector ? o->len - at : sector;
			if (rnd(2))
				memcpy(disk + o->off + at, o->data + at, n);
		}
		/* The log has physical sectors for itself, the blocks do not */
		if (garbage && o->off < BLK_OFF(&geo, 0) && rnd(2)) {
			at = o->off + rnd(o->len);
			at -= at % physical;
			if (rnd(2)) {
				trace("  cannot be read: %u at %llu\n",
				    physical, (unsigned long long)at);
				bad_at = at;
			}
			for (n = 0; n < physical; n++)
				disk[at + n] = rnd(256);
		}
		drop(0);
	}
}

/*
 * The computer is gone, but the drive goes on with what it has. Writes that were
 * under way are in its cache, or not, or parts of them are. That is so with FUA
 * too, if the drive does not have it and gets a flush after the write.
 */
static void reset(void)
{
	int i, n = nr_ops;

	for (i = 0; i < n; i++) {
		struct op *o = &ops[i];
		uint32_t how = rnd(4), len;
		uint64_t at;

		if (o->arrived)
			continue;
		trace("  reset: write of %zu at %llu: %s\n", o->len,
		    (unsigned long long)o->off, how == 0 ? "lost" :
		    how == 1 ? "there" : "torn");
		if (how == 1) {
			o->arrived = true;
			continue;
		}
		/* Each sector that is there is a write of its own */
		for (at = 0; how && at < o->len; at += len) {
			len = o->len - at < sector ? o->len - at : sector;
			if (rnd(2) || nr_ops == MAX_OPS)
				continue;
			ops[nr_ops] = (struct op){ .id = ++next_id,
				.arrived = true, .off = o->off + at,
				.len = len, .data = malloc(len) };
			memcpy(ops[nr_ops++].data, o->data + at, len);
		}
		drop(i--);
		n--;
	}
}

static void crash(void)
{
	if (rnd(3)) {
		power_cut();
	} else {
		reset();
		count.resets++;
	}
}

void sim_crashed(void)
{
	longjmp(crashed, 1);
}

static void step(void)
{
	if (++steps == crash_at) {
		trace("CRASH\n");
		crash();
		log5_abandon();
		sim_crashed();
	}
}

/* A write arrives. With FUA it is durable then, and so is what it covers. */
static void arrive(int i)
{
	int k;

	ops[i].arrived = true;
	if (!(ops[i].flags & IO_FUA))
		return;
	for (k = 0; k < i; k++) {
		if (ops[k].arrived && overlaps(&ops[k], ops[i].off,
		    ops[i].len)) {
			apply(k--);
			i--;
		}
	}
	apply(i);
}

static int find(int id)
{
	int i;

	for (i = 0; i < nr_ops; i++)
		if (ops[i].id == id)
			return i;
	return -1;
}

static int io_vd(uint64_t off)
{
	return off < BLK_OFF(&geo, split) ? 1 : 2;
}

int io_write(uint64_t off, const void *buf, size_t len, int flags)
{
	struct op *o;
	int i;

	if (flags & IO_PREFLUSH)
		io_flush(io_vd(off));
	if (off + len > dev_len || off % 512 || len % 512 || nr_ops == MAX_OPS) {
		printf("seed %llu: impossible write\n",
		    (unsigned long long)seed);
		abort();
	}
	for (i = 0; i < nr_ops; i++) {
		if (!ops[i].arrived && overlaps(&ops[i], off, len)) {
			printf("seed %llu: two writes at a time\n",
			    (unsigned long long)seed);
			abort();
		}
	}
	o = &ops[nr_ops++];
	*o = (struct op){ .id = ++next_id, .flags = flags, .off = off,
		.len = len, .data = malloc(len) };
	memcpy(o->data, buf, len);
	i = o->id;
	step();
	return i;
}

int io_write_count(void)
{
	return next_id;
}

bool io_done(int id)
{
	int i = find(id);

	return i < 0 || ops[i].arrived;
}

bool io_durable(int id)
{
	return find(id) < 0;
}

bool io_all_placed(void)
{
	int i;

	for (i = 0; i < nr_ops; i++)
		if (ops[i].off >= BLK_OFF(&geo, 0))
			return false;
	return true;
}

void io_wait(int id)
{
	/* Others can be faster */
	while (!io_done(id)) {
		int i = rnd(nr_ops);

		if (!ops[i].arrived) {
			arrive(i);
			step();
		}
	}
}

bool io_progress(void)
{
	int i, n = 0;

	for (i = 0; i < nr_ops; i++)
		n += !ops[i].arrived;
	if (!n)
		return false;
	n = rnd(n);
	for (i = 0; ops[i].arrived || n--; i++)
		;
	arrive(i);
	step();
	return true;
}

/* Some of the writes that are under way arrive */
static void io_some(int n)
{
	int i;

	for (i = nr_ops - 1; i >= 0; i--)
		if (i < nr_ops && !ops[i].arrived && rnd(n) == 0)
			arrive(i);
}

void io_flush(int vd)
{
	int i;

	step();
	for (i = 0; i < nr_ops; i++)
		ops[i].flushing = ops[i].arrived && io_vd(ops[i].off) == vd;
	/* What arrives now is not a part of it */
	io_some(2);
	for (i = 0; i < nr_ops; i++)
		if (ops[i].flushing)
			apply(i--);
	step();
}

static uint8_t overlay[MAX_RING * PG];
static uint64_t overlay_off;
static size_t overlay_len;

void io_overlay(uint64_t off, const void *buf, size_t len)
{
	CHECK(len <= sizeof(overlay));
	if (len)
		memcpy(overlay, buf, len);
	overlay_off = off;
	overlay_len = len;
}

int io_read(uint64_t off, void *buf, size_t len)
{
	int i;

	if (bad_at != -1ULL && off < bad_at + physical && bad_at < off + len) {
		/* Not if something newer is in the cache */
		for (i = 0; i < nr_ops; i++)
			if (ops[i].arrived && overlaps(&ops[i], bad_at,
			    physical))
				break;
		if (i == nr_ops)
			return -EIO;
	}
	memcpy(buf, disk + off, len);
	for (i = 0; i < nr_ops; i++) {
		const struct op *o = &ops[i];
		uint64_t a = o->off > off ? o->off : off;
		uint64_t e = o->off + o->len < off + len ? o->off + o->len :
		    off + len;

		if (o->arrived && a < e)
			memcpy((uint8_t *)buf + (a - off),
			    o->data + (a - o->off), e - a);
	}
	if (overlay_len && off < overlay_off + overlay_len &&
	    overlay_off < off + len) {
		uint64_t a = overlay_off > off ? overlay_off : off;
		uint64_t e = overlay_off + overlay_len < off + len ?
		    overlay_off + overlay_len : off + len;

		memcpy((uint8_t *)buf + (a - off), overlay + (a - overlay_off),
		    e - a);
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* What has to be there                                               */
/* ------------------------------------------------------------------ */

enum kind { FREE, META, DATA };
enum what { CHANGE, NEW, RELEASE, WRITE_DATA };

struct action {
	uint64_t txn;
	enum what what;
	int b;
	uint32_t off, len;
	uint64_t value;
};

struct state {
	enum kind kind[NBLK];
	uint64_t txn[NBLK];	/* that has changed it last */
	uint8_t c[NBLK][BLKSZ];
};

static struct state base, cur;
static struct action *acts;
static int nr_acts, max_acts;

static void fill(uint8_t *p, uint32_t len, uint64_t value)
{
	uint32_t i;
	uint64_t v;

	for (i = 0; i < len; i += 8) {
		v = mix(value + i);
		memcpy(p + i, &v, 8);
	}
}

static void act(struct state *s, const struct action *a)
{
	s->txn[a->b] = a->txn;
	switch (a->what) {
	case CHANGE:
		fill(s->c[a->b] + a->off, a->len, a->value);
		break;
	case NEW:
		s->kind[a->b] = META;
		memset(s->c[a->b], 0, BLKSZ);
		break;
	case RELEASE:
		s->kind[a->b] = FREE;
		break;
	case WRITE_DATA:
		s->kind[a->b] = DATA;
		fill(s->c[a->b], BLKSZ, a->value);
		break;
	}
}

static void state_at(uint64_t txn, struct state *s)
{
	int i;

	*s = base;
	for (i = 0; i < nr_acts && acts[i].txn <= txn; i++)
		act(s, &acts[i]);
}

static uint64_t next_txn;
static uint64_t nr_values;	/* transactions can be done again, not these */

/* The log makes one itself, soon */
void sim_empty_txn(void)
{
	next_txn++;
}

static void do_act(enum what what, int b, uint32_t off, uint32_t len)
{
	struct action a = { .txn = next_txn, .what = what, .b = b, .off = off,
		.len = len, .value = mix(seed * 1000003 + ++nr_values) };

	if (nr_acts == max_acts) {
		max_acts = max_acts * 2 + 1024;
		acts = realloc(acts, max_acts * sizeof(*acts));
	}
	acts[nr_acts++] = a;
	act(&cur, &a);
	switch (what) {
	case CHANGE:
		log5_change(log5_main, b, off, cur.c[b] + off, len);
		break;
	case NEW:
		log5_new(log5_main, b);
		break;
	case RELEASE:
		log5_free(log5_main, b);
		break;
	case WRITE_DATA:
		log5_data(log5_main, b, cur.c[b]);
		break;
	}
}

/* Does the block have the number of the segment with its last change? */
static bool right_seq(uint64_t seq, uint64_t txn)
{
	const struct log5_scan *s = &log5_mounted;
	int i;

	for (i = 0; i < s->nseg; i++)
		if (s->seg[i].recs && s->seg[i].first_txn <= txn &&
		    txn <= s->seg[i].last_txn)
			return seq == s->seg[i].seq;
	return seq < s->seg[0].seq;
}

/* The result of a failure, NULL if all is as after this transaction */
static const char *compare(struct log5 *l, uint64_t txn)
{
	static struct state want;
	static char msg[200];
	static uint8_t buf[BLKSZ];
	int b;

	state_at(txn, &want);
	for (b = 0; b < NBLK; b++) {
		uint32_t skip = want.kind[b] == META ? BLK_HDR : 0;

		if (want.kind[b] == FREE)
			continue;
		log5_read(l, b, buf);
		if (skip && advfs5_blk_check(buf, BLKSZ, geo.uuid,
		    advfs5_addr(1, b), NULL) != ADVFS5_BLK_OK) {
			snprintf(msg, sizeof(msg), "block %d: checksum", b);
			return msg;
		}
		if (skip && !right_seq(ADVFS_R64(((advfs5_blk_t *)buf)->seq),
		    want.txn[b])) {
			snprintf(msg, sizeof(msg), "block %d: number of the "
			    "segment", b);
			return msg;
		}
		if (memcmp(buf + skip, want.c[b] + skip, BLKSZ - skip)) {
			snprintf(msg, sizeof(msg), "block %d (%s) is not as "
			    "after transaction %llu", b,
			    skip ? "metadata" : "data",
			    (unsigned long long)txn);
			return msg;
		}
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Histories                                                          */
/* ------------------------------------------------------------------ */

static int fail(const char *what, const char *why)
{
	printf("FAIL seed %llu: %s: %s\n", (unsigned long long)seed, what, why);
	return 1;
}

static uint64_t copy_bad;

static void restore(void)
{
	while (nr_ops)
		drop(nr_ops - 1);
	memcpy(disk, copy, dev_len);
	bad_at = copy_bad;
}

/*
 * One recovery on a copy of the device. want is the last transaction that has
 * to be found, or an error.
 */
static int try_mount(const char *what, int want_err, uint64_t want)
{
	uint64_t txn = 0;
	const char *why = NULL;
	long at = crash_at;
	int err;

	bool read_only = log5_is_module && rnd(3) == 0;
	int id = next_id;

	crash_at = 0;
	trace("-- %s%s\n", what, read_only ? ", read-only" : "");
	err = log5_mount(log5_other, &geo, read_only, &txn);
	crash_at = at;
	if (err != want_err)
		why = want_err ? "mounted" : "not mounted";
	else if (!err && txn != want)
		why = "another transaction";
	else if (!err)
		why = compare(log5_other, txn);
	if (read_only && !err)
		log5_unmount(log5_other);
	if (read_only && next_id != id)
		why = "written";
	restore();
	return why ? fail(what, why) : 0;
}

/* Damage that recovery has to find, or to live with */
static int try_damage(const struct log5_scan *s)
{
	int n = rnd(s->nseg);
	const struct advfs5_log_seg *v = &s->seg[n];
	bool known = n == 0 || s->scan.anchor.durable_seq >= v->seq;
	uint32_t page;
	uint64_t at;

	/* Not with log5_scan(), which has to find that out too */
	known = known || log5_is_known(&geo, s->scan.anchor.epoch, v->seq);
	/* That is why there is a limit for the segments under way */
	if (!known && s->nseg - 1 - n >= (int)geo.max_flight)
		return fail("damaged segment", "too many are not known");
	page = rnd(v->pages);
	at = advfs5_log_ring_off(&geo, (v->pos + page) % geo.ring) + rnd(PG);
	if (rnd(2))
		disk[at] ^= 1 << rnd(8);
	else
		bad_at = at - at % physical;
	if (known)
		count.refused++;
	else
		count.limit++;
	return try_mount("damaged segment", known ? -EUCLEAN : 0,
	    known ? 0 : s->seg[n - 1].last_txn);
}

/* low is the last transaction that was durable */
static int check_faults(uint64_t low)
{
	static struct op saved[MAX_OPS];
	static struct log5_scan s;
	uint64_t last, saved_bad = bad_at;
	int w, bad = 0, nr_saved = nr_ops;

	/* What the drive has in its cache gets to the disk for this, and is in
	 * the cache again after it */
	memcpy(before, disk, dev_len);
	memcpy(saved, ops, nr_ops * sizeof(ops[0]));
	for (w = 0; w < nr_ops; w++) {
		written(ops[w].off, ops[w].len);
		memcpy(disk + ops[w].off, ops[w].data, ops[w].len);
	}
	nr_ops = 0;

	memcpy(copy, disk, dev_len);
	copy_bad = bad_at;
	if (log5_scan(&geo, &s)) {
		bad = fail("scan", "no log");
		goto out;
	}
	last = s.seg[s.nseg - 1].last_txn;
	if (last < low || last >= next_txn)
		bad = fail("scan", "wrong transaction");
	for (w = 0; w < 2; w++) {
		if (!s.scan.valid[0] || !s.scan.valid[1])
			break;
		memset(disk + advfs5_log_anchor_off(&geo, w), 0x55, 512);
		count.one_anchor++;
		bad |= try_mount(w ? "anchor B lost" : "anchor A lost", 0,
		    last);
	}
	count.different += !s.scan.same;
	bad |= try_damage(&s);
	restore();
out:
	memcpy(disk, before, dev_len);
	memcpy(ops, saved, nr_saved * sizeof(ops[0]));
	nr_ops = nr_saved;
	bad_at = saved_bad;
	return bad;
}

/* hot: half of the changes are to four blocks that are never freed */
static void transaction(int max_blk, int blocks, int keep, bool hot)
{
	uint64_t used = 0;
	int n = 1 + rnd(max_blk), i, b;

	log5_begin(log5_main, next_txn, n);
	for (i = 0; i < n; i++) {
		b = hot && rnd(2) ? rnd(4) : rnd(blocks);
		if (used >> b & 1)
			continue;
		used |= 1ULL << b;
		if (cur.kind[b] == META && ((hot && b < 4) || rnd(keep))) {
			int k = 1 + rnd(3);

			while (k--) {
				uint32_t off = BLK_HDR + 8 *
				    rnd((BLKSZ - BLK_HDR) / 8);
				uint32_t len = 8 * (1 + rnd(rnd(4) ? 4 : 256));

				if (len > BLKSZ - off)
					len = BLKSZ - off;
				do_act(CHANGE, b, off, len);
			}
		} else if (cur.kind[b] != FREE) {
			do_act(RELEASE, b, 0, 0);
		} else if (b >= 4 && rnd(2) && log5_free_for_data(log5_main, b)) {
			do_act(WRITE_DATA, b, 0, 0);
		} else if (log5_free_for_meta(log5_main, b)) {
			do_act(NEW, b, 0, 0);
			do_act(CHANGE, b, BLK_HDR, BLKSZ - BLK_HDR);
		}
	}
	next_txn++;
	log5_end(log5_main);
}

static int history(void)
{
	static const uint32_t units[] = { 1, 4, 16 };
	/* Steps to a crash: somewhere, in a recovery, at its anchors */
	static const uint32_t ends[] = { 1000, 1000, 30, 8 };
	int mounts = 2 + rnd(8), m, i, max_blk, eager, busy;
	bool tight, few, hot;
	volatile uint64_t low = 0;
	const char *why;
	uint64_t txn;

	memset(&geo, 0, sizeof(geo));
	for (i = 0; i < 16; i++)
		geo.uuid[i] = rnd(256);
	geo.unit = units[rnd(3)];
	geo.ring = 64 + rnd(rnd(4) ? 65 : 450);
	if (geo.unit == 16)
		geo.ring += 64;
	geo.ring -= geo.ring % geo.unit;
	geo.max_seg = geo.ring / 4 / geo.unit * geo.unit;
	tight = rnd(4) == 0;
	if (tight) {
		/* Batches are as large as they can be, and fill the ring */
		geo.unit = units[rnd(2)];
		geo.max_seg = 8;
		geo.ring = 8 * (4 + rnd(5));
	}
	geo.max_flight = 1 + rnd(4);
	max_live = seed % 8 ? MAX_LIVE : 8;
	sector = rnd(2) ? 512 : 4096;
	physical = PG * (rnd(2) ? geo.unit : 1);
	garbage = rnd(2);
	dev_len = BLK_OFF(&geo, NBLK);
	memset(disk, 0xEE, dev_len);
	memset(&base, 0, sizeof(base));
	nr_acts = 0;
	next_txn = 1;
	nr_values = 0;
	max_blk = 1 + rnd(5);
	few = log5_is_module && rnd(2);
	hot = !few || rnd(2);
	split = NBLK;
	if (log5_is_module && rnd(2))
		split = 1 + rnd(few ? 11 : NBLK - 1);
	eager = tight ? 1000 : 1 + rnd(20);
	busy = 1 + rnd(4);
	trace("ring %u, unit %u, largest segment %u, %u at a time, sectors %u "
	    "of %u%s, volume 2 from block %d\n", geo.ring, geo.unit, geo.max_seg, geo.max_flight,
	    sector, physical, garbage ? " with garbage" : "", split);
	crash_at = 0;
	bad_at = -1;
	log5_format(&geo);

	for (m = 0; m < mounts; m++) {
		volatile bool clean = false;
		volatile int phase = 0;
		int n;

		steps = 0;
		crash_at = rnd(8) ? 1 + rnd(ends[rnd(4)]) : 0;
		txn = 0;
		if (setjmp(crashed) == 0) {
			int err = log5_mount(log5_main, &geo, false, &txn);

			if (err)
				return fail("mount", "refused");
			if (txn < low || txn >= next_txn)
				return fail("mount", "wrong transaction");
			why = compare(log5_main, txn);
			if (why)
				return fail("mount", why);
			state_at(txn, &cur);
			base = cur;
			nr_acts = 0;
			next_txn = txn + 1;
			low = txn;
			for (i = 0; i < NBLK; i++)
				log5_set_block(log5_main, i, cur.kind[i] != FREE,
				    cur.kind[i] == META);
			count.mounts++;
			count.segments -= log5_next_seq(log5_main);
			phase = 1;

			n = 1 + rnd(400);
			while (n-- && !log5_has_failed(log5_main)) {
				transaction(max_blk, few ? 12 : NBLK, few ? 2 : 8, hot);
				if (rnd(busy) == 0)
					io_some(3);
				if (rnd(eager) == 0)
					log5_commit(log5_main);
				if (rnd(3 * eager) == 0)
					log5_sync(log5_main);
				if (rnd(tight ? 200 : 3) == 0)
					log5_place(log5_main, rnd(NBLK));
				if (rnd(tight ? 200 : 30) == 0)
					log5_move_tail(log5_main);
				log5_poll(log5_main);
			}
			if (rnd(2)) {
				log5_unmount(log5_main);
				clean = !log5_has_failed(log5_main);
			}
			crash_at = 0;
			crash();
		}
		if (phase == 1) {
			count.segments += log5_next_seq(log5_main);
			low = log5_durable_txn(log5_main);
		}
		if (clean)
			low = next_txn - 1;
		trace("mount %d ends, %llu to %llu\n", m,
		    (unsigned long long)low, (unsigned long long)next_txn - 1);
		if (check_faults(low))
			return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	uint64_t first, last;
	long failed = 0;

	if (argc > 1 && !strcmp(argv[1], "-v")) {
		verbose = 1;
		argc--;
		argv++;
	}
	if (argc < 2) {
		fprintf(stderr, "usage: sim [-v] first-seed [last-seed]\n");
		return 2;
	}
	first = strtoull(argv[1], NULL, 0);
	last = argc > 2 ? strtoull(argv[2], NULL, 0) : first;
	for (seed = first; seed <= last; seed++) {
		rng = mix(seed * 7919 + 1);
		failed += history();
		crash_at = 0;
		while (nr_ops)
			drop(nr_ops - 1);
	}
	printf("%ld mounts, %ld segments, %ld resets, %ld times with different "
	    "anchors, %ld times one anchor lost, damaged segments: %ld refused, "
	    "%ld not known, %ld failures\n", count.mounts, count.segments,
	    count.resets, count.different, count.one_anchor, count.refused,
	    count.limit, failed);
	return failed != 0;
}
