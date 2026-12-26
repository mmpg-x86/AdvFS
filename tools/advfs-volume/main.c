// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs-volume -- the volumes of a mounted AdvFS: list, add and remove them
 *
 * usage: advfs-volume list [-b] directory
 *        advfs-volume add [-F] [-n number] device directory
 *        advfs-volume remove number|device directory
 *        advfs-volume cancel number|device directory
 *
 * The directory is any one in the filesystem, which stays in use.  The exit
 * status is 0 if all went well, 1 if not and 2 for wrong usage.
 */

#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/ioctl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods.h"

#include "advfs_dom.h"
#include "advfs_io_posix.h"
#include "advfs_overwrite.h"

/* As in advfs-linux/module/advfs_internal.h */
struct advfs_volume_info {
	char		path[256];
	uint32_t	vd_index;
	uint32_t	flags;
};

struct advfs_volume_stat {
	uint32_t	vd_index;	/* look from this number on */
	uint32_t	state;
	uint64_t	size;		/* bytes */
	uint64_t	free;
	uint64_t	member;
	uint64_t	spare[4];
	char		path[256];
};

#define ADVFS_VOLUME_CANCEL	1U

#define ADVFS_IOC_ADD_VOLUME	_IOW('A', 1, struct advfs_volume_info)
#define ADVFS_IOC_REMOVE_VOLUME	_IOW('A', 2, struct advfs_volume_info)
#define ADVFS_IOC_VOLUME_STAT	_IOWR('A', 5, struct advfs_volume_stat)

enum {
	ADVFS_VOLUME_IN_USE = 1,
	ADVFS_VOLUME_ADDING,
	ADVFS_VOLUME_REMOVING
};

/* More than any version has */
#define MAX_NUMBER	65535U

static volatile sig_atomic_t stopped;

static void
on_signal(int sig)
{
	stopped = sig;
}

static int
usage(void)
{
	fprintf(stderr,
	    "usage: advfs-volume list [-b] directory\n"
	    "       advfs-volume add [-F] [-n number] device directory\n"
	    "       advfs-volume remove number|device directory\n"
	    "       advfs-volume cancel number|device directory\n"
	    "  -b  sizes in bytes\n"
	    "  -F  overwrite whatever is on the device, without asking\n"
	    "  -n  number of the new volume, the first free one by default\n");
	return 2;
}

/* ------------------------------------------------------------------ */
/* What the mount says                                                */
/* ------------------------------------------------------------------ */

/* Spaces and such are there as \040 */
static void
unescape(char *s)
{
	char *to = s;

	for (; *s != '\0'; s++) {
		if (s[0] == '\\' && s[1] >= '0' && s[1] <= '3' &&
		    s[2] >= '0' && s[2] <= '7' && s[3] >= '0' && s[3] <= '7') {
			*to++ = (char)((s[1] - '0') * 64 + (s[2] - '0') * 8 +
			    (s[3] - '0'));
			s += 3;
		} else
			*to++ = *s;
	}
	*to = '\0';
}

/*
 * The first volume of the filesystem on this device, and the others with colons
 * between them, or NULL.  To be freed.  False if it is not known.
 */
static bool
mounted(dev_t dev, char **first, char **others)
{
	FILE *f = fopen("/proc/self/mountinfo", "r");
	char *line = NULL, *rest, *type, *from, *p, *all, *save;
	unsigned int maj, min;
	size_t len = 0;
	bool found = false;

	*first = *others = NULL;
	if (f == NULL)
		return false;
	while (!found && getline(&line, &len, f) > 0) {
		if (sscanf(line, "%*s %*s %u:%u", &maj, &min) != 2 ||
		    makedev(maj, min) != dev ||
		    (rest = strstr(line, " - ")) == NULL ||
		    (type = strtok_r(rest + 3, " \n", &save)) == NULL ||
		    strcmp(type, "advfs") != 0 ||
		    (from = strtok_r(NULL, " \n", &save)) == NULL)
			continue;
		found = true;
		unescape(from);
		*first = strdup(from);
		/* The option is there once for each, or once for some */
		while ((p = strtok_r(NULL, ", \n", &save)) != NULL) {
			if (strncmp(p, "volumes=", 8) != 0)
				continue;
			unescape(p + 8);
			if (asprintf(&all, "%s%s%s", *others == NULL ? "" :
			    *others, *others == NULL ? "" : ":", p + 8) < 0)
				break;
			free(*others);
			*others = all;
		}
	}
	free(line);
	fclose(f);
	return found && *first != NULL;
}

/* With version 4 the option only has the names of the devices */
static const char *
dev_dir(const char *path)
{
	return strchr(path, '/') == NULL ? "/dev/" : "";
}

/* Every later mount needs all volumes */
static void
say_mount(int fd, const char *dir)
{
	char *first, *others, *p, *save;
	struct stat st;
	bool old_format;
	int n = 0;

	if (fstat(fd, &st) != 0 || !mounted(st.st_dev, &first, &others))
		return;
	if (others == NULL)
		printf("The only volume left is %s, so the filesystem of %s is "
		    "mounted without the option volumes= from now on.  Change "
		    "/etc/fstab, too.\n", first, dir);
	else {
		printf("From now on every mount of %s needs this besides its "
		    "other options, also in /etc/fstab:\n  -o ", first);
		/* Version 4 only looks at the last one of these options, and
		 * with the others each can only have 255 bytes */
		old_format = strchr(others, '/') == NULL;
		for (p = strtok_r(others, ":", &save); p != NULL;
		    p = strtok_r(NULL, ":", &save), n++)
			printf("%s%s%s", n == 0 ? "volumes=" : old_format ?
			    ":" : ",volumes=", dev_dir(p), p);
		printf("\n");
	}
	free(first);
	free(others);
}

/* ------------------------------------------------------------------ */
/* What the module knows of the volumes                               */
/* ------------------------------------------------------------------ */

/* The volumes of a filesystem of version 4, for which the module has no answer:
 * from the disks.  What is free there is not known. */
static struct advfs_volume_stat *old;
static uint32_t nold;

static int
read_old(const char *first, const char *others)
{
	char *all = NULL, *paths[ADVFS_MAX_VDI], *p, *save = NULL;
	advfs_dom_t dom;
	uint32_t i;
	int n = 0, rc = 0;

	free(old);
	old = NULL;
	nold = 0;
	if (others != NULL && (all = strdup(others)) == NULL)
		return ENOMEM;
	/* The first one can have a colon */
	paths[n] = strdup(first);
	if (paths[n++] == NULL)
		rc = ENOMEM;
	for (p = all == NULL ? NULL : strtok_r(all, ":", &save); p != NULL &&
	    rc == 0 && n < (int)ADVFS_MAX_VDI; p = strtok_r(NULL, ":", &save)) {
		if (asprintf(&paths[n], "%s%s", dev_dir(p), p) < 0)
			rc = ENOMEM;
		else
			n++;
	}
	free(all);
	if (rc == 0 && advfs_dom_open(&dom, paths, n, 0) != ADVFS_E_OK)
		rc = ENOTTY;
	else if (rc == 0) {
		old = calloc(dom.nvol, sizeof(*old));
		if (old == NULL)
			rc = ENOMEM;
		for (i = 0; i < dom.nvol && rc == 0; i++) {
			old[i].vd_index = dom.vol[i].vd;
			old[i].state = ADVFS_VOLUME_IN_USE;
			old[i].size = (uint64_t)dom.vol[i].vd_blk_cnt *
			    ADVFS_PGSZ;
			old[i].free = UINT64_MAX;
			snprintf(old[i].path, sizeof(old[i].path), "%s",
			    dom.vol[i].path);
		}
		nold = rc == 0 ? dom.nvol : 0;
		advfs_dom_close(&dom);
	}
	while (n > 0)
		free(paths[--n]);
	return rc;
}

/*
 * The first volume from number vd on.  0 or errno, ENOENT behind the last.  After
 * a change, look from 0 on.
 */
static int
next_volume(int fd, uint32_t vd, struct advfs_volume_stat *st)
{
	const struct advfs_volume_stat *best = NULL;
	char *first, *others;
	struct stat dir;
	uint32_t i;
	int err = 0;

	memset(st, 0, sizeof(*st));
	st->vd_index = vd;
	if (ioctl(fd, ADVFS_IOC_VOLUME_STAT, st) == 0) {
		if (st->vd_index < vd)
			return EPROTO;
		st->path[sizeof(st->path) - 1U] = '\0';
		if (st->path[0] != '\0')
			return 0;
	} else if (errno != ENOTTY)
		return errno;
	else
		err = ENOTTY;

	/* The volume that was mounted has no path */
	if ((err == 0 || vd == 0) && fstat(fd, &dir) == 0 &&
	    mounted(dir.st_dev, &first, &others)) {
		if (err == 0)
			snprintf(st->path, sizeof(st->path), "%s", first);
		else
			err = read_old(first, others);
		free(first);
		free(others);
		if (err != 0 || st->path[0] != '\0')
			return err;
	} else if (err == 0)
		return 0;
	for (i = 0; i < nold; i++) {
		if (old[i].vd_index >= vd &&
		    (best == NULL || old[i].vd_index < best->vd_index))
			best = &old[i];
	}
	if (best == NULL)
		return nold == 0 ? ENOTTY : ENOENT;
	*st = *best;
	return 0;
}

/* The volume with this number */
static int
one_volume(int fd, uint32_t vd, struct advfs_volume_stat *st)
{
	int err = next_volume(fd, 0, st);

	if (err == 0 && st->vd_index != vd)
		err = next_volume(fd, vd, st);
	return err == 0 && st->vd_index != vd ? ENOENT : err;
}

/* The volume on this device */
static int
volume_on(int fd, const char *path, struct advfs_volume_stat *st)
{
	struct stat want, have;
	uint32_t vd;
	int err;

	if (stat(path, &want) != 0)
		return errno;
	if (!S_ISBLK(want.st_mode))
		return ENOTBLK;
	for (vd = 0; (err = next_volume(fd, vd, st)) == 0;
	    vd = st->vd_index + 1U) {
		if (stat(st->path, &have) == 0 && S_ISBLK(have.st_mode) &&
		    have.st_rdev == want.st_rdev)
			return 0;
	}
	return err;
}

/* Also with what the volume needs for itself.  UINT64_MAX if it is not known. */
static uint64_t
used_of(const struct advfs_volume_stat *st)
{
	if (st->free == UINT64_MAX)
		return st->free;
	return st->free < st->size ? st->size - st->free : 0;
}

static const char *
text_size(uint64_t bytes, bool exact, char buf[32])
{
	static const char unit[] = "KMGTPE";
	uint64_t rest = 0;
	int i = -1;

	if (bytes == UINT64_MAX)
		return "-";
	if (exact) {
		snprintf(buf, 32, "%" PRIu64, bytes);
		return buf;
	}
	for (; bytes >= 1024U && i < 5; i++) {
		rest = bytes % 1024U;
		bytes /= 1024U;
	}
	if (i < 0)
		snprintf(buf, 32, "%" PRIu64, bytes);
	else
		snprintf(buf, 32, "%" PRIu64 ".%" PRIu64 "%c", bytes,
		    rest * 10U / 1024U, unit[i]);
	return buf;
}

/* ------------------------------------------------------------------ */
/* The commands                                                       */
/* ------------------------------------------------------------------ */

/* -1 after a message */
static int
open_dir(const char *path)
{
	int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	char *first, *others;
	struct stat st;

	if (fd < 0 || fstat(fd, &st) != 0) {
		fprintf(stderr, "advfs-volume: %s: %s\n", path,
		    strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	/* The numbers of our calls can mean something else elsewhere */
	if (!mounted(st.st_dev, &first, &others)) {
		fprintf(stderr, "advfs-volume: %s is not on a mounted AdvFS\n",
		    path);
		close(fd);
		fd = -1;
	}
	free(first);
	free(others);
	return fd;
}

/* A number, or a device that is a volume.  0 after a message. */
static uint32_t
which(int fd, const char *arg)
{
	struct advfs_volume_stat st;
	unsigned long n;
	char *end;
	int err;

	if (*arg >= '0' && *arg <= '9') {
		errno = 0;
		n = strtoul(arg, &end, 10);
		if (errno != 0 || *end != '\0' || n == 0 || n > MAX_NUMBER) {
			fprintf(stderr, "advfs-volume: %s is no number of a "
			    "volume\n", arg);
			return 0;
		}
		return (uint32_t)n;
	}
	err = volume_on(fd, arg, &st);
	if (err == 0)
		return st.vd_index;
	if (err == ENOTTY)
		fprintf(stderr, "advfs-volume: the module cannot tell which "
		    "volume is on %s, give the number\n", arg);
	else
		fprintf(stderr, "advfs-volume: %s: %s\n", arg, err == ENOENT &&
		    access(arg, F_OK) == 0 ? "no volume of this filesystem" :
		    strerror(err));
	return 0;
}

static int
cmd_list(int argc, char **argv)
{
	struct advfs_volume_stat st;
	char size[32], used[32], left[32];
	uint32_t vd, removing = 0;
	bool exact = false;
	int c, fd, err;

	while ((c = getopt(argc, argv, "b")) != -1) {
		if (c != 'b')
			return usage();
		exact = true;
	}
	if (optind + 1 != argc)
		return usage();
	fd = open_dir(argv[optind]);
	if (fd < 0)
		return 1;
	for (vd = 0; (err = next_volume(fd, vd, &st)) == 0;
	    vd = st.vd_index + 1U) {
		if (vd == 0)
			printf("%6s  %-13s %*s %*s %*s  %s\n", "NUMBER",
			    "STATE", exact ? 20 : 8, "SIZE", exact ? 20 : 8,
			    "USED", exact ? 20 : 8, "FREE", "DEVICE");
		if (st.state == ADVFS_VOLUME_REMOVING)
			removing = st.vd_index;
		printf("%6u  %-13s %*s %*s %*s  %s\n", st.vd_index,
		    st.state == ADVFS_VOLUME_IN_USE ? "in use" :
		    st.state == ADVFS_VOLUME_ADDING ? "being added" :
		    st.state == ADVFS_VOLUME_REMOVING ? "being removed" :
		    "unknown",
		    exact ? 20 : 8, text_size(st.size, exact, size),
		    exact ? 20 : 8, text_size(used_of(&st), exact, used),
		    exact ? 20 : 8, text_size(st.free, exact, left), st.path);
	}
	if (removing != 0)
		printf("Volume %u gets no new files.  If its removal was "
		    "interrupted, \"remove\" goes on\nwith it, and \"cancel\" "
		    "keeps the volume.\n", removing);
	if (err == ENOENT && vd != 0) {
		close(fd);
		return 0;
	}
	fprintf(stderr, "advfs-volume: %s: %s\n", argv[optind],
	    err == ENOTTY ? "the module cannot tell what volumes there are" :
	    strerror(err));
	close(fd);
	return 1;
}

/* The path as every later mount can use it.  To be freed. */
static char *
full_path(const char *path)
{
	char *cwd, *all = NULL;

	if (*path == '/')
		return strdup(path);
	cwd = getcwd(NULL, 0);
	if (cwd == NULL || asprintf(&all, "%s/%s", cwd, path) < 0)
		all = NULL;
	free(cwd);
	return all;
}

/* Whether the device is one that a volume can be made on */
static bool
can_take(const char *path, bool force)
{
	struct stat st;
	bool ok;
	int fd;

	if (stat(path, &st) != 0) {
		fprintf(stderr, "advfs-volume: %s: %s\n", path,
		    strerror(errno));
		return false;
	}
	if (!S_ISBLK(st.st_mode)) {
		fprintf(stderr, "advfs-volume: %s is not a block device%s\n",
		    path, S_ISREG(st.st_mode) ?
		    ", make one of it with losetup -f --show" : "");
		return false;
	}
	/* Nobody else may use it */
	fd = open(path, O_RDONLY | O_EXCL | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "advfs-volume: %s: %s%s\n", path,
		    strerror(errno), errno == EBUSY ?
		    " (mounted, or a volume already?)" : "");
		return false;
	}
	ok = force || advfs_may_overwrite("advfs-volume", fd, path);
	/* The module opens it for itself alone */
	close(fd);
	return ok;
}

static int
cmd_add(int argc, char **argv)
{
	struct advfs_volume_info info;
	struct advfs_volume_stat st;
	const char *dir;
	bool force = false;
	char *path;
	int c, fd, err;

	memset(&info, 0, sizeof(info));
	while ((c = getopt(argc, argv, "Fn:")) != -1) {
		char *end;
		unsigned long n;

		switch (c) {
		case 'F':
			force = true;
			break;
		case 'n':
			errno = 0;
			n = strtoul(optarg, &end, 10);
			if (*optarg < '0' || *optarg > '9' || errno != 0 ||
			    *end != '\0' || n == 0 || n > MAX_NUMBER)
				return usage();
			info.vd_index = (uint32_t)n;
			break;
		default:
			return usage();
		}
	}
	if (optind + 2 != argc)
		return usage();
	dir = argv[optind + 1];
	path = full_path(argv[optind]);
	if (path == NULL) {
		fprintf(stderr, "advfs-volume: %s: %s\n", argv[optind],
		    strerror(errno));
		return 1;
	}
	if (strlen(path) >= sizeof(info.path) || strchr(path, ':') != NULL) {
		fprintf(stderr, "advfs-volume: %s: the path is %s, use a link "
		    "to the device\n", path, strchr(path, ':') != NULL ?
		    "one with a colon, which the option volumes= cannot have" :
		    "too long");
		free(path);
		return 1;
	}
	memcpy(info.path, path, strlen(path) + 1U);
	free(path);

	fd = open_dir(dir);
	if (fd < 0)
		return 1;
	/* Before a question that would be for nothing */
	err = next_volume(fd, 0, &st);
	if (err != 0 && err != ENOTTY) {
		fprintf(stderr, "advfs-volume: %s: %s\n", dir, strerror(err));
		close(fd);
		return 1;
	}
	if (!can_take(info.path, force)) {
		fprintf(stderr, "advfs-volume: nothing written\n");
		close(fd);
		return 1;
	}
	if (ioctl(fd, ADVFS_IOC_ADD_VOLUME, &info) != 0) {
		err = errno;
		fprintf(stderr, "advfs-volume: %s is not added: %s\n",
		    info.path, err == ENOTTY ? "the module cannot do that" :
		    err == EEXIST ? "it is a volume already, or there is one "
		    "with this number" :
		    err == EINVAL ? "too small, or the number is too high; the "
		    "kernel log says more" :
		    strerror(err));
		close(fd);
		return 1;
	}
	if (volume_on(fd, info.path, &st) == 0)
		printf("%s is volume %u now\n", info.path, st.vd_index);
	else
		printf("%s is added\n", info.path);
	say_mount(fd, dir);
	close(fd);
	return 0;
}

/* How much is left to move.  On a terminal in one line, else when another tenth
 * is done. */
static void
show_progress(const struct advfs_volume_stat *st, uint64_t all, bool tty,
    unsigned int *tenth)
{
	const uint64_t used = used_of(st);
	const uint64_t done = used < all ? all - used : 0;
	unsigned int part = all < 10U ? 0 : (unsigned int)(done / (all / 10U));
	char a[32], b[32];

	if (!tty && part <= *tenth)
		return;
	*tenth = part;
	printf("%s%s of %s left%s", tty ? "\r" : "",
	    text_size(used, false, a), text_size(all, false, b),
	    tty ? "      " : "\n");
	fflush(stdout);
}

static int
cmd_remove(int argc, char **argv)
{
	struct advfs_volume_info info;
	struct advfs_volume_stat st;
	const bool tty = isatty(STDOUT_FILENO) == 1;
	unsigned int tenth = 0, n;
	static const int sig[] = { SIGINT, SIGHUP, SIGTERM };
	struct sigaction sa, was[3];
	bool listed, known, shown = false;
	uint64_t all;
	char a[32];
	const char *dir;
	int fd, err, status = 0;
	pid_t kid, me = getpid(), got;

	if (getopt(argc, argv, "") != -1 || optind + 2 != argc)
		return usage();
	dir = argv[optind + 1];
	fd = open_dir(dir);
	if (fd < 0)
		return 1;
	memset(&info, 0, sizeof(info));
	info.vd_index = which(fd, argv[optind]);
	if (info.vd_index == 0) {
		close(fd);
		return 1;
	}
	err = one_volume(fd, info.vd_index, &st);
	if (err != 0 && err != ENOTTY) {
		fprintf(stderr, "advfs-volume: volume %u: %s\n", info.vd_index,
		    err == ENOENT ? "there is none with this number" :
		    strerror(err));
		close(fd);
		return 1;
	}
	listed = err == 0;
	known = listed && st.free != UINT64_MAX;
	all = known ? used_of(&st) : 0;
	if (known)
		printf("Volume %u on %s has %s in use.\n", info.vd_index,
		    st.path, text_size(all, false, a));
	printf("What is on volume %u goes to the others now.  Ctrl-C cancels "
	    "that, and the volume is kept.\n", info.vd_index);
	fflush(stdout);

	/* The call only returns at the end, so another process waits for it.  A
	 * signal ends that one, and the module goes back.  What nohup ignores
	 * stays ignored. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	for (n = 0; n < 3U; n++) {
		if (sigaction(sig[n], NULL, &was[n]) == 0 &&
		    was[n].sa_handler != SIG_IGN)
			sigaction(sig[n], &sa, NULL);
	}
	kid = fork();
	if (kid < 0) {
		fprintf(stderr, "advfs-volume: fork: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	if (kid == 0) {
		for (n = 0; n < 3U; n++)
			sigaction(sig[n], &was[n], NULL);
		/* This is how the first process stops it */
		signal(SIGTERM, SIG_DFL);
		prctl(PR_SET_PDEATHSIG, SIGTERM);
		if (stopped != 0 || getppid() != me)
			_exit(EINTR);
		err = ioctl(fd, ADVFS_IOC_REMOVE_VOLUME, &info) != 0 ?
		    errno : 0;
		_exit(err > 255 ? EIO : err);
	}
	for (n = 0; (got = waitpid(kid, &status, WNOHANG)) == 0 ||
	    (got < 0 && errno == EINTR); n++) {
		if (stopped != 0)
			kill(kid, SIGTERM);
		usleep(100000);
		if (known && n % 10U == 9U &&
		    one_volume(fd, info.vd_index, &st) == 0) {
			show_progress(&st, all, tty, &tenth);
			shown = tty;
		}
	}
	if (shown)
		printf("\n");
	err = got < 0 ? errno : WIFSIGNALED(status) ? EINTR :
	    WEXITSTATUS(status);
	/* The signal can have come after the last step */
	if (err == EINTR && listed && one_volume(fd, info.vd_index, &st) ==
	    ENOENT)
		err = 0;
	if (err == 0) {
		printf("Volume %u is removed.\n", info.vd_index);
		say_mount(fd, dir);
		close(fd);
		return 0;
	}
	fflush(stdout);
	fprintf(stderr, "advfs-volume: volume %u is not removed: %s\n",
	    info.vd_index,
	    err == EINTR ? "it was cancelled" :
	    err == ENOTTY ? "the module cannot do that" :
	    err == ENODEV ? "there is none with this number" :
	    err == ENOSPC ? "the others do not have enough room" :
	    err == EBUSY && info.vd_index == 1U ? "the first volume has the "
	    "log, and always stays" :
	    err == EBUSY ? "it is the one that was mounted, or something on it "
	    "cannot be moved; the kernel log says more" :
	    err == ETXTBSY ? "a swap file has blocks on it" : strerror(err));
	if (known && one_volume(fd, info.vd_index, &st) == 0)
		fprintf(stderr, "%s\n", st.state == ADVFS_VOLUME_REMOVING ?
		    "It still gets no new files.  \"advfs-volume cancel\" "
		    "changes that." :
		    "It is in use as before.  What was moved stays on the "
		    "other volumes.");
	close(fd);
	return 1;
}

static int
cmd_cancel(int argc, char **argv)
{
	struct advfs_volume_info info;
	int fd;

	if (getopt(argc, argv, "") != -1 || optind + 2 != argc)
		return usage();
	fd = open_dir(argv[optind + 1]);
	if (fd < 0)
		return 1;
	memset(&info, 0, sizeof(info));
	info.flags = ADVFS_VOLUME_CANCEL;
	info.vd_index = which(fd, argv[optind]);
	if (info.vd_index == 0) {
		close(fd);
		return 1;
	}
	if (ioctl(fd, ADVFS_IOC_REMOVE_VOLUME, &info) != 0) {
		fprintf(stderr, "advfs-volume: volume %u: %s\n", info.vd_index,
		    errno == EINVAL ? "it is not being removed" :
		    errno == ENODEV ? "there is none with this number" :
		    errno == ENOTTY ? "the module cannot do that" :
		    strerror(errno));
		close(fd);
		return 1;
	}
	printf("Volume %u is in use again.\n", info.vd_index);
	close(fd);
	return 0;
}

int
main(int argc, char **argv)
{
	static const struct {
		const char	*name;
		int		(*run)(int argc, char **argv);
	} cmds[] = {
		{ "list", cmd_list },
		{ "add", cmd_add },
		{ "remove", cmd_remove },
		{ "cancel", cmd_cancel },
	};
	size_t i;

	if (!advfs_io_posix_std())
		return 1;
	for (i = 0; argc > 1 && i < sizeof(cmds) / sizeof(cmds[0]); i++) {
		if (strcmp(argv[1], cmds[i].name) == 0)
			return cmds[i].run(argc - 1, argv + 1);
	}
	return usage();
}
