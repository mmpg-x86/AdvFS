/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_run.c -- the log of version 5: what may be written when
 */

#include "advfs/advfs_compat.h"
#include "advfs5_run.h"

/* There are never more than max_live segments, so 32 bits are enough */
static struct advfs5_run_seg *
seg_at(const struct advfs5_run *r, uint64_t seq)
{
	return &r->seg[(uint32_t)seq & (r->max_live - 1)];
}

void
advfs5_run_start(struct advfs5_run *r, const struct advfs5_log_geo *g,
    uint64_t epoch, uint64_t generation, uint64_t seq, uint32_t pos,
    struct advfs5_run_seg *seg, uint32_t max_live)
{
	memset(r, 0, sizeof(*r));
	r->geo = *g;
	r->epoch = epoch;
	r->generation = generation;
	r->next_seq = seq;
	r->tail_seq = seq;
	r->durable_seq = seq - 1;
	r->known_seq = seq - 1;
	r->head = pos;
	r->seg = seg;
	r->max_live = max_live;
}

/* ------------------------------------------------------------------ */
/* Segments                                                           */
/* ------------------------------------------------------------------ */

bool
advfs5_run_room(const struct advfs5_run *r)
{
	/*
	 * One alignment unit stays free. So recovery has room for the first
	 * segment of a new epoch, while the anchors still need the tail.
	 */
	return r->geo.ring - r->used >= r->geo.max_seg + r->geo.unit &&
	    r->next_seq - r->tail_seq < r->max_live;
}

bool
advfs5_run_half_full(const struct advfs5_run *r)
{
	return r->used > r->geo.ring / 2 ||
	    r->next_seq - r->tail_seq > r->max_live / 2;
}

bool
advfs5_run_may_write(const struct advfs5_run *r)
{
	return r->next_seq - r->durable_seq <= r->geo.max_flight;
}

void
advfs5_run_next(const struct advfs5_run *r, struct advfs5_log_seg *s)
{
	s->seq = r->next_seq;
	s->pos = r->head;
	s->durable_seq = r->durable_seq;
	s->prev_crc = r->prev_crc;
}

void
advfs5_run_add(struct advfs5_run *r, const struct advfs5_log_seg *s)
{
	struct advfs5_run_seg *l = seg_at(r, s->seq);

	l->last_txn = s->last_txn;
	l->durable_seq = s->durable_seq;
	l->pos = s->pos;
	l->pages = s->pages;
	l->done = false;
	r->next_seq = s->seq + 1;
	r->head = (s->pos + s->pages) % r->geo.ring;
	r->used += s->pages;
	r->prev_crc = s->crc;
}

bool
advfs5_run_done(struct advfs5_run *r, uint64_t seq)
{
	uint64_t before = r->durable_seq;

	if (seq <= before || seq >= r->next_seq)
		return false;
	seg_at(r, seq)->done = true;
	while (r->durable_seq + 1 < r->next_seq) {
		const struct advfs5_run_seg *l = seg_at(r, r->durable_seq + 1);

		if (!l->done)
			break;
		r->durable_seq++;
		r->durable_txn = l->last_txn;
		if (l->durable_seq > r->known_seq)
			r->known_seq = l->durable_seq;
	}
	return r->durable_seq != before;
}

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

bool
advfs5_run_may_place(const struct advfs5_run *r, uint64_t last)
{
	return last <= r->known_seq;
}

bool
advfs5_run_may_reuse(const struct advfs5_run *r, uint64_t freed, uint64_t last)
{
	/* A replay would write old contents over the data */
	return freed <= r->known_seq && last < r->tail_seq;
}

/* ------------------------------------------------------------------ */
/* Anchors                                                            */
/* ------------------------------------------------------------------ */

void
advfs5_run_anchor(struct advfs5_run *r, uint64_t need, bool clean,
    struct advfs5_log_anchor *a)
{
	uint64_t tail = need && need < r->durable_seq ? need : r->durable_seq;

	a->generation = ++r->generation;
	a->epoch = r->epoch;
	a->tail_seq = tail;
	a->tail_pos = seg_at(r, tail)->pos;
	a->durable_seq = r->durable_seq;
	a->clean = clean;
}

void
advfs5_run_anchor_done(struct advfs5_run *r, const struct advfs5_log_anchor *a)
{
	if (a->durable_seq > r->known_seq)
		r->known_seq = a->durable_seq;
	/* Only now can the room in front of the new tail be used again */
	for (; r->tail_seq < a->tail_seq; r->tail_seq++)
		r->used -= seg_at(r, r->tail_seq)->pages;
}

int
advfs5_run_recover(const struct advfs5_log_scan *scan,
    struct advfs5_log_anchor *a)
{
	*a = scan->anchor;
	a->generation++;
	a->durable_seq = scan->last.seq;
	a->clean = false;
	/* If this is torn, the better one is still there */
	return !scan->best;
}

void
advfs5_run_after(struct advfs5_run *r, const struct advfs5_log_geo *g,
    const struct advfs5_log_scan *scan, const struct advfs5_log_anchor *a,
    struct advfs5_run_seg *seg, uint32_t max_live)
{
	const struct advfs5_log_seg *s = &scan->last;

	advfs5_run_start(r, g, a->epoch + 1, a->generation, s->seq + 1,
	    (s->pos + s->pages) % g->ring, seg, max_live);
	r->durable_txn = s->last_txn;
}
