/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_metadump.h -- copy the metadata of a filesystem of version 5 without
 * the contents of files
 */

#ifndef _ADVFS5_METADUMP_H_
#define _ADVFS5_METADUMP_H_

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "advfs5_vol.h"

/*
 * Make a sparse image of each of the nvol volumes, out[i] for vol[i], with the
 * same block numbers.  It has the headers, all blocks of metadata that the
 * check finds, and zeros elsewhere.  The images must not exist yet.
 *
 * Without scramble all of that is as it is on the volume, with the log.  So the
 * contents of tiny files, values of attributes and targets of links are there,
 * and the check says the same about the images as about the volumes.  But blocks
 * and pages of the log whose checksum is wrong are left out, as they can have
 * the contents of files or what was on the drive before.
 *
 * With scramble the log is replayed first, and is empty then.  Names get other
 * characters, the same for the same name.  Contents of tiny files, targets of
 * links and values of attributes keep their length only.  What does not look
 * like metadata is left out.
 *
 * Problems are reported to log.  ADVFS_E_CORRUPT: something was left out, or
 * errors on the volume can hide a part of it.  After any other error there are
 * no images.
 */
int advfs5_metadump(const advfs5_dev_t *vol, uint32_t nvol, char *const out[],
    bool scramble, FILE *log);

#endif /* _ADVFS5_METADUMP_H_ */
