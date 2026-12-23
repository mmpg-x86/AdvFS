/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_io_posix.h -- POSIX file-descriptor I/O backend for advfs_io_ops_t.
 *
 * Userspace only.  The kernel uses a separate backend backed by the
 * buffer cache (bread/bwrite).
 *
 * Usage:
 *   int fd = open(...);
 *   advfs_io_ops_t io;
 *   advfs_io_posix_init(&io, &fd);
 *   advfs_bmt_read_page(&io, blk, &pg);
 */

#ifndef _ADVFS_IO_POSIX_H_
#define _ADVFS_IO_POSIX_H_

#include "advfs/advfs_io.h"

/*
 * advfs_io_posix_init -- initialise *io to read/write via the POSIX
 * file descriptor *fdp points to.
 *
 * fdp must remain valid for the lifetime of *io.
 * All three function pointers (read, write, flush) are filled in.
 * Pass a read-only file descriptor if writes should fail at the OS level.
 */
void advfs_io_posix_init(advfs_io_ops_t *io, int *fdp);

#endif /* _ADVFS_IO_POSIX_H_ */
