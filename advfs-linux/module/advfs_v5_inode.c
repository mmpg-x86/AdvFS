// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_inode.c -- files of version 5: contents and attributes
 */

#include <linux/buffer_head.h>
#include <linux/fiemap.h>
#include <linux/fsmap.h>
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

/* Copy what is stored for the attribute, a list of pieces or the value. After that at is
 * somewhere behind it. */
static int v5_attr_stored(struct v5_attrs *at, bool blks, void *to,
    uint32_t room, uint32_t *size)
{
	uint32_t name = ALIGN(at->a->name_len, 8), got = 0;
	uint32_t len = ADVFS_R16(at->r->len) - sizeof(*at->r) -
	    sizeof(*at->a) - name;
	const uint8_t *data = (const uint8_t *)(at->a + 1) + name;
	const advfs5_part_t *part;
	int err;

	for (;;) {
		if (len > room - got)
			return -EUCLEAN;
		memcpy(to + got, data, len);
		got += len;
		if (blks ? v5_list_ends(to, got) : got == room)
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
	*size = got;
	return 0;
}

/* Copy the value of the attribute. After that at is somewhere behind it. */
static int v5_attr_value(struct v5_attrs *at, uint8_t *value)
{
	advfs5_extent_t list[V5_ATTR_LIST];
	uint32_t want = ADVFS_R32(at->a->value_len);
	uint32_t crc = ADVFS_R32(at->a->crc32c), got;
	int err;

	if (ADVFS_R16(at->a->flags) & ADVFS5_ATTR_BLKS) {
		err = v5_attr_stored(at, true, list, sizeof(list), &got);
		if (!err)
			err = v5_attr_blocks(at->ch->sb, list,
			    got / sizeof(*list) - 1, value, want);
	} else {
		err = v5_attr_stored(at, false, value, want, &got);
	}
	if (err)
		return err;
	return advfs5_crc32c(value, want) == crc ? 0 : -EUCLEAN;
}

/* The length of the value, or an error. Without a buffer only the length. */
static int v5_attr_get(struct inode *inode, int space, const char *name,
    void *buffer, size_t size)
{
	size_t len = strlen(name);
	struct v5_attrs at;
	int err, ret = 0;

	down_read(&V5_I(inode)->attr_sem);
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
	up_read(&V5_I(inode)->attr_sem);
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
	.set	= advfs_v5_xattr_set,
};

static const struct xattr_handler v5_xattr_trusted = {
	.prefix	= XATTR_TRUSTED_PREFIX,
	.flags	= ADVFS5_ATTR_TRUSTED,
	.get	= v5_xattr_get,
	.set	= advfs_v5_xattr_set,
};

static const struct xattr_handler v5_xattr_security = {
	.prefix	= XATTR_SECURITY_PREFIX,
	.flags	= ADVFS5_ATTR_SECURITY,
	.get	= v5_xattr_get,
	.set	= advfs_v5_xattr_set,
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

	down_read(&V5_I(inode)->attr_sem);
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
	up_read(&V5_I(inode)->attr_sem);
	kfree(at.ch);
	return err == -ENODATA ? used : err;
}

/* Where attributes are, one after the other */
struct v5_places {
	struct v5_place {
		u64	at, len;	/* bytes */
		u32	flags;
		u32	vd;		/* bytes of different volumes are not
					 * neighbours */
	} *p;
	u32 nr, room;
};

static int v5_add_place(struct v5_places *pl, u32 vd, u64 at, u64 len, u32 flags)
{
	struct v5_place *p = pl->nr ? &pl->p[pl->nr - 1] : NULL;

	if (p && p->vd == vd && p->at + p->len == at && p->flags == flags) {
		p->len += len;
		return 0;
	}
	if (pl->nr == pl->room) {
		pl->room = max(2 * pl->room, 16U);
		p = kvrealloc(pl->p, array_size(pl->room, sizeof(*p)), GFP_KERNEL);
		if (!p)
			return -ENOMEM;
		pl->p = p;
	}
	pl->p[pl->nr++] = (struct v5_place){ .at = at, .len = len,
		.flags = flags, .vd = vd };
	return 0;
}

/* The cells that have something of an attribute */
static int v5_attr_cells(struct inode *inode, struct v5_places *pl)
{
	struct v5_inode *vi = V5_I(inode);
	struct v5_chain *ch = v5_chain_open(inode->i_sb, vi->set, vi->file,
	    inode->i_generation, vi->cell);
	uint64_t addr, at;
	uint32_t vd;
	int err;

	if (!ch)
		return -ENOMEM;
	for (;;) {
		addr = ch->next;
		err = v5_chain_next(ch);
		if (err)
			break;
		if (!advfs5_cellrec_find(&ch->c, ADVFS5_CR_ATTR) &&
		    !advfs5_cellrec_find(&ch->c, ADVFS5_CR_ATTR_MORE))
			continue;
		err = advfs_v5_cell_place(inode->i_sb, addr, &vd, &at);
		if (!err)
			err = v5_add_place(pl, vd, at, sizeof(ch->c),
			    FIEMAP_EXTENT_DATA_INLINE);
		if (err)
			break;
	}
	kfree(ch);
	return err == -ENODATA ? 0 : err;
}

/* The blocks of values that are not in cells */
static int v5_attr_places(struct inode *inode, struct v5_places *pl)
{
	const uint8_t bits = inode->i_blkbits;
	advfs5_extent_t *list;
	struct advfs5_extent x;
	struct v5_attrs at;
	uint64_t done;
	uint32_t got, i;
	int err;

	list = kmalloc_array(V5_ATTR_LIST, sizeof(*list), GFP_KERNEL);
	if (!list)
		return -ENOMEM;
	err = v5_attrs_open(inode, &at);
	while (!err) {
		err = v5_attrs_next(&at);
		if (err || !(ADVFS_R16(at.a->flags) & ADVFS5_ATTR_BLKS))
			continue;
		err = v5_attr_stored(&at, true, list,
		    V5_ATTR_LIST * sizeof(*list), &got);
		for (i = 0, done = 0; !err && i + 1 < got / sizeof(*list); i++) {
			if (!advfs5_extent_get(&list[i],
			    ADVFS_R64(list[i + 1].off), 1U << bits, &x) || !x.vd ||
			    x.unwritten || x.off != done ||
			    !advfs_v5_has_blks(V5_SB(inode->i_sb), &x))
				err = -EUCLEAN;
			else
				err = v5_add_place(pl, x.vd, x.blk << bits,
				    x.len << bits, 0);
			done += x.len;
		}
	}
	kfree(at.ch);
	kfree(list);
	return err == -ENODATA ? 0 : err;
}

/* FIEMAP_FLAG_XATTR. The offset of a piece is what comes before it. */
int advfs_v5_attr_fiemap(struct inode *inode, struct fiemap_extent_info *info,
    u64 start, u64 len)
{
	struct v5_places pl = {};
	u64 off = 0;
	u32 i;
	int err;

	if (advfs_v5_down(inode->i_sb))
		return -EIO;
	info->fi_flags &= ~FIEMAP_FLAG_XATTR;
	err = fiemap_prep(inode, info, start, &len, 0);
	if (err)
		return err;
	/* The memory of the caller can be a file of ours, so nothing is
	 * written there with the lock */
	down_read(&V5_I(inode)->attr_sem);
	err = v5_attr_cells(inode, &pl);
	if (!err)
		err = v5_attr_places(inode, &pl);
	up_read(&V5_I(inode)->attr_sem);
	for (i = 0; !err && i < pl.nr && off < start + len; i++) {
		if (off + pl.p[i].len > start)
			err = fiemap_fill_next_extent(info, off, pl.p[i].at,
			    pl.p[i].len, pl.p[i].flags |
			    (i + 1 == pl.nr ? FIEMAP_EXTENT_LAST : 0));
		off += pl.p[i].len;
	}
	kvfree(pl.p);
	if (err == -EUCLEAN)
		advfs_corrupt(inode->i_sb, "file %llu of %s has damaged attributes\n",
		    V5_I(inode)->file, V5_I(inode)->set->name);
	/* 1 is the end of the caller's array */
	return min(err, 0);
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
	do {
		size = v5_attr_get(inode, space, "", NULL, 0);
		if (size == -ENODATA || !size)
			return NULL;
		if (size < 0)
			return ERR_PTR(size);
		value = kvmalloc(size, GFP_KERNEL);
		if (!value)
			return ERR_PTR(-ENOMEM);
		size = v5_attr_get(inode, space, "", value, size);
		if (size >= 0)
			break;
		/* Somebody has changed it just now, or an error */
		kvfree(value);
		value = NULL;
	} while (size == -ERANGE);
	if (size == -ENODATA)
		return NULL;
	acl = size < 0 ? ERR_PTR(size) :
	    posix_acl_from_xattr(&init_user_ns, value, size);
	kvfree(value);
	return acl;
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
	if (request_mask & STATX_DIOALIGN && S_ISREG(inode->i_mode) &&
	    !vi->tiny) {
		struct v5_sb *vs = V5_SB(inode->i_sb);
		uint32_t vd;
		int idx;

		/* What suits all volumes */
		stat->result_mask |= STATX_DIOALIGN;
		idx = srcu_read_lock(&vs->vol_srcu);
		for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
			const struct v5_vol *vol = advfs_v5_vol(vs, vd);
			struct block_device *bdev;

			if (!vol)
				continue;
			bdev = vol->bdev;
			stat->dio_mem_align = max(stat->dio_mem_align,
			    bdev_dma_alignment(bdev) + 1);
			stat->dio_offset_align = max(stat->dio_offset_align,
			    bdev_logical_block_size(bdev));
		}
		srcu_read_unlock(&vs->vol_srcu, idx);
	}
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
	fa->fsx_projid = V5_I(d_inode(dentry))->project;
	return 0;
}

int advfs_v5_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct inode *inode = file->f_mapping->host;
	int err = file_write_and_wait_range(file, start, end);

	if (!err)
		err = sync_inode_metadata(inode, 1);
	if (!err && V5_SB(inode->i_sb)->slots)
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
	if (!vs->slots)
		return -EROFS;
	if (mode != ADVFS_GOING_NOLOGFLUSH) {
		down_read(&sb->s_umount);
		sync_inodes_sb(sb);
		up_read(&sb->s_umount);
		advfs_log5_force(&vs->log);
	}
	WRITE_ONCE(vs->down, true);
	advfs_log5_shutdown(&vs->log);
	return 0;
}

static long v5_ioctl_defrag(struct file *file,
    struct advfs_defrag_info __user *uinfo)
{
	struct inode *inode = file_inode(file);
	struct advfs_defrag_info info;
	uint64_t end;
	int err;

	if (!(file->f_mode & FMODE_WRITE) && !capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(&info, uinfo, sizeof(info)))
		return -EFAULT;
	if (info.flags || !info.len || !S_ISREG(inode->i_mode))
		return -EINVAL;
	if (check_add_overflow(info.start, info.len, &end))
		end = U64_MAX;
	err = mnt_want_write_file(file);
	if (err)
		return err;
	err = advfs_v5_defrag(inode, info.start, end, &info.moved);
	mnt_drop_write_file(file);
	return copy_to_user(uinfo, &info, sizeof(info)) ? -EFAULT : err;
}

/* Offsets count the bytes of all volumes, one after the other */
static int v5_ioctl_trim(struct file *file, struct fstrim_range __user *arg)
{
	struct v5_sb *vs = V5_SB(file_inode(file)->i_sb);
	const uint32_t bits = advfs5_group_blks(vs->blk_size);
	uint64_t start, end, base = 0, trimmed = 0;
	struct fstrim_range range;
	bool any = false;
	uint32_t vd;
	int err;

	if (copy_from_user(&range, arg, sizeof(range)))
		return -EFAULT;
	if (!vs->slots)
		return -EROFS;
	if (range.len < vs->blk_size)
		return -EINVAL;
	start = (range.start >> vs->blk_bits) +
	    !!(range.start & (vs->blk_size - 1));
	if (check_add_overflow(range.start, range.len, &end))
		end = U64_MAX;
	end >>= vs->blk_bits;
	err = mnt_want_write_file(file);
	if (err)
		return err;
	/* Blocks that were freed not long ago are free for this too then */
	err = advfs_log5_reclaim(&vs->log);
	mnt_drop_write_file(file);
	for (vd = 1; vd <= ADVFS5_MAX_VD && !err; vd++) {
		struct v5_vol *vol = advfs_v5_vol(vs, vd);
		uint64_t from, to, least;

		if (!vol)
			continue;
		from = max(start, base) - base;
		to = min(end > base ? end - base : 0, vol->nblk);
		base += vol->nblk;
		if (!bdev_max_discard_sectors(vol->bdev))
			continue;
		any = true;
		least = max_t(uint64_t, range.minlen,
		    bdev_discard_granularity(vol->bdev));
		least = (least >> vs->blk_bits) + !!(least &
		    (vs->blk_size - 1));
		while (from < to && least <= bits && !err) {
			uint32_t first;
			const uint64_t area = div_u64_rem(from, bits, &first);

			if (fatal_signal_pending(current)) {
				err = -EINTR;
				break;
			}
			cond_resched();
			/* The whole device can take minutes, and a freeze
			 * need not wait for more than one area */
			err = mnt_want_write_file(file);
			if (err)
				break;
			err = advfs_v5_trim_area(file_inode(file)->i_sb, vol,
			    area, first, min_t(uint64_t, bits,
			    to - area * bits), least, &first, &trimmed);
			mnt_drop_write_file(file);
			from = area * bits + first;
		}
	}
	if (!err && !any)
		err = -EOPNOTSUPP;
	else if (!err && start >= base)
		err = -EINVAL;
	range.len = trimmed << vs->blk_bits;
	if (!err && copy_to_user(arg, &range, sizeof(range)))
		err = -EFAULT;
	return err;
}

static long v5_ioctl_volume(struct file *file, unsigned int cmd,
    struct advfs_volume_info __user *arg)
{
	struct super_block *sb = file_inode(file)->i_sb;
	struct v5_sb *vs = V5_SB(sb);
	struct advfs_volume_info info;
	bool cancel;
	int err;

	if (copy_from_user(&info, arg, sizeof(info)))
		return -EFAULT;
	cancel = cmd == ADVFS_IOC_REMOVE_VOLUME &&
	    info.flags == ADVFS_VOLUME_CANCEL;
	if ((info.flags && !cancel) || info.vd_index > ADVFS5_MAX_VD)
		return -EINVAL;
	info.path[sizeof(info.path) - 1] = '\0';
	/* In the same order as fstrim, which lets a freeze in between */
	err = mutex_lock_killable(&vs->vols_lock);
	if (err)
		return err;
	err = mnt_want_write_file(file);
	if (!err) {
		if (!vs->slots)
			err = -EROFS;
		else if (cmd == ADVFS_IOC_ADD_VOLUME)
			err = advfs_v5_add_volume(sb, info.path, info.vd_index);
		else if (cancel)
			err = advfs_v5_cancel_removal(sb, info.vd_index);
		else
			err = advfs_v5_remove_volume(sb, info.vd_index);
		mnt_drop_write_file(file);
	}
	mutex_unlock(&vs->vols_lock);
	return err;
}

/* Does not wait for a volume that is added or removed meanwhile */
static long v5_ioctl_volume_stat(struct super_block *sb,
    struct advfs_volume_stat __user *arg)
{
	struct v5_sb *vs = V5_SB(sb);
	struct advfs_volume_stat *s;
	const struct v5_vol *vol = NULL;
	uint32_t vd;
	int idx, err = 0;

	BUILD_BUG_ON(ADVFS_VOLUME_IN_USE != ADVFS5_VOL_IN_USE ||
	    ADVFS_VOLUME_ADDING != ADVFS5_VOL_ADDING ||
	    ADVFS_VOLUME_REMOVING != ADVFS5_VOL_REMOVING);
	if (get_user(vd, &arg->vd_index))
		return -EFAULT;
	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	idx = srcu_read_lock(&vs->vol_srcu);
	for (vd = max(vd, 1U); vd <= ADVFS5_MAX_VD && !vol; vd++)
		vol = advfs_v5_vol(vs, vd);
	if (vol) {
		s->vd_index = vol->vd;
		s->state = READ_ONCE(vol->state);
		s->size = vol->nblk << vs->blk_bits;
		s->free = (uint64_t)max(atomic64_read(&vol->free), 0) <<
		    vs->blk_bits;
		s->member = vol->member;
		if (vol->file)
			strscpy(s->path, vol->path);
	}
	srcu_read_unlock(&vs->vol_srcu, idx);
	if (!vol)
		err = -ENOENT;
	else if (copy_to_user(arg, s, sizeof(*s)))
		err = -EFAULT;
	kfree(s);
	return err;
}

static long v5_ioctl_features(struct file *file,
    struct advfs_features __user *arg)
{
	struct super_block *sb = file_inode(file)->i_sb;
	struct v5_sb *vs = V5_SB(sb);
	struct advfs_features f;
	int err = 0;

	if (copy_from_user(&f, arg, sizeof(f)))
		return -EFAULT;
	if (memchr_inv(f.spare, 0, sizeof(f.spare)))
		return -EINVAL;
	if (f.incompat || f.ro_compat || f.log_incompat) {
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if ((f.incompat & ~ADVFS5_INCOMPAT_KNOWN) ||
		    (f.ro_compat & ~ADVFS5_RO_COMPAT_KNOWN) ||
		    (f.log_incompat & ~ADVFS5_LOG_INCOMPAT_KNOWN))
			return -EOPNOTSUPP;
		/* In the same order as v5_ioctl_volume() */
		err = mutex_lock_killable(&vs->vols_lock);
		if (err)
			return err;
		err = mnt_want_write_file(file);
		if (!err) {
			if (!vs->slots)
				err = -EROFS;
			else if (advfs_v5_shut_down(sb))
				err = -EIO;
			else
				err = advfs_v5_add_features(sb, &f);
			mnt_drop_write_file(file);
		}
		mutex_unlock(&vs->vols_lock);
		if (err)
			return err;
	}
	f = (struct advfs_features){
		.incompat = READ_ONCE(vs->features.incompat),
		.ro_compat = READ_ONCE(vs->features.ro_compat),
		.log_incompat = READ_ONCE(vs->features.log_incompat),
		.known_incompat = ADVFS5_INCOMPAT_KNOWN,
		.known_ro_compat = ADVFS5_RO_COMPAT_KNOWN,
		.known_log_incompat = ADVFS5_LOG_INCOMPAT_KNOWN };
	return copy_to_user(arg, &f, sizeof(f)) ? -EFAULT : 0;
}

static long v5_ioctl_get_label(struct super_block *sb, char __user *arg)
{
	char label[FSLABEL_MAX];
	int err;

	if (advfs_v5_shut_down(sb))
		return -EIO;
	err = advfs_v5_get_label(sb, label, sizeof(label));
	if (!err && copy_to_user(arg, label, sizeof(label)))
		err = -EFAULT;
	return err;
}

static long v5_ioctl_set_label(struct file *file, const char __user *arg)
{
	/* One more than there is room for, to see that it is too long */
	char label[sizeof_field(advfs5_fs_t, name) + 1] = {};
	int err;

	if (copy_from_user(label, arg, sizeof(label) - 1))
		return -EFAULT;
	err = mnt_want_write_file(file);
	if (err)
		return err;
	err = advfs_v5_set_label(file_inode(file)->i_sb, label);
	mnt_drop_write_file(file);
	return err;
}

long advfs_v5_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct mutex *vols_lock = &V5_SB(file_inode(file)->i_sb)->vols_lock;
	int err;

	switch (cmd) {
	case FS_IOC_GETFSLABEL:
		return v5_ioctl_get_label(file_inode(file)->i_sb,
		    (char __user *)arg);
	case FS_IOC_SETFSLABEL:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		return v5_ioctl_set_label(file, (const char __user *)arg);
	case FS_IOC_GETFSMAP:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		err = mutex_lock_killable(vols_lock);
		if (err)
			return err;
		err = advfs_v5_getfsmap(file_inode(file)->i_sb,
		    (struct fsmap_head __user *)arg);
		mutex_unlock(vols_lock);
		return err;
	case ADVFS_IOC_DEFRAG:
		return v5_ioctl_defrag(file,
		    (struct advfs_defrag_info __user *)arg);
	case FITRIM:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		/* No volume goes away meanwhile */
		err = mutex_lock_killable(vols_lock);
		if (err)
			return err;
		err = v5_ioctl_trim(file, (struct fstrim_range __user *)arg);
		mutex_unlock(vols_lock);
		return err;
	case ADVFS_IOC_ADD_VOLUME:
	case ADVFS_IOC_REMOVE_VOLUME:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		return v5_ioctl_volume(file, cmd,
		    (struct advfs_volume_info __user *)arg);
	case ADVFS_IOC_VOLUME_STAT:
		return v5_ioctl_volume_stat(file_inode(file)->i_sb,
		    (struct advfs_volume_stat __user *)arg);
	case ADVFS_IOC_FEATURES:
		return v5_ioctl_features(file,
		    (struct advfs_features __user *)arg);
	case ADVFS_IOC_GOINGDOWN:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		return v5_going_down(file_inode(file)->i_sb,
		    (__u32 __user *)arg);
	}
	return -ENOTTY;
}

static const struct inode_operations v5_fast_symlink_iops = {
	.setattr	= advfs_v5_setattr,
	.getattr	= advfs_v5_getattr,
	.listxattr	= advfs_v5_listxattr,
	.get_link	= simple_get_link,
	.fileattr_get	= advfs_v5_fileattr_get,
	.fileattr_set	= advfs_v5_fileattr_set,
};

static const struct inode_operations v5_symlink_iops = {
	.setattr	= advfs_v5_setattr,
	.getattr	= advfs_v5_getattr,
	.listxattr	= advfs_v5_listxattr,
	.get_link	= page_get_link,
	.fileattr_get	= advfs_v5_fileattr_get,
	.fileattr_set	= advfs_v5_fileattr_set,
};

static const struct inode_operations v5_special_iops = {
	.setattr	= advfs_v5_setattr,
	.getattr	= advfs_v5_getattr,
	.listxattr	= advfs_v5_listxattr,
	.get_inode_acl	= advfs_v5_get_acl,
	.set_acl	= advfs_v5_set_acl,
	.fileattr_get	= advfs_v5_fileattr_get,
	.fileattr_set	= advfs_v5_fileattr_set,
};

/* The VFS checks these */
void advfs_v5_show_flags(struct inode *inode)
{
	const uint32_t f = V5_I(inode)->flags;

	inode_set_flags(inode, (f & ADVFS5_FL_APPEND ? S_APPEND : 0) |
	    (f & ADVFS5_FL_IMMUTABLE ? S_IMMUTABLE : 0) |
	    (f & ADVFS5_FL_SYNC ? S_SYNC : 0) |
	    (f & ADVFS5_FL_NOATIME ? S_NOATIME : 0) |
	    (f & ADVFS5_FL_DIRSYNC ? S_DIRSYNC : 0),
	    S_APPEND | S_IMMUTABLE | S_SYNC | S_NOATIME | S_DIRSYNC);
}

bool advfs_v5_fill_file(struct inode *inode, const advfs5_file_t *f)
{
	struct v5_inode *vi = V5_I(inode);
	struct v5_sb *vs = V5_SB(inode->i_sb);
	uint32_t major = ADVFS_R32(f->major), minor = ADVFS_R32(f->minor);
	uint64_t size = ADVFS_R64(f->size);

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
	vi->project = ADVFS_R32(f->project);
	advfs_v5_show_flags(inode);
	inode->i_blkbits = min(vs->blk_bits, PAGE_SHIFT);
	inode->i_mapping->a_ops = &advfs_v5_aops;

	switch (inode->i_mode & S_IFMT) {
	case S_IFREG:
		inode->i_op = &advfs_v5_file_iops;
		inode->i_fop = &advfs_v5_file_fops;
		vi->disk_size = size;
		advfs_v5_init_data(inode);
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
			if (!err)
				err = advfs_v5_names_init(vi, &ch->c);
		}
		if (!err)
			err = v5_add_tiny(inode, &ch->c, &got);
		if (err)
			break;
	}
	kfree(ch);
	if (err != -ENODATA)
		return err;
	/* All of the contents, or none of them for a hole. A deletion can have
	 * begun with the cells. */
	if (vi->tiny && got != i_size_read(inode) && inode->i_nlink)
		return -EUCLEAN;
	advfs_v5_set_link(inode);
	if (S_ISLNK(inode->i_mode) && !vi->tiny && !vi->map.list &&
	    !vi->map.height && inode->i_nlink)
		return -EUCLEAN;
	if (!acl)
		cache_no_acl(inode);
	return 0;
}

/* What identifies an inode in the cache of the VFS. */
struct v5_key {
	struct v5_set	*set;
	uint64_t	file;
	uint64_t	cell;	/* not compared, for a new inode */
};

static int v5_iget_test(struct inode *inode, void *data)
{
	const struct v5_key *key = data;

	return V5_I(inode)->file == key->file && V5_I(inode)->set == key->set;
}

static int v5_iget_set(struct inode *inode, void *data)
{
	const struct v5_key *key = data;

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

/* Not with insert_inode_locked4(): iget5_locked() gives NULL for an inode from there
 * until unlock_new_inode(), as if there was no memory. This way it waits. Who fails
 * after this has to take the inode out of the cache before unlock_new_inode(). */
int advfs_v5_insert(struct inode *inode)
{
	struct v5_inode *vi = V5_I(inode);
	struct v5_key key = { .set = vi->set, .file = vi->file };
	struct inode *old = inode_insert5(inode, v5_hash(vi->set, vi->file),
	    v5_iget_test, NULL, &key);

	if (old == inode)
		return 0;
	iput(old);
	return -EBUSY;
}

/* Where the number of a file comes from. A name cannot go away meanwhile, as its
 * folder is locked, and the list of unfinished work is only read by a mount. */
enum v5_from { V5_NAME, V5_WORK, V5_HANDLE };

/* Is there still a file with this number? */
static int v5_look(struct super_block *sb, struct v5_key *key, uint32_t reuse,
    bool any_reuse, uint32_t *now)
{
	int err = advfs_v5_file_lookup(sb, &key->set->dir,
	    ADVFS5_DIRECTORY_FILE(key->set->num), key->set->reuse, key->file,
	    &key->cell, now);

	return !err && !any_reuse && *now != reuse ? -ENOENT : err;
}

static struct inode *v5_iget(struct super_block *sb, struct v5_set *set,
    uint64_t file, uint32_t reuse, bool any_reuse, enum v5_from from)
{
	struct v5_key key = { .set = set, .file = file };
	const unsigned int moved = smp_load_acquire(&V5_SB(sb)->moved);
	struct inode *inode;
	uint32_t now;
	int err;

	err = v5_look(sb, &key, reuse, any_reuse, &now);
	if (err)
		return ERR_PTR(err);
	if (from == V5_HANDLE) {
		inode = ilookup5(sb, v5_hash(set, file), v5_iget_test, &key);
		if (inode)
			return inode;
		/* A new file is in the cache before its transaction ends */
		down_write(&V5_SB(sb)->txn_sem);
		up_write(&V5_SB(sb)->txn_sem);
	}
	inode = iget5_locked(sb, v5_hash(set, file), v5_iget_test, v5_iget_set,
	    &key);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!advfs_inode_is_new(inode))
		return inode;
	/* It can have been deleted while this waited for the end of the old
	 * inode, or its cells have got another place. From here on nobody can do
	 * that. */
	err = from == V5_HANDLE || READ_ONCE(V5_SB(sb)->moved) != moved ?
	    v5_look(sb, &key, reuse, any_reuse, &now) : 0;
	V5_I(inode)->cell = key.cell;
	inode->i_generation = now;
	if (!err)
		err = v5_fill_inode(inode);
	if (!err && !inode->i_nlink && from != V5_WORK) {
		/* Its deletion belongs to the next mount, not to the end of
		 * this use */
		V5_I(inode)->read_only = true;
		err = from == V5_HANDLE ? -ENOENT : -EUCLEAN;
	}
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
	V5_I(inode)->gone = !inode->i_nlink;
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
	struct inode *inode = v5_iget(sb, set, file, reuse, any_reuse, V5_NAME);

	/* One that was in memory already */
	if (!IS_ERR(inode) && !inode->i_nlink) {
		advfs_corrupt(sb, "file %llu of %s has a name, but no links\n",
		    file, set->name);
		iput(inode);
		return ERR_PTR(-EUCLEAN);
	}
	return inode;
}

/* One in the list of unfinished work */
struct inode *advfs_v5_iget_deleted(struct super_block *sb, struct v5_set *set,
    uint64_t file, uint32_t reuse)
{
	return v5_iget(sb, set, file, reuse, false, V5_WORK);
}

/* One from a file handle or a look at the directory of files, which can be gone. A file
 * without a name is one that somebody has open, or whose deletion goes on after a crash,
 * see v5_inode.gone. */
struct inode *advfs_v5_iget_handle(struct super_block *sb, struct v5_set *set,
    uint64_t file, uint32_t reuse)
{
	struct inode *inode;

	if (file < ADVFS5_FILE_FIRST && file != ADVFS5_FILE_ROOT)
		return ERR_PTR(-ESTALE);
	inode = v5_iget(sb, set, file, reuse, false, V5_HANDLE);
	if (inode == ERR_PTR(-ENOENT))
		return ERR_PTR(-ESTALE);
	/* Another file can have the number since the look at the directory */
	if (!IS_ERR(inode) && inode->i_generation != reuse) {
		iput(inode);
		return ERR_PTR(-ESTALE);
	}
	return inode;
}

struct inode *advfs_v5_alloc_inode(struct super_block *sb)
{
	struct v5_inode *vi = alloc_inode_sb(sb, v5_inode_cache, GFP_KERNEL);

	if (!vi)
		return NULL;
	memset(vi, 0, offsetof(struct v5_inode, vfs_inode));
	init_rwsem(&vi->map.sem);
	init_rwsem(&vi->attr_sem);
	INIT_WORK(&vi->ioend_work, advfs_v5_ioend_work);
	INIT_LIST_HEAD(&vi->ioends);
	spin_lock_init(&vi->ioend_lock);
	spin_lock_init(&vi->acc_lock);
	INIT_LIST_HEAD(&vi->acc_list);
	INIT_LIST_HEAD(&vi->dios);
	INIT_LIST_HEAD(&vi->ahead);
	mutex_init(&vi->index_lock);
	return &vi->vfs_inode;
}

/* A truncate has failed in the middle. If it cannot be finished now, nobody knows
 * about the old blocks behind the end when the file is used again. So nothing is
 * written any more, and the next mount finds it in the list of unfinished work. */
static void evict_uncut(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	int err = sb_rdonly(sb) ? -EROFS :
	    advfs_v5_truncate(inode, V5_I(inode)->disk_size, false);

	if (!err || advfs_v5_shut_down(sb))
		return;
	advfs_err(sb, "file %llu of %s cannot be truncated, error %d. Nothing is written any more, the next mount tries it again.\n",
	    V5_I(inode)->file, V5_I(inode)->set->name, err);
	advfs_log5_shutdown(&V5_SB(sb)->log);
}

void advfs_v5_evict_inode(struct inode *inode)
{
	struct v5_inode *vi = V5_I(inode);

	truncate_inode_pages_final(&inode->i_data);
	flush_work(&vi->ioend_work);
	advfs_v5_accept_drop(inode);
	/* Not a new one that is not on the disk */
	if ((!inode->i_nlink || vi->uncut) && !is_bad_inode(inode) &&
	    !vi->read_only && vi->file && V5_SB(inode->i_sb)->slots) {
		/* Not while the filesystem is frozen. After an emergency
		 * remount the next mount does it. */
		sb_start_intwrite(inode->i_sb);
		if (inode->i_nlink)
			evict_uncut(inode);
		/* A remount,rw goes on with the unfinished ones before the VFS
		 * has changed the flag */
		else if (!sb_rdonly(inode->i_sb) || vi->unfinished)
			advfs_v5_delete(inode);
		sb_end_intwrite(inode->i_sb);
	}
	/* This can be the reclaim of memory, which must not wait for the end of a
	 * freeze. If the file is deleted these blocks are gone, and so is its number:
	 * create() can wait for the end of this with the lock for transactions. */
	if (vi->ahead_end && inode->i_nlink &&
	    sb_start_intwrite_trylock(inode->i_sb)) {
		advfs_v5_cut_ahead(inode);
		sb_end_intwrite(inode->i_sb);
	}
	if (vi->ahead_end)
		advfs_v5_forget_ahead(inode);
	clear_inode(inode);
	advfs_v5_index_evict(inode);
	advfs_v5_map_free(&vi->map);
	kfree(vi->names);
	vi->names = NULL;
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
