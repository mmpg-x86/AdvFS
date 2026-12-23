// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_file.c -- file operations and address_space_operations.
 *
 * Phase 2: entire address space is iomap-managed. Both reads and writes
 * go through advfs_iomap_ops. This prevents the buffer_head vs iomap
 * folio state conflict that caused the writeback hang (review R1 finding).
 *
 * The old block_read_full_folio + mpage_readahead path is removed.
 * advfs_get_block is kept only for potential fallback; not wired.
 */

#include "advfs_internal.h"
#include <linux/falloc.h>
#include <linux/iomap.h>

/* ------------------------------------------------------------------ */
/* address_space_operations — fully iomap-managed                     */
/* ------------------------------------------------------------------ */

static int advfs_read_folio(struct file *file, struct folio *folio)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
	iomap_bio_read_folio(folio, &advfs_iomap_ops);
	return 0;
#else
	return iomap_read_folio(folio, &advfs_iomap_ops);
#endif
}

static void advfs_readahead(struct readahead_control *rac)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
	iomap_bio_readahead(rac, &advfs_iomap_ops);
#else
	iomap_readahead(rac, &advfs_iomap_ops);
#endif
}

const struct address_space_operations advfs_aops = {
	.read_folio       = advfs_read_folio,
	.readahead        = advfs_readahead,
	.writepages       = advfs_writepages,
	.dirty_folio      = iomap_dirty_folio,
	.release_folio    = iomap_release_folio,
	.invalidate_folio = iomap_invalidate_folio,
};

/* ------------------------------------------------------------------ */
/* file_operations                                                    */
/* ------------------------------------------------------------------ */

static ssize_t advfs_file_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	if (iocb->ki_flags & IOCB_DIRECT)
		return iomap_dio_rw(iocb, to, &advfs_iomap_ops, NULL,
		    0, NULL, 0);
	return generic_file_read_iter(iocb, to);
}

static ssize_t advfs_file_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	ssize_t ret;

	/* review P1: these checks must run for BOTH DIO and buffered.
	 * generic_write_checks: RLIMIT_FSIZE, O_APPEND positioning.
	 * file_remove_privs: clear setuid/setgid on write.
	 * file_update_time: update mtime/ctime. */
	ret = generic_write_checks(iocb, from);
	if (ret <= 0)
		return ret;

	ret = file_remove_privs(iocb->ki_filp);
	if (ret)
		return ret;

	ret = file_update_time(iocb->ki_filp);
	if (ret)
		return ret;

	if (iocb->ki_flags & IOCB_DIRECT) {
		ret = iomap_dio_rw(iocb, from, &advfs_iomap_ops, NULL,
		    IOMAP_DIO_FORCE_WAIT, NULL, 0);
		return ret;
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
	ret = iomap_file_buffered_write(iocb, from, &advfs_iomap_ops, NULL,
	    NULL);
#else
	ret = iomap_file_buffered_write(iocb, from, &advfs_iomap_ops, NULL);
#endif

	return generic_write_sync(iocb, ret);
}

static int advfs_file_fsync(struct file *file, loff_t start, loff_t end,
    int datasync)
{
	return file_write_and_wait_range(file, start, end);
}

/* ------------------------------------------------------------------ */
/* vm_operations for writable mmap                                    */
/* ------------------------------------------------------------------ */

static vm_fault_t advfs_page_mkwrite(struct vm_fault *vmf)
{
	/* page_mkwrite MUST NOT acquire alloc_lock — self-deadlock
	 * possible via copy_from_user page fault in write path.
	 * See DP-2.L Rule R7. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
	return iomap_page_mkwrite(vmf, &advfs_iomap_ops_noalloc, NULL);
#else
	return iomap_page_mkwrite(vmf, &advfs_iomap_ops_noalloc);
#endif
}

static const struct vm_operations_struct advfs_file_vm_ops = {
	.fault        = filemap_fault,
	.map_pages    = filemap_map_pages,
	.page_mkwrite = advfs_page_mkwrite,
};

static int advfs_file_mmap(struct file *file, struct vm_area_struct *vma)
{
	file_accessed(file);
	vma->vm_ops = &advfs_file_vm_ops;
	return 0;
}

int advfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
    struct iattr *iattr)
{
	struct inode *inode = d_inode(dentry);
	int err;

	err = setattr_prepare(idmap, dentry, iattr);
	if (err)
		return err;

	if (iattr->ia_valid & ATTR_SIZE) {
		/* Phase 2 simplified truncate: just update i_size.
		 * Don't free extents (lazy cleanup in Phase 3). */
		truncate_setsize(inode, iattr->ia_size);
	}

	setattr_copy(idmap, inode, iattr);
	mark_inode_dirty(inode);
	return 0;
}

/* ------------------------------------------------------------------ */
/* fallocate (Phase 3.9): basic preallocation only                    */
/* ------------------------------------------------------------------ */

static long advfs_fallocate(struct file *file, int mode, loff_t offset,
    loff_t len)
{
	struct inode *inode = file_inode(file);
	struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
	struct advfs_inode_info *ii = ADVFS_I(inode);
	loff_t pos;

	if (mode & ~FALLOC_FL_KEEP_SIZE)
		return -EOPNOTSUPP;

	inode_lock(inode);

	for (pos = offset; pos < offset + len; pos += ADVFS_PGSZ) {
		uint32_t fob = (uint32_t)(pos / ADVFS_PGSZ);
		advfs_kern_extent_t *kxt;

		rcu_read_lock();
		kxt = advfs_kern_extent_lookup(
		    rcu_dereference(ii->xt), READ_ONCE(ii->xt_count), fob);
		rcu_read_unlock();

		if (!kxt) {
			struct advfs_volume *vol;
			uint32_t new_vdblk;
			int err;

			/* R1 fix (review): ENOSPC retry */
			vol = advfs_alloc_pick_volume(sbi);
			if (IS_ERR(vol)) {
				inode_unlock(inode);
				return PTR_ERR(vol);
			}
			err = advfs_extent_alloc_vol(inode->i_sb, vol, NULL,
			    1, &new_vdblk);
			if (err == -ENOSPC) {
				vol = advfs_alloc_pick_volume(sbi);
				if (IS_ERR(vol)) {
					inode_unlock(inode);
					return PTR_ERR(vol);
				}
				err = advfs_extent_alloc_vol(inode->i_sb,
				    vol, NULL, 1, &new_vdblk);
			}
			if (err) {
				inode_unlock(inode);
				return err;
			}

			mutex_lock(&ii->xt_lock);
			err = advfs_kern_extent_add(ii, fob, new_vdblk,
			    vol->vd_index);
			mutex_unlock(&ii->xt_lock);
			if (err) {
				advfs_extent_free_vol(inode->i_sb, vol, NULL,
				    new_vdblk, 1);
				inode_unlock(inode);
				return err;
			}
			mark_inode_dirty(inode);
		}
	}

	if (!(mode & FALLOC_FL_KEEP_SIZE) &&
	    offset + len > i_size_read(inode)) {
		i_size_write(inode, offset + len);
		mark_inode_dirty(inode);
	}

	inode_unlock(inode);
	return 0;
}

/* ------------------------------------------------------------------ */
/* fiemap (Phase 3.9): delegate to iomap_fiemap                       */
/* ------------------------------------------------------------------ */

static int advfs_fiemap(struct inode *inode,
    struct fiemap_extent_info *fieinfo, u64 start, u64 len)
{
	return iomap_fiemap(inode, fieinfo, start, len, &advfs_iomap_ops);
}

const struct file_operations advfs_file_fops = {
	.llseek      = generic_file_llseek,
	.read_iter   = advfs_file_read_iter,
	.write_iter  = advfs_file_write_iter,
	.mmap        = advfs_file_mmap,
	.fsync       = advfs_file_fsync,
	.splice_read    = filemap_splice_read,
	.fallocate      = advfs_fallocate,
	.unlocked_ioctl = advfs_ioctl,
	.compat_ioctl   = advfs_ioctl,
};

const struct inode_operations advfs_file_iops = {
	.getattr  = simple_getattr,
	.setattr  = advfs_setattr,
	.fiemap   = advfs_fiemap,
};

/* ------------------------------------------------------------------ */
/* Symlink support (Phase 3.9): target stored as file data            */
/* ------------------------------------------------------------------ */

static const char *advfs_get_link(struct dentry *dentry, struct inode *inode,
    struct delayed_call *done)
{
	struct page *page;

	if (!dentry)
		return ERR_PTR(-ECHILD);	/* RCU-walk: bail to ref-walk */

	page = read_mapping_page(inode->i_mapping, 0, NULL);
	if (IS_ERR(page))
		return ERR_CAST(page);

	set_delayed_call(done, page_put_link, page);
	return page_address(page);
}

const struct inode_operations advfs_symlink_iops = {
	.get_link = advfs_get_link,
	.getattr  = simple_getattr,
};
