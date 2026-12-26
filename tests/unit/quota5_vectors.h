/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * quota5_vectors.h -- changes of the use of a user or group of version 5
 *
 * For test_quota5 and for the KUnit tests of the module.
 */

#ifndef _QUOTA5_VECTORS_H
#define _QUOTA5_VECTORS_H

#include "advfs/advfs_compat.h"
#include "advfs/ods_endian.h"
#include "advfs5_quota.h"

/* The grace times are 100 s for blocks and 50 s for files */
struct quota5_vector {
	const char	*what;
	uint32_t	id;
	uint64_t	before[8];	/* as in the entry */
	int64_t		blks, files;	/* more */
	uint64_t	now;
	enum advfs5_quota_state state;
	uint64_t	use[2], until[2];	/* blocks, files */
};

/* blks, hard, soft, files, hard, soft, blks_until, files_until */
static const struct quota5_vector quota5_vectors[] = {
	{ "no limits", 7, { 5, 0, 0, 1, 0, 0, 0, 0 }, 1000000, 1, 1000,
	    ADVFS5_QUOTA_OK, { 1000005, 2 }, { 0, 0 } },
	{ "up to the limit of blocks", 7, { 5, 10, 0, 1, 0, 0, 0, 0 }, 5, 0,
	    1000, ADVFS5_QUOTA_OK, { 10, 1 }, { 0, 0 } },
	{ "over the limit of blocks", 7, { 5, 10, 0, 1, 0, 0, 0, 0 }, 6, 0,
	    1000, ADVFS5_QUOTA_OVER, { 11, 1 }, { 0, 0 } },
	{ "over the limit of files", 7, { 5, 0, 0, 3, 3, 0, 0, 0 }, 1, 1,
	    1000, ADVFS5_QUOTA_OVER, { 6, 4 }, { 0, 0 } },
	{ "only files while there are too many blocks", 7,
	    { 50, 10, 0, 3, 0, 0, 0, 0 }, 0, 1, 1000,
	    ADVFS5_QUOTA_OK, { 50, 4 }, { 0, 0 } },
	{ "less, but still too much", 7, { 50, 10, 0, 3, 1, 0, 0, 0 }, -5, -1,
	    1000, ADVFS5_QUOTA_OK, { 45, 2 }, { 0, 0 } },
	{ "over the soft limits", 7, { 5, 10, 5, 3, 9, 3, 0, 0 }, 1, 1, 1000,
	    ADVFS5_QUOTA_OK, { 6, 4 }, { 1100, 1050 } },
	{ "up to the soft limits", 7, { 4, 10, 5, 2, 9, 3, 0, 0 }, 1, 1, 1000,
	    ADVFS5_QUOTA_OK, { 5, 3 }, { 0, 0 } },
	{ "the last second", 7, { 6, 10, 5, 4, 9, 3, 1100, 1100 }, 1, 1, 1099,
	    ADVFS5_QUOTA_OK, { 7, 5 }, { 1100, 1100 } },
	{ "time is up for blocks", 7, { 6, 10, 5, 4, 9, 3, 1100, 1200 }, 1, 0,
	    1100, ADVFS5_QUOTA_OVER, { 7, 4 }, { 1100, 1200 } },
	{ "time is up for files", 7, { 6, 10, 5, 4, 9, 3, 1200, 1100 }, 0, 1,
	    1100, ADVFS5_QUOTA_OVER, { 6, 5 }, { 1200, 1100 } },
	{ "less after the time", 7, { 9, 10, 5, 9, 9, 3, 1100, 1100 }, -1, -1,
	    2000, ADVFS5_QUOTA_OK, { 8, 8 }, { 1100, 1100 } },
	{ "below the soft limits", 7, { 6, 10, 5, 4, 9, 3, 1100, 1100 }, -1, -1,
	    2000, ADVFS5_QUOTA_OK, { 5, 3 }, { 0, 0 } },
	{ "too few blocks", 7, { 6, 0, 0, 4, 0, 0, 0, 0 }, -7, -1, 1000,
	    ADVFS5_QUOTA_WRONG, { 0, 3 }, { 0, 0 } },
	{ "too few files", 7, { 6, 0, 0, 0, 0, 0, 0, 0 }, 1, -1, 1000,
	    ADVFS5_QUOTA_WRONG, { 7, 0 }, { 0, 0 } },
	{ "more blocks than there can be", 7,
	    { ~(uint64_t)0 - 1, 0, 0, 4, 0, 0, 0, 0 }, 2, 1, 1000,
	    ADVFS5_QUOTA_WRONG, { ~(uint64_t)0, 5 }, { 0, 0 } },
	{ "too many blocks with a limit", 7,
	    { ~(uint64_t)0 - 1, 9, 0, 4, 0, 0, 0, 0 }, 2, 1, 1000,
	    ADVFS5_QUOTA_WRONG, { ~(uint64_t)0, 5 }, { 0, 0 } },
	{ "root has grace times and no limits", 0,
	    { 6, 1, 1, 4, 1, 1, 100, 50 }, 10, 1, 1000,
	    ADVFS5_QUOTA_OK, { 16, 5 }, { 100, 50 } },
	{ "root uses less", 0, { 6, 0, 0, 4, 0, 0, 100, 50 }, -6, -4, 1000,
	    ADVFS5_QUOTA_OK, { 0, 0 }, { 100, 50 } },
};

#define QUOTA5_VECTORS	(sizeof(quota5_vectors) / sizeof(quota5_vectors[0]))

/* 0, or the line of the check that has failed */
static uint32_t
quota5_run(const struct quota5_vector *v)
{
	const struct advfs5_quota_grace grace = { 100, 50 };
	struct advfs5_quota_grace g;
	advfs5_quota_t q;

	q.blks = ADVFS_W64(v->before[0]);
	q.blks_hard = ADVFS_W64(v->before[1]);
	q.blks_soft = ADVFS_W64(v->before[2]);
	q.files = ADVFS_W64(v->before[3]);
	q.files_hard = ADVFS_W64(v->before[4]);
	q.files_soft = ADVFS_W64(v->before[5]);
	q.blks_until = ADVFS_W64(v->before[6]);
	q.files_until = ADVFS_W64(v->before[7]);
	if (advfs5_quota_charge(&q, v->id, v->blks, v->files, v->now,
	    &grace) != v->state)
		return __LINE__;
	if (ADVFS_R64(q.blks) != v->use[0] || ADVFS_R64(q.files) != v->use[1])
		return __LINE__;
	if (ADVFS_R64(q.blks_until) != v->until[0] ||
	    ADVFS_R64(q.files_until) != v->until[1])
		return __LINE__;
	if (ADVFS_R64(q.blks_hard) != v->before[1] ||
	    ADVFS_R64(q.blks_soft) != v->before[2] ||
	    ADVFS_R64(q.files_hard) != v->before[4] ||
	    ADVFS_R64(q.files_soft) != v->before[5])
		return __LINE__;

	/* The same limits again change nothing */
	if (v->id != 0) {
		advfs5_quota_new_limits(&q, v->now, &grace);
		if (ADVFS_R64(q.blks_until) != v->until[0] ||
		    ADVFS_R64(q.files_until) != v->until[1])
			return __LINE__;
	}

	advfs5_quota_clear(&q, v->id);
	if (q.blks != 0 || q.files != 0 ||
	    ADVFS_R64(q.blks_hard) != v->before[1])
		return __LINE__;
	g = advfs5_quota_get_grace(&q);
	if (v->id == 0 ? g.blks != 100 || g.files != 50 :
	    g.blks != ADVFS5_QUOTA_GRACE || g.files != ADVFS5_QUOTA_GRACE)
		return __LINE__;
	return 0;
}

#endif /* _QUOTA5_VECTORS_H */
