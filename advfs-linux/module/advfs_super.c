// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_super.c -- superblock operations, module registration.
 *
 * Phase 1: read-only mount via fs_context API.
 * Reads the domain root anchor from the fake superblock,
 * validates via advfs_domain_root_validate(), and sets up the root inode.
 *
 * The advfs_domain_root_t at byte 0 of the fake superblock page is
 * the NEW format written by mkfs_advfs.  Real Tru64 images have the
 * domain root information in RBMT BSR_DMN_ATTR records and only the
 * MSFS_MAGIC sentinel at byte 1372.  advfs_domain_root_validate()
 * returns ADVFS_E_LEGACY_IMAGE for that case (not yet supported).
 */

#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/statfs.h>
#include <linux/seq_file.h>
#include <linux/unaligned.h>

#include "advfs_internal.h"

/* ------------------------------------------------------------------ */
/* Mount option parsing                                               */
/* ------------------------------------------------------------------ */

enum {
	Opt_volumes,
	Opt_norecovery,
	Opt_discard,
	Opt_usrquota,
	Opt_grpquota,
	Opt_prjquota,
	Opt_noquota,
	Opt_fileset,
	Opt_format,
	Opt_experimental,
};

enum { FORMAT_ANY = 0, FORMAT_LINUX, FORMAT_TRU64, FORMAT_V5 };

static const struct constant_table advfs_param_format[] = {
	{ "linux",	FORMAT_LINUX },
	{ "tru64",	FORMAT_TRU64 },
	{}
};

static const struct fs_parameter_spec advfs_fs_parameters[] = {
	fsparam_string("volumes", Opt_volumes),
	fsparam_flag("norecovery", Opt_norecovery),
	fsparam_flag_no("discard", Opt_discard),
	fsparam_flag("quota", Opt_usrquota),
	fsparam_flag("usrquota", Opt_usrquota),
	fsparam_flag("grpquota", Opt_grpquota),
	fsparam_flag("prjquota", Opt_prjquota),
	fsparam_flag("noquota", Opt_noquota),
	fsparam_string("fileset", Opt_fileset),
	fsparam_enum("format", Opt_format, advfs_param_format),
	fsparam_flag("experimental", Opt_experimental),
	{}
};

/* ------------------------------------------------------------------ */
/* super_operations                                                   */
/* ------------------------------------------------------------------ */

static void advfs_put_super(struct super_block *sb)
{
	advfs_debug(sb, "put_super\n");
	/* sbi freed in kill_sb — single ownership point */
}

static int advfs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct super_block *sb = dentry->d_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);

	buf->f_type = MSFS_MAGIC;
	/* What files are allocated in, see advfs_getattr() */
	buf->f_bsize = 1U << sbi->blk_bits;
	buf->f_namelen = ADVFS_DIR_MAX_NAME;
	/* fanotify needs one that is not 0 */
	buf->f_fsid = uuid_to_fsid(sb->s_uuid.b);
	if (!buf->f_fsid.val[0] && !buf->f_fsid.val[1])
		buf->f_fsid = u64_to_fsid(huge_encode_dev(
		    sb->s_bdev->bd_dev));

	/* Sum across all mounted volumes */
	{
		uint32_t i;
		uint64_t total_blks = 0, free_blks = 0, reserved = 0;
		bool have_sbm = false;

		for (i = 0; i < sbi->max_vd_index; i++) {
			struct advfs_volume *vol = &sbi->vols[i];

			if (vol->state != ADVFS_VDS_ACTIVE)
				continue;
			if (vol->total_clusters == 0)
				continue;
			have_sbm = true;
			reserved += advfs_vol_reserve(vol);
			total_blks += vol->total_clusters * vol->stg_cluster >>
			    (sbi->blk_bits - SECTOR_SHIFT);
			{
				int64_t free_c =
				    atomic64_read(&vol->free_clusters) +
				    atomic64_read(&vol->freeing);

				/* Clamp to >=0: transient negative from
				 * concurrent atomic_sub is possible. */
				if (free_c > 0)
					free_blks += (uint64_t)free_c *
					    vol->stg_cluster >>
					    (sbi->blk_bits - SECTOR_SHIFT);
			}
		}
		if (have_sbm) {
			buf->f_blocks = total_blks;
			buf->f_bfree = free_blks;
			buf->f_bavail = free_blks - min(free_blks, reserved);
		} else {
			buf->f_blocks = bdev_nr_sectors(sb->s_bdev) >>
			    (sbi->blk_bits - SECTOR_SHIFT);
			buf->f_bfree = buf->f_blocks;
			buf->f_bavail = buf->f_bfree;
		}
	}
	if (sb_rdonly(sb))
		buf->f_bavail = 0;

	/* Files take blocks as they are created, like those of XFS */
	{
		uint64_t files, ffree;
		int err;

		err = advfs_meta_statfs(sbi, min_t(uint64_t, buf->f_bavail,
		    max(atomic64_read(&advfs_vol1(sbi)->free_clusters), 0)),
		    &files, &ffree);
		if (err)
			return err;
		buf->f_files = files;
		buf->f_ffree = ffree;
	}

	return 0;
}

static int advfs_show_options(struct seq_file *m, struct dentry *root)
{
	struct advfs_sb_info *sbi = ADVFS_SB(root->d_sb);
	uint32_t i;
	bool first = true;

	if (sbi->norecovery)
		seq_puts(m, ",norecovery");
	if (sbi->discard)
		seq_puts(m, ",discard");
	if (sbi->quota & QTYPE_MASK_USR)
		seq_puts(m, ",usrquota");
	if (sbi->quota & QTYPE_MASK_GRP)
		seq_puts(m, ",grpquota");

	/* Show volumes= mount option if additional volumes are mounted */
	down_read(&sbi->bdev_sem);
	for (i = 1; i < sbi->max_vd_index; i++) {
		if (sbi->vols[i].state != ADVFS_VDS_ACTIVE)
			continue;
		if (first) {
			seq_puts(m, ",volumes=");
			first = false;
		} else {
			seq_putc(m, ':');
		}
		/* %pg prints the bdev name (e.g. "sdb1"), not the original
		 * user-supplied path. Intentional: survives device renumbering
		 * and is the standard kernel convention (cf. ext4, btrfs). */
		seq_printf(m, "%pg", sbi->vols[i].bdev);
	}
	up_read(&sbi->bdev_sem);
	return 0;
}

static int advfs_sync_fs(struct super_block *sb, int wait)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	int err, ret;

	if (advfs_is_shutdown(sb))
		return -EIO;

	if (!wait)
		return 0;

	/* Quota files are written like others, so this comes first */
	err = dquot_writeback_dquots(sb, -1);
	/* This also flushes the device caches */
	sync_inodes_sb(sb);
	ret = advfs_log_sync(sbi);
	return ret ? ret : err;
}

/*
 * Everything has been written and nobody can start a change. What is left is
 * to get the metadata of the last commits out of the buffer cache, so that a
 * copy of the device can be used without its log.
 */
static int advfs_freeze_fs(struct super_block *sb)
{
	return advfs_log_sync(ADVFS_SB(sb));
}

/* Only there because the ioctl asks for freeze_fs and the thaw goes along */
static int advfs_unfreeze_fs(struct super_block *sb)
{
	return 0;
}

/*
 * Stop all changes at once, as if the power had failed: no transaction
 * commits any more, and dirty pages are not written. The next mount replays
 * the log. Also called when a device goes away.
 */
void advfs_shutdown(struct super_block *sb)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);

	/* A commit that has started may finish */
	WRITE_ONCE(sbi->journal.failed, true);
	if (!xchg(&sbi->shutdown, 1)) {
		pr_notice("shut down, unmount it\n", sb->s_id);
		advfs_report_error(sb, -ESHUTDOWN);
	}
}

static const struct super_operations advfs_sops = {
	.alloc_inode  = advfs_alloc_inode,
	.free_inode   = advfs_free_inode,
	.write_inode  = advfs_write_inode,
	.evict_inode  = advfs_evict_inode,
	.put_super    = advfs_put_super,
	.statfs       = advfs_statfs,
	.show_options = advfs_show_options,
	.sync_fs      = advfs_sync_fs,
	.freeze_fs    = advfs_freeze_fs,
	.unfreeze_fs  = advfs_unfreeze_fs,
	.shutdown     = advfs_shutdown,
#ifdef CONFIG_QUOTA
	.quota_read   = advfs_quota_read,
	.quota_write  = advfs_quota_write,
	.get_dquots   = advfs_get_dquots,
#endif
};

/*
 * Open the device of a volume other than the first. The super block is the
 * holder, as for the first one, so that it is shut down or frozen with any of
 * its devices. That also means that this does not notice a device that is
 * open already.
 */
struct file *advfs_open_volume(struct super_block *sb, const char *path,
    blk_mode_t mode)
{
	struct file *file;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
	file = fs_bdev_file_open_by_path(path, mode, sb, sb);
#else
	file = bdev_file_open_by_path(path, mode, sb, &fs_holder_ops);
#endif
	/* As for the first volume: nobody would hear of the thaw */
	if (!IS_ERR(file) &&
	    atomic_read(&file_bdev(file)->bd_fsfreeze_count) > 0) {
		advfs_close_volume(sb, file);
		return ERR_PTR(-EBUSY);
	}
	return file;
}

void advfs_close_volume(struct super_block *sb, struct file *bdev_file)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
	fs_bdev_file_release(bdev_file, sb);
#else
	bdev_fput(bdev_file);
#endif
}

/* Direct I/O has to suit all volumes, as a file can be on any of them */
void advfs_note_dio_align(struct advfs_sb_info *sbi, struct block_device *bdev)
{
	WRITE_ONCE(sbi->dio_mem_align, max(sbi->dio_mem_align,
	    bdev_dma_alignment(bdev) + 1));
	WRITE_ONCE(sbi->dio_offset_align, max(sbi->dio_offset_align,
	    bdev_logical_block_size(bdev)));
#ifdef ADVFS_ATOMIC_WRITES
	WRITE_ONCE(sbi->atomic_min, max(sbi->atomic_min,
	    bdev_atomic_write_unit_min_bytes(bdev)));
	WRITE_ONCE(sbi->atomic_max, min(sbi->atomic_max,
	    bdev_can_atomic_write(bdev) ?
	    bdev_atomic_write_unit_max_bytes(bdev) : 0));
#endif
}

/* ------------------------------------------------------------------ */
/* Multi-volume discovery                                             */
/* ------------------------------------------------------------------ */

/*
 * advfs_discover_volumes -- open and validate additional domain volumes.
 *
 * @sb:      VFS superblock (for blocksize, rdonly flag)
 * @sbi:     domain state (vols[] populated on success)
 * @paths:   colon-separated device paths (e.g. "/dev/sdb1:/dev/sdc1")
 * @dr:      domain root from control volume (for UUID match)
 *
 * For each additional volume:
 *   1. Open the block device
 *   2. Read and validate its fake superblock (domain_uuid must match)
 *   3. Read RBMT → populate per-volume SBM/BMT/stgCluster
 *   4. Init I/O backend
 *   5. Init SBM allocator
 */
static int
advfs_discover_volumes(struct super_block *sb, struct advfs_sb_info *sbi,
    const char *paths, const advfs_domain_root_t *ctrl_dr)
{
	char *buf, *p, *path;
	int err = 0;

	buf = kstrdup(paths, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	p = buf;
	while ((path = strsep(&p, ":")) != NULL) {
		struct advfs_volume *vol;
		struct file *bdev_file;
		struct block_device *bdev;
		struct buffer_head *bh;
		const advfs_domain_root_t *vdr;
		const advfs_vol_member_t *member;
		advfs_bmt_page_t *rbmt;
		const advfs_mcell_rec_t *xhdr;
		const advfs_extent_rec_t *xxr;
		blk_mode_t mode;
		uint32_t on_disk_vd_index = 0;
		uint32_t on_disk_stg_cluster = 16;
		uint32_t on_disk_blk_cnt = 0;

		if (*path == '\0')
			continue;

		mode = bdev_read_only(sb->s_bdev) ? BLK_OPEN_READ :
		    (BLK_OPEN_READ | BLK_OPEN_WRITE |
		     BLK_OPEN_RESTRICT_WRITES);
		bdev_file = advfs_open_volume(sb, path, mode);
		if (IS_ERR(bdev_file)) {
			advfs_err(sb, "cannot open volume %s: %ld\n",
			    path, PTR_ERR(bdev_file));
			err = PTR_ERR(bdev_file);
			break;
		}
		bdev = file_bdev(bdev_file);

		/* Reject duplicate bdev — control vol or already-opened vol.
		 * Catches: same path twice, different paths to same device,
		 * and corrupt images with distinct vdIndex on same device. */
		if (bdev == sb->s_bdev) {
			advfs_err(sb,
			    "volume %s is the control volume\n", path);
			advfs_close_volume(sb, bdev_file);
			err = -EINVAL;
			break;
		}
		{
			uint32_t vi;
			bool dup = false;

			for (vi = 0; vi < sbi->max_vd_index; vi++) {
				if (sbi->vols[vi].state == ADVFS_VDS_ACTIVE &&
				    sbi->vols[vi].bdev == bdev) {
					dup = true;
					break;
				}
			}
			if (dup) {
				advfs_err(sb,
				    "volume %s duplicates an already-opened "
				    "device\n", path);
				advfs_close_volume(sb, bdev_file);
				err = -EBUSY;
				break;
			}
		}

		/* Match control volume blocksize on secondary volumes */
		set_blocksize(bdev_file, ADVFS_BH_SIZE);

		/* Read fake superblock from this volume */
		bh = __bread(bdev,
		    advfs_blk_to_lin(MSFS_FAKE_SB_BLK),
		    ADVFS_BH_SIZE);
		if (!bh) {
			advfs_err(sb, "cannot read superblock from %s\n",
			    path);
			advfs_close_volume(sb, bdev_file);
			err = -EIO;
			break;
		}

		vdr = (const advfs_domain_root_t *)bh->b_data;
		if (advfs_domain_root_validate(vdr) != ADVFS_E_OK) {
			advfs_err(sb, "invalid domain root on %s\n", path);
			brelse(bh);
			advfs_close_volume(sb, bdev_file);
			err = -EUCLEAN;
			break;
		}

		/* Validate domain UUID matches control volume */
		if (memcmp(&vdr->domain_uuid, &ctrl_dr->domain_uuid,
		    sizeof(ctrl_dr->domain_uuid)) != 0) {
			advfs_err(sb,
			    "domain UUID mismatch on %s\n", path);
			brelse(bh);
			advfs_close_volume(sb, bdev_file);
			err = -EUCLEAN;
			break;
		}
		brelse(bh);

		/* Read RBMT to discover on-disk vdIndex, SBM, BMT,
		 * stgCluster.  Must read RBMT *before* selecting the
		 * vol slot because vdIndex determines array position. */
		rbmt = kmalloc(sizeof(*rbmt), GFP_KERNEL);
		if (!rbmt) {
			advfs_close_volume(sb, bdev_file);
			err = -ENOMEM;
			break;
		}

		/* Temporary I/O context for RBMT read (vol not set up yet) */
		{
			advfs_io_ops_t tmp_io;
			struct advfs_kern_ctx tmp_kc;

			advfs_io_kern_init(&tmp_io, &tmp_kc, sb, bdev);
			err = advfs_bmt_read_page(&tmp_io,
			    MSFS_RESERVED_BLKS, rbmt);
		}
		if (err != ADVFS_E_OK) {
			advfs_err(sb, "RBMT read failed on %s\n", path);
			kfree(rbmt);
			advfs_close_volume(sb, bdev_file);
			err = -EIO;
			break;
		}

		/* Cell 6: BSR_VD_ATTR → vdIndex + stgCluster (single parse) */
		{
			const advfs_mcell_rec_t *vhdr;

			vhdr = advfs_mcell_find_rec(&rbmt->bsMCA[6],
			    ADVFS_BSR_VD_ATTR);
			if (vhdr && vhdr->bCnt >=
			    sizeof(advfs_mcell_rec_t) +
			    sizeof(advfs_vol_attr_t)) {
				const advfs_vol_attr_t *va =
				    (const advfs_vol_attr_t *)(vhdr + 1);
				on_disk_vd_index =
				    ADVFS_R16(va->vdIndex);
				on_disk_blk_cnt = ADVFS_R32(va->vdBlkCnt);
				on_disk_stg_cluster =
				    ADVFS_R32(va->stgCluster);
				if (on_disk_stg_cluster == 0 ||
				    on_disk_stg_cluster > 1024)
					on_disk_stg_cluster = 16;
			}
		}
		if (on_disk_vd_index == 0 ||
		    on_disk_vd_index > ADVFS_MAX_VDI) {
			advfs_err(sb,
			    "invalid vdIndex %u on %s\n",
			    on_disk_vd_index, path);
			kfree(rbmt);
			advfs_close_volume(sb, bdev_file);
			err = -EUCLEAN;
			break;
		}

		/* A volume that was taken out of the domain keeps its number */
		member = (const advfs_vol_member_t *)((const char *)ctrl_dr +
		    ADVFS_VOL_MEMBER_TBL_OFF);
		if (on_disk_vd_index > sbi->vols_alloc ||
		    ADVFS_R32(member[on_disk_vd_index - 1].vdIndex) !=
		    on_disk_vd_index) {
			advfs_err(sb, "%s is not a volume of this domain\n",
			    path);
			kfree(rbmt);
			advfs_close_volume(sb, bdev_file);
			err = -EINVAL;
			break;
		}

		/* Use on-disk vdIndex as array slot (1-based → 0-based) */
		vol = &sbi->vols[on_disk_vd_index - 1];
		if (vol->state != ADVFS_VDS_UNUSED) {
			advfs_err(sb,
			    "duplicate vdIndex %u on %s\n",
			    on_disk_vd_index, path);
			kfree(rbmt);
			advfs_close_volume(sb, bdev_file);
			err = -EUCLEAN;
			break;
		}

		vol->vd_index = on_disk_vd_index;
		vol->state = ADVFS_VDS_ACTIVE;
		vol->bdev_file = bdev_file;
		vol->bdev = bdev;
		advfs_note_dio_align(sbi, bdev);
		advfs_io_kern_init(&vol->io, &vol->kern_ctx, sb, bdev);
		vol->rbmt_blk = MSFS_RESERVED_BLKS;

		/* Track highest vdIndex for loop bounds */
		if (on_disk_vd_index > sbi->max_vd_index)
			sbi->max_vd_index = on_disk_vd_index;

		/* Cell 1: SBM extent */
		xhdr = advfs_mcell_find_rec(&rbmt->bsMCA[1],
		    ADVFS_BSR_XTNTS);
		if (xhdr && xhdr->bCnt >= sizeof(advfs_mcell_rec_t) +
		    sizeof(advfs_extent_rec_t)) {
			xxr = (const advfs_extent_rec_t *)(xhdr + 1);
			if (ADVFS_R16(xxr->firstXtnt.xCnt) >= 2) {
				vol->sbm_blk = ADVFS_R32(
				    xxr->firstXtnt.bsXA[0].vdBlk);
				vol->sbm_pg_count = ADVFS_R32(
				    xxr->firstXtnt.bsXA[1].bfPage);
			}
		}

		/* stgCluster already extracted from BSR_VD_ATTR above */
		vol->stg_cluster = on_disk_stg_cluster;
		vol->vd_blk_cnt = on_disk_blk_cnt;
		err = advfs_meta_load_bmt(vol, rbmt);
		kfree(rbmt);
		if (err) {
			advfs_err(sb, "no usable BMT extent map on %s: %d\n",
			    path, err);
			break;
		}

		/* Init SBM for this volume */
		if (vol->sbm_blk && vol->sbm_pg_count) {
			err = advfs_sbm_init(vol);
			if (err) {
				advfs_err(sb,
				    "SBM init failed on %s: %d\n",
				    path, err);
				break;
			}
		}

		advfs_info(sb, "volume %u (%s): BMT pages=%u SBM=%llu "
		    "clusters=%lld/%llu\n",
		    on_disk_vd_index, path, vol->bmt.pages, vol->sbm_blk,
		    (long long)atomic64_read(&vol->free_clusters),
		    vol->total_clusters);
	}

	kfree(buf);

	if (!err) {
		uint32_t i, n = 0;

		for (i = 0; i < sbi->max_vd_index; i++)
			n += sbi->vols[i].state == ADVFS_VDS_ACTIVE;
		if (n != sbi->vd_count) {
			advfs_err(sb, "the domain has %u volumes, %u are given\n",
			    sbi->vd_count, n);
			err = -EINVAL;
		}
	}

	/* After an error the caller closes the volumes opened so far */
	return err;
}

/*
 * After the replay of the log: that can add a volume to the domain root or
 * take one out, but the volumes were opened before.
 */
static int advfs_check_members(struct advfs_sb_info *sbi)
{
	struct advfs_volume *vol = advfs_vol1(sbi);
	const advfs_vol_member_t *member;
	void *page;
	uint32_t i;
	int err = 0;

	page = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!page)
		return -ENOMEM;
	if (vol->io.read(vol->io.ctx, (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ,
	    page, ADVFS_PGSZ) != ADVFS_E_OK)
		err = -EIO;
	member = page + ADVFS_VOL_MEMBER_TBL_OFF;
	for (i = 1; i < sbi->vols_alloc && !err; i++) {
		bool open = sbi->vols[i].state == ADVFS_VDS_ACTIVE;

		if (open == (ADVFS_R32(member[i].vdIndex) == i + 1))
			continue;
		advfs_err(sbi->sb, "recovery has %s volume %u, mount again with the volumes= that are in the domain now\n",
		    open ? "removed" : "added", i + 1);
		err = -EAGAIN;
	}
	kfree(page);
	return err;
}

/* ------------------------------------------------------------------ */
/* fill_super                                                         */
/* ------------------------------------------------------------------ */

/*
 * A volume written by Tru64 has its fake superblock at block 16 of 512 bytes,
 * one of ours at block 16 of 8 KB. Neither mkfs has always cleared the other
 * one, so with both it can be either, and a mount as one of ours could write
 * to a volume of Tru64. Then the user has to say what it is.
 * Returns FORMAT_TRU64, FORMAT_V5, or FORMAT_LINUX for anything else.
 */
static int advfs_find_format(struct super_block *sb, struct fs_context *fc)
{
	static const loff_t at[] = {
		(loff_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ,
		(loff_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ + MSFS_MAGIC_OFFSET,
		MSFS_FAKE_SB_BLK * ADVFS_BS_BLKSIZE + MSFS_MAGIC_OFFSET,
	};
	const struct advfs_mount_opts *opts = fc->fs_private;
	bool found[ARRAY_SIZE(at)], v5 = false;
	int i;

	if (!sb_set_blocksize(sb, ADVFS_BH_SIZE))
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(at); i++) {
		struct buffer_head *bh;
		u32 magic;

		bh = sb_bread(sb, at[i] >> sb->s_blocksize_bits);
		if (!bh)
			return -EIO;
		magic = get_unaligned_le32(bh->b_data +
		    (at[i] & (sb->s_blocksize - 1)));
		if (i == 0)
			v5 = magic == ADVFS_MAGIC_V5;
		found[i] = magic == MSFS_MAGIC || (i == 0 && v5);
		brelse(bh);
	}
	if (!found[2] || (opts->format == FORMAT_LINUX &&
	    (found[0] || found[1]))) {
		if (opts->format == FORMAT_TRU64)
			return invalf(fc, "this is no domain of Tru64");
		if (v5)
			return FORMAT_V5;
		if (opts->fileset)
			return invalf(fc, "fileset= is only for domains of Tru64 and for version 5");
		return FORMAT_LINUX;
	}
	if (!found[0] && !found[1]) {
		if (opts->format == FORMAT_LINUX)
			return invalf(fc, "this is a domain of Tru64");
		return FORMAT_TRU64;
	}
	if ((opts->fileset && !v5) || opts->format == FORMAT_TRU64)
		return FORMAT_TRU64;
	advfs_err(sb, "this has the signature of Tru64 and also that of a volume made on Linux\n");
	advfs_err(sb, "mount it with format=tru64, which never writes, or with format=linux if mkfs_advfs made the filesystem last\n");
	return invalf(fc, "signatures of Tru64 and of Linux, use format=tru64 or format=linux");
}

static int advfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct advfs_mount_opts *mount_opts = fc->fs_private;
	struct advfs_sb_info *sbi;
	struct buffer_head *bh = NULL;
	const advfs_domain_root_t *dr;
	struct inode *root_inode;
	uint32_t i;
	int err, vrc;

	mount_opts->filled = true;
	err = advfs_find_format(sb, fc);
	if (err < 0)
		return err;
	if (err == FORMAT_TRU64)
		return advfs_tru64_fill_super(sb, fc);
	if (err == FORMAT_V5)
		return advfs_v5_fill_super(sb, fc);
	if (mount_opts->quota & QTYPE_MASK_PRJ)
		return invalf(fc, "only version 5 has quotas for projects");

	/* Phase 2: allow RW mount. RO still supported via mount -o ro. */

	/* Warn at mount time for untested page size configurations.
	 * We don't BUILD_BUG_ON because that prevents building on ARM64. */
	if (PAGE_SIZE > ADVFS_PGSZ)
		printk(KERN_WARNING "advfs: PAGE_SIZE %lu > ADVFS_PGSZ %u — untested configuration\n",
		    PAGE_SIZE, (unsigned int)ADVFS_PGSZ);

	/* Allocate per-superblock info */
	sbi = kvzalloc(sizeof(*sbi), GFP_KERNEL);
	if (!sbi)
		return -ENOMEM;
	sb->s_fs_info = sbi;

	sbi->sb = sb;
	mutex_init(&sbi->scratch_lock);
	mutex_init(&sbi->tagdir_lock);
	mutex_init(&sbi->grow_lock);
	advfs_log_setup(sbi);
	mutex_init(&sbi->domain_lock);
	mutex_init(&sbi->volume_ops_mutex);
	init_rwsem(&sbi->bdev_sem);
	atomic64_set(&sbi->stat_kern_reads, 0);
	atomic64_set(&sbi->stat_io_errors, 0);

	/* Pre-allocate scratch buffer for lib/ BMT calls */
	sbi->scratch_buf = kmalloc(sizeof(*sbi->scratch_buf), GFP_KERNEL);
	if (!sbi->scratch_buf) {
		err = -ENOMEM;
		goto err_free_sbi;
	}

	/*
	 * Set block size.  sb_set_blocksize rejects sizes > PAGE_SIZE,
	 * so on x86_64 (PAGE_SIZE=4096) we use 4096, not ADVFS_PGSZ.
	 * On systems with PAGE_SIZE >= 8192 we use ADVFS_PGSZ directly.
	 */
	if (!sb_set_blocksize(sb, ADVFS_BH_SIZE)) {
		advfs_err(sb, "unable to set blocksize\n");
		err = -EINVAL;
		goto err_free_scratch;
	}

	/* Init kernel I/O backend — vol1 bdev set after domain root read */

	/* Set basic superblock fields */
	sb->s_op = &advfs_sops;
	sb->s_magic = MSFS_MAGIC;
	sb->s_export_op = &advfs_export_ops;
	sb->s_xattr = advfs_xattr_handlers;
	advfs_quota_init(sb);
	/* A file without security attributes keeps S_NOSEC until it gets one */
	sb->s_flags |= SB_POSIXACL | SB_NOSEC;
	/* iomap tells whose writes it submits */
	sb->s_iflags |= SB_I_CGROUPWB;
	sb->s_time_gran = 1000;	/* microseconds (Tru64 struct timeval) */

	/*
	 * Read fake superblock page (block MSFS_FAKE_SB_BLK).
	 * With 4K blocks, AdvFS block 16 is at Linux block 16*2 = 32.
	 * With 8K blocks, AdvFS block 16 is at Linux block 16.
	 */
	bh = sb_bread(sb, advfs_blk_to_lin(MSFS_FAKE_SB_BLK));
	if (!bh) {
		advfs_err(sb, "unable to read fake superblock (block %u)\n",
		    MSFS_FAKE_SB_BLK);
		err = -EIO;
		goto err_free_scratch;
	}

	/* Validate domain root using the shared validator.
	 * This checks magic, ODS version, rbmt_blk, and CRC32C. */
	dr = (const advfs_domain_root_t *)bh->b_data;
	vrc = advfs_domain_root_validate(dr);
	if (vrc != ADVFS_E_OK && ADVFS_R32(dr->magic) != MSFS_MAGIC &&
	    get_unaligned_le32(bh->b_data + MSFS_MAGIC_OFFSET) != MSFS_MAGIC) {
		if (!(fc->sb_flags & SB_SILENT))
			advfs_err(sb, "no AdvFS volume found\n");
		err = -EINVAL;
		goto err_brelse;
	}
	if (vrc != ADVFS_E_OK) {
		advfs_corrupt(sb, "domain root validation failed (rc=%d, magic=0x%08x)\n",
		    vrc, ADVFS_R32(dr->magic));
		err = advfs_err_to_errno(vrc);
		goto err_brelse;
	}

	/* All versions so far have blocks of the size of their metadata pages */
	sbi->blk_bits = ADVFS_PGSHIFT;
	sbi->bh_bits = min_t(unsigned int, PAGE_SHIFT, sbi->blk_bits);

	/* For FIGETBSZ and FIBMAP. No sb_bread() from here on: the buffers have
	 * the size of bh_bits. */
	sb->s_blocksize = 1UL << sbi->blk_bits;
	sb->s_blocksize_bits = sbi->blk_bits;
	/* Page numbers are 32 bits wide on disk, and an extent map also holds
	 * the number of the page behind the last one */
	sb->s_maxbytes = min_t(loff_t, MAX_LFS_FILESIZE,
	    advfs_to_bytes(sbi, ADVFS_FOB_DISK_MAX));

	sbi->ods_version = ADVFS_R32(dr->ods_version);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0)
	super_set_uuid(sb, dr->domain_uuid.bytes, sizeof(dr->domain_uuid));
#else
	memcpy(&sb->s_uuid, &dr->domain_uuid, sizeof(sb->s_uuid));
#endif
	sbi->vd_count = ADVFS_R32(dr->vd_count);
	if (sbi->vd_count == 0)
		sbi->vd_count = 1;	/* corrupt image guard (review) */
	/* max_vd_index is the highest vdIndex seen, used as loop bound;
	 * NOT the same as vd_count (sparse domains have gaps). Initial
	 * value from vd_count; updated by discover_volumes per on-disk vdIndex. */
	sbi->max_vd_index = sbi->vd_count;
	sbi->log_vd = 1;	/* Phase 4.1: log always on vol1. Phase 4.2 reads from BSR_DMN_ATTR */
	sbi->tagdir_vd = 1;	/* Phase 4.1: tag dir always on vol1 */

	/* Pointers to a volume stay valid when others are added */
	sbi->vols_alloc = ADVFS_MAX_SAFE_VDI;
	if (sbi->vd_count > sbi->vols_alloc) {
		advfs_corrupt(sb, "domain root has %u volumes\n",
		    sbi->vd_count);
		err = -EUCLEAN;
		goto err_brelse;
	}
	sbi->vols = kvcalloc(sbi->vols_alloc, sizeof(*sbi->vols), GFP_KERNEL);
	if (!sbi->vols) {
		err = -ENOMEM;
		goto err_brelse;
	}

	for (i = 0; i < sbi->vols_alloc; i++) {
		mutex_init(&sbi->vols[i].sbm_lock);
		mutex_init(&sbi->vols[i].bmt_alloc_lock);
		init_waitqueue_head(&sbi->vols[i].trim_wait);
	}

	/* Initialize volume 1 (control volume) */
	{
		struct advfs_volume *v1 = &sbi->vols[0];

		v1->vd_index = 1;
		v1->state = ADVFS_VDS_ACTIVE;
		v1->bdev_file = NULL;	/* VFS owns control vol bdev */
		v1->bdev = sb->s_bdev;
		sbi->atomic_min = 1U << sbi->bh_bits;
		sbi->atomic_max = 1U << sbi->blk_bits;
		advfs_note_dio_align(sbi, sb->s_bdev);
		advfs_io_kern_init(&v1->io, &v1->kern_ctx, sb, sb->s_bdev);
		v1->rbmt_blk = MSFS_RESERVED_BLKS;
	}

	/* Discover additional volumes from mount option */
	if (sbi->vd_count > 1) {
		struct advfs_mount_opts *opts = fc->fs_private;

		if (!opts || !opts->volume_paths) {
			advfs_err(sb,
			    "multi-volume domain (%u vols) requires "
			    "volumes= mount option\n", sbi->vd_count);
			err = -EINVAL;
			goto err_brelse;
		}

		err = advfs_discover_volumes(sb, sbi,
		    opts->volume_paths, dr);
		if (err)
			goto err_brelse;

		/* Phase 4.2: multi-volume RW is now supported.
		 * Per-volume SBM init + recovery routing are in place. */
	}

	/* Validate device size against volume membership table.
	 * vdBlkCnt is in ADVFS page units per mkfs convention.
	 * (ods.h comment says "512-byte blocks" but mkfs writes page counts;
	 *  verified: 64MB image → vdBlkCnt=8192, 8192*8192=64MB.) */
	{
		const advfs_vol_member_t *vm;
		uint64_t dev_bytes = bdev_nr_bytes(sb->s_bdev);
		uint64_t vol_bytes;

		vm = (const advfs_vol_member_t *)
		    (bh->b_data + ADVFS_VOL_MEMBER_TBL_OFF);
		vol_bytes = (uint64_t)ADVFS_R32(vm->vdBlkCnt) * ADVFS_PGSZ;
		if (dev_bytes < vol_bytes) {
			advfs_err(sb,
			    "device truncated (%llu bytes, volume expects %llu)\n",
			    (unsigned long long)dev_bytes,
			    (unsigned long long)vol_bytes);
			err = -EUCLEAN;
			goto err_brelse;
		}
		advfs_vol1(sbi)->vd_blk_cnt = ADVFS_R32(vm->vdBlkCnt);
	}

	brelse(bh);
	bh = NULL;

	/*
	 * Discover BMT and tag directory by reading RBMT page 0.
	 * RBMT is at block MSFS_RESERVED_BLKS (32) in ADVFS page units.
	 * Cell 2: BSR_XTNTS for the fileset tag directory bitfile.
	 * Cell 4: BSR_XTNTS for the BMT bitfile.
	 * vdBlk values are in ADVFS page units (not 512-byte blocks).
	 */
	mutex_lock(&sbi->scratch_lock);
	err = advfs_bmt_read_page(&advfs_vol1(sbi)->io, MSFS_RESERVED_BLKS,
	    sbi->scratch_buf);
	if (err != ADVFS_E_OK) {
		mutex_unlock(&sbi->scratch_lock);
		advfs_err(sb, "RBMT read failed: %d\n", err);
		err = -EIO;
		goto err_close_volumes;
	}
	{
		const advfs_mcell_rec_t *xhdr;
		const advfs_extent_rec_t *xxr;

		/* Cell 2: tag directory, cell 4: BMT */
		err = advfs_meta_load_tagdir(sbi, sbi->scratch_buf);
		if (!err)
			err = advfs_meta_load_bmt(advfs_vol1(sbi),
			    sbi->scratch_buf);
		if (err) {
			mutex_unlock(&sbi->scratch_lock);
			advfs_err(sb, "no usable extent map for the tag directory or the BMT: %d\n",
			    err);
			goto err_close_volumes;
		}
		{
			advfs_blk_t td_blk = 0, bmt_blk = 0;

			advfs_meta_blk(&sbi->tagdir, 0, &td_blk);
			advfs_meta_blk(&advfs_vol1(sbi)->bmt, 0, &bmt_blk);
			advfs_info(sb, "tag directory: %u pages from block %llu, BMT: %u pages from block %llu\n",
			    sbi->tagdir.pages, td_blk,
			    advfs_vol1(sbi)->bmt.pages, bmt_blk);
		}

		/* Cell 1: SBM extent */
		xhdr = advfs_mcell_find_rec(&sbi->scratch_buf->bsMCA[1],
		    ADVFS_BSR_XTNTS);
		if (xhdr && xhdr->bCnt >=
		    sizeof(advfs_mcell_rec_t) + sizeof(advfs_extent_rec_t)) {
			xxr = (const advfs_extent_rec_t *)(xhdr + 1);
			if (ADVFS_R16(xxr->firstXtnt.xCnt) >= 2) {
				advfs_vol1(sbi)->sbm_blk = ADVFS_R32(
				    xxr->firstXtnt.bsXA[0].vdBlk);
				advfs_vol1(sbi)->sbm_pg_count = ADVFS_R32(
				    xxr->firstXtnt.bsXA[1].bfPage);
				advfs_info(sb,
				    "RBMT cell 1: SBM vdBlk=%llu, pages=%u\n",
				    advfs_vol1(sbi)->sbm_blk,
				    advfs_vol1(sbi)->sbm_pg_count);
			}
		}
		/* Get stgCluster from BSR_VD_ATTR in RBMT cell 6 */
		{
			const advfs_mcell_rec_t *vhdr;

			vhdr = advfs_mcell_find_rec(
			    &sbi->scratch_buf->bsMCA[6],
			    ADVFS_BSR_VD_ATTR);
			if (vhdr && vhdr->bCnt >=
			    sizeof(advfs_mcell_rec_t) +
			    sizeof(advfs_vol_attr_t)) {
				const advfs_vol_attr_t *va =
				    (const advfs_vol_attr_t *)(vhdr + 1);
				advfs_vol1(sbi)->stg_cluster =
				    ADVFS_R32(va->stgCluster);
			} else {
				advfs_vol1(sbi)->stg_cluster = 16;
			}
		}
	}
	mutex_unlock(&sbi->scratch_lock);

	/* Phase 2.2: init SBM allocator for vol1 */
	{
		struct advfs_volume *v1 = advfs_vol1(sbi);

		if (v1->sbm_blk && v1->sbm_pg_count) {
			err = advfs_sbm_init(v1);
			if (err) {
				advfs_err(sb, "SBM init failed: %d\n", err);
				goto err_close_volumes;
			}

			advfs_info(sb, "SBM: %llu total, %lld free clusters\n",
			    v1->total_clusters,
			    (long long)atomic64_read(&v1->free_clusters));
		}
	}

	/* Phase 3.1a: init FTX transaction engine */
	advfs_ftx_init(sbi);

	/* Register FTX agents */
	advfs_ftx_register_agent(&sbi->ftx, FTA_FS_UPDATE_V1,
	    "FTA_FS_UPDATE_V1", fta_fs_update_redo,
	    fta_fs_update_undo, NULL);

	/* Phase 3.1d: BMT agents */
	advfs_ftx_register_agent(&sbi->ftx, FTA_BS_BMT_FREE_MCELL_V1,
	    "FTA_BS_BMT_FREE_MCELL_V1",
	    fta_bmt_free_mcell_redo, fta_bmt_free_mcell_undo, NULL);
	advfs_ftx_register_agent(&sbi->ftx, FTA_BS_BMT_PUT_REC_V1,
	    "FTA_BS_BMT_PUT_REC_V1", fta_bmt_put_rec_redo, NULL, NULL);
	advfs_ftx_register_agent(&sbi->ftx, FTA_BS_RBMT_PUT_REC_V1,
	    "FTA_BS_RBMT_PUT_REC_V1", fta_rbmt_put_rec_redo, NULL, NULL);
	advfs_ftx_register_agent(&sbi->ftx, FTA_BS_BMT_ALLOC_MCELL_V1,
	    "FTA_BS_BMT_ALLOC_MCELL_V1",
	    fta_bmt_alloc_mcell_redo, fta_bmt_alloc_mcell_undo, NULL);
	advfs_ftx_register_agent(&sbi->ftx, FTA_BS_BMT_DEL_REC_V1,
	    "FTA_BS_BMT_DEL_REC_V1", NULL, NULL, NULL);

	/* Phase 3.1e: SBM agents */
	advfs_ftx_register_agent(&sbi->ftx, FTA_BS_SBM_ALLOC_BITS_V1,
	    "FTA_BS_SBM_ALLOC_BITS_V1",
	    fta_sbm_alloc_redo, fta_sbm_alloc_undo, NULL);
	advfs_ftx_register_agent(&sbi->ftx, FTA_BS_SBM_FREE_BITS_V1,
	    "FTA_BS_SBM_FREE_BITS_V1",
	    fta_sbm_free_redo, fta_sbm_free_undo, NULL);

	/* Phase 3.1f: extent agents */
	advfs_ftx_register_agent(&sbi->ftx, FTA_BS_XTNT_UPD_REC_V1,
	    "FTA_BS_XTNT_UPD_REC_V1",
	    fta_xtnt_upd_redo, fta_xtnt_upd_undo, NULL);
	advfs_ftx_register_agent(&sbi->ftx, FTA_BS_XTNT_CRT_REC,
	    "FTA_BS_XTNT_CRT_REC", NULL, NULL, NULL);
	advfs_ftx_register_agent(&sbi->ftx, FTA_BS_XTNT_DEL_REC,
	    "FTA_BS_XTNT_DEL_REC",
	    fta_xtnt_overflow_redo, fta_xtnt_overflow_undo, NULL);

	/* Phase 3.1g: tag dir + directory entry agents */
	advfs_ftx_register_agent(&sbi->ftx, FTA_BS_TAG_WRITE_V1,
	    "FTA_BS_TAG_WRITE_V1",
	    fta_tag_write_redo, fta_tag_write_undo, NULL);
	advfs_ftx_register_agent(&sbi->ftx, FTA_FS_REMOVE_V1,
	    "FTA_FS_REMOVE_V1",
	    fta_dir_remove_redo, fta_dir_remove_undo, NULL);
	advfs_ftx_register_agent(&sbi->ftx, FTA_FS_INSERT_V1,
	    "FTA_FS_INSERT_V1",
	    fta_dir_insert_redo, fta_dir_insert_undo, NULL);
	advfs_ftx_register_agent(&sbi->ftx, FTA_FS_LINK_V1,
	    "FTA_FS_LINK_V1", NULL, NULL, NULL);
	advfs_ftx_register_agent(&sbi->ftx, FTA_FS_CREATE_V1,
	    "FTA_FS_CREATE_V1", NULL, NULL, NULL);

	/* Phase 4.3: online volume management agents */
	advfs_ftx_register_agent(&sbi->ftx, FTA_BS_VD_ADD_V1,
	    "FTA_BS_VD_ADD_V1", fta_vd_add_redo, fta_vd_add_undo, NULL);
	advfs_ftx_register_agent(&sbi->ftx, FTA_BS_VD_REMOVE_V1,
	    "FTA_BS_VD_REMOVE_V1",
	    fta_vd_remove_redo, fta_vd_remove_undo, NULL);

	sbi->norecovery = ((struct advfs_mount_opts *)fc->fs_private)->norecovery;
	sbi->discard = ((struct advfs_mount_opts *)fc->fs_private)->discard > 0;
	sbi->quota = ((struct advfs_mount_opts *)fc->fs_private)->quota;
	if (sbi->norecovery && !sb_rdonly(sb)) {
		advfs_err(sb, "norecovery needs a read-only mount\n");
		err = -EINVAL;
		goto err_close_volumes;
	}

	/* Init operational log (discovers or, if RW, allocates log). A
	 * read-only mount needs the replay as well: the last transactions
	 * can be in the log only, and a page of theirs on disk without the
	 * others. */
	if (advfs_vol1(sbi)->io.write && !sbi->norecovery) {
		err = advfs_log_init(sbi);
		if (err) {
			/* It may hold transactions that need replay */
			advfs_warn(sb, "log init failed (%d), "
			    "mounting read-only\n", err);
			sbi->journal.failed = true;
			sb->s_flags |= SB_RDONLY;
		} else if (sbi->journal.active) {
			advfs_info(sb, "log: %u pages at block %llu\n",
			    sbi->journal.log_pg_count,
			    sbi->journal.log_blk);

			/* Phase 3.2: crash recovery — replay log if dirty */
			err = advfs_recovery(sbi);
			if (err == -EUCLEAN) {
				advfs_warn(sb, "recovery failed, "
				    "mounting read-only\n");
				sb->s_flags |= SB_RDONLY;
				err = 0;
			}
			if (!err)
				err = advfs_check_members(sbi);
			if (err)
				goto err_close_volumes;
		}
	} else {
		/* Without a replay, metadata can be from in the middle of a
		 * transaction. Only for who asks for it. */
		if (!advfs_log_init(sbi) && sbi->journal.active &&
		    !sbi->journal.unused &&
		    !advfs_log_is_clean_shutdown(sbi)) {
			if (!sbi->norecovery) {
				advfs_err(sb, "the log needs replay and the device is read-only, mount with norecovery to read it as it is\n");
				err = -EROFS;
				goto err_close_volumes;
			}
			advfs_warn(sb, "the log needs replay and is not replayed, recent changes can be missing\n");
		}
		sbi->journal.active = false;
	}

	err = advfs_meta_check_maps(sbi);
	if (err && !sbi->norecovery)
		goto err_close_volumes;

	/* Look up root directory (tag 2) — read real seqNo from tag dir */
	{
		advfs_tdir_pg_t *tdir;

		mutex_lock(&sbi->scratch_lock);
		tdir = (advfs_tdir_pg_t *)sbi->scratch_buf;
		err = advfs_tagdir_get(sbi, 0, tdir);
		if (err) {
			mutex_unlock(&sbi->scratch_lock);
			advfs_err(sb, "tag dir page 0 unreadable: %d\n", err);
			goto err_close_volumes;
		}
		if (!(ADVFS_R16(tdir->tMapA[2].u.inuse.seqNo) & ADVFS_TD_IN_USE)) {
			mutex_unlock(&sbi->scratch_lock);
			/* Blank image (no files populated).
			 * Create a synthetic empty root directory. */
			advfs_info(sb, "tag 2 not allocated — empty filesystem\n");
			root_inode = new_inode(sb);
			if (!root_inode) {
				err = -ENOMEM;
				goto err_close_volumes;
			}
			root_inode->i_ino = 2;
			root_inode->i_mode = S_IFDIR | 0555;
			set_nlink(root_inode, 2);
			root_inode->i_op = &simple_dir_inode_operations;
			root_inode->i_fop = &simple_dir_operations;
			goto got_root;
		}
		sbi->root_tag.num = 2;
		sbi->root_tag.seq = ADVFS_R16(tdir->tMapA[2].u.inuse.seqNo);
		mutex_unlock(&sbi->scratch_lock);
	}
	root_inode = advfs_iget(sb, sbi->root_tag);
	if (IS_ERR(root_inode)) {
		err = PTR_ERR(root_inode);
		advfs_err(sb, "root inode lookup failed: %d\n", err);
		goto err_close_volumes;
	}
got_root:

	sb->s_root = d_make_root(root_inode);
	if (!sb->s_root) {
		err = -ENOMEM;
		goto err_close_volumes;
	}

	if (sbi->orphans && !sbi->journal.failed) {
		unsigned long rdonly = sb->s_flags & SB_RDONLY;

		/* Part of the recovery, which a read-only mount does too */
		sb->s_flags &= ~SB_RDONLY;
		err = advfs_delete_orphans(sb);
		if (!err)
			err = advfs_log_sync(sbi);
		sb->s_flags |= rdonly;
		if (err)
			advfs_warn(sb, "files without a name not deleted (%d)\n",
			    err);
	}

	advfs_info(sb, "mounted (ODS v%u, %u vols)\n",
	    sbi->ods_version, sbi->vd_count);
	return 0;

err_brelse:
	brelse(bh);
err_close_volumes:
	advfs_log_destroy(sbi);
	/* Volume 1 has no file of its own, the others were opened here */
	for (i = 0; sbi->vols && i < sbi->max_vd_index; i++) {
		struct advfs_volume *vol = &sbi->vols[i];

		if (vol->state != ADVFS_VDS_ACTIVE)
			continue;
		advfs_sbm_destroy_vol(vol);
		advfs_meta_destroy(&vol->bmt);
		if (vol->bdev_file)
			advfs_close_volume(sb, vol->bdev_file);
	}
	advfs_meta_destroy(&sbi->tagdir);
err_free_scratch:
	kfree(sbi->scratch_buf);
err_free_sbi:
	sb->s_fs_info = NULL;
	kvfree(sbi->vols);
	kvfree(sbi);
	return err;
}

/* ------------------------------------------------------------------ */
/* fs_context API                                                     */
/* ------------------------------------------------------------------ */

static int advfs_get_tree(struct fs_context *fc)
{
	const struct advfs_mount_opts *opts = fc->fs_private;
	bool retry = false;
	int err;

	err = get_tree_bdev(fc, advfs_fill_super);
	/* A domain of Tru64 is always read-only, and for now version 5 too,
	 * also when its next fileset is mounted without that option */
	if (err == -EBUSY && !fc->root && !opts->filled &&
	    !(fc->sb_flags & SB_RDONLY)) {
		retry = true;
		fc->sb_flags |= SB_RDONLY;
		err = get_tree_bdev(fc, advfs_fill_super);
	}
	if (err)
		return err;

	/* It can be mounted already */
	if (opts->format != FORMAT_ANY &&
	    (opts->format == FORMAT_TRU64) != advfs_tru64_sb(fc->root->d_sb))
		err = invalf(fc, "the volume is in use with the other format");
	else if (advfs_tru64_sb(fc->root->d_sb))
		err = advfs_tru64_select(fc, opts->fileset);
	else if (advfs_v5_sb(fc->root->d_sb))
		err = advfs_v5_select(fc, opts->fileset);
	else if (retry)
		err = -EBUSY;
	else if (opts->fileset)
		err = invalf(fc, "fileset= is only for domains of Tru64 and for version 5");
	if (err) {
		struct super_block *sb = fc->root->d_sb;

		dput(fc->root);
		fc->root = NULL;
		deactivate_locked_super(sb);
	}
	return err;
}

static int advfs_parse_param(struct fs_context *fc,
    struct fs_parameter *param)
{
	struct advfs_mount_opts *opts = fc->fs_private;
	struct fs_parse_result result;
	char *all;
	int opt;

	opt = fs_parse(fc, advfs_fs_parameters, param, &result);
	if (opt < 0)
		return opt;

	switch (opt) {
	case Opt_volumes:
		kfree(opts->volume_paths);
		opts->volume_paths = kstrdup(param->string, GFP_KERNEL);
		if (!opts->volume_paths)
			return -ENOMEM;
		/* An option can only have 255 bytes, so version 5 takes the
		 * volumes of all of them. For the others, the last one counts. */
		if (opts->all_paths && strlen(opts->all_paths) +
		    param->size >= ADVFS_ALL_PATHS_MAX)
			return invalf(fc, "too many bytes in the options volumes=");
		all = opts->all_paths ? kasprintf(GFP_KERNEL, "%s:%s",
		    opts->all_paths, param->string) :
		    kstrdup(param->string, GFP_KERNEL);
		if (!all)
			return -ENOMEM;
		kfree(opts->all_paths);
		opts->all_paths = all;
		break;
	case Opt_norecovery:
		opts->norecovery = true;
		break;
	case Opt_discard:
		opts->discard = !result.negated;
		break;
	/* These are only for quotacheck and quotaon, which look for them */
	case Opt_usrquota:
	case Opt_grpquota:
	case Opt_prjquota:
	case Opt_noquota:
		if (!IS_ENABLED(CONFIG_QUOTA) && opt != Opt_noquota)
			return invalf(fc, "the kernel has no quota support");
		opts->quota_set = true;
		if (opt == Opt_noquota)
			opts->quota = 0;
		else
			opts->quota |= opt == Opt_usrquota ? QTYPE_MASK_USR :
			    opt == Opt_grpquota ? QTYPE_MASK_GRP :
			    QTYPE_MASK_PRJ;
		break;
	case Opt_fileset:
		kfree(opts->fileset);
		opts->fileset = kstrdup(param->string, GFP_KERNEL);
		if (!opts->fileset)
			return -ENOMEM;
		break;
	case Opt_format:
		opts->format = result.uint_32;
		break;
	case Opt_experimental:
		opts->experimental = true;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int advfs_reconfigure(struct fs_context *fc)
{
	struct super_block *sb = fc->root->d_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_mount_opts *opts = fc->fs_private;
	uint32_t i;

	if (advfs_v5_sb(sb))
		return advfs_v5_reconfigure(fc);
	if (advfs_tru64_sb(sb))
		return (fc->sb_flags_mask & SB_RDONLY) &&
		    !(fc->sb_flags & SB_RDONLY) ? -EROFS : 0;

	if (opts->quota & QTYPE_MASK_PRJ)
		return invalf(fc, "only version 5 has quotas for projects");

	if (!sb_rdonly(sb) || (fc->sb_flags & SB_RDONLY)) {
		if (!sb_rdonly(sb) && (fc->sb_flags & SB_RDONLY)) {
			int err = dquot_suspend(sb, -1);

			if (err < 0)
				return err;
		}
		sync_filesystem(sb);
		goto done;
	}

	/* Without a working log nothing can be changed safely */
	if (!sbi->journal.active || sbi->journal.failed) {
		advfs_err(sb, "no usable log, cannot remount read-write\n");
		return -EROFS;
	}
	for (i = 0; i < sbi->max_vd_index; i++) {
		if (sbi->vols[i].state == ADVFS_VDS_ACTIVE &&
		    bdev_read_only(sbi->vols[i].bdev))
			return -EROFS;
	}
	/* This writes to the quota files */
	sb->s_flags &= ~SB_RDONLY;
	dquot_resume(sb, -1);
done:
	if (opts->quota_set)
		WRITE_ONCE(sbi->quota, opts->quota);
	if (opts->discard >= 0)
		WRITE_ONCE(sbi->discard, opts->discard);
	return 0;
}

static void advfs_free_fc(struct fs_context *fc)
{
	struct advfs_mount_opts *opts = fc->fs_private;

	if (opts) {
		kfree(opts->volume_paths);
		kfree(opts->all_paths);
		kfree(opts->fileset);
		kfree(opts);
	}
}

static const struct fs_context_operations advfs_context_ops = {
	.parse_param = advfs_parse_param,
	.get_tree    = advfs_get_tree,
	.reconfigure = advfs_reconfigure,
	.free        = advfs_free_fc,
};

static int advfs_init_fs_context(struct fs_context *fc)
{
	struct advfs_mount_opts *opts;

	opts = kzalloc(sizeof(*opts), GFP_KERNEL);
	if (!opts)
		return -ENOMEM;

	opts->discard = -1;
	fc->fs_private = opts;
	fc->ops = &advfs_context_ops;
	return 0;
}

/*
 * advfs_kill_sb -- sole owner of sbi lifetime.
 *
 * kill_block_super → generic_shutdown_super → put_super (if s_root set).
 * On fill_super failure (s_root NULL), put_super is NOT called, so
 * fill_super's error path frees sbi itself and NULLs s_fs_info.
 *
 * On successful mount → umount, put_super runs but does NOT free sbi.
 * We free it here after kill_block_super returns.
 */
static void advfs_kill_sb(struct super_block *sb)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);

	if (advfs_tru64_sb(sb)) {
		advfs_tru64_kill_sb(sb);
		return;
	}
	if (advfs_v5_sb(sb)) {
		advfs_v5_kill_sb(sb);
		return;
	}

	/* Flush log before releasing block device.
	 * kill_block_super releases the bdev — must flush first. */
	if (sbi) {
		/* The clean marker has to be the last thing in the log:
		 * write the dirty inodes first, and log nothing after it. */
		if (sb->s_root) {
			advfs_quota_end(sb);
			sync_filesystem(sb);
		}
		advfs_ftx_destroy(sbi);
		advfs_log_shutdown(sbi);
		advfs_log_destroy(sbi);
	}

	kill_block_super(sb);
	if (sbi) {
		uint32_t i;

		/* Destroy SBM and close additional volumes (vol1's bdev
		 * is owned by VFS — only close vols[1..N]).
		 * Clean up ALL non-UNUSED volumes: DRAINING/REMOVING may
		 * exist if unmount happened during a remove ioctl.
		 * Skip ADDING volumes — sbm_lock/sbm_tree may not be
		 * initialized yet; only close the bdev (R2-9). */
		for (i = 0; sbi->vols && i < sbi->max_vd_index; i++) {
			struct advfs_volume *vol = &sbi->vols[i];

			if (vol->state == ADVFS_VDS_UNUSED)
				continue;
			if (vol->state != ADVFS_VDS_ADDING)
				advfs_sbm_destroy_vol(vol);
			advfs_meta_destroy(&vol->bmt);
			if (vol->bdev_file) {
				advfs_close_volume(sb, vol->bdev_file);
				vol->bdev_file = NULL;
			}
			vol->bdev = NULL;
			vol->state = ADVFS_VDS_UNUSED;
		}
		advfs_meta_destroy(&sbi->tagdir);
		kfree(sbi->scratch_buf);
		kvfree(sbi->vols);
		kvfree(sbi);
	}
}

/* ------------------------------------------------------------------ */
/* Filesystem type                                                    */
/* ------------------------------------------------------------------ */

/* Version 5 can have blocks that are larger than a page */
#ifdef FS_LBS
#define ADVFS_LBS	FS_LBS
#else
#define ADVFS_LBS	0
#endif

static struct file_system_type advfs_fs_type = {
	.owner            = THIS_MODULE,
	.name             = "advfs",
	.init_fs_context  = advfs_init_fs_context,
	.kill_sb          = advfs_kill_sb,
	.fs_flags         = FS_REQUIRES_DEV | FS_ALLOW_IDMAP | ADVFS_LBS,
	.parameters       = advfs_fs_parameters,
};
MODULE_ALIAS_FS("advfs");

/* ------------------------------------------------------------------ */
/* Module init/exit                                                   */
/* ------------------------------------------------------------------ */

static int __init advfs_init(void)
{
	int err;

	BUILD_BUG_ON(sizeof(advfs_fs_stat_t) != 96);
	/* FTX pin_page only handles 2:1 page:block ratio.  If
	 * PAGE_SIZE != ADVFS_PGSZ/2, the merged buffer logic in
	 * advfs_ftx_pin_page needs a loop over N sub-blocks. */
	BUILD_BUG_ON(ADVFS_PGSZ > 2 * PAGE_SIZE);

	advfs_inode_cache = kmem_cache_create("advfs_inode_cache",
	    sizeof(struct advfs_inode_info), 0,
	    SLAB_RECLAIM_ACCOUNT | SLAB_ACCOUNT, advfs_init_once);
	if (!advfs_inode_cache)
		return -ENOMEM;

	err = advfs_log_init_wq();
	if (err) {
		kmem_cache_destroy(advfs_inode_cache);
		return err;
	}

	advfs_file_init();

	err = advfs_uw_init();
	if (err) {
		advfs_log_destroy_wq();
		kmem_cache_destroy(advfs_inode_cache);
		return err;
	}

	err = advfs_tru64_init();
	if (!err)
		err = advfs_v5_inode_init();
	if (!err)
		err = register_filesystem(&advfs_fs_type);
	if (err) {
		advfs_v5_inode_exit();
		advfs_tru64_exit();
		advfs_uw_exit();
		advfs_log_destroy_wq();
		kmem_cache_destroy(advfs_inode_cache);
		printk(KERN_ERR "advfs: failed to register filesystem: %d\n", err);
		return err;
	}
	printk(KERN_INFO "advfs: filesystem registered\n");
	return 0;
}

static void __exit advfs_exit(void)
{
	unregister_filesystem(&advfs_fs_type);
	advfs_uw_exit();
	advfs_log_destroy_wq();
	rcu_barrier();
	advfs_v5_inode_exit();
	advfs_tru64_exit();
	kmem_cache_destroy(advfs_inode_cache);
	printk(KERN_INFO "advfs: module unloaded\n");
}

module_init(advfs_init);
module_exit(advfs_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("AdvFS Project");
MODULE_DESCRIPTION("AdvFS filesystem (DEC Tru64)");
