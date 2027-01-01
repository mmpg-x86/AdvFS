// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_meta.c -- the BMT and the tag directory as files that grow.
 *
 * Both are bitfiles whose extent maps are in cells of RBMT page 0 of their
 * volume. The maps have the encoding of any other file: the first entries are
 * in the BSR_XTNTS record of the cell, the rest in BSR_XTRA_XTNTS records of
 * the cells chained to it. These cells are on RBMT page 0 as well.
 *
 * Locks: grow_lock is outside of the root transaction that grows a file. The
 * lock of a file (bmt_alloc_lock, tagdir_lock) is taken inside transactions.
 */

#include "advfs_internal.h"
#include <linux/sched/mm.h>

#define RBMT_CELL_TAGDIR	2
#define RBMT_CELL_BMT		4

/* Grow when fewer entries than this are free. More than the threads that
 * can usually be between advfs_make_*_room() and their allocation. */
#define META_LOW		64
/* With less than this a map that is being written can have the pages that
 * advfs_vol_reserve() keeps. New files and attributes stop at META_LOW then,
 * so that they do not take the mcells that these pages give. */
#define META_RESERVE		16
#define META_GROW_MIN		8
#define META_GROW_URGENT	2
#define META_GROW_MAX		1024
/* Tags stay below 2^31, where the reserved ones start */
#define META_MAX_PAGES		(1U << 21)

/* ------------------------------------------------------------------ */
/* Extent maps                                                        */
/* ------------------------------------------------------------------ */

int advfs_meta_blk(struct advfs_meta_file *mf, uint32_t page,
    advfs_blk_t *blk)
{
	const advfs_kern_extent_t *e;

	rcu_read_lock();
	e = advfs_kern_extent_lookup(rcu_dereference(mf->map), page);
	if (e)
		*blk = e->vdBlk + (page - e->bfPage);
	rcu_read_unlock();
	return e ? 0 : -EUCLEAN;
}

static void meta_publish(struct advfs_meta_file *mf, struct advfs_xt_map *map)
{
	struct advfs_xt_map *old = rcu_dereference_protected(mf->map, true);

	rcu_assign_pointer(mf->map, map);
	/* Whoever sees the number of pages finds all of them in the map */
	smp_store_release(&mf->pages, map ? map->e[map->count - 1].bfPage : 0);
	if (old)
		kvfree_rcu(old, rcu);
}

void advfs_meta_destroy(struct advfs_meta_file *mf)
{
	meta_publish(mf, NULL);
}

static struct advfs_xt_map *meta_map_alloc(uint32_t count)
{
	struct advfs_xt_map *map;

	map = kvmalloc(struct_size(map, e, count), GFP_NOFS);
	if (map)
		map->count = count;
	return map;
}

/* A file that is one run */
int advfs_meta_init_run(struct advfs_meta_file *mf, uint32_t vd_index,
    advfs_blk_t blk, uint32_t pages)
{
	struct advfs_xt_map *map = meta_map_alloc(2);

	if (!map)
		return -ENOMEM;
	map->e[0] = (advfs_kern_extent_t){ .vdBlk = blk, .vdIndex = vd_index };
	map->e[1] = (advfs_kern_extent_t){ .bfPage = pages,
	    .vdBlk = ADVFS_BLK_NONE, .vdIndex = vd_index };
	meta_publish(mf, map);
	mf->scanned = mf->hint = mf->nfree = 0;
	mf->partial = false;
	return 0;
}

/* The part of an extent map that is in one cell */
struct meta_xtnts {
	advfs_extent_t		*x;
	uint32_t		n;
	uint32_t		max;
	advfs_mcell_id_t	next;	/* 0/0 at the end of the chain */
};

/* cell of RBMT page 0: the primary one of a map or one chained to it */
static int meta_cell(advfs_bmt_page_t *rbmt, uint32_t cell, bool primary,
    struct meta_xtnts *mx)
{
	advfs_mcell_t *mc = &rbmt->bsMCA[cell];

	if (primary) {
		const advfs_mcell_rec_t *hdr;
		advfs_extent_rec_t *xr;

		hdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
		if (!hdr || hdr->bCnt < sizeof(*hdr) + sizeof(*xr))
			return -EUCLEAN;
		xr = (advfs_extent_rec_t *)((advfs_mcell_rec_t *)hdr + 1);
		mx->x = (advfs_extent_t *)xr->firstXtnt.bsXA;
		mx->n = ADVFS_R16(xr->firstXtnt.xCnt);
		mx->max = ADVFS_BMT_XTNTS;
		mx->next = xr->chainMCId;
	} else {
		advfs_xtra_xt_t *xtra;

		xtra = (advfs_xtra_xt_t *)advfs_xtra_rec(mc, &mx->n);
		if (!xtra)
			return -EUCLEAN;
		mx->x = (advfs_extent_t *)xtra->bsXA;
		mx->max = min_t(uint32_t, ADVFS_BMT_XTRA_XTNTS,
		    (((const advfs_mcell_rec_t *)xtra - 1)->bCnt -
		    sizeof(advfs_mcell_rec_t) -
		    offsetof(advfs_xtra_xt_t, bsXA)) / sizeof(xtra->bsXA[0]));
		mx->next = mc->nextMCId;
	}
	if (mx->n == 0 || mx->n > mx->max || mx->next.page != 0 ||
	    mx->next.cell >= ADVFS_BSPG_CELLS)
		return -EUCLEAN;
	return 0;
}

/*
 * Read the map that starts in cell of rbmt, RBMT page 0 of vol.
 *
 * After a crash a cell can be linked that is not on disk yet: half a page is
 * written at a time. The journal has it then, but replay needs the maps. So a
 * map ends at the first thing in it that is wrong, which is where it ended
 * before it was made longer, and is partial. advfs_meta_check_maps() has the
 * last word after the replay.
 */
static int meta_load(struct advfs_volume *vol, advfs_bmt_page_t *rbmt,
    uint32_t cell, struct advfs_meta_file *mf)
{
	uint64_t limit = advfs_vol_blks(vol);
	struct advfs_xt_map *map;
	struct meta_xtnts mx;
	uint32_t depth = 0, n = 0, i, cur = cell;
	bool partial = false;

	map = meta_map_alloc(ADVFS_BMT_XTNTS +
	    ADVFS_BMT_XTRA_XTNTS * ADVFS_BSPG_CELLS);
	if (!map)
		return -ENOMEM;

	do {
		if (depth > ADVFS_BSPG_CELLS ||
		    meta_cell(rbmt, cur, depth == 0, &mx)) {
			partial = true;
			break;
		}
		for (i = 0; i < mx.n; i++) {
			map->e[n].bfPage = ADVFS_R32(mx.x[i].bfPage);
			map->e[n].vdBlk =
			    advfs_blk_from_disk(ADVFS_R32(mx.x[i].vdBlk));
			map->e[n].vdIndex = vol->vd_index;
			n++;
		}
		cur = mx.next.cell;
		depth++;
	} while (cur);

	/* No holes, and every page is on the volume */
	if (n < 2 || map->e[0].bfPage != 0)
		goto bad;
	for (i = 0; i + 1 < n; i++) {
		uint32_t start = map->e[i].bfPage;
		uint32_t end = map->e[i + 1].bfPage;

		if (end <= start || end > META_MAX_PAGES ||
		    !advfs_blk_mapped(map->e[i].vdBlk) ||
		    map->e[i].vdBlk + (end - start) > limit)
			break;
	}
	/* i is now the entry that has to be the end */
	if (i + 1 < n || map->e[i].vdBlk != ADVFS_BLK_NONE)
		partial = true;
	if (!i)
		goto bad;
	map->e[i].vdBlk = ADVFS_BLK_NONE;
	map->count = i + 1;
	meta_publish(mf, map);
	mf->scanned = mf->hint = mf->nfree = 0;
	mf->partial = partial;
	return 0;
bad:
	kvfree(map);
	return -EUCLEAN;
}

int advfs_meta_load_bmt(struct advfs_volume *vol, advfs_bmt_page_t *rbmt)
{
	return meta_load(vol, rbmt, RBMT_CELL_BMT, &vol->bmt);
}

int advfs_meta_load_tagdir(struct advfs_sb_info *sbi, advfs_bmt_page_t *rbmt)
{
	return meta_load(advfs_tagdir_vol(sbi), rbmt, RBMT_CELL_TAGDIR,
	    &sbi->tagdir);
}

/* After the replay, if there was one: all maps have to be whole */
int advfs_meta_check_maps(struct advfs_sb_info *sbi)
{
	uint32_t i;

	if (sbi->tagdir.partial) {
		advfs_err(sbi->sb, "damaged extent map of the tag directory\n");
		return -EUCLEAN;
	}
	for (i = 0; i < sbi->max_vd_index; i++) {
		const struct advfs_volume *vol = &sbi->vols[i];

		if (vol->state != ADVFS_VDS_UNUSED && vol->bmt.partial) {
			advfs_err(sbi->sb, "damaged extent map of the BMT of volume %u\n",
			    vol->vd_index);
			return -EUCLEAN;
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Pages                                                              */
/* ------------------------------------------------------------------ */

static int meta_write(struct advfs_volume *vol, struct advfs_meta_file *mf,
    uint32_t page, const void *buf)
{
	advfs_blk_t blk;
	int err = advfs_meta_blk(mf, page, &blk);

	if (err)
		return err;
	if (!vol->io.write)
		return -EROFS;
	return vol->io.write(vol->io.ctx, blk * ADVFS_PGSZ, buf,
	    ADVFS_PGSZ) == ADVFS_E_OK ? 0 : -EIO;
}

/* -EUCLEAN: there is no such page, or it is not a BMT page */
int advfs_bmt_get(struct advfs_volume *vol, uint32_t page,
    advfs_bmt_page_t *bmt)
{
	advfs_blk_t blk;
	int err = advfs_meta_blk(&vol->bmt, page, &blk);

	if (err)
		return err;
	err = advfs_bmt_read_page(&vol->io, blk, bmt);
	if (err == ADVFS_E_OK)
		return 0;
	return err == ADVFS_E_IO ? -EIO : -EUCLEAN;
}

/* For journal replay. Everything else uses transactions. */
int advfs_bmt_put(struct advfs_volume *vol, uint32_t page,
    const advfs_bmt_page_t *bmt)
{
	return meta_write(vol, &vol->bmt, page, bmt);
}

int advfs_tagdir_get(struct advfs_sb_info *sbi, uint32_t page,
    advfs_tdir_pg_t *tdir)
{
	struct advfs_volume *vol = advfs_tagdir_vol(sbi);
	advfs_blk_t blk;
	int err = advfs_meta_blk(&sbi->tagdir, page, &blk);

	if (err)
		return err;
	if (vol->io.read(vol->io.ctx, blk * ADVFS_PGSZ, tdir,
	    sizeof(*tdir)) != ADVFS_E_OK)
		return -EIO;
	if (advfs_tdir_pg_hdr_validate(&tdir->tpPgHdr) == ADVFS_E_OK)
		return 0;
	/* These are only counts. After the replay,
	 * advfs_tag_rebuild_free_list() makes them anew. */
	return sbi->journal.replaying && tdir->tpPgHdr.currPage == page ?
	    0 : -EUCLEAN;
}

int advfs_tagdir_put(struct advfs_sb_info *sbi, uint32_t page,
    const advfs_tdir_pg_t *tdir)
{
	return meta_write(advfs_tagdir_vol(sbi), &sbi->tagdir, page, tdir);
}

static void *meta_pin_blk(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle, struct advfs_volume *vol,
    advfs_blk_t blk, struct buffer_head **bh)
{
	void *buf;

	*bh = advfs_ftx_pin_page(sbi, handle, vol->bdev, blk);
	buf = *bh ? advfs_ftx_pin_buf(handle, *bh) : NULL;
	return buf ? buf : ERR_PTR(-EIO);
}

/* The transaction's copy of a page. *bh is for advfs_ftx_mark_dirty(). */
advfs_bmt_page_t *advfs_bmt_pin(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle, struct advfs_volume *vol, uint32_t page,
    struct buffer_head **bh)
{
	advfs_blk_t blk;
	int err = advfs_meta_blk(&vol->bmt, page, &blk);

	return err ? ERR_PTR(err) : meta_pin_blk(sbi, handle, vol, blk, bh);
}

advfs_tdir_pg_t *advfs_tagdir_pin(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle, uint32_t page, struct buffer_head **bh)
{
	advfs_blk_t blk;
	int err = advfs_meta_blk(&sbi->tagdir, page, &blk);

	return err ? ERR_PTR(err) : meta_pin_blk(sbi, handle,
	    advfs_tagdir_vol(sbi), blk, bh);
}

/* ------------------------------------------------------------------ */
/* Free mcells and tags                                               */
/* ------------------------------------------------------------------ */

/*
 * How many entries are free is counted page by page as allocations get
 * there, not at mount: a large BMT takes a while to read. The counters are
 * for the pages before mf->scanned.
 */

static struct advfs_volume *meta_vol(struct advfs_sb_info *sbi,
    struct advfs_meta_file *mf)
{
	return mf == &sbi->tagdir ? advfs_tagdir_vol(sbi) :
	    container_of(mf, struct advfs_volume, bmt);
}

static struct mutex *meta_lock(struct advfs_sb_info *sbi,
    struct advfs_meta_file *mf)
{
	return mf == &sbi->tagdir ? &sbi->tagdir_lock :
	    &meta_vol(sbi, mf)->bmt_alloc_lock;
}

/* Free entries of a page. One that cannot be read has none to give. */
static uint32_t meta_page_free(struct advfs_sb_info *sbi,
    struct advfs_meta_file *mf, uint32_t page, void *buf)
{
	const advfs_tdir_pg_t *tdir = buf;
	const advfs_bmt_page_t *bmt = buf;

	if (mf == &sbi->tagdir) {
		if (advfs_tagdir_get(sbi, page, buf))
			return 0;
		/* Slot 0 is never used and never counted */
		return ADVFS_TD_TAGS_PG - 1 - min_t(uint32_t,
		    ADVFS_TD_TAGS_PG - 1, tdir->tpPgHdr.numAllocTMaps);
	}
	return advfs_bmt_get(meta_vol(sbi, mf), page, buf) ?
	    0 : bmt->freeMcellCnt;
}

/* The free entries that are known, after looking for at least want */
static int meta_count(struct advfs_sb_info *sbi, struct advfs_meta_file *mf,
    uint32_t want, uint32_t *nfree)
{
	void *buf = kmalloc(ADVFS_PGSZ, GFP_NOFS);

	if (!buf)
		return -ENOMEM;
	mutex_lock(meta_lock(sbi, mf));
	while (mf->nfree < want && mf->scanned < mf->pages) {
		mf->nfree += meta_page_free(sbi, mf, mf->scanned, buf);
		mf->scanned++;
		/* Transactions wait for this lock */
		if (mf->scanned % 16 == 0) {
			mutex_unlock(meta_lock(sbi, mf));
			cond_resched();
			mutex_lock(meta_lock(sbi, mf));
		}
	}
	*nfree = mf->nfree;
	mutex_unlock(meta_lock(sbi, mf));
	kfree(buf);
	return 0;
}

/* The first page with a free entry. The caller has the lock of the file. */
int advfs_meta_find_free(struct advfs_sb_info *sbi,
    struct advfs_meta_file *mf, uint32_t *page)
{
	void *buf = kmalloc(ADVFS_PGSZ, GFP_NOFS);
	int err = -ENOSPC;

	if (!buf)
		return -ENOMEM;
	for (; mf->hint < mf->pages; mf->hint++) {
		uint32_t n = meta_page_free(sbi, mf, mf->hint, buf);

		if (mf->hint == mf->scanned) {
			mf->nfree += n;
			mf->scanned++;
		}
		if (n) {
			*page = mf->hint;
			err = 0;
			break;
		}
	}
	kfree(buf);
	return err;
}

/* An entry of page was taken or freed in the transaction of handle. The
 * caller has the lock of the file. */
void advfs_meta_account(struct advfs_ftx_handle *handle,
    struct advfs_meta_file *mf, uint32_t page, bool freed)
{
	/* If the transaction fails, advfs_meta_forget() starts over */
	handle->slot->meta_counted = true;
	if (freed)
		mf->hint = min(mf->hint, page);
	if (page >= mf->scanned)
		return;
	if (freed)
		mf->nfree++;
	else if (mf->nfree)
		mf->nfree--;
}

static void meta_forget(struct advfs_sb_info *sbi, struct advfs_meta_file *mf)
{
	mutex_lock(meta_lock(sbi, mf));
	mf->scanned = mf->hint = mf->nfree = 0;
	mutex_unlock(meta_lock(sbi, mf));
}

/* A transaction that had taken or freed entries was undone */
void advfs_meta_forget(struct advfs_sb_info *sbi)
{
	uint32_t i;

	meta_forget(sbi, &sbi->tagdir);
	for (i = 1; i <= sbi->max_vd_index; i++) {
		struct advfs_volume *vol = advfs_extent_volume(sbi, i);

		if (vol)
			meta_forget(sbi, &vol->bmt);
	}
}

/* Number of files, and of those that could still be created. free_pages is
 * for volume 1, where new files get their mcells. */
int advfs_meta_statfs(struct advfs_sb_info *sbi, uint64_t free_pages,
    uint64_t *files, uint64_t *ffree)
{
	uint32_t tags, cells, pages;
	int err;

	/* All pages: the used tags are what is not free */
	err = meta_count(sbi, &sbi->tagdir, U32_MAX, &tags);
	if (err)
		return err;
	mutex_lock(&sbi->tagdir_lock);
	tags = sbi->tagdir.nfree;
	pages = sbi->tagdir.scanned;
	mutex_unlock(&sbi->tagdir_lock);
	/* Not all of these, as that would be a page for every 28 files */
	err = meta_count(sbi, &advfs_vol1(sbi)->bmt, META_LOW, &cells);
	if (err)
		return err;

	/* Every 28 files take a page of the BMT, next to which a page of
	 * the tag directory for every 1021 does not count. */
	*ffree = cells + free_pages * ADVFS_BSPG_CELLS;
	*ffree = min_t(uint64_t, *ffree, (uint64_t)tags +
	    free_pages * (ADVFS_TD_TAGS_PG - 1));
	*files = (uint64_t)pages * (ADVFS_TD_TAGS_PG - 1) - tags + *ffree;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Growth                                                             */
/* ------------------------------------------------------------------ */

/* An empty page, the same as mkfs makes them */
void advfs_meta_new_page(void *buf, bool tagdir, uint32_t page, bool last)
{
	advfs_tdir_pg_t *tdir = buf;
	advfs_bmt_page_t *bmt = buf;
	uint32_t i;

	memset(buf, 0, ADVFS_PGSZ);
	if (tagdir) {
		/* 0 ends the list, so slot 0 cannot be on it */
		tdir->tpPgHdr.currPage = page;
		tdir->tpPgHdr.nextFreeMap = 1;
		for (i = 1; i + 1 < ADVFS_TD_TAGS_PG; i++)
			tdir->tMapA[i].u.free_slot.nextFreeMap = i + 1;
		return;
	}
	bmt->megaVersion = BFD_ODS_LAST_VERSION;
	bmt->pageId = page;
	bmt->nextFreePg = last ? U32_MAX : page + 1;
	bmt->freeMcellCnt = ADVFS_BSPG_CELLS;
	bmt->nextfreeMCId.page = page;
	for (i = 0; i + 1 < ADVFS_BSPG_CELLS; i++) {
		bmt->bsMCA[i].nextMCId.page = page;
		bmt->bsMCA[i].nextMCId.cell = i + 1;
	}
}

/* Write the pages of a new run, which nothing refers to yet */
static int meta_init_run(struct advfs_volume *vol, bool tagdir, uint32_t page,
    advfs_blk_t blk, uint32_t count)
{
	void *buf = kmalloc(ADVFS_PGSZ, GFP_NOFS);
	uint32_t i;
	int err = 0;

	if (!buf)
		return -ENOMEM;
	for (i = 0; i < count && !err; i++) {
		advfs_meta_new_page(buf, tagdir, page + i, i + 1 == count);
		if (vol->io.write(vol->io.ctx, (blk + i) * ADVFS_PGSZ,
		    buf, ADVFS_PGSZ) != ADVFS_E_OK)
			err = -EIO;
	}
	/* The transaction must not be on disk before them */
	if (!err && vol->io.flush(vol->io.ctx) != ADVFS_E_OK)
		err = -EIO;
	kfree(buf);
	return err;
}

/* Log a cell of RBMT page 0 as it is now in the pinned copy of the page */
static int meta_log_cell(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *parent, struct advfs_volume *vol,
    const advfs_bmt_page_t *rbmt, uint32_t cell)
{
	struct advfs_ftx_handle child;
	int err = advfs_ftx_start(sbi, parent, &child);

	return err ? err : advfs_ftx_done_cell(sbi, &child, vol,
	    FTA_BS_RBMT_PUT_REC_V1, 0, rbmt, cell);
}

/* Take a cell from the free list of RBMT page 0 for the map of primary */
static int meta_new_cell(advfs_bmt_page_t *rbmt, uint32_t primary,
    uint32_t segment, const advfs_kern_extent_t *e, uint32_t *cell)
{
	const advfs_mcell_t *pmc = &rbmt->bsMCA[primary];
	advfs_mcell_t *mc;
	uint32_t c = rbmt->nextfreeMCId.cell;

	if (rbmt->freeMcellCnt == 0)
		return -ENOSPC;
	if (rbmt->nextfreeMCId.page != 0 || c == 0 || c >= ADVFS_BSPG_CELLS ||
	    rbmt->bsMCA[c].tag.num != 0)
		return -EUCLEAN;

	mc = &rbmt->bsMCA[c];
	rbmt->nextfreeMCId = mc->nextMCId;
	rbmt->freeMcellCnt--;

	memset(mc, 0, sizeof(*mc));
	mc->tag = pmc->tag;
	mc->bfSetTag = pmc->bfSetTag;
	mc->linkSegment = segment;
	advfs_xtra_fill(mc, e, 1);
	*cell = c;
	return 0;
}

/*
 * Put the run blk+count behind page, the end of the map that starts in cell
 * primary. The end of a map is an entry without a block. It moves if the run
 * follows the last one directly (join); otherwise it gets the block, and
 * there is a new end behind it.
 */
static int meta_map_add(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle, struct advfs_volume *vol,
    uint32_t primary, uint32_t page, advfs_blk_t blk, uint32_t count,
    bool join)
{
	advfs_kern_extent_t end = { .bfPage = page + count,
	    .vdBlk = ADVFS_BLK_NONE };
	uint32_t cell = primary, depth = 0, new_cell;
	struct buffer_head *bh;
	advfs_bmt_page_t *rbmt;
	struct meta_xtnts mx;
	advfs_mcell_t *mc;
	int err;

	rbmt = meta_pin_blk(sbi, handle, vol, vol->rbmt_blk, &bh);
	if (IS_ERR(rbmt))
		return PTR_ERR(rbmt);

	for (;;) {
		err = meta_cell(rbmt, cell, depth == 0, &mx);
		if (err)
			return err;
		if (!mx.next.cell)
			break;
		if (++depth > ADVFS_BSPG_CELLS)
			return -EUCLEAN;
		cell = mx.next.cell;
	}
	mc = &rbmt->bsMCA[cell];
	if (ADVFS_R32(mx.x[mx.n - 1].bfPage) != page ||
	    ADVFS_R32(mx.x[mx.n - 1].vdBlk) != ADVFS_XTNT_TERM)
		return -EUCLEAN;

	if (join) {
		mx.x[mx.n - 1].bfPage = ADVFS_W32(page + count);
	} else if (mx.n < mx.max) {
		mx.x[mx.n - 1].vdBlk =
		    ADVFS_W32(advfs_blk_to_disk(blk));
		mx.x[mx.n].bfPage = ADVFS_W32(page + count);
		mx.x[mx.n].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		if (depth) {
			uint32_t n;
			advfs_xtra_xt_t *xtra =
			    (advfs_xtra_xt_t *)advfs_xtra_rec(mc, &n);

			xtra->xCnt = ADVFS_W16(mx.n + 1);
		} else {
			const advfs_mcell_rec_t *hdr =
			    advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);

			((advfs_extent_rec_t *)((advfs_mcell_rec_t *)hdr +
			    1))->firstXtnt.xCnt = ADVFS_W16(mx.n + 1);
		}
	} else {
		err = meta_new_cell(rbmt, primary, depth + 1, &end,
		    &new_cell);
		if (err)
			return err;
		mx.x[mx.n - 1].vdBlk =
		    ADVFS_W32(advfs_blk_to_disk(blk));

		/* Logged before the link to it: replay reads the map after
		 * every record */
		err = meta_log_cell(sbi, handle, vol, rbmt, new_cell);
		if (err)
			return err;

		mx.next.page = 0;
		mx.next.cell = new_cell;
		if (depth) {
			mc->nextVdIndex = ADVFS_W16(vol->vd_index);
			mc->nextMCId = mx.next;
		} else {
			const advfs_mcell_rec_t *hdr =
			    advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
			advfs_extent_rec_t *xr = (advfs_extent_rec_t *)
			    ((advfs_mcell_rec_t *)hdr + 1);

			xr->chainVdIndex = ADVFS_W32(vol->vd_index);
			xr->chainMCId = mx.next;
		}
	}
	advfs_ftx_mark_dirty(handle, bh);
	return meta_log_cell(sbi, handle, vol, rbmt, cell);
}

/* The anchor in slot 0 of the tag directory says how many pages there are */
static int meta_log_anchor(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *parent, uint32_t pages)
{
	struct ftx_tag_rec rec = { .version = 1, .slot = 0 };
	struct advfs_ftx_handle child;
	struct buffer_head *bh;
	advfs_tdir_pg_t *tdir;
	int err;

	tdir = advfs_tagdir_pin(sbi, parent, 0, &bh);
	if (IS_ERR(tdir))
		return PTR_ERR(tdir);
	tdir->tMapA[0].u.anchor.unInitPg = pages;
	advfs_ftx_mark_dirty(parent, bh);
	rec.new_val = tdir->tMapA[0];

	err = advfs_ftx_start(sbi, parent, &child);
	return err ? err : advfs_ftx_done(sbi, &child, FTA_BS_TAG_WRITE_V1,
	    &rec, sizeof(rec), NULL, 0);
}

/* The map with a run added, for when the transaction has committed */
static struct advfs_xt_map *meta_map_grown(const struct advfs_xt_map *old,
    uint32_t vd_index, advfs_blk_t blk, uint32_t count, bool join)
{
	uint32_t end = old->count - 1;
	struct advfs_xt_map *map = meta_map_alloc(old->count + !join);

	if (!map)
		return NULL;
	memcpy(map->e, old->e, old->count * sizeof(old->e[0]));
	if (!join) {
		map->e[end].vdBlk = blk;
		map->e[end].vdIndex = vd_index;
		map->e[end + 1] = (advfs_kern_extent_t){
		    .bfPage = map->e[end].bfPage,
		    .vdBlk = ADVFS_BLK_NONE, .vdIndex = vd_index };
	}
	map->e[map->count - 1].bfPage += count;
	return map;
}

/* Half as many pages again, or what there is room for. With urgent a few of
 * those that nobody else can have. grow_lock is held. */
static int meta_grow(struct advfs_sb_info *sbi, struct advfs_meta_file *mf,
    bool urgent)
{
	const struct advfs_xt_map *old = rcu_dereference_protected(mf->map,
	    lockdep_is_held(&sbi->grow_lock));
	const advfs_kern_extent_t *last = &old->e[old->count - 2];
	struct advfs_volume *vol = meta_vol(sbi, mf);
	bool tagdir = mf == &sbi->tagdir;
	struct advfs_ftx_handle handle;
	uint32_t page = mf->pages;
	uint32_t count = urgent ? META_GROW_URGENT :
	    clamp(page / 2, META_GROW_MIN, META_GROW_MAX);
	struct advfs_xt_map *map;
	int waits = ADVFS_FREED_TRIES;
	bool join, draining;
	advfs_blk_t blk;
	int err;

	if (page >= META_MAX_PAGES || !vol->io.write || !vol->io.flush)
		return -ENOSPC;
	if (mf->damaged)
		return -EUCLEAN;
	count = min(count, META_MAX_PAGES - page);

	/* No data gets onto a volume that is being emptied */
	draining = READ_ONCE(vol->state) == ADVFS_VDS_DRAINING;
	while ((err = advfs_extent_take(vol, count, urgent || draining,
	    &blk)) == -ENOSPC &&
	    (count > 1 || advfs_log_get_freed(sbi, vol, &waits)))
		count = max(count / 2, 1U);
	if (err)
		return err;

	/* Replay reads the map after each of its cells. That only works if
	 * there is one change of the map to replay, not two. */
	err = advfs_log_sync_now(sbi);
	if (err) {
		advfs_extent_give(vol, blk, count);
		return err;
	}

	join = last->vdBlk + (page - last->bfPage) == blk;
	map = meta_map_grown(old, vol->vd_index, blk, count, join);
	err = map ? meta_init_run(vol, tagdir, page, blk, count) : -ENOMEM;
	if (err)
		goto give;

	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		goto give;
	err = advfs_extent_set_bits(sbi, &handle, vol, blk, count);
	if (!err)
		err = meta_map_add(sbi, &handle, vol, tagdir ?
		    RBMT_CELL_TAGDIR : RBMT_CELL_BMT, page, blk, count, join);
	if (!err && tagdir)
		err = meta_log_anchor(sbi, &handle, page + count);
	if (err)
		advfs_ftx_fail(sbi, &handle);
	else
		err = advfs_ftx_done(sbi, &handle, 0, NULL, 0, NULL, 0);
	if (err)
		goto give;

	mutex_lock(meta_lock(sbi, mf));
	meta_publish(mf, map);
	mutex_unlock(meta_lock(sbi, mf));
	return 0;

give:
	kvfree(map);
	/* What the bitmap has in use must not be handed out again. And do not
	 * lose as many blocks with every new file. */
	if (err != -EUCLEAN)
		advfs_extent_give(vol, blk, count);
	else
		mf->damaged = true;
	return err;
}

/*
 * Grow the file if it is short of free entries. If that is not possible, it
 * fails, unless this is for the map of a file that has its blocks already: that
 * can have the last ones. The caller is not in a transaction. Another thread
 * can take the entries before it is, so callers try again after -ENOSPC.
 */
static int meta_make_room(struct advfs_sb_info *sbi,
    struct advfs_meta_file *mf, bool map)
{
	unsigned int nofs_flags;
	uint32_t nfree;
	int err, grow_err = 0;

	err = meta_count(sbi, mf, META_LOW, &nfree);
	if (err || nfree >= META_LOW)
		return err;

	/* Writeback comes here, so allocations must not wait for it */
	mutex_lock(&sbi->grow_lock);
	nofs_flags = memalloc_nofs_save();
	err = meta_count(sbi, mf, META_LOW, &nfree);
	if (!err && nfree < META_LOW) {
		grow_err = meta_grow(sbi, mf, false);
		if (grow_err == -ENOSPC && map && nfree < META_RESERVE)
			grow_err = meta_grow(sbi, mf, true);
		if (!grow_err)
			err = meta_count(sbi, mf, META_LOW, &nfree);
	}
	memalloc_nofs_restore(nofs_flags);
	mutex_unlock(&sbi->grow_lock);

	if (err)
		return err;
	if (nfree && (map || !grow_err || mf == &sbi->tagdir))
		return 0;
	/* Not for lack of space: the maps can still get theirs */
	if (grow_err != -ENOSPC && nfree > META_RESERVE)
		return 0;
	return grow_err ? grow_err : -ENOSPC;
}

/* Before a transaction that creates a file */
int advfs_make_file_room(struct advfs_sb_info *sbi)
{
	int err = meta_make_room(sbi, &sbi->tagdir, false);

	return err ? err : meta_make_room(sbi, &advfs_vol1(sbi)->bmt, false);
}

/* Before a transaction that allocates the mcells of one attribute */
int advfs_make_xattr_room(struct advfs_sb_info *sbi)
{
	return meta_make_room(sbi, &advfs_vol1(sbi)->bmt, false);
}

/* Before a transaction that allocates a mcell of vol for an extent map */
int advfs_make_mcell_room(struct advfs_sb_info *sbi, struct advfs_volume *vol)
{
	return meta_make_room(sbi, &vol->bmt, true);
}

/* ------------------------------------------------------------------ */
/* Replay                                                             */
/* ------------------------------------------------------------------ */

/* A cell of an extent map: the records that follow can be about pages that
 * only the new map has, so load it again. */
int fta_rbmt_put_rec_redo(struct super_block *sb, const void *rec,
    uint32_t len)
{
	const struct ftx_cell_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol;
	advfs_bmt_page_t *rbmt;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;
	if (r->bmt_page != 0)
		return -EUCLEAN;
	vol = advfs_redo_volume(sbi, r->vd_index, &err);
	if (!vol)
		return err;

	rbmt = kmalloc(sizeof(*rbmt), GFP_KERNEL);
	if (!rbmt)
		return -ENOMEM;
	err = advfs_cell_redo(vol, vol->rbmt_blk, r, rbmt);
	if (!err)
		err = advfs_meta_load_bmt(vol, rbmt);
	if (!err && vol == advfs_tagdir_vol(sbi))
		err = advfs_meta_load_tagdir(sbi, rbmt);
	kfree(rbmt);
	return err;
}
