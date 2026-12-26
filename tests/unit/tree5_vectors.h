/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * tree5_vectors.h -- blocks of trees of version 5 that are right or wrong
 *
 * For test_tree5 and for the KUnit tests of the module.
 */

#ifndef _TREE5_VECTORS_H
#define _TREE5_VECTORS_H

#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_tree.h"

/* Blocks have 4096 bytes. The leaf has the pieces 100-109, a hole up to 119 and
 * 120-124, and the block above it has the leaves 0-, 100- and 125-. The leaf of an
 * index has the keys 0x10000, 0x10001 and 0x50000. */
enum { TREE5_LEAF, TREE5_INNER, TREE5_NAMES, TREE5_NAMES_INNER };

struct tree5_vector {
	const char		*name;
	int			base;
	enum advfs5_tree_state	want;
	uint32_t		at;
	struct {
		unsigned int	off, size;	/* size 0: the last one */
		uint64_t	value;
	} change[3];
};

#define H(field)	128 + offsetof(advfs5_tree_t, field), \
			sizeof(((advfs5_tree_t *)0)->field)
#define E(n, field)	192 + 16 * (n) + offsetof(advfs5_extent_t, field), 8
#define VOL1(blk)	(1ULL << 52 | (blk))
#define ALL		(~0ULL)
#define LEAF(s)		TREE5_LEAF, ADVFS5_TREE_##s
#define INNER(s)	TREE5_INNER, ADVFS5_TREE_##s
#define NAMES(s)	TREE5_NAMES, ADVFS5_TREE_##s
#define NAMES_INNER(s)	TREE5_NAMES_INNER, ADVFS5_TREE_##s

static const struct tree5_vector tree5_vectors[] = {
	{ "leaf", LEAF(OK), 0, { { 0, 0, 0 } } },
	{ "inner block", INNER(OK), 0, { { 0, 0, 0 } } },
	{ "last leaf", LEAF(OK), 0, { { H(right), 0 } } },
	{ "last inner block", INNER(OK), 0,
	    { { H(right), 0 }, { H(end), ALL } } },
	{ "one entry", LEAF(OK), 0, { { H(count), 1 } } },
	{ "unwritten piece", LEAF(OK), 0,
	    { { E(0, at), VOL1(5000) | ADVFS5_EXT_UNWRITTEN } } },
	{ "neighbour on volume 255", LEAF(OK), 0,
	    { { H(right), 255ULL << 52 | 64 } } },

	{ "type 0", LEAF(BAD_TYPE), 0, { { H(type), 0 } } },
	{ "type 3", LEAF(BAD_TYPE), 0, { { H(type), 3 } } },
	{ "version 2", LEAF(BAD_TYPE), 0, { { H(version), 2 } } },
	{ "level 8", INNER(BAD_LEVEL), 0, { { H(level), 8 } } },
	{ "no entries", LEAF(BAD_COUNT), 0, { { H(count), 0 } } },
	{ "too many entries", LEAF(BAD_COUNT), 0, { { H(count), 245 } } },
	{ "zeros as entries", LEAF(BAD_KEYS), 2, { { H(count), 244 } } },
	{ "another first key", LEAF(BAD_KEYS), 0, { { H(first), 99 } } },
	{ "the same key twice", LEAF(BAD_KEYS), 0, { { E(1, off), 100 } } },
	{ "keys that go down", INNER(BAD_KEYS), 1, { { E(2, off), 99 } } },
	{ "end before the last key", LEAF(BAD_KEYS), 2, { { H(end), 120 } } },
	{ "child in the first 256 KiB", INNER(BAD_ENTRY), 1,
	    { { E(1, at), VOL1(63) } } },
	{ "child without a volume", INNER(BAD_ENTRY), 2,
	    { { E(2, at), 5000 } } },
	{ "child with a mark", INNER(BAD_ENTRY), 0,
	    { { E(0, at), VOL1(5000) | ADVFS5_EXT_UNWRITTEN } } },
	{ "piece in the first 256 KiB", LEAF(BAD_ENTRY), 2,
	    { { E(2, at), VOL1(63) } } },
	{ "hole with a block", LEAF(BAD_ENTRY), 1,
	    { { E(1, at), VOL1(64) | ADVFS5_EXT_HOLE } } },
	{ "shared piece", LEAF(BAD_ENTRY), 0,
	    { { E(0, at), VOL1(64) | ADVFS5_EXT_SHARED } } },
	{ "end of all ones in a leaf", LEAF(BAD_ENTRY), 2,
	    { { H(end), ALL } } },
	{ "neighbour in the first 256 KiB", LEAF(BAD_RIGHT), 0,
	    { { H(right), VOL1(63) } } },
	{ "neighbour without a volume", LEAF(BAD_RIGHT), 0,
	    { { H(right), 5000 } } },
	{ "no neighbour, but an end", INNER(BAD_RIGHT), 0,
	    { { H(right), 0 } } },
	{ "neighbour, but no end", INNER(BAD_RIGHT), 0,
	    { { H(end), ALL } } },

	{ "leaf of an index", NAMES(OK), 0, { { 0, 0, 0 } } },
	{ "inner block of an index", NAMES_INNER(OK), 0, { { 0, 0, 0 } } },
	{ "index, first key 0", NAMES(OK), 0, { { E(0, off), 0 } } },
	{ "index, block 0 and the last one", NAMES(OK), 0,
	    { { E(0, at), 0 }, { E(1, at), (1ULL << 51) - 1 } } },
	{ "index, highest key", NAMES(OK), 0, { { E(2, off), ALL - 1 } } },
	{ "index, the most entries", NAMES(BAD_KEYS), 3,
	    { { H(count), 244 } } },
	{ "leaf of a map as one of an index", LEAF(BAD_RIGHT), 0,
	    { { H(type), 2 } } },
	{ "index, version 2", NAMES(BAD_TYPE), 0, { { H(version), 2 } } },
	{ "index, level 5", NAMES_INNER(OK), 0, { { H(level), 5 } } },
	{ "index, level 6", NAMES_INNER(BAD_LEVEL), 0, { { H(level), 6 } } },
	{ "index, no entries", NAMES(BAD_COUNT), 0, { { H(count), 0 } } },
	{ "index, too many entries", NAMES(BAD_COUNT), 0,
	    { { H(count), 245 } } },
	{ "index, first key in the header", NAMES(BAD_RIGHT), 0,
	    { { H(first), 0x10000 } } },
	{ "index, end in the header", NAMES(BAD_RIGHT), 0,
	    { { H(end), ALL } } },
	{ "index, right neighbour", NAMES(BAD_RIGHT), 0,
	    { { H(right), VOL1(800) } } },
	{ "index, the same key twice", NAMES(BAD_KEYS), 1,
	    { { E(1, off), 0x10000 } } },
	{ "index, keys that go down", NAMES_INNER(BAD_KEYS), 2,
	    { { E(2, off), 0x4FFFF } } },
	{ "index, inner block with a first key", NAMES_INNER(BAD_KEYS), 0,
	    { { E(0, off), 1 } } },
	{ "index, position 65535", NAMES(BAD_KEYS), 1,
	    { { E(1, off), 0x1FFFF } } },
	{ "index, block that no folder has", NAMES(BAD_ENTRY), 1,
	    { { E(1, at), 1ULL << 51 } } },
	{ "index, child in the first 256 KiB", NAMES_INNER(BAD_ENTRY), 0,
	    { { E(0, at), VOL1(63) } } },
	{ "index, child without a volume", NAMES_INNER(BAD_ENTRY), 2,
	    { { E(2, at), 5000 } } },
};

#undef H
#undef E
#undef LEAF
#undef INNER
#undef NAMES
#undef NAMES_INNER

static inline void
tree5_put(uint8_t *blk, unsigned int off, unsigned int size, uint64_t value)
{
	unsigned int i;

	for (i = 0; i < size; i++)
		blk[off + i] = (uint8_t)(value >> (8 * i));
}

static inline void
tree5_make(uint8_t *blk, int base)
{
	static const uint64_t leaf[] = { 100, VOL1(5000), 110,
		ADVFS5_EXT_HOLE, 120, VOL1(64) };
	static const uint64_t inner[] = { 0, VOL1(700), 100, VOL1(64), 125,
		2ULL << 52 | 700 };
	static const uint64_t names[] = { 0x10000, 7, 0x10001, 9, 0x50000, 7 };
	static const uint64_t names_inner[] = { 0, VOL1(700), 0x50000, VOL1(64),
		0x900000, 2ULL << 52 | 700 };
	const uint64_t *e = base == TREE5_LEAF ? leaf :
	    base == TREE5_INNER ? inner :
	    base == TREE5_NAMES ? names : names_inner;
	advfs5_tree_t *t = (advfs5_tree_t *)(blk + sizeof(advfs5_blk_t));
	unsigned int i;

	memset(blk, 0, 4096);
	t->version = ADVFS5_TREE_VERSION;
	t->level = base == TREE5_LEAF || base == TREE5_NAMES ? 0 : 1;
	t->count = ADVFS_W32(3);
	if (base == TREE5_NAMES || base == TREE5_NAMES_INNER) {
		t->type = ADVFS_W16(ADVFS5_TREE_NAMES);
	} else {
		t->type = ADVFS_W16(ADVFS5_TREE_EXTENTS);
		t->first = ADVFS_W64(e[0]);
		t->end = ADVFS_W64(base == TREE5_LEAF ? 125 : 5000);
		t->right = ADVFS_W64(VOL1(800));
	}
	for (i = 0; i < 6; i++)
		tree5_put(blk, 192 + 8 * i, 8, e[i]);
}

/* NULL, or what is wrong */
static inline const char *
tree5_run(const struct tree5_vector *v, uint8_t *blk)
{
	enum advfs5_tree_state state;
	unsigned int i;
	uint32_t at = 99;

	tree5_make(blk, v->base);
	for (i = 0; i < 3 && v->change[i].size; i++)
		tree5_put(blk, v->change[i].off, v->change[i].size,
		    v->change[i].value);
	state = advfs5_tree_check(blk, 4096, &at);
	if (state != v->want)
		return advfs5_tree_strstate(state);
	return at != v->at ? "another entry" : NULL;
}

/* Does the block fit to its parent? */
static const struct tree5_fit {
	int		base;
	bool		last;		/* without a right neighbour */
	struct advfs5_tree_want want;
	bool		fits;
} tree5_fits[] = {
	{ TREE5_LEAF, false, { 0, 100, 125 }, true },
	{ TREE5_LEAF, false, { 1, 100, 125 }, false },
	{ TREE5_LEAF, false, { 0, 99, 125 }, false },
	{ TREE5_LEAF, false, { 0, 100, 126 }, false },
	{ TREE5_LEAF, false, { 0, 100, ALL }, false },
	{ TREE5_LEAF, true, { 0, 100, ALL }, true },
	{ TREE5_LEAF, true, { 0, 100, 125 }, false },
	{ TREE5_INNER, false, { 1, 0, 5000 }, true },
	{ TREE5_INNER, false, { 1, 0, ALL }, false },
	{ TREE5_INNER, true, { 1, 0, ALL }, true },
	{ TREE5_INNER, true, { 1, 0, 5000 }, false },
};

/* 0, or the line of the first check that failed */
static inline int
tree5_run_finds(uint8_t *blk)
{
	struct advfs5_tree_want w;
	struct advfs5_extent x;
	unsigned int i;
	uint32_t at;

	for (i = 0; i < sizeof(tree5_fits) / sizeof(tree5_fits[0]); i++) {
		const struct tree5_fit *f = &tree5_fits[i];
		advfs5_tree_t *t = (advfs5_tree_t *)(blk +
		    sizeof(advfs5_blk_t));

		tree5_make(blk, f->base);
		if (f->last) {
			t->right = 0;
			if (f->base == TREE5_INNER)
				t->end = ADVFS_W64(ALL);
		}
		if (advfs5_tree_check(blk, 4096, &at) != ADVFS5_TREE_OK)
			return __LINE__;
		if (advfs5_tree_fits(blk, &f->want) != (f->fits ?
		    ADVFS5_TREE_OK : ADVFS5_TREE_BAD_PARENT))
			return 1000 + (int)i;
	}

	if (advfs5_tree_max(4096) != 244 || advfs5_tree_max(65536) != 4084)
		return __LINE__;
	tree5_make(blk, TREE5_LEAF);
	if (advfs5_tree_find(blk, 100) != 0 || advfs5_tree_find(blk, 109) != 0 ||
	    advfs5_tree_find(blk, 110) != 1 || advfs5_tree_find(blk, 119) != 1 ||
	    advfs5_tree_find(blk, 120) != 2 || advfs5_tree_find(blk, ALL) != 2)
		return __LINE__;
	if (!advfs5_tree_piece(blk, 4096, 0, &x) || x.off != 100 ||
	    x.len != 10 || x.vd != 1 || x.blk != 5000 || x.unwritten)
		return __LINE__;
	if (!advfs5_tree_piece(blk, 4096, 1, &x) || x.off != 110 ||
	    x.len != 10 || x.vd != 0)
		return __LINE__;
	if (!advfs5_tree_piece(blk, 4096, 2, &x) || x.off != 120 ||
	    x.len != 5 || x.blk != 64)
		return __LINE__;
	tree5_make(blk, TREE5_INNER);
	if (advfs5_tree_child(blk, 1, &w) != VOL1(64) || w.level != 0 ||
	    w.first != 100 || w.end != 125)
		return __LINE__;
	if (advfs5_tree_child(blk, 2, &w) != (2ULL << 52 | 700) ||
	    w.first != 125 || w.end != 5000)
		return __LINE__;
	return 0;
}

#undef VOL1
#undef ALL

#endif /* _TREE5_VECTORS_H */
