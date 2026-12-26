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
		/* Up to the end */
		if (op & 0x10 && first < n)
			len = n - first;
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
	/* The first run that is long enough, or the longest one */
	for (k = first; k < n; k++) {
		uint32_t run = 0;

		while (k + run < n && !bit(blk, k + run))
			run++;
		FUZZ_CHECK(run <= i || (i >= len && k > at));
		if (run >= len && run)
			FUZZ_CHECK(at <= k);
		k += run;
	}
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

/* Of blocks or of files, as the text says it */
struct use {
	uint64_t	use, hard, soft, until;
};

static void
get_use(const advfs5_quota_t *q, struct use *b, struct use *f)
{
	b->use = ADVFS_R64(q->blks);
	b->hard = ADVFS_R64(q->blks_hard);
	b->soft = ADVFS_R64(q->blks_soft);
	b->until = ADVFS_R64(q->blks_until);
	f->use = ADVFS_R64(q->files);
	f->hard = ADVFS_R64(q->files_hard);
	f->soft = ADVFS_R64(q->files_soft);
	f->until = ADVFS_R64(q->files_until);
}

/* The time to go below the soft limit starts when it is first passed */
static void
new_until(struct use *u, uint64_t now, uint64_t grace)
{
	if (u->soft == 0 || u->use <= u->soft)
		u->until = 0;
	else if (u->until == 0)
		u->until = now + grace;
}

static enum advfs5_quota_state
slow_charge(struct use *u, bool limits, int64_t more, uint64_t now,
    uint64_t grace)
{
	enum advfs5_quota_state state = ADVFS5_QUOTA_OK;
	const uint64_t sum = u->use + (uint64_t)more;

	/* Not below 0, and not above what a number can hold */
	if (more < 0 ? sum > u->use : sum < u->use) {
		state = ADVFS5_QUOTA_WRONG;
		u->use = more < 0 ? 0 : ~0ULL;
	} else {
		u->use = sum;
	}
	if (!limits)
		return state;
	new_until(u, now, grace);
	/* Giving something back always works, and a limit must not hide that the
	 * number is wrong */
	if (state == ADVFS5_QUOTA_OK && more > 0 && ((u->hard &&
	    u->use > u->hard) || (u->until && now >= u->until)))
		state = ADVFS5_QUOTA_OVER;
	return state;
}

static void
same_use(const advfs5_quota_t *q, const struct use *b, const struct use *f)
{
	struct use qb, qf;

	get_use(q, &qb, &qf);
	FUZZ_CHECK(memcmp(&qb, b, sizeof(qb)) == 0);
	FUZZ_CHECK(memcmp(&qf, f, sizeof(qf)) == 0);
}

/* A change up to a limit, to 0 or the largest number, or any */
static uint64_t
some(struct fuzz_in *in, const struct use *u, uint8_t how, bool less)
{
	const int8_t near = (int8_t)fuzz_u8(in) / 32;

	switch (how & 3) {
	case 0:
		return (less ? u->use : ~u->use) + (uint64_t)(int64_t)near;
	case 1:
		return u->hard - u->use + (uint64_t)(int64_t)near;
	case 2:
		return u->soft - u->use + (uint64_t)(int64_t)near;
	}
	return fuzz_num(in);
}

static void
quota(struct fuzz_in *in)
{
	struct advfs5_quota_grace grace;
	uint64_t w[sizeof(advfs5_quota_t) / 8], now;
	advfs5_quota_t q, zero;
	struct use b, f;
	uint32_t i;
	uint8_t id;

	for (i = 0; i < sizeof(w) / sizeof(w[0]); i++)
		w[i] = ADVFS_W64(fuzz_num(in));
	memcpy(&q, w, sizeof(q));
	get_use(&q, &b, &f);
	zero = q;
	grace = advfs5_quota_get_grace(&zero);
	FUZZ_CHECK(grace.blks == (b.until ? b.until : 7 * 86400));
	FUZZ_CHECK(grace.files == (f.until ? f.until : 7 * 86400));
	for (i = 0; i < 8 && in->n; i++) {
		uint64_t blks, files;
		enum advfs5_quota_state state, sb, sf, want;

		id = fuzz_u8(in);
		blks = some(in, &b, id >> 3, id & 2);
		files = some(in, &f, id >> 5, id & 4);
		/* Something is given back too */
		blks = id & 2 ? -blks : blks;
		files = id & 4 ? -files : files;
		id &= 1;
		now = fuzz_u8(in) & 1 ? fuzz_num(in) :
		    b.until - 1 + fuzz_u8(in) % 3;
		if (fuzz_u8(in) & 1) {
			advfs5_quota_new_limits(&q, now, &grace);
			new_until(&b, now, grace.blks);
			new_until(&f, now, grace.files);
			same_use(&q, &b, &f);
		}
		state = advfs5_quota_charge(&q, id, (int64_t)blks,
		    (int64_t)files, now, &grace);
		sb = slow_charge(&b, id, (int64_t)blks, now, grace.blks);
		sf = slow_charge(&f, id, (int64_t)files, now, grace.files);
		same_use(&q, &b, &f);
		want = sb == ADVFS5_QUOTA_WRONG || sf == ADVFS5_QUOTA_WRONG ?
		    ADVFS5_QUOTA_WRONG : sb != ADVFS5_QUOTA_OK ? sb : sf;
		FUZZ_CHECK(state == want);
	}
	/* The grace times of id 0 are where others have their until */
	id = fuzz_u8(in) & 1;
	advfs5_quota_clear(&q, id);
	b.use = f.use = 0;
	if (id)
		b.until = f.until = 0;
	same_use(&q, &b, &f);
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
