/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs-migrate -- move the files of an old volume to a new one
 *
 * Usage: advfs-migrate [-adi] [-f fileset] [-V volume]... source directory
 *        advfs-migrate -c [-a] [-f fileset] [-V volume]... source directory
 *        advfs-migrate -l [-V volume]... source
 *
 *   -a          the directory can be on another file system than AdvFS
 *   -c          only compare what an earlier run has copied
 *   -d          copy all filesets, each to a directory of its own
 *   -f fileset  copy this one
 *   -i          go on if parts of the source are known to be missing
 *   -l          list the filesets
 *   -V volume   another volume of the domain
 *
 * The source is an image or a device of Tru64 UNIX or of the Linux module.  It
 * is only read, and must not be mounted.  The directory is the empty new
 * volume, which is mounted: only the kernel writes to it, so it can have any
 * version that the kernel knows.  Afterwards both are read again and compared.
 *
 * A run that was interrupted has to start again with a new volume.  Until the
 * copy has come to its end the directory has the extended attribute MARK, so
 * that nobody takes a part for the whole.  What could not be copied is reported
 * and does not keep the mark.
 *
 * The exit status is 0 if all files are the same, 4 if something was lost or is
 * different, 8 if nothing was copied or not all could be, 16 for wrong usage.
 */

#define _GNU_SOURCE		/* syncfs() */
#define _NETBSD_SOURCE

#include <sys/stat.h>
#include <sys/types.h>
#ifdef __linux__
#include <sys/vfs.h>
#include <sys/xattr.h>
#else
#include <sys/statvfs.h>
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods.h"
#include "advfs_compare.h"
#include "advfs_dom.h"
#include "advfs_io_posix.h"
#include "advfs_props.h"
#include "advfs_salvage.h"
#include "advfs_t64.h"

#define EX_SAME		0
#define EX_LEFT		4
#define EX_OPER		8
#define EX_USAGE	16

#define MARK		"user.advfs-migrate.unfinished"

static struct {
	bool		 any_fs, compare, dirs, incomplete, list;
	const char	*fileset;
	const char	*dir;

	advfs_dom_t	 dom;
	advfs_t64_t	 t;		/* if the source is from Tru64 */
	advfs_src_t	 own;		/* if it is not */
	uint32_t	 nbad;		/* known before the copy */
} g;

static int
usage(void)
{
	fprintf(stderr,
	    "usage: advfs-migrate [-adi] [-f fileset] [-V volume]... source "
	    "directory\n"
	    "       advfs-migrate -c [-a] [-f fileset] [-V volume]... source "
	    "directory\n"
	    "       advfs-migrate -l [-V volume]... source\n");
	return EX_USAGE;
}

/* ------------------------------------------------------------------ */
/* The new volume                                                     */
/* ------------------------------------------------------------------ */

#ifdef __linux__
static bool
is_marked(int fd)
{
	return fgetxattr(fd, MARK, NULL, 0) >= 0;
}

static bool
mark(int fd)
{
	return fsetxattr(fd, MARK, "1", 1, 0) == 0;
}

static bool
unmark(int fd)
{
	struct stat st;
	bool ok;

	if (fremovexattr(fd, MARK) == 0)
		return true;
	/* The directory has its attributes already, and only root can do this
	 * if they do not let the owner write */
	if (errno != EACCES || fstat(fd, &st) != 0 ||
	    fchmod(fd, (st.st_mode & 07777) | S_IWUSR) != 0)
		return false;
	ok = fremovexattr(fd, MARK) == 0;
	return fchmod(fd, st.st_mode & 07777) == 0 && ok;
}

static bool
sync_all(int fd)
{
	return syncfs(fd) == 0;
}

static bool
on_advfs(int fd)
{
	struct statfs fs;

	return fstatfs(fd, &fs) == 0 &&
	    (uint32_t)fs.f_type == MSFS_MAGIC;
}
#else
static bool
is_marked(int fd)
{
	(void)fd;
	return false;
}

static bool
mark(int fd)
{
	(void)fd;
	errno = ENOTSUP;
	return false;
}

static bool
unmark(int fd)
{
	(void)fd;
	return true;
}

static bool
sync_all(int fd)
{
	sync();
	return fsync(fd) == 0;
}

static bool
on_advfs(int fd)
{
	struct statvfs fs;

	return fstatvfs(fd, &fs) == 0 && strcmp(fs.f_fstypename, "advfs") == 0;
}
#endif

/* The directory, if it is a good one for this.  -1: it was reported */
static int
target_open(mode_t *mode)
{
	bool made;
	int fd;

	/* Not made here: somebody has forgotten to mount the volume then */
	fd = advfs_compare_open(g.dir);
	if (fd < 0) {
		fprintf(stderr, "%s: %s\n", g.dir, strerror(errno));
		return -1;
	}
	if (is_marked(fd)) {
		fprintf(stderr, "%s: an earlier run was interrupted, and not "
		    "all files are there.  Make the volume again with "
		    "mkfs_advfs, or empty the directory and remove its "
		    "attribute " MARK ".\n", g.dir);
		close(fd);
		return -1;
	}
	if (!g.any_fs && !on_advfs(fd)) {
		fprintf(stderr, "%s: this is not a mounted AdvFS volume (-a "
		    "takes any file system)\n", g.dir);
		close(fd);
		return -1;
	}
	if (g.compare)
		return fd;
	close(fd);
	return advfs_target_open(g.dir, mode, &made);
}

/* ------------------------------------------------------------------ */
/* The old volume                                                     */
/* ------------------------------------------------------------------ */

/* Whether to go on although something was reported */
static bool
go_on(void)
{
	/* A comparison harms nothing */
	if (g.nbad == 0 || g.compare)
		return true;
	if (g.incomplete) {
		printf("Going on without what is missing (-i).\n");
		return true;
	}
	printf("Nothing is copied.  With -i it goes on without what is "
	    "missing.\n");
	return false;
}

/* An unfinished copy looks like any other volume, but for its mark */
static void
check_mark(void)
{
	advfs_file_t root;
	advfs_props_t pl;
	uint32_t i;

	/* If this does not work, the copy finds out */
	if (g.own.op->open(&g.own, ADVFS_TAG_ROOT, &root) != ADVFS_E_OK)
		return;
	if (g.own.op->props(&g.own, &root, &pl) == ADVFS_E_OK) {
		for (i = 0; i < pl.nprop; i++) {
			if (pl.prop[i].bad == NULL &&
			    strcmp(pl.prop[i].name, MARK) == 0) {
				printf("The source is a copy itself, and it "
				    "was interrupted: not all files are "
				    "there.\n");
				g.nbad++;
			}
		}
		advfs_props_free(&pl);
	}
	advfs_file_close(&root);
}

/* False: it was reported */
static bool
source_open(char **vols, int nvol)
{
	if (advfs_dom_open(&g.dom, vols, nvol, ADVFS_DOM_TRU64) != ADVFS_E_OK)
		return false;
	if (g.dom.in_use) {
		fprintf(stderr, "%s: %s in use, unmount it first\n", vols[0],
		    nvol > 1 ? "this or another volume is" : "it is");
		return false;
	}
	if (g.dom.tru64) {
		if (advfs_t64_open(&g.t, &g.dom, stdout) != ADVFS_E_OK)
			return false;
		g.nbad = g.t.nbad;
		if (g.t.log_used) {
			printf("The last changes can be in the log of Tru64 "
			    "UNIX only, also after a clean unmount.  This "
			    "tool cannot replay it.\n");
			g.nbad++;
		}
		return true;
	}
	if (advfs_dom_foreign(&g.dom, false) != NULL) {
		fprintf(stderr, "%s: not a volume of the same domain, or its "
		    "superblock is damaged\n",
		    advfs_dom_foreign(&g.dom, false)->path);
		return false;
	}
	g.nbad = advfs_src_init(&g.own, &g.dom, stdout);
	if (!advfs_dom_complete(&g.dom)) {
		printf("The domain has more volumes than were given.\n");
		g.nbad++;
	}
	check_mark();
	return true;
}

static void
source_close(void)
{
	if (g.dom.tru64)
		advfs_t64_close(&g.t);
	if (g.dom.nvol > 0)
		advfs_dom_close(&g.dom);
}

static const char *
set_name(const advfs_t64_set_t *s)
{
	static char nm[4U * ADVFS_BFS_NAME_SZ + 8U];

	return advfs_name_str(s->name, (uint32_t)strlen(s->name), nm,
	    sizeof(nm));
}

static void
list_sets(void)
{
	uint32_t i;

	for (i = 0; i < g.t.nset; i++) {
		printf("  %s", set_name(&g.t.set[i]));
		if (g.t.set[i].orig_tag != 0)
			printf(" (a clone%s%s)", g.t.set[i].orig != NULL ?
			    " of " : "", g.t.set[i].orig != NULL ?
			    set_name(g.t.set[i].orig) : "");
		putchar('\n');
	}
}

/* Name all that is not in the copy.  Without src that are the clones. */
static void
name_left_out(const advfs_src_t *src)
{
	const advfs_t64_set_t *s;
	uint32_t i;

	for (i = 0; i < g.t.nset; i++) {
		s = &g.t.set[i];
		if (src != NULL ? &s->src != src : s->orig_tag != 0)
			printf("Fileset %s%s left out (-f copies it).\n",
			    set_name(s), s->orig_tag != 0 ?
			    " is a clone, and" : " is");
	}
}

/*
 * The fileset to copy.  NULL: it was reported, or -d.  Clones are old states of
 * another one: only who asks for them gets them.
 */
static const advfs_src_t *
choose(void)
{
	const advfs_src_t *src = NULL;
	uint32_t i, n = 0;

	if (!g.dom.tru64) {
		if (g.fileset == NULL)
			return &g.own;
		fprintf(stderr, "this domain has only one fileset: leave out "
		    "-f\n");
		return NULL;
	}
	for (i = 0; i < g.t.nset; i++) {
		if (g.fileset == NULL ? g.t.set[i].orig_tag == 0 :
		    strcmp(g.t.set[i].name, g.fileset) == 0) {
			src = &g.t.set[i].src;
			n++;
		}
	}
	if (n == 1) {
		name_left_out(src);
		return src;
	}
	if (g.fileset != NULL && n == 0)
		fprintf(stderr, "there is no fileset with the name \"%s\"\n",
		    g.fileset);
	else if (g.fileset != NULL)
		fprintf(stderr, "there are %u filesets with the name \"%s\"\n",
		    n, g.fileset);
	printf("The domain has these filesets:\n");
	list_sets();
	printf("Copy each to a volume of its own with -f, or all to one volume "
	    "with -d.\n");
	return NULL;
}

/* ------------------------------------------------------------------ */
/* The copy                                                           */
/* ------------------------------------------------------------------ */

/* Compare the copy of one or, without src, of all filesets, which are in the
 * directories fd[] */
static int
compare(const advfs_src_t *src, const int *fd)
{
	advfs_compare_sum_t sum = { 0, 0, 0, 0, 0 };
	uint32_t i, n = src != NULL ? 1 : g.t.nset;
	int rc = ADVFS_E_OK;

	for (i = 0; i < n && rc == ADVFS_E_OK; i++) {
		if (fd[i] < 0)
			continue;
		if (src == NULL)
			printf("Comparing fileset %s:\n",
			    set_name(&g.t.set[i]));
		rc = advfs_compare_fileset(src != NULL ? src :
		    &g.t.set[i].src, fd[i], ADVFS_COPY_ALL, stdout, &sum);
	}
	/* Files that are there would be reported as lost */
	if (rc == ADVFS_E_OK && g.t.nomem) {
		fprintf(stderr, "not enough memory\n");
		rc = ADVFS_E_NOMEM;
	}
	if (rc != ADVFS_E_OK)
		return EX_OPER;
	return advfs_compare_report(&sum, stdout) == ADVFS_E_OK ? EX_SAME :
	    EX_LEFT;
}

/* Copy fileset src to top, or all to directories in it, and keep them open */
static int
copy(const advfs_src_t *src, int top, int *fd, advfs_copy_sum_t *sum)
{
	char name[ADVFS_BFS_NAME_SZ + 32];
	uint32_t i;
	int rc = ADVFS_E_OK;

	if (src != NULL) {
		fd[0] = top;
		return advfs_copy_fileset(src, top, ADVFS_COPY_ALL, stdout,
		    sum);
	}
	name_left_out(NULL);
	/* The many filesets of a damaged domain must not each fill the disk */
	sum->room = 0;
	for (i = 0; i < (uint32_t)g.dom.nvol; i++)
		sum->room += 4ULL * (ADVFS_PGSZ / 1024U) * g.dom.vol[i].pgs;
	for (i = 0; i < g.t.nset && rc == ADVFS_E_OK; i++) {
		if (g.t.set[i].orig_tag != 0)
			continue;
		fd[i] = advfs_t64_set_dir(&g.t.set[i], top, name,
		    sizeof(name));
		if (fd[i] < 0) {
			fprintf(stderr, "%s/%s: %s\n", g.dir, name,
			    strerror(errno));
			return ADVFS_E_IO;
		}
		printf("Fileset %s, to %s:\n", set_name(&g.t.set[i]), name);
		rc = advfs_copy_fileset(&g.t.set[i].src, fd[i], ADVFS_COPY_ALL,
		    stdout, sum);
	}
	return rc;
}

/* Not all file systems can do that for a directory.  False: it was reported */
static bool
sync_dir(int fd)
{
	if (fsync(fd) == 0 || errno == EINVAL)
		return true;
	fprintf(stderr, "%s: writing: %s\n", g.dir, strerror(errno));
	return false;
}

static int
migrate(const advfs_src_t *src)
{
	advfs_copy_sum_t sum = { UINT64_MAX, 0, 0, 0, 0 };
	const uint32_t n = src != NULL ? 1 : g.t.nset;
	mode_t mode = 0755;
	uint32_t i;
	int top, rc, ret = EX_OPER, *fd;
	bool marked = false;

	fd = malloc((size_t)n * sizeof(*fd));
	if (fd == NULL) {
		fprintf(stderr, "not enough memory\n");
		return EX_OPER;
	}
	for (i = 0; i < n; i++)
		fd[i] = -1;
	top = target_open(&mode);
	if (top < 0)
		goto out;
	if (g.compare) {
		fd[0] = top;
		ret = compare(src, fd);
		if (ret == EX_SAME && g.nbad > 0)
			ret = EX_LEFT;
		goto out;
	}

	marked = mark(top);
	if (!marked && errno != ENOTSUP && errno != EOPNOTSUPP) {
		fprintf(stderr, "%s: " MARK ": %s\n", g.dir, strerror(errno));
		(void)fchmod(top, mode);
		goto out;
	}
	if (!marked)
		printf("note: the directory takes no extended attributes, so "
		    "it has no sign if this is interrupted\n");
	if (!sync_dir(top))
		goto out;
	rc = copy(src, top, fd, &sum);
	if (rc == ADVFS_E_OK && g.t.nomem) {
		fprintf(stderr, "not enough memory\n");
		rc = ADVFS_E_NOMEM;
	}
	if (src == NULL)
		(void)fchmod(top, mode);
	advfs_copy_acl_note(&sum, stdout);
	printf("%u files copied, %u problems%s\n", sum.nfiles, sum.nbad,
	    rc != ADVFS_E_OK ? ", stopped early" : "");
	if (rc != ADVFS_E_OK)
		goto out;
	/* The files are on the disk already, but not all names */
	if (!sync_all(top)) {
		fprintf(stderr, "%s: writing: %s\n", g.dir, strerror(errno));
		goto out;
	}
	if (marked && !unmark(top)) {
		fprintf(stderr, "%s: " MARK ": %s\n", g.dir, strerror(errno));
		goto out;
	}
	if (!sync_dir(top))
		goto out;
	printf("Comparing the copy with the old volume.\n");
	ret = compare(src, fd);
	if (ret == EX_SAME && g.nbad + sum.nbad > 0)
		ret = EX_LEFT;
out:
	for (i = 0; i < n; i++) {
		if (fd[i] >= 0 && fd[i] != top)
			close(fd[i]);
	}
	free(fd);
	if (top >= 0)
		close(top);
	return ret;
}

static int
run(char **vols, int nvol)
{
	const advfs_src_t *src = NULL;

	if (!source_open(vols, nvol))
		return EX_OPER;
	if (g.list) {
		if (g.dom.tru64)
			list_sets();
		else
			printf("This domain was made by the Linux module, and "
			    "has one fileset.\n");
		return EX_SAME;
	}
	if (g.dirs && !g.dom.tru64) {
		fprintf(stderr, "this domain has only one fileset: leave out "
		    "-d\n");
		return EX_OPER;
	}
	if (!g.dirs && (src = choose()) == NULL)
		return EX_OPER;
	if (!go_on())
		return EX_OPER;
	return migrate(src);
}

int
main(int argc, char *argv[])
{
	char **vols;
	int c, ret, nvol = 1;

	/* No message may go into a volume */
	if (!advfs_io_posix_std())
		return EX_OPER;
	setvbuf(stdout, NULL, _IOLBF, 0);
	vols = calloc((size_t)argc + 1U, sizeof(*vols));
	if (vols == NULL) {
		fprintf(stderr, "not enough memory\n");
		return EX_OPER;
	}
	ret = -1;
	while (ret < 0 && (c = getopt(argc, argv, "acdf:ilV:")) != -1) {
		switch (c) {
		case 'a':	g.any_fs = true; break;
		case 'c':	g.compare = true; break;
		case 'd':	g.dirs = true; break;
		case 'f':	g.fileset = optarg; break;
		case 'i':	g.incomplete = true; break;
		case 'l':	g.list = true; break;
		case 'V':	vols[nvol++] = optarg; break;
		default:	ret = usage(); break;
		}
	}
	if (ret < 0 && (argc - optind != (g.list ? 1 : 2) ||
	    (g.list && (g.compare || g.dirs || g.fileset != NULL)) ||
	    (g.incomplete && g.compare) ||
	    (g.dirs && (g.compare || g.fileset != NULL))))
		ret = usage();
	if (ret < 0) {
		vols[0] = argv[optind];
		g.dir = argv[optind + 1];
		ret = run(vols, nvol);
		source_close();
	}
	free(vols);
	return ret;
}
