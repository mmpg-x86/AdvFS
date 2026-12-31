/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_internal.h -- shared declarations for the advfs kernel module.
 *
 * Includes advfs_sb_info, advfs_inode_info, and forward declarations
 * for functions shared across translation units.
 *
 * advfs-linux/module/ and lib/kernel/ follow Linux kernel coding style,
 * NOT KNF (KNF is for NetBSD advfs-bsd/module/ only).
 */

#ifndef _ADVFS_INTERNAL_H_
#define _ADVFS_INTERNAL_H_

#include <linux/fs.h>
#include <linux/fileattr.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 0, 0)
#include <linux/fserror.h>
#endif
#include <linux/slab.h>
#include <linux/rcupdate.h>
#include <linux/buffer_head.h>
#include <linux/module.h>
#include <linux/blkdev.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/rbtree.h>
#include <linux/posix_acl_xattr.h>
#include <linux/quotaops.h>

/* ADVFS_KERNEL is set via Kbuild ccflags-y */
#include "advfs/advfs_compat.h"
#include "advfs/advfs_units.h"
#include "advfs/ods.h"
#include "advfs/ods_endian.h"
#include "advfs/ods_validate.h"
#include "advfs/ods_extent.h"
#include "advfs/ods_dir.h"
#include "advfs/ods_log.h"
#include "advfs/advfs_io.h"
#include "advfs/advfs_errno.h"
#include "advfs_bmt.h"
#include "advfs_extents.h"
#include "advfs5_hdr.h"
#include <linux/ioctl.h>
#include <linux/iomap.h>
#include "advfs_unwritten.h"

/* 7.4 made the idmap argument of the inode operations const */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
typedef const struct mnt_idmap advfs_idmap_t;
#else
typedef struct mnt_idmap advfs_idmap_t;
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
typedef struct file_kattr advfs_fileattr_t;
#else
typedef struct fileattr advfs_fileattr_t;
#endif

/* ------------------------------------------------------------------ */
/* Volume management ioctls (DP-4.0 §10, Phase 4.3)                  */
/* ------------------------------------------------------------------ */

#define ADVFS_IOC_MAGIC		'A'

struct advfs_volume_info {
	char		path[256];	/* device path for add */
	uint32_t	vd_index;	/* volume index (0 = auto for add) */
	uint32_t	flags;		/* ADVFS_VOLUME_ */
};

/* To remove a volume: do not go on with an earlier removal, keep it. Version 5 only. */
#define ADVFS_VOLUME_CANCEL	1U

struct advfs_balance_info {
	uint32_t	flags;		/* reserved, must be 0 */
};

#define ADVFS_IOC_ADD_VOLUME	_IOW(ADVFS_IOC_MAGIC, 1, struct advfs_volume_info)
#define ADVFS_IOC_REMOVE_VOLUME	_IOW(ADVFS_IOC_MAGIC, 2, struct advfs_volume_info)
#define ADVFS_IOC_BALANCE	_IOW(ADVFS_IOC_MAGIC, 3, struct advfs_balance_info)

/* For an open file. Extents that have no hole between them are put together
 * as far as there is free space for it. All of an extent is copied, also if
 * the range has only a part of it. */
struct advfs_defrag_info {
	uint64_t	start;		/* bytes */
	uint64_t	len;		/* U64_MAX for all of the file */
	uint64_t	moved;		/* returned: bytes that were copied */
	uint64_t	flags;		/* reserved, must be 0 */
};

#define ADVFS_IOC_DEFRAG	_IOWR(ADVFS_IOC_MAGIC, 4, struct advfs_defrag_info)

/* To list the volumes: the first one with this number or a higher one. ENOENT if
 * there is none. While a volume is removed, its free space gets larger until all of it
 * is free, and then it is not in the list any more. Version 5 only. */
struct advfs_volume_stat {
	uint32_t	vd_index;	/* 0 for the first volume, returned */
	uint32_t	state;		/* the rest is returned: ADVFS_VOLUME_ */
	uint64_t	size;		/* bytes */
	uint64_t	free;		/* bytes */
	uint64_t	member;		/* as in the table of volumes */
	uint64_t	spare[4];	/* 0 */
	char		path[256];	/* empty for the one that was mounted */
};

#define ADVFS_VOLUME_IN_USE	1U
#define ADVFS_VOLUME_ADDING	2U
#define ADVFS_VOLUME_REMOVING	3U	/* also after a removal that was
					 * interrupted by the end of the mount */

#define ADVFS_IOC_VOLUME_STAT	_IOWR(ADVFS_IOC_MAGIC, 5, struct advfs_volume_stat)

/*
 * Turn on features of the filesystem, on all of its volumes, for which one needs
 * CAP_SYS_ADMIN. Nothing turns them off again. A module that does not know one of
 * them refuses the filesystem (incompat), only reads it (ro_compat), or refuses it if
 * the journal has to be replayed (log_incompat). With 0 for all, anybody sees which
 * are on. EOPNOTSUPP if this module does not know one. After another error some
 * volumes can have them already, and the next try or the next mount does the rest.
 * Version 5 only.
 */
struct advfs_features {
	uint64_t	incompat;	/* to turn on, returned: what is on */
	uint64_t	ro_compat;
	uint64_t	log_incompat;
	uint64_t	known_incompat;	/* returned: what this module knows */
	uint64_t	known_ro_compat;
	uint64_t	known_log_incompat;
	uint64_t	spare[2];	/* 0 */
};

#define ADVFS_IOC_FEATURES	_IOWR(ADVFS_IOC_MAGIC, 6, struct advfs_features)

/* The number and the modes are those of XFS_IOC_GOINGDOWN */
#define ADVFS_IOC_GOINGDOWN	_IOR('X', 125, __u32)
#define ADVFS_GOING_DEFAULT	0	/* write everything first */
#define ADVFS_GOING_LOGFLUSH	1	/* only the log */
#define ADVFS_GOING_NOLOGFLUSH	2	/* nothing */

/* ------------------------------------------------------------------ */
/* Logging                                                            */
/*                                                                    */
/* pr_fmt adds "advfs (%s): " prefix with device name.                */
/* advfs_info/warn/err/debug pass sb->s_id as the first arg.          */
/* For module-level messages (no sb), use printk directly.            */
/* ------------------------------------------------------------------ */

#undef pr_fmt
#define pr_fmt(fmt) "advfs (%s): " fmt

#define advfs_info(sb, fmt, ...) \
	pr_info(fmt, (sb)->s_id, ##__VA_ARGS__)
#define advfs_warn(sb, fmt, ...) \
	pr_warn(fmt, (sb)->s_id, ##__VA_ARGS__)
#define advfs_err(sb, fmt, ...) \
	pr_err(fmt, (sb)->s_id, ##__VA_ARGS__)
#define advfs_debug(sb, fmt, ...) \
	pr_debug(fmt, (sb)->s_id, ##__VA_ARGS__)

/* Tell those who watch the file system with fanotify. Before the mount is
 * complete nobody can. */
static inline void advfs_report_error(struct super_block *sb, int error)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 0, 0)
	if (sb->s_flags & SB_BORN)
		fserror_report_metadata(sb, error, GFP_ATOMIC);
#endif
}

/* Only reports corruption, the caller handles the goto/return. A user can come
 * across the same damage again and again. */
#define advfs_corrupt(sb, fmt, ...) do { \
	pr_err_ratelimited("corrupt: " fmt, (sb)->s_id, ##__VA_ARGS__); \
	advfs_report_error(sb, -EUCLEAN); \
} while (0)

/* ------------------------------------------------------------------ */
/* Assertions (review P0: no BUG_ON, ever)                            */
/* ------------------------------------------------------------------ */

/* Internal logic errors (programmer bugs): warn, don't crash */
#define ADVFS_ASSERT(x) WARN_ON_ONCE(!(x))

/* ------------------------------------------------------------------ */
/* ADVFS_E_* → -errno translation                                    */
/* ------------------------------------------------------------------ */

static inline int advfs_err_to_errno(int advfs_err)
{
	switch (advfs_err) {
	case ADVFS_E_OK:           return 0;
	case ADVFS_E_IO:           return -EIO;
	case ADVFS_E_NOMEM:        return -ENOMEM;
	case ADVFS_E_NOENT:        return -ENOENT;
	case ADVFS_E_BAD_MAGIC:    return -EUCLEAN;
	case ADVFS_E_BAD_VERSION:  return -EINVAL;
	case ADVFS_E_BAD_CHECKSUM: return -EUCLEAN;
	case ADVFS_E_CORRUPT:      return -EUCLEAN;
	case ADVFS_E_LEGACY_IMAGE: return -EINVAL;
	default:                   return -EIO;
	}
}

/* ------------------------------------------------------------------ */
/* Chain depth limit (CLAUDE.md rule #7, review m1)                   */
/* ------------------------------------------------------------------ */

#define ADVFS_MAX_CHAIN_DEPTH	10000

/* ------------------------------------------------------------------ */
/* advfs_kern_ctx -- embedded in advfs_volume                         */
/* ------------------------------------------------------------------ */

struct advfs_kern_ctx {
	struct super_block *sb;
	struct block_device *bdev;	/* per-volume block device */
	errseq_t wb_err;	/* errors of its page cache before the mount */
};

/* lib/kernel/advfs_io_kern.c */
struct advfs_sb_info;
struct buffer_head *advfs_bread(struct advfs_sb_info *sbi,
    struct block_device *bdev, sector_t blk);
void advfs_io_kern_init(advfs_io_ops_t *io, struct advfs_kern_ctx *kc,
    struct super_block *sb, struct block_device *bdev);

/* ------------------------------------------------------------------ */
/* FTX transaction engine types (must precede advfs_sb_info)          */
/* ------------------------------------------------------------------ */

#define FTX_MX_NEST		6
#define FTX_MAX_SLOTS		32
#define FTX_MAX_PINS		16	/* worst-case merged buffers:
				 * 16 pins × 8K merged + 2×4K bh per
				 * pin × 32 slots ≈ 8 MiB total.
				 * Acceptable for server workloads;
				 * revisit if FTX_MAX_SLOTS grows. */
#define FTX_MAX_RECORDS		32
#define FTX_NILH		NULL

typedef int (*advfs_ftx_redo_fn)(struct super_block *sb,
    const void *rec, uint32_t len);
typedef int (*advfs_ftx_undo_fn)(struct super_block *sb,
    const void *rec, uint32_t len);
typedef void (*advfs_ftx_rootdone_fn)(struct super_block *sb,
    const void *rec, uint32_t len);

struct advfs_ftx_agent {
	uint32_t		agent_id;
	const char	       *name;
	advfs_ftx_redo_fn	redo_fn;
	advfs_ftx_undo_fn	undo_fn;
	advfs_ftx_rootdone_fn	rootdone_fn;
};

#define ADVFS_FTX_MAX_AGENTS	156

struct advfs_ftx_rec {
	uint32_t	agent_id;
	uint32_t	level;
	void	       *redo_data;
	uint32_t	redo_len;
};

struct advfs_ftx_pin {
	struct buffer_head *bh;
	struct buffer_head *bh2;	/* second half when ADVFS_PGSZ > ADVFS_BH_SIZE */
	uint8_t		   *merged;	/* 8K kmalloc'd buffer for both halves */
	uint64_t	disk_offset;
	bool		dirty;
};

struct advfs_ftx_handle;	/* forward decl for slot ref */

struct advfs_ftx_slot {
	uint32_t		slot_id;
	uint32_t		txn_id;
	bool			active;
	uint32_t		cur_level;
	uint32_t		open_children;
	struct advfs_ftx_pin	pins[FTX_MAX_PINS];
	uint32_t		nr_pins;
	struct advfs_ftx_rec	records[FTX_MAX_RECORDS];
	uint32_t		nr_records;
	void		       *rootdone_data;
	uint32_t		rootdone_len;
	uint32_t		rootdone_agent_id;
	unsigned int		nofs_flags;	/* memalloc_nofs_save() */
	bool			meta_counted;	/* advfs_meta_account() */
};

struct advfs_ftx_handle {
	struct advfs_ftx_slot  *slot;
	uint32_t		level;
	uint32_t		agent_id;
	bool			done;
};

struct advfs_ftx_state {
	/* Held from the start of a root transaction to its end. A
	 * transaction changes private copies of the pages it pins and
	 * puts them back as a whole when it commits, so two of them on
	 * one page would each undo what the other did. Taken after
	 * i_rwsem and xt_lock, before every other lock of the module.
	 * Whoever holds it must not start another root transaction, drop
	 * the last reference to an inode, or copy to or from user space. */
	struct mutex		txn_lock;
	struct mutex		ftx_lock;
	struct advfs_ftx_slot	slots[FTX_MAX_SLOTS];
	uint32_t		next_txn_id;
	struct advfs_ftx_agent	agents[ADVFS_FTX_MAX_AGENTS];
	bool			initialized;
};

/* ------------------------------------------------------------------ */
/* Per-volume data structures (DP-4.0 §4)                             */
/* ------------------------------------------------------------------ */

#define ADVFS_MAX_VDI		256	/* max Virtual Disk Index per domain (Tru64 terminology) */

/* Volumes for which there is room in the member table: the page also has the
 * old magic number at MSFS_MAGIC_OFFSET. The table in memory has as many
 * slots, so that it never moves. */
#define ADVFS_MAX_SAFE_VDI \
	((MSFS_MAGIC_OFFSET - ADVFS_VOL_MEMBER_TBL_OFF) / \
	sizeof(advfs_vol_member_t))

enum advfs_vd_state {
	ADVFS_VDS_UNUSED   = 0,	/* slot empty */
	ADVFS_VDS_ACTIVE   = 1,	/* normal operation */
	ADVFS_VDS_MISSING  = 2,	/* not found at mount (future degraded) */
	ADVFS_VDS_DRAINING = 3,	/* migration in progress (Phase 4.3) */
	ADVFS_VDS_REMOVING = 4,	/* drain complete, removal pending */
	ADVFS_VDS_ADDING   = 5,	/* slot reserved, add in progress */
};

/*
 * The number of a block, in AdvFS pages from the start of its volume. The
 * volumes that there are today store it with 32 bits.
 */
typedef u64 advfs_blk_t;

/*
 * The number of a page in a file. Like pgoff_t it has the size of a machine
 * word, so that the end of an extent map can move while others read it. A file
 * cannot be longer than the page cache can count.
 */
typedef unsigned long advfs_fob_t;
#define ADVFS_FOB_END	(~(advfs_fob_t)0)	/* behind all pages */

/*
 * The BMT of a volume or the tag directory: a file without an inode that only
 * gets longer. The lock of the file (bmt_alloc_lock, tagdir_lock) protects
 * the counters.
 */
struct advfs_meta_file {
	struct advfs_xt_map __rcu *map;
	uint32_t		pages;
	uint32_t		scanned;	/* nfree is about the pages
						 * before this one */
	uint32_t		nfree;		/* free mcells or tags */
	uint32_t		hint;		/* pages before this one have
						 * nothing free */
	bool			damaged;	/* cannot grow */
	bool			partial;	/* the end is missing */
};

struct advfs_volume {
	uint32_t		vd_index;	/* 1-based, matches on-disk */
	enum advfs_vd_state	state;

	/* Block device.
	 * S1 (review): vols[0].bdev = sb->s_bdev, never NULL.
	 * bdev_file is NULL for the control volume (VFS owns it).
	 * Q5 (review): kernel 6.12 uses bdev_file_open_by_path. */
	struct file	       *bdev_file;
	struct block_device    *bdev;

	/* Per-volume I/O context */
	advfs_io_ops_t		io;
	struct advfs_kern_ctx	kern_ctx;

	/* Per-volume SBM allocator */
	struct mutex		sbm_lock;
	struct rb_root		sbm_tree;	/* by size */
	struct rb_root		sbm_addr_tree;	/* by address */
	advfs_blk_t		sbm_blk;	/* first block of the SBM */
	uint32_t		sbm_pg_count;
	uint32_t		stg_cluster;	/* 512B blocks per SBM bit */
	uint64_t		vd_blk_cnt;	/* formatted size in pages, 0 = unknown */
	uint64_t		total_clusters;
	atomic64_t		free_clusters;	/* R6: atomic for lockless read */
	atomic64_t		freeing;	/* free once a commit is on
						 * disk, on journal.freed */
	uint64_t		trimming;	/* a piece of a run with that
						 * many pages is out of the
						 * tree */
	unsigned int		trim_seq;	/* counts the pieces put back */
	wait_queue_head_t	trim_wait;

	/* Per-volume BMT */
	struct advfs_meta_file	bmt;
	struct mutex		bmt_alloc_lock;

	/* Per-volume RBMT */
	advfs_blk_t		rbmt_blk;
};

/* ------------------------------------------------------------------ */
/* advfs_sb_info -- per-superblock private data                       */
/* ------------------------------------------------------------------ */

/* Mount options stored in fs_context */
struct advfs_mount_opts {
	char *volume_paths;		/* colon-separated: "/dev/sdb1:/dev/sdc1" */
	char *all_paths;		/* the same from all options volumes=, */
#define ADVFS_ALL_PATHS_MAX	SZ_64K	/* with less than so many bytes */
	char *fileset;			/* of a Tru64 domain */
	bool norecovery;		/* leave the log alone */
	int  discard;			/* -1: not given */
	unsigned int quota;		/* QTYPE_MASK_USR, _GRP */
	bool quota_set;
	bool filled;			/* advfs_fill_super() was called */
	int	format;			/* what the user says it is, 0: nothing */
	bool experimental;		/* Tru64 volumes of version 1 */
};

struct advfs_sb_info {
	struct super_block     *sb;		/* back-pointer set in fill_super */

	/* Domain-level identity */
	advfs_tag_t		root_tag;
	uint32_t		ods_version;

	/* The size of a block, in which files and the allocator count, and of
	 * a buffer, which cannot be larger than a page of memory */
	unsigned int		blk_bits;
	unsigned int		bh_bits;

	/* Volume table — dynamically allocated, sized to max_vd_index.
	 * Indexed by vdIndex-1. Allocated via kvcalloc after reading
	 * domain root. UNUSED slots have state == ADVFS_VDS_UNUSED. */
	uint32_t		vd_count;	/* expected MOUNTED volumes (from disk) */
	uint32_t		max_vd_index;	/* highest valid vdIndex (loop bound) */
	uint32_t		vols_alloc;	/* allocated slots in vols[] */
	struct advfs_volume    *vols;

	/* Designated volumes */
	uint32_t		log_vd;		/* vdIndex of FTX log volume */
	uint32_t		tagdir_vd;	/* vdIndex of tag dir volume */

	/* Domain-level locks.
	 * domain_lock: brief hold for state transitions (ACTIVE→DRAINING).
	 * volume_ops_mutex: serializes volume management ioctls (add,
	 * remove, balance) — prevents concurrent adds claiming same slot,
	 * concurrent balances ping-ponging extents, etc. */
	struct mutex		domain_lock;
	struct mutex		volume_ops_mutex;

	/* The device of no volume is closed. Outside log_lock. */
	struct rw_semaphore	bdev_sem;

	/* Tag directory (on designated volume) */
	struct advfs_meta_file	tagdir;
	struct mutex		tagdir_lock;	/* protects tag dir pages */
	struct mutex		grow_lock;	/* one BMT or tag directory
						 * grows at a time */

	/* Pre-allocated scratch buffer for lib/ BMT calls (8 KiB).
	 * Must be used under scratch_lock. GFP_KERNEL at fill_super,
	 * GFP_NOFS not needed since allocation is at mount time. */
	struct mutex		scratch_lock;
	advfs_bmt_page_t       *scratch_buf;

	/* Phase 2.3b: Physical journal (write-ahead log) */
	struct advfs_journal {
		advfs_blk_t	log_blk;	/* log start */
		uint32_t	log_pg_count;	/* total log pages */
		uint32_t	next_lsn;	/* next LSN to assign */
		uint32_t	tail_pg;	/* next log page to write */
		uint32_t	used_pgs;	/* pages from the start of the
						 * ring that can have a record,
						 * 0: it is marked clean */
		uint32_t	commit_lsn;	/* LSN of the last commit record */
		uint32_t	stable_lsn;	/* commits up to this LSN have
						 * all their pages on disk */
		uint32_t	disk_stable_lsn; /* what the last commit
						 * record on disk says */
		uint32_t	dir_lsn;	/* last commit with names */
		struct mutex	log_lock;	/* DP-2.L level 3: serializes log */

		/* Commits that are only in memory, see advfs_log.c */
		advfs_log_pg_t	**batch;
		uint32_t	batch_pages;
		uint32_t	batch_stable;	/* what its last commit record
						 * says */
		uint32_t	groups;		/* advfs_log_group_begin() */
		wait_queue_head_t group_wait;	/* until there are none */
		struct buffer_head **held;	/* changed by the batch */
		uint32_t	nr_held;
		struct list_head freed;		/* advfs_run, blocks freed by
						 * the batch */
		struct delayed_work batch_work;
		struct list_head giving;	/* like freed, but the batch
						 * is on disk. For
						 * give_work, with the
						 * discard option. */
		struct work_struct give_work;

		bool		active;		/* true if journal initialized */
		bool		unused;		/* there never was a record */
		bool		restart;	/* old records have higher LSNs
						 * than new ones will have */
		bool		failed;		/* a commit may be on disk without
						 * its pages in memory */
	}			journal;
	bool			norecovery;	/* mount option */
	bool			discard;	/* mount option */
	atomic_t		map_need;	/* sum of that of all files,
						 * for advfs_vol_reserve() */
	unsigned int		quota;		/* mount options, as
						 * QTYPE_MASK_* */
	bool			orphans;	/* files without links can be
						 * left: the next mount has to
						 * look for them */
	unsigned int		dio_mem_align;	/* for statx */
	unsigned int		dio_offset_align;
	/* Sizes of atomic writes that all volumes can do, no larger than a
	 * block of AdvFS: only that is in one piece. atomic_max is 0 if there
	 * is a volume that has none. Like dio_mem_align. */
	unsigned int		atomic_min;
	unsigned int		atomic_max;
	unsigned int		shutdown;	/* until the next mount, nothing
						 * is read or written */

	/* Phase 3.1a: FTX transaction engine */
	struct advfs_ftx_state	ftx;

	/* I/O statistics */
	atomic64_t		stat_kern_reads;
	atomic64_t		stat_io_errors;
};

/* Volume accessors */
static inline struct advfs_volume *advfs_vol1(struct advfs_sb_info *sbi)
{
	return &sbi->vols[0];
}

static inline struct advfs_volume *
advfs_extent_volume(struct advfs_sb_info *sbi, uint32_t vd_index)
{
	enum advfs_vd_state st;

	if (vd_index == 0 || vd_index > ADVFS_MAX_VDI ||
	    vd_index > sbi->max_vd_index)
		return NULL;
	st = READ_ONCE(sbi->vols[vd_index - 1].state);
	/* ACTIVE, DRAINING, REMOVING all have valid I/O state.
	 * UNUSED/MISSING lack a bdev; ADDING has bdev but vol->io
	 * is not yet initialized — admitting it causes NULL deref
	 * in iomap_begin and recovery callbacks (R2-6). */
	if (st == ADVFS_VDS_UNUSED || st == ADVFS_VDS_MISSING ||
	    st == ADVFS_VDS_ADDING)
		return NULL;
	return &sbi->vols[vd_index - 1];
}

/* The volume of a log record. NULL without an error: it was taken out of the
 * domain later on, and what the record says about it does not matter. That
 * all members are there was checked before the replay. */
static inline struct advfs_volume *
advfs_redo_volume(struct advfs_sb_info *sbi, uint32_t vd_index, int *err)
{
	struct advfs_volume *vol = advfs_extent_volume(sbi, vd_index);

	*err = vol || (vd_index > 1 && vd_index <= ADVFS_MAX_SAFE_VDI) ?
	    0 : -EUCLEAN;
	return vol;
}

/* After a change of the domain root */
static inline void advfs_domain_root_seal(advfs_domain_root_t *dr)
{
	dr->crc32c = ADVFS_W32(advfs_crc32c(dr,
	    offsetof(advfs_domain_root_t, crc32c)));
}

/* Convenience accessors for designated volumes (centralized for
 * Phase 4.2 routing — change sbi->log_vd / tagdir_vd to reroute). */
static inline struct advfs_volume *
advfs_log_vol(struct advfs_sb_info *sbi)
{
	struct advfs_volume *vol = advfs_extent_volume(sbi, sbi->log_vd);

	WARN_ON_ONCE(!vol);	/* log_vd misconfigured — corrupt or Phase 4.2 bug */
	return vol ? vol : advfs_vol1(sbi);
}

static inline struct advfs_volume *
advfs_tagdir_vol(struct advfs_sb_info *sbi)
{
	struct advfs_volume *vol = advfs_extent_volume(sbi, sbi->tagdir_vd);

	WARN_ON_ONCE(!vol);	/* tagdir_vd misconfigured */
	return vol ? vol : advfs_vol1(sbi);
}

static inline struct advfs_sb_info *ADVFS_SB(struct super_block *sb)
{
	return sb->s_fs_info;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
#define ADVFS_ATOMIC_WRITES

static inline bool advfs_can_atomic_write(const struct advfs_sb_info *sbi)
{
	return READ_ONCE(sbi->atomic_min) <= READ_ONCE(sbi->atomic_max);
}
#endif

static inline bool advfs_is_shutdown(struct super_block *sb)
{
	return READ_ONCE(ADVFS_SB(sb)->shutdown);
}

/* ------------------------------------------------------------------ */
/* Block address conversion: AdvFS 8K pages → Linux sb blocks         */
/*                                                                    */
/* A buffer cannot be larger than a page of memory, so with 4 KB pages  */
/* an AdvFS page is two of them. sb->s_blocksize is the unit in which   */
/* files get blocks, ADVFS_PGSZ, as FIGETBSZ and FIBMAP report it.      */
/* ------------------------------------------------------------------ */

#define ADVFS_PGSHIFT	13	/* of ADVFS_PGSZ */
#define ADVFS_BH_SHIFT	(PAGE_SHIFT < ADVFS_PGSHIFT ? PAGE_SHIFT : ADVFS_PGSHIFT)
#define ADVFS_BH_SIZE	(1U << ADVFS_BH_SHIFT)

static inline sector_t advfs_blk_to_lin(advfs_blk_t advfs_blk)
{
	return (sector_t)advfs_blk * (ADVFS_PGSZ / ADVFS_BH_SIZE);
}

/*
 * The same for what files and the allocator count in. The size of these blocks
 * belongs to the file system. That of the metadata pages of versions 3 and 4,
 * ADVFS_PGSZ, is part of their format.
 */
static inline u64 advfs_to_blks(const struct advfs_sb_info *sbi, u64 bytes)
{
	return advfs_bytes_to_blks(bytes, sbi->blk_bits);
}

static inline u64 advfs_to_blks_up(const struct advfs_sb_info *sbi, u64 bytes)
{
	return advfs_bytes_to_blks_up(bytes, sbi->blk_bits);
}

static inline u64 advfs_to_bytes(const struct advfs_sb_info *sbi, u64 blks)
{
	return advfs_blks_to_bytes(blks, sbi->blk_bits);
}

static inline sector_t advfs_to_sectors(const struct advfs_sb_info *sbi,
    u64 blks)
{
	return advfs_blks_to_sectors(blks, sbi->blk_bits);
}

/* The blocks get new contents past the buffers that there can be for them */
static inline void advfs_clean_aliases(const struct advfs_sb_info *sbi,
    struct block_device *bdev, advfs_blk_t blk, u64 count)
{
	unsigned int shift = sbi->blk_bits - sbi->bh_bits;

	clean_bdev_aliases(bdev, blk << shift, count << shift);
}

/* Longest extent map a file can have: the mcell chain that stores it is
 * walked with the ADVFS_MAX_CHAIN_DEPTH limit. */
#define ADVFS_MAX_XTNTS \
	(ADVFS_BMT_XTNTS + ADVFS_BMT_XTRA_XTNTS * ADVFS_MAX_CHAIN_DEPTH)

/* In place of a block: not mapped, and a permanent hole. On disk these are
 * the last two numbers with 32 bits. */
#define ADVFS_BLK_NONE		(~(advfs_blk_t)0)
#define ADVFS_BLK_PERM_HOLE	(ADVFS_BLK_NONE - 1)

static inline bool advfs_blk_mapped(advfs_blk_t blk)
{
	return blk < ADVFS_BLK_PERM_HOLE;
}

#define ADVFS_FOB_DISK_MAX	U32_MAX

/* Can versions 3 and 4 store the number? A block that is none always fits. */
static inline bool advfs_blk_fits(advfs_blk_t blk)
{
	return !advfs_blk_mapped(blk) || blk < ADVFS_PERM_HOLE_START;
}

static inline bool advfs_fob_fits(advfs_fob_t fob)
{
	return fob <= ADVFS_FOB_DISK_MAX;
}

/*
 * Between a block number and how the volumes store it. The allocator has no
 * blocks that do not fit, see advfs_vol_blks(). Callers still look before
 * they change anything, as the rest of the number would be another block.
 */
static inline uint32_t advfs_blk_to_disk(advfs_blk_t blk)
{
	if (!advfs_blk_mapped(blk))
		return blk == ADVFS_BLK_NONE ? ADVFS_XTNT_TERM :
		    ADVFS_PERM_HOLE_START;
	WARN_ON_ONCE(!advfs_blk_fits(blk));
	return (uint32_t)blk;
}

/* The same for the pages of files. s_maxbytes keeps them below the limit. */
static inline uint32_t advfs_fob_to_disk(advfs_fob_t fob)
{
	WARN_ON_ONCE(!advfs_fob_fits(fob));
	return (uint32_t)fob;
}

static inline advfs_blk_t advfs_blk_from_disk(uint32_t blk)
{
	return blk == ADVFS_XTNT_TERM ? ADVFS_BLK_NONE :
	    blk == ADVFS_PERM_HOLE_START ? ADVFS_BLK_PERM_HOLE : blk;
}

/* ------------------------------------------------------------------ */
/* advfs_kern_extent_t — in-memory extent with embedded vdIndex        */
/*                                                                     */
/* On-disk, vdIndex lives in the mcell chain (BSR_XTNTS chainVdIndex). */
/* During fill_inode mcell chain walk, we flatten into per-extent       */
/* records. 24 bytes per extent vs 8 on-disk (DP-4.0-R2).             */
/* ------------------------------------------------------------------ */

typedef struct {
	advfs_blk_t	vdBlk;		/* starting volume-relative block */
	advfs_fob_t	bfPage;		/* starting file-relative page */
	uint32_t	vdIndex;	/* 1-based volume index */
} advfs_kern_extent_t;

/* 0 if all entries can be stored on disk, else -EOVERFLOW */
static inline int advfs_xtnts_fit(const advfs_kern_extent_t *e, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		if (!advfs_blk_fits(e[i].vdBlk) || !advfs_fob_fits(e[i].bfPage))
			return -EOVERFLOW;
	return 0;
}

/*
 * The extent map of a file: sorted by bfPage, starting at page 0, with holes
 * as entries of their own (vdBlk == ADVFS_BLK_NONE) and a last entry that
 * ends the last run. Readers get the entries and their number with one
 * pointer, so the two always belong together. A published map is replaced,
 * not changed, except that the end of its last run can move up.
 */
struct advfs_xt_map {
	struct rcu_head		rcu;
	uint32_t		count;
	advfs_kern_extent_t	e[] __counted_by(count);
};

/* The first entry behind page fob, map->count if there is none */
static inline uint32_t advfs_xt_behind(const struct advfs_xt_map *map,
    advfs_fob_t fob)
{
	uint32_t lo = 0, hi = map->count;

	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;

		if (READ_ONCE(map->e[mid].bfPage) > fob)
			hi = mid;
		else
			lo = mid + 1;
	}
	return lo;
}

/*
 * advfs_kern_extent_lookup — find extent covering logical page fob.
 *
 * Returns pointer to the matching entry (so caller can read vdIndex),
 * or NULL if fob is not mapped (hole or beyond EOF).
 */
static inline const advfs_kern_extent_t *
advfs_kern_extent_lookup(const struct advfs_xt_map *map, advfs_fob_t fob)
{
	uint32_t i;

	if (!map)
		return NULL;

	i = advfs_xt_behind(map, fob);
	if (i == 0 || i == map->count)
		return NULL;
	return advfs_blk_mapped(map->e[i - 1].vdBlk) ? &map->e[i - 1] : NULL;
}

/* advfs_inode_info                                                   */
/* ------------------------------------------------------------------ */

/* A mcell of a file: its volume and its place in that volume's BMT */
struct advfs_cell_ref {
	uint32_t		vd;
	advfs_mcell_id_t	id;
};

struct advfs_inode_info {
	advfs_tag_t          tag;
	advfs_mcell_id_t     primary_mcid;
	uint16_t             primary_vd;

	/* First BSR_XTRA_XTNTS mcell of the extent map, 0/0 when the map
	 * fits the primary mcell. Protected by xt_lock. */
	uint16_t             xtra_vd;
	advfs_mcell_id_t     xtra_mcid;
	/* First mcell of a chain that belongs to the file, but not to its map,
	 * as the primary mcell on disk has it. Protected by xt_lock. */
	struct advfs_cell_ref unused;

	/* Protected by xt_lock for writers, RCU for readers (writeback). */
	struct mutex         xt_lock;
	struct advfs_xt_map __rcu *xt;
	/* Changes when a mapped page loses its block. Read before xt. */
	unsigned int         xt_gen;
	/* Blocks of the map that the bitmap on disk does not have in use
	 * yet, see struct advfs_pending. Protected by xt_lock. */
	struct rb_root       pending;
	/* Mcells that it may take to write the map, 0 if it is on disk as it
	 * is. Protected by xt_lock. */
	uint32_t             map_need;
	/* So many entries of the map are at the start of the one on disk too,
	 * UINT_MAX if that is the same. Protected by xt_lock. */
	uint32_t             map_same;
	/* The map is as it was read, and has entries that a change of it leaves
	 * out or puts in, wherever that change is. Protected by xt_lock. */
	bool                 map_odd;
	/* No mcell of the map stays on a volume that is being emptied, also if
	 * it only has holes. Protected by xt_lock. */
	bool                 map_leaves;

	/* The block with the end of the file in it has zeros behind the end,
	 * on disk. Protected by the inode lock. */
	bool                 tail_clear;

	struct advfs_unwritten uw;
	/* Changes of the size to less. Protected by xt_lock. */
	unsigned int         size_cuts;
	/* The inode could not be stored last time. It is clean nevertheless.
	 * Changes under xt_lock. */
	bool                 unsaved;

	uint32_t             bsd_flags;	/* advfs_st_flags */

	/* The directory of the name it got last, 0 if that is not known. On
	 * disk it is 0 without links, which tells a file that was deleted
	 * from one with a damaged link count. */
	advfs_tag_t          dir_tag;

	/* Of a large directory, see advfs_dindex.c */
	struct mutex         dir_lock;
	struct advfs_dindex *dindex;
	unsigned long        dindex_retry;	/* it could not be made: jiffies when
						 * to try again, or 0 */

#ifdef CONFIG_QUOTA
	struct dquot __rcu  *i_dquot[MAXQUOTAS];
#endif

	/* The mcells with the extended attributes. Taken before the
	 * transaction, and never together with xt_lock. */
	struct rw_semaphore  xattr_sem;

	struct inode         vfs_inode;	/* MUST be last */
};

static inline struct advfs_inode_info *ADVFS_I(struct inode *inode)
{
	return container_of(inode, struct advfs_inode_info, vfs_inode);
}

static inline struct advfs_xt_map *advfs_xt_locked(struct advfs_inode_info *ii)
{
	return rcu_dereference_protected(ii->xt,
	    lockdep_is_held(&ii->xt_lock));
}

static inline bool advfs_cell_set(const struct advfs_cell_ref *c)
{
	return c->id.page != 0 || c->id.cell != 0;
}

/* advfs_log.c — Tru64-compatible operational log */

int advfs_log_init(struct advfs_sb_info *sbi);
int advfs_log_shutdown(struct advfs_sb_info *sbi);
int advfs_log_clear_torn(struct advfs_sb_info *sbi);
int advfs_log_forget(struct advfs_sb_info *sbi);
int advfs_log_sync(struct advfs_sb_info *sbi);
int advfs_log_sync_now(struct advfs_sb_info *sbi);
void advfs_log_group_begin(struct advfs_sb_info *sbi);
void advfs_log_group_end(struct advfs_sb_info *sbi);
int advfs_log_settle_dirs(struct advfs_sb_info *sbi);
int advfs_log_commit_transaction(struct advfs_sb_info *sbi,
    uint32_t txn_id,
    const struct advfs_ftx_rec *records, uint32_t nr_records,
    void (*apply)(struct advfs_sb_info *sbi, struct advfs_ftx_slot *slot),
    struct advfs_ftx_slot *slot);
/* Pages of the largest transaction, with its commit record */
#define ADVFS_LOG_TXN_PAGES	(FTX_MAX_RECORDS + 1)
/* The log is written when this many pages have come together */
#define ADVFS_LOG_BATCH_PAGES	128U
/* It waits until then if not all of a group is there */
#define ADVFS_LOG_GROUP_PAGES	192U

/* In the buffer cache, but not to be written: see advfs_log_hold() */
#define BH_advfs_held		BH_PrivateStart
BUFFER_FNS(advfs_held, advfs_held)
TAS_BUFFER_FNS(advfs_held, advfs_held)

/* advfs_quota.c */
#ifdef CONFIG_QUOTA
struct dquot __rcu **advfs_get_dquots(struct inode *inode);
ssize_t advfs_quota_read(struct super_block *sb, int type, char *data,
    size_t len, loff_t off);
ssize_t advfs_quota_write(struct super_block *sb, int type, const char *data,
    size_t len, loff_t off);
void advfs_quota_init(struct super_block *sb);
void advfs_quota_end(struct super_block *sb);
#else
static inline void advfs_quota_init(struct super_block *sb) { }
static inline void advfs_quota_end(struct super_block *sb) { }
#endif

void advfs_log_setup(struct advfs_sb_info *sbi);
void advfs_log_destroy(struct advfs_sb_info *sbi);
int advfs_log_force(struct advfs_sb_info *sbi);
void advfs_log_hold(struct advfs_sb_info *sbi, struct buffer_head *bh,
    const void *data);
/* How often an allocation waits for freed blocks */
#define ADVFS_FREED_TRIES	3
bool advfs_log_get_freed(struct advfs_sb_info *sbi, struct advfs_volume *vol,
    int *tries);
extern struct workqueue_struct *advfs_log_wq;
int advfs_log_init_wq(void);
void advfs_log_destroy_wq(void);
/* Records about names in directories. Replay does them last: they need the
 * final extent maps, and nothing else needs them. */
static inline bool advfs_agent_is_dir(uint32_t agent_id)
{
	return agent_id == FTA_FS_INSERT_V1 || agent_id == FTA_FS_REMOVE_V1;
}
int advfs_log_find_tail(struct advfs_sb_info *sbi, uint32_t *tail_out);
int advfs_log_read_raw(struct advfs_sb_info *sbi, uint32_t pg_idx,
    advfs_log_pg_t *pg_out);
int advfs_log_read_page(struct advfs_sb_info *sbi, uint32_t pg_idx,
    advfs_log_pg_t *pg_out);
void advfs_log_make_pg_safe(advfs_log_pg_t *pg);
void advfs_log_restore_pg(advfs_log_pg_t *pg);

/* advfs_recovery.c — crash recovery engine */
bool advfs_log_is_clean_shutdown(struct advfs_sb_info *sbi);
int advfs_recovery(struct advfs_sb_info *sbi);

/* advfs_inode.c — FTA_FS_UPDATE_V1 + FTA_BS_XTNT_UPD_REC_V1 agents */
int fta_fs_update_redo(struct super_block *sb, const void *rec, uint32_t len);
int fta_fs_update_undo(struct super_block *sb, const void *rec, uint32_t len);
int fta_xtnt_upd_redo(struct super_block *sb, const void *rec, uint32_t len);
int fta_xtnt_upd_undo(struct super_block *sb, const void *rec, uint32_t len);
int fta_xtnt_overflow_redo(struct super_block *sb, const void *rec, uint32_t len);
int fta_xtnt_overflow_undo(struct super_block *sb, const void *rec, uint32_t len);
extern struct kmem_cache *advfs_inode_cache;
void advfs_init_once(void *foo);
struct inode *advfs_iget(struct super_block *sb, advfs_tag_t tag);
struct inode *advfs_iget_unlinked(struct super_block *sb, advfs_tag_t tag);
void advfs_evict_inode(struct inode *inode);
int advfs_write_inode(struct inode *inode, struct writeback_control *wbc);
int advfs_store_inode(struct inode *inode);
int advfs_store_inode_free(struct inode *inode, struct list_head *freed);
int advfs_sync_inode(struct inode *inode);
int advfs_log_attr(struct inode *inode, struct advfs_ftx_handle *parent);
void advfs_stat_times(advfs_fs_stat_t *fst, struct timespec64 atime,
    struct timespec64 mtime, struct timespec64 ctime);
struct inode *advfs_alloc_inode(struct super_block *sb);
void advfs_shutdown(struct super_block *sb);
struct file *advfs_open_volume(struct super_block *sb, const char *path,
    blk_mode_t mode);
void advfs_close_volume(struct super_block *sb, struct file *bdev_file);
void advfs_note_dio_align(struct advfs_sb_info *sbi,
    struct block_device *bdev);
void advfs_free_inode(struct inode *inode);

/* advfs_dindex.c — names of large directories, in memory */
int advfs_dindex_lookup(struct inode *dir, uint32_t pages, const char *name,
    uint32_t len, uint32_t *found, int max, bool make);
uint32_t advfs_dindex_room(struct inode *dir, uint32_t pages, uint32_t start,
    uint32_t need);
void advfs_dindex_no_room(struct inode *dir, uint32_t page, uint32_t most);
void advfs_dindex_new_page(struct inode *dir, uint32_t page);
void advfs_dindex_added(struct inode *dir, uint32_t page, const char *name,
    uint32_t len);
void advfs_dindex_removed(struct inode *dir, uint32_t page);
void advfs_dindex_drop(struct inode *dir);

/* advfs_dir.c — directory operations + mutation helpers + agents */
int advfs_dir_check_empty(struct inode *dir);
int advfs_read_dir_page(struct inode *dir, uint32_t page_idx, void *buf);
int fta_bmt_put_rec_redo(struct super_block *sb,
    const void *rec, uint32_t len);
int advfs_cell_redo(struct advfs_volume *vol, advfs_blk_t blk,
    const struct ftx_cell_rec *r, advfs_bmt_page_t *bmt);
int advfs_ftx_done_cell(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle, struct advfs_volume *vol,
    uint32_t agent, uint32_t bmt_page, const advfs_bmt_page_t *bmt, uint32_t cell);
int advfs_tag_rebuild_free_list(struct advfs_sb_info *sbi);
int fta_bmt_alloc_mcell_redo(struct super_block *sb,
    const void *rec, uint32_t len);
int fta_bmt_alloc_mcell_undo(struct super_block *sb,
    const void *rec, uint32_t len);
int fta_tag_write_redo(struct super_block *sb,
    const void *rec, uint32_t len);
int fta_tag_write_undo(struct super_block *sb,
    const void *rec, uint32_t len);
extern const struct inode_operations advfs_dir_iops;
extern const struct file_operations advfs_dir_fops;

int advfs_tag_alloc(struct super_block *sb,
    struct advfs_ftx_handle *parent, advfs_tag_t *tag_out);
int advfs_tag_free(struct super_block *sb,
    struct advfs_ftx_handle *parent, advfs_tag_t *tag);
/* What the first mcell of a new file says about it */
struct advfs_new_attr {
	umode_t			mode;
	kuid_t			uid;
	kgid_t			gid;
	uint32_t		nlink;
	advfs_tag_t		dir_tag;	/* 0 without a name */
	dev_t			rdev;
	struct timespec64	time;
};

int advfs_mcell_alloc(struct super_block *sb,
    struct advfs_ftx_handle *parent, advfs_tag_t tag,
    const struct advfs_new_attr *attr, advfs_mcell_id_t *mcid_out);
int advfs_mcell_alloc_xtra(struct super_block *sb,
    struct advfs_ftx_handle *parent, struct advfs_volume *vol,
    advfs_tag_t tag, advfs_mcell_id_t *mcid_out);
int advfs_mcell_alloc_rec(struct super_block *sb,
    struct advfs_ftx_handle *parent, advfs_tag_t tag,
    const advfs_mcell_t *from, advfs_mcell_id_t *mcid_out);
int advfs_mcell_free(struct super_block *sb,
    struct advfs_ftx_handle *parent, struct advfs_volume *vol,
    advfs_mcell_id_t mcid, uint32_t tag);
int fta_bmt_free_mcell_redo(struct super_block *sb,
    const void *rec, uint32_t len);
int fta_bmt_free_mcell_undo(struct super_block *sb,
    const void *rec, uint32_t len);
int fta_dir_insert_redo(struct super_block *sb,
    const void *rec, uint32_t len);
int fta_dir_insert_undo(struct super_block *sb,
    const void *rec, uint32_t len);
int fta_dir_remove_redo(struct super_block *sb,
    const void *rec, uint32_t len);
int fta_dir_remove_undo(struct super_block *sb,
    const void *rec, uint32_t len);
int advfs_dir_remove_entry(struct inode *dir,
    struct advfs_ftx_handle *parent,
    const char *name, int namelen);

/* advfs_ioctl.c — volume management ioctls */
long advfs_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
int fta_vd_add_redo(struct super_block *sb, const void *rec, uint32_t len);
int fta_vd_add_undo(struct super_block *sb, const void *rec, uint32_t len);
int fta_vd_remove_redo(struct super_block *sb, const void *rec, uint32_t len);
int fta_vd_remove_undo(struct super_block *sb, const void *rec, uint32_t len);

/* advfs_file.c — shared setattr */
int advfs_getattr(advfs_idmap_t *idmap, const struct path *path,
    struct kstat *stat, u32 request_mask, unsigned int flags);
extern const struct export_operations advfs_export_ops;
int advfs_fileattr_get(struct dentry *dentry, advfs_fileattr_t *fa);
int advfs_fileattr_set(advfs_idmap_t *idmap, struct dentry *dentry,
    advfs_fileattr_t *fa);
void advfs_set_inode_flags(struct inode *inode);
int advfs_setattr(advfs_idmap_t *idmap, struct dentry *dentry,
    struct iattr *iattr);

/* advfs_file.c */
extern const struct inode_operations advfs_file_iops;
extern const struct inode_operations advfs_symlink_iops;
extern const struct inode_operations advfs_special_iops;
extern const struct file_operations advfs_file_fops;
extern const struct address_space_operations advfs_aops;

/* advfs_ftx.c */
int advfs_ftx_init(struct advfs_sb_info *sbi);
void advfs_ftx_destroy(struct advfs_sb_info *sbi);
int advfs_ftx_register_agent(struct advfs_ftx_state *ftx,
    uint32_t agent_id, const char *name,
    advfs_ftx_redo_fn redo_fn, advfs_ftx_undo_fn undo_fn,
    advfs_ftx_rootdone_fn rootdone_fn);
int advfs_ftx_start(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *parent,
    struct advfs_ftx_handle *handle_out);
int advfs_ftx_done(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle, uint32_t agent_id,
    const void *redo_rec, uint32_t redo_len,
    const void *undo_rec, uint32_t undo_len);
int advfs_ftx_fail(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle);
struct buffer_head *advfs_ftx_pin_page(
    struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle,
    struct block_device *bdev, advfs_blk_t blk);
void *advfs_ftx_pin_buf(struct advfs_ftx_handle *handle,
    struct buffer_head *bh);
void advfs_ftx_mark_dirty(struct advfs_ftx_handle *handle,
    struct buffer_head *bh);
int advfs_ftx_set_rootdone(struct advfs_ftx_handle *handle,
    uint32_t agent_id, const void *rec, uint32_t len);

/* advfs_alloc.c — SBM allocator + SBM agent callbacks */
int fta_sbm_alloc_redo(struct super_block *sb, const void *rec, uint32_t len);
int fta_sbm_alloc_undo(struct super_block *sb, const void *rec, uint32_t len);
int fta_sbm_free_redo(struct super_block *sb, const void *rec, uint32_t len);
int fta_sbm_free_undo(struct super_block *sb, const void *rec, uint32_t len);
uint64_t advfs_vol_blks(const struct advfs_volume *vol);
int advfs_sbm_init(struct advfs_volume *vol);
void advfs_sbm_destroy_vol(struct advfs_volume *vol);

/* Per-volume allocation (Phase 4.2) */
struct advfs_volume *advfs_alloc_pick_volume(struct advfs_sb_info *sbi,
    uint32_t near, uint32_t count);
int advfs_extent_alloc_vol(struct super_block *sb, struct advfs_volume *vol,
    uint32_t count, advfs_blk_t *vdblk_out);
int advfs_extent_free_vol(struct super_block *sb, struct advfs_volume *vol,
    advfs_blk_t vdblk, uint32_t count);

/* Blocks on one volume and on one page of its bitmap */
struct advfs_run {
	struct list_head	list;
	struct advfs_volume	*vol;
	advfs_blk_t		start;
	uint32_t		count;
};
#define ADVFS_RUN_BATCH		(FTX_MAX_PINS - 1)

/*
 * What the transaction for an extent map can take along: runs that the map
 * is new to, runs that it has lost, mcells that it does not need any more, and
 * new ones. advfs_inode_commit() checks that it fits.
 */
#define ADVFS_SET_RUNS		8
#define ADVFS_SET_PAGES		4
#define ADVFS_CLEAR_RUNS	14
#define ADVFS_CLEAR_PAGES	5
#define ADVFS_CLEAR_CELLS	3
#define ADVFS_NEW_CELLS		2

/* Runs, each on one page of the SBM, that are to go into one transaction */
struct advfs_bits {
	uint32_t		max_runs, max_pages;
	uint32_t		runs, pages;
	const struct advfs_volume *vol;	/* of the last run */
	uint64_t		page;
};
bool advfs_bits_add(struct advfs_bits *b, const struct advfs_volume *vol,
    advfs_blk_t start);
uint32_t advfs_sbm_last_chunk(advfs_blk_t start, uint64_t count);

uint32_t advfs_sbm_chunk(advfs_blk_t start, uint64_t count);
int advfs_extent_set_bits(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *parent, struct advfs_volume *vol,
    advfs_blk_t start, uint32_t count);
bool advfs_free_run_get(struct advfs_volume *vol, advfs_blk_t pos,
    advfs_blk_t *start, uint64_t *count);
#define ADVFS_TRIM_BYTES	(128 << 20)	/* taken at a time */
int advfs_trim_volume(struct advfs_volume *vol, advfs_blk_t from,
    advfs_blk_t to, uint64_t minlen, uint64_t *trimmed);
int advfs_vol_reserve(const struct advfs_volume *vol);
int advfs_extent_take(struct advfs_volume *vol, uint32_t count,
    bool meta, advfs_blk_t *vdblk_out);
void advfs_extent_discard_give(struct advfs_volume *vol, advfs_blk_t start,
    uint32_t count);
void advfs_extent_release(struct advfs_volume *vol, advfs_blk_t start,
    uint32_t count);
void advfs_extent_give(struct advfs_volume *vol, advfs_blk_t vdblk,
    uint64_t count);
int advfs_extent_set_runs(struct super_block *sb,
    const struct advfs_run *runs, uint32_t n);
int advfs_extent_free_runs(struct super_block *sb, struct list_head *runs);

/* Legacy wrappers — pick volume automatically */
int advfs_extent_alloc(struct super_block *sb,
    uint32_t count, advfs_blk_t *vdblk_out);
int advfs_extent_free(struct super_block *sb,
    advfs_blk_t vdblk, uint32_t count);

/* advfs_meta.c — the BMT and the tag directory */
int advfs_meta_blk(struct advfs_meta_file *mf, uint32_t page,
    advfs_blk_t *blk);
int advfs_meta_init_run(struct advfs_meta_file *mf, uint32_t vd_index,
    advfs_blk_t blk, uint32_t pages);
int advfs_meta_load_bmt(struct advfs_volume *vol, advfs_bmt_page_t *rbmt);
int advfs_meta_load_tagdir(struct advfs_sb_info *sbi, advfs_bmt_page_t *rbmt);
int advfs_meta_check_maps(struct advfs_sb_info *sbi);
void advfs_meta_destroy(struct advfs_meta_file *mf);
int advfs_bmt_get(struct advfs_volume *vol, uint32_t page,
    advfs_bmt_page_t *bmt);
int advfs_bmt_put(struct advfs_volume *vol, uint32_t page,
    const advfs_bmt_page_t *bmt);
advfs_bmt_page_t *advfs_bmt_pin(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle, struct advfs_volume *vol, uint32_t page,
    struct buffer_head **bh);
int advfs_tagdir_get(struct advfs_sb_info *sbi, uint32_t page,
    advfs_tdir_pg_t *tdir);
int advfs_tagdir_put(struct advfs_sb_info *sbi, uint32_t page,
    const advfs_tdir_pg_t *tdir);
advfs_tdir_pg_t *advfs_tagdir_pin(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle, uint32_t page, struct buffer_head **bh);
int advfs_meta_find_free(struct advfs_sb_info *sbi,
    struct advfs_meta_file *mf, uint32_t *page);
void advfs_meta_account(struct advfs_ftx_handle *handle,
    struct advfs_meta_file *mf, uint32_t page, bool freed);
void advfs_meta_forget(struct advfs_sb_info *sbi);
int advfs_meta_statfs(struct advfs_sb_info *sbi, uint64_t free_pages,
    uint64_t *files, uint64_t *ffree);
int advfs_make_file_room(struct advfs_sb_info *sbi);
int advfs_make_mcell_room(struct advfs_sb_info *sbi,
    struct advfs_volume *vol);
void advfs_meta_new_page(void *buf, bool tagdir, uint32_t page, bool last);
int advfs_make_xattr_room(struct advfs_sb_info *sbi);
int fta_rbmt_put_rec_redo(struct super_block *sb, const void *rec,
    uint32_t len);
/* Creation runs into -ENOSPC when others were faster: how often to retry */
#define ADVFS_ROOM_TRIES	3

/* advfs_inode.c — multi-extent helpers */
const advfs_xtra_xt_t *advfs_xtra_rec(const advfs_mcell_t *mc, uint32_t *cnt);
int advfs_xtra_fill(advfs_mcell_t *mc, const advfs_kern_extent_t *xt,
    uint32_t n);
#define ADVFS_FILL_BYTES	(8 << 20)	/* at a time */
/* The most that one more piece adds to map_need of a file, if the map behind it
 * has to be written anyway */
#define ADVFS_PIECE_NEED	6
int advfs_extent_fill(struct inode *inode, advfs_fob_t fob, uint64_t count,
    struct advfs_volume *vol, bool zero);
int advfs_defrag(struct inode *inode, advfs_fob_t first, advfs_fob_t last,
    uint64_t *moved);
int advfs_move_blocks(struct inode *inode, struct advfs_volume *src,
    uint32_t *budget);
void advfs_size_cut(struct inode *inode, loff_t size);
int advfs_shrink(struct inode *inode, loff_t size);
int advfs_delete_orphans(struct super_block *sb);
int advfs_extent_clear_runs(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *parent, struct list_head *runs);
int advfs_replace_pages(struct inode *inode, advfs_fob_t first,
    advfs_fob_t end, advfs_fob_t hole, loff_t size, bool *done);
int advfs_pending_commit(struct inode *inode);
int advfs_map_page(struct inode *inode, advfs_fob_t fob,
    struct advfs_volume **vol_out, advfs_blk_t *vdblk_out);
int advfs_mcell_map_page(struct advfs_sb_info *sbi, const advfs_mcell_t *mc,
    uint32_t vd, uint32_t page, struct advfs_volume **vol_out,
    advfs_blk_t *vdblk_out);

/* advfs_file.c */
void advfs_file_init(void);
int advfs_fsync(struct file *file, loff_t start, loff_t end, int datasync);

/* advfs_xattr.c */
/* The ACLs of a new file, from posix_acl_create() */
struct advfs_new_acl {
	struct posix_acl	*dfl;
	struct posix_acl	*access;
};

extern const struct xattr_handler * const advfs_xattr_handlers[];
ssize_t advfs_listxattr(struct dentry *dentry, char *buffer, size_t size);
int advfs_xattr_fiemap(struct inode *inode,
    struct fiemap_extent_info *fieinfo, u64 start, u64 len);
struct posix_acl *advfs_get_acl(struct inode *inode, int type, bool rcu);
int advfs_set_acl(advfs_idmap_t *idmap, struct dentry *dentry,
    struct posix_acl *acl, int type);
bool advfs_has_labels(struct inode *inode);
int advfs_init_security(struct inode *inode, struct inode *dir,
    const struct qstr *name);
int advfs_init_acl(struct inode *inode, struct advfs_new_acl *acl);
int advfs_xattr_delete(struct inode *inode);

/* advfs_iomap.c */
int advfs_iomap_begin(struct inode *inode, loff_t pos, loff_t length,
    unsigned flags, struct iomap *iomap, struct iomap *srcmap);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
DECLARE_IOMAP_ITER_NEXT(advfs_iomap_next);
#define ADVFS_IOMAP	advfs_iomap_next
#else
extern const struct iomap_ops advfs_iomap_ops;
#define ADVFS_IOMAP	(&advfs_iomap_ops)
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
extern const struct iomap_write_ops advfs_write_ops;
#endif
int advfs_writepages(struct address_space *mapping,
    struct writeback_control *wbc);

/* The callback that iomap gets in place of iomap_ops since 7.4 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
typedef iomap_iter_next_fn advfs_iomap_cb_t;
#else
typedef const struct iomap_ops *advfs_iomap_cb_t;
#endif
int advfs_iomap_read_folio(struct folio *folio, advfs_iomap_cb_t cb);
void advfs_iomap_readahead(struct readahead_control *rac, advfs_iomap_cb_t cb,
    bool many_volumes);

static inline bool advfs_inode_is_new(struct inode *inode)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
	return inode_state_read_once(inode) & I_NEW;
#else
	return inode->i_state & I_NEW;
#endif
}

/* The value of the attribute for an ACL, to be freed with kfree() */
static inline void *advfs_acl_to_xattr(const struct posix_acl *acl, size_t *size)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 0, 0)
	return posix_acl_to_xattr(&init_user_ns, acl, size, GFP_KERNEL);
#else
	void *value;
	int err;

	*size = posix_acl_xattr_size(acl->a_count);
	value = kmalloc(*size, GFP_KERNEL);
	if (!value)
		return NULL;
	err = posix_acl_to_xattr(&init_user_ns, acl, value, *size);
	if (err < 0) {
		kfree(value);
		return NULL;
	}
	return value;
#endif
}

/* advfs_tru64.c */
int advfs_tru64_fill_super(struct super_block *sb, struct fs_context *fc);
int advfs_tru64_select(struct fs_context *fc, const char *name);
bool advfs_tru64_sb(struct super_block *sb);
void advfs_tru64_kill_sb(struct super_block *sb);
int advfs_tru64_init(void);
void advfs_tru64_exit(void);

/* advfs_v5_super.c and advfs_v5_inode.c */
int advfs_v5_fill_super(struct super_block *sb, struct fs_context *fc);
int advfs_v5_select(struct fs_context *fc, const char *name);
bool advfs_v5_sb(struct super_block *sb);
void advfs_v5_kill_sb(struct super_block *sb);
int advfs_v5_reconfigure(struct fs_context *fc);
int advfs_v5_inode_init(void);
void advfs_v5_inode_exit(void);

#endif /* _ADVFS_INTERNAL_H_ */
