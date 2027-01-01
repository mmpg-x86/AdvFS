// SPDX-License-Identifier: GPL-2.0-only
/*
 * sim.c -- random histories with power cuts for the log of Tru64, see README.md
 */
#include <setjmp.h>
#include <stdarg.h>

#include "kernel.h"
#include "advfs_tru64_jnl.c"

static int verbose;
static u64 rng, seed;
static jmp_buf crashed;

void trace(const char *fmt, ...)
{
	va_list ap;

	if (!verbose)
		return;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

void sim_fail(const char *file, int line, const char *what)
{
	printf("seed %llu: %s:%d: %s\n", (unsigned long long)seed, file, line,
	    what);
	fflush(stdout);
	abort();
}

static u64 mix(u64 x)
{
	x ^= x >> 30;
	x *= 0xBF58476D1CE4E5B9ULL;
	x ^= x >> 27;
	x *= 0x94D049BB133111EBULL;
	return x ^ x >> 31;
}

static u32 rnd(u32 n)
{
	rng += 0x9E3779B97F4A7C15ULL;
	return mix(rng) % n;
}

static struct counts {
	long crashes, replays, txns, aborted, nested, records, errors, rounds,
	    memory, longest, freed, alone, damaged, unusable, back, told,
	    torn, torn_told, mixed, mixed_less, mixed_before, full,
	    full_seen;
} count;

/* ------------------------------------------------------------------ */
/* Memory                                                             */
/* ------------------------------------------------------------------ */

struct mem {
	struct list_head list;
	u64 data[];
};
static LIST_HEAD(mems);
static u32 alloc_fails;			/* 0: never */

void *sim_alloc(size_t len, bool zero)
{
	struct mem *m;

	if (alloc_fails && --alloc_fails == 0) {
		count.memory++;
		return NULL;
	}
	m = malloc(sizeof(*m) + len);
	memset(m->data, zero ? 0 : 0xAA, len);
	list_add_tail(&m->list, &mems);
	return m->data;
}

void sim_free(const void *p)
{
	struct mem *m;

	if (!p)
		return;
	m = container_of(p, struct mem, data);
	list_del_init(&m->list);
	free(m);
}

/* During the replay write test, check ownership at the exact point
 * where the shrinker is allowed to remove an idle buffer again. */
static struct xarray *watched;
static struct t64_buf *selected;

void sim_xa_unlock(struct xarray *x)
{
	CHECK(x->locked);
	if (x == watched && selected) {
		CHECK(selected->refs.v > 1);
		selected = NULL;
	}
	x->locked = false;
}

static u32 xa_pos(const struct xarray *x, unsigned long index)
{
	u32 i = 0;

	while (i < x->n && x->e[i].index < index)
		i++;
	return i;
}

void *xa_find(const struct xarray *x, unsigned long *index, unsigned long last,
    int what)
{
	u32 i = xa_pos(x, *index);

	(void)what;
	if (i == x->n || x->e[i].index > last)
		return NULL;
	if (x == watched) {
		CHECK(x->locked);
		selected = x->e[i].p;
	}
	*index = x->e[i].index;
	return x->e[i].p;
}

void *xa_load(const struct xarray *x, unsigned long index)
{
	unsigned long i = index;

	return xa_find(x, &i, index, 0);
}

void *xa_erase(struct xarray *x, unsigned long index)
{
	u32 i = xa_pos(x, index);
	void *old = xa_load(x, index);

	if (old)
		memmove(&x->e[i], &x->e[i + 1],
		    (--x->n - i) * sizeof(x->e[0]));
	return old;
}

void *xa_store(struct xarray *x, unsigned long index, void *p, gfp_t gfp)
{
	void *old = xa_erase(x, index), *e;
	u32 i = xa_pos(x, index);

	(void)gfp;
	if (x->n == x->max) {
		e = sim_alloc((x->max + 64) * sizeof(x->e[0]), false);
		if (!e)
			return ERR_PTR(-ENOMEM);
		if (x->n)
			memcpy(e, x->e, x->n * sizeof(x->e[0]));
		sim_free(x->e);
		x->e = e;
		x->max += 64;
	}
	memmove(&x->e[i + 1], &x->e[i], (x->n++ - i) * sizeof(x->e[0]));
	x->e[i].index = index;
	x->e[i].p = p;
	return old;
}

void xa_destroy(struct xarray *x)
{
	sim_free(x->e);
	xa_init(x);
}

/* ------------------------------------------------------------------ */
/* The volumes                                                        */
/* ------------------------------------------------------------------ */

#define VOLS		2
#define LOG_PAGES	512
#define MAX_META	160		/* pages of metadata */
#define DATA		4096		/* places for file data */
#define DATA_LEN	512
#define LOG_START	3U		/* in blocks, not at a whole page */
#define META_START	(LOG_START + LOG_PAGES * T64_PG_BLKS + 5)
#define DATA_START	(META_START + MAX_META * T64_PG_BLKS)
#define VOL_BLKS	(DATA_START + DATA)
#define MAX_OPS		8192

struct op {
	u32 vd;
	bool arrived;			/* it is in the cache of the volume */
	u64 off;
	u32 len;
	u8 *copy;
	struct bio *bio;		/* NULL: not from a bio */
};

static u8 disk[VOLS + 1][VOL_BLKS * T64_BLK];
static struct block_device bdevs[VOLS + 1];
static struct op ops[MAX_OPS];		/* that are not durable, by age */
static u32 nr_ops;
static u32 vols, log_vd;
static u32 metas;			/* pages that this history uses */
static long steps, crash_at;		/* 0: never */
static u32 io_fails;			/* 0: never */
static bool has_failed;

static void op_drop(u32 i)
{
	free(ops[i].copy);
	memmove(&ops[i], &ops[i + 1], (--nr_ops - i) * sizeof(ops[0]));
}

static void op_apply(u32 i)
{
	memcpy(disk[ops[i].vd] + ops[i].off, ops[i].copy, ops[i].len);
	op_drop(i);
}

/* Each write is on the disk, or lost, or some of its blocks are there */
static void power_cut(void)
{
	while (nr_ops) {
		const struct op *o = &ops[0];
		u32 how = rnd(4), at;

		if (how == 0) {
			op_drop(0);
		} else if (how == 1) {
			op_apply(0);
		} else {
			for (at = 0; at < o->len; at += T64_BLK)
				if (rnd(2))
					memcpy(disk[o->vd] + o->off + at,
					    o->copy + at, T64_BLK);
			op_drop(0);
		}
	}
}

static void step(void)
{
	if (++steps == crash_at) {
		trace("CRASH\n");
		power_cut();
		longjmp(crashed, 1);
	}
}

static void flush(u32 vd)
{
	u32 i;

	for (i = 0; i < nr_ops; i++)
		if (ops[i].vd == vd && ops[i].arrived)
			op_apply(i--);
}

static bool fails(void)
{
	if (!io_fails || --io_fails)
		return false;
	trace("a write fails\n");
	io_fails = rnd(2);		/* and the next one */
	count.errors++;
	return has_failed = true;
}

static struct op *op_add(u32 vd, u64 off, const void *data, u32 len)
{
	struct op *o = &ops[nr_ops++];
	u32 i;

	CHECK(nr_ops < MAX_OPS && off + len <= sizeof(disk[0]));
	for (i = 0; i < nr_ops - 1; i++)
		CHECK(ops[i].arrived || ops[i].vd != vd ||
		    ops[i].off + ops[i].len <= off || off + len <= ops[i].off);
	*o = (struct op){ .vd = vd, .off = off, .len = len,
		.copy = malloc(len) };
	memcpy(o->copy, data, len);
	return o;
}

struct bio *bio_alloc(struct block_device *bdev, int n, blk_opf_t op, gfp_t gfp)
{
	const u32 saved = alloc_fails;
	struct bio *bio;

	CHECK(n == 1 && gfp == GFP_NOFS);
	alloc_fails = 0;		/* there is a reserve */
	bio = sim_alloc(sizeof(*bio), true);
	alloc_fails = saved;
	bio->bi_bdev = bdev;
	bio->op = op;
	return bio;
}

static void check_record(u32 page, const advfs_log_pg_t *pg);

void submit_bio(struct bio *bio)
{
	const u64 off = bio->bi_iter.bi_sector * T64_BLK;
	const u32 vd = bio->bi_bdev->vd;

	if (bio->op & REQ_PREFLUSH)
		flush(vd);
	if (vd == log_vd && off < META_START * T64_BLK)
		check_record((off / T64_BLK - LOG_START) / T64_PG_BLKS,
		    bio->data);
	op_add(vd, off, bio->data, bio->len)->bio = bio;
	step();
}

static void other_txn(void);

/* The writes arrive in any order, and other programs go on */
void wait_for_completion_io(struct completion *c)
{
	while (!c->done) {
		u32 i = rnd(nr_ops);
		struct bio *bio = ops[i].bio;

		if (rnd(8) == 0)
			other_txn();
		if (ops[i].arrived)
			continue;
		CHECK(!memcmp(bio->data, ops[i].copy, bio->len));
		ops[i].arrived = true;
		ops[i].bio = NULL;
		if (fails()) {
			bio->bi_status = EIO;
			if (rnd(2))
				op_drop(i);
		} else if (bio->op & REQ_FUA) {
			u32 k;

			/* With what it covers */
			for (k = 0; k < i; k++) {
				if (ops[k].arrived && ops[k].vd == ops[i].vd &&
				    ops[k].off == ops[i].off) {
					op_drop(k--);
					i--;
				}
			}
			op_apply(i);
		}
		bio->bi_end_io(bio);
		step();
	}
}

int blkdev_issue_flush(struct block_device *bdev)
{
	step();
	if (fails())
		return -EIO;
	flush(bdev->vd);
	step();
	return 0;
}

static void vol_read(u32 vd, u64 off, void *buf, u32 len)
{
	u32 i;

	memcpy(buf, disk[vd] + off, len);
	for (i = 0; i < nr_ops; i++) {
		const struct op *o = &ops[i];
		u64 a = max(o->off, off), e = min(o->off + o->len, off + len);

		if (o->vd == vd && o->arrived && a < e)
			memcpy((u8 *)buf + (a - off), o->copy + (a - o->off),
			    e - a);
	}
}

int bdev_rw_virt(struct block_device *bdev, u64 sector, void *data, size_t len,
    blk_opf_t op)
{
	const u64 off = sector * T64_BLK;

	CHECK(!watched || !watched->locked);
	if (!(op & REQ_OP_WRITE)) {
		vol_read(bdev->vd, off, data, len);
		return 0;
	}
	if (fails())
		return -EIO;
	op_add(bdev->vd, off, data, len)->arrived = true;
	step();
	return 0;
}

/* ------------------------------------------------------------------ */
/* The domain: which pages belong to which file                       */
/* ------------------------------------------------------------------ */

static struct super_block sb = { .s_id = "sim" };
static struct t64_sb ts;
static struct t64_vol vol[VOLS + 1];
struct task_struct *current = (void *)1;
static bool in_step;			/* there is a transaction that commits */

/* The pages go round: BMT of the reserved files, bitmap, tag directory of the
 * filesets, BMT, tag directory of a fileset, files */
#define KINDS		8
#define SET_TAG		1

static u32 meta_vd(u32 n)
{
	const u32 kind = n % KINDS;

	/* The tag directory of the filesets is only on one volume */
	return kind == 2 ? 1 : n / KINDS % vols + 1;
}

/* Two files on different volumes have pages with the same numbers */
static u32 meta_page(u32 n)
{
	return n / KINDS;
}

static u32 meta_blk(u32 n)
{
	return META_START + n * T64_PG_BLKS;
}

static void meta_tags(u32 n, advfs_tag_t *set, advfs_tag_t *tag)
{
	const u32 kind = n % KINDS;

	set->num = kind <= 4 ? ADVFS_W32(-2U) : ADVFS_W32(SET_TAG);
	set->seq = ADVFS_W32(kind <= 4 ? 0 : 1);
	tag->seq = ADVFS_W32(1);
	if (kind < 4)
		tag->num = ADVFS_W32(-(meta_vd(n) * T64_RSVD_TAGS +
		    (kind == 3 ? T64_CELL_BMT : kind)));
	else
		tag->num = ADVFS_W32(kind == 4 ? SET_TAG : kind);
}

struct t64_vol *t64_vol(struct super_block *s, u32 vd)
{
	(void)s;
	return vd && vd <= vols ? &vol[vd] : NULL;
}

/* A map only has the kind of the file. Here the log has the kind KINDS. */
int t64_load_map(struct super_block *s, bool rsvd, u32 vd, u32 mcid,
    struct t64_map *map)
{
	(void)s;
	map->stripe = sim_alloc(1, true);
	if (!map->stripe)
		return -ENOMEM;
	map->stripes = 1;
	if (rsvd && mcid == 3) {
		CHECK(vd == log_vd);
		map->segment = KINDS;
		map->pages = LOG_PAGES;
	} else {
		map->segment = rsvd ? (mcid == T64_CELL_BMT ? 3 : mcid) : mcid;
		map->pages = MAX_META / KINDS;
	}
	map->stripes = vd;
	return 0;
}

void t64_map_free(struct t64_map *map)
{
	sim_free(map->stripe);
	memset(map, 0, sizeof(*map));
}

void t64_file_free(struct t64_file *file)
{
	t64_map_free(&file->map);
}

bool t64_map_lookup(const struct t64_map *map, u32 page, u32 *vd, u32 *blk,
    u32 *cnt, bool *perm)
{
	const u32 n = page * KINDS + map->segment;

	*perm = false;
	*cnt = 1;
	if (!map->stripe || page >= map->pages)
		return false;
	if (map->segment == KINDS) {
		*vd = log_vd;
		*blk = LOG_START + page * T64_PG_BLKS;
		return true;
	}
	*vd = meta_vd(n);
	*blk = meta_blk(n);
	/* A reserved file has pages only on its own volume */
	CHECK(n % KINDS > 3 || *vd == map->stripes);
	return true;
}

bool t64_file_lookup(const struct t64_file *file, u32 page, u32 *vd, u32 *blk,
    u32 *cnt)
{
	bool perm;

	return t64_map_lookup(&file->map, page, vd, blk, cnt, &perm);
}

int t64_tag_pages(struct super_block *s, const struct t64_file *dir, u32 *pages)
{
	(void)s;
	CHECK(dir->map.segment == 2 || dir->map.segment == 4);
	*pages = 1;
	return 0;
}

int t64_tag_lookup(struct super_block *s, const struct t64_file *dir,
    u32 pages, u32 tag, u32 *seq, u32 *vd, u32 *mcid)
{
	(void)s;
	CHECK(pages == 1);
	*vd = 1;
	*seq = 1;
	*mcid = dir->map.segment == 2 ? 4 : tag;
	return 0;
}

int t64_read_mcell(struct super_block *s, bool rsvd, u32 vd, u32 mcid,
    struct t64_mcell *mc)
{
	(void)s;
	CHECK(!rsvd && vd == 1);
	mc->tag.num = mcid == 4 ? SET_TAG : mcid;
	mc->tag.seq = 1;
	mc->set_tag.num = mcid == 4 ? -2U : SET_TAG;
	return 0;
}

const void *t64_find_in_chain(struct super_block *s, bool rsvd, u32 vd,
    u32 mcid, u8 type, size_t least, size_t *len, struct t64_mcell *mc)
{
	(void)s, (void)rsvd, (void)vd, (void)mcid, (void)least, (void)len;
	CHECK(type == T64_BSR_ATTR);
	return mc;
}

bool t64_is_logged(const struct t64_bf_attr *attr)
{
	(void)attr;
	return true;
}

void advfs_report_error(struct super_block *s, int error)
{
	(void)s, (void)error;
	CHECK(has_failed);
}

/* ------------------------------------------------------------------ */
/* What has to be there                                               */
/* ------------------------------------------------------------------ */

/* A part of a page, or file data if len is 0 */
struct action {
	u32 txn, n;
	bool gone;			/* the file data are not needed any more */
	u32 off, len;
	u64 value;
};

static u8 base[MAX_META][ADVFS_PGSZ];	/* before the first action */
static u8 now[MAX_META][ADVFS_PGSZ];
static struct action *acts;
static const __le32 domain_id[2] = { 0x1234, 0x5678 };
static bool was_clean;			/* the last mount ended with an unmount */
static u32 nr_acts, max_acts;
static u32 last_txn, durable_txn, nr_data;
static bool freed[DATA];		/* file data with an action "gone" */

static void fill(u8 *p, u32 len, u64 value)
{
	u32 i;

	for (i = 0; i < len; i++)
		p[i] = mix(value + i / 8) >> (i % 8 * 8);
}

static void note(struct action a)
{
	if (nr_acts == max_acts) {
		max_acts = max_acts * 2 + 1024;
		acts = realloc(acts, max_acts * sizeof(a));
	}
	acts[nr_acts++] = a;
}

/* Does the domain have the contents of @want after this transaction? */
static bool same(u8 (*want)[ADVFS_PGSZ], u32 *bad)
{
	static u8 buf[ADVFS_PGSZ];
	u32 i;

	for (i = 0; i < metas; i++) {
		CHECK(!t64_page_read(&vol[meta_vd(i)], meta_blk(i), 0, buf,
		    sizeof(buf)));
		if (memcmp(buf, want[i], sizeof(buf))) {
			*bad = i;
			return false;
		}
	}
	return true;
}

/* The state after some transaction from durable_txn to last_txn is there, and
 * all data that belong to that */
static void check_replayed(void)
{
	static u8 found[MAX_META][ADVFS_PGSZ];
	u8 want[DATA_LEN], buf[DATA_LEN];
	u32 i, k, txn, at = 0, bad = 0;

	for (i = 0; i < metas; i++)
		CHECK(!t64_page_read(&vol[meta_vd(i)], meta_blk(i), 0, found[i],
		    ADVFS_PGSZ));
	for (txn = 0; txn <= last_txn; txn++) {
		for (; at < nr_acts && acts[at].txn <= txn; at++)
			if (acts[at].len)
				fill(base[acts[at].n] + acts[at].off,
				    acts[at].len, acts[at].value);
		if (txn < durable_txn)
			continue;
		for (bad = 0; bad < metas; bad++)
			if (memcmp(found[bad], base[bad], ADVFS_PGSZ))
				break;
		if (bad == metas)
			break;
	}
	if (txn > last_txn) {
		printf("seed %llu: page %u is not that after %u to %u\n",
		    (unsigned long long)seed, bad, durable_txn, last_txn);
		sim_fail(__FILE__, __LINE__, "wrong contents");
	}
	memset(freed, 0, sizeof(freed));
	for (k = 0; k < at; k++)
		if (acts[k].gone)
			freed[acts[k].n] = true;
	for (k = 0; k < at; k++) {
		if (acts[k].len || freed[acts[k].n])
			continue;
		fill(want, sizeof(want), acts[k].value);
		vol_read(acts[k].n % vols + 1, (u64)(DATA_START + acts[k].n) *
		    T64_BLK, buf, sizeof(buf));
		CHECK(!memcmp(want, buf, sizeof(buf)) || !"file data are lost");
	}
	trace("state after %u, from %u to %u\n", txn, durable_txn, last_txn);
	/* From here on, that is the past */
	nr_acts = 0;
	last_txn = durable_txn = 0;
	memset(freed, 0, sizeof(freed));
	memcpy(now, base, sizeof(now));
}

/* Tru64 stops if a recovery needs half of the log, or more */
static void check_record(u32 page, const advfs_log_pg_t *pg)
{
	const u32 start = ADVFS_R16(pg->hdr.firstLogRec.page);
	const u32 live = (page + LOG_PAGES - start) % LOG_PAGES;

	CHECK(page < LOG_PAGES && start < LOG_PAGES);
	CHECK(live < LOG_PAGES / 2);
	if (live > count.longest)
		count.longest = live;
	count.records++;
	if (!page)
		count.rounds++;
}

/* ------------------------------------------------------------------ */
/* Histories                                                          */
/* ------------------------------------------------------------------ */

static u32 hot;				/* most transactions change these */
static bool big;			/* there are large changes */

/* File data that belong to this transaction. With @sync there is none for them, but
 * somebody waits until they are durable. */
static void write_data(u32 txn, bool sync)
{
	u8 buf[DATA_LEN];
	const u64 value = mix(rng);
	const u32 n = nr_data++;

	fill(buf, sizeof(buf), value);
	op_add(n % vols + 1, (u64)(DATA_START + n) * T64_BLK, buf,
	    sizeof(buf))->arrived = true;
	if (sync && t64_jnl_sync(&sb)) {
		CHECK(has_failed);
		return;
	}
	if (sync) {
		durable_txn = txn;
		txn = last_txn;		/* there can be more now */
	}
	note((struct action){ .txn = txn, .n = n, .value = value });
	step();
}

/* The place of file data that a transaction frees */
struct run {
	struct list_head list;
	u32 n;
};

/* Another file gets it at once, and writes to it. That is not lost if the power
 * is, but the transaction before must not be lost either. */
void t64_runs_done(struct list_head *runs, bool give)
{
	struct run *r, *next;

	list_for_each_entry_safe(r, next, runs, list) {
		u8 buf[DATA_LEN];

		if (give) {
			fill(buf, sizeof(buf), mix(r->n));
			op_add(r->n % vols + 1, (u64)(DATA_START + r->n) *
			    T64_BLK, buf, sizeof(buf))->arrived = true;
			count.freed++;
		}
		list_del(&r->list);
		sim_free(r);
	}
}

/* Only file data are freed here, and the log has no buffers for those */
void t64_runs_forget(struct t64_jnl *j, const struct list_head *runs)
{
	const struct run *r;

	(void)j;
	list_for_each_entry(r, runs, list) {
		u32 blk = DATA_START + r->n;

		CHECK(!t64_buf_next(&vol[r->n % vols + 1], &blk,
		    DATA_START + r->n));
	}
}

static void free_data(u32 txn)
{
	const struct action *a = nr_acts ? &acts[rnd(nr_acts)] : NULL;
	struct run *r;

	if (!a || a->len || a->txn >= txn || freed[a->n])
		return;
	r = sim_alloc(sizeof(*r), false);
	r->n = a->n;
	freed[r->n] = true;
	t64_txn_add_run(&sb, &r->list);
	note((struct action){ .txn = txn, .n = r->n, .gone = true });
}

/* All changes are in their places, for a program that does not know the log */
static void check_places(void)
{
	static u8 buf[ADVFS_PGSZ];
	u32 i;

	CHECK(list_empty(&ts.jnl->batch) && list_empty(&ts.jnl->pinned));
	for (i = 0; i < metas; i++) {
		vol_read(meta_vd(i), (u64)meta_blk(i) * T64_BLK, buf,
		    sizeof(buf));
		CHECK(!memcmp(buf, now[i], sizeof(buf)));
	}
}

static void check_read(u32 n)
{
	static u8 buf[ADVFS_PGSZ];
	struct task_struct *me = current;

	/* The transaction sees its changes, others do not */
	CHECK(!t64_page_read(&vol[meta_vd(n)], meta_blk(n), 0, buf,
	    sizeof(buf)));
	CHECK(!memcmp(buf, now[n], sizeof(buf)));
	current = (void *)2;
	CHECK(!t64_page_copy(&vol[meta_vd(n)], meta_blk(n), buf));
	CHECK(!memcmp(buf, vol[meta_vd(n)].bufs.n ? ((struct t64_buf *)
	    xa_load(&vol[meta_vd(n)].bufs, meta_blk(n)))->data : buf,
	    sizeof(buf)));
	current = me;
}

static void transaction(bool alone)
{
	const u32 most = 1 + rnd(rnd(4) ? 4 : T64_TXN_PAGES);
	static u8 undo[MAX_META][ADVFS_PGSZ];
	bool abort = rnd(10) == 0;
	advfs_tag_t set, tag;
	u32 i, k, n, first;
	int err;

	if (nr_data < DATA && rnd(4) == 0)
		write_data(last_txn + 1, false);
	err = alone ? t64_txn_begin_alone(&sb, most) :
	    t64_txn_begin(&sb, most);
	if (err) {
		CHECK(err == -EIO && has_failed);
		return;
	}
	first = nr_acts;
	memcpy(undo, now, sizeof(undo));
	for (i = 0; i < most; i++) {
		u8 *p;

		n = rnd(rnd(8) ? hot : metas);
		meta_tags(n, &set, &tag);
		if (rnd(200) == 0)
			alloc_fails = 1 + rnd(3);
		p = t64_txn_page(&sb, &vol[meta_vd(n)], meta_blk(n), &set, &tag,
		    meta_page(n));
		alloc_fails = 0;
		if (IS_ERR(p)) {
			CHECK(PTR_ERR(p) == -ENOMEM);
			abort = true;
			break;
		}
		CHECK(!memcmp(p, now[n], ADVFS_PGSZ));
		for (k = rnd(4); k; k--) {
			struct action a = { .txn = last_txn + 1, .n = n,
				.value = mix(rng) };

			a.off = rnd(ADVFS_PGSZ);
			a.len = big && rnd(2) ? ADVFS_PGSZ : 60;
			a.len = 1 + rnd(min(ADVFS_PGSZ - a.off, a.len));
			if (big && rnd(4) == 0) {
				a.off = 0;
				a.len = ADVFS_PGSZ;
			}
			fill(p + a.off, a.len, a.value);
			fill(now[n] + a.off, a.len, a.value);
			note(a);
		}
		if (rnd(20) == 0)
			check_read(n);
	}
	/* A transaction without a change cannot be told from the one before */
	for (i = nr_acts > first ? rnd(4) : 0; i > 1; i--)
		free_data(last_txn + 1);
	if (abort) {
		while (nr_acts > first)
			if (acts[--nr_acts].gone)
				freed[acts[nr_acts].n] = false;
		if (alone)
			t64_txn_abort_alone(&sb);
		else
			t64_txn_abort(&sb);
		memcpy(now, undo, sizeof(now));
		count.aborted++;
		return;
	}
	last_txn++;
	count.txns++;
	if (!alone) {
		t64_txn_commit(&sb);
		return;
	}
	count.alone++;
	err = t64_txn_commit_alone(&sb);
	CHECK(!err || (err == -EIO && has_failed));
	if (!err) {
		/* Without a change there is no record, and no flush either */
		if (nr_acts > first)
			durable_txn = last_txn;
		check_places();
	}
}

/* While somebody waits for the log */
static void other_txn(void)
{
	struct t64_jnl *j = ts.jnl;

	/* It would wait too */
	if (in_step || !j || j->trans.held || j->failed ||
	    advfs_t64_rec_pages(j->words + T64_TXN_PAGES * PAGE_WORDS) >
	    j->max_rec)
		return;
	in_step = true;
	transaction(false);
	in_step = false;
	count.nested++;
}

/* See build.sh */
int t64_replay_fsck(struct super_block *s, bool clean, struct t64_log_end *end);
static int (*replay)(struct super_block *s, bool clean,
    struct t64_log_end *end) = t64_replay;

/* Mount without writing: what is there? @end is for t64_jnl_start(). */
static int mount_ro(struct t64_log_end *end)
{
	u32 i;
	int err;

	memset(&ts, 0, sizeof(ts));
	sb.s_fs_info = &ts;
	ts.version = 4;
	ts.set_dir_tag = -(1 * T64_RSVD_TAGS + 2);
	ts.log_tag = -(log_vd * T64_RSVD_TAGS + 3);
	memcpy(ts.domain_id, domain_id, sizeof(domain_id));
	err = t64_bufs_init(&sb, &ts.bufs);
	if (err)
		return err;
	for (i = 1; i <= vols; i++) {
		memset(&vol[i], 0, sizeof(vol[i]));
		vol[i].bdev = &bdevs[i];
		vol[i].all_bufs = &ts.bufs;
		ts.vol[i] = &vol[i];
	}
	count.replays++;
	return replay(&sb, was_clean, end);
}

static void unmount(void)
{
	u32 i;

	if (ts.bufs.shrinker)
		t64_bufs_exit(&ts.bufs);
	for (i = 1; i <= vols; i++) {
		t64_map_free(&vol[i].rbmt);
		t64_map_free(&vol[i].bmt);
		if (vol[i].all_bufs)
			t64_vol_free_bufs(&vol[i]);
	}
	CHECK(!ts.bufs.count && list_empty(&mems));
}

static void shrink(void)
{
	struct shrink_control sc = { .nr_to_scan = 1 + rnd(50) };
	unsigned long n = ts.bufs.shrinker->count_objects(ts.bufs.shrinker,
	    &sc);

	if (n != SHRINK_EMPTY)
		ts.bufs.shrinker->scan_objects(ts.bufs.shrinker, &sc);
}

/* Until it is unmounted, or until the computer crashes */
static void use(int txns)
{
	int err;

	while (txns-- && !has_failed) {
		struct t64_jnl *j = ts.jnl;
		const u32 before = last_txn;

		transaction(rnd(40) == 0);
		if (rnd(8) == 0)
			shrink();
		if (j->work.pending && rnd(30) == 0) {
			j->work.pending = false;
			j->work.work.fn(&j->work.work);
		}
		CHECK(j->work.pending || list_empty(&j->batch) || has_failed ||
		    before == last_txn);
		if (rnd(10) == 0) {
			const u32 txn = last_txn;

			err = rnd(10) ? t64_jnl_sync(&sb) :
			    t64_jnl_clean(&sb);
			CHECK(!err || (err == -EIO && has_failed));
			if (!err)
				durable_txn = txn;
		}
		if (nr_data < DATA && rnd(20) == 0 && !has_failed)
			write_data(last_txn, true);
		CHECK(!list_empty(&j->batch) || !j->words);
		/* One batch more can come during the I/O */
		CHECK(j->nr_pinned <= MAX_PINNED + metas / 2);
	}
}

static void reset_all(void)
{
	struct mem *m, *next;

	list_for_each_entry_safe(m, next, &mems, list)
		sim_free(m->data);
	while (nr_ops)
		op_drop(0);
	alloc_fails = io_fails = 0;
	in_step = false;
	current = (void *)1;
}

static void look(struct t64_log_end *end)
{
	int err;

	crash_at = 0;
	err = mount_ro(end);
	CHECK(!err && !end->skipped);
	/* A crash alone is no damage */
	CHECK(!end->newer && !end->unsure);
	check_replayed();
}

/* All pages get to their places, but the recovery would still begin with the
 * oldest of them. */
static bool place_all(void)
{
	struct t64_jnl *j = ts.jnl;
	int err;

	mutex_lock(&j->io);
	mutex_lock(&j->trans);
	do {
		err = t64_step(j, true, false, true);
	} while (!err && !list_empty(&j->pinned) && j->nr_pinned > MAX_PLACE);
	mutex_unlock(&j->trans);
	mutex_unlock(&j->io);
	return !err && !has_failed;
}

/*
 * Make a page of the log look as if Tru64 had written it: behind the record of
 * the module there is one more, of a transaction that changes nothing. False if
 * it has no room, or is not the whole record.
 */
static bool make_tru64(advfs_log_pg_t *pg)
{
	const u32 words = ADVFS_LOG_REC_HDR_WORDS + sizeof(advfs_t64_done_t) / 4;
	advfs_log_rec_hdr_t *first = (void *)pg->data, *rh;
	const u32 at = first->wordCnt;
	u32 i;

	if (!pg->hdr.thisPageLSN.num || first->segment || pg->hdr.curLastRec ||
	    at < words || at > ADVFS_DATA_WORDS_PG - words)
		return false;
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++)
		memcpy((u8 *)pg + i * T64_BLK, &pg->trlr.lsnOverwriteVal[i - 1],
		    sizeof(u32));
	rh = (void *)&pg->data[at];
	memcpy(rh, first, words * 4);
	rh->wordCnt = words;
	rh->clientWordCnt = words - ADVFS_LOG_REC_HDR_WORDS;
	first->nextRec = first->firstSeg;
	first->nextRec.offset = at;
	rh->prevRec = first->firstSeg;
	rh->firstSeg = first->nextRec;
	pg->hdr.prevLastRec = 0;
	pg->hdr.curLastRec = at;
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++) {
		memcpy(&pg->trlr.lsnOverwriteVal[i - 1], (u8 *)pg + i * T64_BLK,
		    sizeof(u32));
		memcpy((u8 *)pg + i * T64_BLK, &pg->hdr.thisPageLSN,
		    sizeof(u32));
	}
	return true;
}

static advfs_log_pg_t *log_page(u32 page)
{
	return (void *)(disk[log_vd] + (LOG_START + page % LOG_PAGES *
	    T64_PG_BLKS) * T64_BLK);
}

/* The page where a replay begins that ends with this one */
static u32 replay_start(u32 end)
{
	const advfs_log_rec_hdr_t *rh = (void *)log_page(end)->data;
	const advfs_t64_done_t *done;

	done = (void *)&log_page(rh->firstSeg.page)->data[ADVFS_LOG_REC_HDR_WORDS];
	return done->redo.page;
}

/*
 * A page of the log is damaged, and now @page is from Tru64. Then only the rule
 * of fsck_advfs counts, or nothing changes if the replay begins behind that page.
 * @was: what was found without it.
 */
static void mixed(u32 page, const struct t64_log_end *was)
{
	const u32 start = replay_start(was->page);
	const bool before = (page + LOG_PAGES - start) % LOG_PAGES >=
	    LOG_PAGES / 2;
	advfs_log_pg_t *pg = log_page(page);
	static advfs_log_pg_t old;
	static struct t64_log_end end, fsck;
	int err;

	old = *pg;
	if (!make_tru64(pg))
		return;
	err = mount_ro(&end);
	unmount();
	replay = t64_replay_fsck;
	CHECK(mount_ro(&fsck) == err);
	replay = t64_replay;
	unmount();
	*pg = old;
	if (err)
		return;
	trace("with page %u from Tru64, %u seen\n", page % LOG_PAGES, end.newer);
	if (before) {
		CHECK(end.newer == was->newer && end.unsure == was->unsure);
		count.mixed_before += end.newer > fsck.newer;
		return;
	}
	CHECK(end.newer == fsck.newer && end.unsure == fsck.unsure);
	count.mixed++;
	count.mixed_less += end.newer < was->newer;
}

/*
 * The log is damaged, and now the last block of its newest page @page is lost
 * too. Then the page before it is the newest one that is complete. Tru64 can
 * write many small records to a page. The record of @page must be seen in the
 * same way if the page before is full of them, and if more are in front of it.
 */
static void full_page(u32 page)
{
	const u32 most = ADVFS_DATA_WORDS_PG / (ADVFS_LOG_REC_HDR_WORDS +
	    sizeof(advfs_t64_done_t) / 4);
	advfs_log_pg_t *pg = log_page(page);
	const u32 lsn = pg->hdr.thisPageLSN.num;
	advfs_log_rec_hdr_t *rh = (void *)pg->data;
	static advfs_log_pg_t old;
	static struct t64_log_end end, full;
	u32 i, w, next;
	int err;

	old = *pg;
	memset((u8 *)pg + (ADVFS_PGSZ_IN_BLKS - 1) * T64_BLK, 0, T64_BLK);
	err = mount_ro(&end);
	unmount();
	if (!err) {
		next = advfs_t64_lsn_add(lsn, most - 1);
		pg->hdr.thisPageLSN.num = next;
		rh->lsn.num = advfs_t64_lsn_add(next, most / 2);
		for (i = 1; i < ADVFS_PGSZ_IN_BLKS - 1; i++) {
			memcpy(&w, (u8 *)pg + i * T64_BLK, sizeof(w));
			w = next | (w & 1);
			memcpy((u8 *)pg + i * T64_BLK, &w, sizeof(w));
		}
		CHECK(!mount_ro(&full));
		unmount();
		trace("with %u records more before that of page %u, %u seen\n",
		    most - 1 + most / 2, page, full.newer);
		CHECK(full.newer == end.newer && full.unsure == end.unsure);
		count.full++;
		count.full_seen += full.newer != 0;
	}
	*pg = old;
}

/* After a crash a page of the log is damaged. Does the replay see it if it puts
 * pages back that the disk has? @all: the disk has all of them. */
static void damage(const struct t64_log_end *good, bool all)
{
	static u8 found[ADVFS_PGSZ], old[ADVFS_PGSZ];
	const u32 dist = rnd(4);
	const bool torn = rnd(2);
	const u32 page = (good->page + LOG_PAGES - dist) % LOG_PAGES;
	u8 *pg = (void *)log_page(page);
	static struct t64_log_end end;
	static u32 i, back;
	int err;

	unmount();
	memcpy(old, pg, sizeof(old));
	if (torn)		/* as if the last block was not written */
		pg[(ADVFS_PGSZ_IN_BLKS - 1) * T64_BLK] ^= 1;
	else
		memset(pg + (1 + rnd(ADVFS_PGSZ_IN_BLKS - 1)) * T64_BLK, 0,
		    T64_BLK);
	err = mount_ro(&end);
	CHECK(!err || err == -EUCLEAN);
	count.damaged++;
	count.unusable += err != 0;
	for (i = back = 0; i < metas && !err; i++) {
		const u8 *d = disk[meta_vd(i)] + (u64)meta_blk(i) * T64_BLK;

		CHECK(!t64_page_read(&vol[meta_vd(i)], meta_blk(i), 0, found,
		    sizeof(found)));
		back += !memcmp(d, now[i], ADVFS_PGSZ) &&
		    memcmp(d, found, ADVFS_PGSZ);
	}
	/* Nothing can show that the newest page was there */
	if (back && dist && all) {
		count.back++;
		count.told += end.newer || end.unsure;
		if (torn && dist == 1) {
			count.torn++;
			count.torn_told += end.newer || end.unsure;
		}
	}
	trace("page %u of the log is damaged, %u pages go back, %u seen\n",
	    page, back, end.newer);
	unmount();
	if (!err) {
		/* Ours behind those of Tru64, and the other way round */
		mixed(page + LOG_PAGES - 1, &end);
		if (dist)
			mixed(page + 1, &end);
		if (dist == 2)
			full_page(good->page);
	}
	memcpy(pg, old, sizeof(old));
}

static void start(struct t64_log_end *end)
{
	u32 bad;
	int err;

	if (rnd(4) == 0) {
		alloc_fails = 1 + rnd(150);
		err = t64_jnl_start(&sb, end);
		alloc_fails = 0;
		CHECK(!err || err == -ENOMEM || (err == -EIO && has_failed));
		if (err != -ENOMEM)
			return;
	}
	err = t64_jnl_start(&sb, end);
	CHECK(!err || (err == -EIO && has_failed));
	CHECK(same(now, &bad));
}

/* A new log, as Tru64 and mkfs_advfs make it */
static void format_log(void)
{
	static advfs_log_pg_t pg;
	u32 i;

	memset(&pg, 0, sizeof(pg));
	pg.hdr.pgType = pg.trlr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	memcpy(&pg.hdr.dmnId, domain_id, sizeof(pg.hdr.dmnId));
	pg.trlr.dmnId = pg.hdr.dmnId;
	for (i = 0; i < LOG_PAGES; i++) {
		pg.data[0] = ADVFS_W32(i + 1);
		memcpy(disk[log_vd] + (LOG_START + i * T64_PG_BLKS) * T64_BLK,
		    &pg, sizeof(pg));
	}
}

static void history(void)
{
	static struct t64_log_end end;
	static u32 round, rounds, i;
	static bool all;
	int err;

	reset_all();
	vols = 1 + rnd(VOLS);
	log_vd = 1 + rnd(vols);
	metas = KINDS * (1 + rnd(MAX_META / KINDS));
	hot = 1 + rnd(metas);
	big = rnd(2);
	nr_data = nr_acts = last_txn = durable_txn = 0;
	memset(disk, 0, sizeof(disk));
	for (i = 1; i <= VOLS; i++)
		bdevs[i] = (struct block_device){ .vd = i,
			.bytes = sizeof(disk[i]) };
	for (i = 0; i < metas; i++) {
		fill(base[i], ADVFS_PGSZ, mix(rng) + i);
		memcpy(disk[meta_vd(i)] + (u64)meta_blk(i) * T64_BLK, base[i],
		    ADVFS_PGSZ);
	}
	has_failed = false;
	was_clean = true;
	format_log();
	look(&end);
	CHECK(!end.lsn && !end.page);
	if (rnd(2)) {
		/* As if there was something in it, also close to the largest
		 * number */
		static advfs_log_pg_t pg;
		advfs_log_pg_t *pgs = &pg;
		advfs_t64_log_t log;
		advfs_t64_rec_t rec;

		memset(&pg, 0, sizeof(pg));
		advfs_t64_log_init(&log, LOG_PAGES,
		    (const advfs_domain_id_t *)ts.domain_id, 0, 0, NULL);
		log.page = i = rnd(LOG_PAGES);
		log.lsn = ((rnd(2) ? 0U - rnd(100000) : mix(rng)) & ~1U) ?: 2;
		advfs_t64_rec_begin(&rec, &pgs, 1);
		advfs_t64_rec_end(&rec, &log, 1, ADVFS_T64_PASS_DATA, NULL);
		memcpy(disk[log_vd] + (LOG_START + i * T64_PG_BLKS) * T64_BLK,
		    &pg, sizeof(pg));
		unmount();
		look(&end);
		CHECK(end.page == i && end.lsn);
	}

	rounds = 1 + rnd(6);
	for (round = 0; round < rounds; round++) {
		steps = 0;
		all = false;
		crash_at = rnd(8) ? 1 + rnd(rnd(4) ? 3000 : 100) : 0;
		has_failed = false;
		io_fails = rnd(6) ? 0 : 1 + rnd(rnd(2) ? 2000 : 60);
		if (setjmp(crashed)) {
			count.crashes++;
			was_clean = false;
			reset_all();
		} else {
			start(&end);
			if (ts.jnl)
				use(1 + rnd(rnd(3) ? 600 : 30));
			if (ts.jnl && rnd(3) == 0 && place_all()) {
				/* A crash that loses nothing */
				while (nr_ops)
					op_apply(0);
				all = true;
				longjmp(crashed, 1);
			}
			err = t64_jnl_stop(&sb, true);
			CHECK(!err || (err == -EIO && has_failed));
			was_clean = !err && !has_failed;
			if (was_clean)
				durable_txn = last_txn;
			unmount();
			/* Sometimes nothing is lost */
			crash_at = 0;
			if (rnd(2)) {
				power_cut();
				if (!err && !has_failed)
					CHECK(end.page < LOG_PAGES);
			}
			while (nr_ops)
				op_apply(0);
			io_fails = 0;
		}
		look(&end);
		if (rnd(3) == 0) {
			/* Again the same, without writing */
			unmount();
			look(&end);
		}
		for (i = was_clean || !end.lsn ? 0 : all ? 8 : rnd(2); i; i--) {
			damage(&end, all);
			look(&end);
		}
	}
	unmount();
}

/* A clean page precedes a replay pin. A failed write keeps the pin,
 * a retry drops it, and both pages must then be reclaimable. */
static void check_write_pinned(void)
{
	struct shrink_control sc = { .nr_to_scan = 8 };
	struct t64_vol *v = &vol[1];
	struct t64_buf *clean, *dirty;

	vols = 1;
	CHECK(!t64_bufs_init(&sb, &ts.bufs));
	v->all_bufs = &ts.bufs;
	v->bdev = &bdevs[1];
	*v->bdev = (struct block_device){ .vd = 1, .bytes = sizeof(disk[1]) };
	clean = t64_buf_get(v, 0);
	dirty = t64_buf_get(v, META_START);
	CHECK(!IS_ERR(clean) && !IS_ERR(dirty));
	CHECK(t64_buf_pin(dirty));
	t64_buf_put(clean);
	t64_buf_put(dirty);

	watched = &v->bufs;
	io_fails = 1;
	CHECK(t64_vol_write_pinned(v) == -EIO);
	CHECK(!nr_ops && clean->refs.v == 1 && dirty->refs.v == 2);
	io_fails = 0;
	CHECK(!t64_vol_write_pinned(v));
	CHECK(nr_ops == 1 && ops[0].off == META_START * T64_BLK);
	CHECK(!t64_vol_write_pinned(v) && nr_ops == 1);
	watched = NULL;
	op_drop(0);
	CHECK(ts.bufs.shrinker->scan_objects(ts.bufs.shrinker, &sc) == 2);
	CHECK(!v->bufs.n);
	unmount();
	memset(&count, 0, sizeof(count));
	has_failed = false;
}

int main(int argc, char **argv)
{
	u64 first = argc > 1 ? strtoull(argv[1], NULL, 0) : 1;
	u64 n = argc > 2 ? strtoull(argv[2], NULL, 0) : 1000;

	check_write_pinned();
	verbose = argc > 3;
	for (seed = first; seed < first + n; seed++) {
		rng = mix(seed);
		history();
	}
	printf("%llu histories: %ld crashes, %ld replays, %ld transactions, %ld during I/O, %ld aborted, %ld alone, %ld times data freed, %ld pages of the log, %ld times round it, at most %ld in use, %ld errors, %ld times no memory\n",
	    (unsigned long long)n, count.crashes, count.replays, count.txns,
	    count.nested, count.aborted, count.alone, count.freed,
	    count.records, count.rounds,
	    count.longest, count.errors, count.memory);
	printf("%ld times the log was damaged: %ld times not usable, %ld times pages went back that were all there, %ld of these were seen, and %ld of %ld with a torn page\n",
	    count.damaged, count.unusable, count.back, count.told,
	    count.torn_told, count.torn);
	printf("%ld times one of its pages was from Tru64, %ld times less was seen then, and %ld times not, as the replay began behind it\n",
	    count.mixed, count.mixed_less, count.mixed_before);
	printf("%ld times the newest page was full of small records, and %ld times changes behind it were seen\n",
	    count.full, count.full_seen);
	/* Some damage looks like a crash. But the page before the newest one
	 * can also be the one where the log ends, without its last record. */
	CHECK(count.back < 20 || count.told * 10 >= count.back);
	/* With few pinned pages, few of these records are still needed */
	CHECK(MAX_PINNED < 100 || count.torn < 20 || count.torn_told);
	CHECK(count.back < 20 || (count.mixed_less && count.full_seen));
	return 0;
}
