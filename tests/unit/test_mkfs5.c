/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_mkfs5 -- volumes of version 5 that mkfs_advfs makes, and whether the
 * check of the tools finds what is wrong in one
 *
 * Files are added here by hand, as mkfs only makes an empty filesystem.  All
 * damage has right checksums.
 */
#define _GNU_SOURCE		/* SEEK_DATA */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods5_file.h"
#include "advfs/ods5_log.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"
#include "advfs5_check.h"
#include "advfs5_crc.h"
#include "advfs5_folder.h"
#include "advfs5_jrnl.h"
#include "advfs5_space.h"

#define MIB		(1ULL << 20)
#define NEW_BLKS	16U	/* for the files that are added */

static char path[] = "/tmp/test_mkfs5.XXXXXX";
static char out[65536];
static int fd, nfail;

static uint32_t bs;		/* bytes in a block */
static uint32_t vol = 1;	/* number of the volume behind fd */
static advfs5_hdr_t hdr;
/* Blocks: cell file, directory of filesets, file directory, root folder,
 * summary, bitmap, the first block of the new files, and all */
static uint64_t cells, filesets, files, root, summary, bitmap, new, nblk;

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: line %d: %s\n", __LINE__, #x);		\
		nfail++;						\
	}								\
} while (0)

/* ------------------------------------------------------------------ */
/* Programs                                                           */
/* ------------------------------------------------------------------ */

static int
sh(const char *cmd)
{
	size_t n;
	FILE *p;
	int st;

	p = popen(cmd, "r");
	if (p == NULL)
		return -1;
	n = fread(out, 1, sizeof(out) - 1U, p);
	out[n] = '\0';
	st = pclose(p);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int
run(const char *prog, const char *args, const char *more)
{
	char cmd[2048];

	/* From a terminal mkfs would ask, and wait */
	snprintf(cmd, sizeof(cmd), "%s </dev/null %s %s %s 2>&1", prog, args,
	    path, more);
	return sh(cmd);
}

static void
expect(int line, int rc, int want, const char *text)
{
	if (rc == want && strstr(out, text) != NULL)
		return;
	printf("FAIL: line %d: exit status %d, and not %d with \"%s\":\n%s\n",
	    line, rc, want, text, out);
	nfail++;
}

#define MKFS(args, want, text)						\
	expect(__LINE__, run(MKFS_PATH, args, ""), want, text)

static void
resize_only(uint64_t size)
{
	CHECK(ftruncate(fd, (off_t)size) == 0);
}

static void
resize(uint64_t size)
{
	CHECK(ftruncate(fd, 0) == 0 && ftruncate(fd, (off_t)size) == 0);
}

/* ------------------------------------------------------------------ */
/* The check                                                          */
/* ------------------------------------------------------------------ */

static advfs5_check_res_t res;

static int
check_at(const char *name)
{
	advfs5_dev_t v;
	FILE *f = tmpfile();
	size_t n;
	int rc;

	memset(&res, 0, sizeof(res));
	out[0] = '\0';
	if (f == NULL)
		return ADVFS_E_NOMEM;
	rc = advfs5_vol_open(&v, name, false);
	if (rc == ADVFS_E_OK) {
		rc = advfs5_check(&v, 1, f, &res);
		advfs5_vol_close(&v);
	}
	rewind(f);
	n = fread(out, 1, sizeof(out) - 1U, f);
	out[n] = '\0';
	fclose(f);
	return rc;
}

static int
check(void)
{
	return check_at(path);
}

static void
good(int line)
{
	const int rc = check();

	if (rc == ADVFS_E_OK && out[0] == '\0' && res.nerr + res.nfix +
	    res.nleak + res.nold == 0)
		return;
	printf("FAIL: line %d: blocks of %u: check gives %d:\n%s\n", line, bs,
	    rc, out);
	nfail++;
}

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

/* Each call has its own buffer, up to four of them */
static void *
get(uint64_t blk)
{
	static uint8_t bufs[4][65536];
	static uint32_t n;
	uint8_t *p = bufs[n++ % 4U];

	CHECK(pread(fd, p, bs, (off_t)(blk * bs)) == (ssize_t)bs);
	return p + sizeof(advfs5_blk_t);
}

static void
put(uint64_t blk, void *p)
{
	uint8_t *b = (uint8_t *)p - sizeof(advfs5_blk_t);

	((advfs5_blk_t *)(void *)b)->addr = ADVFS_W64(advfs5_addr(vol, blk));
	advfs5_blk_seal(b, bs, 0);
	CHECK(pwrite(fd, b, bs, (off_t)(blk * bs)) == (ssize_t)bs);
}

/* The fixed cells are there twice */
static void
put_fixed(void *p)
{
	put(cells + 1U, p);
	put(ADVFS_R64(hdr.meta_copy), p);
}

static void *
init(uint32_t magic, uint64_t fileset, uint64_t file, uint32_t reuse,
    uint64_t pos)
{
	const struct advfs5_blk_owner owner = {
		.magic = magic, .fileset = fileset, .file = file,
		.reuse = reuse, .pos = pos,
	};
	uint8_t *p = get(0);

	advfs5_blk_init(p - sizeof(advfs5_blk_t), bs, hdr.meta_uuid,
	    advfs5_addr(1, 1), &owner);
	return p;
}

/* Find all places of a new volume from what the design says of its cells */
static uint64_t
place(uint32_t n)
{
	const advfs5_cell_t *c = get(cells + 1U);
	const advfs5_extent_t *e = advfs5_cellrec_find(&c[n],
	    ADVFS5_CR_EXTENTS);

	CHECK(e != NULL);
	return e == NULL ? 0 : advfs5_addr_blk(ADVFS_R64(e->at) &
	    ADVFS5_EXT_ADDR);
}

static void
places(void)
{
	const advfs5_cell_t *c;
	const advfs5_filenum_t *f;
	const advfs5_extent_t *e;

	CHECK(pread(fd, &hdr, sizeof(hdr), (off_t)ADVFS5_HDR_POS) ==
	    (ssize_t)sizeof(hdr));
	bs = ADVFS_R32(hdr.blk_size);
	nblk = ADVFS_R64(hdr.blk_cnt);
	cells = ADVFS_R64(hdr.meta_blk) - 1U;
	CHECK(place(ADVFS5_FIXED_CELLS) == cells);
	bitmap = place(ADVFS5_FIXED_BITMAP);
	summary = place(ADVFS5_FIXED_SUMMARY);
	filesets = place(ADVFS5_FIXED_FILESETS);
	f = get(filesets + 1U);
	CHECK(ADVFS_R64(f[1].cell) == advfs5_cell_addr(1, 2, 0));
	c = get(cells + 2U);
	e = advfs5_cellrec_find(&c[0], ADVFS5_CR_EXTENTS);
	files = advfs5_addr_blk(ADVFS_R64(e->at));
	f = get(files + 1U);
	CHECK(ADVFS_R64(f[2].cell) == advfs5_cell_addr(1, 2, 1));
	e = advfs5_cellrec_find(&c[1], ADVFS5_CR_EXTENTS);
	root = advfs5_addr_blk(ADVFS_R64(e->at));
	/* All blocks there are free, and in one area */
	new = nblk / 2U;
	if (new % advfs5_group_blks(bs) + NEW_BLKS > advfs5_group_blks(bs))
		new += NEW_BLKS;
}

/* Mark blocks of one area, and make its entry in the summary right */
static void
set_bits(uint64_t blk, uint32_t n, bool used, uint32_t flags)
{
	const uint32_t bits = advfs5_group_blks(bs);
	const uint64_t area = blk / bits;
	uint32_t i, run = 0, free = 0, longest = 0, head = 0, runs = 0;
	uint8_t *b = get(bitmap + area);
	const uint32_t per = advfs5_per_blk(bs, sizeof(advfs5_area_t));
	advfs5_area_t *a = (advfs5_area_t *)get(summary + 1U + area / per) +
	    area % per;

	for (i = (uint32_t)(blk % bits); n-- > 0; i++) {
		if (used)
			b[i / 8U] |= (uint8_t)(1U << i % 8U);
		else
			b[i / 8U] &= (uint8_t)~(1U << i % 8U);
	}
	put(bitmap + area, b);
	for (i = 0; i < bits; i++) {
		if (b[i / 8U] >> i % 8U & 1U) {
			run = 0;
			continue;
		}
		free++;
		if (run++ == 0)
			runs++;
		head = run == i + 1U ? run : head;
		longest = run > longest ? run : longest;
	}
	a->free = ADVFS_W32(free);
	a->longest = ADVFS_W32(longest);
	a->head = ADVFS_W32(head);
	a->tail = ADVFS_W32(run);
	a->runs = ADVFS_W32(runs);
	a->flags = ADVFS_W32(ADVFS_R32(a->flags) | flags);
	put(summary + 1U + area / per, a - area % per);
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

/* Cells in block 2 of the cell file, after the two of mkfs */
#define C_FSET		0U
#define C_ROOT		1U
#define C_TREE		2U	/* a file with a tree, and an attribute with
				 * blocks */
#define C_TINY		3U	/* two names */
#define C_LINK		4U
#define C_FOLDER	5U
#define C_ATTR		6U	/* an attribute in two cells */
#define C_ATTR2		7U
#define F_TREE		16U
#define F_TINY		17U
#define F_LINK		18U
#define F_FOLDER	19U
#define F_ATTR		20U
#define REUSE		5U	/* of all of them */

/* Blocks from new on */
#define B_TREE		0U	/* the root and two leaves */
#define B_LEAF		1U
#define B_LEAF2		2U
#define B_DATA		3U	/* three blocks */
#define B_VALUE		6U	/* up to two */
#define B_FOLDER	8U
#define B_FREE		9U	/* behind it nothing has been used */

#define VALUE_LEN	5000U
#define VALUE_BLKS	((VALUE_LEN + bs - 1U) / bs)
#define LONG_LEN	500U	/* the value in two cells */

static void *
rec(advfs5_cell_t *c, uint32_t type, size_t len)
{
	const uint32_t used = ADVFS_R16(c->used);
	advfs5_cellrec_t *r = (void *)(c->recs + used);

	r->type = ADVFS_W16((uint16_t)type);
	r->len = ADVFS_W16((uint16_t)(len + 8U));
	r->version = 1;
	c->used = ADVFS_W16((uint16_t)(used + ((len + 15U) & ~(size_t)7U)));
	return r + 1;
}

static advfs5_file_t *
file(advfs5_cell_t *c, uint64_t num, uint32_t type, uint64_t size)
{
	advfs5_file_t *f;

	c->kind = ADVFS5_CELL_FIRST;
	c->fileset = ADVFS_W64(1ULL);
	c->file = ADVFS_W64(num);
	c->reuse = ADVFS_W32(REUSE);
	f = rec(c, ADVFS5_CR_FILE, sizeof(*f));
	f->mode = ADVFS_W16((uint16_t)(type << ADVFS5_FT_SHIFT | 0644U));
	f->nlink = ADVFS_W32(1);
	f->size = ADVFS_W64(size);
	f->parent = ADVFS_W64(2ULL);
	f->parent_reuse = ADVFS_W32(1);
	f->change = ADVFS_W64(1ULL);
	return f;
}

static void
tiny(advfs5_cell_t *c, const char *s)
{
	advfs5_part_t *p = rec(c, ADVFS5_CR_DATA, sizeof(*p) + strlen(s));

	memcpy(p + 1, s, strlen(s));
}

/* An attribute "test".  Returns where its first len bytes go. */
static void *
attr(advfs5_cell_t *c, const void *value, uint32_t value_len, size_t len,
    uint32_t flags)
{
	advfs5_attr_t *a = rec(c, ADVFS5_CR_ATTR, sizeof(*a) + 8U + len);

	a->space = ADVFS5_ATTR_USER;
	a->name_len = 4;
	a->flags = ADVFS_W16((uint16_t)flags);
	a->value_len = ADVFS_W32(value_len);
	a->crc32c = ADVFS_W32(advfs5_crc32c(value, value_len));
	memcpy(a + 1, "test", 4);
	return (uint8_t *)(a + 1) + 8U;
}

static void
add_name(uint64_t folder, const char *name, uint64_t num, uint32_t reuse,
    uint32_t type)
{
	advfs5_folder_t *h = get(folder);
	const uint8_t *blk = (uint8_t *)h - sizeof(advfs5_blk_t);
	const uint32_t need = advfs5_dirent_len((uint32_t)strlen(name));
	const advfs5_dirent_t *e = NULL;
	advfs5_dirent_t *n;
	uint32_t left;

	while ((e = advfs5_dirent_next(blk, bs, e)) != NULL && e->file != 0)
		;
	CHECK(e != NULL);
	if (e == NULL)
		return;
	n = (void *)((uint8_t *)h + ((const uint8_t *)e - (uint8_t *)h));
	left = ADVFS_R16(n->len) - need;
	n->file = ADVFS_W64(num);
	n->reuse = ADVFS_W32(reuse);
	n->len = ADVFS_W16((uint16_t)need);
	n->name_len = (uint8_t)strlen(name);
	n->type = (uint8_t)type;
	memcpy(n + 1, name, strlen(name));
	n = (void *)((uint8_t *)n + need);
	n->len = ADVFS_W16((uint16_t)left);
	h->largest = ADVFS_W16((uint16_t)left);
	put(folder, h);
}

static void
leaf(uint32_t b, uint64_t off, uint32_t n, uint64_t right)
{
	advfs5_tree_t *t = init(ADVFS5_BLK_TREE, 1, F_TREE, REUSE, 0);
	advfs5_extent_t *e = (void *)(t + 1);
	uint32_t i;

	t->type = ADVFS_W16(ADVFS5_TREE_EXTENTS);
	t->version = ADVFS5_TREE_VERSION;
	t->count = ADVFS_W32(n);
	t->first = ADVFS_W64(off);
	t->right = ADVFS_W64(right);
	/* Each second block is a hole */
	for (i = 0; i < n; i++) {
		e[i].off = ADVFS_W64(off + i);
		e[i].at = ADVFS_W64((off + i) % 2U ? (uint64_t)ADVFS5_EXT_HOLE :
		    advfs5_addr(1, new + B_DATA + (off + i) / 2U));
	}
	t->end = ADVFS_W64(off + n);
	put(new + b, t);
}

static void
make_tree(advfs5_cell_t *c)
{
	advfs5_file_t *f = file(c, F_TREE, ADVFS5_FT_REG, 5U * bs - 100U);
	advfs5_root_t *r = rec(c, ADVFS5_CR_ROOT, sizeof(*r));
	advfs5_extent_t *e;
	advfs5_tree_t *t;
	uint8_t *p;

	f->extents = ADVFS_W64(5ULL);
	f->blks = ADVFS_W64((uint64_t)B_VALUE + VALUE_BLKS);
	r->root = ADVFS_W64(advfs5_addr(1, new + B_TREE));
	r->height = 2;
	r->type = ADVFS5_TREE_EXTENTS;
	r->count = ADVFS_W64(5ULL);
	t = init(ADVFS5_BLK_TREE, 1, F_TREE, REUSE, 0);
	t->type = ADVFS_W16(ADVFS5_TREE_EXTENTS);
	t->version = ADVFS5_TREE_VERSION;
	t->level = 1;
	t->count = ADVFS_W32(2);
	t->end = ADVFS_W64(UINT64_MAX);
	e = (void *)(t + 1);
	e[0].at = ADVFS_W64(advfs5_addr(1, new + B_LEAF));
	e[1].off = ADVFS_W64(3ULL);
	e[1].at = ADVFS_W64(advfs5_addr(1, new + B_LEAF2));
	put(new + B_TREE, t);
	leaf(B_LEAF, 0, 3, advfs5_addr(1, new + B_LEAF2));
	leaf(B_LEAF2, 3, 2, 0);

	p = calloc(2, 65536);
	CHECK(p != NULL);
	if (p == NULL)
		return;
	memset(p, 'v', VALUE_LEN);
	CHECK(pwrite(fd, p, (size_t)VALUE_BLKS * bs, (off_t)((new + B_VALUE) *
	    bs)) == (ssize_t)(VALUE_BLKS * bs));
	e = attr(c, p, VALUE_LEN, 2U * sizeof(*e), ADVFS5_ATTR_BLKS);
	e[0].at = ADVFS_W64(advfs5_addr(1, new + B_VALUE));
	e[1].off = ADVFS_W64((uint64_t)VALUE_BLKS);
	free(p);
}

static void
make_files(void)
{
	advfs5_cell_t *c = get(cells + 2U);
	advfs5_filenum_t *n;
	advfs5_fileset_t *s;
	advfs5_file_t *f;
	advfs5_extent_t *e;
	advfs5_part_t *part;
	uint8_t value[LONG_LEN], *p;
	uint32_t i;

	/* Not one of the buffers that get() uses again */
	p = malloc(65536);
	CHECK(p != NULL);
	if (p == NULL)
		return;
	memcpy(p, (uint8_t *)c - sizeof(advfs5_blk_t), bs);
	c = (void *)(p + sizeof(advfs5_blk_t));

	make_tree(&c[C_TREE]);
	f = file(&c[C_TINY], F_TINY, ADVFS5_FT_REG, 5);
	f->nlink = ADVFS_W32(2);
	tiny(&c[C_TINY], "hello");
	memcpy(attr(&c[C_TINY], "short", 5, 5, 0), "short", 5);
	file(&c[C_LINK], F_LINK, ADVFS5_FT_LNK, 6);
	tiny(&c[C_LINK], "folder");
	f = file(&c[C_FOLDER], F_FOLDER, ADVFS5_FT_DIR, bs);
	f->nlink = ADVFS_W32(2);
	f->extents = f->blks = ADVFS_W64(1ULL);
	e = rec(&c[C_FOLDER], ADVFS5_CR_EXTENTS, 2U * sizeof(*e));
	e[0].at = ADVFS_W64(advfs5_addr(1, new + B_FOLDER));
	e[1].off = ADVFS_W64(1ULL);

	for (i = 0; i < LONG_LEN; i++)
		value[i] = (uint8_t)i;
	file(&c[C_ATTR], F_ATTR, ADVFS5_FT_REG, 0);
	c[C_ATTR].next = ADVFS_W64(advfs5_cell_addr(1, 2, C_ATTR2));
	memcpy(attr(&c[C_ATTR], value, LONG_LEN, 200, 0), value, 200);
	c[C_ATTR2] = c[C_ATTR];
	c[C_ATTR2].kind = ADVFS5_CELL_MORE;
	c[C_ATTR2].next = 0;
	c[C_ATTR2].place = ADVFS_W16(1);
	c[C_ATTR2].used = 0;
	memset(c[C_ATTR2].recs, 0, sizeof(c[C_ATTR2].recs));
	part = rec(&c[C_ATTR2], ADVFS5_CR_ATTR_MORE, sizeof(*part) + LONG_LEN -
	    200U);
	part->off = ADVFS_W32(200);
	memcpy(part + 1, value + 200, LONG_LEN - 200U);

	s = (void *)(uintptr_t)advfs5_cellrec_find(&c[C_FSET],
	    ADVFS5_CR_FILESET);
	s->files = ADVFS_W64(6ULL);
	s->blks = ADVFS_W64((uint64_t)B_VALUE + VALUE_BLKS + 2U);
	f = (void *)(uintptr_t)advfs5_cellrec_find(&c[C_ROOT], ADVFS5_CR_FILE);
	f->nlink = ADVFS_W32(3);
	put(cells + 2U, c);
	free(p);
	if (advfs5_cells_per_blk(bs) == 8U) {
		p = get(cells);
		p[0] |= 4;
		put(cells, p);
	}

	n = get(files + 1U);
	for (i = 0; i < 5U; i++) {
		n[F_TREE + i].cell = ADVFS_W64(advfs5_cell_addr(1, 2, C_TREE +
		    i));
		n[F_TREE + i].reuse = ADVFS_W32(REUSE);
	}
	put(files + 1U, n);

	p = init(ADVFS5_BLK_FOLDER, 1, F_FOLDER, REUSE, 0);
	advfs5_folder_init(p - sizeof(advfs5_blk_t), bs, 2, 1);
	put(new + B_FOLDER, p);
	add_name(root, "tree", F_TREE, REUSE, ADVFS5_FT_REG);
	add_name(root, "tiny", F_TINY, REUSE, ADVFS5_FT_REG);
	add_name(root, "link", F_LINK, REUSE, ADVFS5_FT_LNK);
	add_name(root, "folder", F_FOLDER, REUSE, ADVFS5_FT_DIR);
	add_name(root, "attr", F_ATTR, REUSE, ADVFS5_FT_REG);
	add_name(new + B_FOLDER, "again", F_TINY, REUSE, ADVFS5_FT_REG);
	set_bits(new, B_VALUE + VALUE_BLKS, true, ADVFS5_AREA_TREES);
	set_bits(new + B_FOLDER, 1, true, 0);
}

/* ------------------------------------------------------------------ */
/* Damage                                                             */
/* ------------------------------------------------------------------ */

static void *
find(advfs5_cell_t *c, uint32_t type)
{
	void *p = (void *)(uintptr_t)advfs5_cellrec_find(c, type);

	CHECK(p != NULL);
	return p;
}

/* Change something in record type of cell n: in block 2, or a fixed one */
#define CHANGE(blk, writer, n, type, kind, stmt) do {			\
	advfs5_cell_t *c_ = get(blk);					\
	kind *r = find(&c_[n], type);					\
	stmt;								\
	writer;								\
} while (0)
#define IN_CELL(n, type, kind, stmt)					\
	CHANGE(cells + 2U, put(cells + 2U, c_), n, type, kind, stmt)
#define IN_FIXED(n, type, kind, stmt)					\
	CHANGE(cells + 1U, put_fixed(c_), n, type, kind, stmt)

static advfs5_dirent_t *
entry(advfs5_folder_t *h, uint32_t n)
{
	const uint8_t *blk = (uint8_t *)h - sizeof(advfs5_blk_t);
	const advfs5_dirent_t *e = NULL;

	do
		e = advfs5_dirent_next(blk, bs, e);
	while (n-- > 0);
	return (void *)(uintptr_t)e;
}

static void
bad_reuse(void)
{
	advfs5_filenum_t *n = get(files + 1U);

	n[F_TINY].reuse = ADVFS_W32(REUSE + 1U);
	put(files + 1U, n);
}

static void
lost_file(void)
{
	advfs5_filenum_t *n = get(files + 1U);

	n[F_LINK].cell = 0;
	put(files + 1U, n);
}

/* Two entries lead to the cell of the other */
static void
swapped(void)
{
	advfs5_filenum_t *n = get(files + 1U), old = n[F_TINY];

	n[F_TINY].cell = n[F_FOLDER].cell;
	n[F_FOLDER].cell = old.cell;
	put(files + 1U, n);
}

/* Fileset 1 has no entry */
static void
lost_set(void)
{
	advfs5_filenum_t *n = get(filesets + 1U);

	n[1].cell = 0;
	put(filesets + 1U, n);
}

/* Only the second cell of a file is left */
static void
lost_first(void)
{
	advfs5_cell_t *c = get(cells + 2U);
	advfs5_filenum_t *n;

	memset(&c[C_ATTR], 0, sizeof(*c));
	put(cells + 2U, c);
	n = get(files + 1U);
	n[F_ATTR].cell = 0;
	put(files + 1U, n);
}

/* The cell of a file with blocks is gone */
static void
lost_blks(void)
{
	advfs5_cell_t *c = get(cells + 2U);

	c[C_TREE] = c[C_TINY];
	c[C_TREE].file = ADVFS_W64((uint64_t)F_ATTR + 1U);
	put(cells + 2U, c);
}

/* Two cells say that they are the first one of a file */
static void
cell_twice(void)
{
	advfs5_cell_t *c = get(cells + 2U);

	c[C_LINK] = c[C_TINY];
	c[C_LINK].reuse = ADVFS_W32(REUSE + 1U);
	put(cells + 2U, c);
}

static void
cell_twice_free(void)
{
	advfs5_filenum_t *n;

	cell_twice();
	n = get(files + 1U);
	n[F_TINY].cell = 0;
	put(files + 1U, n);
}

static void
two_numbers(void)
{
	advfs5_filenum_t *n = get(files + 1U);

	n[F_ATTR + 1U] = n[F_ATTR];
	put(files + 1U, n);
}

static void
files_map(void)
{
	uint8_t *p = get(files);

	p[0] |= 2;
	put(files, p);
}

static void
cells_map(void)
{
	uint8_t *p = get(cells);

	p[0] ^= 4;
	put(cells, p);
}

static void
blks(void)
{
	IN_CELL(C_TREE, ADVFS5_CR_FILE, advfs5_file_t,
	    r->blks = ADVFS_W64(1ULL));
}

static void
nlink(void)
{
	IN_CELL(C_TINY, ADVFS5_CR_FILE, advfs5_file_t,
	    r->nlink = ADVFS_W32(3));
}

static void
tiny_size(void)
{
	IN_CELL(C_TINY, ADVFS5_CR_FILE, advfs5_file_t,
	    r->size = ADVFS_W64(6ULL));
}

/* Blocks behind the end are not one: what was written before the size went to the
 * log, and what was allocated in advance */
static void
written_behind(void)
{
	IN_CELL(C_TREE, ADVFS5_CR_FILE, advfs5_file_t,
	    r->size = ADVFS_W64(1ULL));
}

static void
folder_size(void)
{
	IN_CELL(C_FOLDER, ADVFS5_CR_FILE, advfs5_file_t,
	    r->size = ADVFS_W64(2ULL * bs));
}

static void leaked(void);

/* A larger size can be right, if the blocks behind it were lost */
static void
folder_small(void)
{
	IN_CELL(C_FOLDER, ADVFS5_CR_FILE, advfs5_file_t, r->size = 0);
}

static void
folder_short(void)
{
	folder_size();
	leaked();
}

/* The write of the cell was lost, and it is still the one of the file before */
static void
reuse_short(void)
{
	bad_reuse();
	leaked();
}

static void
file_short(void)
{
	IN_CELL(C_TREE, ADVFS5_CR_FILE, advfs5_file_t,
	    r->blks = ADVFS_W64(ADVFS_R64(r->blks) + 2U));
	leaked();
}

static void
parent(void)
{
	IN_CELL(C_FOLDER, ADVFS5_CR_FILE, advfs5_file_t,
	    r->parent = ADVFS_W64((uint64_t)F_FOLDER));
}

static void
attr_value(void)
{
	IN_CELL(C_TINY, ADVFS5_CR_ATTR, advfs5_attr_t,
	    ((uint8_t *)(r + 1))[8] ^= 1);
}

static void
attr_part(void)
{
	IN_CELL(C_ATTR2, ADVFS5_CR_ATTR_MORE, advfs5_part_t,
	    r->off = ADVFS_W32(208));
}

static void
attr_end(void)
{
	advfs5_cell_t *c = get(cells + 2U);

	c[C_ATTR].next = 0;
	put(cells + 2U, c);
}

static void
attr_blks(void)
{
	const uint8_t z = 'z';

	CHECK(pwrite(fd, &z, 1, (off_t)((new + B_VALUE) * bs + 9U)) == 1);
}

static void
chain_loop(void)
{
	advfs5_cell_t *c = get(cells + 2U);

	c[C_ATTR2].next = ADVFS_W64(advfs5_cell_addr(1, 2, C_ATTR2));
	put(cells + 2U, c);
}

/* A value goes on in a cell that is far behind a hole of the cell file */
static void
far_cell(void)
{
	static const uint8_t none[VALUE_LEN];
	const uint64_t far = 1ULL << 32;
	advfs5_cell_t *c = get(cells + 1U);
	advfs5_cell_t *f = &c[ADVFS5_FIXED_CELLS];
	advfs5_extent_t *e = find(f, ADVFS5_CR_EXTENTS);
	advfs5_cellrec_t *r = (advfs5_cellrec_t *)(void *)e - 1;
	advfs5_blk_t *b;

	CHECK((uint8_t *)r + ADVFS_R16(r->len) == f->recs + ADVFS_R16(f->used));
	f->used = ADVFS_W16((uint16_t)(ADVFS_R16(f->used) - ADVFS_R16(r->len) +
	    sizeof(*r) + 4U * sizeof(*e)));
	r->len = ADVFS_W16((uint16_t)(sizeof(*r) + 4U * sizeof(*e)));
	e[1].at = ADVFS_W64((uint64_t)ADVFS5_EXT_HOLE);
	e[2].off = ADVFS_W64(far);
	e[2].at = ADVFS_W64(advfs5_addr(1, new + B_FREE));
	e[3].off = ADVFS_W64(far + 1U);
	e[3].at = 0;
	((advfs5_file_t *)find(f, ADVFS5_CR_FILE))->extents = ADVFS_W64(3ULL);
	put_fixed(c);

	c = get(cells + 2U);
	memset(c[C_ATTR].recs, 0, sizeof(c[C_ATTR].recs));
	c[C_ATTR].used = 0;
	file(&c[C_ATTR], F_ATTR, ADVFS5_FT_REG, 0);
	c[C_ATTR].next = ADVFS_W64(advfs5_cell_addr(1, far, C_ATTR2));
	e = attr(&c[C_ATTR], none, VALUE_LEN, sizeof(*e), ADVFS5_ATTR_BLKS);
	e[0].at = ADVFS_W64(advfs5_addr(1, new + B_VALUE));
	put(cells + 2U, c);
	b = (advfs5_blk_t *)(void *)c - 1;
	b->pos = ADVFS_W64(far);
	put(new + B_FREE, c);
}

static void
cell_kind(void)
{
	advfs5_cell_t *c = get(cells + 2U);

	c[C_LINK].kind = 9;
	put(cells + 2U, c);
}

static void
owner_twice(void)
{
	IN_CELL(C_FOLDER, ADVFS5_CR_EXTENTS, advfs5_extent_t,
	    r[0].at = ADVFS_W64(advfs5_addr(1, new + B_DATA)));
}

static void
behind_end(void)
{
	advfs5_tree_t *t = get(new + B_LEAF2);
	advfs5_extent_t *e = (void *)(t + 1);

	e[1].at = ADVFS_W64(advfs5_addr(1, nblk));
	put(new + B_LEAF2, t);
}

static void
tree_right(void)
{
	advfs5_tree_t *t = get(new + B_LEAF);

	t->right = 0;
	put(new + B_LEAF, t);
}

/* That is no address, and not the one of its neighbour */
static void
tree_next(void)
{
	advfs5_tree_t *t = get(new + B_TREE);

	t->right = UINT64_MAX;
	put(new + B_TREE, t);
}

static void
tree_order(void)
{
	advfs5_tree_t *t = get(new + B_LEAF);
	advfs5_extent_t *e = (void *)(t + 1);

	e[1].off = ADVFS_W64(2ULL);
	put(new + B_LEAF, t);
}

static void
tree_owner(void)
{
	advfs5_tree_t *t = get(new + B_LEAF2);
	advfs5_blk_t *b = (void *)((uint8_t *)t - sizeof(advfs5_blk_t));

	b->file = ADVFS_W64((uint64_t)F_TINY);
	put(new + B_LEAF2, t);
}

static void
tree_mark(void)
{
	advfs5_area_t *a = get(summary + 1U);

	a[new / advfs5_group_blks(bs)].flags = 0;
	put(summary + 1U, a);
}

/* The names in the root folder: ".", "..", tree, tiny, link, folder, attr */
static void
name_twice(void)
{
	advfs5_folder_t *h = get(root);

	memcpy(entry(h, 3) + 1, "tree", 4);
	put(root, h);
}

/* A terminal would take the byte as the start of a command */
static void
name_byte(void)
{
	advfs5_folder_t *h = get(root);

	*(uint8_t *)(entry(h, 3) + 1) = 0x9b;
	entry(h, 3)->type = ADVFS5_FT_FIFO;
	put(root, h);
}

static void
name_file(void)
{
	advfs5_folder_t *h = get(root);

	entry(h, 3)->file = ADVFS_W64(99ULL);
	put(root, h);
}

static void
name_reuse(void)
{
	advfs5_folder_t *h = get(root);

	entry(h, 3)->reuse = ADVFS_W32(REUSE - 1U);
	put(root, h);
}

static void
name_type(void)
{
	advfs5_folder_t *h = get(root);

	entry(h, 3)->type = ADVFS5_FT_SOCK;
	put(root, h);
}

/* The name of a folder says that it is a file, which its blocks do not */
static void
name_no_folder(void)
{
	advfs5_folder_t *h = get(root);

	entry(h, 5)->type = ADVFS5_FT_REG;
	put(root, h);
}

/* The cell of a folder says that it is something else, or that of a file that
 * it is a link */
static void
mode(uint32_t cell, uint32_t type)
{
	IN_CELL(cell, ADVFS5_CR_FILE, advfs5_file_t,
	    r->mode = ADVFS_W16((uint16_t)(type << ADVFS5_FT_SHIFT)));
}

static void
folder_file(void)
{
	mode(C_FOLDER, ADVFS5_FT_REG);
}

static void
folder_link(void)
{
	mode(C_FOLDER, ADVFS5_FT_LNK);
}

static void
file_link(void)
{
	mode(C_TINY, ADVFS5_FT_LNK);
}

static void half(uint64_t blk);

/* The block above the leaves */
static void
tree_half(void)
{
	half(new + B_TREE);
}

/* As it was before there was a second leaf */
static void
tree_old(void)
{
	advfs5_tree_t *t = get(new + B_TREE);

	t->count = ADVFS_W32(1);
	memset((advfs5_extent_t *)(void *)(t + 1) + 1, 0,
	    sizeof(advfs5_extent_t));
	put(new + B_TREE, t);
}

static void
tree_none(void)
{
	static const uint8_t none[512];

	CHECK(pwrite(fd, none, sizeof(none), (off_t)((new + B_TREE) * bs)) ==
	    (ssize_t)sizeof(none));
}

/* The cell is older or newer than the tree */
static void
pieces(uint64_t n)
{
	IN_CELL(C_TREE, ADVFS5_CR_ROOT, advfs5_root_t,
	    r->count = ADVFS_W64(n));
	IN_CELL(C_TREE, ADVFS5_CR_FILE, advfs5_file_t,
	    r->extents = ADVFS_W64(n));
}

static void
tree_count(void)
{
	pieces(7);
}

static void
tree_count_low(void)
{
	pieces(3);
}

/* Another first leaf, whose neighbour is the second one */
static void
leaf_twice(void)
{
	half(new + B_TREE);
	leaf(B_FREE, 0, 3, advfs5_addr(1, new + B_LEAF2));
	set_bits(new + B_FREE, 1, true, 0);
}

/* The same, but nobody uses it any more */
static void
leaf_freed(void)
{
	half(new + B_TREE);
	leaf(B_FREE, 0, 3, advfs5_addr(1, new + B_LEAF2));
	set_bits(new + B_LEAF, 1, true, ADVFS5_AREA_TREES);
}

/* The tree gets three levels: two blocks above two leaves each */
#define B_MID		B_FREE
#define B_MID2		(B_FREE + 1U)
#define B_LEAF3		(B_FREE + 2U)
#define B_LEAF4		(B_FREE + 3U)

static void
mid(uint32_t b, uint32_t level, uint64_t first, uint32_t child, uint64_t second,
    uint32_t child2, uint64_t end, uint64_t right)
{
	advfs5_tree_t *t = init(ADVFS5_BLK_TREE, 1, F_TREE, REUSE, 0);
	advfs5_extent_t *e = (void *)(t + 1);

	t->type = ADVFS_W16(ADVFS5_TREE_EXTENTS);
	t->version = ADVFS5_TREE_VERSION;
	t->level = (uint8_t)level;
	t->count = ADVFS_W32(2);
	t->first = ADVFS_W64(first);
	t->end = ADVFS_W64(end);
	t->right = ADVFS_W64(right);
	e[0].off = ADVFS_W64(first);
	e[0].at = ADVFS_W64(advfs5_addr(1, new + child));
	e[1].off = ADVFS_W64(second);
	e[1].at = ADVFS_W64(advfs5_addr(1, new + child2));
	put(new + b, t);
}

static void
three_levels(void)
{
	leaf(B_LEAF, 0, 2, advfs5_addr(1, new + B_LEAF3));
	leaf(B_LEAF3, 2, 1, advfs5_addr(1, new + B_LEAF4));
	leaf(B_LEAF4, 3, 1, advfs5_addr(1, new + B_LEAF2));
	leaf(B_LEAF2, 4, 1, 0);
	mid(B_MID, 1, 0, B_LEAF, 2, B_LEAF3, 3, advfs5_addr(1, new + B_MID2));
	mid(B_MID2, 1, 3, B_LEAF4, 4, B_LEAF2, UINT64_MAX, 0);
	mid(B_TREE, 2, 0, B_MID, 3, B_MID2, UINT64_MAX, 0);
	set_bits(new + B_FREE, 4, true, ADVFS5_AREA_TREES);
	IN_CELL(C_TREE, ADVFS5_CR_ROOT, advfs5_root_t, r->height = 3);
	IN_CELL(C_TREE, ADVFS5_CR_FILE, advfs5_file_t,
	    r->blks = ADVFS_W64(ADVFS_R64(r->blks) + 4U));
	IN_CELL(C_FSET, ADVFS5_CR_FILESET, advfs5_fileset_t,
	    r->blks = ADVFS_W64(ADVFS_R64(r->blks) + 4U));
}

/* Both the cell and the name of a folder say that it is something else */
static void
folder_both(uint32_t type, uint32_t name)
{
	advfs5_folder_t *h = get(root);

	mode(C_FOLDER, type);
	entry(h, 5)->type = (uint8_t)name;
	put(root, h);
}

static void
folder_reg_fifo(void)
{
	folder_both(ADVFS5_FT_REG, ADVFS5_FT_FIFO);
}

static void
folder_reg_reg(void)
{
	folder_both(ADVFS5_FT_REG, ADVFS5_FT_REG);
}

static void
file_fifo(void)
{
	mode(C_ATTR, ADVFS5_FT_FIFO);
}

static void
link_file(void)
{
	mode(C_LINK, ADVFS5_FT_REG);
}

static void
root_file(void)
{
	mode(C_ROOT, ADVFS5_FT_REG);
}

static void
name_folder(void)
{
	add_name(new + B_FOLDER, "again2", F_FOLDER, REUSE, ADVFS5_FT_DIR);
}

static void
name_dots(void)
{
	advfs5_folder_t *h = get(new + B_FOLDER);

	entry(h, 1)->reuse = ADVFS_W32(9);
	put(new + B_FOLDER, h);
}

static void
folder_largest(void)
{
	advfs5_folder_t *h = get(root);

	h->largest = ADVFS_W16(8);
	put(root, h);
}

static void
folder_loop(void)
{
	advfs5_folder_t *h = get(root);

	/* Its only name is in itself */
	entry(h, 5)->file = 0;
	entry(h, 5)->name_len = 0;
	entry(h, 5)->type = 0;
	put(root, h);
	parent();
	name_folder();
}

static void
fileset_files(void)
{
	IN_CELL(C_FSET, ADVFS5_CR_FILESET, advfs5_fileset_t,
	    r->files = ADVFS_W64(7ULL));
}

static void
no_name(void)
{
	advfs5_folder_t *h = get(root);

	IN_CELL(C_LINK, ADVFS5_CR_FILE, advfs5_file_t, r->nlink = 0);
	entry(h, 4)->file = 0;
	entry(h, 4)->name_len = 0;
	entry(h, 4)->type = 0;
	memset(entry(h, 4) + 1, 0, 8);
	put(root, h);
}

/* A list of unfinished work with n equal entries */
static void
work(uint64_t set, uint64_t num, uint32_t reuse, uint32_t kind, uint32_t n)
{
	advfs5_cell_t *c;
	advfs5_extent_t *e;
	advfs5_file_t *f;
	advfs5_work_t *w;

	w = init(ADVFS5_BLK_WORK, 0, ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_WORK), 0,
	    0);
	while (n-- > 0) {
		w[n].file = ADVFS_W64(num);
		w[n].reuse = ADVFS_W32(reuse);
		w[n].kind = ADVFS_W16((uint16_t)kind);
		w[n].fileset = ADVFS_W64(set);
	}
	put(new + B_FREE, w);
	set_bits(new + B_FREE, 1, true, 0);
	c = get(cells + 1U);
	f = find(&c[ADVFS5_FIXED_WORK], ADVFS5_CR_FILE);
	f->extents = f->blks = ADVFS_W64(1ULL);
	f->size = ADVFS_W64((uint64_t)bs);
	e = rec(&c[ADVFS5_FIXED_WORK], ADVFS5_CR_EXTENTS, 2U * sizeof(*e));
	e[0].at = ADVFS_W64(advfs5_addr(1, new + B_FREE));
	e[1].off = ADVFS_W64(1ULL);
	put_fixed(c);
}

/* The same list with other entries */
static void
work_again(uint32_t kind, uint32_t n)
{
	advfs5_work_t *w = get(new + B_FREE);

	while (n-- > 0) {
		w[n] = w[0];
		w[n].kind = ADVFS_W16((uint16_t)kind);
	}
	put(new + B_FREE, w);
}

/* What the list can say of files that have names */
static void
work_named(void)
{
	work(1, F_TREE, REUSE, ADVFS5_WORK_DELETE, 1);
}

static void
work_folder(void)
{
	work(1, F_FOLDER, REUSE, ADVFS5_WORK_TRUNCATE, 1);
}

static void
work_reuse(void)
{
	work(1, F_TREE, REUSE + 1U, ADVFS5_WORK_TRUNCATE, 1);
}

static void
work_none(void)
{
	work(1, 1ULL << 40, REUSE, ADVFS5_WORK_DELETE, 1);
}

static void
work_set(void)
{
	work(7, F_TREE, REUSE, ADVFS5_WORK_TRUNCATE, 1);
}

/* The folder is deleted, but a program still has it open */
static void
open_folder(void)
{
	advfs5_folder_t *h;

	work(1, F_FOLDER, REUSE, ADVFS5_WORK_DELETE, 1);
	h = get(root);
	advfs5_folder_init((uint8_t *)h - sizeof(advfs5_blk_t), bs, 2, 1);
	put(root, h);
	add_name(root, "tree", F_TREE, REUSE, ADVFS5_FT_REG);
	add_name(root, "tiny", F_TINY, REUSE, ADVFS5_FT_REG);
	add_name(root, "link", F_LINK, REUSE, ADVFS5_FT_LNK);
	add_name(root, "attr", F_ATTR, REUSE, ADVFS5_FT_REG);
	h = get(new + B_FOLDER);
	/* It was in another one, which is gone and has given its number away */
	advfs5_folder_init((uint8_t *)h - sizeof(advfs5_blk_t), bs, F_TREE, 1);
	put(new + B_FOLDER, h);
	IN_CELL(C_FOLDER, ADVFS5_CR_FILE, advfs5_file_t, {
	    r->nlink = 0; r->parent = ADVFS_W64((uint64_t)F_TREE); });
	IN_CELL(C_TINY, ADVFS5_CR_FILE, advfs5_file_t,
	    r->nlink = ADVFS_W32(1));
	IN_CELL(C_ROOT, ADVFS5_CR_FILE, advfs5_file_t,
	    r->nlink = ADVFS_W32(2));
}

static void
work_no_name(void)
{
	open_folder();
	work_again(ADVFS5_WORK_TRUNCATE, 1);
}

static void
work_twice(void)
{
	open_folder();
	work_again(ADVFS5_WORK_DELETE, 2);
}

/* A file with this number was deleted before, and that entry is still there */
static void
work_old(void)
{
	advfs5_work_t *w;

	work_twice();
	w = get(new + B_FREE);
	w[0].reuse = ADVFS_W32(REUSE - 1U);
	put(new + B_FREE, w);
}

/* Its blocks are free, and then the power failed */
static void
no_blocks(void)
{
	advfs5_cell_t *c = get(cells + 2U);
	advfs5_file_t *f = find(&c[C_FOLDER], ADVFS5_CR_FILE);

	f->extents = f->blks = f->size = 0;
	c[C_FOLDER].used = ADVFS_W16((uint16_t)(sizeof(*f) + 8U));
	memset(c[C_FOLDER].recs + sizeof(*f) + 8U, 0,
	    sizeof(c[C_FOLDER].recs) - sizeof(*f) - 8U);
	put(cells + 2U, c);
	set_bits(new + B_FOLDER, 1, false, 0);
	IN_CELL(C_FSET, ADVFS5_CR_FILESET, advfs5_fileset_t,
	    r->blks = ADVFS_W64(ADVFS_R64(r->blks) - 1U));
}

/* A folder or a link that was deleted, but the list does not say so */
static void
empty_folder(void)
{
	advfs5_work_t *w;

	open_folder();
	no_blocks();
	w = get(new + B_FREE);
	memset(w, 0, sizeof(*w));
	put(new + B_FREE, w);
}

static void
empty_link(void)
{
	advfs5_folder_t *h = get(root);
	advfs5_file_t *f;
	advfs5_cell_t *c;

	advfs5_folder_remove((uint8_t *)h - sizeof(advfs5_blk_t), bs,
	    entry(h, 4));
	put(root, h);
	c = get(cells + 2U);
	f = find(&c[C_LINK], ADVFS5_CR_FILE);
	f->nlink = 0;
	f->size = 0;
	c[C_LINK].used = ADVFS_W16((uint16_t)(sizeof(*f) + 8U));
	memset(c[C_LINK].recs + sizeof(*f) + 8U, 0, sizeof(c->recs) -
	    sizeof(*f) - 8U);
	put(cells + 2U, c);
}

static void
open_parent(void)
{
	open_folder();
	IN_CELL(C_FOLDER, ADVFS5_CR_FILE, advfs5_file_t,
	    r->parent = ADVFS_W64((uint64_t)F_LINK));
}

/* No folder can have this number, and nothing says which is right */
static void
open_nowhere(void)
{
	open_folder();
	IN_CELL(C_FOLDER, ADVFS5_CR_FILE, advfs5_file_t, r->parent = 0);
}

/* The root can never be deleted */
static void
no_root(void)
{
	advfs5_folder_t *h;

	open_folder();
	IN_CELL(C_ROOT, ADVFS5_CR_FILE, advfs5_file_t, r->nlink = 0);
	h = get(root);
	advfs5_folder_init((uint8_t *)h - sizeof(advfs5_blk_t), bs, 2, 1);
	put(root, h);
}

static void
open_not_empty(void)
{
	open_folder();
	add_name(new + B_FOLDER, "again", F_TINY, REUSE, ADVFS5_FT_REG);
	IN_CELL(C_TINY, ADVFS5_CR_FILE, advfs5_file_t,
	    r->nlink = ADVFS_W32(2));
}

static void
newer(void)
{
	advfs5_cell_t *c = get(cells + 2U);

	((advfs5_cellrec_t *)(void *)c[C_TREE].recs)->version = 2;
	put(cells + 2U, c);
}

/* A later kind of fileset: even the list of its files can mean something else */
static void
set_mark(void)
{
	IN_CELL(C_FSET, ADVFS5_CR_FILESET, advfs5_fileset_t,
	    r->flags |= ADVFS_W32(0x40000000U));
}

static void
marked_free(void)
{
	set_bits(new + B_DATA, 1, false, 0);
}

static void
leaked(void)
{
	set_bits(new + B_FREE, 3, true, 0);
}

static void
end_free(void)
{
	const uint32_t bits = advfs5_group_blks(bs);

	set_bits(nblk / bits * bits + bits - 1U, 1, false, 0);
}

static void
sum_entry(void)
{
	advfs5_area_t *a = get(summary + 1U);

	a[0].free = ADVFS_W32(ADVFS_R32(a[0].free) - 1U);
	put(summary + 1U, a);
}

static void
sum_header(void)
{
	advfs5_summary_t *s = get(summary);

	s->levels = 2;
	put(summary, s);
}

static void
fixed_copy(void)
{
	advfs5_cell_t *c = get(cells + 1U);

	c[ADVFS5_FIXED_WORK].reuse = ADVFS_W32(1);
	put(cells + 1U, c);
}

static void
one_copy(void)
{
	const uint32_t zero = 0;

	CHECK(pwrite(fd, &zero, 4, (off_t)((cells + 1U) * bs + 200U)) == 4);
}

/* The cell file has another block with the fixed cells than the header */
static void
other_first(void)
{
	advfs5_cell_t *c = get(cells + 1U);
	advfs5_cell_t *f = &c[ADVFS5_FIXED_CELLS];
	advfs5_extent_t *e = find(f, ADVFS5_CR_EXTENTS);
	advfs5_cellrec_t *r = (advfs5_cellrec_t *)(void *)e - 1;
	const uint32_t more = 2U * sizeof(*e);

	/* Nothing is behind it in the cell */
	CHECK((uint8_t *)r + ADVFS_R16(r->len) == f->recs +
	    ADVFS_R16(f->used));
	r->len = ADVFS_W16((uint16_t)(ADVFS_R16(r->len) + more));
	f->used = ADVFS_W16((uint16_t)(ADVFS_R16(f->used) + more));
	e[3] = e[1];
	e[1].off = ADVFS_W64(1ULL);
	e[1].at = ADVFS_W64(advfs5_addr(1, new + B_FREE));
	e[2].off = ADVFS_W64(2ULL);
	e[2].at = ADVFS_W64(advfs5_addr(1, cells + 2U));
	((advfs5_file_t *)find(f, ADVFS5_CR_FILE))->extents = ADVFS_W64(3ULL);
	put_fixed(c);
	put(new + B_FREE, c);
	set_bits(new + B_FREE, 1, true, 0);
}

static void
volume_member(void)
{
	IN_FIXED(ADVFS5_FIXED_VOLUME, ADVFS5_CR_VOLUME, advfs5_volume_t,
	    r->member = ADVFS_W64(7ULL));
}

static void
volume_reserve(void)
{
	IN_FIXED(ADVFS5_FIXED_VOLUME, ADVFS5_CR_VOLUME, advfs5_volume_t,
	    r->reserve = ADVFS_W64(nblk + 1U));
}

static void
next_member(void)
{
	IN_FIXED(ADVFS5_FIXED_FS, ADVFS5_CR_FS, advfs5_fs_t,
	    r->next_member = ADVFS_W64(1ULL));
}

static void
table_size(void)
{
	IN_FIXED(ADVFS5_FIXED_FS, ADVFS5_CR_VOLS, advfs5_vols_t,
	    ((advfs5_vol_t *)(r + 1))->blk_cnt = ADVFS_W64(nblk + 9U));
}

/* The last block has the far copy of the header */
static void
table_small(void)
{
	IN_FIXED(ADVFS5_FIXED_FS, ADVFS5_CR_VOLS, advfs5_vols_t,
	    ((advfs5_vol_t *)(r + 1))->blk_cnt = ADVFS_W64(nblk - 1U));
}

/* A record that is not known, in the second cell of the table */
static void
table_newer(void)
{
	advfs5_cell_t *c = get(cells + 2U), *more = &c[C_ATTR2];
	advfs5_cellrec_t *r = (void *)more->recs;

	memset(more, 0, sizeof(*more));
	more->file = ADVFS_W64(ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FS));
	more->kind = ADVFS5_CELL_MORE;
	more->place = ADVFS_W16(1);
	more->used = ADVFS_W16(8);
	r->type = ADVFS_W16(77);
	r->len = ADVFS_W16(8);
	r->version = 1;
	put(cells + 2U, c);
	c = get(cells + 1U);
	c[ADVFS5_FIXED_FS].next = ADVFS_W64(advfs5_cell_addr(1, 2, C_ATTR2));
	put_fixed(c);
	IN_FIXED(ADVFS5_FIXED_FS, ADVFS5_CR_FS, advfs5_fs_t,
	    { r->nr_vols = ADVFS_W16(2); r->next_member = ADVFS_W64(3ULL); });
}

static void
bitmap_short(void)
{
	IN_FIXED(ADVFS5_FIXED_BITMAP, ADVFS5_CR_EXTENTS, advfs5_extent_t,
	    r[1].off = ADVFS_W64(ADVFS_R64(r[1].off) - 1U));
	IN_FIXED(ADVFS5_FIXED_BITMAP, ADVFS5_CR_FILE, advfs5_file_t,
	    { r->blks = ADVFS_W64(ADVFS_R64(r->blks) - 1U);
	    r->size = ADVFS_W64(ADVFS_R64(r->size) - bs); });
}

/* A file of the metadata without contents */
static void
empty(uint32_t n)
{
	advfs5_cell_t *c = get(cells + 1U);
	advfs5_file_t *f = find(&c[n], ADVFS5_CR_FILE);

	f->size = f->blks = f->extents = 0;
	c[n].used = ADVFS_W16(sizeof(advfs5_cellrec_t) + sizeof(*f));
	memset(c[n].recs + sizeof(advfs5_cellrec_t) + sizeof(*f), 0,
	    sizeof(c[n].recs) - sizeof(advfs5_cellrec_t) - sizeof(*f));
	put_fixed(c);
}

static void
bitmap_empty(void)
{
	empty(ADVFS5_FIXED_BITMAP);
}

static void
summary_empty(void)
{
	empty(ADVFS5_FIXED_SUMMARY);
}

/* A folder with a huge piece on a volume that is not given */
static void
in_table(void)
{
	IN_FIXED(ADVFS5_FIXED_FS, ADVFS5_CR_VOLS, advfs5_vols_t, {
	    advfs5_vol_t *v = (void *)(r + 1);
	    advfs5_cellrec_t *h = (advfs5_cellrec_t *)(void *)r - 1;
	    h->len = ADVFS_W16((uint16_t)(ADVFS_R16(h->len) + sizeof(*v)));
	    c_[ADVFS5_FIXED_FS].used = ADVFS_W16((uint16_t)(ADVFS_R16(
	    c_[ADVFS5_FIXED_FS].used) + sizeof(*v)));
	    r->count = ADVFS_W16(2);
	    v[1].vd_index = ADVFS_W16(2);
	    v[1].state = ADVFS_W16(ADVFS5_VOL_IN_USE);
	    v[1].blk_cnt = v[0].blk_cnt;
	    v[1].member = ADVFS_W64(2ULL); });
	IN_FIXED(ADVFS5_FIXED_FS, ADVFS5_CR_FS, advfs5_fs_t,
	    { r->nr_vols = ADVFS_W16(2); r->next_member = ADVFS_W64(3ULL); });
}

static void
other_volume(void)
{
	in_table();
	IN_CELL(C_FOLDER, ADVFS5_CR_EXTENTS, advfs5_extent_t, {
	    r[0].at = ADVFS_W64(advfs5_addr(2, 64));
	    r[1].off = ADVFS_W64(1ULL << 40); });
	IN_CELL(C_FOLDER, ADVFS5_CR_FILE, advfs5_file_t,
	    r->size = ADVFS_W64((uint64_t)bs << 40));
}

/* A piece on a volume that the table does not have, instead of its blocks */
static void
no_volume(void)
{
	IN_CELL(C_FOLDER, ADVFS5_CR_EXTENTS, advfs5_extent_t, {
	    set_bits(advfs5_addr_blk(ADVFS_R64(r[0].at)), 1, false, 0);
	    r[0].at = ADVFS_W64(advfs5_addr(9, 64)); });
}

static void
new_seq(void)
{
	uint8_t *p = (uint8_t *)get(cells + 2U) - sizeof(advfs5_blk_t);

	advfs5_blk_seal(p, bs, 999);
	CHECK(pwrite(fd, p, bs, (off_t)((cells + 2U) * bs)) == (ssize_t)bs);
}

/* A block that was written to its place from segment seq */
static void
put_seq(uint64_t blk, void *p, uint64_t seq)
{
	uint8_t *b = (uint8_t *)p - sizeof(advfs5_blk_t);

	((advfs5_blk_t *)(void *)b)->addr = ADVFS_W64(advfs5_addr(vol, blk));
	advfs5_blk_seal(b, bs, seq);
	CHECK(pwrite(fd, b, bs, (off_t)(blk * bs)) == (ssize_t)bs);
}

/* The contents of "tiny" move to the next cell, behind an attribute */
static void
tiny_later(void)
{
	advfs5_cell_t *c = get(cells + 2U);
	advfs5_cell_t *t = &c[C_TINY], *more = &c[C_ATTR2];
	const uint8_t *data = find(t, ADVFS5_CR_DATA);
	const uint32_t len = 8U + 16U, at = (uint32_t)(data - 8 - t->recs);
	uint8_t part[24];

	memcpy(part, t->recs + at, len);
	memmove(t->recs + at, t->recs + at + len, sizeof(t->recs) - at - len);
	memset(t->recs + sizeof(t->recs) - len, 0, len);
	t->used = ADVFS_W16((uint16_t)(ADVFS_R16(t->used) - len));
	t->next = ADVFS_W64(advfs5_cell_addr(1, 2, C_ATTR2));
	*more = *t;
	more->kind = ADVFS5_CELL_MORE;
	more->place = ADVFS_W16(1);
	more->next = 0;
	more->used = ADVFS_W16((uint16_t)len);
	memset(more->recs, 0, sizeof(more->recs));
	memcpy(more->recs, part, len);
	put(cells + 2U, c);
}

/* A record in a later cell that forbids to use the file */
static void
newer_later(void)
{
	advfs5_cell_t *c = get(cells + 2U);
	advfs5_cellrec_t *r = (void *)c[C_ATTR2].recs;

	r = (void *)(c[C_ATTR2].recs + ADVFS_R16(c[C_ATTR2].used));
	r->type = ADVFS_W16(77);
	r->len = ADVFS_W16(8);
	r->version = 1;
	c[C_ATTR2].used = ADVFS_W16((uint16_t)(ADVFS_R16(c[C_ATTR2].used) +
	    8U));
	put(cells + 2U, c);
}

static void
sets_hole(void)
{
	IN_FIXED(ADVFS5_FIXED_FILESETS, ADVFS5_CR_EXTENTS, advfs5_extent_t,
	    r[0].at = ADVFS_W64((uint64_t)ADVFS5_EXT_HOLE));
}

/* The directory of filesets goes on for 2^34 blocks on volume 2 */
static void
sets_far(void)
{
	in_table();
	IN_FIXED(ADVFS5_FIXED_FILESETS, ADVFS5_CR_EXTENTS, advfs5_extent_t, {
	    advfs5_cellrec_t *h = (advfs5_cellrec_t *)(void *)r - 1;
	    h->len = ADVFS_W16((uint16_t)(ADVFS_R16(h->len) + sizeof(*r)));
	    c_[ADVFS5_FIXED_FILESETS].used = ADVFS_W16((uint16_t)(ADVFS_R16(
	    c_[ADVFS5_FIXED_FILESETS].used) + sizeof(*r)));
	    r[1].at = ADVFS_W64(advfs5_addr(2, 64));
	    r[2].off = ADVFS_W64(1ULL << 34);
	    r[2].at = 0; });
	IN_FIXED(ADVFS5_FIXED_FILESETS, ADVFS5_CR_FILE, advfs5_file_t,
	    r->extents = ADVFS_W64(2));
}

static const struct damage {
	void		(*make)(void);
	const char	*text;
} damages[] = {
	{ bad_reuse,	"file 17 is in cell 1.2.3, but its entry does not" },
	{ no_volume,	"on volume 9, which there is not" },
	{ new_seq,	"a block has a change from segment 999" },
	{ lost_file,	"file 18 is in cell 1.2.4, but its entry is free" },
	{ swapped,	"file 19 is in cell 1.2.5, but its entry does not" },
	{ lost_set,	"filesets: file 1 is in cell 1.2.0, but its entry is" },
	{ lost_first,	"cell 1.2.7 is a part of a file that does not exist" },
	{ lost_blks,	"the entry of file 16 does not lead to a cell of" },
	{ cell_twice,	"cell 1.2.4 is in use, but nothing leads to it" },
	{ cell_twice_free, "file 17 is in cell 1.2.3, but its entry is free" },
	{ two_numbers,	"the entry of file 21 does not lead to a cell of" },
	{ files_map,	"block 1 is not full, but its map" },
	{ cells_map,	"but its map" },
	{ blks,		"and not 1" },
	{ nlink,	"has 2 names, and not 3" },
	{ tiny_size,	"it has 5 bytes, and not 6" },
	{ folder_size,	"a folder with 1 blocks" },
	{ folder_small,	"a folder with 1 blocks and 0 bytes" },
	{ folder_short,	"blocks that nothing leads to can be theirs" },
	{ file_short,	"blocks that nothing leads to can be theirs" },
	{ parent,	"says that it is in folder 19" },
	{ attr_value,	"wrong length or checksum" },
	{ attr_part,	"is not where it should be" },
	{ attr_end,	"a record has a wrong length" },
	{ attr_end,	"but nothing leads to it" },
	{ attr_blks,	"wrong checksum" },
	{ chain_loop,	"has another owner too" },
	{ far_cell,	"their file cannot be used" },
	{ cell_kind,	"cell 1.2.4: " },
	{ owner_twice,	"1 blocks have another owner too" },
	{ behind_end,	"[ERR]" },
	{ tree_right,	"file 16 of fileset 1: " },
	{ tree_order,	"file 16 of fileset 1: " },
	{ tree_owner,	"file 16 of fileset 1: " },
	{ tree_mark,	"has blocks of trees" },
	{ name_twice,	"the name \"tree\" is there twice" },
	{ name_file,	"leads to file 99, which does not exist" },
	{ name_reuse,	"is from another file" },
	{ name_type,	"\"tiny\" has the wrong type" },
	{ name_byte,	"\"\\x9biny\" has the wrong type" },
	{ name_no_folder, "\"folder\" has the wrong type" },
	{ root_file,	"[ERR]" },
	{ tree_half,	"wrong checksum; the blocks below it say what was" },
	{ tree_old,	"; the blocks below it say what was there" },
	{ tree_next,	"; the blocks below it say what was there" },
	{ tree_count,	"its tree has 5 pieces, but should have 7" },
	{ folder_file,	"19 is a regular file, but has blocks of a folder" },
	{ folder_link,	"19 is a symbolic link, but has blocks of a folder" },
	{ folder_reg_fifo, "19 is a regular file, but has blocks of a folder" },
	{ folder_reg_reg, "19 is a regular file, but has blocks of a folder" },
	{ file_link,	"is a regular file, but file 17 is a symbolic" },
	{ file_fifo,	"is a regular file, but file 20 is a special" },
	{ link_file,	"is a symbolic link, but file 18 is a regular" },
	{ name_folder,	"is another name of folder 19" },
	{ name_dots,	"\"..\" leads to file 2" },
	{ folder_largest, "largest" },
	{ folder_loop,	"folder 19 is not below the root, but below itself" },
	{ fileset_files, "it has 6 files with" },
	{ no_name,	"is not in the list of unfinished work" },
	{ work_named,	"file 16 is to be deleted, but has 1 names" },
	{ work_folder,	"truncated, but is not a regular file" },
	{ work_reuse,	"file 16 is in the list of unfinished work, but does" },
	{ work_none,	"in the list of unfinished work, but does not exist" },
	{ work_set,	"is in fileset 7, which cannot be used" },
	{ work_no_name,	"file 19 is to be truncated, but has no name" },
	{ work_twice,	"file 19 is to be deleted twice" },
	{ empty_folder,	"file 19 has no name and no contents, and is not in" },
	{ empty_link,	"file 18 has no name and no contents, and is not in" },
	{ open_parent,	"\"..\" leads to file 16" },
	{ no_root,	"file 2 has 2 names, and not 0" },
	{ open_not_empty, "has no name, but \"again\" is in it" },
	{ newer,	"it has a newer version" },
	{ set_mark,	"fileset 1: it has something that is not known here" },
	{ marked_free,	"are in use, but marked free" },
	{ leaked,	"[LEAK]" },
	{ end_free,	"blocks behind its end are marked free" },
	{ sum_entry,	"does not agree with the bitmap" },
	{ sum_header,	"wrong header: 2 levels" },
	{ fixed_copy,	"the copy is different" },
	{ one_copy,	"fixed cells of volume 1: " },
	{ other_first,	"but the header says block" },
	{ volume_member, "its record says member 7" },
	{ volume_reserve, "more blocks are held back" },
	{ next_member,	"[ERR]" },
	{ table_size,	"and not" },
	{ table_small,	"volume 1 has no block" },
	{ table_newer,	"table of volumes: it has something that is not known" },
	{ bitmap_short,	"[ERR]" },
	{ bitmap_empty,	"bitmap of volume 1: it is empty" },
	{ summary_empty, "summary of volume 1: it is empty" },
	{ other_volume,	"" },
};

/* All blocks that the functions above change */
static void
keep(uint8_t *mem, bool restore)
{
	const uint64_t copy = ADVFS_R64(hdr.meta_copy);
	/* The log can be behind the metadata */
	const uint64_t log = ADVFS_R64(hdr.log_blk);
	const struct { uint64_t at, n; } part[] = {
		{ cells, log > cells && log - cells < 64U ? log - cells :
		    64U }, { new, NEW_BLKS }, { copy, 1 },
	};
	size_t len;
	uint32_t i;

	for (i = 0; i < 3U; i++, mem += len) {
		len = (size_t)part[i].n * bs;
		CHECK((restore ? pwrite(fd, mem, len, (off_t)(part[i].at * bs))
		    : pread(fd, mem, len, (off_t)(part[i].at * bs))) ==
		    (ssize_t)len);
	}
}

/* ------------------------------------------------------------------ */
/* Copies of the metadata                                             */
/* ------------------------------------------------------------------ */

/* Whether the file has these bytes */
static bool
has(const char *name, const void *data, size_t len)
{
	const uint8_t *want = data;
	const int f = open(name, O_RDONLY);
	uint8_t buf[65536 + 64];
	off_t pos = 0;
	bool yes = false;
	ssize_t n;
	size_t i;

	CHECK(f >= 0 && len <= 64U);
	while (f >= 0 && !yes && (pos = lseek(f, pos, SEEK_DATA)) >= 0 &&
	    (n = pread(f, buf, sizeof(buf), pos)) > 0) {
		for (i = 0; !yes && i + len <= (size_t)n; i++)
			yes = buf[i] == want[0] &&
			    memcmp(buf + i, want, len) == 0;
		pos += n > 64 ? n - 64 : n;
	}
	if (f >= 0)
		close(f);
	return yes;
}

/* No name, value or target of make_files() */
static bool
private(const char *name)
{
	static const char *const word[] = { "again", "folder", "hello",
	    "short", "vvvvv" };
	uint8_t value[16];
	uint32_t i, k;

	for (i = 0; i < sizeof(word) / sizeof(word[0]); i++) {
		if (has(name, word[i], strlen(word[i])))
			return false;
	}
	/* Both parts of the long value */
	for (k = 32; k <= 208U; k += 176U) {
		for (i = 0; i < sizeof(value); i++)
			value[i] = (uint8_t)(k + i);
		if (has(name, value, sizeof(value)))
			return false;
	}
	return true;
}

/*
 * The check says the same of a plain copy, whatever is wrong with the volume.
 * One with other names never shows the old ones, and has no errors if the
 * volume has none.
 */
static void
dumps(int line, size_t n)
{
	static char want[sizeof(out)];
	char copy[64], args[80];
	advfs5_check_res_t was;
	struct stat a, b;
	int rc, left;
	bool hidden;

	rc = check();
	was = res;
	strcpy(want, out);
	/* Not in the copy, which has no contents of files */
	hidden = strstr(want, "has blocks of a folder") != NULL;
	snprintf(copy, sizeof(copy), "%s.dump", path);
	snprintf(args, sizeof(args), "metadump -n %s", copy);
	left = run(ADVFSDB_PATH, "", args);
	if (left == 1 && strstr(out, "are left out") != NULL) {
		/* A damaged block, so something is wrong with both */
		CHECK(was.nerr + was.nfix > 0);
		CHECK(check_at(copy) != ADVFS_E_OK || res.nerr + res.nfix > 0);
	} else if (left != (rc != ADVFS_E_OK || was.nerr > 0 || was.missing) ||
	    check_at(copy) != rc || (!hidden && (strcmp(want, out) != 0 ||
	    memcmp(&was, &res, sizeof(was)) != 0))) {
		printf("FAIL: line %d: blocks of %u, damage %zu: the copy "
		    "gives\n%s\nand not\n%s\n", line, bs, n, out, want);
		nfail++;
	}
	CHECK(stat(path, &a) == 0 && stat(copy, &b) == 0 &&
	    a.st_size == b.st_size && (b.st_mode & 0777) == 0600);
	(void)unlink(copy);

	snprintf(args, sizeof(args), "metadump %s", copy);
	rc = run(ADVFSDB_PATH, "", args);
	if (rc != 0 && (rc != 1 || was.nerr + was.nfix == 0)) {
		printf("FAIL: line %d: blocks of %u, damage %zu: %d\n%s\n",
		    line, bs, n, rc, out);
		nfail++;
	}
	CHECK(private(copy));
	rc = check_at(copy);
	if (was.nerr + was.nfix == 0 && (rc != ADVFS_E_OK || res.replay ||
	    res.nerr + res.nfix > 0 || res.nleak != was.nleak ||
	    res.nfile != was.nfile || res.nfolder != was.nfolder)) {
		printf("FAIL: line %d: blocks of %u, damage %zu: the copy with "
		    "other names gives\n%s\n", line, bs, n, out);
		nfail++;
	}
	(void)unlink(copy);
}

static void
damage(void)
{
	const char *text;
	uint8_t *mem = malloc((size_t)(64U + NEW_BLKS + 1U) * 65536U);
	size_t i;
	int rc;

	CHECK(mem != NULL);
	if (mem == NULL)
		return;
	keep(mem, false);
	for (i = 0; i < sizeof(damages) / sizeof(damages[0]); i++) {
		damages[i].make();
		rc = check();
		if (rc != ADVFS_E_OK || res.nerr + res.nfix + res.nleak == 0 ||
		    strstr(out, damages[i].text) == NULL) {
			printf("FAIL: blocks of %u, damage %zu, \"%s\" is not "
			    "found (%d):\n%s\n", bs, i, damages[i].text, rc,
			    out);
			nfail++;
		}
		CHECK(damages[i].make != table_newer || res.newer);
		dumps(__LINE__, i);
		keep(mem, true);
	}
	/* All owners have a name */
	owner_twice();
	CHECK(check() == ADVFS_E_OK && strstr(out, "       file 16 of fileset "
	    "1 has blocks ") != NULL && strstr(out, "       file 19 of fileset "
	    "1 has blocks ") != NULL);
	keep(mem, true);
	IN_CELL(C_FOLDER, ADVFS5_CR_EXTENTS, advfs5_extent_t,
	    r[0].at = ADVFS_W64(advfs5_addr(1, ADVFS_R64(hdr.log_blk) + 3U)));
	CHECK(check() == ADVFS_E_OK && strstr(out, "       log of volume 1 has "
	    "blocks ") != NULL && strstr(out, "       file 19 of fileset 1 has "
	    "blocks ") != NULL);
	keep(mem, true);
	/* Only a part of the tree is good */
	owner_twice();
	half(new + B_LEAF2);
	CHECK(check() == ADVFS_E_OK && strstr(out, "       file 16 of fileset "
	    "1 has blocks ") != NULL);
	keep(mem, true);
	/* The bitmap and the directory of files */
	IN_FIXED(ADVFS5_FIXED_BITMAP, ADVFS5_CR_EXTENTS, advfs5_extent_t,
	    r[0].at = ADVFS_W64(advfs5_addr(1, files)));
	CHECK(check() == ADVFS_E_OK && strstr(out, "       bitmap of volume 1 "
	    "has blocks ") != NULL && strstr(out, "       file directory of "
	    "fileset 1 has blocks ") != NULL);
	/* Each only once */
	text = strstr(out, "bitmap of volume 1 has blocks ");
	CHECK(text != NULL && strstr(text + 1, "bitmap of volume 1 has ") ==
	    NULL);
	text = strstr(out, "file directory of ");
	CHECK(text != NULL && strstr(text + 1, "file directory of ") == NULL);
	keep(mem, true);
	IN_FIXED(ADVFS5_FIXED_BITMAP, ADVFS5_CR_EXTENTS, advfs5_extent_t,
	    r[0].at = ADVFS_W64(advfs5_addr(1, filesets)));
	CHECK(check() == ADVFS_E_OK && strstr(out, "       directory of "
	    "filesets of volume 1 has blocks ") != NULL);
	keep(mem, true);
	work(1, F_TREE, REUSE, ADVFS5_WORK_TRUNCATE, 1);
	good(__LINE__);
	keep(mem, true);
	open_folder();
	good(__LINE__);
	CHECK(res.nfolder == 2);
	no_blocks();
	good(__LINE__);
	CHECK(res.nfolder == 2);
	keep(mem, true);
	no_blocks();
	CHECK(check() == ADVFS_E_OK &&
	    strstr(out, "a folder with 0 blocks and 0 bytes") != NULL);
	keep(mem, true);
	free(mem);
	good(__LINE__);
}

/* ------------------------------------------------------------------ */
/* advfsdb                                                            */
/* ------------------------------------------------------------------ */

#define DB(cmd, want, text)						\
	expect(__LINE__, run(ADVFSDB_PATH, opts, cmd), want, text)

static void
metadump(void)
{
	const char *opts = "";
	char copy[64], args[80], prog[512];
	int f;

	CHECK(!private(path));
	dumps(__LINE__, 0);
	snprintf(copy, sizeof(copy), "%s.dump", path);
	snprintf(args, sizeof(args), "metadump %s", copy);
	f = open(copy, O_WRONLY | O_CREAT | O_EXCL, 0600);
	CHECK(f >= 0 && write(f, "mine", 4) == 4 && close(f) == 0);
	DB(args, 1, "File exists");
	CHECK(has(copy, "mine", 4));
	(void)unlink(copy);
	DB("metadump", 2, "metadump [-n] <image>...");
	DB("metadump -n", 2, "an image for each volume");
	DB("metadump /dev/null/a /dev/null/b", 2, "an image for each volume");
	DB("metadump /dev/null/a", 1, "/dev/null/a: ");

	/* A log that cannot be read hides nothing else */
	snprintf(prog, sizeof(prog), "LD_PRELOAD=%s FAULT_ERRNO=6 "
	    "FAULT_PAGE=%u %s", FAULT_PATH,
	    (unsigned)(ADVFS_R64(hdr.log_blk) * bs / 8192U), ADVFSDB_PATH);
	expect(__LINE__, run(prog, "", args), 1,
	    "Not everything could be read.");
	CHECK(strstr(out, "io_fault") != NULL);
	CHECK(check_at(copy) == ADVFS_E_OK && res.nerr == 0 &&
	    res.nfile == 3 && res.nfolder == 2);
	(void)unlink(copy);
}

/* The header and its copies, with one change by the caller */
static void
put_hdrs(const advfs5_hdr_t *h, bool copies)
{
	const uint64_t pos[] = { ADVFS5_HDR_POS, ADVFS5_HDR_NEAR_POS,
	    ADVFS_R64(h->far_pos) };
	advfs5_hdr_t t = *h;
	uint32_t i;

	for (i = 0; i < (copies ? 3U : 1U); i++) {
		t.pos = ADVFS_W64(pos[i]);
		advfs5_hdr_seal(&t);
		CHECK(pwrite(fd, &t, sizeof(t), (off_t)pos[i]) ==
		    (ssize_t)sizeof(t));
	}
}

static void
put_hdr_at(const advfs5_hdr_t *h, uint64_t pos)
{
	advfs5_hdr_t t = *h;

	t.pos = ADVFS_W64(pos);
	advfs5_hdr_seal(&t);
	CHECK(pwrite(fd, &t, sizeof(t), (off_t)pos) == (ssize_t)sizeof(t));
}

static void
spoil(uint64_t pos)
{
	CHECK(pwrite(fd, "x", 1, (off_t)pos + 20) == 1);
}

static void
show(void)
{
	const char *opts = "", *text;
	char twice[64];
	uint8_t *mem = malloc((size_t)(64U + NEW_BLKS + 1U) * 65536U);
	advfs5_hdr_t h = hdr;
	uint32_t i;

	CHECK(mem != NULL);
	if (mem == NULL)
		return;
	keep(mem, false);

	DB("verify", 0, "3 files, 2 folders, 1 other, ");
	DB("verify", 0, "\nverify: OK\n");
	DB("volumes", 0, "  volume 1: in use, member 1, ");
	DB("volumes", 0, "  held back ");
	DB("volumes", 0, "  summary               2 blocks, ");
	CHECK(strstr(out, "  free ") != NULL);
	DB("fileset", 0, "Fileset 1 \"");
	DB("fileset", 0, "  files        6\n");
	DB("tag /attr", 0, "File 20, reuse ");
	DB("tag /attr", 0, "Cell 1: volume 1 block 2 cell ");
	DB("tag /attr", 0, "  record 6 (more of an attribute), version 1, ");

	DB("ls", 0, "  tag=16      tree\n");
	DB("ls /folder", 0, "  tag=17      again\n");
	CHECK(strstr(out, "tree") == NULL);
	DB("ls -l", 0, "-0644     2     0:0                5  tiny\n");
	CHECK(strstr(out, "l0644     1     0:0                6  link\n") !=
	    NULL);
	DB("ls /tiny", 1, "not a directory");

	DB("stat /tiny", 0, "Contents: in the cells\n");
	DB("stat /tiny", 0, "  user.test = \"short\"\n");
	DB("stat /link", 0, "Target: folder\n");
	DB("stat /attr", 0, "  user.test = 0x000102030405");
	CHECK(strstr(out, "f0f1f2f3\n") != NULL);
	DB("stat /tree", 0, "  user.test = \"vvvv");
	DB("stat '#16'", 0, "Extent map: 5 blocks, 5 pieces, 3 blocks of a "
	    "tree\n  blocks 0-0: volume 1 blocks ");
	CHECK(strstr(out, "\n  blocks 1-1: hole\n") != NULL);

	DB("cat /folder/again", 0, "hello");
	CHECK(strcmp(out, "hello") == 0);
	DB("cat /folder/../tiny", 0, "hello");
	DB("cat /tree | wc -c", 0, "");
	CHECK(strtoul(out, NULL, 10) == 5U * bs - 100U);

	DB("cat /tiny/x", 1, "a part of the path is not a folder");
	DB("cat /nothing", 1, "not found\n");
	DB("cat '#99'", 1, "there is no file 99");
	DB("cat '#1x'", 1, "this is not a number");
	DB("frag", 2, "does not know it yet");
	opts = "-f '#1'";
	DB("cat /tiny", 0, "hello");
	DB("verify", 2, "is not about one fileset");
	opts = "-f '#2'";
	DB("ls", 1, "there is no fileset 2");
	opts = "-f nothing";
	DB("ls", 1, "there is no fileset nothing");
	opts = "-r";
	DB("ls", 2, "not for volumes of version 5");
	opts = "-f homes";
	DB("header", 2, "is not about one fileset");
	opts = "-v 2";
	DB("block 0", 2, "volume 2 is not given");
	/* Twice the same one */
	snprintf(twice, sizeof(twice), "-V %s", path);
	opts = twice;
	DB("ls", 2, "are both volume 1");
	opts = "";

	/* What is damaged is named, and the rest is shown */
	attr_value();
	DB("stat /tiny", 1, "  user.test = [ERR]  it has a wrong checksum\n");
	DB("cat /tiny", 0, "hello");
	keep(mem, true);
	tiny_size();
	DB("cat /tiny 2>&1 | tr -d '\\0'", 0, "1 blocks could not be read");
	keep(mem, true);
	attr_part();
	DB("stat /attr", 1, "it has a part at a wrong place");
	keep(mem, true);
	tree_right();
	DB("stat /tree", 1, "not complete: ");
	DB("cat /tree 2>&1 | tr -d '\\0'", 0, "blocks could not be read");
	keep(mem, true);
	name_reuse();
	DB("ls -l", 1, "(STALE: another file has the number)");
	DB("cat /tiny", 1, "which does not exist any more");
	keep(mem, true);
	tiny_later();
	DB("cat /tiny", 0, "hello");
	CHECK(strcmp(out, "hello") == 0);
	keep(mem, true);
	newer_later();
	DB("stat /attr", 1, "something that is not known");
	keep(mem, true);
	folder_size();
	DB("ls /folder", 1, "  (1 damaged blocks or pieces)\n");
	DB("cat /folder/nothing", 1, "but the folder is damaged");
	keep(mem, true);
	IN_CELL(C_LINK, ADVFS5_CR_FILE, advfs5_file_t, r->size = 0);
	DB("stat '#18'", 1, "");
	keep(mem, true);
	sets_hole();
	DB("fileset", 1, "it has a hole");
	keep(mem, true);
	/* One message for all that is not there, and no wait */
	sets_far();
	for (i = 0; i < 2U; i++) {
		expect(__LINE__, run("timeout 20 " ADVFSDB_PATH, i == 0 ? "" :
		    "-f nothing", i == 0 ? "fileset" : "ls"), 1,
		    "directory of filesets: ");
		text = strstr(out, "volume 2 is missing");
		CHECK(text != NULL && strstr(text + 9, "volume 2") == NULL);
		CHECK(strstr(out, i == 0 ? "Fileset 1 \"" :
		    "there is no fileset nothing") != NULL);
	}
	DB("ls", 0, "  tag=16      tree\n");
	keep(mem, true);
	/* The only block with entries */
	CHECK(pwrite(fd, "damaged", 7, (off_t)((filesets + 1U) * bs + 200U)) ==
	    7);
	DB("fileset", 1, "directory of filesets: ");
	DB("ls", 1, "wrong checksum");
	keep(mem, true);
	name_file();
	DB("ls -l", 1, "? (no file)");
	keep(mem, true);
	bad_reuse();
	DB("cat /tiny", 1, "belongs to another file");
	keep(mem, true);
	leaked();
	DB("verify", 0, "[LEAK]");
	keep(mem, true);
	name_twice();
	DB("verify", 1, "\nverify: FAILED (");
	keep(mem, true);
	/* A block of a folder that is no block of a folder */
	i = 0;
	CHECK(pwrite(fd, &i, 4, (off_t)((new + B_FOLDER) * bs)) == 4);
	DB("ls /folder", 1, "  (1 damaged blocks or pieces)\n");
	DB("cat /folder/again", 1, "not found, but the folder is damaged");
	keep(mem, true);
	/* The header, which fsck calls an error too */
	spoil(ADVFS5_HDR_NEAR_POS);
	DB("verify", 0, "the copies of the header are not equal to it\n");
	put_hdrs(&hdr, true);
	spoil(ADVFS5_HDR_POS);
	DB("verify", 1, "the header is damaged, and one of its copies");
	CHECK(strstr(out, "verify: FAILED (1 error(s))\n") != NULL);
	put_hdrs(&hdr, true);
	h.ro_compat = ADVFS_W64(1ULL << 40);
	put_hdrs(&h, true);
	DB("verify", 1, "features that are not known here");
	DB("cat /tiny", 0, "hello");
	put_hdrs(&hdr, true);
	free(mem);
	good(__LINE__);
}

/* ------------------------------------------------------------------ */
/* fsck                                                               */
/* ------------------------------------------------------------------ */

/* A volume that is mounted read-only can be repaired, and then become writable.
 * The kernel notices it only by these: the header, the generation and the epoch
 * of the anchor, and the last segment of the log. */
struct mark {
	uint8_t		 hdr[4096];
	uint64_t	 generation, epoch, last;
};

static void
get_mark(struct mark *m)
{
	advfs5_jrnl_t j;
	advfs5_dev_t v;

	memset(m, 0, sizeof(*m));
	CHECK(pread(fd, m->hdr, sizeof(m->hdr), (off_t)ADVFS5_HDR_POS) ==
	    (ssize_t)sizeof(m->hdr));
	if (advfs5_vol_open(&v, path, false) == ADVFS_E_OK && v.h != NULL &&
	    advfs5_jrnl_load(&j, &v, 1) == ADVFS_E_OK) {
		m->generation = j.scan.anchor.generation;
		m->epoch = j.scan.anchor.epoch;
		m->last = j.scan.last.seq;
		advfs5_jrnl_free(&j);
	}
	advfs5_vol_close(&v);
}

/* A run that repairs something has to leave another mark, unless only the copies
 * of the header were written, which the kernel does not use */
static void
fsck_as(int line, const char *args, int want, const char *text, bool copies)
{
	struct mark old, now;
	int rc;

	get_mark(&old);
	rc = run(FSCK_PATH, args, "");
	expect(line, rc, want, text);
	get_mark(&now);
	if (rc != 1 || (memcmp(&old, &now, sizeof(old)) != 0) == !copies)
		return;
	printf("FAIL: line %d: the header and the log are %s\n", line,
	    copies ? "not as before" : "as before the repair");
	nfail++;
}

#define FSCK(args, want, text)						\
	fsck_as(__LINE__, args, want, text, false)
#define COPIES(args, want, text)					\
	fsck_as(__LINE__, args, want, text, true)

/* Leave this new contents of a block in the log, as before an unmount.  It
 * is the next epoch, and the numbers go on. */
static void
put_log(uint64_t blk, void *new_blk)
{
	struct advfs5_log_anchor a;
	struct advfs5_log_seg s;
	const uint64_t at = ADVFS_R64(hdr.log_blk) * bs;
	struct advfs5_log_build b;
	uint8_t sector[512], *page[48];
	advfs5_jrnl_t j;
	advfs5_dev_t v;
	uint32_t i, k;

	CHECK(advfs5_vol_open(&v, path, false) == ADVFS_E_OK);
	CHECK(advfs5_jrnl_load(&j, &v, 1) == ADVFS_E_OK);
	memset(&s, 0, sizeof(s));
	s.seq = j.scan.last.seq + 1U;
	memset(&a, 0, sizeof(a));
	a.generation = j.scan.anchor.generation + 1U;
	a.epoch = j.scan.anchor.epoch + 1U;
	a.tail_seq = a.durable_seq = s.seq;
	for (i = 0; i < 48U; i++) {
		page[i] = calloc(1, ADVFS5_LOG_PGSZ);
		CHECK(page[i] != NULL);
	}
	for (i = 0; i < 2U; i++) {
		advfs5_log_anchor_fill(sector, &j.geo, (int)i, &a);
		CHECK(pwrite(fd, sector, 512, (off_t)(at +
		    advfs5_log_anchor_off(&j.geo, (int)i))) == 512);
	}
	/* An empty segment, and one with the block */
	for (i = 0; i < 2U; i++) {
		advfs5_log_begin(&b, page, 48);
		if (i == 1)
			CHECK(advfs5_log_add_whole(&b, vol, blk,
			    (uint8_t *)new_blk - sizeof(advfs5_blk_t), bs));
		CHECK(advfs5_log_finish(&b, &j.geo, a.epoch, &s));
		for (k = 0; k < s.pages; k++)
			CHECK(pwrite(fd, page[k], ADVFS5_LOG_PGSZ, (off_t)(at +
			    advfs5_log_ring_off(&j.geo, s.pos + k))) ==
			    ADVFS5_LOG_PGSZ);
		s = (struct advfs5_log_seg){ .seq = s.seq + 1U,
		    .durable_seq = s.seq,
		    .first_txn = 1, .last_txn = 1, .prev_crc = s.crc,
		    .pos = s.pages };
	}
	for (i = 0; i < 48U; i++)
		free(page[i]);
	advfs5_jrnl_free(&j);
	advfs5_vol_close(&v);
}

/* The contents of file "tiny" are other ones in the log */
static void
log_tiny(const char *s)
{
	advfs5_cell_t *c = get(cells + 2U);
	advfs5_part_t *p = find(&c[C_TINY], ADVFS5_CR_DATA);

	memcpy(p + 1, s, strlen(s));
	put_log(cells + 2U, c);
}

static const uint8_t *
on_disk(void)
{
	advfs5_cell_t *c = get(cells + 2U);

	return (uint8_t *)find(&c[C_TINY], ADVFS5_CR_DATA) +
	    sizeof(advfs5_part_t);
}

/* The header is the one of mkfs again */
static void
same_header(void)
{
	advfs5_hdr_t h;

	CHECK(pread(fd, &h, sizeof(h), (off_t)ADVFS5_HDR_POS) ==
	    (ssize_t)sizeof(h) && memcmp(&h, &hdr, sizeof(h)) == 0);
}

#define SECRET	"old contents of the drive"

static void
secret(uint64_t pos)
{
	CHECK(pwrite(fd, SECRET, sizeof(SECRET), (off_t)pos) ==
	    (ssize_t)sizeof(SECRET));
}

/* A plain copy, where nothing may be of a file or of a time before.  It returns
 * how the copy of it went, and that of the check is in res. */
static int
plain(int line)
{
	char copy[64], args[80];
	int rc;

	snprintf(copy, sizeof(copy), "%s.dump", path);
	snprintf(args, sizeof(args), "metadump -n %s", copy);
	rc = run(ADVFSDB_PATH, "", args);
	if (has(copy, SECRET, sizeof(SECRET) - 1U)) {
		printf("FAIL: line %d: blocks of %u: the copy has old "
		    "contents\n", line, bs);
		nfail++;
	}
	CHECK(check_at(copy) == ADVFS_E_OK);
	(void)unlink(copy);
	return rc;
}

/* Text with a right checksum in a place of block blk that is not used, at byte
 * off behind its header.  A copy with other names does not have it. */
static void
spare_text(int line, uint64_t blk, uint32_t off)
{
	char copy[64], args[80];
	uint8_t *p = get(blk);

	/* Not more than the smallest field has */
	memcpy(p + off, "S3cr", 4);
	put(blk, p);
	if (blk == cells + 1U)
		put(ADVFS_R64(hdr.meta_copy), p);
	snprintf(copy, sizeof(copy), "%s.dump", path);
	snprintf(args, sizeof(args), "metadump %s", copy);
	(void)run(ADVFSDB_PATH, "", args);
	if (has(copy, "S3cr", 4)) {
		printf("FAIL: line %d: blocks of %u: the copy has text of "
		    "block %" PRIu64 "\n", line, bs, blk);
		nfail++;
	}
	CHECK(check_at(copy) == ADVFS_E_OK);
	(void)unlink(copy);
}

static void
spares(void)
{
	const uint32_t cell = 2U * (uint32_t)sizeof(advfs5_cell_t);
	const uint32_t end = bs - (uint32_t)sizeof(advfs5_blk_t) - 8U;
	uint8_t *mem = calloc(1, (size_t)(64U + NEW_BLKS + 1U) * bs);
	/* Some are fields, and fsck tells of them */
	const struct { uint64_t blk; uint32_t off; bool field; } at[] = {
		{ new + B_TREE, 36, true },	/* in its header */
		{ new + B_TREE, end, false },
		{ new + B_LEAF, end, false },
		{ files + 1U, 20U * 16U + 12U, true },
		{ files + 1U, 12, true },
		{ root, 4, true },
		{ summary, 5, true },
		{ summary, end, false },
		{ summary + 1U, end, false },
		{ bitmap + nblk / advfs5_group_blks(bs), end, false },
		{ cells + 2U, 33, true },
		{ cells + 2U, cell + 34U, true },
		{ cells + 2U, cell + 40U + 8U + 130U, true },	/* the file */
		{ cells + 1U, ADVFS5_FIXED_VOLUME * 496U + 40U + 8U + 30U,
		    true },
		{ cells + 1U, ADVFS5_FIXED_FS * 496U + 40U + 8U + 90U, true },
		{ cells + 1U, 7U * 496U + 100U, false },
	};
	const off_t log = (off_t)(ADVFS_R64(hdr.log_blk) * bs);
	char text[80], cmd[1024];
	advfs5_hdr_t h = hdr;
	advfs5_anchor_t a;
	uint32_t i;

	CHECK(mem != NULL);
	if (mem == NULL)
		return;
	keep(mem, false);
	for (i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
		spare_text(__LINE__, at[i].blk, at[i].off);
		(void)run(FSCK_PATH, "-n", "");
		snprintf(text, sizeof(text), "[NOTE] volume 1, block %" PRIu64
		    ": spare fields", at[i].blk);
		CHECK((strstr(out, text) != NULL) == at[i].field);
		CHECK((strstr(out, "[NOTE]") != NULL) == at[i].field);
		CHECK((strstr(out, "That is no damage") != NULL) ==
		    at[i].field);
		/* That is nothing to repair.  In the summary the text is longer
		 * than the field. */
		if (at[i].field && at[i].blk != summary) {
			FSCK("-n", 0, "\nCLEAN\n");
			FSCK("-y", 0, "\nCLEAN\n");
			CHECK(has(path, "S3cr", 4));
		}
		keep(mem, true);
	}
	CHECK(pread(fd, &a, sizeof(a), log) == (ssize_t)sizeof(a));
	a.spare2[5] = 1;
	a.crc32c = ADVFS_W32(advfs5_crc32c(&a, offsetof(advfs5_anchor_t,
	    crc32c)));
	CHECK(pwrite(fd, &a, sizeof(a), log) == (ssize_t)sizeof(a));
	FSCK("-n", 0, "[NOTE] log: spare fields of anchor A are not zero\n");
	a.spare2[5] = 0;
	a.crc32c = ADVFS_W32(advfs5_crc32c(&a, offsetof(advfs5_anchor_t,
	    crc32c)));
	CHECK(pwrite(fd, &a, sizeof(a), log) == (ssize_t)sizeof(a));
	/* That needs less than a MiB, and one page is not enough */
	snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_MEM=1 %s", FAULT_PATH,
	    FSCK_PATH);
	expect(__LINE__, run(cmd, "-n", ""), 0, "[NOTE] the check can need ");
	CHECK(strstr(out, "there are 0 MiB\n") != NULL);
	snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_MEM=4000 %s",
	    FAULT_PATH, FSCK_PATH);
	expect(__LINE__, run(cmd, "-n", ""), 0, "\nCLEAN\n");
	CHECK(strstr(out, "[NOTE]") == NULL);
	memcpy(h.spare3 + 8, "S3cr", 4);
	put_hdrs(&h, true);
	FSCK("-n", 0, "[NOTE] volume 1: spare fields of the header are not "
	    "zero\n");
	spare_text(__LINE__, root, 4);
	put_hdrs(&hdr, true);
	keep(mem, true);
	good(__LINE__);
	free(mem);
}

static void
secrets(void)
{
	const size_t len = (size_t)(64U + NEW_BLKS + 1U) * bs;
	const uint64_t log = ADVFS_R64(hdr.log_blk) * bs;
	uint8_t *mem = calloc(1, len);
	const uint64_t at[] = { bitmap, summary, files, files + 1U, root,
	    cells + 1U, ADVFS_R64(hdr.meta_copy), new + B_TREE,
	    new + B_FOLDER };
	advfs5_hdr_t h = hdr;
	uint8_t page[512];
	uint32_t i;

	CHECK(mem != NULL);
	if (mem == NULL)
		return;
	/* Behind the header, the value and an anchor, and in the ring */
	secret(ADVFS5_HDR_POS + 600U);
	secret(ADVFS5_HDR_NEAR_POS + 600U);
	secret((new + B_VALUE) * bs + VALUE_LEN);
	secret(log + 600U);
	secret(log + ADVFS_R64(hdr.log_blk_cnt) * bs / 2U);
	CHECK(plain(__LINE__) == 0 && res.nerr + res.nfix == 0);
	/* In the place of an anchor */
	for (i = 0; i < 2U; i++) {
		const uint64_t a = i == 0 ? log : log +
		    ADVFS_R64(hdr.log_blk_cnt) * bs - ADVFS_R32(hdr.align_size);

		CHECK(pread(fd, page, sizeof(page), (off_t)a) == 512);
		secret(a);
		CHECK(plain(__LINE__) == 1);
		CHECK(pwrite(fd, page, sizeof(page), (off_t)a) == 512);
	}
	keep(mem, false);

	/* Only the log has the block, and a file was in its place */
	log_tiny("HELLO");
	secret((cells + 2U) * bs);
	secret((cells + 2U) * bs + 300U);
	CHECK(plain(__LINE__) == 0 && res.nerr + res.nfix == 0 && res.replay);
	keep(mem, true);
	log_tiny("hello");
	FSCK("-p", 0, "the log was replayed.\n");
	keep(mem, false);

	for (i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
		secret(at[i] * bs);
		secret(at[i] * bs + 300U);
		CHECK(plain(__LINE__) == 1);
		keep(mem, true);
	}
	/* The value itself */
	secret((new + B_VALUE) * bs + 100U);
	CHECK(plain(__LINE__) == 1 && res.nerr > 0);
	keep(mem, true);
	/* The header leads to the contents of a file */
	secret((new + B_DATA) * bs);
	h.meta_blk = ADVFS_W64(new + B_DATA);
	put_hdrs(&h, true);
	CHECK(plain(__LINE__) == 1);
	put_hdrs(&hdr, true);
	keep(mem, true);
	/* Something else is in the place of a header */
	CHECK(pread(fd, page, sizeof(page), (off_t)ADVFS5_HDR_NEAR_POS) == 512);
	secret(ADVFS5_HDR_NEAR_POS);
	CHECK(plain(__LINE__) == 1);
	CHECK(pwrite(fd, page, sizeof(page), (off_t)ADVFS5_HDR_NEAR_POS) ==
	    512);
	good(__LINE__);
	free(mem);
}

/* fsck with these arguments writes nothing to what keep() knows */
static void
refused_by(int line, const char *prog, const char *args, int want,
    const char *text, const uint8_t *mem)
{
	const size_t len = (size_t)(64U + NEW_BLKS + 1U) * bs;
	uint8_t *now = calloc(1, len);

	CHECK(now != NULL);
	if (now == NULL)
		return;
	expect(line, run(prog, args, ""), want, text);
	keep(now, false);
	CHECK(memcmp(now, mem, len) == 0);
	free(now);
}

static void
refused(int line, const char *args, int want, const char *text,
    const uint8_t *mem)
{
	refused_by(line, FSCK_PATH, args, want, text, mem);
}

/* A change of the header that a power cut interrupted, at each step.  It is no
 * damage, and the change is there after it. */
static void
hdr_change(const advfs5_hdr_t *old)
{
	const uint64_t far_pos = ADVFS_R64(old->far_pos);
	const uint64_t pos[] = { far_pos, ADVFS5_HDR_NEAR_POS,
	    ADVFS5_HDR_POS };
	const advfs5_hdr_t was = hdr;
	advfs5_hdr_t new = *old, h;
	uint32_t i, k;

	put_hdrs(old, false);
	put_hdr_at(old, ADVFS5_HDR_NEAR_POS);
	if (far_pos != 0)
		put_hdr_at(old, far_pos);
	new.generation = ADVFS_W64(ADVFS_R64(old->generation) + 1U);
	memset(new.uuid, 7, sizeof(new.uuid));
	/* Each set of places can have it */
	for (k = 1; k < 7U; k++) {
		if (far_pos == 0 && ((k & 1U) != 0 || k == 6U))
			continue;
		for (i = 0; i < 3U; i++) {
			if (pos[i] != 0)
				put_hdr_at(k >> i & 1U ? &new : old, pos[i]);
		}
		expect(__LINE__, run(FSCK_PATH, "-n", ""), 0, "[OLD]");
		CHECK(strstr(out, "blocks in use\nCLEAN\n") != NULL);
		CHECK((strstr(out, "a change of the header was interrupted") !=
		    NULL) == (k < 4U));
		expect(__LINE__, run(ADVFSDB_PATH, "", "verify"), 0,
		    "verify: OK");
		expect(__LINE__, run(FSCK_PATH, "-p", ""), 1,
		    "The copies of the header were written again.\n");
		for (i = 0; i < 3U; i++) {
			if (pos[i] == 0)
				continue;
			CHECK(pread(fd, &h, sizeof(h), (off_t)pos[i]) ==
			    (ssize_t)sizeof(h));
			hdr = new;
			hdr.pos = ADVFS_W64(pos[i]);
			advfs5_hdr_seal(&hdr);
			CHECK(memcmp(&h, &hdr, sizeof(h)) == 0);
		}
		hdr = was;
		expect(__LINE__, run(FSCK_PATH, "-n", ""), 0,
		    "blocks in use\nCLEAN\n");
		CHECK(strstr(out, "[OLD]") == NULL);
	}
	put_hdrs(&was, false);
	put_hdr_at(&was, ADVFS5_HDR_NEAR_POS);
	if (ADVFS_R64(was.far_pos) != 0)
		put_hdr_at(&was, ADVFS_R64(was.far_pos));
}

/* No power cut leaves these */
static void
hdr_conflict(uint8_t *mem)
{
	const uint64_t far_pos = ADVFS_R64(hdr.far_pos);
	advfs5_hdr_t h = hdr;
	uint32_t i;

	/* Two against one that is older, or as old */
	for (i = 0; i < 2U; i++) {
		h = hdr;
		h.generation = ADVFS_W64(9ULL);
		put_hdrs(&h, true);
		h.generation = ADVFS_W64(i == 0 ? 3ULL : 9ULL);
		h.uuid[2] ^= 1;
		put_hdr_at(&h, i == 0 ? far_pos : ADVFS5_HDR_NEAR_POS);
		keep(mem, false);
		refused(__LINE__, "-n", 4, "contradict each other", mem);
		refused(__LINE__, "-p", 4, "nothing was written", mem);
		expect(__LINE__, run(FSCK_PATH, "-y", ""), 1,
		    "CLEAN: repaired\n");
		FSCK("-n", 0, "CLEAN\n");
		CHECK(strstr(out, "[OLD]") == NULL);
	}
	/* The odd one is newer, or all are different */
	for (i = 0; i < 2U; i++) {
		put_hdrs(&hdr, true);
		h = hdr;
		h.generation = ADVFS_W64(9ULL);
		put_hdr_at(&h, far_pos);
		h.generation = ADVFS_W64(5ULL);
		if (i == 1U)
			put_hdr_at(&h, ADVFS5_HDR_NEAR_POS);
		keep(mem, false);
		refused(__LINE__, "-n", 4, "contradict each other", mem);
		refused(__LINE__, "-y", 4, "nothing tells which one", mem);
		CHECK(pread(fd, &h, sizeof(h), (off_t)far_pos) ==
		    (ssize_t)sizeof(h) && ADVFS_R64(h.generation) == 9U);
		same_header();
	}
	/* Without the header there is no mount at all */
	spoil(ADVFS5_HDR_POS);
	refused(__LINE__, "-y", 4, "the copies contradict each other", mem);
	CHECK(strstr(out, "read-only mount") == NULL);
	put_hdrs(&hdr, true);
}

/* A record that is not known can own blocks and be counted, whatever its mark
 * says.  So nothing is freed or counted again. */
static void
not_known(void)
{
	uint8_t *mem = calloc(1, (size_t)(64U + NEW_BLKS + 1U) * bs);
	uint8_t *was = calloc(1, (size_t)(64U + NEW_BLKS + 1U) * bs);
	advfs5_cell_t *c;
	uint32_t i;

	CHECK(mem != NULL && was != NULL);
	if (mem == NULL || was == NULL)
		return;
	keep(was, false);
	for (i = ADVFS5_UNKNOWN_REFUSE; i <= ADVFS5_UNKNOWN_KEEP; i++) {
		keep(was, true);
		c = get(cells + 2U);
		(void)rec(&c[C_TINY], 77, 8);
		((advfs5_cellrec_t *)(void *)(c[C_TINY].recs +
		    ADVFS_R16(c[C_TINY].used) - 16U))->unknown = (uint8_t)i;
		put(cells + 2U, c);
		if (i == ADVFS5_UNKNOWN_KEEP)
			FSCK("-y", 0, "blocks in use\nCLEAN\n");
		leaked();
		keep(mem, false);
		if (i != ADVFS5_UNKNOWN_KEEP) {
			refused(__LINE__, "-p", 8, "NOT KNOWN: ", mem);
			refused(__LINE__, "-y", 8, "NOT KNOWN: ", mem);
			continue;
		}
		refused(__LINE__, "-n", 0, "CLEAN: 1 leaks\n", mem);
		CHECK(strstr(out, "records that this program does not know") !=
		    NULL);
		refused(__LINE__, "-p", 0, "CLEAN: 1 leaks\n", mem);
		refused(__LINE__, "-y --strict", 4, "NOT CLEAN: 1 leaks\n",
		    mem);
		/* The copies of the header are written all the same */
		spoil(ADVFS5_HDR_NEAR_POS);
		COPIES("-p", 1, "CLEAN: 1 leaks\n");
		FSCK("-n", 0, "CLEAN: 1 leaks\n");
		CHECK(strstr(out, "[OLD]") == NULL);
		/* A count that is wrong */
		IN_CELL(C_FSET, ADVFS5_CR_FILESET, advfs5_fileset_t,
		    r->files = ADVFS_W64(ADVFS_R64(r->files) + 1U));
		keep(mem, false);
		refused(__LINE__, "-p", 4, "nothing was written", mem);
		refused(__LINE__, "-y", 4, "nothing was written", mem);
		/* In a cell that nothing leads to, if there is one */
		if (advfs5_cells_per_blk(bs) <= C_ATTR2 + 1U)
			continue;
		keep(was, true);
		c = get(cells + 2U);
		c[C_ATTR2 + 1U] = c[C_TINY];
		c[C_ATTR2 + 1U].file = ADVFS_W64(999ULL);
		(void)rec(&c[C_ATTR2 + 1U], 77, 8);
		((advfs5_cellrec_t *)(void *)(c[C_ATTR2 + 1U].recs +
		    ADVFS_R16(c[C_ATTR2 + 1U].used) - 16U))->unknown =
		    (uint8_t)i;
		put(cells + 2U, c);
		leaked();
		keep(mem, false);
		refused(__LINE__, "-p", 4, "nothing was written", mem);
	}
	keep(was, true);
	good(__LINE__);
	free(mem);
	free(was);
}

/* All of that, also without a place for the far copy, as after an upgrade */
static void
hdr_copies(void)
{
	const uint64_t far_pos = ADVFS_R64(hdr.far_pos);
	uint8_t *mem = calloc(1, (size_t)(64U + NEW_BLKS + 1U) * bs);
	advfs5_hdr_t h = hdr;
	advfs5_dev_t v;

	CHECK(mem != NULL && far_pos != 0);
	if (mem == NULL)
		return;
	hdr_change(&hdr);
	hdr_conflict(mem);
	free(mem);

	h.far_pos = 0;
	put_hdrs(&h, false);
	put_hdr_at(&h, ADVFS5_HDR_NEAR_POS);
	/* The old far copy is no header any more, and its blocks are free */
	FSCK("-p", 1, "Freed 1 areas");
	hdr_change(&h);
	put_hdrs(&h, false);
	put_hdr_at(&h, ADVFS5_HDR_NEAR_POS);
	spoil(ADVFS5_HDR_POS);
	FSCK("-n", 4, "\"fsck_advfs -y\" writes the header again");
	CHECK(run(REPLAY_PATH, "", "replay") == 0);
	CHECK(strstr(out, "\"fsck_advfs -y\" writes it again") != NULL);
	FSCK("-y", 1, "CLEAN: repaired\n");
	CHECK(advfs5_vol_open(&v, path, false) == ADVFS_E_OK &&
	    v.h->far_pos == 0 && !v.hdrs.lost && advfs5_hdrs_same(&v.hdrs));
	advfs5_vol_close(&v);
}

/* Nothing of a block is left */
static void
wipe(uint64_t blk)
{
	void *p = calloc(1, bs);

	CHECK(p != NULL && pwrite(fd, p, bs, (off_t)(blk * bs)) == (ssize_t)bs);
	free(p);
}

static char said[sizeof(out)];		/* by the last -S */

/* Copy the files out, and look at the copy with a script */
static void
saved(int line, int want, const char *text, const char *script)
{
	char args[80], cmd[1024];

	snprintf(args, sizeof(args), "-S %s.out", path);
	expect(line, run("timeout 60 " FSCK_PATH, args, ""), want, text);
	snprintf(said, sizeof(said), "%s", out);
	snprintf(cmd, sizeof(cmd), "cd %s.out && chmod -R u+rwX . && "
	    "{ %s; } 2>&1", path, script);
	if (sh(cmd) != 0) {
		printf("FAIL: line %d: blocks of %u: the copy is not right: "
		    "%s\n", line, bs, out);
		nfail++;
	}
	snprintf(cmd, sizeof(cmd), "rm -r %s.out", path);
	CHECK(sh(cmd) == 0);
}

#define IS_TINY(name)	"[ \"$(cat '" name "')\" = hello ]"
#define IS_LINK		"[ \"$(readlink link)\" = folder ]"
#define ALL_FILES	IS_TINY("tiny") " && [ tiny -ef folder/again ] && "  \
	IS_LINK " && [ -f attr ] && [ ! -s attr ] && [ -s tree ] && "	\
	"[ ! -e lost+found ]"

/* The map of this cell goes on to block 2^40 with one more entry */
static void
map_long(advfs5_cell_t *c, uint64_t at)
{
	advfs5_extent_t *e = find(c, ADVFS5_CR_EXTENTS);
	advfs5_cellrec_t *h = (advfs5_cellrec_t *)(void *)e - 1;
	advfs5_file_t *f = find(c, ADVFS5_CR_FILE);
	uint8_t *end = (uint8_t *)(c + 1);

	f->extents = ADVFS_W64(ADVFS_R64(f->extents) + 1U);
	h->len = ADVFS_W16((uint16_t)(ADVFS_R16(h->len) + sizeof(*e)));
	c->used = ADVFS_W16((uint16_t)(ADVFS_R16(c->used) + sizeof(*e)));
	while (e->at != 0)		/* the last one is only an end */
		e++;
	memmove(e + 1, e, (size_t)(end - (uint8_t *)(e + 1)));
	e[0].at = ADVFS_W64(at);
	e[1].off = ADVFS_W64(1ULL << 40);
}

/* What -S must not believe, or it does not come to an end */
static void
saving_long(const uint8_t *was)
{
	advfs5_hdr_t h = hdr;
	advfs5_cell_t *c;

	c = get(cells + 1U);
	map_long(&c[ADVFS5_FIXED_CELLS], ADVFS5_EXT_HOLE);
	put_fixed(c);
	saved(__LINE__, 4, "The map of the cell file of volume 1 is lost: 2 of "
	    "its blocks were found", ALL_FILES);
	keep((void *)(uintptr_t)was, true);
	c = get(cells + 2U);
	map_long(&c[C_FSET], ADVFS5_EXT_HOLE);
	put(cells + 2U, c);
	saved(__LINE__, 4, "cannot be used (it has a hole, ", ALL_FILES);
	keep((void *)(uintptr_t)was, true);

	/* The header says that the volume is larger than it is */
	h.blk_cnt = ADVFS_W64(1ULL << 40);
	put_hdrs(&h, true);
	wipe(cells + 1U);
	wipe(ADVFS_R64(hdr.meta_copy));
	saved(__LINE__, 4, "Volume 1 has 1099511627776 blocks, but its device "
	    "only ", ALL_FILES);
	keep((void *)(uintptr_t)was, true);
	put_hdrs(&hdr, true);

	/* Volume 2 has the data of a file, and what is here is complete */
	in_table();
	IN_CELL(C_FOLDER, ADVFS5_CR_FILE, advfs5_file_t, {
	    r->mode = ADVFS_W16(ADVFS5_FT_REG << ADVFS5_FT_SHIFT | 0644U);
	    r->size = ADVFS_W64(1ULL << 42); });
	IN_CELL(C_FOLDER, ADVFS5_CR_EXTENTS, advfs5_extent_t, {
	    r[0].at = ADVFS_W64(advfs5_addr(2, 64));
	    r[1].off = ADVFS_W64(1ULL << 36); });
	saved(__LINE__, 4, "Volume 2 is missing", IS_TINY("tiny") " && "
	    IS_LINK " && [ -s tree ] && [ -f folder ]");
	CHECK(strstr(said, "\"folder\" (file 19): ") != NULL &&
	    strstr(said, " blocks could not be read") != NULL);
	CHECK(strstr(said, "extent map") == NULL &&
	    strstr(said, "\"tree\"") == NULL);
	keep((void *)(uintptr_t)was, true);
}

static void
saving(void)
{
	const size_t len = (size_t)(64U + NEW_BLKS + 1U) * bs;
	uint8_t *mem = calloc(1, len), *bad = calloc(1, len);
	char size[64];

	CHECK(mem != NULL && bad != NULL);
	if (mem == NULL || bad == NULL)
		return;
	/* Nothing is only in the log */
	log_tiny("hello");
	FSCK("-p", 0, "the log was replayed.\n");
	keep(mem, false);
	saved(__LINE__, 0, "4 files copied, 0 problems", ALL_FILES);
	snprintf(size, sizeof(size), "[ $(wc -c < tree) = %u ]",
	    5U * bs - 100U);
	saved(__LINE__, 0, "4 files copied, 0 problems", size);
	/* The volume is only read, and what is in the log counts */
	log_tiny("HELLO");
	keep(bad, false);
	saved(__LINE__, 0, "4 files copied, 0 problems",
	    "[ \"$(cat folder/again)\" = HELLO ]");
	log_tiny("hello");
	FSCK("-p", 0, "the log was replayed.\n");
	keep(mem, true);

	/* Without the directories the cells say which files there are */
	wipe(files + 1U);
	saved(__LINE__, 4, "4 files copied, ", ALL_FILES);
	wipe(filesets + 1U);
	saved(__LINE__, 4, "files are looked for by their cells", ALL_FILES);
	keep(mem, true);
	lost_file();
	saved(__LINE__, 4, "4 files copied, ", "[ -e tiny ]");
	keep(mem, true);

	/* And the blocks of cells are found without their map */
	wipe(cells + 1U);
	saved(__LINE__, 4, "4 files copied, 1 problems", ALL_FILES);
	wipe(ADVFS_R64(hdr.meta_copy));
	saved(__LINE__, 4, "The map of the cell file of volume 1 is lost: 1 of "
	    "its blocks were found", ALL_FILES);
	/* A block of another place, or without its checksum, is none */
	IN_CELL(C_TINY, ADVFS5_CR_FILE, advfs5_file_t, r->mtime = 0);
	CHECK(pwrite(fd, "x", 1, (off_t)((cells + 2U) * bs + bs - 1U)) == 1);
	saved(__LINE__, 4, "There is no fileset.\n",
	    "[ -z \"$(ls -A)\" ]");
	keep(mem, true);

	/* Without its folder a file keeps its number */
	wipe(root);
	saved(__LINE__, 4, "4 files copied, ",
	    "cd lost+found && " IS_TINY("#19/again") " && [ -s '#16' ]");
	keep(mem, true);
	wipe(new + B_FOLDER);
	saved(__LINE__, 4, "4 files copied, ", IS_TINY("tiny") " && " IS_LINK
	    " && [ -d folder ]");
	keep(mem, true);
	/* A file with a part of its blocks says so */
	wipe(new + B_LEAF2);
	saved(__LINE__, 4, "\"tree\" (file 16)", IS_TINY("tiny")
	    " && [ -e tree ]");
	keep(mem, true);
	/* What was written behind the end is no damage, and not copied */
	written_behind();
	saved(__LINE__, 0, "4 files copied, 0 problems",
	    "[ $(wc -c < tree) = 1 ]");
	CHECK(strstr(said, "\"tree\" (file 16): note: ") != NULL &&
	    strstr(said, " blocks behind the end of the file are left out\n") !=
	    NULL);
	keep(mem, true);
	saving_long(mem);
	good(__LINE__);
	free(mem);
	free(bad);
}

static void
fsck(void)
{
	const uint64_t far_pos = ADVFS_R64(hdr.far_pos);
	const size_t len = (size_t)(64U + NEW_BLKS + 1U) * bs;
	uint8_t *mem = calloc(1, len), *bad = calloc(1, len), first;
	advfs5_hdr_t h = hdr;
	char cmd[1024];
	uint64_t at;
	uint32_t k;
	int rc;

	CHECK(mem != NULL && bad != NULL);
	if (mem == NULL || bad == NULL)
		return;
	keep(mem, false);
	refused(__LINE__, "-n", 0, "CLEAN\n", mem);
	refused(__LINE__, "-p", 0, "3 files, 2 folders, 1 other, ", mem);
	refused(__LINE__, "-S /nonexistent/a", 8, "/nonexistent/a", mem);
	written_behind();
	keep(bad, false);
	refused(__LINE__, "-n", 0, "CLEAN\n", bad);
	refused(__LINE__, "-y", 0, "CLEAN\n", bad);
	keep(mem, true);

	/* Errors and leaks */
	attr_value();
	keep(bad, false);
	refused(__LINE__, "-n", 4, "NOT CLEAN: 1 errors, 0 leaks\n", bad);
	refused(__LINE__, "-p", 4, "nothing was written", bad);
	refused(__LINE__, "-y", 4, "nothing was written", bad);
	/* Nor is the log replayed then */
	log_tiny("HELLO");
	refused(__LINE__, "-p", 4, "nothing was written", bad);
	keep(mem, true);
	log_tiny("hello");
	leaked();
	keep(bad, false);
	refused(__LINE__, "-n", 0, "\nCLEAN: 1 leaks, ", bad);
	FSCK("-p", 1, "the log was replayed.\nFreed 1 areas that nothing "
	    "used.\n");
	CHECK(strstr(out, "\nCLEAN: repaired\n") != NULL);
	good(__LINE__);
	keep(bad, true);
	refused(__LINE__, "-n --strict", 4, "NOT CLEAN: 1 leaks, ", bad);
	keep(mem, true);
	newer();
	keep(bad, false);
	refused(__LINE__, "-p", 8, "does not know\n", bad);
	keep(mem, true);
	/* It names the fileset, and says nothing about what is in it */
	set_mark();
	leaked();
	keep(bad, false);
	refused(__LINE__, "-n", 8, "[ERR]  fileset 1: it has something that is "
	    "not known here\n", bad);
	CHECK(strstr(out, "nothing leads to it") == NULL &&
	    strstr(out, "[LEAK]") == NULL);
	refused(__LINE__, "-p", 8, "does not know\n", bad);
	refused(__LINE__, "-y", 8, "does not know\n", bad);
	keep(mem, true);
	other_volume();
	keep(bad, false);
	refused(__LINE__, "-y", 8, "INCOMPLETE: give all volumes", bad);
	keep(mem, true);

	/* The log */
	log_tiny("HELLO");
	refused(__LINE__, "-n", 0, "replayed in memory only", mem);
	CHECK(run(ADVFSDB_PATH, "", "cat /tiny") == 0 &&
	    strcmp(out, "HELLO") == 0);
	CHECK(memcmp(on_disk(), "hello", 5) == 0);
	FSCK("-p", 0, "the log was replayed.\nCLEAN\n");
	CHECK(memcmp(on_disk(), "HELLO", 5) == 0);
	FSCK("-n", 0, "CLEAN\n");
	CHECK(strstr(out, "replayed") == NULL);

	/* A record of file contents, with a checksum that is right */
	put_log(new + B_DATA, bad + sizeof(advfs5_blk_t));
	keep(bad, false);
	refused(__LINE__, "-n", 4, "log: these blocks in it are damaged\n",
	    bad);
	refused(__LINE__, "-p", 4, "nothing was written", bad);
	log_tiny("HELLO");
	FSCK("-p", 0, "the log was replayed.\nCLEAN\n");

	/* The copies of the header */
	spoil(ADVFS5_HDR_NEAR_POS);
	FSCK("-n", 0, "[OLD]  ");
	CHECK(strstr(out, "near copy at byte 196608: wrong checksum") != NULL);
	COPIES("-p", 1, "CLEAN: repaired\n");
	spoil(ADVFS5_HDR_NEAR_POS);
	spoil(far_pos);
	COPIES("-y", 1, "CLEAN: repaired\n");
	FSCK("-n", 0, "CLEAN\n");
	CHECK(strstr(out, "[OLD]") == NULL);

	/* A copy that is good is not written again */
	spoil(ADVFS5_HDR_NEAR_POS);
	if (far_pos != 0) {
		snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_WRITE=2 %s",
		    FAULT_PATH, FSCK_PATH);
		expect(__LINE__, run(cmd, "-p", ""), 1, "CLEAN: repaired\n");
	}
	put_hdrs(&hdr, true);

	/* A mark that is not known: nobody can say that it is clean */
	h.ro_compat = ADVFS_W64(1ULL << 40);
	put_hdrs(&h, true);
	for (k = 0; k < 3U; k++) {
		if (k == 1U)
			spoil(ADVFS5_HDR_NEAR_POS);
		if (k == 2U)
			leaked();
		keep(bad, false);
		refused(__LINE__, "-n", 8, "features that are not known here\n",
		    bad);
		CHECK(strstr(out, "NOT KNOWN: ") != NULL);
		refused(__LINE__, "-p", 8, "NOT KNOWN: ", bad);
		refused(__LINE__, "-y", 8, "NOT KNOWN: ", bad);
	}
	put_hdrs(&hdr, true);
	FSCK("-p", 1, "CLEAN: repaired\n");
	/* One that is only about the records of the log */
	h = hdr;
	h.log_incompat = ADVFS_W64(1ULL << 40);
	put_hdrs(&h, true);
	FSCK("-n", 0, "\nCLEAN\n");
	spoil(ADVFS5_HDR_NEAR_POS);
	FSCK("-n", 4, "NOT CLEAN: the copies of the header cannot be ");
	FSCK("-p", 4, "nothing was written");
	put_hdrs(&h, true);
	keep(mem, false);
	log_tiny("HELLO");
	for (k = 0; k < 3U; k++) {
		static const char *const opt[] = { "-n", "-p", "-y" };

		keep(bad, false);
		refused(__LINE__, opt[k], 8, "log: it has features that are "
		    "not known here\n", bad);
		CHECK(strstr(out, "NOT KNOWN: ") != NULL);
	}
	CHECK(run(ADVFSDB_PATH, "", "verify") == 1);
	/* Also if the records are not what this code thinks */
	put_log(new + B_DATA, bad + sizeof(advfs5_blk_t));
	FSCK("-n", 8, "log: it has features that are not known here\n");
	put_hdrs(&hdr, true);
	log_tiny("hello");
	FSCK("-p", 0, "the log was replayed.\nCLEAN\n");

	/* One of the two blocks with the fixed cells is damaged */
	for (k = 0; k < 2U; k++) {
		at = ADVFS_R64(k == 0 ? hdr.meta_blk : hdr.meta_copy);
		CHECK(pwrite(fd, "damaged", 7, (off_t)(at * bs + 200U)) == 7);
		keep(bad, false);
		refused(__LINE__, "-n", 4, "wrong checksum, but block", bad);
		CHECK(strstr(out, "NOT CLEAN: 1 errors, 0 leaks; \"fsck_advfs "
		    "-p\" repairs that\n") != NULL);
		CHECK(run(ADVFSDB_PATH, "", "cat /tiny") == 0);
		CHECK(run(ADVFSDB_PATH, "", "verify") == 1);
		h = hdr;
		h.ro_compat = ADVFS_W64(1ULL << 40);
		put_hdrs(&h, true);
		keep(bad, false);
		refused(__LINE__, "-p", 8, "NOT KNOWN: ", bad);
		put_hdrs(&hdr, true);
		if (k == 1U)
			leaked();
		FSCK("-p", 1, "The fixed cells were written again from their "
		    "copy.\n");
		CHECK((k == 1U) == (strstr(out, "Freed 1 areas") != NULL));
		good(__LINE__);
	}
	/* The damaged one was the newer one */
	for (k = 0; k < 2U; k++) {
		advfs5_cell_t *c = get(cells + 1U);
		uint8_t *b = (uint8_t *)c - sizeof(advfs5_blk_t);

		at = ADVFS_R64(k == 0 ? hdr.meta_blk : hdr.meta_copy);
		((advfs5_blk_t *)(void *)b)->addr = ADVFS_W64(advfs5_addr(1,
		    at));
		advfs5_blk_seal(b, bs, ADVFS_R64(((advfs5_blk_t *)(void *)
		    b)->seq) + 1U);
		b[200] ^= 1U;
		b[1] ^= 1U;		/* of the magic number */
		CHECK(pwrite(fd, b, bs, (off_t)(at * bs)) == (ssize_t)bs);
		keep(bad, false);
		refused(__LINE__, "-n", 4, "has them, too, from an earlier "
		    "time\n", bad);
		CHECK(strstr(out, "\"fsck_advfs -y\" goes back") != NULL);
		refused(__LINE__, "-p", 4, "nothing was written; \"fsck_advfs "
		    "-y\" goes back", bad);
		spoil(ADVFS5_HDR_POS);
		refused(__LINE__, "-n", 4, "writes the header again, and goes "
		    "back to the older cells", bad);
		put_hdrs(&hdr, false);
		FSCK("-y", 1, "The fixed cells were written again");
		good(__LINE__);
	}
	/* The header says that they are in a block of a file, and that is no
	 * reason to write them there */
	h = hdr;
	h.meta_blk = ADVFS_W64(new + B_DATA);
	put_hdrs(&h, true);
	keep(bad, false);
	refused(__LINE__, "-n", 4, "but the header says block", bad);
	refused(__LINE__, "-p", 4, "nothing was written", bad);
	refused(__LINE__, "-y", 4, "nothing was written", bad);
	put_hdrs(&hdr, true);
	/* The other way round: the right block is no leak */
	other_first();
	keep(bad, false);
	refused(__LINE__, "-n", 4, "but the header says block", bad);
	refused(__LINE__, "-p", 4, "nothing was written", bad);
	refused(__LINE__, "-y", 4, "nothing was written", bad);
	keep(mem, true);
	good(__LINE__);
	/* After a replay */
	log_tiny("howdy");
	CHECK(pwrite(fd, "damaged", 7, (off_t)(ADVFS_R64(hdr.meta_blk) * bs +
	    200U)) == 7);
	FSCK("-p", 1, "the log was replayed.\nThe fixed cells");
	good(__LINE__);
	CHECK(memcmp(on_disk(), "howdy", 5) == 0);

	/* A power cut at each write */
	for (k = 1; bs == 4096U && k < 30U; k++) {
		log_tiny("again");
		spoil(ADVFS5_HDR_NEAR_POS);
		spoil(far_pos);
		snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_WRITE=%u %s",
		    FAULT_PATH, k, FSCK_PATH);
		rc = run(cmd, "-p", "");
		if (rc == 1)
			break;
		CHECK(rc == 99);
		FSCK("-n", 0, "CLEAN\n");
		/* Only the copies, or also the log */
		expect(__LINE__, run(FSCK_PATH, "-p", ""), 1,
		    "CLEAN: repaired\n");
		CHECK(memcmp(on_disk(), "again", 5) == 0);
		log_tiny("other");
		FSCK("-p", 0, "CLEAN\n");
	}
	/* Six of the log and two copies */
	CHECK(bs != 4096U || k == 9U);

	/* Only the copies are left of the header */
	CHECK(pread(fd, &first, 1, (off_t)ADVFS5_HDR_POS + 20) == 1);
	spoil(ADVFS5_HDR_POS);
	keep(bad, false);
	refused(__LINE__, "-n", 4, "one of its copies was used", bad);
	refused(__LINE__, "-p", 4, "nothing was written; \"fsck_advfs -y\" "
	    "writes the header again\n", bad);
	CHECK(strstr(out, "wrong checksum, it says generation 1\n") != NULL);
	/* It could be a good one, and newer */
	for (k = 0; k < 3U; k++) {
		static const uint64_t at_pos[] = { ADVFS5_HDR_POS,
		    ADVFS5_HDR_NEAR_POS };

		if (k == 2U && far_pos == 0)
			break;
		snprintf(cmd, sizeof(cmd), "FAULT_PAGE=%" PRIu64
		    " LD_PRELOAD=%s %s", (k == 2U ? far_pos : at_pos[k]) /
		    8192U, FAULT_PATH, FSCK_PATH);
		refused_by(__LINE__, cmd, "-y", 4, "cannot be written again: "
		    "not all places", bad);
	}
	/* Nor is one known to be right during an upgrade */
	h = hdr;
	h.flags = ADVFS_W32(ADVFS5_HDR_UPGRADING);
	put_hdr_at(&h, ADVFS5_HDR_NEAR_POS);
	refused(__LINE__, "-y", 4, "cannot be written again: an upgrade", bad);
	put_hdr_at(&hdr, ADVFS5_HDR_NEAR_POS);
	/* What it says is not certain, but should be known */
	h = hdr;
	h.generation = ADVFS_W64(9ULL);
	put_hdr_at(&h, ADVFS5_HDR_POS);
	spoil(ADVFS5_HDR_POS);
	refused(__LINE__, "-n", 4, "it says generation 9, newer than", bad);
	put_hdr_at(&hdr, ADVFS5_HDR_POS);
	spoil(ADVFS5_HDR_POS);
	/* Another error: it could be the wrong copy */
	attr_value();
	keep(bad, false);
	refused(__LINE__, "-y", 4, "nothing was written, as", bad);
	keep(mem, true);
	log_tiny("HELLO");
	leaked();
	FSCK("-y", 1, "The header was written again from a copy.\n"
	    "The volume was not unmounted: the log was replayed.\n"
	    "The copies of the header were written again.\n"
	    "Freed 1 areas that nothing used.\nCLEAN: repaired\n");
	CHECK(memcmp(on_disk(), "HELLO", 5) == 0);
	same_header();
	/* The far one is the only one left */
	spoil(ADVFS5_HDR_POS);
	spoil(ADVFS5_HDR_NEAR_POS);
	FSCK("-y", 1, "CLEAN: repaired\n");
	same_header();

	/* A power cut at each write */
	for (k = 1; bs == 4096U && k < 60U; k++) {
		log_tiny("again");
		spoil(ADVFS5_HDR_POS);
		spoil(k % 2U == 0 ? far_pos : ADVFS5_HDR_NEAR_POS);
		leaked();
		snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_WRITE=%u %s",
		    FAULT_PATH, k, FSCK_PATH);
		rc = run(cmd, "-y", "");
		if (rc == 1)
			break;
		CHECK(rc == 99);
		CHECK(run(FSCK_PATH, "-n", "") == (k == 1 ? 4 : 0));
		rc = run(FSCK_PATH, "-y", "");
		CHECK(rc == 0 || rc == 1);
		CHECK(memcmp(on_disk(), "again", 5) == 0);
		same_header();
		good(__LINE__);
		log_tiny("other");
		FSCK("-p", 0, "CLEAN\n");
	}
	CHECK(bs != 4096U || (k > 15U && k < 60U));

	/* Nothing is left */
	CHECK(pread(fd, &first, 1, (off_t)ADVFS5_HDR_POS + 20) == 1);
	spoil(ADVFS5_HDR_POS);
	spoil(ADVFS5_HDR_NEAR_POS);
	spoil(far_pos);
	keep(bad, false);
	refused(__LINE__, "-y", 8, "nothing was changed", bad);
	CHECK(pwrite(fd, &first, 1, (off_t)ADVFS5_HDR_POS + 20) == 1);
	COPIES("-p", 1, "CLEAN: repaired\n");
	keep(mem, true);
	good(__LINE__);
	free(mem);
	free(bad);
}

/* A block that nothing uses, in each step-th area, up to max.  Returns how
 * many. */
static uint32_t
leak_areas(uint32_t step, uint32_t max)
{
	const uint32_t bits = advfs5_group_blks(bs);
	const uint8_t *b;
	uint32_t n = 0;
	uint64_t i;

	for (i = 0; (i + 1U) * bits <= nblk && n < max; i += step) {
		b = get(bitmap + i);
		if (b[bits / 16U] != 0)
			continue;
		set_bits(i * bits + bits / 2U, 1, true, 0);
		n++;
	}
	return n;
}

/* ------------------------------------------------------------------ */
/* Lost writes                                                        */
/* ------------------------------------------------------------------ */

#define MAX_WRITES	4096U
#define SECTOR		512U

/* What fsck has written, in this order.  A flush has no data. */
static struct written {
	int64_t		 fd, off, len;
	uint8_t		*data, *old;
	bool		 safe;		/* a flush came after it */
} wr[MAX_WRITES];

static uint32_t
load_trace(const char *name)
{
	FILE *f = fopen(name, "r");
	uint32_t n = 0;

	CHECK(f != NULL);
	while (f != NULL && n < MAX_WRITES && fread(&wr[n], 8, 3, f) == 3) {
		wr[n].data = malloc((size_t)wr[n].len + 1U);
		wr[n].old = malloc((size_t)wr[n].len + 1U);
		wr[n].safe = false;
		CHECK(wr[n].data != NULL && wr[n].old != NULL &&
		    fread(wr[n].data, 1, (size_t)wr[n].len, f) ==
		    (size_t)wr[n].len);
		n++;
	}
	CHECK(n > 0 && n < MAX_WRITES);
	if (f != NULL)
		fclose(f);
	return n;
}

/* Write all of w to the volume at to, or only some of its sectors */
static void
write_some(int to, const struct written *w, bool all)
{
	uint8_t junk[4096];
	int64_t i;

	if (!all && rand() % 3 == 0)
		return;
	/* The drive was at one page when the power went */
	if (!all && rand() % 4 == 0) {
		memset(junk, 0x5a, sizeof(junk));
		CHECK(w->len >= (int64_t)sizeof(junk) &&
		    pwrite(to, junk, sizeof(junk), (off_t)w->off) ==
		    (ssize_t)sizeof(junk));
		return;
	}
	all = all || rand() % 2 == 0;
	for (i = 0; i < w->len; i += SECTOR) {
		if (all || rand() % 2 == 0)
			CHECK(pwrite(to, w->data + i, SECTOR, (off_t)(w->off +
			    i)) == (ssize_t)SECTOR);
	}
}

/* The log is damaged.  As long as a mount refuses it, fsck -y has to be able to
 * start again, and when none does that any more, all has to be right. */
static bool log_gone;

static void
start_again(int line, const char *tiny)
{
	char cmd[1024];
	advfs5_jrnl_t j;
	advfs5_dev_t v;
	bool refused;
	int rc = 0;

	CHECK(advfs5_vol_open(&v, path, false) == ADVFS_E_OK);
	CHECK(advfs5_jrnl_load(&j, &v, 1) == ADVFS_E_OK);
	refused = j.state != ADVFS5_LOG_OK;
	advfs5_jrnl_free(&j);
	advfs5_vol_close(&v);
	snprintf(cmd, sizeof(cmd), "cp --sparse=always %s %s.cut && { %s -y "
	    "%s.cut; r=$?; %s -n %s.cut && %s %s.cut cat /tiny | grep -qx %s "
	    "|| r=9; rm %s.cut; exit $r; } 2>&1", path, path, FSCK_PATH, path,
	    FSCK_PATH, path, ADVFSDB_PATH, path, tiny, path);
	if (refused)
		rc = sh(cmd);
	else
		CHECK(check() == ADVFS_E_OK && res.nerr + res.nfix == 0 &&
		    run(ADVFSDB_PATH, "", "cat /tiny") == 0 &&
		    strcmp(out, tiny) == 0);
	if (rc != (refused ? 1 : 0)) {
		printf("FAIL: line %d: blocks of %u: %d\n%s\n", line, bs, rc,
		    out);
		nfail++;
	}
}

/* Errors that can be there after a power cut, as they were there before */
static uint64_t mended;

/* The writes before number n that no flush has made durable are lost, or a part
 * of them.  Then all is as it was before. */
static void
power_cut(int line, uint32_t n, const int to[2], int64_t fd1, const char *two,
    const char *tiny)
{
	uint32_t i;

	for (i = 0; i < n; i++) {
		if (!wr[i].safe)
			CHECK(pread(to[wr[i].fd != fd1], wr[i].old,
			    (size_t)wr[i].len, (off_t)wr[i].off) ==
			    (ssize_t)wr[i].len);
	}
	for (i = 0; i < n; i++) {
		if (!wr[i].safe)
			write_some(to[wr[i].fd != fd1], &wr[i], false);
	}
	if (log_gone)
		start_again(line, tiny);
	else if (two[0] != '\0' ? run(FSCK_PATH, "-n", two) != 0 :
	    check() != ADVFS_E_OK || res.nerr != 0 || res.nfix > mended) {
		printf("FAIL: line %d: blocks of %u, before write %u:\n%s\n",
		    line, bs, n, out);
		nfail++;
	}
	if (tiny != NULL && !log_gone)
		CHECK(run(ADVFSDB_PATH, "", "cat /tiny") == 0 &&
		    strcmp(out, tiny) == 0);
	for (i = 0; i < n; i++) {
		if (!wr[i].safe)
			CHECK(pwrite(to[wr[i].fd != fd1], wr[i].old,
			    (size_t)wr[i].len, (off_t)wr[i].off) ==
			    (ssize_t)wr[i].len);
	}
}

/* An anchor with a new generation, or the header, has to be on the drive before
 * fsck writes anything else but the log and the copies of the header.  Else the
 * kernel could take a volume with a part of the repairs for the one it knows. */
static void
marked_first(int line, uint32_t n, int64_t fd1, uint64_t generation)
{
	const int64_t log = (int64_t)(ADVFS_R64(hdr.log_blk) * bs);
	const int64_t end = log + (int64_t)(ADVFS_R64(hdr.log_blk_cnt) * bs);
	const uint32_t anchor = ADVFS_W32(ADVFS5_ANCHOR_MAGIC);
	const uint32_t copy = ADVFS_W32(ADVFS_MAGIC_V5);
	bool any = false, safe = false, late = false;
	const struct written *w;
	const advfs5_anchor_t *a;
	uint32_t i;

	for (i = 0; i < n; i++) {
		w = &wr[i];
		a = (const void *)w->data;
		if (w->off < 0) {
			safe = safe || (any && w->fd == fd1);
		} else if (w->fd == fd1 && (w->off == (int64_t)ADVFS5_HDR_POS ||
		    (w->off >= log && w->off < end &&
		    memcmp(w->data, &anchor, sizeof(anchor)) == 0 &&
		    ADVFS_R64(a->generation) > generation))) {
			any = true;
		} else if ((w->fd != fd1 || w->off < log || w->off >= end) &&
		    memcmp(w->data, &copy, sizeof(copy)) != 0) {
			late = late || !safe;
		}
	}
	if (!late && safe)
		return;
	printf("FAIL: line %d: a block was written before the anchor\n", line);
	nfail++;
}

/*
 * A power cut can lose each sector that was written after the last flush of the
 * volume, or destroy it, and keep a later one.  fsck writes to copies of the
 * volume and of the second one, if two is not empty, which is open as fd2.
 * Then the volumes get a part of that.  At no time may there be an error, and
 * the change to /tiny that was only in the log has to be there.  Returns how
 * many flushes there were.
 */
static uint32_t
lost_writes(int line, const char *args, const char *tiny, const char *two,
    int fd2)
{
	const int to[2] = { fd, fd2 };
	char cmd[1024], copy[2][64], file[64];
	struct mark old;
	uint32_t i, k, n, nflush = 0;
	int64_t fd1;
	int rc;

	get_mark(&old);
	snprintf(copy[0], sizeof(copy[0]), "%s.copy", path);
	snprintf(copy[1], sizeof(copy[1]), "%s.copy2", path);
	snprintf(file, sizeof(file), "%s.trace", path);
	if (two[0] != '\0') {
		snprintf(cmd, sizeof(cmd), "cp --sparse=always %s %s", two,
		    copy[1]);
		CHECK(system(cmd) == 0);
	}
	snprintf(cmd, sizeof(cmd), "cp --sparse=always %s %s && : >%s && "
	    "LD_PRELOAD=%s FAULT_TRACE=%s %s %s %s %s >/dev/null 2>&1", path,
	    copy[0], file, FAULT_PATH, file, FSCK_PATH, args, copy[0],
	    two[0] != '\0' ? copy[1] : "");
	rc = system(cmd);
	CHECK(WIFEXITED(rc) && WEXITSTATUS(rc) == 1);
	n = load_trace(file);
	/* The first volume was opened first */
	fd1 = wr[0].fd;
	for (i = 0; i < n; i++)
		fd1 = wr[i].fd < fd1 ? wr[i].fd : fd1;
	/* No mount is made writable with a damaged log */
	if (!log_gone)
		marked_first(line, n, fd1, old.generation);
	for (i = 0; i < n; i++) {
		if (wr[i].off >= 0)
			continue;
		for (k = 0; k < (log_gone ? 4U : 12U); k++)
			power_cut(line, i, to, fd1, two, tiny);
		for (k = 0; k < i; k++) {
			if (wr[k].safe || wr[k].fd != wr[i].fd)
				continue;
			write_some(to[wr[k].fd != fd1], &wr[k], true);
			wr[k].safe = true;
		}
		wr[i].safe = true;
		nflush++;
	}
	/* Now it is what fsck has made of the copy */
	for (i = 0; i < n; i++) {
		CHECK(wr[i].safe);
		free(wr[i].data);
		free(wr[i].old);
	}
	if (two[0] == '\0')
		good(line);
	else
		expect(line, run(FSCK_PATH, "-n", two), 0,
		    "blocks in use\nCLEAN\n");
	(void)unlink(copy[0]);
	(void)unlink(copy[1]);
	(void)unlink(file);
	return nflush;
}

/* Destroy a part of block blk */
static void
half(uint64_t blk)
{
	CHECK(pwrite(fd, "half", 4, (off_t)(blk * bs + 200U)) == 4);
}

/* Damage of the free space.  Each of them is only known by the others. */
static void
spoil_space(uint32_t what)
{
	advfs5_summary_t *h;
	advfs5_area_t *a;

	if (what & 1U)
		set_bits(new, 2, false, 0);
	if (what & 2U)
		set_bits(new + B_FREE, 3, true, 0);
	if (what & 4U) {
		a = get(summary + 1U);
		a->longest = ADVFS_W32(7);
		a->flags = 0;
		put(summary + 1U, a);
	}
	if (what & 8U)
		half(bitmap);
	if (what & 16U)
		half(summary + 1U);
	if (what & 32U) {
		h = get(summary);
		h->levels = 3;
		h->count = ADVFS_W64(1000ULL);
		put(summary, h);
	}
	if (what & 64U)
		half(summary);
	if (what & 128U)
		half(ADVFS_R64(hdr.meta_blk));
}

static void
space(void)
{
	advfs5_summary_t *h;
	char cmd[1024];
	uint32_t i, k;
	int rc;

	/* All but the ones with a leak and nothing else are errors */
	for (i = 1; i < 256U; i++) {
		if (i == 2U || (i > 8U && (i * 7U) % 5U != 0))
			continue;
		spoil_space(i);
		CHECK(run(ADVFSDB_PATH, "", "cat /tiny") == 0);
		FSCK("-n", 4, "\"fsck_advfs -p\" repairs that\n");
		FSCK("-p", 1, "CLEAN: repaired\n");
		CHECK((strstr(out, "or its summary was repaired") != NULL) ==
		    ((i & 125U) != 0));
		good(__LINE__);
	}
	/* A power cut at each write.  Another run does the rest. */
	for (k = 1; bs == 4096U && k < 60U; k++) {
		spoil_space(1U | 2U | 8U | 16U | 64U | 128U);
		snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_WRITE=%u %s",
		    FAULT_PATH, k, FSCK_PATH);
		rc = run(cmd, "-p", "");
		CHECK(rc == 99 || rc == 1);
		CHECK(check() == ADVFS_E_OK && res.nerr == 0);
		if (rc == 1)
			break;
		CHECK(run(FSCK_PATH, "-p", "") <= 1);
		good(__LINE__);
	}
	CHECK(bs != 4096U || (k > 10U && k < 60U));
	/* What a newer program has made */
	h = get(summary);
	h->version = ADVFS_W32(2);
	put(summary, h);
	spoil_space(1);
	FSCK("-p", 4, "version 2 is not known here");
	CHECK(strstr(out, "nothing was written") != NULL);
	h = get(summary);
	h->version = ADVFS_W32(1);
	put(summary, h);
	FSCK("-p", 1, "CLEAN: repaired\n");
	good(__LINE__);
	/* New blocks would not be read */
	IN_FIXED(ADVFS5_FIXED_SUMMARY, ADVFS5_CR_EXTENTS, advfs5_extent_t,
	    r[0].at ^= ADVFS_W64(ADVFS5_EXT_UNWRITTEN));
	FSCK("-n", 4, "is missing");
	CHECK(strstr(out, "repairs that") == NULL);
	FSCK("-p", 4, "nothing was written");
	IN_FIXED(ADVFS5_FIXED_SUMMARY, ADVFS5_CR_EXTENTS, advfs5_extent_t,
	    r[0].at ^= ADVFS_W64(ADVFS5_EXT_UNWRITTEN));
	good(__LINE__);
}

static uint32_t max_seg;	/* for spoil_log(), in units, or 0 */

static uint64_t log_top;	/* the highest number in the anchors */

/* Anchors that say that n more segments than there are were durable.  With
 * n = 0 there are none. */
static void
spoil_log(uint32_t n)
{
	const uint64_t at = ADVFS_R64(hdr.log_blk) * bs;
	struct advfs5_log_anchor a;
	uint8_t sector[512];
	advfs5_jrnl_t j;
	advfs5_dev_t v;
	int i;

	CHECK(advfs5_vol_open(&v, path, false) == ADVFS_E_OK);
	CHECK(advfs5_jrnl_load(&j, &v, 1) == ADVFS_E_OK);
	CHECK(j.state == ADVFS5_LOG_OK);
	a = j.scan.anchor;
	a.durable_seq = j.scan.last.seq + n;
	log_top = a.durable_seq;
	if (max_seg != 0)
		j.geo.max_seg = max_seg * j.geo.unit;
	for (i = 0; i < 2; i++) {
		advfs5_log_anchor_fill(sector, &j.geo, i, &a);
		if (n == 0)
			sector[30] ^= 1U;
		CHECK(pwrite(fd, sector, sizeof(sector), (off_t)(at +
		    advfs5_log_anchor_off(&j.geo, i))) ==
		    (ssize_t)sizeof(sector));
	}
	advfs5_jrnl_free(&j);
	advfs5_vol_close(&v);
}

/* A segment is missing behind those of log_tiny(), which had this many units.
 * The anchors do not know that it was durable, but the next segment does, which
 * is as small as it can be. */
static void
lose_segment(uint32_t units)
{
	const uint64_t at = ADVFS_R64(hdr.log_blk) * bs;
	struct advfs5_log_anchor a;
	struct advfs5_log_build b;
	struct advfs5_log_seg s;
	uint8_t sector[512], *page[ADVFS5_HDR_UNIT / ADVFS5_LOG_PGSZ];
	advfs5_jrnl_t j;
	advfs5_dev_t v;
	uint32_t i;

	CHECK(advfs5_vol_open(&v, path, false) == ADVFS_E_OK);
	CHECK(advfs5_jrnl_load(&j, &v, 1) == ADVFS_E_OK);
	CHECK(j.state == ADVFS5_LOG_OK);
	a = j.scan.anchor;
	a.durable_seq = a.tail_seq;
	a.clean = false;
	for (i = 0; i < 2U; i++) {
		advfs5_log_anchor_fill(sector, &j.geo, (int)i, &a);
		CHECK(pwrite(fd, sector, 512, (off_t)(at +
		    advfs5_log_anchor_off(&j.geo, (int)i))) == 512);
	}
	for (i = 0; i < j.geo.unit; i++) {
		page[i] = calloc(1, ADVFS5_LOG_PGSZ);
		CHECK(page[i] != NULL);
	}
	log_top = j.scan.last.seq + 2U;
	s = (struct advfs5_log_seg){ .seq = log_top,
	    .durable_seq = log_top - 1U, .first_txn = 1, .last_txn = 1,
	    .pos = j.scan.last.pos + j.scan.last.pages + units * j.geo.unit };
	advfs5_log_begin(&b, page, j.geo.unit);
	CHECK(advfs5_log_finish(&b, &j.geo, a.epoch, &s) &&
	    s.pages == j.geo.unit);
	for (i = 0; i < s.pages; i++) {
		CHECK(pwrite(fd, page[i], ADVFS5_LOG_PGSZ, (off_t)(at +
		    advfs5_log_ring_off(&j.geo, s.pos + i))) ==
		    ADVFS5_LOG_PGSZ);
		free(page[i]);
	}
	advfs5_jrnl_free(&j);
	CHECK(advfs5_jrnl_load(&j, &v, 1) == ADVFS_E_OK);
	CHECK(j.state == ADVFS5_LOG_GAP);
	advfs5_jrnl_free(&j);
	advfs5_vol_close(&v);
}

/* What a segment with this number has left in the place of the block */
static void
newer_tiny(uint64_t seq)
{
	advfs5_cell_t *c = get(cells + 2U);

	memcpy((advfs5_part_t *)find(&c[C_TINY], ADVFS5_CR_DATA) + 1, "newer",
	    5);
	put_seq(cells + 2U, c, seq);
}

/* The first page of the ring, where the tail is */
static off_t
ring(void)
{
	return (off_t)(ADVFS_R64(hdr.log_blk) * bs + ADVFS_R32(hdr.align_size));
}

/* And nobody knows if there are leaks */
static void
file_short_half(void)
{
	file_short();
	half(bitmap);
}

/* The record of the directory of a fileset, with a leak */
static void
files_short(void)
{
	IN_CELL(C_FSET, ADVFS5_CR_FILE, advfs5_file_t,
	    r->blks = ADVFS_W64(ADVFS_R64(r->blks) + 2U));
	leaked();
}

static void
files_size(void)
{
	IN_CELL(C_FSET, ADVFS5_CR_FILE, advfs5_file_t,
	    r->size = ADVFS_W64(ADVFS_R64(r->size) + bs));
	leaked();
}

/* The directory of a fileset seems to have almost all of the volume */
static void
files_long(void)
{
	IN_CELL(C_FSET, ADVFS5_CR_EXTENTS, advfs5_extent_t,
	    r[1].off = ADVFS_W64(60000ULL));
}

/* Errors in files and folders that can be there together */
static void
spoil_files(void)
{
	blks();
	nlink();
	tiny_size();
	folder_small();
	parent();
	name_type();
	name_dots();
	files_map();
	cells_map();
	fileset_files();
	add_name(root, "gone", 99, REUSE, ADVFS5_FT_REG);
	add_name(new + B_FOLDER, "stale", F_TINY, REUSE - 1U, ADVFS5_FT_REG);
	work_reuse();
	folder_largest();
}

/* Numbers and cells that do not agree */
static void
spoil_cells(void)
{
	swapped();
	lost_first();
	two_numbers();
	lost_set();
}

/* Fixed cells do not fill a large block, and the others there are for all files.
 * Move one there, with a wrong number of links. */
static void
fixed_nlink(void)
{
	const uint32_t n = ADVFS5_FIXED_COUNT;
	advfs5_cell_t *from = get(cells + 2U), *to = get(cells + 1U);
	advfs5_filenum_t *f = get(files + 1U);

	to[n] = from[C_TINY];
	memset(&from[C_TINY], 0, sizeof(*from));
	put(cells + 2U, from);
	put_fixed(to);
	f[F_TINY].cell = ADVFS_W64(advfs5_cell_addr(1, 1, n));
	put(files + 1U, f);
	good(__LINE__);
	IN_FIXED(n, ADVFS5_CR_FILE, advfs5_file_t, r->nlink = ADVFS_W32(9));
}

static void
root_nlink(void)
{
	IN_CELL(C_ROOT, ADVFS5_CR_FILE, advfs5_file_t, r->nlink = 0);
}

/* The only name of a folder is from an older file.  The number of links is what
 * is left without that name. */
static void
no_way_in(void)
{
	advfs5_folder_t *h = get(root);

	entry(h, 5)->reuse = ADVFS_W32(REUSE - 1U);
	put(root, h);
	IN_CELL(C_FOLDER, ADVFS5_CR_FILE, advfs5_file_t,
	    r->nlink = ADVFS_W32(1));
}

/* What only -y repairs, and nothing is lost by it */
static void
files_test(void)
{
	static void (*const make[])(void) = {
		files_map, cells_map, blks, nlink, tiny_size, folder_size,
		folder_small, parent, name_file, name_reuse, name_type,
		name_byte, name_dots,
		name_no_folder,
		folder_largest, fileset_files, work_named, work_folder,
		work_reuse, work_none, work_twice, work_old, open_parent,
		root_nlink, spoil_files, fixed_nlink,
		bad_reuse, lost_file, swapped, lost_set, lost_first,
		two_numbers,
	};
	/* A repair would drop contents, and nobody would know */
	static void (*const lose[])(void) = {
		root_file, folder_file, folder_link, file_link, file_fifo,
		link_file,
		folder_short, file_short, file_short_half, files_short,
		files_size,
		folder_reg_fifo, folder_reg_reg,
		lost_blks, cell_twice, cell_twice_free, reuse_short,
	};
	const size_t len = (size_t)(64U + NEW_BLKS + 1U) * bs;
	uint8_t *mem = calloc(1, len), *bad = calloc(1, len);
	uint32_t i, k;
	char cmd[1024];
	int rc = 0;

	CHECK(mem != NULL && bad != NULL);
	if (mem == NULL || bad == NULL)
		return;
	keep(mem, false);
	/* For its entries there is less memory than for those of the volume */
	files_long();
	keep(bad, false);
	refused(__LINE__, "-y", 4, "blocks have another owner too", bad);
	snprintf(cmd, sizeof(cmd), "ulimit -v 400000; %s", FSCK_PATH);
	expect(__LINE__, run(cmd, "-n", ""), 4, "it has 60000 blocks");
	CHECK(strstr(out, "3 files, 2 folders, 1 other, ") != NULL);
	keep(mem, true);
	for (i = 0; i < sizeof(make) / sizeof(make[0]); i++) {
		if (make[i] == fixed_nlink && advfs5_cells_per_blk(bs) <=
		    ADVFS5_FIXED_COUNT)
			continue;
		make[i]();
		keep(bad, false);
		refused(__LINE__, "-n", 4, "; \"fsck_advfs -y\" repairs that\n",
		    bad);
		refused(__LINE__, "-p", 4, "nothing was written; \"fsck_advfs "
		    "-y\" repairs that\n", bad);
		FSCK("-y", 1, " errors in files and folders were repaired.\n");
		CHECK(strstr(out, "\nCLEAN: repaired\n") != NULL);
		CHECK(strstr(out, "bitmap") == NULL);
		good(__LINE__);
		CHECK(run(ADVFSDB_PATH, "", "cat /folder/again") == 0 ||
		    make[i] == open_parent || make[i] == work_twice ||
		    make[i] == work_old);
		keep(mem, true);
	}
	/* Nobody knows if a block that cannot be read is one of a folder */
	folder_reg_fifo();
	keep(bad, false);
	snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_ERRNO=61 FAULT_PAGE=%u "
	    "%s", FAULT_PATH, (unsigned)((new + B_FOLDER) * bs / 8192U),
	    FSCK_PATH);
	expect(__LINE__, run(cmd, "-y", ""), 8, "cannot be read");
	refused(__LINE__, "-n", 4, "blocks of a folder", bad);
	keep(mem, true);
	/* The names that were left out are really gone */
	spoil_files();
	FSCK("-y", 1, "14 errors in files and folders were repaired.\n");
	CHECK(run(ADVFSDB_PATH, "", "ls /") == 0 &&
	    strstr(out, "gone") == NULL && strstr(out, "tiny") != NULL);
	CHECK(run(ADVFSDB_PATH, "", "ls /folder") == 0 &&
	    strstr(out, "stale") == NULL && strstr(out, "again") != NULL);
	CHECK(run(ADVFSDB_PATH, "", "cat /tiny") == 0 &&
	    strcmp(out, "hello") == 0);
	CHECK(!has(path, "gone", 5) && !has(path, "stale", 6));
	keep(mem, true);

	/* After a replay, with leaks, and with a log that is damaged */
	for (i = 0; i < 2U; i++) {
		spoil_files();
		log_tiny("HELLO");
		if (i == 1)
			spoil_log(1);
		spoil_space(1U | 2U | 8U | 128U);
		FSCK("-y", 1, i == 0 ? "the log was replayed.\n" :
		    "A new log was made.");
		CHECK(strstr(out, "errors in files and folders") != NULL);
		good(__LINE__);
		CHECK(run(ADVFSDB_PATH, "", "cat /tiny") == 0 &&
		    strcmp(out, "HELLO") == 0);
		keep(mem, true);
	}

	/* Not together with an error that cannot be repaired */
	for (i = 0; i < 2U + sizeof(lose) / sizeof(lose[0]); i++) {
		if (i >= 2U) {
			lose[i - 2U]();
		} else if (i == 0) {
			spoil_files();
			attr_value();
		} else {
			open_nowhere();
		}
		keep(bad, false);
		refused(__LINE__, "-y", 4, "nothing was written, as", bad);
		keep(mem, true);
	}

	/* A power cut at each write.  Another run does the rest. */
	for (i = 0, k = 1; bs == 4096U && i < 2U && k < 99U; k++) {
		if (i == 0)
			spoil_files();
		else
			spoil_cells();
		snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_WRITE=%u %s",
		    FAULT_PATH, k, FSCK_PATH);
		rc = run(cmd, "-y", "");
		CHECK(rc == 99 || rc == 1);
		CHECK(check() == ADVFS_E_OK && res.nerr == 0 && res.nfix <= 14);
		if (rc == 1) {
			CHECK(k > 10U);
			k = 0;
			i++;
		} else {
			CHECK(run(FSCK_PATH, "-y", "") <= 1);
			good(__LINE__);
		}
		keep(mem, true);
	}
	CHECK(bs != 4096U || i == 2U);
	/* And lost, half written or destroyed blocks */
	for (i = 0; i < 2U; i++) {
		if (i == 0)
			spoil_files();
		else
			spoil_cells();
		mended = 14;
		CHECK(lost_writes(__LINE__, "-y", NULL, "", -1) > 5U);
		mended = 0;
		CHECK(memcmp(on_disk(), "hello", 5) == 0);
		keep(mem, true);
		good(__LINE__);
	}
	free(mem);
	free(bad);
}

/* ------------------------------------------------------------------ */
/* Files without a name                                               */
/* ------------------------------------------------------------------ */

/* A wrong checksum of a block, and nothing else */
static void
root_bad(void)
{
	half(root);
}

static void
folder_bad(void)
{
	half(new + B_FOLDER);
}

/* The block of the folder is one of another file, so no name counts */
static void
folder_other(void)
{
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FOLDER, .fileset = 1, .file = F_LINK,
		.reuse = REUSE,
	};
	uint8_t *p = get(new + B_FOLDER);
	advfs5_blk_t *h = (advfs5_blk_t *)(void *)(p - sizeof(*h));

	h->file = ADVFS_W64(owner.file);
	put(new + B_FOLDER, p);
}

/* The first entry behind ".." has a length that cannot be */
static void
root_len(void)
{
	advfs5_folder_t *h = get(root);

	entry(h, 2)->len = ADVFS_W16(12);
	put(root, h);
}

/* The number of names that F_TINY has more */
static void
more_links(uint32_t n)
{
	IN_CELL(C_TINY, ADVFS5_CR_FILE, advfs5_file_t,
	    r->nlink = ADVFS_W32(ADVFS_R32(r->nlink) + n));
}

/* The name of the folder is that of a file */
static void
name_taken(void)
{
	no_way_in();
	add_name(root, "lost+found", F_TINY, REUSE, ADVFS5_FT_REG);
	more_links(1);
}

/* No name fits into the root folder */
static void
root_full(void)
{
	advfs5_folder_t *h;
	char name[232];
	uint32_t n = 0;

	no_way_in();
	memset(name, 'n', sizeof(name) - 1U);
	name[sizeof(name) - 1U] = '\0';
	while (h = get(root), ADVFS_R16(h->largest) >= 24U) {
		if (ADVFS_R16(h->largest) < 248U)
			name[ADVFS_R16(h->largest) - 24U] = '\0';
		snprintf(name, 6, "%05u", n++);
		name[5] = 'n';
		add_name(root, name, F_TINY, REUSE, ADVFS5_FT_REG);
	}
	more_links(n);
}

/* The folder is full, and its cell has an attribute that goes on in the next
 * one, so nothing can come behind that */
static void
full_attr(void)
{
	advfs5_folder_t *h = get(root);
	uint8_t value[200];
	char name[232];
	advfs5_dirent_t *e;
	advfs5_cell_t *c;
	advfs5_extent_t *x;
	advfs5_file_t *f;
	uint32_t n, left;

	/* Its name goes back to the free space */
	e = entry(h, 6);
	n = ADVFS_R16(e->len) + ADVFS_R16(entry(h, 7)->len);
	memset(entry(h, 7), 0, sizeof(*e));
	memset(e, 0, 24);
	e->len = ADVFS_W16((uint16_t)n);
	h->largest = ADVFS_W16((uint16_t)n);
	put(root, h);
	add_name(root, "lost+found", F_ATTR, REUSE, ADVFS5_FT_DIR);

	c = get(cells + 2U);
	memcpy(value, (uint8_t *)((advfs5_attr_t *)find(&c[C_ATTR],
	    ADVFS5_CR_ATTR) + 1) + 8, sizeof(value));
	n = ADVFS_R32(((advfs5_attr_t *)find(&c[C_ATTR], ADVFS5_CR_ATTR))->
	    crc32c);
	memset(c[C_ATTR].recs, 0, sizeof(c[C_ATTR].recs));
	c[C_ATTR].used = 0;
	f = file(&c[C_ATTR], F_ATTR, ADVFS5_FT_DIR, bs);
	f->nlink = ADVFS_W32(2);
	f->extents = f->blks = ADVFS_W64(1ULL);
	x = rec(&c[C_ATTR], ADVFS5_CR_EXTENTS, 2U * sizeof(*x));
	x[0].at = ADVFS_W64(advfs5_addr(1, new + B_FREE));
	x[1].off = ADVFS_W64(1ULL);
	memcpy(attr(&c[C_ATTR], value, LONG_LEN, sizeof(value), 0), value,
	    sizeof(value));
	((advfs5_attr_t *)find(&c[C_ATTR], ADVFS5_CR_ATTR))->crc32c =
	    ADVFS_W32(n);
	put(cells + 2U, c);
	IN_CELL(C_ROOT, ADVFS5_CR_FILE, advfs5_file_t, r->nlink = ADVFS_W32(4));
	IN_CELL(C_FSET, ADVFS5_CR_FILESET, advfs5_fileset_t,
	    r->blks = ADVFS_W64(ADVFS_R64(r->blks) + 1U));

	h = init(ADVFS5_BLK_FOLDER, 1, F_ATTR, REUSE, 0);
	advfs5_folder_init((uint8_t *)h - sizeof(advfs5_blk_t), bs, 2, 1);
	put(new + B_FREE, h);
	/* 16 bytes are left, which is less than any name needs */
	for (n = 0; h = get(new + B_FREE), left = ADVFS_R16(h->largest),
	    left > 16U; n++) {
		snprintf(name, sizeof(name), "%0*u", left < 264U ? (int)left -
		    32 : left < 512U ? 128 : 231, n);
		add_name(new + B_FREE, name, F_TINY, REUSE, ADVFS5_FT_REG);
	}
	more_links(n);
	set_bits(new + B_FREE, 1, true, 0);
	good(__LINE__);
	no_name();
}

/* All free numbers of the first block have been used too often */
static void
no_numbers(void)
{
	advfs5_filenum_t *f = get(files + 1U);
	uint32_t i;
	uint8_t *map;

	for (i = ADVFS5_FILE_FIRST; i < advfs5_per_blk(bs, sizeof(*f)); i++) {
		if (f[i].cell == 0)
			f[i].reuse = ADVFS_W32(ADVFS5_MAX_REUSE);
	}
	put(files + 1U, f);
	map = get(files);
	map[0] |= 2;
	put(files, map);
	no_name();
}

/* The file of the cells gets a tree with two leaves */
static void
cells_tree(void)
{
	const uint64_t file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_CELLS);
	advfs5_cell_t c = ((advfs5_cell_t *)get(cells + 1U))[
	    ADVFS5_FIXED_CELLS], *fixed;
	const uint8_t *old = find(&c, ADVFS5_CR_EXTENTS);
	const uint32_t at = (uint32_t)(old - 8 - c.recs);
	advfs5_file_t *f = find(&c, ADVFS5_CR_FILE);
	advfs5_extent_t was[2], *e;
	advfs5_root_t *r;
	advfs5_tree_t *t;
	uint32_t i;

	memcpy(was, old, sizeof(was));
	/* It is the last record */
	CHECK(at + 8U + sizeof(was) == ADVFS_R16(c.used));
	memset(c.recs + at, 0, sizeof(c.recs) - at);
	c.used = ADVFS_W16((uint16_t)at);
	r = rec(&c, ADVFS5_CR_ROOT, sizeof(*r));
	r->root = ADVFS_W64(advfs5_addr(1, new + B_FREE + 1U));
	r->height = 2;
	r->type = ADVFS5_TREE_EXTENTS;
	r->count = ADVFS_W64(2ULL);
	f->extents = ADVFS_W64(2ULL);
	f->blks = ADVFS_W64(ADVFS_R64(f->blks) + 3U);
	for (i = 0; i < 3U; i++) {
		t = init(ADVFS5_BLK_TREE, 0, file, 0, 0);
		e = (void *)(t + 1);
		t->type = ADVFS_W16(ADVFS5_TREE_EXTENTS);
		t->version = ADVFS5_TREE_VERSION;
		t->level = i == 0;
		t->count = ADVFS_W32(i == 0 ? 2U : 1U);
		t->first = ADVFS_W64(i == 2U ? 1ULL : 0);
		t->end = i == 0 ? UINT64_MAX : i == 1U ? ADVFS_W64(1ULL) :
		    was[1].off;
		t->right = i == 1U ? ADVFS_W64(advfs5_addr(1, new + B_FREE +
		    3U)) : 0;
		e[0].off = t->first;
		e[0].at = i == 0 ? ADVFS_W64(advfs5_addr(1, new + B_FREE +
		    2U)) : ADVFS_W64(ADVFS_R64(was[0].at) + i - 1U);
		if (i == 0) {
			e[1].off = ADVFS_W64(1ULL);
			e[1].at = ADVFS_W64(advfs5_addr(1, new + B_FREE + 3U));
		}
		put(new + B_FREE + 1U + i, t);
	}
	set_bits(new + B_FREE + 1U, 3, true, ADVFS5_AREA_TREES);
	fixed = get(cells + 1U);
	fixed[ADVFS5_FIXED_CELLS] = c;
	put_fixed(fixed);
}

/* Trees that are damaged above the leaves, and some that cannot be repaired */
static void
trees(void)
{
	static const struct {
		void		(*make)(void);
		bool		 good;
	} make[] = {
		{ tree_half, true }, { tree_old, true }, { tree_none, true },
		{ tree_next, true },
		{ tree_count, true }, { tree_count_low, true },
		{ leaf_freed, true }, { leaf_twice, false },
	};
	const size_t len = (size_t)(64U + NEW_BLKS + 1U) * bs;
	uint8_t *mem = calloc(1, len), *bad = calloc(1, len);
	uint8_t *was = malloc(bs), *now = malloc(bs);
	uint32_t i, k;
	bool good_one;

	CHECK(mem != NULL && bad != NULL && was != NULL && now != NULL);
	if (mem == NULL || bad == NULL || was == NULL || now == NULL)
		return;
	keep(mem, false);
	memcpy(was, get(new + B_TREE), bs - sizeof(advfs5_blk_t));
	for (i = 0; i < sizeof(make) / sizeof(make[0]); i++) {
		make[i].make();
		keep(bad, false);
		if (make[i].good) {
			refused(__LINE__, "-p", 4, "; \"fsck_advfs -y\" "
			    "repairs that\n", bad);
			FSCK("-y", 1, "\nCLEAN: repaired\n");
			good(__LINE__);
			CHECK(memcmp(was, get(new + B_TREE), bs -
			    sizeof(advfs5_blk_t)) == 0);
		} else {
			refused(__LINE__, "-y", 4, "nothing was written", bad);
		}
		keep(mem, true);
	}

	/* Something is lost, or can be */
	for (i = 0; i < 5U; i++) {
		if (i < 2U)
			half(new + (i == 0 ? B_LEAF : B_LEAF2));
		if (i == 4U)
			tree_count();
		else
			half(new + B_TREE);
		if (i == 2U || i == 4U)
			leaked();
		if (i == 3U)
			half(bitmap);
		keep(bad, false);
		refused(__LINE__, "-y", 4, i == 2U ? "blocks that nothing "
		    "leads to can be a part of it" : i == 3U && bs == 4096U ?
		    "nobody knows all of its blocks" : "nothing was written",
		    bad);
		keep(mem, true);
	}

	/* Nothing else can be read without that */
	cells_tree();
	good(__LINE__);
	memcpy(was, get(new + B_FREE + 1U), bs - sizeof(advfs5_blk_t));
	half(new + B_FREE + 1U);
	keep(bad, false);
	refused(__LINE__, "-n", 4, "; \"fsck_advfs -y\" repairs that\n", bad);
	FSCK("-y", 1, "[ERR]  cell file of volume 1: volume 1, block ");
	CHECK(strstr(out, "\nCLEAN: repaired\n") != NULL);
	good(__LINE__);
	CHECK(memcmp(was, get(new + B_FREE + 1U), bs - sizeof(advfs5_blk_t)) ==
	    0);
	/* A leaf of it */
	half(new + B_FREE + 2U);
	keep(bad, false);
	refused(__LINE__, "-y", 4, "nothing was written", bad);
	keep(mem, true);

	/* Each of the blocks above the leaves, and more than one of them */
	three_levels();
	good(__LINE__);
	keep(mem, false);
	for (i = 1; i < 8U; i++) {
		for (k = 0; k < 3U; k++) {
			if (i & 1U << k)
				half(new + (k == 0 ? B_TREE : k == 1U ? B_MID :
				    B_MID2));
		}
		/* The root needs both others */
		good_one = i == 1U || (i & 1U) == 0;
		keep(bad, false);
		if (good_one) {
			FSCK("-y", 1, "\nCLEAN: repaired\n");
			good(__LINE__);
			for (k = 0; k < 3U; k++) {
				const uint64_t blk = new + (k == 0 ? B_TREE :
				    k == 1U ? B_MID : B_MID2);

				memcpy(now, get(blk), bs -
				    sizeof(advfs5_blk_t));
				keep(bad, false);
				keep(mem, true);
				CHECK(memcmp(now, get(blk), bs -
				    sizeof(advfs5_blk_t)) == 0);
				keep(bad, true);
			}
		} else {
			refused(__LINE__, "-y", 4, "nothing was written", bad);
		}
		keep(mem, true);
	}
	/* With a block in the middle that does not lead to all below it */
	mid(B_MID, 1, 0, B_LEAF, 1, B_LEAF3, 3, advfs5_addr(1, new + B_MID2));
	FSCK("-y", 1, "\nCLEAN: repaired\n");
	good(__LINE__);
	free(mem);
	free(bad);
	free(was);
	free(now);
}

/* What -y puts into /lost+found, or what else it does with names */
static const struct {
	void		(*make)(void);
	uint32_t	n;		/* files in /lost+found */
	const char	*cmd;		/* for advfsdb */
	const char	*text;		/* what it prints */
} losts[] = {
	{ name_twice,	0, "cat /folder/again", "hello" },
	{ name_folder,	0, "cat /folder/again", "hello" },
	{ folder_loop,	1, "cat /lost+found/#19/again", "hello" },
	{ no_name,	1, "ls /lost+found", "#18" },
	{ no_way_in,	1, "cat /lost+found/#19/again", "hello" },
	{ work_no_name,	1, "ls /lost+found", "#19" },
	{ open_not_empty, 1, "cat /lost+found/#19/again", "hello" },
	{ name_taken,	1, "cat /lost+found.1/#19/again", "hello" },
	{ root_full,	1, "cat /lost+found/#19/again", "hello" },
	{ full_attr,	1, "ls /lost+found", "#18" },
	{ full_attr,	1, "stat /lost+found", "user.test" },
	{ no_numbers,	1, "stat /lost+found/#18", "File 18, " },
	{ root_bad,	1, "ls /lost+found", "#16" },
	{ folder_bad,	0, "cat /tiny", "hello" },
	{ folder_other,	0, "ls /", "folder" },
	{ root_len,	1, "cat /folder/again", "hello" },
};

/* One file has all blocks that were free but these, so there is no place for
 * the folder */
static uint32_t left;

static void
no_space(void)
{
	uint32_t keep_free = left;
	const uint32_t bits = advfs5_group_blks(bs);
	advfs5_cell_t *c, old;
	advfs5_file_t *f;
	advfs5_extent_t list[12];
	uint64_t blk, n = 0;
	uint32_t run, i = 0;
	uint8_t *b, *map;

	memset(list, 0, sizeof(list));
	for (blk = 0; blk < nblk; blk += run) {
		b = get(bitmap + blk / bits) - sizeof(advfs5_blk_t);
		i = advfs5_bits_next(b, bs, (uint32_t)(blk % bits), false);
		run = i - (uint32_t)(blk % bits);
		if (run > 0)
			continue;
		run = advfs5_bits_next(b, bs, i, true) - i;
		for (i = 0; list[i].at != 0; i++)
			;
		CHECK(i < 11U);
		if (i == 11U)
			return;
		if (run > keep_free) {
			run -= keep_free;
			blk += keep_free;
			keep_free = 0;
		}
		list[i].at = ADVFS_W64(advfs5_addr(1, blk));
		n += run;
		list[i + 1U].off = ADVFS_W64(n);
		set_bits(blk, run, true, 0);
	}
	for (i = 0; list[i].at != 0; i++)
		;
	c = get(cells + 2U);
	memset(&c[C_ATTR], 0, sizeof(*c));
	memset(&c[C_ATTR2], 0, sizeof(*c));
	f = file(&c[C_ATTR], F_ATTR, ADVFS5_FT_REG, n * bs);
	f->blks = ADVFS_W64(n);
	f->extents = ADVFS_W64((uint64_t)i);
	memcpy(rec(&c[C_ATTR], ADVFS5_CR_EXTENTS, (i + 1U) * sizeof(*list)),
	    list, (i + 1U) * sizeof(*list));
	old = c[C_FSET];
	((advfs5_fileset_t *)find(&c[C_FSET], ADVFS5_CR_FILESET))->blks =
	    ADVFS_W64(n + ADVFS_R64(((advfs5_fileset_t *)find(&old,
	    ADVFS5_CR_FILESET))->blks));
	put(cells + 2U, c);
	if (advfs5_cells_per_blk(bs) == 8U) {
		map = get(cells);
		map[0] &= (uint8_t)~4U;
		put(cells, map);
	}
}

static void
lost_names(void)
{
	const size_t len = (size_t)(64U + NEW_BLKS + 1U) * bs;
	uint8_t *mem = calloc(1, len), *bad = calloc(1, len);
	uint32_t i, k, n;
	char cmd[1024];
	const char *p;
	int rc;

	CHECK(mem != NULL && bad != NULL);
	if (mem == NULL || bad == NULL)
		return;
	keep(mem, false);
	for (i = 0; i < sizeof(losts) / sizeof(losts[0]); i++) {
		losts[i].make();
		keep(bad, false);
		refused(__LINE__, "-n", 4, "; \"fsck_advfs -y\" repairs that\n",
		    bad);
		refused(__LINE__, "-p", 4, "nothing was written; \"fsck_advfs "
		    "-y\" repairs that\n", bad);
		FSCK("-y", 1, "\nCLEAN: repaired\n");
		for (n = 0, p = out; (p = strstr(p, " in the folder for lost "
		    "files now\n")) != NULL; p++)
			n++;
		if (n != losts[i].n) {
			printf("FAIL: damage %u: %u files\n%s\n", i, n, out);
			nfail++;
		}
		good(__LINE__);
		if (run(ADVFSDB_PATH, "", losts[i].cmd) != 0 ||
		    strstr(out, losts[i].text) == NULL) {
			printf("FAIL: damage %u: %s: %s\n", i, losts[i].cmd,
			    out);
			nfail++;
		}
		keep(mem, true);
	}
	good(__LINE__);

	/* No space: nothing changes, and a second run gives the same */
	no_space();
	good(__LINE__);
	no_name();
	keep(bad, false);
	for (i = 0; i < 2U; i++) {
		FSCK("-y", 4, "NOT CLEAN: there is no space for the names of 1 "
		    "files");
		CHECK(check() == ADVFS_E_OK && res.nerr == 0 &&
		    res.nfix == 1U && res.nlost == 1U);
	}
	keep(mem, true);
	good(__LINE__);

	/* A power cut at each write */
	for (i = 0; bs == 4096U && i < 3U; i++) {
		for (k = 1; k < 199U; k++) {
			if (i == 0)
				root_full();
			else if (i == 1U)
				no_numbers();
			else
				open_not_empty();
			snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s "
			    "FAULT_WRITE=%u %s", FAULT_PATH, k, FSCK_PATH);
			rc = run(cmd, "-y", "");
			CHECK(rc == 99 || rc == 1);
			CHECK(check() == ADVFS_E_OK && res.nerr == 0 &&
			    res.nfix <= 3U);
			if (rc == 1)
				break;
			/* The kernel would delete it */
			CHECK(strstr(out, "is to be deleted, but has") == NULL);
			CHECK(run(FSCK_PATH, "-y", "") <= 1);
			good(__LINE__);
			CHECK(run(ADVFSDB_PATH, "", i == 1U ?
			    "stat /lost+found/#18" :
			    "cat /lost+found/#19/again") == 0);
			keep(mem, true);
		}
		CHECK(k > 20U && k < 199U);
		keep(mem, true);
	}
	/* And lost, half written or destroyed blocks */
	for (i = 0; i < 3U; i++) {
		if (i == 0)
			root_full();
		else if (i == 1U)
			root_bad();
		else
			no_numbers();
		mended = i == 1U ? 1000U : 3U;
		CHECK(lost_writes(__LINE__, "-y", NULL, "", -1) > 5U);
		mended = 0;
		keep(mem, true);
		good(__LINE__);
	}
	free(mem);
	free(bad);
}

/* ------------------------------------------------------------------ */
/* The index of a folder                                              */
/* ------------------------------------------------------------------ */

#define INDEX_FOLDER	4U	/* blocks of the folder, from B_FOLDER on */

/* With enough names for an index with more than one leaf */
static uint32_t
many_names(void)
{
	const uint32_t n = 150U * (bs / 4096U);
	char name[16];
	uint32_t i;
	uint8_t *p;

	for (i = 1; i < INDEX_FOLDER; i++) {
		p = init(ADVFS5_BLK_FOLDER, 1, F_FOLDER, REUSE, i);
		advfs5_folder_init(p - sizeof(advfs5_blk_t), bs, 0, 0);
		put(new + B_FOLDER + i, p);
	}
	set_bits(new + B_FOLDER + 1U, INDEX_FOLDER - 1U, true, 0);
	IN_CELL(C_FOLDER, ADVFS5_CR_FILE, advfs5_file_t,
	    r->size = ADVFS_W64((uint64_t)INDEX_FOLDER * bs);
	    r->blks = ADVFS_W64((uint64_t)INDEX_FOLDER));
	IN_CELL(C_FOLDER, ADVFS5_CR_EXTENTS, advfs5_extent_t,
	    r[1].off = ADVFS_W64((uint64_t)INDEX_FOLDER));
	IN_CELL(C_FSET, ADVFS5_CR_FILESET, advfs5_fileset_t,
	    r->blks = ADVFS_W64(ADVFS_R64(r->blks) + INDEX_FOLDER - 1U));
	for (i = 0; i < INDEX_FOLDER * n; i++) {
		snprintf(name, sizeof(name), "n%05u", i);
		add_name(new + B_FOLDER + i / n, name, F_TINY, REUSE,
		    ADVFS5_FT_REG);
	}
	more_links(INDEX_FOLDER * n);
	return INDEX_FOLDER * n + 1U;
}

/* A cell gets the record of an index that has to be made */
static void
no_index_yet(uint32_t n)
{
	advfs5_cell_t *c = get(cells + 2U);
	advfs5_root_t *r = rec(&c[n], ADVFS5_CR_INDEX, sizeof(*r));

	((advfs5_cellrec_t *)(void *)r - 1)->unknown = ADVFS5_UNKNOWN_READ;
	r->type = ADVFS5_TREE_NAMES;
	r->hash = ADVFS5_HASH_SIPHASH_2_4;
	r->state = ADVFS5_INDEX_OLD;
	put(cells + 2U, c);
}

/* The names in the index of this cell, or -1 if there is none that counts */
static int64_t
in_index(uint32_t n)
{
	const advfs5_cell_t *c = get(cells + 2U);
	const advfs5_root_t *r = advfs5_cellrec_find(&c[n], ADVFS5_CR_INDEX);

	return r == NULL || r->state != ADVFS5_INDEX_GOOD ? -1 :
	    (int64_t)ADVFS_R64(r->count);
}

/* The root, or its leaf number n - 1 */
static uint64_t
index_blk(uint32_t n)
{
	const advfs5_cell_t *c = get(cells + 2U);
	const advfs5_root_t *r = advfs5_cellrec_find(&c[C_FOLDER],
	    ADVFS5_CR_INDEX);
	const uint64_t blk = advfs5_addr_blk(ADVFS_R64(r->root));
	const advfs5_tree_t *t = get(blk);
	const advfs5_extent_t *e = (const void *)(t + 1);

	CHECK(r->height == 2 && ADVFS_R32(t->count) > 1U);
	return n == 0 ? blk : advfs5_addr_blk(ADVFS_R64(e[n - 1U].at));
}

#define IN_ROOT(stmt)							\
	IN_CELL(C_FOLDER, ADVFS5_CR_INDEX, advfs5_root_t, stmt)

/* Change a block of the index: the head t and the entries e, of which there are
 * n */
#define IN_INDEX(b, stmt) do {						\
	const uint64_t at_ = index_blk(b);				\
	advfs5_tree_t *t = get(at_);					\
	advfs5_extent_t *e = (void *)(t + 1);				\
	const uint32_t n = ADVFS_R32(t->count);				\
	CHECK(e != NULL && n > 1U);					\
	stmt;								\
	put(at_, t);							\
} while (0)

static void
index_blk_no(void)
{
	IN_INDEX(1, e[n / 2U].at = ADVFS_W64((ADVFS_R64(e[n / 2U].at) + 1U) %
	    INDEX_FOLDER));
}

static void
index_far(void)
{
	IN_INDEX(1, e[0].at = ADVFS_W64(1000ULL));
}

static void
index_gap(void)
{
	IN_INDEX(2, e[n - 1U].off |= ADVFS_W64(1ULL));
}

static void
index_hash(void)
{
	IN_INDEX(1, e[n - 1U].off = ADVFS_W64(ADVFS_R64(e[n - 1U].off) +
	    0x10000U));
}

static void
index_less(void)
{
	IN_INDEX(1, memset(&e[n - 1U], 0, sizeof(*e));
	    t->count = ADVFS_W32(n - 1U));
	IN_ROOT(r->count = ADVFS_W64(ADVFS_R64(r->count) - 1U));
}

/* The leaves are not full, as each was made by a split */
static void
index_more(void)
{
	IN_INDEX(1, e[n].off = ADVFS_W64(ADVFS_R64(e[n - 1U].off) + 1U);
	    e[n].at = e[n - 1U].at; t->count = ADVFS_W32(n + 1U));
	IN_ROOT(r->count = ADVFS_W64(ADVFS_R64(r->count) + 1U));
}

static void
index_order(void)
{
	IN_INDEX(1, e[1].off = e[0].off);
}

static void
index_count(void)
{
	IN_ROOT(r->count = ADVFS_W64(ADVFS_R64(r->count) + 1U));
}

/* The leaves are the wrong way round */
static void
index_parent(void)
{
	IN_INDEX(0, const uint64_t a = e[0].at; e[0].at = e[1].at;
	    e[1].at = a);
}

static void
index_level(void)
{
	IN_ROOT(r->height = 1);
}

static void
index_type(void)
{
	IN_INDEX(2, t->type = ADVFS_W16(ADVFS5_TREE_EXTENTS));
}

static void
index_owner(void)
{
	advfs5_tree_t *t = get(index_blk(1));

	((advfs5_blk_t *)(void *)t - 1)->file = ADVFS_W64((uint64_t)F_TREE);
	put(index_blk(1), t);
}

static void
index_root_bad(void)
{
	spoil(index_blk(0) * bs);
}

static void
index_leaf_bad(void)
{
	spoil(index_blk(2) * bs);
}

/* Its blocks are free in the bitmap, too */
static void
index_free(void)
{
	set_bits(index_blk(1), 1, false, 0);
	spoil(index_blk(0) * bs);
}

static void
index_state(void)
{
	IN_ROOT(r->state = ADVFS5_INDEX_OLD);
}

static void
name_gone(void)
{
	advfs5_folder_t *h = get(new + B_FOLDER);

	entry(h, 4)->file = ADVFS_W64(99ULL);
	put(new + B_FOLDER, h);
}

static const struct {
	void		(*make)(void);
	int		 rc;		/* of -n */
	const char	*args;		/* what repairs it */
	const char	*text;
} indexes[] = {
	{ index_blk_no, 4, "-p", "it does not lead to all names" },
	{ index_far, 4, "-p", "it does not lead to all names" },
	{ index_gap, 4, "-p", "names with the same hash have a gap" },
	{ index_hash, 4, "-p", "it does not lead to all names" },
	{ index_less, 4, "-p", "as many names as the folder" },
	{ index_more, 4, "-p", "as many names as the folder" },
	{ index_order, 4, "-p", "its index: volume 1, block " },
	{ index_count, 4, "-p", " names, and not " },
	{ index_parent, 4, "-p", "its index: volume 1, block " },
	{ index_level, 4, "-p", "its index: volume 1, block " },
	{ index_type, 4, "-p", "its index: volume 1, block " },
	{ index_owner, 4, "-p", "its index: volume 1, block " },
	{ index_root_bad, 4, "-p", "its index: volume 1, block " },
	{ index_leaf_bad, 4, "-p", "its index: volume 1, block " },
	{ index_free, 4, "-p", "its index: volume 1, block " },
	{ index_state, 0, "-p", "its index is not kept up any more" },
	{ name_gone, 4, "-y", "folder 19 of fileset 1: " },
};

/* The file that no_space() made is empty again */
static void
fill_gone(void)
{
	advfs5_cell_t *c = get(cells + 2U);
	const advfs5_file_t *f = find(&c[C_ATTR], ADVFS5_CR_FILE);
	const advfs5_extent_t *e = find(&c[C_ATTR], ADVFS5_CR_EXTENTS);
	const uint64_t n = ADVFS_R64(f->blks);
	uint32_t i;

	for (i = 0; e[i].at != 0; i++)
		set_bits(advfs5_addr_blk(ADVFS_R64(e[i].at)), (uint32_t)(
		    ADVFS_R64(e[i + 1U].off) - ADVFS_R64(e[i].off)), false, 0);
	c = get(cells + 2U);
	memset(&c[C_ATTR], 0, sizeof(*c));
	(void)file(&c[C_ATTR], F_ATTR, ADVFS5_FT_REG, 0);
	put(cells + 2U, c);
	IN_CELL(C_FSET, ADVFS5_CR_FILESET, advfs5_fileset_t,
	    r->blks = ADVFS_W64(ADVFS_R64(r->blks) - n));
}

/* The folder has so many names that its index needs more than one commit */
static void
large_index(void)
{
	const uint64_t at = new + 1000U;
	const uint32_t blks = 100, n = 150;
	char name[16];
	uint32_t i;
	uint8_t *p;

	hdr.ro_compat = ADVFS_W64(ADVFS5_RO_COMPAT_INDEX);
	put_hdrs(&hdr, true);
	for (i = 1; i < blks; i++) {
		p = init(ADVFS5_BLK_FOLDER, 1, F_FOLDER, REUSE, i);
		advfs5_folder_init(p - sizeof(advfs5_blk_t), bs, 0, 0);
		put(at + i, p);
	}
	put(at, get(new + B_FOLDER));
	set_bits(new + B_FOLDER, 1, false, 0);
	set_bits(at, blks, true, 0);
	IN_CELL(C_FOLDER, ADVFS5_CR_FILE, advfs5_file_t,
	    r->size = ADVFS_W64((uint64_t)blks * bs);
	    r->blks = ADVFS_W64((uint64_t)blks));
	IN_CELL(C_FOLDER, ADVFS5_CR_EXTENTS, advfs5_extent_t,
	    r[0].at = ADVFS_W64(advfs5_addr(1, at));
	    r[1].off = ADVFS_W64((uint64_t)blks));
	IN_CELL(C_FSET, ADVFS5_CR_FILESET, advfs5_fileset_t,
	    r->blks = ADVFS_W64(ADVFS_R64(r->blks) + blks - 1U));
	for (i = 0; i < blks * n; i++) {
		snprintf(name, sizeof(name), "n%05u", i);
		add_name(at + i / n, name, F_TINY, REUSE, ADVFS5_FT_REG);
	}
	more_links(blks * n);
	no_index_yet(C_FOLDER);
	left = 70;
	no_space();
	left = 0;
	/* It has a part of the names first, whose blocks are free again then */
	FSCK("-p", 1, "There is no space for the indexes of all large folders");
	CHECK(strstr(out, "Freed ") != NULL && strstr(out, "made again") ==
	    NULL);
	CHECK(check() == ADVFS_E_OK && res.nerr + res.nfix + res.nleak +
	    res.nold + res.nstale == 0 && res.nempty == 1U);
	/* The large file goes */
	fill_gone();
	FSCK("-p", 1, "The indexes of 1 folders were made again.\n");
	good(__LINE__);
	CHECK(in_index(C_FOLDER) == (int64_t)blks * n + 1);
	index_state();
	FSCK("-p", 1, "The indexes of 1 folders were made again.\n");
	good(__LINE__);
	index_state();
	mended = 0;
	CHECK(lost_writes(__LINE__, "-p", NULL, "", -1) > 8U);
}

/* A copy with other names has no key of the names as they are */
static void
index_secret(uint32_t what)
{
	const advfs5_cell_t *c = get(cells + 2U);
	const advfs5_root_t *r = advfs5_cellrec_find(&c[C_FOLDER],
	    ADVFS5_CR_INDEX);
	const uint64_t blk = advfs5_addr_blk(ADVFS_R64(r->root));
	char copy[64], args[80];
	const advfs5_tree_t *t;
	const advfs5_extent_t *e;
	uint32_t i;

	/* The keys in the root are also in a leaf */
	t = get(blk);
	e = (const void *)(t + 1);
	snprintf(copy, sizeof(copy), "%s.dump", path);
	snprintf(args, sizeof(args), "metadump %s", copy);
	(void)run(ADVFSDB_PATH, "", args);
	for (i = 1; i < ADVFS_R32(t->count); i++) {
		if (!has(copy, &e[i].off, sizeof(e[i].off)))
			continue;
		printf("FAIL: index %u: a key is in the copy\n", what);
		nfail++;
	}
	(void)unlink(copy);
}

/* Each write is the last one, and then they are lost in part */
static void
index_power(void (*make)(void), const uint8_t *mem, int64_t names)
{
	char cmd[1024];
	uint32_t k;
	int rc;

	for (k = 1; bs == 4096U && k < 400U; k++) {
		keep((uint8_t *)(uintptr_t)mem, true);
		if (make != NULL) {
			FSCK("-p", 1, "made again");
			make();
		}
		snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_WRITE=%u %s",
		    FAULT_PATH, k, FSCK_PATH);
		rc = run(cmd, "-p", "");
		CHECK(rc == 99 || rc == 1);
		CHECK(check() == ADVFS_E_OK && res.nerr == 0 &&
		    res.nfix <= (make != NULL));
		if (rc == 1)
			break;
		CHECK(run(FSCK_PATH, "-p", "") <= 1);
		good(__LINE__);
		CHECK(in_index(C_FOLDER) == names);
	}
	CHECK(bs != 4096U || (k > 10U && k < 400U));
	keep((uint8_t *)(uintptr_t)mem, true);
	if (make != NULL) {
		FSCK("-p", 1, "made again");
		make();
	}
	mended = make != NULL;
	CHECK(lost_writes(__LINE__, "-p", NULL, "", -1) > 5U);
	mended = 0;
}

static void
folder_index(void)
{
	uint8_t *mem = calloc(1, (size_t)(64U + NEW_BLKS + 1U) * bs);
	uint8_t *bad = calloc(1, (size_t)(64U + NEW_BLKS + 1U) * bs);
	char text[64];
	int64_t names;
	uint32_t i;

	CHECK(mem != NULL && bad != NULL);
	if (mem == NULL || bad == NULL)
		return;
	hdr.ro_compat = ADVFS_W64(ADVFS5_RO_COMPAT_INDEX);
	put_hdrs(&hdr, true);
	names = many_names();
	/* A large folder can be without one */
	good(__LINE__);
	no_index_yet(C_FOLDER);
	keep(mem, false);
	refused(__LINE__, "-n", 0, "[OLD]  file 19 of fileset 1: its index is "
	    "not kept up any more", mem);
	FSCK("-p", 1, "The indexes of 1 folders were made again.\n");
	good(__LINE__);
	CHECK(in_index(C_FOLDER) == names);
	FSCK("-p", 0, "blocks in use\nCLEAN\n");
	snprintf(text, sizeof(text), "\nIndex: %" PRId64 " names, 2 levels, ",
	    names);
	expect(__LINE__, run(ADVFSDB_PATH, "", "stat /folder"), 0, text);
	expect(__LINE__, run(ADVFSDB_PATH, "", "tag /folder"), 0,
	    "  record 12 (index of a folder), version 1, ");
	dumps(__LINE__, 0);
	index_secret(0);

	for (i = 0; i < sizeof(indexes) / sizeof(indexes[0]); i++) {
		keep(mem, true);
		FSCK("-p", 1, "made again");
		indexes[i].make();
		dumps(__LINE__, i);
		index_secret(i);
		keep(bad, false);
		refused(__LINE__, "-n", indexes[i].rc, indexes[i].text, bad);
		FSCK(indexes[i].args, 1, "The indexes of 1 folders were made "
		    "again.\n");
		CHECK(strstr(out, "CLEAN: repaired\n") != NULL);
		good(__LINE__);
		if (in_index(C_FOLDER) != names - (indexes[i].args[1] == 'y')) {
			printf("FAIL: index %u: %" PRId64 " names\n", i,
			    in_index(C_FOLDER));
			nfail++;
		}
	}

	/* The mark in the header is not there: no folder may have one */
	for (i = 0; i < 2U; i++) {
		keep(mem, true);
		if (i == 1U)
			FSCK("-p", 1, "made again");
		hdr.ro_compat = 0;
		put_hdrs(&hdr, true);
		keep(bad, false);
		refused(__LINE__, "-n", 4, "the header says that no folder has "
		    "one", bad);
		FSCK("-p", 1, "1 wrong indexes of folders were dropped.\n");
		CHECK(strstr(out, "made again") == NULL);
		good(__LINE__);
		CHECK(advfs5_cellrec_find((const advfs5_cell_t *)get(cells +
		    2U) + C_FOLDER, ADVFS5_CR_INDEX) == NULL);
		hdr.ro_compat = ADVFS_W64(ADVFS5_RO_COMPAT_INDEX);
		put_hdrs(&hdr, true);
		good(__LINE__);
	}

	/* Another way to make the keys, which a later program knows */
	keep(mem, true);
	FSCK("-p", 1, "made again");
	index_hash();
	IN_ROOT(r->hash = 9);
	keep(bad, false);
	refused(__LINE__, "-p", 0, "blocks in use\nCLEAN\n", bad);

	/* No space for it: the folder is without one */
	keep(mem, true);
	no_space();
	keep(bad, false);
	for (i = 0; i < 2U; i++) {
		refused(__LINE__, "-p", 0, "There is no space for the indexes",
		    bad);
		CHECK(strstr(out, "\nCLEAN\n") != NULL);
	}

	/* The root folder gets a name in the same run */
	keep(mem, true);
	no_index_yet(C_ROOT);
	FSCK("-p", 1, "The indexes of 2 folders were made again.\n");
	good(__LINE__);
	CHECK(in_index(C_ROOT) == 5);
	no_way_in();
	FSCK("-y", 1, "\nCLEAN: repaired\n");
	good(__LINE__);
	CHECK(in_index(C_ROOT) == 5 && in_index(C_FOLDER) == names);

	index_power(NULL, mem, names);
	index_power(index_leaf_bad, mem, names);
	free(mem);
	free(bad);
}

/* ------------------------------------------------------------------ */
/* Quotas                                                             */
/* ------------------------------------------------------------------ */

/* Blocks from new on */
#define B_USERS		0U	/* three */
#define B_GROUPS	3U
#define B_PROJECTS	4U
/* Cells in block 2 of the cell file */
#define C_USERS		2U
#define C_GROUPS	3U
#define C_OWNED		4U	/* three files without contents */
#define C_PROJECTS	7U

static uint32_t person;		/* has two files */
#define PROJECT		7U
#define ALL_QUOTAS	(ADVFS5_FSET_USRQUOTA | ADVFS5_FSET_GRPQUOTA |	\
	ADVFS5_FSET_PRJQUOTA)
#define LAST_ID		(UINT32_MAX - 1U)	/* has one */

static void
quota_block(uint32_t b, uint64_t num, uint64_t id, uint64_t nfile,
    uint64_t nblks)
{
	const uint32_t per = advfs5_per_blk(bs, sizeof(advfs5_quota_t));
	advfs5_quota_t *q = init(ADVFS5_BLK_QUOTA, 1, num, REUSE, id / per);

	q += id % per;
	q->files = ADVFS_W64(nfile);
	q->blks = ADVFS_W64(nblks);
	if (id == 0) {
		q->files_until = ADVFS_W64(1111ULL);
		q->blks_until = ADVFS_W64(2222ULL);
	} else {
		q->files_soft = q->blks_soft = ADVFS_W64(1ULL);
		q->files_hard = q->blks_hard = ADVFS_W64(9ULL);
		q->files_until = nfile > 1U ? ADVFS_W64(3333ULL) : 0;
	}
	put(new + b, q - id % per);
}

/* The entry of an id, and in *p what put() needs */
static advfs5_quota_t *
quota_of(uint32_t b, uint32_t id, advfs5_quota_t **p)
{
	*p = get(new + b);
	return *p + id % advfs5_per_blk(bs, sizeof(**p));
}

/* The files with the use of users, groups and projects, and some files that
 * they own */
static void
make_quotas(void)
{
	static const char *const name[3] = { "a", "b", "c" };
	const uint32_t per = advfs5_per_blk(bs, sizeof(advfs5_quota_t));
	const uint64_t last = LAST_ID / per;
	advfs5_cell_t *c;
	advfs5_filenum_t *n;
	advfs5_fileset_t *s;
	advfs5_extent_t *e;
	advfs5_quota_t *p, *q;
	advfs5_file_t *f;
	uint8_t *map;
	uint32_t i;

	person = 2U * per + 5U;
	quota_block(B_USERS, ADVFS5_FILE_USRQUOTA, 0, 1, 1);
	quota_block(B_USERS + 1U, ADVFS5_FILE_USRQUOTA, person, 2, 0);
	quota_block(B_USERS + 2U, ADVFS5_FILE_USRQUOTA, LAST_ID, 1, 0);
	quota_block(B_GROUPS, ADVFS5_FILE_GRPQUOTA, 0, 4, 1);
	quota_block(B_PROJECTS, ADVFS5_FILE_PRJQUOTA, 0, 2, 1);
	q = quota_of(B_PROJECTS, PROJECT, &p);
	q->files = ADVFS_W64(2ULL);
	q->files_hard = ADVFS_W64(9ULL);
	put(new + B_PROJECTS, p);
	set_bits(new, 5, true, 0);

	c = get(cells + 2U);
	f = file(&c[C_USERS], ADVFS5_FILE_USRQUOTA, ADVFS5_FT_REG,
	    (last + 1U) * bs);
	f->extents = ADVFS_W64(5ULL);
	f->blks = ADVFS_W64(3ULL);
	e = rec(&c[C_USERS], ADVFS5_CR_EXTENTS, 6U * sizeof(*e));
	e[0].at = ADVFS_W64(advfs5_addr(1, new + B_USERS));
	e[1].off = ADVFS_W64(1ULL);
	e[1].at = ADVFS_W64((uint64_t)ADVFS5_EXT_HOLE);
	e[2].off = ADVFS_W64(2ULL);
	e[2].at = ADVFS_W64(advfs5_addr(1, new + B_USERS + 1U));
	e[3].off = ADVFS_W64(3ULL);
	e[3].at = ADVFS_W64((uint64_t)ADVFS5_EXT_HOLE);
	e[4].off = ADVFS_W64(last);
	e[4].at = ADVFS_W64(advfs5_addr(1, new + B_USERS + 2U));
	e[5].off = ADVFS_W64(last + 1U);
	f = file(&c[C_GROUPS], ADVFS5_FILE_GRPQUOTA, ADVFS5_FT_REG, bs);
	f->extents = f->blks = ADVFS_W64(1ULL);
	e = rec(&c[C_GROUPS], ADVFS5_CR_EXTENTS, 2U * sizeof(*e));
	e[0].at = ADVFS_W64(advfs5_addr(1, new + B_GROUPS));
	e[1].off = ADVFS_W64(1ULL);
	f = file(&c[C_PROJECTS], ADVFS5_FILE_PRJQUOTA, ADVFS5_FT_REG, bs);
	f->extents = f->blks = ADVFS_W64(1ULL);
	e = rec(&c[C_PROJECTS], ADVFS5_CR_EXTENTS, 2U * sizeof(*e));
	e[0].at = ADVFS_W64(advfs5_addr(1, new + B_PROJECTS));
	e[1].off = ADVFS_W64(1ULL);
	for (i = 0; i < 3U; i++) {
		f = file(&c[C_OWNED + i], ADVFS5_FILE_FIRST + i, ADVFS5_FT_REG,
		    0);
		f->uid = ADVFS_W32(i < 2U ? person : LAST_ID);
		f->project = ADVFS_W32(i > 0 ? PROJECT : 0U);
	}
	s = find(&c[C_FSET], ADVFS5_CR_FILESET);
	s->files = ADVFS_W64(4ULL);
	s->flags = ADVFS_W32(ALL_QUOTAS);
	put(cells + 2U, c);
	if (advfs5_cells_per_blk(bs) == 8U) {
		map = get(cells);
		map[0] |= 4;
		put(cells, map);
	}

	n = get(files + 1U);
	for (i = 0; i < 5U; i++) {
		const uint32_t num = i < 2U ? ADVFS5_FILE_USRQUOTA + i :
		    ADVFS5_FILE_FIRST + i - 2U;

		n[num].cell = ADVFS_W64(advfs5_cell_addr(1, 2, C_USERS + i));
		n[num].reuse = ADVFS_W32(REUSE);
	}
	n[ADVFS5_FILE_PRJQUOTA].cell = ADVFS_W64(advfs5_cell_addr(1, 2,
	    C_PROJECTS));
	n[ADVFS5_FILE_PRJQUOTA].reuse = ADVFS_W32(REUSE);
	put(files + 1U, n);
	for (i = 0; i < 3U; i++)
		add_name(root, name[i], ADVFS5_FILE_FIRST + i, REUSE,
		    ADVFS5_FT_REG);
}

static void
spoil_quotas(void)
{
	advfs5_quota_t *p, *q = quota_of(B_USERS, 0, &p);

	q[0].blks = ADVFS_W64(7ULL);
	q[1].files = ADVFS_W64(1ULL);	/* has nothing */
	q[1].files_until = ADVFS_W64(4444ULL);
	put(new + B_USERS, p);
	q = quota_of(B_USERS + 1U, person, &p);
	q->files = 0;
	put(new + B_USERS + 1U, p);
	q = quota_of(B_USERS + 2U, LAST_ID, &p);
	q->files = ADVFS_W64(5ULL);
	q->files_until = ADVFS_W64(4444ULL);
	put(new + B_USERS + 2U, p);
	q = quota_of(B_GROUPS, 0, &p);
	q->files = ADVFS_W64(3ULL);
	put(new + B_GROUPS, p);
	q = quota_of(B_PROJECTS, PROJECT, &p);
	q->files = ADVFS_W64(1ULL);
	put(new + B_PROJECTS, p);
}

/* A user without a place in the quota */
static void
no_entry(void)
{
	IN_CELL(C_OWNED, ADVFS5_CR_FILE, advfs5_file_t,
	    r->uid = ADVFS_W32(person + advfs5_per_blk(bs,
	    sizeof(advfs5_quota_t))));
}

static void
remove_quota(uint64_t num, uint32_t n, uint32_t b)
{
	advfs5_filenum_t *f = get(files + 1U);
	advfs5_cell_t *c;
	uint8_t *map;

	f[num].cell = 0;
	put(files + 1U, f);
	c = get(cells + 2U);
	memset(&c[n], 0, sizeof(*c));
	put(cells + 2U, c);
	set_bits(new + b, 1, false, 0);
	if (advfs5_cells_per_blk(bs) == 8U) {
		map = get(cells);
		map[0] &= (uint8_t)~4U;
		put(cells, map);
	}
}

static void
no_groups(void)
{
	remove_quota(ADVFS5_FILE_GRPQUOTA, C_GROUPS, B_GROUPS);
}

static void
no_projects(void)
{
	remove_quota(ADVFS5_FILE_PRJQUOTA, C_PROJECTS, B_PROJECTS);
}

/* With nothing to correct, only the mark goes */
static const struct {
	void		(*make)(void);
	uint32_t	flag;
	const char	*what, *text;
} offs[] = {
	{ no_entry,	ADVFS5_FSET_USRQUOTA, "users",
	    "fileset 1: 1 users have files and no place in the quotas" },
	{ no_groups,	ADVFS5_FSET_GRPQUOTA, "groups",
	    "the quotas for groups are on, but file 4 does not exist\n" },
	{ no_projects,	ADVFS5_FSET_PRJQUOTA, "projects",
	    "the quotas for projects are on, but file 5 does not exist\n" },
};

static void
quotas(void)
{
	const size_t len = (size_t)(64U + NEW_BLKS + 1U) * bs;
	uint8_t *mem = calloc(1, len), *bad = calloc(1, len);
	const advfs5_fileset_t *s;
	advfs5_quota_t *p, *q;
	char cmd[1024], text[128];
	uint32_t i, k;
	int rc;

	CHECK(mem != NULL && bad != NULL);
	if (mem == NULL || bad == NULL)
		return;
	make_quotas();
	good(__LINE__);
	keep(mem, false);

	spoil_quotas();
	keep(bad, false);
	refused(__LINE__, "-n", 4, "NOT CLEAN: 6 errors, 0 leaks; \"fsck_advfs "
	    "-p\" repairs that\n", bad);
	snprintf(text, sizeof(text), "fileset 1: user %u has 2 files with 0 "
	    "blocks, and not 0 with 0 as in the quotas\n", person);
	CHECK(strstr(out, text) != NULL);
	CHECK(strstr(out, "group 0 has 4 files with 1 blocks, and not 3 with 1 "
	    "as") != NULL);
	CHECK(strstr(out, "user 1 has 0 files with 0 blocks, and not 1 with 0 "
	    "as") != NULL);
	CHECK(strstr(out, "project 7 has 2 files with 0 blocks, and not 1 with "
	    "0 as") != NULL);
	CHECK(run(ADVFSDB_PATH, "", "verify") == 1);
	FSCK("-p", 1, "The use of 6 users, groups and projects was corrected "
	    "in the quotas.\nCLEAN: repaired\n");
	CHECK(strstr(out, "files and folders") == NULL &&
	    strstr(out, "bitmap") == NULL);
	good(__LINE__);
	/* Limits and grace times are as they were, or ended */
	q = quota_of(B_USERS, 0, &p);
	CHECK(ADVFS_R64(q->files_until) == 1111U &&
	    ADVFS_R64(q->blks_until) == 2222U && q[1].files_until == 0);
	q = quota_of(B_USERS + 1U, person, &p);
	CHECK(ADVFS_R64(q->files) == 2U && ADVFS_R64(q->files_until) == 3333U &&
	    ADVFS_R64(q->files_soft) == 1U && ADVFS_R64(q->blks_hard) == 9U);
	q = quota_of(B_USERS + 2U, LAST_ID, &p);
	CHECK(q->files_until == 0 && ADVFS_R64(q->files_hard) == 9U);
	keep(mem, true);

	/* What quotas say that are off does not matter */
	spoil_quotas();
	IN_CELL(C_FSET, ADVFS5_CR_FILESET, advfs5_fileset_t, r->flags = 0);
	good(__LINE__);
	no_groups();
	no_projects();
	good(__LINE__);
	keep(mem, true);

	for (i = 0; i < sizeof(offs) / sizeof(offs[0]); i++) {
		offs[i].make();
		keep(bad, false);
		refused(__LINE__, "-p", 4, offs[i].text, bad);
		CHECK(strstr(out, "\"fsck_advfs -y\" repairs that") != NULL);
		snprintf(text, sizeof(text), "The quotas for %s of fileset 1 "
		    "were turned off, so their limits are not enforced.\n"
		    "Turn them on", offs[i].what);
		FSCK("-y", 1, text);
		good(__LINE__);
		s = find((advfs5_cell_t *)get(cells + 2U) + C_FSET,
		    ADVFS5_CR_FILESET);
		CHECK(ADVFS_R32(s->flags) == (ALL_QUOTAS & ~offs[i].flag));
		keep(mem, true);
	}

	/* The use follows what is repaired in the files */
	IN_CELL(C_ROOT, ADVFS5_CR_FILE, advfs5_file_t, r->blks = 0);
	FSCK("-y", 1, "1 errors in files and folders were repaired.\nCLEAN");
	/* The blocks of a quota are of nobody */
	IN_CELL(C_USERS, ADVFS5_CR_FILE, advfs5_file_t, r->blks = 0);
	FSCK("-y", 1, "1 errors in files and folders were repaired.\nCLEAN");
	keep(mem, true);

	/* A damaged block: nothing is said about its entries */
	spoil_quotas();
	CHECK(pwrite(fd, "x", 1, (off_t)((new + B_USERS) * bs + bs / 2U)) == 1);
	keep(bad, false);
	refused(__LINE__, "-y", 4, "NOT CLEAN: 5 errors", bad);
	CHECK(strstr(out, "no place") == NULL);
	keep(mem, true);

	IN_CELL(C_GROUPS, ADVFS5_CR_FILE, advfs5_file_t,
	    r->mode = ADVFS_W16((uint16_t)(ADVFS5_FT_DIR << ADVFS5_FT_SHIFT)));
	FSCK("-n", 4, "a quota that is not a regular file");
	keep(mem, true);

	/* A power cut at each write */
	for (k = 1; k < 200U; k++) {
		spoil_quotas();
		snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_WRITE=%u %s",
		    FAULT_PATH, k, FSCK_PATH);
		rc = run(cmd, "-p", "");
		CHECK(rc == 99 || rc == 1);
		CHECK(check() == ADVFS_E_OK && res.nerr == 0 &&
		    res.nfix == res.nuse && res.nfix <= 6U);
		if (rc == 1)
			break;
		CHECK(run(FSCK_PATH, "-p", "") <= 1);
		good(__LINE__);
		keep(mem, true);
	}
	CHECK(k > 5U && k < 200U);
	good(__LINE__);
	if (bs == 4096U) {
		spoil_quotas();
		mended = 6;
		CHECK(lost_writes(__LINE__, "-p", NULL, "", -1) > 4U);
		mended = 0;
		keep(mem, true);
	}
	free(mem);
	free(bad);
}

/* The epoch of the log, in *seq the number of its newest segment, and in *end
 * the page behind that */
static uint64_t
ring_numbers(uint64_t *seq, uint32_t *end)
{
	uint64_t epoch;
	advfs5_jrnl_t j;
	advfs5_dev_t v;

	CHECK(advfs5_vol_open(&v, path, false) == ADVFS_E_OK);
	CHECK(advfs5_jrnl_load(&j, &v, 1) == ADVFS_E_OK);
	CHECK(j.state == ADVFS5_LOG_OK);
	epoch = j.scan.anchor.epoch;
	*seq = j.scan.last.seq;
	*end = j.scan.last.pos + j.scan.last.pages;
	advfs5_jrnl_free(&j);
	advfs5_vol_close(&v);
	return epoch;
}

/* A good page at page pos of the ring with these numbers.  It is of this
 * filesystem, or of another one. */
static void
old_page(uint32_t pos, uint64_t epoch, uint64_t seq, bool ours)
{
	const uint64_t pages = (ADVFS_R64(hdr.log_blk_cnt) * bs -
	    2U * ADVFS_R32(hdr.align_size)) / ADVFS5_LOG_PGSZ;
	union {
		advfs5_logpg_t	 p;
		uint8_t		 b[ADVFS5_LOG_PGSZ];
	} pg;

	memset(&pg, 0, sizeof(pg));
	pg.p.magic = ADVFS_W32(ADVFS5_LOGPG_MAGIC);
	memcpy(pg.p.meta_uuid, hdr.meta_uuid, sizeof(pg.p.meta_uuid));
	pg.p.meta_uuid[3] ^= ours ? 0 : 1U;
	pg.p.epoch = ADVFS_W64(epoch);
	pg.p.seq = ADVFS_W64(seq);
	pg.p.index = ADVFS_W32(1);
	pg.p.pages = ADVFS_W32(2);
	pg.p.crc32c = ADVFS_W32(advfs5_crc32c_hole(&pg, sizeof(pg),
	    offsetof(advfs5_logpg_t, crc32c)));
	CHECK(pwrite(fd, &pg, sizeof(pg), ring() + (off_t)(pos % pages *
	    sizeof(pg))) == (ssize_t)sizeof(pg));
}

static void
lost_log(void)
{
	const size_t len = (size_t)(64U + NEW_BLKS + 1U) * bs;
	uint8_t *bad = calloc(1, len);
	advfs5_hdr_t h = hdr;
	uint8_t *p;
	advfs5_cell_t *c;
	advfs5_file_t *f;
	char cmd[1024];
	uint64_t far, top, epoch;
	uint32_t i, end;
	int rc;

	CHECK(bad != NULL);
	if (bad == NULL)
		return;
	/* It was clean: without anchors, or without its only segment */
	for (i = 0; i < 2U; i++) {
		log_tiny("hello");
		FSCK("-p", 0, "CLEAN\n");
		log_tiny("hello");
		if (i == 0)
			spoil_log(0);
		else
			CHECK(pwrite(fd, "damaged", 7, ring() + 100) == 7);
		keep(bad, false);
		refused(__LINE__, "-n", 4, "\"fsck_advfs -y\" makes a new log\n",
		    bad);
		CHECK(strstr(out, "Nothing in it can be replayed.") != NULL);
		refused(__LINE__, "-p", 4, "nothing was written; ", bad);
		CHECK(run(ADVFSDB_PATH, "", "verify") == 1);
		FSCK("-y", 1, "A new log was made.");
		CHECK(strstr(out, "CLEAN: repaired\n") != NULL);
		good(__LINE__);
		CHECK(run(ADVFSDB_PATH, "", "cat /tiny") == 0 &&
		    strcmp(out, "hello") == 0);
	}
	/* What was readable is replayed, and the rest repaired */
	log_tiny("HELLO");
	spoil_log(1);
	spoil_space(1U | 2U | 8U | 128U);
	keep(bad, false);
	refused(__LINE__, "-n", 4, "can be replayed.  Changes after them are "
	    "lost", bad);
	FSCK("-y", 1, "CLEAN: repaired\n");
	good(__LINE__);
	CHECK(memcmp(on_disk(), "HELLO", 5) == 0);
	/* A block that is newer than all that is left of the log */
	log_tiny("hello");
	new_seq();
	spoil_log(1);
	FSCK("-y", 1, "CLEAN: repaired\n");
	good(__LINE__);
	/* That can have newer contents, too, which are all that is left */
	log_tiny("hello");
	c = get(cells + 2U);
	memcpy((advfs5_part_t *)find(&c[C_TINY], ADVFS5_CR_DATA) + 1, "newer",
	    5);
	put_seq(cells + 2U, c, 2000);
	spoil_log(1);
	keep(bad, false);
	refused(__LINE__, "-n", 4, "1 blocks are newer on the disk, and stay",
	    bad);
	FSCK("-y", 1, "CLEAN: repaired\n");
	good(__LINE__);
	CHECK(memcmp(on_disk(), "newer", 5) == 0);
	/* That is no question if the block cannot be read any more */
	log_tiny("HELLO");
	spoil_log(1);
	snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_ERRNO=61 FAULT_PAGE=%u "
	    "%s", FAULT_PATH, (unsigned)((cells + 2U) * bs / 8192U), FSCK_PATH);
	/* There, the page has another block, too */
	if (bs != 4096U)
		expect(__LINE__, run(cmd, "-n", ""), 4, "-y\" makes a new "
		    "log\n");
	/* Another error says nothing about it */
	snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_ERRNO=5 FAULT_PAGE=%u "
	    "%s", FAULT_PATH, (unsigned)((cells + 2U) * bs / 8192U), FSCK_PATH);
	expect(__LINE__, run(cmd, "-y", ""), 8, "NOT KNOWN: ");
	FSCK("-y", 1, "CLEAN: repaired\n");
	good(__LINE__);
	CHECK(memcmp(on_disk(), "HELLO", 5) == 0);
	/* A new block can have been a part of a file, whose owner can write there
	 * what looks like a newer block.  The replay does not care. */
	for (i = 0; i < 4U; i++) {
		log_tiny(i % 2U != 0 ? "HELLO" : "hello");
		c = get(cells + 2U);
		if (i < 2U)
			c = init(ADVFS5_BLK_FOLDER, 1, F_LINK, REUSE, 0);
		put_seq(cells + 2U, c, 1ULL << (i < 2U ? 40 : 62));
		keep(bad, false);
		refused(__LINE__, "-n", 0, "\nCLEAN\n", bad);
		FSCK(i % 2U != 0 ? "-p" : "-y", 0, "the log was replayed.\n"
		    "CLEAN\n");
		good(__LINE__);
		CHECK(memcmp(on_disk(), i % 2U != 0 ? "HELLO" : "hello", 5) ==
		    0);
	}
	/* The same if the log is damaged */
	log_tiny("HELLO");
	put_seq(cells + 2U, init(ADVFS5_BLK_FOLDER, 1, F_LINK, REUSE, 0),
	    1ULL << 62);
	spoil_log(1);
	keep(bad, false);
	refused(__LINE__, "-n", 4, "1 blocks are newer on the disk, but belong "
	    "to something else", bad);
	FSCK("-y", 1, "CLEAN: repaired\n");
	good(__LINE__);
	CHECK(memcmp(on_disk(), "HELLO", 5) == 0);
	/* With a clean log no block can be newer.  Nothing is written then. */
	log_tiny("hello");
	FSCK("-p", 0, "CLEAN\n");
	c = get(cells + 2U);
	put_seq(cells + 2U, c, 2500);
	keep(bad, false);
	refused(__LINE__, "-y", 4, "but a block has a change from segment "
	    "2500", bad);
	spoil_log(1);
	FSCK("-y", 1, "CLEAN: repaired\n");
	/* Segments that have no room for a repair */
	log_tiny("hello");
	max_seg = 1;
	spoil_log(1);
	max_seg = 0;
	spoil_space(1U | 2U | 8U | 128U);
	FSCK("-y", 1, "CLEAN: repaired\n");
	good(__LINE__);
	/* Only one of the two blocks with the fixed cells got to its place */
	for (i = 0; i < 3U; i++) {
		log_tiny("HELLO");
		c = get(cells + 1U);
		f = find(&c[ADVFS5_FIXED_BITMAP], ADVFS5_CR_FILE);
		f->change = ADVFS_W64(77ULL + i);
		/* No segment can have the number of the last one */
		put_seq(i == 0 ? cells + 1U : ADVFS_R64(hdr.meta_copy), c,
		    i == 2U ? 1ULL << 40 : 3000U + 1000U * i);
		spoil_log(1);
		FSCK("-y", 1, i == 2U ? "1 blocks are newer on the disk, but "
		    "belong" : "CLEAN: repaired\n");
		good(__LINE__);
		c = get(cells + 1U);
		f = find(&c[ADVFS5_FIXED_BITMAP], ADVFS5_CR_FILE);
		CHECK((ADVFS_R64(f->change) == 77U + i) == (i < 2U));
	}
	/* Another error: nothing is written */
	log_tiny("hello");
	spoil_log(1);
	p = get(files);
	half(files);
	keep(bad, false);
	refused(__LINE__, "-y", 4, "nothing was written", bad);
	put(files, p);
	FSCK("-y", 1, "CLEAN: repaired\n");
	good(__LINE__);
	/* A mark for the log that is not known */
	log_tiny("hello");
	spoil_log(1);
	h.log_incompat = ADVFS_W64(1ULL << 40);
	put_hdrs(&h, true);
	keep(bad, false);
	refused(__LINE__, "-y", 8, "NOT KNOWN: ", bad);
	put_hdrs(&hdr, true);
	FSCK("-y", 1, "CLEAN: repaired\n");
	/* The header is lost, too */
	log_tiny("hello");
	spoil_log(1);
	spoil(ADVFS5_HDR_POS);
	FSCK("-y", 1, "The header was written again from a copy.\nA new log");
	good(__LINE__);

	/* A page that cannot be read.  It stays like that, as with a drive that
	 * has to be replaced, and the volume is still refused. */
	log_tiny("hello");
	snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_ERRNO=61 FAULT_PAGE=%u "
	    "%s", FAULT_PATH, (unsigned)(ring() / 8192), FSCK_PATH);
	expect(__LINE__, run(cmd, "-n", ""), 4, ") cannot be read\n");
	expect(__LINE__, run(cmd, "-y", ""), 8, "writing the repairs failed");
	CHECK(check() == ADVFS_E_OK && res.nerr > 0);
	FSCK("-y", 1, "CLEAN: repaired\n");
	good(__LINE__);
	/* That says nothing about the log */
	snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_ERRNO=5 FAULT_PAGE=%u "
	    "%s", FAULT_PATH, (unsigned)(ring() / 8192), FSCK_PATH);
	expect(__LINE__, run(cmd, "-y", ""), 8, "NOT KNOWN: ");
	good(__LINE__);

	/* A power cut at each write */
	for (i = 1; bs == 4096U && i < 60U; i++) {
		log_tiny("HELLO");
		spoil_log(i % 3U);
		if (i % 2U != 0)
			newer_tiny(log_top + 1U);
		spoil_space(1U | 2U | 8U | 16U | 64U | 128U);
		snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_WRITE=%u %s",
		    FAULT_PATH, i, FSCK_PATH);
		rc = run(cmd, "-y", "");
		CHECK(rc == 99 || rc == 1);
		/* One new anchor is enough */
		if (rc == 99 && run(FSCK_PATH, "-n", "") != 0)
			FSCK("-n", 4, "makes a new log\n");
		CHECK(run(FSCK_PATH, "-y", "") <= 1);
		good(__LINE__);
		CHECK(i % 2U == 0 || memcmp(on_disk(), "newer", 5) == 0);
		if (rc == 1)
			break;
	}
	CHECK(bs != 4096U || (i > 10U && i < 60U));
	log_gone = true;
	for (i = 0; i < 4U; i++) {
		log_tiny("hello");
		FSCK("-p", 0, "CLEAN\n");
		log_tiny(i == 0 ? "hello" : "HELLO");
		spoil_log(i % 3U);
		spoil_space(1U | 2U | 8U | 16U | (i < 3U ? 128U : 0));
		/* The copy of the fixed cells, and not they themselves */
		if (i == 3U)
			half(ADVFS_R64(hdr.meta_copy));
		CHECK(lost_writes(__LINE__, "-y", i % 3U == 0 ? "hello" : "HELLO",
		    "", -1) > 4U);
	}
	/* Only a later segment proves that one is missing.  Until there is a new
	 * anchor, nothing may destroy it: else a mount would take the old log
	 * for a good one, and replay it over the repairs. */
	for (i = 0; i < 4U; i++) {
		log_tiny("hello");
		FSCK("-p", 0, "CLEAN\n");
		log_tiny("HELLO");
		lose_segment(1U + i % 2U);
		if (i >= 2U)
			newer_tiny(log_top - 1U);
		spoil_space(1U | 2U | 8U | 16U | 128U);
		CHECK(lost_writes(__LINE__, "-y", i < 2U ? "HELLO" : "newer",
		    "", -1) > 4U);
	}
	log_gone = false;
	/* The right kind of block, but no segment can have that number.  The
	 * last one that can is kept. */
	far = 2U * (ADVFS_R64(hdr.log_blk_cnt) * bs - 2U *
	    ADVFS_R32(hdr.align_size)) / ADVFS5_LOG_PGSZ;
	for (i = 0; i < 4U; i++) {
		log_tiny("HELLO");
		spoil_log(1);
		newer_tiny(i == 0 ? 1ULL << 40 : i == 1U ? (1ULL << 62) - 1U :
		    log_top + far + 3U - i);
		keep(bad, false);
		refused(__LINE__, "-n", 4, i < 3U ? "1 blocks are newer on the "
		    "disk, but belong" : "1 blocks are newer on the disk, and "
		    "stay", bad);
		FSCK("-y", 1, "CLEAN: repaired\n");
		good(__LINE__);
		CHECK(memcmp(on_disk(), i < 3U ? "HELLO" : "newer", 5) == 0);
	}
	/* Without an anchor nothing is replayed, and nothing is replaced.  The
	 * numbers of the new log go on behind that of the block. */
	log_tiny("HELLO");
	spoil_log(0);
	newer_tiny(1ULL << 41);
	FSCK("-y", 1, "CLEAN: repaired\n");
	CHECK(strstr(out, "on the disk") == NULL);
	good(__LINE__);
	CHECK(memcmp(on_disk(), "newer", 5) == 0);
	/* So the limit has moved, too */
	log_tiny("HELLO");
	spoil_log(1);
	CHECK(log_top > 1ULL << 41);
	newer_tiny(log_top + 1U);
	FSCK("-y", 1, "1 blocks are newer on the disk, and stay");
	good(__LINE__);
	CHECK(memcmp(on_disk(), "newer", 5) == 0);
	log_tiny("hello");
	FSCK("-p", 0, "CLEAN\n");
	/* Old pages, anywhere on the ring.  What the new log writes later comes
	 * to them, so all of its numbers are higher.  A page of another
	 * filesystem does not count. */
	for (i = 0; i < 4U; i++) {
		log_tiny("HELLO");
		epoch = ring_numbers(&top, &end) + 1000U;
		/* Not in the next segment, which could be a part of the log */
		old_page(end + (i % 2U != 0 ? 300U : 70U), epoch, top + 5000U,
		    true);
		old_page(end + 80U, epoch + 100000U, top + 100000U, false);
		spoil_log(i / 2U);
		FSCK("-y", 1, "A new log was made.");
		good(__LINE__);
		CHECK(ring_numbers(&far, &end) == epoch + 1U && far > top + 5000U &&
		    far < top + 100000U);
		CHECK(memcmp(on_disk(), i < 2U ? "hello" : "HELLO", 5) == 0);
		log_tiny("hello");
		FSCK("-p", 0, "CLEAN\n");
	}
	free(bad);
}

/* Is a volume with leaks right, but for them? */
static bool
only_leaks(void)
{
	return check() == ADVFS_E_OK && res.nerr == 0;
}

/* Many leaks, which take many commits and more than one level of sums */
static void
many_leaks(uint32_t kib, uint64_t size, uint32_t step, bool cut)
{
	char args[64], cmd[1024], text[128];
	uint32_t k, n;
	int rc;

	resize(size);
	snprintf(args, sizeof(args), "-x v5 -b %uk -l %um", kib,
	    kib == 64U ? 32U : kib == 16U ? 8U : 2U);
	MKFS(args, 0, "EXPERIMENTAL");
	places();
	n = leak_areas(step, UINT32_MAX);
	CHECK(only_leaks() && res.nleak == n && res.nold > 0);
	FSCK("-n", 0, "[OLD]");
	snprintf(text, sizeof(text), "Freed %u areas that nothing used.\n"
	    "The sums of the free space were corrected.\nCLEAN: repaired\n",
	    n);
	FSCK("-p", 1, text);
	good(__LINE__);
	FSCK("-p", 0, "CLEAN\n");
	CHECK(run(REPLAY_PATH, "", "verify") == 0);

	/* The first block of level 1 is behind those of level 0 */
	k = (uint32_t)((size / bs + advfs5_group_blks(bs) - 1U) /
	    advfs5_group_blks(bs));
	k = (k + advfs5_per_blk(bs, sizeof(advfs5_area_t)) - 1U) /
	    advfs5_per_blk(bs, sizeof(advfs5_area_t));
	if (k > 1U) {
		half(summary + 1U + k);
		half(summary + k);
		FSCK("-n", 4, "NOT CLEAN: 2 errors, 0 leaks");
		FSCK("-p", 1, "The bitmap or its summary was repaired.\n");
		good(__LINE__);
	}

	/* A commit of each size */
	for (k = 1; cut && k < 70U; k++) {
		CHECK(leak_areas(1, k) == k);
		FSCK("-p", 1, "CLEAN: repaired\n");
	}

	/* A power cut at each write */
	for (k = 1; cut && k < 100U; k++) {
		CHECK(leak_areas(step, n) == n);
		snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_WRITE=%u %s",
		    FAULT_PATH, k, FSCK_PATH);
		rc = run(cmd, "-p", "");
		if (rc == 1)
			break;
		CHECK(rc == 99);
		CHECK(only_leaks() && res.nleak <= n);
		rc = run(FSCK_PATH, "-p", "");
		CHECK(rc == 1 || rc == 0);
		good(__LINE__);
	}
	CHECK(!cut || k == 36U);
}

/* ------------------------------------------------------------------ */
/* Volumes                                                            */
/* ------------------------------------------------------------------ */

static void
volume(uint32_t kib, uint64_t size)
{
	char args[128];

	resize(size);
	snprintf(args, sizeof(args), "-x v5 -b %uk%s", kib,
	    size > 8U * 1024U * MIB ? " -S" : "");
	MKFS(args, 0, "EXPERIMENTAL");
	places();
	CHECK(bs == kib * 1024U && nblk == size / bs);
	good(__LINE__);
	CHECK(res.nfolder == 1 && res.nfile == 0 && res.nblk == nblk);
	CHECK(!res.replay && !res.missing && !res.newer);
}

/* Damage that is only in the header */
static void
headers(void)
{
	advfs5_hdr_t h = hdr;
	char cmd[1024];

	h.incompat = ADVFS_W64(1ULL << 40);
	put_hdrs(&h, true);
	CHECK(check() == ADVFS_E_OK && res.nerr > 0 && res.newer);
	CHECK(strstr(out, "features that are not known") != NULL);
	h = hdr;
	h.blk_cnt = ADVFS_W64(1ULL << 30);
	put_hdrs(&h, true);
	CHECK(check() == ADVFS_E_OK && res.nerr > 0);
	CHECK(strstr(out, "larger than its device") != NULL);
	/* A bit for each of these blocks takes too much memory */
	h.blk_cnt = ADVFS_W64((1ULL << 63) / bs - 1U);
	put_hdrs(&h, true);
	snprintf(cmd, sizeof(cmd), "ulimit -v 400000; %s", FSCK_PATH);
	expect(__LINE__, run(cmd, "-n", ""), 4, "nothing else can be checked "
	    "with that size\n");
	CHECK(strstr(out, "larger than its device") != NULL);
	expect(__LINE__, run(cmd, "-y", ""), 4, "nothing was written");

	/* A copy with the same generation, but not the same */
	h = hdr;
	h.hash_seed[3] ^= 1;
	put_hdrs(&h, true);
	put_hdrs(&hdr, false);
	CHECK(run(ADVFSDB_PATH, "", "header") == 1 &&
	    strstr(out, "generation 1, contradicts the one") != NULL);
	put_hdrs(&hdr, true);
	CHECK(run(ADVFSDB_PATH, "", "header") == 0);
	good(__LINE__);
}

/* The program and the check have headers and helpers in common, so these are
 * written down and not computed.  The volumes have 128 MiB. */
static void
numbers(void)
{
	static const struct {
		uint32_t kib;
		uint64_t cells, filesets, files, root, summary, bitmap;
		uint64_t log, meta_copy;
	} want[] = {
		{ 4, 64, 67, 69, 71, 72, 74, 80, 32751 },
		{ 16, 16, 19, 21, 23, 24, 26, 28, 8187 },
		{ 64, 4, 7, 9, 11, 12, 14, 15, 2046 },
	};
	static const uint8_t none[16];
	/* Magic number, file and position of the first blocks, in the order
	 * from above */
	static const struct {
		char	 magic[5];
		uint64_t fileset, file, pos;
	} blk[] = {
		{ "AV5M", 0, 256, 0 }, { "AV5C", 0, 256, 1 },
		{ "AV5C", 0, 256, 2 },
		{ "AV5M", 0, 260, 0 }, { "AV5F", 0, 260, 1 },
		{ "AV5M", 0, 4294967297ULL, 0 },
		{ "AV5F", 0, 4294967297ULL, 1 },
		{ "AV5D", 1, 2, 0 },
		{ "AV5S", 0, 258, 0 }, { "AV5S", 0, 258, 4294967296ULL },
		{ "AV5B", 0, 257, 0 },
	};
	uint8_t seed[16];
	const advfs5_blk_t *b;
	uint32_t i, k;

	for (i = 0; i < 3U; i++) {
		volume(want[i].kib, 128U * MIB);
		CHECK(cells == want[i].cells && files == want[i].files);
		CHECK(filesets == want[i].filesets && root == want[i].root);
		CHECK(summary == want[i].summary && bitmap == want[i].bitmap);
		CHECK(ADVFS_R64(hdr.meta_blk) == want[i].cells + 1U);
		CHECK(ADVFS_R64(hdr.meta_copy) == want[i].meta_copy);
		CHECK(ADVFS_R64(hdr.log_blk) == want[i].log);
		CHECK(ADVFS_R64(hdr.log_blk_cnt) == 512U);
		CHECK(ADVFS_R64(hdr.far_pos) == 134152192U);
		CHECK(ADVFS_R64(hdr.dev_size) == 134217728U);
		CHECK(ADVFS_R32(hdr.align_size) == 4096U);
		CHECK(hdr.incompat == 0 && hdr.ro_compat == 0 &&
		    hdr.log_incompat == 0 && hdr.flags == 0);
		CHECK(memcmp(hdr.hash_seed, none, 16) != 0 &&
		    memcmp(hdr.meta_uuid, none, 16) != 0);
		CHECK(i == 0 || memcmp(hdr.hash_seed, seed, 16) != 0);
		memcpy(seed, hdr.hash_seed, sizeof(seed));
		for (k = 0; k < sizeof(blk) / sizeof(blk[0]); k++) {
			b = (const advfs5_blk_t *)get(cells + k) - 1;
			CHECK(memcmp(&b->magic, blk[k].magic, 4) == 0);
			CHECK(ADVFS_R64(b->fileset) == blk[k].fileset);
			CHECK(ADVFS_R64(b->file) == blk[k].file);
			CHECK(ADVFS_R64(b->pos) == blk[k].pos);
			CHECK(b->seq == 0);
		}
	}
	/* The log of a larger one */
	volume(4, 8192U * MIB - 1U);
	CHECK(ADVFS_R64(hdr.log_blk_cnt) == 63U * 256U + 240U);
	volume(4, 8192U * MIB);
	CHECK(ADVFS_R64(hdr.log_blk_cnt) == 64U * 256U);
	volume(4, 200U * 1024U * MIB);
	CHECK(ADVFS_R64(hdr.log_blk_cnt) == 100U * 256U);
	volume(4, 6U * (MIB << 20));
	CHECK(ADVFS_R64(hdr.log_blk_cnt) == 256U * 256U);
}

/* No header and no copy of it is left when the discard starts, and they are
 * cleared again after it, as the drive can still have the old contents */
static void
discards(void)
{
	char name[] = "/tmp/test_mkfs5.XXXXXX", cmd[1024];
	const int f = mkstemp(name);
	/* The last one is where the metadata of version 4 starts */
	uint64_t pos[4] = { ADVFS5_HDR_POS, ADVFS5_HDR_NEAR_POS, 0, 262144 };
	uint64_t range[2] = { 0 };
	uint32_t i, k, n, done = 0, before[4] = { 0 }, after[4] = { 0 };
	bool safe = false, zero;

	CHECK(f >= 0);
	resize(64U * MIB);
	MKFS("-x v5 -b 16k -s 40m", 0, "");
	places();
	pos[2] = ADVFS_R64(hdr.far_pos);
	resize_only(64U * MIB);
	snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_BLK=1 FAULT_TRACE=%s "
	    "%s", FAULT_PATH, name, MKFS_PATH);
	CHECK(run(cmd, "-F -x v5", "") == 0);
	n = load_trace(name);
	for (i = 0; i < n; i++) {
		if (wr[i].off == -2) {
			memcpy(range, wr[i].data, sizeof(range));
			CHECK(range[0] == 0 && range[1] == 64U * MIB);
			CHECK(safe);
			done++;
		}
		safe = wr[i].off == -1;
		zero = wr[i].len > 0;
		for (k = 0; zero && k < (uint64_t)wr[i].len; k++)
			zero = wr[i].data[k] == 0;
		for (k = 0; k < 4U && zero; k++)
			if (wr[i].off == (int64_t)pos[k])
				(done > 0 ? after : before)[k]++;
		CHECK(done > 0 || zero || safe);
		free(wr[i].data);
		free(wr[i].old);
	}
	CHECK(done == 1);
	for (k = 0; k < 4U; k++)
		CHECK(before[k] == 1 && after[k] > 0);
	(void)close(f);
	(void)unlink(name);
}

/* What is on a disk before stays there, where nothing is written */
static void
old_disk(void)
{
	static const uint64_t v4_meta = 262144;
	static uint8_t old[MIB], now[MIB];
	uint8_t magic[4], none[4] = { 0 };
	uint64_t far_pos;
	char cmd[1024];
	uint32_t k;
	int rc;

	/* The far copy of a smaller volume */
	resize(64U * MIB);
	MKFS("-x v5 -b 16k -s 40m", 0, "");
	places();
	far_pos = ADVFS_R64(hdr.far_pos);
	resize_only(64U * MIB);
	snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_BLK=1 %s", FAULT_PATH,
	    MKFS_PATH);
	CHECK(run(cmd, "-F -x v5", "") == 0);
	places();
	good(__LINE__);
	CHECK(bs == 4096U && nblk == 64U * 256U);
	CHECK(pread(fd, magic, 4, (off_t)far_pos) == 4 &&
	    memcmp(magic, none, 4) == 0);

	discards();

	/* As long as the old metadata of version 4 is there, all behind it is
	 * as it was, and later nobody can take it for version 4 */
	for (k = 30; k < 92U; k += k == 40U ? 22U : 1U) {
		resize(64U * MIB);
		MKFS("", 0, "");
		CHECK(pread(fd, old, MIB, (off_t)v4_meta) == (ssize_t)MIB);
		snprintf(cmd, sizeof(cmd), "LD_PRELOAD=%s FAULT_BLK=1 "
		    "FAULT_WRITE=%u %s", FAULT_PATH, k, MKFS_PATH);
		rc = run(cmd, "-F -x v5", "");
		CHECK(rc == 99);
		CHECK(pread(fd, now, MIB, (off_t)v4_meta) == (ssize_t)MIB);
		CHECK(memcmp(old, now, 8192) != 0 ? k > 33U :
		    k <= 33U && memcmp(old, now, MIB) == 0);
	}
}

/* ------------------------------------------------------------------ */
/* Two volumes                                                        */
/* ------------------------------------------------------------------ */

/* Give block blk of a new volume to file n of the metadata of volume 2 */
static void
to_vol2(uint64_t blk, uint32_t n, const uint8_t uuid[16])
{
	uint8_t *p = get(blk);
	advfs5_blk_t *b = (advfs5_blk_t *)(void *)p - 1;

	memcpy(b->meta_uuid, uuid, 16);
	b->file = ADVFS_W64(ADVFS5_FIXED_FILE(2, n));
	put(blk, p);
}

/* No program can add a volume yet, so make one from what mkfs writes.  Only
 * its metadata stays. */
static void
make_vol2(const advfs5_hdr_t *one)
{
	static const uint8_t none[sizeof(advfs5_cell_t)];
	const uint32_t per = advfs5_cells_per_blk(bs);
	const uint64_t log = ADVFS_R64(hdr.log_blk);
	const uint64_t log_cnt = ADVFS_R64(hdr.log_blk_cnt);
	advfs5_extent_t *e;
	advfs5_volume_t *r;
	advfs5_cell_t *c;
	uint32_t i, k;

	vol = 2;
	for (i = 0; i < 3U; i++)
		to_vol2(cells + i, ADVFS5_FIXED_CELLS, one->meta_uuid);
	to_vol2(summary, ADVFS5_FIXED_SUMMARY, one->meta_uuid);
	to_vol2(summary + 1U, ADVFS5_FIXED_SUMMARY, one->meta_uuid);
	to_vol2(bitmap, ADVFS5_FIXED_BITMAP, one->meta_uuid);
	c = get(cells + 2U);
	for (i = 0; i < per; i++)
		memcpy(&c[i], none, sizeof(none));
	put(cells + 2U, c);

	c = get(cells + 1U);
	for (i = 0; i < ADVFS5_FIXED_COUNT; i++) {
		if (i == ADVFS5_FIXED_WORK || i > ADVFS5_FIXED_VOLUME ||
		    i == ADVFS5_FIXED_FILESETS) {
			memcpy(&c[i], none, sizeof(none));
			continue;
		}
		c[i].file = ADVFS_W64(ADVFS5_FIXED_FILE(2, i));
		if (i == ADVFS5_FIXED_VOLUME)
			continue;
		e = find(&c[i], ADVFS5_CR_EXTENTS);
		for (k = 0; k < 4U && (void *)&e[k] < (void *)(c[i].recs +
		    ADVFS_R16(c[i].used)); k++) {
			if ((ADVFS_R64(e[k].at) & ADVFS5_EXT_HOLE) == 0 &&
			    ADVFS_R64(e[k].at) >> 52 == 1U)
				e[k].at = ADVFS_W64(ADVFS_R64(e[k].at) +
				    (1ULL << 52));
		}
	}
	r = find(&c[ADVFS5_FIXED_VOLUME], ADVFS5_CR_VOLUME);
	r->vd_index = ADVFS_W16(2);
	r->member = ADVFS_W64(2ULL);
	put_fixed(c);

	set_bits(filesets, 5, false, 0);	/* with the root folder */
	set_bits(log, (uint32_t)log_cnt, false, 0);
	memcpy(hdr.meta_uuid, one->meta_uuid, 16);
	memcpy(hdr.uuid, one->uuid, 16);
	memcpy(hdr.hash_seed, one->hash_seed, 16);
	hdr.vd_index = ADVFS_W16(2);
	hdr.member = ADVFS_W64(2ULL);
	hdr.log_blk = hdr.log_blk_cnt = 0;
	put_hdrs(&hdr, true);
	hdr.pos = ADVFS_W64((uint64_t)ADVFS5_HDR_POS);
	advfs5_hdr_seal(&hdr);
}

/* An image of each of the volumes at path and two, and of only one of them */
static void
dump_two(const char *two)
{
	char img[2][64], args[80], cmd[256];
	const char *opt;
	uint32_t i;

	snprintf(img[0], sizeof(img[0]), "%s.one", path);
	snprintf(img[1], sizeof(img[1]), "%s.two", path);
	snprintf(args, sizeof(args), "-V %s", two);
	for (i = 0; i < 2U; i++) {
		opt = i == 0 ? "-n" : "";
		snprintf(cmd, sizeof(cmd), "metadump %s %s %s", opt, img[0],
		    img[1]);
		expect(__LINE__, run(ADVFSDB_PATH, args, cmd), 0,
		    ".two: volume 2, ");
		/* The second one is there already, so there is none */
		CHECK(unlink(img[0]) == 0);
		expect(__LINE__, run(ADVFSDB_PATH, args, cmd), 1,
		    ".two: File exists");
		CHECK(access(img[0], F_OK) != 0);
		CHECK(unlink(img[1]) == 0);

		CHECK(run(ADVFSDB_PATH, args, cmd) == 0);
		snprintf(cmd, sizeof(cmd), "%s -n %s %s", FSCK_PATH, img[1],
		    img[0]);
		expect(__LINE__, sh(cmd), 0, "blocks in use\nCLEAN\n");
		CHECK(unlink(img[0]) == 0 && unlink(img[1]) == 0);

		snprintf(cmd, sizeof(cmd), "metadump %s %s", opt, img[0]);
		expect(__LINE__, run(ADVFSDB_PATH, "", cmd), 1,
		    "A volume of the filesystem is missing.");
		CHECK(unlink(img[0]) == 0);
	}
}

/* Volume 1 goes to path, and volume 2 to two, whose header is in hdr then */
static void
make_two(const char *two, uint32_t kib, uint64_t size, advfs5_hdr_t *one)
{
	char args[256];

	vol = 1;
	volume(kib, size);
	*one = hdr;
	in_table();
	snprintf(args, sizeof(args), "cp --sparse=always %s %s", path, two);
	CHECK(system(args) == 0);
	/* The second one is made at path as well, and then they change */
	volume(kib, size);
	make_vol2(one);
	snprintf(args, sizeof(args), "t=$(mktemp) && cp --sparse=always %s $t "
	    "&& cp --sparse=always %s %s && cp --sparse=always $t %s && "
	    "rm $t", path, two, path, two);
	CHECK(system(args) == 0);
}

/* The entry of volume 2 in the table, on volume 1, whose descriptor is fd1.
 * Without a state it goes out of the table. */
static void
set_vol2(int fd1, const advfs5_hdr_t *one, uint32_t state, uint64_t member)
{
	const advfs5_hdr_t hdr2 = hdr;
	const int fd2 = fd;
	const uint16_t n = state == 0 ? 1 : 2;

	hdr = *one;
	fd = fd1;
	vol = 1;
	IN_FIXED(ADVFS5_FIXED_FS, ADVFS5_CR_VOLS, advfs5_vols_t, {
	    advfs5_vol_t *v = (void *)(r + 1);
	    advfs5_cellrec_t *h = (advfs5_cellrec_t *)(void *)r - 1;
	    const uint32_t len = sizeof(*h) + sizeof(*r) + n * sizeof(*v);
	    c_[ADVFS5_FIXED_FS].used = ADVFS_W16((uint16_t)(ADVFS_R16(
	    c_[ADVFS5_FIXED_FS].used) + len - ADVFS_R16(h->len)));
	    h->len = ADVFS_W16((uint16_t)len);
	    r->count = ADVFS_W16(n);
	    memset(&v[1], 0, sizeof(v[1]));
	    if (n == 2) {
		v[1].vd_index = ADVFS_W16(2);
		v[1].state = ADVFS_W16((uint16_t)state);
		v[1].blk_cnt = v[0].blk_cnt;
		v[1].member = ADVFS_W64(member);
	    } });
	IN_FIXED(ADVFS5_FIXED_FS, ADVFS5_CR_FS, advfs5_fs_t,
	    { r->nr_vols = ADVFS_W16(n);
	    r->next_member = ADVFS_W64(member + 1U); });
	hdr = hdr2;
	fd = fd2;
	vol = 2;
}

#define MORE_CELLS	15U	/* blocks */

/* The free cells in block pos of a cell file go to F_TINY.  Each of them has an
 * attribute, and leads to the one before it. */
static void
fill_cells(advfs5_cell_t *c, uint64_t pos, uint64_t *next, uint32_t *place)
{
	advfs5_cell_t *p;
	uint32_t i;
	uint8_t *value;

	for (i = 0; i < advfs5_cells_per_blk(bs); i++) {
		p = &c[i];
		if (p->kind != ADVFS5_CELL_FREE)
			continue;
		memset(p, 0, sizeof(*p));
		p->kind = ADVFS5_CELL_MORE;
		p->fileset = ADVFS_W64(1ULL);
		p->file = ADVFS_W64((uint64_t)F_TINY);
		p->reuse = ADVFS_W32(REUSE);
		p->next = ADVFS_W64(*next);
		p->place = ADVFS_W16((uint16_t)*place);
		value = attr(p, "x", 1, 1, 0);
		value[0] = 'x';
		snprintf((char *)value - 8, 5, "%04u", *place);
		*next = advfs5_cell_addr(vol, pos, i);
		--*place;
	}
}

/*
 * All cells of both volumes are in use.  Volume 1 has one free block, but its
 * list of blocks with cells is full, so another one needs a tree, too.  The new
 * folder has to go to volume 2, and nothing of the try on volume 1 may stay.
 */
static void
part_space(const char *two, int fd1, int fd2, const advfs5_hdr_t *one)
{
	const advfs5_hdr_t hdr2 = hdr;
	const uint32_t per = advfs5_cells_per_blk(bs);
	const uint64_t at = 1200;	/* for more blocks with cells */
	/* no_space() leaves one cell in block 2 of volume 1 free */
	uint32_t i, k, place = per + 1U + MORE_CELLS * per;
	uint64_t first, next = 0;
	advfs5_extent_t *x;
	advfs5_cell_t *c;
	advfs5_file_t *f;
	uint8_t *p;

	/* Volume 2, whose second block has no cell in use */
	fd = fd2;
	c = get(cells + 2U);
	fill_cells(c, 2, &next, &place);
	put(cells + 2U, c);
	p = get(cells);
	p[0] |= 4;
	put(cells, p);

	hdr = *one;
	fd = fd1;
	vol = 1;
	make_files();
	for (i = 0; i < MORE_CELLS; i++) {
		c = init(ADVFS5_BLK_CELLS, 0, ADVFS5_FIXED_FILE(1,
		    ADVFS5_FIXED_CELLS), 0, 3U + i);
		fill_cells(c, 3U + i, &next, &place);
		/* Each block is before the last one, so no two are one piece */
		put(at + MORE_CELLS - 1U - i, c);
	}
	set_bits(at, MORE_CELLS, true, 0);
	c = get(cells + 1U);
	f = find(&c[ADVFS5_FIXED_CELLS], ADVFS5_CR_FILE);
	f->size = ADVFS_W64((uint64_t)(3U + MORE_CELLS) * bs);
	f->blks = ADVFS_W64((uint64_t)(3U + MORE_CELLS));
	f->extents = ADVFS_W64((uint64_t)(1U + MORE_CELLS));
	x = find(&c[ADVFS5_FIXED_CELLS], ADVFS5_CR_EXTENTS);
	i = (uint32_t)((uint8_t *)x - 8 - c[ADVFS5_FIXED_CELLS].recs);
	CHECK(ADVFS_R16(c[ADVFS5_FIXED_CELLS].used) == i + 8U + 2U *
	    sizeof(*x));
	first = x[0].at;
	c[ADVFS5_FIXED_CELLS].used = ADVFS_W16((uint16_t)i);
	x = rec(&c[ADVFS5_FIXED_CELLS], ADVFS5_CR_EXTENTS,
	    (2U + MORE_CELLS) * sizeof(*x));
	x[0].at = first;
	for (k = 0; k <= MORE_CELLS; k++) {
		x[k + 1U].off = ADVFS_W64((uint64_t)(3U + k));
		if (k < MORE_CELLS)
			x[k + 1U].at = ADVFS_W64(advfs5_addr(1, at +
			    MORE_CELLS - 1U - k));
	}
	put_fixed(c);
	set_bits(at + MORE_CELLS, 1, true, 0);
	no_space();
	set_bits(at + MORE_CELLS, 1, false, 0);
	c = get(cells + 2U);
	fill_cells(c, 2, &next, &place);
	CHECK(place == 0);
	c[C_TINY].next = ADVFS_W64(next);
	put(cells + 2U, c);
	p = get(cells);
	for (i = 2; i < 3U + MORE_CELLS; i++)
		p[i / 8U] |= (uint8_t)(1U << i % 8U);
	put(cells, p);
	expect(__LINE__, run(FSCK_PATH, "-n", two), 0,
	    "blocks in use\nCLEAN\n");

	no_name();
	/* It would only have to move again */
	for (i = 0; i < 2U; i++) {
		hdr = hdr2;
		fd = fd2;
		vol = 2;
		set_vol2(fd1, one, i == 0 ? ADVFS5_VOL_REMOVING :
		    ADVFS5_VOL_IN_USE, 2);
		hdr = *one;
		fd = fd1;
		vol = 1;
		if (i == 0)
			expect(__LINE__, run(FSCK_PATH, "-y", two), 4,
			    "there is no space for the names");
	}
	expect(__LINE__, run(FSCK_PATH, "-y", two), 1, "in the folder for lost "
	    "files now\n");
	expect(__LINE__, run(FSCK_PATH, "-n", two), 0,
	    "blocks in use\nCLEAN\n");
	hdr = hdr2;
	fd = fd2;
	vol = 2;
}

/* What is left when adding or removing volume 2 was interrupted.  fd is the one
 * of volume 2, and fd1 that of volume 1. */
static void
interrupted(const char *two, int fd1, const advfs5_hdr_t *one)
{
	const char *const opt[] = { "-n", "-p", "-y" };
	const uint64_t pos[] = { ADVFS_R64(hdr.far_pos), ADVFS5_HDR_NEAR_POS };
	static const uint8_t zero[4096];
	const advfs5_hdr_t h = hdr;
	const int fd2 = fd;
	char args[256], was[1024];
	uint32_t i, k;

	/* It is still a volume, and nothing is wrong */
	set_vol2(fd1, one, ADVFS5_VOL_REMOVING, 2);
	snprintf(args, sizeof(args), "cksum < %s; cksum < %s", path, two);
	CHECK(sh(args) == 0);
	snprintf(was, sizeof(was), "%.1000s", out);
	for (i = 0; i < 3U; i++) {
		expect(__LINE__, run(FSCK_PATH, opt[i], two), 0,
		    "blocks in use\nCLEAN\n");
		CHECK(strstr(out, "Volume 2 is being removed") != NULL);
		expect(__LINE__, run(FSCK_PATH, opt[i], ""), 8, "INCOMPLETE");
	}
	CHECK(sh(args) == 0 && strcmp(was, out) == 0);

	/* It has nothing yet, and is not looked at */
	set_vol2(fd1, one, ADVFS5_VOL_ADDING, 2);
	spoil(ADVFS5_HDR_NEAR_POS);
	CHECK(sh(args) == 0);
	snprintf(was, sizeof(was), "%.1000s", out);
	for (i = 0; i < 3U; i++) {
		expect(__LINE__, run(FSCK_PATH, opt[i], two), 0,
		    "blocks in use\nCLEAN\n");
		CHECK(strstr(out, "it was being added") != NULL &&
		    strstr(out, "[OLD]") == NULL);
		expect(__LINE__, run(FSCK_PATH, opt[i], ""), 0,
		    "Volume 2 was being added");
	}
	snprintf(args, sizeof(args), "%s -V %s %s verify 2>&1", ADVFSDB_PATH,
	    two, path);
	expect(__LINE__, sh(args), 0, "verify: OK");
	snprintf(args, sizeof(args), "cksum < %s; cksum < %s", path, two);
	CHECK(sh(args) == 0 && strcmp(was, out) == 0);

	/* The number has another volume now: this one was removed before */
	set_vol2(fd1, one, ADVFS5_VOL_IN_USE, 7);
	CHECK(sh(args) == 0);
	snprintf(was, sizeof(was), "%.1000s", out);
	for (i = 0; i < 3U; i++) {
		expect(__LINE__, run(FSCK_PATH, opt[i], two), 8,
		    "volume 2 is missing: member 7");
		CHECK(strstr(out, "it does not belong to the filesystem any "
		    "more") != NULL);
	}
	/* In any order */
	snprintf(args, sizeof(args), "%s -n %s %s 2>&1", FSCK_PATH, two, path);
	CHECK(sh(args) == 8 && strstr(out, "volume 2 is missing") != NULL);
	snprintf(args, sizeof(args), "cksum < %s; cksum < %s", path, two);
	CHECK(sh(args) == 0 && strcmp(was, out) == 0);

	/* The table does not have it, but the power was cut before its headers
	 * were deleted, or in between.  Nothing gives them back. */
	set_vol2(fd1, one, 0, 2);
	for (k = 0; k < 3U; k++) {
		CHECK(sh(args) == 0);
		snprintf(was, sizeof(was), "%.1000s", out);
		for (i = 0; i < 3U; i++) {
			expect(__LINE__, run(FSCK_PATH, opt[i], two), 0,
			    "blocks in use\nCLEAN\n");
			CHECK(strstr(out, "it does not belong to the "
			    "filesystem any more") != NULL);
		}
		CHECK(sh(args) == 0 && strcmp(was, out) == 0);
		if (k < 2U)
			CHECK(pwrite(fd, zero, sizeof(zero), (off_t)pos[k]) ==
			    (ssize_t)sizeof(zero));
	}

	/* If the end of the log is lost, it can have had the entry */
	fd = fd1;
	hdr = *one;
	spoil_log(0);
	CHECK(sh(args) == 0);
	snprintf(was, sizeof(was), "%.1000s", out);
	expect(__LINE__, run(FSCK_PATH, "-y", two), 4,
	    "volume 2 is not in the table");
	CHECK(sh(args) == 0 && strcmp(was, out) == 0);
	expect(__LINE__, run(FSCK_PATH, "-y", ""), 1, "A new log was made.");
	hdr = h;
	fd = fd2;

	set_vol2(fd1, one, ADVFS5_VOL_IN_USE, 2);
	expect(__LINE__, run(FSCK_PATH, "-p", two), 1, "CLEAN: repaired\n");
	expect(__LINE__, run(FSCK_PATH, "-n", two), 0,
	    "blocks in use\nCLEAN\n");
}

static void
two_volumes(uint32_t kib)
{
	char two[] = "/tmp/test_mkfs5.XXXXXX", args[256];
	const int fd1 = fd, fd2 = mkstemp(two);
	/* So that each bitmap has one block */
	const uint64_t size = (kib == 4U ? 64U : 128U) * MIB;
	const uint64_t at = 900;	/* free on both */
	uint8_t was[8], before[4096], after[4096], *p;
	advfs5_hdr_t one, bad, two_hdr;

	CHECK(fd2 >= 0);
	make_two(two, kib, size, &one);

	CHECK(run(FSCK_PATH, "-n", "") == 8 &&
	    strstr(out, "INCOMPLETE") != NULL);
	expect(__LINE__, run(FSCK_PATH, "-n", two), 0,
	    "blocks in use\nCLEAN\n");
	expect(__LINE__, run(ADVFSDB_PATH, "", "verify"), 1, "missing");
	dump_two(two);
	fd = fd2;
	interrupted(two, fd1, &one);
	fd = fd1;

	/* A leak on the second one */
	fd = fd2;
	set_bits(at, 3, true, 0);
	expect(__LINE__, run(FSCK_PATH, "-n", two), 0, "volume 2: blocks "
	    "900-902");
	expect(__LINE__, run(FSCK_PATH, "-p", two), 1, "Freed 1 areas");
	expect(__LINE__, run(FSCK_PATH, "-n", two), 0,
	    "blocks in use\nCLEAN\n");

	/* The log has a block of volume 2 that was only half written, and there
	 * is another leak on that */
	set_bits(at, 3, true, 0);
	p = get(bitmap);
	two_hdr = hdr;
	hdr = one;
	fd = fd1;
	put_log(bitmap, p);
	hdr = two_hdr;
	/* A copy of volume 1 leaves the block in the log */
	snprintf(args, sizeof(args), "metadump -n %s.one", path);
	expect(__LINE__, run(ADVFSDB_PATH, "", args), 1,
	    ".one: volume 1, ");
	snprintf(args, sizeof(args), "%s.one", path);
	CHECK(unlink(args) == 0);
	CHECK(pwrite(fd2, "half", 4, (off_t)(bitmap * bs + 200U)) == 4);
	hdr = one;
	CHECK(lost_writes(__LINE__, "-p", NULL, two, fd2) > 8U);
	hdr = two_hdr;
	fd = fd2;

	/* The bitmap of volume 2 moves to volume 1.  Nobody may do that, as it
	 * has to go with its volume. */
	p = get(bitmap);
	vol = 1;
	fd = fd1;
	put(at, p);
	set_bits(at, 1, true, 0);
	vol = 2;
	fd = fd2;
	IN_FIXED(ADVFS5_FIXED_BITMAP, ADVFS5_CR_EXTENTS, advfs5_extent_t,
	    r[0].at = ADVFS_W64(advfs5_addr(1, at)));
	CHECK(pwrite(fd, "precious", 8, (off_t)(at * bs)) == 8);
	expect(__LINE__, run(FSCK_PATH, "-y", two), 4,
	    "bitmap of volume 2: it has blocks on volume 1\n");
	CHECK(pread(fd, was, 8, (off_t)(at * bs)) == 8 &&
	    memcmp(was, "precious", 8) == 0);
	IN_FIXED(ADVFS5_FIXED_BITMAP, ADVFS5_CR_EXTENTS, advfs5_extent_t,
	    r[0].at = ADVFS_W64(advfs5_addr(2, bitmap)));
	/* The old block of the bitmap was in use all the time */
	vol = 1;
	fd = fd1;
	set_bits(at, 1, false, 0);
	vol = 2;
	fd = fd2;
	expect(__LINE__, run(FSCK_PATH, "-n", two), 0,
	    "blocks in use\nCLEAN\n");

	/* The header of volume 2 is lost, and volume 1 may not be written */
	spoil(ADVFS5_HDR_POS);
	CHECK(pread(fd, before, sizeof(before), (off_t)ADVFS5_HDR_POS) ==
	    (ssize_t)sizeof(before));
	fd = fd1;
	bad = one;
	bad.ro_compat = ADVFS_W64(1ULL << 40);
	put_hdrs(&bad, true);
	fd = fd2;
	expect(__LINE__, run(FSCK_PATH, "-y", two), 8, "volume 1 has features "
	    "that are not known here\n");
	expect(__LINE__, run(FSCK_PATH, "-n", two), 8, "NOT KNOWN: ");
	CHECK(strstr(out, "fsck_advfs -y") == NULL);
	CHECK(pread(fd, after, sizeof(after), (off_t)ADVFS5_HDR_POS) ==
	    (ssize_t)sizeof(after) &&
	    memcmp(before, after, sizeof(after)) == 0);
	fd = fd1;
	put_hdrs(&one, true);
	expect(__LINE__, run(FSCK_PATH, "-n", two), 4, "fsck_advfs -y");
	expect(__LINE__, run(FSCK_PATH, "-y", two), 1, "written again from");
	expect(__LINE__, run(FSCK_PATH, "-n", two), 0,
	    "blocks in use\nCLEAN\n");

	if (kib == 4U) {
		fd = fd1;
		make_two(two, kib, size, &one);
		part_space(two, fd1, fd2, &one);
	}
	vol = 1;
	fd = fd1;
	close(fd2);
	(void)unlink(two);
}

static void
sizes(void)
{
	static const uint32_t kib[] = { 4, 16, 64 };
	uint32_t i, k, per;

	for (i = 0; i < 3U; i++) {
		volume(kib[i], 128U * MIB);
		volume(kib[i], 128U * MIB + 65536U + 512U);
		volume(kib[i], 1000U * MIB - 4096U);
		/* An end in the last blocks of an area, and in the first */
		per = advfs5_group_blks(kib[i] * 1024U);
		for (k = 0; k < 3U; k++)
			volume(kib[i], (uint64_t)(4U * per + k - 1U) *
			    kib[i] * 1024U);
		/* Three levels of the summary with blocks of 4 KiB */
		volume(kib[i], 6U * (MIB << 20));
		CHECK(run(ADVFSDB_PATH, "", "header") == 0);
		CHECK(run(REPLAY_PATH, "", "verify") == 0);
		CHECK(strstr(out, "differ") == NULL);
	}
}

static void
options(void)
{
	uint8_t zero[512] = { 0 }, first[512];
	off_t log;

	resize(256U * MIB);
	MKFS("-x v6", 1, "usage");
	MKFS("-x v5 -b 8k", 1, "");
	MKFS("-x v5 -l 1m", 1, "a log has 2 to 256 MiB");
	MKFS("-x v5 -l 257m", 1, "a log has 2 to 256 MiB");
	MKFS("-x v5 -b 64k -l 16m", 1, "a log has 32 to 256 MiB");
	MKFS("-x v5 -l 65m", 1, "needs a volume of 260 MiB");
	MKFS("-x v5 -l 2g", 1, "a log has");
	MKFS("-x v5 -s 1m", 1, "");
	MKFS("-b 4k", 1, "");
	MKFS("-K", 1, "-K and -S are for version 5");
	MKFS("-S", 1, "-K and -S are for version 5");
	/* None of them has written anything */
	CHECK(pread(fd, first, 512, (off_t)ADVFS5_HDR_POS) == 512 &&
	    memcmp(first, zero, 512) == 0);

	MKFS("-x v5 -l 64m -d data -f homes", 0, "log of 64 MiB");
	places();
	good(__LINE__);
	CHECK(ADVFS_R64(hdr.log_blk_cnt) == 64U * MIB / 4096U);
	CHECK(run("grep -c homes", "", "") == 0);
	/* The whole log has its space, unless that was not wanted */
	log = (off_t)(ADVFS_R64(hdr.log_blk) * 4096U);
	CHECK(lseek(fd, log, SEEK_HOLE) >= log + (off_t)(64U * MIB));
	MKFS("-x v5 -F -S -l 64m", 0, "log of 64 MiB");
	places();
	good(__LINE__);
	log = (off_t)(ADVFS_R64(hdr.log_blk) * 4096U);
	CHECK(lseek(fd, log, SEEK_HOLE) < log + (off_t)MIB);
	/* Another one is only made over it with -F */
	MKFS("-x v5", 1, "-F");
	MKFS("-x v5 -F -b 16k", 0, "16384 bytes");
	good(__LINE__);
	/* And version 4 leaves nothing of it */
	MKFS("-F", 0, "");
	CHECK(check() == ADVFS_E_CORRUPT);
}

int
main(void)
{
	static const uint32_t kib[] = { 4, 16, 64 };
	uint32_t i;

	fd = mkstemp(path);
	if (fd < 0) {
		perror(path);
		return 1;
	}
	options();
	numbers();
	old_disk();
	sizes();
	for (i = 0; i < 3U; i++) {
		volume(kib[i], (uint64_t)kib[i] * 64U * MIB);
		make_files();
		good(__LINE__);
		CHECK(res.nfolder == 2 && res.nfile == 3 && res.nother == 1);
		metadump();
		damage();
		headers();
		show();
		fsck();
		saving();
		secrets();
		spares();
		space();
		files_test();
		lost_log();
		log_tiny("order");
		leaked();
		dumps(__LINE__, 0);
		spoil(ADVFS5_HDR_NEAR_POS);
		CHECK(lost_writes(__LINE__, "-p", "order", "", -1) > 8U);
		log_tiny("ORDER");
		leaked();
		spoil(ADVFS5_HDR_POS);
		CHECK(lost_writes(__LINE__, "-y", "ORDER", "", -1) > 8U);
		volume(kib[i], (uint64_t)kib[i] * 64U * MIB);
		make_files();
		not_known();
		trees();
		volume(kib[i], (uint64_t)kib[i] * 64U * MIB);
		hdr_copies();
		volume(kib[i], (uint64_t)kib[i] * 64U * MIB);
		make_files();
		lost_names();
	}
	for (i = 0; i < 3U; i++) {
		volume(kib[i], (uint64_t)kib[i] * 64U * MIB);
		make_files();
		folder_index();
	}
	volume(4, 256U * MIB);
	make_files();
	large_index();
	for (i = 0; i < 3U; i++) {
		volume(kib[i], (uint64_t)kib[i] * 64U * MIB);
		quotas();
	}
	for (i = 0; i < 3U; i++)
		two_volumes(kib[i]);
	many_leaks(4, 64U * (MIB << 10), 1, false);
	many_leaks(4, 64U * (MIB << 10), 90, true);
	many_leaks(16, 6U * (MIB << 20), 7, false);
	/* Not every file system has files of this size */
	if (ftruncate(fd, (off_t)(100U * (MIB << 20))) != 0 && errno == EFBIG)
		printf("test_mkfs5: no volume of 100 TiB here\n");
	else
		many_leaks(64, 100U * (MIB << 20), 50, false);
	(void)unlink(path);
	printf("test_mkfs5: %d failed\n", nfail);
	return nfail != 0;
}
