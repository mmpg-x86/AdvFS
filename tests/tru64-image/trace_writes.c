/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * trace_writes.c -- note what a tool writes to a volume, for test-repair.py.
 *
 * Linked with --wrap.  In the file TRACE_WRITES each write is its place and its
 * length, in 8 bytes each, and the data.  A flush is a length of 0.  The read
 * with the number FAIL_READ fails, which it says on stderr.
 */
#include <sys/types.h>

#include <errno.h>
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

ssize_t
__wrap_pread64(int fd, void *buf, size_t len, off_t off)
{
	const char *no = getenv("FAIL_READ");
	static long n;

	if (no == NULL || ++n != atol(no))
		return __real_pread64(fd, buf, len, off);
	fprintf(stderr, "read %ld fails\n", n);
	errno = EIO;
	return -1;
}

ssize_t
__wrap_pwrite64(int fd, const void *buf, size_t len, off_t off)
{
	ssize_t n = __real_pwrite64(fd, buf, len, off);

	if (n > 0)
		trace((uint64_t)off, buf, (uint64_t)n);
	return n;
}

int
__wrap_fsync(int fd)
{
	trace(0, NULL, 0);
	return __real_fsync(fd);
}
