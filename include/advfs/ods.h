/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AdvFS on-disk structures (ODS)
 *
 * ALL on-disk struct definitions live here and ONLY here.
 * Both userspace tools and the kernel module #include this file.
 *
 * Rules:
 *   - Only <stdint.h>, <stddef.h>, <stdbool.h> allowed
 *   - All on-disk structs are __attribute__((packed))
 *   - On-disk format is LITTLE-ENDIAN (native Tru64/Alpha); use
 *     ADVFS_R*()/ADVFS_W*() macros from ods_endian.h to read/write
 *     multi-byte fields on big-endian hosts
 *   - Each struct has an ADVFS_STATIC_ASSERT for its exact byte size
 *   - See ods_validate.h for per-struct validation functions
 *
 * Original type mapping: docs/30_netbsd_port/naming_map.md
 * ODS spec: docs/10_ods/structures/
 * Reference: src/sys/external/gpl2/msfs/dist/msfs/bs_ods.h (bsXxxT names)
 *            src/sys/external/gpl2/msfs/dist/msfs/bs_public.h (primitive types)
 */

#ifndef _ADVFS_ODS_H_
#define _ADVFS_ODS_H_

#include "advfs_compat.h"

/* ------------------------------------------------------------------ */
/* On-disk layout constants (from bs_ods.h)                           */
/* ------------------------------------------------------------------ */

/* Block 0-15: disk label and UFS boot blocks (not used by AdvFS).    */
/* Block 16-19: fake superblock (satisfies UFS tools).                */
/* Block 20-31: unused.                                               */
/* Block 32+: first block available for AdvFS data.                   */
#define MSFS_RESERVED_BLKS	32	/* first AdvFS-usable block */
#define MSFS_FAKE_SB_BLK	16	/* fake superblock at block 16 */
#define MSFS_MAGIC_OFFSET	1372	/* byte offset of magic in fake sb */
#define MSFS_MAGIC		0x11081953U	/* AdvFS/MSFS magic number */
/* Version 5 has its own, so that code which only knows the versions before it
 * does not take it for one of them. Nothing here can read it yet. */
#define ADVFS_MAGIC_V5		0x53466441U	/* "AdFS" on disk */

/* ODS version constants (was: bfdVersionT / FIRST/LAST_VALID_FS_VERSION) */
#define BFD_ODS_LAST_VERSION		4  /* current ODS version (5-bit: max 31) */
#define FIRST_VALID_FS_VERSION		3  /* oldest supported on-disk version */
#define LAST_VALID_FS_VERSION		4  /* newest supported on-disk version */
#define FIRST_RBMT_VERSION		4  /* first version using the RBMT file */

/* Page/block geometry (from bs_public.h) */
#define ADVFS_PGSZ		8192	/* AdvFS page size in bytes */
#define ADVFS_PGSZ_IN_BLKS	16	/* 512-byte blocks per AdvFS page */
#define ADVFS_BS_BLKSIZE	512	/* disk block size in bytes */

/* Extent sentinel values (from bs_ods.h) */
#define ADVFS_XTNT_TERM		0xFFFFFFFFU  /* terminates an extent map */
#define ADVFS_PERM_HOLE_START	0xFFFFFFFEU  /* permanent hole in a clone */

/* BMT record type codes (was: BSR_* in bs_ods.h / bs_public.h) */
#define ADVFS_BSR_NIL		0   /* nil / unused record */
#define ADVFS_BSR_XTNTS		1   /* primary extent map (advfs_extent_rec_t) */
#define ADVFS_BSR_ATTR		2   /* bitfile attributes */
#define ADVFS_BSR_VD_ATTR	3   /* volume attributes (advfs_vol_attr_t) */
#define ADVFS_BSR_DMN_ATTR	4   /* domain attributes (advfs_domain_attr_t) */
#define ADVFS_BSR_XTRA_XTNTS	5   /* extra extent records */
#define ADVFS_BSR_BFS_ATTR	8   /* fileset attributes (advfs_fileset_entry_t) */
#define ADVFS_BSR_DMN_MATTR	15  /* domain mutable attributes */
#define ADVFS_BSR_PROPLIST_HEAD	19  /* property list entry (advfs_pl_head_t) */
#define ADVFS_BSR_PROPLIST_DATA	20  /* more of an entry (advfs_pl_data_t) */
#define ADVFS_BSR_MAX		23  /* highest defined record type */

/* BMT page / mcell geometry */
/* BSPG_CELLS = (ADVFS_PGSZ - (3*sizeof(uint32)+sizeof(bfMCIdT))) / sizeof(bsMC)
 *            = (8192 - 16) / 292 = 28                                */
#define ADVFS_BSPG_CELLS	28   /* mcells per BMT page */
/* BSC_R_SZ = 292 - sizeof(bfMCIdT) - 2*sizeof(bfTagT) - 2*sizeof(uint16)
 *          = 292 - 4 - 16 - 4 = 268                                  */
#define ADVFS_BSC_R_SZ		268  /* record bytes available per mcell */
/* BMT_XTNTS = 2 (extent descriptors in the primary extent record)    */
#define ADVFS_BMT_XTNTS		2    /* extent entries in advfs_prim_xt_t */

/* ------------------------------------------------------------------ */
/* Primitive on-disk types                                             */
/* ------------------------------------------------------------------ */

/*
 * advfs_mcell_id_t -- BMT page/cell address
 * was: bfMCIdT in bs_public.h
 *
 * bits [0:4]  = cell (0-based cell index within BMT page, max 27)
 * bits [5:31] = page (BMT page number)
 */
typedef struct advfs_mcell_id {
	uint32_t cell :  5;	/* cell index within page */
	uint32_t page : 27;	/* BMT page number */
} __attribute__((packed)) advfs_mcell_id_t;
/* was: bfMCIdT */
ADVFS_STATIC_ASSERT(sizeof(advfs_mcell_id_t) == 4, advfs_mcell_id_sz);

/*
 * advfs_tag_t -- unique bitfile identifier
 * was: bfTagT in bs_public.h
 *
 * num < 0 (sign bit set) => reserved system bitfile.
 * seq high bit set => slot is in-use (BS_TD_IN_USE = 0x8000).
 */
typedef struct advfs_tag {
	uint32_t num;	/* off 0: tag number, 1-based */
	uint32_t seq;	/* off 4: sequence number */
} __attribute__((packed)) advfs_tag_t;
/* was: bfTagT */
ADVFS_STATIC_ASSERT(sizeof(advfs_tag_t) == 8, advfs_tag_sz);

/*
 * advfs_domain_id_t -- unique domain identifier
 * was: bfDomainIdT = bsIdT = struct timeval in bs_public.h
 *
 * Set to gettimeofday() output at domain creation time.
 */
typedef struct advfs_domain_id {
	int32_t tv_sec;		/* off 0: seconds (Unix epoch) */
	int32_t tv_usec;	/* off 4: microseconds */
} __attribute__((packed)) advfs_domain_id_t;
/* was: bfDomainIdT / bsIdT */
ADVFS_STATIC_ASSERT(sizeof(advfs_domain_id_t) == 8, advfs_domain_id_sz);

/*
 * advfs_lsn_t -- log sequence number
 * was: lsnT in bs_public.h
 *
 * Incremented by 2 (effective range is 31 bits).
 */
typedef struct advfs_lsn {
	uint32_t num;	/* LSN value */
} __attribute__((packed)) advfs_lsn_t;
/* was: lsnT */
ADVFS_STATIC_ASSERT(sizeof(advfs_lsn_t) == 4, advfs_lsn_sz);

/* ------------------------------------------------------------------ */
/* 1. advfs_mcell_rec_t -- mcell record header                        */
/*    was: bsMRT in bs_ods.h                                          */
/* ------------------------------------------------------------------ */
/*
 * Precedes every typed record stored inside an mcell's bsMR0[] byte
 * array.  All three fields are packed into a single 32-bit word.
 *
 * Records must start on an integer (4-byte) boundary; bCnt is NOT
 * rounded up, but callers round up to the next 4-byte boundary when
 * advancing to the next record header.
 */
typedef struct advfs_mcell_rec {
	uint32_t bCnt    : 16;	/* byte count of this record body */
	uint32_t type    :  8;	/* ADVFS_BSR_* record type */
	uint32_t version :  8;	/* version of this record type */
} __attribute__((packed)) advfs_mcell_rec_t;
/* was: bsMRT */
ADVFS_STATIC_ASSERT(sizeof(advfs_mcell_rec_t) == 4, advfs_mcell_rec_sz);

/* ------------------------------------------------------------------ */
/* 2. advfs_mcell_t -- one metadata cell within a BMT page            */
/*    was: bsMCT (struct bsMC) in bs_ods.h                            */
/* ------------------------------------------------------------------ */
/*
 * Fixed header (24 bytes) followed by a packed byte array of typed
 * records.  A nil record (type == ADVFS_BSR_NIL) terminates the list.
 *
 * Cells are singly linked via nextMCId/nextVdIndex.  linkSegment is
 * the 0-based segment index within the chain.
 */
typedef struct advfs_mcell {
	advfs_mcell_id_t nextMCId;	/* off  0: next mcell in chain */
	uint16_t         nextVdIndex;	/* off  4: vd index of next mcell */
	uint16_t         linkSegment;	/* off  6: chain segment index */
	advfs_tag_t      tag;		/* off  8: bitfile this cell belongs to */
	advfs_tag_t      bfSetTag;	/* off 16: bitfile-set tag */
	uint8_t          bsMR0[ADVFS_BSC_R_SZ]; /* off 24: record bytes */
} __attribute__((packed)) advfs_mcell_t;
/* was: bsMCT / bsMC */
ADVFS_STATIC_ASSERT(sizeof(advfs_mcell_t) == 292, advfs_mcell_sz);

/* ------------------------------------------------------------------ */
/* Property lists, the extended attributes of AdvFS                    */
/*    was: bsPropListHeadT, bsPropListPageT in bs_ods.h                */
/* ------------------------------------------------------------------ */
/*
 * An entry is its name, with the NUL, and its value, each padded with zeros to
 * a multiple of 8 bytes. One of up to ADVFS_PL_SMALL bytes is in a head record
 * of just that size. For a longer one the head record has the size
 * ADVFS_PL_REC, and data records of the same size follow it in the next mcells
 * of the chain that starts with nextMCId of the primary mcell. The sizes are
 * without the advfs_mcell_rec_t.
 */
#define ADVFS_PL_REC		(ADVFS_BSC_R_SZ - 2 * 4)
#define ADVFS_PL_SMALL		(ADVFS_PL_REC / 2)
#define ADVFS_PL_NAME_MAX	255		/* with the NUL */
#define ADVFS_PL_ENTRY_MAX	(256 + 1292)	/* padded name and value */

/* flags */
#define ADVFS_PL_LARGE		0x0100000000000000ULL	/* has data records */
#define ADVFS_PL_DELETED	0x0200000000000000ULL
#define ADVFS_PL_PAGE		0x0400000000000000ULL	/* never written */

typedef struct advfs_pl_head {
	uint64_t flags;		/* off  0: ADVFS_PL_* */
	uint32_t pl_num;	/* off  8: number of the entry in the file */
	uint32_t spare;		/* off 12 */
	uint32_t namelen;	/* off 16: with the NUL */
	uint32_t valuelen;	/* off 20 */
	uint8_t  buffer[];	/* off 24 */
} __attribute__((packed)) advfs_pl_head_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_pl_head_t) == 24, advfs_pl_head_sz);

typedef struct advfs_pl_data {
	uint32_t pl_num;	/* off 0: as in the head */
	uint32_t pl_seg;	/* off 4: 0 for the first data record */
	uint8_t  buffer[];	/* off 8 */
} __attribute__((packed)) advfs_pl_data_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_pl_data_t) == 8, advfs_pl_data_sz);

/* ------------------------------------------------------------------ */
/* 3. advfs_bmt_page_t -- one 8192-byte BMT page                      */
/*    was: bsMPgT in bs_ods.h                                         */
/* ------------------------------------------------------------------ */
/*
 * A BMT page contains a 16-byte header followed by ADVFS_BSPG_CELLS
 * (28) mcells for a total of exactly ADVFS_PGSZ (8192) bytes.
 *
 * megaVersion is a 5-bit field (max value 31).  Valid ODS values are
 * FIRST_VALID_FS_VERSION (3) through LAST_VALID_FS_VERSION (4).
 *
 * pageId identifies this page's position within the BMT bitfile.
 * nextFreePg / nextfreeMCId / freeMcellCnt track the free-cell list.
 */
typedef struct advfs_bmt_page {
	advfs_mcell_id_t nextfreeMCId;		/* off    0: next free mcell id */
	uint32_t         nextFreePg;		/* off    4: next BMT free-list page */
	uint32_t         freeMcellCnt;		/* off    8: free mcell count */
	uint32_t         pageId     : 27;	/* off   12: this page's number */
	uint32_t         megaVersion :  5;	/* off   12: ODS version (3 or 4) */
	advfs_mcell_t    bsMCA[ADVFS_BSPG_CELLS]; /* off 16: 28 mcells */
} __attribute__((packed)) advfs_bmt_page_t;
/* was: bsMPgT */
ADVFS_STATIC_ASSERT(sizeof(advfs_bmt_page_t) == 8192, advfs_bmt_page_sz);

/* ------------------------------------------------------------------ */
/* 4. advfs_vol_attr_t -- volume (disk) attributes                    */
/*    was: bsVdAttrT in bs_ods.h                                      */
/* ------------------------------------------------------------------ */
/*
 * Stored as record type ADVFS_BSR_VD_ATTR in the RBMT/BMT.
 * vdIndex is 1-based; valid range is [1, BS_MAX_VDI=256].
 * vdBlkCnt is the number of 512-byte blocks on the volume.
 */

/* Volume state values (was: bsVdStatesT enum in bs_public.h) */
#define ADVFS_VD_VIRGIN		0	/* BSR_VD_VIRGIN: being set up, not valid */
#define ADVFS_VD_MOUNTED	1	/* BSR_VD_MOUNTED: mounted or left mounted */
#define ADVFS_VD_DISMOUNTED	2	/* BSR_VD_DISMOUNTED: cleanly dismounted */
#define ADVFS_VD_DMNT_INPROG	3	/* BSR_VD_DMNT_INPROG: dual mount in prog */
#define ADVFS_VD_ZOMBIE		4	/* BSR_VD_ZOMBIE: being removed */
#define ADVFS_VD_STATE_MAX	4	/* largest valid state value */

/* Maximum volume index (from bs_public.h BS_MAX_VDI) */
#define ADVFS_MAX_VDI		256

typedef struct advfs_vol_attr {
	advfs_domain_id_t vdMntId;	/* off  0: last mount identifier */
	uint32_t          state;	/* off  8: ADVFS_VD_* state */
	uint16_t          vdIndex;	/* off 12: 1-based index in domain */
	uint16_t          jays_new_field; /* off 14: reserved (see bs_ods.h) */
	uint32_t          vdBlkCnt;	/* off 16: volume size in 512-byte blocks */
	uint32_t          stgCluster;	/* off 20: blocks per SBM bit */
	uint32_t          maxPgSz;	/* off 24: largest page size on volume */
	uint32_t          bmtXtntPgs;	/* off 28: BMT pages allocated per extent */
	uint32_t          serviceClass;	/* off 32: service class (serviceClassT) */
} __attribute__((packed)) advfs_vol_attr_t;
/* was: bsVdAttrT */
ADVFS_STATIC_ASSERT(sizeof(advfs_vol_attr_t) == 36, advfs_vol_attr_sz);

/* ------------------------------------------------------------------ */
/* 5. advfs_domain_attr_t -- permanent domain attributes              */
/*    was: bsDmnAttrT in bs_ods.h                                     */
/* ------------------------------------------------------------------ */
/*
 * Stored as record type ADVFS_BSR_DMN_ATTR.
 * These fields do not change after domain creation.
 * bfSetDirTag identifies the root bitfile-set tag directory.
 */
typedef struct advfs_domain_attr {
	advfs_domain_id_t bfDomainId;	/* off  0: unique domain id */
	uint32_t          maxVds;	/* off  8: maximum vd index */
	advfs_tag_t       bfSetDirTag;	/* off 12: root tag directory tag */
} __attribute__((packed)) advfs_domain_attr_t;
/* was: bsDmnAttrT */
ADVFS_STATIC_ASSERT(sizeof(advfs_domain_attr_t) == 20, advfs_domain_attr_sz);

/* ------------------------------------------------------------------ */
/* 6. advfs_domain_mattr_t -- mutable domain attributes               */
/*    was: bsDmnMAttrT in bs_ods.h                                    */
/* ------------------------------------------------------------------ */
/*
 * Stored as record type ADVFS_BSR_DMN_MATTR.
 * Only one disk in the domain holds the current record; the one with
 * the highest seqNum wins.  Moved only in lgr_switch_vol().
 *
 * uid/gid/mode use fixed 32-bit fields (Tru64 uid_t/gid_t/mode_t
 * were all 32-bit unsigned ints on Alpha).
 */
typedef struct advfs_domain_mattr {
	uint32_t          seqNum;		/* off  0: monotone sequence number */
	advfs_tag_t       delPendingBfSet;	/* off  4: delete-pending list head */
	uint32_t          uid;			/* off 12: domain owner */
	uint32_t          gid;			/* off 16: domain group */
	uint32_t          mode;			/* off 20: access permissions */
	uint16_t          vdCnt;		/* off 24: number of volumes */
	uint16_t          recoveryFailed;	/* off 26: non-zero = do not activate */
	advfs_tag_t       bfSetDirTag;		/* off 28: root tag directory tag */
	advfs_tag_t       ftxLogTag;		/* off 36: log bitfile tag */
	uint32_t          ftxLogPgs;		/* off 44: log size in pages */
} __attribute__((packed)) advfs_domain_mattr_t;
/* was: bsDmnMAttrT */
ADVFS_STATIC_ASSERT(sizeof(advfs_domain_mattr_t) == 48, advfs_domain_mattr_sz);

/* ------------------------------------------------------------------ */
/* 7. advfs_extent_t -- basic extent descriptor                       */
/*    was: bsXtntT in bs_ods.h                                        */
/* ------------------------------------------------------------------ */
/*
 * Maps one contiguous run of a bitfile's logical pages to disk blocks.
 * vdBlk == ADVFS_XTNT_TERM  => this entry terminates the prior run.
 * vdBlk == ADVFS_PERM_HOLE_START => permanent hole (clone files, v4+).
 */
typedef struct advfs_extent {
	uint32_t bfPage;	/* off 0: first logical page of run */
	uint32_t vdBlk;		/* off 4: first disk block of run */
} __attribute__((packed)) advfs_extent_t;
/* was: bsXtntT */
ADVFS_STATIC_ASSERT(sizeof(advfs_extent_t) == 8, advfs_extent_sz);

/* ------------------------------------------------------------------ */
/* Supporting types for advfs_extent_rec_t                            */
/* ------------------------------------------------------------------ */

/*
 * advfs_del_link_t -- doubly-linked deferred-delete list entry
 * was: delLinkT in bs_ods.h
 */
typedef struct advfs_del_link {
	advfs_mcell_id_t nextMCId;	/* off 0: next mcell in list */
	advfs_mcell_id_t prevMCId;	/* off 4: previous mcell in list */
} __attribute__((packed)) advfs_del_link_t;
/* was: delLinkT */
ADVFS_STATIC_ASSERT(sizeof(advfs_del_link_t) == 8, advfs_del_link_sz);

/*
 * advfs_del_rst_t -- large bitfile deletion restart state
 * was: delRstT in bs_ods.h
 */
typedef struct advfs_del_rst {
	advfs_mcell_id_t mcid;		/* off  0: first unfinished mcell */
	uint16_t         vdIndex;	/* off  4: vd index of above mcell */
	uint32_t         xtntIndex;	/* off  6: first unfinished extent */
	uint32_t         offset;	/* off 10: first unprocessed page */
	uint32_t         blocks;	/* off 14: quota blocks freed so far */
} __attribute__((packed)) advfs_del_rst_t;
/* was: delRstT */
ADVFS_STATIC_ASSERT(sizeof(advfs_del_rst_t) == 18, advfs_del_rst_sz);

/*
 * advfs_prim_xt_t -- primary extent array header
 * was: bfPrimXT in bs_ods.h
 *
 * Used only for reserved (RBMT/BMT) metadata files.  Regular files
 * use bsXtraXtntRT chains.
 */
typedef struct advfs_prim_xt {
	uint16_t       mcellCnt;			/* off 0: total mcells */
	uint16_t       xCnt;				/* off 2: valid entries in bsXA */
	advfs_extent_t bsXA[ADVFS_BMT_XTNTS];		/* off 4: 2 extents */
} __attribute__((packed)) advfs_prim_xt_t;
/* was: bfPrimXT */
ADVFS_STATIC_ASSERT(sizeof(advfs_prim_xt_t) == 20, advfs_prim_xt_sz);

/* Extent map type values (was: bsXtntMapTypeT enum in bs_public.h) */
#define ADVFS_BSXMT_APPEND	0	/* append-only bitfile */
#define ADVFS_BSXMT_STRIPE	2	/* striped bitfile */

/* ------------------------------------------------------------------ */
/* 8. advfs_extent_rec_t -- primary extent map record                 */
/*    was: bsXtntRT in bs_ods.h                                       */
/* ------------------------------------------------------------------ */
/*
 * Stored as record type ADVFS_BSR_XTNTS in the primary mcell.
 * Contains chain links to extra extent records, deferred-delete state,
 * and the two-entry primary extent array used for reserved files.
 *
 * For regular (non-reserved) files the firstXtnt field is unused;
 * extents live in ADVFS_BSR_XTRA_XTNTS records in chained mcells.
 *
 * Field offsets (packed, 74 bytes total):
 *   off  0: type (4)
 *   off  4: chainVdIndex (4)
 *   off  8: chainMCId (4)
 *   off 12: rsvd1 (4)
 *   off 16: rsvd2 (4)
 *   off 20: blksPerPage (4)
 *   off 24: segmentSize (4)
 *   off 28: delLink (8)
 *   off 36: delRst (18)
 *   off 54: firstXtnt (20)
 */
typedef struct advfs_extent_rec {
	uint32_t           type;		/* off  0: ADVFS_BSXMT_* */
	uint32_t           chainVdIndex;	/* off  4: next-chain vd index */
	advfs_mcell_id_t   chainMCId;		/* off  8: next-chain mcell id */
	uint32_t           rsvd1;		/* off 12: reserved (stripe info) */
	advfs_mcell_id_t   rsvd2;		/* off 16: reserved */
	uint32_t           blksPerPage;		/* off 20: 512-byte blocks/page */
	uint32_t           segmentSize;		/* off 24: stripe segment pages */
	advfs_del_link_t   delLink;		/* off 28: deferred-delete links */
	advfs_del_rst_t    delRst;		/* off 36: deletion restart state */
	advfs_prim_xt_t    firstXtnt;		/* off 54: primary extent array */
} __attribute__((packed)) advfs_extent_rec_t;
/* was: bsXtntRT */
ADVFS_STATIC_ASSERT(sizeof(advfs_extent_rec_t) == 74, advfs_extent_rec_sz);

/* ------------------------------------------------------------------ */
/* advfs_xtra_xt_t -- extent entries in a chained mcell               */
/*    was: bsXtraXtntRT in bs_ods.h                                   */
/* ------------------------------------------------------------------ */
/*
 * Stored as record type ADVFS_BSR_XTRA_XTNTS.  chainVdIndex/chainMCId of
 * the advfs_extent_rec_t name the first mcell with one, nextVdIndex and
 * nextMCId of each mcell the next.
 */
#define ADVFS_BMT_XTRA_XTNTS	32	/* extent entries per overflow mcell */

typedef struct advfs_xtra_xt {
	uint16_t       blksPerPage;		/* off 0: 512-byte blocks/page */
	uint16_t       xCnt;			/* off 2: valid entries in bsXA */
	advfs_extent_t bsXA[ADVFS_BMT_XTRA_XTNTS]; /* off 4: extents */
} __attribute__((packed)) advfs_xtra_xt_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_xtra_xt_t) == 260, advfs_xtra_xt_sz);

/* ================================================================== */
/* spec_002: Domain root anchor and UUID                               */
/* ================================================================== */

/* ------------------------------------------------------------------ */
/* advfs_uuid_t -- 128-bit universally unique identifier              */
/* ------------------------------------------------------------------ */
/*
 * RFC 4122 UUID stored as 16 raw bytes (no internal byte-swap).
 *
 * The original AdvFS domain identifier (bsIdT = struct timeval) is
 * documented in bs_public.h as "tmp - should be real uuid".  New
 * domains created by this port use a proper UUID in domain_root.
 * Existing V3/V4 images carry the legacy timeval in advfs_domain_id_t.
 *
 * Layout follows RFC 4122 §4.1.2 (bytes in network/big-endian order):
 *   bytes  0- 3: time_low
 *   bytes  4- 5: time_mid
 *   bytes  6- 7: time_hi_and_version
 *   byte   8:    clk_seq_hi_res
 *   byte   9:    clk_seq_low
 *   bytes 10-15: node
 */
typedef struct advfs_uuid {
	uint8_t bytes[16];	/* 128-bit UUID, big-endian byte order */
} __attribute__((packed)) advfs_uuid_t;
/* (no OG equivalent; replaces bsIdT "tmp - should be real uuid") */
ADVFS_STATIC_ASSERT(sizeof(advfs_uuid_t) == 16, advfs_uuid_sz);

/* ------------------------------------------------------------------ */
/* advfs_domain_root_t -- on-disk domain anchor (spec_002)            */
/* ------------------------------------------------------------------ */
/*
 * Stored at byte offset 0 of the fake-superblock page (block 16,
 * MSFS_FAKE_SB_BLK).  The legacy MSFS_MAGIC sentinel at byte 1372
 * of the same 8192-byte block is preserved for backward compatibility
 * with the original AdvFS mount code.
 *
 * advfs_domain_root_validate() must pass before any other on-disk
 * structure is trusted on a volume.
 *
 * Field layout (packed, 64 bytes total):
 *   off  0: magic (4)          -- MSFS_MAGIC = 0x11081953
 *   off  4: ods_version (4)    -- ODS version in [3, 4]
 *   off  8: domain_id (8)      -- legacy timeval domain ID
 *   off 16: domain_uuid (16)   -- proper 128-bit UUID (new domains)
 *   off 32: rbmt_blk (4)       -- first RBMT page block# (== 32)
 *   off 36: vd_count (4)       -- number of volumes at format time
 *   off 40: flags (4)          -- reserved, must be zero
 *   off 44: _rsvd[4] (16)      -- reserved, must be zero
 *   off 60: crc32c (4)         -- CRC32C of bytes 0-59
 *
 * The CRC32C covers all bytes of this struct EXCEPT the crc32c field
 * (i.e. bytes [0, offsetof(advfs_domain_root_t, crc32c))).
 */
typedef struct advfs_domain_root {
	uint32_t          magic;		/* off  0: MSFS_MAGIC */
	uint32_t          ods_version;		/* off  4: ODS version */
	advfs_domain_id_t domain_id;		/* off  8: legacy domain id */
	advfs_uuid_t      domain_uuid;		/* off 16: proper UUID */
	uint32_t          rbmt_blk;		/* off 32: first RBMT block */
	uint32_t          vd_count;		/* off 36: volumes at mkfs time */
	uint32_t          flags;		/* off 40: reserved flags */
	uint32_t          _rsvd[4];		/* off 44: reserved */
	uint32_t          crc32c;		/* off 60: CRC32C of bytes 0-59 */
} __attribute__((packed)) advfs_domain_root_t;
/* (no OG equivalent; new design for NetBSD port) */
ADVFS_STATIC_ASSERT(sizeof(advfs_domain_root_t) == 64, advfs_domain_root_sz);

/* Byte offset within the fake-superblock page where domain_root lives */
#define ADVFS_DOMAIN_ROOT_OFF	0

/* The legacy MSFS_MAGIC sentinel offset within the fake-sb page (1372)
 * is MSFS_MAGIC_OFFSET, defined above.  It is written separately by
 * mkfs for compatibility with the original AdvFS mount code.          */

/* ================================================================== */
/* spec_003: Volume membership table entry                             */
/* ================================================================== */

/* ------------------------------------------------------------------ */
/* advfs_vol_member_t -- per-volume entry in the domain membership tbl */
/* ------------------------------------------------------------------ */
/*
 * A compact on-disk descriptor for one volume member of a domain.
 * Stored in the fake-superblock page (block MSFS_FAKE_SB_BLK) as a
 * table of vd_count entries starting at ADVFS_VOL_MEMBER_TBL_OFF.
 * The maximum number of entries is ADVFS_MAX_VDI (256); in practice
 * most domains have 1–8 volumes.
 *
 * Fields are derived from the user-space bsVdParamsT in bs_public.h,
 * retaining only the on-disk-relevant subset (runtime stats and I/O
 * tuning parameters from bsVdParamsT are NOT stored here).
 *
 * Field layout (packed, 32 bytes):
 *   off  0: vdIndex (4)      -- volume index [1, ADVFS_MAX_VDI]
 *   off  4: state (4)        -- ADVFS_VD_* mount state
 *   off  8: vdBlkCnt (4)     -- volume size in 512-byte blocks
 *   off 12: stgCluster (4)   -- blocks per storage bitmap bit
 *   off 16: vdMntId (8)      -- domain id recorded at last mount
 *   off 24: _rsvd[2] (8)     -- reserved; must be zero
 */
typedef struct advfs_vol_member {
	uint32_t          vdIndex;	/* off  0: volume index [1, ADVFS_MAX_VDI] */
	uint32_t          state;	/* off  4: ADVFS_VD_* mount state */
	uint32_t          vdBlkCnt;	/* off  8: volume size in 512-byte blocks */
	uint32_t          stgCluster;	/* off 12: blocks per storage bitmap bit */
	advfs_domain_id_t vdMntId;	/* off 16: domain id at last mount */
	uint32_t          _rsvd[2];	/* off 24: reserved; must be zero */
} __attribute__((packed)) advfs_vol_member_t;
/* was: subset of bsVdParamsT in bs_public.h */
ADVFS_STATIC_ASSERT(sizeof(advfs_vol_member_t) == 32, advfs_vol_member_sz);

/*
 * Byte offset within the fake-superblock page where the membership
 * table begins.  Chosen to immediately follow advfs_domain_root_t
 * (64 bytes) with no gap.  The table occupies at most
 * ADVFS_MAX_VDI * sizeof(advfs_vol_member_t) == 8192 bytes, but in
 * practice vd_count is small and the table fits well before the
 * MSFS_MAGIC sentinel at byte 1372.
 */
#define ADVFS_VOL_MEMBER_TBL_OFF	64

/* ================================================================== */
/* spec_005: Tag directory (inode table equivalent)                   */
/* ================================================================== */

/*
 * The tag directory is AdvFS's inode table.  Each fileset has one
 * tag directory bitfile; its pages map tag numbers to primary mcells.
 *
 * Layout:
 *   page 0, slot 0 : advfs_tag_record_t.u.anchor (free-list head)
 *   page 0, slots 1..N: advfs_tag_record_t per tag in the page
 *   all other pages: advfs_tag_record_t per tag in the page
 *
 * Tag number to page/slot mapping:
 *   page = tag.num / ADVFS_TD_TAGS_PG
 *   slot = tag.num % ADVFS_TD_TAGS_PG
 *
 * Reference: src/sys/external/gpl2/msfs/dist/msfs/bs_ods.h (bsTMapT,
 *            bsTDirPgHdrT, bsTDirPgT, BS_TD_* constants)
 */

/* Slot state flags (was: BS_TD_IN_USE, BS_TD_DEAD_SLOT in bs_ods.h) */
#define ADVFS_TD_IN_USE     0x8000U	/* seqNo high bit: slot is in-use */
#define ADVFS_TD_DEAD_SLOT  0x7FFFU	/* seqNo when slot permanently dead */

/* Tag dir growth quantum (was: BS_TD_XPND_PGS in bs_ods.h) */
#define ADVFS_TD_XPND_PGS   8		/* pages added per tag dir expansion */

/* ------------------------------------------------------------------ */
/* advfs_tag_record_t -- one slot in a tag directory page             */
/*    was: bsTMapT in bs_ods.h                                        */
/* ------------------------------------------------------------------ */
/*
 * A union with three interpretations.  The high bit of the 16-bit
 * seqNo field (ADVFS_TD_IN_USE) distinguishes in-use from free slots:
 *
 *   u.anchor   : slot 0 of page 0 only; holds the free-list head and
 *                the first uninitialised page number.
 *   u.free_slot: ADVFS_TD_IN_USE clear; slot is on the per-page free
 *                list.  nextFreeMap is the 1-based index of the next
 *                free slot in the same page (0 = end of list).
 *   u.inuse    : ADVFS_TD_IN_USE set; slot maps a live tag to its
 *                primary mcell (vdIndex + bfMCId).
 *
 * A slot is permanently dead (never reusable) when its seqNo ==
 * ADVFS_TD_DEAD_SLOT (0x7FFF) with ADVFS_TD_IN_USE clear.
 *
 * The 4-tuple <domain_id, fileset_tag, tag.num, seqNo> must be
 * globally unique for all time.
 *
 * Field layout (packed union, 8 bytes):
 *   u.anchor:    freeListHead(4) | unInitPg(4)
 *   u.free_slot: seqNo(2) | _pad(2) | nextFreeMap(4)
 *   u.inuse:     seqNo(2) | vdIndex(2) | bfMCId(4)
 */
typedef struct advfs_tag_record {
	union {
		/* slot 0 of page 0 only: free-list anchor */
		struct {
			uint32_t freeListHead;	/* off 0: first free slot, 1-based */
			uint32_t unInitPg;	/* off 4: first uninitialised page */
		} anchor;
		/* free slot: ADVFS_TD_IN_USE bit is clear */
		struct {
			uint16_t seqNo;		/* off 0: sequence number */
			uint16_t _pad;		/* off 2: unused */
			uint32_t nextFreeMap;	/* off 4: next free slot, 1-based */
		} free_slot;
		/* in-use slot: ADVFS_TD_IN_USE bit is set in seqNo */
		struct {
			uint16_t         seqNo;		/* off 0: seqNo | IN_USE */
			uint16_t         vdIndex;	/* off 2: volume index, 1-based */
			advfs_mcell_id_t bfMCId;	/* off 4: primary mcell id */
		} inuse;
	} u;
} __attribute__((packed)) advfs_tag_record_t;
/* was: bsTMapT */
ADVFS_STATIC_ASSERT(sizeof(advfs_tag_record_t) == 8, advfs_tag_record_sz);

/* ------------------------------------------------------------------ */
/* advfs_tdir_pg_hdr_t -- tag directory page header                   */
/*    was: bsTDirPgHdrT in bs_ods.h                                   */
/* ------------------------------------------------------------------ */
/*
 * Precedes the slot array on every tag directory page.
 *
 * nextFreeMap is a 1-based index into tMapA; 0 means the page is full.
 * numAllocTMaps counts in-use + dead slots (never decreases).
 * numDeadTMaps counts permanently dead slots (seqNo == DEAD_SLOT).
 *
 * Field layout (packed, 16 bytes):
 *   off  0: currPage (4)       -- this page's 0-based page number
 *   off  4: nextFreePage (4)   -- next page with free slots (0=none)
 *   off  8: nextFreeMap (2)    -- next free slot index, 1-based (0=full)
 *   off 10: numAllocTMaps (2)  -- allocated (in-use + dead) slot count
 *   off 12: numDeadTMaps (2)   -- permanently dead slot count
 *   off 14: _pad (2)           -- reserved; must be zero
 */
typedef struct advfs_tdir_pg_hdr {
	uint32_t currPage;		/* off  0: this page's number */
	uint32_t nextFreePage;		/* off  4: next page with free slots */
	uint16_t nextFreeMap;		/* off  8: next free slot, 1-based */
	uint16_t numAllocTMaps;		/* off 10: allocated slot count */
	uint16_t numDeadTMaps;		/* off 12: dead slot count */
	uint16_t _pad;			/* off 14: reserved */
} __attribute__((packed)) advfs_tdir_pg_hdr_t;
/* was: bsTDirPgHdrT */
ADVFS_STATIC_ASSERT(sizeof(advfs_tdir_pg_hdr_t) == 16, advfs_tdir_pg_hdr_sz);

/*
 * Slots per tag directory page.
 * (ADVFS_PGSZ - sizeof(advfs_tdir_pg_hdr_t)) / sizeof(advfs_tag_record_t)
 * = (8192 - 16) / 8 = 1022
 * was: BS_TD_TAGS_PG in bs_ods.h
 */
#define ADVFS_TD_TAGS_PG    1022U

/* ------------------------------------------------------------------ */
/* advfs_tdir_pg_t -- one 8192-byte tag directory page                */
/*    was: bsTDirPgT in bs_ods.h                                      */
/* ------------------------------------------------------------------ */
/*
 * A tag directory page holds a 16-byte header followed by
 * ADVFS_TD_TAGS_PG (1022) tag record slots for a total of 8192 bytes.
 */
typedef struct advfs_tdir_pg {
	advfs_tdir_pg_hdr_t  tpPgHdr;			/* off    0: page header */
	advfs_tag_record_t   tMapA[ADVFS_TD_TAGS_PG];	/* off   16: tag slots */
} __attribute__((packed)) advfs_tdir_pg_t;
/* was: bsTDirPgT */
ADVFS_STATIC_ASSERT(sizeof(advfs_tdir_pg_t) == 8192, advfs_tdir_pg_sz);

/* ================================================================== */
/* spec_004: Fileset entry (BSR_BFS_ATTR on-disk record)              */
/* ================================================================== */

/* ------------------------------------------------------------------ */
/* advfs_bfset_id_t -- bitfile-set identifier                         */
/* ------------------------------------------------------------------ */
/*
 * Uniquely identifies a fileset within a domain.
 * was: bfSetIdT in bs_public.h
 */
typedef struct advfs_bfset_id {
	advfs_domain_id_t domainId;	/* off  0: domain identifier */
	advfs_tag_t       dirTag;	/* off  8: tag of BF-set's tag directory */
} __attribute__((packed)) advfs_bfset_id_t;
/* was: bfSetIdT in bs_public.h */
ADVFS_STATIC_ASSERT(sizeof(advfs_bfset_id_t) == 16, advfs_bfset_id_sz);

/* ------------------------------------------------------------------ */
/* advfs_frag_grp_t -- fragment group list head                       */
/* ------------------------------------------------------------------ */
/*
 * Tracks the first and last free frag group for one frag size class.
 * Eight of these are embedded in advfs_fileset_entry_t.
 * was: fragGrpT in bs_public.h
 */
typedef struct advfs_frag_grp {
	uint32_t firstFreeGrp;	/* off  0: first free frag group number */
	uint32_t lastFreeGrp;	/* off  4: last free frag group number */
} __attribute__((packed)) advfs_frag_grp_t;
/* was: fragGrpT in bs_public.h */
ADVFS_STATIC_ASSERT(sizeof(advfs_frag_grp_t) == 8, advfs_frag_grp_sz);

/* ------------------------------------------------------------------ */
/* advfs_fileset_entry_t -- fileset (BF-set) on-disk attributes       */
/* ------------------------------------------------------------------ */
/*
 * Stored as record type ADVFS_BSR_BFS_ATTR in the tag-directory mcell
 * of each fileset.  One record exists per fileset in the domain.
 *
 * On-disk flags (BFS_OD_* in bs_ods.h):
 */
#define ADVFS_BFS_OD_OUT_OF_SYNC  0x0001U /* clone out-of-sync with orig */
#define ADVFS_BFS_OD_NOFRAG       0x0002U /* frag file disabled */
#define ADVFS_BFS_OD_OBJ_SAFETY   0x0010U /* zero new storage before use */
#define ADVFS_BFS_OD_FLAGS_MASK   0x0013U /* all defined on-disk flag bits */

/* Fileset state values (was: bfSetStateT enum in bs_public.h) */
#define ADVFS_BFS_ODS_UNKNOWN     0   /* BFS_ODS_UNKNONWN [sic in source] */
#define ADVFS_BFS_ODS_VALID       1   /* BFS_ODS_VALID */
#define ADVFS_BFS_ODS_INVALID     2   /* BFS_ODS_INVALID */
#define ADVFS_BFS_ODS_DELETED     3   /* BFS_ODS_DELETED */
#define ADVFS_BFS_STATE_MAX       3   /* largest valid state value */

/* Size constants (from bs_public.h) */
#define ADVFS_BFS_FRAG_MAX        8   /* BFS_FRAG_MAX: frag groups per fileset */
#define ADVFS_BFS_NAME_SZ        32   /* BS_SET_NAME_SZ: max name bytes incl NUL */
#define ADVFS_BFS_CONTEXT_SZ      8   /* BS_FS_CONTEXT_SZ: client fs context words */

/*
 * Field layout (packed, 216 bytes):
 *   off   0: bfSetId (16)          -- fileset ID (domain + dir tag)
 *   off  16: fragBfTag (8)         -- tag of frag bitfile
 *   off  24: nextCloneSetTag (8)   -- next clone in chain
 *   off  32: origSetTag (8)        -- original set (for clones)
 *   off  40: nxtDelPendingBfSet(8) -- next delete-pending fileset
 *   off  48: state (2)             -- ADVFS_BFS_ODS_* state
 *   off  50: flags (2)             -- ADVFS_BFS_OD_* flags
 *   off  52: cloneId (4)           -- 0=original; >0=clone index
 *   off  56: cloneCnt (4)          -- times original has been cloned
 *   off  60: numClones (4)         -- current number of live clones
 *   off  64: fsDev (4)             -- unique device identifier
 *   off  68: freeFragGrps (4)      -- free frag group count
 *   off  72: oldQuotaStatus (4)    -- legacy quota status (unreliable)
 *   off  76: uid (4)               -- owner UID
 *   off  80: gid (4)               -- owner GID
 *   off  84: mode (4)              -- permissions mode
 *   off  88: setName[32]           -- NUL-terminated fileset name
 *   off 120: fsContext[8] (32)     -- client filesystem context words
 *   off 152: fragGrps[8] (64)      -- frag group list heads
 */
typedef struct advfs_fileset_entry {
	advfs_bfset_id_t  bfSetId;		/* off   0: fileset ID */
	advfs_tag_t       fragBfTag;		/* off  16: tag of frag bitfile */
	advfs_tag_t       nextCloneSetTag;	/* off  24: next clone in chain */
	advfs_tag_t       origSetTag;		/* off  32: original set (clones) */
	advfs_tag_t       nxtDelPendingBfSet;	/* off  40: delete-pending chain */
	uint16_t          state;		/* off  48: ADVFS_BFS_ODS_* */
	uint16_t          flags;		/* off  50: ADVFS_BFS_OD_* */
	uint32_t          cloneId;		/* off  52: 0=orig; >0=clone # */
	uint32_t          cloneCnt;		/* off  56: times cloned */
	uint32_t          numClones;		/* off  60: current clone count */
	uint32_t          fsDev;		/* off  64: unique ID */
	uint32_t          freeFragGrps;		/* off  68: free frag group count */
	uint32_t          oldQuotaStatus;	/* off  72: quota status (legacy) */
	uint32_t          uid;			/* off  76: owner UID */
	uint32_t          gid;			/* off  80: owner GID */
	uint32_t          mode;			/* off  84: permissions mode */
	char              setName[ADVFS_BFS_NAME_SZ];	    /* off  88 */
	uint32_t          fsContext[ADVFS_BFS_CONTEXT_SZ];  /* off 120 */
	advfs_frag_grp_t  fragGrps[ADVFS_BFS_FRAG_MAX];    /* off 152 */
} __attribute__((packed)) advfs_fileset_entry_t;
/* was: bsBfSetAttrT in bs_ods.h */
ADVFS_STATIC_ASSERT(sizeof(advfs_fileset_entry_t) == 216, advfs_fileset_entry_sz);

/* ================================================================== */
/* spec_006: Directory on-disk structures                             */
/* ================================================================== */

/*
 * A directory bitfile consists of 8192-byte pages (ADVFS_PGSZ).  Each
 * page holds a sequence of variable-length directory entries packed
 * from byte 0 toward the end.  The final 12 bytes of each page are the
 * advfs_dir_block_t page trailer.  Entries never cross a 512-byte block
 * boundary (ADVFS_DIRBLKSIZ).
 *
 * Each entry is:
 *   [advfs_dir_entry_t header (8 B)]
 *   [name: namecount bytes, NOT NUL-terminated]
 *   [pad: (4 - namecount % 4) bytes, always 1-4 B]
 *   [full advfs_tag_t (8 B)]      -- present only when tag_num != 0
 *
 * Entries with tag_num == 0 are free/deleted slots; their size covers
 * the entire free run (no name or tag is stored).
 *
 * was: fs_dir_entry / directory_header / dir_rec in fs_dir.h
 */

/* Directory constants */
#define ADVFS_DIR_MAX_NAME	255  /* FS_DIR_MAX_NAME: max name length in bytes */
#define ADVFS_DIRBLKSIZ		512  /* DEV_BSIZE: entries don't cross this boundary */
#define ADVFS_DIR_PAGE_SEQ	1    /* SeqType: only valid pageType value */

/* Minimum entry sizes (from FS_DIR_SIZE_OK: header + sizeof(int) = 12) */
#define ADVFS_DIR_ENTRY_MIN	   12  /* minimum size for any entry (free/deleted) */
#define ADVFS_DIR_ENTRY_MIN_ACTIVE 20  /* minimum for an active entry (1-char name) */

/* Byte offset of the advfs_dir_block_t trailer within an 8192-byte page */
#define ADVFS_DIR_BLOCK_OFF	(ADVFS_PGSZ - 12U)

/* ------------------------------------------------------------------ */
/* advfs_dir_entry_t -- directory entry header + max-size name array  */
/* ------------------------------------------------------------------ */
/*
 * Represents the fixed header plus the maximum-length name buffer.
 * The actual on-disk footprint of any single entry is entry->size
 * bytes (4-byte aligned, at least ADVFS_DIR_ENTRY_MIN).  Only
 * entry->namecount bytes of the name[] array carry valid data.
 *
 * The full advfs_tag_t (8 bytes) follows name[]+padding in the page
 * buffer; use ADVFS_DIR_ENTRY_TAG_OFF() / advfs_dir_entry_tag() in
 * ods_dir.h to locate it.
 *
 * was: directory_header + directory_entry (fs_dir_entry) in fs_dir.h
 *
 * Field layout (packed, 263 bytes):
 *   off 0: tag_num (4)    -- tag.num of the entry's bitfile; 0 = free
 *   off 4: size (2)       -- total record size in bytes (4-byte aligned)
 *   off 6: namecount (2)  -- length of name in bytes
 *   off 8: name[255]      -- name bytes; NOT NUL-terminated
 */
typedef struct advfs_dir_entry {
	uint32_t tag_num;		/* off 0: tag number; 0 = free/deleted */
	uint16_t size;			/* off 4: total entry size (4-byte aligned) */
	uint16_t namecount;		/* off 6: name length in bytes */
	char     name[ADVFS_DIR_MAX_NAME]; /* off 8: name, NOT NUL-terminated */
} __attribute__((packed)) advfs_dir_entry_t;
/* was: directory_header + fs_dir_name_string in fs_dir.h */
ADVFS_STATIC_ASSERT(sizeof(advfs_dir_entry_t) == 263, advfs_dir_entry_sz);

/* ------------------------------------------------------------------ */
/* advfs_dir_block_t -- directory page trailer (last 12 bytes)        */
/* ------------------------------------------------------------------ */
/*
 * Stored at byte ADVFS_DIR_BLOCK_OFF (8180) of every directory page.
 * was: struct dir_rec / dirRec in fs_dir.h
 *
 * Field layout (packed, 12 bytes):
 *   off 0: lastEntry_offset (4)  -- byte offset of last entry in this page
 *   off 4: largestFreeSpace (4)  -- size in bytes of largest free region
 *   off 8: pageType (4)          -- ADVFS_DIR_PAGE_SEQ (always 1)
 */
typedef struct advfs_dir_block {
	uint32_t lastEntry_offset;	/* off 0: offset of last dir entry */
	uint32_t largestFreeSpace;	/* off 4: largest contiguous free space */
	uint32_t pageType;		/* off 8: ADVFS_DIR_PAGE_SEQ = 1 */
} __attribute__((packed)) advfs_dir_block_t;
/* was: struct dir_rec (dirRec) in fs_dir.h */
ADVFS_STATIC_ASSERT(sizeof(advfs_dir_block_t) == 12, advfs_dir_block_sz);

/* Convenience: size of the usable entry region within a directory page */
#define ADVFS_DIR_USABLE_SZ	ADVFS_DIR_BLOCK_OFF  /* == 8180 */

/* ================================================================== */
/* spec_007: FTX journal / log on-disk structures                      */
/* ================================================================== */

/*
 * The AdvFS log is a circular bitfile (ftxLogTag) of 8192-byte pages.
 * Each page holds a 32-byte header, 2022 x 32-bit data words carrying
 * packed log records, and a 72-byte trailer.
 *
 * On-disk safety mechanism (lgr_make_pg_safe / lgr_restore_pg):
 *   The first 32-bit word of each 512-byte block (blocks 1..15) is
 *   overwritten with thisPageLSN to make every block self-identifying.
 *   The original values are saved in trlr.lsnOverwriteVal[] so they
 *   can be restored before the page is modified again.
 *   pgSafe == ADVFS_LOG_CLEAN means the overwrite is active (safe).
 *
 * Ambiguities documented in docs/10_ods/structures/log_header.md:
 *   - pgType is stored as uint32_t; original bfdBfMetaT is a C enum
 *     (4-byte int on Tru64/Alpha — assumed here, matching GCC).
 *   - chkBit: 1-bit LSN parity flag internal to the logger; not
 *     described in bs_ods.h.  Treat as opaque during recovery.
 *   - curLastRec/prevLastRec signed int16_t; -1 == no record written.
 *
 * Reference: src/sys/external/gpl2/msfs/dist/msfs/bs_ods.h (logPgHdrT,
 *            logPgTrlrT, logPgT), dist/bs/ms_logger.c (logRecHdrT and
 *            all #define constants), bs_public.h (lsnT, logRecAddrT)
 */

/* ------------------------------------------------------------------ */
/* Page type codes (was: bfdBfMetaT enum in bs_ods.h)                 */
/* ------------------------------------------------------------------ */
/* Stored in log page headers/trailers and RBMT mcell records.        */
#define ADVFS_PGT_RBMT		0U	/* Reserved Bitfile Metadata Table */
#define ADVFS_PGT_SBM		1U	/* Storage BitMap */
#define ADVFS_PGT_BFSDIR	2U	/* BitFile Set Directory */
#define ADVFS_PGT_FTXLOG	3U	/* FTX Log page (BFM_FTXLOG) */
#define ADVFS_PGT_BMT		4U	/* Bitfile Metadata Table */
#define ADVFS_PGT_MISC		5U	/* Miscellaneous (fake sb, etc.) */
#define ADVFS_PGT_RBMT_EXT	6U	/* RBMT extension mcell */

/* Log page clean/dirty state (was: pgSafe TRUE/FALSE in ms_logger.c) */
#define ADVFS_LOG_DIRTY		0U	/* page is being modified (unsafe) */
#define ADVFS_LOG_CLEAN		1U	/* page is in safe/stable format */

/* Log size limits (was: BS_DEF_LOG_PGS / BS_MIN_LOG_PGS in ms_logger.h) */
#define ADVFS_LOG_DEF_PGS	512U	/* default pages per log */
#define ADVFS_LOG_MIN_PGS	512U	/* minimum pages per log */

/*
 * Data words per log page  (was: DATA_WORDS_PG in ms_logger.c)
 * = (ADVFS_PGSZ - sizeof(advfs_log_pg_hdr_t) - sizeof(advfs_log_pg_trlr_t)) / 4
 * = (8192 - 32 - 72) / 4 = 8088 / 4 = 2022  (exact, no ceiling needed)
 */
#define ADVFS_DATA_WORDS_PG	2022U

/*
 * Log record header size in 32-bit words  (was: REC_HDR_WORDS)
 * = sizeof(advfs_log_rec_hdr_t) / 4 = 48 / 4 = 12
 */
#define ADVFS_LOG_REC_HDR_WORDS	12U

/* Segment continuation flag in advfs_log_rec_hdr_t.segment  (MORE_SEGS) */
#define ADVFS_LOG_MORE_SEGS	0x80000000U  /* bit 31: more segments follow */

/* ------------------------------------------------------------------ */
/* advfs_log_rec_addr_t -- address of one log record                  */
/*    was: logRecAddrT in bs_public.h                                 */
/* ------------------------------------------------------------------ */
/*
 * Locates a record in the circular log: page number, word offset into
 * that page's data[] array, and the record's LSN for disambiguation.
 *
 * The nil sentinel (logNilRecord / logEndOfRecords) has all fields zero.
 * Volumes of Tru64 have -1 as the page and the offset, only the LSN is zero.
 *
 * Field layout (packed, 8 bytes):
 *   off 0: page (2)   -- 0-based log page number
 *   off 2: offset (2) -- word offset into data[] array (0..2021)
 *   off 4: lsn (4)    -- LSN of this record
 */
typedef struct advfs_log_rec_addr {
	uint16_t             page;	/* off 0: log page number */
	uint16_t             offset;	/* off 2: word offset into data[] */
	advfs_lsn_t          lsn;	/* off 4: record LSN */
} __attribute__((packed)) advfs_log_rec_addr_t;
/* was: logRecAddrT */
ADVFS_STATIC_ASSERT(sizeof(advfs_log_rec_addr_t) == 8, advfs_log_rec_addr_sz);

/* ------------------------------------------------------------------ */
/* advfs_log_pg_hdr_t -- log page header  (aka advfs_log_header_t)    */
/*    was: logPgHdrT in bs_ods.h                                      */
/* ------------------------------------------------------------------ */
/*
 * First 32 bytes of every 8192-byte log page.
 *
 * thisPageLSN: LSN stamped into the first word of each 512-byte block
 *   by lgr_make_pg_safe() when pgSafe transitions to ADVFS_LOG_CLEAN.
 * pgType: must be ADVFS_PGT_FTXLOG (3) for a valid log page.
 * dmnId: domain identity used as an additional sanity check.
 * pgSafe: ADVFS_LOG_CLEAN (1) or ADVFS_LOG_DIRTY (0).
 * chkBit: LSN low-bit parity used by lgr_valid_blk() (opaque, see
 *   docs/10_ods/structures/log_header.md).
 * curLastRec: word offset of the last complete record written; -1 = empty.
 * prevLastRec: previous value of curLastRec for two-phase crash safety.
 * firstLogRec: address of the first log record on this page.
 *
 * Field layout (packed, 32 bytes):
 *   off  0: thisPageLSN (4)    -- page LSN (stamped per-block when safe)
 *   off  4: pgType (4)         -- ADVFS_PGT_FTXLOG
 *   off  8: dmnId (8)          -- domain identity
 *   off 16: pgSafe (2)         -- ADVFS_LOG_CLEAN or ADVFS_LOG_DIRTY
 *   off 18: chkBit (2)         -- LSN parity bit (opaque)
 *   off 20: curLastRec (2)     -- word offset of last record; -1 = empty
 *   off 22: prevLastRec (2)    -- previous curLastRec (crash recovery)
 *   off 24: firstLogRec (8)    -- address of first record on this page
 */
typedef struct advfs_log_pg_hdr {
	advfs_lsn_t          thisPageLSN;	/* off  0: page LSN */
	uint32_t             pgType;		/* off  4: ADVFS_PGT_FTXLOG */
	advfs_domain_id_t    dmnId;		/* off  8: domain identity */
	uint16_t             pgSafe;		/* off 16: ADVFS_LOG_CLEAN/DIRTY */
	uint16_t             chkBit;		/* off 18: LSN parity (opaque) */
	int16_t              curLastRec;	/* off 20: last rec offset; -1=empty */
	int16_t              prevLastRec;	/* off 22: prev last rec offset */
	advfs_log_rec_addr_t firstLogRec;	/* off 24: first record address */
} __attribute__((packed)) advfs_log_pg_hdr_t;
/* was: logPgHdrT */
ADVFS_STATIC_ASSERT(sizeof(advfs_log_pg_hdr_t) == 32, advfs_log_pg_hdr_sz);

/* Alias: spec_007 produce list names this "advfs_log_header_t" */
typedef advfs_log_pg_hdr_t advfs_log_header_t;

/* ------------------------------------------------------------------ */
/* advfs_log_pg_trlr_t -- log page trailer                            */
/*    was: logPgTrlrT in bs_ods.h                                     */
/* ------------------------------------------------------------------ */
/*
 * Last 72 bytes of every 8192-byte log page.
 *
 * lsnOverwriteVal[i] saves the original first-word value from block
 * i+1 (blocks 1..15) before lgr_make_pg_safe() stamped thisPageLSN
 * there.  lgr_restore_pg() writes these back before modifying the page.
 *
 * Field layout (packed, 72 bytes):
 *   off  0: lsnOverwriteVal[15] (60) -- saved LSN values for blocks 1-15
 *   off 60: pgType (4)               -- ADVFS_PGT_FTXLOG
 *   off 64: dmnId (8)                -- domain identity
 */
typedef struct advfs_log_pg_trlr {
	advfs_lsn_t        lsnOverwriteVal[ADVFS_PGSZ_IN_BLKS - 1]; /* off  0 */
	uint32_t           pgType;	/* off 60: ADVFS_PGT_FTXLOG */
	advfs_domain_id_t  dmnId;	/* off 64: domain identity */
} __attribute__((packed)) advfs_log_pg_trlr_t;
/* was: logPgTrlrT */
ADVFS_STATIC_ASSERT(sizeof(advfs_log_pg_trlr_t) == 72, advfs_log_pg_trlr_sz);

/* ------------------------------------------------------------------ */
/* advfs_log_pg_t -- one 8192-byte FTX log page                       */
/*    was: logPgT in bs_ods.h                                         */
/* ------------------------------------------------------------------ */
/*
 * hdr (32) + data[2022] (8088) + trlr (72) = 8192 bytes.
 *
 * Log records are stored sequentially in data[] starting at word 0.
 * Cast &data[offset] to (const advfs_log_rec_hdr_t *) to read a record
 * header; advance by wordCnt to reach the next record.
 */
typedef struct advfs_log_pg {
	advfs_log_pg_hdr_t   hdr;			/* off    0: page header */
	uint32_t             data[ADVFS_DATA_WORDS_PG];	/* off   32: records */
	advfs_log_pg_trlr_t  trlr;			/* off 8120: trailer */
} __attribute__((packed)) advfs_log_pg_t;
/* was: logPgT */
ADVFS_STATIC_ASSERT(sizeof(advfs_log_pg_t) == 8192, advfs_log_pg_sz);

/* ------------------------------------------------------------------ */
/* advfs_log_rec_hdr_t -- per-record header  (aka advfs_log_rec_t)    */
/*    was: logRecHdrT in dist/bs/ms_logger.c                          */
/* ------------------------------------------------------------------ */
/*
 * Header prepended to every log record segment stored in data[].
 *
 * Records are doubly linked: nextRec / prevRec give the adjacent
 * records in the sequential log stream.  prevClientRec links records
 * belonging to the same FTX transaction for backward undo scanning.
 *
 * A logical record may span multiple pages as multiple segments.
 * firstSeg is the address of the first segment; segment gives the
 * 0-based index within the logical record.  Bit 31 of segment
 * (ADVFS_LOG_MORE_SEGS) is set when more segments follow.
 *
 * wordCnt includes this header; advance by wordCnt to reach nextRec.
 * clientWordCnt is the total payload word count across all segments.
 *
 * Field layout (packed, 48 bytes):
 *   off  0: nextRec (8)         -- next record on this page
 *   off  8: prevRec (8)         -- previous record (may be on prev page)
 *   off 16: prevClientRec (8)   -- client's previous record (any page)
 *   off 24: firstSeg (8)        -- first segment of this logical record
 *   off 32: wordCnt (4)         -- words in this segment (incl. header)
 *   off 36: clientWordCnt (4)   -- total client payload words (all segs)
 *   off 40: lsn (4)             -- LSN of this segment
 *   off 44: segment (4)         -- segment index; bit 31 = MORE_SEGS
 */
typedef struct advfs_log_rec_hdr {
	advfs_log_rec_addr_t nextRec;		/* off  0: next record */
	advfs_log_rec_addr_t prevRec;		/* off  8: previous record */
	advfs_log_rec_addr_t prevClientRec;	/* off 16: client's prev record */
	advfs_log_rec_addr_t firstSeg;		/* off 24: first segment address */
	uint32_t             wordCnt;		/* off 32: words in this segment */
	uint32_t             clientWordCnt;	/* off 36: total client words */
	advfs_lsn_t          lsn;		/* off 40: this segment's LSN */
	uint32_t             segment;		/* off 44: segment index + flags */
} __attribute__((packed)) advfs_log_rec_hdr_t;
/* was: logRecHdrT in dist/bs/ms_logger.c */
ADVFS_STATIC_ASSERT(sizeof(advfs_log_rec_hdr_t) == 48, advfs_log_rec_hdr_sz);

/* Alias: spec_007 produce list names this "advfs_log_rec_t" */
typedef advfs_log_rec_hdr_t advfs_log_rec_t;

/* ================================================================== */
/* BMTR_FS_STAT -- per-file POSIX attributes                          */
/* was: struct fs_stat / statT in fs_dir.h                            */
/* record type 255 in the FS-layer BMT record namespace               */
/* ================================================================== */

#define ADVFS_BMTR_FS_STAT	255	/* FS-layer: POSIX file attributes */

/* POSIX file type bits for advfs_fs_stat_t.advfs_st_mode.
 * Defined here so ods.h stays self-contained (no <sys/stat.h> dependency). */
#ifndef S_IFMT
#define S_IFMT		0170000U
#define S_IFIFO		0010000U
#define S_IFCHR		0020000U
#define S_IFDIR		0040000U
#define S_IFBLK		0060000U
#define S_IFREG		0100000U
#define S_IFLNK		0120000U
#define S_IFSOCK	0140000U
#endif

/*
 * advfs_fs_stat_t -- POSIX attributes stored as BMTR_FS_STAT record.
 *
 * One record per file in the primary mcell's bsMR0[], placed after
 * BSR_XTNTS.  The kernel reads this to populate the VFS inode.
 *
 * Timestamps are split into seconds (int64_t) + microseconds (int32_t).
 *
 * NOTE: This layout uses int64_t timestamps (8 bytes each) and is
 * NOT byte-compatible with the OG Tru64 fs_stat which uses 4-byte
 * time_t (ILP32 Alpha).  Our mkfs writes this 96-byte format; real
 * Tru64 images have ~80-byte records with different field offsets.
 * Reading real Tru64 BMTR_FS_STAT would need size-based detection
 * and a separate parser (future work, not Phase 1).
 *
 * was: struct fs_stat / statT in fs_dir.h
 */
typedef struct advfs_fs_stat {
	advfs_tag_t advfs_st_ino;	/* off  0: file tag (was: bfTagT) */
	uint32_t    advfs_st_mode;	/* off  8: S_IF* | permission bits */
	uint32_t    advfs_st_uid;	/* off 12: owner UID */
	uint32_t    advfs_st_gid;	/* off 16: owner GID */
	uint32_t    advfs_st_rdev;	/* off 20: device ID (specials only) */
	int64_t     advfs_st_size;	/* off 24: file size in bytes */
	int64_t     advfs_st_atime;	/* off 32: access time (epoch sec) */
	int32_t     advfs_st_uatime;	/* off 40: access time microseconds */
	int64_t     advfs_st_mtime;	/* off 44: modify time (epoch sec) */
	int32_t     advfs_st_umtime;	/* off 52: modify time microseconds */
	int64_t     advfs_st_ctime;	/* off 56: change time (epoch sec) */
	int32_t     advfs_st_uctime;	/* off 64: change time microseconds */
	uint32_t    advfs_st_flags;	/* off 68: BSD file flags (chflags) */
	advfs_tag_t dir_tag;		/* off 72: parent directory tag */
	uint32_t    frag_id;		/* off 80: fragment slot (simplified) */
	uint32_t    advfs_st_nlink;	/* off 84: hard link count */
	uint32_t    frag_offset;	/* off 88: fragment page offset */
	uint32_t    _reserved;		/* off 92: reserved, must be zero */
} __attribute__((packed)) advfs_fs_stat_t;
/* advfs_st_flags has the values of BSD chflags(2). The UF_ flags are for the
 * owner to change, the SF_ flags for root. */
#define ADVFS_UF_NODUMP		0x00000001U
#define ADVFS_UF_IMMUTABLE	0x00000002U
#define ADVFS_UF_APPEND		0x00000004U
#define ADVFS_SF_IMMUTABLE	0x00020000U
#define ADVFS_SF_APPEND		0x00040000U

/* was: statT in fs_dir.h */
ADVFS_STATIC_ASSERT(sizeof(advfs_fs_stat_t) == 96, advfs_fs_stat_sz);

/* Page of the storage bitmap: two header words, then one bit for each block */
#define ADVFS_SBM_WORDS		((ADVFS_PGSZ / 4U) - 2U)
#define ADVFS_SBM_BITS		(ADVFS_SBM_WORDS * 32U)
typedef struct advfs_sbm_page {
	uint32_t	lgSqNm;
	uint32_t	xor_val;	/* the kernel does not keep it current */
	uint32_t	map[ADVFS_SBM_WORDS];
} __attribute__((packed)) advfs_sbm_page_t;
/* was: bsStgBmT in bs_ods.h */
ADVFS_STATIC_ASSERT(sizeof(advfs_sbm_page_t) == ADVFS_PGSZ, advfs_sbm_page_sz);

#endif /* _ADVFS_ODS_H_ */
