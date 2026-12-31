/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_check_t64_rec.c -- the records in the mcells of a domain made by Tru64
 * UNIX.  Here is what one mcell shows without the others.
 *
 * What a field must have is from what Tru64 writes to it, and from what HP's
 * fixfdmn takes for right (fixfdmn_bmt.c and fixfdmn_rbmt.c).
 */

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/ods_tru64.h"
#include "advfs/advfs_errno.h"
#include "advfs_check_t64.h"

/* Where a type of record can be */
#define R_FILE		0x01U	/* a file, or the directory of a fileset */
#define R_RSVD		0x02U	/* a reserved file */
#define R_HEADS		0x04U	/* the mcell with the heads of the lists */

static const struct rec_type {
	uint8_t		 type;
	uint8_t		 where;
	uint16_t	 size;		/* 0: not always the same */
	const char	*name;
} rec_types[] = {
	{ ADVFS_BSR_XTNTS, R_FILE | R_RSVD, sizeof(advfs_t64_xtnts_t),
	    "the extents" },
	{ ADVFS_BSR_ATTR, R_FILE | R_RSVD, sizeof(advfs_t64_attr_t) +
	    sizeof(advfs_t64_cl_attr_t), "the attributes" },
	{ ADVFS_BSR_VD_ATTR, R_RSVD, sizeof(advfs_vol_attr_t),
	    "the attributes of the volume" },
	{ ADVFS_BSR_DMN_ATTR, R_RSVD, sizeof(advfs_domain_attr_t),
	    "the attributes of the domain" },
	{ ADVFS_BSR_XTRA_XTNTS, R_FILE | R_RSVD, sizeof(advfs_xtra_xt_t),
	    "more extents" },
	{ ADVFS_T64_SHADOW_XTNTS, R_FILE, sizeof(advfs_t64_shadow_t),
	    "the first extents" },
	{ ADVFS_T64_FREE_LIST, R_HEADS, 4, "the list of free mcells" },
	{ ADVFS_BSR_BFS_ATTR, R_FILE, sizeof(advfs_fileset_entry_t),
	    "the attributes of the fileset" },
	{ ADVFS_T64_VD_IO, R_RSVD, 24, "the settings for I/O" },
	{ ADVFS_T64_DEL_LIST, R_HEADS | R_RSVD, 8,
	    "the list of deleted files" },
	{ ADVFS_BSR_DMN_MATTR, R_RSVD, sizeof(advfs_domain_mattr_t),
	    "the state of the domain" },
	{ ADVFS_T64_INHERIT, R_FILE, sizeof(advfs_t64_cl_attr_t),
	    "the attributes for new files" },
	{ ADVFS_T64_RSVD17, R_FILE, 32, "the storage manager" },
	{ ADVFS_T64_QUOTA_ATTR, R_FILE, sizeof(advfs_t64_quota_attr_t),
	    "the quotas of the fileset" },
	{ ADVFS_BSR_PROPLIST_HEAD, R_FILE, 0, "a property" },
	{ ADVFS_BSR_PROPLIST_DATA, R_FILE, 0, "more of a property" },
	{ ADVFS_T64_DMN_TRANS, R_RSVD, sizeof(advfs_t64_dmn_trans_t),
	    "the change of the volumes" },
	{ ADVFS_T64_VFAST, R_RSVD, sizeof(advfs_t64_vfast_t),
	    "the settings of vfast" },
	{ ADVFS_T64_DMN_FREEZE, R_RSVD, 28, "the freeze of the domain" },
	{ ADVFS_T64_DIR_INDEX, R_FILE, sizeof(advfs_tag_t),
	    "the index of a directory" },
	{ ADVFS_T64_INDEX_FILE, R_FILE, 0, "an index" },
	{ ADVFS_T64_FS_TIME, R_FILE, 4, "the time of the mount" },
	{ ADVFS_T64_UNDEL_DIR, R_FILE, sizeof(advfs_tag_t),
	    "the trashcan" },
	{ ADVFS_T64_FS_DATA, R_FILE, 0, "the target of a link" },
	{ ADVFS_BMTR_FS_STAT, R_FILE, sizeof(advfs_t64_stat_t),
	    "the attributes of a file" },
};

/* The mcell that is looked at */
struct at {
	struct t64_ck	*ck;
	const struct t64_table *tb;
	const advfs_mcell_t *mc;
	uint32_t	 page, cell;
	bool		 rsvd;		/* that of a reserved file */
	bool		 part;		/* only to free blocks, see
					 * advfs_t64_part() */
};

static void __attribute__((format(printf, 2, 3)))
bad(const struct at *at, const char *fmt, ...)
{
	char where[80];
	va_list ap;

	(void)snprintf(where, sizeof(where), "Volume %u: mcell %u of page %u "
	    "of the %s ", at->tb->vd, at->cell, at->page,
	    advfs_t64_table_name(at->ck, at->tb));
	va_start(ap, fmt);
	advfs_t64_vproblem(at->ck, ERR, where, fmt, ap);
	va_end(ap);
}

static bool
all_zero(const void *p, size_t len)
{
	const uint8_t *b = p;
	size_t i;

	for (i = 0; i < len && b[i] == 0; i++)
		continue;
	return i == len;
}

static bool
v4(const struct at *at)
{
	return at->ck->rbmt != NULL;
}

/* Before version 4, the reserved files have the first page of the BMT */
static bool
rsvd_page(const struct at *at)
{
	return at->tb->rsvd && (v4(at) || at->page == 0);
}

/* ------------------------------------------------------------------ */
/* Extents                                                            */
/* ------------------------------------------------------------------ */

static void
xtnts_first(const struct at *at, const advfs_t64_xtnts_t *xr)
{
	const advfs_prim_xt_t *f = &xr->firstXtnt;
	const uint32_t cnt = ADVFS_R16(f->mcellCnt);
	const uint32_t n = ADVFS_R16(f->xCnt);

	if (cnt == 0 || (cnt == 1U) != (xr->chainVdIndex == 0))
		bad(at, "has a map of %u mcells, but %s chain of more of "
		    "them.", cnt, xr->chainVdIndex == 0 ? "no" : "a");
	if ((n != 1U && n != 2U) || (f->bsXA[0].bfPage != 0 && !at->part) ||
	    ADVFS_R32(f->bsXA[n == 2U].vdBlk) != NONE ||
	    (n == 2U && f->bsXA[1].bfPage == 0))
		bad(at, "has first extents that make no sense.");
}

static void
xtnts(const struct at *at, const advfs_t64_xtnts_t *xr)
{
	const uint32_t type = ADVFS_R32(xr->type);

	if (type != ADVFS_BSXMT_APPEND && type != ADVFS_BSXMT_STRIPE)
		bad(at, "has a map of the unknown type %u.", type);
	/* Else Tru64 does not always set the size */
	if (type == ADVFS_BSXMT_STRIPE && ADVFS_R32(xr->segmentSize) !=
	    ADVFS_T64_STRIPE_PGS)
		bad(at, "has %u pages in a row on a stripe, and not %u.",
		    ADVFS_R32(xr->segmentSize), ADVFS_T64_STRIPE_PGS);
	if (ADVFS_R32(xr->blksPerPage) != ADVFS_T64_PG_BLKS)
		bad(at, "has a map with pages of %u blocks.",
		    ADVFS_R32(xr->blksPerPage));
	if (xr->chainVdIndex == 0 && !all_zero(&xr->chainMCId,
	    sizeof(xr->chainMCId)))
		bad(at, "leads to more extents, but on no volume.");
	if (at->rsvd) {
		if (type != ADVFS_BSXMT_APPEND || !all_zero(xr->rsvd,
		    sizeof(xr->rsvd)) || !all_zero(xr->delLink,
		    sizeof(xr->delLink)) || !all_zero(xr->delRst,
		    sizeof(xr->delRst)))
			bad(at, "is of a reserved file, but has values that "
			    "only others can have in the map.");
		if (at->cell != ADVFS_T64_CELL_MISC)
			xtnts_first(at, xr);
	} else if (v4(at) && type == ADVFS_BSXMT_APPEND) {
		xtnts_first(at, xr);
	}
}

/* The records with more extents end with one that has no block */
static void
more_extents(const struct at *at, uint32_t blks, uint32_t n, uint32_t max,
    const advfs_extent_t *x)
{
	if (blks != ADVFS_T64_PG_BLKS)
		bad(at, "has extents with pages of %u blocks.", blks);
	if (n == 0 || n > max)
		bad(at, "has %u extents, and not 1 to %u.", n, max);
	else if (ADVFS_R32(x[n - 1U].vdBlk) != NONE)
		bad(at, "has extents without an end.");
}

/* ------------------------------------------------------------------ */
/* Attributes                                                         */
/* ------------------------------------------------------------------ */

static void
attr(const struct at *at, const advfs_t64_attr_t *a)
{
	const advfs_t64_cl_attr_t *c = (const void *)(a + 1);
	const uint32_t state = ADVFS_R32(a->state);
	const uint32_t safety = ADVFS_R32(c->dataSafety);
	uint32_t want;

	if (state > ADVFS_T64_BSRA_VALID || (at->rsvd &&
	    state != ADVFS_T64_BSRA_VALID))
		bad(at, "has the state %u.", state);
	if (ADVFS_R32(a->bfPgSz) != ADVFS_T64_PG_BLKS)
		bad(at, "has attributes with pages of %u blocks.",
		    ADVFS_R32(a->bfPgSz));
	if (c->optServices != 0 || !all_zero(c->clientArea,
	    sizeof(c->clientArea)) || !all_zero(c->rsvd, sizeof(c->rsvd)) ||
	    !all_zero(&c->acl, sizeof(c->acl)) || !all_zero(c->rsvd_sec,
	    sizeof(c->rsvd_sec)))
		bad(at, "has attributes with a value in a field that is not "
		    "in use.");
	if (!at->rsvd) {
		if (ADVFS_R32(c->reqServices) != 1U)
			bad(at, "has the class of service %u, and not 1.",
			    ADVFS_R32(c->reqServices));
		if (safety > ADVFS_T64_SAFE_TEMP)
			bad(at, "has the data safety %u.", safety);
		return;
	}
	want = at->cell == ADVFS_T64_CELL_LOG ? ADVFS_T64_SAFE_NO_NWR :
	    ADVFS_T64_SAFE_AGENT;
	if (safety != want)
		bad(at, "is of a reserved file with the data safety %u, and "
		    "not %u.", safety, want);
	if (!all_zero(&a->transitionId, sizeof(*a) -
	    offsetof(advfs_t64_attr_t, transitionId)) || c->extendSize != 0 ||
	    ADVFS_R32(c->reqServices) > ADVFS_T64_SC_MAX)
		bad(at, "is of a reserved file, but has values that only "
		    "others can have in the attributes.");
}

static void
inherit(const struct at *at, const advfs_t64_cl_attr_t *c)
{
	if (ADVFS_R32(c->reqServices) != 1U || c->dataSafety != 0 ||
	    c->extendSize != 0)
		bad(at, "has attributes for new files that these cannot "
		    "have.");
}

static void
vd_attr(const struct at *at, const advfs_vol_attr_t *va)
{
	const uint32_t cl = v4(at) ? ADVFS_T64_PG_BLKS : 2U;

	if (ADVFS_R32(va->state) > ADVFS_VD_STATE_MAX)
		bad(at, "has a volume with the state %u.",
		    ADVFS_R32(va->state));
	if (ADVFS_R16(va->vdIndex) != at->tb->vd)
		bad(at, "says that this is volume %u.",
		    ADVFS_R16(va->vdIndex));
	if (ADVFS_R32(va->stgCluster) != cl)
		bad(at, "says that a bit in the storage bitmap is for %u "
		    "blocks, and not for %u.", ADVFS_R32(va->stgCluster), cl);
	if (ADVFS_R32(va->maxPgSz) != ADVFS_T64_PG_BLKS)
		bad(at, "says that pages have %u blocks.",
		    ADVFS_R32(va->maxPgSz));
	if (va->bmtXtntPgs == 0)
		bad(at, "says that the BMT grows by 0 pages.");
	if (va->serviceClass == 0 || ADVFS_R32(va->serviceClass) >
	    ADVFS_T64_SC_MAX)
		bad(at, "has a volume with the class of service %u.",
		    ADVFS_R32(va->serviceClass));
}

/* The tag of a file that is there once in the domain, on one of the volumes */
static void
dmn_file(const struct at *at, const advfs_tag_t *tag, uint32_t cell,
    const char *what)
{
	const uint32_t neg = 0U - ADVFS_R32(tag->num);
	const uint32_t vd = neg / ADVFS_T64_RSVD_TAGS;

	if (neg % ADVFS_T64_RSVD_TAGS != cell || vd == 0 || vd > ADVFS_MAX_VDI)
		bad(at, "has a domain with the file %d as its %s.",
		    (int32_t)ADVFS_R32(tag->num), what);
}

static void
dmn_attr(const struct at *at, const advfs_domain_attr_t *da)
{
	const uint32_t max = ADVFS_R32(da->maxVds);

	if (max != 1U && max != ADVFS_MAX_VDI)
		bad(at, "has a domain that can have %u volumes, and not 1 or "
		    "%u.", max, ADVFS_MAX_VDI);
	/* Not the tag of the directory, but what its files have as fileset */
	if (ADVFS_R32(da->bfSetDirTag.num) != ROOT_SET)
		bad(at, "has a domain with the filesets in %d, and not in %d.",
		    (int32_t)ADVFS_R32(da->bfSetDirTag.num),
		    (int32_t)ROOT_SET);
}

static void
dmn_mattr(const struct at *at, const advfs_domain_mattr_t *ma)
{
	const uint32_t pages = ADVFS_R32(ma->ftxLogPgs);

	if (ma->seqNum == 0)
		bad(at, "has a state of the domain without a number.");
	if (ma->recoveryFailed != 0)
		bad(at, "says that Tru64 UNIX could not recover the domain.");
	if (pages < 512U || pages % 4U != 0)
		bad(at, "says that the log has %u pages.", pages);
	dmn_file(at, &ma->bfSetDirTag, ADVFS_T64_CELL_SETDIR,
	    "directory of filesets");
	dmn_file(at, &ma->ftxLogTag, ADVFS_T64_CELL_LOG, "log");
	if (ma->delPendingBfSet.num != 0)
		advfs_t64_problem(at->ck, LEAK, "Volume %u: fileset %u was "
		    "being deleted.  Tru64 UNIX goes on with that when it "
		    "mounts the domain.", at->tb->vd,
		    ADVFS_R32(ma->delPendingBfSet.num));
}

static void
bfs_attr(const struct at *at, const advfs_fileset_entry_t *fe)
{
	/* The files with a fixed tag: root directory, .tags, quotas */
	static const uint32_t files[ADVFS_BFS_CONTEXT_SZ] = {
		2, 0x8001U, 3, 0x8001U, 4, 0x8001U, 5, 0x8001U
	};
	uint32_t i;

	if (memcmp(&fe->bfSetId.dirTag, &at->mc->tag,
	    sizeof(advfs_tag_t)) != 0)
		bad(at, "has the id of another fileset, %u.%x.",
		    ADVFS_R32(fe->bfSetId.dirTag.num),
		    ADVFS_R32(fe->bfSetId.dirTag.seq));
	if (ADVFS_R32(fe->fragBfTag.num) != 1U ||
	    ADVFS_R32(fe->fragBfTag.seq) != 0x8001U)
		bad(at, "has a fileset with the file %u.%x for frags, and not "
		    "1.8001.", ADVFS_R32(fe->fragBfTag.num),
		    ADVFS_R32(fe->fragBfTag.seq));
	for (i = 0; i < ADVFS_BFS_CONTEXT_SZ && ADVFS_R32(fe->fsContext[i]) ==
	    files[i]; i++)
		continue;
	if (i < ADVFS_BFS_CONTEXT_SZ)
		bad(at, "has a fileset with wrong tags for its own files.");
	if (fe->setName[0] == '\0' || memchr(fe->setName, '\0',
	    sizeof(fe->setName)) == NULL)
		bad(at, "has a fileset without a name, or with one that has "
		    "no end.");
}

/* ------------------------------------------------------------------ */

static void
record(const struct at *at, uint32_t type, const void *rec)
{
	const advfs_t64_shadow_t *sr = rec;
	const advfs_xtra_xt_t *er = rec;
	const advfs_t64_stat_t *st = rec;

	switch (type) {
	case ADVFS_BSR_XTNTS:
		xtnts(at, rec);
		break;
	case ADVFS_BSR_XTRA_XTNTS:
		more_extents(at, ADVFS_R16(er->blksPerPage),
		    ADVFS_R16(er->xCnt), ADVFS_BMT_XTRA_XTNTS, er->bsXA);
		break;
	case ADVFS_T64_SHADOW_XTNTS:
		more_extents(at, ADVFS_R16(sr->blksPerPage),
		    ADVFS_R16(sr->xCnt), ADVFS_T64_SHADOW_CNT, sr->bsXA);
		if (sr->mcellCnt == 0)
			bad(at, "has a map of 0 mcells.");
		break;
	case ADVFS_BSR_ATTR:
		if (!at->part)
			attr(at, rec);
		break;
	case ADVFS_T64_INHERIT:
		inherit(at, rec);
		break;
	case ADVFS_BSR_VD_ATTR:
		vd_attr(at, rec);
		break;
	case ADVFS_BSR_DMN_ATTR:
		dmn_attr(at, rec);
		break;
	case ADVFS_BSR_DMN_MATTR:
		dmn_mattr(at, rec);
		break;
	case ADVFS_BSR_BFS_ATTR:
		bfs_attr(at, rec);
		break;
	case ADVFS_BMTR_FS_STAT:
		if (memcmp(&st->ino, &at->mc->tag, sizeof(st->ino)) != 0)
			bad(at, "is of file %u.%x, but has the attributes of "
			    "%u.%x.", ADVFS_R32(at->mc->tag.num),
			    ADVFS_R32(at->mc->tag.seq), ADVFS_R32(st->ino.num),
			    ADVFS_R32(st->ino.seq));
		break;
	case ADVFS_T64_FS_TIME:
		if (ADVFS_R32(at->mc->tag.num) != ADVFS_TAG_ROOT)
			bad(at, "has the time of the mount, but is not that "
			    "of a root directory.");
		break;
	default:
		break;
	}
}

static const struct rec_type *
type_find(uint32_t type)
{
	size_t i;

	for (i = 0; i < sizeof(rec_types) / sizeof(rec_types[0]); i++) {
		if (rec_types[i].type == type)
			return &rec_types[i];
	}
	return NULL;
}

static void
records(const struct at *at, uint32_t where)
{
	const struct rec_type *rt;
	const uint8_t *rec;
	uint32_t off, len, type;
	bool size_ok;

	for (off = 0; off + 4U <= ADVFS_BSC_R_SZ; off += (len + 3U) & ~3U) {
		rec = at->mc->bsMR0 + off;
		len = rec[0] | (uint32_t)rec[1] << 8;
		type = rec[2];
		/* The last one is nothing but a header, or is not there */
		if (type == ADVFS_BSR_NIL) {
			if (len != 4U && len != 0)
				bad(at, "has %u bytes in a record without a "
				    "type.", len);
			return;
		}
		if (len < 4U || len > ADVFS_BSC_R_SZ - off) {
			bad(at, "has a record of type %u with %u bytes, which "
			    "does not fit.", type, len);
			return;
		}
		if (rec[3] != 0)
			bad(at, "has a record of type %u with the version %u.",
			    type, rec[3]);
		rt = type_find(type);
		if (rt == NULL || (rt->where & where) == 0) {
			bad(at, "has a record of type %u, which %s.", type,
			    rt == NULL ? "is not known" :
			    "does not belong there");
			continue;
		}
		size_ok = rt->size == 0 || len - 4U == rt->size;
		/* The map of the file for the boot blocks has two parts */
		if (type == ADVFS_BSR_XTNTS && at->rsvd &&
		    at->cell == ADVFS_T64_CELL_MISC)
			size_ok = len - 4U == ADVFS_T64_MISC_XTNTS_SZ;
		if (!size_ok) {
			bad(at, "has %u bytes for %s, and not %u.", len - 4U,
			    rt->name, type == ADVFS_BSR_XTNTS && at->rsvd &&
			    at->cell == ADVFS_T64_CELL_MISC ?
			    ADVFS_T64_MISC_XTNTS_SZ : rt->size);
			continue;
		}
		record(at, type, rec + 4);
	}
}

/* An mcell that is free keeps some of what it had, but not these */
static void
free_cell(const struct at *at)
{
	const advfs_mcell_t *mc = at->mc;

	if (mc->nextVdIndex != 0)
		bad(at, "is free, but leads to volume %u.",
		    ADVFS_R16(mc->nextVdIndex));
	if (rsvd_page(at) && mc->linkSegment != 0)
		bad(at, "is free, but has the number %u in a chain.",
		    ADVFS_R16(mc->linkSegment));
}

/* The last mcell of a page of the RBMT is for the map of the next page.  It is
 * ready before that page is there, for the list of free mcells is not used
 * then. */
static void
next_rbmt(const struct at *at)
{
	const advfs_mcell_t *mc = at->mc;

	if (ADVFS_R32(mc->tag.num) != 0U - at->tb->vd * ADVFS_T64_RSVD_TAGS ||
	    ADVFS_R32(mc->bfSetTag.num) != ROOT_SET ||
	    ADVFS_R16(mc->linkSegment) != at->page + 2U)
		bad(at, "is not ready to have the map of the next page.");
	if (mc->bsMR0[2] == ADVFS_BSR_NIL && mc->nextVdIndex != 0)
		bad(at, "is for the next page, which is not there, but leads "
		    "to volume %u.", ADVFS_R16(mc->nextVdIndex));
}

void
advfs_t64_check_cell(struct t64_ck *ck, const struct t64_table *tb,
    uint32_t page, uint32_t cell, const advfs_mcell_t *mc, bool heads)
{
	const uint32_t num = ADVFS_R32(mc->tag.num);
	const uint32_t set = ADVFS_R32(mc->bfSetTag.num);
	const uint32_t rsvd = 0U - num;
	struct at at = { ck, tb, mc, page, cell, false, false };

	if (heads) {
		if (num != 0 || set != 0)
			bad(&at, "has the lists of the BMT, but also a tag.");
		records(&at, R_HEADS);
		return;
	}
	if (v4(&at) && tb->rsvd && cell == ADVFS_BSPG_CELLS - 1U)
		next_rbmt(&at);
	if (num == 0 && set == 0) {
		free_cell(&at);
		return;
	}
	at.rsvd = (int32_t)num < 0;
	if (num == 0 || set == 0) {
		bad(&at, "has a %s, but no %s.", num == 0 ? "fileset" : "tag",
		    num == 0 ? "tag" : "fileset");
		return;
	}
	if (at.rsvd != rsvd_page(&at) || (at.rsvd &&
	    (rsvd / ADVFS_T64_RSVD_TAGS != tb->vd || set != ROOT_SET)) ||
	    (!at.rsvd && (int32_t)set < 0 && set != ROOT_SET)) {
		bad(&at, "has the tag %d in fileset %d, which cannot be "
		    "there.", (int32_t)num, (int32_t)set);
		return;
	}
	if (mc->nextVdIndex == 0 && !all_zero(&mc->nextMCId,
	    sizeof(mc->nextMCId)))
		bad(&at, "leads to another one, but on no volume.");
	if (advfs_t64_prim(mc) && mc->linkSegment != 0)
		bad(&at, "is the first one of a file, but has the number %u "
		    "in the chain.", ADVFS_R16(mc->linkSegment));
	at.part = !at.rsvd && advfs_t64_part(mc);
	records(&at, at.rsvd ? R_RSVD : R_FILE);
}
