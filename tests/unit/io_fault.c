/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * io_fault -- a library for LD_PRELOAD that makes a tool fail.
 *
 * FAULT_READ=n   the n-th pread() fails, and only that one
 * FAULT_PAGE=n   each pread() of the page n of a volume fails
 * FAULT_WRITE=n  the program ends in place of the n-th pwrite(), with 99
 *
 * It says "io_fault" on stderr when it did that.
 */
#define _GNU_SOURCE
#include <sys/types.h>

#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <unistd.h>

#define PGSZ	8192

static const char msg[] = "io_fault\n";

static long
get(const char *name)
{
	const char *s = getenv(name);

	return s != NULL ? atol(s) : -1;
}

static void
say(void)
{
	ssize_t n = write(STDERR_FILENO, msg, sizeof(msg) - 1U);

	(void)n;
}

static int
bad_read(off64_t off)
{
	static long n;

	if (++n != get("FAULT_READ") && off / PGSZ != get("FAULT_PAGE"))
		return 0;
	say();
	errno = EIO;
	return 1;
}

static void
bad_write(void)
{
	static long n;

	if (++n != get("FAULT_WRITE"))
		return;
	say();
	_exit(99);
}

ssize_t
pread64(int fd, void *buf, size_t len, off64_t off)
{
	ssize_t (*next)(int, void *, size_t, off64_t);

	*(void **)&next = dlsym(RTLD_NEXT, "pread64");
	return bad_read(off) ? -1 : next(fd, buf, len, off);
}

ssize_t
pread(int fd, void *buf, size_t len, off_t off)
{
	return pread64(fd, buf, len, off);
}

ssize_t
pwrite64(int fd, const void *buf, size_t len, off64_t off)
{
	ssize_t (*next)(int, const void *, size_t, off64_t);

	*(void **)&next = dlsym(RTLD_NEXT, "pwrite64");
	bad_write();
	return next(fd, buf, len, off);
}

ssize_t
pwrite(int fd, const void *buf, size_t len, off_t off)
{
	return pwrite64(fd, buf, len, off);
}
