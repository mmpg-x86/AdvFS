// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_tru64_space.c -- blocks of domains written by Tru64 UNIX.
 *
 * The bitmap of a volume is in memory while the domain is writable. A bit is
 * set there for each page of 8 KB that nobody may take: those that are in use
 * on the volume, and those that were freed by a transaction that is not durable
 * yet. After a crash the last ones still belong to the file that they were in.
 */

#include "advfs_tru64.h"
#include <linux/bitmap.h>
#include <linux/sched/signal.h>

#define SBM_WORDS	(ADVFS_PGSZ / 4 - 2)	/* after a number, and the XOR */
#define SBM_BITS	(SBM_WORDS * 32)

/* The first pages of a run of blocks, for the transaction to free them */
struct t64_run {
	struct list_head list;
	struct t64_vol *vol;
	u32 start, count;		/* in pages of 8 KB */
};

/* ------------------------------------------------------------------ */
/* Bitmap                                                             */
/* ------------------------------------------------------------------ */

/* Others can take these again */
static void t64_give(struct t64_vol *vol, u32 start, u32 count)
{
	mutex_lock(&vol->space_lock);
	bitmap_clear(vol->used, start, count);
	vol->idle += count;
	mutex_unlock(&vol->space_lock);
}

/* What a transaction has freed. It is durable, or, without @give, has failed. */
void t64_runs_done(struct list_head *runs, bool give)
{
	struct t64_run *r, *next;

	list_for_each_entry_safe(r, next, runs, list) {
		mutex_lock(&r->vol->space_lock);
		r->vol->freed -= r->count;
		mutex_unlock(&r->vol->space_lock);
		if (give)
			t64_give(r->vol, r->start, r->count);
		list_del(&r->list);
		kfree(r);
	}
}

static int t64_load_bitmap(struct super_block *sb, struct t64_vol *vol, u32 vd)
{
	u32 page, done, i, *buf;
	int err;

	vol->clusters = vol->blk_cnt / T64_PG_BLKS;
	err = t64_load_map(sb, true, vd, T64_CELL_SBM, &vol->sbm);
	if (err)
		return err;
	vol->used = kvcalloc(BITS_TO_LONGS(vol->clusters), sizeof(long),
	    GFP_KERNEL);
	buf = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	err = -ENOMEM;
	if (!vol->used || !buf)
		goto out;
	for (page = done = 0; done < vol->clusters; page++, done += SBM_BITS) {
		u32 blk, count, evd, xor = 0;
		u32 n = min(vol->clusters - done, SBM_BITS);
		bool perm;

		err = -EUCLEAN;
		if (!t64_map_lookup(&vol->sbm, page, &evd, &blk, &count, &perm))
			goto out;
		err = t64_page_copy(vol, blk, buf);
		if (err)
			goto out;
		le32_to_cpu_array(buf, ADVFS_PGSZ / 4);
		for (i = 0; i < SBM_WORDS; i++)
			xor ^= buf[2 + i];
		err = -EUCLEAN;
		if (xor != buf[1])
			goto out;
		/* A page is no multiple of 64 bits */
		for (i = 0; i < n; i++)
			if (buf[2 + i / 32] & BIT(i % 32))
				__set_bit(done + i, vol->used);
		cond_resched();
		err = -EINTR;
		if (fatal_signal_pending(current))
			goto out;
	}
	vol->idle = vol->clusters - bitmap_weight(vol->used, vol->clusters);
	err = 0;
out:
	kfree(buf);
	return err;
}

static bool t64_run_used(const struct t64_vol *vol, u32 blk, u32 pages)
{
	u32 start = blk / T64_PG_BLKS;
	u64 end = (u64)start + pages;

	return blk % T64_PG_BLKS == 0 && end <= vol->clusters &&
	    find_next_zero_bit(vol->used, end, start) >= end;
}

/* Does the bitmap have all blocks of a file as used? If not, they could be given
 * to another one too. */
bool t64_all_used(struct t64_vol *vol, const struct t64_map *map)
{
	bool used = true;
	u32 i, k;

	mutex_lock(&vol->space_lock);
	for (i = 0; i < map->stripes && used; i++) {
		const struct t64_list *l = &map->stripe[i];

		for (k = 0; k + 1 < l->count && used; k++)
			used = !t64_has_blk(l->e[k].blk) || t64_run_used(vol,
			    l->e[k].blk, l->e[k + 1].page - l->e[k].page);
	}
	mutex_unlock(&vol->space_lock);
	return used;
}

int t64_start_space(struct super_block *sb)
{
	const struct t64_sb *ts = T64_SB(sb);
	struct t64_vol *vol = t64_vol(sb, 1);
	int err = t64_load_bitmap(sb, vol, 1);
	u32 i;

	for (i = 0; i < ts->rsvd_count && !err; i++) {
		if (!t64_run_used(vol, ts->rsvd[i].blk, ts->rsvd[i].page))
			err = -EUCLEAN;
	}
	for (i = 0; i < ts->set_count && !err; i++) {
		if (!t64_all_used(vol, &ts->sets[i].tagdir.map) ||
		    !t64_all_used(vol, &ts->sets[i].frags.map))
			err = -EUCLEAN;
	}
	if (err)
		advfs_err(sb, "the bitmap of the free blocks is damaged: %d\n",
		    err);
	return err;
}

void t64_stop_space(struct t64_vol *vol)
{
	kvfree(vol->used);
	vol->used = NULL;
	t64_map_free(&vol->sbm);
}
