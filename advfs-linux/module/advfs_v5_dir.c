// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_dir.c -- folders of version 5
 */

#include <linux/buffer_head.h>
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
	uint64_t blk;
	uint8_t type = 0;

	if (name->len > ADVFS5_NAME_MAX)
		return ERR_PTR(-ENAMETOOLONG);
	if (advfs_v5_index_make(dir))
		return ERR_PTR(-EINTR);
	for (blk = 0; !inode && advfs_v5_index_find(dir, name, &blk); blk++) {
		const advfs5_dirent_t *e = NULL;
		struct buffer_head *bh;

		if (fatal_signal_pending(current))
			return ERR_PTR(-EINTR);
		bh = v5_folder_block(dir, blk);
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
		brelse(bh);
		cond_resched();
	}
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
