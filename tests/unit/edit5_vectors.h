/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * edit5_vectors.h -- changes of bitmaps, folders and cells of version 5,
 * against simple models of them
 *
 * For test_edit5 and for the KUnit tests of the module. A history is a number.
 */

#ifndef _EDIT5_VECTORS_H
#define _EDIT5_VECTORS_H

#include "advfs/advfs_compat.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"
#include "advfs5_folder.h"
#include "advfs5_space.h"

#define EDIT5_SIZE	4096U
#define EDIT5_BITS	((EDIT5_SIZE - 128U) * 8)
#define EDIT5_NAMES	60U
#define EDIT5_RECS	16U

struct edit5_test {
	uint64_t	blk[EDIT5_SIZE / 8];
	uint64_t	rnd;
	uint32_t	line;			/* of the first failure */
	uint8_t		bits[EDIT5_BITS];	/* models */
	struct {
		uint64_t	file;		/* 0 if it is not there */
		uint32_t	reuse, type;
		uint8_t		len, name[255];
	} names[EDIT5_NAMES];
	struct {
		uint32_t	type, len;
		uint8_t		data[ADVFS5_CELL_ROOM];
	} recs[EDIT5_RECS];
	uint32_t	nr_recs;
	advfs5_cell_t	cell;
};

#define EDIT5_CHECK(t, x)						\
	do {								\
		if (!(x) && !(t)->line)					\
			(t)->line = __LINE__;				\
	} while (0)

static uint32_t
edit5_rnd(struct edit5_test *t, uint32_t n)
{
	t->rnd ^= t->rnd << 13;
	t->rnd ^= t->rnd >> 7;
	t->rnd ^= t->rnd << 17;
	return (uint32_t)(t->rnd >> 33) % n;
}

static void
edit5_start(struct edit5_test *t, uint32_t seed)
{
	memset(t, 0, sizeof(*t));
	t->rnd = seed * 0x9E3779B97F4A7C15ULL + 1;
}

/* ------------------------------------------------------------------ */
/* Bits                                                               */
/* ------------------------------------------------------------------ */

/* Everything that can be asked, from one bit on */
static void
edit5_bits_compare(struct edit5_test *t, uint32_t from, uint32_t want)
{
	uint32_t free = 0, longest = 0, head = 0, tail = 0, runs = 0, run = 0;
	uint32_t i, next[2] = { EDIT5_BITS, EDIT5_BITS }, best = 0, at = 0;
	uint32_t first = 0, len;
	advfs5_area_t a;

	for (i = EDIT5_BITS; i-- > from;)
		next[t->bits[i]] = i;
	EDIT5_CHECK(t, advfs5_bits_next(t->blk, EDIT5_SIZE, from, false) ==
	    next[0]);
	EDIT5_CHECK(t, advfs5_bits_next(t->blk, EDIT5_SIZE, from, true) ==
	    next[1]);

	/* The first run of this length, or the first of the longest ones */
	for (i = from, run = 0; i < EDIT5_BITS; i++) {
		run = t->bits[i] ? 0 : run + 1;
		if (run > best && best < want) {
			best = run;
			at = i + 1 - run;
		} else if (run > best && i + 1 - run == at) {
			best = run;
		}
	}
	len = advfs5_bits_find(t->blk, EDIT5_SIZE, from, want, &first);
	EDIT5_CHECK(t, len == best && (!len || first == at));

	for (i = 0, run = 0; i < EDIT5_BITS; i++) {
		run = t->bits[i] ? 0 : run + 1;
		free += !t->bits[i];
		runs += run == 1;
		longest = run > longest ? run : longest;
		if (run == i + 1)
			head = run;
	}
	tail = run;
	a.flags = ADVFS_W32(7);
	advfs5_area_count(t->blk, EDIT5_SIZE, &a);
	EDIT5_CHECK(t, ADVFS_R32(a.free) == free &&
	    ADVFS_R32(a.longest) == longest && ADVFS_R32(a.head) == head &&
	    ADVFS_R32(a.tail) == tail && ADVFS_R32(a.runs) == runs &&
	    ADVFS_R32(a.flags) == 7);
}

static uint32_t
edit5_bits(struct edit5_test *t, uint32_t seed, uint32_t changes)
{
	uint32_t i, k, first, len;
	bool set, may;

	edit5_start(t, seed);
	for (i = 0; i < changes && !t->line; i++) {
		first = edit5_rnd(t, 4) ? edit5_rnd(t, EDIT5_BITS) :
		    edit5_rnd(t, 200);
		len = edit5_rnd(t, edit5_rnd(t, 3) ? 70 : EDIT5_BITS / 2);
		if (edit5_rnd(t, 20) == 0)
			first = EDIT5_BITS - len;	/* up to the end */
		set = edit5_rnd(t, 2);
		may = len && first + len <= EDIT5_BITS;
		for (k = first; may && k < first + len; k++)
			may = t->bits[k] != set;
		EDIT5_CHECK(t, advfs5_bits_change(t->blk, EDIT5_SIZE, first,
		    len, set) == may);
		for (k = first; may && k < first + len; k++)
			t->bits[k] = set;
		edit5_bits_compare(t, edit5_rnd(t, EDIT5_BITS),
		    1 + edit5_rnd(t, edit5_rnd(t, 2) ? 200 : 9));
	}
	/* Nothing before the bits has changed */
	for (i = 0; i < 128 / 8; i++)
		EDIT5_CHECK(t, t->blk[i] == 0);
	return t->line;
}

/* ------------------------------------------------------------------ */
/* Names                                                              */
/* ------------------------------------------------------------------ */

static void
edit5_folder_compare(struct edit5_test *t, bool first)
{
	uint32_t at = 0, n = 0, want = 0, i;
	const advfs5_dirent_t *e = NULL;

	EDIT5_CHECK(t, advfs5_folder_check(t->blk, EDIT5_SIZE, &at) ==
	    ADVFS5_FOLDER_OK);
	while ((e = advfs5_dirent_next(t->blk, EDIT5_SIZE, e)) != NULL)
		n += e->file != 0;
	for (i = 0; i < EDIT5_NAMES; i++) {
		e = advfs5_folder_find(t->blk, EDIT5_SIZE, t->names[i].name,
		    t->names[i].len);
		EDIT5_CHECK(t, !e == !t->names[i].file);
		if (!e)
			continue;
		want++;
		EDIT5_CHECK(t, ADVFS_R64(e->file) == t->names[i].file &&
		    ADVFS_R32(e->reuse) == t->names[i].reuse &&
		    e->type == t->names[i].type);
	}
	EDIT5_CHECK(t, n == want + (first ? 2 : 0));
	EDIT5_CHECK(t, advfs5_folder_empty(t->blk, EDIT5_SIZE) == !want);
}

/* The longest free entry that the block has, by its header */
static uint32_t
edit5_largest(const struct edit5_test *t)
{
	return ADVFS_R16(((const advfs5_folder_t *)(const void *)
	    ((const advfs5_blk_t *)(const void *)t->blk + 1))->largest);
}

static uint32_t
edit5_folder(struct edit5_test *t, uint32_t seed, uint32_t changes)
{
	static const uint8_t uuid[16] = { 5 };
	struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_FOLDER,
		.fileset = 1, .file = 20, .reuse = 3 };
	bool first = seed % 2, fits;
	uint32_t i, k, largest;
	advfs5_dirent_t *e;

	edit5_start(t, seed);
	owner.pos = first ? 0 : 7;
	advfs5_blk_init(t->blk, EDIT5_SIZE, uuid, advfs5_addr(1, 99), &owner);
	advfs5_folder_init(t->blk, EDIT5_SIZE, first ? 2 : 0, 0);
	/* A free entry can have anything behind its first 16 bytes */
	k = EDIT5_SIZE - edit5_largest(t) + 16;
	memset((uint8_t *)t->blk + k, 0xEE, EDIT5_SIZE - k);
	for (i = 0; i < EDIT5_NAMES; i++) {
		t->names[i].len = (uint8_t)(3 + edit5_rnd(t,
		    edit5_rnd(t, 3) ? 20 : 253));
		for (k = 0; k < t->names[i].len; k++)
			t->names[i].name[k] = (uint8_t)('a' + edit5_rnd(t, 26));
		t->names[i].name[0] = (uint8_t)('0' + i);
	}
	for (i = 0; i < changes && !t->line; i++) {
		k = edit5_rnd(t, EDIT5_NAMES);
		e = advfs5_folder_find(t->blk, EDIT5_SIZE, t->names[k].name,
		    t->names[k].len);
		EDIT5_CHECK(t, !e == !t->names[k].file);
		if (e && edit5_rnd(t, 4)) {
			advfs5_folder_remove(t->blk, EDIT5_SIZE, e);
			t->names[k].file = 0;
		} else {
			t->names[k].reuse = edit5_rnd(t, 1000);
			t->names[k].type = edit5_rnd(t, 2) ? ADVFS5_FT_REG :
			    ADVFS5_FT_DIR;
			largest = edit5_largest(t);
			fits = largest >= advfs5_dirent_len(t->names[k].len);
			if (e) {
				t->names[k].file = 16 + edit5_rnd(t, 1000);
				advfs5_folder_replace(e, t->names[k].file,
				    t->names[k].reuse, t->names[k].type);
			} else if (advfs5_folder_add(t->blk, EDIT5_SIZE,
			    t->names[k].name, t->names[k].len, 16 + k,
			    t->names[k].reuse, t->names[k].type)) {
				EDIT5_CHECK(t, fits);
				t->names[k].file = 16 + k;
			} else {
				EDIT5_CHECK(t, !fits);
			}
		}
		edit5_folder_compare(t, first);
	}
	if (t->line)
		return t->line;
	/* When all are gone, the block has one free entry again */
	largest = 0;
	for (i = 0; i < EDIT5_NAMES; i++)
		if (t->names[i].file)
			advfs5_folder_remove(t->blk, EDIT5_SIZE,
			    advfs5_folder_find(t->blk, EDIT5_SIZE,
			    t->names[i].name, t->names[i].len));
	EDIT5_CHECK(t, advfs5_folder_empty(t->blk, EDIT5_SIZE) &&
	    edit5_largest(t) == EDIT5_SIZE - 128 - 16 - (first ? 48 : 0));
	return t->line;
}

/* ------------------------------------------------------------------ */
/* Records                                                            */
/* ------------------------------------------------------------------ */

static const advfs5_cellrec_t *
edit5_rec(const struct edit5_test *t, uint32_t n)
{
	const advfs5_cellrec_t *r = advfs5_cellrec_next(&t->cell, NULL);

	while (r && n--)
		r = advfs5_cellrec_next(&t->cell, r);
	return r;
}

static void
edit5_cell_compare(struct edit5_test *t)
{
	uint32_t i, k, used = 0, pad;

	for (i = 0; i < t->nr_recs && !t->line; i++) {
		const advfs5_cellrec_t *r = edit5_rec(t, i);
		const uint8_t *data = (const uint8_t *)(r + 1);
		uint32_t len = t->recs[i].len;

		EDIT5_CHECK(t, r && ADVFS_R16(r->type) == t->recs[i].type &&
		    ADVFS_R16(r->len) == len + 8);
		if (t->line)
			return;
		EDIT5_CHECK(t, memcmp(data, t->recs[i].data, len) == 0);
		pad = (8 - len % 8) % 8;
		for (k = 0; k < pad; k++)
			EDIT5_CHECK(t, data[len + k] == 0);
		used += 8 + len + pad;
	}
	EDIT5_CHECK(t, edit5_rec(t, t->nr_recs) == NULL);
	EDIT5_CHECK(t, ADVFS_R16(t->cell.used) == used);
	for (k = used; k < ADVFS5_CELL_ROOM; k++)
		EDIT5_CHECK(t, t->cell.recs[k] == 0);
}

/* Bytes that all records but one use */
static uint32_t
edit5_others(const struct edit5_test *t, uint32_t but)
{
	uint32_t i, sum = 0;

	for (i = 0; i < t->nr_recs; i++)
		if (i != but)
			sum += 8 + (t->recs[i].len + 7) / 8 * 8;
	return sum;
}

static uint32_t
edit5_cell(struct edit5_test *t, uint32_t seed, uint32_t changes)
{
	const struct advfs5_cell_owner owner = { 1, 20, 3, 1 };
	uint32_t i, k, n, len, type;
	uint8_t *data;
	bool fits;

	edit5_start(t, seed);
	memset(&t->cell, 0xEE, sizeof(t->cell));
	advfs5_cell_init(&t->cell, &owner);
	EDIT5_CHECK(t, advfs5_cell_check(&t->cell, EDIT5_SIZE, &owner, &k) ==
	    ADVFS5_CELL_OK);
	for (i = 0; i < changes && !t->line; i++) {
		n = edit5_rnd(t, t->nr_recs + 1);
		len = edit5_rnd(t, edit5_rnd(t, 3) ? 60 : 500);
		data = NULL;
		if (n == t->nr_recs) {
			fits = edit5_others(t, n) + 8 + (len + 7) / 8 * 8 <=
			    ADVFS5_CELL_ROOM;
			/* More would only be tiny ones */
			if (n == EDIT5_RECS)
				continue;
			if (fits)
				EDIT5_CHECK(t, advfs5_cell_room(&t->cell) >=
				    len);
			type = 100 + edit5_rnd(t, 5);
			/* Behind the last one, or behind any */
			k = edit5_rnd(t, n + 1);
			if (edit5_rnd(t, 2) || k == n) {
				data = advfs5_cellrec_add(&t->cell, type, len);
			} else {
				data = advfs5_cellrec_add_behind(&t->cell,
				    edit5_rec(t, k), type, len);
				for (n = k + 1, k = t->nr_recs; data && k > n;
				    k--)
					t->recs[k] = t->recs[k - 1];
			}
			EDIT5_CHECK(t, (data != NULL) == fits);
			if (data) {
				t->recs[n].type = type;
				memset(t->recs[n].data, 0,
				    sizeof(t->recs[n].data));
				t->recs[n].len = len;
				t->nr_recs++;
			}
		} else if (edit5_rnd(t, 3) == 0) {
			advfs5_cellrec_remove(&t->cell, edit5_rec(t, n));
			t->nr_recs--;
			for (k = n; k < t->nr_recs; k++)
				t->recs[k] = t->recs[k + 1];
		} else {
			fits = edit5_others(t, n) + 8 + (len + 7) / 8 * 8 <=
			    ADVFS5_CELL_ROOM;
			EDIT5_CHECK(t, advfs5_cellrec_resize(&t->cell,
			    edit5_rec(t, n), len) == fits);
			if (fits) {
				for (k = len; k < t->recs[n].len; k++)
					t->recs[n].data[k] = 0;
				t->recs[n].len = len;
				data = t->cell.recs + ((const uint8_t *)
				    edit5_rec(t, n) - t->cell.recs) + 8;
			}
		}
		edit5_cell_compare(t);
		/* Other contents, for the next time */
		for (k = 0; data && !t->line && k < len; k++)
			data[k] = t->recs[n].data[k] =
			    (uint8_t)(1 + edit5_rnd(t, 255));
	}
	return t->line;
}

#endif /* _EDIT5_VECTORS_H */
