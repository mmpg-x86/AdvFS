/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_v5.h -- filesystems of version 5 in the kernel
 *
 * As those of Tru64, they are a file system of their own: only the name, the
 * mount options and the opening of the devices are shared with the versions
 * before. advfs_v5_super.c has the mount, advfs_v5_meta.c reads blocks, maps and
 * cells, advfs_v5_inode.c has files and their attributes, and advfs_v5_dir.c
 * folders.
 *
 * A super block is for the filesystem with all its volumes. Every mount shows a
 * fileset, whose files have a device number of their own.
 */
#ifndef _ADVFS_V5_H
#define _ADVFS_V5_H

#include "advfs_internal.h"
#include "advfs_log5.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"
#include "advfs5_folder.h"
#include "advfs5_hdr.h"
#include "advfs5_tree.h"

/* Where the blocks of a file are: a list, a tree, or nowhere */
struct v5_map {
	struct advfs5_blk_owner	owner;		/* of the blocks of the tree */
	advfs5_extent_t		*list;		/* with an end, or NULL */
	uint32_t		nr;		/* pieces in it */
	uint32_t		height;		/* of the tree, or 0 */
	uint64_t		root;
};

struct v5_vol {
	struct file		*file;		/* NULL for the first one */
	struct block_device	*bdev;
	uint64_t		nblk;
	uint64_t		member;
	uint64_t		meta_blk, meta_copy;
	uint64_t		reserve;	/* blocks */
	struct buffer_head	*fixed;		/* the block with the fixed cells
						 * or its copy */
	struct v5_map		cells;		/* of the cell file */
	struct v5_map		summary;
};

struct v5_set {
	struct list_head	list;
	uint32_t		num;
	uint32_t		reuse;
	char			name[65];
	dev_t			dev;
	uint64_t		files;
	struct v5_map		dir;		/* file directory */
};

struct v5_sb {
	/* First, as the log takes it and the module has it in s_fs_info */
	struct advfs_sb_info	sbi;
	uint8_t			uuid[16];
	uint32_t		blk_size;
	uint32_t		blk_bits;
	uint32_t		vol_count;
	struct v5_vol		*vol[ADVFS5_MAX_VD + 1];
	advfs5_hdr_t		hdr;		/* of volume 1 */
	struct advfs_log5	log;
	bool			log_open;
	bool			norecovery;
	char			*volume_paths;
	struct v5_map		set_dir;	/* directory of the filesets */
	uint64_t		set_blks;	/* its size */

	struct mutex		lock;		/* for what follows */
	struct list_head	sets;		/* those that were mounted */
	bool			free_known;
	uint64_t		free;		/* blocks */
};

struct v5_inode {
	struct v5_set		*set;
	uint64_t		file;		/* number */
	uint64_t		cell;		/* address of its first cell */
	struct v5_map		map;
	void			*tiny;		/* contents that are in cells */
	struct timespec64	btime;
	uint32_t		flags;		/* ADVFS5_FL_ */
	struct inode		vfs_inode;
};

static inline struct v5_sb *V5_SB(struct super_block *sb)
{
	return container_of(ADVFS_SB(sb), struct v5_sb, sbi);
}

static inline struct v5_inode *V5_I(struct inode *inode)
{
	return container_of(inode, struct v5_inode, vfs_inode);
}

/* advfs_v5_meta.c */

/* A block of metadata. All checks were done when this returns it. */
struct buffer_head *advfs_v5_bread(struct super_block *sb, uint64_t addr,
    const struct advfs5_blk_owner *owner);

/* The block at owner->pos of a file with this map */
struct buffer_head *advfs_v5_map_bread(struct super_block *sb,
    const struct v5_map *map, const struct advfs5_blk_owner *owner);

/* The piece with a block, or the hole. After the last piece there is a hole up to
 * the largest block that a file can have. */
bool advfs_v5_has_blks(const struct v5_sb *vs, const struct advfs5_extent *x);
int advfs_v5_lookup(struct super_block *sb, const struct v5_map *map,
    uint64_t blk, struct advfs5_extent *x);

/* The map of a file from its first cell */
int advfs_v5_map_init(struct v5_map *map, const advfs5_cell_t *c);
void advfs_v5_map_free(struct v5_map *map);

/* Copy a cell. All checks were done if this succeeds. */
int advfs_v5_read_cell(struct super_block *sb, uint64_t addr,
    const struct advfs5_cell_owner *owner, advfs5_cell_t *c);

/* Which first cell and reuse counter does a number have in a file directory?
 * -ENOENT if there is no such file. */
int advfs_v5_file_lookup(struct super_block *sb, const struct v5_map *dir,
    uint64_t dir_file, uint32_t dir_reuse, uint64_t file, uint64_t *cell,
    uint32_t *reuse);

/* A block that does not hold metadata with a header: the value of an attribute */
struct buffer_head *advfs_v5_bread_raw(struct super_block *sb, uint32_t vd,
    uint64_t blk);

/* advfs_v5_inode.c */
struct inode *advfs_v5_iget(struct super_block *sb, struct v5_set *set,
    uint64_t file, uint32_t reuse, bool any_reuse);
int advfs_v5_getattr(advfs_idmap_t *idmap, const struct path *path,
    struct kstat *stat, u32 request_mask, unsigned int flags);
ssize_t advfs_v5_listxattr(struct dentry *dentry, char *buffer, size_t size);
struct posix_acl *advfs_v5_get_acl(struct inode *inode, int type, bool rcu);
int advfs_v5_fileattr_get(struct dentry *dentry, advfs_fileattr_t *fa);
struct inode *advfs_v5_alloc_inode(struct super_block *sb);
void advfs_v5_evict_inode(struct inode *inode);
void advfs_v5_free_inode(struct inode *inode);
extern const struct xattr_handler * const advfs_v5_xattr_handlers[];

/* advfs_v5_dir.c */
extern const struct file_operations advfs_v5_dir_fops;
extern const struct inode_operations advfs_v5_dir_iops;

#endif /* _ADVFS_V5_H */
