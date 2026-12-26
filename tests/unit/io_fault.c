/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * io_fault -- a library for LD_PRELOAD that makes a tool fail.
 *
 * FAULT_READ=n   the n-th pread() fails, and only that one
 * FAULT_PAGE=n   each pread() of the page n of a volume fails
 * FAULT_ERRNO=n  the error of a failed pread(), EIO without it
 * FAULT_WRITE=n  the program ends in place of the n-th pwrite(), with 99
 * FAULT_TRACE=f  each pwrite() and fsync() is added to the file f: the file
 *                descriptor, the place and the length, 8 bytes each, and the
 *                data; for a fsync() the place is -1 and the length 0
 * FAULT_BLK=1    a regular file that is not empty looks like a block device,
 *                and a discard does nothing, but is in the trace: the place is
 *                -2, and the data are the place and the length of it
 * FAULT_MEM=n    the computer has n pages of memory
 *
 * It says "io_fault" on stderr when it did that.
 */
#define _GNU_SOURCE
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/fs.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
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
bad_read(off64_t off, size_t len)
{
	const long page = get("FAULT_PAGE");
	static long n;

	if (++n != get("FAULT_READ") && (page < off / PGSZ || len == 0 ||
	    page > (off + (off64_t)len - 1) / PGSZ))
		return 0;
	say();
	errno = get("FAULT_ERRNO") > 0 ? (int)get("FAULT_ERRNO") : EIO;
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
	return bad_read(off, len) ? -1 : next(fd, buf, len, off);
}

ssize_t
pread(int fd, void *buf, size_t len, off_t off)
{
	return pread64(fd, buf, len, off);
}

/* Not to have a trace is an error, which the test sees */
static void
trace(int to, off64_t off, const void *buf, size_t len)
{
	const char *name = getenv("FAULT_TRACE");
	const long long head[3] = { to, off, (long long)len };
	int fd;

	if (name == NULL)
		return;
	fd = open(name, O_WRONLY | O_APPEND);
	if (fd < 0 || write(fd, head, sizeof(head)) != (ssize_t)sizeof(head) ||
	    write(fd, buf, len) != (ssize_t)len)
		_exit(98);
	close(fd);
}

long
sysconf(int name)
{
	long (*next)(int);

	*(void **)&next = dlsym(RTLD_NEXT, "sysconf");
	return name == _SC_PHYS_PAGES && get("FAULT_MEM") > 0 ?
	    get("FAULT_MEM") : next(name);
}

int
fsync(int fd)
{
	int (*next)(int);

	*(void **)&next = dlsym(RTLD_NEXT, "fsync");
	trace(fd, -1, "", 0);
	return next(fd);
}

ssize_t
pwrite64(int fd, const void *buf, size_t len, off64_t off)
{
	ssize_t (*next)(int, const void *, size_t, off64_t);

	*(void **)&next = dlsym(RTLD_NEXT, "pwrite64");
	bad_write();
	trace(fd, off, buf, len);
	return next(fd, buf, len, off);
}

ssize_t
pwrite(int fd, const void *buf, size_t len, off_t off)
{
	return pwrite64(fd, buf, len, off);
}

int
ioctl(int fd, unsigned long cmd, ...)
{
	int (*next)(int, unsigned long, ...);
	va_list ap;
	void *arg;

	va_start(ap, cmd);
	arg = va_arg(ap, void *);
	va_end(ap);
	*(void **)&next = dlsym(RTLD_NEXT, "ioctl");
	if (cmd != BLKDISCARD || get("FAULT_BLK") <= 0)
		return next(fd, cmd, arg);
	trace(fd, -2, arg, 2U * sizeof(uint64_t));
	return 0;
}

/* The rest works on a file as well */
static int
as_blk(int rc, struct stat64 *st)
{
	if (rc == 0 && S_ISREG(st->st_mode) && st->st_size > 0 &&
	    get("FAULT_BLK") > 0)
		st->st_mode = (st->st_mode & ~(mode_t)S_IFMT) | S_IFBLK;
	return rc;
}

int
stat64(const char *path, struct stat64 *st)
{
	int (*next)(const char *, struct stat64 *);

	*(void **)&next = dlsym(RTLD_NEXT, "stat64");
	return as_blk(next(path, st), st);
}

int
fstat64(int fd, struct stat64 *st)
{
	int (*next)(int, struct stat64 *);

	*(void **)&next = dlsym(RTLD_NEXT, "fstat64");
	return as_blk(next(fd, st), st);
}
