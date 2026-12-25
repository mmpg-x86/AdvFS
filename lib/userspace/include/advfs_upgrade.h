/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade.h -- change a volume of version 4 into one of version 5.
 *
 * So far this only tells whether a volume can be changed.
 */

#ifndef _ADVFS_UPGRADE_H_
#define _ADVFS_UPGRADE_H_

#include <stdio.h>

#include "advfs_dom.h"

/*
 * Find everything that version 5 cannot hold, or that forbids the upgrade for
 * another reason, and say so in out.  Nothing is written.  The domain must have
 * no changes in memory.
 *
 * ADVFS_E_OK: none.  ADVFS_E_CORRUPT: it cannot be upgraded as it is.
 * ADVFS_E_IO and ADVFS_E_NOMEM: this is not known.
 */
int advfs_upgrade_check(advfs_dom_t *dom, bool verbose, FILE *out);

#endif /* _ADVFS_UPGRADE_H_ */
