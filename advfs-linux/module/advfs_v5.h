/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_v5.h -- filesystems of version 5 in the kernel
 *
 * As those of Tru64, they are a file system of their own: only the name, the
 * mount options and the opening of the devices are shared with the versions
 * before. advfs_v5_super.c has the mount, advfs_v5_meta.c reads blocks, maps and
 * cells, advfs_v5_inode.c has files and their attributes, advfs_v5_data.c the
 * contents of files, and advfs_v5_dir.c folders. advfs_v5_txn.c has the
 * transactions, advfs_v5_names.c what creates, renames and deletes files,
 * advfs_v5_attr.c what changes attributes, and advfs_v5_quota.c the use and the
 * limits of users and groups.
 *
 * A super block is for the filesystem with all its volumes. Every mount shows a
 * fileset, whose files have a device number of their own. The first one that is
 * mounted has that of the super block.
 */
#ifndef _ADVFS_V5_H
#define _ADVFS_V5_H

#include "advfs_internal.h"
#include "advfs_log5.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"
#include "advfs5_folder.h"
#include "advfs5_hdr.h"
#include "advfs5_map.h"
#include "advfs5_quota.h"
#include "advfs5_tree.h"
#include "advfs5_index.h"

/* Where the blocks of a file are: a list, a tree, or nowhere. Or the tree with the
 * index of a folder. */
struct v5_map {
	/* Held for a lookup, and while a transaction changes the blocks of the
	 * tree and what is here */
	struct rw_semaphore	sem;
	struct advfs5_blk_owner	owner;		/* of the blocks of the tree */
	advfs5_extent_t		*list;		/* with an end, or NULL */
	uint32_t		nr;		/* pieces in it */
	uint32_t		height;		/* of the tree, or 0 */
	uint64_t		root;
	unsigned int		gen;		/* another one after a change */
	bool			names;		/* this is an index */
	bool			here;		/* and the folder has it */
	uint8_t			state;		/* ADVFS5_INDEX_ */
	uint64_t		count;		/* names in it */
};

/* The index of a folder on the disk, or room for one. Others than map and wrong are
 * only used with the inode lock, for new names. */
#define V5_NAMES_ROOM	4U
struct v5_names {
	struct v5_map		map;
	bool			wrong;		/* not to be used */
	bool			no_room;	/* do not make it now */
	unsigned int		next;		/* in room */
	uint64_t		room[V5_NAMES_ROOM];	/* blocks that have lost a
							 * name */
	uint64_t		cur;		/* the one with the last new name */
	uint64_t		scan;		/* the last look was here */
};

struct v5_vol {
	struct file		*file;		/* NULL for the first one */
	struct block_device	*bdev;
	uint64_t		nblk;
	uint64_t		member;
	advfs5_hdr_t		hdr;		/* the newest copy */
	advfs5_hdr_t		first;		/* what the first place has */
	uint64_t		meta_blk, meta_copy;
	uint64_t		reserve;	/* blocks */
	atomic64_t		free;		/* blocks */
	uint32_t		vd;
	uint32_t		state;		/* ADVFS5_VOL_, changed in a
						 * transaction */
	struct list_head	old;		/* see old_vols of v5_sb */
	char			*path;
	struct buffer_head	*fixed;		/* the block with the fixed cells
						 * or its copy */
	struct v5_map		cells;		/* of the cell file */
	struct v5_map		summary;
	uint32_t		sum_levels;

	/* For writing. The numbers are only changed in transactions. */
	struct buffer_head	*fixed_copy;
	struct v5_map		bitmap;
	uint64_t		cell_blks;	/* size of the cell file */
	uint64_t		next_cell;	/* where to look in it */
	bool			cells_full;	/* nothing was free */
	uint64_t		next_blk;	/* where to look for free ones */
	struct mutex		busy_lock;
	struct xarray		busy;		/* freed blocks that the log
						 * needs, by area */
	uint64_t		nr_busy;
	uint64_t		idle;		/* an area that can be in busy with
						 * none */
};

/* USRQUOTA, GRPQUOTA and PRJQUOTA */
#define V5_QUOTAS	3

/* Of users, groups or projects. Transactions change it. */
enum v5_quota_state {
	V5_QUOTA_OFF,
	V5_QUOTA_COUNT,		/* files before ->next are counted */
	V5_QUOTA_ON,
};

struct v5_quota {
	enum v5_quota_state	state;
	uint64_t		next;
	uint64_t		cell;		/* of its file, or 0 */
	uint32_t		reuse;
	struct v5_map		map;
	struct advfs5_quota_grace grace;
	/* What transactions that run now add, for all ids together */
	atomic64_t		wish_files, wish_blks;
};

/* What a transaction adds to the use of an id */
struct v5_wish {
	struct v5_quota		*q;
	int64_t			files, blks;
	int64_t			told_files, told_blks;	/* to the others, see
							 * v5_quota */
	uint32_t		id;
};

struct v5_set {
	struct list_head	list;
	uint32_t		num;
	uint32_t		reuse;
	char			name[65];
	bool			read_only;
	bool			uncounted;	/* its files cannot even be
						 * deleted, as nobody would
						 * count that */
	bool			mounted;	/* its root was */
	dev_t			dev;
	atomic64_t		files;
	uint64_t		cell;		/* of the directory */
	struct v5_map		dir;		/* file directory */
	uint64_t		dir_blks;	/* its size */
	uint64_t		next_blk;	/* where to look in it */
	struct v5_quota		quota[V5_QUOTAS];
};

struct v5_sb {
	/* First, as the log takes it and the module has it in s_fs_info */
	struct advfs_sb_info	sbi;
	uint8_t			uuid[16];
	uint32_t		blk_size;
	uint32_t		blk_bits;
	uint32_t		vol_count;
	atomic64_t		reserve;	/* blocks of all volumes */
	struct v5_vol		*vol[ADVFS5_MAX_VD + 1];
	advfs5_hdr_t		hdr;		/* of volume 1 */
	struct {
		uint64_t	incompat, ro_compat, log_incompat;
	}			features;	/* Those that are used, as in hdr,
						 * for READ_ONCE() */
	struct advfs_log5	log;
	bool			log_open;
	bool			down;		/* no reads any more */
	bool			norecovery;
	bool			experimental;
	/* How many blocks can the maps of files need for data that is in the
	 * page cache, or on its way to the device? At most that. */
	atomic64_t		accepted;
	spinlock_t		acc_lock;
	struct list_head	acc_list;	/* the files with this data */
	struct srcu_struct	acc_srcu;	/* from setting blocks aside until
						 * the data is in the page cache */
	struct list_head	ahead;		/* those with blocks behind their
						 * end. Also with acc_lock. */
	struct mutex		ahead_lock;	/* one thread at a time tries to take
						 * them back */
	unsigned int		ahead_cuts;	/* how often that was done */
	spinlock_t		index_lock;	/* for the next ones */
	struct list_head	indexes;	/* of folders, in memory */
	uint32_t		index_count;	/* so many */
	atomic_long_t		index_names;	/* and the names in them */
	struct shrinker		*index_shrinker;
	struct mutex		flush_lock;	/* one thread writes it */
	/* The thread that turns quotas on has s_umount for a long time. If others
	 * need room, it writes the data for them. */
	bool			counting;
	bool			want_flush;
	unsigned int		count_flushes;	/* how often it did that */
	struct mutex		trim_lock;	/* before txn_sem */
	unsigned int		trims;		/* odd: some free blocks are
						 * busy because of that */
	bool			unknown;	/* records in fixed cells */
	bool			vols_adding;	/* the table has volumes that
						 * were not added after all */
	unsigned int		moved;		/* cells that have got another
						 * place because of that */
	struct srcu_struct	vol_srcu;	/* for looking at a volume without
						 * a transaction */
	struct mutex		vols_lock;	/* one change of the volumes at a
						 * time */
	struct list_head	old_vols;	/* Their devices are closed. As there
						 * is no lock for vol[], somebody
						 * can still look at them. */
	char			*volume_paths;	/* with lock */
	struct v5_map		set_dir;	/* directory of the filesets */
	uint64_t		set_blks;	/* its size */
	struct v5_map		work;		/* list of unfinished work */
	uint64_t		work_blks;	/* its size, for writing */

	struct mutex		lock;		/* for the next ones */
	struct list_head	sets;		/* those that were mounted */
	bool			free_known;
	atomic64_t		free;		/* blocks */

	struct rw_semaphore	txn_sem;	/* For writing: nobody else has a
						 * transaction */
	struct mutex		commit_lock;	/* one transaction at a time ends */
	struct v5_slots		*slots;		/* of transactions, NULL if it is
						 * read-only */
	struct v5_slots		*old_slots;	/* the same after a try to get
						 * writable that failed */
	bool			stopped;	/* after a remount,ro */
	struct workqueue_struct	*ioend_wq;	/* the same */

	/* Files whose truncate or deletion a crash has interrupted. Only finish_work
	 * uses the list, or who has stopped that. */
	struct list_head	unfinished;
	struct work_struct	finish_work;
	bool			finish_stop;
	uint32_t		finished;
};

/* A volume that can have blocks of files, or NULL */
static inline struct v5_vol *advfs_v5_vol(const struct v5_sb *vs, uint32_t vd)
{
	struct v5_vol *vol = READ_ONCE(vs->vol[vd]);

	/* What it has was set before */
	return vol && smp_load_acquire(&vol->state) != ADVFS5_VOL_ADDING ?
	    vol : NULL;
}

/* The same if it gets new blocks */
static inline struct v5_vol *advfs_v5_vol_in_use(const struct v5_sb *vs,
    uint32_t vd)
{
	struct v5_vol *vol = advfs_v5_vol(vs, vd);

	return vol && READ_ONCE(vol->state) == ADVFS5_VOL_IN_USE ? vol : NULL;
}

/* What is on the disk behind the end of a file, see v5_clean_tail() */
enum v5_tail {
	V5_TAIL_UNKNOWN = 0,
	V5_TAIL_CLEAN,			/* only zeros */
	V5_TAIL_DIRTY,			/* zeros could not be written, but the
					 * page cache can have some */
};

struct v5_inode {
	struct v5_set		*set;
	uint64_t		file;		/* number */
	uint64_t		cell;		/* address of its first cell */
	struct v5_map		map;
	void			*tiny;		/* contents that are in cells */
	struct timespec64	btime;
	uint32_t		flags;		/* ADVFS5_FL_ */
	uint32_t		project;
	bool			read_only;	/* has records that this module
						 * does not know */
	uint64_t		work;		/* without a name: its number
						 * in the list of unfinished
						 * work. Also if uncut is
						 * set. */
	bool			uncut;		/* has old blocks behind its
						 * end, which must go before
						 * it can grow */
	uint64_t		disk_size;	/* of a regular file, i_size
						 * after its data is written.
						 * Changed by transactions. */
	bool			unfinished;	/* is in the list for that */
	bool			gone;		/* a crash has interrupted its
						 * deletion, so nobody can open
						 * it */
	enum v5_tail		tail;
	struct rw_semaphore	attr_sem;	/* its cells after the first
						 * one, and all attributes */
	struct work_struct	ioend_work;	/* after writing */
	spinlock_t		ioend_lock;
	struct list_head	ioends;
	struct list_head	dios;		/* direct writes to unwritten
						 * blocks. With ioend_lock. */
	spinlock_t		acc_lock;	/* for the next ones. Taken
						 * before that of v5_sb. */
	unsigned int		acc_users;	/* writes under way */
	uint64_t		acc;		/* its part of accepted, for data
						 * in the page cache */
	uint64_t		acc_old;	/* the same, from before a flush of
						 * the filesystem began */
	uint64_t		acc_from, acc_end;	/* the last blocks */
	struct list_head	acc_list;	/* if one of them is not 0 */
	/* Blocks that the file has because it grows, with the inode lock: what is
	 * behind its end in there goes away when nobody writes any more */
	uint64_t		ahead_from, ahead_end;
	bool			ahead_kept;	/* not at each close */
	struct list_head	ahead;		/* if ahead_end is not 0 */
	uint64_t		room_blk;	/* a folder has no room before */
	struct mutex		index_lock;	/* for making the index */
	unsigned long		index_wait;	/* jiffies, or 0. None before
						 * that. */
	struct v5_index		*index;		/* of a large folder, in memory */
	struct v5_names		*names;		/* the same on the disk. Stays until
						 * the inode goes. */
	struct inode		vfs_inode;
};

static inline struct v5_sb *V5_SB(struct super_block *sb)
{
	return container_of(ADVFS_SB(sb), struct v5_sb, sbi);
}

/* Can folders have an index on the disk? */
static inline bool advfs_v5_has_index(const struct v5_sb *vs)
{
	return READ_ONCE(vs->features.ro_compat) & ADVFS5_RO_COMPAT_INDEX;
}

static inline struct v5_inode *V5_I(struct inode *inode)
{
	return container_of(inode, struct v5_inode, vfs_inode);
}

/* advfs_v5_meta.c */

/* Read or write a buffer from kvmalloc(), of at most 1 MiB */
int advfs_v5_copy_io(struct block_device *bdev, sector_t sector, void *buf,
    size_t len, enum req_op op);
/* A block of metadata. All checks were done when this returns it. */
struct buffer_head *advfs_v5_bread(struct super_block *sb, uint64_t addr,
    const struct advfs5_blk_owner *owner);

/* The block at owner->pos of a file with this map */
struct buffer_head *advfs_v5_map_bread(struct super_block *sb,
    struct v5_map *map, const struct advfs5_blk_owner *owner);

/* The piece with a block, or the hole. After the last piece there is a hole up to
 * the largest block that a file can have. */
bool advfs_v5_has_blks(const struct v5_sb *vs, const struct advfs5_extent *x);
int advfs_v5_lookup(struct super_block *sb, struct v5_map *map, uint64_t blk,
    struct advfs5_extent *x);

/* The map of a file from its first cell */
int advfs_v5_map_init(struct v5_map *map, const advfs5_cell_t *c);
void advfs_v5_map_free(struct v5_map *map);

/* The index of a folder from its first cell, if it has one */
struct v5_names *advfs_v5_names_new(const struct advfs5_cell_owner *owner);
int advfs_v5_names_init(struct v5_inode *vi, const advfs5_cell_t *c);

/* The block of the folder that the index has for a key, or all ones */
int advfs_v5_names_find(struct super_block *sb, struct v5_map *map, uint64_t key,
    uint64_t *blk);

/* Copy a cell. All checks were done if this succeeds. */
int advfs_v5_read_cell(struct super_block *sb, uint64_t addr,
    const struct advfs5_cell_owner *owner, advfs5_cell_t *c);

/* Where the cell of a file is on its volume, in bytes */
int advfs_v5_cell_place(struct super_block *sb, uint64_t addr,
    uint32_t *vd, uint64_t *at);

/* Which first cell and reuse counter does a number have in a file directory?
 * -ENOENT if there is no such file. */
int advfs_v5_file_lookup(struct super_block *sb, struct v5_map *dir,
    uint64_t dir_file, uint32_t dir_reuse, uint64_t file, uint64_t *cell,
    uint32_t *reuse);

/* A block that does not hold metadata with a header: the value of an attribute */
struct buffer_head *advfs_v5_bread_raw(struct super_block *sb, uint32_t vd,
    uint64_t blk);

/* advfs_v5_txn.c */
struct v5_txn;
struct txn_map;
typedef int (*advfs_v5_txn_fn)(struct v5_txn *t, void *arg);
typedef void (*advfs_v5_done_fn)(void *arg);

/* Run fn as a transaction, and then done. fn can run more than once. */
int advfs_v5_trim_area(struct super_block *sb, struct v5_vol *vol, uint64_t area,
    uint32_t first, uint32_t end, uint32_t least, uint32_t *next,
    uint64_t *done);
int advfs_v5_run(struct super_block *sb, advfs_v5_txn_fn fn,
    advfs_v5_done_fn done, void *arg);
int advfs_v5_run_beside(struct super_block *sb, advfs_v5_txn_fn fn,
    advfs_v5_done_fn done, void *arg);
int advfs_v5_txn_init(struct super_block *sb);
/* Everything gets to its place, and transactions fail until advfs_v5_go_on() */
int advfs_v5_stop(struct super_block *sb);
int advfs_v5_go_on(struct super_block *sb);
void advfs_v5_txn_retire(struct v5_sb *vs);
void advfs_v5_txn_exit(struct v5_sb *vs);

/*
 * For such a function. After an error these do nothing, and the transaction
 * keeps the error, so that only the result of the last one has to be looked at.
 * What they return stays valid until the end of the transaction.
 */
void advfs_v5_txn_keep_reserve(struct v5_txn *t);
void advfs_v5_txn_use_limits(struct v5_txn *t);
bool advfs_v5_txn_limits(const struct v5_txn *t);
bool advfs_v5_txn_beside(const struct v5_txn *t);
void advfs_v5_txn_grow_quota(struct v5_txn *t, struct v5_quota *q,
    uint64_t pos);
uint32_t advfs_v5_alloc(struct v5_txn *t, uint32_t *vd, uint64_t goal,
    uint32_t want, uint64_t *blk);
uint32_t advfs_v5_data_vol(const struct v5_sb *vs, uint64_t file, uint64_t part);
uint32_t advfs_v5_alloc_run(struct v5_txn *t, uint32_t vd, uint64_t goal,
    uint32_t want, uint32_t look, uint64_t *blk, uint32_t *found);
int advfs_v5_alloc_whole(struct v5_txn *t, uint32_t *vd, uint32_t want,
    uint64_t *blk);
uint32_t advfs_v5_alloc_data(struct v5_txn *t, uint32_t *vd, uint64_t goal,
    uint32_t want, uint32_t more, uint64_t *blk);
int advfs_v5_free(struct v5_txn *t, uint32_t vd, uint64_t blk, uint32_t len,
    bool meta);
int advfs_v5_txn_fail(struct v5_txn *t, int err);
int advfs_v5_txn_err(const struct v5_txn *t);
struct super_block *advfs_v5_txn_sb(const struct v5_txn *t);
bool advfs_v5_txn_half_full(const struct v5_txn *t);
void advfs_v5_txn_size(struct v5_txn *t, uint64_t *size, uint64_t new_size);
void advfs_v5_txn_share(struct v5_txn *t, struct v5_map *map,
    const struct advfs5_blk_owner *owner);
bool advfs_v5_txn_own_free(struct v5_txn *t, void *p, uint32_t len);
void advfs_v5_txn_not_free(struct v5_txn *t);
int advfs_v5_txn_lookup(struct v5_txn *t, struct v5_map *map, uint64_t blk,
    struct advfs5_extent *x);
uint32_t advfs_v5_txn_mark(const struct v5_txn *t);
void advfs_v5_txn_unused(struct v5_txn *t, uint32_t mark);
bool advfs_v5_txn_own_rest(struct v5_txn *t, void *p, uint32_t len);
bool advfs_v5_txn_alone(struct v5_txn *t);
int advfs_v5_txn_nothing(struct v5_txn *t);
struct v5_wish *advfs_v5_txn_wish(struct v5_txn *t, struct v5_quota *q,
    uint32_t id);
void *advfs_v5_txn_map_get(struct v5_txn *t, struct v5_map *map,
    const struct advfs5_blk_owner *owner);
const void *advfs_v5_txn_peek(struct v5_txn *t, struct v5_map *map,
    const struct advfs5_blk_owner *owner, struct buffer_head **bh);
void *advfs_v5_init_blk(struct v5_txn *t, uint64_t addr,
    const struct advfs5_blk_owner *owner);
advfs5_cell_t *advfs_v5_txn_cell(struct v5_txn *t, uint64_t addr,
    const struct advfs5_cell_owner *owner);
int advfs_v5_txn_read_cell(struct v5_txn *t, uint64_t addr,
    const struct advfs5_cell_owner *owner, advfs5_cell_t *c);
advfs5_cell_t *advfs_v5_new_cell(struct v5_txn *t,
    const struct advfs5_cell_owner *owner, uint32_t only, uint64_t *addr);
int advfs_v5_free_cell(struct v5_txn *t, uint64_t addr,
    const struct advfs5_cell_owner *owner);
int advfs_v5_new_num(struct v5_txn *t, struct v5_set *set, uint64_t *num,
    uint32_t *reuse, advfs5_filenum_t **entry);
int advfs_v5_free_num(struct v5_txn *t, struct v5_set *set, uint64_t num);
/* The entry of a number, to change it */
advfs5_filenum_t *advfs_v5_txn_num(struct v5_txn *t, struct v5_set *set,
    uint64_t num);

/* The map of a file, to change it */
struct txn_map *advfs_v5_txn_map(struct v5_txn *t, struct v5_map *map,
    uint64_t cell, const struct advfs5_cell_owner *owner);
int advfs_v5_map_set(struct txn_map *m, const struct advfs5_extent *x);
int advfs_v5_map_move(struct txn_map *m, struct advfs5_extent *x, uint64_t to);
int advfs_v5_map_cut(struct txn_map *m, uint64_t end,
    struct advfs5_extent *gone);
bool advfs_v5_map_last(struct txn_map *m, struct advfs5_extent *x);
int64_t advfs_v5_map_done(struct txn_map *m, int64_t blks);

/* For the index of a folder. advfs_v5_map_done() is called after each change, and there
 * can be more changes after it. */
int advfs_v5_names_add(struct txn_map *m, uint64_t hash, uint64_t blk);
int advfs_v5_names_remove(struct txn_map *m, uint64_t hash, uint64_t blk);
int advfs_v5_names_cut(struct txn_map *m, bool *more);
/* It is not kept up any more */
void advfs_v5_names_old(struct txn_map *m);
/* Has the cell of the folder room for its record? */
bool advfs_v5_names_room(struct txn_map *m);
bool advfs_v5_names_made(const struct v5_txn *t, const struct v5_map *map);
int advfs_v5_txn_map_forget(struct txn_map *m);
/* If it ends with -EUCLEAN, advfs_v5_run() tries once more */
void advfs_v5_txn_again(struct v5_txn *t);
void advfs_v5_txn_indexed(struct v5_txn *t, struct inode *dir);
void advfs_v5_txn_new_index(struct v5_txn *t, struct inode *dir);
int advfs_v5_map_move_tree(struct txn_map *m, uint32_t vd, uint64_t *pos,
    bool *moved);
int advfs_v5_txn_move_blk(struct v5_txn *t, uint64_t from, uint64_t to,
    const struct advfs5_blk_owner *owner);

/* The record in the first cell of a file, to change it, and what the inode has
 * for it. The file is new or gone, or has more or fewer blocks: this counts for
 * the fileset and the quotas. */
advfs5_file_t *advfs_v5_txn_file(struct v5_txn *t, struct inode *inode);
void advfs_v5_rec_from_inode(advfs5_file_t *f, struct inode *inode);
int advfs_v5_txn_count(struct v5_txn *t, struct inode *inode, int64_t files,
    int64_t blks);

/* For the log */
void advfs_v5_give(struct advfs_log5 *l, uint32_t vd, uint64_t blk,
    uint32_t count);
void advfs_v5_free_busy(struct v5_vol *vol);

static inline bool advfs_v5_shut_down(struct super_block *sb)
{
	return READ_ONCE(V5_SB(sb)->log.failed);
}

/* The device is gone, or somebody wants the files not to be used any more. After
 * an error of the journal they can still be read. */
static inline bool advfs_v5_down(struct super_block *sb)
{
	return READ_ONCE(V5_SB(sb)->down);
}

/* advfs_v5_super.c */
int advfs_v5_take_volume(struct super_block *sb, struct block_device *bdev,
    struct file *file, const char *name, const advfs5_hdr_t *h, uint32_t state);
void advfs_v5_use_volume(struct v5_sb *vs, struct v5_vol *vol);
int advfs_v5_load_volume(struct super_block *sb, uint32_t vd, advfs5_cell_t *c);
int advfs_v5_equal_fixed(struct super_block *sb, struct v5_vol *vol);
void advfs_v5_remove_path(struct v5_sb *vs, const char *path);
int advfs_v5_check_places(struct super_block *sb, struct v5_vol *vol);
int advfs_v5_add_features(struct super_block *sb, const struct advfs_features *f);
int advfs_v5_count_free(struct super_block *sb, uint32_t vd, uint64_t *free);
void advfs_v5_put_volume(struct super_block *sb, struct v5_vol *vol);
struct v5_set *advfs_v5_mounted_set(struct super_block *sb, uint32_t num,
    uint32_t reuse);
struct v5_set *advfs_v5_get_set(struct super_block *sb, uint64_t num);
int advfs_v5_next_num(struct super_block *sb, struct v5_map *dir,
    uint64_t dir_file, uint32_t dir_reuse, uint64_t blks, uint64_t last,
    uint64_t *num, uint64_t *cell, uint32_t *reuse);

/* advfs_v5_volume.c */
int advfs_v5_finish_volumes(struct super_block *sb);
int advfs_v5_add_volume(struct super_block *sb, const char *path, uint32_t vd);
int advfs_v5_remove_volume(struct super_block *sb, uint32_t vd);
int advfs_v5_cancel_removal(struct super_block *sb, uint32_t vd);
int advfs_v5_get_label(struct super_block *sb, char *name, size_t size);
int advfs_v5_set_label(struct super_block *sb, const char *name);

/* advfs_v5_move.c */
/* Everything that files and filesets have on this volume gets another place */
int advfs_v5_move_all(struct super_block *sb, uint32_t vd, uint64_t *kept);

/* advfs_v5_inode.c */
/* Take over the record of a file. False if it cannot be. */
bool advfs_v5_fill_file(struct inode *inode, const advfs5_file_t *f);
void advfs_v5_set_link(struct inode *inode);
/* A new file is one of those that advfs_v5_iget() finds */
int advfs_v5_insert(struct inode *inode);
int advfs_v5_fsync(struct file *file, loff_t start, loff_t end, int datasync);
long advfs_v5_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
struct inode *advfs_v5_iget(struct super_block *sb, struct v5_set *set,
    uint64_t file, uint32_t reuse, bool any_reuse);
struct inode *advfs_v5_iget_handle(struct super_block *sb, struct v5_set *set,
    uint64_t file, uint32_t reuse);
struct inode *advfs_v5_iget_deleted(struct super_block *sb, struct v5_set *set,
    uint64_t file, uint32_t reuse);
int advfs_v5_getattr(advfs_idmap_t *idmap, const struct path *path,
    struct kstat *stat, u32 request_mask, unsigned int flags);
ssize_t advfs_v5_listxattr(struct dentry *dentry, char *buffer, size_t size);
int advfs_v5_attr_fiemap(struct inode *inode, struct fiemap_extent_info *info,
    u64 start, u64 len);
struct posix_acl *advfs_v5_get_acl(struct inode *inode, int type, bool rcu);
int advfs_v5_fileattr_get(struct dentry *dentry, advfs_fileattr_t *fa);
void advfs_v5_show_flags(struct inode *inode);
int advfs_v5_fileattr_set(advfs_idmap_t *idmap, struct dentry *dentry,
    advfs_fileattr_t *fa);
struct inode *advfs_v5_alloc_inode(struct super_block *sb);
void advfs_v5_evict_inode(struct inode *inode);
void advfs_v5_free_inode(struct inode *inode);
extern const struct xattr_handler * const advfs_v5_xattr_handlers[];

/* advfs_v5_data.c */
/* Files can be written only with an iomap that notices when the blocks of a file
 * have changed while it copies the data */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
#define ADVFS_V5_WRITE	1
#else
#define ADVFS_V5_WRITE	0
#endif
extern const struct address_space_operations advfs_v5_aops;
extern const struct file_operations advfs_v5_file_fops;
extern const struct inode_operations advfs_v5_file_iops;
uint64_t advfs_v5_reserved(const struct v5_sb *vs);
void advfs_v5_accept_drop(struct inode *inode);
void advfs_v5_flush_data(struct super_block *sb);
/* The same. After no space or a limit, *dir is the folder whose new index was the
 * reason, or NULL. */
int advfs_v5_run_dir(struct super_block *sb, advfs_v5_txn_fn fn,
    advfs_v5_done_fn done, void *arg, bool beside, struct inode **dir);
int advfs_v5_run_flush(struct super_block *sb, advfs_v5_txn_fn fn,
    advfs_v5_done_fn done, void *arg, bool beside);
bool advfs_v5_flush_accepted(struct super_block *sb, unsigned int *tries);
void advfs_v5_forget_ahead(struct inode *inode);
void advfs_v5_cut_ahead(struct inode *inode);
bool advfs_v5_cut_all_ahead(struct super_block *sb, struct inode *like,
    bool wait);
void advfs_v5_init_data(struct inode *inode);
void advfs_v5_ioend_work(struct work_struct *work);
int advfs_v5_set_size(struct inode *inode, loff_t size);
int advfs_v5_may_change(struct inode *inode);

/* advfs_v5_defrag.c */
int advfs_v5_defrag(struct inode *inode, uint64_t pos, uint64_t end,
    uint64_t *moved);

/* advfs_v5_fsmap.c */
struct fsmap_head;
int advfs_v5_getfsmap(struct super_block *sb, struct fsmap_head __user *to);

/* advfs_v5_dir.c */
extern const struct file_operations advfs_v5_dir_fops;
extern const struct export_operations advfs_v5_export_ops;
struct advfs5_blk_owner advfs_v5_folder_owner(struct inode *dir, uint64_t blk);
struct dentry *advfs_v5_dir_lookup(struct inode *dir, struct dentry *dentry,
    unsigned int flags);

/* advfs_v5_index.c */
static inline bool advfs_v5_is_dots(const struct qstr *name)
{
	return name->len <= 2 && name->name[0] == '.' &&
	    name->name[name->len - 1] == '.';
}

struct v5_find {
	const struct qstr	*name;
	uint64_t		blk;		/* the answer */
	uint64_t		hash;
	uint32_t		pos;		/* of the next one with this hash */
	bool			disk;		/* the index on the disk is used */
};

int advfs_v5_index_make(struct inode *dir);
bool advfs_v5_index_good(struct inode *dir);
uint64_t advfs_v5_index_hash(struct inode *dir, const struct qstr *name);
void advfs_v5_find_begin(struct inode *dir, const struct qstr *name,
    struct v5_find *f);
bool advfs_v5_find_next(struct inode *dir, struct v5_find *f);
void advfs_v5_find_miss(struct inode *dir, struct v5_find *f, const void *data);
void advfs_v5_index_wrong(struct inode *dir, const char *why);
bool advfs_v5_index_room(struct inode *dir, uint32_t len, uint64_t *blk);
void advfs_v5_index_set_room(struct inode *dir, uint64_t blk, uint32_t len);
void advfs_v5_index_add(struct inode *dir, const struct qstr *name,
    uint64_t blk);
void advfs_v5_index_remove(struct inode *dir, uint64_t blk);
void advfs_v5_index_drop(struct inode *dir);
void advfs_v5_index_evict(struct inode *inode);
int advfs_v5_index_init(struct super_block *sb);
void advfs_v5_index_exit(struct super_block *sb);

/* advfs_v5_quota.c */
extern const struct quotactl_ops advfs_v5_quotactl_ops;
int advfs_v5_quota_load(struct super_block *sb, struct v5_set *set,
    uint32_t flags, advfs5_cell_t *c);
void advfs_v5_quota_show(struct super_block *sb, const struct v5_set *set);
void advfs_v5_quota_free(struct v5_set *set);
void advfs_v5_quota_statfs(struct inode *inode, struct kstatfs *buf);
int advfs_v5_quota_grow(struct super_block *sb, struct v5_quota *q,
    uint64_t pos, bool keep);
void advfs_v5_quota_book(struct v5_txn *t, const struct v5_wish *w);
int advfs_v5_quota_charge(struct v5_txn *t, struct inode *inode,
    int64_t files, int64_t blks);
int advfs_v5_quota_move(struct v5_txn *t, struct inode *inode, uint32_t uid,
    uint32_t gid, uint32_t project, uint64_t blks);

/* advfs_v5_attr.c */

/* An attribute to write */
struct v5_attr {
	struct v5_attr		*next;
	const char		*name;		/* without the prefix */
	const void		*value;		/* NULL removes it */
	uint32_t		size;
	uint8_t			name_len;
	uint8_t			space;		/* ADVFS5_ATTR_ */
	uint8_t			data[];		/* what the pointers can be
						 * to */
};

/* The blocks of the value of an attribute, to free them. The list can go on in
 * the next cells, and the last entry of each part ends where the next one
 * begins. */
struct v5_values {
	bool			open;
	advfs5_extent_t		last;
	uint64_t		blks;		/* that are free now */
};

int advfs_v5_add_attr(struct v5_txn *t, struct inode *inode,
    const struct v5_attr *attr);
int advfs_v5_free_values(struct v5_txn *t, struct v5_values *v,
    const advfs5_cell_t *c);
/* Free cells from the end of the chain, but never the first one. more is set if
 * another transaction has to go on. */
int advfs_v5_cut_cells(struct v5_txn *t, struct inode *inode, bool only_empty,
    bool *more);
int advfs_v5_move_values(struct v5_txn *t, struct inode *inode, uint32_t vd,
    bool *more);
/* Put the attributes of a new file into a list */
int advfs_v5_new_acl(struct v5_attr **list, struct posix_acl *acl, int type);
int advfs_v5_new_security(struct v5_attr **list, struct inode *inode,
    struct inode *dir, const struct qstr *name, bool *evm);
/* If evm was set: the file has its number now, and gets the checksum of EVM */
int advfs_v5_new_evm(struct inode *inode, struct inode *dir,
    const struct qstr *name);
void advfs_v5_free_attrs(struct v5_attr *list);
int advfs_v5_xattr_set(const struct xattr_handler *handler,
    advfs_idmap_t *idmap, struct dentry *dentry, struct inode *inode,
    const char *name, const void *value, size_t size, int flags);
int advfs_v5_acl_chmod(struct inode *inode, umode_t mode);
int advfs_v5_set_acl(advfs_idmap_t *idmap, struct dentry *dentry,
    struct posix_acl *acl, int type);

/* advfs_v5_names.c */

/* The record of a file, and what it is after the transaction */
struct v5_rec {
	struct inode		*inode;
	advfs5_file_t		*f;
	advfs5_file_t		after;
	bool			contents;	/* mtime has changed */
};

struct advfs5_cell_owner advfs_v5_file_owner(struct inode *inode);
bool advfs_v5_rec_get(struct v5_txn *t, struct v5_rec *r, struct inode *inode);
void advfs_v5_rec_time(struct v5_rec *r, struct timespec64 now, bool contents);
void advfs_v5_rec_done(struct v5_rec *r);
extern const struct inode_operations advfs_v5_dir_iops;
void advfs_v5_delete(struct inode *inode);
/* Free the blocks behind a new size, in as many transactions as it takes. The file
 * has the size after the first of them. With keep, the blocks behind it stay. */
int advfs_v5_truncate(struct inode *inode, uint64_t size, bool keep);
/* The truncates and deletions that a crash has interrupted. What takes longer goes on
 * in the background. */
int advfs_v5_finish_work(struct super_block *sb);
void advfs_v5_finish_init(struct v5_sb *vs);
void advfs_v5_finish_pause(struct v5_sb *vs);
void advfs_v5_finish_resume(struct v5_sb *vs);
void advfs_v5_finish_lost(struct inode *inode);
/* Nothing uses the files any more. The next mount does the rest. */
void advfs_v5_finish_drop(struct super_block *sb);
int advfs_v5_write_attrs(struct inode *inode);
int advfs_v5_setattr(advfs_idmap_t *idmap, struct dentry *dentry,
    struct iattr *attr);

/* May this file change, as far as the filesystem has a say in it? */
static inline bool advfs_v5_read_only(struct inode *inode)
{
	return V5_I(inode)->read_only || V5_I(inode)->set->read_only ||
	    !V5_SB(inode->i_sb)->slots;
}

#endif /* _ADVFS_V5_H */
