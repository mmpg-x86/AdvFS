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
 *
 * New blocks can have anything in them. Those that can be seen as soon as they
 * are in the file are cleared before. The others are behind its end, which only
 * moves on the volume after the data are there, see t64_store_inode().
 *
 * The quota files have what each user and each group uses. That changes in the
 * transactions that change the use. Limits are not enforced.
 *
 * Locks: map_lock of the file, that of a quota file, the transaction, and then
 * one of map_sem, bmt_sem, rsvd_sem and space_lock. trim_lock is before
 * space_lock, and its holder takes no other one.
 */

#include "advfs_tru64.h"
#include <linux/bitmap.h>
#include <linux/blkdev.h>
#include <linux/filelock.h>
#include <linux/pagemap.h>
#include <linux/quotaops.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/uio.h>
#include <linux/unaligned.h>

#define SBM_WORDS	(ADVFS_PGSZ / 4 - 2)	/* after a number, and the XOR */
#define SBM_BITS	(SBM_WORDS * 32)
#define BMT_GROW	128U			/* pages */
#define TAGS_GROW	8U			/* pages, as in Tru64 */
#define NO_PAGE		((u32)-1)		/* the end of a list of pages */
#define MAX_X		36			/* what one change can make */
#define MAX_FILL	8192U			/* pages, less than SBM_BITS */
#define FILL_CHANGES	12			/* pages that t64_fill() changes */
#define CUT_CHANGES	22			/* the same for a part of t64_cut() */
#define CUT_BITMAPS	12U			/* those of the bitmap among them */
#define TRIM_MAX	16384U			/* pages that a discard takes */
#define QUOTA_BLKS	T64_PG_BLKS		/* a page in units of the quota */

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
int t64_sbm_change(struct super_block *sb, struct t64_vol *vol,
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

/* So many are left for metadata */
static u32 t64_keep(const struct t64_vol *vol)
{
	return clamp(vol->clusters / 256, 4, BMT_GROW);
}

/*
 * Take free blocks for up to @want pages in one piece, if possible from @goal
 * on. They are only taken in memory. @meta: for metadata, which can have the
 * last ones. Returns how many.
 */
static int t64_take(struct super_block *sb, struct t64_vol *vol, u32 goal,
    u32 want, bool meta, u32 *start)
{
	unsigned long at;
	u32 keep, n;

	keep = meta ? 0 : t64_keep(vol);
	mutex_lock(&vol->space_lock);
	while (vol->idle <= keep) {
		bool wait = vol->trimming;

		mutex_unlock(&vol->space_lock);
		if (!wait)
			return -ENOSPC;
		/* A discard has the last ones, and gives them back */
		mutex_lock(&vol->trim_lock);
		mutex_lock(&vol->space_lock);
		mutex_unlock(&vol->trim_lock);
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
void t64_give(struct t64_vol *vol, u32 start, u32 count)
{
	mutex_lock(&vol->space_lock);
	bitmap_clear(vol->used, start, count);
	vol->idle += count;
	mutex_unlock(&vol->space_lock);
}

void t64_count_idle(struct t64_vol *vol, u32 *idle, u32 *avail)
{
	mutex_lock(&vol->space_lock);
	*idle = vol->idle + vol->freed + vol->trimming;
	*avail = *idle - min(*idle, t64_keep(vol));
	mutex_unlock(&vol->space_lock);
}

/*
 * Take the next free run of at least @min pages from *@pos on, up to @end, or
 * its first TRIM_MAX pages. Then @more is set, and the rest comes with the next
 * call. Returns how many, 0 if there is none.
 */
static u32 t64_take_trim(struct t64_vol *vol, u32 *pos, u32 end, u32 min,
    bool *more)
{
	u32 at, n = 0;

	mutex_lock(&vol->space_lock);
	for (at = *pos; at < end; at += n) {
		at = find_next_zero_bit(vol->used, end, at);
		if (at >= end)
			break;
		n = find_next_bit(vol->used, end, at) - at;
		if (n >= min || (*more && at == *pos))
			break;
	}
	n = at < end ? n : 0;
	*more = n > TRIM_MAX;
	n = min(n, TRIM_MAX);
	if (n) {
		bitmap_set(vol->used, at, n);
		vol->idle -= n;
		vol->trimming = n;
	}
	mutex_unlock(&vol->space_lock);
	*pos = at;
	return n;
}

/*
 * The range is in bytes of the volume. While the device discards blocks, nobody
 * can take them. They were freed by durable transactions, so that no file has
 * them after a crash.
 */
long t64_ioctl_fitrim(struct file *file, unsigned long arg)
{
	struct fstrim_range __user *user = (struct fstrim_range __user *)arg;
	struct super_block *sb = file_inode(file)->i_sb;
	struct t64_vol *vol = t64_vol(sb, 1);
	u64 end, min, trimmed = 0;
	struct fstrim_range range;
	bool more = false;
	u32 pos, n;
	int err;

	if (copy_from_user(&range, user, sizeof(range)))
		return -EFAULT;
	if (range.len < ADVFS_PGSZ)
		return -EINVAL;
	err = mnt_want_write_file(file);
	if (err)
		return err;
	err = -EROFS;
	if (!T64_SB(sb)->jnl)
		goto out;
	err = -EIO;
	if (t64_is_shutdown(sb))
		goto out;
	err = -EOPNOTSUPP;
	if (!bdev_max_discard_sectors(vol->bdev))
		goto out;
	err = -EINVAL;
	if (range.start >= (u64)vol->clusters * ADVFS_PGSZ)
		goto out;
	err = 0;
	if (check_add_overflow(range.start, range.len, &end))
		end = U64_MAX;
	end = min_t(u64, end / ADVFS_PGSZ, vol->clusters);
	min = max_t(u64, range.minlen, bdev_discard_granularity(vol->bdev));
	min = min / ADVFS_PGSZ + !!(min % ADVFS_PGSZ);
	pos = DIV_ROUND_UP_ULL(range.start, ADVFS_PGSZ);
	while (!err && pos < end && min <= end) {
		mutex_lock(&vol->trim_lock);
		n = t64_take_trim(vol, &pos, end, min, &more);
		if (n) {
			err = blkdev_issue_discard(vol->bdev,
			    (sector_t)pos * T64_PG_BLKS,
			    (sector_t)n * T64_PG_BLKS, GFP_NOFS);
			mutex_lock(&vol->space_lock);
			bitmap_clear(vol->used, pos, n);
			vol->idle += n;
			vol->trimming = 0;
			mutex_unlock(&vol->space_lock);
		}
		mutex_unlock(&vol->trim_lock);
		if (!n)
			break;
		pos += n;
		if (!err) {
			trimmed += n;
			if (t64_is_shutdown(sb))
				err = -EIO;
			else if (fatal_signal_pending(current))
				err = -EINTR;
		}
		cond_resched();
	}
out:
	mnt_drop_write_file(file);
	range.len = trimmed * ADVFS_PGSZ;
	if (!err && copy_to_user(user, &range, sizeof(range)))
		err = -EFAULT;
	return err;
}

/* What a transaction has freed. It is durable, or, without @give, has failed. */
void t64_runs_done(struct list_head *runs, bool give)
{
	struct t64_run *r, *next;

	list_for_each_entry_safe(r, next, runs, list) {
		mutex_lock(&r->vol->space_lock);
		r->vol->freed -= r->count;
		mutex_unlock(&r->vol->space_lock);
		if (give)
			t64_give(r->vol, r->start, r->count);
		list_del(&r->list);
		kfree(r);
	}
}

/* Buffers for pages that were metadata, with the locks of the log. Most files
 * have none. */
void t64_runs_forget(struct t64_jnl *j, const struct list_head *runs)
{
	const struct t64_run *r;
	struct t64_buf *b;

	list_for_each_entry(r, runs, list) {
		u32 blk = r->start * T64_PG_BLKS;
		u32 last = blk + r->count * T64_PG_BLKS - 1;

		while ((b = t64_buf_next(r->vol, &blk, last)))
			t64_jnl_forget(j, b);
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
	mutex_lock(&vol->space_lock);
	vol->freed += count;
	mutex_unlock(&vol->space_lock);
	t64_txn_add_run(sb, &r->list);
	return 0;
}

static int t64_load_bitmap(struct super_block *sb, struct t64_vol *vol, u32 vd)
{
	u32 page, done, i, *buf;
	int err;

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

static bool t64_run_used(const struct t64_vol *vol, u32 blk, u32 pages)
{
	u32 start = blk / T64_PG_BLKS;
	u64 end = (u64)start + pages;

	return blk % T64_PG_BLKS == 0 && end <= vol->clusters &&
	    find_next_zero_bit(vol->used, end, start) >= end;
}

/* Does the bitmap have all blocks of a file as used? If not, they could be given
 * to another one too. */
bool t64_all_used(struct t64_vol *vol, const struct t64_map *map)
{
	bool used = true;
	u32 i, k;

	mutex_lock(&vol->space_lock);
	for (i = 0; i < map->stripes && used; i++) {
		const struct t64_list *l = &map->stripe[i];

		for (k = 0; k + 1 < l->count && used; k++)
			used = !t64_has_blk(l->e[k].blk) || t64_run_used(vol,
			    l->e[k].blk, l->e[k + 1].page - l->e[k].page);
	}
	mutex_unlock(&vol->space_lock);
	return used;
}

int t64_start_space(struct super_block *sb)
{
	const struct t64_sb *ts = T64_SB(sb);
	struct t64_vol *vol = t64_vol(sb, 1);
	int err = t64_load_bitmap(sb, vol, 1);
	u32 i;

	for (i = 0; i < ts->rsvd_count && !err; i++) {
		if (!t64_run_used(vol, ts->rsvd[i].blk, ts->rsvd[i].page))
			err = -EUCLEAN;
	}
	for (i = 0; i < ts->set_count && !err; i++) {
		if (!t64_all_used(vol, &ts->sets[i].tagdir.map) ||
		    !t64_all_used(vol, &ts->sets[i].frags.map))
			err = -EUCLEAN;
	}
	if (err)
		advfs_err(sb, "the bitmap of the free blocks is damaged: %d\n",
		    err);
	return err;
}

void t64_stop_space(struct t64_vol *vol)
{
	kvfree(vol->used);
	vol->used = NULL;
	t64_map_free(&vol->sbm);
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

struct t64_mcell *t64_txn_mcell(struct super_block *sb, bool rsvd,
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
	if (mc->tag.num || mc->set_tag.num)
		return ERR_PTR(-EUCLEAN);
	h->next_free_mcid = mc->next_mcid;
	h->free_cnt = cpu_to_le32(free - 1);
	if (free == 1 && h->next_free_mcid)
		return ERR_PTR(-EUCLEAN);
	return mc;
}

/* A new mcell for a file. t64_txn_begin_cells() has looked if there is one. */
struct t64_mcell *t64_new_mcell(struct super_block *sb, bool rsvd, u32 vd,
    struct t64_tag tag, struct t64_tag set_tag, struct t64_mcell_at *at)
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
	mc->tag = tag;
	mc->set_tag = set_tag;
	rh = (struct t64_rec_hdr *)mc->rec;
	rh->bcnt = cpu_to_le16(sizeof(*rh));
	return mc;
}

int t64_free_mcell(struct super_block *sb, const struct t64_mcell_at *at)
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

/* Where the record after the one in @at is. @next has no vd if there is none. */
static int t64_xrec_link(struct super_block *sb, bool rsvd,
    bool first, const struct t64_mcell_at *at, const struct t64_mcell_at *next)
{
	if (first) {
		struct t64_xtnts *xr = t64_txn_rec(sb, rsvd, *at,
		    T64_BSR_XTNTS, sizeof(*xr));

		if (IS_ERR(xr))
			return PTR_ERR(xr);
		xr->chain_vd = cpu_to_le32(next->vd);
		xr->chain_mcid = cpu_to_le32(next->mcid);
	} else {
		struct t64_mcell *mc = t64_txn_mcell(sb, rsvd, at);

		if (IS_ERR(mc))
			return PTR_ERR(mc);
		mc->next_vd = cpu_to_le16(next->vd);
		mc->next_mcid = cpu_to_le32(next->mcid);
	}
	return 0;
}

/* Entries that go on with the one before them are not needed */
static void t64_xrec_merge(struct t64_xrec *r)
{
	u32 i, n = 1;

	for (i = 1; i + 1 < r->n; i++) {
		u32 page = r->x[n - 1].page, blk = r->x[n - 1].blk;

		if (t64_has_blk(blk) ? r->x[i].blk == blk +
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
		if (t64_has_blk(r->x[i].blk) || page + count > r->x[i + 1].page)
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
 * Store a record whose entries have changed. If there are too many now, the last
 * ones go to a new record. @first: the first mcell of the file. @next: the record
 * after this one, without a vd if there is none.
 */
static int t64_txn_put_record(struct super_block *sb, bool rsvd,
    const struct t64_mcell_at *first, struct t64_xrec *r,
    const struct t64_mcell_at *next)
{
	const struct t64_mcell *like;
	struct t64_rec_hdr *rh;
	struct t64_mcell *mc;
	struct t64_xrec *new;
	u32 keep;
	int err;

	if (r->n <= t64_xrec_room(r))
		return t64_xrec_write(sb, rsvd, r);

	new = kmalloc(sizeof(*new), GFP_KERNEL);
	if (!new)
		return -ENOMEM;
	like = t64_txn_mcell(sb, rsvd, &r->at);
	err = PTR_ERR_OR_ZERO(like);
	if (err)
		goto out;
	mc = t64_new_mcell(sb, rsvd, r->at.vd, like->tag, like->set_tag,
	    &new->at);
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

	/* A file that grows at its end leaves full ones behind */
	keep = r->first ? 1 : next->vd ? r->n / 2 : 31;
	/* A hole goes with what is after it. The first record can be empty. */
	if (!t64_has_blk(r->x[keep - 1].blk))
		keep--;
	new->first = false;
	new->n = r->n - keep;
	memcpy(new->x, &r->x[keep], new->n * sizeof(r->x[0]));
	r->n = keep + 1;
	r->x[keep].blk = T64_XTNT_TERM;
	err = t64_xrec_write(sb, rsvd, r);
	if (!err)
		err = t64_xrec_write(sb, rsvd, new);
	if (!err)
		err = t64_xrec_link(sb, rsvd, false, &new->at, next);
	if (!err)
		err = t64_xrec_link(sb, rsvd, r->first, &r->at, &new->at);
	if (!err)
		err = t64_xrec_count(sb, rsvd, *first, 1);
out:
	kfree(new);
	return err;
}

/*
 * Add an extent to the records of a file. @first: its first mcell. Changes the
 * pages of up to two records, the first record, and what t64_new_mcell() needs.
 */
static int t64_txn_insert(struct super_block *sb, bool rsvd,
    const struct t64_mcell_at *first, u32 page, u32 count, u32 blk)
{
	struct t64_mcell_at at = *first, next;
	struct t64_xrec *r;
	u32 n;
	int err;

	r = kmalloc(sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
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
	if (!err)
		err = t64_txn_put_record(sb, rsvd, first, r, &next);
out:
	kfree(r);
	return err;
}

/* ------------------------------------------------------------------ */
/* Extents in memory                                                  */
/* ------------------------------------------------------------------ */

/*
 * The list of @map with one more extent, which is in a hole or behind the end.
 * Two holes in a row stay two, as they can be in two records.
 */
static int t64_list_with(const struct t64_map *map, u32 page, u32 count, u32 vd,
    u32 blk, struct t64_list *new)
{
	const struct t64_list *l = map->stripe;
	u32 old = l->count, i, n = 0, end = l->e[old - 1].page;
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
	else if (!p_ || !t64_has_blk(p_->blk) || x_.blk != p_->blk +	\
	    (x_.page - p_->page) * T64_PG_BLKS)				\
		new->e[n++] = x_;					\
} while (0)
	for (i = 0; i + 1 < old && l->e[i].page < page; i++)
		ADD(l->e[i]);
	if (page > end)
		ADD((struct t64_ext){ .page = end, .blk = T64_XTNT_TERM,
		    .vd = vd });
	ADD(add);
	/* The hole can have begun with the page */
	while (i + 1 < old && l->e[i].page < page + count)
		i++;
	if (page + count < l->e[i].page)
		ADD((struct t64_ext){ .page = page + count,
		    .blk = T64_XTNT_TERM, .vd = vd });
	for (; i + 1 < old; i++)
		ADD(l->e[i]);
#undef ADD
	/* The last one only has the end */
	new->e[n++] = (struct t64_ext){ .page = max(end, page + count),
	    .blk = T64_XTNT_TERM, .vd = vd };
	new->count = n;
	return 0;
}

/* The list of @map with a hole from @page to @end, which is not behind the last
 * entry. Nothing that is a hole now gets longer, see t64_list_with(). */
static int t64_list_without(const struct t64_map *map, u32 page, u32 end,
    struct t64_list *new)
{
	const struct t64_list *l = map->stripe;
	u32 i, n = 0;

	new->alloc = l->count + 4;
	new->e = kvmalloc_array(new->alloc, sizeof(*new->e), GFP_KERNEL);
	if (!new->e)
		return -ENOMEM;
	for (i = 0; l->e[i].page < page; i++)
		new->e[n++] = l->e[i];
	new->e[n] = l->e[i ? i - 1 : 0];
	new->e[n].page = page;
	new->e[n++].blk = T64_XTNT_TERM;
	while (i + 1 < l->count && l->e[i + 1].page <= end)
		i++;
	if (i && l->e[i].page > end)
		i--;
	for (; i < l->count; i++, n++) {
		new->e[n] = l->e[i];
		if (l->e[i].page < end) {
			new->e[n].page = end;
			if (t64_has_blk(l->e[i].blk))
				new->e[n].blk += (end - l->e[i].page) *
				    T64_PG_BLKS;
		}
	}
	new->count = n;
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

/* Are there @cells free mcells for files? Returns 1 or 0, or an error. */
static int t64_has_cells(struct super_block *sb, u32 cells)
{
	struct t64_vol *vol = t64_vol(sb, 1);
	u32 page, free = 0, vd, blk, count;
	struct t64_bmt_page_hdr h;
	bool perm;
	int err;

	err = t64_free_page(sb, 1, &page);
	while (!err && free < cells && page != NO_PAGE) {
		err = -EUCLEAN;
		if (!t64_map_lookup(&vol->bmt, page, &vd, &blk, &count, &perm))
			break;
		err = t64_page_read(vol, blk, 0, &h, sizeof(h));
		/* A page without any would go round in a circle */
		if (!err && !h.free_cnt)
			err = -EUCLEAN;
		free += le32_to_cpu(h.free_cnt);
		page = le32_to_cpu(h.next_free_pg);
	}
	if (err == -EUCLEAN)
		advfs_corrupt(sb, "the list of pages with free mcells is damaged\n");
	return err ? err : free >= cells;
}

/* The list of pages with free mcells goes on with @next */
static int t64_init_bmt(struct t64_vol *vol, u32 blk, u32 page, u32 count,
    u32 next)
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
		    next);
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
 * More pages for the BMT, if it has less than @cells free mcells. The recovery looks
 * for its pages with the extents that it finds in the RBMT, and Tru64 does that
 * before it replays the log. So these extents go to their place before there is
 * a record with a change in one of the new pages.
 */
static int t64_grow_bmt(struct super_block *sb, u32 cells)
{
	const u32 vd = 1;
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
	err = t64_has_cells(sb, cells);
	if (err) {
		err = min(err, 0);
		goto abort;
	}
	err = t64_free_page(sb, vd, &head);
	if (err)
		goto abort;
	page = l->e[l->count - 1].page;
	goal = l->count > 1 ? l->e[l->count - 2].blk / T64_PG_BLKS + page -
	    l->e[l->count - 2].page : 0;
	/* Not all that is left: files need it too */
	mutex_lock(&vol->space_lock);
	want = clamp((vol->idle + vol->trimming) / 8, 1, BMT_GROW);
	mutex_unlock(&vol->space_lock);
	n = t64_take(sb, vol, goal, want, true, &start);
	err = min(n, 0);
	if (err)
		goto abort;
	err = -EFBIG;
	if (page + n > T64_BMT_PAGE_ID)
		goto abort;
	err = t64_init_bmt(vol, start * T64_PG_BLKS, page, n, head);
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
	if (!err)
		err = t64_add_rsvd(sb, start * T64_PG_BLKS, n, T64_CELL_BMT);
	if (err)
		goto abort;
	down_write(&vol->bmt_sem);
	t64_map_swap(&vol->bmt, &new, n);
	up_write(&vol->bmt_sem);
	kvfree(new.e);
	return t64_txn_commit_alone(sb);

abort:
	kvfree(new.e);
	t64_txn_abort_alone(sb);
	if (n > 0)
		t64_give(vol, start, n);
	return err;
}

/*
 * Begin a transaction that needs up to @cells new mcells for files, and changes
 * @most pages.
 */
int t64_txn_begin_cells(struct super_block *sb, u32 most, u32 cells)
{
	for (;;) {
		int err = t64_txn_begin(sb, most);

		if (err)
			return err;
		err = t64_has_cells(sb, cells);
		if (err > 0)
			return 0;
		t64_txn_abort(sb);
		if (!err)
			err = t64_grow_bmt(sb, cells);
		if (err)
			return err;
	}
}

/* ------------------------------------------------------------------ */
/* Tag directories                                                    */
/* ------------------------------------------------------------------ */

static void *t64_txn_tag_blk(struct super_block *sb, const struct t64_set *set,
    u32 page, u32 blk)
{
	const advfs_tag_t set_tag = { .num = ADVFS_W32(T64_ROOT_SET) };
	const advfs_tag_t tag = {
		.num = ADVFS_W32(set->tag),
		.seq = ADVFS_W32(set->tag_seq),
	};

	return t64_txn_page(sb, t64_vol(sb, 1), blk, &set_tag, &tag, page);
}

/* A page of the tag directory of a fileset, that is initialized */
static struct t64_tagdir_hdr *t64_txn_tag_page(struct super_block *sb,
    const struct t64_set *set, u32 page)
{
	struct t64_tagdir_hdr *h;
	u32 vd, blk, count;
	bool perm;

	if (page >= set->tag_pages || !t64_map_lookup(&set->tagdir.map, page,
	    &vd, &blk, &count, &perm))
		return ERR_PTR(-EUCLEAN);
	h = t64_txn_tag_blk(sb, set, page, blk);
	return !IS_ERR(h) && le32_to_cpu(h->page) != page ?
	    ERR_PTR(-EUCLEAN) : h;
}

/* In a transaction: is there a tag for a new file? 0: t64_grow_tags() helps. */
int t64_tag_is_free(struct super_block *sb, const struct t64_set *set)
{
	__le32 head;
	int err = t64_meta_read(sb, &set->tagdir, sizeof(struct t64_tagdir_hdr),
	    &head, sizeof(head));

	return err ? err : head != 0;
}

/* Take a free tag. The caller says where the mcell of the file is. */
struct t64_tagmap *t64_txn_new_tag(struct super_block *sb,
    const struct t64_set *set, struct t64_tag *tag)
{
	struct t64_tagdir_hdr *first, *h;
	struct t64_tagmap *map;
	u32 page, slot, seq, next;
	__le32 *head;

	first = t64_txn_tag_page(sb, set, 0);
	if (IS_ERR(first))
		return ERR_CAST(first);
	head = (void *)(first + 1);
	page = le32_to_cpu(*head) - 1;
	h = t64_txn_tag_page(sb, set, page);
	if (IS_ERR(h))
		return ERR_CAST(h);
	slot = le16_to_cpu(h->next_free_map) - 1;
	/* The first one of all has the head of the list */
	if (slot >= T64_TAGS_PG || (!page && !slot))
		goto damaged;
	map = (struct t64_tagmap *)(h + 1) + slot;
	seq = le16_to_cpu(map->seq);
	next = le32_to_cpu(map->mcid);
	if (!seq || seq >= T64_TD_DEAD || next > T64_TAGS_PG)
		goto damaged;
	h->next_free_map = cpu_to_le16(next);
	le16_add_cpu(&h->alloc_maps, 1);
	if (!next)
		*head = h->next_free;
	seq |= T64_TD_IN_USE;
	map->seq = cpu_to_le16(seq);
	tag->num = cpu_to_le32(page * T64_TAGS_PG + slot);
	tag->seq = cpu_to_le32(seq);
	return map;

damaged:
	advfs_corrupt(sb, "the free tags of %s are damaged in page %u\n",
	    set->name, page);
	return ERR_PTR(-EUCLEAN);
}

/* The entry of a tag in its page, NULL if the sequence number is not @seq */
static struct t64_tagmap *t64_tagmap_at(struct t64_tagdir_hdr *h, u32 tag,
    u32 seq)
{
	struct t64_tagmap *map = (struct t64_tagmap *)(h + 1) + tag % T64_TAGS_PG;

	return le16_to_cpu(map->seq) == seq ? map : NULL;
}

/* A file with this tag is deleted. It keeps the tag as long as it is open. */
int t64_txn_unuse_tag(struct super_block *sb, const struct t64_set *set,
    u32 tag, u32 seq)
{
	struct t64_tagdir_hdr *h = t64_txn_tag_page(sb, set, tag / T64_TAGS_PG);
	struct t64_tagmap *map;

	if (IS_ERR(h))
		return PTR_ERR(h);
	map = t64_tagmap_at(h, tag, seq);
	if (!map || !(seq & T64_TD_IN_USE))
		return -EUCLEAN;
	map->seq = cpu_to_le16(seq & ~T64_TD_IN_USE);
	return 0;
}

/* The next file can have this tag, with another sequence number. Changes two
 * pages. */
int t64_txn_free_tag(struct super_block *sb, const struct t64_set *set, u32 tag,
    u32 seq)
{
	const u32 page = tag / T64_TAGS_PG;
	struct t64_tagdir_hdr *h = t64_txn_tag_page(sb, set, page), *first;
	struct t64_tagmap *map;
	__le32 *head;

	if (IS_ERR(h))
		return PTR_ERR(h);
	seq &= ~T64_TD_IN_USE;
	map = t64_tagmap_at(h, tag, seq);
	if (!map || !h->alloc_maps)
		return -EUCLEAN;
	le16_add_cpu(&h->alloc_maps, -1);
	map->seq = cpu_to_le16(++seq);
	if (seq >= T64_TD_DEAD) {
		le16_add_cpu(&h->dead_maps, 1);
		return 0;
	}
	map->mcid = cpu_to_le32(le16_to_cpu(h->next_free_map));
	if (!h->next_free_map) {
		/* The page had none, so it is not in the list */
		first = t64_txn_tag_page(sb, set, 0);
		if (IS_ERR(first))
			return PTR_ERR(first);
		head = (void *)(first + 1);
		h->next_free = *head;
		*head = cpu_to_le32(page + 1);
	}
	h->next_free_map = cpu_to_le16(tag % T64_TAGS_PG + 1);
	return 0;
}

/* A page with only free tags, the last one in the list */
static void t64_init_tags(struct t64_tagdir_hdr *h, u32 page)
{
	struct t64_tagmap *map = (void *)(h + 1);
	u32 i;

	memset(h, 0, ADVFS_PGSZ);
	h->page = cpu_to_le32(page);
	h->next_free_map = cpu_to_le16(1);
	for (i = 0; i < T64_TAGS_PG; i++) {
		map[i].seq = cpu_to_le16(1);
		if (i + 1 < T64_TAGS_PG)
			map[i].mcid = cpu_to_le32(i + 2);
	}
}

/*
 * No tag of this fileset is free: initialize one more page of them. If the file
 * has no more pages it gets some. The recovery of Tru64 can keep the old number
 * of pages while it goes through the log, so the new one is in its place before
 * a record has a file with one of the new tags.
 */
int t64_grow_tags(struct super_block *sb, struct t64_set *set)
{
	const struct t64_list *l = set->tagdir.map.stripe;
	struct t64_vol *vol = t64_vol(sb, 1);
	u32 page, end, start = 0, blk, count, vd;
	struct t64_tagdir_hdr *first, *h;
	struct t64_list new = {};
	__le32 *anchor;
	bool perm;
	int n = 0, err;

	for (;;) {
		err = t64_txn_begin_alone(sb, 10);
		if (err)
			return err;
		/* For one more record with extents */
		err = t64_has_cells(sb, 1);
		if (err)
			break;
		t64_txn_abort_alone(sb);
		err = t64_grow_bmt(sb, 1);
		if (err)
			return err;
	}
	first = err < 0 ? ERR_PTR(err) : t64_txn_tag_page(sb, set, 0);
	err = PTR_ERR_OR_ZERO(first);
	if (err)
		goto abort;
	anchor = (void *)(first + 1);
	/* Somebody else can have been here */
	if (anchor[0])
		goto abort;
	page = le32_to_cpu(anchor[1]);
	end = l->e[l->count - 1].page;
	err = -EUCLEAN;
	if (page != set->tag_pages || page > end)
		goto abort;
	/* Tags are positive numbers */
	err = -ENOSPC;
	if (page >= S32_MAX / T64_TAGS_PG)
		goto abort;
	if (page < end) {
		err = -EUCLEAN;
		if (!t64_map_lookup(&set->tagdir.map, page, &vd, &blk, &count,
		    &perm))
			goto abort;
	} else {
		n = t64_take(sb, vol, l->e[l->count - 2].blk / T64_PG_BLKS +
		    page - l->e[l->count - 2].page, TAGS_GROW, true, &start);
		err = min(n, 0);
		if (err)
			goto abort;
		blk = start * T64_PG_BLKS;
		err = blkdev_issue_zeroout(vol->bdev, blk,
		    (sector_t)n * T64_PG_BLKS, GFP_NOFS, 0);
		if (!err)
			err = t64_sbm_change(sb, vol, start, n, true);
		if (!err)
			err = t64_txn_insert(sb, false, &set->tagdir_at, page,
			    n, blk);
		if (!err)
			err = t64_list_with(&set->tagdir.map, page, n, 1, blk,
			    &new);
		if (err)
			goto abort;
	}
	h = t64_txn_tag_blk(sb, set, page, blk);
	err = PTR_ERR_OR_ZERO(h);
	if (!err && n)
		err = t64_add_rsvd(sb, blk, n, T64_NO_CELL);
	if (err)
		goto abort;
	t64_init_tags(h, page);
	anchor[0] = anchor[1] = cpu_to_le32(page + 1);
	down_write(&T64_SB(sb)->tags_sem);
	if (n)
		t64_map_swap(&set->tagdir.map, &new, n);
	set->tag_pages++;
	up_write(&T64_SB(sb)->tags_sem);
	kvfree(new.e);
	return t64_txn_commit_alone(sb);

abort:
	kvfree(new.e);
	t64_txn_abort_alone(sb);
	if (n > 0)
		t64_give(vol, start, n);
	return err;
}

/* ------------------------------------------------------------------ */
/* Quota                                                              */
/* ------------------------------------------------------------------ */

#define QUOTA_POS(id, field)						\
	((u64)(id) * sizeof(advfs_t64_dqblk_t) +			\
	 offsetof(advfs_t64_dqblk_t, field))

static u32 t64_owner(const struct inode *inode, u32 type)
{
	return type ? i_gid_read(inode) : i_uid_read(inode);
}

static void *t64_txn_file_blk(struct inode *inode, u32 page, struct t64_vol *vol,
    u32 blk)
{
	const struct t64_inode *ti = T64_I(inode);
	const advfs_tag_t set_tag = {
		.num = ADVFS_W32(ti->set->tag),
		.seq = ADVFS_W32(ti->set->tag_seq),
	};
	const advfs_tag_t tag = {
		.num = ADVFS_W32((u32)inode->i_ino),
		.seq = ADVFS_W32(inode->i_generation),
	};

	return t64_txn_page(inode->i_sb, vol, blk, &set_tag, &tag, page);
}

/* A page of a file whose changes are logged. NULL: it is not there. */
void *t64_txn_file_page(struct inode *inode, u32 page)
{
	u32 vd, blk, count;

	if (!t64_lookup_block(T64_I(inode), page, &vd, &blk, &count))
		return NULL;
	return t64_txn_file_blk(inode, page, t64_vol(inode->i_sb, vd), blk);
}

/* The part of the entry of a user or a group at @pos, for the current
 * transaction. NULL: the file has nothing there. */
static void *t64_txn_quota(struct inode *quota, u64 pos)
{
	void *p = t64_txn_file_page(quota, pos / ADVFS_PGSZ);

	return IS_ERR_OR_NULL(p) ? p : p + pos % ADVFS_PGSZ;
}

/* A user or a group uses more, or less, in the current transaction. Changes up
 * to two pages. An entry can cross a page, but none of its fields does. */
static int t64_txn_use(struct inode *quota, u32 id, s64 blks, int files)
{
	if (blks) {
		uint64_t *p = t64_txn_quota(quota, QUOTA_POS(id, curblocks));
		u64 now;

		if (IS_ERR(p))
			return PTR_ERR(p);
		if (!p)
			return blks > 0 ? -EUCLEAN : 0;
		now = ADVFS_R64(*p);
		/* The numbers can have been wrong before */
		*p = ADVFS_W64(blks < 0 && now < -blks ? 0 : now + blks);
	}
	if (files) {
		uint32_t *p = t64_txn_quota(quota, QUOTA_POS(id, curinodes));
		u32 now;

		if (IS_ERR(p))
			return PTR_ERR(p);
		if (!p)
			return files > 0 ? -EUCLEAN : 0;
		now = ADVFS_R32(*p);
		*p = ADVFS_W32(files < 0 && now < -files ? 0 : now + files);
	}
	return 0;
}

/* The same for the owners of a file. The quota files do not count. */
int t64_txn_count(struct inode *inode, s64 blks, int files)
{
	const struct t64_inode *ti = T64_I(inode);
	u32 i;
	int err = 0;

	for (i = 0; i < T64_QUOTAS && !err && !t64_is_quota(ti); i++) {
		if (ti->set->quota[i])
			err = t64_txn_use(ti->set->quota[i],
			    t64_owner(inode, i), blks, files);
	}
	return err;
}

static int t64_fill_locked(struct inode *inode, u32 page, u32 want,
    loff_t from);

/* The quota file gets blocks for this entry, if it has none. Not in a
 * transaction. */
static int t64_quota_room(struct inode *quota, u32 id)
{
	u32 page = QUOTA_POS(id, curblocks) / ADVFS_PGSZ;
	u32 last = QUOTA_POS(id, curinodes) / ADVFS_PGSZ;
	int err = 0;

	if (!quota)
		return 0;
	mutex_lock_nested(&T64_I(quota)->map_lock, SINGLE_DEPTH_NESTING);
	for (; page <= last && !err; page++)
		err = t64_fill_locked(quota, page, 1, 0);
	mutex_unlock(&T64_I(quota)->map_lock);
	return err;
}

/* The same for the owners of a file */
int t64_owner_room(struct inode *inode)
{
	const struct t64_inode *ti = T64_I(inode);
	u32 i;
	int err = 0;

	for (i = 0; i < T64_QUOTAS && !err && !t64_is_quota(ti); i++)
		err = t64_quota_room(ti->set->quota[i], t64_owner(inode, i));
	return err;
}

/* What the owner of a file uses goes to another one. Called with the inode
 * lock. */
int t64_chown(struct inode *inode, kuid_t uid, kgid_t gid)
{
	struct t64_inode *ti = T64_I(inode);
	const struct t64_mcell_at at = { .vd = ti->vd, .mcid = ti->mcid };
	struct super_block *sb = inode->i_sb;
	const u32 new[T64_QUOTAS] = {
		from_kuid(sb->s_user_ns, uid), from_kgid(sb->s_user_ns, gid) };
	unsigned int nofs;
	struct t64_stat *st;
	u32 i;
	int err = 0;

	if (!T64_SB(sb)->jnl)
		return -EROFS;
	mutex_lock(&ti->map_lock);
	nofs = memalloc_nofs_save();
	for (i = 0; i < T64_QUOTAS && !err; i++) {
		if (new[i] != t64_owner(inode, i) && !t64_is_quota(ti))
			err = t64_quota_room(ti->set->quota[i], new[i]);
	}
	if (!err)
		err = t64_txn_begin(sb, 1 + 4 * T64_QUOTAS);
	if (err)
		goto out;
	for (i = 0; i < T64_QUOTAS && !err; i++) {
		struct inode *quota = ti->set->quota[i];
		s64 blks = ti->file.map.pages * QUOTA_BLKS + ti->frag_kb * 2;

		if (new[i] == t64_owner(inode, i) || t64_is_quota(ti) || !quota)
			continue;
		err = t64_txn_use(quota, t64_owner(inode, i), -blks, -1);
		if (!err)
			err = t64_txn_use(quota, new[i], blks, 1);
	}
	st = err ? ERR_PTR(err) : t64_txn_rec(sb, false, at, T64_BMTR_FS_STAT,
	    sizeof(*st));
	if (IS_ERR(st)) {
		err = PTR_ERR(st);
		t64_txn_abort(sb);
		goto out;
	}
	st->uid = cpu_to_le32(new[0]);
	st->gid = cpu_to_le32(new[1]);
	inode->i_uid = uid;
	inode->i_gid = gid;
	t64_txn_commit(sb);
out:
	memalloc_nofs_restore(nofs);
	mutex_unlock(&ti->map_lock);
	return err;
}

/* Read a quota file. Its pages can be in the log, so they are not in the page
 * cache. */
static ssize_t t64_quota_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct super_block *sb = inode->i_sb;
	ssize_t done = 0;
	void *buf;
	int err = 0;

	buf = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	if (t64_is_shutdown(sb))
		err = -EIO;
	while (!err && iov_iter_count(to) && iocb->ki_pos < i_size_read(inode)) {
		u32 page = iocb->ki_pos >> ADVFS_PGSHIFT, vd, blk, count;
		size_t off = iocb->ki_pos & (ADVFS_PGSZ - 1), n;

		n = min3(ADVFS_PGSZ - off, iov_iter_count(to),
		    (size_t)min_t(loff_t, i_size_read(inode) - iocb->ki_pos,
		    ADVFS_PGSZ));
		if (fatal_signal_pending(current)) {
			err = -EINTR;
			break;
		}
		if (t64_lookup_block(T64_I(inode), page, &vd, &blk, &count))
			err = t64_page_read(t64_vol(sb, vd), blk, off, buf, n);
		else
			memset(buf, 0, n);
		if (err)
			break;
		n = copy_to_iter(buf, n, to);
		if (!n) {
			err = -EFAULT;
			break;
		}
		iocb->ki_pos += n;
		done += n;
		cond_resched();
	}
	kfree(buf);
	file_accessed(iocb->ki_filp);
	return done ? done : err;
}

const struct file_operations t64_quota_fops = {
	.llseek		= t64_llseek,
	.read_iter	= t64_quota_read_iter,
	.write_iter	= t64_write_iter,		/* says no */
	.splice_read	= copy_splice_read,
	.fsync		= t64_fsync,
	.setlease	= generic_setlease,
};

/* @limit: the whole fileset has a limit */
static int t64_quota_status(struct super_block *sb, const struct t64_set *set,
    u32 *status, bool *limit)
{
	const struct t64_file *dir = &T64_SB(sb)->set_dir;
	u32 seq = set->tag_seq, pages, vd, mcid;
	const advfs_t64_quota_attr_t *qa;
	const struct t64_bfs_attr *ba;
	struct t64_mcell *mc;
	int err;

	*limit = false;
	err = t64_tag_pages(sb, dir, &pages);
	if (!err)
		err = t64_tag_lookup(sb, dir, pages, set->tag, &seq, &vd,
		    &mcid);
	if (err)
		return err;
	mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	if (!mc)
		return -ENOMEM;
	qa = t64_find_in_chain(sb, false, vd, mcid, T64_BSR_BFS_QUOTA,
	    sizeof(*qa), NULL, mc);
	if (!IS_ERR(qa)) {
		*status = ADVFS_R32(qa->quotaStatus);
		*limit = memchr_inv(qa, 0,
		    offsetof(advfs_t64_quota_attr_t, blkTLimit));
	} else if (PTR_ERR(qa) == -ENODATA) {
		ba = t64_find_in_chain(sb, false, vd, mcid, T64_BSR_BFS_ATTR,
		    sizeof(*ba), NULL, mc);
		if (IS_ERR(ba))
			err = PTR_ERR(ba);
		else
			*status = le32_to_cpu(ba->quota_status);
	} else {
		err = PTR_ERR(qa);
	}
	kfree(mc);
	return err;
}

/* Can the module keep the usage in this file? No other file may have its
 * blocks after that. */
static int t64_check_quota(struct super_block *sb, struct inode *q)
{
	const struct t64_inode *ti = T64_I(q);
	const struct t64_list *l = ti->file.map.stripe;

	/* On a remount it can have been in memory, without a look at its blocks */
	if (!S_ISREG(q->i_mode) || !ti->logged ||
	    !t64_all_used(t64_vol(sb, 1), &ti->file.map) ||
	    ti->frag_kb || ti->file.map.stripes != 1 || ti->file.map.striped)
		return -EUCLEAN;
	/* It gets the size and the blocks together */
	if ((u64)l->e[l->count - 1].page * ADVFS_PGSZ > i_size_read(q))
		return -EUCLEAN;
	return t64_reserve_map(sb, &ti->file.map);
}

/* Does a user or a group have a limit in this file? */
static int t64_has_limit(struct super_block *sb, struct inode *q, bool *limit)
{
	const u64 pages = DIV_ROUND_UP_ULL(i_size_read(q), ADVFS_PGSZ);
	const u32 words = sizeof(advfs_t64_dqblk_t) / sizeof(__le32);
	u32 vd, blk, count, i;
	u64 page = 0;
	__le32 *buf;
	int err = 0;

	buf = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	for (; page < pages && !*limit && !err; page += count) {
		if (!t64_lookup_block(T64_I(q), page, &vd, &blk, &count))
			continue;
		count = 1;
		err = t64_page_read(t64_vol(sb, vd), blk, 0, buf, ADVFS_PGSZ);
		/* An entry can cross a page, so the fields are counted from
		 * the start of the file */
		for (i = 0; i < ADVFS_PGSZ / sizeof(*buf) && !err; i++) {
			u32 off = ((u32)page % words * (ADVFS_PGSZ / sizeof(*buf)) +
			    i) % words * sizeof(*buf);

			if (buf[i] &&
			    (off < offsetof(advfs_t64_dqblk_t, curblocks) ||
			     off == offsetof(advfs_t64_dqblk_t, ihardlimit) ||
			     off == offsetof(advfs_t64_dqblk_t, isoftlimit)))
				*limit = true;
		}
		if (fatal_signal_pending(current))
			err = -EINTR;
		cond_resched();
	}
	kfree(buf);
	return err;
}

/* Open the quota files of all filesets, as the log can be written now */
int t64_start_quota(struct super_block *sb)
{
	static const u32 kept[T64_QUOTAS] = { ADVFS_T64_QSTS_USR_MT,
	    ADVFS_T64_QSTS_GRP_MT };
	struct t64_sb *ts = T64_SB(sb);
	u32 i, k, status;

	for (i = 0; i < ts->set_count; i++) {
		struct t64_set *set = &ts->sets[i];
		bool limit;
		int err = t64_quota_status(sb, set, &status, &limit);

		for (k = 0; k < T64_QUOTAS && !err; k++) {
			struct inode *q;

			if (!(status & kept[k]))
				continue;
			if (!(status & ADVFS_T64_QSTS_LARGE)) {
				err = -EOPNOTSUPP;
				break;
			}
			q = t64_iget(sb, set, set->quota_tag[k],
			    set->quota_seq[k]);
			if (IS_ERR(q)) {
				err = PTR_ERR(q);
				break;
			}
			set->quota[k] = q;
			err = t64_check_quota(sb, q);
			if (err)
				break;
			/* Only for a warning, so the mount goes on */
			err = t64_has_limit(sb, q, &limit);
			if (err && err != -EINTR) {
				advfs_warn(sb, "cannot look for quota limits of %s: %d\n",
				    set->name, err);
				err = 0;
			}
		}
		if (err) {
			advfs_err(sb, "the quota files of %s cannot be used: %d\n",
			    set->name, err);
			return err;
		}
		if (limit)
			advfs_warn(sb, "fileset %s has quota limits. They are NOT enforced, only the usage is kept.\n",
			    set->name);
	}
	return 0;
}

void t64_stop_quota(struct super_block *sb)
{
	struct t64_sb *ts = T64_SB(sb);
	u32 i, k;

	for (i = 0; i < ts->set_count; i++) {
		for (k = 0; k < T64_QUOTAS; k++) {
			iput(ts->sets[i].quota[k]);
			ts->sets[i].quota[k] = NULL;
		}
	}
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

/* Take blocks for a file, also those that were freed a moment ago */
int t64_take_file(struct super_block *sb, struct t64_vol *vol, u32 goal,
    u32 want, u32 *start)
{
	int n = t64_take(sb, vol, goal, want, false, start), err;

	if (n != -ENOSPC)
		return n;
	err = t64_jnl_sync(sb);
	return err ? err : t64_take(sb, vol, goal, want, false, start);
}

/* The blocks are in memory, and their contents on the volume. Add them to the
 * file in one transaction. */
static int t64_add_blocks(struct inode *inode, u32 page, u32 count, u32 start)
{
	struct t64_inode *ti = T64_I(inode);
	const struct t64_mcell_at at = { .vd = ti->vd, .mcid = ti->mcid };
	struct super_block *sb = inode->i_sb;
	loff_t size = i_size_read(inode);
	struct t64_vol *vol = t64_vol(sb, 1);
	struct t64_list new = {};
	/* The frag of the file is in them now */
	bool frag = ti->frag_kb && page == ti->frag_page;
	/* These get the size together with the blocks */
	bool whole = t64_is_quota(ti) || S_ISDIR(inode->i_mode);
	int err;

	err = t64_list_with(&ti->file.map, page, count, 1, start * T64_PG_BLKS,
	    &new);
	if (err)
		return err;
	err = t64_txn_begin_cells(sb, FILL_CHANGES +
	    (frag ? T64_FRAG_CHANGES : 0), 1);
	if (err)
		goto out;
	err = t64_sbm_change(sb, vol, start, count, true);
	if (!err)
		err = t64_txn_insert(sb, false, &at, page, count,
		    start * T64_PG_BLKS);
	if (!err)
		err = t64_txn_count(inode, (s64)count * QUOTA_BLKS, 0);
	if (!err && S_ISDIR(inode->i_mode)) {
		void *p = t64_txn_file_blk(inode, page, vol,
		    start * T64_PG_BLKS);

		if (IS_ERR(p))
			err = PTR_ERR(p);
		else
			t64_init_dir_page(p);
	}
	if (!err && whole) {
		struct t64_stat *st = t64_txn_stat(inode);

		size = max(size, (loff_t)(page + count) * ADVFS_PGSZ);
		if (IS_ERR(st))
			err = PTR_ERR(st);
		else
			put_unaligned_le64(size, &st->size);
	}
	if (!err && frag)
		err = t64_txn_free_frag(inode);
	if (!err && t64_is_quota(ti))
		err = t64_add_rsvd(sb, start * T64_PG_BLKS, count, T64_NO_CELL);
	if (err) {
		t64_txn_abort(sb);
		goto out;
	}
	down_write(&ti->map_sem);
	t64_map_swap(&ti->file.map, &new, count);
	up_write(&ti->map_sem);
	inode_add_bytes(inode, (loff_t)count * ADVFS_PGSZ);
	if (frag)
		t64_frag_gone(inode);
	if (whole) {
		ti->uw.safe_size = size;
		ti->stored_size = size;
		i_size_write(inode, size);
	}
	t64_txn_commit(sb);
out:
	kvfree(new.e);
	return err;
}

static int t64_fill_locked(struct inode *inode, u32 page, u32 want, loff_t from)
{
	const loff_t pos = (loff_t)page * ADVFS_PGSZ;
	struct t64_inode *ti = T64_I(inode);
	struct super_block *sb = inode->i_sb;
	struct t64_vol *vol = t64_vol(sb, 1);
	u32 vd, blk, count, start, goal;
	unsigned int nofs;
	loff_t seen;
	int n, err;

	lockdep_assert_held(&ti->map_lock);
	if (!T64_SB(sb)->jnl)
		return -EROFS;
	/* Somebody else can have been here */
	if (t64_lookup_block(ti, page, &vd, &blk, &count))
		return 0;
	if (ti->file.map.striped)
		return -EOPNOTSUPP;
	if (ti->frag_kb && page != ti->frag_page) {
		if (page > ti->frag_page)
			return -EUCLEAN;
		count = min(count, ti->frag_page - page);
	}
	want = min3(want, count, MAX_FILL);
	goal = READ_ONCE(vol->cursor);
	if (page && t64_lookup_block(ti, page - 1, &vd, &blk, &count))
		goal = blk / T64_PG_BLKS + 1;

	nofs = memalloc_nofs_save();
	err = t64_owner_room(inode);
	if (err)
		goto out;
	n = t64_take_file(sb, vol, goal, want, &start);
	if (n < 0) {
		err = n;
		goto out;
	}
	/* What is before the end of the file, or will be with a write at @from.
	 * The volume can still have a larger size, if the file got shorter by a
	 * hole. All of a quota file or a directory. */
	seen = max3(i_size_read(inode), from, ti->stored_size);
	if (t64_is_quota(ti) || S_ISDIR(inode->i_mode))
		seen = LLONG_MAX;
	if (ti->frag_kb && page == ti->frag_page)
		err = t64_copy_frag(inode, vol, start * T64_PG_BLKS);
	else if (seen > pos)
		err = blkdev_issue_zeroout(vol->bdev,
		    (sector_t)start * T64_PG_BLKS, min_t(u64, n,
		    DIV_ROUND_UP_ULL(seen - pos, ADVFS_PGSZ)) * T64_PG_BLKS,
		    GFP_NOFS, 0);
	if (!err)
		err = t64_add_blocks(inode, page, n, start);
	if (err)
		t64_give(vol, start, n);
out:
	memalloc_nofs_restore(nofs);
	return err;
}

/*
 * Blocks for a hole, or behind the last ones, for a write at @from in @page. At
 * least one page gets them, and at most @want.
 */
int t64_fill(struct inode *inode, u32 page, u32 want, loff_t from)
{
	struct t64_inode *ti = T64_I(inode);
	int err;

	mutex_lock(&ti->map_lock);
	err = t64_fill_locked(inode, page, want, from);
	mutex_unlock(&ti->map_lock);
	return err;
}

/* Where the records with the extents of a file are, in their order */
static struct t64_mcell_at *t64_xrec_all(struct super_block *sb,
    const struct t64_mcell_at *first, u32 *count)
{
	struct t64_mcell_at at = *first, next, *all = NULL, *more;
	struct t64_xrec *r;
	u32 n = 0, room = 0;
	int err;

	r = kmalloc(sizeof(*r), GFP_KERNEL);
	if (!r)
		return ERR_PTR(-ENOMEM);
	do {
		err = t64_xrec_read(sb, false, &at, !n, r, &next);
		if (!err && n == T64_MAX_CHAIN)
			err = -EUCLEAN;
		if (err)
			break;
		if (n == room) {
			room = room * 2 + 8;
			more = kvrealloc(all, array_size(room, sizeof(*all)),
			    GFP_KERNEL);
			if (!more) {
				err = -ENOMEM;
				break;
			}
			all = more;
		}
		all[n++] = r->at;
		at = next;
		cond_resched();
	} while (next.vd);
	kfree(r);
	if (err) {
		kvfree(all);
		return ERR_PTR(err);
	}
	*count = n;
	return all;
}

/*
 * Free pages of a record from its end on, but none before @first. There is a
 * limit for the pages of the bitmap. *from is where it has stopped.
 */
static int t64_txn_cut_extents(struct super_block *sb, const struct t64_xrec *r,
    u32 first, u32 *from, u32 *freed)
{
	struct t64_vol *vol = t64_vol(sb, 1);
	u32 left = CUT_BITMAPS, k;

	*freed = 0;
	*from = max(first, t64_xrec_end(r));
	for (k = r->n - 1; k-- && *from > first;) {
		u32 page = max(first, r->x[k].page), end = r->x[k + 1].page;
		u32 start, last, count;
		int err;

		if (end <= page)
			return -EUCLEAN;
		if (!t64_has_blk(r->x[k].blk)) {
			*from = page;
			continue;
		}
		if (!left)
			break;
		start = r->x[k].blk / T64_PG_BLKS + page - r->x[k].page;
		last = start + end - page - 1;
		if (last / SBM_BITS - start / SBM_BITS >= left) {
			u32 at = (last / SBM_BITS - left + 1) * SBM_BITS;

			page += at - start;
			start = at;
		}
		left -= last / SBM_BITS - start / SBM_BITS + 1;
		count = end - page;
		err = t64_txn_free(sb, vol, start, count);
		if (err)
			return err;
		*freed += count;
		*from = page;
		if (page > max(first, r->x[k].page))
			break;
	}
	return 0;
}

/* Take a record out of the chain, but not the first one. @next: the one after
 * it, without a vd if there is none. */
static int t64_txn_drop_record(struct super_block *sb,
    const struct t64_mcell_at *all, u32 i, const struct t64_mcell_at *next)
{
	int err;

	err = t64_xrec_link(sb, false, i == 1, &all[i - 1], next);
	if (!err)
		err = t64_free_mcell(sb, &all[i]);
	if (!err)
		err = t64_xrec_count(sb, false, all[0], -1);
	return err;
}

/* The record ends at @from now, or, if nothing is left of it, it is gone */
static int t64_txn_cut_record(struct super_block *sb, struct t64_xrec *r,
    const struct t64_mcell_at *all, u32 i, u32 from, bool *gone)
{
	const struct t64_mcell_at none = {};

	while (r->n > 1 && r->x[r->n - 2].page >= from)
		r->n--;
	if (r->x[r->n - 1].page > from)
		r->x[r->n - 1].page = from;
	/* No hole at the end */
	while (r->n > 1 && !t64_has_blk(r->x[r->n - 2].blk))
		r->n--;
	r->x[r->n - 1].blk = T64_XTNT_TERM;
	*gone = i && r->n == 1;
	return *gone ? t64_txn_drop_record(sb, all, i, &none) :
	    t64_xrec_write(sb, false, r);
}

/* The map in memory ends at @from too. It can keep a hole at its end. */
static void t64_list_cut(struct t64_inode *ti, u32 from, u32 freed)
{
	struct t64_list *l = ti->file.map.stripe;

	down_write(&ti->map_sem);
	while (l->count > 1 && l->e[l->count - 2].page >= from)
		l->count--;
	if (l->e[l->count - 1].page > from)
		l->e[l->count - 1].page = from;
	l->e[l->count - 1].blk = T64_XTNT_TERM;
	ti->file.map.pages -= freed;
	WRITE_ONCE(ti->cuts, ti->cuts + 1);
	up_write(&ti->map_sem);
}

/* One transaction of t64_cut(). *i is the last record. */
static int t64_cut_some(struct inode *inode, const struct t64_mcell_at *all,
    u32 *i, u32 first, bool *done)
{
	struct t64_inode *ti = T64_I(inode);
	const struct t64_mcell_at at = { .vd = ti->vd, .mcid = ti->mcid };
	struct super_block *sb = inode->i_sb;
	struct t64_mcell_at next;
	struct t64_stat *st;
	struct t64_xrec *r;
	u32 from, freed;
	loff_t size = 0;
	bool gone = false;
	int err;

	r = kmalloc(sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	err = t64_txn_begin(sb, CUT_CHANGES);
	if (err)
		goto out;
	err = t64_xrec_read(sb, false, &all[*i], !*i, r, &next);
	/* A hole at the end goes too */
	if (!err && t64_xrec_end(r) <= first &&
	    (r->n == 1 || t64_has_blk(r->x[r->n - 2].blk))) {
		*done = true;
		t64_txn_abort(sb);
		goto out;
	}
	if (!err)
		err = t64_txn_cut_extents(sb, r, first, &from, &freed);
	if (!err)
		err = t64_txn_cut_record(sb, r, all, *i, from, &gone);
	if (!err)
		err = t64_txn_count(inode, -(s64)freed * QUOTA_BLKS, 0);
	if (!err) {
		/* Before the first blocks are gone */
		st = t64_txn_rec(sb, false, at, T64_BMTR_FS_STAT, sizeof(*st));
		size = t64_disk_size(inode);
		if (IS_ERR(st))
			err = PTR_ERR(st);
		else
			put_unaligned_le64(size, &st->size);
	}
	if (err) {
		t64_txn_abort(sb);
		goto out;
	}
	ti->stored_size = size;
	t64_list_cut(ti, from, freed);
	inode_sub_bytes(inode, (loff_t)freed * ADVFS_PGSZ);
	t64_txn_commit(sb);
	/* The record before it can end with a hole */
	*done = from <= first && !gone;
	if (gone)
		--*i;
out:
	kfree(r);
	return err;
}

/* Free the blocks from page @first on. With map_lock. */
static int t64_cut_pages(struct inode *inode, u32 first)
{
	struct t64_inode *ti = T64_I(inode);
	const struct t64_mcell_at at = { .vd = ti->vd, .mcid = ti->mcid };
	const struct t64_list *l = ti->file.map.stripe;
	struct t64_mcell_at *all;
	bool done = false;
	int err = 0;
	u32 i;

	if (!ti->file.map.stripes || l->count < 2 ||
	    l->e[l->count - 1].page <= first)
		return 0;
	all = t64_xrec_all(inode->i_sb, &at, &i);
	if (IS_ERR(all))
		return PTR_ERR(all);
	i--;
	while (!done && !err) {
		err = t64_cut_some(inode, all, &i, first, &done);
		cond_resched();
	}
	kvfree(all);
	return err;
}

/*
 * The file is not longer than @size any more: free the blocks behind that. It
 * takes several transactions if there are many. A crash between them leaves
 * blocks behind the end, as Tru64 has them too.
 *
 * Called with the inode lock and the invalidate lock. The page cache has nothing
 * behind the new end, which is in i_size already.
 */
int t64_cut(struct inode *inode, loff_t size)
{
	const u32 first = DIV_ROUND_UP_ULL(size, ADVFS_PGSZ);
	struct t64_inode *ti = T64_I(inode);
	unsigned int nofs;
	int err = 0;

	mutex_lock(&ti->map_lock);
	nofs = memalloc_nofs_save();
	advfs_uw_cut(inode, &ti->uw, size);
	ti->size_cuts++;
	if (ti->frag_kb && first <= ti->frag_page)
		err = t64_drop_frag(inode);
	if (!err)
		err = t64_cut_pages(inode, first);
	memalloc_nofs_restore(nofs);
	mutex_unlock(&ti->map_lock);
	return err;
}

/* The pages of a record from @page to @last without blocks. *to: where it has
 * to stop, as one transaction can only change so many pages of the bitmap. */
static int t64_xrec_punch(const struct t64_xrec *r, u32 page, u32 last,
    struct t64_xrec *new, u32 *to)
{
	u32 left = CUT_BITMAPS, end = page, k, n = 0;

	last = min(last, t64_xrec_end(r));
	for (k = 0; k + 1 < r->n && end < last; k++) {
		u32 to_page = min(last, r->x[k + 1].page), bit, bits;

		if (r->x[k + 1].page <= r->x[k].page)
			return -EUCLEAN;
		if (to_page <= end)
			continue;
		if (t64_has_blk(r->x[k].blk)) {
			if (!left)
				break;
			bit = r->x[k].blk / T64_PG_BLKS + end - r->x[k].page;
			bits = min(to_page - end,
			    left * SBM_BITS - bit % SBM_BITS);
			left -= DIV_ROUND_UP(bit % SBM_BITS + bits, SBM_BITS);
			if (bits < to_page - end) {
				end += bits;
				break;
			}
		}
		end = to_page;
	}
	*to = end;

	new->at = r->at;
	new->first = r->first;
	for (k = 0; r->x[k].page < page; k++)
		new->x[n++] = r->x[k];
	new->x[n].page = page;
	new->x[n++].blk = T64_XTNT_TERM;
	while (k + 1 < r->n && r->x[k + 1].page <= end)
		k++;
	if (k && r->x[k].page > end)
		k--;
	for (; k < r->n; k++, n++) {
		new->x[n] = r->x[k];
		if (r->x[k].page < end) {
			new->x[n].page = end;
			if (t64_has_blk(r->x[k].blk))
				new->x[n].blk += (end - r->x[k].page) *
				    T64_PG_BLKS;
		}
	}
	new->n = n;
	t64_xrec_merge(new);
	return 0;
}

/*
 * A hole at the end of a record belongs to the next one. Tru64 has no record
 * that ends with a hole. @after is the next record, or has no entries if it
 * stays as it is.
 */
static int t64_xrec_pass_hole(struct super_block *sb, struct t64_xrec *r,
    const struct t64_mcell_at *next, struct t64_xrec *after,
    struct t64_mcell_at *behind)
{
	int err;

	after->n = 0;
	if (!next->vd || r->n < 2 || t64_has_blk(r->x[r->n - 2].blk))
		return 0;
	err = t64_xrec_read(sb, false, next, false, after, behind);
	if (err)
		return err;
	if (after->n < 2 || after->x[0].page != t64_xrec_end(r))
		return -EUCLEAN;
	r->n--;
	if (t64_has_blk(after->x[0].blk)) {
		memmove(&after->x[1], &after->x[0],
		    after->n * sizeof(after->x[0]));
		after->n++;
	}
	after->x[0].page = t64_xrec_end(r);
	after->x[0].blk = T64_XTNT_TERM;
	return 0;
}

/* One transaction of t64_punch(), for the record @i of the @n in @all. It leaves
 * that list if nothing is left of it. *page moves on, also over the end of the
 * record. *split: there are more records. */
static int t64_punch_some(struct inode *inode, struct t64_mcell_at *all,
    u32 i, u32 *n, u32 *page, u32 last, bool *split)
{
	struct t64_inode *ti = T64_I(inode);
	const struct t64_mcell_at file = { .vd = ti->vd, .mcid = ti->mcid };
	struct super_block *sb = inode->i_sb;
	struct t64_xrec *r, *new, *after;
	struct t64_mcell_at next, behind;
	struct t64_list list = {};
	u32 to, k, cells, freed = 0;
	int err = -ENOMEM;
	bool gone;

	r = kmalloc_array(3, sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	new = r + 1;
	after = r + 2;
	err = t64_xrec_read(sb, false, &all[i], !i, r, &next);
	if (err || t64_xrec_end(r) <= *page)
		goto out;
	err = -EUCLEAN;
	if (r->x[0].page > *page)
		goto out;
	err = t64_xrec_punch(r, *page, last, new, &to);
	if (!err)
		err = t64_xrec_pass_hole(sb, new, &next, after, &behind);
	if (!err)
		err = t64_list_without(&ti->file.map, *page, to, &list);
	if (err)
		goto out;
	/* Only the first record can be without blocks */
	gone = i && new->n == 1;
	cells = (new->n > t64_xrec_room(new)) +
	    (after->n && after->n > t64_xrec_room(after));
	*split = cells;
	/* New mcells only if it takes them: the volume can be full */
	err = t64_txn_begin_cells(sb, FILL_CHANGES + CUT_BITMAPS, cells);
	if (err)
		goto out;
	for (k = 0; k + 1 < r->n && !err; k++) {
		u32 from = max(*page, r->x[k].page);
		u32 end = min(to, r->x[k + 1].page);

		if (from >= end || !t64_has_blk(r->x[k].blk))
			continue;
		err = t64_txn_free(sb, t64_vol(sb, 1), r->x[k].blk /
		    T64_PG_BLKS + from - r->x[k].page, end - from);
		freed += end - from;
	}
	if (!err && after->n)
		err = t64_txn_put_record(sb, false, &file, after, &behind);
	if (!err)
		err = gone ? t64_txn_drop_record(sb, all, i, &next) :
		    t64_txn_put_record(sb, false, &file, new, &next);
	if (!err)
		err = t64_txn_count(inode, -(s64)freed * QUOTA_BLKS, 0);
	if (err) {
		t64_txn_abort(sb);
		goto out;
	}
	down_write(&ti->map_sem);
	t64_map_swap(&ti->file.map, &list, 0);
	ti->file.map.pages -= freed;
	WRITE_ONCE(ti->cuts, ti->cuts + 1);
	up_write(&ti->map_sem);
	inode_sub_bytes(inode, (loff_t)freed * ADVFS_PGSZ);
	t64_txn_commit(sb);
	*page = to;
	if (gone) {
		--*n;
		memmove(&all[i], &all[i + 1], (*n - i) * sizeof(*all));
	}
out:
	kvfree(list.e);
	kfree(r);
	return err;
}

/* The page after the last one that has blocks */
u32 t64_blocks_end(struct t64_inode *ti)
{
	const struct t64_list *l;
	u32 i, end;

	down_read(&ti->map_sem);
	l = ti->file.map.stripe;
	for (i = ti->file.map.stripes ? l->count - 1 : 0; i; i--) {
		if (t64_has_blk(l->e[i - 1].blk))
			break;
	}
	end = i ? l->e[i].page : 0;
	up_read(&ti->map_sem);
	return end;
}

/*
 * Free the blocks of the pages from @page to @last, which is not one of them. A
 * crash can leave a part of them.
 *
 * Called with the inode lock and the invalidate lock. The page cache has nothing
 * of these pages.
 */
int t64_punch(struct inode *inode, u32 page, u32 last)
{
	struct t64_inode *ti = T64_I(inode);
	const struct t64_mcell_at at = { .vd = ti->vd, .mcid = ti->mcid };
	struct t64_mcell_at *all = NULL;
	unsigned int nofs;
	bool split = true;
	u32 i = 0, n = 0, end;
	int err = 0;

	mutex_lock(&ti->map_lock);
	nofs = memalloc_nofs_save();
	end = t64_blocks_end(ti);
	if (page >= end)
		goto out;
	if (last >= end) {
		/* No record ends with a hole */
		err = t64_cut_pages(inode, page);
		goto out;
	}
	while (page < last && !err) {
		const u32 old = page;

		if (split) {
			kvfree(all);
			all = t64_xrec_all(inode->i_sb, &at, &n);
			if (IS_ERR(all)) {
				err = PTR_ERR(all);
				all = NULL;
				break;
			}
			split = false;
			i = 0;
		}
		err = -EUCLEAN;
		if (i == n)
			break;
		err = t64_punch_some(inode, all, i, &n, &page, last, &split);
		if (page == old)
			i++;
		cond_resched();
	}
	kvfree(all);
out:
	memalloc_nofs_restore(nofs);
	mutex_unlock(&ti->map_lock);
	return err;
}
