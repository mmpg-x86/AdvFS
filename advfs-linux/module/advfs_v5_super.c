// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_super.c -- mount of filesystems of version 5
 *
 * A read-only mount writes nothing: if the log has to be replayed, the new
 * contents of the blocks stay in memory. A writable one is an experiment.
 */

#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/fs_context.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/statfs.h>
#include <linux/unaligned.h>

#include "advfs_v5.h"

#define HDR_BUF	4096	/* for the largest sectors */

/* ------------------------------------------------------------------ */
/* Volumes                                                            */
/* ------------------------------------------------------------------ */

/* The header of a volume. first is what is in the first place, and h the newest copy. */
struct v5_hdrs {
	advfs5_hdr_t	first, h;
};

/* The copy of the header at byte pos, or NULL if it cannot be read. For blocks of size
 * bytes, as the device has them now. */
static const advfs5_hdr_t *v5_bread_hdr(struct block_device *bdev, uint64_t pos,
    uint32_t size, struct buffer_head **bh)
{
	*bh = pos + size > bdev_nr_bytes(bdev) ? NULL :
	    __bread(bdev, div_u64(pos, size), size);
	return *bh ? (const void *)((*bh)->b_data + (pos & (size - 1))) : NULL;
}

/* The power can have gone while the header was changed. Then one copy has it already. */
static void v5_newest_hdr(struct super_block *sb, struct block_device *bdev,
    const char *name, advfs5_hdr_t *h, uint64_t pos)
{
	const advfs5_hdr_t *copy;
	struct buffer_head *bh;

	copy = pos ? v5_bread_hdr(bdev, pos, ADVFS_BH_SIZE, &bh) : NULL;
	if (!copy) {
		if (pos)
			advfs_warn(sb, "%s: the copy of the header at byte %llu cannot be read\n",
			    name, pos);
		return;
	}
	if (advfs5_hdr_check(copy, pos) != ADVFS5_HDR_OK) {
		advfs_warn(sb, "%s: the copy of the header at byte %llu is damaged\n",
		    name, pos);
	} else if (advfs5_hdr_compare(h, copy) == ADVFS5_HDR_NEWER) {
		advfs_info(sb, "%s: the last change of the header was not finished, using the copy at byte %llu\n",
		    name, pos);
		*h = *copy;
		h->pos = ADVFS_W64(ADVFS5_HDR_POS);
		advfs5_hdr_seal(h);
	}
	brelse(bh);
}

/* With blocks of ADVFS_BH_SIZE. -ENOENT if this is no volume of version 5, or none
 * that can be used. */
static int v5_read_hdr(struct super_block *sb, struct block_device *bdev,
    const char *name, struct v5_hdrs *r)
{
	enum advfs5_hdr_state state;
	const advfs5_hdr_t *h;
	struct buffer_head *bh;

	h = v5_bread_hdr(bdev, ADVFS5_HDR_POS, ADVFS_BH_SIZE, &bh);
	if (!h) {
		advfs_err(sb, "%s: the header cannot be read\n", name);
		return -EIO;
	}
	r->first = *h;
	brelse(bh);
	state = advfs5_hdr_check(&r->first, ADVFS5_HDR_POS);
	if (state == ADVFS5_HDR_REV) {
		advfs_err(sb, "%s has version 5 of the format with layout revision %u, this module only knows revision %u\n",
		    name, ADVFS_R32(r->first.layout_rev), ADVFS5_LAYOUT_REV);
		return -EINVAL;
	}
	if (state != ADVFS5_HDR_OK) {
		advfs_err(sb, "%s: the header of version 5 is damaged, or is not there: %s\n",
		    name, advfs5_hdr_strstate(state));
		return -ENOENT;
	}
	r->h = r->first;
	v5_newest_hdr(sb, bdev, name, &r->h, ADVFS5_HDR_NEAR_POS);
	v5_newest_hdr(sb, bdev, name, &r->h, ADVFS_R64(r->h.far_pos));
	return 0;
}

/* A disk that was a volume once can still be given to a mount. Its number can have
 * another one now, which has a higher member number, as those are never used again. */
static void v5_drop_volume(struct super_block *sb, struct v5_vol *vol)
{
	struct v5_sb *vs = V5_SB(sb);
	struct advfs_volume *av = &vs->sbi.vols[vol->vd - 1];

	advfs_warn(sb, "%s is not used: as volume %u with member number %llu, it does not belong to the filesystem any more, or not yet\n",
	    vol->path, vol->vd, vol->member);
	vs->vol[vol->vd] = NULL;
	vs->vol_count--;
	av->state = ADVFS_VDS_UNUSED;
	av->bdev = NULL;
	av->bdev_file = NULL;
	advfs_v5_remove_path(vs, vol->path);
	advfs_v5_put_volume(sb, vol);
	kfree(vol);
}

/* The device needs pages that nobody changes while they are written, as for checksums.
 * The VFS only looks at the first device. */
static void v5_stable_writes(struct super_block *sb, struct block_device *bdev)
{
	struct inode *inode;

	if (!bdev_stable_writes(bdev) || sb->s_iflags & SB_I_STABLE_WRITES)
		return;
	/* An inode that comes after this looks at it in advfs_v5_init_data() */
	sb->s_iflags |= SB_I_STABLE_WRITES;
	smp_mb();	/* pairs with the one there */
	spin_lock(&sb->s_inode_list_lock);
	list_for_each_entry(inode, &sb->s_inodes, i_sb_list)
		mapping_set_stable_writes(inode->i_mapping);
	spin_unlock(&sb->s_inode_list_lock);
}

static void v5_use_features(struct v5_sb *vs)
{
	WRITE_ONCE(vs->features.incompat, ADVFS_R64(vs->hdr.incompat));
	WRITE_ONCE(vs->features.ro_compat, ADVFS_R64(vs->hdr.ro_compat));
	WRITE_ONCE(vs->features.log_incompat, ADVFS_R64(vs->hdr.log_incompat));
}

/* The volume belongs to the filesystem from here on, with its file */
int advfs_v5_take_volume(struct super_block *sb, struct block_device *bdev,
    struct file *file, const char *name, const advfs5_hdr_t *h,
    uint32_t state)
{
	struct v5_sb *vs = V5_SB(sb);
	uint32_t vd = ADVFS_R16(h->vd_index);
	struct v5_vol *vol;

	if (memcmp(h->meta_uuid, vs->uuid, sizeof(vs->uuid)) ||
	    ADVFS_R32(h->blk_size) != vs->blk_size) {
		advfs_err(sb, "%s is a volume of another filesystem\n", name);
		return -EINVAL;
	}
	vol = vs->vol[vd];
	if (vol && vol->file && vol->member < ADVFS_R64(h->member)) {
		v5_drop_volume(sb, vol);
	} else if (vol && file && vol->member > ADVFS_R64(h->member)) {
		advfs_warn(sb, "%s is not used: it was volume %u before the one that is there now\n",
		    name, vd);
		advfs_v5_remove_path(vs, name);
		return -ENOENT;
	} else if (vol) {
		if (vol->member == ADVFS_R64(h->member))
			advfs_err(sb, "%s: volume %u is given twice\n", name, vd);
		else
			advfs_err(sb, "%s is volume %u now, mount by it, not by the disk that was it before\n",
			    name, vd);
		return -EINVAL;
	}
	/* A page can have blocks of two volumes then, and iomap cannot read it, see
	 * advfs_iomap_readahead() */
	if (LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0) && vd != 1 &&
	    vs->blk_size < PAGE_SIZE) {
		advfs_err(sb, "several volumes with blocks smaller than a page need Linux 6.19 or later\n");
		return -EINVAL;
	}
	if (ADVFS_R64(h->blk_cnt) > bdev_nr_bytes(bdev) >> vs->blk_bits) {
		advfs_err(sb, "%s: volume %u has %llu blocks of %u bytes, but the device is smaller\n",
		    name, vd, ADVFS_R64(h->blk_cnt), vs->blk_size);
		return -EINVAL;
	}
	vol = kzalloc(sizeof(*vol), GFP_KERNEL);
	if (!vol)
		return -ENOMEM;
	/* Another program can have the device open. Then its cache can have
	 * buffers of an earlier mount, and the marks that they are checked. */
	sync_blockdev(bdev);
	invalidate_bdev(bdev);
	vol->path = kstrdup(name, GFP_KERNEL);
	if (!vol->path) {
		kfree(vol);
		return -ENOMEM;
	}
	vol->bdev = bdev;
	vol->file = file;
	vol->vd = vd;
	vol->state = state;
	init_rwsem(&vol->cells.sem);
	init_rwsem(&vol->summary.sem);
	init_rwsem(&vol->bitmap.sem);
	mutex_init(&vol->busy_lock);
	xa_init(&vol->busy);
	vol->nblk = ADVFS_R64(h->blk_cnt);
	vol->member = ADVFS_R64(h->member);
	vol->hdr = vol->first = *h;
	vol->meta_blk = ADVFS_R64(h->meta_blk);
	vol->meta_copy = ADVFS_R64(h->meta_copy);
	v5_stable_writes(sb, bdev);
	/* With everything that is set above, for those who have no lock */
	smp_store_release(&vs->vol[vd], vol);
	if (vd == 1) {
		vs->hdr = *h;
		v5_use_features(vs);
	}
	if (state != ADVFS5_VOL_ADDING)
		advfs_v5_use_volume(vs, vol);
	return 0;
}

/* The volume is one of those that a file can have blocks on */
void advfs_v5_use_volume(struct v5_sb *vs, struct v5_vol *vol)
{
	struct advfs_volume *av = &vs->sbi.vols[vol->vd - 1];

	vs->vol_count++;
	/* What the log needs of it */
	av->vd_index = vol->vd;
	av->bdev = vol->bdev;
	av->bdev_file = vol->file;
	mutex_init(&av->sbm_lock);
	smp_store_release(&av->state, ADVFS_VDS_ACTIVE);
	if (vol->vd > vs->sbi.max_vd_index)
		smp_store_release(&vs->sbi.max_vd_index, vol->vd);
}

static int v5_add_volumes(struct super_block *sb, const char *paths)
{
	struct v5_hdrs *r = kmalloc(sizeof(*r), GFP_KERNEL);
	char *buf, *p, *path;
	int err = 0;

	p = buf = kstrdup(paths, GFP_KERNEL);
	if (!buf || !r) {
		kfree(buf);
		kfree(r);
		return -ENOMEM;
	}
	while (!err && (path = strsep(&p, ":"))) {
		struct file *file;

		if (!*path)
			continue;
		file = advfs_open_volume(sb, path, BLK_OPEN_READ |
		    BLK_OPEN_RESTRICT_WRITES |
		    (sb_rdonly(sb) ? 0 : BLK_OPEN_WRITE));
		if (IS_ERR(file)) {
			err = PTR_ERR(file);
			advfs_err(sb, "cannot open volume %s: %d\n", path, err);
			break;
		}
		if (file_bdev(file) == sb->s_bdev) {
			advfs_err(sb, "volume %s is given twice\n", path);
			err = -EINVAL;
		}
		if (!err)
			err = set_blocksize(file, ADVFS_BH_SIZE);
		if (!err)
			err = v5_read_hdr(sb, file_bdev(file), path, r);
		if (!err)
			err = set_blocksize(file, V5_SB(sb)->blk_size);
		if (!err)
			err = advfs_v5_take_volume(sb, file_bdev(file), file,
			    path, &r->h, ADVFS5_VOL_IN_USE);
		if (!err)
			V5_SB(sb)->vol[ADVFS_R16(r->h.vd_index)]->first =
			    r->first;
		else
			advfs_close_volume(sb, file);
		/* One that is needed will be missed, see v5_check_volumes() */
		if (err == -ENOENT) {
			advfs_v5_remove_path(V5_SB(sb), path);
			err = 0;
		}
	}
	kfree(buf);
	kfree(r);
	return err;
}

/* ------------------------------------------------------------------ */
/* The fixed cells                                                    */
/* ------------------------------------------------------------------ */

/* Fixed cell n of a volume, into c */
static int v5_fixed_cell(struct super_block *sb, uint32_t vd, uint32_t n,
    advfs5_cell_t *c)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(vd, n) };
	int err;

	err = advfs_v5_read_cell(sb, advfs5_cell_addr(vd, ADVFS5_FIXED_BLK, n),
	    &owner, c);
	if (!err && advfs5_cell_access(c) == ADVFS5_REFUSE) {
		advfs_err(sb, "volume %u has records that this module does not know\n",
		    vd);
		err = -EINVAL;
	} else if (!err && advfs5_cell_access(c) != ADVFS5_READ_WRITE) {
		V5_SB(sb)->unknown = true;	/* for v5_begin_write() */
	}
	return err;
}

/* The size of a metadata file from its first cell */
static uint64_t v5_file_blks(struct super_block *sb, const advfs5_cell_t *c)
{
	const advfs5_file_t *f = advfs5_cellrec_find(c, ADVFS5_CR_FILE);

	return ADVFS_R64(f->size) >> V5_SB(sb)->blk_bits;
}

/*
 * For a writable mount, both blocks with the fixed cells have to be there and
 * equal, as they change together. The first one decides if both are right.
 */
int advfs_v5_equal_fixed(struct super_block *sb, struct v5_vol *vol)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_CELLS,
		.file = ADVFS5_FIXED_FILE(vol->vd, ADVFS5_FIXED_CELLS),
		.pos = ADVFS5_FIXED_BLK,
	};
	const uint64_t blk[2] = { vol->meta_blk, vol->meta_copy };
	struct v5_sb *vs = V5_SB(sb);
	const size_t head = sizeof(advfs5_blk_t);
	struct buffer_head *bh[2];
	uint32_t i, from;
	int err = 0;

	for (i = 0; i < 2; i++) {
		bh[i] = advfs_v5_bread(sb, advfs5_addr(vol->vd, blk[i]),
		    &owner);
		/* What cannot be read could be the newer one */
		if (IS_ERR(bh[i]) && bh[i] != ERR_PTR(-EUCLEAN))
			err = PTR_ERR(bh[i]);
	}
	if (IS_ERR(bh[0]) && IS_ERR(bh[1]))
		return PTR_ERR(bh[0]);
	from = IS_ERR(bh[0]) ? 1 : 0;
	i = !from;
	if (err || (!IS_ERR(bh[i]) && !memcmp(bh[0]->b_data + head,
	    bh[1]->b_data + head, vs->blk_size - head)))
		goto out;

	advfs_warn(sb, "volume %u: writing %s of metadata again\n", vol->vd,
	    i ? "the copy of the first block" : "the first block");
	if (IS_ERR(bh[i])) {
		bh[i] = __getblk(vol->bdev, blk[i], vs->blk_size);
		if (!bh[i]) {
			err = -ENOMEM;
			goto out;
		}
	}
	lock_buffer(bh[i]);
	memcpy(bh[i]->b_data, bh[from]->b_data, vs->blk_size);
	((advfs5_blk_t *)bh[i]->b_data)->addr =
	    ADVFS_W64(advfs5_addr(vol->vd, blk[i]));
	advfs5_blk_seal(bh[i]->b_data, vs->blk_size,
	    ADVFS_R64(((advfs5_blk_t *)bh[i]->b_data)->seq));
	set_buffer_uptodate(bh[i]);
	set_buffer_advfs_checked(bh[i]);
	unlock_buffer(bh[i]);
	mark_buffer_dirty(bh[i]);
	err = __sync_dirty_buffer(bh[i], REQ_SYNC | REQ_PREFLUSH | REQ_FUA);
out:
	if (err) {
		for (i = 0; i < 2; i++)
			if (!IS_ERR_OR_NULL(bh[i]))
				brelse(bh[i]);
		return err;
	}
	/* Both can be there from a try that failed later */
	brelse(vol->fixed);
	brelse(vol->fixed_copy);
	vol->fixed = bh[0];
	vol->fixed_copy = bh[1];
	return 0;
}

int advfs_v5_load_volume(struct super_block *sb, uint32_t vd,
    advfs5_cell_t *c)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_CELLS,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_CELLS),
		.pos = ADVFS5_FIXED_BLK,
	};
	struct v5_vol *vol = V5_SB(sb)->vol[vd];
	const advfs5_volume_t *v;
	struct buffer_head *bh;
	int err;

	bh = advfs_v5_bread(sb, advfs5_addr(vd, vol->meta_blk), &owner);
	if (bh == ERR_PTR(-EUCLEAN) || bh == ERR_PTR(-EIO)) {
		bh = advfs_v5_bread(sb, advfs5_addr(vd, vol->meta_copy),
		    &owner);
		if (!IS_ERR(bh))
			advfs_warn(sb, "volume %u: using the copy of the first block of metadata, run fsck\n",
			    vd);
	}
	if (IS_ERR(bh))
		return PTR_ERR(bh);
	vol->fixed = bh;
	err = v5_fixed_cell(sb, vd, ADVFS5_FIXED_VOLUME, c);
	if (err)
		return err;
	v = advfs5_cellrec_find(c, ADVFS5_CR_VOLUME);
	vol->reserve = min(ADVFS_R64(v->reserve), vol->nblk);
	if (vol->state == ADVFS5_VOL_IN_USE)
		atomic64_add(vol->reserve, &V5_SB(sb)->reserve);
	if (ADVFS_R64(v->member) != vol->member) {
		advfs_err(sb, "volume %u: the header is of member %llu, but the metadata of member %llu\n",
		    vd, vol->member, ADVFS_R64(v->member));
		return -EUCLEAN;
	}
	err = v5_fixed_cell(sb, vd, ADVFS5_FIXED_CELLS, c);
	if (!err) {
		vol->cell_blks = v5_file_blks(sb, c);
		err = advfs_v5_map_init(&vol->cells, c);
	}
	if (!err)
		err = v5_fixed_cell(sb, vd, ADVFS5_FIXED_BITMAP, c);
	if (!err)
		err = advfs_v5_map_init(&vol->bitmap, c);
	if (!err)
		err = v5_fixed_cell(sb, vd, ADVFS5_FIXED_SUMMARY, c);
	if (!err)
		err = advfs_v5_map_init(&vol->summary, c);
	return err;
}

/* One entry of the table of volumes */
static int v5_check_member(struct super_block *sb, const advfs5_vol_t *e,
    unsigned long *seen)
{
	struct v5_sb *vs = V5_SB(sb);
	uint32_t vd = ADVFS_R16(e->vd_index);
	struct v5_vol *vol = vs->vol[vd];
	uint64_t nblk = ADVFS_R64(e->blk_cnt);

	if (ADVFS_R16(e->state) == ADVFS5_VOL_ADDING) {
		vs->vols_adding = true;
		return 0;	/* as if it were not there */
	}
	__set_bit(vd, seen);
	if (!vol || vol->member != ADVFS_R64(e->member)) {
		advfs_err(sb, "volume %u is missing: member %llu, with %llu blocks of %u bytes\n",
		    vd, ADVFS_R64(e->member), nblk, vs->blk_size);
		return -ENXIO;
	}
	if (nblk != vol->nblk) {
		if (nblk > bdev_nr_bytes(vol->bdev) >> vs->blk_bits) {
			advfs_err(sb, "volume %u has %llu blocks of %u bytes, but the device is smaller\n",
			    vd, nblk, vs->blk_size);
			return -EINVAL;
		}
		/* A change of the size was not finished */
		vol->nblk = nblk;
	}
	vol->state = ADVFS_R16(e->state);
	return 0;
}

/* Are all volumes there, and no others? Every missing one gets a message. */
static int v5_check_volumes(struct super_block *sb, advfs5_cell_t *c)
{
	struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FS) };
	DECLARE_BITMAP(seen, ADVFS5_MAX_VD + 1) = {};
	struct v5_sb *vs = V5_SB(sb);
	const advfs5_fs_t *fs;
	const advfs5_vols_t *v;
	uint32_t total, i, n = 0, vd = 0, last = 0;
	uint64_t next;
	int err, ret = 0;

	err = v5_fixed_cell(sb, 1, ADVFS5_FIXED_FS, c);
	if (err)
		return err;
	fs = advfs5_cellrec_find(c, ADVFS5_CR_FS);
	total = ADVFS_R16(fs->nr_vols);
	for (;;) {
		const advfs5_vol_t *e;

		if (advfs5_cell_access(c) == ADVFS5_REFUSE)
			return -EINVAL;
		if (advfs5_cell_access(c) != ADVFS5_READ_WRITE)
			vs->unknown = true;
		v = advfs5_cellrec_find(c, ADVFS5_CR_VOLS);
		if (!v || ADVFS_R16(v->first) != n)
			goto bad;
		e = (const void *)(v + 1);
		for (i = 0; i < ADVFS_R16(v->count); i++, e++) {
			vd = ADVFS_R16(e->vd_index);
			if (vd <= last)
				goto bad;
			last = vd;
			err = v5_check_member(sb, e, seen);
			if (err)
				ret = err;
		}
		n += ADVFS_R16(v->count);
		next = ADVFS_R64(c->next);
		if (!next)
			break;
		owner.place++;
		err = advfs_v5_read_cell(sb, next, &owner, c);
		if (err)
			return err;
	}
	if (n != total)
		goto bad;
	if (ret) {
		advfs_err(sb, "give all volumes, the others than the first with volumes=\n");
		return ret;
	}
	/* The first device has the identity of the mount */
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		if (vs->vol[vd] && !test_bit(vd, seen) && !vs->vol[vd]->file) {
			advfs_err(sb, "volume %u does not belong to the filesystem any more, or not yet. Mount it by another one.\n",
			    vd);
			return -EINVAL;
		}
		if (!vs->vol[vd] || test_bit(vd, seen))
			continue;
		/* A removal starts a new log before it changes the table */
		if (vs->log_open &&
		    advfs_log5_has_volume(&vs->log, vs->vol[vd]->bdev)) {
			advfs_err(sb, "the journal has blocks of volume %u, which the table does not have\n",
			    vd);
			return -EUCLEAN;
		}
		v5_drop_volume(sb, vs->vol[vd]);
	}
	return 0;
bad:
	advfs_err(sb, "the table of the volumes is damaged\n");
	return -EUCLEAN;
}

/* ------------------------------------------------------------------ */
/* Filesets                                                           */
/* ------------------------------------------------------------------ */

static void v5_free_set(struct v5_set *set)
{
	advfs_v5_map_free(&set->dir);
	advfs_v5_quota_free(set);
	if (set->dev && !MAJOR(set->dev))
		free_anon_bdev(set->dev);
	kfree(set);
}

static struct v5_set *v5_load_set(struct super_block *sb, uint32_t num,
    uint64_t cell, uint32_t reuse)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_DIRECTORY_FILE(num), .reuse = reuse };
	struct v5_set *set = kzalloc(sizeof(*set), GFP_KERNEL);
	advfs5_cell_t *c = kmalloc(sizeof(*c), GFP_KERNEL);
	const advfs5_fileset_t *f;
	uint32_t flags = 0;
	int err = -ENOMEM;

	if (set)
		init_rwsem(&set->dir.sem);
	if (set && c)
		err = advfs_v5_read_cell(sb, cell, &owner, c);
	if (!err && advfs5_cell_access(c) == ADVFS5_REFUSE) {
		advfs_err(sb, "fileset %u has records or marks that this module does not know\n",
		    num);
		err = -EOPNOTSUPP;
	}
	if (!err && !sb_rdonly(sb) &&
	    advfs5_cell_access(c) != ADVFS5_READ_WRITE) {
		advfs_warn(sb, "fileset %u has records that this module does not know, so its files cannot be changed\n",
		    num);
	}
	if (!err) {
		f = advfs5_cellrec_find(c, ADVFS5_CR_FILESET);
		set->num = num;
		set->reuse = reuse;
		memcpy(set->name, f->name, sizeof(f->name));
		atomic64_set(&set->files, ADVFS_R64(f->files));
		flags = ADVFS_R32(f->flags);
		/* Also a read-only mount can be writable later */
		set->read_only = advfs5_cell_access(c) != ADVFS5_READ_WRITE ||
		    flags & ADVFS5_FSET_READONLY;
		set->cell = cell;
		set->dir_blks = v5_file_blks(sb, c);
		err = advfs_v5_map_init(&set->dir, c);
	}
	if (!err)
		err = advfs_v5_quota_load(sb, set, flags, c);
	kfree(c);
	if (!err)
		return set;
	if (set)
		v5_free_set(set);
	return ERR_PTR(err);
}

/* The next number in use in a file directory with blks blocks, from *num on and up
 * to last. -ENOENT if there is none. */
int advfs_v5_next_num(struct super_block *sb, struct v5_map *dir,
    uint64_t dir_file, uint32_t dir_reuse, uint64_t blks, uint64_t last,
    uint64_t *num, uint64_t *cell, uint32_t *reuse)
{
	struct v5_sb *vs = V5_SB(sb);
	const uint64_t begin = *num;
	const uint32_t per = advfs5_per_blk(vs->blk_size,
	    sizeof(advfs5_filenum_t));

	for (; *num <= last; (*num)++) {
		struct advfs5_extent x;
		uint32_t entry;
		uint64_t blk;
		int err;

		blk = advfs5_filenum_blk(vs->blk_size, *num, &entry);
		if (blk >= blks)
			break;
		if (!entry || *num == begin) {
			cond_resched();
			if (fatal_signal_pending(current))
				return -EINTR;
			err = advfs_v5_lookup(sb, dir, blk, &x);
			if (err)
				return err;
			if (!x.vd) {
				/* To the last entry of the block */
				*num += per - 1 - entry;
				continue;
			}
		}
		err = advfs_v5_file_lookup(sb, dir, dir_file, dir_reuse, *num,
		    cell, reuse);
		if (err != -ENOENT)
			return err;
	}
	return -ENOENT;
}

static int v5_next_set(struct super_block *sb, uint64_t *num, uint64_t *cell,
    uint32_t *reuse)
{
	struct v5_sb *vs = V5_SB(sb);

	return advfs_v5_next_num(sb, &vs->set_dir, ADVFS5_FIXED_FILE(1,
	    ADVFS5_FIXED_FILESETS), 0, vs->set_blks, ADVFS5_MAX_FILESET, num,
	    cell, reuse);
}

/* A fileset that was loaded is kept, or the one that is there already is used in
 * its place */
static struct v5_set *v5_keep_set(struct v5_sb *vs, struct v5_set *new)
{
	struct v5_set *set;
	int err;

	list_for_each_entry(set, &vs->sets, list) {
		if (set->num == new->num) {
			v5_free_set(new);
			return set;
		}
	}
	err = get_anon_bdev(&new->dev);
	if (err) {
		v5_free_set(new);
		return ERR_PTR(err);
	}
	list_add_tail(&new->list, &vs->sets);
	return new;
}

/*
 * The fileset with this name. Without a name there has to be only one. It is
 * kept until the filesystem is unmounted.
 */
static struct v5_set *v5_get_set(struct super_block *sb, const char *name)
{
	struct v5_sb *vs = V5_SB(sb);
	struct v5_set *found = NULL, *set;
	uint32_t reuse, count = 0;
	uint64_t num, cell;
	int err, bad = 0;

	mutex_lock(&vs->lock);
	for (num = 1; !(err = v5_next_set(sb, &num, &cell, &reuse)); num++) {
		set = v5_load_set(sb, num, cell, reuse);
		if (IS_ERR(set)) {
			err = PTR_ERR(set);
			if (err == -ENOMEM)
				break;
			/* It does not keep the others from being used, but
			 * may be the one that is meant */
			advfs_err(sb, "fileset %llu cannot be used: %d\n", num,
			    err);
			bad = err;
			count++;
			continue;
		}
		count++;
		if (name ? !strcmp(set->name, name) : !found) {
			found = set;
			if (name) {
				err = 0;
				break;
			}
			continue;
		}
		v5_free_set(set);
	}
	if (err == -ENOENT)
		err = 0;
	if (!err && !name && count > 1) {
		advfs_err(sb, "there is more than one fileset, choose one with fileset=\n");
		err = -EINVAL;
	}
	if (!err && !found && bad) {
		err = bad;
	} else if (!err && !found) {
		advfs_err(sb, "there is no fileset %s\n", name ? name : "");
		err = -ENOENT;
	}
	if (!err) {
		found = v5_keep_set(vs, found);
	} else {
		if (found)
			v5_free_set(found);
		found = ERR_PTR(err);
	}
	mutex_unlock(&vs->lock);
	return found;
}

/* The fileset with this number */
struct v5_set *advfs_v5_get_set(struct super_block *sb, uint64_t num)
{
	struct v5_sb *vs = V5_SB(sb);
	struct v5_set *set;
	uint32_t reuse;
	uint64_t cell;
	int err;

	mutex_lock(&vs->lock);
	err = advfs_v5_file_lookup(sb, &vs->set_dir, ADVFS5_FIXED_FILE(1,
	    ADVFS5_FIXED_FILESETS), 0, num, &cell, &reuse);
	set = err ? ERR_PTR(err) : v5_load_set(sb, num, cell, reuse);
	if (!IS_ERR(set))
		set = v5_keep_set(vs, set);
	mutex_unlock(&vs->lock);
	return set;
}

/* One that was mounted before, as a file handle comes from one of these. NULL if
 * there is none. */
struct v5_set *advfs_v5_mounted_set(struct super_block *sb, uint32_t num,
    uint32_t reuse)
{
	struct v5_sb *vs = V5_SB(sb);
	struct v5_set *set, *found = NULL;

	mutex_lock(&vs->lock);
	list_for_each_entry(set, &vs->sets, list)
		if (set->num == num && set->reuse == reuse && set->mounted)
			found = set;
	mutex_unlock(&vs->lock);
	return found;
}

/* The first fileset that is mounted has the number of the block device, as there
 * are programs that look for a mount with it. Nobody has seen another number
 * before. */
static void v5_mounted(struct super_block *sb, struct v5_set *set)
{
	struct v5_sb *vs = V5_SB(sb);
	const struct v5_set *other;
	bool first = true;

	mutex_lock(&vs->lock);
	list_for_each_entry(other, &vs->sets, list)
		if (other->mounted)
			first = false;
	set->mounted = true;
	if (first) {
		free_anon_bdev(set->dev);
		set->dev = sb->s_dev;
	}
	mutex_unlock(&vs->lock);
}

static struct inode *v5_root(struct super_block *sb, const char *name)
{
	struct v5_set *set = v5_get_set(sb, name);

	if (IS_ERR(set))
		return ERR_CAST(set);
	v5_mounted(sb, set);
	advfs_v5_quota_show(sb, set);
	/* The check of its cell has seen that it is a folder */
	return advfs_v5_iget(sb, set, ADVFS5_FILE_ROOT, 0, true);
}

/* Is this one of the paths, with a colon between them? */
static bool v5_has_path(const char *paths, const char *path, size_t len)
{
	size_t n;

	for (; paths && *paths; paths += n + (paths[n] == ':')) {
		n = strcspn(paths, ":");
		if (n == len && !strncmp(paths, path, len))
			return true;
	}
	return false;
}

/* A second mount has to give all volumes of the first one. It can have others that the
 * filesystem does not use, just as the first one. */
static bool v5_same_volumes(struct super_block *sb, const char *paths)
{
	struct v5_sb *vs = V5_SB(sb);
	const char *p;
	bool same = true;
	size_t n;

	if (!paths)
		return true;
	mutex_lock(&vs->lock);
	for (p = vs->volume_paths; p && *p && same; p += n + (p[n] == ':')) {
		n = strcspn(p, ":");
		same = v5_has_path(paths, p, n);
	}
	for (p = paths; *p && same; p += n + (p[n] == ':')) {
		n = strcspn(p, ":");
		if (!v5_has_path(vs->volume_paths, p, n))
			advfs_warn(sb, "%.*s is not used: the filesystem is mounted already without it\n",
			    (int)n, p);
	}
	mutex_unlock(&vs->lock);
	return same;
}

/* The super block can be there already, with another fileset */
int advfs_v5_select(struct fs_context *fc, const char *name)
{
	struct v5_sb *vs = V5_SB(fc->root->d_sb);
	const struct advfs_mount_opts *opts = fc->fs_private;
	struct dentry *root;
	struct inode *inode;

	/* It can be mounted already */
	if (opts->norecovery != vs->norecovery)
		return invalf(fc, "the volume is mounted already %s norecovery",
		    vs->norecovery ? "with" : "without");
	if (!v5_same_volumes(fc->root->d_sb, opts->all_paths))
		return invalf(fc, "the volume is mounted already with other volumes");
	inode = v5_root(fc->root->d_sb, name);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	if (inode == d_inode(fc->root)) {
		iput(inode);
		return 0;
	}
	root = d_obtain_root(inode);
	if (IS_ERR(root))
		return PTR_ERR(root);
	dput(fc->root);
	fc->root = root;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Super block                                                        */
/* ------------------------------------------------------------------ */

/* A level for the bitmap, and more until one has a single block */
static uint32_t v5_sum_levels(const struct v5_sb *vs, uint64_t count)
{
	const uint32_t per = advfs5_per_blk(vs->blk_size,
	    sizeof(advfs5_areas_t));
	uint32_t n = 1;

	count = DIV_ROUND_UP_ULL(count, advfs5_per_blk(vs->blk_size,
	    sizeof(advfs5_area_t)));
	for (; count > 1; n++)
		count = DIV_ROUND_UP_ULL(count, per);
	return n;
}

/* The lowest level of the summary has the free blocks of each block of the
 * bitmap. The levels above it can be old after a crash. */
int advfs_v5_count_free(struct super_block *sb, uint32_t vd, uint64_t *free)
{
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_SUMMARY,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_SUMMARY),
	};
	struct v5_sb *vs = V5_SB(sb);
	const uint32_t per = advfs5_per_blk(vs->blk_size,
	    sizeof(advfs5_area_t));
	const uint32_t bits = advfs5_group_blks(vs->blk_size);
	struct v5_vol *vol = vs->vol[vd];
	const advfs5_summary_t *s;
	struct buffer_head *bh;
	uint64_t i, count;

	bh = advfs_v5_map_bread(sb, &vol->summary, &owner);
	if (IS_ERR(bh))
		return PTR_ERR(bh);
	s = (const void *)(bh->b_data + sizeof(advfs5_blk_t));
	count = ADVFS_R32(s->version) == ADVFS5_SUM_VERSION ?
	    ADVFS_R64(s->count) : 0;
	vol->sum_levels = s->levels;
	brelse(bh);
	if (count != DIV_ROUND_UP_ULL(vol->nblk, bits) ||
	    vol->sum_levels != v5_sum_levels(vs, count)) {
		advfs_corrupt(sb, "volume %u: wrong header of the summary of free space\n",
		    vd);
		return -EUCLEAN;
	}
	for (i = 0; i < count; i += per) {
		const advfs5_area_t *a;
		uint32_t k;

		cond_resched();
		if (fatal_signal_pending(current))
			return -EINTR;
		owner.pos = ADVFS5_SUM_BLK(0) + div_u64(i, per);
		bh = advfs_v5_map_bread(sb, &vol->summary, &owner);
		if (IS_ERR(bh))
			return PTR_ERR(bh);
		a = (const void *)(bh->b_data + sizeof(advfs5_blk_t));
		for (k = 0; k < per && k < count - i; k++)
			*free += min(ADVFS_R32(a[k].free), bits);
		brelse(bh);
	}
	return 0;
}

/* Not a wrong number after an error, but none */
static int v5_count_all_free(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	uint64_t free = 0;
	uint32_t vd;
	int err = 0;

	for (vd = 1; vd <= ADVFS5_MAX_VD && !err; vd++) {
		struct v5_vol *vol = advfs_v5_vol(vs, vd);
		uint64_t here = 0;

		if (!vol)
			continue;
		err = advfs_v5_count_free(sb, vd, &here);
		atomic64_set(&vol->free, here);
		/* One that is being removed gets no new blocks */
		if (vol->state == ADVFS5_VOL_IN_USE)
			free += here;
	}
	atomic64_set(&vs->free, err ? 0 : free);
	return err;
}

static int v5_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct super_block *sb = dentry->d_sb;
	struct v5_set *set = V5_I(d_inode(dentry))->set;
	struct v5_sb *vs = V5_SB(sb);
	uint64_t blks = 0, reserve = atomic64_read(&vs->reserve), bfree;
	uint32_t vd;
	int err = 0;

	mutex_lock(&vs->lock);
	if (!vs->free_known) {
		err = v5_count_all_free(sb);
		/* Damage there is no reason not to show the rest */
		if (err != -EINTR && err != -ENOMEM) {
			/* An error of the device can be gone the next time */
			vs->free_known = err != -EIO;
			err = 0;
		}
	}
	bfree = atomic64_read(&vs->free);
	mutex_unlock(&vs->lock);
	if (err)
		return err;
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		const struct v5_vol *vol = advfs_v5_vol(vs, vd);

		if (vol)
			blks += vol->nblk;
		if (vol && vol->state != ADVFS5_VOL_IN_USE)
			blks -= min_t(uint64_t, vol->nblk,
			    atomic64_read(&vol->free));
	}
	buf->f_type = sb->s_magic;
	buf->f_bsize = vs->blk_size;
	buf->f_blocks = blks;
	buf->f_bfree = bfree;
	buf->f_bavail = bfree - min(bfree, reserve);
	/* Every free block has room for the cells of new files */
	buf->f_ffree = buf->f_bavail * advfs5_cells_per_blk(vs->blk_size);
	buf->f_files = atomic64_read(&set->files) + buf->f_ffree;
	buf->f_namelen = ADVFS5_NAME_MAX;
	buf->f_fsid = u64_to_fsid(huge_encode_dev(set->dev));
	advfs_v5_quota_statfs(d_inode(dentry), buf);
	return 0;
}

static int v5_show_options(struct seq_file *m, struct dentry *root)
{
	struct v5_sb *vs = V5_SB(root->d_sb);
	char *path, *end;

	seq_show_option(m, "fileset", V5_I(d_inode(root))->set->name);
	if (vs->norecovery)
		seq_puts(m, ",norecovery");
	if (vs->experimental)
		seq_puts(m, ",experimental");
	if (vs->sbi.quota & QTYPE_MASK_USR)
		seq_puts(m, ",usrquota");
	if (vs->sbi.quota & QTYPE_MASK_GRP)
		seq_puts(m, ",grpquota");
	if (vs->sbi.quota & QTYPE_MASK_PRJ)
		seq_puts(m, ",prjquota");
	mutex_lock(&vs->lock);
	/* One option each, as mount(2) takes no more than 255 bytes for one */
	for (path = vs->volume_paths; path; path = end) {
		end = strchr(path, ':');
		if (end)
			*end = '\0';
		seq_show_option(m, "volumes", path);
		if (end)
			*end++ = ':';
	}
	mutex_unlock(&vs->lock);
	return 0;
}

/* Nothing has a buffer after that, so that the devices can be closed */
static void v5_put_buffers(struct v5_sb *vs)
{
	uint32_t vd;

	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		if (vs->vol[vd]) {
			brelse(vs->vol[vd]->fixed);
			vs->vol[vd]->fixed = NULL;
			brelse(vs->vol[vd]->fixed_copy);
			vs->vol[vd]->fixed_copy = NULL;
		}
	}
	/* All inodes are gone, but a thread can still be at its end */
	if (vs->ioend_wq)
		destroy_workqueue(vs->ioend_wq);
	vs->ioend_wq = NULL;
	if (vs->log_open)
		advfs_log5_close(&vs->log);
	/* After a read-only mount the device has older contents than its cache
	 * can have */
	for (vd = 1; vs->log_open && vd <= ADVFS5_MAX_VD; vd++)
		if (vs->vol[vd])
			invalidate_bdev(vs->vol[vd]->bdev);
	vs->log_open = false;
	advfs_v5_txn_exit(vs);
}

static int v5_sync_fs(struct super_block *sb, int wait)
{
	return wait && V5_SB(sb)->slots ? advfs_log5_force(&V5_SB(sb)->log) : 0;
}

/* The volumes get everything that is in the log */
static int v5_freeze(struct super_block *sb)
{
	return V5_SB(sb)->slots ? advfs_log5_reclaim(&V5_SB(sb)->log) : 0;
}

/* The device is gone */
static void v5_shutdown(struct super_block *sb)
{
	WRITE_ONCE(V5_SB(sb)->down, true);
	if (V5_SB(sb)->log_open)
		advfs_log5_shutdown(&V5_SB(sb)->log);
}

static int v5_write_inode(struct inode *inode, struct writeback_control *wbc)
{
	int err = advfs_v5_write_attrs(inode);

	/* It counts as stored now, and the next fsync() has to try again */
	if (err && !advfs_v5_shut_down(inode->i_sb))
		mark_inode_dirty_sync(inode);
	return err;
}

static void v5_put_super(struct super_block *sb)
{
	/* Who takes blocks gives them back, or others miss them */
	WARN_ON_ONCE(atomic64_read(&V5_SB(sb)->accepted));
	v5_put_buffers(V5_SB(sb));
}

static const struct super_operations v5_sops = {
	.alloc_inode	= advfs_v5_alloc_inode,
	.free_inode	= advfs_v5_free_inode,
	.evict_inode	= advfs_v5_evict_inode,
	.write_inode	= v5_write_inode,
	.put_super	= v5_put_super,
	.statfs		= v5_statfs,
	.sync_fs	= v5_sync_fs,
	.freeze_fs	= v5_freeze,
	.shutdown	= v5_shutdown,
	.show_options	= v5_show_options,
};

bool advfs_v5_sb(struct super_block *sb)
{
	return sb->s_op == &v5_sops;
}

/* Volume 1 decides what all of them have in common, and is changed first */
static void v5_common_hdr(const struct v5_sb *vs, struct v5_vol *vol,
    const advfs5_hdr_t *old)
{
	const advfs5_hdr_t *one = &vs->hdr;
	advfs5_hdr_t *h = &vol->hdr;

	h->layout_rev = one->layout_rev;
	memcpy(h->uuid, one->uuid, sizeof(h->uuid));
	h->incompat = one->incompat;
	h->ro_compat = one->ro_compat;
	h->log_incompat = one->log_incompat;
	h->hash_type = one->hash_type;
	memcpy(h->hash_seed, one->hash_seed, sizeof(h->hash_seed));
	if (memcmp(h, old, sizeof(*old))) {
		h->generation = ADVFS_W64(ADVFS_R64(h->generation) + 1);
		advfs5_hdr_seal(h);	/* v5_same_hdr() needs that */
	}
}

/* Write a copy of the header if it is not equal to the header */
static int v5_equal_hdr(struct super_block *sb, struct v5_vol *vol,
    uint64_t pos, bool change)
{
	struct v5_sb *vs = V5_SB(sb);
	advfs5_hdr_t want = vol->hdr;
	struct buffer_head *bh;
	const advfs5_hdr_t *h;
	int err = 0;

	want.pos = ADVFS_W64(pos);
	advfs5_hdr_seal(&want);
	h = v5_bread_hdr(vol->bdev, pos, vs->blk_size, &bh);
	if (!h)
		return -EIO;
	if (memcmp(h, &want, sizeof(want))) {
		if (!change)
			advfs_warn(sb, "volume %u: writing the header at byte %llu again\n",
			    vol->vd, pos);
		lock_buffer(bh);
		memcpy(bh->b_data + (pos & (vs->blk_size - 1)), &want,
		    sizeof(want));
		unlock_buffer(bh);
		mark_buffer_dirty(bh);
		err = __sync_dirty_buffer(bh, REQ_SYNC | REQ_PREFLUSH |
		    REQ_FUA);
		/* The next look has to see what the device has */
		if (err)
			clear_buffer_uptodate(bh);
	}
	brelse(bh);
	if (!err && pos == ADVFS5_HDR_POS)
		vol->first = want;
	return err;
}

/* If a copy says something else than the header that is used, one of them is wrong, and
 * so is what would be written by it. A copy with an error can say that too. */
static int v5_check_copy(struct super_block *sb, struct v5_vol *vol,
    uint64_t pos)
{
	const advfs5_hdr_t *copy;
	enum advfs5_hdr_order order = ADVFS5_HDR_SAME;
	struct buffer_head *bh;

	copy = v5_bread_hdr(vol->bdev, pos, V5_SB(sb)->blk_size, &bh);
	if (!copy) {
		advfs_err(sb, "volume %u: the copy of the header at byte %llu cannot be read\n",
		    vol->vd, pos);
		return -EIO;
	}
	if (advfs5_hdr_check(copy, pos) == ADVFS5_HDR_OK)
		order = advfs5_hdr_compare(&vol->hdr, copy);
	brelse(bh);
	if (order != ADVFS5_HDR_CONFLICT && order != ADVFS5_HDR_NEWER)
		return 0;
	advfs_err(sb, "volume %u: the header and its copy at byte %llu do not agree, run fsck\n",
	    vol->vd, pos);
	return -EUCLEAN;
}

static int v5_check_copies(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	uint32_t vd;
	int err = 0;

	for (vd = 1; vd <= ADVFS5_MAX_VD && !err; vd++) {
		struct v5_vol *vol = vs->vol[vd];
		uint64_t far_pos;

		if (!vol)
			continue;
		far_pos = ADVFS_R64(vol->hdr.far_pos);
		err = v5_check_copy(sb, vol, ADVFS5_HDR_NEAR_POS);
		if (!err && far_pos)
			err = v5_check_copy(sb, vol, far_pos);
	}
	return err;
}

/*
 * Before anything of the fixed cells and their copy is written: are they where they
 * have to be? A header with a wrong address can have the right
 * checksum, and then the contents of a file would be overwritten.
 */
int advfs_v5_check_places(struct super_block *sb, struct v5_vol *vol)
{
	struct advfs5_extent x;
	int err;

	err = advfs_v5_lookup(sb, &vol->cells, ADVFS5_FIXED_BLK, &x);
	if (err)
		return err;
	if (x.vd != vol->vd || x.unwritten ||
	    x.blk + ADVFS5_FIXED_BLK - x.off != vol->meta_blk) {
		advfs_err(sb, "volume %u: the first block of metadata is not where the header has it, run fsck\n",
		    vol->vd);
		return -EUCLEAN;
	}
	return 0;
}

/* The copies first, so that they are never older than the header after a change */
static int v5_write_hdrs(struct super_block *sb, struct v5_vol *vol, bool change)
{
	const uint64_t far_pos = ADVFS_R64(vol->hdr.far_pos);
	int err = far_pos ? v5_equal_hdr(sb, vol, far_pos, change) : 0;

	if (!err)
		err = v5_equal_hdr(sb, vol, ADVFS5_HDR_NEAR_POS, change);
	return err ? err : v5_equal_hdr(sb, vol, ADVFS5_HDR_POS, change);
}

/* Make the header fit to volume 1 */
static int v5_follow_hdr(struct super_block *sb, struct v5_vol *vol)
{
	advfs5_hdr_t *old = kmalloc(sizeof(*old), GFP_KERNEL);
	int err;

	if (!old)
		return -ENOMEM;
	/* First all copies of what is there, so that they are never two changes apart */
	err = v5_write_hdrs(sb, vol, false);
	*old = vol->hdr;
	if (!err)
		v5_common_hdr(V5_SB(sb), vol, old);
	kfree(old);
	/* After an error the next try goes on with that */
	return err ? err : v5_write_hdrs(sb, vol, true);
}

/* The header, the block with the fixed cells, and their copies */
static int v5_write_copies(struct super_block *sb, struct v5_vol *vol)
{
	int err = v5_follow_hdr(sb, vol);

	if (!err)
		err = advfs_v5_equal_fixed(sb, vol);
	if (err)
		advfs_err(sb, "volume %u: cannot write the copies of metadata: %d\n",
		    vol->vd, err);
	return err;
}

/*
 * Turn on features. Volume 1 has them first, in all copies of its header, and only then
 * they are used and the others get them: whatever is written with them, a module that
 * does not know them sees that. After a power cut in between, or an error, the others
 * get them from the next writable mount. The caller has vols_lock, and the filesystem
 * stays writable.
 */
int advfs_v5_add_features(struct super_block *sb, const struct advfs_features *f)
{
	struct v5_sb *vs = V5_SB(sb);
	struct v5_vol *one = vs->vol[1];
	uint32_t vd;
	int err;

	/* No copy may be two changes behind, also after an error of the last call */
	err = v5_write_hdrs(sb, one, false);
	if (!err && advfs5_hdr_add_features(&one->hdr, f->incompat,
	    f->ro_compat, f->log_incompat))
		err = v5_write_hdrs(sb, one, true);
	if (err)
		goto out;
	vs->hdr.incompat = one->hdr.incompat;
	vs->hdr.ro_compat = one->hdr.ro_compat;
	vs->hdr.log_incompat = one->hdr.log_incompat;
	v5_use_features(vs);
	for (vd = 2; vd <= ADVFS5_MAX_VD && !err; vd++)
		if (vs->vol[vd])
			err = v5_follow_hdr(sb, vs->vol[vd]);
out:
	if (err)
		advfs_err(sb, "cannot turn on features on all volumes: %d\n",
		    err);
	return err;
}

/* Can there be a writable mount? Before the log is opened. */
static int v5_may_write(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	uint32_t vd;

	if (!ADVFS_V5_WRITE) {
		advfs_err(sb, "writing version 5 needs Linux 6.17 or later, mount it read-only\n");
		return -EROFS;
	}
	if (vs->norecovery)
		return -EROFS;
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++)
		if (vs->vol[vd] && bdev_read_only(vs->vol[vd]->bdev))
			return -EROFS;
	if (advfs5_hdr_access(&vs->hdr, true) != ADVFS5_READ_WRITE) {
		advfs_err(sb, "the filesystem has features that this module does not know, so it can only be mounted read-only: 0x%llx\n",
		    ADVFS_R64(vs->hdr.ro_compat) & ~ADVFS5_RO_COMPAT_KNOWN);
		return -EROFS;
	}
	return 0;
}

/* Make the filesystem ready to be changed. All other checks were done. */
static int v5_begin_write(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	advfs5_cell_t *c;
	uint32_t vd;
	int err;

	c = kmalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	err = v5_fixed_cell(sb, 1, ADVFS5_FIXED_WORK, c);
	if (!err) {
		vs->work_blks = v5_file_blks(sb, c);
		err = advfs_v5_map_init(&vs->work, c);
	}
	kfree(c);
	if (!err && vs->unknown) {
		advfs_err(sb, "the metadata has records that this module does not know, so the filesystem can only be mounted read-only\n");
		err = -EROFS;
	}
	if (err)
		return err;
	/* v5_statfs() can do that too */
	mutex_lock(&vs->lock);
	err = v5_count_all_free(sb);
	vs->free_known = !err;
	mutex_unlock(&vs->lock);
	if (err)
		return err;
	for (vd = 1; vd <= ADVFS5_MAX_VD && !err; vd++)
		if (vs->vol[vd])
			err = advfs_v5_check_places(sb, vs->vol[vd]);
	for (vd = 1; vd <= ADVFS5_MAX_VD && !err; vd++)
		if (vs->vol[vd])
			err = v5_write_copies(sb, vs->vol[vd]);
	if (err)
		return err;
	vs->ioend_wq = alloc_workqueue("advfs-end/%s", WQ_MEM_RECLAIM |
	    WQ_UNBOUND, 0, sb->s_id);
	err = vs->ioend_wq ? advfs_v5_txn_init(sb) : -ENOMEM;
	if (!err)
		err = advfs_v5_finish_volumes(sb);
	return err ? err : advfs_v5_finish_work(sb);
}

/* Not from the cache of the device */
static int v5_same_hdr(struct super_block *sb, struct v5_vol *vol)
{
	void *buf;
	/* Others can have written through the page cache of the device */
	int err = sync_blockdev(vol->bdev);

	if (err)
		return err;
	buf = kmalloc(HDR_BUF, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	err = bdev_rw_virt(vol->bdev, ADVFS5_HDR_POS >> SECTOR_SHIFT, buf,
	    HDR_BUF, REQ_OP_READ);
	if (!err && memcmp(buf, &vol->first, sizeof(vol->first))) {
		advfs_err(sb, "volume %u was changed since the mount, unmount it and mount it again\n",
		    vol->vd);
		err = -ESTALE;
	}
	/* The upgrade from version 4 clears it in its last step. No other volume of
	 * version 5 has anything there. */
	if (!err && get_unaligned_le32(buf + MSFS_MAGIC_OFFSET) == MSFS_MAGIC) {
		advfs_err(sb, "volume %u: the upgrade from version 4 is not finished, only a read-only mount is possible. Run fsck_advfs -p.\n",
		    vol->vd);
		err = -EUCLEAN;
	}
	kfree(buf);
	return err;
}

/* Nothing was written since this mount got read-only, so all headers must be what
 * they were. What fsck repairs changes them. */
static int v5_same_hdrs(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	uint32_t vd;
	int err = 0;

	for (vd = 1; vd <= ADVFS5_MAX_VD && !err; vd++)
		if (vs->vol[vd])
			err = v5_same_hdr(sb, vs->vol[vd]);
	return err;
}

/* The first time that a mount gets writable. Nothing was written before that. After an
 * error it can be tried again. */
static int v5_get_writable(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	int err = v5_may_write(sb);

	if (!err)
		err = v5_same_hdrs(sb);
	/* They say where the log is */
	if (!err)
		err = v5_check_copies(sb);
	if (!err)
		err = vs->log.read_only ? advfs_log5_make_writable(&vs->log) :
		    advfs_log5_go_on(&vs->log);
	if (err)
		return err;
	/* The VFS does it after that and keeps all others from writing until then,
	 * but the end of a deletion needs it */
	sb->s_flags &= ~SB_RDONLY;
	err = v5_begin_write(sb);
	if (!err)
		return 0;
	advfs_v5_finish_drop(sb);
	sb->s_flags |= SB_RDONLY;
	/* Nothing may be written later */
	if (vs->slots)
		advfs_v5_stop(sb);
	else
		advfs_log5_quiet(&vs->log);
	advfs_v5_txn_retire(vs);
	if (vs->ioend_wq)
		destroy_workqueue(vs->ioend_wq);
	vs->ioend_wq = NULL;
	advfs_v5_map_free(&vs->work);
	vs->stopped = false;
	return err;
}

/* The replay is only in memory until v5_get_writable() */
static int v5_open_log(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	int err;

	if (vs->norecovery) {
		advfs_warn(sb, "the journal is not replayed, files can be damaged or missing\n");
		return 0;
	}
	err = advfs_log5_open(&vs->sbi, &vs->log, vs->uuid, vs->vol[1]->bdev ?
	    &vs->sbi.vols[0] : NULL, ADVFS_R64(vs->hdr.log_blk) << vs->blk_bits,
	    ADVFS_R64(vs->hdr.log_blk_cnt) << vs->blk_bits,
	    ADVFS_R32(vs->hdr.align_size), vs->blk_size, true);
	vs->log_open = !err;
	vs->log.give = advfs_v5_give;
	if (err)
		advfs_err(sb, "cannot replay the journal: %d. If the filesystem has more volumes, give all of them with volumes=. Mount with norecovery to read it without its last changes.\n",
		    err);
	return err;
}

int advfs_v5_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct advfs_mount_opts *opts = fc->fs_private;
	advfs5_cell_t *c = NULL;
	struct inode *root;
	struct v5_sb *vs;
	struct v5_hdrs *r __free(kfree) = kmalloc(sizeof(*r), GFP_KERNEL);
	uint32_t vd;
	bool rw;
	int err;

	if (!r)
		return -ENOMEM;
	/* With blocks of ADVFS_BH_SIZE, as the caller has set it */
	err = v5_read_hdr(sb, sb->s_bdev, "the volume", r);
	if (err)
		return err == -ENOENT ? -EUCLEAN : err;

	vs = kvzalloc(sizeof(*vs), GFP_KERNEL);
	if (!vs)
		return -ENOMEM;
	err = init_srcu_struct(&vs->acc_srcu);
	if (!err) {
		err = init_srcu_struct(&vs->vol_srcu);
		if (err)
			cleanup_srcu_struct(&vs->acc_srcu);
	}
	if (err) {
		kvfree(vs);
		return err;
	}
	/* From here on advfs_v5_kill_sb() frees everything */
	sb->s_fs_info = &vs->sbi;
	sb->s_op = &v5_sops;
	vs->sbi.sb = sb;
	init_rwsem(&vs->sbi.bdev_sem);
	mutex_init(&vs->lock);
	init_rwsem(&vs->txn_sem);
	mutex_init(&vs->commit_lock);
	mutex_init(&vs->flush_lock);
	mutex_init(&vs->trim_lock);
	mutex_init(&vs->vols_lock);
	INIT_LIST_HEAD(&vs->old_vols);
	advfs_v5_finish_init(vs);
	spin_lock_init(&vs->acc_lock);
	INIT_LIST_HEAD(&vs->acc_list);
	INIT_LIST_HEAD(&vs->ahead);
	spin_lock_init(&vs->index_lock);
	INIT_LIST_HEAD(&vs->indexes);
	mutex_init(&vs->ahead_lock);
	init_rwsem(&vs->set_dir.sem);
	init_rwsem(&vs->work.sem);
	INIT_LIST_HEAD(&vs->sets);
	memcpy(vs->uuid, r->h.meta_uuid, sizeof(vs->uuid));
	vs->blk_bits = advfs5_hdr_blk_bits(&r->h);
	vs->blk_size = 1U << vs->blk_bits;
	vs->norecovery = opts->norecovery;
	vs->experimental = opts->experimental;
	vs->sbi.vols = kvcalloc(ADVFS5_MAX_VD, sizeof(*vs->sbi.vols),
	    GFP_KERNEL);
	if (!vs->sbi.vols || advfs_v5_index_init(sb))
		return -ENOMEM;

	if (!sb_set_blocksize(sb, vs->blk_size)) {
		if (vs->blk_size > PAGE_SIZE)
			advfs_err(sb, "the filesystem has blocks of %u bytes, and this kernel can only use up to %lu\n",
			    vs->blk_size, PAGE_SIZE);
		else
			advfs_err(sb, "the filesystem has blocks of %u bytes, and the device does not support that\n",
			    vs->blk_size);
		return -EINVAL;
	}
	sb->s_magic = MSFS_MAGIC;
	sb->s_xattr = advfs_v5_xattr_handlers;
	sb->s_export_op = &advfs_v5_export_ops;
	sb->s_qcop = &advfs_v5_quotactl_ops;
	sb->s_quota_types = QTYPE_MASK_USR | QTYPE_MASK_GRP |
	    QTYPE_MASK_PRJ;
	vs->sbi.quota = opts->quota;
	if (opts->discard > 0)
		advfs_warn(sb, "the option discard does nothing with version 5, fstrim does it\n");
	if (!sb_rdonly(sb) && !opts->experimental) {
		advfs_warn(sb, "writing version 5 is not finished, mounting read-only. The mount option experimental lets you try it.\n");
		sb->s_flags |= SB_RDONLY;
	}
	/* A file without security attributes keeps S_NOSEC until it gets one */
	sb->s_flags |= SB_POSIXACL | SB_NOSEC;
	/* iomap tells whose writes it submits */
	sb->s_iflags |= SB_I_CGROUPWB;
	sb->s_time_gran = 1;
	sb->s_max_links = U32_MAX - 1;
	sb->s_time_min = S64_MIN;
	sb->s_time_max = S64_MAX;
	sb->s_maxbytes = min_t(u64, MAX_LFS_FILESIZE,
	    (LLONG_MAX >> vs->blk_bits) << vs->blk_bits);

	err = advfs_v5_take_volume(sb, sb->s_bdev, NULL, "the volume",
	    &r->h, ADVFS5_VOL_IN_USE);
	if (!err)
		vs->vol[ADVFS_R16(r->h.vd_index)]->first = r->first;
	if (!err && opts->all_paths) {
		vs->volume_paths = kstrdup(opts->all_paths, GFP_KERNEL);
		err = vs->volume_paths ?
		    v5_add_volumes(sb, opts->all_paths) : -ENOMEM;
	}
	if (err)
		return err;
	/* It decides for all volumes, and has the log and their table */
	if (!vs->vol[1]) {
		advfs_err(sb, "volume 1 is missing, give all volumes, the others than the first with volumes=\n");
		return -EINVAL;
	}
	super_set_uuid(sb, vs->hdr.uuid, sizeof(vs->hdr.uuid));
	if (advfs5_hdr_access(&vs->hdr, !vs->norecovery) == ADVFS5_REFUSE) {
		advfs_err(sb, "the filesystem has features that this module does not know: 0x%llx, in the journal: 0x%llx\n",
		    ADVFS_R64(vs->hdr.incompat) & ~ADVFS5_INCOMPAT_KNOWN,
		    ADVFS_R64(vs->hdr.log_incompat) &
		    ~ADVFS5_LOG_INCOMPAT_KNOWN);
		return -EINVAL;
	}

	/* Nothing is written until it is known that these are the right volumes */
	rw = !sb_rdonly(sb);
	err = rw ? v5_may_write(sb) : 0;
	sb->s_flags |= SB_RDONLY;
	if (!err)
		err = v5_open_log(sb);
	if (err)
		return err;
	c = kmalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	err = advfs_v5_load_volume(sb, 1, c);
	if (!err)
		err = v5_check_volumes(sb, c);
	for (vd = 2; vd <= ADVFS5_MAX_VD && !err; vd++)
		if (vs->vol[vd])
			err = advfs_v5_load_volume(sb, vd, c);
	if (!err)
		err = v5_fixed_cell(sb, 1, ADVFS5_FIXED_FILESETS, c);
	if (!err) {
		const advfs5_file_t *f = advfs5_cellrec_find(c,
		    ADVFS5_CR_FILE);

		vs->set_blks = ADVFS_R64(f->size) >> vs->blk_bits;
		err = advfs_v5_map_init(&vs->set_dir, c);
	}
	kfree(c);
	if (!err && rw)
		err = v5_get_writable(sb);
	if (err)
		return err;

	root = v5_root(sb, opts->fileset);
	if (IS_ERR(root))
		return PTR_ERR(root);
	sb->s_root = d_make_root(root);
	if (!sb->s_root)
		return -ENOMEM;
	/* Nothing is left for advfs_v5_select() to compare */
	kfree(opts->all_paths);
	opts->all_paths = NULL;
	advfs_info(sb, "version 5, %u volumes, blocks of %u bytes, %s\n",
	    vs->vol_count, vs->blk_size, sb_rdonly(sb) ? "read-only" :
	    "writing is experimental");
	return 0;
}

int advfs_v5_reconfigure(struct fs_context *fc)
{
	const struct advfs_mount_opts *opts = fc->fs_private;
	struct super_block *sb = fc->root->d_sb;
	struct v5_sb *vs = V5_SB(sb);
	int err;

	/* Only the tools for quotas look at them */
	if (opts->quota_set)
		WRITE_ONCE(vs->sbi.quota, opts->quota);
	if (opts->experimental)
		vs->experimental = true;
	if (!(fc->sb_flags_mask & SB_RDONLY))
		return 0;
	if (fc->sb_flags & SB_RDONLY) {
		if (sb_rdonly(sb))
			return 0;
		advfs_v5_finish_pause(vs);
		advfs_v5_cut_all_ahead(sb, NULL, true);
		/* After an error of the journal nothing can be written */
		err = advfs_v5_shut_down(sb) ? 0 : sync_filesystem(sb);
		if (!err)
			err = advfs_v5_stop(sb);
		if (err)
			advfs_v5_finish_resume(vs);
		return err;
	}
	if (!sb_rdonly(sb))
		return 0;
	if (advfs_v5_shut_down(sb)) {
		errorf(fc, "the journal has failed, unmount it and mount it again");
		return -EROFS;
	}
	if (vs->slots) {
		err = v5_same_hdrs(sb);
		if (!err)
			err = advfs_v5_go_on(sb);
		if (!err)
			advfs_v5_finish_resume(vs);
		return err;
	}
	if (!vs->experimental) {
		errorf(fc, "writing version 5 is not finished, the mount option experimental lets you try it");
		return -EROFS;
	}
	return v5_get_writable(sb);
}

/* All that it has, but not the struct */
void advfs_v5_put_volume(struct super_block *sb, struct v5_vol *vol)
{
	advfs_v5_map_free(&vol->cells);
	advfs_v5_map_free(&vol->summary);
	advfs_v5_map_free(&vol->bitmap);
	advfs_v5_free_busy(vol);
	brelse(vol->fixed);
	vol->fixed = NULL;
	brelse(vol->fixed_copy);
	vol->fixed_copy = NULL;
	if (vol->file)
		advfs_close_volume(sb, vol->file);
	vol->file = NULL;
	kfree(vol->path);
	vol->path = NULL;
}

void advfs_v5_kill_sb(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	struct v5_vol *old, *next_old;
	struct v5_set *set, *next;
	uint32_t vd;

	advfs_v5_finish_drop(sb);
	/* Else v5_put_super() does it, after the last inode */
	if (!sb->s_root)
		v5_put_buffers(vs);
	advfs_v5_index_exit(sb);
	kill_block_super(sb);
	list_for_each_entry_safe(set, next, &vs->sets, list)
		v5_free_set(set);
	advfs_v5_map_free(&vs->set_dir);
	advfs_v5_map_free(&vs->work);
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		if (!vs->vol[vd])
			continue;
		advfs_v5_put_volume(sb, vs->vol[vd]);
		kfree(vs->vol[vd]);
	}
	list_for_each_entry_safe(old, next_old, &vs->old_vols, old)
		kfree(old);
	kfree(vs->volume_paths);
	kvfree(vs->sbi.vols);
	/* Nobody waits any more for what a flush has started */
	synchronize_srcu(&vs->acc_srcu);
	cleanup_srcu_struct(&vs->acc_srcu);
	cleanup_srcu_struct(&vs->vol_srcu);
	kvfree(vs);
}
