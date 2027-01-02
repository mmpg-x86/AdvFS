// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_unwritten.c -- blocks whose data could not be written.
 *
 * New blocks behind the end of a file on disk (safe_size) are not cleared when
 * the file gets them. That is fine as long as the size on disk only moves after
 * their data are there. If the write of the data fails, the page is clean
 * nevertheless and nobody writes it again. The same is true if the memory of a
 * page fails before it is written. Such a block has what another file
 * has left in it, and so the file remembers which ones these are:
 *
 *  - Reads that do not find it in the page cache see zeros.
 *  - The size on disk does not move over it.
 *  - Before the inode is stored, the block is cleared. If that works the block
 *    is like any other, and the size can move. If not, the next one who stores
 *    the inode tries again.
 *  - It is done with as well when a later write gets to the disk.
 *
 * Who has written the data has got the error, from fsync(). What was written
 * later, further up in the file, is not lost with them.
 *
 * Failed writes are noted before the pages leave writeback. So whoever has
 * waited for the pages finds them here, and no other write to the same block is
 * on its way.
 */

#include "advfs_unwritten.h"
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/pagemap.h>
#include <linux/slab.h>

/* None of the ranges overlaps another one or touches it. The start can be
 * inside a block: what is in front of it there is good. */
struct advfs_uw_range {
	struct list_head list;
	loff_t from, to;
};

static struct workqueue_struct *advfs_uw_wq;

/* Note that nothing good is on disk between from and to. */
static void advfs_uw_note(struct advfs_unwritten *uw, loff_t from, loff_t to)
{
	struct advfs_uw_range *new, *r, *next;
	unsigned long flags;
	LIST_HEAD(dead);

	new = kmalloc(sizeof(*new), GFP_NOFS | __GFP_NOFAIL);
	spin_lock_irqsave(&uw->lock, flags);
	from = max(from, uw->safe_size);
	if (from < to) {
		list_for_each_entry_safe(r, next, &uw->ranges, list) {
			if (r->from > to || r->to < from)
				continue;
			from = min(from, r->from);
			to = max(to, r->to);
			list_move(&r->list, &dead);
		}
		new->from = from;
		new->to = to;
		list_add(&new->list, &uw->ranges);
		new = NULL;
		smp_store_release(&uw->gen, uw->gen + 1);
	}
	spin_unlock_irqrestore(&uw->lock, flags);
	kfree(new);
	list_for_each_entry_safe(r, next, &dead, list)
		kfree(r);
}

/* What is between from and to is on disk now, or does not matter any more. */
static void advfs_uw_done(struct advfs_unwritten *uw, loff_t from, loff_t to)
{
	struct advfs_uw_range *spare, *r, *next;
	unsigned long flags;
	LIST_HEAD(dead);

	if (list_empty_careful(&uw->ranges))
		return;
	/* At most one range has something left on both sides */
	spare = kmalloc(sizeof(*spare), GFP_NOFS | __GFP_NOFAIL);
	spin_lock_irqsave(&uw->lock, flags);
	list_for_each_entry_safe(r, next, &uw->ranges, list) {
		if (r->from >= to || r->to <= from)
			continue;
		/* With an old lookup, a write would clear the block */
		smp_store_release(&uw->gen, uw->gen + 1);
		if (r->from < from && r->to > to) {
			spare->from = to;
			spare->to = r->to;
			r->to = from;
			list_add(&spare->list, &uw->ranges);
			spare = NULL;
			break;
		}
		if (r->from < from)
			r->to = from;
		else if (r->to > to)
			r->from = to;
		else
			list_move(&r->list, &dead);
	}
	spin_unlock_irqrestore(&uw->lock, flags);
	kfree(spare);
	list_for_each_entry_safe(r, next, &dead, list)
		kfree(r);
}

/* The file is not longer than size any more, or goes away with size 0. */
void advfs_uw_cut(struct inode *inode, struct advfs_unwritten *uw, loff_t size)
{
	unsigned long flags;

	spin_lock_irqsave(&uw->lock, flags);
	uw->safe_size = min(uw->safe_size, size);
	spin_unlock_irqrestore(&uw->lock, flags);
	advfs_uw_done(uw, round_up(size, i_blocksize(inode)), LLONG_MAX);
}

/* The data up to size are on disk, but for what has been noted. Returns -EIO if
 * safe_size cannot be size for that reason. */
int advfs_uw_advance(struct advfs_unwritten *uw, loff_t size)
{
	const struct advfs_uw_range *r;
	unsigned long flags;
	loff_t safe = size;

	spin_lock_irqsave(&uw->lock, flags);
	list_for_each_entry(r, &uw->ranges, list)
		safe = min(safe, r->from);
	uw->safe_size = max(uw->safe_size, safe);
	spin_unlock_irqrestore(&uw->lock, flags);
	return safe < size ? -EIO : 0;
}

/*
 * A lookup at pos for a read or a write, but not for writeback, has found
 * blocks. If their contents are not good, a read gets a hole, and a write clears
 * what it does not cover of the block.
 */
void advfs_uw_trim(struct inode *inode, struct advfs_unwritten *uw, loff_t pos,
    unsigned int flags, struct iomap *iomap)
{
	loff_t start = round_down(pos, i_blocksize(inode));
	loff_t end = iomap->offset + iomap->length;
	const struct advfs_uw_range *r;
	unsigned long irq;
	bool bad = false;

	if (list_empty_careful(&uw->ranges) || iomap->type != IOMAP_MAPPED)
		return;
	spin_lock_irqsave(&uw->lock, irq);
	list_for_each_entry(r, &uw->ranges, list) {
		/* A block with something good in it is read as it is */
		loff_t from = round_up(r->from, i_blocksize(inode));

		if (from > start && from < r->to) {
			end = min(end, from);
		} else if (from <= start && r->to > start) {
			end = min(end, r->to);
			bad = true;
		}
	}
	spin_unlock_irqrestore(&uw->lock, irq);

	iomap->length = end - iomap->offset;
	if (!bad)
		return;
	if (flags & (IOMAP_WRITE | IOMAP_ZERO | IOMAP_UNSHARE)) {
		iomap->flags |= IOMAP_F_NEW;
		return;
	}
	iomap->type = IOMAP_HOLE;
	iomap->addr = IOMAP_NULL_ADDR;
	iomap->flags = 0;
	iomap->offset = start;
	iomap->length = end - start;
}

/* ------------------------------------------------------------------ */
/* Clearing them                                                      */
/* ------------------------------------------------------------------ */

/* Clear the block at sector from byte off on */
static int advfs_uw_zero_tail(struct block_device *bdev, sector_t sector,
    u32 off, u32 size)
{
	void *buf = kmalloc(size, GFP_NOFS);
	struct bio *bio;
	int err, write;

	if (!buf)
		return -ENOMEM;
	for (write = err = 0; write < 2 && !err; write++) {
		bio = bio_alloc(bdev, 1, write ? REQ_OP_WRITE | REQ_SYNC :
		    REQ_OP_READ, GFP_NOFS);
		bio->bi_iter.bi_sector = sector;
		__bio_add_page(bio, virt_to_page(buf), size,
		    offset_in_page(buf));
		err = submit_bio_wait(bio);
		bio_put(bio);
		memset(buf + off, 0, size - off);
	}
	kfree(buf);
	return err;
}

static int advfs_uw_zero(struct inode *inode, loff_t pos, loff_t to,
    advfs_uw_begin_t begin)
{
	u32 size = i_blocksize(inode);
	loff_t next;
	int err;

	for (; pos < to; pos = next) {
		struct iomap iomap = { };
		u32 off = pos & (size - 1);
		sector_t sector;

		err = begin(inode, pos, to - pos, IOMAP_REPORT, &iomap, NULL);
		if (err)
			return err;
		next = min_t(loff_t, to, iomap.offset + iomap.length);
		if (off)
			next = min_t(loff_t, next, pos - off + size);
		if (iomap.type != IOMAP_MAPPED)
			continue;
		sector = (iomap.addr + (pos - off - iomap.offset)) >>
		    SECTOR_SHIFT;
		err = off ? advfs_uw_zero_tail(iomap.bdev, sector, off, size) :
		    blkdev_issue_zeroout(iomap.bdev, sector,
		    (next - pos) >> SECTOR_SHIFT, GFP_NOFS, 0);
		if (err)
			return err;
	}
	return 0;
}

/* The first range. False if there is none. */
static bool advfs_uw_first(struct advfs_unwritten *uw, loff_t *from, loff_t *to)
{
	const struct advfs_uw_range *r;
	unsigned long flags;

	*from = LLONG_MAX;
	spin_lock_irqsave(&uw->lock, flags);
	list_for_each_entry(r, &uw->ranges, list) {
		if (r->from < *from) {
			*from = r->from;
			*to = r->to;
		}
	}
	spin_unlock_irqrestore(&uw->lock, flags);
	return *from != LLONG_MAX;
}

/*
 * Clear what could not be written. With the page locked, nobody can write its
 * blocks meanwhile, and with map_lock they stay those of the file. The page
 * keeps what it has.
 */
static int advfs_uw_clear(struct inode *inode, struct advfs_unwritten *uw,
    struct mutex *map_lock, advfs_uw_begin_t begin)
{
	loff_t pos, to;

	while (advfs_uw_first(uw, &pos, &to)) {
		loff_t again = -1;
		struct folio *folio;
		int err = 0;

		folio = __filemap_get_folio(inode->i_mapping,
		    pos >> PAGE_SHIFT, FGP_LOCK | FGP_CREAT,
		    mapping_gfp_constraint(inode->i_mapping, GFP_NOFS));
		if (IS_ERR(folio))
			return PTR_ERR(folio);
		folio_wait_writeback(folio);
		mutex_lock(map_lock);
		/* It can have been written, or cut off */
		if (advfs_uw_first(uw, &again, &to) && again == pos) {
			to = min_t(loff_t, to, folio_pos(folio) +
			    folio_size(folio));
			err = advfs_uw_zero(inode, pos, to, begin);
			if (!err)
				advfs_uw_done(uw, pos, to);
		}
		mutex_unlock(map_lock);
		folio_unlock(folio);
		folio_put(folio);
		if (err)
			return err;
		cond_resched();
	}
	return 0;
}

int advfs_uw_fix(struct inode *inode, struct advfs_unwritten *uw,
    struct mutex *map_lock, advfs_uw_begin_t begin)
{
	int err = advfs_uw_clear(inode, uw, map_lock, begin);

	WRITE_ONCE(uw->err, err);
	return err;
}

/* ------------------------------------------------------------------ */
/* Writeback                                                          */
/* ------------------------------------------------------------------ */

/* Writeback has no place for the folio from pos on, and takes it for clean */
void advfs_uw_no_place(struct inode *inode, struct advfs_unwritten *uw,
    loff_t pos)
{
	struct folio *folio = filemap_get_folio(inode->i_mapping,
	    pos >> PAGE_SHIFT);
	loff_t to = pos + i_blocksize(inode);

	/* It is locked */
	if (!IS_ERR(folio)) {
		to = folio_pos(folio) + folio_size(folio);
		folio_put(folio);
	}
	advfs_uw_note(uw, pos, to);
}

/* For error_remove_folio: the memory of a page is bad. Its data are lost, also if
 * nobody has written them yet. The folio is locked. */
int advfs_uw_remove_folio(struct address_space *mapping, struct folio *folio,
    struct advfs_unwritten *uw)
{
	if (folio_test_dirty(folio))
		advfs_uw_note(uw, folio_pos(folio),
		    folio_pos(folio) + folio_size(folio));
	return generic_error_remove_folio(mapping, folio);
}

/* Until the last of these is finished, its pages keep the inode */
static void advfs_uw_work(struct work_struct *work)
{
	struct advfs_unwritten *uw =
	    container_of(work, struct advfs_unwritten, work);
	struct iomap_ioend *ioend, *next;
	unsigned long flags;
	LIST_HEAD(todo);

	spin_lock_irqsave(&uw->lock, flags);
	list_splice_init(&uw->ioends, &todo);
	spin_unlock_irqrestore(&uw->lock, flags);

	list_for_each_entry_safe(ioend, next, &todo, io_list) {
		int err = blk_status_to_errno(ioend->io_bio.bi_status);
		loff_t from = ioend->io_offset;
		loff_t to = round_up(from + ioend->io_size,
		    i_blocksize(ioend->io_inode));

		list_del_init(&ioend->io_list);
		if (err)
			advfs_uw_note(uw, from, to);
		else
			advfs_uw_done(uw, from, to);
		iomap_finish_ioends(ioend, err);
		cond_resched();
	}
}

/* For the bi_end_io function of advfs_uw_wants() */
void advfs_uw_end_bio(struct bio *bio, struct advfs_unwritten *uw)
{
	unsigned long flags;

	spin_lock_irqsave(&uw->lock, flags);
	if (list_empty(&uw->ioends))
		queue_work(advfs_uw_wq, &uw->work);
	list_add_tail(&iomap_ioend_from_bio(bio)->io_list, &uw->ioends);
	spin_unlock_irqrestore(&uw->lock, flags);
}

/* Is this about to write blocks whose contents are not known to be good? Then
 * advfs_uw_end_bio() has to know how that ends. */
bool advfs_uw_wants(struct advfs_unwritten *uw, const struct iomap_ioend *ioend)
{
	unsigned long flags;
	bool res;

	spin_lock_irqsave(&uw->lock, flags);
	res = ioend->io_offset + ioend->io_size > uw->safe_size;
	spin_unlock_irqrestore(&uw->lock, flags);
	return res;
}

void advfs_uw_init_inode(struct advfs_unwritten *uw)
{
	spin_lock_init(&uw->lock);
	INIT_LIST_HEAD(&uw->ranges);
	INIT_LIST_HEAD(&uw->ioends);
	INIT_WORK(&uw->work, advfs_uw_work);
	uw->safe_size = 0;
	uw->gen = 0;
	uw->err = 0;
}

int advfs_uw_init(void)
{
	advfs_uw_wq = alloc_workqueue("advfs-written",
	    WQ_MEM_RECLAIM | WQ_UNBOUND, 0);
	return advfs_uw_wq ? 0 : -ENOMEM;
}

void advfs_uw_exit(void)
{
	destroy_workqueue(advfs_uw_wq);
}
