/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_upgrade_back -- take back an upgrade to version 5
 *
 *	test_upgrade_back [-s seed] [image]
 *
 * From each state that an upgrade can leave there has to be a way back, also if
 * the power fails on it.  And there must be none as soon as anything else has
 * written to the volume.
 */
#include "upgrade_rec.h"

/* Where the copies of the header and the ends of the log are */
static uint64_t place[4];

static bool blind;	/* the header cannot be read */
static char *text;
static size_t text_len;

/* The way back, with its writes kept */
static int
back(char *path, const char *undo, enum advfs_back_state *state)
{
	const struct advfs_back_how how = {
		.undo = undo, .sink = &sink, .sector = unit, .blind = blind,
	};
	FILE *out;
	int rc;

	free(text);
	text = NULL;
	out = open_memstream(&text, &text_len);
	if (out == NULL)
		abort();
	rec_free();
	rec.fd = open(path, O_RDWR);
	rc = advfs_upgrade_back(path, &how, out, state);
	close(rec.fd);
	fclose(out);
	return rc;
}

/* The volume has version 4 with all it had, and nothing is left of the try */
static bool
good4(const struct cut *c)
{
	char *paths[] = { (char *)(uintptr_t)c->path };
	advfs_dom_t dom;
	advfs5_hdr_t h;
	uint32_t i;
	bool ok;

	for (i = 0; i < 4U; i++) {
		CHECK(pread(c->fd, &h, sizeof(h), (off_t)place[i]) ==
		    (ssize_t)sizeof(h));
		CHECK(h.magic == 0);
	}
	if (advfs_dom_open(&dom, paths, 1, 0) != ADVFS_E_OK)
		return false;
	ok = clean4(&dom, c->log);
	advfs_dom_close(&dom);
	return ok && old_same(c);
}

/* It works, and then there is nothing more to do */
static void
goes_back(struct cut *c, const char *undo)
{
	enum advfs_back_state state;

	const int rc = back(c->path, undo, &state);

	if (rc != ADVFS_E_OK)
		printf("  error %d: %s", rc, text);
	CHECK(rc == ADVFS_E_OK);
	/* Nothing to do is only said if nothing was written */
	CHECK(state == (rec.n > 0 ? ADVFS_BACK_OLD : ADVFS_BACK_NOTHING));
	CHECK(good4(c));
	CHECK(back(c->path, undo, &state) == ADVFS_E_OK);
	CHECK(state == ADVFS_BACK_NOTHING && rec.n == 0);
	CHECK(strstr(text, "has version 4 already") != NULL);
}

/* There is no way back, and nothing is written */
static void
refused(struct cut *c, const char *undo, const char *why)
{
	enum advfs_back_state state;

	CHECK(back(c->path, undo, &state) == ADVFS_E_CORRUPT);
	CHECK(state == ADVFS_BACK_NOTHING && rec.n == 0);
	CHECK(strstr(text, why) != NULL);
	if (strstr(text, why) == NULL)
		printf("  not \"%s\" but: %s", why, text);
}

/* The writes of the upgrade, while rec has others */
static struct rec up;

static void
use(struct rec *r)
{
	rec = *r;
	memset(r, 0, sizeof(*r));
}

static void
drop(struct rec *r)
{
	rec_free();
	use(r);
}

/* After n writes of the upgrade */
static void
upgrade_state(struct cut *c, size_t n, enum mode mode)
{
	drop(&up);
	make_state(c, n, mode);
	up = rec;
	memset(&rec, 0, sizeof(rec));
}

static void
test_interrupted(struct cut *c, const char *undo)
{
	size_t n;

	name = "an upgrade that was interrupted";
	for (n = 0; n <= up.n; n++) {
		if (n > 4U && n + 9U < up.n && !pick(8))
			continue;
		upgrade_state(c, n, M_ALL);
		goes_back(c, undo);
		upgrade_state(c, n, M_SECTORS);
		goes_back(c, undo);
	}

	/* Also when it was finished later */
	upgrade_state(c, c->at + 1U, M_ALL);
	CHECK(left(c->path));
	CHECK(end_it(c->path, 0) == ADVFS_E_OK);
	CHECK(!left(c->path));
	goes_back(c, undo);
}

static bool
is_marked(const struct wr *w, uint64_t pos)
{
	advfs5_hdr_t h;

	if (w->pos != pos || w->len < sizeof(h))
		return false;
	memcpy(&h, w->is, sizeof(h));
	return advfs5_hdr_check(&h, pos) == ADVFS5_HDR_UNFINISHED;
}

/* The power fails on the way back */
static void
test_cuts(struct cut *c, const char *undo)
{
	enum advfs_back_state state;
	struct rec down;
	enum advfs5_kind kind;
	uint32_t n4 = 0, n5 = 0;
	size_t n;
	int m;

	name = "a cut on the way back";
	upgrade_state(c, up.n, M_ALL);
	CHECK(back(c->path, undo, &state) == ADVFS_E_OK);
	/* With a torn header, neither copy may say that all is well.  The near
	 * one leads to the other. */
	for (n = 0; n < rec.n && rec.w[n].pos != ADVFS5_HDR_POS; n++)
		;
	CHECK(n > 1U && n < rec.n);
	if (n > 1U && n < rec.n) {
		CHECK(is_marked(&rec.w[n - 2U], place[1]));
		CHECK(is_marked(&rec.w[n - 1U], place[0]));
	}
	down = rec;
	memset(&rec, 0, sizeof(rec));
	for (n = 0; n <= down.n; n++) {
		for (m = 0; m < 6; m++) {
			upgrade_state(c, up.n, M_ALL);
			use(&down);
			make_state(c, n, m == 0 ? M_ALL : m == 1 ? M_NONE :
			    M_SECTORS);
			down = rec;
			memset(&rec, 0, sizeof(rec));
			kind = advfs5_hdrs_kind(c->fd,
			    advfs_io_posix_size(c->fd));
			if (kind == ADVFS5_KIND_YES) {
				n5++;
				CHECK(good5(c->path, &c->old, c->log));
				/* Forward again, and back after that */
				if (left(c->path) && m % 2 == 0)
					CHECK(end_it(c->path, 0) ==
					    ADVFS_E_OK);
				CHECK(good5(c->path, &c->old, c->log));
			} else {
				n4++;
				CHECK(kind == ADVFS5_KIND_NO);
				CHECK(old_same(c));
			}
			goes_back(c, undo);
		}
	}
	CHECK(n4 > 0 && n5 > 0);
	rec_free();
	use(&down);
	rec_free();
}

static void
spoil(struct cut *c, uint64_t pos, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		flip(c->fd, pos + i);
}

/* The write of the sector that decides was not done as a whole */
static void
test_torn(struct cut *c, const char *undo)
{
	const uint64_t first = (uint64_t)ADVFS_UPGRADE_FIRST * ADVFS_PGSZ;
	static const uint8_t zero[1024];
	uint8_t old[ADVFS_PGSZ];
	const struct wr *w;
	uint32_t i;

	name = "a torn header";
	for (i = 0; i < 4U; i++) {
		/* The header itself, or the identifier on a drive with larger
		 * sectors, which has the header in it */
		upgrade_state(c, i % 2U == 0 ? c->at + 1U : up.n, M_ALL);
		w = up.w + c->at;
		if (i < 2U)
			spoil(c, ADVFS5_HDR_POS, SECTOR);
		else
			put(c->fd, w->pos + 256U, w->was + 256U, 256U);
		goes_back(c, undo);

		/* The same, and then a cut on the way back, in the middle of
		 * the first page */
		upgrade_state(c, c->at + 1U, M_ALL);
		spoil(c, ADVFS5_HDR_POS, SECTOR);
		put(c->fd, first + 512U * i, zero, 1024U);
		goes_back(c, undo);

		upgrade_state(c, i % 2U == 0 ? c->at + 1U : up.n, M_ALL);
		spoil(c, ADVFS5_HDR_POS, SECTOR);
		spoil(c, first + 77U, 1);
		refused(c, undo, "the first page of the metadata");

		upgrade_state(c, i % 2U == 0 ? c->at + 1U : up.n, M_ALL);
		spoil(c, ADVFS5_HDR_POS, SECTOR);
		spoil(c, ADVFS5_HDR_POS + 7000U, 1);
		refused(c, undo, "the superblock is not");
		spoil(c, ADVFS5_HDR_POS + 7000U, 1);
	}

	/* A larger sector takes more with it, the identifier too */
	for (i = 0; i < 4U; i++) {
		upgrade_state(c, i % 2U == 0 ? c->at + 1U : up.n, M_ALL);
		spoil(c, ADVFS5_HDR_POS, 4096);
		if (unit == 4096U) {
			goes_back(c, undo);
			continue;
		}
		refused(c, undo, "the superblock is not");
		spoil(c, ADVFS5_HDR_POS, 4096);
	}
	if (unit == 4096U)
		return;

	/* The identifier is gone, but not the old metadata: the upgrade never
	 * leaves that */
	upgrade_state(c, up.n, M_ALL);
	CHECK(pread(c->old.vol[0].fd, old, sizeof(old), (off_t)first) ==
	    (ssize_t)sizeof(old));
	put(c->fd, first, old, sizeof(old));
	spoil(c, ADVFS5_HDR_POS, SECTOR);
	refused(c, undo, "the first page of the metadata");
}

/* The header cannot be read until it is written, and the power fails */
static void
test_blind(struct cut *c, const char *undo)
{
	enum advfs_back_state state;
	struct rec down;
	size_t n, at = 0;
	int m;

	name = "a header that cannot be read";
	upgrade_state(c, up.n, M_ALL);
	blind = true;
	CHECK(back(c->path, undo, &state) == ADVFS_E_OK);
	CHECK(state == ADVFS_BACK_OLD && good4(c));
	down = rec;
	memset(&rec, 0, sizeof(rec));
	for (n = 0; n < down.n; n++)
		if (down.w[n].pos == ADVFS5_HDR_POS)
			at = n;
	CHECK(at > 0 && down.w[at].len == 4096U);
	for (n = 0; n <= down.n; n++) {
		for (m = 0; m < 4; m++) {
			upgrade_state(c, up.n, M_ALL);
			use(&down);
			make_state(c, n, m == 0 ? M_ALL : M_SECTORS);
			down = rec;
			memset(&rec, 0, sizeof(rec));
			blind = n <= at;
			CHECK(back(c->path, undo, &state) == ADVFS_E_OK);
			CHECK(state == (rec.n > 0 ? ADVFS_BACK_OLD :
			    ADVFS_BACK_NOTHING) && good4(c));
			blind = false;
			goes_back(c, undo);
		}
	}
	rec_free();
	use(&down);
	rec_free();
}

/* Give the first page of a file to block blk of volume 1, with what is there */
static bool
move_file(advfs_dom_t *dom, uint32_t blk)
{
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_file_t f;
	advfs_run_t r;
	uint32_t num;
	bool ok = false;

	for (num = ADVFS_TAG_ROOT + 1U; num < 1000U && !ok; num++) {
		if (advfs_file_open(dom, num, &f) != ADVFS_E_OK)
			continue;
		ok = S_ISREG(f.attr.mode) && f.has_attr && f.map.nrun == 1U &&
		    f.map.run[0].cnt == 1U && f.map.run[0].idx == 0 &&
		    f.map.run[0].cell.page == f.cell.page &&
		    f.map.run[0].cell.cell == f.cell.cell;
		if (ok)
			r = f.map.run[0];
		advfs_file_close(&f);
	}
	if (!ok || advfs_rsv_read(dom, 1, ADVFS_RSV_BMT, r.cell.page, &pg) !=
	    ADVFS_E_OK)
		return false;
	xr = advfs_rec_find(&pg.bsMCA[r.cell.cell], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	if (xr == NULL || ADVFS_R32(xr->firstXtnt.bsXA[0].vdBlk) != r.blk)
		return false;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(blk);
	return advfs_rsv_write(dom, 1, ADVFS_RSV_BMT, r.cell.page, &pg) ==
	    ADVFS_E_OK &&
	    advfs_sbm_modify(dom, 1, r.blk, 1, false) == ADVFS_E_OK &&
	    advfs_sbm_modify(dom, 1, blk, 1, true) == ADVFS_E_OK &&
	    advfs_dom_commit(dom) == ADVFS_E_OK;
}

/* The upgrade stopped before the header, version 4 went on, and a file has a
 * block that the upgrade has written to.  That is a block of the file now,
 * whatever it has. */
static void
test_taken(struct cut *c, const char *undo)
{
	uint8_t was[ADVFS_PGSZ], is[ADVFS_PGSZ];
	static const uint8_t zero[ADVFS_UPGRADE_BLK];
	char path[64], *paths[] = { path };
	enum advfs_back_state state;
	advfs_dom_t dom;
	uint64_t pos;
	uint32_t i;
	int fd;

	name = "a block that a file has taken";
	for (i = 1; i < 5U; i++) {
		pos = place[i % 4U] / ADVFS_PGSZ * ADVFS_PGSZ;
		/* Next to the far copy, which is cleared then */
		if (i == 4U)
			pos = place[1] / ADVFS_PGSZ * ADVFS_PGSZ + ADVFS_PGSZ;
		upgrade_state(c, c->at, M_ALL);
		copy_of(c->path, path, sizeof(path));
		fd = open(path, O_RDONLY);
		CHECK(advfs_dom_open(&dom, paths, 1, ADVFS_DOM_RW) ==
		    ADVFS_E_OK);
		CHECK(move_file(&dom, (uint32_t)(pos / ADVFS_PGSZ)));
		advfs_dom_close(&dom);
		CHECK(pread(fd, was, sizeof(was), (off_t)pos) ==
		    (ssize_t)sizeof(was));
		CHECK(back(path, undo, &state) == ADVFS_E_OK);
		CHECK(state == ADVFS_BACK_OLD && rec.n > 0);
		CHECK(pread(fd, is, sizeof(is), (off_t)pos) ==
		    (ssize_t)sizeof(is));
		CHECK(memcmp(was, is, sizeof(is)) == 0);
		if (i == 4U)
			CHECK(pread(fd, is, sizeof(zero), (off_t)place[1]) ==
			    (ssize_t)sizeof(zero) &&
			    memcmp(is, zero, sizeof(zero)) == 0);
		CHECK(advfs_dom_open(&dom, paths, 1, 0) == ADVFS_E_OK);
		CHECK(clean4(&dom, c->log));
		advfs_dom_close(&dom);
		close(fd);
		(void)unlink(path);
	}
}

static void
test_refused(struct cut *c, const char *image, const char *undo)
{
	enum advfs_upgrade_state state;
	advfs_undo_data_t u;
	char other[80], path[64];
	advfs5_hdr_t h;
	uint64_t log;
	size_t i;

	name = "a volume that was written to";
	CHECK(advfs_undo_read(&u, undo) == ADVFS_E_OK);
	memcpy(&h, u.head.hdr, sizeof(h));
	log = ADVFS_R64(h.log_blk) * ADVFS_UPGRADE_BLK;
	for (i = 0; i < u.n; i += 1U + u.n / 16U) {
		upgrade_state(c, up.n, M_ALL);
		spoil(c, (uint64_t)u.page[i].page * ADVFS_PGSZ + i % 8192U, 1);
		refused(c, undo, "something has written to the volume");
		spoil(c, (uint64_t)u.page[i].page * ADVFS_PGSZ + i % 8192U, 1);
	}
	/* Both anchors, and what is behind their contents */
	for (i = 0; i < 4U; i++) {
		upgrade_state(c, up.n, M_ALL);
		spoil(c, log + (i % 2U == 0 ? 0 : (ADVFS_R64(h.log_blk_cnt) -
		    1U) * ADVFS_UPGRADE_BLK) + (i < 2U ? 20U : 4095U), 1);
		refused(c, undo, "mounted to write");
	}
	/* The header with a right checksum, but another generation */
	upgrade_state(c, up.n, M_ALL);
	h.generation = ADVFS_W64(ADVFS_R64(h.generation) + 1U);
	advfs5_hdr_seal(&h);
	put(c->fd, ADVFS5_HDR_POS, &h, sizeof(h));
	refused(c, undo, "not of this volume");
	advfs_undo_free(&u);

	/* The same volume, but another upgrade of it */
	name = "another undo file";
	copy_of(image, path, sizeof(path));
	undo_name(other, sizeof(other));
	CHECK(upgrade(path, other, NULL, c->log, &state) == ADVFS_E_OK);
	upgrade_state(c, up.n, M_ALL);
	refused(c, other, "not of this volume");
	(void)unlink(path);

	/* A volume of version 4 with another superblock */
	upgrade_state(c, 0, M_ALL);
	spoil(c, ADVFS5_HDR_POS + 100U, 1);
	refused(c, undo, "not of this volume");

	upgrade_state(c, up.n, M_ALL);
	CHECK(ftruncate(c->fd, lseek(c->fd, 0, SEEK_END) + 4096) == 0);
	refused(c, undo, "another size");
	CHECK(ftruncate(c->fd, lseek(c->fd, 0, SEEK_END) - 4096) == 0);

	CHECK(truncate(other, 32000) == 0);
	refused(c, other, "no good undo file");
	(void)unlink(other);
}

/* Version 4 has a leak, so it is not certain which blocks it does not use.  Then
 * nothing is cleared, and it must not look as if there was nothing. */
static void
test_not_sure(struct cut *c, const char *undo)
{
	enum advfs_back_state state;
	char *paths[] = { c->path };
	advfs_dom_t dom;
	int leak;

	name = "what is left is not known";
	upgrade_state(c, 0, M_ALL);
	for (leak = 1; leak >= 0; leak--) {
		CHECK(advfs_dom_open(&dom, paths, 1, ADVFS_DOM_RW) ==
		    ADVFS_E_OK);
		CHECK(advfs_sbm_modify(&dom, 1, dom.vol[0].pgs - 1U, 1,
		    leak == 1) == ADVFS_E_OK);
		CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(back(c->path, undo, &state) == ADVFS_E_OK);
		CHECK(rec.n == 0 && state == (leak == 1 ? ADVFS_BACK_OLD :
		    ADVFS_BACK_NOTHING));
		CHECK((strstr(text, "can be left in free blocks") != NULL) ==
		    (leak == 1));
	}
}

/* A write fails.  It can be tried again. */
static void
test_errors(struct cut *c, const char *undo)
{
	const struct advfs_back_how how = { .undo = undo, .sink = &sink };
	FILE *null = fopen("/dev/null", "w");
	enum advfs_back_state state;
	size_t n, all;

	name = "a write that fails";
	upgrade_state(c, up.n, M_ALL);
	goes_back(c, undo);
	upgrade_state(c, up.n, M_ALL);
	CHECK(back(c->path, undo, &state) == ADVFS_E_OK);
	all = rec.n;
	CHECK(all > 0);
	for (n = 1; n <= all; n++) {
		upgrade_state(c, up.n, M_ALL);
		rec_free();
		rec.fd = c->fd;
		rec.stop = n;
		CHECK(advfs_upgrade_back(c->path, &how, null, &state) !=
		    ADVFS_E_OK);
		CHECK(state == ADVFS_BACK_UNSURE);
		goes_back(c, undo);
	}

	/* The last flush damages the old metadata */
	upgrade_state(c, up.n, M_ALL);
	CHECK(back(c->path, undo, &state) == ADVFS_E_OK);
	n = rec.epoch;
	upgrade_state(c, up.n, M_ALL);
	rec_free();
	rec.fd = c->fd;
	rec.victim = (uint64_t)ADVFS_UPGRADE_FIRST * ADVFS_PGSZ + 100U;
	rec.spoil_epoch = (uint32_t)n;
	CHECK(advfs_upgrade_back(c->path, &how, null, &state) != ADVFS_E_OK);
	CHECK(state == ADVFS_BACK_UNCHECKED);
	fclose(null);
}

/* ------------------------------------------------------------------ */
/* Without the undo file                                              */
/* ------------------------------------------------------------------ */

/* Write the header again, with the writes kept */
static int
restore(char *path, bool write, enum advfs_restore_state *state)
{
	const struct advfs_restore_how how = {
		.write = write, .sink = &sink, .blind = blind,
	};
	const size_t stop = rec.stop;
	FILE *out;
	int rc;

	free(text);
	text = NULL;
	out = open_memstream(&text, &text_len);
	if (out == NULL)
		abort();
	rec_free();
	rec.stop = stop;
	rec.fd = open(path, O_RDWR);
	rc = advfs_upgrade_restore(path, &how, out, state);
	close(rec.fd);
	fclose(out);
	return rc;
}

/* The upgrade got to clearing the first page of the metadata, and not to the
 * copy near the header */
static size_t
cleared(const struct cut *c)
{
	return c->at + 2U;
}

/* It works, and the header is the one of the upgrade: so -R works, too */
static void
restores(struct cut *c, const char *undo)
{
	enum advfs_restore_state state;
	uint8_t hdr[SECTOR];

	CHECK(restore(c->path, false, &state) == ADVFS_E_OK);
	CHECK(state == ADVFS_RESTORE_NOTHING && rec.n == 0);
	CHECK(restore(c->path, true, &state) == ADVFS_E_OK);
	CHECK(state == ADVFS_RESTORE_DONE);
	CHECK(pread(c->fd, hdr, SECTOR, ADVFS5_HDR_POS) == (ssize_t)SECTOR);
	CHECK(memcmp(hdr, up.w[c->at].is, SECTOR) == 0);
	CHECK(good5(c->path, &c->old, c->log));
	CHECK(!left(c->path));
	blind = false;
	goes_back(c, undo);
}

/* No header is written */
static void
stays(struct cut *c, const char *why)
{
	enum advfs_restore_state state;

	CHECK(restore(c->path, true, &state) == ADVFS_E_CORRUPT);
	CHECK(state == ADVFS_RESTORE_NOTHING && rec.n == 0);
	CHECK(strstr(text, why) != NULL);
	if (strstr(text, why) == NULL)
		printf("  not \"%s\" but: %s", why, text);
}

/* The header is damaged after each write of the upgrade */
static void
test_restore(struct cut *c, const char *undo)
{
	enum advfs_restore_state state;
	uint32_t yes = 0, not = 0;
	size_t n;
	int m;

	name = "a damaged header without the undo file";
	for (n = c->at - 2U; n <= up.n; n++) {
		for (m = 0; m < 12; m++) {
			upgrade_state(c, n, m < 2 ? M_ALL : M_SECTORS);
			blind = m % 2 == 1;
			spoil(c, ADVFS5_HDR_POS, SECTOR);
			if (restore(c->path, false, &state) == ADVFS_E_OK) {
				CHECK(n >= cleared(c) && n < up.n);
				restores(c, undo);
				yes++;
			} else {
				CHECK(m > 1 || n < cleared(c) ||
				    n > cleared(c) + 1U);
				CHECK(restore(c->path, true, &state) ==
				    ADVFS_E_CORRUPT);
				CHECK(state == ADVFS_RESTORE_NOTHING &&
				    rec.n == 0);
				not++;
			}
			blind = false;
		}
	}
	CHECK(yes > 0 && not > 0);

	/* Version 4, and version 5 with a good header */
	upgrade_state(c, c->at, M_ALL);
	stays(c, "the volume has version 4");
	upgrade_state(c, cleared(c), M_ALL);
	stays(c, "it is not damaged");
}

/* Each condition */
static void
test_proof(struct cut *c)
{
	static const uint8_t zero[4];
	const uint64_t first = (uint64_t)ADVFS_UPGRADE_FIRST * ADVFS_PGSZ;
	const struct {
		uint64_t	 pos;
		const char	*why;
	} t[] = {
		{ first + 8191U, "is still there" },
		{ ADVFS5_HDR_NEAR_POS + 60U, "is not one of an upgrade" },
		{ ADVFS5_HDR_NEAR_POS + 4095U, "is not as an upgrade" },
		{ place[1] + 60U, "are not equal" },
		{ place[1] + 4095U, "are not equal" },
		{ ADVFS5_HDR_POS + MSFS_MAGIC_OFFSET, "the identifier of" },
		{ place[2] + 20U, "the log is not the empty one" },
		{ place[3] + 4095U, "the log is not the empty one" },
		{ 0, "the volume has errors with it" },
	};
	uint64_t cells = 0;
	advfs5_hdr_t h;
	size_t i;

	name = "the proof before the header is written";
	for (i = 0; i < up.n && cells == 0; i++)
		if (up.w[i].len == ADVFS_UPGRADE_BLK && up.w[i].is[0] != 0)
			cells = up.w[i].pos;
	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		upgrade_state(c, cleared(c), M_ALL);
		spoil(c, ADVFS5_HDR_POS, SECTOR);
		spoil(c, t[i].pos != 0 ? t[i].pos : cells + 100U, 1);
		stays(c, t[i].why);
	}
	/* A feature that is not known here */
	upgrade_state(c, cleared(c), M_ALL);
	spoil(c, ADVFS5_HDR_POS, SECTOR);
	memcpy(&h, up.w[c->at - 1U].is, sizeof(h));
	h.ro_compat |= ADVFS_W64(1ULL << 63);
	advfs5_hdr_seal(&h);
	put(c->fd, ADVFS5_HDR_NEAR_POS, &h, sizeof(h));
	stays(c, "does not write");
	/* The identifier was cleared, so the upgrade was finished */
	upgrade_state(c, cleared(c), M_ALL);
	spoil(c, ADVFS5_HDR_POS, SECTOR);
	put(c->fd, ADVFS5_HDR_POS + MSFS_MAGIC_OFFSET, zero, sizeof(zero));
	stays(c, "the identifier of");
}

/* The power fails again, or a write */
static void
test_restore_cuts(struct cut *c, const char *undo)
{
	enum advfs_restore_state state;
	struct rec down;
	size_t n;
	int m, b;

	name = "a cut while the header is written again";
	for (b = 0; b < 2; b++) {
		upgrade_state(c, cleared(c), M_ALL);
		spoil(c, ADVFS5_HDR_POS, SECTOR);
		blind = b == 1;
		CHECK(restore(c->path, true, &state) == ADVFS_E_OK);
		down = rec;
		memset(&rec, 0, sizeof(rec));
		CHECK(down.n > 3U && down.w[0].pos == ADVFS5_HDR_POS &&
		    down.w[1].epoch == 1U);
		CHECK(down.w[0].len == (blind ? 4096U : SECTOR));
		for (n = 0; n <= down.n; n++) {
			for (m = 0; m < 4; m++) {
				upgrade_state(c, cleared(c), M_ALL);
				use(&down);
				make_state(c, n, m == 0 ? M_ALL : M_SECTORS);
				down = rec;
				memset(&rec, 0, sizeof(rec));
				if (n == 0 || (n == 1U && m > 0 &&
				    advfs5_hdrs_kind(c->fd,
				    advfs_io_posix_size(c->fd)) !=
				    ADVFS5_KIND_YES)) {
					blind = b == 1;
					restores(c, undo);
					continue;
				}
				blind = false;
				CHECK(good5(c->path, &c->old, c->log));
				if (left(c->path))
					CHECK(end_it(c->path, 0) ==
					    ADVFS_E_OK);
				CHECK(good5(c->path, &c->old, c->log));
				goes_back(c, undo);
			}
		}
		for (n = 1; n <= down.n; n++) {
			upgrade_state(c, cleared(c), M_ALL);
			spoil(c, ADVFS5_HDR_POS, SECTOR);
			rec.stop = n;
			blind = b == 1;
			CHECK(restore(c->path, true, &state) != ADVFS_E_OK);
			CHECK(state == (n == 1U ? ADVFS_RESTORE_UNSURE :
			    ADVFS_RESTORE_NEW));
		}
		blind = false;
		rec_free();
		use(&down);
		rec_free();
	}
}

/* Version 4 went on after an upgrade that was cut: a repair clears the copy */
static void
test_forget(struct cut *c)
{
	uint8_t is[ADVFS_UPGRADE_BLK];
	char cmd[160];
	int i;

	name = "a copy that was left behind";
	upgrade_state(c, c->at, M_ALL);
	for (i = 0; i < 4; i++) {
		snprintf(cmd, sizeof(cmd), "%s %s %s > /dev/null", FSCK_PATH,
		    i == 0 ? "-n" : i == 1 ? "-p" : i == 2 ? "-p" : "-n",
		    c->path);
		CHECK(system(cmd) == (i == 1 ? 1 << 8 : 0));
		CHECK(pread(c->fd, is, sizeof(is), ADVFS5_HDR_NEAR_POS) ==
		    (ssize_t)sizeof(is));
		CHECK((advfs5_hdr_check((void *)is, ADVFS5_HDR_NEAR_POS) ==
		    ADVFS5_HDR_UNFINISHED) == (i == 0));
		CHECK(i == 0 || (is[0] == 0 && memcmp(is, is + 1,
		    sizeof(is) - 1U) == 0));
		CHECK(old_same(c));
	}
}

int
main(int argc, char **argv)
{
	char image[256] = IMAGES_DIR "/upgrade_old.img";
	enum advfs_upgrade_state state;
	advfs_upgrade_plan_t plan;
	struct cut c = { .log = fopen("/dev/null", "w") };
	char *paths[] = { image };
	char undo[80];
	advfs5_hdr_t h;
	size_t n;
	int o;

	setvbuf(stdout, NULL, _IOLBF, 0);
	while ((o = getopt(argc, argv, "s:")) != -1) {
		if (o != 's')
			return 2;
		seed = (unsigned int)strtoul(optarg, NULL, 10);
	}
	if (optind < argc)
		snprintf(image, sizeof(image), "%s", argv[optind]);
	rnd = seed;
	name = "the upgrade";
	if (c.log == NULL)
		return 1;
	CHECK(advfs_dom_open(&c.old, paths, 1, 0) == ADVFS_E_OK);
	CHECK(advfs_upgrade_plan(&c.old, 0, false, &plan, c.log) ==
	    ADVFS_E_OK);
	CHECK(plan.enough);
	c.in_use = plan.old;
	c.nblk = plan.nblk;
	copy_of(image, c.path, sizeof(c.path));
	undo_name(undo, sizeof(undo));
	CHECK(upgrade(c.path, undo, &sink, c.log, &state) == ADVFS_E_OK);
	for (n = 0; n < rec.n; n++)
		if (rec.w[n].pos == ADVFS5_HDR_POS)
			c.at = n;
	if (c.at != 0) {
		memcpy(&h, rec.w[c.at].is, sizeof(h));
		place[0] = ADVFS5_HDR_NEAR_POS;
		place[1] = ADVFS_R64(h.far_pos);
		place[2] = ADVFS_R64(h.log_blk) * ADVFS_UPGRADE_BLK;
		place[3] = place[2] + (ADVFS_R64(h.log_blk_cnt) - 1U) *
		    ADVFS_UPGRADE_BLK;
	}
	up = rec;
	memset(&rec, 0, sizeof(rec));
	c.fd = open(c.path, O_RDWR);
	CHECK(c.fd >= 0);
	if (nfail == 0) {
		for (unit = SECTOR; unit <= 4096U; unit *= 8U) {
			test_interrupted(&c, undo);
			test_cuts(&c, undo);
			test_torn(&c, undo);
		}
		unit = SECTOR;
		test_blind(&c, undo);
		test_refused(&c, image, undo);
		test_errors(&c, undo);
		test_taken(&c, undo);
		test_restore(&c, undo);
		test_proof(&c);
		test_restore_cuts(&c, undo);
		test_forget(&c);
		/* Changes the volume */
		test_not_sure(&c, undo);
	}
	drop(&up);
	rec_free();
	close(c.fd);
	free(text);
	(void)unlink(c.path);
	(void)unlink(undo);
	advfs_dom_close(&c.old);
	advfs_upgrade_plan_free(&plan);
	printf("test_upgrade_back: %d failed\n", nfail);
	return nfail != 0;
}
