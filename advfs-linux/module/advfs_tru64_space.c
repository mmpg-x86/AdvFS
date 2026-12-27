// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_tru64_space.c -- blocks, mcells and extents of domains written by Tru64
 * UNIX.
 *
 * The bitmap of a volume is in memory while the domain is writable. A bit is
 * set there for each page of 8 KB that nobody may take: those that are in use
 * on the volume, those that were taken and are not part of a file yet, and those
 * that were freed by a transaction that is not durable yet. After a crash the
 * last ones still belong to the file that they were in.
 *
 * Free mcells are in a list in their page of the BMT, and the pages with free
 * mcells are in a list that starts in its page 0. The reserved files have their
 * mcells in the RBMT, whose last page has the free ones.
 *
 * The extents of a file are in the record BSR_XTNTS, which has room for one of
 * them, and in a chain of mcells with BSR_XTRA_XTNTS for 31 of them each. The
 * last entry of each record only has the end of the extent before it, and the
 * next record begins there.
 */

#include "advfs_tru64.h"
#include <linux/bitmap.h>
#include <linux/blkdev.h>

#define SBM_WORDS	(ADVFS_PGSZ / 4 - 2)	/* after a number, and the XOR */
#define SBM_BITS	(SBM_WORDS * 32)
#define BMT_GROW	128U			/* pages */
#define NO_PAGE		((u32)-1)		/* the end of a list of pages */
#define MAX_X		36			/* what one change can make */

/* The first pages of a run of blocks, for the transaction to free them */
struct t64_run {
	struct list_head list;
	struct t64_vol *vol;
	u32 start, count;		/* in pages of 8 KB */
};

/* ------------------------------------------------------------------ */
/* Bitmap                                                             */
/* ------------------------------------------------------------------ */

static void *t64_txn_rsvd_page(struct super_block *sb, struct t64_vol *vol,
    const struct t64_map *map, u32 cell, u32 page)
{
	advfs_tag_t set_tag = {}, tag = {};
	u32 vd, blk, count;
	bool perm;

	if (!t64_map_lookup(map, page, &vd, &blk, &count, &perm))
		return ERR_PTR(-EUCLEAN);
	set_tag.num = ADVFS_W32(T64_ROOT_SET);
	tag.num = ADVFS_W32(-(vd * T64_RSVD_TAGS + cell));
	return t64_txn_page(sb, vol, blk, &set_tag, &tag, page);
}

/* Set or clear the bits for some pages. They all must be the other way before. */
static int t64_sbm_change(struct super_block *sb, struct t64_vol *vol,
    u32 start, u32 count, bool set)
{
	while (count) {
		u32 bit = start % SBM_BITS, n = min(count, SBM_BITS - bit);
		__le32 *p = t64_txn_rsvd_page(sb, vol, &vol->sbm, T64_CELL_SBM,
		    start / SBM_BITS);
		u32 xor = 0;

		if (IS_ERR(p))
			return PTR_ERR(p);
		start += n;
		count -= n;
		while (n) {
			u32 k = min(n, 32 - bit % 32);
			u32 mask = GENMASK(bit % 32 + k - 1, bit % 32);
			__le32 *w = &p[2 + bit / 32];

			if ((le32_to_cpu(*w) & mask) != (set ? 0 : mask)) {
				advfs_corrupt(sb, "the bitmap is wrong at page %u\n",
				    start - n);
				return -EUCLEAN;
			}
			*w ^= cpu_to_le32(mask);
			xor ^= mask;
			bit += k;
			n -= k;
		}
		p[1] ^= cpu_to_le32(xor);
	}
	return 0;
}

/* How many pages of 8 KB in a row are free, from this one on? */
static u32 t64_free_at(const struct t64_vol *vol, u32 start, u32 want)
{
	u32 end = min_t(u64, vol->clusters, (u64)start + want);

	return start < end ? find_next_bit(vol->used, end, start) - start : 0;
}

/*
 * Take free blocks for up to @want pages in one piece, if possible from @goal
 * on. They are only taken in memory. @meta: for metadata, which can have the
 * last ones. Returns how many.
 */
static int t64_take(struct super_block *sb, struct t64_vol *vol, u32 goal,
    u32 want, bool meta, u32 *start)
{
	u32 keep = meta ? 0 : clamp(vol->clusters / 256, 4, BMT_GROW), n;
	unsigned long at;

	mutex_lock(&vol->space_lock);
	if (vol->idle <= keep) {
		mutex_unlock(&vol->space_lock);
		return -ENOSPC;
	}
	want = min(want, vol->idle - keep);
	n = t64_free_at(vol, goal, want);
	at = goal;
	while (!n) {
		at = bitmap_find_next_zero_area(vol->used, vol->clusters,
		    vol->cursor, want, 0);
		if (at >= vol->clusters)
			at = bitmap_find_next_zero_area(vol->used,
			    vol->clusters, 0, want, 0);
		if (at < vol->clusters)
			n = want;
		else if (want == 1)
			break;		/* idle is wrong */
		want = max(want / 2, 1);
	}
	if (n) {
		bitmap_set(vol->used, at, n);
		vol->idle -= n;
		vol->cursor = at + n;
	}
	mutex_unlock(&vol->space_lock);
	*start = at;
	return n ? n : -ENOSPC;
}

/* Others can take these again */
static void t64_give(struct t64_vol *vol, u32 start, u32 count)
{
	mutex_lock(&vol->space_lock);
	bitmap_clear(vol->used, start, count);
	vol->idle += count;
	mutex_unlock(&vol->space_lock);
}

/* What a transaction has freed. It is durable, or, without @give, has failed. */
void t64_runs_done(struct list_head *runs, bool give)
{
	struct t64_run *r, *next;

	list_for_each_entry_safe(r, next, runs, list) {
		if (give)
			t64_give(r->vol, r->start, r->count);
		list_del(&r->list);
		kfree(r);
	}
}

/* The current transaction frees these pages */
static int t64_txn_free(struct super_block *sb, struct t64_vol *vol, u32 start,
    u32 count)
{
	struct t64_run *r;
	int err;

	err = t64_sbm_change(sb, vol, start, count, false);
	if (err)
		return err;
	r = kmalloc(sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	r->vol = vol;
	r->start = start;
	r->count = count;
	t64_txn_add_run(sb, &r->list);
	return 0;
}

static int t64_load_bitmap(struct super_block *sb, struct t64_vol *vol, u32 vd)
{
	u32 page, done, i, *buf;
	int err;

	mutex_init(&vol->space_lock);
	vol->clusters = vol->blk_cnt / T64_PG_BLKS;
	err = t64_load_map(sb, true, vd, T64_CELL_SBM, &vol->sbm);
	if (err)
		return err;
	vol->used = kvcalloc(BITS_TO_LONGS(vol->clusters), sizeof(long),
	    GFP_KERNEL);
	buf = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	err = -ENOMEM;
	if (!vol->used || !buf)
		goto out;
	for (page = done = 0; done < vol->clusters; page++, done += SBM_BITS) {
		u32 blk, count, evd, xor = 0;
		u32 n = min(vol->clusters - done, SBM_BITS);
		bool perm;

		err = -EUCLEAN;
		if (!t64_map_lookup(&vol->sbm, page, &evd, &blk, &count, &perm))
			goto out;
		err = t64_page_copy(vol, blk, buf);
		if (err)
			goto out;
		le32_to_cpu_array(buf, ADVFS_PGSZ / 4);
		for (i = 0; i < SBM_WORDS; i++)
			xor ^= buf[2 + i];
		err = -EUCLEAN;
		if (xor != buf[1])
			goto out;
		/* A page is no multiple of 64 bits */
		for (i = 0; i < n; i++)
			if (buf[2 + i / 32] & BIT(i % 32))
				__set_bit(done + i, vol->used);
		cond_resched();
		err = -EINTR;
		if (fatal_signal_pending(current))
			goto out;
	}
	vol->idle = vol->clusters - bitmap_weight(vol->used, vol->clusters);
	err = 0;
out:
	kfree(buf);
	return err;
}

/* Does the bitmap have all these blocks as used? */
bool t64_all_used(const struct t64_vol *vol, u32 blk, u32 pages)
{
	u32 start = blk / T64_PG_BLKS;
	u64 end = (u64)start + pages;

	return blk % T64_PG_BLKS == 0 && end <= vol->clusters &&
	    find_next_zero_bit(vol->used, end, start) >= end;
}

int t64_start_space(struct super_block *sb)
{
	struct t64_vol *vol = t64_vol(sb, 1);
	int err = t64_load_bitmap(sb, vol, 1);

	if (err)
		advfs_err(sb, "the bitmap of the free blocks is damaged: %d\n",
		    err);
	return err;
}

/* ------------------------------------------------------------------ */
/* Mcells                                                             */
/* ------------------------------------------------------------------ */

static struct t64_bmt_page_hdr *t64_txn_bmt_page(struct super_block *sb,
    bool rsvd, u32 vd, u32 page)
{
	struct t64_vol *vol = t64_vol(sb, vd);
	struct t64_bmt_page_hdr *h;

	if (!vol)
		return ERR_PTR(-EUCLEAN);
	h = t64_txn_rsvd_page(sb, vol, rsvd ? &vol->rbmt : &vol->bmt,
	    rsvd ? T64_CELL_BMT0 : T64_CELL_BMT, page);
	if (!IS_ERR(h) && (le32_to_cpu(h->id_version) & T64_BMT_PAGE_ID) != page)
		return ERR_PTR(-EUCLEAN);
	return h;
}

static struct t64_mcell *t64_txn_mcell(struct super_block *sb, bool rsvd,
    const struct t64_mcell_at *at)
{
	struct t64_bmt_page_hdr *h;

	if ((at->mcid & 31) >= T64_MCELLS)
		return ERR_PTR(-EUCLEAN);
	h = t64_txn_bmt_page(sb, rsvd, at->vd, at->mcid >> 5);
	return IS_ERR(h) ? ERR_CAST(h) : (void *)h + T64_MCELL_OFF(at->mcid);
}

/* The first page of the BMT that has free mcells, NO_PAGE if there is none */
static int t64_free_page(struct super_block *sb, u32 vd, u32 *page)
{
	struct t64_mcell_at at = { .vd = vd, .mcid = 0 };
	struct t64_mcell *mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	const __le32 *head;
	int err = 0;

	if (!mc)
		return -ENOMEM;
	head = t64_find_rec_at(sb, false, &at, T64_BSR_MCELL_FREE_LIST,
	    sizeof(*head), NULL, mc);
	if (IS_ERR(head))
		err = PTR_ERR(head) == -ENODATA ? -EUCLEAN : PTR_ERR(head);
	else
		*page = le32_to_cpu(*head);
	kfree(mc);
	return err;
}

static int t64_set_free_page(struct super_block *sb, u32 vd, u32 page)
{
	const struct t64_mcell_at at = { .vd = vd, .mcid = 0 };
	__le32 *head = t64_txn_rec(sb, false, at, T64_BSR_MCELL_FREE_LIST,
	    sizeof(*head));

	if (IS_ERR(head))
		return PTR_ERR(head);
	*head = cpu_to_le32(page);
	return 0;
}

/* Take the first free mcell of this page out of its list */
static struct t64_mcell *t64_take_mcell(struct t64_bmt_page_hdr *h, u32 page,
    u32 *mcid)
{
	struct t64_mcell *mc;
	u32 free = le32_to_cpu(h->free_cnt);

	*mcid = le32_to_cpu(h->next_free_mcid);
	if (*mcid >> 5 != page || (*mcid & 31) >= T64_MCELLS || !free ||
	    free > T64_MCELLS)
		return ERR_PTR(-EUCLEAN);
	mc = (void *)h + T64_MCELL_OFF(*mcid);
	if (mc->tag.num && mc->set_tag.num)
		return ERR_PTR(-EUCLEAN);
	h->next_free_mcid = mc->next_mcid;
	h->free_cnt = cpu_to_le32(free - 1);
	if (free == 1 && h->next_free_mcid)
		return ERR_PTR(-EUCLEAN);
	return mc;
}

/*
 * A new mcell for the file that @like belongs to. t64_txn_begin_cells() has
 * looked if there is one.
 */
static struct t64_mcell *t64_new_mcell(struct super_block *sb, bool rsvd, u32 vd,
    const struct t64_mcell *like, struct t64_mcell_at *at)
{
	struct t64_rec_hdr *rh;
	struct t64_mcell *mc;
	struct t64_bmt_page_hdr *h;
	u32 page;
	int err;

	at->vd = vd;
	if (rsvd) {
		const struct t64_vol *vol = t64_vol(sb, vd);

		page = vol->rbmt.pages - 1;
		h = t64_txn_bmt_page(sb, true, vd, page);
		if (IS_ERR(h))
			return ERR_CAST(h);
		if (!h->next_free_mcid)
			return ERR_PTR(-ENOSPC);
		mc = t64_take_mcell(h, page, &at->mcid);
	} else {
		err = t64_free_page(sb, vd, &page);
		if (err)
			return ERR_PTR(err);
		if (page == NO_PAGE)
			return ERR_PTR(-ENOSPC);
		h = t64_txn_bmt_page(sb, false, vd, page);
		if (IS_ERR(h))
			return ERR_CAST(h);
		mc = t64_take_mcell(h, page, &at->mcid);
		if (!IS_ERR(mc) && !h->free_cnt) {
			err = t64_set_free_page(sb, vd,
			    le32_to_cpu(h->next_free_pg));
			if (err)
				return ERR_PTR(err);
			h->next_free_pg = cpu_to_le32(NO_PAGE);
		}
	}
	if (IS_ERR(mc)) {
		advfs_corrupt(sb, "the list of free mcells is damaged in page %u\n",
		    page);
		return mc;
	}
	memset(mc, 0, sizeof(*mc));
	mc->tag = like->tag;
	mc->set_tag = like->set_tag;
	rh = (struct t64_rec_hdr *)mc->rec;
	rh->bcnt = cpu_to_le16(sizeof(*rh));
	return mc;
}

static int t64_free_mcell(struct super_block *sb, const struct t64_mcell_at *at)
{
	u32 page = at->mcid >> 5, head;
	struct t64_bmt_page_hdr *h;
	struct t64_rec_hdr *rh;
	struct t64_mcell *mc;
	int err;

	h = t64_txn_bmt_page(sb, false, at->vd, page);
	if (IS_ERR(h))
		return PTR_ERR(h);
	if ((at->mcid & 31) >= T64_MCELLS ||
	    le32_to_cpu(h->free_cnt) >= T64_MCELLS)
		return -EUCLEAN;
	mc = (void *)h + T64_MCELL_OFF(at->mcid);
	mc->next_mcid = h->next_free_mcid;
	mc->next_vd = 0;
	mc->link_segment = 0;
	memset(&mc->tag, 0, sizeof(mc->tag));
	memset(&mc->set_tag, 0, sizeof(mc->set_tag));
	rh = (struct t64_rec_hdr *)mc->rec;
	memset(rh, 0, sizeof(*rh));
	rh->bcnt = cpu_to_le16(sizeof(*rh));
	h->next_free_mcid = cpu_to_le32(at->mcid);
	le32_add_cpu(&h->free_cnt, 1);
	if (h->free_cnt != cpu_to_le32(1))
		return 0;
	/* The page had none, so it is not in the list */
	err = t64_free_page(sb, at->vd, &head);
	if (err)
		return err;
	h->next_free_pg = cpu_to_le32(head);
	return t64_set_free_page(sb, at->vd, page);
}

/* ------------------------------------------------------------------ */
/* Extent records                                                     */
/* ------------------------------------------------------------------ */

/* The entries of one record */
struct t64_xrec {
	struct t64_mcell_at at;
	bool first;			/* BSR_XTNTS */
	u32 n;
	struct {
		u32 page, blk;
	} x[MAX_X];
};

static u32 t64_xrec_room(const struct t64_xrec *r)
{
	return r->first ? 2 : 32;
}

static u32 t64_xrec_end(const struct t64_xrec *r)
{
	return r->x[r->n - 1].page;
}

/* Find the record BSR_XTNTS of a file, whose first mcell is @at */
static struct t64_xtnts *t64_txn_xtnts(struct super_block *sb, bool rsvd,
    struct t64_mcell_at *at)
{
	struct t64_mcell *mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	const void *rec;

	if (!mc)
		return ERR_PTR(-ENOMEM);
	rec = t64_find_rec_at(sb, rsvd, at, T64_BSR_XTNTS,
	    sizeof(struct t64_xtnts), NULL, mc);
	kfree(mc);
	if (IS_ERR(rec))
		return ERR_PTR(PTR_ERR(rec) == -ENODATA ? -EUCLEAN :
		    PTR_ERR(rec));
	return t64_txn_rec(sb, rsvd, *at, T64_BSR_XTNTS,
	    sizeof(struct t64_xtnts));
}

/* Read a record, and where the next one is. That has no vd if there is none. */
static int t64_xrec_read(struct super_block *sb, bool rsvd,
    const struct t64_mcell_at *at, bool first, struct t64_xrec *r,
    struct t64_mcell_at *next)
{
	struct t64_mcell_at here = *at;
	const struct t64_xtnt *x;
	struct t64_mcell *mc;
	const void *rec;
	int err = 0;
	u32 i;

	mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	if (!mc)
		return -ENOMEM;
	r->first = first;
	rec = t64_find_rec_at(sb, rsvd, &here, first ? T64_BSR_XTNTS :
	    T64_BSR_XTRA_XTNTS, first ? sizeof(struct t64_xtnts) :
	    sizeof(struct t64_xtra_xtnts), NULL, mc);
	if (IS_ERR(rec) || (!first && here.mcid != at->mcid)) {
		err = !IS_ERR(rec) || PTR_ERR(rec) == -ENODATA ? -EUCLEAN :
		    PTR_ERR(rec);
		goto out;
	}
	r->at = here;
	if (first) {
		const struct t64_xtnts *xr = rec;

		r->n = le16_to_cpu(xr->xcnt);
		x = xr->x;
		next->vd = le32_to_cpu(xr->chain_vd);
		next->mcid = le32_to_cpu(xr->chain_mcid);
	} else {
		const struct t64_xtra_xtnts *xr = rec;

		r->n = le16_to_cpu(xr->xcnt);
		x = xr->x;
		next->vd = le16_to_cpu(mc->next_vd);
		next->mcid = le32_to_cpu(mc->next_mcid);
	}
	if (!r->n || r->n > t64_xrec_room(r)) {
		err = -EUCLEAN;
		goto out;
	}
	for (i = 0; i < r->n; i++) {
		r->x[i].page = le32_to_cpu(x[i].page);
		r->x[i].blk = le32_to_cpu(x[i].blk);
	}
out:
	kfree(mc);
	return err;
}

static int t64_xrec_write(struct super_block *sb, bool rsvd,
    const struct t64_xrec *r)
{
	struct t64_xtnt *x;
	__le16 *xcnt;
	u32 i;

	if (r->first) {
		struct t64_xtnts *xr = t64_txn_rec(sb, rsvd, r->at,
		    T64_BSR_XTNTS, sizeof(*xr));

		if (IS_ERR(xr))
			return PTR_ERR(xr);
		xcnt = &xr->xcnt;
		x = xr->x;
	} else {
		struct t64_xtra_xtnts *xr = t64_txn_rec(sb, rsvd, r->at,
		    T64_BSR_XTRA_XTNTS, sizeof(*xr));

		if (IS_ERR(xr))
			return PTR_ERR(xr);
		xcnt = &xr->xcnt;
		x = xr->x;
	}
	*xcnt = cpu_to_le16(r->n);
	for (i = 0; i < r->n; i++) {
		x[i].page = cpu_to_le32(r->x[i].page);
		x[i].blk = cpu_to_le32(r->x[i].blk);
	}
	return 0;
}

/* The number of mcells with extents, which can overflow in Tru64 too */
static int t64_xrec_count(struct super_block *sb, bool rsvd,
    struct t64_mcell_at first, int change)
{
	struct t64_xtnts *xr = t64_txn_xtnts(sb, rsvd, &first);

	if (IS_ERR(xr))
		return PTR_ERR(xr);
	le16_add_cpu(&xr->mcell_cnt, change);
	return 0;
}

/* Where the record after this one is. @next has no vd if there is none. */
static int t64_xrec_link(struct super_block *sb, bool rsvd,
    const struct t64_xrec *r, const struct t64_mcell_at *next)
{
	if (r->first) {
		struct t64_xtnts *xr = t64_txn_rec(sb, rsvd, r->at,
		    T64_BSR_XTNTS, sizeof(*xr));

		if (IS_ERR(xr))
			return PTR_ERR(xr);
		xr->chain_vd = cpu_to_le32(next->vd);
		xr->chain_mcid = cpu_to_le32(next->mcid);
	} else {
		struct t64_mcell *mc = t64_txn_mcell(sb, rsvd, &r->at);

		if (IS_ERR(mc))
			return PTR_ERR(mc);
		mc->next_vd = cpu_to_le16(next->vd);
		mc->next_mcid = cpu_to_le32(next->mcid);
	}
	return 0;
}

static bool t64_mapped(u32 blk)
{
	return blk != T64_XTNT_TERM && blk != T64_PERM_HOLE;
}

/* Entries that go on with the one before them are not needed */
static void t64_xrec_merge(struct t64_xrec *r)
{
	u32 i, n = 1;

	for (i = 1; i + 1 < r->n; i++) {
		u32 page = r->x[n - 1].page, blk = r->x[n - 1].blk;

		if (t64_mapped(blk) ? r->x[i].blk == blk +
		    (r->x[i].page - page) * T64_PG_BLKS : r->x[i].blk == blk)
			continue;
		r->x[n++] = r->x[i];
	}
	if (r->n > 1)
		r->x[n++] = r->x[r->n - 1];
	r->n = n;
}

/* Put an extent into the hole that it is in, or behind the end. -EUCLEAN if
 * there is no such hole. */
static int t64_xrec_insert(struct t64_xrec *r, u32 page, u32 count, u32 blk)
{
	u32 i, end = t64_xrec_end(r);

	if (page >= end) {
		/* What was the end is a hole, or gone */
		if (page > end)
			r->x[r->n - 1].blk = T64_XTNT_TERM;
		else
			r->n--;
		r->x[r->n].page = page;
		r->x[r->n++].blk = blk;
		r->x[r->n].page = page + count;
		r->x[r->n++].blk = T64_XTNT_TERM;
	} else {
		for (i = 0; r->x[i + 1].page <= page; i++)
			;
		if (t64_mapped(r->x[i].blk) || page + count > r->x[i + 1].page)
			return -EUCLEAN;
		if (page + count < r->x[i + 1].page) {
			memmove(&r->x[i + 2], &r->x[i + 1],
			    (r->n - i - 1) * sizeof(r->x[0]));
			r->x[i + 1].page = page + count;
			r->x[i + 1].blk = T64_XTNT_TERM;
			r->n++;
		}
		if (page > r->x[i].page) {
			memmove(&r->x[i + 2], &r->x[i + 1],
			    (r->n - i - 1) * sizeof(r->x[0]));
			i++;
			r->n++;
		}
		r->x[i].page = page;
		r->x[i].blk = blk;
	}
	t64_xrec_merge(r);
	return 0;
}

/*
 * Add an extent to the records of a file. @first: its first mcell. Changes the
 * pages of up to two records, the first record, and what t64_new_mcell() needs.
 */
static int t64_txn_insert(struct super_block *sb, bool rsvd,
    const struct t64_mcell_at *first, u32 page, u32 count, u32 blk)
{
	struct t64_xrec *r, *new = NULL;
	struct t64_mcell_at at = *first, next;
	const struct t64_mcell *like;
	struct t64_rec_hdr *rh;
	struct t64_mcell *mc;
	u32 keep, n;
	int err;

	r = kmalloc(sizeof(*r), GFP_KERNEL);
	new = kmalloc(sizeof(*new), GFP_KERNEL);
	err = -ENOMEM;
	if (!r || !new)
		goto out;
	for (n = 0; ; n++) {
		err = t64_xrec_read(sb, rsvd, &at, !n, r, &next);
		if (err)
			goto out;
		if (!next.vd || page < t64_xrec_end(r))
			break;
		at = next;
		err = -EUCLEAN;
		if (n == T64_MAX_CHAIN)
			goto out;
	}
	err = t64_xrec_insert(r, page, count, blk);
	if (err)
		goto out;
	if (r->n <= t64_xrec_room(r)) {
		err = t64_xrec_write(sb, rsvd, r);
		goto out;
	}

	/* The last ones go to a new record. A file that grows at its end leaves
	 * full ones behind. */
	like = t64_txn_mcell(sb, rsvd, &r->at);
	err = PTR_ERR_OR_ZERO(like);
	if (err)
		goto out;
	mc = t64_new_mcell(sb, rsvd, r->at.vd, like, &new->at);
	err = PTR_ERR_OR_ZERO(mc);
	if (err)
		goto out;
	rh = (struct t64_rec_hdr *)mc->rec;
	rh->bcnt = cpu_to_le16(sizeof(*rh) + sizeof(struct t64_xtra_xtnts));
	rh->type = T64_BSR_XTRA_XTNTS;
	((struct t64_xtra_xtnts *)(rh + 1))->blks_per_page =
	    cpu_to_le16(T64_PG_BLKS);
	rh = (void *)rh + sizeof(*rh) + sizeof(struct t64_xtra_xtnts);
	rh->bcnt = cpu_to_le16(sizeof(*rh));

	keep = r->first ? 1 : next.vd ? r->n / 2 : 31;
	new->first = false;
	new->n = r->n - keep;
	memcpy(new->x, &r->x[keep], new->n * sizeof(r->x[0]));
	r->n = keep + 1;
	r->x[keep].blk = T64_XTNT_TERM;
	err = t64_xrec_write(sb, rsvd, r);
	if (!err)
		err = t64_xrec_write(sb, rsvd, new);
	if (!err)
		err = t64_xrec_link(sb, rsvd, new, &next);
	if (!err)
		err = t64_xrec_link(sb, rsvd, r, &new->at);
	if (!err)
		err = t64_xrec_count(sb, rsvd, *first, 1);
out:
	kfree(new);
	kfree(r);
	return err;
}

/* ------------------------------------------------------------------ */
/* Extents in memory                                                  */
/* ------------------------------------------------------------------ */

/* The list of @map with one more extent, which is in a hole or behind the end */
static int t64_list_with(const struct t64_map *map, u32 page, u32 count, u32 vd,
    u32 blk, struct t64_list *new)
{
	const struct t64_list *l = map->stripe;
	u32 old = map->stripes ? l->count : 0, i, n = 0;
	u32 end = old ? l->e[old - 1].page : 0;
	struct t64_ext add = { .page = page, .blk = blk, .vd = vd };

	new->alloc = old + 4 + old / 8;
	new->e = kvmalloc_array(new->alloc, sizeof(*new->e), GFP_KERNEL);
	if (!new->e)
		return -ENOMEM;
#define ADD(...) do {							\
	struct t64_ext x_ = __VA_ARGS__, *p_ = n ? &new->e[n - 1] : NULL; \
									\
	if (p_ && p_->page == x_.page)					\
		*p_ = x_;						\
	else if (!p_ || p_->vd != x_.vd || p_->blk == T64_PERM_HOLE ||	\
	    (t64_mapped(p_->blk) ? x_.blk != p_->blk +			\
	    (x_.page - p_->page) * T64_PG_BLKS : x_.blk != p_->blk))	\
		new->e[n++] = x_;					\
} while (0)
	for (i = 0; i + 1 < old && l->e[i].page < page; i++)
		ADD(l->e[i]);
	if (page > end)
		ADD((struct t64_ext){ .page = end, .blk = T64_XTNT_TERM,
		    .vd = vd });
	ADD(add);
	if (page + count < end) {
		ADD((struct t64_ext){ .page = page + count,
		    .blk = T64_XTNT_TERM, .vd = vd });
		for (; i + 1 < old; i++)
			ADD(l->e[i]);
	}
#undef ADD
	/* The end is always there, also behind a hole */
	new->e[n++] = (struct t64_ext){ .page = max(end, page + count),
	    .blk = T64_XTNT_TERM, .vd = vd };
	new->count = n;
	return 0;
}

static int t64_map_one(struct t64_map *map)
{
	if (map->stripes)
		return 0;
	map->stripe = kzalloc(sizeof(*map->stripe), GFP_KERNEL);
	if (!map->stripe)
		return -ENOMEM;
	map->stripes = 1;
	return 0;
}

static void t64_map_swap(struct t64_map *map, struct t64_list *new, u32 count)
{
	swap(*map->stripe, *new);
	map->pages += count;
}

/* ------------------------------------------------------------------ */
/* A larger BMT                                                       */
/* ------------------------------------------------------------------ */

static int t64_init_bmt(struct t64_vol *vol, u32 blk, u32 page, u32 count)
{
	struct t64_bmt_page_hdr *h = kzalloc(ADVFS_PGSZ, GFP_KERNEL);
	u32 i, k;
	int err = 0;

	if (!h)
		return -ENOMEM;
	for (i = 0; i < T64_MCELLS; i++) {
		struct t64_mcell *mc = (void *)h + T64_MCELL_OFF(i);

		((struct t64_rec_hdr *)mc->rec)->bcnt =
		    cpu_to_le16(sizeof(struct t64_rec_hdr));
	}
	h->free_cnt = cpu_to_le32(T64_MCELLS);
	for (k = 0; k < count && !err; k++, page++) {
		h->next_free_mcid = cpu_to_le32(page << 5);
		h->next_free_pg = cpu_to_le32(k + 1 < count ? page + 1 :
		    NO_PAGE);
		h->id_version = cpu_to_le32(page | T64_LAST_VERSION <<
		    T64_BMT_VERSION_SHIFT);
		for (i = 0; i + 1 < T64_MCELLS; i++) {
			struct t64_mcell *mc = (void *)h + T64_MCELL_OFF(i);

			mc->next_mcid = cpu_to_le32(page << 5 | (i + 1));
		}
		err = bdev_rw_virt(vol->bdev, blk + k * T64_PG_BLKS, h,
		    ADVFS_PGSZ, REQ_OP_WRITE | REQ_META);
	}
	kfree(h);
	return err;
}

/*
 * More pages for the BMT, which has no free mcells any more. The recovery looks
 * for its pages with the extents that it finds in the RBMT, and Tru64 does that
 * before it replays the log. So these extents go to their place before there is
 * a record with a change in one of the new pages.
 */
static int t64_grow_bmt(struct super_block *sb, u32 vd)
{
	const struct t64_mcell_at first = { .vd = vd, .mcid = T64_CELL_BMT };
	struct t64_vol *vol = t64_vol(sb, vd);
	const struct t64_list *l = vol->bmt.stripe;
	u32 page, start, goal, want, head;
	struct t64_list new = {};
	int n = 0, err;

	err = t64_txn_begin_alone(sb, 6);
	if (err)
		return err;
	/* Somebody else can have been here */
	err = t64_free_page(sb, vd, &head);
	if (err || head != NO_PAGE)
		goto abort;
	page = l->e[l->count - 1].page;
	goal = l->count > 1 ? l->e[l->count - 2].blk / T64_PG_BLKS + page -
	    l->e[l->count - 2].page : 0;
	/* Not all that is left: files need it too */
	mutex_lock(&vol->space_lock);
	want = clamp(vol->idle / 8, 1, BMT_GROW);
	mutex_unlock(&vol->space_lock);
	n = t64_take(sb, vol, goal, want, true, &start);
	err = min(n, 0);
	if (err)
		goto abort;
	err = -EFBIG;
	if (page + n > T64_BMT_PAGE_ID)
		goto abort;
	err = t64_init_bmt(vol, start * T64_PG_BLKS, page, n);
	if (!err)
		err = t64_sbm_change(sb, vol, start, n, true);
	if (!err)
		err = t64_txn_insert(sb, true, &first, page, n,
		    start * T64_PG_BLKS);
	if (!err)
		err = t64_set_free_page(sb, vd, page);
	if (!err)
		err = t64_list_with(&vol->bmt, page, n, vd,
		    start * T64_PG_BLKS, &new);
	if (err)
		goto abort;
	down_write(&vol->bmt_lock);
	t64_map_swap(&vol->bmt, &new, n);
	up_write(&vol->bmt_lock);
	kvfree(new.e);
	return t64_txn_commit_alone(sb);

abort:
	if (n > 0)
		t64_give(vol, start, n);
	t64_txn_abort_alone(sb);
	return err;
}

/*
 * Begin a transaction that needs up to @cells new mcells for files, and changes
 * @most pages.
 */
int t64_txn_begin_cells(struct super_block *sb, u32 most, u32 cells)
{
	for (;;) {
		struct t64_bmt_page_hdr h;
		u32 page, free = 0, vd, blk, count;
		struct t64_vol *vol = t64_vol(sb, 1);
		bool perm;
		int err;

		err = t64_txn_begin(sb, most);
		if (err)
			return err;
		err = t64_free_page(sb, 1, &page);
		while (!err && free < cells && page != NO_PAGE) {
			err = -EUCLEAN;
			if (!t64_map_lookup(&vol->bmt, page, &vd, &blk, &count,
			    &perm))
				break;
			err = t64_page_read(vol, blk, 0, &h, sizeof(h));
			/* A page without any would go round in a circle */
			if (!err && !h.free_cnt)
				err = -EUCLEAN;
			free += le32_to_cpu(h.free_cnt);
			page = le32_to_cpu(h.next_free_pg);
		}
		if (!err && free >= cells)
			return 0;
		t64_txn_abort(sb);
		if (err) {
			if (err == -EUCLEAN)
				advfs_corrupt(sb, "the list of pages with free mcells is damaged\n");
			return err;
		}
		err = t64_grow_bmt(sb, 1);
		if (err)
			return err;
	}
}
