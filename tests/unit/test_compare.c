/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_compare -- a copy of a domain compared with it.
 *
 * A complete copy has no differences.  Then each thing that can be wrong is
 * changed in a copy of its own, and has to be found.
 */
#define _DEFAULT_SOURCE

#include <sys/stat.h>
#include <sys/types.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_dir.h"
#include "advfs_compare.h"
#include "advfs_jrnl.h"

/* Tags of advfsimg-populate */
#define T_HELLO		3U
#define T_README	4U
#define T_BIG		8U
#define BIG_PAGES	3U
#define T_LAST		121U	/* file_109.dat */
#define BIG_SIZE	(20U * ADVFS_PGSZ)
#define FREE_BLK	5000U

static char dir[] = "/tmp/test_compare.XXXXXX";
static char out[64], logname[64], text[65536];
static advfs_dom_t dom;
static int nfail, ncopy;

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: line %d: %s\n", __LINE__, #x);		\
		nfail++;						\
	}								\
} while (0)

/* The library gets this one, or the test would take minutes on a disk */
int
fsync(int fd)
{
	(void)fd;
	return 0;
}

/* The attributes of a file on the volume, in a page that attr_put() writes */
static advfs_fs_stat_t *
attr_of(uint32_t tag, advfs_bmt_page_t *pg, advfs_cell_ref_t *cell)
{
	advfs_file_t f;
	void *p;

	CHECK(advfs_file_open(&dom, tag, &f) == ADVFS_E_OK);
	*cell = f.cell;
	advfs_file_close(&f);
	CHECK(advfs_rsv_read(&dom, cell->vd, ADVFS_RSV_BMT, cell->page, pg) ==
	    ADVFS_E_OK);
	p = (void *)(uintptr_t)advfs_rec_find(&pg->bsMCA[cell->cell],
	    ADVFS_BMTR_FS_STAT, sizeof(advfs_fs_stat_t), NULL);
	CHECK(p != NULL);
	return p;
}

static void
attr_put(const advfs_bmt_page_t *pg, const advfs_cell_ref_t *cell)
{
	CHECK(advfs_rsv_write(&dom, cell->vd, ADVFS_RSV_BMT, cell->page, pg) ==
	    ADVFS_E_OK);
}

/*
 * All files belong to the caller, so that all modes can be copied.  The first
 * two have set-id bits, the large one ends with a hole, and the last name is
 * another one of the file before it.
 */
static void
fill(void)
{
	const uint32_t tag = T_LAST - 1U;
	uint8_t page[ADVFS_PGSZ];
	advfs_cell_ref_t cell;
	advfs_fs_stat_t *st;
	advfs_bmt_page_t pg;
	advfs_dirent_t de;
	advfs_file_t f;
	uint32_t t, off, vd, blk, seq;
	bool found = false;

	for (t = ADVFS_TAG_ROOT; t <= T_LAST; t++) {
		st = attr_of(t, &pg, &cell);
		st->advfs_st_uid = ADVFS_W32((uint32_t)geteuid());
		st->advfs_st_gid = ADVFS_W32((uint32_t)getegid());
		if (t == T_HELLO)
			st->advfs_st_mode = ADVFS_W32(S_IFREG | 04755U);
		if (t == T_README)
			st->advfs_st_mode = ADVFS_W32(S_IFREG | 02755U);
		if (t == T_BIG)
			st->advfs_st_size = (int64_t)ADVFS_W64(BIG_SIZE);
		if (t == tag)
			st->advfs_st_nlink = ADVFS_W32(2);
		if (t == T_LAST) {	/* deleted while in use */
			st->advfs_st_nlink = 0;
			st->dir_tag.num = 0;
			st->dir_tag.seq = 0;
		}
		attr_put(&pg, &cell);
	}

	CHECK(advfs_file_open(&dom, tag, &f) == ADVFS_E_OK);
	seq = f.tag.seq;
	advfs_file_close(&f);
	CHECK(advfs_file_open(&dom, ADVFS_TAG_ROOT, &f) == ADVFS_E_OK);
	CHECK(advfs_map_find(&f.map, 0, &vd, &blk));
	advfs_file_close(&f);
	CHECK(advfs_dom_read(&dom, vd, blk, page) == ADVFS_E_OK);
	for (off = 0; off < ADVFS_DIR_USABLE_SZ; off += de.size) {
		if (advfs_dirent_decode(page, off, &de) == 1 &&
		    strcmp(de.name, "file_109.dat") == 0) {
			t = ADVFS_W32(tag);
			memcpy(page + off, &t, 4);
			memcpy(page + off + ADVFS_DIR_ENTRY_TAG_OFF(12U), &t,
			    4);
			t = ADVFS_W32(seq);
			memcpy(page + off + ADVFS_DIR_ENTRY_TAG_OFF(12U) + 4U,
			    &t, 4);
			found = true;
		}
		if (de.size == 0)
			break;
	}
	CHECK(found);
	CHECK(advfs_dom_write(&dom, vd, blk, page) == ADVFS_E_OK);
	CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
}

/* A new copy */
static void
copy(uint32_t flags)
{
	int rc;

	snprintf(out, sizeof(out), "%s/%d", dir, ncopy++);
	rc = advfs_salvage(&dom, out, flags, stdout);
	/* Not root: it says that owners are not set */
	CHECK(rc == ((flags & ADVFS_COPY_ALL) && geteuid() != 0 ?
	    ADVFS_E_CORRUPT : ADVFS_E_OK));
}

static const char *
at(const char *name)
{
	static char path[2][160];
	static int i;

	i = !i;
	snprintf(path[i], sizeof(path[i]), "%s/%s", out, name);
	return path[i];
}

/* Compare the copy; what is said goes to text */
static int
compare(uint32_t flags)
{
	FILE *f = fopen(logname, "w+");
	size_t n;
	int rc;

	if (f == NULL) {
		perror(logname);
		exit(1);
	}
	rc = advfs_compare(&dom, out, flags, f);
	rewind(f);
	n = fread(text, 1, sizeof(text) - 1U, f);
	text[n] = '\0';
	fclose(f);
	return rc;
}

/* The copy is not complete, for this reason and no other.  All the strings
 * are in the text, and it has as many differences. */
static void
expect(int line, uint32_t flags, unsigned ndiff, unsigned nbad, ...)
{
	char sum[96];
	const char *s;
	va_list ap;
	bool ok;

	ok = compare(flags) == ADVFS_E_CORRUPT;
	snprintf(sum, sizeof(sum), ", %u differences, %u things that", ndiff,
	    nbad);
	ok = ok && strstr(text, sum) != NULL;
	va_start(ap, nbad);
	while ((s = va_arg(ap, const char *)) != NULL)
		ok = ok && strstr(text, s) != NULL;
	va_end(ap);
	if (!ok) {
		printf("FAIL: line %d: got:\n%s", line, text);
		nfail++;
	}
}

#define EXPECT(...)	expect(__LINE__, __VA_ARGS__, (const char *)NULL)

/* Write to a file, but leave its times */
static void
poke(const char *name, off_t pos, const char *data, size_t len)
{
	struct timespec ts[2];
	struct stat st;
	int fd = open(at(name), O_WRONLY);

	CHECK(fd >= 0 && fstat(fd, &st) == 0);
	CHECK(pwrite(fd, data, len, pos) == (ssize_t)len);
	ts[0] = st.st_atim;
	ts[1] = st.st_mtim;
	CHECK(futimens(fd, ts) == 0);
	close(fd);
}

/* The times of a directory after a change of its names */
static void
fix_times(const char *name)
{
	const advfs_fs_stat_t *st;
	struct timespec ts[2];
	advfs_cell_ref_t cell;
	advfs_bmt_page_t pg;
	uint32_t tag;

	CHECK(advfs_path_lookup(&dom, name, &tag) == ADVFS_E_OK);
	st = attr_of(tag, &pg, &cell);
	ts[0].tv_sec = (time_t)ADVFS_R64((uint64_t)st->advfs_st_atime);
	ts[0].tv_nsec = 1000L * (int32_t)
	    ADVFS_R32((uint32_t)st->advfs_st_uatime);
	ts[1].tv_sec = (time_t)ADVFS_R64((uint64_t)st->advfs_st_mtime);
	ts[1].tv_nsec = 1000L * (int32_t)
	    ADVFS_R32((uint32_t)st->advfs_st_umtime);
	CHECK(utimensat(AT_FDCWD, at(name), ts, 0) == 0);
}

static void
contents(void)
{
	static const char zero[ADVFS_PGSZ];

	printf("== contents\n");
	copy(0);
	poke("bigfile.dat", 9000, "\xff\xfe", 2);
	EXPECT(0, 1, 0, "/bigfile.dat: 1 pages with other data, the first at "
	    "byte 9000");
	/* In the hole behind the data */
	poke("bigfile.dat", 100000, "x", 1);
	EXPECT(0, 1, 0, "2 pages with other data, the first at byte 9000");
	copy(0);
	poke("bigfile.dat", BIG_SIZE - 1, "x", 1);
	EXPECT(0, 1, 0, "1 pages with other data, the first at byte 163839");
	/* Zeros there are no other data, but take space */
	copy(0);
	poke("bigfile.dat", 8 * ADVFS_PGSZ, zero, sizeof(zero));
	CHECK(compare(0) == ADVFS_E_OK);
	CHECK(strstr(text, "1 files have fewer holes") != NULL);
	CHECK(truncate(at("bigfile.dat"), 5000) == 0);
	EXPECT(0, 2, 0, "/bigfile.dat: 5000 bytes in place of 163840",
	    "modification time");
}

static void
names(void)
{
	printf("== names\n");
	copy(0);
	CHECK(unlink(at("file_005.dat")) == 0);
	CHECK(symlink("x", at("subdir/new")) == 0);
	fix_times("/subdir");
	EXPECT(0, 2, 0, "/file_005.dat: missing in the copy",
	    "/subdir/new: only in the copy");
	CHECK(mkdir(at("file_005.dat"), 0700) == 0);
	EXPECT(0, 2, 0, "/file_005.dat: a directory in place of a file");

	copy(0);
	CHECK(unlink(at("link.txt")) == 0);
	CHECK(symlink("hello.txx", at("link.txt")) == 0);
	EXPECT(0, 2, 0, "/link.txt: a link to something else",
	    "/link.txt: modification time");

	/* What the copy says about files that nobody finds by name */
	CHECK(mkdir(at("lost+found"), 0700) == 0);
	EXPECT(0, 2, 0, "/link.txt");
	CHECK(symlink("x", at("lost+found/#9")) == 0);
	EXPECT(0, 2, 1, "/lost+found: 1 files that have no name");
}

static void
links(void)
{
	struct timespec ts[2];
	struct stat a, b;
	char cmd[400];

	printf("== links\n");
	copy(0);
	CHECK(stat(at("file_108.dat"), &a) == 0);
	CHECK(stat(at("file_109.dat"), &b) == 0 && a.st_ino == b.st_ino);
	CHECK(link(at("hello.txt"), at("more")) == 0);
	EXPECT(0, 2, 0, "/more: only in the copy",
	    "\"hello.txt\" (tag 3): 2 links in place of 1");

	/* The same data in a file of its own */
	copy(0);
	CHECK(stat(at("file_108.dat"), &a) == 0);
	ts[0] = a.st_atim;
	ts[1] = a.st_mtim;
	snprintf(cmd, sizeof(cmd), "cp -p %s/file_109.dat %s/new && "
	    "mv %s/new %s/file_109.dat", out, out, out, out);
	CHECK(system(cmd) == 0);
	CHECK(utimensat(AT_FDCWD, at("file_108.dat"), ts, 0) == 0);
	EXPECT(0, 1, 0, "/file_109.dat: a file of its own, not a link to the "
	    "same file as \"file_108.dat\"");

	/* Two empty files that are one */
	copy(0);
	CHECK(unlink(at("file_002.dat")) == 0);
	CHECK(link(at("file_001.dat"), at("file_002.dat")) == 0);
	(void)compare(0);
	CHECK(strstr(text, "are one file in the copy") != NULL);
}

static void
attributes(void)
{
	struct timespec ts[2] = { { 5, 0 }, { 6, 7000 } };
	struct stat st;

	printf("== attributes\n");
	copy(0);
	CHECK(stat(at("hello.txt"), &st) == 0 &&
	    (st.st_mode & 07777U) == 0755);
	CHECK(chmod(at("subdir/nested"), 0711) == 0);
	CHECK(utimensat(AT_FDCWD, at("hello.txt"), ts, 0) == 0);
	EXPECT(0, 3, 0, "/subdir/nested: mode 0711 in place of 0755",
	    "/hello.txt: access time 5.000000 in place of",
	    "/hello.txt: modification time 6.000007 in place of");
#ifdef __linux__
	copy(0);
	CHECK(setxattr(at("hello.txt"), "user.x\n", "1", 1, 0) == 0);
	EXPECT(0, 1, 0, "/hello.txt: extended attribute user.x\\x0a is only "
	    "in the copy");
#endif

	/* With the rights that files give, and for the directory itself */
	copy(ADVFS_COPY_ALL);
	CHECK(compare(ADVFS_COPY_ALL) == ADVFS_E_OK);
	CHECK(stat(at("hello.txt"), &st) == 0 &&
	    (st.st_mode & 07777U) == 04755);
	CHECK(stat(at("readme.txt"), &st) == 0 &&
	    (st.st_mode & 07777U) == 02755);
	EXPECT(0, 2, 0, "/hello.txt: mode 4755 in place of 0755",
	    "/readme.txt: mode 2755 in place of 0755");
	CHECK(chmod(out, 0701) == 0);
	EXPECT(ADVFS_COPY_ALL, 1, 0, "/: mode 0701 in place of 0755");
}

static void
set_nlink(uint32_t tag, uint32_t nlink)
{
	advfs_cell_ref_t cell;
	advfs_bmt_page_t pg;

	attr_of(tag, &pg, &cell)->advfs_st_nlink = ADVFS_W32(nlink);
	attr_put(&pg, &cell);
	CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
}

/* Remove a name, but leave the file.  With undo it comes back. */
static void
lose_name(const char *name, bool undo)
{
	const uint32_t len = (uint32_t)strlen(name);
	static uint8_t old[ADVFS_PGSZ];
	uint8_t page[ADVFS_PGSZ];
	uint32_t off, vd, blk;
	bool found = undo;
	advfs_dirent_t de;
	advfs_file_t f;

	CHECK(advfs_file_open(&dom, ADVFS_TAG_ROOT, &f) == ADVFS_E_OK);
	CHECK(advfs_map_find(&f.map, 0, &vd, &blk));
	advfs_file_close(&f);
	if (!undo)
		CHECK(advfs_dom_read(&dom, vd, blk, old) == ADVFS_E_OK);
	memcpy(page, old, sizeof(page));
	for (off = 0; !found && off < ADVFS_DIR_USABLE_SZ; off += de.size) {
		if (advfs_dirent_decode(page, off, &de) == 1 &&
		    strcmp(de.name, name) == 0) {
			memset(page + off, 0, 4);
			memset(page + off + ADVFS_DIR_ENTRY_TAG_OFF(len), 0,
			    4);
			found = true;
		}
		if (de.size == 0)
			break;
	}
	CHECK(found);
	CHECK(advfs_dom_write(&dom, vd, blk, page) == ADVFS_E_OK);
	CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
}

/* The volume has lost a name, and nothing else shows it */
static void
lost_names(void)
{
	struct timespec ts[2];
	struct stat st;

	printf("== lost names\n");
	copy(0);
	set_nlink(T_HELLO, 2);
	EXPECT(0, 0, 2, "\"hello.txt\" (tag 3): the volume has 1 names for "
	    "it, but says 2", "finds 1 errors");
	snprintf(out, sizeof(out), "%s/%d", dir, ncopy++);
	CHECK(advfs_salvage(&dom, out, 0, stdout) == ADVFS_E_CORRUPT);
	set_nlink(T_HELLO, 1);

	/* A copy by another program does not have the file at all */
	copy(0);
	CHECK(stat(out, &st) == 0);
	lose_name("hello.txt", false);
	CHECK(unlink(at("hello.txt")) == 0);
	ts[0] = st.st_atim;
	ts[1] = st.st_mtim;
	CHECK(utimensat(AT_FDCWD, out, ts, 0) == 0);
	(void)compare(0);
	CHECK(strstr(text, "/#3: a file without a name on the volume") !=
	    NULL);
	lose_name("hello.txt", true);
}

/* Let the map of the large file end at another page */
static void
cut_map(uint32_t to)
{
	advfs_cell_ref_t cell;
	advfs_extent_rec_t *xr;
	uint8_t page[ADVFS_PGSZ];
	advfs_bmt_page_t pg;
	uint32_t i, blk;

	(void)attr_of(T_BIG, &pg, &cell);
	xr = advfs_rec_find(&pg.bsMCA[cell.cell], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	/* advfs_check() does not look for lost blocks in the space that mkfs
	 * sets aside, where the file is at first */
	blk = ADVFS_R32(xr->firstXtnt.bsXA[0].vdBlk);
	if (blk != FREE_BLK) {
		for (i = 0; i < BIG_PAGES; i++) {
			CHECK(advfs_dom_read(&dom, 1, blk + i, page) ==
			    ADVFS_E_OK);
			CHECK(advfs_dom_write(&dom, 1, FREE_BLK + i, page) ==
			    ADVFS_E_OK);
		}
		CHECK(advfs_sbm_modify(&dom, 1, FREE_BLK, BIG_PAGES, true) ==
		    ADVFS_E_OK);
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(FREE_BLK);
	}
	/* The last entry has the page where the map ends */
	CHECK(ADVFS_R16(xr->firstXtnt.xCnt) == 2);
	xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(to);
	attr_put(&pg, &cell);
	CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
}

/* Change the link of the fileset to its second mcell, which it does not have.
 * That is no error for advfs_check(), but not all owners are known then. */
static void
lose_owners(bool lost)
{
	advfs_bmt_page_t pg;
	advfs_mcell_t *mc;
	advfs_file_t f;

	CHECK(advfs_file_open(&dom, ADVFS_TAG_FILESET, &f) == ADVFS_E_OK);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, f.cell.page, &pg) ==
	    ADVFS_E_OK);
	mc = &pg.bsMCA[f.cell.cell];
	mc->nextVdIndex = ADVFS_W16(lost ? 1 : 0);
	mc->nextMCId.page = lost ? 0x7ffffffU : 0;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, f.cell.page, &pg) ==
	    ADVFS_E_OK);
	advfs_file_close(&f);
	CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
}

/* A map that ends too early looks like a file with a hole at its end */
static void
short_map(void)
{
	FILE *f = tmpfile();
	size_t n;

	printf("== map that ends too early\n");
	cut_map(BIG_PAGES);
	copy(0);
	CHECK(compare(0) == ADVFS_E_OK);
	cut_map(BIG_PAGES - 1U);
	snprintf(out, sizeof(out), "%s/%d", dir, ncopy++);
	CHECK(f != NULL && advfs_salvage(&dom, out, 0, f) == ADVFS_E_CORRUPT);
	if (f != NULL) {
		rewind(f);
		n = fread(text, 1, sizeof(text) - 1U, f);
		text[n] = '\0';
		fclose(f);
		CHECK(strstr(text, "areas of the volume are allocated") !=
		    NULL);
		CHECK(strstr(text, "\"bigfile.dat\" (tag 8): its extent map "
		    "ends at page 2 of 20") != NULL);
		CHECK(strstr(text, " 2 problems") != NULL);
	}
	/* The comparison sees the same hole */
	EXPECT(0, 0, 1, "areas of the volume are allocated, but no file has "
	    "them");
	lose_owners(true);
	(void)compare(0);
	printf("%s", text);
	CHECK(strstr(text, "The mcells cannot be checked") != NULL);
	lose_owners(false);
	cut_map(BIG_PAGES);
	CHECK(compare(0) == ADVFS_E_CORRUPT);
}

/* What the volume itself lacks */
static void
damaged(void)
{
	advfs_tag_record_t rec;
	advfs_cell_ref_t cell;
	advfs_bmt_page_t pg;
	advfs_fs_stat_t *st;

	printf("== damaged volume\n");
	copy(ADVFS_COPY_ALL);
	/* Somebody else's file */
	st = attr_of(T_HELLO, &pg, &cell);
	st->advfs_st_uid = ADVFS_W32((uint32_t)geteuid() + 1U);
	st->advfs_st_flags = ADVFS_W32(ADVFS_UF_NODUMP);
	attr_put(&pg, &cell);
	CHECK(advfs_tag_read(&dom, T_README, &rec) == ADVFS_E_OK);
	rec.u.inuse.bfMCId.page = 3;
	rec.u.inuse.bfMCId.cell = 27;
	CHECK(advfs_tag_write(&dom, T_README, &rec) == ADVFS_E_OK);
	/* It would replay the journal */
	CHECK(compare(ADVFS_COPY_ALL) == ADVFS_E_IO);
	CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
	EXPECT(ADVFS_COPY_ALL, 2, 3, "/hello.txt: owner ",
	    "/hello.txt: flags 1", "/readme.txt: the file is lost on the "
	    "volume");
	CHECK(unlink(at("readme.txt")) == 0);
	EXPECT(ADVFS_COPY_ALL, 3, 3, "/readme.txt: the file is lost on the "
	    "volume", "/: modification time");

	/* Nobody else gets the rights of that user */
	if (geteuid() != 0) {
		struct stat sb;

		snprintf(out, sizeof(out), "%s/%d", dir, ncopy++);
		CHECK(advfs_salvage(&dom, out, ADVFS_COPY_ALL, stdout) ==
		    ADVFS_E_CORRUPT);
		CHECK(stat(at("hello.txt"), &sb) == 0 &&
		    (sb.st_mode & 07777U) == 0755);
	}
}

int
main(void)
{
	char img[64], cmd[400];
	char *const paths[] = { img };

	(void)umask(022);
	if (mkdtemp(dir) == NULL) {
		perror(dir);
		return 1;
	}
	snprintf(img, sizeof(img), "%s/img", dir);
	snprintf(logname, sizeof(logname), "%s/log", dir);
	snprintf(cmd, sizeof(cmd), "'%s' -s 64m %s >/dev/null && "
	    "'%s' %s >/dev/null 2>&1", MKFS_PATH, img, POPULATE_PATH, img);
	if (system(cmd) != 0 ||
	    advfs_dom_open(&dom, paths, 1, ADVFS_DOM_RW) != ADVFS_E_OK) {
		printf("test_compare: cannot make a volume\n");
		return 1;
	}
	fill();

	copy(0);
	CHECK(compare(0) == ADVFS_E_OK);
	printf("%s", text);
	/* Looking at it changes nothing */
	CHECK(compare(0) == ADVFS_E_OK);
	contents();
	names();
	links();
	attributes();
	lost_names();
	short_map();
	damaged();

	advfs_dom_close(&dom);
	snprintf(cmd, sizeof(cmd), "rm -r %s", dir);
	if (system(cmd) != 0)
		nfail++;
	printf("test_compare: %d failed\n", nfail);
	return nfail != 0;
}
