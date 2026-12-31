/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_salvage.c -- copy files out of a filesystem of version 5
 *
 * advfs_salvage.c makes the copy.  This is the source for it: files are found
 * by the file directory of their fileset.  Where that is damaged, they are found
 * by their first cells, which say to whom they belong.  So a look at all cells
 * can replace the directories, and is only taken when it is needed.
 *
 * Numbers of files have 32 bits in advfs_salvage.c.  The module gives out the
 * lowest free one, so larger ones are reported, and not copied.
 */
#include <sys/stat.h>

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"

#include "advfs5_check.h"
#include "advfs5_file.h"
#include "advfs5_salvage.h"
#include "advfs_salvage.h"

/* The first cell of a file */
struct first {
	uint64_t	 num;
	uint64_t	 addr;
	uint32_t	 fileset;
	uint32_t	 reuse;
};

struct v5 {
	advfs5_view_t	 fs;
	const advfs5_dev_t *vol;
	uint32_t	 nvol;
	advfs_dom_t	 dom;		/* only the sizes of the volumes */
	advfs_map_t	*cells;		/* the blocks with cells, of each */
	FILE		*log;
	uint32_t	 nbad;		/* problems reported to log */
	uint64_t	 total;		/* blocks of all volumes together */
	bool		 nomem;
	/* All first cells, in the order of fileset, number and reuse */
	struct first	*first;
	size_t		 nfirst, first_alloc;
	bool		 scanned;
};

struct v5_set {
	struct v5	*v;
	advfs5_set_t	 set;
	advfs_src_t	 src;
	char		 name[sizeof(((advfs5_fileset_t *)0)->name) + 1U];
};

static struct v5_set *
set_of(const advfs_src_t *src)
{
	return src->set;
}

static int
no_mem(struct v5 *v)
{
	v->nomem = true;
	return ADVFS_E_NOMEM;
}

/* Whether programs can have a file with this number.  The quotas of a fileset
 * are files, too, and mean nothing in a copy. */
static bool
is_user(uint64_t num)
{
	return num == ADVFS5_FILE_ROOT || num >= ADVFS5_FILE_FIRST;
}

/* ------------------------------------------------------------------ */
/* All cells                                                          */
/* ------------------------------------------------------------------ */

static int
first_cmp(const void *a, const void *b)
{
	const struct first *x = a, *y = b;

	if (x->fileset != y->fileset)
		return x->fileset < y->fileset ? -1 : 1;
	if (x->num != y->num)
		return x->num < y->num ? -1 : 1;
	return x->reuse < y->reuse ? -1 : x->reuse > y->reuse;
}

static bool
first_add(struct v5 *v, const advfs5_cell_t *c, uint64_t addr)
{
	struct first *f;
	size_t want;

	if (v->nfirst == v->first_alloc) {
		want = v->first_alloc != 0 ? v->first_alloc * 2U : 1024U;
		f = realloc(v->first, want * sizeof(*f));
		if (f == NULL)
			return false;
		v->first = f;
		v->first_alloc = want;
	}
	f = &v->first[v->nfirst++];
	f->num = ADVFS_R64(c->file);
	f->addr = addr;
	f->fileset = (uint32_t)ADVFS_R64(c->fileset);
	f->reuse = ADVFS_R32(c->reuse);
	return true;
}

/* A cell that is the first one of a file in a fileset */
static bool
get_first(struct v5 *v, uint64_t addr, advfs5_cell_t *c)
{
	return advfs5_fs_cell(&v->fs, addr, NULL, c) == ADVFS_E_OK &&
	    c->kind == ADVFS5_CELL_FIRST && c->fileset != 0 &&
	    ADVFS_R64(c->fileset) <= ADVFS5_MAX_FILESET;
}

/* Find the first cells of all files.  Damaged blocks are left out here, and
 * reported by advfs_salvage.c, which goes through all of them at the end. */
static void
scan(struct v5 *v)
{
	const uint32_t per = advfs5_cells_per_blk(v->fs.blk_size);
	advfs5_cell_t c;
	uint64_t addr;
	uint32_t i, r, k, n;

	if (v->scanned)
		return;
	v->scanned = true;
	for (i = 0; i < v->nvol; i++) {
		for (r = 0; r < v->cells[i].nrun; r++) {
			const advfs_run_t *x = &v->cells[i].run[r];

			for (k = 0; k < x->cnt; k++) {
				for (n = 0; n < per; n++) {
					addr = advfs5_cell_addr(x->vd,
					    (uint64_t)x->page + k, n);
					if (!get_first(v, addr, &c))
						continue;
					if (!first_add(v, &c, addr)) {
						(void)no_mem(v);
						return;
					}
				}
			}
		}
	}
	if (v->nfirst > 0)
		qsort(v->first, v->nfirst, sizeof(*v->first), first_cmp);
}

/* The index of the first one that is not in front of this */
static size_t
first_at(const struct v5 *v, uint32_t fileset, uint64_t num)
{
	const struct first want = { .fileset = fileset, .num = num };
	size_t lo = 0, hi = v->nfirst, mid;

	while (lo < hi) {
		mid = lo + (hi - lo) / 2U;
		if (first_cmp(&v->first[mid], &want) < 0)
			lo = mid + 1U;
		else
			hi = mid;
	}
	return lo;
}

/* The first cell of a file.  Of several, that of the latest one. */
static const struct first *
first_find(struct v5 *v, uint32_t fileset, uint64_t num)
{
	const struct first *f = NULL;
	size_t i;

	scan(v);
	for (i = first_at(v, fileset, num); i < v->nfirst &&
	    v->first[i].fileset == fileset && v->first[i].num == num; i++)
		f = &v->first[i];
	return f;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

/* As new_encode_dev() of Linux makes it, which advfs_copy_dev() expects */
static uint32_t
encode_dev(uint32_t major, uint32_t minor)
{
	return (minor & 0xffU) | (major << 8) | ((minor & ~0xffU) << 12);
}

static int64_t
cap_size(uint64_t size)
{
	return size > INT64_MAX ? INT64_MAX : (int64_t)size;
}

static uint32_t
cap_u32(uint64_t n)
{
	return n > UINT32_MAX ? UINT32_MAX : (uint32_t)n;
}

/* What so many blocks are for advfs_salvage.c.  No map has more than 2^63
 * bytes. */
static uint32_t
pages(const struct v5 *v, uint64_t blks)
{
	return cap_u32((blks * v->fs.blk_size + ADVFS_PGSZ - 1U) / ADVFS_PGSZ);
}

/* Whether a piece of a map was written, and its volume is here */
static bool
has_data(const advfs5_view_t *fs, const struct advfs5_extent *x)
{
	return x->vd != 0 && !x->unwritten && fs->vol[x->vd] != NULL;
}

/* What advfs_salvage.c has to know of an open file */
static int
convert(struct v5 *v, const advfs5_fh_t *h, advfs_file_t *f)
{
	const uint32_t blk_size = v->fs.blk_size;
	const advfs5_file_t *rec = &h->rec;
	struct advfs5_cell_pos pos;
	uint64_t blks = 0;
	size_t i;
	char *why;

	memset(f, 0, sizeof(*f));
	if (!advfs5_cell_pos(blk_size, h->addr[0], &pos) ||
	    pos.blk > UINT32_MAX)
		return ADVFS_E_CORRUPT;
	f->tag.num = (uint32_t)h->num;
	f->tag.seq = h->reuse;
	f->cell.vd = pos.vd;
	f->cell.page = (uint32_t)pos.blk;
	f->cell.cell = pos.cell;

	f->has_attr = true;
	f->attr.mode = ADVFS_R16(rec->mode);
	f->attr.uid = ADVFS_R32(rec->uid);
	f->attr.gid = ADVFS_R32(rec->gid);
	f->attr.rdev = encode_dev(ADVFS_R32(rec->major), ADVFS_R32(rec->minor));
	f->attr.nlink = ADVFS_R32(rec->nlink);
	f->attr.flags = ADVFS_R32(rec->flags);
	f->attr.size = cap_size(ADVFS_R64(rec->size));
	f->attr.atime = (int64_t)ADVFS_R64(rec->atime);
	f->attr.mtime = (int64_t)ADVFS_R64(rec->mtime);
	f->attr.ctime = (int64_t)ADVFS_R64(rec->ctime);
	f->attr.atime_ns = (int32_t)ADVFS_R32(rec->atime_ns);
	f->attr.mtime_ns = (int32_t)ADVFS_R32(rec->mtime_ns);
	f->attr.ctime_ns = (int32_t)ADVFS_R32(rec->ctime_ns);
	/* A file without links was deleted while it was in use.  A cell has a
	 * checksum, so that is not damage. */
	if (f->attr.nlink > 0) {
		f->attr.dir.num = cap_u32(ADVFS_R64(rec->parent));
		f->attr.dir.seq = ADVFS_R32(rec->parent_reuse);
	}

	/* Only what will be copied: nothing of a missing volume */
	for (i = 0; i < h->map.n; i++) {
		if (has_data(&v->fs, &h->map.x[i]))
			blks += h->map.x[i].len;
	}
	f->map.nblks = pages(v, blks);
	f->map.npages = pages(v, h->map.end);
	/* Without a map the contents can be in a cell that was not read.  What
	 * is missing of a tiny file is seen when it is read. */
	if (!h->map_cut && !(h->cells_cut && h->map.n == 0 && !h->tiny &&
	    rec->size != 0))
		return ADVFS_E_OK;
	/* The map has no cells here.  This is freed with it. */
	why = malloc(sizeof(h->why) + 64U);
	if (why == NULL)
		return no_mem(v);
	snprintf(why, sizeof(h->why) + 64U, "has lost a part of its %s (%s)",
	    h->map_cut ? "extent map" : "cells", h->why);
	f->map.cell = (advfs_cell_ref_t *)(void *)why;
	f->map.why = why;
	f->map.err = ADVFS_MAP_CHAIN;
	return ADVFS_E_OK;
}

/* Open the file whose first cell this is */
static int
open_at(struct v5_set *s, uint64_t num, uint32_t reuse, uint64_t addr,
    advfs5_fh_t *h)
{
	int rc = advfs5_file_open_at(&s->v->fs, &s->set, num, reuse, addr, h);

	return rc == ADVFS_E_NOMEM ? no_mem(s->v) : rc;
}

static int
v5_open(const advfs_src_t *src, uint32_t num, advfs_file_t *f)
{
	struct v5_set *s = set_of(src);
	const struct first *at;
	advfs5_fh_t h;
	int rc;

	if (!is_user(num))
		return ADVFS_E_NOENT;
	rc = advfs5_file_open(&s->v->fs, &s->set, num, &h);
	if (rc == ADVFS_E_NOMEM)
		return no_mem(s->v);
	if (rc != ADVFS_E_OK && rc != ADVFS_E_BAD_VERSION) {
		at = first_find(s->v, (uint32_t)s->set.num, num);
		if (at != NULL)
			rc = open_at(s, num, at->reuse, at->addr, &h);
	}
	if (rc != ADVFS_E_OK)
		return rc;
	rc = convert(s->v, &h, f);
	advfs5_file_close(&h);
	return rc;
}

static int
open_ref(struct v5_set *s, const advfs_cell_ref_t *c, advfs5_fh_t *h)
{
	const uint64_t addr = advfs5_cell_addr(c->vd, c->page, c->cell);
	advfs5_cell_t cell;

	if (!get_first(s->v, addr, &cell) ||
	    ADVFS_R64(cell.fileset) != s->set.num ||
	    !is_user(ADVFS_R64(cell.file)) ||
	    ADVFS_R64(cell.file) > UINT32_MAX)
		return ADVFS_E_NOENT;
	return open_at(s, ADVFS_R64(cell.file), ADVFS_R32(cell.reuse), addr, h);
}

static int
v5_open_cell(const advfs_src_t *src, const advfs_cell_ref_t *c,
    advfs_file_t *f)
{
	struct v5_set *s = set_of(src);
	advfs5_fh_t h;
	int rc = open_ref(s, c, &h);

	if (rc != ADVFS_E_OK)
		return rc;
	rc = convert(s->v, &h, f);
	advfs5_file_close(&h);
	return rc;
}

static int
write_all(int fd, const uint8_t *buf, size_t len, uint64_t pos)
{
	size_t off;
	ssize_t n;

	for (off = 0; off < len; off += (size_t)n) {
		n = pwrite(fd, buf + off, len - off, (off_t)(pos + off));
		if (n < 0 && errno == EINTR)
			n = 0;
		else if (n <= 0)
			return errno == EFBIG || errno == EINVAL ?
			    ADVFS_E_CORRUPT : ADVFS_E_IO;
	}
	return ADVFS_E_OK;
}

static void
count(uint32_t *n, uint64_t more)
{
	*n = cap_u32(*n + more);
}

static int
copy_blk(struct v5 *v, const advfs5_fh_t *h, uint64_t blk, uint8_t *buf,
    int fd, uint32_t *lost)
{
	const uint64_t pos = blk * v->fs.blk_size;
	const uint64_t left = ADVFS_R64(h->rec.size) - pos;

	if (advfs5_file_read(&v->fs, h, blk, buf) != ADVFS_E_OK) {
		count(lost, 1);
		return ADVFS_E_OK;
	}
	return write_all(fd, buf, left < v->fs.blk_size ? (size_t)left :
	    v->fs.blk_size, pos);
}

static int
v5_copy(const advfs_src_t *src, const advfs_file_t *f, int fd, uint32_t *lost,
    uint32_t *behind)
{
	struct v5_set *s = set_of(src);
	const uint32_t blk_size = s->v->fs.blk_size;
	uint64_t size, end, b, n, room = s->v->total;
	advfs5_fh_t h;
	uint8_t *buf;
	size_t i;
	int rc;

	rc = open_ref(s, &f->cell, &h);
	if (rc != ADVFS_E_OK) {
		(*lost)++;
		return rc == ADVFS_E_NOMEM ? rc : ADVFS_E_OK;
	}
	size = ADVFS_R64(h.rec.size);
	end = size / blk_size + (size % blk_size != 0);
	buf = malloc(blk_size);
	if (buf == NULL)
		rc = no_mem(s->v);
	if (rc == ADVFS_E_OK && h.tiny && size > 0)
		rc = copy_blk(s->v, &h, 0, buf, fd, lost);
	for (i = 0; rc == ADVFS_E_OK && !h.tiny && i < h.map.n; i++) {
		const struct advfs5_extent *x = &h.map.x[i];

		if (x->vd == 0 || x->unwritten)
			continue;
		if (x->off + x->len > end)
			count(behind, x->off + x->len - (x->off > end ?
			    x->off : end));
		n = x->off >= end ? 0 : end - x->off < x->len ? end - x->off :
		    x->len;
		/* A piece on a volume that is not here can be huge, and so can
		 * be a map that has the same blocks many times */
		if (s->v->fs.vol[x->vd] == NULL || x->len > room) {
			count(lost, n);
			continue;
		}
		room -= x->len;
		for (b = 0; b < n && rc == ADVFS_E_OK; b++)
			rc = copy_blk(s->v, &h, x->off + b, buf, fd, lost);
	}
	free(buf);
	advfs5_file_close(&h);
	if (rc == ADVFS_E_OK && (size > INT64_MAX ||
	    ftruncate(fd, (off_t)size) != 0))
		rc = size > INT64_MAX || errno == EFBIG || errno == EINVAL ?
		    ADVFS_E_CORRUPT : ADVFS_E_IO;
	return rc;
}

static bool
v5_is_dir(const advfs_src_t *src, const advfs_file_t *f)
{
	(void)src;
	return S_ISDIR(f->attr.mode);
}

/* The number was free, or has another file: only the latter is no reason to
 * leave this one out, as the directory can be older than the cell. */
static bool
v5_left(const advfs_src_t *src, const advfs_file_t *f)
{
	struct v5_set *s = set_of(src);
	advfs5_filenum_t e;

	if (advfs5_set_entries(&s->v->fs, &s->set, f->tag.num, 1, &e) !=
	    ADVFS_E_OK)
		return true;
	return e.cell != 0 || ADVFS_R32(e.reuse) < f->tag.seq;
}

/* There are no runs in the maps */
static int
v5_read(const advfs_src_t *src, const advfs_run_t *r, uint32_t i, void *buf)
{
	(void)src;
	(void)r;
	(void)i;
	(void)buf;
	return ADVFS_E_IO;
}

struct walk {
	struct v5	*v;
	int		(*fn)(const advfs_dirent_t *de, void *arg);
	void		*arg;
	int		 rc;
	advfs_dirent_t	 de;
};

static int
walk_name(const advfs5_name_t *n, void *arg)
{
	struct walk *w = arg;
	advfs_dirent_t *de = &w->de;
	char nm[4U * ADVFS_DIR_MAX_NAME + 8U];

	/* The check of the block has looked for these already */
	if (n->len == 0 || n->len > ADVFS_DIR_MAX_NAME ||
	    memchr(n->name, '/', n->len) != NULL ||
	    memchr(n->name, '\0', n->len) != NULL)
		return ADVFS_E_OK;
	memset(de, 0, sizeof(*de));
	memcpy(de->name, n->name, n->len);
	de->namelen = n->len;
	if (n->num > UINT32_MAX) {
		w->v->nbad++;
		fprintf(w->v->log, "\"%s\" (file %" PRIu64 "): left out, its "
		    "number is too large for this program\n",
		    advfs_name_str(de->name, n->len, nm, sizeof(nm)), n->num);
		return ADVFS_E_OK;
	}
	de->tag.num = de->tag_num = (uint32_t)n->num;
	de->tag.seq = n->reuse;
	w->rc = w->fn(de, w->arg);
	return w->rc == 0 ? ADVFS_E_OK : ADVFS_E_WALK_STOP;
}

static int
v5_walk(const advfs_src_t *src, const advfs_file_t *dir,
    int (*fn)(const advfs_dirent_t *de, void *arg), void *arg, uint32_t *bad)
{
	struct v5_set *s = set_of(src);
	uint64_t nbad = 0;
	struct walk *w;
	advfs5_fh_t h;
	int rc;

	*bad = 0;
	w = calloc(1, sizeof(*w));
	if (w == NULL) {
		(void)no_mem(s->v);
		return 1;
	}
	rc = open_ref(s, &dir->cell, &h);
	if (rc != ADVFS_E_OK) {
		*bad = 1;
		free(w);
		return 0;
	}
	w->v = s->v;
	w->fn = fn;
	w->arg = arg;
	rc = advfs5_folder_walk(&s->v->fs, &s->set, &h, walk_name, w, &nbad);
	advfs5_file_close(&h);
	if (rc == ADVFS_E_NOMEM) {
		(void)no_mem(s->v);
		w->rc = 1;
	}
	*bad = cap_u32(nbad);
	rc = w->rc;
	free(w);
	return rc;
}

static int
v5_symlink(const advfs_src_t *src, const advfs_file_t *f, char *target)
{
	struct v5_set *s = set_of(src);
	advfs5_fh_t h;
	uint8_t *buf;
	int rc;

	if (f->attr.size <= 0 || f->attr.size > ADVFS5_DATA_MAX)
		return ADVFS_E_CORRUPT;
	rc = open_ref(s, &f->cell, &h);
	if (rc != ADVFS_E_OK)
		return rc;
	buf = malloc(s->v->fs.blk_size);
	rc = buf == NULL ? no_mem(s->v) :
	    advfs5_file_read(&s->v->fs, &h, 0, buf);
	if (rc == ADVFS_E_OK)
		memcpy(target, buf, (size_t)f->attr.size);
	free(buf);
	advfs5_file_close(&h);
	return rc;
}

/* ------------------------------------------------------------------ */
/* Extended attributes                                                */
/* ------------------------------------------------------------------ */

static int
add_prop(const advfs5_xattr_t *x, void *arg)
{
	static const char *const space[] = {
		[ADVFS5_ATTR_USER] = "user.",
		[ADVFS5_ATTR_TRUSTED] = "trusted.",
		[ADVFS5_ATTR_SECURITY] = "security.",
		[ADVFS5_ATTR_ACL] = "system.posix_acl_access",
		[ADVFS5_ATTR_ACL_DEFAULT] = "system.posix_acl_default",
	};
	advfs_props_t *p = arg;
	advfs_prop_t *e;
	uint32_t want, len;

	if (p->nprop == p->nprop_alloc) {
		want = p->nprop_alloc != 0 ? p->nprop_alloc * 2U : 8U;
		e = realloc(p->prop, want * sizeof(*e));
		if (e == NULL)
			return ADVFS_E_NOMEM;
		p->prop = e;
		p->nprop_alloc = want;
	}
	e = &p->prop[p->nprop++];
	memset(e, 0, sizeof(*e));
	if (x->space == 0 || x->space >= sizeof(space) / sizeof(space[0])) {
		e->bad = "is of a kind that is not known here";
		return ADVFS_E_OK;
	}
	len = (uint32_t)strlen(space[x->space]);
	if (len + x->name_len >= sizeof(e->name) ||
	    memchr(x->name, '\0', x->name_len) != NULL) {
		e->bad = "has a name that is not possible here";
		return ADVFS_E_OK;
	}
	memcpy(e->name, space[x->space], len);
	memcpy(e->name + len, x->name, x->name_len);
	e->namelen = len + x->name_len;
	e->bad = x->why;
	if (x->value == NULL)
		return ADVFS_E_OK;
	e->value = malloc((size_t)x->value_len + 1U);
	if (e->value == NULL)
		return ADVFS_E_NOMEM;
	memcpy(e->value, x->value, x->value_len);
	e->valuelen = x->value_len;
	return ADVFS_E_OK;
}

static int
v5_props(const advfs_src_t *src, const advfs_file_t *f, advfs_props_t *p)
{
	struct v5_set *s = set_of(src);
	advfs5_fh_t h;
	int rc;

	memset(p, 0, sizeof(*p));
	rc = open_ref(s, &f->cell, &h);
	if (rc == ADVFS_E_NOMEM)
		return rc;
	if (rc != ADVFS_E_OK) {
		p->why = "cannot be read";
		return ADVFS_E_OK;
	}
	if (h.cells_cut)
		p->why = "a cell of the file is lost";
	rc = advfs5_file_attrs(&s->v->fs, &h, add_prop, p);
	advfs5_file_close(&h);
	if (rc != ADVFS_E_OK) {
		advfs_props_free(p);
		return no_mem(s->v);
	}
	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* Numbers in use, and cells                                          */
/* ------------------------------------------------------------------ */

static int
v5_tag(const advfs_src_t *src, uint32_t num, advfs_tag_record_t *rec)
{
	(void)src;
	(void)num;
	(void)rec;
	return ADVFS_E_NOENT;		/* v5_left() is asked instead */
}

static void
use(advfs_tdir_pg_t *td, uint32_t i)
{
	td->tMapA[i].u.inuse.seqNo = ADVFS_W16(ADVFS_TD_IN_USE);
}

/* Which numbers are in use, in the form of a page of the tag directory */
static int
v5_tag_page(const advfs_src_t *src, uint32_t page, advfs_tdir_pg_t *td)
{
	const uint64_t num = (uint64_t)page * ADVFS_TD_TAGS_PG;
	struct v5_set *s = set_of(src);
	struct v5 *v = s->v;
	advfs5_filenum_t *e;
	uint32_t i;
	size_t k;
	int rc;

	memset(td, 0, sizeof(*td));
	e = calloc(ADVFS_TD_TAGS_PG, sizeof(*e));
	if (e == NULL)
		return no_mem(v);
	rc = advfs5_set_entries(&v->fs, &s->set, num, ADVFS_TD_TAGS_PG, e);
	for (i = 0; i < ADVFS_TD_TAGS_PG; i++) {
		if (e[i].cell != 0 && is_user(num + i))
			use(td, i);
	}
	free(e);
	if (rc == ADVFS_E_NOMEM)
		return no_mem(v);
	if (rc != ADVFS_E_OK) {
		v->nbad++;
		fprintf(v->log, "The file directory is damaged for the numbers "
		    "%" PRIu64 " to %" PRIu64 " (%s): files can be missing.\n",
		    num, num + ADVFS_TD_TAGS_PG - 1U, v->fs.why);
	}
	if (rc == ADVFS_E_OK && num < s->set.nfile)
		return ADVFS_E_OK;
	/* What the directory does not say, the cells do */
	scan(v);
	for (k = first_at(v, (uint32_t)s->set.num, num); k < v->nfirst &&
	    v->first[k].fileset == s->set.num &&
	    v->first[k].num < num + ADVFS_TD_TAGS_PG; k++) {
		if (is_user(v->first[k].num))
			use(td, (uint32_t)(v->first[k].num - num));
	}
	return ADVFS_E_OK;
}

static const advfs_map_t *
v5_cells(const advfs_src_t *src, uint32_t i)
{
	return &set_of(src)->v->cells[i];
}

static int
v5_cells_blk(const advfs_src_t *src, uint32_t i, uint32_t page)
{
	struct v5 *v = set_of(src)->v;
	const uint32_t vd = v->vol[i].vd;
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_CELLS,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_CELLS),
		.pos = page,
	};
	uint8_t *buf = malloc(v->fs.blk_size);
	int rc;

	if (buf == NULL)
		return no_mem(v);
	rc = advfs5_fs_block(&v->fs, &v->fs.cells[vd], &owner, buf);
	free(buf);
	/* Nothing in such a block can be used */
	return rc == ADVFS_E_OK ? rc : ADVFS_E_IO;
}

/* note_errors() has reported them for all filesets */
static bool
v5_gaps(const advfs_src_t *src, void (*fn)(void *arg, uint32_t tag), void *arg,
    uint32_t *nerr, uint32_t *nlost)
{
	(void)src;
	(void)fn;
	(void)arg;
	*nerr = *nlost = 0;
	return true;
}

static const advfs_src_words_t v5_words = {
	"file", "blocks", "cell file", "Block of cells"
};

static const advfs_src_ops_t v5_ops = {
	.open		= v5_open,
	.open_cell	= v5_open_cell,
	.copy		= v5_copy,
	.is_dir		= v5_is_dir,
	.left		= v5_left,
	.read		= v5_read,
	.walk		= v5_walk,
	.props		= v5_props,
	.symlink	= v5_symlink,
	.tag		= v5_tag,
	.tag_page	= v5_tag_page,
	.bmt		= v5_cells,
	.bmt_page	= v5_cells_blk,
	.first_slot	= true,
	.words		= &v5_words,
	.gaps		= v5_gaps,
};

/* ------------------------------------------------------------------ */
/* Filesets                                                           */
/* ------------------------------------------------------------------ */

struct sets {
	struct v5_set	*s;
	uint32_t	 n, alloc;
};

/* Room for one more, all zero */
static struct v5_set *
sets_new(struct sets *l)
{
	struct v5_set *s;
	uint32_t want;

	if (l->n == l->alloc) {
		want = l->alloc != 0 ? l->alloc * 2U : 4U;
		s = realloc(l->s, want * sizeof(*s));
		if (s == NULL)
			return NULL;
		l->s = s;
		l->alloc = want;
	}
	memset(&l->s[l->n], 0, sizeof(l->s[0]));
	return &l->s[l->n];
}

static bool
sets_have(const struct sets *l, uint64_t num)
{
	uint32_t i;

	for (i = 0; i < l->n && l->s[i].set.num != num; i++)
		;
	return i < l->n;
}

/* Whether the loops over all of a map come to an end.  It is one of a file that
 * has no holes. */
static bool
map_solid(const advfs5_map_t *map, uint64_t max)
{
	size_t i;

	for (i = 0; i < map->n; i++) {
		if (map->x[i].vd == 0 || map->x[i].unwritten)
			return false;
	}
	return map->end <= max;
}

/* Those in the directory of filesets.  *whole: there are no others. */
static int
sets_listed(struct v5 *v, struct sets *l, bool *whole)
{
	advfs5_sets_t dir;
	struct v5_set *s;
	int rc;

	*whole = false;
	rc = advfs5_sets_open(&v->fs, &dir);
	if (rc != ADVFS_E_OK) {
		v->nbad++;
		fprintf(v->log, "The directory of filesets cannot be used "
		    "(%s): files are looked for by their cells.\n", v->fs.why);
		return rc;
	}
	*whole = true;
	for (;;) {
		s = sets_new(l);
		if (s == NULL) {
			rc = ADVFS_E_NOMEM;
			break;
		}
		rc = advfs5_sets_next(&v->fs, &dir, &s->set);
		if (rc == ADVFS_E_NOENT || rc == ADVFS_E_NOMEM)
			break;
		if (rc == ADVFS_E_OK && !map_solid(&s->set.files, v->total)) {
			advfs5_map_free(&s->set.files);
			s->set.nfile = 0;
			snprintf(v->fs.why, sizeof(v->fs.why), "it has a hole, "
			    "or is larger than all volumes");
			rc = ADVFS_E_CORRUPT;
		}
		if (rc == ADVFS_E_OK) {
			memcpy(s->name, s->set.rec.name, sizeof(s->name) - 1U);
			l->n++;
			continue;
		}
		*whole = false;
		v->nbad++;
		if (s->set.num == 0)
			fprintf(v->log, "A block of the directory of filesets "
			    "cannot be used (%s): files are looked for by "
			    "their cells.\n", v->fs.why);
		else
			fprintf(v->log, "The file directory of fileset %"
			    PRIu64 " cannot be used (%s): files are looked for "
			    "by their cells.\n", s->set.num, v->fs.why);
		/* Its name can still be known */
		if (s->set.num != 0) {
			memcpy(s->name, s->set.rec.name, sizeof(s->name) - 1U);
			l->n++;
		}
	}
	advfs5_sets_close(&dir);
	return rc;
}

/* Those that only cells know */
static int
sets_found(struct v5 *v, struct sets *l)
{
	struct v5_set *s;
	uint32_t num, was = 0;
	size_t i;

	scan(v);
	for (i = 0; i < v->nfirst; i++) {
		num = v->first[i].fileset;
		if (num == was)
			continue;
		was = num;
		if (sets_have(l, num))
			continue;
		s = sets_new(l);
		if (s == NULL)
			return ADVFS_E_NOMEM;
		s->set.num = num;
		l->n++;
	}
	return ADVFS_E_OK;
}

/* The numbers that a fileset can have */
static uint64_t
set_end(struct v5 *v, const struct v5_set *s, bool whole)
{
	uint64_t end = s->set.nfile;
	size_t i;

	if (whole)
		return end;
	scan(v);
	i = first_at(v, (uint32_t)s->set.num + 1U, 0);
	if (s->set.num == ADVFS5_MAX_FILESET)
		i = v->nfirst;
	if (i > 0 && v->first[i - 1U].fileset == s->set.num &&
	    v->first[i - 1U].num >= end)
		end = v->first[i - 1U].num + 1U;
	return end;
}

/* Get all filesets ready to be copied */
static int
sets_load(struct v5 *v, struct sets *l)
{
	bool whole;
	uint64_t end;
	uint32_t i;
	int rc;

	rc = sets_listed(v, l, &whole);
	if (rc != ADVFS_E_NOMEM && !whole)
		rc = sets_found(v, l);
	if (rc == ADVFS_E_NOMEM || v->nomem)
		return ADVFS_E_NOMEM;
	if (l->n == 0) {
		v->nbad++;
		fprintf(v->log, "There is no fileset.\n");
	}
	for (i = 0; i < l->n; i++) {
		struct v5_set *s = &l->s[i];

		end = set_end(v, s, whole);
		if (end > UINT32_MAX - ADVFS_TD_TAGS_PG) {
			v->nbad++;
			fprintf(v->log, "Fileset %" PRIu64 " has numbers up to "
			    "%" PRIu64 ": files above %u are left out.\n",
			    s->set.num, end - 1U,
			    UINT32_MAX - ADVFS_TD_TAGS_PG);
			end = UINT32_MAX - ADVFS_TD_TAGS_PG;
		}
		s->v = v;
		s->src.op = &v5_ops;
		s->src.dom = &v->dom;
		s->src.set = s;
		s->src.td_pages = (uint32_t)((end + ADVFS_TD_TAGS_PG - 1U) /
		    ADVFS_TD_TAGS_PG);
		s->src.ncell = advfs5_cells_per_blk(v->fs.blk_size);
		/* One can be found by its cell only */
		s->src.any_tag = true;
	}
	return v->nomem ? ADVFS_E_NOMEM : ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* Volumes                                                            */
/* ------------------------------------------------------------------ */

/* The blocks of the cell file of a volume that have cells, by their place in
 * the file */
static bool
load_cells(struct v5 *v, uint32_t i)
{
	const uint32_t vd = v->vol[i].vd;
	const uint32_t group = advfs5_group_blks(v->fs.blk_size);
	const uint64_t end = v->fs.cells[vd].end;
	advfs_map_t *m = &v->cells[i];
	uint64_t at, to;
	size_t k;

	/* The end of a piece or of a group is the end of a run */
	m->run = calloc((size_t)(end / group + v->fs.cells[vd].n + 1U),
	    sizeof(*m->run));
	if (m->run == NULL)
		return false;
	for (k = 0; k < v->fs.cells[vd].n; k++) {
		const struct advfs5_extent *x = &v->fs.cells[vd].x[k];

		for (at = x->off; x->vd != 0 && at < x->off + x->len &&
		    at < UINT32_MAX - group; at = to) {
			advfs_run_t *r = &m->run[m->nrun];

			to = at - at % group + group;
			if (to > x->off + x->len)
				to = x->off + x->len;
			/* Each group starts with a map */
			at += at % group == 0;
			if (at == to)
				continue;
			r->page = (uint32_t)at;
			r->cnt = (uint32_t)(to - at);
			r->vd = vd;
			m->nrun++;
		}
	}
	m->npages = cap_u32(end);
	return true;
}

/* The map of the cell file is lost.  Its blocks say where they belong, so look
 * at the whole volume for them. */
static int
find_cells(struct v5 *v, uint32_t vd)
{
	uint64_t n, nbad;
	int rc = advfs5_fs_find_cells(&v->fs, vd, &n, &nbad);

	if (rc != ADVFS_E_OK)
		return rc;
	v->nbad++;
	fprintf(v->log, "The map of the cell file of volume %u is lost: %"
	    PRIu64 " of its blocks were found on the volume, others can be "
	    "missing.\n", vd, n);
	if (nbad > 0) {
		v->nbad++;
		fprintf(v->log, "%" PRIu64 " blocks of volume %u could not be "
		    "read, and can be such ones.\n", nbad, vd);
	}
	return ADVFS_E_OK;
}

static void
note_log(struct v5 *v)
{
	const advfs5_jrnl_t *j = &v->fs.jrnl;
	const enum advfs5_log_state bad = j->state != ADVFS5_LOG_OK ?
	    j->state : j->cut != ADVFS5_LOG_OK ? j->cut : j->replay;

	if (bad != ADVFS5_LOG_OK) {
		v->nbad++;
		fprintf(v->log, "The log is damaged (%s): the last changes can "
		    "be missing.\n", advfs5_log_strstate(bad));
	}
	if (j->missing) {
		v->nbad++;
		fprintf(v->log, "The log has changes for a volume that was not "
		    "given.\n");
	}
}

/* Which volumes there should be */
static int
note_missing(struct v5 *v)
{
	advfs5_vol_t tab[ADVFS5_MAX_VD + 1];
	uint32_t vd;
	int rc = advfs5_fs_table(&v->fs, tab);

	if (rc == ADVFS_E_NOMEM)
		return rc;
	if (rc != ADVFS_E_OK) {
		v->nbad++;
		fprintf(v->log, "The table of volumes cannot be used (%s): "
		    "volumes can be missing.\n", v->fs.why);
		return ADVFS_E_OK;
	}
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		if (ADVFS_R16(tab[vd].state) == 0 || v->fs.vol[vd] != NULL ||
		    ADVFS_R16(tab[vd].state) == ADVFS5_VOL_ADDING)
			continue;
		v->nbad++;
		fprintf(v->log, "Volume %u is missing: files can lack a part, "
		    "or be missing.\n", vd);
	}
	return ADVFS_E_OK;
}

static int
v5_load(struct v5 *v, struct sets *l)
{
	uint32_t i;
	int rc;

	v->dom.nvol = v->nvol;
	v->dom.vol = calloc(v->nvol, sizeof(*v->dom.vol));
	v->cells = calloc(v->nvol, sizeof(*v->cells));
	if (v->dom.vol == NULL || v->cells == NULL)
		return ADVFS_E_NOMEM;
	for (i = 0; i < v->nvol; i++) {
		const advfs5_map_t *map = &v->fs.cells[v->vol[i].vd];
		const uint64_t n = advfs5_vol_blks(&v->vol[i]);

		v->total += n;
		v->dom.vol[i].vd = v->vol[i].vd;
		v->dom.vol[i].pgs = cap_u32(n * v->vol[i].blk_size /
		    ADVFS_PGSZ);
		if (n < v->vol[i].nblk) {
			v->nbad++;
			fprintf(v->log, "Volume %u has %" PRIu64 " blocks, but "
			    "its device only %" PRIu64 ".\n", v->vol[i].vd,
			    v->vol[i].nblk, n);
		}
		if ((map->end == 0 || !map_solid(map, n)) &&
		    find_cells(v, v->vol[i].vd) != ADVFS_E_OK)
			return ADVFS_E_NOMEM;
		if (!load_cells(v, i))
			return ADVFS_E_NOMEM;
	}
	note_log(v);
	rc = note_missing(v);
	return rc != ADVFS_E_OK ? rc : sets_load(v, l);
}

/* What the check of the volumes finds.  Leaks are no sign of a loss here, as the
 * map of each file says where it ends. */
static void
note_errors(struct v5 *v)
{
	advfs5_check_res_t res;
	FILE *null = fopen("/dev/null", "w");
	int rc = ADVFS_E_IO;

	memset(&res, 0, sizeof(res));
	if (null != NULL) {
		rc = advfs5_check(v->vol, v->nvol, null, &res);
		fclose(null);
	}
	if (rc != ADVFS_E_OK || res.missing) {
		v->nbad++;
		fprintf(v->log, "The cells cannot be checked: parts of files "
		    "can be missing without a message.\n");
	}
	if (res.nerr + res.nfix > 0) {
		v->nbad++;
		fprintf(v->log, "fsck_advfs finds %" PRIu64 " errors in the "
		    "volume.  Files that have no message here can have wrong "
		    "contents too.\n", res.nerr + res.nfix);
	}
}

int
advfs5_salvage(const advfs5_dev_t *vol, uint32_t n, const char *dir,
    uint32_t flags, FILE *log)
{
	struct v5 v = { .vol = vol, .nvol = n, .log = log };
	struct sets l = { NULL, 0, 0 };
	advfs_copy_set_t *set = NULL;
	uint32_t i;
	int rc;

	rc = advfs5_fs_open(&v.fs, vol, n);
	if (rc != ADVFS_E_OK) {
		fprintf(stderr, "%s\n", rc == ADVFS_E_NOENT ?
		    "volume 1 is missing, and nothing can be found without "
		    "it" : rc == ADVFS_E_CORRUPT ?
		    "these volumes do not belong together" :
		    rc == ADVFS_E_NOMEM ? "not enough memory" :
		    "the volumes cannot be read");
		return rc == ADVFS_E_NOMEM ? rc : ADVFS_E_IO;
	}
	rc = v5_load(&v, &l);
	if (rc == ADVFS_E_OK) {
		set = calloc((size_t)l.n + 1U, sizeof(*set));
		if (set == NULL)
			rc = ADVFS_E_NOMEM;
	}
	if (rc != ADVFS_E_OK) {
		fprintf(stderr, "not enough memory\n");
	} else {
		note_errors(&v);
		for (i = 0; i < l.n; i++) {
			set[i].src = &l.s[i].src;
			set[i].name = l.s[i].name;
			set[i].num = (uint32_t)l.s[i].set.num;
		}
		rc = advfs_salvage_sets(set, l.n, l.n > 1, dir, flags,
		    &v.nbad, &v.nomem, log);
	}
	free(set);
	for (i = 0; i < l.n; i++)
		advfs5_set_close(&l.s[i].set);
	free(l.s);
	for (i = 0; v.cells != NULL && i < n; i++)
		free(v.cells[i].run);
	free(v.cells);
	free(v.dom.vol);
	free(v.first);
	advfs5_fs_close(&v.fs);
	return rc;
}
