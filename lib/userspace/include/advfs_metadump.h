/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_metadump.h -- copy the metadata of a domain without the files' data.
 */

#ifndef _ADVFS_METADUMP_H_
#define _ADVFS_METADUMP_H_

#include <stdio.h>

#include "advfs_dom.h"

/*
 * Make a sparse image of each volume, out[i] for dom->vol[i], with the same
 * block numbers.  It has the superblock, the reserved bitfiles, directories
 * and the targets of symbolic links; all else is zeros.  The images must not
 * exist yet.
 *
 * Without scramble names and extended attributes are as they are on the
 * volume.  With it names get other characters, the same for the same name,
 * and values of attributes are zeros.  The journal has names, too, so it is
 * replayed first and then empty.
 *
 * With both, what does not look like metadata, or is also part of a file, is
 * left out; so a damaged volume loses more of what is wrong with it.  Only
 * pages of the storage bitmap have nothing to recognise them by: if the map of
 * the bitmap itself is damaged, data of a lost file can be taken for it.
 *
 * All changes in memory are dropped at the end, there must be no savepoint.
 * Problems are reported to log.  ADVFS_E_CORRUPT: something was left out,
 * or a volume is missing.  After any other error there are no images.
 */
int advfs_metadump(advfs_dom_t *dom, char *const out[], bool scramble,
    FILE *log);

/*
 * The same for a domain that was opened with ADVFS_DOM_TRU64 and is one.  Tru64
 * counts blocks of 512 bytes.
 *
 * Its log is not replayed, and that in the images is empty.  Only with log_too
 * it is copied, and then the images can have contents of files: Tru64 logs
 * those that are written with atomic writes.  With scramble the indexes of
 * directories, which have hashes of the names, are left out.  Of the frags
 * there are only the headers of their groups.
 */
int advfs_metadump_t64(advfs_dom_t *dom, char *const out[], bool scramble,
    bool log_too, FILE *log);

#endif /* _ADVFS_METADUMP_H_ */
