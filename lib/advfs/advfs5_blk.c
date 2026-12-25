/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_blk.c -- the header of the metadata blocks of version 5
 */

#include "advfs/advfs_compat.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_crc.h"

/* Of the whole block */
static uint32_t
blk_crc(const void *blk, uint32_t size)
{
	return advfs5_crc32c_hole(blk, size, offsetof(advfs5_blk_t, crc32c));
}

static bool
is_kind(uint32_t magic)
{
	switch (magic) {
	case ADVFS5_BLK_CELLS:
	case ADVFS5_BLK_MAP:
	case ADVFS5_BLK_FILES:
	case ADVFS5_BLK_TREE:
	case ADVFS5_BLK_BITMAP:
	case ADVFS5_BLK_SUMMARY:
	case ADVFS5_BLK_FOLDER:
	case ADVFS5_BLK_WORK:
	case ADVFS5_BLK_QUOTA:
		return true;
	}
	return false;
}

uint64_t
advfs5_addr(uint32_t vd, uint64_t blk)
{
	if (vd == 0 || vd > ADVFS5_MAX_VD || blk > ADVFS5_ADDR_BLK_MASK)
		return 0;
	return (uint64_t)vd << ADVFS5_ADDR_BLK_BITS | blk;
}

bool
advfs5_addr_valid(uint64_t addr)
{
	uint64_t vd = addr >> ADVFS5_ADDR_BLK_BITS;

	return vd != 0 && vd <= ADVFS5_MAX_VD;
}

uint32_t
advfs5_addr_vd(uint64_t addr)
{
	return (addr >> ADVFS5_ADDR_BLK_BITS) & 0xFF;
}

uint64_t
advfs5_addr_blk(uint64_t addr)
{
	return addr & ADVFS5_ADDR_BLK_MASK;
}

void
advfs5_blk_init(void *blk, uint32_t size, const uint8_t uuid[16], uint64_t addr,
    const struct advfs5_blk_owner *owner)
{
	advfs5_blk_t *h = blk;

	memset(blk, 0, size);
	h->magic = ADVFS_W32(owner->magic);
	memcpy(h->meta_uuid, uuid, sizeof(h->meta_uuid));
	h->addr = ADVFS_W64(addr);
	h->file = ADVFS_W64(owner->file);
	h->reuse = ADVFS_W32(owner->reuse);
	h->pos = ADVFS_W64(owner->pos);
	h->fileset = ADVFS_W64(owner->fileset);
}

void
advfs5_blk_seal(void *blk, uint32_t size, uint64_t seq)
{
	advfs5_blk_t *h = blk;

	if (size < sizeof(*h))
		return;
	h->seq = ADVFS_W64(seq);
	h->crc32c = ADVFS_W32(blk_crc(blk, size));
}

enum advfs5_blk_state
advfs5_blk_check(const void *blk, uint32_t size, const uint8_t uuid[16],
    uint64_t addr, const struct advfs5_blk_owner *owner)
{
	const advfs5_blk_t *h = blk;

	if (size < sizeof(*h) || !is_kind(ADVFS_R32(h->magic)))
		return ADVFS5_BLK_NONE;
	if (ADVFS_R32(h->crc32c) != blk_crc(blk, size))
		return ADVFS5_BLK_CRC;
	if (memcmp(h->meta_uuid, uuid, sizeof(h->meta_uuid)))
		return ADVFS5_BLK_UUID;
	if (ADVFS_R64(h->addr) != addr)
		return ADVFS5_BLK_ADDR;
	return owner ? advfs5_blk_fits(blk, owner) : ADVFS5_BLK_OK;
}

enum advfs5_blk_state
advfs5_blk_fits(const void *blk, const struct advfs5_blk_owner *owner)
{
	const advfs5_blk_t *h = blk;

	if (ADVFS_R32(h->magic) != owner->magic)
		return ADVFS5_BLK_KIND;
	if (ADVFS_R64(h->fileset) != owner->fileset ||
	    ADVFS_R64(h->file) != owner->file ||
	    ADVFS_R32(h->reuse) != owner->reuse)
		return ADVFS5_BLK_OWNER;
	if (ADVFS_R64(h->pos) != owner->pos)
		return ADVFS5_BLK_POS;
	return ADVFS5_BLK_OK;
}

const char *
advfs5_blk_strstate(enum advfs5_blk_state state)
{
	static const char *const text[ADVFS5_BLK_STATES] = {
		[ADVFS5_BLK_OK] = "ok",
		[ADVFS5_BLK_NONE] = "not a block of metadata",
		[ADVFS5_BLK_CRC] = "wrong checksum",
		[ADVFS5_BLK_UUID] = "belongs to another filesystem",
		[ADVFS5_BLK_ADDR] = "belongs to another place",
		[ADVFS5_BLK_KIND] = "another kind of block",
		[ADVFS5_BLK_OWNER] = "belongs to another file",
		[ADVFS5_BLK_POS] = "belongs to another place in the file",
	};

	return (unsigned int)state < ADVFS5_BLK_STATES ? text[state] :
	    "unknown";
}
