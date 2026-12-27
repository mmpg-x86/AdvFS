/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_hdr.c -- checks of the volume header of version 5
 */

#include "advfs/advfs_compat.h"
#include "advfs/advfs_units.h"
#include "advfs/ods_endian.h"
#include "advfs5_crc.h"
#include "advfs5_hdr.h"

/* Bytes in a file system end here, as file offsets in Linux do */
#define MAX_BYTES	0x7FFFFFFFFFFFFFFFULL

/* 4, 16 or 64 KiB. Returns the power of 2, or 0. */
static unsigned int
size_bits(uint32_t size)
{
	return size == 4096 ? 12 : size == 16384 ? 14 : size == 65536 ? 16 : 0;
}

/* Do the two ranges of bytes have a byte in common? */
static bool
overlap(uint64_t a, uint64_t a_len, uint64_t b, uint64_t b_len)
{
	return a < b + b_len && b < a + a_len;
}

static bool
is_zero(const uint8_t *p, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		if (p[i])
			return false;
	return true;
}

void
advfs5_hdr_seal(advfs5_hdr_t *h)
{
	h->crc32c = ADVFS_W32(advfs5_crc32c(h, offsetof(advfs5_hdr_t, crc32c)));
}

unsigned int
advfs5_hdr_blk_bits(const advfs5_hdr_t *h)
{
	return size_bits(ADVFS_R32(h->blk_size));
}

enum advfs5_hdr_state
advfs5_hdr_check(const advfs5_hdr_t *h, uint64_t pos)
{
	uint64_t cnt = ADVFS_R64(h->blk_cnt);
	uint64_t log = ADVFS_R64(h->log_blk);
	uint64_t log_cnt = ADVFS_R64(h->log_blk_cnt);
	uint64_t meta = ADVFS_R64(h->meta_blk);
	uint64_t copy = ADVFS_R64(h->meta_copy);
	uint64_t far_pos = ADVFS_R64(h->far_pos);
	uint32_t align = ADVFS_R32(h->align_size);
	uint32_t vd = ADVFS_R16(h->vd_index);
	uint32_t flags = ADVFS_R32(h->flags);
	unsigned int bits;
	uint64_t bytes, log_len;

	if (ADVFS_R32(h->magic) != ADVFS_MAGIC_V5)
		return ADVFS5_HDR_NONE;
	if (ADVFS_R32(h->crc32c) !=
	    advfs5_crc32c(h, offsetof(advfs5_hdr_t, crc32c)))
		return ADVFS5_HDR_CRC;
	if (ADVFS_R32(h->layout_rev) != ADVFS5_LAYOUT_REV)
		return ADVFS5_HDR_REV;

	/* The header of an image that is a file on this volume has another
	 * position in it than the one where it is found */
	if (ADVFS_R64(h->pos) != pos || (pos != ADVFS5_HDR_POS &&
	    pos != ADVFS5_HDR_NEAR_POS && pos != far_pos))
		return ADVFS5_HDR_POSITION;
	if (flags & ADVFS5_HDR_UPGRADING)
		return ADVFS5_HDR_UNFINISHED;
	if (flags)
		return ADVFS5_HDR_FLAGS;

	bits = size_bits(ADVFS_R32(h->blk_size));
	if (!bits || !size_bits(align))
		return ADVFS5_HDR_BLK_SIZE;
	if (vd == 0 || vd > ADVFS5_MAX_VD ||
	    is_zero(h->meta_uuid, sizeof(h->meta_uuid)) || !h->member)
		return ADVFS5_HDR_VOLUME;

	/* From here on all blocks of the volume can be counted in bytes */
	if (cnt > advfs_bytes_to_blks(MAX_BYTES, bits) ||
	    cnt <= advfs_bytes_to_blks(ADVFS5_RESERVED, bits))
		return ADVFS5_HDR_SIZE;
	bytes = advfs_blks_to_bytes(cnt, bits);

	/* One unit for each of its anchors, and at least one for the ring. No
	 * division of 64-bit numbers here, 32-bit kernels do not have it. */
	if (vd != 1) {
		if (log || log_cnt)
			return ADVFS5_HDR_LOG;
	} else if (log >= cnt || log_cnt > cnt - log ||
	    advfs_blks_to_bytes(log, bits) < ADVFS5_RESERVED ||
	    (advfs_blks_to_bytes(log, bits) & (align - 1)) ||
	    (advfs_blks_to_bytes(log_cnt, bits) & (align - 1)) ||
	    advfs_blks_to_bytes(log_cnt, bits) < 3ULL * align) {
		return ADVFS5_HDR_LOG;
	}
	log = advfs_blks_to_bytes(log, bits);
	log_len = advfs_blks_to_bytes(log_cnt, bits);

	if (meta >= cnt || advfs_blks_to_bytes(meta, bits) < ADVFS5_RESERVED ||
	    overlap(advfs_blks_to_bytes(meta, bits), 1ULL << bits, log,
	    log_len))
		return ADVFS5_HDR_META;
	if (copy >= cnt || advfs_blks_to_bytes(copy, bits) < ADVFS5_RESERVED ||
	    copy == meta || overlap(advfs_blks_to_bytes(copy, bits),
	    1ULL << bits, log, log_len))
		return ADVFS5_HDR_META;

	if (far_pos && (far_pos < ADVFS5_RESERVED ||
	    (far_pos & (ADVFS5_HDR_UNIT - 1)) || far_pos >= bytes ||
	    bytes - far_pos < ADVFS5_HDR_UNIT ||
	    overlap(far_pos, ADVFS5_HDR_UNIT, log, log_len) ||
	    overlap(far_pos, ADVFS5_HDR_UNIT,
	    advfs_blks_to_bytes(meta, bits), 1ULL << bits) ||
	    overlap(far_pos, ADVFS5_HDR_UNIT,
	    advfs_blks_to_bytes(copy, bits), 1ULL << bits)))
		return ADVFS5_HDR_FAR;

	if (ADVFS_R16(h->hash_type) != ADVFS5_HASH_SIPHASH_2_4)
		return ADVFS5_HDR_HASH;
	return ADVFS5_HDR_OK;
}

enum advfs5_hdr_order
advfs5_hdr_compare(const advfs5_hdr_t *h, const advfs5_hdr_t *copy)
{
	const uint64_t a = ADVFS_R64(h->generation);
	const uint64_t b = ADVFS_R64(copy->generation);
	/* Everything but pos and the checksum */
	const size_t from = offsetof(advfs5_hdr_t, meta_uuid);
	const size_t len = offsetof(advfs5_hdr_t, crc32c) - from;

	if (memcmp(h->meta_uuid, copy->meta_uuid, sizeof(h->meta_uuid)) != 0)
		return ADVFS5_HDR_OTHER;
	if (h->vd_index != copy->vd_index || h->member != copy->member)
		return ADVFS5_HDR_CONFLICT;
	if (a == b)
		return memcmp((const uint8_t *)h + from,
		    (const uint8_t *)copy + from, len) == 0 ?
		    ADVFS5_HDR_SAME : ADVFS5_HDR_CONFLICT;
	return b - a == 1 ? ADVFS5_HDR_NEWER : a - b == 1 ? ADVFS5_HDR_OLDER :
	    ADVFS5_HDR_CONFLICT;
}

const char *
advfs5_hdr_strstate(enum advfs5_hdr_state state)
{
	static const char *const text[ADVFS5_HDR_STATES] = {
		[ADVFS5_HDR_OK] = "ok",
		[ADVFS5_HDR_NONE] = "not a header of version 5",
		[ADVFS5_HDR_CRC] = "wrong checksum",
		[ADVFS5_HDR_REV] = "unknown layout revision",
		[ADVFS5_HDR_POSITION] = "belongs to another place",
		[ADVFS5_HDR_UNFINISHED] = "of an upgrade that has not finished",
		[ADVFS5_HDR_FLAGS] = "unknown marks",
		[ADVFS5_HDR_BLK_SIZE] = "impossible block size",
		[ADVFS5_HDR_VOLUME] = "impossible volume number, member number or UUID",
		[ADVFS5_HDR_SIZE] = "impossible volume size",
		[ADVFS5_HDR_LOG] = "impossible place of the log",
		[ADVFS5_HDR_META] = "impossible place of the metadata",
		[ADVFS5_HDR_FAR] = "impossible place of the far copy",
		[ADVFS5_HDR_HASH] = "unknown hash for names",
	};

	return (unsigned int)state < ADVFS5_HDR_STATES ? text[state] :
	    "unknown";
}

enum advfs5_access
advfs5_hdr_access(const advfs5_hdr_t *h, bool replay)
{
	if (ADVFS_R64(h->incompat) & ~ADVFS5_INCOMPAT_KNOWN)
		return ADVFS5_REFUSE;
	if (replay && (ADVFS_R64(h->log_incompat) & ~ADVFS5_LOG_INCOMPAT_KNOWN))
		return ADVFS5_REFUSE;
	if (ADVFS_R64(h->ro_compat) & ~ADVFS5_RO_COMPAT_KNOWN)
		return ADVFS5_READ_ONLY;
	return ADVFS5_READ_WRITE;
}

bool
advfs5_hdr_add_features(advfs5_hdr_t *h, uint64_t incompat, uint64_t ro_compat,
    uint64_t log_incompat)
{
	incompat |= ADVFS_R64(h->incompat);
	ro_compat |= ADVFS_R64(h->ro_compat);
	log_incompat |= ADVFS_R64(h->log_incompat);
	if (incompat == ADVFS_R64(h->incompat) &&
	    ro_compat == ADVFS_R64(h->ro_compat) &&
	    log_incompat == ADVFS_R64(h->log_incompat))
		return false;
	h->incompat = ADVFS_W64(incompat);
	h->ro_compat = ADVFS_W64(ro_compat);
	h->log_incompat = ADVFS_W64(log_incompat);
	h->generation = ADVFS_W64(ADVFS_R64(h->generation) + 1);
	advfs5_hdr_seal(h);
	return true;
}
