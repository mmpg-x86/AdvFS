/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_log.c -- find and replay the segments of a log
 *
 * Input: the form of the log, segments with records, then damage. After each damage
 * the checksums of its page can be repaired, or those of all segments with the numbers
 * that lead from one to the next, so that only the contents are wrong.
 *
 * A log without damage has to give just the blocks that went into it. A log that is
 * taken, also a damaged one, has to be good for the next mount too.
 */

#include "advfs/ods5.h"
#include "advfs/ods_endian.h"
#include "advfs5_crc.h"
#include "advfs5_log.h"
#include "advfs5_run.h"
#include "fuzz.h"

#define PG		ADVFS5_LOG_PGSZ
#define PAYLOAD		(PG - sizeof(advfs5_logpg_t))
#define BLKS		8U
#define FIRST_BLK	100U
#define MAX_SEGS	40U
#define MAX_RING	256U

struct blk {
	struct advfs5_log_blk	b;
};

struct state {
	struct advfs5_log_geo	g;
	uint8_t			*disk;	/* anchor A, the ring, anchor B */
	uint32_t		blk_size;
	uint64_t		epoch, reads;
	uint32_t		bad[2];	/* pages that cannot be read */
	int			bad_err[2];
	struct {
		uint32_t	pos, pages;
	}			seg[MAX_SEGS];
	uint32_t		segs;
	struct blk		got[BLKS], model[BLKS];
};

static uint8_t *
ring_page(struct state *s, uint32_t pos)
{
	return s->disk + advfs5_log_ring_off(&s->g, pos % s->g.ring);
}

static uint64_t
log_size(const struct state *s)
{
	return ((uint64_t)s->g.ring + 2U * s->g.unit) * PG;
}

static int
log_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	struct state *s = ctx;
	uint32_t i;

	FUZZ_CHECK(off % PG == 0 && len % PG == 0 && len != 0);
	FUZZ_CHECK(off + len <= log_size(s));
	s->reads++;
	for (i = 0; i < 2; i++)
		if (s->bad_err[i] && s->bad[i] >= off / PG &&
		    s->bad[i] < (off + len) / PG)
			return s->bad_err[i];
	memcpy(buf, s->disk + off, len);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Making a log                                                       */
/* ------------------------------------------------------------------ */

/* Records for the segment, and what they do to the model */
static void
add_records(struct state *s, struct fuzz_in *in, struct advfs5_log_build *b,
    uint64_t seq, uint64_t tail, uint8_t *work)
{
	uint32_t n = fuzz_u8(in) % 12, i;

	while (n--) {
		uint8_t what = fuzz_u8(in);
		struct blk *m = &s->model[what % BLKS];
		uint32_t off = fuzz_u8(in) * 8U * (s->blk_size / 4096U);
		uint32_t len = 8U * (1U + fuzz_u8(in));
		uint64_t base = m->b.base;

		for (i = 0; i < 16; i++)
			work[i] = (uint8_t)(what + i * 7U + seq);
		if (what & 0x40 || (base == 0 && !(what & 0x20))) {
			memset(work + 16, what, s->blk_size - 16);
			if (!advfs5_log_add_whole(b, 1, FIRST_BLK + what % BLKS,
			    work, s->blk_size))
				continue;
			memcpy(m->b.data, work, s->blk_size);
			m->b.base = m->b.last = seq;
			continue;
		}
		off %= s->blk_size;
		if (len > s->blk_size - off)
			len = s->blk_size - off;
		memset(work + 16, what, len > 16 ? len - 16 : 0);
		/* This one is in its place already */
		if (base == 0)
			base = tail - 1;
		if (!advfs5_log_add_piece(b, 1, FIRST_BLK + what % BLKS, base,
		    off, work, len))
			continue;
		if (base >= tail) {
			memcpy(m->b.data + off, work, len);
			m->b.last = seq;
		}
	}
}

static void
write_anchor(struct state *s, int which, const struct advfs5_log_anchor *a)
{
	uint8_t *p = s->disk + advfs5_log_anchor_off(&s->g, which);

	memset(p, 0, PG);
	advfs5_log_anchor_fill(p, &s->g, which, a);
}

static bool
write_segment(struct state *s, struct advfs5_log_build *b, uint8_t **page,
    uint64_t epoch, struct advfs5_log_seg *seg)
{
	uint32_t i;

	if (!advfs5_log_finish(b, &s->g, epoch, seg))
		return false;
	for (i = 0; i < seg->pages; i++)
		memcpy(ring_page(s, seg->pos + i), page[i], PG);
	return true;
}

/* The first segment at the tail, and more behind it. Returns the anchor. */
static struct advfs5_log_anchor
make_log(struct state *s, struct fuzz_in *in, uint8_t **page, uint8_t *work)
{
	struct advfs5_log_anchor a = { 0 };
	struct advfs5_log_seg seg = { 0 };
	struct advfs5_log_build b;
	uint32_t n = 1 + fuzz_u8(in) % MAX_SEGS, used = 0;
	uint64_t durable;

	s->epoch = 1 + fuzz_u8(in);
	a.generation = 1 + fuzz_u8(in);
	a.epoch = s->epoch;
	a.tail_seq = 2 + fuzz_u16(in);
	a.tail_pos = fuzz_u8(in) % (s->g.ring / s->g.unit) * s->g.unit;
	seg.seq = a.tail_seq;
	seg.pos = a.tail_pos;
	durable = seg.seq - 1;
	while (n--) {
		seg.first_txn = seg.last_txn + 1;
		seg.last_txn += 3;
		seg.durable_seq = durable;
		if (s->g.ring - used < s->g.max_seg + s->g.unit)
			break;
		advfs5_log_begin(&b, page, s->g.max_seg);
		add_records(s, in, &b, seg.seq, a.tail_seq, work);
		FUZZ_CHECK(write_segment(s, &b, page, s->epoch, &seg));
		s->seg[s->segs].pos = seg.pos;
		s->seg[s->segs++].pages = seg.pages;
		used += seg.pages;
		seg.prev_crc = seg.crc;
		seg.pos = (seg.pos + seg.pages) % s->g.ring;
		/* All but the last ones are durable when the next one is made */
		if (seg.seq - durable >= s->g.max_flight || fuzz_u8(in) & 1)
			durable = seg.seq;
		seg.seq++;
	}
	a.durable_seq = seg.seq - 1 - fuzz_u8(in) % (seg.seq - a.tail_seq);
	n = fuzz_u8(in);
	/* An unmount sets the mark, and all is durable then */
	a.clean = n & 2 && a.durable_seq == seg.seq - 1;
	write_anchor(s, 0, &a);
	a.generation -= n & 1;
	write_anchor(s, 1, &a);
	return a;
}

/* ------------------------------------------------------------------ */
/* Damage                                                             */
/* ------------------------------------------------------------------ */

static uint32_t
seal_page(uint8_t *pg)
{
	advfs5_logpg_t *p = (advfs5_logpg_t *)pg;

	p->crc32c = ADVFS_W32(advfs5_crc32c_hole(pg, PG,
	    offsetof(advfs5_logpg_t, crc32c)));
	return ADVFS_R32(p->crc32c);
}

/* As if the segments had been written with these contents */
static void
seal_all(struct state *s)
{
	uint32_t i, k, prev = 0;

	for (i = 0; i < s->segs; i++) {
		uint8_t *pg = ring_page(s, s->seg[i].pos);
		advfs5_seg_t *h = (advfs5_seg_t *)(pg + sizeof(advfs5_logpg_t));
		uint32_t crcs = 0;

		h->prev_crc = ADVFS_W32(prev);
		for (k = 0; k < s->seg[i].pages; k++) {
			pg = ring_page(s, s->seg[i].pos + k);
			if (k == s->seg[i].pages - 1)
				((advfs5_foot_t *)(pg + PG -
				    sizeof(advfs5_foot_t)))->crc_crc =
				    ADVFS_W32(crcs);
			prev = seal_page(pg);
			crcs = advfs5_crc32c_more(crcs, pg +
			    offsetof(advfs5_logpg_t, crc32c), 4);
		}
	}
}

static void
damage(struct state *s, struct fuzz_in *in)
{
	uint8_t what = fuzz_u8(in);
	uint32_t page = fuzz_u16(in), off = fuzz_u16(in) % PG, i;
	uint32_t len = 1U << (what & 3);
	uint64_t x = fuzz_num(in);
	uint8_t *p;

	if (what & 0x80) {
		advfs5_anchor_t *a = (advfs5_anchor_t *)(s->disk +
		    advfs5_log_anchor_off(&s->g, page & 1));

		off %= sizeof(*a) - 4;
		for (i = 0; i < len && off + i < sizeof(*a) - 4; i++)
			((uint8_t *)a)[off + i] = (uint8_t)(x >> 8 * i);
		if (what & 0x40)
			a->crc32c = ADVFS_W32(advfs5_crc32c(a, 124));
		return;
	}
	/* Most of them near the start of a page of a segment */
	if (s->segs && what & 4) {
		const uint32_t n = page % s->segs;

		page = s->seg[n].pos + (page >> 8) % s->seg[n].pages;
		if (what & 8)
			off %= 256;
	}
	p = ring_page(s, page);
	if (what & 0x40) {
		/* The contents of another page */
		memcpy(p, ring_page(s, (uint32_t)x % s->g.ring), PG);
	} else {
		for (i = 0; i < len && off + i < PG; i++)
			p[off + i] = (uint8_t)(x >> 8 * i);
	}
	if (what & 0x10)
		(void)seal_page(p);
	if (what & 0x20)
		seal_all(s);
}

/* ------------------------------------------------------------------ */
/* Reading                                                            */
/* ------------------------------------------------------------------ */

static struct advfs5_log_blk *
find_blk(void *ctx, uint32_t vd, uint64_t blk)
{
	struct state *s = ctx;

	if (vd != 1 || blk < FIRST_BLK || blk >= FIRST_BLK + BLKS)
		return NULL;
	return &s->got[blk - FIRST_BLK].b;
}

static void
blks_clear(struct state *s, struct blk *b)
{
	uint32_t i;

	for (i = 0; i < BLKS; i++) {
		if (b[i].b.data == NULL)
			b[i].b.data = fuzz_alloc(s->blk_size);
		memset(b[i].b.data, 0, s->blk_size);
		b[i].b.base = b[i].b.last = 0;
	}
}

static enum advfs5_log_state
mount(struct state *s, uint8_t *buf, uint32_t buf_pages,
    struct advfs5_log_geo *g, struct advfs5_log_scan *scan)
{
	struct advfs5_log_io io = { .read = log_read, .ctx = s, .buf = buf,
		.buf_pages = buf_pages };
	const uint64_t all = 4U + 8U * (uint64_t)s->g.ring;
	enum advfs5_log_state state;

	*g = s->g;
	blks_clear(s, s->got);
	s->reads = 0;
	state = advfs5_log_scan(&io, g, scan);
	FUZZ_CHECK(advfs5_log_strstate(state)[0] != '\0');
	FUZZ_CHECK(s->reads <= all);
	if (state != ADVFS5_LOG_OK)
		return state;
	FUZZ_CHECK(advfs5_log_geo_valid(g));
	FUZZ_CHECK(scan->used != 0 && scan->used <= g->ring - g->unit);
	FUZZ_CHECK(scan->used % g->unit == 0);
	FUZZ_CHECK(scan->last.seq >= scan->anchor.tail_seq &&
	    scan->last.seq >= scan->anchor.durable_seq);
	FUZZ_CHECK((scan->last.pos + scan->last.pages) % g->ring ==
	    (scan->anchor.tail_pos + scan->used) % g->ring);
	s->reads = 0;
	state = advfs5_log_replay(&io, g, scan, s->blk_size, find_blk, s);
	FUZZ_CHECK(advfs5_log_strstate(state)[0] != '\0');
	FUZZ_CHECK(s->reads <= all);
	return state;
}

/* The mount has worked. Does the next one, after this one has begun to write? */
static void
go_on(struct state *s, uint8_t *buf, uint32_t buf_pages, uint8_t **page,
    const struct advfs5_log_geo *g, const struct advfs5_log_scan *scan,
    bool damaged)
{
	struct advfs5_log_scan next;
	struct advfs5_run_seg live[64];
	struct advfs5_log_seg seg = { 0 };
	struct advfs5_log_anchor a;
	struct advfs5_log_build b;
	struct advfs5_log_geo g2;
	struct advfs5_run r;
	uint32_t i;
	int first;

	/* Numbers that nobody gets to by counting */
	if (scan->anchor.generation >> 62 || scan->anchor.epoch >> 62 ||
	    scan->last.seq >> 62)
		return;
	/* With a wrong mark for an unmount nobody looks for segments behind the last
	 * one. The anchor below has no mark, and then they are found. */
#ifndef FUZZ_STRICT
	if (damaged && scan->anchor.clean)
		return;
#else
	(void)damaged;
#endif
	s->g = *g;
	first = advfs5_run_recover(scan, &a);
	write_anchor(s, first, &a);
	/* A power cut here does not matter */
	FUZZ_CHECK(mount(s, buf, buf_pages, &g2, &next) == ADVFS5_LOG_OK);
	FUZZ_CHECK(next.last.seq == scan->last.seq);
	write_anchor(s, !first, &a);

	advfs5_run_after(&r, g, scan, &a, live, 64);
	advfs5_run_next(&r, &seg);
	seg.first_txn = seg.last_txn = scan->last.last_txn;
	advfs5_log_begin(&b, page, g->max_seg);
	FUZZ_CHECK(write_segment(s, &b, page, r.epoch, &seg));
	FUZZ_CHECK(seg.pages == g->unit);
	/* And here only the old epoch counts */
	FUZZ_CHECK(mount(s, buf, buf_pages, &g2, &next) == ADVFS5_LOG_OK);
	FUZZ_CHECK(next.last.seq == scan->last.seq &&
	    next.anchor.epoch == scan->anchor.epoch);
	advfs5_run_add(&r, &seg);
	FUZZ_CHECK(advfs5_run_done(&r, seg.seq));
	for (i = 0; i < 2; i++) {
		if (i == 0)
			advfs5_run_anchor(&r, 0, false, &a);
		write_anchor(s, (int)i, &a);
		FUZZ_CHECK(mount(s, buf, buf_pages, &g2, &next) ==
		    ADVFS5_LOG_OK);
		FUZZ_CHECK(next.last.seq == seg.seq &&
		    next.used == g->unit);
	}
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static const uint32_t units[] = { 1, 1, 4, 16 };
	struct fuzz_in in = { data, size };
	struct state *s = calloc(1, sizeof(*s));
	uint8_t kind = fuzz_u8(&in), *page[MAX_RING / 4], *buf, *work;
	uint32_t i, buf_pages, damages, errors;
	struct advfs5_log_scan scan;
	enum advfs5_log_state state;
	struct advfs5_log_geo g;

	FUZZ_CHECK(s != NULL);
	s->blk_size = fuzz_blk_size(kind);
	s->g.unit = units[kind >> 3 & 3];
	s->g.ring = (4 + fuzz_u8(&in) % (MAX_RING / s->g.unit - 3)) *
	    s->g.unit;
	s->g.max_seg = s->g.ring / 4 / s->g.unit * s->g.unit;
	s->g.max_flight = 1 + (kind >> 5 & 3);
	memcpy(s->g.uuid, "fuzz fuzz fuzz ", 16);
	FUZZ_CHECK(advfs5_log_geo_valid(&s->g));
	s->disk = calloc(1, log_size(s));
	FUZZ_CHECK(s->disk != NULL);
	for (i = 0; i < s->g.max_seg; i++)
		page[i] = fuzz_alloc(PG);
	work = fuzz_alloc(65536);
	buf_pages = 1 + fuzz_u8(&in) % 20;
	buf = fuzz_alloc((size_t)buf_pages * PG);
	blks_clear(s, s->model);

	(void)make_log(s, &in, page, work);
	damages = fuzz_u8(&in) % 12;
	errors = fuzz_u8(&in);
	for (i = 0; i < damages; i++)
		damage(s, &in);
	for (i = 0; i < 2; i++) {
		if (!(errors & 1U << i))
			continue;
		s->bad[i] = fuzz_u16(&in) % (uint32_t)(log_size(s) / PG);
		s->bad_err[i] = errors & 4U << i ? -5 : ADVFS5_LOG_MEDIUM;
	}

	state = mount(s, buf, buf_pages, &g, &scan);
	if (damages == 0 && !(errors & 3)) {
		FUZZ_CHECK(state == ADVFS5_LOG_OK);
		FUZZ_CHECK(scan.last.pages == s->seg[s->segs - 1].pages &&
		    scan.last.pos == s->seg[s->segs - 1].pos);
		for (i = 0; i < BLKS; i++)
			FUZZ_CHECK(s->got[i].b.base == s->model[i].b.base &&
			    s->got[i].b.last == s->model[i].b.last &&
			    memcmp(s->got[i].b.data, s->model[i].b.data,
			    s->blk_size) == 0);
	}
	s->bad_err[0] = s->bad_err[1] = 0;
	if (state == ADVFS5_LOG_OK && !(errors & 3))
		go_on(s, buf, buf_pages, page, &g, &scan, damages != 0);

	for (i = 0; i < s->g.ring / 4 / s->g.unit * s->g.unit; i++)
		free(page[i]);
	for (i = 0; i < BLKS; i++) {
		free(s->got[i].b.data);
		free(s->model[i].b.data);
	}
	free(work);
	free(buf);
	free(s->disk);
	free(s);
	return 0;
}
