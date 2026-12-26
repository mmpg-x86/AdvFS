/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade_end.h -- finish an upgrade that was interrupted
 */

#ifndef _ADVFS_UPGRADE_END_H_
#define _ADVFS_UPGRADE_END_H_

#include <stdbool.h>

#include "advfs5_vol.h"

/*
 * Whether the volume, with a good header of version 5, still has the identifier
 * of version 4 behind that.  An upgrade clears it last, and the module does not
 * write to such a volume.  False too if it cannot be read.
 */
bool advfs_upgrade_left(const advfs5_dev_t *v);

/*
 * Finish it on volume v[at] of the n of a filesystem: clear the old metadata if
 * its place is free and the check finds no error, make the copies of the header good ones, and clear the
 * identifier.  Neither the header itself nor the log is written.  v[at] has its
 * headers read again then.
 *
 * ADVFS_E_CORRUPT: it cannot be done now, as the header has a copy that
 * contradicts it, or has marks that are not known here.
 */
int advfs_upgrade_end(advfs5_dev_t *v, uint32_t n, uint32_t at);

#endif /* _ADVFS_UPGRADE_END_H_ */
