/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs-vrestore -- get files out of the backups of vdump of Tru64 UNIX
 *
 * Usage: advfs-vrestore -I backup...
 *        advfs-vrestore -t [-v] [-i path]... backup...
 *        advfs-vrestore -x [-v] [-i path]... -C dir backup...
 *
 *   -I       what is known about the backup
 *   -t       list the files, and check that all of it can be read
 *   -x       copy the files to dir, a new or an empty directory
 *   -i path  only this file, or this directory and what is in it
 *   -v       -t: like ls -l; -x: tell the names
 *
 * A backup on several tapes is given as several files, "-" is the standard
 * input.
 *
 * The exit status is 0, 1 if something is missing or damaged, and 2 if nothing
 * could be done.
 *
 * The names come from a backup that can be made up.  Everything is created
 * with O_EXCL and O_NOFOLLOW below an open directory that only the caller can
 * enter, so nothing gets outside of it.
 */

#include <sys/stat.h>
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif

#include "advfs_dom.h"
#include "advfs_salvage.h"
#include "advfs_vdump.h"

#define MAX_DEPTH	512U
#define NHASH		65536U		/* all that hash() can give */
#define NONE		UINT32_MAX
#define TOP		0U		/* the directory that was backed up */
#define LOST		1U		/* for what has no place */

/* Attributes of Tru64 UNIX get this before their names */
#define PROP_PREFIX	"user.tru64."

struct dir {
	uint32_t	 ino;
	uint32_t	 parent;	/* inode number */
	uint32_t	 up;		/* index, NONE: not known yet */
	uint32_t	 depth;
	uint32_t	 chain;		/* next with the same hash */
	enum { D_NEW, D_BUSY, D_MADE, D_FAILED } state;
	bool		 has_attr;
	bool		 listed;
	bool		 acl;
	uint32_t	 pl_fail;	/* attributes that were not set */
	advfs_vd_stat_t	 st;
	char		*name;
};

/* Where a file with several names went */
struct first {
	struct first	*next;
	uint32_t	 ino;
	uint32_t	 dir;
	char		 name[];
};

static struct {
	bool		 extract, verbose, is_root;
	char		**only;		/* -i */
	bool		*found;
	int		 nonly;

	struct dir	*dir;
	uint32_t	 ndir, dir_alloc;
	uint32_t	*made;		/* in this order */
	uint32_t	 nmade;
	uint32_t	 seed;		/* odd */
	uint32_t	*hash;		/* inode number to directory */
	struct first	**first;
	bool		 have_top;
	bool		 planned;	/* no more directories to come */

	int		 top;		/* -C */
	bool		 made_top;	/* it was not there before */
	int		 fd;		/* of directory cur */
	uint32_t	 cur;

	/* The last file, directory or link */
	int		 out;		/* it is a file that gets data, or -1 */
	uint32_t	 prop_dir;	/* it is a directory, or NONE */
	uint32_t	 prop_file;	/* or a file with this inode number */
	bool		 prop_link;	/* which is a symbolic link */
	uint32_t	 pl_fail;
	bool		 acl;
	int64_t		 end;
	char		*path;
	size_t		 path_alloc;

	uint32_t	 nfile, nbad, nset, nacl, ndev, nlprop;
} g;

static void
hopeless(const char *what)
{
	fprintf(stderr, "%s\n", what);
	exit(2);
}

static void *
need(void *p)
{
	if (p == NULL)
		hopeless("Out of memory.");
	return p;
}

/* path, without control characters */
static void
print_path(FILE *f, const char *path)
{
	char buf[256];
	size_t n;

	do {
		n = strlen(path);
		if (n > 60U)
			n = 60U;
		fputs(advfs_name_str(path, (uint32_t)n, buf, sizeof(buf)), f);
		path += n;
	} while (*path != '\0');
}

static void __attribute__((format(printf, 2, 3)))
bad(const char *path, const char *fmt, ...)
{
	int err = errno;
	va_list ap;

	g.nbad++;
	print_path(stderr, path);
	fputs(": ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	errno = err;
}

/* A backup with numbers that are chosen to be slow does not know the seed */
static uint32_t
hash(uint32_t ino)
{
	return (ino * g.seed) >> 16;
}

/* ---- Directories ------------------------------------------------------- */

static uint32_t
find_dir(uint32_t ino)
{
	uint32_t i;

	for (i = g.hash[hash(ino)]; i != NONE; i = g.dir[i].chain) {
		if (g.dir[i].ino == ino)
			return i;
	}
	return NONE;
}

static uint32_t
add_dir(uint32_t ino, uint32_t parent, const char *name)
{
	struct dir *d;

	if (g.ndir == g.dir_alloc) {
		if (g.dir_alloc > UINT32_MAX / 4U)
			hopeless("There are too many directories.");
		g.dir_alloc = g.dir_alloc ? g.dir_alloc * 2U : 256U;
		g.dir = need(realloc(g.dir, g.dir_alloc * sizeof(*g.dir)));
		g.made = need(realloc(g.made,
		    g.dir_alloc * sizeof(*g.made)));
	}
	d = &g.dir[g.ndir];
	memset(d, 0, sizeof(*d));
	d->ino = ino;
	d->parent = parent;
	d->up = NONE;
	d->chain = NONE;
	d->name = name != NULL ? need(strdup(name)) : NULL;
	return g.ndir++;
}

static void
hash_dir(uint32_t i)
{
	uint32_t *h = &g.hash[hash(g.dir[i].ino)];

	g.dir[i].chain = *h;
	*h = i;
}

/* Put a directory without a place to the lost ones */
static void
set_lost(uint32_t i)
{
	struct dir *d = &g.dir[i];
	char name[24];

	snprintf(name, sizeof(name), "#%u", d->ino);
	free(d->name);
	d->name = need(strdup(name));
	d->up = LOST;
	d->depth = 2;
}

static void
report_lost(uint32_t i, const char *why)
{
	const struct dir *d = &g.dir[i];

	/* A name that is not possible has been reported */
	if (d->name != NULL && g.nonly == 0)
		bad(d->name, "%s, look for #%u in lost+found", why, d->ino);
	set_lost(i);
}

/* Find the place of directory i and of those that it is in */
static void
plan_dir(uint32_t i)
{
	uint32_t way[MAX_DEPTH], n = 0, up;
	struct dir *d;

	for (;;) {
		d = &g.dir[i];
		if (i == TOP || i == LOST || d->up != NONE)
			break;
		way[n++] = i;
		up = find_dir(d->parent);
		/* Nothing is below itself */
		if (d->name == NULL || up == NONE || d->state == D_BUSY ||
		    n == MAX_DEPTH) {
			report_lost(i, up == NONE ? "its directory is not in "
			    "the backup" : n == MAX_DEPTH ? "it is too deep" :
			    "it is below itself");
			break;
		}
		d->state = D_BUSY;
		i = up;
	}
	while (n > 0) {
		i = way[--n];
		d = &g.dir[i];
		d->state = D_NEW;
		if (d->up != NONE)
			continue;
		d->up = find_dir(d->parent);
		d->depth = g.dir[d->up].depth + 1U;
		if (d->depth > MAX_DEPTH)
			report_lost(i, "it is too deep");
	}
}

/* The path of a name in directory i, or of the directory if it is NULL */
static const char *
path_of(uint32_t i, const char *name)
{
	const char *part = name;
	size_t len = 1, n;
	char *p, end = '\0';
	uint32_t k;

	for (k = i; k != TOP; k = g.dir[k].up)
		len += strlen(g.dir[k].name) + 1U;
	len += name != NULL ? strlen(name) + 1U : 0;	/* and the 0 */
	if (len > g.path_alloc) {
		g.path_alloc = len * 2U;
		g.path = need(realloc(g.path, g.path_alloc));
	}
	if (len == 1)
		return strcpy(g.path, ".");
	p = g.path + len - 1U;
	k = i;
	for (;;) {
		if (part == NULL) {
			part = g.dir[k].name;
			k = g.dir[k].up;
		}
		n = strlen(part);
		*--p = end;
		end = '/';
		p -= n;
		memcpy(p, part, n);
		part = NULL;
		if (k == TOP)
			break;
	}
	return p;
}

static bool
wanted(const char *path)
{
	bool yes = g.nonly == 0;
	size_t n;
	int i;

	for (i = 0; i < g.nonly; i++) {
		n = strlen(g.only[i]);
		if (strcmp(g.only[i], ".") == 0 ||
		    (strncmp(path, g.only[i], n) == 0 &&
		    (path[n] == '\0' || path[n] == '/'))) {
			g.found[i] = true;
			yes = true;
		}
	}
	return yes;
}

/* Open a directory that was made.  The descriptor stays open for the next */
static int
open_dir(uint32_t i)
{
	uint32_t way[MAX_DEPTH + 2U], n = 0, k;
	int fd, next;

	if (g.fd >= 0 && g.cur == i)
		return g.fd;
	if (g.fd >= 0)
		close(g.fd);
	g.fd = -1;
	for (k = i; k != TOP; k = g.dir[k].up)
		way[n++] = k;
	fd = dup(g.top);
	while (n > 0 && fd >= 0) {
		next = openat(fd, g.dir[way[--n]].name,
		    O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
		close(fd);
		fd = next;
	}
	g.fd = fd;
	g.cur = i;
	return fd;
}

/* The directory lost+found in the target, or another name if it is there */
static int
make_lost(void)
{
	char name[24];
	int fd = open_dir(TOP), i;

	if (fd < 0)
		return -1;
	for (i = 0; i < 100; i++) {
		snprintf(name, sizeof(name), i == 0 ? "lost+found" :
		    "lost+found.%d", i);
		if (mkdirat(fd, name, 0700) == 0) {
			free(g.dir[LOST].name);
			g.dir[LOST].name = need(strdup(name));
			return 0;
		}
		if (errno != EEXIST)
			return -1;
	}
	return -1;
}

/* Make directory i and those that it is in.  Returns it opened, or -1 */
static int
make_dir(uint32_t i)
{
	uint32_t way[MAX_DEPTH + 2U], n, k;
	int fd, rc;

again:
	n = 0;
	for (k = i; k != TOP && g.dir[k].state != D_MADE; k = g.dir[k].up) {
		if (g.dir[k].state == D_FAILED) {
			errno = ENOENT;
			return -1;
		}
		way[n++] = k;
	}
	while (n > 0) {
		k = way[--n];
		if (k == LOST) {
			rc = make_lost();
		} else {
			fd = open_dir(g.dir[k].up);
			rc = fd < 0 ? -1 : mkdirat(fd, g.dir[k].name, 0700);
			if (rc != 0 && errno == EEXIST &&
			    g.dir[k].up != LOST) {
				bad(path_of(k, NULL), "there is something "
				    "else with this name");
				set_lost(k);
				goto again;
			}
		}
		if (rc != 0) {
			bad(path_of(k, NULL), "directory not made: %s",
			    strerror(errno));
			g.dir[k].state = D_FAILED;
			return -1;
		}
		g.dir[k].state = D_MADE;
		g.made[g.nmade++] = k;
	}
	return open_dir(i);
}

/* All directories are known: empty ones do not come again */
static void
plan(void)
{
	uint32_t i;

	if (g.planned)
		return;
	g.planned = true;
	for (i = LOST + 1U; i < g.ndir; i++)
		plan_dir(i);
	for (i = LOST + 1U; i < g.ndir && g.extract; i++) {
		if (wanted(path_of(i, NULL)))
			(void)make_dir(i);
	}
}

/* ---- Attributes -------------------------------------------------------- */

static void
set_prop(int fd, const char *name, const uint8_t *value, size_t len)
{
#ifdef __linux__
	char full[sizeof(PROP_PREFIX) + ADVFS_VD_NAME_MAX];

	snprintf(full, sizeof(full), "%s%s", PROP_PREFIX, name);
	if (fd < 0 || fsetxattr(fd, full, value, len, 0) != 0)
		g.pl_fail++;
#else
	(void)fd;
	(void)name;
	(void)value;
	(void)len;
	g.pl_fail++;
#endif
}

/* fd, or name in dfd if it is -1.  What the mode says about the type is from
 * the backup: is_dir tells what was made. */
static void
set_attr(const char *path, const advfs_vd_stat_t *st, bool is_dir, int fd,
    int dfd, const char *name)
{
	struct timespec ts[2];
	mode_t mode;
	int rc = 0;

	if (g.pl_fail > 0)
		bad(path, "%u extended attributes not set", g.pl_fail);
	g.pl_fail = 0;
	if (g.acl)
		g.nacl++;
	g.acl = false;
	if (g.is_root) {
		/* -1 would leave it with root */
		errno = EINVAL;
		rc = -1;
		if (st->uid != UINT32_MAX && st->gid != UINT32_MAX)
			rc = fd >= 0 ? fchown(fd, st->uid, st->gid) :
			    fchownat(dfd, name, st->uid, st->gid,
			    AT_SYMLINK_NOFOLLOW);
		if (rc != 0)
			bad(path, "owner not set: %s", strerror(errno));
	}
	if (fd >= 0 && !is_dir && (st->mode & 06000U))
		g.nset++;
	/* Set-gid on a directory only passes on its group.  The sticky bit of
	 * a file says nothing today, and only root can set it on NetBSD. */
	mode = st->mode & (!is_dir ? 0777U : rc == 0 ? 03777U : 01777U);
	rc = fd >= 0 ? fchmod(fd, mode) : 0;
	if (rc != 0 && errno == EPERM && (mode & S_ISGID))
		rc = fchmod(fd, mode & ~(mode_t)S_ISGID);
	if (rc != 0)
		bad(path, "mode not set: %s", strerror(errno));
	ts[0].tv_sec = st->atime;
	ts[0].tv_nsec = st->uatime >= 0 && st->uatime < 1000000 ?
	    st->uatime * 1000L : 0;
	ts[1].tv_sec = st->mtime;
	ts[1].tv_nsec = st->umtime >= 0 && st->umtime < 1000000 ?
	    st->umtime * 1000L : 0;
	rc = fd >= 0 ? futimens(fd, ts) :
	    utimensat(dfd, name, ts, AT_SYMLINK_NOFOLLOW);
	if (rc != 0)
		bad(path, "times not set: %s", strerror(errno));
}

/* The last ones first, so that they can still be entered.  A directory of the
 * caller stays as it was. */
static void
finish_dirs(mode_t mode)
{
	uint32_t n, i;
	int fd;

	g.made[g.nmade] = TOP;
	for (n = 0; n <= g.nmade; n++) {
		i = n < g.nmade ? g.made[g.nmade - 1U - n] : TOP;
		if (!g.dir[i].has_attr || (i == TOP && !g.made_top)) {
			if (i == TOP && fchmod(g.top, mode) != 0)
				bad(".", "mode not set: %s", strerror(errno));
			continue;
		}
		fd = open_dir(i);
		if (fd < 0) {
			bad(path_of(i, NULL), "attributes not set: %s",
			    strerror(errno));
			continue;
		}
		g.pl_fail = g.dir[i].pl_fail;
		g.acl = g.dir[i].acl;
		set_attr(path_of(i, NULL), &g.dir[i].st, true, fd, -1, NULL);
	}
}

/* ---- What the backup has ----------------------------------------------- */

static void
mode_str(uint32_t mode, char *s)
{
	static const char bits[] = "rwxrwxrwx";
	uint32_t i;

	switch (mode & S_IFMT) {
	case S_IFDIR: s[0] = 'd'; break;
	case S_IFLNK: s[0] = 'l'; break;
	case S_IFCHR: s[0] = 'c'; break;
	case S_IFBLK: s[0] = 'b'; break;
	case S_IFIFO: s[0] = 'p'; break;
	case S_IFSOCK: s[0] = 's'; break;
	default: s[0] = '-'; break;
	}
	for (i = 0; i < 9U; i++)
		s[i + 1U] = mode & (0400U >> i) ? bits[i] : '-';
	if (mode & 04000U)
		s[3] = mode & 0100U ? 's' : 'S';
	if (mode & 02000U)
		s[6] = mode & 0010U ? 's' : 'S';
	if (mode & 01000U)
		s[9] = mode & 0001U ? 't' : 'T';
	s[10] = '\0';
}

static void
print_time(int32_t t)
{
	const time_t tt = t;
	struct tm tm;
	char buf[32];

	if (gmtime_r(&tt, &tm) != NULL &&
	    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm) > 0)
		fputs(buf, stdout);
}

static void
list(const advfs_vd_event_t *ev, const char *path)
{
	char mode[12];

	if (g.verbose && !g.extract) {
		mode_str(ev->st.mode, mode);
		printf("%s %3u %5u %5u %12lld ", mode, ev->st.nlink,
		    ev->st.uid, ev->st.gid, (long long)ev->st.size);
		print_time(ev->st.mtime);
		putchar(' ');
	}
	print_path(stdout, path);
	if (g.verbose && ev->kind == ADVFS_VD_SYMLINK) {
		fputs(" -> ", stdout);
		print_path(stdout, ev->target);
	}
	putchar('\n');
}

static void
list_dir(uint32_t i)
{
	advfs_vd_event_t ev;

	g.dir[i].listed = true;
	if (g.extract && !g.verbose)
		return;
	memset(&ev, 0, sizeof(ev));
	ev.kind = ADVFS_VD_DIR;
	ev.st = g.dir[i].st;
	list(&ev, path_of(i, NULL));
}

/* Directories whose attributes did not come again before their files */
static void
list_dirs(void)
{
	uint32_t i;

	for (i = 0; i < g.ndir; i++) {
		if (i != LOST && !g.dir[i].listed &&
		    (i != TOP || g.have_top) && wanted(path_of(i, NULL)))
			list_dir(i);
	}
}

static void
got_dir(const advfs_vd_event_t *ev)
{
	const bool top = ev->name != NULL && strcmp(ev->name, ".") == 0;
	uint32_t i = find_dir(ev->st.ino);

	if (i == NONE && !(top && g.have_top)) {
		if (top) {
			i = TOP;
			g.dir[TOP].ino = ev->st.ino;
			g.have_top = true;
		} else {
			i = add_dir(ev->st.ino, ev->parent, ev->name);
		}
		hash_dir(i);
		/* Too late, as in a damaged backup */
		if (g.planned && i != TOP)
			plan_dir(i);
	} else if (ev->kind == ADVFS_VD_DIR || i == NONE) {
		fprintf(stderr, "Directory %u is there twice.\n", ev->st.ino);
		g.nbad++;
		return;
	}
	g.dir[i].st = ev->st;
	g.dir[i].has_attr = true;
	if (ev->kind == ADVFS_VD_DIR_ATTR && wanted(path_of(i, NULL))) {
		if (!g.dir[i].listed)
			list_dir(i);
		if (g.extract && make_dir(i) >= 0)
			g.prop_dir = i;
	} else if (g.planned && g.extract && i != TOP &&
	    wanted(path_of(i, NULL))) {
		(void)make_dir(i);
	}
}

static struct first **
first_of(uint32_t ino)
{
	struct first **f;

	for (f = &g.first[hash(ino)]; *f != NULL; f = &(*f)->next) {
		if ((*f)->ino == ino)
			break;
	}
	return f;
}

/* Create one thing with this name.  -1: errno */
static int
create(const advfs_vd_event_t *ev, uint32_t i, const char *name)
{
	const int dfd = make_dir(i);
	const struct first *f;
	int fd, from;

	if (dfd < 0)
		return -1;
	switch (ev->kind) {
	case ADVFS_VD_FILE:
		g.out = openat(dfd, name, O_RDWR | O_CREAT | O_EXCL |
		    O_NOFOLLOW, 0600);
		return g.out < 0 ? -1 : 0;
	case ADVFS_VD_SYMLINK:
		return symlinkat(ev->target, dfd, name);
	default:
		break;
	}
	f = *first_of(ev->st.ino);
	from = dup(dfd);
	fd = from < 0 ? -1 : open_dir(f->dir);
	if (fd < 0) {
		if (from >= 0)
			close(from);
		return -1;
	}
	fd = linkat(fd, f->name, from, name, 0);
	close(from);
	return fd;
}

static void
got_file(const advfs_vd_event_t *ev)
{
	uint32_t i = find_dir(ev->parent);
	const char *name = ev->name, *path;
	struct first *f, **ff;
	char lost[24];
	int rc;

	g.end = 0;
	snprintf(lost, sizeof(lost), "#%u", ev->st.ino);
	if (i == NONE || name == NULL) {
		if (name != NULL && g.nonly == 0)
			bad(name, "its directory is not in the backup, look "
			    "for %s in lost+found", lost);
		i = LOST;
		name = lost;
	}
	path = path_of(i, name);
	if (!wanted(path))
		return;
	if (!g.extract || g.verbose)
		list(ev, path);
	g.prop_file = ev->st.ino;
	g.prop_link = ev->kind == ADVFS_VD_SYMLINK;
	if (g.extract && ev->kind == ADVFS_VD_DEV) {
		g.ndev++;
		return;
	}
	g.nfile++;
	if (!g.extract)
		return;
	if (ev->kind == ADVFS_VD_LINK && *first_of(ev->st.ino) == NULL) {
		bad(path, "this is another name of a file that was not "
		    "copied:");
		fputs("    ", stderr);
		i = find_dir(ev->first_parent);
		print_path(stderr, i == NONE || ev->first_name == NULL ?
		    lost : path_of(i, ev->first_name));
		fputc('\n', stderr);
		g.nfile--;
		return;
	}
	rc = create(ev, i, name);
	if (rc != 0 && errno == EEXIST && i != LOST) {
		bad(path_of(i, name), "there is something else with this "
		    "name, look for %s in lost+found", lost);
		i = LOST;
		name = lost;
		rc = create(ev, i, name);
	}
	if (rc != 0) {
		bad(path_of(i, name), "not created: %s", strerror(errno));
		g.nfile--;
		return;
	}
	if (ev->kind == ADVFS_VD_SYMLINK)
		set_attr(path_of(i, name), &ev->st, false, -1, open_dir(i),
		    name);
	ff = first_of(ev->st.ino);
	if (ev->kind != ADVFS_VD_LINK && *ff == NULL) {
		/* For its other names, and for messages */
		f = need(malloc(sizeof(*f) + strlen(name) + 1U));
		f->next = NULL;
		f->ino = ev->st.ino;
		f->dir = i;
		strcpy(f->name, name);
		*ff = f;
	}
}

static const char *
last_path(uint32_t ino)
{
	const struct first *f = *first_of(ino);

	return f != NULL ? path_of(f->dir, f->name) : "file";
}

static int
got_data(const advfs_vd_event_t *ev)
{
	size_t done = 0;
	ssize_t n;
	bool stop;

	while (g.out >= 0 && done < ev->len) {
		n = pwrite(g.out, ev->data + done, ev->len - done,
		    (off_t)(ev->off + (int64_t)done));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			if (n == 0)
				errno = ENOSPC;
			bad(last_path(g.prop_file), "not complete: %s",
			    strerror(errno));
			g.nfile--;
			/* No other file would do better */
			stop = errno != EFBIG && errno != EINVAL;
			close(g.out);
			g.out = -1;
			if (stop)
				return 1;
			break;
		}
		done += (size_t)n;
	}
	if (ev->off + (int64_t)ev->len > g.end)
		g.end = ev->off + (int64_t)ev->len;
	return 0;
}

static void
end_file(const advfs_vd_event_t *ev)
{
	const int64_t size = ev->keep >= 0 ? ev->keep :
	    ev->st.size > g.end ? ev->st.size : g.end;
	const char *path = g.extract ? last_path(ev->st.ino) : NULL;
	char ino[24];

	if (g.prop_file != ev->st.ino)
		return;			/* not wanted */
	if (path == NULL) {
		snprintf(ino, sizeof(ino), "inode %u", ev->st.ino);
		path = ino;
	}
	if (ev->keep >= 0)
		bad(path, "only the first %lld of %lld bytes can be read",
		    (long long)ev->keep, (long long)ev->st.size);
	else if (ev->lost > 0)
		bad(path, "%llu bytes inside of it are lost, they are 0 now",
		    (unsigned long long)ev->lost);
	if (ev->keep < 0 && g.end > ev->st.size)
		bad(path, "it has %lld bytes, but its size is given as %lld",
		    (long long)g.end, (long long)ev->st.size);
	if (g.out < 0)
		return;
	if (ftruncate(g.out, (off_t)size) != 0)
		bad(path, "size not set: %s", strerror(errno));
	set_attr(path, &ev->st, false, g.out, -1, NULL);
	if (close(g.out) != 0)
		bad(path, "%s", strerror(errno));
	g.out = -1;
}

static void
got_prop(const advfs_vd_event_t *ev)
{
	const bool acl = strncmp(ev->name, "DEC_ACL", 7) == 0;
	const uint32_t before = g.pl_fail;

	if (!g.extract || (g.prop_dir == TOP && !g.made_top))
		return;
	if (g.prop_dir != NONE) {
		/* The other attributes have to wait until it has its files */
		set_prop(open_dir(g.prop_dir), ev->name, ev->data, ev->len);
		g.dir[g.prop_dir].pl_fail += g.pl_fail - before;
		g.dir[g.prop_dir].acl |= acl;
	} else if (g.out >= 0) {
		set_prop(g.out, ev->name, ev->data, ev->len);
		g.acl |= acl;
	} else if (g.prop_file != NONE && g.prop_link) {
		g.prop_link = false;	/* count it once */
		g.nlprop++;
	}
}

static int
event(const advfs_vd_event_t *ev, void *arg)
{
	(void)arg;
	switch (ev->kind) {
	case ADVFS_VD_PROP:
		got_prop(ev);
		return 0;
	case ADVFS_VD_DATA:
		return got_data(ev);
	case ADVFS_VD_FILE_END:
		end_file(ev);
		return 0;
	default:
		break;
	}
	g.prop_dir = NONE;
	g.prop_file = NONE;
	g.pl_fail = 0;
	g.acl = false;
	if (ev->kind != ADVFS_VD_DIR)
		plan();
	if (ev->kind == ADVFS_VD_DIR || ev->kind == ADVFS_VD_DIR_ATTR)
		got_dir(ev);
	else
		got_file(ev);
	return 0;
}

static int
info_event(const advfs_vd_event_t *ev, void *arg)
{
	uint64_t *n = arg;

	if (ev->kind == ADVFS_VD_DATA)
		n[ADVFS_VD_DATA] += ev->len;
	else
		n[ev->kind]++;
	return 0;
}

static int
info(advfs_vdump_t *vd)
{
	const advfs_vd_info_t *in = advfs_vdump_info(vd);
	uint64_t n[ADVFS_VD_FILE_END + 1];
	int rc;

	memset(n, 0, sizeof(n));
	rc = advfs_vdump_read(vd, info_event, n);
	fputs("Format version:   ", stdout);
	print_path(stdout, in->version);
	fputs("\nDirectory:        ", stdout);
	print_path(stdout, in->source);
	fputs("\nMade:             ", stdout);
	print_time((int32_t)in->date);
	printf(" UTC\nBlock size:       %u\nCompressed:       %s\n",
	    in->block_size, in->compressed ? "yes" : "no");
	if (in->xor_blocks > 0)
		printf("Spare blocks:     one for each %u\n", in->xor_blocks);
	else
		printf("Spare blocks:     none\n");
	printf("Blocks:           %llu, %llu lost, %llu restored\n",
	    (unsigned long long)in->nblocks, (unsigned long long)in->nlost,
	    (unsigned long long)in->nfixed);
	printf("Directories:      %llu\nFiles:            %llu, %llu bytes\n"
	    "Symbolic links:   %llu\nHard links:       %llu\n"
	    "Devices, pipes:   %llu\nQuota records:    %u\n",
	    (unsigned long long)n[ADVFS_VD_DIR],
	    (unsigned long long)n[ADVFS_VD_FILE],
	    (unsigned long long)n[ADVFS_VD_DATA],
	    (unsigned long long)n[ADVFS_VD_SYMLINK],
	    (unsigned long long)n[ADVFS_VD_LINK],
	    (unsigned long long)n[ADVFS_VD_DEV], in->nquota);
	return rc != 0 || in->nbad > 0;
}

static void
summary(const advfs_vd_info_t *in, int rc)
{
	int i;

	for (i = 0; i < g.nonly; i++) {
		if (!g.found[i])
			bad(g.only[i], "not in the backup");
	}
	if (in->nfixed > 0)
		fprintf(stderr, "%llu damaged blocks were restored.\n",
		    (unsigned long long)in->nfixed);
	if (g.extract) {
		if (g.ndev > 0)
			fprintf(stderr, "%u devices or pipes were left out.\n",
			    g.ndev);
		if (g.nset > 0)
			fprintf(stderr, "Set-id bits of %u files were left "
			    "out.\n", g.nset);
		if (g.nacl > 0)
			fprintf(stderr, "%u files or directories had an "
			    "access control list.  It is not in force, look "
			    "at " PROP_PREFIX "DEC_ACL*.\n", g.nacl);
		if (g.nlprop > 0)
			fprintf(stderr, "Extended attributes of %u symbolic "
			    "links were left out.\n", g.nlprop);
		if (in->nquota > 0)
			fprintf(stderr, "Quotas were left out.\n");
	}
	fprintf(stderr, "%u files %s, %u problems%s\n", g.nfile, g.extract ?
	    "copied" : "found", g.nbad + in->nbad, rc != 0 ?
	    ", stopped early" : "");
}

static int
usage(void)
{
	fprintf(stderr,
	    "usage: advfs-vrestore -I backup...\n"
	    "       advfs-vrestore -t [-v] [-i path]... backup...\n"
	    "       advfs-vrestore -x [-v] [-i path]... -C dir backup...\n");
	return 2;
}

/* a//b/, /a/b and ./a/b are a/b */
static char *
clean_path(char *s)
{
	char *in = s, *out = s;

	while (*in != '\0') {
		while (*in == '/' || (in[0] == '.' && (in[1] == '/' ||
		    in[1] == '\0')))
			in++;
		if (*in == '\0')
			break;
		if (out != s)
			*out++ = '/';
		while (*in != '\0' && *in != '/')
			*out++ = *in++;
	}
	if (out == s)
		*out++ = '.';
	*out = '\0';
	return s;
}

int
main(int argc, char **argv)
{
	const char *dir = NULL;
	struct sigaction ign;
	struct timespec now = { 0, 0 };
	advfs_vdump_t *vd;
	mode_t mode = 0;
	int c, cmd = 0, rc;
	uint32_t i;

	g.only = need(calloc((size_t)argc, sizeof(*g.only)));
	g.found = need(calloc((size_t)argc, sizeof(*g.found)));
	while ((c = getopt(argc, argv, "ItxvC:i:")) != -1) {
		switch (c) {
		case 'I':
		case 't':
		case 'x':
			if (cmd != 0)
				return usage();
			cmd = c;
			break;
		case 'v':
			g.verbose = true;
			break;
		case 'C':
			dir = optarg;
			break;
		case 'i':
			if (*optarg == '\0')
				return usage();
			g.only[g.nonly++] = clean_path(optarg);
			break;
		default:
			return usage();
		}
	}
	if (cmd == 0 || optind == argc || (cmd == 'x') != (dir != NULL) ||
	    (cmd == 'I' && (g.nonly > 0 || g.verbose)))
		return usage();

	vd = advfs_vdump_open(argv + optind, argc - optind, stderr);
	if (vd == NULL)
		return 2;
	if (cmd == 'I') {
		rc = info(vd);
		advfs_vdump_close(vd);
		return fflush(stdout) != 0 || ferror(stdout) ? 2 : rc;
	}

	g.extract = cmd == 'x';
	g.is_root = geteuid() == 0;
	g.fd = g.out = g.top = -1;
	(void)clock_gettime(CLOCK_REALTIME, &now);
	g.seed = ((uint32_t)now.tv_nsec ^ (uint32_t)now.tv_sec << 12 ^
	    (uint32_t)getpid() << 20) * 0x9e3779b1U | 1U;
	g.first = need(calloc(NHASH, sizeof(*g.first)));
	g.hash = need(malloc(NHASH * sizeof(*g.hash)));
	for (i = 0; i < NHASH; i++)
		g.hash[i] = NONE;
	(void)add_dir(0, 0, ".");
	(void)add_dir(0, 0, "lost+found");
	g.dir[LOST].up = TOP;
	g.dir[LOST].depth = 1;
	if (g.extract) {
		/* A file that is too large is an error like others */
		memset(&ign, 0, sizeof(ign));
		ign.sa_handler = SIG_IGN;
		sigemptyset(&ign.sa_mask);
		(void)sigaction(SIGXFSZ, &ign, NULL);
		g.top = advfs_target_open(dir, &mode, &g.made_top);
		if (g.top < 0)
			return 2;
	}
	rc = advfs_vdump_read(vd, event, NULL);
	if (g.out >= 0) {
		if (rc != 0) {
			bad(last_path(g.prop_file), "not complete");
			g.nfile--;
		}
		close(g.out);
	}
	plan();
	list_dirs();
	if (g.extract)
		finish_dirs(mode);
	if (fflush(stdout) != 0 || ferror(stdout)) {
		fprintf(stderr, "Not all names could be written: %s\n",
		    strerror(errno));
		g.nbad++;
	}
	summary(advfs_vdump_info(vd), rc);
	rc = rc != 0 || g.nbad + advfs_vdump_info(vd)->nbad > 0;
	advfs_vdump_close(vd);
	return rc;
}
