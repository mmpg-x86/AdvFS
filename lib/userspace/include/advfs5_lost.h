/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_lost.h -- names for files of version 5 that have lost theirs, and new
 * indexes for folders
 */

#ifndef _ADVFS5_LOST_H_
#define _ADVFS5_LOST_H_

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "advfs5_fix.h"
#include "advfs5_vol.h"

/*
 * Put the n files at l into the folder "lost+found" of their filesets, under the
 * name "#<number>".  Makes that folder if there is none.  The check may have
 * found nothing else, because the free space and all else has to be right, and
 * the log has to be clean.  A power cut leaves the last file without a name, or
 * with one.  Prints a line for each file.
 *
 * *done gets how many have a name now.  The sums of the free space above level
 * 0, and what the quotas count for user 0, are left for the next check.  Returns
 * ADVFS_E_SIZE_OVERFLOW if there is no space, or ADVFS_E_IO, ADVFS_E_NOMEM or
 * ADVFS_E_CORRUPT.
 */
int advfs5_lost_names(const advfs5_dev_t *vol, uint32_t nvol, uint64_t newest,
    const struct advfs5_fix_lost *l, size_t n, FILE *out, size_t *done);

/*
 * Make the indexes of the n folders at x, which are empty and marked as not
 * kept up.  The same must be true as for the names.  Each has the mark until all
 * names are in it, so the next check starts again with the one where a power cut
 * was.  *done of them are complete.  After ADVFS_E_SIZE_OVERFLOW the next one has
 * a part of the names and the mark, and those behind it are still empty, which
 * the module can live with.
 */
int advfs5_make_indexes(const advfs5_dev_t *vol, uint32_t nvol, uint64_t newest,
    const struct advfs5_folder_at *x, size_t n, size_t *done);

#endif /* _ADVFS5_LOST_H_ */
