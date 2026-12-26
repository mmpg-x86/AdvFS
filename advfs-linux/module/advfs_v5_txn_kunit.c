// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests of what transactions of version 5 do in memory: who owns which part of
 * a block, what of a block has changed, and which blocks are busy. The end of
 * advfs_v5_txn.c includes this file if CONFIG_ADVFS_KUNIT_TEST=y, as nearly all of it is
 * static there. tests/vm/kunit.sh looks at the results.
 */

#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/kthread.h>
#include <linux/prandom.h>

#define TEST_BLK	SZ_4K
#define TEST_VD		1U
#define TEST_SLOTS	2U

/* Parts of the block */
#define PART_LEN	256U
#define PART_A		512U
#define PART_B		1024U
#define PART_C		2048U

/* A filesystem without a disk, with one block that has parts */
struct test_env {
	struct super_block	*sb;
	struct v5_sb		*vs;
	struct v5_slots		*s;
	struct buffer_head	*bh;
	struct v5_vol		vol;

	/* The other transaction needs a thread of its own, as a thread never has two */
	struct completion	took, go, done;
	bool			ok[4];
	int			err[2];
	bool			waits;
};

static void txn_test_exit(void *data)
{
	struct test_env *x = data;

	advfs_v5_free_busy(&x->vol);
	advfs_v5_txn_exit(x->vs);
}

static int txn_test_init(struct kunit *test)
{
	struct test_env *x = kunit_kzalloc(test, sizeof(*x), GFP_KERNEL);
	struct v5_sb *vs = kunit_kzalloc(test, sizeof(*vs), GFP_KERNEL);
	struct v5_slots *s;
	uint32_t i;

	if (!x || !vs)
		return -ENOMEM;
	x->vs = vs;
	x->sb = kunit_kzalloc(test, sizeof(*x->sb), GFP_KERNEL);
	x->bh = kunit_kzalloc(test, sizeof(*x->bh), GFP_KERNEL);
	if (!x->sb || !x->bh)
		return -ENOMEM;
	x->bh->b_bdev = kunit_kzalloc(test, sizeof(*x->bh->b_bdev), GFP_KERNEL);
	x->bh->b_data = kunit_kzalloc(test, TEST_BLK, GFP_KERNEL);
	if (!x->bh->b_bdev || !x->bh->b_data)
		return -ENOMEM;
	x->bh->b_blocknr = 77;
	atomic_set(&x->bh->b_count, 1);
	((advfs5_blk_t *)x->bh->b_data)->magic = ADVFS_W32(ADVFS5_BLK_CELLS);

	x->sb->s_fs_info = &vs->sbi;
	vs->blk_size = TEST_BLK;
	vs->blk_bits = ilog2(TEST_BLK);
	vs->sbi.max_vd_index = TEST_VD;
	init_rwsem(&vs->txn_sem);
	mutex_init(&vs->commit_lock);
	mutex_init(&x->vol.busy_lock);
	xa_init(&x->vol.busy);
	x->vol.vd = TEST_VD;
	x->vol.state = ADVFS5_VOL_IN_USE;
	vs->vol[TEST_VD] = &x->vol;
	init_completion(&x->took);
	init_completion(&x->go);
	init_completion(&x->done);
	test->priv = x;

	s = kvzalloc(struct_size(s, txn, TEST_SLOTS), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->nr = TEST_SLOTS;
	sema_init(&s->unused, TEST_SLOTS);
	for (i = 0; i < TEST_SLOTS; i++) {
		s->txn[i].sb = x->sb;
		s->txn[i].slot = i;
	}
	s->own = kvcalloc(1U << OWN_BITS, sizeof(*s->own), GFP_KERNEL);
	for (i = 0; s->own && i < 1U << OWN_BITS; i++)
		ww_mutex_init(&s->own[i], &v5_own_class);
	x->s = vs->slots = s;
	if (kunit_add_action_or_reset(test, txn_test_exit, x) || !s->own)
		return -ENOMEM;
	if (READ_ONCE(txn_test))
		kunit_skip(test, "the parameter txn_test changes what happens");
	return 0;
}

/* Another transaction. *p is its copy of the block. No KUNIT_ASSERT before test_end(), as
 * that would leave the transaction open. */
static struct v5_txn *test_begin(struct test_env *x, struct ww_mutex *wait,
    uint8_t **p)
{
	struct v5_txn *t = txn_begin(x->sb, TXN_BESIDE, wait);

	*p = NULL;
	if (t && !t->err) {
		get_bh(x->bh);
		*p = txn_copy(t, x->bh, TEST_VD);
	}
	return t;
}

/* It never gets as far as the log. Returns the error that it had before. */
static int test_end(struct v5_txn *t)
{
	const int err = t->err;

	txn_end(t, -EINTR, NULL, NULL);
	return err;
}

static void test_start(struct kunit *test, int (*fn)(void *))
{
	struct test_env *x = test->priv;

	reinit_completion(&x->done);
	if (IS_ERR(kthread_run(fn, x, "advfs-kunit"))) {
		KUNIT_FAIL(test, "no thread");
		complete(&x->took);
		complete(&x->done);
	}
}

/* Beside what the main thread has got so far */
static void test_run(struct kunit *test, int (*fn)(void *))
{
	struct test_env *x = test->priv;

	test_start(test, fn);
	wait_for_completion(&x->done);
}

/* What both have to leave behind: nothing */
static void test_unused(struct kunit *test, const struct test_env *x)
{
	uint32_t i;

	KUNIT_EXPECT_EQ(test, x->s->used[0], 0UL);
	KUNIT_EXPECT_EQ(test, atomic_read(&x->bh->b_count), 1);
	KUNIT_EXPECT_FALSE(test, rwsem_is_locked(&x->vs->txn_sem));
	for (i = 0; i < 1U << OWN_BITS; i++)
		if (ww_mutex_is_locked(&x->s->own[i]))
			break;
	KUNIT_EXPECT_EQ(test, i, 1U << OWN_BITS);
}

/* Something free is only taken if nobody else has it, and without waiting */
static int own_free_thread(void *data)
{
	struct test_env *x = data;
	uint8_t *p;
	struct v5_txn *t = test_begin(x, NULL, &p);

	x->ok[0] = p && txn_own(t, p + PART_A, PART_LEN, OWN_FREE);
	x->err[0] = t->err;
	x->ok[1] = p && txn_own(t, p + PART_C, PART_LEN, OWN_FREE);
	advfs_v5_txn_not_free(t);
	/* It is not written at the end, but nobody else gets it until then */
	x->ok[2] = !t->nr_part && t->nr_held == 1;
	x->err[1] = test_end(t);
	kthread_complete_and_exit(&x->done, 0);
}

static void txn_test_own(struct kunit *test)
{
	struct test_env *x = test->priv;
	struct v5_txn *t;
	uint8_t *p;

	memset(x->bh->b_data + PART_A, 1, PART_LEN);
	memset(x->bh->b_data + PART_B, 1, PART_LEN);
	t = test_begin(x, NULL, &p);
	KUNIT_EXPECT_NOT_NULL(test, p);
	if (!p) {
		test_end(t);
		return;
	}

	/* Somebody has changed the buffer since the block was copied */
	memset(x->bh->b_data + PART_A, 2, PART_LEN);
	memset(x->bh->b_data + PART_B, 2, PART_LEN);
	KUNIT_EXPECT_TRUE(test, txn_own(t, p + PART_A, PART_LEN, OWN_FILE));
	KUNIT_EXPECT_NULL(test, memchr_inv(p + PART_A, 2, PART_LEN));
	KUNIT_EXPECT_NULL(test, memchr_inv(p + PART_B, 1, PART_LEN));
	KUNIT_EXPECT_EQ(test, t->nr_part, 1);
	KUNIT_EXPECT_EQ(test, t->nr_held, 1);

	/* The second time, what it has changed stays */
	memset(p + PART_A, 3, PART_LEN);
	KUNIT_EXPECT_TRUE(test, txn_own(t, p + PART_A, PART_LEN, OWN_FILE));
	KUNIT_EXPECT_NULL(test, memchr_inv(p + PART_A, 3, PART_LEN));
	KUNIT_EXPECT_EQ(test, t->nr_part, 1);
	KUNIT_EXPECT_EQ(test, t->nr_held, 1);

	/* The rest of a file has no lock of its own */
	KUNIT_EXPECT_TRUE(test, txn_own(t, p + PART_B, PART_LEN, OWN_REST));
	KUNIT_EXPECT_NULL(test, memchr_inv(p + PART_B, 2, PART_LEN));
	KUNIT_EXPECT_EQ(test, t->nr_part, 2);
	KUNIT_EXPECT_EQ(test, t->nr_held, 1);

	test_run(test, own_free_thread);
	KUNIT_EXPECT_FALSE(test, x->ok[0]);
	KUNIT_EXPECT_EQ(test, x->err[0], 0);
	KUNIT_EXPECT_TRUE(test, x->ok[1]);
	KUNIT_EXPECT_TRUE(test, x->ok[2]);
	KUNIT_EXPECT_EQ(test, x->err[1], 0);

	/* What needs to be alone is made again alone */
	KUNIT_EXPECT_FALSE(test, advfs_v5_txn_alone(t));
	KUNIT_EXPECT_FALSE(test, txn_own(t, p + PART_C, PART_LEN, OWN_FILE));
	KUNIT_EXPECT_EQ(test, test_end(t), -EAGAIN);

	test_run(test, own_free_thread);
	KUNIT_EXPECT_TRUE(test, x->ok[0]);
	KUNIT_EXPECT_NULL(test, memchr_inv(x->bh->b_data + PART_A, 2, PART_LEN));
	test_unused(test, x);
}

/* The younger one of a deadlock gives up what it has, and gets all of it later */
static int deadlock_thread(void *data)
{
	struct test_env *x = data;
	uint8_t *p;
	struct v5_txn *t = test_begin(x, NULL, &p);
	struct ww_mutex *wait;

	x->ok[0] = p && txn_own(t, p + PART_A, PART_LEN, OWN_FILE);
	complete(&x->took);
	wait_for_completion(&x->go);
	x->ok[1] = p && txn_own(t, p + PART_B, PART_LEN, OWN_FILE);
	wait = t->wait;
	x->waits = wait;
	x->err[0] = test_end(t);

	t = test_begin(x, wait, &p);
	x->ok[2] = p && t->nr_held == 1 && t->held[0] == wait &&
	    txn_own(t, p + PART_B, PART_LEN, OWN_FILE) && t->nr_held == 1;
	x->ok[3] = p && txn_own(t, p + PART_A, PART_LEN, OWN_FILE);
	x->err[1] = test_end(t);
	kthread_complete_and_exit(&x->done, 0);
}

static void txn_test_deadlock(struct kunit *test)
{
	struct test_env *x = test->priv;
	struct v5_txn *t;
	uint8_t *p;
	bool b, a;

	/* The first one is the older one */
	t = test_begin(x, NULL, &p);
	test_start(test, deadlock_thread);
	wait_for_completion(&x->took);
	b = p && txn_own(t, p + PART_B, PART_LEN, OWN_FILE);
	complete(&x->go);
	a = p && txn_own(t, p + PART_A, PART_LEN, OWN_FILE);
	KUNIT_EXPECT_TRUE(test, b);
	KUNIT_EXPECT_TRUE(test, a);
	KUNIT_EXPECT_EQ(test, test_end(t), 0);
	wait_for_completion(&x->done);

	KUNIT_EXPECT_TRUE(test, x->ok[0]);
	KUNIT_EXPECT_FALSE(test, x->ok[1]);
	KUNIT_EXPECT_EQ(test, x->err[0], -EDEADLK);
	KUNIT_EXPECT_TRUE(test, x->waits);
	KUNIT_EXPECT_TRUE(test, x->ok[2]);
	KUNIT_EXPECT_TRUE(test, x->ok[3]);
	KUNIT_EXPECT_EQ(test, x->err[1], 0);
	test_unused(test, x);
}

/* With too many parts it runs alone, where there is no limit */
static void txn_test_parts(struct kunit *test)
{
	struct test_env *x = test->priv;
	struct v5_txn *t;
	uint8_t *p;
	uint32_t i;

	t = test_begin(x, NULL, &p);
	KUNIT_EXPECT_NOT_NULL(test, p);
	if (!p) {
		test_end(t);
		return;
	}
	for (i = 0; i < TXN_PARTS; i++)
		if (!txn_own(t, p + PART_A + 8 * i, 8, OWN_REST))
			break;
	KUNIT_EXPECT_EQ(test, i, TXN_PARTS);
	KUNIT_EXPECT_EQ(test, t->err, 0);
	KUNIT_EXPECT_FALSE(test, txn_own(t, p + PART_A + 8 * i, 8, OWN_REST));
	KUNIT_EXPECT_EQ(test, test_end(t), -EAGAIN);
	test_unused(test, x);
}

/* What txn_changed() tells the log */
static void txn_test_changed(struct kunit *test)
{
	const uint32_t head = sizeof(advfs5_blk_t);
	struct test_env *x = test->priv;
	struct v5_txn *t;
	uint8_t *p;

	t = test_begin(x, NULL, &p);
	KUNIT_EXPECT_NOT_NULL(test, p);
	if (!p) {
		test_end(t);
		return;
	}
	/* The log looks for changes itself */
	txn_changed(t, p + 100, 3);
	KUNIT_EXPECT_EQ(test, t->nr_part, 0);

	t->c[0].part = t->part;
	txn_changed(t, p + 100, 3);
	KUNIT_EXPECT_EQ(test, t->nr_part, 1);
	KUNIT_EXPECT_PTR_EQ(test, t->part[0].bh, (const struct buffer_head *)x->bh);
	KUNIT_EXPECT_EQ(test, t->part[0].off, 96);
	KUNIT_EXPECT_EQ(test, t->part[0].len, 8);
	txn_changed(t, p + 96, 8);
	KUNIT_EXPECT_EQ(test, t->nr_part, 1);
	/* One byte more than that */
	txn_changed(t, p + 96, 9);
	KUNIT_EXPECT_EQ(test, t->nr_part, 2);
	KUNIT_EXPECT_EQ(test, t->part[1].off, 96);
	KUNIT_EXPECT_EQ(test, t->part[1].len, 16);
	/* Bits 63 and 64 are in different words */
	txn_bits_changed(t, p, 63, 2);
	KUNIT_EXPECT_EQ(test, t->nr_part, 3);
	KUNIT_EXPECT_EQ(test, t->part[2].off, head);
	KUNIT_EXPECT_EQ(test, t->part[2].len, 16);
	txn_bits_changed(t, p, 64 * 40, 64);
	KUNIT_EXPECT_EQ(test, t->nr_part, 4);
	KUNIT_EXPECT_EQ(test, t->part[3].off, head + 8 * 40);
	KUNIT_EXPECT_EQ(test, t->part[3].len, 8);
	KUNIT_EXPECT_EQ(test, test_end(t), 0);
	test_unused(test, x);
}

static bool same_busy(struct v5_vol *vol, const unsigned long *model,
    uint32_t bits, uint32_t areas)
{
	uint32_t area, i, nr, all = 0, idle = 0;

	for (area = 0; area < areas; area++) {
		const struct v5_busy *b = xa_load(&vol->busy, area);

		for (i = nr = 0; i < bits; i++) {
			const bool want = test_bit(area * bits + i, model);

			nr += want;
			if (want != (b && test_bit(i, b->bits)))
				return false;
		}
		if (b && b->nr != nr)
			return false;
		idle += b && !nr;
		all += nr;
	}
	/* The memory of one area is kept */
	return vol->nr_busy == all && idle <= 1;
}

/* Random runs get busy and are given back, against a model */
static void txn_test_busy(struct kunit *test)
{
	const uint32_t bits = advfs5_group_blks(TEST_BLK), areas = 3;
	struct test_env *x = test->priv;
	struct rnd_state rnd;
	unsigned long *model;
	uint32_t i;

	model = kunit_kcalloc(test, BITS_TO_LONGS(areas * bits), sizeof(*model),
	    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, model);
	/* A run that has a part of each area */
	busy_add(&x->vol, TEST_BLK, bits - 5, bits + 10, true);
	bitmap_set(model, bits - 5, bits + 10);
	KUNIT_EXPECT_TRUE(test, same_busy(&x->vol, model, bits, areas));
	busy_add(&x->vol, TEST_BLK, bits - 3, bits + 6, false);
	bitmap_clear(model, bits - 3, bits + 6);
	KUNIT_EXPECT_TRUE(test, same_busy(&x->vol, model, bits, areas));

	prandom_seed_state(&rnd, 5);
	for (i = 0; i < 3000; i++) {
		const uint32_t at = prandom_u32_state(&rnd) % (areas * bits);
		const bool add = !test_bit(at, model);
		/* At first more get busy, and later more are given back */
		uint32_t want = 1 + prandom_u32_state(&rnd) %
		    (add == (i < 1500) ? 2 * bits : 50);
		uint32_t end = add ? find_next_bit(model, areas * bits, at) :
		    find_next_zero_bit(model, areas * bits, at);

		want = min(want, end - at);
		busy_add(&x->vol, TEST_BLK, at, want, add);
		if (add)
			bitmap_set(model, at, want);
		else
			bitmap_clear(model, at, want);
		if (i % 100 == 99)
			KUNIT_ASSERT_TRUE_MSG(test, same_busy(&x->vol, model,
			    bits, areas), "after %u changes", i + 1);
		cond_resched();
	}
	for (i = 0; i < areas * bits; i++) {
		if (!test_bit(i, model))
			continue;
		busy_add(&x->vol, TEST_BLK, i, 1, false);
		clear_bit(i, model);
	}
	KUNIT_EXPECT_TRUE(test, same_busy(&x->vol, model, bits, areas));
	KUNIT_EXPECT_EQ(test, x->vol.nr_busy, 0);
}

/* Blocks are only taken if they are neither busy nor in use on the disk */
static void txn_test_take(struct kunit *test)
{
	const uint32_t bits = advfs5_group_blks(TEST_BLK);
	struct test_env *x = test->priv;
	void *map = kunit_kzalloc(test, TEST_BLK, GFP_KERNEL);
	const uint64_t area = 2ULL * bits;

	KUNIT_ASSERT_NOT_NULL(test, map);
	KUNIT_ASSERT_TRUE(test, advfs5_bits_change(map, TEST_BLK, 100, 1, true));
	/* One on each side of the block that is in use */
	KUNIT_EXPECT_TRUE(test, busy_take(&x->vol, TEST_BLK, area + 90, 10, map));
	KUNIT_EXPECT_TRUE(test, busy_take(&x->vol, TEST_BLK, area + 101, 9, map));
	KUNIT_EXPECT_EQ(test, x->vol.nr_busy, 19);
	KUNIT_EXPECT_FALSE(test, busy_take(&x->vol, TEST_BLK, area + 100, 1, map));
	KUNIT_EXPECT_FALSE(test, busy_take(&x->vol, TEST_BLK, area + 80, 11, map));
	KUNIT_EXPECT_FALSE(test, busy_take(&x->vol, TEST_BLK, area + 109, 5, map));
	KUNIT_EXPECT_EQ(test, x->vol.nr_busy, 19);
	/* The same blocks of another area */
	KUNIT_EXPECT_TRUE(test, busy_take(&x->vol, TEST_BLK, 90, 10, map));
	/* The last ones of an area */
	KUNIT_EXPECT_TRUE(test, busy_take(&x->vol, TEST_BLK, area + bits - 7, 7,
	    map));
	busy_add(&x->vol, TEST_BLK, area + 90, 10, false);
	KUNIT_EXPECT_TRUE(test, busy_take(&x->vol, TEST_BLK, area + 80, 20, map));
	KUNIT_EXPECT_EQ(test, x->vol.nr_busy, 9 + 10 + 7 + 20);
}

/* What a transaction adds to a quota is kept once for each user, group or project */
static void txn_test_wish(struct kunit *test)
{
	struct test_env *x = test->priv;
	struct v5_quota *q = kunit_kcalloc(test, 2, sizeof(*q), GFP_KERNEL);
	struct v5_wish *w;
	struct v5_txn *t;
	uint8_t *p;

	KUNIT_ASSERT_NOT_NULL(test, q);
	t = test_begin(x, NULL, &p);
	KUNIT_EXPECT_NOT_NULL(test, t);
	w = advfs_v5_txn_wish(t, &q[0], 1000);
	KUNIT_EXPECT_PTR_EQ(test, advfs_v5_txn_wish(t, &q[0], 1000), w);
	KUNIT_EXPECT_PTR_NE(test, advfs_v5_txn_wish(t, &q[0], 1001), w);
	KUNIT_EXPECT_PTR_NE(test, advfs_v5_txn_wish(t, &q[1], 1000), w);
	KUNIT_EXPECT_EQ(test, t->nr_wish, 3);
	/* What the others were told goes away with the transaction */
	w->told_files = 1;
	w->told_blks = 8;
	atomic64_set(&q[0].wish_files, 3);
	atomic64_set(&q[0].wish_blks, 10);
	KUNIT_EXPECT_EQ(test, test_end(t), 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&q[0].wish_files), 2);
	KUNIT_EXPECT_EQ(test, atomic64_read(&q[0].wish_blks), 2);
	test_unused(test, x);
}

static struct kunit_case txn_test_cases[] = {
	KUNIT_CASE(txn_test_own),
	KUNIT_CASE(txn_test_deadlock),
	KUNIT_CASE(txn_test_parts),
	KUNIT_CASE(txn_test_changed),
	KUNIT_CASE(txn_test_busy),
	KUNIT_CASE(txn_test_take),
	KUNIT_CASE(txn_test_wish),
	{}
};

static struct kunit_suite txn_test_suite = {
	.name = "advfs_v5_txn",
	.init = txn_test_init,
	.test_cases = txn_test_cases,
};

kunit_test_suite(txn_test_suite);
