/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_hdrs.c -- the header of a volume of version 5 and its copies
 */
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/ods_endian.h"
#include "advfs5_hdrs.h"

/* A disk may only read whole sectors of this size */
#define READ_SZ		4096U

/* Read len bytes.  What is missing at the end of an image is 0.  Returns how
 * many could be read, and errno is set if that is not all of them. */
static size_t
read_at(int fd, uint64_t pos, uint8_t *buf, size_t len)
{
	size_t off;
	ssize_t n;

	memset(buf, 0, len);
	for (off = 0; off < len; off += (size_t)n) {
		n = pread(fd, buf + off, len - off, (off_t)(pos + off));
		if (n < 0 && errno == EINTR)
			n = 0;
		else if (n < 0)
			return off;
		else if (n == 0)
			break;
	}
	return len;
}

/* Whether the first block of the metadata belongs to the header */
static void
copy_meta(int fd, advfs5_copy_t *c)
{
	const uint32_t size = ADVFS_R32(c->h.blk_size);
	const uint64_t blk = ADVFS_R64(c->h.meta_blk);
	uint8_t *buf = malloc(size);

	c->meta = ADVFS5_BLK_NONE;
	if (buf == NULL)
		c->meta_err = ENOMEM;
	else if (read_at(fd, blk << advfs5_hdr_blk_bits(&c->h), buf, size) !=
	    size)
		c->meta_err = errno;
	else
		c->meta = advfs5_blk_check(buf, size, c->h.meta_uuid,
		    advfs5_addr(ADVFS_R16(c->h.vd_index), blk), NULL);
	free(buf);
}

static void
copy_read(int fd, uint64_t pos, advfs5_copy_t *c)
{
	uint8_t buf[READ_SZ];

	memset(c, 0, sizeof(*c));
	c->pos = pos;
	c->state = ADVFS5_HDR_NONE;
	/* The header can be in front of a bad sector */
	if (read_at(fd, pos, buf, sizeof(buf)) < sizeof(c->h)) {
		c->err = errno;
		return;
	}
	memcpy(&c->h, buf, sizeof(c->h));
	c->state = advfs5_hdr_check(&c->h, pos);
	if (c->state == ADVFS5_HDR_OK)
		copy_meta(fd, c);
}

static bool
good(const advfs5_copy_t *c)
{
	return c->pos != 0 && c->err == 0 && c->state == ADVFS5_HDR_OK &&
	    !c->other;
}

static bool
meta_good(const advfs5_copy_t *c)
{
	return c->meta_err == 0 && c->meta == ADVFS5_BLK_OK;
}

static bool
same_fs(const advfs5_hdr_t *a, const advfs5_hdr_t *b)
{
	return memcmp(a->meta_uuid, b->meta_uuid, sizeof(a->meta_uuid)) == 0 &&
	    a->vd_index == b->vd_index;
}

/*
 * A good header decides, also if a copy is newer: then a change was interrupted
 * before it got there.  Without it the newest copy counts that leads to
 * metadata of its own.  An older file system can have left its far copy near
 * the end of the device.  If nothing else tells which one is right, that is the
 * one nearer to the start.
 */
static void
choose(advfs5_hdrs_t *hs)
{
	const advfs5_copy_t *b;
	advfs5_copy_t *c;
	int i;

	hs->best = -1;
	for (i = 0; i < ADVFS5_COPIES; i++) {
		c = &hs->copy[i];
		c->other = false;
		if (!good(c))
			continue;
		b = hs->best < 0 ? NULL : &hs->copy[hs->best];
		if (b == NULL || (hs->best != ADVFS5_COPY_MAIN &&
		    (meta_good(c) != meta_good(b) ? meta_good(c) :
		    same_fs(&c->h, &b->h) && ADVFS_R64(c->h.generation) >
		    ADVFS_R64(b->h.generation))))
			hs->best = i;
	}
	if (hs->best < 0)
		return;
	b = &hs->copy[hs->best];
	hs->unsure = hs->best != ADVFS5_COPY_MAIN && !meta_good(b);
	for (i = 0; i < ADVFS5_COPIES; i++) {
		c = &hs->copy[i];
		if (good(c))
			c->other = !same_fs(&c->h, &b->h);
	}
}

bool
advfs5_hdrs_read(int fd, uint64_t size, advfs5_hdrs_t *hs)
{
	const advfs5_hdr_t *h;
	uint64_t last = 0, far_pos;
	advfs5_copy_t old;

	memset(hs, 0, sizeof(*hs));
	hs->size = size;
	copy_read(fd, ADVFS5_HDR_POS, &hs->copy[ADVFS5_COPY_MAIN]);
	copy_read(fd, ADVFS5_HDR_NEAR_POS, &hs->copy[ADVFS5_COPY_NEAR]);
	choose(hs);
	/* Where it is if the device still has its size */
	if (size >= ADVFS5_RESERVED + (uint64_t)ADVFS5_HDR_UNIT)
		last = size / ADVFS5_HDR_UNIT * ADVFS5_HDR_UNIT -
		    ADVFS5_HDR_UNIT;
	far_pos = hs->best >= 0 ? ADVFS_R64(hs->copy[hs->best].h.far_pos) :
	    last;
	if (far_pos != 0) {
		copy_read(fd, far_pos, &hs->copy[ADVFS5_COPY_FAR]);
		choose(hs);
	}
	/* An older file system can have left the near copy, with another place
	 * for the far one */
	if (hs->unsure && last != 0 && last != far_pos) {
		old = hs->copy[ADVFS5_COPY_FAR];
		copy_read(fd, last, &hs->copy[ADVFS5_COPY_FAR]);
		if (good(&hs->copy[ADVFS5_COPY_FAR]) &&
		    meta_good(&hs->copy[ADVFS5_COPY_FAR]))
			choose(hs);
		else
			hs->copy[ADVFS5_COPY_FAR] = old;
	}
	if (hs->best < 0)
		return false;
	h = &hs->copy[hs->best].h;
	/* The check has seen that this fits into 64 bits */
	hs->cut = size != 0 && ADVFS_R64(h->blk_cnt) <<
	    advfs5_hdr_blk_bits(h) > size;
	return true;
}

bool
advfs5_hdrs_search(int fd, uint64_t size, uint64_t from, advfs5_copy_t *c,
    uint64_t *nerr)
{
	uint64_t pos = from / ADVFS5_HDR_UNIT * ADVFS5_HDR_UNIT;

	if (pos < from)
		pos += ADVFS5_HDR_UNIT;
	for (; pos < size && size - pos >= READ_SZ; pos += ADVFS5_HDR_UNIT) {
		copy_read(fd, pos, c);
		if (c->err != 0)
			(*nerr)++;
		else if (c->state == ADVFS5_HDR_OK)
			return true;
	}
	return false;
}

bool
advfs5_hdrs_same(const advfs5_hdrs_t *hs)
{
	int i;

	if (hs->best < 0)
		return false;
	for (i = 0; i < ADVFS5_COPIES; i++) {
		/* A volume can have no place for a far copy */
		if (i == ADVFS5_COPY_FAR && hs->copy[i].pos == 0)
			continue;
		if (!good(&hs->copy[i]) || hs->copy[i].h.generation !=
		    hs->copy[hs->best].h.generation)
			return false;
	}
	return true;
}

void
advfs5_hdrs_print(const advfs5_hdrs_t *hs, FILE *out)
{
	static const char *const name[ADVFS5_COPIES] = {
		"header", "near copy", "far copy"
	};
	const advfs5_copy_t *c;
	uint64_t gen, used = 0;
	int i;

	if (hs->best >= 0)
		used = ADVFS_R64(hs->copy[hs->best].h.generation);
	for (i = 0; i < ADVFS5_COPIES; i++) {
		c = &hs->copy[i];
		gen = ADVFS_R64(c->h.generation);
		fprintf(out, "%-9s ", name[i]);
		if (c->pos == 0) {
			fprintf(out, "none\n");
			continue;
		}
		fprintf(out, "at byte %" PRIu64 ": ", c->pos);
		if (c->err != 0)
			fprintf(out, "%s\n", strerror(c->err));
		else if (c->state != ADVFS5_HDR_OK)
			fprintf(out, "%s\n", advfs5_hdr_strstate(c->state));
		else if (c->other)
			fprintf(out, "of another file system\n");
		else
			fprintf(out, "generation %" PRIu64 "%s%s%s\n", gen,
			    i == hs->best ? ", used" : gen < used ? ", old" :
			    gen > used ? ", of a change that was interrupted" :
			    "", meta_good(c) ? "" : ", its metadata: ",
			    meta_good(c) ? "" : c->meta_err != 0 ?
			    strerror(c->meta_err) :
			    advfs5_blk_strstate(c->meta));
	}
}
