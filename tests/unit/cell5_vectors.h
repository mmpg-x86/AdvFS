/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * cell5_vectors.h -- cells and folders of version 5 that are right or wrong
 *
 * For test_cell5 and for the KUnit tests of the module. Each case is one of the
 * cells or the folder below with a few bytes changed.
 */

#ifndef _CELL5_VECTORS_H
#define _CELL5_VECTORS_H

#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"
#include "advfs5_folder.h"

struct cell5_change {
	unsigned int	off;
	unsigned int	size;		/* bytes, 0 ends the list */
	uint64_t	value;
};

#define CELL5_CHANGES	8

static inline void
cell5_change(uint8_t *p, const struct cell5_change *c)
{
	const struct cell5_change *end = c + CELL5_CHANGES;
	unsigned int i;

	for (; c < end && c->size; c++)
		for (i = 0; i < c->size; i++)
			p[c->off + i] = (uint8_t)(c->value >> (8 * i));
}

/* ------------------------------------------------------------------ */
/* Cells                                                              */
/* ------------------------------------------------------------------ */

enum cell5_base {
	CELL5_FILE,		/* with three pieces and an attribute */
	CELL5_TREE,		/* with the root of a tree */
	CELL5_TINY,		/* with its contents */
	CELL5_LONG,		/* with an attribute that has blocks */
	CELL5_NEXT,		/* the rest of an attribute, and another one */
	CELL5_DIRECTORY,	/* of fileset 7 */
	CELL5_VOLUME,		/* fixed cell 5 of volume 2 */
	CELL5_FS,		/* fixed cell 6 */
	CELL5_FOLDER,		/* with an index */
	CELL5_NONE		/* free */
};

/* Add a record, and return what follows its 8 bytes */
static inline void *
cell5_add(advfs5_cell_t *c, uint32_t type, uint32_t len)
{
	uint32_t used = ADVFS_R16(c->used);
	advfs5_cellrec_t *r = (advfs5_cellrec_t *)(c->recs + used);

	r->type = ADVFS_W16((uint16_t)type);
	r->len = ADVFS_W16((uint16_t)(len + sizeof(*r)));
	r->version = 1;
	c->used = ADVFS_W16((uint16_t)(used + ((len + sizeof(*r) + 7) & ~7U)));
	return r + 1;
}

static inline void
cell5_add_file(advfs5_cell_t *c, uint32_t mode, uint64_t size,
    uint64_t extents)
{
	advfs5_file_t *f = cell5_add(c, ADVFS5_CR_FILE, sizeof(*f));

	f->size = ADVFS_W64(size);
	f->mode = ADVFS_W16((uint16_t)mode);
	f->nlink = ADVFS_W32(1);
	f->atime = ADVFS_W64(~0ULL);	/* in 1969 */
	f->atime_ns = ADVFS_W32(999999999);
	f->extents = ADVFS_W64(extents);
}

static inline void
cell5_add_root(advfs5_cell_t *c)
{
	advfs5_root_t *t = cell5_add(c, ADVFS5_CR_ROOT, sizeof(*t));

	t->root = ADVFS_W64(advfs5_addr(2, 777));
	t->height = 2;
	t->type = ADVFS5_TREE_EXTENTS;
	t->count = ADVFS_W64(1000);
}

static inline void
cell5_add_attr(advfs5_cell_t *c, uint32_t value_len, uint32_t here)
{
	advfs5_attr_t *a = cell5_add(c, ADVFS5_CR_ATTR,
	    (uint32_t)sizeof(*a) + 8 + here);

	a->space = ADVFS5_ATTR_USER;
	a->name_len = 5;
	a->value_len = ADVFS_W32(value_len);
	memcpy(a + 1, "color", 5);
	memset((uint8_t *)(a + 1) + 8, 'x', here);
}

static inline void
cell5_make(advfs5_cell_t *c, enum cell5_base base)
{
	advfs5_extent_t *e;
	advfs5_vols_t *v;
	advfs5_vol_t *vol;
	uint8_t *p;

	memset(c, 0, sizeof(*c));
	if (base == CELL5_NONE)
		return;
	c->kind = ADVFS5_CELL_FIRST;
	c->fileset = ADVFS_W64(7);
	c->file = ADVFS_W64(1ULL << 40);
	c->reuse = ADVFS_W32(3);

	switch (base) {
	case CELL5_FILE:
		cell5_add_file(c, 0100644, 123456, 3);
		/* Blocks 0 to 9, a hole, and 20 to 29 unwritten */
		e = cell5_add(c, ADVFS5_CR_EXTENTS, 4 * sizeof(*e));
		e[0].at = ADVFS_W64(advfs5_addr(1, 5000));
		e[1].off = ADVFS_W64(10);
		e[1].at = ADVFS_W64(ADVFS5_EXT_HOLE);
		e[2].off = ADVFS_W64(20);
		e[2].at = ADVFS_W64(advfs5_addr(255, 9000) |
		    ADVFS5_EXT_UNWRITTEN);
		e[3].off = ADVFS_W64(30);
		cell5_add_attr(c, 3, 3);
		break;
	case CELL5_TREE:
		cell5_add_file(c, 0040755, 123456, 1000);
		cell5_add_root(c);
		break;
	case CELL5_TINY:
		cell5_add_file(c, 0120777, 13, 0);
		p = cell5_add(c, ADVFS5_CR_DATA, 8 + 13);
		memcpy(p + 8, "../some/where", 13);
		/* It goes on in the next cell */
		c->next = ADVFS_W64(advfs5_cell_addr(1, 9, 7));
		cell5_add_attr(c, 1024, 100);
		break;
	case CELL5_LONG:
		cell5_add_file(c, 0100644, 0, 0);
		cell5_add_attr(c, 10000, 3 * sizeof(*e));
		((advfs5_attr_t *)(c->recs + 176))->flags =
		    ADVFS_W16(ADVFS5_ATTR_BLKS);
		/* Blocks 0 and 1, block 2, and the end */
		e = (advfs5_extent_t *)(c->recs + 200);
		memset(e, 0, 3 * sizeof(*e));
		e[0].at = ADVFS_W64(advfs5_addr(1, 5000));
		e[1].off = ADVFS_W64(2);
		e[1].at = ADVFS_W64(advfs5_addr(2, 70));
		e[2].off = ADVFS_W64(3);
		break;
	case CELL5_NEXT:
		c->kind = ADVFS5_CELL_MORE;
		c->place = ADVFS_W16(1);
		p = cell5_add(c, ADVFS5_CR_ATTR_MORE, 8 + 40);
		p[0] = 100;
		cell5_add_attr(c, 0, 0);
		break;
	case CELL5_DIRECTORY:
		c->fileset = 0;
		c->file = ADVFS_W64(ADVFS5_DIRECTORY_FILE(7));
		cell5_add_file(c, 0100600, 123456, 1000);
		cell5_add_root(c);
		p = cell5_add(c, ADVFS5_CR_FILESET, sizeof(advfs5_fileset_t));
		memcpy(p, "default", 7);
		break;
	case CELL5_VOLUME: {
		advfs5_volume_t *r;

		c->fileset = 0;
		c->file = ADVFS_W64(ADVFS5_FIXED_FILE(2, ADVFS5_FIXED_VOLUME));
		r = cell5_add(c, ADVFS5_CR_VOLUME, sizeof(*r));
		r->vd_index = ADVFS_W16(2);
		r->member = ADVFS_W64(4);
		cell5_add(c, ADVFS5_CR_RESERVED, sizeof(advfs5_reserved_t));
		break;
	}
	case CELL5_FS: {
		advfs5_fs_t *r;

		c->fileset = 0;
		c->file = ADVFS_W64(ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FS));
		r = cell5_add(c, ADVFS5_CR_FS, sizeof(*r));
		r->next_member = ADVFS_W64(5);
		r->nr_vols = ADVFS_W16(2);
		v = cell5_add(c, ADVFS5_CR_VOLS,
		    sizeof(*v) + 2 * sizeof(*vol));
		v->count = ADVFS_W16(2);
		vol = (advfs5_vol_t *)(v + 1);
		vol[0].vd_index = ADVFS_W16(1);
		vol[0].state = ADVFS_W16(ADVFS5_VOL_IN_USE);
		vol[0].blk_cnt = ADVFS_W64(1ULL << 28);
		vol[0].member = ADVFS_W64(1);
		vol[1] = vol[0];
		vol[1].vd_index = ADVFS_W16(2);
		vol[1].state = ADVFS_W16(ADVFS5_VOL_REMOVING);
		vol[1].member = ADVFS_W64(4);
		break;
	}
	case CELL5_FOLDER: {
		advfs5_root_t *t;

		cell5_add_file(c, 0040755, 1000 * 4096, 1000);
		cell5_add_root(c);
		t = cell5_add(c, ADVFS5_CR_INDEX, sizeof(*t));
		((advfs5_cellrec_t *)t - 1)->unknown = ADVFS5_UNKNOWN_READ;
		t->root = ADVFS_W64(advfs5_addr(1, 888));
		t->height = 3;
		t->type = ADVFS5_TREE_NAMES;
		t->hash = ADVFS5_HASH_SIPHASH_2_4;
		t->count = ADVFS_W64(100000);
		break;
	}
	case CELL5_NONE:
		break;
	}
}

struct cell5_vector {
	const char		*name;
	enum cell5_base		base;
	enum advfs5_cell_state	want;
	uint32_t		type;
	struct cell5_change	change[CELL5_CHANGES];
};

#define SIZE(t, field)	((unsigned int)sizeof(((t *)0)->field))
#define C(field)	(unsigned int)offsetof(advfs5_cell_t, field), \
			SIZE(advfs5_cell_t, field)
/* A field of a record, which starts at byte at of the cell */
#define IN(at, t, field) (unsigned int)((at) + 8 + offsetof(t, field)), \
			SIZE(t, field)
#define REC(at, field)	(unsigned int)((at) + \
			offsetof(advfs5_cellrec_t, field)), \
			SIZE(advfs5_cellrec_t, field)
#define R1		40		/* the first record */
#define R2		(R1 + 168)	/* after a file record */
#define F(field)	IN(R1, advfs5_file_t, field)
#define E(n, field)	IN(R2 + 16 * (n), advfs5_extent_t, field)
#define T(field)	IN(R2, advfs5_root_t, field)
#define A(at, field)	IN(at, advfs5_attr_t, field)
#define FATTR		(R2 + 72)	/* attribute in CELL5_FILE */
#define TATTR		(R2 + 32)	/* in CELL5_TINY */
#define FSET		(R2 + 32)
#define INDEX		(R2 + 32)	/* in CELL5_FOLDER */
#define X(field)	IN(INDEX, advfs5_root_t, field)
#define VOLS		(R1 + 136)
#define V(n, field)	IN(VOLS + 8 + 40 * (n), advfs5_vol_t, field)
#define L(n, field)	IN(R2 + 24 + 16 * (n), advfs5_extent_t, field)
#define FSNR		IN(R1, advfs5_fs_t, nr_vols)
#define ANY		{ 0, 0, 0 }
#define OK(b)		CELL5_##b, ADVFS5_CELL_OK, 0
#define BAD(b, s)	CELL5_##b, ADVFS5_CELL_##s, 0
#define BADREC(b, s, t)	CELL5_##b, ADVFS5_CELL_REC_##s, ADVFS5_CR_##t

static const struct cell5_vector cell5_vectors[] = {
	/* Right */
	{ "file", OK(FILE), { ANY } },
	{ "tree", OK(TREE), { ANY } },
	{ "tiny", OK(TINY), { ANY } },
	{ "next cell", OK(NEXT), { ANY } },
	{ "file directory", OK(DIRECTORY), { ANY } },
	{ "volume", OK(VOLUME), { ANY } },
	{ "filesystem", OK(FS), { ANY } },
	{ "free", OK(NONE), { ANY } },
	{ "root folder", OK(TREE), { { C(file), 2 } } },
	{ "bitmap", OK(TREE), { { C(fileset), 0 }, { C(file), 0xFF01 } } },
	{ "unfinished work", OK(TREE), { { C(fileset), 0 },
	    { C(file), 0x103 } } },
	{ "spare in use", OK(FILE), { { 39, 1, 1 }, { REC(R1, spare), 1 },
	    { F(spare1), 1 } } },
	{ "unknown record", OK(FILE), { { REC(FATTR, type), 77 } } },
	{ "newer attribute", OK(FILE), { { REC(FATTR, version), 2 },
	    { A(FATTR, space), 99 } } },
	{ "newer file record", OK(FILE), { { REC(R1, version), 2 },
	    { F(mode), 0 } } },
	{ "newer list", OK(FILE), { { REC(R2, version), 2 },
	    { E(0, at), 0 } } },
	{ "unknown marks of a file", OK(FILE), { { F(flags), 0x80 } } },
	{ "an empty file with its attribute", OK(FILE),
	    { { REC(R2, type), 77 }, { REC(R2, unknown), 2 },
	      { F(extents), 0 } } },
	{ "largest size", OK(FILE), { { F(size), (1ULL << 63) - 4096 } } },
	{ "largest offset", OK(FILE), { { E(3, off), 1ULL << 51 } } },
	{ "last blocks of a volume", OK(FILE),
	    { { E(0, at), (2ULL << 52) - 10 } } },
	{ "access list", OK(FILE), { { A(FATTR, space), 4 },
	    { A(FATTR, name_len), 0 }, { A(FATTR, value_len), 11 } } },
	{ "value in blocks", OK(LONG), { ANY } },
	{ "list of a value that goes on", OK(LONG),
	    { { C(next), 1ULL << 52 | 9 << 7 | 7 },
	      { A(R2, value_len), 65536 }, { L(2, at), 1ULL << 52 | 900 } } },
	{ "largest tiny file", OK(TINY), { { F(size), 4096 } } },
	{ "table in the next cell", OK(FS), { { C(kind), 2 }, { C(place), 1 },
	    { REC(R1, type), 77 }, { VOLS + 8, 2, 1 }, { V(0, vd_index), 2 },
	    { V(1, vd_index), 3 } } },
	{ "tree with the most entries", OK(TREE),
	    { { T(count), (1ULL << 60) - 1 },
	      { F(extents), (1ULL << 60) - 1 } } },
	{ "first blocks behind the headers", OK(FILE),
	    { { E(0, at), 1ULL << 52 | 64 } } },
	{ "tree behind the headers", OK(TREE),
	    { { T(root), 1ULL << 52 | 64 } } },
	{ "contents in two records", OK(TINY), { { C(used), 224 },
	    { REC(TATTR, type), 4 }, { REC(TATTR, len), 24 },
	    { TATTR + 8, 8, 13 }, { F(size), 21 } } },
	{ "more volumes in the next cell", OK(FS), { { FSNR, 12 },
	    { C(next), 1ULL << 52 | 9 << 7 } } },
	{ "volume that is being added", OK(FS), { { V(1, state), 2 } } },
	{ "newer table of volumes", OK(FS), { { REC(VOLS, version), 2 } } },
	{ "folder with an index", OK(FOLDER), { ANY } },
	{ "index that is not kept up", OK(FOLDER), { { X(state), 1 } } },
	{ "index without names", OK(FOLDER), { { X(root), 0 },
	    { X(height), 0 }, { X(count), 0 } } },
	{ "index with 6 levels", OK(FOLDER), { { X(height), 6 } } },
	{ "index with another hash", OK(FOLDER), { { X(hash), 2 } } },
	{ "newer index", OK(FOLDER), { { REC(INDEX, version), 2 },
	    { X(state), 9 } } },

	/* Wrong */
	{ "unknown kind", BAD(FILE, BAD_KIND), { { C(kind), 3 } } },
	{ "file 0", BAD(FILE, OWNER), { { C(file), 0 } } },
	{ "file 1", BAD(FILE, OWNER), { { C(file), 1 } } },
	{ "file 6", BAD(FILE, OWNER), { { C(file), 6 } } },
	{ "file 15", BAD(FILE, OWNER), { { C(file), 15 } } },
	{ "too large fileset", BAD(FILE, OWNER), { { C(fileset),
	    1ULL << 32 } } },
	{ "directory of fileset 0", BAD(DIRECTORY, OWNER),
	    { { C(file), 1ULL << 32 } } },
	{ "file after all directories", BAD(DIRECTORY, OWNER),
	    { { C(file), 1ULL << 33 } } },
	{ "fixed file of volume 0", BAD(TREE, OWNER), { { C(fileset), 0 },
	    { C(file), 1 } } },
	{ "fixed file of volume 256", BAD(TREE, OWNER), { { C(fileset), 0 },
	    { C(file), 0x10001 } } },
	{ "unfinished work of volume 2", BAD(TREE, OWNER),
	    { { C(fileset), 0 }, { C(file), 0x203 } } },
	{ "fixed cell 7", BAD(TREE, OWNER), { { C(fileset), 0 },
	    { C(file), 0x107 } } },
	{ "filesystem on volume 2", BAD(FS, OWNER), { { C(file), 0x206 } } },
	{ "first cell at place 1", BAD(FILE, PLACE), { { C(place), 1 } } },
	{ "next cell at place 0", BAD(NEXT, PLACE), { { C(place), 0 } } },
	{ "next cell 8", BAD(TINY, NEXT),
	    { { C(next), 1ULL << 52 | 9 << 7 | 8 } } },
	{ "next cell in a map", BAD(TINY, NEXT), { { C(next), 1ULL << 52 } } },
	{ "next cell in the second map", BAD(TINY, NEXT),
	    { { C(next), 1ULL << 52 | 31744 << 7 } } },
	{ "next cell on no volume", BAD(TINY, NEXT), { { C(next), 1 << 7 } } },
	{ "next cell with a fixed use", BAD(TINY, NEXT),
	    { { C(next), 1ULL << 52 | 1 << 7 | 7 } } },
	{ "volume table on volume 2", BAD(FS, NEXT), { { FSNR, 12 },
	    { C(next), 2ULL << 52 | 9 << 7 } } },
	{ "mark in the address of the next cell", BAD(TINY, NEXT),
	    { { C(next), 1ULL << 60 | 1ULL << 52 | 1 << 7 } } },
	{ "too many bytes", BAD(FILE, USED), { { C(used), 464 } } },
	{ "bytes that are not a multiple of 8", BAD(FILE, USED),
	    { { C(used), 284 } } },
	{ "half of a record", BAD(FILE, USED), { { C(used), 248 } } },
	{ "zeros after the records", BAD(FILE, USED), { { C(used), 288 } } },
	{ "record of 7 bytes", BAD(FILE, USED), { { REC(FATTR, len), 7 } } },
	{ "record to behind the end", BAD(FILE, USED),
	    { { REC(FATTR, len), 41 } } },

	{ "no records", BADREC(FILE, PLACE, FILE), { { C(used), 0 } } },
	{ "no file record", BADREC(FILE, PLACE, FILE),
	    { { REC(R1, type), 77 } } },
	{ "two file records", BADREC(DIRECTORY, PLACE, FILE),
	    { { REC(FSET, type), 1 } } },
	{ "two roots", BADREC(TINY, PLACE, FILE), { { REC(R2, type), 1 } } },
	{ "list in the next cell", BADREC(NEXT, PLACE, EXTENTS),
	    { { REC(R1, type), 2 } } },
	{ "rest of an attribute in the first cell",
	    BADREC(FILE, PLACE, ATTR_MORE), { { REC(FATTR, type), 6 } } },
	{ "rest of an attribute after another", BADREC(NEXT, PLACE, ATTR_MORE),
	    { { REC(R1 + 56, type), 6 }, { REC(R1, type), 77 } } },
	{ "fileset of a file", BADREC(DIRECTORY, PLACE, FILESET),
	    { { C(fileset), 7 } } },
	{ "directory without a fileset", BADREC(DIRECTORY, PLACE, FILESET),
	    { { REC(FSET, type), 77 } } },
	{ "attribute of a fixed file", BADREC(FILE, PLACE, ATTR),
	    { { C(fileset), 0 }, { C(file), 0x101 } } },
	{ "file record of a volume", BADREC(VOLUME, PLACE, FILE),
	    { { REC(R1, type), 1 } } },
	{ "no volume record", BADREC(VOLUME, PLACE, VOLUME),
	    { { REC(R1, type), 77 } } },
	{ "no table of volumes", BADREC(FS, PLACE, VOLS),
	    { { REC(VOLS, type), 77 } } },

	{ "short file record", BADREC(FILE, LEN, FILE),
	    { { REC(R1, len), 167 } } },
	{ "no type of the file", BADREC(FILE, VALUE, FILE), { { F(mode),
	    0644 } } },
	{ "type 3", BADREC(FILE, VALUE, FILE), { { F(mode), 0030644 } } },
	{ "root folder that is a file", BADREC(FILE, VALUE, FILE),
	    { { C(file), 2 } } },
	{ "negative size", BADREC(FILE, VALUE, FILE),
	    { { F(size), 1ULL << 63 } } },
	{ "size in the last block", BADREC(FILE, VALUE, FILE),
	    { { F(size), (1ULL << 63) - 4095 } } },
	{ "too many nanoseconds", BADREC(FILE, VALUE, FILE),
	    { { F(btime_ns), 1000000000 } } },
	{ "wrong number of pieces", BADREC(FILE, VALUE, FILE),
	    { { F(extents), 4 } } },
	{ "wrong number of pieces in the tree", BADREC(TREE, VALUE, FILE),
	    { { F(extents), 999 } } },
	{ "pieces of a tiny file", BADREC(TINY, VALUE, FILE),
	    { { F(extents), 1 } } },
	{ "pieces of a device", BADREC(FILE, VALUE, EXTENTS),
	    { { F(mode), 0060600 } } },
	{ "contents of a folder", BADREC(TINY, VALUE, DATA),
	    { { F(mode), 0040755 } } },

	{ "list without an end", BADREC(FILE, VALUE, EXTENTS),
	    { { E(3, at), 1ULL << 52 } } },
	{ "list with half an entry", BADREC(FILE, LEN, EXTENTS),
	    { { REC(R2, len), 71 } } },
	{ "list with 0 as the first address", BADREC(FILE, VALUE, EXTENTS),
	    { { E(0, at), 0 } } },
	{ "list that starts at 1", BADREC(FILE, VALUE, EXTENTS),
	    { { E(0, off), 1 } } },
	{ "two entries for a place", BADREC(FILE, VALUE, EXTENTS),
	    { { E(1, off), 20 } } },
	{ "entries in a wrong order", BADREC(FILE, VALUE, EXTENTS),
	    { { E(1, off), 21 } } },
	{ "too large offset", BADREC(FILE, VALUE, EXTENTS),
	    { { E(3, off), (1ULL << 51) + 1 } } },
	{ "hole with a block", BADREC(FILE, VALUE, EXTENTS),
	    { { E(1, at), 1ULL << 60 | 5 } } },
	{ "unwritten hole", BADREC(FILE, VALUE, EXTENTS),
	    { { E(1, at), 3ULL << 60 } } },
	{ "shared piece", BADREC(FILE, VALUE, EXTENTS),
	    { { E(0, at), 1ULL << 62 | 1ULL << 52 | 5000 } } },
	{ "unknown mark of a piece", BADREC(FILE, VALUE, EXTENTS),
	    { { E(0, at), 1ULL << 63 | 1ULL << 52 | 5000 } } },
	{ "more blocks than there can be", BADREC(FILE, VALUE, EXTENTS),
	    { { E(0, at), (2ULL << 52) - 9 } } },
	{ "piece in the headers", BADREC(FILE, VALUE, EXTENTS),
	    { { E(0, at), 1ULL << 52 | 32 } } },
	{ "piece at the end of the headers", BADREC(FILE, VALUE, EXTENTS),
	    { { E(0, at), 1ULL << 52 | 63 } } },
	{ "tree in the headers", BADREC(TREE, VALUE, ROOT),
	    { { T(root), 1ULL << 52 | 63 } } },
	{ "tree without a height", BADREC(TREE, VALUE, ROOT),
	    { { T(height), 0 } } },
	{ "tree with height 9", BADREC(TREE, VALUE, ROOT),
	    { { T(height), 9 } } },
	{ "another tree", BADREC(TREE, VALUE, ROOT), { { T(type), 2 } } },
	{ "empty tree", BADREC(TREE, VALUE, ROOT), { { T(count), 0 } } },
	{ "tree with too many entries", BADREC(TREE, VALUE, ROOT),
	    { { T(count), 1ULL << 60 }, { F(extents), 1ULL << 60 } } },
	{ "tree on no volume", BADREC(TREE, VALUE, ROOT),
	    { { T(root), 777 } } },
	{ "short root", BADREC(TREE, LEN, ROOT), { { REC(R2, len), 31 } } },
	{ "index of a file", BADREC(FOLDER, VALUE, INDEX),
	    { { F(mode), 0100644 } } },
	{ "index in the next cell", BADREC(NEXT, PLACE, INDEX),
	    { { REC(R1, type), 12 } } },
	{ "two indexes", BADREC(FOLDER, PLACE, INDEX),
	    { { REC(R2, type), 12 }, { T(type), 2 }, { T(hash), 1 } } },
	{ "short index", BADREC(FOLDER, LEN, INDEX),
	    { { REC(INDEX, len), 31 } } },
	{ "index that is a map", BADREC(FOLDER, VALUE, INDEX),
	    { { X(type), 1 } } },
	{ "index without a hash", BADREC(FOLDER, VALUE, INDEX),
	    { { X(hash), 0 } } },
	{ "unknown state of an index", BADREC(FOLDER, VALUE, INDEX),
	    { { X(state), 2 } } },
	{ "index with something in the spare bytes", OK(FOLDER),
	    { { IN(INDEX, advfs5_root_t, spare[0]), 1 },
	      { IN(INDEX, advfs5_root_t, spare[3]), 1 } } },
	{ "index with an unknown hash, and a wrong number of pieces",
	    BADREC(FOLDER, VALUE, FILE),
	    { { X(hash), 2 }, { REC(R2, type), 77 }, { REC(R2, unknown), 2 },
	      { F(extents), 9 } } },
	{ "index with 7 levels", BADREC(FOLDER, VALUE, INDEX),
	    { { X(height), 7 } } },
	{ "index without a height", BADREC(FOLDER, VALUE, INDEX),
	    { { X(height), 0 } } },
	{ "index with names, but no root", BADREC(FOLDER, VALUE, INDEX),
	    { { X(root), 0 } } },
	{ "index with a root, but no names", BADREC(FOLDER, VALUE, INDEX),
	    { { X(count), 0 } } },
	{ "index with too many names", BADREC(FOLDER, VALUE, INDEX),
	    { { X(count), ~0ULL } } },
	{ "index on no volume", BADREC(FOLDER, VALUE, INDEX),
	    { { X(root), 888 } } },
	{ "no contents", BADREC(TINY, LEN, DATA), { { REC(R2, len), 16 },
	    { C(used), 184 } } },
	{ "contents behind 4 KiB", BADREC(TINY, VALUE, DATA),
	    { { R2 + 8, 4, 4084 } } },
	{ "contents far behind 4 KiB", BADREC(TINY, VALUE, DATA),
	    { { R2 + 8, 4, 0xFFFFFFF8U } } },

	{ "attribute without contents at the end of the cell",
	    BADREC(NEXT, LEN, ATTR), { { REC(R1, type), 77 },
	    { REC(R1, len), 448 }, { REC(R1 + 448, type), 5 },
	    { REC(R1 + 448, len), 8 }, { REC(R1 + 448, version), 1 },
	    { C(used), 456 } } },
	{ "name space 0", BADREC(FILE, VALUE, ATTR),
	    { { A(FATTR, space), 0 } } },
	{ "name space 6", BADREC(FILE, VALUE, ATTR),
	    { { A(FATTR, space), 6 } } },
	{ "access list with a name", BADREC(FILE, VALUE, ATTR),
	    { { A(FATTR, space), 4 } } },
	{ "attribute without a name", BADREC(FILE, VALUE, ATTR),
	    { { A(FATTR, name_len), 0 } } },
	{ "too long name", BADREC(FILE, LEN, ATTR),
	    { { A(FATTR, name_len), 17 } } },
	{ "zero in the name", BADREC(FILE, VALUE, ATTR),
	    { { A(FATTR, name_len), 6 } } },
	{ "name that goes on", BADREC(FILE, VALUE, ATTR),
	    { { A(FATTR, name_len), 4 } } },
	{ "unknown mark of an attribute", BADREC(FILE, VALUE, ATTR),
	    { { A(FATTR, flags), 2 } } },
	{ "too long value", BADREC(TINY, VALUE, ATTR),
	    { { A(TATTR, value_len), 65537 } } },
	{ "too many bytes of the value", BADREC(FILE, LEN, ATTR),
	    { { A(FATTR, value_len), 2 } } },
	{ "value that does not go on", BADREC(TINY, LEN, ATTR),
	    { { C(next), 0 } } },
	{ "value that goes on in front of a record", BADREC(FILE, LEN, ATTR),
	    { { A(FATTR, value_len), 4 } } },

	{ "value without a list", BADREC(LONG, LEN, ATTR),
	    { { REC(R2, len), 32 }, { C(used), 200 } } },
	{ "list of a value with half an entry", BADREC(LONG, LEN, ATTR),
	    { { REC(R2, len), 72 }, { C(used), 240 } } },
	{ "list of a value without an end", BADREC(LONG, LEN, ATTR),
	    { { A(R2, value_len), 65536 }, { L(2, at), 1ULL << 52 | 900 } } },
	{ "list of a value with only an end", BADREC(LONG, VALUE, ATTR),
	    { { REC(R2, len), 48 }, { C(used), 216 }, { L(0, at), 0 } } },
	{ "list for a longer value", BADREC(LONG, VALUE, ATTR),
	    { { A(R2, value_len), 8192 } } },
	{ "list for a shorter value", BADREC(LONG, VALUE, ATTR),
	    { { A(R2, value_len), 12289 } } },
	{ "hole in a value", BADREC(LONG, VALUE, ATTR),
	    { { L(1, at), ADVFS5_EXT_HOLE } } },
	{ "unwritten value", BADREC(LONG, VALUE, ATTR),
	    { { L(1, at), ADVFS5_EXT_UNWRITTEN | 1ULL << 52 | 900 } } },
	{ "value on no volume", BADREC(LONG, VALUE, ATTR),
	    { { L(1, at), 9 } } },
	{ "list of a value that starts at 1", BADREC(LONG, VALUE, ATTR),
	    { { L(0, off), 1 } } },
	{ "too large tiny file", BADREC(TINY, VALUE, DATA),
	    { { F(size), 4097 } } },
	{ "contents twice", BADREC(TINY, VALUE, DATA), { { C(used), 224 },
	    { REC(TATTR, type), 4 }, { REC(TATTR, len), 24 },
	    { TATTR + 8, 8, 12 }, { F(size), 21 } } },
	{ "second contents behind the size", BADREC(TINY, VALUE, DATA),
	    { { C(used), 224 }, { REC(TATTR, type), 4 },
	      { REC(TATTR, len), 24 }, { TATTR + 8, 8, 2000 },
	      { F(size), 21 } } },
	{ "value that needs blocks", BADREC(TINY, VALUE, ATTR),
	    { { A(TATTR, value_len), 1025 } } },
	{ "more contents than the size", BADREC(TINY, VALUE, DATA),
	    { { F(size), 12 } } },

	{ "fileset without a name", BADREC(DIRECTORY, VALUE, FILESET),
	    { { FSET + 8, 8, 0 } } },
	{ "bytes after the name", BADREC(DIRECTORY, VALUE, FILESET),
	    { { FSET + 8 + 63, 1, 'x' } } },
	{ "record of volume 1 on volume 2", BADREC(VOLUME, VALUE, VOLUME),
	    { { IN(R1, advfs5_volume_t, vd_index), 1 } } },
	{ "volume without a member number", BADREC(VOLUME, VALUE, VOLUME),
	    { { IN(R1, advfs5_volume_t, member), 0 } } },
	{ "filesystem without volumes", BADREC(FS, VALUE, FS),
	    { { IN(R1, advfs5_fs_t, nr_vols), 0 } } },
	{ "bytes after the name of the filesystem", BADREC(FS, VALUE, FS),
	    { { R1 + 8 + 24 + 63, 1, 'x' } } },
	{ "impossible number of the first entry", BADREC(FS, VALUE, VOLS),
	    { { C(kind), 2 }, { C(place), 1 }, { REC(R1, type), 77 },
	      { VOLS + 8, 2, 2 }, { V(0, vd_index), 2 },
	      { V(1, vd_index), 3 } } },
	{ "table that starts in the next cell", BADREC(FS, VALUE, VOLS),
	    { { C(kind), 2 }, { C(place), 1 }, { REC(R1, type), 77 } } },
	{ "table without entries", BADREC(FS, LEN, VOLS),
	    { { VOLS + 10, 2, 0 } } },
	{ "table with too few entries", BADREC(FS, LEN, VOLS),
	    { { VOLS + 10, 2, 3 } } },
	{ "volume twice in the table", BADREC(FS, VALUE, VOLS),
	    { { V(1, vd_index), 1 } } },
	{ "volume 256 in the table", BADREC(FS, VALUE, VOLS),
	    { { V(1, vd_index), 256 } } },
	{ "table without volume 1", BADREC(FS, VALUE, VOLS),
	    { { V(0, vd_index), 0 }, { V(1, vd_index), 0 } } },
	{ "table that starts with volume 2", BADREC(FS, VALUE, VOLS),
	    { { V(0, vd_index), 2 }, { V(1, vd_index), 3 } } },
	{ "volume 1 in a later part", BADREC(FS, VALUE, VOLS),
	    { { VOLS + 8, 2, 11 } } },
	{ "unknown state of a volume", BADREC(FS, VALUE, VOLS),
	    { { V(1, state), 4 } } },
	{ "volume of 0 blocks", BADREC(FS, VALUE, VOLS),
	    { { V(1, blk_cnt), 0 } } },
	{ "volume of too many blocks", BADREC(FS, VALUE, VOLS),
	    { { V(1, blk_cnt), (1ULL << 52) + 1 } } },
	{ "volume 1 that is being added", BADREC(FS, VALUE, VOLS),
	    { { V(0, state), 2 } } },
	{ "member number twice", BADREC(FS, VALUE, VOLS),
	    { { V(1, member), 1 } } },
	{ "member number that is still to come", BADREC(FS, VALUE, VOLS),
	    { { V(1, member), 5 } } },
	{ "fewer volumes than there should be", BADREC(FS, VALUE, VOLS),
	    { { FSNR, 3 } } },
	{ "more volumes than there should be", BADREC(FS, VALUE, VOLS),
	    { { FSNR, 1 } } },
	{ "a next cell without volumes", BADREC(FS, VALUE, VOLS),
	    { { C(next), 1ULL << 52 | 9 << 7 } } },
	{ "table of 7 bytes", BADREC(FS, LEN, VOLS),
	    { { REC(VOLS, len), 15 }, { C(used), 152 } } },
	{ "table with 12 entries", BADREC(FS, LEN, VOLS),
	    { { VOLS + 10, 2, 12 } } },
	{ "table without a member number", BADREC(FS, VALUE, VOLS),
	    { { V(1, member), 0 } } },
};

/* What may be done with a file */
struct cell5_access_vector {
	enum cell5_base		base;
	enum advfs5_access	want;
	struct cell5_change	change[CELL5_CHANGES];
};

static const struct cell5_access_vector cell5_access_vectors[] = {
	{ CELL5_FILE, ADVFS5_READ_WRITE, { ANY } },
	{ CELL5_FS, ADVFS5_READ_WRITE, { ANY } },
	{ CELL5_FILE, ADVFS5_REFUSE, { { REC(FATTR, type), 77 } } },
	{ CELL5_FILE, ADVFS5_READ_ONLY, { { REC(FATTR, type), 77 },
	    { REC(FATTR, unknown), 1 } } },
	{ CELL5_FILE, ADVFS5_READ_WRITE, { { REC(FATTR, type), 77 },
	    { REC(FATTR, unknown), 2 } } },
	{ CELL5_FILE, ADVFS5_REFUSE, { { REC(FATTR, type), 77 },
	    { REC(FATTR, unknown), 3 } } },
	{ CELL5_FILE, ADVFS5_REFUSE, { { REC(R1, version), 2 } } },
	{ CELL5_FILE, ADVFS5_REFUSE, { { REC(FATTR, type), 77 },
	    { REC(FATTR, unknown), 5 } } },
	{ CELL5_FILE, ADVFS5_REFUSE, { { REC(FATTR, type), 77 },
	    { REC(FATTR, unknown), 6 } } },
	{ CELL5_FILE, ADVFS5_READ_WRITE, { { REC(FATTR, version), 2 },
	    { REC(FATTR, unknown), 2 } } },
	/* Without these the file cannot be used, whatever they say */
	{ CELL5_FILE, ADVFS5_REFUSE, { { REC(R1, version), 2 },
	    { REC(R1, unknown), 2 } } },
	{ CELL5_FILE, ADVFS5_REFUSE, { { REC(R2, version), 2 },
	    { REC(R2, unknown), 2 } } },
	{ CELL5_TREE, ADVFS5_REFUSE, { { REC(R2, version), 2 },
	    { REC(R2, unknown), 1 } } },
	{ CELL5_TINY, ADVFS5_REFUSE, { { REC(R2, version), 2 },
	    { REC(R2, unknown), 2 } } },
	{ CELL5_DIRECTORY, ADVFS5_REFUSE, { { REC(FSET, version), 2 },
	    { REC(FSET, unknown), 2 } } },
	/* The stricter one counts */
	{ CELL5_FILE, ADVFS5_REFUSE, { { REC(R2, version), 2 },
	    { REC(FATTR, type), 0 }, { REC(FATTR, unknown), 1 } } },
	{ CELL5_FILE, ADVFS5_READ_ONLY, { { F(flags), 0x80 } } },
	{ CELL5_DIRECTORY, ADVFS5_READ_WRITE,
	    { { IN(FSET, advfs5_fileset_t, flags), 15 } } },
	{ CELL5_DIRECTORY, ADVFS5_REFUSE,
	    { { IN(FSET, advfs5_fileset_t, flags), 16 } } },
	{ CELL5_DIRECTORY, ADVFS5_REFUSE,
	    { { IN(FSET, advfs5_fileset_t, flags), 1U << 31 } } },
	/* Only an index with a known hash can be kept up */
	{ CELL5_FOLDER, ADVFS5_READ_WRITE, { ANY } },
	{ CELL5_FOLDER, ADVFS5_READ_ONLY, { { X(hash), 2 } } },
	/* In fixed cells that is never harmless */
	{ CELL5_FS, ADVFS5_REFUSE, { { REC(VOLS, version), 2 },
	    { REC(VOLS, unknown), 2 } } },
	{ CELL5_FS, ADVFS5_REFUSE, { { REC(VOLS, type), 77 },
	    { REC(VOLS, unknown), 2 } } },
	{ CELL5_VOLUME, ADVFS5_REFUSE, { { REC(R1 + 72, type), 77 },
	    { REC(R1 + 72, unknown), 2 } } },
	/* The check finds that too, but this does not read behind the cell */
	{ CELL5_FILE, ADVFS5_READ_ONLY, { { REC(R1, type), 77 },
	    { REC(R1, unknown), 2 }, { REC(R1, len), 448 },
	    { REC(R1 + 448, type), 1 }, { REC(R1 + 448, len), 8 },
	    { REC(R1 + 448, version), 1 }, { C(used), 456 } } },
};

#undef C
#undef F
#undef E
#undef T
#undef FSNR
#undef L
#undef A
#undef V
#undef R1
#undef R2
#undef FATTR
#undef TATTR
#undef FSET
#undef INDEX
#undef X
#undef VOLS
#undef REC
#undef IN
#undef OK
#undef BAD
#undef BADREC

/* NULL, or what is wrong. c has room for a cell. */
static inline const char *
cell5_run(const struct cell5_vector *v, advfs5_cell_t *c)
{
	const advfs5_cellrec_t *r = NULL;
	enum advfs5_cell_state state;
	uint32_t type = 99, end = 0;

	cell5_make(c, v->base);
	cell5_change((uint8_t *)c, v->change);
	state = advfs5_cell_check(c, 4096, NULL, &type);
	if (state != v->want)
		return advfs5_cell_strstate(state);
	if (type != v->type)
		return "another record";
	/* It never leaves the cell, whatever the cell says */
	while ((r = advfs5_cellrec_next(c, r)) != NULL) {
		end = (uint32_t)((const uint8_t *)r - (const uint8_t *)c) +
		    ADVFS_R16(r->len);
		if (end > sizeof(*c))
			return "a record outside of the cell";
	}
	return NULL;
}

/* Does an owner make a difference? 0, or the number of the case */
static inline int
cell5_run_owners(advfs5_cell_t *c)
{
	const struct advfs5_cell_owner right = { .fileset = 7,
		.file = 1ULL << 40, .reuse = 3, .place = 1 };
	struct advfs5_cell_owner o = right;
	uint32_t type;

	cell5_make(c, CELL5_NONE);
	if (advfs5_cell_check(c, 4096, &o, &type) != ADVFS5_CELL_IS_FREE)
		return 1;
	cell5_make(c, CELL5_NEXT);
	if (advfs5_cell_check(c, 4096, &o, &type) != ADVFS5_CELL_OK)
		return 2;
	o.fileset++;
	if (advfs5_cell_check(c, 4096, &o, &type) != ADVFS5_CELL_OWNER)
		return 3;
	o = right;
	o.file++;
	if (advfs5_cell_check(c, 4096, &o, &type) != ADVFS5_CELL_OWNER)
		return 4;
	o = right;
	o.reuse++;
	if (advfs5_cell_check(c, 4096, &o, &type) != ADVFS5_CELL_OWNER)
		return 5;
	o = right;
	o.place++;
	if (advfs5_cell_check(c, 4096, &o, &type) != ADVFS5_CELL_PLACE)
		return 6;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Places                                                             */
/* ------------------------------------------------------------------ */

struct cell5_size_vector {
	uint32_t	blk_size, cells, files, group, quotas;
};

static const struct cell5_size_vector cell5_size_vectors[] = {
	{ 4096, 8, 248, 31744, 62 },
	{ 16384, 32, 1016, 130048, 254 },
	{ 65536, 128, 4088, 523264, 1022 },
};

/* Where the entry of a file is in the file directory */
struct cell5_file_vector {
	uint32_t	blk_size;
	uint64_t	file, blk;
	uint32_t	entry;
};

static const struct cell5_file_vector cell5_file_vectors[] = {
	{ 4096, 2, 1, 2 },
	{ 4096, 247, 1, 247 },
	{ 4096, 248, 2, 0 },
	/* The last block of the first group, and the first of the second */
	{ 4096, 248ULL * 31743 - 1, 31743, 247 },
	{ 4096, 248ULL * 31743, 31745, 0 },
	{ 4096, 248ULL * 31743 * 2, 63489, 0 },
	{ 65536, 4088ULL * 523263, 523265, 0 },
	/* ~0 is 248 * 74382032555280450 + 15, and that is 31743 *
	 * 2343257806611 + 27477 */
	{ 4096, ~0ULL, 74382032555280450ULL + 2343257806611ULL + 1, 15 },
};

/* 0, or the line of what is wrong */
static inline int
cell5_run_places(void)
{
	const uint32_t ns = sizeof(cell5_size_vectors) /
	    sizeof(cell5_size_vectors[0]);
	const uint32_t nf = sizeof(cell5_file_vectors) /
	    sizeof(cell5_file_vectors[0]);
	struct advfs5_cell_pos pos;
	uint32_t i, entry;

	for (i = 0; i < ns; i++) {
		const struct cell5_size_vector *v = &cell5_size_vectors[i];
		uint64_t last;

		if (advfs5_cells_per_blk(v->blk_size) != v->cells ||
		    advfs5_per_blk(v->blk_size, 16) != v->files ||
		    advfs5_per_blk(v->blk_size, 64) != v->quotas ||
		    advfs5_group_blks(v->blk_size) != v->group)
			return __LINE__;
		if (!advfs5_is_map(v->blk_size, 0) ||
		    advfs5_is_map(v->blk_size, 1) ||
		    advfs5_is_map(v->blk_size, v->group - 1) ||
		    !advfs5_is_map(v->blk_size, 5ULL * v->group))
			return __LINE__;
		last = advfs5_cell_addr(255, (1ULL << 45) - 1, v->cells - 1);
		if (!advfs5_cell_pos(v->blk_size, last, &pos) ||
		    pos.vd != 255 || pos.blk != (1ULL << 45) - 1 ||
		    pos.cell != v->cells - 1)
			return __LINE__;
		if (v->cells < 128 && advfs5_cell_pos(v->blk_size, last + 1,
		    &pos))
			return __LINE__;
	}
	for (i = 0; i < nf; i++) {
		const struct cell5_file_vector *v = &cell5_file_vectors[i];

		if (advfs5_filenum_blk(v->blk_size, v->file, &entry) !=
		    v->blk || entry != v->entry)
			return __LINE__;
	}
	if (advfs5_cell_addr(1, 1, 5) != (1ULL << 52 | 1 << 7 | 5) ||
	    advfs5_cell_addr(0, 1, 5) || advfs5_cell_addr(256, 1, 5) ||
	    advfs5_cell_addr(1, 1ULL << 45, 5) || advfs5_cell_addr(1, 1, 128))
		return __LINE__;
	for (i = 4096; i <= 65536; i *= 4) {
		advfs5_extent_t e = { .off = 0,
			.at = ADVFS_W64(ADVFS5_EXT_HOLE) };
		struct advfs5_extent x;
		uint32_t rest;
		const uint64_t all = advfs_div64(1ULL << 63, i, &rest);

		/* 2^63 bytes, and no more */
		if (!advfs5_extent_get(&e, all, i, &x) || x.len != all ||
		    advfs5_extent_get(&e, all + 1, i, &x))
			return __LINE__;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Folders                                                            */
/* ------------------------------------------------------------------ */

struct folder5_vector {
	const char			*name;
	bool				later;	/* not the first block */
	enum advfs5_folder_state	want;
	uint32_t			at;
	struct cell5_change		change[CELL5_CHANGES];
};

#define D(at, field)	(unsigned int)((at) + \
			offsetof(advfs5_dirent_t, field)), \
			SIZE(advfs5_dirent_t, field)
/* "." at 144 and ".." at 168, only in the first block */
#define E3		192		/* a file "hello.c" */
#define E4		216		/* free, 64 bytes */
#define E5		280		/* a folder "x", up to the end */
#define NAME		16

static const struct folder5_vector folder5_vectors[] = {
	{ "first block", false, ADVFS5_FOLDER_OK, 0, { ANY } },
	{ "later block", true, ADVFS5_FOLDER_OK, 0, { ANY } },
	{ "largest entry", false, ADVFS5_FOLDER_OK, 0,
	    { { E3 + NAME + 7, 1, 'c' }, { D(E3, name_len), 8 } } },
	{ "name that is not UTF-8", false, ADVFS5_FOLDER_OK, 0,
	    { { E3 + NAME, 1, 0xFF } } },
	{ "name with three dots", false, ADVFS5_FOLDER_OK, 0,
	    { { E3 + NAME, 8, 0x2E2E2E }, { D(E3, name_len), 3 } } },

	{ "length 0", false, ADVFS5_FOLDER_LEN, E3, { { D(E3, len), 0 } } },
	{ "length 8", false, ADVFS5_FOLDER_LEN, E4, { { D(E4, len), 8 } } },
	{ "length 20", false, ADVFS5_FOLDER_LEN, E3, { { D(E3, len), 20 } } },
	{ "over the end", false, ADVFS5_FOLDER_LEN, E5,
	    { { D(E5, len), 4096 - E5 + 8 } } },
	{ "8 bytes are left", false, ADVFS5_FOLDER_LEN, 4088,
	    { { D(E5, len), 4096 - E5 - 8 } } },
	{ "free with a name", false, ADVFS5_FOLDER_FREE, E4,
	    { { D(E4, name_len), 1 } } },
	{ "free with a type", false, ADVFS5_FOLDER_FREE, E4,
	    { { D(E4, type), 8 } } },
	{ "no name", false, ADVFS5_FOLDER_NAME, E3,
	    { { D(E3, name_len), 0 } } },
	{ "too long name", false, ADVFS5_FOLDER_NAME, E3,
	    { { D(E3, name_len), 9 } } },
	{ "slash", false, ADVFS5_FOLDER_NAME, E3,
	    { { E3 + NAME + 6, 1, '/' } } },
	{ "zero", false, ADVFS5_FOLDER_NAME, E3, { { E3 + NAME, 1, 0 } } },
	{ "type 0", false, ADVFS5_FOLDER_TYPE, E3, { { D(E3, type), 0 } } },
	{ "type 14", false, ADVFS5_FOLDER_TYPE, E3, { { D(E3, type), 14 } } },
	{ "no .", false, ADVFS5_FOLDER_DOTS, 144,
	    { { 144 + NAME, 1, 'a' } } },
	{ "nothing but .", false, ADVFS5_FOLDER_DOTS, 0,
	    { { D(144, len), 4096 - 144 } } },
	{ ". is another folder", false, ADVFS5_FOLDER_DOTS, 144,
	    { { D(144, file), 5 } } },
	{ ". is an older folder", false, ADVFS5_FOLDER_DOTS, 144,
	    { { D(144, reuse), 5 } } },
	{ ".. is a file", false, ADVFS5_FOLDER_DOTS, 168,
	    { { D(168, type), 8 } } },
	{ ".. twice", false, ADVFS5_FOLDER_DOTS, E3,
	    { { E3 + NAME, 8, 0x2E2E }, { D(E3, name_len), 2 } } },
	{ ". in a later block", true, ADVFS5_FOLDER_DOTS, 144,
	    { { 144 + NAME, 8, '.' }, { D(144, name_len), 1 } } },
	{ "padding that is not zero", false, ADVFS5_FOLDER_NAME, E3,
	    { { E3 + NAME + 7, 1, 1 } } },
	{ "another name of the root folder", false, ADVFS5_FOLDER_FILE, E5,
	    { { D(E5, file), 2 } } },
	{ "name of a quota file", false, ADVFS5_FOLDER_FILE, E3,
	    { { D(E3, file), 3 } } },
	{ "name of file 15", false, ADVFS5_FOLDER_FILE, E3,
	    { { D(E3, file), 15 } } },
	{ ".. is a quota file", false, ADVFS5_FOLDER_FILE, 168,
	    { { D(168, file), 3 } } },
	{ "8 bytes are left with the length of an entry", false,
	    ADVFS5_FOLDER_LEN, 4088, { { D(E5, len), 4096 - E5 - 8 },
	    { 4088, 8, 1 } } },
	{ "largest is too small", false, ADVFS5_FOLDER_LARGEST, 0,
	    { { 128, 2, 56 } } },
	{ "largest is too large", false, ADVFS5_FOLDER_LARGEST, 0,
	    { { 128, 2, 72 } } },
};

#undef D
#undef E3
#undef E4
#undef E5
#undef NAME
#undef ANY
#undef SIZE

/* Put an entry of len bytes at off, a free one without a name. Returns the place
 * after it. */
static inline uint32_t
folder5_put(uint8_t *blk, uint32_t off, uint32_t len, const char *name,
    uint32_t type)
{
	advfs5_dirent_t *e = (advfs5_dirent_t *)(blk + off);

	memset(e, 0, sizeof(*e));
	e->len = ADVFS_W16((uint16_t)len);
	if (name) {
		e->file = ADVFS_W64(100 + off);
		e->reuse = ADVFS_W32(1);
		e->name_len = (uint8_t)strlen(name);
		e->type = (uint8_t)type;
		memcpy(e + 1, name, e->name_len);
	}
	return off + len;
}

/* NULL, or what is wrong. blk has 4096 bytes. */
static inline const char *
folder5_run(const struct folder5_vector *v, uint8_t *blk)
{
	const struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_FOLDER,
		.fileset = 7, .file = 1000, .reuse = 3, .pos = v->later };
	const uint8_t uuid[16] = { 1 };
	const advfs5_dirent_t *e = NULL;
	enum advfs5_folder_state state;
	uint32_t at = 99, off, n = 0, sum = 144;

	advfs5_blk_init(blk, 4096, uuid, advfs5_addr(1, 5), &owner);
	advfs5_folder_init(blk, 4096, v->later ? 0 : 2, 1);
	if (advfs5_folder_check(blk, 4096, &at) != ADVFS5_FOLDER_OK)
		return "a new block is wrong";
	off = v->later ? 144 : 192;
	off = folder5_put(blk, off, 24, "hello.c", ADVFS5_FT_REG);
	off = folder5_put(blk, off, 64, NULL, 0);
	folder5_put(blk, off, 4096 - off, "x", ADVFS5_FT_DIR);
	blk[128] = 64;
	blk[129] = 0;
	cell5_change(blk, v->change);

	state = advfs5_folder_check(blk, 4096, &at);
	if (state != v->want)
		return advfs5_folder_strstate(state);
	if (at != v->at)
		return "another entry";
	if (state != ADVFS5_FOLDER_OK)
		return NULL;
	while ((e = advfs5_dirent_next(blk, 4096, e)) != NULL) {
		sum += ADVFS_R16(e->len);
		n++;
	}
	return n != (v->later ? 3U : 5U) || sum != 4096 ? "wrong entries" :
	    NULL;
}

#endif /* _CELL5_VECTORS_H */
