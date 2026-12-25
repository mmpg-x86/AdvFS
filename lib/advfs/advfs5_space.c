/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_space.c -- blocks of the free space bitmap of version 5
 */

#include "advfs/advfs_compat.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_space.h"

#define WORD	64U

static uint64_t *
words(void *blk)
{
	return (uint64_t *)(void *)((uint8_t *)blk + sizeof(advfs5_blk_t));
}

static uint64_t
word(const void *blk, uint32_t i)
{
	const uint64_t *w = (const uint64_t *)(const void *)
	    ((const uint8_t *)blk + sizeof(advfs5_blk_t));

	return ADVFS_R64(w[i]);
}

/* The lowest bit of a number that is not 0 */
static uint32_t
lowest(uint64_t w)
{
	uint32_t n = 0, step;

	for (step = WORD / 2; step; step /= 2) {
		if (!(w & ((1ULL << step) - 1))) {
			w >>= step;
			n += step;
		}
	}
	return n;
}

uint32_t
advfs5_bits_next(const void *blk, uint32_t blk_size, uint32_t from, bool set)
{
	uint32_t n = advfs5_group_blks(blk_size), i = from / WORD;
	uint64_t skip = ~0ULL << (from % WORD), w;

	for (; i < n / WORD; i++, skip = ~0ULL) {
		w = word(blk, i);
		w = (set ? w : ~w) & skip;
		if (w)
			return i * WORD + lowest(w);
	}
	return n;
}

uint32_t
advfs5_bits_find(const void *blk, uint32_t blk_size, uint32_t from,
    uint32_t want, uint32_t *first)
{
	uint32_t n = advfs5_group_blks(blk_size), longest = 0, end;

	for (; from < n; from = end) {
		from = advfs5_bits_next(blk, blk_size, from, false);
		if (from == n)
			break;
		end = advfs5_bits_next(blk, blk_size, from, true);
		if (end - from > longest) {
			longest = end - from;
			*first = from;
			if (longest >= want)
				break;
		}
	}
	return longest;
}

bool
advfs5_bits_change(void *blk, uint32_t blk_size, uint32_t first, uint32_t len,
    bool set)
{
	uint32_t n = advfs5_group_blks(blk_size), i, part;
	uint64_t *w = words(blk), mask;

	if (first >= n || len == 0 || len > n - first ||
	    advfs5_bits_next(blk, blk_size, first, set) < first + len)
		return false;
	for (; len; first += part, len -= part) {
		i = first % WORD;
		part = WORD - i < len ? WORD - i : len;
		mask = (~0ULL >> (WORD - part)) << i;
		i = first / WORD;
		w[i] = ADVFS_W64(set ? word(blk, i) | mask :
		    word(blk, i) & ~mask);
	}
	return true;
}

static uint32_t
ones(uint64_t w)
{
	w -= w >> 1 & 0x5555555555555555ULL;
	w = (w & 0x3333333333333333ULL) + (w >> 2 & 0x3333333333333333ULL);
	w = (w + (w >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
	return (uint32_t)(w * 0x0101010101010101ULL >> 56);
}

/* Are there so many ones side by side? len is from 1 to 64. */
static bool
has_run(uint64_t w, uint32_t len)
{
	uint32_t part;

	for (; w && len > 1; len -= part) {
		part = len / 2;
		w &= w >> part;
	}
	return w != 0;
}

/* Every change of the bitmap comes here, and the free blocks can be in thousands
 * of runs. So this does not go from one run to the next. */
void
advfs5_area_count(const void *blk, uint32_t blk_size, advfs5_area_t *a)
{
	uint32_t n = advfs5_group_blks(blk_size), i, at;
	uint32_t free = 0, longest = 0, runs = 0;
	uint32_t run = 0;	/* free blocks before this word */
	uint64_t w, before = 0;

	for (i = 0; i < n / WORD; i++) {
		w = ~word(blk, i);
		if (!w) {
			if (run > longest)
				longest = run;
			run = 0;
			before = 0;
			continue;
		}
		runs += ones(w & ~(w << 1 | before >> (WORD - 1)));
		before = w;
		free += ones(w);
		if (!~w) {
			run += WORD;
			continue;
		}
		run += lowest(~w);
		if (run > longest)
			longest = run;
		/* This grows no more than 64 times */
		while (longest < WORD && has_run(w, longest + 1))
			longest++;
		/* Those at the end can go on in the next word */
		for (run = 0, at = WORD / 2; at; at /= 2) {
			if (!~(w | ~0ULL >> at)) {
				run += at;
				w <<= at;
			}
		}
	}
	a->free = ADVFS_W32(free);
	a->longest = ADVFS_W32(run > longest ? run : longest);
	a->head = ADVFS_W32(advfs5_bits_next(blk, blk_size, 0, true));
	a->tail = ADVFS_W32(run);
	a->runs = ADVFS_W32(runs);
}
