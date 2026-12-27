/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What fixfdmn needs from the libraries of Tru64 UNIX.  The directory of the
 * domains is $ADVFS_FDMNS in place of /etc/fdmns, and its links can lead to
 * images.
 */
#define TRU64_SHIM
#include "tru64.h"
#undef timeval
#undef time_t
#undef dev_t
#include <time.h>

int
t64_time(int *t)
{
	time_t now = time(NULL);

	if (t != NULL)
		*t = now;
	return now;
}

int
t64_gettimeofday(struct t64_timeval *t)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	t->tv_sec = tv.tv_sec;
	t->tv_usec = tv.tv_usec;
	return 0;
}

struct tm *
t64_localtime_r(const int *t, struct tm *tm)
{
	time_t l = *t;

	return localtime_r(&l, tm);
}

char *
t64_ctime(const int *t)
{
	time_t l = *t;

	return ctime(&l);
}

#define timeval t64_timeval
#define time_t int
#define dev_t int
#include <linux/fs.h>
#include <msfs/ms_public.h>
#include <msfs/bs_public.h>
#include <msfs/msfs_syscalls.h>

#define FDMNS "/etc/fdmns"

char *sys_errlist[256];
logRecAddrT logEndOfRecords = { 0xffffffff, 0xffffffff, 0 };

static void __attribute__((constructor))
fill_errlist(void)
{
	int i;

	for (i = 0; i < 256; i++)
		sys_errlist[i] = strdup(strerror(i));
}

static const char *
host_path(const char *path, char *buf)
{
	const char *dir = getenv("ADVFS_FDMNS");

	if (dir == NULL || strncmp(path, FDMNS, sizeof(FDMNS) - 1) != 0)
		return path;
	snprintf(buf, MAXPATHLEN, "%s%s", dir, path + sizeof(FDMNS) - 1);
	return buf;
}

/* An image counts as a disk, if it is called .img */
int
t64_stat(const char *path, struct stat *st)
{
	char buf[MAXPATHLEN], full[MAXPATHLEN];
	const char *p = host_path(path, buf);
	size_t len;

	if (stat(p, st) != 0)
		return -1;
	len = realpath(p, full) == NULL ? 0 : strlen(full);
	if (S_ISREG(st->st_mode) && len > 4 &&
	    strcmp(full + len - 4, ".img") == 0)
		st->st_mode = (st->st_mode & 07777) | S_IFBLK;
	return 0;
}

DIR *
t64_opendir(const char *path)
{
	char buf[MAXPATHLEN];

	return opendir(host_path(path, buf));
}

ssize_t
t64_readlink(const char *path, char *to, size_t len)
{
	char buf[MAXPATHLEN], full[MAXPATHLEN];

	if (realpath(host_path(path, buf), full) == NULL)
		return -1;
	snprintf(to, len, "%s", full);
	return strlen(to);
}

int
safe_open(const char *path, int flags, ...)
{
	char buf[MAXPATHLEN];

	return open(host_path(path, buf), flags, 0600);
}

getDevStatusT
get_dev_size(char *name, char *type, u32T *size)
{
	unsigned long long bytes = 0;
	struct stat st;
	int fd = open(name, O_RDONLY);
	int err;

	(void)type;
	if (fd < 0)
		return GDS_CANTOPEN;
	err = fstat(fd, &st);
	if (err == 0 && S_ISREG(st.st_mode))
		bytes = st.st_size;
	else if (err == 0)
		err = ioctl(fd, BLKGETSIZE64, &bytes);
	close(fd);
	if (err != 0)
		return GDS_CANTOPEN;
	if (bytes / 512 > UINT_MAX)
		return GDS_VOLTOOBIG;
	*size = bytes / 512;
	return GDS_OK;
}

int
getfsstat(struct statfs *buf, long len, int flags)
{
	return 0;
}

char *
advfs_errmsg(int status)
{
	static char buf[40];

	snprintf(buf, sizeof(buf), "AdvFS error %d", status);
	return buf;
}

mlStatusT
msfs_fset_delete(char *domain, char *set)
{
	return ENOSYS;
}

/* Nobody else uses the image */
int lock_file(char *p, int op, int *err) { return 0; }
int lock_file_nb(char *p, int op, int *err) { return 0; }
int unlock_file(int h, int *err) { return 0; }

int tis_rwlock_init(pthread_rwlock_t *l) { return pthread_rwlock_init(l, 0); }
int tis_rwlock_destroy(pthread_rwlock_t *l) { return pthread_rwlock_destroy(l); }
int tis_read_lock(pthread_rwlock_t *l) { return pthread_rwlock_rdlock(l); }
int tis_read_unlock(pthread_rwlock_t *l) { return pthread_rwlock_unlock(l); }
int tis_write_lock(pthread_rwlock_t *l) { return pthread_rwlock_wrlock(l); }
int tis_write_unlock(pthread_rwlock_t *l) { return pthread_rwlock_unlock(l); }
int tis_mutex_init(pthread_mutex_t *l) { return pthread_mutex_init(l, 0); }
int tis_mutex_destroy(pthread_mutex_t *l) { return pthread_mutex_destroy(l); }
int tis_mutex_lock(pthread_mutex_t *l) { return pthread_mutex_lock(l); }
int tis_mutex_trylock(pthread_mutex_t *l) { return pthread_mutex_trylock(l); }
int tis_mutex_unlock(pthread_mutex_t *l) { return pthread_mutex_unlock(l); }
