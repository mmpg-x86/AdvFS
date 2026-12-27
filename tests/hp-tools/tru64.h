/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What the tools of Tru64 UNIX need from its system headers.  It is included
 * before everything else.
 */
#ifndef TRU64_H
#define TRU64_H
#define __arch64__ 1
#define _GNU_SOURCE
#include <sys/types.h>
#include <sys/param.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/statfs.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <assert.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <locale.h>
#include <nl_types.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

typedef unsigned long ulong_t;
typedef unsigned int uint_t;
typedef unsigned short ushort_t;
typedef unsigned char uchar_t;
typedef int lock_data_t;
typedef pthread_rwlock_t tis_rwlock_t;

/* These have 32 bits, also in the structs on the disk */
struct t64_timeval { int tv_sec; int tv_usec; };
#define timeval t64_timeval
#define time_t int
#define dev_t int

#ifndef TRU64_SHIM
#define time(t) t64_time(t)
#define gettimeofday(t, z) t64_gettimeofday(t)
#define localtime_r(t, tm) t64_localtime_r(t, tm)
#define ctime(t) t64_ctime(t)
#define ctime_r(t, buf, len) strcpy(buf, t64_ctime(t))
#endif
int t64_time(int *);
int t64_gettimeofday(struct t64_timeval *);
struct tm *t64_localtime_r(const int *, struct tm *);
char *t64_ctime(const int *);

/* Those of the host are macros, and the disk has fields with these names */
#undef st_atime
#undef st_mtime
#undef st_ctime

#define DIRBLKSIZ 512
#define MAXUINT UINT_MAX
#define MOUNT_MSFS 11
#define MNT_NOWAIT 2
#define f_mntfromname f_spare
#define f_mntonname f_spare

/* safe_open() */
enum {
	OPN_TRUST_STICKY_BIT = 1, OPN_FSTYPE_REMOTE = 2, OPN_RELATIVE = 4,
	OPN_TRUST_DIR_OWNERS = 8, OPN_TRUST_GROUP = 16,
	OPN_TRUST_STARTING_DIRS = 32, OPN_UNOWNED = 64, OPN_TYPE_BLK = 128
};
int safe_open(const char *, int, ...);

/* msfs_proplist.c: names, without the NUL */
#define PROPLIST_NAME_MAX 255
#define M_EXRDONLY 1
struct advfs_args { char *fspec; int exflags, exroot; unsigned int fsid; };
#define mount(t, d, f, a) (errno = ENOSYS, -1)
#define umount(d, f) (errno = ENOSYS, -1)

extern char *sys_errlist[];
int t64_stat(const char *, struct stat *);
DIR *t64_opendir(const char *);
ssize_t t64_readlink(const char *, char *, size_t);
int getfsstat(struct statfs *, long, int);
#ifndef TRU64_SHIM
#define stat(p, s) t64_stat(p, s)
#define opendir t64_opendir
#define readlink t64_readlink
#define geteuid() 0
#endif
#endif
