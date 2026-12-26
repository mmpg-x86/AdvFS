/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_log.c -- the log of version 5: make segments, find and replay them
 */

#include "advfs/advfs_compat.h"
#include "advfs/ods5.h"
#include "advfs/ods_endian.h"
#include "advfs5_crc.h"
#include "advfs5_log.h"

#define PG		ADVFS5_LOG_PGSZ
#define PAYLOAD		((uint32_t)(PG - sizeof(advfs5_logpg_t)))
#define FOOT		((uint32_t)sizeof(advfs5_foot_t))

const char *
advfs5_log_strstate(enum advfs5_log_state state)
{
	static const char *const text[ADVFS5_LOG_STATES] = {
		[ADVFS5_LOG_OK] = "ok",
		[ADVFS5_LOG_IO] = "cannot be read",
		[ADVFS5_LOG_ANCHOR] = "no valid anchor",
		[ADVFS5_LOG_NEWER] = "written by a newer version",
		[ADVFS5_LOG_TAIL] = "the oldest segment is damaged",
		[ADVFS5_LOG_GAP] = "a segment in the middle is damaged",
		[ADVFS5_LOG_RECORD] = "wrong record",
		[ADVFS5_LOG_BASE] = "a block for a change is missing",
		[ADVFS5_LOG_CALLER] = "no such block, or no memory",
	};

	return (unsigned int)state < ADVFS5_LOG_STATES ? text[state] :
	    "unknown";
}

bool
advfs5_log_geo_valid(const struct advfs5_log_geo *g)
{
	return (g->unit == 1 || g->unit == 4 || g->unit == 16) &&
	    g->ring <= 0x7FFFFFFFU && g->ring % g->unit == 0 &&
	    g->max_seg != 0 && g->max_seg % g->unit == 0 &&
	    g->max_seg <= ADVFS5_LOG_MAX_SEG && g->max_seg <= g->ring / 4 &&
	    g->max_flight != 0 && g->max_flight <= ADVFS5_LOG_MAX_FLIGHT;
}

uint64_t
advfs5_log_ring_off(const struct advfs5_log_geo *g, uint32_t pos)
{
	return ((uint64_t)g->unit + pos) * PG;
}

uint64_t
advfs5_log_anchor_off(const struct advfs5_log_geo *g, int which)
{
	return which ? advfs5_log_ring_off(g, g->ring) : 0;
}

/* ------------------------------------------------------------------ */
/* Anchors                                                            */
/* ------------------------------------------------------------------ */

void
advfs5_log_anchor_fill(void *sector, const struct advfs5_log_geo *g, int which,
    const struct advfs5_log_anchor *a)
{
	advfs5_anchor_t *d = sector;

	memset(sector, 0, 512);
	d->magic = ADVFS_W32(ADVFS5_ANCHOR_MAGIC);
	d->rev = ADVFS_W32(ADVFS5_LOG_REV);
	memcpy(d->meta_uuid, g->uuid, sizeof(d->meta_uuid));
	d->generation = ADVFS_W64(a->generation);
	d->epoch = ADVFS_W64(a->epoch);
	d->tail_pos = ADVFS_W64((uint64_t)a->tail_pos);
	d->tail_seq = ADVFS_W64(a->tail_seq);
	d->ring_pages = ADVFS_W64((uint64_t)g->ring);
	d->flags = ADVFS_W32(a->clean ? ADVFS5_ANCHOR_CLEAN : 0);
	d->which = ADVFS_W32((uint32_t)which);
	d->align_size = ADVFS_W32(g->unit * PG);
	d->max_seg = ADVFS_W32(g->max_seg);
	d->max_flight = ADVFS_W32(g->max_flight);
	d->durable_seq = ADVFS_W64(a->durable_seq);
	d->crc32c = ADVFS_W32(advfs5_crc32c(d,
	    offsetof(advfs5_anchor_t, crc32c)));
}

enum advfs5_log_state
advfs5_log_anchor_check(const void *sector, struct advfs5_log_geo *g, int which,
    struct advfs5_log_anchor *a)
{
	const advfs5_anchor_t *d = sector;
	struct advfs5_log_geo n = *g;

	if (ADVFS_R32(d->magic) != ADVFS5_ANCHOR_MAGIC ||
	    ADVFS_R32(d->crc32c) != advfs5_crc32c(d,
	    offsetof(advfs5_anchor_t, crc32c)) ||
	    memcmp(d->meta_uuid, g->uuid, sizeof(d->meta_uuid)) ||
	    ADVFS_R32(d->which) != (uint32_t)which)
		return ADVFS5_LOG_ANCHOR;
	if (ADVFS_R32(d->rev) != ADVFS5_LOG_REV ||
	    ADVFS_R32(d->flags) & ~ADVFS5_ANCHOR_CLEAN)
		return ADVFS5_LOG_NEWER;
	n.max_seg = ADVFS_R32(d->max_seg);
	n.max_flight = ADVFS_R32(d->max_flight);
	if (!advfs5_log_geo_valid(&n) ||
	    ADVFS_R64(d->ring_pages) != g->ring ||
	    ADVFS_R32(d->align_size) != g->unit * PG ||
	    ADVFS_R64(d->tail_pos) >= g->ring ||
	    (uint32_t)ADVFS_R64(d->tail_pos) % g->unit ||
	    /* Segments start at 1, and the numbers never wrap */
	    ADVFS_R64(d->tail_seq) == 0 ||
	    ADVFS_R64(d->tail_seq) > ADVFS_R64(d->durable_seq) ||
	    ADVFS_R64(d->durable_seq) >> 63)
		return ADVFS5_LOG_ANCHOR;

	*g = n;
	a->generation = ADVFS_R64(d->generation);
	a->epoch = ADVFS_R64(d->epoch);
	a->tail_seq = ADVFS_R64(d->tail_seq);
	a->durable_seq = ADVFS_R64(d->durable_seq);
	a->tail_pos = (uint32_t)ADVFS_R64(d->tail_pos);
	a->clean = ADVFS_R32(d->flags) & ADVFS5_ANCHOR_CLEAN;
	return ADVFS5_LOG_OK;
}

/* ------------------------------------------------------------------ */
/* Making a segment                                                   */
/* ------------------------------------------------------------------ */

uint32_t
advfs5_log_pages(const struct advfs5_log_geo *g, uint64_t stream_len)
{
	uint32_t n;

	if (stream_len > (uint64_t)ADVFS5_LOG_MAX_SEG * PAYLOAD)
		return 0xFFFFFFFFU;
	n = ((uint32_t)stream_len + FOOT + PAYLOAD - 1) / PAYLOAD;
	return (n + g->unit - 1) / g->unit * g->unit;
}

void
advfs5_log_begin(struct advfs5_log_build *b, uint8_t **page, uint32_t max)
{
	b->page = page;
	b->max = max < ADVFS5_LOG_MAX_SEG ? max : ADVFS5_LOG_MAX_SEG;
	b->recs = 0;
	b->len = sizeof(advfs5_seg_t);
}

/* There is room for it */
static void
put(struct advfs5_log_build *b, const void *data, uint32_t len)
{
	const uint8_t *p = data;

	while (len) {
		uint32_t off = (uint32_t)b->len % PAYLOAD;
		uint32_t n = PAYLOAD - off < len ? PAYLOAD - off : len;

		memcpy(b->page[(uint32_t)b->len / PAYLOAD] +
		    sizeof(advfs5_logpg_t) + off, p, n);
		b->len += n;
		p += n;
		len -= n;
	}
}

uint32_t
advfs5_log_whole_len(uint32_t size)
{
	return sizeof(advfs5_rec_t) + size;
}

uint32_t
advfs5_log_piece_len(uint32_t len)
{
	return sizeof(advfs5_rec_t) + sizeof(advfs5_piece_t) + len;
}

static bool
add_record(struct advfs5_log_build *b, uint16_t type, uint32_t len, uint32_t vd,
    uint64_t blk)
{
	advfs5_rec_t r = { 0 };

	if (vd == 0 || vd > ADVFS5_MAX_VD || blk > ADVFS5_ADDR_BLK_MASK ||
	    b->len + len + FOOT > (uint64_t)b->max * PAYLOAD)
		return false;
	r.type = ADVFS_W16(type);
	r.len = ADVFS_W32(len);
	r.vd = ADVFS_W16((uint16_t)vd);
	r.blk = ADVFS_W64(blk);
	put(b, &r, sizeof(r));
	b->recs++;
	return true;
}

bool
advfs5_log_add_whole(struct advfs5_log_build *b, uint32_t vd, uint64_t blk,
    const void *data, uint32_t size)
{
	if (!add_record(b, ADVFS5_REC_WHOLE, advfs5_log_whole_len(size), vd,
	    blk))
		return false;
	put(b, data, size);
	return true;
}

bool
advfs5_log_add_piece(struct advfs5_log_build *b, uint32_t vd, uint64_t blk,
    uint64_t base, uint32_t off, const void *data, uint32_t len)
{
	advfs5_piece_t p = { 0 };

	/* Both have 16 bits */
	if (len == 0 || len % 8 || off % 8 || len > 0xFFFF ||
	    off > 0xFFFF)
		return false;
	if (!add_record(b, ADVFS5_REC_PIECE, advfs5_log_piece_len(len), vd,
	    blk))
		return false;
	p.base_seq = ADVFS_W64(base);
	p.off = ADVFS_W16((uint16_t)off);
	p.len = ADVFS_W16((uint16_t)len);
	put(b, &p, sizeof(p));
	put(b, data, len);
	return true;
}

static uint32_t
page_crc(const void *pg)
{
	return advfs5_crc32c_hole(pg, PG, offsetof(advfs5_logpg_t, crc32c));
}

bool
advfs5_log_finish(struct advfs5_log_build *b, const struct advfs5_log_geo *g,
    uint64_t epoch, struct advfs5_log_seg *s)
{
	advfs5_seg_t h = { 0 };
	uint32_t i, left, crcs = 0, pages = advfs5_log_pages(g, b->len);

	if (pages > b->max || pages > g->max_seg)
		return false;
	s->pages = pages;
	s->recs = b->recs;
	s->stream_len = b->len;

	h.magic = ADVFS_W32(ADVFS5_SEG_MAGIC);
	h.type = ADVFS_W16(ADVFS5_SEG_MERGED);
	h.hdr_len = ADVFS_W16(sizeof(h));
	h.seq = ADVFS_W64(s->seq);
	h.pos = ADVFS_W64((uint64_t)s->pos);
	h.pages = ADVFS_W32(pages);
	h.prev_crc = ADVFS_W32(s->prev_crc);
	h.durable_seq = ADVFS_W64(s->durable_seq);
	h.first_txn = ADVFS_W64(s->first_txn);
	h.last_txn = ADVFS_W64(s->last_txn);
	h.recs = ADVFS_W32(s->recs);
	memcpy(b->page[0] + sizeof(advfs5_logpg_t), &h, sizeof(h));

	left = (uint32_t)b->len;
	for (i = 0; i < pages; i++) {
		advfs5_logpg_t *p = (advfs5_logpg_t *)b->page[i];
		uint32_t used = left < PAYLOAD ? left : PAYLOAD, crc;

		left -= used;
		memset(p, 0, sizeof(*p));
		memset((uint8_t *)(p + 1) + used, 0, PAYLOAD - used);
		p->magic = ADVFS_W32(ADVFS5_LOGPG_MAGIC);
		memcpy(p->meta_uuid, g->uuid, sizeof(p->meta_uuid));
		p->epoch = ADVFS_W64(epoch);
		p->seq = ADVFS_W64(s->seq);
		p->index = ADVFS_W32(i);
		p->pages = ADVFS_W32(pages);
		p->used = ADVFS_W32(used);
		if (i == pages - 1) {
			advfs5_foot_t *f = (advfs5_foot_t *)(b->page[i] + PG -
			    FOOT);

			f->magic = ADVFS_W32(ADVFS5_FOOT_MAGIC);
			f->pages = ADVFS_W32(pages);
			f->seq = ADVFS_W64(s->seq);
			f->stream_len = ADVFS_W64(s->stream_len);
			f->crc_crc = ADVFS_W32(crcs);
		}
		crc = page_crc(p);
		p->crc32c = ADVFS_W32(crc);
		crcs = advfs5_crc32c_more(crcs, &p->crc32c, sizeof(p->crc32c));
		s->crc = crc;
	}
	return true;
}

/* ------------------------------------------------------------------ */
/* Reading                                                            */
/* ------------------------------------------------------------------ */

/* A page of the ring, NULL if it cannot be read */
static const uint8_t *
get_page(struct advfs5_log_io *io, const struct advfs5_log_geo *g, uint32_t pos)
{
	uint32_t n = g->ring - pos;
	int err;

	if (pos >= io->at && pos - io->at < io->n)
		return io->buf + (size_t)(pos - io->at) * PG;

	if (n > io->buf_pages)
		n = io->buf_pages;
	io->n = 0;
	if (io->read(io->ctx, advfs5_log_ring_off(g, pos), io->buf,
	    (size_t)n * PG)) {
		/* Perhaps because of a page that nobody needs */
		n = 1;
		err = io->read(io->ctx, advfs5_log_ring_off(g, pos), io->buf,
		    PG);
		if (err) {
			io->bad_page = pos;
			if (err != ADVFS5_LOG_MEDIUM && !io->error)
				io->error = err;
			return NULL;
		}
	}
	io->at = pos;
	io->n = n;
	return io->buf;
}

/* Page i of a segment. For the first one, sets seq and pages. */
static bool
page_valid(const struct advfs5_log_geo *g, uint64_t epoch, const uint8_t *pg,
    uint32_t i, struct advfs5_log_seg *s)
{
	const advfs5_logpg_t *p = (const advfs5_logpg_t *)pg;

	if (ADVFS_R32(p->magic) != ADVFS5_LOGPG_MAGIC ||
	    memcmp(p->meta_uuid, g->uuid, sizeof(p->meta_uuid)) ||
	    ADVFS_R64(p->epoch) != epoch || ADVFS_R32(p->index) != i)
		return false;
	if (i == 0) {
		s->seq = ADVFS_R64(p->seq);
		s->pages = ADVFS_R32(p->pages);
		if (s->pages == 0 || s->pages > g->max_seg ||
		    s->pages % g->unit)
			return false;
	}
	return ADVFS_R64(p->seq) == s->seq &&
	    ADVFS_R32(p->pages) == s->pages &&
	    ADVFS_R32(p->used) <= PAYLOAD - (i == s->pages - 1 ? FOOT : 0) &&
	    ADVFS_R32(p->crc32c) == page_crc(pg);
}

enum advfs5_log_state
advfs5_log_segment(struct advfs5_log_io *io, const struct advfs5_log_geo *g,
    uint64_t epoch, uint32_t pos, struct advfs5_log_seg *s)
{
	advfs5_seg_t h = { 0 };
	advfs5_foot_t f = { 0 };
	uint32_t i, crcs = 0, len = 0;

	memset(s, 0, sizeof(*s));
	s->pos = pos;
	for (i = 0; i == 0 || i < s->pages; i++) {
		const uint8_t *pg = get_page(io, g, (pos + i) % g->ring);
		const advfs5_logpg_t *p = (const advfs5_logpg_t *)pg;
		uint32_t used, before = crcs;

		if (!pg)
			return ADVFS5_LOG_IO;
		if (!page_valid(g, epoch, pg, i, s))
			return ADVFS5_LOG_TAIL;
		used = ADVFS_R32(p->used);
		/* Only the last page with something can have room */
		if (used && len != i * PAYLOAD)
			return ADVFS5_LOG_TAIL;
		len += used;
		if (i == 0) {
			if (used < sizeof(h))
				return ADVFS5_LOG_TAIL;
			memcpy(&h, p + 1, sizeof(h));
		}
		s->crc = ADVFS_R32(p->crc32c);
		crcs = advfs5_crc32c_more(crcs, &p->crc32c, sizeof(p->crc32c));
		if (i == s->pages - 1) {
			memcpy(&f, pg + PG - FOOT, sizeof(f));
			if (ADVFS_R32(f.crc_crc) != before)
				return ADVFS5_LOG_TAIL;
		}
	}
	s->stream_len = len;
	s->first_txn = ADVFS_R64(h.first_txn);
	s->last_txn = ADVFS_R64(h.last_txn);
	s->durable_seq = ADVFS_R64(h.durable_seq);
	s->recs = ADVFS_R32(h.recs);
	s->prev_crc = ADVFS_R32(h.prev_crc);
	if (ADVFS_R32(h.magic) != ADVFS5_SEG_MAGIC ||
	    s->durable_seq >= s->seq ||
	    ADVFS_R64(h.seq) != s->seq || ADVFS_R64(h.pos) != pos ||
	    ADVFS_R32(h.pages) != s->pages ||
	    ADVFS_R32(f.magic) != ADVFS5_FOOT_MAGIC ||
	    ADVFS_R32(f.pages) != s->pages || ADVFS_R64(f.seq) != s->seq ||
	    ADVFS_R64(f.stream_len) != len)
		return ADVFS5_LOG_TAIL;
	/* All of it is there, so this is not from a torn write */
	if (ADVFS_R16(h.type) != ADVFS5_SEG_MERGED ||
	    ADVFS_R16(h.hdr_len) != sizeof(h))
		return ADVFS5_LOG_NEWER;
	return ADVFS5_LOG_OK;
}

/* Take the anchor that counts */
static enum advfs5_log_state
read_anchors(struct advfs5_log_io *io, struct advfs5_log_geo *g,
    struct advfs5_log_scan *scan)
{
	struct advfs5_log_geo n[2];
	struct advfs5_log_anchor a[2];
	bool failed = false;
	int i;

	io->n = 0;
	for (i = 0; i < 2; i++) {
		enum advfs5_log_state state;
		int err;

		n[i] = *g;
		err = io->read(io->ctx, advfs5_log_anchor_off(g, i), io->buf,
		    PG);
		if (err) {
			if (err != ADVFS5_LOG_MEDIUM) {
				/* This one can be the newer one */
				io->error = err;
				return ADVFS5_LOG_IO;
			}
			failed = true;
			continue;
		}
		state = advfs5_log_anchor_check(io->buf, &n[i], i, &a[i]);
		if (state == ADVFS5_LOG_NEWER)
			return state;
		scan->valid[i] = state == ADVFS5_LOG_OK;
	}
	if (!scan->valid[0] && !scan->valid[1])
		return failed ? ADVFS5_LOG_IO : ADVFS5_LOG_ANCHOR;
	scan->best = !scan->valid[0] || (scan->valid[1] &&
	    a[1].generation > a[0].generation);
	scan->same = scan->valid[0] && scan->valid[1] &&
	    a[0].generation == a[1].generation;
	scan->anchor = a[scan->best];
	*g = n[scan->best];
	return ADVFS5_LOG_OK;
}

enum advfs5_log_state
advfs5_log_scan(struct advfs5_log_io *io, struct advfs5_log_geo *g,
    struct advfs5_log_scan *scan)
{
	enum advfs5_log_state state, damage;
	struct advfs5_log_seg s;
	uint64_t epoch, seq;
	uint32_t pos, i;

	memset(scan, 0, sizeof(*scan));
	scan->bad_page = io->bad_page = ADVFS5_LOG_NO_PAGE;
	io->error = 0;
	state = read_anchors(io, g, scan);
	if (state != ADVFS5_LOG_OK)
		return state;
	epoch = scan->anchor.epoch;
	seq = scan->anchor.tail_seq;
	pos = scan->anchor.tail_pos;

	while (scan->used < g->ring) {
		state = advfs5_log_segment(io, g, epoch, pos, &s);
		if (state == ADVFS5_LOG_NEWER)
			return state;
		if (state == ADVFS5_LOG_IO)
			scan->bad_page = io->bad_page;
		if (io->error)
			return state;
		if (state != ADVFS5_LOG_OK || s.seq != seq ||
		    /* One unit is always free, see advfs5_run_room() */
		    s.pages > g->ring - g->unit - scan->used ||
		    (scan->used && s.prev_crc != scan->last.crc))
			break;
		scan->last = s;
		scan->used += s.pages;
		pos = (pos + s.pages) % g->ring;
		seq++;
	}
	/*
	 * seq is missing. If it was durable once, this is damage, and otherwise
	 * the end of the log. That is so for a page that cannot be read too: a
	 * drive can answer like that after a torn write. An anchor or a later
	 * segment can know. The first one that knows can be torn too, so look at
	 * the whole ring, up to the tail. The log is never empty.
	 */
	damage = scan->bad_page != ADVFS5_LOG_NO_PAGE ? ADVFS5_LOG_IO :
	    scan->used ? ADVFS5_LOG_GAP : ADVFS5_LOG_TAIL;
	if (scan->anchor.durable_seq >= seq)
		return damage;
	/* After an unmount there was no other segment */
	if (scan->anchor.clean && scan->anchor.durable_seq + 1 == seq)
		return ADVFS5_LOG_OK;
	for (i = g->unit; i < g->ring - scan->used; i += g->unit) {
		const uint32_t at = (pos + i) % g->ring;
		const uint8_t *pg = get_page(io, g, at);

		if (io->error) {
			scan->bad_page = io->bad_page;
			return ADVFS5_LOG_IO;
		}
		/* Most segments here are old, and one page tells that */
		if (!pg || !page_valid(g, epoch, pg, 0, &s) || s.seq <= seq)
			continue;
		state = advfs5_log_segment(io, g, epoch, at, &s);
		if (io->error) {
			scan->bad_page = io->bad_page;
			return ADVFS5_LOG_IO;
		}
		if (state == ADVFS5_LOG_NEWER)
			return state;
		if (state == ADVFS5_LOG_OK && s.seq > seq &&
		    s.durable_seq >= seq)
			return damage;
	}
	return ADVFS5_LOG_OK;
}

/* ------------------------------------------------------------------ */
/* Replay                                                             */
/* ------------------------------------------------------------------ */

/* The bytes of a segment, in order */
struct stream {
	struct advfs5_log_io		*io;
	const struct advfs5_log_geo	*g;
	uint64_t			epoch;
	struct advfs5_log_seg		seg;	/* pos, and from page 0 on seq
						 * and pages */
	uint32_t			next;	/* page */
	uint32_t			off, used;	/* in the one before */
};

/* The scan has seen this page already, now it has to be the same */
static bool
next_page(struct stream *st)
{
	const uint8_t *pg;

	pg = get_page(st->io, st->g, (st->seg.pos + st->next) % st->g->ring);
	if (!pg || !page_valid(st->g, st->epoch, pg, st->next, &st->seg))
		return false;
	st->next++;
	st->off = 0;
	st->used = ADVFS_R32(((const advfs5_logpg_t *)pg)->used);
	return true;
}

/* The next len bytes */
static enum advfs5_log_state
get(struct stream *st, void *buf, uint32_t len)
{
	uint8_t *to = buf;

	while (len) {
		const uint8_t *pg;
		uint32_t n = st->used - st->off;

		if (n == 0) {
			if (st->next == st->seg.pages)
				return ADVFS5_LOG_RECORD;
			if (!next_page(st))
				return ADVFS5_LOG_IO;
			if (st->used == 0)
				return ADVFS5_LOG_RECORD;
			continue;
		}
		if (n > len)
			n = len;
		/* It is still in the buffer, nothing else reads */
		pg = get_page(st->io, st->g, (st->seg.pos + st->next - 1) %
		    st->g->ring);
		if (!pg)
			return ADVFS5_LOG_IO;
		memcpy(to, pg + sizeof(advfs5_logpg_t) + st->off, n);
		st->off += n;
		to += n;
		len -= n;
	}
	return ADVFS5_LOG_OK;
}

static enum advfs5_log_state
replay_record(struct stream *st, uint64_t tail_seq, uint32_t blk_size,
    advfs5_log_get_t *find, void *ctx)
{
	enum advfs5_log_state state;
	struct advfs5_log_blk *b;
	advfs5_piece_t p;
	advfs5_rec_t r;
	uint32_t vd, len, off, n;
	uint64_t blk, base;
	uint8_t skipped[8];

	state = get(st, &r, sizeof(r));
	if (state != ADVFS5_LOG_OK)
		return state;
	len = ADVFS_R32(r.len);
	vd = ADVFS_R16(r.vd);
	blk = ADVFS_R64(r.blk);
	if (vd == 0 || vd > ADVFS5_MAX_VD || blk > ADVFS5_ADDR_BLK_MASK)
		return ADVFS5_LOG_RECORD;
	if (r.flags != 0)
		return ADVFS5_LOG_NEWER;

	switch (ADVFS_R16(r.type)) {
	case ADVFS5_REC_WHOLE:
		if (len != advfs5_log_whole_len(blk_size))
			return ADVFS5_LOG_RECORD;
		b = find(ctx, vd, blk);
		if (!b)
			return ADVFS5_LOG_CALLER;
		b->base = b->last = st->seg.seq;
		return get(st, b->data, blk_size);

	case ADVFS5_REC_PIECE:
		state = get(st, &p, sizeof(p));
		if (state != ADVFS5_LOG_OK)
			return state;
		base = ADVFS_R64(p.base_seq);
		off = ADVFS_R16(p.off);
		n = ADVFS_R16(p.len);
		if (n == 0 || n % 8 || off % 8 || off + n > blk_size ||
		    len != advfs5_log_piece_len(n))
			return ADVFS5_LOG_RECORD;
		if (base < tail_seq) {
			/* The block is in its place already, with this */
			for (; n && state == ADVFS5_LOG_OK;
			    n -= sizeof(skipped))
				state = get(st, skipped, sizeof(skipped));
			return state;
		}
		b = find(ctx, vd, blk);
		if (!b)
			return ADVFS5_LOG_CALLER;
		if (b->base != base)
			return ADVFS5_LOG_BASE;
		b->last = st->seg.seq;
		return get(st, b->data + off, n);
	}
	return ADVFS5_LOG_NEWER;
}

enum advfs5_log_state
advfs5_log_replay(struct advfs5_log_io *io, const struct advfs5_log_geo *g,
    const struct advfs5_log_scan *scan, uint32_t blk_size,
    advfs5_log_get_t *find, void *ctx)
{
	uint64_t seq = scan->anchor.tail_seq;
	uint32_t pos = scan->anchor.tail_pos;

	io->bad_page = ADVFS5_LOG_NO_PAGE;
	io->error = 0;
	for (; seq <= scan->last.seq; seq++) {
		struct stream st = { .io = io, .g = g,
			.epoch = scan->anchor.epoch };
		enum advfs5_log_state state;
		advfs5_seg_t h;
		uint32_t recs;

		st.seg.pos = pos;
		if (!next_page(&st) || st.seg.seq != seq)
			return ADVFS5_LOG_IO;
		state = get(&st, &h, sizeof(h));
		if (state != ADVFS5_LOG_OK)
			return state;
		for (recs = ADVFS_R32(h.recs); recs; recs--) {
			state = replay_record(&st, scan->anchor.tail_seq,
			    blk_size, find, ctx);
			if (state != ADVFS5_LOG_OK)
				return state;
		}
		/* That must be all, only empty pages can follow */
		while (st.off == st.used && st.next < st.seg.pages)
			if (!next_page(&st))
				return ADVFS5_LOG_IO;
		if (st.off != st.used)
			return ADVFS5_LOG_RECORD;
		pos = (pos + st.seg.pages) % g->ring;
	}
	return ADVFS5_LOG_OK;
}
