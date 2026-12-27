/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_t64_log.c -- records of random changes go to a log in memory, and are
 * read again in the way of Tru64: find the end of the log, take the start of the
 * recovery from the last segment, apply all complete records.  Also with the
 * last page missing or written in part.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "advfs_t64_log.h"

#define LOG_PAGES	32
#define FILE_PAGES	6
#define REC_PAGES	12
#define DATA_WORDS	ADVFS_DATA_WORDS_PG

#define CHECK(c) do { if (!(c)) { \
	printf("%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static advfs_log_pg_t disk[LOG_PAGES];
static uint8_t now[FILE_PAGES][ADVFS_PGSZ];	/* newest contents */
static uint8_t before[FILE_PAGES][ADVFS_PGSZ];	/* before the last record */
static uint8_t base[FILE_PAGES][ADVFS_PGSZ];	/* where the recovery starts */
static const advfs_domain_id_t dmn = { 1234567, 890 };
static const advfs_tag_t set_tag = { ADVFS_W32(3), ADVFS_W32(0x8001) };

static uint32_t
rnd(uint32_t n)
{
	static uint64_t x = 88172645463325252ULL;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	return (uint32_t)(x >> 20) % n;
}

/* As lgr_valid_pg() and lgr_restore_pg() */
static bool
restore(advfs_log_pg_t *pg)
{
	uint32_t i;

	if (pg->hdr.pgType != ADVFS_W32(3) || pg->trlr.pgType != ADVFS_W32(3) ||
	    memcmp(&pg->hdr.dmnId, &dmn, sizeof(dmn)) ||
	    memcmp(&pg->trlr.dmnId, &dmn, sizeof(dmn)) ||
	    pg->hdr.pgSafe != ADVFS_W16(1) || pg->hdr.chkBit)
		return false;
	for (i = 1; i < 16; i++) {
		uint8_t *blk = (uint8_t *)pg + i * 512;

		if (memcmp(blk, &pg->hdr.thisPageLSN, 4))
			return false;
		memcpy(blk, &pg->trlr.lsnOverwriteVal[i - 1], 4);
	}
	return true;
}

static advfs_log_rec_hdr_t
header(const advfs_log_pg_t *pg)
{
	advfs_log_rec_hdr_t h;

	memcpy(&h, (const uint8_t *)pg + 32, sizeof(h));
	return h;
}

/* As ftx_recovery_pass(), all in one pass.  Returns the page behind the record,
 * and *id of the record, 0 if its end is missing. */
static uint32_t
redo(uint32_t page, uint32_t end, uint8_t file[][ADVFS_PGSZ], uint32_t *id)
{
	static uint32_t rec[REC_PAGES * DATA_WORDS];
	uint32_t words = 0, total, seg = 0, w, i;
	advfs_t64_done_t done;
	advfs_log_pg_t pg;
	advfs_log_rec_hdr_t h, first = { 0 };

	*id = 0;
	do {
		uint32_t n;

		pg = disk[page];
		CHECK(restore(&pg));
		h = header(&pg);
		if (!seg)
			first = h;
		CHECK(!memcmp(&h.firstSeg, &first.firstSeg, 8));
		CHECK((ADVFS_R32(h.segment) & 0x7fffffff) == seg);
		n = ADVFS_R32(h.wordCnt) - 12;
		CHECK(n && n <= DATA_WORDS - 12);
		memcpy(rec + words, (uint8_t *)&pg + 32 + 48, n * 4);
		words += n;
		seg++;
		if (page == end && ADVFS_R32(h.segment) >> 31)
			return (page + 1) % LOG_PAGES;
		page = (page + 1) % LOG_PAGES;
	} while (ADVFS_R32(h.segment) >> 31);
	total = ADVFS_R32(first.clientWordCnt);
	CHECK(words == total);
	memcpy(&done, rec, sizeof(done));
	CHECK(done.type == ADVFS_W32(1) && !done.level && !done.member &&
	    done.pass == 2 && !done.undo_bytes && !done.root_done_bytes &&
	    !done.op_redo_bytes && done.id);
	for (w = 11; w < total; ) {
		uint32_t *e = rec + w, *x = e + 6, count = ADVFS_R32(e[5]);

		w += 6 + 2 * count;
		CHECK(w <= total);
		for (i = 0; i < count; i++) {
			uint32_t off = ADVFS_R32(x[2 * i]);
			uint32_t len = ADVFS_R32(x[2 * i + 1]);

			CHECK(off + len <= ADVFS_PGSZ);
			CHECK(w + ((off & 3) + len + 3) / 4 <= total);
			if (e[2]) {
				CHECK(!memcmp(e, &set_tag, 8) && len);
				CHECK(ADVFS_R32(e[2]) == 7 + ADVFS_R32(e[4]));
				CHECK(ADVFS_R32(e[4]) < FILE_PAGES);
				memcpy(file[ADVFS_R32(e[4])] + off,
				    (uint8_t *)&rec[w] + (off & 3), len);
			}
			w += ((off & 3) + len + 3) / 4;
		}
	}
	CHECK(w == total);
	*id = ADVFS_R32(done.id);
	return page;
}

/* The page with the largest LSN of those that are complete up to there */
static uint32_t
find_end(uint32_t *start)
{
	uint32_t i, end = LOG_PAGES, lsn = 0, page;
	advfs_log_pg_t pg;
	advfs_t64_done_t done;
	advfs_log_rec_hdr_t h, prev;

	for (i = 0; i < LOG_PAGES; i++) {
		pg = disk[i];
		if (restore(&pg) && advfs_t64_lsn_gt(ADVFS_R32(
		    pg.hdr.thisPageLSN.num), lsn)) {
			lsn = ADVFS_R32(pg.hdr.thisPageLSN.num);
			end = i;
		}
	}
	CHECK(end < LOG_PAGES);
	/* Whatever segment that is */
	pg = disk[end];
	CHECK(restore(&pg));
	memcpy(&done, (uint8_t *)&pg + 32 + 48, sizeof(done));
	*start = ADVFS_R16(done.redo.page);
	CHECK(*start < LOG_PAGES && !done.redo.offset);
	CHECK(!memcmp(&done.redo, &pg.hdr.firstLogRec, 8));
	/* LSNs go up from the start to the end, and all pages are there */
	lsn = 0;
	memset(&prev, 0, sizeof(prev));
	for (page = *start; ; page = (page + 1) % LOG_PAGES) {
		pg = disk[page];
		CHECK(restore(&pg));
		h = header(&pg);
		CHECK(h.lsn.num == pg.hdr.thisPageLSN.num);
		if (!lsn)
			CHECK(h.lsn.num == done.redo.lsn.num);
		CHECK(advfs_t64_lsn_gt(ADVFS_R32(h.lsn.num), lsn));
		/* Each one knows the record before */
		if (lsn)
			CHECK(!memcmp(&h.prevRec, h.segment & ADVFS_W32(
			    0x7fffffff) ? &prev.prevRec : &prev.firstSeg, 8));
		prev = h;
		lsn = ADVFS_R32(h.lsn.num);
		if (page == end)
			break;
	}
	return end;
}

/* The contents after a recovery, and the last record */
static uint32_t
recover(uint8_t file[][ADVFS_PGSZ])
{
	uint32_t start, end = find_end(&start), id, last = 0, page = start;

	memcpy(file, base, sizeof(base));
	do {
		page = redo(page, end, file, &id);
		if (id)
			last = id;
	} while (page != (end + 1) % LOG_PAGES);
	return last;
}

/* Random ranges of a page get new contents */
static uint32_t
change(uint32_t page, advfs_t64_range_t *r, uint32_t max)
{
	uint32_t n = 0, off = rnd(4) ? rnd(600) : 0, i;
	uint32_t most = rnd(3) ? 40 : rnd(3) ? 1500 : ADVFS_PGSZ;

	while (n < max && off < ADVFS_PGSZ) {
		uint32_t len = 1 + rnd(most);

		if (len > ADVFS_PGSZ - off)
			len = ADVFS_PGSZ - off;
		if (rnd(2))
			len = ADVFS_PGSZ - off < 4 ? len : (len + 3) & ~3U;
		if (len > ADVFS_PGSZ - off)
			len = ADVFS_PGSZ - off;
		for (i = 0; i < len; i++)
			now[page][off + i] = (uint8_t)rnd(256);
		r[n].off = off;
		r[n++].len = len;
		off += len + 1 + rnd(200);
	}
	return n;
}

static void
run(uint32_t first_lsn, uint32_t records)
{
	static uint8_t file[FILE_PAGES][ADVFS_PGSZ];
	static uint8_t bases[64][FILE_PAGES][ADVFS_PGSZ];
	static advfs_log_pg_t mem[REC_PAGES], save;
	static advfs_t64_range_t r[ADVFS_PGSZ];
	advfs_log_rec_addr_t addr[64] = { 0 };
	uint32_t pages[64] = { 0 }, live = 0, tail = 1, id, i, full = 0;
	advfs_log_pg_t *pg[REC_PAGES];
	advfs_t64_log_t log;

	memset(disk, 0, sizeof(disk));
	advfs_t64_log_init(&log, LOG_PAGES, &dmn, 0, 0, NULL);
	CHECK(log.lsn == 2 && !log.page);
	if (first_lsn)
		log.lsn = first_lsn;
	for (i = 0; i < REC_PAGES; i++)
		pg[i] = &mem[i];
	for (id = 1; id <= records; id++) {
		uint32_t at = log.page, lsn = log.lsn, words = 0, n, p, changed;
		advfs_log_rec_addr_t self = { ADVFS_W16(at), 0,
		    { ADVFS_W32(lsn) } };
		advfs_t64_rec_t rec;

		memset(mem, 0, sizeof(mem));
		memcpy(before, now, sizeof(now));
		advfs_t64_rec_begin(&rec, pg, REC_PAGES);
		changed = rnd(FILE_PAGES + 1);
		for (i = 0; i < changed; i++) {
			advfs_tag_t tag = { ADVFS_W32(7 + i), 0 };

			n = change(i, r, 1 + rnd(400));
			words += advfs_t64_redo_words(r, n);
			CHECK(advfs_t64_rec_add(&rec, &set_tag, &tag, i, now[i],
			    r, n));
		}
		/* Move the start of the recovery now and then */
		memcpy(bases[id % 64], before, sizeof(before));
		addr[id % 64] = self;
		while (tail < id && (live > LOG_PAGES / 2 - REC_PAGES || !rnd(5) ||
		    id - tail > 60))
			live -= pages[tail++ % 64];
		n = advfs_t64_rec_end(&rec, &log, id, ADVFS_T64_PASS_DATA,
		    tail == id && rnd(2) ? NULL : &addr[tail % 64]);
		CHECK(n <= advfs_t64_rec_pages(words) && n <= REC_PAGES);
		CHECK(log.page == (at + n) % LOG_PAGES);
		pages[id % 64] = n;
		live += n;
		full += n > 1;
		memcpy(base, bases[tail % 64], sizeof(base));
		for (p = 0; p < n; p++)
			disk[(at + p) % LOG_PAGES] = mem[p];
		CHECK(recover(file) == id && !memcmp(file, now, sizeof(now)));

		/* The last page is missing or not complete.  What the end of the
		 * log is then depends on the page before. */
		if (n < 2)
			continue;
		p = (at + n - 1) % LOG_PAGES;
		save = disk[p];
		if (rnd(2))
			memset((uint8_t *)&disk[p] + 512 * (1 + rnd(15)), 0, 4);
		else
			memset(&disk[p], 0, sizeof(disk[p]));
		if (tail == id) {
			/* Nothing at all to recover */
			CHECK(recover(file) == 0);
		} else {
			CHECK(recover(file) == id - 1);
			CHECK(!memcmp(file, before, sizeof(before)));
		}
		disk[p] = save;
	}
	CHECK(full > records / 10);
}

int
main(void)
{
	advfs_t64_rec_t rec;
	advfs_log_pg_t *pg[1] = { calloc(1, sizeof(advfs_log_pg_t)) };
	static uint8_t data[ADVFS_PGSZ];
	advfs_t64_range_t r = { 0, ADVFS_PGSZ };
	advfs_t64_log_t log;

	CHECK(advfs_t64_lsn_add(2, 1) == 4);
	CHECK(advfs_t64_lsn_add(0xfffffffe, 1) == 2);
	CHECK(advfs_t64_lsn_add(0xfffffffc, 1) == 0xfffffffe);
	CHECK(advfs_t64_lsn_add(0xfffffffc, 2) == 2);
	CHECK(advfs_t64_lsn_gt(2, 0xfffffffe) && !advfs_t64_lsn_gt(0xfffffffe, 2));
	CHECK(advfs_t64_lsn_gt(4, 2) && !advfs_t64_lsn_gt(0, 2));

	/* A whole page does not fit into one page of the log */
	CHECK(pg[0]);
	advfs_t64_rec_begin(&rec, pg, 1);
	CHECK(!advfs_t64_rec_add(&rec, &set_tag, &set_tag, 0, data, &r, 1));
	free(pg[0]);

	/* As Tru64: half a log of the smallest records, and one more */
	advfs_t64_log_init(&log, 512, &dmn, 511, 101, &(advfs_log_rec_addr_t){ 0 });
	CHECK(!log.page && log.lsn == 100 + 2 * (256 * 87 + 1));

	run(0, 3000);
	run(0xffffff00, 3000);		/* around the end of the LSNs */
	run(0x7fffff00, 3000);
	printf("ok\n");
	return 0;
}
