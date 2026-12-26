/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_cell.c -- a cell with its records, and changes of it
 *
 * Input: marks, the 496 bytes of the cell, then changes.
 */

#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"
#include "fuzz.h"

#define NO_OWNER	0x08U

static uint32_t
round8(uint32_t n)
{
	return (n + 7) & ~7U;
}

static void
list_rules(const advfs5_extent_t *e, uint32_t len, uint32_t bs)
{
	uint32_t i, n = len / (uint32_t)sizeof(*e);

	FUZZ_CHECK(n >= 2 && len % sizeof(*e) == 0 && e[0].off == 0 &&
	    e[n - 1].at == 0);
	for (i = 0; i + 1 < n; i++) {
		uint64_t off = ADVFS_R64(e[i].off), at = ADVFS_R64(e[i].at);
		uint64_t end = ADVFS_R64(e[i + 1].off), blk = at << 12 >> 12;

		FUZZ_CHECK(off < end && end <= (1ULL << 63) / bs);
		FUZZ_CHECK(at >> 62 == 0);
		if (at & ADVFS5_EXT_HOLE) {
			FUZZ_CHECK(at == ADVFS5_EXT_HOLE);
			continue;
		}
		FUZZ_CHECK((at >> 52 & 0xFF) != 0);
		FUZZ_CHECK(blk >= ADVFS5_RESERVED / bs &&
		    blk + (end - off) <= 1ULL << 52);
	}
}

/* The records of a cell that is right */
static uint32_t
walk(const advfs5_cell_t *c, uint32_t bs, bool right)
{
	const uint8_t *start = c->recs, *next = start;
	const advfs5_cellrec_t *r = NULL;
	uint32_t n = 0;

	while ((r = advfs5_cellrec_next(c, r)) != NULL) {
		uint32_t type = ADVFS_R16(r->type), len = ADVFS_R16(r->len);
		const void *p = r + 1;

		FUZZ_CHECK((const uint8_t *)r == next && len >= sizeof(*r));
		next += round8(len);
		FUZZ_CHECK(next <= start + ADVFS_R16(c->used));
		n++;
		if (!right || !advfs5_cellrec_known(r))
			continue;
		if (type == ADVFS5_CR_EXTENTS)
			list_rules(p, len - (uint32_t)sizeof(*r), bs);
	}
	FUZZ_CHECK(!right || next == start + ADVFS_R16(c->used));
	return n;
}

static const advfs5_cellrec_t *
nth(const advfs5_cell_t *c, uint32_t n)
{
	const advfs5_cellrec_t *r = advfs5_cellrec_next(c, NULL);

	while (n-- && r != NULL)
		r = advfs5_cellrec_next(c, r);
	return r;
}

/* One change, and what it must have left alone */
static void
change(advfs5_cell_t *c, struct fuzz_in *in, uint32_t bs, uint32_t n)
{
	uint8_t op = fuzz_u8(in), before[ADVFS5_CELL_ROOM];
	uint32_t len = fuzz_u16(in) % 600, type = fuzz_u8(in);
	uint32_t used = ADVFS_R16(c->used), at, old, room = advfs5_cell_room(c);
	const advfs5_cellrec_t *r;
	uint8_t *p;
	bool fits;

	memcpy(before, c->recs, sizeof(before));
	if (op % 4 == 0 || n == 0) {
		p = advfs5_cellrec_add(c, type, len);
		FUZZ_CHECK((p != NULL) == (used + 8 <= ADVFS5_CELL_ROOM &&
		    len <= room));
		FUZZ_CHECK(memcmp(before, c->recs, used) == 0);
		if (p != NULL)
			memset(p, 0xA5, len);
		(void)walk(c, bs, false);
		return;
	}
	r = nth(c, fuzz_u8(in) % n);
	at = (uint32_t)((const uint8_t *)r - c->recs);
	old = ADVFS_R16(r->len);
	switch (op % 4) {
	case 1:
		p = advfs5_cellrec_add_behind(c, r, type, len);
		if (p != NULL) {
			FUZZ_CHECK(p == c->recs + at + round8(old) + 8);
			memset(p, 0xA5, len);
		}
		FUZZ_CHECK(memcmp(before, c->recs, at + round8(old)) == 0);
		break;
	case 2:
		fits = advfs5_cellrec_resize(c, r, len);
		FUZZ_CHECK(fits == (used - round8(old) + round8(len + 8) <=
		    ADVFS5_CELL_ROOM));
		FUZZ_CHECK(!fits || ADVFS_R16(c->used) - at - round8(len + 8) ==
		    used - at - round8(old));
		FUZZ_CHECK(!fits || memcmp(before + at + round8(old),
		    c->recs + at + round8(len + 8), used - at - round8(old)) ==
		    0);
		FUZZ_CHECK(memcmp(before, c->recs, at) == 0);
		break;
	case 3:
		advfs5_cellrec_remove(c, r);
		FUZZ_CHECK(ADVFS_R16(c->used) == used - round8(old));
		FUZZ_CHECK(memcmp(before, c->recs, at) == 0);
		FUZZ_CHECK(memcmp(before + at + round8(old), c->recs + at,
		    used - at - round8(old)) == 0);
		break;
	}
	(void)walk(c, bs, false);
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct fuzz_in in = { data, size };
	uint8_t marks = fuzz_u8(&in);
	uint32_t bs = fuzz_blk_size(marks), type, n, i;
	struct advfs5_cell_owner owner;
	struct advfs5_cell_pos pos;
	enum advfs5_cell_state state;
	advfs5_cell_t *c;

	if (in.n < sizeof(*c))
		return 0;
	c = (advfs5_cell_t *)fuzz_alloc(sizeof(*c));
	memcpy(c, in.p, sizeof(*c));
	in.p += sizeof(*c);
	in.n -= sizeof(*c);
	owner.file = ADVFS_R64(c->file);
	owner.fileset = ADVFS_R64(c->fileset);
	owner.reuse = ADVFS_R32(c->reuse);
	owner.place = ADVFS_R16(c->place);

	state = advfs5_cell_check(c, bs, marks & NO_OWNER ? NULL : &owner,
	    &type);
	FUZZ_CHECK(advfs5_cell_strstate(state)[0] != '\0');
	/* These may be asked about any cell */
	n = walk(c, bs, state == ADVFS5_CELL_OK && c->kind);
	if (state != ADVFS5_CELL_OK || c->kind == ADVFS5_CELL_FREE)
		goto out;
	FUZZ_CHECK(type == 0);
	for (i = 0; i < 20; i++)
		(void)advfs5_cellrec_find(c, i);
	(void)advfs5_cell_access(c);
	if (c->next) {
		FUZZ_CHECK(advfs5_cell_pos(bs, ADVFS_R64(c->next), &pos));
		FUZZ_CHECK(pos.cell < 128 && pos.vd >= 1 && pos.vd <= 255);
		FUZZ_CHECK(advfs5_cell_addr(pos.vd, pos.blk, pos.cell) ==
		    ADVFS_R64(c->next));
	}
	for (i = 0; i < 16 && in.n; i++) {
		change(c, &in, bs, n);
		n = walk(c, bs, false);
	}
out:
	free(c);
	return 0;
}
