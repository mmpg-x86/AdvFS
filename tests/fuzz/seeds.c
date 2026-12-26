/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * seeds.c -- make the inputs in corpus/ that the fuzzers begin with
 *
 * usage: seeds <directory> [image...]
 *
 * Takes the header, cells and folder blocks of images of version 5 that mkfs_advfs has
 * made, and adds what a new volume does not have: files with pieces, attributes and
 * tiny contents, folders with names, blocks of trees. The same images always give the
 * same files.
 */

#include <errno.h>
#include <sys/stat.h>

#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"
#include "advfs5_crc.h"
#include "advfs5_folder.h"
#include "advfs5_hdr.h"
#include "advfs5_index.h"
#include "fuzz.h"

#define SIZE	4096U

static const char *top;
static const uint8_t uuid[16] = { 5 };

static void
save(const char *fuzzer, const char *name, const void *head, size_t n,
    const void *data, size_t len)
{
	char path[512];
	FILE *f;

	(void)snprintf(path, sizeof(path), "%s/%s", top, fuzzer);
	FUZZ_CHECK(mkdir(path, 0755) == 0 || errno == EEXIST);
	(void)snprintf(path, sizeof(path), "%s/%s/%s", top, fuzzer, name);
	f = fopen(path, "wb");
	FUZZ_CHECK(f != NULL);
	FUZZ_CHECK(fwrite(head, 1, n, f) == n && fwrite(data, 1, len, f) == len);
	FUZZ_CHECK(fclose(f) == 0);
}

static void
save_each(const char *name, const advfs5_cell_t *c, uint32_t bs)
{
	uint8_t mix[1 + sizeof(*c)] = { 0x40 };
	char other[64];

	mix[0] |= bs == 65536 ? 7 : bs == 16384 ? 6 : 0;
	memcpy(mix + 1, c, sizeof(*c));
	(void)snprintf(other, sizeof(other), "each-%s", name);
	save("cell", other, mix, sizeof(mix), mix, 0);
}

/* A cell, and a few changes of it */
static void
save_cell(const char *name, const advfs5_cell_t *c)
{
	static const uint8_t more[] = { 0, 20, 0, 5, 2, 0, 0, 1, 1, 3, 0, 0, 0 };
	static const uint8_t hits[] = { 1, 0, 3, 9, 1, 1, 30, 132, 0, 12, 128,
		2, 50, 130 };
	uint8_t mix[1 + sizeof(*c)] = { 0 };
	char other[64];
	uint32_t type;

	FUZZ_CHECK(advfs5_cell_check(c, SIZE, NULL, &type) == ADVFS5_CELL_OK);
	memcpy(mix + 1, c, sizeof(*c));
	save("cell", name, mix, sizeof(mix), more, sizeof(more));
	/* The same with other numbers in it */
	mix[0] = 0x10;
	(void)snprintf(other, sizeof(other), "other-%s", name);
	save("cell", other, mix, sizeof(mix), hits, sizeof(hits));
	/* And with each number a little larger and smaller */
	save_each(name, c, SIZE);
}

/* Add names, take some out, and give one another file */
static const uint8_t names[] = { 2, 9, 4, 200, 1, 4, 1, 0, 3, 3, 0, 5, 6, 60, 1, 0, 3,
	8, 254, 2, 9 };

static void
save_folder(const char *name, const uint8_t *blk)
{
	const advfs5_blk_t *h = (const advfs5_blk_t *)blk;
	const uint32_t start = sizeof(*h) + sizeof(advfs5_folder_t);
	uint8_t data[SIZE + sizeof(names)];
	const advfs5_dirent_t *e = NULL, *last = NULL;
	uint32_t len, at;
	uint8_t head[7];

	FUZZ_CHECK(advfs5_folder_check(blk, SIZE, &at) == ADVFS5_FOLDER_OK);
	while ((e = advfs5_dirent_next(blk, SIZE, e)) != NULL)
		last = e;
	/* The free entry at the end comes back by itself */
	len = (uint32_t)((const uint8_t *)last - blk) - start;
	head[0] = 0;
	head[1] = (uint8_t)ADVFS_R64(h->pos);
	head[2] = (uint8_t)ADVFS_R64(h->file);
	head[3] = (uint8_t)(ADVFS_R64(h->file) >> 8);
	head[4] = (uint8_t)ADVFS_R32(h->reuse);
	head[5] = (uint8_t)len;
	head[6] = (uint8_t)(len >> 8);
	memcpy(data, blk + start, len);
	memcpy(data + len, names, sizeof(names));
	save("folder", name, head, sizeof(head), data, len + sizeof(names));
}

/* ------------------------------------------------------------------ */
/* From an image                                                      */
/* ------------------------------------------------------------------ */

static void
image(const char *path, uint32_t nr)
{
	static const uint8_t no_marks;
	/* A wrong byte, and then other numbers in the fields */
	static const uint8_t more[] = { 60, 0, 9, 3, 0, 0x83, 0x80, 13, 1,
		0x91, 3, 0, 5, 0, 0x36, 14, 0, 0x36 };
	uint8_t data[1 + sizeof(advfs5_hdr_t)];
	uint8_t *blk = fuzz_alloc(SIZE);
	uint32_t n, cells = 0, folders = 0;
	FILE *f = fopen(path, "rb");
	advfs5_hdr_t h;
	char name[64];
	uint64_t i;

	if (f == NULL) {
		perror(path);
		exit(1);
	}
	FUZZ_CHECK(fseek(f, ADVFS5_HDR_POS, SEEK_SET) == 0 &&
	    fread(&h, sizeof(h), 1, f) == 1);
	FUZZ_CHECK(advfs5_hdr_check(&h, ADVFS5_HDR_POS) == ADVFS5_HDR_OK);
	(void)snprintf(name, sizeof(name), "mkfs-%u", nr);
	memcpy(data, &no_marks, 1);
	memcpy(data + 1, &h, sizeof(h));
	save("hdr", name, data, sizeof(data), more, sizeof(more));
	/* The rest is the same for other sizes of blocks */
	for (i = ADVFS5_RESERVED / SIZE; ADVFS_R32(h.blk_size) == SIZE &&
	    i < ADVFS_R64(h.blk_cnt); i++) {
		const advfs5_blk_t *b = (const advfs5_blk_t *)blk;

		FUZZ_CHECK(fseek(f, (long)(i * SIZE), SEEK_SET) == 0);
		if (fread(blk, SIZE, 1, f) != 1)
			break;
		if (advfs5_blk_check(blk, SIZE, h.meta_uuid, advfs5_addr(1, i),
		    NULL) != ADVFS5_BLK_OK || i == ADVFS_R64(h.meta_copy))
			continue;
		if (ADVFS_R32(b->magic) == ADVFS5_BLK_FOLDER) {
			(void)snprintf(name, sizeof(name), "mkfs-%u-%u", nr,
			    folders++);
			save_folder(name, blk);
		}
		if (ADVFS_R32(b->magic) != ADVFS5_BLK_CELLS)
			continue;
		for (n = 0; n < advfs5_cells_per_blk(SIZE); n++) {
			const advfs5_cell_t *c = (const advfs5_cell_t *)
			    (b + 1) + n;

			if (c->kind == ADVFS5_CELL_FREE)
				continue;
			(void)snprintf(name, sizeof(name), "mkfs-%u-%u", nr,
			    cells++);
			save_cell(name, c);
		}
	}
	fclose(f);
	free(blk);
}

/* ------------------------------------------------------------------ */
/* What a new volume does not have                                    */
/* ------------------------------------------------------------------ */

static advfs5_file_t *
new_file(advfs5_cell_t *c, uint32_t type, uint64_t extents)
{
	const struct advfs5_cell_owner owner = { .fileset = 1, .file = 20,
		.reuse = 1 };
	advfs5_file_t *f;

	advfs5_cell_init(c, &owner);
	f = advfs5_cellrec_add(c, ADVFS5_CR_FILE, sizeof(*f));
	f->mode = ADVFS_W16((uint16_t)(type << ADVFS5_FT_SHIFT | 0644));
	f->nlink = ADVFS_W32(1U);
	f->size = ADVFS_W64(100ULL);
	f->extents = ADVFS_W64(extents);
	return f;
}

static void
put_attr(advfs5_cell_t *c, const char *key, uint32_t value, uint32_t here,
    bool blks)
{
	const uint32_t n = (uint32_t)strlen(key), pad = (n + 7) & ~7U;
	advfs5_attr_t *a = advfs5_cellrec_add(c, ADVFS5_CR_ATTR,
	    (uint32_t)sizeof(*a) + pad + here);
	advfs5_extent_t *e = (advfs5_extent_t *)((uint8_t *)(a + 1) + pad);

	FUZZ_CHECK(a != NULL);
	a->space = ADVFS5_ATTR_USER;
	a->name_len = (uint8_t)n;
	a->value_len = ADVFS_W32(value);
	memcpy(a + 1, key, n);
	if (blks) {
		a->flags = ADVFS_W16(ADVFS5_ATTR_BLKS);
		e[0].at = ADVFS_W64(advfs5_addr(1, 900));
		e[1].off = ADVFS_W64((uint64_t)(value + SIZE - 1) / SIZE);
	}
}

/* Numbers as large as they can be */
static void
most(void)
{
	struct advfs5_cell_owner owner = { .fileset = ADVFS5_MAX_FILESET,
		.file = ADVFS5_FILE_PRJQUOTA };
	advfs5_cell_t c;
	advfs5_file_t *f = new_file(&c, ADVFS5_FT_LNK, 0);
	advfs5_part_t *p;
	advfs5_extent_t *e;
	advfs5_fileset_t *set;
	advfs5_attr_t *a;
	advfs5_root_t *r;
	uint32_t i;

	/* Contents up to the end, and a cell that is full */
	f->size = ADVFS_W64((uint64_t)ADVFS5_DATA_MAX);
	f->atime_ns = f->mtime_ns = f->ctime_ns = f->btime_ns =
	    ADVFS_W32(999999999U);
	c.fileset = ADVFS_W64(owner.fileset);
	c.file = ADVFS_W64(owner.file);
	p = advfs5_cellrec_add(&c, ADVFS5_CR_DATA, sizeof(*p) + 100);
	p->off = ADVFS_W32(ADVFS5_DATA_MAX - 100);
	put_attr(&c, "k", SIZE / 4, advfs5_cell_room(&c) - 24, false);
	c.next = ADVFS_W64(advfs5_cell_addr(255, 2, 7));
	save_cell("most-data", &c);

	/* The list of a value goes on in the next cell */
	(void)new_file(&c, ADVFS5_FT_LNK, 0);
	put_attr(&c, "", ADVFS5_ATTR_MAX_VALUE, 48, true);
	a = (advfs5_attr_t *)(void *)(uintptr_t)
	    advfs5_cellrec_find(&c, ADVFS5_CR_ATTR);
	a->space = ADVFS5_ATTR_ACL_DEFAULT;
	e = (advfs5_extent_t *)(a + 1);
	for (i = 0; i < 3; i++) {
		e[i].off = ADVFS_W64(i * 5ULL);
		e[i].at = ADVFS_W64(advfs5_addr(1, 900 + i * 9));
	}
	c.next = ADVFS_W64(advfs5_cell_addr(1, 2, 3));
	save_cell("most-attr", &c);
	c.kind = ADVFS5_CELL_MORE;
	c.place = ADVFS_W16(65535);
	c.next = 0;
	c.used = 0;
	memset(c.recs, 0, sizeof(c.recs));
	p = advfs5_cellrec_add(&c, ADVFS5_CR_ATTR_MORE, sizeof(*p) + 50);
	p->off = ADVFS_W32(ADVFS5_ATTR_MAX_VALUE - 50);
	save_cell("most-more", &c);

	/* The largest file, at the first and at the last block of a volume */
	f = new_file(&c, ADVFS5_FT_REG, 2);
	f->size = ADVFS_W64((1ULL << 63) - SIZE);
	e = advfs5_cellrec_add(&c, ADVFS5_CR_EXTENTS, 3 * sizeof(*e));
	e[0].at = ADVFS_W64(advfs5_addr(255, ADVFS5_RESERVED / SIZE));
	e[1].off = ADVFS_W64((1ULL << 51) - 1);
	e[1].at = ADVFS_W64(advfs5_addr(1, (1ULL << 52) - 1));
	e[2].off = ADVFS_W64(1ULL << 51);
	save_cell("most-list", &c);

	(void)new_file(&c, ADVFS5_FT_DIR, ADVFS5_TREE_MAX_COUNT);
	for (i = ADVFS5_CR_ROOT; i <= ADVFS5_CR_INDEX; i += 9) {
		r = advfs5_cellrec_add(&c, i, sizeof(*r));
		r->root = ADVFS_W64(advfs5_addr(1, ADVFS5_RESERVED / SIZE));
		r->height = i == ADVFS5_CR_ROOT ? ADVFS5_TREE_MAX_HEIGHT :
		    ADVFS5_INDEX_MAX_HEIGHT;
		r->type = i == ADVFS5_CR_ROOT ? ADVFS5_TREE_EXTENTS :
		    ADVFS5_TREE_NAMES;
		r->state = i == ADVFS5_CR_ROOT ? 0 : ADVFS5_INDEX_OLD;
		r->hash = 255;
		r->count = ADVFS_W64(ADVFS5_TREE_MAX_COUNT);
	}
	save_cell("most-trees", &c);

	/* The directory of the last fileset, with the longest name */
	f = new_file(&c, ADVFS5_FT_REG, 0);
	c.fileset = 0;
	c.file = ADVFS_W64(ADVFS5_DIRECTORY_FILE(ADVFS5_MAX_FILESET));
	set = advfs5_cellrec_add(&c, ADVFS5_CR_FILESET, sizeof(*set));
	memset(set->name, 'n', sizeof(set->name));
	save_cell("most-names", &c);
}

/* Volumes of a filesystem that has all, and the cell behind it */
static void
all_volumes(void)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FS) };
	advfs5_cell_t c;
	advfs5_vols_t *t;
	advfs5_vol_t *v;
	advfs5_fs_t *f;
	uint32_t i;

	advfs5_cell_init(&c, &owner);
	f = advfs5_cellrec_add(&c, ADVFS5_CR_FS, sizeof(*f));
	f->next_member = ADVFS_W64(256ULL);
	f->nr_vols = ADVFS_W16(ADVFS5_MAX_VD);
	f->btime_ns = ADVFS_W32(999999999U);
	memset(f->name, 'n', sizeof(f->name));
	/* The room behind the first record is enough for six */
	t = advfs5_cellrec_add(&c, ADVFS5_CR_VOLS, sizeof(*t) + 6 * sizeof(*v));
	t->count = ADVFS_W16(6);
	v = (advfs5_vol_t *)(t + 1);
	for (i = 0; i < 6; i++) {
		v[i].vd_index = ADVFS_W16((uint16_t)(i == 5 ? 255 : i + 1));
		v[i].state = ADVFS_W16(i == 5 ? ADVFS5_VOL_REMOVING :
		    ADVFS5_VOL_IN_USE);
		v[i].blk_cnt = ADVFS_W64(1ULL << 52);
		v[i].member = ADVFS_W64(255ULL - i);
	}
	c.next = ADVFS_W64(advfs5_cell_addr(1, 2, 3));
	save_cell("most-volumes", &c);
	/* Only one of them is in the next cell */
	f->nr_vols = ADVFS_W16(7);
	save_each("one-is-left", &c, SIZE);

	c.kind = ADVFS5_CELL_MORE;
	c.place = ADVFS_W16(1);
	c.used = 0;
	memset(c.recs, 0, sizeof(c.recs));
	t = advfs5_cellrec_add(&c, ADVFS5_CR_VOLS, sizeof(*t) +
	    ADVFS5_VOLS_PER_REC * sizeof(*v));
	t->count = ADVFS_W16(ADVFS5_VOLS_PER_REC);
	t->first = ADVFS_W16(6);
	v = (advfs5_vol_t *)(t + 1);
	for (i = 0; i < ADVFS5_VOLS_PER_REC; i++) {
		v[i].vd_index = ADVFS_W16((uint16_t)(7 + i));
		v[i].state = ADVFS_W16(ADVFS5_VOL_IN_USE);
		v[i].blk_cnt = ADVFS_W64(1ULL);
		v[i].member = ADVFS_W64(1ULL + i);
	}
	save_cell("more-volumes", &c);
}

/* Cells with one thing wrong, or nearly wrong, that no other rule notices */
static void
nearly(void)
{
	advfs5_cell_t c;
	advfs5_fs_t *f;
	advfs5_part_t *p;
	advfs5_extent_t *e;
	advfs5_root_t *r;
	advfs5_vols_t *t;
	advfs5_vol_t *v;
	advfs5_attr_t *a;
	advfs5_cellrec_t *h;
	advfs5_volume_t *vol;
	advfs5_fileset_t *set;
	uint32_t i;

	/* No file, but a tree with one piece, and an index without names */
	(void)new_file(&c, ADVFS5_FT_DIR, 0);
	r = advfs5_cellrec_add(&c, ADVFS5_CR_ROOT, sizeof(*r));
	r->root = ADVFS_W64(advfs5_addr(2, 700));
	r->height = 1;
	r->type = ADVFS5_TREE_EXTENTS;
	r->count = ADVFS_W64(1ULL);
	save_each("one-piece", &c, SIZE);
	(void)new_file(&c, ADVFS5_FT_DIR, 0);
	r = advfs5_cellrec_add(&c, ADVFS5_CR_INDEX, sizeof(*r));
	r->type = ADVFS5_TREE_NAMES;
	r->hash = ADVFS5_HASH_SIPHASH_2_4;
	save_each("no-names", &c, SIZE);

	/* Values with a list that is empty, or has only its end or a hole */
	(void)new_file(&c, ADVFS5_FT_REG, 0);
	put_attr(&c, "key", 0, 0, false);
	c.next = ADVFS_W64(advfs5_cell_addr(1, 2, 3));
	save_each("empty-value", &c, SIZE);
	a = (advfs5_attr_t *)(void *)(uintptr_t)
	    advfs5_cellrec_find(&c, ADVFS5_CR_ATTR);
	a->flags = ADVFS_W16(ADVFS5_ATTR_BLKS);
	save_each("empty-list", &c, SIZE);
	(void)new_file(&c, ADVFS5_FT_REG, 0);
	put_attr(&c, "key", 0, 16, false);
	a = (advfs5_attr_t *)(void *)(uintptr_t)
	    advfs5_cellrec_find(&c, ADVFS5_CR_ATTR);
	a->flags = ADVFS_W16(ADVFS5_ATTR_BLKS);
	c.next = ADVFS_W64(advfs5_cell_addr(1, 2, 3));
	save_each("only-end", &c, SIZE);
	(void)new_file(&c, ADVFS5_FT_REG, 0);
	put_attr(&c, "key", 10000, 32, true);
	e = (advfs5_extent_t *)(c.recs + ADVFS_R16(c.used) - 32);
	e[0].at = ADVFS_W64(ADVFS5_EXT_HOLE);
	save_each("hole-in-value", &c, SIZE);

	/* One that is too long for its place, at a block size that has room */
	(void)new_file(&c, ADVFS5_FT_REG, 0);
	put_attr(&c, "key", ADVFS5_DATA_MAX, 100, false);
	c.next = ADVFS_W64(advfs5_cell_addr(1, ADVFS5_FIXED_BLK,
	    ADVFS5_FIXED_COUNT));
	save_each("long-value", &c, 65536);
	save_each("long-value-16k", &c, 16384);

	/* Records without all of their contents, as the last ones */
	for (i = ADVFS5_CR_EXTENTS; i <= ADVFS5_CR_VOLS; i++) {
		static const uint8_t len[] = { 0, 8, 16 };
		char name[32];
		uint32_t k;

		/* The others always have the same length */
		if (i == ADVFS5_CR_ROOT || (i > ADVFS5_CR_ATTR_MORE &&
		    i < ADVFS5_CR_VOLS))
			continue;
		for (k = 0; k < sizeof(len); k++) {
			(void)new_file(&c, ADVFS5_FT_REG, 0);
			if (i == ADVFS5_CR_ATTR_MORE || i == ADVFS5_CR_VOLS) {
				c.used = 0;
				c.kind = ADVFS5_CELL_MORE;
				c.place = ADVFS_W16(1);
			}
			if (i == ADVFS5_CR_VOLS) {
				c.fileset = 0;
				c.file = ADVFS_W64(ADVFS5_FIXED_FILE(1,
				    ADVFS5_FIXED_FS));
			}
			c.next = ADVFS_W64(advfs5_cell_addr(1, 2, 3));
			p = advfs5_cellrec_add(&c, i, len[k]);
			if (i == ADVFS5_CR_ATTR && len[k])
				((uint8_t *)p)[0] = ADVFS5_ATTR_USER;
			if (i == ADVFS5_CR_VOLS && len[k])
				((advfs5_vols_t *)(void *)p)->first =
				    ADVFS_W16(1);
			(void)snprintf(name, sizeof(name), "short-%u-%u", i,
			    len[k]);
			save_each(name, &c, SIZE);
			/* And at the very end of the cell */
			h = (advfs5_cellrec_t *)(void *)p - 1;
			(void)advfs5_cellrec_add_behind(&c, h, i, len[k]);
			memcpy((uint8_t *)p + ((len[k] + 7) & ~7U) + 8, p,
			    len[k]);
			h->type = ADVFS_W16(40);
			h->unknown = ADVFS5_UNKNOWN_KEEP;
			(void)advfs5_cellrec_resize(&c, h, len[k] +
			    advfs5_cell_room(&c) + 8);
			FUZZ_CHECK(ADVFS_R16(c.used) == ADVFS5_CELL_ROOM);
			(void)snprintf(name, sizeof(name), "end-%u-%u", i,
			    len[k]);
			save_each(name, &c, SIZE);
		}
	}
	/* A piece, its end, and half of another */
	(void)new_file(&c, ADVFS5_FT_REG, 1);
	e = advfs5_cellrec_add(&c, ADVFS5_CR_EXTENTS, 2 * sizeof(*e) + 8);
	e[0].at = ADVFS_W64(advfs5_addr(1, 900));
	e[1].off = ADVFS_W64(4ULL);
	save_each("half-piece", &c, SIZE);

	/* Two of the forms that contents can have */
	(void)new_file(&c, ADVFS5_FT_REG, 1);
	r = advfs5_cellrec_add(&c, ADVFS5_CR_ROOT, sizeof(*r));
	r->root = ADVFS_W64(advfs5_addr(2, 700));
	r->height = 1;
	r->type = ADVFS5_TREE_EXTENTS;
	r->count = ADVFS_W64(1ULL);
	p = advfs5_cellrec_add(&c, ADVFS5_CR_DATA, sizeof(*p) + 10);
	save_each("tree-and-contents", &c, SIZE);
	advfs5_cellrec_remove(&c, (advfs5_cellrec_t *)(void *)p - 1);
	e = advfs5_cellrec_add(&c, ADVFS5_CR_EXTENTS, 2 * sizeof(*e));
	e[0].at = ADVFS_W64(advfs5_addr(1, 900));
	e[1].off = ADVFS_W64(4ULL);
	save_each("tree-and-list", &c, SIZE);

	/* The second part of a value is not the first one in its cell */
	(void)new_file(&c, ADVFS5_FT_REG, 0);
	c.used = 0;
	c.kind = ADVFS5_CELL_MORE;
	c.place = ADVFS_W16(1);
	put_attr(&c, "key", 5, 5, false);
	(void)advfs5_cellrec_add(&c, ADVFS5_CR_ATTR_MORE, sizeof(*p) + 10);
	save_each("late-rest", &c, SIZE);

	/* The first cell of a filesystem begins with its second volume */
	(void)new_file(&c, ADVFS5_FT_REG, 0);
	c.fileset = 0;
	c.used = 0;
	c.file = ADVFS_W64(ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FS));
	f = advfs5_cellrec_add(&c, ADVFS5_CR_FS, sizeof(*f));
	f->next_member = ADVFS_W64(9ULL);
	f->nr_vols = ADVFS_W16(1);
	t = advfs5_cellrec_add(&c, ADVFS5_CR_VOLS, sizeof(*t) + sizeof(*v));
	t->count = t->first = ADVFS_W16(1);
	v = (advfs5_vol_t *)(t + 1);
	v->vd_index = ADVFS_W16(2);
	v->state = ADVFS_W16(ADVFS5_VOL_IN_USE);
	v->blk_cnt = v->member = ADVFS_W64(5ULL);
	save_each("no-volume-1", &c, SIZE);

	/* The first fileset, and a file that only newer code can read */
	(void)new_file(&c, ADVFS5_FT_REG, 0);
	c.fileset = 0;
	c.file = ADVFS_W64(ADVFS5_DIRECTORY_FILE(1));
	set = advfs5_cellrec_add(&c, ADVFS5_CR_FILESET, sizeof(*set));
	set->name[0] = 'n';
	save_each("first-names", &c, SIZE);
	(void)new_file(&c, ADVFS5_FT_REG, 0);
	h = (advfs5_cellrec_t *)(void *)c.recs;
	h->unknown = ADVFS5_UNKNOWN_KEEP;
	save_each("newer-file", &c, SIZE);

	/* An unknown record that a volume cannot be used without */
	(void)new_file(&c, ADVFS5_FT_REG, 0);
	c.fileset = 0;
	c.used = 0;
	c.file = ADVFS_W64(ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_VOLUME));
	vol = advfs5_cellrec_add(&c, ADVFS5_CR_VOLUME, sizeof(*vol));
	vol->vd_index = ADVFS_W16(1);
	vol->member = ADVFS_W64(1ULL);
	h = (advfs5_cellrec_t *)advfs5_cellrec_add(&c, 40, 0) - 1;
	h->unknown = ADVFS5_UNKNOWN_KEEP;
	save_each("newer-volume", &c, SIZE);
	advfs5_cellrec_remove(&c, h);
	c.file = ADVFS_W64(ADVFS5_FIXED_FILE(ADVFS5_MAX_VD,
	    ADVFS5_FIXED_VOLUME));
	vol->vd_index = ADVFS_W16(ADVFS5_MAX_VD);
	save_each("last-volume", &c, SIZE);

	/* An access list without entries */
	(void)new_file(&c, ADVFS5_FT_REG, 0);
	put_attr(&c, "", 0, 0, false);
	a = (advfs5_attr_t *)(void *)(uintptr_t)
	    advfs5_cellrec_find(&c, ADVFS5_CR_ATTR);
	a->space = ADVFS5_ATTR_ACL;
	save_each("empty-acl", &c, SIZE);
}

/* The cell of a filesystem with three volumes */
static void
volumes(void)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FS) };
	advfs5_cell_t c;
	advfs5_vols_t *t;
	advfs5_vol_t *v;
	advfs5_fs_t *f;
	uint32_t i;

	advfs5_cell_init(&c, &owner);
	f = advfs5_cellrec_add(&c, ADVFS5_CR_FS, sizeof(*f));
	f->next_member = ADVFS_W64(9ULL);
	f->nr_vols = ADVFS_W16(3);
	t = advfs5_cellrec_add(&c, ADVFS5_CR_VOLS, sizeof(*t) + 3 * sizeof(*v));
	t->count = ADVFS_W16(3);
	v = (advfs5_vol_t *)(t + 1);
	for (i = 0; i < 3; i++) {
		v[i].vd_index = ADVFS_W16((uint16_t)(1 + i * 2));
		v[i].state = ADVFS_W16(ADVFS5_VOL_IN_USE);
		v[i].blk_cnt = ADVFS_W64(5000ULL);
		v[i].member = ADVFS_W64(i + 1ULL);
	}
	save_cell("volumes", &c);
}

static void
cells(void)
{
	advfs5_cell_t c;
	advfs5_extent_t *e;
	advfs5_part_t *p;
	advfs5_root_t *r;
	uint32_t i;

	(void)new_file(&c, ADVFS5_FT_REG, 5);
	e = advfs5_cellrec_add(&c, ADVFS5_CR_EXTENTS, 6 * sizeof(*e));
	for (i = 0; i < 6; i++) {
		e[i].off = ADVFS_W64(i * 3ULL);
		e[i].at = ADVFS_W64(i == 5 ? 0 : i == 2 ? ADVFS5_EXT_HOLE :
		    advfs5_addr(1, 500 + i * 7) |
		    (i == 3 ? ADVFS5_EXT_UNWRITTEN : 0));
	}
	save_cell("list", &c);

	(void)new_file(&c, ADVFS5_FT_DIR, 300);
	for (i = ADVFS5_CR_ROOT; i <= ADVFS5_CR_INDEX; i += 9) {
		r = advfs5_cellrec_add(&c, i, sizeof(*r));
		r->root = ADVFS_W64(advfs5_addr(2, 700 + i));
		r->height = 2;
		r->type = i == ADVFS5_CR_ROOT ? ADVFS5_TREE_EXTENTS :
		    ADVFS5_TREE_NAMES;
		r->hash = i == ADVFS5_CR_ROOT ? 0 : ADVFS5_HASH_SIPHASH_2_4;
		r->count = ADVFS_W64(300ULL);
	}
	save_cell("trees", &c);

	(void)new_file(&c, ADVFS5_FT_REG, 0);
	p = advfs5_cellrec_add(&c, ADVFS5_CR_DATA, sizeof(*p) + 60);
	memset(p + 1, 'x', 60);
	p = advfs5_cellrec_add(&c, ADVFS5_CR_DATA, sizeof(*p) + 40);
	p->off = ADVFS_W32(60U);
	memset(p + 1, 'y', 40);
	put_attr(&c, "key", 5, 5, false);
	put_attr(&c, "long", 10000, 32, true);
	save_cell("tiny", &c);

	/* A value that goes on in the next cell, and an unknown record */
	(void)new_file(&c, ADVFS5_FT_LNK, 0);
	(void)advfs5_cellrec_add(&c, 40, 12);
	put_attr(&c, "goes on", 900, 100, false);
	c.next = ADVFS_W64(advfs5_cell_addr(1, 2, 3));
	save_cell("goes-on", &c);
	c.kind = ADVFS5_CELL_MORE;
	c.place = ADVFS_W16(1);
	c.next = 0;
	c.used = 0;
	memset(c.recs, 0, sizeof(c.recs));
	p = advfs5_cellrec_add(&c, ADVFS5_CR_ATTR_MORE, sizeof(*p) + 50);
	p->off = ADVFS_W32(100U);
	save_cell("more", &c);
	volumes();
	all_volumes();
	most();
	nearly();
}

static void
folders(void)
{
	const struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_FOLDER,
		.fileset = 1, .file = 20, .reuse = 1 };
	static const uint8_t first[7] = { 0x10 }, second[7] = { 0x10, 1 };
	uint8_t *blk = fuzz_alloc(SIZE);
	advfs5_dirent_t *e;
	uint8_t each[7] = { 0x20, 0, 20, 0, 1, 480 & 0xFF, 480 >> 8 };
	uint8_t data[480];
	char name[16];
	uint32_t i;

	advfs5_blk_init(blk, SIZE, uuid, advfs5_addr(1, 500), &owner);
	advfs5_folder_init(blk, SIZE, 2, 0);
	for (i = 0; i < 12; i++) {
		(void)snprintf(name, sizeof(name), "name%u", i * i * i);
		(void)advfs5_folder_add(blk, SIZE, name,
		    (uint32_t)strlen(name), 30 + i, 1, i % 3 ? ADVFS5_FT_REG :
		    ADVFS5_FT_DIR);
	}
	e = advfs5_folder_find(blk, SIZE, "name27", 6);
	FUZZ_CHECK(e != NULL);
	advfs5_folder_remove(blk, SIZE, e);
	save_folder("names", blk);
	(void)advfs5_folder_add(blk, SIZE, "exactly8", 8, 99, 1,
	    ADVFS5_FT_REG);
	(void)advfs5_folder_add(blk, SIZE, "a.b", 3, 98, 1, ADVFS5_FT_REG);
	memcpy(data, blk + sizeof(advfs5_blk_t) + sizeof(advfs5_folder_t),
	    sizeof(data));
	save("folder", "each-names", each, sizeof(each), data, sizeof(data));
	/* Places that are not a multiple of 8 */
	each[0] = 0;
	each[1] = 1;
	each[5] = 40;
	each[6] = 0;
	memset(data, 0, sizeof(data));
	data[12] = 17;
	data[17 + 12] = (uint8_t)((SIZE - 128 - sizeof(advfs5_folder_t) - 17) &
	    0xFF);
	data[17 + 13] = (uint8_t)((SIZE - 128 - sizeof(advfs5_folder_t) - 17) >>
	    8);
	save("folder", "odd", each, sizeof(each), data, 40);
	save("folder", "new-first", first, sizeof(first), names, sizeof(names));
	save("folder", "new-second", second, sizeof(second), names,
	    sizeof(names));
	free(blk);
}

static void
trees(void)
{
	static const char *const name[] = { "leaf", "inner", "index-leaf",
		"index-inner" };
	uint8_t buf[sizeof(advfs5_tree_t) + 8 * sizeof(advfs5_extent_t)];
	advfs5_tree_t *t = (advfs5_tree_t *)buf;
	advfs5_extent_t *e = (advfs5_extent_t *)(t + 1);
	static const uint8_t head[6] = { 0, 9 }, each[6] = { 0x40, 9 };
	static const uint8_t changes[] = { 1, 0, 20, 0, 0, 1, 7, 140, 2, 5,
		130, 11, 140 };
	uint8_t full[6] = { 0, 9 };
	char text[32];
	uint32_t i, k;

	for (k = 0; k < 4; k++) {
		memset(buf, 0, sizeof(buf));
		t->type = ADVFS_W16((uint16_t)(k < 2 ? ADVFS5_TREE_EXTENTS :
		    ADVFS5_TREE_NAMES));
		t->version = ADVFS5_TREE_VERSION;
		t->level = k & 1;
		t->count = ADVFS_W32(8U);
		if (k < 2) {
			t->end = ADVFS_W64(k ? ~0ULL : 32ULL);
			t->right = 0;
		}
		for (i = 0; i < 8; i++) {
			e[i].off = ADVFS_W64(i * 4ULL);
			e[i].at = ADVFS_W64(k == 2 ? i : k == 0 && i == 3 ?
			    ADVFS5_EXT_HOLE : advfs5_addr(1, 600 + i * 9));
		}
		save("tree", name[k], head, sizeof(head), buf, sizeof(buf));
		/* With numbers that are as large or as small as they can be, and
		 * all that are next to them */
		t->level = k == 1 ? ADVFS5_TREE_MAX_HEIGHT - 1 :
		    k == 3 ? ADVFS5_INDEX_MAX_HEIGHT - 1 : 0;
		if (k == 0)
			t->end = ADVFS_W64(8ULL);
		for (i = 0; i < 8; i++) {
			e[i].off = ADVFS_W64(k < 2 || i == 0 ? i :
			    i * 65536ULL - 2);
			e[i].at = ADVFS_W64(k == 2 ? ADVFS5_INDEX_MAX_BLK :
			    advfs5_addr(i % 2 ? 1 : 255,
			    ADVFS5_RESERVED / SIZE));
		}
		(void)snprintf(text, sizeof(text), "each-%s", name[k]);
		save("tree", text, each, sizeof(each), buf, sizeof(buf));
		/* A full one with as many bytes for its changes */
		full[0] = (uint8_t)(0x08 | (k & 2) << 3 | (k & 1) << 5);
		(void)snprintf(text, sizeof(text), "full-%s", name[k]);
		save("tree", text, full, sizeof(full), changes,
		    sizeof(changes));
	}
}

/* For those that make everything from numbers */
static void
numbers(const char *fuzzer, uint32_t len, uint32_t count)
{
	uint64_t rnd = 88172645463325252ULL;
	uint8_t data[2048];
	char name[24];
	uint32_t i, k;

	for (k = 0; k < count; k++) {
		for (i = 0; i < len; i++) {
			rnd ^= rnd << 13;
			rnd ^= rnd >> 7;
			rnd ^= rnd << 17;
			data[i] = (uint8_t)(rnd >> 40);
		}
		/* Small entries in the trees, and all forms of a log */
		data[0] = (uint8_t)(k << 3);
		data[1] = (uint8_t)(k * 5);
		(void)snprintf(name, sizeof(name), "numbers-%u", k);
		save(fuzzer, name, data, 0, data, len);
	}
	if (strcmp(fuzzer, "map") != 0 && strcmp(fuzzer, "index") != 0)
		return;
	/* The same changes in blocks with as many entries as they can have */
	data[0] = strcmp(fuzzer, "map") == 0 ? 3 : 242;
	data[1] = strcmp(fuzzer, "map") == 0 ? 242 : 7;
	save(fuzzer, "wide", data, 0, data, len);
	/* And in trees that are as high as they can be */
	for (k = 0; k < 3; k++) {
		data[0] = (uint8_t)(0xF0 + k);
		(void)snprintf(name, sizeof(name), "high-%u", k);
		save(fuzzer, name, data, 0, data, len);
	}
}

/* A log is asked for what it cannot have */
static void
limits(void)
{
	static const uint8_t head = 0x86;
	uint8_t data[64];
	uint64_t rnd = 5;
	char name[16];
	uint32_t i, k;

	for (k = 0; k < 6; k++) {
		for (i = 0; i < sizeof(data); i++) {
			rnd = rnd * 0x5DEECE66DULL + 11;
			data[i] = (uint8_t)(rnd >> 32);
		}
		/* A form that is right: units, one page, a ring of four, flights */
		data[0] = k < 3 ? 1 : 4;
		data[1] = 1;
		data[2] = k < 3 ? 1 : 4;
		data[3] = 1;
		data[4] = 1;
		data[5] = 1;
		(void)snprintf(name, sizeof(name), "limits-%u", k);
		save("log", name, &head, 1, data, sizeof(data));
	}
}

/* Segments of a log that are not from the library */
static void
odd_logs(void)
{
	uint8_t data[512];
	uint64_t rnd = 2;
	char name[24];
	uint32_t i, k;

	for (k = 0; k < 8; k++) {
		for (i = 0; i < sizeof(data); i++) {
			rnd = rnd * 0x5DEECE66DULL + 11;
			data[i] = (uint8_t)(rnd >> 32);
		}
		data[0] = (uint8_t)(k << 3);
		data[2] |= 0xE0;
		(void)snprintf(name, sizeof(name), "odd-%u", k);
		save("log", name, data, 0, data, sizeof(data));
	}
}

/* What the replay reads is not what the scan has seen */
static void
late_logs(void)
{
	uint8_t data[1024];
	uint64_t rnd = 3;
	char name[24];
	uint32_t i, k;

	for (k = 0; k < 14; k++) {
		for (i = 0; i < sizeof(data); i++) {
			rnd = rnd * 0x5DEECE66DULL + 11;
			data[i] = (uint8_t)(rnd >> 32);
		}
		data[0] = k >= 10 ? (k & 1 ? 0xFF : 0xF7) :
		    k % 5 < 3 ? 0xF0 : 0xF8;
		data[1 + 8 * 3] = (uint8_t)(k << 3);
		(void)snprintf(name, sizeof(name), "late-%u", k);
		save("log", name, data, 0, data, sizeof(data));
	}
}

/* Small logs for one check each, that others hardly reach */
static void
small_logs(void)
{
	/* Rings of 16 pages, in units of 4, and the tail at page 0. The first bytes
	 * after the size of the ring: buffer, segments - 1, epoch, generation,
	 * tail (3). Then for each segment its records, and whether all is durable. */
	static const uint8_t last_unit[] = {
		0xD0, 0, 0, 3, 0, 0, 0, 0, 0,
		0, 0,			/* old segments */
		0, 0, 0, 0, 0, 0, 0,	/* four without records */
		3, 0,			/* just the first is durable */
		0x85, 0x05,		/* one damage, one page is bad */
		0x21, 8, 0, 0, 100, 0,	/* a byte of the third segment */
		17, 0			/* the second one of the last unit */
	};
	/* After 8 late changes of (how, page): two segments of one page */
	static const uint8_t neighbour[] = {
		0x00, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
	};
	/* One segment, with a record that goes on in the second page */
	static const uint8_t two_pages[] = {
		0x10, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0x40, 0, 0, 0, 0, 0, 0, 0
	};
	static const struct {
		const char	*name;
		uint8_t		how, page;
		const uint8_t	*log;
		size_t		len;
	} l[] = {
		/* The next segment in place of the first one */
		{ "late-neighbour", 2, 0, neighbour, sizeof(neighbour) },
		/* Not even a header in the first page */
		{ "late-no-header", 3, 0, neighbour, sizeof(neighbour) },
		/* The second page is empty, and the third has its contents */
		{ "late-hole", 0x87, 1, two_pages, sizeof(two_pages) },
	};
	uint8_t data[64];
	size_t i;

	save("log", "last-unit", last_unit, 0, last_unit, sizeof(last_unit));
	for (i = 0; i < sizeof(l) / sizeof(l[0]); i++) {
		memset(data, 0, sizeof(data));
		data[0] = 0xF0;
		data[1] = l[i].how;
		data[2] = l[i].page;
		memcpy(data + 1 + 8 * 3, l[i].log, l[i].len);
		save("log", l[i].name, data, 0, data, 25 + l[i].len);
	}
}

/* A root of an index that loses one of its two leaves, and three wrong ones */
static void
one_child(void)
{
	uint8_t data[1];
	char name[32];
	uint32_t k;

	for (k = 0; k < 4; k++) {
		data[0] = (uint8_t)(0xEC + k);
		(void)snprintf(name, sizeof(name), "one-child-%u", k);
		save("index", name, data, 1, data, 0);
	}
}

int
main(int argc, char **argv)
{
	/* Number of blocks: the second level of the summary has two blocks, the
	 * most that an address can have, and one more */
	static const uint8_t two[] = { 0, 0, 0xC0, 0, 0, 0, 0x56, 0, 0, 0, 0 };
	static const uint8_t most[] = { 0, 0, 0x40 | 52, 0 };
	static const uint8_t more[] = { 0, 0, 0x40 | 52, 1 };
	int i;

	if (argc < 2) {
		fprintf(stderr, "usage: seeds <directory> [image...]\n");
		return 2;
	}
	top = argv[1];
	FUZZ_CHECK(mkdir(top, 0755) == 0 || errno == EEXIST);
	for (i = 2; i < argc; i++)
		image(argv[i], (uint32_t)i - 2);
	cells();
	folders();
	trees();
	numbers("map", 1024, 4);
	numbers("index", 1024, 4);
	one_child();
	numbers("log", 512, 16);
	limits();
	odd_logs();
	late_logs();
	small_logs();
	numbers("newvol", 24, 4);
	save("newvol", "two-in-level-1", two, sizeof(two), two, 0);
	save("newvol", "most", most, sizeof(most), most, 0);
	save("newvol", "too-many", more, sizeof(more), more, 0);
	numbers("space", 256, 4);
	return 0;
}
