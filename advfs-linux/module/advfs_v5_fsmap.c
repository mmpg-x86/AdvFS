// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_fsmap.c -- which blocks of the volumes are in use, for FS_IOC_GETFSMAP
 *
 * Only the bitmap is asked, so nobody learns whose blocks they are.
 */

#include <linux/buffer_head.h>
#include <linux/fsmap.h>
#include <linux/kdev_t.h>
#include <linux/sched/signal.h>

#include "advfs_v5.h"
#include "advfs5_space.h"

struct fsmap_out {
	struct fsmap_head __user *to;
	struct fsmap	last;		/* not written yet if it has a length */
	uint32_t	room, nr;
};

static u32 dev_of(const struct v5_vol *vol)
{
	return new_encode_dev(vol->bdev->bd_dev);
}

/* 1 if the caller has no room for more */
static int fsmap_put(struct fsmap_out *out, u32 flags)
{
	if (!out->last.fmr_length)
		return 0;
	if (out->room) {
		if (out->nr == out->room)
			return 1;
		out->last.fmr_flags = FMR_OF_SPECIAL_OWNER | flags;
		if (copy_to_user(&out->to->fmh_recs[out->nr], &out->last,
		    sizeof(out->last)))
			return -EFAULT;
	}
	out->nr++;
	out->last.fmr_length = 0;
	return 0;
}

/* Bytes from at on, all in use or all free */
static int fsmap_add(struct fsmap_out *out, u32 dev, u64 at, u64 len, bool used)
{
	const u64 owner = used ? FMR_OWN_UNKNOWN : FMR_OWN_FREE;
	struct fsmap *l = &out->last;
	int err;

	if (l->fmr_length && l->fmr_device == dev && l->fmr_owner == owner &&
	    l->fmr_physical + l->fmr_length == at) {
		l->fmr_length += len;
		return 0;
	}
	err = fsmap_put(out, 0);
	if (err)
		return err;
	*l = (struct fsmap){ .fmr_device = dev, .fmr_physical = at,
		.fmr_owner = owner, .fmr_length = len };
	return 0;
}

/* The blocks from pos up to end. map has room for a block. */
static int fsmap_volume(struct super_block *sb, struct v5_vol *vol, void *map,
    uint64_t pos, uint64_t end, struct fsmap_out *out)
{
	struct v5_sb *vs = V5_SB(sb);
	const uint32_t bits = advfs5_group_blks(vs->blk_size);
	struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_BITMAP,
		.file = ADVFS5_FIXED_FILE(vol->vd, ADVFS5_FIXED_BITMAP) };

	while (pos < end) {
		struct buffer_head *bh;
		uint32_t bit, to, next;
		uint64_t start;
		int err;

		if (fatal_signal_pending(current))
			return -EINTR;
		cond_resched();
		owner.pos = div_u64_rem(pos, bits, &bit);
		start = owner.pos * bits;
		to = min_t(uint64_t, bits, end - start);
		bh = advfs_v5_map_bread(sb, &vol->bitmap, &owner);
		if (IS_ERR(bh))
			return PTR_ERR(bh);
		/* The end of a transaction changes the buffer with this lock */
		lock_buffer(bh);
		memcpy(map, bh->b_data, vs->blk_size);
		unlock_buffer(bh);
		brelse(bh);
		for (; bit < to; bit = next) {
			const bool used = advfs5_bits_next(map, vs->blk_size,
			    bit, true) == bit;

			next = min(to, advfs5_bits_next(map, vs->blk_size, bit,
			    !used));
			err = fsmap_add(out, dev_of(vol),
			    (start + bit) << vs->blk_bits,
			    (u64)(next - bit) << vs->blk_bits, used);
			if (err)
				return err;
		}
		pos = start + to;
	}
	return 0;
}

/* The volume with the lowest device number that is not below this one */
static struct v5_vol *fsmap_next(struct v5_sb *vs, u64 dev)
{
	struct v5_vol *vol, *best = NULL;
	uint32_t vd;

	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		vol = advfs_v5_vol(vs, vd);
		if (vol && dev_of(vol) >= dev &&
		    (!best || dev_of(vol) < dev_of(best)))
			best = vol;
	}
	return best;
}

static bool fsmap_dev_valid(struct v5_sb *vs, u32 dev)
{
	const struct v5_vol *vol = fsmap_next(vs, dev);

	return !dev || dev == U32_MAX || (vol && dev_of(vol) == dev);
}

static int fsmap_head_check(struct v5_sb *vs, const struct fsmap_head *h)
{
	const struct fsmap *low = &h->fmh_keys[0], *high = &h->fmh_keys[1];

	if (h->fmh_iflags & ~FMH_IF_VALID ||
	    memchr_inv(h->fmh_reserved, 0, sizeof(h->fmh_reserved)) ||
	    memchr_inv(low->fmr_reserved, 0, sizeof(low->fmr_reserved)) ||
	    memchr_inv(high->fmr_reserved, 0, sizeof(high->fmr_reserved)))
		return -EINVAL;
	/* There are no offsets of files, only none and the last one */
	if (low->fmr_offset || (high->fmr_offset &&
	    high->fmr_offset != U64_MAX))
		return -EINVAL;
	if (!fsmap_dev_valid(vs, low->fmr_device) ||
	    !fsmap_dev_valid(vs, high->fmr_device))
		return -EINVAL;
	if (low->fmr_device != high->fmr_device)
		return low->fmr_device < high->fmr_device ? 0 : -EINVAL;
	if (low->fmr_physical != high->fmr_physical)
		return low->fmr_physical < high->fmr_physical ? 0 : -EINVAL;
	return low->fmr_owner < high->fmr_owner ? 0 : -EINVAL;
}

/* The caller has vols_lock */
int advfs_v5_getfsmap(struct super_block *sb, struct fsmap_head __user *to)
{
	struct v5_sb *vs = V5_SB(sb);
	struct fsmap_out out = { .to = to };
	struct fsmap *low, *high;
	struct fsmap_head *h;
	struct v5_vol *vol;
	void *map;
	int err;

	if (advfs_v5_shut_down(sb))
		return -EIO;
	h = memdup_user(to, sizeof(*h));
	if (IS_ERR(h))
		return PTR_ERR(h);
	low = &h->fmh_keys[0];
	high = &h->fmh_keys[1];
	out.room = h->fmh_count;
	map = kvmalloc(vs->blk_size, GFP_KERNEL);
	err = map ? fsmap_head_check(vs, h) : -ENOMEM;
	/* The last record of a call can be the low key of the next one, which goes on
	 * behind it */
	if (!err && check_add_overflow(low->fmr_physical, low->fmr_length,
	    &low->fmr_physical))
		err = -EINVAL;
	for (vol = err ? NULL : fsmap_next(vs, low->fmr_device);
	    vol && !err && dev_of(vol) <= high->fmr_device;
	    vol = fsmap_next(vs, (u64)dev_of(vol) + 1)) {
		uint64_t pos = 0, end = vol->nblk;

		if (dev_of(vol) == low->fmr_device)
			pos = low->fmr_physical >> vs->blk_bits;
		if (dev_of(vol) == high->fmr_device)
			end = min(end, (high->fmr_physical >> vs->blk_bits) + 1);
		err = fsmap_volume(sb, vol, map, pos, end, &out);
	}
	if (!err)
		err = fsmap_put(&out, FMR_OF_LAST);
	if (err >= 0) {
		h->fmh_entries = out.nr;
		h->fmh_oflags = FMH_OF_DEV_T;
		err = copy_to_user(to, h, offsetof(struct fsmap_head,
		    fmh_keys)) ? -EFAULT : 0;
	}
	kvfree(map);
	kfree(h);
	return err;
}
