// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_attr.c -- change the extended attributes of files of version 5
 *
 * An attribute is a record in one of the cells of a file. Its value goes on in the
 * next cells if there is no room, or it has blocks if it is longer. Each change is
 * one transaction. An attribute that is replaced is removed and added again, so a
 * reader could see it twice, or half of it: attr_sem of the inode keeps them apart.
 *
 * A cell in the middle of the chain stays in it when it gets empty, as each cell
 * knows its place. The next attribute that fits uses it.
 */

#include <linux/buffer_head.h>
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <linux/security.h>
#include <linux/xattr.h>

#include "advfs_v5.h"
#include "advfs5_crc.h"

/* The first cell keeps so much for the map of the blocks: a list with 4 pieces, or
 * the root of a tree and one record more */
#define KEEP_FIRST	128U

/* Cells that a file can have. More would make each change slow. */
#define CHAIN_MAX	4096U

/* Pieces of a value on a volume with few free blocks. The list always fits in one
 * cell with the name. */
#define PIECES_MAX	8U

/* The most blocks of a value */
#define VALUE_BLKS	(ADVFS5_ATTR_MAX_VALUE / 4096U)

/* The bytes that a record in an empty cell can have, after its first 8 */
#define CELL_ALL	(ADVFS5_CELL_ROOM - (uint32_t)sizeof(advfs5_cellrec_t))

/* The cells at the end that a transaction can free */
#define LAST_CELLS	32U

/* A place in the chain of cells */
struct at {
	uint64_t	addr;
	uint32_t	place;
};

static uint32_t rec_type(const advfs5_cellrec_t *r)
{
	return r && advfs5_cellrec_known(r) ? ADVFS_R16(r->type) : 0;
}

static uint32_t rec_len(const advfs5_cellrec_t *r)
{
	return ADVFS_R16(r->len) - (uint32_t)sizeof(*r);
}

/* Does the cell go on with an attribute of the one before? */
static bool goes_on(const advfs5_cell_t *c)
{
	return rec_type(advfs5_cellrec_next(c, NULL)) == ADVFS5_CR_ATTR_MORE;
}

static advfs5_cell_t *get_cell(struct v5_txn *t, struct inode *inode,
    const struct at *at)
{
	struct advfs5_cell_owner owner = advfs_v5_file_owner(inode);

	owner.place = at->place;
	return advfs_v5_txn_cell(t, at->addr, &owner);
}

static int read_cell(struct v5_txn *t, struct inode *inode,
    const struct at *at, advfs5_cell_t *c)
{
	struct advfs5_cell_owner owner = advfs_v5_file_owner(inode);

	owner.place = at->place;
	if (at->place > U16_MAX)
		return advfs_v5_txn_fail(t, -EUCLEAN);
	return advfs_v5_txn_read_cell(t, at->addr, &owner, c);
}

/* More or fewer blocks of a file */
static int count_blks(struct v5_txn *t, struct inode *inode, int64_t more)
{
	advfs5_file_t *f;

	if (!more)
		return 0;
	f = advfs_v5_txn_file(t, inode);
	if (!f)
		return -EIO;
	f->blks = ADVFS_W64(ADVFS_R64(f->blks) + more);
	return advfs_v5_txn_count(t, inode, 0, more);
}

/* ------------------------------------------------------------------ */
/* Remove                                                             */
/* ------------------------------------------------------------------ */

static int free_value(struct v5_txn *t, struct v5_values *v,
    const advfs5_extent_t *e, uint32_t n)
{
	uint32_t blk_size = V5_SB(advfs_v5_txn_sb(t))->blk_size, i;
	struct advfs5_extent x;

	for (i = 0; i < n; i++) {
		if (v->open) {
			/* Only a part of the checks was done where the list
			 * goes on */
			if (!advfs5_extent_get(&v->last, ADVFS_R64(e[i].off),
			    blk_size, &x) || !x.vd ||
			    x.off + x.len > VALUE_BLKS)
				return -EUCLEAN;
			if (advfs_v5_free(t, x.vd, x.blk, x.len, false))
				return -EIO;
			v->blks += x.len;
		}
		v->open = e[i].at;
		v->last = e[i];
	}
	return 0;
}

/* The blocks of the value, as far as they are in this record */
static int free_rec(struct v5_txn *t, struct v5_values *v,
    const advfs5_cellrec_t *r)
{
	const advfs5_attr_t *a = (const void *)(r + 1);
	uint32_t head;

	if (rec_type(r) == ADVFS5_CR_ATTR) {
		v->open = false;
		if (!(ADVFS_R16(a->flags) & ADVFS5_ATTR_BLKS))
			return 0;
		head = sizeof(*a) + ALIGN(a->name_len, 8);
	} else if (rec_type(r) == ADVFS5_CR_ATTR_MORE && v->open) {
		head = sizeof(advfs5_part_t);
	} else {
		return 0;
	}
	return free_value(t, v, (const void *)(r + 1) + head,
	    (rec_len(r) - head) / sizeof(advfs5_extent_t));
}

int advfs_v5_free_values(struct v5_txn *t, struct v5_values *v,
    const advfs5_cell_t *c)
{
	const advfs5_cellrec_t *r = NULL;
	int err = 0;

	while (!err && (r = advfs5_cellrec_next(c, r)))
		err = free_rec(t, v, r);
	return err;
}

static const advfs5_cellrec_t *find_rec(const advfs5_cell_t *c,
    const struct v5_attr *attr)
{
	const advfs5_cellrec_t *r = NULL;

	while ((r = advfs5_cellrec_next(c, r))) {
		const advfs5_attr_t *a = (const void *)(r + 1);

		if (rec_type(r) == ADVFS5_CR_ATTR &&
		    a->space == attr->space && a->name_len == attr->name_len &&
		    !memcmp(a + 1, attr->name, attr->name_len))
			break;
	}
	return r;
}

/* Remove the attribute with this name. 1 if there was one, or an error. */
static int remove_attr(struct v5_txn *t, struct inode *inode,
    const struct v5_attr *attr, uint64_t *blks)
{
	struct at at = { .addr = V5_I(inode)->cell };
	const advfs5_cellrec_t *r = NULL;
	struct v5_values v = {};
	const advfs5_attr_t *a;
	uint32_t left = 0;
	advfs5_cell_t *c;
	int err;

	c = kmalloc(sizeof(*c), GFP_NOFS);
	if (!c)
		return -ENOMEM;
	for (; at.addr; at.addr = ADVFS_R64(c->next), at.place++) {
		if (read_cell(t, inode, &at, c)) {
			kfree(c);
			return -EIO;
		}
		if (find_rec(c, attr))
			break;
		cond_resched();
	}
	kfree(c);
	if (!at.addr)
		return 0;
	c = get_cell(t, inode, &at);
	if (!c)
		return -EIO;
	r = find_rec(c, attr);
	a = (const void *)(r + 1);
	if (!(ADVFS_R16(a->flags) & ADVFS5_ATTR_BLKS))
		left = ADVFS_R32(a->value_len) - (rec_len(r) -
		    (uint32_t)sizeof(*a) - ALIGN(a->name_len, 8));
	for (;;) {
		err = free_rec(t, &v, r);
		if (err)
			return err;
		at.addr = ADVFS_R64(c->next);
		at.place++;
		advfs5_cellrec_remove(c, r);
		if (!left && !v.open)
			break;
		/* mkfs and this module need only a few cells for a value */
		if (!at.addr || advfs_v5_txn_half_full(t))
			return -EUCLEAN;
		c = get_cell(t, inode, &at);
		if (!c)
			return -EIO;
		r = advfs5_cellrec_next(c, NULL);
		if (rec_type(r) != ADVFS5_CR_ATTR_MORE)
			return -EUCLEAN;
		if (left)
			left -= min(left, rec_len(r) -
			    (uint32_t)sizeof(advfs5_part_t));
	}
	*blks += v.blks;
	return 1;
}

/* The last cells of a chain */
struct last {
	uint64_t	addr[LAST_CELLS];
	uint32_t	more;		/* a bit for each that goes on with an
					 * attribute */
	advfs5_cell_t	c;
};

static int cut_cells(struct v5_txn *t, struct inode *inode, struct last *l,
    uint32_t keep, uint32_t count, bool *more)
{
	uint32_t first = count > LAST_CELLS ? count - LAST_CELLS : 0;
	struct v5_values v = {};
	uint32_t end = count, start, i;
	advfs5_cell_t *c;
	struct at at;
	int err;

	/* A value and all cells with it go in the same transaction */
	while (end > keep && !advfs_v5_txn_half_full(t)) {
		for (start = end - 1; start > first &&
		    l->more & 1U << start % LAST_CELLS; start--)
			;
		/* The cell before it is needed too */
		if (start <= first && first) {
			if (end == count)
				return -EUCLEAN;
			break;
		}
		/* What begins in a cell that stays. The caller needs a
		 * transaction of its own for it. */
		if (start < keep) {
			*more = end < count;
			goto out;
		}
		for (i = start; i < end; i++) {
			struct advfs5_cell_owner owner =
			    advfs_v5_file_owner(inode);

			at.addr = l->addr[i % LAST_CELLS];
			at.place = owner.place = i;
			c = get_cell(t, inode, &at);
			if (!c)
				return -EIO;
			err = advfs_v5_free_values(t, &v, c);
			if (err)
				return err;
			if (advfs_v5_free_cell(t, at.addr, &owner))
				return -EIO;
		}
		at.addr = l->addr[(start - 1) % LAST_CELLS];
		at.place = start - 1;
		c = get_cell(t, inode, &at);
		if (!c)
			return -EIO;
		c->next = 0;
		end = start;
	}
	*more = end > keep;
out:
	return count_blks(t, inode, -(int64_t)v.blks);
}

int advfs_v5_cut_cells(struct v5_txn *t, struct inode *inode, bool only_empty,
    bool *more)
{
	struct at at = { .addr = V5_I(inode)->cell };
	uint32_t keep = 1;
	struct last *l;
	int err = 0;

	*more = false;
	l = kzalloc(sizeof(*l), GFP_NOFS);
	if (!l)
		return -ENOMEM;
	for (; at.addr; at.addr = ADVFS_R64(l->c.next), at.place++) {
		const uint32_t bit = 1U << at.place % LAST_CELLS;

		if (read_cell(t, inode, &at, &l->c)) {
			err = -EIO;
			break;
		}
		l->addr[at.place % LAST_CELLS] = at.addr;
		l->more &= ~bit;
		if (goes_on(&l->c))
			l->more |= bit;
		if (only_empty && l->c.used)
			keep = at.place + 1;
		cond_resched();
	}
	if (!err && at.place > keep)
		err = cut_cells(t, inode, l, keep, at.place, more);
	kfree(l);
	return err;
}

/* ------------------------------------------------------------------ */
/* Add                                                                */
/* ------------------------------------------------------------------ */

/* Nothing refers to these blocks before the transaction is in the log, which
 * makes the volumes write what they have first */
static int write_value(struct super_block *sb, uint32_t vd, uint64_t blk,
    const uint8_t *data, uint32_t len)
{
	struct v5_sb *vs = V5_SB(sb);
	struct buffer_head *bhs[VALUE_BLKS], *bh;
	uint32_t n, nr = 0;
	int err = 0;

	for (; len; blk++, data += n, len -= n) {
		bh = __getblk(vs->vol[vd]->bdev, blk, vs->blk_size);
		if (!bh) {
			err = -ENOMEM;
			break;
		}
		n = min(len, vs->blk_size);
		lock_buffer(bh);
		memcpy(bh->b_data, data, n);
		memset(bh->b_data + n, 0, vs->blk_size - n);
		set_buffer_uptodate(bh);
		unlock_buffer(bh);
		mark_buffer_dirty(bh);
		write_dirty_buffer(bh, REQ_SYNC);
		bhs[nr++] = bh;
	}
	while (nr) {
		bh = bhs[--nr];
		wait_on_buffer(bh);
		if (buffer_write_io_error(bh) || !buffer_uptodate(bh))
			err = -EIO;
		brelse(bh);
	}
	return err;
}

/* Write a value into new blocks, and make the list of them. The number of its
 * entries, or an error. */
static int put_blks(struct v5_txn *t, const struct v5_attr *attr,
    advfs5_extent_t *list, uint32_t *blks)
{
	struct super_block *sb = advfs_v5_txn_sb(t);
	const uint32_t size = V5_SB(sb)->blk_size;
	uint32_t off = 0, n = 0, vd = 0, len;
	uint64_t blk;
	int err;

	*blks = DIV_ROUND_UP(attr->size, size);
	while (off < *blks) {
		if (n == PIECES_MAX)
			return -ENOSPC;
		len = advfs_v5_alloc(t, &vd, 0, *blks - off, &blk);
		if (!len)
			return -EIO;
		list[n].off = ADVFS_W64(off);
		list[n++].at = ADVFS_W64(advfs5_addr(vd, blk));
		err = write_value(sb, vd, blk, attr->value + off * size,
		    min(len * size, attr->size - off * size));
		if (err)
			return err;
		off += len;
	}
	list[n].off = ADVFS_W64(off);
	list[n++].at = 0;
	return n;
}

/* ------------------------------------------------------------------ */
/* Another place for the values                                       */
/* ------------------------------------------------------------------ */

/* An entry of a list of blocks, and where it is */
struct entry {
	struct at		at;
	uint32_t		off;	/* in the cell */
	advfs5_extent_t		e;
};

/* These blocks of a value go to another volume, in one piece as before, so that the
 * list stays as long as it is */
static int move_piece(struct v5_txn *t, struct inode *inode,
    const struct entry *en, const struct advfs5_extent *x)
{
	struct super_block *sb = advfs_v5_txn_sb(t);
	const uint32_t size = V5_SB(sb)->blk_size;
	struct buffer_head *bh;
	advfs5_cell_t *c;
	uint32_t vd, i;
	uint64_t blk;
	int err;

	err = advfs_v5_alloc_whole(t, &vd, x->len, &blk);
	if (err)
		return err;
	for (i = 0; i < x->len; i++) {
		bh = advfs_v5_bread_raw(sb, x->vd, x->blk + i);
		if (IS_ERR(bh))
			return PTR_ERR(bh);
		err = write_value(sb, vd, blk + i, bh->b_data, size);
		brelse(bh);
		if (err)
			return err;
	}
	c = get_cell(t, inode, &en->at);
	if (!c)
		return -EIO;
	((advfs5_extent_t *)((uint8_t *)c + en->off))->at =
	    ADVFS_W64(advfs5_addr(vd, blk));
	return advfs_v5_free(t, x->vd, x->blk, x->len, false);
}

/*
 * The values of attributes get another place, as far as they are on volume vd. more is
 * set if another transaction has to go on. The caller has attr_sem.
 */
int advfs_v5_move_values(struct v5_txn *t, struct inode *inode, uint32_t vd,
    bool *more)
{
	const uint32_t size = V5_SB(advfs_v5_txn_sb(t))->blk_size;
	struct at at = { .addr = V5_I(inode)->cell };
	const advfs5_cellrec_t *r;
	struct entry last = {};
	advfs5_cell_t *c;
	bool open = false;
	int err = 0;

	*more = false;
	c = kmalloc(sizeof(*c), GFP_NOFS);
	if (!c)
		return -ENOMEM;
	for (; at.addr && !err; at.addr = ADVFS_R64(c->next), at.place++) {
		if (read_cell(t, inode, &at, c)) {
			err = -EIO;
			break;
		}
		for (r = NULL; !err && (r = advfs5_cellrec_next(c, r));) {
			const advfs5_attr_t *a = (const void *)(r + 1);
			const advfs5_extent_t *e;
			uint32_t head, i, n;

			if (rec_type(r) == ADVFS5_CR_ATTR) {
				open = false;
				if (!(ADVFS_R16(a->flags) & ADVFS5_ATTR_BLKS))
					continue;
				head = sizeof(*a) + ALIGN(a->name_len, 8);
			} else if (rec_type(r) == ADVFS5_CR_ATTR_MORE && open) {
				head = sizeof(advfs5_part_t);
			} else {
				continue;
			}
			e = (const void *)(r + 1) + head;
			n = (rec_len(r) - head) / sizeof(*e);
			for (i = 0; i < n && !err; i++, e++) {
				struct advfs5_extent x = {};

				/* See free_value() */
				if (open && (!advfs5_extent_get(&last.e,
				    ADVFS_R64(e->off), size, &x) || !x.vd ||
				    x.off + x.len > VALUE_BLKS)) {
					err = -EUCLEAN;
				} else if (open && x.vd == vd) {
					*more = advfs_v5_txn_half_full(t);
					err = *more ? 1 : move_piece(t, inode,
					    &last, &x);
				}
				open = e->at;
				last = (struct entry){ .at = at, .e = *e,
					.off = (const uint8_t *)e -
					    (const uint8_t *)c };
			}
		}
		cond_resched();
	}
	kfree(c);
	return min(err, 0);
}

/* The room in a cell for an attribute */
static uint32_t room_in(const advfs5_cell_t *c, uint32_t place)
{
	uint32_t room = advfs5_cell_room(c), keep = KEEP_FIRST;
	const void *map;

	if (place)
		return room;
	map = advfs5_cellrec_find(c, ADVFS5_CR_EXTENTS);
	if (!map)
		map = advfs5_cellrec_find(c, ADVFS5_CR_ROOT);
	if (map)
		keep -= min(keep, ALIGN(ADVFS_R16(((const advfs5_cellrec_t *)
		    map - 1)->len), 8));
	return room - min(room, keep);
}

/*
 * Find the first cell with this much room. If there is none, fit->addr is 0, and
 * used is the cell in front of the first empty ones that are enough together, or
 * the last one that is not empty.
 */
static int find_room(struct v5_txn *t, struct inode *inode, uint32_t need,
    struct at *fit, struct at *used)
{
	struct at at = { .addr = V5_I(inode)->cell }, before = {}, run = {};
	advfs5_cell_t *c = kmalloc(sizeof(*c), GFP_NOFS);
	uint32_t room = 0, empty = 0;
	/* The rest goes on in cells with a little less room */
	const uint32_t cells = need <= CELL_ALL ? U32_MAX : 1 +
	    DIV_ROUND_UP(need - CELL_ALL, CELL_ALL -
	    (uint32_t)sizeof(advfs5_part_t));

	if (!c)
		return -ENOMEM;
	fit->addr = 0;
	for (;;) {
		/* Nothing can follow an attribute that goes on */
		if (at.addr && read_cell(t, inode, &at, c)) {
			kfree(c);
			return -EIO;
		}
		if (room >= need && !(at.addr && goes_on(c))) {
			*fit = before;
			break;
		}
		if (!at.addr)
			break;
		if (c->used) {
			*used = at;
			empty = 0;
		} else {
			if (!empty++)
				run = before;
			if (empty == cells) {
				*used = run;
				break;
			}
		}
		room = room_in(c, at.place);
		before = at;
		at.addr = ADVFS_R64(c->next);
		at.place++;
		cond_resched();
	}
	kfree(c);
	return 0;
}

/* The cell behind another one, which is empty or new */
static advfs5_cell_t *next_cell(struct v5_txn *t, struct inode *inode,
    struct at *at)
{
	struct advfs5_cell_owner owner = advfs_v5_file_owner(inode);
	advfs5_cell_t *c = get_cell(t, inode, at), *next;

	if (!c)
		return NULL;
	at->place++;
	if (c->next) {
		at->addr = ADVFS_R64(c->next);
		return get_cell(t, inode, at);
	}
	if (at->place >= CHAIN_MAX) {
		advfs_v5_txn_fail(t, -ENOSPC);
		return NULL;
	}
	owner.place = at->place;
	next = advfs_v5_new_cell(t, &owner, 0, &at->addr);
	if (next)
		c->next = ADVFS_W64(at->addr);
	return next;
}

/* The file must not have one with this name */
int advfs_v5_add_attr(struct v5_txn *t, struct inode *inode,
    const struct v5_attr *attr)
{
	const uint32_t blk_size = V5_SB(inode->i_sb)->blk_size;
	const uint32_t head = sizeof(advfs5_attr_t) + ALIGN(attr->name_len, 8);
	const bool in_blks = attr->size > min(ADVFS5_DATA_MAX, blk_size / 4);
	advfs5_extent_t list[PIECES_MAX + 1];
	const uint8_t *data = attr->value;
	uint32_t len = attr->size, blks = 0, off, n;
	struct at fit, used = {};
	advfs5_cell_t *c, *next;
	advfs5_attr_t *a;
	int ret;

	if (in_blks) {
		ret = put_blks(t, attr, list, &blks);
		if (ret < 0)
			return ret;
		data = (const uint8_t *)list;
		len = ret * sizeof(list[0]);
	}
	ret = find_room(t, inode, head + len, &fit, &used);
	if (ret)
		return ret;
	c = fit.addr ? get_cell(t, inode, &fit) : next_cell(t, inode, &used);
	if (!c)
		return -EIO;
	n = min(len, CELL_ALL - head);
	/* A cell whose last record goes on is only right with a next one, so that
	 * comes first */
	next = n < len ? next_cell(t, inode, &used) : NULL;
	if (n < len && !next)
		return -EIO;
	a = advfs5_cellrec_add(c, ADVFS5_CR_ATTR, head + n);
	if (WARN_ON_ONCE(!a))
		return -EIO;
	a->space = attr->space;
	a->name_len = attr->name_len;
	a->flags = ADVFS_W16(in_blks ? ADVFS5_ATTR_BLKS : 0);
	a->value_len = ADVFS_W32(attr->size);
	a->crc32c = ADVFS_W32(advfs5_crc32c(attr->value, attr->size));
	memcpy(a + 1, attr->name, attr->name_len);
	memcpy((uint8_t *)a + head, data, n);
	for (off = n; off < len; off += n) {
		advfs5_part_t *part;

		c = next;
		n = min(len - off, CELL_ALL - (uint32_t)sizeof(*part));
		next = off + n < len ? next_cell(t, inode, &used) : NULL;
		if (off + n < len && !next)
			return -EIO;
		part = advfs5_cellrec_add(c, ADVFS5_CR_ATTR_MORE,
		    sizeof(*part) + n);
		if (WARN_ON_ONCE(!part))
			return -EIO;
		part->off = ADVFS_W32(off);
		memcpy(part + 1, data + off, n);
	}
	return count_blks(t, inode, blks);
}

/* ------------------------------------------------------------------ */
/* Change                                                             */
/* ------------------------------------------------------------------ */

/* With the XATTR_ marks: the value is as long as the old one. So this works on a
 * full volume and at a limit, like any chmod. */
#define SET_SAME_SIZE	0x100

struct set {
	struct inode	*inode;
	struct v5_attr	attr;
	int		flags;
	umode_t		mode;		/* the new one */
	struct timespec64 now;
	struct v5_rec	rec;
};

static int set_txn(struct v5_txn *t, void *arg)
{
	struct set *a = arg;
	struct inode *inode = a->inode;
	uint64_t blks = 0;
	bool more;
	int ret, err;

	if (a->attr.value && !(a->flags & SET_SAME_SIZE)) {
		advfs_v5_txn_keep_reserve(t);
		advfs_v5_txn_use_limits(t);
	}
	if (!advfs_v5_rec_get(t, &a->rec, inode))
		return -EIO;
	ret = remove_attr(t, inode, &a->attr, &blks);
	if (ret < 0)
		return ret;
	if (ret && a->flags & XATTR_CREATE)
		return -EEXIST;
	if (!ret && a->flags & XATTR_REPLACE)
		return -ENODATA;
	err = count_blks(t, inode, -(int64_t)blks);
	if (!err && a->attr.value)
		err = advfs_v5_add_attr(t, inode, &a->attr);
	/* What does not fit in this transaction can stay */
	if (!err && ret)
		err = advfs_v5_cut_cells(t, inode, true, &more);
	if (err)
		return err;
	/* The record can have moved */
	a->rec.f = advfs_v5_txn_file(t, inode);
	if (!a->rec.f)
		return -EIO;
	advfs_v5_rec_time(&a->rec, a->now, false);
	a->rec.f->mode = ADVFS_W16(a->mode);
	a->rec.after = *a->rec.f;
	return 0;
}

static void set_done(void *arg)
{
	struct set *a = arg;

	advfs_v5_rec_done(&a->rec);
	a->inode->i_mode = a->mode;
}

/* The caller has the lock of the inode */
static int set_attr(struct inode *inode, uint8_t space, const char *name,
    const void *value, size_t size, int flags, umode_t mode)
{
	struct v5_inode *vi = V5_I(inode);
	size_t len = strlen(name);
	struct set *a;
	int err;

	if (advfs_v5_read_only(inode))
		return -EROFS;
	if (len > U8_MAX || size > ADVFS5_ATTR_MAX_VALUE)
		return -ERANGE;
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	a->inode = inode;
	a->attr.space = space;
	a->attr.name = name;
	a->attr.name_len = len;
	a->attr.value = value;
	a->attr.size = size;
	a->flags = flags;
	a->mode = mode;
	a->now = current_time(inode);
	down_write(&vi->attr_sem);
	err = advfs_v5_run_flush(inode->i_sb, set_txn, set_done, a);
	up_write(&vi->attr_sem);
	kfree(a);
	if (!err && (IS_SYNC(inode) || (S_ISDIR(mode) && IS_DIRSYNC(inode))))
		err = advfs_log5_force(&V5_SB(inode->i_sb)->log);
	return err;
}

int advfs_v5_xattr_set(const struct xattr_handler *handler,
    advfs_idmap_t *idmap, struct dentry *dentry, struct inode *inode,
    const char *name, const void *value, size_t size, int flags)
{
	return set_attr(inode, handler->flags, name, value, size, flags,
	    inode->i_mode);
}

static uint8_t acl_space(int type)
{
	return type == ACL_TYPE_ACCESS ? ADVFS5_ATTR_ACL :
	    ADVFS5_ATTR_ACL_DEFAULT;
}

int advfs_v5_set_acl(advfs_idmap_t *idmap, struct dentry *dentry,
    struct posix_acl *acl, int type)
{
	struct inode *inode = d_inode(dentry);
	umode_t mode = inode->i_mode;
	void *value = NULL;
	size_t size = 0;
	int err;

	if (type == ACL_TYPE_ACCESS && acl) {
		err = posix_acl_update_mode(idmap, inode, &mode, &acl);
		if (err)
			return err;
	} else if (type == ACL_TYPE_DEFAULT && !S_ISDIR(mode)) {
		return acl ? -EACCES : 0;
	}
	if (acl) {
		value = posix_acl_to_xattr(&init_user_ns, acl, &size,
		    GFP_KERNEL);
		if (!value)
			return -ENOMEM;
	}
	err = set_attr(inode, acl_space(type), "", value, size, 0, mode);
	kfree(value);
	/* After an error of the journal it can have changed */
	if (err)
		forget_cached_acl(inode, type);
	else
		set_cached_acl(inode, type, acl);
	return err;
}

/* A file with an access list gets another mode. The list has a part of it, so both
 * change in one transaction. */
int advfs_v5_acl_chmod(struct inode *inode, umode_t mode)
{
	struct posix_acl *acl;
	size_t size;
	void *value;
	int err;

	if (!IS_POSIXACL(inode) || S_ISLNK(inode->i_mode))
		return 0;
	acl = get_inode_acl(inode, ACL_TYPE_ACCESS);
	if (IS_ERR_OR_NULL(acl))
		return PTR_ERR_OR_ZERO(acl);
	err = __posix_acl_chmod(&acl, GFP_KERNEL, mode);
	if (err)
		return err;	/* acl is gone */
	value = posix_acl_to_xattr(&init_user_ns, acl, &size, GFP_KERNEL);
	err = value ? set_attr(inode, ADVFS5_ATTR_ACL, "", value, size,
	    SET_SAME_SIZE, mode) : -ENOMEM;
	kfree(value);
	if (err)
		forget_cached_acl(inode, ACL_TYPE_ACCESS);
	else
		set_cached_acl(inode, ACL_TYPE_ACCESS, acl);
	posix_acl_release(acl);
	return err;
}

/* ------------------------------------------------------------------ */
/* New files                                                          */
/* ------------------------------------------------------------------ */

static int list_add_attr(struct v5_attr **list, uint8_t space,
    const char *name, const void *value, size_t size)
{
	size_t len = strlen(name);
	struct v5_attr *a;

	if (len > U8_MAX || size > ADVFS5_ATTR_MAX_VALUE)
		return -ERANGE;
	a = kvmalloc(struct_size(a, data, len + size), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	memcpy(a->data, name, len);
	memcpy(a->data + len, value, size);
	a->name = (const char *)a->data;
	a->value = a->data + len;
	a->name_len = len;
	a->size = size;
	a->space = space;
	a->next = *list;
	*list = a;
	return 0;
}

int advfs_v5_new_acl(struct v5_attr **list, struct posix_acl *acl, int type)
{
	size_t size;
	void *value = posix_acl_to_xattr(&init_user_ns, acl, &size,
	    GFP_KERNEL);
	int err;

	if (!value)
		return -ENOMEM;
	err = list_add_attr(list, acl_space(type), "", value, size);
	kfree(value);
	return err;
}

struct labels {
	struct v5_attr	**list;
	bool		evm;
};

static int add_labels(struct inode *inode, const struct xattr *x, void *arg)
{
	struct labels *l = arg;
	int err = 0;

	/* The checksum of EVM has the number of the file in it, which is not
	 * known yet */
	for (; x->name && !err; x++)
		if (!strcmp(x->name, XATTR_EVM_SUFFIX))
			l->evm = true;
		else
			err = list_add_attr(l->list, ADVFS5_ATTR_SECURITY,
			    x->name, x->value, x->value_len);
	return err;
}

int advfs_v5_new_security(struct v5_attr **list, struct inode *inode,
    struct inode *dir, const struct qstr *name, bool *evm)
{
	struct labels l = { .list = list };
	int err = security_inode_init_security(inode, dir, name, add_labels,
	    &l);

	*evm = l.evm;
	return err;
}

static int add_evm(struct inode *inode, const struct xattr *x, void *arg)
{
	int err = 0;

	for (; x->name && !err; x++)
		if (!strcmp(x->name, XATTR_EVM_SUFFIX))
			err = set_attr(inode, ADVFS5_ATTR_SECURITY, x->name,
			    x->value, x->value_len, 0, inode->i_mode);
	return err;
}

int advfs_v5_new_evm(struct inode *inode, struct inode *dir,
    const struct qstr *name)
{
	return security_inode_init_security(inode, dir, name, add_evm, NULL);
}

void advfs_v5_free_attrs(struct v5_attr *list)
{
	while (list) {
		struct v5_attr *a = list;

		list = a->next;
		kvfree(a);
	}
}
