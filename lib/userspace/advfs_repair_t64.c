/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_repair_t64.c -- the safe repairs of a domain made by Tru64 UNIX.
 *
 * Only what the rest of the domain tells as well is written: which mcells, tags
 * and blocks are free, and how many of them there are.  Free mcells and blocks
 * that are in no list come back only if the check has found no other error, as
 * a damaged file could have them.
 *
 * The files in the list of deleted ones are finished, as Tru64 and the module
 * do it at a mount: their mcells and blocks are free then, and so is the tag.
 * The mcells and tags go to the front of the lists, as there.
 *
 * All of it is done in memory, see advfs_t64_change().
 */

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/ods_tru64.h"
#include "advfs/advfs_errno.h"
#include "advfs_check_t64.h"

struct fix {
	struct t64_ck	*ck;
	advfs_t64_t	*t;
	advfs_t64_t	*w;		/* gets the changes, can be another one
					 * of the same domain */
	advfs_t64_fixed_t *res;
	uint32_t	 vd;
	bool		 v4;
	uint32_t	 first;		/* the page with the heads of the
					 * lists */
	/* The BMT */
	const advfs_map_t *map;
	uint32_t	 npages;
	advfs_bmt_page_t *pg;
};

static const advfs_tag_t root_set = { ADVFS_W32(ROOT_SET), 0 };

/* The tag of a reserved file of the volume */
static advfs_tag_t
rsvd_tag(const struct fix *fx, uint32_t cell)
{
	advfs_tag_t tag;

	tag.num = ADVFS_W32(0U - (fx->vd * ADVFS_T64_RSVD_TAGS + cell));
	tag.seq = 0;
	return tag;
}

/* ------------------------------------------------------------------ */
/* Mcells                                                             */
/* ------------------------------------------------------------------ */

static advfs_mcell_t *
cell_of(const struct fix *fx, const advfs_cell_ref_t *c)
{
	return c->vd == fx->vd && c->page >= fx->first &&
	    c->page < fx->npages && c->cell < ADVFS_BSPG_CELLS ?
	    &fx->pg[c->page].bsMCA[c->cell] : NULL;
}

/* head: the page has the heads of the lists in its first mcell */
static bool
cell_free(const advfs_bmt_page_t *pg, uint32_t cell, bool head)
{
	const advfs_mcell_t *mc = &pg->bsMCA[cell];

	return mc->tag.num == 0 && mc->bfSetTag.num == 0 &&
	    (!head || cell != 0);
}

/* As t64_free_mcell() of the module */
static void
cell_give(struct fix *fx, uint32_t page, uint32_t cell)
{
	advfs_bmt_page_t *pg = &fx->pg[page];
	advfs_mcell_t *mc = &pg->bsMCA[cell];

	mc->nextMCId = pg->nextfreeMCId;
	mc->nextVdIndex = 0;
	mc->linkSegment = 0;
	memset(&mc->tag, 0, sizeof(mc->tag));
	memset(&mc->bfSetTag, 0, sizeof(mc->bfSetTag));
	memset(mc->bsMR0, 0, 4);
	mc->bsMR0[0] = 4;
	pg->nextfreeMCId.page = page & 0x7ffffffU;
	pg->nextfreeMCId.cell = cell & 0x1fU;
	pg->freeMcellCnt = ADVFS_W32(ADVFS_R32(pg->freeMcellCnt) + 1U);
}

/* The free mcells of a page: those of the list stay in its order */
static void
cells_list(advfs_bmt_page_t *pg, uint32_t page, bool head)
{
	bool seen[ADVFS_BSPG_CELLS] = { false };
	advfs_mcell_id_t c = pg->nextfreeMCId, *link = &pg->nextfreeMCId;
	uint32_t i, n = 0;

	while (!advfs_t64_nil(&c) && c.page == page &&
	    c.cell < ADVFS_BSPG_CELLS && !seen[c.cell] &&
	    cell_free(pg, c.cell, head)) {
		seen[c.cell] = true;
		n++;
		link = &pg->bsMCA[c.cell].nextMCId;
		c = *link;
	}
	memset(link, 0, sizeof(*link));
	for (i = ADVFS_BSPG_CELLS; i-- > 0; ) {
		if (seen[i] || !cell_free(pg, i, head))
			continue;
		pg->bsMCA[i].nextMCId = pg->nextfreeMCId;
		pg->nextfreeMCId.page = page & 0x7ffffffU;
		pg->nextfreeMCId.cell = i & 0x1fU;
		n++;
	}
	pg->freeMcellCnt = ADVFS_W32(n);
}

/* The list of the pages with free mcells */
static int
pages_list(struct fix *fx)
{
	const uint32_t end = ADVFS_W32(fx->v4 ? NONE : 0);
	advfs_mcell_t *mc = &fx->pg[fx->first].bsMCA[0];
	uint32_t p, last = NONE, head, next;
	const void *rec;
	uint8_t *at;
	uint8_t *seen;

	rec = advfs_rec_find(mc, ADVFS_T64_FREE_LIST, sizeof(head), NULL);
	if (rec == NULL)
		return ADVFS_E_CORRUPT;
	at = mc->bsMR0 + ((const uint8_t *)rec - mc->bsMR0);
	memcpy(&head, at, sizeof(head));
	seen = calloc(fx->npages, 1);
	if (seen == NULL)
		return ADVFS_E_NOMEM;
	/* `last' is the last page that stays in the list */
	for (next = head; next != end; ) {
		p = ADVFS_R32(next);
		if (p < fx->first || p >= fx->npages || seen[p])
			break;
		seen[p] = 1;		/* also a full one can lead to itself */
		next = fx->pg[p].nextFreePg;
		if (fx->pg[p].freeMcellCnt == 0)
			continue;
		if (last == NONE)
			head = ADVFS_W32(p);
		else
			fx->pg[last].nextFreePg = ADVFS_W32(p);
		last = p;
	}
	if (last == NONE)
		head = end;
	else
		fx->pg[last].nextFreePg = end;
	for (p = fx->npages; p-- > fx->first; ) {
		if (seen[p] || fx->pg[p].freeMcellCnt == 0)
			continue;
		fx->pg[p].nextFreePg = head;
		head = ADVFS_W32(p);
	}
	memcpy(at, &head, sizeof(head));
	/* Tru64 leaves what was there in a page that is in no list, but it is
	 * never such a page */
	for (p = fx->first; p < fx->npages; p++) {
		next = ADVFS_R32(fx->pg[p].nextFreePg);
		if (next >= fx->npages && (!fx->v4 || next != NONE))
			fx->pg[p].nextFreePg = end;
	}
	free(seen);
	return ADVFS_E_OK;
}

static int
bmt_load(struct fix *fx)
{
	uint32_t p;
	int rc;

	if (fx->npages <= fx->first)
		return ADVFS_E_CORRUPT;
	fx->pg = malloc((size_t)fx->npages * sizeof(*fx->pg));
	if (fx->pg == NULL)
		return ADVFS_E_NOMEM;
	for (p = 0; p < fx->npages; p++) {
		rc = advfs_t64_page(fx->t, fx->map, p, &fx->pg[p]);
		if (rc != ADVFS_E_OK)
			return rc;
	}
	return ADVFS_E_OK;
}

static int
bmt_store(struct fix *fx)
{
	const advfs_tag_t tag = rsvd_tag(fx, fx->v4 ? ADVFS_T64_CELL_BMT :
	    ADVFS_T64_CELL_RBMT);
	advfs_bmt_page_t old;
	uint32_t p;
	int rc = ADVFS_E_OK;

	for (p = fx->first; p < fx->npages && rc == ADVFS_E_OK; p++) {
		rc = advfs_t64_page(fx->t, fx->map, p, &old);
		if (rc == ADVFS_E_OK && memcmp(&old, &fx->pg[p],
		    sizeof(old)) != 0)
			rc = advfs_t64_change(fx->w, &root_set, &tag, fx->map,
			    p, &fx->pg[p]);
	}
	return rc;
}

/* ------------------------------------------------------------------ */
/* Tags                                                               */
/* ------------------------------------------------------------------ */

/* The last user of a deleted file is gone.  Its tag was released with the last
 * name; the file that it goes to next gets another sequence number. */
static int
tag_give(struct fix *fx, const advfs_t64_set_t *s, uint32_t set_seq,
    const advfs_mcell_t *mc, const advfs_cell_ref_t *c)
{
	const uint32_t num = ADVFS_R32(mc->tag.num);
	const uint32_t page = num / ADVFS_TD_TAGS_PG;
	const uint32_t i = num % ADVFS_TD_TAGS_PG;
	advfs_tag_t set, tag;
	advfs_tag_record_t *r;
	advfs_tdir_pg_t td;
	uint32_t seq;

	if (page >= s->src.td_pages || (page == 0 && i == 0) ||
	    advfs_t64_page(fx->t, &s->tagdir, page, &td) != ADVFS_E_OK)
		return ADVFS_E_OK;
	r = &td.tMapA[i];
	seq = ADVFS_R16(r->u.inuse.seqNo);
	/* Tru64 also has files here whose tag is free already, or whose blocks
	 * are only a part that was cut off */
	if ((seq & ADVFS_TD_IN_USE) || (seq | ADVFS_TD_IN_USE) !=
	    ADVFS_R32(mc->tag.seq) || ADVFS_R16(r->u.inuse.vdIndex) != c->vd ||
	    r->u.inuse.bfMCId.page != c->page ||
	    r->u.inuse.bfMCId.cell != c->cell)
		return ADVFS_E_OK;
	r->u.inuse.seqNo = ADVFS_W16((uint16_t)(seq + 1U));
	if (seq + 1U < ADVFS_TD_DEAD_SLOT) {
		r->u.free_slot.nextFreeMap =
		    ADVFS_W32(ADVFS_R16(td.tpPgHdr.nextFreeMap));
		td.tpPgHdr.nextFreeMap = ADVFS_W16((uint16_t)(i + 1U));
	}
	/* The rest is counted in tags_fix() */
	set = root_set;
	tag.num = ADVFS_W32(s->tag);
	tag.seq = ADVFS_W32(set_seq);
	return advfs_t64_change(fx->w, &set, &tag, &s->tagdir, page, &td);
}

/* Whether a tag that is not in use still counts, see tag_goes() of the check */
static bool
tag_waits(const struct fix *fx, uint32_t set, uint32_t num,
    const advfs_tag_record_t *r)
{
	const advfs_cell_ref_t c = { ADVFS_R16(r->u.inuse.vdIndex),
	    r->u.inuse.bfMCId.page, r->u.inuse.bfMCId.cell };
	const struct t64_cellst *st = advfs_t64_cell_at(fx->ck, false, &c);
	const advfs_mcell_t *mc = cell_of(fx, &c);

	return st != NULL && mc != NULL && (st->flags & C_DEL) != 0 &&
	    ADVFS_R32(mc->tag.num) == num &&
	    ADVFS_R32(mc->bfSetTag.num) == set && ADVFS_R32(mc->tag.seq) ==
	    (ADVFS_R16(r->u.inuse.seqNo) | ADVFS_TD_IN_USE);
}

/* The numbers and the list of a page.  Returns how many tags are free. */
static uint32_t
tags_list(const struct fix *fx, uint32_t set, uint32_t page,
    advfs_tdir_pg_t *td)
{
	bool idle[ADVFS_TD_TAGS_PG] = { false }, listed;
	uint32_t i, next, seq, nused = 0, ndead = 0, nfree = 0;
	uint32_t prev = 0;

	for (i = page == 0 ? 1U : 0U; i < ADVFS_TD_TAGS_PG; i++) {
		seq = ADVFS_R16(td->tMapA[i].u.inuse.seqNo);
		if ((seq & ADVFS_TD_IN_USE) || tag_waits(fx, set, page *
		    ADVFS_TD_TAGS_PG + i, &td->tMapA[i]))
			nused++;
		else if (seq == ADVFS_TD_DEAD_SLOT)
			ndead++;
		else
			idle[i] = true;
		nfree += idle[i];
	}
	td->tpPgHdr.currPage = ADVFS_W32(page);
	td->tpPgHdr.numAllocTMaps = ADVFS_W16((uint16_t)nused);
	td->tpPgHdr.numDeadTMaps = ADVFS_W16((uint16_t)ndead);
	for (next = ADVFS_R16(td->tpPgHdr.nextFreeMap); next != 0 &&
	    next <= ADVFS_TD_TAGS_PG && idle[next - 1U]; next =
	    ADVFS_R32(td->tMapA[next - 1U].u.free_slot.nextFreeMap)) {
		idle[next - 1U] = false;
		prev = next;
	}
	listed = next == 0;
	if (!listed && prev == 0)
		td->tpPgHdr.nextFreeMap = 0;
	else if (!listed)
		td->tMapA[prev - 1U].u.free_slot.nextFreeMap = 0;
	for (i = ADVFS_TD_TAGS_PG; i-- > 0; ) {
		if (!idle[i])
			continue;
		td->tMapA[i].u.free_slot.nextFreeMap =
		    ADVFS_W32(ADVFS_R16(td->tpPgHdr.nextFreeMap));
		td->tpPgHdr.nextFreeMap = ADVFS_W16((uint16_t)(i + 1U));
	}
	return nfree;
}

/* A tag directory: the numbers and lists of its pages, and the list of those
 * that have free tags */
static int
tags_fix(struct fix *fx, const advfs_tag_t *set_tag, const advfs_tag_t *tag,
    uint32_t set, const advfs_map_t *map)
{
	const uint32_t npages = advfs_t64_tag_pages(fx->t, map);
	advfs_tdir_pg_t *td, old;
	uint32_t head, last = NONE, next, p, *nfree;
	uint8_t *seen;
	int rc = ADVFS_E_OK;

	if (npages == 0)
		return ADVFS_E_CORRUPT;
	td = malloc((size_t)npages * sizeof(*td));
	nfree = calloc(npages, sizeof(*nfree));
	seen = calloc(npages, 1);
	if (td == NULL || nfree == NULL || seen == NULL)
		rc = ADVFS_E_NOMEM;
	for (p = 0; p < npages && rc == ADVFS_E_OK; p++) {
		rc = advfs_t64_page(fx->t, map, p, &td[p]);
		if (rc == ADVFS_E_OK)
			nfree[p] = tags_list(fx, set, p, &td[p]);
	}
	if (rc != ADVFS_E_OK)
		goto out;
	head = td[0].tMapA[0].u.anchor.freeListHead;
	for (next = head; next != 0; ) {
		p = ADVFS_R32(next) - 1U;
		if (p >= npages || seen[p])
			break;
		next = td[p].tpPgHdr.nextFreePage;
		seen[p] = 1;
		if (nfree[p] == 0)
			continue;
		if (last == NONE)
			head = ADVFS_W32(p + 1U);
		else
			td[last].tpPgHdr.nextFreePage = ADVFS_W32(p + 1U);
		last = p;
	}
	if (last == NONE)
		head = 0;
	else
		td[last].tpPgHdr.nextFreePage = 0;
	for (p = npages; p-- > 0; ) {
		if (seen[p] || nfree[p] == 0)
			continue;
		td[p].tpPgHdr.nextFreePage = head;
		head = ADVFS_W32(p + 1U);
	}
	td[0].tMapA[0].u.anchor.freeListHead = head;
	for (p = 0; p < npages && rc == ADVFS_E_OK; p++) {
		rc = advfs_t64_page(fx->t, map, p, &old);
		if (rc == ADVFS_E_OK && memcmp(&old, &td[p], sizeof(old)) != 0)
			rc = advfs_t64_change(fx->w, set_tag, tag, map, p,
			    &td[p]);
	}
out:
	free(td);
	free(nfree);
	free(seen);
	return rc;
}

/* The sequence number of the tag of a fileset */
static bool
set_seq(const struct fix *fx, uint32_t set, uint32_t *seq)
{
	advfs_cell_ref_t c;
	advfs_tag_t tag;

	if (advfs_t64_tag(fx->t, &fx->t->setdir, fx->ck->setdir_pages, set,
	    &tag, &c) != ADVFS_E_OK)
		return false;
	*seq = tag.seq;
	return true;
}

/* ------------------------------------------------------------------ */
/* Files that are being deleted                                       */
/* ------------------------------------------------------------------ */

/*
 * Whether all that the file has can be freed.  Not known is what becomes of a
 * frag, of the index of a directory and of stripes, so Tru64 has to do it.  The
 * module leaves these, too.
 */
static bool
can_finish(const struct fix *fx, const advfs_cell_ref_t *c)
{
	advfs_cell_ref_t at = *c;
	const advfs_t64_xtnts_t *xr;
	const advfs_t64_stat_t *st;
	const advfs_mcell_t *mc;

	do {
		mc = cell_of(fx, &at);
		if (mc == NULL)
			return false;
		xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
		if (xr != NULL && ADVFS_R32(xr->type) != ADVFS_BSXMT_APPEND)
			return false;
		st = advfs_rec_find(mc, ADVFS_BMTR_FS_STAT, sizeof(*st), NULL);
		if ((st != NULL && st->fragType != 0) ||
		    advfs_rec_find(mc, ADVFS_T64_DIR_INDEX, 0, NULL) != NULL ||
		    advfs_rec_find(mc, ADVFS_T64_INDEX_FILE, 0, NULL) != NULL)
			return false;
	} while (advfs_t64_next(mc, &at));
	return true;
}

/* Free the mcells of a chain, which the check has gone along.  The one of
 * *keep comes last. */
static int
chain_give(struct fix *fx, advfs_cell_ref_t c, const advfs_cell_ref_t *keep)
{
	advfs_cell_ref_t next = c;
	const struct t64_cellst *st;
	const advfs_mcell_t *mc;
	bool more;

	do {
		c = next;
		mc = cell_of(fx, &c);
		st = advfs_t64_cell_at(fx->ck, false, &c);
		if (mc == NULL || st == NULL || (st->flags & C_SEEN) == 0 ||
		    mc->tag.num == 0)
			return ADVFS_E_CORRUPT;
		more = advfs_t64_next(mc, &next);
		if (c.page != keep->page || c.cell != keep->cell)
			cell_give(fx, c.page, c.cell);
	} while (more);
	return ADVFS_E_OK;
}

static int
file_finish(struct fix *fx, const advfs_t64_set_t *s, uint32_t seq,
    const advfs_cell_ref_t *c)
{
	const advfs_mcell_t *mc = cell_of(fx, c);
	const advfs_t64_xtnts_t *xr;
	advfs_cell_ref_t x;
	int rc;

	xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (xr == NULL)
		return ADVFS_E_CORRUPT;
	x.vd = ADVFS_R32(xr->chainVdIndex);
	x.page = xr->chainMCId.page;
	x.cell = xr->chainMCId.cell;
	/* It needs what the first mcell says */
	rc = tag_give(fx, s, seq, mc, c);
	if (rc == ADVFS_E_OK)
		rc = chain_give(fx, *c, c);
	if (rc == ADVFS_E_OK && x.vd != 0)
		rc = chain_give(fx, x, c);
	if (rc == ADVFS_E_OK)
		cell_give(fx, c->page, c->cell);
	return rc;
}

/* The links of a file in the list: the next one and the one before */
static advfs_mcell_id_t *
del_links(const struct fix *fx, const advfs_mcell_id_t *id)
{
	const advfs_cell_ref_t c = { fx->vd, id->page, id->cell };
	advfs_mcell_t *mc = cell_of(fx, &c);
	const advfs_t64_xtnts_t *xr;

	xr = mc == NULL ? NULL : advfs_rec_find(mc, ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	return xr == NULL ? NULL : (advfs_mcell_id_t *)(void *)(mc->bsMR0 +
	    ((const uint8_t *)&xr->delLink[0] - mc->bsMR0));
}

/* The quotas do not count this file any more */
static void
del_gone(const struct fix *fx, const advfs_cell_ref_t *c)
{
	struct t64_del *d;
	uint32_t i;

	for (i = 0; i < fx->ck->ndel; i++) {
		d = &fx->ck->del[i];
		if (d->cell.vd == c->vd && d->cell.page == c->page &&
		    d->cell.cell == c->cell)
			d->gone = true;
	}
}

/* The list was good when it was checked */
static int
deleted_finish(struct fix *fx)
{
	advfs_mcell_t *mc = &fx->pg[fx->first].bsMCA[0];
	advfs_mcell_id_t *head, *link, *l, id, before, next;
	advfs_cell_ref_t c = { fx->vd, 0, 0 };
	const advfs_t64_set_t *s;
	const void *rec;
	uint32_t seq;
	int rc;

	rec = advfs_rec_find(mc, ADVFS_T64_DEL_LIST, 2U * sizeof(*head), NULL);
	if (rec == NULL)
		return ADVFS_E_CORRUPT;
	head = link = (advfs_mcell_id_t *)(void *)(mc->bsMR0 +
	    ((const uint8_t *)rec - mc->bsMR0));
	memset(&before, 0, sizeof(before));
	for (id = *head; !advfs_t64_nil(&id); id = next) {
		l = del_links(fx, &id);
		if (l == NULL)
			return ADVFS_E_CORRUPT;
		next = l[0];
		c.page = id.page;
		c.cell = id.cell;
		s = advfs_t64_set_of(fx->ck,
		    ADVFS_R32(cell_of(fx, &c)->bfSetTag.num));
		if (s == NULL || s->cell.vd == 0 || !set_seq(fx, s->tag,
		    &seq) || !can_finish(fx, &c)) {
			fx->res->left++;
			/* Only if one in front of it has gone */
			if (memcmp(&l[1], &before, sizeof(before)) != 0 &&
			    fx->res->files > 0)
				l[1] = before;
			before = id;
			link = l;
			continue;
		}
		rc = file_finish(fx, s, seq, &c);
		if (rc != ADVFS_E_OK)
			return rc;
		*link = next;
		fx->res->files++;
		del_gone(fx, &c);
	}
	return ADVFS_E_OK;
}

/* Mcells in use that no file has.  The check has reported those that can be the
 * start of a file as an error, and those of a fileset that is being deleted are
 * for Tru64. */
static void
leaks_give(struct fix *fx)
{
	const struct t64_cellst *st;
	advfs_cell_ref_t c;

	c.vd = fx->vd;
	for (c.page = fx->first; c.page < fx->npages; c.page++) {
		for (c.cell = 0; c.cell < ADVFS_BSPG_CELLS; c.cell++) {
			st = advfs_t64_cell_at(fx->ck, false, &c);
			if (st == NULL || (st->flags & (C_USED | C_SEEN |
			    C_PRIM)) != C_USED || (c.page == fx->first &&
			    c.cell == 0) || (st->set != ROOT_SET &&
			    advfs_t64_set_of(fx->ck, st->set) == NULL))
				continue;
			cell_give(fx, c.page, c.cell);
		}
	}
}

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

/* Behind the end of the volume the bitmap can have anything */
static int
bitmap_fix(struct fix *fx)
{
	const advfs_cell_ref_t c = { fx->vd, 0, ADVFS_T64_CELL_SBM };
	const advfs_tag_t tag = rsvd_tag(fx, ADVFS_T64_CELL_SBM);
	uint64_t nbits, at, freed = 0;
	advfs_sbm_page_t pg, old;
	uint32_t p, i, x, blks;
	uint8_t *used;
	advfs_map_t map;
	uint32_t m;
	int rc;

	rc = advfs_t64_used(fx->t, &used, &nbits, &blks);
	if (rc != ADVFS_E_OK)
		return rc;
	rc = advfs_t64_map(fx->t, true, &c, &map);
	if (rc == ADVFS_E_OK && map.err != ADVFS_MAP_OK)
		rc = ADVFS_E_CORRUPT;
	for (p = 0; rc == ADVFS_E_OK && p < map.npages; p++) {
		rc = advfs_t64_page(fx->t, &map, p, &pg);
		if (rc != ADVFS_E_OK)
			break;
		old = pg;
		for (i = 0; i < ADVFS_SBM_BITS; i++) {
			at = (uint64_t)p * ADVFS_SBM_BITS + i;
			if (at >= nbits)
				break;
			m = ADVFS_W32(1U << (i % 32U));
			if (used[at / 8U] >> (at % 8U) & 1U) {
				pg.map[i / 32U] |= m;
				continue;
			}
			freed += (pg.map[i / 32U] & m) != 0;
			pg.map[i / 32U] &= ~m;
		}
		for (i = 0, x = 0; i < ADVFS_SBM_BITS / 32U; i++)
			x ^= pg.map[i];
		pg.xor_val = x;
		if (memcmp(&old, &pg, sizeof(pg)) != 0)
			rc = advfs_t64_change(fx->w, &root_set, &tag, &map, p,
			    &pg);
	}
	fx->res->kb += freed * blks / 2U;
	advfs_map_free(&map);
	free(used);
	return rc;
}

int
advfs_t64_blocks_give(advfs_t64_t *w, const struct t64_ck *ck,
    const advfs_map_t *file)
{
	const uint32_t vd = ck->t.dom->vol[0].vd;
	const uint32_t blks = advfs_t64_bit_blks(&ck->t);
	const advfs_cell_ref_t c = { vd, 0, ADVFS_T64_CELL_SBM };
	uint64_t at, end;
	advfs_sbm_page_t pg;
	uint32_t i, k, m, p;
	advfs_map_t map;
	advfs_tag_t tag;
	int rc;

	tag.num = ADVFS_W32(0U - (vd * ADVFS_T64_RSVD_TAGS +
	    ADVFS_T64_CELL_SBM));
	tag.seq = 0;
	rc = advfs_t64_map(&ck->t, true, &c, &map);
	if (rc == ADVFS_E_OK && map.err != ADVFS_MAP_OK)
		rc = ADVFS_E_CORRUPT;
	for (i = 0; i < file->nrun && rc == ADVFS_E_OK; i++) {
		if (file->run[i].blk == ADVFS_XTNT_TERM)
			continue;
		at = file->run[i].blk / blks;
		end = at + (uint64_t)file->run[i].cnt * ADVFS_T64_PG_BLKS /
		    blks;
		while (at < end && rc == ADVFS_E_OK) {
			p = (uint32_t)(at / ADVFS_SBM_BITS);
			rc = advfs_t64_page(&ck->t, &map, p, &pg);
			for (; rc == ADVFS_E_OK && at < end &&
			    at / ADVFS_SBM_BITS == p; at++) {
				k = (uint32_t)(at % ADVFS_SBM_BITS);
				m = ADVFS_W32(1U << (k % 32U)) &
				    pg.map[k / 32U];
				pg.map[k / 32U] ^= m;
				pg.xor_val ^= m;
			}
			if (rc == ADVFS_E_OK)
				rc = advfs_t64_change(w, &root_set, &tag, &map,
				    p, &pg);
		}
	}
	advfs_map_free(&map);
	return rc;
}

/* ------------------------------------------------------------------ */
/* Quotas                                                             */
/* ------------------------------------------------------------------ */

struct quota_file {
	advfs_tag_t	 set, tag;
	advfs_map_t	 map;
};

/* Write a part of a quota file, which can be in two of its pages */
static int
quota_put(struct fix *fx, const struct quota_file *qf, uint64_t at,
    const void *val, uint32_t len)
{
	const uint8_t *from = val;
	uint8_t pg[ADVFS_PGSZ];
	uint32_t page, off, n;
	int rc = ADVFS_E_OK;

	for (; len > 0 && rc == ADVFS_E_OK; at += n, from += n, len -= n) {
		page = (uint32_t)(at / ADVFS_PGSZ);
		off = (uint32_t)(at % ADVFS_PGSZ);
		n = len < ADVFS_PGSZ - off ? len : ADVFS_PGSZ - off;
		rc = advfs_t64_page(fx->t, &qf->map, page, pg);
		if (rc != ADVFS_E_OK)
			break;
		memcpy(pg + off, from, n);
		rc = advfs_t64_change(fx->w, &qf->set, &qf->tag, &qf->map,
		    page, pg);
	}
	return rc;
}

static bool
page_there(const advfs_map_t *map, uint64_t page)
{
	uint32_t i;

	for (i = 0; i < map->nrun; i++) {
		if (page >= map->run[i].page &&
		    page - map->run[i].page < map->run[i].cnt)
			return true;
	}
	return false;
}

/* Count the deleted files that stay as well.  If it is not known what one of
 * them has, only those that are gone are taken off. */
static void
quota_dels(const struct t64_ck *ck, struct t64_quota *q)
{
	const struct t64_del *d;
	uint64_t gone_blks = 0;
	uint32_t i, gone = 0;
	bool unsure = false;

	for (i = 0; i < ck->ndel; i++) {
		d = &ck->del[i];
		if (d->set != q->set || (q->group ? d->gid : d->uid) != q->id)
			continue;
		if (d->gone) {
			gone++;
			gone_blks += d->blks;
		} else {
			unsure |= d->unsure;
			q->files++;
			q->blks += d->blks;
		}
	}
	if (unsure) {
		q->files = q->says_files < gone ? 0 : q->says_files - gone;
		q->blks = q->says_blks < gone_blks ? 0 :
		    q->says_blks - gone_blks;
	}
}

/* Only the use, not the limits.  An entry whose page has no blocks yet is made
 * when Tru64 needs it. */
static int
quota_fix(struct fix *fx, const struct t64_quota *q)
{
	const uint32_t size = fx->v4 ? sizeof(advfs_t64_dqblk_t) :
	    sizeof(advfs_t64_dqblk_v3_t);
	const uint64_t at = (uint64_t)q->id * size;
	const uint64_t blks = ADVFS_W64(q->blks);
	const uint32_t low = ADVFS_W32((uint32_t)q->blks);
	const uint32_t files = ADVFS_W32(q->files);
	struct quota_file qf;
	uint32_t seq;
	int rc;

	if ((!fx->v4 && q->blks > UINT32_MAX) || !set_seq(fx, q->set, &seq))
		return ADVFS_E_OK;
	qf.set.num = ADVFS_W32(q->set);
	qf.set.seq = ADVFS_W32(seq);
	qf.tag.num = ADVFS_W32(q->num);
	qf.tag.seq = ADVFS_W32(q->seq);
	rc = advfs_t64_map(fx->t, false, &q->cell, &qf.map);
	if (rc != ADVFS_E_OK)
		return rc;
	if (qf.map.err == ADVFS_MAP_OK && page_there(&qf.map, at /
	    ADVFS_PGSZ) && page_there(&qf.map, (at + size - 1U) /
	    ADVFS_PGSZ)) {
		rc = fx->v4 ? quota_put(fx, &qf, at + offsetof(
		    advfs_t64_dqblk_t, curblocks), &blks, sizeof(blks)) :
		    quota_put(fx, &qf, at + offsetof(advfs_t64_dqblk_v3_t,
		    curblocks), &low, sizeof(low));
		if (rc == ADVFS_E_OK)
			rc = quota_put(fx, &qf, at + (fx->v4 ?
			    offsetof(advfs_t64_dqblk_t, curinodes) :
			    offsetof(advfs_t64_dqblk_v3_t, curinodes)),
			    &files, sizeof(files));
	}
	advfs_map_free(&qf.map);
	return rc;
}

/* ------------------------------------------------------------------ */

/* The free mcells of the pages for the reserved files: the RBMT, or before
 * version 4 the first page of the BMT.  These pages are in no list. */
static int
rsvd_lists(struct fix *fx, const advfs_volume_t *v)
{
	const advfs_map_t *map = fx->v4 ? &v->rsv[ADVFS_RSV_RBMT] : fx->map;
	const uint32_t n = fx->v4 ? fx->ck->rbmt[0].npages : fx->first;
	const advfs_tag_t tag = rsvd_tag(fx, ADVFS_T64_CELL_RBMT);
	advfs_bmt_page_t pg, old;
	uint32_t p;
	int rc = ADVFS_E_OK;

	for (p = 0; p < n && rc == ADVFS_E_OK; p++) {
		rc = advfs_t64_page(fx->t, map, p, &old);
		if (rc != ADVFS_E_OK)
			break;
		pg = old;
		cells_list(&pg, p, false);
		pg.nextFreePg = 0;
		if (memcmp(&old, &pg, sizeof(pg)) != 0)
			rc = advfs_t64_change(fx->w, &root_set, &tag, map, p,
			    &pg);
	}
	return rc;
}

/* What can be counted again, the leaks and the deletions */
static int
safe_repairs(advfs_t64_t *w, advfs_t64_t *t, advfs_t64_fixed_t *res)
{
	const advfs_tag_t setdir = { ADVFS_W32(0U - (ADVFS_T64_RSVD_TAGS +
	    ADVFS_T64_CELL_SETDIR)), 0 };
	const advfs_volume_t *v = &t->dom->vol[0];
	const advfs_t64_set_t *s;
	advfs_tag_t tag;
	struct fix fx;
	uint32_t i, p, seq;
	int rc;

	memset(&fx, 0, sizeof(fx));
	fx.ck = t->ck;
	fx.t = t;
	fx.w = w;
	fx.res = res;
	fx.vd = v->vd;
	fx.v4 = t->version >= ADVFS_T64_RBMT_VERSION;
	fx.first = fx.v4 ? 0 : 1U;
	fx.map = &v->rsv[ADVFS_RSV_BMT];
	fx.npages = t->ck->bmt[0].npages;
	rc = bmt_load(&fx);
	/* In good lists the freed ones come to the front */
	for (p = fx.first; p < fx.npages && rc == ADVFS_E_OK; p++)
		cells_list(&fx.pg[p], p, p == fx.first);
	if (rc == ADVFS_E_OK)
		rc = deleted_finish(&fx);
	if (rc == ADVFS_E_OK)
		leaks_give(&fx);
	if (rc == ADVFS_E_OK)
		rc = pages_list(&fx);
	if (rc == ADVFS_E_OK)
		rc = bmt_store(&fx);
	if (rc == ADVFS_E_OK)
		rc = rsvd_lists(&fx, v);
	if (rc == ADVFS_E_OK)
		rc = tags_fix(&fx, &root_set, &setdir, ROOT_SET, &t->setdir);
	for (i = 0; i < t->nset && rc == ADVFS_E_OK; i++) {
		s = &t->set[i];
		if (s->cell.vd == 0 || !set_seq(&fx, s->tag, &seq))
			continue;
		tag.num = ADVFS_W32(s->tag);
		tag.seq = ADVFS_W32(seq);
		rc = tags_fix(&fx, &root_set, &tag, s->tag, &s->tagdir);
	}
	if (rc == ADVFS_E_OK)
		rc = bitmap_fix(&fx);
	for (i = 0; i < t->ck->nquota && rc == ADVFS_E_OK; i++) {
		quota_dels(t->ck, &t->ck->quota[i]);
		rc = quota_fix(&fx, &t->ck->quota[i]);
	}
	if (rc == ADVFS_E_OK)
		res->pages = advfs_t64_change_pages(w);
	free(fx.pg);
	return rc;
}

#define MAX_ROUNDS	32U

struct round {
	advfs_t64_t	*w;
	advfs_t64_fixed_t *res;
	bool		 more;		/* there was something in the names */
	int		 rc;
};

/* The names first, as the rest needs a check without errors in them */
static void
round_one(void *arg, advfs_t64_t *t)
{
	struct round *r = arg;
	const advfs_check_res_t *cr = t->ck->res;

	r->more = cr->nname > 0;
	if (cr->nunsafe > 0 || cr->nio > 0)
		r->rc = ADVFS_E_CORRUPT;
	else if (r->more)
		r->rc = advfs_t64_cure(r->w, t->ck, r->res);
	else
		r->rc = safe_repairs(r->w, t, r->res);
}

int
advfs_t64_repair(advfs_t64_t *t, advfs_t64_fixed_t *res)
{
	struct round r = { t, res, false, ADVFS_E_OK };
	const bool no_log = t->dom->no_log;
	advfs_check_res_t cr;
	uint32_t i;
	FILE *none;

	memset(res, 0, sizeof(*res));
	if (t->dom->nvol != 1U || t->ck == NULL || t->dom->vol[0].vd != 1U)
		return ADVFS_E_CORRUPT;
	round_one(&r, t);
	if (r.rc != ADVFS_E_OK || !r.more)
		return r.rc;
	none = fopen("/dev/null", "w");
	if (none == NULL)
		return ADVFS_E_IO;
	t->dom->no_log = true;
	for (i = 0; r.rc == ADVFS_E_OK && r.more; i++) {
		r.rc = ADVFS_E_CORRUPT;		/* if it is not called */
		if (i == MAX_ROUNDS)
			break;
		advfs_t64_check_then(t->dom, none, false, &cr, round_one, &r);
		if (cr.nomem)
			r.rc = ADVFS_E_NOMEM;
	}
	t->dom->no_log = no_log;
	(void)fclose(none);
	return r.rc;
}
