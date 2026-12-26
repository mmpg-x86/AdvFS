/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_copy.c -- copy the files of damaged volumes of the old formats
 *
 * Damages the same volumes in the same ways as fuzz_old.c, and lets "fsck_advfs -S"
 * or advfs-migrate copy the files to a new directory. This one is on a real file
 * system: in ADVFS_FUZZ_TMP, or /dev/shm. It should have extended attributes, and
 * run as root also owners are set and devices made.
 *
 * What has to hold:
 * - No crash, no access out of bounds, and an end in a short time.
 * - The volume is only read.
 * - If the program says that everything is there, the copy has all files that can
 *   be read on the damaged volume, with the same names, contents, owners, modes and
 *   times, and no others. If it says that something is missing, it names each file
 *   that is not there or not the same.
 * - A damaged volume never gives rights: no set-id bits from -S, and from
 *   advfs-migrate only with the owner that the file had.
 * - Everything is made in the target directory, through directories that are open.
 *   So all calls that make or change something by name go through this program
 *   first, with "ld --wrap". The directory next to the target stays empty too.
 */

#define COPY
#include "fuzz_old.c"

#include <sys/xattr.h>
#include <stdarg.h>

int migrate_main(int argc, char *argv[]);
void migrate_reset(void);

/* ------------------------------------------------------------------ */
/* Calls by name                                                      */
/* ------------------------------------------------------------------ */

static char tmp[128];		/* with the target and more */
static char target[160];
static bool guard;		/* one of the programs runs */

/* dfd is the target, or a directory in it, and name one in it */
static void
in_target(int dfd, const char *name)
{
	char link[64], path[ADVFS_PGSZ];
	const size_t len = strlen(target);
	ssize_t n;

	if (!guard)
		return;
	if (strchr(name, '/') != NULL || strcmp(name, "..") == 0 ||
	    name[0] == '\0') {
		dprintf(say, "name \"%s\"\n", name);
		CHECK(!"a name that leads somewhere else");
	}
	(void)snprintf(link, sizeof(link), "/proc/self/fd/%d", dfd);
	n = readlink(link, path, sizeof(path) - 1);
	/* The kernel does not give a path that is longer than a page */
	if (n < 0 && errno == ENAMETOOLONG)
		return;
	CHECK(n > 0);
	path[n] = '\0';
	if (strncmp(path, target, len) != 0 ||
	    (path[len] != '/' && path[len] != '\0')) {
		dprintf(say, "\"%s\" in %s\n", name, path);
		CHECK(!"outside of the target");
	}
}

/* Such a name is also taken as it is, and not where it leads to */
static void
not_dot(const char *name)
{
	CHECK(!guard || strcmp(name, ".") != 0);
}

#define WRAP(ret, name, args, pass, check)				\
	ret __real_##name args;						\
	ret __wrap_##name args;						\
	ret __wrap_##name args { check; return __real_##name pass; }

#define OPEN(name)							\
	int __real_##name(int dfd, const char *path, int flags, ...);	\
	int __wrap_##name(int dfd, const char *path, int flags, ...);	\
	int __wrap_##name(int dfd, const char *path, int flags, ...)	\
	{								\
		mode_t mode = 0;					\
		va_list ap;						\
									\
		va_start(ap, flags);					\
		if (flags & O_CREAT)					\
			mode = va_arg(ap, mode_t);			\
		va_end(ap);						\
		if (dfd != AT_FDCWD || strcmp(path, target) != 0)	\
			in_target(dfd, path);				\
		CHECK(!guard || flags & O_NOFOLLOW);			\
		CHECK(!guard || !(flags & O_CREAT) || flags & O_EXCL);	\
		return __real_##name(dfd, path, flags, mode);		\
	}

#define OPEN_PATH(name)							\
	int __real_##name(const char *path, int flags, ...);		\
	int __wrap_##name(const char *path, int flags, ...);		\
	int __wrap_##name(const char *path, int flags, ...)		\
	{								\
		CHECK(!guard || !(flags & (O_CREAT | O_ACCMODE)));	\
		return __real_##name(path, flags);			\
	}

OPEN(openat)
OPEN(openat64)
OPEN_PATH(open)
OPEN_PATH(open64)
WRAP(int, mkdir, (const char *path, mode_t mode), (path, mode),
    CHECK(!guard || strcmp(path, target) == 0))
WRAP(int, mkdirat, (int dfd, const char *name, mode_t mode),
    (dfd, name, mode), in_target(dfd, name); not_dot(name))
WRAP(int, symlinkat, (const char *to, int dfd, const char *name),
    (to, dfd, name), in_target(dfd, name); not_dot(name))
WRAP(int, linkat, (int from, const char *old, int dfd, const char *name,
    int flags), (from, old, dfd, name, flags),
    in_target(from, old); in_target(dfd, name); not_dot(old); not_dot(name);
    CHECK(!guard || flags == 0))
WRAP(int, mkfifoat, (int dfd, const char *name, mode_t mode),
    (dfd, name, mode), in_target(dfd, name); not_dot(name))
WRAP(int, mknodat, (int dfd, const char *name, mode_t mode, dev_t dev),
    (dfd, name, mode, dev), in_target(dfd, name); not_dot(name))
WRAP(int, unlinkat, (int dfd, const char *name, int flags),
    (dfd, name, flags), in_target(dfd, name); not_dot(name))
WRAP(int, fchownat, (int dfd, const char *name, uid_t u, gid_t g, int flags),
    (dfd, name, u, g, flags), in_target(dfd, name); not_dot(name);
    CHECK(!guard || flags == AT_SYMLINK_NOFOLLOW))
WRAP(int, fchmodat, (int dfd, const char *name, mode_t mode, int flags),
    (dfd, name, mode, flags), in_target(dfd, name); not_dot(name);
    CHECK(!guard || flags == AT_SYMLINK_NOFOLLOW))
WRAP(int, utimensat, (int dfd, const char *name, const struct timespec *ts,
    int flags), (dfd, name, ts, flags), in_target(dfd, name); not_dot(name);
    CHECK(!guard || flags == AT_SYMLINK_NOFOLLOW))

static void
in_proc(const char *path)
{
	const char *name = strrchr(path, '/');
	int dfd;

	if (!guard)
		return;
	CHECK(sscanf(path, "/proc/self/fd/%d/", &dfd) == 1 && name != NULL);
	CHECK(strchr(path + 14, '/') == name);
	in_target(dfd, name + 1);
	not_dot(name + 1);
}

WRAP(int, lsetxattr, (const char *path, const char *name, const void *val,
    size_t len, int flags), (path, name, val, len, flags), in_proc(path))

/* ------------------------------------------------------------------ */
/* The copy                                                           */
/* ------------------------------------------------------------------ */

struct file {
	char		*path;		/* from the target */
	struct stat	st;
	uint32_t	data;
	uint32_t	props;		/* extended attributes */
	uint32_t	tag;		/* of the file on the volume */
	bool		used;
};

/* 512 directories in each other */
#define MAX_PATH	(600U * 256U)

static struct file *copy;
static uint32_t ncopy, max_copy;
static uint8_t told[1U << 20];	/* tags in it */

static uint32_t
copy_sum(int fd, const struct stat *st)
{
	uint32_t sum = mix(2, (uint32_t)st->st_size,
	    (uint32_t)((uint64_t)st->st_size >> 32)), one;
	uint8_t buf[PG];
	off_t pos = 0;
	ssize_t n;

	while (pos < st->st_size) {
		pos = lseek(fd, pos, SEEK_DATA);
		if (pos < 0)
			break;
		pos -= pos % PG;
		memset(buf, 0, PG);
		n = pread(fd, buf, PG, pos);
		CHECK(n > 0);
		one = page_sum(buf);
		if (one)
			sum = mix(sum, (uint32_t)(pos / PG), one);
		pos += PG;
	}
	return sum;
}

/* The same as snap_name() makes of the attributes on a volume */
static uint32_t
props_sum(int fd)
{
	static char list[65536], value[65536];
	const ssize_t n = flistxattr(fd, list, sizeof(list));
	const char *p;
	uint32_t all = 0;
	ssize_t len;

	CHECK(n >= 0);
	for (p = list; p < list + n; p += strlen(p) + 1) {
		len = fgetxattr(fd, p, value, sizeof(value));
		CHECK(len >= 0);
		/* -S leaves out capabilities and says so, and others are the
		 * labels of the system that this runs on */
		if (strncmp(p, "security.", 9) != 0)
			all += mix(advfs_crc32c(p, (uint32_t)strlen(p)), 0,
			    advfs_crc32c(value, (uint32_t)len));
	}
	return all;
}

/* All files in the open directory dfd, whose path is path[0..len] */
static void
copy_list(int dfd, char *path, size_t len, bool drop)
{
	DIR *d = fdopendir(dfd);
	struct dirent *de;
	char link[PG + 1];
	struct stat st;
	struct file *c;
	uint32_t data, props;
	ssize_t n;
	int fd;

	CHECK(d != NULL);
	while ((de = readdir(d)) != NULL) {
		const size_t add = strlen(de->d_name);

		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;
		CHECK(len + add + 2 < MAX_PATH);
		path[len] = '/';
		memcpy(path + len + 1, de->d_name, add + 1);
		CHECK(fstatat(dfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0);
		data = props = 0;
		/* Only root can read all of them */
		if ((S_ISDIR(st.st_mode) && (st.st_mode & 0700) != 0700) ||
		    (S_ISREG(st.st_mode) && !(st.st_mode & 0400)))
			CHECK(fchmodat(dfd, de->d_name, 0700, 0) == 0);
		if (S_ISDIR(st.st_mode)) {
			fd = openat(dfd, de->d_name, O_RDONLY | O_DIRECTORY |
			    O_NOFOLLOW);
			CHECK(fd >= 0);
			props = drop ? 0 : props_sum(fd);
			copy_list(fd, path, len + 1 + add, drop);
		} else if (S_ISREG(st.st_mode) && !drop) {
			fd = openat(dfd, de->d_name, O_RDONLY | O_NOFOLLOW);
			CHECK(fd >= 0);
			data = copy_sum(fd, &st);
			props = props_sum(fd);
			/* It can have more names */
			CHECK(fchmod(fd, st.st_mode & 07777) == 0);
			close(fd);
		} else if (S_ISLNK(st.st_mode) && !drop) {
			n = readlinkat(dfd, de->d_name, link, sizeof(link) - 1);
			CHECK(n >= 0);
			link[n] = '\0';
			data = mix(mix(2, (uint32_t)n, 0), 0,
			    advfs_crc32c(link, (uint32_t)n));
		}
		path[len] = '\0';
		if (drop) {
			CHECK(unlinkat(dfd, de->d_name, S_ISDIR(st.st_mode) ?
			    AT_REMOVEDIR : 0) == 0);
			continue;
		}
		path[len] = '/';
		memcpy(path + len + 1, de->d_name, add + 1);
		if (ncopy == max_copy) {
			max_copy = max_copy * 2 + 64;
			copy = realloc(copy, max_copy * sizeof(*copy));
			CHECK(copy != NULL);
		}
		c = &copy[ncopy++];
		memset(c, 0, sizeof(*c));
		c->path = strdup(path);
		c->st = st;
		c->data = data;
		c->props = props;
		path[len] = '\0';
	}
	closedir(d);
}

/* False: there is no target */
static bool
look(bool drop)
{
	static char path[MAX_PATH];
	const int fd = open(target, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);

	if (fd < 0)
		return false;
	path[0] = '\0';
	copy_list(fd, path, 0, drop);
	return true;
}

static int
file_cmp(const void *a, const void *b)
{
	return strcmp(((const struct file *)a)->path,
	    ((const struct file *)b)->path);
}

static struct file *
copy_find(const char *path)
{
	const struct file key = { .path = (char *)(uintptr_t)path };

	return bsearch(&key, copy, ncopy, sizeof(*copy), file_cmp);
}

/* The tags of files in the messages */
static void
read_tags(void)
{
	const char *p;
	uint32_t tag;

	memset(told, 0, sizeof(told));
	for (p = out; (p = strstr(p, "(tag ")) != NULL; p += 5)
		if (sscanf(p, "(tag %u)", &tag) == 1 &&
		    tag / 8 < sizeof(told))
			told[tag / 8] |= (uint8_t)(1U << tag % 8);
}

/* Where a fileset went. False: it was not copied. */
static bool
set_dir(const struct snap *s, uint32_t set, bool migrate, char *dir, size_t size)
{
	uint32_t i;
	char *p = out, *end = NULL;

	dir[0] = '\0';
	if (!cur->tru64)
		return true;
	if (migrate && s->clone[set])
		return false;
	/* One line for each, in the same order */
	for (i = 0; i <= set; i++) {
		if (migrate && s->clone[i])
			continue;
		for (; p != NULL; p = strchr(p, '\n')) {
			p += *p == '\n';
			/* Other lines have a fileset in quotes */
			end = strchr(p, '\n');
			if (strncmp(p, "Fileset ", 8) == 0 && p[8] != '"' &&
			    end != NULL && end[-1] == ':')
				break;
		}
		if (p == NULL)
			return false;
		p += 8;
	}
	end--;
	for (p = end; strncmp(p, ", to ", 5) != 0; p--)
		CHECK(p > out);
	(void)snprintf(dir, size, "/%.*s", (int)(end - p - 5), p + 5);
	return true;
}

#define WRONG(o, ...) do {						\
	dprintf(say, "%s: %s (tag %u): ", cur->name, (o)->path, (o)->tag); \
	dprintf(say, __VA_ARGS__);					\
	dprintf(say, ", exit %d, %s\n", rc, migrate ? "migrate" : "-S"); \
	CHECK(!"the copy is not the same, and nothing says so");	\
} while (0)

/* Files that were good before the damage, and are not in a copy that is complete. The
 * size of a file or where a link leads to can be wrong and look right, and so can
 * more on a volume of Tru64, but on one of ours a file is never gone or damaged. */
static void
silent(const struct snap *s, char (*dir)[ADVFS_PGSZ / 8], const bool *have,
    int rc)
{
	char path[sizeof(s->path) + PG];
	uint32_t i, k;

	for (i = 0; i < cur->good->n; i++) {
		const struct one *o = &cur->good->f[i];
		const struct file *c;
		const char *what = NULL;

		if (cur->tru64 && (o->set >= s->nset || !have[o->set]))
			continue;
		if (rc != 0 && told[o->tag / 8] >> o->tag % 8 & 1)
			continue;
		(void)snprintf(path, sizeof(path), "%s%s",
		    dir[cur->tru64 ? o->set : 0], o->path);
		c = copy_find(path);
		if (c == NULL) {
			/* With another name it is not, and in lost+found it
			 * has the tag as its name */
			(void)snprintf(path, sizeof(path), "/#%u", o->tag);
			for (k = 0; k < ncopy && copy[k].tag != o->tag &&
			    (strstr(copy[k].path, "/lost+found") == NULL ||
			    strcmp(strrchr(copy[k].path, '/'), path) != 0); k++)
				;
			if (k == ncopy)
				what = "gone";
		}
		if (c != NULL && S_ISREG(o->attr.mode) && c->data != o->data)
			what = c->st.st_size == o->attr.size ? "other data" :
			    "other size";
		if (c != NULL && S_ISLNK(o->attr.mode) && c->data != o->data)
			what = "other target";
		if (what != NULL && getenv("SILENT") != NULL)
			dprintf(say, "silent: %s: %s (tag %u) %s %d, input %s\n",
			    cur->name, o->path, o->tag, what, rc, input);
		/* That the volume has an error is not enough */
		if (what != NULL && !cur->tru64 &&
		    strstr(out, " files copied, 0 problems") != NULL &&
		    (what[0] == 'g' || strcmp(what, "other data") == 0)) {
			dprintf(say, "%s: %s (tag %u): %s, exit %d\n",
			    cur->name, o->path, o->tag, what, rc);
			CHECK(!"a file is lost, and nothing says so");
		}
	}
}

/* The whole copy against what can be read on the damaged volume */
static void
compare(const struct snap *s, int rc, bool migrate)
{
	static uint32_t link[8192], by[8192];
	char dir[MAX_SET][ADVFS_PGSZ / 8], path[sizeof(s->path) + PG];
	bool have[MAX_SET];
	uint32_t i, k, extra = 0;

	memset(link, 0, sizeof(link));
	for (i = 0; i < (cur->tru64 ? s->nset : 1); i++)
		have[i] = set_dir(s, i, migrate, dir[i], sizeof(dir[i]));
	for (i = 0; i < s->n; i++) {
		const struct one *o = &s->f[i];
		const advfs_attr_t *a = &o->attr;
		struct file *c;
		uint32_t bits;

		if (!have[o->set])
			continue;
		(void)snprintf(path, sizeof(path), "%s%s",
		    dir[o->set], o->path);
		c = copy_find(path);
		if (c != NULL)
			c->used = true;
		/* It was said that something is wrong with this one */
		if (rc != 0 && o->tag / 8 < sizeof(told) &&
		    told[o->tag / 8] >> o->tag % 8 & 1)
			continue;
		if (o->moved) {
			/* It can have got another name */
			for (k = 0; k < ncopy && copy[k].data != o->data; k++)
				;
			if (k == ncopy && !o->dir)
				WRONG(o, "nowhere in the copy");
			continue;
		}
		if (c == NULL)
			WRONG(o, "missing");
		c->tag = o->tag;
		if (!o->open)
			WRONG(o, "cannot be opened");
		if (!o->has_attr)
			WRONG(o, "without attributes");
		if ((c->st.st_mode ^ a->mode) & S_IFMT)
			WRONG(o, "type %o, not %o", c->st.st_mode, a->mode);
		if (!o->dir && o->data != c->data && (S_ISREG(a->mode) ||
		    S_ISLNK(a->mode)))
			WRONG(o, "other contents, %lld and %lld bytes",
			    (long long)c->st.st_size, (long long)a->size);
		if (o->ok && !cur->tru64 && o->props != c->props &&
		    (S_ISREG(a->mode) || o->dir))
			WRONG(o, "other extended attributes");
		if (S_ISREG(a->mode) && !o->ok)
			WRONG(o, "it could not be read");
		if (S_ISREG(a->mode) || o->dir) {
			bits = 0777;
			if ((c->st.st_mode ^ a->mode) & bits)
				WRONG(o, "mode %o, not %o", c->st.st_mode,
				    a->mode);
		}
		if (c->st.st_mtim.tv_sec != a->mtime ||
		    c->st.st_mtim.tv_nsec != a->mtime_ns)
			WRONG(o, "another time");
		if (geteuid() == 0 && (c->st.st_uid != a->uid ||
		    c->st.st_gid != a->gid))
			WRONG(o, "another owner");
		if (!o->dir) {
			const uint32_t h = (o->tag * 31 + o->set) % 8192;

			/* The same file if it was one, where that is known */
			if (link[h] && by[h] == o->tag &&
			    copy[link[h] - 1].st.st_ino != c->st.st_ino)
				WRONG(o, "a copy and not a link");
			link[h] = (uint32_t)(c - copy) + 1;
			by[h] = o->tag;
		}
	}
	for (i = 0; i < ncopy; i++) {
		const struct stat *st = &copy[i].st;

		if (!S_ISDIR(st->st_mode) && !S_ISLNK(st->st_mode) &&
		    st->st_mode & 06000 && !migrate) {
			dprintf(say, "%s\n", copy[i].path);
			CHECK(!"set-id bits");
		}
		extra += !copy[i].used;
	}
	/* Only the directories of filesets themselves */
	if (rc == 0 && extra != (cur->tru64 ? s->nset : 0) && !migrate) {
		for (i = 0; i < ncopy; i++)
			if (!copy[i].used)
				dprintf(say, "%s: %s is new\n", cur->name,
				    copy[i].path);
		CHECK(!"more files than on the volume");
	}
	silent(s, dir, have, rc);
}

/* ------------------------------------------------------------------ */

static void
clear(void)
{
	uint32_t i;

	for (i = 0; i < ncopy; i++)
		free(copy[i].path);
	ncopy = 0;
	/* Only what is in the new directory of get_dir(), and no link is
	 * followed */
	if (look(true))
		CHECK(rmdir(target) == 0);
}

/* The process that has made it cleans up */
static pid_t owner;

static void
finish(void)
{
	char path[160];

	if (getpid() != owner)
		return;
	clear();
	(void)snprintf(path, sizeof(path), "%s/none", tmp);
	(void)rmdir(path);
	(void)rmdir(tmp);
}

static void
get_dir(void)
{
	const char *dir = getenv("ADVFS_FUZZ_TMP");
	char path[160];

	want_data = true;
	if (tmp[0] != '\0')
		return;
	(void)snprintf(tmp, sizeof(tmp), "%s/fuzz_copy.XXXXXX",
	    dir != NULL ? dir : "/dev/shm");
	CHECK(mkdtemp(tmp) != NULL);
	(void)snprintf(target, sizeof(target), "%s/target", tmp);
	(void)snprintf(path, sizeof(path), "%s/none", tmp);
	/* Also what the program writes to its current directory would be found */
	CHECK(mkdir(path, 0700) == 0 && chdir(path) == 0);
	owner = getpid();
	(void)atexit(finish);
}

/* Nothing is next to the target but what get_dir() has made */
static void
look_around(void)
{
	struct dirent **de;
	int n;

	n = scandir(tmp, &de, NULL, alphasort);
	CHECK(n == 3 || n == 4);
	while (n)
		free(de[--n]);
	free(de);
	n = scandir(".", &de, NULL, alphasort);
	CHECK(n == 2);
	while (n)
		free(de[--n]);
	free(de);
}

static int
run_copy(bool migrate)
{
	char name[] = "copy", a1[] = "-S", a2[] = "-ai", a3[] = "-aid", v[] = "-V";
	char *argv[4 + 2 * MAX_VOL];
	int argc = 0, rc;
	uint32_t i;

	out_clear();
	argv[argc++] = name;
	if (migrate) {
		argv[argc++] = cur->tru64 ? a3 : a2;
		for (i = 1; i < cur->nvol; i++) {
			argv[argc++] = v;
			argv[argc++] = cur->vol[i].path;
		}
		argv[argc++] = cur->vol[0].path;
		argv[argc++] = target;
		CHECK(mkdir(target, 0755) == 0);
		migrate_reset();
	} else {
		argv[argc++] = a1;
		argv[argc++] = target;
		for (i = 0; i < cur->nvol; i++)
			argv[argc++] = cur->vol[i].path;
	}
	argv[argc] = NULL;
	guard = true;
	rc = migrate ? migrate_main(argc, argv) : fsck_main(argc, argv);
	guard = false;
	out_read();
	CHECK(rc == 0 || rc == 4 || rc == 8);
	return rc;
}

/* Two copies of a volume without damage. Only special files can be left out. */
static void
no_damage(void)
{
	const struct one *o;
	uint32_t i, k, links = 0;
	int rc;

	for (i = 0; i < 2; i++) {
		clear();
		rc = run_copy(i);
		CHECK(rc == 0 || rc == 4);
		read_tags();
		CHECK(look(false));
		if (ncopy)
			qsort(copy, ncopy, sizeof(*copy), file_cmp);
		for (k = 0; k < cur->good->n; k++) {
			o = &cur->good->f[k];
			/* Some of Tru64 have attributes that are damaged */
			if (!cur->tru64 && told[o->tag / 8] >> o->tag % 8 & 1 &&
			    (o->dir || S_ISREG(o->attr.mode) ||
			    S_ISLNK(o->attr.mode))) {
				dprintf(say, "%s: %s (tag %u)\n", cur->name,
				    o->path, o->tag);
				CHECK(!"a message about a good file");
			}
			links += !o->dir && o->attr.nlink > 1;
		}
		compare(cur->good, rc, i);
	}
	clear();
	if (getenv("SHOW") != NULL)
		dprintf(say, "%s: %u links\n", cur->name, links);
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct in in = { data, size };
	struct snap *s;
	uint32_t what, i;
	bool migrate;
	int rc;

	for (i = 0; i < size && i < 200; i++)
		(void)sprintf(input + 4 * i, "%3u ", data[i]);
	what = get(&in, 1);
	cur = &img[what % nimg];
	if (!cur->ready)
		get_ready();
	migrate = get(&in, 1) & 1;
	for (i = 0; i < 12 && in.n; i++)
		damage(&in);

	/* sweep_copy goes on after a failure */
	clear();
	rc = run_copy(migrate);
	read_tags();
	if (getenv("SHOW") != NULL)
		dprintf(say, "%s: exit %d, %s\n", cur->name, rc,
		    migrate ? "migrate" : "-S");
	look_around();
	if (look(false) && ncopy)
		qsort(copy, ncopy, sizeof(*copy), file_cmp);
	s = snap_take(null);
	if (s != NULL && rc != 8)
		compare(s, rc, migrate);
	snap_free(s);
	clear();
	for (i = 0; i < cur->nvol; i++)
		vol_reset(&cur->vol[i]);
	return 0;
}
