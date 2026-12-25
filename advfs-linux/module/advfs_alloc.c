// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_alloc.c -- SBM bitmap I/O + rb-tree free-run allocator.
 *
 * Phase 2.2: DP-2.2 Option B — flat bitmap on disk, rb-tree in memory.
 * Tree rebuilt from SBM at mount. vol->sbm_lock protects both tree
 * and on-disk SBM writes.
 *
 * Phase 4.1: SBM fields moved from sbi-> into per-volume struct.
 * All allocations in Phase 4.1 still use volume 1 only.
 *
 * SBM writes use io->write (buffer_head path), NOT iomap, so holding
 * sbm_lock is safe (no writeback re-entry).
 */

#include "advfs_internal.h"

/* ------------------------------------------------------------------ */
/* Reserved block guard — blocks below this must NEVER be allocated.  */
/* Covers RBMT (32), boot area, BMT, tag dir, root dir, SBM.         */
/* Defense-in-depth: even if SBM has them marked free, reject.        */
/* ------------------------------------------------------------------ */

#define ADVFS_MIN_DATA_BLK	(MSFS_RESERVED_BLKS + 128)

/* ------------------------------------------------------------------ */
/* SBM page type (local — not in include/advfs/ per ownership rules)  */
/* ------------------------------------------------------------------ */

#define SBM_LONGS_PG	((ADVFS_PGSZ - 8U) / 4U)	/* 2046 */
#define SBM_BITS_PG	(SBM_LONGS_PG * 32U)		/* 65472 */

struct advfs_sbm_pg {
	uint32_t lgSqNm;
	uint32_t xor_val;
	uint32_t mapInt[SBM_LONGS_PG];
};

/* The page of the bitmap that has the bit of a block, and the bit in there */
static uint64_t sbm_page_of(advfs_blk_t blk, uint32_t *bit)
{
	return div_u64_rem(blk, SBM_BITS_PG, bit);
}

/* ------------------------------------------------------------------ */
/* Runs of free blocks, in one tree by size, the largest first, and   */
/* in one by address, which finds the neighbours of a new run         */
/* ------------------------------------------------------------------ */

struct advfs_free_run {
	struct rb_node	node;
	struct rb_node	addr_node;
	advfs_blk_t	start;
	uint64_t	count;
};

static bool run_larger(struct rb_node *a, const struct rb_node *b)
{
	const struct advfs_free_run *x =
	    rb_entry(a, struct advfs_free_run, node);
	const struct advfs_free_run *y =
	    rb_entry(b, struct advfs_free_run, node);

	return x->count != y->count ? x->count > y->count :
	    x->start < y->start;
}

static bool run_before(struct rb_node *a, const struct rb_node *b)
{
	return rb_entry(a, struct advfs_free_run, addr_node)->start <
	    rb_entry(b, struct advfs_free_run, addr_node)->start;
}

/* Callers hold sbm_lock, or nobody else has the volume yet */
static void free_run_erase(struct advfs_volume *vol, struct advfs_free_run *fr)
{
	rb_erase(&fr->node, &vol->sbm_tree);
	rb_erase(&fr->addr_node, &vol->sbm_addr_tree);
}

/* Add a run, as one with the runs that it touches */
static void free_run_insert(struct advfs_volume *vol, struct advfs_free_run *fr)
{
	struct rb_node *n;

	rb_add(&fr->addr_node, &vol->sbm_addr_tree, run_before);

	n = rb_prev(&fr->addr_node);
	if (n) {
		struct advfs_free_run *prev =
		    rb_entry(n, struct advfs_free_run, addr_node);

		WARN_ON_ONCE(prev->start + prev->count > fr->start);
		if (prev->start + prev->count == fr->start) {
			fr->start = prev->start;
			fr->count += prev->count;
			free_run_erase(vol, prev);
			kfree(prev);
		}
	}
	n = rb_next(&fr->addr_node);
	if (n) {
		struct advfs_free_run *next =
		    rb_entry(n, struct advfs_free_run, addr_node);

		WARN_ON_ONCE(fr->start + fr->count > next->start);
		if (fr->start + fr->count == next->start) {
			fr->count += next->count;
			free_run_erase(vol, next);
			kfree(next);
		}
	}
	rb_add(&fr->node, &vol->sbm_tree, run_larger);
}

static struct advfs_free_run *free_run_after(struct advfs_free_run *fr)
{
	struct rb_node *n = rb_next(&fr->addr_node);

	return n ? rb_entry(n, struct advfs_free_run, addr_node) : NULL;
}

/* The first run by address that ends behind pos */
static struct advfs_free_run *free_run_from(struct advfs_volume *vol,
    advfs_blk_t pos)
{
	struct rb_node *n = vol->sbm_addr_tree.rb_node;
	struct advfs_free_run *found = NULL;

	while (n) {
		struct advfs_free_run *fr =
		    rb_entry(n, struct advfs_free_run, addr_node);

		if (fr->start + fr->count > pos) {
			found = fr;
			n = n->rb_left;
		} else {
			n = n->rb_right;
		}
	}
	return found;
}

/* Find smallest run >= need (best-fit) */
static struct advfs_free_run *
find_best_fit(struct rb_root *root, uint32_t need)
{
	struct rb_node *n = root->rb_node;
	struct advfs_free_run *best = NULL;

	while (n) {
		struct advfs_free_run *e =
		    rb_entry(n, struct advfs_free_run, node);

		if (e->count >= need) {
			best = e;
			n = n->rb_right;	/* try smaller */
		} else {
			n = n->rb_left;		/* need larger */
		}
	}
	return best;
}

/* ------------------------------------------------------------------ */
/* SBM page I/O helpers                                               */
/* ------------------------------------------------------------------ */

static int
sbm_read_page(struct advfs_volume *vol, uint64_t pg_idx,
    struct advfs_sbm_pg *pg)
{
	uint64_t off;

	/* H4 fix (review): validate page index against SBM size */
	if (pg_idx >= vol->sbm_pg_count)
		return ADVFS_E_IO;	/* H4: SBM page out of range */

	off = (vol->sbm_blk + pg_idx) * ADVFS_PGSZ;
	return vol->io.read(vol->io.ctx, off, pg, sizeof(*pg));
}

static int
sbm_write_page(struct advfs_volume *vol, uint64_t pg_idx,
    const struct advfs_sbm_pg *pg)
{
	uint64_t off;

	if (pg_idx >= vol->sbm_pg_count)
		return ADVFS_E_IO;	/* H4: SBM page out of range */

	off = (vol->sbm_blk + pg_idx) * ADVFS_PGSZ;
	if (!vol->io.write)
		return ADVFS_E_IO;

	/*
	 * No journal here — sbm_write_page runs under sbm_lock(4).
	 * Journal calls need log_lock(3) which is higher priority.
	 * SBM journaling happens at a higher level (advfs_extent_alloc
	 * journals the SBM page before taking sbm_lock).
	 *
	 * Phase 2.5 TODO: proper SBM+extent atomic journaling.
	 * For now, SBM writes are NOT journal-protected. Crash between
	 * SBM set and extent persist = leaked block (recoverable by fsck).
	 */
	return vol->io.write(vol->io.ctx, off, pg, sizeof(*pg));
}

/* Whether all of the bits are set, or all of them clear. Same arguments as
 * sbm_modify_bits_pinned(). */
static bool
sbm_bits_are(const void *data, uint32_t bit_in_pg, uint32_t count, int set)
{
	const struct advfs_sbm_pg *pg = data;
	uint32_t cur;

	for (cur = bit_in_pg; cur < bit_in_pg + count; cur++) {
		uint32_t word = ADVFS_R32(pg->mapInt[cur / 32]);

		if (((word >> (cur % 32)) & 1) != (set ? 1 : 0))
			return false;
	}
	return true;
}

/* Modify bits in a pinned (buffer_head) SBM page — single page only.
 * data: pointer to the full 8K AdvFS page (from advfs_ftx_pin_buf).
 * bit_in_pg: starting bit offset within this SBM page.
 * count: number of bits to set/clear (must fit within the page). */
static void
sbm_modify_bits_pinned(void *data, uint32_t bit_in_pg,
    uint32_t count, int set)
{
	struct advfs_sbm_pg *pg = (struct advfs_sbm_pg *)data;
	uint32_t cur = bit_in_pg;
	uint32_t end = bit_in_pg + count;

	while (cur < end) {
		uint32_t word_idx = cur / 32;
		uint32_t bit_idx = cur % 32;
		uint32_t bits_left = 32 - bit_idx;
		uint32_t bits_this = min(bits_left, end - cur);
		uint32_t mask = (bits_this >= 32 ? ~0U :
		    ((1U << bits_this) - 1)) << bit_idx;
		uint32_t word = ADVFS_R32(pg->mapInt[word_idx]);

		if (set)
			word |= mask;
		else
			word &= ~mask;
		pg->mapInt[word_idx] = ADVFS_W32(word);
		cur += bits_this;
	}
}

/* ------------------------------------------------------------------ */
/* FTA_BS_SBM agent callbacks (Phase 3.1e stubs)                      */
/* ------------------------------------------------------------------ */

/*
 * SBM recovery helper: set or clear bits of one SBM page via io.read/io.write.
 * Used by redo/undo callbacks at mount-time recovery (FTX not available).
 * Phase 4.2: operates on the specified volume, not hardcoded vol1.
 */
static int
sbm_recovery_modify_page(struct advfs_volume *vol, advfs_blk_t start_cluster,
    uint32_t count, int set)
{
	struct advfs_sbm_pg *pg;
	uint32_t bit_in_pg;
	uint64_t pg_idx = sbm_page_of(start_cluster, &bit_in_pg);
	uint32_t cur, end;
	int rc;

	pg = kmalloc(sizeof(*pg), GFP_KERNEL);
	if (!pg)
		return -ENOMEM;

	rc = sbm_read_page(vol, pg_idx, pg);
	if (rc != ADVFS_E_OK) {
		kfree(pg);
		return -EIO;
	}

	cur = bit_in_pg;
	end = bit_in_pg + count;
	while (cur < end) {
		uint32_t word_idx = cur / 32;
		uint32_t bit_idx = cur % 32;
		uint32_t bits_left = 32 - bit_idx;
		uint32_t bits_this = min(bits_left, end - cur);
		uint32_t mask = (bits_this >= 32 ? ~0U :
		    ((1U << bits_this) - 1)) << bit_idx;
		uint32_t word = ADVFS_R32(pg->mapInt[word_idx]);

		if (set)
			word |= mask;
		else
			word &= ~mask;
		pg->mapInt[word_idx] = ADVFS_W32(word);
		cur += bits_this;
	}

	rc = sbm_write_page(vol, pg_idx, pg);
	kfree(pg);
	return rc == ADVFS_E_OK ? 0 : -EIO;
}

static int
sbm_recovery_modify_vol(struct advfs_volume *vol, advfs_blk_t start_cluster,
    uint32_t count, int set)
{
	uint32_t n;
	int err;

	if (start_cluster + count >
	    (uint64_t)vol->sbm_pg_count * SBM_BITS_PG)
		return -EUCLEAN;

	for (; count; start_cluster += n, count -= n) {
		n = advfs_sbm_chunk(start_cluster, count);
		err = sbm_recovery_modify_page(vol, start_cluster, n, set);
		if (err)
			return err;
	}
	return 0;
}

/*
 * Phase 4.2: SBM recovery callbacks route to the correct volume
 * using r->vd_index from the FTX log record.
 */
int fta_sbm_alloc_redo(struct super_block *sb, const void *rec, uint32_t len)
{
	const struct ftx_sbm_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	vol = advfs_redo_volume(sbi, r->vd_index, &err);
	if (!vol)
		return err;

	return sbm_recovery_modify_vol(vol, r->start_cluster, r->count, 1);
}

int fta_sbm_alloc_undo(struct super_block *sb, const void *rec, uint32_t len)
{
	const struct ftx_sbm_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	vol = advfs_redo_volume(sbi, r->vd_index, &err);
	if (!vol)
		return err;

	return sbm_recovery_modify_vol(vol, r->start_cluster, r->count, 0);
}

int fta_sbm_free_redo(struct super_block *sb, const void *rec, uint32_t len)
{
	const struct ftx_sbm_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	vol = advfs_redo_volume(sbi, r->vd_index, &err);
	if (!vol)
		return err;

	return sbm_recovery_modify_vol(vol, r->start_cluster, r->count, 0);
}

int fta_sbm_free_undo(struct super_block *sb, const void *rec, uint32_t len)
{
	const struct ftx_sbm_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	vol = advfs_redo_volume(sbi, r->vd_index, &err);
	if (!vol)
		return err;

	return sbm_recovery_modify_vol(vol, r->start_cluster, r->count, 1);
}

/* ------------------------------------------------------------------ */
/* Mount-time SBM scan → build rb-tree                                */
/* ------------------------------------------------------------------ */

/* The blocks from start to end - 1 are free. Those in front of the first
 * data block are never given out. */
static int sbm_scan_add(struct advfs_volume *vol, advfs_blk_t start,
    advfs_blk_t end)
{
	struct advfs_free_run *fr;

	start = max_t(advfs_blk_t, start, ADVFS_MIN_DATA_BLK);
	if (start >= end)
		return 0;
	fr = kmalloc(sizeof(*fr), GFP_KERNEL);
	if (!fr)
		return -ENOMEM;
	fr->start = start;
	fr->count = end - start;
	atomic64_add(fr->count, &vol->free_clusters);
	free_run_insert(vol, fr);
	return 0;
}

/*
 * How many blocks the volume can have. It can be formatted smaller than its
 * device. The numbers have 32 bits on disk, and the last two are holes in an
 * extent map.
 */
uint64_t advfs_vol_blks(const struct advfs_volume *vol)
{
	uint64_t blks = min_t(uint64_t, ADVFS_PERM_HOLE_START,
	    advfs_to_blks(ADVFS_SB(vol->kern_ctx.sb),
	    bdev_nr_bytes(vol->bdev)));

	return vol->vd_blk_cnt ? min_t(uint64_t, blks, vol->vd_blk_cnt) : blks;
}

int advfs_sbm_init(struct advfs_volume *vol)
{
	uint64_t total, cluster = 0, run_start = 0;
	struct advfs_sbm_pg *pg;
	bool in_run = false;
	uint32_t p, bit;
	int err = 0;

	vol->sbm_tree = RB_ROOT;
	vol->sbm_addr_tree = RB_ROOT;
	vol->total_clusters = 0;
	atomic64_set(&vol->free_clusters, 0);

	/* The bitmap has bits for more blocks than there are */
	total = min(advfs_vol_blks(vol),
	    (uint64_t)vol->sbm_pg_count * SBM_BITS_PG);

	pg = kmalloc(sizeof(*pg), GFP_KERNEL);
	if (!pg)
		return -ENOMEM;

	for (p = 0; cluster < total && !err; p++) {
		if (sbm_read_page(vol, p, pg) != ADVFS_E_OK) {
			err = -EIO;
			break;
		}
		for (bit = 0; bit < SBM_BITS_PG && cluster < total && !err;
		    bit++, cluster++) {
			uint32_t word = ADVFS_R32(pg->mapInt[bit / 32]);
			bool free = !((word >> (bit % 32)) & 1);

			if (free && !in_run)
				run_start = cluster;
			else if (!free && in_run)
				err = sbm_scan_add(vol, run_start, cluster);
			in_run = free;
		}
	}
	if (!err && in_run)
		err = sbm_scan_add(vol, run_start, total);
	kfree(pg);
	if (err) {
		advfs_sbm_destroy_vol(vol);
		return err;
	}
	vol->total_clusters = total;
	return 0;
}

void advfs_sbm_destroy_vol(struct advfs_volume *vol)
{
	struct advfs_free_run *fr, *next;

	rbtree_postorder_for_each_entry_safe(fr, next, &vol->sbm_tree, node)
		kfree(fr);
	vol->sbm_tree = RB_ROOT;
	vol->sbm_addr_tree = RB_ROOT;
}

/* ------------------------------------------------------------------ */
/* Volume selection policy (DP-4.0 §5)                                */
/* ------------------------------------------------------------------ */

/* Free pages that data leaves on volumes other than the first, for the mcells
 * of the extents that are there */
#define ADVFS_VOL_RESERVE	32

/*
 * Free pages that data and new files leave for the BMT to grow. A file gets its
 * blocks when it is written to, but the mcells for its extent map only when the
 * inode goes to disk, and by then it is too late to fail: the write has
 * succeeded. All volumes keep the pages for all of these mcells, as it is not
 * known which files have pieces where.
 */
int advfs_vol_reserve(const struct advfs_volume *vol)
{
	int base = vol->vd_index == 1 ?
	    clamp_t(uint64_t, vol->total_clusters / 1024, 4, 64) :
	    ADVFS_VOL_RESERVE;

	return base + DIV_ROUND_UP(max(atomic_read(
	    &ADVFS_SB(vol->kern_ctx.sb)->map_need), 0), ADVFS_BSPG_CELLS);
}

/* Free space for data, without waiting for locks */
static int64_t vol_data_room(const struct advfs_volume *vol)
{
	if (READ_ONCE(vol->state) != ADVFS_VDS_ACTIVE)
		return 0;
	return atomic64_read(&vol->free_clusters) -
	    advfs_vol_reserve(vol);
}

/*
 * The volume for new blocks of a file: number near, where its blocks before
 * them are, as long as it has count pages, otherwise the one with the most
 * free space. An extent map that goes back and forth takes a mcell for every
 * change of the volume. ERR_PTR(-ENOSPC) if all of them are full.
 */
struct advfs_volume *advfs_alloc_pick_volume(struct advfs_sb_info *sbi,
    uint32_t near, uint32_t count)
{
	struct advfs_volume *best = near ? advfs_extent_volume(sbi, near) :
	    NULL;
	int64_t best_free = 0;
	uint32_t i;

	if (best && vol_data_room(best) >= count)
		return best;
	best = NULL;

	for (i = 0; i < sbi->max_vd_index; i++) {
		int64_t room = vol_data_room(&sbi->vols[i]);

		if (room > best_free) {
			best_free = room;
			best = &sbi->vols[i];
		}
	}
	return best ? best : ERR_PTR(-ENOSPC);
}

/* ------------------------------------------------------------------ */
/* Per-volume allocation / free API (Phase 4.2)                       */
/* ------------------------------------------------------------------ */

/* Clusters from start on that are in the same SBM page, at most count */
uint32_t advfs_sbm_chunk(advfs_blk_t start, uint64_t count)
{
	uint32_t bit;

	sbm_page_of(start, &bit);
	return min_t(uint64_t, count, SBM_BITS_PG - bit);
}

/* Last part of a run that is on one SBM page */
uint32_t advfs_sbm_last_chunk(advfs_blk_t start, uint64_t count)
{
	uint32_t bit;

	sbm_page_of(start + count - 1, &bit);
	return min_t(uint64_t, count, bit + 1);
}

/* Count one more run in b, or return false if there is no room for it */
bool advfs_bits_add(struct advfs_bits *b, const struct advfs_volume *vol,
    advfs_blk_t start)
{
	uint32_t bit;
	uint64_t page = sbm_page_of(start, &bit);
	bool other = !b->runs || b->vol != vol || b->page != page;

	if (b->runs >= b->max_runs || (other && b->pages >= b->max_pages))
		return false;
	b->runs++;
	b->pages += other;
	b->vol = vol;
	b->page = page;
	return true;
}

/*
 * Set or clear the bits of clusters that share a SBM page and log it, as a
 * child of parent. Every record is about one page: that is all that replay
 * can do with it. Bits that already are what they should become mean that the
 * bitmap and the caller disagree about whose blocks these are, and nothing is
 * changed.
 */
static int sbm_change_bits(struct advfs_sb_info *sbi,
    struct advfs_volume *vol, struct advfs_ftx_handle *parent,
    advfs_blk_t start, uint32_t count, int set)
{
	uint32_t bit;
	uint64_t page = sbm_page_of(start, &bit);
	struct advfs_ftx_handle handle;
	struct ftx_sbm_rec rec = { 0 };
	struct buffer_head *bh;
	void *buf;
	int err;

	if (!advfs_blk_fits(start + count - 1))
		return -EOVERFLOW;

	bh = advfs_ftx_pin_page(sbi, parent, vol->bdev,
	    vol->sbm_blk + page);
	if (!bh)
		return -EIO;
	buf = advfs_ftx_pin_buf(parent, bh);
	if (!buf)
		return -EIO;

	if (!sbm_bits_are(buf, bit, count, !set)) {
		advfs_corrupt(sbi->sb,
		    "volume %u: blocks %llu+%u to be %s are not all %s\n",
		    vol->vd_index, start, count,
		    set ? "allocated" : "freed", set ? "free" : "in use");
		return -EUCLEAN;
	}
	sbm_modify_bits_pinned(buf, bit, count, set);
	advfs_ftx_mark_dirty(parent, bh);

	rec.version = 1;
	rec.vd_index = vol->vd_index;
	rec.start_cluster = advfs_blk_to_disk(start);
	rec.count = count;

	err = advfs_ftx_start(sbi, parent, &handle);
	if (err)
		return err;
	return advfs_ftx_done(sbi, &handle, set ? FTA_BS_SBM_ALLOC_BITS_V1 :
	    FTA_BS_SBM_FREE_BITS_V1, &rec, sizeof(rec), &rec, sizeof(rec));
}

/* Mark a run from advfs_extent_take() as in use, as children of parent */
int advfs_extent_set_bits(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *parent, struct advfs_volume *vol,
    advfs_blk_t start, uint32_t count)
{
	uint32_t done, n;
	int err = 0;

	for (done = 0; done < count && !err; done += n) {
		n = advfs_sbm_chunk(start + done, count - done);
		err = sbm_change_bits(sbi, vol, parent, start + done, n, 1);
	}
	return err;
}

/* Let the allocator have a run */
static void sbm_tree_add(struct advfs_volume *vol, struct advfs_free_run *fr,
    advfs_blk_t start, uint64_t count)
{
	fr->start = start;
	fr->count = count;

	mutex_lock(&vol->sbm_lock);
	if (READ_ONCE(vol->state) == ADVFS_VDS_UNUSED) {
		/* Taken out of the domain after the file was deleted */
		kfree(fr);
	} else {
		free_run_insert(vol, fr);
		atomic64_add(count, &vol->free_clusters);
	}
	mutex_unlock(&vol->sbm_lock);
}

/*
 * Take a run of free blocks, in memory only. Until the caller has set their
 * bits with advfs_extent_set_runs(), a crash frees them again, so nothing on
 * disk may refer to them. meta is for the BMT when it has to grow: it can have
 * what others must leave, see advfs_vol_reserve().
 */
int advfs_extent_take(struct advfs_volume *vol, uint32_t count,
    bool meta, advfs_blk_t *vdblk_out)
{
	struct advfs_free_run *fr;
	enum advfs_vd_state st;
	uint32_t bit;

	if (!vol)
		return -ENOSPC;

again:
	mutex_lock(&vol->sbm_lock);

	/* It changes under the lock: no file gets blocks from a volume once
	 * it is being emptied. Its BMT can still have to grow, for extent
	 * mcells of files that are not through. */
	st = READ_ONCE(vol->state);
	if (st != ADVFS_VDS_ACTIVE && !(meta && st == ADVFS_VDS_DRAINING)) {
		mutex_unlock(&vol->sbm_lock);
		return -ENOSPC;
	}
	if (!meta && atomic64_read(&vol->free_clusters) - count <
	    advfs_vol_reserve(vol)) {
		mutex_unlock(&vol->sbm_lock);
		return -ENOSPC;
	}

	fr = find_best_fit(&vol->sbm_tree, count);
	if (!fr && vol->trimming >= count) {
		unsigned int seq = vol->trim_seq;

		/* Not full: advfs_trim_volume() has a piece, for as long as
		 * the device needs to discard it */
		mutex_unlock(&vol->sbm_lock);
		wait_event(vol->trim_wait, READ_ONCE(vol->trim_seq) != seq);
		goto again;
	}
	if (fr)
		sbm_page_of(fr->start, &bit);
	if (!fr || fr->start < ADVFS_MIN_DATA_BLK ||
	    fr->start + count > vol->total_clusters ||
	    (uint64_t)bit + count > (uint64_t)FTX_MAX_PINS * SBM_BITS_PG) {
		mutex_unlock(&vol->sbm_lock);
		return -ENOSPC;
	}

	*vdblk_out = fr->start;
	free_run_erase(vol, fr);
	if (fr->count == count) {
		kfree(fr);
	} else {
		fr->start += count;
		fr->count -= count;
		free_run_insert(vol, fr);
	}
	WARN_ON_ONCE(atomic64_sub_return(count, &vol->free_clusters) < 0);

	mutex_unlock(&vol->sbm_lock);
	return 0;
}

/* Give back blocks whose bits are not set */
void advfs_extent_give(struct advfs_volume *vol, advfs_blk_t vdblk,
    uint64_t count)
{
	sbm_tree_add(vol, kmalloc(sizeof(struct advfs_free_run),
	    GFP_NOFS | __GFP_NOFAIL), vdblk, count);
}

/* Set or clear the bits of up to ADVFS_RUN_BATCH runs in one transaction */
static int sbm_change_runs(struct advfs_sb_info *sbi,
    const struct advfs_run *const *runs, uint32_t n, int set)
{
	struct advfs_ftx_handle handle;
	uint32_t i;
	int err;

	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		return err;
	for (i = 0; i < n && !err; i++)
		err = sbm_change_bits(sbi, runs[i]->vol, &handle,
		    runs[i]->start, runs[i]->count, set);
	if (err) {
		advfs_ftx_fail(sbi, &handle);
		return err;
	}
	return advfs_ftx_done(sbi, &handle, 0, NULL, 0, NULL, 0);
}

/* Mark blocks from advfs_extent_take() as in use. All of them or none. */
int advfs_extent_set_runs(struct super_block *sb,
    const struct advfs_run *runs, uint32_t n)
{
	const struct advfs_run *p[ADVFS_RUN_BATCH];
	uint32_t i;

	if (WARN_ON_ONCE(n > ADVFS_RUN_BATCH))
		return -EINVAL;
	for (i = 0; i < n; i++)
		p[i] = &runs[i];
	return sbm_change_runs(ADVFS_SB(sb), p, n, 1);
}

/*
 * Let the allocator have blocks whose release is on disk, for
 * advfs_extent_release(). With the discard option the device gets to know
 * first, while nobody can have the blocks yet. It is only a hint, so errors do
 * not matter. Not without a log, as a crash can bring the file back then.
 */
void advfs_extent_discard_give(struct advfs_volume *vol, advfs_blk_t start,
    uint32_t count)
{
	struct advfs_sb_info *sbi = ADVFS_SB(vol->kern_ctx.sb);

	if (READ_ONCE(sbi->discard)) {
		enum advfs_vd_state st;

		/* Keeps the device open if the volume is being removed */
		down_read(&sbi->bdev_sem);
		st = READ_ONCE(vol->state);
		if (sbi->journal.active && !sbi->journal.failed &&
		    (st == ADVFS_VDS_ACTIVE || st == ADVFS_VDS_DRAINING) &&
		    bdev_max_discard_sectors(vol->bdev))
			blkdev_issue_discard(vol->bdev,
			    advfs_to_sectors(sbi, start),
			    advfs_to_sectors(sbi, count), GFP_NOFS);
		up_read(&sbi->bdev_sem);
	}
	advfs_extent_give(vol, start, count);
}

/* Clear the bits of all runs on the list, as children of parent. The caller
 * lets the allocator have the blocks once the root has committed. */
int advfs_extent_clear_runs(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *parent, struct list_head *runs)
{
	struct advfs_run *r;
	int err = 0;

	list_for_each_entry(r, runs, list) {
		err = r->start < ADVFS_MIN_DATA_BLK ||
		    r->start + r->count > r->vol->total_clusters ?
		    -EUCLEAN :
		    sbm_change_bits(sbi, r->vol, parent, r->start, r->count,
		    0);
		if (err)
			break;
	}
	return err;
}

/*
 * Free the blocks of all runs on the list, many to a transaction, and empty
 * the list. As in advfs_extent_free_vol(), the allocator gets blocks only
 * after the commit. Goes on after an error and returns the first one.
 */
int advfs_extent_free_runs(struct super_block *sb, struct list_head *runs)
{
	struct advfs_run *r, *batch[ADVFS_RUN_BATCH];
	int ret = 0;

	while (!list_empty(runs)) {
		uint32_t n = 0, i;
		int err;

		while (n < ADVFS_RUN_BATCH &&
		    (r = list_first_entry_or_null(runs, struct advfs_run,
		    list))) {
			list_del(&r->list);
			if (r->start < ADVFS_MIN_DATA_BLK ||
			    r->start + r->count > r->vol->total_clusters) {
				ret = ret ? ret : -EUCLEAN;
				kfree(r);
				continue;
			}
			batch[n++] = r;
		}
		if (!n)
			break;

		err = sbm_change_runs(ADVFS_SB(sb),
		    (const struct advfs_run *const *)batch, n, 0);
		/* One bad run must not keep the others */
		for (i = 0; i < n; i++) {
			r = batch[i];
			if (!err)
				advfs_extent_release(r->vol, r->start,
				    r->count);
			else if (err == -EUCLEAN && n > 1)
				advfs_extent_free_vol(sb, r->vol, r->start,
				    r->count);
			kfree(r);
		}
		ret = ret ? ret : err;
	}
	return ret;
}

/*
 * advfs_extent_alloc_vol -- allocate `count` contiguous clusters on `vol`.
 *
 * The run is taken out of the rb-tree first, then its bits are set in a
 * transaction of its own. sbm_lock is not held while the transaction runs,
 * and callers must not be in a transaction: only once the root has committed
 * is it known whether the blocks are allocated.
 *
 * Returns 0 on success, -ENOSPC / -EIO / -EUCLEAN on failure.
 */
int advfs_extent_alloc_vol(struct super_block *sb, struct advfs_volume *vol,
    uint32_t count, advfs_blk_t *vdblk_out)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle handle;
	advfs_blk_t start;
	int err;

	err = advfs_extent_take(vol, count, false, &start);
	if (err)
		return err;

	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		goto restore;

	err = advfs_extent_set_bits(sbi, &handle, vol, start, count);
	if (err)
		advfs_ftx_fail(sbi, &handle);
	else
		err = advfs_ftx_done(sbi, &handle, 0, NULL, 0, NULL, 0);
	if (err)
		goto restore;

	*vdblk_out = start;
	return 0;

restore:
	/* What the bitmap has in use must not be handed out again */
	if (err != -EUCLEAN)
		advfs_extent_give(vol, start, count);
	return err;
}

/*
 * advfs_extent_free_vol -- free `count` contiguous clusters on `vol`.
 *
 * The allocator gets the blocks after the transaction that frees them has
 * committed. Before that, another file could take them, and a crash or an
 * error would leave them with two owners. For the same reason callers must
 * not be in a transaction. On error, blocks up to some SBM page boundary can
 * have been freed; the rest stays allocated.
 */
int advfs_extent_free_vol(struct super_block *sb, struct advfs_volume *vol,
    advfs_blk_t vdblk, uint32_t count)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle handle;
	enum advfs_vd_state st;
	uint32_t done, n;
	int err = 0;

	if (!vol)
		return -EINVAL;
	st = READ_ONCE(vol->state);
	if (st != ADVFS_VDS_ACTIVE && st != ADVFS_VDS_DRAINING)
		return -EINVAL;

	if (vdblk < ADVFS_MIN_DATA_BLK ||
	    vdblk + count > vol->total_clusters)
		return -EUCLEAN;

	for (done = 0; done < count; done += n) {
		n = advfs_sbm_chunk(vdblk + done, count - done);

		err = advfs_ftx_start(sbi, FTX_NILH, &handle);
		if (err)
			break;
		err = sbm_change_bits(sbi, vol, &handle, vdblk + done, n, 0);
		if (err) {
			advfs_ftx_fail(sbi, &handle);
			break;
		}
		err = advfs_ftx_done(sbi, &handle, 0, NULL, 0, NULL, 0);
		if (err)
			break;
	}

	if (done)
		advfs_extent_release(vol, vdblk, done);
	return err;
}

/* ------------------------------------------------------------------ */
/* Legacy wrappers — pick volume automatically                        */
/* ------------------------------------------------------------------ */

/*
 * advfs_extent_alloc -- allocate clusters on vol1 (legacy callers).
 *
 * R1 fix (review, all): legacy alloc MUST match legacy free — both
 * route to vol1. Callers (log alloc, metadata) don't track which
 * volume blocks live on, so alloc and free must agree on vol1.
 * Volume-aware callers use advfs_alloc_pick_volume + alloc_vol.
 */
int advfs_extent_alloc(struct super_block *sb,
    uint32_t count, advfs_blk_t *vdblk_out)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);

	return advfs_extent_alloc_vol(sb, advfs_vol1(sbi), count, vdblk_out);
}

/*
 * advfs_extent_free -- free clusters on vol1 (legacy callers).
 *
 * Paired with advfs_extent_alloc — both hardcode vol1.
 * Volume-aware callers use advfs_extent_free_vol directly.
 */
int advfs_extent_free(struct super_block *sb,
    advfs_blk_t vdblk, uint32_t count)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);

	return advfs_extent_free_vol(sb, advfs_vol1(sbi), vdblk, count);
}

/*
 * The next run of free blocks that ends behind pos, or false. Blocks count as
 * used while a transaction that frees them is not on disk, and while they are
 * discarded.
 */
bool advfs_free_run_get(struct advfs_volume *vol, advfs_blk_t pos,
    advfs_blk_t *start, uint64_t *count)
{
	const struct advfs_free_run *fr;

	mutex_lock(&vol->sbm_lock);
	fr = free_run_from(vol, pos);
	if (fr) {
		*start = fr->start;
		*count = fr->count;
	}
	mutex_unlock(&vol->sbm_lock);
	return fr;
}

/*
 * Discard the free space between two pages of a volume, in pieces of at least
 * minlen bytes. A piece is taken out of the tree while the device works on
 * it, so that nobody gets it. It still counts as free, and an allocation that
 * finds nothing else waits for it. It can only be in the tree if the
 * transaction that freed it is on disk. One caller at a time per volume.
 */
int advfs_trim_volume(struct advfs_volume *vol, advfs_blk_t from,
    advfs_blk_t to, uint64_t minlen, uint64_t *trimmed)
{
	const struct advfs_sb_info *sbi = ADVFS_SB(vol->kern_ctx.sb);
	uint64_t min_pages = max_t(uint64_t, 1,
	    advfs_to_blks_up(sbi, minlen));
	advfs_blk_t pos = from;

	while (pos < to) {
		struct advfs_free_run *best;
		uint64_t start = 0, count = 0;
		int err;

		/* The next piece by address */
		mutex_lock(&vol->sbm_lock);
		for (best = free_run_from(vol, pos); best;
		    best = free_run_after(best)) {
			uint64_t end = min(to, best->start + best->count);

			if (best->start >= to) {
				best = NULL;
				break;
			}
			start = max(best->start, pos);
			if (end - start >= min_pages) {
				count = end - start;
				break;
			}
		}
		if (best) {
			uint64_t head = start - best->start;
			uint64_t tail;

			count = min_t(uint64_t, count,
			    advfs_to_blks(sbi, ADVFS_TRIM_BYTES));
			tail = best->count - head - count;
			vol->trimming = best->count;
			free_run_erase(vol, best);
			if (head) {
				best->count = head;
				free_run_insert(vol, best);
				best = tail ? kmalloc(sizeof(*best),
				    GFP_NOFS | __GFP_NOFAIL) : NULL;
			}
			if (best && tail) {
				best->start = start + count;
				best->count = tail;
				free_run_insert(vol, best);
			} else {
				kfree(best);
			}
		}
		mutex_unlock(&vol->sbm_lock);
		if (!count)
			break;

		err = blkdev_issue_discard(vol->bdev,
		    advfs_to_sectors(sbi, start),
		    advfs_to_sectors(sbi, count), GFP_NOFS);

		best = kmalloc(sizeof(*best), GFP_NOFS | __GFP_NOFAIL);
		best->start = start;
		best->count = count;
		mutex_lock(&vol->sbm_lock);
		free_run_insert(vol, best);
		vol->trimming = 0;
		WRITE_ONCE(vol->trim_seq, vol->trim_seq + 1);
		mutex_unlock(&vol->sbm_lock);
		wake_up_all(&vol->trim_wait);
		if (err)
			return err;
		*trimmed += count;
		pos = start + count;
		if (fatal_signal_pending(current))
			return -EINTR;
		cond_resched();
	}
	return 0;
}
