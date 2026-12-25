/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_units.h -- between bytes and the blocks of a volume
 *
 * A block has 1 << bits bytes: 13 for the volumes up to version 4, and 12, 14
 * or 16 for version 5. For the kernel and for the tools.
 */

#ifndef _ADVFS_UNITS_H
#define _ADVFS_UNITS_H

#include "advfs_compat.h"

/* Whole blocks in that many bytes, also: the block that has byte number bytes */
static inline uint64_t advfs_bytes_to_blks(uint64_t bytes, unsigned int bits)
{
	return bytes >> bits;
}

/* Blocks needed for that many bytes. Right up to the last 64-bit number. */
static inline uint64_t advfs_bytes_to_blks_up(uint64_t bytes, unsigned int bits)
{
	return (bytes >> bits) + ((bytes & (((uint64_t)1 << bits) - 1)) != 0);
}

/* The caller knows that the result fits into 64 bits */
static inline uint64_t advfs_blks_to_bytes(uint64_t blks, unsigned int bits)
{
	return blks << bits;
}

/* In the 512-byte sectors of Linux and Tru64 */
static inline uint64_t advfs_blks_to_sectors(uint64_t blks, unsigned int bits)
{
	return blks << (bits - 9);
}

#endif /* _ADVFS_UNITS_H */
