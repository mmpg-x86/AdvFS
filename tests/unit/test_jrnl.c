/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_jrnl -- a crash at every write while a repair empties the journal.
 *
 * The journal has several transactions that set the link count of the root
 * directory.  All but the last one have been written to the disk long ago.  If
 * one of these is replayed, the directory gets an old value.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log_image.h"

#ifndef IMAGES_DIR
#define IMAGES_DIR "../images"
#endif

#define IMG_BLKS	1024U		/* of clean_8m.img */
#define LOG		600U		/* first block of the journal */
#define NLOG		8U
#define SECS		ADVFS_PGSZ_IN_BLKS

/* Values of the link count */
#define OLD		20U		/* and more: from old transactions */
#define NEW		50U		/* of the one to replay */
#define REPAIRED	60U
#define LATER		70U		/* of the next mount */

static uint8_t disk[IMG_BLKS * ADVFS_PGSZ];	/* what tools read and write */
static uint8_t start[IMG_BLKS * ADVFS_PGSZ];	/* before the first write */
static uint8_t stable[IMG_BLKS * ADVFS_PGSZ];	/* at the last flush */

/* The writes, in order.  A flush has the block FLUSH. */
#define FLUSH		UINT32_MAX
#define MAXW		256U
static struct {
	uint32_t	blk;
	uint8_t		data[ADVFS_PGSZ];
} wr[MAXW];
static uint32_t nwr;
static bool record;

static int nfail;

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: line %d: %s\n", __LINE__, #x);		\
		nfail++;						\
	}								\
} while (0)

static int
mem_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	(void)ctx;
	if (off > sizeof(disk) || len > sizeof(disk) - off)
		return ADVFS_E_IO;
	memcpy(buf, disk + off, len);
	return ADVFS_E_OK;
}

static int
mem_write(void *ctx, uint64_t off, const void *buf, size_t len)
{
	(void)ctx;
	if (off > sizeof(disk) || len > sizeof(disk) - off)
		return ADVFS_E_IO;
	memcpy(disk + off, buf, len);
	if (record) {
		if (nwr == MAXW || len != ADVFS_PGSZ || off % ADVFS_PGSZ != 0)
			return ADVFS_E_IO;
		wr[nwr].blk = (uint32_t)(off / ADVFS_PGSZ);
		memcpy(wr[nwr++].data, buf, len);
	}
	return ADVFS_E_OK;
}

static int
mem_flush(void *ctx)
{
	(void)ctx;
	if (record) {
		if (nwr == MAXW)
			return ADVFS_E_IO;
		wr[nwr++].blk = FLUSH;
	}
	return ADVFS_E_OK;
}

/* Forget what is in memory and look at the disk again */
static void
reopen(advfs_dom_t *dom)
{
	advfs_dom_discard(dom);
	advfs_dom_load(dom);
}

/* The link count of the root directory; set it if val is not 0 */
static uint32_t
links(advfs_dom_t *dom, uint32_t val)
{
	advfs_tag_record_t rec;
	advfs_bmt_page_t pg;
	advfs_fs_stat_t *st;
	uint32_t vd, page;

	if (advfs_tag_read(dom, ADVFS_TAG_ROOT, &rec) != ADVFS_E_OK)
		return 0;
	vd = ADVFS_R16(rec.u.inuse.vdIndex);
	page = rec.u.inuse.bfMCId.page;
	if (advfs_rsv_read(dom, vd, ADVFS_RSV_BMT, page, &pg) != ADVFS_E_OK)
		return 0;
	st = advfs_rec_find(&pg.bsMCA[rec.u.inuse.bfMCId.cell],
	    ADVFS_BMTR_FS_STAT, sizeof(*st), NULL);
	if (st == NULL)
		return 0;
	if (val != 0) {
		st->advfs_st_nlink = ADVFS_W32(val);
		if (advfs_rsv_write(dom, vd, ADVFS_RSV_BMT, page, &pg) !=
		    ADVFS_E_OK)
			return 0;
	}
	return ADVFS_R32(st->advfs_st_nlink);
}

/* Records before the next ones that may not be on the disk */
static uint32_t unflushed;
/* Words behind the fifth one of a commit record.  The first is the LSN where the
 * write began, that of the record in front of it if write_lsn is 0.  A later
 * version could add the others. */
static uint32_t more_words, write_lsn;

/* A record that sets the link count, and the commit record behind it */
static int
log_links(advfs_dom_t *dom, uint32_t page, uint32_t lsn, uint32_t val)
{
	uint32_t w[2U + sizeof(struct ftx_stat_rec) / 4U];
	uint32_t c[10] = { 0, 1, ADVFS_W32(7), 0xffffffffU, 0, 0, 0,
	    0, 0xffffffffU, 1 };
	struct ftx_stat_rec s;
	int rc;

	memset(&s, 0, sizeof(s));
	s.version = ADVFS_W32(1);
	s.tag_num = ADVFS_W32(ADVFS_TAG_ROOT);
	s.new_size = s.old_size = ADVFS_W64(ADVFS_PGSZ);
	s.new_mode = s.old_mode = ADVFS_W32(040755U);
	s.old_nlink = ADVFS_W32(1);
	s.new_nlink = ADVFS_W32(val);
	w[0] = ADVFS_W32(FTA_FS_UPDATE_V1);
	w[1] = ADVFS_W32(1);
	memcpy(&w[2], &s, sizeof(s));
	c[4] = ADVFS_W32(lsn - 1U - unflushed);
	c[5] = ADVFS_W32(lsn);
	c[7] = ADVFS_W32(write_lsn != 0 ? write_lsn : lsn);
	rc = log_page(dom, page, lsn, w, sizeof(w) / 4U);
	return rc | log_page(dom, (page + 1U) % NLOG, lsn + 1U, c,
	    more_words > 0 ? 7U + more_words : 6U);
}

/* Records in pages 1 to 7 and then 0, the one there has the LSN first + 7 */
static void
fill(advfs_dom_t *dom, uint32_t first)
{
	uint32_t i;
	int rc = 0;

	memcpy(disk, start, sizeof(disk));
	reopen(dom);
	for (i = 0; i < NLOG; i += 2)
		rc |= log_links(dom, 1U + i, first + i,
		    i + 2U < NLOG ? OLD + i : NEW);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(dom) == ADVFS_E_OK);
	reopen(dom);
}

/* Replay the journal as after a crash.  Returns the link count, or 0, also if
 * the journal is clean but must not be. */
static uint32_t
recover(advfs_dom_t *dom, bool kept)
{
	advfs_replay_t rr;
	advfs_jrnl_t j;
	int rc;

	reopen(dom);
	rc = advfs_jrnl_load(dom, &j, false);
	if (rc == ADVFS_E_OK && kept && j.clean)
		rc = ADVFS_E_CORRUPT;
	if (rc == ADVFS_E_OK)
		rc = advfs_jrnl_replay(dom, &j, 0, &rr, NULL);
	advfs_jrnl_free(&j);
	return rc == ADVFS_E_OK && rr.nfail == 0 ? links(dom, 0) : 0;
}

/* Which sectors of a page get to the disk */
static uint32_t
torn(void)
{
	static const uint32_t mask[] = { 0, 0xffff, 1, 0xfffe, 0xff, 0xff00,
	    0x5555, 0xaaaa, 0x7fff, 0x8000 };

	return mask[(uint32_t)rand() % (sizeof(mask) / sizeof(mask[0]))];
}

static void
put(uint8_t *to, uint32_t i, uint32_t mask)
{
	size_t s, off;

	for (s = 0; s < SECS; s++) {
		off = s * ADVFS_BS_BLKSIZE;
		if (mask & (1U << s))
			memcpy(to + (size_t)wr[i].blk * ADVFS_PGSZ + off,
			    wr[i].data + off, ADVFS_BS_BLKSIZE);
	}
}

/*
 * Crash after each of the recorded writes.  Of those since the last flush any
 * part can be on the disk.  Recovery must find one of the two values, and
 * after the writes up to settled only the second one.
 */
static void
crashes(advfs_dom_t *dom, uint32_t first, uint32_t second, uint32_t settled,
    bool kept)
{
	uint32_t i, k, n, val, from = 0, bad = 0;

	record = false;
	for (i = 0; i <= nwr; i++) {
		for (n = 0; n < 40 && from < i; n++) {
			memcpy(disk, stable, sizeof(disk));
			for (k = from; k < i; k++)
				put(disk, k, torn());
			val = recover(dom, kept);
			if (val != second && (val != first || from >= settled))
				bad++;
		}
		if (i < nwr && wr[i].blk == FLUSH) {
			for (k = from; k < i; k++)
				put(stable, k, 0xffff);
			from = i + 1U;
		}
	}
	if (bad > 0)
		printf("%u crashes with a wrong value\n", bad);
	CHECK(bad == 0);
	memcpy(disk, stable, sizeof(disk));
	reopen(dom);
}

static void
begin(void)
{
	memcpy(stable, disk, sizeof(disk));
	nwr = 0;
	record = true;
}

/* The next mount does not start in page 0.  Its records are on the disk up to
 * the end of the journal, and a crash cuts off the first write to page 0. */
static void
go_on(advfs_dom_t *dom, uint32_t page, uint32_t lsn)
{
	uint32_t val = NEW;

	reopen(dom);
	for (; page + 1U < NLOG; page += 2, lsn += 2) {
		val = LATER + page;
		CHECK(log_links(dom, page, lsn, val) == ADVFS_E_OK);
	}
	CHECK(advfs_dom_commit(dom) == ADVFS_E_OK);
	begin();
	CHECK(log_links(dom, page % NLOG, lsn, LATER) == ADVFS_E_OK);
	CHECK(advfs_dom_commit(dom) == ADVFS_E_OK);
	crashes(dom, val, LATER, UINT32_MAX, true);
	CHECK(recover(dom, true) == LATER);
}

/*
 * Replay the journal that is on the disk, repair, and crash at each step, and
 * at the first write of the next mount.  lsn is the one that is expected at the
 * end, in page at.
 */
static void
drain(advfs_dom_t *dom, uint32_t ntxn, bool kept, uint32_t at, uint32_t lsn)
{
	static const uint8_t zero[ADVFS_PGSZ];
	/* advfs-replay repairs nothing */
	uint32_t val = kept ? NEW : REPAIRED, p, settled;
	advfs_log_pg_t pg;
	advfs_replay_t rr;
	advfs_jrnl_t j;

	CHECK(advfs_jrnl_load(dom, &j, false) == ADVFS_E_OK);
	CHECK(!j.clean && !j.lost && j.stale == (ntxn == 0));
	begin();
	CHECK(advfs_jrnl_replay(dom, &j, 0, &rr, stdout) == ADVFS_E_OK);
	CHECK((kept ? advfs_jrnl_keep(dom, &j) :
	    advfs_jrnl_clear(dom, &j)) == ADVFS_E_OK);
	advfs_jrnl_free(&j);
	CHECK(rr.ntxn == ntxn && links(dom, 0) == NEW);
	CHECK(links(dom, val) == val);
	CHECK(advfs_dom_commit(dom) == ADVFS_E_OK);
	settled = nwr;
	CHECK(advfs_jrnl_reset(dom, false) == ADVFS_E_OK);
	crashes(dom, NEW, val, settled, kept);

	/* What is left */
	for (p = 0; p < NLOG; p++) {
		if (p == 0 && at != 0 && lsn != at) {
			/* A page without a record */
			memcpy(&pg, disk + LOG * ADVFS_PGSZ, sizeof(pg));
			CHECK(ADVFS_R32(pg.hdr.thisPageLSN.num) == lsn - at);
			CHECK(ADVFS_R16(pg.hdr.pgSafe) == ADVFS_LOG_DIRTY &&
			    pg.hdr.curLastRec == 0);
			continue;
		}
		CHECK(p == at || memcmp(disk + (LOG + p) * ADVFS_PGSZ, zero,
		    sizeof(zero)) == 0);
	}
	memcpy(&pg, disk + (LOG + at) * ADVFS_PGSZ, sizeof(pg));
	CHECK(ADVFS_R32(pg.hdr.thisPageLSN.num) == lsn);
	if (kept) {
		CHECK(recover(dom, true) == NEW);
		if (lsn < 0U - 4U * NLOG)
			go_on(dom, at + 1U, lsn + 1U);
		return;
	}
	CHECK(ADVFS_R16(pg.hdr.pgSafe) == ADVFS_LOG_DIRTY);
	CHECK(ADVFS_R32(pg.hdr.firstLogRec.lsn.num) == ADVFS_LOG_MARK_ZEROED);

	/* The next mount writes its first records over that page */
	begin();
	CHECK(log_links(dom, 0, lsn + 1U, LATER) == ADVFS_E_OK);
	CHECK(advfs_dom_commit(dom) == ADVFS_E_OK);
	crashes(dom, REPAIRED, LATER, UINT32_MAX, false);
	CHECK(recover(dom, false) == LATER);
}

/* A journal whose pages 1 to 0 have LSNs from first on */
static void
repair(advfs_dom_t *dom, uint32_t first, bool orphans)
{
	uint32_t lsn = first + NLOG, skip = 1U - lsn, at = 1;

	printf("== the LSNs start at %u%s\n", first,
	    orphans ? ", with deleted files" : "");
	fill(dom, first);
	if (!orphans) {
		at = 0;
		if (lsn == 0 || lsn > ADVFS_LOG_LSN_LIMIT - 1U)
			lsn = 1;
	} else if (skip <= 16U) {
		at = (at + skip) % NLOG;
		lsn = 1;
		/* Page 0 cannot have LSN 0 */
		if (at == lsn)
			at = 0;
	}
	drain(dom, 1, orphans, at, lsn);
}

/* Page 0 as a crash leaves it that cuts off the write of a record with this
 * LSN: what was there is in the other sectors */
static void
tear(advfs_dom_t *dom, uint32_t lsn, uint32_t mask)
{
	uint32_t w[2] = { ADVFS_W32(FTA_FS_UPDATE_V1), ADVFS_W32(1) }, s;
	uint8_t old[ADVFS_PGSZ], new[ADVFS_PGSZ];

	CHECK(advfs_rsv_read(dom, 1, ADVFS_RSV_LOG, 0, old) == ADVFS_E_OK);
	CHECK(log_page(dom, 0, lsn, w, 2) == ADVFS_E_OK);
	CHECK(advfs_rsv_read(dom, 1, ADVFS_RSV_LOG, 0, new) == ADVFS_E_OK);
	for (s = 0; s < SECS; s++) {
		if (mask & (1U << s))
			memcpy(old + s * ADVFS_BS_BLKSIZE,
			    new + s * ADVFS_BS_BLKSIZE, ADVFS_BS_BLKSIZE);
	}
	CHECK(advfs_rsv_write(dom, 1, ADVFS_RSV_LOG, 0, old) == ADVFS_E_OK);
}

/* An empty journal, and the value that all of the old ones have set */
static void
blank(advfs_dom_t *dom, uint32_t val)
{
	memcpy(disk, start, sizeof(disk));
	reopen(dom);
	CHECK(links(dom, val) == val);
}

static void
ready(advfs_dom_t *dom)
{
	CHECK(advfs_dom_commit(dom) == ADVFS_E_OK);
	reopen(dom);
}

/* The first write after a mount is torn, and an older module has left all
 * records of the mount before, which start with lsn in page 0 */
static void
stale(advfs_dom_t *dom, uint32_t lsn, uint32_t x, uint32_t mask, bool kept)
{
	uint32_t p, next = kept || x + 1U < ADVFS_LOG_LSN_LIMIT ? x + 1U : 1U;

	printf("== old records from %u, and a torn page 0 with %u%s\n", lsn, x,
	    kept ? ", with deleted files" : "");
	blank(dom, NEW);
	for (p = 0; p < NLOG; p += 2)
		CHECK(log_links(dom, p, lsn + p, OLD + p) == ADVFS_E_OK);
	tear(dom, x, mask);
	ready(dom);
	drain(dom, 0, kept, kept ? 1 : 0, next);
}

/*
 * The LSNs have wrapped around, and the last write went from the end of the
 * journal to its start.  It has not got to page 0, but to the two behind it.
 * What they have is not complete, and must not become it later.
 */
static void
rest_behind(advfs_dom_t *dom, bool kept)
{
	uint32_t s = 0U - 7U, p;

	printf("== a write that has not got to page 0%s\n",
	    kept ? ", with deleted files" : "");
	blank(dom, OLD);
	for (p = 0; p < NLOG; p += 2)
		CHECK(log_links(dom, p, s + p, p == 6 ? NEW : OLD) ==
		    ADVFS_E_OK);
	unflushed = 1;
	CHECK(log_links(dom, 1, s + NLOG + 1U, OLD) == ADVFS_E_OK);
	unflushed = 0;
	CHECK(log_links(dom, 3, s + 3U, OLD) == ADVFS_E_OK);
	CHECK(log_links(dom, 4, s + 4U, OLD) == ADVFS_E_OK);
	ready(dom);
	/* With such LSNs they look like very old ones, and are forgotten */
	drain(dom, 1, kept, 0, kept ? 1 : s + NLOG + 3U);
}

/*
 * The last LSNs, and page 0 is torn.  The next record is so near to the end of
 * the LSNs that it gets 1.  The last pages are from the round before.
 */
static void
torn_at_end(advfs_dom_t *dom, bool kept)
{
	uint32_t s = 0U - 5U;

	printf("== page 0 is torn when the LSNs end%s\n",
	    kept ? ", with deleted files" : "");
	blank(dom, OLD);
	CHECK(log_links(dom, 6, s - NLOG + 6U, OLD) == ADVFS_E_OK);
	CHECK(log_links(dom, 0, s, OLD) == ADVFS_E_OK);
	CHECK(log_links(dom, 1, s + 1U, OLD) == ADVFS_E_OK);
	CHECK(log_links(dom, 3, s + 3U, NEW) == ADVFS_E_OK);
	tear(dom, s + NLOG, 0xff00);
	ready(dom);
	drain(dom, 1, kept, kept ? 6 : 0, 1);
}

/*
 * As before, but all of the last mount has high LSNs, and one page is from the
 * round after 1.  The new record goes on with the high ones.
 */
static void
rest_low(advfs_dom_t *dom)
{
	uint32_t s = 0U - 100U, p;

	printf("== an old page that would continue the new record\n");
	blank(dom, OLD);
	for (p = 0; p < NLOG; p += 2)
		CHECK(log_links(dom, p, s + p, p == 6 ? NEW : OLD) ==
		    ADVFS_E_OK);
	CHECK(log_links(dom, 1, 2, OLD) == ADVFS_E_OK);
	CHECK(log_links(dom, 3, s + 3U, OLD) == ADVFS_E_OK);
	CHECK(log_links(dom, 4, s + 4U, OLD) == ADVFS_E_OK);
	ready(dom);
	drain(dom, 1, true, 0, s + NLOG);
}

/*
 * An older module writes all of the marker, not only its first sector.  If a
 * crash cuts that off, page 0 can as well be a torn record.  The records in
 * front of it do not go on up to it, so nothing is forgotten, and they are
 * replayed.  What they have changed is in its place, so that does no harm.
 */
static void
torn_marker(advfs_dom_t *dom, uint32_t s, bool kept)
{
	uint8_t page[ADVFS_PGSZ];
	uint32_t p;

	printf("== a marker of an older module is torn, LSN %u%s\n", s,
	    kept ? ", with deleted files" : "");
	blank(dom, NEW);
	for (p = 0; p < NLOG; p += 2)
		CHECK(log_links(dom, p, s + p, p == 6 ? NEW : OLD) ==
		    ADVFS_E_OK);
	CHECK(advfs_rsv_read(dom, 1, ADVFS_RSV_LOG, 0, page) == ADVFS_E_OK);
	memset(page + 5U * ADVFS_BS_BLKSIZE, 0, 3U * ADVFS_BS_BLKSIZE);
	CHECK(advfs_rsv_write(dom, 1, ADVFS_RSV_LOG, 0, page) == ADVFS_E_OK);
	ready(dom);
	drain(dom, 1, kept, 0, s + NLOG);
}

/* The LSNs have wrapped around, and nothing tells which records are new */
static void
no_order(advfs_dom_t *dom)
{
	static const uint8_t zero[ADVFS_PGSZ];
	advfs_replay_t rr;
	advfs_jrnl_t j;

	printf("== without page 0\n");
	blank(dom, NEW);
	CHECK(log_links(dom, 1, 1, OLD) == ADVFS_E_OK);
	CHECK(log_links(dom, 4, 0U - 100U, OLD) == ADVFS_E_OK);
	CHECK(advfs_rsv_write(dom, 1, ADVFS_RSV_LOG, 0, zero) == ADVFS_E_OK);
	ready(dom);
	CHECK(advfs_jrnl_load(dom, &j, false) == ADVFS_E_OK);
	CHECK(j.lost && !j.clean && !j.empty);
	CHECK(advfs_jrnl_replay(dom, &j, 0, &rr, NULL) == ADVFS_E_CORRUPT);
	advfs_jrnl_free(&j);
	CHECK(dom->nchanged == 0);
	/* With a marker nobody has to know */
	CHECK(advfs_jrnl_load(dom, &j, false) == ADVFS_E_OK);
	CHECK(advfs_jrnl_clear(dom, &j) == ADVFS_E_OK);
	advfs_jrnl_free(&j);
	ready(dom);
	CHECK(advfs_jrnl_load(dom, &j, false) == ADVFS_E_OK);
	CHECK(!j.lost && j.clean);
	advfs_jrnl_free(&j);
	CHECK(recover(dom, false) == NEW);
}

/* A clean journal of an older module: the marker is behind the records, or in
 * page 0 with a record behind it that is newer */
static void
old_marker(advfs_dom_t *dom, bool in_front)
{
	static const uint8_t zero[ADVFS_PGSZ];
	uint32_t page = in_front ? 0 : 2U, settled;
	advfs_log_pg_t pg;
	int rc = 0;

	printf("== a marker in page %u\n", page);
	memcpy(disk, start, sizeof(disk));
	reopen(dom);
	memcpy(&pg, zero, sizeof(pg));
	pg.hdr.thisPageLSN.num = ADVFS_W32(503);
	pg.hdr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	pg.hdr.curLastRec = -1;
	pg.trlr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	if (in_front)
		rc = log_links(dom, 1, 504, OLD);
	else
		rc = log_links(dom, 0, 500, OLD) | log_links(dom, 4, 400, OLD);
	rc |= advfs_rsv_write(dom, 1, ADVFS_RSV_LOG, page, &pg);
	CHECK(rc == ADVFS_E_OK && links(dom, NEW) == NEW);
	CHECK(advfs_dom_commit(dom) == ADVFS_E_OK);
	reopen(dom);
	begin();
	CHECK(links(dom, REPAIRED) == REPAIRED);
	CHECK(advfs_dom_commit(dom) == ADVFS_E_OK);
	settled = nwr;
	CHECK(advfs_jrnl_reset(dom, false) == ADVFS_E_OK);
	crashes(dom, NEW, REPAIRED, settled, false);
	begin();
	CHECK(log_links(dom, 0, 510, LATER) == ADVFS_E_OK);
	CHECK(advfs_dom_commit(dom) == ADVFS_E_OK);
	crashes(dom, REPAIRED, LATER, UINT32_MAX, false);
}

/* A page of the log that has something else on it, perhaps from a file */
static void
other_data(advfs_dom_t *dom)
{
	uint8_t page[ADVFS_PGSZ];

	printf("== other data in the journal\n");
	fill(dom, 1000);
	memset(page, 0, sizeof(page));
	page[100] = 1;
	CHECK(advfs_rsv_write(dom, 1, ADVFS_RSV_LOG, 4, page) == ADVFS_E_OK);
	CHECK(advfs_dom_commit(dom) == ADVFS_E_OK);
	memcpy(stable, disk, sizeof(disk));
	CHECK(advfs_jrnl_reset(dom, false) == ADVFS_E_CORRUPT);
	CHECK(memcmp(stable, disk, sizeof(disk)) == 0);
	/* A journal that has to be replayed is not emptied either */
	fill(dom, 1000);
	memcpy(stable, disk, sizeof(disk));
	CHECK(advfs_jrnl_reset(dom, true) == ADVFS_E_CORRUPT);
	CHECK(memcmp(stable, disk, sizeof(disk)) == 0);
}

/*
 * A page in the middle is damaged, and nothing was flushed since the record in
 * front of it.  If all is from one write, this can be a crash, and the log ends
 * there.  If the page was on disk before the last write began, it cannot.
 */
static void
lost_page(advfs_dom_t *dom, uint32_t first)
{
	static const uint8_t zero[ADVFS_PGSZ];
	enum { OLDER, ONE_WRITE, LAST_BEHIND, NEXT_TO_LAST, NCASE };
	advfs_replay_t rr;
	advfs_jrnl_t j;
	uint32_t i, page;

	printf("== a page of the log is lost after it was written\n");
	for (i = 0; i < NCASE; i++) {
		for (page = 3; page <= 6; page++) {
			unflushed = NLOG - 3U;
			more_words = i != OLDER;
			write_lsn = i == ONE_WRITE ? first :
			    i == NEXT_TO_LAST ? first + page - 1U : 0;
			fill(dom, first);
			CHECK(advfs_dom_write(dom, 1, LOG + page, zero) ==
			    ADVFS_E_OK && advfs_dom_commit(dom) == ADVFS_E_OK);
			reopen(dom);
			CHECK(advfs_jrnl_load(dom, &j, false) == ADVFS_E_OK);
			CHECK(!j.clean);
			CHECK(j.lost == (i == LAST_BEHIND));
			if (j.lost)
				CHECK(advfs_jrnl_replay(dom, &j, 0, &rr,
				    NULL) != ADVFS_E_OK && dom->nchanged == 0);
			advfs_jrnl_free(&j);
		}
	}
	unflushed = more_words = write_lsn = 0;
}

/*
 * The marker of a clean journal takes the place of a page that was on disk
 * before the last write began.  That page is not lost.
 */
static void
cleared(advfs_dom_t *dom)
{
	advfs_jrnl_t j;
	uint32_t i;
	int rc = 0;

	printf("== the marker is in the middle of the records\n");
	memcpy(disk, start, sizeof(disk));
	reopen(dom);
	more_words = 1;
	for (i = 0; i < NLOG; i += 2) {
		unflushed = i;		/* nothing since the first record */
		rc |= log_links(dom, (5U + i) % NLOG, 1000U + i, NEW);
	}
	unflushed = more_words = 0;
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(dom) == ADVFS_E_OK);
	reopen(dom);
	CHECK(advfs_jrnl_load(dom, &j, false) == ADVFS_E_OK);
	CHECK(!j.clean && !j.lost);
	CHECK(advfs_jrnl_clear(dom, &j) == ADVFS_E_OK);
	CHECK(advfs_dom_commit(dom) == ADVFS_E_OK);
	advfs_jrnl_free(&j);
	reopen(dom);
	CHECK(advfs_jrnl_load(dom, &j, true) == ADVFS_E_OK);
	CHECK(j.clean && !j.lost && j.ntxn > 0);
	advfs_jrnl_free(&j);
}

/*
 * A word of a record is damaged: 0 is the agent, 1 tells redo from undo, 3 is the
 * mark of a commit record.  It cannot be replayed, and must not be left out
 * without a word.
 */
static void
unknown(advfs_dom_t *dom, uint32_t page, uint32_t word, uint32_t val)
{
	advfs_replay_t rr;
	advfs_jrnl_t j;

	printf("== word %u of the record in page %u is %u\n", word, page, val);
	fill(dom, 1000);
	CHECK(recover(dom, true) == NEW);
	fill(dom, 1000);
	/* Nothing is known to be on the disk */
	unflushed = 6;
	CHECK(log_links(dom, NLOG - 1U, 1006, NEW) == ADVFS_E_OK);
	unflushed = 0;
	CHECK(advfs_dom_commit(dom) == ADVFS_E_OK);
	CHECK(recover(dom, true) == NEW);
	val = ADVFS_W32(val);
	memcpy(disk + (LOG + page) * ADVFS_PGSZ + sizeof(advfs_log_pg_hdr_t) +
	    sizeof(advfs_log_rec_hdr_t) + word * 4U, &val, sizeof(val));
	reopen(dom);
	CHECK(advfs_jrnl_load(dom, &j, false) == ADVFS_E_OK);
	CHECK(advfs_jrnl_replay(dom, &j, 0, &rr, stdout) != ADVFS_E_OK ||
	    rr.nfail > 0);
	advfs_jrnl_free(&j);
}

int
main(void)
{
	/* An empty journal with a high LSN starts again with 1 */
	static const uint32_t firsts[] = { 2, 1000, 0xDFFFFFF7U, 0xDFFFFFF8U,
	    0xE0000010U, 0xFFFFFFE4U, 0xFFFFFFF6U, 0xFFFFFFF7U, 0xFFFFFFF8U,
	    0xFFFFFFF9U, 0xFFFFFFFAU, 0xFFFFFFFCU, 0xFFFFFFFEU };
	static char path[] = IMAGES_DIR "/clean_8m.img";
	char *const paths[] = { path };
	advfs_io_ops_t io;
	advfs_dom_t dom;
	uint32_t i;
	FILE *fp;

	fp = fopen(path, "rb");
	if (fp == NULL || fread(disk, 1, sizeof(disk), fp) != sizeof(disk) ||
	    advfs_dom_open(&dom, paths, 1, 0) != ADVFS_E_OK) {
		printf("%s cannot be read\n", path);
		return 1;
	}
	fclose(fp);
	/* From here on the image in memory */
	io = dom.vol[0].io;
	dom.vol[0].io.read = mem_read;
	dom.vol[0].io.write = mem_write;
	dom.vol[0].io.flush = mem_flush;
	dom.rw = true;
	reopen(&dom);
	/* A journal that was never written to stays as it is */
	CHECK(make_log(&dom, LOG, NLOG) == ADVFS_E_OK);
	CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
	memcpy(start, disk, sizeof(disk));
	CHECK(advfs_jrnl_reset(&dom, false) == ADVFS_E_OK);
	CHECK(memcmp(start, disk, sizeof(disk)) == 0);

	for (i = 0; i < 2U * sizeof(firsts) / sizeof(firsts[0]); i++)
		repair(&dom, firsts[i / 2U], i % 2U != 0);
	for (i = 0; i < 2; i++) {
		stale(&dom, 1000, 1500, 0xffff & ~2U, i != 0);
		stale(&dom, 1000, 1500, 0x5555, i != 0);
		stale(&dom, 0xDFFFFF00U, 0xE0000101U, 0xff, i != 0);
		stale(&dom, 0U - 5U, 100, 0xff00, i != 0);
		rest_behind(&dom, i != 0);
		torn_at_end(&dom, i != 0);
		torn_marker(&dom, 1000, i != 0);
		torn_marker(&dom, 0xD0000000U, i != 0);
	}
	printf("== commit records with more words\n");
	for (more_words = 3; more_words > 0; more_words--)
		repair(&dom, 1000, more_words == 2);
	lost_page(&dom, 1000);
	lost_page(&dom, 0xDFFFFFFAU);
	lost_page(&dom, 0xFFFFFFF8U);
	cleared(&dom);
	rest_low(&dom);
	no_order(&dom);
	old_marker(&dom, false);
	old_marker(&dom, true);
	other_data(&dom);
	unknown(&dom, 7, 0, 0);
	unknown(&dom, 7, 0, 45);
	unknown(&dom, 7, 1, 2);
	unknown(&dom, 5, 1, 2);
	unknown(&dom, 6, 3, 2);

	dom.vol[0].io = io;
	advfs_dom_close(&dom);
	printf("test_jrnl: %d failed\n", nfail);
	return nfail != 0;
}
