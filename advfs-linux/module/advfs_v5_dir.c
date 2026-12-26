// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_dir.c -- folders of version 5
 */

#include <linux/buffer_head.h>
#include <linux/exportfs.h>
#include <linux/filelock.h>
#include <linux/sched/signal.h>

#include "advfs_v5.h"

struct advfs5_blk_owner advfs_v5_folder_owner(struct inode *dir, uint64_t blk)
{
	return (struct advfs5_blk_owner){
		.magic = ADVFS5_BLK_FOLDER, .fileset = V5_I(dir)->set->num,
		.file = V5_I(dir)->file, .reuse = dir->i_generation,
		.pos = blk };
}

/* All entries of the block are right, see advfs_v5_bread() */
static struct buffer_head *v5_folder_block(struct inode *dir, uint64_t blk)
{
	const struct advfs5_blk_owner owner = advfs_v5_folder_owner(dir, blk);

	return advfs_v5_map_bread(dir->i_sb, &V5_I(dir)->map, &owner);
}

/* The position is the byte of the entry in the folder */
static int v5_iterate(struct file *file, struct dir_context *ctx)
{
	struct inode *dir = file_inode(file);
	struct v5_sb *vs = V5_SB(dir->i_sb);

	if (ctx->pos < 0)
		return -EINVAL;
	while (ctx->pos < i_size_read(dir)) {
		uint64_t blk = ctx->pos >> vs->blk_bits;
		loff_t start = blk << vs->blk_bits;
		const advfs5_dirent_t *e = NULL;
		struct buffer_head *bh;

		if (fatal_signal_pending(current))
			return -EINTR;
		bh = v5_folder_block(dir, blk);
		if (IS_ERR(bh))
			return PTR_ERR(bh);
		while ((e = advfs5_dirent_next(bh->b_data, vs->blk_size, e))) {
			loff_t pos = start + ((const char *)e - bh->b_data);

			/* The user can ask for any position */
			if (!e->file || pos < ctx->pos)
				continue;
			ctx->pos = pos;
			/* The types are the DT_ numbers */
			if (!dir_emit(ctx, (const char *)(e + 1), e->name_len,
			    ADVFS_R64(e->file), e->type)) {
				brelse(bh);
				return 0;
			}
		}
		brelse(bh);
		ctx->pos = start + vs->blk_size;
		cond_resched();
	}
	return 0;
}

struct dentry *advfs_v5_dir_lookup(struct inode *dir, struct dentry *dentry,
    unsigned int flags)
{
	const struct qstr *name = &dentry->d_name;
	struct v5_sb *vs = V5_SB(dir->i_sb);
	struct inode *inode = NULL;
	struct v5_find f;
	uint8_t type = 0;

	if (name->len > ADVFS5_NAME_MAX)
		return ERR_PTR(-ENAMETOOLONG);
again:
	if (advfs_v5_index_make(dir))
		return ERR_PTR(-EINTR);
	advfs_v5_find_begin(dir, name, &f);
	while (!inode && advfs_v5_find_next(dir, &f)) {
		const advfs5_dirent_t *e = NULL;
		struct buffer_head *bh;

		if (fatal_signal_pending(current))
			return ERR_PTR(-EINTR);
		bh = v5_folder_block(dir, f.blk);
		if (IS_ERR(bh))
			return ERR_CAST(bh);
		while ((e = advfs5_dirent_next(bh->b_data, vs->blk_size, e))) {
			if (!e->file || e->name_len != name->len ||
			    memcmp(e + 1, name->name, name->len))
				continue;
			type = e->type;
			inode = advfs_v5_iget(dir->i_sb, V5_I(dir)->set,
			    ADVFS_R64(e->file), ADVFS_R32(e->reuse), false);
			break;
		}
		if (!inode)
			advfs_v5_find_miss(dir, &f, bh->b_data);
		brelse(bh);
		cond_resched();
	}
	/* The index was wrong, and then a name can be there that was not found */
	if (!inode && f.disk && !advfs_v5_index_good(dir))
		goto again;
	if (inode == ERR_PTR(-ENOENT)) {
		advfs_corrupt(dir->i_sb, "folder %llu of %s: %pd does not exist\n",
		    V5_I(dir)->file, V5_I(dir)->set->name, dentry);
		return ERR_PTR(-EUCLEAN);
	}
	if (!IS_ERR_OR_NULL(inode) &&
	    inode->i_mode >> ADVFS5_FT_SHIFT != type) {
		advfs_corrupt(dir->i_sb, "folder %llu of %s: %pd has another type than its file\n",
		    V5_I(dir)->file, V5_I(dir)->set->name, dentry);
		iput(inode);
		return ERR_PTR(-EUCLEAN);
	}
	return d_splice_alias(inode, dentry);
}

const struct file_operations advfs_v5_dir_fops = {
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
	.iterate_shared	= v5_iterate,
	.fsync		= advfs_v5_fsync,
	.unlocked_ioctl	= advfs_v5_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
	.setlease	= generic_setlease,
};

/* ------------------------------------------------------------------ */
/* File handles, for NFS and open_by_handle_at()                      */
/* ------------------------------------------------------------------ */

/* The kernel has no type for these. No other filesystem reads them. */
#define V5_FID		0xa5
#define V5_FID_PARENT	0xa6

struct v5_fid {
	uint64_t	file;
	uint32_t	reuse;
	uint32_t	set, set_reuse;
	uint32_t	parent_reuse;	/* from here on only V5_FID_PARENT */
	uint64_t	parent;
} __packed __aligned(4);

#define V5_FID_LEN	(offsetof(struct v5_fid, parent_reuse) / 4)
#define V5_FID_PARENT_LEN (sizeof(struct v5_fid) / 4)

static int v5_encode_fh(struct inode *inode, __u32 *fh, int *max_len,
    struct inode *parent)
{
	const int len = parent ? V5_FID_PARENT_LEN : V5_FID_LEN;
	struct v5_fid *fid = (struct v5_fid *)fh;
	const struct v5_inode *vi = V5_I(inode);

	if (*max_len < len) {
		*max_len = len;
		return FILEID_INVALID;
	}
	*max_len = len;
	fid->file = vi->file;
	fid->reuse = inode->i_generation;
	fid->set = vi->set->num;
	fid->set_reuse = vi->set->reuse;
	if (!parent)
		return V5_FID;
	fid->parent = V5_I(parent)->file;
	fid->parent_reuse = parent->i_generation;
	return V5_FID_PARENT;
}

/* Nobody can open a file whose deletion goes on after a crash: its blocks are freed while
 * it is in memory. Takes over the reference. */
static struct dentry *v5_obtain(struct inode *inode)
{
	if (!IS_ERR(inode) && V5_I(inode)->gone) {
		iput(inode);
		return ERR_PTR(-ESTALE);
	}
	return d_obtain_alias(inode);
}

static struct dentry *v5_fh_to_dentry(struct super_block *sb, struct fid *fh,
    int len, int type)
{
	const struct v5_fid *fid = (const struct v5_fid *)fh;
	struct v5_set *set;

	if ((type != V5_FID || len < V5_FID_LEN) &&
	    (type != V5_FID_PARENT || len < V5_FID_PARENT_LEN))
		return NULL;
	set = advfs_v5_mounted_set(sb, fid->set, fid->set_reuse);
	if (!set)
		return ERR_PTR(-ESTALE);
	return v5_obtain(advfs_v5_iget_handle(sb, set, fid->file,
	    fid->reuse));
}

static struct dentry *v5_fh_to_parent(struct super_block *sb, struct fid *fh,
    int len, int type)
{
	const struct v5_fid *fid = (const struct v5_fid *)fh;
	struct v5_set *set;

	if (type != V5_FID_PARENT || len < V5_FID_PARENT_LEN)
		return NULL;
	set = advfs_v5_mounted_set(sb, fid->set, fid->set_reuse);
	if (!set)
		return ERR_PTR(-ESTALE);
	return v5_obtain(advfs_v5_iget_handle(sb, set, fid->parent,
	    fid->parent_reuse));
}

static struct dentry *v5_get_parent(struct dentry *child)
{
	struct inode *dir = d_inode(child);
	const advfs5_dirent_t *e;
	struct buffer_head *bh;
	uint64_t file = 0;
	uint32_t reuse = 0;

	/* A handle can say anything about its parent */
	if (!S_ISDIR(dir->i_mode))
		return ERR_PTR(-ENOTDIR);
	bh = v5_folder_block(dir, 0);
	if (IS_ERR(bh))
		return ERR_CAST(bh);
	/* It has "." and "..", see advfs5_folder_check(). A rename can change
	 * the second one. */
	e = advfs5_dirent_next(bh->b_data, V5_SB(dir->i_sb)->blk_size, NULL);
	e = advfs5_dirent_next(bh->b_data, V5_SB(dir->i_sb)->blk_size, e);
	if (e) {
		lock_buffer(bh);
		file = ADVFS_R64(e->file);
		reuse = ADVFS_R32(e->reuse);
		unlock_buffer(bh);
	}
	brelse(bh);
	return v5_obtain(advfs_v5_iget_handle(dir->i_sb, V5_I(dir)->set,
	    file, reuse));
}

/* What nfsd has told a client must survive a crash */
static int v5_commit_metadata(struct inode *inode)
{
	int err = sync_inode_metadata(inode, 1);
	int ret = V5_SB(inode->i_sb)->slots ?
	    advfs_log5_force(&V5_SB(inode->i_sb)->log) : 0;

	return err ? err : ret;
}

const struct export_operations advfs_v5_export_ops = {
	.encode_fh	= v5_encode_fh,
	.fh_to_dentry	= v5_fh_to_dentry,
	.fh_to_parent	= v5_fh_to_parent,
	.get_parent	= v5_get_parent,
	.commit_metadata = v5_commit_metadata,
};
