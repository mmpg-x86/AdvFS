/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_hdr.c -- the header of a volume, and a copy of it
 *
 * Input: marks, then the 512 bytes of the header, then changes for the copy. Most of
 * them give a field another number.
 */

#include "advfs/ods_endian.h"
#include "advfs5_crc.h"
#include "advfs5_hdr.h"
#include "fuzz.h"

#define RAW_CRC		0x01U	/* do not repair the checksum */
#define OTHER_POS	0x02U	/* it is found somewhere else */

/* [a, a + n) and [b, b + m) in bytes, all of them below 2^63 */
static bool
apart(uint64_t a, uint64_t n, uint64_t b, uint64_t m)
{
	return a + n <= b || b + m <= a;
}

static bool
is_size(uint64_t n)
{
	return n == 4096 || n == 16384 || n == 65536;
}

/* What the text says about a header, again, with nothing from the library. Only for one
 * with the right checksum. */
static enum advfs5_hdr_state
slow_check(const advfs5_hdr_t *h, uint64_t pos)
{
	static const uint8_t zero[16];
	uint64_t bs = ADVFS_R32(h->blk_size), cnt = ADVFS_R64(h->blk_cnt);
	uint64_t align = ADVFS_R32(h->align_size);
	uint64_t far = ADVFS_R64(h->far_pos), log = ADVFS_R64(h->log_blk);
	uint64_t log_len = ADVFS_R64(h->log_blk_cnt);
	uint64_t meta = ADVFS_R64(h->meta_blk), copy = ADVFS_R64(h->meta_copy);
	uint32_t vd = ADVFS_R16(h->vd_index), flags = ADVFS_R32(h->flags);

	if (ADVFS_R32(h->layout_rev) != ADVFS5_LAYOUT_REV)
		return ADVFS5_HDR_REV;
	if (ADVFS_R64(h->pos) != pos || (pos != 131072 && pos != 196608 &&
	    pos != far))
		return ADVFS5_HDR_POSITION;
	if (flags)
		return flags & ADVFS5_HDR_UPGRADING ? ADVFS5_HDR_UNFINISHED :
		    ADVFS5_HDR_FLAGS;
	if (!is_size(bs) || !is_size(align))
		return ADVFS5_HDR_BLK_SIZE;
	if (vd < 1 || vd > 255 || memcmp(h->meta_uuid, zero, 16) == 0 ||
	    h->member == 0)
		return ADVFS5_HDR_VOLUME;
	/* Something has to be behind the headers, and all of it has less than 2^63
	 * bytes */
	if (cnt >= (1ULL << 63) / bs || cnt * bs <= 262144)
		return ADVFS5_HDR_SIZE;
	if (vd == 1) {
		if (log >= cnt || log_len > cnt - log)
			return ADVFS5_HDR_LOG;
		log *= bs;
		log_len *= bs;
		if (log < 262144 || log_len < 3 * align || log % align ||
		    log_len % align)
			return ADVFS5_HDR_LOG;
	} else if (log || log_len) {
		return ADVFS5_HDR_LOG;
	}
	if (meta >= cnt || copy >= cnt || meta == copy ||
	    meta * bs < 262144 || copy * bs < 262144 ||
	    !apart(meta * bs, bs, log, log_len) ||
	    !apart(copy * bs, bs, log, log_len))
		return ADVFS5_HDR_META;
	if (far && (far % 65536 || far < 262144 || far >= cnt * bs ||
	    cnt * bs - far < 65536 || !apart(far, 65536, meta * bs, bs) ||
	    !apart(far, 65536, copy * bs, bs) ||
	    !apart(far, 65536, log, log_len)))
		return ADVFS5_HDR_FAR;
	return ADVFS_R16(h->hash_type) == 1 ? ADVFS5_HDR_OK : ADVFS5_HDR_HASH;
}

/* What has to come out for a header that may have a wrong checksum */
static void
check(const advfs5_hdr_t *h, uint64_t pos)
{
	enum advfs5_hdr_state state = advfs5_hdr_check(h, pos);

	FUZZ_CHECK(advfs5_hdr_strstate(state)[0] != '\0');
	if (ADVFS_R32(h->magic) != ADVFS_MAGIC_V5)
		FUZZ_CHECK(state == ADVFS5_HDR_NONE);
	else if (ADVFS_R32(h->crc32c) != advfs5_crc32c(h, 508))
		FUZZ_CHECK(state == ADVFS5_HDR_CRC);
	else
		FUZZ_CHECK(state == slow_check(h, pos));
}

/* The features that this code does not know */
static void
features(const advfs5_hdr_t *h)
{
	bool in = ADVFS_R64(h->incompat) & ~ADVFS5_INCOMPAT_KNOWN;
	bool log = ADVFS_R64(h->log_incompat) & ~ADVFS5_LOG_INCOMPAT_KNOWN;
	bool ro = ADVFS_R64(h->ro_compat) & ~ADVFS5_RO_COMPAT_KNOWN;

	FUZZ_CHECK(advfs5_hdr_access(h, false) == (in ? ADVFS5_REFUSE : ro ?
	    ADVFS5_READ_ONLY : ADVFS5_READ_WRITE));
	FUZZ_CHECK(advfs5_hdr_access(h, true) == (in || log ? ADVFS5_REFUSE :
	    ro ? ADVFS5_READ_ONLY : ADVFS5_READ_WRITE));
}

/* Which of two headers of the same place counts */
static enum advfs5_hdr_order
slow_compare(const advfs5_hdr_t *h, const advfs5_hdr_t *c)
{
	uint64_t a = ADVFS_R64(h->generation), b = ADVFS_R64(c->generation);

	if (memcmp(h->meta_uuid, c->meta_uuid, 16))
		return ADVFS5_HDR_OTHER;
	if (h->vd_index != c->vd_index || h->member != c->member)
		return ADVFS5_HDR_CONFLICT;
	if (a == b && memcmp((const uint8_t *)h + 24, (const uint8_t *)c + 24,
	    508 - 24) == 0)
		return ADVFS5_HDR_SAME;
	return b == a + 1 ? ADVFS5_HDR_NEWER : a == b + 1 ? ADVFS5_HDR_OLDER :
	    ADVFS5_HDR_CONFLICT;
}

static const struct fuzz_field field[] = {
	FUZZ_FIELD(advfs5_hdr_t, layout_rev),
	FUZZ_FIELD(advfs5_hdr_t, generation),
	FUZZ_FIELD(advfs5_hdr_t, pos),
	FUZZ_FIELD(advfs5_hdr_t, blk_cnt),
	FUZZ_FIELD(advfs5_hdr_t, blk_size),
	FUZZ_FIELD(advfs5_hdr_t, align_size),
	FUZZ_FIELD(advfs5_hdr_t, vd_index),
	FUZZ_FIELD(advfs5_hdr_t, flags),
	FUZZ_FIELD(advfs5_hdr_t, incompat),
	FUZZ_FIELD(advfs5_hdr_t, ro_compat),
	FUZZ_FIELD(advfs5_hdr_t, log_incompat),
	FUZZ_FIELD(advfs5_hdr_t, log_blk),
	FUZZ_FIELD(advfs5_hdr_t, log_blk_cnt),
	FUZZ_FIELD(advfs5_hdr_t, meta_blk),
	FUZZ_FIELD(advfs5_hdr_t, far_pos),
	FUZZ_FIELD(advfs5_hdr_t, hash_type),
	FUZZ_FIELD(advfs5_hdr_t, member),
	FUZZ_FIELD(advfs5_hdr_t, meta_copy),
};

static void
change(advfs5_hdr_t *h, struct fuzz_in *in)
{
	uint8_t what = fuzz_u8(in), n = fuzz_u8(in);
	/* Numbers that touch each other: another field, in blocks or in bytes */
	const struct fuzz_field *f = FUZZ_PICK(field, what & 0x3F),
	    *from = FUZZ_PICK(field, n);
	const uint32_t bs = ADVFS_R32(h->blk_size);
	uint64_t x = 0;

	switch (what >> 6) {
	case 0:
	case 1:
		fuzz_hit(in, h, f);
		return;
	case 2:
		memcpy(&x, (uint8_t *)h + from->off, from->len);
		x = ADVFS_R64(x);
		/* f is far_pos or has blocks */
		if (f->off == offsetof(advfs5_hdr_t, far_pos))
			x *= bs;
		else if (from->off == offsetof(advfs5_hdr_t, far_pos) && bs)
			x /= bs;
		x += (uint64_t)(int64_t)((int8_t)fuzz_u8(in) / 4);
		x = ADVFS_W64(x);
		memcpy((uint8_t *)h + f->off, &x, f->len);
		return;
	case 3:
		if (n < 8) {
			memset(h->meta_uuid, n / 7, 16);
		} else if (n < 128) {
			/* Another volume, which has no log */
			h->vd_index = ADVFS_W16((uint16_t)(fuzz_u8(in) +
			    n % 2));
			h->log_blk = h->log_blk_cnt = 0;
		} else {
			((uint8_t *)h)[fuzz_u16(in) % sizeof(*h)] = n;
		}
		return;
	}
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct fuzz_in in = { data, size };
	uint8_t marks = fuzz_u8(&in);
	enum advfs5_hdr_order order;
	uint32_t i;
	uint8_t *p;
	advfs5_hdr_t *h, *copy;
	uint64_t pos;

	if (in.n < sizeof(*h))
		return 0;
	h = (advfs5_hdr_t *)fuzz_alloc(sizeof(*h));
	copy = (advfs5_hdr_t *)fuzz_alloc(sizeof(*h));
	memcpy(h, in.p, sizeof(*h));
	in.p += sizeof(*h);
	in.n -= sizeof(*h);
	if (!(marks & RAW_CRC))
		advfs5_hdr_seal(h);
	pos = marks & OTHER_POS ? fuzz_num(&in) : ADVFS_R64(h->pos);

	check(h, pos);
	features(h);
	if (advfs5_hdr_check(h, pos) != ADVFS5_HDR_OK)
		goto out;
	FUZZ_CHECK(1U << advfs5_hdr_blk_bits(h) == ADVFS_R32(h->blk_size));

	memcpy(copy, h, sizeof(*h));
	copy->pos = ADVFS_W64((uint64_t)ADVFS5_HDR_NEAR_POS);
	advfs5_hdr_seal(copy);
	FUZZ_CHECK(advfs5_hdr_compare(h, copy) == ADVFS5_HDR_SAME);
	/* At least one byte is wrong, and one alone never has the same checksum */
	p = (uint8_t *)copy + fuzz_u16(&in) % sizeof(*h);
	*p ^= (uint8_t)(1 + fuzz_u8(&in) % 255);
	FUZZ_CHECK(advfs5_hdr_check(copy, ADVFS5_HDR_NEAR_POS) ==
	    (p < (uint8_t *)copy + 4 ? ADVFS5_HDR_NONE : ADVFS5_HDR_CRC));
	*p = ((uint8_t *)h)[p - (uint8_t *)copy];
	copy->pos = h->pos;
	for (i = 0; i < 12 && in.n; i++) {
		change(copy, &in);
		check(copy, pos);
		advfs5_hdr_seal(copy);
		check(copy, pos);
		check(copy, ADVFS_R64(copy->pos));
		features(copy);
		order = advfs5_hdr_compare(h, copy);
		FUZZ_CHECK(order == slow_compare(h, copy));
		FUZZ_CHECK(advfs5_hdr_compare(copy, h) ==
		    slow_compare(copy, h));
		/* A number that has wrapped is not the next one */
		if (order == ADVFS5_HDR_NEWER)
			FUZZ_KNOWN(ADVFS_R64(copy->generation) >
			    ADVFS_R64(h->generation));
		/* Most rules need one wrong number in a right header */
		if (advfs5_hdr_check(copy, pos) != ADVFS5_HDR_OK)
			memcpy(copy, h, sizeof(*h));
	}
out:
	free(h);
	free(copy);
	return 0;
}
