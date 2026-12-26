/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_upgrade_run -- upgrade images to version 5, and cut the power at all
 * points.
 *
 *	test_upgrade_run [-s seed] [-r tries] [image...]
 *
 * All writes and flushes of an upgrade are kept.  A power cut leaves all
 * writes before the last flush, and any sectors of those after it.  Each such
 * state has to be a good volume of version 4 with all it had, or one of
 * version 5.
 */
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs5_check.h"
#include "advfs5_hdr.h"
#include "advfs_check.h"
#include "advfs_dom.h"
#include "advfs_io_posix.h"
#include "advfs_upgrade.h"
#include "advfs_upgrade_end.h"
#include "advfs_upgrade_run.h"
#include "advfs_upgrade_undo.h"

#ifndef IMAGES_DIR
#define IMAGES_DIR "../images"
#endif

#define SECTOR	512U

static int nfail;
static const char *name;	/* what is tested */
static unsigned int seed = 1, rnd;

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: %s: line %d: %s\n", name, __LINE__, #x);	\
		nfail++;						\
	}								\
} while (0)

/* True once in n times */
static bool
pick(unsigned int n)
{
	return (unsigned int)rand_r(&rnd) / 7U % n == 0;
}

/* ------------------------------------------------------------------ */
/* What the upgrade writes                                            */
/* ------------------------------------------------------------------ */

struct wr {
	uint64_t	 pos;
	size_t		 len;
	uint32_t	 epoch;		/* flushes before it */
	uint8_t		*is, *was;
};

static struct rec {
	int		 fd;
	struct wr	*w;
	size_t		 n;
	uint32_t	 epoch;
	/* For errors */
	size_t		 stop;		/* no write from this one on works, 0:
					 * all do */
	uint64_t	 victim;	/* a bit here is changed, 0: none ... */
	uint32_t	 spoil_epoch;	/* ... at this flush */
} rec;

static void
flip(int fd, uint64_t pos)
{
	uint8_t c;

	CHECK(pread(fd, &c, 1, (off_t)pos) == 1);
	c ^= 0x10U;
	CHECK(pwrite(fd, &c, 1, (off_t)pos) == 1);
}

static int
rec_write(void *ctx, uint64_t pos, const void *buf, size_t len)
{
	struct wr *w;

	(void)ctx;
	if (rec.stop != 0 && rec.n + 1U >= rec.stop)
		return ADVFS_E_IO;
	w = realloc(rec.w, (rec.n + 1U) * sizeof(*w));
	if (w == NULL)
		abort();
	rec.w = w;
	w += rec.n++;
	w->pos = pos;
	w->len = len;
	w->epoch = rec.epoch;
	w->is = malloc(len);
	w->was = malloc(len);
	if (w->is == NULL || w->was == NULL)
		abort();
	memcpy(w->is, buf, len);
	if (pread(rec.fd, w->was, len, (off_t)pos) != (ssize_t)len ||
	    pwrite(rec.fd, buf, len, (off_t)pos) != (ssize_t)len)
		return ADVFS_E_IO;
	return ADVFS_E_OK;
}

static int
rec_flush(void *ctx)
{
	(void)ctx;
	rec.epoch++;
	if (rec.victim != 0 && rec.epoch == rec.spoil_epoch)
		flip(rec.fd, rec.victim);
	return fsync(rec.fd) == 0 ? ADVFS_E_OK : ADVFS_E_IO;
}

static const struct advfs5_sink sink = { rec_write, rec_flush, NULL };

static void
rec_free(void)
{
	size_t i;

	for (i = 0; i < rec.n; i++) {
		free(rec.w[i].is);
		free(rec.w[i].was);
	}
	free(rec.w);
	memset(&rec, 0, sizeof(rec));
}

/* ------------------------------------------------------------------ */
/* Images                                                             */
/* ------------------------------------------------------------------ */

static char *
copy_of(const char *image, char *path, size_t size)
{
	char cmd[512];
	int fd;

	snprintf(path, size, "/tmp/test_upgrade_run.XXXXXX");
	fd = mkstemp(path);
	if (fd < 0)
		abort();
	close(fd);
	snprintf(cmd, sizeof(cmd), "cp --sparse=always '%s' %s", image, path);
	CHECK(system(cmd) == 0);
	return path;
}

static void
undo_name(char *path, size_t size)
{
	static unsigned int n;

	snprintf(path, size, "/tmp/test_upgrade_run.%ld.%u.undo",
	    (long)getpid(), n++);
}

static bool
clean4(advfs_dom_t *dom, FILE *log)
{
	const advfs_check_opt_t opt = { .out = log };
	advfs_check_res_t res;

	advfs_check(dom, &opt, &res);
	return res.nerr == 0 && res.nleak == 0 && res.nio == 0 && !res.fatal &&
	    !res.missing_vol;
}

/* An upgrade of the image at path */
static int
upgrade(char *path, const char *undo, const struct advfs5_sink *s, FILE *log,
    enum advfs_upgrade_state *state)
{
	const struct advfs_upgrade_how how = { .undo = undo, .sink = s };
	char *paths[] = { path };
	advfs_dom_t dom;
	int rc;

	*state = ADVFS_UPGRADE_OLD;
	rc = advfs_dom_open(&dom, paths, 1, ADVFS_DOM_RW);
	if (rc != ADVFS_E_OK)
		return rc;
	rec.fd = dom.vol[0].fd;
	rc = clean4(&dom, log) ? advfs_upgrade_run(&dom, &how, log, state) :
	    ADVFS_E_CORRUPT;
	advfs_dom_close(&dom);
	return rc;
}

/* Whether the volume at path has version 5 without any fault, and all that the
 * old one had */
static bool
good5(const char *path, advfs_dom_t *old, FILE *log)
{
	advfs5_check_res_t res;
	advfs5_dev_t v;
	advfs5_view_t fs;
	uint64_t ndiff = 1;
	bool ok;

	if (advfs5_vol_open(&v, path, false) != ADVFS_E_OK) {
		advfs5_vol_close(&v);
		return false;
	}
	ok = !v.hdrs.lost && advfs5_check(&v, 1, log, &res) == ADVFS_E_OK &&
	    res.nerr == 0 && res.nleak == 0 && res.nold == 0 && !res.replay;
	memset(&fs, 0, sizeof(fs));
	ok = ok && advfs5_fs_open(&fs, &v, 1) == ADVFS_E_OK &&
	    advfs_upgrade_compare(old, &fs, log, &ndiff) == ADVFS_E_OK &&
	    ndiff == 0;
	advfs5_fs_close(&fs);
	advfs5_vol_close(&v);
	return ok;
}

/* ------------------------------------------------------------------ */
/* Power cuts                                                         */
/* ------------------------------------------------------------------ */

struct cut {
	char		 path[64];
	int		 fd;
	advfs_dom_t	 old;		/* the image as it was */
	uint8_t		*in_use;	/* by version 4, a bit for each block */
	uint64_t	 nblk;
	size_t		 at;		/* the write that decides */
	FILE		*log;
	uint32_t	 n4, n5, nagain, nstop;
};

static void
put(int fd, uint64_t pos, const void *buf, size_t len)
{
	CHECK(pwrite(fd, buf, len, (off_t)pos) == (ssize_t)len);
}

enum mode { M_ALL, M_NONE, M_WRITES, M_SECTORS };

/* The first n writes were made, and those since the last flush can be lost */
static void
make_state(const struct cut *c, size_t n, enum mode mode)
{
	const uint32_t epoch = n > 0 ? rec.w[n - 1U].epoch : 0;
	const struct wr *w;
	size_t i, at;

	/* As it was: the first write to a place knows that */
	for (i = rec.n; i-- > 0; )
		put(c->fd, rec.w[i].pos, rec.w[i].was, rec.w[i].len);
	for (i = 0; i < n; i++) {
		w = &rec.w[i];
		if (w->epoch < epoch || mode == M_ALL)
			put(c->fd, w->pos, w->is, w->len);
		else if (mode == M_WRITES && pick(2))
			put(c->fd, w->pos, w->is, w->len);
		else if (mode == M_SECTORS)
			for (at = 0; at < w->len; at += SECTOR)
				if (pick(2))
					put(c->fd, w->pos + at, w->is + at,
					    SECTOR);
	}
}

/* No block that version 4 uses may be another one */
static bool
old_same(const struct cut *c)
{
	uint8_t a[ADVFS_UPGRADE_BLK], b[ADVFS_UPGRADE_BLK];
	const int fd = c->old.vol[0].fd;
	uint64_t i;

	for (i = 0; i < c->nblk; i++) {
		if ((c->in_use[i / 8U] >> i % 8U & 1U) == 0 ||
		    i == ADVFS5_HDR_NEAR_POS / ADVFS_UPGRADE_BLK)
			continue;
		if (pread(fd, a, sizeof(a), (off_t)(i * sizeof(a))) !=
		    (ssize_t)sizeof(a) || pread(c->fd, b, sizeof(b),
		    (off_t)(i * sizeof(b))) != (ssize_t)sizeof(b) ||
		    memcmp(a, b, sizeof(a)) != 0)
			return false;
	}
	return true;
}

/* Finish the upgrade.  Only the first stop - 1 writes work, 0: all do. */
static int
end_it(const char *path, size_t stop)
{
	const struct rec keep = rec;
	advfs5_dev_t v;
	int rc;

	rc = advfs5_vol_open(&v, path, true);
	if (rc == ADVFS_E_OK) {
		memset(&rec, 0, sizeof(rec));
		rec.fd = v.fd;
		rec.stop = stop;
		v.sink = &sink;
		rc = advfs_upgrade_end(&v, 1, 0);
		/* Neither the header nor the log */
		while (rec.n > 0) {
			rec.n--;
			CHECK(rec.w[rec.n].pos >= ADVFS5_HDR_POS + SECTOR);
			CHECK(rec.w[rec.n].len <= ADVFS_PGSZ);
			free(rec.w[rec.n].is);
			free(rec.w[rec.n].was);
		}
		free(rec.w);
	}
	rec = keep;
	advfs5_vol_close(&v);
	return rc;
}

static bool
left(const char *path)
{
	advfs5_dev_t v;
	bool res;

	CHECK(advfs5_vol_open(&v, path, false) == ADVFS_E_OK);
	res = advfs_upgrade_left(&v);
	/* It is the last thing that goes */
	if (!res) {
		uint8_t buf[ADVFS_PGSZ];
		uint32_t i, sum = 0;

		CHECK(advfs5_hdrs_same(&v.hdrs));
		CHECK(pread(v.fd, buf, sizeof(buf), (off_t)ADVFS_UPGRADE_FIRST *
		    ADVFS_PGSZ) == (ssize_t)sizeof(buf));
		for (i = 0; i < sizeof(buf); i++)
			sum |= buf[i];
		CHECK(sum == 0);
	}
	advfs5_vol_close(&v);
	return res;
}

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
			for (i = 0; i < tries; i++) {
				const enum mode m = i % 2U == 0 ? M_SECTORS :
				    M_WRITES;

				make_state(&c, n, m);
				look(&c, n, m);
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

static void
test_program(const char *image, FILE *log)
{
	const uint32_t id = ADVFS_W32(MSFS_MAGIC);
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
	/* No copy of the header was made, either */
	CHECK(pread(fd, magic, 4, ADVFS5_HDR_NEAR_POS) == 4);
	CHECK(epoch > 1U || memcmp(magic, "\0\0\0\0", 4) == 0);
	close(fd);
	(void)unlink(undo);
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
		test_program(usual[0], log);
		test_doubt(usual[0], log);
	}
	printf("test_upgrade_run: %d failed\n", nfail);
	return nfail != 0;
}
