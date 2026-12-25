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
#define ADVFS5_LAYOUT_REV	1U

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
#define ADVFS5_RO_COMPAT_KNOWN		0ULL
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
	uint8_t		spare3[340];	/* off 168 */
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
ADVFS_STATIC_ASSERT(offsetof(advfs5_hdr_t, crc32c) == 508, advfs5_hdr_o508);

#endif /* _ADVFS_ODS5_H */
