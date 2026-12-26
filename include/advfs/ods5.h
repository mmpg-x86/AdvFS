/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ods5.h -- on-disk structures of version 5
 *
 * Version 5 shares none with the versions before it, those are in ods.h.
 * Numbers are little-endian, checksums are CRC32C. Positions and lengths count
 * blocks of the volume, unless the name says bytes.
 */

#ifndef _ADVFS_ODS5_H
#define _ADVFS_ODS5_H

#include "advfs_compat.h"
#include "ods.h"

/* Goes up with every change of the layout. Until version 5 is final, only the
 * newest one is accepted. */
#define ADVFS5_LAYOUT_REV	2U

#define ADVFS5_MIN_BLK_BITS	12U	/* 4 KiB */
#define ADVFS5_MAX_BLK_BITS	16U	/* 64 KiB */
#define ADVFS5_MAX_VD		255U	/* volumes are 1 to 255, 0 is none */

/* Nothing but the header and its near copy is in the first bytes of a volume */
#define ADVFS5_RESERVED		262144U

/* Where the header and its copies are, in bytes. The place of the far copy is
 * in the header. It has 64 KiB for itself, also where the drive has sectors of
 * that size. */
#define ADVFS5_HDR_POS		131072U
#define ADVFS5_HDR_NEAR_POS	196608U
#define ADVFS5_HDR_UNIT		65536U

/*
 * Feature marks. Code that does not know one of them refuses the volume
 * (incompat), only reads it (ro_compat), or refuses it if the log has to be
 * replayed (log_incompat).
 */
#define ADVFS5_INCOMPAT_KNOWN		0ULL
#define ADVFS5_RO_COMPAT_INDEX		1ULL	/* folders can have an index */
#define ADVFS5_RO_COMPAT_KNOWN		ADVFS5_RO_COMPAT_INDEX
#define ADVFS5_LOG_INCOMPAT_KNOWN	0ULL

/* Marks in flags */
#define ADVFS5_HDR_UPGRADING	0x1U	/* a copy written before the upgrade
					 * was finished, not to be used */

#define ADVFS5_HASH_SIPHASH_2_4	1U

/*
 * The header of a volume, in one sector of 512 bytes, which a disk writes as a
 * whole or not at all.
 */
typedef struct {
	uint32_t	magic;		/* off 0: ADVFS_MAGIC_V5 */
	uint32_t	layout_rev;	/* off 4: ADVFS5_LAYOUT_REV */
	uint64_t	generation;	/* off 8: goes up with every change */
	uint64_t	pos;		/* off 16: where this copy belongs, in
					 * bytes */
	uint8_t		meta_uuid[16];	/* off 24: in all metadata blocks */
	uint8_t		uuid[16];	/* off 40: the visible one */
	uint64_t	blk_cnt;	/* off 56: size of the volume */
	uint32_t	blk_size;	/* off 64: bytes */
	uint32_t	align_size;	/* off 68: bytes, no two parts of the
					 * log share so much */
	uint16_t	vd_index;	/* off 72: number of this volume */
	uint16_t	spare1;		/* off 74 */
	uint32_t	flags;		/* off 76: ADVFS5_HDR_ */
	uint64_t	incompat;	/* off 80 */
	uint64_t	ro_compat;	/* off 88 */
	uint64_t	log_incompat;	/* off 96 */
	uint64_t	log_blk;	/* off 104: on volume 1, else 0 */
	uint64_t	log_blk_cnt;	/* off 112: on volume 1, else 0 */
	uint64_t	meta_blk;	/* off 120: first block of the metadata
					 * of the volume */
	uint64_t	far_pos;	/* off 128: of the far copy in bytes, 0
					 * if there is none */
	uint64_t	dev_size;	/* off 136: of the device in bytes, when
					 * this was written */
	uint16_t	hash_type;	/* off 144: for names in folders */
	uint8_t		spare2[6];	/* off 146 */
	uint8_t		hash_seed[16];	/* off 152 */
	uint64_t	member;		/* off 168: number of this volume that
					 * is never used again, as in the table
					 * of volumes */
	uint64_t	meta_copy;	/* off 176: copy of the block at
					 * meta_blk */
	uint8_t		spare3[324];	/* off 184 */
	uint32_t	crc32c;		/* off 508: of the bytes before it */
} __attribute__((packed)) advfs5_hdr_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_hdr_t) == 512, advfs5_hdr_sz);
ADVFS_STATIC_ASSERT(offsetof(advfs5_hdr_t, meta_uuid) == 24, advfs5_hdr_o24);
ADVFS_STATIC_ASSERT(offsetof(advfs5_hdr_t, blk_cnt) == 56, advfs5_hdr_o56);
ADVFS_STATIC_ASSERT(offsetof(advfs5_hdr_t, vd_index) == 72, advfs5_hdr_o72);
ADVFS_STATIC_ASSERT(offsetof(advfs5_hdr_t, incompat) == 80, advfs5_hdr_o80);
ADVFS_STATIC_ASSERT(offsetof(advfs5_hdr_t, log_blk) == 104, advfs5_hdr_o104);
ADVFS_STATIC_ASSERT(offsetof(advfs5_hdr_t, dev_size) == 136, advfs5_hdr_o136);
ADVFS_STATIC_ASSERT(offsetof(advfs5_hdr_t, hash_seed) == 152, advfs5_hdr_o152);
ADVFS_STATIC_ASSERT(offsetof(advfs5_hdr_t, member) == 168, advfs5_hdr_o168);
ADVFS_STATIC_ASSERT(offsetof(advfs5_hdr_t, meta_copy) == 176, advfs5_hdr_o176);
ADVFS_STATIC_ASSERT(offsetof(advfs5_hdr_t, crc32c) == 508, advfs5_hdr_o508);

/*
 * The address of a block in the filesystem: the block in bits 0 to 51, the
 * volume in bits 52 to 59, and 0 in the others. 0 is no address.
 */
#define ADVFS5_ADDR_BLK_BITS	52U
#define ADVFS5_ADDR_BLK_MASK	((1ULL << ADVFS5_ADDR_BLK_BITS) - 1)

/* Kinds of metadata blocks, for magic */
#define ADVFS5_BLK_CELLS	0x43355641U	/* "AV5C" on disk: cells */
#define ADVFS5_BLK_MAP		0x4D355641U	/* "AV5M": blocks of a group
						 * with nothing free */
#define ADVFS5_BLK_FILES	0x46355641U	/* "AV5F": file directory */
#define ADVFS5_BLK_TREE		0x54355641U	/* "AV5T" */
#define ADVFS5_BLK_BITMAP	0x42355641U	/* "AV5B": free space */
#define ADVFS5_BLK_SUMMARY	0x53355641U	/* "AV5S": of the bitmap */
#define ADVFS5_BLK_FOLDER	0x44355641U	/* "AV5D" */
#define ADVFS5_BLK_WORK		0x57355641U	/* "AV5W": unfinished work */
#define ADVFS5_BLK_QUOTA	0x51355641U	/* "AV5Q": use and limits */

/* At the start of every block of metadata */
typedef struct {
	uint32_t	magic;		/* off 0: ADVFS5_BLK_ */
	uint32_t	crc32c;		/* off 4: of the block, with 0 here */
	uint8_t		meta_uuid[16];	/* off 8: as in the volume header */
	uint64_t	addr;		/* off 24: of this block */
	uint64_t	file;		/* off 32: number of the owner */
	uint32_t	reuse;		/* off 40: reuse counter of the owner */
	uint32_t	spare1;		/* off 44 */
	uint64_t	seq;		/* off 48: segment of the log with the
					 * last change */
	uint64_t	pos;		/* off 56: of this block in the owner,
					 * 0 in a block of a tree */
	uint64_t	fileset;	/* off 64: of the owner, 0 for metadata
					 * of the filesystem itself */
	uint8_t		spare2[56];	/* off 72 */
} __attribute__((packed)) advfs5_blk_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_blk_t) == 128, advfs5_blk_sz);
ADVFS_STATIC_ASSERT(offsetof(advfs5_blk_t, addr) == 24, advfs5_blk_o24);
ADVFS_STATIC_ASSERT(offsetof(advfs5_blk_t, seq) == 48, advfs5_blk_o48);
ADVFS_STATIC_ASSERT(offsetof(advfs5_blk_t, fileset) == 64, advfs5_blk_o64);

#endif /* _ADVFS_ODS5_H */
