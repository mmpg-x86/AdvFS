/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_dom.c -- access to the volumes of an AdvFS domain from userspace.
 * See advfs_dom.h.
 */

/* flock() is not in POSIX */
#define _DEFAULT_SOURCE	1
#define _NETBSD_SOURCE	1

#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "advfs/ods_validate.h"
#include "advfs/ods_tru64.h"
#include "advfs/advfs_errno.h"

#include "advfs5_vol.h"
#include "advfs_dom.h"
#include "advfs_io_posix.h"

#define OVL_BUCKETS	4096U

/*
 * A changed page, either its content or the block to copy it from.  A page
 * that others are copied from has an entry with itself as the source, so that
 * nothing else is copied over it before.
 */
struct advfs_ovl {
	struct advfs_ovl *next;
	uint32_t	  blk;
	uint32_t	  src;
	uint8_t		 *data;		/* NULL: the content of src */
	bool		  copy;		/* the disk does not have it yet */
	uint8_t		  step;		/* when it is written, see W_* */
	uint32_t	  led;		/* BMT: other pages lead to these */
};

/* What an entry was before a change */
struct advfs_undo {
	struct advfs_undo *next;
	advfs_volume_t	  *vol;
	uint32_t	   blk;
	uint32_t	   src;
	uint8_t		  *data;
	bool		   copy;
	bool		   absent;
};

/* ------------------------------------------------------------------ */
/* Pages                                                              */
/* ------------------------------------------------------------------ */

advfs_volume_t *
advfs_dom_vol(const advfs_dom_t *dom, uint32_t vd)
{
	uint32_t i;

	for (i = 0; i < dom->nvol; i++) {
		if (dom->vol[i].vd == vd)
			return &dom->vol[i];
	}
	return NULL;
}

static struct advfs_ovl *
ovl_find(const advfs_volume_t *v, uint32_t blk)
{
	struct advfs_ovl *o;

	for (o = v->ovl[blk % OVL_BUCKETS]; o != NULL; o = o->next) {
		if (o->blk == blk)
			return o;
	}
	return NULL;
}

static struct advfs_ovl *
ovl_get(advfs_dom_t *dom, advfs_volume_t *v, uint32_t blk)
{
	struct advfs_ovl *o = ovl_find(v, blk);

	if (o != NULL)
		return o;
	o = calloc(1, sizeof(*o));
	if (o == NULL)
		return NULL;
	o->blk = blk;
	o->src = blk;
	o->next = v->ovl[blk % OVL_BUCKETS];
	v->ovl[blk % OVL_BUCKETS] = o;
	dom->nchanged++;
	return o;
}

/*
 * The entry of a page that is about to change.  Its old content goes to the
 * list of undos if there is a savepoint, otherwise it is freed.
 */
static struct advfs_ovl *
ovl_change(advfs_dom_t *dom, advfs_volume_t *v, uint32_t blk)
{
	bool absent = ovl_find(v, blk) == NULL;
	struct advfs_undo *u = NULL;
	struct advfs_ovl *o;

	if (dom->savepoint) {
		u = calloc(1, sizeof(*u));
		if (u == NULL)
			return NULL;
	}
	o = ovl_get(dom, v, blk);
	if (o == NULL) {
		free(u);
		return NULL;
	}
	if (u != NULL) {
		u->vol = v;
		u->blk = blk;
		u->src = o->src;
		u->data = o->data;
		u->copy = o->copy;
		u->absent = absent;
		u->next = dom->undo;
		dom->undo = u;
	} else {
		free(o->data);
	}
	o->data = NULL;
	return o;
}

void
advfs_dom_save(advfs_dom_t *dom)
{
	dom->savepoint = true;
}

void
advfs_dom_keep(advfs_dom_t *dom)
{
	struct advfs_undo *u;

	while ((u = dom->undo) != NULL) {
		dom->undo = u->next;
		free(u->data);
		free(u);
	}
	dom->savepoint = false;
}

void
advfs_dom_undo(advfs_dom_t *dom)
{
	struct advfs_ovl *o, **op;
	struct advfs_undo *u;

	while ((u = dom->undo) != NULL) {
		dom->undo = u->next;
		op = &u->vol->ovl[u->blk % OVL_BUCKETS];
		while ((o = *op) != NULL && o->blk != u->blk)
			op = &o->next;
		if (o != NULL) {
			free(o->data);
			o->data = u->data;
			o->src = u->src;
			o->copy = u->copy;
			if (u->absent) {
				*op = o->next;
				free(o);
				dom->nchanged--;
			}
		}
		free(u);
	}
	dom->savepoint = false;
}

static int
vol_read_at(advfs_volume_t *v, uint64_t off, void *buf, size_t len)
{
	int rc = v->io.read(v->io.ctx, off, buf, len);

	if (rc != ADVFS_E_OK && v->nio < UINT32_MAX)
		v->nio++;
	return rc;
}

static int
vol_read_raw(advfs_volume_t *v, uint32_t blk, void *buf)
{
	return vol_read_at(v, (uint64_t)blk * ADVFS_PGSZ, buf, ADVFS_PGSZ);
}

uint32_t
advfs_dom_nio(const advfs_dom_t *dom)
{
	uint32_t i, n = 0;

	for (i = 0; i < dom->nvol; i++)
		n += dom->vol[i].nio;
	return n;
}

/* With the changes that are not written yet */
static int
vol_read(advfs_volume_t *v, uint32_t blk, void *buf)
{
	const struct advfs_ovl *o = ovl_find(v, blk);

	if (o != NULL && o->data != NULL) {
		memcpy(buf, o->data, ADVFS_PGSZ);
		return ADVFS_E_OK;
	}
	return vol_read_raw(v, o != NULL ? o->src : blk, buf);
}

int
advfs_dom_read(advfs_dom_t *dom, uint32_t vd, uint32_t blk, void *buf)
{
	advfs_volume_t *v = advfs_dom_vol(dom, vd);

	if (v == NULL || blk >= v->dev_pgs)
		return ADVFS_E_CORRUPT;
	return vol_read(v, blk, buf);
}

int
advfs_dom_write(advfs_dom_t *dom, uint32_t vd, uint32_t blk, const void *buf)
{
	advfs_volume_t *v = advfs_dom_vol(dom, vd);
	struct advfs_ovl *o;
	uint8_t *data;

	if (v == NULL || blk >= v->pgs)
		return ADVFS_E_CORRUPT;
	data = malloc(ADVFS_PGSZ);
	if (data == NULL)
		return ADVFS_E_NOMEM;
	memcpy(data, buf, ADVFS_PGSZ);
	o = ovl_change(dom, v, blk);
	if (o == NULL) {
		free(data);
		return ADVFS_E_NOMEM;
	}
	o->data = data;
	return ADVFS_E_OK;
}

int
advfs_dom_copy(advfs_dom_t *dom, uint32_t vd, uint32_t src, uint32_t dst,
    bool disk)
{
	advfs_volume_t *v = advfs_dom_vol(dom, vd);
	uint8_t page[ADVFS_PGSZ];
	struct advfs_ovl *o, *from;
	int rc;

	if (v == NULL || src >= v->pgs || dst >= v->pgs)
		return ADVFS_E_CORRUPT;
	from = ovl_find(v, src);
	if ((from != NULL && (from->data != NULL || from->src != src)) ||
	    ovl_find(v, dst) != NULL) {
		/* One that is a copy itself is not on the disk */
		rc = disk && from != NULL && !from->copy ?
		    vol_read_raw(v, src, page) :
		    advfs_dom_read(dom, vd, src, page);
		if (rc == ADVFS_E_OK)
			rc = advfs_dom_write(dom, vd, dst, page);
		if (rc == ADVFS_E_OK)
			ovl_find(v, dst)->copy = true;
		return rc;
	}
	if (from == NULL && ovl_change(dom, v, src) == NULL)
		return ADVFS_E_NOMEM;
	o = ovl_change(dom, v, dst);
	if (o == NULL)
		return ADVFS_E_NOMEM;
	o->src = src;
	o->copy = true;
	return ADVFS_E_OK;
}

bool
advfs_dom_same(advfs_dom_t *dom, uint32_t vd, uint32_t blk, uint32_t vd2,
    uint32_t blk2, bool disk)
{
	int (*rd)(advfs_volume_t *, uint32_t, void *) =
	    disk ? vol_read_raw : vol_read;
	advfs_volume_t *v = advfs_dom_vol(dom, vd);
	advfs_volume_t *v2 = advfs_dom_vol(dom, vd2);
	uint8_t page[ADVFS_PGSZ], page2[ADVFS_PGSZ];

	return v != NULL && v2 != NULL && blk < v->pgs && blk2 < v2->pgs &&
	    rd(v, blk, page) == ADVFS_E_OK &&
	    rd(v2, blk2, page2) == ADVFS_E_OK &&
	    memcmp(page, page2, sizeof(page)) == 0;
}

void
advfs_dom_discard(advfs_dom_t *dom)
{
	struct advfs_ovl *o, *next;
	uint32_t i, b;

	advfs_dom_keep(dom);
	for (i = 0; i < dom->nvol; i++) {
		for (b = 0; dom->vol[i].ovl != NULL && b < OVL_BUCKETS; b++) {
			for (o = dom->vol[i].ovl[b]; o != NULL; o = next) {
				next = o->next;
				free(o->data);
				free(o);
			}
			dom->vol[i].ovl[b] = NULL;
		}
	}
	dom->nchanged = 0;
}

static int
vol_flush(advfs_dom_t *dom)
{
	uint32_t i;
	int rc = ADVFS_E_OK;

	for (i = 0; i < dom->nvol; i++) {
		if (dom->vol[i].io.flush(dom->vol[i].io.ctx) != ADVFS_E_OK)
			rc = ADVFS_E_IO;
	}
	return rc;
}

/* Whether a block is one of a reserved file */
static bool
in_rsv(const advfs_volume_t *v, enum advfs_rsv file, uint32_t blk)
{
	const advfs_run_t *r = v->rsv[file].run;
	uint32_t i;

	for (i = 0; i < v->rsv[file].nrun; i++, r++) {
		if (r->vd == v->vd && r->blk != ADVFS_XTNT_TERM &&
		    blk >= r->blk && blk - r->blk < r->cnt)
			return true;
	}
	return false;
}

/* The steps of advfs_dom_commit(), with a flush behind each */
enum {
	W_COPY,		/* from other blocks, before a write changes those */
	W_NEW,		/* what is new in the bitmaps, and in blocks that were
			 * free; also tags that are freed */
	W_CELLS,	/* new mcells, in places that were free */
	W_BMT,		/* what leads to those; the ones to free stay */
	W_TAGDIR,
	W_CELLS_FREE,
	W_REST,		/* directories, and the bitmaps as they are to be */
	W_LOG_FILL,	/* pages without a record, before one that old pages
			 * could seem to continue */
	W_LOG,
	W_STEPS
};

/* When a changed block has to be written.  What the bitmap on the disk says
 * about it counts, so ask before the first write. */
static int
write_step(advfs_volume_t *v, const struct advfs_ovl *o, uint8_t *step)
{
	uint32_t blk, bit, vd;
	advfs_sbm_page_t pg;
	advfs_log_header_t lh;

	if (o->data == NULL)
		*step = W_COPY;
	else if (v->vd == 1 && in_rsv(v, ADVFS_RSV_LOG, o->blk)) {
		memcpy(&lh, o->data, sizeof(lh));
		*step = ADVFS_R16(lh.pgSafe) == ADVFS_LOG_DIRTY &&
		    lh.curLastRec == 0 ? W_LOG_FILL : W_LOG;
	} else if (in_rsv(v, ADVFS_RSV_BMT, o->blk) ||
	    in_rsv(v, ADVFS_RSV_RBMT, o->blk))
		*step = W_BMT;
	else if (in_rsv(v, ADVFS_RSV_TAGDIR, o->blk))
		*step = W_TAGDIR;
	else
		*step = W_REST;
	if (*step != W_REST ||
	    !advfs_map_find(&v->rsv[ADVFS_RSV_SBM], o->blk / ADVFS_SBM_BITS,
	    &vd, &blk) || vd != v->vd)
		return ADVFS_E_OK;
	if (vol_read_raw(v, blk, &pg) != ADVFS_E_OK)
		return ADVFS_E_IO;
	bit = o->blk % ADVFS_SBM_BITS;
	if (!(ADVFS_R32(pg.map[bit / 32U]) & (1U << (bit % 32U))))
		*step = W_NEW;
	return ADVFS_E_OK;
}

/* Write a block and read it back */
static int
write_block(advfs_volume_t *v, uint32_t blk, const uint8_t *data)
{
	uint8_t back[ADVFS_PGSZ];

	if (v->io.write(v->io.ctx, (uint64_t)blk * ADVFS_PGSZ, data,
	    ADVFS_PGSZ) != ADVFS_E_OK ||
	    vol_read_raw(v, blk, back) != ADVFS_E_OK ||
	    memcmp(data, back, ADVFS_PGSZ) != 0)
		return ADVFS_E_IO;
	return ADVFS_E_OK;
}

/* Allocate in the bitmap on the disk what the new one has more */
static int
write_alloc(advfs_volume_t *v, const struct advfs_ovl *o)
{
	advfs_sbm_page_t pg, new;
	bool more = false;
	uint32_t i;

	if (vol_read_raw(v, o->blk, &pg) != ADVFS_E_OK)
		return ADVFS_E_IO;
	memcpy(&new, o->data, sizeof(new));
	new.xor_val = 0;
	for (i = 0; i < ADVFS_SBM_WORDS; i++) {
		more = more || (new.map[i] & ~pg.map[i]) != 0;
		new.map[i] |= pg.map[i];
		new.xor_val ^= new.map[i];
	}
	return more ? write_block(v, o->blk, (const uint8_t *)&new) :
	    ADVFS_E_OK;
}

/*
 * Free the tags that the new page has not in use any more.  Their mcells can
 * be freed only after that, but a new tag comes behind its mcell.  The slots
 * are missing in the list of free ones until the whole page is written.
 */
static int
write_untag(advfs_volume_t *v, const struct advfs_ovl *o)
{
	advfs_tdir_pg_t pg, new;
	bool less = false;
	uint32_t i;

	if (vol_read_raw(v, o->blk, &pg) != ADVFS_E_OK)
		return ADVFS_E_IO;
	memcpy(&new, o->data, sizeof(new));
	for (i = 1; i < ADVFS_TD_TAGS_PG; i++) {
		if (!(ADVFS_R16(pg.tMapA[i].u.inuse.seqNo) &
		    ADVFS_TD_IN_USE) ||
		    (ADVFS_R16(new.tMapA[i].u.inuse.seqNo) & ADVFS_TD_IN_USE))
			continue;
		pg.tMapA[i] = new.tMapA[i];
		less = true;
	}
	return less ? write_block(v, o->blk, (const uint8_t *)&pg) :
	    ADVFS_E_OK;
}

/* The volume of the mcell that vd, id in an mcell of volume from leads to, or
 * 0.  Older volumes leave the volume out. */
static uint32_t
ref_vd(uint32_t from, uint32_t vd, advfs_mcell_id_t id)
{
	if (vd != 0 || (id.page == 0 && id.cell == 0))
		return vd;
	return from;
}

/* The mcell at *c leads to vd, id: note it if that is on another page */
static void
note_ref(advfs_dom_t *dom, const advfs_cell_ref_t *c, uint32_t vd,
    advfs_mcell_id_t id)
{
	uint32_t blk, bvd;
	advfs_volume_t *v;
	struct advfs_ovl *o;

	vd = ref_vd(c->vd, vd, id);
	v = advfs_dom_vol(dom, vd);
	if (vd == 0 || v == NULL || id.cell >= ADVFS_BSPG_CELLS ||
	    (vd == c->vd && id.page == c->page) ||
	    !advfs_map_find(&v->rsv[ADVFS_RSV_BMT], id.page, &bvd, &blk) ||
	    bvd != vd)
		return;
	o = ovl_find(v, blk);
	if (o != NULL)
		o->led |= 1U << id.cell;
}

/* Find what leads from one BMT page to another on the disk */
static int
find_refs(advfs_dom_t *dom)
{
	const advfs_extent_rec_t *xr;
	const advfs_mcell_t *mc;
	advfs_bmt_page_t pg;
	advfs_cell_ref_t c;
	uint32_t i, vd, blk;

	for (i = 0; i < dom->nvol; i++) {
		c.vd = dom->vol[i].vd;
		for (c.page = 0; c.page < dom->vol[i].rsv[ADVFS_RSV_BMT].npages;
		    c.page++) {
			if (!advfs_map_find(&dom->vol[i].rsv[ADVFS_RSV_BMT],
			    c.page, &vd, &blk) || vd != c.vd)
				continue;
			if (vol_read_raw(&dom->vol[i], blk, &pg) !=
			    ADVFS_E_OK)
				return ADVFS_E_IO;
			for (c.cell = 0; c.cell < ADVFS_BSPG_CELLS; c.cell++) {
				mc = &pg.bsMCA[c.cell];
				if (mc->tag.num == 0)
					continue;
				note_ref(dom, &c, ADVFS_R16(mc->nextVdIndex),
				    mc->nextMCId);
				xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS,
				    sizeof(*xr), NULL);
				if (xr != NULL)
					note_ref(dom, &c,
					    ADVFS_R32(xr->chainVdIndex),
					    xr->chainMCId);
			}
		}
	}
	return ADVFS_E_OK;
}

/* The bit of the mcell that vd, id leads to, if that is on the same page */
static uint32_t
bit_here(const advfs_volume_t *v, const advfs_bmt_page_t *pg, uint32_t vd,
    advfs_mcell_id_t id)
{
	return ref_vd(v->vd, vd, id) == v->vd && id.page == pg->pageId &&
	    id.cell < ADVFS_BSPG_CELLS ? 1U << id.cell : 0;
}

/*
 * Which mcells of the page on the disk have to stay when what leads to the new
 * ones is written: those that another page can still lead to, and what these
 * lead to, if the new page has nothing else in their place.  Only extents: the
 * tag directory leads to the others.
 */
static uint32_t
cells_led(const advfs_volume_t *v, const struct advfs_ovl *o,
    const advfs_bmt_page_t *pg, const advfs_bmt_page_t *new)
{
	uint32_t i, led = o->led, before;
	const advfs_extent_rec_t *xr;
	const advfs_mcell_t *mc;

	for (i = 0; i < ADVFS_BSPG_CELLS; i++) {
		if (advfs_rec_find(&pg->bsMCA[i], ADVFS_BSR_XTRA_XTNTS,
		    offsetof(advfs_xtra_xt_t, bsXA), NULL) == NULL)
			led |= 1U << i;
	}
	do {
		before = led;
		for (i = 0; i < ADVFS_BSPG_CELLS; i++) {
			mc = &pg->bsMCA[i];
			if (!(led & (1U << i)) || mc->tag.num == 0 ||
			    new->bsMCA[i].tag.num != 0)
				continue;
			led |= bit_here(v, pg, ADVFS_R16(mc->nextVdIndex),
			    mc->nextMCId);
			xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr),
			    NULL);
			if (xr != NULL)
				led |= bit_here(v, pg,
				    ADVFS_R32(xr->chainVdIndex),
				    xr->chainMCId);
		}
	} while (led != before);
	return led;
}

/*
 * Write a BMT page in three steps.  The chain of a file can go through several
 * pages, so an mcell must be there before another page leads to it, and stay
 * as long as one can still lead to it.  This works if a repair puts new mcells
 * only in places that are free on the disk, or if it changes a chain that is
 * on one page.
 */
static int
write_bmt(advfs_volume_t *v, const struct advfs_ovl *o, int step)
{
	advfs_bmt_page_t pg, new;
	advfs_mcell_id_t next;
	bool kept = false;
	uint32_t i, led, n = 0;

	if (vol_read_raw(v, o->blk, &pg) != ADVFS_E_OK)
		return ADVFS_E_IO;
	memcpy(&new, o->data, sizeof(new));
	led = cells_led(v, o, &pg, &new);
	/* A page that makes no sense has no mcells to keep */
	for (i = 0; step != W_CELLS_FREE && i < ADVFS_BSPG_CELLS &&
	    advfs_bmt_page_validate(&pg) == ADVFS_E_OK; i++) {
		if (pg.bsMCA[i].tag.num == 0 ||
		    (step == W_BMT && (new.bsMCA[i].tag.num != 0 ||
		    !(led & (1U << i)))))
			continue;
		new.bsMCA[i] = pg.bsMCA[i];
		kept = true;
	}
	if (kept) {
		memset(&next, 0, sizeof(next));
		for (i = ADVFS_BSPG_CELLS; i-- > 0;) {
			/* 0/0 ends the list, so it is never in it */
			if (new.bsMCA[i].tag.num != 0 ||
			    (new.pageId == 0 && i == 0))
				continue;
			new.bsMCA[i].nextMCId = next;
			next.cell = i & 0x1fU;
			next.page = new.pageId;
			n++;
		}
		new.nextfreeMCId = next;
		new.freeMcellCnt = ADVFS_W32(n);
	}
	return memcmp(&pg, &new, sizeof(pg)) == 0 ? ADVFS_E_OK :
	    write_block(v, o->blk, (const uint8_t *)&new);
}

/* One step of advfs_dom_commit() for one block */
static int
write_ovl(advfs_volume_t *v, const struct advfs_ovl *o, int step)
{
	uint8_t page[ADVFS_PGSZ];

	if (step == W_NEW && o->step == W_REST &&
	    in_rsv(v, ADVFS_RSV_SBM, o->blk))
		return write_alloc(v, o);
	if (step == W_NEW && o->step == W_TAGDIR)
		return write_untag(v, o);
	if ((step == W_CELLS || step == W_BMT || step == W_CELLS_FREE) &&
	    o->step == W_BMT && in_rsv(v, ADVFS_RSV_BMT, o->blk))
		return write_bmt(v, o, step);
	if (o->step != step || (step == W_COPY && o->src == o->blk))
		return ADVFS_E_OK;
	if (step != W_COPY)
		return write_block(v, o->blk, o->data);
	if (vol_read_raw(v, o->src, page) != ADVFS_E_OK)
		return ADVFS_E_IO;
	return write_block(v, o->blk, page);
}

/* Whether one was given to a loop device after it was opened */
static bool
now_in_use(const advfs_dom_t *dom)
{
	struct stat st;
	uint32_t i;

	for (i = 0; i < dom->nvol; i++) {
		if (fstat(dom->vol[i].fd, &st) != 0 ||
		    !advfs_image_in_use(&st))
			continue;
		fprintf(stderr, "%s: it is in use by a loop device\n",
		    dom->vol[i].path);
		return true;
	}
	return false;
}

/*
 * Write the changes, in an order that leaves something that can be repaired
 * if it ends half way.  First the copies, because a later write can change the
 * page they are made from.  Then what is allocated, then the new mcells, those
 * that lead to them, the tags, and the names of those.  Mcells are freed behind
 * the tags, if another page can lead to them.  So nothing leads to something
 * that is not on the disk yet, or not any more.  The journal is last: it is not
 * marked clean before what it was replayed to is on the disk.  After an error
 * the changes stay in memory; what is on the disk is a mix of old and new
 * pages.
 */
int
advfs_dom_commit(advfs_dom_t *dom)
{
	struct advfs_ovl *o;
	advfs_volume_t *v;
	uint32_t i, b;
	int step;

	if (dom->nchanged == 0)
		return ADVFS_E_OK;
	if (!dom->rw || advfs_dom_nio(dom) > 0 || now_in_use(dom))
		return ADVFS_E_IO;
	advfs_dom_keep(dom);		/* there is no way back from here */

	for (i = 0; i < dom->nvol; i++) {
		v = &dom->vol[i];
		for (b = 0; b < OVL_BUCKETS; b++) {
			for (o = v->ovl[b]; o != NULL; o = o->next) {
				if (write_step(v, o, &o->step) != ADVFS_E_OK)
					return ADVFS_E_IO;
				o->led = 0;
			}
		}
	}
	if (find_refs(dom) != ADVFS_E_OK)
		return ADVFS_E_IO;
	for (step = W_COPY; step < W_STEPS; step++) {
		for (i = 0; i < dom->nvol; i++) {
			v = &dom->vol[i];
			for (b = 0; b < OVL_BUCKETS; b++) {
				for (o = v->ovl[b]; o != NULL; o = o->next) {
					if (write_ovl(v, o, step) !=
					    ADVFS_E_OK)
						return ADVFS_E_IO;
				}
			}
		}
		if (vol_flush(dom) != ADVFS_E_OK)
			return ADVFS_E_IO;
		/*
		 * The copies are on the disk.  If the next step fails half
		 * way their sources can have changed, so forget those.
		 */
		for (i = 0; step == W_COPY && i < dom->nvol; i++) {
			for (b = 0; b < OVL_BUCKETS; b++) {
				for (o = dom->vol[i].ovl[b]; o != NULL;
				    o = o->next)
					o->src = o->blk;
			}
		}
	}
	advfs_dom_discard(dom);
	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* Mcells                                                             */
/* ------------------------------------------------------------------ */

int
advfs_rsv_read(advfs_dom_t *dom, uint32_t vd, enum advfs_rsv file,
    uint32_t page, void *buf)
{
	const advfs_volume_t *v = advfs_dom_vol(dom, vd);
	uint32_t blk, bvd;

	/* The first RBMT page has a fixed place; all else is found from it */
	if (v != NULL && file == ADVFS_RSV_RBMT && page == 0)
		return advfs_dom_read(dom, vd, MSFS_RESERVED_BLKS, buf);
	if (v == NULL || !advfs_map_find(&v->rsv[file], page, &bvd, &blk))
		return ADVFS_E_CORRUPT;
	return advfs_dom_read(dom, bvd, blk, buf);
}

int
advfs_rsv_read_disk(advfs_dom_t *dom, uint32_t vd, enum advfs_rsv file,
    uint32_t page, void *buf)
{
	advfs_volume_t *v = advfs_dom_vol(dom, vd);
	uint32_t blk, bvd;

	if (v == NULL || !advfs_map_find(&v->rsv[file], page, &bvd, &blk))
		return ADVFS_E_CORRUPT;
	v = advfs_dom_vol(dom, bvd);
	return v == NULL || blk >= v->pgs ? ADVFS_E_CORRUPT :
	    vol_read_raw(v, blk, buf);
}

int
advfs_rsv_write(advfs_dom_t *dom, uint32_t vd, enum advfs_rsv file,
    uint32_t page, const void *buf)
{
	const advfs_volume_t *v = advfs_dom_vol(dom, vd);
	uint32_t blk, bvd;

	if (v != NULL && file == ADVFS_RSV_RBMT && page == 0)
		return advfs_dom_write(dom, vd, MSFS_RESERVED_BLKS, buf);
	if (v == NULL || !advfs_map_find(&v->rsv[file], page, &bvd, &blk))
		return ADVFS_E_CORRUPT;
	return advfs_dom_write(dom, bvd, blk, buf);
}

void *
advfs_rec_find(const advfs_mcell_t *mc, uint32_t type, size_t min,
    uint32_t *len)
{
	uint32_t off = 0, step;
	advfs_mcell_rec_t hdr;

	while (off + sizeof(hdr) <= ADVFS_BSC_R_SZ) {
		memcpy(&hdr, mc->bsMR0 + off, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL || hdr.bCnt < sizeof(hdr) ||
		    hdr.bCnt > ADVFS_BSC_R_SZ - off)
			return NULL;
		if (hdr.type == type) {
			if (hdr.bCnt - sizeof(hdr) < min)
				return NULL;
			if (len != NULL)
				*len = hdr.bCnt - (uint32_t)sizeof(hdr);
			return (void *)(uintptr_t)(mc->bsMR0 + off +
			    sizeof(hdr));
		}
		step = (hdr.bCnt + 3U) & ~3U;
		off += step;
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Extent maps                                                        */
/* ------------------------------------------------------------------ */

void
advfs_map_free(advfs_map_t *map)
{
	free(map->run);
	free(map->cell);
	memset(map, 0, sizeof(*map));
}

const advfs_run_t *
advfs_map_run(const advfs_map_t *map, uint32_t page)
{
	uint32_t lo = 0, hi = map->nrun;

	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2U;
		const advfs_run_t *r = &map->run[mid];

		if (page < r->page)
			hi = mid;
		else if (page - r->page >= r->cnt)
			lo = mid + 1U;
		else
			return r;
	}
	return NULL;
}

bool
advfs_map_find(const advfs_map_t *map, uint32_t page, uint32_t *vd,
    uint32_t *blk)
{
	const advfs_run_t *r = advfs_map_run(map, page);

	if (r == NULL || r->blk == ADVFS_XTNT_TERM)
		return false;
	*vd = r->vd;
	*blk = r->blk + (page - r->page);
	return true;
}

static int
map_fail(advfs_map_t *map, enum advfs_map_err err, const char *why)
{
	map->err = err;
	map->why = why;
	return err == ADVFS_MAP_IO ? ADVFS_E_IO : ADVFS_E_CORRUPT;
}

static int
map_add_cell(advfs_map_t *map, const advfs_cell_ref_t *c)
{
	if (map->ncell == map->ncell_alloc) {
		uint32_t n = map->ncell_alloc ? map->ncell_alloc * 2U : 2U;
		advfs_cell_ref_t *p = realloc(map->cell, n * sizeof(*p));

		if (p == NULL)
			return map_fail(map, ADVFS_MAP_IO, "needs more memory");
		map->cell = p;
		map->ncell_alloc = n;
	}
	map->cell[map->ncell++] = *c;
	return ADVFS_E_OK;
}

/*
 * Add one entry.  An entry says where a run starts; the next one, which can
 * be in another mcell, where it ends.  The kernel module also takes a map that
 * starts behind page 0, with a hole in front, and runs without a page.
 */
static int
map_add_entry(advfs_dom_t *dom, advfs_map_t *map, const advfs_cell_ref_t *c,
    uint32_t idx, const advfs_extent_t *x, uint32_t *last_blk)
{
	uint32_t page = ADVFS_R32(x->bfPage), blk = ADVFS_R32(x->vdBlk);

	if (page < map->npages)
		return map_fail(map, ADVFS_MAP_ORDER,
		    "has pages out of order");

	if (map->nent == 0) {
		*last_blk = ADVFS_XTNT_TERM;
		map->last_cell = *c;
		map->last_idx = idx;
		if (page > 0)
			map->odd = "has an extent map that starts behind "
			    "page 0";
	} else if (page == map->npages && map->open) {
		map->odd = "has an extent without pages";
	} else if (page > map->npages && !map->open &&
	    blk == ADVFS_XTNT_TERM) {
		/* The module joins them, and has none at the end */
		map->odd = "has a hole at the end, or two in a row";
	}
	if (page > map->npages) {
		const advfs_volume_t *v = advfs_dom_vol(dom,
		    map->last_cell.vd);
		uint32_t cnt = page - map->npages, i;
		uint64_t total = 0;
		bool hole = *last_blk == ADVFS_XTNT_TERM ||
		    *last_blk == ADVFS_PERM_HOLE_START;
		advfs_run_t *r;

		/* The entries behind a wrong block can still be good */
		if (!hole && (v == NULL || *last_blk >= v->pgs ||
		    cnt > v->pgs - *last_blk)) {
			(void)map_fail(map, ADVFS_MAP_RANGE,
			    "has blocks outside of the volume");
			hole = true;
		}
		/* Entries with the same blocks could go on without an end */
		for (i = 0; i < dom->nvol; i++)
			total += dom->vol[i].pgs;
		if (!hole && (uint64_t)map->nblks + cnt > total)
			return map_fail(map, ADVFS_MAP_ORDER,
			    "has more blocks than the domain");
		if (map->nrun == map->nrun_alloc) {
			uint32_t n = map->nrun_alloc ?
			    map->nrun_alloc * 2U : 4U;

			r = realloc(map->run, n * sizeof(*r));
			if (r == NULL)
				return map_fail(map, ADVFS_MAP_IO,
				    "needs more memory");
			map->run = r;
			map->nrun_alloc = n;
		}
		r = &map->run[map->nrun++];
		r->page = map->npages;
		r->cnt = cnt;
		r->blk = hole ? ADVFS_XTNT_TERM : *last_blk;
		r->vd = map->last_cell.vd;
		r->cell = map->last_cell;
		r->idx = map->last_idx;
		if (!hole)
			map->nblks += cnt;
	}
	map->npages = page;
	map->last_cell = *c;
	map->last_idx = idx;
	map->nent++;
	map->open = blk != ADVFS_XTNT_TERM;
	*last_blk = blk;
	return ADVFS_E_OK;
}

/*
 * Read the extent map that starts in the mcell prim.  On an error the map
 * has everything in front of it; a run outside of the volume becomes a hole.
 * tag_num is what the chained mcells must have; the tags of reserved bitfiles
 * are not compared.
 */
int
advfs_map_load(advfs_dom_t *dom, enum advfs_rsv file,
    const advfs_cell_ref_t *prim, uint32_t tag_num, advfs_map_t *map)
{
	uint8_t buf[ADVFS_PGSZ];
	const advfs_bmt_page_t *pg = (const void *)buf;
	const advfs_mcell_t *mc;
	const advfs_extent_rec_t *xr;
	const advfs_xtra_xt_t *xx;
	advfs_cell_ref_t cur = *prim, next;
	uint32_t depth, i, n, len, blk = ADVFS_XTNT_TERM;
	uint32_t room;
	int rc;

	advfs_map_free(map);
	for (depth = 0; ; depth++) {
		if (depth > ADVFS_MAX_CHAIN)
			return map_fail(map, ADVFS_MAP_CHAIN,
			    "has a chain of mcells without an end");
		if (cur.cell >= ADVFS_BSPG_CELLS)
			return map_fail(map, ADVFS_MAP_CHAIN,
			    "continues in a cell that cannot exist");
		rc = advfs_rsv_read(dom, cur.vd, file, cur.page, buf);
		if (rc == ADVFS_E_CORRUPT)
			return map_fail(map, ADVFS_MAP_CHAIN,
			    "continues outside of the BMT");
		if (rc != ADVFS_E_OK)
			return map_fail(map, ADVFS_MAP_IO, "cannot be read");
		if (advfs_bmt_page_validate(pg) != ADVFS_E_OK)
			return map_fail(map, ADVFS_MAP_CHAIN,
			    "continues on a damaged BMT page");
		mc = &pg->bsMCA[cur.cell];
		if (file == ADVFS_RSV_BMT && ADVFS_R32(mc->tag.num) != tag_num)
			return map_fail(map, ADVFS_MAP_CHAIN,
			    "continues in the mcell of another file");

		if (depth == 0) {
			xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr),
			    NULL);
			if (xr == NULL ||
			    ADVFS_R16(xr->firstXtnt.xCnt) > ADVFS_BMT_XTNTS)
				return map_fail(map, ADVFS_MAP_NOREC,
				    "has no valid extent record");
			rc = map_add_cell(map, &cur);
			n = ADVFS_R16(xr->firstXtnt.xCnt);
			for (i = 0; i < n && rc == ADVFS_E_OK; i++)
				rc = map_add_entry(dom, map, &cur, i,
				    &xr->firstXtnt.bsXA[i], &blk);
			next.vd = ADVFS_R32(xr->chainVdIndex);
			next.page = xr->chainMCId.page;
			next.cell = xr->chainMCId.cell;
		} else {
			xx = advfs_rec_find(mc, ADVFS_BSR_XTRA_XTNTS,
			    offsetof(advfs_xtra_xt_t, bsXA), &len);
			if (xx == NULL)
				return map_fail(map, ADVFS_MAP_CHAIN,
				    "continues in a mcell without extents");
			room = (len - (uint32_t)offsetof(advfs_xtra_xt_t,
			    bsXA)) / (uint32_t)sizeof(advfs_extent_t);
			n = ADVFS_R16(xx->xCnt);
			if (n > ADVFS_BMT_XTRA_XTNTS || n > room)
				return map_fail(map, ADVFS_MAP_CHAIN,
				    "continues in a mcell with a wrong count");
			rc = map_add_cell(map, &cur);
			if (n == 0)
				map->odd = "has an mcell without extents";
			for (i = 0; i < n && rc == ADVFS_E_OK; i++)
				rc = map_add_entry(dom, map, &cur, i,
				    &xx->bsXA[i], &blk);
			next.vd = ADVFS_R16(mc->nextVdIndex);
			next.page = mc->nextMCId.page;
			next.cell = mc->nextMCId.cell;
		}
		if (rc != ADVFS_E_OK)
			return rc;
		if (next.page == 0 && next.cell == 0)
			break;
		/* Older volumes leave the volume out.  The metadata of a
		 * volume is all on it, whatever is here. */
		if (next.vd == 0 || file == ADVFS_RSV_RBMT)
			next.vd = cur.vd;
		cur = next;
	}
	if (map->nent == 0)
		map->odd = "has an extent map without an entry";
	else if (map->npages == 0 && (map->last_cell.vd != prim->vd ||
	    map->last_cell.page != prim->page ||
	    map->last_cell.cell != prim->cell))
		map->odd = "has a chain of mcells without a page";
	if (map->open)
		return map_fail(map, ADVFS_MAP_END,
		    "has a last extent without an end");
	return map->err == ADVFS_MAP_OK ? ADVFS_E_OK : ADVFS_E_CORRUPT;
}

/* ------------------------------------------------------------------ */
/* Domain                                                             */
/* ------------------------------------------------------------------ */

#ifdef __linux__
/* What a loop device uses can be mounted without any sign of it on the image
 * or device itself */
bool
advfs_image_in_use(const struct stat *st)
{
	char path[512], target[4096];
	struct dirent *de;
	struct stat bst;
	bool found = false;
	size_t n;
	FILE *fp;
	DIR *d;

	d = opendir("/sys/block");
	if (d == NULL)
		return false;
	while (!found && (de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "loop", 4) != 0)
			continue;
		snprintf(path, sizeof(path),
		    "/sys/block/%s/loop/backing_file", de->d_name);
		fp = fopen(path, "r");
		if (fp == NULL)
			continue;
		if (fgets(target, sizeof(target), fp) != NULL) {
			n = strcspn(target, "\n");
			target[n] = '\0';
			if (stat(target, &bst) != 0)
				;	/* the file was removed */
			else if (S_ISBLK(st->st_mode))
				found = S_ISBLK(bst.st_mode) &&
				    bst.st_rdev == st->st_rdev;
			else
				found = bst.st_dev == st->st_dev &&
				    bst.st_ino == st->st_ino;
		}
		fclose(fp);
	}
	closedir(d);
	return found;
}
#else
bool
advfs_image_in_use(const struct stat *st)
{
	(void)st;
	return false;
}
#endif

/*
 * Keep other programs from changing the file until it is closed: the offsets
 * that one repair has read are wrong after another.  Some file systems have no
 * locks.  Not a lock of fcntl(), which ends with the first close of the file.
 *
 * udev holds a lock on a device for a moment, whenever a program that could
 * write to it has closed it.
 */
bool
advfs_fd_lock(int fd, const char *path)
{
	const struct timespec moment = { 0, 100000000L };
	struct stat st;
	int tries = fstat(fd, &st) == 0 && S_ISBLK(st.st_mode) ? 50 : 1;

	for (;;) {
		if (flock(fd, LOCK_EX | LOCK_NB) == 0 || errno == ENOLCK ||
		    errno == EINVAL || errno == EOPNOTSUPP)
			return true;
		if (errno != EWOULDBLOCK || --tries == 0)
			break;
		(void)nanosleep(&moment, NULL);
	}
	fprintf(stderr, "%s: %s\n", path, errno == EWOULDBLOCK ?
	    "another program is changing it" : strerror(errno));
	return false;
}

/* The first page of metadata of Tru64, which is there even if the superblock is
 * lost: the reserved files in it have their volume in their tags */
static bool
page_tru64(advfs_volume_t *v)
{
	const uint64_t at = (uint64_t)MSFS_RESERVED_BLKS * ADVFS_BS_BLKSIZE;
	advfs_bmt_page_t pg;
	uint32_t i, tag, vd = 0;

	if (vol_read_at(v, at, &pg, sizeof(pg)) != 0 ||
	    pg.pageId != 0 || pg.megaVersion < ADVFS_T64_GUESS_VERSION ||
	    pg.megaVersion > LAST_VALID_FS_VERSION)
		return false;
	for (i = 0; i < ADVFS_T64_RSVD_TAGS - 2U; i++) {
		tag = 0U - ADVFS_R32(pg.bsMCA[i].tag.num);
		if (i == 0)
			vd = tag / ADVFS_T64_RSVD_TAGS;
		if (tag != vd * ADVFS_T64_RSVD_TAGS + i)
			return false;
	}
	return vd > 0 && vd <= ADVFS_MAX_VDI;
}

/* Whether Tru64 UNIX made the volume.  mkfs_advfs clears the place where that
 * has its magic number, but the module does not when it adds a volume to a
 * domain.  So it only counts without a superblock of ours, and without the
 * volume attributes that fsck can repair one from. */
static bool
vol_tru64(advfs_volume_t *v)
{
	advfs_bmt_page_t pg;
	uint32_t old, our, dr;
	const uint64_t sb = (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ;

	return ((vol_read_at(v, ADVFS_TRU64_MAGIC_OFF, &old,
	    sizeof(old)) == 0 && ADVFS_R32(old) == MSFS_MAGIC) ||
	    page_tru64(v)) &&
	    vol_read_at(v, sb + MSFS_MAGIC_OFFSET, &our,
	    sizeof(our)) == 0 && ADVFS_R32(our) != MSFS_MAGIC &&
	    vol_read_at(v, sb + ADVFS_DOMAIN_ROOT_OFF, &dr,
	    sizeof(dr)) == 0 && ADVFS_R32(dr) != MSFS_MAGIC &&
	    vol_read_at(v, (uint64_t)MSFS_RESERVED_BLKS * ADVFS_PGSZ,
	    &pg, sizeof(pg)) == 0 &&
	    (advfs_bmt_page_validate(&pg) != ADVFS_E_OK ||
	    advfs_rec_find(&pg.bsMCA[ADVFS_RBMT_ATTR_CELL], ADVFS_BSR_VD_ATTR,
	    sizeof(advfs_vol_attr_t), NULL) == NULL);
}

/*
 * Whether the volume has a newer version of the format, or can have one and is
 * to be written.  A volume that is changed to version 5 gets copies of the new
 * header first.  The old superblock counts until the new one takes its place,
 * and so does one that mkfs_advfs has written later.  But if it is damaged,
 * then nothing is written as long as anything can be left of version 5.
 */
static bool
vol_newer(const advfs_dom_t *dom, advfs_volume_t *v, bool quiet)
{
	static const char *const newer = "this volume has version 5 of the "
	    "format, or a newer one, which these tools do not know";
	const uint64_t sb = (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ;
	const char *what = newer;
	enum advfs5_kind kind = ADVFS5_KIND_YES;
	advfs_domain_root_t dr;
	advfs5_copy_t c;
	bool good = false;

	/* A version number that is only damaged does not fit to the checksum */
	if (vol_read_at(v, sb + ADVFS_DOMAIN_ROOT_OFF, &dr, sizeof(dr)) != 0) {
		memset(&dr, 0, sizeof(dr));
		kind = advfs5_vol_kind(v->fd);
	} else if (ADVFS_R32(dr.magic) != MSFS_MAGIC || ADVFS_R32(dr.crc32c) !=
	    advfs_crc32c(&dr, offsetof(advfs_domain_root_t, crc32c))) {
		kind = advfs5_vol_kind(v->fd);
	} else if (ADVFS_R32(dr.ods_version) <= LAST_VALID_FS_VERSION) {
		kind = ADVFS5_KIND_NO;
		good = true;
	}
	/* Copies can be anywhere, and a repair would write over them */
	if (kind == ADVFS5_KIND_NO && dom->rw && !good && !vol_tru64(v)) {
		fprintf(stderr, "%s: the superblock is damaged: looking for a "
		    "header of version 5 on the whole volume, which can take "
		    "long\n", v->path);
		if (advfs5_hdrs_any(v->fd, advfs_io_posix_size(v->fd), &c)) {
			fprintf(stderr, "%s: byte %" PRIu64 ": %s\n", v->path,
			    c.pos, c.err != 0 ? strerror(c.err) :
			    "a header of version 5, or what is left of one");
			kind = ADVFS5_KIND_UNSURE;
		}
	}
	switch (kind) {
	case ADVFS5_KIND_NO:
		return false;
	case ADVFS5_KIND_YES:
		/* But not one after that */
		if (quiet && ADVFS_R32(dr.magic) != MSFS_MAGIC)
			return true;
		if (ADVFS_R32(dr.magic) != ADVFS_MAGIC_V5 &&
		    ADVFS_R32(dr.magic) != MSFS_MAGIC)
			what = "the superblock is damaged, and there is a copy "
			    "of one of version 5: the volume has version 5 of "
			    "the format, which these tools do not know, or "
			    "version 4 and its change to version 5 was "
			    "interrupted";
		fprintf(stderr, "%s: %s; nothing was changed\n", v->path,
		    what);
		return true;
	case ADVFS5_KIND_UNSURE:
		v->doubt = true;
		break;
	}
	fprintf(stderr, "%s: the superblock is damaged, and there is a header "
	    "of version 5 or a place for one that cannot be read: the volume "
	    "can have version 5 of the format, or version 4%s\n",
	    v->path, dom->rw ? "; nothing was changed" : ".  It is read as "
	    "one of version 4, and must not be repaired");
	return dom->rw;
}

static int
vol_open(advfs_dom_t *dom, advfs_volume_t *v, const char *path, int flags)
{
	struct stat st;
	bool busy = false;
	uint64_t sz;
	int fd;

	v->fd = -1;
	v->path = strdup(path);
	v->ovl = calloc(OVL_BUCKETS, sizeof(*v->ovl));
	if (v->path == NULL || v->ovl == NULL) {
		fprintf(stderr, "%s: out of memory\n", path);
		return ADVFS_E_NOMEM;
	}

	/* Linux refuses O_EXCL on a device that is mounted or claimed */
	if (stat(path, &st) == 0 && S_ISBLK(st.st_mode)) {
		fd = open(path, (dom->rw ? O_RDWR : O_RDONLY) | O_EXCL);
		if (fd < 0 && errno == EBUSY) {
			busy = true;
			if (!dom->rw)
				fd = open(path, O_RDONLY);
		}
	} else {
		fd = open(path, dom->rw ? O_RDWR : O_RDONLY);
	}
	if (fd < 0) {
		fprintf(stderr, "%s: %s\n", path, busy ?
		    "the device is mounted or in use" : strerror(errno));
		return ADVFS_E_IO;
	}
	v->fd = fd;

	if (fstat(fd, &st) != 0 ||
	    (!S_ISBLK(st.st_mode) && !S_ISREG(st.st_mode))) {
		fprintf(stderr, "%s: not a block device or an image file\n",
		    path);
		return ADVFS_E_IO;
	}
	if (dom->rw && !advfs_fd_lock(fd, path))
		return ADVFS_E_IO;
	v->is_blk = S_ISBLK(st.st_mode);
	if (advfs_image_in_use(&st)) {
		busy = true;
		if (dom->rw) {
			fprintf(stderr, "%s: it is in use by a loop "
			    "device\n", path);
			return ADVFS_E_IO;
		}
	}
	if (busy)
		dom->in_use = true;

	sz = advfs_io_posix_size(fd);
	if (sz < (uint64_t)(MSFS_RESERVED_BLKS + 1U) * ADVFS_PGSZ) {
		fprintf(stderr, "%s: too small for an AdvFS volume\n", path);
		return ADVFS_E_IO;
	}
	/* The last two block numbers have another meaning in extent maps */
	v->dev_pgs = sz / ADVFS_PGSZ >= ADVFS_PERM_HOLE_START ?
	    ADVFS_PERM_HOLE_START : (uint32_t)(sz / ADVFS_PGSZ);
	v->pgs = v->dev_pgs;
	advfs_io_posix_init(&v->io, &v->fd);
	if ((flags & ADVFS_DOM_OVER) == 0 &&
	    vol_newer(dom, v, (flags & ADVFS_DOM_NEWER) != 0))
		return ADVFS_E_BAD_VERSION;
	return ADVFS_E_OK;
}

/* Pages of the storage bitmap, 0 if its map is not a simple one */
static uint32_t
sbm_pages(const advfs_bmt_page_t *rbmt)
{
	const advfs_extent_rec_t *xr = advfs_rec_find(
	    &rbmt->bsMCA[ADVFS_RSV_SBM], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);

	if (xr == NULL || xr->chainVdIndex != 0 ||
	    ADVFS_R16(xr->firstXtnt.xCnt) != 2 ||
	    ADVFS_R32(xr->firstXtnt.bsXA[1].vdBlk) != ADVFS_XTNT_TERM)
		return 0;
	return ADVFS_R32(xr->firstXtnt.bsXA[1].bfPage);
}

/* What a volume other than the first says about itself.  False if that is
 * damaged. */
static bool
vol_self(advfs_dom_t *dom, const advfs_volume_t *v, advfs_vol_member_t *vm)
{
	uint8_t buf[ADVFS_PGSZ];

	if (advfs_dom_read(dom, v->vd, MSFS_FAKE_SB_BLK, buf) != ADVFS_E_OK)
		return false;
	memcpy(vm, buf + ADVFS_VOL_MEMBER_TBL_OFF, sizeof(*vm));
	return advfs_vol_member_validate(vm, 0) == ADVFS_E_OK &&
	    ADVFS_R32(vm->vdIndex) == v->vd;
}

bool
advfs_vol_member(advfs_dom_t *dom, const advfs_volume_t *v,
    const advfs_domain_id_t *id)
{
	advfs_vol_member_t vm;

	return v->vd == 1 || (vol_self(dom, v, &vm) &&
	    memcmp(&vm.vdMntId, id, sizeof(*id)) == 0);
}

const advfs_volume_t *
advfs_dom_foreign(advfs_dom_t *dom, bool sure)
{
	uint8_t buf[ADVFS_PGSZ];
	const advfs_bmt_page_t *pg = (const void *)buf;
	const advfs_domain_attr_t *da;
	advfs_vol_member_t vm;
	advfs_domain_root_t dr;
	uint32_t i;
	bool ok;

	/* Without the id no volume is known to belong to it.  The RBMT has it
	 * too. */
	ok = advfs_dom_read(dom, 1, MSFS_FAKE_SB_BLK, buf) == ADVFS_E_OK;
	if (ok) {
		memcpy(&dr, buf, sizeof(dr));
		ok = advfs_domain_root_validate(&dr) == ADVFS_E_OK;
	}
	if (!ok && advfs_dom_read(dom, 1, MSFS_RESERVED_BLKS, buf) ==
	    ADVFS_E_OK && advfs_bmt_page_validate(pg) == ADVFS_E_OK) {
		da = advfs_rec_find(&pg->bsMCA[ADVFS_RBMT_ATTR_CELL],
		    ADVFS_BSR_DMN_ATTR, sizeof(*da), NULL);
		if (da != NULL) {
			dr.domain_id = da->bfDomainId;
			ok = true;
		}
	}
	if (sure && !ok)
		return NULL;
	for (i = 0; i < dom->nvol; i++) {
		if (dom->vol[i].vd == 1 || (ok &&
		    advfs_vol_member(dom, &dom->vol[i], &dr.domain_id)))
			continue;
		if (!sure || vol_self(dom, &dom->vol[i], &vm))
			return &dom->vol[i];
	}
	return NULL;
}

bool
advfs_dom_complete(advfs_dom_t *dom)
{
	uint8_t buf[ADVFS_PGSZ];
	advfs_domain_root_t dr;

	if (advfs_dom_read(dom, 1, MSFS_FAKE_SB_BLK, buf) != ADVFS_E_OK)
		return true;
	memcpy(&dr, buf, sizeof(dr));
	return advfs_domain_root_validate(&dr) != ADVFS_E_OK ||
	    dom->nvol >= ADVFS_R32(dr.vd_count);
}

/* How well a size fits to the device and to the storage bitmap */
static uint32_t
size_score(const advfs_volume_t *v, uint32_t cnt, uint32_t sbm)
{
	return (cnt <= v->dev_pgs ? 2U : 0U) +
	    (sbm > 0 && (cnt - 1U) / ADVFS_SBM_BITS == sbm - 1U ? 1U : 0U);
}

/*
 * Volume index and size.  The volume attributes tell both, and so does the
 * first entry of the volume table on the same volume: an added volume has
 * only its own there.  The tag of the mcell with the attributes is the
 * negative index.  If they differ, one of them is damaged; the checker writes
 * what is chosen here into all of them.
 *
 * A volume that does not tell gets the index of its place in the command line
 * and the size of its device.
 */
static void
vol_identify(advfs_volume_t *v, uint32_t i)
{
	uint8_t buf[ADVFS_PGSZ], sb[ADVFS_PGSZ];
	const advfs_bmt_page_t *pg = (const void *)buf;
	const advfs_mcell_t *mc = &pg->bsMCA[ADVFS_RBMT_ATTR_CELL];
	const advfs_vol_attr_t *va;
	advfs_domain_root_t dr;
	advfs_vol_member_t vm;
	uint32_t avd = 0, mvd = 0, tvd, acnt = 0, mcnt = 0, sbm, as, ms;

	v->vd = i + 1U;
	v->vd_blk_cnt = 0;
	v->pgs = v->dev_pgs;
	if (vol_read(v, MSFS_RESERVED_BLKS, buf) != ADVFS_E_OK)
		memset(buf, 0, sizeof(buf));	/* the table can still tell */
	va = advfs_rec_find(mc, ADVFS_BSR_VD_ATTR, sizeof(*va), NULL);
	if (va != NULL && advfs_vol_attr_validate(va, 0) == ADVFS_E_OK) {
		avd = ADVFS_R16(va->vdIndex);
		acnt = ADVFS_R32(va->vdBlkCnt);
	}
	if (vol_read(v, MSFS_FAKE_SB_BLK, sb) == ADVFS_E_OK) {
		memcpy(&vm, sb + ADVFS_VOL_MEMBER_TBL_OFF, sizeof(vm));
		memcpy(&dr, sb, sizeof(dr));
		if (ADVFS_R32(dr.magic) == MSFS_MAGIC &&
		    advfs_vol_member_validate(&vm, 0) == ADVFS_E_OK) {
			mvd = ADVFS_R32(vm.vdIndex);
			mcnt = ADVFS_R32(vm.vdBlkCnt);
		}
	}
	tvd = 0U - ADVFS_R32(mc->tag.num);

	if (mvd != 0 && avd != mvd && (avd == 0 || avd != tvd))
		v->vd = mvd;
	else if (avd != 0)
		v->vd = avd;

	/* The entry can be that of another volume */
	if (mvd != v->vd)
		mcnt = 0;
	/* This page would be behind the end */
	if (acnt <= MSFS_RESERVED_BLKS)
		acnt = 0;
	if (mcnt <= MSFS_RESERVED_BLKS)
		mcnt = 0;
	sbm = sbm_pages(pg);
	if (acnt == 0 || mcnt == 0) {
		v->vd_blk_cnt = acnt != 0 ? acnt : mcnt;
	} else {
		as = size_score(v, acnt, sbm);
		ms = size_score(v, mcnt, sbm);
		/* Too large does no harm, too small cuts off files */
		v->vd_blk_cnt = as > ms || (as == ms && acnt > mcnt) ? acnt :
		    mcnt;
	}
	if (v->vd_blk_cnt != 0 && v->vd_blk_cnt < v->dev_pgs)
		v->pgs = v->vd_blk_cnt;
}

int
advfs_dom_identify(advfs_dom_t *dom)
{
	uint32_t i, j;

	for (i = 0; i < dom->nvol; i++) {
		vol_identify(&dom->vol[i], i);
		for (j = 0; j < i; j++) {
			if (dom->vol[j].vd == dom->vol[i].vd)
				return ADVFS_E_CORRUPT;
		}
	}
	return ADVFS_E_OK;
}

void
advfs_dom_load(advfs_dom_t *dom)
{
	uint8_t buf[ADVFS_PGSZ];
	const advfs_tdir_pg_t *td = (const void *)buf;
	const advfs_map_t *map;
	uint32_t i, f, npages, uninit;
	int rc;

	for (i = 0; i < dom->nvol; i++) {
		advfs_volume_t *v = &dom->vol[i];
		advfs_cell_ref_t c = { v->vd, 0, 0 };

		for (f = 0; f < ADVFS_NRSV; f++) {
			c.cell = f;
			(void)advfs_map_load(dom, ADVFS_RSV_RBMT, &c, 0,
			    &v->rsv[f]);
			/* Do not let a wrong entry set the size of tables */
			if (v->rsv[f].npages > v->pgs) {
				(void)map_fail(&v->rsv[f], ADVFS_MAP_RANGE,
				    "has more pages than the volume");
				v->rsv[f].npages = v->pgs;
			}
		}
	}

	/* Pages from unInitPg on were never written */
	dom->td_pages = 0;
	dom->td_err = ADVFS_E_CORRUPT;
	if (advfs_dom_vol(dom, 1) == NULL)
		return;
	map = &advfs_dom_vol(dom, 1)->rsv[ADVFS_RSV_TAGDIR];
	if (map->err == ADVFS_MAP_IO)
		dom->td_err = ADVFS_E_IO;
	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_TAGDIR, 0, buf);
	if (rc != ADVFS_E_OK) {
		if (rc == ADVFS_E_IO)
			dom->td_err = rc;
		return;
	}
	if (map->err == ADVFS_MAP_OK)
		dom->td_err = ADVFS_E_OK;
	npages = map->npages;
	uninit = ADVFS_R32(td->tMapA[0].u.anchor.unInitPg);
	dom->td_pages = uninit > 0 && uninit < npages ? uninit : npages;
	/* The kernel uses all pages: a wrong number must not hide files */
	for (i = dom->td_pages; i < npages; i++) {
		rc = advfs_rsv_read(dom, 1, ADVFS_RSV_TAGDIR, i, buf);
		if (rc == ADVFS_E_IO)
			dom->td_err = rc;
		if (rc == ADVFS_E_OK && ADVFS_R32(td->tpPgHdr.currPage) == i &&
		    advfs_tdir_pg_hdr_validate(&td->tpPgHdr) == ADVFS_E_OK)
			dom->td_pages = i + 1U;
	}
	/* More would have tags that do not fit in 32 bits */
	if (dom->td_pages > UINT32_MAX / ADVFS_TD_TAGS_PG - 1U)
		dom->td_pages = UINT32_MAX / ADVFS_TD_TAGS_PG - 1U;
}

/* All volumes have to be from the same system */
static int
vol_kind(advfs_dom_t *dom, uint32_t i, int flags)
{
	advfs_volume_t *v = &dom->vol[i];
	bool tru64 = vol_tru64(v);

	if (tru64 && !((flags & ADVFS_DOM_TRU64) && !dom->rw)) {
		fprintf(stderr, "%s: a volume made by Tru64 UNIX; only "
		    "\"advfs-migrate\", which moves its files to a new "
		    "volume, and \"fsck_advfs -S\", which saves them, can "
		    "read it.  Nothing was changed\n", v->path);
		return ADVFS_E_LEGACY_IMAGE;
	}
	if (i > 0 && tru64 != dom->tru64) {
		fprintf(stderr, "%s and %s: only one of them was made by Tru64 "
		    "UNIX\n", dom->vol[0].path, v->path);
		return ADVFS_E_CORRUPT;
	}
	dom->tru64 = tru64;
	return ADVFS_E_OK;
}

int
advfs_dom_open(advfs_dom_t *dom, char *const paths[], int npaths, int flags)
{
	uint32_t i, j;
	int rc;

	memset(dom, 0, sizeof(*dom));
	if ((flags & ADVFS_DOM_OVER) != 0 &&
	    (npaths != 1 || (flags & ADVFS_DOM_RW) != 0)) {
		fprintf(stderr, "this works for one volume, and only to read "
		    "it\n");
		return ADVFS_E_CORRUPT;
	}
	if (npaths < 1 || npaths > ADVFS_MAX_VDI) {
		fprintf(stderr, "a domain has 1 to %u volumes, not %d\n",
		    (unsigned int)ADVFS_MAX_VDI, npaths);
		return ADVFS_E_CORRUPT;
	}
	dom->rw = (flags & ADVFS_DOM_RW) != 0;
	dom->vol = calloc((size_t)npaths, sizeof(*dom->vol));
	if (dom->vol == NULL) {
		fprintf(stderr, "not enough memory\n");
		return ADVFS_E_NOMEM;
	}
	for (i = 0; i < (uint32_t)npaths; i++) {
		dom->nvol = i + 1U;
		rc = vol_open(dom, &dom->vol[i], paths[i], flags);
		if (rc == ADVFS_E_OK && (flags & ADVFS_DOM_OVER) == 0)
			rc = vol_kind(dom, i, flags);
		if (rc != ADVFS_E_OK) {
			advfs_dom_close(dom);
			return rc;
		}
		dom->vol[i].vd = i + 1U;
		if (dom->tru64 || (flags & ADVFS_DOM_OVER) != 0)
			continue;
		vol_identify(&dom->vol[i], i);
		for (j = 0; j < i; j++) {
			if (dom->vol[j].vd == dom->vol[i].vd) {
				fprintf(stderr, "%s and %s are both volume "
				    "%u\n", paths[j], paths[i],
				    dom->vol[i].vd);
				advfs_dom_close(dom);
				return ADVFS_E_CORRUPT;
			}
		}
	}
	if (!dom->tru64 && (flags & ADVFS_DOM_OVER) == 0)
		advfs_dom_load(dom);
	return ADVFS_E_OK;
}

void
advfs_dom_close(advfs_dom_t *dom)
{
	uint32_t i, f;

	advfs_dom_discard(dom);
	for (i = 0; i < dom->nvol; i++) {
		advfs_volume_t *v = &dom->vol[i];

		for (f = 0; f < ADVFS_NRSV; f++)
			advfs_map_free(&v->rsv[f]);
		if (v->fd >= 0)
			close(v->fd);
		free(v->ovl);
		free(v->path);
	}
	free(dom->vol);
	memset(dom, 0, sizeof(*dom));
}

/* ------------------------------------------------------------------ */
/* Tags and files                                                     */
/* ------------------------------------------------------------------ */

int
advfs_tag_read(advfs_dom_t *dom, uint32_t num, advfs_tag_record_t *rec)
{
	uint8_t buf[ADVFS_PGSZ];
	const advfs_tdir_pg_t *td = (const void *)buf;
	uint32_t page = num / ADVFS_TD_TAGS_PG;
	int rc;

	if (num % ADVFS_TD_TAGS_PG == 0)
		return ADVFS_E_NOENT;
	if (page >= dom->td_pages)
		return dom->td_err != ADVFS_E_OK ? dom->td_err : ADVFS_E_NOENT;
	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_TAGDIR, page, buf);
	if (rc == ADVFS_E_OK)
		*rec = td->tMapA[num % ADVFS_TD_TAGS_PG];
	return rc;
}

int
advfs_tag_write(advfs_dom_t *dom, uint32_t num, const advfs_tag_record_t *rec)
{
	uint8_t buf[ADVFS_PGSZ];
	advfs_tdir_pg_t *td = (void *)buf;
	uint32_t page = num / ADVFS_TD_TAGS_PG;
	int rc;

	if (num % ADVFS_TD_TAGS_PG == 0)
		return ADVFS_E_NOENT;
	if (page >= dom->td_pages)
		return dom->td_err != ADVFS_E_OK ? dom->td_err : ADVFS_E_NOENT;
	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_TAGDIR, page, buf);
	if (rc != ADVFS_E_OK)
		return rc;
	td->tMapA[num % ADVFS_TD_TAGS_PG] = *rec;
	return advfs_rsv_write(dom, 1, ADVFS_RSV_TAGDIR, page, buf);
}

/* Nanoseconds of the microseconds in a time; 0 if they are damaged */
static int32_t
nsec_of(int32_t field)
{
	const uint32_t usec = ADVFS_R32((uint32_t)field);

	return usec < 1000000U ? (int32_t)(usec * 1000U) : 0;
}

void
advfs_attr_decode(const advfs_fs_stat_t *st, advfs_attr_t *a)
{
	a->mode = ADVFS_R32(st->advfs_st_mode);
	a->uid = ADVFS_R32(st->advfs_st_uid);
	a->gid = ADVFS_R32(st->advfs_st_gid);
	a->rdev = ADVFS_R32(st->advfs_st_rdev);
	a->nlink = ADVFS_R32(st->advfs_st_nlink);
	a->flags = ADVFS_R32(st->advfs_st_flags);
	a->size = (int64_t)ADVFS_R64((uint64_t)st->advfs_st_size);
	a->atime = (int64_t)ADVFS_R64((uint64_t)st->advfs_st_atime);
	a->mtime = (int64_t)ADVFS_R64((uint64_t)st->advfs_st_mtime);
	a->ctime = (int64_t)ADVFS_R64((uint64_t)st->advfs_st_ctime);
	a->atime_ns = nsec_of(st->advfs_st_uatime);
	a->mtime_ns = nsec_of(st->advfs_st_umtime);
	a->ctime_ns = nsec_of(st->advfs_st_uctime);
	a->dir.num = ADVFS_R32(st->dir_tag.num);
	a->dir.seq = ADVFS_R32(st->dir_tag.seq);
}

/* Read the file whose primary mcell is f->cell */
static int
file_load(advfs_dom_t *dom, advfs_file_t *f)
{
	uint8_t buf[ADVFS_PGSZ];
	const advfs_bmt_page_t *pg = (const void *)buf;
	const advfs_fs_stat_t *st;
	int rc;

	if (f->cell.cell >= ADVFS_BSPG_CELLS)
		return ADVFS_E_CORRUPT;
	rc = advfs_rsv_read(dom, f->cell.vd, ADVFS_RSV_BMT, f->cell.page, buf);
	if (rc != ADVFS_E_OK)
		return rc;
	if (advfs_bmt_page_validate(pg) != ADVFS_E_OK)
		return ADVFS_E_CORRUPT;
	f->mc = pg->bsMCA[f->cell.cell];
	if (f->tag.num == 0) {
		f->tag.num = ADVFS_R32(f->mc.tag.num);
		f->tag.seq = ADVFS_R32(f->mc.tag.seq);
	}
	if (f->tag.num == 0 || ADVFS_R32(f->mc.tag.num) != f->tag.num)
		return ADVFS_E_CORRUPT;

	st = advfs_rec_find(&f->mc, ADVFS_BMTR_FS_STAT, sizeof(*st), NULL);
	if (st != NULL) {
		advfs_attr_decode(st, &f->attr);
		f->has_attr = true;
	}
	(void)advfs_map_load(dom, ADVFS_RSV_BMT, &f->cell, f->tag.num,
	    &f->map);
	return ADVFS_E_OK;
}

int
advfs_file_open(advfs_dom_t *dom, uint32_t num, advfs_file_t *f)
{
	advfs_tag_record_t rec;
	int rc;

	memset(f, 0, sizeof(*f));
	rc = advfs_tag_read(dom, num, &rec);
	if (rc != ADVFS_E_OK)
		return rc;
	if (!(ADVFS_R16(rec.u.inuse.seqNo) & ADVFS_TD_IN_USE))
		return ADVFS_E_NOENT;
	f->tag.num = num;
	f->tag.seq = ADVFS_R16(rec.u.inuse.seqNo);
	f->cell.vd = ADVFS_R16(rec.u.inuse.vdIndex);
	f->cell.page = rec.u.inuse.bfMCId.page;
	f->cell.cell = rec.u.inuse.bfMCId.cell;
	return file_load(dom, f);
}

int
advfs_file_open_cell(advfs_dom_t *dom, const advfs_cell_ref_t *c,
    advfs_file_t *f)
{
	memset(f, 0, sizeof(*f));
	f->cell = *c;
	return file_load(dom, f);
}

void
advfs_file_close(advfs_file_t *f)
{
	advfs_map_free(&f->map);
}

bool
advfs_map_behind(const advfs_mcell_t *mc)
{
	advfs_mcell_rec_t map;
	advfs_extent_rec_t xr;
	uint32_t n;

	memcpy(&map, mc->bsMR0, sizeof(map));
	memcpy(&xr, mc->bsMR0 + sizeof(map), sizeof(xr));
	n = ADVFS_R16(xr.firstXtnt.xCnt);
	return (map.type != ADVFS_BSR_XTNTS ||
	    map.bCnt != sizeof(map) + sizeof(xr)) &&
	    ADVFS_R32(xr.blksPerPage) == ADVFS_PGSZ_IN_BLKS &&
	    n > 0 && n <= ADVFS_BMT_XTNTS;
}

/* Whether the first page is that of this directory, and not of another one */
static bool
is_own_dir(advfs_dom_t *dom, const advfs_file_t *f)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_dirent_t de;

	return advfs_file_page(dom, f, 0, page) == ADVFS_E_OK &&
	    advfs_dirent_decode(page, 0, &de) == 1 &&
	    strcmp(de.name, ".") == 0 && de.tag.num == f->tag.num &&
	    de.tag.seq == f->tag.seq;
}

void
advfs_file_guess(advfs_dom_t *dom, advfs_file_t *f)
{
	advfs_mcell_rec_t map;
	advfs_bmt_page_t pg;
	advfs_file_t g;
	uint32_t type;

	if (f->map.err != ADVFS_MAP_NOREC || !advfs_map_behind(&f->mc) ||
	    dom->savepoint || advfs_rsv_read(dom, f->cell.vd, ADVFS_RSV_BMT,
	    f->cell.page, &pg) != ADVFS_E_OK)
		return;
	memset(&map, 0, sizeof(map));
	map.type = ADVFS_BSR_XTNTS;
	map.bCnt = sizeof(map) + sizeof(advfs_extent_rec_t);
	memcpy(pg.bsMCA[f->cell.cell].bsMR0, &map, sizeof(map));

	memset(&g, 0, sizeof(g));
	g.tag = f->tag;
	g.cell = f->cell;
	advfs_dom_save(dom);
	if (advfs_rsv_write(dom, f->cell.vd, ADVFS_RSV_BMT, f->cell.page,
	    &pg) == ADVFS_E_OK && file_load(dom, &g) == ADVFS_E_OK &&
	    g.has_attr && g.map.err != ADVFS_MAP_NOREC) {
		type = g.attr.mode & S_IFMT;
		g.map.guess = type == S_IFREG ||
		    (type == S_IFDIR && is_own_dir(dom, &g));
	}
	advfs_dom_undo(dom);
	if (g.map.guess) {
		advfs_file_close(f);
		*f = g;
	} else {
		advfs_file_close(&g);
	}
}

int
advfs_file_page(advfs_dom_t *dom, const advfs_file_t *f, uint32_t page,
    void *buf)
{
	uint32_t vd, blk;

	if (!advfs_map_find(&f->map, page, &vd, &blk)) {
		memset(buf, 0, ADVFS_PGSZ);
		return ADVFS_E_OK;
	}
	return advfs_dom_read(dom, vd, blk, buf);
}

/* ------------------------------------------------------------------ */
/* Directories                                                        */
/* ------------------------------------------------------------------ */

int
advfs_dirent_decode(const uint8_t *page, uint32_t off, advfs_dirent_t *de)
{
	uint32_t num, seq, i, tag_off;
	uint16_t v16;

	de->off = off;
	de->size = de->tag_num = 0;
	de->tag.num = de->tag.seq = 0;
	de->name[0] = '\0';
	de->namelen = 0;
	if (off > ADVFS_DIR_USABLE_SZ - ADVFS_DIR_ENTRY_MIN)
		return -1;
	memcpy(&num, page + off, 4);
	memcpy(&v16, page + off + 4, 2);
	de->tag_num = ADVFS_R32(num);
	de->size = ADVFS_R16(v16);
	memcpy(&v16, page + off + 6, 2);
	de->namelen = ADVFS_R16(v16);
	if (de->size < ADVFS_DIR_ENTRY_MIN || (de->size & 3U) != 0 ||
	    de->size > ADVFS_DIR_USABLE_SZ - off)
		return -1;
	if (de->tag_num == 0) {
		de->namelen = 0;
		return 0;
	}

	if (de->namelen == 0 || de->namelen > ADVFS_DIR_MAX_NAME) {
		de->namelen = 0;
		return -2;
	}
	tag_off = (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(de->namelen);
	if (tag_off + sizeof(advfs_tag_t) > de->size) {
		de->namelen = 0;
		return -2;
	}
	memcpy(de->name, page + off + 8U, de->namelen);
	de->name[de->namelen] = '\0';
	memcpy(&num, page + off + tag_off, 4);
	memcpy(&seq, page + off + tag_off + 4U, 4);
	de->tag.num = ADVFS_R32(num);
	de->tag.seq = ADVFS_R32(seq);
	if (de->tag.num != de->tag_num)
		return -2;
	for (i = 0; i < de->namelen; i++) {
		if (de->name[i] == '/' || de->name[i] == '\0')
			return -2;
	}
	return 1;
}

int
advfs_dir_walk(advfs_dom_t *dom, const advfs_file_t *dir,
    int (*fn)(const advfs_dirent_t *de, void *arg), void *arg, uint32_t *bad)
{
	uint8_t *buf = malloc(ADVFS_PGSZ);	/* fn can call this again */
	advfs_dirent_t de;
	uint32_t pg, off, vd, blk, nbad = 0;
	int rc = 0;

	if (buf == NULL) {
		if (bad != NULL)
			*bad = 1;
		return 0;
	}
	for (pg = 0; pg < dir->map.npages && rc == 0; pg++) {
		if (!advfs_map_find(&dir->map, pg, &vd, &blk)) {
			const advfs_run_t *r = advfs_map_run(&dir->map, pg);

			nbad++;
			if (r != NULL)		/* to the end of the hole */
				pg = r->page + r->cnt - 1U;
			continue;
		}
		if (advfs_dom_read(dom, vd, blk, buf) != ADVFS_E_OK) {
			nbad++;
			continue;
		}
		for (off = 0; off < ADVFS_DIR_USABLE_SZ && rc == 0;
		    off += de.size) {
			int kind = advfs_dirent_decode(buf, off, &de);

			de.page = pg;
			if (kind < 0)
				nbad++;
			if (kind == -1)
				break;
			if (kind == 1)
				rc = fn(&de, arg);
		}
	}
	free(buf);
	if (bad != NULL)
		*bad = nbad;
	return rc;
}

struct lookup {
	const char	*name;
	size_t		 len;
	uint32_t	 tag;
};

static int
lookup_fn(const advfs_dirent_t *de, void *arg)
{
	struct lookup *l = arg;

	if (de->namelen != l->len || memcmp(de->name, l->name, l->len) != 0)
		return 0;
	l->tag = de->tag.num;
	return 1;
}

int
advfs_path_lookup(advfs_dom_t *dom, const char *path, uint32_t *tag)
{
	struct lookup l;
	advfs_file_t f;
	uint32_t cur = ADVFS_TAG_ROOT, bad;
	int rc;

	if (path[0] == '#') {
		if (!advfs_parse_u32(path + 1, tag))
			return ADVFS_E_NOENT;
		return ADVFS_E_OK;
	}
	for (;;) {
		while (*path == '/')
			path++;
		if (*path == '\0')
			break;
		l.name = path;
		l.len = strcspn(path, "/");
		l.tag = 0;
		path += l.len;
		rc = advfs_file_open(dom, cur, &f);
		if (rc != ADVFS_E_OK)
			return rc;
		if (f.has_attr && (f.attr.mode & S_IFMT) != S_IFDIR) {
			advfs_file_close(&f);
			return ADVFS_E_NOENT;
		}
		rc = advfs_dir_walk(dom, &f, lookup_fn, &l, &bad);
		if (f.map.err != ADVFS_MAP_OK)
			bad++;
		advfs_file_close(&f);
		if (rc == 0)
			return bad > 0 ? ADVFS_E_CORRUPT : ADVFS_E_NOENT;
		cur = l.tag;
	}
	*tag = cur;
	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* Text                                                               */
/* ------------------------------------------------------------------ */

const char *
advfs_name_str(const char *name, uint32_t len, char *buf, size_t sz)
{
	size_t o = 0;
	uint32_t i;

	for (i = 0; i < len && o + 5U < sz; i++) {
		unsigned char c = (unsigned char)name[i];

		if (c < 0x20 || c >= 0x7f || c == '\\') {
			snprintf(buf + o, sz - o, "\\x%02x", c);
			o += 4;
		} else {
			buf[o++] = (char)c;
		}
	}
	buf[o] = '\0';
	return buf;
}

bool
advfs_parse_u32(const char *s, uint32_t *val)
{
	unsigned long long v;
	char *end;

	if (*s < '0' || *s > '9')
		return false;
	errno = 0;
	v = strtoull(s, &end, s[0] == '0' && (s[1] == 'x' || s[1] == 'X') ?
	    16 : 10);
	if (errno != 0 || *end != '\0' || v > UINT32_MAX)
		return false;
	*val = (uint32_t)v;
	return true;
}
