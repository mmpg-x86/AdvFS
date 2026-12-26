// SPDX-License-Identifier: GPL-2.0-only
/*
 * module5.c -- the log of the module for the simulator: the functions of log5.h
 * with advfs_log5.c, and those of the kernel that it needs, see kernel5.h
 */
#include <ucontext.h>

#include "kernel5.h"

/* It has the same names for something else */
#undef GRAIN
#undef MAX_LIVE
#define PLACE_BLOCKS	3U
#define FIRST_BYTE	0U
#define log5_poll	module_poll
#define log5_place	module_place
#define log5_read	module_read
#define log5_begin	module_begin
/* A new epoch forgets the segments before it, so what a replay has written must be
 * durable on each volume. The flush in front of the first segment would hide that. */
#include "advfs5_run.h"
#define advfs5_run_after(...)	\
	do {							\
		CHECK(io_all_placed() ||			\
		    !"blocks of a replay are not durable");	\
		advfs5_run_after(__VA_ARGS__);			\
	} while (0)
#include "advfs_log5.c"
#undef advfs5_run_after
#undef log5_poll
#undef log5_place
#undef log5_read
#undef log5_begin

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define __SANITIZE_ADDRESS__ 1
#endif
#endif
#ifdef __SANITIZE_ADDRESS__
#include <sanitizer/common_interface_defs.h>
#else
#define __sanitizer_start_switch_fiber(a, b, c)	((void)(a))
#define __sanitizer_finish_switch_fiber(a, b, c)	((void)(a))
#endif

uint32_t max_live;			/* the module does not ask */

/* ------------------------------------------------------------------ */
/* Memory                                                             */
/* ------------------------------------------------------------------ */

struct mem {
	struct list_head list;
	uint64_t pad[2];
	uint8_t data[];
};
static LIST_HEAD(mems);

static int alloc_fails;			/* after that many, 0: never */
static int read_fails;			/* two in a row, the same */
static bool read_failed;

static bool no_memory(int gfp)
{
	return (gfp & GFP_KERNEL) && alloc_fails && --alloc_fails == 0;
}

void *shim_alloc(size_t len, int gfp)
{
	struct mem *m;

	CHECK((gfp & GFP_KERNEL) || (gfp & __GFP_NOFAIL));
	if (no_memory(gfp))
		return NULL;
	m = calloc(1, sizeof(*m) + len);

	list_add(&m->list, &mems);
	return m->data;
}

void *shim_alloc_dirty(size_t len, int gfp)
{
	void *p = shim_alloc(len, gfp);

	return p ? memset(p, 0xAA, len) : NULL;
}

void shim_free(const void *p)
{
	struct mem *m;

	if (!p)
		return;
	m = container_of(p, struct mem, data);
	list_del(&m->list);
	free(m);
}

/* ------------------------------------------------------------------ */
/* Threads                                                            */
/* ------------------------------------------------------------------ */

/* 0 is the simulator with its transactions, the others are for work and for
 * programs that wait in fsync */
#define THREADS		6
#define STACK		(256 * 1024)

static struct thread {
	ucontext_t ctx;
	void *stack;
	bool used;
	struct delayed_work *work;	/* NULL: fsync */
	struct log5 *log;
	void *fake;			/* for the address sanitizer */
	const void *bottom;
	size_t size;
} threads[THREADS];
static int now, last;			/* the one that runs, and before */
static bool is_dead;			/* there was a crash */
static uint32_t io_time;		/* writes need longer with more */
static int idle;			/* times that nobody could go on */
static struct delayed_work *works[4];
static int nr_works;
static uint64_t tail_work_seq;		/* next one when it began the last time */

static void fsync_thread(struct log5 *l);
static void bios_poll(void);
static void reader(void);
static void reset_all(void);

int shim_thread(void)
{
	return now;
}

static void switch_to(int n)
{
	int from = now;

	if (n == from)
		return;
	last = from;
	now = n;
	__sanitizer_start_switch_fiber(from == 0 || threads[from].used ?
	    &threads[from].fake : NULL, threads[n].bottom, threads[n].size);
	swapcontext(&threads[from].ctx, &threads[n].ctx);
	__sanitizer_finish_switch_fiber(threads[from].fake,
	    &threads[last].bottom, &threads[last].size);
	if (is_dead && now == 0) {
		reset_all();
		sim_crashed();
	}
}

void log5_abandon(void)
{
	if (now == 0) {
		reset_all();
		return;
	}
	is_dead = true;
	switch_to(0);
	abort();
}

static void note_work(const struct delayed_work *work);
static void give(struct advfs_log5 *k, uint32_t vd, uint64_t blk,
    uint32_t count);

static void thread_main(void)
{
	struct thread *t = &threads[now];

	__sanitizer_finish_switch_fiber(NULL, &threads[last].bottom,
	    &threads[last].size);
	if (t->work) {
		note_work(t->work);
		t->work->work.fn(&t->work->work);
		t->work->running = false;
	} else {
		fsync_thread(t->log);
	}
	idle = 0;
	t->used = false;
	switch_to(0);
	abort();
}

static bool thread_start(struct delayed_work *work, struct log5 *l)
{
	struct thread *t;
	int i;

	for (i = 1; i < THREADS && threads[i].used; i++)
		;
	if (i == THREADS)
		return false;
	t = &threads[i];
	if (!t->stack)
		t->stack = malloc(STACK);
	t->used = true;
	t->work = work;
	t->log = l;
	t->fake = NULL;
	t->bottom = t->stack;
	t->size = STACK;
	getcontext(&t->ctx);
	t->ctx.uc_stack.ss_sp = t->stack;
	t->ctx.uc_stack.ss_size = STACK;
	t->ctx.uc_link = NULL;
	makecontext(&t->ctx, thread_main, 0);
	return true;
}

/* The timers of the work that is queued */
static void timers(void)
{
	int i;

	for (i = 0; i < nr_works; i++) {
		struct delayed_work *w = works[i];
		uint32_t n = w->delay == 0 ? 2 : w->delay < HZ ? 60 : 400;

		if (!w->pending || w->running || rnd(n))
			continue;
		if (!thread_start(w, NULL))
			return;
		w->pending = false;
		w->running = true;
	}
}

/* Another thread goes on, or this one */
static void run_other(void)
{
	int n[THREADS], i, k = 0;

	timers();
	for (i = 0; i < THREADS; i++)
		if (i == 0 || threads[i].used)
			n[k++] = i;
	switch_to(n[rnd(k)]);
}

void shim_preempt(void)
{
	idle = 0;
	if (rnd(io_time) == 0)
		io_progress();
	bios_poll();
	reader();
	if (rnd(3) == 0)
		run_other();
}

void shim_block(void)
{
	if (rnd(3) == 0 && io_progress())
		idle = 0;
	bios_poll();
	reader();
	/* All threads can wait for a while, but not without end */
	CHECK(++idle < 100000 || !"all threads wait");
	run_other();
}

void shim_init_work(struct delayed_work *w, void (*fn)(struct work_struct *))
{
	*w = (struct delayed_work){ .work.fn = fn };
	CHECK(nr_works < 4);
	works[nr_works++] = w;
}

void queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *w,
    long delay)
{
	(void)wq;
	if (!w->pending)
		w->delay = delay;
	w->pending = true;
}

void mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *w,
    long delay)
{
	(void)wq;
	w->delay = delay;
	w->pending = true;
}

void cancel_delayed_work_sync(struct delayed_work *w)
{
	w->pending = false;
	while (w->running)
		shim_block();
	w->pending = false;
}

/* ------------------------------------------------------------------ */
/* Block layer                                                        */
/* ------------------------------------------------------------------ */

static struct {
	struct bio *bio;
	int id;
	bool fails;
	uint8_t *copy;
} bios[1024];
static int nr_bios;
static int io_fails;			/* the write after that many, and some of
					 * those behind it. 0: none */
static bool has_failed;			/* one has */
static struct buffer_head bufs[NBLK];
static uint8_t buf_mem[NBLK][BLKSZ];
static struct block_device bdevs[2] = { { .vd = 1 }, { .vd = 2 } };
static struct super_block the_sb = { .s_id = "sim" };
static struct advfs_sb_info the_sbi = { .sb = &the_sb,
	.vols = { { .bdev = &bdevs[0] }, { .bdev = &bdevs[1] } } };
static struct log5 *mounted;
static struct advfs5_log_geo the_geo;	/* of the last mount */

static struct block_device *blk_bdev(int b)
{
	return &bdevs[BLK_VD(b) - 1];
}

/* The number of a block on its volume, and back */
static uint64_t blk_nr(int b)
{
	return (BLK_OFF(&the_geo, b) - blk_bdev(b)->base) / BLKSZ;
}

static int blk_index(const struct block_device *bdev, uint64_t blk)
{
	const uint64_t at = bdev->base + blk * BLKSZ;
	const uint64_t first = BLK_OFF(&the_geo, 0);

	CHECK(at >= first && blk < bdev->bytes / BLKSZ);
	return (at - first) / BLKSZ;
}

struct bio *bio_alloc(struct block_device *bdev, uint32_t max, blk_opf_t op,
    int gfp)
{
	struct bio *bio = shim_alloc(struct_size(bio, v, max), __GFP_NOFAIL);

	(void)gfp;
	bio->bi_bdev = bdev;
	bio->op = op;
	bio->max = max;
	return bio;
}

void bio_add(struct bio *bio, const void *data, uint32_t len)
{
	CHECK(bio->n < bio->max);
	bio->v[bio->n].data = data;
	bio->v[bio->n++].len = len;
}

static uint8_t *bio_copy(const struct bio *bio, size_t *len)
{
	uint8_t *p;
	uint32_t i;

	*len = 0;
	for (i = 0; i < bio->n; i++)
		*len += bio->v[i].len;
	p = malloc(*len);
	*len = 0;
	for (i = 0; i < bio->n; i++) {
		memcpy(p + *len, bio->v[i].data, bio->v[i].len);
		*len += bio->v[i].len;
	}
	return p;
}

static int io_flags(blk_opf_t op)
{
	return (op & REQ_FUA ? IO_FUA : 0) |
	    (op & REQ_PREFLUSH ? IO_PREFLUSH : 0);
}

static bool write_fails(void)
{
	if (!io_fails || (io_fails > 1 && --io_fails > 1) || rnd(2))
		return false;
	trace("a write fails\n");
	has_failed = true;
	return true;
}

void submit_bio(struct bio *bio)
{
	size_t len;

	shim_preempt();
	CHECK((bio->op & REQ_OP_WRITE) && nr_bios < 1024);
	bios[nr_bios].copy = bio_copy(bio, &len);
	bios[nr_bios].bio = bio;
	bios[nr_bios].id = -1;
	bios[nr_bios].fails = write_fails();
	nr_bios++;
	/* It can be on the disk all the same */
	if (!bios[nr_bios - 1].fails || rnd(2)) {
		/* A crash can be in there */
		bios[nr_bios - 1].id = io_write(bio->bi_bdev->base +
		    (bio->bi_iter.bi_sector << SECTOR_SHIFT), bios[nr_bios - 1].copy, len,
		    io_flags(bio->op));
	}
	/* It can end before the caller goes on */
	shim_preempt();
}

/* Somebody else reads the device, and gets blocks that are not in memory yet
 * into their buffers */
static struct buffer_head *reading;
static uint8_t what_is_read[BLKSZ];

static void reader_ends(void)
{
	if (!reading)
		return;
	CHECK(reading->locked && !reading->uptodate);
	memcpy(reading->b_data, what_is_read, BLKSZ);
	reading->uptodate = true;
	reading->locked = false;
	reading->count--;
	reading = NULL;
}

static void reader(void)
{
	struct buffer_head *bh = &bufs[rnd(NBLK)];

	if (reading) {
		if (rnd(4) == 0)
			reader_ends();
		return;
	}
	/* Only what the log is working on, file data have no buffers here */
	if (!bh->b_data || !bh->b_private || bh->uptodate || bh->locked ||
	    io_read(BLK_OFF(&the_geo, bh - bufs), what_is_read, BLKSZ))
		return;
	bh->locked = true;
	bh->count++;
	reading = bh;
}

/* The end_io functions of the writes that have arrived, in any order */
static void bios_poll(void)
{
	int i;

	for (i = nr_bios - 1; i >= 0; i--) {
		struct bio *bio = bios[i].bio;
		uint8_t *copy = bios[i].copy, *end;
		size_t len;

		if (!io_done(bios[i].id) || rnd(4) == 0)
			continue;
		end = bio_copy(bio, &len);
		CHECK(!memcmp(end, copy, len) || !"changed during a write");
		free(end);
		free(copy);
		bio->bi_status = bios[i].fails;
		bios[i] = bios[--nr_bios];
		idle = 0;
		bio->bi_end_io(bio);
	}
}

int bdev_rw_virt(struct block_device *bdev, sector_t sector, void *data,
    size_t len, blk_opf_t op)
{
	const uint64_t off = bdev->base + (sector << SECTOR_SHIFT);
	int id;

	if (!(op & REQ_OP_WRITE)) {
		/* Two in a row, as the module tries it again */
		if (read_fails && --read_fails < 2) {
			trace("a read fails\n");
			has_failed = read_failed = true;
			return rnd(2) ? -ENOMEM : -EIO;
		}
		return io_read(off, data, len) ? -ENODATA : 0;
	}
	shim_preempt();
	if (write_fails())
		return -EIO;
	id = io_write(off, data, len, io_flags(op));
	while (!io_done(id))
		shim_block();
	return 0;
}

int blkdev_issue_flush(struct block_device *bdev)
{
	shim_preempt();
	if (write_fails())
		return -EIO;
	io_flush(bdev->vd);
	return 0;
}

struct buffer_head *__find_get_block_nonatomic(struct block_device *bdev, sector_t blk,
    uint32_t size)
{
	struct buffer_head *bh = &bufs[blk_index(bdev, blk)];

	CHECK(size == BLKSZ);
	if (!bh->b_data)
		return NULL;
	CHECK(bh->b_bdev == bdev);
	bh->count++;
	return bh;
}

struct buffer_head *__getblk(struct block_device *bdev, sector_t blk,
    uint32_t size)
{
	struct buffer_head *bh = __find_get_block_nonatomic(bdev, blk, size);

	if (bh || no_memory(GFP_KERNEL))
		return bh;
	bh = &bufs[blk_index(bdev, blk)];
	*bh = (struct buffer_head){ .b_data = buf_mem[bh - bufs],
		.b_blocknr = blk, .b_bdev = bdev, .count = 1 };
	bh->b_folio = bh->b_data;
	memset(bh->b_data, 0xCC, BLKSZ);
	return bh;
}

void brelse(struct buffer_head *bh)
{
	CHECK(bh->count > 0);
	/* Without a reference the memory can be needed for something else */
	if (--bh->count == 0 && rnd(2)) {
		CHECK(!bh->b_private && !bh->locked);
		memset(bh->b_data, 0xDD, BLKSZ);
		bh->b_data = NULL;
	}
}

void lock_buffer(struct buffer_head *bh)
{
	shim_preempt();
	while (bh->locked)
		shim_block();
	bh->locked = true;
}

void unlock_buffer(struct buffer_head *bh)
{
	CHECK(bh->locked);
	bh->locked = false;
}

/* ------------------------------------------------------------------ */
/* The functions of log5.h                                            */
/* ------------------------------------------------------------------ */

#define MAX_PARTS	64

struct log5 {
	struct advfs_log5 k;
	struct {
		bool used;		/* or not given back yet */
		bool meta;
		/* In this transaction */
		bool changed, fresh, freed;
		uint8_t data[BLKSZ];
		struct buffer_head *bh;	/* read, and kept until the end */
		int data_io;		/* last write of file data */
	} blk[NBLK];
	int syncs;			/* threads in fsync */
	uint64_t promise;		/* transaction that is durable for one
					 * of them */
	/* What this transaction has changed */
	struct sim_part {
		int b;
		uint32_t off, len;
	} part[MAX_PARTS];
	uint32_t nr_part;
};

static struct log5 logs[2];
struct log5 *const log5_main = &logs[0], *const log5_other = &logs[1];

static void reset_all(void)
{
	struct mem *m, *next;
	int i;

	for (i = 0; i < THREADS; i++)
		threads[i].used = false;
	now = 0;
	is_dead = false;
	nr_works = 0;
	tail_work_seq = 0;
	for (i = 0; i < nr_bios; i++)
		free(bios[i].copy);
	nr_bios = 0;
	list_for_each_entry_safe(m, next, &mems, list)
		shim_free(m->data);
	memset(bufs, 0, sizeof(bufs));
	reading = NULL;
	mounted = NULL;
	idle = 0;
	io_time = 2 + rnd(rnd(2) ? 4 : 60);
	io_fails = alloc_fails = read_fails = 0;
	read_failed = false;
	has_failed = false;
}

void advfs_report_error(struct super_block *sb, int error)
{
	(void)sb;
	CHECK(has_failed && error == -EIO);
}

static void all_is_free(void)
{
	int b;

	CHECK(list_empty(&mems) && !nr_bios);
	reader_ends();
	for (b = 0; b < NBLK; b++)
		CHECK(!bufs[b].count && !bufs[b].b_private);
	for (b = 0; b < nr_works; b++)
		CHECK(!works[b]->pending && !works[b]->running);
	nr_works = 0;
}

static int open_log(struct log5 *l, const struct advfs5_log_geo *g,
    bool read_only)
{
	int err = advfs_log5_open(&the_sbi, &l->k, g->uuid, &the_sbi.vols[0], 0,
	    (2ULL * g->unit + g->ring) * PG, g->unit * PG, BLKSZ, read_only);

	alloc_fails = io_fails = read_fails = 0;
	if (err)
		all_is_free();
	l->k.give = give;
	return err;
}

/* An error, which is gone the next time */
static void next_fails(bool writes)
{
	if (rnd(2))
		alloc_fails = 1 + rnd(20);
	else if (rnd(2))
		read_fails = 2 + rnd(20);
	else if (writes)
		io_fails = 2 + rnd(10);
}

/* A read-only mount that gets writable, as with mount -o remount,rw */
static int open_in_two_steps(struct log5 *l, const struct advfs5_log_geo *g)
{
	int id, err = open_log(l, g, true);

	if (err)
		return err;
	if (rnd(4) == 0)
		next_fails(true);
	err = advfs_log5_make_writable(&l->k);
	/* Without a write that has failed, it can be tried again */
	if (err && !log5_failed(&l->k)) {
		CHECK(err == -ENOMEM || has_failed);
		alloc_fails = io_fails = read_fails = 0;
		has_failed = read_failed = false;
		err = advfs_log5_make_writable(&l->k);
	}
	CHECK(err || !read_failed);
	alloc_fails = io_fails = read_fails = 0;
	if (!err)
		return 0;
	CHECK(has_failed && log5_failed(&l->k));
	/* Then nothing more is written */
	id = io_write_count();
	advfs_log5_close(&l->k);
	CHECK(io_write_count() == id);
	all_is_free();
	has_failed = read_failed = false;
	memset(&l->k, 0, sizeof(l->k));
	return open_log(l, g, false);
}

int log5_mount(struct log5 *l, const struct advfs5_log_geo *g, bool read_only,
    uint64_t *last_txn)
{
	int err;

	reset_all();
	memset(l, 0, sizeof(*l));
	/* For the simulator, the module does it again */
	log5_scan(g, &log5_mounted);
	the_geo = *g;
	bdevs[0].bytes = BLK_OFF(g, split);
	bdevs[1].base = BLK_OFF(g, split);
	bdevs[1].bytes = BLK_OFF(g, NBLK) - bdevs[1].base;
	bdevs[0].physical = bdevs[1].physical = PG;
	the_sbi.max_vd_index = split < NBLK ? 2 : 1;
	mounted = l;
	if (rnd(8) == 0) {
		next_fails(!read_only);
		err = open_log(l, g, read_only);
		/* It never goes on without what it could not read */
		CHECK(err || !read_failed);
		if (!err || (err != -ENOMEM && !has_failed))
			goto out;
		CHECK(err == -ENOMEM || err == -EIO);
		has_failed = read_failed = false;
	}
	err = !read_only && rnd(4) == 0 ? open_in_two_steps(l, g) :
	    open_log(l, g, read_only);
out:
	if (err) {
		CHECK(err == -EUCLEAN || err == -EIO);
		return -EUCLEAN;
	}
	/* Not in a trial, where the simulator only looks at the blocks */
	if (l == log5_main && rnd(8) == 0)
		io_fails = 2 + rnd(rnd(2) ? 1000 : 50);
	*last_txn = l->k.next_txn - 1;
	return 0;
}

const bool log5_is_module = true;

void log5_read(struct log5 *l, int b, void *buf)
{
	(void)l;
	if (bufs[b].b_data && bufs[b].uptodate)
		memcpy(buf, bufs[b].b_data, BLKSZ);
	else
		CHECK(!io_read(BLK_OFF(&the_geo, b), buf, BLKSZ));
}

bool log5_has_failed(const struct log5 *l)
{
	return l->k.failed || l->k.io_error;
}

void log5_set_block(struct log5 *l, int b, bool used, bool meta)
{
	l->blk[b].used = used;
	l->blk[b].meta = used && meta;
}

uint64_t log5_next_seq(const struct log5 *l)
{
	return l->k.run.next_seq;
}

uint64_t log5_durable_txn(const struct log5 *l)
{
	return max(l->promise, l->k.run.durable_txn);
}

void log5_begin(struct log5 *l, uint64_t txn, int nblk)
{
	CHECK(l->k.next_txn == txn && nblk <= (int)advfs_log5_max_blocks(&l->k));
}

static void stage(struct log5 *l, int b)
{
	struct buffer_head *bh;

	if (l->blk[b].changed)
		return;
	bh = __getblk(blk_bdev(b), blk_nr(b), BLKSZ);
	lock_buffer(bh);
	if (!bh->uptodate) {
		CHECK(!bh->b_private);
		CHECK(!io_read(BLK_OFF(&the_geo, b), bh->b_data, BLKSZ));
		bh->uptodate = true;
	}
	unlock_buffer(bh);
	memcpy(l->blk[b].data, bh->b_data, BLKSZ);
	l->blk[b].changed = true;
	l->blk[b].bh = bh;
}

void log5_change(struct log5 *l, int b, unsigned int off, const void *p,
    unsigned int len)
{
	CHECK(l->blk[b].meta && off >= BLK_HDR && off + len <= BLKSZ);
	stage(l, b);
	memcpy(l->blk[b].data + off, p, len);
	CHECK(l->nr_part < MAX_PARTS);
	l->part[l->nr_part++] = (struct sim_part){ b, off, len };
}

void log5_new(struct log5 *l, int b)
{
	const struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_CELLS };

	CHECK(!l->blk[b].used);
	advfs5_blk_init(l->blk[b].data, BLKSZ, l->k.run.geo.uuid,
	    advfs5_addr(1, b), &owner);
	l->blk[b].used = l->blk[b].meta = true;
	l->blk[b].changed = l->blk[b].fresh = true;
}

void log5_free(struct log5 *l, int b)
{
	CHECK(l->blk[b].used && !l->blk[b].changed);
	l->blk[b].freed = true;
	l->blk[b].data_io = 0;
}

/* The allocator only has blocks that the log has given back */
bool log5_free_for_data(const struct log5 *l, int b)
{
	return !l->blk[b].used;
}

bool log5_free_for_meta(const struct log5 *l, int b)
{
	return !l->blk[b].used;
}

static int write_wait(int b, const void *p)
{
	int id = io_write(BLK_OFF(&the_geo, b), p, BLKSZ, 0);

	while (!io_done(id))
		shim_block();
	return id;
}

/* File data are written again, without a transaction */
static void rewrite(struct log5 *l, int b)
{
	uint8_t buf[BLKSZ];

	if (!l->blk[b].data_io)
		return;
	CHECK(!io_read(BLK_OFF(&the_geo, b), buf, BLKSZ));
	l->blk[b].data_io = write_wait(b, buf);
}

void log5_data(struct log5 *l, int b, const void *p)
{
	CHECK(!l->blk[b].used);
	l->blk[b].used = true;
	l->blk[b].data_io = write_wait(b, p);
}

static void give(struct advfs_log5 *k, uint32_t vd, uint64_t blk,
    uint32_t count)
{
	static const uint8_t trash[BLKSZ] = { 0xEE };
	int b;

	CHECK(k == &mounted->k && vd >= 1 && vd <= the_sbi.max_vd_index &&
	    count == 1);
	b = blk_index(&bdevs[vd - 1], blk);
	CHECK(mounted->blk[b].used && !mounted->blk[b].meta);
	/* A discard, so nobody may need what was in it */
	if (rnd(2))
		write_wait(b, trash);
	mounted->blk[b].used = false;
}

static void note_work(const struct delayed_work *work)
{
	if (work == &mounted->k.tail_work)
		tail_work_seq = mounted->k.run.next_seq;
}

/* Nobody may have to wait until the ring is full, or until somebody else comes,
 * for blocks to go to their place */
static void work_is_queued(struct advfs_log5 *k)
{
	const struct delayed_work *w = &k->tail_work;

	if (log5_failed(k) || k->lock.owner || k->tail_lock.owner)
		return;
	/* It has seen the newest segment already, or it comes soon */
	if (advfs5_run_half_full(&k->run) && k->run.next_seq > tail_work_seq)
		CHECK(w->running || (w->pending && w->delay == 0));
	if (!k->open && !list_empty(&k->pinned))
		CHECK(w->running || w->pending);
}

/* Side by side, a transaction only knows its own parts of a block. The rest of its copy
 * can be old, so nobody may look at it. */
static void only_parts(struct log5 *l, struct advfs_log5_change *c, int b,
    const struct advfs_log5_part *part)
{
	uint8_t all[BLKSZ];
	uint32_t i;

	memset(all, 0xCC, sizeof(all));
	for (i = 0; i < l->nr_part; i++)
		if (l->part[i].b == b)
			memcpy(all + l->part[i].off, l->blk[b].data +
			    l->part[i].off, l->part[i].len);
	memcpy(l->blk[b].data, all, sizeof(all));
	c->part = part;
	c->nr_part = l->nr_part;
}

void log5_end(struct log5 *l)
{
	struct advfs_log5_part part[MAX_PARTS];
	struct advfs_log5_change c[NBLK];
	struct advfs_log5_free f[NBLK];
	uint32_t nr = 0, nr_free = 0, i;
	const bool beside = rnd(2);
	int b;

	/* One list for all blocks */
	for (i = 0; i < l->nr_part; i++) {
		b = l->part[i].b;
		part[i] = (struct advfs_log5_part){
			.bh = __getblk(blk_bdev(b), blk_nr(b), BLKSZ),
			.off = l->part[i].off, .len = l->part[i].len };
	}
	for (b = 0; b < NBLK; b++) {
		if (l->blk[b].freed) {
			f[nr_free++] = (struct advfs_log5_free){
				.vd = BLK_VD(b),
				.meta = l->blk[b].meta, .blk = blk_nr(b),
				.count = 1 };
			l->blk[b].meta = l->blk[b].freed = false;
		} else if (l->blk[b].changed) {
			c[nr++] = (struct advfs_log5_change){
				.vd = BLK_VD(b),
				.bh = __getblk(blk_bdev(b), blk_nr(b), BLKSZ),
				.data = l->blk[b].data,
				.fresh = l->blk[b].fresh };
			/* A new block is whole, and so are some others */
			if (beside && !l->blk[b].fresh && rnd(4))
				only_parts(l, &c[nr - 1], b, part);
			l->blk[b].changed = l->blk[b].fresh = false;
		}
	}
	CHECK(!advfs_log5_commit(&l->k, c, nr, f, nr_free) || has_failed);
	work_is_queued(&l->k);
	for (i = 0; i < nr; i++)
		brelse(c[i].bh);
	for (b = 0; b < NBLK; b++) {
		if (l->blk[b].bh)
			brelse(l->blk[b].bh);
		l->blk[b].bh = NULL;
	}
	for (i = 0; i < l->nr_part; i++)
		brelse((struct buffer_head *)part[i].bh);
	l->nr_part = 0;
}

void log5_poll(struct log5 *l)
{
	bios_poll();
	shim_preempt();
	work_is_queued(&l->k);
	if (rnd(4) == 0)
		rewrite(l, rnd(NBLK));
	/* mount -o remount,ro and then rw */
	if (rnd(400) == 0 && !log5_failed(&l->k)) {
		int err = advfs_log5_quiet(&l->k), id = io_write_count();

		CHECK(!err || has_failed);
		CHECK(err || (l->k.quiet && !l->k.nr_placed &&
		    list_empty(&l->k.pinned)));
		/* Somebody else has written the device in between */
		if (!err && rnd(4) == 0) {
			log5_alter(&l->k.geo);
			CHECK(advfs_log5_go_on(&l->k) == -ESTALE);
			CHECK(l->k.quiet && io_write_count() == id);
			io_overlay(0, NULL, 0);
		}
		if (rnd(4) == 0)
			alloc_fails = 1;
		if (!err)
			err = advfs_log5_go_on(&l->k);
		if (err == -ENOMEM && !log5_failed(&l->k)) {
			CHECK(io_write_count() == id);
			err = advfs_log5_go_on(&l->k);
		}
		alloc_fails = 0;
		CHECK(!err || (has_failed && log5_failed(&l->k)));
	}
	if (rnd(5000) == 0) {
		trace("shutdown\n");
		has_failed = true;
		advfs_log5_shutdown(&l->k);
	}
}

void log5_commit(struct log5 *l)
{
	mod_delayed_work(NULL, &l->k.batch_work, 0);
}

/* Some blocks, and the tail moves a bit. The module does that when the ring is
 * half full. */
void log5_place(struct log5 *l, int b)
{
	if (b >= 8)
		return;
	mutex_lock(&l->k.tail_lock);
	CHECK(!log5_checkpoint(&l->k, false) || has_failed);
	mutex_unlock(&l->k.tail_lock);
}

void log5_move_tail(struct log5 *l)
{
	mod_delayed_work(NULL, &l->k.tail_work, 0);
}

static void fsync_thread(struct log5 *l)
{
	uint64_t txn = l->k.next_txn - 1;
	int data[NBLK], b;

	for (b = 0; b < NBLK; b++)
		data[b] = l->blk[b].data_io;
	if (advfs_log5_force(&l->k)) {
		/* Not even the next one may tell that all is well */
		CHECK(has_failed && log5_has_failed(l));
	} else {
		CHECK(l->k.run.durable_txn >= txn);
		for (b = 0; b < NBLK; b++)
			CHECK(io_durable(data[b]));
		if (txn > l->promise)
			l->promise = txn;
	}
	l->syncs--;
}

/* A volume that is removed may not be in the log any more */
static void renew(struct log5 *l)
{
	static struct log5_scan s;
	const uint64_t txn = l->k.next_txn - 1;

	sim_empty_txn();
	if (advfs_log5_renew(&l->k)) {
		CHECK(has_failed);
		return;
	}
	CHECK(!log5_scan(&the_geo, &s) && s.seg[0].first_txn > txn);
}

/* Somebody calls fsync, and the transactions go on */
void log5_sync(struct log5 *l)
{
	if (rnd(8) == 0) {
		if (rnd(2))
			renew(l);
		else
			CHECK(!advfs_log5_reclaim(&l->k) || has_failed);
		return;
	}
	l->syncs++;
	if (rnd(4) == 0 || !thread_start(NULL, l))
		fsync_thread(l);
}

void log5_unmount(struct log5 *l)
{
	while (l->syncs)
		shim_block();
	CHECK(!advfs_log5_close(&l->k) || has_failed);
	all_is_free();
}
