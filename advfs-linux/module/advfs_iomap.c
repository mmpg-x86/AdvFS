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

static int advfs_iomap_begin(struct inode *inode, loff_t pos, loff_t length,
    unsigned flags, struct iomap *iomap, struct iomap *srcmap)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	uint32_t fob = (uint32_t)(pos / ADVFS_PGSZ);
	loff_t page_start = (loff_t)fob * ADVFS_PGSZ;
	const advfs_kern_extent_t *kxt;
	const struct advfs_xt_map *map;
	struct advfs_volume *vol;
	loff_t start, end;
	uint32_t vdblk = 0;
	uint32_t vd_index = ii->primary_vd;	/* a hole needs some volume */
	bool new = false;

	if (pos >= sb->s_maxbytes)
		return -EFBIG;

again:
	start = page_start;
	end = sb->s_maxbytes;

	/* Take what is needed from the map before it can be replaced */
	rcu_read_lock();
	map = rcu_dereference(ii->xt);
	kxt = advfs_kern_extent_lookup(map, fob);
	if (kxt) {
		vdblk = kxt->vdBlk;
		vd_index = kxt->vdIndex;
		start = (loff_t)kxt->bfPage * ADVFS_PGSZ;
		end = (loff_t)READ_ONCE(kxt[1].bfPage) * ADVFS_PGSZ;
	} else if (map) {
		uint32_t i;

		/* The hole ends at the next extent, if there is one. It must
		 * be reported as a whole: fiemap asks for all offsets a file
		 * can have, and a page at a time that never ends. */
		for (i = 0; i + 1 < map->count; i++) {
			loff_t next = (loff_t)map->e[i].bfPage * ADVFS_PGSZ;

			if (next > pos && next < end &&
			    advfs_vdblk_mapped(map->e[i].vdBlk))
				end = next;
		}
	}
	rcu_read_unlock();

	if (!kxt && (flags & IOMAP_WRITE) && !new) {
		/* A write that starts a page past the end of the file leaves
		 * nothing in it visible that has not been written: the rest
		 * stays past the end until a write that extends the file
		 * clears it. Everything else needs a page of zeros. */
		int ret = advfs_extent_fill(inode, fob, NULL,
		    pos > page_start || page_start < i_size_read(inode));

		if (ret < 0)
			return ret;
		new = ret > 0;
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
		/* Only this page is new, not the run that it is part of */
		vdblk += fob - (uint32_t)(start / ADVFS_PGSZ);
		start = page_start;
		end = page_start + ADVFS_PGSZ;
		iomap->flags |= IOMAP_F_NEW;
	}

	iomap->type = IOMAP_MAPPED;
	iomap->offset = start;
	iomap->length = end - start;
	iomap->addr = (u64)vdblk * ADVFS_PGSZ;
	return 0;
}

static int advfs_iomap_end(struct inode *inode, loff_t pos, loff_t length,
    ssize_t written, unsigned flags, struct iomap *iomap)
{
	/* Update i_size if the write extended past EOF, and signal VFS
	 * that inode metadata needs writeback to persist the new size
	 * (and timestamps updated by file_update_time in write_iter). */
	if ((flags & IOMAP_WRITE) && written > 0) {
		loff_t new_size = pos + written;

		if (new_size > i_size_read(inode)) {
			i_size_write(inode, new_size);
			mark_inode_dirty(inode);
		}
	}
	return 0;
}

const struct iomap_ops advfs_iomap_ops = {
	.iomap_begin = advfs_iomap_begin,
	.iomap_end   = advfs_iomap_end,
};

/*
 * Non-allocating iomap ops for page_mkwrite (DP-2.L Rule R7).
 * page_mkwrite runs under folio lock — must NOT acquire sbm_lock.
 * Strip IOMAP_WRITE to prevent allocation path.
 */
static int advfs_iomap_begin_noalloc(struct inode *inode, loff_t pos,
    loff_t length, unsigned flags, struct iomap *iomap, struct iomap *srcmap)
{
	return advfs_iomap_begin(inode, pos, length,
	    flags & ~IOMAP_WRITE, iomap, srcmap);
}

const struct iomap_ops advfs_iomap_ops_noalloc = {
	.iomap_begin = advfs_iomap_begin_noalloc,
	.iomap_end   = advfs_iomap_end,
};

/* ------------------------------------------------------------------ */
/* writeback                                                          */
/* ------------------------------------------------------------------ */

/*
 * The mapping is kept in the writeback context and used for the folios that
 * follow. Extents stay where they are, but a write can fill a hole in the
 * meantime, so a hole is only good for the page it was looked up for.
 */
static int advfs_writeback_map(struct inode *inode, loff_t offset,
    unsigned int len, struct iomap *iomap)
{
	int err;

	err = advfs_iomap_begin(inode, offset, len, 0, iomap, NULL);
	if (!err && iomap->type == IOMAP_HOLE)
		iomap->length = min_t(u64, iomap->length, ADVFS_PGSZ);
	return err;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
static ssize_t advfs_writeback_range(struct iomap_writepage_ctx *wpc,
    struct folio *folio, u64 offset, unsigned int len, u64 end_pos)
{
	if (offset < wpc->iomap.offset ||
	    offset >= wpc->iomap.offset + wpc->iomap.length) {
		int err;

		err = advfs_writeback_map(wpc->inode, offset, len,
		    &wpc->iomap);
		if (err)
			return err;
	}

	return iomap_add_to_ioend(wpc, folio, offset, end_pos, len);
}

static const struct iomap_writeback_ops advfs_writeback_ops = {
	.writeback_range  = advfs_writeback_range,
	.writeback_submit = iomap_ioend_writeback_submit,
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
	if (offset >= wpc->iomap.offset &&
	    offset < wpc->iomap.offset + wpc->iomap.length)
		return 0;

	return advfs_writeback_map(inode, offset, len, &wpc->iomap);
}

static const struct iomap_writeback_ops advfs_writeback_ops = {
	.map_blocks = advfs_map_blocks,
};

int advfs_writepages(struct address_space *mapping,
    struct writeback_control *wbc)
{
	struct iomap_writepage_ctx wpc = { };

	return iomap_writepages(mapping, wbc, &wpc, &advfs_writeback_ops);
}
#endif
