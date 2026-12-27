/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_t64_log.c -- write records to the log of a Tru64 domain.
 *
 * Tru64 has one record for each part of a transaction, several of them in a
 * page, and undoes what has no root after a crash.  Here there is one record
 * for a whole transaction, or for several that become durable together.  It is
 * its own root, so the recovery applies all of it, or nothing if a page is
 * missing.  A record begins with a new page, as each one is written at once and
 * a page of the log is never written again before the log has gone round.
 *
 * A record that is larger than a page has a segment in each of its pages.  To
 * find the end of the log, Tru64 looks at the last page, takes what is behind
 * the header of the last segment for an advfs_t64_done_t, and uses the start of
 * the recovery from there.  In all segments but the first one that would be any
 * bytes of the changes.  So these segments have the right address in the same
 * place, in redo entries for tag 0, which the recovery skips:
 *
 *   ... changes | entry with tag 0, words: 6, 8 or more | entry with tag 0 | ...
 *                                 ^ here the page ends      ^ its set_tag is the
 *                                                             address
 *
 * was: lgr_writev_ftx() and lgr_make_pg_safe() in ms_logger.c
 */

#include "advfs/advfs_compat.h"
#include "advfs_t64_log.h"

#define SEG		ADVFS_T64_SEG_WORDS
#define DONE_WORDS	((uint32_t)sizeof(advfs_t64_done_t) / 4)
#define REDO_WORDS	((uint32_t)sizeof(advfs_t64_redo_t) / 4)
#define RANGE_WORDS	((uint32_t)sizeof(advfs_t64_range_t) / 4)
/* Word of a segment where Tru64 looks for the start of the recovery */
#define ADDR_WORD	((uint32_t)offsetof(advfs_t64_done_t, redo) / 4)
/* All segments have contents from here on, the first one after its
 * advfs_t64_done_t and the others after the entry with the address */
#define FIRST_WORD	(ADDR_WORD + REDO_WORDS)
/* and up to here, so that an entry up to ADDR_WORD of the next one fits */
#define END_WORD	(SEG + ADDR_WORD - REDO_WORDS)
#define MIN_ENTRY	(REDO_WORDS + RANGE_WORDS + 1)
/* What a page can lose: no entry fits any more, one is divided, and a word for
 * an entry that would have ended at END_WORD - 1 */
#define MAX_LOST	(MIN_ENTRY - 1 + REDO_WORDS + RANGE_WORDS + 1)

ADVFS_STATIC_ASSERT(FIRST_WORD == DONE_WORDS, advfs_t64_first_word);

/* LSNs go on by 2, and 0 is none */
uint32_t
advfs_t64_lsn_add(uint32_t lsn, uint32_t n)
{
	uint32_t sum = lsn + 2 * n;

	return sum < lsn ? sum + 2 : sum;
}

/* They wrap around, but those of a log are never far from each other */
bool
advfs_t64_lsn_gt(uint32_t a, uint32_t b)
{
	const uint32_t wrap = 1U << 29;

	if (!a || !b)
		return a && !b;
	if (a < wrap || a > 0U - wrap)
		return (int32_t)a > (int32_t)b;
	return a > b;
}

/*
 * After the recovery.  @end is the last page of the log that is in use, and
 * @last the last record in it.  @lsn is the largest LSN in the log.  With @lsn 0
 * the log is empty.  As in Tru64 there is a gap to the next one: pages that did
 * reach the disk behind the end of the log must not look like the next ones.
 */
void
advfs_t64_log_init(advfs_t64_log_t *log, uint32_t pages,
    const advfs_domain_id_t *dmn, uint32_t end, uint32_t lsn,
    const advfs_log_rec_addr_t *last)
{
	log->pages = pages;
	log->dmn = *dmn;
	if (!lsn) {
		log->page = 0;
		log->lsn = 2;
		log->last.page = log->last.offset = ADVFS_W16(0xffff);
		log->last.lsn.num = 0;
		return;
	}
	log->page = (end + 1) % pages;
	log->lsn = advfs_t64_lsn_add(lsn & ~1U, pages / 2 *
	    (ADVFS_DATA_WORDS_PG / (ADVFS_LOG_REC_HDR_WORDS + DONE_WORDS)) + 1);
	log->last = *last;
}

static uint32_t *
t64_word(const advfs_t64_rec_t *rec, uint32_t pos)
{
	return (uint32_t *)(void *)((uint8_t *)rec->pg[pos / SEG] +
	    offsetof(advfs_log_pg_t, data)) + ADVFS_LOG_REC_HDR_WORDS +
	    pos % SEG;
}

/* The bytes have the same place in a word as in the page */
static uint32_t
t64_range_words(uint32_t off, uint32_t len)
{
	return ((off & 3) + len + 3) / 4;
}

/* For the changes of one page */
uint32_t
advfs_t64_redo_words(const advfs_t64_range_t *r, uint32_t n)
{
	uint32_t i, words = REDO_WORDS;

	for (i = 0; i < n; i++)
		words += RANGE_WORDS + t64_range_words(r[i].off, r[i].len);
	return words;
}

/* A record with so many words in all its changes needs no more pages */
uint32_t
advfs_t64_rec_pages(uint32_t words)
{
	return words / (END_WORD - FIRST_WORD - MAX_LOST) + 1;
}

/* All pages have to be filled with zeros */
void
advfs_t64_rec_begin(advfs_t64_rec_t *rec, advfs_log_pg_t **pg, uint32_t max)
{
	rec->pg = pg;
	rec->max = max;
	rec->pos = FIRST_WORD;
}

/* Go to the next page, with the two entries for tag 0 */
static bool
t64_next_seg(advfs_t64_rec_t *rec)
{
	uint32_t next = (rec->pos / SEG + 1) * SEG;
	uint32_t words = next + ADDR_WORD - rec->pos - REDO_WORDS;

	if (next / SEG >= rec->max)
		return false;
	/* Never one, that is what t64_fit() is for */
	if (words) {
		*t64_word(rec, rec->pos + offsetof(advfs_t64_redo_t, count) / 4) =
		    ADVFS_W32(1);
		*t64_word(rec, rec->pos + REDO_WORDS +
		    offsetof(advfs_t64_range_t, len) / 4) =
		    ADVFS_W32((words - RANGE_WORDS) * 4);
	}
	rec->pos = next + FIRST_WORD;
	return true;
}

/*
 * How many of the ranges fit into this page, and the last one of them, as it can
 * be only the first part of r[*n - 1].
 */
static uint32_t
t64_fit(uint32_t room, const advfs_t64_range_t *r, uint32_t left,
    advfs_t64_range_t *last)
{
	uint32_t n = 0, used = REDO_WORDS;

	while (n < left) {
		uint32_t w = RANGE_WORDS + t64_range_words(r[n].off, r[n].len);

		if (used + w > room)
			break;
		used += w;
		*last = r[n++];
	}
	if (n < left && used + RANGE_WORDS < room) {
		last->off = r[n].off;
		last->len = (room - used - RANGE_WORDS) * 4 - (r[n].off & 3);
		n++;
		used = room;
	}
	/* There is no entry that could fill one word up to END_WORD */
	if (used == room - 1) {
		if (last->off + last->len + 4 > ADVFS_PGSZ)
			last->off -= 4;
		last->len += 4;
	}
	return n;
}

static void
t64_add_entry(advfs_t64_rec_t *rec, const advfs_t64_redo_t *redo,
    const uint8_t *data, const advfs_t64_range_t *r, uint32_t n)
{
	uint32_t *to = t64_word(rec, rec->pos), i, w = REDO_WORDS;

	memcpy(to, redo, sizeof(*redo));
	for (i = 0; i < n; i++) {
		to[w++] = ADVFS_W32(r[i].off);
		to[w++] = ADVFS_W32(r[i].len);
	}
	for (i = 0; i < n; i++) {
		memcpy((uint8_t *)&to[w] + (r[i].off & 3), data + r[i].off,
		    r[i].len);
		w += t64_range_words(r[i].off, r[i].len);
	}
	rec->pos += w;
}

/*
 * The changes of a page: @data has all of its new contents, and @r the ranges
 * that are different, in the order of the host, none of them empty.  @r is not
 * the same afterwards.  False if there are not enough pages, then the record
 * cannot be used.
 */
bool
advfs_t64_rec_add(advfs_t64_rec_t *rec, const advfs_tag_t *set_tag,
    const advfs_tag_t *tag, uint32_t page, const void *data,
    advfs_t64_range_t *r, uint32_t n)
{
	advfs_t64_redo_t redo;

	redo.set_tag = *set_tag;
	redo.tag = *tag;
	redo.page = ADVFS_W32(page);
	while (n) {
		uint32_t room = END_WORD - rec->pos % SEG, count, end;
		advfs_t64_range_t last;

		if (room < MIN_ENTRY) {
			if (!t64_next_seg(rec))
				return false;
			continue;
		}
		count = t64_fit(room, r, n, &last);
		r += count - 1;
		n -= count - 1;
		end = r->off + r->len;
		*r = last;
		redo.count = ADVFS_W32(count);
		t64_add_entry(rec, &redo, data, r - (count - 1), count);
		if (last.off + last.len < end) {
			r->off = last.off + last.len;
			r->len = end - r->off;
		} else {
			r++;
			n--;
		}
	}
	return true;
}

/* The first word of each block gets the LSN, so that one that did not reach the
 * disk can be seen */
static void
t64_make_safe(advfs_log_pg_t *pg)
{
	uint32_t i;

	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++) {
		uint8_t *blk = (uint8_t *)pg + i * (ADVFS_PGSZ / ADVFS_PGSZ_IN_BLKS);

		memcpy(&pg->trlr.lsnOverwriteVal[i - 1], blk, sizeof(advfs_lsn_t));
		memcpy(blk, &pg->hdr.thisPageLSN, sizeof(advfs_lsn_t));
	}
	pg->hdr.pgSafe = ADVFS_W16(ADVFS_LOG_CLEAN);
}

/*
 * The record is complete.  Its pages go to the pages of the log from log->page
 * on, of the time before the call.  @redo is where a recovery starts, NULL for
 * this record.  @id is that of the transaction, not 0.  A record with the pass
 * ADVFS_T64_PASS_RBMT has to be in one page, as Tru64 takes no entries for tag 0
 * there.  Returns the number of pages.
 */
uint32_t
advfs_t64_rec_end(advfs_t64_rec_t *rec, advfs_t64_log_t *log, uint32_t id,
    uint8_t pass, const advfs_log_rec_addr_t *redo)
{
	const uint32_t pages = (rec->pos - 1) / SEG + 1;
	advfs_log_rec_addr_t first, none, start;
	advfs_t64_done_t done;
	uint32_t i;

	first.page = ADVFS_W16(log->page);
	first.offset = 0;
	first.lsn.num = ADVFS_W32(log->lsn);
	none.page = none.offset = ADVFS_W16(0xffff);
	none.lsn.num = 0;
	start = redo ? *redo : first;

	memset(&done, 0, sizeof(done));
	done.type = ADVFS_W32(ADVFS_T64_LOG_DONE);
	done.pass = pass;
	done.id = ADVFS_W32(id);
	done.dmn = log->dmn;
	done.redo = start;
	memcpy(t64_word(rec, 0), &done, sizeof(done));

	for (i = 0; i < pages; i++) {
		advfs_log_pg_t *pg = rec->pg[i];
		advfs_log_rec_hdr_t h;

		if (i)
			memcpy(t64_word(rec, i * SEG + ADDR_WORD), &start,
			    sizeof(start));
		h.nextRec = none;
		h.prevRec = log->last;
		h.prevClientRec = none;
		h.firstSeg = first;
		h.wordCnt = ADVFS_W32(ADVFS_LOG_REC_HDR_WORDS +
		    (i < pages - 1 ? SEG : rec->pos - i * SEG));
		h.clientWordCnt = ADVFS_W32(rec->pos);
		h.lsn.num = ADVFS_W32(log->lsn);
		h.segment = ADVFS_W32(i | (i < pages - 1 ?
		    ADVFS_LOG_MORE_SEGS : 0));
		memcpy((uint8_t *)pg + offsetof(advfs_log_pg_t, data), &h,
		    sizeof(h));

		pg->hdr.thisPageLSN = h.lsn;
		pg->hdr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
		pg->hdr.dmnId = log->dmn;
		pg->hdr.chkBit = 0;
		pg->hdr.curLastRec = 0;
		pg->hdr.prevLastRec = (int16_t)ADVFS_W16(0xffff);
		pg->hdr.firstLogRec = start;
		pg->trlr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
		pg->trlr.dmnId = log->dmn;
		t64_make_safe(pg);

		log->page = (log->page + 1) % log->pages;
		log->lsn = advfs_t64_lsn_add(log->lsn, 1);
	}
	log->last = first;
	return pages;
}
