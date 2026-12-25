/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * log5_vectors.h -- logs of version 5 that are right or wrong
 *
 * For test_log5 and for the KUnit tests of the module. Power cuts are the work
 * of tests/log5sim.
 */

#ifndef _LOG5_VECTORS_H
#define _LOG5_VECTORS_H

#include "advfs/ods_endian.h"
#include "advfs5_crc.h"
#include "advfs5_log.h"

#define LOG5_RING	32U
#define LOG5_PAGES	(LOG5_RING + 2)
#define LOG5_NBLK	3U
#define LOG5_BLK	4096U
#define LOG5_EPOCH	5U

/* All that a case needs, too much for the stack of a kernel */
struct log5_mem {
	uint8_t			log[LOG5_PAGES][ADVFS5_LOG_PGSZ];
	uint8_t			buf[3 * ADVFS5_LOG_PGSZ];
	uint8_t			data[LOG5_NBLK][LOG5_BLK];
	uint8_t			want[LOG5_NBLK][LOG5_BLK];
	uint8_t			*page[3];
	struct advfs5_log_blk	blk[LOG5_NBLK];
	struct advfs5_log_scan	scan;
	struct advfs5_log_geo	geo;
	uint32_t		bad_page;	/* reading it fails, or
						 * ADVFS5_LOG_NO_PAGE */
};

/*
 * The log has segment 10 at page 29, 11 with two whole blocks from page 30 to
 * the start of the ring, and 12 with pieces. The next page has a 9 that is
 * from the epoch before.
 */
enum log5_change {
	LOG5_SAME,
	LOG5_ANCHOR,		/* byte off of anchor nr gets value */
	LOG5_ANCHOR_SEALED,	/* 4 bytes, and the checksum is right again */
	LOG5_ANCHORS_SEALED,	/* in both */
	LOG5_SEG,		/* byte off of segment nr is another one */
	LOG5_SEG_SEALED,	/* 4 bytes in the first page of segment nr, a
				 * segment with one page */
	LOG5_READ,		/* page nr of the log cannot be read */
	LOG5_NO_DURABLE		/* segment 12 does not know that 11 was
				 * durable, and 11 has another byte */
};

struct log5_vector {
	const char		*name;
	enum log5_change	change;
	uint32_t		nr;
	uint32_t		off;
	uint32_t		value;
	enum advfs5_log_state	scan;
	uint32_t		last;	/* segment, if the scan is ok */
	enum advfs5_log_state	replay;
};

#define A(field)	offsetof(advfs5_anchor_t, field)
#define S(field)	(64 + offsetof(advfs5_seg_t, field))
#define R(field)	(128 + offsetof(advfs5_rec_t, field))
#define P(field)	(152 + offsetof(advfs5_piece_t, field))
#define SCAN(s)		ADVFS5_LOG_##s, 0, ADVFS5_LOG_OK
#define ENDS(n)		ADVFS5_LOG_OK, n, ADVFS5_LOG_OK
#define REPLAY(s)	ADVFS5_LOG_OK, 12, ADVFS5_LOG_##s

static const struct log5_vector log5_vectors[] = {
	{ "as it is", LOG5_SAME, 0, 0, 0, ENDS(12) },
	{ "anchor A lost", LOG5_ANCHOR, 0, 3, 0, ENDS(12) },
	{ "anchor B lost", LOG5_ANCHOR, 1, 3, 0, ENDS(12) },
	{ "anchor A not readable", LOG5_READ, 0, 0, 0, ENDS(12) },
	{ "older anchor A", LOG5_ANCHOR_SEALED, 0, A(generation), 1, ENDS(12) },
	{ "wrong tail in the older anchor A", LOG5_ANCHOR_SEALED, 0, A(tail_seq), 9,
	    ENDS(12) },
	{ "wrong tail in the newer anchor B", LOG5_ANCHOR_SEALED, 1, A(tail_seq), 9,
	    SCAN(TAIL) },
	{ "another volume", LOG5_ANCHORS_SEALED, 0, A(meta_uuid), 9,
	    SCAN(ANCHOR) },
	{ "changed places", LOG5_ANCHORS_SEALED, 0, A(which), 2, SCAN(ANCHOR) },
	{ "another length", LOG5_ANCHORS_SEALED, 0, A(ring_pages), 31,
	    SCAN(ANCHOR) },
	{ "another unit", LOG5_ANCHORS_SEALED, 0, A(align_size), 16384,
	    SCAN(ANCHOR) },
	{ "too large segments", LOG5_ANCHORS_SEALED, 0, A(max_seg), 9,
	    SCAN(ANCHOR) },
	{ "no segments at a time", LOG5_ANCHORS_SEALED, 0, A(max_flight), 0,
	    SCAN(ANCHOR) },
	{ "tail outside", LOG5_ANCHORS_SEALED, 0, A(tail_pos), 32,
	    SCAN(ANCHOR) },
	{ "no first segment", LOG5_ANCHORS_SEALED, 0, A(tail_seq), 0,
	    SCAN(ANCHOR) },
	{ "tail after the end", LOG5_ANCHORS_SEALED, 0, A(durable_seq), 9,
	    SCAN(ANCHOR) },
	{ "too large number", LOG5_ANCHORS_SEALED, 0, A(durable_seq) + 4,
	    1U << 31, SCAN(ANCHOR) },
	{ "newer layout", LOG5_ANCHOR_SEALED, 0, A(rev), 2, SCAN(NEWER) },
	{ "unknown mark", LOG5_ANCHOR_SEALED, 0, A(flags), 2, SCAN(NEWER) },
	{ "clean", LOG5_ANCHORS_SEALED, 0, A(flags), 1, ENDS(12) },
	{ "another epoch", LOG5_ANCHORS_SEALED, 0, A(epoch), 4, SCAN(TAIL) },

	{ "damaged tail", LOG5_SEG, 10, 4095, 0, SCAN(TAIL) },
	{ "damaged start in the middle", LOG5_SEG, 11, 0, 0, SCAN(GAP) },
	{ "damaged second page", LOG5_SEG, 11, 5000, 0, SCAN(GAP) },
	{ "damaged last page", LOG5_SEG, 11, 3 * 4096 - 1, 0, SCAN(GAP) },
	{ "damaged, but nothing knows", LOG5_NO_DURABLE, 11, 5000, 0,
	    ENDS(10) },
	{ "damaged end", LOG5_SEG, 12, 300, 0, ENDS(11) },
	{ "the anchors know the end", LOG5_ANCHORS_SEALED, 0, A(durable_seq),
	    13, SCAN(GAP) },
	{ "tail not readable", LOG5_READ, 30, 0, 0, SCAN(IO) },
	{ "end not readable", LOG5_READ, 2, 0, 0, ENDS(11) },
	{ "middle not readable", LOG5_READ, 32, 0, 0, SCAN(IO) },
	{ "a page behind the end not readable", LOG5_READ, 3, 0, 0, ENDS(12) },

	{ "of another place", LOG5_SEG_SEALED, 12, S(pos), 7, ENDS(11) },
	{ "after another one", LOG5_SEG_SEALED, 12, S(prev_crc), 7, ENDS(11) },
	{ "another number", LOG5_SEG_SEALED, 12, S(seq), 13, ENDS(11) },
	{ "another count", LOG5_SEG_SEALED, 12, S(pages), 2, ENDS(11) },
	{ "another checksum of the pages", LOG5_SEG_SEALED, 12, 4096 - 8, 1,
	    ENDS(11) },
	{ "fast commit", LOG5_SEG_SEALED, 12, S(type), 64 << 16 | 2,
	    SCAN(NEWER) },
	{ "a longer header", LOG5_SEG_SEALED, 12, S(type), 72 << 16 | 1,
	    SCAN(NEWER) },

	{ "too many records", LOG5_SEG_SEALED, 12, S(recs), 4, REPLAY(RECORD) },
	{ "not all records", LOG5_SEG_SEALED, 12, S(recs), 2, REPLAY(RECORD) },
	{ "unknown record", LOG5_SEG_SEALED, 12, R(type), 3, REPLAY(NEWER) },
	{ "unknown mark of a record", LOG5_SEG_SEALED, 12, R(type), 1 << 16 | 2,
	    REPLAY(NEWER) },
	{ "a whole block with a wrong length", LOG5_SEG_SEALED, 12, R(type), 1,
	    REPLAY(RECORD) },
	{ "a piece with a wrong length", LOG5_SEG_SEALED, 12, R(len), 56,
	    REPLAY(RECORD) },
	{ "no volume", LOG5_SEG_SEALED, 12, R(vd), 0, REPLAY(RECORD) },
	{ "volume 256", LOG5_SEG_SEALED, 12, R(vd), 256, REPLAY(RECORD) },
	{ "no such block", LOG5_SEG_SEALED, 12, R(blk), LOG5_NBLK,
	    REPLAY(CALLER) },
	{ "impossible block", LOG5_SEG_SEALED, 12, R(blk) + 4, 1U << 20,
	    REPLAY(RECORD) },
	{ "a piece without its block", LOG5_SEG_SEALED, 12, P(base_seq), 10,
	    REPLAY(BASE) },
	{ "a piece behind the block", LOG5_SEG_SEALED, 12, P(off),
	    8 << 16 | 4096, REPLAY(RECORD) },
	{ "a piece at an odd place", LOG5_SEG_SEALED, 12, P(off),
	    8 << 16 | 1001, REPLAY(RECORD) },
};

#undef A
#undef S
#undef R
#undef P
#undef SCAN
#undef ENDS
#undef REPLAY

/* The checksums of anchor A and of segment 12, by another program */
#define LOG5_GOLDEN_ANCHOR	0xF06FB596U
#define LOG5_GOLDEN_SEG		0x35E1067DU

static inline int
log5_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	struct log5_mem *m = ctx;
	uint32_t at = (uint32_t)off;

	if (off + len > sizeof(m->log))
		return -1;
	if (m->bad_page != ADVFS5_LOG_NO_PAGE &&
	    at <= m->bad_page * ADVFS5_LOG_PGSZ &&
	    m->bad_page * ADVFS5_LOG_PGSZ < at + len)
		return -1;
	memcpy(buf, m->log[0] + at, len);
	return 0;
}

static inline struct advfs5_log_blk *
log5_get(void *ctx, uint32_t vd, uint64_t blk)
{
	struct log5_mem *m = ctx;

	return vd == 1 && blk < LOG5_NBLK ? &m->blk[blk] : NULL;
}

/* Begin a segment at pos, with room for 3 pages */
static inline void
log5_next(struct log5_mem *m, struct advfs5_log_build *b,
    struct advfs5_log_seg *s, uint32_t pos)
{
	uint32_t i;

	s->pos = pos;
	for (i = 0; i < 3; i++) {
		m->page[i] = m->log[1 + (pos + i) % LOG5_RING];
		/* Something old is there, and has to go */
		memset(m->page[i], 0xAA, ADVFS5_LOG_PGSZ);
	}
	advfs5_log_begin(b, m->page, 3);
}

/* False if something is not as it should be */
static inline bool
log5_make(struct log5_mem *m)
{
	struct advfs5_log_anchor a = {
		.generation = 6, .epoch = LOG5_EPOCH, .tail_seq = 10,
		.durable_seq = 10, .tail_pos = 29,
	};
	struct advfs5_log_seg s = { 0 };
	struct advfs5_log_build b;
	uint32_t i;
	bool ok = true;

	memset(m, 0, sizeof(*m));
	m->bad_page = ADVFS5_LOG_NO_PAGE;
	m->geo = (struct advfs5_log_geo){ .ring = LOG5_RING, .unit = 1,
		.max_seg = 8, .max_flight = 4 };
	for (i = 0; i < 16; i++)
		m->geo.uuid[i] = (uint8_t)(i + 1);
	for (i = 0; i < LOG5_BLK; i++) {
		m->want[0][i] = (uint8_t)(i / 16);
		m->want[1][i] = (uint8_t)(i / 16 + 100);
	}
	advfs5_log_anchor_fill(m->log[0], &m->geo, 0, &a);
	a.generation++;
	advfs5_log_anchor_fill(m->log[LOG5_PAGES - 1], &m->geo, 1, &a);

	s.seq = 9;
	log5_next(m, &b, &s, 2);
	ok &= advfs5_log_finish(&b, &m->geo, LOG5_EPOCH - 1, &s);

	s = (struct advfs5_log_seg){ .seq = 10, .durable_seq = 9,
		.first_txn = 20, .last_txn = 20 };
	log5_next(m, &b, &s, 29);
	ok &= advfs5_log_finish(&b, &m->geo, LOG5_EPOCH, &s);

	s = (struct advfs5_log_seg){ .seq = 11, .durable_seq = 10,
		.first_txn = 21, .last_txn = 25, .prev_crc = s.crc };
	log5_next(m, &b, &s, 30);
	ok &= advfs5_log_add_whole(&b, 1, 0, m->want[0], LOG5_BLK);
	ok &= advfs5_log_add_whole(&b, 1, 1, m->want[1], LOG5_BLK);
	/* There are only three pages */
	ok &= !advfs5_log_add_whole(&b, 1, 2, m->want[1], LOG5_BLK);
	ok &= advfs5_log_finish(&b, &m->geo, LOG5_EPOCH, &s);
	ok &= s.pages == 3 && s.recs == 2;

	memset(m->want[0] + 1000, 0x55, 8);
	memset(m->want[1] + LOG5_BLK - 600, 0x66, 600);
	s = (struct advfs5_log_seg){ .seq = 12, .durable_seq = 11,
		.first_txn = 26, .last_txn = 27, .prev_crc = s.crc };
	log5_next(m, &b, &s, 1);
	ok &= advfs5_log_add_piece(&b, 1, 0, 11, 1000, m->want[0] + 1000, 8);
	/* This one is older than the tail, and block 2 stays as it is */
	ok &= advfs5_log_add_piece(&b, 1, 2, 9, 0, m->want[0], 64);
	ok &= advfs5_log_add_piece(&b, 1, 1, 11, LOG5_BLK - 600,
	    m->want[1] + LOG5_BLK - 600, 600);
	ok &= advfs5_log_finish(&b, &m->geo, LOG5_EPOCH, &s);
	ok &= s.pages == 1 && s.stream_len == 64 + 3 * 40 + 8 + 64 + 600;
	ok &= s.crc == LOG5_GOLDEN_SEG;
	ok &= ADVFS_R32(((advfs5_anchor_t *)m->log[0])->crc32c) ==
	    LOG5_GOLDEN_ANCHOR;
	return ok;
}

static inline void
log5_put32(uint8_t *p, uint32_t v)
{
	int i;

	for (i = 0; i < 4; i++)
		p[i] = (uint8_t)(v >> (8 * i));
}

static inline void
log5_seal_page(uint8_t *pg)
{
	log5_put32(pg + 4, advfs5_crc32c_hole(pg, ADVFS5_LOG_PGSZ, 4));
}

static inline void
log5_change(struct log5_mem *m, const struct log5_vector *v)
{
	/* Pages of the log, with anchor A in front */
	const uint32_t first = v->nr == 10 ? 30 : v->nr == 11 ? 31 : 2;
	uint8_t *seg = m->log[1 + (first - 1 + v->off / ADVFS5_LOG_PGSZ) %
	    LOG5_RING];
	uint32_t i;

	switch (v->change) {
	case LOG5_SAME:
		break;
	case LOG5_ANCHOR:
		m->log[v->nr ? LOG5_PAGES - 1 : 0][v->off] = (uint8_t)v->value;
		break;
	case LOG5_ANCHOR_SEALED:
	case LOG5_ANCHORS_SEALED:
		for (i = 0; i < 2; i++) {
			uint8_t *p = m->log[i ? LOG5_PAGES - 1 : 0];

			if (v->change == LOG5_ANCHOR_SEALED && i != v->nr)
				continue;
			log5_put32(p + v->off, v->value);
			log5_put32(p + 124, advfs5_crc32c(p, 124));
		}
		break;
	case LOG5_NO_DURABLE:
		log5_put32(m->log[2] + 64 + offsetof(advfs5_seg_t, durable_seq),
		    10);
		log5_seal_page(m->log[2]);
		seg[v->off % ADVFS5_LOG_PGSZ] ^= 1;
		break;
	case LOG5_SEG:
		seg[v->off % ADVFS5_LOG_PGSZ] ^= 1;
		break;
	case LOG5_SEG_SEALED:
		log5_put32(seg + v->off, v->value);
		log5_seal_page(seg);
		break;
	case LOG5_READ:
		m->bad_page = v->nr;
		break;
	}
}

/* NULL, or what is wrong */
static inline const char *
log5_run(const struct log5_vector *v, struct log5_mem *m)
{
	struct advfs5_log_io io = { .read = log5_read, .ctx = m, .buf = m->buf,
		.buf_pages = 3 };
	enum advfs5_log_state state;
	uint32_t i;

	if (!log5_make(m))
		return "the log cannot be made";
	log5_change(m, v);
	m->geo.max_seg = m->geo.max_flight = 0;
	state = advfs5_log_scan(&io, &m->geo, &m->scan);
	if (state != v->scan)
		return advfs5_log_strstate(state);
	if (state == ADVFS5_LOG_IO && m->scan.bad_page != v->nr - 1)
		return "another page cannot be read";
	if (state != ADVFS5_LOG_OK)
		return NULL;
	if (m->scan.last.seq != v->last)
		return "it ends at another segment";
	if (m->geo.max_seg != 8 || m->geo.max_flight != 4)
		return "the limits are not from the anchor";

	for (i = 0; i < LOG5_NBLK; i++)
		m->blk[i].data = m->data[i];
	state = advfs5_log_replay(&io, &m->geo, &m->scan, LOG5_BLK, log5_get,
	    m);
	if (state != v->replay)
		return advfs5_log_strstate(state);
	if (state != ADVFS5_LOG_OK || v->last != 12)
		return NULL;
	if (m->blk[0].base != 11 || m->blk[1].last != 12 || m->blk[2].base)
		return "wrong numbers of segments";
	if (memcmp(m->data, m->want, sizeof(m->data)))
		return "wrong contents";
	return NULL;
}

struct log5_geo_vector {
	struct advfs5_log_geo	geo;
	bool			valid;
};

#define G(r, u, s, f)	{ .ring = r, .unit = u, .max_seg = s, .max_flight = f }

static const struct log5_geo_vector log5_geo_vectors[] = {
	{ G(4, 1, 1, 1), true },
	{ G(262144, 16, 16384, 4), true },
	{ G(262144, 16, 16400, 4), false },
	{ G(64, 2, 16, 4), false },
	{ G(66, 4, 16, 4), false },
	{ G(64, 4, 15, 4), false },
	{ G(64, 4, 20, 4), false },
	{ G(64, 4, 0, 4), false },
	{ G(64, 4, 16, 5), false },
	{ G(64, 4, 16, 0), false },
	{ G(0, 4, 0, 4), false },
	{ G(0x80000000U, 4, 16, 4), false },
};

#undef G

#endif /* _LOG5_VECTORS_H */
