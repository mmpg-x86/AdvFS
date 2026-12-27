/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ods_tru64.h -- what is different on volumes made by Tru64 UNIX.
 *
 * Their versions 3 and 4 have the mcells, BMT pages, tag directories and
 * directories of ods.h.  But a block number counts 512 bytes there, a page has
 * 16 of these, and the records here have another layout or are not in use on
 * our volumes at all.  Sizes and padding are those of the Alpha.  The names
 * are those of ods.h where a field is the same.
 *
 * was: bs_ods.h, bs_public.h and fs_dir.h
 */

#ifndef _ADVFS_ODS_TRU64_H_
#define _ADVFS_ODS_TRU64_H_

#include "advfs/ods.h"

#define ADVFS_T64_PG_BLKS	16	/* blocks of 512 bytes in a page */
#define ADVFS_T64_RBMT_VERSION	4	/* reserved files have a BMT of their own */
/* Tru64 makes a volume of version 2 one of 3 when it is mounted, but only in
 * page 0 of the BMT.  The others keep the 2.  Nothing else is different, but for
 * the heads of the groups of frags. */
#define ADVFS_T64_OLD_VERSION	2
#define ADVFS_T64_FRAG_MAX	7	/* KB in the largest frag */

/*
 * A reserved file has the tag -(volume * ADVFS_T64_RSVD_TAGS + cell).  Its
 * primary mcell is that cell of the first page of the RBMT, or in version 3 of
 * the BMT, which has a fixed place on the volume.
 */
#define ADVFS_T64_RSVD_TAGS	6U
#define ADVFS_T64_CELL_RBMT	0U	/* version 3: the BMT */
#define ADVFS_T64_CELL_SBM	1U	/* storage bitmap */
#define ADVFS_T64_CELL_SETDIR	2U	/* tag directory of the filesets */
#define ADVFS_T64_CELL_BMT	4U	/* only in version 4 */

/* More record types */
#define ADVFS_T64_SHADOW_XTNTS	6	/* advfs_t64_shadow_t */
#define ADVFS_T64_FREE_LIST	7	/* first page with free mcells */
#define ADVFS_T64_DEL_LIST	14	/* files that are being deleted */
#define ADVFS_T64_INDEX_FILE	250	/* this file is the index of a directory */
#define ADVFS_T64_FS_DATA	254	/* target of a short symlink */

/* The extent map of a file (was: bsXtntRT) */
typedef struct advfs_t64_xtnts {
	uint32_t         type;		/* off  0: ADVFS_BSXMT_* */
	uint32_t         chainVdIndex;	/* off  4 */
	advfs_mcell_id_t chainMCId;	/* off  8 */
	uint32_t         rsvd[2];	/* off 12 */
	uint32_t         blksPerPage;	/* off 20 */
	uint32_t         segmentSize;	/* off 24: pages in a row on a stripe */
	uint32_t         delLink[2];	/* off 28 */
	uint32_t         delRst[5];	/* off 36: has padding, unlike ours */
	advfs_prim_xt_t  firstXtnt;	/* off 56 */
} __attribute__((packed)) advfs_t64_xtnts_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_t64_xtnts_t) == 76, advfs_t64_xtnts_sz);

/* The first extents of a stripe, or in version 3 of any file (was:
 * bsShadowXtntT).  ADVFS_BSR_XTRA_XTNTS records go on with them. */
#define ADVFS_T64_SHADOW_CNT	31

typedef struct advfs_t64_shadow {
	uint16_t       allocVdIndex;	/* off 0 */
	uint16_t       mcellCnt;	/* off 2 */
	uint16_t       blksPerPage;	/* off 4 */
	uint16_t       xCnt;		/* off 6: valid entries in bsXA */
	advfs_extent_t bsXA[ADVFS_T64_SHADOW_CNT];	/* off 8 */
} __attribute__((packed)) advfs_t64_shadow_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_t64_shadow_t) == 256, advfs_t64_shadow_sz);

/* ADVFS_BSR_ATTR: the first part of the attributes of a bitfile (was:
 * bsBfAttrT) */
#define ADVFS_T64_BSRA_INVALID	0
#define ADVFS_T64_BSRA_CREATING	1
#define ADVFS_T64_BSRA_DELETING	2
#define ADVFS_T64_BSRA_VALID	3

typedef struct advfs_t64_attr {
	uint32_t state;			/* off  0: ADVFS_T64_BSRA_* */
	uint32_t bfPgSz;		/* off  4: blocks in a page */
	uint32_t transitionId;		/* off  8 */
	uint32_t cloneId;		/* off 12: 0: not a clone, or shared */
	uint32_t cloneCnt;		/* off 16 */
	uint32_t maxClonePgs;		/* off 20: pages of it that the clone
					 * can have from the original */
	uint16_t deleteWithClone;	/* off 24 */
	uint16_t outOfSyncClone;	/* off 26: pages were not saved */
} __attribute__((packed)) advfs_t64_attr_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_t64_attr_t) == 28, advfs_t64_attr_sz);

/* ADVFS_BMTR_FS_STAT (was: statT) */
typedef struct advfs_t64_stat {
	advfs_tag_t ino;		/* off  0 */
	uint32_t    mode;		/* off  8 */
	uint32_t    uid;		/* off 12 */
	uint32_t    gid;		/* off 16 */
	uint32_t    rdev;		/* off 20: 12 bits major, 20 minor */
	int64_t     size;		/* off 24 */
	int32_t     atime, uatime;	/* off 32 */
	int32_t     mtime, umtime;	/* off 40 */
	int32_t     ctime, uctime;	/* off 48 */
	uint32_t    flags;		/* off 56 */
	advfs_tag_t dir_tag;		/* off 60 */
	uint32_t    fragSlot;		/* off 68: KB in the frag file */
	uint32_t    fragType;		/* off 72: KB in the frag, 0: none */
	uint32_t    nlink;		/* off 76: 16 bits in version 3 */
	uint32_t    fragPage;		/* off 80: the page that is a frag */
	uint32_t    unused;		/* off 84 */
} __attribute__((packed)) advfs_t64_stat_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_t64_stat_t) == 88, advfs_t64_stat_sz);

/* Head of a property list entry in version 3, whose data records have no
 * numbers either.  Version 4 has advfs_pl_head_t and advfs_pl_data_t. */
typedef struct advfs_t64_pl_head_v3 {
	uint64_t flags;			/* off  0: ADVFS_PL_* */
	uint32_t namelen;		/* off  8: with the NUL */
	uint32_t valuelen;		/* off 12 */
} __attribute__((packed)) advfs_t64_pl_head_v3_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_t64_pl_head_v3_t) == 16,
    advfs_t64_pl_head_v3_sz);

/*
 * The log.  Its pages and the headers of the records are in ods.h.  A record is
 * written at the end of each part of a transaction: advfs_t64_done_t, then the
 * undo, root done and operational redo data of an agent, each filled up to
 * whole words, and then for each changed page an advfs_t64_redo_t, its table of
 * ranges, and the bytes of the ranges.  The bytes of a range begin with the same
 * alignment in a word that they have in the page.
 */
#define ADVFS_T64_LOG_DONE	1U	/* the only type of a record */
#define ADVFS_T64_PASS_DATA	2U	/* reserved files, then all others */
#define ADVFS_T64_PASS_RBMT	3U	/* before that, only pages of the RBMT */

typedef struct advfs_t64_done {
	uint32_t type;			/* off  0: ADVFS_T64_LOG_DONE */
	int8_t   level;			/* off  4: 0: the root, the last one */
	uint8_t  pass;			/* off  5: ADVFS_T64_PASS_* */
	int16_t  member;		/* off  6 */
	uint32_t id;			/* off  8: of the transaction */
	advfs_domain_id_t dmn;		/* off 12 */
	advfs_log_rec_addr_t redo;	/* off 20: recovery starts there */
	uint32_t agent;			/* off 28 */
	uint32_t undo_bytes;		/* off 32 */
	uint32_t root_done_bytes;	/* off 36 */
	uint32_t op_redo_bytes;		/* off 40 */
} __attribute__((packed)) advfs_t64_done_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_t64_done_t) == 44, advfs_t64_done_sz);
/* was: ftxDoneLRT */

typedef struct advfs_t64_range {
	uint32_t off;			/* off 0: in the page */
	uint32_t len;			/* off 4: bytes */
} __attribute__((packed)) advfs_t64_range_t;
/* was: ftxRecXT */

typedef struct advfs_t64_redo {
	advfs_tag_t set_tag;		/* off  0: -2 for a tag directory */
	advfs_tag_t tag;		/* off  8: negative: a reserved file */
	uint32_t page;			/* off 16 */
	uint32_t count;			/* off 20: ranges, they come next */
} __attribute__((packed)) advfs_t64_redo_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_t64_redo_t) == 24, advfs_t64_redo_sz);
/* was: ftxRecRedoT */

/*
 * The frag file of a fileset consists of groups of 16 pages.  The first KB of
 * a group is this header, the others are frags of one size (was: grpHdrT).
 */
#define ADVFS_T64_FRAG_GRP_PGS	16U
#define ADVFS_T64_FRAG_GRP_KB	128U	/* slots for frags, of 1 KB each */
#define ADVFS_T64_FRAG_NULL	0xffffU	/* end of freeList */

typedef struct advfs_t64_frag_hdr {
	uint32_t nextFreeFrag;		/* off  0: only used with version 0 */
	uint32_t lastFreeFrag;		/* off  4: the same */
	uint32_t nextFreeGrp;		/* off  8: a page, or 0xffffffff */
	uint32_t self;			/* off 12: page of this header */
	uint32_t fragType;		/* off 16: KB in a frag, 0: none yet */
	int32_t  freeFrags;		/* off 20 */
	advfs_bfset_id_t setId;		/* off 24 */
	uint32_t version;		/* off 40: 0 before version 3 */
	uint32_t firstFrag;		/* off 44: slot in the file */
	/* A list of the free frags: slot 0 has the first one */
	uint16_t freeList[ADVFS_T64_FRAG_GRP_KB];	/* off 48 */
} __attribute__((packed)) advfs_t64_frag_hdr_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_t64_frag_hdr_t) == 304,
    advfs_t64_frag_hdr_sz);

#endif /* _ADVFS_ODS_TRU64_H_ */
