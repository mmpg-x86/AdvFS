/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_compare.c -- compare a copy of the files with the domain.
 * See advfs_compare.h.
 *
 * The walk goes through the names of the volume and of the copy side by side.
 * It only goes down where both have a directory, so it always ends, even if
 * the directories of the volume are a circle.
 */

#define _GNU_SOURCE		/* SEEK_DATA, O_NOATIME */
#define _NETBSD_SOURCE

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif

#include "advfs/ods_validate.h"
#include "advfs/advfs_errno.h"
#include "advfs_compare.h"
#include "advfs_props.h"
#include "advfs_t64.h"

#define MAX_DEPTH	514U	/* one open directory for each level */
#define NHASH		65536U
#define XATTR_MAX	65536U	/* a value, and the list of names */

#ifndef O_NOATIME
#define O_NOATIME	0
#endif

/* A file with all its names */
struct cm_file {
	struct cm_file	*next;
	uint32_t	 tag;
	uint32_t	 names;		/* on the volume and in the copy */
	uint32_t	 vnames;	/* on the volume */
	uint64_t	 nlink;		/* of the copy */
	uint32_t	 vlink;		/* what the volume says */
	ino_t		 ino;
	char		 name[];	/* the first one */
};

/* The names in a directory */
struct cm_ent {
	char		*name;
	advfs_tag_t	 tag;		/* only on the volume */
};

struct cm_list {
	struct cm_ent	*e;
	uint32_t	 n, alloc;
	bool		 nomem;
};

struct cm {
	const advfs_src_t *src;
	uint32_t	 flags;
	FILE		*log;
	dev_t		 dev;
	uint64_t	 bsize;		/* blocks of the copy */
	uint32_t	 nfiles;
	uint32_t	 ndiff;		/* differences */
	uint32_t	 nbad;		/* what cannot be compared */
	uint32_t	 nfilled;	/* files with fewer holes than before */
	uint32_t	 nacl;		/* files with an ACL of Tru64 */
	bool		 nomem;
	const char	*path[MAX_DEPTH];
	uint32_t	 depth;
	struct cm_file	**files;	/* NHASH lists */
	uint32_t	*gap;		/* sorted tags whose maps lack a part */
	uint32_t	 ngap, gap_alloc;
	uint8_t		*named;		/* a bit for each tag with a name */
	uint32_t	 ntags;
	uint8_t		 a[ADVFS_PGSZ + 1U], b[ADVFS_PGSZ + 1U];
	char		 xname[XATTR_MAX], xval[XATTR_MAX];
};

static void
print_path(struct cm *cm, const char *name)
{
	char nm[4U * ADVFS_DIR_MAX_NAME + 8U];
	uint32_t i;

	for (i = 0; i <= cm->depth; i++) {
		const char *p = i < cm->depth ? cm->path[i] : name;

		if (p == NULL)
			break;
		fprintf(cm->log, "/%s", advfs_name_str(p, (uint32_t)strlen(p),
		    nm, sizeof(nm)));
	}
	if (cm->depth == 0 && name == NULL)
		fputc('/', cm->log);
	fputs(": ", cm->log);
}

/* The copy is not the same.  name NULL: the current directory. */
static void __attribute__((format(printf, 3, 4)))
diff(struct cm *cm, const char *name, const char *fmt, ...)
{
	va_list ap;

	cm->ndiff++;
	print_path(cm, name);
	va_start(ap, fmt);
	vfprintf(cm->log, fmt, ap);
	va_end(ap);
	fputc('\n', cm->log);
}

/* Nobody knows whether it is */
static void __attribute__((format(printf, 3, 4)))
unknown(struct cm *cm, const char *name, const char *fmt, ...)
{
	va_list ap;

	cm->nbad++;
	print_path(cm, name);
	va_start(ap, fmt);
	vfprintf(cm->log, fmt, ap);
	va_end(ap);
	fputc('\n', cm->log);
}

/* ------------------------------------------------------------------ */
/* Names                                                              */
/* ------------------------------------------------------------------ */

static void
list_add(struct cm_list *l, const char *name, const advfs_tag_t *tag)
{
	struct cm_ent *e;
	uint32_t want;

	if (l->n == l->alloc) {
		want = l->alloc ? l->alloc * 2U : 64U;
		e = want > l->alloc ? realloc(l->e, want * sizeof(*e)) : NULL;
		if (e == NULL) {
			l->nomem = true;
			return;
		}
		l->e = e;
		l->alloc = want;
	}
	e = &l->e[l->n];
	memset(e, 0, sizeof(*e));
	e->name = strdup(name);
	if (e->name == NULL) {
		l->nomem = true;
		return;
	}
	if (tag != NULL)
		e->tag = *tag;
	l->n++;
}

static void
list_free(struct cm_list *l)
{
	uint32_t i;

	for (i = 0; i < l->n; i++)
		free(l->e[i].name);
	free(l->e);
	memset(l, 0, sizeof(*l));
}

static int
ent_cmp(const void *a, const void *b)
{
	return strcmp(((const struct cm_ent *)a)->name,
	    ((const struct cm_ent *)b)->name);
}

static int
src_name(const advfs_dirent_t *de, void *arg)
{
	struct cm_list *l = arg;

	if (strcmp(de->name, ".") != 0 && strcmp(de->name, "..") != 0)
		list_add(l, de->name, &de->tag);
	return l->nomem;
}

/* Reading must not change the times that are compared.  O_NOATIME is only for
 * the owner and root. */
static int
open_quiet(int dfd, const char *name, int flags)
{
	int fd;

	flags |= O_RDONLY | O_NOFOLLOW | O_CLOEXEC;
	fd = openat(dfd, name, flags | O_NOATIME);
	if (fd < 0 && errno == EPERM)
		fd = openat(dfd, name, flags);
	return fd;
}

/* Without O_NOATIME the times are set again after reading, if possible */
static void
quiet_again(int fd, const struct stat *st)
{
	struct timespec ts[2];

	if (O_NOATIME != 0)
		return;
	ts[0] = st->st_atim;
	ts[1] = st->st_mtim;
	(void)futimens(fd, ts);
}

/* The names in the open directory fd, which stays open.  -1: errno */
static int
list_dir(int fd, struct cm_list *l)
{
	struct dirent *de;
	struct stat st;
	int nfd, err;
	DIR *d;

	if (fstat(fd, &st) != 0)
		return -1;
	nfd = open_quiet(fd, ".", O_DIRECTORY);
	d = nfd < 0 ? NULL : fdopendir(nfd);
	if (d == NULL) {
		err = errno;
		if (nfd >= 0)
			close(nfd);
		errno = err;
		return -1;
	}
	while (errno = 0, (de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0)
			list_add(l, de->d_name, NULL);
	}
	err = errno;
	quiet_again(fd, &st);
	closedir(d);
	errno = err;
	return err != 0 ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Links                                                              */
/* ------------------------------------------------------------------ */

/*
 * Take down a name of a file.  True if the copy has the same file under
 * another name that was compared already.
 */
static bool
same_file(struct cm *cm, const advfs_file_t *f, const struct stat *st,
    const char *name)
{
	const uint32_t tag = f->tag.num;
	struct cm_file **head = &cm->files[tag % NHASH], *p;
	char nm[4U * ADVFS_DIR_MAX_NAME + 8U];
	size_t len = strlen(name);

	for (p = *head; p != NULL; p = p->next) {
		if (p->tag != tag)
			continue;
		p->vnames++;
		if (p->ino == st->st_ino) {
			p->names++;
			return true;
		}
		diff(cm, name, "a file of its own, not a link to the same file "
		    "as \"%s\"", advfs_name_str(p->name,
		    (uint32_t)strlen(p->name), nm, sizeof(nm)));
		return false;
	}
	p = malloc(sizeof(*p) + len + 1U);
	if (p == NULL) {
		cm->nomem = true;
		return false;
	}
	p->tag = tag;
	p->names = 1;
	p->vnames = 1;
	p->vlink = f->attr.nlink;
	p->nlink = st->st_nlink;
	p->ino = st->st_ino;
	memcpy(p->name, name, len + 1U);
	p->next = *head;
	*head = p;
	return false;
}

static int
file_cmp(const void *a, const void *b)
{
	const struct cm_file *x = *(struct cm_file *const *)a;
	const struct cm_file *y = *(struct cm_file *const *)b;

	return x->ino < y->ino ? -1 : x->ino > y->ino;
}

/* Two files must not have become one, and there must be no further links.  A
 * name that the volume has lost shows in its own number of links. */
static void
check_links(struct cm *cm)
{
	struct cm_file **all, *p;
	char a[4U * ADVFS_DIR_MAX_NAME + 8U], b[4U * ADVFS_DIR_MAX_NAME + 8U];
	size_t n = 0, i;
	uint32_t h;

	for (h = 0; h < NHASH; h++) {
		for (p = cm->files[h]; p != NULL; p = p->next)
			n++;
	}
	if (n == 0)
		return;
	all = calloc(n, sizeof(*all));
	if (all == NULL) {
		cm->nomem = true;
		return;
	}
	n = 0;
	for (h = 0; h < NHASH; h++) {
		for (p = cm->files[h]; p != NULL; p = p->next)
			all[n++] = p;
	}
	qsort(all, n, sizeof(*all), file_cmp);
	for (i = 0; i < n; i++) {
		p = all[i];
		(void)advfs_name_str(p->name, (uint32_t)strlen(p->name), a,
		    sizeof(a));
		if (i > 0 && all[i - 1U]->ino == p->ino) {
			cm->ndiff++;
			fprintf(cm->log, "\"%s\" (tag %u) and \"%s\" (tag %u) "
			    "are one file in the copy\n", a, p->tag,
			    advfs_name_str(all[i - 1U]->name,
			    (uint32_t)strlen(all[i - 1U]->name), b, sizeof(b)),
			    all[i - 1U]->tag);
		} else if (p->nlink != p->names) {
			cm->ndiff++;
			fprintf(cm->log, "\"%s\" (tag %u): %llu links in "
			    "place of %u\n", a, p->tag,
			    (unsigned long long)p->nlink, p->names);
		}
		if (p->vlink != p->vnames) {
			cm->nbad++;
			fprintf(cm->log, "\"%s\" (tag %u): the volume has %u "
			    "names for it, but says %u\n", a, p->tag,
			    p->vnames, p->vlink);
		}
	}
	free(all);
}

/* ------------------------------------------------------------------ */
/* Attributes                                                         */
/* ------------------------------------------------------------------ */

/* As exactly as the volumes of our format keep it */
static void
compare_time(struct cm *cm, const char *name, const char *what, int64_t sec,
    int32_t nsec, const struct timespec *ts)
{
	const int32_t usec = nsec / 1000;

	if ((int64_t)ts->tv_sec != sec || ts->tv_nsec / 1000L != usec)
		diff(cm, name, "%s time %lld.%06ld in place of %lld.%06d", what,
		    (long long)ts->tv_sec, ts->tv_nsec / 1000L,
		    (long long)sec, (int)usec);
}

static void
compare_attr(struct cm *cm, const advfs_attr_t *a, const struct stat *st,
    const char *name)
{
	const uint32_t type = a->mode & S_IFMT;
	/* On special files set-id bits mean nothing, and are not copied */
	const uint32_t bits = type == S_IFREG || type == S_IFDIR ? 07777U :
	    01777U;
	uint32_t want = a->mode & bits;
	dev_t dev;

	if (!(cm->flags & ADVFS_COPY_ALL))
		want &= type == S_IFDIR ? 03777U : 01777U;
	/* That of a symlink means nothing at all */
	if (type != S_IFLNK && (st->st_mode & bits) != want)
		diff(cm, name, "mode %04o in place of %04o",
		    (unsigned)(st->st_mode & bits), (unsigned)want);
	/* Reading the target of a symlink changes its access time */
	if (type != S_IFLNK)
		compare_time(cm, name, "access", a->atime, a->atime_ns,
		    &st->st_atim);
	compare_time(cm, name, "modification", a->mtime, a->mtime_ns,
	    &st->st_mtim);
	if (!(cm->flags & ADVFS_COPY_ALL))
		return;
	if (st->st_uid != a->uid || st->st_gid != a->gid)
		diff(cm, name, "owner %lu:%lu in place of %u:%u",
		    (unsigned long)st->st_uid, (unsigned long)st->st_gid,
		    a->uid, a->gid);
	if ((type == S_IFCHR || type == S_IFBLK) &&
	    (!advfs_copy_dev(cm->src, a->rdev, &dev) || dev != st->st_rdev))
		diff(cm, name, "another device than %x", a->rdev);
	if (a->flags != 0)
		diff(cm, name, "flags %x (chflags) are not compared", a->flags);
}

#ifdef __linux__
/* The extended attribute of path.  -1: errno */
static ssize_t
get_prop(struct cm *cm, const char *path, const char *prop)
{
	return lgetxattr(path, prop, cm->xval, sizeof(cm->xval));
}

/* What the system itself gives to a new file */
static bool
own_prop(const char *name)
{
	return strncmp(name, "security.", 9) == 0 &&
	    strcmp(name, "security.capability") != 0;
}

/* The copy is name in dfd, or dfd itself if name is NULL */
static void
compare_props(struct cm *cm, const advfs_file_t *f, int dfd, const char *name)
{
	char path[ADVFS_DIR_MAX_NAME + 48U], nm[4U * ADVFS_PL_NAME_MAX + 8U];
	const advfs_prop_t *e;
	const char *p;
	advfs_props_t pl;
	ssize_t n, len;
	uint32_t i, nbad = 0;
	bool t64_acl = false;
	int err;

	/* There is no other way to those of a symlink in an open directory */
	snprintf(path, sizeof(path), "/proc/self/fd/%d/%s", dfd,
	    name != NULL ? name : ".");
	if (cm->src->op->props(cm->src, f, &pl) != ADVFS_E_OK) {
		cm->nomem = true;
		return;
	}
	for (i = 0; i < pl.nprop; i++) {
		e = &pl.prop[i];
		if (e->bad != NULL)
			nbad++;
		if (e->bad != NULL || !advfs_copy_prop(e->name, cm->flags))
			continue;
		t64_acl = t64_acl || strncmp(e->name, ADVFS_T64_ACL,
		    sizeof(ADVFS_T64_ACL) - 1U) == 0;
		n = get_prop(cm, path, e->name);
		err = errno;
		(void)advfs_name_str(e->name, e->namelen, nm, sizeof(nm));
		if (n < 0)
			diff(cm, name, "extended attribute %s: %s", nm,
			    strerror(err));
		else if ((size_t)n != e->valuelen ||
		    memcmp(cm->xval, e->value, e->valuelen) != 0)
			diff(cm, name, "extended attribute %s has another "
			    "value", nm);
	}
	cm->nacl += t64_acl;
	if (nbad > 0 || pl.old || pl.why != NULL)
		unknown(cm, name, "extended attributes cannot be read from the "
		    "volume");

	len = llistxattr(path, cm->xname, sizeof(cm->xname));
	if (len < 0 && errno != ENOTSUP)
		unknown(cm, name, "extended attributes: %s", strerror(errno));
	for (p = cm->xname; len > 0 && p < cm->xname + len;
	    p += strlen(p) + 1U) {
		if (own_prop(p))
			continue;
		for (i = 0; i < pl.nprop; i++) {
			e = &pl.prop[i];
			if (e->bad == NULL && strcmp(e->name, p) == 0 &&
			    advfs_copy_prop(p, cm->flags))
				break;
		}
		if (i == pl.nprop && !(nbad > 0 || pl.old || pl.why != NULL))
			diff(cm, name, "extended attribute %s is only in the "
			    "copy", advfs_name_str(p, (uint32_t)strlen(p),
			    nm, sizeof(nm)));
	}
	advfs_props_free(&pl);
}
#else
static void
compare_props(struct cm *cm, const advfs_file_t *f, int dfd, const char *name)
{
	advfs_props_t pl;

	(void)dfd;
	if (cm->src->op->props(cm->src, f, &pl) != ADVFS_E_OK) {
		cm->nomem = true;
		return;
	}
	if (pl.nprop > 0 || pl.old || pl.why != NULL)
		unknown(cm, name, "extended attributes are not compared here");
	advfs_props_free(&pl);
}
#endif

/* ------------------------------------------------------------------ */
/* Contents                                                           */
/* ------------------------------------------------------------------ */

/* Read len bytes of the copy to b; what is missing at the end is 0.  -1:
 * errno */
static int
read_copy(struct cm *cm, int fd, uint64_t pos, size_t len)
{
	size_t off;
	ssize_t n;

	memset(cm->b, 0, len);
	for (off = 0; off < len; off += (size_t)n) {
		n = pread(fd, cm->b + off, len - off, (off_t)(pos + off));
		if (n < 0 && errno == EINTR)
			n = 0;
		else if (n < 0)
			return -1;
		else if (n == 0)
			break;
	}
	return 0;
}

struct cm_data {
	uint64_t	 first;		/* byte that is not the same */
	uint64_t	 npages;	/* with such bytes */
	uint64_t	 lost;		/* pages that the volume cannot read */
	bool		 filled;	/* data in place of a hole */
	int		 err;		/* reading the copy failed */
};

/* len bytes at pos are in a and b */
static void
compare_page(struct cm *cm, struct cm_data *d, uint64_t pos, size_t len)
{
	size_t i;

	if (memcmp(cm->a, cm->b, len) == 0)
		return;
	for (i = 0; cm->a[i] == cm->b[i]; i++)
		;
	if (d->npages++ == 0 || pos + i < d->first)
		d->first = pos + i;
}

/* The volume has a hole from pos to end */
static void
compare_hole(struct cm *cm, struct cm_data *d, int fd, uint64_t pos,
    uint64_t end)
{
	const uint64_t from = (pos + cm->bsize - 1U) / cm->bsize * cm->bsize;
	const uint64_t to = end / cm->bsize * cm->bsize;
	size_t len;
#ifdef SEEK_DATA
	off_t next;
#endif

	memset(cm->a, 0, ADVFS_PGSZ);
	while (pos < end && d->err == 0) {
#ifdef SEEK_DATA
		next = lseek(fd, (off_t)pos, SEEK_DATA);
		if (next < 0 && errno == ENXIO)
			return;
		if (next > 0 && (uint64_t)next > pos)
			pos = (uint64_t)next;
		if (pos >= end)
			return;
#endif
		len = ADVFS_PGSZ - (size_t)(pos % ADVFS_PGSZ);
		if (len > end - pos)
			len = (size_t)(end - pos);
		/* A block that is only partly in the hole has to be there */
		if (pos < to && pos + len > from)
			d->filled = true;
		if (read_copy(cm, fd, pos, len) != 0)
			d->err = errno;
		else
			compare_page(cm, d, pos, len);
		pos += len;
	}
}

static void
compare_data(struct cm *cm, const advfs_file_t *f, int fd, uint64_t size,
    const char *name)
{
	struct cm_data d;
	uint64_t pos, next = 0;
	uint32_t r, i;
	size_t len;

	memset(&d, 0, sizeof(d));
	for (r = 0; r < f->map.nrun && d.err == 0; r++) {
		const advfs_run_t *x = &f->map.run[r];

		if (x->blk == ADVFS_XTNT_TERM)
			continue;
		pos = (uint64_t)x->page * ADVFS_PGSZ;
		if (pos >= size)
			continue;
		if (pos > next)
			compare_hole(cm, &d, fd, next, pos);
		for (i = 0; i < x->cnt && pos < size && d.err == 0;
		    i++, pos += ADVFS_PGSZ) {
			if (cm->src->op->read(cm->src, x, i, cm->a) !=
			    ADVFS_E_OK) {
				d.lost++;
				continue;
			}
			len = size - pos < ADVFS_PGSZ ? (size_t)(size - pos) :
			    ADVFS_PGSZ;
			if (read_copy(cm, fd, pos, len) != 0)
				d.err = errno;
			else
				compare_page(cm, &d, pos, len);
		}
		if (pos > next)
			next = pos;
	}
	if (next < size && d.err == 0)
		compare_hole(cm, &d, fd, next, size);

	if (d.npages > 0)
		diff(cm, name, "%llu pages with other data, the first at byte "
		    "%llu", (unsigned long long)d.npages,
		    (unsigned long long)d.first);
	if (d.err != 0)
		unknown(cm, name, "the copy cannot be read: %s",
		    strerror(d.err));
	if (d.lost > 0)
		unknown(cm, name, "%llu pages cannot be read from the volume",
		    (unsigned long long)d.lost);
	if (d.filled)
		cm->nfilled++;
}

static void
compare_regular(struct cm *cm, const advfs_file_t *f, int dfd,
    const struct stat *st, const char *name)
{
	const uint64_t size = f->attr.size >= 0 ? (uint64_t)f->attr.size :
	    (uint64_t)f->map.npages * ADVFS_PGSZ;
	int fd;

	if (f->attr.size < 0)
		unknown(cm, name, "the size is lost on the volume");
	if ((uint64_t)st->st_size != size) {
		diff(cm, name, "%lld bytes in place of %llu",
		    (long long)st->st_size, (unsigned long long)size);
		return;
	}
	fd = open_quiet(dfd, name, O_NONBLOCK);
	if (fd < 0) {
		unknown(cm, name, "the copy cannot be read: %s",
		    strerror(errno));
		return;
	}
#ifdef POSIX_FADV_DONTNEED
	/* What is on the disk counts, and not what the system still has in
	 * memory.  That only works for data that was written there. */
	(void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
#endif
	compare_data(cm, f, fd, size, name);
	quiet_again(fd, st);
	close(fd);
}

static void
compare_symlink(struct cm *cm, const advfs_file_t *f, int dfd,
    const char *name)
{
	ssize_t n;

	memset(cm->a, 0, sizeof(cm->a));
	if (cm->src->op->symlink(cm->src, f, (char *)cm->a) != ADVFS_E_OK ||
	    f->attr.size <= 0 || f->attr.size >= ADVFS_PGSZ) {
		unknown(cm, name, "the target of the link is lost on the "
		    "volume");
		return;
	}
	n = readlinkat(dfd, name, (char *)cm->b, sizeof(cm->b));
	if (n < 0)
		unknown(cm, name, "%s", strerror(errno));
	else if (n != f->attr.size ||
	    memcmp(cm->a, cm->b, (size_t)n) != 0)
		diff(cm, name, "a link to something else");
}

/* ------------------------------------------------------------------ */
/* The tree                                                           */
/* ------------------------------------------------------------------ */

static void compare_dir(struct cm *cm, const advfs_file_t *dir, int fd);

static int
tag_cmp(const void *a, const void *b)
{
	const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

	return x < y ? -1 : x > y;
}

/* What the volume lacks of an open file */
static void
check_map(struct cm *cm, const advfs_file_t *f, const char *name)
{
	if (f->map.err != ADVFS_MAP_OK)
		unknown(cm, name, "the file %s on the volume", f->map.why);
	if (f->map.guess)
		unknown(cm, name, "the header of its extent map is damaged on "
		    "the volume");
	if (cm->ngap > 0 && bsearch(&f->tag.num, cm->gap, cm->ngap,
	    sizeof(*cm->gap), tag_cmp) != NULL)
		unknown(cm, name, "its extent map on the volume leaves out a "
		    "part");
}

static const char *
type_name(uint32_t mode)
{
	switch (mode & S_IFMT) {
	case S_IFREG:	return "file";
	case S_IFDIR:	return "directory";
	case S_IFLNK:	return "symbolic link";
	case S_IFIFO:	return "FIFO";
	case S_IFSOCK:	return "socket";
	case S_IFCHR:	return "character device";
	case S_IFBLK:	return "block device";
	default:	return "unknown type";
	}
}

/* An open file of the volume, and name in dfd, which exists */
static void
compare_file(struct cm *cm, const advfs_file_t *f, int dfd,
    const struct stat *st, const char *name)
{
	const uint32_t type = f->attr.mode & S_IFMT;
	int fd;

	if (type != (st->st_mode & S_IFMT)) {
		diff(cm, name, "a %s in place of a %s", type_name(st->st_mode),
		    type_name(type));
		return;
	}
	if (type != S_IFDIR && same_file(cm, f, st, name))
		return;
	cm->nfiles += type != S_IFDIR;
	/* The copy did not get them then */
	if (!f->map.guess || type == S_IFDIR) {
		compare_attr(cm, &f->attr, st, name);
		compare_props(cm, f, dfd, name);
	}
	check_map(cm, f, name);
	if (type == S_IFREG) {
		compare_regular(cm, f, dfd, st, name);
	} else if (type == S_IFLNK) {
		compare_symlink(cm, f, dfd, name);
	} else if (type == S_IFDIR) {
		if (cm->depth + 1U >= MAX_DEPTH) {
			unknown(cm, name, "too deep");
			return;
		}
		fd = open_quiet(dfd, name, O_DIRECTORY);
		if (fd < 0) {
			unknown(cm, name, "%s", strerror(errno));
			return;
		}
		cm->path[cm->depth++] = name;
		compare_dir(cm, f, fd);
		cm->depth--;
		close(fd);
	}
}

/* A name of the volume; the copy may not have it */
static void
compare_entry(struct cm *cm, const struct cm_ent *e, int dfd, bool there)
{
	advfs_file_t f;
	struct stat st;

	if (e->tag.num < cm->ntags)
		cm->named[e->tag.num / 8U] |= (uint8_t)(1U << e->tag.num % 8U);
	if (cm->src->op->open(cm->src, e->tag.num, &f) != ADVFS_E_OK) {
		unknown(cm, e->name, "the file is lost on the volume");
		return;
	}
	if (f.tag.seq != e->tag.seq)
		unknown(cm, e->name, "the file is lost on the volume");
	else if (!there)
		diff(cm, e->name, "missing in the copy");
	else if (!f.has_attr)
		unknown(cm, e->name, "the attributes are lost on the volume");
	else if (fstatat(dfd, e->name, &st, AT_SYMLINK_NOFOLLOW) != 0)
		unknown(cm, e->name, "%s", strerror(errno));
	else if (st.st_dev != cm->dev)
		diff(cm, e->name, "another file system is mounted there");
	else
		compare_file(cm, &f, dfd, &st, e->name);
	advfs_file_close(&f);
}

/* A name that only the copy has */
static void
only_copy(struct cm *cm, int dfd, const char *name)
{
	struct cm_list l;
	uint32_t n;
	int fd;

	/* Files without a name on the volume went there */
	if (cm->depth == 0 && strncmp(name, "lost+found", 10) == 0 &&
	    (fd = open_quiet(dfd, name, O_DIRECTORY)) >= 0) {
		memset(&l, 0, sizeof(l));
		if (list_dir(fd, &l) != 0)
			unknown(cm, name, "%s", strerror(errno));
		else if (l.n > 0)
			unknown(cm, name, "%u files that have no name on the "
			    "volume", l.n);
		cm->nomem |= l.nomem;
		n = l.n;
		list_free(&l);
		close(fd);
		/* mkfs of other file systems makes an empty one */
		if (n > 0 || strcmp(name, "lost+found") == 0)
			return;
	}
	diff(cm, name, "only in the copy");
}

/* The names in a directory, and all that is below them */
static void
compare_dir(struct cm *cm, const advfs_file_t *dir, int fd)
{
	struct cm_list s, c;
	uint32_t i = 0, k = 0, nbad = 0;
	int cmp;

	memset(&s, 0, sizeof(s));
	memset(&c, 0, sizeof(c));
	(void)cm->src->op->walk(cm->src, dir, src_name, &s, &nbad);
	if (nbad > 0)
		unknown(cm, NULL, "%u damaged entries on the volume", nbad);
	if (list_dir(fd, &c) != 0) {
		unknown(cm, NULL, "%s", strerror(errno));
		goto out;
	}
	if (s.nomem || c.nomem) {
		cm->nomem = true;
		goto out;
	}
	if (s.n > 0)
		qsort(s.e, s.n, sizeof(*s.e), ent_cmp);
	if (c.n > 0)
		qsort(c.e, c.n, sizeof(*c.e), ent_cmp);
	while ((i < s.n || k < c.n) && !cm->nomem) {
		cmp = i == s.n ? 1 : k == c.n ? -1 :
		    strcmp(s.e[i].name, c.e[k].name);
		if (i > 0 && i < s.n &&
		    strcmp(s.e[i].name, s.e[i - 1U].name) == 0) {
			unknown(cm, s.e[i].name, "the volume has this name "
			    "twice");
			i++;
		} else if (cmp > 0) {
			only_copy(cm, fd, c.e[k++].name);
		} else {
			compare_entry(cm, &s.e[i++], fd, cmp == 0);
			k += cmp == 0;
		}
	}
out:
	list_free(&s);
	list_free(&c);
}

static void
add_gap(void *arg, uint32_t tag)
{
	struct cm *cm = arg;
	uint32_t *p, want;

	if (cm->ngap == cm->gap_alloc) {
		want = cm->gap_alloc ? cm->gap_alloc * 2U : 64U;
		p = realloc(cm->gap, want * sizeof(*p));
		if (p == NULL) {
			cm->nomem = true;
			return;
		}
		cm->gap = p;
		cm->gap_alloc = want;
	}
	cm->gap[cm->ngap++] = tag;
}

/* Files of the volume that no directory leads to */
static void
check_unnamed(struct cm *cm)
{
	advfs_tdir_pg_t td;
	advfs_file_t f;
	char name[16];
	uint32_t pg, i, num;
	int rc;

	for (pg = 0; pg < cm->src->td_pages; pg++) {
		if (cm->src->op->tag_page(cm->src, pg, &td) != ADVFS_E_OK ||
		    advfs_tdir_pg_hdr_validate(&td.tpPgHdr) != ADVFS_E_OK) {
			cm->nbad++;
			fprintf(cm->log, "Tag directory page %u is damaged: "
			    "files can be missing.\n", pg);
			continue;
		}
		for (i = pg > 0 && cm->src->op->first_slot ? 0U : 1U;
		    i < ADVFS_TD_TAGS_PG; i++) {
			num = pg * ADVFS_TD_TAGS_PG + i;
			if (num <= ADVFS_TAG_ROOT ||
			    !(ADVFS_R16(td.tMapA[i].u.inuse.seqNo) &
			    ADVFS_TD_IN_USE) ||
			    (cm->named[num / 8U] & 1U << num % 8U))
				continue;
			rc = cm->src->op->open(cm->src, num, &f);
			snprintf(name, sizeof(name), "#%u", num);
			if (rc == ADVFS_E_OK) {
				if (!f.has_attr ||
				    !advfs_attr_deleted(&f.attr))
					unknown(cm, name, "a file without a "
					    "name on the volume");
				advfs_file_close(&f);
			} else if (rc != ADVFS_E_NOENT) {
				unknown(cm, name, "a file without a name is "
				    "lost on the volume");
			}
		}
	}
}

static void
compare_root(struct cm *cm, int top)
{
	uint32_t nerr = 0, nlost = 0;
	advfs_file_t root;
	struct stat st;

	if (!cm->src->op->gaps(cm->src, add_gap, cm, &nerr, &nlost)) {
		cm->nbad++;
		fprintf(cm->log, "The mcells cannot be checked: parts of files "
		    "can be missing without a message.\n");
	}
	if (nerr > 0) {
		cm->nbad++;
		fprintf(cm->log, "fsck_advfs finds %u errors in the volume.  "
		    "Files that have no message here can have wrong contents "
		    "too.\n", nerr);
	}
	if (nlost > 0) {
		cm->nbad++;
		fprintf(cm->log, "%u areas of the volume are allocated, but no "
		    "file has them: files can lack a part.\n", nlost);
	}
	if (cm->ngap > 0)
		qsort(cm->gap, cm->ngap, sizeof(*cm->gap), tag_cmp);
	if (cm->src->op->open(cm->src, ADVFS_TAG_ROOT, &root) != ADVFS_E_OK) {
		unknown(cm, NULL, "the root directory is lost on the volume");
		return;
	}
	if (cm->flags & ADVFS_COPY_ALL) {
		if (!root.has_attr) {
			unknown(cm, NULL, "the attributes are lost on the "
			    "volume");
		} else if (fstat(top, &st) != 0) {
			unknown(cm, NULL, "%s", strerror(errno));
		} else {
			compare_attr(cm, &root.attr, &st, NULL);
			compare_props(cm, &root, top, NULL);
		}
	}
	check_map(cm, &root, NULL);
	compare_dir(cm, &root, top);
	advfs_file_close(&root);
	check_links(cm);
	if (!cm->nomem)
		check_unnamed(cm);
}

int
advfs_compare_fileset(const advfs_src_t *src, int top, uint32_t flags,
    FILE *log, advfs_compare_sum_t *sum)
{
	struct cm_file *p;
	struct statvfs vfs;
	struct stat st;
	struct rlimit lim;
	struct cm *cm;
	uint32_t h;
	bool raised;
	int rc = ADVFS_E_OK;

	if (fstat(top, &st) != 0 || fstatvfs(top, &vfs) != 0) {
		fprintf(stderr, "the copy cannot be read: %s\n",
		    strerror(errno));
		return ADVFS_E_IO;
	}
	cm = calloc(1, sizeof(*cm));
	if (cm != NULL)
		cm->files = calloc(NHASH, sizeof(*cm->files));
	if (cm == NULL || cm->files == NULL) {
		free(cm);
		fprintf(stderr, "not enough memory\n");
		return ADVFS_E_NOMEM;
	}
	cm->dev = st.st_dev;
	/* Holes are not smaller than that, whatever blocks the volume has */
	cm->bsize = vfs.f_bsize > 0 ? vfs.f_bsize : ADVFS_PGSZ;
	cm->flags = flags;
	cm->log = log;
	cm->src = src;
	cm->ntags = src->td_pages * ADVFS_TD_TAGS_PG;
	cm->named = calloc(1, cm->ntags / 8U + 1U);
	raised = advfs_raise_nofile(&lim);
	if (cm->named == NULL)
		cm->nomem = true;
	else
		compare_root(cm, top);
	if (raised)
		(void)setrlimit(RLIMIT_NOFILE, &lim);
	if (cm->nomem) {
		fprintf(stderr, "not enough memory\n");
		rc = ADVFS_E_NOMEM;
	}
	sum->nfiles += cm->nfiles;
	sum->ndiff += cm->ndiff;
	sum->nbad += cm->nbad;
	sum->nfilled += cm->nfilled;
	sum->nacl += cm->nacl;
	for (h = 0; h < NHASH; h++) {
		while ((p = cm->files[h]) != NULL) {
			cm->files[h] = p->next;
			free(p);
		}
	}
	free(cm->files);
	free(cm->gap);
	free(cm->named);
	free(cm);
	return rc;
}

int
advfs_compare_report(const advfs_compare_sum_t *sum, FILE *log)
{
	if (sum->nfilled > 0)
		fprintf(log, "note: %u files have fewer holes than on the "
		    "volume, and take more space\n", sum->nfilled);
	fprintf(log, "%u files compared, %u differences, %u things that cannot "
	    "be compared\n", sum->nfiles, sum->ndiff, sum->nbad);
	if (sum->nacl > 0)
		fprintf(log, "%u files or directories had an access control "
		    "list that is not in force\n", sum->nacl);
	return sum->ndiff + sum->nbad + sum->nacl > 0 ? ADVFS_E_CORRUPT : ADVFS_E_OK;
}

int
advfs_compare_open(const char *dir)
{
	return open_quiet(AT_FDCWD, dir, O_DIRECTORY);
}

int
advfs_compare(advfs_dom_t *dom, const char *dir, uint32_t flags, FILE *log)
{
	advfs_compare_sum_t sum = { 0, 0, 0, 0, 0 };
	advfs_src_t src;
	int top, rc;

	if (dom->nchanged > 0 || dom->savepoint)
		return ADVFS_E_IO;
	if (dom->tru64)
		return ADVFS_E_LEGACY_IMAGE;
	top = advfs_compare_open(dir);
	if (top < 0) {
		fprintf(stderr, "%s: %s\n", dir, strerror(errno));
		return ADVFS_E_IO;
	}
	sum.nbad = advfs_src_init(&src, dom, log);
	rc = advfs_compare_fileset(&src, top, flags, log, &sum);
	advfs_dom_discard(dom);
	advfs_dom_load(dom);
	close(top);
	return rc == ADVFS_E_OK ? advfs_compare_report(&sum, log) : rc;
}
