// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_defrag.c -- put the pieces of a file of version 5 together
 *
 * The new blocks first belong to the file as unwritten ones, far behind its end.
 * Then the data is copied, and one transaction gives them their place in the file
 * and frees the old ones. The log flushes the device before it writes that. So after
 * a crash the file has its old blocks or its new ones, and never a block that is not
 * written. The unwritten ones behind the end can stay then, as those of fallocate(),
 * and the next time takes them away. It takes also those that fallocate() put into
 * the last 4 MiB that a file can have, as nothing tells them apart.
 */

#include <linux/bio.h>
#include <linux/pagemap.h>
#include <linux/sched/signal.h>

#include "advfs_v5.h"

#if ADVFS_V5_WRITE
/* A piece of that size is good, and stays where it is */
#define PIECE_GOOD	SZ_8M
/* What is put in one piece at most */
#define RUN_MOST	SZ_64M
/* What one transaction moves */
#define MOVE_MOST	SZ_4M
#define MOVE_PIECES	16U
#define COPY_SIZE	SZ_256K

/* A part of a file without holes */
struct run {
	uint32_t	vd;		/* of the first piece */
	uint64_t	off, len;	/* blocks */
	uint32_t	pieces;
};

struct move {
	struct inode	*inode;
	uint64_t	off, len;	/* blocks of the file */
	uint64_t	park;		/* where the new ones are first */
	uint64_t	end;		/* of the run */
	uint32_t	vd;		/* where the new blocks are */
	uint64_t	goal;		/* behind the last ones, or 0 */
	uint64_t	planned;	/* up to there it has a new place */
	uint64_t	blk;		/* new address */
	uint64_t	blks;		/* of the file after that */
	uint64_t	copied;		/* blocks, by all moves */
	bool		useless;	/* a new place is not better */
};

/* The next run with more than one piece. len is 0 if there is none. */
static int next_run(struct inode *inode, uint64_t pos, uint64_t end,
    struct run *run)
{
	struct super_block *sb = inode->i_sb;
	const uint32_t bits = V5_SB(sb)->blk_bits;
	struct advfs5_extent x;
	uint64_t next = 0;
	int err;

	for (*run = (struct run){}; ; pos = x.off + x.len) {
		bool fits;

		if (fatal_signal_pending(current))
			return -EINTR;
		cond_resched();
		x = (struct advfs5_extent){};
		err = pos < end ? advfs_v5_lookup(sb, &V5_I(inode)->map, pos,
		    &x) : 0;
		if (err)
			return err;
		fits = x.vd && x.len < PIECE_GOOD >> bits &&
		    run->len + x.len <= RUN_MOST >> bits;
		if (run->len && !fits) {
			if (run->pieces > 1)
				return 0;
			*run = (struct run){};
			fits = x.vd && x.len < PIECE_GOOD >> bits;
		}
		if (pos >= end)
			return 0;
		if (!fits)
			continue;
		if (!run->len) {
			run->off = x.off;
			run->vd = x.vd;
		}
		if (!run->len || advfs5_addr(x.vd, x.blk) != next)
			run->pieces++;
		run->len = x.off + x.len - run->off;
		next = advfs5_addr(x.vd, x.blk + x.len);
	}
}

static struct txn_map *file_map(struct v5_txn *t, struct inode *inode)
{
	const struct advfs5_cell_owner owner = advfs_v5_file_owner(inode);

	return advfs_v5_txn_map(t, &V5_I(inode)->map, V5_I(inode)->cell,
	    &owner);
}

static int map_changed(struct v5_txn *t, struct txn_map *m, struct move *a,
    int64_t blks)
{
	advfs5_file_t *f;

	blks = advfs_v5_map_done(m, blks);
	f = advfs_v5_txn_file(t, a->inode);
	if (!f)
		return -EIO;
	advfs_v5_rec_from_inode(f, a->inode);
	a->blks = ADVFS_R64(f->blks);
	return advfs_v5_txn_count(t, a->inode, 0, blks);
}

static void move_done(void *arg)
{
	struct move *a = arg;

	a->inode->i_blocks = a->blks << (V5_SB(a->inode->i_sb)->blk_bits -
	    SECTOR_SHIFT);
}

/* Has the file fewer pieces when found blocks from a->off on go to a->blk? The end of
 * what goes there can divide a piece. */
static int is_better(struct move *a, uint32_t found)
{
	const uint64_t end = min(a->end, a->off + found);
	uint64_t pos, next = a->goal ? advfs5_addr(a->vd, a->goal) : 0;
	uint32_t before = 0, after = a->blk != a->goal;
	struct advfs5_extent x;
	int err;

	if (a->blk == a->goal && a->off + a->len <= a->planned)
		return 1;
	for (pos = a->off; pos < end; pos = x.off + x.len) {
		err = advfs_v5_lookup(a->inode->i_sb, &V5_I(a->inode)->map,
		    pos, &x);
		if (err)
			return err;
		before += !x.vd || advfs5_addr(x.vd, x.blk + pos - x.off) !=
		    next;
		next = x.vd ? advfs5_addr(x.vd, x.blk + x.len) : 0;
		/* The end adds one at most */
		if (before > after + 1)
			return 1;
	}
	return before > after + (pos > end && end < a->end);
}

/* New blocks in one piece, or none */
static int park_txn(struct v5_txn *t, void *arg)
{
	struct move *a = arg;
	struct advfs5_extent x = { .off = a->park, .len = a->len, .vd = a->vd,
		.unwritten = true };
	/* From here on nobody else changes the map that is_better() reads */
	struct txn_map *m = file_map(t, a->inode);
	uint32_t found;
	int ret;

	if (!m)
		return -EIO;
	advfs_v5_txn_keep_reserve(t);
	if (advfs_v5_alloc_run(t, a->vd, a->goal, a->len, a->end - a->off, &x.blk,
	    &found) < a->len)
		return -ENOSPC;
	a->blk = x.blk;
	ret = is_better(a, found);
	a->useless = !ret;
	if (ret <= 0)
		return ret ? ret : -ECANCELED;
	if (a->blk != a->goal)
		a->planned = a->off + found;
	if (advfs_v5_map_set(m, &x))
		return -EIO;
	return map_changed(t, m, a, a->len);
}

/* The new blocks get the place of the old ones */
static int swap_txn(struct v5_txn *t, void *arg)
{
	struct move *a = arg;
	const uint64_t end = a->off + a->len;
	struct advfs5_extent x, new = { .off = a->park, .len = a->len };
	struct txn_map *m = file_map(t, a->inode);
	uint64_t pos;
	int err;

	if (!m || advfs_v5_map_set(m, &new))
		return -EIO;
	for (pos = a->off; pos < end; pos += x.len) {
		/* The map from before this transaction */
		err = advfs_v5_lookup(a->inode->i_sb, &V5_I(a->inode)->map,
		    pos, &x);
		if (err)
			return err;
		if (WARN_ON_ONCE(!x.vd))
			return -EIO;
		x.blk += pos - x.off;
		x.len = min(end, x.off + x.len) - pos;
		x.off = pos;
		new = x;
		new.vd = a->vd;
		new.blk = a->blk + pos - a->off;
		if (advfs_v5_map_set(m, &new) ||
		    advfs_v5_free(t, x.vd, x.blk, x.len, false))
			return -EIO;
	}
	return map_changed(t, m, a, -(int64_t)a->len);
}

/* The place where the new blocks are first: the last blocks that a file can have */
static uint64_t park_end(const struct inode *inode)
{
	return inode->i_sb->s_maxbytes >> V5_SB(inode->i_sb)->blk_bits;
}

static uint64_t park_start(const struct inode *inode)
{
	return park_end(inode) - (MOVE_MOST >> V5_SB(inode->i_sb)->blk_bits);
}

/* Free whatever is in that place, one piece of the map after the other */
static int unpark_txn(struct v5_txn *t, void *arg)
{
	struct move *a = arg;
	const uint64_t end = park_end(a->inode);
	struct txn_map *m = file_map(t, a->inode);
	struct advfs5_extent x, hole;
	int64_t blks = 0;
	uint64_t pos;
	int err;

	if (!m)
		return -EIO;
	for (pos = park_start(a->inode); pos < end; pos = x.off + x.len) {
		/* The map from before this transaction */
		err = advfs_v5_lookup(a->inode->i_sb, &V5_I(a->inode)->map,
		    pos, &x);
		if (err)
			return err;
		x.blk += pos - x.off;
		x.len = min(end, x.off + x.len) - pos;
		x.off = pos;
		if (!x.vd)
			continue;
		if (advfs_v5_txn_half_full(t))
			break;		/* the rest is for the next one */
		hole = (struct advfs5_extent){ .off = pos, .len = x.len };
		blks -= x.len;
		if (advfs_v5_map_set(m, &hole) ||
		    advfs_v5_free(t, x.vd, x.blk, x.len, false))
			return -EIO;
	}
	return map_changed(t, m, a, blks);
}

/* A crash can leave blocks there */
static int unpark(struct move *a)
{
	struct inode *inode = a->inode;
	struct advfs5_extent x;
	uint64_t pos;
	int err;

	for (pos = park_start(inode); pos < park_end(inode);) {
		err = advfs_v5_lookup(inode->i_sb, &V5_I(inode)->map, pos, &x);
		if (!err && x.vd)
			err = advfs_v5_run_beside(inode->i_sb, unpark_txn,
			    move_done, a);
		if (err)
			return err;
		if (!x.vd)
			pos = x.off + x.len;
	}
	return 0;
}

/* The new blocks need one hole, and the map can have more than one there */
static int find_park(struct move *a)
{
	const uint64_t end = park_end(a->inode);
	struct advfs5_extent x;
	uint64_t pos, len, most = 0;
	int err;

	for (pos = park_start(a->inode); pos < end && most < a->len;
	    pos = x.off + x.len) {
		err = advfs_v5_lookup(a->inode->i_sb, &V5_I(a->inode)->map,
		    pos, &x);
		if (err)
			return err;
		len = min(end, x.off + x.len) - pos;
		if (!x.vd && len > most) {
			most = len;
			a->park = pos;
		}
	}
	a->len = min(a->len, most);
	return a->len ? 0 : -EFBIG;
}

/* How many blocks from a->off on can one transaction move? None if others made a hole
 * there. */
static int move_len(struct move *a)
{
	struct super_block *sb = a->inode->i_sb;
	const uint64_t end = min(a->end, a->off + (MOVE_MOST >>
	    V5_SB(sb)->blk_bits));
	struct advfs5_extent x;
	uint64_t pos = a->off;
	uint32_t n;
	int err;

	for (n = 0; pos < end && n < MOVE_PIECES; n++) {
		err = advfs_v5_lookup(sb, &V5_I(a->inode)->map, pos, &x);
		if (err)
			return err;
		if (!x.vd)
			break;
		pos = x.off + x.len;
	}
	a->len = min(pos, end) - a->off;
	return 0;
}

/* Unwritten blocks have nothing to copy */
static int copy(struct move *a, void *buf, uint32_t size)
{
	struct v5_sb *vs = V5_SB(a->inode->i_sb);
	const uint64_t end = a->off + a->len;
	struct advfs5_extent x;
	uint64_t pos, n;
	int err;

	for (pos = a->off; pos < end; pos += n) {
		const uint64_t to = a->blk + pos - a->off;

		err = advfs_v5_lookup(a->inode->i_sb, &V5_I(a->inode)->map,
		    pos, &x);
		if (err)
			return err;
		n = min(end, x.off + x.len) - pos;
		if (x.unwritten)
			continue;
		n = min_t(uint64_t, n, size >> vs->blk_bits);
		x.blk += pos - x.off;
		err = bdev_rw_virt(vs->vol[x.vd]->bdev, x.blk <<
		    (vs->blk_bits - SECTOR_SHIFT), buf, n << vs->blk_bits,
		    REQ_OP_READ);
		if (!err)
			err = bdev_rw_virt(vs->vol[a->vd]->bdev, to <<
			    (vs->blk_bits - SECTOR_SHIFT), buf,
			    n << vs->blk_bits, REQ_OP_WRITE);
		if (err)
			return err;
		a->copied += n;
		cond_resched();
	}
	return 0;
}

/* The next part of a run. The caller has the inode lock and invalidate_lock. */
static int move(struct move *a, void *buf, uint32_t size)
{
	struct inode *inode = a->inode;
	const uint32_t bits = V5_SB(inode->i_sb)->blk_bits;
	struct advfs5_extent x;
	loff_t from, to;
	int err;

	/* Writeback can divide unwritten pieces, so it comes before they are counted */
	from = a->off << bits;
	to = min(from + MOVE_MOST, (loff_t)(a->end << bits)) - 1;
	err = filemap_write_and_wait_range(inode->i_mapping, from, to);
	if (!err)
		err = unpark(a);
	if (!err)
		err = move_len(a);
	if (!err && a->len)
		err = find_park(a);
	if (err)
		return err;
	if (!a->len) {
		a->off = a->end;
		return 0;
	}
	to = ((a->off + a->len) << bits) - 1;
	err = invalidate_inode_pages2_range(inode->i_mapping,
	    from >> PAGE_SHIFT, to >> PAGE_SHIFT);
	if (err)
		return err;
	a->useless = false;
	err = advfs_v5_run_beside(inode->i_sb, park_txn, move_done, a);
	if (err == -ECANCELED && a->useless) {
		err = advfs_v5_lookup(inode->i_sb, &V5_I(inode)->map,
		    a->off + a->len - 1, &x);
		a->goal = x.vd == a->vd ? x.blk + a->off + a->len - x.off : 0;
		a->off += a->len;
		return err;
	}
	if (err == -ENOSPC) {
		/* A shorter run can still find a place */
		a->off = a->end;
		return 0;
	}
	if (err)
		return err;
	err = copy(a, buf, size);
	if (!err)
		err = advfs_v5_run_beside(inode->i_sb, swap_txn, move_done, a);
	if (err) {
		unpark(a);
		return err;
	}
	a->goal = a->blk + a->len;
	a->off += a->len;
	return 0;
}

/* Bytes from pos to end. moved is how many of them were copied. */
int advfs_v5_defrag(struct inode *inode, uint64_t pos, uint64_t end,
    uint64_t *moved)
{
	const uint32_t bits = V5_SB(inode->i_sb)->blk_bits;
	struct move a = { .inode = inode, .off = pos >> bits };
	uint32_t size = COPY_SIZE;
	bool more = true;
	struct run run;
	void *buf;
	int err;

	*moved = 0;
	while (!(buf = kmalloc(size, GFP_KERNEL | __GFP_NOWARN))) {
		size /= 2;
		if (size >> bits == 0)
			return -ENOMEM;
	}
	do {
		uint64_t last;

		/* Others can use the file between two moves */
		inode_lock(inode);
		err = IS_SWAPFILE(inode) ? -ETXTBSY : V5_I(inode)->tiny ? 0 :
		    advfs_v5_may_change(inode);
		inode_dio_wait(inode);
		filemap_invalidate_lock(inode->i_mapping);
		last = DIV_ROUND_UP_ULL(min_t(uint64_t, end,
		    i_size_read(inode)), i_blocksize(inode));
		if (!err && i_size_read(inode) >> bits >= park_start(inode))
			err = -EFBIG;
		if (V5_I(inode)->tiny)
			more = false;
		if (!err && more && a.off >= a.end) {
			err = next_run(inode, a.off, last, &run);
			more = run.len;
			if (!err && more) {
				a.vd = run.vd;
				a.off = run.off;
				a.end = min(run.off + run.len,
				    park_start(inode));
				a.goal = 0;
				a.planned = 0;
			}
		}
		if (!err && more)
			err = move(&a, buf, size);
		filemap_invalidate_unlock(inode->i_mapping);
		inode_unlock(inode);
		cond_resched();
		if (!err && fatal_signal_pending(current))
			err = -EINTR;
	} while (!err && more);
	kfree(buf);
	*moved = a.copied << bits;
	return err;
}
#else
int advfs_v5_defrag(struct inode *inode, uint64_t pos, uint64_t end,
    uint64_t *moved)
{
	*moved = 0;
	return -EOPNOTSUPP;
}
#endif
