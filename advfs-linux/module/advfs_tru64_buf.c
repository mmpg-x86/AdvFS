// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_tru64_buf.c -- the metadata pages of domains written by Tru64 UNIX.
 *
 * All metadata is in pages of 8 KB, which begin at any block of 512 bytes. A
 * page that was read stays in memory, by the volume and its first block, until
 * the memory is needed for something else. The tree of the volume has one
 * reference to each buffer, and a buffer with only that one can be freed.
 * Pages that the replay of the log or a transaction has changed are pinned: they
 * are newer than what the device has, so they stay until they are written.
 *
 * File data only comes here if a part of the page can be in the log, or belongs
 * to other files. The page cache of the device is not used, so what others have
 * written to that has to be on the device before the mount.
 */

#include "advfs_tru64.h"
#include <linux/bio.h>
#include <linux/shrinker.h>

/* Bits of t64_buf.flags */
#define T64_BUF_READING		0	/* the others wait for this */
#define T64_BUF_ERROR		1	/* not in the tree any more */
#define T64_BUF_USED		2	/* since the shrinker was here */
#define T64_BUF_PINNED		3	/* not in the list, has a reference */

/* Read a page of 8 KB from the device. @buf is from kmalloc(). */
int t64_bdev_read_page(struct block_device *bdev, u32 blk, void *buf)
{
	if ((u64)blk * T64_BLK + ADVFS_PGSZ > bdev_nr_bytes(bdev))
		return -EIO;
	return bdev_rw_virt(bdev, blk, buf, ADVFS_PGSZ, REQ_OP_READ | REQ_META);
}

static void t64_buf_free(struct t64_buf *b)
{
	kfree(b->data);
	kfree_rcu(b, rcu);
}

void t64_buf_put(struct t64_buf *b)
{
	if (refcount_dec_and_test(&b->refs))
		t64_buf_free(b);
}

/* NULL: not in memory. The page can still be on its way from the device. */
static struct t64_buf *t64_buf_find(struct t64_vol *vol, u32 blk)
{
	struct t64_buf *b;

	rcu_read_lock();
	b = xa_load(&vol->bufs, blk);
	if (b && !refcount_inc_not_zero(&b->refs))
		b = NULL;
	rcu_read_unlock();
	return b;
}

static struct t64_buf *t64_buf_wait(struct t64_buf *b)
{
	wait_on_bit(&b->flags, T64_BUF_READING, TASK_UNINTERRUPTIBLE);
	if (test_bit(T64_BUF_ERROR, &b->flags)) {
		t64_buf_put(b);
		return ERR_PTR(-EIO);
	}
	if (!test_bit(T64_BUF_USED, &b->flags))
		set_bit(T64_BUF_USED, &b->flags);
	return b;
}

/* A new buffer in the tree, or the one that somebody else was faster with */
static struct t64_buf *t64_buf_insert(struct t64_vol *vol, u32 blk, bool *new)
{
	struct t64_buf *b, *old;
	int err = 0;

	b = kzalloc(sizeof(*b), GFP_KERNEL);
	if (!b)
		return ERR_PTR(-ENOMEM);
	b->data = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!b->data) {
		kfree(b);
		return ERR_PTR(-ENOMEM);
	}
	b->blk = blk;
	b->vol = vol;
	INIT_LIST_HEAD(&b->lru);
	spin_lock_init(&b->lock);
	refcount_set(&b->refs, 2);	/* the tree and the caller */
	__set_bit(T64_BUF_READING, &b->flags);

	xa_lock(&vol->bufs);
	old = __xa_cmpxchg(&vol->bufs, blk, NULL, b, GFP_KERNEL);
	if (xa_is_err(old))
		err = xa_err(old);
	else if (old)
		/* With the lock, all that is in the tree has a reference */
		refcount_inc(&old->refs);
	xa_unlock(&vol->bufs);
	*new = !old;
	if (!old)
		return b;
	kfree(b->data);
	kfree(b);
	return err ? ERR_PTR(err) : old;
}

/* The first buffer from *blk to @last, NULL if there is none */
struct t64_buf *t64_buf_next(struct t64_vol *vol, u32 *blk, u32 last)
{
	unsigned long at = *blk;
	struct t64_buf *b;

	do {
		rcu_read_lock();
		b = xa_find(&vol->bufs, &at, last, XA_PRESENT);
		/* Else the shrinker has just taken it out */
		if (b && !refcount_inc_not_zero(&b->refs))
			b = NULL;
		else if (!b)
			at = (unsigned long)last + 1;
		rcu_read_unlock();
	} while (!b && at <= last);
	*blk = at;
	return b;
}

/* The page that begins at this block. Give it back with t64_buf_put(). */
struct t64_buf *t64_buf_get(struct t64_vol *vol, u32 blk)
{
	struct t64_buf *b = t64_buf_find(vol, blk);
	struct t64_bufs *all = vol->all_bufs;
	bool new = false;
	int err;

	if (!b)
		b = t64_buf_insert(vol, blk, &new);
	if (IS_ERR(b))
		return b;
	if (!new)
		return t64_buf_wait(b);

	err = t64_bdev_read_page(vol->bdev, blk, b->data);
	if (err) {
		/* The next one tries it again */
		set_bit(T64_BUF_ERROR, &b->flags);
		xa_erase(&vol->bufs, blk);
	} else {
		spin_lock(&all->lock);
		list_add_tail(&b->lru, &all->lru);
		all->count++;
		spin_unlock(&all->lock);
	}
	clear_and_wake_up_bit(T64_BUF_READING, &b->flags);
	if (err) {
		t64_buf_put(b);		/* that of the tree */
		t64_buf_put(b);
		return ERR_PTR(err);
	}
	return b;
}

/* It is newer than what the device has. True if it was not pinned before. */
bool t64_buf_pin(struct t64_buf *b)
{
	struct t64_bufs *all = b->vol->all_bufs;

	if (test_and_set_bit(T64_BUF_PINNED, &b->flags))
		return false;
	refcount_inc(&b->refs);
	spin_lock(&all->lock);
	list_del_init(&b->lru);
	all->count--;
	spin_unlock(&all->lock);
	return true;
}

/* The contents of a page that is pinned, NULL if it is not. For the replay, which
 * is the only one that unpins pages later. */
const u8 *t64_buf_pinned(struct t64_vol *vol, u32 blk)
{
	struct t64_buf *b = t64_buf_find(vol, blk);
	const u8 *data = NULL;

	if (b && test_bit(T64_BUF_PINNED, &b->flags))
		data = b->data;
	if (b)
		t64_buf_put(b);
	return data;
}

/* The device has the same contents again */
void t64_buf_unpin(struct t64_buf *b)
{
	struct t64_bufs *all = b->vol->all_bufs;

	spin_lock(&all->lock);
	clear_bit(T64_BUF_PINNED, &b->flags);
	list_add_tail(&b->lru, &all->lru);
	all->count++;
	spin_unlock(&all->lock);
	t64_buf_put(b);
}

/* Its blocks are free, so nobody looks for it. The caller has a reference, which
 * it gives back with this. */
void t64_buf_drop(struct t64_buf *b)
{
	struct t64_bufs *all = b->vol->all_bufs;
	bool pinned;

	spin_lock(&all->lock);
	pinned = test_and_clear_bit(T64_BUF_PINNED, &b->flags);
	if (!pinned) {
		list_del_init(&b->lru);
		all->count--;
	}
	xa_erase(&b->vol->bufs, b->blk);
	spin_unlock(&all->lock);
	if (pinned)
		t64_buf_put(b);
	t64_buf_put(b);			/* that of the tree */
	t64_buf_put(b);
}

/* For what the replay has changed. The next record of the log has a flush. */
int t64_vol_write_pinned(struct t64_vol *vol)
{
	struct t64_buf *b;
	unsigned long blk = 0;
	int err = 0;

	do {
		/* Even testing the pin needs a live buffer. Take a reference
		 * under the same lock as the shrinker's refcount_dec_if_one().
		 * Drop the lock before I/O or taking the LRU lock in unpin.
		 */
		xa_lock(&vol->bufs);
		b = xa_find(&vol->bufs, &blk, ULONG_MAX, XA_PRESENT);
		if (b)
			refcount_inc(&b->refs);
		xa_unlock(&vol->bufs);
		if (!b)
			break;

		if (test_bit(T64_BUF_PINNED, &b->flags)) {
			err = bdev_rw_virt(vol->bdev, b->blk, b->data,
			    ADVFS_PGSZ, REQ_OP_WRITE | REQ_SYNC | REQ_META);
			if (!err)
				t64_buf_unpin(b);
		}
		t64_buf_put(b);
		if (err)
			return err;
		cond_resched();
	} while (++blk);
	return 0;
}

/* The one with the transaction sees its own changes, others only after its end */
static void t64_buf_read(struct t64_buf *b, u32 off, void *buf, size_t len)
{
	if (READ_ONCE(b->vol->all_bufs->writer) == current && b->shadow) {
		memcpy(buf, b->shadow + off, len);
		return;
	}
	spin_lock(&b->lock);
	memcpy(buf, b->data + off, len);
	spin_unlock(&b->lock);
}

/* A part of a page of metadata */
int t64_page_read(struct t64_vol *vol, u32 blk, u32 off, void *buf, size_t len)
{
	struct t64_buf *b = t64_buf_get(vol, blk);

	if (IS_ERR(b))
		return PTR_ERR(b);
	t64_buf_read(b, off, buf, len);
	t64_buf_put(b);
	return 0;
}

/*
 * A whole page that does not need to stay in memory, like one of the log. @buf
 * is from kmalloc().
 */
int t64_page_copy(struct t64_vol *vol, u32 blk, void *buf)
{
	struct t64_buf *b = t64_buf_find(vol, blk);

	if (!b)
		return t64_bdev_read_page(vol->bdev, blk, buf);
	b = t64_buf_wait(b);
	if (IS_ERR(b))
		return PTR_ERR(b);
	t64_buf_read(b, 0, buf, ADVFS_PGSZ);
	t64_buf_put(b);
	return 0;
}

static unsigned long t64_bufs_count(struct shrinker *shrink,
    struct shrink_control *sc)
{
	const struct t64_bufs *all = shrink->private_data;

	return READ_ONCE(all->count) ?: SHRINK_EMPTY;
}

static unsigned long t64_bufs_scan(struct shrinker *shrink,
    struct shrink_control *sc)
{
	struct t64_bufs *all = shrink->private_data;
	unsigned long n = 0, freed = 0;
	struct t64_buf *b, *next;
	LIST_HEAD(dispose);

	spin_lock(&all->lock);
	while (n < sc->nr_to_scan && !list_empty(&all->lru)) {
		struct xarray *bufs;
		bool idle = false;

		n++;
		b = list_first_entry(&all->lru, struct t64_buf, lru);
		bufs = &b->vol->bufs;
		if (!test_and_clear_bit(T64_BUF_USED, &b->flags)) {
			xa_lock(bufs);
			idle = refcount_dec_if_one(&b->refs);
			if (idle)
				__xa_erase(bufs, b->blk);
			xa_unlock(bufs);
		}
		if (idle) {
			list_move(&b->lru, &dispose);
			all->count--;
			freed++;
		} else {
			list_move_tail(&b->lru, &all->lru);
		}
	}
	spin_unlock(&all->lock);
	list_for_each_entry_safe(b, next, &dispose, lru)
		t64_buf_free(b);
	/* Without this the caller would try forever with an empty list */
	return n ? freed : SHRINK_STOP;
}

/* For all volumes of a domain. t64_bufs_exit() also after an error. */
int t64_bufs_init(struct super_block *sb, struct t64_bufs *all)
{
	spin_lock_init(&all->lock);
	INIT_LIST_HEAD(&all->lru);
	all->shrinker = shrinker_alloc(0, "advfs-tru64:%s", sb->s_id);
	if (!all->shrinker)
		return -ENOMEM;
	all->shrinker->count_objects = t64_bufs_count;
	all->shrinker->scan_objects = t64_bufs_scan;
	all->shrinker->private_data = all;
	shrinker_register(all->shrinker);
	return 0;
}

/* Nobody reads metadata any more */
void t64_bufs_exit(struct t64_bufs *all)
{
	shrinker_free(all->shrinker);
	all->shrinker = NULL;
}

/* The volume is not used any more */
void t64_vol_free_bufs(struct t64_vol *vol)
{
	struct t64_bufs *all = vol->all_bufs;
	struct t64_buf *b;
	unsigned long blk = 0;

	for (;;) {
		bool pinned;

		/* While a domain is mounted, the shrinker can free the others */
		spin_lock(&all->lock);
		b = xa_find(&vol->bufs, &blk, ULONG_MAX, XA_PRESENT);
		if (!b) {
			spin_unlock(&all->lock);
			break;
		}
		pinned = test_bit(T64_BUF_PINNED, &b->flags);
		if (!pinned) {
			list_del_init(&b->lru);
			all->count--;
		}
		xa_erase(&vol->bufs, blk);
		spin_unlock(&all->lock);
		if (pinned)
			t64_buf_put(b);
		t64_buf_put(b);
		cond_resched();
	}
	xa_destroy(&vol->bufs);
}
