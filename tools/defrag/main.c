// SPDX-License-Identifier: GPL-2.0-only
/*
 * defrag_advfs -- put the extents of files on a mounted AdvFS together
 *
 * usage: defrag_advfs [-v] file|directory ...
 *
 * Files can be in use. With a directory all regular files below it are done,
 * but not those of other file systems. The exit status is 0 if all went well, 1
 * if a file could not be done and 2 for wrong usage.
 */

#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

/* As in advfs-linux/module/advfs_internal.h */
struct advfs_defrag_info {
	uint64_t	start;
	uint64_t	len;
	uint64_t	moved;
	uint64_t	flags;
};

#define ADVFS_IOC_DEFRAG	_IOWR('A', 4, struct advfs_defrag_info)

static int verbose;
static int failed;

/* The number of extents, -1 if it is not known */
static long
count_extents(int fd)
{
	struct fiemap fm;

	memset(&fm, 0, sizeof(fm));
	fm.fm_length = FIEMAP_MAX_OFFSET;
	if (ioctl(fd, FS_IOC_FIEMAP, &fm) != 0)
		return -1;
	return (long)fm.fm_mapped_extents;
}

/* A file below a directory can be gone by now, which is no error */
static void
cannot(const char *path, int error, int level)
{
	if (error == ENOENT && level > 0)
		return;
	fprintf(stderr, "defrag_advfs: %s: %s\n", path, strerror(error));
	failed = 1;
}

/* Open the file that fts has seen, and not one that has its name now. Without
 * it the return value is -1. */
static int
open_same(const char *path, int flags, const struct stat *seen, int level)
{
	struct stat st;
	int fd;

	fd = open(path, flags | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0) {
		cannot(path, errno, level);
		return -1;
	}
	if (fstat(fd, &st) != 0 || st.st_dev != seen->st_dev ||
	    st.st_ino != seen->st_ino) {
		cannot(path, ENOENT, level);
		close(fd);
		return -1;
	}
	return fd;
}

static void
defrag_file(const char *path, const struct stat *seen, int level)
{
	struct advfs_defrag_info info;
	long before = -1;
	int fd, ret;

	fd = open_same(path, O_RDONLY, seen, level);
	if (fd < 0)
		return;

	if (verbose)
		before = count_extents(fd);
	memset(&info, 0, sizeof(info));
	info.len = UINT64_MAX;
	ret = ioctl(fd, ADVFS_IOC_DEFRAG, &info);
	if (ret != 0 && errno == EPERM) {
		/* Others than root need a file that is open for writing. Only
		 * then, as a program does not start while it is. */
		close(fd);
		fd = open_same(path, O_RDWR, seen, level);
		if (fd < 0)
			return;
		ret = ioctl(fd, ADVFS_IOC_DEFRAG, &info);
	}
	if (ret != 0) {
		fprintf(stderr, "defrag_advfs: %s: %s\n", path,
		    errno == ENOTTY ? "not on AdvFS" : strerror(errno));
		failed = 1;
	} else if (verbose) {
		printf("%s: %ld extents before, %ld after, %llu KB copied\n",
		    path, before, count_extents(fd),
		    (unsigned long long)info.moved / 1024);
	}
	close(fd);
}

static void
defrag_tree(char *path)
{
	char *paths[] = { path, NULL };
	dev_t dev = 0;
	FTSENT *ent;
	FTS *fts;

	fts = fts_open(paths, FTS_PHYSICAL | FTS_XDEV | FTS_NOCHDIR, NULL);
	if (fts == NULL) {
		cannot(path, errno, 0);
		return;
	}
	while (errno = 0, (ent = fts_read(fts)) != NULL) {
		switch (ent->fts_info) {
		case FTS_F:
			/* FTS_XDEV is only for directories, but a file can be
			 * a mount point, too */
			if (ent->fts_level > 0 && ent->fts_statp->st_dev != dev)
				break;
			defrag_file(ent->fts_path, ent->fts_statp,
			    ent->fts_level);
			break;
		case FTS_DNR:
		case FTS_ERR:
		case FTS_NS:
			cannot(ent->fts_path, ent->fts_errno, ent->fts_level);
			break;
		case FTS_D:
			if (ent->fts_level == 0)
				dev = ent->fts_statp->st_dev;
			break;
		case FTS_DP:
			break;
		default:
			/* Links and devices, which are only of interest if
			 * somebody asked for them */
			if (ent->fts_level > 0)
				break;
			fprintf(stderr, "defrag_advfs: %s: not a regular file "
			    "or directory\n", ent->fts_path);
			failed = 1;
		}
	}
	if (errno != 0)
		cannot(path, errno, 0);
	fts_close(fts);
}

int
main(int argc, char **argv)
{
	int opt, i;

	while ((opt = getopt(argc, argv, "v")) != -1) {
		if (opt != 'v')
			goto usage;
		verbose = 1;
	}
	if (optind >= argc)
		goto usage;

	for (i = optind; i < argc; i++)
		defrag_tree(argv[i]);
	return failed;

usage:
	fprintf(stderr, "usage: defrag_advfs [-v] file|directory ...\n");
	return 2;
}
