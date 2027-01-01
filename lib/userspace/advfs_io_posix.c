/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_io_posix.c -- POSIX file-descriptor I/O backend.
 *
 * Userspace only.  Uses pread(2)/pwrite(2)/fsync(2).
 */

#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>	/* pread, pwrite, fsync, ssize_t, off_t */

#include "advfs/advfs_io.h"
#include "advfs/advfs_errno.h"
#include "advfs/ods.h"
#include "advfs_io_posix.h"

static int
posix_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	int      fd = *(const int *)ctx;
	uint8_t *p = buf;
	ssize_t  n;

	while (len > 0) {
		n = pread(fd, p, len, (off_t)off);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return ADVFS_E_IO;
		p += n;
		off += (uint64_t)n;
		len -= (size_t)n;
	}
	return ADVFS_E_OK;
}

static int
posix_write(void *ctx, uint64_t off, const void *buf, size_t len)
{
	int            fd = *(const int *)ctx;
	const uint8_t *p = buf;
	ssize_t        n;

	while (len > 0) {
		n = pwrite(fd, p, len, (off_t)off);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return ADVFS_E_IO;
		p += n;
		off += (uint64_t)n;
		len -= (size_t)n;
	}
	return ADVFS_E_OK;
}

/*
 * After a failed fsync(2) the system can keep the new pages in memory as if they
 * were on the disk.  The next program would read them, find nothing to do, and
 * its fsync(2) would succeed.  So forget them: then it finds what the disk has.
 */
static int
posix_flush(void *ctx)
{
	int fd = *(const int *)ctx;

	if (fsync(fd) == 0)
		return ADVFS_E_OK;
	(void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	return ADVFS_E_IO;
}

void
advfs_io_posix_init(advfs_io_ops_t *io, int *fdp)
{
	io->read  = posix_read;
	io->write = posix_write;
	io->flush = posix_flush;
	io->ctx   = fdp;
}

bool
advfs_io_posix_std(void)
{
	int fd;

	do {
		fd = open("/dev/null", O_RDWR);
	} while (fd >= 0 && fd <= STDERR_FILENO);
	if (fd < 0)
		return false;
	close(fd);
	return true;
}

/* 1: the page is there, 0: it is behind the end, -1: read error */
static int
has_page(int fd, uint64_t page)
{
	uint8_t buf[ADVFS_PGSZ];
	size_t done = 0;
	ssize_t n;

	/* A read can also be short in front of a sector with an error */
	while (done < sizeof(buf)) {
		n = pread(fd, buf, sizeof(buf) - done,
		    (off_t)(page * ADVFS_PGSZ + done));
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && errno != EINVAL && errno != ENXIO)
			return -1;
		if (n <= 0)
			return 0;
		done += (size_t)n;
	}
	return 1;
}

uint64_t
advfs_io_posix_probe(int fd)
{
	uint64_t lo = 0, hi = 1, mid;
	int there = has_page(fd, 0);

	if (there != 1)
		return 0;
	/* Page lo is there, and page hi is not.  No volume is larger. */
	while (hi <= UINT32_MAX && (there = has_page(fd, hi)) == 1) {
		lo = hi;
		hi *= 2U;
	}
	while (there >= 0 && hi - lo > 1U) {
		mid = lo + (hi - lo) / 2U;
		there = has_page(fd, mid);
		if (there == 1)
			lo = mid;
		else
			hi = mid;
	}
	/* A page that cannot be read does not say where the end is */
	if (there < 0)
		return 0;
	return hi * ADVFS_PGSZ;
}

uint64_t
advfs_io_posix_size(int fd)
{
	off_t sz = lseek(fd, 0, SEEK_END);
	struct stat st;

	if (sz > 0)
		return (uint64_t)sz;
	/* Not every system tells the size of a device this way */
	if (fstat(fd, &st) == 0 && S_ISBLK(st.st_mode))
		return advfs_io_posix_probe(fd);
	return 0;
}
