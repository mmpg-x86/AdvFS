/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_log.c -- find and replay the segments of a log
 *
 * Input: the form of the log, segments with records, then damage. There can be segments
 * of an older epoch, and more than one turn of the ring. After each damage
 * the checksums of its page can be repaired, or those of all segments with the numbers
 * that lead from one to the next, so that only the contents are wrong. Much of the
 * damage hits a field of a record. Some segments are not from the library, and are
 * filled in ways that no writer uses. Pages can fail or change after the search too,
 * and each read of the search and of the replay can fail in turn.
 *
 * What has to hold:
 * - Damage without right checksums, as from a drive, gives a refusal, or just the
 *   blocks as they were after an earlier segment, and it is known which one of both.
 * - The same log is taken, for the same blocks, as by a second and much simpler search
 *   and replay, whatever the damage is.
 * - A log that is taken is good for the next mount too.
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
#define MAX_RECS	512U
#define LATES		8U
#define EACH		256U
#define ANCHOR		sizeof(advfs5_anchor_t)

struct blk {
	struct advfs5_log_blk	b;
};

struct state {
	struct advfs5_log_geo	g;
	uint8_t			*disk;	/* anchor A, the ring, anchor B */
	uint8_t			*good;	/* before the damage */
	struct advfs5_log_anchor a;	/* of the good one */
	uint32_t		blk_size;
	uint64_t		epoch, reads;
	uint64_t		again;	/* where the last read failed, or 0 */
	uint32_t		bad[3];	/* pages that cannot be read, [2] is from
					 * late_begin() */
	int			bad_err[3];
	struct {
		uint32_t	pos, pages;
		uint64_t	durable;	/* that it tells */
		struct {
			uint64_t	base, last;
			uint32_t	crc;
		}		blk[BLKS];	/* after it */
	}			seg[MAX_SEGS];
	uint32_t		segs;
	struct {
		uint32_t	seg, at;	/* in its stream */
	}			rec[MAX_RECS];
	uint32_t		recs;
	bool			sealed;	/* the damage has right checksums */
	struct {
		uint8_t		how;	/* what goes wrong between scan and
					 * replay */
		uint16_t	page;
	}			late[LATES];
	uint32_t		lates;
	bool			each;	/* instead every read fails in turn */
	uint32_t		late_read;	/* this one fails, from 1 */
	uint32_t		late_reads;	/* and so many in all */
	bool			odd;	/* some segments are not from the
					 * library */
	int			failed;	/* the first error that is not about
					 * the page */
	struct blk		got[BLKS], model[BLKS], slow[BLKS];
};

static uint8_t *
ring_page(struct state *s, uint32_t pos)
{
	return s->disk + advfs5_log_ring_off(&s->g, pos % s->g.ring);
}

/* Two of the blocks are the last ones that there can be */
static uint32_t
blk_vd(uint32_t i)
{
	return i == 6 ? 255 : 1;
}

static uint64_t
blk_nr(uint32_t i)
{
	return i == 7 ? (1ULL << 52) - 1 : FIRST_BLK + i;
}

/* Returns BLKS if there is no such block */
static uint32_t
blk_find(uint32_t vd, uint64_t blk)
{
	uint32_t i;

	for (i = 0; i < BLKS; i++)
		if (blk_vd(i) == vd && blk_nr(i) == blk)
			break;
	return i;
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
	int err = 0;
	uint32_t i;

	FUZZ_CHECK(off % PG == 0 && len % PG == 0 && len != 0);
	FUZZ_CHECK(off + len <= log_size(s));
	s->reads++;
	if (s->late_read && s->reads >= s->late_read &&
	    s->reads - s->late_read < s->late_reads)
		err = -5;
	for (i = 0; i < 3 && !err; i++)
		if (s->bad_err[i] && s->bad[i] >= off / PG &&
		    s->bad[i] < (off + len) / PG)
			err = s->bad_err[i];
	if (err) {
		/* What is in the ring is tried again, just one page */
		if (len == PG && err < 0 && !s->failed && (off == 0 ||
		    off == log_size(s) - s->g.unit * PG ||
		    s->again == off))
			s->failed = err;
		s->again = off;
		return err;
	}
	s->again = 0;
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
		uint32_t off = fuzz_u8(in) * (s->blk_size / 256U);
		uint32_t len = 8U * (1U + fuzz_u8(in));
		uint64_t base = m->b.base;
		const bool whole = what & 0x40 || (base == 0 &&
		    !(what & 0x20));
		bool full;

		/* Up to the largest piece that there can be, 65528 bytes */
		if (what & 0x10)
			len = len * 32U > 65528U ? 65528U : len * 32U;
		off %= s->blk_size;
		if (len > s->blk_size - off)
			len = s->blk_size - off;

		/* The only reason why something is not taken */
		full = b->len + 24 + 32 + (whole ? s->blk_size : 16U + len) >
		    (uint64_t)b->max * PAYLOAD;
		s->rec[s->recs].seg = s->segs;
		s->rec[s->recs].at = (uint32_t)b->len;
		for (i = 0; i < 16; i++)
			work[i] = (uint8_t)(what + i * 7U + seq);
		if (whole) {
			memset(work + 16, what, s->blk_size - 16);
			if (!advfs5_log_add_whole(b, blk_vd(what % BLKS),
			    blk_nr(what % BLKS), work, s->blk_size)) {
				FUZZ_CHECK(full);
				continue;
			}
			s->recs++;
			memcpy(m->b.data, work, s->blk_size);
			m->b.base = m->b.last = seq;
			continue;
		}
		memset(work + 16, what, len > 16 ? len - 16 : 0);
		/* This one is in its place already */
		if (base == 0)
			base = tail - 1;
		if (!advfs5_log_add_piece(b, blk_vd(what % BLKS),
		    blk_nr(what % BLKS), base, off, work, len)) {
			FUZZ_CHECK(full);
			continue;
		}
		s->recs++;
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

/* The blocks as they are now, which is after this segment */
static void
remember(struct state *s, const struct advfs5_log_seg *seg)
{
	uint32_t i, k = s->segs++;

	s->seg[k].pos = seg->pos;
	s->seg[k].pages = seg->pages;
	s->seg[k].durable = seg->durable_seq;
	for (i = 0; i < BLKS; i++) {
		const struct advfs5_log_blk *b = &s->model[i].b;

		s->seg[k].blk[i].base = b->base;
		s->seg[k].blk[i].last = b->last;
		s->seg[k].blk[i].crc = k && b->last != seg->seq ?
		    s->seg[k - 1].blk[i].crc :
		    advfs5_crc32c(b->data, s->blk_size);
	}
}

static uint32_t
seal_page(uint8_t *pg)
{
	advfs5_logpg_t *p = (advfs5_logpg_t *)pg;

	p->crc32c = ADVFS_W32(advfs5_crc32c_hole(pg, PG,
	    offsetof(advfs5_logpg_t, crc32c)));
	return ADVFS_R32(p->crc32c);
}

/* Bytes that are right in a record, and mostly some that are not. Returns the length. */
static uint32_t
odd_record(struct state *s, struct fuzz_in *in, uint8_t *to, uint64_t seq)
{
	static const uint16_t lens[] = { 0, 1, 4, 7, 8, 9, 12, 16 };
	const uint8_t what = fuzz_u8(in), how = fuzz_u8(in);
	const uint32_t i = what % BLKS;
	advfs5_rec_t *r = (advfs5_rec_t *)to;
	advfs5_piece_t p = { 0 };
	uint32_t n, len;

	memset(r, 0, sizeof(*r));
	r->vd = ADVFS_W16((uint16_t)blk_vd(i));
	r->blk = ADVFS_W64(blk_nr(i));
	if (how >= 0xF8)
		r->vd = ADVFS_W16((uint16_t)(how & 1 ? 256 : 0));
	else if (how >= 0xF0)
		r->blk = ADVFS_W64(how & 1 ? 1ULL << 52 : ~0ULL);
	if (what & 0x40) {
		/* Whole ones are as they have to be, up to 8 bytes */
		len = sizeof(*r) + s->blk_size;
		if (how & 0x40)
			len += how % 17 - 8U;
		r->type = ADVFS_W16(ADVFS5_REC_WHOLE);
		r->len = ADVFS_W32(len);
		memset(r + 1, what, len - sizeof(*r));
		s->model[i].b.base = seq;
		return len;
	}
	n = how & 0x20 ? lens[how % 8] : 8U * (1U + how % 32);
	/* From before the tail, or for the last whole one of this block */
	p.base_seq = ADVFS_W64(what & 0x80 ? 1 : s->model[i].b.base);
	p.off = ADVFS_W16((uint16_t)(what & 0x20 ? s->blk_size - n :
	    8U * (what >> 3 & 3)));
	p.len = ADVFS_W16((uint16_t)n);
	len = (uint32_t)(sizeof(*r) + sizeof(p)) + n;
	r->type = ADVFS_W16(ADVFS5_REC_PIECE);
	r->len = ADVFS_W32(how & 0x80 && how & 0x10 ? len + 8 : len);
	memcpy(r + 1, &p, sizeof(p));
	memset(to + sizeof(*r) + sizeof(p), what, n);
	return len;
}

/* A segment with right checksums as no writer makes it: pages with room in the middle,
 * empty ones, lengths that are not a multiple of anything */
static void
odd_segment(struct state *s, struct fuzz_in *in, uint64_t epoch,
    struct advfs5_log_seg *seg)
{
	uint8_t *stream = calloc(1, s->g.max_seg * PAYLOAD + 2 * 65536);
	const uint8_t shape = fuzz_u8(in);
	uint32_t n = fuzz_u8(in) % 12, len = sizeof(advfs5_seg_t), at, i, k;
	uint32_t pages, crcs = 0, used[MAX_RING / 4];
	advfs5_seg_t *h = (advfs5_seg_t *)stream;

	FUZZ_CHECK(stream != NULL);
	for (i = 0; i < n && len < s->g.max_seg * PAYLOAD; i++) {
		/* The bytes of a record can start anywhere after an odd one */
		uint8_t *rec = calloc(1, 2 * 65536);

		FUZZ_CHECK(rec != NULL);
		k = odd_record(s, in, rec, seg->seq);
		if (len + k + sizeof(advfs5_foot_t) <=
		    s->g.max_seg * PAYLOAD) {
			memcpy(stream + len, rec, k);
			len += k;
		} else {
			n = i;
		}
		free(rec);
	}
	/* How much is in each page */
	at = 0;
	for (i = 0; i < s->g.max_seg; i++) {
		uint32_t room = PAYLOAD;

		if (at == len && i % s->g.unit == 0 && !(shape & 1 && i < 8))
			break;
		if (shape & 2 && i + 1 == shape >> 4)
			room -= 8 * (1U + shape / 4 % 4);
		else if (shape & 4 && i + 1 == shape >> 4)
			room = 0;
		used[i] = len - at < room ? len - at : room;
		at += used[i];
	}
	/* The end needs a page of its own if the last one is full */
	if (i < s->g.max_seg && used[i - 1] > PAYLOAD - sizeof(advfs5_foot_t))
		for (k = 0; k < s->g.unit; k++)
			used[i++] = 0;
	pages = i;
	if (shape & 8 && pages > 1 && used[pages - 1] == 0)
		pages--;
	if (used[pages - 1] > PAYLOAD - sizeof(advfs5_foot_t)) {
		len -= used[pages - 1] - (PAYLOAD - sizeof(advfs5_foot_t));
		used[pages - 1] = PAYLOAD - sizeof(advfs5_foot_t);
	}

	h->magic = ADVFS_W32(ADVFS5_SEG_MAGIC);
	h->type = ADVFS_W16(ADVFS5_SEG_MERGED);
	h->hdr_len = ADVFS_W16(sizeof(*h));
	h->seq = ADVFS_W64(seg->seq);
	h->pos = ADVFS_W64((uint64_t)seg->pos);
	h->pages = ADVFS_W32(pages);
	h->prev_crc = ADVFS_W32(seg->prev_crc);
	h->durable_seq = ADVFS_W64(seg->durable_seq);
	h->recs = ADVFS_W32(shape == 0xFF ? n + 1 : shape == 0xFE && n ?
	    n - 1 : n);
	for (i = at = 0; i < pages; i++) {
		uint8_t *pg = ring_page(s, seg->pos + i);
		advfs5_logpg_t *p = (advfs5_logpg_t *)pg;

		memset(pg, 0, PG);
		p->magic = ADVFS_W32(ADVFS5_LOGPG_MAGIC);
		memcpy(p->meta_uuid, s->g.uuid, 16);
		p->epoch = ADVFS_W64(epoch);
		p->seq = ADVFS_W64(seg->seq);
		p->index = ADVFS_W32(i);
		p->pages = ADVFS_W32(pages);
		p->used = ADVFS_W32(used[i]);
		memcpy(p + 1, stream + at, used[i]);
		at += used[i];
		if (i == pages - 1) {
			advfs5_foot_t *f = (advfs5_foot_t *)(pg + PG -
			    sizeof(*f));

			f->magic = ADVFS_W32(ADVFS5_FOOT_MAGIC);
			f->pages = ADVFS_W32(pages);
			f->seq = ADVFS_W64(seg->seq);
			f->stream_len = ADVFS_W64((uint64_t)at);
			f->crc_crc = ADVFS_W32(crcs);
		}
		seg->crc = seal_page(pg);
		crcs = advfs5_crc32c_more(crcs, &p->crc32c, 4);
	}
	free(stream);
	seg->pages = pages;
	s->sealed = true;
}

/* Segments of the epoch before, which look like those that are needed */
static void
make_old(struct state *s, struct fuzz_in *in, uint8_t **page, uint64_t seq)
{
	uint32_t pos = fuzz_u8(in) % (s->g.ring / s->g.unit) * s->g.unit;
	uint32_t n = 1 + fuzz_u8(in) % 8;
	struct advfs5_log_build b;
	struct advfs5_log_seg seg = { 0 };

	for (; n; n--, seq++) {
		advfs5_log_begin(&b, page, s->g.max_seg);
		seg.seq = seq;
		seg.durable_seq = seq - 1;
		seg.pos = pos;
		FUZZ_CHECK(write_segment(s, &b, page, s->epoch - 1, &seg));
		seg.prev_crc = seg.crc;
		pos = (pos + seg.pages) % s->g.ring;
	}
}

/* The first segment at the tail, and more behind it. Without a limit, those at the end
 * can come back to the first ones, which a writer never does. */
static void
make_log(struct state *s, struct fuzz_in *in, uint8_t **page, uint8_t *work,
    bool limit)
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
	if (n % 4 == 0)
		make_old(s, in, page, a.tail_seq);
	seg.seq = a.tail_seq;
	seg.pos = a.tail_pos;
	durable = seg.seq - 1;
	while (n--) {
		seg.first_txn = seg.last_txn + 1;
		seg.last_txn += 3;
		seg.durable_seq = durable;
		if (used > s->g.ring - s->g.max_seg - s->g.unit) {
			if (limit || used > 2 * s->g.ring)
				break;
			s->sealed = true;
		}
		if (s->odd && fuzz_u8(in) & 1) {
			odd_segment(s, in, s->epoch, &seg);
		} else {
			advfs5_log_begin(&b, page, s->g.max_seg);
			add_records(s, in, &b, seg.seq, a.tail_seq, work);
			FUZZ_CHECK(write_segment(s, &b, page, s->epoch, &seg));
		}
		remember(s, &seg);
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
	a.clean = n & 2 && (s->odd || a.durable_seq == seg.seq - 1);
	if (a.clean && a.durable_seq != seg.seq - 1)
		s->sealed = true;
	write_anchor(s, 0, &a);
	a.generation -= n & 1;
	write_anchor(s, 1, &a);
	s->a = a;
}

/* ------------------------------------------------------------------ */
/* Damage                                                             */
/* ------------------------------------------------------------------ */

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

/* A field of a record, with the piece that follows most of them */
static const struct fuzz_field rec_field[] = {
	FUZZ_FIELD(advfs5_rec_t, type),
	FUZZ_FIELD(advfs5_rec_t, flags),
	FUZZ_FIELD(advfs5_rec_t, len),
	FUZZ_FIELD(advfs5_rec_t, vd),
	FUZZ_FIELD(advfs5_rec_t, blk),
	{ sizeof(advfs5_rec_t) + offsetof(advfs5_piece_t, base_seq), 8 },
	{ sizeof(advfs5_rec_t) + offsetof(advfs5_piece_t, off), 2 },
	{ sizeof(advfs5_rec_t) + offsetof(advfs5_piece_t, len), 2 },
};

static const struct fuzz_field seg_field[] = {
	FUZZ_FIELD(advfs5_seg_t, magic),
	FUZZ_FIELD(advfs5_seg_t, type),
	FUZZ_FIELD(advfs5_seg_t, hdr_len),
	FUZZ_FIELD(advfs5_seg_t, seq),
	FUZZ_FIELD(advfs5_seg_t, pos),
	FUZZ_FIELD(advfs5_seg_t, pages),
	FUZZ_FIELD(advfs5_seg_t, prev_crc),
	FUZZ_FIELD(advfs5_seg_t, durable_seq),
	FUZZ_FIELD(advfs5_seg_t, recs),
};

static const struct fuzz_field page_field[] = {
	FUZZ_FIELD(advfs5_logpg_t, magic),
	FUZZ_FIELD(advfs5_logpg_t, crc32c),
	FUZZ_FIELD(advfs5_logpg_t, meta_uuid),
	FUZZ_FIELD(advfs5_logpg_t, epoch),
	FUZZ_FIELD(advfs5_logpg_t, seq),
	FUZZ_FIELD(advfs5_logpg_t, index),
	FUZZ_FIELD(advfs5_logpg_t, pages),
	FUZZ_FIELD(advfs5_logpg_t, used),
};

static const struct fuzz_field foot_field[] = {
	FUZZ_FIELD(advfs5_foot_t, magic),
	FUZZ_FIELD(advfs5_foot_t, pages),
	FUZZ_FIELD(advfs5_foot_t, seq),
	FUZZ_FIELD(advfs5_foot_t, stream_len),
	FUZZ_FIELD(advfs5_foot_t, crc_crc),
};

static const struct fuzz_field anchor_field[] = {
	FUZZ_FIELD(advfs5_anchor_t, magic),
	FUZZ_FIELD(advfs5_anchor_t, rev),
	FUZZ_FIELD(advfs5_anchor_t, meta_uuid),
	FUZZ_FIELD(advfs5_anchor_t, generation),
	FUZZ_FIELD(advfs5_anchor_t, epoch),
	FUZZ_FIELD(advfs5_anchor_t, tail_pos),
	FUZZ_FIELD(advfs5_anchor_t, tail_seq),
	FUZZ_FIELD(advfs5_anchor_t, ring_pages),
	FUZZ_FIELD(advfs5_anchor_t, flags),
	FUZZ_FIELD(advfs5_anchor_t, which),
	FUZZ_FIELD(advfs5_anchor_t, align_size),
	FUZZ_FIELD(advfs5_anchor_t, max_seg),
	FUZZ_FIELD(advfs5_anchor_t, max_flight),
	FUZZ_FIELD(advfs5_anchor_t, durable_seq),
	FUZZ_FIELD(advfs5_anchor_t, crc32c),
};

/* Byte at of the stream of a segment, NULL behind its end */
static uint8_t *
stream_byte(struct state *s, uint32_t seg, uint32_t at)
{
	if (at / PAYLOAD >= s->seg[seg].pages)
		return NULL;
	return ring_page(s, s->seg[seg].pos + at / (uint32_t)PAYLOAD) +
	    sizeof(advfs5_logpg_t) + at % PAYLOAD;
}

static bool
anchor_right(struct state *s, int which)
{
	const advfs5_anchor_t *a = (const advfs5_anchor_t *)(s->disk +
	    advfs5_log_anchor_off(&s->g, which));

	return ADVFS_R32(a->crc32c) == advfs5_crc32c(a, 124);
}

/* Returns the page in the ring, or MAX_RING if it was only copied */
static uint32_t
hit_ring(struct state *s, struct fuzz_in *in, uint8_t what)
{
	const uint32_t n = fuzz_u16(in), seg = n % s->segs;
	uint32_t page = s->seg[seg].pos + (n >> 8) % s->seg[seg].pages, i;
	uint8_t which = fuzz_u8(in), *at[8];
	const struct fuzz_field *f;
	advfs5_logpg_t *p;
	advfs5_foot_t *end;
	uint32_t used;
	size_t k;

	switch (what & 7) {
	case 0:
		/* The contents of another page, as from a write to a wrong place */
		memmove(ring_page(s, page), ring_page(s, which & 1 ?
		    s->seg[0].pos + fuzz_u8(in) : fuzz_u8(in)), PG);
		return MAX_RING;
	case 1:
		/* Any byte of the ring */
		ring_page(s, n)[fuzz_u16(in) % PG] ^= (uint8_t)(1 + which % 255);
		return n % s->g.ring;
	case 2:
		p = (advfs5_logpg_t *)ring_page(s, page);
		used = ADVFS_R32(p->used);
		fuzz_hit(in, p, FUZZ_PICK(page_field, which));
		/* The end of the segment can have the same wrong length */
		end = (advfs5_foot_t *)(ring_page(s, s->seg[seg].pos +
		    s->seg[seg].pages - 1) + PG - sizeof(*end));
		if (n & 0x40)
			end->stream_len = ADVFS_W64(ADVFS_R64(end->stream_len) +
			    ADVFS_R32(p->used) - used);
		return page % s->g.ring;
	case 3:
		page = s->seg[seg].pos + s->seg[seg].pages - 1;
		fuzz_hit(in, ring_page(s, page) + PG - sizeof(advfs5_foot_t),
		    FUZZ_PICK(foot_field, which));
		return page % s->g.ring;
	case 4:
		page = s->seg[seg].pos;
		fuzz_hit(in, ring_page(s, page) + sizeof(advfs5_logpg_t),
		    FUZZ_PICK(seg_field, which));
		return page % s->g.ring;
	}
	/* The rest hits records */
	if (s->recs == 0)
		return MAX_RING;
	i = n % s->recs;
	f = FUZZ_PICK(rec_field, which);
	page = s->rec[i].at + (uint32_t)f->off;
	for (k = 0; k < f->len; k++) {
		at[k] = stream_byte(s, s->rec[i].seg, page + k);
		if (at[k] == NULL)
			return MAX_RING;
	}
	fuzz_change(in, at, f->len);
	return (s->seg[s->rec[i].seg].pos + page / (uint32_t)PAYLOAD) %
	    s->g.ring;
}

/* The last record of a segment gets shorter, and all that says so agrees. Or it is for
 * the last volume or block that there can be, or for the one behind that. */
static void
short_end(struct state *s, uint32_t seg, uint8_t how)
{
	uint8_t *page = ring_page(s, s->seg[seg].pos + s->seg[seg].pages - 1);
	advfs5_foot_t *f = (advfs5_foot_t *)(page + PG - sizeof(*f));
	const uint32_t end = (uint32_t)ADVFS_R64(f->stream_len);
	advfs5_piece_t p;
	advfs5_logpg_t *h;
	advfs5_rec_t rec;
	uint32_t i, k, at = 0, less;

	for (i = 0; i < s->recs; i++)
		if (s->rec[i].seg == seg)
			at = s->rec[i].at;
	if (at == 0 || end > s->seg[seg].pages * PAYLOAD)
		return;
	for (k = 0; k < sizeof(rec) + sizeof(p); k++) {
		const uint8_t *c = stream_byte(s, seg, at + k);

		if (c == NULL)
			return;
		if (k < sizeof(rec))
			((uint8_t *)&rec)[k] = *c;
		else
			((uint8_t *)&p)[k - sizeof(rec)] = *c;
	}
	h = (advfs5_logpg_t *)ring_page(s, s->seg[seg].pos + (end - 1) /
	    (uint32_t)PAYLOAD);
	less = how & 0x10 ? ADVFS_R16(p.len) : 1 + how % 8;
	if (how & 0x40) {
		if (how & 1)
			rec.vd = ADVFS_W16((uint16_t)(255 + (how >> 1 & 1)));
		else
			rec.blk = ADVFS_W64((1ULL << 52) - 1 + (how >> 1 & 1));
		less = 0;
	} else if (ADVFS_R16(rec.type) != ADVFS5_REC_PIECE ||
	    at + ADVFS_R32(rec.len) != end || less > ADVFS_R16(p.len) ||
	    less >= ADVFS_R32(h->used))
		return;
	if (less)
		p.len = ADVFS_W16((uint16_t)(ADVFS_R16(p.len) - less));
	rec.len = ADVFS_W32(ADVFS_R32(rec.len) - less);
	h->used = ADVFS_W32(ADVFS_R32(h->used) - less);
	f->stream_len = ADVFS_W64((uint64_t)end - less);
	for (k = 0; k < sizeof(rec) + sizeof(p); k++)
		*stream_byte(s, seg, at + k) = k < sizeof(rec) ?
		    ((uint8_t *)&rec)[k] : ((uint8_t *)&p)[k - sizeof(rec)];
}

/* A segment has one page less, which its header, footer and pages say too. So it is
 * not a multiple of the unit, if that is not one page. */
static void
less_pages(struct state *s, uint32_t seg)
{
	const uint32_t pos = s->seg[seg].pos, n = s->seg[seg].pages - 1;
	advfs5_logpg_t *p;
	advfs5_foot_t *f;
	uint32_t i;

	if (n == 0)
		return;
	p = (advfs5_logpg_t *)ring_page(s, pos + n - 1);
	if (ADVFS_R32(p->used) > PAYLOAD - sizeof(*f) ||
	    ADVFS_R32(((advfs5_logpg_t *)ring_page(s, pos + n))->used))
		return;
	f = (advfs5_foot_t *)((uint8_t *)p + PG - sizeof(*f));
	memcpy(f, ring_page(s, pos + n) + PG - sizeof(*f), sizeof(*f));
	f->pages = ADVFS_W32(n);
	for (i = 0; i < n; i++)
		((advfs5_logpg_t *)ring_page(s, pos + i))->pages =
		    ADVFS_W32(n);
	((advfs5_seg_t *)(ring_page(s, pos) + sizeof(*p)))->pages =
	    ADVFS_W32(n);
	s->seg[seg].pages = n;
}

static void
damage(struct state *s, struct fuzz_in *in, bool honest)
{
	const uint8_t what = fuzz_u8(in);
	uint32_t page, i;

	if (what >> 5 == 0) {
		const int which = what & 1;
		uint8_t *p = s->disk + advfs5_log_anchor_off(&s->g, which);
		const uint8_t n = fuzz_u8(in);

		if (n & 0x80)
			p[fuzz_u16(in) % PG] ^= (uint8_t)(1 + (n & 0x7F));
		else
			fuzz_hit(in, p, FUZZ_PICK(anchor_field, n));
		if (!honest && what & 2)
			((advfs5_anchor_t *)p)->crc32c =
			    ADVFS_W32(advfs5_crc32c(p, 124));
		/* Found by chance, or as the fuzzer knows how to compare */
		if (anchor_right(s, which) && memcmp(p, s->good +
		    advfs5_log_anchor_off(&s->g, which), ANCHOR) != 0)
			s->sealed = true;
		return;
	}
	if (!honest && (what & 0x0F) == 7) {
		const uint32_t seg = fuzz_u8(in) % s->segs;
		const uint8_t how = fuzz_u8(in);

		if (how & 0x20)
			less_pages(s, seg);
		else
			short_end(s, seg, how);
		seal_all(s);
		s->sealed = true;
		return;
	}
	page = hit_ring(s, in, what);
	if (!honest && what & 0x08) {
		if (page != MAX_RING)
			(void)seal_page(ring_page(s, page));
	} else if (!honest) {
		seal_all(s);
		s->sealed = true;
		return;
	}
	/* The bytes of a field can be in the next page too */
	for (i = 0; page != MAX_RING && i < 2; i++) {
		const uint8_t *p = ring_page(s, page + i);

		if (ADVFS_R32(((const advfs5_logpg_t *)p)->crc32c) ==
		    advfs5_crc32c_hole(p, PG, offsetof(advfs5_logpg_t,
		    crc32c)) && memcmp(p, s->good + (p - s->disk), PG) != 0)
			s->sealed = true;
	}
}

/* ------------------------------------------------------------------ */
/* Reading                                                            */
/* ------------------------------------------------------------------ */

static struct advfs5_log_blk *
find_blk(void *ctx, uint32_t vd, uint64_t blk)
{
	struct state *s = ctx;

	FUZZ_CHECK(vd >= 1 && vd <= 255 && blk < 1ULL << 52);
	return blk_find(vd, blk) < BLKS ? &s->got[blk_find(vd, blk)].b : NULL;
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

/* What the text says about an anchor, again */
static enum advfs5_log_state
slow_anchor(const struct state *s, int which, struct advfs5_log_geo *g)
{
	const advfs5_anchor_t *a = (const advfs5_anchor_t *)(s->disk +
	    advfs5_log_anchor_off(&s->g, which));
	uint64_t tail = ADVFS_R64(a->tail_seq);

	if (ADVFS_R32(a->magic) != ADVFS5_ANCHOR_MAGIC ||
	    ADVFS_R32(a->crc32c) != advfs5_crc32c(a, 124) ||
	    memcmp(a->meta_uuid, s->g.uuid, 16) != 0 ||
	    ADVFS_R32(a->which) != (uint32_t)which)
		return ADVFS5_LOG_ANCHOR;
	if (ADVFS_R32(a->rev) != 1 || ADVFS_R32(a->flags) > 1)
		return ADVFS5_LOG_NEWER;
	if (ADVFS_R64(a->ring_pages) != s->g.ring ||
	    ADVFS_R32(a->align_size) != s->g.unit * PG ||
	    ADVFS_R64(a->tail_pos) >= s->g.ring ||
	    ADVFS_R64(a->tail_pos) % s->g.unit)
		return ADVFS5_LOG_ANCHOR;
	if (tail == 0 || tail > ADVFS_R64(a->durable_seq) ||
	    ADVFS_R64(a->durable_seq) >= 1ULL << 63)
		return ADVFS5_LOG_ANCHOR;
	*g = s->g;
	g->max_seg = ADVFS_R32(a->max_seg);
	g->max_flight = ADVFS_R32(a->max_flight);
	if (g->max_seg == 0 || g->max_seg > s->g.ring / 4 ||
	    g->max_seg % s->g.unit || g->max_flight < 1 || g->max_flight > 4) {
		*g = s->g;
		return ADVFS5_LOG_ANCHOR;
	}
	return ADVFS5_LOG_OK;
}

struct slow_seg {
	uint64_t	seq, durable;
	uint32_t	pages, prev, crc, len;
};

/* A segment, all of its pages at once. Its stream is then in *stream. */
static enum advfs5_log_state
slow_segment(struct state *s, const struct advfs5_log_geo *g, uint64_t epoch,
    uint32_t pos, struct slow_seg *seg, uint8_t *stream)
{
	const advfs5_seg_t *h = (const advfs5_seg_t *)stream;
	const advfs5_logpg_t *p = (const advfs5_logpg_t *)ring_page(s, pos);
	const uint32_t pages = ADVFS_R32(p->pages);
	const advfs5_foot_t *f;
	uint32_t i, crcs = 0;

	seg->seq = ADVFS_R64(p->seq);
	seg->pages = pages;
	seg->len = 0;
	if (pages == 0 || pages > g->max_seg || pages % g->unit)
		return ADVFS5_LOG_TAIL;
	for (i = 0; i < pages; i++) {
		uint32_t used;

		p = (const advfs5_logpg_t *)ring_page(s, pos + i);
		used = ADVFS_R32(p->used);
		if (ADVFS_R32(p->magic) != ADVFS5_LOGPG_MAGIC ||
		    memcmp(p->meta_uuid, s->g.uuid, 16) != 0 ||
		    ADVFS_R64(p->epoch) != epoch ||
		    ADVFS_R64(p->seq) != seg->seq ||
		    ADVFS_R32(p->index) != i || ADVFS_R32(p->pages) != pages ||
		    used > PAYLOAD - (i == pages - 1 ? sizeof(*f) : 0) ||
		    ADVFS_R32(p->crc32c) != advfs5_crc32c_hole(p, PG,
		    offsetof(advfs5_logpg_t, crc32c)))
			return ADVFS5_LOG_TAIL;
		/* Only the last page with something can have room */
		if (used && seg->len != i * PAYLOAD)
			return ADVFS5_LOG_TAIL;
		memcpy(stream + seg->len, p + 1, used);
		seg->len += used;
		if (i < pages - 1)
			crcs = advfs5_crc32c_more(crcs, &p->crc32c, 4);
	}
	seg->crc = ADVFS_R32(p->crc32c);
	f = (const advfs5_foot_t *)((const uint8_t *)p + PG - sizeof(*f));
	if (ADVFS_R32(f->magic) != ADVFS5_FOOT_MAGIC ||
	    ADVFS_R32(f->pages) != pages || ADVFS_R64(f->seq) != seg->seq ||
	    ADVFS_R64(f->stream_len) != seg->len ||
	    ADVFS_R32(f->crc_crc) != crcs)
		return ADVFS5_LOG_TAIL;
	if (seg->len < sizeof(*h) || ADVFS_R32(h->magic) != ADVFS5_SEG_MAGIC ||
	    ADVFS_R64(h->seq) != seg->seq ||
	    ADVFS_R64(h->pos) != pos % g->ring ||
	    ADVFS_R32(h->pages) != pages ||
	    ADVFS_R64(h->durable_seq) >= seg->seq)
		return ADVFS5_LOG_TAIL;
	seg->durable = ADVFS_R64(h->durable_seq);
	seg->prev = ADVFS_R32(h->prev_crc);
	return ADVFS_R16(h->type) == ADVFS5_SEG_MERGED &&
	    ADVFS_R16(h->hdr_len) == sizeof(*h) ? ADVFS5_LOG_OK :
	    ADVFS5_LOG_NEWER;
}

/* Which segments count? The same rules without any reading errors. */
static enum advfs5_log_state
slow_scan(struct state *s, const struct advfs5_log_scan *scan, uint8_t *stream)
{
	const advfs5_anchor_t *a[2], *best;
	enum advfs5_log_state state[2], one;
	struct advfs5_log_geo g[2], *geo;
	uint32_t i, pos, used = 0, prev = 0;
	uint64_t seq, epoch;
	struct slow_seg seg;

	for (i = 0; i < 2; i++) {
		a[i] = (const advfs5_anchor_t *)(s->disk +
		    advfs5_log_anchor_off(&s->g, (int)i));
		state[i] = slow_anchor(s, (int)i, &g[i]);
	}
	if (state[0] == ADVFS5_LOG_NEWER || state[1] == ADVFS5_LOG_NEWER)
		return ADVFS5_LOG_NEWER;
	if (state[0] != ADVFS5_LOG_OK && state[1] != ADVFS5_LOG_OK)
		return ADVFS5_LOG_ANCHOR;
	i = state[0] != ADVFS5_LOG_OK || (state[1] == ADVFS5_LOG_OK &&
	    ADVFS_R64(a[1]->generation) > ADVFS_R64(a[0]->generation));
	best = a[i];
	geo = &g[i];
	FUZZ_CHECK(scan->best == (int)i &&
	    scan->valid[0] == (state[0] == ADVFS5_LOG_OK) &&
	    scan->valid[1] == (state[1] == ADVFS5_LOG_OK));
	FUZZ_CHECK(scan->same == (scan->valid[0] && scan->valid[1] &&
	    a[0]->generation == a[1]->generation));
	epoch = ADVFS_R64(best->epoch);
	pos = (uint32_t)ADVFS_R64(best->tail_pos);
	for (seq = ADVFS_R64(best->tail_seq);; seq++) {
		one = slow_segment(s, geo, epoch, pos, &seg, stream);
		if (one == ADVFS5_LOG_NEWER)
			return one;
		if (one != ADVFS5_LOG_OK || seg.seq != seq ||
		    used + seg.pages > geo->ring - geo->unit ||
		    (used && seg.prev != prev))
			break;
		used += seg.pages;
		prev = seg.crc;
		pos = (pos + seg.pages) % geo->ring;
	}
	FUZZ_CHECK(scan->used == used);
	FUZZ_CHECK(used == 0 || scan->last.seq == seq - 1);
	/* Is it known that the next one was durable? */
	one = used ? ADVFS5_LOG_GAP : ADVFS5_LOG_TAIL;
	if (ADVFS_R64(best->durable_seq) >= seq)
		return one;
	if (best->flags && ADVFS_R64(best->durable_seq) == seq - 1)
		return ADVFS5_LOG_OK;
	for (i = geo->unit; i < geo->ring - used; i += geo->unit) {
		enum advfs5_log_state later = slow_segment(s, geo, epoch,
		    pos + i, &seg, stream);

		if (seg.seq <= seq || later == ADVFS5_LOG_TAIL)
			continue;
		if (later == ADVFS5_LOG_NEWER || seg.durable >= seq)
			return later == ADVFS5_LOG_NEWER ? later : one;
	}
	return ADVFS5_LOG_OK;
}

/* The records of a segment, whose bytes are in memory. If there are too few of them the
 * answer is few. */
static enum advfs5_log_state
slow_records(struct state *s, const uint8_t *stream, uint32_t len, uint64_t seq,
    uint64_t tail, enum advfs5_log_state few)
{
	uint32_t recs, at = sizeof(advfs5_seg_t);

	if (len < at)
		return few;
	recs = ADVFS_R32(((const advfs5_seg_t *)stream)->recs);
	for (; recs; recs--) {
		const advfs5_rec_t *r = (const advfs5_rec_t *)(stream + at);
		const uint32_t left = len - at;
		const advfs5_piece_t *p = (const advfs5_piece_t *)(r + 1);
		const uint8_t *data = (const uint8_t *)p;
		uint32_t off = 0, n = s->blk_size, head = sizeof(*r), type;
		uint64_t base = seq, i;

		if (left < sizeof(*r))
			return few;
		i = ADVFS_R64(r->blk);
		type = ADVFS_R16(r->type);
		if (ADVFS_R16(r->vd) < 1 || ADVFS_R16(r->vd) > 255 || i >> 52)
			return ADVFS5_LOG_RECORD;
		if (r->flags || (type != ADVFS5_REC_WHOLE &&
		    type != ADVFS5_REC_PIECE))
			return ADVFS5_LOG_NEWER;
		if (type == ADVFS5_REC_PIECE) {
			head += sizeof(*p);
			if (left < head)
				return few;
			base = ADVFS_R64(p->base_seq);
			off = ADVFS_R16(p->off);
			n = ADVFS_R16(p->len);
			data += sizeof(*p);
		}
		if (n == 0 || off % 8 || n % 8 || off + n > s->blk_size ||
		    ADVFS_R32(r->len) != head + n)
			return ADVFS5_LOG_RECORD;
		i = blk_find(ADVFS_R16(r->vd), i);
		/* A piece for a block that is in its place already */
		if (base >= tail) {
			if (i >= BLKS)
				return ADVFS5_LOG_CALLER;
			if (type == ADVFS5_REC_WHOLE)
				s->slow[i].b.base = seq;
			else if (s->slow[i].b.base != base)
				return ADVFS5_LOG_BASE;
			s->slow[i].b.last = seq;
		}
		if (left - head < n)
			return few;
		if (base >= tail)
			memcpy(s->slow[i].b.data + off, data, n);
		at += head + n;
	}
	return at == len ? ADVFS5_LOG_OK : ADVFS5_LOG_RECORD;
}

/* Replay the segments that were taken into slow[], with all of a segment in memory */
static enum advfs5_log_state
slow_replay(struct state *s, const struct advfs5_log_geo *g,
    const struct advfs5_log_scan *scan, uint8_t *stream)
{
	const uint64_t tail = scan->anchor.tail_seq;
	uint32_t pos = scan->anchor.tail_pos;
	enum advfs5_log_state state;
	struct slow_seg seg;
	uint64_t seq;

	blks_clear(s, s->slow);
	for (seq = tail; seq <= scan->last.seq; seq++) {
		FUZZ_CHECK(slow_segment(s, g, scan->anchor.epoch, pos, &seg,
		    stream) == ADVFS5_LOG_OK && seg.seq == seq);
		pos = (pos + seg.pages) % g->ring;
		state = slow_records(s, stream, seg.len, seq, tail,
		    ADVFS5_LOG_RECORD);
		if (state != ADVFS5_LOG_OK)
			return state;
	}
	return ADVFS5_LOG_OK;
}

/* Can this page be read, and is it page i of segment seq, that has so many pages? */
static bool
late_good(struct state *s, const struct advfs5_log_scan *scan, uint32_t pos,
    uint32_t i, uint64_t seq, uint32_t pages)
{
	const advfs5_logpg_t *p = (const advfs5_logpg_t *)ring_page(s, pos + i);

	return !(s->bad_err[2] &&
	    s->bad[2] == s->g.unit + (pos + i) % s->g.ring) &&
	    ADVFS_R32(p->magic) == ADVFS5_LOGPG_MAGIC &&
	    memcmp(p->meta_uuid, s->g.uuid, 16) == 0 &&
	    ADVFS_R64(p->epoch) == scan->anchor.epoch &&
	    ADVFS_R64(p->seq) == seq && ADVFS_R32(p->index) == i &&
	    ADVFS_R32(p->pages) == pages && ADVFS_R32(p->used) <= PAYLOAD -
	    (i == pages - 1 ? sizeof(advfs5_foot_t) : 0) &&
	    ADVFS_R32(p->crc32c) == advfs5_crc32c_hole(p, PG,
	    offsetof(advfs5_logpg_t, crc32c));
}

/*
 * The same for a ring that has changed since the scan. The replay looks at each page
 * again, but not at the end of a segment or how one leads to the next. So a page with
 * a right checksum in place of another can be taken; only something that writes to
 * the log during a mount can make one.
 */
static enum advfs5_log_state
late_replay(struct state *s, const struct advfs5_log_geo *g,
    const struct advfs5_log_scan *scan, uint8_t *stream)
{
	uint32_t pos = scan->anchor.tail_pos;
	uint64_t seq;

	blks_clear(s, s->slow);
	for (seq = scan->anchor.tail_seq; seq <= scan->last.seq; seq++) {
		const uint32_t pages = ADVFS_R32(
		    ((const advfs5_logpg_t *)ring_page(s, pos))->pages);
		uint32_t i, len = 0;
		enum advfs5_log_state state;
		bool good = true;

		if (pages == 0 || pages > g->max_seg || pages % g->unit)
			return ADVFS5_LOG_IO;
		/* All bytes up to a page that is empty or not good */
		for (i = 0; i < pages; i++) {
			const advfs5_logpg_t *p =
			    (const advfs5_logpg_t *)ring_page(s, pos + i);

			good = late_good(s, scan, pos, i, seq, pages);
			if (!good || p->used == 0)
				break;
			memcpy(stream + len, p + 1, ADVFS_R32(p->used));
			len += ADVFS_R32(p->used);
		}
		if (i == 0 && !good)
			return ADVFS5_LOG_IO;
		state = slow_records(s, stream, len, seq, scan->anchor.tail_seq,
		    good ? ADVFS5_LOG_RECORD : ADVFS5_LOG_IO);
		if (state != ADVFS5_LOG_OK)
			return state;
		/* Nothing may follow */
		for (; i < pages; i++) {
			if (!late_good(s, scan, pos, i, seq, pages))
				return ADVFS5_LOG_IO;
			if (((const advfs5_logpg_t *)ring_page(s, pos + i))->used)
				return ADVFS5_LOG_RECORD;
		}
		pos = (pos + pages) % g->ring;
	}
	return ADVFS5_LOG_OK;
}

/* Something goes wrong after the scan. Returns what the page and the next one were
 * before, NULL if only reading fails. */
static uint8_t *
late_begin(struct state *s, uint8_t what, uint32_t page)
{
	uint8_t *p = ring_page(s, page), *next = ring_page(s, page + 1), *was;
	const uint8_t how = what >> 3;

	switch (what & 7) {
	case 0:
		s->bad[2] = s->g.unit + page % s->g.ring;
		s->bad_err[2] = how & 1 ? -5 : ADVFS5_LOG_MEDIUM;
		return NULL;
	case 1:
		/* Once, which the next try hides, or twice, or from then on */
		s->late_reads = how & 1 ? 2 : how & 2 ? ~0U : 1;
		s->late_read = 1U + (s->each ? page : page % 32);
		return NULL;
	}
	was = malloc(2 * PG);
	FUZZ_CHECK(was != NULL);
	memcpy(was, p, PG);
	memcpy(was + PG, next, PG);
	switch (what & 7) {
	case 2:
		/* The next page, or a new segment */
		memmove(p, next, PG);
		break;
	case 3:
		((advfs5_logpg_t *)p)->used = ADVFS_W32((uint32_t)how * 130U);
		(void)seal_page(p);
		break;
	case 4:
		((advfs5_logpg_t *)p)->pages = ADVFS_W32((uint32_t)how);
		(void)seal_page(p);
		break;
	case 5:
		((advfs5_seg_t *)(p + sizeof(advfs5_logpg_t)))->recs ^=
		    ADVFS_W32(1U << how);
		(void)seal_page(p);
		break;
	case 6:
		/* The length in the first record, if this is a first page */
		p[sizeof(advfs5_logpg_t) + sizeof(advfs5_seg_t) + how] ^= 8;
		(void)seal_page(p);
		break;
	default:
		if (how < 16) {
			p[what * 131U % PG] ^= what;
			break;
		}
		/* An empty page in the middle: all is in the next one. The
		 * first page has the header, and the replay does not look
		 * whether only that one is empty: the scan did. */
		if (((advfs5_logpg_t *)p)->index == 0)
			break;
		memcpy(next + sizeof(advfs5_logpg_t),
		    p + sizeof(advfs5_logpg_t), PAYLOAD);
		((advfs5_logpg_t *)next)->used = ((advfs5_logpg_t *)p)->used;
		((advfs5_logpg_t *)p)->used = 0;
		(void)seal_page(p);
		(void)seal_page(next);
	}
	return was;
}

/* The replay of a log that the scan has taken, with all that goes wrong late */
static void
late(struct state *s, struct advfs5_log_io *io, const struct advfs5_log_geo *g,
    const struct advfs5_log_scan *scan, uint8_t *stream)
{
	const uint64_t all = 4U + 8U * (uint64_t)s->g.ring;
	uint32_t i, k;

	for (k = 0; k < (s->each ? EACH : s->lates); k++) {
		/* A read and the next try */
		const uint8_t what = s->each ? 1 << 3 | 1 : s->late[k].how;
		const uint16_t raw = s->each ? k : s->late[k].page;
		uint32_t page = raw;
		enum advfs5_log_state state, want;
		uint8_t *was;

		/* Mostly one that is needed, or where a record goes on */
		if (!s->each && raw & 0x300)
			page = s->seg[raw % 256 % s->segs].pos + (raw >> 10) % 8;
		for (i = raw % 64; !s->each && raw & 0x8000 && i < s->recs; i++) {
			const uint32_t at = s->rec[i].at / (uint32_t)PAYLOAD + 1;

			if ((s->rec[i].at + 39) / PAYLOAD == at) {
				page = s->seg[s->rec[i].seg].pos + at;
				break;
			}
		}
		was = late_begin(s, what, page);
		want = late_replay(s, g, scan, stream);
		/* What the scan has read last would still be there */
		io->n = 0;
		blks_clear(s, s->got);
		s->reads = s->again = 0;
		s->failed = 0;
		state = advfs5_log_replay(io, g, scan, s->blk_size, find_blk, s);
		FUZZ_CHECK(s->reads <= all);
		FUZZ_CHECK(io->error == s->failed);
		if (s->late_read && s->late_reads > 1 && s->reads >= s->late_read)
			FUZZ_CHECK(state == ADVFS5_LOG_IO && s->failed == -5);
		else
			FUZZ_CHECK(state == want);
		for (i = 0; i < BLKS && state == ADVFS5_LOG_OK; i++)
			FUZZ_CHECK(s->got[i].b.base == s->slow[i].b.base &&
			    s->got[i].b.last == s->slow[i].b.last &&
			    memcmp(s->got[i].b.data, s->slow[i].b.data,
			    s->blk_size) == 0);
		if (s->each && s->reads < s->late_read)
			k = EACH;
		s->bad_err[2] = 0;
		s->late_read = 0;
		if (was != NULL) {
			memcpy(ring_page(s, page), was, PG);
			memcpy(ring_page(s, page + 1), was + PG, PG);
		}
		free(was);
	}
	io->n = 0;
	s->failed = 0;
}

/* The same scan again, but one read fails, in any place. Once is hidden by the next
 * try, but not for an anchor. */
static void
late_scan(struct state *s, struct advfs5_log_io *io, enum advfs5_log_state want)
{
	const uint64_t reads = s->reads;
	struct advfs5_log_scan scan;
	struct advfs5_log_geo g;
	enum advfs5_log_state state;
	uint32_t k;

	for (k = 0; k < (s->each ? EACH : s->lates) && k <= reads; k++) {
		const uint8_t how = s->each ? 1 : s->late[k].how;

		g = s->g;
		s->late_reads = how & 1 ? 2 : how & 2 ? ~0U : 1;
		s->late_read = 1U + (s->each ? k :
		    (uint32_t)(s->late[k].page % (reads + 2)));
		io->n = 0;
		s->reads = s->again = 0;
		s->failed = 0;
		state = advfs5_log_scan(io, &g, &scan);
		FUZZ_CHECK(io->error == s->failed);
		if (s->reads < s->late_read) {
			FUZZ_CHECK(state == want && !s->failed);
		} else if (s->late_reads > 1) {
			FUZZ_CHECK(state == ADVFS5_LOG_IO && s->failed == -5);
		} else {
			FUZZ_CHECK(state == (s->failed ? ADVFS5_LOG_IO : want));
		}
		s->late_read = 0;
	}
	io->n = 0;
	s->failed = 0;
}

static enum advfs5_log_state
mount(struct state *s, uint8_t *buf, uint32_t buf_pages,
    struct advfs5_log_geo *g, struct advfs5_log_scan *scan)
{
	struct advfs5_log_io io = { .read = log_read, .ctx = s, .buf = buf,
		.buf_pages = buf_pages };
	const uint64_t all = 4U + 8U * (uint64_t)s->g.ring;
	const bool errors = s->bad_err[0] || s->bad_err[1];
	uint8_t *stream = malloc((size_t)s->g.ring * PAYLOAD);
	enum advfs5_log_state state, want;
	uint32_t i;

	FUZZ_CHECK(stream != NULL);
	*g = s->g;
	blks_clear(s, s->got);
	s->reads = s->again = 0;
	s->failed = 0;
	state = advfs5_log_scan(&io, g, scan);
	FUZZ_CHECK(advfs5_log_strstate(state)[0] != '\0');
	FUZZ_CHECK(s->reads <= all);
	/* Nobody knows what such an error means for the log */
	FUZZ_CHECK(io.error == s->failed);
	if (s->failed)
		FUZZ_CHECK(state == ADVFS5_LOG_IO);
	for (i = 0; scan->bad_page != ADVFS5_LOG_NO_PAGE; i++) {
		FUZZ_CHECK(i < 2);
		if (s->bad_err[i] && s->bad[i] == s->g.unit + scan->bad_page)
			break;
	}
	if (!errors)
		FUZZ_CHECK(state == slow_scan(s, scan, stream));
	if (!errors)
		late_scan(s, &io, state);
	if (state != ADVFS5_LOG_OK) {
		free(stream);
		return state;
	}
	FUZZ_CHECK(advfs5_log_geo_valid(g));
	FUZZ_CHECK(scan->used != 0 && scan->used <= g->ring - g->unit);
	FUZZ_CHECK(scan->last.seq >= scan->anchor.tail_seq &&
	    scan->last.seq >= scan->anchor.durable_seq);
	FUZZ_CHECK((scan->last.pos + scan->last.pages) % g->ring ==
	    (scan->anchor.tail_pos + scan->used) % g->ring);
	late(s, &io, g, scan, stream);
	want = slow_replay(s, g, scan, stream);
	free(stream);
	blks_clear(s, s->got);
	s->reads = s->again = 0;
	state = advfs5_log_replay(&io, g, scan, s->blk_size, find_blk, s);
	FUZZ_CHECK(advfs5_log_strstate(state)[0] != '\0');
	FUZZ_CHECK(s->reads <= all);
	FUZZ_CHECK(io.error == s->failed);
	/* It may refuse what it cannot read, but not take anything else */
	if (errors && state == ADVFS5_LOG_IO)
		return state;
	FUZZ_CHECK(!s->failed && state == want);
	for (i = 0; i < BLKS && state == ADVFS5_LOG_OK; i++)
		FUZZ_CHECK(s->got[i].b.base == s->slow[i].b.base &&
		    s->got[i].b.last == s->slow[i].b.last &&
		    memcmp(s->got[i].b.data, s->slow[i].b.data,
		    s->blk_size) == 0);
	return state;
}

/* ------------------------------------------------------------------ */
/* What has to come out                                               */
/* ------------------------------------------------------------------ */

static bool
anchor_good(const struct state *s, int which)
{
	const uint64_t off = advfs5_log_anchor_off(&s->g, which);
	uint32_t i;

	for (i = 0; i < 2; i++)
		if (s->bad_err[i] && s->bad[i] == off / PG)
			return false;
	return memcmp(s->disk + off, s->good + off, ANCHOR) == 0;
}

static bool
seg_good(struct state *s, uint32_t seg)
{
	uint32_t i, k;

	for (i = 0; i < s->seg[seg].pages; i++) {
		const uint8_t *p = ring_page(s, s->seg[seg].pos + i);

		if (memcmp(p, s->good + (p - s->disk), PG) != 0)
			return false;
		for (k = 0; k < 2; k++)
			if (s->bad_err[k] &&
			    s->bad[k] == (uint64_t)(p - s->disk) / PG)
				return false;
	}
	return true;
}

/* The first page of it that is not as it was cannot be read */
static bool
seg_unreadable(struct state *s, uint32_t seg)
{
	uint32_t i;

	for (i = 0; i < s->seg[seg].pages; i++) {
		const uint8_t *p = ring_page(s, s->seg[seg].pos + i);
		const uint64_t page = (uint64_t)(p - s->disk) / PG;

		if ((s->bad_err[0] && s->bad[0] == page) ||
		    (s->bad_err[1] && s->bad[1] == page))
			return true;
		if (memcmp(p, s->good + (p - s->disk), PG) != 0)
			return false;
	}
	return false;
}

/* The damage has wrong checksums, so there is just one right answer. Only an error
 * of the drive that is not about a page can give a refusal instead. */
static void
judge(struct state *s, enum advfs5_log_state state,
    const struct advfs5_log_scan *scan)
{
	const bool good[2] = { anchor_good(s, 0), anchor_good(s, 1) };
	const bool may_refuse = s->bad_err[0] < 0 ||
	    s->bad_err[1] < 0;
	const bool errors = s->bad_err[0] || s->bad_err[1];
	bool ends_here = true;
	uint32_t n, i;

	if (!good[0] && !good[1]) {
		FUZZ_CHECK(state == ADVFS5_LOG_ANCHOR || (state ==
		    ADVFS5_LOG_IO && errors));
		return;
	}
	/* The first segment that is not as it was. Was it durable, and does the
	 * anchor or a later one know? */
	for (n = 0; n < s->segs && seg_good(s, n); n++)
		;
	if (n < s->segs) {
		const uint64_t seq = s->a.tail_seq + n;

		ends_here = s->a.durable_seq < seq;
		for (i = n + 1; i < s->segs; i++)
			if (s->seg[i].durable >= seq && seg_good(s, i))
				ends_here = false;
	}
	if (state != ADVFS5_LOG_OK) {
		if (ends_here)
			FUZZ_CHECK(may_refuse && state == ADVFS5_LOG_IO);
		else if (seg_unreadable(s, n))
			FUZZ_CHECK(state == ADVFS5_LOG_IO);
		else if (!errors)
			FUZZ_CHECK(state == (n ? ADVFS5_LOG_GAP :
			    ADVFS5_LOG_TAIL));
		else
			FUZZ_CHECK(state == ADVFS5_LOG_IO || state == (n ?
			    ADVFS5_LOG_GAP : ADVFS5_LOG_TAIL));
		return;
	}
	FUZZ_CHECK(ends_here && n != 0);
	n--;
	FUZZ_CHECK(scan->last.seq == s->a.tail_seq + n &&
	    scan->last.pos == s->seg[n].pos &&
	    scan->last.pages == s->seg[n].pages);
	for (i = 0; i < BLKS; i++)
		FUZZ_CHECK(s->got[i].b.base == s->seg[n].blk[i].base &&
		    s->got[i].b.last == s->seg[n].blk[i].last &&
		    advfs5_crc32c(s->got[i].b.data, s->blk_size) ==
		    s->seg[n].blk[i].crc);
}

/* The mount has worked. Does the next one, after this one has begun to write? */
static void
go_on(struct state *s, uint8_t *buf, uint32_t buf_pages, uint8_t **page,
    const struct advfs5_log_geo *g, const struct advfs5_log_scan *scan)
{
	struct advfs5_log_scan next;
	struct advfs5_run_seg live[64];
	struct advfs5_log_seg seg = { 0 };
	struct advfs5_log_anchor a;
	struct advfs5_log_build b;
	struct advfs5_log_geo g2;
	struct advfs5_run r;
	uint32_t i;
	bool same;
	int first;

	/* Numbers that nobody gets to by counting */
	if (scan->anchor.generation >> 62 || scan->anchor.epoch >> 62 ||
	    scan->last.seq >> 62)
		return;
	s->g = *g;
	first = advfs5_run_recover(scan, &a);
	write_anchor(s, first, &a);
	/* A power cut here does not matter */
	same = mount(s, buf, buf_pages, &g2, &next) == ADVFS5_LOG_OK &&
	    next.last.seq == scan->last.seq;
	if (!same && s->sealed && scan->anchor.clean) {
		/* With a wrong mark for an unmount nobody looks for segments behind
		 * the last one. This anchor has no mark, and then they are found. */
		FUZZ_KNOWN(same);
		return;
	}
	FUZZ_CHECK(same);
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

/* One wrong number after the other in a right anchor */
static void
anchors(struct state *s, struct fuzz_in *in)
{
	uint32_t i;

	memcpy(s->disk, s->good, log_size(s));
	for (i = 0; i < 16 && in->n; i++) {
		const int which = fuzz_u8(in) & 1;
		uint8_t *p = s->disk + advfs5_log_anchor_off(&s->g, which);
		struct advfs5_log_geo g = s->g, g2 = s->g;
		enum advfs5_log_state state;
		struct advfs5_log_anchor a;

		fuzz_hit(in, p, FUZZ_PICK(anchor_field, fuzz_u8(in)));
		((advfs5_anchor_t *)p)->crc32c =
		    ADVFS_W32(advfs5_crc32c(p, 124));
		state = advfs5_log_anchor_check(p, &g, which, &a);
		FUZZ_CHECK(state == slow_anchor(s, which, &g2));
		FUZZ_CHECK(g.max_seg == g2.max_seg &&
		    g.max_flight == g2.max_flight);
		if (state != ADVFS5_LOG_OK)
			memcpy(p, s->good + (p - s->disk), ANCHOR);
	}
}

/* ------------------------------------------------------------------ */
/* What a writer asks for                                             */
/* ------------------------------------------------------------------ */

/* Numbers that no log can have are refused, and nothing is written for them */
static void
limits(struct fuzz_in *in)
{
	uint8_t *page[3], *data = calloc(1, 65536);
	struct advfs5_log_geo g = { .unit = fuzz_u8(in) % 20 };
	uint32_t vd, off, len, i, max = 1 + fuzz_u8(in) % 3, n = 0;
	struct advfs5_log_seg seg = { .seq = 2, .durable_seq = 1 };
	struct advfs5_log_build b;
	uint64_t blk, at, bytes;
	bool right, fits;

	FUZZ_CHECK(data != NULL);
	for (i = 0; i < 3; i++)
		page[i] = fuzz_alloc(PG);
	g.max_seg = (uint32_t)fuzz_num(in);
	/* Often just enough for the largest segment */
	g.ring = fuzz_u8(in) & 1 ? g.max_seg * 4 + fuzz_u8(in) % 3 - 1 :
	    (uint32_t)fuzz_num(in);
	g.max_flight = fuzz_u8(in) % 6;
	right = (g.unit == 1 || g.unit == 4 || g.unit == 16) &&
	    g.ring < 1U << 31 && g.ring % g.unit == 0 &&
	    g.max_seg >= 1 && g.max_seg <= 16384 && g.max_seg % g.unit == 0 &&
	    g.max_seg * 4 <= g.ring && g.max_flight >= 1 && g.max_flight <= 4;
	FUZZ_CHECK(advfs5_log_geo_valid(&g) == right);

	/* Just at the largest log and segment. The last page is far behind 2^32. */
	for (i = 0; i < 3 * 5 * 5; i++) {
		static const uint32_t unit[] = { 1, 4, 16 };

		g.unit = unit[i % 3];
		g.ring = ((1U << 31) - 2 * g.unit) + i / 3 % 5 * g.unit;
		g.max_seg = 16384 - 2 * g.unit + i / 15 * g.unit;
		g.max_flight = 4;
		FUZZ_CHECK(advfs5_log_geo_valid(&g) == (g.ring < 1U << 31 &&
		    g.max_seg <= 16384));
		bytes = 16384 * PAYLOAD - 34 + i % 5;
		FUZZ_CHECK(advfs5_log_pages(&g, bytes) ==
		    (bytes + 32 > 16384 * PAYLOAD ? 16384 + g.unit : 16384));
		bytes = 16384 * PAYLOAD - 2 + i % 5;
		FUZZ_CHECK((advfs5_log_pages(&g, bytes) == ~0U) ==
		    (bytes > 16384 * PAYLOAD));
		FUZZ_CHECK(advfs5_log_anchor_off(&g, 1) ==
		    ((uint64_t)g.unit + g.ring) * PG);
	}
	g.max_flight = 1;
	g.unit = 1;
	bytes = fuzz_num(in);
	i = advfs5_log_pages(&g, bytes);
	FUZZ_CHECK(bytes > 16384 * PAYLOAD ? i == ~0U : (uint64_t)i * PAYLOAD >=
	    bytes + 32 && (uint64_t)i * PAYLOAD < bytes + 32 + PAYLOAD);

	advfs5_log_begin(&b, page, max);
	at = b.len;
	for (i = 0; i < 6 && in->n; i++) {
		const uint8_t what = fuzz_u8(in);

		vd = what & 1 ? 1 : fuzz_u16(in) % 260;
		blk = what & 2 ? 100 : fuzz_num(in);
		off = what & 4 ? 8 : (uint32_t)fuzz_num(in);
		len = what & 8 ? 16 : (uint32_t)fuzz_num(in);
		/* Just as much as there is room for, or 8 bytes more */
		if (what & 0x40)
			len = (uint32_t)(max * PAYLOAD - at) - 72 +
			    (what >> 7) * 8U;
		right = vd >= 1 && vd <= 255 && blk < 1ULL << 52;
		if (what & 0x10) {
			len = what & 0x20 ? 4096 : 8192;
			bytes = 24 + len;
		} else {
			right = right && len && len % 8 == 0 && off % 8 == 0 &&
			    len < 65536 && off < 65536;
			bytes = 40ULL + len;
		}
		/* The end of the segment needs 32 bytes */
		fits = at + bytes + 32 <= (uint64_t)max * PAYLOAD;
		FUZZ_CHECK((right && fits) == (what & 0x10 ?
		    advfs5_log_add_whole(&b, vd, blk, data, len) :
		    advfs5_log_add_piece(&b, vd, blk, 5, off, data, len)));
		at += right && fits ? bytes : 0;
		n += right && fits;
		FUZZ_CHECK(b.len == at && b.recs == n);
	}
	i = advfs5_log_pages(&g, at);
	g.max_seg = 1 + fuzz_u8(in) % 3;
	b.max = 1 + fuzz_u8(in) % 3;
	FUZZ_CHECK(advfs5_log_finish(&b, &g, 7, &seg) == (i <= b.max &&
	    i <= g.max_seg));
	FUZZ_CHECK(strcmp(advfs5_log_strstate(ADVFS5_LOG_STATES),
	    "unknown") == 0);
	for (i = 0; i < 3; i++)
		free(page[i]);
	free(data);
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static const uint32_t units[] = { 1, 1, 4, 16 };
	struct fuzz_in in = { data, size };
	struct state *s = calloc(1, sizeof(*s));
	uint8_t kind = fuzz_u8(&in), *page[MAX_RING / 4], *buf, *work;
	uint32_t i, buf_pages, damages, errors, max_seg;
	bool honest, gaps = false;
	struct advfs5_log_scan scan;
	enum advfs5_log_state state;
	struct advfs5_log_geo g;

	FUZZ_CHECK(s != NULL);
	if (kind == 0x86) {
		limits(&in);
		free(s);
		return 0;
	}
	/* A log, mostly without other damage, where reading fails later, or the replay
	 * sees something else than the scan */
	if (kind >= 0xF0) {
		gaps = kind >= 0xF8;
		for (s->lates = 0; s->lates < LATES; s->lates++) {
			s->late[s->lates].how = fuzz_u8(&in);
			s->late[s->lates].page = (uint16_t)fuzz_u16(&in);
		}
		s->each = (kind & 7) == 7;
		kind = fuzz_u8(&in);
	}
	s->blk_size = fuzz_blk_size(kind);
	s->g.unit = units[kind >> 3 & 3];
	s->g.ring = (4 + fuzz_u8(&in) % (MAX_RING / s->g.unit - 3)) *
	    s->g.unit;
	s->g.max_seg = s->g.ring / 4 / s->g.unit * s->g.unit;
	s->g.max_flight = 1 + (kind >> 5 & 3);
	memcpy(s->g.uuid, "fuzz fuzz fuzz ", 16);
	FUZZ_CHECK(advfs5_log_geo_valid(&s->g));
	s->disk = calloc(1, log_size(s));
	s->good = malloc(log_size(s));
	FUZZ_CHECK(s->disk != NULL && s->good != NULL);
	max_seg = s->g.max_seg;
	for (i = 0; i < max_seg; i++)
		page[i] = fuzz_alloc(PG);
	work = fuzz_alloc(65536);
	buf_pages = fuzz_u8(&in);
	s->odd = buf_pages >= 0xE0;
	buf_pages = 1 + buf_pages % 20;
	buf = fuzz_alloc((size_t)buf_pages * PG);
	blks_clear(s, s->model);

	make_log(s, &in, page, work, !(kind & 0x80));
	memcpy(s->good, s->disk, log_size(s));
	damages = fuzz_u8(&in);
	honest = damages & 0x80;
	damages %= 12;
	errors = fuzz_u8(&in);
	if (s->lates)
		errors = 0;
	if (s->lates && !gaps)
		damages = 0;
	for (i = 0; i < damages; i++)
		damage(s, &in, honest);
	for (i = 0; i < 2; i++) {
		if (!(errors & 1U << i))
			continue;
		s->bad[i] = fuzz_u16(&in);
		/* Mostly a page that is needed */
		if (s->bad[i] & 0x300)
			s->bad[i] = s->g.unit + (s->seg[s->bad[i] % 256 %
			    s->segs].pos + (s->bad[i] >> 10) % 8) % s->g.ring;
		s->bad[i] %= (uint32_t)(log_size(s) / PG);
		s->bad_err[i] = errors & 4U << i ? -5 : ADVFS5_LOG_MEDIUM;
	}

	state = mount(s, buf, buf_pages, &g, &scan);
	if (!s->sealed)
		judge(s, state, &scan);
	s->bad_err[0] = s->bad_err[1] = 0;
	if (state == ADVFS5_LOG_OK && !(errors & 3))
		go_on(s, buf, buf_pages, page, &g, &scan);
	anchors(s, &in);

	for (i = 0; i < max_seg; i++)
		free(page[i]);
	for (i = 0; i < BLKS; i++) {
		free(s->got[i].b.data);
		free(s->model[i].b.data);
		free(s->slow[i].b.data);
	}
	free(work);
	free(buf);
	free(s->good);
	free(s->disk);
	free(s);
	return 0;
}
