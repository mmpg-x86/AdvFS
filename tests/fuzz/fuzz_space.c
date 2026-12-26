/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_space.c -- a block of the free space bitmap, and an entry with a quota
 *
 * Input: marks, changes of runs of bits, then numbers for the quota.
 */

#include "advfs/ods_endian.h"
#include "advfs5_quota.h"
#include "advfs5_space.h"
#include "fuzz.h"

static bool
bit(const uint8_t *blk, uint32_t i)
{
	return blk[sizeof(advfs5_blk_t) + i / 8] >> i % 8 & 1;
}

/* One bit after the other */
static void
slow_count(const uint8_t *blk, uint32_t n, advfs5_area_t *a)
{
	uint32_t i, run = 0, free = 0, longest = 0, runs = 0, head = 0;

	for (i = 0; i < n; i++) {
		if (bit(blk, i)) {
			run = 0;
			continue;
		}
		free++;
		runs += run++ == 0;
		if (run > longest)
			longest = run;
		if (run == i + 1)
			head = run;
	}
	a->free = ADVFS_W32(free);
	a->longest = ADVFS_W32(longest);
	a->head = ADVFS_W32(head);
	a->tail = ADVFS_W32(run);
	a->runs = ADVFS_W32(runs);
	a->flags = 0;
}

static void
bits(struct fuzz_in *in, uint32_t bs)
{
	const uint32_t n = advfs5_group_blks(bs);
	uint8_t *blk = fuzz_alloc(bs), *old = fuzz_alloc(bs);
	uint32_t i, k, first, len, at;
	advfs5_area_t a, b;

	memset(blk, fuzz_u8(in) & 1 ? 0xFF : 0, bs);
	for (i = 0; i < 40 && in->n > 40; i++) {
		uint8_t op = fuzz_u8(in);
		bool set = op & 1, same = true;

		first = (uint32_t)fuzz_num(in);
		len = op & 2 ? fuzz_u8(in) : (uint32_t)fuzz_num(in);
		if (op & 4)
			first %= n;
		memcpy(old, blk, bs);
		if (op & 8) {
			/* Any bytes, for more runs than changes can make */
			at = first % (n / 8);
			for (k = 0; k < 16 && at + k < n / 8; k++)
				blk[sizeof(advfs5_blk_t) + at + k] =
				    fuzz_u8(in);
			continue;
		}
		for (k = 0; first < n && k < len && k < n - first && same; k++)
			same = bit(blk, first + k) != set;
		same = same && len && first < n && len <= n - first;
		FUZZ_CHECK(advfs5_bits_change(blk, bs, first, len, set) == same);
		if (!same) {
			FUZZ_CHECK(memcmp(old, blk, bs) == 0);
			continue;
		}
		for (k = 0; k < len; k++)
			FUZZ_CHECK(bit(blk, first + k) == set);
		FUZZ_CHECK(!first || bit(blk, first - 1) ==
		    bit(old, first - 1));
		FUZZ_CHECK(first + len == n || bit(blk, first + len) ==
		    bit(old, first + len));
	}
	memset(&a, 0, sizeof(a));
	advfs5_area_count(blk, bs, &a);
	slow_count(blk, n, &b);
	FUZZ_CHECK(memcmp(&a, &b, sizeof(a)) == 0);

	first = fuzz_u16(in) % (n + 1);
	len = fuzz_u16(in);
	i = advfs5_bits_find(blk, bs, first, len, &at);
	if (i) {
		FUZZ_CHECK(at >= first && at < n && i <= n - at);
		for (k = 0; k < i; k++)
			FUZZ_CHECK(!bit(blk, at + k));
		FUZZ_CHECK(at + i == n || bit(blk, at + i));
	} else {
		FUZZ_CHECK(advfs5_bits_next(blk, bs, first, false) == n);
	}
	free(blk);
	free(old);
}

static void
quota(struct fuzz_in *in)
{
	struct advfs5_quota_grace grace;
	uint64_t w[sizeof(advfs5_quota_t) / 8], now;
	advfs5_quota_t q, zero;
	uint32_t i, id;

	for (i = 0; i < sizeof(w) / sizeof(w[0]); i++)
		w[i] = ADVFS_W64(fuzz_num(in));
	memcpy(&q, w, sizeof(q));
	zero = q;
	grace = advfs5_quota_get_grace(&zero);
	FUZZ_CHECK(grace.blks && grace.files);
	for (i = 0; i < 8 && in->n; i++) {
		int64_t blks = (int64_t)fuzz_num(in);
		int64_t files = (int64_t)fuzz_num(in);
		const uint64_t before = ADVFS_R64(q.blks);
		enum advfs5_quota_state state;

		id = fuzz_u8(in) & 1;
		now = fuzz_num(in);
		if (fuzz_u8(in) & 1)
			advfs5_quota_new_limits(&q, now, &grace);
		state = advfs5_quota_charge(&q, id, blks, files, now, &grace);
		/* A limit must not hide that the number is wrong */
		if (state == ADVFS5_QUOTA_OK)
			FUZZ_CHECK(ADVFS_R64(q.blks) == before +
			    (uint64_t)blks);
		else if (state == ADVFS5_QUOTA_OVER)
			FUZZ_KNOWN(ADVFS_R64(q.blks) == before +
			    (uint64_t)blks);
		if (id == 0)
			FUZZ_CHECK(state != ADVFS5_QUOTA_OVER);
	}
	advfs5_quota_clear(&q, 1);
	FUZZ_CHECK(q.blks == 0 && q.files == 0);
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct fuzz_in in = { data, size };
	uint8_t marks = fuzz_u8(&in);

	if (marks & 8)
		quota(&in);
	else
		bits(&in, fuzz_blk_size(marks));
	return 0;
}
