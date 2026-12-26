// SPDX-License-Identifier: GPL-2.0-only
/*
 * The log of version 5 on a real device, with several threads. A part of the
 * module if it is built with CONFIG_ADVFS_KUNIT_TEST=y. tests/vm/log5.sh has a
 * device for it, whose contents are lost:
 *
 *   insmod advfs.ko log5_test=/dev/nullb0
 *
 * tests/log5sim checks what is on the disk after a power cut, but it has one
 * thread. This test is for what that cannot find: locks, wake-ups, the order of
 * memory accesses, and memory that is freed too early.
 */

#include <kunit/test.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/part_stat.h>
#include <linux/prandom.h>
#include <linux/vmalloc.h>

#include "advfs_internal.h"
#include "advfs_log5.h"

static char *log5_test;
module_param(log5_test, charp, 0444);
MODULE_PARM_DESC(log5_test, "Block device for the KUnit test of the log, which is OVERWRITTEN");

/* The log, and behind it the blocks */
#define LOG_START	SZ_16M
#define LOG_LEN		SZ_4M
#define DATA_START	SZ_32M
#define DATA_LEN	SZ_32M
#define DATA_END	(DATA_START + DATA_LEN)
#define CHUNK		SZ_64K		/* for copies */

#define THREADS		8
#define OPS		3000		/* transactions of a thread */
#define LAST_OPS	32		/* and then of one alone */
#define ROUNDS		2
#define MAX_CHANGES	8		/* blocks in a transaction */

enum { BLK_UNUSED, BLK_META, BLK_DATA };

/* What a block should have. Only the thread that has the block uses it. */
struct test_blk {
	uint8_t		kind;
	uint32_t	reuse;
};

struct log5_test {
	struct kunit		*test;
	struct super_block	*sb;
	struct advfs_sb_info	*sbi;
	struct advfs_volume	*vol;
	struct advfs_log5	*log;
	bool			open;
	uint32_t		size;		/* of a block */
	uint32_t		unit;
	uint32_t		first, nr;	/* the blocks */
	struct test_blk		*blk;
	uint8_t			*want;		/* contents of all blocks */
	uint8_t			*copy;		/* of the log and the blocks */
	uint8_t			*buf;		/* CHUNK bytes */
	uint32_t		seed;
	atomic_t		commits, forces, data;
};

struct worker {
	struct log5_test	*t;
	struct task_struct	*task;
	struct rnd_state	rnd;
	uint32_t		*own;		/* its blocks */
	uint32_t		nr_own;
	uint8_t			*buf[MAX_CHANGES];
	const char		*error;
	uint32_t		ops;		/* that it has done */
	struct completion	end;
};

static struct file *log5_file;		/* log5_test, or NULL */

static const uint8_t test_uuid[16] = "log5 kunit test";

static uint8_t *want_of(struct log5_test *t, uint32_t blk)
{
	return t->want + (size_t)(blk - t->first) * t->size;
}

static struct test_blk *test_blk(struct log5_test *t, uint32_t blk)
{
	return &t->blk[blk - t->first];
}

static struct advfs5_blk_owner owner_of(struct log5_test *t, uint32_t blk)
{
	return (struct advfs5_blk_owner){ .magic = ADVFS5_BLK_CELLS,
		.fileset = 1, .file = blk, .reuse = test_blk(t, blk)->reuse };
}

static int test_rw(struct log5_test *t, uint64_t off, void *buf, size_t len,
    blk_opf_t op)
{
	return bdev_rw_virt(t->vol->bdev, off >> SECTOR_SHIFT, buf, len, op);
}

/* NULL if a block of metadata has the right contents */
static const char *meta_wrong(struct log5_test *t, uint32_t blk,
    const uint8_t *data, bool sealed)
{
	struct advfs5_blk_owner owner = owner_of(t, blk);
	enum advfs5_blk_state state;

	if (sealed) {
		state = advfs5_blk_check(data, t->size, test_uuid,
		    advfs5_addr(1, blk), &owner);
		if (state != ADVFS5_BLK_OK)
			return advfs5_blk_strstate(state);
	}
	return memcmp(data + sizeof(advfs5_blk_t),
	    want_of(t, blk) + sizeof(advfs5_blk_t),
	    t->size - sizeof(advfs5_blk_t)) ? "old or wrong contents" : NULL;
}

/* ------------------------------------------------------------------ */
/* A thread                                                           */
/* ------------------------------------------------------------------ */

static uint32_t rnd(struct worker *w, uint32_t n)
{
	return prandom_u32_state(&w->rnd) % n;
}

/* A block that nobody has, or 0 */
static uint32_t take(struct worker *w)
{
	struct log5_test *t = w->t;
	advfs_blk_t blk;

	if (w->nr_own >= t->nr / THREADS)
		return 0;
	if (advfs_extent_take(t->vol, 1, true, &blk)) {
		if (advfs_log5_reclaim(t->log)) {
			w->error = "reclaim failed";
			return 0;
		}
		if (advfs_extent_take(t->vol, 1, true, &blk))
			return 0;
	}
	if (blk < t->first || blk >= t->first + t->nr ||
	    test_blk(t, blk)->kind != BLK_UNUSED) {
		w->error = "a block that is in use was given out";
		return 0;
	}
	return blk;
}

/* Change a few places */
static void scribble(struct worker *w, uint8_t *data)
{
	uint32_t room = w->t->size - sizeof(advfs5_blk_t);
	uint32_t n = 1 + rnd(w, 4);

	while (n--) {
		uint32_t len = 1 + rnd(w, rnd(w, 8) ? 64 : 1024);
		uint32_t off = rnd(w, room - len);

		prandom_bytes_state(&w->rnd, data + sizeof(advfs5_blk_t) + off,
		    len);
	}
}

/* Only two parts of the change count, and all others are garbage */
static void only_parts(struct worker *w, struct advfs_log5_change *c,
    struct advfs_log5_part *part, uint8_t *data)
{
	const uint32_t n = (w->t->size - sizeof(advfs5_blk_t)) / 8;
	uint8_t *want = want_of(w->t, c->bh->b_blocknr);
	uint32_t i;

	for (i = 0; i < 2; i++) {
		uint32_t len = 1 + rnd(w, 64), at = rnd(w, n - len);

		part[i] = (struct advfs_log5_part){ .bh = c->bh, .len = len * 8,
			.off = sizeof(advfs5_blk_t) + at * 8 };
		prandom_bytes_state(&w->rnd, data + part[i].off, len * 8);
		memcpy(want + part[i].off, data + part[i].off, len * 8);
	}
}

static bool is_changed(const struct advfs_log5_change *c, uint32_t nr,
    uint32_t blk)
{
	while (nr--)
		if (c[nr].bh->b_blocknr == blk)
			return true;
	return false;
}

/* The buffer of a block always has the newest contents */
static void check_buffer(struct worker *w, uint32_t blk)
{
	struct log5_test *t = w->t;
	struct buffer_head *bh = __bread(t->vol->bdev, blk, t->size);

	if (!bh) {
		w->error = "a block cannot be read";
		return;
	}
	lock_buffer(bh);
	if (meta_wrong(t, blk, bh->b_data, false))
		w->error = "a buffer has wrong contents";
	unlock_buffer(bh);
	brelse(bh);
}

/* Contents of files do not go through the log */
static void new_data(struct worker *w)
{
	struct log5_test *t = w->t;
	uint32_t blk = take(w);

	if (!blk)
		return;
	prandom_bytes_state(&w->rnd, w->buf[0], t->size);
	memcpy(want_of(t, blk), w->buf[0], t->size);
	if (test_rw(t, (uint64_t)blk * t->size, w->buf[0], t->size,
	    REQ_OP_WRITE))
		w->error = "a write failed";
	test_blk(t, blk)->kind = BLK_DATA;
	w->own[w->nr_own++] = blk;
	atomic_inc(&t->data);
}

static void transaction(struct worker *w)
{
	struct log5_test *t = w->t;
	struct advfs_log5_change c[MAX_CHANGES];
	struct advfs_log5_part part[2 * MAX_CHANGES] = {};
	struct advfs_log5_free f[2];
	uint32_t nr = 0, nr_free = 0, n, i, blk;

	for (n = rnd(w, MAX_CHANGES - 1); n && w->nr_own; n--) {
		blk = w->own[rnd(w, w->nr_own)];
		if (test_blk(t, blk)->kind != BLK_META ||
		    is_changed(c, nr, blk))
			continue;
		if (!rnd(w, 8))
			check_buffer(w, blk);
		memcpy(w->buf[nr], want_of(t, blk), t->size);
		c[nr] = (struct advfs_log5_change){
			.bh = __bread(t->vol->bdev, blk, t->size) };
		if (!c[nr].bh) {
			w->error = "a block cannot be read";
			break;
		}
		nr++;
	}
	for (n = rnd(w, 3); n && nr < MAX_CHANGES && !w->error; n--) {
		struct advfs5_blk_owner owner;

		blk = take(w);
		if (!blk)
			break;
		test_blk(t, blk)->kind = BLK_META;
		test_blk(t, blk)->reuse++;
		w->own[w->nr_own++] = blk;
		owner = owner_of(t, blk);
		advfs5_blk_init(w->buf[nr], t->size, test_uuid,
		    advfs5_addr(1, blk), &owner);
		c[nr++] = (struct advfs_log5_change){ .fresh = true,
			.bh = __getblk(t->vol->bdev, blk, t->size) };
	}
	/* More often when there are many */
	for (n = 0; n < ARRAY_SIZE(f) && w->nr_own; n++) {
		if (rnd(w, t->nr / THREADS) > w->nr_own)
			continue;
		i = rnd(w, w->nr_own);
		blk = w->own[i];
		if (is_changed(c, nr, blk))
			continue;
		f[nr_free++] = (struct advfs_log5_free){ .vd = 1, .blk = blk,
			.count = 1, .meta = test_blk(t, blk)->kind == BLK_META };
		/* From the commit on another thread can get it */
		test_blk(t, blk)->kind = BLK_UNUSED;
		w->own[i] = w->own[--w->nr_own];
	}
	for (i = 0; i < nr; i++) {
		c[i].vd = 1;
		c[i].data = w->buf[i];
		scribble(w, w->buf[i]);
		if (!c[i].fresh && rnd(w, 2)) {
			only_parts(w, &c[i], &part[2 * i], w->buf[i]);
			c[i].part = part;
			c[i].nr_part = ARRAY_SIZE(part);
			continue;
		}
		memcpy(want_of(t, c[i].bh->b_blocknr), w->buf[i], t->size);
	}
	if (nr + nr_free) {
		if (advfs_log5_commit(t->log, c, nr, f, nr_free))
			w->error = "commit failed";
		atomic_inc(&t->commits);
	}
	for (i = 0; i < nr; i++)
		brelse(c[i].bh);
}

static int worker(void *arg)
{
	struct worker *w = arg;
	struct log5_test *t = w->t;
	uint32_t i;

	for (i = 0; i < OPS && !w->error; i++) {
		if (!rnd(w, 4))
			new_data(w);
		transaction(w);
		if (!rnd(w, 16)) {
			if (advfs_log5_force(t->log))
				w->error = "force failed";
			atomic_inc(&t->forces);
		}
		if (!rnd(w, 512) && advfs_log5_reclaim(t->log))
			w->error = "reclaim failed";
		/* Now and then nothing comes for longer than a batch waits */
		if (!rnd(w, 1024))
			msleep(700);
		w->ops++;
		cond_resched();
	}
	complete(&w->end);
	return 0;
}

/* Give the blocks in use to the threads, and let them run */
static bool run_threads(struct log5_test *t)
{
	struct worker *w = kcalloc(THREADS, sizeof(*w), GFP_KERNEL);
	uint32_t i, j;
	bool ok = true;

	if (!w) {
		KUNIT_FAIL(t->test, "no memory");
		return false;
	}
	for (i = 0; i < THREADS; i++) {
		w[i].t = t;
		init_completion(&w[i].end);
		prandom_seed_state(&w[i].rnd, t->seed++);
		w[i].own = kvcalloc(t->nr, sizeof(*w->own), GFP_KERNEL);
		ok = ok && w[i].own;
		for (j = 0; j < MAX_CHANGES; j++) {
			w[i].buf[j] = kmalloc(t->size, GFP_KERNEL);
			ok = ok && w[i].buf[j];
		}
	}
	for (i = j = 0; ok && i < t->nr; i++)
		if (t->blk[i].kind != BLK_UNUSED) {
			struct worker *to = &w[j++ % THREADS];

			to->own[to->nr_own++] = t->first + i;
		}
	for (i = 0; ok && i < THREADS; i++) {
		w[i].task = kthread_create(worker, &w[i], "log5_test/%u", i);
		if (IS_ERR(w[i].task)) {
			w[i].task = NULL;
			ok = false;
			break;
		}
		get_task_struct(w[i].task);
		wake_up_process(w[i].task);
	}
	if (!ok)
		KUNIT_FAIL(t->test, "the threads cannot start");
	for (i = 0; i < THREADS; i++) {
		if (!w[i].task)
			continue;
		/* A thread that is stopped before its first step never takes
		 * one */
		wait_for_completion(&w[i].end);
		kthread_stop(w[i].task);
		put_task_struct(w[i].task);
		if (w[i].ops != OPS && !w[i].error)
			w[i].error = "it has not done everything";
	}
	/* So that some blocks are not in their place after the last thread */
	for (i = 0; ok && i < LAST_OPS && !w[0].error; i++)
		transaction(&w[0]);
	for (i = 0; i < THREADS; i++) {
		if (w[i].error) {
			KUNIT_FAIL(t->test, "thread %u: %s", i, w[i].error);
			ok = false;
		}
		for (j = 0; j < MAX_CHANGES; j++)
			kfree(w[i].buf[j]);
		kvfree(w[i].own);
	}
	kfree(w);
	return ok;
}

/* ------------------------------------------------------------------ */
/* The disk                                                           */
/* ------------------------------------------------------------------ */

/* An empty log, as mkfs makes it */
static int format_log(struct log5_test *t)
{
	const uint32_t unit = t->unit / ADVFS5_LOG_PGSZ;
	struct advfs5_log_geo g = { .unit = unit, .max_flight = 4,
		.ring = LOG_LEN / ADVFS5_LOG_PGSZ - 2 * unit,
		.max_seg = 224 };
	struct advfs5_log_anchor a = { .generation = 1, .epoch = 1,
		.tail_seq = 1, .durable_seq = 1 };
	struct advfs5_log_seg s = { .seq = 1 };
	struct advfs5_log_build b;
	uint8_t *page[16];
	uint32_t i;
	int err;

	memcpy(g.uuid, test_uuid, sizeof(g.uuid));
	if (!advfs5_log_geo_valid(&g))
		return -EINVAL;
	/* Nothing of the last test */
	memset(t->buf, 0, CHUNK);
	for (i = 0; i < LOG_LEN; i += CHUNK) {
		err = test_rw(t, LOG_START + i, t->buf, CHUNK, REQ_OP_WRITE);
		if (err)
			return err;
	}
	for (i = 0; i < unit; i++)
		page[i] = t->buf + i * ADVFS5_LOG_PGSZ;
	advfs5_log_begin(&b, page, unit);
	if (!advfs5_log_finish(&b, &g, a.epoch, &s))
		return -EINVAL;
	err = test_rw(t, LOG_START + advfs5_log_ring_off(&g, 0), t->buf,
	    s.pages * ADVFS5_LOG_PGSZ, REQ_OP_WRITE);
	for (i = 0; i < 2 && !err; i++) {
		memset(t->buf, 0, ADVFS5_LOG_PGSZ);
		advfs5_log_anchor_fill(t->buf, &g, i, &a);
		err = test_rw(t, LOG_START + advfs5_log_anchor_off(&g, i),
		    t->buf, ADVFS5_LOG_PGSZ, REQ_OP_WRITE);
	}
	return err;
}

/* All that the test writes, into memory or back from there */
static int copy_disk(struct log5_test *t, enum req_op op)
{
	uint32_t at;
	int err = 0;

	for (at = LOG_START; at < DATA_END && !err; at += CHUNK) {
		uint8_t *mem = t->copy + (at - LOG_START);

		if (op == REQ_OP_WRITE)
			memcpy(t->buf, mem, CHUNK);
		err = test_rw(t, at, t->buf, CHUNK, op);
		if (op == REQ_OP_READ)
			memcpy(mem, t->buf, CHUNK);
		cond_resched();
	}
	return err;
}

/* Is the disk as it was when it was copied? */
static bool same_disk(struct log5_test *t)
{
	uint32_t at;

	for (at = LOG_START; at < DATA_END; at += CHUNK) {
		if (test_rw(t, at, t->buf, CHUNK, REQ_OP_READ) ||
		    memcmp(t->buf, t->copy + (at - LOG_START), CHUNK))
			return false;
		cond_resched();
	}
	return true;
}

/* NULL if a block has the contents of the last commit, on the disk or in its
 * buffer */
static const char *block_wrong(struct log5_test *t, uint32_t blk, bool buffer)
{
	struct buffer_head *bh = NULL;
	const uint8_t *data = t->buf;
	const char *why = NULL;

	if (buffer) {
		bh = __bread(t->vol->bdev, blk, t->size);
		if (!bh)
			return "cannot be read";
		data = bh->b_data;
	} else if (test_rw(t, (uint64_t)blk * t->size, t->buf, t->size,
	    REQ_OP_READ)) {
		return "cannot be read";
	}
	if (test_blk(t, blk)->kind == BLK_META)
		why = meta_wrong(t, blk, data, true);
	else if (memcmp(data, want_of(t, blk), t->size))
		why = "contents of a file are overwritten";
	brelse(bh);
	return why;
}

/* How many blocks of metadata are old on the disk? */
static uint32_t count_old(struct log5_test *t)
{
	uint32_t i, old = 0;

	for (i = 0; i < t->nr; i++) {
		if (t->blk[i].kind == BLK_META &&
		    block_wrong(t, t->first + i, false))
			old++;
		cond_resched();
	}
	return old;
}

static bool check_blocks(struct log5_test *t, bool buffers, const char *when)
{
	uint32_t i, bad = 0;

	for (i = 0; i < t->nr; i++) {
		const char *why;

		if (t->blk[i].kind == BLK_UNUSED)
			continue;
		why = block_wrong(t, t->first + i, buffers);
		if (why && !bad++)
			KUNIT_FAIL(t->test, "%s, block %u: %s", when,
			    t->first + i, why);
		cond_resched();
	}
	if (bad)
		KUNIT_FAIL(t->test, "%s, %u blocks are wrong", when, bad);
	return !bad;
}

/* The allocator gets all blocks that are not in use */
static void fill_allocator(struct log5_test *t)
{
	uint32_t i;

	advfs_sbm_destroy_vol(t->vol);
	atomic64_set(&t->vol->free_clusters, 0);
	for (i = 0; i < t->nr; i++)
		if (t->blk[i].kind == BLK_UNUSED)
			advfs_extent_give(t->vol, t->first + i, 1);
}

/* The allocator of the old formats is as good as any for this */
static void give(struct advfs_log5 *l, uint32_t vd, uint64_t blk,
    uint32_t count)
{
	advfs_extent_give(advfs_extent_volume(l->sbi, vd), blk, count);
}

static bool open_log(struct log5_test *t, bool read_only, const char *when)
{
	int err = advfs_log5_open(t->sbi, t->log, test_uuid, t->vol,
	    LOG_START, LOG_LEN, t->unit, t->size, read_only);

	if (err)
		KUNIT_FAIL(t->test, "%s: open failed, error %d", when, err);
	t->log->give = give;
	t->open = !err;
	return !err;
}

static bool close_log(struct log5_test *t, const char *when)
{
	int err = advfs_log5_close(t->log);

	t->open = false;
	if (err)
		KUNIT_FAIL(t->test, "%s: close failed, error %d", when, err);
	return !err;
}

/* ------------------------------------------------------------------ */
/* The test                                                           */
/* ------------------------------------------------------------------ */

static bool one_round(struct log5_test *t)
{
	struct block_device *bdev = t->vol->bdev;
	uint64_t written, flushes, in_use = 0, commits;
	uint32_t i, old;
	int err;

	atomic_set(&t->commits, 0);
	atomic_set(&t->forces, 0);
	atomic_set(&t->data, 0);
	written = part_stat_read(bdev, sectors[STAT_WRITE]);
	flushes = part_stat_read(bdev, ios[STAT_FLUSH]);
	if (!run_threads(t))
		return false;

	/* The disk as after a crash, with nothing under way */
	mutex_lock(&t->log->tail_lock);
	err = advfs_log5_force(t->log);
	if (!err)
		err = copy_disk(t, REQ_OP_READ);
	mutex_unlock(&t->log->tail_lock);
	if (err) {
		KUNIT_FAIL(t->test, "the disk cannot be copied, error %d", err);
		return false;
	}
	written = part_stat_read(bdev, sectors[STAT_WRITE]) - written;
	flushes = part_stat_read(bdev, ios[STAT_FLUSH]) - flushes;
	/* Without any work everything below is right too */
	commits = atomic_read(&t->commits);
	if (commits < THREADS * OPS / 2 || !atomic_read(&t->forces) ||
	    !atomic_read(&t->data)) {
		KUNIT_FAIL(t->test, "the threads have not done enough: %llu commits, %d times fsync, %d blocks of files",
		    commits, atomic_read(&t->forces), atomic_read(&t->data));
		return false;
	}
	written = (written << SECTOR_SHIFT) -
	    (uint64_t)atomic_read(&t->data) * t->size;
	kunit_info(t->test, "%llu commits, %d times fsync: %llu bytes for a commit, and %llu flushes\n",
	    commits, atomic_read(&t->forces), div64_u64(written, commits),
	    flushes);

	if (!close_log(t, "after the threads") ||
	    !check_blocks(t, false, "after the threads"))
		return false;
	for (i = 0; i < t->nr; i++)
		in_use += t->blk[i].kind != BLK_UNUSED;
	KUNIT_EXPECT_EQ_MSG(t->test, atomic64_read(&t->vol->free_clusters),
	    t->nr - in_use, "blocks are lost");
	KUNIT_EXPECT_GT_MSG(t->test, in_use, 0ULL, "no block is in use");

	err = copy_disk(t, REQ_OP_WRITE);
	if (err) {
		KUNIT_FAIL(t->test, "the disk cannot be written, error %d",
		    err);
		return false;
	}
	/* What the cache has is of a later time */
	truncate_inode_pages(bdev->bd_mapping, 0);
	old = count_old(t);
	if (!old) {
		KUNIT_FAIL(t->test, "the disk needs no replay after a crash");
		return false;
	}
	kunit_info(t->test, "%u of %llu blocks need the replay\n", old, in_use);
	if (!open_log(t, true, "read-only after a crash") ||
	    !check_blocks(t, true, "read-only after a crash") ||
	    !close_log(t, "read-only after a crash"))
		return false;
	if (!same_disk(t)) {
		KUNIT_FAIL(t->test, "a read-only open has changed the disk");
		return false;
	}
	if (!open_log(t, false, "after a crash") ||
	    !check_blocks(t, false, "after a crash") ||
	    !check_blocks(t, true, "after a crash"))
		return false;
	fill_allocator(t);
	return true;
}

static void log5_threads(struct kunit *test, uint32_t size, uint32_t unit)
{
	struct log5_test *t = test->priv;
	int i, err;

	t->size = size;
	t->unit = unit;
	t->first = DATA_START / size;
	t->nr = DATA_LEN / size;
	t->sbi->blk_bits = ilog2(size);
	t->vol->total_clusters = DATA_END / size;
	err = set_blocksize(t->vol->bdev_file, size);
	if (err == -EINVAL && size > PAGE_SIZE)
		kunit_skip(test, "the kernel has no blocks of %u bytes", size);
	KUNIT_ASSERT_EQ(test, err, 0);
	err = format_log(t);
	KUNIT_ASSERT_EQ(test, err, 0);
	fill_allocator(t);

	if (!open_log(t, false, "new log"))
		return;
	for (i = 0; i < ROUNDS; i++)
		if (!one_round(t))
			return;
	if (close_log(t, "at the end") && open_log(t, false, "clean log"))
		check_blocks(t, false, "clean log");
}

static void advfs_test_log5_4k(struct kunit *test)
{
	log5_threads(test, SZ_4K, SZ_4K);
}

static void advfs_test_log5_16k(struct kunit *test)
{
	log5_threads(test, SZ_16K, SZ_16K);
}

static int log5_test_init(struct kunit *test)
{
	struct log5_test *t;

	if (!log5_file)
		kunit_skip(test, "no device in the parameter log5_test");

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	test->priv = t;
	t->test = test;
	t->seed = 1;
	t->sb = kunit_kzalloc(test, sizeof(*t->sb), GFP_KERNEL);
	t->sbi = kunit_kzalloc(test, sizeof(*t->sbi), GFP_KERNEL);
	t->vol = kunit_kzalloc(test, sizeof(*t->vol), GFP_KERNEL);
	t->log = kunit_kzalloc(test, sizeof(*t->log), GFP_KERNEL);
	t->buf = kunit_kmalloc(test, CHUNK, GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, t->sb && t->sbi && t->vol && t->log && t->buf);
	t->want = vmalloc(DATA_LEN);
	t->copy = vmalloc(DATA_END - LOG_START);
	t->blk = vcalloc(DATA_LEN / SZ_4K, sizeof(*t->blk));
	KUNIT_ASSERT_TRUE(test, t->want && t->copy && t->blk);

	/* As much of a mounted filesystem as the log needs */
	strscpy(t->sb->s_id, "log5_test", sizeof(t->sb->s_id));
	t->sb->s_fs_info = t->sbi;
	t->sbi->sb = t->sb;
	t->sbi->vols = t->vol;
	t->sbi->max_vd_index = 1;
	init_rwsem(&t->sbi->bdev_sem);
	t->vol->vd_index = 1;
	t->vol->state = ADVFS_VDS_ACTIVE;
	t->vol->kern_ctx.sb = t->sb;
	mutex_init(&t->vol->sbm_lock);
	t->vol->sbm_tree = RB_ROOT;
	t->vol->sbm_addr_tree = RB_ROOT;
	init_waitqueue_head(&t->vol->trim_wait);

	t->vol->bdev_file = log5_file;
	t->vol->bdev = file_bdev(log5_file);
	KUNIT_ASSERT_GE(test, bdev_nr_bytes(t->vol->bdev), DATA_END);
	return 0;
}

static void log5_test_exit(struct kunit *test)
{
	struct log5_test *t = test->priv;

	if (!t)
		return;
	if (t->open)
		advfs_log5_close(t->log);
	if (t->vol)
		advfs_sbm_destroy_vol(t->vol);
	vfree(t->blk);
	vfree(t->copy);
	vfree(t->want);
}

/* The tests are in a kernel thread, which can have another root directory */
static int log5_suite_init(struct kunit_suite *suite)
{
	struct file *file;

	if (!log5_test)
		return 0;
	file = bdev_file_open_by_path(log5_test, BLK_OPEN_READ | BLK_OPEN_WRITE,
	    &log5_file, NULL);
	if (IS_ERR(file))
		return PTR_ERR(file);
	log5_file = file;
	return 0;
}

static void log5_suite_exit(struct kunit_suite *suite)
{
	if (log5_file)
		bdev_fput(log5_file);
	log5_file = NULL;
}

static struct kunit_case log5_test_cases[] = {
	KUNIT_CASE_SLOW(advfs_test_log5_4k),
	KUNIT_CASE_SLOW(advfs_test_log5_16k),
	{}
};

static struct kunit_suite log5_test_suite = {
	.name = "advfs_log5",
	.suite_init = log5_suite_init,
	.suite_exit = log5_suite_exit,
	.init = log5_test_init,
	.exit = log5_test_exit,
	.test_cases = log5_test_cases,
};

kunit_test_suite(log5_test_suite);
