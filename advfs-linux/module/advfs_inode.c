// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_inode.c -- inode lifecycle for the advfs kernel module.
 *
 * Implements iget5_locked with generation check, tag directory lookup,
 * BMT mcell reading, extent caching, and type inference.
 *
 * Phase 1 Step 1.3.
 */

#include "advfs_internal.h"

/* ------------------------------------------------------------------ */
/* Slab cache                                                         */
/* ------------------------------------------------------------------ */

struct kmem_cache *advfs_inode_cache;

void advfs_init_once(void *foo)
{
	struct advfs_inode_info *ii = foo;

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
	RCU_INIT_POINTER(ii->xt, NULL);
	ii->xt_gen = 0;
	ii->pending = RB_ROOT;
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
	uint32_t	start;
	uint32_t	count;
};


/* The run with the highest start not after vdblk, or NULL */
static struct advfs_pending *advfs_pending_find(struct advfs_inode_info *ii,
    uint32_t vd_index, uint32_t vdblk)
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

static void advfs_pending_add(struct advfs_inode_info *ii, uint32_t vd_index,
    uint32_t vdblk, uint32_t count)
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
    uint32_t vdblk, uint32_t *count)
{
	struct advfs_pending *p = advfs_pending_find(ii, vd_index, vdblk);
	uint32_t before, after;
	struct rb_node *n;

	if (!p || vdblk - p->start >= p->count) {
		n = p ? rb_next(&p->node) : rb_first(&ii->pending);
		for (; n; n = rb_next(n)) {
			p = rb_entry(n, struct advfs_pending, node);
			if (p->vd_index < vd_index)
				continue;
			if (p->vd_index == vd_index)
				*count = min(*count, p->start - vdblk);
			break;
		}
		return false;
	}

	before = vdblk - p->start;
	*count = min(*count, p->count - before);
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
		rb_erase(&p->node, &ii->pending);
		kfree(p);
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
		uint32_t n = 0, off = 0, i;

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
 * What becomes of the blocks that map has for page first and up, and that the
 * file has lost: pending ones go back to the allocator at once, the others
 * are added to runs. Returns their number, both kinds. Nobody may be using
 * the blocks any more. Called with xt_lock, except from evict.
 */
static uint64_t advfs_drop_blocks(struct inode *inode,
    const struct advfs_xt_map *map, uint32_t first, struct list_head *runs)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct super_block *sb = inode->i_sb;
	uint64_t pages = 0;
	uint32_t i;

	for (i = 0; map && i + 1 < map->count; i++) {
		const advfs_kern_extent_t *e = &map->e[i];
		uint32_t start = max(e->bfPage, first);
		uint32_t end = e[1].bfPage;
		struct advfs_volume *vol;
		uint32_t blk, n;

		if (!advfs_vdblk_mapped(e->vdBlk) || end <= start)
			continue;
		pages += end - start;

		blk = e->vdBlk + (start - e->bfPage);
		vol = advfs_extent_volume(ADVFS_SB(sb), e->vdIndex);
		if (!vol) {
			pr_warn_ratelimited("inode %llu: blocks %u+%u not freed, no volume %u\n",
			    sb->s_id, (unsigned long long)inode->i_ino, blk,
			    end - start, e->vdIndex);
			continue;
		}
		for (; start < end; start += n, blk += n) {
			struct advfs_run *r;

			n = end - start;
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

void advfs_evict_inode(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct rb_node *node;

	truncate_inode_pages_final(&inode->i_data);
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0)
	invalidate_inode_buffers(inode);
#endif

	/* When nlink drops to 0, free the file's on-disk resources:
	 * SBM blocks (extent data) and tag directory slot.
	 * Without this, deleted files leak SBM blocks permanently,
	 * and under heavy create+delete the allocator eventually
	 * hands out blocks that overlap live metadata. */
	if (!inode->i_nlink && !is_bad_inode(inode)) {
		int ferr = 0;

		/* Free mcell + tag directory slot.
		 * Guard: if advfs_unlink already freed these eagerly
		 * (Bug 4 fix), tag.num == 0 and mcid.cell >= BSPG_CELLS.
		 * C15 fix (review): smp_load_acquire
		 * pairs with smp_store_release in unlink — required for
		 * ARM64 where READ_ONCE does not provide acquire semantics,
		 * so a stale mcid.cell could be read alongside tag.num==0. */
		if (smp_load_acquire(&ii->tag.num) != 0) {
			struct advfs_ftx_handle free_handle;
			advfs_tag_t tag = ii->tag;

			ferr = advfs_ftx_start(sbi, FTX_NILH,
			    &free_handle);
			if (!ferr) {
				ferr = advfs_tag_free(sb, &free_handle,
				    &tag);
				if (!ferr)
					ferr = advfs_mcell_free(sb,
					    &free_handle,
					    ii->primary_mcid);
				if (ferr)
					advfs_ftx_fail(sbi, &free_handle);
				else
					ferr = advfs_ftx_done(sbi, &free_handle,
					    FTA_FS_REMOVE_V1,
					    NULL, 0, NULL, 0);
				if (!ferr)
					advfs_xtra_free(sb, ii, tag.num);
			}
			/* R5-H1 fix: log free failures so admin knows
			 * fsck is needed. evict_inode cannot fail, so the
			 * leak is unavoidable — but silence is unacceptable. */
			if (ferr)
				pr_warn_ratelimited("evict tag %u: free failed (%d), leaked until fsck\n",
				    sb->s_id, tag.num, ferr);
		} else {
			/* What unlink could not free of the mcell chain */
			advfs_xtra_free(sb, ii, inode->i_ino);
		}

		/* The blocks last, and only if no file on disk has them any
		 * more: the allocator gives them to the next one that asks. */
		if (!ferr) {
			LIST_HEAD(runs);

			advfs_drop_blocks(inode,
			    rcu_dereference_protected(ii->xt, true), 0, &runs);
			advfs_free_runs(inode, &runs);
		}
	}

	/* Left over if the inode could not be written: not on disk either */
	while ((node = rb_first(&ii->pending))) {
		struct advfs_pending *p =
		    rb_entry(node, struct advfs_pending, node);
		struct advfs_volume *vol =
		    advfs_extent_volume(sbi, p->vd_index);

		if (vol)
			advfs_extent_give(vol, p->start, p->count);
		rb_erase(node, &ii->pending);
		kfree(p);
	}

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
    uint32_t start, uint32_t vdblk, uint32_t vd_index)
{
	if (*n) {
		const advfs_kern_extent_t *p = &map->e[*n - 1];

		if (!advfs_vdblk_mapped(vdblk)) {
			if (p->vdBlk == vdblk)
				return;
		} else if (advfs_vdblk_mapped(p->vdBlk) &&
		    p->vdIndex == vd_index &&
		    (uint64_t)p->vdBlk + (start - p->bfPage) == vdblk) {
			return;
		}
	}
	map->e[*n].bfPage = start;
	map->e[*n].vdBlk = vdblk;
	map->e[*n].vdIndex = advfs_vdblk_mapped(vdblk) ? vd_index : 0;
	(*n)++;
}

/*
 * Map page fob, which is a hole or past the end of the map, to vdblk.
 * What lies between the end of the map and fob becomes a hole. Without an
 * entry for it, the run before it would seem to reach up to fob, over blocks
 * that are not this file's.
 */
static int advfs_extent_insert(struct advfs_inode_info *ii, uint32_t fob,
    uint32_t vdblk, uint32_t vd_index)
{
	struct advfs_xt_map *old = advfs_xt_locked(ii);
	uint32_t count = old ? old->count : 0;
	uint32_t end = 0, n = 0, i;
	struct advfs_xt_map *map;
	bool done = false;

	/* The usual case: the last run gets one page longer */
	if (count >= 2) {
		const advfs_kern_extent_t *last = &old->e[count - 2];
		advfs_kern_extent_t *term = &old->e[count - 1];

		if (fob == term->bfPage && fob > last->bfPage &&
		    advfs_vdblk_mapped(last->vdBlk) &&
		    last->vdIndex == vd_index &&
		    (uint64_t)last->vdBlk + (fob - last->bfPage) == vdblk) {
			WRITE_ONCE(term->bfPage, fob + 1);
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
				advfs_xt_emit(map, &n, 0, ADVFS_XTNT_TERM, 0);
			advfs_xt_emit(map, &n, fob, vdblk, vd_index);
			if (fob + 1 < end)
				advfs_xt_emit(map, &n, fob + 1,
				    ADVFS_XTNT_TERM, 0);
			done = true;
		} else {
			advfs_xt_emit(map, &n, 0, ADVFS_XTNT_TERM, 0);
		}
	}

	for (i = 0; i + 1 < count; i++) {
		const advfs_kern_extent_t *e = &old->e[i];
		uint32_t start = e->bfPage;

		end = e[1].bfPage;
		if (end < start)
			goto corrupt;
		if (end == start)
			continue;
		if (fob < start || fob >= end) {
			advfs_xt_emit(map, &n, start, e->vdBlk, e->vdIndex);
			continue;
		}
		if (done || advfs_vdblk_mapped(e->vdBlk))
			goto corrupt;
		if (fob > start)
			advfs_xt_emit(map, &n, start, e->vdBlk, 0);
		advfs_xt_emit(map, &n, fob, vdblk, vd_index);
		if (fob + 1 < end)
			advfs_xt_emit(map, &n, fob + 1, e->vdBlk, 0);
		done = true;
	}

	if (!done) {
		if (fob > end)
			advfs_xt_emit(map, &n, end, ADVFS_XTNT_TERM, 0);
		advfs_xt_emit(map, &n, fob, vdblk, vd_index);
		end = fob + 1;
	}

	map->e[n].bfPage = end;
	map->e[n].vdBlk = ADVFS_XTNT_TERM;
	map->e[n].vdIndex = 0;
	map->count = n + 1;
	if (map->count > ADVFS_MAX_XTNTS) {
		kvfree(map);
		return -EFBIG;
	}

	rcu_assign_pointer(ii->xt, map);
	if (old)
		kvfree_rcu(old, rcu);
	return 0;

corrupt:
	kvfree(map);
	return -EUCLEAN;
}

/*
 * Take page first and everything after it out of the map. *cut is the map
 * from before, for the caller to free, or NULL if there was nothing to do.
 */
static int advfs_extent_cut(struct advfs_inode_info *ii, uint32_t first,
    struct advfs_xt_map **cut)
{
	struct advfs_xt_map *old = advfs_xt_locked(ii);
	struct advfs_xt_map *map;
	uint32_t n = 0, i;

	*cut = NULL;
	if (!old || old->count < 2 || old->e[old->count - 1].bfPage <= first)
		return 0;

	map = kvmalloc(struct_size(map, e, (size_t)old->count + 1), GFP_NOFS);
	if (!map)
		return -ENOMEM;
	map->count = old->count + 1;

	for (i = 0; i + 1 < old->count && old->e[i].bfPage < first; i++)
		map->e[n++] = old->e[i];
	/* No hole at the end */
	if (n && !advfs_vdblk_mapped(map->e[n - 1].vdBlk))
		first = map->e[--n].bfPage;

	map->e[n].bfPage = n ? first : 0;
	map->e[n].vdBlk = ADVFS_XTNT_TERM;
	map->e[n].vdIndex = 0;
	map->count = n + 1;

	rcu_assign_pointer(ii->xt, map);
	/* After the map: who sees the new number sees the new map */
	smp_store_release(&ii->xt_gen, ii->xt_gen + 1);
	*cut = old;
	return 0;
}

/*
 * Make a regular file shorter and free what is behind the new end. The
 * blocks go back only when the map without them is on disk. If it cannot be
 * written they stay allocated, for fsck to find.
 *
 * Called with the inode lock and with no direct I/O going on. That cannot be
 * waited for in here: it may need a page of this file as its buffer, and the
 * fault for that waits for the invalidate lock.
 */
int advfs_shrink(struct inode *inode, loff_t size)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	uint32_t first = (uint32_t)DIV_ROUND_UP_ULL(size, ADVFS_PGSZ);
	struct advfs_xt_map *cut;
	uint64_t pages = 0;
	LIST_HEAD(runs);
	int err;

	/* Keeps reads from putting pages behind the new end into the page
	 * cache, from blocks that are about to be another file's. */
	filemap_invalidate_lock(inode->i_mapping);
	truncate_setsize(inode, size);
	mutex_lock(&ii->xt_lock);
	err = advfs_extent_cut(ii, first, &cut);
	if (cut)
		pages = advfs_drop_blocks(inode, cut, first, &runs);
	mutex_unlock(&ii->xt_lock);
	inode_sub_bytes(inode, (loff_t)pages * ADVFS_PGSZ);
	mark_inode_dirty(inode);

	/* Without memory for the new map the blocks stay in the file. They
	 * are cleared if it grows over them. */
	err = 0;
	if (!list_empty(&runs)) {
		err = advfs_store_inode(inode);
		if (!err)
			advfs_free_runs(inode, &runs);
		advfs_forget_runs(&runs);
	}
	filemap_invalidate_unlock(inode->i_mapping);
	if (cut)
		kvfree_rcu(cut, rcu);

	/* An old image without attributes in the mcell: nothing is stored */
	return err == -ENODATA ? 0 : err;
}

/* Extent idx has been copied to vdblk on volume vd_index */
int advfs_extent_move(struct advfs_inode_info *ii, uint32_t idx,
    uint32_t vdblk, uint32_t vd_index)
{
	struct advfs_xt_map *old = advfs_xt_locked(ii);
	struct advfs_xt_map *map;

	map = kvmalloc(struct_size(map, e, old->count), GFP_NOFS);
	if (!map)
		return -ENOMEM;
	map->count = old->count;
	memcpy(map->e, old->e, flex_array_size(map, e, old->count));
	map->e[idx].vdBlk = vdblk;
	map->e[idx].vdIndex = vd_index;

	rcu_assign_pointer(ii->xt, map);
	smp_store_release(&ii->xt_gen, ii->xt_gen + 1);
	kvfree_rcu(old, rcu);
	return 0;
}

/* Where page fob of the file is. -ENOENT for a hole. */
int advfs_map_page(struct inode *inode, uint32_t fob,
    struct advfs_volume **vol_out, uint32_t *vdblk_out)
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
 * Give page fob of the file a block, unless it has one. The block comes from
 * vol, or from the volume with the most free space if vol is NULL.
 *
 * The block is AdvFS-page sized, larger than what a write to one page cache
 * page covers. With zero set it is cleared on disk before the file refers to
 * it, so that the rest does not show what was in the block before.
 *
 * Returns 1 if the page got a block and 0 if it had one already. May be
 * called with a folio of the file locked.
 */
int advfs_extent_fill(struct inode *inode, uint32_t fob,
    struct advfs_volume *vol, bool zero)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	bool pick = !vol;
	uint32_t vdblk;
	int tries = 2;
	int err;

	/* Held from the lookup to the insert: page faults come here without
	 * the inode lock, and two blocks for one page would lose one. */
	mutex_lock(&ii->xt_lock);
	if (advfs_kern_extent_lookup(advfs_xt_locked(ii), fob)) {
		mutex_unlock(&ii->xt_lock);
		return 0;
	}

	/* The chosen volume can fill up before the allocation: try twice */
	do {
		if (pick)
			vol = advfs_alloc_pick_volume(sbi);
		err = IS_ERR(vol) ? PTR_ERR(vol) :
		    advfs_extent_take(vol, 1, &vdblk);
	} while (err == -ENOSPC && pick && !IS_ERR(vol) && --tries);
	if (err)
		goto out;

	/* If the block held metadata before, buffers for it can still be
	 * dirty and would be written over the file's data later. */
	clean_bdev_aliases(vol->bdev, advfs_blk_to_lin(vdblk, sb),
	    ADVFS_PGSZ >> sb->s_blocksize_bits);

	if (zero)
		err = blkdev_issue_zeroout(vol->bdev,
		    (sector_t)vdblk * (ADVFS_PGSZ >> SECTOR_SHIFT),
		    ADVFS_PGSZ >> SECTOR_SHIFT, GFP_NOFS, 0);
	if (!err)
		err = advfs_extent_insert(ii, fob, vdblk, vol->vd_index);
	if (err) {
		advfs_extent_give(vol, vdblk, 1);
	} else {
		advfs_pending_add(ii, vol->vd_index, vdblk, 1);
		inode_add_bytes(inode, ADVFS_PGSZ);
	}
out:
	mutex_unlock(&ii->xt_lock);

	if (!err) {
		mark_inode_dirty(inode);
		return 1;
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
	advfs_tdir_pg_t *tdir;
	int rc;

	if (tag_num >= ADVFS_TD_TAGS_PG)
		return -EINVAL;

	tdir = kmalloc(sizeof(*tdir), GFP_KERNEL);
	if (!tdir)
		return -ENOMEM;

	rc = advfs_tagdir_vol(sbi)->io.read(advfs_tagdir_vol(sbi)->io.ctx,
	    (uint64_t)sbi->tagdir_blk * ADVFS_PGSZ,
	    tdir, sizeof(*tdir));
	if (rc != ADVFS_E_OK) {
		kfree(tdir);
		return -EIO;
	}

	/* A free slot has no mcell: bfMCId is the free list link there */
	rc = (tdir->tMapA[tag_num].u.inuse.seqNo & ADVFS_TD_IN_USE) ?
	    0 : -ENOENT;
	*mcid_out = tdir->tMapA[tag_num].u.inuse.bfMCId;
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

	rc = advfs_bmt_read_page(&advfs_vol1(sbi)->io,
	    advfs_vol1(sbi)->bmt_blk + mcid.page, bmt);
	if (rc != ADVFS_E_OK) {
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

	/* C8+M1: NULL guard (defense-in-depth for RO mount) + return check */
	if (!advfs_vol1(sbi)->io.write) {
		kfree(bmt);
		return -EROFS;
	}
	if (advfs_vol1(sbi)->io.write(advfs_vol1(sbi)->io.ctx,
	    (uint64_t)(advfs_vol1(sbi)->bmt_blk + mcid.page) * ADVFS_PGSZ,
	    bmt, sizeof(*bmt)) != ADVFS_E_OK) {
		kfree(bmt);
		return -EIO;
	}
	kfree(bmt);
	return 0;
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

	/* C8+M1: NULL guard (defense-in-depth for RO mount) + return check */
	if (!advfs_vol1(sbi)->io.write) {
		kfree(bmt);
		return -EROFS;
	}
	if (advfs_vol1(sbi)->io.write(advfs_vol1(sbi)->io.ctx,
	    (uint64_t)(advfs_vol1(sbi)->bmt_blk + mcid.page) * ADVFS_PGSZ,
	    bmt, sizeof(*bmt)) != ADVFS_E_OK) {
		kfree(bmt);
		return -EIO;
	}
	kfree(bmt);
	return 0;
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

	err = advfs_bmt_read_page(&advfs_vol1(sbi)->io,
	    advfs_vol1(sbi)->bmt_blk + mcid.page, bmt);
	if (err != ADVFS_E_OK) {
		kfree(bmt);
		return 0;
	}

	mc = &bmt->bsMCA[mcid.cell];
	xhdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
	if (!xhdr) {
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

	/* C8+M1: NULL guard (defense-in-depth for RO mount) + return check */
	if (!advfs_vol1(sbi)->io.write) {
		kfree(bmt);
		return -EROFS;
	}
	if (advfs_vol1(sbi)->io.write(advfs_vol1(sbi)->io.ctx,
	    (uint64_t)(advfs_vol1(sbi)->bmt_blk + mcid.page) * ADVFS_PGSZ,
	    bmt, sizeof(*bmt)) != ADVFS_E_OK) {
		kfree(bmt);
		return -EIO;
	}
	kfree(bmt);
	return 0;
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

	err = advfs_bmt_read_page(&advfs_vol1(sbi)->io,
	    advfs_vol1(sbi)->bmt_blk + mcid.page, bmt);
	if (err != ADVFS_E_OK) {
		kfree(bmt);
		return 0;
	}

	mc = &bmt->bsMCA[mcid.cell];
	xhdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
	if (!xhdr) {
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

	/* C8+M1: NULL guard (defense-in-depth for RO mount) + return check */
	if (!advfs_vol1(sbi)->io.write) {
		kfree(bmt);
		return -EROFS;
	}
	if (advfs_vol1(sbi)->io.write(advfs_vol1(sbi)->io.ctx,
	    (uint64_t)(advfs_vol1(sbi)->bmt_blk + mcid.page) * ADVFS_PGSZ,
	    bmt, sizeof(*bmt)) != ADVFS_E_OK) {
		kfree(bmt);
		return -EIO;
	}
	kfree(bmt);
	return 0;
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

/* A mcell of a file: its volume and its place in that volume's BMT */
struct advfs_cell_ref {
	uint32_t		vd;
	advfs_mcell_id_t	id;
};

static bool advfs_cell_set(const struct advfs_cell_ref *c)
{
	return c->id.page != 0 || c->id.cell != 0;
}

/*
 * The BSR_XTRA_XTNTS record of a mcell and the number of entries in it.
 * NULL if there is none or if it is too short for the count it states.
 */
static const advfs_xtra_xt_t *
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

	if (!vol || c->id.cell >= ADVFS_BSPG_CELLS ||
	    c->id.page >= vol->bmt_pg_count) {
		*err = -EUCLEAN;
		return NULL;
	}
	if (advfs_bmt_read_page(&vol->io, vol->bmt_blk + c->id.page,
	    bmt) != ADVFS_E_OK) {
		*err = -EIO;
		return NULL;
	}
	return &bmt->bsMCA[c->id.cell];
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
		hit->vdBlk = ADVFS_R32(x[i].vdBlk);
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
    uint32_t *vdblk_out)
{
	advfs_kern_extent_t hit = { .vdBlk = ADVFS_XTNT_TERM };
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

	if (!advfs_vdblk_mapped(hit.vdBlk))
		return -EUCLEAN;
	*vol_out = advfs_extent_volume(sbi, hit.vdIndex);
	*vdblk_out = hit.vdBlk + (page - hit.bfPage);
	if (!*vol_out || ((*vol_out)->vd_blk_cnt &&
	    *vdblk_out >= (*vol_out)->vd_blk_cnt))
		return -EUCLEAN;
	return 0;
}

/* Make the record area of a chain mcell one BSR_XTRA_XTNTS record */
static void advfs_xtra_fill(advfs_mcell_t *mc, const advfs_kern_extent_t *xt,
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
		xtra->bsXA[i].bfPage = ADVFS_W32(xt[i].bfPage);
		xtra->bsXA[i].vdBlk = ADVFS_W32(xt[i].vdBlk);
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
	fst->advfs_st_mode  = ADVFS_W32(inode->i_mode);
	fst->advfs_st_uid   = ADVFS_W32(i_uid_read(inode));
	fst->advfs_st_gid   = ADVFS_W32(i_gid_read(inode));
	fst->advfs_st_nlink = ADVFS_W32(inode->i_nlink);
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
	if (!vol || ii->primary_mcid.cell >= ADVFS_BSPG_CELLS ||
	    ii->primary_mcid.page >= vol->bmt_pg_count)
		return -EUCLEAN;

	bh = advfs_ftx_pin_page(sbi, parent, vol->bdev,
	    vol->bmt_blk + ii->primary_mcid.page);
	if (!bh)
		return -EIO;
	bmt = advfs_ftx_pin_buf(parent, bh);
	if (!bmt)
		return -EIO;

	/* Old images have files without attributes */
	fst = advfs_stat_rec(&bmt->bsMCA[ii->primary_mcid.cell]);
	if (!fst)
		return 0;
	advfs_stat_fill(inode, fst);
	advfs_ftx_mark_dirty(parent, bh);

	err = advfs_ftx_start(sbi, parent, &child);
	if (err)
		return err;
	return advfs_ftx_done_cell(sbi, &child, vol, ii->primary_mcid.page,
	    bmt, ii->primary_mcid.cell);
}

/*
 * Put the inode attributes and the first ADVFS_BMT_XTNTS map entries into
 * the primary mcell, and the head of the mcell chain if chain is given.
 * -ENODATA: the mcell has no BMTR_FS_STAT, so there is nothing to persist.
 */
static int advfs_primary_fill(struct inode *inode, advfs_mcell_t *mc,
    const struct advfs_cell_ref *chain)
{
	struct advfs_inode_info *ii = ADVFS_I(inode);
	const advfs_mcell_rec_t *xhdr;
	advfs_fs_stat_t *fst;

	fst = advfs_stat_rec(mc);
	if (!fst)
		return -ENODATA;
	fst->advfs_st_size = ADVFS_W64(i_size_read(inode));
	advfs_stat_fill(inode, fst);

	xhdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
	if (xhdr && xhdr->bCnt >=
	    sizeof(advfs_mcell_rec_t) + sizeof(advfs_extent_rec_t)) {
		advfs_extent_rec_t *xr = (advfs_extent_rec_t *)
		    ((advfs_mcell_rec_t *)xhdr + 1);
		const struct advfs_xt_map *map = advfs_xt_locked(ii);
		uint32_t n = min_t(uint32_t, map ? map->count : 0,
		    ADVFS_BMT_XTNTS);
		uint32_t xi;

		xr->firstXtnt.xCnt = ADVFS_W16(n);
		for (xi = 0; xi < n; xi++) {
			xr->firstXtnt.bsXA[xi].bfPage =
			    ADVFS_W32(map->e[xi].bfPage);
			xr->firstXtnt.bsXA[xi].vdBlk =
			    ADVFS_W32(map->e[xi].vdBlk);
		}
		if (chain) {
			xr->chainVdIndex = ADVFS_W32(chain->vd);
			xr->chainMCId = chain->id;
		}
	} else if (chain) {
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
	plan->pos = min_t(uint32_t, count, ADVFS_BMT_XTNTS);
	if (!advfs_cell_set(&cur))
		return 0;

	bmt = kmalloc(sizeof(*bmt), GFP_NOFS);
	if (!bmt)
		return -ENOMEM;

	for (;;) {
		const advfs_mcell_t *mc;
		const advfs_xtra_xt_t *xtra;
		struct advfs_cell_ref next;
		uint32_t n, i;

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

		for (i = 0; i < n && plan->pos + i < count; i++) {
			if (ADVFS_R32(xtra->bsXA[i].bfPage) !=
			    xt[plan->pos + i].bfPage ||
			    ADVFS_R32(xtra->bsXA[i].vdBlk) !=
			    xt[plan->pos + i].vdBlk)
				break;
		}

		if (plan->pos == count || (i < n && advfs_cell_set(&next))) {
			plan->stale = cur;
			break;
		}
		plan->tail = cur;
		plan->depth = depth;
		if (i < n || (!advfs_cell_set(&next) &&
		    plan->pos + n < count && n < ADVFS_BMT_XTRA_XTNTS)) {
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

/* Free the chain of BSR_XTRA_XTNTS mcells that starts at *from. On return
 * *from is the first mcell that is still allocated and worth a retry. */
static int advfs_xtra_free_chain(struct super_block *sb,
    struct advfs_cell_ref *from, advfs_tag_t tag)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol = advfs_vol1(sbi);	/* as advfs_mcell_free() */
	struct advfs_cell_ref cur = *from;
	advfs_bmt_page_t *bmt;
	uint32_t depth = 0;
	int err = 0;

	bmt = kmalloc(sizeof(*bmt), GFP_NOFS);
	if (!bmt)
		return -ENOMEM;

	while (!err && advfs_cell_set(&cur)) {
		struct advfs_ftx_handle handle;
		uint32_t n;

		err = advfs_ftx_start(sbi, FTX_NILH, &handle);
		if (err)
			break;

		/* A few mcells per transaction: each one can pin a page */
		for (n = 0; n < FTX_MAX_PINS / 2 && advfs_cell_set(&cur);
		    n++) {
			const advfs_mcell_t *mc;
			uint32_t cnt;
			int rerr = -EUCLEAN;

			/* Only free what belongs to this file */
			mc = depth++ < ADVFS_MAX_CHAIN_DEPTH &&
			    cur.vd == vol->vd_index ?
			    advfs_xtra_read(sbi, &cur, bmt, &rerr) : NULL;
			if (!mc || mc->tag.num != tag.num ||
			    mc->tag.seq != tag.seq ||
			    !advfs_xtra_rec(mc, &cnt)) {
				err = rerr;
				break;
			}

			err = advfs_mcell_free(sb, &handle, cur.id);
			if (err)
				break;
			cur = advfs_xtra_next(mc, &cur);
		}

		if (err && err != -EUCLEAN) {
			advfs_ftx_fail(sbi, &handle);
			break;
		}
		/* Mcells freed before an unusable one stay freed */
		if (advfs_ftx_done(sbi, &handle, FTA_FS_REMOVE_V1,
		    NULL, 0, NULL, 0)) {
			err = -EIO;
			break;
		}
		*from = cur;
	}
	kfree(bmt);

	/* No retry gets past a mcell that is not this file's */
	if (err == -EUCLEAN)
		memset(from, 0, sizeof(*from));
	return err;
}

/*
 * Free the BSR_XTRA_XTNTS mcells of a removed file whose tag was tag_num.
 * The primary mcell and the tag are gone by now, so a crash leaves mcells
 * without an owner for fsck and never a file whose chain names freed mcells.
 * What could not be freed stays in ii for the next call.
 */
void advfs_xtra_free(struct super_block *sb, struct advfs_inode_info *ii,
    uint32_t tag_num)
{
	struct advfs_cell_ref head = { ii->xtra_vd, ii->xtra_mcid };
	advfs_tag_t tag = ii->tag;
	int err;

	if (!advfs_cell_set(&head))
		return;

	tag.num = tag_num;
	err = advfs_xtra_free_chain(sb, &head, tag);
	ii->xtra_vd = head.vd;
	ii->xtra_mcid = head.id;

	if (err)
		pr_warn_ratelimited("tag %u: extent mcells not freed (%d)\n",
		    sb->s_id, tag_num, err);
}

/*
 * Allocate mcells for xt[0..count) and chain them, the last one first, so
 * that every new mcell names its successor when it is written. Nothing
 * points at the new chain yet: a crash or an error leaves the file as it
 * was. *head is the first mcell of what has been allocated so far.
 */
static int advfs_xtra_grow(struct inode *inode, const advfs_kern_extent_t *xt,
    uint32_t count, struct advfs_cell_ref *head)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	/* advfs_mcell_alloc_xtra() allocates on volume 1 */
	struct advfs_volume *vol = advfs_vol1(sbi);
	uint32_t k = DIV_ROUND_UP(count, ADVFS_BMT_XTRA_XTNTS);

	while (k--) {
		uint32_t start = k * ADVFS_BMT_XTRA_XTNTS;
		struct advfs_ftx_handle handle, child;
		struct buffer_head *bh;
		advfs_bmt_page_t *bmt;
		advfs_mcell_id_t mcid;
		advfs_mcell_t *mc;
		int err;

		err = advfs_ftx_start(sbi, FTX_NILH, &handle);
		if (err)
			return err;

		err = advfs_mcell_alloc_xtra(sb, &handle, ii->tag, &mcid);
		if (err)
			goto fail;

		err = -EIO;
		bh = advfs_ftx_pin_page(sbi, &handle, vol->bdev,
		    vol->bmt_blk + mcid.page);
		if (!bh)
			goto fail;
		bmt = advfs_ftx_pin_buf(&handle, bh);
		if (!bmt)
			goto fail;

		mc = &bmt->bsMCA[mcid.cell];
		advfs_xtra_fill(mc, xt + start, min_t(uint32_t,
		    count - start, ADVFS_BMT_XTRA_XTNTS));
		if (advfs_cell_set(head)) {
			mc->nextVdIndex = ADVFS_W16(head->vd);
			mc->nextMCId = head->id;
		}
		advfs_ftx_mark_dirty(&handle, bh);

		err = advfs_ftx_start(sbi, &handle, &child);
		if (!err)
			err = advfs_ftx_done_cell(sbi, &child, vol, mcid.page,
			    bmt, mcid.cell);
		if (err)
			goto fail;

		err = advfs_ftx_done(sbi, &handle, FTA_BS_BMT_PUT_REC_V1,
		    NULL, 0, NULL, 0);
		if (err)
			return err;

		head->vd = vol->vd_index;
		head->id = mcid;
		continue;
fail:
		advfs_ftx_fail(sbi, &handle);
		return err;
	}
	return 0;
}

/*
 * One transaction for everything that makes the inode on disk the inode in
 * memory: the attributes and first map entries in the primary mcell, the
 * new entries of the last chain mcell, and the link to the mcells that
 * advfs_xtra_grow() prepared, which takes the place of the link to the ones
 * that are dropped. The size never gets ahead of the map.
 */
static int advfs_inode_commit(struct inode *inode,
    const struct advfs_xtra_plan *plan, const advfs_kern_extent_t *xt,
    uint32_t n, const struct advfs_cell_ref *grown)
{
	/* grown can be empty: then the chain ends where plan->stale was */
	bool relink = advfs_cell_set(grown) || advfs_cell_set(&plan->stale);
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	bool has_tail = advfs_cell_set(&plan->tail);
	struct advfs_ftx_handle handle, child;
	struct advfs_volume *vol;
	struct buffer_head *bh;
	advfs_bmt_page_t *bmt;
	int err;

	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		return err;

	err = -EUCLEAN;
	vol = advfs_extent_volume(sbi, ii->primary_vd);
	if (!vol || ii->primary_mcid.cell >= ADVFS_BSPG_CELLS ||
	    ii->primary_mcid.page >= vol->bmt_pg_count)
		goto fail;

	err = -EIO;
	bh = advfs_ftx_pin_page(sbi, &handle, vol->bdev,
	    vol->bmt_blk + ii->primary_mcid.page);
	if (!bh)
		goto fail;
	bmt = advfs_ftx_pin_buf(&handle, bh);
	if (WARN_ON_ONCE(!bmt))
		goto fail;

	err = advfs_primary_fill(inode, &bmt->bsMCA[ii->primary_mcid.cell],
	    relink && !has_tail ? grown : NULL);
	if (err)
		goto fail;
	advfs_ftx_mark_dirty(&handle, bh);

	err = advfs_ftx_start(sbi, &handle, &child);
	if (!err)
		err = advfs_ftx_done_cell(sbi, &child, vol,
		    ii->primary_mcid.page, bmt, ii->primary_mcid.cell);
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

		err = -EIO;
		bh = advfs_ftx_pin_page(sbi, &handle, vol->bdev,
		    vol->bmt_blk + plan->tail.id.page);
		if (!bh)
			goto fail;
		bmt = advfs_ftx_pin_buf(&handle, bh);
		if (!bmt)
			goto fail;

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
			mc->nextVdIndex = ADVFS_W16(grown->vd);
			mc->nextMCId = grown->id;
		}
		advfs_ftx_mark_dirty(&handle, bh);

		err = advfs_ftx_start(sbi, &handle, &child);
		if (!err)
			err = advfs_ftx_done_cell(sbi, &child, vol,
			    plan->tail.id.page, bmt, plan->tail.id.cell);
		if (err)
			goto fail;
	}

	return advfs_ftx_done(sbi, &handle, FTA_BS_BMT_PUT_REC_V1,
	    NULL, 0, NULL, 0);

fail:
	advfs_ftx_fail(sbi, &handle);
	return err;
}

/* Write the inode and its extent map. -ENODATA if the mcell has no record for
 * the attributes; the map is not written then either. */
int advfs_store_inode(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_inode_info *ii = ADVFS_I(inode);
	struct advfs_cell_ref grown = { 0 };
	struct advfs_xtra_plan plan;
	const struct advfs_xt_map *map;
	const advfs_kern_extent_t *xt;
	uint32_t count, n = 0, i;
	int err;

	/* C10 (ko): RO mount has io.write=NULL; VFS should not call
	 * write_inode, but guard defensively. */
	if (sb_rdonly(sb))
		return 0;

	/* Serializes with extent growth, with another write of this inode
	 * and with unlink, which frees the mcells this function writes. */
	mutex_lock(&ii->xt_lock);

	/* Freed by unlink: the mcells can be another file's by now */
	if (smp_load_acquire(&ii->tag.num) == 0) {
		mutex_unlock(&ii->xt_lock);
		return 0;
	}

	/* Before the map, so that no crash leaves the file with blocks that
	 * the allocator would give to another one */
	err = advfs_pending_commit(inode);
	if (err)
		goto out;

	map = advfs_xt_locked(ii);
	xt = map ? map->e : NULL;
	count = map ? map->count : 0;

	/* The map on disk has no volume per extent. An extent is read back
	 * as being on the volume of the mcell that lists it, and new chain
	 * mcells are only allocated on volume 1. */
	for (i = 0; i + 1 < count; i++) {
		if (!advfs_vdblk_mapped(xt[i].vdBlk) ||
		    xt[i].vdIndex == advfs_vol1(ADVFS_SB(sb))->vd_index)
			continue;
		pr_warn_ratelimited("tag %u: extent on volume %u is stored as volume %u, unreadable after remount\n",
		    sb->s_id, ii->tag.num, xt[i].vdIndex,
		    advfs_vol1(ADVFS_SB(sb))->vd_index);
		break;
	}

	err = advfs_xtra_plan(inode, xt, count, &plan);
	if (!err) {
		uint32_t pos = plan.pos;

		if (plan.rewrite) {
			n = min_t(uint32_t, count - pos, ADVFS_BMT_XTRA_XTNTS);
			pos += n;
		}
		if (plan.depth + DIV_ROUND_UP(count - pos,
		    ADVFS_BMT_XTRA_XTNTS) > ADVFS_MAX_CHAIN_DEPTH)
			err = -EFBIG;
		else
			err = advfs_xtra_grow(inode, xt + pos, count - pos,
			    &grown);
	}
	if (!err)
		err = advfs_inode_commit(inode, &plan, xt + plan.pos, n,
		    &grown);

	if (err) {
		/* Nothing names the new mcells */
		if (advfs_cell_set(&grown) &&
		    advfs_xtra_free_chain(sb, &grown, ii->tag))
			pr_warn_ratelimited("tag %u: unused extent mcells not freed\n",
			    sb->s_id, ii->tag.num);
	} else {
		bool stale = advfs_cell_set(&plan.stale);

		if (!advfs_cell_set(&plan.tail) &&
		    (stale || advfs_cell_set(&grown))) {
			ii->xtra_vd = grown.vd;
			ii->xtra_mcid = grown.id;
		}
		if (stale && advfs_xtra_free_chain(sb, &plan.stale, ii->tag))
			pr_warn_ratelimited("tag %u: replaced extent mcells not freed\n",
			    sb->s_id, ii->tag.num);
	}
out:
	mutex_unlock(&ii->xt_lock);

	if (err && err != -ENODATA)
		pr_err_ratelimited("tag %u: inode not written (%d)\n",
		    sb->s_id, ii->tag.num, err);
	return err;
}

int advfs_write_inode(struct inode *inode, struct writeback_control *wbc)
{
	int err = advfs_store_inode(inode);

	return err == -ENODATA ? 0 : err;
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
	mutex_init(&ii->xt_lock);	/* C6 fix */
	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_fill_inode -- populate inode from on-disk structures          */
/* ------------------------------------------------------------------ */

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
	uint32_t total_pages, mapped_pages, i;
	int have_fst = 0;
	int err;

	td_page = ii->tag.num / ADVFS_TD_TAGS_PG;
	td_slot = ii->tag.num % ADVFS_TD_TAGS_PG;

	mutex_lock(&sbi->scratch_lock);

	/* Phase A: Tag directory lookup.
	 * tagdir_blk is in ADVFS page units from BSR_XTNTS.
	 * Each tag dir page is ADVFS_PGSZ bytes. */
	err = advfs_tagdir_vol(sbi)->io.read(advfs_tagdir_vol(sbi)->io.ctx,
	    (uint64_t)(sbi->tagdir_blk + td_page) * ADVFS_PGSZ,
	    sbi->scratch_buf, ADVFS_PGSZ);
	if (err != ADVFS_E_OK) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_err(sb, "tag dir read failed for tag %u\n", ii->tag.num);
		return -EIO;
	}

	tdir = (advfs_tdir_pg_t *)sbi->scratch_buf;
	if (advfs_tdir_pg_hdr_validate(&tdir->tpPgHdr) != ADVFS_E_OK) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_corrupt(sb, "tag dir page %u validation failed\n", td_page);
		return -EUCLEAN;
	}
	if (td_slot >= ADVFS_TD_TAGS_PG) {
		mutex_unlock(&sbi->scratch_lock);
		return -ESTALE;
	}

	trec = tdir->tMapA[td_slot];
	if (!(ADVFS_R16(trec.u.inuse.seqNo) & ADVFS_TD_IN_USE)) {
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
		err = advfs_bmt_read_page(&vol->io,
		    vol->bmt_blk + ii->primary_mcid.page,
		    sbi->scratch_buf);
	}
	if (err != ADVFS_E_OK) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_err(sb, "BMT read failed for tag %u (page %u)\n",
		    ii->tag.num, ii->primary_mcid.page);
		return -EIO;
	}

	if (ii->primary_mcid.cell >= ADVFS_BSPG_CELLS) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_corrupt(sb, "invalid mcell index %u for tag %u\n",
		    ii->primary_mcid.cell, ii->tag.num);
		return -EUCLEAN;
	}

	mc = &sbi->scratch_buf->bsMCA[ii->primary_mcid.cell];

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
			    ADVFS_R32(xr->firstXtnt.bsXA[xi].vdBlk);
			map->e[xi].vdIndex = ii->primary_vd;
		}
		/* From here on evict frees it */
		rcu_assign_pointer(ii->xt, map);
	}
	ii->xtra_vd = 0;
	ii->xtra_mcid.page = 0;
	ii->xtra_mcid.cell = 0;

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
			int crc;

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
				crc = advfs_bmt_read_page(&cvol->io,
				    cvol->bmt_blk + chain_pg, cbmt);
			}
			if (crc != ADVFS_E_OK) {
				kfree(cbmt);
				err = -EIO;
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
				e->vdBlk = ADVFS_R32(xtra->bsXA[xi].vdBlk);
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
			err = advfs_bmt_read_page(&vol->io,
			    vol->bmt_blk + ii->primary_mcid.page,
			    sbi->scratch_buf);
		}
		if (err != ADVFS_E_OK) {
			mutex_unlock(&sbi->scratch_lock);
			return -EIO;
		}
		mc = &sbi->scratch_buf->bsMCA[ii->primary_mcid.cell];
	}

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
		}
	}

	mutex_unlock(&sbi->scratch_lock);

	/* Size and blocks from the extents, the size only as a fallback */
	total_pages = map->count >= 2 ? map->e[map->count - 1].bfPage : 0;
	mapped_pages = 0;
	for (i = 0; i + 1 < map->count; i++) {
		if (advfs_vdblk_mapped(map->e[i].vdBlk))
			mapped_pages += map->e[i + 1].bfPage -
			    map->e[i].bfPage;
	}

	if (have_fst && advfs_fs_stat_validate(&fst) == ADVFS_E_OK) {
		/* Real attributes from BMTR_FS_STAT */
		struct timespec64 ts;

		inode->i_mode = ADVFS_R32(fst.advfs_st_mode);
		i_uid_write(inode, ADVFS_R32(fst.advfs_st_uid));
		i_gid_write(inode, ADVFS_R32(fst.advfs_st_gid));
		inode->i_size = (loff_t)ADVFS_R64(fst.advfs_st_size);
		if (inode->i_size < 0 || inode->i_size > sb->s_maxbytes) {
			advfs_corrupt(sb, "tag %u: impossible size %lld\n",
			    ii->tag.num, inode->i_size);
			return -EUCLEAN;
		}
		set_nlink(inode, ADVFS_R32(fst.advfs_st_nlink));
		inode->i_blocks = (blkcnt_t)mapped_pages * (ADVFS_PGSZ / 512);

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

		if (!have_fst)
			/* pr_fmt prepends "advfs (%s): " — sb->s_id fills
			 * that %s; ii->tag.num fills the format's %u. */
			pr_warn_once("tag %u has no BMTR_FS_STAT, using defaults\n",
			    sb->s_id, ii->tag.num);

		inode->i_mode = S_IFREG | 0444;
		set_nlink(inode, 1);
		inode->i_uid = GLOBAL_ROOT_UID;
		inode->i_gid = GLOBAL_ROOT_GID;
		inode->i_size = (loff_t)total_pages * ADVFS_PGSZ;
		inode->i_blocks = (blkcnt_t)mapped_pages * (ADVFS_PGSZ / 512);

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
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_iget                                                         */
/* ------------------------------------------------------------------ */

struct inode *advfs_iget(struct super_block *sb, advfs_tag_t tag)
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
	if (err) {
		iget_failed(inode);
		return ERR_PTR(err);
	}

	unlock_new_inode(inode);
	return inode;
}
