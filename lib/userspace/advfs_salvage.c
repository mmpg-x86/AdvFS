/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_salvage.c -- copy files out of an AdvFS domain.
 * See advfs_salvage.h.
 *
 * The names come from a volume that may be damaged or made up.  Everything
 * is created with O_EXCL and O_NOFOLLOW below an open directory, and names
 * with a slash never get here (advfs_dirent_decode), so nothing can end up
 * outside of the target directory.
 *
 * Directories stay closed to others until everything is copied.  Then they
 * get their owners, modes and attributes, the innermost first.  Until then
 * nobody can put something else in the way of a link to a file.
 */

#define _DEFAULT_SOURCE		/* mknodat() */
#define _NETBSD_SOURCE

#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif

#include "advfs/ods_validate.h"
#include "advfs/advfs_errno.h"
#include "advfs_check.h"
#include "advfs_jrnl.h"
#include "advfs_props.h"
#include "advfs_salvage.h"
#include "advfs_t64.h"

#define MAX_DEPTH	512U	/* one open directory for each level */
#define NHASH		65536U
#define TAG_PART	65536U
#define TAG_MAPS	(UINT32_MAX / (8U * TAG_PART) + 1U)

/*
 * copy_entry() calls itself for each level, and a level must not take more
 * than some 12 KiB of the stack.  So functions with a page stay on their own.
 */
#define NOINLINE	__attribute__((noinline))

/* A directory in the target; the first one is the target itself */
struct sv_dir {
	char		*name;
	uint32_t	 parent;	/* always smaller than its own index */
	advfs_cell_ref_t cell;		/* volume 0: made by salvage */
};

/* Where a file with several names went */
struct sv_name {
	struct sv_name	*next;
	uint32_t	 num;		/* tag */
	uint32_t	 dir;
	uint32_t	 names;		/* that were found */
	uint32_t	 nlink;		/* that the file says it has */
	char		 name[];
};

struct sv {
	const advfs_src_t *src;
	uint32_t	 flags;		/* ADVFS_COPY_* */
	FILE		*log;
	uint8_t		**seen;		/* tags that were copied */
	uint8_t		**told;		/* tags reported as lost */
	uint8_t		**used;		/* tags in use */
	uint8_t		**gap;		/* tags whose maps lack a part */
	uint32_t	 ntags;		/* in the tag directory */
	bool		 nomem;		/* for the four above */
	uint32_t	 nfiles, nbad;
	uint32_t	 npriv;		/* files that lost set-id bits */
	bool		 priv;		/* the current one did */
	bool		 no_acl;	/* it lost its ACL, or maybe */
	uint32_t	 nacl;		/* files with an ACL of Tru64 */
	uint64_t	 room;		/* KB that may still be copied */
	uint32_t	 depth;
	bool		 leak;		/* some blocks have lost their file */
	bool		 is_root;	/* may set owners */
	int		 top;		/* the target directory */
	struct sv_name	**names;	/* NHASH lists */
	struct sv_dir	*dir;
	uint32_t	 ndir, dir_alloc;
	uint32_t	 cur;		/* the directory that gets files */
	char		 lf[24];	/* name of lost+found in top */
	uint32_t	 lf_dir;
};

struct ent {
	int		 dfd;
	struct sv	*sv;
};

static const advfs_src_words_t own_words = {
	"tag", "pages", "BMT", "BMT page"
};

static int copy_entry(struct sv *sv, const advfs_file_t *f, int dfd,
    const char *name);
static bool is_dir(struct sv *sv, const advfs_file_t *f);

static const advfs_src_words_t *
words(const struct sv *sv)
{
	return sv->src->op->words != NULL ? sv->src->op->words : &own_words;
}

/* Whether num belongs to one file.  With our layout an mcell whose tag is not
 * in the tag directory can have the tag of another. */
static bool
one_tag(const struct sv *sv, uint32_t num)
{
	return sv->src->any_tag || num < sv->ntags;
}

/* A map has TAG_MAPS parts of TAG_PART bytes, made when they are needed */
static bool
tag_bit(struct sv *sv, uint8_t **map, uint32_t num, bool set)
{
	uint8_t **part = &map[num / (8U * TAG_PART)];
	const uint32_t at = num / 8U % TAG_PART;
	const uint8_t bit = (uint8_t)(1U << (num % 8U));
	bool was;

	if (!one_tag(sv, num) || (*part == NULL && !set))
		return false;
	if (*part == NULL && (*part = calloc(1, TAG_PART)) == NULL) {
		sv->nomem = true;
		return false;
	}
	was = (*part)[at] & bit;
	if (set)
		(*part)[at] |= bit;
	return was;
}

static void
tag_map_free(uint8_t **map)
{
	uint32_t i;

	for (i = 0; map != NULL && i < TAG_MAPS; i++)
		free(map[i]);
	free(map);
}

static bool
seen(struct sv *sv, uint32_t num, bool set)
{
	return tag_bit(sv, sv->seen, num, set);
}

static void __attribute__((format(printf, 4, 5)))
bad(struct sv *sv, const char *name, uint32_t tag, const char *fmt, ...)
{
	char nm[4U * ADVFS_DIR_MAX_NAME + 8U];
	int err = errno;	/* the caller can still look at it */
	va_list ap;

	sv->nbad++;
	fprintf(sv->log, "\"%s\" (%s %u): ",
	    advfs_name_str(name, (uint32_t)strlen(name), nm, sizeof(nm)),
	    words(sv)->num, tag);
	va_start(ap, fmt);
	vfprintf(sv->log, fmt, ap);
	va_end(ap);
	fputc('\n', sv->log);
	errno = err;
}

/* A size or a page that no file can have is the fault of the volume */
static int
write_error(void)
{
	return errno == EFBIG || errno == EINVAL ? ADVFS_E_CORRUPT :
	    ADVFS_E_IO;
}

/*
 * Copy the data of a file to fd, in place of what is there.  *lost gets the
 * pages that could not be read; they are left as holes.  ADVFS_E_CORRUPT: the
 * size in the attributes is not possible, the file ends behind its last block.
 */
static int NOINLINE
file_copy(struct sv *sv, const advfs_file_t *f, int fd, uint32_t *lost,
    uint32_t *behind)
{
	uint8_t buf[ADVFS_PGSZ];
	int64_t size, pos;
	uint32_t r, i;
	size_t len, off;
	ssize_t n;

	*lost = *behind = 0;
	size = f->has_attr && f->attr.size >= 0 ? f->attr.size :
	    (int64_t)f->map.npages * ADVFS_PGSZ;
	if (ftruncate(fd, 0) != 0)
		return ADVFS_E_IO;
	if (sv->src->op->copy != NULL)
		return sv->src->op->copy(sv->src, f, fd, lost, behind);
	for (r = 0; r < f->map.nrun; r++) {
		const advfs_run_t *x = &f->map.run[r];

		if (x->blk == ADVFS_XTNT_TERM)
			continue;
		for (i = 0; i < x->cnt; i++) {
			pos = (int64_t)(x->page + i) * ADVFS_PGSZ;
			if (pos >= size)
				break;
			if (sv->src->op->read(sv->src, x, i, buf) !=
			    ADVFS_E_OK) {
				(*lost)++;
				continue;
			}
			len = size - pos < ADVFS_PGSZ ? (size_t)(size - pos) :
			    ADVFS_PGSZ;
			for (off = 0; off < len; off += (size_t)n) {
				n = pwrite(fd, buf + off, len - off,
				    (off_t)(pos + (int64_t)off));
				if (n < 0 && errno == EINTR)
					n = 0;
				else if (n <= 0)
					return write_error();
			}
		}
	}
	if (ftruncate(fd, (off_t)size) == 0)
		return ADVFS_E_OK;
	return write_error();
}

/* Open a file.  A tag can lead to another mcell of the file, that has neither
 * attributes nor the start of its map; the right one is found later. */
static int
open_tag(struct sv *sv, uint32_t num, advfs_file_t *f)
{
	int rc = sv->src->op->open(sv->src, num, f);

	if (rc == ADVFS_E_OK && !f->has_attr &&
	    f->map.err == ADVFS_MAP_NOREC) {
		advfs_file_close(f);
		rc = ADVFS_E_CORRUPT;
	}
	return rc;
}

static int
copy_child(const advfs_dirent_t *de, void *arg)
{
	struct ent *e = arg;
	struct sv *sv = e->sv;
	advfs_file_t f;
	int rc;

	if (strcmp(de->name, ".") == 0 || strcmp(de->name, "..") == 0)
		return 0;
	rc = open_tag(sv, de->tag.num, &f);
	if (rc == ADVFS_E_OK && f.tag.seq != de->tag.seq) {
		advfs_file_close(&f);
		rc = ADVFS_E_CORRUPT;
	}
	if (rc != ADVFS_E_OK) {
		bad(sv, de->name, de->tag.num, "the file is lost");
		(void)tag_bit(sv, sv->told, de->tag.num, true);
		return 0;
	}
	/* A directory has one name; more would never end */
	if (!seen(sv, f.tag.num, false) || !is_dir(sv, &f))
		rc = copy_entry(sv, &f, e->dfd, de->name);
	else
		bad(sv, de->name, de->tag.num, "another name of a directory "
		    "that is copied already");
	advfs_file_close(&f);
	return rc == ADVFS_E_IO ? 1 : 0;	/* the target is full */
}

static bool NOINLINE
looks_like_dir(struct sv *sv, const advfs_file_t *f)
{
	const advfs_run_t *r = advfs_map_run(&f->map, 0);
	uint8_t page[ADVFS_PGSZ];
	advfs_dirent_t de;

	if (sv->src->op->is_dir != NULL)
		return sv->src->op->is_dir(sv->src, f);
	return r != NULL && r->blk != ADVFS_XTNT_TERM &&
	    sv->src->op->read(sv->src, r, 0, page) == ADVFS_E_OK &&
	    advfs_dirent_decode(page, 0, &de) == 1 &&
	    strcmp(de.name, ".") == 0 && de.tag.num == f->tag.num;
}

/*
 * The type of a file.  Where the mode is lost, or is that of a special file
 * although there are blocks, the content decides.
 */
static uint32_t
file_type(struct sv *sv, const advfs_file_t *f, bool *guess)
{
	uint32_t type = f->has_attr ? f->attr.mode & S_IFMT : 0;

	*guess = false;
	switch (type) {
	case S_IFREG:
	case S_IFDIR:
	case S_IFLNK:
		return type;
	case S_IFIFO:
	case S_IFCHR:
	case S_IFBLK:
	case S_IFSOCK:
		if (f->map.nblks == 0)
			return type;
		break;
	default:
		break;
	}
	*guess = true;
	return looks_like_dir(sv, f) ? S_IFDIR : S_IFREG;
}

static bool
is_dir(struct sv *sv, const advfs_file_t *f)
{
	bool guess;

	return file_type(sv, f, &guess) == S_IFDIR;
}

bool
advfs_copy_dev(const advfs_src_t *src, uint32_t rdev, dev_t *dev)
{
	/* The numbers of Tru64 mean other devices here */
	if (src->dom->tru64)
		return false;
	/* As new_encode_dev() of Linux makes it */
	*dev = makedev((rdev >> 8) & 0xfffU,
	    (rdev & 0xffU) | ((rdev >> 12) & 0xfff00U));
	return true;
}

/* Take down a new directory in the current one.  0 without memory. */
static uint32_t
dir_add(struct sv *sv, const char *name, const advfs_cell_ref_t *cell)
{
	struct sv_dir *d;
	uint32_t want;

	if (sv->ndir >= sv->dir_alloc) {
		want = sv->dir_alloc ? sv->dir_alloc * 2U : 64U;
		d = realloc(sv->dir, want * sizeof(*d));
		if (d == NULL)
			return 0;
		sv->dir = d;
		sv->dir_alloc = want;
	}
	d = &sv->dir[sv->ndir];
	memset(d, 0, sizeof(*d));
	d->name = strdup(name);
	if (d->name == NULL)
		return 0;
	d->parent = sv->cur;
	if (cell != NULL)
		d->cell = *cell;
	return sv->ndir++;
}

/* Open a directory again, step by step: a path could be too long */
static int
dir_open(struct sv *sv, uint32_t i)
{
	uint32_t way[MAX_DEPTH + 2U], n = 0;	/* and lost+found */
	int fd, next, err;

	for (; i != 0; i = sv->dir[i].parent) {
		if (n == MAX_DEPTH + 2U) {
			errno = ELOOP;
			return -1;
		}
		way[n++] = i;
	}
	fd = dup(sv->top);
	while (n > 0 && fd >= 0) {
		next = openat(fd, sv->dir[way[--n]].name,
		    O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
		err = errno;
		close(fd);
		errno = err;
		fd = next;
	}
	return fd;
}

static struct sv_name *
find_name(struct sv *sv, uint32_t num)
{
	struct sv_name *n = sv->names[num % NHASH];

	while (n != NULL && n->num != num)
		n = n->next;
	return n;
}

/* Remember where a file went.  It can have more names than links. */
static void
keep_name(struct sv *sv, const advfs_file_t *f, const char *name)
{
	struct sv_name *n;
	size_t len = strlen(name);

	if (!one_tag(sv, f->tag.num) || find_name(sv, f->tag.num) != NULL)
		return;
	n = malloc(sizeof(*n) + len + 1U);
	if (n == NULL)
		return;		/* the next name gets a copy */
	n->num = f->tag.num;
	n->dir = sv->cur;
	n->names = 1;
	n->nlink = f->has_attr ? f->attr.nlink : 0;
	memcpy(n->name, name, len + 1U);
	n->next = sv->names[n->num % NHASH];
	sv->names[n->num % NHASH] = n;
}

/* Another name of a file that was copied.  Whether it is a link now. */
static bool
link_name(struct sv *sv, uint32_t num, uint32_t type, int dfd,
    const char *name)
{
	struct sv_name *n = find_name(sv, num);
	int fd, rc;

	if (n == NULL) {
		if (type == S_IFREG && seen(sv, num, false))
			bad(sv, name, num, "a copy instead of a link");
		return false;
	}
	n->names++;
	fd = dir_open(sv, n->dir);
	rc = fd < 0 ? -1 : linkat(fd, n->name, dfd, name, 0);
	if (rc != 0 && errno != EEXIST)
		bad(sv, name, num, "a copy instead of a link: %s",
		    strerror(errno));
	if (fd >= 0)
		close(fd);
	return rc == 0;
}

/* A directory entry that is gone leaves no other trace than the number of links
 * of a file that has more names */
static void
check_names(struct sv *sv)
{
	const struct sv_name *n;
	uint32_t i;

	for (i = 0; i < NHASH; i++) {
		for (n = sv->names[i]; n != NULL; n = n->next) {
			if (n->names < n->nlink)
				bad(sv, n->name, n->num, "has %u names, but "
				    "there were %u", n->names, n->nlink);
		}
	}
}

/* Whether no other file can be made either */
static bool
no_target(int err)
{
	return err == ENOSPC || err == EDQUOT || err == EROFS || err == EIO;
}

static void
lost_priv(struct sv *sv)
{
	if (!sv->priv)
		sv->npriv++;
	sv->priv = true;
}

/* The owner of fd, or of name in dfd if fd is -1 */
static void
set_owner(struct sv *sv, const advfs_file_t *f, int fd, int dfd,
    const char *name)
{
	int rc = -1;

	if (!f->has_attr || !sv->is_root)
		return;
	/* -1 would leave it with root */
	errno = EINVAL;
	if (f->attr.uid != UINT32_MAX && f->attr.gid != UINT32_MAX)
		rc = fd >= 0 ? fchown(fd, f->attr.uid, f->attr.gid) :
		    fchownat(dfd, name, f->attr.uid, f->attr.gid,
		    AT_SYMLINK_NOFOLLOW);
	if (rc != 0)
		bad(sv, name, f->tag.num, "owner not set: %s",
		    strerror(errno));
}

/* The mode that a copy gets.  Set-id bits only go to one that belongs to the
 * same user or group, or somebody else would get the rights. */
static mode_t
copy_mode(struct sv *sv, const advfs_file_t *f, int fd, const char *name)
{
	uint32_t mode = f->attr.mode, keep = 01777U;
	struct stat st;

	/* Set-gid on a directory only passes on its group */
	if ((mode & S_IFMT) == S_IFDIR)
		keep |= S_ISGID;
	if ((sv->flags & ADVFS_COPY_ALL) && fd >= 0 && fstat(fd, &st) == 0) {
		if (st.st_uid == f->attr.uid)
			keep |= S_ISUID;
		if (st.st_gid == f->attr.gid)
			keep |= S_ISGID;
	}
	/* On a directory set-uid means nothing */
	if ((mode & 06000U & ~keep) && ((mode & S_IFMT) == S_IFREG ||
	    (sv->flags & ADVFS_COPY_ALL)))
		lost_priv(sv);
	/* With an ACL these are the most that anybody in it can have, and not
	 * the rights of the group */
	if (sv->no_acl && (mode & 070U)) {
		mode &= ~070U;
		bad(sv, name, f->tag.num, "the ACL is lost, so the group gets "
		    "no rights");
	}
	return mode & keep;
}

/* The times of fd, or of name in dfd if fd is -1 */
static void
set_times(struct sv *sv, const advfs_file_t *f, int fd, int dfd,
    const char *name)
{
	struct timespec ts[2];
	int rc;

	ts[0].tv_sec = (time_t)f->attr.atime;
	ts[0].tv_nsec = f->attr.atime_ns;
	ts[1].tv_sec = (time_t)f->attr.mtime;
	ts[1].tv_nsec = f->attr.mtime_ns;
	rc = fd >= 0 ? futimens(fd, ts) :
	    utimensat(dfd, name, ts, AT_SYMLINK_NOFOLLOW);
	if (rc != 0)
		bad(sv, name, f->tag.num, "times not set: %s",
		    strerror(errno));
}

/*
 * Set the mode and the times of fd, or the times of name in dfd if fd is -1.
 * The mode is only set by descriptor: a name could be a symlink by now.
 */
static void
set_attr(struct sv *sv, const advfs_file_t *f, int fd, int dfd,
    const char *name)
{
	mode_t mode = 0;
	int rc = 0;

	if (!f->has_attr)
		return;
	if (fd >= 0) {
		mode = copy_mode(sv, f, fd, name);
		rc = fchmod(fd, mode);
	}
	/* NetBSD refuses all of it if the group is not one of the caller */
	if (rc != 0 && errno == EPERM && (mode & S_ISGID) &&
	    fchmod(fd, mode & ~(mode_t)S_ISGID) == 0)
		bad(sv, name, f->tag.num, "set-gid bit not set");
	else if (rc != 0)
		bad(sv, name, f->tag.num, "mode not set: %s",
		    strerror(errno));
	set_times(sv, f, fd, dfd, name);
}

bool
advfs_copy_prop(const char *name, uint32_t flags)
{
	if (flags & ADVFS_COPY_ALL)
		return true;
	/* Others are for the system, and some of them give rights or change
	 * what an overlay mount shows */
	return strncmp(name, "system.posix_acl_", 17) == 0 ||
	    (strncmp(name, "user.", 5) == 0 &&
	    strncmp(name, "user.overlay.", 13) != 0);
}

#ifdef __linux__
/* Without fd, as for a symlink, there is only the way by the name */
static int
set_prop(struct sv *sv, const advfs_prop_t *e, int fd, int dfd,
    const char *name)
{
	/* With SELinux a new file has a label already, which is replaced */
	const bool all = sv->flags & ADVFS_COPY_ALL;
	const int create = all ? 0 : XATTR_CREATE;
	char path[ADVFS_DIR_MAX_NAME + 48U];

	if (fd >= 0)
		return fsetxattr(fd, e->name, e->value, e->valuelen, create);
	if (!all) {
		errno = EOPNOTSUPP;
		return -1;
	}
	snprintf(path, sizeof(path), "/proc/self/fd/%d/%s", dfd, name);
	return lsetxattr(path, e->name, e->value, e->valuelen, create);
}
#endif

/*
 * Extended attributes and ACLs go to fd, or to name in dfd if fd is -1.  Say
 * how many the target does not take.
 */
static void
copy_props(struct sv *sv, const advfs_file_t *f, int fd, int dfd,
    const char *name)
{
	static const char acl[] = "system.posix_acl_access";
	uint32_t i, nfail = 0, nbad = 0;
	bool acl_set = false;
	bool t64_acl = false;
	int err = 0;
	advfs_props_t p;

	sv->no_acl = false;
	if (sv->src->op->props(sv->src, f, &p) != ADVFS_E_OK) {
		sv->no_acl = true;
		bad(sv, name, f->tag.num, "extended attributes: not enough "
		    "memory");
		return;
	}
	for (i = 0; i < p.nprop; i++) {
		const advfs_prop_t *e = &p.prop[i];

		if (e->bad != NULL) {
			nbad++;
			sv->no_acl = sv->no_acl || e->name[0] == '\0' ||
			    strcmp(e->name, acl) == 0;
			continue;
		}
		t64_acl = t64_acl || strncmp(e->name, ADVFS_T64_ACL,
		    sizeof(ADVFS_T64_ACL) - 1U) == 0;
#ifdef __linux__
		/* The same as a set-id bit */
		if (strcmp(e->name, "security.capability") == 0 &&
		    !(sv->flags & ADVFS_COPY_ALL)) {
			lost_priv(sv);
			continue;
		}
		if (!advfs_copy_prop(e->name, sv->flags)) {
			err = EPERM;
			nfail++;
			continue;
		}
		if (set_prop(sv, e, fd, dfd, name) == 0) {
			acl_set = acl_set || strcmp(e->name, acl) == 0;
			continue;
		}
		err = errno;
#else
		(void)fd;
		(void)dfd;
		err = ENOTSUP;
#endif
		sv->no_acl = sv->no_acl || strcmp(e->name, acl) == 0;
		nfail++;
	}
	/* Tru64 has other ones, which do not change the mode */
	if (sv->src->dom->tru64)
		sv->no_acl = false;
	else if (p.why != NULL)
		sv->no_acl = true;
	/* It is there, and the damage is somewhere else */
	if (acl_set)
		sv->no_acl = false;
	sv->nacl += t64_acl;
	if (nfail > 0)
		bad(sv, name, f->tag.num, "%u of %u extended attributes not "
		    "copied: %s", nfail, p.nprop, strerror(err));
	if (p.old)
		bad(sv, name, f->tag.num, "extended attributes of a version "
		    "3 volume not copied");
	if (nbad > 0 || p.why != NULL)
		bad(sv, name, f->tag.num, "extended attributes are lost");
	advfs_props_free(&p);
}

/* What comes after the content */
static void
copy_meta(struct sv *sv, const advfs_file_t *f, int fd, int dfd,
    const char *name)
{
	/* If these are the contents of another file, nobody but the one who
	 * makes the copy may see them.  A directory is known by its ".". */
	if (f->map.guess && (f->attr.mode & S_IFMT) == S_IFREG) {
		bad(sv, name, f->tag.num, "the header of its extent map is "
		    "damaged, so it can have the contents of another file: "
		    "only you can read the copy, and it has no extended "
		    "attributes and flags (it had mode %o, owner %u and "
		    "group %u)", f->attr.mode & 07777U, f->attr.uid,
		    f->attr.gid);
		set_times(sv, f, fd, dfd, name);
		return;
	}
	sv->priv = false;
	/* First: this takes away file capabilities and set-id bits */
	set_owner(sv, f, fd, dfd, name);
	/* With them nothing could be linked or put into it any more */
	if ((sv->flags & ADVFS_COPY_ALL) && f->has_attr && f->attr.flags != 0)
		bad(sv, name, f->tag.num, "flags %x (chflags) not set",
		    f->attr.flags);
	copy_props(sv, f, fd, dfd, name);
	set_attr(sv, f, fd, dfd, name);
}

/* Everything is copied: the attributes of the directories */
static void
finish_dirs(struct sv *sv)
{
	const struct sv_dir *d;
	advfs_file_t f;
	uint32_t i;
	int fd;

	/* A directory comes after the one that it is in */
	for (i = sv->ndir - 1U; i > 0; i--) {
		d = &sv->dir[i];
		if (d->cell.vd == 0)
			continue;
		if (sv->src->op->open_cell(sv->src, &d->cell, &f) !=
		    ADVFS_E_OK) {
			bad(sv, d->name, 0, "attributes not set");
			continue;
		}
		if (!f.has_attr && f.map.err == ADVFS_MAP_NOREC)
			bad(sv, d->name, f.tag.num, "attributes not set");
		fd = dir_open(sv, i);
		if (fd < 0) {
			bad(sv, d->name, f.tag.num, "attributes not set: %s",
			    strerror(errno));
		} else {
			copy_meta(sv, &f, fd, -1, d->name);
			close(fd);
		}
		advfs_file_close(&f);
	}
}

/* The names in a directory go to dfd */
static int
copy_names(struct sv *sv, const advfs_file_t *f, int dfd, const char *name)
{
	struct ent e = { dfd, sv };
	uint32_t nbad;
	int stop;

	if (f->map.err != ADVFS_MAP_OK)
		bad(sv, name, f->tag.num, "%s: names can be missing",
		    f->map.why);
	if (f->map.guess)
		bad(sv, name, f->tag.num, "the header of its extent map is "
		    "damaged: names can be missing");
	if (tag_bit(sv, sv->gap, f->tag.num, false))
		bad(sv, name, f->tag.num, "its extent map leaves out a part: "
		    "names can be missing");
	stop = sv->src->op->walk(sv->src, f, copy_child, &e, &nbad);
	if (nbad > 0)
		bad(sv, name, f->tag.num, "%u damaged entries", nbad);
	return stop ? ADVFS_E_IO : ADVFS_E_OK;
}

static int NOINLINE
copy_symlink(struct sv *sv, const advfs_file_t *f, int dfd, const char *name)
{
	char target[ADVFS_PGSZ + 1U];
	uint32_t num = f->tag.num;

	memset(target, 0, sizeof(target));
	if (sv->src->op->symlink(sv->src, f, target) != ADVFS_E_OK ||
	    f->attr.size <= 0 || f->attr.size >= ADVFS_PGSZ) {
		bad(sv, name, num, "the target of the link is lost");
		(void)seen(sv, num, true);
		return ADVFS_E_OK;
	}
	target[f->attr.size] = '\0';
	if (symlinkat(target, dfd, name) != 0) {
		bad(sv, name, num, "%s", strerror(errno));
		return no_target(errno) ? ADVFS_E_IO : ADVFS_E_OK;
	}
	(void)seen(sv, num, true);
	if (strlen(target) != (size_t)f->attr.size)
		bad(sv, name, num, "the target of the link is cut off");
	copy_meta(sv, f, -1, dfd, name);
	keep_name(sv, f, name);
	sv->nfiles++;
	return ADVFS_E_OK;
}

static void NOINLINE
note_left(struct sv *sv, const advfs_file_t *f, const char *name, uint32_t n)
{
	char nm[4U * ADVFS_DIR_MAX_NAME + 8U];

	fprintf(sv->log, "\"%s\" (%s %u): note: %u %s behind the end of the "
	    "file are left out\n", advfs_name_str(name,
	    (uint32_t)strlen(name), nm, sizeof(nm)), words(sv)->num,
	    f->tag.num, n, words(sv)->page);
}

/* Blocks behind the end of a file can be allocated in advance, or the size is
 * damaged.  Without data in them it does not matter which. */
static void NOINLINE
note_behind(struct sv *sv, const advfs_file_t *f, const char *name)
{
	static const uint8_t zero[ADVFS_PGSZ];
	uint8_t page[ADVFS_PGSZ];
	uint64_t end, from;
	bool data = false;
	uint32_t i, n = 0;

	if (!f->has_attr || f->attr.size < 0)
		return;
	end = ((uint64_t)f->attr.size + ADVFS_PGSZ - 1U) / ADVFS_PGSZ;
	for (i = 0; i < f->map.nrun; i++) {
		const advfs_run_t *r = &f->map.run[i];

		from = r->page > end ? r->page : end;
		if (r->blk == ADVFS_XTNT_TERM)
			continue;
		for (; from < (uint64_t)r->page + r->cnt; from++) {
			n++;
			data = data || sv->src->op->read(sv->src, r,
			    (uint32_t)(from - r->page), page) != ADVFS_E_OK ||
			    memcmp(page, zero, sizeof(page)) != 0;
		}
	}
	if (data)
		bad(sv, name, f->tag.num, "%u pages behind the end of the "
		    "file are left out, and they have data: the size can be "
		    "wrong", n);
	else if (n > 0)
		note_left(sv, f, name, n);
}

/* The frags of Tru64 are smaller than a page */
static uint64_t
data_kb(const advfs_map_t *map)
{
	uint64_t kb = (uint64_t)map->nblks * (ADVFS_PGSZ / 1024U);
	uint32_t i;

	for (i = 0; i < map->nrun; i++) {
		if (map->run[i].vd == 0 && map->run[i].blk != ADVFS_XTNT_TERM)
			kb -= ADVFS_PGSZ / 1024U - map->run[i].idx;
	}
	return kb;
}

/* FIFOs, and with ADVFS_COPY_ALL sockets and devices */
static int
copy_special(struct sv *sv, const advfs_file_t *f, int dfd, const char *name)
{
	const uint32_t num = f->tag.num, type = f->attr.mode & S_IFMT;
	const mode_t mode = f->attr.mode & 01777U;
	const bool all = sv->flags & ADVFS_COPY_ALL;
	mode_t mask;
	dev_t dev = 0;
	int rc;

	if (type != S_IFIFO && !(all && (type == S_IFSOCK ||
	    advfs_copy_dev(sv->src, f->attr.rdev, &dev)))) {
		(void)seen(sv, num, true);
		bad(sv, name, num, "special file left out (mode %o, "
		    "device %x)", f->attr.mode, f->attr.rdev);
		return ADVFS_E_OK;
	}
	mask = umask(0);
	rc = type == S_IFIFO ? mkfifoat(dfd, name, mode) :
	    mknodat(dfd, name, (mode_t)type | mode, dev);
	rc = rc != 0 ? errno : 0;
	(void)umask(mask);
	if (rc != 0) {
		bad(sv, name, num, "%s", strerror(rc));
		/* If the system does not make such files, or not for this
		 * user, there is no other place */
		if (rc == EPERM || rc == EINVAL || rc == EOPNOTSUPP)
			(void)seen(sv, num, true);
		return no_target(rc) ? ADVFS_E_IO : ADVFS_E_OK;
	}
	(void)seen(sv, num, true);
	copy_meta(sv, f, -1, dfd, name);
	if (sv->no_acl && (mode & 070U)) {
		if (fchmodat(dfd, name, mode & ~(mode_t)070U,
		    AT_SYMLINK_NOFOLLOW) != 0)
			bad(sv, name, num, "the ACL is lost, and the group "
			    "has too many rights: %s", strerror(errno));
		else
			bad(sv, name, num, "the ACL is lost, so the group "
			    "gets no rights");
	}
	keep_name(sv, f, name);
	sv->nfiles++;
	return ADVFS_E_OK;
}

static int
copy_entry(struct sv *sv, const advfs_file_t *f, int dfd, const char *name)
{
	uint64_t kb, npages;
	uint32_t num = f->tag.num, lost, behind, type, dir, was;
	int fd, rc = ADVFS_E_OK;
	bool guess;

	type = file_type(sv, f, &guess);
	if (guess)
		bad(sv, name, num, "the file type is lost, this looks like a "
		    "%s", type == S_IFDIR ? "directory" : "file");
	if (type == S_IFDIR) {
		if (sv->depth >= MAX_DEPTH) {
			bad(sv, name, num, "too deep");
			return ADVFS_E_OK;
		}
		if (mkdirat(dfd, name, 0700) != 0) {
			bad(sv, name, num, "%s", strerror(errno));
			return no_target(errno) ? ADVFS_E_IO : ADVFS_E_OK;
		}
		fd = openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
		if (fd < 0) {
			/* Not seen: it gets a place in lost+found */
			bad(sv, name, num, "%s", strerror(errno));
			(void)unlinkat(dfd, name, AT_REMOVEDIR);
			return ADVFS_E_OK;
		}
		(void)seen(sv, num, true);
		dir = dir_add(sv, name, &f->cell);
		if (dir == 0) {
			bad(sv, name, num, "not enough memory");
			close(fd);
			return ADVFS_E_IO;
		}
		was = sv->cur;
		sv->cur = dir;
		sv->depth++;
		rc = copy_names(sv, f, fd, name);
		sv->depth--;
		sv->cur = was;
		close(fd);
		return rc;
	}

	if (link_name(sv, num, type, dfd, name))
		return ADVFS_E_OK;
	if (type == S_IFLNK)
		return copy_symlink(sv, f, dfd, name);
	if (type != S_IFREG)
		return copy_special(sv, f, dfd, name);

	/* Damaged maps can all lead to the same blocks */
	kb = data_kb(&f->map);
	if (kb > sv->room) {
		(void)seen(sv, num, true);
		bad(sv, name, num, "left out: the files have far more data "
		    "than the volumes");
		return ADVFS_E_OK;
	}
	sv->room -= kb;
	fd = openat(dfd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
	if (fd < 0) {
		bad(sv, name, num, "%s", strerror(errno));
		return no_target(errno) ? ADVFS_E_IO : ADVFS_E_OK;
	}
	(void)seen(sv, num, true);
	if (f->has_attr && f->attr.size < 0)
		bad(sv, name, num, "the size is lost, the copy has all pages");
	rc = file_copy(sv, f, fd, &lost, &behind);
	if (rc == ADVFS_E_CORRUPT) {
		bad(sv, name, num, "not complete: a file with size %lld and "
		    "%u pages of 8 KB is not possible here",
		    (long long)f->attr.size, f->map.npages);
		rc = ADVFS_E_OK;
	} else if (rc != ADVFS_E_OK)
		bad(sv, name, num, "writing: %s", strerror(errno));
	copy_meta(sv, f, fd, dfd, name);
	/* The disk can be full, or fail, only when the data gets there */
	if (rc == ADVFS_E_OK && fsync(fd) != 0) {
		bad(sv, name, num, "writing: %s", strerror(errno));
		rc = ADVFS_E_IO;
	}
	if (close(fd) != 0 && rc == ADVFS_E_OK) {
		bad(sv, name, num, "writing: %s", strerror(errno));
		rc = ADVFS_E_IO;
	}
	if (f->map.err != ADVFS_MAP_OK)
		bad(sv, name, num, "not complete: the file %s", f->map.why);
	if (tag_bit(sv, sv->gap, num, false))
		bad(sv, name, num, "not complete: its extent map leaves out a "
		    "part, and pages of the copy can be wrong");
	npages = f->has_attr && f->attr.size > 0 ?
	    ((uint64_t)f->attr.size + ADVFS_PGSZ - 1U) / ADVFS_PGSZ : 0;
	if (sv->leak && npages > f->map.npages)
		bad(sv, name, num, "its extent map ends at page %u of %llu, so "
		    "it can lack a part", f->map.npages,
		    (unsigned long long)npages);
	if (lost > 0)
		bad(sv, name, num, "%u %s could not be read", lost,
		    words(sv)->page);
	if (behind > 0)
		note_left(sv, f, name, behind);
	note_behind(sv, f, name);
	keep_name(sv, f, name);
	if (rc == ADVFS_E_OK)
		sv->nfiles++;
	return rc;
}

/* Files that no directory names, in lost+found/#<tag>.  Each one is a problem:
 * without a message nobody would look there. */
static int
copy_lost(struct sv *sv, const advfs_file_t *f, int top, int *lf)
{
	char name[40];
	uint32_t i;
	int rc;

	if (*lf < 0) {
		/* The volume can have had such a name itself */
		snprintf(sv->lf, sizeof(sv->lf), "lost+found");
		for (i = 1; mkdirat(top, sv->lf, 0700) != 0; i++) {
			if (errno != EEXIST || i >= 1000000U) {
				bad(sv, sv->lf, f->tag.num, "%s",
				    strerror(errno));
				return ADVFS_E_IO;
			}
			snprintf(sv->lf, sizeof(sv->lf), "lost+found.%u", i);
		}
		*lf = openat(top, sv->lf,
		    O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
		if (*lf < 0) {
			bad(sv, sv->lf, f->tag.num, "%s", strerror(errno));
			return ADVFS_E_IO;
		}
		sv->lf_dir = dir_add(sv, sv->lf, NULL);
		if (sv->lf_dir == 0) {
			bad(sv, sv->lf, f->tag.num, "not enough memory");
			return ADVFS_E_IO;
		}
	}
	snprintf(name, sizeof(name), "#%u", f->tag.num);
	if (faccessat(*lf, name, F_OK, AT_SYMLINK_NOFOLLOW) == 0)
		snprintf(name, sizeof(name), "#%u.%x.%u.%u", f->tag.num,
		    f->tag.seq, f->cell.page, f->cell.cell);
	sv->cur = sv->lf_dir;
	rc = copy_entry(sv, f, *lf, name);
	/* What is in a directory keeps its name, but nobody knows this one */
	if (faccessat(*lf, name, F_OK, AT_SYMLINK_NOFOLLOW) == 0)
		bad(sv, name, f->tag.num, "its name is lost, the copy is in %s",
		    sv->lf);
	else
		bad(sv, name, f->tag.num, "its name is lost");
	sv->cur = 0;
	(void)seen(sv, f->tag.num, true);	/* there is no other way */
	return rc;
}

/* Whether an mcell without a usable tag is what is left of a file */
static bool
is_left(struct sv *sv, const advfs_file_t *f)
{
	advfs_tag_record_t rec;
	uint32_t seq;

	if (f->map.err == ADVFS_MAP_NOREC || (f->has_attr ?
	    advfs_attr_deleted(&f->attr) : f->map.nblks == 0))
		return false;
	if (sv->src->op->left != NULL)
		return sv->src->op->left(sv->src, f);
	if (sv->src->op->tag(sv->src, f->tag.num, &rec) != ADVFS_E_OK)
		return true;
	/* The tag of a deleted file is free, but still counts its uses.  The
	 * file has no links then. */
	seq = ADVFS_R16(rec.u.inuse.seqNo);
	return (seq & ADVFS_TD_IN_USE) || seq < (f->tag.seq & 0x7fffU) ||
	    (seq == (f->tag.seq & 0x7fffU) && f->has_attr &&
	    f->attr.nlink > 0);
}

/*
 * Look for primary mcells on all BMT pages.  With root, only for that of the
 * root directory, which is then left open.
 */
static int
scan_cells(struct sv *sv, int top, int *lf, advfs_file_t *root)
{
	const advfs_src_t *src = sv->src;
	const advfs_map_t *map;
	advfs_cell_ref_t c;
	advfs_file_t f;
	uint32_t i, r, k, num;
	int rc;

	for (i = 0; i < src->dom->nvol; i++) {
		map = src->op->bmt(src, i);
		c.vd = src->dom->vol[i].vd;
		if (map->err != ADVFS_MAP_OK && root == NULL) {
			sv->nbad++;
			fprintf(sv->log, "The %s of volume %u %s: files can "
			    "be missing.\n", words(sv)->cells, c.vd, map->why);
		}
		for (r = 0; r < map->nrun; r++) {
			if (map->run[r].blk == ADVFS_XTNT_TERM)
				continue;
			for (k = 0; k < map->run[r].cnt; k++) {
				c.page = map->run[r].page + k;
				rc = src->op->bmt_page(src, i, c.page);
				if (rc != ADVFS_E_OK && root == NULL) {
					sv->nbad++;
					fprintf(sv->log, "%s %u of "
					    "volume %u %s: files can be "
					    "missing.\n",
					    words(sv)->cells_page, c.page, c.vd,
					    rc == ADVFS_E_CORRUPT ?
					    "is damaged" : "cannot be used");
				}
				if (rc == ADVFS_E_IO)
					continue;
				for (c.cell = 0; c.cell < src->ncell;
				    c.cell++) {
					if (src->op->open_cell(src, &c, &f) !=
					    ADVFS_E_OK)
						continue;
					if (src->op->own != NULL &&
					    !src->op->own(src, &f)) {
						advfs_file_close(&f);
						continue;
					}
					num = f.tag.num;
					rc = ADVFS_E_OK;
					if (root != NULL &&
					    num == ADVFS_TAG_ROOT &&
					    looks_like_dir(sv, &f)) {
						*root = f;
						return ADVFS_E_OK;
					}
					if (root == NULL &&
					    num > ADVFS_TAG_ROOT &&
					    !seen(sv, num, false) &&
					    is_left(sv, &f))
						rc = copy_lost(sv, &f, top, lf);
					advfs_file_close(&f);
					if (rc != ADVFS_E_OK)
						return rc;
				}
			}
		}
	}
	return root == NULL ? ADVFS_E_OK : ADVFS_E_NOENT;
}

/*
 * The outermost directory without a name that has directory num in it, going
 * by what the attributes say.
 */
static uint32_t
outermost(struct sv *sv, uint32_t num)
{
	uint32_t cur = num, up, i;
	advfs_file_t f;
	bool ok;

	for (i = 0; i < MAX_DEPTH; i++) {
		if (open_tag(sv, cur, &f) != ADVFS_E_OK)
			return num;
		up = f.has_attr ? f.attr.dir.num : 0;
		advfs_file_close(&f);
		if (up <= ADVFS_TAG_ROOT || up >= sv->ntags || up == cur ||
		    seen(sv, up, false) ||
		    open_tag(sv, up, &f) != ADVFS_E_OK)
			return cur;
		ok = is_dir(sv, &f) &&
		    !(f.has_attr && advfs_attr_deleted(&f.attr));
		advfs_file_close(&f);
		if (!ok)
			return cur;
		cur = up;
	}
	return num;		/* a circle */
}

/* Copy a file that has no name by now, unless it was deleted */
static int
copy_tag(struct sv *sv, uint32_t num, bool dirs, int top, int *lf)
{
	int rc = ADVFS_E_OK;
	advfs_file_t f;

	if (seen(sv, num, false) ||
	    open_tag(sv, num, &f) != ADVFS_E_OK)
		return ADVFS_E_OK;
	if (!(f.has_attr && advfs_attr_deleted(&f.attr)) &&
	    (!dirs || is_dir(sv, &f)))
		rc = copy_lost(sv, &f, top, lf);
	advfs_file_close(&f);
	return rc;
}

/* Tags in use that lead to nothing, and that no name has shown */
static void
report_lost(struct sv *sv)
{
	advfs_file_t f;
	char name[16];
	uint32_t num;
	int rc;

	for (num = ADVFS_TAG_ROOT + 1U; num < sv->ntags; num++) {
		if (seen(sv, num, false) ||
		    tag_bit(sv, sv->told, num, false) ||
		    !tag_bit(sv, sv->used, num, false))
			continue;
		rc = open_tag(sv, num, &f);
		if (rc == ADVFS_E_OK)
			advfs_file_close(&f);	/* deleted */
		if (rc == ADVFS_E_OK || rc == ADVFS_E_NOENT)
			continue;
		snprintf(name, sizeof(name), "#%u", num);
		bad(sv, name, num, "the file is lost, and so is its name");
	}
}

static int
copy_unnamed(struct sv *sv, int top)
{
	advfs_tdir_pg_t td;
	uint32_t num, up, i;
	int lf = -1, rc = ADVFS_E_OK, pass;

	for (num = 0; num < sv->src->td_pages; num++) {
		if (sv->src->op->tag_page(sv->src, num, &td) != ADVFS_E_OK) {
			sv->nbad++;
			fprintf(sv->log, "Tag directory page %u cannot be "
			    "read: files can be missing.\n", num);
			continue;
		}
		if (advfs_tdir_pg_hdr_validate(&td.tpPgHdr) != ADVFS_E_OK) {
			sv->nbad++;
			fprintf(sv->log, "Tag directory page %u is damaged: "
			    "files can be missing.\n", num);
		}
		for (i = num > 0 && sv->src->op->first_slot ? 0U : 1U;
		    i < ADVFS_TD_TAGS_PG; i++) {
			if (ADVFS_R16(td.tMapA[i].u.inuse.seqNo) &
			    ADVFS_TD_IN_USE)
				(void)tag_bit(sv, sv->used,
				    num * ADVFS_TD_TAGS_PG + i, true);
		}
	}

	/*
	 * Directories first, so that the files in them keep their names, and
	 * for the same reason the outermost ones before those in them.
	 */
	for (pass = 0; pass < 2; pass++) {
		for (num = ADVFS_TAG_ROOT + 1U; num < sv->ntags &&
		    rc == ADVFS_E_OK; num++) {
			if (seen(sv, num, false) ||
			    !tag_bit(sv, sv->used, num, false))
				continue;
			up = pass == 0 ? outermost(sv, num) : num;
			if (up != num)
				rc = copy_tag(sv, up, true, top, &lf);
			if (rc == ADVFS_E_OK)
				rc = copy_tag(sv, num, pass == 0, top, &lf);
		}
	}

	/* Then the mcells: the tag directory can be damaged too */
	if (rc == ADVFS_E_OK)
		rc = scan_cells(sv, top, &lf, NULL);
	if (rc == ADVFS_E_OK)
		report_lost(sv);
	if (lf >= 0)
		close(lf);
	return rc;
}

/* *made: it was not there.  *mode: what it had. */
int
advfs_target_open(const char *dir, mode_t *mode, bool *made)
{
	struct dirent *de;
	struct stat st;
	bool empty = true;
	int fd, dup_fd;
	size_t len = strlen(dir);
	char *path;
	DIR *d;

	/* With a slash at the end open() would follow a symlink */
	while (len > 1 && dir[len - 1U] == '/')
		len--;
	path = malloc(len + 1U);
	if (path == NULL) {
		fprintf(stderr, "%s: not enough memory\n", dir);
		return -1;
	}
	memcpy(path, dir, len);
	path[len] = '\0';
	*made = mkdir(dir, 0700) == 0;
	if (!*made && errno != EEXIST) {
		fprintf(stderr, "%s: %s\n", dir, strerror(errno));
		free(path);
		return -1;
	}
	fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
	free(path);
	if (fd < 0) {
		fprintf(stderr, "%s: %s\n", dir, errno == ELOOP ||
		    errno == ENOTDIR ? "not a directory" : strerror(errno));
		return -1;
	}
	/* Its owner could put links in the way of what is copied */
	if (fstat(fd, &st) != 0 || st.st_uid != geteuid()) {
		fprintf(stderr, "%s: belongs to another user, give a new "
		    "directory\n", dir);
		close(fd);
		return -1;
	}
	*mode = st.st_mode & 07777U;
	if (fchmod(fd, 0700) != 0 && (*mode & 022U) != 0) {
		fprintf(stderr, "%s: others can write to it: %s\n", dir,
		    strerror(errno));
		close(fd);
		return -1;
	}
	dup_fd = dup(fd);
	d = dup_fd < 0 ? NULL : fdopendir(dup_fd);
	if (d == NULL) {
		fprintf(stderr, "%s: %s\n", dir, strerror(errno));
		if (dup_fd >= 0)
			close(dup_fd);
		(void)fchmod(fd, *mode);
		close(fd);
		return -1;
	}
	while (errno = 0, (de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0)
			empty = false;
	}
	if (errno != 0) {
		fprintf(stderr, "%s: %s\n", dir, strerror(errno));
		closedir(d);
		(void)fchmod(fd, *mode);
		close(fd);
		return -1;
	}
	closedir(d);
	if (!empty) {
		fprintf(stderr, "%s: not empty\n", dir);
		(void)fchmod(fd, *mode);
		close(fd);
		return -1;
	}
	return fd;
}

static void
note_gap(void *arg, uint32_t tag)
{
	struct sv *sv = arg;

	(void)tag_bit(sv, sv->gap, tag, true);
}

/* Copy a fileset to the directory top.  If made is set, that gets the
 * attributes of the root directory of the fileset, else or without one mode. */
static int
copy_fileset(const advfs_src_t *src, int top, mode_t mode, bool made,
    uint32_t flags, FILE *log, advfs_copy_sum_t *sum)
{
	struct sv sv;
	advfs_file_t root;
	struct sv_name *n;
	uint64_t room = 0;
	uint32_t nerr = 0, nlost = 0;
	bool have_root;
	uint32_t i;
	int rc;

	memset(&sv, 0, sizeof(sv));
	sv.src = src;
	sv.flags = flags;
	sv.top = top;
	sv.log = log;
	sv.is_root = geteuid() == 0;
	sv.ntags = src->td_pages * ADVFS_TD_TAGS_PG;
	sv.seen = calloc(TAG_MAPS, sizeof(*sv.seen));
	sv.told = calloc(TAG_MAPS, sizeof(*sv.told));
	sv.used = calloc(TAG_MAPS, sizeof(*sv.used));
	sv.gap = calloc(TAG_MAPS, sizeof(*sv.gap));
	sv.names = calloc(NHASH, sizeof(*sv.names));
	if (sv.seen == NULL || sv.told == NULL || sv.used == NULL ||
	    sv.gap == NULL || sv.names == NULL) {
		(void)fchmod(top, mode);
		tag_map_free(sv.seen);
		tag_map_free(sv.told);
		tag_map_free(sv.used);
		tag_map_free(sv.gap);
		free(sv.names);
		fprintf(stderr, "not enough memory\n");
		return ADVFS_E_NOMEM;
	}
	sv.ndir = 1;
	if ((flags & ADVFS_COPY_ALL) && !sv.is_root) {
		sv.nbad++;
		fprintf(log, "Owners are not set, and what needs their rights "
		    "is left out: only root can do that.\n");
	}
	/* Some files can share blocks by mistake, but not all of them */
	for (i = 0; i < src->dom->nvol; i++)
		room += 2ULL * (ADVFS_PGSZ / 1024U) * src->dom->vol[i].pgs;
	if (room > sum->room)
		room = sum->room;
	sv.room = room;
	sv.leak = src->leaks;
	if (!src->op->gaps(src, note_gap, &sv, &nerr, &nlost)) {
		sv.nbad++;
		sv.leak = true;
		fprintf(log, "The mcells cannot be checked: parts of files "
		    "can be missing without a message.\n");
	}
	if (nerr > 0) {
		sv.nbad++;
		fprintf(log, "fsck_advfs finds %u errors in the volume.  Files "
		    "that have no message here can have wrong contents too.\n",
		    nerr);
	}
	/* A map that ends too early is no error by itself */
	if (nlost > 0) {
		sv.nbad++;
		sv.leak = true;
		fprintf(log, "%u areas of the volume are allocated, but no "
		    "file has them: files can lack a part.\n", nlost);
	}

	rc = open_tag(&sv, ADVFS_TAG_ROOT, &root);
	if (rc != ADVFS_E_OK) {
		bad(&sv, "/", ADVFS_TAG_ROOT, "the %s is damaged",
		    words(&sv)->num);
		rc = scan_cells(&sv, top, NULL, &root);
	}
	have_root = rc == ADVFS_E_OK;
	if (have_root) {
		(void)seen(&sv, ADVFS_TAG_ROOT, true);
		rc = copy_names(&sv, &root, top, "/");
	} else {
		bad(&sv, "/", ADVFS_TAG_ROOT, "the root directory is lost");
		rc = ADVFS_E_OK;
	}
	if (rc == ADVFS_E_OK)
		rc = copy_unnamed(&sv, top);
	if (rc == ADVFS_E_OK)
		check_names(&sv);
	finish_dirs(&sv);
	/* A directory of the caller stays as it was */
	if (have_root && made)
		copy_meta(&sv, &root, top, -1, "/");
	if (!made || !have_root || !root.has_attr)
		(void)fchmod(top, mode);
	if (fsync(top) != 0 && errno != EINVAL && rc == ADVFS_E_OK) {
		bad(&sv, "/", ADVFS_TAG_ROOT, "writing: %s", strerror(errno));
		rc = ADVFS_E_IO;
	}
	if (have_root)
		advfs_file_close(&root);
	for (i = 1; i < sv.ndir; i++)
		free(sv.dir[i].name);
	free(sv.dir);
	for (i = 0; i < NHASH; i++) {
		while ((n = sv.names[i]) != NULL) {
			sv.names[i] = n->next;
			free(n);
		}
	}
	free(sv.names);
	tag_map_free(sv.seen);
	tag_map_free(sv.told);
	tag_map_free(sv.used);
	tag_map_free(sv.gap);
	if (sv.nomem) {
		fprintf(stderr, "not enough memory\n");
		rc = ADVFS_E_NOMEM;
	}
	sum->room -= room - sv.room;
	sum->nfiles += sv.nfiles;
	sum->nbad += sv.nbad;
	sum->npriv += sv.npriv;
	sum->nacl += sv.nacl;
	return rc;
}

void
advfs_copy_acl_note(const advfs_copy_sum_t *sum, FILE *log)
{
	if (sum->nacl > 0)
		fprintf(log, "%u files or directories had an access control "
		    "list.  It is not in force, look at " ADVFS_T64_ACL
		    "*.\n", sum->nacl);
}

static int
report(const advfs_copy_sum_t *sum, int rc, FILE *log)
{
	advfs_copy_acl_note(sum, log);
	if (sum->npriv > 0)
		fprintf(log, "Set-id bits or capabilities of %u files were "
		    "left out.\n", sum->npriv);
	fprintf(log, "%u files copied, %u problems%s\n", sum->nfiles,
	    sum->nbad, rc != ADVFS_E_OK ? ", stopped early" : "");
	return rc == ADVFS_E_OK && sum->nbad > 0 ? ADVFS_E_CORRUPT : rc;
}

static int
own_open(const advfs_src_t *src, uint32_t num, advfs_file_t *f)
{
	int rc = advfs_file_open(src->dom, num, f);

	/* Without a map there would be nothing to copy */
	if (rc == ADVFS_E_OK)
		advfs_file_guess(src->dom, f);
	return rc;
}

static int
own_open_cell(const advfs_src_t *src, const advfs_cell_ref_t *c,
    advfs_file_t *f)
{
	int rc = advfs_file_open_cell(src->dom, c, f);

	if (rc == ADVFS_E_OK)
		advfs_file_guess(src->dom, f);
	return rc;
}

static int
own_read(const advfs_src_t *src, const advfs_run_t *r, uint32_t i, void *buf)
{
	return advfs_dom_read(src->dom, r->vd, r->blk + i, buf);
}

static int
own_walk(const advfs_src_t *src, const advfs_file_t *dir,
    int (*fn)(const advfs_dirent_t *de, void *arg), void *arg, uint32_t *bad)
{
	return advfs_dir_walk(src->dom, dir, fn, arg, bad);
}

static int
own_props(const advfs_src_t *src, const advfs_file_t *f, advfs_props_t *p)
{
	return advfs_props_load(src->dom, f, p);
}

static int
own_symlink(const advfs_src_t *src, const advfs_file_t *f, char *target)
{
	if (f->map.npages == 0)
		return ADVFS_E_CORRUPT;
	return advfs_file_page(src->dom, f, 0, target);
}

static int
own_tag(const advfs_src_t *src, uint32_t num, advfs_tag_record_t *rec)
{
	return advfs_tag_read(src->dom, num, rec);
}

static int
own_tag_page(const advfs_src_t *src, uint32_t page, advfs_tdir_pg_t *td)
{
	return advfs_rsv_read(src->dom, 1, ADVFS_RSV_TAGDIR, page, td);
}

static const advfs_map_t *
own_bmt(const advfs_src_t *src, uint32_t i)
{
	return &src->dom->vol[i].rsv[ADVFS_RSV_BMT];
}

static int
own_bmt_page(const advfs_src_t *src, uint32_t i, uint32_t page)
{
	advfs_bmt_page_t pg;

	if (advfs_rsv_read(src->dom, src->dom->vol[i].vd, ADVFS_RSV_BMT, page,
	    &pg) != ADVFS_E_OK || advfs_bmt_page_validate(&pg) != ADVFS_E_OK)
		return ADVFS_E_IO;
	return ADVFS_E_OK;
}

/*
 * Which files lack an mcell, although what is left of their maps makes sense.
 * Only a look at all mcells tells that, as fsck does it.
 */
static bool
own_gaps(const advfs_src_t *src, void (*fn)(void *arg, uint32_t tag), void *arg,
    uint32_t *nerr, uint32_t *nlost)
{
	advfs_check_opt_t opt;
	advfs_check_res_t res;

	memset(&opt, 0, sizeof(opt));
	memset(&res, 0, sizeof(res));
	opt.left_out = fn;
	opt.arg = arg;
	opt.out = fopen("/dev/null", "w");
	if (opt.out == NULL)
		return false;
	advfs_check(src->dom, &opt, &res);
	fclose(opt.out);
	*nerr = res.nerr;
	*nlost = res.nlost;
	return !res.fatal && res.nio == 0 && !res.incomplete;
}

static const advfs_src_ops_t own_ops = {
	.open		= own_open,
	.open_cell	= own_open_cell,
	.read		= own_read,
	.walk		= own_walk,
	.props		= own_props,
	.symlink	= own_symlink,
	.tag		= own_tag,
	.tag_page	= own_tag_page,
	.bmt		= own_bmt,
	.bmt_page	= own_bmt_page,
	.gaps		= own_gaps,
};

uint32_t
advfs_src_init(advfs_src_t *src, advfs_dom_t *dom, FILE *log)
{
	advfs_replay_t rr;
	advfs_jrnl_t j;
	uint32_t nbad = 0;
	int rc;

	memset(&rr, 0, sizeof(rr));
	/* In memory; without a replay the last changes would be missing */
	rc = advfs_jrnl_load(dom, &j, false);
	if (rc == ADVFS_E_OK && !j.clean) {
		rc = advfs_jrnl_replay(dom, &j, 0, &rr, log);
		if (rc != ADVFS_E_OK && !rr.rest) {
			advfs_dom_discard(dom);
			advfs_dom_load(dom);
		}
	}
	if (rc != ADVFS_E_OK || rr.nfail > 0) {
		nbad++;
		fprintf(log, "The journal cannot be used%s: the last changes "
		    "can be missing.\n", rc == ADVFS_E_OK || rr.rest ?
		    " completely" : "");
	}
	if (rc == ADVFS_E_OK && j.empty && j.ntorn > 0) {
		nbad++;
		fprintf(log, "Nothing in the journal can be read: the last "
		    "changes can be missing.\n");
	}
	if (j.njunk > 0) {
		nbad++;
		fprintf(log, "%u of %u pages of the journal are damaged: the "
		    "last changes can be missing.\n", j.njunk, j.npages);
	}
	advfs_jrnl_free(&j);

	memset(src, 0, sizeof(*src));
	src->op = &own_ops;
	src->dom = dom;
	src->td_pages = dom->td_pages;
	src->ncell = ADVFS_BSPG_CELLS;
	return nbad;
}

static int
salvage(advfs_dom_t *dom, const char *dir, uint32_t flags, FILE *log)
{
	advfs_copy_sum_t sum = { UINT64_MAX, 0, 0, 0, 0 };
	advfs_src_t src;
	mode_t mode;
	bool made;
	int top, rc;

	sum.nbad = advfs_src_init(&src, dom, log);
	top = advfs_target_open(dir, &mode, &made);
	if (top < 0) {
		rc = ADVFS_E_IO;
		goto out;
	}
	rc = copy_fileset(&src, top, mode, made || (flags & ADVFS_COPY_ALL),
	    flags, log, &sum);
	close(top);
	if (rc != ADVFS_E_NOMEM)
		rc = report(&sum, rc, log);
out:
	advfs_dom_discard(dom);
	advfs_dom_load(dom);
	return rc;
}

int
advfs_set_dir(const char *set_name, uint32_t num, int top, char *name,
    size_t size)
{
	const char *p;
	bool good;
	uint32_t i;
	int rc = -1;

	snprintf(name, size, "%s", set_name);
	good = name[0] != '\0' && strcmp(name, ".") != 0 &&
	    strcmp(name, "..") != 0;
	for (p = name; *p != '\0'; p++)
		good = good && *p != '/' && (uint8_t)*p >= 0x20U &&
		    (uint8_t)*p != 0x7fU;
	if (good)
		rc = mkdirat(top, name, 0700);
	/* Also if two filesets have the same name, or if the file system does
	 * not take the bytes in it */
	for (i = 0; i < 100U && rc != 0 && (i < 2U || errno == EEXIST); i++) {
		snprintf(name, size, i == 0 ? "fileset.%u" : "fileset.%u.%u",
		    num, i);
		rc = mkdirat(top, name, 0700);
	}
	return rc != 0 ? -1 : openat(top, name, O_RDONLY | O_DIRECTORY |
	    O_NOFOLLOW | O_CLOEXEC);
}

int
advfs_t64_set_dir(const advfs_t64_set_t *set, int top, char *name, size_t size)
{
	return advfs_set_dir(set->name, set->tag, top, name, size);
}

/* Each fileset to a directory of its own */
static int
copy_sets(const advfs_copy_set_t *set, uint32_t n, int top, const char *dir,
    uint32_t flags, const bool *nomem, FILE *log, advfs_copy_sum_t *sum)
{
	char name[ADVFS_BFS_NAME_SZ + 64];
	uint32_t i;
	int fd, rc = ADVFS_E_OK;

	for (i = 0; i < n && rc == ADVFS_E_OK; i++) {
		fd = advfs_set_dir(set[i].name, set[i].num, top, name,
		    sizeof(name));
		if (fd < 0) {
			fprintf(stderr, "%s/%s: %s\n", dir, name,
			    strerror(errno));
			return ADVFS_E_IO;
		}
		fprintf(log, "Fileset %u, to %s:\n", set[i].num, name);
		rc = copy_fileset(set[i].src, fd, 0700, true, flags, log, sum);
		close(fd);
		if (rc == ADVFS_E_OK && *nomem) {
			fprintf(stderr, "not enough memory\n");
			rc = ADVFS_E_NOMEM;
		}
	}
	return rc;
}

static int
salvage_sets(const advfs_copy_set_t *set, uint32_t n, bool own_dirs,
    const char *dir, uint32_t flags, const uint32_t *nbad, const bool *nomem,
    FILE *log)
{
	advfs_copy_sum_t sum = { UINT64_MAX, 0, 0, 0, 0 };
	const advfs_dom_t *dom;
	mode_t mode;
	bool made;
	uint32_t i;
	int top, rc = ADVFS_E_OK;

	top = advfs_target_open(dir, &mode, &made);
	if (top < 0)
		return ADVFS_E_IO;
	if (!own_dirs && n == 1) {
		rc = copy_fileset(set[0].src, top, mode,
		    made || (flags & ADVFS_COPY_ALL), flags, log, &sum);
		if (rc == ADVFS_E_OK && *nomem) {
			fprintf(stderr, "not enough memory\n");
			rc = ADVFS_E_NOMEM;
		}
		goto out;
	}
	/* A clone shares the blocks of its fileset, but the many filesets of a
	 * damaged domain must not each fill the target again */
	if (n > 0) {
		dom = set[0].src->dom;
		sum.room = 0;
		for (i = 0; i < dom->nvol; i++)
			sum.room += 4ULL * (ADVFS_PGSZ / 1024U) *
			    dom->vol[i].pgs;
		rc = copy_sets(set, n, top, dir, flags, nomem, log, &sum);
	}
	(void)fchmod(top, mode);
	if (fsync(top) != 0 && errno != EINVAL && rc == ADVFS_E_OK) {
		fprintf(stderr, "%s: %s\n", dir, strerror(errno));
		rc = ADVFS_E_IO;
	}
out:
	close(top);
	sum.nbad += *nbad;
	return rc == ADVFS_E_NOMEM ? rc : report(&sum, rc, log);
}

/* All filesets of a domain made by Tru64 */
static int
salvage_tru64(advfs_dom_t *dom, const char *dir, uint32_t flags, FILE *log)
{
	advfs_copy_set_t *set;
	advfs_t64_t t;
	uint32_t i;
	int rc;

	rc = advfs_t64_open(&t, dom, log);
	if (rc != ADVFS_E_OK)	/* ADVFS_E_CORRUPT would be a copy with gaps */
		return rc == ADVFS_E_CORRUPT ? ADVFS_E_IO : rc;
	set = calloc((size_t)t.nset + 1U, sizeof(*set));
	if (set == NULL) {
		fprintf(stderr, "not enough memory\n");
		advfs_t64_close(&t);
		return ADVFS_E_NOMEM;
	}
	for (i = 0; i < t.nset; i++) {
		set[i].src = &t.set[i].src;
		set[i].name = t.set[i].name;
		set[i].num = t.set[i].tag;
	}
	rc = salvage_sets(set, t.nset, true, dir, flags, &t.nbad, &t.nomem,
	    log);
	free(set);
	advfs_t64_close(&t);
	return rc;
}

bool
advfs_raise_nofile(struct rlimit *was)
{
	const rlim_t want = MAX_DEPTH + 64U;
	struct rlimit more;

	if (getrlimit(RLIMIT_NOFILE, was) != 0 ||
	    was->rlim_cur == RLIM_INFINITY || was->rlim_cur >= want)
		return false;
	more = *was;
	more.rlim_cur = was->rlim_max == RLIM_INFINITY ||
	    was->rlim_max > want ? want : was->rlim_max;
	return setrlimit(RLIMIT_NOFILE, &more) == 0;
}

/* What the process needs for a copy, and what it had */
struct env {
	struct sigaction was;
	struct rlimit	 lim;
	bool		 raised, sig;
};

static void
env_set(struct env *env)
{
	struct sigaction ign;

	/* A file that is too large is an error like others, not the end */
	memset(&ign, 0, sizeof(ign));
	ign.sa_handler = SIG_IGN;
	sigemptyset(&ign.sa_mask);
	env->sig = sigaction(SIGXFSZ, &ign, &env->was) == 0;
	env->raised = advfs_raise_nofile(&env->lim);
}

static void
env_restore(const struct env *env)
{
	if (env->raised)
		(void)setrlimit(RLIMIT_NOFILE, &env->lim);
	if (env->sig)
		(void)sigaction(SIGXFSZ, &env->was, NULL);
}

int
advfs_copy_fileset(const advfs_src_t *src, int top, uint32_t flags, FILE *log,
    advfs_copy_sum_t *sum)
{
	struct env env;
	int rc;

	env_set(&env);
	rc = copy_fileset(src, top, 0755, true, flags, log, sum);
	env_restore(&env);
	return rc;
}

int
advfs_salvage(advfs_dom_t *dom, const char *dir, uint32_t flags, FILE *log)
{
	struct env env;
	int rc;

	if (dom->nchanged > 0 || dom->savepoint)
		return ADVFS_E_IO;
	env_set(&env);
	rc = dom->tru64 ? salvage_tru64(dom, dir, flags, log) :
	    salvage(dom, dir, flags, log);
	env_restore(&env);
	return rc;
}

int
advfs_salvage_sets(const advfs_copy_set_t *set, uint32_t n, bool own_dirs,
    const char *dir, uint32_t flags, const uint32_t *nbad, const bool *nomem,
    FILE *log)
{
	struct env env;
	int rc;

	env_set(&env);
	rc = salvage_sets(set, n, own_dirs, dir, flags, nbad, nomem, log);
	env_restore(&env);
	return rc;
}
