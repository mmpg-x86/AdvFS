/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_overwrite.h -- keep data from being lost by mistake
 */

#ifndef _ADVFS_OVERWRITE_H_
#define _ADVFS_OVERWRITE_H_

#include <stdbool.h>

/*
 * Whether the open device or image at path can be overwritten.  It can if there
 * are only zeros where other things have something.  Else this asks if there is
 * somebody to ask, and says on stderr what is there if not.  A script needs -F
 * of prog to replace anything, also what is not known, or a volume of AdvFS.
 */
bool advfs_may_overwrite(const char *prog, int fd, const char *path);

#endif /* _ADVFS_OVERWRITE_H_ */
