/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade_plan.c -- plan the metadata of version 5 for a volume of version
 * 4, in its free blocks.  See advfs_upgrade.h.
 *
 * The plan and what is written later come from the same code, once with a function
 * that takes the blocks and once without.
 */

#include <sys/time.h>

#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_dir.h"
#include "advfs/ods_endian.h"
#include "advfs/ods_validate.h"
#include "advfs5_crc.h"
#include "advfs5_hdr.h"
#include "advfs5_jrnl.h"
#include "advfs5_quota.h"
#include "advfs_io_posix.h"
#include "advfs_props.h"
#include "advfs_upgrade.h"
#include "advfs_vfsquota.h"

#define FSET		ADVFS5_BUILD_FILESET
#define BLKS_PG		(ADVFS_PGSZ / ADVFS_UPGRADE_BLK)
#define KIB_BLK		(ADVFS_UPGRADE_BLK / 1024U)
#define NKINDS		2U	/* of quotas */
#define NONE		UINT64_MAX

/* What is known of a number of version 4 */
struct num {
	uint64_t	 parent;	/* old number of the folder with its first
					 * name, 0 if there is none */
	uint32_t	 to;		/* number in version 5 */
	uint32_t	 reuse;		/* of that */
	uint8_t		 type;		/* ADVFS5_FT_, 0 if it is free */
};

/* What a user or group has */
struct use {
	uint32_t	 id;
	uint64_t	 files, blks;
};

struct quota {
	bool		 on;
	advfs_vq_t	 q;		/* the limits */
	struct use	*u;
	size_t		 n, alloc;
};

struct plan {
	advfs_dom_t	*dom;
	FILE		*out;		/* NULL: there is nothing to say */
	advfs5_build_t	 b;
	struct num	*num;		/* by old number */
	uint64_t	 nnum;
	advfs5_filenum_t *entry;	/* by new number */
	uint64_t	 nentry;	/* up to the last one in use */
	struct quota	 quota[NKINDS];
	advfs5_fileset_t fset;
	uint64_t	 files, blks;	/* of the fileset */
	/* While a folder is made */
	struct advfs5_new_folder folder;
	uint64_t	 in;		/* old number of the folder */
	bool		 bad;
	const advfs_upgrade_plan_t *want;	/* or NULL */
	uint64_t	 nput;		/* blocks that were given out */
	advfs_upgrade_plan_t *sum;	/* gets their checksums, or NULL */
	size_t		 sum_alloc;
	advfs5_put_t	 put;
	void		*ctx;
};

/* ------------------------------------------------------------------ */
/* The volume of version 4                                            */
/* ------------------------------------------------------------------ */

/* Each file is read more than once, and any of these reads can fail.  What there is
 * of its map then must not pass for all of it. */
static int
open_file(const struct plan *p, uint32_t n, advfs_file_t *f)
{
	int rc = advfs_file_open(p->dom, n, f);

	if (rc != ADVFS_E_OK || f->map.err == ADVFS_MAP_OK)
		return rc;
	rc = f->map.err == ADVFS_MAP_IO ? ADVFS_E_IO : ADVFS_E_CORRUPT;
	advfs_file_close(f);
	return rc;
}

/* What has blocks in version 4 keeps them */
static int
take_map(struct plan *p, const advfs_map_t *map)
{
	const advfs_run_t *r;

	if (map->err != ADVFS_MAP_OK)
		return map->err == ADVFS_MAP_IO ? ADVFS_E_IO : ADVFS_E_CORRUPT;
	for (r = map->run; r < map->run + map->nrun; r++) {
		if (r->blk == ADVFS_XTNT_TERM)
			continue;
		if (r->vd != 1U)
			return ADVFS_E_CORRUPT;
		advfs5_build_take(&p->b, (uint64_t)r->blk * BLKS_PG,
		    (uint64_t)r->cnt * BLKS_PG);
	}
	return p->b.rc;
}

/* The first source for what is in use: the bitmap */
static int
take_bitmap(struct plan *p)
{
	const uint32_t pgs = p->dom->vol[0].pgs;
	advfs_sbm_page_t pg;
	uint32_t page, i;
	uint64_t blk;
	int rc;

	for (page = 0; page <= (pgs - 1U) / ADVFS_SBM_BITS; page++) {
		rc = advfs_rsv_read(p->dom, 1, ADVFS_RSV_SBM, page, &pg);
		if (rc != ADVFS_E_OK)
			return rc;
		for (i = 0; i < ADVFS_SBM_BITS; i++) {
			blk = (uint64_t)page * ADVFS_SBM_BITS + i;
			if (blk < pgs && (ADVFS_R32(pg.map[i / 32U]) >>
			    i % 32U & 1U) != 0)
				advfs5_build_take(&p->b, blk * BLKS_PG,
				    BLKS_PG);
		}
	}
	return p->b.rc;
}

/* The second one: all that leads to a block.  Files follow in see_file(). */
static int
take_metadata(struct plan *p)
{
	uint32_t i;
	int rc = ADVFS_E_OK;

	advfs5_build_take(&p->b, 0, (MSFS_RESERVED_BLKS + 1U) * BLKS_PG);
	for (i = 0; i < ADVFS_NRSV && rc == ADVFS_E_OK; i++)
		rc = take_map(p, &p->dom->vol[0].rsv[i]);
	return rc;
}

static uint32_t
type_of(const advfs_file_t *f)
{
	return f->attr.mode >> ADVFS5_FT_SHIFT & 0xfU;
}

static int
see_file(struct plan *p, uint64_t n)
{
	advfs_tag_record_t rec;
	struct num *num = &p->num[n];
	advfs_file_t f;
	int rc;

	rc = open_file(p, (uint32_t)n, &f);
	if (rc == ADVFS_E_NOENT) {
		/* The last file that had the number */
		if (advfs_tag_read(p->dom, (uint32_t)n, &rec) == ADVFS_E_OK)
			num->reuse = ADVFS_R16(rec.u.free_slot.seqNo);
		return ADVFS_E_OK;
	}
	if (rc != ADVFS_E_OK)
		return rc;
	rc = !f.has_attr || type_of(&f) == 0 ? ADVFS_E_CORRUPT :
	    take_map(p, &f.map);
	num->reuse = f.tag.seq & ~(uint32_t)ADVFS_TD_IN_USE;
	num->reuse += num->reuse == 0;
	num->type = (uint8_t)type_of(&f);
	num->to = (uint32_t)n;
	advfs_file_close(&f);
	return rc;
}

/* The numbers below 16 are for quotas and the like.  Files that have one get the
 * first ones that are free. */
static int
new_numbers(struct plan *p)
{
	uint64_t n, to = ADVFS5_FILE_FIRST;

	for (n = ADVFS5_FILE_ROOT + 1U; n < ADVFS5_FILE_FIRST && n < p->nnum;
	    n++) {
		if (p->num[n].type == 0)
			continue;
		while (to < p->nnum && p->num[to].to != 0)
			to++;
		if (to > UINT32_MAX)
			return ADVFS_E_SIZE_OVERFLOW;
		p->num[n].to = (uint32_t)to;
		if (to < p->nnum) {
			p->num[n].reuse = p->num[to].reuse + 1U;
			/* It counts as in use from now on */
			p->num[to].to = (uint32_t)to;
		} else {
			p->num[n].reuse = 1;
		}
		to++;
	}
	for (n = 0; n < p->nnum; n++)
		if (p->num[n].type != 0 && p->num[n].to >= p->nentry)
			p->nentry = (uint64_t)p->num[n].to + 1U;
	/* The files of the quotas can come on top */
	if (p->nentry < ADVFS5_FILE_FIRST)
		p->nentry = ADVFS5_FILE_FIRST;
	p->entry = calloc((size_t)p->nentry, sizeof(*p->entry));
	if (p->entry == NULL)
		return ADVFS_E_NOMEM;
	for (n = ADVFS5_FILE_FIRST; n < p->nnum && n < p->nentry; n++)
		if (p->num[n].type == 0)
			p->entry[n].reuse = ADVFS_W32(p->num[n].reuse);
	return ADVFS_E_OK;
}

static bool
is_dots(const advfs_dirent_t *de)
{
	return de->name[0] == '.' && (de->namelen == 1U ||
	    (de->namelen == 2U && de->name[1] == '.'));
}

static int
see_name(const advfs_dirent_t *de, void *arg)
{
	struct plan *p = arg;
	struct num *num;

	if (is_dots(de))
		return 0;
	num = de->tag.num < p->nnum ? &p->num[de->tag.num] : NULL;
	if (num == NULL || num->type == 0) {
		p->bad = true;
		return 1;
	}
	if (num->parent == 0)
		num->parent = p->in;
	return 0;
}

static int
walk(struct plan *p, uint64_t n, const advfs_file_t *f,
    int (*fn)(const advfs_dirent_t *, void *))
{
	uint32_t bad;

	p->in = n;
	p->bad = false;
	(void)advfs_dir_walk(p->dom, f, fn, p, &bad);
	return p->b.rc != ADVFS_E_OK ? p->b.rc : p->bad || bad > 0 ?
	    advfs_dom_nio(p->dom) > 0 ? ADVFS_E_IO : ADVFS_E_CORRUPT :
	    ADVFS_E_OK;
}

/* The folder of each file, which is the one with its first name */
static int
see_names(struct plan *p)
{
	advfs_file_t f;
	uint64_t n;
	int rc = ADVFS_E_OK;

	for (n = ADVFS5_FILE_ROOT; n < p->nnum && rc == ADVFS_E_OK; n++) {
		if (p->num[n].type != ADVFS5_FT_DIR)
			continue;
		rc = open_file(p, (uint32_t)n, &f);
		if (rc != ADVFS_E_OK)
			break;
		rc = walk(p, n, &f, see_name);
		advfs_file_close(&f);
	}
	if (rc != ADVFS_E_OK)
		return rc;
	if (p->nnum <= ADVFS5_FILE_ROOT ||
	    p->num[ADVFS5_FILE_ROOT].type != ADVFS5_FT_DIR)
		return ADVFS_E_CORRUPT;
	p->num[ADVFS5_FILE_ROOT].parent = ADVFS5_FILE_ROOT;
	/* A file that was deleted while it was open has no name, and the check
	 * does not let that through */
	for (n = ADVFS5_FILE_ROOT; n < p->nnum; n++)
		if (p->num[n].type != 0 && p->num[n].parent == 0)
			return ADVFS_E_CORRUPT;
	return ADVFS_E_OK;
}

static int
see_all(struct plan *p)
{
	uint64_t n;
	int rc;

	p->nnum = (uint64_t)p->dom->td_pages * ADVFS_TD_TAGS_PG;
	p->num = calloc((size_t)p->nnum + 1U, sizeof(*p->num));
	if (p->num == NULL)
		return ADVFS_E_NOMEM;
	rc = take_bitmap(p);
	if (rc == ADVFS_E_OK)
		rc = take_metadata(p);
	for (n = ADVFS5_FILE_ROOT; n < p->nnum && rc == ADVFS_E_OK; n++)
		rc = see_file(p, n);
	if (rc == ADVFS_E_OK)
		rc = new_numbers(p);
	return rc == ADVFS_E_OK ? see_names(p) : rc;
}

/* ------------------------------------------------------------------ */
/* Quotas                                                             */
/* ------------------------------------------------------------------ */

static const char *const kind_file[NKINDS] = { "/aquota.user",
    "/aquota.group" };
static const char *const kind_name[NKINDS] = { "user", "group" };

/* Only a file with a limit turns the quotas on.  Id 0 has none in version 5. */
static int
load_limits(struct plan *p, uint32_t kind)
{
	struct quota *q = &p->quota[kind];
	advfs_file_t f;
	uint32_t tag;
	int rc;

	rc = advfs_path_lookup(p->dom, kind_file[kind], &tag);
	if (rc != ADVFS_E_OK)
		return rc == ADVFS_E_NOENT ? ADVFS_E_OK : rc;
	rc = open_file(p, tag, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	rc = advfs_vq_load(p->dom, &f, kind == 0 ? ADVFS_VQ_USER :
	    ADVFS_VQ_GROUP, &q->q);
	advfs_file_close(&f);
	if (rc != ADVFS_E_OK)
		return rc;
	if (q->q.why != NULL)
		return ADVFS_E_CORRUPT;
	q->on = q->q.n > (q->q.n > 0 && q->q.e[0].id == 0 ? 1U : 0);
	return ADVFS_E_OK;
}

static int
use_cmp(const void *pa, const void *pb)
{
	const struct use *a = pa, *b = pb;

	return a->id < b->id ? -1 : a->id > b->id;
}

/* One entry for each id, in their order */
static void
sum_uses(struct quota *q)
{
	size_t i, k = 0;

	if (q->n == 0)
		return;
	qsort(q->u, q->n, sizeof(*q->u), use_cmp);
	for (i = 1; i < q->n; i++) {
		if (q->u[i].id != q->u[k].id) {
			q->u[++k] = q->u[i];
			continue;
		}
		q->u[k].files += q->u[i].files;
		q->u[k].blks += q->u[i].blks;
	}
	q->n = k + 1U;
}

static bool
add_use(struct quota *q, uint32_t id, uint64_t files, uint64_t blks)
{
	struct use *more;

	if (q->n == q->alloc) {
		sum_uses(q);
		if (q->n >= q->alloc / 2U) {
			more = realloc(q->u, (2U * q->alloc + 1024U) *
			    sizeof(*more));
			if (more == NULL)
				return false;
			q->u = more;
			q->alloc = 2U * q->alloc + 1024U;
		}
	}
	q->u[q->n].id = id;
	q->u[q->n].files = files;
	q->u[q->n++].blks = blks;
	return true;
}

static void
say_over(const struct plan *p, uint32_t kind, uint32_t id,
    const advfs5_quota_t *e)
{
	const uint64_t blks = ADVFS_R64(e->blks), files = ADVFS_R64(e->files);
	const uint64_t bs = ADVFS_R64(e->blks_soft), bh = ADVFS_R64(
	    e->blks_hard), fs = ADVFS_R64(e->files_soft),
	    fh = ADVFS_R64(e->files_hard);

	if (p->out == NULL || !((bs != 0 && blks > bs) || (bh != 0 && blks >
	    bh) || (fs != 0 && files > fs) || (fh != 0 && files > fh)))
		return;
	fprintf(p->out, "%s %" PRIu32 " will have %" PRIu64 " KiB in %" PRIu64
	    " files, which is more than a limit\n", kind_name[kind], id,
	    blks * KIB_BLK, files);
}

/* The entry of an id, which can have limits, or files, or both */
static void
quota_entry(const struct plan *p, uint32_t kind, advfs5_quota_t *e,
    const advfs_vq_entry_t *limit, const struct use *use, uint32_t id)
{
	const advfs_vq_t *q = &p->quota[kind].q;
	struct advfs5_quota_grace grace = {
		.blks = q->kib_grace, .files = q->files_grace,
	};

	if (use != NULL) {
		e->files = ADVFS_W64(use->files);
		e->blks = ADVFS_W64(use->blks);
	}
	if (id == 0) {
		e->blks_until = ADVFS_W64(grace.blks);
		e->files_until = ADVFS_W64(grace.files);
		return;
	}
	if (limit == NULL)
		return;
	grace.blks = grace.blks != 0 ? grace.blks : ADVFS5_QUOTA_GRACE;
	grace.files = grace.files != 0 ? grace.files : ADVFS5_QUOTA_GRACE;
	e->blks_hard = ADVFS_W64((limit->kib_hard + KIB_BLK - 1U) / KIB_BLK);
	e->blks_soft = ADVFS_W64((limit->kib_soft + KIB_BLK - 1U) / KIB_BLK);
	e->files_hard = ADVFS_W64(limit->files_hard);
	e->files_soft = ADVFS_W64(limit->files_soft);
	/* A time that runs goes on */
	e->blks_until = ADVFS_W64(limit->kib_until);
	e->files_until = ADVFS_W64(limit->files_until);
	advfs5_quota_new_limits(e, p->b.sec, &grace);
	say_over(p, kind, id, e);
}

/* All blocks that have an id with files or limits, and the one of id 0 */
static int
make_quota(struct plan *p, uint32_t kind)
{
	const uint32_t per = advfs5_per_blk(p->b.size, sizeof(advfs5_quota_t));
	struct quota *q = &p->quota[kind];
	const advfs_vq_entry_t *l = q->q.e, *lend = l + q->q.n;
	advfs5_new_file_t f;
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_QUOTA, .fileset = FSET,
		.file = ADVFS5_FILE_USRQUOTA + kind, .reuse = 1,
	};
	const struct use *u, *uend;
	uint64_t id = 0, blk = 0;
	uint8_t *buf;
	bool open = false;
	int rc;

	if (!q->on)
		return ADVFS_E_OK;
	buf = malloc(p->b.size);
	if (buf == NULL)
		return ADVFS_E_NOMEM;
	sum_uses(q);
	u = q->u;
	uend = u + q->n;
	memset(&f, 0, sizeof(f));
	for (; id != NONE && p->b.rc == ADVFS_E_OK; ) {
		if (!open || id / per != owner.pos) {
			if (open)
				advfs5_build_put(&p->b, blk, buf);
			owner.pos = id / per;
			blk = advfs5_build_blk(&p->b, &f.list, owner.pos,
			    &owner, buf);
			open = true;
		}
		quota_entry(p, kind, (advfs5_quota_t *)(void *)(buf +
		    sizeof(advfs5_blk_t)) + id % per,
		    l < lend && l->id == id ? l : NULL,
		    u < uend && u->id == id ? u : NULL, (uint32_t)id);
		if (l < lend && l->id == id)
			l++;
		if (u < uend && u->id == id)
			u++;
		id = l < lend ? l->id : NONE;
		if (u < uend && u->id < id)
			id = u->id;
	}
	if (open)
		advfs5_build_put(&p->b, blk, buf);
	free(buf);
	f.fileset = FSET;
	f.num = owner.file;
	f.reuse = owner.reuse;
	f.rec.mode = ADVFS_W16(ADVFS5_FT_REG << ADVFS5_FT_SHIFT | 0600U);
	f.rec.nlink = ADVFS_W32(1);
	f.rec.atime = f.rec.mtime = f.rec.ctime = f.rec.btime =
	    ADVFS_W64(p->b.sec);
	f.rec.atime_ns = f.rec.mtime_ns = f.rec.ctime_ns = f.rec.btime_ns =
	    ADVFS_W32(p->b.nsec);
	f.rec.change = ADVFS_W64(1ULL);
	f.rec.size = ADVFS_W64(f.list.end * p->b.size);
	rc = advfs5_build_file(&p->b, &f);
	advfs5_list_free(&f.list);
	p->entry[f.num].cell = ADVFS_W64(f.cell);
	p->entry[f.num].reuse = ADVFS_W32(f.reuse);
	p->fset.flags |= ADVFS_W32(ADVFS5_FSET_USRQUOTA << kind);
	return rc;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

/*
 * The contents stay in their blocks.  If the file ends in the first half of a
 * page, the other half is free from now on: old bytes in it could appear when
 * the file grows.  What is behind the end was allocated for later.
 */
static int
add_run(struct plan *p, advfs5_list_t *l, const advfs_run_t *r, uint64_t size)
{
	const uint64_t end = size / ADVFS_UPGRADE_BLK +
	    (size % ADVFS_UPGRADE_BLK != 0);
	uint64_t off = (uint64_t)r->page * BLKS_PG;
	uint64_t blk = (uint64_t)r->blk * BLKS_PG;
	uint64_t len = (uint64_t)r->cnt * BLKS_PG, n;

	if (off < end) {
		n = end - off < len ? end - off : len;
		advfs5_build_keep(&p->b, blk, n);
		if (!advfs5_list_add(l, off, n, blk, false))
			return ADVFS_E_NOMEM;
		off += n;
		blk += n;
		len -= n;
	}
	if (len > 0 && off == end && end % BLKS_PG != 0) {
		off++;
		blk++;
		len--;
	}
	if (len > 0) {
		advfs5_build_keep(&p->b, blk, len);
		if (!advfs5_list_add(l, off, len, blk, true))
			return ADVFS_E_NOMEM;
	}
	return p->b.rc;
}

static uint32_t
new_flags(uint32_t old)
{
	uint32_t flags = 0;

	/* The stronger one wins: there is only that of root in version 5 */
	if ((old & (ADVFS_UF_IMMUTABLE | ADVFS_SF_IMMUTABLE)) != 0)
		flags |= ADVFS5_FL_IMMUTABLE;
	if ((old & (ADVFS_UF_APPEND | ADVFS_SF_APPEND)) != 0)
		flags |= ADVFS5_FL_APPEND;
	if ((old & ADVFS_UF_NODUMP) != 0)
		flags |= ADVFS5_FL_NODUMP;
	return flags;
}

static void
new_attr(const struct plan *p, const struct num *num, const advfs_attr_t *a,
    advfs5_file_t *r)
{
	const struct num *up = &p->num[num->parent];

	r->size = ADVFS_W64((uint64_t)a->size);
	r->atime = ADVFS_W64((uint64_t)a->atime);
	r->mtime = ADVFS_W64((uint64_t)a->mtime);
	r->ctime = ADVFS_W64((uint64_t)a->ctime);
	r->atime_ns = ADVFS_W32((uint32_t)a->atime_ns);
	r->mtime_ns = ADVFS_W32((uint32_t)a->mtime_ns);
	r->ctime_ns = ADVFS_W32((uint32_t)a->ctime_ns);
	r->change = ADVFS_W64(1ULL);
	r->parent = ADVFS_W64((uint64_t)up->to);
	r->parent_reuse = ADVFS_W32(up->reuse);
	r->nlink = ADVFS_W32(a->nlink);
	r->uid = ADVFS_W32(a->uid);
	r->gid = ADVFS_W32(a->gid);
	r->mode = ADVFS_W16((uint16_t)a->mode);
	r->flags = ADVFS_W32(new_flags(a->flags));
	if (num->type == ADVFS5_FT_CHR || num->type == ADVFS5_FT_BLK) {
		/* As new_encode_dev() of Linux makes it */
		r->major = ADVFS_W32(a->rdev >> 8 & 0xfffU);
		r->minor = ADVFS_W32((a->rdev & 0xffU) |
		    (a->rdev >> 12 & 0xfff00U));
	}
}

/* Where an attribute goes.  The check has seen that there is a place. */
static bool
new_space(const advfs_prop_t *e, struct advfs5_build_attr *a)
{
	static const struct {
		const char	*name;
		uint8_t		 space;
	} space[] = {
		{ "user.", ADVFS5_ATTR_USER },
		{ "trusted.", ADVFS5_ATTR_TRUSTED },
		{ "security.", ADVFS5_ATTR_SECURITY },
		{ "system.posix_acl_access", ADVFS5_ATTR_ACL },
		{ "system.posix_acl_default", ADVFS5_ATTR_ACL_DEFAULT },
	};
	size_t i, n;

	for (i = 0; i < sizeof(space) / sizeof(space[0]); i++) {
		n = strlen(space[i].name);
		if (strncmp(e->name, space[i].name, n) != 0 ||
		    (e->namelen > n) != (space[i].space < ADVFS5_ATTR_ACL))
			continue;
		a->space = space[i].space;
		a->name = e->name + n;
		a->name_len = (uint8_t)(e->namelen - n);
		a->value = e->value;
		a->len = e->valuelen;
		return true;
	}
	return false;
}

static int
load_attrs(struct plan *p, const advfs_file_t *f, advfs_props_t *props,
    struct advfs5_build_attr **attr)
{
	uint32_t i;
	int rc;

	*attr = NULL;
	rc = advfs_props_load(p->dom, f, props);
	if (rc != ADVFS_E_OK)
		return rc;
	if (props->why != NULL || props->old)
		return props->io ? ADVFS_E_IO : ADVFS_E_CORRUPT;
	*attr = calloc((size_t)props->nprop + 1U, sizeof(**attr));
	if (*attr == NULL)
		return ADVFS_E_NOMEM;
	for (i = 0; i < props->nprop; i++)
		if (props->prop[i].bad != NULL ||
		    !new_space(&props->prop[i], &(*attr)[i]))
			return ADVFS_E_CORRUPT;
	return ADVFS_E_OK;
}

static int
add_name(const advfs_dirent_t *de, void *arg)
{
	struct plan *p = arg;
	const struct num *num;

	if (is_dots(de))
		return 0;
	/* see_name() has seen it, but the folder was read again since then */
	num = de->tag.num < p->nnum ? &p->num[de->tag.num] : NULL;
	if (num == NULL || num->type == 0) {
		p->bad = true;
		return 1;
	}
	advfs5_build_name(&p->b, &p->folder, de->name, de->namelen, num->to,
	    num->reuse, num->type);
	return p->b.rc != ADVFS_E_OK;
}

static int
make_folder(struct plan *p, uint64_t n, const advfs_file_t *f,
    advfs5_new_file_t *new)
{
	const struct num *up = &p->num[p->num[n].parent];
	int rc;

	advfs5_build_folder(&p->b, &p->folder, new, up->to, up->reuse);
	rc = walk(p, n, f, add_name);
	advfs5_build_folder_end(&p->b, &p->folder);
	return rc != ADVFS_E_OK ? rc : p->b.rc;
}

static int
make_contents(struct plan *p, uint64_t n, const advfs_file_t *f,
    advfs5_new_file_t *new, uint8_t page[ADVFS_PGSZ])
{
	uint32_t i;
	int rc = ADVFS_E_OK;

	switch (p->num[n].type) {
	case ADVFS5_FT_DIR:
		return make_folder(p, n, f, new);
	case ADVFS5_FT_LNK:
		if (f->attr.size <= 0 ||
		    f->attr.size > (int64_t)ADVFS5_DATA_MAX)
			return ADVFS_E_CORRUPT;
		new->target = page;
		return advfs_file_page(p->dom, f, 0, page);
	case ADVFS5_FT_REG:
		for (i = 0; i < f->map.nrun && rc == ADVFS_E_OK; i++)
			if (f->map.run[i].blk != ADVFS_XTNT_TERM)
				rc = add_run(p, &new->list, &f->map.run[i],
				    (uint64_t)f->attr.size);
		return rc;
	default:
		return f->map.nblks > 0 ? ADVFS_E_CORRUPT : ADVFS_E_OK;
	}
}

static int
make_file(struct plan *p, uint64_t n)
{
	const struct num *num = &p->num[n];
	struct advfs5_build_attr *attr = NULL;
	uint8_t page[ADVFS_PGSZ];
	advfs5_new_file_t new;
	advfs_props_t props;
	advfs_file_t f;
	uint64_t blks;
	uint32_t kind;
	int rc;

	rc = open_file(p, (uint32_t)n, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	memset(&new, 0, sizeof(new));
	memset(&props, 0, sizeof(props));
	new.fileset = FSET;
	new.num = num->to;
	new.reuse = num->reuse;
	new_attr(p, num, &f.attr, &new.rec);
	rc = make_contents(p, n, &f, &new, page);
	if (rc == ADVFS_E_OK)
		rc = load_attrs(p, &f, &props, &attr);
	new.attr = attr;
	new.nattr = props.nprop;
	if (rc == ADVFS_E_OK)
		rc = advfs5_build_file(&p->b, &new);
	blks = ADVFS_R64(new.rec.blks);
	p->files++;
	p->blks += blks;
	for (kind = 0; kind < NKINDS && rc == ADVFS_E_OK; kind++)
		if (p->quota[kind].on && !add_use(&p->quota[kind],
		    kind == 0 ? f.attr.uid : f.attr.gid, 1, blks))
			rc = ADVFS_E_NOMEM;
	p->entry[num->to].cell = ADVFS_W64(new.cell);
	p->entry[num->to].reuse = ADVFS_W32(num->reuse);
	free(attr);
	advfs_props_free(&props);
	advfs5_list_free(&new.list);
	advfs_file_close(&f);
	return rc;
}

/* ------------------------------------------------------------------ */
/* All of it                                                          */
/* ------------------------------------------------------------------ */

static int
make_fileset(struct plan *p)
{
	const advfs_fileset_entry_t *fe;
	advfs_file_t f;
	int rc;

	rc = advfs_file_open(p->dom, ADVFS_TAG_FILESET, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	fe = advfs_rec_find(&f.mc, ADVFS_BSR_BFS_ATTR, sizeof(*fe), NULL);
	if (fe == NULL || advfs_fileset_entry_validate(fe) != ADVFS_E_OK)
		rc = ADVFS_E_CORRUPT;
	else
		memcpy(p->fset.name, fe->setName, strnlen(
		    (const char *)fe->setName, sizeof(fe->setName)));
	advfs_file_close(&f);
	p->fset.files = ADVFS_W64(p->files);
	p->fset.blks = ADVFS_W64(p->blks);
	p->fset.btime = ADVFS_W64(p->b.sec);
	return rc;
}

/* Only what is in the plan goes out, and nothing else in its place */
static int
put_planned(void *ctx, uint64_t blk, const void *buf)
{
	struct plan *p = ctx;
	const advfs_upgrade_sum_t *s = &p->want->sum[p->nput];

	if (p->nput >= p->want->nsum || s->blk != blk ||
	    blk >= p->want->nblk ||
	    (p->want->blk[blk / 8U] >> blk % 8U & 1U) == 0 ||
	    s->crc != advfs5_crc32c(buf, ADVFS_UPGRADE_BLK))
		return ADVFS_E_CORRUPT;
	p->nput++;
	return p->put(p->ctx, blk, buf);
}

static int
put_sum(void *ctx, uint64_t blk, const void *buf)
{
	struct plan *p = ctx;
	advfs_upgrade_plan_t *plan = p->sum;
	advfs_upgrade_sum_t *more;

	if (plan->nsum == p->sum_alloc) {
		more = realloc(plan->sum, (2U * p->sum_alloc + 64U) *
		    sizeof(*more));
		if (more == NULL)
			return ADVFS_E_NOMEM;
		plan->sum = more;
		p->sum_alloc = 2U * p->sum_alloc + 64U;
	}
	plan->sum[plan->nsum].blk = blk;
	plan->sum[plan->nsum++].crc = advfs5_crc32c(buf, ADVFS_UPGRADE_BLK);
	return ADVFS_E_OK;
}

/* The block at 262,144 that version 4 has there is cleared after the switch.  So
 * version 5 must have it free. */
static bool
old_blk_free(const advfs5_build_t *b)
{
	const uint64_t blk = (uint64_t)MSFS_RESERVED_BLKS * BLKS_PG;

	return blk + 1U < b->nblk && ((b->used[blk / 8U] | b->made[blk / 8U]) >>
	    blk % 8U & 3U) == 0;
}

/* The few pages of an empty log that something is written to, one of them twice */
struct log_pages {
	uint64_t	 blk[8];
	uint8_t		 data[8][ADVFS5_LOG_PGSZ];
	uint32_t	 n;
};

static int
log_write(void *ctx, uint64_t pos, const void *buf, size_t len)
{
	struct log_pages *l = ctx;
	uint64_t blk = pos / ADVFS_UPGRADE_BLK;
	size_t off;
	uint32_t i;

	if (pos % ADVFS5_LOG_PGSZ != 0 || len % ADVFS5_LOG_PGSZ != 0)
		return ADVFS_E_CORRUPT;
	for (off = 0; off < len; off += ADVFS5_LOG_PGSZ, blk++) {
		for (i = 0; i < l->n && l->blk[i] != blk; i++)
			;
		if (i == sizeof(l->blk) / sizeof(l->blk[0]))
			return ADVFS_E_CORRUPT;
		l->n += i == l->n;
		l->blk[i] = blk;
		memcpy(l->data[i], (const uint8_t *)buf + off,
		    ADVFS5_LOG_PGSZ);
	}
	return ADVFS_E_OK;
}

static int
log_flush(void *ctx)
{
	(void)ctx;
	return ADVFS_E_OK;
}

int
advfs_upgrade_log(const advfs5_hdr_t *h, int (*put)(void *ctx, uint64_t blk,
    const void *data), void *ctx)
{
	struct log_pages *l = calloc(1, sizeof(*l));
	const struct advfs5_sink sink = {
		.write = log_write, .flush = log_flush, .ctx = l,
	};
	const advfs5_dev_t v = {
		.path = "", .fd = -1, .rw = true, .h = h, .vd = 1,
		.blk_size = ADVFS_UPGRADE_BLK, .blk_bits = 12,
		.nblk = ADVFS_R64(h->blk_cnt), .sink = &sink,
	};
	uint32_t i;
	int rc;

	if (l == NULL)
		return ADVFS_E_NOMEM;
	rc = advfs5_jrnl_format(&v);
	for (i = 0; i < l->n && rc == ADVFS_E_OK; i++)
		rc = put(ctx, l->blk[i], l->data[i]);
	free(l);
	return rc;
}

static int
put_log(void *ctx, uint64_t blk, const void *data)
{
	struct plan *p = ctx;
	const uint64_t first = ADVFS_R64(p->b.h.log_blk);
	const uint64_t last = first + ADVFS_R64(p->b.h.log_blk_cnt) - 1U;

	if (p->want != NULL)
		return put_planned(p, blk, data);
	/* The units of the log are blocks here, so these are the anchors */
	if (blk == first || blk == last)
		memcpy(p->sum->anchor[blk == last], data,
		    sizeof(p->sum->anchor[0]));
	return put_sum(p, blk, data);
}

static int
run(struct plan *p, const struct advfs5_build_opt *opt, uint64_t *nfree)
{
	uint64_t n;
	uint32_t kind;
	int rc;

	rc = advfs5_build_open(&p->b, ADVFS_UPGRADE_BLK,
	    (uint64_t)p->dom->vol[0].pgs * BLKS_PG);
	if (rc == ADVFS_E_OK)
		rc = see_all(p);
	if (rc == ADVFS_E_OK && nfree != NULL)
		*nfree = advfs5_build_nfree(&p->b);
	for (kind = 0; kind < NKINDS && rc == ADVFS_E_OK; kind++)
		rc = load_limits(p, kind);
	if (rc == ADVFS_E_OK)
		rc = advfs5_build_start(&p->b, opt, p->want != NULL ?
		    put_planned : p->sum != NULL ? put_sum : NULL, p);
	for (n = ADVFS5_FILE_ROOT; n < p->nnum && rc == ADVFS_E_OK; n++)
		if (p->num[n].type != 0)
			rc = make_file(p, n);
	for (kind = 0; kind < NKINDS && rc == ADVFS_E_OK; kind++)
		rc = make_quota(p, kind);
	if (rc == ADVFS_E_OK)
		rc = make_fileset(p);
	if (rc == ADVFS_E_OK)
		rc = advfs5_build_finish(&p->b, p->entry, p->nentry,
		    &p->fset);
	if (rc == ADVFS_E_OK && (p->want != NULL || p->sum != NULL))
		rc = advfs_upgrade_log(&p->b.h, put_log, p);
	if (rc == ADVFS_E_OK && advfs_dom_nio(p->dom) > 0)
		rc = ADVFS_E_IO;
	return rc == ADVFS_E_OK && !old_blk_free(&p->b) ? ADVFS_E_CORRUPT : rc;
}

static void
done(struct plan *p)
{
	uint32_t kind;

	for (kind = 0; kind < NKINDS; kind++) {
		advfs_vq_free(&p->quota[kind].q);
		free(p->quota[kind].u);
	}
	free(p->num);
	free(p->entry);
	advfs5_build_close(&p->b);
}

/* The largest log that would fit.  A smaller one is never taken without being
 * asked for. */
static void
say_log(const advfs_upgrade_plan_t *plan, FILE *out)
{
	const uint64_t len = (plan->longest - 1U) * ADVFS_UPGRADE_BLK /
	    ADVFS5_HDR_UNIT * ADVFS5_HDR_UNIT;

	fprintf(out, "The log needs %" PRIu64 " KiB in one piece, and the "
	    "largest free area has %" PRIu64 " KiB\n", plan->log_cnt *
	    KIB_BLK, (plan->longest - 1U) * KIB_BLK);
	if (len >= advfs5_jrnl_min(ADVFS_UPGRADE_BLK))
		fprintf(out, "A log of \"-l %" PRIu64 "k\" would fit there.  "
		    "A smaller log makes many small changes slower\n",
		    len / 1024U);
}

static void
say_space(const advfs_upgrade_plan_t *plan, FILE *out)
{
	fprintf(out, "The upgrade needs %" PRIu64 " KiB of free space, and %"
	    PRIu64 " KiB are free\n", plan->need * KIB_BLK, plan->nfree *
	    KIB_BLK);
	if (plan->need > plan->nfree)
		fprintf(out, "There is not enough free space: %" PRIu64
		    " KiB more are needed\n", (plan->need - plan->nfree) *
		    KIB_BLK);
	else if (plan->longest != 0)
		say_log(plan, out);
	else if (!plan->enough)
		fprintf(out, "There is not enough free space\n");
	if (!plan->enough)
		fprintf(out, "Way out: remove files, or move them to another "
		    "volume, until there is enough.  Or\nmake a new volume, and "
		    "copy the files to it with advfs-migrate.\n");
}

static bool
read_random(void *buf, size_t len)
{
	const int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	const bool ok = fd >= 0 && read(fd, buf, len) == (ssize_t)len;

	if (fd >= 0)
		close(fd);
	return ok;
}

/* All that is not the same in each run */
static int
choose(advfs_dom_t *dom, uint64_t log_size, struct advfs5_build_opt *o)
{
	const advfs_volume_t *v = &dom->vol[0];
	const uint64_t bytes = (uint64_t)v->pgs * ADVFS_PGSZ;
	uint8_t buf[ADVFS_PGSZ];
	advfs_domain_root_t dr;
	struct timeval tv;
	int rc;

	rc = advfs_dom_read(dom, 1, MSFS_FAKE_SB_BLK, buf);
	if (rc != ADVFS_E_OK)
		return rc;
	memcpy(&dr, buf, sizeof(dr));
	if (advfs_domain_root_validate(&dr) != ADVFS_E_OK)
		return ADVFS_E_CORRUPT;
	memcpy(o->uuid, &dr.domain_uuid, sizeof(o->uuid));
	if (!read_random(o->meta_uuid, sizeof(o->meta_uuid)) ||
	    !read_random(o->hash_seed, sizeof(o->hash_seed)))
		return ADVFS_E_IO;
	/* As for a random UUID */
	o->meta_uuid[6] = (uint8_t)((o->meta_uuid[6] & 0x0fU) | 0x40U);
	o->meta_uuid[8] = (uint8_t)((o->meta_uuid[8] & 0x3fU) | 0x80U);
	o->dev_size = advfs_io_posix_size(v->fd);
	o->log_size = log_size != 0 ? log_size : advfs5_jrnl_size(bytes,
	    ADVFS_UPGRADE_BLK);
	/* No drive with larger sectors gets here */
	o->align = 4096;
	gettimeofday(&tv, NULL);
	o->sec = (uint64_t)tv.tv_sec;
	o->nsec = (uint32_t)tv.tv_usec * 1000U;
	return ADVFS_E_OK;
}

/* Whether run() has made what is in the plan */
static bool
same_plan(const struct plan *p, const advfs_upgrade_plan_t *plan)
{
	return p->b.nblk == plan->nblk &&
	    memcmp(&p->b.h, &plan->h, sizeof(plan->h)) == 0 &&
	    memcmp(p->b.made, plan->blk, (size_t)(plan->nblk / 8U + 1U)) == 0;
}

/* Take the blocks from at on out of a list where all of them must be */
static bool
strike(uint8_t *bits, uint64_t at, uint64_t cnt)
{
	bool ok = true;

	for (; cnt > 0; at++, cnt--) {
		ok = ok && (bits[at / 8U] >> at % 8U & 1U) != 0;
		bits[at / 8U] &= (uint8_t)~(1U << at % 8U);
	}
	return ok;
}

/*
 * Make all blocks once more, to keep their checksums.  A block of the plan has to
 * be one of them, or of the unit with the copy of the header, or be a part of the
 * log that nothing is written to.  None can be there twice.
 */
static int
sum_up(advfs_dom_t *dom, advfs_upgrade_plan_t *plan)
{
	const size_t size = (size_t)(plan->nblk / 8U + 1U);
	const uint64_t far = ADVFS_R64(plan->h.far_pos) / ADVFS_UPGRADE_BLK;
	struct plan p = { .dom = dom, .sum = plan };
	uint8_t *left = malloc(size);
	uint64_t i;
	bool ok;
	int rc;

	if (left == NULL)
		return ADVFS_E_NOMEM;
	memcpy(left, plan->blk, size);
	rc = run(&p, &plan->opt, NULL);
	ok = rc == ADVFS_E_OK && same_plan(&p, plan) && (far == 0 ||
	    strike(left, far, ADVFS5_HDR_UNIT / ADVFS_UPGRADE_BLK));
	for (i = 0; i < plan->nsum && ok; i++)
		ok = plan->sum[i].blk < plan->nblk &&
		    strike(left, plan->sum[i].blk, 1);
	(void)strike(left, ADVFS_R64(plan->h.log_blk), plan->log_cnt);
	for (i = 0; i < size && ok; i++)
		ok = left[i] == 0;
	free(left);
	done(&p);
	return rc == ADVFS_E_OK && !ok ? ADVFS_E_CORRUPT : rc;
}

int
advfs_upgrade_plan(advfs_dom_t *dom, uint64_t log_size, bool index,
    advfs_upgrade_plan_t *plan, FILE *out)
{
	struct plan p = { .dom = dom, .out = out };
	int rc;

	memset(plan, 0, sizeof(*plan));
	if (dom->tru64 || dom->nvol != 1U)
		return ADVFS_E_CORRUPT;
	/* Not all numbers are known then */
	if (dom->td_err != ADVFS_E_OK)
		return dom->td_err;
	/* Files can be in the part that the device does not have */
	if (dom->vol[0].vd_blk_cnt > dom->vol[0].dev_pgs) {
		fprintf(out, "The device is smaller than its volume\n");
		return ADVFS_E_CORRUPT;
	}
	rc = choose(dom, log_size, &plan->opt);
	plan->opt.index = index;
	if (rc == ADVFS_E_OK)
		rc = run(&p, &plan->opt, &plan->nfree);
	if (rc == ADVFS_E_OK) {
		plan->h = p.b.h;
		plan->nblk = p.b.nblk;
		plan->need = p.b.nmade;
		plan->log_cnt = ADVFS_R64(p.b.h.log_blk_cnt);
		if (ADVFS_R64(p.b.h.log_blk) >= p.b.nblk)
			plan->longest = p.b.longest + 1U;
		plan->enough = p.b.over == 0 && plan->longest == 0;
		plan->blk = p.b.made;
		p.b.made = NULL;
		plan->old = p.b.taken;
		p.b.taken = NULL;
		say_space(plan, out);
		if (plan->enough && advfs5_hdr_check(&plan->h,
		    ADVFS5_HDR_POS) != ADVFS5_HDR_OK)
			rc = ADVFS_E_CORRUPT;
	}
	done(&p);
	return rc == ADVFS_E_OK && plan->enough ? sum_up(dom, plan) : rc;
}

int
advfs_upgrade_build(advfs_dom_t *dom, const advfs_upgrade_plan_t *plan,
    advfs5_put_t put, void *ctx)
{
	struct plan p = { .dom = dom, .want = plan, .put = put, .ctx = ctx };
	int rc;

	if (!plan->enough)
		return ADVFS_E_SIZE_OVERFLOW;
	rc = run(&p, &plan->opt, NULL);
	/* All that the header leads to is where the plan has it */
	if (rc == ADVFS_E_OK && (!same_plan(&p, plan) || p.nput != plan->nsum))
		rc = ADVFS_E_CORRUPT;
	done(&p);
	return rc;
}

void
advfs_upgrade_plan_free(advfs_upgrade_plan_t *plan)
{
	free(plan->blk);
	free(plan->old);
	free(plan->sum);
	memset(plan, 0, sizeof(*plan));
}
