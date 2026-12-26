/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ods5_file.h -- on-disk structures of version 5 for files, folders, volumes
 * and free space
 *
 * All of them are in blocks with the header of ods5.h, or in records of cells.
 * Numbers are little-endian. Writers set spare fields to zero, and readers
 * ignore them.
 */

#ifndef _ADVFS_ODS5_FILE_H
#define _ADVFS_ODS5_FILE_H

#include "advfs_compat.h"
#include "ods5.h"

/* ------------------------------------------------------------------ */
/* Pieces of a file                                                   */
/* ------------------------------------------------------------------ */

/*
 * A piece goes from its offset to the offset of the next entry. at is an
 * address as in ods5.h with marks in the upper bits. A list in a cell ends with
 * an entry that has 0 there, and its offset is the end of the last piece.
 */
typedef struct {
	uint64_t	off;		/* off 0: in the file, blocks */
	uint64_t	at;		/* off 8 */
} __attribute__((packed)) advfs5_extent_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_extent_t) == 16, advfs5_extent_sz);
ADVFS_STATIC_ASSERT(offsetof(advfs5_extent_t, at) == 8, advfs5_extent_o8);

#define ADVFS5_EXT_ADDR		((1ULL << 60) - 1)
#define ADVFS5_EXT_HOLE		(1ULL << 60)	/* no volume and no block */
#define ADVFS5_EXT_UNWRITTEN	(1ULL << 61)	/* reads as zeros */
#define ADVFS5_EXT_SHARED	(1ULL << 62)	/* not used before snapshots */

/* After the header of a tree block. Then come entries of 16 bytes, in a leaf
 * those above, and else the first key and the address of each child. */
typedef struct {
	uint16_t	type;		/* off 0: ADVFS5_TREE_ */
	uint8_t		version;	/* off 2: 1 */
	uint8_t		level;		/* off 3: 0 is a leaf */
	uint32_t	count;		/* off 4: entries */
	uint64_t	first;		/* off 8: key */
	uint64_t	end;		/* off 16: in a leaf the end of its last
					 * piece, else the first key of the
					 * right neighbour or all ones */
	uint64_t	right;		/* off 24: address, or 0 */
	uint8_t		spare[32];	/* off 32 */
} __attribute__((packed)) advfs5_tree_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_tree_t) == 64, advfs5_tree_sz);

#define ADVFS5_TREE_EXTENTS	1U	/* 3 to 6 are kept for later ones */
#define ADVFS5_TREE_NAMES	2U	/* the index of a folder */
#define ADVFS5_TREE_VERSION	1U
#define ADVFS5_TREE_MAX_HEIGHT	8U

/*
 * The index of a folder. The entries of a leaf are the key of a name and the number
 * of the block in the folder that has it. The key is the lowest 48 bits of the hash
 * of the name, and the position of the name among those with the same hash, from 0
 * without a gap. Above the leaves the first entry has the key 0, and stands for all
 * from where the block begins. Only the parent knows where that is: first, end and
 * right are 0. No block is without entries.
 */
#define ADVFS5_INDEX_MAX_HEIGHT	6U
#define ADVFS5_INDEX_POS_BITS	16U
#define ADVFS5_INDEX_MAX_SAME	0xFFFFU	/* names with the same hash */
#define ADVFS5_INDEX_MAX_BLK	((1ULL << 51) - 1)

/* ------------------------------------------------------------------ */
/* Cells                                                              */
/* ------------------------------------------------------------------ */

/*
 * The address of a cell: the cell in bits 0 to 6, the block of the cell file in
 * bits 7 to 51, the volume in bits 52 to 59, and 0 in the others.
 */
#define ADVFS5_CELL_BITS	7U
#define ADVFS5_CELL_BLK_BITS	45U
#define ADVFS5_CELL_MAX_PER_BLK	(1U << ADVFS5_CELL_BITS)

#define ADVFS5_CELL_SIZE	496U
#define ADVFS5_CELL_ROOM	456U	/* for records */

/* Cell n of a block is at byte 128 + n * 496 */
typedef struct {
	uint64_t	file;		/* off 0: number of the owner */
	uint64_t	fileset;	/* off 8: 0 for metadata of the
					 * filesystem itself */
	uint64_t	next;		/* off 16: address of the next cell of
					 * the file, or 0 */
	uint32_t	reuse;		/* off 24: of the owner */
	uint16_t	place;		/* off 28: in the chain, from 0 */
	uint16_t	used;		/* off 30: bytes of records */
	uint8_t		kind;		/* off 32: ADVFS5_CELL_ */
	uint8_t		spare[7];	/* off 33 */
	uint8_t		recs[ADVFS5_CELL_ROOM];	/* off 40 */
} __attribute__((packed)) advfs5_cell_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_cell_t) == ADVFS5_CELL_SIZE, advfs5_cell_sz);
ADVFS_STATIC_ASSERT(offsetof(advfs5_cell_t, reuse) == 24, advfs5_cell_o24);
ADVFS_STATIC_ASSERT(offsetof(advfs5_cell_t, recs) == 40, advfs5_cell_o40);

#define ADVFS5_CELL_FREE	0U
#define ADVFS5_CELL_FIRST	1U
#define ADVFS5_CELL_MORE	2U

/* At the start of a record, which takes a multiple of 8 bytes */
typedef struct {
	uint16_t	type;		/* off 0: ADVFS5_CR_ */
	uint16_t	len;		/* off 2: with these 8 bytes, without
					 * zeros at the end up to 8 bytes */
	uint8_t		version;	/* off 4: 1 for all of them */
	uint8_t		unknown;	/* off 5: ADVFS5_UNKNOWN_ */
	uint8_t		spare[2];	/* off 6 */
} __attribute__((packed)) advfs5_cellrec_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_cellrec_t) == 8, advfs5_cellrec_sz);

#define ADVFS5_CR_FILE		1U	/* always the first one of a file */
#define ADVFS5_CR_EXTENTS	2U	/* a list */
#define ADVFS5_CR_ROOT		3U	/* or a tree */
#define ADVFS5_CR_DATA		4U	/* of a tiny file or a symbolic link */
#define ADVFS5_CR_ATTR		5U
#define ADVFS5_CR_ATTR_MORE	6U	/* first record of the next cell */
#define ADVFS5_CR_FILESET	7U	/* in the first cell of a file
					 * directory */
#define ADVFS5_CR_VOLUME	8U	/* in fixed cell 5 */
#define ADVFS5_CR_FS		9U	/* in fixed cell 6 of volume 1 */
#define ADVFS5_CR_VOLS		10U	/* there and in its chain */
#define ADVFS5_CR_RESERVED	11U	/* in fixed cell 5 */
#define ADVFS5_CR_INDEX		12U	/* the root of the index of a folder,
					 * with ADVFS5_UNKNOWN_READ */
#define ADVFS5_CR_VERSION	1U

/* What code may do that does not know a record. All other values are as 0. */
#define ADVFS5_UNKNOWN_REFUSE	0U	/* not use the file. Always so for a
					 * newer version of the types above,
					 * other than attributes. */
#define ADVFS5_UNKNOWN_READ	1U	/* read it */
#define ADVFS5_UNKNOWN_KEEP	2U	/* change it too, and keep the record as
					 * it is, which has no blocks */

/* The records below follow the 8 bytes. Times are seconds since 1970 with a
 * sign, and nanoseconds. */
typedef struct {
	uint64_t	size;		/* off 0: bytes */
	uint64_t	blks;		/* off 8: in use, with those of
					 * attributes */
	uint64_t	atime;		/* off 16 */
	uint64_t	mtime;		/* off 24 */
	uint64_t	ctime;		/* off 32 */
	uint64_t	btime;		/* off 40: 0 with btime_ns 0 is not
					 * known */
	uint32_t	atime_ns;	/* off 48 */
	uint32_t	mtime_ns;	/* off 52 */
	uint32_t	ctime_ns;	/* off 56 */
	uint32_t	btime_ns;	/* off 60 */
	uint64_t	change;		/* off 64: goes up with every change */
	uint64_t	extents;	/* off 72: in the list, without its end,
					 * or in the tree */
	uint64_t	parent;		/* off 80: number of the folder, for
					 * other files than folders that of
					 * their first name */
	uint32_t	parent_reuse;	/* off 88 */
	uint32_t	nlink;		/* off 92 */
	uint32_t	uid;		/* off 96 */
	uint32_t	gid;		/* off 100 */
	uint32_t	project;	/* off 104 */
	uint16_t	mode;		/* off 108 */
	uint16_t	spare1;		/* off 110 */
	uint32_t	flags;		/* off 112: ADVFS5_FL_ */
	uint32_t	major;		/* off 116: of a device */
	uint32_t	minor;		/* off 120 */
	uint32_t	extsize;	/* off 124: smallest piece to allocate,
					 * in blocks, or 0 */
	uint8_t		spare2[32];	/* off 128 */
} __attribute__((packed)) advfs5_file_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_file_t) == 160, advfs5_file_sz);
ADVFS_STATIC_ASSERT(offsetof(advfs5_file_t, atime_ns) == 48, advfs5_file_o48);
ADVFS_STATIC_ASSERT(offsetof(advfs5_file_t, parent) == 80, advfs5_file_o80);
ADVFS_STATIC_ASSERT(offsetof(advfs5_file_t, mode) == 108, advfs5_file_o108);
ADVFS_STATIC_ASSERT(offsetof(advfs5_file_t, extsize) == 124, advfs5_file_o124);

/* Code that does not know one of the marks may only read the file */
#define ADVFS5_FL_APPEND	0x01U
#define ADVFS5_FL_IMMUTABLE	0x02U
#define ADVFS5_FL_SYNC		0x04U
#define ADVFS5_FL_NOATIME	0x08U
#define ADVFS5_FL_DIRSYNC	0x10U
#define ADVFS5_FL_PROJINHERIT	0x20U
#define ADVFS5_FL_NODUMP	0x40U
#define ADVFS5_FL_KNOWN		0x7FU

/* The type of a file, in the upper 4 bits of mode and in folders */
#define ADVFS5_FT_FIFO		1U
#define ADVFS5_FT_CHR		2U
#define ADVFS5_FT_DIR		4U
#define ADVFS5_FT_BLK		6U
#define ADVFS5_FT_REG		8U
#define ADVFS5_FT_LNK		10U
#define ADVFS5_FT_SOCK		12U
#define ADVFS5_FT_SHIFT		12U

typedef struct {
	uint64_t	root;		/* off 0: address of a block */
	uint8_t		height;		/* off 8: 1 if the root is a leaf */
	uint8_t		type;		/* off 9: ADVFS5_TREE_ */
	uint8_t		hash;		/* off 10: of an index, ADVFS5_HASH_ */
	uint8_t		state;		/* off 11: of an index, ADVFS5_INDEX_ */
	uint8_t		spare[4];	/* off 12 */
	uint64_t	count;		/* off 16: entries in all leaves. An
					 * index without any has no root. */
} __attribute__((packed)) advfs5_root_t;

/* No tree has as many entries: a file ends before 2^63, a piece of it has at least
 * 4 KiB, and a name in a folder more than 8 bytes */
#define ADVFS5_TREE_MAX_COUNT	(1ULL << 60)

#define ADVFS5_INDEX_GOOD	0U
#define ADVFS5_INDEX_OLD	1U	/* it is not kept up any more, and only
					 * tells which blocks it has */

ADVFS_STATIC_ASSERT(sizeof(advfs5_root_t) == 24, advfs5_root_sz);

/* A part of the contents of a tiny file, or of the value of an attribute. The
 * bytes follow. */
typedef struct {
	uint32_t	off;		/* off 0: bytes */
	uint32_t	spare;		/* off 4 */
} __attribute__((packed)) advfs5_part_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_part_t) == 8, advfs5_part_sz);

/* Tiny files have up to half a block, and never more than this. Targets of
 * symbolic links are here too. */
#define ADVFS5_DATA_MAX		4096U

/* The name follows, zeros up to 8 bytes, and the value or as much of it as fits.
 * With ADVFS5_ATTR_BLKS there are entries of pieces in its place, without holes
 * and with an end. Those go on in the next cell in the same way, but no entry is
 * divided. */
typedef struct {
	uint8_t		space;		/* off 0: ADVFS5_ATTR_ */
	uint8_t		name_len;	/* off 1: 0 for access lists */
	uint16_t	flags;		/* off 2 */
	uint32_t	value_len;	/* off 4 */
	uint32_t	crc32c;		/* off 8: of the value */
	uint32_t	spare;		/* off 12 */
} __attribute__((packed)) advfs5_attr_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_attr_t) == 16, advfs5_attr_sz);
ADVFS_STATIC_ASSERT(offsetof(advfs5_attr_t, value_len) == 4, advfs5_attr_o4);

#define ADVFS5_ATTR_USER	1U
#define ADVFS5_ATTR_TRUSTED	2U
#define ADVFS5_ATTR_SECURITY	3U
#define ADVFS5_ATTR_ACL		4U
#define ADVFS5_ATTR_ACL_DEFAULT	5U
#define ADVFS5_ATTR_BLKS	0x1U
#define ADVFS5_ATTR_MAX_VALUE	65536U

typedef struct {
	uint8_t		name[64];	/* off 0: UTF-8, zeros at the end */
	uint64_t	files;		/* off 64 */
	uint64_t	blks;		/* off 72 */
	uint64_t	blks_hard;	/* off 80: 0 is no limit */
	uint64_t	blks_soft;	/* off 88 */
	uint64_t	files_hard;	/* off 96 */
	uint64_t	files_soft;	/* off 104 */
	uint32_t	flags;		/* off 112: ADVFS5_FSET_ */
	uint32_t	spare;		/* off 116 */
	uint64_t	snap_of;	/* off 120: not used before snapshots */
	uint64_t	btime;		/* off 128 */
	uint64_t	blks_until;	/* off 136: end of the grace time, or
					 * 0 */
	uint64_t	files_until;	/* off 144 */
	uint32_t	blks_grace;	/* off 152: seconds */
	uint32_t	files_grace;	/* off 156 */
} __attribute__((packed)) advfs5_fileset_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_fileset_t) == 160, advfs5_fileset_sz);
ADVFS_STATIC_ASSERT(offsetof(advfs5_fileset_t, flags) == 112,
    advfs5_fileset_o112);
ADVFS_STATIC_ASSERT(offsetof(advfs5_fileset_t, blks_until) == 136,
    advfs5_fileset_o136);

/* Code that does not know one of the marks does not use the fileset */
#define ADVFS5_FSET_USRQUOTA	0x1U
#define ADVFS5_FSET_GRPQUOTA	0x2U
#define ADVFS5_FSET_PRJQUOTA	0x4U
#define ADVFS5_FSET_READONLY	0x8U
#define ADVFS5_FSET_KNOWN	0xFU

typedef struct {
	uint64_t	reserve;	/* off 0: blocks for metadata, deletes
					 * and conversions */
	uint16_t	vd_index;	/* off 8 */
	uint16_t	nr_vols;	/* off 10: only for messages */
	uint32_t	spare1;		/* off 12 */
	uint64_t	member;		/* off 16: as in the volume header */
	uint8_t		spare2[40];	/* off 24 */
} __attribute__((packed)) advfs5_volume_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_volume_t) == 64, advfs5_volume_sz);

typedef struct {
	uint64_t	next_member;	/* off 0 */
	uint64_t	btime;		/* off 8 */
	uint32_t	btime_ns;	/* off 16 */
	uint16_t	nr_vols;	/* off 20 */
	uint16_t	spare1;		/* off 22 */
	uint8_t		name[64];	/* off 24: UTF-8, zeros at the end */
	uint8_t		spare2[40];	/* off 88 */
} __attribute__((packed)) advfs5_fs_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_fs_t) == 128, advfs5_fs_sz);

/* A part of the table of volumes. count entries follow, by volume number. */
typedef struct {
	uint16_t	first;		/* off 0: number of the first entry */
	uint16_t	count;		/* off 2 */
	uint32_t	spare;		/* off 4 */
} __attribute__((packed)) advfs5_vols_t;

typedef struct {
	uint16_t	vd_index;	/* off 0 */
	uint16_t	state;		/* off 2: ADVFS5_VOL_ */
	uint32_t	spare1;		/* off 4 */
	uint64_t	blk_cnt;	/* off 8 */
	uint64_t	member;		/* off 16 */
	uint8_t		spare2[16];	/* off 24 */
} __attribute__((packed)) advfs5_vol_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_vols_t) == 8, advfs5_vols_sz);
ADVFS_STATIC_ASSERT(sizeof(advfs5_vol_t) == 40, advfs5_vol_sz);
ADVFS_STATIC_ASSERT(offsetof(advfs5_vol_t, member) == 16, advfs5_vol_o16);

#define ADVFS5_VOL_IN_USE	1U
#define ADVFS5_VOL_ADDING	2U
#define ADVFS5_VOL_REMOVING	3U
#define ADVFS5_VOLS_PER_REC	11U

/* All zero until features need it */
typedef struct {
	uint8_t		spare[64];
} __attribute__((packed)) advfs5_reserved_t;

/*
 * The header of a volume names block 1 of the cell file. These cells in it have
 * a fixed use, and the files there have fileset 0 and ADVFS5_FIXED_FILE() as
 * their number.
 */
#define ADVFS5_FIXED_BLK	1U
#define ADVFS5_FIXED_CELLS	0U	/* the cell file */
#define ADVFS5_FIXED_BITMAP	1U
#define ADVFS5_FIXED_SUMMARY	2U
#define ADVFS5_FIXED_WORK	3U	/* on volume 1 */
#define ADVFS5_FIXED_FILESETS	4U	/* on volume 1: directory of filesets */
#define ADVFS5_FIXED_VOLUME	5U	/* not a file */
#define ADVFS5_FIXED_FS		6U	/* on volume 1, not a file */
#define ADVFS5_FIXED_COUNT	8U
#define ADVFS5_FIXED_FILE(vd, cell)	((uint64_t)(vd) * 256 + (cell))

/* The file directory of a fileset has fileset 0 and this number */
#define ADVFS5_DIRECTORY_FILE(fileset)	((1ULL << 32) + (fileset))
#define ADVFS5_MAX_FILESET	0xFFFFFFFFU

/* ------------------------------------------------------------------ */
/* File directory                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
	uint64_t	cell;		/* off 0: address of the first cell, 0
					 * if the number is free */
	uint32_t	reuse;		/* off 8: of the present or the last
					 * file with this number */
	uint32_t	spare;		/* off 12 */
} __attribute__((packed)) advfs5_filenum_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_filenum_t) == 16, advfs5_filenum_sz);

#define ADVFS5_MAX_REUSE	0xFFFFFFFFU	/* then the number is not used
						 * again */
#define ADVFS5_FILE_ROOT	2U
#define ADVFS5_FILE_USRQUOTA	3U
#define ADVFS5_FILE_GRPQUOTA	4U
#define ADVFS5_FILE_PRJQUOTA	5U
#define ADVFS5_FILE_FIRST	16U	/* for programs */

/* ------------------------------------------------------------------ */
/* Folders                                                            */
/* ------------------------------------------------------------------ */

/* After the header of a folder block. Then come entries up to its end. */
typedef struct {
	uint16_t	largest;	/* off 0: length of the largest free
					 * entry, or 0 */
	uint8_t		spare[14];	/* off 2 */
} __attribute__((packed)) advfs5_folder_t;

/* The name follows, without a zero, and zeros up to 8 bytes */
typedef struct {
	uint64_t	file;		/* off 0: 0 if the entry is free */
	uint32_t	reuse;		/* off 8 */
	uint16_t	len;		/* off 12: a multiple of 8 */
	uint8_t		name_len;	/* off 14 */
	uint8_t		type;		/* off 15: ADVFS5_FT_ */
} __attribute__((packed)) advfs5_dirent_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_folder_t) == 16, advfs5_folder_sz);
ADVFS_STATIC_ASSERT(sizeof(advfs5_dirent_t) == 16, advfs5_dirent_sz);
ADVFS_STATIC_ASSERT(offsetof(advfs5_dirent_t, len) == 12, advfs5_dirent_o12);

#define ADVFS5_NAME_MAX		255U

/* ------------------------------------------------------------------ */
/* Free space, unfinished work, quotas                                */
/* ------------------------------------------------------------------ */

/* Level 0 of the summary: an entry for each block of the bitmap. A set bit there
 * is a block in use, the lowest bit of the first byte is the first block. */
typedef struct {
	uint32_t	free;		/* off 0: blocks */
	uint32_t	longest;	/* off 4: free run */
	uint32_t	head;		/* off 8: free run at the start */
	uint32_t	tail;		/* off 12: free run at the end */
	uint32_t	runs;		/* off 16 */
	uint32_t	flags;		/* off 20: ADVFS5_AREA_ */
} __attribute__((packed)) advfs5_area_t;

#define ADVFS5_AREA_TREES	0x1U	/* some of it are tree blocks */

/* The levels above: an entry for each block of the level below */
typedef struct {
	uint64_t	free;		/* off 0 */
	uint32_t	longest;	/* off 8: inside of one area */
	uint32_t	flags;		/* off 12 */
} __attribute__((packed)) advfs5_areas_t;

/* Block 0 of the summary, after the header of the block. Level n starts at
 * block ADVFS5_SUM_BLK(n). */
typedef struct {
	uint32_t	version;	/* off 0: 1 */
	uint8_t		levels;		/* off 4: 1 to 5 */
	uint8_t		spare[3];	/* off 5 */
	uint64_t	count;		/* off 8: entries in level 0 */
} __attribute__((packed)) advfs5_summary_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_area_t) == 24, advfs5_area_sz);
ADVFS_STATIC_ASSERT(sizeof(advfs5_areas_t) == 16, advfs5_areas_sz);
ADVFS_STATIC_ASSERT(sizeof(advfs5_summary_t) == 16, advfs5_summary_sz);

#define ADVFS5_SUM_VERSION	1U
#define ADVFS5_SUM_MAX_LEVELS	5U
#define ADVFS5_SUM_BLK(level)	(((uint64_t)(level) + 1) << 32)

/* An entry in the list of unfinished work */
typedef struct {
	uint64_t	file;		/* off 0: 0 if the entry is free */
	uint32_t	reuse;		/* off 8 */
	uint16_t	kind;		/* off 12: ADVFS5_WORK_ */
	uint16_t	spare;		/* off 14 */
	uint64_t	size;		/* off 16: new one, for a truncate */
	uint64_t	fileset;	/* off 24 */
} __attribute__((packed)) advfs5_work_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_work_t) == 32, advfs5_work_sz);

#define ADVFS5_WORK_DELETE	1U
#define ADVFS5_WORK_TRUNCATE	2U

/* For an id. That of id 0 has no limits, and grace times in seconds in the last
 * two fields. */
typedef struct {
	uint64_t	blks;		/* off 0 */
	uint64_t	blks_hard;	/* off 8 */
	uint64_t	blks_soft;	/* off 16 */
	uint64_t	files;		/* off 24 */
	uint64_t	files_hard;	/* off 32 */
	uint64_t	files_soft;	/* off 40 */
	uint64_t	blks_until;	/* off 48 */
	uint64_t	files_until;	/* off 56 */
} __attribute__((packed)) advfs5_quota_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_quota_t) == 64, advfs5_quota_sz);

#endif /* _ADVFS_ODS5_FILE_H */
