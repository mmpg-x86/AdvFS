/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_dom.h -- access to the volumes of an AdvFS domain from userspace.
 *
 * Shared by fsck_advfs, advfsdb and advfs-replay, so that they read a
 * volume the same way.  Nothing here trusts the disk: every reference is
 * checked against the volume before it is followed.
 *
 * Changes stay in memory until advfs_dom_commit().  Readers see them at
 * once, so a repair or a journal replay can be tried, checked and dropped
 * without touching the disk.
 *
 * Block numbers are 8K pages of a volume, the unit of every vdBlk that this
 * port writes.
 */

#ifndef _ADVFS_DOM_H_
#define _ADVFS_DOM_H_

#include <stdio.h>

#include "advfs/ods.h"
#include "advfs/ods_dir.h"
#include "advfs/advfs_io.h"

/* The reserved bitfiles: the RBMT cells that hold their extent maps */
enum advfs_rsv {
	ADVFS_RSV_RBMT,
	ADVFS_RSV_SBM,
	ADVFS_RSV_TAGDIR,
	ADVFS_RSV_LOG,
	ADVFS_RSV_BMT,
	ADVFS_RSV_MISC,
	ADVFS_NRSV
};
#define ADVFS_RBMT_ATTR_CELL	6U	/* volume and domain attributes */
#define ADVFS_RBMT_LAST_CELL	(ADVFS_BSPG_CELLS - 1U)	/* never allocated */

/* Tags with a fixed meaning */
#define ADVFS_TAG_FILESET	1U
#define ADVFS_TAG_ROOT		2U

/* Longest mcell chain of a file; the kernel module has the same limit */
#define ADVFS_MAX_CHAIN		10000U

/* An mcell of a domain */
typedef struct advfs_cell_ref {
	uint32_t	vd;
	uint32_t	page;
	uint32_t	cell;
} advfs_cell_ref_t;

/* Consecutive pages of a file in consecutive blocks, or a hole */
typedef struct advfs_run {
	uint32_t	page;
	uint32_t	cnt;
	uint32_t	blk;		/* ADVFS_XTNT_TERM for a hole */
	uint32_t	vd;
	advfs_cell_ref_t cell;		/* where the entry of the run is */
	uint32_t	idx;		/* its place in that mcell */
	bool		bad;		/* a hole, as its blocks are not on
					 * the volume */
} advfs_run_t;

/* What can be wrong with an extent map */
enum advfs_map_err {
	ADVFS_MAP_OK,
	ADVFS_MAP_NOREC,	/* no usable BSR_XTNTS record */
	ADVFS_MAP_CHAIN,	/* the next mcell is not one of this file */
	ADVFS_MAP_ORDER,	/* pages are not in ascending order */
	ADVFS_MAP_RANGE,	/* blocks outside of the volume */
	ADVFS_MAP_END,		/* the last run has no end */
	ADVFS_MAP_IO		/* mcell cannot be read, or no memory */
};

typedef struct advfs_map {
	advfs_run_t	*run;
	uint32_t	 nrun;
	uint32_t	 nrun_alloc;
	advfs_cell_ref_t *cell;		/* the mcells that hold the map */
	uint32_t	 ncell;
	uint32_t	 ncell_alloc;
	uint32_t	 npages;	/* page behind the last run */
	uint32_t	 nblks;		/* pages that have a block */
	/* The last entry that was read: where a damaged map can be cut */
	advfs_cell_ref_t last_cell;
	uint32_t	 last_idx;
	uint32_t	 nent;		/* entries read */
	bool		 open;		/* the last one has a block */
	enum advfs_map_err err;
	const char	*why;		/* the error in words */
	/* Something that can be read, but that the module does not write: an
	 * entry can be damaged, and leave blocks out.  NULL: nothing */
	const char	*odd;
} advfs_map_t;

struct advfs_ovl;
struct advfs_undo;
struct stat;

typedef struct advfs_volume {
	char		*path;
	int		 fd;
	advfs_io_ops_t	 io;
	bool		 is_blk;
	uint32_t	 vd;		/* 1-based volume index */
	uint32_t	 dev_pgs;	/* pages of the device */
	uint32_t	 pgs;		/* pages of the volume that exist */
	uint32_t	 vd_blk_cnt;	/* size that is on the volume, 0: none */
	uint32_t	 told[3];	/* what all places say, right or not */
	bool		 size_doubt;	/* another place has another one */
	uint32_t	 least;		/* the smallest possible one that a
					 * place had since it was opened, 0:
					 * none */
	uint32_t	 nio;		/* reads that failed */
	advfs_map_t	 rsv[ADVFS_NRSV];
	struct advfs_ovl **ovl;		/* changed pages, hashed by block */
} advfs_volume_t;

typedef struct advfs_dom {
	advfs_volume_t	*vol;
	uint32_t	 nvol;
	bool		 rw;
	bool		 in_use;	/* the device is mounted or claimed */
	uint32_t	 nchanged;	/* changed pages not yet written */
	bool		 savepoint;
	struct advfs_undo *undo;	/* changes since the savepoint */
	uint32_t	 td_pages;	/* initialised tag directory pages */
	int		 td_err;	/* why there can be more of them, or 0 */
	bool		 tru64;		/* only advfs_t64.h can read it */
	bool		 no_log;	/* what its log has is in memory */
	bool		 sbm_kept;	/* the storage bitmaps are not written */
} advfs_dom_t;

/* Attributes of a file, in host byte order */
typedef struct advfs_attr {
	uint32_t	mode, uid, gid, rdev, nlink, flags;
	int64_t		size;
	int64_t		atime, mtime, ctime;
	int32_t		atime_ns, mtime_ns, ctime_ns;	/* below 1 s */
	advfs_tag_t	dir;		/* the directory that it is in */
} advfs_attr_t;

/*
 * Whether a file was deleted while it was in use.  The kernel then clears the
 * directory together with the links; no links alone are damage.
 */
static inline bool
advfs_attr_deleted(const advfs_attr_t *a)
{
	return a->nlink == 0 && a->dir.num == 0;
}

/* A file as the tag directory and its primary mcell describe it */
typedef struct advfs_file {
	advfs_tag_t	 tag;
	advfs_cell_ref_t cell;
	advfs_mcell_t	 mc;
	bool		 has_attr;
	advfs_attr_t	 attr;
	advfs_map_t	 map;
} advfs_file_t;

/* Whether a loop device uses an image or a device, so that it can be mounted */
bool advfs_image_in_use(const struct stat *st);
bool advfs_fd_lock(int fd, const char *path);

/* Where a volume made by Tru64 UNIX has its magic number: it counts blocks of
 * 512 bytes, so its superblock is at another place than ours */
#define ADVFS_TRU64_MAGIC_OFF	\
	(MSFS_FAKE_SB_BLK * ADVFS_BS_BLKSIZE + MSFS_MAGIC_OFFSET)

/* Where a volume of version 5 has a copy of its superblock */
#define ADVFS_V5_COPY_BLK	24U

/* Open flags */
#define ADVFS_DOM_RW	1	/* the changes will be written */
#define ADVFS_DOM_TRU64	2	/* take a domain made by Tru64 UNIX, too */

/*
 * Open the volumes in paths.  Messages go to stderr.  With ADVFS_DOM_RW a
 * device that is mounted is refused, and on Linux an image that is.
 *
 * A volume made by Tru64 UNIX is refused with ADVFS_E_LEGACY_IMAGE: all block
 * numbers on it would be taken for others.  With ADVFS_DOM_TRU64 a domain of
 * such volumes is opened, and dom->tru64 is set.  Nothing of it is loaded; that
 * is for advfs_t64_open().  The functions here that write are not for it.
 *
 * A volume of a version that is newer than these tools is refused with
 * ADVFS_E_BAD_VERSION, whatever else is damaged: a repair would make it one of
 * an old version, and lose what it has.
 *
 * Damaged volumes can be opened too, so what these functions return has only
 * been checked as far as it takes to read it safely.  Finding values that are
 * wrong is the work of advfs_check().
 */
int  advfs_dom_open(advfs_dom_t *dom, char *const paths[], int npaths,
    int flags);
/* Read the maps of the reserved bitfiles (again).  A map with an error
 * keeps the runs in front of it. */
void advfs_dom_load(advfs_dom_t *dom);

/* Find index and size of the volumes again, after their attributes were
 * changed in memory.  Fails if two have the same index. */
int  advfs_dom_identify(advfs_dom_t *dom);
void advfs_dom_close(advfs_dom_t *dom);
advfs_volume_t *advfs_dom_vol(const advfs_dom_t *dom, uint32_t vd);

/* Whether the storage bitmap would rule out the smaller size of the volume, but
 * can be at a wrong place: it does not have the files of the volume itself */
bool advfs_vol_sbm_doubt(advfs_volume_t *v);

/* Where the storage bitmap of volume vd starts if the volume has this many
 * pages.  Nothing else puts it anywhere than mk_compute_layout() of mkfs_advfs,
 * for volume 1, and advfs_format_new_volume() of the module, for all others. */
uint32_t advfs_sbm_place(uint32_t vd, uint32_t pgs);

/* Whether the storage bitmap has the place and the length that it was made
 * with.  The volume has to be loaded. */
bool advfs_vol_sbm_placed(advfs_dom_t *dom, advfs_volume_t *v);

/* Whether a volume says in its superblock that it is in the domain with this
 * id.  One that was taken out keeps its attributes, but not its superblock.
 * True for volume 1, whose superblock is the one of the domain. */
bool advfs_vol_member(advfs_dom_t *dom, const advfs_volume_t *v,
    const advfs_domain_id_t *id);
/* The first volume that is not of the same domain as volume 1, or NULL.  What
 * writes without a check of the domain has to ask.  With sure only one that
 * says that it is part of another domain, not one with a damaged superblock. */
const advfs_volume_t *advfs_dom_foreign(advfs_dom_t *dom, bool sure);
/* Whether there are as many volumes as the domain has.  True if its superblock
 * does not tell. */
bool advfs_dom_complete(advfs_dom_t *dom);

/* One page of a volume.  ADVFS_E_CORRUPT: there is no such page. */
int  advfs_dom_read(advfs_dom_t *dom, uint32_t vd, uint32_t blk, void *buf);
int  advfs_dom_write(advfs_dom_t *dom, uint32_t vd, uint32_t blk,
    const void *buf);
/* Give block dst the content of src.  With disk that is what src has on the
 * disk, even if it was changed as a page of something else. */
int  advfs_dom_copy(advfs_dom_t *dom, uint32_t vd, uint32_t src, uint32_t dst,
    bool disk);
/* Whether two blocks have the same data, with disk what they have on the disk.
 * Also false if one of them cannot be read. */
bool advfs_dom_same(advfs_dom_t *dom, uint32_t vd, uint32_t blk, uint32_t vd2,
    uint32_t blk2, bool disk);
/*
 * Write the changes.  Nothing is written if a read has failed since the
 * domain was opened, even if it worked later: what was decided without that
 * page can be wrong.  Nor if a loop device uses an image by now.
 */
int  advfs_dom_commit(advfs_dom_t *dom);
/* Whether one of the volumes was given to a loop device after it was opened.
 * Says so on stderr. */
bool advfs_dom_in_use(const advfs_dom_t *dom);
/* Bytes of a volume, as advfs_dom_nio() counts them if that fails */
int  advfs_vol_read(advfs_volume_t *v, uint64_t off, void *buf, size_t len);
/* The number of reads that failed */
uint32_t advfs_dom_nio(const advfs_dom_t *dom);
void advfs_dom_discard(advfs_dom_t *dom);
/*
 * Remember the changes from here on, to keep or to undo them together.
 * There is one savepoint; setting it again before that changes nothing.
 */
void advfs_dom_save(advfs_dom_t *dom);
void advfs_dom_keep(advfs_dom_t *dom);
void advfs_dom_undo(advfs_dom_t *dom);

/* A page of a reserved bitfile */
int  advfs_rsv_read(advfs_dom_t *dom, uint32_t vd, enum advfs_rsv file,
    uint32_t page, void *buf);
/* The same as it is on the disk, without the changes in memory */
int  advfs_rsv_read_disk(advfs_dom_t *dom, uint32_t vd, enum advfs_rsv file,
    uint32_t page, void *buf);
int  advfs_rsv_write(advfs_dom_t *dom, uint32_t vd, enum advfs_rsv file,
    uint32_t page, const void *buf);

/* Record of a mcell with a body of at least min bytes, or NULL */
void *advfs_rec_find(const advfs_mcell_t *mc, uint32_t type, size_t min,
    uint32_t *len);

/* Extent maps.  file says which table the mcells are in, RBMT or BMT.  With
 * ADVFS_MAP_ANY_TAG the map goes on in mcells of any file. */
#define ADVFS_MAP_ANY_TAG	0	/* no file has it */
int  advfs_map_load(advfs_dom_t *dom, enum advfs_rsv file,
    const advfs_cell_ref_t *prim, uint32_t tag_num, advfs_map_t *map);
void advfs_map_free(advfs_map_t *map);
/* The run that has a page, NULL behind the end */
const advfs_run_t *advfs_map_run(const advfs_map_t *map, uint32_t page);
/* The block of a page; false for a hole or a page behind the end */
bool advfs_map_find(const advfs_map_t *map, uint32_t page, uint32_t *vd,
    uint32_t *blk);

/*
 * Tag directory.  ADVFS_E_NOENT: there is no such tag.  If a part of the
 * directory cannot be read, a tag there gives that error instead.
 */
int  advfs_tag_read(advfs_dom_t *dom, uint32_t num, advfs_tag_record_t *rec);
int  advfs_tag_write(advfs_dom_t *dom, uint32_t num,
    const advfs_tag_record_t *rec);

/*
 * Read a file.  ADVFS_E_NOENT if the tag is not in use, ADVFS_E_CORRUPT if
 * its primary mcell is not one of this tag.  A damaged map is no error here:
 * see f->map.err.
 */
int  advfs_file_open(advfs_dom_t *dom, uint32_t num, advfs_file_t *f);
/* The same without the tag directory, from the primary mcell */
int  advfs_file_open_cell(advfs_dom_t *dom, const advfs_cell_ref_t *c,
    advfs_file_t *f);
void advfs_file_close(advfs_file_t *f);
/* Read a page of a file, zeros for a hole */
int  advfs_file_page(advfs_dom_t *dom, const advfs_file_t *f, uint32_t page,
    void *buf);
void advfs_attr_decode(const advfs_fs_stat_t *st, advfs_attr_t *a);

/* Directory entries */
typedef struct advfs_dirent {
	uint32_t	page, off, size;
	advfs_tag_t	tag;		/* from the hidden tag */
	uint32_t	tag_num;	/* from the header */
	uint32_t	namelen;
	char		name[ADVFS_DIR_MAX_NAME + 1];
} advfs_dirent_t;

/*
 * Call fn for each name in a directory; it stops when fn returns nonzero,
 * and returns that.  Pages and entries that make no sense are skipped, and
 * *bad says how many there were.
 */
int  advfs_dir_walk(advfs_dom_t *dom, const advfs_file_t *dir,
    int (*fn)(const advfs_dirent_t *de, void *arg), void *arg,
    uint32_t *bad);
/*
 * Decode the entry at off.  Returns 1 for a name, 0 for a free entry, -1 if
 * the size is wrong and nothing behind it can be found, -2 if only the name
 * or the tag is wrong.
 */
int  advfs_dirent_decode(const uint8_t *page, uint32_t off,
    advfs_dirent_t *de);
/*
 * Find the tag of a path from the root directory, or of "#<tag>".
 * ADVFS_E_NOENT only if all of the directory could be read, otherwise
 * ADVFS_E_CORRUPT.
 */
int  advfs_path_lookup(advfs_dom_t *dom, const char *path, uint32_t *tag);

/* A name with everything that is not printable escaped */
const char *advfs_name_str(const char *name, uint32_t len, char *buf,
    size_t sz);

/* A number in decimal or, with 0x, in hex.  False unless all of s is one. */
bool advfs_parse_u32(const char *s, uint32_t *val);

#endif /* _ADVFS_DOM_H_ */
