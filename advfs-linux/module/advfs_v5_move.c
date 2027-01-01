// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_move.c -- take everything off a volume of version 5
 *
 * The volume gets no new blocks any more, so it is enough to look at each file once.
 * Its cells, the values of its attributes, its blocks and those of its tree get another
 * place. Each step is one transaction. What a transaction copies goes to blocks that
 * are still free then. The log flushes the volumes before it writes the transaction, so
 * after a crash a file has its old blocks or its new ones.
 */

#include <linux/pagemap.h>
#include <linux/quotaops.h>
#include <linux/sched/signal.h>

#include "advfs_v5.h"

/* What one transaction copies at most */
#define COPY_MOST	SZ_1M
/* Blocks with metadata that go to one place */
#define META_RUN	8U
/* Leaves of a tree that a transaction looks at */
#define TREE_LEAVES	64U

/* A file, or something that has cells and blocks as a file */
struct part {
	struct super_block	*sb;
	uint32_t		vd;	/* the volume */
	uint64_t		kept;	/* files that cannot be changed */
	void			*buf;
	advfs5_cell_t		*c;	/* room for one */

	struct advfs5_cell_owner owner;
	struct v5_map		*map;
	uint64_t		*cell;	/* address of its first cell */
	struct v5_set		*set;	/* it has a number there, or NULL if it
					 * always has its place */
	struct inode		*inode;	/* or NULL */
	bool			meta;	/* its blocks have a header */

	uint64_t		pos;	/* next block to look at */
	uint32_t		to;	/* the volume of the last blocks, */
	uint64_t		goal;	/* and what is behind them */

	/* What a transaction has done */
	uint64_t		new_pos, new_goal, new_cell, blks;
	uint32_t		new_to;
	bool			more, moved;
};

/* ------------------------------------------------------------------ */
/* Cells                                                              */
/* ------------------------------------------------------------------ */

/* The entry in a file directory that has the first cell of this */
static advfs5_filenum_t *num_entry(struct v5_txn *t, const struct part *p)
{
	struct v5_sb *vs = V5_SB(p->sb);
	struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_FILES,
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FILESETS) };
	advfs5_filenum_t *e;
	uint32_t i;
	void *blk;

	if (p->map != &p->set->dir)
		return advfs_v5_txn_num(t, p->set, p->owner.file);
	owner.pos = advfs5_filenum_blk(vs->blk_size, p->set->num, &i);
	blk = advfs_v5_txn_map_get(t, &vs->set_dir, &owner);
	if (!blk)
		return NULL;
	e = (advfs5_filenum_t *)(blk + sizeof(advfs5_blk_t)) + i;
	return advfs_v5_txn_own_rest(t, e, sizeof(*e)) ? e : NULL;
}

static int cells_txn(struct v5_txn *t, void *arg)
{
	struct part *p = arg;
	struct advfs5_cell_owner owner = p->owner, before = owner;
	uint64_t addr = *p->cell, prev = 0;

	p->more = false;
	p->new_cell = addr;
	for (; addr; owner.place++) {
		advfs5_filenum_t *e;
		uint64_t here = addr;
		advfs5_cell_t *c;

		if (owner.place > U16_MAX)
			return -EUCLEAN;
		if (advfs_v5_txn_read_cell(t, addr, &owner, p->c))
			return -EIO;
		if (advfs5_addr_vd(addr) == p->vd) {
			p->more = advfs_v5_txn_half_full(t);
			if (p->more)
				break;
			c = advfs_v5_new_cell(t, &owner, 0, &here);
			if (!c)
				return -EIO;
			memcpy(c, p->c, sizeof(*c));
			if (owner.place) {
				before.place = owner.place - 1;
				c = advfs_v5_txn_cell(t, prev, &before);
				if (!c)
					return -EIO;
				c->next = ADVFS_W64(here);
			} else {
				e = num_entry(t, p);
				if (!e)
					return -EIO;
				e->cell = ADVFS_W64(here);
				p->new_cell = here;
			}
			if (advfs_v5_free_cell(t, addr, &owner))
				return -EIO;
		}
		prev = here;
		addr = ADVFS_R64(p->c->next);
	}
	return 0;
}

static void cells_done(void *arg)
{
	struct part *p = arg;
	struct v5_sb *vs = V5_SB(p->sb);

	*p->cell = p->new_cell;
	/* For v5_iget(), which can have read the old address */
	smp_store_release(&vs->moved, vs->moved + 1);
}

static int values_txn(struct v5_txn *t, void *arg)
{
	struct part *p = arg;

	return advfs_v5_move_values(t, p->inode, p->vd, &p->more);
}

/* Nobody else looks for the cells meanwhile */
static int move_cells(struct part *p)
{
	int err;

	do {
		err = advfs_v5_run(p->sb, cells_txn, cells_done, p);
	} while (!err && p->more);
	if (err || !p->inode)
		return err;
	do {
		err = advfs_v5_run(p->sb, values_txn, NULL, p);
	} while (!err && p->more);
	return err;
}

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

static int map_changed(struct v5_txn *t, struct txn_map *m, struct part *p)
{
	const int64_t blks = advfs_v5_map_done(m, 0);
	advfs5_file_t *f;

	if (!p->inode)
		return advfs_v5_txn_err(t);
	f = advfs_v5_txn_file(t, p->inode);
	if (!f)
		return -EIO;
	advfs_v5_rec_from_inode(f, p->inode);
	p->blks = ADVFS_R64(f->blks);
	return advfs_v5_txn_count(t, p->inode, 0, blks);
}

static void map_done(void *arg)
{
	struct part *p = arg;

	if (p->inode)
		p->inode->i_blocks = p->blks << (V5_SB(p->sb)->blk_bits -
		    SECTOR_SHIFT);
}

/* Go to the next piece on the volume. False if there is none. */
static int next_piece(struct part *p, struct advfs5_extent *x)
{
	const uint64_t end = (1ULL << 63) >> V5_SB(p->sb)->blk_bits;

	while (p->pos < end) {
		int err;

		cond_resched();
		if (fatal_signal_pending(current))
			return -EINTR;
		err = advfs_v5_lookup(p->sb, p->map, p->pos, x);
		if (err)
			return err;
		if (x->vd == p->vd)
			return true;
		p->pos = x->off + x->len;
	}
	return false;
}

static int copy_meta(struct v5_txn *t, struct part *p, uint64_t pos,
    uint64_t from, uint64_t to)
{
	struct advfs5_blk_owner owner = p->map->owner;
	struct buffer_head *bh;

	/* There are several kinds. advfs_v5_txn_move_blk() has all checks. */
	bh = advfs_v5_bread_raw(p->sb, advfs5_addr_vd(from),
	    advfs5_addr_blk(from));
	if (IS_ERR(bh))
		return PTR_ERR(bh);
	owner.magic = ADVFS_R32(((const advfs5_blk_t *)bh->b_data)->magic);
	brelse(bh);
	owner.pos = pos;
	return advfs_v5_txn_move_blk(t, from, to, &owner);
}

static int copy(struct v5_txn *t, struct part *p, const struct advfs5_extent *x,
    const struct advfs5_extent *new)
{
	struct v5_sb *vs = V5_SB(p->sb);
	const uint32_t shift = vs->blk_bits - SECTOR_SHIFT;
	const size_t len = new->len << vs->blk_bits;
	uint32_t i;
	int err = 0;

	for (i = 0; p->meta && i < new->len && !err; i++)
		err = copy_meta(t, p, new->off + i, advfs5_addr(x->vd, x->blk +
		    new->off - x->off + i), advfs5_addr(new->vd, new->blk + i));
	if (p->meta || x->unwritten)
		return err;
	err = advfs_v5_copy_io(vs->vol[x->vd]->bdev, (x->blk + new->off - x->off) <<
	    shift, p->buf, len, REQ_OP_READ);
	return err ? err : advfs_v5_copy_io(vs->vol[new->vd]->bdev,
	    new->blk << shift, p->buf, len, REQ_OP_WRITE);
}

/* The next pieces on the volume, from p->pos on */
static int pieces_txn(struct v5_txn *t, void *arg)
{
	struct part *p = arg;
	struct txn_map *m = advfs_v5_txn_map(t, p->map, *p->cell, &p->owner);
	uint32_t left = COPY_MOST >> V5_SB(p->sb)->blk_bits;
	uint64_t pos = p->pos, goal = p->goal;
	struct advfs5_extent x, new;
	uint32_t to = p->to;
	int err;

	if (!m)
		return -EIO;
	advfs_v5_txn_keep_reserve(t);
	for (; left && !advfs_v5_txn_half_full(t); left -= new.len) {
		/* The map from before this transaction */
		err = advfs_v5_lookup(p->sb, p->map, pos, &x);
		if (err)
			return err;
		if (x.vd != p->vd)
			break;
		new = (struct advfs5_extent){ .off = pos, .vd = to,
			.unwritten = x.unwritten };
		new.len = min_t(uint64_t, x.off + x.len - pos,
		    p->meta ? min(left, META_RUN) : left);
		new.len = advfs_v5_alloc_data(t, &new.vd, goal, new.len, 0,
		    &new.blk);
		if (!new.len)
			return -EIO;
		err = copy(t, p, &x, &new);
		if (err)
			return err;
		if (advfs_v5_map_set(m, &new) || advfs_v5_free(t, x.vd,
		    x.blk + pos - x.off, new.len, p->meta))
			return -EIO;
		pos += new.len;
		to = new.vd;
		goal = new.blk + new.len;
	}
	p->new_pos = pos;
	p->new_to = to;
	p->new_goal = goal;
	return map_changed(t, m, p);
}

/* The caller has the locks for the contents of a file */
static int move_piece(struct part *p)
{
	int err = advfs_v5_run(p->sb, pieces_txn, map_done, p);

	if (err)
		return err;
	p->pos = p->new_pos;
	p->to = p->new_to;
	p->goal = p->new_goal;
	return 0;
}

static int tree_txn(struct v5_txn *t, void *arg)
{
	struct part *p = arg;
	struct txn_map *m = advfs_v5_txn_map(t, p->map, *p->cell, &p->owner);
	uint32_t i;

	if (!m)
		return -EIO;
	p->moved = false;
	p->new_pos = p->pos;
	for (i = 0; i < TREE_LEAVES && p->new_pos != ~0ULL &&
	    !advfs_v5_txn_half_full(t); i++)
		if (advfs_v5_map_move_tree(m, p->vd, &p->new_pos, &p->moved))
			return -EIO;
	/* Nothing has changed, so nothing is written */
	return p->moved ? map_changed(t, m, p) : -ECANCELED;
}

static int move_tree(struct part *p)
{
	int err = 0;

	for (p->pos = 0; !err && p->pos != ~0ULL && READ_ONCE(p->map->height);
	    p->pos = p->new_pos) {
		if (fatal_signal_pending(current))
			return -EINTR;
		cond_resched();
		err = advfs_v5_run(p->sb, tree_txn, map_done, p);
		if (err == -ECANCELED && !p->moved)
			err = 0;
	}
	return err;
}

/* Something without an inode */
static int move_part(struct part *p)
{
	unsigned int tries = 0;
	struct advfs5_extent x;
	int err;

	p->inode = NULL;
	p->meta = true;
	p->pos = p->goal = p->to = 0;
	while ((err = next_piece(p, &x)) > 0) {
		err = move_piece(p);
		if (err == -ENOSPC && advfs_v5_flush_accepted(p->sb, &tries))
			continue;
		if (err)
			break;
		tries = 0;
	}
	return err ? err : move_tree(p);
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

/* Everything on the volume can take hours, and a freeze need not wait for more than one
 * step. The mount still cannot get read-only. The caller has no other lock than
 * vols_lock. */
static void let_freeze(struct super_block *sb)
{
	sb_end_write(sb);
	sb_start_write(sb);
}

/* Data that is in the page cache stays there. But whoever reads a page or writes one
 * can still use the old blocks, and has the lock of the page as long as that. */
static int wait_for_pages(struct inode *inode, loff_t from, loff_t to)
{
	int err = filemap_write_and_wait_range(inode->i_mapping, from, to);

	if (!err)
		err = invalidate_inode_pages2_range(inode->i_mapping,
		    from >> PAGE_SHIFT, to >> PAGE_SHIFT);
	/* It had the lock of all of them */
	return err == -EBUSY ? 0 : err;
}

static int move_contents(struct part *p)
{
	struct inode *inode = p->inode;
	const uint32_t bits = V5_SB(p->sb)->blk_bits;
	unsigned int tries = 0;
	struct advfs5_extent x;
	loff_t from, to;
	bool full;
	int err;

	/* Without a lock to find something, as nothing new gets there */
	while ((err = next_piece(p, &x)) > 0) {
		/* Others can use the file between two steps */
		let_freeze(p->sb);
		inode_lock(inode);
		if (IS_SWAPFILE(inode)) {
			inode_unlock(inode);
			return -ETXTBSY;
		}
		inode_dio_wait(inode);
		filemap_invalidate_lock(inode->i_mapping);
		from = p->pos << bits;
		to = from + COPY_MOST - 1;
		err = p->meta ? 0 : wait_for_pages(inode, from, to);
		full = false;
		if (!err) {
			err = move_piece(p);
			full = err == -ENOSPC;
		}
		/* The target of a link is read without these locks */
		if (!err && !p->meta)
			err = wait_for_pages(inode, from, to);
		filemap_invalidate_unlock(inode->i_mapping);
		inode_unlock(inode);
		/* What files only have because they grow, and what is kept for data
		 * that is not written yet, can be all that is missing */
		if (full && advfs_v5_flush_accepted(p->sb, &tries))
			continue;
		if (err)
			break;
		tries = 0;
	}
	return err;
}

static int move_inode(struct part *p, struct inode *inode)
{
	struct v5_inode *vi = V5_I(inode);
	struct v5_names *names;
	struct advfs5_extent x;
	int err;

	p->inode = inode;
	p->owner = advfs_v5_file_owner(inode);
	p->map = &vi->map;
	p->cell = &vi->cell;
	p->set = vi->set;
	p->meta = S_ISDIR(inode->i_mode);
	p->pos = p->goal = 0;
	if (vi->read_only || vi->set->read_only) {
		err = next_piece(p, &x);
		if (err > 0) {
			advfs_err(p->sb, "file %llu of %s cannot be changed, so it keeps its blocks\n",
			    vi->file, vi->set->name);
			err = -EOPNOTSUPP;
		}
		/* Cells, trees and values are seen in the end */
		p->kept++;
		return err;
	}
	inode_lock(inode);
	down_write(&vi->attr_sem);
	err = move_cells(p);
	up_write(&vi->attr_sem);
	inode_unlock(inode);

	p->to = advfs_v5_data_vol(V5_SB(p->sb), vi->file, 0);
	if (!err)
		err = move_contents(p);
	if (!err)
		err = move_tree(p);
	/* An index that comes later has no block here */
	names = smp_load_acquire(&vi->names);
	if (err || !names)
		return err;
	p->map = &names->map;
	return move_tree(p);
}

/* The file of a quota. Nobody turns quotas on or off meanwhile. */
static int move_quota(struct part *p, struct v5_set *set, uint32_t num,
    uint64_t cell, uint32_t reuse)
{
	struct v5_quota *q = &set->quota[num - ADVFS5_FILE_USRQUOTA];
	struct v5_map map = {};
	int err = 0;

	p->inode = NULL;
	p->owner = (struct advfs5_cell_owner){ .fileset = set->num,
		.file = num, .reuse = reuse };
	p->set = set;
	init_rwsem(&map.sem);
	if (q->cell) {
		p->map = &q->map;
		p->cell = &q->cell;
	} else {
		/* It was never on since the mount */
		p->map = &map;
		p->cell = &cell;
		err = advfs_v5_read_cell(p->sb, cell, &p->owner, p->c);
		if (!err)
			err = advfs_v5_map_init(&map, p->c);
	}
	if (!err)
		err = move_cells(p);
	if (!err)
		err = move_part(p);
	advfs_v5_map_free(&map);
	return err;
}

static int move_files(struct part *p, struct v5_set *set)
{
	uint64_t num, cell;
	uint32_t reuse;
	int err;

	for (num = 1; !(err = advfs_v5_next_num(p->sb, &set->dir,
	    ADVFS5_DIRECTORY_FILE(set->num), set->reuse,
	    READ_ONCE(set->dir_blks), ~0ULL, &num, &cell, &reuse)); num++) {
		struct inode *inode;

		let_freeze(p->sb);
		if (num >= ADVFS5_FILE_USRQUOTA && num <= ADVFS5_FILE_PRJQUOTA) {
			down_read(&p->sb->s_umount);
			err = move_quota(p, set, num, cell, reuse);
			up_read(&p->sb->s_umount);
			if (err)
				return err;
			continue;
		}
		/* Also one without a name that is still open, or whose deletion goes on
		 * after a crash */
		inode = advfs_v5_iget_handle(p->sb, set, num, reuse);
		if (inode == ERR_PTR(-ESTALE))
			continue;
		if (IS_ERR(inode))
			return PTR_ERR(inode);
		err = move_inode(p, inode);
		iput(inode);
		if (err)
			return err;
	}
	return err == -ENOENT ? 0 : err;
}

static int move_set(struct part *p, struct v5_set *set)
{
	struct v5_sb *vs = V5_SB(p->sb);
	int err;

	p->inode = NULL;
	p->owner = (struct advfs5_cell_owner){
		.file = ADVFS5_DIRECTORY_FILE(set->num), .reuse = set->reuse };
	p->set = set;
	p->map = &set->dir;
	p->cell = &set->cell;
	/* Whoever loads a fileset has this */
	mutex_lock(&vs->lock);
	err = move_cells(p);
	mutex_unlock(&vs->lock);
	if (!err)
		err = move_part(p);
	return err ? err : move_files(p, set);
}

/* A file with a fixed cell on volume 1, but its blocks can be anywhere */
static int move_fixed(struct part *p, uint32_t n, struct v5_map *map)
{
	uint64_t cell = advfs5_cell_addr(1, ADVFS5_FIXED_BLK, n);

	p->owner = (struct advfs5_cell_owner){
		.file = ADVFS5_FIXED_FILE(1, n) };
	p->map = map;
	p->cell = &cell;
	p->set = NULL;
	return move_part(p);
}

static int move_all(struct part *p)
{
	struct v5_sb *vs = V5_SB(p->sb);
	uint64_t num, cell;
	uint32_t reuse;
	int err;

	err = move_fixed(p, ADVFS5_FIXED_WORK, &vs->work);
	if (!err)
		err = move_fixed(p, ADVFS5_FIXED_FILESETS, &vs->set_dir);
	if (err)
		return err;
	for (num = 1; !(err = advfs_v5_next_num(p->sb, &vs->set_dir,
	    ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FILESETS), 0, vs->set_blks,
	    ADVFS5_MAX_FILESET, &num, &cell, &reuse)); num++) {
		struct v5_set *set = advfs_v5_get_set(p->sb, num);

		err = IS_ERR(set) ? PTR_ERR(set) : move_set(p, set);
		if (err)
			return err;
	}
	return err == -ENOENT ? 0 : err;
}

/* kept is how many files cannot be changed. They can still have something there. */
int advfs_v5_move_all(struct super_block *sb, uint32_t vd, uint64_t *kept)
{
	struct part *p = kzalloc(sizeof(*p), GFP_KERNEL);
	int err;

	if (!p)
		return -ENOMEM;
	p->sb = sb;
	p->vd = vd;
	p->c = kmalloc(sizeof(*p->c), GFP_KERNEL);
	p->buf = kvmalloc(COPY_MOST, GFP_KERNEL);
	err = p->buf && p->c ? move_all(p) : -ENOMEM;
	*kept = p->kept;
	kvfree(p->buf);
	kfree(p->c);
	kfree(p);
	return err;
}
