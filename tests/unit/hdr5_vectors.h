/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hdr5_vectors.h -- headers of version 5 that are right or wrong
 *
 * For test_hdr5 and for the KUnit tests of the module. Each case is the header
 * of hdr5_base() with a few fields changed.
 */

#ifndef _HDR5_VECTORS_H
#define _HDR5_VECTORS_H

#include "advfs/ods_endian.h"
#include "advfs5_hdr.h"

#define HDR5_FAR	((1ULL << 40) - ADVFS5_HDR_UNIT)

#define HDR5_COPY	(1ULL << 23)	/* a block */

struct hdr5_change {
	size_t		off;
	unsigned int	size;		/* bytes, 0 ends the list */
	uint64_t	value;
};

struct hdr5_vector {
	const char		*name;
	uint64_t		at;	/* found there, 0: ADVFS5_HDR_POS */
	bool			unsealed;
	enum advfs5_hdr_state	want;
	struct hdr5_change	change[6];
};

/* Volume 1 of 1 TiB with blocks of 4 KiB and a log of 512 MiB */
static inline void
hdr5_base(advfs5_hdr_t *h)
{
	size_t i;

	memset(h, 0, sizeof(*h));
	h->magic = ADVFS_W32(ADVFS_MAGIC_V5);
	h->layout_rev = ADVFS_W32(ADVFS5_LAYOUT_REV);
	h->generation = ADVFS_W64(7);
	h->pos = ADVFS_W64(ADVFS5_HDR_POS);
	for (i = 0; i < 16; i++) {
		h->meta_uuid[i] = (uint8_t)(0xA0 + i);
		h->uuid[i] = (uint8_t)(0xB0 + i);
		h->hash_seed[i] = (uint8_t)(0xC0 + i);
	}
	h->blk_cnt = ADVFS_W64(1ULL << 28);
	h->blk_size = ADVFS_W32(4096);
	h->align_size = ADVFS_W32(4096);
	h->vd_index = ADVFS_W16(1);
	h->log_blk = ADVFS_W64(1024);
	h->log_blk_cnt = ADVFS_W64(131072);
	h->meta_blk = ADVFS_W64(64);
	h->far_pos = ADVFS_W64(HDR5_FAR);
	h->dev_size = ADVFS_W64(1ULL << 40);
	h->hash_type = ADVFS_W16(ADVFS5_HASH_SIPHASH_2_4);
	h->member = ADVFS_W64(1);
	h->meta_copy = ADVFS_W64(HDR5_COPY);
}

#define F(field)	offsetof(advfs5_hdr_t, field), \
			sizeof(((advfs5_hdr_t *)0)->field)

static const struct hdr5_vector hdr5_vectors[] = {
	/* Right */
	{ "as it is", 0, false, ADVFS5_HDR_OK, { { 0, 0, 0 } } },
	{ "near copy", ADVFS5_HDR_NEAR_POS, false, ADVFS5_HDR_OK,
	    { { F(pos), ADVFS5_HDR_NEAR_POS } } },
	{ "far copy", HDR5_FAR, false, ADVFS5_HDR_OK,
	    { { F(pos), HDR5_FAR } } },
	{ "no far copy", 0, false, ADVFS5_HDR_OK, { { F(far_pos), 0 } } },
	{ "volume 255", 0, false, ADVFS5_HDR_OK,
	    { { F(vd_index), 255 }, { F(log_blk), 0 },
	      { F(log_blk_cnt), 0 } } },
	{ "blocks of 16 KiB", 0, false, ADVFS5_HDR_OK,
	    { { F(blk_size), 16384 }, { F(blk_cnt), 1ULL << 26 } } },
	{ "blocks of 64 KiB", 0, false, ADVFS5_HDR_OK,
	    { { F(blk_size), 65536 }, { F(blk_cnt), 1ULL << 24 } } },
	{ "unit of 64 KiB", 0, false, ADVFS5_HDR_OK,
	    { { F(align_size), 65536 } } },
	{ "largest volume, 4 KiB", 0, false, ADVFS5_HDR_OK,
	    { { F(blk_cnt), 0x7FFFFFFFFFFFFULL } } },
	{ "largest volume, 64 KiB", 0, false, ADVFS5_HDR_OK,
	    { { F(blk_size), 65536 }, { F(blk_cnt), 0x7FFFFFFFFFFFULL } } },
	{ "smallest log", 0, false, ADVFS5_HDR_OK,
	    { { F(log_blk_cnt), 3 } } },
	{ "log to the end", 0, false, ADVFS5_HDR_OK,
	    { { F(log_blk_cnt), (1ULL << 28) - 1024 }, { F(far_pos), 0 },
	      { F(meta_copy), 65 } } },
	{ "metadata in the last block", 0, false, ADVFS5_HDR_OK,
	    { { F(meta_blk), (1ULL << 28) - 1 }, { F(far_pos), 0 } } },

	/* Wrong */
	{ "magic of version 4", 0, false, ADVFS5_HDR_NONE,
	    { { F(magic), 0x12345678 } } },
	{ "changed after the checksum", 0, true, ADVFS5_HDR_CRC,
	    { { F(generation), 8 } } },
	{ "spare changed after the checksum", 0, true, ADVFS5_HDR_CRC,
	    { { 507, 1, 1 } } },
	{ "layout revision 0", 0, false, ADVFS5_HDR_REV,
	    { { F(layout_rev), 0 } } },
	{ "next layout revision", 0, false, ADVFS5_HDR_REV,
	    { { F(layout_rev), ADVFS5_LAYOUT_REV + 1 } } },
	{ "header at the near place", ADVFS5_HDR_NEAR_POS, false,
	    ADVFS5_HDR_POSITION, { { 0, 0, 0 } } },
	{ "copy at the main place", 0, false, ADVFS5_HDR_POSITION,
	    { { F(pos), ADVFS5_HDR_NEAR_POS } } },
	{ "a place that is not the far one", 1ULL << 30, false,
	    ADVFS5_HDR_POSITION, { { F(pos), 1ULL << 30 } } },
	{ "copy of an unfinished upgrade", ADVFS5_HDR_NEAR_POS, false,
	    ADVFS5_HDR_UNFINISHED,
	    { { F(pos), ADVFS5_HDR_NEAR_POS },
	      { F(flags), ADVFS5_HDR_UPGRADING } } },
	{ "unknown flag", 0, false, ADVFS5_HDR_FLAGS,
	    { { F(flags), 0x80000000U } } },
	{ "blocks of 0", 0, false, ADVFS5_HDR_BLK_SIZE,
	    { { F(blk_size), 0 } } },
	{ "blocks of 8 KiB", 0, false, ADVFS5_HDR_BLK_SIZE,
	    { { F(blk_size), 8192 } } },
	{ "blocks of 128 KiB", 0, false, ADVFS5_HDR_BLK_SIZE,
	    { { F(blk_size), 131072 } } },
	{ "unit of 0", 0, false, ADVFS5_HDR_BLK_SIZE,
	    { { F(align_size), 0 } } },
	{ "unit of 512", 0, false, ADVFS5_HDR_BLK_SIZE,
	    { { F(align_size), 512 } } },
	{ "volume 0", 0, false, ADVFS5_HDR_VOLUME, { { F(vd_index), 0 } } },
	{ "volume 256", 0, false, ADVFS5_HDR_VOLUME,
	    { { F(vd_index), 256 } } },
	{ "no UUID", 0, false, ADVFS5_HDR_VOLUME,
	    { { 24, 8, 0 }, { 32, 8, 0 } } },
	{ "no blocks", 0, false, ADVFS5_HDR_SIZE, { { F(blk_cnt), 0 } } },
	{ "only the reserved part", 0, false, ADVFS5_HDR_SIZE,
	    { { F(blk_cnt), 64 } } },
	{ "a block too many, 4 KiB", 0, false, ADVFS5_HDR_SIZE,
	    { { F(blk_cnt), 0x8000000000000ULL } } },
	{ "a block too many, 64 KiB", 0, false, ADVFS5_HDR_SIZE,
	    { { F(blk_size), 65536 }, { F(blk_cnt), 0x800000000000ULL } } },
	{ "all ones", 0, false, ADVFS5_HDR_SIZE, { { F(blk_cnt), ~0ULL } } },
	{ "no log", 0, false, ADVFS5_HDR_LOG,
	    { { F(log_blk), 0 }, { F(log_blk_cnt), 0 } } },
	{ "log in the reserved part", 0, false, ADVFS5_HDR_LOG,
	    { { F(log_blk), 63 } } },
	{ "log behind the end", 0, false, ADVFS5_HDR_LOG,
	    { { F(log_blk), 1ULL << 28 } } },
	{ "log over the end", 0, false, ADVFS5_HDR_LOG,
	    { { F(log_blk_cnt), (1ULL << 28) - 1023 } } },
	{ "log with a length that starts again at 0", 0, false,
	    ADVFS5_HDR_LOG, { { F(log_blk_cnt), ~0ULL - 512 } } },
	{ "log without a ring", 0, false, ADVFS5_HDR_LOG,
	    { { F(log_blk_cnt), 2 } } },
	{ "log not on a unit", 0, false, ADVFS5_HDR_LOG,
	    { { F(align_size), 16384 }, { F(log_blk), 1025 } } },
	{ "log with a part of a unit", 0, false, ADVFS5_HDR_LOG,
	    { { F(align_size), 16384 }, { F(log_blk_cnt), 131073 } } },
	{ "log on volume 2", 0, false, ADVFS5_HDR_LOG,
	    { { F(vd_index), 2 } } },
	{ "metadata in the reserved part", 0, false, ADVFS5_HDR_META,
	    { { F(meta_blk), 63 } } },
	{ "metadata behind the end", 0, false, ADVFS5_HDR_META,
	    { { F(meta_blk), 1ULL << 28 } } },
	{ "metadata in the log", 0, false, ADVFS5_HDR_META,
	    { { F(meta_blk), 1024 } } },
	{ "no member number", 0, false, ADVFS5_HDR_VOLUME,
	    { { F(member), 0 } } },
	{ "no copy of the metadata", 0, false, ADVFS5_HDR_META,
	    { { F(meta_copy), 0 } } },
	{ "copy of the metadata in the same place", 0, false, ADVFS5_HDR_META,
	    { { F(meta_copy), 64 } } },
	{ "copy of the metadata behind the end", 0, false, ADVFS5_HDR_META,
	    { { F(meta_copy), 1ULL << 28 } } },
	{ "copy of the metadata in the log", 0, false, ADVFS5_HDR_META,
	    { { F(meta_copy), 132095 } } },
	{ "far copy over the copy of the metadata", 0, false, ADVFS5_HDR_FAR,
	    { { F(far_pos), HDR5_COPY * 4096 } } },
	{ "far copy in the reserved part", 0, false, ADVFS5_HDR_FAR,
	    { { F(far_pos), 196608 } } },
	{ "far copy not on a unit", 0, false, ADVFS5_HDR_FAR,
	    { { F(far_pos), HDR5_FAR - 4096 } } },
	{ "far copy behind the end", 0, false, ADVFS5_HDR_FAR,
	    { { F(far_pos), 1ULL << 40 } } },
	{ "far copy over the end", 0, false, ADVFS5_HDR_FAR,
	    { { F(blk_cnt), (1ULL << 28) - 1 } } },
	{ "far copy in the log", 0, false, ADVFS5_HDR_FAR,
	    { { F(far_pos), 4194304 } } },
	{ "far copy over the metadata", 0, false, ADVFS5_HDR_FAR,
	    { { F(far_pos), 262144 } } },
	{ "hash 0", 0, false, ADVFS5_HDR_HASH, { { F(hash_type), 0 } } },
	{ "hash 2", 0, false, ADVFS5_HDR_HASH, { { F(hash_type), 2 } } },
};

/* The header of a case, and what the check says about it */
static inline enum advfs5_hdr_state
hdr5_run(const struct hdr5_vector *v, advfs5_hdr_t *h)
{
	const struct hdr5_change *c = v->change;
	unsigned int i;

	hdr5_base(h);
	advfs5_hdr_seal(h);
	for (; c < v->change + 6 && c->size; c++)
		for (i = 0; i < c->size; i++)
			((uint8_t *)h)[c->off + i] =
			    (uint8_t)(c->value >> (8 * i));
	if (!v->unsealed)
		advfs5_hdr_seal(h);
	return advfs5_hdr_check(h, v->at ? v->at : ADVFS5_HDR_POS);
}

/* How the volume may be used with these marks */
struct hdr5_access_vector {
	uint64_t		incompat, ro_compat, log_incompat;
	enum advfs5_access	clean, replay;
};

static const struct hdr5_access_vector hdr5_access_vectors[] = {
	{ 0, 0, 0, ADVFS5_READ_WRITE, ADVFS5_READ_WRITE },
	{ 1ULL << 63, 0, 0, ADVFS5_REFUSE, ADVFS5_REFUSE },
	{ 0, ADVFS5_RO_COMPAT_INDEX, 0, ADVFS5_READ_WRITE, ADVFS5_READ_WRITE },
	{ 0, 2, 0, ADVFS5_READ_ONLY, ADVFS5_READ_ONLY },
	{ 0, 1ULL << 63, 0, ADVFS5_READ_ONLY, ADVFS5_READ_ONLY },
	{ 0, 0, 1ULL << 63, ADVFS5_READ_WRITE, ADVFS5_REFUSE },
	{ 0, 1ULL << 63, 1ULL << 63, ADVFS5_READ_ONLY, ADVFS5_REFUSE },
	{ 1ULL << 63, 1ULL << 63, 0, ADVFS5_REFUSE, ADVFS5_REFUSE },
};

/* A copy that has the generation 7 + newer and this change */
struct hdr5_order_vector {
	int			newer;
	enum advfs5_hdr_order	want;
	struct hdr5_change	change;
};

static const struct hdr5_order_vector hdr5_order_vectors[] = {
	{ 0, ADVFS5_HDR_SAME, { 0, 0, 0 } },
	{ 0, ADVFS5_HDR_SAME, { F(pos), ADVFS5_HDR_NEAR_POS } },
	{ 1, ADVFS5_HDR_NEWER, { 0, 0, 0 } },
	{ 1, ADVFS5_HDR_NEWER, { F(far_pos), 0 } },
	{ -1, ADVFS5_HDR_OLDER, { F(blk_cnt), 1ULL << 27 } },
	{ 2, ADVFS5_HDR_CONFLICT, { 0, 0, 0 } },
	{ -2, ADVFS5_HDR_CONFLICT, { 0, 0, 0 } },
	{ 0, ADVFS5_HDR_CONFLICT, { F(blk_cnt), 1ULL << 27 } },
	{ 0, ADVFS5_HDR_CONFLICT, { F(incompat), 1 } },
	{ 0, ADVFS5_HDR_CONFLICT, { offsetof(advfs5_hdr_t, spare3) + 323, 1, 1 } },
	{ 1, ADVFS5_HDR_CONFLICT, { F(vd_index), 2 } },
	{ 1, ADVFS5_HDR_CONFLICT, { F(member), 2 } },
	{ 1, ADVFS5_HDR_OTHER, { F(meta_uuid[3]), 1 } },
};

static inline enum advfs5_hdr_order
hdr5_order(const struct hdr5_order_vector *v, advfs5_hdr_t *h,
    advfs5_hdr_t *copy)
{
	unsigned int i;

	hdr5_base(h);
	hdr5_base(copy);
	copy->generation = ADVFS_W64((uint64_t)(7 + v->newer));
	for (i = 0; i < v->change.size; i++)
		((uint8_t *)copy)[v->change.off + i] =
		    (uint8_t)(v->change.value >> (8 * i));
	advfs5_hdr_seal(h);
	advfs5_hdr_seal(copy);
	return advfs5_hdr_compare(h, copy);
}

/* Turn on features, by a header that has some. The others stay on. */
struct hdr5_feature_vector {
	uint64_t	has[3], add[3], want[3];
	bool		changed;
};

static const struct hdr5_feature_vector hdr5_feature_vectors[] = {
	{ { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, false },
	{ { 0, 0, 0 }, { 1, 0, 0 }, { 1, 0, 0 }, true },
	{ { 0, 0, 0 }, { 0, 1, 0 }, { 0, 1, 0 }, true },
	{ { 0, 0, 0 }, { 0, 0, 1 }, { 0, 0, 1 }, true },
	{ { 4, 5, 6 }, { 4, 1, 2 }, { 4, 5, 6 }, false },
	{ { 4, 5, 6 }, { 1ULL << 63, 0, 0 }, { 1ULL << 63 | 4, 5, 6 }, true },
	{ { 4, 5, 6 }, { 1, 2, 1 }, { 5, 7, 7 }, true },
};

/* NULL if it is right */
static inline const char *
hdr5_feature(const struct hdr5_feature_vector *v, advfs5_hdr_t *h,
    advfs5_hdr_t *old)
{
	hdr5_base(h);
	h->incompat = ADVFS_W64(v->has[0]);
	h->ro_compat = ADVFS_W64(v->has[1]);
	h->log_incompat = ADVFS_W64(v->has[2]);
	advfs5_hdr_seal(h);
	*old = *h;
	if (advfs5_hdr_add_features(h, v->add[0], v->add[1], v->add[2]) !=
	    v->changed)
		return "what it returns";
	if (ADVFS_R64(h->incompat) != v->want[0] ||
	    ADVFS_R64(h->ro_compat) != v->want[1] ||
	    ADVFS_R64(h->log_incompat) != v->want[2])
		return "the marks";
	if (advfs5_hdr_check(h, ADVFS5_HDR_POS) != ADVFS5_HDR_OK)
		return "the checksum";
	if (advfs5_hdr_compare(old, h) != (v->changed ? ADVFS5_HDR_NEWER :
	    ADVFS5_HDR_SAME))
		return "the generation";
	/* Nothing else is different */
	old->incompat = h->incompat;
	old->ro_compat = h->ro_compat;
	old->log_incompat = h->log_incompat;
	old->generation = h->generation;
	old->crc32c = h->crc32c;
	return memcmp(old, h, sizeof(*h)) ? "something else" : NULL;
}

#undef F

#endif /* _HDR5_VECTORS_H */
