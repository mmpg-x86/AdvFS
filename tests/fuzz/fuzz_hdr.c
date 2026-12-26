/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_hdr.c -- the header of a volume, and a copy of it
 *
 * Input: marks, then the 512 bytes of the header, then changes for the copy.
 */

#include "advfs/ods_endian.h"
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

/* What the text says about a header, again, with nothing from the library */
static void
rules(const advfs5_hdr_t *h, uint64_t pos)
{
	uint64_t bs = ADVFS_R32(h->blk_size), cnt = ADVFS_R64(h->blk_cnt);
	uint64_t align = ADVFS_R32(h->align_size);
	uint64_t bytes = cnt * bs, far = ADVFS_R64(h->far_pos);
	uint64_t log = ADVFS_R64(h->log_blk) * bs;
	uint64_t log_len = ADVFS_R64(h->log_blk_cnt) * bs;
	uint64_t meta = ADVFS_R64(h->meta_blk), copy = ADVFS_R64(h->meta_copy);

	FUZZ_CHECK(ADVFS_R64(h->pos) == pos);
	FUZZ_CHECK(bs == 4096 || bs == 16384 || bs == 65536);
	FUZZ_CHECK(align == 4096 || align == 16384 || align == 65536);
	FUZZ_CHECK(cnt != 0 && cnt <= (1ULL << 63) / bs);
	FUZZ_CHECK(ADVFS_R16(h->vd_index) >= 1 && ADVFS_R16(h->vd_index) <= 255);
	FUZZ_CHECK(meta < cnt && copy < cnt && meta != copy);
	FUZZ_CHECK(meta * bs >= 262144 && copy * bs >= 262144);
	if (ADVFS_R16(h->vd_index) == 1) {
		FUZZ_CHECK(ADVFS_R64(h->log_blk) < cnt &&
		    ADVFS_R64(h->log_blk_cnt) <= cnt - ADVFS_R64(h->log_blk));
		FUZZ_CHECK(log >= 262144 && log_len >= 3 * align);
		FUZZ_CHECK(log % align == 0 && log_len % align == 0);
		FUZZ_CHECK(apart(meta * bs, bs, log, log_len));
		FUZZ_CHECK(apart(copy * bs, bs, log, log_len));
	} else {
		FUZZ_CHECK(log == 0 && log_len == 0);
	}
	if (far) {
		FUZZ_CHECK(far % 65536 == 0 && far >= 262144 && far < bytes &&
		    bytes - far >= 65536);
		FUZZ_CHECK(apart(far, 65536, meta * bs, bs));
		FUZZ_CHECK(apart(far, 65536, copy * bs, bs));
		if (log_len)
			FUZZ_CHECK(apart(far, 65536, log, log_len));
	}
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct fuzz_in in = { data, size };
	uint8_t marks = fuzz_u8(&in);
	enum advfs5_hdr_order order, back;
	enum advfs5_hdr_state state;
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

	state = advfs5_hdr_check(h, pos);
	FUZZ_CHECK(advfs5_hdr_strstate(state)[0] != '\0');
	(void)advfs5_hdr_access(h, false);
	(void)advfs5_hdr_access(h, true);
	if (state != ADVFS5_HDR_OK)
		goto out;
	rules(h, pos);
	FUZZ_CHECK(1U << advfs5_hdr_blk_bits(h) == ADVFS_R32(h->blk_size));

	memcpy(copy, h, sizeof(*h));
	copy->pos = ADVFS_W64((uint64_t)ADVFS5_HDR_NEAR_POS);
	FUZZ_CHECK(advfs5_hdr_compare(h, copy) == ADVFS5_HDR_SAME);
	while (in.n)
		((uint8_t *)copy)[fuzz_u16(&in) % sizeof(*h)] = fuzz_u8(&in);
	advfs5_hdr_seal(copy);
	if (advfs5_hdr_check(copy, ADVFS_R64(copy->pos)) != ADVFS5_HDR_OK)
		goto out;
	order = advfs5_hdr_compare(h, copy);
	back = advfs5_hdr_compare(copy, h);
	FUZZ_CHECK((order == ADVFS5_HDR_NEWER) == (back == ADVFS5_HDR_OLDER));
	FUZZ_CHECK((order == ADVFS5_HDR_OLDER) == (back == ADVFS5_HDR_NEWER));
	FUZZ_CHECK((order == ADVFS5_HDR_SAME) == (back == ADVFS5_HDR_SAME));
	/* A number that has wrapped is not the next one */
	if (order == ADVFS5_HDR_NEWER)
		FUZZ_KNOWN(ADVFS_R64(copy->generation) >
		    ADVFS_R64(h->generation));
out:
	free(h);
	free(copy);
	return 0;
}
