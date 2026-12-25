/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * kernel5.h -- what advfs_log5.c uses of the kernel and of the rest of the
 * module, for userspace. The functions are in module5.c.
 *
 * Every thread has a stack of its own, but only one runs at a time. Another one
 * can go on where a lock is taken or given back, where a thread waits, and at
 * the start of I/O. So all orders of these steps are possible, but nothing that
 * depends on the memory model of the processor.
 */
#ifndef KERNEL5_H
#define KERNEL5_H

#include "log5.h"

typedef uint64_t sector_t;
typedef uint32_t blk_opf_t;

#ifndef EUCLEAN
#define EUCLEAN			117
#endif
#define SECTOR_SHIFT		9
#define HZ			100

#define READ_ONCE(x)		(x)
#define xchg(p, v)							\
	({ __typeof__(*(p)) old_ = *(p); *(p) = (v); old_; })
#define WRITE_ONCE(x, v)	((x) = (v))
#define smp_load_acquire(p)	(*(p))
#define smp_store_release(p, v)	(*(p) = (v))
#define likely(x)		(x)
#define unlikely(x)		(x)
#define container_of(p, t, m)	((t *)((char *)(p) - offsetof(t, m)))
#define min(a, b)		((a) < (b) ? (a) : (b))
#define max(a, b)		((a) > (b) ? (a) : (b))
#define clamp(v, l, h)		min(max(v, l), h)
#define div_u64(a, b)		((uint64_t)(a) / (b))
#define DIV_ROUND_UP_ULL(a, b)	(((uint64_t)(a) + (b) - 1) / (b))
#define PAGE_SHIFT		12
#define totalram_pages()	(1UL << 20)
#define current			0
#define fatal_signal_pending(p)	((p) != 0)

static inline uint32_t roundup_pow_of_two(uint32_t v)
{
	uint32_t n = 1;

	while (n < v)
		n *= 2;
	return n;
}

#define pr_err(fmt, id, ...)	trace("module: " fmt, ##__VA_ARGS__)
#define pr_warn			pr_err
#define WARN_ON_ONCE(x)		({ CHECK(!(x)); false; })

/* ---- memory. All of it is gone after a crash. ---- */

#define GFP_KERNEL		1	/* can fail */
#define GFP_NOFS		2
#define __GFP_NOFAIL		4
#define struct_size(p, m, n)	(sizeof(*(p)) + (n) * sizeof((p)->m[0]))

void *shim_alloc(size_t len, int gfp);
void *shim_alloc_dirty(size_t len, int gfp);	/* with old contents */
void shim_free(const void *p);

#define kzalloc(s, f)		shim_alloc(s, f)
#define kmalloc(s, f)		shim_alloc_dirty(s, f)
#define kmalloc_array(n, s, f)	shim_alloc_dirty((size_t)(n) * (s), f)
#define kvcalloc(n, s, f)	shim_alloc((size_t)(n) * (s), f)
#define kfree(p)		shim_free(p)
#define kvfree(p)		shim_free(p)
#define __get_free_page(f)	((unsigned long)shim_alloc_dirty(PG, f))
#define free_page(p)		shim_free((void *)(p))

/* ---- bitmaps and lists ---- */

#define BITS_TO_LONGS(n)	(((n) + 63) / 64)
#define __set_bit(b, m)		((m)[(b) / 64] |= 1UL << ((b) % 64))
#define bitmap_zero(m, n)	memset(m, 0, BITS_TO_LONGS(n) * 8)
#define find_first_bit(m, n)	shim_find_bit(m, n, 0, 1)
#define find_next_bit(m, n, o)	shim_find_bit(m, n, o, 1)
#define find_next_zero_bit(m, n, o)	shim_find_bit(m, n, o, 0)

static inline uint32_t shim_find_bit(const unsigned long *m, uint32_t n,
    uint32_t i, unsigned int want)
{
	while (i < n && ((m[i / 64] >> (i % 64)) & 1) != want)
		i++;
	return i;
}

struct list_head {
	struct list_head *next, *prev;
};
#define LIST_HEAD(n)		struct list_head n = { &n, &n }
#define list_entry(p, t, m)	container_of(p, t, m)
#define list_first_entry(h, t, m)	list_entry((h)->next, t, m)

static inline void INIT_LIST_HEAD(struct list_head *h)
{
	h->next = h->prev = h;
}

static inline bool list_empty(const struct list_head *h)
{
	return h->next == h;
}

static inline void list_add(struct list_head *n, struct list_head *h)
{
	n->next = h->next;
	n->prev = h;
	h->next->prev = n;
	h->next = n;
}

static inline void list_add_tail(struct list_head *n, struct list_head *h)
{
	list_add(n, h->prev);
}

static inline void list_del_init(struct list_head *n)
{
	n->prev->next = n->next;
	n->next->prev = n->prev;
	INIT_LIST_HEAD(n);
}

static inline void list_del(struct list_head *n)
{
	list_del_init(n);
	n->next = n->prev = NULL;
}

static inline void list_move_tail(struct list_head *n, struct list_head *h)
{
	list_del_init(n);
	list_add_tail(n, h);
}

static inline void list_splice_init(struct list_head *from, struct list_head *h)
{
	while (!list_empty(from)) {
		struct list_head *n = from->prev;

		list_del_init(n);
		list_add(n, h);
	}
}

#define list_for_each_entry(p, h, m)					\
	for ((p) = list_first_entry(h, __typeof__(*(p)), m);		\
	    &(p)->m != (h);						\
	    (p) = list_entry((p)->m.next, __typeof__(*(p)), m))
#define list_for_each_entry_safe(p, n, h, m)				\
	for ((p) = list_first_entry(h, __typeof__(*(p)), m),		\
	    (n) = list_entry((p)->m.next, __typeof__(*(p)), m);		\
	    &(p)->m != (h);						\
	    (p) = (n), (n) = list_entry((n)->m.next, __typeof__(*(n)), m))

/* ---- threads, locks and work ---- */

/* Another thread may run now */
void shim_preempt(void);
/* This thread waits for something */
void shim_block(void);
int shim_thread(void);

struct mutex {
	int owner;			/* thread + 1 */
};

static inline void mutex_init(struct mutex *m)
{
	m->owner = 0;
}

static inline void mutex_lock(struct mutex *m)
{
	shim_preempt();
	CHECK(m->owner != shim_thread() + 1);
	while (m->owner)
		shim_block();
	m->owner = shim_thread() + 1;
}

static inline void mutex_unlock(struct mutex *m)
{
	CHECK(m->owner == shim_thread() + 1);
	m->owner = 0;
	shim_preempt();
}

#define lockdep_assert_held(m)	CHECK((m)->owner == shim_thread() + 1)

/* An end_io function runs between two steps of a thread, so this is enough */
typedef struct {
	int lock;
} wait_queue_head_t;
#define init_waitqueue_head(w)	((void)0)
#define spin_lock_irqsave(l, f)	((void)(f))
#define spin_unlock_irqrestore(l, f)	((void)0)
#define spin_lock_irq(l)	((void)0)
#define spin_unlock_irq(l)	((void)0)
#define wake_up_all(w)		((void)0)
#define wake_up_all_locked(w)	((void)0)
#define wait_event(w, c)						\
	do {								\
		shim_preempt();						\
		while (!(c))						\
			shim_block();					\
	} while (0)

typedef struct {
	int v;
} atomic_t;
#define atomic_set(a, n)	((a)->v = (n))
#define atomic_read(a)		((a)->v)
#define atomic_read_acquire(a)	((a)->v)
#define cond_resched()		((void)0)
#define atomic_inc(a)		((void)(a)->v++)
#define atomic_dec_and_test(a)	(CHECK_POS((a)->v), --(a)->v == 0)
#define CHECK_POS(v)		((v) > 0 ? (void)0 : abort())

struct work_struct {
	void (*fn)(struct work_struct *work);
};
struct delayed_work {
	struct work_struct work;
	bool pending, running;
	long delay;
};
struct workqueue_struct;
#define advfs_log_wq		((struct workqueue_struct *)NULL)
#define to_delayed_work(w)	container_of(w, struct delayed_work, work)

void shim_init_work(struct delayed_work *w, void (*fn)(struct work_struct *));
void queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *w,
    long delay);
void mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *w,
    long delay);
void cancel_delayed_work_sync(struct delayed_work *w);
#define INIT_DELAYED_WORK(w, f)	shim_init_work(w, f)

/* ---- block layer ---- */

struct block_device {
	uint32_t vd;
	uint64_t base;			/* on the disk of the simulator */
	uint64_t bytes;
	uint32_t physical;
};
struct folio;
struct page;
struct buffer_head {
	void *b_data;
	struct folio *b_folio;
	sector_t b_blocknr;
	struct block_device *b_bdev;
	void *b_private;
	int count;
	bool uptodate, locked;
};
struct bio {
	struct {
		sector_t bi_sector;
	} bi_iter;
	void (*bi_end_io)(struct bio *bio);
	void *bi_private;
	struct block_device *bi_bdev;
	int bi_status;
	blk_opf_t op;
	uint32_t n, max;
	struct {
		const void *data;
		uint32_t len;
	} v[];
};

#define BIO_MAX_VECS		256
#define REQ_OP_READ		0U
#define REQ_OP_WRITE		1U
#define REQ_PREFLUSH		2U
#define REQ_FUA			4U
#define REQ_SYNC		0U
#define REQ_META		0U

struct bio *bio_alloc(struct block_device *bdev, uint32_t max, blk_opf_t op,
    int gfp);
void bio_add(struct bio *bio, const void *data, uint32_t len);
void submit_bio(struct bio *bio);
#define bio_put(b)		shim_free(b)
#define virt_to_page(p)		((struct page *)(p))
#define offset_in_page(p)	0
#define __bio_add_page(b, p, l, o)	bio_add(b, (const uint8_t *)(p) + (o), l)
#define bio_add_folio_nofail(b, f, l, o)				\
	bio_add(b, (const uint8_t *)(f) + (o), l)
#define bh_offset(b)		0

struct blk_plug {
	int unused;
};
#define blk_start_plug(p)	((void)(p))
#define blk_finish_plug(p)	((void)(p))

int bdev_rw_virt(struct block_device *bdev, sector_t sector, void *data,
    size_t len, blk_opf_t op);
int blkdev_issue_flush(struct block_device *bdev);
#define bdev_nr_bytes(b)	((b)->bytes)
#define bdev_physical_block_size(b)	((b)->physical)

struct buffer_head *__getblk(struct block_device *bdev, sector_t blk,
    uint32_t size);
#define block_size(b)		((void)(b), BLKSZ)
#define bdev_logical_block_size(b)	((void)(b), 512U)
struct buffer_head *__find_get_block_nonatomic(struct block_device *bdev, sector_t blk,
    uint32_t size);
void brelse(struct buffer_head *bh);
void lock_buffer(struct buffer_head *bh);
void unlock_buffer(struct buffer_head *bh);
#define get_bh(b)		((void)(b)->count++)
#define set_buffer_uptodate(b)	((void)((b)->uptodate = true))
#define BUFFER_FNS(bit, name)						\
	static inline void set_buffer_##name(struct buffer_head *bh)	\
	{								\
		(void)bh;						\
	}
#define clear_buffer_uptodate(b)	((void)((b)->uptodate = false))

/* ---- the module ---- */

typedef uint64_t advfs_blk_t;

struct super_block {
	const char *s_id;
};
struct advfs_volume {
	struct block_device *bdev;
};
struct advfs_sb_info {
	struct super_block *sb;
	struct advfs_volume vols[2];
	uint32_t max_vd_index;
	int bdev_sem;
};

/* There is only one thread, and no volume goes away */
#define down_read(sem)		((void)(sem))
#define up_read(sem)		((void)(sem))

#define advfs_extent_volume(s, i)	\
	((i) >= 1 && (i) <= 2 ? &(s)->vols[(i) - 1] : NULL)
void advfs_report_error(struct super_block *sb, int error);

#endif
