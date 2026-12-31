/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_t64_replay.c -- the log of a domain made by Tru64 UNIX.
 *
 * Tru64 writes changes of metadata to the log first.  What did not get to its
 * place before a crash is only there, so without the log files look older than
 * they are, or damaged.  Here the changes are done in memory: afterwards all
 * reads of the volumes find the changed pages.  Only advfs_t64_replay_write()
 * writes them.
 *
 * The rules are those of advfs-linux/module/advfs_tru64_log.c, which has more
 * about them.  In short:
 *  - A change is a tree of parts.  Each has a record with the bytes that it
 *    changed, and the last one is that of the root, at level 0.
 *  - Without its root a change has to be taken back.  Tru64 has undo functions
 *    for that.  Here the records that these would undo are left out instead.
 *  - There are three passes: the table of the reserved files, the other
 *    reserved files, and all others.  Each finds its pages with what the one
 *    before has changed.
 *
 * was: ftx_recovery.c and ms_logger.c
 */

#include <stdlib.h>
#include <string.h>

#include "advfs/ods_tru64.h"
#include "advfs/advfs_errno.h"
#include "advfs_t64.h"
#include "advfs_t64_log.h"

#define ROOT_SET	(0U - 2U)	/* was: staticRootTagDirTag */
#define HDR_WORDS	ADVFS_LOG_REC_HDR_WORDS
#define MAX_PAGES	65536U		/* of the log */
#define MAX_WORDS	65536U		/* of a record */
#define MAX_OPEN	100U		/* changes at a time, as in Tru64 */
#define MAX_CHANGED	65536U		/* pages; a real log has far fewer */
/* The most records in a page.  Each of them takes a number and a half bit. */
#define PAGE_LSNS	(2U * (ADVFS_DATA_WORDS_PG / \
			    (HDR_WORDS + sizeof(advfs_t64_done_t) / 4U)))
#define NFILES		8U		/* maps that are kept */
#define MAX_READS	(1U << 26)	/* of one volume; no real log needs it */
#define BLK_WORDS	(ADVFS_BS_BLKSIZE / 4U)

enum pass { FIND = 0, META = 1, DATA = ADVFS_T64_PASS_DATA,
	RBMT = ADVFS_T64_PASS_RBMT,
	SHOW };				/* only for log->watch */

/* What a page of the log is */
#define LP_VALID	1U
#define LP_COMPLETE	2U	/* else its last record was taken off */

/* ------------------------------------------------------------------ */
/* Changed pages                                                      */
/* ------------------------------------------------------------------ */

struct ovl_page {
	uint64_t	 no;		/* place on the volume in pages */
	uint8_t		*data;
	uint8_t		*was;		/* before advfs_t64_change(), or NULL */
	uint32_t	 len;		/* less at the end of the volume */
};

/* A page of a bitfile that advfs_t64_change() has changed */
struct change {
	advfs_tag_t	 set, tag;	/* as on the disk */
	uint32_t	 page;
	uint64_t	 off;		/* its place on the volume in bytes */
	uint8_t		 was[ADVFS_PGSZ];
};

/* In front of the reads of a volume */
struct advfs_t64_ovl {
	advfs_io_ops_t	 under;
	struct ovl_page	*pg;		/* sorted */
	uint32_t	 n, alloc;
	uint32_t	 reads;
	/* Of the first volume only, as repairs are for domains with one */
	struct change	**ch;
	uint32_t	 nch, ch_alloc;
};

/* The first page that is not before no */
static uint32_t
ovl_at(const struct advfs_t64_ovl *o, uint64_t no)
{
	uint32_t lo = 0, hi = o->n, mid;

	while (lo < hi) {
		mid = lo + (hi - lo) / 2U;
		if (o->pg[mid].no < no)
			lo = mid + 1U;
		else
			hi = mid;
	}
	return lo;
}

static int
ovl_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	struct advfs_t64_ovl *o = ctx;
	uint64_t from, to, at;
	uint32_t i;
	int rc;

	rc = o->under.read(o->under.ctx, off, buf, len);
	if (rc != 0)
		return rc;
	if (o->reads < UINT32_MAX)
		o->reads++;
	for (i = ovl_at(o, off / ADVFS_PGSZ); i < o->n; i++) {
		at = o->pg[i].no * ADVFS_PGSZ;
		if (at >= off + len)
			break;
		from = at > off ? at : off;
		to = at + o->pg[i].len < off + len ? at + o->pg[i].len :
		    off + len;
		if (from >= to)
			continue;
		memcpy((uint8_t *)buf + (from - off), o->pg[i].data +
		    (from - at), (size_t)(to - from));
	}
	return 0;
}

/* Read a page of the volume, or what there is of its last one: pages of files
 * need not begin at a multiple of their size */
static int
under_read(const struct advfs_t64_ovl *o, uint64_t no, uint8_t *buf,
    uint32_t *len)
{
	uint32_t n;

	*len = ADVFS_PGSZ;
	if (o->under.read(o->under.ctx, no * ADVFS_PGSZ, buf, ADVFS_PGSZ) == 0)
		return ADVFS_E_OK;
	for (n = 0; n < ADVFS_PGSZ; n += ADVFS_BS_BLKSIZE) {
		if (o->under.read(o->under.ctx, no * ADVFS_PGSZ + n, buf + n,
		    ADVFS_BS_BLKSIZE) != 0)
			break;
	}
	*len = n;
	return n > 0 ? ADVFS_E_OK : ADVFS_E_IO;
}

/* The page for a change of its first need bytes, or less */
static int
ovl_get(struct advfs_t64_ovl *o, uint64_t no, uint32_t need, uint8_t **data)
{
	const uint32_t i = ovl_at(o, no);
	struct ovl_page *p;
	uint32_t n, len;

	if (i < o->n && o->pg[i].no == no) {
		*data = o->pg[i].data;
		return need <= o->pg[i].len ? ADVFS_E_OK : ADVFS_E_IO;
	}
	if (o->n == MAX_CHANGED)
		return ADVFS_E_CORRUPT;
	if (o->n == o->alloc) {
		n = o->alloc == 0 ? 64U : 2U * o->alloc;
		p = realloc(o->pg, n * sizeof(*p));
		if (p == NULL)
			return ADVFS_E_NOMEM;
		o->pg = p;
		o->alloc = n;
	}
	*data = malloc(ADVFS_PGSZ);
	if (*data == NULL)
		return ADVFS_E_NOMEM;
	if (under_read(o, no, *data, &len) != ADVFS_E_OK || need > len) {
		free(*data);
		return ADVFS_E_IO;
	}
	memmove(&o->pg[i + 1U], &o->pg[i], (o->n - i) * sizeof(*p));
	o->pg[i].no = no;
	o->pg[i].data = *data;
	o->pg[i].was = NULL;
	o->pg[i].len = len;
	o->n++;
	return ADVFS_E_OK;
}

static int
ovl_write(struct advfs_t64_ovl *o, uint64_t off, const uint8_t *buf,
    uint32_t len)
{
	uint32_t at, n;
	uint8_t *data;
	int rc;

	while (len > 0) {
		at = (uint32_t)(off % ADVFS_PGSZ);
		n = ADVFS_PGSZ - at < len ? ADVFS_PGSZ - at : len;
		rc = ovl_get(o, off / ADVFS_PGSZ, at + n, &data);
		if (rc != ADVFS_E_OK)
			return rc;
		memcpy(data + at, buf, n);
		off += n;
		buf += n;
		len -= n;
	}
	return ADVFS_E_OK;
}

static int
ovl_new(advfs_t64_t *t)
{
	const uint32_t nvol = t->dom->nvol;
	uint32_t i;

	t->ovl = calloc(nvol, sizeof(*t->ovl));
	if (t->ovl == NULL)
		return ADVFS_E_NOMEM;
	for (i = 0; i < nvol; i++) {
		t->ovl[i].under = t->dom->vol[i].io;
		t->dom->vol[i].io.read = ovl_read;
		t->dom->vol[i].io.write = NULL;
		t->dom->vol[i].io.ctx = &t->ovl[i];
	}
	return ADVFS_E_OK;
}

void
advfs_t64_replay_free(advfs_t64_t *t)
{
	uint32_t i, k;

	for (i = 0; t->ovl != NULL && i < t->dom->nvol; i++) {
		t->dom->vol[i].io = t->ovl[i].under;
		for (k = 0; k < t->ovl[i].n; k++) {
			free(t->ovl[i].pg[k].data);
			free(t->ovl[i].pg[k].was);
		}
		for (k = 0; k < t->ovl[i].nch; k++)
			free(t->ovl[i].ch[k]);
		free(t->ovl[i].pg);
		free(t->ovl[i].ch);
	}
	free(t->ovl);
	t->ovl = NULL;
}

/* How many pages are not the same as on the disk */
static int
ovl_count(const advfs_t64_t *t, uint32_t *n)
{
	const struct advfs_t64_ovl *o;
	uint8_t buf[ADVFS_PGSZ];
	uint32_t i, k, len;

	*n = 0;
	for (i = 0; i < t->dom->nvol; i++) {
		o = &t->ovl[i];
		for (k = 0; k < o->n; k++) {
			if (under_read(o, o->pg[k].no, buf, &len) !=
			    ADVFS_E_OK || len != o->pg[k].len)
				return ADVFS_E_IO;
			*n += memcmp(buf, o->pg[k].data, len) != 0;
		}
	}
	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* Pages and records of the log                                       */
/* ------------------------------------------------------------------ */

/* A change without its root so far, and its last record */
struct tree {
	uint32_t	 id, lsn;
	uint32_t	 page, off;
	bool		 undo;
};

struct log {
	advfs_t64_t	*t;
	advfs_t64_replay_t *res;
	const advfs_t64_watch_t *watch;	/* or NULL */
	advfs_domain_id_t dmn;
	uint32_t	 log_tag, dir_tag;	/* both negative */
	advfs_log_pg_t	*pg;
	uint8_t		*state;		/* of each page, LP_* */
	uint8_t		*look;		/* what it is for log->watch */
	uint32_t	 pages;
	uint32_t	 end;		/* the last page */

	uint32_t	*rec;		/* the current record */
	/* Only for newer_find() */
	bool		 absent;	/* a page lacks what it changed */
	bool		 whole;		/* all of it can be read */
	uint32_t	 nhave;		/* whole records that the disk has, */
	uint32_t	 nlack;		/* or lacks, */
	uint32_t	 later_have;	/* and those that start behind */
	uint32_t	 later_lack;	/* the first page that is missing */
	uint8_t		*lost;		/* its words from damaged blocks */
	struct seen	*seen;		/* pages with changes behind the end */
	uint32_t	 nseen;
	uint64_t	 work;		/* what the search has cost */
	uint32_t	 bytes;
	uint32_t	 lsn;
	advfs_log_rec_addr_t before;	/* the one that undo goes on with */

	struct tree	 open[MAX_OPEN];
	uint32_t	 nopen;
	uint32_t	*undone;	/* LSNs of records not to apply */
	uint32_t	 nundone, undone_alloc;

	/* The maps that lead to the pages: for each volume its RBMT, BMT and
	 * storage bitmap, and the directory of the filesets */
	advfs_map_t	*rsvd;
	advfs_map_t	 dir;
	/* The last fileset and the last files that were changed */
	bool		 have_set;
	advfs_tag_t	 set_tag;
	advfs_map_t	 set;
	struct changed {
		bool		 have;
		advfs_tag_t	 set, tag;
		advfs_map_t	 map;
	} file[NFILES];
	uint32_t	 nfile;		/* the next one to be replaced */
};

static int
fail(struct log *log, const char *why)
{
	log->res->why = why;
	return ADVFS_E_CORRUPT;
}

static uint32_t *
word_of(advfs_log_pg_t *pg, uint32_t blk)
{
	return (uint32_t *)(void *)((uint8_t *)pg + blk * ADVFS_BS_BLKSIZE);
}

static const advfs_log_rec_hdr_t *
rec_hdr(const advfs_log_pg_t *pg, uint32_t off)
{
	const advfs_log_rec_hdr_t *rh;
	uint32_t words;

	if (off > ADVFS_DATA_WORDS_PG - HDR_WORDS)
		return NULL;
	rh = (const void *)((const uint8_t *)pg->data + 4U * (size_t)off);
	words = ADVFS_R32(rh->wordCnt);
	if (words <= HDR_WORDS || words > ADVFS_DATA_WORDS_PG - off)
		return NULL;
	return rh;
}

/* Whether the header and the trailer are those of a page of this log */
static bool
is_page(const struct log *log, const advfs_log_pg_t *pg)
{
	return ADVFS_R32(pg->hdr.pgType) == ADVFS_PGT_FTXLOG &&
	    ADVFS_R32(pg->trlr.pgType) == ADVFS_PGT_FTXLOG &&
	    memcmp(&pg->hdr.dmnId, &log->dmn, sizeof(log->dmn)) == 0 &&
	    memcmp(&pg->trlr.dmnId, &log->dmn, sizeof(log->dmn)) == 0;
}

/*
 * The first word of each block has the LSN of the page, and the words that
 * belong there are in the trailer.  If the last write of the page did not reach
 * all blocks, its last record can be damaged.  Then the one before is the last.
 */
static uint8_t
page_fix(advfs_log_pg_t *pg)
{
	const uint32_t lsn = ADVFS_R32(pg->hdr.thisPageLSN.num);
	const uint32_t hdr = sizeof(pg->hdr) / 4U;
	const int last = (int16_t)ADVFS_R16(pg->hdr.curLastRec);
	int prev = (int16_t)ADVFS_R16(pg->hdr.prevLastRec);
	const advfs_log_rec_hdr_t *l, *p;
	uint32_t words[ADVFS_PGSZ_IN_BLKS];
	uint32_t i, w, from, to, need, torn = 0;

	if (lsn == 0 || ADVFS_R32(pg->hdr.pgType) != ADVFS_PGT_FTXLOG ||
	    ADVFS_R32(pg->trlr.pgType) != ADVFS_PGT_FTXLOG ||
	    memcmp(&pg->hdr.dmnId, &pg->trlr.dmnId, sizeof(pg->hdr.dmnId)) !=
	    0)
		return 0;
	if (ADVFS_R16(pg->hdr.pgSafe) == 0)
		return LP_VALID | LP_COMPLETE;
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++) {
		w = ADVFS_R32(*word_of(pg, i));
		if ((w & ~1U) != lsn)
			return 0;
		if (((w & 1U) != 0) != (ADVFS_R16(pg->hdr.chkBit) != 0))
			torn |= 1U << i;
	}
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++) {
		words[i] = *word_of(pg, i);
		memcpy(word_of(pg, i), &pg->trlr.lsnOverwriteVal[i - 1U], 4);
	}
	if (torn == 0)
		return LP_VALID | LP_COMPLETE;

	l = last < 0 ? NULL : rec_hdr(pg, (uint32_t)last);
	if (l == NULL || prev == last)
		goto bad;		/* it was the only one */
	if (prev < 0) {
		/* The first block is from the first write of the page, and
		 * that one was complete.  Only what came later is missing. */
		prev = last;
	} else {
		/* The blocks behind the record before, up to the last one */
		p = rec_hdr(pg, (uint32_t)prev);
		if (p == NULL)
			goto bad;
		from = ((uint32_t)prev + ADVFS_R32(p->wordCnt) + hdr) /
		    BLK_WORDS;
		if (from == 0)
			from = 1;
		to = ((uint32_t)last + ADVFS_R32(l->wordCnt) + hdr) /
		    BLK_WORDS;
		if (to > ADVFS_PGSZ_IN_BLKS - 1U)
			to = ADVFS_PGSZ_IN_BLKS - 1U;
		need = 1U << (ADVFS_PGSZ_IN_BLKS - 1U);
		for (i = from; i <= to; i++)
			need |= 1U << i;
		if (to == 0 || (torn & need) == 0)
			return LP_VALID | LP_COMPLETE;
	}
	memset(&pg->data[prev], 0, sizeof(advfs_log_rec_addr_t));
	pg->hdr.curLastRec = pg->hdr.prevLastRec;
	if (prev == last)
		pg->hdr.curLastRec = ADVFS_W16((uint16_t)last);
	return LP_VALID;
bad:
	/* What tells which blocks were written, for half_written() */
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++)
		*word_of(pg, i) = words[i];
	return 0;
}

/* Its address is 0 or -1 then, but the LSN is always 0 */
static bool
is_last(const advfs_log_rec_hdr_t *rh)
{
	return rh->nextRec.lsn.num == 0;
}

/* A record can look like the last one of its page because it is damaged */
static bool
is_short(const advfs_log_pg_t *pg, uint32_t off)
{
	return (int16_t)ADVFS_R16(pg->hdr.curLastRec) != (int)off;
}

/*
 * Read the record at *page, *off and go to the next one.  With *last that was
 * the last one, and *page and *off are not valid then.  log->bytes is 0 if it
 * is not complete.
 */
static int
rec_read(struct log *log, uint32_t *page, uint32_t *off, bool *last)
{
	const advfs_log_rec_hdr_t *rh;
	uint32_t words = 0, total = 0, n, next;
	bool first = true, more;

	log->bytes = 0;
	*last = false;
	for (;; first = false) {
		rh = log->state[*page] == 0 ? NULL :
		    rec_hdr(&log->pg[*page], *off);
		if (rh == NULL)
			return fail(log, "a record is damaged");
		if (first) {
			total = ADVFS_R32(rh->clientWordCnt);
			log->lsn = ADVFS_R32(rh->lsn.num);
			log->before = rh->prevClientRec;
		}
		n = ADVFS_R32(rh->wordCnt) - HDR_WORDS;
		if (total > MAX_WORDS || n > total - words)
			return fail(log, "a record is damaged");
		memcpy(log->rec + words, (const uint8_t *)rh + sizeof(*rh),
		    n * 4U);
		words += n;
		more = (ADVFS_R32(rh->segment) & ADVFS_LOG_MORE_SEGS) != 0;
		if (!is_last(rh)) {
			next = ADVFS_R16(rh->nextRec.offset);
			if (ADVFS_R16(rh->nextRec.page) != *page ||
			    next <= *off)
				return fail(log, "a record leads to a wrong "
				    "place");
			*off = next;
		} else if (*page == log->end) {
			*last = true;
		} else {
			if (is_short(&log->pg[*page], *off))
				return fail(log, "a record is damaged");
			*page = (*page + 1U) % log->pages;
			*off = 0;
		}
		if (more && !*last)
			continue;
		if (words == total && total * 4U >= sizeof(advfs_t64_done_t))
			log->bytes = total * 4U;
		else if (!*last)
			return fail(log, "a record is damaged");
		return ADVFS_E_OK;
	}
}

/* ------------------------------------------------------------------ */
/* Where the log begins and ends                                      */
/* ------------------------------------------------------------------ */

/* Take the page before this one as the end.  It can be missing, too: then
 * never_written() has to accept it. */
static int
end_before(struct log *log, uint32_t page, bool *again)
{
	uint32_t i;

	*again = true;
	for (i = 1; i < log->pages / 4U; i++) {
		log->end = (page + log->pages - i) % log->pages;
		if (log->state[log->end] != 0)
			return ADVFS_E_OK;
	}
	return fail(log, "its end is damaged");
}

/* The last record of a page tells where the recovery starts.  With *again that
 * record is not complete, and log->end is now an earlier page. */
static int
start_find(struct log *log, uint32_t page, advfs_log_rec_addr_t *start,
    bool *again)
{
	const advfs_log_rec_hdr_t *rh;
	const advfs_t64_done_t *done;
	uint32_t at = 0, first, lsn;

	*again = false;
	while ((rh = rec_hdr(&log->pg[page], at)) != NULL && !is_last(rh))
		at += ADVFS_R32(rh->wordCnt);
	if (rh == NULL)
		return fail(log, "its last record is damaged");
	log->res->cut |= is_short(&log->pg[page], at);
	/* The first part of a record always has all of this */
	if ((ADVFS_R32(rh->segment) & ~ADVFS_LOG_MORE_SEGS) != 0) {
		first = ADVFS_R16(rh->firstSeg.page);
		lsn = ADVFS_R32(rh->firstSeg.lsn.num);
		if (first >= log->pages)
			return fail(log, "its last record is damaged");
		rh = log->state[first] == 0 ? NULL : rec_hdr(&log->pg[first],
		    ADVFS_R16(rh->firstSeg.offset));
		if (rh == NULL || ADVFS_R32(rh->lsn.num) != lsn) {
			/* The page is from an earlier round */
			if (first == page)
				return fail(log, "its last record is damaged");
			return end_before(log, first, again);
		}
	}
	if ((ADVFS_R32(rh->wordCnt) - HDR_WORDS) * 4U < sizeof(*done))
		return fail(log, "its last record is damaged");
	done = (const void *)((const uint8_t *)rh + sizeof(*rh));
	*start = done->redo;
	return ADVFS_R16(start->page) < log->pages ? ADVFS_E_OK :
	    fail(log, "its last record is damaged");
}

/* Go through the pages of the recovery.  With *again log->end is now an earlier
 * page. */
static int
range_check(struct log *log, bool *again)
{
	const advfs_log_rec_hdr_t *rh;
	advfs_log_rec_addr_t start;
	uint32_t i, page, n, l, first, lsn = 0;
	int rc = start_find(log, log->end, &start, again);

	if (rc != ADVFS_E_OK || *again)
		return rc;
	page = ADVFS_R16(start.page);
	first = ADVFS_R32(start.lsn.num);
	n = (log->end + log->pages - page) % log->pages + 1U;
	for (i = 0; i < n; i++, page = (page + 1U) % log->pages) {
		l = ADVFS_R32(log->pg[page].hdr.thisPageLSN.num);
		if (log->state[page] == 0 || (i > 0 ?
		    advfs_t64_lsn_gt(lsn, l) :
		    advfs_t64_lsn_gt(first, l + PAGE_LSNS)))
			return end_before(log, page, again);
		/* What is left of this one was on the disk before */
		if (!(log->state[page] & LP_COMPLETE) && i < n - 1U) {
			log->end = page;
			*again = true;
			return ADVFS_E_OK;
		}
		lsn = l;
	}
	log->res->first = ADVFS_R16(start.page);
	log->res->last = log->end;
	rh = rec_hdr(&log->pg[log->res->first], ADVFS_R16(start.offset));
	return rh != NULL && ADVFS_R32(rh->lsn.num) == first ? ADVFS_E_OK :
	    fail(log, "the first record that counts is not there");
}

/* Whether no record was ever written to a page.  A new log has the header and
 * the trailer in each page, and the number of the page in its first word. */
static bool
is_blank(const advfs_log_pg_t *pg)
{
	uint32_t i;

	if (ADVFS_R32(pg->hdr.pgType) != ADVFS_PGT_FTXLOG ||
	    ADVFS_R32(pg->trlr.pgType) != ADVFS_PGT_FTXLOG ||
	    memcmp(&pg->hdr.dmnId, &pg->trlr.dmnId, sizeof(pg->hdr.dmnId)) !=
	    0)
		return false;
	for (i = 1; i < ADVFS_DATA_WORDS_PG && pg->data[i] == 0; i++)
		continue;
	return i == ADVFS_DATA_WORDS_PG && pg->hdr.thisPageLSN.num == 0;
}

/* What a page is for a program that shows it, after page_fix() */
static enum advfs_t64_logpg
page_look(const struct log *log, const advfs_log_pg_t *pg, uint8_t state)
{
	if (!is_page(log, pg))
		return ADVFS_T64_LOGPG_BAD;
	if (is_blank(pg))
		return ADVFS_T64_LOGPG_BLANK;
	if (state == 0)
		return ADVFS_T64_LOGPG_TORN;
	return (state & LP_COMPLETE) != 0 ? ADVFS_T64_LOGPG_OK :
	    ADVFS_T64_LOGPG_CUT;
}

/*
 * Whether the records of a page are all there, and one of them begins in a
 * block that should still have what was there before.  Then the block was
 * written, and only its first word is damaged.
 */
static bool
is_written(const advfs_log_pg_t *page, uint32_t old, uint32_t last)
{
	const uint32_t hdr = sizeof(page->hdr) / 4U;
	const advfs_log_rec_hdr_t *rh;
	uint32_t i, at = 0, next;
	advfs_log_pg_t pg = *page;
	bool found = false;

	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++)
		memcpy(word_of(&pg, i), &pg.trlr.lsnOverwriteVal[i - 1U], 4);
	for (;;) {
		rh = rec_hdr(&pg, at);
		if (rh == NULL || !advfs_t64_lsn_gt(ADVFS_R32(rh->lsn.num),
		    last))
			return false;
		found |= (old >> ((at + hdr) / BLK_WORDS) & 1U) != 0;
		if (is_last(rh))
			return found && !is_short(&pg, at);
		next = ADVFS_R16(rh->nextRec.offset);
		if (next != at + ADVFS_R32(rh->wordCnt))
			return false;
		at = next;
	}
}

/*
 * Whether a block of a page can have this LSN from a crash before.  The recovery
 * puts its record right behind the end, and the newer pages of that write stay
 * behind it until the log comes there.  They are only a little newer than the
 * last page before the record, and the record is far behind them.
 */
static bool
was_left(const struct log *log, uint32_t page, uint32_t lsn)
{
	const uint32_t gap = log->pages / 4U * PAGE_LSNS;
	uint32_t i, k, l, dist, next = 0;

	for (i = 0; i <= ADVFS_T64_LOG_WRITE; i++) {
		k = (log->end + log->pages - i) % log->pages;
		if (log->state[k] == 0)
			continue;
		l = ADVFS_R32(log->pg[k].hdr.thisPageLSN.num);
		if (advfs_t64_lsn_gt(l, lsn)) {
			next = l;
			continue;
		}
		dist = (page + log->pages - k) % log->pages;
		return next != 0 && next - l > gap && lsn - l <=
		    dist * PAGE_LSNS && dist <= ADVFS_T64_LOG_WRITE;
	}
	return false;
}

/*
 * Whether a block of a page can have this LSN from the round before.  Behind
 * the newest page are the oldest ones, which come after it in that
 * round.  Without an LSN there was none: then the pages up to the last one of
 * the log cannot be from it, either.
 */
static bool
was_before(const struct log *log, uint32_t page, uint32_t newest, uint32_t lsn)
{
	/* A recovery leaves a gap, see advfs_t64_log_init() */
	const uint32_t most = log->pages / 2U * PAGE_LSNS + PAGE_LSNS;
	const uint32_t last = ADVFS_R32(log->pg[log->end].hdr.thisPageLSN.num);
	uint32_t i, next, l;

	for (i = page + 1U; lsn == 0 && i < log->pages; i++) {
		l = ADVFS_R32(log->pg[i].hdr.thisPageLSN.num);
		if (log->state[i] != 0 && !advfs_t64_lsn_gt(l, last))
			return false;
	}
	if (lsn == 0)
		return true;
	for (i = 1; i <= ADVFS_T64_LOG_WRITE; i++) {
		next = (newest + i) % log->pages;
		if (log->state[next] == 0)
			continue;
		l = ADVFS_R32(log->pg[next].hdr.thisPageLSN.num);
		return advfs_t64_lsn_gt(l, lsn) && l - lsn <=
		    (next + log->pages - page) % log->pages * most;
	}
	return false;
}

/*
 * Whether only some blocks of a page behind the end were written, and the
 * others still have what was there before, or nothing.  All that was written
 * has an LSN behind last: that of the write before the crash, or of the record
 * that the recovery puts right behind the end, which is far behind the newest
 * page.  A crash can stop both, one after the other.  Tru64 counts the LSN of
 * that record from the last one in front of it, and this program from the
 * newest page.  So there can be two of them, if both stopped.
 */
static bool
half_written(const struct log *log, uint32_t page, uint32_t newest,
    uint32_t last)
{
	const uint32_t most = advfs_t64_lsn_add(log->res->lsn, log->pages *
	    PAGE_LSNS);
	const uint32_t near = log->pages / 4U * PAGE_LSNS;
	const advfs_log_pg_t *pg = &log->pg[page];
	uint32_t i, k, l, new[3] = { 0, 0, 0 }, old = 0, blks = 0, bits = 0;
	uint32_t n = 0;

	for (i = 0; i < ADVFS_PGSZ_IN_BLKS; i++) {
		if (i == 0) {
			l = ADVFS_R32(pg->hdr.thisPageLSN.num);
		} else {
			memcpy(&l, (const uint8_t *)pg + i * ADVFS_BS_BLKSIZE,
			    sizeof(l));
			l = ADVFS_R32(l);
			bits |= 1U << (l & 1U);
			l &= ~1U;
		}
		if (l != 0 && advfs_t64_lsn_gt(l, last)) {
			k = advfs_t64_lsn_gt(l, log->res->lsn);
			if (k == 1U && new[1] != 0 && l != new[1])
				k = 2;
			if ((new[k] != 0 && l != new[k]) ||
			    advfs_t64_lsn_gt(l, most) || (k == 2U &&
			    l - new[1] > near && new[1] - l > near))
				return false;
			n += new[k] == 0;
			new[k] = l;
		} else {
			if (blks != 0 && l != old)
				return false;
			blks |= 1U << i;
			old = l;
		}
	}
	if (blks == 0 && n < 2U)
		return bits == 3U;	/* its second write is not complete */
	return n > 0 && (blks == 0 ||
	    ((was_before(log, page, newest, old) ||
	    was_left(log, page, old)) && !is_written(pg, blks, last)));
}

/*
 * Whether the pages that are missing between the end and the newest page still
 * have what was there before.  They are written together, so after a crash some
 * can be on the disk without those in front of them, or only a part of one.
 * Many of them are no single write, and a page that has something else was
 * damaged.
 */
static bool
never_written(const struct log *log, uint32_t newest)
{
	const uint32_t last = ADVFS_R32(log->pg[log->end].hdr.thisPageLSN.num);
	uint32_t i, n = 0, l;
	const uint32_t dist = (newest + log->pages - log->end) % log->pages;

	if (dist >= log->pages / 4U)
		return false;
	for (i = 1; i < dist; i++) {
		const uint32_t page = (log->end + i) % log->pages;

		l = ADVFS_R32(log->pg[page].hdr.thisPageLSN.num);
		if (log->state[page] != 0 && advfs_t64_lsn_gt(l, last))
			continue;
		if (!is_page(log, &log->pg[page]) || (log->state[page] == 0 &&
		    !is_blank(&log->pg[page]) &&
		    !half_written(log, page, newest, last)))
			return false;
		n++;
	}
	return n > 0;
}

/* Pages can reach the disk in any order.  So the log ends before the first one
 * that is missing.  With *none nothing was ever written to it. */
static int
end_find(struct log *log, bool *none)
{
	uint32_t i, l, lsn = 0, used = 0, newest;
	bool any = false, again;
	int rc;

	for (i = 0; i < log->pages; i++) {
		l = ADVFS_R32(log->pg[i].hdr.thisPageLSN.num);
		used += l != 0;
		if (log->state[i] != 0 && (!any || advfs_t64_lsn_gt(l, lsn))) {
			any = true;
			log->end = i;
			lsn = l;
		}
	}
	*none = log->res->none = !any;
	log->res->junk = !any && used > 0;
	if (!any) {
		/* Before the very first record is complete nothing happened */
		return used > 1U || (used == 1U &&
		    log->pg[0].hdr.thisPageLSN.num == 0) ?
		    fail(log, "all of its pages are damaged") : ADVFS_E_OK;
	}
	newest = log->end;
	log->res->lsn = lsn;
	i = (newest + 1U) % log->pages;
	log->res->torn = log->state[i] == 0 && !is_blank(&log->pg[i]);
	/* The start of the recovery can be another one for another end */
	for (i = 0; i < log->pages; i++) {
		rc = range_check(log, &again);
		if (rc != ADVFS_E_OK)
			return rc;
		if (again)
			continue;
		log->res->left = (newest + log->pages - log->end) % log->pages;
		if (log->end != newest && never_written(log, newest))
			log->res->torn = true;
		else
			log->res->cut |= log->end != newest;
		log->res->torn |= !(log->state[log->end] & LP_COMPLETE);
		return ADVFS_E_OK;
	}
	return fail(log, "no part of it is complete");
}

/* ------------------------------------------------------------------ */
/* Where the changed pages are                                        */
/* ------------------------------------------------------------------ */

static int
remap(const struct log *log, uint32_t vd, uint32_t cell, advfs_map_t *map)
{
	const advfs_cell_ref_t c = { vd, 0, cell };

	advfs_map_free(map);
	return advfs_t64_map(log->t, true, &c, map);
}

static uint32_t
bmt_cell(const struct log *log)
{
	return log->t->version >= ADVFS_T64_RBMT_VERSION ?
	    ADVFS_T64_CELL_BMT : ADVFS_T64_CELL_RBMT;
}

/* All that is needed to find the pages of the next pass */
static int
remap_all(struct log *log)
{
	const uint32_t dir = 0U - log->dir_tag;
	advfs_dom_t *dom = log->t->dom;
	advfs_volume_t *v;
	uint32_t i;
	int rc = ADVFS_E_OK;

	for (i = 0; i < dom->nvol && rc == ADVFS_E_OK; i++) {
		v = &dom->vol[i];
		if (bmt_cell(log) == ADVFS_T64_CELL_BMT)
			rc = remap(log, v->vd, ADVFS_T64_CELL_RBMT,
			    &v->rsv[ADVFS_RSV_RBMT]);
		if (rc == ADVFS_E_OK)
			rc = remap(log, v->vd, bmt_cell(log),
			    &v->rsv[ADVFS_RSV_BMT]);
		if (rc == ADVFS_E_OK)
			rc = remap(log, v->vd, ADVFS_T64_CELL_SBM,
			    &log->rsvd[i]);
	}
	if (rc == ADVFS_E_OK)
		rc = remap(log, dir / ADVFS_T64_RSVD_TAGS,
		    dir % ADVFS_T64_RSVD_TAGS, &log->dir);
	return rc;
}

static bool
place_of(const advfs_map_t *map, uint32_t page, uint32_t *vd, uint64_t *off)
{
	const advfs_run_t *r = advfs_map_run(map, page);

	if (r == NULL || r->blk == ADVFS_XTNT_TERM ||
	    r->blk == ADVFS_PERM_HOLE_START)
		return false;
	*vd = r->vd;
	*off = (r->blk + (uint64_t)(page - r->page) * ADVFS_T64_PG_BLKS) *
	    ADVFS_BS_BLKSIZE;
	return true;
}

/* Where a page of a reserved file is */
static int
find_rsvd(struct log *log, uint32_t num, uint32_t page, uint32_t *vd,
    uint64_t *off)
{
	const uint32_t in = (0U - num) / ADVFS_T64_RSVD_TAGS;
	const uint32_t cell = (0U - num) % ADVFS_T64_RSVD_TAGS;
	advfs_volume_t *v = advfs_dom_vol(log->t->dom, in);
	advfs_map_t *map;
	int rc;

	if (cell == ADVFS_T64_CELL_SETDIR && num == log->dir_tag)
		map = &log->dir;
	else if (v == NULL)
		return fail(log, "it changes a volume that is not here");
	else if (cell == bmt_cell(log))
		map = &v->rsv[ADVFS_RSV_BMT];
	else if (cell == ADVFS_T64_CELL_RBMT)
		map = &v->rsv[ADVFS_RSV_RBMT];
	else if (cell == ADVFS_T64_CELL_SBM)
		map = &log->rsvd[v - log->t->dom->vol];
	else
		return fail(log, "it changes a file that is never logged");
	if (place_of(map, page, vd, off))
		return ADVFS_E_OK;
	/* The record before can have added the page to the file */
	rc = remap(log, in, cell, map);
	if (rc != ADVFS_E_OK)
		return rc;
	return place_of(map, page, vd, off) ? ADVFS_E_OK :
	    fail(log, "it changes a page of the metadata that is not there");
}

/* The map of a file, or of the tag directory of a fileset.  ADVFS_E_NOENT: a
 * later change has removed it, or its pages are not logged. */
static int
file_open(const struct log *log, const advfs_map_t *dir, uint32_t set,
    const advfs_tag_t *want, advfs_map_t *map)
{
	const uint32_t num = ADVFS_R32(want->num), seq = ADVFS_R32(want->seq);
	const advfs_t64_cl_attr_t *ca;
	advfs_cell_ref_t c;
	advfs_mcell_t mc;
	advfs_tag_t tag;
	uint32_t len, safety;
	int rc;

	advfs_map_free(map);
	/* The changes before can have added pages, so this asks each time */
	rc = advfs_t64_tag(log->t, dir, advfs_t64_tag_limit(log->t, dir), num,
	    &tag, &c);
	if (rc == ADVFS_E_OK && seq != 0 && seq != tag.seq)
		rc = ADVFS_E_NOENT;
	if (rc == ADVFS_E_OK)
		rc = advfs_t64_cell(log->t, false, &c, &mc);
	if (rc != ADVFS_E_OK)
		return rc == ADVFS_E_IO ? rc : ADVFS_E_NOENT;
	if (ADVFS_R32(mc.tag.num) != num || ADVFS_R32(mc.bfSetTag.num) != set)
		return ADVFS_E_NOENT;
	/* The attributes for clients are behind those of the bitfile */
	ca = advfs_t64_rec(log->t, false, &c, ADVFS_BSR_ATTR,
	    sizeof(advfs_t64_attr_t) + sizeof(*ca), &len, &mc);
	if (ca == NULL)
		return ADVFS_E_NOENT;
	ca = (const void *)((const uint8_t *)ca + sizeof(advfs_t64_attr_t));
	safety = ADVFS_R32(ca->dataSafety);
	if (safety != ADVFS_T64_SAFE_AGENT && safety != ADVFS_T64_SAFE_TEMP)
		return ADVFS_E_NOENT;
	return advfs_t64_map(log->t, false, &c, map);
}

static bool
same_tag(const advfs_tag_t *a, const advfs_tag_t *b)
{
	return a->num == b->num && a->seq == b->seq;
}

/* Where a page of a file is */
static int
find_page(struct log *log, const advfs_t64_redo_t *redo, uint32_t *vd,
    uint64_t *off)
{
	const uint32_t set = ADVFS_R32(redo->set_tag.num);
	const bool root = set == ROOT_SET;
	const bool have = root || (log->have_set && same_tag(&log->set_tag,
	    &redo->set_tag));
	struct changed *f;
	uint32_t i, k;
	int rc;

	if (!root && (int32_t)set <= 0)
		return ADVFS_E_NOENT;
	for (i = 0; i < NFILES; i++) {
		f = &log->file[i];
		if (f->have && same_tag(&f->set, &redo->set_tag) &&
		    same_tag(&f->tag, &redo->tag))
			break;
	}
	for (k = 0; k < log->t->dom->nvol && (!have || i == NFILES); k++) {
		if (log->t->ovl[k].reads > MAX_READS)
			return fail(log, "it takes too long to find what it "
			    "changes");
	}
	if (!have) {
		log->have_set = false;
		rc = file_open(log, &log->dir, ROOT_SET, &redo->set_tag,
		    &log->set);
		if (rc != ADVFS_E_OK)
			return rc;
		log->have_set = true;
		log->set_tag = redo->set_tag;
	}
	if (i == NFILES) {
		f = &log->file[log->nfile];
		log->nfile = (log->nfile + 1U) % NFILES;
		f->have = false;
		rc = file_open(log, root ? &log->dir : &log->set, set,
		    &redo->tag, &f->map);
		if (rc != ADVFS_E_OK)
			return rc;
		f->have = true;
		f->set = redo->set_tag;
		f->tag = redo->tag;
	}
	return place_of(&f->map, ADVFS_R32(redo->page), vd, off) ?
	    ADVFS_E_OK : ADVFS_E_NOENT;
}

/* ------------------------------------------------------------------ */
/* The passes                                                         */
/* ------------------------------------------------------------------ */

static uint64_t
words_up(uint64_t bytes)
{
	return (bytes + 3U) & ~(uint64_t)3U;
}

/* Find the page of a change that belongs to this pass.  ADVFS_E_NOENT: it does
 * not, or the page is gone. */
static int
redo_place(struct log *log, enum pass pass, const advfs_t64_redo_t *redo,
    uint32_t *vd, uint64_t *off)
{
	const advfs_t64_done_t *done = (const void *)log->rec;
	const uint32_t num = ADVFS_R32(redo->tag.num);
	const bool own = done->pass == (uint8_t)pass;

	if (redo->count == 0)
		return ADVFS_E_NOENT;
	if ((int32_t)num < 0) {
		if (pass == RBMT ? own : pass == META && done->pass != RBMT)
			return find_rsvd(log, num, ADVFS_R32(redo->page), vd,
			    off);
		return ADVFS_E_NOENT;
	}
	return pass == DATA && own ? find_page(log, redo, vd, off) :
	    ADVFS_E_NOENT;
}

/* Apply the changes of a record that belong to this pass */
static int
redo_apply(struct log *log, enum pass pass)
{
	const uint8_t *rec = (const uint8_t *)log->rec;
	const advfs_t64_done_t *done = (const void *)rec;
	const advfs_t64_redo_t *redo;
	const advfs_t64_range_t *x;
	const advfs_t64_watch_t *w = log->watch;
	uint32_t left, count, i, off, len, vd = 0;
	uint64_t pos = sizeof(*done), at = 0;
	const advfs_volume_t *v;
	int rc;

	pos += words_up(ADVFS_R32(done->undo_bytes));
	pos += words_up(ADVFS_R32(done->root_done_bytes));
	pos += words_up(ADVFS_R32(done->op_redo_bytes));
	if (pos > log->bytes)
		return fail(log, "a record is damaged");
	while (pos < log->bytes) {
		redo = (const void *)(rec + pos);
		left = log->bytes - (uint32_t)pos;
		if (left < sizeof(*redo))
			return fail(log, "a record is damaged");
		count = ADVFS_R32(redo->count);
		if (count > (left - sizeof(*redo)) / sizeof(*x))
			return fail(log, "a record is damaged");
		x = (const void *)(rec + pos + sizeof(*redo));
		pos += sizeof(*redo) + (uint64_t)count * sizeof(*x);
		rc = redo_place(log, pass, redo, &vd, &at);
		if (rc != ADVFS_E_OK && rc != ADVFS_E_NOENT)
			return rc;
		v = rc == ADVFS_E_OK ? advfs_dom_vol(log->t->dom, vd) : NULL;
		for (i = 0; i < count; i++) {
			off = ADVFS_R32(x[i].off);
			len = ADVFS_R32(x[i].len);
			/* With the same alignment as in the page */
			pos += off & 3U;
			if (off > ADVFS_PGSZ || len > ADVFS_PGSZ - off ||
			    pos + len > log->bytes)
				return fail(log, "a record is damaged");
			if (v != NULL) {
				rc = ovl_write(&log->t->ovl[v -
				    log->t->dom->vol], at + off, rec + pos,
				    len);
				if (rc != ADVFS_E_OK)
					return rc;
			}
			pos = words_up(pos + len);
		}
		if (w != NULL && pass == SHOW)
			w->change(w->ctx, redo, x);
		else if (w != NULL && v != NULL)
			w->apply(w->ctx, log->lsn, (uint32_t)pass, redo, x, vd,
			    at);
	}
	return ADVFS_E_OK;
}

/*
 * Note which changes have their root.  That can have work to do that begins
 * after it, such as to make a new file valid.  The last root, when all of that
 * is done, is not a member of anything.
 */
static int
track(struct log *log, uint32_t page, uint32_t off)
{
	const advfs_t64_done_t *done = (const void *)log->rec;
	const uint32_t id = ADVFS_R32(done->id);
	uint32_t i;

	for (i = 0; i < log->nopen && log->open[i].id != id; i++)
		continue;
	if (done->level == 0 && done->member == 0) {
		if (i < log->nopen)
			log->open[i] = log->open[--log->nopen];
		return ADVFS_E_OK;
	}
	if (i == MAX_OPEN)
		return fail(log, "too many changes at the same time");
	if (i == log->nopen)
		log->nopen++;
	log->open[i].id = id;
	log->open[i].lsn = log->lsn;
	log->open[i].page = page;
	log->open[i].off = off;
	log->open[i].undo = done->level != 0;
	return ADVFS_E_OK;
}

static int
undone_add(struct log *log, uint32_t lsn)
{
	uint32_t *p, n;

	if (log->nundone == log->undone_alloc) {
		n = log->undone_alloc == 0 ? 64U : 2U * log->undone_alloc;
		p = realloc(log->undone, n * sizeof(*p));
		if (p == NULL)
			return ADVFS_E_NOMEM;
		log->undone = p;
		log->undone_alloc = n;
	}
	log->undone[log->nundone++] = lsn;
	return ADVFS_E_OK;
}

static int
u32_cmp(const void *a, const void *b)
{
	const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

	return x < y ? -1 : x > y;
}

/* Go back from the last record of a change without a root, as the undo does */
static int
undo_find(struct log *log, const struct tree *tree,
    const advfs_log_rec_addr_t *start)
{
	const advfs_t64_done_t *done = (const void *)log->rec;
	const uint32_t first = ADVFS_R16(start->page);
	const uint32_t first_lsn = ADVFS_R32(start->lsn.num);
	uint32_t page = tree->page, off = tree->off, lsn = tree->lsn;
	/* Each step goes to a smaller LSN, but those of a damaged log can be
	 * anything */
	uint32_t steps = log->pages * PAGE_LSNS;
	bool last;
	int rc;

	for (; steps > 0; steps--) {
		if (page >= log->pages || (page + log->pages - first) %
		    log->pages > (log->end + log->pages - first) % log->pages)
			break;
		rc = rec_read(log, &page, &off, &last);
		if (rc != ADVFS_E_OK)
			return rc;
		if (log->bytes == 0 || log->lsn != lsn ||
		    ADVFS_R32(done->id) != tree->id)
			break;
		/* What comes after a root cannot be undone with it.  A level
		 * below 0 is an undo from before the crash. */
		if (done->level == 0)
			return ADVFS_E_OK;
		if (done->level > 0 && done->undo_bytes != 0) {
			rc = undone_add(log, lsn);
			if (rc != ADVFS_E_OK)
				return rc;
		}
		lsn = ADVFS_R32(log->before.lsn.num);
		if (lsn == 0 || advfs_t64_lsn_gt(first_lsn, lsn))
			return ADVFS_E_OK;
		if (!advfs_t64_lsn_gt(log->lsn, lsn))
			break;
		page = ADVFS_R16(log->before.page);
		off = ADVFS_R16(log->before.offset);
	}
	return fail(log, "a change that was not finished leads to a wrong "
	    "record");
}

static bool
is_undone(const struct log *log)
{
	return log->nundone > 0 && bsearch(&log->lsn, log->undone,
	    log->nundone, sizeof(*log->undone), u32_cmp) != NULL;
}

/* The current record for a program that shows it */
static int
rec_show(struct log *log, uint32_t page, uint32_t off)
{
	const advfs_t64_done_t *done = (const void *)log->rec;
	advfs_t64_logrec_t r = {
		.page = page,
		.off = off,
		.lsn = log->lsn,
		.id = ADVFS_R32(done->id),
		.level = done->level,
		.member = (int16_t)ADVFS_R16(done->member),
		.pass = done->pass,
		.agent = ADVFS_R32(done->agent),
		.undo_bytes = ADVFS_R32(done->undo_bytes),
		.root_done_bytes = ADVFS_R32(done->root_done_bytes),
		.op_redo_bytes = ADVFS_R32(done->op_redo_bytes),
		.left_out = is_undone(log)
	};
	int rc;

	log->watch->rec(log->watch->ctx, &r);
	rc = redo_apply(log, SHOW);
	/* Nothing looks into the others */
	return r.left_out ? ADVFS_E_OK : rc;
}

static int
pass_run(struct log *log, enum pass pass)
{
	const advfs_t64_done_t *done = (const void *)log->rec;
	uint32_t page, off, at, at_off, i, first, wraps = 0;
	advfs_log_rec_addr_t start;
	bool last, again;
	int rc;

	rc = start_find(log, log->end, &start, &again);
	if (rc != ADVFS_E_OK)
		return rc;
	if (again)
		return fail(log, "its last record is damaged");
	page = first = ADVFS_R16(start.page);
	off = ADVFS_R16(start.offset);
	do {
		at = page;
		at_off = off;
		rc = rec_read(log, &page, &off, &last);
		if (rc != ADVFS_E_OK)
			return rc;
		if (!last && page != at && page == first && wraps++ > 0)
			return fail(log, "it has no end");
		if (log->bytes == 0) {		/* its end is missing */
			if (log->res->records == 0)
				log->res->rec = rec_hdr(&log->pg[at],
				    at_off)->prevRec;
			break;
		}
		if (ADVFS_R32(done->type) != ADVFS_T64_LOG_DONE ||
		    memcmp(&done->dmn, &log->dmn, sizeof(done->dmn)) != 0)
			return fail(log, "a record is of another domain");
		if (pass == FIND) {
			log->res->records++;
			log->res->rec.page = ADVFS_W16((uint16_t)at);
			log->res->rec.offset = ADVFS_W16((uint16_t)at_off);
			log->res->rec.lsn.num = ADVFS_W32(log->lsn);
			rc = track(log, at, at_off);
		} else if (pass == SHOW) {
			rc = rec_show(log, at, at_off);
		} else if (!is_undone(log)) {
			rc = redo_apply(log, pass);
		}
		if (rc != ADVFS_E_OK)
			return rc;
	} while (!last);
	if (pass != FIND)
		return ADVFS_E_OK;
	for (i = 0; i < log->nopen; i++) {
		if (!log->open[i].undo)
			continue;
		rc = undo_find(log, &log->open[i], &start);
		if (rc != ADVFS_E_OK)
			return rc;
	}
	if (log->nundone > 0)
		qsort(log->undone, log->nundone, sizeof(*log->undone),
		    u32_cmp);
	log->res->unfinished = log->nopen;
	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */

/* The volumes tell where the log is.  More than one can: the newest counts. */
static int
log_locate(struct log *log)
{
	const advfs_dom_t *dom = log->t->dom;
	advfs_cell_ref_t c = { 0, 0, ADVFS_T64_CELL_RBMT };
	const advfs_domain_attr_t *da;
	const advfs_domain_mattr_t *ma;
	uint32_t i, seq = 0;
	advfs_mcell_t mc;
	bool have = false;

	for (i = 0; i < dom->nvol; i++) {
		c.vd = dom->vol[i].vd;
		ma = advfs_t64_rec(log->t, true, &c, ADVFS_BSR_DMN_MATTR,
		    sizeof(*ma), NULL, &mc);
		if (ma == NULL || (have && ADVFS_R32(ma->seqNum) <= seq))
			continue;
		seq = ADVFS_R32(ma->seqNum);
		log->dir_tag = ADVFS_R32(ma->bfSetDirTag.num);
		log->log_tag = ADVFS_R32(ma->ftxLogTag.num);
		da = advfs_t64_rec(log->t, true, &c, ADVFS_BSR_DMN_ATTR,
		    sizeof(*da), NULL, &mc);
		if (da == NULL)
			continue;
		log->dmn = da->bfDomainId;
		have = true;
	}
	if (!have || (int32_t)log->dir_tag >= 0 ||
	    (int32_t)log->log_tag >= 0 ||
	    (0U - log->dir_tag) % ADVFS_T64_RSVD_TAGS !=
	    ADVFS_T64_CELL_SETDIR ||
	    (0U - log->log_tag) % ADVFS_T64_RSVD_TAGS != ADVFS_T64_CELL_LOG)
		return fail(log, "the volumes do not tell where it is");
	return ADVFS_E_OK;
}

static int
log_load(struct log *log)
{
	const uint32_t tag = 0U - log->log_tag;
	const advfs_cell_ref_t c = { tag / ADVFS_T64_RSVD_TAGS, 0,
	    tag % ADVFS_T64_RSVD_TAGS };
	advfs_map_t map;
	uint32_t i;
	int rc;

	rc = advfs_t64_map(log->t, true, &c, &map);
	if (rc != ADVFS_E_OK)
		goto out;
	if (map.err != ADVFS_MAP_OK || map.npages == 0 ||
	    map.npages > MAX_PAGES || map.nblks != map.npages) {
		rc = fail(log, "its map is damaged");
		goto out;
	}
	log->res->tag = tag;
	log->res->dmn = log->dmn;
	log->pages = map.npages;
	log->pg = malloc((size_t)log->pages * sizeof(*log->pg));
	log->res->npages = log->pages;
	log->state = calloc(log->pages, 1);
	log->look = calloc(log->pages, 1);
	log->rec = malloc(MAX_WORDS * 4U);
	log->rsvd = calloc(log->t->dom->nvol, sizeof(*log->rsvd));
	if (log->pg == NULL || log->state == NULL || log->look == NULL ||
	    log->rec == NULL || log->rsvd == NULL)
		rc = ADVFS_E_NOMEM;
	for (i = 0; i < log->pages && rc == ADVFS_E_OK; i++) {
		rc = advfs_t64_page(log->t, &map, i, &log->pg[i]);
		if (rc != ADVFS_E_OK)
			break;
		log->state[i] = page_fix(&log->pg[i]);
		log->look[i] = (uint8_t)page_look(log, &log->pg[i],
		    log->state[i]);
	}
out:
	advfs_map_free(&map);
	return rc;
}

static void
pages_show(const struct log *log)
{
	uint32_t i;

	for (i = 0; i < log->pages; i++)
		log->watch->page(log->watch->ctx, i,
		    ADVFS_R32(log->pg[i].hdr.thisPageLSN.num),
		    (enum advfs_t64_logpg)log->look[i]);
}

/* Find what has to be taken back.  All records are shown, or those in front of
 * a damaged one. */
static int
records_find(struct log *log)
{
	int rc = pass_run(log, FIND);
	const char *why = log->res->why;

	if (log->watch == NULL || rc == ADVFS_E_NOMEM)
		return rc;
	if (rc != ADVFS_E_OK)
		log->nundone = 0;	/* not sorted */
	(void)pass_run(log, SHOW);
	log->res->why = why;
	return rc;
}

/* ------------------------------------------------------------------ */
/* Whether the disk is newer than the log                             */
/* ------------------------------------------------------------------ */

/* A page that a record behind the end has changed */
struct seen {
	const advfs_volume_t *v;
	uint64_t	 at;
	bool		 maybe;		/* the disk has most of this record, */
	bool		 newer;		/* or of any */
	uint8_t		 back[ADVFS_PGSZ / 8U];	/* bytes that would be lost */
	uint8_t		 have[ADVFS_PGSZ / 8U];	/* bytes of a later record */
};

/* More work is only needed for a log that was made for that */
#define MAX_WORK	(UINT64_C(1) << 28)
#define READ_WORK	512U		/* of one read */

static struct seen *
seen_get(struct log *log, const advfs_volume_t *v, uint64_t at)
{
	struct seen *s;
	uint32_t i;

	for (i = 0; i < log->nseen; i++) {
		if (log->seen[i].at == at && log->seen[i].v == v)
			break;
	}
	log->work += i;
	if (i < log->nseen)
		return &log->seen[i];
	if ((log->nseen & (log->nseen - 1U)) == 0) {
		s = realloc(log->seen, (log->nseen == 0 ? 1U : log->nseen *
		    (size_t)2) * sizeof(*s));
		if (s == NULL)
			return NULL;
		log->seen = s;
	}
	s = &log->seen[log->nseen++];
	memset(s, 0, sizeof(*s));
	s->v = v;
	s->at = at;
	return s;
}

/* A part of a page as it is on the disk, and after the replay */
static int
both_read(struct log *log, const struct seen *s, uint32_t off, uint32_t len,
    uint8_t *disk, uint8_t *now)
{
	const struct advfs_t64_ovl *o = &log->t->ovl[s->v - log->t->dom->vol];

	log->work += len;
	return o->under.read(o->under.ctx, s->at + off, disk, len) != 0 ||
	    s->v->io.read(s->v->io.ctx, s->at + off, now, len) != 0 ?
	    ADVFS_E_IO : ADVFS_E_OK;
}

/*
 * Compare a range of a page with what the record has for it at pos.  Of the
 * bytes that are not all the same, *back are those that the disk has and that
 * would be lost.  Later records come first.
 */
static int
range_compare(struct log *log, struct seen *s, uint32_t off, uint32_t pos,
    uint32_t len, uint32_t *back, uint32_t *all)
{
	const uint8_t *want = (const uint8_t *)log->rec + pos;
	uint8_t disk[ADVFS_PGSZ], now[ADVFS_PGSZ];
	uint32_t i;
	int rc = both_read(log, s, off, len, disk, now);

	for (i = 0; i < len && rc == ADVFS_E_OK; i++) {
		const uint32_t k = (off + i) / 8U;
		const uint8_t bit = (uint8_t)(1U << (off + i) % 8U);

		if (log->lost[(pos + i) / 4U] != 0)
			continue;
		if (disk[i] == want[i])
			s->have[k] |= bit;
		else if ((s->have[k] & bit) == 0)
			log->absent = true;
		if (disk[i] == want[i] && now[i] != want[i]) {
			(*back)++;
			s->back[k] |= bit;
		}
		*all += disk[i] != want[i] || now[i] != want[i];
	}
	return rc;
}

/* All reads so far.  With *over the search for a page stops after them. */
static uint64_t
all_reads(const struct log *log, bool *over)
{
	uint64_t n = 0;
	uint32_t i;

	*over = false;
	for (i = 0; i < log->t->dom->nvol; i++) {
		n += log->t->ovl[i].reads;
		*over |= log->t->ovl[i].reads > MAX_READS;
	}
	return n;
}

/*
 * Look for pages that have what the record in log->rec changed, but would lose
 * it.  Its end can be missing, and some of it can be damaged.  A few bytes can
 * also be the same by chance.
 */
static int
rec_compare(struct log *log, enum pass pass)
{
	const uint8_t *rec = (const uint8_t *)log->rec;
	const advfs_t64_done_t *done = (const void *)rec;
	const advfs_t64_redo_t *redo;
	const advfs_t64_range_t *x;
	uint64_t pos = sizeof(*done), at = 0;
	uint32_t left, count, i, off, len, n, back, all, vd = 0;
	const advfs_volume_t *v;
	struct seen *s;
	uint64_t reads;
	bool over;
	int rc;

	pos += words_up(ADVFS_R32(done->undo_bytes));
	pos += words_up(ADVFS_R32(done->root_done_bytes));
	pos += words_up(ADVFS_R32(done->op_redo_bytes));
	while (pos + sizeof(*redo) <= log->bytes) {
		redo = (const void *)(rec + pos);
		left = log->bytes - (uint32_t)pos;
		count = ADVFS_R32(redo->count);
		if (count > (left - sizeof(*redo)) / sizeof(*x))
			break;
		x = (const void *)(rec + pos + sizeof(*redo));
		pos += sizeof(*redo) + (uint64_t)count * sizeof(*x);
		reads = all_reads(log, &over);
		rc = redo_place(log, pass, redo, &vd, &at);
		if (rc == ADVFS_E_IO || rc == ADVFS_E_NOMEM)
			return rc;
		log->work += 1U + (all_reads(log, &over) - reads) * READ_WORK;
		if (over)
			log->work = MAX_WORK + 1U;
		if (log->work > MAX_WORK)
			return ADVFS_E_OK;	/* see newer_find() */
		v = rc == ADVFS_E_OK ? advfs_dom_vol(log->t->dom, vd) : NULL;
		s = v != NULL ? seen_get(log, v, at) : NULL;
		if (v != NULL && s == NULL)
			return ADVFS_E_NOMEM;
		back = all = 0;
		for (i = 0; i < count; i++) {
			off = ADVFS_R32(x[i].off);
			len = ADVFS_R32(x[i].len);
			pos += off & 3U;
			if (off > ADVFS_PGSZ || len > ADVFS_PGSZ - off) {
				log->whole = false;
				return ADVFS_E_OK;
			}
			n = pos >= log->bytes ? 0 : log->bytes - pos < len ?
			    log->bytes - (uint32_t)pos : len;
			log->whole &= n == len;
			if (s != NULL && n > 0) {
				rc = range_compare(log, s, off, (uint32_t)pos,
				    n, &back, &all);
				if (rc != ADVFS_E_OK)
					return rc;
			}
			pos = words_up(pos + len);
		}
		if (s != NULL && back > all / 2U)
			s->maybe = true;
	}
	log->whole &= pos == log->bytes;
	return ADVFS_E_OK;
}

/* Compare one record, and count it */
static int
rec_count(struct log *log, bool later)
{
	uint32_t i, pass;
	int rc = ADVFS_E_OK;
	bool have = false;

	log->absent = false;
	for (pass = META; pass <= RBMT && rc == ADVFS_E_OK; pass++)
		rc = rec_compare(log, (enum pass)pass);
	for (i = 0; i < log->nseen; i++) {
		have |= log->seen[i].maybe;
		log->seen[i].newer |= log->seen[i].maybe;
		log->seen[i].maybe = false;
	}
	log->work += log->nseen;
	if (log->whole && log->absent) {
		log->nlack++;
		log->later_lack += later;
	} else if (log->whole && have) {
		log->nhave++;
		log->later_have += later;
	}
	return rc;
}

/*
 * A change can put back what was there before, such as the removal of a new
 * file.  Then a page that was never written looks as if it had it.  A crash
 * must not be taken for damage, so more is needed than such a page:
 *
 * - a record that starts behind the first page that is missing.  Our module
 *   waits for each write, so that page was complete before.  Tru64 UNIX can
 *   have several on their way, but then it is unlikely that none of these
 *   records changed anything else.
 * - or many records, as they do not all put something back.
 *
 * Only those count that can be read to their end.  If less is known, it is only
 * told.
 */
static bool
is_damage(const struct log *log)
{
	return (log->later_have > 0 && log->later_lack == 0) ||
	    (log->nhave >= 8U && log->nhave / 4U >= log->nlack);
}

/*
 * How many of these pages are newer than the replay.  A change can also put
 * back what was there before, and then a page that was never written looks as
 * if it had it.  But the other changes of the replay are not on the disk then.
 * Those that are in a damaged part of the log are missing here, so it need not
 * be most of the page.  In simulated crashes it was up to 27 percent.
 */
static int
newer_count(struct log *log)
{
	uint8_t disk[ADVFS_PGSZ], now[ADVFS_PGSZ];
	const struct seen *s;
	uint32_t i, k, back, all;
	int rc = ADVFS_E_OK;

	for (i = 0; i < log->nseen && rc == ADVFS_E_OK; i++) {
		s = &log->seen[i];
		if (!s->newer)
			continue;
		rc = both_read(log, s, 0, ADVFS_PGSZ, disk, now);
		for (k = back = all = 0; k < ADVFS_PGSZ && rc == ADVFS_E_OK;
		    k++) {
			back += s->back[k / 8U] >> k % 8U & 1U;
			all += disk[k] != now[k];
		}
		log->res->newer += back > 0 && back * 5U >= all * 2U;
	}
	return rc;
}

/*
 * Put the words back that belong in a page that is damaged.  Returns the blocks
 * that do not have the LSN of most of them.
 */
static uint32_t
blocks_fix(advfs_log_pg_t *pg)
{
	uint32_t lsn[ADVFS_PGSZ_IN_BLKS];
	uint32_t i, k, mask, bad = ~0U, n, most = 0;

	for (i = 0; i < ADVFS_PGSZ_IN_BLKS; i++)
		lsn[i] = ADVFS_R32(*word_of(pg, i)) & ~1U;
	lsn[0] = ADVFS_R32(pg->hdr.thisPageLSN.num) & ~1U;
	for (i = 0; i < ADVFS_PGSZ_IN_BLKS; i++) {
		for (k = n = mask = 0; k < ADVFS_PGSZ_IN_BLKS; k++) {
			if (lsn[k] == lsn[i])
				n++;
			else
				mask |= 1U << k;
		}
		if (n > most) {
			most = n;
			bad = mask;
		}
	}
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++)
		memcpy(word_of(pg, i), &pg->trlr.lsnOverwriteVal[i - 1U], 4);
	return bad;
}

/*
 * Read a record that can be damaged, as far as it is there.  Whether it begins
 * at this place and comes after the last one of the replay.
 */
static bool
later_read(struct log *log, const uint32_t *bad, uint32_t page, uint32_t at)
{
	const uint32_t most = advfs_t64_lsn_add(log->res->lsn, PAGE_LSNS);
	const advfs_t64_done_t *done;
	const advfs_log_rec_hdr_t *rh = rec_hdr(&log->pg[page], at);
	const uint32_t hdr = sizeof(log->pg->hdr) / 4U + HDR_WORDS;
	uint32_t lsn, i, k, n, w, words = 0;

	/* The first part of a record always has all of the header */
	log->work++;
	if (rh == NULL ||
	    (ADVFS_R32(rh->segment) & ~ADVFS_LOG_MORE_SEGS) != 0 ||
	    (ADVFS_R32(rh->wordCnt) - HDR_WORDS) * 4U < sizeof(*done))
		return false;
	done = (const void *)((const uint8_t *)rh + sizeof(*rh));
	if (ADVFS_R32(done->type) != ADVFS_T64_LOG_DONE ||
	    memcmp(&done->dmn, &log->dmn, sizeof(log->dmn)) != 0)
		return false;
	lsn = ADVFS_R32(rh->lsn.num);
	if (!advfs_t64_lsn_gt(lsn, ADVFS_R32(log->res->rec.lsn.num)) ||
	    advfs_t64_lsn_gt(lsn, most))
		return false;
	log->whole = true;
	for (i = 1; ; i++) {
		n = ADVFS_R32(rh->wordCnt) - HDR_WORDS;
		log->whole &= i == 1U ||
		    advfs_t64_lsn_gt(ADVFS_R32(rh->lsn.num), lsn);
		if (n > MAX_WORDS - words)
			break;
		memcpy(log->rec + words, (const uint8_t *)rh + sizeof(*rh),
		    n * 4U);
		/* The last block has the first word of the others */
		for (k = 0; k < n; k++) {
			w = hdr + at + k;
			log->lost[words + k] = (bad[page] >> (w % BLK_WORDS ==
			    0 ? ADVFS_PGSZ_IN_BLKS - 1U : w / BLK_WORDS) |
			    bad[page] >> (w / BLK_WORDS)) & 1U;
		}
		words += n;
		if ((ADVFS_R32(rh->segment) & ADVFS_LOG_MORE_SEGS) == 0)
			goto end;
		if (i == log->pages)
			break;
		page = (page + 1U) % log->pages;
		at = 0;
		rh = rec_hdr(&log->pg[page], 0);
		if (rh == NULL || (ADVFS_R32(rh->segment) &
		    ~ADVFS_LOG_MORE_SEGS) == 0)
			break;
	}
	log->whole = false;
end:
	for (k = 0; k < words; k++)
		log->whole &= log->lost[k] == 0;
	log->bytes = words * 4U;
	log->work += words;
	return true;
}

/*
 * A page gets to its place only after its changes are in the log.  So after a
 * crash the disk has none of the changes that are behind the end of the
 * log.  If it does, the end was damaged later, and the replay would set pages
 * back.  The records there need not follow each other, so they are looked for
 * everywhere.  If that cannot be done, it is not sure.
 */
static int
newer_find(struct log *log)
{
	const char *why = log->res->why;
	const uint32_t n = log->res->left + 2U < log->pages ?
	    log->res->left + 2U : log->pages;
	uint32_t *bad = calloc(log->pages, sizeof(*bad));
	/* The last page that counts can be the one that is not complete */
	const uint32_t behind = log->state[log->end] & LP_COMPLETE ? 2U : 1U;
	uint32_t i, at, page;
	int rc = ADVFS_E_OK;

	log->lost = malloc(MAX_WORDS);
	if (bad == NULL || log->lost == NULL) {
		free(bad);
		return ADVFS_E_NOMEM;
	}
	for (i = 0; i < n; i++) {
		page = (log->end + i) % log->pages;
		if (log->state[page] == 0)
			bad[page] = blocks_fix(&log->pg[page]);
	}
	/* From the last one on, see range_compare() */
	for (i = n; i-- > 0;) {
		page = (log->end + i) % log->pages;
		for (at = ADVFS_DATA_WORDS_PG - HDR_WORDS; at-- > 0;) {
			if (!later_read(log, bad, page, at))
				continue;
			rc = rec_count(log, i >= behind);
			if (rc != ADVFS_E_OK)
				goto out;
			if (log->work > MAX_WORK) {
				log->res->unsure = true;
				goto out;
			}
			/* That a page is not found means nothing here */
			log->res->why = why;
		}
	}
	rc = newer_count(log);
	if (!is_damage(log)) {
		log->res->maybe = log->res->newer;
		log->res->newer = 0;
	}
out:
	free(bad);
	log->res->why = why;
	/* The replay itself is good without this */
	if (rc == ADVFS_E_IO) {
		log->res->unsure = true;
		rc = ADVFS_E_OK;
	}
	return rc;
}

static int
replay(struct log *log)
{
	bool none;
	int rc;

	rc = log_locate(log);
	if (rc == ADVFS_E_OK)
		rc = log_load(log);
	if (rc == ADVFS_E_OK)
		rc = end_find(log, &none);
	if (log->watch != NULL && log->look != NULL &&
	    (rc == ADVFS_E_OK || rc == ADVFS_E_CORRUPT))
		pages_show(log);
	if (rc != ADVFS_E_OK || none)
		return rc;
	rc = records_find(log);
	if (rc == ADVFS_E_OK)
		rc = remap_all(log);
	if (rc == ADVFS_E_OK && log->t->version >= ADVFS_T64_RBMT_VERSION) {
		rc = pass_run(log, RBMT);
		if (rc == ADVFS_E_OK)
			rc = remap_all(log);
	}
	if (rc == ADVFS_E_OK)
		rc = pass_run(log, META);
	if (rc == ADVFS_E_OK)
		rc = remap_all(log);
	if (rc == ADVFS_E_OK)
		rc = pass_run(log, DATA);
	if (rc == ADVFS_E_OK)
		rc = remap_all(log);
	if (rc == ADVFS_E_OK)
		rc = ovl_count(log->t, &log->res->pages);
	if (rc == ADVFS_E_OK && (log->res->torn || log->res->cut))
		rc = newer_find(log);
	return rc;
}

int
advfs_t64_replay(advfs_t64_t *t, const advfs_t64_watch_t *watch,
    advfs_t64_replay_t *res)
{
	struct log *log = calloc(1, sizeof(*log));
	uint32_t i;
	int rc;

	if (log == NULL)
		return ADVFS_E_NOMEM;
	log->t = t;
	log->res = res;
	log->watch = watch;
	rc = ovl_new(t);
	if (rc == ADVFS_E_OK)
		rc = replay(log);
	if (rc != ADVFS_E_OK) {
		if (rc == ADVFS_E_IO)
			res->why = "it cannot be read";
		else if (res->why == NULL)
			res->why = "it is damaged";
		advfs_t64_replay_free(t);
	}
	for (i = 0; log->rsvd != NULL && i < t->dom->nvol; i++)
		advfs_map_free(&log->rsvd[i]);
	advfs_map_free(&log->dir);
	advfs_map_free(&log->set);
	for (i = 0; i < NFILES; i++)
		advfs_map_free(&log->file[i].map);
	free(log->rsvd);
	free(log->undone);
	free(log->rec);
	free(log->lost);
	free(log->seen);
	free(log->state);
	free(log->look);
	free(log->pg);
	free(log);
	return rc;
}

/* ------------------------------------------------------------------ */
/* Repairs                                                            */
/* ------------------------------------------------------------------ */

#define GRAIN		8U		/* changes are found in this unit */

/* The place of a page of a bitfile */
static bool
page_place(const advfs_map_t *map, uint32_t page, uint64_t *off)
{
	const advfs_run_t *r = advfs_map_run(map, page);

	if (r == NULL || r->blk == ADVFS_XTNT_TERM ||
	    r->blk == ADVFS_PERM_HOLE_START)
		return false;
	*off = (r->blk + (uint64_t)(page - r->page) * ADVFS_T64_PG_BLKS) *
	    ADVFS_BS_BLKSIZE;
	return true;
}

/*
 * The new record goes behind the last one, so the end of the log has to be
 * known.  Version 3 was not asked for it after an unmount.  Its last changes are
 * all on the disk then, or this is not the log of what is there.
 */
static int
change_first(advfs_t64_t *t)
{
	advfs_t64_replay_t *res = &t->replay;
	int rc;

	if (t->dom->nvol != 1U || !t->dom->rw)
		return ADVFS_E_CORRUPT;
	if (t->ovl == NULL) {
		if (res->records > 0 || res->cut || res->torn ||
		    res->why != NULL)
			return ADVFS_E_CORRUPT;		/* it was not used */
		rc = advfs_t64_replay(t, NULL, res);
		if (rc != ADVFS_E_OK)
			return rc;
		if (res->pages > 0 || res->cut || res->torn || res->junk) {
			advfs_t64_replay_free(t);
			return ADVFS_E_CORRUPT;
		}
	}
	if (res->why != NULL || res->cut || res->unfinished > 0 || res->junk)
		return ADVFS_E_CORRUPT;
	return ADVFS_E_OK;
}

int
advfs_t64_change(advfs_t64_t *t, const advfs_tag_t *set, const advfs_tag_t *tag,
    const advfs_map_t *map, uint32_t page, const void *buf)
{
	struct advfs_t64_ovl *o;
	struct change *c, **ch;
	struct ovl_page *p;
	uint64_t off, no;
	uint8_t *data;
	uint32_t i;
	int rc = ADVFS_E_OK;

	if (t->ovl == NULL || t->ovl->nch == 0)
		rc = change_first(t);
	if (rc != ADVFS_E_OK)
		return rc;
	o = t->ovl;
	if (!page_place(map, page, &off))
		return ADVFS_E_CORRUPT;
	for (i = 0; i < o->nch && o->ch[i]->off != off; i++)
		continue;
	if (i == o->nch) {
		if (o->nch == o->ch_alloc) {
			ch = realloc(o->ch, (2U * o->nch + 16U) * sizeof(*ch));
			if (ch == NULL)
				return ADVFS_E_NOMEM;
			o->ch = ch;
			o->ch_alloc = 2U * o->nch + 16U;
		}
		c = malloc(sizeof(*c));
		if (c == NULL)
			return ADVFS_E_NOMEM;
		c->set = *set;
		c->tag = *tag;
		c->page = page;
		c->off = off;
		rc = advfs_t64_page(t, map, page, c->was);
		if (rc != ADVFS_E_OK) {
			free(c);
			return rc;
		}
		o->ch[o->nch++] = c;
	}
	/* It can be in two pages of the volume */
	for (no = off / ADVFS_PGSZ; no * ADVFS_PGSZ < off + ADVFS_PGSZ; no++) {
		rc = ovl_get(o, no, 0, &data);
		if (rc != ADVFS_E_OK)
			return rc;
		p = &o->pg[ovl_at(o, no)];
		if (p->was != NULL)
			continue;
		p->was = malloc(ADVFS_PGSZ);
		if (p->was == NULL)
			return ADVFS_E_NOMEM;
		memcpy(p->was, data, p->len);
	}
	return ovl_write(o, off, buf, ADVFS_PGSZ);
}

/* What is not the same any more in a page.  Returns the number of ranges. */
static uint32_t
change_ranges(const advfs_t64_t *t, const struct change *c,
    advfs_t64_range_t *r, uint8_t *now)
{
	uint32_t at, n = 0;

	if (t->dom->vol[0].io.read(t->dom->vol[0].io.ctx, c->off, now,
	    ADVFS_PGSZ) != 0)
		return UINT32_MAX;
	for (at = 0; at < ADVFS_PGSZ; at += GRAIN) {
		if (memcmp(now + at, c->was + at, GRAIN) == 0)
			continue;
		if (n > 0 && r[n - 1U].off + r[n - 1U].len == at) {
			r[n - 1U].len += GRAIN;
			continue;
		}
		r[n].off = at;
		r[n++].len = GRAIN;
	}
	return n;
}

#define MAX_RANGES	(ADVFS_PGSZ / GRAIN / 2U + 1U)

uint32_t
advfs_t64_change_pages(const advfs_t64_t *t)
{
	advfs_t64_range_t r[MAX_RANGES];
	uint8_t now[ADVFS_PGSZ];
	uint32_t i, n, words = 0;

	for (i = 0; t->ovl != NULL && i < t->ovl->nch; i++) {
		n = change_ranges(t, t->ovl->ch[i], r, now);
		if (n == UINT32_MAX)
			return UINT32_MAX;
		if (n > 0)
			words += advfs_t64_redo_words(r, n);
	}
	return words == 0 ? 0 : advfs_t64_rec_pages(words);
}

/* ------------------------------------------------------------------ */
/* Writing the changes                                                */
/* ------------------------------------------------------------------ */

/* A page that the volume gets */
static int
under_write(const struct advfs_t64_ovl *o, uint64_t off, const void *buf,
    uint32_t len)
{
	return o->under.write(o->under.ctx, off, buf, len) == 0 ? ADVFS_E_OK :
	    ADVFS_E_IO;
}

static int
under_flush(const struct advfs_t64_ovl *o)
{
	return o->under.flush(o->under.ctx) == 0 ? ADVFS_E_OK : ADVFS_E_IO;
}

/* Whether a change is in one of the pages of the log.  Until all changes are
 * on the disk they can be needed. */
static bool
in_log(const struct advfs_t64_ovl *o, const advfs_map_t *map)
{
	const advfs_run_t *r;
	uint64_t from, to;
	uint32_t i, k;

	for (i = 0; i < map->nrun; i++) {
		r = &map->run[i];
		from = (uint64_t)r->blk * ADVFS_BS_BLKSIZE;
		to = from + (uint64_t)r->cnt * ADVFS_PGSZ;
		k = ovl_at(o, from / ADVFS_PGSZ);
		if (k < o->n && o->pg[k].no * ADVFS_PGSZ < to)
			return true;
	}
	return false;
}

/* The changes of the log, or after them those of the repairs.  All of them, also
 * if they read the same: after a failed write that can come from the memory of
 * the system, while the disk has something else. */
static int
changes_write(const struct advfs_t64_ovl *o, bool repairs)
{
	const uint8_t *data;
	uint32_t k;

	for (k = 0; k < o->n; k++) {
		if (repairs && o->pg[k].was == NULL)
			continue;
		data = !repairs && o->pg[k].was != NULL ? o->pg[k].was :
		    o->pg[k].data;
		if (under_write(o, o->pg[k].no * ADVFS_PGSZ, data,
		    o->pg[k].len) != ADVFS_E_OK)
			return ADVFS_E_IO;
	}
	return under_flush(o);
}

/* The state is alone in its sector, so the disk has the old or the new one */
static int
state_write(const struct advfs_t64_ovl *o, uint64_t off, uint32_t new)
{
	const uint32_t state = ADVFS_W32(new);
	const uint32_t at = (uint32_t)(off % ADVFS_BS_BLKSIZE);
	uint8_t blk[ADVFS_BS_BLKSIZE];

	if (o->under.read(o->under.ctx, off - at, blk, sizeof(blk)) != 0)
		return ADVFS_E_IO;
	memcpy(blk + at, &state, sizeof(state));
	if (under_write(o, off - at, blk, sizeof(blk)) != ADVFS_E_OK)
		return ADVFS_E_IO;
	return under_flush(o);
}

/* One record with all repairs, in *pg.  *n is how many pages it has. */
static int
repairs_record(const advfs_t64_t *t, advfs_t64_log_t *log, advfs_log_pg_t **pg,
    uint32_t *n)
{
	const struct advfs_t64_ovl *o = t->ovl;
	const uint32_t max = advfs_t64_change_pages(t);
	advfs_t64_range_t r[MAX_RANGES];
	uint8_t now[ADVFS_PGSZ];
	advfs_log_pg_t **list;
	advfs_t64_rec_t rec;
	uint32_t i, k;
	int rc = ADVFS_E_OK;

	/* Tru64 does not take a record that is more than half of the log, and
	 * rec_read() none with more than MAX_WORDS */
	if (max == 0 || max > log->pages / 4U || max > ADVFS_T64_LOG_WRITE)
		return ADVFS_E_CORRUPT;
	*pg = calloc(max, sizeof(**pg));
	list = malloc(max * sizeof(*list));
	if (*pg == NULL || list == NULL) {
		free(list);
		return ADVFS_E_NOMEM;
	}
	for (i = 0; i < max; i++)
		list[i] = &(*pg)[i];
	advfs_t64_rec_begin(&rec, list, max);
	for (i = 0; i < o->nch && rc == ADVFS_E_OK; i++) {
		k = change_ranges(t, o->ch[i], r, now);
		if (k == UINT32_MAX)
			rc = ADVFS_E_CORRUPT;
		else if (k > 0 && !advfs_t64_rec_add(&rec, &o->ch[i]->set,
		    &o->ch[i]->tag, o->ch[i]->page, now, r, k))
			rc = ADVFS_E_CORRUPT;
	}
	if (rc == ADVFS_E_OK)
		*n = advfs_t64_rec_end(&rec, log, 1U, ADVFS_T64_PASS_DATA,
		    NULL);
	free(list);
	return rc;
}

/* An empty record, from which the next recovery starts */
static int
start_write(const struct advfs_t64_ovl *o, const advfs_map_t *map,
    advfs_t64_log_t *log, uint32_t id)
{
	advfs_log_pg_t *pg = calloc(1, sizeof(*pg));
	advfs_t64_rec_t rec;
	uint64_t at;
	int rc = ADVFS_E_CORRUPT;

	if (pg == NULL)
		return ADVFS_E_NOMEM;
	if (page_place(map, log->page, &at)) {
		advfs_t64_rec_begin(&rec, &pg, 1U);
		(void)advfs_t64_rec_end(&rec, log, id, ADVFS_T64_PASS_DATA,
		    NULL);
		rc = under_write(o, at, pg, sizeof(*pg));
	}
	free(pg);
	return rc == ADVFS_E_OK ? under_flush(o) : rc;
}

/* The repairs can be in the page that has the state of the volume as well.  It
 * has to stay mounted when that is written. */
static void
state_keep(const struct advfs_t64_ovl *o, uint64_t off)
{
	const uint32_t state = ADVFS_W32(ADVFS_VD_MOUNTED);
	const uint32_t at = (uint32_t)(off % ADVFS_PGSZ);
	uint32_t k;

	for (k = 0; k < o->n; k++) {
		if (o->pg[k].no == off / ADVFS_PGSZ &&
		    at + sizeof(state) <= o->pg[k].len)
			memcpy(o->pg[k].data + at, &state, sizeof(state));
	}
}

/*
 * First the pages, while the log still has them.  Then a record from which the
 * next recovery starts.  It goes right behind the end, also if there are newer
 * pages which are left out: Tru64 finds the end with a binary search for the
 * place where the LSNs go down, and an old page in front of the record would be
 * such a place until the log has come round to it.  The pages behind the record
 * stay as they are, as after a recovery of Tru64.  If the record is not
 * complete, the log ends where it did before.  The state is last.
 *
 * With repairs that record has them, and the domain counts as mounted until
 * their pages are written, so that a recovery does it after a crash.  An empty
 * one follows.
 */
int
advfs_t64_replay_write(advfs_t64_t *t, bool repairs)
{
	const advfs_t64_replay_t *res = &t->replay;
	const advfs_cell_ref_t c = { res->tag / ADVFS_T64_RSVD_TAGS, 0,
	    res->tag % ADVFS_T64_RSVD_TAGS };
	const struct advfs_t64_ovl *o = t->ovl;
	advfs_log_pg_t *pg = NULL;
	advfs_t64_log_t log;
	advfs_vol_attr_t va;
	uint64_t at, state;
	advfs_map_t map;
	uint32_t i, first, n = 0;
	int rc;

	if (o == NULL || t->dom->nvol != 1U || !t->dom->rw ||
	    o->under.write == NULL || o->under.flush == NULL ||
	    (res->none && (o->nch == 0 || !repairs)) || res->unfinished > 0 ||
	    res->why != NULL || res->cut)
		return ADVFS_E_CORRUPT;
	rc = advfs_t64_map(t, true, &c, &map);
	if (rc == ADVFS_E_OK && (map.err != ADVFS_MAP_OK ||
	    map.npages != res->npages || res->last >= map.npages ||
	    in_log(o, &map)))
		rc = ADVFS_E_CORRUPT;
	if (rc != ADVFS_E_OK)
		goto out;
	advfs_t64_log_init(&log, res->npages, &res->dmn, res->last,
	    res->none ? 0 : res->lsn, &res->rec);
	first = log.page;
	rc = ADVFS_E_CORRUPT;
	for (i = 0; i < map.npages; i++) {
		if (!page_place(&map, i, &at))
			goto out;
	}
	if (advfs_t64_vol_attr(t, t->dom->vol[0].vd, &va, &state) !=
	    ADVFS_E_OK)
		goto out;
	state += offsetof(advfs_vol_attr_t, state);
	if (repairs && advfs_t64_change_pages(t) > 0) {
		rc = repairs_record(t, &log, &pg, &n);
		if (rc != ADVFS_E_OK)
			goto out;
	}
	/* The recovery needs all from the first page to the last one until the
	 * record is there.  If only parts of it are there, they and those that
	 * do not count have to look like one write, see never_written(). */
	rc = ADVFS_E_CORRUPT;
	if (!res->none && ((res->last + res->npages - res->first) %
	    res->npages + 1U + (n > 0 ? n : 1U) > res->npages ||
	    (n > 1U && n + res->left >= res->npages / 4U)))
		goto out;

	rc = changes_write(o, false);
	if (rc == ADVFS_E_OK && n > 0 && ADVFS_R32(va.state) !=
	    ADVFS_VD_MOUNTED)
		rc = state_write(o, state, ADVFS_VD_MOUNTED);
	if (n > 0)
		state_keep(o, state);
	for (i = 0; i < n && rc == ADVFS_E_OK; i++) {
		(void)page_place(&map, (first + i) % map.npages, &at);
		rc = under_write(o, at, &pg[i], sizeof(*pg));
	}
	if (rc == ADVFS_E_OK && n > 0)
		rc = under_flush(o);
	if (rc == ADVFS_E_OK && n > 0)
		rc = changes_write(o, true);
	if (rc == ADVFS_E_OK)
		rc = start_write(o, &map, &log, n > 0 ? 2U : 1U);
	if (rc == ADVFS_E_OK)
		rc = state_write(o, state, ADVFS_VD_DISMOUNTED);
out:
	free(pg);
	advfs_map_free(&map);
	return rc;
}
