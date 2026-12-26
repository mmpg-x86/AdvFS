// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_txn.c -- transactions of version 5, and what they allocate
 *
 * A transaction changes copies of blocks, so nothing has to be undone after an
 * error: the copies are thrown away. At its end they go to the log, which puts them
 * into the buffers.
 *
 * What a transaction needs in memory is in a slot. Who finds none waits, before it
 * has any lock of transactions. Then txn_sem is taken: for reading by transactions
 * that can run side by side, and for writing by one that has to be alone. A thread
 * never starts a transaction while it has another one, or it would wait for itself.
 *
 * Side by side, a transaction owns the parts of blocks that it changes, see txn_own().
 * What nearly all of them change is nobody's: space, quotas and counts are booked at
 * the end, one transaction after the other with commit_lock. If one fails for any
 * reason, it is made again alone, so nobody gets an error because of a neighbour.
 *
 * Readers take no lock of the transaction. They hold the lock of a map while
 * they look something up in it, and the lock of the buffer while they copy a cell
 * or an entry of a file directory. What is in folders has the lock of the inode.
 *
 * The function that makes the changes can run more than once: if there is no free
 * cell or number, the transaction ends without a change, the file with them grows
 * in a transaction of its own, and the function runs again. The same is done if
 * free blocks have to be waited for.
 */

#include <linux/buffer_head.h>
#include <linux/delay.h>
#include <linux/sched/mm.h>
#include <linux/semaphore.h>
#include <linux/ww_mutex.h>

#include "advfs_v5.h"
#include "advfs5_space.h"

/* Different blocks in a transaction. One is kept for the copy of the block with
 * the fixed cells. */
#define TXN_BLKS	64U
#define TXN_FREES	64U
#define TXN_TAKES	64U
#define TXN_WISHES	32U	/* 5 files with 3 quotas, and one more owner */
#define TXN_MAPS	8U
#define TXN_PARTS	128U
#define TXN_SEEN	TXN_BLKS	/* so not all of them can be shared */

/* Locks for parts of blocks, see txn_own() */
#define OWN_BITS	12

/* A transaction corrects so many bits for blocks that it has not changed */
#define MAX_WRONG	8U

/* A slot keeps so many copies of blocks */
#define KEEP_BLKS	8U

/* Side by side only while so many blocks are free for each slot, without the
 * reserve */
#define BESIDE_ROOM	64U

/* After so many deadlocks a transaction runs alone */
#define MAX_TRIES	4

/* Transactions at a time. Large blocks need more memory for each. */
#define TXN_SLOTS	32U
#define TXN_SLOTS_64K	16U

/* Areas to look at for a run that is long enough, before a shorter one is
 * taken */
#define FIND_AREAS	256U
#define FIND_NEAR	16U	/* here if there is a run that is long enough */
#define FIND_LOOK	256U

/* The most blocks that the cell file or a file directory gets at once */
#define GROW_BLKS	16U

/* A map that this transaction changes */
struct txn_map {
	struct v5_txn		*t;
	struct v5_map		*map;		/* of the readers */
	uint64_t		cell;		/* with its record */
	struct advfs5_cell_owner owner;
	struct advfs5_map	m;
	int64_t			tree_blks;	/* more than before */
	bool			done;		/* its record is written */
	bool			here;		/* of an index, see v5_map */
	uint8_t			state;
	struct advfs5_map_io	io;
	struct buffer_head	*looked;	/* of the last map_look() */
	advfs5_extent_t		*list;		/* for the readers */
};

/* A block of a file that the transaction has looked at, so that it need not look for it
 * again. Nearly all transactions change the same ones of the bitmap and others that are
 * for all files. These are shared: a transaction only reads them while it runs, and if
 * its end has to change one, it gets a copy then. */
struct txn_seen {
	const struct v5_map	*map;
	uint64_t		pos;
	struct buffer_head	*bh;
	uint32_t		vd;
	bool			shared;
};

/* Blocks that a transaction has allocated */
struct txn_take {
	uint64_t		blk;
	uint32_t		vd, count;
	bool			tree;
};

/* A block of cells or numbers in which one was taken or given back. At the end the
 * map of the blocks that are full gets right. */
struct txn_room {
	struct v5_map		*map;
	struct advfs5_blk_owner	owner;
};

struct v5_txn {
	struct super_block	*sb;
	uint32_t		slot;		/* its number */
	bool			parts_only;	/* others can have transactions too,
						 * so of blocks that have parts of
						 * them only its own parts count */
	bool			owns;		/* has parts_only at its beginning */
	bool			beside;		/* others have transactions too */
	bool			ending;		/* what is shared is changed now */
	struct ww_acquire_ctx	ctx;
	uint32_t		nr_held;
	struct ww_mutex		*held[TXN_PARTS + 1];	/* and wait */
	struct ww_mutex		*wait;		/* get this one first next time */
	/* Cells, and entries of file directories and of the list of unfinished work */
	uint32_t		nr_part;
	uint32_t		nr_checked;	/* of these */
	struct advfs_log5_part	part[TXN_PARTS];
	uint32_t		nr_room;
	struct txn_room		room[TXN_BLKS];
	unsigned int		nofs;
	int			err;		/* the first one */
	uint32_t		nr;
	struct advfs_log5_change c[TXN_BLKS];
	uint8_t			**data;		/* of c, and spare ones. The last one
						 * is for something else. */
	uint8_t			*own[TXN_BLKS + 1];	/* data, if it is not alone */
	uint32_t		nr_shared;	/* They have a place in c at the
						 * end, so they count now */
	uint32_t		nr_seen;
	uint32_t		next_seen;	/* takes the place of this one */
	struct txn_seen		seen[TXN_SEEN];
	uint32_t		nr_take;
	struct txn_take		take[TXN_TAKES];
	uint32_t		nr_wish;
	struct v5_wish		wish[TXN_WISHES];
	struct v5_set		*set;		/* gets these files and blocks */
	int64_t			set_files, set_blks;
	uint32_t		nr_free;
	struct advfs_log5_free	f[TXN_FREES];
	uint32_t		nr_map;
	struct txn_map		map[TXN_MAPS];
	int64_t			free;		/* more free blocks at the end. Those
						 * that it takes are not in the counts
						 * from the start. */
	int64_t			vol_free[ADVFS5_MAX_VD + 1];
	bool			keep;		/* the reserve */
	bool			again;		/* after -EUCLEAN */
	struct inode		*indexed;	/* this folder can do without
						 * its index */
	struct inode		*new_index;	/* this folder gets one */
	bool			limits;		/* of quotas matter */

	/* The size of a file in memory, and what it is after the end */
	uint64_t		*size, new_size;

	/* What has to grow before this can work */
	uint32_t		grow_cells;	/* of this volume, 0: no */
	struct v5_set		*grow_dir;
	struct v5_quota		*grow_quota;
	uint64_t		quota_pos;
};

struct v5_slots {
	struct semaphore	unused;		/* how many of them */
	unsigned long		used[BITS_TO_LONGS(TXN_SLOTS)];
	uint32_t		nr;
	/* For the one that is alone. They are always there, so it needs no memory
	 * where an error would lose data. */
	uint8_t			*data[TXN_BLKS + 1];
	struct ww_mutex		*own;		/* 1 << OWN_BITS of them */
	struct v5_txn		txn[] __counted_by(nr);
};

static DEFINE_WW_CLASS(v5_own_class);

static unsigned int txn_test;
module_param(txn_test, uint, 0644);
MODULE_PARM_DESC(txn_test, "Version 5, for tests: all transactions change only what they own (1), and often start again (2), or all run alone (3), or they wait where others can change what looks free (4)");

/* Blocks of an area that were freed, but are still needed by the log */
struct v5_busy {
	uint32_t		nr;
	unsigned long		bits[];
};

int advfs_v5_txn_fail(struct v5_txn *t, int err)
{
	if (!t->err)
		t->err = err;
	return t->err;
}

int advfs_v5_txn_err(const struct v5_txn *t)
{
	return t->err;
}

static int txn_corrupt(struct v5_txn *t, const char *what, uint32_t vd,
    uint64_t blk)
{
	advfs_corrupt(t->sb, "volume %u, block %llu: %s\n", vd, blk, what);
	return advfs_v5_txn_fail(t, -EUCLEAN);
}

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

static int txn_find(const struct v5_txn *t, uint32_t vd, uint64_t blk)
{
	uint32_t i;

	for (i = 0; i < t->nr; i++)
		if (t->c[i].vd == vd && t->c[i].bh->b_blocknr == blk)
			return i;
	return -1;
}

/* Takes over the reference. NULL without memory. */
static void *txn_add(struct v5_txn *t, struct buffer_head *bh, uint32_t vd,
    bool fresh)
{
	struct advfs_log5_change *c = &t->c[t->nr];

	/* Then it runs alone, for which there always is memory */
	if (!t->data[t->nr])
		t->data[t->nr] = kvmalloc(V5_SB(t->sb)->blk_size, GFP_NOFS |
		    __GFP_NORETRY | __GFP_NOWARN);
	if (!t->data[t->nr]) {
		brelse(bh);
		advfs_v5_txn_fail(t, -ENOMEM);
		return NULL;
	}
	c->bh = bh;
	c->vd = vd;
	c->fresh = fresh;
	c->part = NULL;
	return t->data[t->nr++];
}

/* Which block of the transaction has p in its copy? t->nr if none has. */
static uint32_t txn_index(const struct v5_txn *t, const void *p)
{
	const uint32_t size = V5_SB(t->sb)->blk_size;
	uint32_t i;

	for (i = 0; i < t->nr; i++)
		if ((const uint8_t *)p >= t->data[i] &&
		    (const uint8_t *)p < t->data[i] + size)
			break;
	return i;
}

static bool has_part_of(const struct v5_txn *t, uint32_t i)
{
	uint32_t k;

	for (k = 0; k < t->nr_part; k++)
		if (t->part[k].bh == t->c[i].bh)
			return true;
	return false;
}

static void txn_drop(struct v5_txn *t, uint32_t i)
{
	brelse(t->c[i].bh);
	t->nr--;
	t->c[i] = t->c[t->nr];
	swap(t->data[i], t->data[t->nr]);
}

/* For a block that is only wanted if something in it is free: its copy goes away again
 * if it came after the mark, and nothing in it was changed */
uint32_t advfs_v5_txn_mark(const struct v5_txn *t)
{
	return t->nr;
}

void advfs_v5_txn_unused(struct v5_txn *t, uint32_t mark)
{
	if (t->nr > mark && !has_part_of(t, mark))
		txn_drop(t, mark);
}

static bool txn_full(struct v5_txn *t)
{
	if (t->nr + (t->ending ? 0 : t->nr_shared) < TXN_BLKS - 1)
		return false;
	/* The count can have blocks that others were faster to use. One that is alone
	 * has only its own. */
	if (t->owns) {
		advfs_v5_txn_fail(t, -EAGAIN);
		return true;
	}
	if (t->indexed) {
		/* Splits up to the root on a volume whose last free blocks are far
		 * from each other. Without the index there is room for all else. */
		advfs_v5_index_wrong(t->indexed,
		    "a change of the index needs too many blocks");
		advfs_v5_txn_again(t);
		advfs_v5_txn_fail(t, -EUCLEAN);
		return true;
	}
	/* The callers divide their work, so this is a bug, but a harmless one */
	WARN_ONCE(1, "a transaction needs more than %u blocks", TXN_BLKS);
	advfs_v5_txn_fail(t, -EIO);
	return true;
}

/* There is nothing to change after all, so nothing gets into the log */
int advfs_v5_txn_nothing(struct v5_txn *t)
{
	WARN_ON_ONCE(t->nr_map || t->nr_take || t->nr_free || t->set);
	t->nr_part = 0;
	while (t->nr)
		txn_drop(t, t->nr - 1);
	return t->err;
}

/* Block i of the transaction, which must be what the caller looks for */
static void *txn_found(struct v5_txn *t, int i, uint64_t addr,
    const struct advfs5_blk_owner *owner)
{
	if (advfs5_blk_fits(t->data[i], owner) == ADVFS5_BLK_OK)
		return t->data[i];
	txn_corrupt(t, "it is used twice", advfs5_addr_vd(addr),
	    advfs5_addr_blk(addr));
	return NULL;
}

static bool is_first_cell(const void *p, const struct advfs5_blk_owner *owner)
{
	const advfs5_cell_t *c = p;

	return c->kind != ADVFS5_CELL_FREE && !c->place &&
	    ADVFS_R64(c->file) == owner->file &&
	    ADVFS_R64(c->fileset) == owner->fileset &&
	    ADVFS_R32(c->reuse) == owner->reuse;
}

/* Whoever looks at blocks of a file or changes them has its first cell. So nobody
 * else works with them. Only tests and debug kernels look whether that is so. */
static void check_cover(const struct v5_txn *t,
    const struct advfs5_blk_owner *owner)
{
	uint32_t i, k;

	/* Files of quotas are changed at the end, or by one that is alone */
	if (!t->parts_only || t->err || !owner->fileset ||
	    owner->magic == ADVFS5_BLK_QUOTA ||
	    (!IS_ENABLED(CONFIG_PROVE_LOCKING) && !READ_ONCE(txn_test)))
		return;
	for (i = 0; i < t->nr_part; i++) {
		const struct advfs_log5_part *p = &t->part[i];

		if (p->len != sizeof(advfs5_cell_t))
			continue;
		/* The cell of a file that is deleted can be free already in the copy,
		 * and that of a new one is only there */
		if (is_first_cell(p->bh->b_data + p->off, owner))
			return;
		for (k = 0; k < t->nr; k++)
			if (t->c[k].bh == p->bh &&
			    is_first_cell(t->data[k] + p->off, owner))
				return;
	}
	WARN_ONCE(1, "a transaction does not own file %llu, whose blocks it uses",
	    owner->file);
}

/* advfs_v5_lookup() for what the map of a file was before this transaction */
int advfs_v5_txn_lookup(struct v5_txn *t, struct v5_map *map, uint64_t blk,
    struct advfs5_extent *x)
{
	check_cover(t, &map->owner);
	return advfs_v5_lookup(t->sb, map, blk, x);
}

/* Blocks of these kinds have parts of many files */
static bool has_parts(const void *blk)
{
	switch (ADVFS_R32(((const advfs5_blk_t *)blk)->magic)) {
	case ADVFS5_BLK_CELLS:
	case ADVFS5_BLK_FILES:
	case ADVFS5_BLK_WORK:
		return true;
	default:
		return false;
	}
}

/* Another block of the transaction. NULL after an error. */
static void *txn_copy(struct v5_txn *t, struct buffer_head *bh, uint32_t vd)
{
	advfs5_blk_t *data = txn_add(t, bh, vd, false);

	if (!data)
		return NULL;
	if (t->ending && t->owns && has_parts(bh->b_data)) {
		/* It gets the parts that it needs, see txn_own() */
		t->c[t->nr - 1].part = t->part;
		data_race(memcpy(data, bh->b_data, sizeof(*data)));
		return data;
	}
	/* Only the end of a transaction changes the buffer. If that can be another one
	 * now, it does not change what this one owns. What the log does to the header
	 * does not matter. */
	data_race(memcpy(data, bh->b_data, V5_SB(t->sb)->blk_size));
	return data;
}

/* The copy of a block with a header, to change it. NULL after an error, which
 * the transaction keeps. */
static void *txn_get(struct v5_txn *t, uint64_t addr,
    const struct advfs5_blk_owner *owner)
{
	struct buffer_head *bh;
	int i;

	if (t->err)
		return NULL;
	check_cover(t, owner);
	i = txn_find(t, advfs5_addr_vd(addr), advfs5_addr_blk(addr));
	if (i >= 0)
		return txn_found(t, i, addr, owner);
	if (txn_full(t))
		return NULL;
	bh = advfs_v5_bread(t->sb, addr, owner);
	if (IS_ERR(bh)) {
		advfs_v5_txn_fail(t, PTR_ERR(bh));
		return NULL;
	}
	return txn_copy(t, bh, advfs5_addr_vd(addr));
}

/* The buffer with a block of a file whose map does not change in this transaction, with
 * a reference. NULL after an error. */
static struct buffer_head *txn_see(struct v5_txn *t, struct v5_map *map,
    const struct advfs5_blk_owner *owner, bool share, uint32_t *vd)
{
	struct txn_seen *s = t->seen, *old;
	struct advfs5_extent x;
	struct buffer_head *bh;
	uint32_t i;
	int err;

	if (t->err)
		return NULL;
	check_cover(t, owner);
	for (i = 0; i < t->nr_seen; i++)
		if (s[i].pos == owner->pos && s[i].map == map)
			break;
	if (share && (i == t->nr_seen || !s[i].shared)) {
		if (txn_full(t))
			return NULL;
		t->nr_shared++;
	}
	if (i < t->nr_seen) {
		s[i].shared |= share;
		*vd = s[i].vd;
		get_bh(s[i].bh);
		return s[i].bh;
	}
	err = advfs_v5_lookup(t->sb, map, owner->pos, &x);
	if (!err && (!x.vd || x.unwritten)) {
		advfs_corrupt(t->sb, "file %llu of fileset %llu: block %llu is missing\n",
		    owner->file, owner->fileset, owner->pos);
		err = -EUCLEAN;
	}
	if (err) {
		advfs_v5_txn_fail(t, err);
		return NULL;
	}
	bh = advfs_v5_bread(t->sb, advfs5_addr(x.vd, x.blk + owner->pos -
	    x.off), owner);
	if (IS_ERR(bh)) {
		advfs_v5_txn_fail(t, PTR_ERR(bh));
		return NULL;
	}
	*vd = x.vd;
	if (t->nr_seen < TXN_SEEN) {
		old = &s[t->nr_seen++];
	} else {
		do {
			old = &s[t->next_seen++ % TXN_SEEN];
		} while (old->shared);
		brelse(old->bh);
	}
	get_bh(bh);
	*old = (struct txn_seen){ .map = map, .pos = owner->pos, .bh = bh,
		.vd = x.vd, .shared = share };
	return bh;
}

/* The same, to look at it. *bh gets the buffer, or NULL. */
const void *advfs_v5_txn_peek(struct v5_txn *t, struct v5_map *map,
    const struct advfs5_blk_owner *owner, struct buffer_head **bh)
{
	uint64_t blk;
	uint32_t vd;
	int i;

	*bh = txn_see(t, map, owner, false, &vd);
	if (!*bh)
		return NULL;
	i = txn_find(t, vd, (*bh)->b_blocknr);
	if (i < 0)
		return (*bh)->b_data;
	blk = (*bh)->b_blocknr;
	brelse(*bh);
	*bh = NULL;
	return txn_found(t, i, advfs5_addr(vd, blk), owner);
}

/* The copy of a block of a file whose map does not change in this transaction */
void *advfs_v5_txn_map_get(struct v5_txn *t, struct v5_map *map,
    const struct advfs5_blk_owner *owner)
{
	struct buffer_head *bh;
	uint64_t blk;
	uint32_t vd;
	int i;

	bh = txn_see(t, map, owner, false, &vd);
	if (!bh)
		return NULL;
	blk = bh->b_blocknr;
	i = txn_find(t, vd, blk);
	if (i >= 0 || txn_full(t)) {
		brelse(bh);
		return i < 0 ? NULL : txn_found(t, i, advfs5_addr(vd, blk),
		    owner);
	}
	return txn_copy(t, bh, vd);
}

/* The end of the transaction can change this block */
void advfs_v5_txn_share(struct v5_txn *t, struct v5_map *map,
    const struct advfs5_blk_owner *owner)
{
	uint32_t vd;

	brelse(txn_see(t, map, owner, true, &vd));
}

static void *after_hdr(void *blk)
{
	return blk ? blk + sizeof(advfs5_blk_t) : NULL;
}

/* ------------------------------------------------------------------ */
/* Parts of blocks                                                    */
/* ------------------------------------------------------------------ */

/* Other transactions change other parts of the buffer meanwhile. What does not belong
 * to this one is only a hint, and is looked at again when it does. Even then a part that
 * was free can be from the middle of the change that has freed it, so whoever takes one
 * writes all of it. */
static void copy_part(void *to, const struct buffer_head *bh, uint32_t off,
    uint32_t len)
{
	data_race(memcpy(to, bh->b_data + off, len));
}

enum own {
	OWN_FILE,	/* the first cell of a file, and with it all of the file */
	OWN_FREE,	/* something that looks free. Without waiting. */
	OWN_REST,	/* belongs to a file whose first cell it has */
};

/*
 * A part of a block belongs to this transaction from now on, until it has ended. p is
 * in the copy of the block, and gets what is in the buffer, as that can have changed
 * since the block was copied. False after an error, or if the part belongs to another
 * transaction and must be free.
 *
 * A lock is for all parts with the same hash. That is no problem, but a wait or
 * another choice too many. At the end of a transaction no other one can change a buffer,
 * so it needs none.
 */
static bool txn_own(struct v5_txn *t, void *p, uint32_t len, enum own how)
{
	const bool slow = how == OWN_FREE && READ_ONCE(txn_test) == 4;
	struct v5_slots *s = V5_SB(t->sb)->slots;
	const struct buffer_head *bh;
	struct ww_mutex *lock;
	uint32_t i, off;
	int err;

	if (t->err || (!t->parts_only && !t->ending))
		return !t->err;
	i = txn_index(t, p);
	if (WARN_ON_ONCE(i == t->nr)) {
		advfs_v5_txn_fail(t, -EIO);
		return false;
	}
	if (t->ending && !t->c[i].part)
		return true;
	bh = t->c[i].bh;
	off = (uint8_t *)p - t->data[i];
	for (i = 0; i < t->nr_part; i++)
		if (t->part[i].bh == bh && t->part[i].off == off)
			return true;
	/* The one that is alone has no limit */
	if (t->nr_part == TXN_PARTS || t->nr_held == TXN_PARTS) {
		advfs_v5_txn_fail(t, -EAGAIN);
		return false;
	}
	if (t->ending)
		goto have;
	lock = &s->own[hash_64((bh->b_blocknr << 20 | off) ^
	    (uint64_t)bh->b_bdev->bd_dev << 40, OWN_BITS)];
	for (i = 0; i < t->nr_held; i++)
		if (t->held[i] == lock)
			break;
	if (slow)
		fsleep(get_random_u32_below(2000));
	if (how != OWN_REST && i == t->nr_held) {
		if (how == OWN_FREE) {
			if (!ww_mutex_trylock(lock, &t->ctx))
				return false;
		} else {
			err = READ_ONCE(txn_test) == 2 &&
			    !get_random_u32_below(8) ? -EDEADLK :
			    ww_mutex_lock(lock, &t->ctx);
			if (err) {
				if (err == -EDEADLK)
					t->wait = lock;
				advfs_v5_txn_fail(t, err);
				return false;
			}
		}
		t->held[t->nr_held++] = lock;
	}
have:
	copy_part(p, bh, off, len);
	t->part[t->nr_part++] = (struct advfs_log5_part){ .bh = bh, .off = off,
		.len = len };
	if (slow)
		fsleep(get_random_u32_below(2000));
	return true;
}

/*
 * What txn_own() has got with OWN_FREE is not free any more. So it belongs to a file
 * now, and whoever has the first cell of that changes it without this lock. If it
 * stayed a part of this transaction, the end would undo such a change.
 */
void advfs_v5_txn_not_free(struct v5_txn *t)
{
	if (t->parts_only && !WARN_ON_ONCE(!t->nr_part))
		t->nr_part--;
}

/* The same for entries of the list of unfinished work */
bool advfs_v5_txn_own_free(struct v5_txn *t, void *p, uint32_t len)
{
	return txn_own(t, p, len, OWN_FREE);
}

bool advfs_v5_txn_own_rest(struct v5_txn *t, void *p, uint32_t len)
{
	return txn_own(t, p, len, OWN_REST);
}

/* This is only possible for a transaction that is alone. Another one ends, and is made
 * again. */
bool advfs_v5_txn_alone(struct v5_txn *t)
{
	if (t->parts_only)
		advfs_v5_txn_fail(t, -EAGAIN);
	return !t->err;
}

/*
 * From here on no other transaction ends, so what is shared can be changed. Of blocks
 * with parts, only the parts of this one count: the rest of its copy can be old. It
 * can get more parts now, without a lock.
 */
static void txn_join_parts(struct v5_txn *t)
{
	const uint32_t size = V5_SB(t->sb)->blk_size;
	const size_t head = sizeof(advfs5_blk_t);
	uint8_t *all = t->data[TXN_BLKS];
	uint32_t i, k;

	for (i = 0; t->parts_only && i < t->nr; i++) {
		const struct buffer_head *bh = t->c[i].bh;

		if (t->c[i].fresh || !has_parts(t->data[i]))
			continue;
		t->c[i].part = t->part;
		if (t->beside)
			continue;
		/* Only for tests. As it is alone, all the rest is as before. */
		copy_part(all, bh, 0, size);
		for (k = 0; k < t->nr_part; k++)
			if (t->part[k].bh == bh)
				memcpy(all + t->part[k].off, t->data[i] +
				    t->part[k].off, t->part[k].len);
		if (memcmp(all + head, t->data[i] + head, size - head)) {
			WARN_ONCE(1, "a transaction has changed what it does not own");
			advfs_v5_txn_fail(t, -EIO);
		}
	}
	t->parts_only = false;
	t->ending = true;
}

/* A block that is for all files, to change it at the end. txn_changed() says what of it
 * is new, so the log need not look at the rest. */
static void *txn_shared_get(struct v5_txn *t, struct v5_map *map,
    const struct advfs5_blk_owner *owner)
{
	const uint32_t nr = t->nr;
	void *data = advfs_v5_txn_map_get(t, map, owner);

	if (data && t->nr > nr && t->owns)
		t->c[nr].part = t->part;
	return data;
}

static void txn_changed(struct v5_txn *t, const void *p, uint32_t len)
{
	const uint32_t blk = txn_index(t, p);
	const struct buffer_head *bh = t->c[blk].bh;
	uint32_t from, to, i;

	if (!t->c[blk].part)
		return;
	from = (const uint8_t *)p - t->data[blk];
	to = round_up(from + len, 8);
	from = round_down(from, 8);
	for (i = 0; i < t->nr_part; i++)
		if (t->part[i].bh == bh && from >= t->part[i].off &&
		    to <= t->part[i].off + t->part[i].len)
			return;
	/* The one that is alone has no limit */
	if (t->nr_part == TXN_PARTS)
		advfs_v5_txn_fail(t, -EAGAIN);
	else
		t->part[t->nr_part++] = (struct advfs_log5_part){ .bh = bh,
			.off = from, .len = to - from };
}

/* Bits of a bitmap */
static void txn_bits_changed(struct v5_txn *t, const void *blk, uint32_t first,
    uint32_t n)
{
	const uint32_t byte = round_down(first, 64) / 8;

	txn_changed(t, blk + sizeof(advfs5_blk_t) + byte,
	    round_up(first + n, 64) / 8 - byte);
}

/* ------------------------------------------------------------------ */
/* Free space                                                         */
/* ------------------------------------------------------------------ */

/* Nearly each transaction takes blocks of the same area, and gives the marks back.
 * So the memory of the last area without any is kept. */
static void busy_idle(struct v5_vol *vol, uint64_t area)
{
	struct v5_busy *b = xa_load(&vol->busy, vol->idle);

	if (b && !b->nr && vol->idle != area) {
		xa_erase(&vol->busy, vol->idle);
		kvfree(b);
	}
	vol->idle = area;
}

/* Blocks that are free on the disk, but not before the log says so, or not any more
 * when a transaction ends */
static void busy_change(struct v5_vol *vol, uint32_t blk_size, uint64_t blk,
    uint32_t count, bool add)
{
	const uint32_t bits = advfs5_group_blks(blk_size);

	lockdep_assert_held(&vol->busy_lock);
	while (count) {
		struct v5_busy *b;
		uint32_t first, n;
		u64 area = div_u64_rem(blk, bits, &first);

		n = min(count, bits - first);
		b = xa_load(&vol->busy, area);
		if (add) {
			/* An error here could lose data that was written */
			if (!b) {
				b = kvzalloc(sizeof(*b) + bits / 8,
				    GFP_NOFS | __GFP_NOFAIL);
				xa_store(&vol->busy, area, b,
				    GFP_NOFS | __GFP_NOFAIL);
			}
			bitmap_set(b->bits, first, n);
			b->nr += n;
			vol->nr_busy += n;
		} else if (!WARN_ON_ONCE(!b)) {
			bitmap_clear(b->bits, first, n);
			b->nr -= n;
			vol->nr_busy -= n;
			if (!b->nr)
				busy_idle(vol, area);
		}
		blk += n;
		count -= n;
	}
}

static void busy_add(struct v5_vol *vol, uint32_t blk_size, uint64_t blk,
    uint32_t count, bool add)
{
	mutex_lock(&vol->busy_lock);
	busy_change(vol, blk_size, blk, count, add);
	mutex_unlock(&vol->busy_lock);
}

/* The same for blocks of one area that somebody has found with this bitmap. Meanwhile
 * they can have got busy, or in use: that is in the bitmap before the marks go away.
 * False if they are not free any more. */
static bool busy_take(struct v5_vol *vol, uint32_t blk_size, uint64_t blk,
    uint32_t count, const void *map)
{
	const struct v5_busy *b;
	uint32_t first;
	bool ok;

	mutex_lock(&vol->busy_lock);
	b = xa_load(&vol->busy, div_u64_rem(blk, advfs5_group_blks(blk_size),
	    &first));
	ok = data_race(advfs5_bits_next(map, blk_size, first, true)) >=
	    first + count && (!b || find_next_bit(b->bits, first + count,
	    first) >= first + count);
	if (ok)
		busy_change(vol, blk_size, blk, count, true);
	mutex_unlock(&vol->busy_lock);
	return ok;
}

/* The log does not need these blocks any more */
void advfs_v5_give(struct advfs_log5 *l, uint32_t vd, uint64_t blk,
    uint32_t count)
{
	struct v5_sb *vs = container_of(l, struct v5_sb, log);

	busy_add(vs->vol[vd], vs->blk_size, blk, count, false);
}

void advfs_v5_free_busy(struct v5_vol *vol)
{
	unsigned long area;
	struct v5_busy *b;

	xa_for_each(&vol->busy, area, b)
		kvfree(b);
	xa_destroy(&vol->busy);
}

static bool any_busy(struct v5_sb *vs)
{
	uint32_t vd;

	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		const struct v5_vol *vol = advfs_v5_vol(vs, vd);

		if (vol && READ_ONCE(vol->nr_busy))
			return true;
	}
	return false;
}

/* Bring the levels of the summary above level 0 up to date. i is the block of
 * level 0 that has changed. */
static void sum_levels(struct v5_txn *t, struct v5_vol *vol, uint64_t i,
    const void *below)
{
	struct v5_sb *vs = V5_SB(t->sb);
	const uint32_t per = advfs5_per_blk(vs->blk_size,
	    sizeof(advfs5_areas_t));
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_SUMMARY,
		.file = ADVFS5_FIXED_FILE(vol->vd, ADVFS5_FIXED_SUMMARY),
	};
	uint32_t level, k, n;

	for (level = 1; level < vol->sum_levels; level++) {
		advfs5_areas_t sum = {};
		uint64_t free = 0;
		uint32_t longest = 0, flags = 0;
		advfs5_areas_t *a;

		if (level == 1) {
			const advfs5_area_t *e = below + sizeof(advfs5_blk_t);

			n = advfs5_per_blk(vs->blk_size, sizeof(*e));
			for (k = 0; k < n; k++, e++) {
				free += ADVFS_R32(e->free);
				longest = max(longest, ADVFS_R32(e->longest));
				flags |= ADVFS_R32(e->flags);
			}
		} else {
			const advfs5_areas_t *e = below + sizeof(advfs5_blk_t);

			for (k = 0; k < per; k++, e++) {
				free += ADVFS_R64(e->free);
				longest = max(longest, ADVFS_R32(e->longest));
				flags |= ADVFS_R32(e->flags);
			}
		}
		sum.free = ADVFS_W64(free);
		sum.longest = ADVFS_W32(longest);
		sum.flags = ADVFS_W32(flags);
		i = div_u64_rem(i, per, &k);
		owner.pos = ADVFS5_SUM_BLK(level) + i;
		below = txn_shared_get(t, &vol->summary, &owner);
		a = after_hdr((void *)below);
		if (!a)
			return;
		a[k] = sum;
		txn_changed(t, &a[k], sizeof(*a));
	}
}

/* The end of the transaction changes the bits of a run */
static int space_share(struct v5_txn *t, uint32_t vd, uint64_t blk, uint32_t len)
{
	struct v5_sb *vs = V5_SB(t->sb);
	const uint32_t bits = advfs5_group_blks(vs->blk_size);
	struct advfs5_blk_owner owner = {};
	struct v5_vol *vol = vs->vol[vd];
	uint64_t area = div_u64(blk, bits), i;
	const uint64_t last = div_u64(blk + len - 1, bits);
	uint32_t level;

	for (; area <= last; area++) {
		owner.magic = ADVFS5_BLK_BITMAP;
		owner.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_BITMAP);
		owner.pos = area;
		advfs_v5_txn_share(t, &vol->bitmap, &owner);
		owner.magic = ADVFS5_BLK_SUMMARY;
		owner.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_SUMMARY);
		i = area;
		for (level = 0; level < vol->sum_levels; level++) {
			i = div_u64(i, advfs5_per_blk(vs->blk_size, level ?
			    sizeof(advfs5_areas_t) : sizeof(advfs5_area_t)));
			owner.pos = ADVFS5_SUM_BLK(level) + i;
			advfs_v5_txn_share(t, &vol->summary, &owner);
		}
	}
	return t->err;
}

/* Change the bits of a run, and the summary. fsck looks for trees only where the
 * summary says that there can be some. */
static int space_change(struct v5_txn *t, uint32_t vd, uint64_t blk,
    uint64_t len, bool set, bool tree)
{
	struct v5_sb *vs = V5_SB(t->sb);
	const uint32_t bits = advfs5_group_blks(vs->blk_size);
	const uint32_t per = advfs5_per_blk(vs->blk_size,
	    sizeof(advfs5_area_t));
	struct advfs5_blk_owner map_owner = {
		.magic = ADVFS5_BLK_BITMAP,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_BITMAP),
	}, sum_owner = {
		.magic = ADVFS5_BLK_SUMMARY,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_SUMMARY),
	};
	struct v5_vol *vol = vs->vol[vd];

	if (!len || blk >= vol->nblk || len > vol->nblk - blk)
		return txn_corrupt(t, "the volume has no such block", vd, blk);
	while (len) {
		uint32_t first, n, k;
		advfs5_area_t *a;
		void *map, *sum;
		uint64_t i;

		map_owner.pos = div_u64_rem(blk, bits, &first);
		n = min_t(uint64_t, len, bits - first);
		map = txn_shared_get(t, &vol->bitmap, &map_owner);
		i = div_u64_rem(map_owner.pos, per, &k);
		sum_owner.pos = ADVFS5_SUM_BLK(0) + i;
		sum = txn_shared_get(t, &vol->summary, &sum_owner);
		if (!map || !sum)
			return t->err;
		if (!advfs5_bits_change(map, vs->blk_size, first, n, set))
			return txn_corrupt(t, set ? "it is in use already" :
			    "it is free already", vd, blk);
		a = (advfs5_area_t *)after_hdr(sum) + k;
		advfs5_area_count(map, vs->blk_size, a);
		if (tree)
			a->flags |= ADVFS_W32(ADVFS5_AREA_TREES);
		txn_bits_changed(t, map, first, n);
		txn_changed(t, a, sizeof(*a));
		sum_levels(t, vol, i, sum);
		blk += n;
		len -= n;
	}
	return t->err;
}

static uint64_t busy_word(const struct v5_busy *b, uint32_t i)
{
#if BITS_PER_LONG == 32
	return b->bits[2 * i] | (uint64_t)b->bits[2 * i + 1] << 32;
#else
	return b->bits[i];
#endif
}

/* The bitmap of an area, in which blocks that are busy are not free. NULL after an
 * error, or the caller drops bh. */
static const void *area_map(struct v5_txn *t, struct v5_vol *vol,
    uint64_t area, struct buffer_head **bh)
{
	struct v5_sb *vs = V5_SB(t->sb);
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_BITMAP,
		.file = ADVFS5_FIXED_FILE(vol->vd, ADVFS5_FIXED_BITMAP),
		.pos = area,
	};
	const void *map;
	struct v5_busy *b;
	uint32_t i, n;

	map = advfs_v5_txn_peek(t, &vol->bitmap, &owner, bh);
	if (!map)
		return NULL;
	mutex_lock(&vol->busy_lock);
	b = xa_load(&vol->busy, area);
	/* Others can change the bitmap */
	if ((b && b->nr) || t->beside) {
		void *scratch = t->data[TXN_BLKS];
		uint64_t *w = after_hdr(scratch);

		data_race(memcpy(scratch, map, vs->blk_size));
		n = b ? advfs5_group_blks(vs->blk_size) / 64 : 0;
		for (i = 0; i < n; i++)
			w[i] |= ADVFS_W64(busy_word(b, i));
		map = scratch;
	}
	mutex_unlock(&vol->busy_lock);
	return map;
}

/* How many blocks are free from this one on? want is enough. */
static uint32_t free_at(struct v5_txn *t, struct v5_vol *vol, uint64_t area,
    uint32_t from, uint32_t want)
{
	struct buffer_head *bh;
	const void *map = area_map(t, vol, area, &bh);
	uint32_t end;

	if (!map)
		return 0;
	end = advfs5_bits_next(map, V5_SB(t->sb)->blk_size, from, true);
	brelse(bh);
	return min(end - from, want);
}

/* Find want free blocks in an area, or as many as there are. from is where to
 * begin. */
static uint32_t find_in_area(struct v5_txn *t, struct v5_vol *vol,
    uint64_t area, uint32_t from, uint32_t want, uint32_t *first)
{
	const uint32_t blk_size = V5_SB(t->sb)->blk_size;
	struct buffer_head *bh;
	const void *map = area_map(t, vol, area, &bh);
	uint32_t n, len, other;

	if (!map)
		return 0;
	len = advfs5_bits_find(map, blk_size, from, want, first);
	if (from && len < want) {
		n = advfs5_bits_find(map, blk_size, 0, want, &other);
		if (n > len) {
			len = n;
			*first = other;
		}
	}
	brelse(bh);
	return len;
}

/* The longest free run of an area, without looking at what is busy */
static uint32_t area_longest(struct v5_txn *t, struct v5_vol *vol,
    uint64_t area)
{
	struct v5_sb *vs = V5_SB(t->sb);
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_SUMMARY,
		.file = ADVFS5_FIXED_FILE(vol->vd, ADVFS5_FIXED_SUMMARY),
	};
	struct buffer_head *bh;
	const advfs5_area_t *a;
	uint32_t k, longest;

	owner.pos = ADVFS5_SUM_BLK(0) + div_u64_rem(area,
	    advfs5_per_blk(vs->blk_size, sizeof(*a)), &k);
	a = advfs_v5_txn_peek(t, &vol->summary, &owner, &bh);
	if (!a)
		return 0;
	a = (const void *)a + sizeof(advfs5_blk_t);
	longest = data_race(ADVFS_R32(a[k].longest));
	brelse(bh);
	return longest;
}

/* What advfs_v5_trim_area() takes at once */
#define TRIM_RUNS	16

/* What to look for */
struct find {
	uint32_t	want;		/* blocks */
	uint32_t	more;		/* so many more if there is room */
	uint32_t	look;		/* a run of that many is a good one */
	bool		data;		/* at the goal, one block is enough */
	bool		tree;		/* for blocks of a tree */
	bool		whole;		/* less than want is of no use */
	uint32_t	*found;		/* how many there are, or NULL */
};

/* The blocks of a volume that this transaction can still take. The reserve of each
 * volume is only used when nothing else is left on any of them. */
static int64_t vol_room(const struct v5_txn *t, uint32_t vd, bool reserve)
{
	const struct v5_vol *vol = advfs_v5_vol_in_use(V5_SB(t->sb), vd);

	if (!vol)
		return 0;
	return atomic64_read(&vol->free) + t->vol_free[vd] -
	    (reserve ? 0 : (int64_t)vol->reserve);
}

static void count_free(struct v5_sb *vs, struct v5_vol *vol, int64_t n)
{
	atomic64_add(n, &vs->free);
	atomic64_add(n, &vol->free);
}

/* From now on nobody else can have these blocks. False after an error, or without one if
 * somebody was faster. */
static bool space_take(struct v5_txn *t, struct v5_vol *vol, uint64_t blk,
    uint32_t len, bool tree)
{
	struct v5_sb *vs = V5_SB(t->sb);
	struct txn_take *last = t->nr_take ? &t->take[t->nr_take - 1] : NULL;
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_BITMAP,
		.file = ADVFS5_FIXED_FILE(vol->vd, ADVFS5_FIXED_BITMAP),
		.pos = div_u64(blk, advfs5_group_blks(vs->blk_size)),
	};
	struct buffer_head *bh;
	const void *map;
	bool ok;

	if (last && (last->vd != vol->vd || last->tree != tree ||
	    last->blk + last->count != blk))
		last = NULL;
	if (!last && WARN_ON_ONCE(t->nr_take == TXN_TAKES)) {
		advfs_v5_txn_fail(t, -EIO);
		return false;
	}
	if (space_share(t, vol->vd, blk, len))
		return false;
	map = advfs_v5_txn_peek(t, &vol->bitmap, &owner, &bh);
	if (!map)
		return false;
	ok = busy_take(vol, vs->blk_size, blk, len, map);
	brelse(bh);
	if (!ok)
		return false;
	count_free(vs, vol, -(int64_t)len);
	if (last)
		last->count += len;
	else
		t->take[t->nr_take++] = (struct txn_take){ .vd = vol->vd,
			.blk = blk, .count = len, .tree = tree };
	/* Together with others this must not use what only the one that is alone may
	 * have, see vol_room() */
	if (t->beside && ((uint64_t)atomic64_read(&vs->free) <
	    advfs_v5_reserved(vs) || (uint64_t)atomic64_read(&vol->free) <
	    vol->reserve)) {
		advfs_v5_txn_fail(t, -ENOSPC);
		return false;
	}
	return true;
}

/* A block that this transaction has allocated is not needed after all */
static bool space_untake(struct v5_txn *t, struct v5_vol *vol, uint64_t blk)
{
	struct txn_take *k = t->take, *end = t->take + t->nr_take;
	uint64_t rest;

	while (k < end && (k->vd != vol->vd || blk < k->blk ||
	    blk >= k->blk + k->count))
		k++;
	if (WARN_ON_ONCE(k == end))
		return false;
	rest = k->blk + k->count - blk - 1;
	if (rest && blk != k->blk) {
		if (WARN_ON_ONCE(t->nr_take == TXN_TAKES))
			return false;
		t->take[t->nr_take++] = (struct txn_take){ .vd = k->vd,
			.blk = blk + 1, .count = rest, .tree = k->tree };
		k->count -= rest + 1;
	} else {
		k->blk += blk == k->blk;
		if (!--k->count)
			*k = t->take[--t->nr_take];
	}
	busy_add(vol, V5_SB(t->sb)->blk_size, blk, 1, false);
	count_free(V5_SB(t->sb), vol, 1);
	return true;
}

/* One run on this volume. 0 without an error if there is none. lost is set if others
 * have got it. */
static uint32_t find_on(struct v5_txn *t, uint32_t vd, uint64_t goal,
    const struct find *f, int64_t room, uint64_t *blk, bool *lost)
{
	struct v5_sb *vs = V5_SB(t->sb);
	const uint32_t bits = advfs5_group_blks(vs->blk_size);
	struct v5_vol *vol = vs->vol[vd];
	uint32_t from, len = 0, first = 0, best = 0, best_from = 0, want, look;
	uint64_t areas, start, area, i, best_area = 0;
	struct advfs5_extent x;
	bool any = !goal || goal >= vol->nblk;

	want = min_t(int64_t, min(f->want + f->more, bits), room);
	look = clamp(f->look, want, bits);
	if (any)
		goal = READ_ONCE(vol->next_blk);
	if (goal >= vol->nblk)
		goal = 0;
	areas = DIV_ROUND_UP_ULL(vol->nblk, bits);
	start = div_u64_rem(goal, bits, &from);
	area = start;
	if (!any) {
		len = free_at(t, vol, area, from, want);
		if (len < want && !f->data)
			len = 0;
		first = from;
	}
	/* Near the goal, a good run or else the longest one */
	for (i = 0; !len && !t->err && i < (f->whole ? areas :
	    min(areas, FIND_AREAS)); i++) {
		uint32_t longest;

		if (i >= FIND_NEAR && best >= max(f->want, f->look))
			break;
		area = start + i < areas ? start + i : start + i - areas;
		longest = area_longest(t, vol, area);
		if (longest > best && longest >= look) {
			len = find_in_area(t, vol, area, i ? 0 : from, look,
			    &first);
			if (len >= look)
				break;
			longest = len;	/* the rest is busy */
			len = 0;
		}
		if (longest > best) {
			best = longest;
			best_area = area;
			best_from = i ? 0 : from;
		}
		cond_resched();
	}
	if (!len && best) {
		area = best_area;
		len = find_in_area(t, vol, area, best_from, look, &first);
	}
	/* Anything */
	for (i = 0; !len && !t->err && i < areas; i++) {
		area = start + i < areas ? start + i : start + i - areas;
		if (area_longest(t, vol, area))
			len = find_in_area(t, vol, area, 0, look, &first);
		cond_resched();
	}
	if (f->found)
		*f->found = len;
	len = min(len, want);
	if (!len || t->err || (f->whole && len < f->want))
		return 0;
	*blk = area * bits + first;
	x = (struct advfs5_extent){ .vd = vd, .blk = *blk, .len = len };
	/* A damaged bitmap must not cost the log too */
	if (!advfs_v5_has_blks(vs, &x)) {
		txn_corrupt(t, "the bitmap says it is free", vd, *blk);
		return 0;
	}
	if (!space_take(t, vol, *blk, len, f->tree)) {
		*lost = !t->err;
		return 0;
	}
	if (any)
		WRITE_ONCE(vol->next_blk, *blk + len);
	return len;
}

/*
 * One run on any volume, and first on *vd, where goal is, or on volume 1 if that is
 * 0. Returns its length, or 0 with an error in the transaction.
 */
static uint32_t find_run(struct v5_txn *t, uint32_t *vd, uint64_t goal,
    const struct find *f, bool only, uint64_t *blk)
{
	struct v5_sb *vs = V5_SB(t->sb);
	const uint32_t most = vs->sbi.max_vd_index;
	const uint32_t first = *vd ? *vd : 1;
	uint32_t pass, i, len;
	int64_t room;
	bool lost;

	if (t->err)
		return 0;
	room = atomic64_read(&vs->free) + t->free - (t->keep ?
	    advfs_v5_reserved(vs) : 0);
	/* At first the reserve of each volume stays */
	for (pass = 0; room > 0 && pass < 2; pass++) {
		for (i = 0; i < (only ? 1 : most); i++) {
			const uint32_t v = (first - 1 + i) % most + 1;
			const int64_t here = vol_room(t, v, pass);

			if (here <= 0)
				continue;
			do {
				lost = false;
				len = find_on(t, v, i ? 0 : goal, f, min(room,
				    here), blk, &lost);
			} while (lost);
			if (len)
				*vd = v;
			if (len || t->err)
				return len;
		}
	}
	advfs_v5_txn_fail(t, -ENOSPC);
	return 0;
}

/*
 * This transaction leaves the reserve alone. Without that, a volume could get so
 * full that not even a deletion works, which can need a few blocks before it gives
 * some back. So whatever only makes the filesystem fuller calls this first. Data has
 * a limit of its own, see fill_txn().
 */
void advfs_v5_txn_keep_reserve(struct v5_txn *t)
{
	t->keep = true;
}

/* This makes things fuller because somebody wants it, and fails if that is over
 * the limits of a user or group */
void advfs_v5_txn_use_limits(struct v5_txn *t)
{
	t->limits = true;
}

bool advfs_v5_txn_beside(const struct v5_txn *t)
{
	return t->beside;
}

bool advfs_v5_txn_limits(const struct v5_txn *t)
{
	return t->limits;
}

/*
 * Take up to want blocks in one run, at goal or near it if it is not 0. Returns how
 * many, or 0 with an error in the transaction. *vd is the volume of goal, or the best
 * one, or 0, and becomes the one that has them.
 */
uint32_t advfs_v5_alloc(struct v5_txn *t, uint32_t *vd, uint64_t goal,
    uint32_t want, uint64_t *blk)
{
	const struct find f = { .want = want, .look = want };

	return find_run(t, vd, goal, &f, false, blk);
}

/* All of them in one run, on any volume, which *vd becomes */
int advfs_v5_alloc_whole(struct v5_txn *t, uint32_t *vd, uint32_t want,
    uint64_t *blk)
{
	const struct find f = { .want = want, .look = want, .whole = true };

	*vd = 0;
	return find_run(t, vd, 0, &f, false, blk) ? 0 : advfs_v5_txn_err(t);
}

/* Up to want blocks for the data of a file. Those at the goal are the best ones, also
 * if there are only a few. Otherwise a run with room for more is better, as nobody
 * knows how long the file gets. More blocks than want are only taken if they are in
 * the same run. */
uint32_t advfs_v5_alloc_data(struct v5_txn *t, uint32_t *vd, uint64_t goal,
    uint32_t want, uint32_t more, uint64_t *blk)
{
	const struct find f = { .want = want, .more = more, .look = FIND_LOOK,
		.data = true };

	return find_run(t, vd, goal, &f, false, blk);
}

/* All of them in one run on this volume, and best in one that has look blocks. found
 * is how many it has, as far as somebody looked. */
uint32_t advfs_v5_alloc_run(struct v5_txn *t, uint32_t vd, uint64_t goal,
    uint32_t want, uint32_t look, uint64_t *blk, uint32_t *found)
{
	const struct find f = { .want = want, .look = look, .found = found };

	return find_run(t, &vd, goal, &f, true, blk);
}

/* What has the reserve is not for data */
static uint64_t data_room(const struct v5_vol *vol)
{
	const uint64_t free = atomic64_read(&vol->free);

	return free - min(free, vol->reserve);
}

/*
 * The volume for data that does not follow on other data of its file. Each volume gets
 * as much of it as it has room, and always the same for one part of a file.
 */
uint32_t advfs_v5_data_vol(const struct v5_sb *vs, uint64_t file, uint64_t part)
{
	const struct v5_vol *vol;
	uint64_t all = 0, n;
	uint32_t vd;

	if (vs->vol_count == 1)
		return 1;
	for (vd = 1; vd <= vs->sbi.max_vd_index; vd++) {
		vol = advfs_v5_vol_in_use(vs, vd);
		if (vol)
			all += data_room(vol);
	}
	if (!all)
		return 1;
	/* 32 bits of a hash are a part of all */
	n = mul_u64_u32_shr(all, hash_64(file + part * GOLDEN_RATIO_64, 32),
	    32);
	for (vd = 1; vd < vs->sbi.max_vd_index; vd++) {
		uint64_t here;

		vol = advfs_v5_vol_in_use(vs, vd);
		here = vol ? data_room(vol) : 0;
		if (n < here)
			break;
		n -= here;
	}
	return advfs_v5_vol_in_use(vs, vd) ? vd : 1;
}

/* Make a block that was allocated a block of metadata, without contents */
void *advfs_v5_init_blk(struct v5_txn *t, uint64_t addr,
    const struct advfs5_blk_owner *owner)
{
	struct v5_sb *vs = V5_SB(t->sb);
	uint32_t vd = advfs5_addr_vd(addr);
	struct buffer_head *bh;
	void *data;

	check_cover(t, owner);
	if (t->err || txn_full(t))
		return NULL;
	bh = __getblk(vs->vol[vd]->bdev, advfs5_addr_blk(addr), vs->blk_size);
	if (!bh) {
		advfs_v5_txn_fail(t, -ENOMEM);
		return NULL;
	}
	data = txn_add(t, bh, vd, true);
	if (data)
		advfs5_blk_init(data, vs->blk_size, vs->uuid, addr, owner);
	return data;
}

/* Blocks that get free need a mark until the log says so. A block that a damaged file
 * has too, and that was freed with the other one, can have one already, which must not
 * get lost. If that transaction has not ended yet, only the marks show it. One that this
 * transaction has taken is free in the bitmap until the end, and no good file has it. */
static int space_mark_free(struct v5_txn *t, struct v5_vol *vol, uint64_t blk,
    uint32_t len)
{
	const uint32_t size = V5_SB(t->sb)->blk_size;
	const uint32_t bits = advfs5_group_blks(size);
	struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_BITMAP,
		.file = ADVFS5_FIXED_FILE(vol->vd, ADVFS5_FIXED_BITMAP) };
	uint32_t first, n, done;
	bool twice = false;

	for (done = 0; done < len && !t->err; done += n) {
		struct buffer_head *bh;
		const void *map;

		owner.pos = div_u64_rem(blk + done, bits, &first);
		n = min(len - done, bits - first);
		map = advfs_v5_txn_peek(t, &vol->bitmap, &owner, &bh);
		/* Others change only bits of other blocks */
		if (map && data_race(advfs5_bits_next(map, size, first,
		    false)) < first + n)
			txn_corrupt(t, "it is free already", vol->vd,
			    blk + done);
		brelse(bh);
	}
	if (t->err)
		return t->err;
	mutex_lock(&vol->busy_lock);
	for (done = 0; done < len && !twice; done += n) {
		const struct v5_busy *b = xa_load(&vol->busy,
		    div_u64_rem(blk + done, bits, &first));

		n = min(len - done, bits - first);
		twice = b && find_next_bit(b->bits, first + n, first) <
		    first + n;
	}
	if (!twice)
		busy_change(vol, size, blk, len, true);
	mutex_unlock(&vol->busy_lock);
	/* When it is alone, the bitmap says what has become of the other one */
	if (twice && t->beside)
		return advfs_v5_txn_fail(t, -EAGAIN);
	return twice ? txn_corrupt(t, "it is freed twice", vol->vd, blk) : 0;
}

/* Free blocks. The caller sees to it that they are in few areas. */
int advfs_v5_free(struct v5_txn *t, uint32_t vd, uint64_t blk, uint32_t len,
    bool meta)
{
	struct v5_vol *vol = V5_SB(t->sb)->vol[vd];
	struct advfs_log5_free *f;
	const struct advfs5_extent x = { .vd = vd, .blk = blk, .len = len };
	uint32_t i;
	bool fresh;
	int k;

	if (t->err)
		return t->err;
	/* What a file has on the disk can be wrong */
	if (!advfs_v5_has_blks(V5_SB(t->sb), &x))
		return txn_corrupt(t, "it cannot be a block of a file", vd,
		    blk);
	if (blk < READ_ONCE(vol->next_blk))
		WRITE_ONCE(vol->next_blk, blk);
	for (i = 0; meta && i < len; i++) {
		k = txn_find(t, vd, blk + i);
		if (k < 0)
			continue;
		fresh = t->c[k].fresh;
		txn_drop(t, k);
		if (!fresh)
			continue;
		/* This transaction has allocated it, so nobody knows it */
		if (WARN_ON_ONCE(len > 1) || !space_untake(t, vol, blk))
			return advfs_v5_txn_fail(t, -EIO);
		return 0;
	}
	f = t->nr_free ? &t->f[t->nr_free - 1] : NULL;
	if (f && (f->vd != vd || f->meta != meta || f->blk + f->count != blk))
		f = NULL;
	if (!f && WARN_ON_ONCE(t->nr_free == TXN_FREES))
		return advfs_v5_txn_fail(t, -EIO);
	if (space_share(t, vd, blk, len) || space_mark_free(t, vol, blk, len))
		return t->err;
	/* One that is being removed gets no new blocks */
	if (vol->state == ADVFS5_VOL_IN_USE)
		t->free += len;
	t->vol_free[vd] += len;
	if (f)
		f->count += len;
	else
		t->f[t->nr_free++] = (struct advfs_log5_free){
			.vd = vd, .meta = meta, .blk = blk, .count = len };
	return 0;
}

/* ------------------------------------------------------------------ */
/* Cells                                                              */
/* ------------------------------------------------------------------ */

static advfs5_cell_t *cell_at(struct v5_txn *t, uint64_t addr,
    struct advfs5_cell_pos *pos)
{
	struct v5_sb *vs = V5_SB(t->sb);
	struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_CELLS };
	advfs5_cell_t *c;

	if (t->err)
		return NULL;
	if (!advfs5_cell_pos(vs->blk_size, addr, pos) || !vs->vol[pos->vd]) {
		txn_corrupt(t, "wrong address of a cell", advfs5_addr_vd(addr),
		    advfs5_addr_blk(addr));
		return NULL;
	}
	owner.file = ADVFS5_FIXED_FILE(pos->vd, ADVFS5_FIXED_CELLS);
	owner.pos = pos->blk;
	/* The end of the transaction does the same with its copy */
	c = after_hdr(pos->blk == ADVFS5_FIXED_BLK ? txn_get(t,
	    advfs5_addr(pos->vd, vs->vol[pos->vd]->meta_blk), &owner) :
	    advfs_v5_txn_map_get(t, &vs->vol[pos->vd]->cells, &owner));
	return c ? c + pos->cell : NULL;
}

/* A cell of a file, to change it */
advfs5_cell_t *advfs_v5_txn_cell(struct v5_txn *t, uint64_t addr,
    const struct advfs5_cell_owner *owner)
{
	enum advfs5_cell_state state;
	struct advfs5_cell_pos pos;
	advfs5_cell_t *c = cell_at(t, addr, &pos);
	uint32_t type;

	if (!c)
		return NULL;
	if (!txn_own(t, c, sizeof(*c), owner->place ? OWN_REST : OWN_FILE))
		return NULL;
	state = advfs5_cell_check(c, V5_SB(t->sb)->blk_size, owner, &type);
	if (state == ADVFS5_CELL_OK)
		return c;
	advfs_corrupt(t->sb, "file %llu of fileset %llu, cell %u in block %llu on volume %u: %s, type of the record: %u\n",
	    owner->file, owner->fileset, pos.cell, pos.blk, pos.vd,
	    advfs5_cell_strstate(state), type);
	advfs_v5_txn_fail(t, -EUCLEAN);
	return NULL;
}

/* Nearly all transactions change the counts in the record of a fileset */
static void share_cell(struct v5_txn *t, uint64_t addr)
{
	struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_CELLS };
	struct v5_sb *vs = V5_SB(t->sb);
	struct advfs5_cell_pos pos;

	/* The end of the transaction finds the wrong address */
	if (!advfs5_cell_pos(vs->blk_size, addr, &pos) || !vs->vol[pos.vd])
		return;
	owner.file = ADVFS5_FIXED_FILE(pos.vd, ADVFS5_FIXED_CELLS);
	owner.pos = pos.blk;
	advfs_v5_txn_share(t, &vs->vol[pos.vd]->cells, &owner);
}

/* The same, to look at it: a copy of the cell, with what this transaction has
 * changed in it */
int advfs_v5_txn_read_cell(struct v5_txn *t, uint64_t addr,
    const struct advfs5_cell_owner *owner, advfs5_cell_t *c)
{
	struct v5_sb *vs = V5_SB(t->sb);
	struct advfs5_cell_pos pos;
	const advfs5_cell_t *mine;
	struct advfs5_extent x;
	struct v5_vol *vol;
	int i = -1, err = 0;

	if (t->err)
		return t->err;
	if (advfs5_cell_pos(vs->blk_size, addr, &pos) && vs->vol[pos.vd]) {
		vol = vs->vol[pos.vd];
		if (pos.blk == ADVFS5_FIXED_BLK) {
			i = txn_find(t, pos.vd, vol->meta_blk);
		} else {
			err = advfs_v5_lookup(t->sb, &vol->cells, pos.blk, &x);
			if (!err && x.vd)
				i = txn_find(t, x.vd, x.blk + pos.blk - x.off);
		}
	}
	if (i >= 0) {
		mine = advfs_v5_txn_cell(t, addr, owner);
		if (mine)
			*c = *mine;
	} else {
		/* This reports a wrong address */
		if (!err)
			err = advfs_v5_read_cell(t->sb, addr, owner, c);
		if (err)
			advfs_v5_txn_fail(t, err);
	}
	return t->err;
}

/* The next block of a file with maps whose bit is clear, from *pos on. False if
 * there is none before end. */
static bool find_room(struct v5_txn *t, struct v5_map *map,
    struct advfs5_blk_owner *owner, uint64_t end, uint64_t *pos)
{
	struct v5_sb *vs = V5_SB(t->sb);
	const uint32_t bits = advfs5_group_blks(vs->blk_size);

	owner->magic = ADVFS5_BLK_MAP;
	while (*pos < end) {
		struct buffer_head *bh;
		const void *blk;
		uint32_t bit;

		owner->pos = *pos;
		div_u64_rem(*pos, bits, &bit);
		owner->pos -= bit;
		blk = advfs_v5_txn_peek(t, map, owner, &bh);
		if (!blk)
			return false;
		bit = data_race(advfs5_bits_next(blk, vs->blk_size, bit,
		    false));
		brelse(bh);
		*pos = owner->pos + bit;
		if (bit < bits)
			return *pos < end;
	}
	return false;
}

/* Something was taken or given back in a block of such a file */
static void room_changed(struct v5_txn *t, struct v5_map *map,
    const struct advfs5_blk_owner *blk)
{
	struct advfs5_blk_owner owner = *blk;
	uint32_t i, bit;

	for (i = 0; i < t->nr_room; i++)
		if (t->room[i].map == map && t->room[i].owner.pos == blk->pos)
			return;
	if (WARN_ON_ONCE(i == TXN_BLKS)) {
		advfs_v5_txn_fail(t, -EIO);
		return;
	}
	t->room[t->nr_room++] = (struct txn_room){ .map = map, .owner = *blk };
	div_u64_rem(blk->pos, advfs5_group_blks(V5_SB(t->sb)->blk_size), &bit);
	owner.magic = ADVFS5_BLK_MAP;
	owner.pos -= bit;
	advfs_v5_txn_share(t, map, &owner);
}

/* The map says that there is something free in this block, but there is not. That can be
 * because of this transaction, or of others. */
static void room_wrong(struct v5_txn *t, struct v5_map *map,
    const struct advfs5_blk_owner *blk)
{
	if (!t->parts_only && t->nr_room < MAX_WRONG)
		room_changed(t, map, blk);
}

/* Take a free cell of a volume. NULL if there is none, or after an error. */
static advfs5_cell_t *take_cell(struct v5_txn *t, struct v5_vol *vol,
    uint64_t *addr)
{
	struct advfs5_blk_owner cells = {
		.file = ADVFS5_FIXED_FILE(vol->vd, ADVFS5_FIXED_CELLS) };
	const uint32_t n = advfs5_cells_per_blk(V5_SB(t->sb)->blk_size);
	const uint64_t next = READ_ONCE(vol->next_cell);
	const uint64_t from = next < vol->cell_blks ? next : 0;
	uint64_t pos = from, end = vol->cell_blks;
	struct advfs5_cell_pos at;
	advfs5_cell_t *first;
	uint32_t i, nr;

	if (READ_ONCE(vol->cells_full))
		return NULL;
	for (;;) {
		if (!find_room(t, &vol->cells, &cells, end, &pos)) {
			if (t->err)
				return NULL;
			if (end == from)
				break;
			pos = 0;
			end = from;
			continue;
		}
		nr = advfs_v5_txn_mark(t);
		first = cell_at(t, advfs5_cell_addr(vol->vd, pos, 0), &at);
		if (!first)
			return NULL;
		for (i = pos == ADVFS5_FIXED_BLK ? ADVFS5_FIXED_COUNT : 0;
		    i < n; i++) {
			if (first[i].kind != ADVFS5_CELL_FREE)
				continue;
			if (txn_own(t, &first[i], sizeof(*first), OWN_FREE)) {
				if (first[i].kind == ADVFS5_CELL_FREE)
					break;
				advfs_v5_txn_not_free(t);
			}
			if (t->err)
				return NULL;
		}
		if (i < n) {
			WRITE_ONCE(vol->next_cell, pos);
			*addr = advfs5_cell_addr(vol->vd, pos, i);
			cells.magic = ADVFS5_BLK_CELLS;
			cells.pos = pos;
			room_changed(t, &vol->cells, &cells);
			return t->err ? NULL : &first[i];
		}
		/* All were taken by this transaction and others, or the map is not
		 * right */
		advfs_v5_txn_unused(t, nr);
		cells.magic = ADVFS5_BLK_CELLS;
		cells.pos = pos;
		room_wrong(t, &vol->cells, &cells);
		pos++;
	}
	if (!t->parts_only)
		WRITE_ONCE(vol->cells_full, true);
	return NULL;
}

/* The volume whose cell file gets longer: the first one with room */
static uint32_t cells_grow_on(const struct v5_txn *t)
{
	struct v5_sb *vs = V5_SB(t->sb);
	uint32_t pass, vd;

	for (pass = 0; pass < 2; pass++)
		for (vd = 1; vd <= vs->sbi.max_vd_index; vd++)
			/* A block with cells, one with a map, and a tree */
			if (vol_room(t, vd, pass) > 2)
				return vd;
	return 1;
}

/* A new cell without records, on any volume, or on this one. NULL after an error. */
advfs5_cell_t *advfs_v5_new_cell(struct v5_txn *t,
    const struct advfs5_cell_owner *owner, uint32_t only, uint64_t *addr)
{
	struct v5_sb *vs = V5_SB(t->sb);
	const uint32_t last = only ? only : vs->sbi.max_vd_index;
	struct v5_vol *vol;
	advfs5_cell_t *c;
	uint32_t vd;

	for (vd = only ? only : 1; vd <= last && !t->err; vd++) {
		vol = advfs_v5_vol_in_use(vs, vd);
		c = vol ? take_cell(t, vol, addr) : NULL;
		if (c) {
			advfs5_cell_init(c, owner);
			return c;
		}
	}
	if (!t->err) {
		t->grow_cells = only ? only : cells_grow_on(t);
		advfs_v5_txn_fail(t, -EAGAIN);
	}
	return NULL;
}

int advfs_v5_free_cell(struct v5_txn *t, uint64_t addr,
    const struct advfs5_cell_owner *owner)
{
	struct v5_sb *vs = V5_SB(t->sb);
	advfs5_cell_t *c = advfs_v5_txn_cell(t, addr, owner);
	struct advfs5_blk_owner cells = {};
	struct advfs5_cell_pos pos;
	struct v5_vol *vol;

	if (!c)
		return t->err;
	advfs5_cell_pos(vs->blk_size, addr, &pos);
	vol = vs->vol[pos.vd];
	memset(c, 0, sizeof(*c));
	cells.magic = ADVFS5_BLK_CELLS;
	cells.file = ADVFS5_FIXED_FILE(pos.vd, ADVFS5_FIXED_CELLS);
	cells.pos = pos.blk;
	room_changed(t, &vol->cells, &cells);
	if (pos.blk < READ_ONCE(vol->next_cell))
		WRITE_ONCE(vol->next_cell, pos.blk);
	WRITE_ONCE(vol->cells_full, false);
	return t->err;
}

/* ------------------------------------------------------------------ */
/* What files use                                                     */
/* ------------------------------------------------------------------ */

/* A file is new or gone, or has more or fewer blocks */
int advfs_v5_txn_count(struct v5_txn *t, struct inode *inode, int64_t files,
    int64_t blks)
{
	struct v5_set *set = V5_I(inode)->set;

	if (!files && !blks)
		return t->err;
	if (WARN_ON_ONCE(t->set && t->set != set))
		return advfs_v5_txn_fail(t, -EIO);
	if (!t->set) {
		t->set = set;
		t->set_files = t->set_blks = 0;
		share_cell(t, set->cell);
	}
	t->set_files += files;
	t->set_blks += blks;
	return advfs_v5_quota_charge(t, inode, files, blks);
}

/* What this transaction adds to the use of an id. NULL after an error. */
struct v5_wish *advfs_v5_txn_wish(struct v5_txn *t, struct v5_quota *q,
    uint32_t id)
{
	uint32_t i;

	for (i = 0; i < t->nr_wish; i++)
		if (t->wish[i].q == q && t->wish[i].id == id)
			return &t->wish[i];
	if (WARN_ON_ONCE(i == TXN_WISHES)) {
		advfs_v5_txn_fail(t, -EIO);
		return NULL;
	}
	t->wish[i] = (struct v5_wish){ .q = q, .id = id };
	t->nr_wish++;
	return &t->wish[i];
}

static void txn_book_use(struct v5_txn *t)
{
	const struct v5_set *set = t->set;
	advfs5_fileset_t *f;
	advfs5_cell_t *c;
	uint32_t i;

	if (set && (t->set_files || t->set_blks)) {
		const struct advfs5_cell_owner owner = {
			.file = ADVFS5_DIRECTORY_FILE(set->num),
			.reuse = set->reuse };

		c = advfs_v5_txn_cell(t, set->cell, &owner);
		if (!c)
			return;
		f = (advfs5_fileset_t *)advfs5_cellrec_find(c,
		    ADVFS5_CR_FILESET);
		f->files = ADVFS_W64(ADVFS_R64(f->files) + t->set_files);
		f->blks = ADVFS_W64(ADVFS_R64(f->blks) + t->set_blks);
	}
	for (i = 0; i < t->nr_wish && !t->err; i++)
		if (t->wish[i].files || t->wish[i].blks)
			advfs_v5_quota_book(t, &t->wish[i]);
}

/* ------------------------------------------------------------------ */
/* File numbers                                                       */
/* ------------------------------------------------------------------ */

static struct advfs5_blk_owner dir_owner(const struct v5_set *set)
{
	return (struct advfs5_blk_owner){
		.file = ADVFS5_DIRECTORY_FILE(set->num), .reuse = set->reuse };
}

/* The first number in a block of a file directory */
static uint64_t first_num(const struct v5_sb *vs, uint64_t pos)
{
	uint32_t rem;
	u64 group = div_u64_rem(pos, advfs5_group_blks(vs->blk_size), &rem);

	/* Without the maps of the groups */
	return (pos - group - 1) * advfs5_per_blk(vs->blk_size,
	    sizeof(advfs5_filenum_t));
}

static bool num_free(const advfs5_filenum_t *e, uint64_t num)
{
	return !e->cell && num >= ADVFS5_FILE_FIRST &&
	    ADVFS_R32(e->reuse) != ADVFS5_MAX_REUSE;
}

/* A new number of a file, whose first cell is at an address */
int advfs_v5_new_num(struct v5_txn *t, struct v5_set *set, uint64_t *num,
    uint32_t *reuse, advfs5_filenum_t **entry)
{
	struct v5_sb *vs = V5_SB(t->sb);
	const uint32_t n = advfs5_per_blk(vs->blk_size,
	    sizeof(advfs5_filenum_t));
	const uint64_t next = READ_ONCE(set->next_blk);
	const uint64_t from = next < set->dir_blks ? next : 0;
	struct advfs5_blk_owner owner = dir_owner(set);
	uint64_t pos = from, end = set->dir_blks;
	advfs5_filenum_t *e;
	uint32_t i, nr;

	for (;;) {
		if (!find_room(t, &set->dir, &owner, end, &pos)) {
			if (t->err)
				return t->err;
			if (end == from) {
				t->grow_dir = set;
				return advfs_v5_txn_fail(t, -EAGAIN);
			}
			pos = 0;
			end = from;
			continue;
		}
		owner.magic = ADVFS5_BLK_FILES;
		owner.pos = pos;
		nr = advfs_v5_txn_mark(t);
		e = after_hdr(advfs_v5_txn_map_get(t, &set->dir, &owner));
		if (!e)
			return t->err;
		*num = first_num(vs, pos);
		for (i = 0; i < n; i++) {
			if (!num_free(&e[i], *num + i))
				continue;
			if (txn_own(t, &e[i], sizeof(*e), OWN_FREE)) {
				if (num_free(&e[i], *num + i))
					break;
				advfs_v5_txn_not_free(t);
			}
			if (t->err)
				return t->err;
		}
		if (i < n)
			break;
		/* See take_cell() */
		advfs_v5_txn_unused(t, nr);
		room_wrong(t, &set->dir, &owner);
		pos++;
	}
	WRITE_ONCE(set->next_blk, pos);
	*num += i;
	*reuse = ADVFS_R32(e[i].reuse) + 1;
	*entry = &e[i];
	/* The caller sets the cell. Until then no other number is taken. */
	e[i].reuse = ADVFS_W32(*reuse);
	e[i].cell = ADVFS_W64(~0ULL);
	room_changed(t, &set->dir, &owner);
	return t->err;
}

advfs5_filenum_t *advfs_v5_txn_num(struct v5_txn *t, struct v5_set *set,
    uint64_t num)
{
	struct advfs5_blk_owner owner = dir_owner(set);
	advfs5_filenum_t *e;
	uint32_t i;

	owner.magic = ADVFS5_BLK_FILES;
	owner.pos = advfs5_filenum_blk(V5_SB(t->sb)->blk_size, num, &i);
	e = after_hdr(advfs_v5_txn_map_get(t, &set->dir, &owner));
	return e && txn_own(t, e + i, sizeof(*e), OWN_REST) ? e + i : NULL;
}

/* The counter stays, for the next file with this number */
int advfs_v5_free_num(struct v5_txn *t, struct v5_set *set, uint64_t num)
{
	struct advfs5_blk_owner owner = dir_owner(set);
	advfs5_filenum_t *e = advfs_v5_txn_num(t, set, num);
	uint32_t i;

	if (!e)
		return t->err;
	e->cell = 0;
	owner.magic = ADVFS5_BLK_FILES;
	owner.pos = advfs5_filenum_blk(V5_SB(t->sb)->blk_size, num, &i);
	room_changed(t, &set->dir, &owner);
	if (owner.pos < READ_ONCE(set->next_blk))
		WRITE_ONCE(set->next_blk, owner.pos);
	return t->err;
}

static bool room_free(const struct advfs5_blk_owner *owner, const void *blk,
    uint64_t num, uint32_t i)
{
	if (owner->magic == ADVFS5_BLK_FILES)
		return num_free((const advfs5_filenum_t *)blk + i, num + i);
	return ((const advfs5_cell_t *)blk)[i].kind == ADVFS5_CELL_FREE &&
	    (owner->pos != ADVFS5_FIXED_BLK || i >= ADVFS5_FIXED_COUNT);
}

/* Has this block of the transaction no free cell or number any more? */
static bool room_full(const struct v5_txn *t, uint32_t blk,
    const struct advfs5_blk_owner *owner)
{
	const struct v5_sb *vs = V5_SB(t->sb);
	const bool cells = owner->magic == ADVFS5_BLK_CELLS;
	const size_t size = cells ? sizeof(advfs5_cell_t) :
	    sizeof(advfs5_filenum_t);
	const uint32_t n = cells ? advfs5_cells_per_blk(vs->blk_size) :
	    advfs5_per_blk(vs->blk_size, size);
	const uint64_t num = cells ? 0 : first_num(vs, owner->pos);
	const struct advfs_log5_change *c = &t->c[blk];
	const void *own = after_hdr(t->data[blk]);
	const void *all = c->part ? after_hdr(c->bh->b_data) : own;
	uint32_t i, j, k, first = 0;

	for (k = 0; c->part && k < t->nr_part; k++) {
		if (t->part[k].bh != c->bh)
			continue;
		first = (t->part[k].off - sizeof(advfs5_blk_t)) / size;
		if (room_free(owner, own, num, first))
			return false;
	}
	/* The next one is free most of the time */
	for (j = 0; j < n; j++) {
		i = (first + j) % n;
		if (!room_free(owner, all, num, i))
			continue;
		/* Those of this transaction are not free, see above */
		for (k = 0; c->part && k < t->nr_part; k++)
			if (t->part[k].bh == c->bh && t->part[k].off ==
			    sizeof(advfs5_blk_t) + i * size)
				break;
		if (!c->part || k == t->nr_part)
			return false;
	}
	return true;
}

/* The bits of blocks that got full, or are not any more */
static void txn_book_room(struct v5_txn *t)
{
	const struct v5_sb *vs = V5_SB(t->sb);
	uint32_t i, bit;

	for (i = 0; i < t->nr_room && !t->err; i++) {
		struct v5_map *map = t->room[i].map;
		struct advfs5_blk_owner owner = t->room[i].owner;
		struct buffer_head *bh;
		const void *p;
		bool full, was;
		void *blk;

		blk = advfs_v5_txn_map_get(t, map, &owner);
		if (!blk)
			return;
		full = room_full(t, txn_index(t, blk), &owner);
		div_u64_rem(owner.pos, advfs5_group_blks(vs->blk_size), &bit);
		owner.magic = ADVFS5_BLK_MAP;
		owner.pos -= bit;
		p = advfs_v5_txn_peek(t, map, &owner, &bh);
		if (!p)
			return;
		was = advfs5_bits_next(p, vs->blk_size, bit, true) == bit;
		brelse(bh);
		blk = was == full ? NULL : txn_shared_get(t, map, &owner);
		if (!blk)
			continue;
		advfs5_bits_change(blk, vs->blk_size, bit, 1, full);
		txn_bits_changed(t, blk, bit, 1);
	}
}

/* ------------------------------------------------------------------ */
/* Maps                                                               */
/* ------------------------------------------------------------------ */

static void *map_get(void *ctx, uint64_t addr)
{
	struct txn_map *m = ctx;

	return txn_get(m->t, addr, &m->map->owner);
}

static void *map_alloc(void *ctx, uint64_t *addr)
{
	struct txn_map *m = ctx;
	uint32_t vd = m->m.root ? advfs5_addr_vd(m->m.root) : 0;
	const struct find f = { .want = 1, .look = 1, .tree = true };
	const uint32_t of = advfs5_addr_vd(m->cell);
	/* The cell file of a volume is on it with its tree, so that all of it goes
	 * away with the volume */
	const bool only = m->map == &V5_SB(m->t->sb)->vol[of]->cells;
	uint64_t blk;

	if (only)
		vd = of;
	if (!find_run(m->t, &vd, m->m.root ? advfs5_addr_blk(m->m.root) : 0,
	    &f, only, &blk))
		return NULL;
	m->tree_blks++;
	*addr = advfs5_addr(vd, blk);
	return advfs_v5_init_blk(m->t, *addr, &m->map->owner);
}

static bool map_free(void *ctx, uint64_t addr)
{
	struct txn_map *m = ctx;

	m->tree_blks--;
	return !advfs_v5_free(m->t, advfs5_addr_vd(addr),
	    advfs5_addr_blk(addr), 1, true);
}

static const advfs5_cellrec_t *map_rec(const advfs5_cell_t *c, bool names)
{
	const void *p = advfs5_cellrec_find(c, names ? ADVFS5_CR_INDEX :
	    ADVFS5_CR_EXTENTS);

	if (!p && !names)
		p = advfs5_cellrec_find(c, ADVFS5_CR_ROOT);
	return p ? p - sizeof(advfs5_cellrec_t) : NULL;
}

static const void *peek_at(struct v5_txn *t, uint64_t addr,
    const struct advfs5_blk_owner *owner, struct buffer_head **bh);

/* A block of an index that does not change, until the next one */
static const void *map_look(void *ctx, uint64_t addr)
{
	struct txn_map *m = ctx;

	brelse(m->looked);
	return peek_at(m->t, addr, &m->map->owner, &m->looked);
}

/* The map of a file, to change it. cell is the first one of the file. */
struct txn_map *advfs_v5_txn_map(struct v5_txn *t, struct v5_map *map,
    uint64_t cell, const struct advfs5_cell_owner *owner)
{
	uint32_t blk_size = V5_SB(t->sb)->blk_size, i, room, len = 0;
	const advfs5_cellrec_t *r;
	const advfs5_cell_t *c;
	struct txn_map *m;

	for (i = 0; i < t->nr_map; i++)
		if (t->map[i].map == map)
			return &t->map[i];
	c = advfs_v5_txn_cell(t, cell, owner);
	if (!c)
		return NULL;
	if (WARN_ON_ONCE(t->nr_map == TXN_MAPS)) {
		advfs_v5_txn_fail(t, -EIO);
		return NULL;
	}
	m = &t->map[t->nr_map];
	memset(m, 0, sizeof(*m));
	m->t = t;
	m->map = map;
	m->cell = cell;
	m->owner = *owner;
	r = map_rec(c, map->names);
	if (r) {
		len = ADVFS_R16(r->len) - sizeof(*r);
		if (ADVFS_R16(r->type) != ADVFS5_CR_EXTENTS) {
			const advfs5_root_t *root = (const void *)(r + 1);

			m->here = map->names;
			m->state = root->state;
			m->m.count = ADVFS_R64(root->count);
			m->m.root = ADVFS_R64(root->root);
			m->m.height = root->height;
		} else {
			if (len > sizeof(m->m.list)) {
				txn_corrupt(t, "a list with too many pieces",
				    advfs5_addr_vd(cell),
				    advfs5_addr_blk(cell));
				return NULL;
			}
			memcpy(m->m.list, r + 1, len);
			m->m.count = len / sizeof(advfs5_extent_t) - 1;
		}
		room = ADVFS5_CELL_ROOM - ADVFS_R16(c->used) + len;
	} else {
		room = advfs5_cell_room(c);
	}
	/* Whoever adds something to the cell leaves room for a root. A folder needs
	 * no index. */
	if (room < sizeof(advfs5_root_t) && !map->names) {
		advfs_err(t->sb, "file %llu of fileset %llu has no room for its blocks\n",
		    owner->file, owner->fileset);
		advfs_v5_txn_fail(t, -ENOSPC);
		return NULL;
	}
	m->io.ctx = m;
	m->io.blk_size = blk_size;
	if (!map->names)
		m->io.list_max = min(room / (uint32_t)sizeof(advfs5_extent_t) -
		    1, ADVFS5_LIST_MAX);
	m->io.tree_max = advfs5_tree_max(blk_size);
	m->io.get = map_get;
	m->io.alloc = map_alloc;
	m->io.free = map_free;
	m->io.look = map_look;
	t->nr_map++;
	return m;
}

/* ------------------------------------------------------------------ */
/* Another place for blocks of metadata                               */
/* ------------------------------------------------------------------ */

/* A block to look at it, like advfs_v5_txn_peek() */
static const void *peek_at(struct v5_txn *t, uint64_t addr,
    const struct advfs5_blk_owner *owner, struct buffer_head **bh)
{
	int i;

	*bh = NULL;
	if (t->err)
		return NULL;
	check_cover(t, owner);
	i = txn_find(t, advfs5_addr_vd(addr), advfs5_addr_blk(addr));
	if (i >= 0)
		return txn_found(t, i, addr, owner);
	*bh = advfs_v5_bread(t->sb, addr, owner);
	if (IS_ERR(*bh)) {
		advfs_v5_txn_fail(t, PTR_ERR(*bh));
		*bh = NULL;
		return NULL;
	}
	return (*bh)->b_data;
}

/* The contents of a block of metadata go to one that was allocated. The caller
 * changes what refers to it, and frees the old one. */
int advfs_v5_txn_move_blk(struct v5_txn *t, uint64_t from, uint64_t to,
    const struct advfs5_blk_owner *owner)
{
	const int i = txn_find(t, advfs5_addr_vd(to), advfs5_addr_blk(to));
	const size_t head = sizeof(advfs5_blk_t);
	struct buffer_head *bh;
	const void *old = peek_at(t, from, owner, &bh);
	void *new = NULL;

	if (old)
		new = i < 0 ? advfs_v5_init_blk(t, to, owner) : t->data[i];

	if (new)
		memcpy(new + head, old + head, V5_SB(t->sb)->blk_size - head);
	brelse(bh);
	return t->err;
}

static advfs5_tree_t *tree_head(void *blk)
{
	return blk + sizeof(advfs5_blk_t);
}

/* Go down one level of a tree. The number of the entry with key, or -1. */
static int tree_down(struct txn_map *m, uint64_t addr, uint64_t key,
    struct advfs5_tree_want *want, uint64_t *child)
{
	struct buffer_head *bh;
	const void *blk = peek_at(m->t, addr, &m->map->owner, &bh);
	int entry = -1;

	if (blk && m->map->names) {
		const uint32_t level = want->level;

		if (!advfs5_index_step(blk, key, want, child))
			txn_corrupt(m->t, "a block of an index does not fit",
			    advfs5_addr_vd(addr), advfs5_addr_blk(addr));
		else if (level)
			entry = advfs5_tree_find(blk, key);
	} else if (blk && advfs5_tree_fits(blk, want) != ADVFS5_TREE_OK) {
		txn_corrupt(m->t, "a block of a tree does not fit",
		    advfs5_addr_vd(addr), advfs5_addr_blk(addr));
	} else if (blk && want->level) {
		entry = advfs5_tree_find(blk, key);
		*child = advfs5_tree_child(blk, entry, want);
	}
	brelse(bh);
	return entry;
}

/* The left neighbour of a block of the tree gets another right one */
static void tree_set_right(struct txn_map *m, uint32_t level, uint64_t first,
    uint64_t right)
{
	struct advfs5_tree_want want = { .level = m->m.height - 1,
		.end = ~0ULL };
	uint64_t addr = m->m.root;
	void *blk;

	while (want.level > level && !m->t->err)
		tree_down(m, addr, first - 1, &want, &addr);
	blk = txn_get(m->t, addr, &m->map->owner);
	if (blk && advfs5_tree_fits(blk, &want) != ADVFS5_TREE_OK)
		txn_corrupt(m->t, "a block of a tree does not fit",
		    advfs5_addr_vd(addr), advfs5_addr_blk(addr));
	else if (blk)
		tree_head(blk)->right = ADVFS_W64(right);
}

/*
 * Blocks of the tree that are on volume vd get another place, as far as they are on the
 * way to the piece with *pos. Then *pos is where the next leaf begins, or all ones.
 * moved is set if there was one.
 */
int advfs_v5_map_move_tree(struct txn_map *m, uint32_t vd, uint64_t *pos,
    bool *moved)
{
	struct advfs5_tree_want want = { .level = m->m.height - 1,
		.end = ~0ULL };
	struct v5_txn *t = m->t;
	uint64_t addr = m->m.root, parent = 0, new;
	int entry = 0;

	if (!m->m.height) {
		*pos = ~0ULL;
		return t->err;
	}
	for (;;) {
		struct advfs5_tree_want here = want;
		uint64_t child;
		int next;

		next = tree_down(m, addr, *pos, &want, &child);
		if (t->err)
			return t->err;
		if (advfs5_addr_vd(addr) == vd) {
			if (!map_alloc(m, &new))
				return t->err;
			if (advfs_v5_txn_move_blk(t, addr, new, &m->map->owner))
				return t->err;
			if (parent) {
				void *up = txn_get(t, parent, &m->map->owner);
				advfs5_extent_t *e;

				if (!up)
					return t->err;
				e = (advfs5_extent_t *)(tree_head(up) + 1);
				e[entry].at = ADVFS_W64(new);
			} else {
				m->m.root = new;
			}
			/* Blocks of an index do not know their neighbours */
			if (here.first && !m->map->names)
				tree_set_right(m, here.level, here.first, new);
			if (!map_free(m, addr))
				return t->err;
			addr = new;
			*moved = true;
		}
		if (!here.level) {
			*pos = here.end;
			return t->err;
		}
		parent = addr;
		entry = next;
		addr = child;
	}
}

static int map_state(struct txn_map *m, enum advfs5_map_state state)
{
	switch (state) {
	case ADVFS5_MAP_OK:
		return m->t->err;
	case ADVFS5_MAP_IO:
		return advfs_v5_txn_fail(m->t, -EIO);	/* or what it was before */
	case ADVFS5_MAP_FULL:
		return advfs_v5_txn_fail(m->t, m->map->names ? -ENOSPC : -EFBIG);
	default:
		advfs_corrupt(m->t->sb, "file %llu of fileset %llu: %s\n",
		    m->owner.file, m->owner.fileset,
		    advfs5_map_strstate(state));
		return advfs_v5_txn_fail(m->t, -EUCLEAN);
	}
}

/* See advfs5_map_set(). *x can be in more than one piece for the tree. */
int advfs_v5_map_set(struct txn_map *m, const struct advfs5_extent *x)
{
	if (m->t->err)
		return m->t->err;
	return map_state(m, advfs5_map_set(&m->m, &m->io, x));
}

/* See advfs5_map_move() */
int advfs_v5_map_move(struct txn_map *m, struct advfs5_extent *x, uint64_t to)
{
	if (m->t->err)
		return m->t->err;
	return map_state(m, advfs5_map_move(&m->m, &m->io, x, to));
}

/* The last piece, or one with a length of 0. False after an error. */
bool advfs_v5_map_last(struct txn_map *m, struct advfs5_extent *x)
{
	const advfs5_extent_t *e = m->m.list;
	uint32_t n = m->m.count, blk_size = m->io.blk_size;
	struct advfs5_tree_want want = { .end = ~0ULL };
	uint64_t addr = m->m.root, end;
	const void *blk;

	memset(x, 0, sizeof(*x));
	if (m->t->err || !m->m.count)
		return !m->t->err;
	if (m->m.height) {
		for (want.level = m->m.height - 1;;) {
			blk = map_get(m, addr);
			if (!blk)
				return false;
			if (advfs5_tree_fits(blk, &want) != ADVFS5_TREE_OK)
				goto bad;
			n = ADVFS_R32(((const advfs5_tree_t *)(blk +
			    sizeof(advfs5_blk_t)))->count);
			if (!n)
				goto bad;
			if (!want.level)
				break;
			addr = advfs5_tree_child(blk, n - 1, &want);
		}
		if (!advfs5_tree_piece(blk, blk_size, n - 1, x))
			goto bad;
	} else {
		end = ADVFS_R64(e[n].off);
		if (!advfs5_extent_get(&e[n - 1], end, blk_size, x))
			goto bad;
	}
	return true;
bad:
	map_state(m, ADVFS5_MAP_DAMAGED);
	return false;
}

/* See advfs5_map_cut() */
int advfs_v5_map_cut(struct txn_map *m, uint64_t end,
    struct advfs5_extent *gone)
{
	if (m->t->err)
		return m->t->err;
	return map_state(m, advfs5_map_cut(&m->m, &m->io, end, gone));
}

/* What the library changes of an index is also in the map */
static struct advfs5_index index_of(const struct txn_map *m)
{
	return (struct advfs5_index){ .count = m->m.count, .root = m->m.root,
		.height = m->m.height };
}

static int index_changed(struct txn_map *m, const struct advfs5_index *ix,
    enum advfs5_map_state state)
{
	m->m.count = ix->count;
	m->m.root = ix->root;
	m->m.height = ix->height;
	brelse(m->looked);
	m->looked = NULL;
	return map_state(m, state);
}

/* See advfs5_index_add() */
int advfs_v5_names_add(struct txn_map *m, uint64_t hash, uint64_t blk)
{
	struct advfs5_index ix = index_of(m);

	if (m->t->err)
		return m->t->err;
	m->here = true;
	return index_changed(m, &ix, advfs5_index_add(&ix, &m->io, hash, blk));
}

/* See advfs5_index_remove() */
int advfs_v5_names_remove(struct txn_map *m, uint64_t hash, uint64_t blk)
{
	struct advfs5_index ix = index_of(m);

	if (m->t->err)
		return m->t->err;
	return index_changed(m, &ix, advfs5_index_remove(&ix, &m->io, hash,
	    blk));
}

/* Free blocks of the index, as many as fit in a transaction */
int advfs_v5_names_cut(struct txn_map *m, bool *more)
{
	struct advfs5_index ix = index_of(m);
	enum advfs5_map_state state = ADVFS5_MAP_OK;

	while (ix.height && state == ADVFS5_MAP_OK && !m->t->err &&
	    !advfs_v5_txn_half_full(m->t))
		state = advfs5_index_cut(&ix, &m->io);
	*more = ix.height;
	return index_changed(m, &ix, state);
}

void advfs_v5_names_old(struct txn_map *m)
{
	m->here = true;
	m->state = ADVFS5_INDEX_OLD;
}

bool advfs_v5_names_room(struct txn_map *m)
{
	const advfs5_cell_t *c = advfs_v5_txn_cell(m->t, m->cell, &m->owner);

	return c && advfs5_cell_room(c) >= sizeof(advfs5_root_t);
}

/* Has this transaction made the index, and not only the mark that there is none? */
bool advfs_v5_names_made(const struct v5_txn *t, const struct v5_map *map)
{
	uint32_t i;

	for (i = 0; i < t->nr_map; i++)
		if (t->map[i].map == map)
			return t->map[i].here && !map->here &&
			    t->map[i].state == ADVFS5_INDEX_GOOD;
	return false;
}

/* The index of this folder on the disk changes, and it can be given up if that needs
 * too much */
void advfs_v5_txn_indexed(struct v5_txn *t, struct inode *dir)
{
	t->indexed = dir;
}

/* This folder gets an index, if there is space for it */
void advfs_v5_txn_new_index(struct v5_txn *t, struct inode *dir)
{
	t->new_index = dir;
}

/* After an error of an index that will not be used next time */
void advfs_v5_txn_again(struct v5_txn *t)
{
	t->again = true;
}

/* Nothing has changed, and nothing will. Only for the newest map. */
int advfs_v5_txn_map_forget(struct txn_map *m)
{
	WARN_ON_ONCE(m != &m->t->map[m->t->nr_map - 1]);
	m->t->nr_map--;
	return m->t->err;
}

/* The record of an index stays, also when it has no names any more */
static bool names_write(struct txn_map *m, advfs5_cell_t *c)
{
	advfs5_root_t *root = (advfs5_root_t *)advfs5_cellrec_find(c,
	    ADVFS5_CR_INDEX);

	if (!root) {
		root = advfs5_cellrec_add_behind(c, advfs5_cellrec_next(c, NULL),
		    ADVFS5_CR_INDEX, sizeof(*root));
		if (!root)
			return false;
		((advfs5_cellrec_t *)root - 1)->unknown = ADVFS5_UNKNOWN_READ;
		memset(root, 0, sizeof(*root));
		root->type = ADVFS5_TREE_NAMES;
		root->hash = ADVFS5_HASH_SIPHASH_2_4;
	}
	root->root = ADVFS_W64(m->m.root);
	root->height = m->m.height;
	root->count = ADVFS_W64(m->m.count);
	root->state = m->state;
	return true;
}

/*
 * The last call for a map: write its record into the cell, and the numbers into
 * the record of the file. blks is how many more blocks the file has that are not
 * in its tree. Returns this with those of the tree. Records in the cell can be at
 * another place after that.
 */
int64_t advfs_v5_map_done(struct txn_map *m, int64_t blks)
{
	struct v5_txn *t = m->t;
	advfs5_cell_t *c = advfs_v5_txn_cell(t, m->cell, &m->owner);
	const advfs5_cellrec_t *r;
	uint32_t type = 0, len = 0, i;
	advfs5_file_t *f;
	void *p;

	if (!c)
		return 0;
	if (m->map->names) {
		if (WARN_ON_ONCE(!names_write(m, c)))
			goto bug;
		goto count;
	}
	if (WARN_ON_ONCE(m->done))
		goto bug;
	if (m->m.height) {
		type = ADVFS5_CR_ROOT;
		len = sizeof(advfs5_root_t);
	} else if (m->m.count) {
		type = ADVFS5_CR_EXTENTS;
		len = (m->m.count + 1) * sizeof(advfs5_extent_t);
		m->list = kmemdup(m->m.list, len, GFP_NOFS);
		if (!m->list) {
			advfs_v5_txn_fail(t, -ENOMEM);
			return 0;
		}
	}
	r = map_rec(c, false);
	if (r && (!len || ADVFS_R16(r->type) != type)) {
		advfs5_cellrec_remove(c, r);
		r = NULL;
	}
	if (len) {
		if (r) {
			p = advfs5_cellrec_resize(c, r, len) ?
			    (void *)(r + 1) : NULL;
		} else {
			/* Behind the record of the file, as the last one can go
			 * on in the next cell */
			p = advfs5_cellrec_add_behind(c, advfs5_cellrec_next(c,
			    NULL), type, len);
		}
		if (WARN_ON_ONCE(!p))
			goto bug;
		if (m->m.height) {
			advfs5_root_t *root = p;

			memset(root, 0, sizeof(*root));
			root->root = ADVFS_W64(m->m.root);
			root->height = m->m.height;
			root->type = ADVFS5_TREE_EXTENTS;
			root->count = ADVFS_W64(m->m.count);
		} else {
			for (i = 0; i <= m->m.count; i++)
				((advfs5_extent_t *)p)[i] = m->m.list[i];
		}
	}
count:
	f = (advfs5_file_t *)advfs5_cellrec_find(c, ADVFS5_CR_FILE);
	if (!m->map->names)
		f->extents = ADVFS_W64(m->m.count);
	blks += m->tree_blks;
	m->tree_blks = 0;
	f->blks = ADVFS_W64(ADVFS_R64(f->blks) + blks);
	m->done = true;
	return blks;
bug:
	advfs_v5_txn_fail(t, -EIO);
	return 0;
}

/* What the readers use. The caller holds the lock of the map. */
static void map_install(struct txn_map *m)
{
	kfree(m->map->list);
	m->map->list = m->list;
	m->map->nr = m->m.height ? 0 : m->m.count;
	m->map->height = m->m.height;
	m->map->root = m->m.root;
	m->map->count = m->m.count;
	m->map->here = m->here;
	m->map->state = m->state;
	/* See map_gen() */
	smp_store_release(&m->map->gen, m->map->gen + 1);
	m->list = NULL;
}

/* ------------------------------------------------------------------ */
/* Begin and end                                                      */
/* ------------------------------------------------------------------ */

static struct v5_txn *slot_get(struct v5_slots *s)
{
	uint32_t i;

	down(&s->unused);
	/* There is one, but others look for it too */
	do {
		i = data_race(find_first_zero_bit(s->used, s->nr));
	} while (i >= s->nr || test_and_set_bit_lock(i, s->used));
	return &s->txn[i];
}

static void slot_put(struct v5_txn *t)
{
	struct v5_slots *s = container_of(t - t->slot, struct v5_slots, txn[0]);

	clear_bit_unlock(t->slot, s->used);
	up(&s->unused);
}

enum txn_how {
	TXN_ALONE,
	TXN_SPLIT,	/* alone, but as if others could have a transaction too */
	TXN_BESIDE,
};

/* NULL if the filesystem is read-only. If it owns parts, it first waits for a lock that
 * it did not get the last time. */
static struct v5_txn *txn_begin(struct super_block *sb, enum txn_how how,
    struct ww_mutex *wait)
{
	struct v5_slots *s = READ_ONCE(V5_SB(sb)->slots);
	struct v5_txn *t;
	unsigned int nofs;

	if (!s)
		return NULL;

	/* Freeing memory can need a transaction to delete a file */
	nofs = memalloc_nofs_save();
	t = slot_get(s);
	t->beside = how == TXN_BESIDE;
	if (t->beside)
		down_read(&V5_SB(sb)->txn_sem);
	else
		down_write(&V5_SB(sb)->txn_sem);
	t->nofs = nofs;
	t->err = 0;
	t->data = t->beside ? t->own : s->data;
	if (!t->data[TXN_BLKS])
		t->data[TXN_BLKS] = kvmalloc(V5_SB(sb)->blk_size, GFP_NOFS |
		    __GFP_NORETRY | __GFP_NOWARN);
	if (!t->data[TXN_BLKS])
		t->err = -ENOMEM;
	t->nr = t->nr_free = t->nr_map = t->nr_shared = t->nr_take = 0;
	t->nr_wish = t->nr_part = t->nr_room = t->nr_seen = 0;
	t->nr_checked = 0;
	t->parts_only = t->owns = how != TXN_ALONE;
	t->ending = false;
	t->nr_held = 0;
	t->wait = NULL;
	t->set = NULL;
	t->free = 0;
	t->keep = false;
	t->again = false;
	t->limits = false;
	t->grow_cells = 0;
	memset(t->vol_free, 0, (V5_SB(sb)->sbi.max_vd_index + 1) *
	    sizeof(t->vol_free[0]));
	t->indexed = NULL;
	t->new_index = NULL;
	t->grow_dir = NULL;
	t->grow_quota = NULL;
	t->size = NULL;
	/* Somebody can still have a file open after a forced remount, or can have
	 * waited while a remount failed */
	if (V5_SB(sb)->stopped || V5_SB(sb)->slots != s)
		t->err = -EROFS;
	if (t->owns)
		ww_acquire_init(&t->ctx, &v5_own_class);
	if (wait && !t->err) {
		if (ww_mutex_lock(wait, &t->ctx)) {
			t->wait = wait;
			t->err = -EDEADLK;
		} else {
			t->held[t->nr_held++] = wait;
		}
	}
	return t;
}

/* The block with the fixed cells has a copy, which is always the same */
static int txn_copy_fixed(struct v5_txn *t)
{
	struct v5_sb *vs = V5_SB(t->sb);
	const uint32_t nr = t->nr, nr_part = t->nr_part;
	uint32_t i, k;

	for (i = 0; i < nr; i++) {
		const struct advfs_log5_change *c = &t->c[i];
		struct v5_vol *vol = vs->vol[c->vd];
		advfs5_blk_t *copy;

		if (c->bh->b_blocknr != vol->meta_blk)
			continue;
		if (WARN_ON_ONCE(t->nr == TXN_BLKS))
			return advfs_v5_txn_fail(t, -EIO);
		get_bh(vol->fixed_copy);
		copy = txn_add(t, vol->fixed_copy, c->vd, false);
		if (!copy)
			return t->err;
		memcpy(copy, t->data[i], vs->blk_size);
		copy->addr = ADVFS_W64(advfs5_addr(c->vd, vol->meta_copy));
		t->c[t->nr - 1].part = c->part;
		for (k = 0; c->part && k < nr_part; k++) {
			if (t->part[k].bh != c->bh)
				continue;
			/* The one that is alone has no parts */
			if (t->nr_part == TXN_PARTS)
				return advfs_v5_txn_fail(t, -EAGAIN);
			t->part[t->nr_part] = t->part[k];
			t->part[t->nr_part++].bh = vol->fixed_copy;
		}
	}
	return 0;
}

static int txn_check_cell(struct v5_txn *t, uint32_t blk, uint32_t off)
{
	const advfs5_cell_t *c = (const void *)(t->data[blk] + off);
	enum advfs5_cell_state state;
	uint32_t type;

	if (!t->c[blk].fresh && advfs_log5_same(c, t->c[blk].bh->b_data + off,
	    sizeof(*c)))
		return 0;
	state = advfs5_cell_check(c, V5_SB(t->sb)->blk_size, NULL, &type);
	if (state == ADVFS5_CELL_OK)
		return 0;
	WARN_ONCE(1, "a transaction has made a wrong cell");
	advfs_err(t->sb, "file %llu of fileset %llu is not changed, its cell would be wrong: %s, type of the record: %u\n",
	    ADVFS_R64(c->file), ADVFS_R64(c->fileset),
	    advfs5_cell_strstate(state), type);
	return advfs_v5_txn_fail(t, -EIO);
}

/* What this transaction has changed in cells must be right, or the next one who
 * reads the file finds it damaged. Others in the block were not its business. What it
 * owns is checked before the end, and there only what it has got since. */
static int txn_check_cells(struct v5_txn *t)
{
	const uint32_t n = advfs5_cells_per_blk(V5_SB(t->sb)->blk_size);
	uint32_t i, k;

	for (i = 0; i < t->nr && !t->err; i++) {
		if (ADVFS_R32(((const advfs5_blk_t *)t->data[i])->magic) !=
		    ADVFS5_BLK_CELLS)
			continue;
		for (k = t->nr_checked; k < t->nr_part && !t->err; k++)
			if (t->part[k].bh == t->c[i].bh)
				txn_check_cell(t, i, t->part[k].off);
		for (k = 0; k < n && !t->parts_only && !t->c[i].part &&
		    !t->err; k++)
			txn_check_cell(t, i, sizeof(advfs5_blk_t) +
			    k * sizeof(advfs5_cell_t));
	}
	t->nr_checked = t->nr_part;
	return t->err;
}

/* Bitmap and summary get what the transaction has allocated and freed */
static void txn_book_space(struct v5_txn *t)
{
	uint32_t i;

	for (i = 0; i < t->nr_take && !t->err; i++)
		space_change(t, t->take[i].vd, t->take[i].blk, t->take[i].count,
		    true, t->take[i].tree);
	for (i = 0; i < t->nr_free && !t->err; i++)
		space_change(t, t->f[i].vd, t->f[i].blk, t->f[i].count, false,
		    false);
}

/* For tests: has a block that is for all files other changes than txn_changed() says? */
static void txn_check_parts(struct v5_txn *t)
{
	const uint32_t size = V5_SB(t->sb)->blk_size;
	uint8_t *all = t->data[TXN_BLKS];
	uint32_t i, k;

	for (i = 0; i < t->nr; i++) {
		const struct advfs_log5_change *c = &t->c[i];

		if (!c->part || has_parts(t->data[i]))
			continue;
		data_race(memcpy(all, c->bh->b_data, size));
		for (k = 0; k < t->nr_part; k++)
			if (t->part[k].bh == c->bh)
				memcpy(all + t->part[k].off, t->data[i] +
				    t->part[k].off, t->part[k].len);
		if (memcmp(all + sizeof(advfs5_blk_t), t->data[i] +
		    sizeof(advfs5_blk_t), size - sizeof(advfs5_blk_t))) {
			WARN_ONCE(1, "a change of a block does not get into the log");
			advfs_v5_txn_fail(t, -EIO);
		}
	}
}

/* The bitmap has them, or they are free again */
static void txn_end_takes(struct v5_txn *t)
{
	struct v5_sb *vs = V5_SB(t->sb);
	uint32_t i;

	for (i = 0; i < t->nr_take; i++) {
		const struct txn_take *k = &t->take[i];

		if (t->err)
			count_free(vs, vs->vol[k->vd], k->count);
		busy_add(vs->vol[k->vd], vs->blk_size, k->blk, k->count, false);
	}
}

static void txn_count_free(struct v5_txn *t)
{
	struct v5_sb *vs = V5_SB(t->sb);
	uint32_t vd;

	atomic64_add(t->free, &vs->free);
	for (vd = 1; vd <= vs->sbi.max_vd_index; vd++)
		if (t->vol_free[vd])
			atomic64_add(t->vol_free[vd], &vs->vol[vd]->free);
}

/* The cells that it has taken are free again */
static void txn_undo_cells(struct v5_txn *t)
{
	struct v5_sb *vs = V5_SB(t->sb);
	uint32_t vd;

	for (vd = 1; vd <= vs->sbi.max_vd_index; vd++)
		if (vs->vol[vd])
			WRITE_ONCE(vs->vol[vd]->cells_full, false);
}

static int txn_end(struct v5_txn *t, int err, advfs_v5_done_fn done, void *arg)
{
	struct v5_sb *vs = V5_SB(t->sb);
	uint32_t i;

	if (err)
		advfs_v5_txn_fail(t, err);
	for (i = 0; i < t->nr_map && !t->err; i++)
		if (WARN_ON_ONCE(!t->map[i].done))
			advfs_v5_txn_fail(t, -EIO);
	if (t->parts_only && !t->err)
		txn_check_cells(t);
	/* From here on one after the other */
	mutex_lock(&vs->commit_lock);
	if (!t->err) {
		txn_join_parts(t);
		txn_book_space(t);
		txn_book_use(t);
		txn_book_room(t);
	}
	if (!t->err)
		txn_check_cells(t);
	if (!t->err)
		txn_copy_fixed(t);
	if (!t->err && READ_ONCE(txn_test))
		txn_check_parts(t);
	if (!t->err && (t->nr || t->nr_free)) {
		for (i = 0; i < t->nr; i++) {
			t->c[i].data = t->data[i];
			t->c[i].nr_part = t->nr_part;
		}
		/* Readers of these maps wait until the blocks are changed. No
		 * thread has more than one of them but this. */
		for (i = 0; i < t->nr_map; i++)
			down_write_nested(&t->map[i].map->sem, i);
		err = advfs_log5_commit(&vs->log, t->c, t->nr, t->f,
		    t->nr_free);
		for (i = 0; i < t->nr_map; i++) {
			if (!err)
				map_install(&t->map[i]);
			up_write(&t->map[i].map->sem);
		}
		mutex_unlock(&vs->commit_lock);
		if (err)
			advfs_v5_txn_fail(t, err);
		else
			txn_count_free(t);
		if (!err && t->size)
			*t->size = t->new_size;
		if (!err && done)
			done(arg);
	} else {
		mutex_unlock(&vs->commit_lock);
	}
	err = t->err;
	/* What is in the quotas now is seen before it is no wish any more, see
	 * over_limit() */
	if (t->beside && t->nr_wish)
		smp_mb__before_atomic();
	for (i = 0; t->beside && i < t->nr_wish; i++) {
		atomic64_sub(t->wish[i].told_files, &t->wish[i].q->wish_files);
		atomic64_sub(t->wish[i].told_blks, &t->wish[i].q->wish_blks);
	}
	if (err)
		txn_undo_cells(t);
	txn_end_takes(t);
	for (i = 0; i < t->nr_map; i++)
		kfree(t->map[i].list);
	/* They are in use still */
	for (i = 0; err && i < t->nr_free; i++)
		busy_add(vs->vol[t->f[i].vd], vs->blk_size, t->f[i].blk,
		    t->f[i].count, false);
	while (t->nr)
		txn_drop(t, t->nr - 1);
	while (t->nr_seen)
		brelse(t->seen[--t->nr_seen].bh);
	while (t->nr_held)
		ww_mutex_unlock(t->held[--t->nr_held]);
	if (t->owns)
		ww_acquire_fini(&t->ctx);
	for (i = KEEP_BLKS; i < TXN_BLKS && t->own[i]; i++) {
		kvfree(t->own[i]);
		t->own[i] = NULL;
	}
	i = t->nofs;
	if (t->beside)
		up_read(&vs->txn_sem);
	else
		up_write(&vs->txn_sem);
	slot_put(t);
	memalloc_nofs_restore(i);
	return err;
}

struct super_block *advfs_v5_txn_sb(const struct v5_txn *t)
{
	return t->sb;
}

/* A block of a quota is missing. This transaction is made again with it. */
void advfs_v5_txn_grow_quota(struct v5_txn *t, struct v5_quota *q,
    uint64_t pos)
{
	t->grow_quota = q;
	t->quota_pos = pos;
	advfs_v5_txn_fail(t, -EAGAIN);
}

/* For work that can be divided: the next step belongs in a new transaction */
bool advfs_v5_txn_half_full(const struct v5_txn *t)
{
	return t->nr + t->nr_shared >= TXN_BLKS / 2 ||
	    t->nr_free >= TXN_FREES / 2 || t->nr_take >= TXN_TAKES / 2;
}

/* The size of a file in memory changes when the transaction has worked, before
 * the next one starts. Only one can. */
void advfs_v5_txn_size(struct v5_txn *t, uint64_t *size, uint64_t new_size)
{
	WARN_ON_ONCE(t->size);
	t->size = size;
	t->new_size = new_size;
}

/* ------------------------------------------------------------------ */
/* Growing                                                            */
/* ------------------------------------------------------------------ */

/* Add blocks without contents to the cell file or to a file directory, and end the
 * transaction. The first cell of the file has its size. The blocks are on the volume
 * only, if that is not 0. */
static int grow_file(struct v5_txn *t, struct v5_map *map, uint64_t cell,
    const struct advfs5_cell_owner *owner, uint32_t only, uint32_t magic,
    uint64_t *blks, bool keep)
{
	struct super_block *sb = t->sb;
	struct v5_sb *vs = V5_SB(sb);
	struct advfs5_blk_owner blk = { .file = owner->file,
		.reuse = owner->reuse };
	struct txn_map *m = advfs_v5_txn_map(t, map, cell, owner);
	struct find f = {};
	struct advfs5_extent x = { .vd = only };
	advfs5_cell_t *c;
	advfs5_file_t *rec;
	uint64_t goal = 0;
	uint32_t i;

	t->keep = keep;
	if (!m)
		return txn_end(t, 0, NULL, NULL);
	x.off = *blks;
	if (x.off && !advfs_v5_lookup(sb, map, x.off - 1, &x) &&
	    (x.vd == only || !only))
		goal = x.blk + x.len;
	else
		x.vd = only;
	x.off = *blks;
	x.unwritten = false;
	/* A map needs a block behind it */
	f.want = f.look = clamp_t(uint64_t, x.off / 4, 2, GROW_BLKS);
	x.len = find_run(t, &x.vd, goal, &f, only, &x.blk);
	for (i = 0; i < x.len && !t->err; i++) {
		void *data;

		blk.pos = x.off + i;
		blk.magic = advfs5_is_map(vs->blk_size, blk.pos) ?
		    ADVFS5_BLK_MAP : magic;
		data = advfs_v5_init_blk(t, advfs5_addr(x.vd, x.blk + i), &blk);
		if (data && blk.magic == ADVFS5_BLK_MAP)
			advfs5_bits_change(data, vs->blk_size, 0, 1, true);
	}
	advfs_v5_map_set(m, &x);
	advfs_v5_map_done(m, x.len);
	c = advfs_v5_txn_cell(t, cell, owner);
	if (c) {
		rec = (advfs5_file_t *)advfs5_cellrec_find(c, ADVFS5_CR_FILE);
		rec->size = ADVFS_W64((x.off + x.len) << vs->blk_bits);
		rec->change = ADVFS_W64(ADVFS_R64(rec->change) + 1);
	}
	advfs_v5_txn_size(t, blks, x.off + x.len);
	return txn_end(t, 0, NULL, NULL);
}

/* cells is the volume whose cell file grows, or 0 */
static int txn_grow(struct super_block *sb, uint32_t cells, struct v5_set *set,
    bool keep)
{
	struct advfs5_cell_owner owner = {};
	/* What is used below can change until then, if a volume is removed */
	struct v5_txn *t = txn_begin(sb, TXN_ALONE, NULL);

	if (!t)
		return -EROFS;
	if (cells) {
		struct v5_vol *vol = advfs_v5_vol_in_use(V5_SB(sb), cells);

		/* Then somebody looks for a cell again, on another one */
		if (!vol)
			return txn_end(t, 0, NULL, NULL);
		owner.file = ADVFS5_FIXED_FILE(cells, ADVFS5_FIXED_CELLS);
		return grow_file(t, &vol->cells, advfs5_cell_addr(cells,
		    ADVFS5_FIXED_BLK, ADVFS5_FIXED_CELLS), &owner, cells,
		    ADVFS5_BLK_CELLS, &vol->cell_blks, keep);
	}
	owner.file = ADVFS5_DIRECTORY_FILE(set->num);
	owner.reuse = set->reuse;
	return grow_file(t, &set->dir, set->cell, &owner, 0, ADVFS5_BLK_FILES,
	    &set->dir_blks, keep);
}

/*
 * Tell the device that free blocks of an area need not keep their contents, for runs
 * with least blocks or more from first up to end. They count as busy meanwhile, so no
 * transaction takes them. next is where to go on, and done gets how many they were.
 */
int advfs_v5_trim_area(struct super_block *sb, struct v5_vol *vol, uint64_t area,
    uint32_t first, uint32_t end, uint32_t least, uint32_t *next,
    uint64_t *done)
{
	struct v5_sb *vs = V5_SB(sb);
	const uint64_t start = area * advfs5_group_blks(vs->blk_size);
	const uint32_t shift = vs->blk_bits - SECTOR_SHIFT;
	struct { uint32_t from, len; } run[TRIM_RUNS];
	struct buffer_head *bh;
	uint32_t i, nr = 0;
	struct v5_txn *t;
	const void *map;
	int err = 0;

	/* Whoever finds no free blocks because of this waits for it */
	mutex_lock(&vs->trim_lock);
	t = txn_begin(sb, TXN_ALONE, NULL);
	if (!t) {
		mutex_unlock(&vs->trim_lock);
		return -EROFS;
	}
	map = t->err ? NULL : area_map(t, vol, area, &bh);
	while (map && first < end && nr < TRIM_RUNS) {
		run[nr].from = advfs5_bits_next(map, vs->blk_size, first,
		    false);
		if (run[nr].from >= end) {
			first = end;
			break;
		}
		first = min(end, advfs5_bits_next(map, vs->blk_size,
		    run[nr].from, true));
		run[nr].len = first - run[nr].from;
		if (run[nr].len >= least)
			nr++;
	}
	if (map)
		brelse(bh);
	for (i = 0; i < nr; i++) {
		const struct advfs5_extent x = { .vd = vol->vd,
			.blk = start + run[i].from, .len = run[i].len };

		/* A damaged bitmap must not cost the log too */
		if (!advfs_v5_has_blks(vs, &x)) {
			err = txn_corrupt(t, "the bitmap says it is free",
			    vol->vd, x.blk);
			break;
		}
		busy_add(vol, vs->blk_size, x.blk, x.len, true);
	}
	nr = i;
	WRITE_ONCE(vs->trims, vs->trims + 1);
	err = txn_end(t, err, NULL, NULL);

	for (i = 0; i < nr; i++) {
		if (!err)
			err = blkdev_issue_discard(vol->bdev,
			    (start + run[i].from) << shift,
			    (sector_t)run[i].len << shift, GFP_NOFS);
		if (!err)
			*done += run[i].len;
		busy_add(vol, vs->blk_size, start + run[i].from, run[i].len,
		    false);
	}
	WRITE_ONCE(vs->trims, vs->trims + 1);
	mutex_unlock(&vs->trim_lock);
	*next = first;
	return err;
}

static enum txn_how begin_how(const struct v5_sb *vs, bool beside)
{
	const struct v5_slots *s = READ_ONCE(vs->slots);
	const unsigned int test = READ_ONCE(txn_test);

	if (test == 3 || !s)
		return TXN_ALONE;
	/* Near the reserve it has to be exact how much there is */
	if (beside && (uint64_t)atomic64_read(&vs->free) >
	    advfs_v5_reserved(vs) + (uint64_t)s->nr * BESIDE_ROOM)
		return TXN_BESIDE;
	return test ? TXN_SPLIT : TXN_ALONE;
}

/*
 * Run fn in a transaction, and commit it if fn returns 0 and nothing else has
 * failed. fn can run more than once, each time from the start. done, if it is not
 * NULL, runs when it has worked and before any other transaction can have what this
 * one owns, and changes what is in memory. With beside, others can have transactions
 * meanwhile. Then fn first gets the cells of all files that it works with, and only
 * looks at what belongs to them.
 */
int advfs_v5_run_dir(struct super_block *sb, advfs_v5_txn_fn fn,
    advfs_v5_done_fn done, void *arg, bool beside, struct inode **dir)
{
	struct v5_sb *vs = V5_SB(sb);
	struct v5_set *set;
	struct v5_quota *quota;
	struct v5_txn *t;
	bool keep, again, waited = false, held = false;
	enum txn_how how = begin_how(vs, beside);
	struct ww_mutex *wait = NULL;
	unsigned int tries = 0;
	unsigned int trims;
	uint32_t cells;
	uint64_t pos;
	int err;

	*dir = NULL;
	for (;;) {
		if (advfs_v5_shut_down(sb)) {
			err = -EIO;
			break;
		}
		trims = READ_ONCE(vs->trims);
		t = txn_begin(sb, how, wait);
		if (!t) {
			err = -EROFS;
			break;
		}
		err = fn(t, arg);
		if (!err)
			err = t->err;
		/* Whoever comes next can use it */
		cells = t->grow_cells;
		set = t->grow_dir;
		quota = t->grow_quota;
		pos = t->quota_pos;
		keep = t->keep;
		again = t->err == -EUCLEAN && t->again;
		*dir = t->new_index;
		wait = t->wait;
		err = txn_end(t, err, done, arg);
		/* What it needs can belong to others, or be too much. So only one that
		 * is alone fails, but for these: they are about its own file. */
		if (err && how != TXN_ALONE && err != -EEXIST &&
		    err != -ENODATA && err != -EINTR && err != -ECANCELED) {
			if (err != -EDEADLK || ++tries > MAX_TRIES) {
				how = TXN_ALONE;
				wait = NULL;
			}
			continue;
		}
		if (again)
			err = 0;
		else if (err == -EAGAIN && (cells || set))
			err = txn_grow(sb, cells, set, keep);
		else if (err == -EAGAIN && quota)
			err = advfs_v5_quota_grow(sb, quota, pos, keep);
		else if (err != -ENOSPC)
			break;
		if (err == -ENOSPC && !held && (trims % 2 ||
		    READ_ONCE(vs->trims) != trims)) {
			/* Without the blocks that advfs_v5_trim_area() had */
			mutex_lock(&vs->trim_lock);
			held = true;
			err = 0;
		} else if (err == -ENOSPC && !waited && any_busy(vs)) {
			waited = true;
			err = advfs_log5_reclaim(&vs->log);
		}
		if (err)
			break;
	}
	if (held)
		mutex_unlock(&vs->trim_lock);
	return err;
}

int advfs_v5_run(struct super_block *sb, advfs_v5_txn_fn fn,
    advfs_v5_done_fn done, void *arg)
{
	struct inode *dir;

	return advfs_v5_run_dir(sb, fn, done, arg, false, &dir);
}

int advfs_v5_run_beside(struct super_block *sb, advfs_v5_txn_fn fn,
    advfs_v5_done_fn done, void *arg)
{
	struct inode *dir;

	return advfs_v5_run_dir(sb, fn, done, arg, true, &dir);
}

/* The device can be made read-only after this, so nothing may be left for later */
int advfs_v5_stop(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	int err;

	down_write(&vs->txn_sem);
	err = advfs_log5_quiet(&vs->log);
	if (advfs_v5_shut_down(sb))
		err = 0;
	vs->stopped = !err;
	up_write(&vs->txn_sem);
	return err;
}

int advfs_v5_go_on(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	unsigned int nofs;
	int err;

	nofs = memalloc_nofs_save();
	down_write(&vs->txn_sem);
	err = advfs_log5_go_on(&vs->log);
	if (!err)
		vs->stopped = false;
	up_write(&vs->txn_sem);
	memalloc_nofs_restore(nofs);
	return err;
}

static void slots_free(struct v5_slots *s)
{
	uint32_t i, k;

	if (!s)
		return;
	for (i = 0; i <= TXN_BLKS; i++)
		kvfree(s->data[i]);
	for (i = 0; i < s->nr; i++)
		for (k = 0; k <= TXN_BLKS; k++)
			kvfree(s->txn[i].own[k]);
	for (i = 0; s->own && i < 1U << OWN_BITS; i++)
		ww_mutex_destroy(&s->own[i]);
	kvfree(s->own);
	kvfree(s);
}

int advfs_v5_txn_init(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	struct v5_slots *s;
	uint32_t i, nr;

	if (vs->old_slots) {
		vs->slots = vs->old_slots;
		vs->old_slots = NULL;
		return 0;
	}
	/* No mkfs makes such a log */
	if (advfs_log5_max_blocks(&vs->log) < TXN_BLKS) {
		advfs_err(sb, "the journal is too small to write\n");
		return -EROFS;
	}
	nr = min(vs->blk_size > SZ_16K ? TXN_SLOTS_64K : TXN_SLOTS,
	    2 * num_possible_cpus());
	s = kvzalloc(struct_size(s, txn, nr), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->nr = nr;
	sema_init(&s->unused, nr);
	for (i = 0; i < nr; i++) {
		s->txn[i].sb = sb;
		s->txn[i].slot = i;
	}
	s->own = kvcalloc(1U << OWN_BITS, sizeof(*s->own), GFP_KERNEL);
	for (i = 0; s->own && i < 1U << OWN_BITS; i++)
		ww_mutex_init(&s->own[i], &v5_own_class);
	for (i = 0; s->own && i <= TXN_BLKS; i++) {
		s->data[i] = kvmalloc(vs->blk_size, GFP_KERNEL);
		if (!s->data[i])
			break;
	}
	if (i <= TXN_BLKS) {
		slots_free(s);
		return -ENOMEM;
	}
	vs->slots = s;
	return 0;
}

/* The filesystem did not get writable after all. Somebody who has a handle of a file
 * can wait for a slot now, so they stay for the next try. */
void advfs_v5_txn_retire(struct v5_sb *vs)
{
	down_write(&vs->txn_sem);
	/* Without any, it has failed before advfs_v5_txn_init() */
	if (vs->slots)
		vs->old_slots = vs->slots;
	WRITE_ONCE(vs->slots, NULL);
	up_write(&vs->txn_sem);
}

void advfs_v5_txn_exit(struct v5_sb *vs)
{
	slots_free(vs->slots);
	slots_free(vs->old_slots);
	vs->slots = vs->old_slots = NULL;
}

#ifdef ADVFS_KUNIT_TEST
#include "advfs_v5_txn_kunit.c"
#endif
