/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_check_t64.c -- check a domain made by Tru64 UNIX.  See advfs_t64.h.
 *
 * advfs_t64_open() has already looked at what leads to the files, and has
 * compared their extents with the storage bitmap.  Here come the tables:
 *  - Each mcell is either in the list of free ones of its page, or in the
 *    chains of just one file.  A file has a chain with its records, and one
 *    with the rest of its extents.
 *  - The tag directories have a list of free tags in each page, and a list of
 *    the pages with free tags.  Each other tag leads to a file.
 *  - Files that are being deleted have no tag any more, but are in a list of
 *    their volume.
 */

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/ods_tru64.h"
#include "advfs/advfs_errno.h"
#include "advfs_check_t64.h"

/* A file, as its tag and its mcells name it */
struct id {
	uint32_t	 set, set_seq, num, seq;
	bool		 rsvd;
};

/* ------------------------------------------------------------------ */
/* Messages                                                           */
/* ------------------------------------------------------------------ */

void
advfs_t64_vproblem(struct t64_ck *ck, enum t64_sev sev, const char *where,
    const char *fmt, va_list ap)
{
	uint32_t i;

	if (sev == LEAK)
		ck->res->nleak++;
	else
		ck->res->nerr++;
	ck->nsafe += sev == SAFE;
	/* The format tells the kind */
	for (i = 0; i < ck->nkinds && ck->kind[i] != fmt; i++)
		continue;
	if (i == ck->nkinds && i < MAX_KINDS) {
		ck->kind[i] = fmt;
		ck->nkinds++;
	}
	if (i < MAX_KINDS && ck->kindcnt[i]++ >= MAX_MSGS && !ck->verbose) {
		if (ck->kindcnt[i] == MAX_MSGS + 1U)
			fprintf(ck->out, "       ... more like this, -v shows "
			    "all\n");
		return;
	}
	fputs(sev == LEAK ? "[LEAK] " : "[ERR]  ", ck->out);
	fputs(where, ck->out);
	vfprintf(ck->out, fmt, ap);
	fputc('\n', ck->out);
}

void
advfs_t64_problem(struct t64_ck *ck, enum t64_sev sev, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	advfs_t64_vproblem(ck, sev, "", fmt, ap);
	va_end(ap);
}

const advfs_t64_set_t *
advfs_t64_set_of(const struct t64_ck *ck, uint32_t tag)
{
	uint32_t i;

	for (i = 0; i < ck->t.nset; i++) {
		if (ck->t.set[i].tag == tag)
			return &ck->t.set[i];
	}
	return NULL;
}

#define NAME_SZ		(4U * ADVFS_BFS_NAME_SZ + 64U)

/* What a file is, for a message */
static const char *
name_of(const struct t64_ck *ck, const struct id *id, char *buf)
{
	static const char *const rsvd[ADVFS_T64_RSVD_TAGS] = {
		"RBMT", "storage bitmap", "directory of the filesets", "log",
		"BMT", "file of the boot blocks",
	};
	const uint32_t neg = 0U - id->num;
	const bool dir = (int32_t)id->set < 0;
	const advfs_t64_set_t *s = advfs_t64_set_of(ck, dir ? id->num : id->set);
	char nm[4U * ADVFS_BFS_NAME_SZ + 8U];

	if (id->rsvd) {
		(void)snprintf(buf, NAME_SZ, "Volume %u: the %s",
		    neg / ADVFS_T64_RSVD_TAGS, ck->rbmt == NULL &&
		    neg % ADVFS_T64_RSVD_TAGS == 0 ? "BMT" :
		    rsvd[neg % ADVFS_T64_RSVD_TAGS]);
		return buf;
	}
	if (s != NULL)
		(void)advfs_name_str(s->name, (uint32_t)strlen(s->name), nm,
		    sizeof(nm));
	if (s != NULL && dir)
		(void)snprintf(buf, NAME_SZ, "Fileset \"%s\": the tag "
		    "directory", nm);
	else if (dir)
		(void)snprintf(buf, NAME_SZ, "Fileset %u: the tag directory",
		    id->num);
	else if (s != NULL)
		(void)snprintf(buf, NAME_SZ, "Fileset \"%s\": tag %u", nm,
		    id->num);
	else
		(void)snprintf(buf, NAME_SZ, "Fileset %u: tag %u", id->set,
		    id->num);
	return buf;
}

const char *
advfs_t64_table_name(const struct t64_ck *ck, const struct t64_table *tb)
{
	return tb->rsvd && ck->rbmt != NULL ? "RBMT" : "BMT";
}

/* ------------------------------------------------------------------ */
/* Pages of mcells                                                    */
/* ------------------------------------------------------------------ */

bool
advfs_t64_nil(const advfs_mcell_id_t *id)
{
	return id->page == 0 && id->cell == 0;
}

/* The list of free mcells of a page */
static void
free_cells(struct t64_ck *ck, const struct t64_table *tb, uint32_t page,
    const advfs_bmt_page_t *pg, bool first)
{
	const char *what = advfs_t64_table_name(ck, tb);
	struct t64_cellst *cell = &tb->cell[(size_t)page * ADVFS_BSPG_CELLS];
	advfs_mcell_id_t c = pg->nextfreeMCId;
	uint32_t n = 0, lost = 0, i;

	while (!advfs_t64_nil(&c)) {
		if (c.page != page || c.cell >= ADVFS_BSPG_CELLS ||
		    (cell[c.cell].flags & (C_USED | C_FREE)) != 0) {
			advfs_t64_problem(ck, SAFE, "Volume %u: the list of free mcells "
			    "of page %u of the %s goes to mcell %u of page "
			    "%u, which %s.", tb->vd, page, what, c.cell,
			    c.page, c.page != page ? "is another page" :
			    c.cell >= ADVFS_BSPG_CELLS ? "does not exist" :
			    (cell[c.cell].flags & C_USED) != 0 ?
			    "is in use" : "was there before");
			break;
		}
		cell[c.cell].flags |= C_FREE;
		n++;
		c = pg->bsMCA[c.cell].nextMCId;
	}
	if (advfs_t64_nil(&c) && n != ADVFS_R32(pg->freeMcellCnt))
		advfs_t64_problem(ck, SAFE, "Volume %u: page %u of the %s has %u free "
		    "mcells in its list, but says %u.", tb->vd, page, what, n,
		    ADVFS_R32(pg->freeMcellCnt));
	for (i = first ? 1U : 0U; i < ADVFS_BSPG_CELLS; i++)
		lost += (cell[i].flags & (C_USED | C_FREE)) == 0;
	if (advfs_t64_nil(&c) && lost > 0)
		advfs_t64_problem(ck, LEAK, "Volume %u: page %u of the %s has %u free "
		    "mcells that are not in its list.", tb->vd, page, what,
		    lost);
}

/* Read all of a table.  first is the page whose first mcell belongs to no
 * file, but has the heads of the lists, or NONE. */
static void
table_load(struct t64_ck *ck, struct t64_table *tb, uint32_t first)
{
	const char *what = advfs_t64_table_name(ck, tb);
	const advfs_mcell_t *mc;
	advfs_bmt_page_t pg;
	struct t64_cellst *c;
	uint32_t page, i, next;
	bool rbmt;

	for (page = 0; page < tb->npages; page++) {
		c = &tb->cell[(size_t)page * ADVFS_BSPG_CELLS];
		if (advfs_t64_page(&ck->t, tb->map, page, &pg) !=
		    ADVFS_E_OK) {
			advfs_t64_problem(ck, ERR, "Volume %u: page %u of the %s cannot "
			    "be read.", tb->vd, page, what);
			for (i = 0; i < ADVFS_BSPG_CELLS; i++)
				c[i].flags = C_LOST;
			continue;
		}
		for (i = 0; i < ADVFS_BSPG_CELLS; i++) {
			mc = &pg.bsMCA[i];
			c[i].set = ADVFS_R32(mc->bfSetTag.num);
			c[i].set_seq = ADVFS_R32(mc->bfSetTag.seq);
			c[i].num = ADVFS_R32(mc->tag.num);
			c[i].seq = ADVFS_R32(mc->tag.seq);
			if (c[i].num != 0 || c[i].set != 0)
				c[i].flags |= C_USED;
			if (advfs_t64_prim(mc))
				c[i].flags |= C_PRIM;
			advfs_t64_check_cell(ck, tb, page, i, mc,
			    page == first && i == 0);
		}
		if (!advfs_t64_bmt_page_ok(&ck->t, &pg, page)) {
			advfs_t64_problem(ck, ERR, "Volume %u: the header of page %u of "
			    "the %s is damaged.", tb->vd, page, what);
			continue;
		}
		/* Tru64 leaves what was there in a page that is in no list */
		next = ADVFS_R32(pg.nextFreePg);
		rbmt = (tb->rsvd && ck->rbmt != NULL) || page < first;
		if (rbmt ? next != 0 : next >= tb->npages &&
		    (ck->rbmt == NULL || next != NONE))
			advfs_t64_problem(ck, SAFE, "Volume %u: page %u of the "
			    "%s leads to page %u for more free mcells, which "
			    "%s.", tb->vd, page, what, next, rbmt ?
			    "this one does not use" : "does not exist");
		free_cells(ck, tb, page, &pg, page == first);
	}
}

/* The list of the pages with free mcells */
static void
free_pages(struct t64_ck *ck, const struct t64_table *tb, uint32_t first)
{
	const uint32_t end = ck->rbmt != NULL ? NONE : 0;
	const advfs_cell_ref_t head = { tb->vd, first, 0 };
	const uint32_t *rec;
	advfs_bmt_page_t pg;
	advfs_mcell_t mc;
	uint8_t *seen;
	uint32_t p, i, n = 0;

	if (advfs_t64_cell(&ck->t, false, &head, &mc) != ADVFS_E_OK)
		return;			/* reported */
	rec = advfs_rec_find(&mc, ADVFS_T64_FREE_LIST, sizeof(*rec), NULL);
	if (rec == NULL) {
		advfs_t64_problem(ck, ERR, "Volume %u: the BMT has no list of pages "
		    "with free mcells.", tb->vd);
		return;
	}
	seen = calloc(tb->npages, 1);
	if (seen == NULL) {
		ck->res->nomem = true;
		return;
	}
	for (p = ADVFS_R32(*rec); p != end; p = ADVFS_R32(pg.nextFreePg)) {
		if (p >= tb->npages || seen[p]) {
			advfs_t64_problem(ck, SAFE, "Volume %u: the list of pages with "
			    "free mcells goes to page %u, which %s.", tb->vd,
			    p, p >= tb->npages ? "does not exist" :
			    "was there before");
			goto out;
		}
		seen[p] = 1;
		if (advfs_t64_page(&ck->t, tb->map, p, &pg) != ADVFS_E_OK)
			goto out;	/* reported */
		if (pg.freeMcellCnt == 0)
			advfs_t64_problem(ck, SAFE, "Volume %u: page %u of the BMT has "
			    "no free mcells, but is in the list of those that "
			    "have some.", tb->vd, p);
	}
	for (p = first; p < tb->npages; p++) {
		for (i = 0; i < ADVFS_BSPG_CELLS && !seen[p]; i++) {
			if (tb->cell[(size_t)p * ADVFS_BSPG_CELLS + i].flags &
			    C_FREE) {
				n++;
				break;
			}
		}
	}
	if (n > 0)
		advfs_t64_problem(ck, LEAK, "Volume %u: %u pages of the BMT with free "
		    "mcells are not in the list of these.", tb->vd, n);
out:
	free(seen);
}

/* ------------------------------------------------------------------ */
/* Chains of mcells                                                   */
/* ------------------------------------------------------------------ */

struct t64_cellst *
advfs_t64_cell_at(const struct t64_ck *ck, bool rsvd, const advfs_cell_ref_t *c)
{
	const advfs_volume_t *v = advfs_dom_vol(ck->t.dom, c->vd);
	const struct t64_table *tb;

	if (v == NULL || c->cell >= ADVFS_BSPG_CELLS)
		return NULL;
	tb = &(rsvd && ck->rbmt != NULL ? ck->rbmt : ck->bmt)[v -
	    ck->t.dom->vol];
	return c->page < tb->npages ? &tb->cell[(size_t)c->page *
	    ADVFS_BSPG_CELLS + c->cell] : NULL;
}

/* The next mcell of a file.  False: it is not one, and the chain is cut. */
static bool
claim(struct t64_ck *ck, const struct id *id, const advfs_cell_ref_t *c,
    const char *chain, advfs_mcell_t *mc)
{
	struct t64_cellst *st = advfs_t64_cell_at(ck, id->rsvd, c);
	const char *why = NULL;
	char nm[NAME_SZ];

	if (st == NULL)
		why = "does not exist";
	else if ((st->flags & C_LOST) != 0)
		why = "cannot be read";
	else if ((st->flags & C_USED) == 0)
		why = "is free";
	else if (st->num != id->num || st->seq != id->seq ||
	    st->set != id->set || st->set_seq != id->set_seq)
		why = "is one of another file";
	else if ((st->flags & C_SEEN) != 0)
		why = "is there twice";
	else if (advfs_t64_cell(&ck->t, id->rsvd, c, mc) != ADVFS_E_OK)
		why = "cannot be read";
	if (why != NULL) {
		advfs_t64_problem(ck, ERR, "%s: %s goes to mcell %u of page %u on "
		    "volume %u, which %s.", name_of(ck, id, nm), chain,
		    c->cell, c->page, c->vd, why);
		return false;
	}
	st->flags |= C_SEEN;
	return true;
}

/* Take all mcells of the file whose first one is prim.  *nx is how many of them
 * are in the chain of the extents. */
static bool
chains(struct t64_ck *ck, const struct id *id, const advfs_cell_ref_t *prim,
    const char *from, uint32_t *nx)
{
	const advfs_t64_xtnts_t *xr;
	advfs_cell_ref_t c = *prim, x = { 0, 0, 0 };
	const char *chain = from;
	bool have = false;
	advfs_mcell_t mc;

	*nx = 0;
	do {
		if (!claim(ck, id, &c, chain, &mc)) {
			if (chain == from)
				return false;
			break;
		}
		chain = "the chain of its records";
		xr = advfs_rec_find(&mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
		if (xr != NULL && !have) {
			have = true;
			x.vd = ADVFS_R32(xr->chainVdIndex);
			x.page = xr->chainMCId.page;
			x.cell = xr->chainMCId.cell;
		}
	} while (advfs_t64_next(&mc, &c));
	while (x.vd != 0) {
		if (!claim(ck, id, &x, "the chain of its extents", &mc))
			break;
		(*nx)++;
		if (!advfs_t64_next(&mc, &x))
			break;
	}
	return true;
}

/*
 * The first mcell of a map says how many there are.  That is the primary one,
 * or the one with ADVFS_T64_SHADOW_XTNTS, of which each stripe has its own.
 * nx is how many mcells the chain of the extents has.
 */
static void
map_count(struct t64_ck *ck, const struct id *id, const advfs_mcell_t *prim,
    uint32_t nx)
{
	const advfs_t64_xtnts_t *xr;
	const advfs_t64_shadow_t *sr;
	uint32_t want = 0, n = 0;
	advfs_cell_ref_t x;
	advfs_mcell_t mc;
	char nm[NAME_SZ];

	xr = advfs_rec_find(prim, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (xr == NULL)
		return;
	/* That of the boot blocks has one mcell, and does not count it */
	if (id->rsvd && (0U - id->num) % ADVFS_T64_RSVD_TAGS ==
	    ADVFS_T64_CELL_MISC)
		return;
	if ((id->rsvd || ck->rbmt != NULL) && ADVFS_R32(xr->type) ==
	    ADVFS_BSXMT_APPEND) {
		want = ADVFS_R16(xr->firstXtnt.mcellCnt);
		n = 1;
	}
	x.vd = ADVFS_R32(xr->chainVdIndex);
	x.page = xr->chainMCId.page;
	x.cell = xr->chainMCId.cell;
	for (; x.vd != 0; nx--) {
		/* One that goes on was cut there, and reported */
		if (nx == 0 || advfs_t64_cell(&ck->t, id->rsvd, &x, &mc) !=
		    ADVFS_E_OK)
			return;
		sr = advfs_rec_find(&mc, ADVFS_T64_SHADOW_XTNTS, sizeof(*sr),
		    NULL);
		if (sr != NULL) {
			if (n != want)
				break;
			want = ADVFS_R16(sr->mcellCnt);
			n = 0;
		}
		n++;
		if (!advfs_t64_next(&mc, &x))
			break;
	}
	if (n != want)
		advfs_t64_problem(ck, ERR, "%s: a map consists of %u mcells, "
		    "but it says %u.", name_of(ck, id, nm), n, want);
}

/* How many pages a reserved file has to have, or NONE */
static uint32_t
rsvd_pages(const struct t64_ck *ck, const advfs_volume_t *v, uint32_t cell)
{
	const advfs_cell_ref_t dmn = { v->vd, 0, ADVFS_T64_CELL_RBMT };
	const advfs_domain_mattr_t *ma;
	advfs_mcell_t mc;
	uint32_t bits;

	if (cell == ADVFS_T64_CELL_MISC)
		return ADVFS_T64_MISC_PGS;
	if (cell == ADVFS_T64_CELL_SBM) {
		bits = v->vd_blk_cnt / (ck->rbmt != NULL ?
		    ADVFS_T64_PG_BLKS : ADVFS_T64_V3_BIT_BLKS);
		return bits == 0 ? NONE : (bits - 1U) / ADVFS_SBM_BITS + 1U;
	}
	if (cell != ADVFS_T64_CELL_LOG)
		return NONE;
	ma = advfs_t64_rec(&ck->t, true, &dmn, ADVFS_BSR_DMN_MATTR,
	    sizeof(*ma), NULL, &mc);
	/* Each volume has the place for it, but only one has the log */
	return ma == NULL || ADVFS_R32(ma->ftxLogTag.num) != 0U - (v->vd *
	    ADVFS_T64_RSVD_TAGS + cell) ? NONE : ADVFS_R32(ma->ftxLogPgs);
}

/*
 * The files that the volume itself needs, and the tag directories.  If one of
 * them lacks some pages, these look like blocks that were lost, and a repair
 * would free them.  So all that is known of these maps has to be right.
 */
static void
meta_map(struct t64_ck *ck, const struct id *id, uint32_t vd,
    const advfs_map_t *map)
{
	const uint32_t cell = (0U - id->num) % ADVFS_T64_RSVD_TAGS;
	const advfs_volume_t *v = advfs_dom_vol(ck->t.dom, vd);
	uint32_t i, want, page = 0;
	const advfs_run_t *r;
	bool place = true;
	char nm[NAME_SZ];

	for (i = 0; i < map->nrun; i++) {
		r = &map->run[i];
		if (r->blk >= ADVFS_PERM_HOLE_START || r->page != page)
			break;
		page += r->cnt;
	}
	if (i < map->nrun)
		advfs_t64_problem(ck, ERR, "%s has no blocks for its page %u.",
		    name_of(ck, id, nm), page);
	if (!id->rsvd || v == NULL || i < map->nrun)
		return;
	want = rsvd_pages(ck, v, cell);
	if (page == 0 && cell != ADVFS_T64_CELL_LOG &&
	    cell != ADVFS_T64_CELL_SETDIR)
		advfs_t64_problem(ck, ERR, "%s has no pages.",
		    name_of(ck, id, nm));
	/* A log that was made shorter keeps its pages */
	else if (want != NONE && (page < want || (page > want &&
	    cell != ADVFS_T64_CELL_LOG)))
		advfs_t64_problem(ck, ERR, "%s has %u pages instead of %u.",
		    name_of(ck, id, nm), page, want);
	if (page == 0)
		return;
	if (cell == ADVFS_T64_CELL_RBMT)
		place = map->run[0].blk == MSFS_RESERVED_BLKS;
	/* The first 16 KB, and those with the superblock and what is behind */
	for (i = 0; cell == ADVFS_T64_CELL_MISC && i < map->nrun; i++) {
		r = &map->run[i];
		place = place && (r->page < 2U ? r->page + r->cnt <= 2U &&
		    r->blk == r->page * ADVFS_T64_PG_BLKS : r->blk ==
		    (r->page + 2U) * ADVFS_T64_PG_BLKS);
	}
	if (!place)
		advfs_t64_problem(ck, ERR, "%s is not where each volume has "
		    "it.", name_of(ck, id, nm));
}

/* The records of a file, but not those of the file system */
static void
bitfile(struct t64_ck *ck, const struct id *id, const advfs_cell_ref_t *prim,
    uint32_t nx)
{
	const advfs_t64_attr_t *at;
	advfs_map_t map;
	advfs_mcell_t mc;
	char nm[NAME_SZ];

	if (advfs_t64_cell(&ck->t, id->rsvd, prim, &mc) != ADVFS_E_OK)
		return;
	at = advfs_rec_find(&mc, ADVFS_BSR_ATTR, sizeof(*at), NULL);
	if (at == NULL)
		advfs_t64_problem(ck, ERR, "%s has no attributes of a bitfile.",
		    name_of(ck, id, nm));
	else if (ADVFS_R32(at->bfPgSz) != ADVFS_T64_PG_BLKS)
		advfs_t64_problem(ck, ERR, "%s has pages of %u blocks, and not of %u.",
		    name_of(ck, id, nm), ADVFS_R32(at->bfPgSz),
		    ADVFS_T64_PG_BLKS);
	else if (ADVFS_R32(at->state) != ADVFS_T64_BSRA_VALID)
		advfs_t64_problem(ck, ERR, "%s has the state %u, and not that of a file "
		    "in use.", name_of(ck, id, nm), ADVFS_R32(at->state));
	map_count(ck, id, &mc, nx);
	if (advfs_t64_map(&ck->t, id->rsvd, prim, &map) != ADVFS_E_OK)
		ck->res->nomem = true;
	else if (map.err != ADVFS_MAP_OK)
		advfs_t64_problem(ck, ERR, "%s %s.", name_of(ck, id, nm), map.why);
	else if (id->rsvd || (int32_t)id->set < 0)
		meta_map(ck, id, prim->vd, &map);
	advfs_map_free(&map);
}

/* ------------------------------------------------------------------ */
/* Tag directories                                                    */
/* ------------------------------------------------------------------ */

/*
 * Whether a tag that is no longer in use still counts as such.  Tru64 releases
 * the tag when the last name of a file goes, and with the last user of the file
 * it counts one less and puts the tag in the list of free ones.  Until then the
 * file is in the list of deleted files, and the tag still tells its mcell.  A
 * clone has the page of its original, which is the fileset orig.
 */
static bool
tag_goes(const struct t64_ck *ck, const struct id *dir, uint32_t orig,
    uint32_t num, const advfs_tag_record_t *rec)
{
	const advfs_cell_ref_t c = { ADVFS_R16(rec->u.inuse.vdIndex),
	    rec->u.inuse.bfMCId.page, rec->u.inuse.bfMCId.cell };
	const struct t64_cellst *st = advfs_t64_cell_at(ck, false, &c);

	return st != NULL && (st->flags & C_DEL) != 0 && st->num == num &&
	    (st->set == (dir->rsvd ? ROOT_SET : dir->num) ||
	    (orig != 0 && st->set == orig)) &&
	    st->seq == (ADVFS_R16(rec->u.inuse.seqNo) | ADVFS_TD_IN_USE);
}

/* The list of free tags of a page, and what its header counts.  Returns how
 * many are free. */
static uint32_t
free_tags(struct t64_ck *ck, const struct id *dir, uint32_t orig,
    const char *nm, uint32_t page, const advfs_tdir_pg_t *td)
{
	uint8_t seen[ADVFS_TD_TAGS_PG] = { 0 };
	uint32_t i, next, seq, nused = 0, ndead = 0, nfree = 0, n = 0;

	for (i = page == 0 ? 1U : 0U; i < ADVFS_TD_TAGS_PG; i++) {
		seq = ADVFS_R16(td->tMapA[i].u.inuse.seqNo);
		if ((seq & ADVFS_TD_IN_USE) || tag_goes(ck, dir, orig, page *
		    ADVFS_TD_TAGS_PG + i, &td->tMapA[i]))
			nused++;
		else if (seq == ADVFS_TD_DEAD_SLOT)
			ndead++;
		else
			nfree++;
	}
	if (ADVFS_R16(td->tpPgHdr.numAllocTMaps) != nused ||
	    ADVFS_R16(td->tpPgHdr.numDeadTMaps) != ndead)
		advfs_t64_problem(ck, SAFE, "%s: page %u has %u tags in use and %u used "
		    "up, but says %u and %u.", nm, page, nused, ndead,
		    ADVFS_R16(td->tpPgHdr.numAllocTMaps),
		    ADVFS_R16(td->tpPgHdr.numDeadTMaps));
	for (next = ADVFS_R16(td->tpPgHdr.nextFreeMap); next != 0;
	    next = ADVFS_R32(td->tMapA[i].u.free_slot.nextFreeMap)) {
		i = next - 1U;
		seq = i < ADVFS_TD_TAGS_PG ?
		    ADVFS_R16(td->tMapA[i].u.inuse.seqNo) : 0;
		if (i >= ADVFS_TD_TAGS_PG || (page == 0 && i == 0) ||
		    seen[i] || seq >= ADVFS_TD_DEAD_SLOT ||
		    tag_goes(ck, dir, orig, page * ADVFS_TD_TAGS_PG + i,
		    &td->tMapA[i])) {
			advfs_t64_problem(ck, SAFE, "%s: the list of free tags of page "
			    "%u goes to place %u, which is not free or was "
			    "there before.", nm, page, i);
			return nfree;
		}
		seen[i] = 1;
		n++;
	}
	if (n != nfree)
		advfs_t64_problem(ck, LEAK, "%s: %u free tags of page %u are not in its "
		    "list.", nm, nfree - n, page);
	return nfree;
}

/* The pages of a tag directory.  orig: the original, if it is that of a clone */
static void
tag_table(struct t64_ck *ck, const struct id *id, uint32_t orig,
    const advfs_map_t *dir)
{
	const uint32_t npages = advfs_t64_tag_pages(&ck->t, dir);
	uint8_t *left;		/* 1: has free tags, 2: is in the list */
	advfs_tdir_pg_t td;
	char nm[NAME_SZ];
	uint32_t p, head = 0, lost = 0;

	(void)name_of(ck, id, nm);
	if (npages == 0) {
		advfs_t64_problem(ck, ERR, "%s has no page that can be used.", nm);
		return;
	}
	left = calloc(npages, 1);
	if (left == NULL) {
		ck->res->nomem = true;
		return;
	}
	for (p = 0; p < npages; p++) {
		if (advfs_t64_page(&ck->t, dir, p, &td) != ADVFS_E_OK) {
			advfs_t64_problem(ck, ERR, "%s: page %u cannot be read.", nm, p);
			left[p] = 2;
			continue;
		}
		if (ADVFS_R32(td.tpPgHdr.currPage) != p)
			advfs_t64_problem(ck, SAFE, "%s: page %u says that it is page "
			    "%u.", nm, p, ADVFS_R32(td.tpPgHdr.currPage));
		left[p] = free_tags(ck, id, orig, nm, p, &td) > 0;
		if (p > 0)
			continue;
		head = ADVFS_R32(td.tMapA[0].u.anchor.freeListHead);
		if (ADVFS_R32(td.tMapA[0].u.anchor.unInitPg) != npages)
			advfs_t64_problem(ck, ERR, "%s: %u pages are in use, but it "
			    "says %u.", nm, npages,
			    ADVFS_R32(td.tMapA[0].u.anchor.unInitPg));
	}
	for (; head != 0; head = ADVFS_R32(td.tpPgHdr.nextFreePage)) {
		p = head - 1U;
		if (p >= npages || left[p] != 1) {
			advfs_t64_problem(ck, SAFE, "%s: the list of pages with free "
			    "tags goes to page %u, which %s.", nm, p,
			    p >= npages ? "is not in use" :
			    "has none or was there before");
			free(left);
			return;
		}
		left[p] = 2;
		if (advfs_t64_page(&ck->t, dir, p, &td) != ADVFS_E_OK)
			break;
	}
	for (p = 0; p < npages; p++)
		lost += left[p] == 1;
	if (lost > 0)
		advfs_t64_problem(ck, LEAK, "%s: %u pages with free tags are not in the "
		    "list of these.", nm, lost);
	free(left);
}

/* A clone has the mcells of the original until one of the two changes */
static bool
is_shared(const struct t64_ck *ck, const advfs_t64_set_t *s, struct id *id,
    const advfs_cell_ref_t *c)
{
	const struct t64_cellst *st = advfs_t64_cell_at(ck, false, c);

	if (s == NULL || s->orig_tag == 0 || st == NULL ||
	    st->set != s->orig_tag)
		return false;
	id->set = s->orig_tag;
	id->set_seq = st->set_seq;
	return (st->flags & C_SEEN) != 0 && st->num == id->num &&
	    st->seq == id->seq;
}

/* All tags of a directory: that of a fileset, or without s that of the
 * filesets */
static void
tag_files(struct t64_ck *ck, const advfs_t64_set_t *s, uint32_t set,
    uint32_t set_seq, const advfs_map_t *dir)
{
	const uint32_t npages = advfs_t64_tag_pages(&ck->t, dir);
	const advfs_tag_record_t *rec;
	const struct t64_cellst *st;
	advfs_cell_ref_t c;
	advfs_tdir_pg_t td;
	char nm[NAME_SZ];
	struct id id;
	uint32_t p, i, nx;

	for (p = 0; p < npages; p++) {
		if (advfs_t64_page(&ck->t, dir, p, &td) != ADVFS_E_OK)
			continue;
		for (i = p == 0 ? 1U : 0U; i < ADVFS_TD_TAGS_PG; i++) {
			rec = &td.tMapA[i];
			id.set = set;
			id.set_seq = set_seq;
			id.num = p * ADVFS_TD_TAGS_PG + i;
			id.seq = ADVFS_R16(rec->u.inuse.seqNo);
			id.rsvd = false;
			if (!(id.seq & ADVFS_TD_IN_USE))
				continue;
			if (s != NULL)
				ck->res->nfiles++;
			c.vd = ADVFS_R16(rec->u.inuse.vdIndex);
			c.page = rec->u.inuse.bfMCId.page;
			c.cell = rec->u.inuse.bfMCId.cell;
			if (is_shared(ck, s, &id, &c) ||
			    !chains(ck, &id, &c, "its tag", &nx))
				continue;
			st = advfs_t64_cell_at(ck, false, &c);
			if (st != NULL && !(st->flags & C_PRIM))
				advfs_t64_problem(ck, ERR, "%s: its first mcell lacks "
				    "a record that each file has.",
				    name_of(ck, &id, nm));
			else
				bitfile(ck, &id, &c, nx);
		}
	}
}

/* ------------------------------------------------------------------ */
/* Volumes                                                            */
/* ------------------------------------------------------------------ */

/* The files that lead to all others, and to the free blocks */
static void
rsvd_files(struct t64_ck *ck, uint32_t vd)
{
	advfs_cell_ref_t c = { vd, 0, 0 };
	const uint32_t base = vd * ADVFS_T64_RSVD_TAGS;
	const struct t64_cellst *st;
	struct id id;
	uint32_t nx;

	for (c.cell = 0; c.cell < ADVFS_T64_RSVD_TAGS; c.cell++) {
		/* In version 3 this one goes on with the BMT */
		if (c.cell == ADVFS_T64_CELL_BMT && ck->rbmt == NULL)
			continue;
		st = advfs_t64_cell_at(ck, true, &c);
		if (st == NULL)
			advfs_t64_problem(ck, ERR, "Volume %u: the map of the "
			    "%s does not have its first page.", vd,
			    ck->rbmt != NULL ? "RBMT" : "BMT");
		if (st == NULL || (st->flags & C_LOST) != 0)
			return;		/* the others are reported */
		id.set = ROOT_SET;
		id.set_seq = 0;
		id.num = 0U - (base + c.cell);
		id.seq = st->seq;
		id.rsvd = true;
		if (chains(ck, &id, &c, "its place", &nx))
			bitfile(ck, &id, &c, nx);
	}
}

/* All pages of the log have the id of the domain, also those not yet used */
static void
log_ids(struct t64_ck *ck, uint32_t vd)
{
	const advfs_cell_ref_t dmn = { vd, 0, ADVFS_T64_CELL_RBMT };
	const advfs_cell_ref_t c = { vd, 0, ADVFS_T64_CELL_LOG };
	const advfs_domain_attr_t *da;
	uint32_t i, first = 0, count = 0;
	advfs_domain_id_t id;
	advfs_log_pg_t *pg;
	advfs_mcell_t mc;
	advfs_map_t map;

	da = advfs_t64_rec(&ck->t, true, &dmn, ADVFS_BSR_DMN_ATTR, sizeof(*da),
	    NULL, &mc);
	if (da == NULL)
		return;		/* reported */
	id = da->bfDomainId;
	pg = malloc(sizeof(*pg));
	if (pg == NULL) {
		ck->res->nomem = true;
		return;
	}
	if (advfs_t64_map(&ck->t, true, &c, &map) == ADVFS_E_NOMEM)
		ck->res->nomem = true;
	for (i = 0; map.err == ADVFS_MAP_OK && i < map.npages; i++) {
		/* What is no page of a log is for the recovery to tell */
		if (advfs_t64_page(&ck->t, &map, i, pg) != ADVFS_E_OK ||
		    ADVFS_R32(pg->hdr.pgType) != ADVFS_PGT_FTXLOG ||
		    memcmp(&pg->hdr.dmnId, &id, sizeof(id)) == 0)
			continue;
		if (count++ == 0)
			first = i;
	}
	if (count > 0)
		advfs_t64_problem(ck, ERR, "Volume %u: %u pages of the log "
		    "have the id of another domain, the first one is page %u.",
		    vd, count, first);
	advfs_map_free(&map);
	free(pg);
}

/* Mark the files in the list of deleted ones, for the check of the tags.
 * del_list() tells what is wrong with it. */
static void
del_mark(struct t64_ck *ck, uint32_t vd, uint32_t first)
{
	advfs_cell_ref_t c = { vd, first, 0 };
	const advfs_mcell_id_t *rec;
	const advfs_t64_xtnts_t *xr;
	struct t64_cellst *st;
	advfs_mcell_t mc;

	if (advfs_t64_cell(&ck->t, false, &c, &mc) != ADVFS_E_OK)
		return;
	rec = advfs_rec_find(&mc, ADVFS_T64_DEL_LIST, 2U * sizeof(*rec), NULL);
	while (rec != NULL && !advfs_t64_nil(rec)) {
		c.page = rec->page;
		c.cell = rec->cell;
		st = advfs_t64_cell_at(ck, false, &c);
		if (st == NULL || (st->flags & (C_PRIM | C_DEL)) != C_PRIM ||
		    advfs_t64_cell(&ck->t, false, &c, &mc) != ADVFS_E_OK)
			return;
		st->flags |= C_DEL;
		xr = advfs_rec_find(&mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
		rec = xr == NULL ? NULL : (const void *)&xr->delLink[0];
	}
}

/* Files that have lost their tag, but not yet all of their blocks, and blocks
 * that others do not have any more.  What is left of a map can be anything. */
static void
del_list(struct t64_ck *ck, uint32_t vd, uint32_t first)
{
	advfs_cell_ref_t c = { vd, first, 0 };
	const advfs_mcell_id_t *rec;
	const advfs_t64_xtnts_t *xr;
	const struct t64_cellst *st;
	advfs_mcell_t mc;
	const advfs_t64_attr_t *at;
	struct id id;
	uint32_t n = 0, nclone = 0, nx;

	if (advfs_t64_cell(&ck->t, false, &c, &mc) != ADVFS_E_OK)
		return;
	rec = advfs_rec_find(&mc, ADVFS_T64_DEL_LIST, 2U * sizeof(*rec), NULL);
	if (rec == NULL) {
		advfs_t64_problem(ck, ERR, "Volume %u: the BMT has no list of deleted "
		    "files.", vd);
		return;
	}
	while (!advfs_t64_nil(rec)) {
		c.page = rec->page;
		c.cell = rec->cell;
		st = advfs_t64_cell_at(ck, false, &c);
		if (st == NULL || (st->flags & (C_PRIM | C_SEEN)) != C_PRIM) {
			advfs_t64_problem(ck, ERR, "Volume %u: the list of deleted "
			    "files goes to mcell %u of page %u, which is not "
			    "one of these.", vd, c.cell, c.page);
			return;
		}
		id.set = st->set;
		id.set_seq = st->set_seq;
		id.num = st->num;
		id.seq = st->seq;
		id.rsvd = false;
		if (!chains(ck, &id, &c, "the list of deleted files", &nx))
			return;
		if (advfs_t64_cell(&ck->t, false, &c, &mc) != ADVFS_E_OK)
			return;
		at = advfs_rec_find(&mc, ADVFS_BSR_ATTR, sizeof(*at), NULL);
		if (at != NULL && at->cloneId != 0 && ADVFS_R32(at->state) ==
		    ADVFS_T64_BSRA_VALID)
			nclone++;
		else
			n++;
		xr = advfs_rec_find(&mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
		if (xr == NULL)
			return;		/* it is a primary one: cannot be */
		rec = (const void *)&xr->delLink[0];
	}
	if (n > 0)
		advfs_t64_problem(ck, LEAK, "Volume %u: %u deleted files, or ends of "
		    "files, still have blocks.  Tru64 UNIX frees them when it "
		    "mounts the domain.", vd, n);
	if (nclone > 0)
		advfs_t64_problem(ck, LEAK, "Volume %u: %u ends of files were "
		    "cut off, but a clone can need their blocks.  When Tru64 "
		    "UNIX mounts the domain, it gives the clone those that "
		    "it lacks, and frees the others.", vd, nclone);
}

/* Whether a fileset is being deleted.  Its files go one after the other, and
 * nothing else tells about those that are left. */
static bool
set_deleted(const struct t64_ck *ck, uint32_t num)
{
	const advfs_fileset_entry_t *fe;
	advfs_cell_ref_t c;
	advfs_mcell_t mc;
	advfs_tag_t tag;

	if ((int32_t)num <= 0 || advfs_t64_set_of(ck, num) != NULL || advfs_t64_tag(
	    &ck->t, &ck->t.setdir, ck->setdir_pages, num, &tag, &c) !=
	    ADVFS_E_OK)
		return false;
	fe = advfs_t64_rec(&ck->t, false, &c, ADVFS_BSR_BFS_ATTR, sizeof(*fe),
	    NULL, &mc);
	return fe != NULL && ADVFS_R16(fe->state) == ADVFS_BFS_ODS_DELETED;
}

/*
 * Whether the file that an mcell names is still there.  Then the mcell is a
 * part of it that its chains have lost, and not one that was left behind.  A
 * clone can also have a file of its original.
 */
static bool
names_file(const struct t64_ck *ck, const struct t64_cellst *st)
{
	const advfs_t64_set_t *s;
	const struct t64_cellst *first;
	advfs_cell_ref_t c;
	advfs_tag_t tag;
	uint32_t i;

	if (st->set == ROOT_SET)
		return (int32_t)st->num < 0 || (advfs_t64_tag(&ck->t,
		    &ck->t.setdir, ck->setdir_pages, st->num, &tag, &c) ==
		    ADVFS_E_OK && tag.seq == st->seq);
	for (i = 0; i < ck->t.nset; i++) {
		s = &ck->t.set[i];
		if ((s->tag != st->set && s->orig_tag != st->set) ||
		    s->cell.vd == 0 || advfs_t64_tag(&ck->t, &s->tagdir,
		    s->src.td_pages, st->num, &tag, &c) != ADVFS_E_OK ||
		    tag.seq != st->seq)
			continue;
		/* The clone can have a copy, and the original none any more */
		first = advfs_t64_cell_at(ck, false, &c);
		if (s->tag == st->set || first == NULL ||
		    first->set == st->set)
			return true;
	}
	return false;
}

/* The mcells that nothing has led to */
static void
unclaimed(struct t64_ck *ck, const struct t64_table *tb)
{
	const char *what = advfs_t64_table_name(ck, tb);
	const bool v4 = ck->rbmt != NULL;
	const struct t64_cellst *st;
	uint32_t p, i, n = 0, ndel = 0, set = 0;
	bool deleted = false;
	char nm[NAME_SZ];
	struct id id;

	for (p = 0; p < tb->npages; p++) {
		for (i = 0; i < ADVFS_BSPG_CELLS; i++) {
			st = &tb->cell[(size_t)p * ADVFS_BSPG_CELLS + i];
			if ((st->flags & (C_USED | C_SEEN)) != C_USED)
				continue;
			/* This one is kept for the next page */
			if (v4 && tb->rsvd && i == ADVFS_BSPG_CELLS - 1U)
				continue;
			if (st->set != set) {
				set = st->set;
				deleted = set_deleted(ck, set);
			}
			id.set = st->set;
			id.num = st->num;
			id.seq = st->seq;
			id.rsvd = (int32_t)st->num < 0;
			if (!deleted && !(st->flags & C_PRIM) &&
			    names_file(ck, st)) {
				advfs_t64_problem(ck, ERR, "%s does not lead "
				    "to its mcell %u of page %u on volume %u.",
				    name_of(ck, &id, nm), i, p, tb->vd);
				continue;
			}
			if (deleted || !(st->flags & C_PRIM)) {
				n += !deleted;
				ndel += deleted;
				continue;
			}
			advfs_t64_problem(ck, ERR, "%s: no tag leads to the file of "
			    "mcell %u of page %u on volume %u.",
			    name_of(ck, &id, nm), i, p, tb->vd);
		}
	}
	if (ndel > 0)
		advfs_t64_problem(ck, LEAK, "Volume %u: %u mcells are of files "
		    "in filesets that are being deleted.  Tru64 UNIX frees "
		    "them when it mounts the domain.", tb->vd, ndel);
	if (n > 0)
		advfs_t64_problem(ck, LEAK, "Volume %u: %u mcells of the %s are in use, "
		    "but no file has them.", tb->vd, n, what);
}

/* Its first page is where Tru64 looks for it, and each page has a checksum */
static void
volume(struct t64_ck *ck, const advfs_volume_t *v)
{
	const advfs_cell_ref_t c = { v->vd, 0, ADVFS_T64_CELL_SBM };
	advfs_sbm_page_t pg;
	advfs_map_t map;
	uint32_t magic, p, i, x;

	if (advfs_vol_read(advfs_dom_vol(ck->t.dom, v->vd),
	    ADVFS_TRU64_MAGIC_OFF, &magic,
	    sizeof(magic)) != 0 || ADVFS_R32(magic) != MSFS_MAGIC)
		advfs_t64_problem(ck, ERR, "Volume %u: the superblock does not have the "
		    "magic number of AdvFS.", v->vd);
	if (advfs_t64_map(&ck->t, true, &c, &map) != ADVFS_E_OK)
		ck->res->nomem = true;
	/* What the map lacks is reported with the others */
	for (p = 0; p < map.npages; p++) {
		if (advfs_t64_page(&ck->t, &map, p, &pg) != ADVFS_E_OK)
			break;
		for (i = 0, x = 0; i < ADVFS_SBM_BITS / 32U; i++)
			x ^= pg.map[i];
		if (x != pg.xor_val)
			advfs_t64_problem(ck, SAFE, "Volume %u: page %u of the storage "
			    "bitmap has a wrong checksum.", v->vd, p);
	}
	advfs_map_free(&map);
}

/* ------------------------------------------------------------------ */

static struct t64_table *
tables_new(struct t64_ck *ck, enum advfs_rsv file, bool rsvd)
{
	const advfs_dom_t *dom = ck->t.dom;
	struct t64_table *tb = calloc(dom->nvol, sizeof(*tb));
	uint32_t i;

	for (i = 0; tb != NULL && i < dom->nvol; i++) {
		tb[i].vd = dom->vol[i].vd;
		tb[i].map = &dom->vol[i].rsv[file];
		tb[i].rsvd = rsvd;
		/* It has no holes.  With a damaged map there can be one of
		 * any size, and nothing behind it. */
		tb[i].npages = tb[i].map->npages < dom->vol[i].dev_pgs ?
		    tb[i].map->npages : dom->vol[i].dev_pgs;
		tb[i].cell = calloc((size_t)tb[i].npages + 1U,
		    ADVFS_BSPG_CELLS * sizeof(*tb[i].cell));
		if (tb[i].cell == NULL)
			ck->res->nomem = true;
	}
	if (tb == NULL)
		ck->res->nomem = true;
	return tb;
}

static void
tables_free(const struct t64_ck *ck, struct t64_table *tb)
{
	uint32_t i;

	for (i = 0; tb != NULL && i < ck->t.dom->nvol; i++)
		free(tb[i].cell);
	free(tb);
}

/* What there is, for the summary */
static void
count(struct t64_ck *ck, const struct t64_table *tb)
{
	size_t i;

	for (i = 0; i < (size_t)tb->npages * ADVFS_BSPG_CELLS; i++)
		ck->res->nused += (tb->cell[i].flags & C_USED) != 0;
	ck->res->ntotal += (uint64_t)tb->npages * ADVFS_BSPG_CELLS;
}

/* The sequence number of a fileset, which all of its mcells have */
static uint32_t
set_seq(const struct t64_ck *ck, const advfs_t64_set_t *s)
{
	advfs_cell_ref_t c;
	advfs_tag_t tag;

	return advfs_t64_tag(&ck->t, &ck->t.setdir, ck->setdir_pages, s->tag,
	    &tag, &c) == ADVFS_E_OK ? tag.seq : 0;
}

static void
tables_check(struct t64_ck *ck)
{
	const uint32_t first = ck->rbmt != NULL ? 0 : 1U;
	const advfs_dom_t *dom = ck->t.dom;
	const advfs_t64_set_t *s;
	uint32_t i, k;
	struct id id;

	ck->setdir_pages = advfs_t64_tag_pages(&ck->t, &ck->t.setdir);
	for (i = 0; i < dom->nvol; i++) {
		volume(ck, &dom->vol[i]);
		if (ck->rbmt != NULL)
			table_load(ck, &ck->rbmt[i], NONE);
		table_load(ck, &ck->bmt[i], first);
		free_pages(ck, &ck->bmt[i], first);
		del_mark(ck, dom->vol[i].vd, first);
	}
	for (i = 0; i < dom->nvol; i++) {
		rsvd_files(ck, dom->vol[i].vd);
		log_ids(ck, dom->vol[i].vd);
	}

	id.set = 0;
	id.num = 0U - (ADVFS_T64_RSVD_TAGS + ADVFS_T64_CELL_SETDIR);
	id.seq = 0;
	id.rsvd = true;
	if (ck->t.setdir.nrun > 0) {
		tag_table(ck, &id, 0, &ck->t.setdir);
		tag_files(ck, NULL, ROOT_SET, 0, &ck->t.setdir);
	}
	id.set = ROOT_SET;
	id.rsvd = false;
	/* First the originals, as a clone can use their mcells */
	for (i = 0; i < 2U * ck->t.nset; i++) {
		s = &ck->t.set[i % ck->t.nset];
		/* A clone also has files that the original has deleted */
		for (k = 0; i == ck->t.nset && k < dom->nvol; k++)
			del_list(ck, dom->vol[k].vd, first);
		if ((s->orig_tag != 0) != (i >= ck->t.nset))
			continue;
		id.num = s->tag;
		if (s->cell.vd != 0) {
			tag_table(ck, &id, s->orig_tag, &s->tagdir);
			tag_files(ck, s, s->tag, set_seq(ck, s), &s->tagdir);
		}
	}
	for (i = 0; ck->t.nset == 0 && i < dom->nvol; i++)
		del_list(ck, dom->vol[i].vd, first);
	for (i = 0; i < ck->t.nset && !ck->res->nomem; i++) {
		if (ck->t.set[i].cell.vd != 0)
			advfs_t64_check_files(ck, &ck->t.set[i]);
	}
	for (i = 0; i < dom->nvol; i++) {
		if (ck->rbmt != NULL)
			unclaimed(ck, &ck->rbmt[i]);
		unclaimed(ck, &ck->bmt[i]);
		count(ck, &ck->bmt[i]);
	}
}

void
advfs_t64_check(advfs_dom_t *dom, FILE *out, bool verbose,
    advfs_check_res_t *res)
{
	advfs_t64_check_then(dom, out, verbose, res, NULL, NULL);
}

void
advfs_t64_check_then(advfs_dom_t *dom, FILE *out, bool verbose,
    advfs_check_res_t *res, void (*fn)(void *arg, advfs_t64_t *t), void *arg)
{
	struct t64_ck ck;
	int rc;

	memset(res, 0, sizeof(*res));
	memset(&ck, 0, sizeof(ck));
	ck.out = out;
	ck.verbose = verbose;
	ck.res = res;
	rc = advfs_t64_open(&ck.t, dom, out, "[ERR]  ", false);
	if (rc != ADVFS_E_OK) {
		res->nomem = rc == ADVFS_E_NOMEM;
		res->fatal = true;
		res->nerr = res->nunsafe = ck.t.nbad;
		res->nio = advfs_dom_nio(dom);
		return;
	}
	res->nerr = ck.t.nbad;
	ck.nsafe = ck.t.nsafe;
	res->missing_vol = ck.t.missing_vol;
	res->nother = ck.t.nset;
	if (res->missing_vol) {
		/* Too much would look like damage */
		advfs_t64_close(&ck.t);
		res->nio = advfs_dom_nio(dom);
		return;
	}
	ck.bmt = tables_new(&ck, ADVFS_RSV_BMT,
	    ck.t.version < ADVFS_T64_RBMT_VERSION);
	if (ck.t.version >= ADVFS_T64_RBMT_VERSION)
		ck.rbmt = tables_new(&ck, ADVFS_RSV_RBMT, true);
	if (!res->nomem)
		tables_check(&ck);
	if (res->nomem)
		fprintf(stderr, "not enough memory\n");
	if (ck.nleft_out > 0)
		fprintf(out, "This is a copy of advfsdb metadump without the "
		    "indexes of %u directories, so these were not checked.\n",
		    ck.nleft_out);
	res->nio = advfs_dom_nio(dom);
	/* What is in use without a file can be what such a file lacks */
	if (ck.t.leaks && ck.nlacks > 0) {
		fprintf(out, "%u files have no blocks for some of their pages.  "
		    "These can be holes, or what is in use and no file has.\n",
		    ck.nlacks);
		ck.nsafe -= ck.nsafe > 0;
	}
	res->nunsafe = res->nerr - ck.nsafe;
	ck.t.ck = &ck;
	if (fn != NULL && !res->nomem)
		fn(arg, &ck.t);
	tables_free(&ck, ck.rbmt);
	tables_free(&ck, ck.bmt);
	free(ck.quota);
	advfs_t64_close(&ck.t);
}
