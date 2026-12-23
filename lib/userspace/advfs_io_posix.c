/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_io_posix.c -- POSIX file-descriptor I/O backend.
 *
 * Userspace only.  Uses pread(2)/pwrite(2)/fsync(2).
 */

#include <stddef.h>
#include <unistd.h>	/* pread, pwrite, fsync, ssize_t, off_t */

#include "advfs/advfs_io.h"
#include "advfs/advfs_errno.h"
#include "advfs_io_posix.h"

static int
posix_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	int     fd = *(const int *)ctx;
	ssize_t n  = pread(fd, buf, len, (off_t)off);

	if (n < 0 || (size_t)n != len)
		return ADVFS_E_IO;
	return ADVFS_E_OK;
}

static int
posix_write(void *ctx, uint64_t off, const void *buf, size_t len)
{
	int     fd = *(const int *)ctx;
	ssize_t n  = pwrite(fd, buf, len, (off_t)off);

	if (n < 0 || (size_t)n != len)
		return ADVFS_E_IO;
	return ADVFS_E_OK;
}

static int
posix_flush(void *ctx)
{
	int fd = *(const int *)ctx;

	return (fsync(fd) == 0) ? ADVFS_E_OK : ADVFS_E_IO;
}

void
advfs_io_posix_init(advfs_io_ops_t *io, int *fdp)
{
	io->read  = posix_read;
	io->write = posix_write;
	io->flush = posix_flush;
	io->ctx   = fdp;
}
