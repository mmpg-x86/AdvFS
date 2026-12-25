/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ods5_log.h -- on-disk structures of the log of version 5
 *
 * The first and the last alignment unit of the log hold the anchors A and B,
 * the ring is between them. Its pages have 4 KiB, whatever size a block of the
 * volume has. Numbers are little-endian, checksums are CRC32C.
 */

#ifndef _ADVFS_ODS5_LOG_H
#define _ADVFS_ODS5_LOG_H

#include "advfs_compat.h"

#define ADVFS5_LOG_REV		1U
#define ADVFS5_LOG_PGSZ		4096U
#define ADVFS5_LOG_MAX_FLIGHT	4U	/* segments written at a time */
#define ADVFS5_LOG_MAX_SEG	16384U	/* pages, and a quarter of the ring */

#define ADVFS5_ANCHOR_MAGIC	0x414C5641U	/* "AVLA" */
#define ADVFS5_LOGPG_MAGIC	0x504C5641U	/* "AVLP" */
#define ADVFS5_SEG_MAGIC	0x534C5641U	/* "AVLS" */
#define ADVFS5_FOOT_MAGIC	0x464C5641U	/* "AVLF" */

#define ADVFS5_ANCHOR_CLEAN	0x1U	/* set only at unmount */

/* In one sector of 512 bytes, which a disk writes as a whole or not at all */
typedef struct {
	uint32_t	magic;		/* off 0: ADVFS5_ANCHOR_MAGIC */
	uint32_t	rev;		/* off 4: ADVFS5_LOG_REV */
	uint8_t		meta_uuid[16];	/* off 8 */
	uint64_t	generation;	/* off 24: the highest one wins */
	uint64_t	epoch;		/* off 32: goes up with every writable
					 * mount and every recovery */
	uint64_t	tail_pos;	/* off 40: page of the ring where the
					 * oldest segment that is needed starts */
	uint64_t	tail_seq;	/* off 48: number of that segment */
	uint64_t	ring_pages;	/* off 56 */
	uint32_t	flags;		/* off 64: ADVFS5_ANCHOR_ */
	uint32_t	which;		/* off 68: 0 is A, 1 is B */
	uint32_t	align_size;	/* off 72: bytes */
	uint32_t	max_seg;	/* off 76: largest segment in pages */
	uint32_t	max_flight;	/* off 80: 1 to ADVFS5_LOG_MAX_FLIGHT */
	uint32_t	spare1;		/* off 84 */
	uint64_t	durable_seq;	/* off 88: up to this segment, all were
					 * durable when this was written */
	uint8_t		spare2[28];	/* off 96 */
	uint32_t	crc32c;		/* off 124: of the bytes before it */
} __attribute__((packed)) advfs5_anchor_t;

/* At the start of every page of the ring */
typedef struct {
	uint32_t	magic;		/* off 0: ADVFS5_LOGPG_MAGIC */
	uint32_t	crc32c;		/* off 4: of the page, with 0 here */
	uint8_t		meta_uuid[16];	/* off 8 */
	uint64_t	epoch;		/* off 24 */
	uint64_t	seq;		/* off 32: number of the segment */
	uint32_t	index;		/* off 40: of the page in the segment */
	uint32_t	pages;		/* off 44: of the segment */
	uint32_t	used;		/* off 48: bytes after this header */
	uint8_t		spare[12];	/* off 52 */
} __attribute__((packed)) advfs5_logpg_t;

/*
 * What follows the headers of the pages of a segment is one stream of bytes. It
 * starts with this, and then come the records.
 */
#define ADVFS5_SEG_MERGED	1U
#define ADVFS5_SEG_FAST		2U	/* reserved */

typedef struct {
	uint32_t	magic;		/* off 0: ADVFS5_SEG_MAGIC */
	uint16_t	type;		/* off 4: ADVFS5_SEG_ */
	uint16_t	hdr_len;	/* off 6 */
	uint64_t	seq;		/* off 8 */
	uint64_t	pos;		/* off 16: of its first page */
	uint32_t	pages;		/* off 24 */
	uint32_t	prev_crc;	/* off 28: crc32c of the last page of the
					 * segment before it, 0 in the first
					 * one of an epoch */
	uint64_t	durable_seq;	/* off 32: up to this one, all were
					 * durable when this one was written */
	uint64_t	first_txn;	/* off 40 */
	uint64_t	last_txn;	/* off 48 */
	uint32_t	recs;		/* off 56 */
	uint32_t	spare;		/* off 60 */
} __attribute__((packed)) advfs5_seg_t;

/* The last bytes of the last page of a segment, not a part of the stream */
typedef struct {
	uint32_t	magic;		/* off 0: ADVFS5_FOOT_MAGIC */
	uint32_t	pages;		/* off 4 */
	uint64_t	seq;		/* off 8 */
	uint64_t	stream_len;	/* off 16 */
	uint32_t	crc_crc;	/* off 24: CRC32C of the crc32c fields of
					 * all pages before the last */
	uint32_t	spare;		/* off 28 */
} __attribute__((packed)) advfs5_foot_t;

/* Records start at a multiple of 8 bytes in the stream */
#define ADVFS5_REC_WHOLE	1U	/* the bytes of the block follow */
#define ADVFS5_REC_PIECE	2U	/* advfs5_piece_t follows, and bytes */

typedef struct {
	uint16_t	type;		/* off 0: ADVFS5_REC_ */
	uint16_t	flags;		/* off 2 */
	uint32_t	len;		/* off 4: of the whole record, always a
					 * multiple of 8, without padding */
	uint16_t	vd;		/* off 8: volume */
	uint8_t		spare[6];	/* off 10 */
	uint64_t	blk;		/* off 16 */
} __attribute__((packed)) advfs5_rec_t;

typedef struct {
	uint64_t	base_seq;	/* off 0: segment with the whole block */
	uint16_t	off;		/* off 8: in the block */
	uint16_t	len;		/* off 10 */
	uint32_t	spare;		/* off 12 */
} __attribute__((packed)) advfs5_piece_t;

ADVFS_STATIC_ASSERT(sizeof(advfs5_anchor_t) == 128, advfs5_anchor_sz);
ADVFS_STATIC_ASSERT(sizeof(advfs5_logpg_t) == 64, advfs5_logpg_sz);
ADVFS_STATIC_ASSERT(sizeof(advfs5_seg_t) == 64, advfs5_seg_sz);
ADVFS_STATIC_ASSERT(sizeof(advfs5_foot_t) == 32, advfs5_foot_sz);
ADVFS_STATIC_ASSERT(sizeof(advfs5_rec_t) == 24, advfs5_rec_sz);
ADVFS_STATIC_ASSERT(sizeof(advfs5_piece_t) == 16, advfs5_piece_sz);

#endif /* _ADVFS_ODS5_LOG_H */
