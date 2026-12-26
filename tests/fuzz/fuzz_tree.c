/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_tree.c -- one block of a tree of pieces or of the index of a folder
 *
 * Input: marks, a key, damage of the header of the block, then the header of the tree
 * block and entries. Or a full block that is right, and changes of its fields.
 */

#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_index.h"
#include "advfs5_tree.h"
#include "fuzz.h"

#define FULL		0x08U
#define NAMES		0x10U
#define INNER		0x20U
#define EACH		0x40U	/* each number changes a little */

static const uint8_t uuid[16] = { 5 };

/* The entry that a search has to find, one after the other */
static uint32_t
slow_find(const advfs5_extent_t *e, uint32_t n, uint64_t key)
{
	uint32_t i = 0;

	while (i + 1 < n && ADVFS_R64(e[i + 1].off) <= key)
		i++;
	return i;
}

/* What the text says about a block of a tree, again */
static bool
is_right(const advfs5_tree_t *t, uint32_t bs)
{
	const advfs5_extent_t *e = (const advfs5_extent_t *)(t + 1);
	const uint64_t first = ADVFS5_RESERVED / bs, none = ~0ULL;
	uint32_t i, n = ADVFS_R32(t->count);
	bool names = ADVFS_R16(t->type) == ADVFS5_TREE_NAMES;

	if ((!names && ADVFS_R16(t->type) != ADVFS5_TREE_EXTENTS) ||
	    t->version != 1 || t->level >= (names ? 6 : 8))
		return false;
	if (n == 0 || n > (bs - sizeof(advfs5_blk_t) - sizeof(*t)) /
	    sizeof(*e))
		return false;
	for (i = 0; i < n; i++) {
		uint64_t key = ADVFS_R64(e[i].off), at = ADVFS_R64(e[i].at);
		uint64_t end = i + 1 < n ? ADVFS_R64(e[i + 1].off) :
		    ADVFS_R64(t->end), blk = at << 12 >> 12;

		if (names) {
			if ((i + 1 < n && key >= end) || key % 65536 == 65535)
				return false;
			if (t->level == 0 && at >> 51)
				return false;
		} else if (key >= end) {
			return false;
		}
		if (t->level) {
			/* Volume 1 to 255, and behind the headers of it */
			if (at >> 60 || at >> 52 == 0 || blk < first)
				return false;
			continue;
		}
		if (names || at == ADVFS5_EXT_HOLE) {
			if (!names && end > (1ULL << 63) / bs)
				return false;
			continue;
		}
		if (end > (1ULL << 63) / bs || at >> 62 ||
		    at & ADVFS5_EXT_HOLE ||
		    (at & ~ADVFS5_EXT_UNWRITTEN) >> 60 ||
		    (at >> 52 & 0xFF) == 0 || blk < first ||
		    blk + (end - key) > 1ULL << 52)
			return false;
	}
	if (names)
		return !t->first && !t->end && !t->right &&
		    (!t->level || !e[0].off);
	if (e[0].off != t->first)
		return false;
	if (t->right) {
		uint64_t at = ADVFS_R64(t->right);

		if (at >> 60 || at >> 52 == 0 || at << 12 >> 12 < first)
			return false;
	}
	/* Only an inner block at the right edge has no end */
	if (t->level)
		return (ADVFS_R64(t->end) == none) == !t->right;
	return ADVFS_R64(t->end) != none;
}

/* The header that all blocks of metadata have. Each kind of damage has its answer. */
static void
header(const uint8_t *good, uint32_t bs, uint64_t addr,
    const struct advfs5_blk_owner *owner, struct fuzz_in *in)
{
	uint8_t *blk = fuzz_alloc(bs), what = fuzz_u8(in);
	uint8_t change = (uint8_t)(1 + fuzz_u8(in) % 255);
	uint32_t off = fuzz_u16(in);
	advfs5_blk_t *h = (advfs5_blk_t *)blk;
	enum advfs5_blk_state want = ADVFS5_BLK_CRC, state;

	memcpy(blk, good, bs);
	switch (what % 10) {
	case 0:
	case 1:
		/* Nothing repairs the checksum */
		off %= what & 0x10 ? bs : sizeof(*h);
		blk[off] ^= change;
		state = advfs5_blk_check(blk, bs, uuid, addr, owner);
		if (off < 4 && state == ADVFS5_BLK_NONE)
			want = ADVFS5_BLK_NONE;
		FUZZ_CHECK(state == want);
		FUZZ_CHECK(advfs5_blk_check(blk, bs, uuid, addr, NULL) == want);
		free(blk);
		return;
	case 2:
		h->meta_uuid[off % 16] ^= change;
		want = ADVFS5_BLK_UUID;
		break;
	case 3:
		((uint8_t *)&h->addr)[off % 8] ^= change;
		want = ADVFS5_BLK_ADDR;
		break;
	case 4:
		h->magic = ADVFS_W32(ADVFS5_BLK_MAP);
		want = ADVFS5_BLK_KIND;
		break;
	case 5:
		((uint8_t *)&h->file)[off % 8] ^= change;
		want = ADVFS5_BLK_OWNER;
		break;
	case 6:
		((uint8_t *)&h->fileset)[off % 8] ^= change;
		want = ADVFS5_BLK_OWNER;
		break;
	case 7:
		((uint8_t *)&h->reuse)[off % 4] ^= change;
		want = ADVFS5_BLK_OWNER;
		break;
	case 8:
		((uint8_t *)&h->pos)[off % 8] ^= change;
		want = ADVFS5_BLK_POS;
		break;
	case 9:
		h->magic = ADVFS_W32(0x01010101U * change);
		want = ADVFS5_BLK_NONE;
		break;
	}
	advfs5_blk_seal(blk, bs, 1);
	state = advfs5_blk_check(blk, bs, uuid, addr, owner);
	FUZZ_CHECK(state == want && advfs5_blk_strstate(state)[0] != '\0');
	/* Without an owner, all owners are right */
	state = advfs5_blk_check(blk, bs, uuid, addr, NULL);
	FUZZ_CHECK(state == (want < ADVFS5_BLK_KIND ? want : ADVFS5_BLK_OK));
	free(blk);
}

/* Addresses are made only of numbers that fit, and memory that is too small has no
 * block */
static void
addresses(struct fuzz_in *in)
{
	uint32_t vd = fuzz_u16(in) % 300, size;
	uint64_t blk = fuzz_num(in), addr = advfs5_addr(vd, blk);
	uint8_t *small;

	if (vd >= 1 && vd <= 255 && blk < 1ULL << 52)
		FUZZ_CHECK(addr == ((uint64_t)vd << 52 | blk) &&
		    advfs5_addr_vd(addr) == vd && advfs5_addr_blk(addr) == blk);
	else
		FUZZ_CHECK(addr == 0);
	FUZZ_CHECK(advfs5_addr_valid(blk) == (blk >> 52 >= 1 &&
	    blk >> 52 <= 255));

	size = vd % sizeof(advfs5_blk_t);
	small = malloc(size + 1);
	FUZZ_CHECK(small != NULL);
	memset(small, 0, size + 1);
	if (size >= 4)
		*(uint32_t *)(void *)small = ADVFS_W32(ADVFS5_BLK_TREE);
	else
		size = 0;
	small = realloc(small, size ? size : 1);
	FUZZ_CHECK(small != NULL);
	advfs5_blk_seal(small, size, 1);
	if (size)
		FUZZ_CHECK(advfs5_blk_check(small, size, uuid, 0, NULL) ==
		    ADVFS5_BLK_NONE);
	free(small);
	FUZZ_CHECK(strcmp(advfs5_blk_strstate(ADVFS5_BLK_STATES),
	    "unknown") == 0);
	FUZZ_CHECK(strcmp(advfs5_tree_strstate(ADVFS5_TREE_STATES),
	    "unknown") == 0);
}

/* As many entries as fit, or nearly, and then a few other numbers */
static void
full(advfs5_tree_t *t, uint32_t bs, uint8_t marks, struct fuzz_in *in)
{
	static const struct fuzz_field field[] = {
		FUZZ_FIELD(advfs5_tree_t, type),
		FUZZ_FIELD(advfs5_tree_t, version),
		FUZZ_FIELD(advfs5_tree_t, level),
		FUZZ_FIELD(advfs5_tree_t, count),
		FUZZ_FIELD(advfs5_tree_t, first),
		FUZZ_FIELD(advfs5_tree_t, end),
		FUZZ_FIELD(advfs5_tree_t, right),
	};
	static const struct fuzz_field entry[] = {
		FUZZ_FIELD(advfs5_extent_t, off),
		FUZZ_FIELD(advfs5_extent_t, at),
	};
	advfs5_extent_t *e = (advfs5_extent_t *)(t + 1);
	const uint32_t max = (bs - 128 - sizeof(*t)) / sizeof(*e);
	const uint32_t n = max - fuzz_u8(in) % 3;
	const bool names = marks & NAMES, inner = marks & INNER;
	uint32_t i;

	t->type = ADVFS_W16(names ? ADVFS5_TREE_NAMES : ADVFS5_TREE_EXTENTS);
	t->version = 1;
	t->level = inner ? fuzz_u8(in) % 9 : 0;
	t->count = ADVFS_W32(n);
	for (i = 0; i < n; i++) {
		e[i].off = ADVFS_W64(i * 4ULL);
		e[i].at = ADVFS_W64(names && !inner ? i : advfs5_addr(1,
		    600 + i * 9ULL));
	}
	if (!names)
		t->end = ADVFS_W64(t->level ? ~0ULL : n * 4ULL);
	for (i = 0; i < 6 && in->n; i++) {
		const uint8_t what = fuzz_u8(in);

		if (what & 1)
			fuzz_hit(in, t, FUZZ_PICK(field, what >> 1));
		else
			fuzz_hit(in, &e[fuzz_u8(in) % max],
			    FUZZ_PICK(entry, what >> 1));
	}
}

/* What a parent says about a block, and one wrong thing in it */
static void
parents(const uint8_t *blk, const struct advfs5_tree_want *want)
{
	struct advfs5_tree_want w = *want;

	FUZZ_CHECK(advfs5_tree_fits(blk, &w) == ADVFS5_TREE_OK);
	w.level++;
	FUZZ_CHECK(advfs5_tree_fits(blk, &w) == ADVFS5_TREE_BAD_PARENT);
	w = *want;
	w.first++;
	FUZZ_CHECK(advfs5_tree_fits(blk, &w) == ADVFS5_TREE_BAD_PARENT);
	w = *want;
	w.end = want->end == ~0ULL ? 7 : ~0ULL;
	FUZZ_CHECK(advfs5_tree_fits(blk, &w) == ADVFS5_TREE_BAD_PARENT);
	if (want->end < ~0ULL - 1) {
		w.end = want->end + 1;
		FUZZ_CHECK(advfs5_tree_fits(blk, &w) ==
		    ADVFS5_TREE_BAD_PARENT);
	}
}

static void
pieces(const uint8_t *blk, uint32_t bs, const advfs5_tree_t *t)
{
	const advfs5_extent_t *e = (const advfs5_extent_t *)(t + 1);
	uint32_t i, n = ADVFS_R32(t->count);
	struct advfs5_tree_want want;
	struct advfs5_extent x;
	uint64_t next = ADVFS_R64(t->first);

	want.level = t->level;
	want.first = ADVFS_R64(t->first);
	want.end = t->right ? ADVFS_R64(t->end) : ~0ULL;
	parents(blk, &want);
	for (i = 0; i < n; i++) {
		if (t->level) {
			uint64_t addr = advfs5_tree_child(blk, i, &want);

			FUZZ_CHECK(advfs5_addr_valid(addr));
			FUZZ_CHECK(want.level == t->level - 1U &&
			    want.first == next && want.end > want.first);
			next = want.end;
			continue;
		}
		FUZZ_CHECK(advfs5_tree_piece(blk, bs, i, &x));
		FUZZ_CHECK(x.off == next && x.len != 0);
		FUZZ_CHECK(x.off + x.len <= (1ULL << 63) / bs);
		FUZZ_CHECK(x.vd ? x.blk >= ADVFS5_RESERVED / bs :
		    x.blk == 0 && !x.unwritten);
		next = x.off + x.len;
	}
	FUZZ_CHECK(next == ADVFS_R64(t->end));
	FUZZ_CHECK(advfs5_tree_find(blk, 0) == slow_find(e, n, 0));
}

static void
names(const uint8_t *blk, const advfs5_tree_t *t, uint64_t key)
{
	struct advfs5_tree_want want = { t->level, 0, ~0ULL };
	const advfs5_extent_t *e = (const advfs5_extent_t *)(t + 1);
	uint32_t i = slow_find(e, ADVFS_R32(t->count), key);
	uint64_t at = 0, first, last;

	FUZZ_CHECK(t->first == 0 && t->end == 0 && t->right == 0);
	/* Never a block of a file */
	FUZZ_CHECK(advfs5_tree_fits(blk, &want) == ADVFS5_TREE_BAD_PARENT);
	want.level++;
	FUZZ_CHECK(!advfs5_index_step(blk, key, &want, &at));
	want.level--;
	FUZZ_CHECK(advfs5_index_step(blk, key, &want, &at));
	if (t->level) {
		FUZZ_CHECK(at == ADVFS_R64(e[i].at));
		FUZZ_CHECK(want.level == t->level - 1U && want.first <= key);
		FUZZ_CHECK(key < want.end || key == ~0ULL);
	} else {
		FUZZ_CHECK(at == (ADVFS_R64(e[i].off) == key ?
		    ADVFS_R64(e[i].at) : ~0ULL));
	}

	/* The range that the parent gives, just at the first and the last key. The
	 * first one of an inner block is always 0, and says nothing. */
	i = ADVFS_R32(t->count);
	if (t->level && i == 1)
		return;
	first = ADVFS_R64(e[t->level ? 1 : 0].off);
	last = ADVFS_R64(e[i - 1].off);
	for (i = first ? 0 : 1; i < 3; i++) {
		want.level = t->level;
		want.first = first + i - 1;
		want.end = ~0ULL;
		FUZZ_CHECK(advfs5_index_step(blk, key, &want, &at) ==
		    (t->level ? i < 1 : i < 2));
	}
	for (i = last ? 0 : 1; i < 3; i++) {
		want.level = t->level;
		want.first = 0;
		want.end = last + i - 1;
		FUZZ_CHECK(advfs5_index_step(blk, key, &want, &at) == (i > 1));
	}
}

/* Every number in the first len bytes of a block, one more and one less */
static void
each(uint8_t *blk, uint32_t bs, uint32_t len)
{
	static const uint8_t how[] = { 33 << 2, 31 << 2 };
	const advfs5_tree_t *t =
	    (const advfs5_tree_t *)(blk + sizeof(advfs5_blk_t));
	struct fuzz_field f;
	uint32_t i, at;
	uint64_t old;

	for (f.len = 1; f.len <= 8; f.len *= 2) {
		for (f.off = sizeof(advfs5_blk_t); f.off < len; f.off +=
		    f.len) {
			for (i = 0; i < 2; i++) {
				struct fuzz_in in = { &how[i], 1 };

				memcpy(&old, blk + f.off, f.len);
				fuzz_hit(&in, blk, &f);
				FUZZ_CHECK((advfs5_tree_check(blk, bs, &at) ==
				    ADVFS5_TREE_OK) == is_right(t, bs));
				memcpy(blk + f.off, &old, f.len);
			}
		}
	}
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	const struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_TREE,
		.fileset = 1, .file = 20 };
	struct fuzz_in in = { data, size }, damage;
	const uint8_t marks = fuzz_u8(&in);
	uint32_t bs = fuzz_blk_size(marks), at = 0;
	uint64_t addr = advfs5_addr(1, 500), key = fuzz_num(&in);
	uint8_t *blk = fuzz_alloc(bs);
	advfs5_tree_t *t = (advfs5_tree_t *)(blk + sizeof(advfs5_blk_t));
	enum advfs5_tree_state state;

	advfs5_blk_init(blk, bs, uuid, addr, &owner);
	damage.n = in.n < 4 ? in.n : 4;
	damage.p = in.p;
	in.p += damage.n;
	in.n -= damage.n;
	if (in.n > bs - sizeof(advfs5_blk_t))
		in.n = bs - sizeof(advfs5_blk_t);
	if (marks & FULL) {
		addresses(&in);
		full(t, bs, marks, &in);
	} else {
		memcpy(t, in.p, in.n);
	}
	advfs5_blk_seal(blk, bs, 1);
	FUZZ_CHECK(advfs5_blk_check(blk, bs, uuid, addr, &owner) ==
	    ADVFS5_BLK_OK);
	header(blk, bs, addr, &owner, &damage);
	if (marks & EACH)
		each(blk, bs, (uint32_t)(sizeof(advfs5_blk_t) +
		    (in.n < 300 ? in.n / 8 * 8 : 300)));

	state = advfs5_tree_check(blk, bs, &at);
	FUZZ_CHECK(advfs5_tree_strstate(state)[0] != '\0');
	FUZZ_CHECK(at < advfs5_tree_max(bs));
	FUZZ_CHECK((state == ADVFS5_TREE_OK) == is_right(t, bs));
	if (state == ADVFS5_TREE_OK) {
		uint32_t n = ADVFS_R32(t->count);

		FUZZ_CHECK(n != 0 && n <= advfs5_tree_max(bs));
		FUZZ_CHECK(advfs5_tree_find(blk, key) == slow_find(
		    (const advfs5_extent_t *)(t + 1), n, key));
		if (ADVFS_R16(t->type) == ADVFS5_TREE_EXTENTS)
			pieces(blk, bs, t);
		else
			names(blk, t, key);
	}
	free(blk);
	return 0;
}
