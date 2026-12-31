/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_salvage.h -- copy files out of a filesystem of version 5
 */

#ifndef _ADVFS5_SALVAGE_H_
#define _ADVFS5_SALVAGE_H_

#include <stdint.h>
#include <stdio.h>

#include "advfs5_vol.h"

/*
 * What advfs_salvage() does, for the n volumes at vol, which were opened and
 * are only read.  Where the directories of files and filesets are damaged, the
 * files are found by their cells.  A single fileset goes to dir itself, more of
 * them each to a directory there.  flags are those of advfs_salvage().
 */
int advfs5_salvage(const advfs5_dev_t *vol, uint32_t n, const char *dir,
    uint32_t flags, FILE *log);

#endif /* _ADVFS5_SALVAGE_H_ */
