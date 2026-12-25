/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_vfsquota.h -- read the limits in a quota file of Linux.
 *
 * Version 4 has the quotas of users and groups in ordinary files, which
 * quotacheck(8) makes in the root directory: aquota.user and aquota.group.  The
 * formats are vfsv0 and vfsv1.
 */

#ifndef _ADVFS_VFSQUOTA_H_
#define _ADVFS_VFSQUOTA_H_

#include "advfs_dom.h"

enum advfs_vq_type { ADVFS_VQ_USER, ADVFS_VQ_GROUP };

/* An id with limits.  0 is no limit, and no time. */
typedef struct advfs_vq_entry {
	uint32_t	id;
	uint64_t	kib_hard, kib_soft;	/* units of 1024 bytes */
	uint64_t	files_hard, files_soft;
	uint64_t	kib_until, files_until;	/* when a soft limit becomes a
						 * hard one, seconds */
} advfs_vq_entry_t;

typedef struct advfs_vq {
	uint32_t	version;		/* 0 or 1 */
	uint32_t	kib_grace, files_grace;	/* seconds */
	advfs_vq_entry_t *e;			/* ordered by id */
	uint32_t	n, alloc;
	uint32_t	nids;			/* also those without limits */
	const char	*why;			/* what is wrong, or NULL */
} advfs_vq_t;

/*
 * Read the limits in f.  Damage is no error here: see q->why, and do not use
 * the rest then.  Fails if the file cannot be read, or for lack of memory.
 */
int  advfs_vq_load(advfs_dom_t *dom, const advfs_file_t *f,
    enum advfs_vq_type type, advfs_vq_t *q);
void advfs_vq_free(advfs_vq_t *q);

#endif /* _ADVFS_VFSQUOTA_H_ */
