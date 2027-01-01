/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_t64.c -- read the files of a domain made by Tru64 UNIX.
 * See advfs_t64.h, and ods_tru64.h for the layout.
 *
 * What a file is made of:
 *  - The tag directory of its fileset has the primary mcell for each tag.
 *    Mcells are in the BMT of a volume, and more can be chained to one.
 *  - Its last page can be a frag, some KB in a file that all files of the
 *    fileset share.  Here this is a run on volume 0.
 *  - The files of a clone share the mcells of the original until that changes.
 *    After that their maps have the pages that were saved, and all others are
 *    still those of the original.  If a truncate of that was not finished, some
 *    are in the list of deleted files.
 *  - A file can be striped over volumes, with a map for each stripe.
 *
 * What is lost is looked for elsewhere.  Without the map of a BMT its pages
 * are found by their headers.  Without a tag, a file is found by what its
 * primary mcell says.
 */

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/ods_tru64.h"
#include "advfs/advfs_errno.h"
#include "advfs_t64.h"

#define NONE		ADVFS_XTNT_TERM
#define PERM		ADVFS_PERM_HOLE_START
/* The kernel module takes a longer chain for a loop, too */
#define MAX_CHAIN	100000U

static bool
has_blk(uint32_t blk)
{
	return blk != NONE && blk != PERM;
}

static void __attribute__((format(printf, 2, 3)))
bad(advfs_t64_t *t, const char *fmt, ...)
{
	va_list ap;

	t->nbad++;
	fputs(t->pre, t->log);
	va_start(ap, fmt);
	vfprintf(t->log, fmt, ap);
	va_end(ap);
	fputc('\n', t->log);
}

/* Something to know, but not damage */
static void __attribute__((format(printf, 2, 3)))
note(const advfs_t64_t *t, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(t->log, fmt, ap);
	va_end(ap);
	fputc('\n', t->log);
}

/* ------------------------------------------------------------------ */
/* Blocks and mcells                                                  */
/* ------------------------------------------------------------------ */

static int
bytes_read(const advfs_t64_t *t, uint32_t vd, uint64_t off, void *buf,
    size_t len)
{
	advfs_volume_t *v = advfs_dom_vol(t->dom, vd);

	if (v == NULL)
		return ADVFS_E_CORRUPT;
	return advfs_vol_read(v, off, buf, len) == 0 ? ADVFS_E_OK :
	    ADVFS_E_IO;
}

/* A page of a file or bitfile.  ADVFS_E_CORRUPT: it has no block. */
static int
page_read(const advfs_t64_t *t, const advfs_map_t *map, uint32_t page,
    void *buf)
{
	const advfs_run_t *r = advfs_map_run(map, page);

	if (r == NULL || !has_blk(r->blk))
		return ADVFS_E_CORRUPT;
	return bytes_read(t, r->vd, (r->blk + (uint64_t)(page - r->page) *
	    ADVFS_T64_PG_BLKS) * ADVFS_BS_BLKSIZE, buf, ADVFS_PGSZ);
}

/*
 * Where an mcell of a file is, or with rsvd one of a reserved bitfile.  The
 * header of its page is not looked at: with a damaged one the mcells can still
 * be good, and each has the tag that it must have.
 */
static int
cell_place(const advfs_t64_t *t, bool rsvd, const advfs_cell_ref_t *c,
    uint64_t *off)
{
	const advfs_volume_t *v = advfs_dom_vol(t->dom, c->vd);
	const bool own_bmt = t->version >= ADVFS_T64_RBMT_VERSION;
	uint64_t blk = MSFS_RESERVED_BLKS;
	const advfs_run_t *r;

	if (v == NULL || c->cell >= ADVFS_BSPG_CELLS)
		return ADVFS_E_CORRUPT;
	/* What the first page says leads to the others */
	if (c->page != 0 || (!rsvd && own_bmt)) {
		r = advfs_map_run(&v->rsv[rsvd && own_bmt ? ADVFS_RSV_RBMT :
		    ADVFS_RSV_BMT], c->page);
		if (r == NULL || !has_blk(r->blk))
			return ADVFS_E_CORRUPT;
		blk = r->blk + (uint64_t)(c->page - r->page) *
		    ADVFS_T64_PG_BLKS;
	}
	*off = blk * ADVFS_BS_BLKSIZE + offsetof(advfs_bmt_page_t, bsMCA) +
	    c->cell * sizeof(advfs_mcell_t);
	return ADVFS_E_OK;
}

static int
cell_read(const advfs_t64_t *t, bool rsvd, const advfs_cell_ref_t *c,
    advfs_mcell_t *mc)
{
	uint64_t off;
	int rc = cell_place(t, rsvd, c, &off);

	return rc != ADVFS_E_OK ? rc : bytes_read(t, c->vd, off, mc,
	    sizeof(*mc));
}

/* The mcell behind mc.  False at the end of the chain. */
static bool
cell_next(const advfs_mcell_t *mc, advfs_cell_ref_t *c)
{
	c->vd = ADVFS_R16(mc->nextVdIndex);
	c->page = mc->nextMCId.page;
	c->cell = mc->nextMCId.cell;
	return c->vd != 0;
}

/* An mcell from before, to find out that a chain goes in a circle */
struct loop {
	advfs_cell_ref_t at;
	uint32_t	 n, next;
};

/* True if the chain has come to c before, or is far too long */
static bool
in_loop(struct loop *l, const advfs_cell_ref_t *c)
{
	if (l->n > 0 && c->vd == l->at.vd && c->page == l->at.page &&
	    c->cell == l->at.cell)
		return true;
	if (l->n == l->next) {
		l->at = *c;
		l->next = l->next * 2U + 1U;
	}
	return ++l->n > MAX_CHAIN;
}

/*
 * Look for a record in the chain of a primary mcell, and leave the mcell that
 * has it in *mc.  NULL if there is none, or if the chain is damaged in front
 * of it; then *broken is set.
 */
static const void *
chain_find(const advfs_t64_t *t, bool rsvd, const advfs_cell_ref_t *prim,
    uint32_t type, size_t min, uint32_t *len, advfs_mcell_t *mc, bool *broken)
{
	struct loop loop = { { 0, 0, 0 }, 0, 0 };
	advfs_cell_ref_t c = *prim;
	uint32_t n, tag = 0;
	const void *rec;

	*broken = false;
	for (n = 0; !in_loop(&loop, &c); n++) {
		if (cell_read(t, rsvd, &c, mc) != ADVFS_E_OK)
			break;
		if (n == 0)
			tag = mc->tag.num;
		else if (mc->tag.num != tag)
			break;
		rec = advfs_rec_find(mc, type, min, len);
		if (rec != NULL)
			return rec;
		if (!cell_next(mc, &c))
			return NULL;
	}
	*broken = true;
	return NULL;
}

int
advfs_t64_vol_attr(const advfs_t64_t *t, uint32_t vd, advfs_vol_attr_t *va,
    uint64_t *off)
{
	advfs_cell_ref_t c = { vd, 0, ADVFS_T64_CELL_RBMT };
	struct loop loop = { { 0, 0, 0 }, 0, 0 };
	const void *rec;
	advfs_mcell_t mc;

	while (!in_loop(&loop, &c) && cell_place(t, true, &c, off) ==
	    ADVFS_E_OK && bytes_read(t, c.vd, *off, &mc, sizeof(mc)) ==
	    ADVFS_E_OK) {
		rec = advfs_rec_find(&mc, ADVFS_BSR_VD_ATTR, sizeof(*va), NULL);
		if (rec != NULL) {
			memcpy(va, rec, sizeof(*va));
			*off += (uint64_t)((const uint8_t *)rec -
			    (const uint8_t *)&mc);
			return c.vd == vd ? ADVFS_E_OK : ADVFS_E_CORRUPT;
		}
		if (!cell_next(&mc, &c))
			break;
	}
	return ADVFS_E_CORRUPT;
}

/* ------------------------------------------------------------------ */
/* Extent maps                                                        */
/* ------------------------------------------------------------------ */

bool
advfs_t64_part(const advfs_mcell_t *mc)
{
	const advfs_t64_cl_attr_t *c;
	const advfs_t64_attr_t *a;
	size_t i;

	a = advfs_rec_find(mc, ADVFS_BSR_ATTR, sizeof(*a) + sizeof(*c), NULL);
	if (a == NULL || a->bfPgSz != 0 || ADVFS_R32(a->state) !=
	    ADVFS_T64_BSRA_VALID)
		return false;
	c = (const void *)(a + 1);
	for (i = 0; i < sizeof(*c); i++) {
		if (((const uint8_t *)c)[i] != 0)
			return false;
	}
	return true;
}

static int
map_fail(advfs_map_t *map, enum advfs_map_err err, const char *why)
{
	map->err = err;
	map->why = why;
	return ADVFS_E_CORRUPT;
}

/* Runs come in ascending order, but for those of a striped file */
static int
run_add(advfs_map_t *map, uint32_t page, uint32_t cnt, uint32_t blk,
    uint32_t vd)
{
	advfs_run_t *r;
	uint32_t n;

	if (map->nrun == map->nrun_alloc) {
		n = map->nrun_alloc ? map->nrun_alloc * 2U : 4U;
		r = realloc(map->run, n * sizeof(*r));
		if (r == NULL) {
			(void)map_fail(map, ADVFS_MAP_IO, "needs more memory");
			return ADVFS_E_NOMEM;
		}
		map->run = r;
		map->nrun_alloc = n;
	}
	r = &map->run[map->nrun++];
	memset(r, 0, sizeof(*r));
	r->page = page;
	r->cnt = cnt;
	r->blk = blk;
	r->vd = vd;
	if (has_blk(blk))
		map->nblks += cnt;
	return ADVFS_E_OK;
}

static int
run_cmp(const void *a, const void *b)
{
	const advfs_run_t *x = a, *y = b;

	return x->page < y->page ? -1 : x->page > y->page;
}

/*
 * The extents of a record, which go on where those before have ended.  Holes
 * are left out, but not the permanent ones of a clone.  The first one of a part
 * can be anywhere.  With holes, its holes are kept as permanent ones.
 */
static int
extents_add(const advfs_t64_t *t, advfs_map_t *map, uint32_t vd,
    const advfs_extent_t *x, uint32_t n, bool part, bool holes)
{
	const advfs_volume_t *v = advfs_dom_vol(t->dom, vd);
	uint32_t i, page, next, blk;
	int rc;

	if (v == NULL)
		return map_fail(map, ADVFS_MAP_CHAIN, "goes on in a volume "
		    "that was not given");
	if (part && n > 0 && map->npages == 0)
		map->npages = ADVFS_R32(x[0].bfPage);
	if (n == 0 || ADVFS_R32(x[0].bfPage) != map->npages)
		return map_fail(map, ADVFS_MAP_ORDER, "has a damaged map");
	for (i = 0; i + 1U < n; i++) {
		page = ADVFS_R32(x[i].bfPage);
		next = ADVFS_R32(x[i + 1U].bfPage);
		blk = ADVFS_R32(x[i].vdBlk);
		if (next <= page)
			return map_fail(map, ADVFS_MAP_ORDER,
			    "has a damaged map");
		if (has_blk(blk) && (blk + (uint64_t)(next - page) *
		    ADVFS_T64_PG_BLKS > (v->dev_pgs + 1ULL) *
		    ADVFS_T64_PG_BLKS || (uint64_t)map->nblks + next - page >
		    t->max_pgs))
			return map_fail(map, ADVFS_MAP_RANGE, "has blocks "
			    "outside of the volume in its map");
		if (blk != NONE || holes) {
			rc = run_add(map, page, next - page, blk == NONE ?
			    PERM : blk, vd);
			if (rc != ADVFS_E_OK)
				return rc;
		}
		map->npages = next;
	}
	if (has_blk(ADVFS_R32(x[n - 1U].vdBlk)))
		return map_fail(map, ADVFS_MAP_END, "has a map without an "
		    "end");
	return ADVFS_E_OK;
}

/* Put the maps of the stripes together: seg pages of the first one, then seg
 * pages of the next */
static int
stripes_join(const advfs_t64_t *t, advfs_map_t *map, const advfs_map_t *st,
    uint32_t nst, uint32_t seg)
{
	const advfs_run_t *r;
	uint64_t to;
	uint32_t i, k, m, n, end;
	int rc;

	for (i = 0; i < nst; i++) {
		for (k = 0; k < st[i].nrun; k++) {
			r = &st[i].run[k];
			end = r->page + r->cnt;
			for (m = r->page; m < end; m += n) {
				n = seg - m % seg;
				if (n > end - m)
					n = end - m;
				to = (uint64_t)(m / seg) * nst * seg +
				    (uint64_t)i * seg + m % seg;
				if (to + n >= NONE || map->nrun > t->max_pgs) {
					(void)map_fail(map, ADVFS_MAP_RANGE,
					    "is too large");
					goto sort;	/* and keep the rest */
				}
				rc = run_add(map, (uint32_t)to, n,
				    !has_blk(r->blk) ? r->blk : r->blk +
				    (m - r->page) * ADVFS_T64_PG_BLKS, r->vd);
				if (rc != ADVFS_E_OK)
					return rc;
				if (to + n > map->npages)
					map->npages = (uint32_t)to + n;
			}
		}
		if (st[i].err != ADVFS_MAP_OK && map->err == ADVFS_MAP_OK)
			(void)map_fail(map, st[i].err, st[i].why);
	}
sort:
	if (map->nrun > 0)
		qsort(map->run, map->nrun, sizeof(*map->run), run_cmp);
	return ADVFS_E_OK;
}

/*
 * Every record ends with an entry for its end, so a map that lacks its last
 * mcells looks complete.  But the first record has the number of mcells.
 */
static void
map_short(advfs_map_t *map)
{
	if (map->err == ADVFS_MAP_OK)
		(void)map_fail(map, ADVFS_MAP_CHAIN, "has lost a part of its "
		    "map");
}

/*
 * Load the extent map of the file with this primary mcell.  The runs up to an
 * error are kept.  Only fails without memory; see map->err for the rest.
 *
 * The maps of the BMTs are read with this, too.  What it has read of one so
 * far leads to the mcells with the rest.
 * part: these are blocks that a file has lost, see advfs_t64_part(), and a hole
 * tells that it had none there.
 */
static int
map_read(const advfs_t64_t *t, bool rsvd, const advfs_cell_ref_t *prim,
    bool part, advfs_map_t *map)
{
	const advfs_t64_shadow_t *sr;
	const advfs_xtra_xt_t *er;
	const advfs_t64_xtnts_t *xr;
	const advfs_extent_t *x;
	advfs_map_t *st = NULL, *cur = NULL, *p;
	advfs_cell_ref_t c;
	advfs_mcell_t mc;
	struct loop loop = { { 0, 0, 0 }, 0, 0 };
	uint32_t n, len, seg, tag, nst = 0, i;
	uint32_t of;			/* the stripe of what was cut off */
	uint32_t want = 0, have = 0;	/* mcells of the map, or the stripe */
	const bool holes = part;
	bool stripe, broken;
	int rc = ADVFS_E_OK;

	memset(map, 0, sizeof(*map));
	xr = chain_find(t, rsvd, prim, ADVFS_BSR_XTNTS, sizeof(*xr), &len,
	    &mc, &broken);
	if (xr == NULL || ADVFS_R32(xr->blksPerPage) != ADVFS_T64_PG_BLKS ||
	    (ADVFS_R32(xr->type) != ADVFS_BSXMT_APPEND &&
	    ADVFS_R32(xr->type) != ADVFS_BSXMT_STRIPE)) {
		(void)map_fail(map, ADVFS_MAP_NOREC, "has no map");
		return ADVFS_E_OK;
	}
	tag = mc.tag.num;
	stripe = ADVFS_R32(xr->type) == ADVFS_BSXMT_STRIPE;
	of = ADVFS_R32(xr->rsvd[0]);
	part |= !rsvd && advfs_t64_part(&mc);
	seg = ADVFS_R32(xr->segmentSize);
	if (stripe && (seg == 0 || seg > UINT32_MAX / ADVFS_MAX_VDI)) {
		(void)map_fail(map, ADVFS_MAP_NOREC, "has a damaged map");
		return ADVFS_E_OK;
	}
	/* In version 3 only the reserved files have extents here */
	if (!stripe && (rsvd || t->version >= ADVFS_T64_RBMT_VERSION)) {
		cur = map;
		n = ADVFS_R16(xr->firstXtnt.xCnt);
		/* That of the file for the boot blocks has room for more */
		if (n > (len - offsetof(advfs_t64_xtnts_t, firstXtnt.bsXA)) /
		    sizeof(*x))
			rc = map_fail(map, ADVFS_MAP_ORDER,
			    "has a damaged map");
		else
			rc = extents_add(t, map, prim->vd, xr->firstXtnt.bsXA,
			    n, part, holes);
		want = rsvd || part ? 0 : ADVFS_R16(xr->firstXtnt.mcellCnt);
		have = 1;
	}
	c.vd = ADVFS_R32(xr->chainVdIndex);
	c.page = xr->chainMCId.page;
	c.cell = xr->chainMCId.cell;
	while (rc == ADVFS_E_OK && c.vd != 0) {
		if (in_loop(&loop, &c) || cell_read(t, rsvd, &c, &mc) !=
		    ADVFS_E_OK || mc.tag.num != tag) {
			rc = map_fail(map, ADVFS_MAP_CHAIN,
			    "has lost a part of its map");
			break;
		}
		sr = advfs_rec_find(&mc, ADVFS_T64_SHADOW_XTNTS,
		    offsetof(advfs_t64_shadow_t, bsXA), &len);
		if (sr != NULL && (stripe || cur == NULL)) {
			x = sr->bsXA;
			n = ADVFS_R16(sr->xCnt);
			len -= (uint32_t)offsetof(advfs_t64_shadow_t, bsXA);
			if (cur != NULL && have < want)
				map_short(cur);
			want = ADVFS_R16(sr->mcellCnt);
			have = 1;
			cur = map;
			if (stripe) {
				if (nst == ADVFS_MAX_VDI) {
					rc = map_fail(map, ADVFS_MAP_IO,
					    "has too many stripes");
					break;
				}
				p = realloc(st, (nst + 1U) * sizeof(*st));
				if (p == NULL) {
					rc = ADVFS_E_NOMEM;
					break;
				}
				st = p;
				cur = &st[nst++];
				memset(cur, 0, sizeof(*cur));
			}
		} else {
			er = advfs_rec_find(&mc, ADVFS_BSR_XTRA_XTNTS,
			    offsetof(advfs_xtra_xt_t, bsXA), &len);
			if (part && cur == NULL)
				cur = map;
			if (er == NULL || cur == NULL) {
				rc = map_fail(map, ADVFS_MAP_CHAIN,
				    "has lost a part of its map");
				break;
			}
			have++;
			x = er->bsXA;
			n = ADVFS_R16(er->xCnt);
			len -= (uint32_t)offsetof(advfs_xtra_xt_t, bsXA);
		}
		if (n > len / sizeof(*x))
			rc = map_fail(cur, ADVFS_MAP_ORDER,
			    "has a damaged map");
		else if (cur->err == ADVFS_MAP_OK)
			rc = extents_add(t, cur, c.vd, x, n, part, holes);
		/* The other stripes can still be right */
		if (rc == ADVFS_E_CORRUPT && stripe)
			rc = ADVFS_E_OK;
		(void)cell_next(&mc, &c);
	}
	if (rc == ADVFS_E_OK && cur != NULL && have < want)
		map_short(cur);
	/* The last one leads nowhere, and not to an mcell on no volume.  No
	 * number tells if a stripe is missing, but only what was cut off can
	 * be a single one.  Without a clone it does not say which one. */
	if (rc == ADVFS_E_OK && (c.page != 0 || c.cell != 0 ||
	    (stripe && !part && of == 0 && nst == 1U)))
		map_short(map);
	if (stripe) {
		map->nstripe = nst;
		map->seg = seg;
	}
	if (stripe && map->err == ADVFS_MAP_OK && rc == ADVFS_E_OK)
		rc = stripes_join(t, map, st, nst, seg);
	else if (stripe && map->err != ADVFS_MAP_OK)
		/* The place of a page depends on the number of stripes */
		map->why = "has lost a part of its map, and as a striped file "
		    "all of its data";
	/* Tru64 has no other number, and the pages are in their order by it */
	if (stripe && rc == ADVFS_E_OK && map->err == ADVFS_MAP_OK &&
	    seg != ADVFS_T64_STRIPE_PGS)
		(void)map_fail(map, ADVFS_MAP_ORDER, "has another number of "
		    "pages in a row on its stripes than Tru64 uses");
	for (i = 0; i < nst; i++)
		advfs_map_free(&st[i]);
	free(st);
	return rc == ADVFS_E_NOMEM ? rc : ADVFS_E_OK;
}

static int
map_load(const advfs_t64_t *t, bool rsvd, const advfs_cell_ref_t *prim,
    advfs_map_t *map)
{
	return map_read(t, rsvd, prim, false, map);
}

/* Take over the runs of the original with pages from..to-1 */
static int
fill(advfs_map_t *map, const advfs_map_t *orig, uint32_t *k, uint32_t from,
    uint32_t to)
{
	const advfs_run_t *r;
	uint32_t a, b;
	int rc;

	for (; *k < orig->nrun && orig->run[*k].page < to; (*k)++) {
		r = &orig->run[*k];
		a = r->page > from ? r->page : from;
		b = r->page + r->cnt < to ? r->page + r->cnt : to;
		if (a < b && has_blk(r->blk)) {
			rc = run_add(map, a, b - a, r->blk + (a - r->page) *
			    ADVFS_T64_PG_BLKS, r->vd);
			if (rc != ADVFS_E_OK)
				return rc;
		}
		if (r->page + r->cnt > to)
			break;		/* it can go on behind this gap */
	}
	return ADVFS_E_OK;
}

/*
 * Give a clone what it does not have itself.  Without an original only drop
 * its permanent holes, which are then as good as others.
 */
static int
map_merge(advfs_map_t *map, const advfs_map_t *orig, uint32_t maxpgs)
{
	advfs_map_t new;
	const advfs_run_t *r;
	uint32_t i, k = 0, at = 0;
	int rc = ADVFS_E_OK;

	memset(&new, 0, sizeof(new));
	for (i = 0; i <= map->nrun && rc == ADVFS_E_OK; i++) {
		r = i < map->nrun ? &map->run[i] : NULL;
		if (orig != NULL && at < maxpgs)
			rc = fill(&new, orig, &k, at, r != NULL &&
			    r->page < maxpgs ? r->page : maxpgs);
		if (r == NULL || rc != ADVFS_E_OK)
			break;
		if (has_blk(r->blk))
			rc = run_add(&new, r->page, r->cnt, r->blk, r->vd);
		at = r->page + r->cnt;
	}
	new.npages = map->npages;
	if (orig != NULL) {
		k = orig->npages < maxpgs ? orig->npages : maxpgs;
		if (k > new.npages)
			new.npages = k;
	}
	if (rc == ADVFS_E_OK) {
		new.err = map->err;
		new.why = map->why;
		if (orig != NULL && new.err == ADVFS_MAP_OK) {
			new.err = orig->err;
			new.why = orig->why;
		}
	}
	advfs_map_free(map);
	*map = new;
	return rc;
}

/* ------------------------------------------------------------------ */
/* Files without the tag directory                                    */
/* ------------------------------------------------------------------ */

static int
home_cmp(const void *a, const void *b)
{
	const advfs_t64_home_t *x = a, *y = b;

	if (x->set != y->set)
		return x->set < y->set ? -1 : 1;
	if (x->num != y->num)
		return x->num < y->num ? -1 : 1;
	return x->seq < y->seq ? -1 : x->seq > y->seq;
}

/* Whether this is the first mcell of a file or a tag directory */
static bool
is_prim(const advfs_mcell_t *mc)
{
	uint32_t num = ADVFS_R32(mc->tag.num);

	return num != 0 && (int32_t)num > 0 && mc->bfSetTag.num != 0 &&
	    advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(advfs_t64_xtnts_t),
	    NULL) != NULL &&
	    advfs_rec_find(mc, ADVFS_BSR_ATTR, sizeof(advfs_t64_attr_t),
	    NULL) != NULL;
}

static bool
is_dead(const advfs_mcell_t *mc)
{
	const advfs_t64_attr_t *at = advfs_rec_find(mc, ADVFS_BSR_ATTR,
	    sizeof(*at), NULL);

	return at != NULL && (ADVFS_R32(at->state) < ADVFS_T64_BSRA_VALID ||
	    advfs_t64_part(mc));
}

/* The array, with room for one more.  NULL: no memory, which is noted. */
static void *
grow(advfs_t64_t *t, void *array, uint32_t n, uint32_t *alloc, size_t size)
{
	const uint32_t want = *alloc ? *alloc * 2U : 256U;
	void *new;

	if (n < *alloc)
		return array;
	new = realloc(array, want * size);
	if (new == NULL)
		t->nomem = true;
	else
		*alloc = want;
	return new;
}

/* Remember the files of a page of the BMT of volume vd */
static bool
homes_page(advfs_t64_t *t, const advfs_bmt_page_t *pg, uint32_t vd,
    uint32_t page)
{
	const advfs_mcell_t *mc;
	advfs_t64_home_t h;
	uint32_t n;
	void *new;

	for (n = 0; n < ADVFS_BSPG_CELLS; n++) {
		mc = &pg->bsMCA[n];
		if (!is_prim(mc))
			continue;
		h.set = ADVFS_R32(mc->bfSetTag.num);
		h.num = ADVFS_R32(mc->tag.num);
		h.seq = ADVFS_R32(mc->tag.seq);
		h.cell.vd = vd;
		h.cell.page = page;
		h.cell.cell = n;
		if (!is_dead(mc)) {
			new = grow(t, t->home, t->nhome, &t->home_alloc,
			    sizeof(*t->home));
			if (new == NULL)
				return false;
			t->home = new;
			t->home[t->nhome++] = h;
		} else {
			new = grow(t, t->cut, t->ncut, &t->cut_alloc,
			    sizeof(*t->cut));
			if (new == NULL)
				return false;
			t->cut = new;
			memset(&t->cut[t->ncut], 0, sizeof(*t->cut));
			t->cut[t->ncut++].home = h;
		}
	}
	return true;
}

/* Look at all mcells, once.  A file that is being deleted does not count. */
static void
homes_load(advfs_t64_t *t)
{
	const advfs_map_t *map;
	advfs_bmt_page_t pg;
	uint32_t i, r, k, page;
	bool ok = true;

	if (t->have_homes)
		return;
	t->have_homes = true;
	for (i = 0; i < t->dom->nvol && ok; i++) {
		map = &t->dom->vol[i].rsv[ADVFS_RSV_BMT];
		t->short_homes |= map->err != ADVFS_MAP_OK;
		for (r = 0; r < map->nrun && ok; r++) {
			for (k = 0; k < map->run[r].cnt && ok; k++) {
				page = map->run[r].page + k;
				if (page_read(t, map, page, &pg) != ADVFS_E_OK)
					t->short_homes = true;
				else
					ok = homes_page(t, &pg,
					    t->dom->vol[i].vd, page);
			}
		}
	}
	if (t->nhome > 0)
		qsort(t->home, t->nhome, sizeof(*t->home), home_cmp);
}

/* The last of the primary mcells of a file, or NULL */
static const advfs_t64_home_t *
home_find(advfs_t64_t *t, uint32_t set, uint32_t num)
{
	const advfs_t64_home_t key = { set, num, UINT32_MAX, { 0, 0, 0 } };
	uint32_t lo = 0, hi, mid;

	homes_load(t);
	hi = t->nhome;
	while (lo < hi) {
		mid = lo + (hi - lo) / 2U;
		if (home_cmp(&t->home[mid], &key) <= 0)
			lo = mid + 1U;
		else
			hi = mid;
	}
	if (lo == 0 || t->home[lo - 1U].set != set ||
	    t->home[lo - 1U].num != num)
		return NULL;
	return &t->home[lo - 1U];
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

/* The slot of a tag.  ADVFS_E_NOENT: there is none. */
static int
tag_slot(const advfs_t64_t *t, const advfs_map_t *dir, uint32_t pages,
    uint32_t num, advfs_tag_record_t *rec)
{
	advfs_tdir_pg_t td;
	int rc;

	if (num == 0 || num / ADVFS_TD_TAGS_PG >= pages)
		return ADVFS_E_NOENT;
	rc = page_read(t, dir, num / ADVFS_TD_TAGS_PG, &td);
	if (rc == ADVFS_E_OK)
		*rec = td.tMapA[num % ADVFS_TD_TAGS_PG];
	return rc;
}

/* The primary mcell of a tag in use */
static int
tag_find(const advfs_t64_t *t, const advfs_map_t *dir, uint32_t pages,
    uint32_t num, advfs_tag_t *tag, advfs_cell_ref_t *c)
{
	advfs_tag_record_t rec;
	int rc = tag_slot(t, dir, pages, num, &rec);

	if (rc != ADVFS_E_OK)
		return rc;
	tag->num = num;
	tag->seq = ADVFS_R16(rec.u.inuse.seqNo);
	if (!(tag->seq & ADVFS_TD_IN_USE))
		return ADVFS_E_NOENT;
	c->vd = ADVFS_R16(rec.u.inuse.vdIndex);
	c->page = rec.u.inuse.bfMCId.page;
	c->cell = rec.u.inuse.bfMCId.cell;
	return ADVFS_E_OK;
}

/*
 * How many pages of a tag directory can be in use.  The place of tag 0, which
 * does not exist, has the number of the first page that was never written.
 * *lost: that is damaged, so some of the pages can have anything.
 */
static uint32_t
tag_limit(const advfs_t64_t *t, const advfs_map_t *dir, bool *lost)
{
	uint32_t uninit = 0, npages = dir->npages;
	advfs_tdir_pg_t td;

	if (npages > UINT32_MAX / ADVFS_TD_TAGS_PG - 1U)
		npages = UINT32_MAX / ADVFS_TD_TAGS_PG - 1U;
	if (npages > dir->nblks)
		npages = dir->nblks;
	if (page_read(t, dir, 0, &td) == ADVFS_E_OK)
		uninit = ADVFS_R32(td.tMapA[0].u.anchor.unInitPg);
	*lost = uninit == 0 || uninit > npages;
	return *lost ? npages : uninit;
}

/* How many are in use.  This can read all of them, so not for each tag. */
static uint32_t
tag_pages(const advfs_t64_t *t, const advfs_map_t *dir)
{
	advfs_tdir_pg_t td;
	bool lost;
	uint32_t i = tag_limit(t, dir, &lost);

	/* The pages have their numbers */
	for (; lost && i > 0; i--) {
		if (page_read(t, dir, i - 1U, &td) == ADVFS_E_OK &&
		    ADVFS_R32(td.tpPgHdr.currPage) == i - 1U)
			break;
	}
	return i;
}

/* These fields are nanoseconds, unlike what their names say */
static int32_t
nsec_of(int32_t field)
{
	const uint32_t nsec = ADVFS_R32((uint32_t)field);

	return nsec < 1000000000U ? (int32_t)nsec : 0;
}

static void
attr_decode(const advfs_t64_t *t, const advfs_t64_stat_t *st, advfs_attr_t *a)
{
	memset(a, 0, sizeof(*a));
	a->mode = ADVFS_R32(st->mode);
	a->uid = ADVFS_R32(st->uid);
	a->gid = ADVFS_R32(st->gid);
	a->rdev = ADVFS_R32(st->rdev);
	a->nlink = ADVFS_R32(st->nlink);
	if (t->version < ADVFS_T64_RBMT_VERSION)
		a->nlink &= 0xffffU;
	a->flags = ADVFS_R32(st->flags);
	a->size = (int64_t)ADVFS_R64((uint64_t)st->size);
	a->atime = (int32_t)ADVFS_R32((uint32_t)st->atime);
	a->mtime = (int32_t)ADVFS_R32((uint32_t)st->mtime);
	a->ctime = (int32_t)ADVFS_R32((uint32_t)st->ctime);
	a->atime_ns = nsec_of(st->uatime);
	a->mtime_ns = nsec_of(st->umtime);
	a->ctime_ns = nsec_of(st->uctime);
	/* One without links was deleted while it was in use.  Then our module
	 * clears the directory, too: see advfs_attr_deleted(). */
	if (a->nlink != 0) {
		a->dir.num = ADVFS_R32(st->dir_tag.num);
		a->dir.seq = ADVFS_R32(st->dir_tag.seq);
	}
}

static int file_find(advfs_t64_set_t *s, uint32_t num, advfs_tag_t *tag,
    advfs_cell_ref_t *c, advfs_mcell_t *mc);

static advfs_t64_set_t *set_find(const advfs_t64_t *t, uint32_t tag);

/* The first of the cuts of a file, or the place where it would be */
static uint32_t
cut_first(const advfs_t64_t *t, uint32_t set, uint32_t num)
{
	const advfs_t64_home_t key = { set, num, 0, { 0, 0, 0 } };
	uint32_t lo = 0, hi = t->ncut, mid;

	while (lo < hi) {
		mid = lo + (hi - lo) / 2U;
		if (home_cmp(&t->cut[mid], &key) < 0)
			lo = mid + 1U;
		else
			hi = mid;
	}
	return lo;
}

static bool
cut_is(const advfs_t64_t *t, uint32_t i, uint32_t set, uint32_t num)
{
	return i < t->ncut && t->cut[i].home.set == set &&
	    t->cut[i].home.num == num;
}

static int tag_find(const advfs_t64_t *t, const advfs_map_t *dir,
    uint32_t pages, uint32_t num, advfs_tag_t *tag, advfs_cell_ref_t *c);

/* Whether the tag of h leads to another mcell than h, which has the same tag */
static bool
tag_elsewhere(const advfs_t64_t *t, const advfs_t64_set_t *s,
    const advfs_t64_home_t *h)
{
	advfs_cell_ref_t c;
	advfs_mcell_t mc;
	advfs_tag_t tag;

	return tag_find(t, &s->tagdir, s->src.td_pages, h->num, &tag, &c) ==
	    ADVFS_E_OK && (c.vd != h->cell.vd || c.page != h->cell.page ||
	    c.cell != h->cell.cell) && cell_read(t, false, &c, &mc) ==
	    ADVFS_E_OK && is_prim(&mc) &&
	    ADVFS_R32(mc.bfSetTag.num) == h->set &&
	    ADVFS_R32(mc.tag.num) == h->num &&
	    ADVFS_R32(mc.tag.seq) == h->seq && tag.seq == h->seq;
}

/*
 * What a truncate leaves can look like a file.  Tru64 only sets the state and
 * the number of the clone in the new attributes, and all others can be from a
 * file that had the mcell before.  But the tag leads to another one.
 */
static void
cuts_homes(advfs_t64_t *t)
{
	const advfs_t64_home_t *h;
	const advfs_t64_set_t *s = NULL;
	advfs_t64_cut_t *new;
	uint32_t i;

	for (i = 0; i < t->nhome; i++) {
		h = &t->home[i];
		if (s == NULL || s->tag != h->set)
			s = set_find(t, h->set);
		if (s == NULL || !s->clone || !tag_elsewhere(t, s, h))
			continue;
		new = grow(t, t->cut, t->ncut, &t->cut_alloc, sizeof(*new));
		if (new == NULL)
			return;
		t->cut = new;
		memset(&new[t->ncut], 0, sizeof(*new));
		new[t->ncut++].home = *h;
	}
}

/* Mark the cuts that are in the list of deleted files of a volume.  False: it
 * is damaged, or has what was cut off and belongs to an unknown file. */
static bool
cuts_list(advfs_t64_t *t, uint32_t vd)
{
	advfs_cell_ref_t c = { vd,
	    t->version >= ADVFS_T64_RBMT_VERSION ? 0 : 1, 0 };
	struct loop loop = { { 0, 0, 0 }, 0, 0 };
	const advfs_t64_xtnts_t *xr;
	const advfs_t64_attr_t *attr;
	const advfs_mcell_id_t *id;
	advfs_cell_ref_t *at;
	advfs_mcell_t mc;
	uint32_t i, set, num;
	bool known, ok = true;

	if (cell_read(t, false, &c, &mc) != ADVFS_E_OK)
		return false;
	id = advfs_rec_find(&mc, ADVFS_T64_DEL_LIST, 2U * sizeof(*id), NULL);
	if (id == NULL)
		return false;
	while (id->page != 0 || id->cell != 0) {
		c.page = id->page;
		c.cell = id->cell;
		if (in_loop(&loop, &c) ||
		    cell_read(t, false, &c, &mc) != ADVFS_E_OK ||
		    !is_prim(&mc))
			return false;
		known = false;
		set = ADVFS_R32(mc.bfSetTag.num);
		num = ADVFS_R32(mc.tag.num);
		for (i = cut_first(t, set, num); cut_is(t, i, set, num); i++) {
			at = &t->cut[i].home.cell;
			if (at->vd == c.vd && at->page == c.page &&
			    at->cell == c.cell)
				t->cut[i].listed = known = true;
		}
		attr = advfs_rec_find(&mc, ADVFS_BSR_ATTR, sizeof(*attr),
		    NULL);
		if (attr == NULL || (!known && attr->cloneId != 0 &&
		    ADVFS_R32(attr->state) == ADVFS_T64_BSRA_VALID))
			ok = false;	/* but the others can be found */
		xr = advfs_rec_find(&mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
		if (xr == NULL)
			return false;
		id = (const void *)&xr->delLink[0];
	}
	return ok;
}

/*
 * Find what belongs to files of clones, once.  The mcells are looked at, and
 * not only the list: if that is damaged, they still tell whose blocks they
 * have.
 */
static void
cuts_load(advfs_t64_t *t)
{
	const advfs_t64_attr_t *at;
	const advfs_t64_xtnts_t *xr;
	const advfs_t64_set_t *s;
	const advfs_t64_home_t *h;
	advfs_t64_cut_t *cut;
	advfs_mcell_t mc;
	uint32_t i, n = 0;
	bool valid;

	if (t->have_cuts)
		return;
	t->have_cuts = true;
	homes_load(t);
	t->cuts_unsure = t->short_homes || t->missing_vol;
	cuts_homes(t);
	for (i = 0; i < t->ncut; i++) {
		cut = &t->cut[i];
		at = NULL;
		if (cell_read(t, false, &cut->home.cell, &mc) == ADVFS_E_OK)
			at = advfs_rec_find(&mc, ADVFS_BSR_ATTR, sizeof(*at),
			    NULL);
		if (at == NULL) {
			t->cuts_unsure = true;
			continue;
		}
		valid = ADVFS_R32(at->state) == ADVFS_T64_BSRA_VALID;
		s = set_find(t, cut->home.set);
		if (s == NULL || !s->clone) {
			/* That of a clone has lost its tag.  Others that are
			 * being deleted do not matter. */
			t->cuts_unsure |= valid && at->cloneId != 0;
			continue;
		}
		xr = advfs_rec_find(&mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
		/* A file that moves to another place leaves a part, too, but
		 * without the number of a clone.  A striped file has one part
		 * for each stripe. */
		cut->good = valid && at->cloneId != 0 && xr != NULL;
		if (xr != NULL && ADVFS_R32(xr->type) == ADVFS_BSXMT_STRIPE)
			cut->stripe = ADVFS_R32(xr->rsvd[0]);
		h = home_find(t, cut->home.set, cut->home.num);
		if (h == NULL || h->seq != cut->home.seq)
			t->cuts_unsure = true;
		t->cut[n++] = *cut;
	}
	t->ncut = n;
	/* Its first member is what is compared */
	if (n > 0)
		qsort(t->cut, n, sizeof(*t->cut), home_cmp);
	for (i = 0; i < t->dom->nvol; i++) {
		if (!cuts_list(t, t->dom->vol[i].vd))
			t->cuts_unsure = true;
	}
}

/* The first page from at on, in front of end, that neither of the maps has.  A
 * permanent hole counts as one.  end: there is none. */
static uint32_t
first_gap(const advfs_map_t *a, const advfs_map_t *b, uint32_t at, uint32_t end)
{
	const advfs_run_t *r;

	while (at < end) {
		r = advfs_map_run(a, at);
		if (r == NULL)
			r = advfs_map_run(b, at);
		if (r == NULL)
			return at;
		at = r->page + r->cnt;
	}
	return end;
}

/* Whether cut has a block for a page of from..to-1 that neither of the others
 * has */
static bool
needed(const advfs_map_t *cut, const advfs_map_t *a, const advfs_map_t *b,
    uint32_t from, uint32_t to)
{
	const advfs_run_t *r;
	uint32_t i, at, end;

	for (i = 0; i < cut->nrun; i++) {
		r = &cut->run[i];
		at = r->page > from ? r->page : from;
		end = r->page + r->cnt < to ? r->page + r->cnt : to;
		if (has_blk(r->blk) && at < end && first_gap(a, b, at, end) <
		    end)
			return true;
	}
	return false;
}

/* Whether both parts have one of the pages in front of to that map lacks */
static bool
in_both(const advfs_map_t *x, const advfs_map_t *y, const advfs_map_t *map,
    uint32_t to)
{
	const advfs_run_t *a, *b;
	uint32_t i = 0, k = 0, at, end, ea, eb;

	while (i < x->nrun && k < y->nrun) {
		a = &x->run[i];
		b = &y->run[k];
		ea = a->page + a->cnt;
		eb = b->page + b->cnt;
		at = a->page > b->page ? a->page : b->page;
		end = ea < eb ? ea : eb;
		if (end > to)
			end = to;
		if (at < end && first_gap(map, map, at, end) < end)
			return true;
		if (ea < eb)
			i++;
		else
			k++;
	}
	return false;
}

/* The page behind the last one that has a block */
static uint32_t
blks_end(const advfs_map_t *map)
{
	uint32_t i;

	for (i = map->nrun; i > 0; i--) {
		if (has_blk(map->run[i - 1U].blk))
			return map->run[i - 1U].page + map->run[i - 1U].cnt;
	}
	return 0;
}

/*
 * What was cut off from a stripe has the page numbers of that stripe.  Give it
 * those of the file, which the clone must have in the same stripes.  If it does
 * not, the file was striped after the clone had got all of its pages.
 */
static int
cut_place(const advfs_t64_t *t, const advfs_t64_cut_t *cut,
    const advfs_map_t *map, advfs_map_t *part)
{
	advfs_map_t *st, new;
	int rc;

	if (part->seg == 0 && map->nstripe == 0)
		return ADVFS_E_OK;
	memset(&new, 0, sizeof(new));
	if (part->nstripe > 1U || part->seg != map->seg || cut->stripe == 0 ||
	    cut->stripe > map->nstripe) {
		(void)map_fail(&new, ADVFS_MAP_CHAIN, "is of other stripes");
		rc = ADVFS_E_OK;
	} else {
		st = calloc(map->nstripe, sizeof(*st));
		if (st == NULL)
			return ADVFS_E_NOMEM;
		st[cut->stripe - 1U] = *part;
		rc = stripes_join(t, &new, st, map->nstripe, map->seg);
		free(st);
	}
	advfs_map_free(part);
	*part = new;
	return rc;
}

/*
 * Add to the map of the original what it has lost in a truncate that Tru64 did
 * not finish.  The clone gets each page that it lacks (was:
 * xfer_xtnts_to_clone()).  *why: a page can be wrong or missing.
 */
static int
cuts_add(advfs_t64_set_t *s, const advfs_file_t *f, const advfs_map_t *map,
    advfs_map_t *orig, uint32_t maxpgs, const char **why)
{
	advfs_t64_t *t = s->t;
	const advfs_t64_cut_t *cut;
	advfs_map_t part, tmp, had;
	uint32_t i, k, fullpgs = 0;
	bool unsure;
	int rc = ADVFS_E_OK;

	/* The last page can be a frag */
	if (f->has_attr && f->attr.size > 0 &&
	    f->attr.size / ADVFS_PGSZ < NONE)
		fullpgs = (uint32_t)(f->attr.size / ADVFS_PGSZ);

	memset(&had, 0, sizeof(had));
	cuts_load(t);
	unsure = t->cuts_unsure;
	for (i = cut_first(t, s->tag, f->tag.num); rc == ADVFS_E_OK &&
	    cut_is(t, i, s->tag, f->tag.num); i++) {
		cut = &t->cut[i];
		if (cut->home.seq != f->tag.seq)
			continue;
		rc = map_read(t, false, &cut->home.cell, true, &part);
		if (rc == ADVFS_E_OK)
			rc = cut_place(t, cut, map, &part);
		if (rc != ADVFS_E_OK) {
			advfs_map_free(&part);
			break;
		}
		if (*why == NULL && needed(&part, map, map, maxpgs, fullpgs))
			*why = "is that of a clone, and can lack pages: it is "
			    "longer than what it can have from the original";
		/* A damaged number of a stripe leads to other pages */
		unsure |= cut->stripe != 0 && blks_end(&part) > maxpgs;
		/* A file can have more than one, but not for the same page */
		if (cut->good && cut->listed && part.nrun > 0 &&
		    !in_both(&part, &had, map, maxpgs)) {
			for (k = 0; k < part.nrun && rc == ADVFS_E_OK; k++)
				rc = run_add(&had, part.run[k].page,
				    part.run[k].cnt, part.run[k].blk,
				    part.run[k].vd);
			if (had.nrun > 0)
				qsort(had.run, had.nrun, sizeof(*had.run),
				    run_cmp);
			/* The original can only have got new pages there if the
			 * domain was not mounted again after the truncate */
			if (*why == NULL && in_both(&part, orig, map, maxpgs))
				*why = "is that of a clone, and the original "
				    "has other pages for some that it can have "
				    "lost in a truncate: they can be wrong";
			if (rc == ADVFS_E_OK)
				rc = map_merge(&part, orig, maxpgs);
			tmp = *orig;
			*orig = part;
			part = tmp;
		} else if (needed(&part, map, cut->good ? map : orig, 0,
		    maxpgs)) {
			*why = "is that of a clone, and some of its pages are "
			    "from a truncate of the original that was not "
			    "finished: they can be wrong";
			if (cut->good)
				rc = map_merge(orig, &part, maxpgs);
		} else if (part.err != ADVFS_MAP_OK && first_gap(map, orig, 0,
		    maxpgs) < maxpgs) {
			*why = "is that of a clone, and lacks pages from a "
			    "truncate of the original that was not finished";
		}
		advfs_map_free(&part);
	}
	advfs_map_free(&had);
	if (*why == NULL && unsure && first_gap(map, orig, 0, maxpgs) <
	    maxpgs)
		*why = "is that of a clone, and can lack pages: what a "
		    "truncate of the original has left is not known";
	return rc;
}

/* The pages that a clone does not have are those of the original, or were until
 * that got shorter */
static int
clone_map(advfs_t64_set_t *s, const advfs_file_t *f,
    const advfs_t64_attr_t *at, advfs_map_t *map)
{
	const uint32_t maxpgs = ADVFS_R32(at->maxClonePgs);
	const char *why = NULL;
	advfs_map_t orig;
	advfs_cell_ref_t c;
	advfs_mcell_t mc;
	advfs_tag_t tag;
	int rc;

	memset(&orig, 0, sizeof(orig));
	if (s->orig != NULL)
		rc = file_find(s->orig, f->tag.num, &tag, &c, &mc);
	else
		rc = ADVFS_E_CORRUPT;
	/* If the original file is gone, the clone has all of it.  Only a tag
	 * directory without damage can tell. */
	if ((rc == ADVFS_E_NOENT && s->orig->cell.vd != 0 &&
	    s->orig->tagdir.err == ADVFS_MAP_OK) || (rc == ADVFS_E_OK &&
	    tag.seq != f->tag.seq))
		rc = ADVFS_E_OK;
	else if (rc == ADVFS_E_OK)
		rc = map_load(s->t, false, &c, &orig);
	else {
		why = "is that of a clone, and the file it was made from is "
		    "lost";
		rc = ADVFS_E_OK;
	}
	/* It gets pages from the original only if it can have had them */
	if (blks_end(map) > maxpgs)
		why = "is that of a clone, and says that it had less pages "
		    "than it has";
	if (rc == ADVFS_E_OK)
		rc = cuts_add(s, f, map, &orig, maxpgs, &why);
	if (rc == ADVFS_E_OK)
		rc = map_merge(map, &orig, maxpgs);
	advfs_map_free(&orig);
	if (ADVFS_R16(at->outOfSyncClone) != 0)
		why = "is that of a clone that had no room to save all pages";
	if (rc == ADVFS_E_OK && why != NULL && map->err == ADVFS_MAP_OK)
		(void)map_fail(map, ADVFS_MAP_CHAIN, why);
	return rc;
}

/* The page of a file that is a frag, as a run on volume 0 */
static int
frag_add(advfs_map_t *map, const advfs_t64_stat_t *st)
{
	const uint32_t page = ADVFS_R32(st->fragPage);
	const uint32_t kb = ADVFS_R32(st->fragType);
	uint32_t i;
	int rc;

	if (kb == 0)
		return ADVFS_E_OK;
	if (kb > ADVFS_T64_FRAG_MAX || page >= PERM - 1U ||
	    !has_blk(ADVFS_R32(st->fragSlot))) {
		if (map->err == ADVFS_MAP_OK)
			(void)map_fail(map, ADVFS_MAP_RANGE,
			    "has a damaged last page");
		return ADVFS_E_OK;
	}
	if (advfs_map_run(map, page) != NULL)
		return ADVFS_E_OK;
	rc = run_add(map, page, 1, ADVFS_R32(st->fragSlot), 0);
	if (rc != ADVFS_E_OK)
		return rc;
	map->run[map->nrun - 1U].idx = kb;
	for (i = map->nrun - 1U; i > 0 && map->run[i - 1U].page > page; i--) {
		const advfs_run_t r = map->run[i];

		map->run[i] = map->run[i - 1U];
		map->run[i - 1U] = r;
	}
	if (page >= map->npages)
		map->npages = page + 1U;
	return ADVFS_E_OK;
}

/* Whether an mcell can be the primary one of a file of the set */
static bool
is_file(const advfs_t64_set_t *s, const advfs_mcell_t *mc)
{
	const uint32_t set = ADVFS_R32(mc->bfSetTag.num);

	/* A clone has the mcells of the original as long as that does not
	 * change */
	return is_prim(mc) && (set == s->tag || (s->orig_tag != 0 &&
	    set == s->orig_tag));
}

/* Read the file with the primary mcell f->cell, which is f->mc.  With own, also
 * one that is no file for the user, and without its frag. */
static int
file_load(advfs_t64_set_t *s, advfs_file_t *f, bool own)
{
	advfs_t64_t *t = s->t;
	const advfs_t64_attr_t *at;
	const advfs_t64_stat_t *sr;
	advfs_t64_stat_t st;
	advfs_cell_ref_t c;
	advfs_mcell_t mc;
	advfs_tag_t tag;
	bool broken, mine, lacks, other;
	int rc;

	at = advfs_rec_find(&f->mc, ADVFS_BSR_ATTR, sizeof(*at), NULL);
	if (at == NULL)
		return ADVFS_E_CORRUPT;
	/* A clone can still need a file that is being deleted */
	if (!own && ((is_dead(&f->mc) && s->orig_tag == 0) ||
	    f->tag.num == s->frag_tag))
		return ADVFS_E_NOENT;
	if (!own && chain_find(t, false, &f->cell, ADVFS_T64_INDEX_FILE, 0,
	    NULL, &mc, &broken) != NULL)
		return ADVFS_E_NOENT;

	sr = chain_find(t, false, &f->cell, ADVFS_BMTR_FS_STAT, sizeof(*sr),
	    NULL, &mc, &broken);
	f->has_attr = sr != NULL;
	if (sr != NULL) {
		st = *sr;
		attr_decode(t, &st, &f->attr);
	}
	rc = map_load(t, false, &f->cell, &f->map);
	mine = ADVFS_R32(f->mc.bfSetTag.num) == s->tag;
	if (rc == ADVFS_E_OK && mine && at->cloneId != 0 &&
	    !advfs_t64_part(&f->mc)) {
		rc = clone_map(s, f, at, &f->map);
	} else if (rc == ADVFS_E_OK) {
		lacks = mine && s->clone && !advfs_t64_part(&f->mc) &&
		    first_gap(&f->map, &f->map, 0,
		    ADVFS_R32(at->maxClonePgs)) < ADVFS_R32(at->maxClonePgs);
		rc = map_merge(&f->map, NULL, 0);
		if (rc == ADVFS_E_OK && lacks && f->map.err == ADVFS_MAP_OK)
			(void)map_fail(&f->map, ADVFS_MAP_CHAIN, "lacks pages, "
			    "and does not say that it is that of a clone");
	}
	if (rc == ADVFS_E_OK && s->clone && !mine) {
		/* Before a truncate the clone gets an mcell of its own.  If its
		 * tag leads to another one, that was for it. */
		cuts_load(t);
		other = tag_find(t, &s->tagdir, s->src.td_pages, f->tag.num,
		    &tag, &c) == ADVFS_E_OK && (c.vd != f->cell.vd ||
		    c.page != f->cell.page || c.cell != f->cell.cell);
		if ((at->cloneId != 0 || other || cut_is(t, cut_first(t,
		    s->tag, f->tag.num), s->tag, f->tag.num)) &&
		    f->map.err == ADVFS_MAP_OK)
			(void)map_fail(&f->map, ADVFS_MAP_CHAIN, "is that of "
			    "the original, and the one of the clone is lost");
	}
	if (rc == ADVFS_E_OK && f->has_attr && !own)
		rc = frag_add(&f->map, &st);
	/* Version 3 has the number of mcells only in the first one of the map,
	 * and here not even that is found */
	if (rc == ADVFS_E_OK && !own && t->version < ADVFS_T64_RBMT_VERSION &&
	    f->map.err == ADVFS_MAP_OK && f->map.npages == 0 && f->has_attr &&
	    f->attr.size > 0 && ((f->attr.mode & S_IFMT) == S_IFREG ||
	    (f->attr.mode & S_IFMT) == S_IFDIR))
		(void)map_fail(&f->map, ADVFS_MAP_CHAIN, "has a size but no "
		    "blocks: its map is lost, or it is one large hole");
	if (rc != ADVFS_E_OK)
		advfs_map_free(&f->map);
	return rc;
}

/* The primary mcell of a file, by its tag or by looking at all of them.
 * ADVFS_E_NOENT: there is no such file. */
static int
file_find(advfs_t64_set_t *s, uint32_t num, advfs_tag_t *tag,
    advfs_cell_ref_t *c, advfs_mcell_t *mc)
{
	const advfs_t64_home_t *h;
	int rc;

	rc = tag_find(s->t, &s->tagdir, s->src.td_pages, num, tag, c);
	if (rc == ADVFS_E_OK) {
		if (cell_read(s->t, false, c, mc) == ADVFS_E_OK &&
		    is_file(s, mc) && ADVFS_R32(mc->tag.num) == num &&
		    ADVFS_R32(mc->tag.seq) == tag->seq)
			return ADVFS_E_OK;
		rc = ADVFS_E_CORRUPT;
	}
	h = home_find(s->t, s->tag, num);
	if (h == NULL && s->orig_tag != 0)
		h = home_find(s->t, s->orig_tag, num);
	if (h == NULL)
		return rc;
	*c = h->cell;
	tag->num = num;
	tag->seq = h->seq;
	return cell_read(s->t, false, c, mc);
}

static int
t64_open(const advfs_src_t *src, uint32_t num, advfs_file_t *f)
{
	int rc;

	memset(f, 0, sizeof(*f));
	rc = file_find(src->set, num, &f->tag, &f->cell, &f->mc);
	return rc == ADVFS_E_OK ? file_load(src->set, f, false) : rc;
}

static int
t64_open_cell(const advfs_src_t *src, const advfs_cell_ref_t *c,
    advfs_file_t *f)
{
	const advfs_t64_set_t *s = src->set;
	int rc;

	memset(f, 0, sizeof(*f));
	f->cell = *c;
	rc = cell_read(s->t, false, c, &f->mc);
	if (rc != ADVFS_E_OK)
		return rc;
	if (!is_file(s, &f->mc))
		return ADVFS_E_CORRUPT;
	f->tag.num = ADVFS_R32(f->mc.tag.num);
	f->tag.seq = ADVFS_R32(f->mc.tag.seq);
	return file_load(src->set, f, false);
}

/* An mcell of the original is no file of the clone, unless a tag says so */
static bool
t64_own(const advfs_src_t *src, const advfs_file_t *f)
{
	const advfs_t64_set_t *s = src->set;

	return ADVFS_R32(f->mc.bfSetTag.num) == s->tag;
}

static int
t64_read(const advfs_src_t *src, const advfs_run_t *r, uint32_t i, void *buf)
{
	const advfs_t64_set_t *s = src->set;
	uint8_t pg[ADVFS_PGSZ];
	uint32_t page, off, n, done, left = r->idx * 1024U;
	int rc;

	if (r->vd != 0)
		return bytes_read(s->t, r->vd, (r->blk + (uint64_t)i *
		    ADVFS_T64_PG_BLKS) * ADVFS_BS_BLKSIZE, buf, ADVFS_PGSZ);

	/* A frag can go on in the next page of the frag file */
	if (!s->has_frags)
		return ADVFS_E_CORRUPT;
	memset(buf, 0, ADVFS_PGSZ);
	page = r->blk / (ADVFS_PGSZ / 1024U);
	off = r->blk % (ADVFS_PGSZ / 1024U) * 1024U;
	for (done = 0; left > 0; done += n, left -= n, off = 0, page++) {
		n = ADVFS_PGSZ - off < left ? ADVFS_PGSZ - off : left;
		rc = page_read(s->t, &s->frags.map, page, pg);
		if (rc != ADVFS_E_OK)
			return rc;
		memcpy((uint8_t *)buf + done, pg + off, n);
	}
	return ADVFS_E_OK;
}

static int
t64_symlink(const advfs_src_t *src, const advfs_file_t *f, char *target)
{
	const advfs_t64_set_t *s = src->set;
	const advfs_run_t *r;
	const void *rec;
	advfs_mcell_t mc;
	uint32_t len;
	bool broken;

	rec = chain_find(s->t, false, &f->cell, ADVFS_T64_FS_DATA, 1, &len,
	    &mc, &broken);
	if (rec != NULL) {
		memcpy(target, rec, len);
		return ADVFS_E_OK;
	}
	r = advfs_map_run(&f->map, 0);
	if (broken || r == NULL)
		return ADVFS_E_CORRUPT;
	return t64_read(src, r, 0, target);
}

static int
t64_tag(const advfs_src_t *src, uint32_t num, advfs_tag_record_t *rec)
{
	const advfs_t64_set_t *s = src->set;

	return tag_slot(s->t, &s->tagdir, src->td_pages, num, rec);
}

static int
t64_tag_page(const advfs_src_t *src, uint32_t page, advfs_tdir_pg_t *td)
{
	const advfs_t64_set_t *s = src->set;

	return page_read(s->t, &s->tagdir, page, td);
}

static const advfs_map_t *
t64_bmt(const advfs_src_t *src, uint32_t i)
{
	return &src->dom->vol[i].rsv[ADVFS_RSV_BMT];
}

/* The version of the volume that a page is from, if it is not damaged */
static uint32_t
version_of(const advfs_bmt_page_t *pg)
{
	return pg->megaVersion == ADVFS_T64_OLD_VERSION ?
	    ADVFS_T64_OLD_VERSION + 1U : pg->megaVersion;
}

/* Whether this is page number *page of a BMT, or any if that is NULL */
static bool
bmt_page_ok(const advfs_t64_t *t, const advfs_bmt_page_t *pg,
    const uint32_t *page)
{
	uint32_t i;

	if (version_of(pg) != t->version || pg->freeMcellCnt >
	    ADVFS_BSPG_CELLS || pg->nextfreeMCId.cell >= ADVFS_BSPG_CELLS ||
	    (page != NULL && pg->pageId != *page))
		return false;
	for (i = 0; page == NULL && i < ADVFS_BSPG_CELLS; i++) {
		if (pg->bsMCA[i].nextMCId.cell >= ADVFS_BSPG_CELLS ||
		    ADVFS_R16(pg->bsMCA[i].nextVdIndex) > ADVFS_MAX_VDI)
			return false;
	}
	return true;
}

/* Its cells are looked at even if the header is damaged */
static int
t64_bmt_page(const advfs_src_t *src, uint32_t i, uint32_t page)
{
	const advfs_t64_set_t *s = src->set;
	advfs_bmt_page_t pg;
	int rc;

	rc = page_read(s->t, t64_bmt(src, i), page, &pg);
	if (rc != ADVFS_E_OK)
		return ADVFS_E_IO;
	return bmt_page_ok(s->t, &pg, &page) ? ADVFS_E_OK : ADVFS_E_CORRUPT;
}

/* ------------------------------------------------------------------ */
/* Directories                                                        */
/* ------------------------------------------------------------------ */

/*
 * No entry goes over a border of 512 bytes, so behind a damaged one it goes on
 * at the next.
 */
static int
dir_page(uint8_t *buf, uint32_t page,
    int (*fn)(const advfs_dirent_t *de, void *arg), void *arg, uint32_t *nbad)
{
	advfs_dirent_t de;
	uint32_t start, end, off;
	uint16_t size;
	int kind, rc;

	for (start = 0; start < ADVFS_PGSZ; start += ADVFS_DIRBLKSIZ) {
		end = start + ADVFS_DIRBLKSIZ;
		if (end > ADVFS_DIR_USABLE_SZ)
			end = ADVFS_DIR_USABLE_SZ;
		for (off = start; off < end; off += de.size) {
			/* The last entry has the record at the end of the page
			 * in its size */
			memcpy(&size, buf + off + 4, sizeof(size));
			if (ADVFS_R16(size) == ADVFS_PGSZ - off) {
				if (end - off < ADVFS_DIR_ENTRY_MIN)
					break;
				size = ADVFS_W16(end - off);
				memcpy(buf + off + 4, &size, sizeof(size));
			}
			kind = advfs_dirent_decode(buf, off, &de);
			if (kind == -1 || de.size > end - off) {
				(*nbad)++;
				break;
			}
			if (kind == -2)
				(*nbad)++;
			de.page = page;
			rc = kind == 1 ? fn(&de, arg) : 0;
			if (rc != 0)
				return rc;
		}
	}
	return 0;
}

static int
t64_walk(const advfs_src_t *src, const advfs_file_t *dir,
    int (*fn)(const advfs_dirent_t *de, void *arg), void *arg, uint32_t *bad)
{
	const advfs_run_t *r;
	uint32_t i, k, at = 0, end = dir->map.npages;
	uint8_t *buf;
	int rc = 0;

	*bad = 0;
	buf = malloc(ADVFS_PGSZ);	/* fn can call this again */
	if (buf == NULL) {
		*bad = 1;
		return 0;
	}
	/* Pages behind the end can be new ones that were never written */
	if (dir->has_attr && dir->attr.size > 0 &&
	    dir->attr.size / ADVFS_PGSZ < end)
		end = (uint32_t)((dir->attr.size + ADVFS_PGSZ - 1) /
		    ADVFS_PGSZ);
	for (i = 0; i < dir->map.nrun && rc == 0; i++) {
		r = &dir->map.run[i];
		if (r->page >= end)
			break;
		if (r->page != at)
			(*bad)++;	/* there are no holes */
		at = r->page + r->cnt;
		for (k = 0; k < r->cnt && r->page + k < end && rc == 0; k++) {
			if (t64_read(src, r, k, buf) == ADVFS_E_OK)
				rc = dir_page(buf, r->page + k, fn, arg, bad);
			else
				(*bad)++;
		}
	}
	if (rc == 0 && at < end)
		(*bad)++;
	free(buf);
	return rc;
}

/* ------------------------------------------------------------------ */
/* Property lists                                                     */
/* ------------------------------------------------------------------ */

/* Reads the records of one type in the chain of a file, one after the other */
struct pl {
	const advfs_t64_t *t;
	advfs_cell_ref_t c;
	advfs_mcell_t	 mc;
	uint32_t	 tag;
	struct loop	 loop;
	uint32_t	 off;		/* of the next record in mc */
	const char	*why;		/* the chain is damaged */
	const uint8_t	*data;		/* what is left of the entry in mc */
	uint32_t	 left;
	bool		 again;		/* return the last record once more */
	const uint8_t	*rec;
	uint32_t	 type, len;
};

/* The next record, or NULL */
static const uint8_t *
pl_rec(struct pl *p)
{
	advfs_mcell_rec_t h;

	if (p->again) {
		p->again = false;
		return p->rec;
	}
	for (;;) {
		if (p->off + sizeof(h) <= ADVFS_BSC_R_SZ) {
			memcpy(&h, p->mc.bsMR0 + p->off, sizeof(h));
			if (h.type != ADVFS_BSR_NIL) {
				if (h.bCnt < sizeof(h) ||
				    h.bCnt > ADVFS_BSC_R_SZ - p->off) {
					p->why = "a record has a wrong size";
					return NULL;
				}
				p->rec = p->mc.bsMR0 + p->off + sizeof(h);
				p->off += (h.bCnt + 3U) & ~3U;
				p->type = h.type;
				p->len = h.bCnt - (uint32_t)sizeof(h);
				return p->rec;
			}
		}
		if (!cell_next(&p->mc, &p->c))
			return NULL;
		if (in_loop(&p->loop, &p->c) || cell_read(p->t, false, &p->c,
		    &p->mc) != ADVFS_E_OK || p->mc.tag.num != p->tag) {
			p->why = "the chain of mcells is damaged";
			memset(&p->mc, 0, sizeof(p->mc));
			return NULL;
		}
		p->off = 0;
	}
}

/* The next bytes of the entry with this number.  False if they are lost; if
 * there is another entry instead, that comes next. */
static bool
pl_copy(struct pl *p, uint32_t num, void *buf, uint32_t len)
{
	const uint32_t skip = p->t->version >= ADVFS_T64_RBMT_VERSION ?
	    (uint32_t)sizeof(advfs_pl_data_t) : 0;
	uint8_t *to = buf;
	const uint8_t *rec;
	uint32_t n;

	while (len > 0) {
		if (p->left == 0) {
			do {
				rec = pl_rec(p);
			} while (rec != NULL &&
			    p->type != ADVFS_BSR_PROPLIST_DATA &&
			    p->type != ADVFS_BSR_PROPLIST_HEAD);
			if (rec == NULL)
				return false;
			if (p->type == ADVFS_BSR_PROPLIST_HEAD) {
				p->again = true;
				return false;
			}
			if (p->len <= skip || (skip > 0 &&
			    memcmp(rec, &num, sizeof(num)) != 0))
				return false;
			p->data = rec + skip;
			p->left = p->len - skip;
		}
		n = len < p->left ? len : p->left;
		memcpy(to, p->data, n);
		to += n;
		len -= n;
		p->data += n;
		p->left -= n;
	}
	return true;
}

#define PREFIX		ADVFS_T64_PROP
#define PAD8(n)		(((n) + 7U) & ~7U)

/* One entry, whose head record is rec.  Fails only without memory. */
static int
pl_entry(struct pl *p, const uint8_t *rec, advfs_prop_t *e)
{
	const bool v4 = p->t->version >= ADVFS_T64_RBMT_VERSION;
	const uint32_t hsz = v4 ? (uint32_t)sizeof(advfs_pl_head_t) :
	    (uint32_t)sizeof(advfs_t64_pl_head_v3_t);
	char name[PAD8(ADVFS_PL_NAME_MAX + 1U)];
	uint32_t num = 0, nlen, vlen;

	memcpy(&nlen, rec + hsz - 8U, 4);
	memcpy(&vlen, rec + hsz - 4U, 4);
	if (v4)
		memcpy(&num, rec + offsetof(advfs_pl_head_t, pl_num), 4);
	nlen = ADVFS_R32(nlen);
	vlen = ADVFS_R32(vlen);
	p->data = rec + hsz;
	p->left = p->len - hsz;
	if (nlen == 0 || nlen > ADVFS_PL_NAME_MAX + 1U || vlen > 65536U) {
		e->bad = "has a wrong size";
		return ADVFS_E_OK;
	}
	if (!pl_copy(p, num, name, PAD8(nlen))) {
		e->bad = "has lost a part of its name";
		return ADVFS_E_OK;
	}
	name[nlen - 1U] = '\0';
	/* User attributes have no meaning for the system, and programs take
	 * them along.  advfs-vrestore has the same names. */
	nlen = (uint32_t)strlen(name);
	if (nlen == 0 || nlen + sizeof(PREFIX) > sizeof(e->name)) {
		e->bad = "has a name that is not possible here";
		return ADVFS_E_OK;
	}
	memcpy(e->name, PREFIX, sizeof(PREFIX) - 1U);
	memcpy(e->name + sizeof(PREFIX) - 1U, name, nlen + 1U);
	e->namelen = nlen + (uint32_t)sizeof(PREFIX) - 1U;
	e->valuelen = vlen;
	e->value = malloc(vlen + 1U);
	if (e->value == NULL)
		return ADVFS_E_NOMEM;
	if (!pl_copy(p, num, e->value, vlen)) {
		e->bad = "has lost a part of its value";
		/* The next ones can have the same wrong length */
		free(e->value);
		e->value = NULL;
		e->valuelen = 0;
	}
	return ADVFS_E_OK;
}

static int
t64_props(const advfs_src_t *src, const advfs_file_t *f, advfs_props_t *pr)
{
	const advfs_t64_set_t *s = src->set;
	const uint32_t hsz = s->t->version >= ADVFS_T64_RBMT_VERSION ?
	    (uint32_t)sizeof(advfs_pl_head_t) :
	    (uint32_t)sizeof(advfs_t64_pl_head_v3_t);
	const uint8_t *rec;
	advfs_prop_t *e;
	uint64_t flags;
	uint32_t n;
	struct pl p;
	int rc = ADVFS_E_OK;

	memset(pr, 0, sizeof(*pr));
	memset(&p, 0, sizeof(p));
	p.t = s->t;
	p.mc = f->mc;
	p.tag = f->mc.tag.num;
	while (rc == ADVFS_E_OK && (rec = pl_rec(&p)) != NULL) {
		if (p.type != ADVFS_BSR_PROPLIST_HEAD)
			continue;
		if (p.len >= sizeof(flags)) {
			memcpy(&flags, rec, sizeof(flags));
			if (ADVFS_R64(flags) & ADVFS_PL_DELETED)
				continue;
		}
		if (pr->nprop == pr->nprop_alloc) {
			n = pr->nprop_alloc ? pr->nprop_alloc * 2U : 4U;
			e = realloc(pr->prop, n * sizeof(*e));
			if (e == NULL) {
				rc = ADVFS_E_NOMEM;
				break;
			}
			pr->prop = e;
			pr->nprop_alloc = n;
		}
		e = &pr->prop[pr->nprop++];
		memset(e, 0, sizeof(*e));
		if (p.len < hsz)
			e->bad = "is cut off";
		else
			rc = pl_entry(&p, rec, e);
	}
	pr->why = p.why;
	if (rc != ADVFS_E_OK)
		advfs_props_free(pr);
	return rc;
}

/* The files with blocks that others have too.  A clone has what it does not
 * have itself from its original. */
static bool
t64_gaps(const advfs_src_t *src, void (*fn)(void *arg, uint32_t tag), void *arg,
    uint32_t *nerr, uint32_t *nlost)
{
	const advfs_t64_set_t *s = src->set;
	uint32_t i;

	for (i = 0; i < s->t->nshared; i++) {
		if (s->t->shared[i].set == s->tag ||
		    (s->orig_tag != 0 && s->t->shared[i].set == s->orig_tag))
			fn(arg, s->t->shared[i].num);
	}
	*nerr = *nlost = 0;	/* the bitmaps were compared before */
	return true;
}

static const advfs_src_ops_t t64_ops = {
	.open		= t64_open,
	.open_cell	= t64_open_cell,
	.own		= t64_own,
	.read		= t64_read,
	.walk		= t64_walk,
	.props		= t64_props,
	.symlink	= t64_symlink,
	.tag		= t64_tag,
	.tag_page	= t64_tag_page,
	.bmt		= t64_bmt,
	.bmt_page	= t64_bmt_page,
	.gaps		= t64_gaps,
	.first_slot	= true,
};

/* ------------------------------------------------------------------ */
/* Volumes                                                            */
/* ------------------------------------------------------------------ */

/* The number of a volume, 0 if it is lost */
static uint32_t
vol_index(const advfs_bmt_page_t *pg)
{
	uint32_t i, vd, tag;

	/* All of the reserved files tell it in their tags */
	for (i = 0; i < ADVFS_T64_RSVD_TAGS; i++) {
		tag = 0U - ADVFS_R32(pg->bsMCA[i].tag.num);
		vd = tag / ADVFS_T64_RSVD_TAGS;
		if (tag % ADVFS_T64_RSVD_TAGS == i && vd > 0 &&
		    vd <= ADVFS_MAX_VDI)
			return vd;
	}
	vd = ADVFS_R16(pg->bsMCA[0].nextVdIndex);
	return vd <= ADVFS_MAX_VDI ? vd : 0;
}

static int
vols_identify(advfs_t64_t *t)
{
	uint32_t cnt[LAST_VALID_FS_VERSION + 1U] = { 0 }, *idx, i, k, vd;
	advfs_bmt_page_t pg;
	int rc = ADVFS_E_OK;

	idx = calloc(t->dom->nvol, sizeof(*idx));
	if (idx == NULL)
		return ADVFS_E_NOMEM;
	for (i = 0; i < t->dom->nvol; i++) {
		advfs_volume_t *v = &t->dom->vol[i];

		if (v->dev_pgs > PERM / ADVFS_T64_PG_BLKS)
			v->dev_pgs = PERM / ADVFS_T64_PG_BLKS;
		v->pgs = v->dev_pgs;
		t->max_pgs += v->dev_pgs;
		if (advfs_vol_read(v, (uint64_t)MSFS_RESERVED_BLKS *
		    ADVFS_BS_BLKSIZE, &pg, sizeof(pg)) != 0)
			continue;
		if (version_of(&pg) >= FIRST_VALID_FS_VERSION &&
		    version_of(&pg) <= LAST_VALID_FS_VERSION)
			cnt[version_of(&pg)]++;
		t->older |= pg.megaVersion < FIRST_VALID_FS_VERSION;
		idx[i] = vol_index(&pg);
		for (k = 0; k < i && idx[i] != 0; k++) {
			if (idx[k] != idx[i])
				continue;
			fprintf(stderr, "%s and %s are both volume %u\n",
			    t->dom->vol[k].path, v->path, idx[i]);
			rc = ADVFS_E_CORRUPT;
			goto out;
		}
	}
	t->version = cnt[LAST_VALID_FS_VERSION] >= cnt[FIRST_VALID_FS_VERSION]
	    ? LAST_VALID_FS_VERSION : FIRST_VALID_FS_VERSION;
	for (i = 0; i < t->dom->nvol; i++) {
		for (vd = 1; idx[i] == 0; vd++) {
			for (k = 0; k < t->dom->nvol && idx[k] != vd; k++)
				continue;
			if (k < t->dom->nvol)
				continue;
			idx[i] = vd;
			bad(t, "%s: the start of the metadata is damaged; "
			    "taking it for volume %u.", t->dom->vol[i].path,
			    vd);
		}
		t->dom->vol[i].vd = idx[i];
	}
out:
	free(idx);
	return rc;
}

#define SCAN_PGS	128U

/* Version 4 has a table for the reserved files, too */
static bool
is_rbmt(const advfs_t64_t *t, const advfs_bmt_page_t *pg)
{
	uint32_t i;

	for (i = 1; i < ADVFS_BSPG_CELLS && t->version >=
	    ADVFS_T64_RBMT_VERSION; i++) {
		if ((int32_t)ADVFS_R32(pg->bsMCA[i].tag.num) < 0)
			return true;
	}
	return false;
}

/*
 * Find the pages of a BMT by what they look like, for those that are missing
 * in its map.
 */
static int
bmt_scan(advfs_t64_t *t, advfs_volume_t *v)
{
	advfs_map_t *map = &v->rsv[ADVFS_RSV_BMT], new;
	uint32_t *blk, i, k, n, p, at, nfound = 0;
	const advfs_bmt_page_t *pg;
	uint8_t *buf;
	int rc = ADVFS_E_OK;

	memset(&new, 0, sizeof(new));
	blk = calloc(v->dev_pgs, sizeof(*blk));
	buf = malloc((size_t)SCAN_PGS * ADVFS_PGSZ);
	if (blk == NULL || buf == NULL) {
		free(blk);
		free(buf);
		return ADVFS_E_NOMEM;
	}
	for (at = 0; at < v->dev_pgs; at += SCAN_PGS) {
		n = v->dev_pgs - at < SCAN_PGS ? v->dev_pgs - at : SCAN_PGS;
		k = advfs_vol_read(v, (uint64_t)at * ADVFS_PGSZ, buf,
		    (size_t)n * ADVFS_PGSZ) != 0;
		for (i = 0; i < n; i++) {
			/* One bad place does not cost its neighbours */
			if (k != 0 && advfs_vol_read(v, (uint64_t)(at + i) *
			    ADVFS_PGSZ, buf + (size_t)i * ADVFS_PGSZ,
			    ADVFS_PGSZ) != 0)
				continue;
			pg = (const void *)(buf + (size_t)i * ADVFS_PGSZ);
			if (!bmt_page_ok(t, pg, NULL) ||
			    pg->pageId >= v->dev_pgs || blk[pg->pageId] != 0)
				continue;
			if (is_rbmt(t, pg))
				continue;
			blk[pg->pageId] = (at + i) * ADVFS_T64_PG_BLKS;
		}
	}
	for (p = 0; p < v->dev_pgs && rc == ADVFS_E_OK; p++) {
		const advfs_run_t *r = advfs_map_run(map, p);

		if (r != NULL && has_blk(r->blk)) {
			at = r->blk + (p - r->page) * ADVFS_T64_PG_BLKS;
		} else {
			at = blk[p];
			if (at == 0)
				continue;
			nfound++;
		}
		n = new.nrun;
		if (n > 0 && new.run[n - 1U].page + new.run[n - 1U].cnt == p &&
		    new.run[n - 1U].blk + new.run[n - 1U].cnt *
		    ADVFS_T64_PG_BLKS == at) {
			new.run[n - 1U].cnt++;
			new.nblks++;
		} else {
			rc = run_add(&new, p, 1, at, v->vd);
		}
		new.npages = p + 1U;
	}
	free(blk);
	free(buf);
	bad(t, "Volume %u: the metadata table %s; %u of its pages were found "
	    "by a search.", v->vd, map->why, nfound);
	/* What is missing now is reported where it is needed */
	advfs_map_free(map);
	*map = new;
	return rc;
}

/* The maps of the tables with the mcells.  Again after a replay, which can have
 * changed them. */
static int
vol_maps(const advfs_t64_t *t, advfs_volume_t *v)
{
	advfs_cell_ref_t c = { v->vd, 0, ADVFS_T64_CELL_RBMT };
	int rc = ADVFS_E_OK;

	advfs_map_free(&v->rsv[ADVFS_RSV_RBMT]);
	advfs_map_free(&v->rsv[ADVFS_RSV_BMT]);
	if (t->version >= ADVFS_T64_RBMT_VERSION) {
		rc = map_load(t, true, &c, &v->rsv[ADVFS_RSV_RBMT]);
		c.cell = ADVFS_T64_CELL_BMT;
	}
	if (rc == ADVFS_E_OK)
		rc = map_load(t, true, &c, &v->rsv[ADVFS_RSV_BMT]);
	return rc;
}

static const advfs_vol_attr_t *
vol_attr(const advfs_t64_t *t, const advfs_volume_t *v, advfs_mcell_t *mc)
{
	const advfs_cell_ref_t c = { v->vd, 0, ADVFS_T64_CELL_RBMT };

	return advfs_t64_rec(t, true, &c, ADVFS_BSR_VD_ATTR,
	    sizeof(advfs_vol_attr_t), NULL, mc);
}

static int
vol_load(advfs_t64_t *t, advfs_volume_t *v, bool *trouble)
{
	const advfs_vol_attr_t *va;
	advfs_mcell_t mc;
	int rc;

	if (v->rsv[ADVFS_RSV_BMT].err != ADVFS_MAP_OK) {
		*trouble = true;
		rc = bmt_scan(t, v);
		if (rc != ADVFS_E_OK)
			return rc;
	}
	va = vol_attr(t, v, &mc);
	if (va == NULL) {
		bad(t, "Volume %u: its attributes are lost.", v->vd);
		return ADVFS_E_OK;
	}
	v->vd_blk_cnt = ADVFS_R32(va->vdBlkCnt);
	if (v->vd_blk_cnt > (v->dev_pgs + 1ULL) * ADVFS_T64_PG_BLKS)
		bad(t, "Volume %u has %u blocks of 512 bytes, but only %llu "
		    "are here.", v->vd, v->vd_blk_cnt, (unsigned long long)
		    v->dev_pgs * ADVFS_T64_PG_BLKS);
	return ADVFS_E_OK;
}

/* Whether the domain was not unmounted, and whether Tru64 looks at the log */
static void
log_state(const advfs_t64_t *t, bool *crash, bool *need)
{
	const advfs_vol_attr_t *va;
	advfs_mcell_t mc;
	uint32_t i, st;

	*crash = *need = false;
	for (i = 0; i < t->dom->nvol; i++) {
		va = vol_attr(t, &t->dom->vol[i], &mc);
		st = va == NULL ? ADVFS_VD_DISMOUNTED : ADVFS_R32(va->state);
		if (st == ADVFS_VD_VIRGIN)
			continue;
		if (st != ADVFS_VD_DISMOUNTED)
			*crash = true;
		if (st != ADVFS_VD_DISMOUNTED || va == NULL ||
		    t->version >= ADVFS_T64_RBMT_VERSION)
			*need = true;
	}
}

/*
 * Do in memory what is only in the log.  Tru64 looks at the log after a crash,
 * and with version 4 also after a clean unmount.  With raw the volumes stay as
 * they are, and only the number of pages is told.
 */
static int
log_apply(advfs_t64_t *t, bool raw)
{
	bool need, crash, late;
	uint32_t i;
	int rc;

	/* The changes are in memory already, together with the repairs */
	if (t->dom->no_log)
		return ADVFS_E_OK;
	log_state(t, &crash, &need);
	t->replay.crash = crash;
	if (!need)
		return ADVFS_E_OK;
	rc = advfs_t64_replay(t, NULL, &t->replay);
	if (rc == ADVFS_E_NOMEM)
		return rc;
	/* After an unmount all of the log is on the disk.  If its end no longer
	 * is, what is left can be older than the rest of the disk.  It can
	 * also be that a page behind the end is left from an earlier crash.
	 * Then the log has nothing that the disk does not have. */
	late = !crash && rc == ADVFS_E_OK && (t->replay.cut ||
	    t->replay.torn);
	if (rc == ADVFS_E_OK && (raw || late))
		advfs_t64_replay_free(t);
	for (i = 0; i < t->dom->nvol; i++) {
		if (vol_maps(t, &t->dom->vol[i]) != ADVFS_E_OK)
			return ADVFS_E_NOMEM;
	}
	if (rc != ADVFS_E_OK) {
		bad(t, "The log cannot be used: %s.  The last changes can be "
		    "missing or incomplete.", t->replay.why);
	} else if (t->replay.none && (crash || t->replay.junk)) {
		/* It could be from a crash in the first moments of a domain,
		 * but that one has no files */
		bad(t, "The log has no record, and %s.  The last changes can "
		    "be missing or incomplete.", crash ?
		    "the domain was not unmounted" : "is damaged");
	} else if (late) {
		if (t->replay.pages > 0)
			bad(t, "The domain was unmounted, but it is not sure "
			    "where its log ends.  %u pages are not the same "
			    "as in the log, and are left as they are.",
			    t->replay.pages);
		t->replay.pages = t->replay.unfinished = 0;
	} else if (raw && t->replay.pages > 0) {
		bad(t, "The last changes of %u pages are only in the log.",
		    t->replay.pages);
	} else if (!raw && (crash || t->replay.pages > 0 ||
	    t->replay.unfinished > 0)) {
		note(t, "%sThe last changes of %u pages are taken from the "
		    "log.", crash ? "The domain was not unmounted.  " : "",
		    t->replay.pages);
		if (t->replay.unfinished > 0)
			note(t, "%u changes were not finished, and are left "
			    "out as far as possible.  Files that were changed "
			    "last can be missing or incomplete.",
			    t->replay.unfinished);
	}
	if (crash && rc == ADVFS_E_OK && t->replay.cut)
		bad(t, "The end of the log is left out, as something before "
		    "it is damaged or was never written.  The last changes "
		    "can be missing.");
	else if (crash && rc == ADVFS_E_OK && t->replay.torn &&
	    t->replay.left == 0)
		note(t, "The last write to the log is not complete, and is "
		    "left out.  After a crash that is normal.");
	else if (crash && rc == ADVFS_E_OK && t->replay.torn)
		note(t, "The last write to the log is not complete: %u pages "
		    "at the end of the log are left out.  %s", t->replay.left,
		    t->replay.left <= ADVFS_T64_LOG_WRITE ?
		    "After a crash that is normal." : "These are many for one "
		    "write, so the last changes can be missing.");
	if (crash && rc == ADVFS_E_OK && t->replay.newer > 0)
		note(t, "%u pages on the disk already have changes that are "
		    "left out.  So the log was damaged after they were "
		    "written, or in rare cases a power cut has left that.  "
		    "With the log they go back to older contents.",
		    t->replay.newer);
	else if (crash && rc == ADVFS_E_OK && t->replay.maybe > 0)
		note(t, "%u pages on the disk look as if they already have "
		    "changes that are left out.  A crash can leave that.  But "
		    "if the log was damaged, these pages go back to older "
		    "contents.", t->replay.maybe);
	else if (crash && rc == ADVFS_E_OK && t->replay.unsure)
		note(t, "It is not known whether pages on the disk already "
		    "have changes that are left out.  With the log these would "
		    "go back to older contents.");
	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* Filesets                                                           */
/* ------------------------------------------------------------------ */

static advfs_t64_set_t *
set_find(const advfs_t64_t *t, uint32_t tag)
{
	uint32_t i;

	for (i = 0; i < t->nset; i++) {
		if (t->set[i].tag == tag)
			return &t->set[i];
	}
	return NULL;
}

/* c is the primary mcell of its tag directory, or that is lost.  Then only
 * the files themselves can tell. */
static int
set_add(advfs_t64_t *t, uint32_t tag, const advfs_cell_ref_t *c,
    const advfs_fileset_entry_t *fe)
{
	advfs_t64_set_t *s;

	s = realloc(t->set, (t->nset + 1U) * sizeof(*s));
	if (s == NULL)
		return ADVFS_E_NOMEM;
	t->set = s;
	s += t->nset++;
	memset(s, 0, sizeof(*s));
	s->tag = tag;
	if (c != NULL)
		s->cell = *c;
	if (fe != NULL) {
		s->frag_tag = ADVFS_R32(fe->fragBfTag.num);
		s->orig_tag = ADVFS_R32(fe->origSetTag.num);
		s->clone = s->orig_tag != 0 || fe->cloneId != 0;
		s->next_tag = ADVFS_R32(fe->nextCloneSetTag.num);
		s->nclone = ADVFS_R32(fe->numClones);
		memcpy(s->name, fe->setName, sizeof(fe->setName));
	} else {
		s->frag_tag = ADVFS_TAG_FILESET;
	}
	return ADVFS_E_OK;
}

/* Not one that is being deleted.  Nobody knows what another state means. */
static bool
set_wanted(advfs_t64_t *t, uint32_t tag, const advfs_fileset_entry_t *fe)
{
	const uint16_t state = ADVFS_R16(fe->state);

	if (state == ADVFS_BFS_ODS_DELETED) {
		t->ndel++;
		return false;
	}
	if ((fe->cloneId != 0) != (fe->origSetTag.num != 0))
		bad(t, "Fileset %u says that it is a clone, and that it is "
		    "none: its files can be incomplete.", tag);
	if (state != ADVFS_BFS_ODS_VALID)
		bad(t, "Fileset %u has the state %u and not that of one in "
		    "use: its files can be incomplete.", tag, state);
	return true;
}

/* The directory of the filesets: the newest entry of a volume tells its tag */
static bool
setdir_find(advfs_t64_t *t, advfs_map_t *dir, int *rc)
{
	uint32_t i, tag = 0, seq = 0, nvol = 0;
	advfs_cell_ref_t c = { 0, 0, ADVFS_T64_CELL_RBMT };
	const advfs_domain_mattr_t *ma;
	advfs_mcell_t mc;
	bool broken;

	*rc = ADVFS_E_OK;
	for (i = 0; i < t->dom->nvol; i++) {
		c.vd = t->dom->vol[i].vd;
		ma = chain_find(t, true, &c, ADVFS_BSR_DMN_MATTR, sizeof(*ma),
		    NULL, &mc, &broken);
		if (ma == NULL || (tag != 0 && ADVFS_R32(ma->seqNum) <= seq))
			continue;
		seq = ADVFS_R32(ma->seqNum);
		tag = 0U - ADVFS_R32(ma->bfSetDirTag.num);
		nvol = ADVFS_R16(ma->vdCnt);
	}
	/* An older entry can have the number from before a removal */
	if (nvol > t->dom->nvol) {
		t->missing_vol = true;
		bad(t, "The domain has %u volumes, but only %u were given.",
		    nvol, t->dom->nvol);
	}
	if (tag == 0 && advfs_dom_vol(t->dom, 1) == NULL) {
		/* Any volume can have it, but it begins on this one */
		t->missing_vol = true;
		bad(t, "Volume 1 was not given, and no other one tells where "
		    "the filesets are.");
	}
	c.vd = tag / ADVFS_T64_RSVD_TAGS;
	c.cell = ADVFS_T64_CELL_SETDIR;
	if (tag % ADVFS_T64_RSVD_TAGS == ADVFS_T64_CELL_SETDIR &&
	    advfs_dom_vol(t->dom, c.vd) != NULL) {
		*rc = map_load(t, true, &c, dir);
		return *rc == ADVFS_E_OK && dir->err == ADVFS_MAP_OK;
	}
	return false;
}

/* Find the filesets that the directory should have shown */
static int
sets_scan(advfs_t64_t *t)
{
	const advfs_fileset_entry_t *fe;
	const advfs_t64_home_t *h;
	advfs_mcell_t mc;
	uint32_t i;
	bool broken;
	int rc;

	homes_load(t);
	/* First the tag directories, whose own set is that of the domain */
	for (i = 0; i < t->nhome; i++) {
		h = &t->home[i];
		if ((int32_t)h->set > 0 || set_find(t, h->num) != NULL)
			continue;
		fe = chain_find(t, false, &h->cell, ADVFS_BSR_BFS_ATTR,
		    sizeof(*fe), NULL, &mc, &broken);
		if (fe == NULL || !set_wanted(t, h->num, fe))
			continue;
		rc = set_add(t, h->num, &h->cell, fe);
		if (rc != ADVFS_E_OK)
			return rc;
	}
	/* Then those that only have files */
	for (i = 0; i < t->nhome; i++) {
		h = &t->home[i];
		if ((int32_t)h->set <= 0 || set_find(t, h->set) != NULL)
			continue;
		bad(t, "Fileset %u: its name and its tag directory are lost.",
		    h->set);
		rc = set_add(t, h->set, NULL, NULL);
		if (rc != ADVFS_E_OK)
			return rc;
	}
	return ADVFS_E_OK;
}

static int
sets_load(advfs_t64_t *t, bool trouble)
{
	const advfs_fileset_entry_t *fe;
	advfs_map_t *dir = &t->setdir;
	advfs_cell_ref_t c;
	advfs_mcell_t mc;
	advfs_tag_t tag;
	uint32_t num, pages;
	bool broken;
	int rc, err;

	if (!setdir_find(t, dir, &rc)) {
		if (rc != ADVFS_E_OK)
			return rc;
		bad(t, "The directory of the filesets is damaged.");
		trouble = true;
	}
	pages = tag_pages(t, dir);
	for (num = 1; num < pages * ADVFS_TD_TAGS_PG && rc == ADVFS_E_OK;
	    num++) {
		err = tag_find(t, dir, pages, num, &tag, &c);
		if (err == ADVFS_E_NOENT)
			continue;
		if (err != ADVFS_E_OK) {
			bad(t, "Page %u of the directory of the filesets "
			    "cannot be read.", num / ADVFS_TD_TAGS_PG);
			trouble = true;
			num += ADVFS_TD_TAGS_PG - num % ADVFS_TD_TAGS_PG - 1U;
			continue;
		}
		fe = chain_find(t, false, &c, ADVFS_BSR_BFS_ATTR, sizeof(*fe),
		    NULL, &mc, &broken);
		if (fe == NULL || ADVFS_R32(mc.tag.num) != num) {
			trouble = true;
			continue;	/* found below, if it is there */
		}
		if (!set_wanted(t, num, fe))
			continue;
		rc = set_add(t, num, &c, fe);
	}
	if (rc == ADVFS_E_OK && (trouble || t->nset == 0))
		rc = sets_scan(t);
	return rc;
}

/* The original of a clone.  If that does not tell its tag, the original still
 * has the tag of the clone. */
static advfs_t64_set_t *
orig_find(const advfs_t64_t *t, advfs_t64_set_t *s)
{
	advfs_t64_set_t *o = NULL;
	uint32_t i;

	if (s->orig_tag != 0) {
		o = set_find(t, s->orig_tag);
	} else if (s->clone || s->cell.vd == 0) {
		for (i = 0; i < t->nset && o == NULL; i++) {
			if (t->set[i].next_tag == s->tag &&
			    &t->set[i] != s && t->set[i].nclone > 0)
				o = &t->set[i];
		}
	}
	if (o == NULL || o->orig_tag != 0)
		return NULL;		/* a clone has no clones */
	s->orig_tag = o->tag;
	s->clone = true;
	return o;
}

/* Every fileset knows how many clones it has */
static void
clones_count(advfs_t64_t *t)
{
	const advfs_t64_set_t *s;
	char nm[4U * ADVFS_BFS_NAME_SZ + 8U];
	uint32_t i, k, n;

	for (i = 0; i < t->nset; i++) {
		s = &t->set[i];
		/* The attributes are lost, which was reported */
		if (s->cell.vd == 0)
			continue;
		n = 0;
		for (k = 0; k < t->nset; k++)
			n += t->set[k].orig == s;
		if (n == s->nclone || (n < s->nclone &&
		    s->nclone - n <= t->ndel))
			continue;
		bad(t, "Fileset \"%s\" says that it has %u clones, and there "
		    "are %u.", advfs_name_str(s->name,
		    (uint32_t)strlen(s->name), nm, sizeof(nm)), s->nclone, n);
	}
}

static int
set_tags(advfs_t64_set_t *s)
{
	char nm[4U * ADVFS_BFS_NAME_SZ + 8U];
	int rc;

	if (s->cell.vd == 0)
		return ADVFS_E_OK;
	rc = map_load(s->t, false, &s->cell, &s->tagdir);
	if (rc != ADVFS_E_OK)
		return rc;
	if (s->tagdir.err != ADVFS_MAP_OK)
		bad(s->t, "Fileset \"%s\": the tag directory %s.",
		    advfs_name_str(s->name, (uint32_t)strlen(s->name), nm,
		    sizeof(nm)), s->tagdir.why);
	s->src.td_pages = tag_pages(s->t, &s->tagdir);
	return ADVFS_E_OK;
}

/* With the tags of all filesets */
static int
set_open(advfs_t64_set_t *s)
{
	advfs_t64_t *t = s->t;
	uint32_t frag_tag;
	char nm[4U * ADVFS_BFS_NAME_SZ + 8U];
	int rc;

	(void)advfs_name_str(s->name, (uint32_t)strlen(s->name), nm,
	    sizeof(nm));
	if (s->clone && s->orig == NULL)
		bad(t, "Fileset \"%s\" is a clone, and its original is lost: "
		    "only what it has itself can be saved.", nm);
	if (s->frag_tag == 0)
		return ADVFS_E_OK;
	/* It is no file for anybody else */
	frag_tag = s->frag_tag;
	s->frag_tag = 0;
	rc = t64_open(&s->src, frag_tag, &s->frags);
	s->frag_tag = frag_tag;
	if (rc == ADVFS_E_NOMEM)
		return rc;
	s->has_frags = rc == ADVFS_E_OK;
	if (!s->has_frags || s->frags.map.err != ADVFS_MAP_OK)
		bad(t, "Fileset \"%s\": the frag file is %s: small files and "
		    "the ends of others can be lost.", nm, s->has_frags ?
		    "damaged" : "lost");
	return ADVFS_E_OK;
}

/* Disks of two domains can have different numbers, but not the same id */
static void
ids_compare(advfs_t64_t *t)
{
	advfs_cell_ref_t c = { 0, 0, ADVFS_T64_CELL_RBMT };
	const advfs_domain_attr_t *da;
	advfs_domain_id_t id;
	advfs_mcell_t mc;
	uint32_t i, first = 0;
	bool broken;

	memset(&id, 0, sizeof(id));
	for (i = 0; i < t->dom->nvol; i++) {
		c.vd = t->dom->vol[i].vd;
		da = chain_find(t, true, &c, ADVFS_BSR_DMN_ATTR, sizeof(*da),
		    NULL, &mc, &broken);
		if (da == NULL)
			continue;
		if (first == 0) {
			first = c.vd;
			id = da->bfDomainId;
		} else if (memcmp(&id, &da->bfDomainId, sizeof(id)) != 0) {
			bad(t, "Volumes %u and %u have the ids of different "
			    "domains.  If they are not from the same one, the "
			    "files are wrong: save those of each domain "
			    "alone.", first, c.vd);
		}
	}
}

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

/* What is known of the blocks of a volume, a bit for each one of its bitmap */
struct blocks {
	uint64_t	 nbits;
	uint8_t		*used;		/* a map has it */
	uint8_t		*twice;		/* and another one too */
	uint8_t		*sbm;		/* it is in use in the bitmap */
	bool		 have_sbm;	/* all of it could be read */
};

static bool
bit(const uint8_t *map, uint64_t i)
{
	return map[i / 8U] >> (i % 8U) & 1U;
}

/* Blocks of 512 bytes for each bit */
static uint32_t
bit_blks(const advfs_t64_t *t)
{
	return t->version >= ADVFS_T64_RBMT_VERSION ? ADVFS_T64_PG_BLKS :
	    ADVFS_T64_V3_BIT_BLKS;
}

static struct blocks *
blocks_of(const advfs_t64_t *t, struct blocks *b, uint32_t vd)
{
	const advfs_volume_t *v = advfs_dom_vol(t->dom, vd);

	return v == NULL ? NULL : &b[v - t->dom->vol];
}

static void
blocks_use(const advfs_t64_t *t, struct blocks *b, const advfs_map_t *map)
{
	const uint32_t blks = bit_blks(t);
	const advfs_run_t *r;
	struct blocks *v;
	uint32_t i;
	uint64_t k, to;

	for (i = 0; i < map->nrun; i++) {
		r = &map->run[i];
		v = blocks_of(t, b, r->vd);
		if (!has_blk(r->blk) || v == NULL)
			continue;
		to = (r->blk + (uint64_t)r->cnt * ADVFS_T64_PG_BLKS + blks -
		    1U) / blks;
		for (k = r->blk / blks; k < to && k < v->nbits; k++) {
			if (bit(v->used, k))
				v->twice[k / 8U] |= (uint8_t)(1U << (k % 8U));
			v->used[k / 8U] |= (uint8_t)(1U << (k % 8U));
		}
	}
}

/* The file has blocks that another one has too */
static int
blocks_shared(advfs_t64_t *t, struct blocks *b, const advfs_map_t *map,
    const advfs_mcell_t *mc)
{
	const uint32_t blks = bit_blks(t);
	const advfs_run_t *r;
	const struct blocks *v;
	advfs_t64_home_t *h;
	bool found = false;
	uint32_t i;
	uint64_t k, to;

	for (i = 0; i < map->nrun && !found; i++) {
		r = &map->run[i];
		v = blocks_of(t, b, r->vd);
		if (!has_blk(r->blk) || v == NULL)
			continue;
		to = (r->blk + (uint64_t)r->cnt * ADVFS_T64_PG_BLKS + blks -
		    1U) / blks;
		for (k = r->blk / blks; k < to && k < v->nbits && !found; k++)
			found = bit(v->twice, k);
	}
	if (!found)
		return ADVFS_E_OK;
	h = realloc(t->shared, (t->nshared + 1U) * sizeof(*h));
	if (h == NULL)
		return ADVFS_E_NOMEM;
	t->shared = h;
	h += t->nshared++;
	memset(h, 0, sizeof(*h));
	h->set = ADVFS_R32(mc->bfSetTag.num);
	h->num = ADVFS_R32(mc->tag.num);
	return ADVFS_E_OK;
}

/* All files of the volume, also those that are being deleted.  First take down
 * their blocks, and then which of them share some. */
static int
blocks_files(advfs_t64_t *t, struct blocks *b, const advfs_volume_t *v,
    bool shared)
{
	const advfs_map_t *bmt = &v->rsv[ADVFS_RSV_BMT];
	advfs_cell_ref_t c = { v->vd, 0, 0 };
	advfs_bmt_page_t pg;
	advfs_map_t map;
	uint32_t r, k;
	int rc = ADVFS_E_OK;

	/* A damaged map can have a hole of any size */
	for (r = 0; r < bmt->nrun; r++) {
		if (bmt->run[r].blk == ADVFS_XTNT_TERM)
			continue;
		for (k = 0; k < bmt->run[r].cnt; k++) {
			c.page = bmt->run[r].page + k;
			if (page_read(t, bmt, c.page, &pg) != ADVFS_E_OK)
				continue;
			for (c.cell = 0; c.cell < ADVFS_BSPG_CELLS; c.cell++) {
				if (!is_prim(&pg.bsMCA[c.cell]))
					continue;
				/* What was cut off can look like a file */
				rc = map_read(t, false, &c, true, &map);
				if (rc == ADVFS_E_OK && shared)
					rc = blocks_shared(t, b, &map,
					    &pg.bsMCA[c.cell]);
				else if (rc == ADVFS_E_OK)
					blocks_use(t, b, &map);
				advfs_map_free(&map);
				if (rc != ADVFS_E_OK)
					return rc;
			}
		}
	}
	return rc;
}

/* The blocks of the reserved files, and what the bitmap says */
static int
blocks_rsvd(advfs_t64_t *t, struct blocks *b, const advfs_volume_t *v)
{
	struct blocks *vb = &b[v - t->dom->vol];
	const bool v4 = t->version >= ADVFS_T64_RBMT_VERSION;
	advfs_cell_ref_t c = { v->vd, 0, 0 };
	advfs_sbm_page_t pg;
	advfs_map_t map;
	uint32_t p, i;
	uint64_t at;
	int rc;

	for (c.cell = 0; c.cell < ADVFS_T64_RSVD_TAGS; c.cell++) {
		if (c.cell == ADVFS_T64_CELL_BMT || (c.cell == 0 && !v4))
			continue;
		rc = map_load(t, true, &c, &map);
		if (rc != ADVFS_E_OK)
			return rc;
		blocks_use(t, b, &map);
		if (c.cell != ADVFS_T64_CELL_SBM) {
			advfs_map_free(&map);
			continue;
		}
		vb->have_sbm = map.err == ADVFS_MAP_OK;
		for (p = 0; (uint64_t)p * ADVFS_SBM_BITS < vb->nbits; p++) {
			if (page_read(t, &map, p, &pg) != ADVFS_E_OK) {
				/* It only covers the volume, and the device
				 * can be larger */
				if (p == 0 || v->vd_blk_cnt == 0 ||
				    (uint64_t)p * ADVFS_SBM_BITS *
				    bit_blks(t) < v->vd_blk_cnt)
					vb->have_sbm = false;
				break;
			}
			for (i = 0; i < ADVFS_SBM_BITS; i++) {
				at = (uint64_t)p * ADVFS_SBM_BITS + i;
				if (at < vb->nbits && (ADVFS_R32(pg.map[i /
				    32U]) >> (i % 32U) & 1U))
					vb->sbm[at / 8U] |= (uint8_t)(1U <<
					    (at % 8U));
			}
		}
		advfs_map_free(&map);
	}
	blocks_use(t, b, &v->rsv[ADVFS_RSV_BMT]);
	return ADVFS_E_OK;
}

/* The frag file is no file for anybody, so it has to be named here */
static void
frags_check(advfs_t64_t *t)
{
	char nm[4U * ADVFS_BFS_NAME_SZ + 8U];
	const advfs_t64_set_t *s;
	uint32_t i, k;

	for (i = 0; i < t->nset; i++) {
		s = &t->set[i];
		for (k = 0; k < t->nshared; k++) {
			if (s->frag_tag == 0 || t->shared[k].num !=
			    s->frag_tag || (t->shared[k].set != s->tag &&
			    (s->orig_tag == 0 ||
			    t->shared[k].set != s->orig_tag)))
				continue;
			bad(t, "Fileset \"%s\": the frag file has blocks of "
			    "other files: small files and the ends of others "
			    "can have wrong contents.",
			    advfs_name_str(s->name, (uint32_t)strlen(s->name),
			    nm, sizeof(nm)));
			break;
		}
	}
}

/*
 * The page that comes behind the last one of a BMT can be among the blocks that
 * no file has.  Then its map has lost the end, and the page is in use.  Nothing
 * else tells how long a BMT is.
 */
static void
bmt_end_check(advfs_t64_t *t, const struct blocks *b, const advfs_volume_t *v)
{
	const uint32_t blks = bit_blks(t), step = ADVFS_T64_PG_BLKS / blks;
	const uint32_t bmt = v->rsv[ADVFS_RSV_BMT].npages;
	const uint32_t rbmt = v->rsv[ADVFS_RSV_RBMT].npages;
	const bool v4 = t->version >= ADVFS_T64_RBMT_VERSION;
	const uint64_t end = (uint64_t)v->dev_pgs * step;
	advfs_bmt_page_t pg;
	uint64_t k;
	uint32_t i;

	for (k = 0; k + step <= end && k + step <= b->nbits; k++) {
		for (i = 0; i < step && bit(b->sbm, k + i) &&
		    !bit(b->used, k + i); i++)
			;
		if (i < step)
			continue;
		if (advfs_vol_read(advfs_dom_vol(t->dom, v->vd), k * blks *
		    512U, &pg, sizeof(pg)) != 0)
			continue;
		if (!bmt_page_ok(t, &pg, NULL) || (pg.pageId != bmt &&
		    (!v4 || pg.pageId != rbmt)))
			continue;
		bad(t, "Volume %u: page %u of a BMT is at block %llu, but no "
		    "map has it.", v->vd, (uint32_t)pg.pageId,
		    (unsigned long long)k * blks);
	}
}

/*
 * Compare the maps with the storage bitmap.  All else here comes from the maps
 * of the files, so a map that leads to a wrong place, or that lacks a part and
 * does not show it, can only be noticed here.
 */
static int
blocks_check(advfs_t64_t *t)
{
	uint64_t nfree, nlost, ntwice, k;
	struct blocks *b;
	uint32_t i, volfree = 0, vollost = 0;
	int rc = ADVFS_E_OK;

	b = calloc(t->dom->nvol, sizeof(*b));
	if (b == NULL)
		return ADVFS_E_NOMEM;
	for (i = 0; i < t->dom->nvol; i++) {
		b[i].nbits = (t->dom->vol[i].dev_pgs + 1ULL) *
		    ADVFS_T64_PG_BLKS / bit_blks(t);
		b[i].used = calloc((size_t)(b[i].nbits / 8U + 1U), 1);
		b[i].twice = calloc((size_t)(b[i].nbits / 8U + 1U), 1);
		b[i].sbm = calloc((size_t)(b[i].nbits / 8U + 1U), 1);
		if (b[i].used == NULL || b[i].twice == NULL ||
		    b[i].sbm == NULL)
			rc = ADVFS_E_NOMEM;
	}
	for (i = 0; i < t->dom->nvol && rc == ADVFS_E_OK; i++)
		rc = blocks_rsvd(t, b, &t->dom->vol[i]);
	for (i = 0; i < t->dom->nvol && rc == ADVFS_E_OK; i++)
		rc = blocks_files(t, b, &t->dom->vol[i], false);
	for (i = 0; i < t->dom->nvol && rc == ADVFS_E_OK; i++) {
		nfree = nlost = ntwice = 0;
		for (k = 0; k < b[i].nbits; k++) {
			ntwice += bit(b[i].twice, k);
			nfree += bit(b[i].used, k) && !bit(b[i].sbm, k);
			nlost += !bit(b[i].used, k) && bit(b[i].sbm, k);
		}
		if (ntwice > 0)
			bad(t, "Volume %u: %llu KB belong to more than one "
			    "file.", t->dom->vol[i].vd,
			    (unsigned long long)ntwice * bit_blks(t) / 2U);
		if (!b[i].have_sbm) {
			bad(t, "Volume %u: the storage bitmap cannot be read, "
			    "so the maps of the files cannot be compared with "
			    "it.", t->dom->vol[i].vd);
			continue;
		}
		if (nfree > 0)
			bad(t, "Volume %u: files have %llu KB that are free "
			    "in the storage bitmap: they can have other data.",
			    t->dom->vol[i].vd,
			    (unsigned long long)nfree * bit_blks(t) / 2U);
		t->leaks = t->leaks || nlost > 0;
		if (nlost > 0)
			bad(t, "Volume %u: %llu KB are in use, but no file "
			    "has them: files can lack a part, or be missing.",
			    t->dom->vol[i].vd,
			    (unsigned long long)nlost * bit_blks(t) / 2U);
		if (nlost > 0)
			bmt_end_check(t, &b[i], &t->dom->vol[i]);
		volfree += nfree > 0;
		vollost += nlost > 0;
	}
	/* With both, a map can lead to a wrong place, maybe on another volume.
	 * Then what no file has are the real blocks of the file. */
	if (volfree == 0 || vollost == 0)
		t->nsafe += volfree + vollost;
	for (i = 0; i < t->dom->nvol && rc == ADVFS_E_OK; i++)
		rc = blocks_files(t, b, &t->dom->vol[i], true);
	frags_check(t);
	for (i = 0; i < t->dom->nvol; i++) {
		free(b[i].used);
		free(b[i].twice);
		free(b[i].sbm);
	}
	free(b);
	return rc;
}

int
advfs_t64_used(advfs_t64_t *t, uint8_t **used, uint64_t *nbits, uint32_t *blks)
{
	const advfs_volume_t *v = &t->dom->vol[0];
	struct blocks b;
	int rc;

	*used = NULL;
	if (t->dom->nvol != 1U)
		return ADVFS_E_CORRUPT;
	memset(&b, 0, sizeof(b));
	*blks = bit_blks(t);
	*nbits = b.nbits = (v->dev_pgs + 1ULL) * ADVFS_T64_PG_BLKS / *blks;
	b.used = calloc((size_t)(b.nbits / 8U + 1U), 1);
	b.twice = calloc((size_t)(b.nbits / 8U + 1U), 1);
	b.sbm = calloc((size_t)(b.nbits / 8U + 1U), 1);
	rc = b.used == NULL || b.twice == NULL || b.sbm == NULL ?
	    ADVFS_E_NOMEM : blocks_rsvd(t, &b, v);
	if (rc == ADVFS_E_OK)
		rc = blocks_files(t, &b, v, false);
	free(b.twice);
	free(b.sbm);
	if (rc != ADVFS_E_OK) {
		free(b.used);
		return rc;
	}
	*used = b.used;
	return ADVFS_E_OK;
}

bool
advfs_t64_bmt_page_ok(const advfs_t64_t *t, const advfs_bmt_page_t *pg,
    uint32_t page)
{
	return bmt_page_ok(t, pg, &page);
}

int
advfs_t64_page(const advfs_t64_t *t, const advfs_map_t *map, uint32_t page,
    void *buf)
{
	return page_read(t, map, page, buf);
}

int
advfs_t64_cell(const advfs_t64_t *t, bool rsvd, const advfs_cell_ref_t *c,
    advfs_mcell_t *mc)
{
	return cell_read(t, rsvd, c, mc);
}

bool
advfs_t64_next(const advfs_mcell_t *mc, advfs_cell_ref_t *c)
{
	return cell_next(mc, c);
}

bool
advfs_t64_prim(const advfs_mcell_t *mc)
{
	return is_prim(mc);
}

int
advfs_t64_map(const advfs_t64_t *t, bool rsvd, const advfs_cell_ref_t *prim,
    advfs_map_t *map)
{
	return map_load(t, rsvd, prim, map);
}

const void *
advfs_t64_rec(const advfs_t64_t *t, bool rsvd, const advfs_cell_ref_t *prim,
    uint32_t type, size_t min, uint32_t *len, advfs_mcell_t *mc)
{
	bool broken;

	return chain_find(t, rsvd, prim, type, min, len, mc, &broken);
}

int
advfs_t64_tag(const advfs_t64_t *t, const advfs_map_t *dir, uint32_t pages,
    uint32_t num, advfs_tag_t *tag, advfs_cell_ref_t *c)
{
	return tag_find(t, dir, pages, num, tag, c);
}

uint32_t
advfs_t64_tag_limit(const advfs_t64_t *t, const advfs_map_t *dir)
{
	bool lost;

	return tag_limit(t, dir, &lost);
}

uint32_t
advfs_t64_tag_pages(const advfs_t64_t *t, const advfs_map_t *dir)
{
	return tag_pages(t, dir);
}

int
advfs_t64_file(const advfs_t64_set_t *set, const advfs_cell_ref_t *c,
    advfs_file_t *f)
{
	advfs_t64_set_t *s = set->src.set;
	int rc;

	memset(f, 0, sizeof(*f));
	f->cell = *c;
	rc = cell_read(s->t, false, c, &f->mc);
	if (rc != ADVFS_E_OK)
		return rc;
	f->tag.num = ADVFS_R32(f->mc.tag.num);
	f->tag.seq = ADVFS_R32(f->mc.tag.seq);
	return is_file(s, &f->mc) ? file_load(s, f, true) : ADVFS_E_CORRUPT;
}

/* What a bitfile is that is not a reserved one */
static void
bf_describe(const advfs_t64_t *t, const advfs_cell_ref_t *c,
    const advfs_mcell_t *prim, advfs_t64_bf_t *bf)
{
	const uint32_t set = ADVFS_R32(prim->bfSetTag.num);
	const uint32_t num = ADVFS_R32(prim->tag.num);
	const advfs_t64_stat_t *st;
	advfs_mcell_t mc;
	uint32_t i, type;
	bool broken;

	bf->use = ADVFS_T64_USE_DATA;
	bf->in_cell = false;
	bf->mode = 0;
	bf->size = 0;
	if ((int32_t)set < 0) {
		bf->use = ADVFS_T64_USE_TAGS;
		return;
	}
	for (i = 0; i < t->nset; i++) {
		if (t->set[i].tag == set && t->set[i].frag_tag == num) {
			bf->use = ADVFS_T64_USE_FRAGS;
			return;
		}
	}
	if (chain_find(t, false, c, ADVFS_T64_INDEX_FILE, 0, NULL, &mc,
	    &broken) != NULL) {
		bf->use = ADVFS_T64_USE_INDEX;
		return;
	}
	st = chain_find(t, false, c, ADVFS_BMTR_FS_STAT, sizeof(*st), NULL,
	    &mc, &broken);
	if (st == NULL)
		return;
	bf->mode = ADVFS_R32(st->mode);
	bf->size = (int64_t)ADVFS_R64((uint64_t)st->size);
	type = bf->mode & S_IFMT;
	if (type == S_IFDIR) {
		bf->use = ADVFS_T64_USE_DIR;
	} else if (type == S_IFLNK) {
		bf->use = ADVFS_T64_USE_LINK;
		bf->in_cell = chain_find(t, false, c, ADVFS_T64_FS_DATA, 1,
		    NULL, &mc, &broken) != NULL;
	}
}

/* Call fn for a bitfile with its map.  The space of tag directories and
 * directories grows by several pages. */
static int
bf_call(const advfs_t64_t *t, advfs_t64_bf_t *bf, const advfs_map_t *map,
    int (*fn)(void *arg, const advfs_t64_bf_t *bf), void *arg)
{
	bf->map = map;
	bf->pages = map->npages;
	if (bf->use == ADVFS_T64_USE_TAGS)
		bf->pages = tag_pages(t, map);
	else if (bf->use == ADVFS_T64_USE_DIR && bf->size > 0 &&
	    bf->size / ADVFS_PGSZ < map->npages)
		bf->pages = (uint32_t)((bf->size + ADVFS_PGSZ - 1) /
		    ADVFS_PGSZ);
	return fn(arg, bf);
}

/* The reserved files of a volume */
static int
bitfiles_rsvd(const advfs_t64_t *t, const advfs_volume_t *v,
    int (*fn)(void *arg, const advfs_t64_bf_t *bf), void *arg)
{
	static const enum advfs_t64_use uses[ADVFS_T64_RSVD_TAGS] = {
		ADVFS_T64_USE_BMT, ADVFS_T64_USE_SBM, ADVFS_T64_USE_TAGS,
		ADVFS_T64_USE_LOG, ADVFS_T64_USE_BMT, ADVFS_T64_USE_BOOT,
	};
	const bool v4 = t->version >= ADVFS_T64_RBMT_VERSION;
	advfs_cell_ref_t c = { v->vd, 0, 0 };
	advfs_t64_bf_t bf;
	advfs_map_t map;
	int rc;

	memset(&bf, 0, sizeof(bf));
	bf.vd = v->vd;
	for (c.cell = 0; c.cell < ADVFS_T64_RSVD_TAGS; c.cell++) {
		bf.use = uses[c.cell];
		/* This one can be from a search */
		if (c.cell == (v4 ? ADVFS_T64_CELL_BMT : ADVFS_T64_CELL_RBMT)) {
			rc = bf_call(t, &bf, &v->rsv[ADVFS_RSV_BMT], fn, arg);
			if (rc != 0)
				return rc;
			continue;
		}
		if (c.cell == ADVFS_T64_CELL_BMT)
			continue;	/* version 3 has something else here */
		rc = map_load(t, true, &c, &map);
		if (rc == ADVFS_E_OK)
			rc = bf_call(t, &bf, &map, fn, arg);
		advfs_map_free(&map);
		if (rc != 0)
			return rc;
	}
	return 0;
}

int
advfs_t64_bitfiles(const advfs_t64_t *t,
    int (*fn)(void *arg, const advfs_t64_bf_t *bf), void *arg)
{
	const advfs_map_t *bmt;
	advfs_cell_ref_t c;
	advfs_bmt_page_t pg;
	advfs_t64_bf_t bf;
	advfs_map_t map;
	uint32_t i, r, k;
	int rc;

	for (i = 0; i < t->dom->nvol; i++) {
		rc = bitfiles_rsvd(t, &t->dom->vol[i], fn, arg);
		if (rc != 0)
			return rc;
		bmt = &t->dom->vol[i].rsv[ADVFS_RSV_BMT];
		c.vd = bf.vd = t->dom->vol[i].vd;
		for (r = 0; r < bmt->nrun; r++) {
			if (!has_blk(bmt->run[r].blk))
				continue;
			for (k = 0; k < bmt->run[r].cnt; k++) {
				c.page = bmt->run[r].page + k;
				if (page_read(t, bmt, c.page, &pg) !=
				    ADVFS_E_OK)
					continue;
				for (c.cell = 0; c.cell < ADVFS_BSPG_CELLS;
				    c.cell++) {
					if (!is_prim(&pg.bsMCA[c.cell]))
						continue;
					bf.set = ADVFS_R32(
					    pg.bsMCA[c.cell].bfSetTag.num);
					bf.num = ADVFS_R32(
					    pg.bsMCA[c.cell].tag.num);
					bf.dead = is_dead(&pg.bsMCA[c.cell]);
					bf_describe(t, &c, &pg.bsMCA[c.cell],
					    &bf);
					rc = map_load(t, false, &c, &map);
					if (rc == ADVFS_E_OK)
						rc = bf_call(t, &bf, &map, fn,
						    arg);
					advfs_map_free(&map);
					if (rc != 0)
						return rc;
				}
			}
		}
	}
	return 0;
}

int
advfs_t64_open(advfs_t64_t *t, advfs_dom_t *dom, FILE *log, const char *pre,
    bool raw)
{
	bool trouble = false;
	uint32_t i;
	int rc;

	memset(t, 0, sizeof(*t));
	t->dom = dom;
	t->log = log;
	t->pre = pre;
	rc = vols_identify(t);
	for (i = 0; i < dom->nvol && rc == ADVFS_E_OK; i++)
		rc = vol_maps(t, &dom->vol[i]);
	if (rc == ADVFS_E_OK)
		rc = log_apply(t, raw);
	for (i = 0; i < dom->nvol && rc == ADVFS_E_OK; i++)
		rc = vol_load(t, &dom->vol[i], &trouble);
	if (rc == ADVFS_E_OK) {
		ids_compare(t);
		rc = sets_load(t, trouble);
	}
	/* The array does not move any more */
	for (i = 0; i < t->nset; i++) {
		advfs_t64_set_t *s = &t->set[i];

		s->t = t;
		s->orig = orig_find(t, s);
		s->src.op = &t64_ops;
		s->src.any_tag = true;
		s->src.dom = dom;
		s->src.set = s;
	}
	if (rc == ADVFS_E_OK)
		clones_count(t);
	for (i = 0; i < t->nset && rc == ADVFS_E_OK; i++)
		rc = set_tags(&t->set[i]);
	/* The frag file of a clone can need that of the original */
	for (i = 0; i < 2U * t->nset && rc == ADVFS_E_OK; i++) {
		if ((t->set[i % t->nset].orig_tag != 0) == (i >= t->nset))
			rc = set_open(&t->set[i % t->nset]);
	}
	if (rc == ADVFS_E_OK)
		rc = blocks_check(t);
	for (i = 0; i < t->nset; i++)
		t->set[i].src.leaks = t->leaks;
	if (rc == ADVFS_E_OK && t->nomem)
		rc = ADVFS_E_NOMEM;
	if (rc != ADVFS_E_OK) {
		if (rc == ADVFS_E_NOMEM)
			fprintf(stderr, "not enough memory\n");
		advfs_t64_close(t);
	}
	return rc;
}

int
advfs_t64_log_show(advfs_dom_t *dom, FILE *out, const char *pre,
    const advfs_t64_watch_t *watch, advfs_t64_replay_t *res)
{
	advfs_t64_t t;
	uint32_t i;
	int rc;

	memset(&t, 0, sizeof(t));
	memset(res, 0, sizeof(*res));
	t.dom = dom;
	t.log = out;
	t.pre = pre;
	rc = vols_identify(&t);
	for (i = 0; i < dom->nvol && rc == ADVFS_E_OK; i++)
		rc = vol_maps(&t, &dom->vol[i]);
	if (rc == ADVFS_E_OK) {
		res->version = t.version;
		log_state(&t, &res->crash, &res->need);
		rc = advfs_t64_replay(&t, watch, res);
		if (rc != ADVFS_E_NOMEM && res->why != NULL)
			rc = ADVFS_E_OK;
	}
	/* These are only for their messages.  They need what is in the log, if
	 * a recovery takes it, as in log_apply(). */
	if (rc == ADVFS_E_OK && (!res->need || (!res->crash &&
	    (res->cut || res->torn))))
		advfs_t64_replay_free(&t);
	for (i = 0; i < dom->nvol && rc == ADVFS_E_OK; i++)
		rc = vol_maps(&t, &dom->vol[i]);
	if (rc == ADVFS_E_OK) {
		ids_compare(&t);
		(void)setdir_find(&t, &t.setdir, &rc);
	}
	res->nbad = t.nbad;
	if (rc == ADVFS_E_NOMEM)
		fprintf(stderr, "not enough memory\n");
	advfs_t64_close(&t);
	return rc;
}

void
advfs_t64_close(advfs_t64_t *t)
{
	uint32_t i;

	for (i = 0; i < t->nset; i++) {
		advfs_map_free(&t->set[i].tagdir);
		advfs_file_close(&t->set[i].frags);
	}
	advfs_map_free(&t->setdir);
	advfs_t64_replay_free(t);
	free(t->set);
	free(t->home);
	free(t->cut);
	free(t->shared);
	memset(t, 0, sizeof(*t));
}
