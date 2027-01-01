// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_data.c -- contents of files of version 5
 *
 * Reading and writing go through iomap and the page cache. A write into a hole
 * gives the file blocks at once, in a transaction, but they are marked as
 * unwritten. When their data is on the disk, a second transaction takes the mark
 * away. So whatever is lost in a crash reads as zeros, and never as what the
 * blocks had before.
 *
 * The size works the same way: i_size changes with the write, and the record of
 * the file, with disk_size as its copy, only after the data at the new end was
 * written. What is in front of that and not written yet reads as zeros then: from
 * a hole, from unwritten blocks, or from the zeros that are always on the disk
 * behind the end of a file in its last block. The log flushes the device before it
 * writes a segment, so the data is durable before a change that tells about it.
 *
 * Direct writes do the same when the device has the data. Those that change the
 * end of the file, or a part of a block that is not written yet, have the inode
 * lock for themselves. The others share it, so whoever takes blocks away gets the
 * lock and then waits for them with inode_dio_wait().
 *
 * Lock order: i_rwsem, invalidate_lock, folio lock, transaction, map.
 */

#include <linux/backing-dev.h>
#include <linux/delay.h>
#include <linux/falloc.h>
#include <linux/fiemap.h>
#include <linux/filelock.h>
#include <linux/iomap.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/sched/signal.h>
#include <linux/splice.h>
#include <linux/srcu.h>
#include <linux/swap.h>
#include <linux/writeback.h>

#include "advfs_v5.h"

/* The most blocks that a write gets at once */
#define FILL_BLKS	2048U

/* A file that grows and has at least that many bytes gets more blocks than it needs
 * now, as many as it has, so that it is in few pieces if others grow too. */
#define AHEAD_SIZE	SZ_64K
#define AHEAD_MOST	SZ_8M
#define AHEAD_ROOM	64	/* at most this part of the room */

/* ------------------------------------------------------------------ */
/* Where the contents are                                             */
/* ------------------------------------------------------------------ */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
DECLARE_IOMAP_ITER_NEXT(v5_iomap_next);
#define V5_IOMAP	v5_iomap_next
#else
static const struct iomap_ops v5_iomap_ops;
#define V5_IOMAP	(&v5_iomap_ops)
#endif

/*
 * For validity_cookie. Whoever reads it before the map and finds it the same
 * later knows that the map did not change. A new map with an old number only
 * costs another look.
 */
static unsigned int map_gen(struct inode *inode)
{
	return smp_load_acquire(&V5_I(inode)->map.gen);
}

struct fill {
	struct inode	*inode;
	uint64_t	off, len;
	uint64_t	ahead;		/* so many more, if they are there */
	uint64_t	blks;		/* of the file after that */
	uint64_t	end;		/* of what it has got */
};

static struct advfs5_cell_owner file_owner(struct inode *inode)
{
	return (struct advfs5_cell_owner){
		.fileset = V5_I(inode)->set->num, .file = V5_I(inode)->file,
		.reuse = inode->i_generation };
}

/*
 * When data is on the disk, its blocks are not unwritten any more. That can divide
 * a piece of the map, which then can need blocks for its tree. write() has worked
 * long before, so there must be room for that, whatever else the filesystem is used
 * for. So writes to unwritten blocks say how many blocks they can need at most, and
 * others leave these alone until all data of the file is on the disk.
 *
 * A file that is never quiet does not get there. So who has no room writes the data of
 * all files, and then gives back what was set aside before that began. Direct writes
 * each have their own part and give it back at their end.
 *
 * Each write is a piece of its own, and can divide a leaf that is full, unless it
 * goes on where the last one ended. A long one can come to the disk page by page.
 */
#define ACC_FILE	2	/* a tree where was only a list, or a higher one */
#define ACC_PIECE	2
#define ACC_PART	32	/* blocks that need at most one */
#define ACC_LEN		2048	/* of one mapping */
#define PART_BITS	30	/* with a hole before it, 1 GiB of a file can be
				 * on another volume than the one before */

/* What data in unwritten blocks leaves alone, so that a deletion still works. The
 * rest of the reserve is for the maps. */
static uint64_t v5_floor(const struct v5_sb *vs)
{
	return atomic64_read(&vs->reserve) / 4;
}

/* The blocks that new things have to leave alone */
uint64_t advfs_v5_reserved(const struct v5_sb *vs)
{
	return max((uint64_t)atomic64_read(&vs->reserve), atomic64_read(&vs->accepted) +
	    v5_floor(vs));
}

/* May data go to these unwritten blocks? */
static bool v5_accept(struct inode *inode, uint64_t off, uint64_t len)
{
	struct v5_sb *vs = V5_SB(inode->i_sb);
	struct v5_inode *vi = V5_I(inode);
	uint64_t from = off, end = off + len, need;
	bool ret = true;

	spin_lock(&vi->acc_lock);
	WARN_ON_ONCE(!vi->acc_users);
	if (vi->acc && off >= vi->acc_from && off <= vi->acc_end) {
		from = vi->acc_from;
		end = max(end, vi->acc_end);
		need = (end - from) / ACC_PART - (vi->acc_end - from) /
		    ACC_PART;
	} else {
		need = (vi->acc ? 0 : ACC_FILE) + ACC_PIECE + len / ACC_PART;
	}
	if (need && atomic64_add_return(need, &vs->accepted) + v5_floor(vs) >
	    (uint64_t)atomic64_read(&vs->free)) {
		atomic64_sub(need, &vs->accepted);
		ret = false;
	} else {
		if (!vi->acc && !vi->acc_old) {
			spin_lock(&vs->acc_lock);
			list_add_tail(&vi->acc_list, &vs->acc_list);
			spin_unlock(&vs->acc_lock);
		}
		vi->acc += need;
		vi->acc_from = from;
		vi->acc_end = end;
	}
	spin_unlock(&vi->acc_lock);
	return ret;
}

/* The caller has both locks */
static void v5_give_back(struct v5_sb *vs, struct v5_inode *vi)
{
	atomic64_sub(vi->acc + vi->acc_old, &vs->accepted);
	vi->acc = 0;
	vi->acc_old = 0;
	list_del_init(&vi->acc_list);
}

/* Is all data of the page cache on the disk, and the map changed? */
static bool v5_settled(struct v5_inode *vi)
{
	struct inode *inode = &vi->vfs_inode;

	return (vi->acc || vi->acc_old) && !vi->acc_users &&
	    !mapping_tagged(inode->i_mapping, PAGECACHE_TAG_DIRTY) &&
	    !mapping_tagged(inode->i_mapping, PAGECACHE_TAG_WRITEBACK);
}

/* Data has come to the disk, or a write ends */
static void v5_settle(struct inode *inode)
{
	struct v5_sb *vs = V5_SB(inode->i_sb);
	struct v5_inode *vi = V5_I(inode);

	spin_lock(&vi->acc_lock);
	if (v5_settled(vi)) {
		spin_lock(&vs->acc_lock);
		v5_give_back(vs, vi);
		spin_unlock(&vs->acc_lock);
	}
	spin_unlock(&vi->acc_lock);
}

/* No data is left */
void advfs_v5_accept_drop(struct inode *inode)
{
	struct v5_sb *vs = V5_SB(inode->i_sb);
	struct v5_inode *vi = V5_I(inode);

	spin_lock(&vi->acc_lock);
	if (vi->acc || vi->acc_old) {
		spin_lock(&vs->acc_lock);
		v5_give_back(vs, vi);
		spin_unlock(&vs->acc_lock);
	}
	spin_unlock(&vi->acc_lock);
}

#if ADVFS_V5_WRITE
/*
 * A direct write to unwritten blocks, and what it can need for them. There is no place
 * for that in the iocb, or in what iomap has.
 */
struct v5_dio {
	struct list_head	list;
	const struct kiocb	*iocb;
	uint64_t		acc;
};

/* What iomap has for v5_iomap_begin() */
struct v5_dio_begin {
	const struct kiocb	*iocb;
	struct v5_dio		*dio;	/* until all of it is on its way */
};

static bool v5_accept_blks(struct v5_sb *vs, uint64_t need)
{
	if (atomic64_add_return(need, &vs->accepted) + v5_floor(vs) <=
	    (uint64_t)atomic64_read(&vs->free))
		return true;
	atomic64_sub(need, &vs->accepted);
	return false;
}

static int v5_accept_dio(struct inode *inode, struct v5_dio_begin *b, uint64_t len)
{
	struct v5_sb *vs = V5_SB(inode->i_sb);
	struct v5_inode *vi = V5_I(inode);
	uint64_t need = ACC_PIECE + len / ACC_PART + (b->dio ? 0 : ACC_FILE);
	struct v5_dio *d = b->dio;

	if (!d) {
		d = kmalloc(sizeof(*d), GFP_NOFS);
		if (!d)
			return -ENOMEM;
		d->iocb = b->iocb;
		d->acc = 0;
	}
	if (!v5_accept_blks(vs, need)) {
		if (!b->dio)
			kfree(d);
		return -ENOSPC;
	}
	d->acc += need;
	if (!b->dio) {
		b->dio = d;
		spin_lock_irq(&vi->ioend_lock);
		list_add_tail(&d->list, &vi->dios);
		spin_unlock_irq(&vi->ioend_lock);
	}
	return 0;
}

/* It has ended. Can be in an interrupt. */
static void v5_settle_dio(struct inode *inode, const struct kiocb *iocb)
{
	struct v5_inode *vi = V5_I(inode);
	struct v5_dio *d, *found = NULL;
	unsigned long flags;

	spin_lock_irqsave(&vi->ioend_lock, flags);
	list_for_each_entry(d, &vi->dios, list) {
		if (d->iocb == iocb) {
			list_del(&d->list);
			found = d;
			break;
		}
	}
	spin_unlock_irqrestore(&vi->ioend_lock, flags);
	if (found)
		atomic64_sub(found->acc, &V5_SB(inode->i_sb)->accepted);
	kfree(found);
}

/* Between these two, data that was accepted need not be in the page cache yet. The
 * caller has the inode lock or invalidate_lock already: those who have them can wait
 * for the end of this. */
static int v5_write_begin(struct inode *inode)
{
	int idx = srcu_read_lock(&V5_SB(inode->i_sb)->acc_srcu);

	spin_lock(&V5_I(inode)->acc_lock);
	V5_I(inode)->acc_users++;
	spin_unlock(&V5_I(inode)->acc_lock);
	return idx;
}

static void v5_write_end(struct inode *inode, int idx)
{
	spin_lock(&V5_I(inode)->acc_lock);
	V5_I(inode)->acc_users--;
	spin_unlock(&V5_I(inode)->acc_lock);
	v5_settle(inode);
	srcu_read_unlock(&V5_SB(inode->i_sb)->acc_srcu, idx);
}

#define FLUSH_TRIES	4
#define UMOUNT_TRIES	500U	/* with 10 ms between them */
#define WRITERS_WAIT	(5 * HZ)
#define WRITE_PART	SZ_8M

/* What to do with all that is set aside */
enum v5_accepted {
	V5_ACC_MAKE_OLD,
	V5_ACC_SETTLED,		/* give it back, if the file is quiet */
	V5_ACC_OLD,		/* and what is old also if not */
};

static void v5_walk_accepted(struct v5_sb *vs, enum v5_accepted what)
{
	struct v5_inode *vi;
	LIST_HEAD(todo);

	spin_lock(&vs->acc_lock);
	list_splice_init(&vs->acc_list, &todo);
	while (!list_empty(&todo)) {
		vi = list_first_entry(&todo, struct v5_inode, acc_list);
		/* The others take them that way, and can take it off this list */
		if (!spin_trylock(&vi->acc_lock)) {
			spin_unlock(&vs->acc_lock);
			cond_resched();
			spin_lock(&vs->acc_lock);
			continue;
		}
		list_move_tail(&vi->acc_list, &vs->acc_list);
		if (what == V5_ACC_MAKE_OLD) {
			vi->acc_old += vi->acc;
			vi->acc = 0;
		} else if (v5_settled(vi) || (what == V5_ACC_OLD && !vi->acc)) {
			v5_give_back(vs, vi);
		} else if (what == V5_ACC_OLD) {
			atomic64_sub(vi->acc_old, &vs->accepted);
			vi->acc_old = 0;
		}
		spin_unlock(&vi->acc_lock);
	}
	spin_unlock(&vs->acc_lock);
}

/* Write all data, and free the blocks that were set aside for it. The caller has
 * s_umount. */
void advfs_v5_flush_data(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	unsigned long end = jiffies + WRITERS_WAIT;
	unsigned long writers, next = jiffies + HZ / 20;
	bool old;

	v5_walk_accepted(vs, V5_ACC_MAKE_OLD);
	/* The data for it can still be on its way to the page cache. That can need
	 * mmap_lock, which the caller can have, so do not wait for ever. */
	writers = start_poll_synchronize_srcu(&vs->acc_srcu);
	while (!(old = poll_state_synchronize_srcu(&vs->acc_srcu, writers)) &&
	    time_before(jiffies, end) && !fatal_signal_pending(current)) {
		msleep(1);
		/* Or it waits itself, because there are too many dirty pages */
		if (time_after(jiffies, next)) {
			writeback_inodes_sb(sb, WB_REASON_FS_FREE_SPACE);
			next = jiffies + HZ / 20;
		}
	}
	sync_inodes_sb(sb);
	v5_walk_accepted(vs, old ? V5_ACC_OLD : V5_ACC_SETTLED);
}

/* The same without s_umount. Whoever has it to unmount or freeze can wait for the
 * caller, so do not wait long. But who turns quotas on does this for others. */
static bool v5_try_flush_data(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	unsigned int done = READ_ONCE(vs->count_flushes), i = 0;

	while (!down_read_trylock(&sb->s_umount)) {
		if (fatal_signal_pending(current))
			return false;
		if (READ_ONCE(vs->counting)) {
			WRITE_ONCE(vs->want_flush, true);
			if (READ_ONCE(vs->count_flushes) != done)
				return true;
		} else if (i++ == UMOUNT_TRIES) {
			return false;
		}
		msleep(10);
	}
	advfs_v5_flush_data(sb);
	up_read(&sb->s_umount);
	return true;
}

/*
 * There was no room. Take the blocks away that files only have because they grow. If
 * those for the maps of accepted data are the reason, write all data of the
 * filesystem, as then most of them are free again. False if another try is of no use.
 * tries begins with 0. The caller has no folio lock.
 */
bool advfs_v5_flush_accepted(struct super_block *sb, unsigned int *tries)
{
	struct v5_sb *vs = V5_SB(sb);
	const uint64_t most = ACC_FILE + ACC_PIECE + ACC_LEN / ACC_PART;
	uint64_t acc;
	bool ret;

	if (++*tries > FLUSH_TRIES)
		return false;
	ret = advfs_v5_cut_all_ahead(sb, NULL, false);
	if (mutex_lock_killable(&vs->flush_lock))
		return false;
	acc = atomic64_read(&vs->accepted) + v5_floor(vs);
	if (acc <= (uint64_t)atomic64_read(&vs->reserve) &&
	    acc + most <= (uint64_t)atomic64_read(&vs->free)) {
		/* Another thread was faster, or it was not this */
		ret |= *tries == 1;
		goto out;
	}
	ret |= v5_try_flush_data(sb);
out:
	mutex_unlock(&vs->flush_lock);
	return ret;
}

/* A transaction that leaves the reserve alone. So data that is on its way to the
 * device can be all that is missing. The caller has no folio lock. */
int advfs_v5_run_flush(struct super_block *sb, advfs_v5_txn_fn fn,
    advfs_v5_done_fn done, void *arg, bool beside)
{
	struct inode *dir;
	unsigned int tries = 0;
	int err;

	do {
		err = advfs_v5_run_dir(sb, fn, done, arg, beside, &dir);
	} while (err == -ENOSPC && advfs_v5_flush_accepted(sb, &tries));
	if (!dir || (err != -ENOSPC && err != -EDQUOT))
		return err;
	/* The name is more important than an index. The caller has the lock of the
	 * folder. */
	V5_I(dir)->names->no_room = true;
	err = advfs_v5_run(sb, fn, done, arg);
	V5_I(dir)->names->no_room = false;
	return err;
}
#else
void advfs_v5_flush_data(struct super_block *sb)
{
}

bool advfs_v5_flush_accepted(struct super_block *sb, unsigned int *tries)
{
	return false;
}

int advfs_v5_run_flush(struct super_block *sb, advfs_v5_txn_fn fn,
    advfs_v5_done_fn done, void *arg, bool beside)
{
	return -EROFS;
}
#endif

/* How many blocks can data take? The reserve is for what frees blocks and for
 * the maps of files. */
static uint64_t room_for_data(struct v5_sb *vs)
{
	uint64_t free = atomic64_read(&vs->free);

	return free - min(free, advfs_v5_reserved(vs));
}

/* Unwritten blocks for a hole, or for the first part of it */
static int fill_txn(struct v5_txn *t, void *arg)
{
	struct fill *a = arg;
	struct inode *inode = a->inode;
	struct super_block *sb = inode->i_sb;
	struct v5_inode *vi = V5_I(inode);
	const struct advfs5_cell_owner owner = file_owner(inode);
	struct advfs5_extent hole, x;
	struct txn_map *m;
	uint64_t goal = 0, want, more, room = room_for_data(V5_SB(sb));
	uint32_t vd = 0;
	advfs5_file_t *f;
	int64_t blks;
	int err;

	/* From now on the map is not changed by others */
	if (!advfs_v5_txn_file(t, inode))
		return -EIO;
	if (a->off) {
		err = advfs_v5_txn_lookup(t, &vi->map, a->off - 1, &x);
		if (err)
			return err;
		vd = x.vd;
		if (vd)
			goal = x.blk + a->off - x.off;
	}
	err = advfs_v5_txn_lookup(t, &vi->map, a->off, &hole);
	if (err)
		return err;
	a->blks = inode->i_blocks >> (V5_SB(sb)->blk_bits - SECTOR_SHIFT);
	a->end = 0;
	if (hole.vd)
		return advfs_v5_txn_nothing(t);	/* somebody was faster */
	hole.len -= a->off - hole.off;
	want = min3(a->len, hole.len, room);
	if (!want)
		return -ENOSPC;
	more = min3(a->ahead, hole.len - want, (room - want) / AHEAD_ROOM);
	if (!vd)
		vd = advfs_v5_data_vol(V5_SB(sb), vi->file, a->off >>
		    (PART_BITS - V5_SB(sb)->blk_bits));
	x = (struct advfs5_extent){ .off = a->off, .vd = vd,
		.unwritten = true };
	advfs_v5_txn_use_limits(t);
	x.len = advfs_v5_alloc_data(t, &x.vd, goal, want, more, &x.blk);
	a->end = x.off + x.len;
	m = advfs_v5_txn_map(t, &vi->map, vi->cell, &owner);
	if (!m || advfs_v5_map_set(m, &x))
		return -EIO;
	blks = advfs_v5_map_done(m, x.len);
	f = advfs_v5_txn_file(t, inode);
	if (!f)
		return -EIO;
	advfs_v5_rec_from_inode(f, inode);
	a->blks = ADVFS_R64(f->blks);
	return advfs_v5_txn_count(t, inode, 0, blks);
}

static void set_blks(struct inode *inode, uint64_t blks)
{
	inode->i_blocks = blks << (V5_SB(inode->i_sb)->blk_bits -
	    SECTOR_SHIFT);
}

static void fill_done(void *arg)
{
	struct fill *a = arg;

	set_blks(a->inode, a->blks);
}

/* The caller has the inode lock, or is the only one with this inode */
static void set_ahead(struct inode *inode, uint64_t from, uint64_t end)
{
	struct v5_sb *vs = V5_SB(inode->i_sb);
	struct v5_inode *vi = V5_I(inode);

	if (from != vi->ahead_end || !end)
		vi->ahead_from = from;
	vi->ahead_end = end;
	spin_lock(&vs->acc_lock);
	if (!end)
		list_del_init(&vi->ahead);
	else if (list_empty(&vi->ahead))
		list_add_tail(&vi->ahead, &vs->ahead);
	spin_unlock(&vs->acc_lock);
}

/* grows is set for data at the end of a file. */
static int v5_fill_hole(struct inode *inode, loff_t pos, loff_t len, bool grows)
{
	const uint32_t bits = V5_SB(inode->i_sb)->blk_bits;
	struct fill a = { .inode = inode, .off = pos >> bits };
	struct v5_inode *vi = V5_I(inode);
	const loff_t size = i_size_read(inode);
	int err;

	a.len = min_t(uint64_t, ((pos + len - 1) >> bits) - a.off + 1,
	    FILL_BLKS);
	/* Only one range of blocks can be ahead */
	if (grows && size >= AHEAD_SIZE && (a.off == vi->ahead_end ||
	    size >> bits >= vi->ahead_end))
		a.ahead = min_t(loff_t, size, AHEAD_MOST) >> bits;
	for (;;) {
		err = advfs_v5_run_beside(inode->i_sb, fill_txn, fill_done, &a);
		/* As much as the limits of its user and group allow */
		if (err != -EDQUOT || (!a.ahead && a.len == 1))
			break;
		if (a.ahead)
			a.ahead = 0;
		else
			a.len /= 2;
	}
	if (!err && a.end > a.off + a.len)
		set_ahead(inode, a.off, a.end);
	return err;
}

/* NULL if the volume is not there any more. Whoever only looks where the blocks of a
 * file are has no lock that keeps it. */
static struct block_device *v5_bdev(struct v5_sb *vs, uint32_t vd)
{
	const int idx = srcu_read_lock(&vs->vol_srcu);
	const struct v5_vol *vol = READ_ONCE(vs->vol[vd]);
	struct block_device *bdev = vol ? vol->bdev : NULL;

	srcu_read_unlock(&vs->vol_srcu, idx);
	return bdev;
}

static int v5_iomap_begin(struct inode *inode, loff_t pos, loff_t length,
    unsigned int flags, struct iomap *iomap, struct iomap *srcmap)
{
	struct super_block *sb = inode->i_sb;
	struct v5_inode *vi = V5_I(inode);
	struct v5_sb *vs = V5_SB(sb);
	loff_t size = i_size_read(inode);
	struct block_device *bdev = NULL;
	struct advfs5_extent x;
	int err;

	if (flags & IOMAP_WRITE && advfs_v5_shut_down(sb))
		return -EIO;
	iomap->bdev = sb->s_bdev;
	if (vi->tiny) {
		if (WARN_ON_ONCE(flags & IOMAP_WRITE))
			return -EIO;
		iomap->type = IOMAP_HOLE;
		iomap->addr = IOMAP_NULL_ADDR;
		iomap->offset = 0;
		iomap->length = size;
		if (pos < size) {
			iomap->type = IOMAP_INLINE;
			iomap->inline_data = vi->tiny;
		} else {
			iomap->offset = size;
			iomap->length = sb->s_maxbytes - size;
		}
		return 0;
	}

	for (;;) {
		/* A search for data or holes can look at a billion pieces */
		cond_resched();
		if (flags & IOMAP_REPORT && fatal_signal_pending(current))
			return -EINTR;
		iomap->validity_cookie = map_gen(inode);
		err = advfs_v5_lookup(sb, &vi->map, pos >> vs->blk_bits, &x);
#ifdef IOMAP_OVERWRITE_ONLY
		if (!err && flags & IOMAP_OVERWRITE_ONLY && (!x.vd ||
		    x.unwritten || (pos + length - 1) >> vs->blk_bits >=
		    x.off + x.len))
			return -EAGAIN;
#endif
		if (!err && !x.vd && flags & IOMAP_WRITE)
			err = v5_fill_hole(inode, pos, length, !(flags &
			    (IOMAP_DIRECT | IOMAP_FAULT | IOMAP_ZERO)) &&
			    pos <= size && pos + length > size);
		else if (!err && (!x.vd || (bdev = v5_bdev(vs, x.vd))))
			break;
		/* Or the volume has gone since then, and the piece is on another
		 * one */
		if (err)
			return err;
	}
	if (flags & IOMAP_WRITE && x.unwritten) {
		uint64_t blk = pos >> vs->blk_bits, n;

		x.len = min(x.len, blk - x.off + ACC_LEN);
		n = min_t(uint64_t, x.off + x.len, ((pos + length - 1) >>
		    vs->blk_bits) + 1) - blk;
		if (flags & IOMAP_DIRECT) {
			err = v5_accept_dio(inode, container_of(iomap,
			    struct iomap_iter, iomap)->private, n);
			if (err)
				return err;
		} else if (!v5_accept(inode, blk, n)) {
			return -ENOSPC;
		}
	}
	iomap->offset = x.off << vs->blk_bits;
	/* s_maxbytes is not in the last block, whose end is not a loff_t */
	iomap->length = min_t(u64, x.len, (LLONG_MAX >> vs->blk_bits) -
	    x.off) << vs->blk_bits;
	iomap->type = IOMAP_HOLE;
	iomap->addr = IOMAP_NULL_ADDR;
	if (!x.vd)
		return 0;
	iomap->type = x.unwritten ? IOMAP_UNWRITTEN : IOMAP_MAPPED;
	/* For O_DSYNC: the change that gave the file these blocks can still be
	 * only in memory */
	if (flags & IOMAP_WRITE)
		iomap->flags |= IOMAP_F_DIRTY;
	iomap->bdev = bdev;
	iomap->addr = x.blk << vs->blk_bits;
	return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
DEFINE_IOMAP_ITER_NEXT(v5_iomap_next, v5_iomap_begin);
#else
static const struct iomap_ops v5_iomap_ops = {
	.iomap_begin = v5_iomap_begin,
};
#endif

/* ------------------------------------------------------------------ */
/* The page cache                                                     */
/* ------------------------------------------------------------------ */

static int v5_read_folio(struct file *file, struct folio *folio)
{
	return advfs_iomap_read_folio(folio, V5_IOMAP);
}

static void v5_readahead(struct readahead_control *rac)
{
	advfs_iomap_readahead(rac, V5_IOMAP,
	    V5_SB(rac->mapping->host->i_sb)->vol_count > 1);
}

#if ADVFS_V5_WRITE
/* Data is on the disk: take the mark of unwritten blocks away, and set the
 * size */
struct written {
	struct inode	*inode;
	uint64_t	off, end;	/* blocks */
	uint64_t	size;		/* the file has at least that */
	bool		direct;		/* nobody can make it shorter now */
	uint64_t	next;		/* the first one that is not done */
	uint64_t	blks, disk_size;	/* of the file after that */
};

static int written_txn(struct v5_txn *t, void *arg)
{
	struct written *a = arg;
	struct inode *inode = a->inode;
	struct v5_inode *vi = V5_I(inode);
	const struct advfs5_cell_owner owner = file_owner(inode);
	uint64_t pos = a->off, size;
	struct txn_map *m = NULL;
	struct advfs5_extent x;
	int64_t blks = 0;
	advfs5_file_t *f;
	int err;

	if (!advfs_v5_txn_file(t, inode))
		return -EIO;
	for (; pos < a->end && !advfs_v5_txn_half_full(t); pos = x.off +
	    x.len) {
		/* What the file had before this transaction: the pieces that it
		 * has changed are in front of pos */
		err = advfs_v5_txn_lookup(t, &vi->map, pos, &x);
		if (err)
			return err;
		if (WARN_ON_ONCE(!x.vd))
			return -EIO;
		x.blk += pos - x.off;
		x.len = min(a->end, x.off + x.len) - pos;
		x.off = pos;
		if (!x.unwritten)
			continue;
		x.unwritten = false;
		if (!m)
			m = advfs_v5_txn_map(t, &vi->map, vi->cell, &owner);
		if (!m || advfs_v5_map_set(m, &x))
			return -EIO;
	}
	a->next = pos;
	/* A truncate may have made it shorter, and waits for this write */
	size = a->direct ? a->size : min_t(uint64_t, a->size,
	    i_size_read(inode));
	a->disk_size = vi->disk_size;
	if (pos >= a->end && size > a->disk_size)
		a->disk_size = size;
	else if (!m)
		return advfs_v5_txn_nothing(t);
	if (m)
		blks = advfs_v5_map_done(m, 0);
	f = advfs_v5_txn_file(t, inode);
	if (!f)
		return -EIO;
	advfs_v5_rec_from_inode(f, inode);
	f->size = ADVFS_W64(a->disk_size);
	a->blks = ADVFS_R64(f->blks);
	return blks ? advfs_v5_txn_count(t, inode, 0, blks) : 0;
}

static void written_done(void *arg)
{
	struct written *a = arg;

	set_blks(a->inode, a->blks);
	WRITE_ONCE(V5_I(a->inode)->disk_size, a->disk_size);
}

static int v5_written(struct inode *inode, loff_t pos, uint64_t len,
    bool direct)
{
	const uint32_t bits = V5_SB(inode->i_sb)->blk_bits;
	struct written a = { .inode = inode, .off = pos >> bits,
		.end = (pos + len + (1U << bits) - 1) >> bits,
		.size = pos + len, .direct = direct };
	int err;

	if (!len)
		return 0;
	do {
		err = advfs_v5_run_beside(inode->i_sb, written_txn,
		    written_done, &a);
		a.off = a.next;
		cond_resched();
	} while (!err && a.off < a.end);
	return err;
}

static struct iomap_ioend *next_ioend(struct list_head *list)
{
	return list_first_entry_or_null(list, struct iomap_ioend, io_list);
}

void advfs_v5_ioend_work(struct work_struct *work)
{
	struct v5_inode *vi = container_of(work, struct v5_inode, ioend_work);
	struct inode *inode = &vi->vfs_inode;
	struct super_block *sb = inode->i_sb;
	struct iomap_ioend *io;
	LIST_HEAD(list);

	spin_lock_irq(&vi->ioend_lock);
	list_splice_init(&vi->ioends, &list);
	spin_unlock_irq(&vi->ioend_lock);

	/* After the last one of them the inode can be on its way out, which waits
	 * for the end of this */
	iomap_sort_ioends(&list);
	while ((io = next_ioend(&list))) {
		int err;

		list_del_init(&io->io_list);
		iomap_ioend_try_merge(io, &list);
		err = blk_status_to_errno(io->io_bio.bi_status);
		/* Others are only here for their pages */
		if (!err && (io->io_flags & IOMAP_IOEND_UNWRITTEN ||
		    io->io_offset + io->io_size > READ_ONCE(vi->disk_size)))
			err = v5_written(inode, io->io_offset, io->io_size,
			    false);
		if (err && !advfs_v5_shut_down(sb))
			advfs_err(sb, "writing file %llu of %s failed at byte %lld: %d\n",
			    vi->file, vi->set->name, io->io_offset, err);
		iomap_finish_ioends(io, err);
		cond_resched();
	}
	v5_settle(inode);
}

static void v5_end_bio(struct bio *bio)
{
	struct iomap_ioend *io = iomap_ioend_from_bio(bio);
	struct v5_inode *vi = V5_I(io->io_inode);
	unsigned long flags;

	spin_lock_irqsave(&vi->ioend_lock, flags);
	if (list_empty(&vi->ioends))
		queue_work(V5_SB(io->io_inode->i_sb)->ioend_wq,
		    &vi->ioend_work);
	list_add_tail(&io->io_list, &vi->ioends);
	spin_unlock_irqrestore(&vi->ioend_lock, flags);
}

static ssize_t v5_writeback_range(struct iomap_writepage_ctx *wpc,
    struct folio *folio, u64 pos, unsigned int len, u64 end)
{
	struct inode *inode = wpc->inode;
	const struct iomap_ioend *io = wpc->wb_ctx;
	struct iomap *map = &wpc->iomap;
	int err;

	if (pos < map->offset || pos >= map->offset + map->length ||
	    map->validity_cookie != map_gen(inode)) {
		/* iomap drops the dirty pages then */
		if (advfs_v5_shut_down(inode->i_sb))
			return -EIO;
		map->flags = 0;
		err = v5_iomap_begin(inode, pos, len, 0, map, NULL);
		if (err)
			return err;
	}
	/* iomap adds to a bio what has the next sector number, and does not look
	 * if that is on the same device */
	if (io && io->io_bio.bi_bdev != map->bdev)
		map->flags |= IOMAP_F_BOUNDARY;
	/* A fault makes all of a large folio dirty. What was behind the end then
	 * can be a hole now with zeros, and iomap goes over it. */
	return iomap_add_to_ioend(wpc, folio, pos, end, len);
}

static int v5_writeback_submit(struct iomap_writepage_ctx *wpc, int error)
{
	struct iomap_ioend *io = wpc->wb_ctx;
	uint16_t slow = IOMAP_IOEND_UNWRITTEN;

#ifdef IOMAP_IOEND_DONTCACHE
	/* Only a thread can drop pages from the cache. Later kernels do that. */
	slow |= IOMAP_IOEND_DONTCACHE;
#endif
	/* What needs a transaction is ended by a thread */
	if (io->io_flags & slow || io->io_offset + io->io_size >
	    READ_ONCE(V5_I(io->io_inode)->disk_size)) {
		io->io_bio.bi_end_io = v5_end_bio;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
		/* And not by one more */
		bio_clear_flag(&io->io_bio, BIO_COMPLETE_IN_TASK);
#endif
	}
	return iomap_ioend_writeback_submit(wpc, error);
}

static const struct iomap_writeback_ops v5_writeback_ops = {
	.writeback_range	= v5_writeback_range,
	.writeback_submit	= v5_writeback_submit,
};

static int v5_writepages(struct address_space *mapping,
    struct writeback_control *wbc)
{
	struct iomap_writepage_ctx wpc = {
		.inode	= mapping->host,
		.wbc	= wbc,
		.ops	= &v5_writeback_ops,
	};

	return iomap_writepages(&wpc);
}

/* While data is copied, writeback can take the mark of unwritten blocks away,
 * and drop the page. Then it has to be read, and not filled with zeros. */
static bool v5_iomap_valid(struct inode *inode, const struct iomap *iomap)
{
	return iomap->validity_cookie == map_gen(inode);
}

static const struct iomap_write_ops v5_write_ops = {
	.iomap_valid	= v5_iomap_valid,
};
#else
void advfs_v5_ioend_work(struct work_struct *work)
{
}
#endif

#if ADVFS_V5_WRITE
/* Swap goes to the blocks of the file directly. The caller has the inode lock, and what
 * moves blocks looks for S_SWAPFILE under it. */
static int v5_swap_activate(struct swap_info_struct *sis, struct file *file,
    sector_t *span)
{
	struct inode *inode = file_inode(file);
	struct v5_sb *vs = V5_SB(inode->i_sb);
	struct advfs5_extent x;
	int err;

	err = advfs_v5_may_change(inode);
	if (err)
		return err;
	/* All of it must be on one volume. A file that begins with a hole is refused
	 * in any case. */
	if (!V5_I(inode)->tiny) {
		err = advfs_v5_lookup(inode->i_sb, &V5_I(inode)->map, 0, &x);
		if (err)
			return err;
		if (x.vd) {
			sis->bdev = v5_bdev(vs, x.vd);
			if (!sis->bdev)
				return -EIO;
		}
	}
	return iomap_swapfile_activate(sis, file, span, V5_IOMAP);
}
#endif

const struct address_space_operations advfs_v5_aops = {
	.read_folio	= v5_read_folio,
	.readahead	= v5_readahead,
#if ADVFS_V5_WRITE
	.writepages	= v5_writepages,
	.dirty_folio	= iomap_dirty_folio,
	.error_remove_folio = generic_error_remove_folio,
	.swap_activate	= v5_swap_activate,
#endif
	.release_folio	= iomap_release_folio,
	.invalidate_folio = iomap_invalidate_folio,
	.migrate_folio	= filemap_migrate_folio,
	.is_partially_uptodate = iomap_is_partially_uptodate,
};

/* A block is written as a whole, so it has to be in one folio */
void advfs_v5_init_data(struct inode *inode)
{
#if ADVFS_V5_WRITE
	const uint32_t bits = V5_SB(inode->i_sb)->blk_bits;

	inode->i_blkbits = bits;
	mapping_set_folio_min_order(inode->i_mapping, bits > PAGE_SHIFT ?
	    bits - PAGE_SHIFT : 0);
	/* A volume that was added at the same time can need it. The order was not set atomically and
	 * can have undone what v5_stable_writes() did, so look after that. */
	smp_mb();
	if (inode->i_sb->s_iflags & SB_I_STABLE_WRITES)
		mapping_set_stable_writes(inode->i_mapping);
#endif
}

/* ------------------------------------------------------------------ */
/* Writing                                                            */
/* ------------------------------------------------------------------ */

#if ADVFS_V5_WRITE
/* Is there a reason why the contents of this file cannot change? The caller has
 * the inode lock. */
int advfs_v5_may_change(struct inode *inode)
{
	if (advfs_v5_read_only(inode))
		return -EROFS;
	if (advfs_v5_shut_down(inode->i_sb))
		return -EIO;
	/* That what is in cells gets blocks is still missing */
	if (V5_I(inode)->tiny)
		return -EOPNOTSUPP;
	/* A truncate that has failed left blocks with old data behind the end */
	if (V5_I(inode)->uncut ||
	    READ_ONCE(V5_I(inode)->disk_size) > i_size_read(inode))
		return advfs_v5_truncate(inode, i_size_read(inode), false);
	return 0;
}

/* How many pieces a transaction looks at, if there is nothing to do for them */
#define PUNCH_PIECES	1000

/* Take blocks out of the middle of a file, or mark them as unwritten */
struct punch {
	struct inode	*inode;
	uint64_t	off, end;	/* blocks */
	bool		keep;		/* only mark them */
	uint64_t	next;
	bool		always;		/* also if the process was killed */
	uint64_t	blks;		/* of the file after that */
};

static int punch_txn(struct v5_txn *t, void *arg)
{
	struct punch *a = arg;
	struct inode *inode = a->inode;
	struct super_block *sb = inode->i_sb;
	struct v5_inode *vi = V5_I(inode);
	const struct advfs5_cell_owner owner = file_owner(inode);
	/* So that the blocks are in few areas */
	const uint64_t most = 2ULL * advfs5_group_blks(V5_SB(sb)->blk_size);
	struct txn_map *m = NULL;
	struct advfs5_extent x, new;
	uint64_t pos = a->off;
	int64_t blks = 0;
	advfs5_file_t *f;
	int err, n = 0;

	a->blks = inode->i_blocks >> (V5_SB(sb)->blk_bits - SECTOR_SHIFT);
	if (a->keep)	/* this frees nothing */
		advfs_v5_txn_keep_reserve(t);
	/* Writeback can change other parts of the map until the file belongs to this
	 * transaction */
	f = advfs_v5_txn_file(t, inode);
	if (!f)
		return -EIO;
	for (; pos < a->end && n < PUNCH_PIECES && !advfs_v5_txn_half_full(t);
	    pos = x.off + x.len, n++) {
		if (!a->always && fatal_signal_pending(current))
			return -EINTR;
		/* The map from before this transaction, see written_txn() */
		err = advfs_v5_txn_lookup(t, &vi->map, pos, &x);
		if (err)
			return err;
		x.blk += pos - x.off;
		x.len = min(a->end, x.off + x.len) - pos;
		x.off = pos;
		if (!x.vd || (a->keep && x.unwritten))
			continue;
		x.len = min(x.len, most);
		if (a->keep) {
			new = x;
			new.unwritten = true;
		} else {
			new = (struct advfs5_extent){ .off = x.off,
				.len = x.len };
			blks -= x.len;
		}
		if (!m)
			m = advfs_v5_txn_map(t, &vi->map, vi->cell, &owner);
		if (!m || advfs_v5_map_set(m, &new))
			return -EIO;
		if (!a->keep &&
		    advfs_v5_free(t, x.vd, x.blk, x.len, false))
			return -EIO;
	}
	a->next = pos;
	if (!m)
		return advfs_v5_txn_nothing(t);
	blks = advfs_v5_map_done(m, blks);
	f = advfs_v5_txn_file(t, inode);
	if (!f)
		return -EIO;
	advfs_v5_rec_from_inode(f, inode);
	a->blks = ADVFS_R64(f->blks);
	return advfs_v5_txn_count(t, inode, 0, blks);
}

static void punch_done(void *arg)
{
	struct punch *a = arg;

	set_blks(a->inode, a->blks);
}

/*
 * What a map has at its end can be nothing but holes, and what is behind the end is
 * a hole too. So take them away. Without this a tree would stay as large as it
 * was, also when the file has no block with data any more.
 */
static int last_holes_txn(struct v5_txn *t, void *arg)
{
	struct punch *a = arg;
	struct inode *inode = a->inode;
	struct v5_inode *vi = V5_I(inode);
	const struct advfs5_cell_owner owner = file_owner(inode);
	struct txn_map *m;
	struct advfs5_extent x;
	advfs5_file_t *f;
	int64_t blks;

	if (!vi->map.height)
		return 0;
	m = advfs_v5_txn_map(t, &vi->map, vi->cell, &owner);
	a->blks = inode->i_blocks >> (V5_SB(inode->i_sb)->blk_bits -
	    SECTOR_SHIFT);
	if (!m || !advfs_v5_map_last(m, &x))
		return -EIO;
	if (!x.len || x.vd)
		return advfs_v5_txn_map_forget(m);
	do {
		if (advfs_v5_map_cut(m, x.off, &x) ||
		    !advfs_v5_map_last(m, &x))
			return -EIO;
	} while (x.len && !x.vd && !advfs_v5_txn_half_full(t));
	blks = advfs_v5_map_done(m, 0);
	f = advfs_v5_txn_file(t, inode);
	if (!f)
		return -EIO;
	a->blks = ADVFS_R64(f->blks);
	return advfs_v5_txn_count(t, inode, 0, blks);
}

/* Is there anything to do for it? This needs no transaction. */
static bool last_is_hole(struct inode *inode)
{
	struct v5_map *map = &V5_I(inode)->map;
	struct advfs5_extent x;

	/* Behind the end is one hole */
	return READ_ONCE(map->height) &&
	    !advfs_v5_lookup(inode->i_sb, map, ~0ULL - 1, &x) && x.off &&
	    !advfs_v5_lookup(inode->i_sb, map, x.off - 1, &x) && !x.vd;
}

static int v5_punch_blks(struct punch *a)
{
	int err = 0;

	while (!err && a->off < a->end) {
		err = advfs_v5_run_beside(a->inode->i_sb, punch_txn,
		    punch_done, a);
		a->off = a->next;
		cond_resched();
	}
	if (err || a->keep)
		return err;
	/* The holes are there already. The tree only gets smaller, and if that does not
	 * work now, a later one does it. */
	while (last_is_hole(a->inode) && (a->always ||
	    !fatal_signal_pending(current)) &&
	    !advfs_v5_run_beside(a->inode->i_sb, last_holes_txn, punch_done,
	    a))
		cond_resched();
	return 0;
}

/* The blocks stay */
void advfs_v5_forget_ahead(struct inode *inode)
{
	set_ahead(inode, 0, 0);
}

/* Nobody writes any more, or the blocks are needed. The caller has the inode lock,
 * or is the only one with this inode. */
void advfs_v5_cut_ahead(struct inode *inode)
{
	struct v5_inode *vi = V5_I(inode);
	struct punch a = { .inode = inode, .end = vi->ahead_end,
		.always = true };

	if (!vi->ahead_end)
		return;
	a.off = max(vi->ahead_from, DIV_ROUND_UP_ULL(i_size_read(inode),
	    i_blocksize(inode)));
	advfs_v5_forget_ahead(inode);
	/* After an error the file has them as after a fallocate() */
	if (!sb_rdonly(inode->i_sb) && !advfs_v5_read_only(inode) &&
	    !advfs_v5_shut_down(inode->i_sb))
		v5_punch_blks(&a);
}

/* Do both count for the same limits? */
static bool same_owner(struct inode *a, struct inode *b)
{
	return V5_I(a)->set == V5_I(b)->set && (uid_eq(a->i_uid, b->i_uid) ||
	    gid_eq(a->i_gid, b->i_gid) || (V5_I(a)->project &&
	    V5_I(a)->project == V5_I(b)->project));
}

/*
 * The same for all files that nobody uses just now, or only those with the owner or
 * the group of one. With wait also for those that somebody uses, if the caller has
 * no lock of an inode. Was there one?
 */
bool advfs_v5_cut_all_ahead(struct super_block *sb, struct inode *like,
    bool wait)
{
	struct v5_sb *vs = V5_SB(sb);
	const unsigned int cuts = READ_ONCE(vs->ahead_cuts);
	struct inode *inode;
	struct v5_inode *vi;
	LIST_HEAD(list);
	bool ret;

	/* Those who only try can have the lock of an inode already */
	if (!wait)
		mutex_lock(&vs->ahead_lock);
	spin_lock(&vs->acc_lock);
	list_splice_init(&vs->ahead, &list);
	while ((vi = list_first_entry_or_null(&list, struct v5_inode,
	    ahead))) {
		list_move_tail(&vi->ahead, &vs->ahead);
		inode = &vi->vfs_inode;
		if ((like && !same_owner(inode, like)) || !igrab(inode))
			continue;
		spin_unlock(&vs->acc_lock);
		if (wait)
			inode_lock(inode);
		if (wait || inode_trylock(inode)) {
			if (vi->ahead_end)
				WRITE_ONCE(vs->ahead_cuts,
				    vs->ahead_cuts + 1);
			advfs_v5_cut_ahead(inode);
			inode_unlock(inode);
		}
		iput(inode);
		cond_resched();
		spin_lock(&vs->acc_lock);
	}
	spin_unlock(&vs->acc_lock);
	/* Or another thread did it, while this one waited */
	ret = vs->ahead_cuts != cuts;
	if (!wait)
		mutex_unlock(&vs->ahead_lock);
	return ret;
}

/* Are there only zeros in the last block behind the end? Most files have that,
 * and need not wait for a write. */
static bool v5_tail_is_zero(struct inode *inode, loff_t size, loff_t next)
{
	struct folio *folio = read_mapping_folio(inode->i_mapping,
	    size >> PAGE_SHIFT, NULL);
	bool zero = true;

	/* Whoever writes the zeros finds the error too */
	if (IS_ERR(folio))
		return false;
	/* Writeback puts zeros there before they are on the disk */
	folio_lock(folio);
	if (folio_test_dirty(folio) || folio_test_writeback(folio))
		zero = false;
	while (zero && size < next) {
		size_t off = offset_in_folio(folio, size);
		size_t len = min_t(size_t, next - size,
		    PAGE_SIZE - offset_in_page(size));
		void *p = kmap_local_folio(folio, off);

		zero = !memchr_inv(p, 0, len);
		kunmap_local(p);
		size += len;
	}
	folio_unlock(folio);
	folio_put(folio);
	return zero;
}

/*
 * Data gets to the disk before the transaction that makes the file longer. After a
 * crash between the two, the last block has something behind the end, and there can
 * be more blocks with data. Nobody may see that when the file grows, so before the
 * first write that does it, the last block gets zeros, and the others are marked
 * as unwritten. After that there is nothing any more, as long as the inode is in
 * memory. The caller has the inode lock.
 */
static int v5_clean_tail(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct v5_inode *vi = V5_I(inode);
	const loff_t size = i_size_read(inode);
	const loff_t next = round_up(size, i_blocksize(inode));
	struct punch a = { .inode = inode, .keep = true,
		.off = next >> V5_SB(sb)->blk_bits,
		.end = (sb->s_maxbytes >> V5_SB(sb)->blk_bits) + 1 };
	bool zeroed = false;
	int err = 0;

	if (vi->tail == V5_TAIL_CLEAN)
		return 0;
	if (vi->map.list || vi->map.height) {
		if (size < next && (vi->tail == V5_TAIL_DIRTY ||
		    !v5_tail_is_zero(inode, size, next)))
			err = iomap_zero_range(inode, size, next - size,
			    &zeroed, V5_IOMAP, &v5_write_ops, NULL);
		if (!err && zeroed)
			err = filemap_write_and_wait_range(inode->i_mapping,
			    size - 1, size - 1);
		if (!err)
			err = v5_punch_blks(&a);
	}
	vi->tail = err ? V5_TAIL_DIRTY : V5_TAIL_CLEAN;
	return err;
}

/* The device has the data */
static int v5_dio_written(struct kiocb *iocb, ssize_t size, int error,
    unsigned int flags)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	loff_t end = iocb->ki_pos + size;

	if (error || size <= 0)
		goto out;
	if (flags & IOMAP_DIO_UNWRITTEN ||
	    end > READ_ONCE(V5_I(inode)->disk_size))
		error = v5_written(inode, iocb->ki_pos, size, true);
	/* Only with the inode lock, which the writer still has then */
	if (!error && end > i_size_read(inode))
		i_size_write(inode, end);
out:
	/* Others have nothing to give back */
	if (flags & IOMAP_DIO_UNWRITTEN || error || size <= 0)
		v5_settle_dio(inode, iocb);
	return error;
}

static const struct iomap_dio_ops v5_dio_ops = {
	.end_io	= v5_dio_written,
};

/*
 * A direct write that can go along with others: it ends inside of the file, and
 * has whole blocks, or changes only what is written already. -EAGAIN if it is
 * none of these.
 */
static ssize_t v5_dio_shared(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct v5_inode *vi = V5_I(inode);
	struct v5_dio_begin b = { .iocb = iocb };
	const loff_t pos = iocb->ki_pos;
	size_t len = iov_iter_count(from);
	loff_t size;
	ssize_t ret = -EAGAIN;

	if (iocb->ki_flags & IOCB_APPEND || !len || pos < 0)
		return -EAGAIN;
	inode_lock_shared(inode);
	size = i_size_read(inode);
	if (!IS_NOSEC(inode) || pos >= size || len > size - pos || vi->tiny ||
	    vi->uncut || READ_ONCE(vi->disk_size) != size ||
	    advfs_v5_read_only(inode) || advfs_v5_shut_down(inode->i_sb))
		goto out;
	ret = generic_write_checks(iocb, from);
	if (ret <= 0)
		goto out;
	len = ret;	/* a limit can have made it shorter */
	ret = file_update_time(iocb->ki_filp);
	if (!ret)
		ret = iomap_dio_rw(iocb, from, V5_IOMAP, &v5_dio_ops,
		    (pos | len) & (i_blocksize(inode) - 1) ?
		    IOMAP_DIO_OVERWRITE_ONLY : 0, &b, 0);
	if (ret == -ENOTBLK)
		ret = -EAGAIN;
out:
	inode_unlock_shared(inode);
	return ret;
}

/* In parts, so that whoever waits for v5_write_end() does not wait for all of it */
static ssize_t v5_write_buffered(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	size_t rest = iov_iter_count(from), done = 0, len;
	ssize_t ret;
	int idx;

	do {
		len = min_t(size_t, rest, WRITE_PART -
		    (iocb->ki_pos & (WRITE_PART - 1)));
		iov_iter_truncate(from, len);
		idx = v5_write_begin(inode);
		ret = iomap_file_buffered_write(iocb, from, V5_IOMAP,
		    &v5_write_ops, NULL);
		v5_write_end(inode, idx);
		if (ret > 0) {
			rest -= ret;
			done += ret;
		}
		iov_iter_reexpand(from, rest);
	} while (ret == len && rest);
	return done ? done : ret;
}

/* wait is for the rest of a write, as there can be only one end of it. synced is
 * set if the device has everything that O_DSYNC needs. */
static ssize_t v5_write_once(struct kiocb *iocb, struct iov_iter *from,
    bool wait, bool *synced)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct v5_dio_begin b = { .iocb = iocb };
	loff_t size, end;
	ssize_t ret;

	*synced = false;
	if (iocb->ki_flags & IOCB_DIRECT && !wait) {
		*synced = true;
		ret = v5_dio_shared(iocb, from);
		if (ret != -EAGAIN)
			return ret;
		*synced = false;
	}

	inode_lock(inode);
	ret = generic_write_checks(iocb, from);
	if (ret <= 0)
		goto out;
	ret = advfs_v5_may_change(inode);
	if (!ret)
		ret = kiocb_modified(iocb);
	/* Those that share a block with this one */
	inode_dio_wait(inode);
	size = i_size_read(inode);
	end = iocb->ki_pos + iov_iter_count(from);
	if (!ret && end > size)
		ret = v5_clean_tail(inode);
	/* Behind the end, the last page can have anything from a mapping */
	if (!ret && iocb->ki_pos > size)
		ret = iomap_zero_range(inode, size, iocb->ki_pos - size, NULL,
		    V5_IOMAP, &v5_write_ops, NULL);
	if (ret)
		goto out;
	ret = -ENOTBLK;
	if (iocb->ki_flags & IOCB_DIRECT) {
		ret = iomap_dio_rw(iocb, from, V5_IOMAP, &v5_dio_ops,
		    IOMAP_DIO_FORCE_WAIT, &b, 0);
		/* It can have changed blocks behind the end, and the page cache
		 * need not know */
		if (ret < 0 && ret != -ENOTBLK && end > size)
			V5_I(inode)->tail = V5_TAIL_DIRTY;
		*synced = ret != -ENOTBLK;
	}
	/* Also if the pages could not be dropped for a direct write */
	if (ret == -ENOTBLK)
		ret = v5_write_buffered(iocb, from);
out:
	inode_unlock(inode);
	return ret;
}

static ssize_t v5_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	unsigned int tries = 0;
	ssize_t ret, done = 0;
	bool synced, sync = false, cut = false;

	for (;;) {
		struct iov_iter rest = *from;
		const loff_t pos = iocb->ki_pos;

		ret = v5_write_once(iocb, from, done || tries, &synced);
		if (ret > 0) {
			done += ret;
			sync |= !synced;
			tries = 0;
			/* The rest would go behind what others append */
			if (iocb->ki_flags & IOCB_APPEND)
				break;
		} else if (ret == -EDQUOT && iocb->ki_pos == pos && !cut) {
			*from = rest;
			cut = true;
			if (!advfs_v5_cut_all_ahead(inode->i_sb, inode, false))
				break;
			continue;
		} else if (ret == -ENOSPC && iocb->ki_pos == pos) {
			*from = rest;
		} else {
			break;
		}
		if (!iov_iter_count(from) ||
		    !advfs_v5_flush_accepted(inode->i_sb, &tries))
			break;
	}
	if (!done)
		return ret;
	return sync ? generic_write_sync(iocb, done) : done;
}

/* The caller has the inode lock and invalidate_lock */
static int v5_set_size(struct inode *inode, loff_t size)
{
	struct address_space *mapping = inode->i_mapping;
	loff_t old = i_size_read(inode), disk_size;
	struct v5_inode *vi = V5_I(inode);
	bool zeroed = false;
	int err;

	if (size == old && (vi->tiny || (!vi->uncut && !vi->map.list &&
	    !vi->map.height && vi->disk_size == size)))
		return 0;
	err = advfs_v5_may_change(inode);
	if (err)
		return err;
	inode_dio_wait(inode);
	if (size > old) {
		err = v5_clean_tail(inode);
		if (err)
			return err;
	} else {
		/* Until it has worked */
		vi->tail = V5_TAIL_DIRTY;
	}
	if (size > old)
		err = iomap_zero_range(inode, old, size - old, &zeroed,
		    V5_IOMAP, &v5_write_ops, NULL);
	else
		err = iomap_truncate_page(inode, size, &zeroed, V5_IOMAP,
		    &v5_write_ops, NULL);
	if (err)
		return err;
	truncate_setsize(inode, size);
	/* The transaction sets the size, so all data up to there comes first,
	 * and also the zeros from above: what is cut off now must not come back
	 * when the file grows */
	disk_size = READ_ONCE(vi->disk_size);
	if (size > disk_size && (zeroed || old != disk_size))
		err = filemap_write_and_wait_range(mapping, disk_size,
		    size - 1);
	else if (zeroed)
		err = filemap_write_and_wait_range(mapping, size - 1,
		    size - 1);
	if (!err)
		err = advfs_v5_truncate(inode, size, size > old);
	if (err && size > old && vi->disk_size != size)
		truncate_setsize(inode, old);
	else if (!err)
		vi->tail = V5_TAIL_CLEAN;
	/* That has cut them off too */
	if (!err && size <= old)
		advfs_v5_forget_ahead(inode);
	return err;
}

int advfs_v5_set_size(struct inode *inode, loff_t size)
{
	int err;

	if (!S_ISREG(inode->i_mode))
		return -EINVAL;
	filemap_invalidate_lock(inode->i_mapping);
	err = v5_set_size(inode, size);
	filemap_invalidate_unlock(inode->i_mapping);
	return err;
}

/* Zeros from pos to end. The blocks that are in there as a whole go away, or stay
 * as unwritten ones. The caller has the inode lock and invalidate_lock. */
static int v5_punch(struct inode *inode, loff_t pos, loff_t end, bool keep)
{
	const uint32_t bits = V5_SB(inode->i_sb)->blk_bits;
	const loff_t unit = max_t(loff_t, i_blocksize(inode), PAGE_SIZE);
	struct address_space *mapping = inode->i_mapping;
	struct punch a = { .inode = inode, .end = end >> bits, .keep = keep,
		.off = (pos + i_blocksize(inode) - 1) >> bits };
	loff_t from = round_down(pos, unit), to = round_up(end, unit) - 1;
	loff_t size = i_size_read(inode);
	int err;

	/* Writeback of these blocks has to be over */
	err = filemap_write_and_wait_range(mapping, from, to);
	if (err)
		return err;
	truncate_pagecache_range(inode, from, to);
	err = v5_punch_blks(&a);
	/* The rest is at most a part of the first and the last block */
	if (!err && pos < size)
		err = iomap_zero_range(inode, pos, min(end, size) - pos, NULL,
		    V5_IOMAP, &v5_write_ops, NULL);
	return err;
}

/* All pieces of a file from off on get another place, by so many blocks. pos is how
 * far this is done: from off to the end, or from the end back to off. */
struct shift {
	struct inode	*inode;
	uint64_t	off, by;	/* blocks */
	bool		back;		/* to make room at off */
	uint64_t	pos, next;
	bool		done;
	uint64_t	blks;		/* of the file after that */
};

static int shift_txn(struct v5_txn *t, void *arg)
{
	struct shift *a = arg;
	struct inode *inode = a->inode;
	struct super_block *sb = inode->i_sb;
	struct v5_inode *vi = V5_I(inode);
	const struct advfs5_cell_owner owner = file_owner(inode);
	struct txn_map *m = NULL;
	struct advfs5_extent x;
	uint64_t pos = a->pos;
	advfs5_file_t *f;
	int64_t blks;
	int err, n = 0;

	a->blks = inode->i_blocks >> (V5_SB(sb)->blk_bits - SECTOR_SHIFT);
	a->done = false;
	f = advfs_v5_txn_file(t, inode);
	if (!f)
		return -EIO;
	for (; !a->done && n < PUNCH_PIECES && !advfs_v5_txn_half_full(t);
	    n++) {
		/* The map from before this transaction. What that has changed is
		 * on the other side of pos. */
		err = advfs_v5_txn_lookup(t, &vi->map, a->back ? pos - 1 :
		    pos, &x);
		if (err)
			return err;
		if (a->back) {
			x.len = pos - x.off;
			if (x.off < a->off) {
				x.blk += a->off - x.off;
				x.len -= a->off - x.off;
				x.off = a->off;
			}
		} else {
			x.blk += pos - x.off;
			x.len -= pos - x.off;
			x.off = pos;
		}
		if (x.vd) {
			if (!m)
				m = advfs_v5_txn_map(t, &vi->map, vi->cell,
				    &owner);
			/* It can be only a part of the piece */
			if (!m || advfs_v5_map_move(m, &x, a->back ?
			    x.off + a->by : x.off - a->by))
				return -EIO;
		}
		pos = a->back ? x.off : x.off + x.len;
		a->done = a->back ? pos <= a->off :
		    pos > sb->s_maxbytes >> V5_SB(sb)->blk_bits;
	}
	a->next = pos;
	if (!m)
		return advfs_v5_txn_nothing(t);
	/* The tree can have more or fewer blocks */
	blks = advfs_v5_map_done(m, 0);
	f = advfs_v5_txn_file(t, inode);
	if (!f)
		return -EIO;
	advfs_v5_rec_from_inode(f, inode);
	a->blks = ADVFS_R64(f->blks);
	return advfs_v5_txn_count(t, inode, 0, blks);
}

static void shift_done(void *arg)
{
	struct shift *a = arg;

	set_blks(a->inode, a->blks);
}

/* Can the tree of the file grow as much as it could while all pieces move? What the
 * reserve is for would have too little otherwise, as data that write() has taken
 * already. Leaves that become empty stay in the tree, so new ones can come for all
 * that there are, and these can be half full. */
static int shift_room(struct inode *inode)
{
	const struct advfs5_cell_owner owner = file_owner(inode);
	struct super_block *sb = inode->i_sb;
	struct v5_inode *vi = V5_I(inode);
	const advfs5_file_t *f;
	advfs5_cell_t *c;
	uint64_t leaves;
	int err;

	if (!vi->map.height)
		return 0;
	c = kmalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	err = advfs_v5_read_cell(sb, vi->cell, &owner, c);
	f = err ? NULL : advfs5_cellrec_find(c, ADVFS5_CR_FILE);
	if (f) {
		leaves = div_u64(ADVFS_R64(f->extents),
		    advfs5_tree_max(V5_SB(sb)->blk_size) / 2) + 1;
		if (room_for_data(V5_SB(sb)) / 3 < leaves)
			err = -ENOSPC;
	}
	kfree(c);
	return err;
}

/*
 * Take the range out of a file, or put a hole there, and move everything behind it.
 * The caller has the inode lock and invalidate_lock. If the file has more pieces than
 * fit into one transaction, it can have a part of them at the new place after a crash
 * or an error, as with other filesystems. begun is set if it must not be tried again.
 */
static int v5_shift(struct inode *inode, loff_t pos, loff_t len, bool insert,
    bool *begun)
{
	struct super_block *sb = inode->i_sb;
	struct address_space *mapping = inode->i_mapping;
	struct v5_inode *vi = V5_I(inode);
	const uint32_t bits = V5_SB(sb)->blk_bits;
	const uint64_t last = sb->s_maxbytes >> bits;
	const loff_t from = round_down(pos, max_t(loff_t, i_blocksize(inode),
	    PAGE_SIZE));
	const loff_t size = i_size_read(inode);
	struct punch p = { .inode = inode, .off = pos >> bits,
		.end = (pos + len) >> bits, .always = true };
	struct shift s = { .inode = inode, .by = len >> bits, .back = insert,
		.off = (insert ? pos : pos + len) >> bits };
	struct advfs5_extent x;
	int err;

	/* The page cache has nothing at the old places then. This comes before the
	 * first change, as it can fail because there is no room. */
	err = filemap_write_and_wait_range(mapping, from, LLONG_MAX);
	if (!err)
		err = shift_room(inode);
	/* What is behind the end in the last block gets into the file, until the size is
	 * right. To insert, the new size does this. */
	if (!err && !insert)
		err = v5_clean_tail(inode);
	if (err)
		return err;
	if (insert) {
		/* Also what was reserved behind the end has to fit. The map can go on
		 * after the last piece, with holes. */
		x.off = last + 1;
		do {
			err = advfs_v5_lookup(sb, &vi->map, x.off - 1, &x);
			if (err)
				return err;
			cond_resched();
		} while (!x.vd && x.off > s.off);
		s.pos = x.vd ? x.off + x.len : x.off;
		if (s.pos > s.off && s.pos + s.by > last)
			return -EFBIG;
		/* The new end has only zeros in front of it */
		err = v5_set_size(inode, size + len);
		if (err)
			return err;
		*begun = true;
		/* What was behind the old end is zeros now */
		err = filemap_write_and_wait_range(mapping, from, LLONG_MAX);
		if (err) {
			v5_set_size(inode, size);
			return err;
		}
	} else {
		s.pos = s.off;
	}
	truncate_pagecache_range(inode, from, -1);
	if (!insert) {
		err = v5_punch_blks(&p);
		if (err)
			return err;
		*begun = true;
	}
	s.done = insert && s.pos <= s.off;
	while (!err && !s.done) {
		err = advfs_v5_run_beside(sb, shift_txn, shift_done, &s);
		/* Also if it has only seen holes, and has changed nothing */
		if (!err)
			s.pos = s.next;
		cond_resched();
	}
	return err || insert ? err : v5_set_size(inode, size - len);
}

static int v5_fill_range(struct inode *inode, loff_t pos, loff_t end)
{
	const uint32_t bits = V5_SB(inode->i_sb)->blk_bits;
	struct advfs5_extent x;
	int err;

	while (pos < end) {
		if (fatal_signal_pending(current))
			return -EINTR;
		cond_resched();
		err = advfs_v5_lookup(inode->i_sb, &V5_I(inode)->map,
		    pos >> bits, &x);
		if (!err && !x.vd) {
			err = v5_fill_hole(inode, pos, end - pos, false);
			if (!err)
				continue;
		}
		if (err)
			return err;
		if (x.off + x.len > (uint64_t)(end - 1) >> bits)
			break;
		pos = (x.off + x.len) << bits;
	}
	return 0;
}

/* Can all volumes make zeros without writing them? */
static bool v5_fast_zeros(struct v5_sb *vs)
{
	const int idx = srcu_read_lock(&vs->vol_srcu);
	bool all = true;
	uint32_t vd;

	for (vd = 1; vd <= ADVFS5_MAX_VD && all; vd++) {
		const struct v5_vol *vol = READ_ONCE(vs->vol[vd]);

		all = !vol || bdev_write_zeroes_unmap_sectors(vol->bdev);
	}
	srcu_read_unlock(&vs->vol_srcu, idx);
	return all;
}

/* Unwritten blocks of the range get zeros on the disk, and are written ones then. All of
 * it has blocks. With the inode lock and invalidate_lock, which the caller has since
 * v5_punch(), nobody has other data for them, and they stay where they are. */
static int v5_write_zeros(struct inode *inode, loff_t pos, loff_t end)
{
	struct v5_sb *vs = V5_SB(inode->i_sb);
	const uint32_t bits = vs->blk_bits;
	uint64_t off = pos >> bits, last = (uint64_t)(end - 1) >> bits;
	struct block_device *bdev;
	struct advfs5_extent x;
	/* To take the mark away can divide pieces, see ACC_FILE. Each time it is one change
	 * of the map, however long the piece is. */
	const uint64_t need = ACC_FILE + ACC_PIECE;
	int err = 0;

	for (; !err && off <= last; off = x.off + x.len) {
		err = advfs_v5_lookup(inode->i_sb, &V5_I(inode)->map, off, &x);
		if (err)
			break;
		if (WARN_ON_ONCE(!x.vd))
			return -EIO;
		x.blk += off - x.off;
		x.len = min(x.off + x.len, last + 1) - off;
		x.off = off;
		if (!x.unwritten)
			continue;
		bdev = v5_bdev(vs, x.vd);
		if (!bdev)
			return -EIO;
		if (!v5_accept_blks(vs, need))
			return -ENOSPC;
		err = blkdev_issue_zeroout(bdev, x.blk << (bits - SECTOR_SHIFT),
		    x.len << (bits - SECTOR_SHIFT), GFP_NOFS,
		    BLKDEV_ZERO_KILLABLE);
		if (!err)
			err = v5_written(inode, x.off << bits, x.len << bits,
			    false);
		atomic64_sub(need, &vs->accepted);
	}
	return err;
}

/* Can the range be taken out of the file, or put into it? */
static int v5_may_shift(struct inode *inode, int mode, loff_t pos, loff_t len)
{
	const loff_t size = i_size_read(inode);

	if ((pos | len) & (i_blocksize(inode) - 1))
		return -EINVAL;
	if (mode & FALLOC_FL_COLLAPSE_RANGE)
		return pos + len >= size ? -EINVAL : 0;
	if (pos >= size)
		return -EINVAL;
	if (len > inode->i_sb->s_maxbytes - size)
		return -EFBIG;
	return inode_newsize_ok(inode, size + len);
}

static int v5_fallocate_once(struct file *file, int mode, loff_t pos,
    loff_t len, bool *begun)
{
	const int shift = mode & (FALLOC_FL_COLLAPSE_RANGE |
	    FALLOC_FL_INSERT_RANGE);
	const bool zeros = mode & FALLOC_FL_WRITE_ZEROES;
	struct inode *inode = file_inode(file);
	struct address_space *mapping = inode->i_mapping;
	const loff_t end = pos + len;
	int err;

	if (!S_ISREG(inode->i_mode) || mode & ~(FALLOC_FL_KEEP_SIZE |
	    FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE |
	    FALLOC_FL_COLLAPSE_RANGE | FALLOC_FL_INSERT_RANGE |
	    FALLOC_FL_WRITE_ZEROES))
		return -EOPNOTSUPP;
	if (zeros && !v5_fast_zeros(V5_SB(inode->i_sb)))
		return -EOPNOTSUPP;

	inode_lock(inode);
	err = advfs_v5_may_change(inode);
	/* The VFS has looked without the lock */
	if (!err && IS_SWAPFILE(inode))
		err = -ETXTBSY;
	if (!err && shift)
		err = v5_may_shift(inode, mode, pos, len);
	else if (!err && !(mode & FALLOC_FL_KEEP_SIZE))
		err = inode_newsize_ok(inode, max(end, i_size_read(inode)));
	if (!err)
		err = file_modified(file);
	if (err)
		goto out;
	inode_dio_wait(inode);
	/* What the file gets now is to stay */
	advfs_v5_cut_ahead(inode);
	if (shift) {
		filemap_invalidate_lock(mapping);
		err = v5_shift(inode, pos, len, mode & FALLOC_FL_INSERT_RANGE,
		    begun);
		filemap_invalidate_unlock(mapping);
		goto out;
	}
	if (mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE)) {
		filemap_invalidate_lock(mapping);
		err = v5_punch(inode, pos, end, mode & FALLOC_FL_ZERO_RANGE);
		filemap_invalidate_unlock(mapping);
	}
	if (zeros) {
		filemap_invalidate_lock(mapping);
		err = v5_punch(inode, pos, end, true);
		/* The file gets longer while the blocks are unwritten, so nothing has to
		 * be cleared for that */
		if (!err)
			err = v5_fill_range(inode, pos, end);
		if (!err && end > i_size_read(inode))
			err = v5_set_size(inode, end);
		if (!err)
			err = v5_write_zeros(inode, pos, end);
		filemap_invalidate_unlock(mapping);
		goto out;
	}
	if (!err && !(mode & FALLOC_FL_PUNCH_HOLE))
		err = v5_fill_range(inode, pos, end);
	if (!err && !(mode & FALLOC_FL_KEEP_SIZE) && end > i_size_read(inode))
		err = advfs_v5_set_size(inode, end);
out:
	inode_unlock(inode);
	return err;
}

static long v5_fallocate(struct file *file, int mode, loff_t pos, loff_t len)
{
	struct inode *inode = file_inode(file);
	unsigned int tries = 0;
	bool begun = false;
	int err;

	/* What was done already is no work the second time, but nothing may be moved
	 * twice */
	do {
		err = v5_fallocate_once(file, mode, pos, len, &begun);
	} while (!begun && ((err == -ENOSPC &&
	    advfs_v5_flush_accepted(inode->i_sb, &tries)) || (err == -EDQUOT &&
	    !tries++ && advfs_v5_cut_all_ahead(inode->i_sb, inode, false))));
	if (!err && (file->f_flags & O_DSYNC || IS_SYNC(inode)))
		err = vfs_fsync(file, 0);
	return err;
}

static vm_fault_t v5_page_mkwrite(struct vm_fault *vmf)
{
	struct file *file = vmf->vma->vm_file;
	struct super_block *sb = file_inode(file)->i_sb;
	unsigned int tries = 0;
	vm_fault_t ret;
	int idx;

	if (advfs_v5_shut_down(sb))
		return VM_FAULT_SIGBUS;
	sb_start_pagefault(sb);
	file_update_time(file);
	do {
		filemap_invalidate_lock_shared(file->f_mapping);
		idx = v5_write_begin(file_inode(file));
		ret = iomap_page_mkwrite(vmf, V5_IOMAP, NULL);
		v5_write_end(file_inode(file), idx);
		filemap_invalidate_unlock_shared(file->f_mapping);
	} while (ret == VM_FAULT_SIGBUS && advfs_v5_flush_accepted(sb, &tries));
	sb_end_pagefault(sb);
	return ret;
}

static const struct vm_operations_struct v5_vm_ops = {
	.fault		= filemap_fault,
	.map_pages	= filemap_map_pages,
	.page_mkwrite	= v5_page_mkwrite,
};

static int v5_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct inode *inode = file_inode(file);

	if (advfs_v5_down(inode->i_sb))
		return -EIO;
	if (advfs_v5_read_only(inode) || V5_I(inode)->tiny)
		return generic_file_readonly_mmap(file, vma);
	file_accessed(file);
	vma->vm_ops = &v5_vm_ops;
	return 0;
}
/* The last one that could write has closed the file. If that is not the first time,
 * it is a file that somebody opens for each piece, and its blocks stay until it
 * leaves the memory. */
static int v5_release(struct inode *inode, struct file *file)
{
	struct v5_inode *vi = V5_I(inode);

	if (!(file->f_mode & FMODE_WRITE) || !READ_ONCE(vi->ahead_end) ||
	    atomic_read(&inode->i_writecount) != 1 ||
	    !sb_start_write_trylock(inode->i_sb))
		return 0;
	inode_lock(inode);
	if (!vi->ahead_kept)
		advfs_v5_cut_ahead(inode);
	vi->ahead_kept = true;
	inode_unlock(inode);
	sb_end_write(inode->i_sb);
	return 0;
}
#else
void advfs_v5_forget_ahead(struct inode *inode)
{
}

void advfs_v5_cut_ahead(struct inode *inode)
{
}

bool advfs_v5_cut_all_ahead(struct super_block *sb, struct inode *like,
    bool wait)
{
	return false;
}

int advfs_v5_set_size(struct inode *inode, loff_t size)
{
	return -EOPNOTSUPP;
}
#endif

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

static ssize_t v5_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	size_t behind = 0;
	ssize_t ret = 0;
	loff_t size;

	if (advfs_v5_down(inode->i_sb))
		return -EIO;
	if (!(iocb->ki_flags & IOCB_DIRECT))
		return generic_file_read_iter(iocb, to);
	/* So that nobody takes the blocks away */
	inode_lock_shared(inode);
	if (V5_I(inode)->tiny) {
		inode_unlock_shared(inode);
		iocb->ki_flags &= ~IOCB_DIRECT;
		return generic_file_read_iter(iocb, to);
	}
	/* The block with the end has zeros behind that. The next one can have
	 * anything, and the device would put it into the buffer. */
	size = i_size_read(inode);
	if (iocb->ki_pos < size) {
		size = round_up(size, i_blocksize(inode)) - iocb->ki_pos;
		if (iov_iter_count(to) > size) {
			behind = iov_iter_count(to) - size;
			iov_iter_truncate(to, size);
		}
		ret = iomap_dio_rw(iocb, to, V5_IOMAP, NULL, 0, NULL, 0);
		iov_iter_reexpand(to, iov_iter_count(to) + behind);
	}
	inode_unlock_shared(inode);
	file_accessed(iocb->ki_filp);
	return ret;
}

static ssize_t v5_splice_read(struct file *in, loff_t *pos,
    struct pipe_inode_info *pipe, size_t len, unsigned int flags)
{
	if (advfs_v5_down(file_inode(in)->i_sb))
		return -EIO;
	return filemap_splice_read(in, pos, pipe, len, flags);
}

static int v5_open(struct inode *inode, struct file *file)
{
	if (advfs_v5_down(inode->i_sb))
		return -EIO;
	file->f_mode |= FMODE_CAN_ODIRECT;
	return generic_file_open(inode, file);
}

static loff_t v5_llseek(struct file *file, loff_t offset, int whence)
{
	struct inode *inode = file->f_mapping->host;

	switch (whence) {
	case SEEK_HOLE:
		offset = iomap_seek_hole(inode, offset, V5_IOMAP);
		break;
	case SEEK_DATA:
		offset = iomap_seek_data(inode, offset, V5_IOMAP);
		break;
	default:
		return generic_file_llseek(file, offset, whence);
	}
	if (offset < 0)
		return offset;
	return vfs_setpos(file, offset, inode->i_sb->s_maxbytes);
}

static int v5_fiemap(struct inode *inode, struct fiemap_extent_info *info,
    u64 start, u64 len)
{
	if (info->fi_flags & FIEMAP_FLAG_XATTR)
		return advfs_v5_attr_fiemap(inode, info, start, len);
	return iomap_fiemap(inode, info, start, len, V5_IOMAP);
}

const struct file_operations advfs_v5_file_fops = {
	.llseek		= v5_llseek,
	.open		= v5_open,
	.read_iter	= v5_read_iter,
#if ADVFS_V5_WRITE
	.write_iter	= v5_write_iter,
	.release	= v5_release,
	.fallocate	= v5_fallocate,
	.splice_write	= iter_file_splice_write,
	.mmap		= v5_mmap,
#else
	.mmap		= generic_file_readonly_mmap,
#endif
	.splice_read	= v5_splice_read,
	.fsync		= advfs_v5_fsync,
	.setlease	= generic_setlease,
	.unlocked_ioctl	= advfs_v5_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
	.fop_flags	= FOP_DONTCACHE,
};

const struct inode_operations advfs_v5_file_iops = {
	.setattr	= advfs_v5_setattr,
	.getattr	= advfs_v5_getattr,
	.listxattr	= advfs_v5_listxattr,
	.get_inode_acl	= advfs_v5_get_acl,
	.set_acl	= advfs_v5_set_acl,
	.fileattr_get	= advfs_v5_fileattr_get,
	.fileattr_set	= advfs_v5_fileattr_set,
	.fiemap		= v5_fiemap,
};
