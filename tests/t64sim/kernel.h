/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * kernel.h -- what the code for the log of Tru64 uses of the kernel and of the
 * rest of the module, for userspace. The functions are in sim.c.
 *
 * There is only one thread. While it waits for I/O, the simulator can make
 * other transactions, so that is where a second thread would do something.
 */
#ifndef T64SIM_KERNEL_H
#define T64SIM_KERNEL_H

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "advfs/advfs_compat.h"
#include "advfs/ods.h"
#include "advfs/ods_endian.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
typedef uint16_t __le16;
typedef uint32_t __le32;
typedef uint64_t __le64;
typedef uint32_t blk_opf_t;
typedef int blk_status_t;
typedef unsigned int gfp_t;

/* The program runs on a computer with this order of bytes */
#define le32_to_cpu(x)		((u32)(x))
#define le16_to_cpu(x)		((u16)(x))

#ifndef EUCLEAN
#define EUCLEAN			117
#endif
#define S32_MAX			INT32_MAX
#define U32_MAX			UINT32_MAX
#define HZ			100
#define READ_ONCE(x)		(x)
#define WRITE_ONCE(x, v)	((x) = (v))
#define smp_load_acquire(p)	(*(p))
#define smp_store_release(p, v)	(*(p) = (v))
#define smp_mb()		((void)0)
#define xchg(p, v)							\
	({ __typeof__(*(p)) old_ = *(p); *(p) = (v); old_; })
#define cmpxchg(p, o, n)						\
	({ __typeof__(*(p)) old_ = *(p); if (old_ == (o)) *(p) = (n); old_; })
#define container_of(p, t, m)	((t *)((char *)(p) - offsetof(t, m)))
#define min(a, b)		((a) < (b) ? (a) : (b))
#define max(a, b)		((a) > (b) ? (a) : (b))
#define min_t(t, a, b)		min((t)(a), (t)(b))
#define ALIGN(x, a)		(((x) + (a) - 1) / (a) * (a))
#define GENMASK(h, l)		((2U << (h)) - (1U << (l)))
#define ARRAY_SIZE(a)		(sizeof(a) / sizeof((a)[0]))
#define BUILD_BUG_ON(x)		_Static_assert(!(x), #x)
#define IS_ERR(p)		((unsigned long)(p) >= -4095UL)
#define IS_ERR_OR_NULL(p)	(!(p) || IS_ERR(p))
#define PTR_ERR(p)		((int)(long)(p))
#define ERR_PTR(e)		((void *)(long)(e))
#define ERR_CAST(p)		((void *)(p))
#define PTR_ERR_OR_ZERO(p)	(IS_ERR(p) ? PTR_ERR(p) : 0)

#define CHECK(x)							\
	do {								\
		if (!(x))						\
			sim_fail(__FILE__, __LINE__, #x);		\
	} while (0)
void sim_fail(const char *file, int line, const char *what)
    __attribute__((noreturn));
void trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define WARN_ON_ONCE(x)		({ CHECK(!(x)); false; })
#define cond_resched()		((void)0)

/* Only for prototypes in advfs_tru64.h */
#define KERNEL_VERSION(a, b, c) (((a) << 16) + ((b) << 8) + (c))
#define LINUX_VERSION_CODE KERNEL_VERSION(7, 1, 0)
typedef struct mnt_idmap advfs_idmap_t;
struct dentry;
struct folio;
struct iattr;
struct iomap;
struct iov_iter;
struct kiocb;
struct kstat;
struct path;
struct readahead_control;
struct writeback_control;

struct task_struct;
extern struct task_struct *current;
#define fatal_signal_pending(p)	((void)(p), false)

/* ---- memory. All of it is gone after a crash. ---- */

#define GFP_KERNEL		1	/* can fail */
#define GFP_NOFS		2
void *sim_alloc(size_t len, bool zero);
void sim_free(const void *p);
#define kzalloc(s, f)		sim_alloc(s, true)
#define kvzalloc(s, f)		sim_alloc(s, true)
#define kmalloc(s, f)		sim_alloc(s, false)
#define kvmalloc(s, f)		sim_alloc(s, false)
#define kvcalloc(n, s, f)	sim_alloc((size_t)(n) * (s), true)
#define kvmalloc_array(n, s, f)	sim_alloc((size_t)(n) * (s), false)
#define kfree(p)		sim_free(p)
#define kvfree(p)		sim_free(p)
struct rcu_head {
	int unused;
};
#define kfree_rcu(p, m)		sim_free(p)
#define rcu_read_lock()		((void)0)
#define rcu_read_unlock()	((void)0)
#define memalloc_nofs_save()	0U
#define memalloc_nofs_restore(f)	((void)(f))

/* ---- bits and lists ---- */

#define BITS_TO_LONGS(n)	(((n) + 63) / 64)
#define DECLARE_BITMAP(m, n)	unsigned long m[BITS_TO_LONGS(n)]
#define __set_bit(b, m)		((m)[(b) / 64] |= 1UL << ((b) % 64))
#define set_bit(b, m)		__set_bit(b, m)
#define clear_bit(b, m)		((m)[(b) / 64] &= ~(1UL << ((b) % 64)))
#define test_bit(b, m)		(((m)[(b) / 64] >> ((b) % 64)) & 1)
#define test_and_set_bit(b, m)						\
	({ bool was_ = test_bit(b, m); set_bit(b, m); was_; })
#define test_and_clear_bit(b, m)					\
	({ bool was_ = test_bit(b, m); clear_bit(b, m); was_; })
#define clear_and_wake_up_bit(b, m)	clear_bit(b, m)
#define wait_on_bit(m, b, s)	CHECK(!test_bit(b, m))
#define bitmap_zero(m, n)	memset(m, 0, BITS_TO_LONGS(n) * 8)
#define find_first_bit(m, n)	sim_find_bit(m, n, 0, 1)
#define find_next_bit(m, n, o)	sim_find_bit(m, n, o, 1)
#define find_next_zero_bit(m, n, o)	sim_find_bit(m, n, o, 0)

static inline u32 sim_find_bit(const unsigned long *m, u32 n, u32 i,
    unsigned int want)
{
	while (i < n && test_bit(i, m) != want)
		i++;
	return i;
}

static inline u32 bitmap_weight(const unsigned long *m, u32 n)
{
	u32 i, set = 0;

	for (i = 0; i < n; i++)
		set += test_bit(i, m);
	return set;
}

struct list_head {
	struct list_head *next, *prev;
};
#define LIST_HEAD(n)		struct list_head n = { &n, &n }
#define list_entry(p, t, m)	container_of(p, t, m)
#define list_first_entry(h, t, m)	list_entry((h)->next, t, m)
#define list_first_entry_or_null(h, t, m)				\
	(list_empty(h) ? NULL : list_first_entry(h, t, m))

static inline void INIT_LIST_HEAD(struct list_head *h)
{
	h->next = h->prev = h;
}

static inline bool list_empty(const struct list_head *h)
{
	return h->next == h;
}

static inline void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->next = h;
	n->prev = h->prev;
	h->prev->next = n;
	h->prev = n;
}

static inline void list_add(struct list_head *n, struct list_head *h)
{
	list_add_tail(n, h->next);
}

static inline void list_del_init(struct list_head *n)
{
	n->prev->next = n->next;
	n->next->prev = n->prev;
	INIT_LIST_HEAD(n);
}

static inline void list_splice_tail_init(struct list_head *from,
    struct list_head *h)
{
	if (list_empty(from))
		return;
	from->next->prev = h->prev;
	h->prev->next = from->next;
	from->prev->next = h;
	h->prev = from->prev;
	INIT_LIST_HEAD(from);
}
#define list_splice_init(f, h)	list_splice_tail_init(f, h)
#define list_del(n)		list_del_init(n)

static inline void list_move_tail(struct list_head *n, struct list_head *h)
{
	list_del_init(n);
	list_add_tail(n, h);
}
#define list_move(n, h)		list_move_tail(n, h)

#define list_for_each_entry(p, h, m)					\
	for ((p) = list_first_entry(h, __typeof__(*(p)), m);		\
	    &(p)->m != (h);						\
	    (p) = list_entry((p)->m.next, __typeof__(*(p)), m))
#define list_for_each_entry_safe(p, n, h, m)				\
	for ((p) = list_first_entry(h, __typeof__(*(p)), m),		\
	    (n) = list_entry((p)->m.next, __typeof__(*(p)), m);		\
	    &(p)->m != (h);						\
	    (p) = (n), (n) = list_entry((n)->m.next, __typeof__(*(n)), m))

/* ---- numbers with something behind them ---- */

struct xarray {
	bool locked;
	struct {
		unsigned long index;
		void *p;
	} *e;
	u32 n, max;
};
#define XA_PRESENT		0
#define xa_init(x)		memset(x, 0, sizeof(*(x)))
void *xa_load(const struct xarray *x, unsigned long index);
void *xa_store(struct xarray *x, unsigned long index, void *p, gfp_t gfp);
void *xa_erase(struct xarray *x, unsigned long index);
void *xa_find(const struct xarray *x, unsigned long *index, unsigned long last,
    int what);
#define __xa_erase		xa_erase
void xa_destroy(struct xarray *x);
#define xa_mk_value(v)		((void *)((unsigned long)(v) << 1 | 1))
#define xa_is_err(p)		IS_ERR(p)
#define xa_err(p)		(IS_ERR(p) ? PTR_ERR(p) : 0)
#define xa_lock(x)		do { CHECK(!(x)->locked); (x)->locked = true; } while (0)
#define xa_unlock(x)		sim_xa_unlock(x)
void sim_xa_unlock(struct xarray *x);
#define xa_for_each(x, i, p)						\
	for ((i) = 0; ((p) = xa_find(x, &(i), -1UL, 0)); (i)++)

static inline void *__xa_cmpxchg(struct xarray *x, unsigned long i, void *old,
    void *new, gfp_t gfp)
{
	void *is = xa_load(x, i);

	if (is != old)
		return is;
	is = xa_store(x, i, new, gfp);
	return IS_ERR(is) ? is : old;
}

/* ---- locks and work ---- */

static inline void *memchr_inv(const void *p, int c, size_t len)
{
	const unsigned char *s = p;

	for (; len; s++, len--)
		if (*s != (unsigned char)c)
			return (void *)s;
	return NULL;
}

struct mutex {
	bool held;
};
#define mutex_init(m)		((m)->held = false)
#define mutex_lock(m)		do { CHECK(!(m)->held); (m)->held = true; } while (0)
#define mutex_unlock(m)		do { CHECK((m)->held); (m)->held = false; } while (0)
#define lockdep_assert_held(m)	CHECK((m)->held)

struct rw_semaphore {
	int unused;
};

typedef struct mutex spinlock_t;
#define spin_lock_init		mutex_init
#define spin_lock		mutex_lock
#define spin_unlock		mutex_unlock

typedef struct {
	int v;
} atomic_t, refcount_t;
#define atomic_set(a, n)	((a)->v = (n))
#define atomic_inc(a)		((void)(a)->v++)
#define atomic_dec_and_test(a)	({ CHECK((a)->v > 0); --(a)->v == 0; })
#define refcount_set		atomic_set
#define refcount_inc		atomic_inc
#define refcount_dec_and_test	atomic_dec_and_test
#define refcount_inc_not_zero(a)	((a)->v ? ++(a)->v : 0)
#define refcount_dec_if_one(a)	((a)->v == 1 ? !--(a)->v : false)

struct completion {
	bool done;
};
#define init_completion(c)	((c)->done = false)
#define complete(c)		((c)->done = true)
void wait_for_completion_io(struct completion *c);

struct work_struct {
	void (*fn)(struct work_struct *work);
};
struct delayed_work {
	struct work_struct work;
	bool pending;
};
struct workqueue_struct;
#define advfs_log_wq		((struct workqueue_struct *)NULL)
#define to_delayed_work(w)	container_of(w, struct delayed_work, work)
#define INIT_DELAYED_WORK(w, f)	((w)->work.fn = (f), (w)->pending = false)
#define queue_delayed_work(q, w, t)	((void)(q), (w)->pending = true)
#define cancel_delayed_work_sync(w)	((w)->pending = false)

struct shrink_control {
	unsigned long nr_to_scan;
};
struct shrinker {
	unsigned long (*count_objects)(struct shrinker *,
	    struct shrink_control *);
	unsigned long (*scan_objects)(struct shrinker *,
	    struct shrink_control *);
	void *private_data;
};
#define SHRINK_EMPTY		(~0UL - 1)
#define SHRINK_STOP		(~0UL)
#define shrinker_alloc(f, ...)	sim_alloc(sizeof(struct shrinker), true)
#define shrinker_register(s)	((void)(s))
#define shrinker_free(s)	sim_free(s)

/* ---- block layer ---- */

struct block_device {
	u32 vd;
	u64 bytes;
	u8 *disk;
};
struct file;
struct bio {
	struct {
		u64 bi_sector;
	} bi_iter;
	void (*bi_end_io)(struct bio *bio);
	void *bi_private;
	struct block_device *bi_bdev;
	blk_status_t bi_status;
	blk_opf_t op;
	void *data;
	u32 len;
};
#define BLK_STS_OK		0
#define blk_status_to_errno(s)	(-(s))
#define REQ_OP_READ		0U
#define REQ_OP_WRITE		1U
#define REQ_PREFLUSH		2U
#define REQ_FUA			4U
#define REQ_SYNC		0U
#define REQ_META		0U

struct bio *bio_alloc(struct block_device *bdev, int vecs, blk_opf_t op,
    gfp_t gfp);
#define bio_add_virt_nofail(b, d, l)	((void)((b)->data = (d), (b)->len = (l)))
#define bio_put(b)		sim_free(b)
void submit_bio(struct bio *bio);
int bdev_rw_virt(struct block_device *bdev, u64 sector, void *data, size_t len,
    blk_opf_t op);
int blkdev_issue_flush(struct block_device *bdev);
#define bdev_nr_bytes(b)	((b)->bytes)

/* ---- the rest of the module ---- */

struct inode {
	unsigned long i_ino;
};
struct advfs_unwritten {		/* of files, which the log does not use */
	int unused;
};
typedef struct {
	u32 val;
} kuid_t, kgid_t;
struct super_block {
	const char *s_id;
	void *s_fs_info;
	void *s_root;			/* NULL, as during a mount */
	bool s_rdonly;
};

static inline bool sb_rdonly(const struct super_block *sb)
{
	return sb->s_rdonly;
}

#define advfs_info(sb, fmt, ...)	trace("module: " fmt, ##__VA_ARGS__)
#define advfs_warn		advfs_info
#define advfs_err		advfs_info
void advfs_report_error(struct super_block *sb, int error);

#endif
