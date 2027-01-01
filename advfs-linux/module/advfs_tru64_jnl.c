// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_tru64_jnl.c -- change the metadata of domains written by Tru64 UNIX.
 *
 * There is one transaction at a time in a domain. It works on copies of the
 * pages, which only it can see. At its end the changes go to the buffers, and
 * into the open batch. A batch becomes one record of the log: when it is large
 * enough, after some seconds, or when somebody waits for it. The recovery
 * applies a record as a whole or not at all, so that is true for each
 * transaction too.
 *
 * A changed page is pinned until it is written to its place, and that must not
 * be before its last change is durable in the log. At the time a record is made
 * the open batch becomes empty, so all pinned pages have contents that are
 * durable together with that record. Copies of them are made then, and go to
 * their places after the record. The recovery starts at the oldest record that
 * has a change of a pinned page.
 *
 * That record is never more than half of the log behind the last one: Tru64
 * stops with a panic if it finds more, as it could need the rest for undoing.
 *
 * The caller writes the data of new blocks, and waits for that, before it ends
 * the transaction that makes them part of a file.
 *
 * Blocks that a transaction frees can be used again once that is durable. Until
 * then a crash leaves them in the file that they were in. A transaction that
 * failed has not freed them. If they had metadata, like the pages of a deleted
 * directory, those must not go to their places later. The record that frees the
 * blocks is the first one that does not need them, so they are dropped when it is
 * made. No copy of them is on its way then.
 *
 * Locks: io, then trans. Records are made with both of them. While they are
 * written there can be new transactions, those have only the second one. If
 * too much of the log is in use, trans is kept until it is less.
 */

#include "advfs_tru64.h"
#include "advfs_t64_log.h"
#include <linux/bio.h>
#include <linux/sched/mm.h>

#define GRAIN		8U		/* changes are found in this unit */
#define GRAINS		(ADVFS_PGSZ / GRAIN)
#define MAX_REC		32U		/* pages of the log for a record */
#define MAX_PLACE	64U		/* pages written to their places at once */
#define MAX_PINNED	2048U		/* pages in memory */
#define COMMIT_TIME	(5 * HZ)
/* Words in the log for a page that has changed as a whole */
#define PAGE_WORDS	((u32)(sizeof(advfs_t64_redo_t) + \
			 sizeof(advfs_t64_range_t) + ADVFS_PGSZ) / 4)

/* A page in the open batch, or pinned, or both */
struct t64_dirty {
	struct t64_buf *b;
	struct list_head batch;
	struct list_head pinned;	/* by pin */
	u64 pin;			/* number of the record, in pages since
					 * the mount. 0: not pinned */
	advfs_log_rec_addr_t addr;	/* its address */
	advfs_tag_t set_tag, tag;	/* the file it belongs to */
	u32 page;			/* in that */
	u32 words;			/* in the log, for the open batch */
	DECLARE_BITMAP(changed, GRAINS);
};

/* A page of the transaction */
struct t64_change {
	struct t64_buf *b;
	struct t64_dirty *new;		/* NULL: the buffer has one */
	u8 *shadow;
};

struct t64_io {
	struct completion done;
	atomic_t left;
	blk_status_t status;
};

struct t64_jnl {
	struct super_block *sb;
	struct mutex io;
	struct mutex trans;
	bool failed;

	struct t64_map map;		/* of the log */
	advfs_t64_log_t log;		/* where the next record goes */
	u64 pos;			/* the same, in pages since the mount */
	u32 max_rec;
	u32 id;				/* of the next record */

	struct list_head batch;
	u32 words;			/* for all of it */
	struct list_head runs;		/* what it frees */
	struct list_head pinned;
	u32 nr_pinned;
	struct delayed_work work;

	/* The one transaction */
	struct t64_change c[T64_TXN_PAGES];
	u32 changes, most;
	struct list_head txn_runs;	/* what it frees */
	unsigned int nofs;

	advfs_log_pg_t *rec[MAX_REC];
	u8 *copy[MAX_PLACE];
	struct t64_dirty *place[MAX_PLACE];
	advfs_t64_range_t range[GRAINS / 2];
};

/* Nothing is written any more. What was changed can still be read. */
static int t64_jnl_fail(struct t64_jnl *j, int err)
{
	if (!xchg(&j->failed, true)) {
		advfs_err(j->sb, "writing the log or metadata failed: %d. No further changes until the next mount\n",
		    err);
		advfs_report_error(j->sb, err);
	}
	return -EIO;
}

/* The same without an error. A record that has begun is finished. */
void t64_jnl_shutdown(struct super_block *sb)
{
	struct t64_jnl *j = T64_SB(sb)->jnl;

	if (j)
		WRITE_ONCE(j->failed, true);
}

/* ------------------------------------------------------------------ */
/* I/O                                                                */
/* ------------------------------------------------------------------ */

static void t64_io_put(struct t64_io *io)
{
	if (atomic_dec_and_test(&io->left))
		complete(&io->done);
}

static void t64_io_end(struct bio *bio)
{
	struct t64_io *io = bio->bi_private;

	if (bio->bi_status)
		cmpxchg(&io->status, BLK_STS_OK, bio->bi_status);
	bio_put(bio);
	t64_io_put(io);
}

static void t64_io_begin(struct t64_io *io)
{
	init_completion(&io->done);
	atomic_set(&io->left, 1);
	io->status = BLK_STS_OK;
}

static void t64_io_write(struct t64_io *io, struct t64_vol *vol, u32 blk,
    void *data, blk_opf_t flags)
{
	struct bio *bio = bio_alloc(vol->bdev, 1, REQ_OP_WRITE | REQ_SYNC |
	    REQ_META | flags, GFP_NOFS);

	bio->bi_iter.bi_sector = blk;
	bio->bi_private = io;
	bio->bi_end_io = t64_io_end;
	bio_add_virt_nofail(bio, data, ADVFS_PGSZ);
	atomic_inc(&io->left);
	submit_bio(bio);
}

static int t64_io_wait(struct t64_io *io)
{
	t64_io_put(io);
	wait_for_completion_io(&io->done);
	return blk_status_to_errno(io->status);
}

/* All that was written is durable, except on the volume @but */
static int t64_flush(struct super_block *sb, const struct t64_vol *but)
{
	u32 vd;
	int err = 0;

	for (vd = 1; vd <= T64_MAX_VD && !err; vd++) {
		struct t64_vol *vol = t64_vol(sb, vd);

		if (vol && vol != but)
			err = blkdev_issue_flush(vol->bdev);
	}
	return err;
}

/* ------------------------------------------------------------------ */
/* Records                                                            */
/* ------------------------------------------------------------------ */

static u32 t64_ranges(struct t64_jnl *j, const struct t64_dirty *d)
{
	u32 start, end, n = 0;

	for (start = find_first_bit(d->changed, GRAINS); start < GRAINS;
	    start = find_next_bit(d->changed, GRAINS, end)) {
		end = find_next_zero_bit(d->changed, GRAINS, start);
		j->range[n].off = start * GRAIN;
		j->range[n++].len = (end - start) * GRAIN;
	}
	return n;
}

/* The open batch becomes a record in j->rec. Returns its pages. */
static u32 t64_make_record(struct t64_jnl *j)
{
	u32 i, pages = min(advfs_t64_rec_pages(j->words), j->max_rec);
	const advfs_log_rec_addr_t self = {
		.page = ADVFS_W16(j->log.page),
		.lsn.num = ADVFS_W32(j->log.lsn),
	};
	const struct t64_dirty *first;
	struct t64_dirty *d, *next;
	advfs_t64_rec_t rec;
	bool fits = true;

	for (i = 0; i < pages; i++)
		memset(j->rec[i], 0, ADVFS_PGSZ);
	advfs_t64_rec_begin(&rec, j->rec, pages);
	list_for_each_entry_safe(d, next, &j->batch, batch) {
		u32 n = t64_ranges(j, d);

		fits = fits && advfs_t64_rec_add(&rec, &d->set_tag, &d->tag,
		    d->page, d->b->data, j->range, n);
		bitmap_zero(d->changed, GRAINS);
		d->words = 0;
		list_del_init(&d->batch);
		if (!d->pin) {
			d->pin = j->pos;
			d->addr = self;
			list_add_tail(&d->pinned, &j->pinned);
			j->nr_pinned++;
		}
	}
	/* t64_txn_begin() sees to it */
	if (WARN_ON_ONCE(!fits))
		return 0;
	first = list_first_entry_or_null(&j->pinned, struct t64_dirty, pinned);
	pages = advfs_t64_rec_end(&rec, &j->log, j->id, ADVFS_T64_PASS_DATA,
	    first ? &first->addr : NULL);
	j->pos += pages;
	/* 0 is no number */
	j->id = j->id == S32_MAX ? 1 : j->id + 1;
	j->words = 0;
	return pages;
}

static int t64_write_record(struct t64_jnl *j, u32 page, u32 pages)
{
	struct t64_io io;
	u32 i, vd, blk, count;
	bool perm;
	int err;

	/* What was written before has to be durable: file data that the record
	 * refers to, and pages in their places if the recovery starts later
	 * now. On its own volume the first page of the record sees to that. */
	if (!t64_map_lookup(&j->map, page, &vd, &blk, &count, &perm))
		return -EUCLEAN;
	err = t64_flush(j->sb, t64_vol(j->sb, vd));
	if (err)
		return err;
	t64_io_begin(&io);
	for (i = 0; i < pages; i++) {
		if (!t64_map_lookup(&j->map, (page + i) % j->log.pages, &vd,
		    &blk, &count, &perm)) {
			t64_io_wait(&io);
			return -EUCLEAN;
		}
		t64_io_write(&io, t64_vol(j->sb, vd), blk, j->rec[i],
		    REQ_FUA | (i ? 0 : REQ_PREFLUSH));
	}
	return t64_io_wait(&io);
}

/* Pages of the log that a recovery needs now */
static u32 t64_live(struct t64_jnl *j)
{
	const struct t64_dirty *first = list_first_entry_or_null(&j->pinned,
	    struct t64_dirty, pinned);

	return first ? j->pos - first->pin : 0;
}

static bool t64_too_many(struct t64_jnl *j)
{
	return t64_live(j) > j->log.pages / 4 || j->nr_pinned > MAX_PINNED;
}

/* Copies of the pages that are pinned for the longest time */
static u32 t64_copy_pinned(struct t64_jnl *j)
{
	struct t64_dirty *d;
	u32 n = 0;

	list_for_each_entry(d, &j->pinned, pinned) {
		if (n == MAX_PLACE)
			break;
		memcpy(j->copy[n], d->b->data, ADVFS_PGSZ);
		j->place[n++] = d;
	}
	return n;
}

static int t64_write_copies(struct t64_jnl *j, u32 n)
{
	struct t64_io io;
	u32 i;

	t64_io_begin(&io);
	for (i = 0; i < n; i++)
		t64_io_write(&io, j->place[i]->b->vol, j->place[i]->b->blk,
		    j->copy[i], 0);
	return t64_io_wait(&io);
}

/* The copies are in their places, but the recovery needs their changes until the
 * next record is durable */
static void t64_unpin(struct t64_jnl *j, u32 n)
{
	u32 i;

	for (i = 0; i < n; i++) {
		struct t64_dirty *d = j->place[i];

		list_del_init(&d->pinned);
		j->nr_pinned--;
		d->pin = 0;
		if (!list_empty(&d->batch))
			continue;	/* the next record has it again */
		d->b->dirty = NULL;
		t64_buf_unpin(d->b);
		kfree(d);
	}
}

/* The next record frees the blocks of this page. The reference of the caller goes
 * too. */
void t64_jnl_forget(struct t64_jnl *j, struct t64_buf *b)
{
	struct t64_dirty *d = b->dirty;

	lockdep_assert_held(&j->io);
	lockdep_assert_held(&j->trans);
	if (d) {
		if (!list_empty(&d->batch)) {
			list_del(&d->batch);
			j->words -= d->words;
		}
		if (d->pin) {
			list_del(&d->pinned);
			j->nr_pinned--;
		}
		b->dirty = NULL;
		kfree(d);
	}
	t64_buf_drop(b);
}

/*
 * One step: the open batch becomes durable, and then some pinned pages go to
 * their places if there are too many, or with @all. @last: there is a record in
 * any case. @hold: no transactions during the I/O.
 */
static int t64_step(struct t64_jnl *j, bool all, bool last, bool hold)
{
	u32 page = j->log.page, pages = 0, copies = 0;
	LIST_HEAD(runs);
	int err = 0;

	lockdep_assert_held(&j->io);
	lockdep_assert_held(&j->trans);
	if (READ_ONCE(j->failed))
		return -EIO;
	if (last || !list_empty(&j->batch)) {
		t64_runs_forget(j, &j->runs);
		pages = t64_make_record(j);
		if (!pages)
			return t64_jnl_fail(j, -EUCLEAN);
		list_splice_init(&j->runs, &runs);
	}
	if (all || t64_too_many(j))
		copies = t64_copy_pinned(j);

	if (!hold)
		mutex_unlock(&j->trans);
	if (pages)
		err = t64_write_record(j, page, pages);
	t64_runs_done(&runs, !err);
	if (!err && copies)
		err = t64_write_copies(j, copies);
	if (!hold)
		mutex_lock(&j->trans);
	if (err)
		return t64_jnl_fail(j, err);
	t64_unpin(j, copies);
	return 0;
}

static int t64_commit(struct t64_jnl *j, bool data)
{
	bool flushes;
	int err;

	mutex_lock(&j->io);
	mutex_lock(&j->trans);
	flushes = !list_empty(&j->batch);
	err = t64_step(j, false, false, false);
	/* Without a record nothing has done that */
	if (!err && data && !flushes)
		err = t64_flush(j->sb, NULL);
	/* New transactions could fill the log faster than it gets empty */
	while (!err && t64_too_many(j))
		err = t64_step(j, false, false, true);
	mutex_unlock(&j->trans);
	mutex_unlock(&j->io);
	return err;
}

static void t64_commit_work(struct work_struct *work)
{
	t64_commit(container_of(to_delayed_work(work), struct t64_jnl, work),
	    false);
}

/* All changes until now are durable, and all file data that were written */
int t64_jnl_sync(struct super_block *sb)
{
	return t64_commit(T64_SB(sb)->jnl, true);
}

/* All of them are in their places too, and a recovery has nothing to do */
int t64_jnl_clean(struct super_block *sb)
{
	struct t64_jnl *j = T64_SB(sb)->jnl;
	int err;

	mutex_lock(&j->io);
	mutex_lock(&j->trans);
	do {
		err = t64_step(j, true, false, true);
	} while (!err && !list_empty(&j->pinned));
	if (!err)
		err = t64_step(j, false, true, true);
	mutex_unlock(&j->trans);
	mutex_unlock(&j->io);
	return err;
}

/* ------------------------------------------------------------------ */
/* Transactions                                                       */
/* ------------------------------------------------------------------ */

static void t64_txn_start(struct t64_jnl *j, u32 most, unsigned int nofs)
{
	j->nofs = nofs;
	j->most = most;
	WRITE_ONCE(T64_SB(j->sb)->bufs.writer, current);
}

/*
 * Begin a transaction that changes at most @most pages. It can wait for I/O, so
 * the caller may not have a page locked that the writeback needs.
 */
int t64_txn_begin(struct super_block *sb, u32 most)
{
	struct t64_jnl *j = T64_SB(sb)->jnl;
	unsigned int nofs;
	int err;

	if (WARN_ON_ONCE(most > T64_TXN_PAGES))
		return -EINVAL;
	/* What it needs memory for may not begin another one */
	nofs = memalloc_nofs_save();
	for (;;) {
		mutex_lock(&j->trans);
		if (READ_ONCE(j->failed)) {
			err = -EIO;
			break;
		}
		/* The volume is marked as unmounted, or will be after the end
		 * of the transactions before this one */
		if (sb_rdonly(sb)) {
			err = -EROFS;
			break;
		}
		if (advfs_t64_rec_pages(j->words + most * PAGE_WORDS) <=
		    j->max_rec) {
			t64_txn_start(j, most, nofs);
			return 0;
		}
		mutex_unlock(&j->trans);
		err = t64_commit(j, false);
		if (err) {
			memalloc_nofs_restore(nofs);
			return err;
		}
	}
	mutex_unlock(&j->trans);
	memalloc_nofs_restore(nofs);
	return err;
}

/*
 * Begin a transaction that is alone in its record, and whose changes are in
 * their places before there is another one. Nobody else gets the log until
 * t64_txn_commit_alone() or t64_txn_abort_alone().
 */
int t64_txn_begin_alone(struct super_block *sb, u32 most)
{
	struct t64_jnl *j = T64_SB(sb)->jnl;
	unsigned int nofs;
	int err;

	if (WARN_ON_ONCE(most > T64_TXN_PAGES))
		return -EINVAL;
	nofs = memalloc_nofs_save();
	mutex_lock(&j->io);
	mutex_lock(&j->trans);
	err = sb_rdonly(sb) ? -EROFS : t64_step(j, false, false, true);
	if (!err) {
		t64_txn_start(j, most, nofs);
		return 0;
	}
	mutex_unlock(&j->trans);
	mutex_unlock(&j->io);
	memalloc_nofs_restore(nofs);
	return err;
}

/* The current transaction frees some blocks: @run is in a struct for
 * t64_runs_done() */
void t64_txn_add_run(struct super_block *sb, struct list_head *run)
{
	struct t64_jnl *j = T64_SB(sb)->jnl;

	lockdep_assert_held(&j->trans);
	list_add_tail(run, &j->txn_runs);
}

/*
 * The contents of a page of metadata, for this transaction to change. @page is
 * its number in the file with this tag and tag of the fileset, by which the
 * recovery finds it. The same page can be asked for again.
 */
void *t64_txn_page(struct super_block *sb, struct t64_vol *vol, u32 blk,
    const advfs_tag_t *set_tag, const advfs_tag_t *tag, u32 page)
{
	struct t64_jnl *j = T64_SB(sb)->jnl;
	struct t64_change *c = &j->c[j->changes];
	struct t64_dirty *d;
	struct t64_buf *b;

	lockdep_assert_held(&j->trans);
	b = t64_buf_get(vol, blk);
	if (IS_ERR(b))
		return b;
	if (b->shadow) {
		t64_buf_put(b);		/* c has a reference */
		return b->shadow;
	}
	if (WARN_ON_ONCE(j->changes == j->most)) {
		t64_buf_put(b);
		return ERR_PTR(-EINVAL);
	}
	c->new = NULL;
	if (!b->dirty) {
		d = kzalloc(sizeof(*d), GFP_KERNEL);
		if (!d) {
			t64_buf_put(b);
			return ERR_PTR(-ENOMEM);
		}
		d->b = b;
		INIT_LIST_HEAD(&d->batch);
		INIT_LIST_HEAD(&d->pinned);
		d->set_tag = *set_tag;
		d->tag = *tag;
		d->page = page;
		c->new = d;
	}
	memcpy(c->shadow, b->data, ADVFS_PGSZ);
	c->b = b;
	b->shadow = c->shadow;
	j->changes++;
	return c->shadow;
}

/* It is over. The locks stay. */
static void t64_txn_drop(struct t64_jnl *j)
{
	/* Empty after a commit */
	t64_runs_done(&j->txn_runs, false);
	while (j->changes) {
		struct t64_change *c = &j->c[--j->changes];

		c->b->shadow = NULL;
		kfree(c->new);
		t64_buf_put(c->b);
	}
	WRITE_ONCE(T64_SB(j->sb)->bufs.writer, NULL);
}

static void t64_txn_end(struct t64_jnl *j)
{
	unsigned int nofs = j->nofs;

	t64_txn_drop(j);
	mutex_unlock(&j->trans);
	memalloc_nofs_restore(nofs);
}

/* Nothing has happened */
void t64_txn_abort(struct super_block *sb)
{
	t64_txn_end(T64_SB(sb)->jnl);
}

void t64_txn_abort_alone(struct super_block *sb)
{
	struct t64_jnl *j = T64_SB(sb)->jnl;
	unsigned int nofs = j->nofs;

	t64_txn_drop(j);
	mutex_unlock(&j->trans);
	mutex_unlock(&j->io);
	memalloc_nofs_restore(nofs);
}

static void t64_txn_apply(struct t64_jnl *j, struct t64_change *c)
{
	struct t64_dirty *d = c->new ?: c->b->dirty;
	struct t64_buf *b = c->b;
	bool changed = false;
	u32 i, words;

	for (i = 0; i < GRAINS; i++) {
		if (memcmp(b->data + i * GRAIN, c->shadow + i * GRAIN, GRAIN)) {
			__set_bit(i, d->changed);
			changed = true;
		}
	}
	if (!changed)
		return;
	words = advfs_t64_redo_words(j->range, t64_ranges(j, d));
	j->words += words - d->words;
	d->words = words;
	if (list_empty(&d->batch))
		list_add_tail(&d->batch, &j->batch);
	if (c->new) {
		b->dirty = d;
		t64_buf_pin(b);
		c->new = NULL;
	}
	spin_lock(&b->lock);
	memcpy(b->data, c->shadow, ADVFS_PGSZ);
	spin_unlock(&b->lock);
}

static void t64_txn_apply_all(struct t64_jnl *j)
{
	u32 i;

	lockdep_assert_held(&j->trans);
	for (i = 0; i < j->changes; i++)
		t64_txn_apply(j, &j->c[i]);
	list_splice_tail_init(&j->txn_runs, &j->runs);
}

/* Everybody sees the changes now. They are durable after t64_jnl_sync(). */
void t64_txn_commit(struct super_block *sb)
{
	struct t64_jnl *j = T64_SB(sb)->jnl;

	t64_txn_apply_all(j);
	if (!list_empty(&j->batch))
		queue_delayed_work(advfs_log_wq, &j->work, COMMIT_TIME);
	t64_txn_end(j);
}

/* The changes are durable and in their places, and the next record has a flush.
 * After an error everybody sees them, and nothing is written any more. */
int t64_txn_commit_alone(struct super_block *sb)
{
	struct t64_jnl *j = T64_SB(sb)->jnl;
	unsigned int nofs = j->nofs;
	int err;

	t64_txn_apply_all(j);
	t64_txn_drop(j);
	do {
		err = t64_step(j, true, false, true);
	} while (!err && !list_empty(&j->pinned));
	mutex_unlock(&j->trans);
	mutex_unlock(&j->io);
	memalloc_nofs_restore(nofs);
	return err;
}

/* ------------------------------------------------------------------ */
/* Start and end                                                      */
/* ------------------------------------------------------------------ */

static void t64_jnl_free(struct t64_jnl *j)
{
	u32 i;

	for (i = 0; i < MAX_REC; i++)
		kfree(j->rec[i]);
	for (i = 0; i < MAX_PLACE; i++)
		kfree(j->copy[i]);
	for (i = 0; i < T64_TXN_PAGES; i++)
		kfree(j->c[i].shadow);
	t64_map_free(&j->map);
	kvfree(j);
}

static bool t64_jnl_alloc(struct t64_jnl *j)
{
	u32 i;

	for (i = 0; i < MAX_REC; i++) {
		j->rec[i] = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
		if (!j->rec[i])
			return false;
	}
	for (i = 0; i < MAX_PLACE; i++) {
		j->copy[i] = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
		if (!j->copy[i])
			return false;
	}
	for (i = 0; i < T64_TXN_PAGES; i++) {
		j->c[i].shadow = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
		if (!j->c[i].shadow)
			return false;
	}
	return true;
}

/*
 * The domain gets writable. The pages that the replay has changed go to their
 * places, then a new record says that the ones before it are not needed any
 * more. Until that is durable, the same replay can be done again. @end is what
 * t64_replay() has found.
 *
 * After a crash the log can have newer pages behind its end, with a missing one in
 * between. The record goes to the place of the missing one all the same. The
 * recovery of Tru64 looks for the end with a binary search. It would find that
 * place, and drop all that was written behind it.
 *
 * After an error there is no jnl, or on a remount one that cannot write.
 */
int t64_jnl_start(struct super_block *sb, const struct t64_log_end *end)
{
	struct t64_sb *ts = T64_SB(sb);
	u32 tag = -ts->log_tag, i, vd, blk, count;
	advfs_domain_id_t dmn;
	struct t64_jnl *j;
	bool perm;
	int err;

	BUILD_BUG_ON(sizeof(dmn) != sizeof(ts->domain_id));
	if ((s32)ts->log_tag >= 0)
		return -EUCLEAN;
	j = kvzalloc(sizeof(*j), GFP_KERNEL);
	if (!j)
		return -ENOMEM;
	j->sb = sb;
	mutex_init(&j->io);
	mutex_init(&j->trans);
	INIT_LIST_HEAD(&j->batch);
	INIT_LIST_HEAD(&j->pinned);
	INIT_LIST_HEAD(&j->runs);
	INIT_LIST_HEAD(&j->txn_runs);
	INIT_DELAYED_WORK(&j->work, t64_commit_work);
	err = -ENOMEM;
	if (!t64_jnl_alloc(j))
		goto fail;
	err = t64_load_map(sb, true, tag / T64_RSVD_TAGS, tag % T64_RSVD_TAGS,
	    &j->map);
	if (err)
		goto fail;
	err = -EUCLEAN;
	if (j->map.pages < T64_LOG_MIN_PAGES ||
	    j->map.pages > T64_LOG_MAX_PAGES || end->page >= j->map.pages)
		goto fail;
	for (i = 0; i < j->map.pages; i++) {
		if (!t64_map_lookup(&j->map, i, &vd, &blk, &count, &perm) ||
		    !t64_vol(sb, vd))
			goto fail;
	}
	memcpy(&dmn, ts->domain_id, sizeof(dmn));
	advfs_t64_log_init(&j->log, j->map.pages, &dmn, end->page, end->lsn,
	    &end->last);
	j->max_rec = min(MAX_REC, j->log.pages / 8);
	j->pos = 1;
	j->id = 1;

	for (vd = 1; vd <= T64_MAX_VD; vd++) {
		if (!t64_vol(sb, vd))
			continue;
		err = t64_vol_write_pinned(t64_vol(sb, vd));
		if (err)
			goto fail;
	}
	/* With what t64_start_space() has read. Then the look for a shutdown,
	 * as t64_shutdown() does it the other way round. */
	smp_store_release(&ts->jnl, j);
	smp_mb();
	if (t64_is_shutdown(sb))
		t64_jnl_shutdown(sb);
	err = t64_jnl_clean(sb);
	/* Files that are open can use it already, so then it stays */
	if (!err || sb->s_root)
		return err;
	ts->jnl = NULL;
fail:
	t64_jnl_free(j);
	return err;
}

/* There are no more transactions. The buffers are still needed. @write: false if
 * nothing was changed since the last t64_jnl_clean(). */
int t64_jnl_stop(struct super_block *sb, bool write)
{
	struct t64_jnl *j = T64_SB(sb)->jnl;
	struct t64_dirty *d, *next;
	int err = 0;

	if (!j)
		return 0;
	cancel_delayed_work_sync(&j->work);
	if (write)
		err = t64_jnl_clean(sb);
	t64_runs_done(&j->runs, false);
	/* Only after an error. The buffers stay pinned until they are freed. */
	list_for_each_entry_safe(d, next, &j->batch, batch) {
		d->b->dirty = NULL;
		if (!d->pin)
			kfree(d);
	}
	list_for_each_entry_safe(d, next, &j->pinned, pinned) {
		d->b->dirty = NULL;
		kfree(d);
	}
	T64_SB(sb)->jnl = NULL;
	t64_jnl_free(j);
	return err;
}
