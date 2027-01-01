// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_quota.c -- limits for the space and the files of users and groups
 *
 * The usage and the limits are in two ordinary files, which quotacheck makes
 * and quotaon turns on. They are not part of the transactions that change the
 * usage: after a crash quotacheck has to count again, like with ext2.
 *
 * The usage changes where blocks do: advfs_extent_fill(), advfs_replace_pages()
 * and advfs_delete_inode(). Quota code reads and writes its files when it gets
 * to know an owner (dquot_initialize), so that must not be in a transaction or
 * with xt_lock. Changing the usage of a known owner is only a change in memory.
 */

#include "advfs_internal.h"

#ifdef CONFIG_QUOTA

struct dquot __rcu **advfs_get_dquots(struct inode *inode)
{
	return ADVFS_I(inode)->i_dquot;
}

/* The files are not truncated while quota is on, but their blocks can move. The
 * invalidate lock keeps pages from being read or changed meanwhile. */
ssize_t advfs_quota_read(struct super_block *sb, int type, char *data,
    size_t len, loff_t off)
{
	struct inode *inode = sb_dqopt(sb)->files[type];
	loff_t size = i_size_read(inode);
	size_t done = 0;
	int err = 0;

	if (off >= size)
		return 0;
	len = min_t(loff_t, len, size - off);

	filemap_invalidate_lock_shared(inode->i_mapping);
	while (done < len) {
		size_t in_page = offset_in_page(off + done);
		size_t n = min(len - done, PAGE_SIZE - in_page);
		struct page *page;

		page = read_mapping_page(inode->i_mapping,
		    (off + done) >> PAGE_SHIFT, NULL);
		if (IS_ERR(page)) {
			err = PTR_ERR(page);
			break;
		}
		memcpy_from_page(data + done, page, in_page, n);
		put_page(page);
		done += n;
	}
	filemap_invalidate_unlock_shared(inode->i_mapping);
	return err ? err : len;
}

/* The caller has dqio_sem, so there is only one at a time for each file */
ssize_t advfs_quota_write(struct super_block *sb, int type, const char *data,
    size_t len, loff_t off)
{
	struct inode *inode = sb_dqopt(sb)->files[type];
	size_t done = 0;
	int err = 0;

	filemap_invalidate_lock_shared(inode->i_mapping);
	while (done < len) {
		loff_t pos = off + done;
		size_t in_page = offset_in_page(pos);
		size_t n = min(len - done, PAGE_SIZE - in_page);
		struct folio *folio;

		if (pos + n > inode->i_sb->s_maxbytes) {
			err = -EFBIG;
			break;
		}
		/* With zeros in it, as it is read next */
		err = advfs_extent_fill(inode,
		    advfs_to_blks(ADVFS_SB(inode->i_sb), pos), 1, NULL, true);
		if (err < 0)
			break;
		if (pos + n > i_size_read(inode))
			i_size_write(inode, pos + n);

		folio = read_mapping_folio(inode->i_mapping,
		    pos >> PAGE_SHIFT, NULL);
		if (IS_ERR(folio)) {
			err = PTR_ERR(folio);
			break;
		}
		folio_lock(folio);
		folio_wait_stable(folio);
		memcpy_to_folio(folio, offset_in_folio(folio, pos),
		    data + done, n);
		folio_mark_dirty(folio);
		folio_unlock(folio);
		folio_put(folio);
		done += n;
	}
	filemap_invalidate_unlock_shared(inode->i_mapping);
	if (!done)
		return err;

	inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
	mark_inode_dirty(inode);
	return done;
}

static int advfs_quota_on(struct super_block *sb, int type, int format_id,
    const struct path *path)
{
	struct inode *inode = d_inode(path->dentry);
	int err;

	if (path->dentry->d_sb != sb)
		return -EXDEV;
	if (!S_ISREG(inode->i_mode))
		return -EACCES;
	err = dquot_quota_on(sb, type, format_id, path);
	if (err)
		return err;

	/* Only quota code may change it now */
	inode_lock(inode);
	inode_set_flags(inode, S_NOATIME | S_IMMUTABLE,
	    S_NOATIME | S_IMMUTABLE);
	inode_unlock(inode);
	return 0;
}

static int advfs_quota_off(struct super_block *sb, int type)
{
	struct inode *inode = sb_dqopt(sb)->files[type];
	int err;

	if (!inode || !igrab(inode))
		return dquot_quota_off(sb, type);

	err = dquot_quota_off(sb, type);
	if (!err) {
		inode_lock(inode);
		inode_set_flags(inode, 0, S_NOATIME | S_IMMUTABLE);
		advfs_set_inode_flags(inode, ADVFS_I(inode)->bsd_flags);
		inode_unlock(inode);
	}
	iput(inode);
	return err;
}

/* Not dquot_quota_sync(): that drops the page cache of the files, where
 * advfs_quota_write() may just have put something */
static int advfs_quota_sync(struct super_block *sb, int type)
{
	int err = dquot_writeback_dquots(sb, type);
	int ret = sb->s_op->sync_fs(sb, 1);

	return err ? err : ret;
}

static const struct quotactl_ops advfs_quotactl_ops = {
	.quota_on	= advfs_quota_on,
	.quota_off	= advfs_quota_off,
	.quota_sync	= advfs_quota_sync,
	.get_state	= dquot_get_state,
	.set_info	= dquot_set_dqinfo,
	.get_dqblk	= dquot_get_dqblk,
	.set_dqblk	= dquot_set_dqblk,
	.get_nextdqblk	= dquot_get_next_dqblk,
};

void advfs_quota_init(struct super_block *sb)
{
	sb->dq_op = &dquot_operations;
	sb->s_qcop = &advfs_quotactl_ops;
	sb->s_quota_types = QTYPE_MASK_USR | QTYPE_MASK_GRP;
}

/* At unmount, while files can still be written */
void advfs_quota_end(struct super_block *sb)
{
	int type;

	for (type = 0; type < MAXQUOTAS; type++)
		advfs_quota_off(sb, type);
}

#endif /* CONFIG_QUOTA */
