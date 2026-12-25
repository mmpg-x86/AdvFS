/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_blk.h -- the header of the metadata blocks of version 5
 *
 * For the kernel and for the tools. No I/O.
 */

#ifndef _ADVFS5_BLK_H
#define _ADVFS5_BLK_H

#include "advfs/advfs_compat.h"
#include "advfs/ods5.h"

/* What is wrong with a block, in the order of the checks */
enum advfs5_blk_state {
	ADVFS5_BLK_OK = 0,
	ADVFS5_BLK_NONE,	/* not a block of metadata */
	ADVFS5_BLK_CRC,		/* damaged, or only a part was written */
	ADVFS5_BLK_UUID,	/* of another filesystem */
	ADVFS5_BLK_ADDR,	/* written to a wrong place, or read from one */
	ADVFS5_BLK_KIND,
	ADVFS5_BLK_OWNER,	/* fileset, file or its reuse counter */
	ADVFS5_BLK_POS,		/* in the owner */
	ADVFS5_BLK_STATES
};

/* What a block belongs to, in the numbers of the CPU */
struct advfs5_blk_owner {
	uint32_t	magic;		/* ADVFS5_BLK_CELLS and so on */
	uint32_t	reuse;
	uint64_t	fileset;
	uint64_t	file;
	uint64_t	pos;
};

/* 0 if there is no such address */
uint64_t advfs5_addr(uint32_t vd, uint64_t blk);
bool advfs5_addr_valid(uint64_t addr);
uint32_t advfs5_addr_vd(uint64_t addr);
uint64_t advfs5_addr_blk(uint64_t addr);

/* A new block of size bytes: the header, and zeros. Not sealed. */
void advfs5_blk_init(void *blk, uint32_t size, const uint8_t uuid[16],
    uint64_t addr, const struct advfs5_blk_owner *owner);

/* Set the number of the segment and the checksum, before it is written */
void advfs5_blk_seal(void *blk, uint32_t size, uint64_t seq);

/*
 * The block of size bytes that was read from addr. Without an owner only what
 * is true for any block, as for a scan. Only with ADVFS5_BLK_CRC and
 * ADVFS5_BLK_NONE nothing in the block can be trusted.
 */
enum advfs5_blk_state advfs5_blk_check(const void *blk, uint32_t size,
    const uint8_t uuid[16], uint64_t addr, const struct advfs5_blk_owner *owner);

/* Only the part about the owner. For a block that is in memory and was checked
 * when it was read: the checksum is wrong after a change, until it is sealed. */
enum advfs5_blk_state advfs5_blk_fits(const void *blk,
    const struct advfs5_blk_owner *owner);

/* A few words for a message, never NULL */
const char *advfs5_blk_strstate(enum advfs5_blk_state state);

#endif /* _ADVFS5_BLK_H */
