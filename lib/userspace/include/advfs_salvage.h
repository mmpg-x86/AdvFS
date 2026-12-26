/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_salvage.h -- copy files out of an AdvFS domain, damaged or not.
 */

#ifndef _ADVFS_SALVAGE_H_
#define _ADVFS_SALVAGE_H_

#include <sys/types.h>

#include <stdio.h>

#include "advfs_dom.h"

/*
 * Copy the data of a file to fd, in place of what is there.  *lost gets the
 * pages that could not be read; they are left as holes.  ADVFS_E_CORRUPT: the
 * size in the attributes is not possible, the file ends behind its last block.
 * fd must not have O_APPEND.
 */
int advfs_file_copy(advfs_dom_t *dom, const advfs_file_t *f, int fd,
    uint32_t *lost);

/*
 * Copy everything that can be read to a new directory, or an empty one of the
 * caller.  Files without a name, or with one in a directory that is lost, go
 * to lost+found there.
 *
 * Files and directories get the mode, times, ACLs and extended attributes that
 * they have on the volume, and for root also the owner; a directory of the
 * caller keeps its own.  Set-id bits and file capabilities are left out, as
 * the volume does not have to be from a system that is trusted here.
 *
 * The journal is replayed in memory for this, and all changes in memory are
 * dropped at the end; so there must be none before, and no savepoint.  The
 * umask, a limit and a signal of the process change meanwhile: it must not
 * have other threads that depend on them.  ADVFS_E_CORRUPT:
 * something is missing or not complete, and has been reported to log.
 */
int advfs_salvage(advfs_dom_t *dom, const char *dir, FILE *log);

/*
 * Open the directory that files are copied to: a new one, or an empty one of
 * the caller.  Only the caller can enter it until its mode is set again;
 * *mode gets the old one, and *made says that it was not there.  -1: this has
 * been reported to stderr.
 */
int advfs_target_open(const char *dir, mode_t *mode, bool *made);

#endif /* _ADVFS_SALVAGE_H_ */
