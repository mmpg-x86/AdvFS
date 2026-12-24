/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * eio_preload -- a disk with places that cannot be read, for LD_PRELOAD.
 *
 * EIO_FROM and EIO_TO are the first byte of the bad place in each regular
 * file, and the first good one behind it.  A read in front of it is short.
 */
#define _GNU_SOURCE
#include <sys/stat.h>
#include <sys/syscall.h>

#include <errno.h>
#include <stdlib.h>
#include <unistd.h>

ssize_t
read(int fd, void *buf, size_t len)
{
	const char *from = getenv("EIO_FROM"), *to = getenv("EIO_TO");
	struct stat st;
	off_t at;

	if (from != NULL && to != NULL && fstat(fd, &st) == 0 &&
	    S_ISREG(st.st_mode)) {
		at = lseek(fd, 0, SEEK_CUR);
		if (at >= atoll(from) && at < atoll(to)) {
			errno = EIO;
			return -1;
		}
		if (at < atoll(from) && at + (off_t)len > atoll(from))
			len = (size_t)(atoll(from) - at);
	}
	return syscall(SYS_read, fd, buf, len);
}
