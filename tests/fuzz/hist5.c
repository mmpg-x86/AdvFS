/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hist5 -- random histories of a volume of version 5, with a damaged log
 *
 * Usage: hist5 <block size in KiB> <runs> <seed> <fsck_advfs>
 *
 * Files are made, linked, renamed and deleted in a few commits of the log.
 * Each block is in its place as one of these commits left it, and a segment in
 * the middle of the log is damaged.  So the blocks can be from different times, as
 * after a drive has lost writes.  fsck_advfs -y may give up, but what it calls
 * clean has to be clean.  Each file that had a cell must still have the same
 * number, owner and contents, and each name of such a file must be there.  All
 * names and numbers that are gone must be in the output.  The last line has how
 * often it gave up.
 */
#define main test_main
#include "../unit/test_mkfs5.c"
#undef main

enum { CELLS, FILES, ROOT, FOLDER, NBLK };

#define BIT(b)		(1U << (b))
#define MAX_SEG		12U
#define MAX_VER		(MAX_SEG * NBLK)
#define MAX_PAGES	96U
#define FIRST_NUM	24U	/* the first number of a new file */
#define END_NUM		200U

static uint8_t now[NBLK][65536];	/* after the last change */
static uint64_t place_of[NBLK];
/* What the repair has to work with: for each block the newer one of that in its
 * place and that in the good part of the log */
static uint8_t left[NBLK][65536];
static uint64_t left_seq[NBLK];
static uint64_t good_seq;		/* the last segment before the damage */
static struct version {
	uint32_t	 blk;
	uint64_t	 seq;
	uint8_t		*data;
} version[MAX_VER];
static uint32_t nversion;
static uint32_t name_no;

static uint32_t
rnd(uint32_t n)
{
	return (uint32_t)rand() % n;
}

static void
keep_left(uint32_t blk, uint64_t seq, const uint8_t *data)
{
	if (seq < left_seq[blk])
		return;
	left_seq[blk] = seq;
	memcpy(left[blk], data, bs);
}

static advfs5_cell_t *
now_cell(uint32_t n)
{
	return (advfs5_cell_t *)(void *)(now[CELLS] + sizeof(advfs5_blk_t)) + n;
}

static advfs5_filenum_t *
now_file(uint64_t num)
{
	return (advfs5_filenum_t *)(void *)(now[FILES] +
	    sizeof(advfs5_blk_t)) + num;
}

static void
add_files(int n)
{
	advfs5_fileset_t *s = find(now_cell(C_FSET), ADVFS5_CR_FILESET);

	s->files = ADVFS_W64(ADVFS_R64(s->files) + (uint64_t)(int64_t)n);
}

static void
add_links(int n)
{
	advfs5_file_t *f = find(now_cell(C_TINY), ADVFS5_CR_FILE);

	f->nlink = ADVFS_W32(ADVFS_R32(f->nlink) + (uint32_t)n);
}

static bool
now_name(uint32_t to, char kind, uint64_t num, uint32_t reuse)
{
	char name[32];

	snprintf(name, sizeof(name), "%c%u", kind, name_no++);
	return advfs5_folder_add(now[to], bs, name, (uint32_t)strlen(name), num,
	    reuse, ADVFS5_FT_REG);
}

static void
now_parent(advfs5_cell_t *c, uint32_t to)
{
	advfs5_file_t *f = find(c, ADVFS5_CR_FILE);

	f->parent = ADVFS_W64(to == ROOT ? 2ULL : (uint64_t)F_FOLDER);
	f->parent_reuse = ADVFS_W32(to == ROOT ? 1U : REUSE);
}

/* The functions below return a bit for each block that they have changed */
static uint32_t
new_file(uint32_t to)
{
	const uint32_t per = advfs5_cells_per_blk(bs);
	uint64_t num = FIRST_NUM;
	uint32_t c = C_ATTR2 + 1U, reuse;
	advfs5_file_t *f;
	char data[6];

	while (c < per && now_cell(c)->kind != 0)
		c++;
	while (num < END_NUM && now_file(num)->cell != 0)
		num++;
	if (c >= per || num == END_NUM)
		return 0;
	reuse = ADVFS_R32(now_file(num)->reuse) + 1U;
	if (!now_name(to, 'n', num, reuse))
		return 0;
	memset(now_cell(c), 0, sizeof(advfs5_cell_t));
	snprintf(data, sizeof(data), "%05u", rnd(100000));
	f = file(now_cell(c), num, ADVFS5_FT_REG, 5);
	f->uid = ADVFS_W32(rnd(1000));
	f->gid = ADVFS_W32(rnd(1000));
	tiny(now_cell(c), data);
	now_cell(c)->reuse = ADVFS_W32(reuse);
	now_parent(now_cell(c), to);
	now_file(num)->cell = ADVFS_W64(advfs5_cell_addr(1, 2, c));
	now_file(num)->reuse = ADVFS_W32(reuse);
	add_files(1);
	return BIT(CELLS) | BIT(FILES) | BIT(to);
}

static uint32_t
new_link(uint32_t to)
{
	if (!now_name(to, 'l', F_TINY, REUSE))
		return 0;
	add_links(1);
	return BIT(CELLS) | BIT(to);
}

/* One of the names that were made here */
static advfs5_dirent_t *
any_name(uint32_t in)
{
	const advfs5_dirent_t *e = NULL, *found = NULL;
	uint32_t n = 0;
	char kind;

	while ((e = advfs5_dirent_next(now[in], bs, e)) != NULL) {
		if (e->file == 0 || e->name_len < 2)
			continue;
		kind = *(const char *)(e + 1);
		if ((kind == 'n' || kind == 'l' || kind == 'r') &&
		    *((const char *)(e + 1) + 1) >= '0' &&
		    *((const char *)(e + 1) + 1) <= '9' && rnd(++n) == 0)
			found = e;
	}
	return (advfs5_dirent_t *)(uintptr_t)found;
}

static uint32_t
move_or_delete(uint32_t from)
{
	const uint32_t to = from == ROOT ? FOLDER : ROOT;
	advfs5_dirent_t *e = any_name(from);
	struct advfs5_cell_pos pos;
	uint32_t reuse;
	uint64_t num;

	if (e == NULL)
		return 0;
	num = ADVFS_R64(e->file);
	reuse = ADVFS_R32(e->reuse);
	CHECK(advfs5_cell_pos(bs, ADVFS_R64(now_file(num)->cell), &pos));
	if (rnd(2) == 0) {
		if (!now_name(to, 'r', num, reuse))
			return 0;
		advfs5_folder_remove(now[from], bs, e);
		if (num != F_TINY)
			now_parent(now_cell(pos.cell), to);
		return BIT(CELLS) | BIT(ROOT) | BIT(FOLDER);
	}
	advfs5_folder_remove(now[from], bs, e);
	if (num == F_TINY) {
		add_links(-1);
		return BIT(CELLS) | BIT(from);
	}
	memset(now_cell(pos.cell), 0, sizeof(advfs5_cell_t));
	now_file(num)->cell = 0;
	add_files(-1);
	return BIT(CELLS) | BIT(FILES) | BIT(from);
}

static uint32_t
new_contents(void)
{
	advfs5_part_t *p = find(now_cell(C_TINY), ADVFS5_CR_DATA);

	((char *)(p + 1))[rnd(5)] = (char)('a' + rnd(26));
	return BIT(CELLS);
}

static uint32_t
change(void)
{
	const uint32_t in = rnd(2) == 0 ? ROOT : FOLDER;

	switch (rnd(5)) {
	case 0:
		return new_file(in);
	case 1:
		return new_link(in);
	case 2:
	case 3:
		return move_or_delete(in);
	default:
		return new_contents();
	}
}

/* Write nseg segments with changes to the log, and damage one that is not the
 * first or last */
static void
write_log(uint32_t nseg)
{
	const uint64_t log = ADVFS_R64(hdr.log_blk) * bs;
	const uint32_t bad = 1U + rnd(nseg - 2U);
	uint8_t sector[512], *page[MAX_PAGES];
	struct advfs5_log_anchor a;
	struct advfs5_log_build build;
	struct advfs5_log_seg s;
	uint64_t bad_pos = 0;
	uint32_t i, k, b, set;
	advfs5_jrnl_t j;
	advfs5_dev_t v;

	CHECK(advfs5_vol_open(&v, path, false) == ADVFS_E_OK &&
	    advfs5_jrnl_load(&j, &v, 1) == ADVFS_E_OK);
	memset(&s, 0, sizeof(s));
	s.seq = j.scan.last.seq + 1U;
	memset(&a, 0, sizeof(a));
	a.generation = j.scan.anchor.generation + 1U;
	a.epoch = j.scan.anchor.epoch + 1U;
	a.tail_seq = s.seq;
	a.durable_seq = s.seq + nseg - 1U;
	good_seq = s.seq + bad - 1U;
	for (i = 0; i < 2U; i++) {
		advfs5_log_anchor_fill(sector, &j.geo, i, &a);
		CHECK(pwrite(fd, sector, sizeof(sector), (off_t)(log +
		    advfs5_log_anchor_off(&j.geo, i))) == sizeof(sector));
	}
	for (i = 0; i < MAX_PAGES; i++) {
		page[i] = calloc(1, ADVFS5_LOG_PGSZ);
		if (page[i] == NULL)
			abort();
	}
	for (i = 0; i < nseg; i++) {
		set = 0;
		for (k = i == 0 ? 0 : 1U + rnd(3); k > 0; k--)
			set |= change();
		advfs5_log_begin(&build, page, MAX_PAGES);
		for (b = 0; b < NBLK; b++) {
			if (!(set & BIT(b)))
				continue;
			CHECK(advfs5_log_add_whole(&build, 1, place_of[b],
			    now[b], bs));
			version[nversion].blk = b;
			version[nversion].seq = s.seq;
			version[nversion].data = malloc(bs);
			if (version[nversion].data == NULL)
				abort();
			memcpy(version[nversion++].data, now[b], bs);
		}
		CHECK(advfs5_log_finish(&build, &j.geo, a.epoch, &s));
		if (i == bad)
			bad_pos = advfs5_log_ring_off(&j.geo, s.pos);
		for (k = 0; k < s.pages; k++)
			CHECK(pwrite(fd, page[k], ADVFS5_LOG_PGSZ, (off_t)(log +
			    advfs5_log_ring_off(&j.geo, s.pos + k))) ==
			    ADVFS5_LOG_PGSZ);
		s = (struct advfs5_log_seg){
			.seq = s.seq + 1U, .durable_seq = s.seq,
			.first_txn = 1, .last_txn = 1, .prev_crc = s.crc,
			.pos = s.pos + s.pages,
		};
	}
	CHECK(pwrite(fd, "damaged", 7, (off_t)(log + bad_pos + 100U)) == 7);
	for (i = 0; i < MAX_PAGES; i++)
		free(page[i]);
	advfs5_jrnl_free(&j);
	advfs5_vol_close(&v);
}

/* Write any version of each block to its place, or leave it as it was before */
static void
write_places(void)
{
	uint32_t b, i, n;
	struct version *v;

	for (b = 0; b < NBLK; b++) {
		v = NULL;
		for (i = n = 0; i < nversion; i++) {
			if (version[i].blk != b)
				continue;
			if (version[i].seq <= good_seq)
				keep_left(b, version[i].seq, version[i].data);
			if (rnd(++n) == 0)
				v = &version[i];
		}
		if (v == NULL || rnd(3) == 0)
			continue;
		keep_left(b, v->seq, v->data);
		advfs5_blk_seal(v->data, bs, v->seq);
		CHECK(pwrite(fd, v->data, bs, (off_t)(place_of[b] * bs)) ==
		    (ssize_t)bs);
	}
	while (nversion > 0)
		free(version[--nversion].data);
}

/* Is there a file with this number, and with this reuse if it is not 0? */
static bool
left_file(uint64_t num, uint32_t reuse)
{
	const advfs5_cell_t *c = (const void *)(left[CELLS] +
	    sizeof(advfs5_blk_t));
	uint32_t i;

	for (i = 0; i < advfs5_cells_per_blk(bs); i++) {
		if (c[i].kind == ADVFS5_CELL_FIRST && ADVFS_R64(c[i].fileset) ==
		    1U && ADVFS_R64(c[i].file) == num && (reuse == 0 ||
		    ADVFS_R32(c[i].reuse) == reuse))
			return true;
	}
	return false;
}

static bool
same_rec(const advfs5_cell_t *a, const advfs5_cell_t *b, uint32_t type)
{
	const uint8_t *x = advfs5_cellrec_find(a, type);
	const uint8_t *y = advfs5_cellrec_find(b, type);
	uint32_t len;

	if (x == NULL || y == NULL)
		return x == y;
	len = ADVFS_R16(((const advfs5_cellrec_t *)(const void *)x - 1)->len);
	return memcmp(x - sizeof(advfs5_cellrec_t), y -
	    sizeof(advfs5_cellrec_t), len) == 0;
}

static bool
wrong(const char *what, uint64_t num)
{
	printf("FAIL: file %" PRIu64 ": %s\n", num, what);
	return false;
}

/* Compare the files with what was left of them.  text is what -y printed. */
static bool
compare(const char *text)
{
	static const uint32_t types[] = {
		ADVFS5_CR_DATA, ADVFS5_CR_EXTENTS, ADVFS5_CR_ROOT,
		ADVFS5_CR_ATTR, ADVFS5_CR_ATTR_MORE,
	};
	const advfs5_cell_t *old = (const void *)(left[CELLS] +
	    sizeof(advfs5_blk_t));
	const advfs5_cell_t *c = get(place_of[CELLS]);
	const advfs5_filenum_t *n = get(place_of[FILES]);
	const advfs5_dirent_t *e = NULL, *d;
	const advfs5_file_t *f, *g;
	uint32_t i, k, to;
	char name[256];
	uint8_t *blk;
	uint64_t num;

	for (i = 0; i < advfs5_cells_per_blk(bs); i++) {
		num = ADVFS_R64(old[i].file);
		if (old[i].kind == ADVFS5_CELL_FREE)
			continue;
		if (c[i].kind != old[i].kind || c[i].file != old[i].file ||
		    c[i].fileset != old[i].fileset || c[i].next !=
		    old[i].next || c[i].reuse != old[i].reuse)
			return wrong("its cell has changed", num);
		for (k = 0; k < sizeof(types) / sizeof(types[0]); k++) {
			if (!same_rec(&old[i], &c[i], types[k]))
				return wrong("other contents", num);
		}
		if (old[i].kind != ADVFS5_CELL_FIRST ||
		    ADVFS_R64(old[i].fileset) != 1U)
			continue;
		f = advfs5_cellrec_find(&old[i], ADVFS5_CR_FILE);
		g = advfs5_cellrec_find(&c[i], ADVFS5_CR_FILE);
		if (f->uid != g->uid || f->gid != g->gid || f->mode !=
		    g->mode || f->size != g->size)
			return wrong("another owner, mode or size", num);
		if (ADVFS_R64(n[num].cell) != advfs5_cell_addr(1, 2, i) ||
		    n[num].reuse != c[i].reuse)
			return wrong("its number leads somewhere else", num);
	}
	n = (const void *)(left[FILES] + sizeof(advfs5_blk_t));
	for (num = F_TREE; num < END_NUM; num++) {
		snprintf(name, sizeof(name), "file %" PRIu64 " ", num);
		if (n[num].cell != 0 && !left_file(num, 0) &&
		    strstr(text, name) == NULL)
			return wrong("it is gone without a message", num);
	}
	for (to = ROOT; to <= FOLDER; to++) {
		blk = (uint8_t *)get(place_of[to]) - sizeof(advfs5_blk_t);
		for (e = NULL; (e = advfs5_dirent_next(left[to], bs, e)) !=
		    NULL; ) {
			if (e->file == 0)
				continue;
			num = ADVFS_R64(e->file);
			snprintf(name, sizeof(name), "\"%.*s\"", e->name_len,
			    (const char *)(e + 1));
			d = advfs5_folder_find(blk, bs, (const char *)(e + 1),
			    e->name_len);
			if (d != NULL && d->file == e->file &&
			    d->reuse == e->reuse && d->type == e->type)
				continue;
			if (left_file(num, ADVFS_R32(e->reuse)))
				return wrong(name, num);
			if (d != NULL || strstr(text, name) == NULL)
				return wrong("a name is gone without a message",
				    num);
		}
	}
	return true;
}

int
main(int argc, char **argv)
{
	static char text[sizeof(out)];
	const uint32_t kib = argc == 5 ? (uint32_t)atoi(argv[1]) : 0;
	uint32_t i, b, n, seed, gave_up = 0, repaired = 0;
	int rc;

	/* The cells of the files are all in one block */
	if (kib != 16U && kib != 64U) {
		fprintf(stderr, "usage: hist5 16|64 <runs> <seed> "
		    "<fsck_advfs>\n");
		return 2;
	}
	n = (uint32_t)atoi(argv[2]);
	seed = (uint32_t)atoi(argv[3]);
	fd = mkstemp(path);
	if (fd < 0) {
		perror(path);
		return 2;
	}
	for (i = 0; i < n && nfail < 5; i++) {
		srand(seed * 100000U + i);
		volume(kib, (uint64_t)kib * 64U * MIB);
		make_files();
		place_of[CELLS] = cells + 2U;
		place_of[FILES] = files + 1U;
		place_of[ROOT] = root;
		place_of[FOLDER] = new + B_FOLDER;
		name_no = 0;
		for (b = 0; b < NBLK; b++) {
			CHECK(pread(fd, now[b], bs, (off_t)(place_of[b] *
			    bs)) == (ssize_t)bs);
			left_seq[b] = 0;
			keep_left(b, 0, now[b]);
		}
		write_log(3U + rnd(MAX_SEG - 2U));
		write_places();
		rc = run(argv[4], "-y", "");
		if (rc == 4) {
			gave_up++;
			continue;
		}
		memcpy(text, out, sizeof(text));
		if (rc == 0 || rc == 1)
			rc = run(argv[4], "-n", "") == 0 ? 0 : 100;
		if (rc != 0 || !compare(text)) {
			printf("FAIL: run %u: %s %d\n%s\n%s\n", i, rc == 100 ?
			    "then -n fails, not" : "exit status", rc, text,
			    out);
			nfail++;
		} else {
			repaired++;
		}
	}
	(void)unlink(path);
	printf("%u KiB, seed %u: %u repaired, %u given up, %d failed\n", kib,
	    seed, repaired, gave_up, nfail);
	return nfail != 0 || repaired == 0;
}
