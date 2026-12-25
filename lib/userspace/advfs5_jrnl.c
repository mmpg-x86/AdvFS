/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_jrnl.c -- the log of a file system of version 5
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"

#include "advfs5_crc.h"
#include "advfs5_jrnl.h"
#include "advfs5_run.h"

#define BUF_PAGES	256U
#define HASH_SZ		65536U
#define MAX_NUM		ADVFS5_JRNL_MAX

static uint64_t
log_pos(const advfs5_dev_t *v)
{
	return ADVFS_R64(v->h->log_blk) << v->blk_bits;
}

static uint64_t
log_len(const advfs5_dev_t *v)
{
	return ADVFS_R64(v->h->log_blk_cnt) << v->blk_bits;
}

/* The drive says that it cannot read this any more */
static bool
is_medium(int err)
{
	return err == ENODATA || err == EILSEQ;
}

static int
log_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	const advfs5_dev_t *v = ctx;
	int err = advfs5_vol_pread(v, log_pos(v) + off, buf, len);

	return is_medium(err) ? ADVFS5_LOG_MEDIUM : -err;
}

/* Whether a block can hold metadata: no header, no log */
static bool
may_hold(const advfs5_dev_t *v, uint64_t blk)
{
	uint64_t pos, far_pos = ADVFS_R64(v->h->far_pos);

	if (blk >= v->nblk)
		return false;
	pos = blk << v->blk_bits;
	if (pos < ADVFS5_RESERVED || (far_pos != 0 &&
	    pos / ADVFS5_HDR_UNIT == far_pos / ADVFS5_HDR_UNIT))
		return false;
	return log_len(v) == 0 || pos < log_pos(v) ||
	    pos - log_pos(v) >= log_len(v);
}

static advfs5_jblk_t **
head_of(const advfs5_jrnl_t *j, uint32_t vd, uint64_t blk)
{
	return &j->hash[(blk ^ vd * 40503U) % HASH_SZ];
}

const advfs5_jblk_t *
advfs5_jrnl_find(const advfs5_jrnl_t *j, uint32_t vd, uint64_t blk)
{
	const advfs5_jblk_t *b;

	if (j->state != ADVFS5_LOG_OK || j->replay != ADVFS5_LOG_OK)
		return NULL;
	for (b = *head_of(j, vd, blk); b != NULL; b = b->next) {
		if (b->blk == blk && b->vd == vd)
			return b->b.base != 0 ? b : NULL;
	}
	return NULL;
}

static struct advfs5_log_blk *
get_blk(void *ctx, uint32_t vd, uint64_t blk)
{
	advfs5_jrnl_t *j = ctx;
	const uint32_t size = j->vol[1]->blk_size;
	advfs5_jblk_t **head = head_of(j, vd, blk), *b;

	for (b = *head; b != NULL; b = b->next) {
		if (b->blk == blk && b->vd == vd)
			return &b->b;
	}
	j->bad_vd = vd;
	j->bad_blk = blk;
	if (j->vol[vd] == NULL)
		j->missing = true;
	else if (!may_hold(j->vol[vd], blk))
		return NULL;
	b = calloc(1, sizeof(*b));
	if (b != NULL)
		b->b.data = calloc(1, size);
	if (b == NULL || b->b.data == NULL) {
		free(b);
		j->nomem = true;
		return NULL;
	}
	b->vd = vd;
	b->blk = blk;
	b->next = *head;
	*head = b;
	j->nblk++;
	return &b->b;
}

/* What the header of volume 1 says of the log */
static bool
geo_of(const advfs5_dev_t *v, struct advfs5_log_geo *g)
{
	uint64_t pages;

	memcpy(g->uuid, v->h->meta_uuid, sizeof(g->uuid));
	g->unit = ADVFS_R32(v->h->align_size) / ADVFS5_LOG_PGSZ;
	/* The check of the header has seen that there are three units */
	pages = log_len(v) / ADVFS5_LOG_PGSZ - 2U * g->unit;
	g->ring = (uint32_t)pages;
	return pages <= INT32_MAX;
}

/* What mkfs takes */
static void
new_geo(struct advfs5_log_geo *g)
{
	g->max_seg = g->ring / 4U < ADVFS5_LOG_MAX_SEG ? g->ring / 4U :
	    ADVFS5_LOG_MAX_SEG;
	g->max_seg -= g->max_seg % g->unit;
	g->max_flight = ADVFS5_LOG_MAX_FLIGHT;
}

/* ------------------------------------------------------------------ */
/* A damaged log                                                      */
/* ------------------------------------------------------------------ */

static void
see_page(advfs5_jrnl_t *j, const uint8_t *pg)
{
	const advfs5_logpg_t *p = (const void *)pg;

	if (ADVFS_R32(p->magic) != ADVFS5_LOGPG_MAGIC ||
	    memcmp(p->meta_uuid, j->geo.uuid, sizeof(p->meta_uuid)) != 0 ||
	    advfs5_crc32c_hole(pg, ADVFS5_LOG_PGSZ, offsetof(advfs5_logpg_t,
	    crc32c)) != ADVFS_R32(p->crc32c))
		return;
	if (ADVFS_R64(p->seq) > j->top)
		j->top = ADVFS_R64(p->seq);
	if (ADVFS_R64(p->epoch) > j->top_epoch) {
		j->top_epoch = ADVFS_R64(p->epoch);
		j->behind = 0;
	}
	if (p->index == 0 && ADVFS_R64(p->epoch) == j->top_epoch &&
	    ADVFS_R64(p->seq) >= j->scan.anchor.tail_seq &&
	    (j->scan.used == 0 || ADVFS_R64(p->seq) > j->scan.last.seq))
		j->behind++;
}

/* Read the whole ring, for the highest numbers and the pages that cannot be
 * read.  Returns false if nobody can say that. */
static bool
see_ring(advfs5_jrnl_t *j)
{
	uint32_t pos, i, n, step = BUF_PAGES, *bad;
	int err;

	j->io.n = 0;
	for (pos = 0; pos < j->geo.ring; pos += n) {
		n = j->geo.ring - pos < step ? j->geo.ring - pos : step;
		err = log_read(j->io.ctx, advfs5_log_ring_off(&j->geo, pos),
		    j->io.buf, (size_t)n * ADVFS5_LOG_PGSZ);
		if (err != 0 && err != ADVFS5_LOG_MEDIUM) {
			j->io.error = err;
			return false;
		}
		if (err != 0 && n > 1U) {
			step = 1;	/* from the same page on */
			n = 0;
			continue;
		}
		if (err != 0) {
			/* When the number is a power of 2 */
			bad = (j->nbad & (j->nbad - 1U)) != 0 ? j->bad :
			    realloc(j->bad, (j->nbad * 2U + 1U) *
			    sizeof(*bad));
			if (bad == NULL) {
				j->nomem = true;
				return false;
			}
			j->bad = bad;
			j->bad[j->nbad++] = pos;
			continue;
		}
		for (i = 0; i < n; i++)
			see_page(j, j->io.buf + (size_t)i * ADVFS5_LOG_PGSZ);
		if (pos % BUF_PAGES == BUF_PAGES - 1U)
			step = BUF_PAGES;
	}
	return true;
}

/* Take the segments in front of the damage as the whole log, if that is what is
 * wrong with it */
static void
cut_log(advfs5_jrnl_t *j)
{
	const struct advfs5_log_anchor *a = &j->scan.anchor;

	if (j->io.error != 0 || (j->state != ADVFS5_LOG_IO &&
	    j->state != ADVFS5_LOG_ANCHOR && j->state != ADVFS5_LOG_TAIL &&
	    j->state != ADVFS5_LOG_GAP))
		return;
	/* All zero without an anchor */
	j->top = a->durable_seq > a->tail_seq ? a->durable_seq : a->tail_seq;
	j->top_epoch = a->epoch;
	if (!see_ring(j))
		return;
	if (j->top >= MAX_NUM || j->top_epoch >= MAX_NUM ||
	    a->generation >= MAX_NUM)
		return;
	if (!j->scan.valid[0] && !j->scan.valid[1])
		new_geo(&j->geo);
	if (!advfs5_log_geo_valid(&j->geo))
		return;
	j->cut = j->state;
	j->state = ADVFS5_LOG_OK;
}

static void
free_blk(advfs5_jblk_t *b)
{
	free(b->b.data);
	free(b);
}

#define NO_SEQ		UINT64_MAX

/* Read block blk as it is on the disk.  *seq is NO_SEQ if it is no good one, and
 * 0 if it is from mkfs.  The owner can be anyone.  Returns false if that is not
 * known. */
static bool
seq_on_disk(advfs5_jrnl_t *j, uint32_t vd, uint64_t blk, uint8_t *buf,
    uint64_t *seq)
{
	const advfs5_dev_t *v = j->vol[vd];
	const int err = advfs5_vol_pread(v, blk * v->blk_size, buf,
	    v->blk_size);

	*seq = NO_SEQ;
	if (err != 0 && !is_medium(err)) {
		j->io.error = -err;
		return false;
	}
	if (err == 0 && advfs5_blk_check(buf, v->blk_size, j->geo.uuid,
	    advfs5_addr(vd, blk), NULL) == ADVFS5_BLK_OK)
		*seq = ADVFS_R64(((const advfs5_blk_t *)(const void *)buf)->
		    seq);
	return true;
}

static bool
same_owner(const uint8_t *a, const uint8_t *b)
{
	const advfs5_blk_t *x = (const void *)a, *y = (const void *)b;

	return x->magic == y->magic && x->fileset == y->fileset &&
	    x->file == y->file && x->reuse == y->reuse && x->pos == y->pos;
}

/*
 * The highest number that a segment can have.  The newest ones can be missing
 * in the anchors and in the ring.  But each has at least a page, the pages are
 * used in turn, and none is used again before an anchor has a tail behind it.
 * So from the tail on there are at most as many as pages, and at most as many
 * again if the newer one of the two anchors is lost.  Without an anchor nothing
 * is replayed, and nothing is known about the numbers.
 */
static uint64_t
max_seq(const advfs5_jrnl_t *j)
{
	return j->scan.valid[0] || j->scan.valid[1] ?
	    j->top + 2U * (uint64_t)j->geo.ring : UINT64_MAX;
}

/* A block can have been written to its place from a segment behind the damage.
 * The replay would make it older, and it is the only thing that is left of that
 * segment.  If it has another owner, nothing that is left leads to it, and it
 * can be the contents of a file that only look like a block.  The same is true
 * if no segment can have its number. */
static bool
keep_newer(advfs5_jrnl_t *j, uint8_t *buf)
{
	const uint64_t max = max_seq(j);
	advfs5_jblk_t **p, *b;
	uint64_t seq;
	uint32_t i;

	for (i = 0; i < HASH_SZ; i++) {
		for (p = &j->hash[i]; (b = *p) != NULL; ) {
			if (j->vol[b->vd] == NULL) {
				p = &b->next;
				continue;
			}
			if (!seq_on_disk(j, b->vd, b->blk, buf, &seq))
				return false;
			if (seq == NO_SEQ || seq <= b->b.last || seq > max ||
			    !same_owner(b->b.data, buf)) {
				j->nother += seq != NO_SEQ && seq > b->b.last;
				p = &b->next;
				continue;
			}
			*p = b->next;
			free_blk(b);
			j->nblk--;
			j->nkept++;
		}
	}
	return true;
}

/* The block of the fixed cells and its copy change together.  If only one of
 * them got to its place, the other one follows, but not one with a number that
 * no segment can have. */
static bool
same_copy(advfs5_jrnl_t *j, uint32_t vd, uint8_t *buf[2])
{
	const uint32_t size = j->vol[vd]->blk_size;
	const uint64_t blk[2] = { ADVFS_R64(j->vol[vd]->h->meta_blk),
	    ADVFS_R64(j->vol[vd]->h->meta_copy) };
	struct advfs5_log_blk *to;
	const advfs5_jblk_t *b;
	uint64_t seq[2];
	uint32_t i;

	for (i = 0; i < 2U; i++) {
		b = advfs5_jrnl_find(j, vd, blk[i]);
		if (b != NULL) {
			seq[i] = b->b.last;
			memcpy(buf[i], b->b.data, size);
		} else if (!seq_on_disk(j, vd, blk[i], buf[i], &seq[i])) {
			return false;
		}
	}
	/* The check knows what to do if one is damaged */
	if (seq[0] == seq[1] || seq[0] == NO_SEQ || seq[1] == NO_SEQ ||
	    !same_owner(buf[0], buf[1]))
		return true;
	i = seq[0] > seq[1] ? 0 : 1;
	if (seq[i] > max_seq(j)) {
		if (seq[!i] > max_seq(j))
			return true;
		j->nother++;
		i = !i;
	}
	to = get_blk(j, vd, blk[!i]);
	if (to == NULL)
		return !j->nomem;
	memcpy(to->data, buf[i], size);
	((advfs5_blk_t *)(void *)to->data)->addr = ADVFS_W64(advfs5_addr(vd,
	    blk[!i]));
	to->base = to->last = seq[i];
	return true;
}

/* What is on the disk behind the good part of a log that was cut */
static bool
see_disk(advfs5_jrnl_t *j)
{
	const uint32_t size = j->vol[1]->blk_size;
	uint8_t *mem = malloc(2U * (size_t)size);
	uint8_t *buf[2] = { mem, mem + size };
	uint32_t vd;
	bool ok;

	if (mem == NULL) {
		j->nomem = true;
		return false;
	}
	ok = keep_newer(j, mem);
	for (vd = 1; ok && vd <= ADVFS5_MAX_VD; vd++)
		ok = j->vol[vd] == NULL || same_copy(j, vd, buf);
	free(mem);
	return ok;
}

int
advfs5_jrnl_load(advfs5_jrnl_t *j, const advfs5_dev_t *vol, uint32_t nvol)
{
	const advfs5_dev_t *v;
	uint32_t i;

	memset(j, 0, sizeof(*j));
	for (i = 0; i < nvol; i++) {
		if (vol[i].h == NULL || j->vol[vol[i].vd] != NULL ||
		    vol[i].blk_size != vol[0].blk_size ||
		    memcmp(vol[i].h->meta_uuid, vol[0].h->meta_uuid,
		    sizeof(vol[i].h->meta_uuid)) != 0)
			return ADVFS_E_CORRUPT;
		j->vol[vol[i].vd] = &vol[i];
	}
	v = j->vol[1];
	if (v == NULL)
		return ADVFS_E_NOENT;
	if (!geo_of(v, &j->geo))
		return ADVFS_E_CORRUPT;

	j->io.read = log_read;
	j->io.ctx = (void *)(uintptr_t)v;
	j->io.buf_pages = BUF_PAGES;
	j->io.buf = malloc((size_t)BUF_PAGES * ADVFS5_LOG_PGSZ);
	j->hash = calloc(HASH_SZ, sizeof(j->hash[0]));
	if (j->io.buf == NULL || j->hash == NULL) {
		advfs5_jrnl_free(j);
		return ADVFS_E_NOMEM;
	}
	j->state = advfs5_log_scan(&j->io, &j->geo, &j->scan);
	if (v->cut_log)
		cut_log(j);
	/* A log that was cut can have no segment */
	if (j->state == ADVFS5_LOG_OK && j->scan.used > 0)
		j->replay = advfs5_log_replay(&j->io, &j->geo, &j->scan,
		    v->blk_size, get_blk, j);
	if (j->cut == ADVFS5_LOG_OK || j->replay != ADVFS5_LOG_OK)
		return ADVFS_E_OK;
	if (!see_disk(j)) {
		if (j->nomem) {
			advfs5_jrnl_free(j);
			return ADVFS_E_NOMEM;
		}
		j->state = j->cut;
		j->cut = ADVFS5_LOG_OK;
	/* No repair fits into the segments of this log */
	} else if (advfs5_jrnl_room(j) < 2U) {
		new_geo(&j->geo);
	}
	return ADVFS_E_OK;
}

void
advfs5_jrnl_free(advfs5_jrnl_t *j)
{
	advfs5_jblk_t *b;
	uint32_t i;

	for (i = 0; j->hash != NULL && i < HASH_SZ; i++) {
		while ((b = j->hash[i]) != NULL) {
			j->hash[i] = b->next;
			free_blk(b);
		}
	}
	free(j->hash);
	free(j->io.buf);
	free(j->bad);
	j->bad = NULL;
	j->hash = NULL;
	j->io.buf = NULL;
}

/* ------------------------------------------------------------------ */
/* Writing                                                            */
/* ------------------------------------------------------------------ */

void
advfs5_jrnl_each(const advfs5_jrnl_t *j, void (*fn)(uint32_t vd, uint64_t blk,
    void *arg), void *arg)
{
	const advfs5_jblk_t *b;
	uint32_t i;

	for (i = 0; i < HASH_SZ; i++) {
		for (b = j->hash[i]; b != NULL; b = b->next)
			fn(b->vd, b->blk, arg);
	}
}

bool
advfs5_jrnl_clean(const advfs5_jrnl_t *j)
{
	const struct advfs5_log_scan *scan = &j->scan;
	enum advfs5_blk_state state;
	const advfs5_jblk_t *b;
	const advfs5_blk_t *h;
	uint8_t *buf;
	bool ok = true;
	uint32_t i;

	if (j->state != ADVFS5_LOG_OK || j->replay != ADVFS5_LOG_OK ||
	    j->cut != ADVFS5_LOG_OK || !scan->anchor.clean || !scan->same ||
	    j->missing)
		return false;
	buf = malloc(j->vol[1]->blk_size);
	if (buf == NULL)
		return false;
	h = (const void *)buf;
	/* The mark can be wrong */
	for (i = 0; ok && i < HASH_SZ; i++) {
		for (b = j->hash[i]; ok && b != NULL; b = b->next)
			ok = advfs5_vol_meta(j->vol[b->vd], b->blk, NULL, buf,
			    &state) == ADVFS_E_OK && state == ADVFS5_BLK_OK &&
			    ADVFS_R64(h->seq) >= b->b.last;
	}
	free(buf);
	return ok;
}

uint64_t
advfs5_jrnl_newest(const advfs5_jrnl_t *j)
{
	const advfs5_jblk_t *b;
	advfs5_jrnl_t tmp = *j;		/* takes an error, which is not one here */
	uint8_t *buf = malloc(j->vol[1]->blk_size);
	uint64_t seq, newest = 0;
	uint32_t i;

	for (i = 0; buf != NULL && i < HASH_SZ; i++) {
		for (b = j->hash[i]; b != NULL; b = b->next) {
			if (j->vol[b->vd] != NULL && seq_on_disk(&tmp, b->vd,
			    b->blk, buf, &seq) && seq != NO_SEQ &&
			    seq > newest)
				newest = seq;
		}
	}
	free(buf);
	return newest;
}

/* With lost, a header that can be written again is no reason */
static const char *
refuse(const advfs5_jrnl_t *j, bool lost)
{
	const advfs5_dev_t *v;
	uint32_t vd;

	if (j->state != ADVFS5_LOG_OK)
		return advfs5_log_strstate(j->state);
	if (j->replay != ADVFS5_LOG_OK)
		return advfs5_log_strstate(j->replay);
	if (j->missing)
		return "it changes a volume that is not given";
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		v = j->vol[vd];
		if (v == NULL)
			continue;
		if ((v->hdrs.lost || v->hdrs.conflict) &&
		    !(lost && advfs5_vol_lost(v)))
			return v->hdrs.lost ? "the header of a volume is "
			    "damaged" : "the copies of a header contradict "
			    "each other";
		if (v->hdrs.cut)
			return "a volume is larger than its device";
	}
	/* The others can have old marks after a power cut */
	if (advfs5_hdrs_access(j->vol[1]->h, true) != ADVFS5_READ_WRITE)
		return "the file system has features that are not known here";
	if (j->vol[1]->sector > ADVFS_R32(j->vol[1]->h->align_size))
		return "the drive has larger sectors than the log was made "
		    "for";
	return NULL;
}

const char *
advfs5_jrnl_refuse(const advfs5_jrnl_t *j)
{
	return refuse(j, false);
}

const char *
advfs5_jrnl_refuse_lost(const advfs5_jrnl_t *j)
{
	return refuse(j, true);
}

static bool
put_anchors(const advfs5_jrnl_t *j, const struct advfs5_log_anchor *a,
    int first)
{
	const advfs5_dev_t *v = j->vol[1];
	/* All of the page: a drive that cannot read it can take a new place */
	static uint8_t page[ADVFS5_LOG_PGSZ];
	int i, which;

	/* Never both at a time: a power cut can destroy one */
	for (i = 0; i < 2; i++) {
		which = i == 0 ? first : !first;
		advfs5_log_anchor_fill(page, &j->geo, which, a);
		if (advfs5_vol_write(v, log_pos(v) + advfs5_log_anchor_off(
		    &j->geo, which), page, sizeof(page)) != ADVFS_E_OK ||
		    advfs5_vol_flush(v) != ADVFS_E_OK)
			return false;
	}
	return true;
}

static bool
flush_all(const advfs5_jrnl_t *j)
{
	uint32_t i;

	for (i = 1; i <= ADVFS5_MAX_VD; i++) {
		if (j->vol[i] != NULL &&
		    advfs5_vol_flush(j->vol[i]) != ADVFS_E_OK)
			return false;
	}
	return true;
}

static bool
put_blocks(const advfs5_jrnl_t *j)
{
	const uint32_t size = j->vol[1]->blk_size;
	const advfs5_jblk_t *b;
	uint32_t i;

	for (i = 0; i < HASH_SZ; i++) {
		for (b = j->hash[i]; b != NULL; b = b->next) {
			advfs5_blk_seal(b->b.data, size, b->b.last);
			if (advfs5_vol_write(j->vol[b->vd], b->blk *
			    (uint64_t)size, b->b.data, size) != ADVFS_E_OK)
				return false;
		}
	}
	return flush_all(j);
}

/* The first segment of the new epoch, which is empty.  mem has room for it. */
static bool
put_segment(const advfs5_jrnl_t *j, struct advfs5_run *r, uint8_t *mem)
{
	const advfs5_dev_t *v = j->vol[1];
	struct advfs5_log_build b;
	struct advfs5_log_seg s;
	uint8_t *page[ADVFS5_HDR_UNIT / ADVFS5_LOG_PGSZ];
	uint32_t i;

	for (i = 0; i < j->geo.unit; i++)
		page[i] = mem + (size_t)i * ADVFS5_LOG_PGSZ;
	memset(&s, 0, sizeof(s));
	s.first_txn = s.last_txn = j->scan.last.last_txn;
	advfs5_run_next(r, &s);
	advfs5_log_begin(&b, page, j->geo.unit);
	/* Rule: this segment is exactly one alignment unit, at the place of the
	 * first missing segment.  So it does not wrap.  And as each segment has
	 * a unit at least, a later one that proves the damage of the old log
	 * stays, and a mount refuses the volume until the first new anchor is
	 * there.  If it were longer, a mount could replay the old log over the
	 * repairs. */
	if (!advfs5_log_finish(&b, &j->geo, r->epoch, &s))
		return false;
	advfs5_run_add(r, &s);
	if (advfs5_vol_write(v, log_pos(v) + advfs5_log_ring_off(&j->geo,
	    s.pos), mem, (size_t)s.pages * ADVFS5_LOG_PGSZ) != ADVFS_E_OK ||
	    advfs5_vol_flush(v) != ADVFS_E_OK)
		return false;
	(void)advfs5_run_done(r, s.seq);
	return true;
}

int
advfs5_jrnl_write(advfs5_jrnl_t *j)
{
	struct advfs5_run_seg seg[2U * ADVFS5_LOG_MAX_FLIGHT];
	struct advfs5_log_anchor a;
	struct advfs5_run r;
	uint8_t *mem;
	int first, rc = ADVFS_E_IO;

	if (j->cut != ADVFS5_LOG_OK)
		return ADVFS_E_CORRUPT;
	mem = malloc((size_t)j->geo.unit * ADVFS5_LOG_PGSZ);
	if (mem == NULL)
		return ADVFS_E_NOMEM;
	/* What was read can be only in the cache of the drive */
	if (advfs5_vol_flush(j->vol[1]) != ADVFS_E_OK)
		goto out;
	first = advfs5_run_recover(&j->scan, &a);
	if (!put_anchors(j, &a, first) || !put_blocks(j))
		goto out;
	memset(seg, 0, sizeof(seg));
	advfs5_run_after(&r, &j->geo, &j->scan, &a, seg,
	    2U * ADVFS5_LOG_MAX_FLIGHT);
	if (!put_segment(j, &r, mem))
		goto out;
	advfs5_run_anchor(&r, 0, true, &a);
	if (put_anchors(j, &a, 0))
		rc = ADVFS_E_OK;
out:
	free(mem);
	return rc;
}

/* ------------------------------------------------------------------ */
/* Changes                                                            */
/* ------------------------------------------------------------------ */

/* Pages of a segment with n whole blocks */
static uint32_t
seg_pages(const advfs5_jrnl_t *j, uint32_t n)
{
	return advfs5_log_pages(&j->geo, sizeof(advfs5_seg_t) + (uint64_t)n *
	    advfs5_log_whole_len(j->vol[1]->blk_size));
}

/* The next segment, with these blocks, durable.  *seq gets its number. */
static int
put_changes(advfs5_jrnl_t *j, const advfs5_change_t *c, uint32_t n,
    uint64_t *seq)
{
	const advfs5_dev_t *v = j->vol[1];
	const uint32_t size = v->blk_size;
	const uint32_t max = seg_pages(j, n);
	uint8_t *mem = calloc(max, ADVFS5_LOG_PGSZ);
	uint8_t **page = calloc(max, sizeof(*page));
	struct advfs5_log_build b;
	struct advfs5_log_seg s;
	bool ok = mem != NULL && page != NULL;
	int rc = ok ? ADVFS_E_IO : ADVFS_E_NOMEM;
	uint32_t i;

	for (i = 0; ok && i < max; i++)
		page[i] = mem + (size_t)i * ADVFS5_LOG_PGSZ;
	memset(&s, 0, sizeof(s));
	s.first_txn = s.last_txn = j->run.durable_txn + (n > 0);
	advfs5_run_next(&j->run, &s);
	if (ok)
		advfs5_log_begin(&b, page, max);
	for (i = 0; ok && i < n; i++)
		ok = advfs5_log_add_whole(&b, c[i].vd, c[i].blk, c[i].data,
		    size);
	if (ok)
		ok = advfs5_run_room(&j->run) && advfs5_log_finish(&b, &j->geo,
		    j->run.epoch, &s);
	if (ok) {
		advfs5_run_add(&j->run, &s);
		*seq = s.seq;
	}
	/* It can go on at the start of the ring */
	for (i = 0; ok && i < s.pages; i++)
		ok = advfs5_vol_write(v, log_pos(v) + advfs5_log_ring_off(
		    &j->geo, (s.pos + i) % j->geo.ring), page[i],
		    ADVFS5_LOG_PGSZ) == ADVFS_E_OK;
	if (ok && advfs5_vol_flush(v) == ADVFS_E_OK) {
		(void)advfs5_run_done(&j->run, s.seq);
		rc = ADVFS_E_OK;
	}
	free(page);
	free(mem);
	return rc;
}

/* The tail goes to the newest segment, so all before it has to be in place */
static bool
move_tail(advfs5_jrnl_t *j, bool clean)
{
	struct advfs5_log_anchor a;

	advfs5_run_anchor(&j->run, 0, clean, &a);
	if (!put_anchors(j, &a, 0))
		return false;
	advfs5_run_anchor_done(&j->run, &a);
	return true;
}

/* A drive usually takes another place for a page that it cannot read when that
 * is written.  Nothing of the log that was replayed is in these pages. */
static bool
renew_pages(const advfs5_jrnl_t *j)
{
	static const uint8_t zero[ADVFS5_LOG_PGSZ];
	const advfs5_dev_t *v = j->vol[1];
	uint8_t page[ADVFS5_LOG_PGSZ];
	uint64_t pos;
	uint32_t i;

	for (i = 0; i < j->nbad; i++) {
		if ((j->bad[i] + j->geo.ring - j->scan.anchor.tail_pos) %
		    j->geo.ring < j->scan.used)
			return false;
		pos = log_pos(v) + advfs5_log_ring_off(&j->geo, j->bad[i]);
		if (advfs5_vol_write(v, pos, zero, sizeof(zero)) !=
		    ADVFS_E_OK || advfs5_vol_flush(v) != ADVFS_E_OK)
			return false;
		/* Ask the drive, and not the memory */
		(void)posix_fadvise(v->fd, (off_t)pos, sizeof(page),
		    POSIX_FADV_DONTNEED);
		if (advfs5_vol_pread(v, pos, page, sizeof(page)) != 0 ||
		    memcmp(page, zero, sizeof(page)) != 0)
			return false;
	}
	return true;
}

/* The new log behind the segments that were replayed.  Its epoch and its
 * numbers are higher than all that the old one and, with top as the caller has
 * raised it, the blocks have. */
static int
new_log(advfs5_jrnl_t *j)
{
	const struct advfs5_log_scan *scan = &j->scan;
	const uint32_t pos = scan->used > 0 ? (scan->last.pos +
	    scan->last.pages) % j->geo.ring : scan->anchor.tail_pos;
	struct advfs5_log_anchor a;
	uint8_t *mem;
	int rc = ADVFS_E_IO;

	if (j->top >= MAX_NUM)
		return ADVFS_E_CORRUPT;
	mem = malloc((size_t)j->geo.unit * ADVFS5_LOG_PGSZ);
	if (mem == NULL)
		return ADVFS_E_NOMEM;
	memset(j->seg, 0, sizeof(j->seg));
	advfs5_run_start(&j->run, &j->geo, j->top_epoch + 1U,
	    scan->anchor.generation, j->top + 1U, pos, j->seg,
	    2U * ADVFS5_LOG_MAX_FLIGHT);
	if (put_segment(j, &j->run, mem)) {
		advfs5_run_anchor(&j->run, 0, true, &a);
		if (put_anchors(j, &a, !scan->best))
			rc = ADVFS_E_OK;
	}
	free(mem);
	return rc;
}

/* Blocks that go to their place without the log */
static int
put_direct(const advfs5_jrnl_t *j, const advfs5_change_t *c, uint32_t n)
{
	const uint32_t size = j->vol[1]->blk_size;
	const advfs5_blk_t *b;
	uint8_t *old = malloc(size);
	uint32_t i;
	int rc = old != NULL ? ADVFS_E_OK : ADVFS_E_NOMEM;

	for (i = 0; rc == ADVFS_E_OK && i < n; i++) {
		/* One after the other: two can be copies of the same, and have
		 * to stay equal, also in the number of their last change.  The
		 * good one is not written: a power cut could destroy it. */
		b = (const void *)c[i].data;
		advfs5_blk_seal(c[i].data, size, ADVFS_R64(b->seq));
		if (advfs5_vol_read(j->vol[c[i].vd], c[i].blk, old) ==
		    ADVFS_E_OK && memcmp(old, c[i].data, size) == 0)
			continue;
		if (advfs5_vol_write(j->vol[c[i].vd], c[i].blk *
		    (uint64_t)size, c[i].data, size) != ADVFS_E_OK ||
		    advfs5_vol_flush(j->vol[c[i].vd]) != ADVFS_E_OK)
			rc = ADVFS_E_IO;
	}
	free(old);
	return rc;
}

int
advfs5_jrnl_begin(advfs5_jrnl_t *j)
{
	struct advfs5_log_anchor a;
	uint64_t seq;
	int first, rc;

	if (j->cut != ADVFS5_LOG_OK)
		return advfs5_jrnl_refuse(j) == NULL && renew_pages(j) &&
		    put_blocks(j) ? ADVFS_E_OK : ADVFS_E_IO;
	if (!advfs5_jrnl_clean(j) || advfs5_jrnl_refuse(j) != NULL)
		return ADVFS_E_IO;
	/* As a mount does it */
	if (advfs5_vol_flush(j->vol[1]) != ADVFS_E_OK)
		return ADVFS_E_IO;
	first = advfs5_run_recover(&j->scan, &a);
	if (!put_anchors(j, &a, first))
		return ADVFS_E_IO;
	memset(j->seg, 0, sizeof(j->seg));
	advfs5_run_after(&j->run, &j->geo, &j->scan, &a, j->seg,
	    2U * ADVFS5_LOG_MAX_FLIGHT);
	rc = put_changes(j, NULL, 0, &seq);
	if (rc == ADVFS_E_OK && !move_tail(j, false))
		rc = ADVFS_E_IO;
	return rc;
}

uint32_t
advfs5_jrnl_room(const advfs5_jrnl_t *j)
{
	uint32_t n = 0;

	while (n < 64U && seg_pages(j, n + 1U) <= j->geo.max_seg)
		n++;
	return n;
}

int
advfs5_jrnl_commit(advfs5_jrnl_t *j, const advfs5_change_t *c, uint32_t n)
{
	const uint32_t size = j->vol[1]->blk_size;
	const advfs5_blk_t *b;
	uint64_t seq = 0;
	uint32_t i;
	int rc;

	/* The log could never be replayed with a block that does not exist, and
	 * one with another address would replace something else */
	for (i = 0; i < n; i++) {
		b = (const void *)c[i].data;
		if (c[i].vd == 0 || c[i].vd > ADVFS5_MAX_VD ||
		    j->vol[c[i].vd] == NULL ||
		    !may_hold(j->vol[c[i].vd], c[i].blk) ||
		    ADVFS_R64(b->addr) != advfs5_addr(c[i].vd, c[i].blk))
			return ADVFS_E_CORRUPT;
	}
	if (j->cut != ADVFS5_LOG_OK)
		return put_direct(j, c, n);
	rc = put_changes(j, c, n, &seq);
	if (rc != ADVFS_E_OK)
		return rc;
	/* A block may only go to its place if the anchors know that its segment
	 * was durable.  The tail is that segment, and stays there. */
	if (!move_tail(j, false))
		return ADVFS_E_IO;
	for (i = 0; i < n; i++) {
		advfs5_blk_seal(c[i].data, size, seq);
		if (advfs5_vol_write(j->vol[c[i].vd], c[i].blk *
		    (uint64_t)size, c[i].data, size) != ADVFS_E_OK)
			return ADVFS_E_IO;
	}
	return flush_all(j) ? ADVFS_E_OK : ADVFS_E_IO;
}

int
advfs5_jrnl_end(advfs5_jrnl_t *j)
{
	uint64_t seq;
	int rc;

	if (j->cut != ADVFS5_LOG_OK)
		return new_log(j);
	rc = put_changes(j, NULL, 0, &seq);
	if (rc == ADVFS_E_OK && !move_tail(j, true))
		rc = ADVFS_E_IO;
	return rc;
}

uint64_t
advfs5_jrnl_min(uint32_t blk_size)
{
	return blk_size == 65536U ? 32U << 20 : blk_size == 16384U ? 8U << 20 :
	    2U << 20;
}

uint64_t
advfs5_jrnl_size(uint64_t bytes, uint32_t blk_size)
{
	const uint64_t min = advfs5_jrnl_min(blk_size);
	uint64_t len;

	if (bytes < 8ULL << 30) {
		len = bytes / 128U;
		len = len < min ? min : len;
	} else {
		len = bytes / 2048U;
		len = len < 64U << 20 ? 64U << 20 : len;
		len = len > ADVFS5_JRNL_NEW_MAX ? ADVFS5_JRNL_NEW_MAX :
		    len;
	}
	return len - len % ADVFS5_HDR_UNIT;
}

int
advfs5_jrnl_fill(const advfs5_dev_t *v)
{
	const uint64_t start = log_pos(v);
	const uint64_t len = ADVFS_R64(v->h->log_blk_cnt) * v->blk_size;
	const size_t part = 1U << 20;
	uint8_t *mem = calloc(1, part);
	uint64_t at;
	int rc = ADVFS_E_OK;

	if (mem == NULL)
		return ADVFS_E_NOMEM;
	for (at = 0; at < len && rc == ADVFS_E_OK; at += part)
		rc = advfs5_vol_write(v, start + at, mem,
		    len - at < part ? (size_t)(len - at) : part);
	free(mem);
	return rc;
}

int
advfs5_jrnl_format(const advfs5_dev_t *v)
{
	struct advfs5_run_seg seg[2U * ADVFS5_LOG_MAX_FLIGHT];
	struct advfs5_log_anchor a;
	struct advfs5_run r;
	advfs5_jrnl_t j;
	uint8_t *mem;
	size_t len;
	int rc = ADVFS_E_IO;

	memset(&j, 0, sizeof(j));
	j.vol[1] = v;
	if (!geo_of(v, &j.geo))
		return ADVFS_E_SIZE_OVERFLOW;
	new_geo(&j.geo);
	if (!advfs5_log_geo_valid(&j.geo))
		return ADVFS_E_SIZE_OVERFLOW;
	len = (size_t)j.geo.unit * ADVFS5_LOG_PGSZ;
	mem = calloc(1, len);
	if (mem == NULL)
		return ADVFS_E_NOMEM;
	/* Both anchors have a unit for themselves, which is zero otherwise */
	if (advfs5_vol_write(v, log_pos(v), mem, len) != ADVFS_E_OK ||
	    advfs5_vol_write(v, log_pos(v) + advfs5_log_anchor_off(&j.geo, 1),
	    mem, len) != ADVFS_E_OK)
		goto out;
	memset(seg, 0, sizeof(seg));
	advfs5_run_start(&r, &j.geo, 1, 0, 1, 0, seg,
	    2U * ADVFS5_LOG_MAX_FLIGHT);
	if (!put_segment(&j, &r, mem))
		goto out;
	advfs5_run_anchor(&r, 0, true, &a);
	if (put_anchors(&j, &a, 0))
		rc = ADVFS_E_OK;
out:
	free(mem);
	return rc;
}

/* ------------------------------------------------------------------ */
/* Output                                                             */
/* ------------------------------------------------------------------ */

static void
print_segs(advfs5_jrnl_t *j, FILE *out)
{
	uint32_t pos = j->scan.anchor.tail_pos, n = 0;
	struct advfs5_log_seg s;

	while (n < j->scan.used && advfs5_log_segment(&j->io, &j->geo,
	    j->scan.anchor.epoch, pos, &s) == ADVFS5_LOG_OK) {
		fprintf(out, "  segment %" PRIu64 ": page %" PRIu32 ", %"
		    PRIu32 " pages, %" PRIu32 " records, transactions %"
		    PRIu64 " to %" PRIu64 ", durable up to %" PRIu64 "\n",
		    s.seq, pos, s.pages, s.recs, s.first_txn, s.last_txn,
		    s.durable_seq);
		n += s.pages;
		pos = (pos + s.pages) % j->geo.ring;
	}
	if (n < j->scan.used)
		fprintf(out, "  page %" PRIu32 ": cannot be read again\n",
		    pos);
}

void
advfs5_jrnl_print(advfs5_jrnl_t *j, bool segs, FILE *out)
{
	const struct advfs5_log_scan *scan = &j->scan;
	const struct advfs5_log_anchor *a = &scan->anchor;
	int i;

	fprintf(out, "log: %" PRIu32 " pages of %u bytes from byte %" PRIu64
	    " on\n", j->geo.ring, ADVFS5_LOG_PGSZ, log_pos(j->vol[1]) +
	    advfs5_log_ring_off(&j->geo, 0));
	for (i = 0; i < 2; i++) {
		fprintf(out, "anchor %c: ", 'A' + i);
		if (a->tail_seq == 0)
			fprintf(out, "no anchor can be used\n");
		else if (!scan->valid[i])
			fprintf(out, "not valid\n");
		else if (i == scan->best)
			fprintf(out, "generation %" PRIu64 ", epoch %" PRIu64
			    ", tail is segment %" PRIu64 " at page %" PRIu32
			    ", durable up to %" PRIu64 "%s\n", a->generation,
			    a->epoch, a->tail_seq, a->tail_pos, a->durable_seq,
			    a->clean ? ", clean" : "");
		else
			fprintf(out, "%s\n", scan->same ? "the same" :
			    "older");
	}
	if (segs)
		print_segs(j, out);
}

bool
advfs5_jrnl_blocks(const advfs5_jrnl_t *j, bool all, FILE *out)
{
	const uint32_t size = j->vol[1]->blk_size;
	enum advfs5_blk_state state;
	const advfs5_jblk_t *b;
	bool ok = true;
	uint32_t i;

	for (i = 0; i < HASH_SZ; i++) {
		for (b = j->hash[i]; b != NULL; b = b->next) {
			/* As it would be written */
			advfs5_blk_seal(b->b.data, size, b->b.last);
			state = advfs5_blk_check(b->b.data, size, j->geo.uuid,
			    advfs5_addr(b->vd, b->blk), NULL);
			if (state != ADVFS5_BLK_OK)
				ok = false;
			else if (!all)
				continue;
			fprintf(out, "  volume %" PRIu32 " block %" PRIu64
			    ": segments %" PRIu64 " to %" PRIu64 ", %s\n",
			    b->vd, b->blk, b->b.base, b->b.last,
			    advfs5_blk_strstate(state));
		}
	}
	return ok;
}

void
advfs5_jrnl_lost(const advfs5_jrnl_t *j, FILE *out)
{
	const struct advfs5_log_scan *scan = &j->scan;
	uint32_t i;

	if (j->cut == ADVFS5_LOG_OK)
		return;
	fprintf(out, "[ERR]  log: %s\n", advfs5_log_strstate(j->cut));
	for (i = 0; i < j->nbad && i < 16U; i++)
		fprintf(out, "       page %" PRIu32 " of the log (byte %" PRIu64
		    ") cannot be read\n", j->bad[i], log_pos(j->vol[1]) +
		    advfs5_log_ring_off(&j->geo, j->bad[i]));
	if (j->nbad > i)
		fprintf(out, "       and %" PRIu32 " more pages\n", j->nbad -
		    i);
	if (!scan->valid[0] && !scan->valid[1])
		fprintf(out, "       The anchors are at byte %" PRIu64 " and %"
		    PRIu64 "\n", log_pos(j->vol[1]) + advfs5_log_anchor_off(
		    &j->geo, 0), log_pos(j->vol[1]) + advfs5_log_anchor_off(
		    &j->geo, 1));
	if (scan->used > 0)
		fprintf(out, "       Segments %" PRIu64 " to %" PRIu64 " can be "
		    "replayed.  Changes after them are lost, also some that "
		    "were synced.\n", scan->anchor.tail_seq, scan->last.seq);
	else if (scan->anchor.clean)
		fprintf(out, "       It was marked as clean, so nothing should "
		    "be lost.\n");
	else
		fprintf(out, "       Nothing in it can be replayed.  The last "
		    "changes can be lost, also some that were synced.\n");
	if (scan->anchor.clean)
		return;
	if (j->top > scan->last.seq)
		fprintf(out, "       The last segment that is known is %" PRIu64
		    ".\n", j->top);
	if (j->behind > 0)
		fprintf(out, "       %" PRIu32 " segments are there, at least "
		    "in part, but %s.\n", j->behind, scan->valid[0] ||
		    scan->valid[1] ? "not all that comes before them" :
		    "without an anchor nobody knows where to start");
	if (j->nkept > 0)
		fprintf(out, "       %" PRIu64 " blocks are newer on the disk, "
		    "and stay as they are.\n", j->nkept);
	if (j->nother > 0)
		fprintf(out, "       %" PRIu64 " blocks are newer on the disk, "
		    "but belong to something else or to no segment that can "
		    "be, and are replaced.\n",
		    j->nother);
	fprintf(out, "       Files can have old contents, or some of other "
	    "files.\n");
}

void
advfs5_jrnl_result(const advfs5_jrnl_t *j, FILE *out)
{
	const struct advfs5_log_scan *scan = &j->scan;
	const char *why = advfs5_jrnl_refuse(j);

	if (j->state != ADVFS5_LOG_OK)
		fprintf(out, "log: %s\n", advfs5_log_strstate(j->state));
	if (scan->bad_page != ADVFS5_LOG_NO_PAGE)
		fprintf(out, "log: page %" PRIu32 " (byte %" PRIu64 ") cannot "
		    "be read\n", scan->bad_page, log_pos(j->vol[1]) +
		    advfs5_log_ring_off(&j->geo, scan->bad_page));
	if (j->io.error != 0)
		fprintf(out, "log: %s, which says nothing about the log\n",
		    strerror(-j->io.error));
	if (j->state != ADVFS5_LOG_OK) {
		if (scan->used > 0)
			fprintf(out, "log: segment %" PRIu64 " is the last one "
			    "that can be used\n", scan->last.seq);
		return;
	}
	if (j->nomem)
		fprintf(out, "log: not enough memory for a replay\n");
	else if (j->replay == ADVFS5_LOG_CALLER)
		fprintf(out, "log: a record for block %" PRIu64 " of volume %"
		    PRIu32 ", which cannot hold metadata\n", j->bad_blk,
		    j->bad_vd);
	else if (j->replay != ADVFS5_LOG_OK)
		fprintf(out, "log: %s\n", advfs5_log_strstate(j->replay));
	else
		fprintf(out, "log: %" PRIu64 " segments in use, %" PRIu64
		    " blocks to write%s\n", scan->last.seq -
		    scan->anchor.tail_seq + 1U, j->nblk, j->nblk == 0 ? "" :
		    advfs5_jrnl_clean(j) ? ", which are in place already" :
		    scan->anchor.clean ? ", although it is marked as clean" :
		    "");
	if (j->replay == ADVFS5_LOG_OK && why != NULL)
		fprintf(out, "log: it cannot be replayed to the disk: %s\n",
		    why);
}
