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

#include "advfs/ods.h"
#include "advfs/ods5_file.h"
#include "advfs/ods_endian.h"
#include "advfs/ods_validate.h"
#include "advfs5_crc.h"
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

/* Whether the first block of the metadata belongs to the header, or the copy of
 * that block */
static void
copy_meta(int fd, advfs5_copy_t *c, int i)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_CELLS,
		.file = ADVFS5_FIXED_FILE(ADVFS_R16(c->h.vd_index),
		    ADVFS5_FIXED_CELLS),
		.pos = ADVFS5_FIXED_BLK,
	};
	const uint32_t size = ADVFS_R32(c->h.blk_size);
	const uint64_t blk = i == 0 ? ADVFS_R64(c->h.meta_blk) :
	    ADVFS_R64(c->h.meta_copy);
	uint8_t *buf = malloc(size);

	c->meta[i].state = ADVFS5_BLK_NONE;
	if (buf == NULL)
		c->meta[i].err = ENOMEM;
	else if (read_at(fd, blk << advfs5_hdr_blk_bits(&c->h), buf, size) !=
	    size)
		c->meta[i].err = errno;
	else
		c->meta[i].state = advfs5_blk_check(buf, size, c->h.meta_uuid,
		    advfs5_addr(ADVFS_R16(c->h.vd_index), blk), &owner);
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
	if (c->state == ADVFS5_HDR_OK) {
		copy_meta(fd, c, 0);
		copy_meta(fd, c, 1);
	}
}

static bool
good(const advfs5_copy_t *c)
{
	return c->pos != 0 && c->err == 0 && c->state == ADVFS5_HDR_OK;
}

static bool
block_good(const advfs5_copy_t *c, int i)
{
	return c->meta[i].err == 0 && c->meta[i].state == ADVFS5_BLK_OK;
}

/* One of the two is enough to find the rest */
static bool
meta_good(const advfs5_copy_t *c)
{
	return block_good(c, 0) || block_good(c, 1);
}

static bool
same_fs(const advfs5_hdr_t *a, const advfs5_hdr_t *b)
{
	return memcmp(a->meta_uuid, b->meta_uuid, sizeof(a->meta_uuid)) == 0 &&
	    a->vd_index == b->vd_index;
}

/* Which copy counts without the header: the newest one that leads to metadata of
 * its own.  An older file system can have left its far copy near the end of the
 * device.  If nothing else tells which one is right, that is the one nearer to
 * the start. */
static bool
better_copy(const advfs5_copy_t *c, const advfs5_copy_t *b)
{
	if (meta_good(c) != meta_good(b))
		return meta_good(c);
	return same_fs(&c->h, &b->h) && ADVFS_R64(c->h.generation) >
	    ADVFS_R64(b->h.generation);
}

/*
 * A good header decides, but for a copy that is newer by one generation: then
 * a change was interrupted before it got to the header.  The kernel module does
 * the same, in the same order.
 */
static void
choose(advfs5_hdrs_t *hs)
{
	const advfs5_copy_t *b;
	advfs5_copy_t *c;
	enum advfs5_hdr_order order;
	int i;

	hs->best = -1;
	hs->lost = !good(&hs->copy[ADVFS5_COPY_MAIN]);
	hs->conflict = false;
	for (i = 0; i < ADVFS5_COPIES; i++) {
		c = &hs->copy[i];
		if (!good(c))
			continue;
		b = hs->best < 0 ? NULL : &hs->copy[hs->best];
		if (b == NULL || (hs->lost ? better_copy(c, b) :
		    advfs5_hdr_compare(&b->h, &c->h) == ADVFS5_HDR_NEWER))
			hs->best = i;
	}
	if (hs->best < 0)
		return;
	b = &hs->copy[hs->best];
	hs->unsure = hs->lost && !meta_good(b);
	for (i = 0; i < ADVFS5_COPIES; i++) {
		c = &hs->copy[i];
		c->other = c->conflict = false;
		if (!good(c) || i == hs->best)
			continue;
		order = advfs5_hdr_compare(&b->h, &c->h);
		c->other = order == ADVFS5_HDR_OTHER;
		c->conflict = order == ADVFS5_HDR_CONFLICT ||
		    order == ADVFS5_HDR_NEWER;
		hs->conflict = hs->conflict || c->conflict;
	}
}

/* The place of the far copy, if the device still has its size, or 0 */
static uint64_t
last_unit(uint64_t size)
{
	return size < ADVFS5_RESERVED + (uint64_t)ADVFS5_HDR_UNIT ? 0 :
	    size / ADVFS5_HDR_UNIT * ADVFS5_HDR_UNIT - ADVFS5_HDR_UNIT;
}

bool
advfs5_hdrs_read(int fd, uint64_t size, advfs5_hdrs_t *hs)
{
	const advfs5_hdr_t *h;
	const uint64_t last = last_unit(size);
	uint64_t far_pos;
	advfs5_copy_t old;

	memset(hs, 0, sizeof(*hs));
	hs->size = size;
	copy_read(fd, ADVFS5_HDR_POS, &hs->copy[ADVFS5_COPY_MAIN]);
	copy_read(fd, ADVFS5_HDR_NEAR_POS, &hs->copy[ADVFS5_COPY_NEAR]);
	choose(hs);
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

/* A header of version 5 where only the magic number is damaged */
static bool
magic_lost(const advfs5_hdr_t *h)
{
	advfs5_hdr_t t = *h;

	t.magic = ADVFS_W32(ADVFS_MAGIC_V5);
	return h->magic != t.magic && ADVFS_R32(h->crc32c) ==
	    advfs5_crc32c(&t, offsetof(advfs5_hdr_t, crc32c));
}

/* What a place says that is not the main one */
static void
kind_copy(const advfs5_copy_t *c, bool near, bool *yes, bool *doubt)
{
	if (c->err != 0 || magic_lost(&c->h))
		*doubt = true;
	else if (c->state == ADVFS5_HDR_NONE)
		return;
	else if (c->state == ADVFS5_HDR_UNFINISHED)
		*doubt = true;
	/* Something damaged at the end can be from an older file system */
	else if (c->state == ADVFS5_HDR_OK || near)
		*yes = true;
	else
		*doubt = true;
}

enum advfs5_kind
advfs5_hdrs_kind(int fd, uint64_t size)
{
	const uint64_t last = last_unit(size);
	uint8_t buf[READ_SZ];
	advfs_domain_root_t dr;
	advfs5_copy_t c;
	uint64_t far_pos = 0;
	uint32_t magic = 0;
	bool yes = false, doubt = false;

	/* The headers have one sector */
	if (read_at(fd, ADVFS5_HDR_POS, buf, sizeof(buf)) < sizeof(c.h))
		doubt = true;
	memcpy(&dr, buf, sizeof(dr));
	magic = ADVFS_R32(dr.magic);
	if (magic == ADVFS_MAGIC_V5)
		return ADVFS5_KIND_YES;
	if (magic == MSFS_MAGIC && ADVFS_R32(dr.crc32c) ==
	    advfs_crc32c(&dr, offsetof(advfs_domain_root_t, crc32c)))
		return ADVFS5_KIND_NO;
	memcpy(&c.h, buf, sizeof(c.h));
	if (magic_lost(&c.h))
		doubt = true;

	copy_read(fd, ADVFS5_HDR_NEAR_POS, &c);
	kind_copy(&c, true, &yes, &doubt);
	/* A change to version 5 can have found another place for it */
	if (c.state == ADVFS5_HDR_OK || c.state == ADVFS5_HDR_UNFINISHED)
		far_pos = ADVFS_R64(c.h.far_pos);
	if (far_pos != 0 && far_pos != last && far_pos < size) {
		copy_read(fd, far_pos, &c);
		kind_copy(&c, false, &yes, &doubt);
	}
	if (last != 0) {
		copy_read(fd, last, &c);
		kind_copy(&c, false, &yes, &doubt);
	}
	/* One of the two magic numbers is wrong */
	if (yes && magic == MSFS_MAGIC)
		return ADVFS5_KIND_UNSURE;
	return yes ? ADVFS5_KIND_YES : doubt ? ADVFS5_KIND_UNSURE :
	    ADVFS5_KIND_NO;
}

bool
advfs5_hdrs_any(int fd, uint64_t size, advfs5_copy_t *c)
{
	uint64_t pos;

	for (pos = 0; pos < size; pos += ADVFS5_HDR_UNIT) {
		copy_read(fd, pos, c);
		/* A file can hold an image, whose headers are for other
		 * places, also if it has another layout */
		if (c->state == ADVFS5_HDR_REV && ADVFS_R64(c->h.pos) != pos)
			continue;
		if (c->err != 0 || magic_lost(&c->h) ||
		    (c->state != ADVFS5_HDR_NONE &&
		    c->state != ADVFS5_HDR_POSITION))
			return true;
	}
	return false;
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

/* Only the place and the checksum of a copy are its own */
static bool
same_hdr(const advfs5_hdr_t *a, const advfs5_hdr_t *b)
{
	advfs5_hdr_t t = *a;

	t.pos = b->pos;
	t.crc32c = b->crc32c;
	return memcmp(&t, b, sizeof(t)) == 0;
}

bool
advfs5_hdrs_equal(const advfs5_hdrs_t *hs, int n)
{
	return hs->best >= 0 && good(&hs->copy[n]) && !hs->copy[n].other &&
	    same_hdr(&hs->copy[n].h, &hs->copy[hs->best].h);
}

bool
advfs5_hdrs_same(const advfs5_hdrs_t *hs)
{
	int i;

	for (i = 0; i < ADVFS5_COPIES; i++) {
		/* A volume can have no place for a far copy */
		if (i == ADVFS5_COPY_FAR && hs->copy[i].pos == 0)
			continue;
		if (!advfs5_hdrs_equal(hs, i))
			return false;
	}
	return true;
}

bool
advfs5_hdrs_clear(const advfs5_hdrs_t *hs)
{
	uint64_t gen;
	int i, nsame = 0;

	if (hs->best < 0)
		return false;
	gen = ADVFS_R64(hs->copy[hs->best].h.generation);
	for (i = 0; i < ADVFS5_COPIES; i++) {
		nsame += advfs5_hdrs_equal(hs, i);
		if (hs->copy[i].conflict &&
		    ADVFS_R64(hs->copy[i].h.generation) > gen)
			return false;
	}
	return nsame >= 2;
}

/* What a damaged header still says about its age, if it looks like ours */
static void
print_claim(const advfs5_copy_t *c, const advfs5_hdr_t *used, FILE *out)
{
	const uint64_t gen = ADVFS_R64(c->h.generation);

	if (ADVFS_R32(c->h.magic) != ADVFS_MAGIC_V5 || used == NULL ||
	    !same_fs(&c->h, used))
		return;
	fprintf(out, ", it says generation %" PRIu64 "%s", gen,
	    gen > ADVFS_R64(used->generation) ?
	    ", newer than the one that is used" : "");
}

void
advfs5_hdrs_print(const advfs5_hdrs_t *hs, FILE *out)
{
	static const char *const name[ADVFS5_COPIES] = {
		"header", "near copy", "far copy"
	};
	const advfs5_copy_t *c;
	uint64_t gen, used = 0, first = UINT64_MAX;
	int i, k;

	if (hs->best >= 0)
		used = ADVFS_R64(hs->copy[hs->best].h.generation);
	if (!hs->lost)
		first = ADVFS_R64(hs->copy[ADVFS5_COPY_MAIN].h.generation);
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
		else if (c->state != ADVFS5_HDR_OK) {
			fprintf(out, "%s", advfs5_hdr_strstate(c->state));
			print_claim(c, hs->best >= 0 ?
			    &hs->copy[hs->best].h : NULL, out);
			fprintf(out, "\n");
		} else if (c->other)
			fprintf(out, "of another file system\n");
		else
			fprintf(out, "generation %" PRIu64 "%s", gen,
			    i == hs->best ? gen > first ? ", used, of a change "
			    "that was interrupted" : ", used" : c->conflict ?
			    ", contradicts the one that is used" : gen < used ?
			    ", from before the last change" : "");
		for (k = 0; good(c) && !c->other && k < 2; k++) {
			if (!block_good(c, k))
				fprintf(out, ", its metadata%s: %s",
				    k == 0 ? "" : " (copy)",
				    c->meta[k].err != 0 ?
				    strerror(c->meta[k].err) :
				    advfs5_blk_strstate(c->meta[k].state));
		}
		if (good(c) && !c->other)
			fprintf(out, "\n");
	}
}

enum advfs5_access
advfs5_hdrs_access(const advfs5_hdr_t *h, bool replay)
{
	const enum advfs5_access a = advfs5_hdr_access(h, replay);

	return a == ADVFS5_READ_ONLY && (ADVFS_R64(h->ro_compat) &
	    ~(ADVFS5_RO_COMPAT_KNOWN | ADVFS5_RO_COMPAT_INDEX)) == 0 ?
	    ADVFS5_READ_WRITE : a;
}
