/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade_cmp.c -- compare a volume of version 4 with what an upgrade has
 * made of it.  See advfs_upgrade.h.
 *
 * Nothing here comes from the code that makes the new metadata.  It follows the
 * names from the root folder of both sides, so a file is found by its name and
 * not by the number that it should have got.
 */

#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs5_file.h"
#include "advfs5_folder.h"
#include "advfs_props.h"
#include "advfs_upgrade.h"
#include "advfs_vfsquota.h"

#define MAX_LINES	100U	/* more do not help */

struct name {
	char		*s;
	uint32_t	 len;
	uint64_t	 num;
};

struct names {
	struct name	*e;
	size_t		 n, alloc;
	bool		 nomem;
};

struct cmp {
	advfs_dom_t	*dom;
	advfs5_view_t	*fs;
	advfs5_set_t	 set;
	FILE		*out;
	uint64_t	 ndiff;
	uint64_t	*to;		/* new number of each old one, or 0 */
	uint64_t	 nold;
	uint8_t		*seen;		/* a bit for each new number */
	uint64_t	*queue;		/* old numbers, to look at */
	size_t		 head, tail;	/* each gets in once */
	uint64_t	 old;		/* the file that is compared */
};

static void
differ(struct cmp *c, const char *fmt, ...)
{
	va_list ap;

	if (c->ndiff++ >= MAX_LINES)
		return;
	fprintf(c->out, "File %" PRIu64 " of version 4: ", c->old);
	va_start(ap, fmt);
	vfprintf(c->out, fmt, ap);
	va_end(ap);
	fputc('\n', c->out);
}

/* Something of version 5 cannot be read: a difference, unless it is the drive */
static int
new_bad(struct cmp *c, int rc, const char *what)
{
	if (rc == ADVFS_E_NOMEM || rc == ADVFS_E_IO)
		return rc;
	differ(c, "%s cannot be read: %s", what, c->fs->why);
	return ADVFS_E_OK;
}

/* What the volume of version 4 has is damaged, unless it is the drive */
static int
old_bad(const struct cmp *c)
{
	return advfs_dom_nio(c->dom) > 0 ? ADVFS_E_IO : ADVFS_E_CORRUPT;
}

/* ------------------------------------------------------------------ */
/* Names                                                              */
/* ------------------------------------------------------------------ */

static bool
is_dots(const char *s, uint32_t len)
{
	return s[0] == '.' && (len == 1U || (len == 2U && s[1] == '.'));
}

static bool
add(struct names *l, const char *s, uint32_t len, uint64_t num)
{
	struct name *more;

	if (l->n == l->alloc) {
		more = realloc(l->e, (2U * l->alloc + 64U) * sizeof(*more));
		if (more == NULL)
			return false;
		l->e = more;
		l->alloc = 2U * l->alloc + 64U;
	}
	l->e[l->n].s = malloc((size_t)len + 1U);
	if (l->e[l->n].s == NULL)
		return false;
	memcpy(l->e[l->n].s, s, len);
	l->e[l->n].s[len] = '\0';
	l->e[l->n].len = len;
	l->e[l->n++].num = num;
	return true;
}

static void
drop(struct names *l)
{
	size_t i;

	for (i = 0; i < l->n; i++)
		free(l->e[i].s);
	free(l->e);
}

static int
name_cmp(const void *pa, const void *pb)
{
	const struct name *a = pa, *b = pb;
	const int d = memcmp(a->s, b->s, a->len < b->len ? a->len : b->len);

	return d != 0 ? d : a->len < b->len ? -1 : a->len > b->len;
}

static int
old_name(const advfs_dirent_t *de, void *arg)
{
	struct names *l = arg;

	if (is_dots(de->name, de->namelen))
		return 0;
	l->nomem = !add(l, de->name, de->namelen, de->tag.num);
	return l->nomem;
}

static int
new_name(const advfs5_name_t *n, void *arg)
{
	const char *s = (const char *)n->name;

	return is_dots(s, n->len) || add(arg, s, n->len, n->num) ?
	    ADVFS_E_OK : ADVFS_E_NOMEM;
}

/* The two names lead to the same file, or neither has led to one before */
static void
pair(struct cmp *c, const struct name *a, const struct name *b)
{
	char s[4U * ADVFS_DIR_MAX_NAME + 1U];

	(void)advfs_name_str(a->s, a->len, s, sizeof(s));
	if (a->num >= c->nold || b->num >= c->set.nfile) {
		differ(c, "\"%s\" leads to a file that does not exist", s);
		return;
	}
	if (c->to[a->num] == 0 && (c->seen[b->num / 8U] >> b->num % 8U & 1U) ==
	    0) {
		c->to[a->num] = b->num;
		c->seen[b->num / 8U] |= (uint8_t)(1U << b->num % 8U);
		c->queue[c->tail++] = a->num;
	} else if (c->to[a->num] != b->num) {
		differ(c, "\"%s\" leads to another file", s);
	}
}

static int
cmp_folder(struct cmp *c, const advfs_file_t *a, const advfs5_fh_t *b)
{
	struct names old = { .n = 0 }, new = { .n = 0 };
	char s[4U * ADVFS_DIR_MAX_NAME + 1U];
	const struct name *one;
	uint64_t nbad = 0;
	uint32_t bad = 0;
	size_t i = 0, k = 0;
	int rc, d;

	(void)advfs_dir_walk(c->dom, a, old_name, &old, &bad);
	rc = old.nomem ? ADVFS_E_NOMEM : bad > 0 ? old_bad(c) :
	    advfs5_folder_walk(c->fs, &c->set, b, new_name, &new, &nbad);
	if (rc == ADVFS_E_OK && nbad > 0)
		differ(c, "%" PRIu64 " blocks of the new folder are damaged",
		    nbad);
	if (rc == ADVFS_E_OK && old.n > 0)
		qsort(old.e, old.n, sizeof(*old.e), name_cmp);
	if (rc == ADVFS_E_OK && new.n > 0)
		qsort(new.e, new.n, sizeof(*new.e), name_cmp);
	while (rc == ADVFS_E_OK && (i < old.n || k < new.n)) {
		d = i == old.n ? 1 : k == new.n ? -1 :
		    name_cmp(&old.e[i], &new.e[k]);
		if (d == 0) {
			pair(c, &old.e[i++], &new.e[k++]);
			continue;
		}
		one = d < 0 ? &old.e[i++] : &new.e[k++];
		differ(c, "\"%s\" is %s", advfs_name_str(one->s, one->len, s,
		    sizeof(s)), d < 0 ? "missing" : "new");
	}
	drop(&old);
	drop(&new);
	return rc;
}

/* ------------------------------------------------------------------ */
/* Contents                                                           */
/* ------------------------------------------------------------------ */

/* Page n of version 4 is blocks 2n and 2n + 1 of version 5 */
#define BLKS_PG		2U

/*
 * Whatever is read in version 4 is read from the same place in version 5, and
 * what is a hole there is one here.  Behind the end of the file no block that
 * can be read is left, for that would appear when the file grows.
 */
static void
cmp_blocks(struct cmp *c, const advfs_file_t *a, const advfs5_fh_t *b)
{
	const uint64_t size = (uint64_t)a->attr.size;
	const uint64_t end = (size + ADVFS_UPGRADE_BLK - 1U) /
	    ADVFS_UPGRADE_BLK;
	const struct advfs5_extent *x = b->map.x, *xend = x + b->map.n;
	uint64_t off, to, n, want = 0, have = 0, rest = 0, left = 0, kept = 0;
	const advfs_run_t *r;
	bool half = false;

	if (b->tiny || b->map_cut || b->cells_cut) {
		differ(c, "its new contents are not in blocks, or damaged");
		return;
	}
	for (r = a->map.run; r < a->map.run + a->map.nrun; r++) {
		if (r->blk == ADVFS_XTNT_TERM)
			continue;
		off = (uint64_t)r->page * BLKS_PG;
		to = off + (uint64_t)r->cnt * BLKS_PG;
		n = to < end ? to : end;
		want += off < n ? n - off : 0;
		n = off > end ? off : end;
		rest += to > n ? to - n : 0;
		half = half || (end % BLKS_PG != 0 && off < end && end < to);
		/* Both lists are in the order of the file */
		while (x < xend && x->off + x->len <= off)
			x++;
		for (; off < to && x < xend && x->off < to; ) {
			if (x->off > off)
				off = x->off;
			n = (x->off + x->len < to ? x->off + x->len : to) - off;
			if (x->vd != 0 && (x->vd != 1U || x->blk + (off -
			    x->off) != (uint64_t)r->blk * BLKS_PG + (off -
			    (uint64_t)r->page * BLKS_PG))) {
				differ(c, "block %" PRIu64 " is at another "
				    "place", off);
				return;
			}
			if (x->vd != 0 && x->unwritten)
				kept += n;
			else if (x->vd != 0)
				have += n;
			off += n;
			if (off < x->off + x->len)
				break;
			x++;
		}
	}
	for (n = 0, x = b->map.x; x < xend; x++) {
		if (x->vd == 0)
			continue;
		if (x->unwritten)
			left += x->len;
		else
			n += x->len;
		if (x->unwritten ? x->off < end : x->off + x->len > end) {
			differ(c, "block %" PRIu64 " is on the wrong side of "
			    "its end", x->off);
			return;
		}
	}
	/* have: at the same place, n: all of them */
	if (have != want || n != want)
		differ(c, "it had %" PRIu64 " blocks, and %" PRIu64 " of %"
		    PRIu64 " are at the same place", want, have, n);
	/* The second half of its last page can be free now */
	if (kept != left || left > rest || rest - left > (half ? 1U : 0))
		differ(c, "%" PRIu64 " of %" PRIu64 " blocks behind its end are"
		    " at the same place, not %" PRIu64, kept, left, rest);
}

static int
cmp_target(struct cmp *c, const advfs_file_t *a, const advfs5_fh_t *b)
{
	uint8_t old[ADVFS_PGSZ], *new;
	uint64_t i, n, size = (uint64_t)a->attr.size;
	int rc;

	rc = advfs_file_page(c->dom, a, 0, old);
	if (rc != ADVFS_E_OK)
		return rc;
	new = malloc(c->fs->blk_size);
	if (new == NULL)
		return ADVFS_E_NOMEM;
	size = size < sizeof(old) ? size : sizeof(old);
	for (i = 0; i < size && rc == ADVFS_E_OK; i += n) {
		n = size - i < c->fs->blk_size ? size - i : c->fs->blk_size;
		rc = advfs5_file_read(c->fs, b, i / c->fs->blk_size, new);
		if (rc == ADVFS_E_OK && memcmp(new, old + i, (size_t)n) != 0) {
			differ(c, "it links to another name");
			break;
		}
	}
	free(new);
	return rc == ADVFS_E_OK ? rc : new_bad(c, rc, "its target");
}

/* ------------------------------------------------------------------ */
/* Attributes                                                         */
/* ------------------------------------------------------------------ */

struct attrs {
	struct cmp	*c;
	const advfs_props_t *old;
	uint32_t	 n;
};

static int
cmp_attr(const advfs5_xattr_t *x, void *arg)
{
	static const char *const space[] = {
		[ADVFS5_ATTR_USER] = "user.",
		[ADVFS5_ATTR_TRUSTED] = "trusted.",
		[ADVFS5_ATTR_SECURITY] = "security.",
		[ADVFS5_ATTR_ACL] = "system.posix_acl_access",
		[ADVFS5_ATTR_ACL_DEFAULT] = "system.posix_acl_default",
	};
	struct attrs *l = arg;
	char name[512], s[4U * ADVFS_PL_NAME_MAX + 1U];
	const advfs_prop_t *p;
	size_t n;

	l->n++;
	if (x->space == 0 || x->space >= sizeof(space) / sizeof(space[0]) ||
	    x->value == NULL || x->name_len > 255U) {
		differ(l->c, "a new attribute is damaged");
		return ADVFS_E_OK;
	}
	n = strlen(space[x->space]);
	memcpy(name, space[x->space], n);
	if (x->name_len > 0)
		memcpy(name + n, x->name, x->name_len);
	n += x->name_len;
	for (p = l->old->prop; p < l->old->prop + l->old->nprop; p++)
		if (p->namelen == n && memcmp(p->name, name, n) == 0)
			break;
	if (p == l->old->prop + l->old->nprop)
		differ(l->c, "a new attribute has no old one");
	else if (p->valuelen != x->value_len || (p->valuelen > 0 &&
	    memcmp(p->value, x->value, p->valuelen) != 0))
		differ(l->c, "attribute %s has another value", advfs_name_str(
		    p->name, p->namelen, s, sizeof(s)));
	return ADVFS_E_OK;
}

/* The new names are different ones, which the check of version 5 looks after */
static int
cmp_attrs(struct cmp *c, const advfs_file_t *a, const advfs5_fh_t *b)
{
	advfs_props_t old;
	struct attrs l = { .c = c, .old = &old };
	uint32_t i;
	int rc;

	rc = advfs_props_load(c->dom, a, &old);
	if (rc != ADVFS_E_OK)
		return rc;
	if (old.why != NULL || old.old)
		rc = old.io ? ADVFS_E_IO : ADVFS_E_CORRUPT;
	for (i = 0; i < old.nprop && rc == ADVFS_E_OK; i++)
		if (old.prop[i].bad != NULL)
			rc = ADVFS_E_CORRUPT;
	if (rc == ADVFS_E_OK) {
		rc = advfs5_file_attrs(c->fs, b, cmp_attr, &l);
		if (rc != ADVFS_E_OK)
			rc = new_bad(c, rc, "its attributes");
		if (l.n != old.nprop)
			differ(c, "%" PRIu32 " attributes, not %" PRIu32, l.n,
			    old.nprop);
	}
	advfs_props_free(&old);
	return rc;
}

static void
cmp_num(struct cmp *c, const char *what, uint64_t old, uint64_t new)
{
	if (old != new)
		differ(c, "%s is %" PRIu64 ", not %" PRIu64, what, new, old);
}

static void
cmp_record(struct cmp *c, const advfs_attr_t *a, const advfs5_file_t *r)
{
	const uint32_t type = a->mode >> ADVFS5_FT_SHIFT;
	const uint32_t f = ADVFS_R32(r->flags);

	cmp_num(c, "the mode", a->mode, ADVFS_R16(r->mode));
	cmp_num(c, "the owner", a->uid, ADVFS_R32(r->uid));
	cmp_num(c, "the group", a->gid, ADVFS_R32(r->gid));
	cmp_num(c, "the number of links", a->nlink, ADVFS_R32(r->nlink));
	/* A folder has the size of its blocks */
	if (type != ADVFS5_FT_DIR)
		cmp_num(c, "the size", (uint64_t)a->size, ADVFS_R64(r->size));
	cmp_num(c, "the time of the last access", (uint64_t)a->atime,
	    ADVFS_R64(r->atime));
	cmp_num(c, "the time of the last change", (uint64_t)a->mtime,
	    ADVFS_R64(r->mtime));
	cmp_num(c, "the time of the last change of its record",
	    (uint64_t)a->ctime, ADVFS_R64(r->ctime));
	cmp_num(c, "the ns of the last access", (uint32_t)a->atime_ns,
	    ADVFS_R32(r->atime_ns));
	cmp_num(c, "the ns of the last change", (uint32_t)a->mtime_ns,
	    ADVFS_R32(r->mtime_ns));
	cmp_num(c, "the ns of the last change of its record",
	    (uint32_t)a->ctime_ns, ADVFS_R32(r->ctime_ns));
	if (((f & ADVFS5_FL_IMMUTABLE) != 0) != ((a->flags &
	    (ADVFS_UF_IMMUTABLE | ADVFS_SF_IMMUTABLE)) != 0) ||
	    ((f & ADVFS5_FL_APPEND) != 0) != ((a->flags & (ADVFS_UF_APPEND |
	    ADVFS_SF_APPEND)) != 0) ||
	    ((f & ADVFS5_FL_NODUMP) != 0) != ((a->flags & ADVFS_UF_NODUMP) !=
	    0) || (f & ~(ADVFS5_FL_IMMUTABLE | ADVFS5_FL_APPEND |
	    ADVFS5_FL_NODUMP)) != 0)
		differ(c, "the flags are %#" PRIx32 ", and were %#" PRIx32, f,
		    a->flags);
	if (type != ADVFS5_FT_CHR && type != ADVFS5_FT_BLK)
		return;
	cmp_num(c, "the major number", a->rdev >> 8 & 0xfffU,
	    ADVFS_R32(r->major));
	cmp_num(c, "the minor number", (a->rdev & 0xffU) |
	    (a->rdev >> 20) << 8, ADVFS_R32(r->minor));
}

/* ------------------------------------------------------------------ */
/* Quotas                                                             */
/* ------------------------------------------------------------------ */

/* Blocks have 4 KiB, and a limit may only be raised to full ones */
static bool
same_limit(uint64_t kib, uint64_t blks)
{
	return blks == kib / 4U + (kib % 4U != 0);
}

/* A time can be gone if the use is not above the limit any more, or new */
static bool
same_until(uint64_t old, uint64_t new)
{
	return old == 0 || new == 0 || old == new;
}

static bool
same_entry(const advfs_vq_entry_t *a, const advfs5_quota_t *b)
{
	return same_limit(a->kib_hard, ADVFS_R64(b->blks_hard)) &&
	    same_limit(a->kib_soft, ADVFS_R64(b->blks_soft)) &&
	    a->files_hard == ADVFS_R64(b->files_hard) &&
	    a->files_soft == ADVFS_R64(b->files_soft) &&
	    same_until(a->kib_until, ADVFS_R64(b->blks_until)) &&
	    same_until(a->files_until, ADVFS_R64(b->files_until));
}

/* All entries of a block.  l goes on to the next limit of version 4. */
static void
cmp_entries(struct cmp *c, const advfs_vq_t *q, uint32_t *l, uint64_t id,
    const advfs5_quota_t *e, uint32_t n)
{
	static const advfs_vq_entry_t none;
	const advfs_vq_entry_t *a;

	for (; n > 0; n--, e++, id++) {
		while (*l < q->n && q->e[*l].id < id) {
			differ(c, "the limits of %" PRIu32 " are missing",
			    q->e[*l].id);
			(*l)++;
		}
		a = *l < q->n && q->e[*l].id == id ? &q->e[(*l)++] : &none;
		if (id == 0) {
			cmp_num(c, "the time for blocks", q->kib_grace,
			    ADVFS_R64(e->blks_until));
			cmp_num(c, "the time for files", q->files_grace,
			    ADVFS_R64(e->files_until));
		} else if (!same_entry(a, e)) {
			differ(c, "the limits of %" PRIu64 " are other ones",
			    id);
		}
	}
}

static int
cmp_limits(struct cmp *c, const advfs_vq_t *q, const advfs5_fh_t *f)
{
	const uint32_t per = (c->fs->blk_size - (uint32_t)sizeof(advfs5_blk_t)) /
	    (uint32_t)sizeof(advfs5_quota_t);
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_QUOTA, .fileset = c->set.num,
		.file = f->num, .reuse = f->reuse,
	};
	struct advfs5_extent x;
	uint32_t l = 0;
	bool first = false;
	uint8_t *buf;
	int rc = ADVFS_E_OK;

	buf = malloc(c->fs->blk_size);
	if (buf == NULL)
		return ADVFS_E_NOMEM;
	while (rc == ADVFS_E_OK && advfs5_map_find(&f->map, owner.pos, &x)) {
		if (x.vd == 0) {
			owner.pos = x.off + x.len;
			continue;
		}
		first = first || owner.pos == 0;
		rc = advfs5_fs_block(c->fs, &f->map, &owner, buf);
		if (rc != ADVFS_E_OK)
			rc = new_bad(c, rc, "a block of the limits");
		else
			cmp_entries(c, q, &l, owner.pos * per,
			    (const advfs5_quota_t *)(const void *)(buf +
			    sizeof(advfs5_blk_t)), per);
		owner.pos++;
	}
	if (l < q->n)
		differ(c, "the limits of %" PRIu32 " are missing", q->e[l].id);
	if (rc == ADVFS_E_OK && !first)
		differ(c, "the times of the quotas are missing");
	free(buf);
	return rc;
}

static bool
quota_on(const struct cmp *c, uint32_t kind)
{
	return (ADVFS_R32(c->set.rec.flags) >> kind & 1U) != 0;
}

static int
cmp_quota(struct cmp *c, uint32_t kind)
{
	static const char *const name[] = { "/aquota.user", "/aquota.group" };
	const bool on = quota_on(c, kind);
	advfs_vq_t q;
	advfs_file_t a;
	advfs5_fh_t b;
	uint32_t tag;
	bool limits;
	int rc;

	memset(&q, 0, sizeof(q));
	rc = advfs_path_lookup(c->dom, name[kind], &tag);
	if (rc == ADVFS_E_OK) {
		c->old = tag;
		rc = advfs_file_open(c->dom, tag, &a);
		if (rc != ADVFS_E_OK)
			return rc;
		rc = advfs_vq_load(c->dom, &a, kind == 0 ? ADVFS_VQ_USER :
		    ADVFS_VQ_GROUP, &q);
		advfs_file_close(&a);
		if (rc != ADVFS_E_OK)
			return rc;
		if (q.why != NULL)
			rc = ADVFS_E_CORRUPT;
	} else if (rc == ADVFS_E_NOENT) {
		c->old = ADVFS_TAG_ROOT;
		rc = ADVFS_E_OK;
	} else if (rc == ADVFS_E_CORRUPT) {
		rc = old_bad(c);
	}
	limits = q.n > 0 && q.e[q.n - 1U].id != 0;
	if (rc == ADVFS_E_OK && on != limits)
		differ(c, "quotas are %s, and were %s", on ? "on" : "off",
		    limits ? "on" : "off");
	if (rc == ADVFS_E_OK && on && limits) {
		rc = advfs5_file_open(c->fs, &c->set, ADVFS5_FILE_USRQUOTA +
		    kind, &b);
		if (rc == ADVFS_E_OK) {
			rc = cmp_limits(c, &q, &b);
			advfs5_file_close(&b);
		} else {
			rc = new_bad(c, rc, "the file with the limits");
		}
	}
	advfs_vq_free(&q);
	return rc;
}

/* ------------------------------------------------------------------ */
/* All of it                                                          */
/* ------------------------------------------------------------------ */

static int
cmp_file(struct cmp *c)
{
	advfs_file_t a;
	advfs5_fh_t b;
	int rc;

	rc = advfs_file_open(c->dom, (uint32_t)c->old, &a);
	if (rc != ADVFS_E_OK)
		return rc;
	if (!a.has_attr || a.map.err != ADVFS_MAP_OK) {
		rc = a.map.err == ADVFS_MAP_IO ? ADVFS_E_IO : ADVFS_E_CORRUPT;
		advfs_file_close(&a);
		return rc;
	}
	rc = advfs5_file_open(c->fs, &c->set, c->to[c->old], &b);
	if (rc != ADVFS_E_OK) {
		advfs_file_close(&a);
		return new_bad(c, rc, "its new record");
	}
	cmp_record(c, &a.attr, &b.rec);
	if (b.cells_cut || b.map_cut)
		differ(c, "%s", b.why);
	switch (a.attr.mode >> ADVFS5_FT_SHIFT) {
	case ADVFS5_FT_DIR:
		rc = cmp_folder(c, &a, &b);
		break;
	case ADVFS5_FT_REG:
		cmp_blocks(c, &a, &b);
		break;
	case ADVFS5_FT_LNK:
		rc = cmp_target(c, &a, &b);
		break;
	default:
		if (b.map.n > 0 || b.tiny)
			differ(c, "it has contents");
		break;
	}
	if (rc == ADVFS_E_OK)
		rc = cmp_attrs(c, &a, &b);
	advfs5_file_close(&b);
	advfs_file_close(&a);
	return rc;
}

/* The directory of the files is without holes, so it is not larger than the
 * volume */
static bool
files_whole(const advfs5_set_t *set)
{
	size_t i;

	for (i = 0; i < set->files.n; i++)
		if (set->files.x[i].vd == 0 || set->files.x[i].unwritten)
			return false;
	return set->nfile > ADVFS5_FILE_ROOT;
}

/* A file that no name has led to */
static int
cmp_rest(struct cmp *c)
{
	advfs_file_t a;
	advfs5_fh_t b;
	uint64_t n;
	int rc;

	for (n = ADVFS_TAG_ROOT; n < c->nold; n++) {
		if (c->to[n] != 0)
			continue;
		rc = advfs_file_open(c->dom, (uint32_t)n, &a);
		if (rc == ADVFS_E_NOENT)
			continue;
		if (rc != ADVFS_E_OK)
			return rc;
		advfs_file_close(&a);
		c->old = n;
		differ(c, "it has no name");
	}
	c->old = ADVFS_TAG_ROOT;
	for (n = ADVFS5_FILE_ROOT; n < c->set.nfile; n++) {
		if ((c->seen[n / 8U] >> n % 8U & 1U) != 0 ||
		    (n == ADVFS5_FILE_USRQUOTA && quota_on(c, 0)) ||
		    (n == ADVFS5_FILE_USRQUOTA + 1U && quota_on(c, 1)))
			continue;
		rc = advfs5_file_open(c->fs, &c->set, n, &b);
		if (rc == ADVFS_E_NOENT)
			continue;
		if (rc == ADVFS_E_OK)
			advfs5_file_close(&b);
		else if (rc == ADVFS_E_NOMEM || rc == ADVFS_E_IO)
			return rc;
		differ(c, "the new file %" PRIu64 " is none of the old ones",
		    n);
	}
	return ADVFS_E_OK;
}

static int
cmp_fileset(struct cmp *c)
{
	const advfs_fileset_entry_t *fe;
	advfs_file_t f;
	char old[ADVFS_BFS_NAME_SZ + 1U], new[sizeof(c->set.rec.name) + 1U];
	int rc;

	rc = advfs_file_open(c->dom, ADVFS_TAG_FILESET, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	fe = advfs_rec_find(&f.mc, ADVFS_BSR_BFS_ATTR, sizeof(*fe), NULL);
	if (fe != NULL) {
		memset(old, 0, sizeof(old));
		memset(new, 0, sizeof(new));
		memcpy(old, fe->setName, sizeof(fe->setName));
		memcpy(new, c->set.rec.name, sizeof(c->set.rec.name));
		if (strcmp(old, new) != 0)
			differ(c, "the fileset has another name");
	}
	advfs_file_close(&f);
	return fe == NULL ? ADVFS_E_CORRUPT : ADVFS_E_OK;
}

int
advfs_upgrade_compare(advfs_dom_t *dom, advfs5_view_t *fs, FILE *out,
    uint64_t *ndiff)
{
	struct cmp c = { .dom = dom, .fs = fs, .out = out,
	    .old = ADVFS_TAG_ROOT };
	uint32_t kind;
	int rc;

	*ndiff = 0;
	/* Not all numbers are known then */
	if (dom->td_err != ADVFS_E_OK)
		return dom->td_err;
	rc = advfs5_set_open(fs, 1, &c.set);
	if (rc != ADVFS_E_OK) {
		rc = new_bad(&c, rc, "the new fileset");
		*ndiff = c.ndiff;
		return rc;
	}
	if (!files_whole(&c.set)) {
		differ(&c, "the new list of files has holes, or is empty");
		advfs5_set_close(&c.set);
		*ndiff = c.ndiff;
		return ADVFS_E_OK;
	}
	c.nold = (uint64_t)dom->td_pages * ADVFS_TD_TAGS_PG;
	c.to = calloc((size_t)c.nold + 1U, sizeof(*c.to));
	c.queue = calloc((size_t)c.nold + 1U, sizeof(*c.queue));
	c.seen = calloc((size_t)(c.set.nfile / 8U) + 1U, 1);
	if (c.to == NULL || c.queue == NULL || c.seen == NULL)
		rc = ADVFS_E_NOMEM;
	else if (c.nold <= ADVFS_TAG_ROOT)
		rc = ADVFS_E_CORRUPT;
	if (rc == ADVFS_E_OK) {
		c.to[ADVFS_TAG_ROOT] = ADVFS5_FILE_ROOT;
		c.seen[0] |= 1U << ADVFS5_FILE_ROOT;
		c.queue[c.tail++] = ADVFS_TAG_ROOT;
		rc = cmp_fileset(&c);
	}
	while (rc == ADVFS_E_OK && c.head < c.tail) {
		c.old = c.queue[c.head++];
		rc = cmp_file(&c);
	}
	if (rc == ADVFS_E_OK)
		rc = cmp_rest(&c);
	for (kind = 0; kind < 2U && rc == ADVFS_E_OK; kind++)
		rc = cmp_quota(&c, kind);
	free(c.to);
	free(c.queue);
	free(c.seen);
	advfs5_set_close(&c.set);
	*ndiff = c.ndiff;
	/* What could not be read can be the reason for a difference */
	return rc == ADVFS_E_OK && advfs_dom_nio(dom) > 0 ? ADVFS_E_IO : rc;
}
