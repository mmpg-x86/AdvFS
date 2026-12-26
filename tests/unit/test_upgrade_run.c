/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_upgrade_run -- upgrade images to version 5, and cut the power.
 *
 *	test_upgrade_run [-s seed] [-r tries] [image...]
 *
 * All writes and flushes of an upgrade are kept.  A power cut leaves all
 * writes before the last flush, and any sectors of those after it.  Each such
 * state has to be a good volume of version 4 with all it had, or one of
 * version 5.  With many writes, only a part of those to new blocks is tried.
 */
#define _GNU_SOURCE		/* SEEK_HOLE */
#include "advfs/ods_validate.h"
#include "upgrade_rec.h"

/* ------------------------------------------------------------------ */
/* Power cuts                                                         */
/* ------------------------------------------------------------------ */

static void
finish(struct cut *c)
{
	size_t i;

	if (!left(c->path))
		return;
	for (i = 1; i < 5U; i++)
		if (left(c->path) && pick(2)) {
			CHECK(end_it(c->path, i) != ADVFS_E_OK ||
			    !left(c->path));
			CHECK(good5(c->path, &c->old, c->log));
			c->nstop++;
		}
	if (left(c->path))
		CHECK(end_it(c->path, 0) == ADVFS_E_OK);
	CHECK(!left(c->path));
	CHECK(good5(c->path, &c->old, c->log));
}

static void
look(struct cut *c, size_t n, enum mode mode)
{
	const enum advfs5_kind kind = advfs5_hdrs_kind(c->fd,
	    advfs_io_posix_size(c->fd));
	enum advfs_upgrade_state state;
	char *paths[] = { c->path };
	const int before = nfail;
	struct rec keep;
	advfs_dom_t dom;

	if (kind == ADVFS5_KIND_YES) {
		c->n5++;
		CHECK(n > c->at);
		CHECK(good5(c->path, &c->old, c->log));
		finish(c);
	} else {
		c->n4++;
		CHECK(kind == ADVFS5_KIND_NO);
		CHECK(n <= c->at + 1U && (n <= c->at || mode != M_ALL));
		CHECK(old_same(c));
		CHECK(advfs_dom_open(&dom, paths, 1, 0) == ADVFS_E_OK);
		CHECK(clean4(&dom, c->log));
		advfs_dom_close(&dom);
		/* It can be tried again.  Not each time, as it takes longer */
		if (pick(4) || n + 4U > c->at) {
			keep = rec;
			memset(&rec, 0, sizeof(rec));
			CHECK(upgrade(c->path, NULL, NULL, c->log, &state) ==
			    ADVFS_E_OK);
			CHECK(state == ADVFS_UPGRADE_DONE);
			CHECK(good5(c->path, &c->old, c->log));
			rec = keep;
			c->nagain++;
		}
	}
	if (nfail != before)
		printf("  after %zu of %zu writes, way %d, seed %u\n", n,
		    rec.n, mode, seed);
}

/* The last writes, each of them with a flush before and after it */
static void
check_order(uint64_t far_pos)
{
	const uint64_t want[] = {
		far_pos, ADVFS5_HDR_NEAR_POS, ADVFS5_HDR_POS,
		(uint64_t)ADVFS_UPGRADE_FIRST * ADVFS_PGSZ,
		far_pos, ADVFS5_HDR_NEAR_POS,
		ADVFS5_HDR_POS + MSFS_MAGIC_OFFSET / SECTOR * SECTOR,
	};
	const size_t cnt = sizeof(want) / sizeof(want[0]);
	const struct wr *w = rec.w + rec.n - cnt;
	advfs5_hdr_t h;
	size_t i;

	CHECK(rec.n > cnt);
	for (i = 0; i < cnt && rec.n > cnt; i++) {
		CHECK(w[i].pos == want[i]);
		CHECK(w[i].epoch == w[-1].epoch + 1U + i);
		/* The first copies have the mark */
		memcpy(&h, w[i].is, sizeof(h));
		if (i < 6U && i != 3U)
			CHECK(advfs5_hdr_check(&h, want[i]) == (i < 2U ?
			    ADVFS5_HDR_UNFINISHED : ADVFS5_HDR_OK));
	}
	CHECK(rec.epoch == w[cnt - 1U].epoch + 1U);
}

/* The file has no hole there */
static void
all_there(const char *file, uint64_t pos, uint64_t len)
{
	int fd = open(file, O_RDONLY);

	CHECK(fd >= 0 && len > 0);
	CHECK(lseek(fd, (off_t)pos, SEEK_HOLE) >= (off_t)(pos + len));
	(void)close(fd);
}

static void
test_cuts(const char *image, uint32_t tries, FILE *log)
{
	advfs_upgrade_plan_t plan;
	enum advfs_upgrade_state state;
	struct cut c = { .log = log };
	char undo[80];
	char orig[256];
	char *paths[] = { orig };
	advfs_undo_data_t u;
	advfs5_hdr_t h;
	size_t n;
	uint32_t i;

	name = image;
	snprintf(orig, sizeof(orig), "%s", image);
	CHECK(advfs_dom_open(&c.old, paths, 1, 0) == ADVFS_E_OK);
	CHECK(advfs_upgrade_plan(&c.old, 0, false, &plan, log) == ADVFS_E_OK);
	CHECK(plan.enough);
	c.in_use = plan.old;
	c.nblk = plan.nblk;

	copy_of(image, c.path, sizeof(c.path));
	undo_name(undo, sizeof(undo));
	rec_free();
	CHECK(upgrade(c.path, undo, &sink, log, &state) == ADVFS_E_OK);
	CHECK(state == ADVFS_UPGRADE_DONE);
	CHECK(good5(c.path, &c.old, log));
	CHECK(!left(c.path));
	CHECK(advfs_undo_read(&u, undo) == ADVFS_E_OK);
	CHECK(u.n > 0);
	memcpy(&h, u.head.hdr, sizeof(h));
	all_there(c.path, ADVFS_R64(h.log_blk) * ADVFS_UPGRADE_BLK,
	    ADVFS_R64(h.log_blk_cnt) * ADVFS_UPGRADE_BLK);
	CHECK(ADVFS_R64(h.far_pos) != 0);
	check_order(ADVFS_R64(h.far_pos));
	advfs_undo_free(&u);
	(void)unlink(undo);

	/* One write of one sector goes to the main header, before that of the
	 * identifier */
	for (n = 0, c.at = rec.n; n < rec.n; n++)
		if (rec.w[n].pos == ADVFS5_HDR_POS) {
			CHECK(c.at == rec.n && rec.w[n].len == SECTOR);
			c.at = n;
		}
	CHECK(c.at < rec.n);
	c.fd = open(c.path, O_RDWR);
	CHECK(c.fd >= 0);
	if (nfail == 0) {
		for (n = 0; n <= rec.n; n++) {
			/* Most are alike */
			if (n > 8U && n + 12U < rec.n &&
			    !pick((unsigned int)rec.n / 40U + 1U))
				continue;
			make_state(&c, n, M_ALL);
			look(&c, n, M_ALL);
			make_state(&c, n, M_NONE);
			look(&c, n, M_NONE);
			for (i = 0; i < 2U * tries; i++) {
				const enum mode m = i % 2U == 0 ? M_SECTORS :
				    M_WRITES;

				/* Drives with sectors of 4 KiB, too */
				unit = i < tries ? SECTOR : 4096U;
				make_state(&c, n, m);
				look(&c, n, m);
				unit = SECTOR;
			}
		}
		CHECK(c.n4 > 0 && c.n5 > 0 && c.nagain > 0 && c.nstop > 0);
	}
	printf("%s: %zu writes, %u states of version 4 and %u of version 5, "
	    "%u upgraded again\n", image, rec.n, c.n4, c.n5, c.nagain);
	rec_free();
	close(c.fd);
	(void)unlink(c.path);
	advfs_dom_close(&c.old);
	advfs_upgrade_plan_free(&plan);
}

/* ------------------------------------------------------------------ */
/* The program                                                        */
/* ------------------------------------------------------------------ */

static char out[8192];

static int
prog(const char *cmdline, const char *path)
{
	char cmd[512];
	size_t n;
	FILE *fp;
	int st;

	snprintf(cmd, sizeof(cmd), "%s %s 2>&1", cmdline, path);
	fp = popen(cmd, "r");
	if (fp == NULL)
		return -1;
	n = fread(out, 1, sizeof(out) - 1U, fp);
	out[n] = '\0';
	st = pclose(fp);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* The block of the header, and the first one of the metadata of version 4 */
static void
get_pages(const char *path, uint8_t page[2][ADVFS_PGSZ])
{
	const int fd = open(path, O_RDONLY);

	CHECK(pread(fd, page[0], ADVFS_PGSZ, ADVFS5_HDR_POS) == ADVFS_PGSZ);
	CHECK(pread(fd, page[1], ADVFS_PGSZ, (off_t)ADVFS_UPGRADE_FIRST *
	    ADVFS_PGSZ) == ADVFS_PGSZ);
	close(fd);
}

/* What fsck_advfs says if the upgrade is not finished, and does */
static void
check_program(const char *path, bool clears)
{
	uint8_t a[2][ADVFS_PGSZ], b[2][ADVFS_PGSZ];

	get_pages(path, a);
	CHECK(prog(FSCK_PATH " -n", path) == 4);
	CHECK(strstr(out, "NOT CLEAN: the upgrade to version 5 has not") !=
	    NULL);
	get_pages(path, b);
	CHECK(memcmp(a, b, sizeof(a)) == 0);
	CHECK(prog(FSCK_PATH " -p", path) == 1);
	CHECK(strstr(out, "the upgrade to version 5 was finished") != NULL);
	get_pages(path, b);
	/* Only the identifier goes */
	memset(a[0] + MSFS_MAGIC_OFFSET, 0, 4);
	if (clears)
		memset(a[1], 0, ADVFS_PGSZ);
	CHECK(memcmp(a, b, sizeof(a)) == 0);
	CHECK(prog(FSCK_PATH " -n", path) == 0);
	CHECK(strstr(out, "upgrade") == NULL);
	CHECK(prog(FSCK_PATH " -p", path) == 0);
}

/* There and back with the options */
static void
test_options(const char *image)
{
	static const char *const wrong[] = {
		"-n -U", "-p -U", "-U u -R", "--upgrade -n -U", "--strict -R",
		"-S d -U", "-l 2m", "-l 2m -R", "-l 2 -U", "-l 100k -U",
		"-l 257m -U", "-l -2m -U", "-l 2mm -U",
	};
	char path[64], undo[80], cmd[256];
	size_t i;

	copy_of(image, path, sizeof(path));
	undo_name(undo, sizeof(undo));
	for (i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
		snprintf(cmd, sizeof(cmd), "%s %s %s", FSCK_PATH, wrong[i],
		    undo);
		CHECK(prog(cmd, path) == 16);
	}
	CHECK(access(undo, F_OK) != 0);

	snprintf(cmd, sizeof(cmd), "%s -U %s -l 4096k", FSCK_PATH, undo);
	CHECK(prog(cmd, path) == 1);
	CHECK(strstr(out, "has version 5 now") != NULL);
	CHECK(prog(cmd, path) == 8);
	CHECK(strstr(out, "has version 5 already") != NULL);
	CHECK(prog(FSCK_PATH " -n --strict", path) == 0);
	snprintf(cmd, sizeof(cmd), "%s -R %s", FSCK_PATH, undo);
	CHECK(prog(cmd, path) == 1);
	CHECK(prog(FSCK_PATH " -n --strict", path) == 0);
	CHECK(strstr(out, "directories") != NULL);	/* version 4 */

	/* The old file is in the way */
	snprintf(cmd, sizeof(cmd), "%s -U %s", FSCK_PATH, undo);
	CHECK(prog(cmd, path) == 8);
	CHECK(strstr(out, "still has version 4") != NULL);
	CHECK(strstr(out, "there is a file with this name already") != NULL);
	CHECK(strstr(out, "the undo file could not be written") != NULL);
	CHECK(prog(FSCK_PATH " -U none", path) == 1);
	CHECK(strstr(out, "Keep these 96 bytes") != NULL);
	snprintf(cmd, sizeof(cmd), "%s -R %s", FSCK_PATH, undo);
	CHECK(prog(cmd, path) == 8);
	CHECK(strstr(out, "The volume was not changed") != NULL);
	(void)unlink(undo);
	(void)unlink(path);
}

/* A healthy volume that cannot be upgraded: what its owner can do */
static void
test_way_out(const char *image)
{
	uint8_t a[2][ADVFS_PGSZ], b[2][ADVFS_PGSZ];
	advfs_domain_root_t dr;
	char path[64];
	int fd;

	copy_of("/dev/null", path, sizeof(path));
	CHECK(truncate(path, 4 << 20) == 0);
	CHECK(prog(MKFS_PATH " -F", path) == 0);
	get_pages(path, a);
	CHECK(prog(FSCK_PATH " -U none", path) == 8);
	CHECK(strstr(out, "KiB more are needed") != NULL);
	CHECK(strstr(out, "Way out: remove files") != NULL);
	get_pages(path, b);
	CHECK(memcmp(a, b, sizeof(a)) == 0);
	(void)unlink(path);

	/* One of two volumes */
	copy_of(image, path, sizeof(path));
	fd = open(path, O_RDWR);
	CHECK(pread(fd, &dr, sizeof(dr), ADVFS5_HDR_POS) ==
	    (ssize_t)sizeof(dr));
	dr.vd_count = ADVFS_W32(2);
	dr.crc32c = ADVFS_W32(advfs_crc32c(&dr,
	    offsetof(advfs_domain_root_t, crc32c)));
	put(fd, ADVFS5_HDR_POS, &dr, sizeof(dr));
	close(fd);
	get_pages(path, a);
	CHECK(prog(FSCK_PATH " -U none", path) == 8);
	CHECK(strstr(out, "several volumes cannot be upgraded") != NULL);
	CHECK(strstr(out, "Way out: make a new volume") != NULL);
	get_pages(path, b);
	CHECK(memcmp(a, b, sizeof(a)) == 0);
	(void)unlink(path);
}

static void
test_program(const char *image, FILE *log)
{
	const uint32_t id = ADVFS_W32(MSFS_MAGIC);
	uint8_t a[2][ADVFS_PGSZ], b[2][ADVFS_PGSZ];
	enum advfs_upgrade_state state;
	const struct wr *w;
	char path[64];
	uint32_t k;
	int fd;

	name = "fsck_advfs";
	/* k writes after that of the header are lost */
	for (k = 4; k > 0; k--) {
		copy_of(image, path, sizeof(path));
		rec_free();
		CHECK(upgrade(path, NULL, &sink, log, &state) == ADVFS_E_OK);
		if (state != ADVFS_UPGRADE_DONE)
			return;
		fd = open(path, O_RDWR);
		for (w = rec.w + rec.n - 1U; w >= rec.w + rec.n - k; w--)
			put(fd, w->pos, w->was, w->len);
		close(fd);
		check_program(path, true);
		(void)unlink(path);
	}
	rec_free();

	/* The header is damaged.  As long as a copy says that the upgrade is
	 * not finished, version 4 can have been in use since. */
	copy_of(image, path, sizeof(path));
	CHECK(upgrade(path, NULL, &sink, log, &state) == ADVFS_E_OK);
	fd = open(path, O_RDWR);
	for (w = rec.w + rec.n - 1U; w >= rec.w + rec.n - 4U; w--)
		put(fd, w->pos, w->was, w->len);
	flip(fd, ADVFS5_HDR_POS + 40U);
	get_pages(path, a);
	CHECK(prog(FSCK_PATH " -p", path) >= 4);
	CHECK(strstr(out, "fsck_advfs -R undo-file") != NULL);
	CHECK(prog(FSCK_PATH " -y", path) >= 4);
	get_pages(path, b);
	CHECK(memcmp(a, b, sizeof(a)) == 0);
	CHECK(pread(fd, a[0], SECTOR, ADVFS5_HDR_NEAR_POS) == (ssize_t)SECTOR);
	CHECK(memcmp(a[0], rec.w[rec.n - 6U].is, SECTOR) == 0);
	close(fd);
	rec_free();
	(void)unlink(path);

	/* A volume that never had version 4 has something at the place of the
	 * old metadata, which stays */
	copy_of("/dev/null", path, sizeof(path));
	CHECK(truncate(path, 64 << 20) == 0);
	CHECK(prog(MKFS_PATH " -F -x v5", path) == 0);
	fd = open(path, O_RDWR);
	put(fd, ADVFS5_HDR_POS + MSFS_MAGIC_OFFSET, &id, sizeof(id));
	close(fd);
	check_program(path, false);
	(void)unlink(path);
}

/* An upgrade that must not be finished, or not all of it */
static void
test_doubt(const char *image, FILE *log)
{
	uint8_t a[2][ADVFS_PGSZ], b[2][ADVFS_PGSZ];
	enum advfs_upgrade_state state;
	advfs5_hdr_t h;
	const struct wr *w;
	char path[64];
	uint32_t i;
	int fd;

	name = "an upgrade in doubt";
	for (i = 0; i < 3U; i++) {
		copy_of(image, path, sizeof(path));
		rec_free();
		CHECK(upgrade(path, NULL, &sink, log, &state) == ADVFS_E_OK);
		if (state != ADVFS_UPGRADE_DONE)
			return;
		fd = open(path, O_RDWR);
		for (w = rec.w + rec.n - 1U; w >= rec.w + rec.n - 4U; w--)
			put(fd, w->pos, w->was, w->len);
		if (i < 2U) {
			/* A feature that is not known here: nothing at all */
			memcpy(&h, rec.w[rec.n - 5U].is, sizeof(h));
			if (i == 0)
				h.ro_compat |= ADVFS_W64(1ULL << 63);
			else
				h.incompat |= ADVFS_W64(1ULL << 63);
			advfs5_hdr_seal(&h);
			put(fd, ADVFS5_HDR_POS, &h, sizeof(h));
		} else {
			/* An error: what is left of version 4 stays, as the
			 * bitmap can be wrong */
			for (w = rec.w; w->len != ADVFS_UPGRADE_BLK ||
			    w->is[0] == 0; w++)
				;
			flip(fd, w->pos + 100U);
		}
		close(fd);
		get_pages(path, a);
		CHECK((end_it(path, 0) == ADVFS_E_OK) == (i == 2U));
		get_pages(path, b);
		if (i == 2U)
			memset(a[0] + MSFS_MAGIC_OFFSET, 0, 4);
		CHECK(memcmp(a, b, sizeof(a)) == 0);
		(void)unlink(path);
	}
	rec_free();
}

/* ------------------------------------------------------------------ */
/* Things that go wrong                                               */
/* ------------------------------------------------------------------ */

/* A bit changes at a flush: nothing may be written after that */
static void
test_changed(const char *image, uint64_t pos, uint32_t epoch, FILE *log)
{
	enum advfs_upgrade_state state;
	char path[64], undo[80];
	uint8_t magic[4];
	int fd;

	copy_of(image, path, sizeof(path));
	undo_name(undo, sizeof(undo));
	rec_free();
	rec.victim = pos;
	rec.spoil_epoch = epoch;
	CHECK(upgrade(path, undo, &sink, log, &state) != ADVFS_E_OK);
	CHECK(rec.epoch >= epoch);
	CHECK(state == ADVFS_UPGRADE_OLD);
	fd = open(path, O_RDONLY);
	CHECK(advfs5_hdrs_kind(fd, advfs_io_posix_size(fd)) ==
	    ADVFS5_KIND_NO);
	/* Then the undo file is of no use */
	CHECK(access(undo, F_OK) != 0);
	/* No copy of the header is there, either */
	CHECK(pread(fd, magic, 4, ADVFS5_HDR_NEAR_POS) == 4);
	CHECK(memcmp(magic, "\0\0\0\0", 4) == 0);
	close(fd);
	(void)unlink(undo);
	(void)unlink(path);
}

/* The pages of the root folder are in the list */
static void
check_folder(const char *image, const advfs_undo_data_t *u)
{
	char path[256];
	char *paths[] = { path };
	advfs_file_t f;
	advfs_dom_t dom;
	bool found = false;
	size_t i;

	snprintf(path, sizeof(path), "%s", image);
	CHECK(advfs_dom_open(&dom, paths, 1, 0) == ADVFS_E_OK);
	CHECK(advfs_file_open(&dom, ADVFS_TAG_ROOT, &f) == ADVFS_E_OK);
	CHECK(f.map.nrun > 0);
	for (i = 0; i < u->n && f.map.nrun > 0; i++)
		found = found || u->page[i].page == f.map.run[0].blk;
	CHECK(found);
	advfs_file_close(&f);
	advfs_dom_close(&dom);
}

/* Copies of the header from an earlier try go before anything is written */
static void
test_twice(const char *image, FILE *log)
{
	enum advfs_upgrade_state state;
	char path[64];
	uint64_t far_pos;
	advfs5_hdr_t h;
	size_t n;
	int fd;

	copy_of(image, path, sizeof(path));
	rec_free();
	CHECK(upgrade(path, NULL, &sink, log, &state) == ADVFS_E_OK);
	/* Take back the header and all after it */
	fd = open(path, O_RDWR);
	for (n = rec.n; n > rec.n - 5U; n--)
		put(fd, rec.w[n - 1U].pos, rec.w[n - 1U].was,
		    rec.w[n - 1U].len);
	CHECK(pread(fd, &h, sizeof(h), ADVFS5_HDR_NEAR_POS) ==
	    (ssize_t)sizeof(h));
	CHECK(ADVFS_R32(h.flags) == ADVFS5_HDR_UPGRADING);
	far_pos = ADVFS_R64(h.far_pos);
	rec_free();
	rec.stop = 3;
	CHECK(upgrade(path, NULL, &sink, log, &state) != ADVFS_E_OK);
	CHECK(state == ADVFS_UPGRADE_OLD && rec.n == 2U);
	CHECK(rec.w[0].pos == far_pos && rec.w[1].pos == ADVFS5_HDR_NEAR_POS);
	CHECK(rec.epoch == 2U);
	CHECK(pread(fd, &h, sizeof(h), ADVFS5_HDR_NEAR_POS) ==
	    (ssize_t)sizeof(h) && h.magic == 0);
	CHECK(pread(fd, &h, sizeof(h), (off_t)far_pos) ==
	    (ssize_t)sizeof(h) && h.magic == 0);
	close(fd);
	rec_free();
	(void)unlink(path);
}

static void
test_errors(const char *image, FILE *log)
{
	enum advfs_upgrade_state state;
	char path[64], undo[80];
	uint64_t first = 0, last = 0;
	advfs_undo_data_t u;
	advfs5_hdr_t h;
	uint32_t flushes;
	size_t n, all;
	int fd;

	name = "errors";
	copy_of(image, path, sizeof(path));
	undo_name(undo, sizeof(undo));
	rec_free();
	CHECK(upgrade(path, undo, &sink, log, &state) == ADVFS_E_OK);
	if (state != ADVFS_UPGRADE_DONE)
		return;
	all = rec.n;
	flushes = rec.epoch;
	for (n = 0; n < rec.n; n++)
		if (rec.w[n].epoch == 0) {
			if (first == 0 && rec.w[n].len == ADVFS_UPGRADE_BLK)
				first = rec.w[n].pos;
			last = rec.w[n].pos;
		}

	/* The file is good, and any change of it is found */
	CHECK(advfs_undo_read(&u, undo) == ADVFS_E_OK);
	if (u.n == 0)
		return;
	check_folder(image, &u);
	/* A page of the old metadata, the two that are in the file */
	test_changed(image, (uint64_t)u.page[u.n - 1U].page * ADVFS_PGSZ + 100U,
	    1, log);
	test_changed(image, (uint64_t)u.page[0].page * ADVFS_PGSZ + 8191U, 1,
	    log);
	test_changed(image, (uint64_t)ADVFS_UPGRADE_FIRST * ADVFS_PGSZ + 8000U,
	    1, log);
	test_changed(image, (uint64_t)ADVFS_UPGRADE_SB * ADVFS_PGSZ + 8000U, 1,
	    log);
	/* Something new */
	test_changed(image, first + 4000U, 1, log);
	test_changed(image, last + 4000U, 1, log);
	/* Where the check does not look */
	memcpy(&h, u.head.hdr, sizeof(h));
	test_changed(image, ADVFS_R64(h.far_pos) + 40000U, 1, log);
	/* A copy of the header */
	test_changed(image, ADVFS_R64(h.far_pos) + 130U, 2, log);
	test_changed(image, ADVFS5_HDR_NEAR_POS + 1000U, 3, log);
	advfs_undo_free(&u);

	fd = open(undo, O_RDWR);
	for (n = 0; n < 40; n++) {
		const off_t at = n < 32U ? (off_t)n * 1027 :
		    lseek(fd, 0, SEEK_END) - (off_t)(n - 31U);

		flip(fd, (uint64_t)at);
		CHECK(advfs_undo_read(&u, undo) == ADVFS_E_CORRUPT);
		flip(fd, (uint64_t)at);
	}
	CHECK(advfs_undo_read(&u, undo) == ADVFS_E_OK);
	advfs_undo_free(&u);
	CHECK(ftruncate(fd, lseek(fd, 0, SEEK_END) - 8) == 0);
	CHECK(advfs_undo_read(&u, undo) == ADVFS_E_CORRUPT);
	CHECK(ftruncate(fd, 100) == 0);
	CHECK(advfs_undo_read(&u, undo) == ADVFS_E_CORRUPT);
	close(fd);

	/* One that is there is never written over, and then nothing is */
	(void)unlink(path);
	copy_of(image, path, sizeof(path));
	rec_free();
	CHECK(upgrade(path, undo, &sink, log, &state) != ADVFS_E_OK);
	CHECK(state == ADVFS_UPGRADE_OLD && rec.n == 0 && rec.epoch == 0);
	(void)unlink(undo);

	/* The drive refuses a write */
	for (n = 1; n <= all; n++) {
		if (n > 3 && n + 9U < all && n % 16U != 0)
			continue;
		(void)unlink(path);
		copy_of(image, path, sizeof(path));
		rec_free();
		rec.stop = n;
		CHECK(upgrade(path, NULL, &sink, log, &state) != ADVFS_E_OK);
		CHECK(state != ADVFS_UPGRADE_DONE);
		/* Behind the switch are the old block, two copies and the old
		 * identifier */
		CHECK((state == ADVFS_UPGRADE_OLD) == (n < all - 4U));
		CHECK((state == ADVFS_UPGRADE_NEW) == (n > all - 4U));
	}

	/* The last flush damages what was written, so only the check of the
	 * result can find it */
	(void)unlink(path);
	copy_of(image, path, sizeof(path));
	rec_free();
	rec.victim = ADVFS5_HDR_NEAR_POS + 20U;
	rec.spoil_epoch = flushes;
	CHECK(upgrade(path, NULL, &sink, log, &state) != ADVFS_E_OK);
	CHECK(state == ADVFS_UPGRADE_UNCHECKED);
	rec_free();
	(void)unlink(path);
}

int
main(int argc, char **argv)
{
	static const char *const usual[] = {
		IMAGES_DIR "/upgrade_old.img", IMAGES_DIR "/upgrade_names.img",
	};
	FILE *log = fopen("/dev/null", "w");
	uint32_t tries = 2;
	int c, i;

	setvbuf(stdout, NULL, _IOLBF, 0);
	while ((c = getopt(argc, argv, "vr:s:")) != -1) {
		if (c == 'v')
			log = stdout;
		else if (c == 'r')
			tries = (uint32_t)strtoul(optarg, NULL, 10);
		else if (c == 's')
			seed = (unsigned int)strtoul(optarg, NULL, 10);
		else
			return 2;
	}
	rnd = seed;
	if (log == NULL)
		return 1;
	for (i = optind; i < argc; i++)
		test_cuts(argv[i], tries, log);
	for (i = 0; i < 2 && optind == argc; i++)
		test_cuts(usual[i], tries, log);
	if (optind == argc) {
		test_errors(usual[0], log);
		test_twice(usual[0], log);
		test_program(usual[0], log);
		test_doubt(usual[0], log);
		test_options(usual[0]);
		test_way_out(usual[0]);
	}
	printf("test_upgrade_run: %d failed\n", nfail);
	return nfail != 0;
}
