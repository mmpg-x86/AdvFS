/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_jrnl.c -- the log of a file system of version 5
 */
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"

#include "advfs5_jrnl.h"
#include "advfs_io_posix.h"

#define BUF_PAGES	256U
#define HASH_SZ		65536U

static uint64_t
log_pos(const advfs5_vol_t *v)
{
	return ADVFS_R64(v->h->log_blk) << v->blk_bits;
}

static uint64_t
log_len(const advfs5_vol_t *v)
{
	return ADVFS_R64(v->h->log_blk_cnt) << v->blk_bits;
}

static int
log_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	const advfs5_vol_t *v = ctx;
	advfs_io_ops_t io;
	int fd = v->fd;

	advfs_io_posix_init(&io, &fd);
	return io.read(io.ctx, log_pos(v) + off, buf, len);
}

/* Whether a block can hold metadata: no header, no log */
static bool
may_hold(const advfs5_vol_t *v, uint64_t blk)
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

static struct advfs5_log_blk *
get_blk(void *ctx, uint32_t vd, uint64_t blk)
{
	advfs5_jrnl_t *j = ctx;
	const uint32_t size = j->vol[1]->blk_size;
	advfs5_jblk_t **head = &j->hash[(blk ^ vd * 40503U) % HASH_SZ], *b;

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

int
advfs5_jrnl_load(advfs5_jrnl_t *j, const advfs5_vol_t *vol, uint32_t nvol)
{
	const advfs5_vol_t *v;
	uint64_t pages;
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

	memcpy(j->geo.uuid, v->h->meta_uuid, sizeof(j->geo.uuid));
	j->geo.unit = ADVFS_R32(v->h->align_size) / ADVFS5_LOG_PGSZ;
	/* The check of the header has seen that there are three units */
	pages = log_len(v) / ADVFS5_LOG_PGSZ - 2U * j->geo.unit;
	if (pages > INT32_MAX)
		return ADVFS_E_CORRUPT;
	j->geo.ring = (uint32_t)pages;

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
	if (j->state == ADVFS5_LOG_OK)
		j->replay = advfs5_log_replay(&j->io, &j->geo, &j->scan,
		    v->blk_size, get_blk, j);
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
			free(b->b.data);
			free(b);
		}
	}
	free(j->hash);
	free(j->io.buf);
	j->hash = NULL;
	j->io.buf = NULL;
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
advfs5_jrnl_result(const advfs5_jrnl_t *j, FILE *out)
{
	const struct advfs5_log_scan *scan = &j->scan;

	if (j->state != ADVFS5_LOG_OK)
		fprintf(out, "log: %s\n", advfs5_log_strstate(j->state));
	if (scan->bad_page != ADVFS5_LOG_NO_PAGE)
		fprintf(out, "log: page %" PRIu32 " (byte %" PRIu64 ") cannot "
		    "be read\n", scan->bad_page, log_pos(j->vol[1]) +
		    advfs5_log_ring_off(&j->geo, scan->bad_page));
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
		    scan->anchor.tail_seq + 1U, j->nblk, scan->anchor.clean ?
		    ", but it was unmounted, so they are in place" : "");
	if (j->missing)
		fprintf(out, "log: some of these blocks are on a volume that "
		    "is not given\n");
}
