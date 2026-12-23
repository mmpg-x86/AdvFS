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

/* ------------------------------------------------------------------ */
/* Free-run rb-tree: sorted by (count DESC, start ASC) for best-fit  */
/* ------------------------------------------------------------------ */

struct advfs_free_run {
	struct rb_node	node;
	uint32_t	start;
	uint32_t	count;
};

static void
insert_free_run(struct rb_root *root, struct advfs_free_run *new)
{
	struct rb_node **link = &root->rb_node;
	struct rb_node *parent = NULL;

	while (*link) {
		struct advfs_free_run *e =
		    rb_entry(*link, struct advfs_free_run, node);

		parent = *link;
		if (new->count > e->count)
			link = &(*link)->rb_left;
		else if (new->count < e->count)
			link = &(*link)->rb_right;
		else if (new->start < e->start)
			link = &(*link)->rb_left;
		else
			link = &(*link)->rb_right;
	}

	rb_link_node(&new->node, parent, link);
	rb_insert_color(&new->node, root);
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
sbm_read_page(struct advfs_volume *vol, uint32_t pg_idx,
    struct advfs_sbm_pg *pg)
{
	uint64_t off;

	/* H4 fix (review): validate page index against SBM size */
	if (pg_idx >= vol->sbm_pg_count)
		return ADVFS_E_IO;	/* H4: SBM page out of range */

	off = (uint64_t)(vol->sbm_blk + pg_idx) * ADVFS_PGSZ;
	return vol->io.read(vol->io.ctx, off, pg, sizeof(*pg));
}

static int
sbm_write_page(struct advfs_volume *vol, uint32_t pg_idx,
    const struct advfs_sbm_pg *pg)
{
	uint64_t off;

	if (pg_idx >= vol->sbm_pg_count)
		return ADVFS_E_IO;	/* H4: SBM page out of range */

	off = (uint64_t)(vol->sbm_blk + pg_idx) * ADVFS_PGSZ;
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
 * SBM recovery helper: set or clear bits in an SBM page via io.read/io.write.
 * Used by redo/undo callbacks at mount-time recovery (FTX not available).
 * Phase 4.2: operates on the specified volume, not hardcoded vol1.
 */
static int
sbm_recovery_modify_vol(struct advfs_volume *vol, uint32_t start_cluster,
    uint32_t count, int set)
{
	struct advfs_sbm_pg *pg;
	uint32_t pg_idx = start_cluster / SBM_BITS_PG;
	uint32_t bit_in_pg = start_cluster % SBM_BITS_PG;
	uint32_t cur, end;
	int rc;

	/* Guard: single-page recovery only — reject cross-page spans.
	 * Multi-page allocations would need a loop over SBM pages. */
	if (bit_in_pg + count > SBM_BITS_PG)
		return -EUCLEAN;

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

/*
 * Phase 4.2: SBM recovery callbacks route to the correct volume
 * using r->vd_index from the FTX log record.
 */
int fta_sbm_alloc_redo(struct super_block *sb, const void *rec, uint32_t len)
{
	const struct ftx_sbm_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	vol = advfs_extent_volume(sbi, r->vd_index);
	if (!vol)
		return -EUCLEAN;

	return sbm_recovery_modify_vol(vol, r->start_cluster, r->count, 1);
}

int fta_sbm_alloc_undo(struct super_block *sb, const void *rec, uint32_t len)
{
	const struct ftx_sbm_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	vol = advfs_extent_volume(sbi, r->vd_index);
	if (!vol)
		return -EUCLEAN;

	return sbm_recovery_modify_vol(vol, r->start_cluster, r->count, 0);
}

int fta_sbm_free_redo(struct super_block *sb, const void *rec, uint32_t len)
{
	const struct ftx_sbm_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	vol = advfs_extent_volume(sbi, r->vd_index);
	if (!vol)
		return -EUCLEAN;

	return sbm_recovery_modify_vol(vol, r->start_cluster, r->count, 0);
}

int fta_sbm_free_undo(struct super_block *sb, const void *rec, uint32_t len)
{
	const struct ftx_sbm_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	vol = advfs_extent_volume(sbi, r->vd_index);
	if (!vol)
		return -EUCLEAN;

	return sbm_recovery_modify_vol(vol, r->start_cluster, r->count, 1);
}

/* ------------------------------------------------------------------ */
/* Mount-time SBM scan → build rb-tree                                */
/* ------------------------------------------------------------------ */

int advfs_sbm_init(struct advfs_volume *vol)
{
	struct advfs_sbm_pg *pg;
	uint32_t p, w, b, cluster = 0;
	uint32_t run_start = 0;
	uint32_t max_clusters;
	int in_run = 0;
	int rc;

	pg = kmalloc(sizeof(*pg), GFP_KERNEL);
	if (!pg)
		return -ENOMEM;

	vol->total_clusters = 0;
	atomic_set(&vol->free_clusters, 0);

	/*
	 * Bound the scan to actual volume capacity.  SBM pages have
	 * 65472 bits each but the volume may have fewer clusters than
	 * that.  Scanning past the real cluster count would create
	 * phantom free runs that can never be allocated on disk.
	 */
	max_clusters = (uint32_t)(bdev_nr_bytes(vol->bdev) / ADVFS_PGSZ);

	/* A volume can be formatted smaller than its device. The SBM leaves
	 * the bits past its end clear, so they would look free. */
	if (vol->vd_blk_cnt && vol->vd_blk_cnt < max_clusters)
		max_clusters = vol->vd_blk_cnt;

	for (p = 0; p < vol->sbm_pg_count; p++) {
		rc = sbm_read_page(vol, p, pg);
		if (rc != ADVFS_E_OK) {
			kfree(pg);
			return -EIO;
		}

		for (w = 0; w < SBM_LONGS_PG; w++) {
			uint32_t word = ADVFS_R32(pg->mapInt[w]);

			for (b = 0; b < 32; b++, cluster++) {
				int allocated;

				/* Stop scanning beyond volume capacity */
				if (cluster >= max_clusters)
					goto done_scan;

				allocated = (word >> b) & 1;

				if (!allocated) {
					if (!in_run) {
						run_start = cluster;
						in_run = 1;
					}
				} else {
					if (in_run) {
						struct advfs_free_run *fr;

						fr = kmalloc(sizeof(*fr),
						    GFP_KERNEL);
						if (!fr) {
							kfree(pg);
							return -ENOMEM;
						}
						fr->start = run_start;
						fr->count =
						    cluster - run_start;
						/* Clamp: exclude reserved
						 * metadata blocks */
						if (fr->start <
						    ADVFS_MIN_DATA_BLK) {
							uint32_t skip =
							    ADVFS_MIN_DATA_BLK -
							    fr->start;
							if (skip >= fr->count) {
								kfree(fr);
								in_run = 0;
								continue;
							}
							fr->start += skip;
							fr->count -= skip;
						}
						insert_free_run(
						    &vol->sbm_tree, fr);
						atomic_add(fr->count,
						    &vol->free_clusters);
						in_run = 0;
					}
				}
			}
		}
	}

done_scan:
	/* Flush trailing free run (must execute even when the inner loop
	 * hits max_clusters and gotos here — otherwise the last run is
	 * silently lost, causing free space undercount). */
	if (in_run) {
		struct advfs_free_run *fr;

		fr = kmalloc(sizeof(*fr), GFP_KERNEL);
		if (!fr) {
			printk(KERN_WARNING "advfs: SBM init: kmalloc "
			    "failed for trailing free run at cluster %u,"
			    " %u free pages will be invisible until next"
			    " mount\n",
			    run_start, cluster - run_start);
			goto out;
		}
		fr->start = run_start;
		fr->count = cluster - run_start;
		/* Clamp reserved blocks */
		if (fr->start < ADVFS_MIN_DATA_BLK) {
			uint32_t skip = ADVFS_MIN_DATA_BLK - fr->start;

			if (skip >= fr->count) {
				kfree(fr);
				goto out;
			}
			fr->start += skip;
			fr->count -= skip;
		}
		insert_free_run(&vol->sbm_tree, fr);
		atomic_add(fr->count, &vol->free_clusters);
	}
out:

	vol->total_clusters = cluster;
	kfree(pg);
	return 0;
}

void advfs_sbm_destroy_vol(struct advfs_volume *vol)
{
	struct rb_node *n;

	while ((n = rb_first(&vol->sbm_tree)) != NULL) {
		struct advfs_free_run *fr =
		    rb_entry(n, struct advfs_free_run, node);
		rb_erase(n, &vol->sbm_tree);
		kfree(fr);
	}
}

/* ------------------------------------------------------------------ */
/* Volume selection policy (DP-4.0 §5)                                */
/* ------------------------------------------------------------------ */

/*
 * advfs_alloc_pick_volume -- select volume with most free space.
 *
 * Phase 4.2: scans all ACTIVE volumes, returns the one with the
 * highest atomic_read(&vol->free_clusters). Lockless reads —
 * no sbm_lock acquisition (DP-4.0-R6).
 *
 * Returns ERR_PTR(-ENOSPC) if no ACTIVE volume has free space.
 *
 * TODO(Phase 4.3): add locality hints — prefer the volume that
 * holds the file's primary mcell (affinity) to reduce cross-volume
 * I/O. For now, most-free-space is sufficient.
 */
struct advfs_volume *advfs_alloc_pick_volume(struct advfs_sb_info *sbi)
{
	struct advfs_volume *best = NULL;
	int best_free = 0;	/* signed: negative atomic_read ⇒ skip */
	uint32_t i;

	for (i = 0; i < sbi->max_vd_index; i++) {
		struct advfs_volume *vol = &sbi->vols[i];
		int free_cnt;

		if (READ_ONCE(vol->state) != ADVFS_VDS_ACTIVE)
			continue;

		free_cnt = atomic_read(&vol->free_clusters);
		if (free_cnt > best_free) {
			best_free = free_cnt;
			best = vol;
		}
	}

	return best ? best : ERR_PTR(-ENOSPC);
}

/* ------------------------------------------------------------------ */
/* Per-volume allocation / free API (Phase 4.2)                       */
/* ------------------------------------------------------------------ */

/*
 * advfs_extent_alloc_vol -- allocate `count` contiguous clusters on `vol`.
 *
 * Two-phase pattern for lock ordering (DP-2.L):
 *   Phase 1 (under vol->sbm_lock): rb-tree update + decrement free_clusters
 *   Phase 2 (sbm_lock released): FTX pin_page → set SBM bits → ftx_done
 *
 * Lock ordering: never hold two sbm_locks simultaneously.
 * sbm_lock is level 5a — below ftx_lock(2) and log_lock(3).
 * Callers must NOT hold any sbm_lock on entry.
 *
 * Returns 0 on success, -ENOSPC / -EIO on failure.
 */
int advfs_extent_alloc_vol(struct super_block *sb, struct advfs_volume *vol,
    struct advfs_ftx_handle *parent,
    uint32_t count, uint32_t *vdblk_out)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_free_run *fr;
	struct advfs_ftx_handle handle;
	struct buffer_head *bh;
	struct ftx_sbm_rec redo, undo;
	uint32_t start, pg_idx, bit_in_pg;
	int err;

	if (!vol || READ_ONCE(vol->state) != ADVFS_VDS_ACTIVE)
		return -ENOSPC;

	/* ---- Phase 1: rb-tree update under sbm_lock ---- */
	mutex_lock(&vol->sbm_lock);

	fr = find_best_fit(&vol->sbm_tree, count);
	if (!fr) {
		mutex_unlock(&vol->sbm_lock);
		return -ENOSPC;
	}

	if (fr->start + count > vol->total_clusters) {
		mutex_unlock(&vol->sbm_lock);
		return -ENOSPC;
	}

	if (fr->start < ADVFS_MIN_DATA_BLK) {
		mutex_unlock(&vol->sbm_lock);
		return -ENOSPC;
	}

	start = fr->start;
	*vdblk_out = start;

	/* Update rb-tree: mark blocks as used (in-memory only) */
	if (fr->count == count) {
		rb_erase(&fr->node, &vol->sbm_tree);
		kfree(fr);
	} else {
		rb_erase(&fr->node, &vol->sbm_tree);
		fr->start += count;
		fr->count -= count;
		insert_free_run(&vol->sbm_tree, fr);
	}
	WARN_ON_ONCE(atomic_sub_return(count, &vol->free_clusters) < 0);

	mutex_unlock(&vol->sbm_lock);
	/* ---- sbm_lock released ---- */

	/* ---- Phase 2: SBM on-disk write under FTX ---- */
	pg_idx = start / SBM_BITS_PG;
	bit_in_pg = start % SBM_BITS_PG;

	err = advfs_ftx_start(sbi, parent ? parent : FTX_NILH, &handle);
	if (err)
		goto restore_tree;

	bh = advfs_ftx_pin_page(sbi, &handle, vol->bdev,
	    vol->sbm_blk + pg_idx);
	if (!bh) {
		advfs_ftx_fail(sbi, &handle);
		err = -EIO;
		goto restore_tree;
	}

	{
		void *sbm_buf = advfs_ftx_pin_buf(&handle, bh);

		if (WARN_ON_ONCE(!sbm_buf)) {
			advfs_ftx_fail(sbi, &handle);
			err = -EIO;
			goto restore_tree;
		}
		sbm_modify_bits_pinned(sbm_buf, bit_in_pg, count, 1);
	}
	advfs_ftx_mark_dirty(&handle, bh);

	memset(&redo, 0, sizeof(redo));
	redo.version = 1;
	redo.vd_index = vol->vd_index;
	redo.start_cluster = start;
	redo.count = count;
	undo = redo;

	err = advfs_ftx_done(sbi, &handle, FTA_BS_SBM_ALLOC_BITS_V1,
	    &redo, sizeof(redo), &undo, sizeof(undo));
	if (err)
		goto restore_tree;

	return 0;

restore_tree:
	/* FTX failed: restore rb-tree to mark blocks as free.
	 * M1 (review): if kmalloc fails here, blocks are leaked from the
	 * in-memory tree until next mount (SBM scan rebuilds rb-tree). */
	mutex_lock(&vol->sbm_lock);
	{
		struct advfs_free_run *new_fr;

		new_fr = kmalloc(sizeof(*new_fr), GFP_NOFS);
		if (new_fr) {
			new_fr->start = start;
			new_fr->count = count;
			insert_free_run(&vol->sbm_tree, new_fr);
			atomic_add(count, &vol->free_clusters);
		}
	}
	mutex_unlock(&vol->sbm_lock);
	return err;
}

/*
 * advfs_extent_free_vol -- free `count` contiguous clusters on `vol`.
 *
 * Two-phase pattern (same lock ordering as extent_alloc_vol).
 * Callers must NOT hold any sbm_lock on entry.
 */
int advfs_extent_free_vol(struct super_block *sb, struct advfs_volume *vol,
    struct advfs_ftx_handle *parent,
    uint32_t vdblk, uint32_t count)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_free_run *fr;
	struct advfs_ftx_handle handle;
	struct buffer_head *bh;
	struct ftx_sbm_rec redo, undo;
	uint32_t pg_idx, bit_in_pg;
	int err;

	{
		enum advfs_vd_state st;

		if (!vol)
			return -EINVAL;
		st = READ_ONCE(vol->state);
		if (st != ADVFS_VDS_ACTIVE && st != ADVFS_VDS_DRAINING)
			return -EINVAL;
	}

	if (vdblk < ADVFS_MIN_DATA_BLK)
		return -EUCLEAN;

	/* ---- Phase 1: rb-tree update under sbm_lock ---- */
	fr = kmalloc(sizeof(*fr), GFP_NOFS);
	if (!fr)
		return -ENOMEM;

	mutex_lock(&vol->sbm_lock);
	fr->start = vdblk;
	fr->count = count;
	insert_free_run(&vol->sbm_tree, fr);
	atomic_add(count, &vol->free_clusters);
	mutex_unlock(&vol->sbm_lock);

	/* ---- Phase 2: SBM on-disk write under FTX ---- */
	pg_idx = vdblk / SBM_BITS_PG;
	bit_in_pg = vdblk % SBM_BITS_PG;

	err = advfs_ftx_start(sbi, parent ? parent : FTX_NILH, &handle);
	if (err)
		goto restore_tree;

	bh = advfs_ftx_pin_page(sbi, &handle, vol->bdev,
	    vol->sbm_blk + pg_idx);
	if (!bh) {
		advfs_ftx_fail(sbi, &handle);
		err = -EIO;
		goto restore_tree;
	}

	{
		void *sbm_buf = advfs_ftx_pin_buf(&handle, bh);

		if (WARN_ON_ONCE(!sbm_buf)) {
			advfs_ftx_fail(sbi, &handle);
			err = -EIO;
			goto restore_tree;
		}
		sbm_modify_bits_pinned(sbm_buf, bit_in_pg, count, 0);
	}
	advfs_ftx_mark_dirty(&handle, bh);

	memset(&redo, 0, sizeof(redo));
	redo.version = 1;
	redo.vd_index = vol->vd_index;
	redo.start_cluster = vdblk;
	redo.count = count;
	undo = redo;

	err = advfs_ftx_done(sbi, &handle, FTA_BS_SBM_FREE_BITS_V1,
	    &redo, sizeof(redo), &undo, sizeof(undo));
	if (err)
		goto restore_tree;

	return 0;

restore_tree:
	/* FTX failed: remove the free run we just inserted */
	mutex_lock(&vol->sbm_lock);
	{
		struct rb_node *n;
		struct advfs_free_run *f;

		for (n = rb_first(&vol->sbm_tree); n; n = rb_next(n)) {
			f = rb_entry(n, struct advfs_free_run, node);
			if (f->start == vdblk && f->count == count) {
				rb_erase(n, &vol->sbm_tree);
				kfree(f);
				atomic_sub(count, &vol->free_clusters);
				break;
			}
		}
	}
	mutex_unlock(&vol->sbm_lock);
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
    struct advfs_ftx_handle *parent,
    uint32_t count, uint32_t *vdblk_out)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);

	return advfs_extent_alloc_vol(sb, advfs_vol1(sbi), parent,
	    count, vdblk_out);
}

/*
 * advfs_extent_free -- free clusters on vol1 (legacy callers).
 *
 * Paired with advfs_extent_alloc — both hardcode vol1.
 * Volume-aware callers use advfs_extent_free_vol directly.
 */
int advfs_extent_free(struct super_block *sb,
    struct advfs_ftx_handle *parent,
    uint32_t vdblk, uint32_t count)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);

	return advfs_extent_free_vol(sb, advfs_vol1(sbi), parent,
	    vdblk, count);
}
