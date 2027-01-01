// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_inode.c -- inode lifecycle for the advfs kernel module.
 *
 * Implements iget5_locked with generation check, tag directory lookup,
 * BMT mcell reading, extent caching, and type inference.
 *
 * Phase 1 Step 1.3.
 */

#include <linux/bsearch.h>
#include <linux/sort.h>
#include "advfs_internal.h"

/* ------------------------------------------------------------------ */
/* Slab cache                                                         */
/* ------------------------------------------------------------------ */

struct kmem_cache *advfs_inode_cache;

void advfs_init_once(void *foo)
{
	struct advfs_inode_info *ii = foo;

	init_rwsem(&ii->xattr_sem);
	mutex_init(&ii->dir_lock);
	inode_init_once(&ii->vfs_inode);
}

struct inode *advfs_alloc_inode(struct super_block *sb)
{
	struct advfs_inode_info *ii;

	ii = alloc_inode_sb(sb, advfs_inode_cache, GFP_NOFS);
	if (!ii)
		return NULL;

	/* What evict looks at when the inode could not be filled */
	memset(&ii->tag, 0, sizeof(ii->tag));
	memset(&ii->xtra_mcid, 0, sizeof(ii->xtra_mcid));
	ii->xtra_vd = 0;
	memset(&ii->unused, 0, sizeof(ii->unused));
	RCU_INIT_POINTER(ii->xt, NULL);
	ii->xt_gen = 0;
	ii->pending = RB_ROOT;
	ii->tail_clear = false;
	advfs_uw_init_inode(&ii->uw);
	ii->size_cuts = 0;
	ii->unsaved = false;
	ii->bsd_flags = 0;
	ii->dir_tag = (advfs_tag_t){ };
	ii->dindex = NULL;
	ii->dindex_retry = 0;
	ii->map_need = 0;
	ii->map_same = UINT_MAX;
	ii->map_odd = false;
	ii->map_leaves = false;
#ifdef CONFIG_QUOTA
	memset(&ii->i_dquot, 0, sizeof(ii->i_dquot));
#endif
	return &ii->vfs_inode;
}

void advfs_free_inode(struct inode *inode)
{
	kmem_cache_free(advfs_inode_cache, ADVFS_I(inode));
}

/*
 * Blocks that a file has got since its inode was last written. The allocator
 * does not hand them out again, but the bitmap on disk still has them as
 * free. That is right for as long as the extent map on disk does not have
 * them either: after a crash they belong to nobody. Their bits are set, many
 * in one transaction, right before the map is written. If the file loses
 * them earlier there is nothing to undo on disk.
 */
struct advfs_pending {
	struct rb_node	node;		/* by volume and start */
	uint32_t	vd_index;
	advfs_blk_t	start;
	uint64_t	count;
};

/* The run with the highest start not after vdblk, or NULL */
static struct advfs_pending *advfs_pending_find(struct advfs_inode_info *ii,
    uint32_t vd_index, advfs_blk_t vdblk)
{
	struct rb_node *n = ii->pending.rb_node;
	struct advfs_pending *best = NULL;

	while (n) {
		struct advfs_pending *p =
		    rb_entry(n, struct advfs_pending, node);

		if (p->vd_index < vd_index ||
		    (p->vd_index == vd_index && p->start <= vdblk)) {
			best = p;
			n = n->rb_right;
		} else {
			n = n->rb_left;
		}
	}
	return best && best->vd_index == vd_index ? best : NULL;
}

static void advfs_pending_link(struct advfs_inode_info *ii,
    struct advfs_pending *new)
{
	struct rb_node **link = &ii->pending.rb_node, *parent = NULL;

	while (*link) {
		struct advfs_pending *p =
		    rb_entry(*link, struct advfs_pending, node);

		parent = *link;
		if (new->vd_index < p->vd_index ||
		    (new->vd_index == p->vd_index && new->start < p->start))
			link = &(*link)->rb_left;
		else
			link = &(*link)->rb_right;
	}
	rb_link_node(&new->node, parent, link);
	rb_insert_color(&new->node, &ii->pending);
}

static void advfs_pending_free(struct advfs_inode_info *ii,
    struct advfs_pending *p)
{
	rb_erase(&p->node, &ii->pending);
	kfree(p);
}

static void advfs_pending_add(struct advfs_inode_info *ii, uint32_t vd_index,
    advfs_blk_t vdblk, uint64_t count)
{
	struct advfs_pending *p = advfs_pending_find(ii, vd_index, vdblk);

	if (p && p->start + p->count == vdblk) {
		p->count += count;
		return;
	}
	p = kmalloc(sizeof(*p), GFP_NOFS | __GFP_NOFAIL);
	p->vd_index = vd_index;
	p->start = vdblk;
	p->count = count;
	advfs_pending_link(ii, p);
}

/*
 * Whether block vdblk is pending. *count, the length of a run that starts
 * there, is cut to the part that is like its first block. If that part is
 * pending it is taken out.
 */
static bool advfs_pending_take(struct advfs_inode_info *ii, uint32_t vd_index,
    advfs_blk_t vdblk, uint32_t *count)
{
	struct advfs_pending *p = advfs_pending_find(ii, vd_index, vdblk);
	uint64_t before, after;
	struct rb_node *n;

	if (!p || vdblk - p->start >= p->count) {
		n = p ? rb_next(&p->node) : rb_first(&ii->pending);
		for (; n; n = rb_next(n)) {
			p = rb_entry(n, struct advfs_pending, node);
			if (p->vd_index < vd_index)
				continue;
			if (p->vd_index == vd_index)
				*count = min_t(uint64_t, *count,
				    p->start - vdblk);
			break;
		}
		return false;
	}

	before = vdblk - p->start;
	*count = min_t(uint64_t, *count, p->count - before);
	after = p->count - before - *count;

	if (before) {
		p->count = before;
		if (after)
			advfs_pending_add(ii, vd_index, vdblk + *count,
			    after);
	} else if (after) {
		p->start += *count;	/* keeps its place in the tree */
		p->count = after;
	} else {
		advfs_pending_free(ii, p);
	}
	return true;
}

/* Set the bits of all pending blocks. Called with xt_lock. */
int advfs_pending_commit(struct inode *inode)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_run *runs;
	int err = 0;

	lockdep_assert_held(&ii->xt_lock);
	if (RB_EMPTY_ROOT(&ii->pending))
		return 0;

	runs = kmalloc_array(ADVFS_RUN_BATCH, sizeof(*runs), GFP_NOFS);
	if (!runs)
		return -ENOMEM;

	while (!err && !RB_EMPTY_ROOT(&ii->pending)) {
		struct rb_node *node = rb_first(&ii->pending);
		uint64_t off = 0;
		uint32_t n = 0, i;

		while (node && n < ADVFS_RUN_BATCH) {
			struct advfs_pending *p =
			    rb_entry(node, struct advfs_pending, node);

			runs[n].vol = advfs_extent_volume(
			    ADVFS_SB(inode->i_sb), p->vd_index);
			if (!runs[n].vol) {
				err = -EUCLEAN;
				break;
			}
			runs[n].start = p->start + off;
			runs[n].count = advfs_sbm_chunk(p->start + off,
			    p->count - off);
			off += runs[n++].count;
			if (off == p->count) {
				node = rb_next(node);
				off = 0;
			}
		}
		if (!err)
			err = advfs_extent_set_runs(inode->i_sb, runs, n);
		for (i = 0; !err && i < n; i++)
			advfs_pending_take(ii, runs[i].vol->vd_index,
			    runs[i].start, &runs[i].count);
	}
	kfree(runs);
	return err;
}

/*
 * If the pending blocks are so few that their bits can be set by the
 * transaction that writes the map, put them into runs, which has room for
 * ADVFS_SET_RUNS, and return how many there are. Otherwise 0.
 */
static uint32_t advfs_pending_few(struct inode *inode, struct advfs_run *runs)
{
	struct advfs_bits bits = {
		.max_runs = ADVFS_SET_RUNS, .max_pages = ADVFS_SET_PAGES,
	};
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct rb_node *node;

	for (node = rb_first(&ii->pending); node; node = rb_next(node)) {
		const struct advfs_pending *p =
		    rb_entry(node, struct advfs_pending, node);
		struct advfs_volume *vol = advfs_extent_volume(
		    ADVFS_SB(inode->i_sb), p->vd_index);
		uint64_t off;
		uint32_t n;

		for (off = 0; off < p->count; off += n) {
			struct advfs_run *r = &runs[bits.runs];

			if (!vol || !advfs_bits_add(&bits, vol, p->start + off))
				return 0;
			n = advfs_sbm_chunk(p->start + off, p->count - off);
			r->vol = vol;
			r->start = p->start + off;
			r->count = n;
		}
	}
	return bits.runs;
}

/*
 * What becomes of the blocks that map has for pages first to last - 1, and
 * that the file has lost: pending ones go back to the allocator at once, the others
 * are added to runs. Returns their number, both kinds. Nobody may be using
 * the blocks any more. Called with xt_lock, except from evict.
 */
static uint64_t advfs_drop_blocks(struct inode *inode,
    const struct advfs_xt_map *map, advfs_fob_t first, advfs_fob_t last,
    struct list_head *runs)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct super_block *sb = inode->i_sb;
	uint64_t pages = 0;
	uint32_t i;

	for (i = 0; map && i + 1 < map->count; i++) {
		const advfs_kern_extent_t *e = &map->e[i];
		advfs_fob_t start = max(e->bfPage, first);
		advfs_fob_t end = min(e[1].bfPage, last);
		struct advfs_volume *vol;
		advfs_blk_t blk;
		uint32_t n;

		if (!advfs_blk_mapped(e->vdBlk) || end <= start)
			continue;
		pages += end - start;

		blk = e->vdBlk + (start - e->bfPage);
		vol = advfs_extent_volume(ADVFS_SB(sb), e->vdIndex);
		if (!vol) {
			pr_warn_ratelimited("inode %llu: blocks %llu+%lu not freed, no volume %u\n",
			    sb->s_id, (unsigned long long)inode->i_ino, blk,
			    end - start, e->vdIndex);
			continue;
		}
		for (; start < end; start += n, blk += n) {
			struct advfs_run *r;

			n = min_t(uint64_t, end - start, U32_MAX);
			if (advfs_pending_take(ii, e->vdIndex, blk, &n)) {
				advfs_extent_give(vol, blk, n);
				continue;
			}
			n = advfs_sbm_chunk(blk, n);
			r = kmalloc(sizeof(*r), GFP_NOFS | __GFP_NOFAIL);
			r->vol = vol;
			r->start = blk;
			r->count = n;
			list_add_tail(&r->list, runs);
		}
	}
	return pages;
}

/* Free what advfs_drop_blocks() has collected. Nothing on disk may refer to
 * the blocks any more. */
static void advfs_free_runs(struct inode *inode, struct list_head *runs)
{
	int err = advfs_extent_free_runs(inode->i_sb, runs);

	if (err)
		pr_warn_ratelimited("inode %llu: not all blocks freed (%d)\n",
		    inode->i_sb->s_id, (unsigned long long)inode->i_ino, err);
}

static void advfs_forget_runs(struct list_head *runs)
{
	struct advfs_run *r, *next;

	list_for_each_entry_safe(r, next, runs, list)
		kfree(r);
	INIT_LIST_HEAD(runs);
}

/* Whether the transaction that writes the map can free all of the runs */
static bool advfs_runs_few(const struct list_head *runs)
{
	struct advfs_bits bits = {
		.max_runs = ADVFS_CLEAR_RUNS, .max_pages = ADVFS_CLEAR_PAGES,
	};
	const struct advfs_run *r;

	list_for_each_entry(r, runs, list)
		if (!advfs_bits_add(&bits, r->vol, r->start))
			return false;
	return true;
}

/* Every step looks at all mcells of the map. With more entries than this it
 * is better to lose blocks if there is a crash. */
#define ADVFS_STEP_XTNTS	(1U << 15)

/*
 * Pages first to end - 1 are to be taken out of the map, from the end on and
 * in steps that each fit into one transaction. Returns where the next step
 * starts. Called with xt_lock.
 */
static advfs_fob_t advfs_cut_from(struct advfs_inode_info *ii,
    advfs_fob_t first, advfs_fob_t end)
{
	struct advfs_bits bits = {
		.max_runs = ADVFS_CLEAR_RUNS, .max_pages = ADVFS_CLEAR_PAGES,
	};
	struct advfs_sb_info *sbi = ADVFS_SB(ii->vfs_inode.i_sb);
	const struct advfs_xt_map *map = advfs_xt_locked(ii);
	uint32_t i;

	if (!map || !map->count || map->count > ADVFS_STEP_XTNTS)
		return first;

	for (i = map->count - 1; i-- > 0; ) {
		const advfs_kern_extent_t *e = &map->e[i];
		advfs_fob_t from = max(e->bfPage, first);
		advfs_fob_t to = min(e[1].bfPage, end);

		if (e[1].bfPage <= first)
			break;
		while (advfs_blk_mapped(e->vdBlk) && from < to) {
			uint32_t n = advfs_sbm_last_chunk(e->vdBlk +
			    (from - e->bfPage), to - from);

			if (!advfs_bits_add(&bits, advfs_extent_volume(sbi,
			    e->vdIndex), e->vdBlk + (to - n - e->bfPage)))
				return to;
			to -= n;
		}
	}
	return first;
}

static int advfs_extent_replace(struct advfs_inode_info *ii,
    advfs_fob_t first, advfs_fob_t end, advfs_fob_t hole,
    struct advfs_xt_map **cut);

static int advfs_unused_settle(struct inode *inode);

/* The last step: give up the tag and the primary mcell, and the blocks in
 * runs */
static int advfs_delete_commit(struct inode *inode, struct list_head *runs)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_volume *vol = advfs_extent_volume(sbi, ii->primary_vd);
	struct advfs_ftx_handle handle;
	advfs_tag_t tag = ii->tag;
	int err;

	if (!vol)
		return -EUCLEAN;
	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		return err;
	err = advfs_tag_free(sb, &handle, &tag);
	if (!err)
		err = advfs_mcell_free(sb, &handle, vol, ii->primary_mcid,
		    tag.num);
	if (!err)
		err = advfs_extent_clear_runs(sbi, &handle, runs);
	if (err) {
		advfs_ftx_fail(sbi, &handle);
		return err;
	}
	return advfs_ftx_done(sbi, &handle, FTA_FS_REMOVE_V1, NULL, 0,
	    NULL, 0);
}

/*
 * Delete a file that has no links and no users any more. On disk it exists
 * until here, with a link count of 0. Recovery loads such files, so that the
 * rest of this is done after a crash.
 */
static int advfs_delete_inode(struct inode *inode)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_xt_map *cut;
	struct advfs_run *r;
	LIST_HEAD(runs);
	advfs_fob_t from;
	int err;

	if (S_ISDIR(inode->i_mode)) {
		err = advfs_log_settle_dirs(ADVFS_SB(inode->i_sb));
		if (err)
			return err;
	}

	/* What does not fit into the last transaction goes before it */
	do {
		bool last;

		mutex_lock(&ii->xt_lock);
		from = advfs_cut_from(ii, 0, ADVFS_FOB_END);
		err = advfs_extent_replace(ii, from, ADVFS_FOB_END, 0, &cut);
		if (cut)
			advfs_drop_blocks(inode, cut, from, ADVFS_FOB_END,
			    &runs);
		last = !from && !ii->xtra_vd && advfs_runs_few(&runs);
		mutex_unlock(&ii->xt_lock);
		kvfree(cut);
		if (err)
			return err;
		if (last)
			break;

		i_size_write(inode, min_t(loff_t, i_size_read(inode),
		    (loff_t)advfs_to_bytes(ADVFS_SB(inode->i_sb),
		    from)));
		err = advfs_store_inode_free(inode, &runs);
		if (err)
			return err;
		cond_resched();
	} while (from);

	mutex_lock(&ii->xt_lock);
	err = advfs_unused_settle(inode);
	mutex_unlock(&ii->xt_lock);
	if (!err)
		err = advfs_xattr_delete(inode);
	if (!err)
		err = advfs_delete_commit(inode, &runs);
	if (err == -EUCLEAN && !list_empty(&runs)) {
		/* The bitmap does not agree that these are its blocks. That
		 * must not keep the file. */
		LIST_HEAD(none);

		err = advfs_delete_commit(inode, &none);
		if (!err)
			advfs_free_runs(inode, &runs);
	} else if (!err) {
		list_for_each_entry(r, &runs, list)
			advfs_extent_release(r->vol, r->start, r->count);
	}
	advfs_forget_runs(&runs);
	return err;
}

static void advfs_map_saved(struct advfs_inode_info *ii);

void advfs_evict_inode(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct rb_node *node;

	truncate_inode_pages_final(&inode->i_data);
	advfs_uw_cut(inode, &ii->uw, 0);
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0)
	invalidate_inode_buffers(inode);
#endif

	if (!inode->i_nlink && !is_bad_inode(inode) &&
	    !advfs_is_shutdown(sb)) {
		int err = -EROFS;

		/* The last user of a deleted file can go away at any time,
		 * also while the filesystem is frozen */
		sb_start_intwrite(sb);
		/* Read-only: after an emergency remount */
		if (!sb_rdonly(sb)) {
			dquot_initialize(inode);
			err = advfs_delete_inode(inode);
			/* Also if the next mount has to do the rest: quota is
			 * off then */
			dquot_free_space_nodirty(inode,
			    inode_get_bytes(inode));
			dquot_free_inode(inode);
		}
		sb_end_intwrite(sb);
		if (err) {
			WRITE_ONCE(sbi->orphans, true);
			pr_warn_ratelimited("tag %u: not deleted (%d), the next mount tries again\n",
			    sb->s_id, ii->tag.num, err);
		}
	}

	dquot_drop(inode);
	advfs_dindex_drop(inode);

	/* Left over if the inode could not be written: not on disk either */
	while ((node = rb_first(&ii->pending))) {
		struct advfs_pending *p =
		    rb_entry(node, struct advfs_pending, node);
		struct advfs_volume *vol =
		    advfs_extent_volume(sbi, p->vd_index);

		if (vol)
			advfs_extent_give(vol, p->start, p->count);
		advfs_pending_free(ii, p);
	}

	advfs_map_saved(ii);
	/* Free dynamic extent array */
	kvfree(rcu_dereference_protected(ii->xt, true));
	RCU_INIT_POINTER(ii->xt, NULL);

	clear_inode(inode);
}

/* ------------------------------------------------------------------ */
/* Extent map changes                                                 */
/* ------------------------------------------------------------------ */

/* Add a run at the end of a map that is being built. A run that continues
 * the one before it needs no entry. */
static void advfs_xt_emit(struct advfs_xt_map *map, uint32_t *n,
    advfs_fob_t start, advfs_blk_t vdblk, uint32_t vd_index)
{
	if (*n) {
		const advfs_kern_extent_t *p = &map->e[*n - 1];

		if (!advfs_blk_mapped(vdblk)) {
			if (p->vdBlk == vdblk)
				return;
		} else if (advfs_blk_mapped(p->vdBlk) &&
		    p->vdIndex == vd_index &&
		    p->vdBlk + (start - p->bfPage) == vdblk) {
			return;
		}
	}
	map->e[*n].bfPage = start;
	map->e[*n].vdBlk = vdblk;
	map->e[*n].vdIndex = advfs_blk_mapped(vdblk) ? vd_index : 0;
	(*n)++;
}

/* The mcells that writing the map can take, if only the first entries of it, as
 * many as same says, are on disk. A chain mcell with one that has changed is
 * replaced, and all behind it, while the old ones are still in use. */
static uint32_t advfs_map_cells(struct advfs_sb_info *sbi,
    const struct advfs_xt_map *map, uint32_t same)
{
	uint32_t i, need;

	/* The primary mcell has room for the first piece */
	if (!map || !map->count || same >= map->count ||
	    (map->count <= ADVFS_BMT_XTNTS && map->e[0].vdIndex <= 1))
		return 0;
	need = (map->count - same) / (ADVFS_BMT_XTRA_XTNTS - 1) + 3;
	/* A mcell only has pieces of its own volume */
	for (i = max(same, 1U); sbi->max_vd_index > 1 && i + 1 < map->count;
	    i++)
		need += map->e[i].vdIndex != map->e[i - 1].vdIndex;
	return need;
}

/* How many entries stay if the map changes from page fob on */
static uint32_t advfs_map_keeps(const struct advfs_inode_info *ii,
    const struct advfs_xt_map *map, advfs_fob_t fob)
{
	uint32_t i;

	if (!map || ii->map_odd)
		return 0;
	i = advfs_xt_behind(map, fob);
	return min(ii->map_same, i ? i - 1 : 0);
}

/* Does the map have entries that advfs_xt_emit() would not make, or not start
 * at page 0? The first change then moves the entries behind them. */
static bool advfs_map_is_odd(const struct advfs_xt_map *map)
{
	uint32_t i;

	if (map->count && map->e[0].bfPage)
		return true;
	for (i = 0; i + 1 < map->count; i++) {
		const advfs_kern_extent_t *e = &map->e[i];

		if (e[1].bfPage <= e->bfPage)
			return true;
		if (i + 2 >= map->count)
			break;
		if (!advfs_blk_mapped(e[1].vdBlk) ?
		    e[1].vdBlk == e->vdBlk :
		    advfs_blk_mapped(e->vdBlk) &&
		    e[1].vdIndex == e->vdIndex &&
		    e->vdBlk + (e[1].bfPage - e->bfPage) ==
		    e[1].vdBlk)
			return true;
	}
	return false;
}

/* Called with xt_lock when the map has changed from page fob on */
static void advfs_map_changed(struct advfs_inode_info *ii, advfs_fob_t fob)
{
	struct advfs_sb_info *sbi = ADVFS_SB(ii->vfs_inode.i_sb);
	const struct advfs_xt_map *map = advfs_xt_locked(ii);
	uint32_t need;

	ii->map_same = advfs_map_keeps(ii, map, fob);
	need = advfs_map_cells(sbi, map, ii->map_same);
	atomic_add((int)need - (int)ii->map_need, &sbi->map_need);
	ii->map_need = need;
}

/* What another piece at page fob can add to map_need. It counts before the
 * piece takes its blocks. */
static uint32_t advfs_piece_need(struct advfs_inode_info *ii, advfs_fob_t fob)
{
	const struct advfs_xt_map *map = advfs_xt_locked(ii);
	uint32_t need = advfs_map_cells(ADVFS_SB(ii->vfs_inode.i_sb), map,
	    advfs_map_keeps(ii, map, fob));

	return ADVFS_PIECE_NEED + (need > ii->map_need ?
	    need - ii->map_need : 0);
}

/* The map on disk is the one in memory, or it does not matter any more */
static void advfs_map_saved(struct advfs_inode_info *ii)
{
	atomic_sub(ii->map_need, &ADVFS_SB(ii->vfs_inode.i_sb)->map_need);
	ii->map_need = 0;
	ii->map_same = UINT_MAX;
}

/*
 * Map pages from fob on, which are a hole or past the end of the map, to
 * vdblk. What lies between the end of the map and fob becomes a hole. Without an
 * entry for it, the run before it would seem to reach up to fob, over blocks
 * that are not this file's.
 */
static int advfs_extent_insert(struct advfs_inode_info *ii, advfs_fob_t fob,
    uint32_t pages, advfs_blk_t vdblk, uint32_t vd_index)
{
	struct advfs_xt_map *old = advfs_xt_locked(ii);
	uint32_t count = old ? old->count : 0;
	uint32_t n = 0, from = 0, i;
	advfs_fob_t end = 0;
	struct advfs_xt_map *map;
	bool done = false, plain = count && !ii->map_odd;

	/* The usual case: the last run gets longer */
	if (count >= 2) {
		const advfs_kern_extent_t *last = &old->e[count - 2];
		advfs_kern_extent_t *term = &old->e[count - 1];

		if (fob == term->bfPage && fob > last->bfPage &&
		    advfs_blk_mapped(last->vdBlk) &&
		    last->vdIndex == vd_index &&
		    last->vdBlk + (fob - last->bfPage) == vdblk) {
			WRITE_ONCE(term->bfPage, fob + pages);
			if (ii->map_same > count - 2)
				advfs_map_changed(ii, last->bfPage);
			return 0;
		}
	}

	/* At most a hole is split in two around the new run */
	map = kvmalloc(struct_size(map, e, (size_t)count + 3), GFP_NOFS);
	if (!map)
		return -ENOMEM;
	map->count = count + 3;

	if (count && old->e[0].bfPage) {
		end = old->e[0].bfPage;
		if (fob < end) {
			if (fob)
				advfs_xt_emit(map, &n, 0, ADVFS_BLK_NONE, 0);
			advfs_xt_emit(map, &n, fob, vdblk, vd_index);
			if (fob + pages < end)
				advfs_xt_emit(map, &n, fob + pages,
				    ADVFS_BLK_NONE, 0);
			done = true;
		} else {
			advfs_xt_emit(map, &n, 0, ADVFS_BLK_NONE, 0);
		}
	}

	/* A map in order only changes around the new run. All in front of the
	 * hole for it, or of the end of the map, stays. */
	if (plain) {
		i = advfs_xt_behind(old, fob);
		from = n = i ? i - 1 : 0;
		memcpy(map->e, old->e, n * sizeof(map->e[0]));
		end = old->e[n].bfPage;
	}

	for (i = from; i + 1 < count; i++) {
		const advfs_kern_extent_t *e = &old->e[i];
		advfs_fob_t start = e->bfPage;

		/* So does all behind the run that follows the hole, which can
		 * have become a part of the new one */
		if (plain && done && start > fob + pages) {
			memcpy(&map->e[n], e, (count - 1 - i) * sizeof(*e));
			n += count - 1 - i;
			end = old->e[count - 1].bfPage;
			break;
		}

		end = e[1].bfPage;
		if (end < start)
			goto corrupt;
		if (end == start)
			continue;
		if (fob < start || fob >= end) {
			advfs_xt_emit(map, &n, start, e->vdBlk, e->vdIndex);
			continue;
		}
		if (done || advfs_blk_mapped(e->vdBlk) || pages > end - fob)
			goto corrupt;
		if (fob > start)
			advfs_xt_emit(map, &n, start, e->vdBlk, 0);
		advfs_xt_emit(map, &n, fob, vdblk, vd_index);
		if (fob + pages < end)
			advfs_xt_emit(map, &n, fob + pages, e->vdBlk,
			    0);
		done = true;
	}

	if (!done) {
		if (fob > end)
			advfs_xt_emit(map, &n, end, ADVFS_BLK_NONE, 0);
		advfs_xt_emit(map, &n, fob, vdblk, vd_index);
		end = fob + pages;
	}

	map->e[n].bfPage = end;
	map->e[n].vdBlk = ADVFS_BLK_NONE;
	map->e[n].vdIndex = 0;
	map->count = n + 1;
	if (map->count > ADVFS_MAX_XTNTS) {
		kvfree(map);
		return -EFBIG;
	}

	rcu_assign_pointer(ii->xt, map);
	advfs_map_changed(ii, fob);
	ii->map_odd = false;
	if (old)
		kvfree_rcu(old, rcu);
	return 0;

corrupt:
	kvfree(map);
	return -EUCLEAN;
}

/*
 * Put a hole of the given length in the place of pages first to end - 1. What
 * is behind them moves by the difference, so this can cut the map off, make
 * a hole in it, or take a part out or put one in. *cut is the map from
 * before, for the caller to free, or NULL if there was nothing to do.
 */
static int advfs_extent_replace(struct advfs_inode_info *ii,
    advfs_fob_t first, advfs_fob_t end, advfs_fob_t hole,
    struct advfs_xt_map **cut)
{
	struct advfs_xt_map *old = advfs_xt_locked(ii);
	advfs_fob_t old_end;
	uint32_t n = 0, i;
	struct advfs_xt_map *map;

	*cut = NULL;
	if (!old || old->count < 2 || old->e[old->count - 1].bfPage <= first)
		return 0;
	old_end = old->e[old->count - 1].bfPage;

	/* Blocks behind the end of the file can move out of range */
	if (old_end > end && (uint64_t)first + hole + (old_end - end) >
	    ADVFS_FOB_DISK_MAX)
		return -EFBIG;

	/* At most a hole in front, one in the middle and a run split in two */
	map = kvmalloc(struct_size(map, e, (size_t)old->count + 3), GFP_NOFS);
	if (!map)
		return -ENOMEM;
	map->count = old->count + 3;

	if (old->e[0].bfPage && first)
		advfs_xt_emit(map, &n, 0, ADVFS_BLK_NONE, 0);
	for (i = 0; i + 1 < old->count && old->e[i].bfPage < first; i++)
		if (old->e[i + 1].bfPage > old->e[i].bfPage)
			advfs_xt_emit(map, &n, old->e[i].bfPage,
			    old->e[i].vdBlk, old->e[i].vdIndex);
	if (hole)
		advfs_xt_emit(map, &n, first, ADVFS_BLK_NONE, 0);
	for (i = 0; i + 1 < old->count; i++) {
		const advfs_kern_extent_t *e = &old->e[i];
		advfs_fob_t start = max(e->bfPage, end);
		advfs_blk_t vdblk = e->vdBlk;

		if (e[1].bfPage <= start)
			continue;
		if (advfs_blk_mapped(vdblk))
			vdblk += start - e->bfPage;
		advfs_xt_emit(map, &n, first + hole + (start - end), vdblk,
		    e->vdIndex);
	}

	end = first + hole + (old_end > end ? old_end - end : 0);
	/* No hole at the end */
	if (n && !advfs_blk_mapped(map->e[n - 1].vdBlk))
		end = map->e[--n].bfPage;

	map->e[n].bfPage = n ? end : 0;
	map->e[n].vdBlk = ADVFS_BLK_NONE;
	map->e[n].vdIndex = 0;
	map->count = n + 1;
	if (map->count > ADVFS_MAX_XTNTS) {
		kvfree(map);
		return -EFBIG;
	}

	rcu_assign_pointer(ii->xt, map);
	advfs_map_changed(ii, first);
	/* The start is as it was, the rest is in order */
	ii->map_odd = map->e[0].bfPage != 0;
	/* After the map: who sees the new number sees the new map */
	smp_store_release(&ii->xt_gen, ii->xt_gen + 1);
	*cut = old;
	return 0;
}

/* The file is not longer than size any more. What it gets behind that from now
 * on has to go to the disk again before its size does. */
void advfs_size_cut(struct inode *inode, loff_t size)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);

	mutex_lock(&ii->xt_lock);
	advfs_uw_cut(inode, &ii->uw, size);
	ii->size_cuts++;
	mutex_unlock(&ii->xt_lock);
}

/*
 * advfs_extent_replace() for the pages of a file, and free the blocks that
 * were in there, in the transaction that writes the map. If it cannot be
 * written they stay allocated, for fsck to find, and the file has changed in
 * memory. Many blocks are freed in several steps, of which a crash can leave
 * the first ones: pages are taken out from the end on. *done says whether the
 * map in memory has all of the change.
 *
 * Called with the inode lock and the invalidate lock, with no direct I/O
 * going on and nothing of the changed part in the page cache.
 */
int advfs_replace_pages(struct inode *inode, advfs_fob_t first,
    advfs_fob_t end, advfs_fob_t hole, loff_t size, bool *done)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	/* If nothing moves this can be done in steps */
	bool moves = end == ADVFS_FOB_END ? hole : hole != end - first;
	struct advfs_xt_map *cut;
	advfs_fob_t from;
	int err;

	do {
		uint64_t pages = 0;
		LIST_HEAD(runs);

		mutex_lock(&ii->xt_lock);
		from = moves ? first : advfs_cut_from(ii, first, end);
		if (!moves && end != ADVFS_FOB_END)
			hole = end - from;
		err = advfs_extent_replace(ii, from, end, hole, &cut);
		if (cut)
			pages = advfs_drop_blocks(inode, cut, from, end,
			    &runs);
		/* With the map, for a writer of the inode that waits for
		 * xt_lock */
		if (!err) {
			i_size_write(inode, size);
			advfs_uw_cut(inode, &ii->uw, size);
			ii->size_cuts++;
		}
		mutex_unlock(&ii->xt_lock);
		*done = !err;
		if (err)
			return err;

		dquot_free_space_nodirty(inode,
		    advfs_to_bytes(ADVFS_SB(inode->i_sb), pages));
		mark_inode_dirty(inode);

		/* Pages that have moved must not be written to in their new
		 * place while the map on disk has them in the old one */
		if (!list_empty(&runs) || (cut && moves))
			err = advfs_store_inode_free(inode, &runs);
		if (cut)
			kvfree_rcu(cut, rcu);
		/* An old image without attributes in the mcell: nothing is
		 * stored */
		if (err == -ENODATA)
			err = 0;
		if (end != ADVFS_FOB_END)
			end = from;
		cond_resched();
	} while (!err && from > first);

	return err;
}

/*
 * Make a regular file shorter and free what is behind the new end.
 *
 * Called with the inode lock and with no direct I/O going on. That cannot be
 * waited for in here: it may need a page of this file as its buffer, and the
 * fault for that waits for the invalidate lock.
 */
int advfs_shrink(struct inode *inode, loff_t size)
{
	advfs_fob_t first = advfs_to_blks_up(ADVFS_SB(inode->i_sb), size);
	bool done;
	int err;

	/* Keeps reads from putting pages behind the new end into the page
	 * cache, from blocks that are about to be another file's. */
	filemap_invalidate_lock(inode->i_mapping);
	truncate_setsize(inode, size);
	advfs_size_cut(inode, size);
	ADVFS_I(inode)->tail_clear = false;
	err = advfs_replace_pages(inode, first, ADVFS_FOB_END, 0, size,
	    &done);
	/* Without memory for the new map the blocks stay in the file. They
	 * are cleared if it grows over them. */
	if (!done) {
		mark_inode_dirty(inode);
		err = 0;
	}
	filemap_invalidate_unlock(inode->i_mapping);
	return err;
}

/* Pages fob to fob + pages - 1, which all have blocks, have been copied to
 * vdblk on volume vd_index. *old is the map from before, for the caller to
 * free. */
static int advfs_extent_remap(struct advfs_inode_info *ii, advfs_fob_t fob,
    uint32_t pages, advfs_blk_t vdblk, uint32_t vd_index,
    struct advfs_xt_map **was)
{
	struct advfs_xt_map *old = advfs_xt_locked(ii);
	struct advfs_xt_map *map;
	uint32_t n = 0, i;

	/* At most one extent becomes three */
	map = kvmalloc(struct_size(map, e, (size_t)old->count + 2), GFP_NOFS);
	if (!map)
		return -ENOMEM;
	map->count = old->count + 2;

	for (i = 0; i + 1 < old->count; i++) {
		const advfs_kern_extent_t *e = &old->e[i];
		advfs_fob_t start = e->bfPage, end = e[1].bfPage;

		if (end <= start)
			continue;
		if (end <= fob || start >= fob + pages) {
			advfs_xt_emit(map, &n, start, e->vdBlk, e->vdIndex);
			continue;
		}
		if (fob > start)
			advfs_xt_emit(map, &n, start, e->vdBlk, e->vdIndex);
		if (fob >= start)
			advfs_xt_emit(map, &n, fob, vdblk, vd_index);
		if (fob + pages < end)
			advfs_xt_emit(map, &n, fob + pages,
			    e->vdBlk + (fob + pages - start), e->vdIndex);
	}
	map->e[n] = old->e[old->count - 1];
	map->count = n + 1;
	if (map->count > ADVFS_MAX_XTNTS) {
		kvfree(map);
		return -EFBIG;
	}

	rcu_assign_pointer(ii->xt, map);
	/* All of it: the moves go through the map from the start */
	advfs_map_changed(ii, 0);
	/* The start is as it was, the rest is in order */
	ii->map_odd = map->e[0].bfPage != 0;
	smp_store_release(&ii->xt_gen, ii->xt_gen + 1);
	*was = old;
	return 0;
}

#define ADVFS_COPY_BYTES	(256 << 10)	/* in one bio */
#define ADVFS_ZERO_WRITE	(64 << 10)	/* bytes, see advfs_zero_new() */

/* Copy blocks from one volume to another, past the buffer cache: what that
 * has for the blocks of a file can be from an earlier use of them. */
static int advfs_copy_blocks(struct advfs_sb_info *sbi,
    struct advfs_volume *src, advfs_blk_t from,
    struct advfs_volume *dst, advfs_blk_t to, uint32_t count)
{
	size_t len = advfs_to_bytes(sbi, count), off;
	struct page *pages[ADVFS_COPY_BYTES / PAGE_SIZE + 1];
	uint32_t n = DIV_ROUND_UP(len, PAGE_SIZE), i;
	int err = 0, dir;

	for (i = 0; i < n; i++) {
		pages[i] = alloc_page(GFP_NOFS);
		if (!pages[i]) {
			n = i;
			err = -ENOMEM;
		}
	}
	for (dir = 0; dir < 2 && !err; dir++) {
		struct advfs_volume *vol = dir ? dst : src;
		struct bio *bio;

		bio = bio_alloc(vol->bdev, n, dir ? REQ_OP_WRITE : REQ_OP_READ,
		    GFP_NOFS);
		bio->bi_iter.bi_sector = advfs_to_sectors(sbi,
		    dir ? to : from);
		for (i = 0, off = 0; i < n; i++, off += PAGE_SIZE)
			__bio_add_page(bio, pages[i],
			    min_t(size_t, PAGE_SIZE, len - off), 0);
		err = submit_bio_wait(bio);
		bio_put(bio);
	}
	for (i = 0; i < n; i++)
		__free_page(pages[i]);
	return err;
}

/* Move up to max pages that are in one piece on src. Returns how many, 0 if
 * there is nothing on src. Called with xt_lock. */
static int advfs_move_piece(struct inode *inode, struct advfs_volume *src,
    uint32_t max, struct list_head *runs)
{
	struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	const struct advfs_xt_map *map = advfs_xt_locked(ii);
	uint32_t count, need, i;
	advfs_fob_t fob;
	advfs_blk_t from, to;
	struct advfs_volume *dst;
	struct advfs_xt_map *was;
	int waits = ADVFS_FREED_TRIES;
	int err;

	for (i = 0; map && i + 1 < map->count; i++)
		if (advfs_blk_mapped(map->e[i].vdBlk) &&
		    map->e[i].vdIndex == src->vd_index)
			break;
	if (!map || i + 1 >= map->count)
		return 0;
	fob = map->e[i].bfPage;
	from = map->e[i].vdBlk;
	count = min3(map->e[i + 1].bfPage - fob, (advfs_fob_t)max,
	    (advfs_fob_t)advfs_to_blks(sbi, ADVFS_COPY_BYTES));

	need = advfs_piece_need(ii, 0);
	atomic_add(need, &sbi->map_need);

	/* If possible next to what is in front of it */
	do {
		dst = advfs_alloc_pick_volume(sbi, i && advfs_blk_mapped(
		    map->e[i - 1].vdBlk) ? map->e[i - 1].vdIndex : 0,
		    count);
	} while (IS_ERR(dst) && advfs_log_get_freed(sbi, NULL, &waits));
	err = IS_ERR(dst) ? PTR_ERR(dst) : dst == src ? -ENOSPC : 0;
	if (err)
		goto out;
	while ((err = advfs_extent_take(dst, count, false, &to)) == -ENOSPC &&
	    (count > 1 || advfs_log_get_freed(sbi, dst, &waits)))
		count = max(count / 2, 1U);
	if (err)
		goto out;

	advfs_clean_aliases(sbi, dst->bdev, to, count);
	err = advfs_copy_blocks(sbi, src, from, dst, to, count);
	if (!err)
		err = advfs_extent_remap(ii, fob, count, to, dst->vd_index,
		    &was);
	if (err) {
		advfs_extent_give(dst, to, count);
		goto out;
	}
	advfs_pending_add(ii, dst->vd_index, to, count);
	advfs_drop_blocks(inode, was, fob, fob + count, runs);
	kvfree_rcu(was, rcu);
out:
	atomic_sub(need, &sbi->map_need);
	return err ? err : count;
}

/* Bytes that move in one go, before the inode is written */
#define ADVFS_MOVE_BATCH	(8 << 20)

/*
 * Move blocks of a file from src to other volumes, as many as *budget says,
 * which goes down by what was moved, or all of them if budget is NULL. Also
 * the mcells of the extent map if src is being emptied. The blocks on src are
 * free when the map without them is on disk. Called with a reference and no
 * locks.
 */
int advfs_move_blocks(struct inode *inode, struct advfs_volume *src,
    uint32_t *budget)
{
	const struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	const struct advfs_xt_map *map;
	bool data = false, drain;
	uint32_t i;
	int err = 0;

	drain = READ_ONCE(src->state) == ADVFS_VDS_DRAINING;

	inode_lock(inode);
	mutex_lock(&ii->xt_lock);
	map = advfs_xt_locked(ii);
	for (i = 0; map && i + 1 < map->count && !data; i++)
		data = advfs_blk_mapped(map->e[i].vdBlk) &&
		    map->e[i].vdIndex == src->vd_index;
	/* Only the first mcell is known here */
	drain = drain && ii->xtra_vd;
	ii->map_leaves = drain;
	mutex_unlock(&ii->xt_lock);

	/* Directories are on volume 1 and stay there, for the replay of the
	 * log. Swap goes to the blocks that the file had when it was turned
	 * on. */
	if (data && !S_ISREG(inode->i_mode) && !S_ISLNK(inode->i_mode)) {
		err = budget ? 0 : -EBUSY;
		goto out;
	}
	if (data && IS_SWAPFILE(inode)) {
		err = budget ? 0 : -ETXTBSY;
		goto out;
	}

	/* No I/O to the old blocks, and none that is still to come: with
	 * nothing in the page cache, reads and write faults have to take the
	 * invalidate lock first */
	if (data) {
		inode_dio_wait(inode);
		filemap_invalidate_lock(inode->i_mapping);
		err = filemap_write_and_wait(inode->i_mapping);
		if (!err)
			truncate_pagecache(inode, 0);
	}
	while (data && !err && (!budget || *budget)) {
		uint32_t done = 0;
		LIST_HEAD(runs);
		int n = 0, ret;

		mutex_lock(&ii->xt_lock);
		while (done < advfs_to_blks(sbi, ADVFS_MOVE_BATCH) &&
		    (!budget || *budget)) {
			n = advfs_move_piece(inode, src,
			    budget ? *budget : UINT_MAX, &runs);
			if (n <= 0)
				break;
			done += n;
			if (budget)
				*budget -= n;
		}
		mutex_unlock(&ii->xt_lock);

		if (done) {
			/* The copies have to be on disk before the map */
			mark_inode_dirty(inode);
			ret = advfs_log_sync(ADVFS_SB(inode->i_sb));
			if (!ret)
				ret = advfs_store_inode_free(inode, &runs);
			advfs_forget_runs(&runs);
			err = ret;
		}
		if (n < 0 && !err)
			err = n;
		if (n <= 0)
			break;
		if (fatal_signal_pending(current))
			err = -EINTR;
		cond_resched();
	}
	if (data)
		filemap_invalidate_unlock(inode->i_mapping);
	if (drain && !err)
		err = advfs_store_inode(inode);
out:
	if (drain) {
		mutex_lock(&ii->xt_lock);
		ii->map_leaves = false;
		mutex_unlock(&ii->xt_lock);
	}
	inode_unlock(inode);
	return err == -ENODATA ? -EOPNOTSUPP : err;
}

/* What defragmentation puts in one piece at most, in bytes */
#define ADVFS_DEFRAG_MAX	(64 << 20)

/*
 * From page *first on, find two or more extents without a hole between them,
 * no more than max pages. Returns how many extents, the place of the first one
 * in the map in *at, and the pages in *first and *end. 0 if there are none
 * before page last. Called with xt_lock.
 */
static uint32_t advfs_defrag_find(const struct advfs_xt_map *map, uint32_t *at,
    advfs_fob_t *first, advfs_fob_t *end, advfs_fob_t last,
    advfs_fob_t max)
{
	uint32_t i, j;

	if (!map)
		return 0;
	i = advfs_xt_behind(map, *first);
	for (i = i ? i - 1 : 0; i + 1 < map->count; i++) {
		advfs_fob_t start = map->e[i].bfPage;

		if (start >= last)
			break;
		for (j = i; j + 1 < map->count && map->e[j].bfPage < last &&
		    advfs_blk_mapped(map->e[j].vdBlk) &&
		    map->e[j + 1].bfPage - start <= max; j++)
			;
		if (j < i + 2)
			continue;
		*at = i;
		*first = start;
		*end = map->e[j].bfPage;
		/* A map from a damaged disk can have entries for no pages */
		if (*end - *first < 2)
			continue;
		return j - i;
	}
	return 0;
}

/*
 * Copy pages first to *end - 1, which are the n extents from entry i of the map
 * on, to one piece, or as many of them from the first on as there is a piece
 * for. That changes *end. -ENOSPC if it is not even two. Called with xt_lock.
 */
static int advfs_defrag_run(struct inode *inode, uint32_t i, advfs_fob_t first,
    advfs_fob_t *end, uint32_t n, struct list_head *runs)
{
	struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	const struct advfs_xt_map *map = advfs_xt_locked(ii);
	uint32_t count = *end - first;
	struct advfs_volume *dst;
	struct advfs_xt_map *was;
	uint32_t need, part;
	advfs_fob_t fob;
	advfs_blk_t to;
	int err;

	need = advfs_piece_need(ii, 0);
	atomic_add(need, &sbi->map_need);

	for (;;) {
		dst = advfs_alloc_pick_volume(sbi, map->e[i].vdIndex, count);
		err = IS_ERR(dst) ? PTR_ERR(dst) :
		    advfs_extent_take(dst, count, false, &to);
		if (err != -ENOSPC || n <= 2)
			break;
		n--;
		count = map->e[i + n].bfPage - first;
		if (!count)
			break;
	}
	if (err)
		goto out;

	advfs_clean_aliases(sbi, dst->bdev, to, count);
	for (fob = first; fob < first + count && !err; fob += part) {
		const advfs_kern_extent_t *e;
		struct advfs_volume *src;

		while (map->e[i + 1].bfPage <= fob)
			i++;
		e = &map->e[i];
		part = min3(e[1].bfPage - fob, first + count - fob,
		    (advfs_fob_t)advfs_to_blks(sbi, ADVFS_COPY_BYTES));
		src = advfs_extent_volume(sbi, e->vdIndex);
		err = src ? advfs_copy_blocks(sbi, src, e->vdBlk + (fob - e->bfPage),
		    dst, to + (fob - first), part) : -EUCLEAN;
		cond_resched();
	}
	if (!err)
		err = advfs_extent_remap(ii, first, count, to, dst->vd_index,
		    &was);
	if (err) {
		advfs_extent_give(dst, to, count);
		goto out;
	}
	advfs_pending_add(ii, dst->vd_index, to, count);
	advfs_drop_blocks(inode, was, first, first + count, runs);
	kvfree_rcu(was, rcu);
	*end = first + count;
out:
	atomic_sub(need, &sbi->map_need);
	return err;
}

/*
 * Put the extents of a file between pages first and last - 1 together, where
 * there is no hole between them and the free space has a piece that is large
 * enough. Others can use the file between two pieces. *moved is the number of
 * pages that have been copied. The times do not change.
 */
int advfs_defrag(struct inode *inode, advfs_fob_t first, advfs_fob_t last,
    uint64_t *moved)
{
	const struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct address_space *mapping = inode->i_mapping;
	int err = 0;

	*moved = 0;
	while (!err) {
		advfs_fob_t start, end;
		uint32_t at, n;
		LIST_HEAD(runs);

		if (fatal_signal_pending(current))
			return -EINTR;
		if (advfs_is_shutdown(inode->i_sb))
			return -EIO;

		inode_lock(inode);
		if (IS_SWAPFILE(inode)) {
			inode_unlock(inode);
			return -ETXTBSY;
		}
		/* As in advfs_move_blocks(). Without writes and faults the map
		 * stays as it is until xt_lock is taken again. */
		inode_dio_wait(inode);
		filemap_invalidate_lock(mapping);

		start = first;
		mutex_lock(&ii->xt_lock);
		n = advfs_defrag_find(advfs_xt_locked(ii), &at, &start, &end,
		    last, advfs_to_blks(sbi, ADVFS_DEFRAG_MAX));
		mutex_unlock(&ii->xt_lock);
		if (!n) {
			filemap_invalidate_unlock(mapping);
			inode_unlock(inode);
			break;
		}

		err = filemap_write_and_wait_range(mapping,
		    advfs_to_bytes(sbi, start), advfs_to_bytes(sbi, end) - 1);
		if (!err)
			err = invalidate_inode_pages2_range(mapping,
			    advfs_to_bytes(sbi, start) >> PAGE_SHIFT,
			    (advfs_to_bytes(sbi, end) - 1) >> PAGE_SHIFT);
		if (!err) {
			first = end;
			mutex_lock(&ii->xt_lock);
			err = advfs_defrag_run(inode, at, start, &first, n,
			    &runs);
			mutex_unlock(&ii->xt_lock);
			if (!err) {
				*moved += first - start;
				/* The copies have to be on disk before the
				 * map */
				mark_inode_dirty(inode);
				err = advfs_log_sync(ADVFS_SB(inode->i_sb));
				if (!err)
					err = advfs_store_inode_free(inode,
					    &runs);
				advfs_forget_runs(&runs);
			} else if (err == -ENOSPC) {
				/* Smaller ones can still find a place */
				err = 0;
			}
		}
		filemap_invalidate_unlock(mapping);
		inode_unlock(inode);
		cond_resched();
	}
	return err == -ENODATA ? -EOPNOTSUPP : err;
}

/* Where page fob of the file is. -ENOENT for a hole. */
int advfs_map_page(struct inode *inode, advfs_fob_t fob,
    struct advfs_volume **vol_out, advfs_blk_t *vdblk_out)
{
	const advfs_kern_extent_t *kxt;
	uint32_t vd_index = 0;

	rcu_read_lock();
	kxt = advfs_kern_extent_lookup(rcu_dereference(ADVFS_I(inode)->xt),
	    fob);
	if (kxt) {
		*vdblk_out = kxt->vdBlk + (fob - kxt->bfPage);
		vd_index = kxt->vdIndex;
	}
	rcu_read_unlock();
	if (!kxt)
		return -ENOENT;

	*vol_out = advfs_extent_volume(ADVFS_SB(inode->i_sb), vd_index);
	return *vol_out ? 0 : -EUCLEAN;
}

/*
 * Clear blocks before a file refers to them. The devices have a command for
 * it, but for a few blocks that takes many of them much longer than a write.
 * What is behind a sparse image gets blocks from a write, as it does from the
 * data that mostly comes next. A device that has been made read-only is left
 * to the command, which looks.
 */
static int advfs_zero_new(struct advfs_sb_info *sbi, struct block_device *bdev,
    advfs_blk_t vdblk, uint32_t count)
{
	sector_t sector = advfs_to_sectors(sbi, vdblk);
	size_t len = advfs_to_bytes(sbi, count);
	struct bio *bio;
	int err;

	if (len > ADVFS_ZERO_WRITE || bdev_read_only(bdev))
		return blkdev_issue_zeroout(bdev, sector, len >> SECTOR_SHIFT,
		    GFP_NOFS, 0);

	bio = bio_alloc(bdev, DIV_ROUND_UP(len, PAGE_SIZE),
	    REQ_OP_WRITE | REQ_SYNC, GFP_NOFS);
	bio->bi_iter.bi_sector = sector;
	for (; len; len -= min_t(size_t, len, PAGE_SIZE))
		__bio_add_page(bio, ZERO_PAGE(0),
		    min_t(size_t, len, PAGE_SIZE), 0);
	err = submit_bio_wait(bio);
	bio_put(bio);
	return err;
}

/*
 * Give page fob of the file a block, unless it has one, and up to want - 1
 * pages after it, as far as the hole goes and as there is free space in one
 * piece. The blocks come from vol, or from the volume with the most free
 * space if vol is NULL.
 *
 * The block is AdvFS-page sized, larger than what a write to one page cache
 * page covers. With zero set it is cleared on disk before the file refers to
 * it, so that the rest does not show what was in the block before.
 *
 * Returns the number of pages that got a block, 0 if fob had one. May be
 * called with a folio of the file locked.
 */
int advfs_extent_fill(struct inode *inode, advfs_fob_t fob, uint64_t want,
    struct advfs_volume *vol, bool zero)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	const struct advfs_xt_map *map;
	bool pick = !vol;
	uint32_t count, near = 0, need, i, n;
	advfs_blk_t vdblk;
	int tries = 2, waits = ADVFS_FREED_TRIES;
	int err;

	/* Held from the lookup to the insert: page faults come here without
	 * the inode lock, and two blocks for one page would lose one. */
	mutex_lock(&ii->xt_lock);
	map = advfs_xt_locked(ii);
	if (advfs_kern_extent_lookup(map, fob)) {
		mutex_unlock(&ii->xt_lock);
		return 0;
	}
	need = advfs_piece_need(ii, fob);
	atomic_add(need, &sbi->map_need);
	count = clamp_t(uint64_t, want, 1,
	    advfs_to_blks(sbi, ADVFS_FILL_BYTES));
	i = map ? advfs_xt_behind(map, fob) : 0;
	for (n = i; n > 0 && !near; n--)
		if (advfs_blk_mapped(map->e[n - 1].vdBlk))
			near = map->e[n - 1].vdIndex;
	for (; map && i + 1 < map->count; i++) {
		if (advfs_blk_mapped(map->e[i].vdBlk)) {
			count = min_t(advfs_fob_t, count,
			    map->e[i].bfPage - fob);
			break;
		}
	}

	/* Smaller pieces if there is no free one of that size. The chosen
	 * volume can fill up before the allocation: try twice */
	for (;;) {
		if (pick)
			vol = advfs_alloc_pick_volume(sbi, near, count);
		err = IS_ERR(vol) ? PTR_ERR(vol) :
		    advfs_extent_take(vol, count, false,
		    &vdblk);
		if (err != -ENOSPC)
			break;
		if (count > 1 && !IS_ERR(vol))
			count /= 2;
		else if (!advfs_log_get_freed(sbi, pick ? NULL : vol,
		    &waits) && (IS_ERR(vol) || !pick || !--tries))
			break;
	}
	if (err)
		goto out;

	/* As much as the owner may have, but the blocks are in one piece */
	for (n = count; ; count /= 2) {
		err = dquot_alloc_space_nodirty(inode,
		    advfs_to_bytes(sbi, count));
		if (err != -EDQUOT || count == 1)
			break;
	}
	if (err) {
		advfs_extent_give(vol, vdblk, n);
		goto out;
	}
	if (count < n)
		advfs_extent_give(vol, vdblk + count, n - count);

	/* If the block held metadata before, buffers for it can still be
	 * dirty and would be written over the file's data later. */
	advfs_clean_aliases(sbi, vol->bdev, vdblk, count);

	if (zero)
		err = advfs_zero_new(sbi, vol->bdev, vdblk, count);
	if (!err)
		err = advfs_extent_insert(ii, fob, count, vdblk,
		    vol->vd_index);
	if (err) {
		advfs_extent_give(vol, vdblk, count);
		dquot_free_space_nodirty(inode, advfs_to_bytes(sbi, count));
	} else {
		advfs_pending_add(ii, vol->vd_index, vdblk, count);
	}
out:
	atomic_sub(need, &sbi->map_need);
	mutex_unlock(&ii->xt_lock);

	if (!err) {
		mark_inode_dirty(inode);
		return count;
	}
	if (err == -EUCLEAN)
		advfs_corrupt(sb, "tag %u: extent map is not in order\n",
		    ii->tag.num);
	return err;
}

/* ------------------------------------------------------------------ */
/* write_inode — persist VFS inode metadata to on-disk BMTR_FS_STAT   */
/*                                                                    */
/* Called by VFS writeback when inode is dirty (mark_inode_dirty).     */
/* Reads BMT page, updates BMTR_FS_STAT record, writes page back.    */
/* NOT crash-safe: pre-journal (Phase 2.3 wraps in transaction).      */
/* ------------------------------------------------------------------ */

/*
 * FTA_FS_UPDATE_V1 agent callbacks — registered in advfs_fill_super.
 */
/*
 * Recovery helper: find mcell for a given tag_num via tag dir lookup.
 * Uses io.read (no FTX — called at mount-time recovery).
 */
static int
recovery_find_mcell(struct advfs_sb_info *sbi, uint32_t tag_num,
    advfs_mcell_id_t *mcid_out)
{
	uint32_t slot = tag_num % ADVFS_TD_TAGS_PG;
	advfs_tdir_pg_t *tdir;
	int rc;

	tdir = kmalloc(sizeof(*tdir), GFP_KERNEL);
	if (!tdir)
		return -ENOMEM;

	rc = advfs_tagdir_get(sbi, tag_num / ADVFS_TD_TAGS_PG, tdir);
	if (rc) {
		kfree(tdir);
		return rc;
	}

	/* A free slot has no mcell: bfMCId is the free list link there */
	rc = (tdir->tMapA[slot].u.inuse.seqNo & ADVFS_TD_IN_USE) ?
	    0 : -ENOENT;
	*mcid_out = tdir->tMapA[slot].u.inuse.bfMCId;
	if (mcid_out->cell >= ADVFS_BSPG_CELLS)
		rc = -ENOENT;
	kfree(tdir);
	return rc;
}

/*
 * Recovery helper: read BMT page, find and return pointer to BMTR_FS_STAT
 * record for the given mcell. Caller must kfree bmt.
 */
static advfs_fs_stat_t *
recovery_find_fstat(struct advfs_sb_info *sbi, advfs_mcell_id_t mcid,
    advfs_bmt_page_t **bmt_out)
{
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	const advfs_mcell_rec_t *stat_hdr;
	int rc;

	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return NULL;

	rc = advfs_bmt_get(advfs_vol1(sbi), mcid.page, bmt);
	if (rc) {
		kfree(bmt);
		return NULL;
	}

	if (mcid.cell >= ADVFS_BSPG_CELLS) {
		kfree(bmt);
		return NULL;
	}

	mc = &bmt->bsMCA[mcid.cell];
	stat_hdr = advfs_mcell_find_rec(mc, ADVFS_BMTR_FS_STAT);
	if (!stat_hdr ||
	    stat_hdr->bCnt < sizeof(advfs_mcell_rec_t) +
	    sizeof(advfs_fs_stat_t)) {
		kfree(bmt);
		return NULL;
	}

	*bmt_out = bmt;
	return (advfs_fs_stat_t *)((advfs_mcell_rec_t *)stat_hdr + 1);
}

int fta_fs_update_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_stat_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_mcell_id_t mcid;
	advfs_bmt_page_t *bmt;
	advfs_fs_stat_t *fst;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	err = recovery_find_mcell(sbi, r->tag_num, &mcid);
	if (err)
		return 0; /* tag not allocated — expected no-op */

	fst = recovery_find_fstat(sbi, mcid, &bmt);
	if (!fst)
		return 0;

	/* Apply new values (idempotent) */
	fst->advfs_st_size = ADVFS_W64(r->new_size);
	fst->advfs_st_mode = ADVFS_W32(r->new_mode);
	fst->advfs_st_nlink = ADVFS_W32(r->new_nlink);

	err = advfs_bmt_put(advfs_vol1(sbi), mcid.page, bmt);
	kfree(bmt);
	return err;
}

int fta_fs_update_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_stat_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_mcell_id_t mcid;
	advfs_bmt_page_t *bmt;
	advfs_fs_stat_t *fst;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	err = recovery_find_mcell(sbi, r->tag_num, &mcid);
	if (err)
		return 0;

	fst = recovery_find_fstat(sbi, mcid, &bmt);
	if (!fst)
		return 0;

	/* Restore old values (idempotent) */
	fst->advfs_st_size = ADVFS_W64(r->old_size);
	fst->advfs_st_mode = ADVFS_W32(r->old_mode);
	fst->advfs_st_nlink = ADVFS_W32(r->old_nlink);

	err = advfs_bmt_put(advfs_vol1(sbi), mcid.page, bmt);
	kfree(bmt);
	return err;
}

/*
 * FTA_BS_XTNT_UPD_REC_V1 agent callbacks.
 */
int fta_xtnt_upd_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_xtnt_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_mcell_id_t mcid;
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	const advfs_mcell_rec_t *xhdr;
	advfs_extent_rec_t *xr;
	uint32_t xi;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	err = recovery_find_mcell(sbi, r->tag_num, &mcid);
	if (err)
		return 0;

	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;

	err = advfs_bmt_get(advfs_vol1(sbi), mcid.page, bmt);
	if (err) {
		kfree(bmt);
		return 0;
	}

	mc = &bmt->bsMCA[mcid.cell];
	xhdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
	if (!xhdr || xhdr->bCnt < sizeof(*xhdr) + sizeof(*xr)) {
		kfree(bmt);
		return 0;
	}

	xr = (advfs_extent_rec_t *)((advfs_mcell_rec_t *)xhdr + 1);
	xr->firstXtnt.xCnt = ADVFS_W16(r->new_xcnt);
	for (xi = 0; xi < r->new_xcnt && xi < ADVFS_BMT_XTNTS; xi++) {
		xr->firstXtnt.bsXA[xi].bfPage =
		    ADVFS_W32(r->new_xt[xi].bfPage);
		xr->firstXtnt.bsXA[xi].vdBlk =
		    ADVFS_W32(r->new_xt[xi].vdBlk);
	}

	err = advfs_bmt_put(advfs_vol1(sbi), mcid.page, bmt);
	kfree(bmt);
	return err;
}

int fta_xtnt_upd_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_xtnt_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_mcell_id_t mcid;
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	const advfs_mcell_rec_t *xhdr;
	advfs_extent_rec_t *xr;
	uint32_t xi;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	err = recovery_find_mcell(sbi, r->tag_num, &mcid);
	if (err)
		return 0;

	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;

	err = advfs_bmt_get(advfs_vol1(sbi), mcid.page, bmt);
	if (err) {
		kfree(bmt);
		return 0;
	}

	mc = &bmt->bsMCA[mcid.cell];
	xhdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
	if (!xhdr || xhdr->bCnt < sizeof(*xhdr) + sizeof(*xr)) {
		kfree(bmt);
		return 0;
	}

	xr = (advfs_extent_rec_t *)((advfs_mcell_rec_t *)xhdr + 1);
	xr->firstXtnt.xCnt = ADVFS_W16(r->old_xcnt);
	for (xi = 0; xi < r->old_xcnt && xi < ADVFS_BMT_XTNTS; xi++) {
		xr->firstXtnt.bsXA[xi].bfPage =
		    ADVFS_W32(r->old_xt[xi].bfPage);
		xr->firstXtnt.bsXA[xi].vdBlk =
		    ADVFS_W32(r->old_xt[xi].vdBlk);
	}

	err = advfs_bmt_put(advfs_vol1(sbi), mcid.page, bmt);
	kfree(bmt);
	return err;
}

/*
 * FTA_BS_XTNT_DEL_REC (agent 19) — overflow extent mcell redo/undo.
 *
 * Phase 3.5: the overflow write passes NULL payload to ftx_done. The
 * pinned buffer_head carries the actual data. Recovery relies on the
 * WAL guarantee (log flushed before buffer writeback). These callbacks
 * are no-ops because there's no record data to replay — the page
 * either reached disk (redo unnecessary) or didn't (undo unnecessary
 * because the chain link in the primary wasn't committed either).
 *
 * RECOVERY GAP (review #3): if log commit succeeds but buffer
 * writeback doesn't complete, the chain link in BSR_XTNTS points to
 * an overflow mcell with uninitialized BSR_XTRA_XTNTS content.
 * Recovery has no redo data (NULL payload) to reconstruct it.
 * Phase 4 adds proper BSR_XTRA_XTNTS redo records with extent data.
 */
int fta_xtnt_overflow_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	return 0;
}

int fta_xtnt_overflow_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	return 0;
}



/*
 * The BSR_XTRA_XTNTS record of a mcell and the number of entries in it.
 * NULL if there is none or if it is too short for the count it states.
 */
const advfs_xtra_xt_t *
advfs_xtra_rec(const advfs_mcell_t *mc, uint32_t *cnt)
{
	const advfs_mcell_rec_t *xhdr;
	const advfs_xtra_xt_t *xtra;
	uint32_t n, room;

	xhdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTRA_XTNTS);
	if (!xhdr || xhdr->bCnt < sizeof(*xhdr) +
	    offsetof(advfs_xtra_xt_t, bsXA))
		return NULL;

	xtra = (const advfs_xtra_xt_t *)(xhdr + 1);
	n = ADVFS_R16(xtra->xCnt);
	room = (xhdr->bCnt - sizeof(*xhdr) -
	    offsetof(advfs_xtra_xt_t, bsXA)) / sizeof(xtra->bsXA[0]);
	if (n > ADVFS_BMT_XTRA_XTNTS || n > room)
		return NULL;

	*cnt = n;
	return xtra;
}

/* Read the BMT page of a chain mcell into bmt and return the mcell */
static const advfs_mcell_t *
advfs_xtra_read(struct advfs_sb_info *sbi, const struct advfs_cell_ref *c,
    advfs_bmt_page_t *bmt, int *err)
{
	struct advfs_volume *vol = advfs_extent_volume(sbi, c->vd);

	*err = !vol || c->id.cell >= ADVFS_BSPG_CELLS ? -EUCLEAN :
	    advfs_bmt_get(vol, c->id.page, bmt);
	return *err ? NULL : &bmt->bsMCA[c->id.cell];
}

/* The mcell that follows mc in a chain; a volume index of 0 means "same" */
static struct advfs_cell_ref
advfs_xtra_next(const advfs_mcell_t *mc, const struct advfs_cell_ref *c)
{
	struct advfs_cell_ref next;
	uint32_t vd = ADVFS_R16(mc->nextVdIndex);

	next.vd = vd ? vd : c->vd;
	next.id = mc->nextMCId;
	return next;
}

/* Look for page in n map entries. True once the entry behind it shows up;
 * *hit is then the extent it is in. */
static bool advfs_xtnt_scan(const advfs_extent_t *x, uint32_t n, uint32_t vd,
    uint32_t page, advfs_kern_extent_t *hit)
{
	uint32_t i;

	for (i = 0; i < n; i++) {
		if (ADVFS_R32(x[i].bfPage) > page)
			return true;
		hit->bfPage = ADVFS_R32(x[i].bfPage);
		hit->vdBlk = advfs_blk_from_disk(ADVFS_R32(x[i].vdBlk));
		hit->vdIndex = vd;
	}
	return false;
}

/*
 * Where page of a file is, from the mcells on disk. For journal replay, which
 * runs before there are inodes. mc is the primary mcell, from volume vd.
 */
int advfs_mcell_map_page(struct advfs_sb_info *sbi, const advfs_mcell_t *mc,
    uint32_t vd, uint32_t page, struct advfs_volume **vol_out,
    advfs_blk_t *vdblk_out)
{
	advfs_kern_extent_t hit = { .vdBlk = ADVFS_BLK_NONE };
	uint32_t tag_num = mc->tag.num;
	const advfs_mcell_rec_t *xhdr;
	const advfs_extent_rec_t *xr;
	struct advfs_cell_ref cur;
	advfs_bmt_page_t *bmt;
	uint32_t cnt, depth = 0;
	bool found;
	int err = 0;

	xhdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
	if (!xhdr || xhdr->bCnt < sizeof(*xhdr) + sizeof(*xr))
		return -EUCLEAN;
	xr = (const advfs_extent_rec_t *)(xhdr + 1);
	cnt = ADVFS_R16(xr->firstXtnt.xCnt);
	if (cnt > ADVFS_BMT_XTNTS)
		return -EUCLEAN;
	found = advfs_xtnt_scan((const advfs_extent_t *)xr->firstXtnt.bsXA,
	    cnt, vd, page, &hit);

	cur.vd = ADVFS_R32(xr->chainVdIndex);
	if (!cur.vd)
		cur.vd = vd;
	cur.id = xr->chainMCId;

	bmt = kmalloc(sizeof(*bmt), GFP_NOFS);
	if (!bmt)
		return -ENOMEM;
	while (!found) {
		const advfs_xtra_xt_t *xtra;

		if (!advfs_cell_set(&cur) || depth++ >= ADVFS_MAX_CHAIN_DEPTH) {
			err = -EUCLEAN;
			break;
		}
		mc = advfs_xtra_read(sbi, &cur, bmt, &err);
		if (!mc)
			break;
		xtra = mc->tag.num == tag_num ? advfs_xtra_rec(mc, &cnt) : NULL;
		if (!xtra) {
			err = -EUCLEAN;
			break;
		}
		found = advfs_xtnt_scan((const advfs_extent_t *)xtra->bsXA,
		    cnt, cur.vd, page, &hit);
		cur = advfs_xtra_next(mc, &cur);
	}
	kfree(bmt);
	if (err)
		return err;

	if (!advfs_blk_mapped(hit.vdBlk))
		return -EUCLEAN;
	*vol_out = advfs_extent_volume(sbi, hit.vdIndex);
	*vdblk_out = hit.vdBlk + (page - hit.bfPage);
	if (!*vol_out || ((*vol_out)->vd_blk_cnt &&
	    *vdblk_out >= (*vol_out)->vd_blk_cnt))
		return -EUCLEAN;
	return 0;
}

/* Make the record area of a chain mcell one BSR_XTRA_XTNTS record */
void advfs_xtra_fill(advfs_mcell_t *mc, const advfs_kern_extent_t *xt,
    uint32_t n)
{
	advfs_mcell_rec_t hdr;
	advfs_xtra_xt_t *xtra;
	uint32_t i;

	memset(mc->bsMR0, 0, ADVFS_BSC_R_SZ);
	hdr.bCnt = sizeof(advfs_mcell_rec_t) + sizeof(advfs_xtra_xt_t);
	hdr.type = ADVFS_BSR_XTRA_XTNTS;
	hdr.version = 0;
	memcpy(mc->bsMR0, &hdr, sizeof(hdr));
	xtra = (advfs_xtra_xt_t *)(mc->bsMR0 + sizeof(hdr));
	xtra->blksPerPage = ADVFS_PGSZ_IN_BLKS;
	xtra->xCnt = ADVFS_W16(n);
	for (i = 0; i < n; i++) {
		xtra->bsXA[i].bfPage =
		    ADVFS_W32(advfs_fob_to_disk(xt[i].bfPage));
		xtra->bsXA[i].vdBlk =
		    ADVFS_W32(advfs_blk_to_disk(xt[i].vdBlk));
	}
}

/* The time stamps of the record count in microseconds */
void advfs_stat_times(advfs_fs_stat_t *fst, struct timespec64 atime,
    struct timespec64 mtime, struct timespec64 ctime)
{
	fst->advfs_st_atime  = ADVFS_W64(atime.tv_sec);
	fst->advfs_st_uatime = ADVFS_W32((uint32_t)(atime.tv_nsec / 1000));
	fst->advfs_st_mtime  = ADVFS_W64(mtime.tv_sec);
	fst->advfs_st_umtime = ADVFS_W32((uint32_t)(mtime.tv_nsec / 1000));
	fst->advfs_st_ctime  = ADVFS_W64(ctime.tv_sec);
	fst->advfs_st_uctime = ADVFS_W32((uint32_t)(ctime.tv_nsec / 1000));
}

/* Everything but the size */
static void advfs_stat_fill(struct inode *inode, advfs_fs_stat_t *fst)
{
	advfs_tag_t parent;

	fst->advfs_st_mode  = ADVFS_W32(inode->i_mode);
	fst->advfs_st_uid   = ADVFS_W32(i_uid_read(inode));
	fst->advfs_st_gid   = ADVFS_W32(i_gid_read(inode));
	fst->advfs_st_nlink = ADVFS_W32(inode->i_nlink);
	fst->advfs_st_flags = ADVFS_W32(READ_ONCE(ADVFS_I(inode)->bsd_flags));
	parent = inode->i_nlink ? ADVFS_I(inode)->dir_tag : (advfs_tag_t){ };
	fst->dir_tag.num = ADVFS_W32(parent.num);
	fst->dir_tag.seq = ADVFS_W32(parent.seq);
	advfs_stat_times(fst, inode_get_atime(inode), inode_get_mtime(inode),
	    inode_get_ctime(inode));
}

/* The BMTR_FS_STAT of a mcell, or NULL */
static advfs_fs_stat_t *advfs_stat_rec(advfs_mcell_t *mc)
{
	const advfs_mcell_rec_t *hdr;

	hdr = advfs_mcell_find_rec(mc, ADVFS_BMTR_FS_STAT);
	if (!hdr || hdr->bCnt < sizeof(*hdr) + sizeof(advfs_fs_stat_t))
		return NULL;
	return (advfs_fs_stat_t *)((advfs_mcell_rec_t *)hdr + 1);
}

/*
 * Write the attributes of the inode in the transaction of parent, so that a
 * link count and the names it counts change on disk together. The size stays
 * as it is there: it must not get ahead of the extent map, which cannot be
 * written from here, because xt_lock comes before the transaction.
 */
int advfs_log_attr(struct inode *inode, struct advfs_ftx_handle *parent)
{
	struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_ftx_handle child;
	struct advfs_volume *vol;
	struct buffer_head *bh;
	advfs_bmt_page_t *bmt;
	advfs_fs_stat_t *fst;
	int err;

	vol = advfs_extent_volume(sbi, ii->primary_vd);
	if (!vol || ii->primary_mcid.cell >= ADVFS_BSPG_CELLS)
		return -EUCLEAN;

	bmt = advfs_bmt_pin(sbi, parent, vol, ii->primary_mcid.page, &bh);
	if (IS_ERR(bmt))
		return PTR_ERR(bmt);

	/* Old images have files without attributes */
	fst = advfs_stat_rec(&bmt->bsMCA[ii->primary_mcid.cell]);
	if (!fst)
		return 0;
	advfs_stat_fill(inode, fst);
	advfs_ftx_mark_dirty(parent, bh);

	err = advfs_ftx_start(sbi, parent, &child);
	if (err)
		return err;
	return advfs_ftx_done_cell(sbi, &child, vol,
	    FTA_BS_BMT_PUT_REC_V1, ii->primary_mcid.page, bmt, ii->primary_mcid.cell);
}

/*
 * How many of the entries xt[0..count) fit a mcell on volume vd that has room
 * for max. An extent is on the volume of the mcell that lists it: there is no
 * other place on disk that says where it is. Holes can be anywhere.
 */
static uint32_t advfs_xt_fit(const advfs_kern_extent_t *xt, uint32_t count,
    uint32_t max, uint32_t vd)
{
	uint32_t n;

	for (n = 0; n < min(count, max); n++)
		if (advfs_blk_mapped(xt[n].vdBlk) && xt[n].vdIndex != vd)
			break;
	return n;
}

/* Is any of the entries more than a hole? */
static bool advfs_xt_mapped(const advfs_kern_extent_t *xt, uint32_t count)
{
	uint32_t i;

	for (i = 0; i < count; i++)
		if (advfs_blk_mapped(xt[i].vdBlk))
			return true;
	return false;
}

/* The volume for a mcell that starts with these entries */
static uint32_t advfs_xt_vd(const advfs_kern_extent_t *xt, uint32_t count)
{
	uint32_t i;

	for (i = 0; i < min_t(uint32_t, count, ADVFS_BMT_XTRA_XTNTS); i++)
		if (advfs_blk_mapped(xt[i].vdBlk))
			return xt[i].vdIndex;
	return 1;
}

/* Mcells that xt[0..count) needs. If start is given it gets the first entry
 * of each. */
static uint32_t advfs_xt_cells(const advfs_kern_extent_t *xt, uint32_t count,
    uint32_t *start)
{
	uint32_t pos = 0, n = 0;

	while (pos < count) {
		if (start)
			start[n] = pos;
		n++;
		pos += advfs_xt_fit(xt + pos, count - pos,
		    ADVFS_BMT_XTRA_XTNTS,
		    advfs_xt_vd(xt + pos, count - pos));
	}
	return n;
}

/* The size that the file can have on disk now */
static loff_t advfs_disk_size(struct inode *inode)
{
	loff_t size = i_size_read(inode);

	lockdep_assert_held(&ADVFS_I(inode)->xt_lock);
	return S_ISREG(inode->i_mode) ?
	    min(size, ADVFS_I(inode)->uw.safe_size) : size;
}

/* The extent record of a primary mcell, or NULL */
static advfs_extent_rec_t *advfs_primary_xr(advfs_mcell_t *mc)
{
	advfs_mcell_rec_t *xhdr;

	xhdr = (advfs_mcell_rec_t *)advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
	if (!xhdr || xhdr->bCnt < sizeof(*xhdr) + sizeof(advfs_extent_rec_t))
		return NULL;
	return (advfs_extent_rec_t *)(xhdr + 1);
}

/*
 * Note in the primary mcell which chain of BSR_XTRA_XTNTS mcells belongs to
 * the file but is not part of its map: one that is being made, or one that was
 * replaced. A crash can come between the transactions for it. The next mount
 * then frees what the note names. Versions that do not know it, and fsck, take
 * these mcells for ones without an owner.
 */
static void advfs_note_unused(advfs_extent_rec_t *xr,
    const struct advfs_cell_ref *c)
{
	memset(&xr->delRst, 0, sizeof(xr->delRst));
	if (advfs_cell_set(c)) {
		xr->delRst.mcid = c->id;
		xr->delRst.vdIndex = ADVFS_W16(c->vd);
	}
}

static struct advfs_cell_ref advfs_noted_unused(const advfs_extent_rec_t *xr)
{
	struct advfs_cell_ref c = { ADVFS_R16(xr->delRst.vdIndex),
	    xr->delRst.mcid };

	if (!c.vd)
		memset(&c, 0, sizeof(c));
	return c;
}

/*
 * Put the inode attributes and the first ADVFS_BMT_XTNTS map entries into
 * the primary mcell, the head of the mcell chain if chain is given, and the
 * chain that the file does not use.
 * -ENODATA: the mcell has no BMTR_FS_STAT, so there is nothing to persist.
 */
static int advfs_primary_fill(struct inode *inode, advfs_mcell_t *mc,
    const struct advfs_cell_ref *chain, const struct advfs_cell_ref *unused)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	advfs_extent_rec_t *xr;
	advfs_fs_stat_t *fst;

	fst = advfs_stat_rec(mc);
	if (!fst)
		return -ENODATA;
	fst->advfs_st_size = ADVFS_W64(advfs_disk_size(inode));
	advfs_stat_fill(inode, fst);

	xr = advfs_primary_xr(mc);
	if (xr) {
		const struct advfs_xt_map *map = advfs_xt_locked(ii);
		uint32_t n = map ? advfs_xt_fit(map->e, map->count,
		    ADVFS_BMT_XTNTS, ii->primary_vd) : 0;
		uint32_t xi;

		xr->firstXtnt.xCnt = ADVFS_W16(n);
		for (xi = 0; xi < n; xi++) {
			xr->firstXtnt.bsXA[xi].bfPage =
			    ADVFS_W32(advfs_fob_to_disk(map->e[xi].bfPage));
			xr->firstXtnt.bsXA[xi].vdBlk =
			    ADVFS_W32(advfs_blk_to_disk(map->e[xi].vdBlk));
		}
		if (chain) {
			xr->chainVdIndex = ADVFS_W32(chain->vd);
			xr->chainMCId = chain->id;
		}
		advfs_note_unused(xr, unused);
	} else if (chain || advfs_cell_set(unused)) {
		return -EUCLEAN;
	}
	return 0;
}

/* What the map in memory needs beyond the mcell chain that is on disk */
struct advfs_xtra_plan {
	struct advfs_cell_ref	tail;	/* last mcell that stays, if any */
	struct advfs_cell_ref	stale;	/* first mcell that is dropped */
	bool			rewrite; /* tail gets entries from pos on */
	uint32_t		pos;	/* first map entry not on disk as is */
	uint32_t		depth;	/* mcells that stay */
};

/*
 * Compare the mcell chain with xt[0..count). Mcells take as many entries as
 * they have on disk, which need not be ADVFS_BMT_XTRA_XTNTS. A map that has
 * grown at its end only needs the last mcell rewritten. If it has changed
 * further up, a new chain replaces the old one from the first mcell on that
 * is different.
 */
static int advfs_xtra_plan(struct inode *inode, const advfs_kern_extent_t *xt,
    uint32_t count, struct advfs_xtra_plan *plan)
{
	struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_cell_ref cur = { ii->xtra_vd, ii->xtra_mcid };
	advfs_bmt_page_t *bmt;
	uint32_t depth = 0;
	int err = 0;

	memset(plan, 0, sizeof(*plan));
	plan->pos = advfs_xt_fit(xt, count, ADVFS_BMT_XTNTS, ii->primary_vd);
	if (!advfs_cell_set(&cur))
		return 0;

	bmt = kmalloc(sizeof(*bmt), GFP_NOFS);
	if (!bmt)
		return -ENOMEM;

	for (;;) {
		const advfs_mcell_t *mc;
		const advfs_xtra_xt_t *xtra;
		struct advfs_cell_ref next;
		uint32_t n, i, fit;

		if (depth++ >= ADVFS_MAX_CHAIN_DEPTH) {
			err = -EUCLEAN;
			break;
		}
		mc = advfs_xtra_read(sbi, &cur, bmt, &err);
		if (!mc)
			break;
		xtra = advfs_xtra_rec(mc, &n);
		if (!xtra || mc->tag.num != ii->tag.num) {
			err = -EUCLEAN;
			break;
		}
		next = advfs_xtra_next(mc, &cur);

		/* On a volume that is being emptied a mcell stays until its
		 * extents have moved. Going earlier would take other mcells
		 * for a file that only has new times, say, and there may be
		 * none. */
		fit = advfs_xt_fit(xt + plan->pos, count - plan->pos,
		    ADVFS_BMT_XTRA_XTNTS, cur.vd);
		if (ii->map_leaves && READ_ONCE(advfs_extent_volume(sbi,
		    cur.vd)->state) != ADVFS_VDS_ACTIVE &&
		    !advfs_xt_mapped(xt + plan->pos, fit))
			fit = 0;
		for (i = 0; i < min(n, fit); i++) {
			if (ADVFS_R32(xtra->bsXA[i].bfPage) !=
			    xt[plan->pos + i].bfPage ||
			    ADVFS_R32(xtra->bsXA[i].vdBlk) !=
			    advfs_blk_to_disk(xt[plan->pos + i].vdBlk))
				break;
		}

		if (!fit || (i < n && advfs_cell_set(&next))) {
			plan->stale = cur;
			break;
		}
		plan->tail = cur;
		plan->depth = depth;
		if (i < n || (!advfs_cell_set(&next) && n < fit)) {
			/* The rewrite takes the whole record area */
			if ((const uint8_t *)xtra != mc->bsMR0 +
			    sizeof(advfs_mcell_rec_t) ||
			    advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS) ||
			    advfs_mcell_find_rec(mc, ADVFS_BMTR_FS_STAT))
				err = -EOPNOTSUPP;
			plan->rewrite = true;
			break;
		}
		plan->pos += n;
		if (!advfs_cell_set(&next))
			break;
		cur = next;
	}

	kfree(bmt);
	return err;
}

/* Write in the transaction of parent which chain the file does not use */
static int advfs_unused_log(struct inode *inode,
    struct advfs_ftx_handle *parent, const struct advfs_cell_ref *c)
{
	struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_ftx_handle child;
	struct advfs_volume *vol;
	advfs_extent_rec_t *xr;
	struct buffer_head *bh;
	advfs_bmt_page_t *bmt;
	int err;

	vol = advfs_extent_volume(sbi, ii->primary_vd);
	if (!vol || ii->primary_mcid.cell >= ADVFS_BSPG_CELLS)
		return -EUCLEAN;
	bmt = advfs_bmt_pin(sbi, parent, vol, ii->primary_mcid.page, &bh);
	if (IS_ERR(bmt))
		return PTR_ERR(bmt);
	xr = advfs_primary_xr(&bmt->bsMCA[ii->primary_mcid.cell]);
	if (!xr)
		return -EUCLEAN;
	advfs_note_unused(xr, c);
	advfs_ftx_mark_dirty(parent, bh);

	err = advfs_ftx_start(sbi, parent, &child);
	if (err)
		return err;
	return advfs_ftx_done_cell(sbi, &child, vol, FTA_BS_BMT_PUT_REC_V1,
	    ii->primary_mcid.page, bmt, ii->primary_mcid.cell);
}

/* Is the mcell part of an extent map of this file? */
static bool advfs_xtra_ours(const advfs_mcell_t *mc, advfs_tag_t tag)
{
	uint32_t cnt;

	return mc->tag.num == tag.num && mc->tag.seq == tag.seq &&
	    advfs_xtra_rec(mc, &cnt);
}

/*
 * Free the chain that the file does not use. The note about it moves on in the
 * same transactions, so a crash or an error leaves the rest of the chain for
 * the next try. What is not a mcell of the file ends it, and so does damage:
 * the rest is for fsck then, and the next change of the file drops the note.
 */
static int advfs_unused_free(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_cell_ref cur = ii->unused;
	advfs_bmt_page_t *bmt;
	int err = 0;

	lockdep_assert_held(&ii->xt_lock);
	if (!advfs_cell_set(&cur))
		return 0;
	bmt = kmalloc(sizeof(*bmt), GFP_NOFS);
	if (!bmt)
		return -ENOMEM;

	/* Each mcell is free after its turn, so a loop ends as well */
	while (!err && advfs_cell_set(&cur)) {
		struct advfs_ftx_handle handle;
		uint32_t n;

		err = advfs_ftx_start(sbi, FTX_NILH, &handle);
		if (err)
			break;

		/* A few mcells per transaction: each one can pin a page */
		for (n = 0; n < FTX_MAX_PINS / 2 && !err &&
		    advfs_cell_set(&cur); n++) {
			const advfs_mcell_t *mc;
			int rerr;

			mc = advfs_xtra_read(sbi, &cur, bmt, &rerr);
			if (rerr == -ENOMEM) {
				err = rerr;
				break;
			}
			if (!mc || !advfs_xtra_ours(mc, ii->tag)) {
				pr_warn_ratelimited("tag %u: unused extent mcell %u/%u on volume %u is not one of this file, left to fsck\n",
				    sb->s_id, ii->tag.num, cur.id.page,
				    cur.id.cell, cur.vd);
				memset(&cur, 0, sizeof(cur));
				break;
			}
			err = advfs_mcell_free(sb, &handle,
			    advfs_extent_volume(sbi, cur.vd), cur.id,
			    ii->tag.num);
			cur = advfs_xtra_next(mc, &cur);
		}

		if (!err)
			err = advfs_unused_log(inode, &handle, &cur);
		if (err) {
			advfs_ftx_fail(sbi, &handle);
			break;
		}
		err = advfs_ftx_done(sbi, &handle, FTA_FS_REMOVE_V1,
		    NULL, 0, NULL, 0);
		if (!err)
			ii->unused = cur;
	}
	kfree(bmt);
	if (err == -EUCLEAN) {
		pr_warn_ratelimited("tag %u: unused extent mcells left to fsck\n",
		    sb->s_id, ii->tag.num);
		memset(&ii->unused, 0, sizeof(ii->unused));
		err = 0;
	}
	return err;
}

static int advfs_cell_key_cmp(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return x < y ? -1 : x > y;
}

static uint64_t advfs_cell_key(const struct advfs_cell_ref *c)
{
	return (uint64_t)c->vd << 32 | (uint32_t)c->id.page << 5 | c->id.cell;
}

/* The mcells of the map of the file, at most max of them, in order */
static int advfs_xtra_keys(struct inode *inode, uint64_t *key, uint32_t max,
    uint32_t *n)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_cell_ref cur = { ii->xtra_vd, ii->xtra_mcid };
	advfs_bmt_page_t *bmt;
	int err = 0;

	bmt = kmalloc(sizeof(*bmt), GFP_NOFS);
	if (!bmt)
		return -ENOMEM;
	for (*n = 0; *n < max && advfs_cell_set(&cur); ) {
		const advfs_mcell_t *mc = advfs_xtra_read(
		    ADVFS_SB(inode->i_sb), &cur, bmt, &err);

		if (!mc)
			break;
		key[(*n)++] = advfs_cell_key(&cur);
		cur = advfs_xtra_next(mc, &cur);
	}
	kfree(bmt);
	sort(key, *n, sizeof(*key), advfs_cell_key_cmp, NULL);
	return err;
}

/* Can the chain that the note names have a mcell of the map in it? */
static int advfs_unused_in_map(struct inode *inode, bool *used)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_cell_ref cur = ii->unused;
	advfs_bmt_page_t *bmt = NULL;
	uint32_t n = 0, depth;
	uint64_t *key;
	int err;

	key = kvmalloc_array(ADVFS_MAX_CHAIN_DEPTH, sizeof(*key), GFP_NOFS);
	bmt = kmalloc(sizeof(*bmt), GFP_NOFS);
	err = key && bmt ? advfs_xtra_keys(inode, key, ADVFS_MAX_CHAIN_DEPTH,
	    &n) : -ENOMEM;

	for (depth = 0, *used = false; !err && !*used &&
	    depth < ADVFS_MAX_CHAIN_DEPTH && advfs_cell_set(&cur); depth++) {
		uint64_t k = advfs_cell_key(&cur);
		const advfs_mcell_t *mc;

		if (bsearch(&k, key, n, sizeof(*key), advfs_cell_key_cmp)) {
			*used = true;
			break;
		}
		/* advfs_unused_free() stops there, too */
		mc = advfs_xtra_read(ADVFS_SB(inode->i_sb), &cur, bmt, &err);
		if (err == -EUCLEAN || (mc && !advfs_xtra_ours(mc, ii->tag))) {
			err = 0;
			break;
		}
		if (!mc) {
			/* The next read can work. Nobody knows what is behind
			 * it, but the file must not depend on that. */
			if (err != -ENOMEM) {
				pr_warn_ratelimited("tag %u: unused extent mcell %u/%u on volume %u cannot be read, left to fsck\n",
				    inode->i_sb->s_id,
				    ii->tag.num, cur.id.page, cur.id.cell,
				    cur.vd);
				*used = true;
				err = 0;
			}
			break;
		}
		cur = advfs_xtra_next(mc, &cur);
	}
	kfree(bmt);
	kvfree(key);
	return err;
}

/*
 * Free what a note from before the file was loaded names. A version that does
 * not know such notes can have written to the volume since, or fsck: the mcells
 * can be in use again, also in the map of this file. Then only the note goes.
 */
static int advfs_unused_settle(struct inode *inode)
{
	struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	const struct advfs_cell_ref none = { 0 };
	struct advfs_ftx_handle handle;
	bool used;
	int err;

	lockdep_assert_held(&ADVFS_I(inode)->xt_lock);
	if (!advfs_cell_set(&ADVFS_I(inode)->unused))
		return 0;
	err = advfs_unused_in_map(inode, &used);
	if (err)
		return err;
	if (!used)
		return advfs_unused_free(inode);

	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		return err;
	err = advfs_unused_log(inode, &handle, &none);
	if (err) {
		advfs_ftx_fail(sbi, &handle);
		return err;
	}
	err = advfs_ftx_done(sbi, &handle, FTA_BS_BMT_PUT_REC_V1, NULL, 0,
	    NULL, 0);
	if (!err)
		ADVFS_I(inode)->unused = none;
	return err;
}

/*
 * Free the first mcells of the chain at *from, as children of parent. The
 * rest is for advfs_unused_free(), and also what is wrong with it.
 */
static int advfs_xtra_free_some(struct super_block *sb,
    struct advfs_ftx_handle *parent, struct advfs_cell_ref *from,
    advfs_tag_t tag)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_bmt_page_t *bmt;
	int err = 0;
	uint32_t n;

	if (!advfs_cell_set(from))
		return 0;
	bmt = kmalloc(sizeof(*bmt), GFP_NOFS);
	if (!bmt)
		return 0;

	for (n = 0; n < ADVFS_CLEAR_CELLS && advfs_cell_set(from); n++) {
		const advfs_mcell_t *mc;
		int rerr;

		mc = advfs_xtra_read(sbi, from, bmt, &rerr);
		if (!mc || !advfs_xtra_ours(mc, tag))
			break;
		err = advfs_mcell_free(sb, parent,
		    advfs_extent_volume(sbi, from->vd), from->id, tag.num);
		if (err)
			break;
		*from = advfs_xtra_next(mc, from);
	}
	kfree(bmt);
	return err;
}

/*
 * Allocate one mcell for xt[0..count), which fit into it, and put it in front
 * of the chain at *head, in the transaction of parent.
 */
static int advfs_xtra_new(struct super_block *sb,
    struct advfs_ftx_handle *parent, struct advfs_volume *vol, advfs_tag_t tag,
    const advfs_kern_extent_t *xt, uint32_t count, struct advfs_cell_ref *head)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle child;
	struct buffer_head *bh;
	advfs_bmt_page_t *bmt;
	advfs_mcell_id_t mcid;
	advfs_mcell_t *mc;
	int err;

	err = advfs_mcell_alloc_xtra(sb, parent, vol, tag, &mcid);
	if (err)
		return err;

	bmt = advfs_bmt_pin(sbi, parent, vol, mcid.page, &bh);
	if (IS_ERR(bmt))
		return PTR_ERR(bmt);

	mc = &bmt->bsMCA[mcid.cell];
	advfs_xtra_fill(mc, xt, count);
	if (advfs_cell_set(head)) {
		mc->nextVdIndex = ADVFS_W16(head->vd);
		mc->nextMCId = head->id;
	}
	advfs_ftx_mark_dirty(parent, bh);

	err = advfs_ftx_start(sbi, parent, &child);
	if (!err)
		err = advfs_ftx_done_cell(sbi, &child, vol,
		    FTA_BS_BMT_PUT_REC_V1, mcid.page, bmt, mcid.cell);
	if (err)
		return err;

	head->vd = vol->vd_index;
	head->id = mcid;
	return 0;
}

/*
 * Allocate mcells for xt[0..count) and chain them, the last one first, so
 * that every new mcell names its successor when it is written. The new chain
 * is not part of the map yet: a crash or an error leaves the file as it was,
 * with a note about the chain so far, ii->unused.
 */
static int advfs_xtra_grow(struct inode *inode, const advfs_kern_extent_t *xt,
    uint32_t count)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	uint32_t k = advfs_xt_cells(xt, count, NULL);
	uint32_t tries = ADVFS_ROOM_TRIES;
	uint32_t *first, end = count;
	int err = 0;

	if (!k)
		return 0;
	first = kvmalloc_array(k, sizeof(*first), GFP_NOFS);
	if (!first)
		return -ENOMEM;
	advfs_xt_cells(xt, count, first);

	while (k--) {
		uint32_t start = first[k];
		struct advfs_cell_ref next = ii->unused;
		struct advfs_ftx_handle handle;
		struct advfs_volume *vol;

		vol = advfs_extent_volume(sbi,
		    advfs_xt_vd(xt + start, end - start));
		err = vol ? advfs_make_mcell_room(sbi, vol) : -EUCLEAN;
		if (err)
			break;

		err = advfs_ftx_start(sbi, FTX_NILH, &handle);
		if (err)
			break;

		err = advfs_xtra_new(sb, &handle, vol, ii->tag, xt + start,
		    end - start, &next);
		if (!err)
			err = advfs_unused_log(inode, &handle, &next);
		if (err) {
			advfs_ftx_fail(sbi, &handle);
			if (err != -ENOSPC || !--tries)
				break;
			err = 0;
			k++;	/* this one again */
			continue;
		}

		err = advfs_ftx_done(sbi, &handle, FTA_BS_BMT_PUT_REC_V1,
		    NULL, 0, NULL, 0);
		if (err)
			break;
		ii->unused = next;
		end = start;
	}
	kvfree(first);
	return err;
}

/* The same in the transaction of parent, for at most ADVFS_NEW_CELLS mcells */
static int advfs_xtra_new_few(struct inode *inode,
    struct advfs_ftx_handle *parent, const advfs_kern_extent_t *xt,
    uint32_t count, struct advfs_cell_ref *head)
{
	struct super_block *sb = inode->i_sb;
	uint32_t first[ADVFS_NEW_CELLS], end = count;
	uint32_t k = advfs_xt_cells(xt, count, NULL);
	int err = 0;

	if (WARN_ON_ONCE(k > ADVFS_NEW_CELLS))
		return -EINVAL;
	advfs_xt_cells(xt, count, first);

	while (k-- && !err) {
		uint32_t start = first[k];
		struct advfs_volume *vol = advfs_extent_volume(ADVFS_SB(sb),
		    advfs_xt_vd(xt + start, end - start));

		err = vol ? advfs_xtra_new(sb, parent, vol,
		    ADVFS_I(inode)->tag, xt + start, end - start, head) :
		    -EUCLEAN;
		end = start;
	}
	return err;
}

/* Make sure that there is a mcell on each volume that the mcells for
 * xt[0..count) will be on. Others can still be faster. */
static int advfs_xtra_room(struct advfs_sb_info *sbi,
    const advfs_kern_extent_t *xt, uint32_t count)
{
	int err = 0;

	while (count && !err) {
		uint32_t vd = advfs_xt_vd(xt, count);
		uint32_t n = advfs_xt_fit(xt, count, ADVFS_BMT_XTRA_XTNTS, vd);
		struct advfs_volume *vol = advfs_extent_volume(sbi, vd);

		err = vol ? advfs_make_mcell_room(sbi, vol) : -EUCLEAN;
		xt += n;
		count -= n;
	}
	return err;
}

/*
 * One transaction for everything that makes the inode on disk the inode in
 * memory: the attributes and first map entries in the primary mcell, the
 * new entries of the last chain mcell, and the link to the mcells that
 * advfs_xtra_grow() prepared, which takes the place of the link to the ones
 * that are dropped. If they are few they are made here, for the nr_new entries
 * behind the first n. *grown is the first new one after that. The size never
 * gets ahead of the map.
 *
 * The bits of the nset runs in set are set and those of the runs in clear are
 * cleared, and the first mcells that are dropped are freed. The rest of them
 * is ii->unused then.
 */
static int advfs_inode_commit(struct inode *inode,
    const struct advfs_xtra_plan *plan, const advfs_kern_extent_t *xt,
    uint32_t n, uint32_t nr_new, struct advfs_cell_ref *grown,
    const struct advfs_run *set, uint32_t nset, struct list_head *clear)
{
	/* It can stay empty: then the chain ends where plan->stale was */
	struct advfs_cell_ref head = nr_new ? (struct advfs_cell_ref){ 0 } :
	    ADVFS_I(inode)->unused;
	struct advfs_cell_ref stale = plan->stale;
	bool relink = nr_new || advfs_cell_set(&head) ||
	    advfs_cell_set(&plan->stale);
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	bool has_tail = advfs_cell_set(&plan->tail);
	struct advfs_ftx_handle handle, child;
	struct advfs_volume *vol;
	struct buffer_head *bh;
	advfs_bmt_page_t *bmt;
	uint32_t i;
	int err;

	/* Its worst case, with a record for each run and mcell, two for a new
	 * one, and its own at the end */
	static_assert(ADVFS_NEW_CELLS + 2 + ADVFS_CLEAR_CELLS +
	    ADVFS_SET_PAGES + ADVFS_CLEAR_PAGES <= FTX_MAX_PINS);
	static_assert(2 * ADVFS_NEW_CELLS + 2 + ADVFS_CLEAR_CELLS +
	    ADVFS_SET_RUNS + ADVFS_CLEAR_RUNS + 1 <= FTX_MAX_RECORDS);

	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		return err;

	err = advfs_xtra_free_some(sb, &handle, &stale, ii->tag);
	if (err)
		goto fail;

	if (nr_new) {
		err = advfs_xtra_new_few(inode, &handle, xt + n, nr_new, &head);
		if (err)
			goto fail;
	}

	err = -EUCLEAN;
	vol = advfs_extent_volume(sbi, ii->primary_vd);
	if (!vol || ii->primary_mcid.cell >= ADVFS_BSPG_CELLS)
		goto fail;

	bmt = advfs_bmt_pin(sbi, &handle, vol, ii->primary_mcid.page, &bh);
	if (IS_ERR(bmt)) {
		err = PTR_ERR(bmt);
		goto fail;
	}

	err = advfs_primary_fill(inode, &bmt->bsMCA[ii->primary_mcid.cell],
	    relink && !has_tail ? &head : NULL, &stale);
	if (err)
		goto fail;
	advfs_ftx_mark_dirty(&handle, bh);

	err = advfs_ftx_start(sbi, &handle, &child);
	if (!err)
		err = advfs_ftx_done_cell(sbi, &child, vol,
		    FTA_BS_BMT_PUT_REC_V1, ii->primary_mcid.page, bmt, ii->primary_mcid.cell);
	if (err)
		goto fail;

	if (has_tail && (plan->rewrite || relink)) {
		struct advfs_cell_ref next;
		advfs_mcell_t *mc;
		uint32_t cnt;

		err = -EUCLEAN;
		vol = advfs_extent_volume(sbi, plan->tail.vd);
		if (!vol)
			goto fail;

		bmt = advfs_bmt_pin(sbi, &handle, vol, plan->tail.id.page,
		    &bh);
		if (IS_ERR(bmt)) {
			err = PTR_ERR(bmt);
			goto fail;
		}

		/* The mcell is still what advfs_xtra_plan() has seen */
		mc = &bmt->bsMCA[plan->tail.id.cell];
		next = advfs_xtra_next(mc, &plan->tail);
		if (mc->tag.num != ii->tag.num || !advfs_xtra_rec(mc, &cnt) ||
		    advfs_cell_set(&next) != advfs_cell_set(&plan->stale) ||
		    next.id.page != plan->stale.id.page ||
		    next.id.cell != plan->stale.id.cell) {
			err = -EUCLEAN;
			goto fail;
		}
		if (plan->rewrite)
			advfs_xtra_fill(mc, xt, n);
		if (relink) {
			mc->nextVdIndex = ADVFS_W16(head.vd);
			mc->nextMCId = head.id;
		}
		advfs_ftx_mark_dirty(&handle, bh);

		err = advfs_ftx_start(sbi, &handle, &child);
		if (!err)
			err = advfs_ftx_done_cell(sbi, &child, vol,
			    FTA_BS_BMT_PUT_REC_V1, plan->tail.id.page, bmt, plan->tail.id.cell);
		if (err)
			goto fail;
	}

	for (i = 0, err = 0; i < nset && !err; i++)
		err = advfs_extent_set_bits(sbi, &handle, set[i].vol,
		    set[i].start, set[i].count);
	if (!err && clear)
		err = advfs_extent_clear_runs(sbi, &handle, clear);
	if (err)
		goto fail;

	err = advfs_ftx_done(sbi, &handle, FTA_BS_BMT_PUT_REC_V1,
	    NULL, 0, NULL, 0);
	if (!err) {
		*grown = head;
		ii->unused = stale;
	}
	return err;

fail:
	advfs_ftx_fail(sbi, &handle);
	return err;
}

static void advfs_store_group(struct advfs_sb_info *sbi, bool *group)
{
	if (!*group)
		advfs_log_group_begin(sbi);
	*group = true;
}

/*
 * Write the inode and its extent map. -ENODATA if the mcell has no record for
 * the attributes; the map is not written then either.
 *
 * freed, if given, are the runs that the map in memory has lost. They are
 * freed, if possible in the same transaction, so that a crash does not lose
 * them. After an error they stay allocated. The list is empty afterwards.
 */
int advfs_store_inode_free(struct inode *inode, struct list_head *freed)
{
	struct list_head *clear = freed && advfs_runs_few(freed) ? freed : NULL;
	struct advfs_run *set = NULL;
	uint32_t nset = 0;
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_cell_ref grown = { 0 };
	struct advfs_xtra_plan plan;
	const struct advfs_xt_map *map;
	const advfs_kern_extent_t *xt;
	uint32_t count, n = 0, nr_new = 0, i;
	bool group = false;
	int err;

	/* C10 (ko): RO mount has io.write=NULL; VFS should not call
	 * write_inode, but guard defensively. */
	if (sb_rdonly(sb) || advfs_is_shutdown(sb)) {
		if (freed)
			advfs_forget_runs(freed);
		if (!sb_rdonly(sb))
			return -EIO;
		/* After an emergency remount a file can still be open for
		 * writing, and get blocks in a hole. The data are lost. */
		mutex_lock(&ii->xt_lock);
		if (!RB_EMPTY_ROOT(&ii->pending) || ii->map_same != UINT_MAX)
			WRITE_ONCE(ii->unsaved, true);
		mutex_unlock(&ii->xt_lock);
		return 0;
	}

	/* Serializes with extent growth and with another write of this
	 * inode */
	mutex_lock(&ii->xt_lock);

	/* A crash after the commit must not show what was in new blocks
	 * before. Those inside the file were cleared when it got them. Those
	 * behind its end were not, so what the file has for them goes to disk
	 * before the size does. It can grow meanwhile: that is for the next
	 * time, as whoever moves the end marks the inode dirty after that. If
	 * it was cut off meanwhile, nobody knows what is on disk. What could
	 * not be written is cleared. If that does not work either, the size on
	 * disk stays in front of it. advfs_write_inode() has the error for
	 * that, and all the rest is stored. After a truncate, there can be
	 * something to clear in the block with the end, too. */
	while (S_ISREG(inode->i_mode) &&
	    (i_size_read(inode) > ii->uw.safe_size ||
	    advfs_uw_any(&ii->uw))) {
		loff_t from = ii->uw.safe_size, size = i_size_read(inode);
		unsigned int cuts = ii->size_cuts;

		mutex_unlock(&ii->xt_lock);
		/* The error is for the one who has written the data */
		if (size > from) {
			filemap_fdatawrite_range(inode->i_mapping, from,
			    size - 1);
			filemap_fdatawait_range_keep_errors(inode->i_mapping,
			    from, size - 1);
		}
		advfs_uw_fix(inode, &ii->uw, &ii->xt_lock, advfs_iomap_begin);
		mutex_lock(&ii->xt_lock);
		if (cuts == ii->size_cuts) {
			advfs_uw_advance(&ii->uw, size);
			break;
		}
	}

	/* The bits of new blocks are set with the map or before it, so that
	 * no crash leaves the file with blocks that the allocator would give
	 * to another one */
	if (!RB_EMPTY_ROOT(&ii->pending)) {
		set = kmalloc_array(ADVFS_SET_RUNS, sizeof(*set), GFP_NOFS);
		if (set)
			nset = advfs_pending_few(inode, set);
		if (!nset)
			advfs_store_group(sbi, &group);
		err = nset ? 0 : advfs_pending_commit(inode);
		if (err)
			goto out;
	}

	/* From before the file was loaded, or that did not work the last time.
	 * There is one note for a file. */
	err = advfs_unused_settle(inode);
	if (err)
		goto out;

	map = advfs_xt_locked(ii);
	xt = map ? map->e : NULL;
	count = map ? map->count : 0;

	err = advfs_xtra_plan(inode, xt, count, &plan);
	if (!err) {
		uint32_t pos = plan.pos, cells;

		if (plan.rewrite) {
			n = advfs_xt_fit(xt + pos, count - pos,
			    ADVFS_BMT_XTRA_XTNTS, plan.tail.vd);
			pos += n;
		}
		cells = advfs_xt_cells(xt + pos, count - pos, NULL);
		if (plan.depth + cells > ADVFS_MAX_CHAIN_DEPTH)
			err = -EFBIG;
		else if (cells && cells <= ADVFS_NEW_CELLS &&
		    !advfs_xtra_room(sbi, xt + pos, count - pos))
			nr_new = count - pos;

		/* If it takes more than the transaction that writes the
		 * inode */
		if (advfs_cell_set(&plan.stale) || (freed && !clear) ||
		    (cells && !nr_new))
			advfs_store_group(sbi, &group);
		if (!err && !nr_new)
			err = advfs_xtra_grow(inode, xt + pos, count - pos);
	}
	while (!err) {
		err = advfs_inode_commit(inode, &plan, xt + plan.pos, n,
		    nr_new, &grown, set, nset, clear);
		if (err == -ENOSPC && nr_new) {
			/* Others were faster. This one gets them one by one. */
			advfs_store_group(sbi, &group);
			err = advfs_xtra_grow(inode, xt + plan.pos + n, nr_new);
			nr_new = 0;
		} else if (err == -EUCLEAN && clear) {
			/* The bitmap may not agree that these were blocks of
			 * the file. That must not keep it from changing. */
			clear = NULL;
			err = 0;
		} else {
			break;
		}
	}
	if (!err)
		for (i = 0; i < nset; i++)
			advfs_pending_take(ii, set[i].vol->vd_index,
			    set[i].start, &set[i].count);
	else if (err == -ENODATA && nset)
		advfs_pending_commit(inode);
	if (!err || err == -ENODATA)
		advfs_map_saved(ii);

	if (!err && !advfs_cell_set(&plan.tail) &&
	    (advfs_cell_set(&plan.stale) || advfs_cell_set(&grown))) {
		ii->xtra_vd = grown.vd;
		ii->xtra_mcid = grown.id;
	}
	/* The new mcells after an error, the old ones without */
	if (advfs_unused_free(inode)) {
		WRITE_ONCE(sbi->orphans, true);
		if (!advfs_is_shutdown(sb))
			pr_warn_ratelimited("tag %u: unused extent mcells not freed yet\n",
			    sb->s_id, ii->tag.num);
	}
out:
	/* For the next fsync(), see advfs_sync_inode() */
	if (err != -ENODATA)
		WRITE_ONCE(ii->unsaved, err != 0);
	mutex_unlock(&ii->xt_lock);
	kfree(set);

	if (freed && !err) {
		if (clear) {
			const struct advfs_run *r;

			list_for_each_entry(r, freed, list)
				advfs_extent_release(r->vol, r->start,
				    r->count);
		} else {
			advfs_free_runs(inode, freed);
		}
	}
	if (freed)
		advfs_forget_runs(freed);
	if (group)
		advfs_log_group_end(sbi);

	if (err && err != -ENODATA)
		pr_err_ratelimited("tag %u: inode not written (%d)\n",
		    sb->s_id, ii->tag.num, err);
	return err;
}

int advfs_store_inode(struct inode *inode)
{
	return advfs_store_inode_free(inode, NULL);
}

/* Is something of the inode not on disk after an error, or held back? */
static bool advfs_not_stored(struct inode *inode)
{
	const struct advfs_inode_info *ii = ADVFS_I(inode);

	return READ_ONCE(ii->unsaved) || (S_ISREG(inode->i_mode) &&
	    (advfs_uw_any(&ii->uw) ||
	    i_size_read(inode) > READ_ONCE(ii->uw.safe_size)));
}

/*
 * Store the inode if that is still to be done, for fsync() and nfsd. The VFS
 * takes it for clean after an error, and would never try again. So whoever syncs
 * it has the error until it is stored, or until the size on disk is all of it.
 */
int advfs_sync_inode(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	bool again = !sb_rdonly(sb) && advfs_not_stored(inode);
	int err;

	/* A frozen file system has no dirty inodes, so this must wait */
	if (again) {
		sb_start_intwrite(sb);
		mark_inode_dirty_sync(inode);
	}
	err = sync_inode_metadata(inode, 1);
	if (again)
		sb_end_intwrite(sb);
	/* Somebody else can have tried to store it just now, and has the error
	 * then. On a read-only mount it waits for one that writes. */
	if (!err && (READ_ONCE(ADVFS_I(inode)->unsaved) ||
	    (sb_rdonly(sb) && advfs_not_stored(inode))))
		err = -EIO;
	return err;
}

/* Only commits, also for WB_SYNC_ALL: fsync, sync and nfsd each see to it that
 * the commit gets to the disk */
int advfs_write_inode(struct inode *inode, struct writeback_control *wbc)
{
	const struct advfs_unwritten *uw = &ADVFS_I(inode)->uw;
	int err = advfs_store_inode(inode);

	/* Without all of the size? */
	if (!err && advfs_uw_any(uw))
		err = READ_ONCE(uw->err) == -ENOMEM ? -ENOMEM : -EIO;
	if (!err || err == -ENODATA)
		return 0;
	/* It is taken for clean now, and nobody may have waited for this. Who
	 * syncs the file next gets the error. This is not mapping_set_error():
	 * its flag is for the next one who waits for the data. */
	__filemap_set_wb_err(inode->i_mapping, err);
	errseq_set(&inode->i_sb->s_wb_err, err);
	/* Memory pressure would drop it. Keep it if this can work later. After
	 * an I/O error that is up to the next fsync() or change. */
	if (err == -ENOSPC || err == -ENOMEM)
		mark_inode_dirty(inode);
	return err;
}

/* ------------------------------------------------------------------ */
/* iget5_locked callbacks                                             */
/* ------------------------------------------------------------------ */

struct advfs_iget_arg {
	advfs_tag_t tag;
};

static int advfs_inode_test(struct inode *inode, void *data)
{
	struct advfs_iget_arg *arg = data;
	struct advfs_inode_info *ii = ADVFS_I(inode);

	return ii->tag.num == arg->tag.num && ii->tag.seq == arg->tag.seq;
}

static int advfs_inode_set(struct inode *inode, void *data)
{
	struct advfs_iget_arg *arg = data;
	struct advfs_inode_info *ii = ADVFS_I(inode);

	ii->tag = arg->tag;
	inode->i_ino = arg->tag.num;
	inode->i_generation = arg->tag.seq;
	/* The page cache writes less than s_blocksize */
	inode->i_blkbits = ADVFS_SB(inode->i_sb)->bh_bits;
	mutex_init(&ii->xt_lock);	/* C6 fix */
	return 0;
}

/* Do the records of a mcell end with one that cannot be right? Those behind it
 * are lost then, see advfs_mcell_find_rec(). */
static bool advfs_recs_cut_off(const advfs_mcell_t *mc)
{
	const advfs_mcell_rec_t *hdr;
	size_t at = 0;

	while (at + sizeof(*hdr) <= ADVFS_BSC_R_SZ) {
		hdr = (const void *)(mc->bsMR0 + at);
		if (hdr->bCnt == 0 || hdr->type == ADVFS_BSR_NIL)
			return false;
		if (hdr->bCnt < sizeof(*hdr) || at + hdr->bCnt > ADVFS_BSC_R_SZ)
			return true;
		at += round_up((size_t)hdr->bCnt, 4);
	}
	return false;
}

/* ------------------------------------------------------------------ */
/* advfs_fill_inode -- populate inode from on-disk structures          */
/* ------------------------------------------------------------------ */

/* A map from disk: the pages in order, and the blocks on their volume */
static int advfs_xt_check(struct advfs_sb_info *sbi,
    const struct advfs_xt_map *map)
{
	uint32_t i;

	for (i = 0; i + 1 < map->count; i++) {
		const advfs_kern_extent_t *e = &map->e[i];
		const struct advfs_volume *vol;

		if (e[1].bfPage < e->bfPage)
			return -EUCLEAN;
		if (!advfs_blk_mapped(e->vdBlk) || e[1].bfPage == e->bfPage)
			continue;
		/* The RBMT is right after the reserved blocks */
		vol = advfs_extent_volume(sbi, e->vdIndex);
		if (!vol || e->vdBlk <= MSFS_RESERVED_BLKS ||
		    e->vdBlk + (e[1].bfPage - e->bfPage) >
		    (vol->total_clusters ?: advfs_vol_blks(vol)))
			return -EUCLEAN;
	}
	return 0;
}

static int advfs_fill_inode(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	advfs_tdir_pg_t *tdir;
	const advfs_mcell_t *mc;
	const advfs_mcell_rec_t *hdr;
	const advfs_extent_rec_t *xr;
	advfs_tag_record_t trec;
	struct advfs_xt_map *map;
	advfs_fs_stat_t fst;
	uint32_t td_page, td_slot;
	uint64_t total_pages, mapped_pages;
	uint32_t i;
	int have_fst = 0;
	bool bad_fst = false;
	int err;

	td_page = ii->tag.num / ADVFS_TD_TAGS_PG;
	td_slot = ii->tag.num % ADVFS_TD_TAGS_PG;

	mutex_lock(&sbi->scratch_lock);

	/* Tag directory lookup. A tag that a file handle or a damaged
	 * directory made up can be behind the last page. */
	if (td_page >= smp_load_acquire(&sbi->tagdir.pages)) {
		mutex_unlock(&sbi->scratch_lock);
		return -ESTALE;
	}
	tdir = (advfs_tdir_pg_t *)sbi->scratch_buf;
	err = advfs_tagdir_get(sbi, td_page, tdir);
	if (err) {
		mutex_unlock(&sbi->scratch_lock);
		if (err == -EUCLEAN)
			advfs_corrupt(sb, "tag dir page %u validation failed\n",
			    td_page);
		else
			advfs_err(sb, "tag dir read failed for tag %u\n",
			    ii->tag.num);
		return err;
	}

	trec = tdir->tMapA[td_slot];
	if (!(ADVFS_R16(trec.u.inuse.seqNo) & ADVFS_TD_IN_USE)) {
		mutex_unlock(&sbi->scratch_lock);
		return -ESTALE;
	}
	/* The tag has been given to another file, or the caller made up the
	 * number. An inode for it would be a second one for the same file. */
	if (ADVFS_R16(trec.u.inuse.seqNo) != ii->tag.seq) {
		mutex_unlock(&sbi->scratch_lock);
		return -ESTALE;
	}

	ii->primary_vd = ADVFS_R16(trec.u.inuse.vdIndex);
	ii->primary_mcid = trec.u.inuse.bfMCId;

	/* Phase B: BMT mcell read — use the inode's primary volume */
	{
		struct advfs_volume *vol;

		vol = advfs_extent_volume(sbi, ii->primary_vd);
		if (!vol) {
			mutex_unlock(&sbi->scratch_lock);
			advfs_corrupt(sb,
			    "inode %u: invalid vdIndex %u\n",
			    ii->tag.num, ii->primary_vd);
			return -EUCLEAN;
		}
		err = advfs_bmt_get(vol, ii->primary_mcid.page,
		    sbi->scratch_buf);
	}
	if (err) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_err(sb, "BMT read failed for tag %u (page %u)\n",
		    ii->tag.num, ii->primary_mcid.page);
		return err;
	}

	if (ii->primary_mcid.cell >= ADVFS_BSPG_CELLS) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_corrupt(sb, "invalid mcell index %u for tag %u\n",
		    ii->primary_mcid.cell, ii->tag.num);
		return -EUCLEAN;
	}

	mc = &sbi->scratch_buf->bsMCA[ii->primary_mcid.cell];
	if (ADVFS_R32(mc->tag.num) != ii->tag.num) {
		uint32_t is = ADVFS_R32(mc->tag.num);

		mutex_unlock(&sbi->scratch_lock);
		advfs_corrupt(sb, "tag %u: its mcell is of tag %u\n",
		    ii->tag.num, is);
		return -EUCLEAN;
	}

	/* Find BSR_XTNTS */
	hdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
	if (!hdr) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_corrupt(sb, "no BSR_XTNTS in mcell for tag %u\n",
		    ii->tag.num);
		return -EUCLEAN;
	}

	if (hdr->bCnt < sizeof(advfs_mcell_rec_t) + sizeof(advfs_extent_rec_t)) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_corrupt(sb, "BSR_XTNTS too small for tag %u\n",
		    ii->tag.num);
		return -EUCLEAN;
	}

	xr = (const advfs_extent_rec_t *)(hdr + 1);

	/* Allocate the extent map for the primary entries.
	 * Phase 4.2: use advfs_kern_extent_t with vdIndex from primary_vd.
	 * Primary mcell extents are always on the primary volume. */
	{
		uint32_t prim_cnt = min_t(uint32_t,
		    ADVFS_R16(xr->firstXtnt.xCnt), ADVFS_BMT_XTNTS);
		uint32_t xi;

		map = kvmalloc(struct_size(map, e, prim_cnt), GFP_NOFS);
		if (!map) {
			mutex_unlock(&sbi->scratch_lock);
			return -ENOMEM;
		}
		map->count = prim_cnt;
		for (xi = 0; xi < prim_cnt; xi++) {
			map->e[xi].bfPage =
			    ADVFS_R32(xr->firstXtnt.bsXA[xi].bfPage);
			map->e[xi].vdBlk =
			    advfs_blk_from_disk(ADVFS_R32(
			    xr->firstXtnt.bsXA[xi].vdBlk));
			map->e[xi].vdIndex = ii->primary_vd;
		}
		/* From here on evict frees it */
		rcu_assign_pointer(ii->xt, map);
	}
	ii->xtra_vd = 0;
	ii->xtra_mcid.page = 0;
	ii->xtra_mcid.cell = 0;
	ii->unused = advfs_noted_unused(xr);

	/* Walk chained BSR_XTRA_XTNTS overflow mcells (Phase 3.5).
	 * Phase 4.2: read chainVdIndex to route I/O to correct volume
	 * and populate per-extent vdIndex. */
	if (xr->chainMCId.page != 0 || xr->chainMCId.cell != 0) {
		uint32_t chain_pg = xr->chainMCId.page;
		uint32_t chain_cell = xr->chainMCId.cell;
		uint32_t chain_vd = ADVFS_R32(xr->chainVdIndex);
		uint32_t depth = 0;

		/* Use primary_vd if chainVdIndex is 0 (legacy images) */
		if (chain_vd == 0)
			chain_vd = ii->primary_vd;
		ii->xtra_vd = chain_vd;
		ii->xtra_mcid = xr->chainMCId;

		/* S1 fix (review): release scratch_lock for chain walk.
		 * All data from scratch_buf was already copied to locals
		 * (chain_pg, chain_cell, map). Null pointers to
		 * prevent accidental use of stale scratch_buf. */
		mutex_unlock(&sbi->scratch_lock);
		xr = NULL;
		mc = NULL;
		hdr = NULL;

		while ((chain_pg != 0 || chain_cell != 0) &&
		    depth < 10000) {
			advfs_bmt_page_t *cbmt;
			const advfs_mcell_t *cmc;
			const advfs_xtra_xt_t *xtra;
			uint32_t xcnt;
			uint32_t start, xi;
			struct advfs_xt_map *bigger;

			cbmt = kmalloc(sizeof(*cbmt), GFP_NOFS);
			if (!cbmt) {
				err = -ENOMEM;
				break;
			}

			/* Phase 4.2: route to the correct volume using
			 * chainVdIndex from the previous mcell. */
			{
				struct advfs_volume *cvol;

				cvol = advfs_extent_volume(sbi, chain_vd);
				if (!cvol) {
					kfree(cbmt);
					err = -EUCLEAN;
					break;
				}
				err = advfs_bmt_get(cvol, chain_pg, cbmt);
			}
			if (err) {
				kfree(cbmt);
				break;
			}

			if (chain_cell >= ADVFS_BSPG_CELLS) {
				kfree(cbmt);
				err = -EUCLEAN;
				break;
			}

			/* A record that is shorter than its count is not
			 * loaded in part: the map would lack extents. */
			cmc = &cbmt->bsMCA[chain_cell];
			xtra = advfs_xtra_rec(cmc, &xcnt);
			if (!xtra) {
				kfree(cbmt);
				err = -EUCLEAN;
				break;
			}

			/* Nobody else has the inode yet, so the map can
			 * move without RCU. */
			start = map->count;
			bigger = kvrealloc(map, struct_size(map, e,
			    (size_t)start + xcnt), GFP_NOFS);
			if (!bigger) {
				kfree(cbmt);
				err = -ENOMEM;
				break;
			}
			map = bigger;
			map->count = start + xcnt;
			rcu_assign_pointer(ii->xt, map);

			/* Overflow extents on same vol as the mcell
			 * (Tru64 convention: overflow mcell and its
			 * extents live on the same volume). */
			for (xi = 0; xi < xcnt; xi++) {
				advfs_kern_extent_t *e = &map->e[start + xi];

				e->bfPage = ADVFS_R32(xtra->bsXA[xi].bfPage);
				e->vdBlk = advfs_blk_from_disk(
				    ADVFS_R32(xtra->bsXA[xi].vdBlk));
				e->vdIndex = chain_vd;
			}

			/* Follow chain: read nextVdIndex for next hop */
			chain_pg = cmc->nextMCId.page;
			chain_cell = cmc->nextMCId.cell;
			{
				uint16_t next_vd = ADVFS_R16(cmc->nextVdIndex);

				chain_vd = (next_vd != 0) ? next_vd : chain_vd;
			}
			kfree(cbmt);
			depth++;
		}

		/* A map that is not complete must not be used: the next
		 * write of the inode would store it as the whole map. */
		if (!err && (chain_pg != 0 || chain_cell != 0))
			err = -EUCLEAN;
		if (err) {
			advfs_corrupt(sb,
			    "tag %u: extent mcell chain unreadable (%d)\n",
			    ii->tag.num, err);
			return err;
		}

		/* Re-acquire scratch_lock for remaining fill_inode work.
		 * C1 fix (review): re-read BMT page because scratch_buf
		 * was released during chain walk — mc/xr/hdr are NULL. */
		mutex_lock(&sbi->scratch_lock);
		{
			struct advfs_volume *vol;

			vol = advfs_extent_volume(sbi, ii->primary_vd);
			if (!vol) {
				mutex_unlock(&sbi->scratch_lock);
				return -EUCLEAN;
			}
			err = advfs_bmt_get(vol, ii->primary_mcid.page,
			    sbi->scratch_buf);
		}
		if (err) {
			mutex_unlock(&sbi->scratch_lock);
			return err;
		}
		mc = &sbi->scratch_buf->bsMCA[ii->primary_mcid.cell];
	}

	ii->map_odd = advfs_map_is_odd(map);

	/* Scan for BMTR_FS_STAT in the same mcell (before releasing lock) */
	{
		const advfs_mcell_rec_t *stat_hdr;

		stat_hdr = advfs_mcell_find_rec(mc, ADVFS_BMTR_FS_STAT);
		if (stat_hdr &&
		    stat_hdr->bCnt >= sizeof(advfs_mcell_rec_t) +
		    sizeof(advfs_fs_stat_t)) {
			const advfs_fs_stat_t *fst_p;

			fst_p = (const advfs_fs_stat_t *)(stat_hdr + 1);
			memcpy(&fst, fst_p, sizeof(fst));
			have_fst = 1;
		} else {
			bad_fst = stat_hdr || advfs_recs_cut_off(mc);
		}
	}

	mutex_unlock(&sbi->scratch_lock);

	err = advfs_xt_check(sbi, map);
	if (err) {
		advfs_corrupt(sb, "tag %u: damaged extent map\n", ii->tag.num);
		return err;
	}

	/* Size and blocks from the extents, the size only as a fallback */
	total_pages = map->count >= 2 ? map->e[map->count - 1].bfPage : 0;
	mapped_pages = 0;
	for (i = 0; i + 1 < map->count; i++) {
		if (advfs_blk_mapped(map->e[i].vdBlk))
			mapped_pages += map->e[i + 1].bfPage -
			    map->e[i].bfPage;
	}

	/* With the defaults, a folder would look like a file, and nobody could
	 * reach the names in it */
	if (bad_fst || (have_fst && advfs_fs_stat_validate(&fst) != ADVFS_E_OK)) {
		advfs_corrupt(sb, "tag %u: damaged BMTR_FS_STAT, run fsck\n",
		    ii->tag.num);
		return -EUCLEAN;
	}
	if (have_fst) {
		/* Real attributes from BMTR_FS_STAT */
		struct timespec64 ts;

		inode->i_mode = ADVFS_R32(fst.advfs_st_mode);
		i_uid_write(inode, ADVFS_R32(fst.advfs_st_uid));
		i_gid_write(inode, ADVFS_R32(fst.advfs_st_gid));
		inode->i_size = (loff_t)ADVFS_R64(fst.advfs_st_size);
		ADVFS_I(inode)->bsd_flags = ADVFS_R32(fst.advfs_st_flags);
		advfs_set_inode_flags(inode, ADVFS_I(inode)->bsd_flags);
		if (inode->i_size < 0 || inode->i_size > sb->s_maxbytes) {
			advfs_corrupt(sb, "tag %u: impossible size %lld\n",
			    ii->tag.num, inode->i_size);
			return -EUCLEAN;
		}
		ii->uw.safe_size = inode->i_size;
		set_nlink(inode, ADVFS_R32(fst.advfs_st_nlink));
		ii->dir_tag.num = ADVFS_R32(fst.dir_tag.num);
		ii->dir_tag.seq = ADVFS_R32(fst.dir_tag.seq);
		inode->i_blocks = advfs_to_sectors(ADVFS_SB(sb),
		    mapped_pages);

		{
			uint32_t usec;

			ts.tv_sec = (time64_t)ADVFS_R64(fst.advfs_st_atime);
			usec = ADVFS_R32(fst.advfs_st_uatime);
			ts.tv_nsec = (usec < 1000000U) ? (long)usec * 1000L : 0L;
			inode_set_atime_to_ts(inode, ts);

			ts.tv_sec = (time64_t)ADVFS_R64(fst.advfs_st_mtime);
			usec = ADVFS_R32(fst.advfs_st_umtime);
			ts.tv_nsec = (usec < 1000000U) ? (long)usec * 1000L : 0L;
			inode_set_mtime_to_ts(inode, ts);

			ts.tv_sec = (time64_t)ADVFS_R64(fst.advfs_st_ctime);
			usec = ADVFS_R32(fst.advfs_st_uctime);
			ts.tv_nsec = (usec < 1000000U) ? (long)usec * 1000L : 0L;
			inode_set_ctime_to_ts(inode, ts);
		}
	} else {
		/* Fallback: no BMTR_FS_STAT (legacy image) */
		struct timespec64 ts;

		/* pr_fmt prepends "advfs (%s): " — sb->s_id fills
		 * that %s; ii->tag.num fills the format's %u. */
		pr_warn_once("tag %u has no BMTR_FS_STAT, using defaults\n",
		    sb->s_id, ii->tag.num);

		inode->i_mode = S_IFREG | 0444;
		set_nlink(inode, 1);
		inode->i_uid = GLOBAL_ROOT_UID;
		inode->i_gid = GLOBAL_ROOT_GID;
		inode->i_size = advfs_to_bytes(ADVFS_SB(sb), total_pages);
		ii->uw.safe_size = inode->i_size;
		inode->i_blocks = advfs_to_sectors(ADVFS_SB(sb),
		    mapped_pages);

		ts = current_time(inode);
		ts.tv_sec -= ii->tag.num;
		inode_set_atime_to_ts(inode, ts);
		inode_set_mtime_to_ts(inode, ts);
		inode_set_ctime_to_ts(inode, ts);
	}

	/* Set inode operations based on file type */
	if (S_ISDIR(inode->i_mode)) {
		inode->i_op = &advfs_dir_iops;
		inode->i_fop = &advfs_dir_fops;
	} else if (S_ISREG(inode->i_mode)) {
		inode->i_op = &advfs_file_iops;
		inode->i_fop = &advfs_file_fops;
		inode->i_data.a_ops = &advfs_aops;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
		/* Before that a folio could be read with one bio although it
		 * is on two volumes, see advfs_readahead() */
		mapping_set_large_folios(inode->i_mapping);
#endif
		mapping_set_gfp_mask(inode->i_mapping,
		    mapping_gfp_constraint(inode->i_mapping, ~__GFP_FS));
	} else if (S_ISLNK(inode->i_mode)) {
		inode->i_op = &advfs_symlink_iops;
		inode->i_data.a_ops = &advfs_aops;
		mapping_set_gfp_mask(inode->i_mapping,
		    mapping_gfp_constraint(inode->i_mapping, ~__GFP_FS));
	} else if (have_fst) {
		/* S_ISCHR, S_ISBLK, S_ISFIFO, S_ISSOCK */
		init_special_inode(inode, inode->i_mode,
		    new_decode_dev(ADVFS_R32(fst.advfs_st_rdev)));
		inode->i_op = &advfs_special_iops;
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_iget                                                         */
/* ------------------------------------------------------------------ */

static struct inode *advfs_iget_any(struct super_block *sb, advfs_tag_t tag,
    bool unlinked)
{
	struct advfs_iget_arg arg = { .tag = tag };
	struct inode *inode;
	int err;

	inode = iget5_locked(sb, tag.num, advfs_inode_test,
	    advfs_inode_set, &arg);
	if (!inode)
		return ERR_PTR(-ENOMEM);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
	if (!(inode_state_read_once(inode) & I_NEW))
#else
	if (!(inode->i_state & I_NEW))
#endif
		return inode;

	err = advfs_fill_inode(inode);
	if (!err && !inode->i_nlink && !unlinked)
		err = -ESTALE;
	if (err) {
		iget_failed(inode);	/* a bad inode, which is not deleted */
		return ERR_PTR(err);
	}

	unlock_new_inode(inode);
	return inode;
}

/*
 * A file that has a name or a handle. If it has no links, it must be in memory
 * already, open. On disk that is a damaged image, or a file that only
 * advfs_delete_orphans() should see.
 */
struct inode *advfs_iget(struct super_block *sb, advfs_tag_t tag)
{
	return advfs_iget_any(sb, tag, false);
}

/* A file that may have no links. It is deleted when the caller drops it,
 * unless it gets one before. */
struct inode *advfs_iget_unlinked(struct super_block *sb, advfs_tag_t tag)
{
	return advfs_iget_any(sb, tag, true);
}

/* Free the mcells that a file with links does not use, after a crash */
static int advfs_unused_recover(struct super_block *sb, advfs_tag_t tag)
{
	struct inode *inode = advfs_iget(sb, tag);
	int err;

	if (IS_ERR(inode))
		return PTR_ERR(inode);
	mutex_lock(&ADVFS_I(inode)->xt_lock);
	err = advfs_unused_settle(inode);
	mutex_unlock(&ADVFS_I(inode)->xt_lock);
	iput(inode);
	if (err)
		advfs_warn(sb, "tag %u: unused extent mcells not freed (%d)\n",
		    tag.num, err);
	return err;
}

/*
 * Delete the files that have no links. After a crash these are the ones that
 * were deleted while they were in use, temporary files, and new ones that had
 * no name yet. Also free the mcells that other files do not use, see
 * advfs_note_unused(). Called at mount, when nothing else uses the filesystem.
 */
int advfs_delete_orphans(struct super_block *sb)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	const struct advfs_volume *bmt_vol = NULL;
	uint32_t page, slot, found = 0, cells = 0, bmt_page = 0;
	advfs_tdir_pg_t *tdir;
	advfs_bmt_page_t *bmt;
	bool again = false;
	int err = 0, ret;

	tdir = kmalloc(sizeof(*tdir), GFP_KERNEL);
	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!tdir || !bmt) {
		err = -ENOMEM;
		goto out;
	}

	/* Set again by a file that cannot be deleted */
	WRITE_ONCE(sbi->orphans, false);

	for (page = 0; page < sbi->tagdir.pages; page++) {
		err = advfs_tagdir_get(sbi, page, tdir);
		if (err)
			break;
		cond_resched();

		for (slot = 1; slot < ADVFS_TD_TAGS_PG; slot++) {
			const advfs_tag_record_t *tr = &tdir->tMapA[slot];
			advfs_mcell_id_t mcid = tr->u.inuse.bfMCId;
			const advfs_fs_stat_t *fst;
			const advfs_extent_rec_t *xr;
			struct advfs_volume *vol;
			struct inode *inode;
			advfs_tag_t tag;

			tag.num = page * ADVFS_TD_TAGS_PG + slot;
			tag.seq = ADVFS_R16(tr->u.inuse.seqNo);
			if (!(tag.seq & ADVFS_TD_IN_USE) ||
			    tag.num < sbi->root_tag.num ||
			    mcid.cell >= ADVFS_BSPG_CELLS)
				continue;

			/* Damage is for fsck, and must not stop the mount */
			vol = advfs_extent_volume(sbi,
			    ADVFS_R16(tr->u.inuse.vdIndex));
			if (!vol)
				continue;
			/* Files made one after the other share pages */
			if (vol != bmt_vol || mcid.page != bmt_page) {
				bmt_vol = NULL;
				ret = advfs_bmt_get(vol, mcid.page, bmt);
				if (ret == -EIO)
					again = true;
				if (ret)
					continue;
				bmt_vol = vol;
				bmt_page = mcid.page;
			}
			if (ADVFS_R32(bmt->bsMCA[mcid.cell].tag.num) != tag.num)
				continue;
			fst = advfs_stat_rec(&bmt->bsMCA[mcid.cell]);
			if (!fst)
				continue;
			if (fst->advfs_st_nlink) {
				struct advfs_cell_ref c = { 0 };

				xr = advfs_primary_xr(&bmt->bsMCA[mcid.cell]);
				if (xr)
					c = advfs_noted_unused(xr);
				if (!advfs_cell_set(&c))
					continue;
				ret = advfs_unused_recover(sb, tag);
				again |= ret == -EIO || ret == -ENOMEM;
				cells += !ret;
				bmt_vol = NULL;		/* it has changed */
				continue;
			}
			if (tag.num == sbi->root_tag.num)
				continue;
			if (fst->dir_tag.num) {
				advfs_warn(sb, "tag %u has no links but a directory, not deleted\n",
				    tag.num);
				continue;
			}

			inode = advfs_iget_unlinked(sb, tag);
			if (IS_ERR(inode)) {
				ret = PTR_ERR(inode);
				again |= ret == -EIO || ret == -ENOMEM;
				continue;
			}
			ret = S_ISDIR(inode->i_mode) ?
			    advfs_dir_check_empty(inode) : 0;
			if (ret) {
				again |= ret == -EIO || ret == -ENOMEM;
				advfs_warn(sb, "directory %u has no links and is not known to be empty (%d), not deleted\n",
				    tag.num, ret);
				set_nlink(inode, 1);	/* or iput() would */
				iput(inode);
				continue;
			}
			found += !inode->i_nlink;
			iput(inode);
			bmt_vol = NULL;		/* it has changed */
		}
	}
	if (found)
		advfs_info(sb, "found %u files without a name, to be deleted\n", found);
	if (cells)
		advfs_info(sb, "%u files had extent mcells they did not use\n",
		    cells);
out:
	if (err || again)
		WRITE_ONCE(sbi->orphans, true);
	kfree(bmt);
	kfree(tdir);
	return err;
}
