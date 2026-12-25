/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * blk5_vectors.h -- metadata blocks of version 5 that are right or wrong
 *
 * For test_blk5 and for the KUnit tests of the module.
 */

#ifndef _BLK5_VECTORS_H
#define _BLK5_VECTORS_H

#include "advfs/ods_endian.h"
#include "advfs5_blk.h"

#define BLK5_ADDR	((7ULL << 52) | 0x123456789ABCDULL)

struct blk5_vector {
	const char		*name;
	size_t			off;	/* of a change, or BLK5_LAST */
	unsigned int		size;	/* bytes, 0: no change */
	uint64_t		value;
	bool			sealed;	/* the checksum is made after it */
	enum advfs5_blk_state	want;
	enum advfs5_blk_state	scan;	/* without an owner */
};

#define F(field)	offsetof(advfs5_blk_t, field), \
			sizeof(((advfs5_blk_t *)0)->field)
#define BLK5_LAST	((size_t)-1)	/* the last byte of the block */
#define BAD(s)		ADVFS5_BLK_##s, ADVFS5_BLK_##s
#define ONLY_OWNER(s)	ADVFS5_BLK_##s, ADVFS5_BLK_OK

static const struct blk5_vector blk5_vectors[] = {
	{ "as it is", 0, 0, 0, true, BAD(OK) },
	{ "another segment", F(seq), 9, true, BAD(OK) },
	{ "spare in use", F(spare1), 1, true, BAD(OK) },
	{ "zeros", F(magic), 0, true, BAD(NONE) },
	{ "volume header", F(magic), 0x53466441, true, BAD(NONE) },
	{ "another checksum", F(crc32c), 0, false, BAD(CRC) },
	{ "changed segment number", F(seq), 9, false, BAD(CRC) },
	{ "changed kind", F(magic), ADVFS5_BLK_TREE, false, BAD(CRC) },
	{ "changed first byte after the header", 128, 1, 1, false, BAD(CRC) },
	{ "changed last byte", BLK5_LAST, 1, 1, false, BAD(CRC) },
	{ "another UUID", 23, 1, 0, true, BAD(UUID) },
	{ "another block", F(addr), BLK5_ADDR + 1, true, BAD(ADDR) },
	{ "another volume", F(addr), BLK5_ADDR + (1ULL << 52), true,
	    BAD(ADDR) },
	{ "mark in the address", F(addr), BLK5_ADDR | 1ULL << 63, true,
	    BAD(ADDR) },
	{ "another kind", F(magic), ADVFS5_BLK_TREE, true, ONLY_OWNER(KIND) },
	{ "another fileset", F(fileset), 4, true, ONLY_OWNER(OWNER) },
	{ "another file", F(file), 1ULL << 40, true, ONLY_OWNER(OWNER) },
	{ "an older file with this number", F(reuse), 5, true,
	    ONLY_OWNER(OWNER) },
	{ "another place in the file", F(pos), (1ULL << 33) + 1, true,
	    ONLY_OWNER(POS) },
};

#undef F
#undef BAD
#undef ONLY_OWNER

static const uint8_t blk5_uuid[16] = {
	1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16
};

static const struct advfs5_blk_owner blk5_owner = {
	.magic = ADVFS5_BLK_CELLS, .reuse = 6, .fileset = 3,
	.file = 1ULL << 33, .pos = 1ULL << 33,
};

/* What the check says about a case, in a block of size bytes */
static inline enum advfs5_blk_state
blk5_run(const struct blk5_vector *v, uint8_t *blk, uint32_t size, bool scan)
{
	size_t off = v->off == BLK5_LAST ? size - 1 : v->off;
	unsigned int i;

	advfs5_blk_init(blk, size, blk5_uuid, BLK5_ADDR, &blk5_owner);
	advfs5_blk_seal(blk, size, 8);
	for (i = 0; i < v->size; i++)
		blk[off + i] = (uint8_t)(v->value >> (8 * i));
	if (v->sealed)
		advfs5_blk_seal(blk, size, ADVFS_R64(((advfs5_blk_t *)
		    blk)->seq));
	return advfs5_blk_check(blk, size, blk5_uuid, BLK5_ADDR,
	    scan ? NULL : &blk5_owner);
}

/* The checksum of a block of zeros, with this header, by another program */
#define BLK5_GOLDEN_CRC	0x0A059B74U

static inline uint32_t
blk5_golden(uint8_t *blk)
{
	advfs5_blk_init(blk, 4096, blk5_uuid, BLK5_ADDR, &blk5_owner);
	advfs5_blk_seal(blk, 4096, 8);
	return ADVFS_R32(((advfs5_blk_t *)blk)->crc32c);
}

struct blk5_addr_vector {
	uint32_t	vd;
	uint64_t	blk;
	uint64_t	addr;		/* 0: there is none */
};

static const struct blk5_addr_vector blk5_addr_vectors[] = {
	{ 1, 0, 1ULL << 52 },
	{ 1, 5, (1ULL << 52) + 5 },
	{ 255, (1ULL << 52) - 1, (1ULL << 60) - 1 },
	{ 0, 5, 0 },
	{ 256, 5, 0 },
	{ 1, 1ULL << 52, 0 },
	{ 1, ~0ULL, 0 },
};

#endif /* _BLK5_VECTORS_H */
