// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_iomap.c -- iomap callbacks for buffered I/O, writeback, and mmap.
 *
 * Phase 2 Step 2.1: iomap_begin resolves cached extent map to physical
 * addresses for both reads and writes. Overwrite of existing blocks only;
 * allocation deferred to Step 2.2.
 *
 * Phase 4.2: per-extent I/O routing via advfs_kern_extent_t.vdIndex.
 * Each extent carries the volume it lives on; iomap->bdev is set
 * per-extent, not per-inode.
 *
 * Reads, page faults and writeback look the map up without i_rwsem. Writes
 * and write faults allocate with advfs_extent_fill(), which takes xt_lock.
 */

#include "advfs_internal.h"
#include <linux/iomap.h>

/* What the mapping of a page depends on */
static u64 advfs_map_cookie(struct inode *inode)
{
	const struct advfs_inode_info *ii = ADVFS_I(inode);

	return (u64)smp_load_acquire(&ii->uw.gen) << 32 |
	    smp_load_acquire(&ii->xt_gen);
}

/*
 * A long write keeps its mapping while it waits for writeback, and its next
 * page can fail to be written and leave the page cache meanwhile. The rest of
 * the block must not come from the disk then. With the folio locked.
 */
static bool advfs_iomap_valid(struct inode *inode, const struct iomap *iomap)
{
	return iomap->validity_cookie == advfs_map_cookie(inode);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
const struct iomap_write_ops advfs_write_ops = {
	.iomap_valid = advfs_iomap_valid,
};
#else
static const struct iomap_folio_ops advfs_folio_ops = {
	.iomap_valid = advfs_iomap_valid,
};
#endif

/* With IOMAP_REPORT it is where the blocks are, whatever they have in them */
int advfs_iomap_begin(struct inode *inode, loff_t pos, loff_t length,
    unsigned flags, struct iomap *iomap, struct iomap *srcmap)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	advfs_fob_t fob = advfs_to_blks(sbi, pos);
	loff_t page_start = advfs_to_bytes(sbi, fob);
	const advfs_kern_extent_t *kxt;
	const struct advfs_xt_map *map;
	struct advfs_volume *vol;
	loff_t start, end;
	advfs_blk_t vdblk = 0;
	uint32_t vd_index = ii->primary_vd;	/* a hole needs some volume */
	bool boundary = false;
	int new = 0;			/* pages that were a hole */
	bool clear = false;		/* and have zeros on disk now */

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 17, 0)
	if (flags & (IOMAP_WRITE | IOMAP_ZERO))
		iomap->folio_ops = &advfs_folio_ops;
#endif
	if (advfs_is_shutdown(sb))
		return -EIO;
	if (pos >= sb->s_maxbytes)
		return -EFBIG;

again:
	start = page_start;
	end = sb->s_maxbytes;

	/* Take what is needed from the map before it can be replaced. An old
	 * number with a new map only costs another lookup. */
	iomap->validity_cookie = advfs_map_cookie(inode);
	rcu_read_lock();
	map = rcu_dereference(ii->xt);
	kxt = advfs_kern_extent_lookup(map, fob);
	if (kxt) {
		vdblk = kxt->vdBlk;
		vd_index = kxt->vdIndex;
		start = advfs_to_bytes(sbi, kxt->bfPage);
		end = advfs_to_bytes(sbi, READ_ONCE(kxt[1].bfPage));
		boundary = kxt > map->e && kxt[-1].vdIndex != vd_index;
	} else if (map) {
		uint32_t i;

		/* The hole ends at the next extent, if there is one. It must
		 * be reported as a whole: fiemap asks for all offsets a file
		 * can have, and a page at a time that never ends. */
		for (i = advfs_xt_behind(map, fob); i + 1 < map->count; i++) {
			if (!advfs_blk_mapped(map->e[i].vdBlk))
				continue;
			end = min_t(loff_t, end,
			    advfs_to_bytes(sbi, map->e[i].bfPage));
			break;
		}
	}
	rcu_read_unlock();

	if (!kxt && (flags & IOMAP_WRITE) && !new) {
		/* A write that starts a page past the end of the file leaves
		 * nothing in it visible that has not been written: the rest
		 * stays past the end until a write that extends the file
		 * clears it. Everything else needs a page of zeros. */
		uint32_t count = advfs_to_blks_up(sbi, min_t(loff_t,
		    pos - page_start + length, ADVFS_FILL_BYTES));
		int ret;

		clear = pos > page_start || page_start < i_size_read(inode);
		ret = advfs_extent_fill(inode, fob, count, NULL, clear);
		if (ret < 0)
			return ret;
		new = ret;
		goto again;
	}

	vol = advfs_extent_volume(sbi, vd_index);
	if (!vol) {
		advfs_corrupt(sb, "ino %llu: corrupt vdIndex %u in extent\n",
		    (unsigned long long)inode->i_ino, vd_index);
		return -EUCLEAN;
	}
	iomap->bdev = vol->bdev;

	if (!kxt) {
		if (WARN_ON_ONCE(flags & IOMAP_WRITE))
			return -EIO;
		iomap->type = IOMAP_HOLE;
		iomap->addr = IOMAP_NULL_ADDR;
		iomap->offset = start;
		iomap->length = end - start;
		return 0;
	}

	if (WARN_ON_ONCE(vdblk == 0))
		return -EIO;

	if (new) {
		/* Only these pages are, not the run that they are part of.
		 * A truncate cannot have made the run shorter: it waits for
		 * the inode lock, or the folio lock of a page fault. */
		vdblk += fob - advfs_to_blks(sbi, start);
		start = page_start;
		end = page_start + advfs_to_bytes(sbi, new);
		/* A direct write clears the rest of its blocks. One through
		 * the page cache must not get the flag: it can wait before
		 * its last block, and by then mmap can have put data into the
		 * rest of that, which are on disk and nowhere else. It takes
		 * the rest from the disk, or zeros behind the end. */
		if ((flags & IOMAP_DIRECT) && !clear)
			iomap->flags |= IOMAP_F_NEW;
	}

	/* An O_DSYNC direct write can need more than its data on disk: the
	 * size, the map, or zeros in front of it. Without this flag it may
	 * do with writing through and not call fsync. I_SYNC because the
	 * inode is marked clean before it is written. */
	if ((flags & IOMAP_WRITE) && (flags & IOMAP_DIRECT)) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
		unsigned long state = inode_state_read_once(inode);
#else
		unsigned long state = READ_ONCE(inode->i_state);
#endif

		if (new || READ_ONCE(ii->unsaved) ||
		    pos + length > i_size_read(inode) ||
		    i_size_read(inode) > READ_ONCE(ii->uw.safe_size) ||
		    (state & (I_DIRTY_DATASYNC | I_SYNC)))
			iomap->flags |= IOMAP_F_DIRTY;
#ifdef ADVFS_ATOMIC_WRITES
		/* It is in one block, see atomic_max */
		if (flags & IOMAP_ATOMIC)
			iomap->flags |= IOMAP_F_ATOMIC_BIO;
#endif
	}

	/* Writeback adds to a bio what has the next sector number, and does
	 * not look if that is on the same device */
	if (boundary)
		iomap->flags |= IOMAP_F_BOUNDARY;

	iomap->type = IOMAP_MAPPED;
	iomap->offset = start;
	iomap->length = end - start;
	iomap->addr = advfs_to_bytes(sbi, vdblk);
	if (!(flags & IOMAP_REPORT))
		advfs_uw_trim(inode, &ii->uw, pos, flags, iomap);
	return 0;
}

static int advfs_iomap_end(struct inode *inode, loff_t pos, loff_t length,
    ssize_t written, unsigned flags, struct iomap *iomap)
{
	/* A buffered write has moved i_size already and only says so. For a
	 * direct write, advfs_dio_write_end_io() does both. */
	if ((flags & IOMAP_WRITE) && written > 0 &&
	    (iomap->flags & IOMAP_F_SIZE_CHANGED))
		mark_inode_dirty(inode);
	return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
DEFINE_IOMAP_ITER_NEXT_END(advfs_iomap_next, advfs_iomap_begin,
    advfs_iomap_end);
#else
const struct iomap_ops advfs_iomap_ops = {
	.iomap_begin = advfs_iomap_begin,
	.iomap_end   = advfs_iomap_end,
};
#endif

/* ------------------------------------------------------------------ */
/* writeback                                                          */
/* ------------------------------------------------------------------ */

/*
 * The mapping is kept in the writeback context and used for the folios that
 * follow. A write can fill a hole in the meantime, so a hole is looked up
 * again each time. A block can only go away through a truncate, which waits
 * for the folios it drops, but the file can grow again after that: then the
 * mapping still has the old block for the new page, and xt_gen says so.
 */
static int advfs_writeback_map(struct inode *inode, loff_t offset,
    unsigned int len, struct iomap *iomap)
{
	int err;

	if (iomap->type == IOMAP_MAPPED &&
	    advfs_iomap_valid(inode, iomap) &&
	    offset >= iomap->offset &&
	    offset < iomap->offset + iomap->length)
		return 0;

	/* iomap drops the dirty pages then */
	if (advfs_is_shutdown(inode->i_sb))
		return -EIO;
	/* Those of the last mapping */
	iomap->flags = 0;
	err = advfs_iomap_begin(inode, offset, len, IOMAP_REPORT, iomap, NULL);
	if (err)
		advfs_uw_no_place(inode, &ADVFS_I(inode)->uw, offset);
	return err;
}

static void advfs_written(struct bio *bio)
{
	advfs_uw_end_bio(bio, &ADVFS_I(iomap_ioend_from_bio(bio)->io_inode)->uw);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
static ssize_t advfs_writeback_range(struct iomap_writepage_ctx *wpc,
    struct folio *folio, u64 offset, unsigned int len, u64 end_pos)
{
	int err;

	err = advfs_writeback_map(wpc->inode, offset, len, &wpc->iomap);
	if (err)
		return err;

	return iomap_add_to_ioend(wpc, folio, offset, end_pos, len);
}

static int advfs_writeback_submit(struct iomap_writepage_ctx *wpc, int error)
{
	struct iomap_ioend *ioend = wpc->wb_ctx;

	if (advfs_uw_wants(&ADVFS_I(wpc->inode)->uw, ioend))
		ioend->io_bio.bi_end_io = advfs_written;
	return iomap_ioend_writeback_submit(wpc, error);
}

static const struct iomap_writeback_ops advfs_writeback_ops = {
	.writeback_range  = advfs_writeback_range,
	.writeback_submit = advfs_writeback_submit,
};

int advfs_writepages(struct address_space *mapping,
    struct writeback_control *wbc)
{
	struct iomap_writepage_ctx wpc = {
		.inode = mapping->host,
		.wbc   = wbc,
		.ops   = &advfs_writeback_ops,
	};

	return iomap_writepages(&wpc);
}
#else
static int advfs_map_blocks(struct iomap_writepage_ctx *wpc,
    struct inode *inode, loff_t offset, unsigned int len)
{
	return advfs_writeback_map(inode, offset, len, &wpc->iomap);
}

static int advfs_submit_ioend(struct iomap_writepage_ctx *wpc, int status)
{
	struct iomap_ioend *ioend = wpc->ioend;

	if (advfs_uw_wants(&ADVFS_I(ioend->io_inode)->uw, ioend))
		ioend->io_bio.bi_end_io = advfs_written;
	/* The caller ends it after an error */
	if (!status)
		submit_bio(&ioend->io_bio);
	return status;
}

static const struct iomap_writeback_ops advfs_writeback_ops = {
	.map_blocks = advfs_map_blocks,
	.submit_ioend = advfs_submit_ioend,
};

int advfs_writepages(struct address_space *mapping,
    struct writeback_control *wbc)
{
	struct iomap_writepage_ctx wpc = { };

	return iomap_writepages(mapping, wbc, &wpc, &advfs_writeback_ops);
}
#endif
