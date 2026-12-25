/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_hdrs.c -- the header of a volume of version 5 and its copies
 */
#include <errno.h>
#include <inttypes.h>
#include <string.h>
#include <unistd.h>

#include "advfs/ods_endian.h"
#include "advfs5_hdrs.h"

/* A disk may only read whole sectors of this size */
#define READ_SZ		4096U

static void
copy_read(int fd, uint64_t pos, advfs5_copy_t *c)
{
	uint8_t buf[READ_SZ];
	size_t off;
	ssize_t n;

	memset(c, 0, sizeof(*c));
	c->pos = pos;
	c->state = ADVFS5_HDR_NONE;
	memset(buf, 0, sizeof(buf));
	/* What is missing at the end of an image is 0 */
	for (off = 0; off < sizeof(buf); off += (size_t)n) {
		n = pread(fd, buf + off, sizeof(buf) - off,
		    (off_t)(pos + off));
		if (n < 0 && errno == EINTR) {
			n = 0;
		} else if (n < 0) {
			/* The header can be in front of the bad sector */
			if (off >= sizeof(c->h))
				break;
			c->err = errno;
			return;
		} else if (n == 0) {
			break;
		}
	}
	memcpy(&c->h, buf, sizeof(c->h));
	c->state = advfs5_hdr_check(&c->h, pos);
}

static bool
good(const advfs5_copy_t *c)
{
	return c->pos != 0 && c->err == 0 && c->state == ADVFS5_HDR_OK &&
	    !c->other;
}

/*
 * A good header decides, also if a copy is newer: then a change was interrupted
 * before it got there.  Without it the newest good copy counts.  An older file
 * system can have left its far copy near the end of the device, so all have to
 * be of the same one as the first good one, which is nearer to the start.
 */
static void
choose(advfs5_hdrs_t *hs)
{
	advfs5_copy_t *c;
	int i;

	hs->best = -1;
	for (i = 0; i < ADVFS5_COPIES; i++) {
		c = &hs->copy[i];
		c->other = false;
		if (!good(c))
			continue;
		if (hs->best < 0) {
			hs->best = i;
			continue;
		}
		if (memcmp(c->h.meta_uuid, hs->copy[hs->best].h.meta_uuid,
		    sizeof(c->h.meta_uuid)) != 0 ||
		    c->h.vd_index != hs->copy[hs->best].h.vd_index)
			c->other = true;
		else if (hs->best != ADVFS5_COPY_MAIN &&
		    ADVFS_R64(c->h.generation) >
		    ADVFS_R64(hs->copy[hs->best].h.generation))
			hs->best = i;
	}
}

bool
advfs5_hdrs_read(int fd, uint64_t size, advfs5_hdrs_t *hs)
{
	const advfs5_hdr_t *h;
	uint64_t far_pos = 0;

	memset(hs, 0, sizeof(*hs));
	hs->size = size;
	copy_read(fd, ADVFS5_HDR_POS, &hs->copy[ADVFS5_COPY_MAIN]);
	copy_read(fd, ADVFS5_HDR_NEAR_POS, &hs->copy[ADVFS5_COPY_NEAR]);
	choose(hs);
	if (hs->best >= 0)
		far_pos = ADVFS_R64(hs->copy[hs->best].h.far_pos);
	else if (size >= ADVFS5_RESERVED + (uint64_t)ADVFS5_HDR_UNIT)
		far_pos = size / ADVFS5_HDR_UNIT * ADVFS5_HDR_UNIT -
		    ADVFS5_HDR_UNIT;
	if (far_pos != 0) {
		copy_read(fd, far_pos, &hs->copy[ADVFS5_COPY_FAR]);
		choose(hs);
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
			fprintf(out, "generation %" PRIu64 "%s\n", gen,
			    i == hs->best ? ", used" : gen < used ? ", old" :
			    gen > used ? ", of a change that was interrupted" :
			    "");
	}
}
