/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade.c -- change a volume of version 4 into one of version 5.
 * See advfs_upgrade.h.
 */

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods5_file.h"
#include "advfs/ods_dir.h"
#include "advfs/ods_endian.h"
#include "advfs5_vol.h"
#include "advfs_check.h"
#include "advfs_jrnl.h"
#include "advfs_props.h"
#include "advfs_upgrade.h"
#include "advfs_vfsquota.h"

/* The numbers below this one are for the filesystem itself in version 5.  Only
 * the root directory has the same one. */
#define FIRST_FILE	16U

#define FLAGS_OWNER	(ADVFS_UF_IMMUTABLE | ADVFS_UF_APPEND)
#define FLAGS_KNOWN	(ADVFS_UF_NODUMP | FLAGS_OWNER |		\
			ADVFS_SF_IMMUTABLE | ADVFS_SF_APPEND)

/* The largest sector that a power cut can destroy */
#define MAX_SECTOR	4096U

struct up {
	advfs_dom_t	*dom;
	FILE		*out;
	bool		 verbose;
	uint32_t	 nbad;		/* reasons against it */
	uint32_t	 nbad_files;	/* those that are about a file */
	bool		 copy_all;	/* only a new volume helps */
	uint32_t	 nfiles;
	uint32_t	 nrenum;	/* files with a number below 16 */
	uint32_t	 ntime;		/* with a wrong part of a second */
};

/* ------------------------------------------------------------------ */
/* Records                                                            */
/* ------------------------------------------------------------------ */

/*
 * The readers skip what they do not know, so nobody would miss it later.  That
 * is why each record of each cell in use has to be one of these, in its place.
 */
enum place {
	P_FILE,			/* first cell of a file */
	P_FILE_ATTRS,		/* one with more attributes of it */
	P_FILESET,
	P_EXTENTS,		/* one with more extents */
	P_RSV,			/* first cell of a file with metadata */
	P_VOLUME,
	P_EMPTY
};

static const struct known {
	enum place	place;
	uint32_t	type;
	size_t		len;	/* 0: the reader checks it, and there can be
				 * any number.  Else there is one. */
} known[] = {
	{ P_FILE,	ADVFS_BSR_XTNTS, sizeof(advfs_extent_rec_t) },
	{ P_FILE,	ADVFS_BMTR_FS_STAT, sizeof(advfs_fs_stat_t) },
	{ P_FILE,	ADVFS_BSR_PROPLIST_HEAD, 0 },
	{ P_FILE,	ADVFS_BSR_PROPLIST_DATA, 0 },
	{ P_FILE_ATTRS,	ADVFS_BSR_PROPLIST_HEAD, 0 },
	{ P_FILE_ATTRS,	ADVFS_BSR_PROPLIST_DATA, 0 },
	{ P_FILESET,	ADVFS_BSR_BFS_ATTR, sizeof(advfs_fileset_entry_t) },
	{ P_EXTENTS,	ADVFS_BSR_XTRA_XTNTS, sizeof(advfs_xtra_xt_t) },
	{ P_RSV,	ADVFS_BSR_XTNTS, sizeof(advfs_extent_rec_t) },
	{ P_VOLUME,	ADVFS_BSR_VD_ATTR, sizeof(advfs_vol_attr_t) },
	{ P_VOLUME,	ADVFS_BSR_DMN_ATTR, sizeof(advfs_domain_attr_t) },
	{ P_VOLUME,	ADVFS_BSR_DMN_MATTR, sizeof(advfs_domain_mattr_t) },
};
#define NKNOWN		(sizeof(known) / sizeof(known[0]))

/* What is unexpected in an extent map, besides the extents */
static const char *
bad_extents(const uint8_t *body)
{
	advfs_extent_rec_t x;

	memcpy(&x, body, sizeof(x));
	if (ADVFS_R32(x.type) != ADVFS_BSXMT_APPEND || x.segmentSize != 0)
		return "an extent map of a kind that is not known here";
	if (ADVFS_R32(x.blksPerPage) != ADVFS_PGSZ_IN_BLKS)
		return "pages of another size";
	return NULL;
}

/* why has room for the longest text here */
static bool
recs_ok(const advfs_mcell_t *mc, enum place place, char why[80])
{
	advfs_mcell_rec_t hdr;
	uint32_t off, len, seen = 0;
	const char *text;
	size_t i;

	for (off = 0; off + sizeof(hdr) <= ADVFS_BSC_R_SZ;
	    off += ((uint32_t)hdr.bCnt + 3U) & ~3U) {
		memcpy(&hdr, mc->bsMR0 + off, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL)
			break;
		if (hdr.bCnt < sizeof(hdr) || hdr.bCnt > ADVFS_BSC_R_SZ - off) {
			snprintf(why, 80, "a record with a wrong length");
			return false;
		}
		len = hdr.bCnt - (uint32_t)sizeof(hdr);
		for (i = 0; i < NKNOWN; i++)
			if (known[i].place == place &&
			    known[i].type == hdr.type)
				break;
		if (i == NKNOWN || hdr.version != 0 ||
		    (known[i].len != 0 && (known[i].len != len ||
		    (seen & 1U << i) != 0))) {
			snprintf(why, 80, "a record that is not known in this "
			    "place: type %u, version %u, %" PRIu32 " bytes",
			    (unsigned)hdr.type, (unsigned)hdr.version, len);
			return false;
		}
		seen |= 1U << i;
		text = hdr.type == ADVFS_BSR_XTNTS ?
		    bad_extents(mc->bsMR0 + off + sizeof(hdr)) : NULL;
		if (text != NULL) {
			snprintf(why, 80, "%s", text);
			return false;
		}
	}
	return true;
}

/* The metadata of the volume */
static int
check_rbmt(struct up *u)
{
	const uint32_t n = u->dom->vol[0].rsv[ADVFS_RSV_RBMT].npages;
	advfs_bmt_page_t pg;
	uint32_t page, k;
	enum place place;
	char why[80];
	int rc;

	for (page = 0; page < n; page++) {
		rc = advfs_rsv_read(u->dom, 1, ADVFS_RSV_RBMT, page, &pg);
		if (rc != ADVFS_E_OK)
			return rc;
		for (k = 0; k < ADVFS_BSPG_CELLS; k++) {
			if (pg.bsMCA[k].tag.num == 0)
				continue;
			place = k == ADVFS_RBMT_LAST_CELL ? P_EMPTY :
			    page > 0 || k > ADVFS_RBMT_ATTR_CELL ? P_EXTENTS :
			    k == ADVFS_RBMT_ATTR_CELL ? P_VOLUME : P_RSV;
			if (recs_ok(&pg.bsMCA[k], place, why))
				continue;
			u->nbad++;
			u->copy_all = true;
			fprintf(u->out, "metadata of the volume, cell %" PRIu32
			    ".%" PRIu32 ": %s\n", page, k, why);
		}
	}
	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

static void
bad_file(struct up *u, uint32_t num, const char *what)
{
	u->nbad++;
	u->nbad_files++;
	/* The root directory cannot be replaced */
	if (num == ADVFS_TAG_ROOT)
		u->copy_all = true;
	fprintf(u->out, "file %" PRIu32 ": %s\n", num, what);
}

/* The cells of its extent map behind the first one */
static int
check_map_cells(struct up *u, const advfs_file_t *f)
{
	const advfs_cell_ref_t *c;
	advfs_bmt_page_t pg;
	char why[80];
	uint32_t i;
	int rc;

	for (i = 1; i < f->map.ncell; i++) {
		c = &f->map.cell[i];
		rc = advfs_rsv_read(u->dom, c->vd, ADVFS_RSV_BMT, c->page, &pg);
		if (rc != ADVFS_E_OK)
			return rc;
		if (!recs_ok(&pg.bsMCA[c->cell], P_EXTENTS, why))
			bad_file(u, f->tag.num, why);
	}
	return ADVFS_E_OK;
}

static uint32_t
get32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return ADVFS_R32(v);
}

static uint32_t
get16(const uint8_t *p)
{
	uint16_t v;

	memcpy(&v, p, sizeof(v));
	return ADVFS_R16(v);
}

/* Whether the kernel takes the value of an attribute for an access list: the
 * version, and then a tag, permissions and an id for each entry */
static bool
acl_ok(const uint8_t *p, uint32_t len)
{
	enum { USER_OBJ = 1, USER = 2, GROUP_OBJ = 4, GROUP = 8, MASK = 16,
	    OTHER = 32 };
	uint32_t tag, last = 0, all = 0;

	if (len < 4U || (len - 4U) % 8U != 0 || get32(p) != 2U)
		return false;
	if (len == 4U)
		return true;
	for (p += 4, len -= 4U; len > 0; p += 8, len -= 8U) {
		tag = get16(p);
		if (get16(p + 2) > 7U)
			return false;
		switch (tag) {
		case USER_OBJ:
		case GROUP_OBJ:
		case MASK:
		case OTHER:
			if (tag <= last)
				return false;
			break;
		case USER:
		case GROUP:
			if (tag < last || get32(p + 4) == 0xffffffffU)
				return false;
			break;
		default:
			return false;
		}
		last = tag;
		all |= tag;
	}
	return (all & (USER_OBJ | GROUP_OBJ | OTHER)) ==
	    (USER_OBJ | GROUP_OBJ | OTHER) &&
	    ((all & (USER | GROUP)) == 0 || (all & MASK) != 0);
}

/* Why version 5 has no place for an attribute, or NULL */
static const char *
bad_prop(const advfs_prop_t *e, bool dir)
{
	static const char *const space[] = { "user.", "trusted.",
	    "security." };
	size_t i, n;

	if (e->bad != NULL)
		return e->bad;
	if (e->valuelen > ADVFS5_ATTR_MAX_VALUE)
		return "is too large";
	if (strcmp(e->name, "system.posix_acl_default") == 0 && !dir)
		return "is only for directories";
	if (strcmp(e->name, "system.posix_acl_access") == 0 ||
	    strcmp(e->name, "system.posix_acl_default") == 0)
		return acl_ok(e->value, e->valuelen) ? NULL :
		    "is not a right access list";
	for (i = 0; i < sizeof(space) / sizeof(space[0]); i++) {
		n = strlen(space[i]);
		if (strncmp(e->name, space[i], n) == 0 &&
		    e->namelen > n && e->namelen == strlen(e->name))
			return NULL;
	}
	return "has a name that version 5 has no place for";
}

static int
check_props(struct up *u, const advfs_file_t *f)
{
	char name[4U * ADVFS_PL_NAME_MAX + 1U];
	char text[sizeof(name) + 80U];
	const uint32_t num = f->tag.num;
	const char *why;
	advfs_props_t p;
	uint32_t i, k;
	int rc;

	rc = advfs_props_load(u->dom, f, &p);
	if (rc != ADVFS_E_OK)
		return rc;
	if (p.why != NULL || p.old)
		bad_file(u, num, p.old ? "its attributes are of an old kind" :
		    "its attributes cannot be read");
	for (i = 0; i < p.ncell; i++)
		if (!recs_ok(&p.mc[i], i == 0 ? P_FILE : P_FILE_ATTRS, text))
			bad_file(u, num, text);
	for (i = 0; i < p.nprop; i++) {
		why = bad_prop(&p.prop[i], (f->attr.mode & S_IFMT) ==
		    S_IFDIR);
		for (k = 0; k < i && why == NULL; k++)
			if (p.prop[k].bad == NULL && strcmp(p.prop[k].name,
			    p.prop[i].name) == 0)
				why = "is there twice";
		if (why == NULL)
			continue;
		snprintf(text, sizeof(text), "the attribute \"%s\" %s",
		    advfs_name_str(p.prop[i].name, p.prop[i].namelen, name,
		    sizeof(name)), why);
		bad_file(u, num, text);
	}
	advfs_props_free(&p);
	return ADVFS_E_OK;
}

/* The target of a symbolic link goes into cells */
static int
check_link(struct up *u, const advfs_file_t *f)
{
	uint8_t page[ADVFS_PGSZ];
	int rc;

	/* The kernel has a page of 4096 bytes for it, with a NUL */
	if (f->attr.size <= 0 || f->attr.size >= (int64_t)ADVFS5_DATA_MAX) {
		bad_file(u, f->tag.num, "the target of this symbolic link is "
		    "empty or too long");
		return ADVFS_E_OK;
	}
	rc = advfs_file_page(u->dom, f, 0, page);
	if (rc == ADVFS_E_OK && memchr(page, 0, (size_t)f->attr.size) != NULL)
		bad_file(u, f->tag.num, "the target of this symbolic link has "
		    "a zero in it");
	return rc;
}

static bool
bad_time(int32_t usec)
{
	return ADVFS_R32((uint32_t)usec) >= 1000000U;
}

static int
check_file(struct up *u, uint32_t num)
{
	const advfs_fs_stat_t *st;
	advfs_file_t f;
	int rc;

	rc = advfs_file_open(u->dom, num, &f);
	if (rc == ADVFS_E_NOENT)
		return ADVFS_E_OK;
	if (rc != ADVFS_E_OK)
		return rc;
	u->nfiles++;
	if (num != ADVFS_TAG_ROOT && num < FIRST_FILE)
		u->nrenum++;
	st = advfs_rec_find(&f.mc, ADVFS_BMTR_FS_STAT, sizeof(*st), NULL);
	if (st == NULL || !f.has_attr || f.map.err != ADVFS_MAP_OK) {
		/* The check does not let this through */
		bad_file(u, num, "it cannot be read");
		advfs_file_close(&f);
		return ADVFS_E_OK;
	}
	if ((f.attr.flags & ~FLAGS_KNOWN) != 0)
		bad_file(u, num, "it has flags that are not known here");
	/* No tool or module of ours has used these */
	if (st->frag_id != 0 || st->frag_offset != 0 || st->_reserved != 0)
		bad_file(u, num, "it has a fragment, or something else that "
		    "is not known here");
	if ((f.attr.flags & FLAGS_OWNER) != 0)
		fprintf(u->out, "file %" PRIu32 ": its owner made it immutable "
		    "or append-only.  In version 5 only root can end that.\n",
		    num);
	if (bad_time(st->advfs_st_uatime) || bad_time(st->advfs_st_umtime) ||
	    bad_time(st->advfs_st_uctime))
		u->ntime++;
	if ((f.attr.mode & S_IFMT) == S_IFLNK)
		rc = check_link(u, &f);
	if (rc == ADVFS_E_OK)
		rc = check_map_cells(u, &f);
	if (rc == ADVFS_E_OK)
		rc = check_props(u, &f);
	advfs_file_close(&f);
	return rc;
}

static int
check_files(struct up *u)
{
	const uint64_t n = (uint64_t)u->dom->td_pages * ADVFS_TD_TAGS_PG;
	uint64_t num;
	int rc = ADVFS_E_OK;

	for (num = ADVFS_TAG_ROOT; rc == ADVFS_E_OK && num < n; num++)
		rc = check_file(u, (uint32_t)num);
	return rc;
}

/* ------------------------------------------------------------------ */
/* Quotas                                                             */
/* ------------------------------------------------------------------ */

static void
list_limits(const struct up *u, const char *file, const advfs_vq_t *q)
{
	const advfs_vq_entry_t *e;

	for (e = q->e; e < q->e + q->n; e++)
		fprintf(u->out, "/%s: id %" PRIu32 ": KiB %" PRIu64 " soft, %"
		    PRIu64 " hard, until %" PRIu64 "; files %" PRIu64
		    " soft, %" PRIu64 " hard, until %" PRIu64 "\n", file,
		    e->id, e->kib_soft, e->kib_hard, e->kib_until,
		    e->files_soft, e->files_hard, e->files_until);
	fprintf(u->out, "/%s: grace for KiB %" PRIu32 " seconds, for files %"
	    PRIu32 "\n", file, q->kib_grace, q->files_grace);
}

static int
check_quota(struct up *u, enum advfs_vq_type type)
{
	static const char *const files[] = { "aquota.user", "aquota.group" };
	static const char *const ids[] = { "users", "groups" };
	const char *why = NULL;
	char path[16];
	uint32_t tag, n;
	advfs_file_t f;
	advfs_vq_t q;
	int rc;

	snprintf(path, sizeof(path), "/%s", files[type]);
	rc = advfs_path_lookup(u->dom, path, &tag);
	if (rc != ADVFS_E_OK)
		return rc == ADVFS_E_NOENT ? ADVFS_E_OK : rc;
	rc = advfs_file_open(u->dom, tag, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	memset(&q, 0, sizeof(q));
	if ((f.attr.mode & S_IFMT) != S_IFREG)
		why = "it is not a regular file";
	else
		rc = advfs_vq_load(u->dom, &f, type, &q);
	advfs_file_close(&f);
	if (rc != ADVFS_E_OK)
		return rc;
	if (why == NULL)
		why = q.why;
	if (why != NULL) {
		u->nbad++;
		fprintf(u->out, "/%s: the limits cannot be read: %s.  Remove "
		    "or rename the file to go on without them.\n",
		    files[type], why);
		advfs_vq_free(&q);
		return ADVFS_E_OK;
	}
	if (u->verbose)
		list_limits(u, files[type], &q);
	/* Version 5 has the times of grace at the place of id 0 */
	n = q.n;
	if (n > 0 && q.e[0].id == 0) {
		n--;
		fprintf(u->out, "/%s: the limits of id 0 are left out, it "
		    "has none in version 5\n", files[type]);
	}
	if (n > 0)
		fprintf(u->out, "/%s: %" PRIu32 " %s have limits, quotas "
		    "will be on for %s\n", files[type], n, ids[type],
		    ids[type]);
	else
		fprintf(u->out, "/%s: no limits, quotas will be off for %s\n",
		    files[type], ids[type]);
	advfs_vq_free(&q);
	return ADVFS_E_OK;
}

/* A file of the oldest format has nothing that tells what it is */
static int
check_old_quota(struct up *u)
{
	static const char *const files[] = { "/quota.user", "/quota.group" };
	uint32_t tag, i;
	int rc;

	for (i = 0; i < 2U; i++) {
		rc = advfs_path_lookup(u->dom, files[i], &tag);
		if (rc == ADVFS_E_NOENT)
			continue;
		if (rc != ADVFS_E_OK)
			return rc;
		u->nbad++;
		fprintf(u->out, "%s: this can have limits in the oldest "
		    "format, which is not known here.  Convert it with "
		    "convertquota(8), or rename it to go on without them.\n",
		    files[i]);
	}
	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* The volume                                                         */
/* ------------------------------------------------------------------ */

static void
bad_vol(struct up *u, const char *what)
{
	u->nbad++;
	fprintf(u->out, "%s\n", what);
}

/* No repair and no change of a file helps against this */
static void
bad_format(struct up *u, const char *what)
{
	bad_vol(u, what);
	u->copy_all = true;
}

/* What the mount and the check would have to do first */
static int
check_state(struct up *u)
{
	advfs_check_opt_t opt;
	advfs_check_res_t r;
	advfs_jrnl_t j;
	bool clean;
	int rc;

	rc = advfs_jrnl_load(u->dom, &j, false);
	clean = rc == ADVFS_E_OK && j.clean && j.njunk == 0;
	advfs_jrnl_free(&j);
	if (rc == ADVFS_E_IO || rc == ADVFS_E_NOMEM)
		return rc;
	if (!clean) {
		bad_vol(u, "The volume was not unmounted, or its journal is "
		    "damaged.  Run fsck_advfs -p first.");
		return ADVFS_E_OK;
	}
	memset(&opt, 0, sizeof(opt));
	opt.out = u->out;
	opt.verbose = u->verbose;
	advfs_check(u->dom, &opt, &r);
	if (r.nomem)
		return ADVFS_E_NOMEM;
	if (r.nio > 0 || advfs_dom_nio(u->dom) > 0)
		return ADVFS_E_IO;
	if (r.fatal || r.missing_vol || r.nerr > 0 || r.nleak > 0)
		bad_vol(u, "The volume has errors or leaks.  Repair it with "
		    "fsck_advfs first.");
	return ADVFS_E_OK;
}

static bool
is_zero(const void *p, size_t len)
{
	const uint8_t *b = p;

	while (len > 0)
		if (b[--len] != 0)
			return false;
	return true;
}

/* What the filesystem as a whole says of itself */
static int
check_domain(struct up *u)
{
	const advfs_domain_mattr_t *ma;
	uint8_t buf[ADVFS_PGSZ];
	advfs_bmt_page_t pg;
	advfs_domain_root_t dr;
	int rc;

	rc = advfs_dom_read(u->dom, 1, MSFS_FAKE_SB_BLK, buf);
	if (rc == ADVFS_E_OK)
		rc = advfs_rsv_read(u->dom, 1, ADVFS_RSV_RBMT, 0, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	memcpy(&dr, buf, sizeof(dr));
	if (ADVFS_R32(dr.ods_version) != 4U || pg.megaVersion != 4U)
		bad_format(u, "This is not version 4 of the format.");
	if (dr.flags != 0 || !is_zero(dr._rsvd, sizeof(dr._rsvd)))
		bad_format(u, "The superblock has something that is not known "
		    "here.");
	ma = advfs_rec_find(&pg.bsMCA[ADVFS_RBMT_ATTR_CELL],
	    ADVFS_BSR_DMN_MATTR, sizeof(*ma), NULL);
	if (ma != NULL && (ma->delPendingBfSet.num != 0 ||
	    ma->recoveryFailed != 0))
		bad_format(u, "A fileset is being deleted, or a recovery has "
		    "failed.");
	return ADVFS_E_OK;
}

static int
check_fileset(struct up *u)
{
	const advfs_fileset_entry_t *fe;
	advfs_file_t f;
	char why[80];
	int rc;

	rc = advfs_file_open(u->dom, ADVFS_TAG_FILESET, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	fe = advfs_rec_find(&f.mc, ADVFS_BSR_BFS_ATTR, sizeof(*fe), NULL);
	if (fe == NULL)
		bad_format(u, "The fileset has no attributes.");
	else if (ADVFS_R16(fe->state) != ADVFS_BFS_ODS_VALID)
		bad_format(u, "The fileset is not in a valid state.");
	else if (fe->cloneId != 0 || fe->numClones != 0 ||
	    fe->origSetTag.num != 0 || fe->nextCloneSetTag.num != 0)
		bad_format(u, "The fileset has clones, or is one.");
	else if (memchr(fe->setName, 0, sizeof(fe->setName)) == NULL)
		bad_format(u, "The name of the fileset has no end.");
	else if (fe->flags != 0 || fe->fragBfTag.num != 0 ||
	    fe->nxtDelPendingBfSet.num != 0 || fe->freeFragGrps != 0 ||
	    !is_zero(fe->fsContext, sizeof(fe->fsContext)) ||
	    !is_zero(fe->fragGrps, sizeof(fe->fragGrps)))
		bad_format(u, "The fileset has something that is not known "
		    "here.");
	if (!recs_ok(&f.mc, P_FILESET, why)) {
		u->nbad++;
		u->copy_all = true;
		fprintf(u->out, "fileset: %s\n", why);
	}
	if (f.mc.nextMCId.page != 0 || f.mc.nextMCId.cell != 0)
		bad_format(u, "The fileset has more than one cell.");
	advfs_file_close(&f);
	return ADVFS_E_OK;
}

static void
notes(const struct up *u)
{
	fprintf(u->out, "%" PRIu32 " %s\n", u->nfiles, u->nfiles == 1 ?
	    "file or directory" : "files and directories");
	if (u->nrenum > 0)
		fprintf(u->out, "%" PRIu32 " of them will get another number, "
		    "as version 5 uses those below %u itself\n", u->nrenum,
		    FIRST_FILE);
	if (u->ntime > 0)
		fprintf(u->out, "%" PRIu32 " of them have a time with a wrong "
		    "part of a second, which is 0 for the kernel and will be "
		    "0\n", u->ntime);
}

/* What can be done, besides what the messages say */
static void
way_out(const struct up *u)
{
	if (u->copy_all)
		fprintf(u->out, "Way out: make a new volume, and copy the "
		    "files to it with advfs-migrate.\n");
	else if (u->nbad_files > 0)
		fprintf(u->out, "Way out: mount the volume, find the files "
		    "with \"find -inum\", and replace each with a copy.  "
		    "\"cp\" without options leaves out the attributes, which "
		    "can be what is wrong.  Or make a new volume, and copy all "
		    "files to it with advfs-migrate.\n");
}

int
advfs_upgrade_check(advfs_dom_t *dom, bool verbose, FILE *out)
{
	struct up u = { .dom = dom, .out = out, .verbose = verbose };
	int rc;

	if (dom->tru64) {
		bad_format(&u, "A volume of Tru64 UNIX cannot be upgraded.");
		way_out(&u);
		return ADVFS_E_CORRUPT;
	}
	/* Any of them can have been given alone */
	if (dom->nvol != 1U || dom->vol[0].vd != 1U ||
	    !advfs_dom_complete(dom)) {
		bad_format(&u, "A filesystem with several volumes cannot be "
		    "upgraded.");
		way_out(&u);
		return ADVFS_E_CORRUPT;
	}
	if (advfs5_vol_sector(dom->vol[0].fd) > MAX_SECTOR)
		bad_format(&u, "The drive has sectors of more than 4 KiB, "
		    "where a power cut could destroy both versions.  A new "
		    "volume has to be on another drive.");
	rc = check_state(&u);
	/* Nothing is certain about the files of a damaged volume */
	if (rc == ADVFS_E_OK && u.nbad > 0) {
		way_out(&u);
		rc = ADVFS_E_CORRUPT;
	}
	if (rc != ADVFS_E_OK)
		return rc;
	rc = check_domain(&u);
	if (rc == ADVFS_E_OK)
		rc = check_rbmt(&u);
	if (rc == ADVFS_E_OK)
		rc = check_fileset(&u);
	if (rc == ADVFS_E_OK)
		rc = check_files(&u);
	if (rc == ADVFS_E_OK)
		rc = check_quota(&u, ADVFS_VQ_USER);
	if (rc == ADVFS_E_OK)
		rc = check_quota(&u, ADVFS_VQ_GROUP);
	if (rc == ADVFS_E_OK)
		rc = check_old_quota(&u);
	if (rc == ADVFS_E_NOMEM)
		return rc;
	if (rc != ADVFS_E_OK)
		return advfs_dom_nio(dom) > 0 ? ADVFS_E_IO : ADVFS_E_CORRUPT;
	notes(&u);
	way_out(&u);
	return u.nbad > 0 ? ADVFS_E_CORRUPT : ADVFS_E_OK;
}
