/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * tru64.c -- a new volume in the layout of Tru64 UNIX, on-disk version 4.
 *
 * It is what Tru64 has after mkfdmn and mkfset, and after the fileset was
 * mounted and unmounted once: a domain of one volume with an empty log and one
 * fileset that has its root directory, .tags and the quota files.
 *
 * Block numbers count 512 bytes here.  All space is given out in whole pages:
 *
 *      0  boot blocks and the superblock (reserved file MISC, first part)
 *     32  RBMT
 *     48  BMT, first page
 *     64  boot blocks (MISC, second part)
 *     96  tag directory of the filesets
 *    40%  storage bitmap, more of the BMT, tag directory of the fileset, its
 *         directories and quota files
 *    50%  log
 *
 * was: bs_disk_init() in bs_init.c, lgr_open() and log_init() in ms_logger.c,
 * bfs_create() in bs_bitfile_sets.c, and fs_create_file_set() in
 * fs_file_sets.c
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "advfs/ods.h"
#include "advfs/ods_endian.h"
#include "advfs/ods_tru64.h"
#include "mkfs.h"

#define PG_BLKS		ADVFS_T64_PG_BLKS
#define VD		1U		/* number of the volume */
#define NIL		0xffffffffU

#define RBMT_BLK	32U
#define BMT_BLK		48U
#define BOOT_BLK	64U
#define SETDIR_BLK	96U
#define LOW_END		112U
#define META_PCT	40U		/* was: metaPhysLocPct */

#define RBMT_EXT	6U		/* cells of the RBMT: more of itself */
#define RBMT_BMT_EXT	7U		/* extents of the BMT */
#define RBMT_LAST	(ADVFS_BSPG_CELLS - 1U)	/* for its next page */

#define BMT_PGS		2U
#define BMT_XTNT_PGS	128U		/* was: BS_BMT_XPND_PGS */
#define MAX_VDS		256U
#define SVC_CLASS	1U		/* was: defServiceClass */
#define TAG_SEQ		(ADVFS_TD_IN_USE | 1U)	/* first use of a tag */
#define DIR_BLK		512U		/* no entry crosses these */
#define SET_GID		1U
#define QUOTA_GID	20U

/* The files of the fileset, by their tags */
enum { T_FRAGS = 1, T_ROOT, T_TAGS, T_QUSER, T_QGROUP, T_END };

/* Where things are, in blocks */
typedef struct layout {
	uint32_t sbm, sbm_pgs;
	uint32_t bmt;			/* the second page */
	uint32_t tagdir;		/* of the fileset */
	uint32_t file[T_END];		/* one page each */
	uint32_t end;			/* of all this */
	uint32_t log, log_pgs;
	uint32_t blks;			/* on the volume */
} layout_t;

typedef struct state {
	const mk_t64_t	*par;
	layout_t	 l;
	advfs_bmt_page_t bmt;		/* the first page */
	uint32_t	 cell;		/* next free one there */
	uint32_t	 ftx;		/* number of the last transaction */
} state_t;

/* ------------------------------------------------------------------ */
/* Layout                                                             */
/* ------------------------------------------------------------------ */

static void
layout(uint32_t pgs, uint32_t log_pgs, layout_t *l)
{
	const uint32_t blks = pgs * PG_BLKS;
	uint32_t i, at;

	l->blks = blks;
	l->sbm = blks / 100U * META_PCT;
	l->sbm = (l->sbm + PG_BLKS - 1U) / PG_BLKS * PG_BLKS;
	if (l->sbm < LOW_END)
		l->sbm = LOW_END;
	l->sbm_pgs = (pgs + ADVFS_SBM_BITS - 1U) / ADVFS_SBM_BITS;
	at = l->sbm + l->sbm_pgs * PG_BLKS;
	l->bmt = at;
	at += (BMT_PGS - 1U) * PG_BLKS;
	l->tagdir = at;
	at += ADVFS_TD_XPND_PGS * PG_BLKS;
	for (i = T_ROOT; i < T_END; i++) {
		l->file[i] = at;
		at += PG_BLKS;
	}
	l->end = at;
	l->log_pgs = log_pgs;
	l->log = (pgs - pgs / 2U) * PG_BLKS;
	/* A large log on a small volume */
	if (l->log < l->end || pgs / 2U < log_pgs)
		l->log = l->end;
}

uint32_t
mk_t64_min_pgs(uint32_t log_pgs)
{
	layout_t l;
	uint32_t pgs;

	/*
	 * From 3 * log_pgs on the log fits behind the middle.  Below that a
	 * volume can be too small though a smaller one is not, as the bitmap
	 * moves in steps: take the size from which on all are large enough.
	 */
	for (pgs = 3U * log_pgs; pgs > log_pgs; pgs--) {
		layout(pgs - 1U, log_pgs, &l);
		if (l.log / PG_BLKS + log_pgs > pgs - 1U)
			break;
	}
	return pgs;
}

/* ------------------------------------------------------------------ */
/* Pages and records                                                  */
/* ------------------------------------------------------------------ */

/* Write a page and see that it is there */
static int
put_page(const state_t *s, uint32_t blk, const void *page, const char *what)
{
	advfs_io_ops_t *io = s->par->io;
	const uint64_t at = (uint64_t)blk * ADVFS_BS_BLKSIZE;
	uint8_t back[ADVFS_PGSZ];

	if (io->write(io->ctx, at, page, ADVFS_PGSZ) != 0 ||
	    io->read(io->ctx, at, back, sizeof(back)) != 0 ||
	    memcmp(page, back, sizeof(back)) != 0) {
		fprintf(stderr, "mkfs_advfs: cannot write %s\n", what);
		return -1;
	}
	return 0;
}

/* Tag of a reserved file (was: BS_BFTAG_RSVD_INIT) */
static uint32_t
rsvd_num(uint32_t kind)
{
	return 0U - (VD * ADVFS_T64_RSVD_TAGS + kind);
}

/* The set of the reserved files and of the tag directories of filesets (was:
 * staticRootTagDirTag) */
static const uint32_t root_set = 0U - ADVFS_T64_CELL_SETDIR;

/* Add a record.  All that is written here fits. */
static void *
rec_put(advfs_mcell_t *mc, uint8_t type, size_t size)
{
	void *p = mk_rec_put(mc, type, (uint16_t)size);

	if (p == NULL) {
		fprintf(stderr, "mkfs_advfs: no room for record %u\n", type);
		abort();
	}
	return p;
}

static void
cell_init(advfs_mcell_t *mc, uint32_t set, uint32_t tag, uint32_t seg)
{
	memset(mc, 0, sizeof(*mc));
	mc->linkSegment = ADVFS_W16((uint16_t)seg);
	mc->tag.num = ADVFS_W32(tag);
	mc->bfSetTag.num = ADVFS_W32(set);
	if ((int32_t)tag > 0)
		mc->tag.seq = ADVFS_W32(TAG_SEQ);
	if ((int32_t)set > 0)
		mc->bfSetTag.seq = ADVFS_W32(TAG_SEQ);
	mk_rec_init(mc);
}

/* A page of a BMT with only free cells, that is the first n ones (was:
 * bmt_init_page) */
static void
bmt_page_init(advfs_bmt_page_t *pg, uint32_t page, uint32_t n)
{
	uint32_t i;

	memset(pg, 0, sizeof(*pg));
	pg->nextfreeMCId.page = page;
	pg->freeMcellCnt = ADVFS_W32(n);
	pg->pageId = page;
	pg->megaVersion = ADVFS_T64_RBMT_VERSION;
	for (i = 0; i < n; i++) {
		if (i < n - 1U) {
			pg->bsMCA[i].nextMCId.page = page;
			pg->bsMCA[i].nextMCId.cell = (i + 1U) & 31U;
		}
		mk_rec_init(&pg->bsMCA[i]);
	}
}

static void
attr_put(advfs_mcell_t *mc, uint32_t ftx, uint32_t safety, uint32_t svc)
{
	struct {
		advfs_t64_attr_t at;
		advfs_t64_cl_attr_t cl;
	} __attribute__((packed)) *a;

	a = rec_put(mc, ADVFS_BSR_ATTR, sizeof(*a));
	a->at.state = ADVFS_W32(ADVFS_T64_BSRA_VALID);
	a->at.bfPgSz = ADVFS_W32(PG_BLKS);
	a->at.transitionId = ADVFS_W32(ftx);
	a->cl.dataSafety = ADVFS_W32(safety);
	a->cl.reqServices = ADVFS_W32(svc);
}

/* A map with cnt runs of pages, and how it ends */
static advfs_t64_xtnts_t *
xtnts_put(advfs_mcell_t *mc, const advfs_extent_t *run, uint32_t cnt)
{
	const size_t two = sizeof(((advfs_prim_xt_t *)0)->bsXA);
	advfs_t64_xtnts_t *x;
	advfs_extent_t e;
	size_t size = sizeof(*x);
	uint8_t *to;
	uint32_t i;

	if (cnt * sizeof(e) > two)	/* only the MISC file, as on Tru64 */
		size += 80;
	x = rec_put(mc, ADVFS_BSR_XTNTS, size);
	x->type = ADVFS_W32(ADVFS_BSXMT_APPEND);
	x->blksPerPage = ADVFS_W32(PG_BLKS);
	x->firstXtnt.mcellCnt = ADVFS_W16(1);
	x->firstXtnt.xCnt = ADVFS_W16((uint16_t)cnt);
	to = (uint8_t *)x + sizeof(*x) - two;
	for (i = 0; i < cnt; i++) {
		e.bfPage = ADVFS_W32(run[i].bfPage);
		e.vdBlk = ADVFS_W32(run[i].vdBlk);
		memcpy(to + i * sizeof(e), &e, sizeof(e));
	}
	return x;
}

/* The map of a file with one run of pages, or with none */
static advfs_t64_xtnts_t *
map_put(advfs_mcell_t *mc, uint32_t blk, uint32_t pgs)
{
	const advfs_extent_t run[2] = {
		{ 0, pgs > 0 ? blk : ADVFS_XTNT_TERM }, { pgs, ADVFS_XTNT_TERM }
	};

	return xtnts_put(mc, run, pgs > 0 ? 2 : 1);
}

/* ------------------------------------------------------------------ */
/* Reserved files                                                     */
/* ------------------------------------------------------------------ */

static advfs_mcell_t *
rsvd_cell(advfs_bmt_page_t *pg, uint32_t kind, uint32_t safety)
{
	advfs_mcell_t *mc = &pg->bsMCA[kind];

	cell_init(mc, root_set, rsvd_num(kind), 0);
	attr_put(mc, 0, safety, 0);
	return mc;
}

/* What the volume and the domain say about themselves */
static void
domain_put(const state_t *s, advfs_mcell_t *mc)
{
	const mk_t64_t *par = s->par;
	advfs_t64_dmn_trans_t *trans;
	advfs_domain_mattr_t *dm;
	advfs_domain_attr_t *da;
	advfs_vol_attr_t *va;

	va = rec_put(mc, ADVFS_BSR_VD_ATTR, sizeof(*va));
	va->vdMntId = par->id;
	va->state = ADVFS_W32(ADVFS_VD_DISMOUNTED);
	va->vdIndex = ADVFS_W16(VD);
	va->vdBlkCnt = ADVFS_W32(s->l.blks);
	va->stgCluster = ADVFS_W32(PG_BLKS);
	va->maxPgSz = ADVFS_W32(PG_BLKS);
	va->bmtXtntPgs = ADVFS_W32(BMT_XTNT_PGS);
	va->serviceClass = ADVFS_W32(SVC_CLASS);

	da = rec_put(mc, ADVFS_BSR_DMN_ATTR, sizeof(*da));
	da->bfDomainId = par->id;
	da->maxVds = ADVFS_W32(MAX_VDS);
	da->bfSetDirTag.num = ADVFS_W32(root_set);

	dm = rec_put(mc, ADVFS_BSR_DMN_MATTR, sizeof(*dm));
	dm->seqNum = ADVFS_W32(1);
	dm->mode = ADVFS_W32(0744);
	dm->vdCnt = ADVFS_W16(1);
	dm->bfSetDirTag.num = ADVFS_W32(rsvd_num(ADVFS_T64_CELL_SETDIR));
	dm->ftxLogTag.num = ADVFS_W32(rsvd_num(ADVFS_T64_CELL_LOG));
	dm->ftxLogPgs = ADVFS_W32(s->l.log_pgs);

	trans = rec_put(mc, ADVFS_T64_DMN_TRANS, sizeof(*trans));
	trans->chainVdIndex = NIL;
	(void)rec_put(mc, ADVFS_T64_DMN_FREEZE, 28);
}

static int
write_rbmt(const state_t *s)
{
	const layout_t *l = &s->l;
	const advfs_extent_t misc[3] = {
		{ 0, 0 }, { RBMT_BLK / PG_BLKS, BOOT_BLK },
		{ (RBMT_BLK + SETDIR_BLK - BOOT_BLK) / PG_BLKS,
		    ADVFS_XTNT_TERM }
	};
	const uint32_t bmt = rsvd_num(ADVFS_T64_CELL_BMT);
	const uint32_t rbmt = rsvd_num(ADVFS_T64_CELL_RBMT);
	advfs_bmt_page_t pg;
	advfs_t64_xtnts_t *x;
	advfs_t64_vfast_t *vf;
	advfs_xtra_xt_t *xx;
	advfs_mcell_t *mc;

	bmt_page_init(&pg, 0, RBMT_LAST);
	/* The next free one, and how many are left */
	pg.nextfreeMCId.cell = RBMT_BMT_EXT + 1U;
	pg.freeMcellCnt = ADVFS_W32(RBMT_LAST - RBMT_BMT_EXT - 1U);

	mc = rsvd_cell(&pg, ADVFS_T64_CELL_RBMT, ADVFS_T64_SAFE_AGENT);
	mc->nextMCId.cell = RBMT_EXT;
	mc->nextVdIndex = ADVFS_W16(VD);
	map_put(mc, RBMT_BLK, 1);
	vf = rec_put(mc, ADVFS_T64_VFAST, sizeof(*vf));
	vf->directIo = ADVFS_W16(1);
	vf->maxPercentOfIo = ADVFS_W16(1);
	vf->accessThreshHits = ADVFS_W16(1000);
	vf->steadyState = ADVFS_W16(24);
	vf->minutesInHotList = ADVFS_W16(30);

	cell_init(&pg.bsMCA[RBMT_EXT], root_set, rbmt, 1);
	domain_put(s, &pg.bsMCA[RBMT_EXT]);
	cell_init(&pg.bsMCA[RBMT_LAST], root_set, rbmt, 2);

	mc = rsvd_cell(&pg, ADVFS_T64_CELL_SBM, ADVFS_T64_SAFE_AGENT);
	map_put(mc, l->sbm, l->sbm_pgs);
	mc = rsvd_cell(&pg, ADVFS_T64_CELL_SETDIR, ADVFS_T64_SAFE_AGENT);
	map_put(mc, SETDIR_BLK, 1);
	mc = rsvd_cell(&pg, ADVFS_T64_CELL_LOG, ADVFS_T64_SAFE_NO_NWR);
	map_put(mc, l->log, l->log_pgs);
	mc = rsvd_cell(&pg, ADVFS_T64_CELL_MISC, ADVFS_T64_SAFE_AGENT);
	x = xtnts_put(mc, misc, 3);
	x->firstXtnt.mcellCnt = 0;	/* so it is on Tru64 */

	mc = rsvd_cell(&pg, ADVFS_T64_CELL_BMT, ADVFS_T64_SAFE_AGENT);
	x = map_put(mc, BMT_BLK, 1);
	x->firstXtnt.mcellCnt = ADVFS_W16(2);
	x->chainVdIndex = ADVFS_W32(VD);
	x->chainMCId.cell = RBMT_BMT_EXT;
	mc = &pg.bsMCA[RBMT_BMT_EXT];
	cell_init(mc, root_set, bmt, 1);
	xx = rec_put(mc, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
	xx->blksPerPage = ADVFS_W16(PG_BLKS);
	xx->xCnt = ADVFS_W16(2);
	xx->bsXA[0].bfPage = ADVFS_W32(1);
	xx->bsXA[0].vdBlk = ADVFS_W32(l->bmt);
	xx->bsXA[1].bfPage = ADVFS_W32(BMT_PGS);
	xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	return put_page(s, RBMT_BLK, &pg, "the table of the reserved files");
}

/* Mark the part of blks blocks from blk on that is on this page of the bitmap,
 * which begins with the cluster from */
static void
sbm_mark(advfs_sbm_page_t *pg, uint64_t from, uint32_t blk, uint32_t blks)
{
	uint64_t a = blk / PG_BLKS, b = a + blks / PG_BLKS;

	if (a < from)
		a = from;
	if (b > from + ADVFS_SBM_BITS)
		b = from + ADVFS_SBM_BITS;
	if (a < b)
		mk_sbm_set_bits(pg, (uint32_t)(a - from), (uint32_t)(b - a));
}

static int
write_sbm(const state_t *s)
{
	const layout_t *l = &s->l;
	advfs_sbm_page_t pg;
	uint64_t from;
	uint32_t i;

	for (i = 0; i < l->sbm_pgs; i++) {
		from = (uint64_t)i * ADVFS_SBM_BITS;
		memset(&pg, 0, sizeof(pg));
		sbm_mark(&pg, from, 0, LOW_END);
		sbm_mark(&pg, from, l->sbm, l->end - l->sbm);
		sbm_mark(&pg, from, l->log, l->log_pgs * PG_BLKS);
		if (put_page(s, l->sbm + i * PG_BLKS, &pg,
		    "the storage bitmap") != 0)
			return -1;
	}
	return 0;
}

/* As the first mount makes it.  There is no record in it: the number of its
 * first page is 0, which tells the other tools that no change is waiting. */
static int
write_log(const state_t *s)
{
	advfs_log_pg_t pg;
	uint32_t i;

	memset(&pg, 0, sizeof(pg));
	pg.hdr.pgType = pg.trlr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	pg.hdr.dmnId = pg.trlr.dmnId = s->par->id;
	for (i = 0; i < s->l.log_pgs; i++) {
		pg.data[0] = ADVFS_W32(i + 1U);
		if (put_page(s, s->l.log + i * PG_BLKS, &pg, "the log") != 0)
			return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* The fileset                                                        */
/* ------------------------------------------------------------------ */

static advfs_mcell_t *
cell_new(state_t *s, uint32_t set, uint32_t tag, uint32_t seg)
{
	advfs_mcell_t *mc = &s->bmt.bsMCA[s->cell++];

	cell_init(mc, set, tag, seg);
	return mc;
}

/* The primary mcell of a file, and a second one behind it if that is not NULL.
 * There is room for all on the first page. */
static advfs_mcell_t *
file_new(state_t *s, uint32_t set, uint32_t tag, uint32_t blk, uint32_t pgs,
    advfs_mcell_t **second)
{
	advfs_mcell_t *mc = cell_new(s, set, tag, 0);

	attr_put(mc, ++s->ftx, ADVFS_T64_SAFE_AGENT, SVC_CLASS);
	map_put(mc, blk, pgs);
	if (second != NULL) {
		mc->nextMCId.cell = s->cell & 31U;
		mc->nextVdIndex = ADVFS_W16(VD);
		*second = cell_new(s, set, tag, 1);
	}
	return mc;
}

static void
stat_put(const state_t *s, advfs_mcell_t *mc, uint32_t tag, uint32_t mode,
    uint32_t gid, uint32_t nlink)
{
	const advfs_domain_id_t *now = &s->par->id;
	advfs_t64_stat_t *st;

	st = rec_put(mc, ADVFS_BMTR_FS_STAT, sizeof(*st));
	st->ino.num = ADVFS_W32(tag);
	st->ino.seq = ADVFS_W32(TAG_SEQ);
	st->mode = ADVFS_W32(mode);
	st->gid = ADVFS_W32(gid);
	st->size = (int64_t)ADVFS_W64((uint64_t)ADVFS_PGSZ);
	st->atime = st->mtime = st->ctime = now->tv_sec;
	st->uatime = st->umtime = st->uctime = (int32_t)ADVFS_W32(
	    ADVFS_R32((uint32_t)now->tv_usec) * 1000U);
	st->dir_tag.num = ADVFS_W32(T_ROOT);
	st->dir_tag.seq = ADVFS_W32(TAG_SEQ);
	st->nlink = ADVFS_W32(nlink);
}

/* A page of a tag directory with only free tags (was: init_tag_page) */
static void
tags_init(advfs_tdir_pg_t *pg)
{
	uint32_t i;

	memset(pg, 0, sizeof(*pg));
	pg->tpPgHdr.nextFreeMap = ADVFS_W16(2);
	for (i = 0; i < ADVFS_TD_TAGS_PG; i++) {
		pg->tMapA[i].u.free_slot.seqNo = ADVFS_W16(1);
		if (i < ADVFS_TD_TAGS_PG - 1U)
			pg->tMapA[i].u.free_slot.nextFreeMap = ADVFS_W32(i +
			    2U);
	}
	/* Tag 0 is no tag, but where the lists begin */
	pg->tMapA[0].u.anchor.freeListHead = ADVFS_W32(1);
	pg->tMapA[0].u.anchor.unInitPg = ADVFS_W32(1);
}

/* Use the next free tag for the file with its primary mcell in this cell */
static void
tag_put(advfs_tdir_pg_t *pg, uint32_t cell)
{
	const uint32_t tag = ADVFS_R16(pg->tpPgHdr.nextFreeMap) - 1U;
	advfs_tag_record_t *r = &pg->tMapA[tag];

	memset(r, 0, sizeof(*r));
	r->u.inuse.seqNo = ADVFS_W16(TAG_SEQ);
	r->u.inuse.vdIndex = ADVFS_W16(VD);
	r->u.inuse.bfMCId.cell = cell & 31U;
	pg->tpPgHdr.nextFreeMap = ADVFS_W16((uint16_t)(tag + 2U));
	pg->tpPgHdr.numAllocTMaps = ADVFS_W16((uint16_t)tag);
}

static void
set_put(const state_t *s, advfs_mcell_t *prim, advfs_mcell_t *second)
{
	/* What Tru64 writes since it has no storage manager any more */
	static const uint32_t rsvd17[8] = { 4, 5, 0, 5, 50, 100, 0, 0 };
	static const uint32_t ctx[] = { T_ROOT, T_TAGS, T_QUSER, T_QGROUP };
	advfs_fileset_entry_t *fe;
	advfs_t64_quota_attr_t *q;
	uint32_t i, v;
	uint8_t *r;

	fe = rec_put(second, ADVFS_BSR_BFS_ATTR, sizeof(*fe));
	fe->bfSetId.domainId = s->par->id;
	fe->bfSetId.dirTag.num = ADVFS_W32(1);
	fe->bfSetId.dirTag.seq = ADVFS_W32(TAG_SEQ);
	fe->fragBfTag.num = ADVFS_W32(T_FRAGS);
	fe->fragBfTag.seq = ADVFS_W32(TAG_SEQ);
	fe->state = ADVFS_W16(ADVFS_BFS_ODS_VALID);
	/* The module cannot make frags yet */
	fe->flags = ADVFS_W16(ADVFS_BFS_OD_NOFRAG);
	fe->fsDev = ADVFS_W32(0x4001);
	fe->gid = ADVFS_W32(SET_GID);
	fe->mode = ADVFS_W32(0744);
	memcpy(fe->setName, s->par->name, strlen(s->par->name));
	for (i = 0; i < ADVFS_BFS_CONTEXT_SZ; i += 2U) {
		fe->fsContext[i] = ADVFS_W32(ctx[i / 2U]);
		fe->fsContext[i + 1U] = ADVFS_W32(TAG_SEQ);
	}
	for (i = 0; i < ADVFS_BFS_FRAG_MAX; i++)
		fe->fragGrps[i].firstFreeGrp = fe->fragGrps[i].lastFreeGrp =
		    NIL;

	q = rec_put(prim, ADVFS_T64_QUOTA_ATTR, sizeof(*q));
	q->quotaStatus = ADVFS_W32(ADVFS_T64_QSTS_USR_MT |
	    ADVFS_T64_QSTS_GRP_MT | ADVFS_T64_QSTS_FS_GRP |
	    ADVFS_T64_QSTS_FS_MT | ADVFS_T64_QSTS_LARGE);
	r = rec_put(second, ADVFS_T64_RSVD17, sizeof(rsvd17));
	for (i = 0; i < 8U; i++) {
		v = ADVFS_W32(rsvd17[i]);
		memcpy(r + i * sizeof(v), &v, sizeof(v));
	}
}

/* An entry at off that takes size bytes.  tag 0: free.  Returns what it needs
 * (was: directory_header and directory_tag) */
static uint32_t
dirent_put(uint8_t *page, uint32_t off, uint32_t size, uint32_t tag,
    const char *name)
{
	const uint32_t len = (uint32_t)strlen(name);
	const uint32_t need = 8U + (len / 4U + 1U) * 4U + sizeof(advfs_tag_t);
	const advfs_tag_t t = { ADVFS_W32(tag), ADVFS_W32(TAG_SEQ) };
	const uint16_t cnt = ADVFS_W16((uint16_t)len);
	const uint16_t sz = ADVFS_W16((uint16_t)(size != 0 ? size : need));

	memcpy(page + off, &t.num, sizeof(t.num));
	memcpy(page + off + 4U, &sz, sizeof(sz));
	memcpy(page + off + 6U, &cnt, sizeof(cnt));
	if (tag != 0) {
		memcpy(page + off + 8U, name, len);
		memcpy(page + off + need - sizeof(t), &t, sizeof(t));
	}
	return need;
}

static int
write_dir(const state_t *s, uint32_t tag)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_dir_block_t end;
	uint32_t off;

	memset(page, 0, sizeof(page));
	off = dirent_put(page, 0, 0, tag, ".");
	off += dirent_put(page, off, 0, T_ROOT, "..");
	if (tag == T_ROOT) {
		off += dirent_put(page, off, 0, T_TAGS, ".tags");
		off += dirent_put(page, off, 0, T_QUSER, "quota.user");
		off += dirent_put(page, off, 0, T_QGROUP, "quota.group");
	}
	(void)dirent_put(page, off, DIR_BLK - off, 0, "");
	for (off = DIR_BLK; off < ADVFS_PGSZ; off += DIR_BLK)
		(void)dirent_put(page, off, DIR_BLK, 0, "");
	memset(&end, 0, sizeof(end));
	end.lastEntry_offset = ADVFS_W32(ADVFS_PGSZ - DIR_BLK);
	end.pageType = ADVFS_W32(ADVFS_DIR_PAGE_SEQ);
	memcpy(page + ADVFS_DIR_BLOCK_OFF, &end, sizeof(end));
	return put_page(s, s->l.file[tag], page, "a directory");
}

/* Root has both directories.  Quota files do not count themselves. */
static int
write_quota(const state_t *s, uint32_t tag)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_t64_dqblk_t dq;

	memset(&dq, 0, sizeof(dq));
	dq.curblocks = ADVFS_W64((uint64_t)(2U * PG_BLKS));
	dq.curinodes = ADVFS_W32(2);
	memset(page, 0, sizeof(page));
	memcpy(page, &dq, sizeof(dq));
	return put_page(s, s->l.file[tag], page, "a quota file");
}

/* The files of the fileset */
static int
write_files(state_t *s, advfs_tdir_pg_t *tags)
{
	const uint32_t set = 1;
	advfs_t64_cl_attr_t *cl;
	advfs_mcell_t *mc, *mc2;
	uint32_t i, *when;

	for (i = T_FRAGS; i < T_END; i++) {
		tag_put(tags, s->cell);
		if (i == T_FRAGS) {
			file_new(s, set, i, 0, 0, NULL);
			continue;
		}
		mc = file_new(s, set, i, s->l.file[i], 1, i == T_ROOT ? &mc2 :
		    NULL);
		switch (i) {
		case T_ROOT:
			cl = rec_put(mc, ADVFS_T64_INHERIT, sizeof(*cl));
			cl->reqServices = ADVFS_W32(SVC_CLASS);
			when = rec_put(mc, ADVFS_T64_FS_TIME,
			    sizeof(*when));
			memcpy(when, &s->par->id.tv_sec, sizeof(*when));
			stat_put(s, mc2, i, S_IFDIR | 0755, 0, 3);
			break;
		case T_TAGS:
			stat_put(s, mc, i, S_IFDIR | 0700, 0, 2);
			break;
		default:
			stat_put(s, mc, i, S_IFREG | 0640, QUOTA_GID, 1);
			break;
		}
		if ((i < T_QUSER ? write_dir(s, i) : write_quota(s, i)) != 0)
			return -1;
	}
	return 0;
}

static int
write_set(state_t *s)
{
	static const uint8_t zeros[ADVFS_PGSZ];
	advfs_mcell_t *prim, *second;
	advfs_bmt_page_t *pg = &s->bmt;
	advfs_bmt_page_t next;
	advfs_tdir_pg_t tags;
	uint32_t *first, i;

	/* Cell 0 of the BMT has the lists of the volume */
	bmt_page_init(pg, 0, ADVFS_BSPG_CELLS);
	pg->bsMCA[0].nextMCId.cell = 0;
	first = rec_put(&pg->bsMCA[0], ADVFS_T64_FREE_LIST, sizeof(*first));
	*first = 0;			/* page 0 has free cells */
	(void)rec_put(&pg->bsMCA[0], ADVFS_T64_DEL_LIST,
	    sizeof(advfs_del_link_t));
	s->cell = 1;

	tags_init(&tags);
	tag_put(&tags, s->cell);
	if (put_page(s, SETDIR_BLK, &tags, "the table of the filesets") != 0)
		return -1;
	prim = file_new(s, root_set, 1, s->l.tagdir, ADVFS_TD_XPND_PGS,
	    &second);
	set_put(s, prim, second);

	tags_init(&tags);
	if (write_files(s, &tags) != 0 ||
	    put_page(s, s->l.tagdir, &tags, "the table of the files") != 0)
		return -1;
	/* Not in use yet, but there can be old data */
	for (i = 1; i < ADVFS_TD_XPND_PGS; i++) {
		if (put_page(s, s->l.tagdir + i * PG_BLKS, zeros,
		    "the table of the files") != 0)
			return -1;
	}

	pg->nextfreeMCId.cell = s->cell & 31U;
	pg->nextFreePg = ADVFS_W32(1);
	pg->freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - s->cell);
	bmt_page_init(&next, 1, ADVFS_BSPG_CELLS);
	next.nextFreePg = NIL;
	return put_page(s, BMT_BLK, pg, "the metadata table") != 0 ||
	    put_page(s, s->l.bmt, &next, "the metadata table") != 0 ? -1 : 0;
}

int
mk_t64_write(const mk_t64_t *par)
{
	state_t s;

	memset(&s, 0, sizeof(s));
	s.par = par;
	layout(par->pgs, par->log_pgs, &s.l);
	/* The log first: there can be an old one in its place */
	return write_log(&s) != 0 || write_sbm(&s) != 0 ||
	    write_set(&s) != 0 || write_rbmt(&s) != 0 ? -1 : 0;
}

void
mk_t64_sb(uint8_t page[ADVFS_PGSZ])
{
	const uint32_t magic = ADVFS_W32(MSFS_MAGIC);

	memset(page, 0, ADVFS_PGSZ);
	memcpy(page + ADVFS_TRU64_MAGIC_OFF % ADVFS_PGSZ, &magic,
	    sizeof(magic));
}
