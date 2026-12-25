// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_inode.c -- files of version 5: contents and attributes
 */

#include <linux/buffer_head.h>
#include <linux/filelock.h>
#include <linux/iomap.h>
#include <linux/pagemap.h>
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <linux/sched/signal.h>
#include <linux/writeback.h>
#include <linux/xattr.h>

#include "advfs_v5.h"
#include "advfs5_crc.h"

static struct kmem_cache *v5_inode_cache;

/* ------------------------------------------------------------------ */
/* The cells of a file                                                */
/* ------------------------------------------------------------------ */

struct v5_chain {
	struct super_block *sb;
	struct advfs5_cell_owner owner;		/* place is that of next */
	uint64_t next;
	advfs5_cell_t c;
};

static struct v5_chain *v5_chain_open(struct super_block *sb,
    const struct v5_set *set, uint64_t file, uint32_t reuse, uint64_t cell)
{
	struct v5_chain *ch = kzalloc(sizeof(*ch), GFP_KERNEL);

	if (ch) {
		ch->sb = sb;
		ch->owner.fileset = set->num;
		ch->owner.file = file;
		ch->owner.reuse = reuse;
		ch->next = cell;
	}
	return ch;
}

/* Read the next cell. -ENODATA after the last one. It cannot go round in a
 * circle, as each cell knows its place in the chain. */
static int v5_chain_next(struct v5_chain *ch)
{
	int err;

	if (!ch->next)
		return -ENODATA;
	if (ch->owner.place > U16_MAX)
		return -EUCLEAN;
	if (fatal_signal_pending(current))
		return -EINTR;
	err = advfs_v5_read_cell(ch->sb, ch->next, &ch->owner, &ch->c);
	if (err)
		return err;
	ch->next = ADVFS_R64(ch->c.next);
	ch->owner.place++;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Extended attributes                                                */
/* ------------------------------------------------------------------ */

/* Entries for the blocks of the longest value, and the end */
#define V5_ATTR_LIST	(ADVFS5_ATTR_MAX_VALUE / 4096 + 1)

struct v5_attrs {
	struct v5_chain *ch;
	const advfs5_cellrec_t *r;	/* in ch->c */
	const advfs5_attr_t *a;
};

static int v5_attrs_open(struct inode *inode, struct v5_attrs *at)
{
	struct v5_inode *vi = V5_I(inode);

	memset(at, 0, sizeof(*at));
	at->ch = v5_chain_open(inode->i_sb, vi->set, vi->file,
	    inode->i_generation, vi->cell);
	return at->ch ? v5_chain_next(at->ch) : -ENOMEM;
}

/* Go to the next attribute. -ENODATA after the last one. */
static int v5_attrs_next(struct v5_attrs *at)
{
	int err;

	for (;;) {
		at->r = advfs5_cellrec_next(&at->ch->c, at->r);
		if (!at->r) {
			err = v5_chain_next(at->ch);
			if (err)
				return err;
		} else if (ADVFS_R16(at->r->type) == ADVFS5_CR_ATTR &&
		    advfs5_cellrec_known(at->r)) {
			at->a = (const void *)(at->r + 1);
			return 0;
		}
	}
}

/* Is a list of pieces complete? */
static bool v5_list_ends(const advfs5_extent_t *e, uint32_t len)
{
	uint32_t n = len / sizeof(*e);

	return n > 1 && !e[n - 1].at;
}

static int v5_attr_blocks(struct super_block *sb, const advfs5_extent_t *e,
    uint32_t nr, uint8_t *value, uint32_t len)
{
	uint32_t size = V5_SB(sb)->blk_size, i, done = 0;

	for (i = 0; i < nr; i++) {
		struct advfs5_extent x;

		if (!advfs5_extent_get(&e[i], ADVFS_R64(e[i + 1].off), size,
		    &x) || !x.vd || x.unwritten || x.off * size != done ||
		    !advfs_v5_has_blks(V5_SB(sb), &x))
			return -EUCLEAN;
		for (; x.len && done < len; x.len--, x.blk++) {
			struct buffer_head *bh = advfs_v5_bread_raw(sb, x.vd,
			    x.blk);

			if (IS_ERR(bh))
				return PTR_ERR(bh);
			memcpy(value + done, bh->b_data,
			    min(size, len - done));
			brelse(bh);
			done += size;
		}
		if (x.len)
			return -EUCLEAN;
	}
	return done < len ? -EUCLEAN : 0;
}

/* Copy the value of the attribute. After that at is somewhere behind it. */
static int v5_attr_value(struct v5_attrs *at, uint8_t *value)
{
	advfs5_extent_t list[V5_ATTR_LIST];
	uint32_t want = ADVFS_R32(at->a->value_len);
	uint32_t crc = ADVFS_R32(at->a->crc32c);
	uint32_t name = ALIGN(at->a->name_len, 8), got = 0;
	uint32_t len = ADVFS_R16(at->r->len) - sizeof(*at->r) -
	    sizeof(*at->a) - name;
	const uint8_t *data = (const uint8_t *)(at->a + 1) + name;
	bool blks = ADVFS_R16(at->a->flags) & ADVFS5_ATTR_BLKS;
	uint8_t *to = blks ? (uint8_t *)list : value;
	uint32_t room = blks ? sizeof(list) : want;
	const advfs5_part_t *part;
	int err;

	for (;;) {
		if (len > room - got)
			return -EUCLEAN;
		memcpy(to + got, data, len);
		got += len;
		if (blks ? v5_list_ends(list, got) : got == want)
			break;
		err = v5_chain_next(at->ch);
		if (err)
			return err == -ENODATA ? -EUCLEAN : err;
		at->r = advfs5_cellrec_next(&at->ch->c, NULL);
		if (!at->r || !advfs5_cellrec_known(at->r) ||
		    ADVFS_R16(at->r->type) != ADVFS5_CR_ATTR_MORE)
			return -EUCLEAN;
		part = (const void *)(at->r + 1);
		if (ADVFS_R32(part->off) != got)
			return -EUCLEAN;
		data = (const uint8_t *)(part + 1);
		len = ADVFS_R16(at->r->len) - sizeof(*at->r) - sizeof(*part);
	}
	if (blks) {
		err = v5_attr_blocks(at->ch->sb, list,
		    got / sizeof(*list) - 1, value, want);
		if (err)
			return err;
	}
	return advfs5_crc32c(value, want) == crc ? 0 : -EUCLEAN;
}

/* The length of the value, or an error. Without a buffer only the length. */
static int v5_attr_get(struct inode *inode, int space, const char *name,
    void *buffer, size_t size)
{
	size_t len = strlen(name);
	struct v5_attrs at;
	int err, ret = 0;

	err = v5_attrs_open(inode, &at);
	while (!err) {
		err = v5_attrs_next(&at);
		if (!err && at.a->space == space && at.a->name_len == len &&
		    !memcmp(at.a + 1, name, len))
			break;
	}
	if (!err) {
		ret = ADVFS_R32(at.a->value_len);
		if (buffer && ret > size)
			err = -ERANGE;
		else if (buffer)
			err = v5_attr_value(&at, buffer);
	}
	if (err == -EUCLEAN)
		advfs_corrupt(inode->i_sb, "file %llu of %s has damaged attributes\n",
		    V5_I(inode)->file, V5_I(inode)->set->name);
	kfree(at.ch);
	return err ? err : ret;
}

static int v5_xattr_get(const struct xattr_handler *handler,
    struct dentry *dentry, struct inode *inode, const char *name,
    void *buffer, size_t size)
{
	return v5_attr_get(inode, handler->flags, name, buffer, size);
}

static const struct xattr_handler v5_xattr_user = {
	.prefix	= XATTR_USER_PREFIX,
	.flags	= ADVFS5_ATTR_USER,
	.get	= v5_xattr_get,
};

static const struct xattr_handler v5_xattr_trusted = {
	.prefix	= XATTR_TRUSTED_PREFIX,
	.flags	= ADVFS5_ATTR_TRUSTED,
	.get	= v5_xattr_get,
};

static const struct xattr_handler v5_xattr_security = {
	.prefix	= XATTR_SECURITY_PREFIX,
	.flags	= ADVFS5_ATTR_SECURITY,
	.get	= v5_xattr_get,
};

const struct xattr_handler * const advfs_v5_xattr_handlers[] = {
	&v5_xattr_user,
	&v5_xattr_trusted,
	&v5_xattr_security,
	NULL
};

ssize_t advfs_v5_listxattr(struct dentry *dentry, char *buffer, size_t size)
{
	static const char *const prefix[] = {
		[ADVFS5_ATTR_USER] = XATTR_USER_PREFIX,
		[ADVFS5_ATTR_TRUSTED] = XATTR_TRUSTED_PREFIX,
		[ADVFS5_ATTR_SECURITY] = XATTR_SECURITY_PREFIX,
		[ADVFS5_ATTR_ACL] = XATTR_NAME_POSIX_ACL_ACCESS,
		[ADVFS5_ATTR_ACL_DEFAULT] = XATTR_NAME_POSIX_ACL_DEFAULT,
	};
	struct inode *inode = d_inode(dentry);
	struct v5_attrs at;
	ssize_t used = 0;
	int err;

	err = v5_attrs_open(inode, &at);
	while (!err) {
		size_t len, n;

		err = v5_attrs_next(&at);
		if (err)
			break;
		len = strlen(prefix[at.a->space]);
		n = len + at.a->name_len;
		/* Too long with the prefix, so nobody could ask for it */
		if (n > XATTR_NAME_MAX || (at.a->space == ADVFS5_ATTR_TRUSTED &&
		    !capable(CAP_SYS_ADMIN)))
			continue;
		if (buffer) {
			if (used + n + 1 > size) {
				err = -ERANGE;
				break;
			}
			memcpy(buffer + used, prefix[at.a->space], len);
			memcpy(buffer + used + len, at.a + 1, at.a->name_len);
			buffer[used + n] = 0;
		}
		used += n + 1;
		if (used > XATTR_LIST_MAX)
			err = -E2BIG;
	}
	kfree(at.ch);
	return err == -ENODATA ? used : err;
}

struct posix_acl *advfs_v5_get_acl(struct inode *inode, int type, bool rcu)
{
	int space = type == ACL_TYPE_ACCESS ? ADVFS5_ATTR_ACL :
	    ADVFS5_ATTR_ACL_DEFAULT;
	struct posix_acl *acl;
	void *value;
	int size;

	if (rcu)
		return ERR_PTR(-ECHILD);
	size = v5_attr_get(inode, space, "", NULL, 0);
	if (size == -ENODATA || !size)
		return NULL;
	if (size < 0)
		return ERR_PTR(size);
	value = kvmalloc(size, GFP_KERNEL);
	if (!value)
		return ERR_PTR(-ENOMEM);
	size = v5_attr_get(inode, space, "", value, size);
	acl = size < 0 ? ERR_PTR(size) :
	    posix_acl_from_xattr(&init_user_ns, value, size);
	kvfree(value);
	return acl;
}

/* ------------------------------------------------------------------ */
/* Contents                                                           */
/* ------------------------------------------------------------------ */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
DECLARE_IOMAP_ITER_NEXT(v5_iomap_next);
#define V5_IOMAP	v5_iomap_next
#else
static const struct iomap_ops v5_iomap_ops;
#define V5_IOMAP	(&v5_iomap_ops)
#endif

static int v5_iomap_begin(struct inode *inode, loff_t pos, loff_t length,
    unsigned int flags, struct iomap *iomap, struct iomap *srcmap)
{
	struct super_block *sb = inode->i_sb;
	struct v5_inode *vi = V5_I(inode);
	struct v5_sb *vs = V5_SB(sb);
	loff_t size = i_size_read(inode);
	struct advfs5_extent x;
	int err;

	iomap->bdev = sb->s_bdev;
	iomap->type = IOMAP_HOLE;
	iomap->addr = IOMAP_NULL_ADDR;
	if (vi->tiny) {
		iomap->offset = 0;
		iomap->length = size;
		if (pos < size) {
			iomap->type = IOMAP_INLINE;
			iomap->inline_data = vi->tiny;
		} else {
			iomap->offset = size;
			iomap->length = sb->s_maxbytes - size;
		}
		return 0;
	}

	/* A search for data or holes can look at a billion pieces */
	cond_resched();
	if (flags & IOMAP_REPORT && fatal_signal_pending(current))
		return -EINTR;
	err = advfs_v5_lookup(sb, &vi->map, pos >> vs->blk_bits, &x);
	if (err)
		return err;
	iomap->offset = x.off << vs->blk_bits;
	/* s_maxbytes is not in the last block, whose end is not a loff_t */
	iomap->length = min_t(u64, x.len, (LLONG_MAX >> vs->blk_bits) -
	    x.off) << vs->blk_bits;
	if (!x.vd)
		return 0;
	iomap->type = x.unwritten ? IOMAP_UNWRITTEN : IOMAP_MAPPED;
	iomap->bdev = vs->vol[x.vd]->bdev;
	iomap->addr = x.blk << vs->blk_bits;
	return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
DEFINE_IOMAP_ITER_NEXT(v5_iomap_next, v5_iomap_begin);
#else
static const struct iomap_ops v5_iomap_ops = {
	.iomap_begin = v5_iomap_begin,
};
#endif

static int v5_read_folio(struct file *file, struct folio *folio)
{
	return advfs_iomap_read_folio(folio, V5_IOMAP);
}

static void v5_readahead(struct readahead_control *rac)
{
	advfs_iomap_readahead(rac, V5_IOMAP,
	    V5_SB(rac->mapping->host->i_sb)->vol_count > 1);
}

static const struct address_space_operations v5_aops = {
	.read_folio	= v5_read_folio,
	.readahead	= v5_readahead,
	.release_folio	= iomap_release_folio,
	.invalidate_folio = iomap_invalidate_folio,
	.migrate_folio	= filemap_migrate_folio,
	.is_partially_uptodate = iomap_is_partially_uptodate,
};

static loff_t v5_llseek(struct file *file, loff_t offset, int whence)
{
	struct inode *inode = file->f_mapping->host;

	switch (whence) {
	case SEEK_HOLE:
		offset = iomap_seek_hole(inode, offset, V5_IOMAP);
		break;
	case SEEK_DATA:
		offset = iomap_seek_data(inode, offset, V5_IOMAP);
		break;
	default:
		return generic_file_llseek(file, offset, whence);
	}
	if (offset < 0)
		return offset;
	return vfs_setpos(file, offset, inode->i_sb->s_maxbytes);
}

static int v5_fiemap(struct inode *inode, struct fiemap_extent_info *info,
    u64 start, u64 len)
{
	return iomap_fiemap(inode, info, start, len, V5_IOMAP);
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

int advfs_v5_getattr(advfs_idmap_t *idmap, const struct path *path,
    struct kstat *stat, u32 request_mask, unsigned int flags)
{
	struct inode *inode = d_inode(path->dentry);
	struct v5_inode *vi = V5_I(inode);

	if (vi->btime.tv_sec || vi->btime.tv_nsec) {
		stat->result_mask |= STATX_BTIME;
		stat->btime = vi->btime;
	}
	if (vi->flags & ADVFS5_FL_APPEND)
		stat->attributes |= STATX_ATTR_APPEND;
	if (vi->flags & ADVFS5_FL_IMMUTABLE)
		stat->attributes |= STATX_ATTR_IMMUTABLE;
	if (vi->flags & ADVFS5_FL_NODUMP)
		stat->attributes |= STATX_ATTR_NODUMP;
	stat->attributes_mask |= STATX_ATTR_APPEND | STATX_ATTR_IMMUTABLE |
	    STATX_ATTR_NODUMP;
	generic_fillattr(idmap, request_mask, inode, stat);
	stat->dev = vi->set->dev;
	stat->blksize = V5_SB(inode->i_sb)->blk_size;
	return 0;
}

int advfs_v5_fileattr_get(struct dentry *dentry, advfs_fileattr_t *fa)
{
	uint32_t f = V5_I(d_inode(dentry))->flags;

	fileattr_fill_flags(fa,
	    (f & ADVFS5_FL_APPEND ? FS_APPEND_FL : 0) |
	    (f & ADVFS5_FL_IMMUTABLE ? FS_IMMUTABLE_FL : 0) |
	    (f & ADVFS5_FL_SYNC ? FS_SYNC_FL : 0) |
	    (f & ADVFS5_FL_NOATIME ? FS_NOATIME_FL : 0) |
	    (f & ADVFS5_FL_DIRSYNC ? FS_DIRSYNC_FL : 0) |
	    (f & ADVFS5_FL_PROJINHERIT ? FS_PROJINHERIT_FL : 0) |
	    (f & ADVFS5_FL_NODUMP ? FS_NODUMP_FL : 0));
	return 0;
}

int advfs_v5_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct inode *inode = file->f_mapping->host;
	int err = file_write_and_wait_range(file, start, end);

	if (!err)
		err = sync_inode_metadata(inode, 1);
	if (!err && V5_SB(inode->i_sb)->txn)
		err = advfs_log5_force(&V5_SB(inode->i_sb)->log);
	return err;
}

/* Stop at once, as if the power had failed. For tests. */
static int v5_going_down(struct super_block *sb, __u32 __user *arg)
{
	struct v5_sb *vs = V5_SB(sb);
	__u32 mode;

	if (get_user(mode, arg))
		return -EFAULT;
	if (mode > ADVFS_GOING_NOLOGFLUSH)
		return -EINVAL;
	if (!vs->txn)
		return -EROFS;
	if (mode != ADVFS_GOING_NOLOGFLUSH) {
		down_read(&sb->s_umount);
		sync_inodes_sb(sb);
		up_read(&sb->s_umount);
		advfs_log5_force(&vs->log);
	}
	advfs_log5_shutdown(&vs->log);
	return 0;
}

long advfs_v5_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case ADVFS_IOC_GOINGDOWN:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		return v5_going_down(file_inode(file)->i_sb,
		    (__u32 __user *)arg);
	}
	return -ENOTTY;
}

static const struct file_operations v5_file_fops = {
	.llseek		= v5_llseek,
	.read_iter	= generic_file_read_iter,
	.mmap		= generic_file_readonly_mmap,
	.splice_read	= filemap_splice_read,
	.fsync		= advfs_v5_fsync,
	.setlease	= generic_setlease,
	.unlocked_ioctl	= advfs_v5_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static const struct inode_operations v5_file_iops = {
	.setattr	= advfs_v5_setattr,
	.getattr	= advfs_v5_getattr,
	.listxattr	= advfs_v5_listxattr,
	.get_inode_acl	= advfs_v5_get_acl,
	.fileattr_get	= advfs_v5_fileattr_get,
	.fiemap		= v5_fiemap,
};

static const struct inode_operations v5_fast_symlink_iops = {
	.setattr	= advfs_v5_setattr,
	.getattr	= advfs_v5_getattr,
	.listxattr	= advfs_v5_listxattr,
	.get_link	= simple_get_link,
};

static const struct inode_operations v5_symlink_iops = {
	.setattr	= advfs_v5_setattr,
	.getattr	= advfs_v5_getattr,
	.listxattr	= advfs_v5_listxattr,
	.get_link	= page_get_link,
};

static const struct inode_operations v5_special_iops = {
	.setattr	= advfs_v5_setattr,
	.getattr	= advfs_v5_getattr,
	.listxattr	= advfs_v5_listxattr,
	.get_inode_acl	= advfs_v5_get_acl,
};

bool advfs_v5_fill_file(struct inode *inode, const advfs5_file_t *f)
{
	struct v5_inode *vi = V5_I(inode);
	struct v5_sb *vs = V5_SB(inode->i_sb);
	uint32_t major = ADVFS_R32(f->major), minor = ADVFS_R32(f->minor);
	uint64_t size = ADVFS_R64(f->size);
	unsigned int flags = 0;

	inode->i_mode = ADVFS_R16(f->mode);
	i_uid_write(inode, ADVFS_R32(f->uid));
	i_gid_write(inode, ADVFS_R32(f->gid));
	set_nlink(inode, ADVFS_R32(f->nlink));
	i_size_write(inode, size);
	inode->i_blocks = ADVFS_R64(f->blks) << (vs->blk_bits - SECTOR_SHIFT);
	inode_set_atime(inode, (s64)ADVFS_R64(f->atime),
	    ADVFS_R32(f->atime_ns));
	inode_set_mtime(inode, (s64)ADVFS_R64(f->mtime),
	    ADVFS_R32(f->mtime_ns));
	inode_set_ctime(inode, (s64)ADVFS_R64(f->ctime),
	    ADVFS_R32(f->ctime_ns));
	vi->btime.tv_sec = (s64)ADVFS_R64(f->btime);
	vi->btime.tv_nsec = ADVFS_R32(f->btime_ns);
	vi->flags = ADVFS_R32(f->flags);
	if (vi->flags & ADVFS5_FL_APPEND)
		flags |= S_APPEND;
	if (vi->flags & ADVFS5_FL_IMMUTABLE)
		flags |= S_IMMUTABLE;
	if (vi->flags & ADVFS5_FL_SYNC)
		flags |= S_SYNC;
	if (vi->flags & ADVFS5_FL_NOATIME)
		flags |= S_NOATIME;
	if (vi->flags & ADVFS5_FL_DIRSYNC)
		flags |= S_DIRSYNC;
	inode_set_flags(inode, flags, flags);
	/* iomap needs blocks that are not larger than a page */
	inode->i_blkbits = min(vs->blk_bits, PAGE_SHIFT);
	inode->i_mapping->a_ops = &v5_aops;

	switch (inode->i_mode & S_IFMT) {
	case S_IFREG:
		inode->i_op = &v5_file_iops;
		inode->i_fop = &v5_file_fops;
		return size <= inode->i_sb->s_maxbytes;
	case S_IFDIR:
		inode->i_op = &advfs_v5_dir_iops;
		inode->i_fop = &advfs_v5_dir_fops;
		/* One that is deleted can have lost its blocks */
		return (size || !f->nlink) && !(size & (vs->blk_size - 1)) &&
		    size <= inode->i_sb->s_maxbytes;
	case S_IFLNK:
		inode->i_op = &v5_symlink_iops;
		inode_nohighmem(inode);
		return size && size < PATH_MAX;
	case S_IFCHR:
	case S_IFBLK:
	case S_IFIFO:
	case S_IFSOCK:
		if (major >= 1U << (32 - MINORBITS) || minor > MINORMASK)
			return false;
		inode->i_op = &v5_special_iops;
		init_special_inode(inode, inode->i_mode, MKDEV(major, minor));
		return true;
	}
	return false;
}

/* Add the contents in a cell to those of the cells before it */
static int v5_add_tiny(struct inode *inode, const advfs5_cell_t *c,
    uint32_t *got)
{
	struct v5_inode *vi = V5_I(inode);
	const advfs5_cellrec_t *r = NULL;
	loff_t size = i_size_read(inode);

	while ((r = advfs5_cellrec_next(c, r)) != NULL) {
		const advfs5_part_t *part = (const void *)(r + 1);
		uint32_t len;

		if (ADVFS_R16(r->type) != ADVFS5_CR_DATA ||
		    !advfs5_cellrec_known(r))
			continue;
		len = ADVFS_R16(r->len) - sizeof(*r) - sizeof(*part);
		if (vi->map.list || vi->map.height ||
		    (!S_ISREG(inode->i_mode) && !S_ISLNK(inode->i_mode)) ||
		    size > ADVFS5_DATA_MAX || ADVFS_R32(part->off) != *got ||
		    len > size - *got)
			return -EUCLEAN;
		if (!vi->tiny) {
			/* iomap wants it in one page, and a link needs a zero */
			vi->tiny = kzalloc(roundup_pow_of_two(S_ISLNK(
			    inode->i_mode) ? size + 1 : size),
			    GFP_KERNEL_ACCOUNT);
			if (!vi->tiny)
				return -ENOMEM;
		}
		memcpy(vi->tiny + *got, part + 1, len);
		*got += len;
	}
	return 0;
}

/* Look for records that this code does not know, and for access lists */
static bool v5_look_at_recs(struct inode *inode, const advfs5_cell_t *c,
    bool *acl)
{
	struct v5_inode *vi = V5_I(inode);
	const advfs5_cellrec_t *r = NULL;

	while ((r = advfs5_cellrec_next(c, r)) != NULL) {
		const advfs5_attr_t *a = (const void *)(r + 1);

		if (!advfs5_cellrec_known(r))
			pr_warn_ratelimited("file %llu of %s has a record of type %u and version %u, which this module does not know\n",
			    inode->i_sb->s_id, vi->file, vi->set->name,
			    ADVFS_R16(r->type), r->version);
		else if (ADVFS_R16(r->type) == ADVFS5_CR_ATTR &&
		    a->space >= ADVFS5_ATTR_ACL)
			*acl = true;
	}
	if (advfs5_cell_access(c) != ADVFS5_READ_WRITE)
		vi->read_only = true;
	return advfs5_cell_access(c) != ADVFS5_REFUSE;
}

/* The target of a symbolic link that is in memory */
void advfs_v5_set_link(struct inode *inode)
{
	if (S_ISLNK(inode->i_mode) && V5_I(inode)->tiny) {
		inode->i_link = V5_I(inode)->tiny;
		inode->i_op = &v5_fast_symlink_iops;
	}
}

static int v5_fill_inode(struct inode *inode)
{
	struct v5_inode *vi = V5_I(inode);
	struct v5_chain *ch;
	bool acl = false;
	uint32_t got = 0;
	int err;

	ch = v5_chain_open(inode->i_sb, vi->set, vi->file, inode->i_generation,
	    vi->cell);
	if (!ch)
		return -ENOMEM;
	while (!(err = v5_chain_next(ch))) {
		if (!v5_look_at_recs(inode, &ch->c, &acl)) {
			err = -EOPNOTSUPP;
			break;
		}
		if (ch->c.kind == ADVFS5_CELL_FIRST) {
			/* It is there, or the access would be another one */
			if (!advfs_v5_fill_file(inode, advfs5_cellrec_find(&ch->c,
			    ADVFS5_CR_FILE)))
				err = -EUCLEAN;
			else
				err = advfs_v5_map_init(&vi->map, &ch->c);
		}
		if (!err)
			err = v5_add_tiny(inode, &ch->c, &got);
		if (err)
			break;
	}
	kfree(ch);
	if (err != -ENODATA)
		return err;
	/* All of the contents, or none of them for a hole */
	if (vi->tiny && got != i_size_read(inode))
		return -EUCLEAN;
	advfs_v5_set_link(inode);
	if (S_ISLNK(inode->i_mode) && !vi->tiny && !vi->map.list &&
	    !vi->map.height && inode->i_nlink)
		return -EUCLEAN;
	if (!acl)
		cache_no_acl(inode);
	return 0;
}

static int v5_iget_test(struct inode *inode, void *data)
{
	const struct v5_inode *key = data;

	return V5_I(inode)->file == key->file && V5_I(inode)->set == key->set;
}

static int v5_iget_set(struct inode *inode, void *data)
{
	const struct v5_inode *key = data;

	V5_I(inode)->file = key->file;
	V5_I(inode)->set = key->set;
	V5_I(inode)->cell = key->cell;
	inode->i_ino = key->file;
	return 0;
}

static unsigned long v5_hash(const struct v5_set *set, uint64_t file)
{
	return hash_64(file ^ (uint64_t)set->num << 40,
	    BITS_PER_LONG > 32 ? 63 : 32);
}

int advfs_v5_insert(struct inode *inode)
{
	struct v5_inode *vi = V5_I(inode);

	return insert_inode_locked4(inode, v5_hash(vi->set, vi->file),
	    v5_iget_test, vi);
}

static struct inode *v5_iget(struct super_block *sb, struct v5_set *set,
    uint64_t file, uint32_t reuse, bool any_reuse)
{
	struct v5_inode key = { .set = set, .file = file };
	struct inode *inode;
	uint32_t now;
	int err;

	err = advfs_v5_file_lookup(sb, &set->dir,
	    ADVFS5_DIRECTORY_FILE(set->num), set->reuse, file, &key.cell, &now);
	if (!err && !any_reuse && now != reuse)
		err = -ENOENT;
	if (err)
		return ERR_PTR(err);
	inode = iget5_locked(sb, v5_hash(set, file), v5_iget_test, v5_iget_set,
	    &key);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!advfs_inode_is_new(inode))
		return inode;
	inode->i_generation = now;
	err = v5_fill_inode(inode);
	if (err) {
		if (err == -EUCLEAN)
			advfs_corrupt(sb, "file %llu of %s is damaged\n", file,
			    set->name);
		else if (err == -EOPNOTSUPP)
			pr_err_ratelimited("file %llu of %s needs a newer module\n",
			    sb->s_id, file, set->name);
		iget_failed(inode);
		return ERR_PTR(err);
	}
	unlock_new_inode(inode);
	return inode;
}

/*
 * The file with this number. -ENOENT if there is none, or if it has another
 * reuse counter than the one asked for.
 */
struct inode *advfs_v5_iget(struct super_block *sb, struct v5_set *set,
    uint64_t file, uint32_t reuse, bool any_reuse)
{
	struct inode *inode = v5_iget(sb, set, file, reuse, any_reuse);

	/* If it was in memory already, it can have lost its name just now */
	if (!IS_ERR(inode) && !inode->i_nlink) {
		advfs_corrupt(sb, "file %llu of %s has a name, but no links\n",
		    file, set->name);
		/* The end of its use must not delete it */
		if (!V5_I(inode)->work)
			V5_I(inode)->read_only = true;
		iput(inode);
		return ERR_PTR(-EUCLEAN);
	}
	return inode;
}

/* One in the list of unfinished work */
struct inode *advfs_v5_iget_deleted(struct super_block *sb, struct v5_set *set,
    uint64_t file, uint32_t reuse)
{
	return v5_iget(sb, set, file, reuse, false);
}

struct inode *advfs_v5_alloc_inode(struct super_block *sb)
{
	struct v5_inode *vi = alloc_inode_sb(sb, v5_inode_cache, GFP_KERNEL);

	if (!vi)
		return NULL;
	memset(vi, 0, offsetof(struct v5_inode, vfs_inode));
	init_rwsem(&vi->map.sem);
	mutex_init(&vi->index_lock);
	return &vi->vfs_inode;
}

void advfs_v5_evict_inode(struct inode *inode)
{
	struct v5_inode *vi = V5_I(inode);

	truncate_inode_pages_final(&inode->i_data);
	/* Not a new one that is not on the disk */
	if (!inode->i_nlink && !is_bad_inode(inode) && !vi->read_only &&
	    vi->file && V5_SB(inode->i_sb)->txn) {
		/* Not while the filesystem is frozen. After an emergency
		 * remount the next mount does it. */
		sb_start_intwrite(inode->i_sb);
		if (!sb_rdonly(inode->i_sb))
			advfs_v5_delete(inode);
		sb_end_intwrite(inode->i_sb);
	}
	clear_inode(inode);
	advfs_v5_index_drop(inode);
	advfs_v5_map_free(&vi->map);
}

/* After a grace period, as a path walk can still read the target of a link */
void advfs_v5_free_inode(struct inode *inode)
{
	kfree(V5_I(inode)->tiny);
	kmem_cache_free(v5_inode_cache, V5_I(inode));
}

static void v5_init_once(void *p)
{
	struct v5_inode *vi = p;

	inode_init_once(&vi->vfs_inode);
}

int __init advfs_v5_inode_init(void)
{
	v5_inode_cache = kmem_cache_create("advfs_v5_inode",
	    sizeof(struct v5_inode), 0, SLAB_RECLAIM_ACCOUNT | SLAB_ACCOUNT,
	    v5_init_once);
	return v5_inode_cache ? 0 : -ENOMEM;
}

/* After rcu_barrier() */
void advfs_v5_inode_exit(void)
{
	kmem_cache_destroy(v5_inode_cache);
}
