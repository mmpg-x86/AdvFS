/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_jrnl.c -- read and replay the journal of an AdvFS domain.
 * See advfs_jrnl.h.
 */

#include <stdlib.h>
#include <string.h>

#include "advfs/ods_validate.h"
#include "advfs/advfs_errno.h"
#include "advfs_jrnl.h"

/* A transaction has at most this many pages in front of its commit record:
 * two records for each of the FTX_MAX_RECORDS (32) steps of the module */
#define JRNL_TXN_PAGES	64U

/* The module writes when it has this many pages, and then flushes */
#define JRNL_BATCH_PAGES	192U

/* Pages that are zeroed at a time */
#define JRNL_ZERO_PAGES		256U

/* Pages that one write can take to the journal */
#define JRNL_WRITE_PAGES	(JRNL_BATCH_PAGES + JRNL_TXN_PAGES / 2U + 1U)

/* The words of a torn first page can be this far from each other and from those
 * of the other pages, as a mount and an unmount without a write between them
 * take one LSN */
#define JRNL_LSN_NEAR		(1U << 17)

/* LSNs below this get a bias, so that those before them stay lower */
#define JRNL_LSN_LOW		(0U - ADVFS_LOG_LSN_WRAPPED)

/* With so many LSNs left, a new record gets LSN 1 */
#define JRNL_LSN_SPARE		16U

/* The most words of a commit record that count */
#define JRNL_COMMIT_MAX		(ADVFS_LOG_COMMIT_WRITE + 1U)

/* ------------------------------------------------------------------ */
/* Pages                                                              */
/* ------------------------------------------------------------------ */

bool
advfs_jrnl_decode(const void *page, advfs_log_pg_t *pg)
{
	uint8_t buf[ADVFS_PGSZ];
	uint32_t i, word, lsn;

	memcpy(buf, page, sizeof(buf));
	memcpy(pg, buf, sizeof(*pg));
	lsn = pg->hdr.thisPageLSN.num;
	/* An LSN of 0 is only in a journal that has wrapped around */
	if (ADVFS_R16(pg->hdr.pgSafe) != ADVFS_LOG_CLEAN || (lsn == 0 &&
	    ADVFS_R32(pg->hdr.pgType) != ADVFS_PGT_FTXLOG))
		return false;
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++) {
		memcpy(&word, buf + i * ADVFS_BS_BLKSIZE, 4);
		if (word != lsn)
			return false;		/* torn */
	}
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++) {
		word = pg->trlr.lsnOverwriteVal[i - 1U].num;
		memcpy(buf + i * ADVFS_BS_BLKSIZE, &word, 4);
	}
	memcpy(pg, buf, sizeof(*pg));
	return true;
}

int
advfs_jrnl_page(advfs_dom_t *dom, uint32_t page, advfs_log_pg_t *pg,
    bool *safe)
{
	uint8_t buf[ADVFS_PGSZ];
	int rc;

	*safe = false;
	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_LOG, page, buf);
	if (rc == ADVFS_E_OK)
		*safe = advfs_jrnl_decode(buf, pg);
	return rc;
}

/* Whether LSN a comes after b, also across the end of the numbers */
static bool
lsn_after(uint32_t a, uint32_t b)
{
	return a != b && a - b < 1U << 31;
}

/* A new journal is full of zeros; anything else needs a valid header */
static bool
page_junk(const advfs_log_pg_t *pg)
{
	advfs_log_header_t zero;

	memset(&zero, 0, sizeof(zero));
	return advfs_log_header_validate(&pg->hdr) != ADVFS_E_OK &&
	    memcmp(&pg->hdr, &zero, sizeof(zero)) != 0;
}

int
advfs_jrnl_scrub(advfs_dom_t *dom)
{
	const advfs_volume_t *v = advfs_dom_vol(dom, 1);
	uint8_t buf[ADVFS_PGSZ];
	advfs_log_pg_t pg;
	advfs_jrnl_t j;
	uint32_t p;
	bool safe;
	int rc;

	rc = advfs_jrnl_load(dom, &j, false);
	memset(buf, 0, sizeof(buf));
	for (p = 0; v != NULL && rc == ADVFS_E_OK &&
	    p < v->rsv[ADVFS_RSV_LOG].npages; p++) {
		rc = advfs_jrnl_page(dom, p, &pg, &safe);
		if (rc == ADVFS_E_OK && page_junk(&pg))
			rc = advfs_rsv_write(dom, 1, ADVFS_RSV_LOG, p, buf);
	}
	/* The marker of a clean journal can be on one of these pages */
	if (rc == ADVFS_E_OK && j.clean && !j.empty)
		rc = advfs_jrnl_clear(dom, &j);
	advfs_jrnl_free(&j);
	return rc;
}

/* True if the log has the page with this LSN; *page is where */
static bool
jrnl_has(const advfs_jrnl_t *j, uint32_t lsn, uint32_t *page)
{
	uint32_t back = j->highest - lsn;

	if (lsn == 0 || lsn > j->highest || back >= j->npages)
		return false;
	*page = (j->head + j->npages - back) % j->npages;
	return j->lsn[*page] == lsn;
}

/* ------------------------------------------------------------------ */
/* Records                                                            */
/* ------------------------------------------------------------------ */

/* Payload of the record in a page, NULL if there is none */
static const uint8_t *
page_payload(const advfs_log_pg_t *pg, uint32_t *words)
{
	const uint8_t *data = (const uint8_t *)pg + sizeof(pg->hdr);
	advfs_log_rec_hdr_t rh;

	memcpy(&rh, data, sizeof(rh));
	*words = ADVFS_R32(rh.clientWordCnt);
	if (ADVFS_R32(rh.wordCnt) <= ADVFS_LOG_REC_HDR_WORDS || *words < 2 ||
	    *words > ADVFS_DATA_WORDS_PG - ADVFS_LOG_REC_HDR_WORDS)
		return NULL;
	return data + sizeof(rh);
}

static uint32_t
word_at(const uint8_t *p, uint32_t i)
{
	uint32_t v;

	memcpy(&v, p + (size_t)i * 4U, 4);
	return ADVFS_R32(v);
}

/* True for a commit record; words[] gets its data, 0 where it ends early.  LSNs
 * in it get the bias of the journal. */
static bool
page_commit(const advfs_jrnl_t *j, const advfs_log_pg_t *pg,
    uint32_t words[JRNL_COMMIT_MAX], uint32_t *nwords)
{
	const uint8_t *p;
	uint32_t n, i;

	p = page_payload(pg, &n);
	if (p == NULL || n < 4 || word_at(p, 0) != 0 ||
	    word_at(p, 3) != 0xFFFFFFFFU)
		return false;
	*nwords = n - 2U;
	for (i = 0; i < JRNL_COMMIT_MAX; i++)
		words[i] = i < *nwords ? word_at(p, i + 2U) : 0;
	for (i = 2; i < ADVFS_LOG_COMMIT_WORDS && i < *nwords; i++)
		words[i] += j->bias;
	if (*nwords > ADVFS_LOG_COMMIT_WRITE)
		words[ADVFS_LOG_COMMIT_WRITE] += j->bias;
	return true;
}

/* Whether the log has every record of the transaction that ends at lsn */
static bool
commit_complete(const advfs_jrnl_t *j, uint32_t lsn, const uint32_t *words,
    uint32_t nwords)
{
	uint32_t l, page;

	if (nwords < ADVFS_LOG_COMMIT_WORDS)
		return true;		/* older records do not say */
	if (words[3] > lsn || lsn - words[3] > JRNL_TXN_PAGES)
		return false;
	for (l = words[3]; l < lsn; l++) {
		if (!jrnl_has(j, l, &page))
			return false;
	}
	return true;
}

/*
 * Whether the log has every page behind the last checkpoint before the commit
 * record at lsn.  *gap is the page missing that the last call found, 0 at
 * first.
 */
static bool
no_gap(const advfs_jrnl_t *j, uint32_t lsn, const uint32_t *words,
    uint32_t nwords, uint32_t *gap)
{
	uint32_t page;

	if (nwords < 3)
		return true;		/* older records do not say */
	if (*gap == 0 || *gap >= lsn) {
		*gap = lsn;
		while (jrnl_has(j, *gap, &page))
			(*gap)--;
	}
	return *gap <= words[2];
}

/*
 * Whether a page is missing that was on disk before the write began that this
 * commit record is from.  No crash does that: the page was damaged later.
 */
static bool
page_lost(const advfs_jrnl_t *j, const uint32_t *words, uint32_t nwords)
{
	uint32_t l, page;

	if (nwords <= ADVFS_LOG_COMMIT_WRITE)
		return false;		/* older records do not say */
	l = words[2] + 1U;
	/* Whatever is in the record, not more than the log has */
	if (j->highest >= j->npages && l <= j->highest - j->npages)
		l = j->highest - j->npages + 1U;
	for (; l < words[ADVFS_LOG_COMMIT_WRITE] && l < j->highest; l++) {
		if (!jrnl_has(j, l, &page))
			return true;
	}
	return false;
}

static void *
grow(void *p, uint32_t n, uint32_t *alloc, size_t sz)
{
	uint32_t want;
	void *q;

	if (n < *alloc)
		return p;
	want = *alloc ? *alloc * 2U : 64U;
	q = realloc(p, want * sz);
	if (q != NULL)
		*alloc = want;
	return q;
}

static int
add_rec(advfs_jrnl_t *j, uint32_t lsn, uint32_t page, const uint8_t *p,
    uint32_t words)
{
	advfs_jrec_t *r;
	void *q;

	q = grow(j->rec, j->nrec, &j->nrec_alloc, sizeof(*j->rec));
	if (q == NULL)
		return ADVFS_E_NOMEM;
	j->rec = q;
	r = &j->rec[j->nrec];
	r->lsn = lsn;
	r->num = lsn - j->bias;
	r->page = page;
	r->agent = word_at(p, 0);
	r->redo = word_at(p, 1) == 1;
	r->len = (words - 2U) * 4U;
	r->data = malloc(r->len + 1U);
	if (r->data == NULL)
		return ADVFS_E_NOMEM;
	memcpy(r->data, p + 8, r->len);
	j->nrec++;
	return ADVFS_E_OK;
}

static advfs_jtxn_t *
add_txn(advfs_jrnl_t *j)
{
	void *q;

	q = grow(j->txn, j->ntxn, &j->ntxn_alloc, sizeof(*j->txn));
	if (q == NULL)
		return NULL;
	j->txn = q;
	memset(&j->txn[j->ntxn], 0, sizeof(*j->txn));
	return &j->txn[j->ntxn++];
}

/*
 * Group the records into transactions.  All records between two commit
 * records belong to the later one.
 *
 * One write takes many transactions to the log, and a crash can leave any
 * combination of its pages.  The newest commit record that has all its records
 * and no gap in front of it, back to the checkpoint that it names, ends the
 * log.  What is behind it has not touched anything but the log and is dropped.
 * A commit record that says that more belongs to it only ends the log if there
 * is no other: a volume with blocks in use that no file has is better than one
 * without the transactions.  The newest one of all can tell that a page was lost
 * after it was written.
 */
static int
jrnl_collect(advfs_dom_t *dom, advfs_jrnl_t *j)
{
	uint32_t words[JRNL_COMMIT_MAX], nwords, n, page, lsn;
	uint32_t end = 0, inside = 0, lo, top, first = 0, gap = 0, badrec = 0;
	const uint8_t *p;
	advfs_log_pg_t pg;
	advfs_jtxn_t *t;
	bool safe, newest = true;
	int rc;

	for (lsn = j->highest; lsn > 0 &&
	    j->highest - lsn <= JRNL_BATCH_PAGES + JRNL_TXN_PAGES + 1U;
	    lsn--) {
		if (!jrnl_has(j, lsn, &page))
			continue;
		rc = advfs_jrnl_page(dom, page, &pg, &safe);
		if (rc != ADVFS_E_OK)
			return rc;
		if (!page_commit(j, &pg, words, &nwords))
			continue;
		/* The marker of a clean journal takes the place of a page */
		if (newest && !j->clean && page_lost(j, words, nwords)) {
			j->lost = true;
			break;
		}
		newest = false;
		if (!commit_complete(j, lsn, words, nwords))
			continue;
		if (!no_gap(j, lsn, words, nwords, &gap)) {
			/* What was written that long ago was flushed: a page
			 * is damaged */
			if (j->highest - gap >
			    JRNL_BATCH_PAGES + JRNL_TXN_PAGES) {
				j->lost = true;
				break;
			}
			continue;
		}
		if (words[ADVFS_LOG_COMMIT_MORE] == 0) {
			end = lsn;
			break;
		}
		if (inside == 0)
			inside = lsn;
	}
	if (end == 0)
		end = inside;

	lo = top = end ? end : j->highest;
	while (jrnl_has(j, lo - 1U, &page))
		lo--;
	while (jrnl_has(j, top + 1U, &page))
		top++;
	/* So many pages without the end of a transaction are damage too */
	if (end == 0 && j->highest - lo > JRNL_BATCH_PAGES + JRNL_TXN_PAGES)
		j->lost = true;

	for (lsn = lo; lsn - lo <= top - lo; lsn++) {
		if (!jrnl_has(j, lsn, &page))
			return ADVFS_E_CORRUPT;
		rc = advfs_jrnl_page(dom, page, &pg, &safe);
		if (rc != ADVFS_E_OK)
			return rc;
		if (page_commit(j, &pg, words, &nwords)) {
			if (lsn > end) {
				/* Without all its records */
				while (j->nrec > first)
					free(j->rec[--j->nrec].data);
				break;
			}
			t = add_txn(j);
			if (t == NULL)
				return ADVFS_E_NOMEM;
			t->id = words[0];
			t->commit_lsn = lsn;
			t->committed = true;
			t->partial = words[3] != 0 &&
			    (words[3] < lo || words[3] > lsn);
			t->bad = badrec;
			badrec = 0;
			t->first = first;
			/* What is in front of the first record is left from
			 * a commit that failed */
			while (t->first < j->nrec &&
			    j->rec[t->first].lsn < words[3])
				t->first++;
			t->nrec = j->nrec - t->first;
			j->stable_lsn = words[2];
			first = j->nrec;
			continue;
		}
		p = page_payload(&pg, &n);
		/* It can as well be a commit record */
		if (p == NULL || word_at(p, 0) == 0 || word_at(p, 1) > 1) {
			badrec = lsn;
			continue;
		}
		rc = add_rec(j, lsn, page, p, n);
		if (rc != ADVFS_E_OK)
			return rc;
	}
	if (j->nrec > first) {
		t = add_txn(j);
		if (t == NULL)
			return ADVFS_E_NOMEM;
		t->first = first;
		t->nrec = j->nrec - first;
	}
	for (n = 0; n < j->ntxn; n++) {
		t = &j->txn[n];
		if (t->committed && t->bad > j->stable_lsn)
			t->partial = true;
	}
	return ADVFS_E_OK;
}

/* What page 0 tells about the journal if it is not the clean marker */
struct first_page {
	uint32_t	 num;		/* its LSN */
	bool		 known;
	bool		 used;		/* not only zeros */
};

/* The LSNs of the pages, as on the disk */
struct pages {
	uint32_t	*num;
	bool		*valid;
	uint32_t	 n;
};

/* Whether two LSNs can be from mounts that follow each other */
static bool
lsn_near(uint32_t a, uint32_t b)
{
	return a - b <= JRNL_LSN_NEAR || b - a <= JRNL_LSN_NEAR;
}

/*
 * The first page has the LSN of its record at the start of each sector, a
 * marker only in the first one.  If it is torn, the latest of them tells which
 * write it was.  But only if all of them can be from the last few writes, and
 * one of the other pages as well: else the page is damaged.
 */
static void
first_look(const uint8_t *buf, struct first_page *fp)
{
	const advfs_log_pg_t *pg = (const void *)buf;
	static const uint8_t zero[ADVFS_PGSZ];
	uint32_t i, lsn;

	fp->used = memcmp(buf, zero, sizeof(zero)) != 0;
	if (ADVFS_R32(pg->hdr.pgType) != ADVFS_PGT_FTXLOG)
		return;
	for (i = 0; i < ADVFS_PGSZ_IN_BLKS; i++) {
		lsn = word_at(buf, i * (ADVFS_BS_BLKSIZE / 4U));
		if (lsn == 0)
			continue;
		if (fp->known && !lsn_near(lsn, fp->num)) {
			fp->known = false;
			return;
		}
		if (!fp->known || lsn_after(lsn, fp->num))
			fp->num = lsn;
		fp->known = true;
	}
}

/* Whether the LSNs have wrapped around since the oldest of them */
static bool
has_wrapped(const struct pages *l)
{
	bool high = false, low = false;
	uint32_t p;

	for (p = 0; p < l->n; p++) {
		high |= l->valid[p] && l->num[p] >= ADVFS_LOG_LSN_WRAPPED;
		low |= l->valid[p] && l->num[p] < JRNL_LSN_LOW;
	}
	return high && low;
}

/*
 * How far the LSN of a page is behind n, the one of page 0.  False if it is not
 * of the last mount.  Each page has the next LSN, so the place of a page and
 * its LSN tell which one page 0 had in that round.  Every round of a mount gives
 * the same, but for whole rounds.  If the LSNs have wrapped around, one that
 * comes after n is more likely very old.
 */
static bool
page_fits(const struct pages *l, uint32_t p, uint32_t n, bool wrapped,
    int32_t *age)
{
	int32_t diff;

	*age = (int32_t)(l->num[p] - n);
	diff = *age - (int32_t)p;
	return diff % (int32_t)l->n == 0 && (!wrapped || diff <= 0);
}

/*
 * Every mount of a module that leaves the records of earlier ones in the
 * journal starts in page 0.  So forget the pages that do not fit to n, the LSN
 * of that.  They can have any LSN, also a higher one.  False if there are no
 * others: then page 0 is the torn first write of a mount, and all else is old.
 *
 * Old records can fit by chance.  If page 0 is torn, and there is nothing behind
 * it, then the record in front of it must be there.  Else do not trust them,
 * and take the newest of all.  If the mount has only begun, that is one of the
 * mount before, and it does no harm to replay it.
 */
static bool
last_mount(struct pages *l, uint32_t n, uint32_t *newest)
{
	const bool wrapped = has_wrapped(l);
	int32_t age, top = INT32_MIN, top_all = INT32_MIN;
	uint32_t p, newest_all = 0;
	bool fits;

	for (p = 0; p < l->n; p++) {
		if (!l->valid[p] || !lsn_near(l->num[p], n))
			continue;
		fits = page_fits(l, p, n, wrapped, &age);
		if (age > top_all) {
			top_all = age;
			newest_all = p;
		}
		if (fits && age > top) {
			top = age;
			*newest = p;
		}
	}
	if (top == INT32_MIN)
		return false;
	if (top < -1) {
		*newest = newest_all;
		return true;
	}
	for (p = 0; p < l->n; p++) {
		if (!lsn_near(l->num[p], n) ||
		    !page_fits(l, p, n, wrapped, &age))
			l->valid[p] = false;
	}
	return true;
}

/*
 * The same without the LSN of page 0.  If the LSNs have wrapped around, then
 * all pages must be of one mount, as nothing tells which was the last one.
 * Else the result is false.
 */
static bool
any_mount(const struct pages *l, uint32_t *newest)
{
	const bool wrapped = has_wrapped(l);
	uint32_t p, start, s = 0;
	bool found = false;

	*newest = 0;
	for (p = 0; p < l->n; p++) {
		if (!l->valid[p])
			continue;
		start = l->num[p] - p;
		if (!found || start == s + l->n)
			s = start;
		else if (wrapped && start != s && start != s - l->n)
			return false;
		if (!wrapped && (!found || l->num[p] > l->num[*newest]))
			*newest = p;
		found = true;
	}
	for (p = 0; p < l->n && wrapped; p++) {
		if (l->valid[p] && l->num[p] - p == s)
			*newest = p;
	}
	return true;
}

/*
 * Find the newest record.  LSNs at the start of the numbers get a bias, as all
 * others do then, so that newer ones are always higher.
 */
static void
jrnl_order(advfs_jrnl_t *j, struct pages *l, struct first_page *fp)
{
	uint32_t p, newest = 0;
	bool near = false;

	for (p = 0; p < l->n; p++)
		near |= l->valid[p] && lsn_near(l->num[p], fp->num);
	fp->known = fp->known && near;
	if (fp->known)
		j->stale = !last_mount(l, fp->num, &newest);
	else if (j->nvalid > 0)
		j->lost = !any_mount(l, &newest);
	else if (j->ntorn > JRNL_WRITE_PAGES)
		j->lost = true;		/* more than one write has */
	else
		j->stale = fp->used;
	if (j->stale) {
		memset(l->valid, 0, l->n * sizeof(*l->valid));
		l->num[0] = fp->known ? fp->num : 0;
	}
	if ((j->nvalid > 0 && l->num[newest] < JRNL_LSN_LOW) ||
	    (fp->known && fp->num < JRNL_LSN_LOW))
		j->bias = 1U << 31;
	if (j->nvalid > 0) {
		j->head = newest;
		j->highest = l->num[newest] + j->bias;
	}
	for (p = 0; p < l->n; p++)
		j->lsn[p] = l->valid[p] ? l->num[p] + j->bias : 0;
}

int
advfs_jrnl_load(advfs_dom_t *dom, advfs_jrnl_t *j, bool all)
{
	const advfs_volume_t *v = advfs_dom_vol(dom, 1);
	uint32_t p, tail = UINT32_MAX, nio = 0;
	struct pages l = { NULL, NULL, 0 };
	struct first_page fp = { 0 };
	uint8_t buf[ADVFS_PGSZ];
	bool safe, junk, weak = false;
	advfs_log_pg_t pg;
	int rc = ADVFS_E_OK;

	memset(j, 0, sizeof(*j));
	if (v == NULL)
		return ADVFS_E_CORRUPT;
	if (v->rsv[ADVFS_RSV_LOG].err != ADVFS_MAP_OK)
		return ADVFS_E_CORRUPT;
	j->npages = v->rsv[ADVFS_RSV_LOG].npages;
	if (j->npages == 0) {
		j->clean = j->empty = true;
		return ADVFS_E_OK;
	}
	if (v->rsv[ADVFS_RSV_LOG].nblks != j->npages)
		return ADVFS_E_CORRUPT;		/* has holes */
	j->lsn = calloc(j->npages, sizeof(*j->lsn));
	l.n = j->npages;
	l.num = calloc(l.n, sizeof(*l.num));
	l.valid = calloc(l.n, sizeof(*l.valid));
	if (j->lsn == NULL || l.num == NULL || l.valid == NULL) {
		rc = ADVFS_E_NOMEM;
		goto out;
	}

	for (p = 0; p < j->npages; p++) {
		bool marker;

		rc = advfs_rsv_read(dom, 1, ADVFS_RSV_LOG, p, buf);
		if (rc != ADVFS_E_OK) {
			/* Behind the marker of a clean journal nobody needs
			 * it */
			if (rc != ADVFS_E_IO || p == 0)
				goto out;
			rc = ADVFS_E_OK;
			nio++;
			if (tail == UINT32_MAX)
				tail = p;	/* perhaps */
			continue;
		}
		safe = advfs_jrnl_decode(buf, &pg);
		marker = (int16_t)ADVFS_R16((uint16_t)pg.hdr.curLastRec) ==
		    -1 && ADVFS_R32(pg.hdr.pgType) == ADVFS_PGT_FTXLOG;
		if (p == 0 && marker &&
		    ADVFS_R16(pg.hdr.pgSafe) == ADVFS_LOG_DIRTY) {
			j->clean = true;
			j->marker_lsn = ADVFS_R32(pg.hdr.thisPageLSN.num);
		}
		junk = page_junk(&pg);
		if (junk)
			j->njunk++;
		if (p == 0) {
			weak = junk && j->clean;
			if (!junk)
				first_look(buf, &fp);
		}
		/* advfs_jrnl_scrub() clears the damaged ones */
		if (!safe || junk) {
			/* Older modules put the marker behind the records */
			if (tail == UINT32_MAX) {
				tail = p;
				if (marker && !junk && !j->clean) {
					j->clean = true;
					j->marker_lsn = ADVFS_R32(
					    pg.hdr.thisPageLSN.num);
				}
			}
			if (ADVFS_R16(pg.hdr.pgSafe) == ADVFS_LOG_CLEAN &&
			    pg.hdr.thisPageLSN.num != 0)
				j->ntorn++;
			continue;
		}
		j->nvalid++;
		l.valid[p] = true;
		l.num[p] = ADVFS_R32(pg.hdr.thisPageLSN.num);
	}
	if (l.valid[0]) {
		fp.num = l.num[0];
		fp.known = true;
	}
	/* A damaged page that looks like the marker, but is not the newest */
	for (p = 0; p < j->npages && weak; p++) {
		if (l.valid[p] && !lsn_after(j->marker_lsn, l.num[p]))
			weak = j->clean = false;
	}
	if (nio > 0 && (all || !j->clean)) {
		rc = ADVFS_E_IO;
		goto out;
	}
	/* The records in front of the marker are only to look at */
	if (j->clean)
		memset(&fp, 0, sizeof(fp));
	jrnl_order(j, &l, &fp);
	if (j->clean && !all)
		j->lost = false;	/* nobody needs it */
	if (j->highest == 0 && !j->stale) {
		/* No record at all */
		j->empty = !j->lost;
		j->clean |= j->empty;
	} else if (!j->lost && !j->stale && (!j->clean || all)) {
		rc = jrnl_collect(dom, j);
	}
out:
	free(l.num);
	free(l.valid);
	return rc;
}

void
advfs_jrnl_free(advfs_jrnl_t *j)
{
	uint32_t i;

	for (i = 0; i < j->nrec; i++)
		free(j->rec[i].data);
	free(j->rec);
	free(j->txn);
	free(j->lsn);
	memset(j, 0, sizeof(*j));
}

/* ------------------------------------------------------------------ */
/* Applying a record                                                  */
/* ------------------------------------------------------------------ */

static int
sbm_write(advfs_dom_t *dom, uint32_t vd, uint32_t page, advfs_sbm_page_t *pg)
{
	uint32_t i;

	pg->xor_val = 0;
	for (i = 0; i < ADVFS_SBM_WORDS; i++)
		pg->xor_val ^= pg->map[i];
	return advfs_rsv_write(dom, vd, ADVFS_RSV_SBM, page, pg);
}

int
advfs_sbm_modify(advfs_dom_t *dom, uint32_t vd, uint32_t blk, uint32_t cnt,
    bool set)
{
	advfs_sbm_page_t pg;
	uint32_t page = UINT32_MAX, bit, w;
	int rc;

	while (cnt > 0) {
		if (blk / ADVFS_SBM_BITS != page) {
			if (page != UINT32_MAX) {
				rc = sbm_write(dom, vd, page, &pg);
				if (rc != ADVFS_E_OK)
					return rc;
			}
			page = blk / ADVFS_SBM_BITS;
			rc = advfs_rsv_read(dom, vd, ADVFS_RSV_SBM, page, &pg);
			if (rc != ADVFS_E_OK)
				return rc;
		}
		bit = blk % ADVFS_SBM_BITS;
		w = ADVFS_R32(pg.map[bit / 32U]);
		if (set)
			w |= 1U << (bit % 32U);
		else
			w &= ~(1U << (bit % 32U));
		pg.map[bit / 32U] = ADVFS_W32(w);
		blk++;
		cnt--;
	}
	return page == UINT32_MAX ? ADVFS_E_OK :
	    sbm_write(dom, vd, page, &pg);
}

/*
 * Whether a record can be about a volume that was taken out of the domain
 * after it.  What it says does not matter then.  At the end of the replay the
 * domain has to be complete without that volume.
 */
static bool
vol_gone(advfs_dom_t *dom, uint32_t vd)
{
	uint8_t buf[ADVFS_PGSZ];
	advfs_domain_root_t dr;

	if (vd < 2U || vd > ADVFS_MAX_VDI || advfs_dom_vol(dom, vd) != NULL ||
	    advfs_dom_read(dom, 1, MSFS_FAKE_SB_BLK, buf) != ADVFS_E_OK)
		return false;
	memcpy(&dr, buf, sizeof(dr));
	return advfs_domain_root_validate(&dr) == ADVFS_E_OK;
}

static int
apply_sbm(advfs_dom_t *dom, const advfs_jrec_t *r, bool set)
{
	const advfs_volume_t *v;
	struct ftx_sbm_rec s;
	uint32_t blk, cnt;

	if (r->len < sizeof(s))
		return ADVFS_E_CORRUPT;
	memcpy(&s, r->data, sizeof(s));
	blk = ADVFS_R32(s.start_cluster);
	cnt = ADVFS_R32(s.count);
	if (ADVFS_R32(s.version) == 1 &&
	    vol_gone(dom, ADVFS_R32(s.vd_index)))
		return ADVFS_E_OK;
	v = advfs_dom_vol(dom, ADVFS_R32(s.vd_index));
	if (ADVFS_R32(s.version) != 1 || v == NULL || blk >= v->pgs ||
	    cnt > v->pgs - blk)
		return ADVFS_E_CORRUPT;
	return advfs_sbm_modify(dom, v->vd, blk, cnt, set);
}

/* The BMT page and mcell that a tag names; ADVFS_E_NOENT if it is free */
static int
tag_cell(advfs_dom_t *dom, uint32_t tag, advfs_cell_ref_t *c,
    advfs_bmt_page_t *pg)
{
	advfs_tag_record_t rec;
	int rc;

	rc = advfs_tag_read(dom, tag, &rec);
	if (rc != ADVFS_E_OK)
		return rc;
	if (!(ADVFS_R16(rec.u.inuse.seqNo) & ADVFS_TD_IN_USE))
		return ADVFS_E_NOENT;
	c->vd = ADVFS_R16(rec.u.inuse.vdIndex);
	c->page = rec.u.inuse.bfMCId.page;
	c->cell = rec.u.inuse.bfMCId.cell;
	if (c->cell >= ADVFS_BSPG_CELLS)
		return ADVFS_E_CORRUPT;
	/* A later record says where the file went */
	if (vol_gone(dom, c->vd))
		return ADVFS_E_NOENT;
	rc = advfs_rsv_read(dom, c->vd, ADVFS_RSV_BMT, c->page, pg);
	if (rc != ADVFS_E_OK)
		return rc;
	if (advfs_bmt_page_validate(pg) != ADVFS_E_OK)
		return ADVFS_E_CORRUPT;
	/* The mcell can be free on disk before the tag is */
	return ADVFS_R32(pg->bsMCA[c->cell].tag.num) == tag ? ADVFS_E_OK :
	    ADVFS_E_NOENT;
}

static int
apply_stat(advfs_dom_t *dom, const advfs_jrec_t *r, bool undo)
{
	struct ftx_stat_rec s;
	advfs_bmt_page_t pg;
	advfs_cell_ref_t c;
	advfs_fs_stat_t *st;
	int rc;

	if (r->len < sizeof(s))
		return ADVFS_E_CORRUPT;
	memcpy(&s, r->data, sizeof(s));
	if (ADVFS_R32(s.version) != 1)
		return ADVFS_E_CORRUPT;
	rc = tag_cell(dom, ADVFS_R32(s.tag_num), &c, &pg);
	if (rc == ADVFS_E_NOENT)
		return ADVFS_E_OK;	/* a later record freed the file */
	if (rc != ADVFS_E_OK)
		return rc;
	st = advfs_rec_find(&pg.bsMCA[c.cell], ADVFS_BMTR_FS_STAT,
	    sizeof(*st), NULL);
	if (st == NULL)
		return ADVFS_E_OK;
	/* Both sides are little-endian */
	st->advfs_st_size = (int64_t)(undo ? s.old_size : s.new_size);
	st->advfs_st_mode = undo ? s.old_mode : s.new_mode;
	st->advfs_st_nlink = undo ? s.old_nlink : s.new_nlink;
	if (advfs_fs_stat_validate(st) != ADVFS_E_OK)
		return ADVFS_E_CORRUPT;
	return advfs_rsv_write(dom, c.vd, ADVFS_RSV_BMT, c.page, &pg);
}

static int
apply_xtnt(advfs_dom_t *dom, const advfs_jrec_t *r, bool undo)
{
	struct ftx_xtnt_rec x;
	advfs_bmt_page_t pg;
	advfs_cell_ref_t c;
	advfs_extent_rec_t *xr;
	uint32_t i, n;
	int rc;

	if (r->len < sizeof(x))
		return ADVFS_E_CORRUPT;
	memcpy(&x, r->data, sizeof(x));
	if (ADVFS_R32(x.version) != 1)
		return ADVFS_E_CORRUPT;
	rc = tag_cell(dom, ADVFS_R32(x.tag_num), &c, &pg);
	if (rc == ADVFS_E_NOENT)
		return ADVFS_E_OK;
	if (rc != ADVFS_E_OK)
		return rc;
	xr = advfs_rec_find(&pg.bsMCA[c.cell], ADVFS_BSR_XTNTS, sizeof(*xr),
	    NULL);
	if (xr == NULL)
		return ADVFS_E_OK;
	n = ADVFS_R16(undo ? x.old_xcnt : x.new_xcnt);
	if (n > ADVFS_BMT_XTNTS)
		return ADVFS_E_CORRUPT;
	xr->firstXtnt.xCnt = ADVFS_W16((uint16_t)n);
	for (i = 0; i < n; i++)
		xr->firstXtnt.bsXA[i] = undo ? x.old_xt[i] : x.new_xt[i];
	return advfs_rsv_write(dom, c.vd, ADVFS_RSV_BMT, c.page, &pg);
}

/* A read error or no memory must not look like damage */
static int
load_again(advfs_dom_t *dom)
{
	uint32_t i, f;

	advfs_dom_load(dom);
	for (i = 0; i < dom->nvol; i++) {
		for (f = 0; f < ADVFS_NRSV; f++) {
			if (dom->vol[i].rsv[f].err == ADVFS_MAP_IO)
				return ADVFS_E_IO;
		}
	}
	return dom->td_err == ADVFS_E_IO ? ADVFS_E_IO : ADVFS_E_OK;
}

/* One mcell and the free list of its page, as the transaction left them */
static int
apply_cell(advfs_dom_t *dom, const advfs_jrec_t *r, enum advfs_rsv file)
{
	struct ftx_cell_rec s;
	advfs_bmt_page_t pg;
	uint32_t vd, page, cell, cnt;
	int rc;

	if (r->len < sizeof(s))
		return ADVFS_E_CORRUPT;
	memcpy(&s, r->data, sizeof(s));
	vd = ADVFS_R32(s.vd_index);
	page = ADVFS_R32(s.bmt_page);
	cell = ADVFS_R32(s.cell);
	cnt = ADVFS_R32(s.free_cnt);
	if (ADVFS_R32(s.version) != 1 || cell >= ADVFS_BSPG_CELLS ||
	    cnt > ADVFS_BSPG_CELLS ||
	    (cnt > 0 && s.nextfree.cell >= ADVFS_BSPG_CELLS))
		return ADVFS_E_CORRUPT;
	if (vol_gone(dom, vd))
		return ADVFS_E_OK;
	rc = advfs_rsv_read(dom, vd, file, page, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	pg.nextfreeMCId = s.nextfree;
	pg.freeMcellCnt = s.free_cnt;
	pg.bsMCA[cell] = s.mc;
	if (advfs_bmt_page_validate(&pg) != ADVFS_E_OK)
		return ADVFS_E_CORRUPT;
	rc = advfs_rsv_write(dom, vd, file, page, &pg);
	/* The records behind this one can be about the new pages */
	if (rc == ADVFS_E_OK && file == ADVFS_RSV_RBMT)
		rc = load_again(dom);
	return rc;
}

static int
apply_cell_free(advfs_dom_t *dom, const advfs_jrec_t *r, bool undo)
{
	struct ftx_mcell_rec s;
	advfs_bmt_page_t pg;
	advfs_mcell_id_t prev;
	advfs_mcell_t *mc;
	uint32_t page, cell, cnt;
	int rc;

	if (r->len < sizeof(s))
		return ADVFS_E_CORRUPT;
	memcpy(&s, r->data, sizeof(s));
	page = ADVFS_R32(s.bmt_page);
	cell = ADVFS_R32(s.cell);
	cnt = ADVFS_R32(s.prev_free_count);
	if (ADVFS_R32(s.version) != 1 || cell >= ADVFS_BSPG_CELLS ||
	    cnt > ADVFS_BSPG_CELLS || (cnt == ADVFS_BSPG_CELLS && !undo) ||
	    ADVFS_R32(s.prev_free_cell) >= ADVFS_BSPG_CELLS)
		return ADVFS_E_CORRUPT;
	memset(&prev, 0, sizeof(prev));
	prev.cell = ADVFS_R32(s.prev_free_cell) & 0x1fU;
	prev.page = ADVFS_R32(s.prev_free_page) & 0x7ffffffU;

	/* The record does not name a volume: mcells are only on the first */
	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_BMT, page, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	if (advfs_bmt_page_validate(&pg) != ADVFS_E_OK)
		return ADVFS_E_CORRUPT;
	if (undo) {
		pg.nextfreeMCId = prev;
		pg.freeMcellCnt = ADVFS_W32(cnt);
	} else {
		if (pg.nextfreeMCId.cell == cell &&
		    pg.nextfreeMCId.page == page &&
		    ADVFS_R32(pg.freeMcellCnt) > cnt)
			return ADVFS_E_OK;
		mc = &pg.bsMCA[cell];
		mc->nextMCId = prev;
		memset(&mc->tag, 0, sizeof(mc->tag));
		memset(&mc->bfSetTag, 0, sizeof(mc->bfSetTag));
		memset(mc->bsMR0, 0, sizeof(mc->bsMR0));
		pg.nextfreeMCId.cell = cell & 0x1fU;
		pg.nextfreeMCId.page = page & 0x7ffffffU;
		pg.freeMcellCnt = ADVFS_W32(cnt + 1U);
	}
	return advfs_rsv_write(dom, 1, ADVFS_RSV_BMT, page, &pg);
}

static int
apply_tag(advfs_dom_t *dom, const advfs_jrec_t *r, bool undo)
{
	struct ftx_tag_rec s;
	const advfs_tag_record_t *val = undo ? &s.old_val : &s.new_val;
	advfs_tdir_pg_t td;
	int rc;

	if (r->len < sizeof(s))
		return ADVFS_E_CORRUPT;
	memcpy(&s, r->data, sizeof(s));
	if (ADVFS_R32(s.version) != 1)
		return ADVFS_E_CORRUPT;
	if (s.slot == 0) {
		/* The anchor: the tag directory has new pages */
		rc = advfs_rsv_read(dom, 1, ADVFS_RSV_TAGDIR, 0, &td);
		if (rc != ADVFS_E_OK)
			return rc;
		td.tMapA[0] = *val;
		rc = advfs_rsv_write(dom, 1, ADVFS_RSV_TAGDIR, 0, &td);
		return rc == ADVFS_E_OK ? load_again(dom) : rc;
	}
	if ((ADVFS_R16(val->u.inuse.seqNo) & ADVFS_TD_IN_USE) &&
	    (advfs_tag_record_validate(val) != ADVFS_E_OK ||
	    val->u.inuse.bfMCId.cell >= ADVFS_BSPG_CELLS))
		return ADVFS_E_CORRUPT;
	rc = advfs_tag_write(dom, ADVFS_R32(s.slot), val);
	/* The page of the tag was not part of the directory yet */
	return undo && rc == ADVFS_E_NOENT ? ADVFS_E_OK : rc;
}

/* Length of an entry without the slack behind its tag */
static uint32_t
build_entry(const struct ftx_dir_rec *s, uint8_t ent[272])
{
	uint32_t nlen = ADVFS_R16(s->namecount);
	uint32_t off = (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(nlen);

	memset(ent, 0, 272);
	memcpy(ent, &s->child_tag, 4);
	memcpy(ent + 4, &s->entry_size, 2);
	memcpy(ent + 6, &s->namecount, 2);
	memcpy(ent + 8, s->name, nlen);
	memcpy(ent + off, &s->child_tag, 4);
	memcpy(ent + off + 4U, &s->child_seq, 4);
	return off + 8U;
}

/* Whether the record of a name can be used, and its fields */
static int
dirent_rec(const advfs_jrec_t *r, struct ftx_dir_rec *s)
{
	uint32_t off;

	if (r->len < offsetof(struct ftx_dir_rec, slot_size))
		return ADVFS_E_CORRUPT;
	memset(s, 0, sizeof(*s));
	memcpy(s, r->data, r->len < sizeof(*s) ? r->len : sizeof(*s));
	off = ADVFS_R32(s->entry_offset);
	if ((ADVFS_R32(s->version) != 1 && (ADVFS_R32(s->version) != 2 ||
	    r->len < sizeof(*s))) || (off & 3U) != 0 ||
	    off > ADVFS_DIR_USABLE_SZ - ADVFS_DIR_ENTRY_MIN ||
	    ADVFS_R16(s->entry_size) > ADVFS_DIR_USABLE_SZ - off ||
	    ADVFS_R16(s->namecount) > ADVFS_DIR_MAX_NAME)
		return ADVFS_E_CORRUPT;
	return ADVFS_E_OK;
}

/* Whether a block is one of the metadata files */
static bool
is_reserved(const advfs_dom_t *dom, uint32_t vd, uint32_t blk)
{
	const advfs_volume_t *v = advfs_dom_vol(dom, vd);
	const advfs_run_t *r;
	uint32_t f, i;

	if (v == NULL || blk <= MSFS_RESERVED_BLKS)
		return true;
	for (f = 0; f < ADVFS_NRSV; f++) {
		for (i = 0; i < v->rsv[f].nrun; i++) {
			r = &v->rsv[f].run[i];
			if (r->vd == vd && r->blk != ADVFS_XTNT_TERM &&
			    blk >= r->blk && blk - r->blk < r->cnt)
				return true;
		}
	}
	return false;
}

static int
apply_dirent(advfs_dom_t *dom, const advfs_jrec_t *r, bool insert, bool undo)
{
	uint8_t buf[ADVFS_PGSZ], ent[272];
	uint32_t vd, blk, off, esz, slot, elen, half = ADVFS_PGSZ / 2U;
	struct ftx_dir_rec s;
	advfs_bmt_page_t bmt;
	advfs_cell_ref_t c;
	advfs_dirent_t de;
	advfs_file_t f;
	uint16_t v16;
	bool put = insert != undo;
	int rc;

	rc = dirent_rec(r, &s);
	if (rc != ADVFS_E_OK)
		return rc;
	off = ADVFS_R32(s.entry_offset);
	esz = ADVFS_R16(s.entry_size);

	/* A later transaction freed the directory, and that is on disk */
	rc = tag_cell(dom, ADVFS_R32(s.dir_tag), &c, &bmt);
	if (rc == ADVFS_E_NOENT)
		return ADVFS_E_OK;
	if (rc == ADVFS_E_OK)
		rc = advfs_file_open(dom, ADVFS_R32(s.dir_tag), &f);
	if (rc != ADVFS_E_OK)
		return rc;
	if (f.map.err == ADVFS_MAP_IO) {
		advfs_file_close(&f);
		return ADVFS_E_IO;
	}
	/* Or the tag has a new file.  Its pages are not a directory's. */
	if (f.has_attr && (f.attr.mode & S_IFMT) != S_IFDIR) {
		advfs_file_close(&f);
		return ADVFS_E_OK;
	}
	if (!advfs_map_find(&f.map, ADVFS_R32(s.page_idx), &vd, &blk) ||
	    is_reserved(dom, vd, blk))
		rc = ADVFS_E_CORRUPT;
	advfs_file_close(&f);
	if (rc != ADVFS_E_OK)
		return rc;
	rc = advfs_dom_read(dom, vd, blk, buf);
	if (rc != ADVFS_E_OK)
		return rc;

	if (!put) {
		/* Take the name away: the entry becomes a free one */
		memset(buf + off, 0, 4);
		return advfs_dom_write(dom, vd, blk, buf);
	}

	elen = build_entry(&s, ent);
	if (esz < elen || (esz & 3U) != 0 ||
	    advfs_dirent_decode(ent, 0, &de) != 1)
		return ADVFS_E_CORRUPT;
	if (ADVFS_R32(s.version) == 1) {
		/* The record does not say how much of the page the insert
		 * took.  A free entry that is still in place tells. */
		rc = advfs_dirent_decode(buf, off, &de);
		if (rc != 0 || de.size < esz) {
			if (off < half && off + elen > half &&
			    memcmp(buf + off, ent, half - off) == 0) {
				memcpy(buf + off, ent, elen);
				return advfs_dom_write(dom, vd, blk, buf);
			}
			return ADVFS_E_OK;	/* it is on disk already */
		}
		slot = de.size;
	} else {
		slot = ADVFS_R32(s.slot_size);
	}
	if (slot < esz || slot > ADVFS_DIR_USABLE_SZ - off || (slot & 3U) != 0)
		return ADVFS_E_CORRUPT;
	memset(buf + off, 0, slot);
	memcpy(buf + off, ent, elen);
	if (slot - esz >= ADVFS_DIR_ENTRY_MIN) {
		v16 = ADVFS_W16((uint16_t)(slot - esz));
		memcpy(buf + off + esz + 4U, &v16, 2);
	} else if (slot > esz) {
		/* Too small for a free entry: this one takes it */
		v16 = ADVFS_W16((uint16_t)slot);
		memcpy(buf + off + 4U, &v16, 2);
	}
	return advfs_dom_write(dom, vd, blk, buf);
}

static int
apply_volume(advfs_dom_t *dom, const advfs_jrec_t *r, bool add, bool undo)
{
	uint8_t buf[ADVFS_PGSZ];
	struct ftx_vd_add_rec s;	/* the remove record is the same */
	advfs_domain_root_t dr;
	uint32_t vd, off, count;
	int rc;

	if (r->len < sizeof(s))
		return ADVFS_E_CORRUPT;
	memcpy(&s, r->data, sizeof(s));
	vd = ADVFS_R32(s.vd_index);
	count = undo ? s.old_vd_count : s.new_vd_count;
	off = ADVFS_VOL_MEMBER_TBL_OFF +
	    (vd - 1U) * (uint32_t)sizeof(advfs_vol_member_t);
	if (ADVFS_R32(s.version) != 1 || vd == 0 || vd > ADVFS_MAX_VDI ||
	    off + sizeof(advfs_vol_member_t) > MSFS_MAGIC_OFFSET ||
	    ADVFS_R32(count) > ADVFS_MAX_VDI)
		return ADVFS_E_CORRUPT;
	if (add != undo &&
	    (advfs_vol_member_validate(&s.saved_member, 0) != ADVFS_E_OK ||
	    ADVFS_R32(s.saved_member.vdIndex) != vd))
		return ADVFS_E_CORRUPT;
	rc = advfs_dom_read(dom, 1, MSFS_FAKE_SB_BLK, buf);
	if (rc != ADVFS_E_OK)
		return rc;
	memcpy(&dr, buf, sizeof(dr));
	/* Not the checksum: the kernel changes the table and leaves it */
	if (ADVFS_R32(dr.magic) != MSFS_MAGIC ||
	    ADVFS_R32(dr.ods_version) != LAST_VALID_FS_VERSION ||
	    ADVFS_R32(dr.rbmt_blk) != MSFS_RESERVED_BLKS)
		return ADVFS_E_CORRUPT;
	dr.vd_count = count;
	dr.crc32c = ADVFS_W32(advfs_crc32c(&dr,
	    offsetof(advfs_domain_root_t, crc32c)));
	memcpy(buf, &dr, sizeof(dr));
	if (add != undo)
		memcpy(buf + off, &s.saved_member, sizeof(s.saved_member));
	else
		memset(buf + off, 0, sizeof(s.saved_member));
	return advfs_dom_write(dom, 1, MSFS_FAKE_SB_BLK, buf);
}

int
advfs_jrnl_apply(advfs_dom_t *dom, const advfs_jrec_t *r, bool undo)
{
	switch (r->agent) {
	case FTA_FS_UPDATE_V1:
		return apply_stat(dom, r, undo);
	case FTA_BS_XTNT_UPD_REC_V1:
		return apply_xtnt(dom, r, undo);
	case FTA_BS_BMT_PUT_REC_V1:
		return undo ? ADVFS_E_CORRUPT :
		    apply_cell(dom, r, ADVFS_RSV_BMT);
	case FTA_BS_RBMT_PUT_REC_V1:
		return undo ? ADVFS_E_CORRUPT :
		    apply_cell(dom, r, ADVFS_RSV_RBMT);
	case FTA_BS_BMT_FREE_MCELL_V1:
		return apply_cell_free(dom, r, undo);
	case FTA_BS_BMT_ALLOC_MCELL_V1:
		/* Has only the free list from before */
		return undo ? apply_cell_free(dom, r, true) : ADVFS_E_OK;
	case FTA_BS_TAG_WRITE_V1:
		return apply_tag(dom, r, undo);
	case FTA_BS_SBM_ALLOC_BITS_V1:
		return apply_sbm(dom, r, !undo);
	case FTA_BS_SBM_FREE_BITS_V1:
		return apply_sbm(dom, r, undo);
	case FTA_FS_INSERT_V1:
		return apply_dirent(dom, r, true, undo);
	case FTA_FS_REMOVE_V1:
		return apply_dirent(dom, r, false, undo);
	case FTA_BS_VD_ADD_V1:
		return apply_volume(dom, r, true, undo);
	case FTA_BS_VD_REMOVE_V1:
		return apply_volume(dom, r, false, undo);
	case FTA_BS_BMT_DEL_REC_V1:
	case FTA_BS_XTNT_CRT_REC:
	case FTA_BS_XTNT_DEL_REC:
	case FTA_FS_LINK_V1:
	case FTA_FS_CREATE_V1:
		return ADVFS_E_OK;	/* roots without data of their own */
	default:
		return ADVFS_E_BAD_VERSION;
	}
}

/* ------------------------------------------------------------------ */
/* Replay                                                             */
/* ------------------------------------------------------------------ */

int
advfs_tag_relink(advfs_dom_t *dom, bool holes)
{
	advfs_tdir_pg_t td;
	uint32_t page, slot, head;
	uint16_t in_use, dead;
	int rc;

	for (page = 0; page < dom->td_pages; page++) {
		rc = advfs_rsv_read(dom, 1, ADVFS_RSV_TAGDIR, page, &td);
		if (rc == ADVFS_E_CORRUPT && holes)
			continue;
		if (rc != ADVFS_E_OK)
			return rc;
		head = 0;
		in_use = dead = 0;
		for (slot = ADVFS_TD_TAGS_PG - 1U; slot > 0; slot--) {
			advfs_tag_record_t *t = &td.tMapA[slot];
			uint16_t seq = ADVFS_R16(t->u.free_slot.seqNo);

			if (seq & ADVFS_TD_IN_USE) {
				in_use++;
			} else if (seq == ADVFS_TD_DEAD_SLOT) {
				dead++;
			} else {
				t->u.free_slot.nextFreeMap = ADVFS_W32(head);
				head = slot;
			}
		}
		if (page == 0)
			td.tMapA[0].u.anchor.freeListHead = ADVFS_W32(head);
		td.tpPgHdr.nextFreeMap = ADVFS_W16((uint16_t)head);
		td.tpPgHdr.numAllocTMaps =
		    ADVFS_W16((uint16_t)(in_use + dead));
		td.tpPgHdr.numDeadTMaps = ADVFS_W16(dead);
		rc = advfs_rsv_write(dom, 1, ADVFS_RSV_TAGDIR, page, &td);
		if (rc != ADVFS_E_OK)
			return rc;
	}
	return ADVFS_E_OK;
}

/*
 * Put the page that a clean unmount leaves at the start of the log.  If that
 * replaces a record, only the first sector changes: when a crash cuts off the
 * write, there is either the marker or still the record.  A page that is
 * neither would hide the newest records, and older ones would be replayed.
 * Without that all other pages are empty, and the marker says so.
 */
static int
jrnl_mark(advfs_dom_t *dom, uint32_t lsn, bool replace)
{
	uint8_t buf[ADVFS_PGSZ];
	advfs_log_pg_t *pg = (void *)buf;
	int rc;

	memset(buf, 0, sizeof(buf));
	if (replace) {
		rc = advfs_rsv_read(dom, 1, ADVFS_RSV_LOG, 0, buf);
		if (rc != ADVFS_E_OK)
			return rc;
		memset(buf, 0, ADVFS_BS_BLKSIZE);
	} else {
		pg->hdr.firstLogRec.lsn.num = ADVFS_W32(ADVFS_LOG_MARK_ZEROED);
		pg->trlr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	}
	pg->hdr.thisPageLSN.num = ADVFS_W32(lsn);
	pg->hdr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	pg->hdr.pgSafe = ADVFS_W16(ADVFS_LOG_DIRTY);
	pg->hdr.curLastRec = -1;
	return advfs_rsv_write(dom, 1, ADVFS_RSV_LOG, 0, buf);
}

/* The LSN for a marker in front of old records */
static uint32_t
jrnl_next(const advfs_jrnl_t *j)
{
	uint32_t lsn = j->highest - j->bias;

	/* Pages that a crash left behind the marker can have a higher LSN */
	if (j->clean && (j->highest == 0 || !lsn_after(lsn, j->marker_lsn)))
		lsn = j->marker_lsn;
	return lsn == UINT32_MAX ? 1U : lsn + 1U;
}

int
advfs_jrnl_clear(advfs_dom_t *dom, const advfs_jrnl_t *j)
{
	return jrnl_mark(dom, jrnl_next(j), true);
}

int
advfs_jrnl_orphans(advfs_dom_t *dom, uint32_t *n)
{
	advfs_file_t f;
	uint32_t num;
	int rc;

	*n = 0;
	for (num = ADVFS_TAG_ROOT + 1U; num < dom->td_pages * ADVFS_TD_TAGS_PG;
	    num++) {
		rc = advfs_file_open(dom, num, &f);
		if (rc == ADVFS_E_NOMEM || rc == ADVFS_E_IO)
			return rc;
		if (rc != ADVFS_E_OK)
			continue;
		if (f.has_attr && advfs_attr_deleted(&f.attr))
			(*n)++;
		advfs_file_close(&f);
	}
	return ADVFS_E_OK;
}

/* A commit record without a transaction: all commits before it are on disk */
static int
jrnl_commit(advfs_dom_t *dom, uint32_t page, uint32_t lsn)
{
	uint8_t buf[ADVFS_PGSZ];
	advfs_log_pg_t *pg = (void *)buf;
	advfs_log_rec_hdr_t rh;
	uint32_t w[2U + ADVFS_LOG_COMMIT_WORDS], i;

	w[0] = 0;
	w[1] = ADVFS_W32(1);
	w[2] = 0;
	w[3] = 0xFFFFFFFFU;
	w[4] = ADVFS_W32(lsn - 1U);
	w[5] = ADVFS_W32(lsn);
	memset(&rh, 0, sizeof(rh));
	rh.wordCnt = ADVFS_W32(ADVFS_LOG_REC_HDR_WORDS +
	    2U + ADVFS_LOG_COMMIT_WORDS);
	rh.clientWordCnt = ADVFS_W32(2U + ADVFS_LOG_COMMIT_WORDS);
	rh.lsn.num = ADVFS_W32(lsn);
	memset(buf, 0, sizeof(buf));
	pg->hdr.thisPageLSN.num = ADVFS_W32(lsn);
	pg->hdr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	pg->hdr.pgSafe = ADVFS_W16(ADVFS_LOG_CLEAN);
	pg->trlr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	memcpy(buf + sizeof(pg->hdr), &rh, sizeof(rh));
	memcpy(buf + sizeof(pg->hdr) + sizeof(rh), w, sizeof(w));
	/* The first word of each sector is 0, as is its copy in the trailer */
	lsn = ADVFS_W32(lsn);
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++)
		memcpy(buf + i * ADVFS_BS_BLKSIZE, &lsn, 4);
	return advfs_rsv_write(dom, 1, ADVFS_RSV_LOG, page, buf);
}

/*
 * Give a page that is no record the LSN that it would have in the round before
 * the one that is written now.  With that at the start of each sector, a crash
 * in the middle of the next write to it cannot make a page out of two.
 */
static int
jrnl_filler(advfs_dom_t *dom, uint32_t page, uint32_t lsn)
{
	uint8_t buf[ADVFS_PGSZ];
	advfs_log_pg_t *pg = (void *)buf;
	uint32_t i;

	memset(buf, 0, sizeof(buf));
	pg->hdr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	pg->hdr.pgSafe = ADVFS_W16(ADVFS_LOG_DIRTY);
	pg->trlr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	lsn = ADVFS_W32(lsn);
	for (i = 0; i < ADVFS_PGSZ_IN_BLKS; i++)
		memcpy(buf + i * ADVFS_BS_BLKSIZE, &lsn, 4);
	return advfs_rsv_write(dom, 1, ADVFS_RSV_LOG, page, buf);
}

/*
 * Clear what does not belong to this mount from the pages that the next writes
 * take.  lsn is the one of the next record, in page.  Page 0 tells which pages
 * are of the last mount, so it must have the right one, however far it is.
 * What does not look like a page of a journal stays.  first: whether that page
 * is one of them, as the record goes to another one.
 */
static int
clear_old(advfs_dom_t *dom, const advfs_jrnl_t *j, uint32_t page, uint32_t lsn,
    bool first)
{
	static const uint8_t zero[ADVFS_PGSZ];
	uint8_t buf[ADVFS_PGSZ];
	advfs_log_pg_t pg;
	uint32_t i, p, num;
	bool safe;
	int rc;

	for (i = first ? 0 : 1; i < j->npages; i++) {
		p = (page + i) % j->npages;
		if (i >= JRNL_WRITE_PAGES && p != 0)
			continue;
		num = lsn + i - j->npages;
		rc = advfs_rsv_read(dom, 1, ADVFS_RSV_LOG, p, buf);
		if (rc != ADVFS_E_OK)
			return rc;
		safe = advfs_jrnl_decode(buf, &pg);
		if (p == 0 && num == 0)
			continue;
		if (page_junk(&pg) || (safe &&
		    ADVFS_R32(pg.hdr.thisPageLSN.num) == num) || (p != 0 &&
		    memcmp(buf, zero, sizeof(zero)) == 0))
			continue;
		rc = jrnl_filler(dom, p, num);
		if (rc != ADVFS_E_OK)
			return rc;
	}
	return ADVFS_E_OK;
}

int
advfs_jrnl_keep(advfs_dom_t *dom, const advfs_jrnl_t *j)
{
	uint32_t page = (j->head + 1U) % j->npages, skip;
	uint32_t lsn = j->highest - j->bias + 1U;
	int rc;

	/* Leave out the last LSNs and 0, which is none for older modules, and
	 * their pages as well */
	skip = 1U - lsn;
	if (skip <= JRNL_LSN_SPARE) {
		lsn = 1;
		page = (page + skip) % j->npages;
	}
	rc = clear_old(dom, j, page, lsn, page == lsn);
	/* Else page 0 would have LSN 0 */
	if (page == lsn)
		page = 0;
	return rc == ADVFS_E_OK ? jrnl_commit(dom, page, lsn) : rc;
}

/* Whether all pages are empty or have the header of a journal */
static int
jrnl_all_pages(advfs_dom_t *dom, uint32_t npages)
{
	static const uint8_t zero[ADVFS_PGSZ];
	advfs_log_pg_t pg;
	uint32_t p;
	int rc = ADVFS_E_OK;

	for (p = 0; p < npages && rc == ADVFS_E_OK; p++) {
		rc = advfs_rsv_read(dom, 1, ADVFS_RSV_LOG, p, &pg);
		if (rc == ADVFS_E_OK &&
		    advfs_log_header_validate(&pg.hdr) != ADVFS_E_OK &&
		    memcmp(&pg, zero, sizeof(pg)) != 0)
			rc = ADVFS_E_CORRUPT;
	}
	return rc;
}

/* Zero all pages but the first one and page keep */
static int
jrnl_zero(advfs_dom_t *dom, uint32_t npages, uint32_t keep)
{
	static const uint8_t zero[ADVFS_PGSZ];
	uint8_t buf[ADVFS_PGSZ];
	uint32_t p;
	int rc = ADVFS_E_OK;

	for (p = 1; p < npages && rc == ADVFS_E_OK; p++) {
		if (p == keep)
			continue;
		rc = advfs_rsv_read(dom, 1, ADVFS_RSV_LOG, p, buf);
		if (rc == ADVFS_E_OK && memcmp(buf, zero, sizeof(buf)) != 0)
			rc = advfs_rsv_write(dom, 1, ADVFS_RSV_LOG, p, zero);
		if (rc == ADVFS_E_OK && dom->nchanged >= JRNL_ZERO_PAGES)
			rc = advfs_dom_commit(dom);
	}
	return rc == ADVFS_E_OK ? advfs_dom_commit(dom) : rc;
}

/* All but the record of advfs_jrnl_keep(), which has the highest LSN */
static int
reset_kept(advfs_dom_t *dom, const advfs_jrnl_t *j)
{
	const advfs_jtxn_t *t = j->ntxn > 0 ? &j->txn[j->ntxn - 1U] : NULL;
	uint32_t first = j->highest - j->bias - j->head;
	int rc;

	if (j->lost || t == NULL || !t->committed || t->nrec > 0 ||
	    t->commit_lsn != j->highest || j->stable_lsn != j->highest - 1U)
		return ADVFS_E_CORRUPT;		/* it is needed */
	rc = jrnl_zero(dom, j->npages, j->head);
	/* Not zero: with that a record cut off by a crash still has an LSN in
	 * page 0 that can be told from an old one */
	if (rc == ADVFS_E_OK && j->head != 0)
		rc = jrnl_filler(dom, 0, first);
	return rc == ADVFS_E_OK ? advfs_dom_commit(dom) : rc;
}

/* The marker is there until page 0 changes for the last time, so nothing is
 * replayed */
static int
reset_clean(advfs_dom_t *dom, const advfs_jrnl_t *j)
{
	uint32_t lsn = jrnl_next(j);
	advfs_log_pg_t pg;
	int rc;

	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_LOG, 0, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	if (ADVFS_R32(pg.hdr.pgType) == ADVFS_PGT_FTXLOG &&
	    ADVFS_R16(pg.hdr.pgSafe) == ADVFS_LOG_DIRTY &&
	    (int16_t)ADVFS_R16((uint16_t)pg.hdr.curLastRec) == -1) {
		if (lsn == j->marker_lsn + 1U)
			lsn = j->marker_lsn;
	} else {
		if (j->nvalid + j->ntorn + j->njunk == 0)
			return ADVFS_E_OK;	/* never written to */
		/* An older module can have left the marker in another page */
		rc = jrnl_mark(dom, lsn, true);
		if (rc == ADVFS_E_OK)
			rc = advfs_dom_commit(dom);
	}
	if (rc == ADVFS_E_OK)
		rc = jrnl_zero(dom, j->npages, 0);
	if (rc == ADVFS_E_OK)
		rc = jrnl_mark(dom, lsn >= ADVFS_LOG_LSN_LIMIT ? 1U : lsn,
		    false);
	return rc == ADVFS_E_OK ? advfs_dom_commit(dom) : rc;
}

int
advfs_jrnl_reset(advfs_dom_t *dom, bool checked)
{
	const advfs_volume_t *v = advfs_dom_vol(dom, 1);
	advfs_jrnl_t j;
	int rc;

	if (dom->nchanged > 0)
		return ADVFS_E_IO;
	/* Nobody can replay one with a damaged map */
	if (v != NULL && (v->rsv[ADVFS_RSV_LOG].err != ADVFS_MAP_OK ||
	    v->rsv[ADVFS_RSV_LOG].nblks != v->rsv[ADVFS_RSV_LOG].npages))
		return ADVFS_E_OK;
	rc = advfs_jrnl_load(dom, &j, false);
	if (rc == ADVFS_E_OK && !checked)
		rc = jrnl_all_pages(dom, j.npages);
	if (rc == ADVFS_E_OK && j.npages > 0)
		rc = j.clean ? reset_clean(dom, &j) : reset_kept(dom, &j);
	advfs_jrnl_free(&j);
	return rc;
}

/* False if the record could not be applied */
static bool
apply_one(advfs_dom_t *dom, const advfs_jrec_t *r, bool undo,
    advfs_replay_t *res, FILE *log)
{
	int rc = advfs_jrnl_apply(dom, r, undo);

	if (rc == ADVFS_E_OK) {
		if (undo)
			res->nundo++;
		else
			res->nrec++;
		return true;
	}
	if (rc == ADVFS_E_IO || rc == ADVFS_E_NOMEM)
		res->err = rc;
	res->nfail++;
	if (log != NULL)
		fprintf(log, "journal: the %s record at LSN %u cannot be "
		    "%s (error %d)\n", advfs_jrnl_agent(r->agent), r->num,
		    undo ? "undone" : "replayed", rc);
	return false;
}

/* Whether all metadata files that are needed can be found */
static bool
maps_ok(const advfs_dom_t *dom)
{
	uint32_t i, f;

	for (i = 0; i < dom->nvol; i++) {
		for (f = 0; f < ADVFS_NRSV; f++) {
			/* Nothing is in the MISC file, and an added volume
			 * only has these two */
			if (f == ADVFS_RSV_MISC || (dom->vol[i].vd != 1 &&
			    f != ADVFS_RSV_SBM && f != ADVFS_RSV_BMT))
				continue;
			if (dom->vol[i].rsv[f].err != ADVFS_MAP_OK)
				return false;
		}
	}
	return dom->td_err == ADVFS_E_OK;
}

static bool
is_name_rec(const advfs_jrec_t *r)
{
	return r->agent == FTA_FS_INSERT_V1 || r->agent == FTA_FS_REMOVE_V1;
}

/* The last record that freed each tag, by its LSN */
struct tags_gone {
	uint32_t	*lsn;
	uint32_t	 n;
};

/* Note it if r, which is replayed now, freed a tag */
static int
tag_gone(const advfs_dom_t *dom, const advfs_jrec_t *r, struct tags_gone *g)
{
	uint32_t n = dom->td_pages * ADVFS_TD_TAGS_PG, tag;
	struct ftx_tag_rec s;
	uint32_t *q;

	if (r->agent != FTA_BS_TAG_WRITE_V1 || r->len < sizeof(s))
		return ADVFS_E_OK;
	memcpy(&s, r->data, sizeof(s));
	tag = ADVFS_R32(s.slot);
	if (tag == 0 || tag >= n || ADVFS_R32(s.version) != 1 ||
	    (ADVFS_R16(s.new_val.u.inuse.seqNo) & ADVFS_TD_IN_USE))
		return ADVFS_E_OK;
	if (tag >= g->n) {
		q = realloc(g->lsn, n * sizeof(*q));
		if (q == NULL)
			return ADVFS_E_NOMEM;
		memset(q + g->n, 0, (n - g->n) * sizeof(*q));
		g->lsn = q;
		g->n = n;
	}
	g->lsn[tag] = r->lsn;
	return ADVFS_E_OK;
}

/* Whether the directory of a name record is deleted after the record.  Its
 * tag can be that of another directory by the end of the journal. */
static bool
dir_gone(const advfs_jrec_t *r, const struct tags_gone *g)
{
	struct ftx_dir_rec s;

	return dirent_rec(r, &s) == ADVFS_E_OK &&
	    ADVFS_R32(s.dir_tag) < g->n &&
	    g->lsn[ADVFS_R32(s.dir_tag)] > r->lsn;
}

int
advfs_jrnl_replay(advfs_dom_t *dom, const advfs_jrnl_t *j, uint32_t to_lsn,
    advfs_replay_t *res, FILE *log)
{
	const advfs_jtxn_t *t;
	const advfs_jrec_t *rec;
	struct tags_gone gone = { NULL, 0 };
	bool ok, names;
	uint32_t i, r, pass;
	int rc;

	memset(res, 0, sizeof(*res));
	if (j->clean)
		return ADVFS_E_OK;
	if (j->lost)
		return ADVFS_E_CORRUPT;
	res->err = load_again(dom);
	if (res->err != ADVFS_E_OK)
		return res->err;
	ok = maps_ok(dom);

	for (i = 0; i < j->ntxn; i++) {
		t = &j->txn[i];
		if (t->committed && t->partial &&
		    t->commit_lsn > j->stable_lsn &&
		    (to_lsn == 0 || t->commit_lsn <= to_lsn))
			return ADVFS_E_CORRUPT;
	}

	/* Undo first, as the module does */
	for (i = 0; i < j->ntxn && to_lsn == 0; i++) {
		t = &j->txn[i];
		if (t->committed)
			continue;
		for (r = t->nrec; r > 0; r--) {
			if (!j->rec[t->first + r - 1U].redo)
				(void)apply_one(dom,
				    &j->rec[t->first + r - 1U], true, res,
				    log);
			if (res->err != 0)
				return res->err;
		}
	}
	/*
	 * The names come last.  Home blocks can be newer than a record, and
	 * then the extent map of a directory is a mixture of old and new until
	 * all records of its mcells are replayed.
	 */
	rc = ADVFS_E_OK;
	for (pass = 0; pass < 2 && rc == ADVFS_E_OK; pass++) {
		names = pass == 1;
		for (i = 0; i < j->ntxn && rc == ADVFS_E_OK; i++) {
			t = &j->txn[i];
			if (!t->committed || t->commit_lsn <= j->stable_lsn ||
			    (to_lsn != 0 && t->commit_lsn > to_lsn))
				continue;
			for (r = 0; r < t->nrec && rc == ADVFS_E_OK; r++) {
				rec = &j->rec[t->first + r];
				if (!rec->redo || is_name_rec(rec) != names ||
				    (names && dir_gone(rec, &gone)))
					continue;
				if (apply_one(dom, rec, false, res, log))
					rc = tag_gone(dom, rec, &gone);
				else
					rc = res->err;
			}
			if (!names)
				res->ntxn++;
		}
	}
	free(gone.lsn);
	if (rc != ADVFS_E_OK)
		return rc;

	rc = load_again(dom);
	if (rc != ADVFS_E_OK)
		return rc;
	/* Do not give up a journal that made things worse, or that was
	 * replayed by the wrong maps */
	if (!maps_ok(dom)) {
		if (log != NULL)
			fprintf(log, ok ? "journal: it damages the map of a "
			    "metadata file\n" : "journal: the map of a "
			    "metadata file is damaged\n");
		res->rest = !ok;
		return ADVFS_E_CORRUPT;
	}
	if (!advfs_dom_complete(dom)) {
		if (log != NULL)
			fprintf(log, "journal: a volume of the domain is "
			    "missing\n");
		res->rest = true;
		return ADVFS_E_CORRUPT;
	}
	return advfs_tag_relink(dom, false);
}

/* ------------------------------------------------------------------ */
/* Text                                                               */
/* ------------------------------------------------------------------ */

const char *
advfs_jrnl_agent(uint32_t agent)
{
	switch (agent) {
	case 0:				return "commit";
	case FTA_FS_UPDATE_V1:		return "attributes";
	case FTA_BS_BMT_FREE_MCELL_V1:	return "mcell-free";
	case FTA_BS_BMT_PUT_REC_V1:	return "mcell-write";
	case FTA_BS_RBMT_PUT_REC_V1:	return "rbmt-mcell-write";
	case FTA_BS_BMT_ALLOC_MCELL_V1:	return "mcell-alloc";
	case FTA_BS_BMT_DEL_REC_V1:	return "mcell-record-delete";
	case FTA_BS_TAG_WRITE_V1:	return "tag-write";
	case FTA_BS_SBM_ALLOC_BITS_V1:	return "blocks-alloc";
	case FTA_BS_SBM_FREE_BITS_V1:	return "blocks-free";
	case FTA_BS_XTNT_UPD_REC_V1:	return "extents";
	case FTA_BS_XTNT_CRT_REC:	return "extents-create";
	case FTA_BS_XTNT_DEL_REC:	return "extents-chain";
	case FTA_FS_REMOVE_V1:		return "name-remove";
	case FTA_FS_INSERT_V1:		return "name-insert";
	case FTA_FS_LINK_V1:		return "link";
	case FTA_FS_CREATE_V1:		return "create";
	case FTA_BS_VD_ADD_V1:		return "volume-add";
	case FTA_BS_VD_REMOVE_V1:	return "volume-remove";
	default:			return "unknown";
	}
}

void
advfs_jrec_str(const advfs_jrec_t *r, char *buf, size_t sz)
{
	union {
		struct ftx_mcell_rec	m;
		struct ftx_cell_rec	c;
		struct ftx_tag_rec	t;
		struct ftx_sbm_rec	b;
		struct ftx_xtnt_rec	x;
		struct ftx_dir_rec	d;
		struct ftx_stat_rec	s;
		struct ftx_vd_add_rec	v;
	} u;
	char name[4U * ADVFS_DIR_MAX_NAME + 8U];
	uint32_t n;

	memset(&u, 0, sizeof(u));
	memcpy(&u, r->data, r->len < sizeof(u) ? r->len : sizeof(u));
	buf[0] = '\0';
	switch (r->agent) {
	case FTA_FS_UPDATE_V1:
		snprintf(buf, sz, "tag %u size %llu->%llu mode %o->%o nlink "
		    "%u->%u", ADVFS_R32(u.s.tag_num),
		    (unsigned long long)ADVFS_R64(u.s.old_size),
		    (unsigned long long)ADVFS_R64(u.s.new_size),
		    ADVFS_R32(u.s.old_mode), ADVFS_R32(u.s.new_mode),
		    ADVFS_R32(u.s.old_nlink), ADVFS_R32(u.s.new_nlink));
		break;
	case FTA_BS_BMT_PUT_REC_V1:
	case FTA_BS_RBMT_PUT_REC_V1:
		snprintf(buf, sz, "volume %u mcell %u.%u tag %u, then %u free",
		    ADVFS_R32(u.c.vd_index), ADVFS_R32(u.c.bmt_page),
		    ADVFS_R32(u.c.cell), ADVFS_R32(u.c.mc.tag.num),
		    ADVFS_R32(u.c.free_cnt));
		break;
	case FTA_BS_BMT_FREE_MCELL_V1:
	case FTA_BS_BMT_ALLOC_MCELL_V1:
		snprintf(buf, sz, "mcell %u.%u, before %u free from %u.%u",
		    ADVFS_R32(u.m.bmt_page), ADVFS_R32(u.m.cell),
		    ADVFS_R32(u.m.prev_free_count),
		    ADVFS_R32(u.m.prev_free_page),
		    ADVFS_R32(u.m.prev_free_cell));
		break;
	case FTA_BS_TAG_WRITE_V1: {
		const advfs_tag_record_t *t = r->redo ? &u.t.new_val :
		    &u.t.old_val;

		if (ADVFS_R16(t->u.inuse.seqNo) & ADVFS_TD_IN_USE)
			snprintf(buf, sz, "tag %u.%x volume %u mcell %u.%u",
			    ADVFS_R32(u.t.slot), ADVFS_R16(t->u.inuse.seqNo),
			    ADVFS_R16(t->u.inuse.vdIndex),
			    (unsigned)t->u.inuse.bfMCId.page,
			    (unsigned)t->u.inuse.bfMCId.cell);
		else
			snprintf(buf, sz, "tag %u free, next %u",
			    ADVFS_R32(u.t.slot),
			    ADVFS_R32(t->u.free_slot.nextFreeMap));
		break;
	}
	case FTA_BS_SBM_ALLOC_BITS_V1:
	case FTA_BS_SBM_FREE_BITS_V1:
		snprintf(buf, sz, "volume %u blocks %u+%u",
		    ADVFS_R32(u.b.vd_index), ADVFS_R32(u.b.start_cluster),
		    ADVFS_R32(u.b.count));
		break;
	case FTA_BS_XTNT_UPD_REC_V1:
		n = ADVFS_R16(r->redo ? u.x.new_xcnt : u.x.old_xcnt);
		snprintf(buf, sz, "tag %u, %u entries: %u at %u, %u at %u",
		    ADVFS_R32(u.x.tag_num), n,
		    ADVFS_R32(r->redo ? u.x.new_xt[0].bfPage :
		    u.x.old_xt[0].bfPage),
		    ADVFS_R32(r->redo ? u.x.new_xt[0].vdBlk :
		    u.x.old_xt[0].vdBlk),
		    ADVFS_R32(r->redo ? u.x.new_xt[1].bfPage :
		    u.x.old_xt[1].bfPage),
		    ADVFS_R32(r->redo ? u.x.new_xt[1].vdBlk :
		    u.x.old_xt[1].vdBlk));
		break;
	case FTA_FS_INSERT_V1:
	case FTA_FS_REMOVE_V1:
		n = ADVFS_R16(u.d.namecount);
		if (n > ADVFS_DIR_MAX_NAME)
			n = ADVFS_DIR_MAX_NAME;
		snprintf(buf, sz, "directory %u page %u offset %u: \"%s\" "
		    "tag %u.%x", ADVFS_R32(u.d.dir_tag),
		    ADVFS_R32(u.d.page_idx), ADVFS_R32(u.d.entry_offset),
		    advfs_name_str(u.d.name, n, name, sizeof(name)),
		    ADVFS_R32(u.d.child_tag), ADVFS_R32(u.d.child_seq));
		break;
	case FTA_BS_VD_ADD_V1:
	case FTA_BS_VD_REMOVE_V1:
		snprintf(buf, sz, "volume %u, count %u->%u",
		    ADVFS_R32(u.v.vd_index), ADVFS_R32(u.v.old_vd_count),
		    ADVFS_R32(u.v.new_vd_count));
		break;
	default:
		snprintf(buf, sz, "%u bytes", r->len);
	}
}

void
advfs_jrnl_print(const advfs_jrnl_t *j, FILE *out)
{
	uint32_t t, r;
	char buf[1400];

	for (t = 0; t < j->ntxn; t++) {
		const advfs_jtxn_t *x = &j->txn[t];

		fprintf(out, "transaction %u: %u records%s", x->id, x->nrec,
		    x->partial ? ", incomplete" : "");
		if (!x->committed)
			fprintf(out, ", not committed\n");
		else
			fprintf(out, ", commit lsn %u%s\n",
			    x->commit_lsn - j->bias,
			    !j->clean && x->commit_lsn > j->stable_lsn ?
			    ", to replay" : "");
		for (r = x->first; r < x->first + x->nrec; r++) {
			const advfs_jrec_t *rec = &j->rec[r];

			advfs_jrec_str(rec, buf, sizeof(buf));
			fprintf(out, "  lsn %-8u page %-4u %-4s %-15s %s\n",
			    rec->num, rec->page, rec->agent == 0 ? "" :
			    rec->redo ? "redo" : "undo",
			    advfs_jrnl_agent(rec->agent), buf);
		}
	}
}
