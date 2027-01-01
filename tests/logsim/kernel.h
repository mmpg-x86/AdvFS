/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * kernel.h -- what advfs_log.c and advfs_recovery.c use of the kernel and of
 * the rest of the module, for userspace. There is one thread, so the locks do
 * nothing, and work that is queued never runs.
 */
#ifndef ADVFS_LOGSIM_KERNEL_H
#define ADVFS_LOGSIM_KERNEL_H

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/ods.h"
#include "advfs/ods_log.h"

/* ------------------------------------------------------------------ */
/* Types and small helpers                                            */
/* ------------------------------------------------------------------ */

typedef uint16_t u16;
typedef uint32_t u32;
typedef unsigned long long u64;
typedef uint64_t sector_t;

#ifndef EUCLEAN
#define EUCLEAN			117
#endif
#define U32_MAX			UINT32_MAX
#define SECTOR_SHIFT		9
#define PAGE_SHIFT		12
#define HZ			100

#define static_assert		_Static_assert
#define READ_ONCE(x)		(x)
#define WRITE_ONCE(x, v)	((x) = (v))
#define likely(x)		(x)
#define unlikely(x)		(x)
#define container_of(p, t, m)	((t *)((char *)(p) - offsetof(t, m)))

#define min_t(t, a, b)		((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b)		((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define clamp_t(t, v, l, h)	min_t(t, max_t(t, v, l), h)
#define min(a, b)		min_t(__typeof__(a), a, b)
#define max(a, b)		max_t(__typeof__(a), a, b)

static inline void *ERR_PTR(long err)
{
	return (void *)err;
}

static inline bool IS_ERR(const void *p)
{
	return (unsigned long)p >= (unsigned long)-4095;
}

static inline long PTR_ERR(const void *p)
{
	return (long)p;
}

static inline uint64_t rounddown_pow_of_two(uint64_t v)
{
	while (v & (v - 1))
		v &= v - 1;
	return v;
}

static inline void *memchr_inv(const void *p, int c, size_t n)
{
	const uint8_t *b = p;
	size_t i;

	for (i = 0; i < n; i++) {
		if (b[i] != (uint8_t)c)
			return (void *)(b + i);
	}
	return NULL;
}

/* Messages are a part of the trace */
extern int verbose;

#define trace(...)							\
	do {								\
		if (verbose)						\
			printf("      " __VA_ARGS__);			\
	} while (0)
#undef printk
#define KERN_ERR		""
#define KERN_INFO		""
#define KERN_WARNING		""
#define printk(...)		trace(__VA_ARGS__)
#define pr_err(fmt, id, ...)	trace("module: " fmt, ##__VA_ARGS__)
#define pr_info			pr_err
#define advfs_err(sb, fmt, ...)	trace("module: " fmt, ##__VA_ARGS__)
#define pr_err_ratelimited	pr_err

void warned(const char *file, int line);
#define WARN_ON_ONCE(x)							\
	({								\
		int _x = !!(x);						\
		if (_x)							\
			warned(__FILE__, __LINE__);			\
		_x;							\
	})

/* ------------------------------------------------------------------ */
/* Memory, bitmaps and lists                                          */
/* ------------------------------------------------------------------ */

#define GFP_KERNEL		0
#define GFP_NOFS		0
#define __GFP_NOFAIL		0
#define kmalloc(s, f)		malloc(s)
#define kzalloc(s, f)		calloc(1, s)
#define kcalloc(n, s, f)	calloc(n, s)
#define kvcalloc(n, s, f)	calloc(n, s)
#define krealloc(p, s, f)	realloc(p, s)
#define kfree			free
#define kvfree			free

#define bitmap_zalloc(n, f)	calloc(((n) + 63) / 64, 8)
#define bitmap_free		free
#define __set_bit(b, m)		((m)[(b) / 64] |= 1UL << ((b) % 64))
#define __clear_bit(b, m)	((m)[(b) / 64] &= ~(1UL << ((b) % 64)))
#define test_bit(b, m)		(((m)[(b) / 64] >> ((b) % 64)) & 1)
#define for_each_set_bit(b, m, n)					\
	for ((b) = 0; (b) < (n); (b)++)					\
		if (test_bit(b, m))

static inline bool bitmap_empty(const unsigned long *m, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++) {
		if (test_bit(i, m))
			return false;
	}
	return true;
}

/* Only freed blocks are in lists, and there are none */
struct list_head {
	struct list_head *next, *prev;
};
#define LIST_HEAD(n)		struct list_head n = { &n, &n }
#define INIT_LIST_HEAD(l)	((l)->next = (l)->prev = (l))
#define list_empty(l)		((l)->next == (l))
#define list_add_tail(n, h)						\
	do {								\
		(n)->prev = (h)->prev;					\
		(n)->next = (h);					\
		(h)->prev->next = (n);					\
		(h)->prev = (n);					\
	} while (0)
#define list_splice_init(a, b)	INIT_LIST_HEAD(a)
#define list_splice_tail_init(a, b)	INIT_LIST_HEAD(a)
#define list_for_each_entry_safe(r, n, h, m)				\
	for ((r) = NULL, (n) = NULL; 0;)

/* ------------------------------------------------------------------ */
/* Locks and work                                                     */
/* ------------------------------------------------------------------ */

struct mutex {
	int unused;
};
struct work_struct {
	int unused;
};
struct delayed_work {
	struct work_struct work;
};
struct workqueue_struct;
typedef struct {
	int unused;
} wait_queue_head_t;
typedef struct {
	int64_t v;
} atomic64_t;

#define atomic64_add(a, b)	((b)->v += (a))
#define atomic64_sub(a, b)	((b)->v -= (a))
#define atomic64_read(b)	((b)->v)
#define mutex_init(m)		((void)0)
#define mutex_lock(m)		((void)(m))
#define mutex_unlock(m)		((void)(m))
#define lockdep_assert_held(m)	((void)0)
#define init_waitqueue_head(w)	((void)0)
#define wait_event_timeout(w, c, t)	((void)0)
#define wake_up_all(w)		((void)0)
#define schedule_timeout_uninterruptible(t)	((void)0)
#define WQ_MEM_RECLAIM		0
#define WQ_UNBOUND		0
#define alloc_workqueue(...)	((struct workqueue_struct *)1)
#define destroy_workqueue(q)	((void)0)
#define INIT_WORK(w, f)		((void)(f))
#define INIT_DELAYED_WORK(w, f)	((void)(f))
#define to_delayed_work(w)	container_of(w, struct delayed_work, work)
#define queue_work(q, w)	((void)(w))
#define queue_delayed_work(q, w, t)	((void)0)
#define cancel_delayed_work_sync(w)	((void)0)
#define flush_work(w)		((void)0)

/* ------------------------------------------------------------------ */
/* Block layer, the functions are in sim.c                            */
/* ------------------------------------------------------------------ */

struct page;
struct block_device {
	void *bd_mapping;
};
struct bio {
	struct {
		sector_t bi_sector;
	} bi_iter;
	int op;
	int n;			/* number of AdvFS pages */
	void *v[256];
};
#define BIO_MAX_VECS		256
#define REQ_OP_READ		0
#define REQ_OP_WRITE		1
#define REQ_SYNC		0
#define REQ_META		0
#define REQ_PREFLUSH		2
#define REQ_FUA			4
#define bio_alloc(b, c, o, f)						\
	({								\
		struct bio *_b = calloc(1, sizeof(*_b));		\
		_b->op = (o);						\
		_b;							\
	})
#define virt_to_page(p)		((void *)(p))
#define offset_in_page(p)	0
#define __bio_add_page(b, p, l, o)	((b)->v[(b)->n++] = (p))
#define bio_put(b)		free(b)
#define invalidate_inode_pages2_range(...)	((void)0)

int submit_bio_wait(struct bio *bio);
int blkdev_issue_zeroout(struct block_device *b, sector_t sector,
    sector_t count, int gfp, int flags);
int blkdev_issue_flush(struct block_device *b);
uint64_t bdev_nr_bytes(struct block_device *b);

struct buffer_head {
	void *b_data;
	size_t b_size;
	bool dirty, held;
};
#define lock_buffer(b)		((void)0)
#define unlock_buffer(b)	((void)0)
#define mark_buffer_dirty(b)	((b)->dirty = true)
#define clear_buffer_dirty(b)	((b)->dirty = false)
#define clear_buffer_advfs_held(b)	((b)->held = false)
#define test_set_buffer_advfs_held(b)					\
	({								\
		bool _h = (b)->held;					\
		(b)->held = true;					\
		_h;							\
	})
#define get_bh(b)		((void)0)
#define brelse(b)		((void)0)

/* ------------------------------------------------------------------ */
/* The module                                                         */
/* ------------------------------------------------------------------ */

#define ADVFS_E_OK		0
#define ADVFS_R16(x)		(x)
#define ADVFS_R32(x)		(x)
#define ADVFS_W16(x)		(x)
#define ADVFS_W32(x)		(x)

/* build.sh takes the limits of the journal from the commit */
typedef u64 advfs_blk_t;	/* the old module has 32 bits */
#define advfs_blk_fits(b)	((b) <= U32_MAX)
#define advfs_blk_to_disk(b)	((uint32_t)(b))
#define advfs_vol_blks(v)	(bdev_nr_bytes((v)->bdev) / ADVFS_PGSZ)

#define ADVFS_VDS_ACTIVE	1

struct super_block {
	const char *s_id;
	void *s_fs_info;
};

struct advfs_ftx_rec {
	uint32_t agent_id;
	const void *redo_data;
	uint32_t redo_len;
};

struct advfs_ftx_slot;

struct advfs_ftx_agent {
	const char *name;
	int (*redo_fn)(struct super_block *sb, const void *data, uint32_t len);
	int (*undo_fn)(struct super_block *sb, const void *data, uint32_t len);
};

struct advfs_volume {
	struct {
		int (*write)(void *ctx, uint64_t off, const void *data,
		    size_t len);
		int (*read)(void *ctx, uint64_t off, void *data, size_t len);
		int (*flush)(void *ctx);
		void *ctx;
	} io;
	struct {
		struct super_block *sb;
	} kern_ctx;
	struct block_device *bdev;
	int state;
	uint32_t sbm_pg_count, vd_index, vd_blk_cnt;
	atomic64_t freeing;
};

struct advfs_run {
	struct list_head list;
	struct advfs_volume *vol;
	advfs_blk_t start;
	uint32_t count;
};

struct advfs_journal {
	advfs_blk_t log_blk;
	uint32_t log_pg_count, next_lsn, tail_pg, used_pgs;
	uint32_t commit_lsn, stable_lsn, disk_stable_lsn, dir_lsn;
	struct mutex log_lock;
	advfs_log_pg_t **batch;
	uint32_t batch_pages, batch_stable, groups;
	wait_queue_head_t group_wait;
	struct buffer_head **held;
	uint32_t nr_held;
	struct list_head freed, giving;
	struct delayed_work batch_work;
	struct work_struct give_work;
	bool active, unused, restart, failed, replaying;
};

struct advfs_sb_info {
	struct super_block *sb;
	struct advfs_volume *vols;
	uint32_t max_vd_index;
	bool norecovery, discard, orphans;
	struct {
		struct advfs_ftx_agent agents[256];
	} ftx;
	struct advfs_journal journal;
};

#define ADVFS_SB(s)		((struct advfs_sb_info *)(s)->s_fs_info)
#define advfs_log_vol(s)	(&(s)->vols[0])
#define advfs_extent_volume(s, i)	(&(s)->vols[(i) - 1])
#define sb_rdonly(s)		false

#define advfs_report_error(...)	((void)0)
#define advfs_extent_discard_give(...)	((void)0)
#define advfs_extent_alloc(...)	1
#define advfs_extent_free(...)	((void)0)
#define advfs_bmt_read_page(io, b, r)	0
#define advfs_mcell_find_rec(m, t)	({ (void)(m); NULL; })
#define advfs_agent_is_dir(a)	((a) == 2)
#define advfs_tag_rebuild_free_list(s)	0
#define advfs_sbm_init(v)	0
#define advfs_sbm_destroy_vol(v)	((void)0)
#define advfs_meta_check_maps(s)	0

void advfs_log_make_pg_safe(advfs_log_pg_t *pg);
void advfs_log_restore_pg(advfs_log_pg_t *pg);
int advfs_log_read_raw(struct advfs_sb_info *sbi, uint32_t pg,
    advfs_log_pg_t *buf);
int advfs_log_read_page(struct advfs_sb_info *sbi, uint32_t pg,
    advfs_log_pg_t *buf);
int advfs_log_init(struct advfs_sb_info *sbi);
int advfs_log_shutdown(struct advfs_sb_info *sbi);
int advfs_log_forget(struct advfs_sb_info *sbi);
bool advfs_log_is_clean_shutdown(struct advfs_sb_info *sbi);
int advfs_recovery(struct advfs_sb_info *sbi);
int advfs_log_force(struct advfs_sb_info *sbi);
int advfs_log_sync_now(struct advfs_sb_info *sbi);
void advfs_log_group_begin(struct advfs_sb_info *sbi);
void advfs_log_group_end(struct advfs_sb_info *sbi);
void advfs_log_setup(struct advfs_sb_info *sbi);
void advfs_log_destroy(struct advfs_sb_info *sbi);
void advfs_log_hold(struct advfs_sb_info *sbi, struct buffer_head *bh,
    const void *data);
int advfs_log_commit_transaction(struct advfs_sb_info *sbi, uint32_t txn_id,
    const struct advfs_ftx_rec *records, uint32_t nr,
    void (*apply)(struct advfs_sb_info *, struct advfs_ftx_slot *),
    struct advfs_ftx_slot *slot);

#endif /* ADVFS_LOGSIM_KERNEL_H */
