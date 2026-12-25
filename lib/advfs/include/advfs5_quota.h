/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_quota.h -- use and limits of users and groups of version 5
 */

#ifndef _ADVFS5_QUOTA_H
#define _ADVFS5_QUOTA_H

#include "advfs/ods5.h"
#include "advfs/ods5_file.h"

/* Seconds for which there can be more than a soft limit, if nothing else was
 * set */
#define ADVFS5_QUOTA_GRACE	(7U * 24U * 60U * 60U)

enum advfs5_quota_state {
	ADVFS5_QUOTA_OK,
	ADVFS5_QUOTA_OVER,	/* more, and that is over a limit */
	ADVFS5_QUOTA_WRONG,	/* less than nothing. It is 0 now. */
};

/* Grace times in seconds, never 0 */
struct advfs5_quota_grace {
	uint64_t	blks, files;
};

/* From the entry of id 0 */
struct advfs5_quota_grace advfs5_quota_get_grace(const advfs5_quota_t *zero);

/*
 * An id uses more or fewer blocks and files, at a time in seconds. The entry is
 * changed in any case, and the caller throws the change away if the limit
 * matters. Id 0 has no limits.
 */
enum advfs5_quota_state advfs5_quota_charge(advfs5_quota_t *q, uint32_t id,
    int64_t blks, int64_t files, uint64_t now,
    const struct advfs5_quota_grace *grace);

/* The grace times of an entry after a change of its limits: they start if there
 * is more than the soft limit. Not for id 0. */
void advfs5_quota_new_limits(advfs5_quota_t *q, uint64_t now,
    const struct advfs5_quota_grace *grace);

/* Nothing is used. Limits stay. */
void advfs5_quota_clear(advfs5_quota_t *q, uint32_t id);

#endif /* _ADVFS5_QUOTA_H */
