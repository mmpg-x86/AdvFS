// SPDX-License-Identifier: GPL-2.0-only
/*
 * disk.c -- the log on the device: make an empty one, and look at it. All of it
 * is code of the module, lib/advfs/advfs5_log.c.
 */
#include "log5.h"

struct log5_scan log5_mounted;

static int io_page(void *ctx, uint64_t off, void *buf, size_t len)
{
	(void)ctx;
	return io_read(off, buf, len) ? ADVFS5_LOG_MEDIUM : 0;
}

struct advfs5_log_io *log_io(void)
{
	static uint8_t buf[7 * PG];
	static struct advfs5_log_io io;

	io = (struct advfs5_log_io){ .read = io_page, .buf = buf,
		.buf_pages = 7 };
	return &io;
}

/* A log with one empty segment, as mkfs will make it */
void log5_format(const struct advfs5_log_geo *g)
{
	static uint8_t mem[MAX_RING][PG];
	static uint8_t *page[MAX_RING];
	struct advfs5_log_anchor a = { .generation = 1, .epoch = 1,
		.tail_seq = 1, .durable_seq = 1 };
	struct advfs5_log_seg s = { .seq = 1 };
	struct advfs5_log_build b;
	uint8_t sector[512];
	uint32_t i;

	for (i = 0; i < g->max_seg; i++)
		page[i] = mem[i];
	advfs5_log_begin(&b, page, g->max_seg);
	CHECK(advfs5_log_finish(&b, g, a.epoch, &s));
	io_wait(io_write(advfs5_log_ring_off(g, 0), mem, s.pages * PG, IO_FUA));
	for (i = 0; i < 2; i++) {
		advfs5_log_anchor_fill(sector, g, i, &a);
		io_wait(io_write(advfs5_log_anchor_off(g, i), sector,
		    sizeof(sector), IO_FUA));
	}
}

/* For the simulator: does a segment say that this one was durable? */
bool log5_is_known(const struct advfs5_log_geo *g, uint64_t epoch, uint64_t seq)
{
	struct advfs5_log_seg t;
	uint32_t pos;

	for (pos = 0; pos < g->ring; pos += g->unit)
		if (advfs5_log_segment(log_io(), g, epoch, pos, &t) ==
		    ADVFS5_LOG_OK && t.seq > seq && t.durable_seq >= seq)
			return true;
	return false;
}

/* Steps 1 to 4, and a list of the segments for the simulator */
int log5_scan(const struct advfs5_log_geo *g, struct log5_scan *s)
{
	struct advfs5_log_geo n = *g;
	enum advfs5_log_state state;
	uint32_t pos;

	n.max_seg = n.max_flight = 0;	/* they come from the anchors */
	state = advfs5_log_scan(log_io(), &n, &s->scan);
	if (state != ADVFS5_LOG_OK) {
		trace("scan: %s\n", advfs5_log_strstate(state));
		return -EUCLEAN;
	}
	CHECK(n.max_seg == g->max_seg && n.max_flight == g->max_flight);

	s->nseg = 0;
	pos = s->scan.anchor.tail_pos;
	do {
		CHECK(advfs5_log_segment(log_io(), g, s->scan.anchor.epoch, pos,
		    &s->seg[s->nseg]) == ADVFS5_LOG_OK);
		pos = (pos + s->seg[s->nseg].pages) % g->ring;
	} while (s->seg[s->nseg++].seq != s->scan.last.seq);
	return 0;
}

/* What a mount of the device somewhere else, or an older copy of it, can leave */
void log5_alter(const struct advfs5_log_geo *g)
{
	static uint8_t mem[MAX_RING][PG];
	static uint8_t *page[MAX_RING];
	struct advfs5_log_geo n = *g;
	struct advfs5_log_scan scan;
	struct advfs5_log_build b;
	struct advfs5_log_seg s;
	uint32_t i;

	n.max_seg = n.max_flight = 0;
	CHECK(advfs5_log_scan(log_io(), &n, &scan) == ADVFS5_LOG_OK);
	s = scan.last;
	switch (rnd(5)) {
	case 0:		/* it was mounted, and nothing was changed */
		scan.anchor.generation += 5;
		advfs5_log_anchor_fill(mem[0], g, 0, &scan.anchor);
		io_overlay(advfs5_log_anchor_off(g, 0), mem[0], 512);
		return;
	case 1:		/* the newest segment is not there yet */
		memset(mem[0], 0, PG);
		io_overlay(advfs5_log_ring_off(g, s.pos), mem[0], PG);
		return;
	case 2:		/* one more */
		s.pos = (s.pos + s.pages) % g->ring;
		s.prev_crc = s.crc;
		s.durable_seq = s.seq++;
		s.first_txn = ++s.last_txn;
		break;
	case 3:		/* the same number of a segment, but another transaction */
		s.last_txn++;
		break;
	case 4:		/* only the contents are not the same */
		s.durable_seq -= s.durable_seq > 0;
		break;
	}
	for (i = 0; i < g->max_seg; i++)
		page[i] = mem[i];
	advfs5_log_begin(&b, page, g->max_seg);
	CHECK(advfs5_log_finish(&b, g, scan.anchor.epoch, &s));
	io_overlay(advfs5_log_ring_off(g, s.pos), mem, s.pages * PG);
}
