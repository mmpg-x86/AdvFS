// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_volume.c -- add volumes to a filesystem of version 5, and remove them
 *
 * The table of the volumes says which ones a filesystem has. It is on volume 1, in the
 * fixed cell of the filesystem and those behind it. A new volume is in there before
 * anything is written to it, as one that is being added, so that its member number is
 * never used again. A mount does without it until its state is in use, and the next
 * writable one takes it out of the table.
 *
 * A volume that is being removed gets no new blocks, and advfs_v5_move.c takes
 * everything off it. A mount still needs it. It is out of the table when nothing is left
 * on it, also in the log.
 */

#include "advfs_internal.h"
#include "advfs_v5.h"
#include "advfs5_newvol.h"
#include <linux/blkdev.h>
#include <linux/buffer_head.h>

/* Blocks on their way to the device at the same time */
#define WRITE_BLKS	64U

/* ------------------------------------------------------------------ */
/* The table                                                          */
/* ------------------------------------------------------------------ */

/* A change of the table, and what it needs for that */
struct table {
	uint32_t	vd;		/* or 0: only what is below */
	uint32_t	state;		/* its new one, or 0 to take it out */
	uint64_t	blk_cnt;
	uint64_t	member;		/* 0: a new one */
	struct v5_vol	*vol;		/* after the transaction it has that
					 * state, or NULL */
	uint64_t	next;		/* the new number */
	struct v5_sb	*vs;

	uint32_t	nr;		/* entries, without those that were not
					 * added after all */
	advfs5_vol_t	e[ADVFS5_MAX_VD + 1];
	uint32_t	cells;
	uint64_t	addr[ADVFS5_MAX_VD];
	advfs5_cell_t	c;
};

static struct advfs5_cell_owner table_owner(uint32_t place)
{
	return (struct advfs5_cell_owner){ .place = place,
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FS) };
}

static int table_read(struct v5_txn *t, struct table *tab)
{
	uint64_t addr = advfs5_cell_addr(1, ADVFS5_FIXED_BLK, ADVFS5_FIXED_FS);
	uint32_t i, n = 0, last = 0;

	tab->nr = tab->cells = 0;
	while (addr) {
		const struct advfs5_cell_owner owner = table_owner(tab->cells);
		const advfs5_vols_t *v;
		const advfs5_vol_t *e;

		if (advfs_v5_txn_read_cell(t, addr, &owner, &tab->c))
			return -EIO;
		/* Each cell has one entry at least, and the numbers go up */
		v = advfs5_cellrec_find(&tab->c, ADVFS5_CR_VOLS);
		if (!v || ADVFS_R16(v->first) != n)
			goto bad;
		tab->addr[tab->cells++] = addr;
		n += ADVFS_R16(v->count);
		e = (const advfs5_vol_t *)(v + 1);
		for (i = 0; i < ADVFS_R16(v->count); i++, e++) {
			if (ADVFS_R16(e->vd_index) <= last)
				goto bad;
			last = ADVFS_R16(e->vd_index);
			if (ADVFS_R16(e->state) != ADVFS5_VOL_ADDING)
				tab->e[tab->nr++] = *e;
		}
		addr = ADVFS_R64(tab->c.next);
	}
	return 0;
bad:
	advfs_corrupt(advfs_v5_txn_sb(t), "the table of the volumes is damaged\n");
	return advfs_v5_txn_fail(t, -EUCLEAN);
}

/* Put as many entries as there is room for into a cell. How many. */
static uint32_t table_put(struct v5_txn *t, advfs5_cell_t *c,
    const struct table *tab, uint32_t first)
{
	const void *old = advfs5_cellrec_find(c, ADVFS5_CR_VOLS);
	advfs5_vols_t *v;
	uint32_t n;

	if (old)
		advfs5_cellrec_remove(c, old - sizeof(advfs5_cellrec_t));
	n = advfs5_cell_room(c);
	n = n < sizeof(*v) ? 0 : (n - sizeof(*v)) / sizeof(advfs5_vol_t);
	n = min3(n, tab->nr - first, ADVFS5_VOLS_PER_REC);
	v = n ? advfs5_cellrec_add(c, ADVFS5_CR_VOLS, sizeof(*v) +
	    n * sizeof(advfs5_vol_t)) : NULL;
	if (!v) {
		advfs_v5_txn_fail(t, -ENOSPC);
		return 0;
	}
	v->first = ADVFS_W16(first);
	v->count = ADVFS_W16(n);
	memcpy(v + 1, &tab->e[first], n * sizeof(advfs5_vol_t));
	return n;
}

/* c is the first cell. It is not right again before this ends. */
static int table_write(struct v5_txn *t, struct table *tab, advfs5_cell_t *c)
{
	struct advfs5_cell_owner owner;
	uint32_t place, done;
	advfs5_cell_t *next;

	done = table_put(t, c, tab, 0);
	for (place = 1; done < tab->nr && !advfs_v5_txn_err(t); place++) {
		owner = table_owner(place);
		if (place < tab->cells) {
			next = advfs_v5_txn_cell(t, tab->addr[place], &owner);
		} else {
			next = advfs_v5_new_cell(t, &owner, 1,
			    &tab->addr[place]);
			if (next)
				c->next = ADVFS_W64(tab->addr[place]);
		}
		if (!next)
			return -EIO;
		c = next;
		done += table_put(t, c, tab, done);
	}
	if (place < tab->cells)
		c->next = 0;
	for (; place < tab->cells; place++) {
		owner = table_owner(place);
		advfs_v5_free_cell(t, tab->addr[place], &owner);
	}
	return advfs_v5_txn_err(t);
}

static int table_txn(struct v5_txn *t, void *arg)
{
	const struct advfs5_cell_owner owner = table_owner(0);
	struct table *tab = arg;
	advfs5_vol_t *e = tab->e;
	advfs5_cell_t *c;
	advfs5_fs_t *fs;
	uint32_t i = 0;

	if (table_read(t, tab))
		return -EIO;
	c = advfs_v5_txn_cell(t, tab->addr[0], &owner);
	if (!c)
		return -EIO;
	fs = (advfs5_fs_t *)advfs5_cellrec_find(c, ADVFS5_CR_FS);
	while (i < tab->nr && ADVFS_R16(e[i].vd_index) < tab->vd)
		i++;
	if (i < tab->nr && ADVFS_R16(e[i].vd_index) == tab->vd)
		memmove(&e[i], &e[i + 1], (--tab->nr - i) * sizeof(*e));
	if (tab->state) {
		memmove(&e[i + 1], &e[i], (tab->nr++ - i) * sizeof(*e));
		memset(&e[i], 0, sizeof(*e));
		e[i].vd_index = ADVFS_W16(tab->vd);
		e[i].state = ADVFS_W16(tab->state);
		e[i].blk_cnt = ADVFS_W64(tab->blk_cnt);
		e[i].member = ADVFS_W64(tab->member);
		if (!tab->member) {
			tab->next = ADVFS_R64(fs->next_member);
			e[i].member = ADVFS_W64(tab->next);
			fs->next_member = ADVFS_W64(tab->next + 1);
		}
	}
	fs->nr_vols = ADVFS_W16(tab->nr);
	return table_write(t, tab, c);
}

struct label {
	uint8_t		name[sizeof_field(advfs5_fs_t, name)];
};

static int label_txn(struct v5_txn *t, void *arg)
{
	const struct advfs5_cell_owner owner = table_owner(0);
	advfs5_cell_t *c = advfs_v5_txn_cell(t, advfs5_cell_addr(1,
	    ADVFS5_FIXED_BLK, ADVFS5_FIXED_FS), &owner);
	advfs5_fs_t *fs;

	if (!c)
		return -EIO;
	fs = (advfs5_fs_t *)advfs5_cellrec_find(c, ADVFS5_CR_FS);
	memcpy(fs->name, ((const struct label *)arg)->name, sizeof(fs->name));
	return 0;
}

/* The name of the filesystem, that is of all its filesets */
int advfs_v5_get_label(struct super_block *sb, char *name, size_t size)
{
	const struct advfs5_cell_owner owner = table_owner(0);
	const advfs5_fs_t *fs;
	advfs5_cell_t *c;
	int err;

	if (WARN_ON_ONCE(size <= sizeof(fs->name)))
		return -EINVAL;
	c = kmalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	err = advfs_v5_read_cell(sb, advfs5_cell_addr(1, ADVFS5_FIXED_BLK,
	    ADVFS5_FIXED_FS), &owner, c);
	if (!err) {
		fs = advfs5_cellrec_find(c, ADVFS5_CR_FS);
		memset(name, 0, size);
		memcpy(name, fs->name, sizeof(fs->name));
	}
	kfree(c);
	return err;
}

/* On the disk when it returns, as other programs read it from there. Only if somebody
 * changes the same block just now, it can still be only in the log. */
int advfs_v5_set_label(struct super_block *sb, const char *name)
{
	struct label l = {};
	int err;

	if (strlen(name) >= sizeof(l.name))
		return -EINVAL;
	memcpy(l.name, name, strlen(name));
	err = advfs_v5_run(sb, label_txn, NULL, &l);
	return err ? err : advfs_log5_reclaim(&V5_SB(sb)->log);
}

/* Before the next transaction */
static void table_done(void *arg)
{
	struct table *tab = arg;
	struct v5_vol *vol = tab->vol;
	struct v5_sb *vs = tab->vs;

	if (!vol || vol->state == tab->state)
		return;
	if (tab->state == ADVFS5_VOL_IN_USE) {
		atomic64_add(atomic64_read(&vol->free), &vs->free);
		atomic64_add(vol->reserve, &vs->reserve);
		if (vol->state == ADVFS5_VOL_ADDING)
			advfs_v5_use_volume(vs, vol);
	} else {
		atomic64_sub(atomic64_read(&vol->free), &vs->free);
		atomic64_sub(vol->reserve, &vs->reserve);
	}
	smp_store_release(&vol->state, tab->state);
}

/* Change the entry of a volume. On the disk when it returns. */
static int table_change(struct super_block *sb, struct table *tab)
{
	int err;

	tab->vs = V5_SB(sb);
	err = advfs_v5_run(sb, table_txn, table_done, tab);
	return err ? err : advfs_log5_force(&tab->vs->log);
}

static int count_txn(struct v5_txn *t, void *arg)
{
	const struct v5_vol *vol = arg;
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(vol->vd, ADVFS5_FIXED_VOLUME) };
	advfs5_cell_t *c = advfs_v5_txn_cell(t, advfs5_cell_addr(vol->vd,
	    ADVFS5_FIXED_BLK, ADVFS5_FIXED_VOLUME), &owner);
	advfs5_volume_t *v;

	if (!c)
		return -EIO;
	v = (advfs5_volume_t *)advfs5_cellrec_find(c, ADVFS5_CR_VOLUME);
	v->nr_vols = ADVFS_W16(V5_SB(advfs_v5_txn_sb(t))->vol_count);
	return 0;
}

/* Every volume has their number. It is only for messages if some are missing, so an
 * error does not matter. */
static void write_counts(struct super_block *sb)
{
	uint32_t vd;

	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		struct v5_vol *vol = advfs_v5_vol(V5_SB(sb), vd);

		if (vol && advfs_v5_run(sb, count_txn, NULL, vol))
			return;
	}
}

/* When the filesystem gets writable */
int advfs_v5_finish_volumes(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	struct table *tab;
	uint32_t vd;
	int err;

	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		struct v5_vol *vol = advfs_v5_vol(vs, vd);

		if (vol && vol->state == ADVFS5_VOL_REMOVING)
			advfs_warn(sb, "volume %u is being removed, and gets nothing new until somebody goes on with that or cancels it\n",
			    vd);
	}
	if (!vs->vols_adding)
		return 0;
	tab = kvzalloc(sizeof(*tab), GFP_KERNEL);
	if (!tab)
		return -ENOMEM;
	err = table_change(sb, tab);
	kvfree(tab);
	if (!err) {
		advfs_info(sb, "a volume that was not added after all is out of the table\n");
		vs->vols_adding = false;
	}
	return err;
}

/* ------------------------------------------------------------------ */
/* A new volume                                                       */
/* ------------------------------------------------------------------ */

/* All of it goes through the cache of the device, as others can have looked at the
 * device already */
struct vol_writer {
	struct v5_vol		*vol;
	uint32_t		blk_size;
	uint32_t		nr;
	struct buffer_head	*bh[WRITE_BLKS];
};

static int writer_wait(struct vol_writer *w)
{
	int err = 0;

	while (w->nr) {
		struct buffer_head *bh = w->bh[--w->nr];

		wait_on_buffer(bh);
		if (buffer_write_io_error(bh) || !buffer_uptodate(bh))
			err = -EIO;
		brelse(bh);
	}
	return err;
}

/* Without contents, it is only zeros */
static int writer_put(struct vol_writer *w, uint64_t blk, const void *data,
    size_t len)
{
	struct buffer_head *bh;

	if (w->nr == WRITE_BLKS) {
		int err = fatal_signal_pending(current) ? -EINTR : 0;

		cond_resched();
		err = writer_wait(w) ?: err;
		if (err)
			return err;
	}
	bh = __getblk(w->vol->bdev, blk, w->blk_size);
	if (!bh)
		return -ENOMEM;
	lock_buffer(bh);
	memset(bh->b_data, 0, w->blk_size);
	memcpy(bh->b_data, data, len);
	clear_buffer_advfs_checked(bh);
	set_buffer_uptodate(bh);
	unlock_buffer(bh);
	mark_buffer_dirty(bh);
	write_dirty_buffer(bh, REQ_SYNC);
	w->bh[w->nr++] = bh;
	return 0;
}

static int writer_flush(struct vol_writer *w)
{
	int err = writer_wait(w);

	return err ? err : blkdev_issue_flush(w->vol->bdev);
}

/* The copies first, each durable before the next. Without h, nobody will take the
 * volume for one of this filesystem any more. */
static int write_hdrs(struct vol_writer *w, uint64_t far_pos, advfs5_hdr_t *h)
{
	const uint64_t pos[] = { far_pos, ADVFS5_HDR_NEAR_POS, ADVFS5_HDR_POS };
	uint32_t i;
	int err;

	for (i = 0; i < ARRAY_SIZE(pos); i++) {
		if (!pos[i])	/* no copy at the end */
			continue;
		if (h) {
			h->pos = ADVFS_W64(pos[i]);
			advfs5_hdr_seal(h);
		}
		err = writer_put(w, div_u64(pos[i], w->blk_size), h,
		    h ? sizeof(*h) : 0);
		if (!err)
			err = writer_flush(w);
		if (err)
			return err;
	}
	return 0;
}

/* Partition tables and RAID have a copy of their data at the end of a device. Before
 * anything else is written, as the last blocks of the volume can be there. */
static int clear_end(struct block_device *bdev)
{
	const sector_t end = bdev_nr_sectors(bdev);
	const sector_t len = min_t(sector_t, end, SZ_1M >> SECTOR_SHIFT);
	int err = blkdev_issue_zeroout(bdev, end - len, len, GFP_KERNEL, 0);

	/* Buffers of other programs that read it */
	invalidate_bdev(bdev);
	return err;
}

static int write_volume(struct vol_writer *w, const struct advfs5_newvol *v,
    advfs5_hdr_t *h)
{
	const uint32_t unit = ADVFS5_HDR_UNIT / w->blk_size;
	void *buf;
	uint64_t i;
	int err;

	/* What was there before is gone first, also for other programs */
	err = clear_end(w->vol->bdev);
	for (i = 0; i < ADVFS5_RESERVED / w->blk_size && !err; i++)
		err = writer_put(w, i, NULL, 0);
	for (i = 0; i < unit && !err; i++)
		err = writer_put(w, v->far_copy + i, NULL, 0);
	if (!err)
		err = writer_flush(w);
	buf = kvmalloc(w->blk_size, GFP_KERNEL);
	if (!buf && !err)
		err = -ENOMEM;
	for (i = 0; i < v->count && !err; i++) {
		const uint64_t at = advfs5_newvol_blk(v, i, buf);

		err = writer_put(w, at, buf, w->blk_size);
	}
	kvfree(buf);
	if (!err)
		err = writer_flush(w);
	if (!err)
		err = write_hdrs(w, v->far_copy * w->blk_size, h);
	/* Before the buffers can go */
	return writer_wait(w) ?: err;
}

/* What a mount does with each volume */
static int load_volume(struct super_block *sb, struct v5_vol *vol,
    const struct advfs5_newvol *v)
{
	advfs5_cell_t *c = kmalloc(sizeof(*c), GFP_KERNEL);
	uint64_t free = 0;
	int err;

	if (!c)
		return -ENOMEM;
	err = advfs_v5_load_volume(sb, vol->vd, c);
	kfree(c);
	if (!err)
		err = advfs_v5_check_places(sb, vol);
	if (!err)
		err = advfs_v5_equal_fixed(sb, vol);
	if (!err)
		err = advfs_v5_count_free(sb, vol->vd, &free);
	if (!err && free != v->free) {
		advfs_err(sb, "volume %u: %llu blocks are free, not %llu\n",
		    vol->vd, free, v->free);
		err = -EIO;
	}
	atomic64_set(&vol->free, free);
	return err;
}

/* Nothing refers to the volume any more, but others can still look at it */
static void forget(struct super_block *sb, struct v5_vol *vol)
{
	struct v5_sb *vs = V5_SB(sb);

	down_write(&vs->txn_sem);
	WRITE_ONCE(vs->vol[vol->vd], NULL);
	up_write(&vs->txn_sem);
	synchronize_srcu(&vs->vol_srcu);
	advfs_v5_put_volume(sb, vol);
	list_add(&vol->old, &vs->old_vols);
}

/* For /proc/mounts, as if it had been there from the start */
static void add_path(struct v5_sb *vs, const char *path)
{
	char *old, *all;

	mutex_lock(&vs->lock);
	old = vs->volume_paths;
	all = old ? kasprintf(GFP_KERNEL, "%s:%s", old, path) :
	    kstrdup(path, GFP_KERNEL);
	if (all) {
		vs->volume_paths = all;
		kfree(old);
	}
	mutex_unlock(&vs->lock);
}

/* The number of a new volume */
static int choose_vd(const struct v5_sb *vs, uint32_t *vd)
{
	if (*vd)
		return vs->vol[*vd] ? -EEXIST : 0;
	for (*vd = 1; *vd <= ADVFS5_MAX_VD; (*vd)++)
		if (!vs->vol[*vd])
			return 0;
	return -ENOSPC;
}

static int open_volume(struct super_block *sb, const char *path,
    struct file **file)
{
	struct v5_sb *vs = V5_SB(sb);
	uint32_t vd;
	int err;

	*file = advfs_open_volume(sb, path, BLK_OPEN_READ | BLK_OPEN_WRITE |
	    BLK_OPEN_RESTRICT_WRITES);
	if (IS_ERR(*file))
		return PTR_ERR(*file);
	/* The same filesystem may open a device twice */
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++)
		if (vs->vol[vd] && vs->vol[vd]->bdev == file_bdev(*file))
			break;
	err = vd <= ADVFS5_MAX_VD ? -EEXIST :
	    set_blocksize(*file, vs->blk_size);
	if (err)
		advfs_close_volume(sb, *file);
	return err;
}

/* Add the device as volume vd, or with the first free number if that is 0. The caller
 * has vols_lock, and the filesystem stays writable. */
int advfs_v5_add_volume(struct super_block *sb, const char *path, uint32_t vd)
{
	struct v5_sb *vs = V5_SB(sb);
	const struct timespec64 now = current_time(d_inode(sb->s_root));
	struct advfs5_newvol v = {
		.blk_size = vs->blk_size, .nr_vols = vs->vol_count + 1,
		.sec = now.tv_sec, .nsec = now.tv_nsec, .uuid = vs->uuid,
	};
	struct vol_writer *w;
	struct table *tab;
	advfs5_hdr_t *h;
	struct file *file;
	struct v5_vol *vol = NULL;
	int err;

	/* The option volumes= has one between two paths */
	if (strchr(path, ':')) {
		advfs_err(sb, "the path of a volume cannot have a colon: %s\n",
		    path);
		return -EINVAL;
	}
	err = choose_vd(vs, &vd);
	if (err)
		return err;
	err = open_volume(sb, path, &file);
	if (err)
		return err;
	v.vd = vd;
	v.nblk = bdev_nr_bytes(file_bdev(file)) >> vs->blk_bits;
	w = kzalloc(sizeof(*w), GFP_KERNEL);
	h = kzalloc(sizeof(*h), GFP_KERNEL);
	tab = kvzalloc(sizeof(*tab), GFP_KERNEL);
	if (!w || !h || !tab)
		err = -ENOMEM;
	else if (!advfs5_newvol_plan(&v))
		err = -EINVAL;
	if (err)
		goto out;

	tab->vd = vd;
	tab->state = ADVFS5_VOL_ADDING;
	tab->blk_cnt = v.nblk;
	err = table_change(sb, tab);
	if (err)
		goto out;
	v.member = tab->next;
	v.seq = advfs_log5_newest(&vs->log);
	advfs5_newvol_hdr(&v, &vs->hdr, bdev_nr_bytes(file_bdev(file)), h);
	err = advfs_v5_take_volume(sb, file_bdev(file), file, path, h,
	    ADVFS5_VOL_ADDING);
	if (err)
		goto undo;
	vol = vs->vol[vd];
	file = NULL;
	w->vol = vol;
	w->blk_size = vs->blk_size;
	err = write_volume(w, &v, h);
	/* As it is in its first place now */
	vol->hdr = vol->first = *h;
	if (!err)
		err = load_volume(sb, vol, &v);
	if (err)
		goto undo;

	tab->state = ADVFS5_VOL_IN_USE;
	tab->member = v.member;
	tab->vol = vol;
	err = table_change(sb, tab);
	if (vol->state == ADVFS5_VOL_IN_USE) {
		/* An error now is one of the log, and then all is over */
		if (!err) {
			add_path(vs, path);
			write_counts(sb);
			advfs_info(sb, "volume %u added: %s, %llu blocks\n",
			    vd, path, v.nblk);
		}
		goto out;
	}
undo:
	if (vol)
		write_hdrs(w, v.far_copy * vs->blk_size, NULL);
	tab->state = 0;
	tab->vol = NULL;
	/* If this does not work, the next writable mount does it */
	table_change(sb, tab);
	if (vol)
		forget(sb, vol);
out:
	if (file)
		advfs_close_volume(sb, file);
	kvfree(tab);
	kfree(h);
	kfree(w);
	return err;
}

/* ------------------------------------------------------------------ */
/* Remove a volume                                                    */
/* ------------------------------------------------------------------ */

/* The blocks that a volume has for itself */
static int own_blks(struct super_block *sb, struct v5_vol *vol, uint64_t *blks)
{
	const uint32_t size = V5_SB(sb)->blk_size;
	struct advfs5_cell_owner owner = {};
	advfs5_cell_t *c = kmalloc(sizeof(*c), GFP_KERNEL);
	uint32_t n;
	int err = c ? 0 : -ENOMEM;

	/* The headers, and the copy of the fixed cells */
	*blks = (ADVFS5_RESERVED + (vol->hdr.far_pos ? ADVFS5_HDR_UNIT : 0)) /
	    size + 1;
	for (n = ADVFS5_FIXED_CELLS; n <= ADVFS5_FIXED_SUMMARY && !err; n++) {
		const advfs5_file_t *f;

		owner.file = ADVFS5_FIXED_FILE(vol->vd, n);
		err = advfs_v5_read_cell(sb, advfs5_cell_addr(vol->vd,
		    ADVFS5_FIXED_BLK, n), &owner, c);
		if (err)
			break;
		f = advfs5_cellrec_find(c, ADVFS5_CR_FILE);
		*blks += ADVFS_R64(f->blks);
	}
	kfree(c);
	return err;
}

/* Is something left in the cell file? */
static int no_cells(struct super_block *sb, struct v5_vol *vol)
{
	struct v5_sb *vs = V5_SB(sb);
	const uint32_t n = advfs5_cells_per_blk(vs->blk_size);
	struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_CELLS,
		.file = ADVFS5_FIXED_FILE(vol->vd, ADVFS5_FIXED_CELLS) };
	int err = 0;

	for (; owner.pos < vol->cell_blks && !err; owner.pos++) {
		struct buffer_head *bh;
		const advfs5_cell_t *c;
		uint32_t i;

		if (advfs5_is_map(vs->blk_size, owner.pos))
			continue;
		if (fatal_signal_pending(current))
			return -EINTR;
		cond_resched();
		bh = advfs_v5_map_bread(sb, &vol->cells, &owner);
		if (IS_ERR(bh))
			return PTR_ERR(bh);
		c = (const void *)(bh->b_data + sizeof(advfs5_blk_t));
		i = owner.pos == ADVFS5_FIXED_BLK ? ADVFS5_FIXED_COUNT : 0;
		for (; i < n && !err; i++) {
			if (c[i].kind == ADVFS5_CELL_FREE)
				continue;
			advfs_err(sb, "volume %u still has a cell of file %llu of fileset %llu\n",
			    vol->vd, ADVFS_R64(c[i].file),
			    ADVFS_R64(c[i].fileset));
			err = -EBUSY;
		}
		brelse(bh);
	}
	return err;
}

/* Is there room for what is on it? Others can still take that. */
static int room_for(struct super_block *sb, const struct v5_vol *vol,
    uint64_t own)
{
	const struct v5_sb *vs = V5_SB(sb);
	uint64_t free = atomic64_read(&vs->free);
	uint64_t keep = max(atomic64_read(&vs->reserve),
	    atomic64_read(&vs->accepted));
	const uint64_t here = atomic64_read(&vol->free);
	const uint64_t used = vol->nblk - own - min(vol->nblk - own, here);

	if (vol->state == ADVFS5_VOL_IN_USE) {
		free -= min(free, here);
		keep -= min(keep, vol->reserve);
	}
	if (free > keep && free - keep > used)
		return 0;
	advfs_err(sb, "volume %u has %llu blocks of files, and the others only have room for %llu\n",
	    vol->vd, used, free - min(free, keep));
	return -ENOSPC;
}

static int take_all(struct super_block *sb, struct v5_vol *vol)
{
	uint64_t own, kept;
	int err;

	err = advfs_v5_move_all(sb, vol->vd, &kept);
	if (!err)
		err = no_cells(sb, vol);
	if (!err)
		err = own_blks(sb, vol, &own);
	if (!err && own + atomic64_read(&vol->free) != vol->nblk) {
		advfs_err(sb, "volume %u still has %lld blocks that are in use, run fsck\n",
		    vol->vd, vol->nblk - own - atomic64_read(&vol->free));
		err = -EBUSY;
	}
	if (err == -EBUSY && kept)
		advfs_err(sb, "%llu files cannot be changed, and some of that can be of them\n",
		    kept);
	/* A mount without the volume cannot replay something for it */
	if (!err)
		err = advfs_log5_renew(&V5_SB(sb)->log);
	if (!err && WARN_ON_ONCE(READ_ONCE(vol->nr_busy)))
		err = -EBUSY;
	return err;
}

/* Out of what /proc/mounts shows */
void advfs_v5_remove_path(struct v5_sb *vs, const char *path)
{
	const size_t len = strlen(path);
	char *p;

	mutex_lock(&vs->lock);
	for (p = vs->volume_paths; p && *p;) {
		const size_t n = strcspn(p, ":");

		if (n != len || strncmp(p, path, len)) {
			p += n + (p[n] == ':');
			continue;
		}
		if (p[n])
			memmove(p, p + n + 1, strlen(p + n + 1) + 1);
		else
			p[p > vs->volume_paths ? -1 : 0] = '\0';
		break;
	}
	if (vs->volume_paths && !*vs->volume_paths) {
		kfree(vs->volume_paths);
		vs->volume_paths = NULL;
	}
	mutex_unlock(&vs->lock);
}

/* It is not in the table any more, and nothing refers to it */
static void detach(struct super_block *sb, struct v5_vol *vol)
{
	struct v5_sb *vs = V5_SB(sb);
	struct advfs_volume *av = &vs->sbi.vols[vol->vd - 1];

	down_write(&vs->txn_sem);
	vs->vol_count--;
	up_write(&vs->txn_sem);
	down_write(&vs->sbi.bdev_sem);
	WRITE_ONCE(av->state, ADVFS_VDS_UNUSED);
	av->bdev = NULL;
	av->bdev_file = NULL;
	up_write(&vs->sbi.bdev_sem);
	forget(sb, vol);
}

/* The volume gets new blocks again, and keeps what is still on it. For a removal that
 * was interrupted by the end of the mount. One that runs has vols_lock, and goes back
 * by itself when it is stopped. */
int advfs_v5_cancel_removal(struct super_block *sb, uint32_t vd)
{
	struct v5_vol *vol = advfs_v5_vol(V5_SB(sb), vd);
	struct table *tab;
	int err;

	if (!vol)
		return -ENODEV;
	if (vol->state != ADVFS5_VOL_REMOVING)
		return -EINVAL;
	tab = kvzalloc(sizeof(*tab), GFP_KERNEL);
	if (!tab)
		return -ENOMEM;
	tab->vd = vd;
	tab->blk_cnt = vol->nblk;
	tab->member = vol->member;
	tab->vol = vol;
	tab->state = ADVFS5_VOL_IN_USE;
	err = table_change(sb, tab);
	kvfree(tab);
	if (!err)
		advfs_info(sb, "volume %u is not removed after all\n", vd);
	return err;
}

/* The caller has vols_lock, and the filesystem stays writable */
int advfs_v5_remove_volume(struct super_block *sb, uint32_t vd)
{
	struct v5_sb *vs = V5_SB(sb);
	struct v5_vol *vol = vd <= ADVFS5_MAX_VD ? advfs_v5_vol(vs, vd) : NULL;
	struct vol_writer *w;
	struct table *tab;
	uint64_t own;
	int err;

	if (!vd)
		return -EINVAL;
	/* It has the log and the table */
	if (vd == 1)
		return -EBUSY;
	if (!vol)
		return -ENODEV;
	/* The VFS keeps this one open until the end of the mount, and shuts the
	 * filesystem down if it goes away */
	if (!vol->file) {
		advfs_err(sb, "volume %u is the one that was mounted. Mount by volume 1 to remove it.\n",
		    vd);
		return -EBUSY;
	}
	w = kzalloc(sizeof(*w), GFP_KERNEL);
	tab = kvzalloc(sizeof(*tab), GFP_KERNEL);
	if (!w || !tab) {
		err = -ENOMEM;
		goto out;
	}
	tab->vd = vd;
	tab->blk_cnt = vol->nblk;
	tab->member = vol->member;
	tab->vol = vol;
	tab->state = ADVFS5_VOL_REMOVING;
	err = own_blks(sb, vol, &own);
	if (!err)
		err = room_for(sb, vol, own);
	if (!err && vol->state != ADVFS5_VOL_REMOVING)
		err = table_change(sb, tab);
	if (!err)
		err = take_all(sb, vol);
	if (!err) {
		tab->state = 0;
		tab->vol = NULL;
		err = table_change(sb, tab);
	}
	/* The table without it is in its place before the header goes. If it were only
	 * in the log, a log that is lost later would bring the volume back. */
	if (!err)
		err = advfs_log5_renew(&vs->log);
	if (err) {
		advfs_warn(sb, "volume %u is not removed: %d\n", vd, err);
		/* Also if an earlier removal has not got to its end. After an
		 * error of the log nobody knows if the table is on the disk, but
		 * then nothing is written here either. */
		tab->state = ADVFS5_VOL_IN_USE;
		tab->vol = vol;
		if (vol->state != ADVFS5_VOL_IN_USE)
			table_change(sb, tab);
		goto out;
	}
	w->vol = vol;
	w->blk_size = vs->blk_size;
	if (write_hdrs(w, ADVFS_R64(vol->hdr.far_pos), NULL))
		advfs_warn(sb, "volume %u is removed, but its header could not be deleted\n",
		    vd);
	writer_wait(w);
	advfs_v5_remove_path(vs, vol->path);
	detach(sb, vol);
	write_counts(sb);
	advfs_info(sb, "volume %u removed\n", vd);
out:
	kvfree(tab);
	kfree(w);
	return err;
}
