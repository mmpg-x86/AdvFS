/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * units_vectors.h -- numbers for the tests of include/advfs/advfs_units.h
 *
 * For test_units and for the KUnit tests of the module. Only an array, in
 * types that both have.
 */

#ifndef _UNITS_VECTORS_H
#define _UNITS_VECTORS_H

struct units_vector {
	unsigned int	bits;		/* of the block size */
	uint64_t	bytes;
	uint64_t	down;		/* whole blocks in it */
	uint64_t	up;		/* blocks needed for it */
};

static const struct units_vector units_vectors[] = {
	/* 4 KiB */
	{ 12, 0, 0, 0 },
	{ 12, 1, 0, 1 },
	{ 12, 4095, 0, 1 },
	{ 12, 4096, 1, 1 },
	{ 12, 4097, 1, 2 },
	{ 12, 0x0FFFFFFFFFFFULL, 0xFFFFFFFFULL, 0x100000000ULL },
	{ 12, 0x100000000000ULL, 0x100000000ULL, 0x100000000ULL },
	{ 12, 0x7FFFFFFFFFFFFFFFULL, 0x7FFFFFFFFFFFFULL, 0x8000000000000ULL },
	{ 12, 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFULL, 0x10000000000000ULL },
	/* 8 KiB. The largest file of version 4 ends at 2^45 - 8192. */
	{ 13, 0, 0, 0 },
	{ 13, 1, 0, 1 },
	{ 13, 8191, 0, 1 },
	{ 13, 8192, 1, 1 },
	{ 13, 8193, 1, 2 },
	{ 13, 0x1FFFFFFFDFFFULL, 0xFFFFFFFEULL, 0xFFFFFFFFULL },
	{ 13, 0x1FFFFFFFE000ULL, 0xFFFFFFFFULL, 0xFFFFFFFFULL },
	{ 13, 0x1FFFFFFFE001ULL, 0xFFFFFFFFULL, 0x100000000ULL },
	{ 13, 0x7FFFFFFFFFFFFFFFULL, 0x3FFFFFFFFFFFFULL, 0x4000000000000ULL },
	{ 13, 0xFFFFFFFFFFFFFFFFULL, 0x7FFFFFFFFFFFFULL, 0x8000000000000ULL },
	/* 16 KiB */
	{ 14, 0, 0, 0 },
	{ 14, 1, 0, 1 },
	{ 14, 16383, 0, 1 },
	{ 14, 16384, 1, 1 },
	{ 14, 16385, 1, 2 },
	{ 14, 0x3FFFFFFFFFFFULL, 0xFFFFFFFFULL, 0x100000000ULL },
	{ 14, 0x7FFFFFFFFFFFFFFFULL, 0x1FFFFFFFFFFFFULL, 0x2000000000000ULL },
	{ 14, 0xFFFFFFFFFFFFFFFFULL, 0x3FFFFFFFFFFFFULL, 0x4000000000000ULL },
	/* 64 KiB */
	{ 16, 0, 0, 0 },
	{ 16, 1, 0, 1 },
	{ 16, 65535, 0, 1 },
	{ 16, 65536, 1, 1 },
	{ 16, 65537, 1, 2 },
	{ 16, 0xFFFFFFFFFFFFULL, 0xFFFFFFFFULL, 0x100000000ULL },
	{ 16, 0x7FFFFFFFFFFFFFFFULL, 0x7FFFFFFFFFFFULL, 0x800000000000ULL },
	{ 16, 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFULL, 0x1000000000000ULL },
};

#endif /* _UNITS_VECTORS_H */
