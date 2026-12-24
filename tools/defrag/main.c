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
#include <ftw.h>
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

static void
defrag_file(const char *path)
{
	struct advfs_defrag_info info;
	long before = -1;
	int fd;

	/* A program that runs cannot be opened for writing. Root does not have
	 * to. */
	fd = open(path, O_RDWR | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0) {
		fprintf(stderr, "defrag_advfs: %s: %s\n", path,
		    strerror(errno));
		failed = 1;
		return;
	}

	if (verbose)
		before = count_extents(fd);
	memset(&info, 0, sizeof(info));
	info.len = UINT64_MAX;
	if (ioctl(fd, ADVFS_IOC_DEFRAG, &info) != 0) {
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

static int
visit(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
	(void)ftw;
	if (type == FTW_F && S_ISREG(st->st_mode)) {
		defrag_file(path);
	} else if (type == FTW_DNR || type == FTW_NS) {
		fprintf(stderr, "defrag_advfs: %s: cannot be read\n", path);
		failed = 1;
	}
	return 0;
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

	for (i = optind; i < argc; i++) {
		if (nftw(argv[i], visit, 64, FTW_PHYS | FTW_MOUNT) != 0) {
			fprintf(stderr, "defrag_advfs: %s: %s\n", argv[i],
			    strerror(errno));
			failed = 1;
		}
	}
	return failed;

usage:
	fprintf(stderr, "usage: defrag_advfs [-v] file|directory ...\n");
	return 2;
}
