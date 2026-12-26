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

/* A cell, and a few changes of it */
static void
save_cell(const char *name, const advfs5_cell_t *c)
{
	static const uint8_t more[] = { 0, 20, 0, 5, 2, 0, 0, 1, 1, 3, 0, 0, 0 };
	uint8_t mix[1 + sizeof(*c)] = { 0 };
	uint32_t type;

	FUZZ_CHECK(advfs5_cell_check(c, SIZE, NULL, &type) == ADVFS5_CELL_OK);
	memcpy(mix + 1, c, sizeof(*c));
	save("cell", name, mix, sizeof(mix), more, sizeof(more));
}

static void
save_folder(const char *name, const uint8_t *blk)
{
	const advfs5_blk_t *h = (const advfs5_blk_t *)blk;
	const uint32_t start = sizeof(*h) + sizeof(advfs5_folder_t);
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
	save("folder", name, head, sizeof(head), blk + start, len);
}

/* ------------------------------------------------------------------ */
/* From an image                                                      */
/* ------------------------------------------------------------------ */

static void
image(const char *path, uint32_t nr)
{
	static const uint8_t no_marks;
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
	save("hdr", name, &no_marks, 1, &h, sizeof(h));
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
}

static void
folders(void)
{
	const struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_FOLDER,
		.fileset = 1, .file = 20, .reuse = 1 };
	uint8_t *blk = fuzz_alloc(SIZE);
	advfs5_dirent_t *e;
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
	static const uint8_t head[2] = { 0, 9 };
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
	}
}

/* For those that make everything from numbers */
static void
numbers(const char *fuzzer, uint32_t len)
{
	uint64_t rnd = 88172645463325252ULL;
	uint8_t data[2048];
	char name[16];
	uint32_t i, k;

	for (k = 0; k < 4; k++) {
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
}

int
main(int argc, char **argv)
{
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
	numbers("map", 1024);
	numbers("index", 1024);
	numbers("log", 512);
	numbers("newvol", 24);
	numbers("space", 256);
	return 0;
}
