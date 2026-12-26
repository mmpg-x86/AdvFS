/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_old.c -- read, check and repair damaged volumes of the old formats
 *
 * Takes the volumes of ADVFS_FUZZ_IMAGES, a directory: ours up to version 4, and
 * those with the format of Tru64. Nothing is ever written to these files. All writes
 * stay in memory, and are an error if a volume is only read.
 *
 * With libFuzzer the input says which volume, what to do with it, then damage. Each
 * piece of damage changes something in one of the pages that the tools read, but not
 * in the contents of files: a number, mostly, or a sector, an mcell, the blocks of a
 * file, a name, or where a symbolic link leads to.
 *
 * Built with -DSWEEP it is a program that has a list of all such damage: a few wrong
 * values for each number, and more, in a mixed but fixed order. It uses count inputs
 * from it, one piece of damage each:
 *
 *	sweep_old <volume, from 0> <first> <step> <count>
 *
 * What has to hold:
 * - No crash, no access out of bounds, and an end in a short time.
 * - A check, and all that reads a volume of Tru64, writes nothing.
 * - A file or directory that can be read on the damaged volume as it was before the
 *   damage has the same number after a repair, and the same contents, mode, owner and
 *   time. That is so without a name too. A name that is good stays.
 * - After a repair that says it is complete, a check finds nothing, and a second
 *   repair writes nothing. If something is left, it is of a kind that no repair can
 *   put right, and a second repair changes nothing for a user.
 * - A volume without damage can be read, and stays as it is.
 *
 * fuzz_copy.c uses most of this for programs that copy the files.
 */

#define _GNU_SOURCE
#include <sys/file.h>
#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "advfs_t64.h"

#define main fsck_main
#include "../../tools/fsck/main.c"
#undef main

#define PG	ADVFS_PGSZ
#define MAX_VOL	2U
#define MAX_IMG	32U
#define MAX_STR	64U
#define MAX_SET	40U

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerInitialize(int *argc, char ***argv);

static int say = 2;	/* the real stderr */

#define CHECK(x) do {							\
	if (!(x)) {							\
		dprintf(say, "%s:%d: wrong: %s\n", __FILE__, __LINE__, #x); \
		abort();						\
	}								\
} while (0)

/* ------------------------------------------------------------------ */
/* Volumes in memory                                                  */
/* ------------------------------------------------------------------ */

struct vol {
	char		path[256];
	ino_t		ino;
	const uint8_t	*base;		/* the file, never changed */
	uint32_t	pages;
	uint8_t		**now;		/* pages that are not as in the file */
	uint64_t	*sum;		/* of pages in the file, 0: not known */
	uint8_t		*meta;		/* pages that the tools read */
	uint8_t		*log;		/* pages of the journal */
	uint32_t	*list;		/* those that have damage or changes */
	uint32_t	nlist;
};

struct image {
	char		name[64];
	struct vol	vol[MAX_VOL];
	uint32_t	nvol;
	bool		tru64;
	bool		ready;
	struct {
		uint32_t	v, page;
	}		*hit;		/* where damage goes */
	uint32_t	nhit;
	struct {
		uint32_t	v, page, at;
	}		*ext;		/* extents of files */
	uint32_t	next;
	struct {
		uint32_t	v, page, at, len;
		bool		entry;	/* of a directory */
	}		str[MAX_STR];	/* names, and targets of links */
	uint32_t	nstr;
	struct snap	*good;
};

static struct image img[MAX_IMG];
static uint32_t nimg;
static struct image *cur;
static bool may_write;		/* or it is an error */
static uint32_t nleft;	/* so many times -y could not repair all */
static uint32_t nwrite, nlog;	/* pages, and those of the journal in it */
static bool want_data;		/* for fuzz_copy.c */
static bool learn;		/* remember which pages are read */
static uint64_t *known;		/* the sum of the last page that was read, if it is
				 * as in the file */

static struct vol *
find_vol(int fd)
{
	struct stat st;
	uint32_t i;

	CHECK(fstat(fd, &st) == 0);
	for (i = 0; i < cur->nvol; i++)
		if (cur->vol[i].ino == st.st_ino)
			return &cur->vol[i];
	return NULL;
}

static const uint8_t *
page_now(const struct vol *v, uint32_t p)
{
	return v->now[p] != NULL ? v->now[p] : v->base + (size_t)p * PG;
}

static uint8_t *
page_change(struct vol *v, uint32_t p)
{
	if (v->now[p] == NULL) {
		v->now[p] = malloc(PG);
		CHECK(v->now[p] != NULL);
		memcpy(v->now[p], v->base + (size_t)p * PG, PG);
		v->list[v->nlist++] = p;
	}
	return v->now[p];
}

/* All pages are as in the file again */
static void
vol_reset(struct vol *v)
{
	while (v->nlist) {
		uint32_t p = v->list[--v->nlist];

		free(v->now[p]);
		v->now[p] = NULL;
	}
}

static int
mem_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	struct vol *v = find_vol(*(const int *)ctx);
	uint8_t *to = buf;

	CHECK(v != NULL);
	if (off + len > (uint64_t)v->pages * PG)
		return ADVFS_E_IO;
	if (off % PG == 0 && len == PG && v->now[off / PG] == NULL)
		known = &v->sum[off / PG];
	while (len) {
		size_t at = off % PG, n = PG - at < len ? PG - at : len;

		if (learn)
			v->meta[off / PG] = 1;
		memcpy(to, page_now(v, (uint32_t)(off / PG)) + at, n);
		to += n;
		off += n;
		len -= n;
	}
	return ADVFS_E_OK;
}

static int
mem_write(void *ctx, uint64_t off, const void *buf, size_t len)
{
	struct vol *v = find_vol(*(const int *)ctx);
	const uint8_t *from = buf;

	CHECK(may_write);
	CHECK(!cur->tru64);
	CHECK(v != NULL);
	CHECK(off + len <= (uint64_t)v->pages * PG);
	while (len) {
		size_t at = off % PG, n = PG - at < len ? PG - at : len;
		uint32_t p = (uint32_t)(off / PG);

		if (memcmp(page_now(v, p) + at, from, n) != 0) {
			memcpy(page_change(v, p) + at, from, n);
			nwrite++;
			nlog += v->log[p];
		}
		from += n;
		off += n;
		len -= n;
	}
	return ADVFS_E_OK;
}

static int
mem_flush(void *ctx)
{
	(void)ctx;
	return ADVFS_E_OK;
}

/* Several fuzzers can use the same files, as they write nothing */
int
flock(int fd, int op)
{
	(void)fd;
	(void)op;
	return 0;
}

/* In place of advfs_io_posix.c */
void
advfs_io_posix_init(advfs_io_ops_t *io, int *fdp)
{
	io->read = mem_read;
	io->write = mem_write;
	io->flush = mem_flush;
	io->ctx = fdp;
}

bool
advfs_io_posix_std(void)
{
	return true;
}

uint64_t
advfs_io_posix_size(int fd)
{
	struct stat st;

	return fstat(fd, &st) == 0 ? (uint64_t)st.st_size : 0;
}

uint64_t
advfs_io_posix_probe(int fd)
{
	return advfs_io_posix_size(fd);
}

int
advfs_io_posix_discard(int fd, uint64_t off, uint64_t len)
{
	(void)fd;
	(void)off;
	(void)len;
	return ENOTSUP;
}

/* ------------------------------------------------------------------ */
/* All files of a volume                                              */
/* ------------------------------------------------------------------ */

struct one {
	char		*path;
	uint32_t	sum;		/* contents and attributes */
	uint32_t	tag;
	bool		ok;		/* could be read */
	bool		dir;
	char		*target;	/* of a link, only while learning */
	uint32_t	set;		/* the fileset */
	uint32_t	data, props;	/* only size and contents, and only
					 * extended attributes */
	bool		open, has_attr;
	bool		moved;		/* its directory is lost */
	advfs_attr_t	attr;
};

struct snap {
	struct one	*f;
	uint32_t	n, max;
	uint8_t		*seen;		/* directories by tag */
	uint32_t	nseen;
	const advfs_src_t *src;
	char		path[8192];
	size_t		len;
	uint32_t	depth, bad;
	bool		moved;
	char		*set[MAX_SET];	/* names of the filesets */
	bool		clone[MAX_SET];
	uint32_t	nset;
};

static uint32_t
mix(uint32_t sum, uint32_t a, uint32_t b)
{
	uint64_t x = ((uint64_t)sum << 32 | a) * 0x9E3779B97F4A7C15ULL + b;

	x ^= x >> 29;
	x *= 0xBF58476D1CE4E5B9ULL;
	return (uint32_t)(x ^ x >> 32) | 1U;
}

static uint32_t
page_sum(const uint8_t *p)
{
	uint64_t x = 0, w;
	uint32_t i;

	for (i = 0; i < PG; i += 8) {
		memcpy(&w, p + i, 8);
		x = (x ^ w) * 0x9E3779B97F4A7C15ULL;
		x ^= x >> 31;
	}
	return (uint32_t)(x ^ x >> 32);
}

/* The sum of a file. Only pages with something count, so holes and zeros are the
 * same. *ok: all of it could be read. */
static uint32_t
file_sum(struct snap *s, const advfs_file_t *f, bool *ok)
{
	const bool dir = S_ISDIR(f->attr.mode);
	uint32_t sum = mix(1, f->attr.mode, f->attr.uid), i, k;
	uint8_t buf[PG];

	sum = mix(sum, f->attr.gid, (uint32_t)f->attr.flags);
	if (!dir) {
		sum = mix(sum, (uint32_t)f->attr.mtime, f->attr.rdev);
		sum = mix(sum, (uint32_t)f->attr.size,
		    (uint32_t)((uint64_t)f->attr.size >> 32));
	}
	*ok = f->has_attr && f->map.err == ADVFS_MAP_OK && (want_data ||
	    f->map.odd == NULL);
	for (i = 0; i < f->map.nrun && !dir; i++) {
		const advfs_run_t *r = &f->map.run[i];
		const uint32_t cnt = r->cnt < 100000 ? r->cnt : 100000;

		for (k = 0; r->blk != ADVFS_XTNT_TERM && k < cnt; k++) {
			uint64_t one;

			known = NULL;
			if (s->src->op->read(s->src, r, k, buf) !=
			    ADVFS_E_OK) {
				*ok = false;
				break;
			}
			one = known ? *known : 0;
			if (one == 0)
				one = page_sum(buf) | 1ULL << 32;
			if (known)
				*known = one;
			if ((uint32_t)one)
				sum = mix(sum, r->page + k, (uint32_t)one);
		}
	}
	return sum;
}

/* What a copy of the file has: nothing behind its end, and no holes */
static uint32_t
data_sum(struct snap *s, const advfs_file_t *f)
{
	uint32_t sum = mix(2, (uint32_t)f->attr.size,
	    (uint32_t)((uint64_t)f->attr.size >> 32)), i, k;
	char target[PG + 1];
	uint8_t buf[PG];

	if (S_ISLNK(f->attr.mode)) {
		memset(target, 0, sizeof(target));
		(void)s->src->op->symlink(s->src, f, target);
		/* It ends here also if there is more */
		if (f->attr.size >= 0 && f->attr.size < (int64_t)PG)
			target[f->attr.size] = '\0';
		return mix(sum, 0, advfs_crc32c(target, strlen(target)));
	}
	for (i = 0; i < f->map.nrun && S_ISREG(f->attr.mode); i++) {
		const advfs_run_t *r = &f->map.run[i];

		for (k = 0; r->blk != ADVFS_XTNT_TERM && k < r->cnt; k++) {
			const int64_t pos = (int64_t)(r->page + k) * PG;
			uint32_t one;

			if (pos >= f->attr.size || s->src->op->read(s->src, r,
			    k, buf) != ADVFS_E_OK)
				break;
			if (f->attr.size - pos < (int64_t)PG)
				memset(buf + (f->attr.size - pos), 0,
				    PG - (size_t)(f->attr.size - pos));
			one = page_sum(buf);
			if (one)
				sum = mix(sum, r->page + k, one);
		}
	}
	return sum;
}

static void snap_dir(struct snap *s, const advfs_file_t *dir);

static int
snap_name(const advfs_dirent_t *de, void *arg)
{
	struct snap *s = arg;
	const size_t len = s->len;
	const bool was = learn;
	struct one *o;
	advfs_file_t f;

	if (strcmp(de->name, ".") == 0 || strcmp(de->name, "..") == 0)
		return 0;
	if (s->n >= 200000 || len + de->namelen + 2 > sizeof(s->path))
		return 1;
	if (s->n == s->max) {
		s->max = s->max * 2 + 64;
		s->f = realloc(s->f, s->max * sizeof(*s->f));
		CHECK(s->f != NULL);
	}
	s->path[len] = '/';
	memcpy(s->path + len + 1, de->name, de->namelen);
	s->len = len + 1 + de->namelen;
	s->path[s->len] = '\0';
	o = &s->f[s->n++];
	memset(o, 0, sizeof(*o));
	o->path = strdup(s->path);
	o->tag = de->tag.num;
	o->set = s->nset;
	o->moved = s->moved;
	if (s->src->op->open(s->src, de->tag.num, &f) == ADVFS_E_OK) {
		advfs_props_t p;

		learn = was && !S_ISREG(f.attr.mode);
		o->dir = S_ISDIR(f.attr.mode);
		o->sum = file_sum(s, &f, &o->ok);
		o->open = f.tag.seq == de->tag.seq;
		o->has_attr = f.has_attr;
		o->attr = f.attr;
		if (want_data)
			o->data = data_sum(s, &f);
		learn = was;
		if (s->src->op->props(s->src, &f, &p) == ADVFS_E_OK) {
			uint32_t i, all = 0;

			/* In any order */
			for (i = 0; i < p.nprop; i++)
				if (p.prop[i].bad == NULL && p.prop[i].value)
					all += mix(advfs_crc32c(p.prop[i].name,
					    p.prop[i].namelen), 0, advfs_crc32c(
					    p.prop[i].value,
					    p.prop[i].valuelen));
			o->sum = mix(o->sum, all, 0);
			o->props = all;
			advfs_props_free(&p);
		}
		if (S_ISLNK(f.attr.mode)) {
			char target[PG + 1];

			memset(target, 0, sizeof(target));
			(void)s->src->op->symlink(s->src, &f, target);
			if (was)
				o->target = strdup(target);
		}
		if (o->dir && s->depth < 200) {
			const bool m = s->moved;

			s->moved = m || !o->open;
			/* o can be at another place after this */
			snap_dir(s, &f);
			s->moved = m;
		}
	}
	advfs_file_close(&f);
	s->len = len;
	return 0;
}

static void
snap_dir(struct snap *s, const advfs_file_t *dir)
{
	const uint32_t t = dir->tag.num;
	uint32_t bad = 0;

	if (t / 8 < s->nseen) {
		if (s->seen[t / 8] >> t % 8 & 1)
			return;
		s->seen[t / 8] |= (uint8_t)(1U << t % 8);
	} else {
		return;
	}
	s->depth++;
	(void)s->src->op->walk(s->src, dir, snap_name, s, &bad);
	s->bad += bad;
	s->depth--;
}

static int
one_cmp(const void *a, const void *b)
{
	const struct one *x = a, *y = b;

	return x->sum < y->sum ? -1 : x->sum > y->sum ? 1 :
	    strcmp(x->path, y->path);
}

/* Files of the good volume that are there, but have lost their names. They are "/#"
 * and the number then. */
static void
snap_nameless(struct snap *s)
{
	uint32_t i, k;

	for (i = 0; cur->good != NULL && i < cur->good->n; i++) {
		const uint32_t tag = cur->good->f[i].tag;
		advfs_dirent_t de;
		advfs_file_t f;

		for (k = 0; k < s->n && s->f[k].tag != tag; k++)
			;
		if (k < s->n)
			continue;
		memset(&de, 0, sizeof(de));
		/* Not one that was deleted, before the journal ends */
		if (s->src->op->open(s->src, tag, &f) == ADVFS_E_OK &&
		    !(f.has_attr && advfs_attr_deleted(&f.attr))) {
			de.tag = f.tag;
			de.namelen = (uint32_t)snprintf(de.name,
			    sizeof(de.name), "#%u", tag);
			s->len = 0;
			s->moved = true;
			(void)snap_name(&de, s);
			s->moved = false;
		}
		advfs_file_close(&f);
	}
}

static struct snap *
snap_new(void)
{
	struct snap *s = calloc(1, sizeof(*s));

	CHECK(s != NULL);
	s->nseen = 1U << 20;
	s->seen = calloc(1, s->nseen);
	CHECK(s->seen != NULL);
	return s;
}

static void
snap_src(struct snap *s, const advfs_src_t *src)
{
	advfs_file_t root;

	s->src = src;
	s->len = 0;
	if (src->op->open(src, ADVFS_TAG_ROOT, &root) == ADVFS_E_OK)
		snap_dir(s, &root);
	advfs_file_close(&root);
}

static void
snap_free(struct snap *s)
{
	uint32_t i;

	if (s == NULL)
		return;
	for (i = 0; i < s->n; i++) {
		free(s->f[i].path);
		free(s->f[i].target);
	}
	for (i = 0; i < s->nset; i++)
		free(s->set[i]);
	free(s->f);
	free(s->seen);
	free(s);
}

static void
no_gap(void *arg, uint32_t tag)
{
	(void)arg;
	(void)tag;
}

static void
find_journal(const advfs_dom_t *dom)
{
	uint32_t i, r, p;

	for (i = 0; i < dom->nvol && i < cur->nvol; i++) {
		const advfs_map_t *m = &dom->vol[i].rsv[ADVFS_RSV_LOG];

		for (r = 0; r < m->nrun; r++)
			for (p = 0; m->run[r].blk != ADVFS_XTNT_TERM &&
			    p < m->run[r].cnt; p++)
				if (m->run[r].blk + p < cur->vol[i].pages)
					cur->vol[i].log[m->run[r].blk + p] = 1;
	}
}

/* What a user can read. NULL if the volume is refused. */
static struct snap *
snap_take(FILE *null)
{
	char *path[MAX_VOL];
	struct snap *s = NULL;
	advfs_dom_t dom;
	uint32_t i;

	for (i = 0; i < cur->nvol; i++)
		path[i] = cur->vol[i].path;
	if (advfs_dom_open(&dom, path, (int)cur->nvol, ADVFS_DOM_TRU64 |
	    ADVFS_DOM_NEWER) != ADVFS_E_OK)
		return NULL;
	s = snap_new();
	if (dom.tru64) {
		advfs_t64_t t;

		if (advfs_t64_open(&t, &dom, null) == ADVFS_E_OK) {
			for (i = 0; i < t.nset && i < MAX_SET; i++) {
				memset(s->seen, 0, s->nseen);
				snap_src(s, &t.set[i].src);
				s->clone[i] = t.set[i].orig_tag != 0;
				s->set[s->nset++] = strdup(t.set[i].name);
			}
			if (t.nset && !learn) {
				uint32_t nerr, nlost;

				(void)t.set[0].src.op->gaps(&t.set[0].src,
				    no_gap, NULL, &nerr, &nlost);
			}
			advfs_t64_close(&t);
		}
	} else {
		advfs_src_t src;

		if (learn)
			find_journal(&dom);
		(void)advfs_src_init(&src, &dom, null);
		snap_src(s, &src);
		snap_nameless(s);
	}
	advfs_dom_discard(&dom);
	advfs_dom_close(&dom);
	if (s->n)
		qsort(s->f, s->n, sizeof(*s->f), one_cmp);
	return s;
}

/* ------------------------------------------------------------------ */

static FILE *null;
static char input[1024];	/* as text */

#ifdef COPY
static void get_dir(void);
#endif
static void no_damage(void);

static char *out;		/* what the program has said */

static void
out_clear(void)
{
	(void)fflush(stdout);
	CHECK(ftruncate(1, 0) == 0);
}

static void
out_read(void)
{
	struct stat st;

	(void)fflush(stdout);
	CHECK(fstat(1, &st) == 0);
	out = realloc(out, (size_t)st.st_size + 1);
	CHECK(out != NULL);
	CHECK(pread(1, out, (size_t)st.st_size, 0) == st.st_size);
	out[st.st_size] = '\0';
	if (getenv("SHOW") != NULL)
		dprintf(say, "%s\n", out);
}

static int
fsck(const char *how, bool writes)
{
	char prog[] = "fsck_advfs", opt[4];
	char *argv[2 + MAX_VOL + 1] = { prog, opt };
	uint32_t i;
	int rc;

	(void)snprintf(opt, sizeof(opt), "%s", how);
	for (i = 0; i < cur->nvol; i++)
		argv[2 + i] = cur->vol[i].path;
	may_write = writes;
	nwrite = nlog = 0;
	out_clear();
	rc = fsck_main((int)(2 + cur->nvol), argv);
	may_write = false;
	out_read();
	CHECK(rc == 0 || rc == 1 || rc == 4 || rc == 8);
	return rc;
}

/* The numbers of blocks in the BMT, with which files can get the blocks of others */
static void
find_extents(void)
{
	uint32_t i, c, k, max = 0;

	for (i = 0; i < cur->nhit; i++) {
		const struct vol *v = &cur->vol[cur->hit[i].v];
		const advfs_bmt_page_t *pg = (const advfs_bmt_page_t *)
		    (v->base + (size_t)cur->hit[i].page * PG);

		if (advfs_bmt_page_validate(pg) != ADVFS_E_OK)
			continue;
		for (c = 0; c < ADVFS_BSPG_CELLS; c++)
			for (k = 0; k + 8 <= ADVFS_BSC_R_SZ; k += 4) {
				uint32_t blk;

				memcpy(&blk, pg->bsMCA[c].bsMR0 + k, 4);
				blk = ADVFS_R32(blk);
				/* A block that has something, and is no
				 * metadata */
				if (blk < 32 || blk >= v->pages ||
				    v->meta[blk] ||
				    page_sum(v->base + (size_t)blk * PG) == 0)
					continue;
				if (cur->next == max) {
					max = max * 2 + 64;
					cur->ext = realloc(cur->ext, max *
					    sizeof(*cur->ext));
					CHECK(cur->ext != NULL);
				}
				cur->ext[cur->next].v = cur->hit[i].v;
				cur->ext[cur->next].page = cur->hit[i].page;
				cur->ext[cur->next++].at = (uint32_t)
				    (pg->bsMCA[c].bsMR0 + k -
				    (const uint8_t *)pg);
			}
	}
}

static void
add_string(uint32_t hit, size_t at, size_t len, bool entry)
{
	uint32_t i;

	for (i = 0; i < cur->nstr; i++)
		if (cur->str[i].v == cur->hit[hit].v &&
		    cur->str[i].page == cur->hit[hit].page &&
		    cur->str[i].at == at)
			return;
	if (i == MAX_STR || len == 0)
		return;
	cur->str[i].v = cur->hit[hit].v;
	cur->str[i].page = cur->hit[hit].page;
	cur->str[i].at = (uint32_t)at;
	cur->str[i].len = (uint32_t)len;
	cur->str[i].entry = entry;
	cur->nstr++;
}

/* All places of a text in the metadata */
static void
find_text(const char *text)
{
	const size_t len = strlen(text);
	uint32_t i;

	for (i = 0; i < cur->nhit && len > 2; i++) {
		const uint8_t *c = cur->vol[cur->hit[i].v].base +
		    (size_t)cur->hit[i].page * PG;
		const uint8_t *p = memmem(c, PG, text, len);

		if (p != NULL)
			add_string(i, (size_t)(p - c), len, false);
	}
}

/* The first and the last names in each directory, where links lead to, and the
 * names of filesets */
static void
find_strings(void)
{
	advfs_dirent_t de;
	uint32_t i, off, n;

	for (i = 0; i < cur->good->nset; i++)
		find_text(cur->good->set[i]);
	for (i = 0; i < cur->good->n && i < 100; i++)
		if (cur->good->f[i].target != NULL)
			find_text(cur->good->f[i].target);
	for (i = 0; i < cur->nhit; i++) {
		const uint8_t *c = cur->vol[cur->hit[i].v].base +
		    (size_t)cur->hit[i].page * PG;
		int rc = 0;

		for (off = 0; off < ADVFS_DIR_USABLE_SZ; off += de.size)
			if ((rc = advfs_dirent_decode(c, off, &de)) < 0)
				break;
		if (rc < 0)
			continue;
		for (off = n = 0; off < ADVFS_DIR_USABLE_SZ && n < 8;
		    off += de.size)
			if (advfs_dirent_decode(c, off, &de) == 1) {
				add_string(i, off + 8U, de.namelen, true);
				n++;
			}
	}
}

/* Which pages do the tools read? That is where damage goes. */
static void
get_ready(void)
{
	uint32_t i, p, n = 0;

#ifdef COPY
	get_dir();
#endif
	learn = true;
	(void)fsck("-n", false);
	cur->good = snap_take(null);
	learn = false;
	CHECK(cur->good != NULL && cur->good->n > 1);
	for (i = 0; i < cur->nvol; i++)
		for (p = 0; p < cur->vol[i].pages; p++)
			n += cur->vol[i].meta[p];
	cur->hit = calloc(n, sizeof(*cur->hit));
	CHECK(cur->hit != NULL);
	for (i = 0; i < cur->nvol; i++)
		for (p = 0; p < cur->vol[i].pages; p++) {
			const uint8_t *c = cur->vol[i].base + (size_t)p * PG;

			/* Damage in the contents of a file is not for us */
			if (!cur->vol[i].meta[p] || page_sum(c) == 0)
				continue;
			cur->hit[cur->nhit].v = i;
			cur->hit[cur->nhit++].page = p;
		}
	if (!cur->tru64)
		find_extents();
	find_strings();
	cur->ready = true;
	no_damage();
	if (getenv("SHOW") != NULL) {
		uint32_t ok = 0;

		for (i = 0; i < cur->good->n; i++)
			ok += cur->good->f[i].ok;
		dprintf(say, "%s: %u pages, %u extents, %u names, %u files, %u can be read, -n: %d\n",
		    cur->name, cur->nhit, cur->next, cur->nstr, cur->good->n, ok, fsck("-n", false));
	}
}

struct in {
	const uint8_t	*p;
	size_t		n;
};

static uint32_t
get(struct in *in, uint32_t bytes)
{
	uint32_t x = 0;

	for (; bytes; bytes--) {
		x = x << 8 | (in->n ? *in->p : 0);
		if (in->n) {
			in->p++;
			in->n--;
		}
	}
	return x;
}

static void
damage_page(struct in *in, uint32_t how)
{
	uint32_t i = get(in, 2) % cur->nhit, at = get(in, 2) % PG, k, x = 0;
	const uint32_t len = 1U << (how >> 3 & 3) % 3;	/* 1, 2, 4 */
	uint8_t *p = page_change(&cur->vol[cur->hit[i].v], cur->hit[i].page);
	const uint8_t *q;

	at &= ~(len - 1);
	/* Mostly something that is there already */
	for (k = 0; how & 0x60 && k < PG / len && !p[at] &&
	    memcmp(p + at, "\0\0\0", len) == 0; k++)
		at = (at + len) % PG;
	memcpy(&x, p + at, len);
	switch (how & 7) {
	case 0:
		x ^= 1U << get(in, 1) % (8 * len);
		break;
	case 1:
		x += get(in, 1) - 8U;
		break;
	case 2:
		x = get(in, len);
		break;
	case 3:
		/* From somewhere else in the page */
		k = get(in, 2) % PG & ~(len - 1);
		memcpy(&x, p + k, len);
		break;
	case 4:
		x = (uint32_t)-1 - get(in, 1) % 3;
		break;
	case 5:
		/* A sector that was not written, or not here */
		at &= ~511U;
		k = get(in, 2);
		i = k >> 1 & 1 ? k % cur->nhit : i;
		q = page_now(&cur->vol[cur->hit[i].v], cur->hit[i].page);
		if (k & 1)
			memset(p + at, 0, 512);
		else
			memmove(p + at, q + (k >> 8) % 16 * 512, 512);
		return;
	case 6:
		/* The whole page */
		k = get(in, 2);
		q = page_now(&cur->vol[cur->hit[k % cur->nhit].v],
		    cur->hit[k % cur->nhit].page);
		if (how & 0x80)
			memset(p, 0, PG);
		else
			memmove(p, q, PG);
		return;
	case 7:
		/* An mcell or another structure in place of another */
		k = get(in, 2) % (PG - 292) & ~3U;
		at = at % (PG - 292) & ~3U;
		memmove(p + at, p + k, 292);
		return;
	}
	memcpy(p + at, &x, len);
}

static void
damage_extent(struct in *in)
{
	const uint32_t to = get(in, 2) % cur->next, from = get(in, 2) % cur->next;
	const uint32_t less = get(in, 1);
	const uint8_t *q = page_now(&cur->vol[cur->ext[from].v],
	    cur->ext[from].page) + cur->ext[from].at;
	uint8_t *p = page_change(&cur->vol[cur->ext[to].v], cur->ext[to].page) +
	    cur->ext[to].at;
	uint32_t x;

	memcpy(&x, q, 4);
	x = ADVFS_W32(ADVFS_R32(x) + (less < 32 ? less - 8 : 0));
	memcpy(p, &x, 4);
}

/* Names that would lead out of a directory, two files with one name, or links to
 * somewhere else */
static void
damage_string(struct in *in, uint32_t how)
{
	static const char byte[] = "/.\0\n\\\001\377:";
	static const char *const text[] = { "../", "/", ".", "a/", "./", "../x",
	    "/dev/shm/", "x/../../" };
	static const char *const name[] = { "..", ".", "/", "a/b", "../x", "",
	    "x", "lost+found" };
	const uint32_t n = get(in, 1) % cur->nstr, k = get(in, 1);
	const uint32_t len = cur->str[n].len;
	uint8_t *p = page_change(&cur->vol[cur->str[n].v], cur->str[n].page) +
	    cur->str[n].at;
	const char *t;
	uint32_t i, new;

	switch (how & 3) {
	case 0:
		p[(k >> 3) % len] = (uint8_t)byte[k % 8];
		break;
	case 1:
		t = text[k % 8];
		for (i = 0; i < len; i++)
			p[i] = (uint8_t)t[i % strlen(t)];
		break;
	case 2:
		/* That of another one */
		for (i = 1; i < cur->nstr; i++) {
			new = (n + k + i) % cur->nstr;
			if (new != n && cur->str[new].len == len) {
				memmove(p, page_now(&cur->vol[cur->str[new].v],
				    cur->str[new].page) + cur->str[new].at,
				    len);
				break;
			}
		}
		break;
	case 3:
		/* A shorter one. The number of the file is behind the name of
		 * an entry. */
		t = name[k % 8];
		new = (uint32_t)strlen(t);
		if (new > len)
			break;
		if (cur->str[n].entry) {
			const uint16_t x = ADVFS_W16((uint16_t)new);
			uint8_t tag[8];

			memcpy(tag, p - 8 + ADVFS_DIR_ENTRY_TAG_OFF(len), 8);
			memcpy(p - 2, &x, 2);
			memset(p, 0, len);
			memcpy(p - 8 + ADVFS_DIR_ENTRY_TAG_OFF(new), tag, 8);
		} else {
			memset(p, 0, len);
		}
		memcpy(p, t, new);
		break;
	}
}

static void
damage(struct in *in)
{
	const uint32_t how = get(in, 1);

	if (how >= 0xE0 && how < 0xF0 && cur->nstr) {
		damage_string(in, how);
		return;
	}
	if (how >= 0xF0 && cur->next) {
		damage_extent(in);
		return;
	}
	damage_page(in, how);
}

#ifndef COPY
/* A file or a directory by its number, with what it had, and with this name if path
 * is not NULL */
static const struct one *
has(const struct snap *s, const struct one *o, const char *path)
{
	uint32_t lo = 0, hi = s->n;

	while (lo < hi) {
		const uint32_t mid = (lo + hi) / 2;

		if (s->f[mid].sum < o->sum)
			lo = mid + 1;
		else
			hi = mid;
	}
	/* Many files can have the same sum */
	for (; lo < s->n && s->f[lo].sum == o->sum; lo++) {
		const struct one *f = &s->f[lo];

		if (f->ok && f->tag == o->tag && (path == NULL ||
		    strcmp(f->path, path) == 0))
			return f;
	}
	return NULL;
}

/* Whether a file has no name, see snap_nameless() */
static bool
nameless(const struct one *o)
{
	return strncmp(o->path, "/#", 2) == 0;
}

static bool
twice(const struct snap *s, const char *path)
{
	uint32_t i, n = 0;

	for (i = 0; i < s->n; i++)
		n += strcmp(s->f[i].path, path) == 0;
	return n > 1;
}

/* Whether a repair has lost something that was good before the damage, and that the
 * damage has not hurt */
static void
lost(const struct snap *before, const struct snap *after, bool same_name,
    int rc)
{
	uint32_t i;

	for (i = 0; i < cur->good->n; i++) {
		const struct one *o = &cur->good->f[i], *was, *is;
		bool name = true;

		if (!o->ok)
			continue;
		was = has(before, o, o->path);
		if (was == NULL) {
			/* The damage has hurt only its name */
			was = has(before, o, NULL);
			name = false;
		}
		if (was == NULL)
			continue;
		is = has(after, o, same_name && name ? o->path : NULL);
		/* Every file has a name after a repair, if only in lost+found.
		 * The safe repairs may leave one without, and exit 8 is no repair. */
		if (is == NULL || (nameless(is) && rc != 8 &&
		    !(same_name && rc == 4))) {
			dprintf(say, "%s: %s (tag %u) is lost, exit %d\n",
			    cur->name, o->path, o->tag, rc);
			CHECK(!"a good file is lost");
		}
		/* An intact name stays too, also one of more, but one of two
		 * that are the same has to go. If something is left, a
		 * directory can have two places. */
		if (rc <= 1 && name && was->open && !was->moved &&
		    has(after, o, o->path) == NULL && !twice(before, o->path)) {
			dprintf(say, "%s: %s (tag %u) is now %s, exit %d\n",
			    cur->name, o->path, o->tag, is->path, rc);
			CHECK(!"a good name is lost");
		}
	}
}

/* Whether nothing at all has changed for a user */
static bool
same(const struct snap *a, const struct snap *b)
{
	uint32_t i;

	if (a->n != b->n)
		return false;
	for (i = 0; i < a->n; i++)
		if (a->f[i].ok && has(b, &a->f[i], a->f[i].path) == NULL)
			return false;
	return true;
}

/* Errors that no repair can put right */
static bool
no_cure(const char *line)
{
	static const char *const known[] = {
		"have another owner",
		"are in use, but marked free",	/* because of such blocks */
		"its extent map leaves out",
		"its extent map ends at",
		"has no volume attributes",
		"there is no usable journal",
		": the map of the ",	/* and more about the volume itself */
		"the attributes of the fileset are damaged",
	};
	uint32_t i;

	for (i = 0; i < sizeof(known) / sizeof(known[0]); i++)
		if (strstr(line, known[i]) != NULL)
			return true;
	return false;
}

/* Whether an error comes from one of those: it names a file that has one. all is
 * what the program has said, in lines that end with a zero. */
static bool
follows(const char *line, const char *all, size_t len)
{
	static const char *const known[] = {
		"has something of it, like extended attributes",
		", which already has a name in directory ",
	};
	const char *p, *q;
	char tag[32];
	size_t n;

	if (strstr(line, known[0]) == NULL && strstr(line, known[1]) == NULL)
		return false;
	for (p = line; *p != '\0'; p += n ? n : 1) {
		n = strspn(p, "0123456789");
		if (n == 0 || n > 10)
			continue;
		(void)snprintf(tag, sizeof(tag), " tag %.*s: ", (int)n, p);
		for (q = all; q < all + len; q += strlen(q) + 1)
			if (strstr(q, tag) != NULL && no_cure(q))
				return true;
	}
	return false;
}

/*
 * A repair has ended with something left. That is right in a few cases: with -p if
 * there is damage where a repair can lose data, and with -y if the volume cannot be
 * repaired at all, or if each error that is left is one of these.
 */
static void
left_over(bool all)
{
	uint32_t n = 0;
	char *line;
	size_t len;

	if (!all) {
		CHECK(strstr(out, "some repairs can lose data") != NULL ||
		    strstr(out, "cannot be repaired") != NULL);
		return;
	}
	nleft++;
	if (strstr(out, "this damage cannot be repaired") != NULL) {
		CHECK(nwrite == 0);
		return;
	}
	CHECK(strstr(out, " are left") != NULL);
	CHECK(fsck("-n", false) == 4);
	/* An error is "[ERR]  tag 5: ...", and "[LEAK]" something not in use */
	len = strlen(out);
	for (line = out; (line = strchr(line, '\n')) != NULL;)
		*line++ = '\0';
	for (line = out; line < out + len; line += strlen(line) + 1) {
		if (line[0] != '[')
			continue;
		n++;
		if (!no_cure(line) && !follows(line, out, len)) {
			dprintf(say, "%s: left: %s\n", cur->name, line);
			CHECK(!"-y leaves an error that it could repair");
		}
	}
	CHECK(n != 0);
}

/* A volume without damage: every file can be read, a check and the repairs find
 * nothing to do, and Tru64 volumes are refused */
static void
no_damage(void)
{
	struct snap *s;
	uint32_t i;
	int rc;

	for (i = 0; i < cur->good->n; i++)
		CHECK(cur->good->f[i].ok);
	rc = fsck("-n", false);
	if (cur->tru64) {
		CHECK(rc == 8);
		CHECK(fsck("-y", false) == 8 && fsck("-p", false) == 8);
		return;
	}
	/* The journal is replayed, and more is done only if -n finds something */
	CHECK(fsck("-p", true) <= 1 || rc != 0);
	s = snap_take(null);
	CHECK(s != NULL && same(cur->good, s));
	snap_free(s);
	CHECK(fsck("-y", true) == 0 || rc != 0);
	CHECK(nwrite == 0 || rc != 0);
	s = snap_take(null);
	CHECK(s != NULL && same(cur->good, s));
	snap_free(s);
	for (i = 0; i < cur->nvol; i++)
		vol_reset(&cur->vol[i]);
}

#endif /* COPY */

int
LLVMFuzzerInitialize(int *argc, char ***argv)
{
	static char *dir;
	struct dirent **de;
	int n, i, fd;

	(void)argc;
	(void)argv;
	say = dup(2);
	null = fopen("/dev/null", "w");
	/* fuzz_copy.c goes to another directory */
	CHECK(getenv("ADVFS_FUZZ_IMAGES") != NULL && null != NULL);
	dir = realpath(getenv("ADVFS_FUZZ_IMAGES"), NULL);
	CHECK(dir != NULL);
	/* What the program says goes to a file in memory */
	fd = memfd_create("output", 0);
	CHECK(fd >= 0 && fcntl(fd, F_SETFL, O_APPEND) == 0);
	(void)fflush(stdout);
	CHECK(dup2(fd, 1) == 1);
	close(fd);
	n = scandir(dir, &de, NULL, alphasort);
	CHECK(n > 0);
	for (i = 0; i < n; i++) {
		const char *name = de[i]->d_name;
		const char *end = strstr(name, ".img"), *two;
		struct image *m;
		struct vol *v;
		struct stat st;
		uint32_t magic;
		int len;

		if (end == NULL || strcmp(end, ".img") != 0)
			continue;
		CHECK(nimg < MAX_IMG);
		/* NAME.two.1.img and NAME.two.2.img */
		two = strstr(name, ".2.img");
		if (two == NULL)
			nimg++;
		m = &img[nimg - 1];
		CHECK(m->nvol < MAX_VOL);
		v = &m->vol[m->nvol++];
		(void)snprintf(m->name, sizeof(m->name), "%.*s",
		    (int)(end - name), name);
		len = snprintf(v->path, sizeof(v->path), "%s/%s", dir, name);
		CHECK(len > 0 && (size_t)len < sizeof(v->path));
		fd = open(v->path, O_RDONLY);
		CHECK(fd >= 0 && fstat(fd, &st) == 0);
		v->ino = st.st_ino;
		v->pages = (uint32_t)(st.st_size / PG);
		v->base = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED,
		    fd, 0);
		CHECK(v->base != MAP_FAILED);
		/* Ours have their header at another place */
		memcpy(&magic, v->base + (size_t)MSFS_FAKE_SB_BLK * PG, sizeof(magic));
		m->tru64 = ADVFS_R32(magic) != MSFS_MAGIC;
		close(fd);
		v->now = calloc(v->pages, sizeof(*v->now));
		v->list = calloc(v->pages, sizeof(*v->list));
		v->meta = calloc(v->pages, 1);
		v->log = calloc(v->pages, 1);
		v->sum = calloc(v->pages, sizeof(*v->sum));
		CHECK(v->now != NULL && v->list != NULL && v->meta != NULL &&
		    v->log != NULL && v->sum != NULL);
	}
	for (i = 0; i < n; i++)
		free(de[i]);
	free(de);
	return 0;
}

#ifndef COPY
int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct in in = { data, size };
	struct snap *before, *after = NULL;
	uint32_t what, i;
	bool all;
	int rc;

	for (i = 0; i < size && i < 200; i++)
		(void)sprintf(input + 4 * i, "%3u ", data[i]);
	what = get(&in, 1);
	cur = &img[what % nimg];
	/* These take the most time */
	if (cur->nvol > 1 && what >= 2 * nimg)
		cur = &img[(what + 1) % nimg];
	if (!cur->ready)
		get_ready();
	what = get(&in, 1);
	for (i = 0; i < 12 && in.n; i++)
		damage(&in);

	if (cur->tru64) {
		/* Refused, but what it reads for that can be damaged too */
		(void)fsck(what & 1 ? "-y" : "-n", false);
		snap_free(snap_take(null));
		goto out;
	}
	before = snap_take(null);
	all = what & 1;
	if (what & 2)
		(void)fsck("-n", false);
	rc = fsck(all ? "-y" : "-p", true);
	if (nwrite == 0 && rc != 4) {
		/* Nothing to do, or not possible to use at all */
		CHECK(rc == 0 || rc == 8);
		nleft += all && rc == 8;
		if (rc == 0)
			CHECK(fsck("-n", false) == 0);
		goto done;
	}
	after = snap_take(null);
	CHECK(after != NULL || rc > 1);
	if (nwrite == 0)
		CHECK(before == NULL || (after != NULL && same(before, after)));
	else if (before != NULL && after != NULL)
		lost(before, after, !all, rc);
	else
		CHECK(before == NULL);
	if (rc <= 1) {
		rc = fsck("-n", false);
		if (rc != 0)
			dprintf(say, "%s: -n says %d after a repair\n",
			    cur->name, rc);
		CHECK(rc == 0);
		rc = fsck(all ? "-y" : "-p", true);
		CHECK(rc == 0 && nwrite == 0);
	} else if (rc == 4) {
		struct snap *s;

		left_over(all);

		/* All that can be done was done. Only the journal has its mark
		 * again, as long as there are files without a name. */
		rc = fsck(all ? "-y" : "-p", true);
		CHECK(rc == 4 && nwrite == nlog);
		s = snap_take(null);
		CHECK(s != NULL && after != NULL && same(after, s));
		snap_free(s);
	}
done:
	snap_free(before);
	snap_free(after);
out:
	for (i = 0; i < cur->nvol; i++)
		vol_reset(&cur->vol[i]);
	return 0;
}

#endif /* COPY */

#ifdef SWEEP
/* ------------------------------------------------------------------ */
/* One piece of damage at a time                                      */
/* ------------------------------------------------------------------ */

#define NVAL	14U		/* values for a number */
#define NPAGE	47U		/* 1 cleared page, 2 others, 16 sectors, 28 mcells */
#define NTEXT	88U		/* 64 bytes, 8 texts, 8 others, 8 names */
#define LEAST	50U		/* inputs, or it is no test */

/* What a sweep consists of, and how many of 16 inputs in a row are of each kind.
 * On most volumes most of the numbers are in old pages of the journal, and most
 * words are zero. */
enum kind { NUMBER, JOURNAL, ZERO, PAGE, EXTENT, TEXT, KINDS };
static const uint8_t share[KINDS] = { 7, 2, 1, 2, 2, 2 };

struct item {
	uint8_t		kind, val;
	uint16_t	hit, at;
};

static struct item *item[KINDS], *list;
static uint32_t nitem[KINDS], max_item[KINDS], nlist;

static void
item_add(enum kind k, uint32_t hit, uint32_t at, uint32_t val)
{
	struct item *x;

	if (nitem[k] == max_item[k]) {
		max_item[k] = max_item[k] * 2 + 1024;
		item[k] = realloc(item[k], max_item[k] * sizeof(*x));
		CHECK(item[k] != NULL);
	}
	x = &item[k][nitem[k]++];
	x->kind = (uint8_t)k;
	x->val = (uint8_t)val;
	x->hit = (uint16_t)hit;
	x->at = (uint16_t)at;
}

static uint32_t
word_at(uint32_t hit, uint32_t at)
{
	uint32_t x;

	memcpy(&x, cur->vol[cur->hit[hit].v].base +
	    (size_t)cur->hit[hit].page * PG + at, 4);
	return x;
}

/* All damage, the kinds in turn and each of them mixed, so that the first inputs
 * are a sample of all */
static void
make_list(void)
{
	uint64_t rnd = 88172645463325252ULL;
	uint32_t i, k, at, val, n = 0, next[KINDS] = { 0 };

	for (i = 0; i < cur->nhit; i++) {
		const bool log = cur->vol[cur->hit[i].v].log[
		    cur->hit[i].page];

		for (at = 0; at < PG; at += 4)
			for (val = 0; val < NVAL; val++) {
				if (word_at(i, at))
					item_add(log ? JOURNAL : NUMBER, i, at,
					    val);
				/* Three of these can make a difference */
				else if (!log && (val == 2 || val == 6 ||
				    val == 8))
					item_add(ZERO, i, at, val);
			}
		for (val = 0; val < NPAGE && !log; val++)
			item_add(PAGE, i, 0, val);
	}
	for (i = 0; i < cur->next; i++)
		for (val = 0; val < 16; val++)
			item_add(EXTENT, i, 0, val);
	for (i = 0; i < cur->nstr; i++)
		for (val = 0; val < NTEXT; val++)
			item_add(TEXT, i, 0, val);
	for (k = 0; k < KINDS; k++) {
		n += nitem[k];
		for (i = nitem[k]; i > 1; i--) {
			struct item x;
			uint32_t to;

			rnd ^= rnd << 13;
			rnd ^= rnd >> 7;
			rnd ^= rnd << 17;
			to = (uint32_t)(rnd >> 20) % i;
			x = item[k][i - 1];
			item[k][i - 1] = item[k][to];
			item[k][to] = x;
		}
	}
	list = malloc((n + 1) * sizeof(*list));
	CHECK(list != NULL);
	while (nlist < n)
		for (k = 0; k < KINDS; k++)
			for (i = 0; i < share[k] && next[k] < nitem[k]; i++)
				list[nlist++] = item[k][next[k]++];
	for (k = 0; k < KINDS; k++)
		free(item[k]);
}

/* The input for it. Returns its length. */
static size_t
sweep_input(uint32_t image, const struct item *d, uint8_t *b)
{
	const uint32_t hit = d->hit, at = d->at, val = d->val;
	uint32_t x = hit * 31 + at / 4 * 7 + val * 5;

	b[0] = (uint8_t)image;
	/* Safe repairs, or all, and a check before it with every other one */
	b[1] = (uint8_t)((x ^ x >> 3) & 3);
	b[3] = (uint8_t)(hit >> 8);
	b[4] = (uint8_t)hit;
	switch (d->kind) {
	case TEXT:
		b[2] = (uint8_t)(val < 64 ? 0xE0 : 0xE1 + (val - 64) / 8);
		b[3] = (uint8_t)hit;
		b[4] = (uint8_t)val;
		return 5;
	case EXTENT:
		/* The blocks of another one, or some next to them */
		b[2] = 0xF0;
		x = val < 8 ? x * 2654435761U >> 8 : hit;
		b[5] = (uint8_t)(x >> 8);
		b[6] = (uint8_t)x;
		b[7] = (uint8_t)(val < 4 ? 8 : val == 8 ? 12 : val);
		return 8;
	case PAGE:
		x = x * 2654435761U >> 8;
		b[5] = b[6] = 0;
		if (val < 3) {
			b[2] = val == 0 ? 0x86 : 0x06;
			b[7] = (uint8_t)(x >> 8);
			b[8] = (uint8_t)x;
			return 9;
		}
		if (val < 19) {
			b[2] = 0x05;
			b[5] = (uint8_t)((val - 3) * 512 >> 8);
			b[7] = 0;
			b[8] = 1;
			return 9;
		}
		b[2] = 0x07;
		b[5] = (uint8_t)((16 + (val - 19) * 292) >> 8);
		b[6] = (uint8_t)(16 + (val - 19) * 292);
		x = 16 + x % 27 * 292;
		b[7] = (uint8_t)(x >> 8);
		b[8] = (uint8_t)x;
		return 9;
	default:
		break;
	}
	b[1] = (uint8_t)((b[1] & 2) | (val & 1));
	if (d->kind == ZERO)
		b[1] = (uint8_t)(x & 3);
	b[5] = (uint8_t)(at >> 8);
	b[6] = (uint8_t)at;
	if (val < 4) {
		/* One less, one more */
		b[2] = 0x11;
		b[7] = val < 2 ? 7 : 9;
		return 8;
	}
	if (val >= 10) {
		b[2] = 0x10;
		b[7] = (uint8_t)((at * 7 + val / 2 * 13 + hit) % 32);
		return 8;
	}
	x = val < 6 ? 0 : val < 8 ? ~0U : ADVFS_R32(word_at(hit, at)) ^ 0x10;
	b[2] = 0x12;
	b[7] = (uint8_t)(x >> 24);
	b[8] = (uint8_t)(x >> 16);
	b[9] = (uint8_t)(x >> 8);
	b[10] = (uint8_t)x;
	return 11;
}

int
main(int argc, char *argv[])
{
	uint32_t image, first, step, count, bad = 0, i, n;
	volatile uint32_t *at;

	if (argc != 5) {
		fprintf(stderr, "usage: %s <volume> <first> <step> <count>\n",
		    argv[0]);
		return 2;
	}
	image = (uint32_t)strtoul(argv[1], NULL, 0);
	first = (uint32_t)strtoul(argv[2], NULL, 0);
	step = (uint32_t)strtoul(argv[3], NULL, 0);
	count = (uint32_t)strtoul(argv[4], NULL, 0);
	(void)LLVMFuzzerInitialize(&argc, &argv);
	CHECK(image < nimg && step != 0);
	cur = &img[image];
	get_ready();
	make_list();
	at = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS,
	    -1, 0);
	CHECK(at != MAP_FAILED);
	/* In a child, so that it goes on after a failure. at[0]: the input,
	 * at[1]: how many have been used, at[2]: how often -y has left something */
	for (at[0] = first; at[0] < nlist && at[1] < count;) {
		uint8_t b[16];
		int status;
		const pid_t pid = fork();

		CHECK(pid >= 0);
		if (pid == 0) {
			while (at[0] < nlist && at[1] < count) {
				alarm(60);
				(void)LLVMFuzzerTestOneInput(b,
				    sweep_input(image, &list[at[0]], b));
				at[0] += step;
				at[1]++;
				at[2] += nleft;
				nleft = 0;
			}
			_exit(0);
		}
		CHECK(waitpid(pid, &status, 0) == pid);
		if (status == 0)
			continue;
		bad++;
		dprintf(say, "%s: number %u, status 0x%x, input:", cur->name,
		    at[0], (unsigned int)status);
		n = (uint32_t)sweep_input(image, &list[at[0]], b);
		for (i = 0; i < n; i++)
			dprintf(say, " %u", b[i]);
		dprintf(say, "\n");
		at[0] += step;
		at[1]++;
	}
	if (at[1] < LEAST) {
		dprintf(say, "%s: only %u inputs, that is no test\n", cur->name,
		    at[1]);
		bad++;
	}
	/* It is below 1%, but a program that never repairs anything would pass */
	if (at[2] > 5 + at[1] / 20) {
		dprintf(say, "%s: -y cannot repair %u of %u\n", cur->name,
		    at[2], at[1]);
		bad++;
	}
	dprintf(say, "%s: %u of %u, %u failures\n", cur->name, at[1], nlist,
	    bad);
	return bad != 0;
}
#endif /* SWEEP */
