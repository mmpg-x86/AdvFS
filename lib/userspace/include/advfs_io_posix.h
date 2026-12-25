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

#include <stdbool.h>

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

/*
 * Give /dev/null to those of the descriptors 0 to 2 that are closed.  Else a
 * volume could get one of them, and every message would be written into it.
 * A program that writes to a volume calls this first.
 */
bool advfs_io_posix_std(void);

/* The size of an open device or image in bytes, 0 if it is not known */
uint64_t advfs_io_posix_size(int fd);

/* The same in whole pages by trying to read them, for devices without size */
uint64_t advfs_io_posix_probe(int fd);

/*
 * Tell a block device that nobody needs these bytes any more.  They can read as
 * anything afterwards.  0, or an errno; ENOTSUP if it cannot be done here.
 */
int advfs_io_posix_discard(int fd, uint64_t off, uint64_t len);

#endif /* _ADVFS_IO_POSIX_H_ */
