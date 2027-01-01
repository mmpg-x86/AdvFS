/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_tru64.h -- domains written by Tru64 UNIX: their layout, and what the
 * module keeps in memory. See advfs_tru64.c.
 */
#ifndef ADVFS_TRU64_H
#define ADVFS_TRU64_H

#include "advfs_internal.h"
#include "advfs/ods_tru64.h"

#define T64_BLK			512
#define T64_PG_BLKS		16	/* a page of 8 KB */
#define T64_MCELLS		28	/* per BMT page */
#define T64_REC_BYTES		268	/* room for records in an mcell */
#define T64_RSVD_TAGS		6
#define T64_ROOT_SET		((u32)-2)	/* has the reserved files, and the tag
						 * directories of all filesets */
#define T64_MAX_VD		256
#define T64_FIRST_VERSION	1	/* a guess, only if asked for */
#define T64_KNOWN_VERSION	2
#define T64_FRAGS_VERSION	3	/* new headers in the frag file */
#define T64_LAST_VERSION	4
#define T64_RBMT_VERSION	4	/* reserved files have their own BMT */

#define T64_XTNT_TERM		((u32)-1)	/* end of the extent before */
#define T64_PERM_HOLE		((u32)-2)	/* hole that a clone keeps */

/* Cells of page 0 */
#define T64_CELL_BMT0		0	/* RBMT in version 4, BMT in 3 */
#define T64_CELL_SBM		1
#define T64_CELL_SET_DIR	2	/* tag directory of the filesets */
#define T64_CELL_BMT		4	/* version 4 only */
#define T64_NO_CELL		T64_RSVD_TAGS

#define T64_MCELL_OFF(mcid)	(sizeof(struct t64_bmt_page_hdr) + \
				 ((mcid) & 31) * sizeof(struct t64_mcell))

/* Record types */
#define T64_BSR_NIL		0
#define T64_BSR_XTNTS		1
#define T64_BSR_ATTR		2
#define T64_BSR_VD_ATTR		3
#define T64_BSR_DMN_ATTR	4
#define T64_BSR_XTRA_XTNTS	5
#define T64_BSR_SHADOW_XTNTS	6
#define T64_BSR_MCELL_FREE_LIST	7	/* first page of the BMT with free ones */
#define T64_BSR_BFS_ATTR	8
#define T64_BSR_DEL_LIST	14	/* deleted files, see advfs_tru64_del.c */
#define T64_BSR_DMN_MATTR	15
#define T64_BSR_INHERIT		16	/* for new files in the directory */
#define T64_BSR_BFS_QUOTA	18	/* advfs_t64_quota_attr_t */
#define T64_BSR_PROPLIST_HEAD	19
#define T64_BSR_PROPLIST_DATA	20
#define T64_BMTR_DIR_INDEX	249	/* a directory with an index file */
#define T64_BMTR_FS_DATA	254
#define T64_BMTR_FS_STAT	255

#define T64_XMT_APPEND		0
#define T64_XMT_STRIPE		2

#define T64_LOG_MIN_PAGES	512
#define T64_LOG_MAX_PAGES	8192
#define T64_TXN_PAGES		24	/* that a transaction can change */

#define T64_VD_VIRGIN		0
#define T64_VD_MOUNTED		1
#define T64_VD_DISMOUNTED	2

/* id_version of a page of the BMT */
#define T64_BMT_PAGE_ID		((1U << 27) - 1)
#define T64_BMT_VERSION_SHIFT	27

#define T64_BSRA_CREATING	1
#define T64_BSRA_DELETING	2
#define T64_BSRA_VALID		3
#define T64_SAFETY_AGENT	2	/* data_safety */
#define T64_SAFETY_TEMPORARY	4
#define T64_BFS_VALID		1
#define T64_BFS_OUT_OF_SYNC	0x0001	/* fileset flag */
#define T64_TD_IN_USE		0x8000	/* in the seqNo of a tag map */
#define T64_TD_DEAD		0x7fff	/* this one was used too often */
#define T64_LINK_MAX		65533	/* in version 4 */
#define T64_FAST_LINK		(T64_REC_BYTES - 8)	/* in a record */
#define T64_LINK_LEN		1023	/* what Tru64 has buffers for */
#define T64_DIR_BLK		512	/* no entry crosses a border of these */

#define T64_PL_LARGE		(1ULL << 56)	/* flag of a property */
#define T64_PL_DELETED		(1ULL << 57)	/* flag of a property */
#define T64_PL_RESERVED		(0xffULL << 56)	/* other flags are of users */
#define T64_PL_NAME_MAX		255
#define T64_PL_NUM_VERSION	4	/* the records have numbers */

#define T64_SET_NAME		32
/* No file has more mcells. A loop in the chain ends here. */
#define T64_MAX_CHAIN		100000

struct t64_tag {
	__le32 num;
	__le32 seq;
};

struct t64_bmt_page_hdr {
	__le32 next_free_mcid;
	__le32 next_free_pg;
	__le32 free_cnt;
	__le32 id_version;		/* 27 bits page number, 5 version */
};

struct t64_mcell {
	__le32 next_mcid;		/* 5 bits cell, 27 page */
	__le16 next_vd;
	__le16 link_segment;
	struct t64_tag tag;
	struct t64_tag set_tag;
	u8 rec[T64_REC_BYTES];
};

struct t64_rec_hdr {
	__le16 bcnt;			/* with this header */
	u8 type;
	u8 version;
};

struct t64_xtnt {
	__le32 page;
	__le32 blk;
};

struct t64_xtnts {			/* BSR_XTNTS */
	__le32 type;
	__le32 chain_vd;
	__le32 chain_mcid;
	__le32 rsvd[2];
	__le32 blks_per_page;
	__le32 segment_size;
	__le32 del_link[2];		/* in the list of deleted files */
	__le32 del_rst[5];
	__le16 mcell_cnt;
	__le16 xcnt;
	struct t64_xtnt x[2];
};

struct t64_shadow_xtnts {
	__le16 alloc_vd;
	__le16 mcell_cnt;
	__le16 blks_per_page;
	__le16 xcnt;
	struct t64_xtnt x[31];
};

struct t64_xtra_xtnts {
	__le16 blks_per_page;
	__le16 xcnt;
	struct t64_xtnt x[32];
};

struct t64_bf_attr {			/* BSR_ATTR, the first part */
	__le32 state;
	__le32 pg_blks;
	__le32 transition_id;
	__le32 clone_id;		/* 0: not a clone, or as the original */
	__le32 clone_cnt;
	__le32 max_clone_pgs;
	__le16 delete_with_clone;
	__le16 out_of_sync;
	__le32 data_safety;		/* T64_SAFETY_* */
};

struct t64_vd_attr {
	__le32 mnt_id[2];
	__le32 state;
	__le16 vd_index;
	__le16 unused;
	__le32 blk_cnt;
	__le32 stg_cluster;		/* blocks for each bit in the SBM */
};

struct t64_dmn_attr {
	__le32 domain_id[2];
	__le32 max_vds;
	struct t64_tag set_dir_tag;
};

struct t64_dmn_mattr {
	__le32 seq;
	struct t64_tag del_pending;
	__le32 uid;
	__le32 gid;
	__le32 mode;
	__le16 vd_cnt;
	__le16 recovery_failed;
	struct t64_tag set_dir_tag;
	struct t64_tag log_tag;
	__le32 log_pgs;
};

struct t64_bfs_attr {			/* a fileset, the first part */
	__le32 domain_id[2];
	struct t64_tag dir_tag;
	struct t64_tag frag_tag;
	struct t64_tag next_clone;
	struct t64_tag orig_tag;
	struct t64_tag next_del;
	__le16 state;
	__le16 flags;
	__le32 clone_id;		/* 0: not a clone */
	__le32 clone_cnt;
	__le32 num_clones;
	__le32 dev;
	__le32 free_frag_grps;
	__le32 quota_status;
	__le32 uid;
	__le32 gid;
	__le32 mode;
	char name[T64_SET_NAME];
	struct t64_tag root_tag;
	struct t64_tag tags_tag;
	struct t64_tag quota_tag[2];	/* of users, of groups */
};

struct t64_stat {
	struct t64_tag ino;
	__le32 mode;
	__le32 uid;
	__le32 gid;
	__le32 rdev;
	__le64 size;
	__le32 atime, uatime;
	__le32 mtime, umtime;
	__le32 ctime, uctime;
	__le32 flags;
	struct t64_tag dir_tag;
	__le32 frag;			/* number of 1 KB in the frag file */
	__le32 frag_type;		/* its size in KB, 0: none */
	__le32 nlink;			/* 16 bits in version 3 */
	__le32 frag_page;		/* the page of the file it holds */
	__le32 unused;
};

struct t64_tagdir_hdr {
	__le32 page;
	__le32 next_free;
	__le16 next_free_map;
	__le16 alloc_maps;
	__le16 dead_maps;
	__le16 padding;
};

struct t64_tagmap {
	__le16 seq;
	__le16 vd;
	__le32 mcid;
};

#define T64_TAGS_PG	((ADVFS_PGSZ - sizeof(struct t64_tagdir_hdr)) / \
			 sizeof(struct t64_tagmap))
/* More than 8000 filesets are taken for damage */
#define T64_MAX_SET_PAGES	8

struct t64_dirent {
	__le32 tag;			/* 0: deleted */
	__le16 size;
	__le16 namelen;
	char name[];			/* then 1 to 4 zeros, a t64_tag */
};

struct t64_dir_end {			/* at the end of each page */
	__le32 last;			/* offset of the last entry */
	__le32 largest_free;		/* always 0 */
	__le32 type;			/* always 1 */
};

/* ------------------------------------------------------------------ */
/* In memory                                                          */
/* ------------------------------------------------------------------ */

/* Where an mcell is */
struct t64_mcell_at {
	u32 vd, mcid;
};

struct t64_ext {
	u32 page;
	u32 blk;			/* T64_XTNT_TERM, T64_PERM_HOLE: none */
	u16 vd;
};

/* One stripe, or the whole file. The last entry only has the end. */
struct t64_list {
	struct t64_ext *e;
	u32 count, alloc;
};

struct t64_map {
	struct t64_list *stripe;
	u32 stripes;
	u32 segment;			/* pages in a row of a stripe */
	bool striped;			/* also with one stripe */
	u64 pages;			/* that have blocks */
};

struct t64_file {
	struct t64_map map;
	struct t64_map *orig;		/* has what a clone does not */
	u32 orig_pages;			/* pages at the time of the clone */
};

#define T64_QUOTAS		2	/* users, groups */

struct t64_set {
	struct t64_set *orig;		/* NULL: not a clone */
	struct t64_file tagdir;
	struct t64_file frags;
	bool has_frags;
	bool bad;			/* damaged, cannot be mounted */
	u32 tag, tag_seq;
	u32 orig_tag;
	u32 root_tag, root_seq;
	u32 tags_tag;			/* the directory .tags */
	u32 frag_tag, frag_seq;
	u32 tag_pages;			/* that are initialized */
	struct t64_mcell_at tagdir_at;	/* its primary mcell */
	struct t64_mcell_at attr_at;	/* the one with the t64_bfs_attr */
	__le32 clone_cnt;		/* new files get it */
	u32 quota_tag[T64_QUOTAS];
	u32 quota_seq[T64_QUOTAS];
	/* With jnl. NULL: the usage of these is not kept. */
	struct inode *quota[T64_QUOTAS];
	dev_t dev;
	char name[T64_SET_NAME + 1];
};

/* A page of metadata in memory, see advfs_tru64_buf.c */
struct t64_buf {
	struct t64_vol *vol;
	u32 blk;
	refcount_t refs;
	unsigned long flags;		/* T64_BUF_* */
	spinlock_t lock;		/* for the contents of data */
	u8 *data;			/* ADVFS_PGSZ */
	/* Only with the transaction */
	u8 *shadow;			/* its copy, NULL: it has none */
	struct t64_dirty *dirty;	/* NULL: the log does not need it */
	struct list_head lru;
	struct rcu_head rcu;
};

/* All of them that can be freed, the ones used last at the end */
struct t64_bufs {
	spinlock_t lock;
	struct list_head lru;
	unsigned long count;
	struct shrinker *shrinker;
	struct task_struct *writer;	/* it sees its shadows */
};

struct t64_vol {
	struct block_device *bdev;
	struct file *file;		/* NULL: the first one */
	struct t64_map rbmt;		/* version 4: BMT of reserved files */
	struct t64_map bmt;
	u32 blk_cnt;
	u32 cluster;
	u32 state;
	struct t64_bufs *all_bufs;
	struct xarray bufs;		/* t64_buf by first block */
	struct rw_semaphore bmt_sem;	/* for the contents of bmt */
	/* With jnl, see advfs_tru64_space.c. In pages of 8 KB. */
	struct mutex space_lock;
	struct t64_map sbm;
	unsigned long *used;		/* a bit for each */
	u32 clusters;			/* how many there are */
	u32 idle;			/* bits that are clear */
	u32 freed;			/* by transactions that are not durable */
	u32 cursor;			/* where to look next */
};

/* What the replay knows about the log */
struct t64_log_end {
	u32 page;			/* the last one in use */
	u32 lsn;			/* the largest one, 0: the log is empty */
	advfs_log_rec_addr_t last;	/* the last record */
	u32 incomplete;			/* transactions without an end */
	bool skipped;			/* damaged, and not replayed */
	/* Pages that were newer on the disk: the log was damaged later */
	u32 newer;
	bool unsure;			/* it is not known if there are any */
};

struct t64_jnl;

struct t64_sb {
	struct t64_vol *vol[T64_MAX_VD + 1];	/* by vdIndex, from 1 */
	struct t64_set *sets;
	struct t64_file set_dir;	/* tag directory of the filesets */
	struct t64_bufs bufs;
	struct t64_jnl *jnl;		/* NULL: nothing is written */
	/* With jnl: the blocks of the reserved files, the tag directories, the
	 * frag files and the quota files, sorted. page: how many pages, vd: the
	 * cell of the reserved file */
	struct t64_ext *rsvd;
	u32 rsvd_count;
	struct rw_semaphore rsvd_sem;
	/* For tagdir and tag_pages of all sets. They change in a transaction. */
	struct rw_semaphore tags_sem;
	struct mutex free_lock;
	u64 free;			/* bytes */
	bool free_known;
	bool norecovery;
	bool experimental;
	bool replayed;
	bool shutdown;			/* until the next mount */
	bool bad_sets;			/* damaged, or being deleted */
	bool end_known;
	bool stuck;			/* with jnl, but it cannot be used */
	struct t64_log_end end;		/* what the replay of the mount found */
	u32 version;
	u32 set_count;
	u32 vol_count;
	u32 set_dir_tag;		/* negative, a reserved tag */
	u32 log_tag;			/* also reserved */
	u32 mattr_seq;
	u32 vd_cnt;			/* volumes in the domain */
	__le32 domain_id[2];
	char *volume_paths;
};

struct t64_inode {
	struct t64_file file;
	struct t64_set *set;
	u32 frag, frag_kb, frag_page;
	u32 vd, mcid;			/* primary mcell */
	bool logged;			/* the log can have its pages */
	bool doubtful;			/* others may get its blocks */
	bool indexed;			/* a directory with an index */
	bool deleting;			/* has no name, and is on the list */
	u32 slot_page;			/* where a directory can have room */
	/* Changes of the map and of the owner, also on the volume. Before
	 * that of a quota file, and before a transaction. */
	struct mutex map_lock;
	struct rw_semaphore map_sem;	/* for the contents of file.map */
	struct rw_semaphore attr_sem;	/* property list, before a transaction */
	u32 cuts;			/* times that it got shorter, map_sem */
	struct advfs_unwritten uw;
	/* Changes of the size to less, with map_lock */
	u32 size_cuts;
	u32 skips;			/* times that it was read-only when stored */
	loff_t stored_size;		/* on the volume, with map_lock */
	struct inode vfs_inode;
};

static inline struct t64_sb *T64_SB(struct super_block *sb)
{
	return sb->s_fs_info;
}

static inline bool t64_is_shutdown(struct super_block *sb)
{
	return READ_ONCE(T64_SB(sb)->shutdown);
}

static inline struct t64_inode *T64_I(struct inode *inode)
{
	return container_of(inode, struct t64_inode, vfs_inode);
}

static inline bool t64_has_blk(u32 blk)
{
	return blk != T64_XTNT_TERM && blk != T64_PERM_HOLE;
}

static inline bool t64_is_quota(const struct t64_inode *ti)
{
	return ti->vfs_inode.i_ino == ti->set->quota_tag[0] ||
	    ti->vfs_inode.i_ino == ti->set->quota_tag[1];
}

/* advfs_tru64.c */
struct t64_vol *t64_vol(struct super_block *sb, u32 vd);
void t64_map_free(struct t64_map *map);
void t64_file_free(struct t64_file *file);
bool t64_map_lookup(const struct t64_map *map, u32 page, u32 *vd,
    u32 *blk, u32 *count, bool *perm);
bool t64_file_lookup(const struct t64_file *file, u32 page, u32 *vd,
    u32 *blk, u32 *count);
int t64_meta_read(struct super_block *sb, const struct t64_file *file,
    u64 pos, void *buf, size_t len);
int t64_mcell_blk(struct super_block *sb, bool rsvd, u32 vd, u32 mcid,
    u32 *blk);
int t64_read_mcell(struct super_block *sb, bool rsvd, u32 vd, u32 mcid,
    struct t64_mcell *mc);
const void *t64_find_rec_at(struct super_block *sb, bool rsvd,
    struct t64_mcell_at *at, u8 type, size_t min, size_t *len,
    struct t64_mcell *mc);
const void *t64_find_in_chain(struct super_block *sb, bool rsvd, u32 vd,
    u32 mcid, u8 type, size_t min, size_t *len, struct t64_mcell *mc);
int t64_load_map(struct super_block *sb, bool rsvd, u32 vd, u32 mcid,
    struct t64_map *map);
bool t64_is_logged(const struct t64_bf_attr *attr);
int t64_tag_lookup(struct super_block *sb, const struct t64_file *dir,
    u32 pages, u32 tag, u32 *seq, u32 *vd, u32 *mcid);
int t64_tag_pages(struct super_block *sb, const struct t64_file *dir,
    u32 *pages);
struct inode *t64_iget(struct super_block *sb, struct t64_set *set,
    u32 tag, u32 seq);
int t64_hash_new(struct inode *inode, u32 tag, u32 seq);
int t64_fill_inode(struct inode *inode, u32 vd, u32 mcid);
void t64_use_all_blocks(struct super_block *sb);
int t64_dir_page(struct inode *dir, u32 page, void *buf);
bool t64_lookup_block(struct t64_inode *ti, u32 page, u32 *vd, u32 *blk,
    u32 *count);
int t64_iomap_begin(struct inode *inode, loff_t pos, loff_t length,
    unsigned int flags, struct iomap *iomap, struct iomap *srcmap);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
DECLARE_IOMAP_ITER_NEXT(t64_iomap_next);
#define T64_IOMAP	t64_iomap_next
#else
extern const struct iomap_ops t64_iomap_ops;
#define T64_IOMAP	(&t64_iomap_ops)
#endif
extern const struct iomap_write_ops t64_write_ops;
int t64_read_folio(struct file *file, struct folio *folio);
void t64_readahead(struct readahead_control *rac);
loff_t t64_llseek(struct file *file, loff_t offset, int whence);
int t64_file_open(struct inode *inode, struct file *file);
ssize_t t64_read_iter(struct kiocb *iocb, struct iov_iter *to);
ssize_t t64_splice_read(struct file *in, loff_t *ppos,
    struct pipe_inode_info *pipe, size_t len, unsigned int flags);
long t64_ioctl(struct file *file, unsigned int cmd, unsigned long arg);

struct dentry *t64_lookup(struct inode *dir, struct dentry *dentry,
    unsigned int flags);
int t64_getattr(advfs_idmap_t *idmap, const struct path *path,
    struct kstat *stat, u32 mask, unsigned int flags);

/* advfs_tru64_attr.c */
extern const struct xattr_handler * const t64_xattr_handlers[];
int t64_no_acl(struct inode *inode);
ssize_t t64_listxattr(struct dentry *dentry, char *buffer, size_t size);

/* advfs_tru64_space.c */
int t64_start_space(struct super_block *sb);
void t64_stop_space(struct t64_vol *vol);
bool t64_all_used(struct t64_vol *vol, const struct t64_map *map);
void t64_count_idle(struct t64_vol *vol, u32 *idle, u32 *avail);
void t64_runs_done(struct list_head *runs, bool give);
void t64_runs_forget(struct t64_jnl *j, const struct list_head *runs);
struct t64_mcell *t64_txn_mcell(struct super_block *sb, bool rsvd,
    const struct t64_mcell_at *at);
int t64_free_mcell(struct super_block *sb, const struct t64_mcell_at *at);
int t64_fill(struct inode *inode, u32 page, u32 want, loff_t from);
int t64_cut(struct inode *inode, loff_t size);
int t64_punch(struct inode *inode, u32 page, u32 last);
u32 t64_blocks_end(struct t64_inode *ti);
int t64_take_file(struct super_block *sb, struct t64_vol *vol, u32 goal,
    u32 want, u32 *start);
void t64_give(struct t64_vol *vol, u32 start, u32 count);
int t64_sbm_change(struct super_block *sb, struct t64_vol *vol, u32 start,
    u32 count, bool set);
struct t64_mcell *t64_new_mcell(struct super_block *sb, bool rsvd, u32 vd,
    struct t64_tag tag, struct t64_tag set_tag, struct t64_mcell_at *at);
int t64_txn_begin_cells(struct super_block *sb, u32 most, u32 cells);
int t64_tag_is_free(struct super_block *sb, const struct t64_set *set);
struct t64_tagmap *t64_txn_new_tag(struct super_block *sb,
    const struct t64_set *set, struct t64_tag *tag);
int t64_txn_unuse_tag(struct super_block *sb, const struct t64_set *set,
    u32 tag, u32 seq);
int t64_txn_reuse_tag(struct super_block *sb, const struct t64_set *set,
    u32 tag, u32 seq);
int t64_txn_free_tag(struct super_block *sb, const struct t64_set *set,
    u32 tag, u32 seq);
int t64_grow_tags(struct super_block *sb, struct t64_set *set);
void *t64_txn_file_page(struct inode *inode, u32 page);
int t64_owner_room(struct inode *inode);
int t64_txn_count(struct inode *inode, s64 blks, int files);
int t64_start_quota(struct super_block *sb);
void t64_stop_quota(struct super_block *sb);
int t64_chown(struct inode *inode, kuid_t uid, kgid_t gid);

/* advfs_tru64_write.c */
void *t64_txn_rec(struct super_block *sb, bool rsvd, struct t64_mcell_at at,
    u8 type, size_t min);
loff_t t64_disk_size(struct inode *inode);
int t64_add_rsvd(struct super_block *sb, u32 blk, u32 pages, u32 cell);
extern const struct file_operations t64_quota_fops;
extern const struct address_space_operations t64_rw_aops;
extern const struct file_operations t64_rw_file_fops;
int t64_check_data(struct super_block *sb, const struct t64_map *map);
int t64_reserve_map(struct super_block *sb, const struct t64_map *map);
bool t64_can_overwrite(const struct t64_inode *ti);
bool t64_can_resize(const struct t64_inode *ti);
struct t64_stat *t64_txn_stat(struct inode *inode);
void t64_put_times(const struct inode *inode, struct t64_stat *st);
int t64_setattr(advfs_idmap_t *idmap, struct dentry *dentry,
    struct iattr *attr);
int t64_write_inode(struct inode *inode, struct writeback_control *wbc);
ssize_t t64_write_iter(struct kiocb *iocb, struct iov_iter *from);
int t64_fsync(struct file *file, loff_t start, loff_t end, int datasync);
int t64_sync_fs(struct super_block *sb, int wait);
int t64_freeze_fs(struct super_block *sb);
int t64_start_writing(struct super_block *sb);
void t64_stop_writing(struct super_block *sb);

/* advfs_tru64_frag.c */
#define T64_FRAG_CHANGES	8	/* pages that t64_txn_free_frag() changes */
int t64_txn_free_frag(struct inode *inode);
void t64_frag_gone(struct inode *inode);
int t64_copy_frag(struct inode *inode, struct t64_vol *vol, u32 blk);
int t64_drop_frag(struct inode *inode);
int t64_move_frag(struct inode *inode, loff_t end);

/* KB in the frag of a file. If this is 0, the file has a page for them already. */
static inline u32 t64_frag_size(const struct t64_inode *ti)
{
	/* With t64_frag_gone() */
	return smp_load_acquire(&ti->frag_kb);
}

/* advfs_tru64_name.c */
void t64_init_dir_page(void *page);
extern const struct inode_operations t64_rw_dir_iops;

/* advfs_tru64_del.c */
int t64_can_delete(struct inode *inode);
int t64_txn_delete(struct inode *inode);
int t64_txn_undelete(struct inode *inode, struct inode *dir);
void t64_delete_inode(struct inode *inode);
void t64_finish_deleted(struct super_block *sb);

/* advfs_tru64_buf.c */
int t64_bufs_init(struct super_block *sb, struct t64_bufs *all);
void t64_bufs_exit(struct t64_bufs *all);
void t64_vol_free_bufs(struct t64_vol *vol);
struct t64_buf *t64_buf_get(struct t64_vol *vol, u32 blk);
struct t64_buf *t64_buf_next(struct t64_vol *vol, u32 *blk, u32 last);
void t64_buf_drop(struct t64_buf *b);
void t64_buf_put(struct t64_buf *b);
bool t64_buf_pin(struct t64_buf *b);
void t64_buf_unpin(struct t64_buf *b);
const u8 *t64_buf_pinned(struct t64_vol *vol, u32 blk);
int t64_vol_write_pinned(struct t64_vol *vol);
int t64_page_read(struct t64_vol *vol, u32 blk, u32 off, void *buf, size_t len);
int t64_page_copy(struct t64_vol *vol, u32 blk, void *buf);
int t64_bdev_read_page(struct block_device *bdev, u32 blk, void *buf);

/* advfs_tru64_log.c */
int t64_replay(struct super_block *sb, bool clean, struct t64_log_end *end);

/* advfs_tru64_jnl.c */
int t64_jnl_start(struct super_block *sb, const struct t64_log_end *end);
int t64_jnl_stop(struct super_block *sb, bool write);
int t64_jnl_sync(struct super_block *sb);
int t64_jnl_clean(struct super_block *sb);
void t64_jnl_shutdown(struct super_block *sb);
int t64_txn_begin(struct super_block *sb, u32 most);
void *t64_txn_page(struct super_block *sb, struct t64_vol *vol, u32 blk,
    const advfs_tag_t *set_tag, const advfs_tag_t *tag, u32 page);
void t64_txn_commit(struct super_block *sb);
void t64_txn_abort(struct super_block *sb);
int t64_txn_begin_alone(struct super_block *sb, u32 most);
int t64_txn_commit_alone(struct super_block *sb);
void t64_txn_abort_alone(struct super_block *sb);
void t64_txn_add_run(struct super_block *sb, struct list_head *run);
void t64_jnl_forget(struct t64_jnl *j, struct t64_buf *b);

#endif /* ADVFS_TRU64_H */
