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

/* A record that sets the link count, and the commit record behind it */
static int
log_links(advfs_dom_t *dom, uint32_t page, uint32_t lsn, uint32_t val)
{
	uint32_t w[2U + sizeof(struct ftx_stat_rec) / 4U];
	uint32_t c[6] = { 0, 1, ADVFS_W32(7), 0xffffffffU };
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
	c[4] = ADVFS_W32(lsn - 1U);
	c[5] = ADVFS_W32(lsn);
	rc = log_page(dom, page, lsn, w, sizeof(w) / 4U);
	return rc | log_page(dom, (page + 1U) % NLOG, lsn + 1U, c, 6);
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

/* Replay a journal whose pages 1 to 0 have LSNs from first on, repair, and
 * crash at each step, and at the first write of the next mount */
static void
repair(advfs_dom_t *dom, uint32_t first, bool orphans)
{
	static const uint8_t zero[ADVFS_PGSZ];
	uint32_t p, lsn, settled, last = first + NLOG - 1U, val, at;
	bool kept = orphans && last < UINT32_MAX - 1U;
	advfs_log_pg_t pg;
	advfs_replay_t rr;
	advfs_jrnl_t j;

	printf("== the LSNs start at %u%s\n", first,
	    orphans ? ", with deleted files" : "");
	fill(dom, first);
	CHECK(advfs_jrnl_load(dom, &j, false) == ADVFS_E_OK);
	CHECK(!j.clean && !j.lost && j.head == 0);
	CHECK(j.highest == last);
	begin();
	CHECK(advfs_jrnl_replay(dom, &j, 0, &rr, stdout) == ADVFS_E_OK);
	CHECK((orphans ? advfs_jrnl_keep(dom, &j) :
	    advfs_jrnl_clear(dom, &j)) == ADVFS_E_OK);
	advfs_jrnl_free(&j);
	CHECK(rr.ntxn == 1 && links(dom, 0) == NEW);
	/* advfs-replay repairs nothing */
	val = kept ? NEW : REPAIRED;
	CHECK(links(dom, val) == val);
	CHECK(advfs_dom_commit(dom) == ADVFS_E_OK);
	settled = nwr;
	CHECK(advfs_jrnl_reset(dom, false) == ADVFS_E_OK);
	crashes(dom, NEW, val, settled, kept);

	/* What is left */
	at = kept ? 1U : 0;
	for (p = 0; p < NLOG; p++) {
		CHECK(p == at || memcmp(disk + (LOG + p) * ADVFS_PGSZ, zero,
		    sizeof(zero)) == 0);
	}
	memcpy(&pg, disk + (LOG + at) * ADVFS_PGSZ, sizeof(pg));
	lsn = ADVFS_R32(pg.hdr.thisPageLSN.num);
	if (kept) {
		CHECK(lsn == last + 1U);
		CHECK(recover(dom, true) == NEW);
		return;
	}
	CHECK(lsn == (last >= 0xDFFFFFFFU ? 1U : last + 1U));
	CHECK(ADVFS_R16(pg.hdr.pgSafe) == ADVFS_LOG_DIRTY);

	/* The next mount writes its first records over that page */
	begin();
	CHECK(log_links(dom, 0, lsn + 1U, LATER) == ADVFS_E_OK);
	CHECK(advfs_dom_commit(dom) == ADVFS_E_OK);
	crashes(dom, REPAIRED, LATER, UINT32_MAX, false);
	CHECK(recover(dom, false) == LATER);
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

int
main(void)
{
	/* An empty journal with a high LSN starts again with 1 */
	static const uint32_t firsts[] = { 1000, 0xDFFFFFF7U, 0xDFFFFFF8U,
	    0xE0000010U, 0xFFFFFFF6U, 0xFFFFFFF7U };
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
	old_marker(&dom, false);
	old_marker(&dom, true);
	other_data(&dom);

	dom.vol[0].io = io;
	advfs_dom_close(&dom);
	printf("test_jrnl: %d failed\n", nfail);
	return nfail != 0;
}
