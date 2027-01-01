/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_repair_t64_fs.c -- repair the names in a domain made by Tru64 UNIX.
 *
 * The check says what is to be done for each error that is only one of a name,
 * see struct t64_cure.  No file is freed here, whatever its names say.
 *
 * Like the other repairs this is done in memory, see advfs_t64_change().
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/ods_tru64.h"
#include "advfs/advfs_errno.h"
#include "advfs_check_t64.h"

#define HEAD		8U	/* of an entry, in front of the name */
#define REST_MIN	20U	/* a free entry is not made smaller than that */
#define MAX_TRIES	100U	/* names for a file */

struct names {
	advfs_t64_t	*w;		/* gets the changes */
	const struct t64_ck *ck;
	advfs_t64_fixed_t *fixed;
};

static const advfs_tag_t root_set = { ADVFS_W32(ROOT_SET), 0 };

/* ------------------------------------------------------------------ */
/* Entries of a directory                                             */
/* ------------------------------------------------------------------ */

static uint16_t
get16(const uint8_t *at)
{
	uint16_t v;

	memcpy(&v, at, sizeof(v));
	return ADVFS_R16(v);
}

static void
put16(uint8_t *at, uint32_t val)
{
	const uint16_t v = ADVFS_W16((uint16_t)val);

	memcpy(at, &v, sizeof(v));
}

static bool
is_free(const uint8_t *de)
{
	static const uint8_t none[4];

	return memcmp(de, none, sizeof(none)) == 0;
}

/* The bytes that an entry needs: 1 to 4 zeros are behind the name */
static uint32_t
entry_need(uint32_t len)
{
	return HEAD + (len & ~3U) + 4U + (uint32_t)sizeof(advfs_tag_t);
}

/* The size of the entry at off, 0 if it is damaged */
static uint32_t
entry_size(const uint8_t *pg, uint32_t off)
{
	const uint32_t room = ADVFS_DIRBLKSIZ - off % ADVFS_DIRBLKSIZ;
	uint32_t size;

	if (off >= ADVFS_PGSZ || off % 4U != 0 || room < ADVFS_DIR_ENTRY_MIN)
		return 0;
	size = get16(pg + off + 4U);
	return size > room || size % 4U != 0 || size < ADVFS_DIR_ENTRY_MIN ?
	    0 : size;
}

static uint32_t
last_get(const uint8_t *pg)
{
	advfs_dir_block_t db;

	memcpy(&db, pg + ADVFS_DIR_BLOCK_OFF, sizeof(db));
	return ADVFS_R32(db.lastEntry_offset);
}

static void
last_put(uint8_t *pg, uint32_t last)
{
	advfs_dir_block_t db;

	memcpy(&db, pg + ADVFS_DIR_BLOCK_OFF, sizeof(db));
	db.lastEntry_offset = ADVFS_W32(last);
	db.pageType = ADVFS_W32(ADVFS_DIR_PAGE_SEQ);
	memcpy(pg + ADVFS_DIR_BLOCK_OFF, &db, sizeof(db));
}

/* The entry is free then, together with free ones next to it.  As
 * t64_remove_entry() of the module.  Another cure can have done it.  The first
 * dots entries are for "." and "..", also if they are free. */
static int
entry_drop(uint8_t *pg, uint32_t off, uint32_t dots)
{
	uint32_t at, size = 0, more, prev = off, last = last_get(pg);

	for (at = off - off % ADVFS_DIRBLKSIZ; at < off; at += size) {
		size = entry_size(pg, at);
		if (size == 0)
			return ADVFS_E_CORRUPT;
		if (dots > 0) {
			dots--;
			continue;
		}
		if (!is_free(pg + at))
			prev = off;
		else if (prev == off)
			prev = at;
	}
	if (at > off && prev != off)
		return ADVFS_E_OK;
	size = entry_size(pg, off);
	if (at != off || size == 0)
		return ADVFS_E_CORRUPT;
	if (is_free(pg + off))
		return ADVFS_E_OK;
	at = off + size;
	if (at % ADVFS_DIRBLKSIZ != 0) {
		more = entry_size(pg, at);
		if (more == 0)
			return ADVFS_E_CORRUPT;
		if (is_free(pg + at)) {
			size += more;
			if (last == at)
				last = off;
		}
	}
	if (last == off)
		last = prev;
	memset(pg + prev, 0, 4);
	put16(pg + prev + 4U, size + off - prev);
	put16(pg + prev + 6U, 0);
	last_put(pg, last);
	return ADVFS_E_OK;
}

/* Put a name into an entry, which keeps its size */
static int
entry_put(uint8_t *pg, uint32_t off, const char *name, const advfs_tag_t *tag)
{
	const uint32_t len = (uint32_t)strlen(name), need = entry_need(len);
	const advfs_tag_t t = { ADVFS_W32(tag->num), ADVFS_W32(tag->seq) };
	uint32_t size = entry_size(pg, off);

	/* The end of the page has its trailer */
	if (size == 0 || size < need + (off + size == ADVFS_PGSZ ?
	    sizeof(advfs_dir_block_t) : 0))
		return ADVFS_E_CORRUPT;
	memcpy(pg + off, &t.num, sizeof(t.num));
	put16(pg + off + 6U, len);
	memset(pg + off + HEAD, 0, need - HEAD);
	memcpy(pg + off + HEAD, name, len);
	memcpy(pg + off + need - sizeof(t), &t, sizeof(t));
	return ADVFS_E_OK;
}

/* The same, and what the entry does not need gets free, as in t64_put_entry()
 * of the module.  ".." can have the space of a name that was taken out. */
static int
entry_use(uint8_t *pg, uint32_t off, const char *name, const advfs_tag_t *tag)
{
	const uint32_t need = entry_need((uint32_t)strlen(name));
	const uint32_t size = entry_size(pg, off);
	const bool last = off + size == ADVFS_PGSZ;
	uint32_t real = size;

	if (last)
		real -= (uint32_t)sizeof(advfs_dir_block_t);
	if (real >= need + REST_MIN) {
		memset(pg + off + need, 0, HEAD);
		put16(pg + off + need + 4U, size - need);
		put16(pg + off + 4U, need);
		if (last)
			last_put(pg, off + need);
	}
	return entry_put(pg, off, name, tag);
}

/* The name of an entry is that of another file */
static int
entry_tag(uint8_t *pg, uint32_t off, const advfs_tag_t *tag)
{
	const advfs_tag_t t = { ADVFS_W32(tag->num), ADVFS_W32(tag->seq) };
	const uint32_t size = entry_size(pg, off);
	uint32_t need;

	if (size == 0 || is_free(pg + off))
		return ADVFS_E_CORRUPT;
	need = entry_need(get16(pg + off + 6U));
	if (size < need)
		return ADVFS_E_CORRUPT;
	memcpy(pg + off, &t.num, sizeof(t.num));
	memcpy(pg + off + need - sizeof(t), &t, sizeof(t));
	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

static int
dir_cure(struct names *nm, const struct t64_cure *c)
{
	const advfs_t64_set_t *s = advfs_t64_set_of(nm->ck, c->set);
	uint8_t pg[ADVFS_PGSZ];
	advfs_file_t f;
	int rc;

	if (s == NULL)
		return ADVFS_E_CORRUPT;
	rc = advfs_t64_file(s, &c->cell, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	rc = f.map.err != ADVFS_MAP_OK ? ADVFS_E_CORRUPT :
	    advfs_t64_page(&nm->ck->t, &f.map, c->page, pg);
	if (rc == ADVFS_E_OK) {
		switch (c->kind) {
		case CURE_LAST:
			last_put(pg, c->off);
			break;
		case CURE_TAG:
			rc = entry_tag(pg, c->off, &c->tag);
			break;
		case CURE_DOT:
			rc = entry_use(pg, 0, ".", &c->tag);
			break;
		case CURE_DOTDOT:
			rc = entry_use(pg, entry_size(pg, 0), "..", &c->tag);
			break;
		default:
			rc = entry_drop(pg, c->off, c->page == 0 ? 2U : 0);
			nm->fixed->names++;
			break;
		}
	}
	if (rc == ADVFS_E_OK)
		rc = advfs_t64_change(nm->w, &f.mc.bfSetTag, &f.mc.tag, &f.map,
		    c->page, pg);
	advfs_map_free(&f.map);
	return rc;
}

/* A page of the BMT, to change something in it */
struct bmt {
	const advfs_map_t *map;
	advfs_tag_t	 tag;
	uint32_t	 page;
	advfs_bmt_page_t pg;
};

static int
bmt_get(const struct names *nm, const advfs_cell_ref_t *c, struct bmt *b,
    advfs_mcell_t **mc)
{
	const advfs_volume_t *v = &nm->ck->t.dom->vol[0];
	const bool v4 = nm->ck->t.version >= ADVFS_T64_RBMT_VERSION;

	if (c->vd != v->vd || c->page >= nm->ck->bmt[0].npages ||
	    c->cell >= ADVFS_BSPG_CELLS)
		return ADVFS_E_CORRUPT;
	b->map = &v->rsv[ADVFS_RSV_BMT];
	b->tag.num = ADVFS_W32(0U - (c->vd * ADVFS_T64_RSVD_TAGS + (v4 ?
	    ADVFS_T64_CELL_BMT : ADVFS_T64_CELL_RBMT)));
	b->tag.seq = 0;
	b->page = c->page;
	*mc = &b->pg.bsMCA[c->cell];
	return advfs_t64_page(&nm->ck->t, b->map, b->page, &b->pg);
}

static int
bmt_put(struct names *nm, const struct bmt *b)
{
	return advfs_t64_change(nm->w, &root_set, &b->tag, b->map, b->page,
	    &b->pg);
}

/* The record of this type in the mcells from c on.  *rec is its body. */
static int
rec_get(const struct names *nm, advfs_cell_ref_t c, uint32_t type, size_t min,
    struct bmt *b, advfs_mcell_t **mc, uint8_t **rec)
{
	uint32_t left = nm->ck->bmt[0].npages * ADVFS_BSPG_CELLS;
	int rc;

	do {
		rc = left-- == 0 ? ADVFS_E_CORRUPT : bmt_get(nm, &c, b, mc);
		if (rc != ADVFS_E_OK)
			return rc;
		*rec = advfs_rec_find(*mc, type, min, NULL);
		if (*rec != NULL)
			return ADVFS_E_OK;
	} while (advfs_t64_next(*mc, &c));
	return ADVFS_E_CORRUPT;
}

/* Change the attributes of a file */
static int
stat_cure(struct names *nm, const struct t64_cure *c)
{
	advfs_t64_stat_t st;
	advfs_mcell_t *mc;
	struct bmt b;
	uint8_t *rec;
	int rc;

	rc = rec_get(nm, c->cell, ADVFS_BMTR_FS_STAT, sizeof(st), &b, &mc,
	    &rec);
	if (rc != ADVFS_E_OK)
		return rc;
	memcpy(&st, rec, sizeof(st));
	if (c->kind == CURE_PARENT) {
		st.dir_tag.num = ADVFS_W32(c->tag.num);
		st.dir_tag.seq = ADVFS_W32(c->tag.seq);
	} else if (nm->ck->t.version >= ADVFS_T64_RBMT_VERSION) {
		st.nlink = ADVFS_W32(c->links);
	} else {
		/* The other half is something else there */
		if (c->links > UINT16_MAX)
			return ADVFS_E_CORRUPT;
		st.nlink = ADVFS_W32((ADVFS_R32(st.nlink) & ~0xffffU) |
		    c->links);
	}
	memcpy(rec, &st, sizeof(st));
	nm->fixed->attrs++;
	return bmt_put(nm, &b);
}

/* ------------------------------------------------------------------ */
/* Indexes                                                            */
/* ------------------------------------------------------------------ */

/*
 * A directory works without its index, only slower.  Tru64 only makes one when
 * a directory gets its second page, so a larger one stays without.  Its own
 * fixfdmn does the same as this.
 */
static int
index_leave(struct names *nm, const struct t64_cure *c)
{
	advfs_mcell_rec_t hdr;
	advfs_mcell_t *mc;
	uint32_t off, size;
	struct bmt b;
	uint8_t *rec;
	int rc;

	rc = rec_get(nm, c->cell, ADVFS_T64_DIR_INDEX, sizeof(advfs_tag_t),
	    &b, &mc, &rec);
	if (rc != ADVFS_E_OK)
		return rc;
	rec -= sizeof(hdr);
	memcpy(&hdr, rec, sizeof(hdr));
	off = (uint32_t)(rec - mc->bsMR0);
	size = (hdr.bCnt + 3U) & ~3U;
	if (size > ADVFS_BSC_R_SZ - off)
		return ADVFS_E_CORRUPT;
	/* What ends the records moves up with those behind it */
	memmove(rec, rec + size, ADVFS_BSC_R_SZ - off - size);
	memset(mc->bsMR0 + ADVFS_BSC_R_SZ - size, 0, size);
	nm->fixed->indexes++;
	return bmt_put(nm, &b);
}

/* The mcells of a chain have no file any more.  The lists are for the safe
 * repairs. */
static int
cells_leave(struct names *nm, advfs_cell_ref_t c)
{
	uint32_t left = nm->ck->bmt[0].npages * ADVFS_BSPG_CELLS;
	advfs_mcell_t *mc;
	struct bmt b;
	bool more;
	int rc;

	do {
		rc = left-- == 0 ? ADVFS_E_CORRUPT : bmt_get(nm, &c, &b, &mc);
		if (rc != ADVFS_E_OK)
			return rc;
		more = advfs_t64_next(mc, &c);
		memset(&mc->nextMCId, 0, sizeof(mc->nextMCId));
		mc->nextVdIndex = 0;
		mc->linkSegment = 0;
		memset(&mc->tag, 0, sizeof(mc->tag));
		memset(&mc->bfSetTag, 0, sizeof(mc->bfSetTag));
		memset(mc->bsMR0, 0, 4);
		mc->bsMR0[0] = 4;
		rc = bmt_put(nm, &b);
	} while (rc == ADVFS_E_OK && more);
	return rc;
}

/* An index that no directory has: all in it comes from the directory */
static int
index_free(struct names *nm, const struct t64_cure *c)
{
	const advfs_t64_set_t *s = advfs_t64_set_of(nm->ck, c->set);
	const uint32_t page = c->num / ADVFS_TD_TAGS_PG;
	const advfs_t64_xtnts_t *xr;
	advfs_cell_ref_t at, x = { 0, 0, 0 };
	advfs_tag_record_t *r;
	advfs_tdir_pg_t td;
	advfs_tag_t set;
	advfs_mcell_t *mc;
	advfs_file_t f;
	struct bmt b;
	uint32_t seq, i;
	int rc;

	if (s == NULL || page >= s->src.td_pages || advfs_t64_tag(&nm->ck->t,
	    &nm->ck->t.setdir, nm->ck->setdir_pages, s->tag, &set, &at) !=
	    ADVFS_E_OK)
		return ADVFS_E_CORRUPT;
	rc = bmt_get(nm, &c->cell, &b, &mc);
	if (rc != ADVFS_E_OK)
		return rc;
	xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (xr == NULL)
		return ADVFS_E_CORRUPT;
	x.vd = ADVFS_R32(xr->chainVdIndex);
	x.page = xr->chainMCId.page;
	x.cell = xr->chainMCId.cell;
	/* In use without a file, its blocks could be what a file with a hole
	 * lacks */
	rc = advfs_t64_file(s, &c->cell, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	rc = f.map.err != ADVFS_MAP_OK ? ADVFS_E_CORRUPT :
	    advfs_t64_blocks_give(nm->w, nm->ck, &f.map);
	for (i = 0; i < f.map.nrun; i++) {
		if (f.map.run[i].blk != ADVFS_XTNT_TERM)
			nm->fixed->kb += (uint64_t)f.map.run[i].cnt *
			    (ADVFS_PGSZ / 1024U);
	}
	advfs_map_free(&f.map);
	if (rc == ADVFS_E_OK)
		rc = advfs_t64_page(&nm->ck->t, &s->tagdir, page, &td);
	if (rc != ADVFS_E_OK)
		return rc;
	/* The next file with this tag gets another sequence number */
	r = &td.tMapA[c->num % ADVFS_TD_TAGS_PG];
	seq = ADVFS_R16(r->u.inuse.seqNo);
	if (!(seq & ADVFS_TD_IN_USE))
		return ADVFS_E_CORRUPT;
	memset(r, 0, sizeof(*r));
	r->u.free_slot.seqNo = ADVFS_W16((uint16_t)((seq & ~ADVFS_TD_IN_USE) +
	    1U));
	set.num = ADVFS_W32(set.num);
	set.seq = ADVFS_W32(set.seq);
	rc = advfs_t64_change(nm->w, &root_set, &set, &s->tagdir, page, &td);
	if (rc == ADVFS_E_OK)
		rc = cells_leave(nm, c->cell);
	if (rc == ADVFS_E_OK && x.vd != 0)
		rc = cells_leave(nm, x);
	return rc;
}

/* ------------------------------------------------------------------ */
/* Files without a name                                               */
/* ------------------------------------------------------------------ */

/* The name that a file gets.  Those in front have only one. */
static bool
name_make(const struct t64_cure *c, uint32_t try, char *name, size_t size)
{
	static const char *const own[] = { ".tags", "quota.user",
	    "quota.group" };

	if (c->tag.num >= 3U && c->tag.num < 3U + 3U) {
		(void)snprintf(name, size, "%s", own[c->tag.num - 3U]);
		return try == 0;
	}
	if (try == 0)
		(void)snprintf(name, size, "#%u", c->tag.num);
	else
		(void)snprintf(name, size, "#%u.%u", c->tag.num, try);
	return try < MAX_TRIES;
}

/*
 * Look for this name, and for the first free entry with room for it: *page is
 * UINT32_MAX if there is none.
 */
static int
name_look(const struct names *nm, const advfs_file_t *f, const char *name,
    bool *there, uint32_t *page, uint32_t *at)
{
	const uint32_t len = (uint32_t)strlen(name), need = entry_need(len);
	const uint32_t npages = (uint32_t)(f->attr.size / ADVFS_PGSZ);
	uint8_t pg[ADVFS_PGSZ];
	uint32_t p, off, size, own, n;
	int rc;

	*there = false;
	*page = UINT32_MAX;
	*at = 0;
	for (p = 0; p < npages; p++) {
		rc = advfs_t64_page(&nm->ck->t, &f->map, p, pg);
		if (rc != ADVFS_E_OK)
			return rc;
		for (off = 0, n = 0; off < ADVFS_PGSZ; off += size, n++) {
			size = entry_size(pg, off);
			if (size == 0)
				return ADVFS_E_CORRUPT;
			if (!is_free(pg + off)) {
				if (size >= need && get16(pg + off + 6U) ==
				    len && memcmp(pg + off + HEAD, name,
				    len) == 0) {
					*there = true;
					return ADVFS_E_OK;
				}
				continue;
			}
			if (p == 0 && n < 2U)
				continue;	/* for "." and ".." */
			own = off + size == ADVFS_PGSZ ?
			    (uint32_t)sizeof(advfs_dir_block_t) : 0;
			if (*page == UINT32_MAX && size >= need + own) {
				*page = p;
				*at = off;
			}
		}
	}
	return ADVFS_E_OK;
}

/* dir: its primary mcell.  *full: it has no room for the name. */
static int
name_put(struct names *nm, const struct t64_cure *c,
    const advfs_cell_ref_t *dir, bool moved, bool *full)
{
	const advfs_t64_set_t *s = advfs_t64_set_of(nm->ck, c->set);
	uint32_t page = UINT32_MAX, off = 0, try = 0;
	uint8_t pg[ADVFS_PGSZ];
	struct t64_cure up;
	bool there = true;
	advfs_file_t f;
	char name[32];
	int rc;

	*full = false;
	if (s == NULL)
		return ADVFS_E_CORRUPT;
	rc = advfs_t64_file(s, dir, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	if (f.map.err != ADVFS_MAP_OK)
		rc = ADVFS_E_CORRUPT;
	while (rc == ADVFS_E_OK && there)
		rc = name_make(c, try++, name, sizeof(name)) ?
		    name_look(nm, &f, name, &there, &page, &off) :
		    ADVFS_E_CORRUPT;
	if (rc == ADVFS_E_OK && page == UINT32_MAX) {
		*full = true;
		rc = ADVFS_E_CORRUPT;
	}
	if (rc == ADVFS_E_OK)
		rc = advfs_t64_page(&nm->ck->t, &f.map, page, pg);
	if (rc == ADVFS_E_OK)
		rc = entry_use(pg, off, name, &c->tag);
	if (rc == ADVFS_E_OK)
		rc = advfs_t64_change(nm->w, &f.mc.bfSetTag, &f.mc.tag, &f.map,
		    page, pg);
	if (rc == ADVFS_E_OK && moved) {
		up = *c;
		up.kind = CURE_PARENT;
		up.cell = c->file;
		up.tag.num = ADVFS_R32(f.mc.tag.num);
		up.tag.seq = ADVFS_R32(f.mc.tag.seq);
		rc = stat_cure(nm, &up);
		up.kind = CURE_DOTDOT;
		if (rc == ADVFS_E_OK && c->is_dir)
			rc = dir_cure(nm, &up);
	}
	advfs_map_free(&f.map);
	if (rc == ADVFS_E_OK)
		nm->fixed->found++;
	return rc;
}

static int
name_give(struct names *nm, const struct t64_cure *c)
{
	bool full;
	int rc;

	rc = name_put(nm, c, &c->cell, c->other != 0, &full);
	if (full && memcmp(&c->cell, &c->root, sizeof(c->root)) != 0)
		rc = name_put(nm, c, &c->root, true, &full);
	return rc;
}

static int
cure_one(struct names *nm, const struct t64_cure *c)
{
	switch (c->kind) {
	case CURE_NAME:
		return name_give(nm, c);
	case CURE_ALIVE:
	case CURE_PARENT:
	case CURE_LINKS:
		return stat_cure(nm, c);
	case CURE_INDEX:
		return index_leave(nm, c);
	case CURE_UNUSED:
		return index_free(nm, c);
	default:
		return dir_cure(nm, c);
	}
}

int
advfs_t64_cure(advfs_t64_t *w, const struct t64_ck *ck,
    advfs_t64_fixed_t *fixed)
{
	struct names nm = { w, ck, fixed };
	enum t64_cure_kind first = CURE_UNUSED;
	const struct t64_cure *c;
	uint32_t i;
	int rc = ADVFS_E_OK;

	if (ck->ncure == 0)
		return ADVFS_E_CORRUPT;
	for (i = 0; i < ck->ncure; i++) {
		if (ck->cure[i].kind < first)
			first = ck->cure[i].kind;
	}
	for (i = 0; i < ck->ncure && rc == ADVFS_E_OK; i++) {
		c = &ck->cure[i];
		if (c->kind == first)
			rc = cure_one(&nm, c);
	}
	return rc;
}
