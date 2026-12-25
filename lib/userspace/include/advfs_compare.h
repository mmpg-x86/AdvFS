/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_compare.h -- compare a copy of the files with the domain.
 */

#ifndef _ADVFS_COMPARE_H_
#define _ADVFS_COMPARE_H_

#include <stdio.h>

#include "advfs_salvage.h"

/*
 * Compare the files of a domain with what advfs_salvage() has made of them in
 * dir: names, types, contents, targets of symlinks, links, modes, times, and
 * the extended attributes and ACLs.  With ADVFS_COPY_ALL in flags also owners,
 * set-id bits, devices, the other extended attributes, and dir itself.
 *
 * Both sides are read again, so this also finds what went wrong without an
 * error.  Each difference is reported to log, and so is each file that cannot
 * be compared, as it is damaged on the volume or has no name there.  Holes that
 * the copy does not have are only counted.  Without the right to read all of
 * dir everything else is a difference.
 *
 * ADVFS_E_OK: the copy is complete.  ADVFS_E_CORRUPT: it is not, or that is not
 * known.  Else there was no comparison.  For the domain the same is true as for
 * advfs_salvage(); one of Tru64 gives ADVFS_E_LEGACY_IMAGE.
 */
int advfs_compare(advfs_dom_t *dom, const char *dir, uint32_t flags,
    FILE *log);

#endif /* _ADVFS_COMPARE_H_ */
