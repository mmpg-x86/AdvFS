/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * trace_writes.c -- note what a tool writes to a volume, for test-repair.py.
 *
 * Linked with --wrap.  In the file TRACE_WRITES each write is its place and its
 * length, in 8 bytes each, and the data.  A flush is a length of 0, at 1 if it
 * has failed, and at 2 when the pages in memory are forgotten.  The read, write
 * or flush with the number in FAIL_READ, FAIL_WRITE or FAIL_FLUSH fails, which it
 * says on stderr.  Only a part of the failed write is done.
 */
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>

ssize_t __real_pread64(int fd, void *buf, size_t len, off_t off);
ssize_t __wrap_pread64(int fd, void *buf, size_t len, off_t off);
ssize_t __real_pwrite64(int fd, const void *buf, size_t len, off_t off);
ssize_t __wrap_pwrite64(int fd, const void *buf, size_t len, off_t off);
int __real_fsync(int fd);
int __wrap_fsync(int fd);
int __wrap_posix_fadvise64(int fd, off_t off, off_t len, int advice);

static void
trace(uint64_t off, const void *buf, uint64_t len)
{
	const char *path = getenv("TRACE_WRITES");
	const uint64_t head[2] = { off, len };
	FILE *f;

	if (path == NULL)
		return;
	f = fopen(path, "ab");
	if (f == NULL || fwrite(head, sizeof(head), 1, f) != 1 ||
	    (len > 0 && fwrite(buf, (size_t)len, 1, f) != 1) || fclose(f) != 0)
		abort();
}

static int
fails(const char *what, const char *var, long *n)
{
	const char *no = getenv(var);

	if (no == NULL || ++*n != atol(no))
		return 0;
	fprintf(stderr, "%s %ld fails\n", what, *n);
	errno = EIO;
	return 1;
}

ssize_t
__wrap_pread64(int fd, void *buf, size_t len, off_t off)
{
	static long n;

	return fails("read", "FAIL_READ", &n) ? -1 :
	    __real_pread64(fd, buf, len, off);
}

ssize_t
__wrap_pwrite64(int fd, const void *buf, size_t len, off_t off)
{
	static long no;
	const int bad = fails("write", "FAIL_WRITE", &no);
	ssize_t n = __real_pwrite64(fd, buf, bad ? len / 1024 * 512 : len, off);

	if (n > 0)
		trace((uint64_t)off, buf, (uint64_t)n);
	if (bad)
		errno = EIO;
	return bad ? -1 : n;
}

int
__wrap_fsync(int fd)
{
	static long n;

	if (fails("flush", "FAIL_FLUSH", &n)) {
		trace(1, NULL, 0);
		return -1;
	}
	trace(0, NULL, 0);
	return __real_fsync(fd);
}

int
__wrap_posix_fadvise64(int fd, off_t off, off_t len, int advice)
{
	(void)fd;
	if (off == 0 && len == 0 && advice == POSIX_FADV_DONTNEED)
		trace(2, NULL, 0);
	return 0;
}
