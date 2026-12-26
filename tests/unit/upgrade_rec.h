/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * upgrade_rec.h -- upgrade an image, keep all that is written, and make the
 * states that a power cut can leave.  For test_upgrade_run.c and
 * test_upgrade_back.c.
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
#include "advfs_jrnl.h"
#include "advfs_upgrade.h"
#include "advfs_upgrade_back.h"
#include "advfs_upgrade_end.h"
#include "advfs_upgrade_restore.h"
#include "advfs_upgrade_run.h"
#include "advfs_upgrade_undo.h"

#ifndef IMAGES_DIR
#define IMAGES_DIR "../images"
#endif

#define SECTOR	512U

static int nfail;
static const char *name;	/* what is tested */
static unsigned int seed = 1, rnd;
static uint32_t unit = SECTOR;	/* what the drive writes as a whole */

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
	    advfs5_check_nothing(&res);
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
	size_t i, at, len;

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
			for (at = 0; at < w->len; at += len) {
				/* A write can start inside of a sector */
				len = unit - (size_t)((w->pos + at) % unit);
				if (len > w->len - at)
					len = w->len - at;
				if (pick(2))
					put(c->fd, w->pos + at, w->is + at,
					    len);
			}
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
