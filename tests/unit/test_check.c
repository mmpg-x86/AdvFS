/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_check -- repairs do not harm what was not damaged.
 *
 * Put files next to each other into one BMT page, damage one of them, let
 * the checker repair it, and look at the others.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_validate.h"
#include "advfs_check.h"
#include "advfs_jrnl.h"
#include "advfs_props.h"

#ifndef IMAGES_DIR
#define IMAGES_DIR "../images"
#endif

#define FIRST	10U		/* tag of the damaged file */
#define NFILES	8U		/* files, with tags from FIRST on */
#define FAR	(BLK + 100U * NFILES + 100U)	/* free blocks */
#define CHAIN	NFILES		/* first mcell of the chain of FIRST */
#define PAGE	2U		/* BMT page of all of them */
#define ROOT_BLK 416U		/* root directory of a new volume */
#define BLK	2000U		/* page p of file i is at BLK + 100i + 2p */

static advfs_dom_t dom;
static int nfail;

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: line %d: %s\n", __LINE__, #x);		\
		nfail++;						\
	}								\
} while (0)

static void *
rec_add(advfs_mcell_t *mc, uint32_t *off, uint8_t type, size_t sz)
{
	advfs_mcell_rec_t hdr;
	uint8_t *p = mc->bsMR0 + *off;

	memset(&hdr, 0, sizeof(hdr));
	hdr.bCnt = (uint16_t)(sizeof(hdr) + sz);
	hdr.type = type;
	memcpy(p, &hdr, sizeof(hdr));
	*off += (uint32_t)(sizeof(hdr) + sz + 3U) & ~3U;
	return p + sizeof(hdr);
}

static void
extent(advfs_extent_t *x, uint32_t file, uint32_t page, uint32_t npages)
{
	x->bfPage = ADVFS_W32(page);
	x->vdBlk = ADVFS_W32(page < npages ? BLK + 100U * file + 2U * page :
	    ADVFS_XTNT_TERM);
}

/* The files.  The first one has 40 pages, all others one. */
static void
fill(void)
{
	advfs_bmt_page_t pg;
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_fs_stat_t *st;
	advfs_mcell_t *mc;
	uint32_t i, k, p, off, n;

	advfs_dom_discard(&dom);
	advfs_dom_load(&dom);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	for (i = 0; i < NFILES; i++) {
		n = i == 0 ? 40U : 1U;
		mc = &pg.bsMCA[i];
		memset(mc, 0, sizeof(*mc));
		mc->tag.num = ADVFS_W32(FIRST + i);
		mc->tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
		off = 0;
		xr = rec_add(mc, &off, ADVFS_BSR_XTNTS, sizeof(*xr));
		xr->blksPerPage = ADVFS_W32(ADVFS_PGSZ_IN_BLKS);
		xr->firstXtnt.mcellCnt = ADVFS_W16(i == 0 ? 3 : 1);
		xr->firstXtnt.xCnt = ADVFS_W16(2);
		extent(&xr->firstXtnt.bsXA[0], i, 0, n);
		extent(&xr->firstXtnt.bsXA[1], i, 1, n);
		if (i == 0) {
			xr->chainVdIndex = ADVFS_W32(1);
			xr->chainMCId.page = PAGE;
			xr->chainMCId.cell = CHAIN;
		}
		st = rec_add(mc, &off, ADVFS_BMTR_FS_STAT, sizeof(*st));
		st->advfs_st_mode = ADVFS_W32(S_IFREG | 0644U);
		st->advfs_st_nlink = ADVFS_W32(1);
		st->advfs_st_size = (int64_t)ADVFS_W64(n * ADVFS_PGSZ);

		memset(&rec, 0, sizeof(rec));
		rec.u.inuse.seqNo = ADVFS_W16(ADVFS_TD_IN_USE | 1U);
		rec.u.inuse.vdIndex = ADVFS_W16(1);
		rec.u.inuse.bfMCId.page = PAGE;
		rec.u.inuse.bfMCId.cell = i & 0x1fU;
		CHECK(advfs_tag_write(&dom, FIRST + i, &rec) == ADVFS_E_OK);
		for (p = 0; p < n; p++)
			CHECK(advfs_sbm_modify(&dom, 1, BLK + 100U * i +
			    2U * p, 1, true) == ADVFS_E_OK);
	}
	/* Pages 2 to 33 and 34 to 40 of the first file */
	for (k = 0; k < 2; k++) {
		mc = &pg.bsMCA[CHAIN + k];
		memset(mc, 0, sizeof(*mc));
		mc->tag = pg.bsMCA[0].tag;
		if (k == 0) {
			mc->nextVdIndex = ADVFS_W16(1);
			mc->nextMCId.page = PAGE;
			mc->nextMCId.cell = CHAIN + 1U;
		}
		off = 0;
		xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
		xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
		n = k == 0 ? ADVFS_BMT_XTRA_XTNTS : 7U;
		xx->xCnt = ADVFS_W16((uint16_t)n);
		for (p = 0; p < n; p++)
			extent(&xx->bsXA[p], 0, 2U + 32U * k + p, 40);
	}
	/* The mcells in use come out of the free list */
	pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - CHAIN - 2U);
	pg.nextfreeMCId.page = PAGE;
	pg.nextfreeMCId.cell = CHAIN + 2U;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(advfs_tag_relink(&dom, false) == ADVFS_E_OK);
}

static advfs_check_res_t
check(bool safe, bool all)
{
	advfs_check_opt_t opt = { stdout, safe, all, false, false, NULL,
	    NULL, false };
	advfs_check_res_t res;

	advfs_check(&dom, &opt, &res);
	return res;
}

/* The files behind the first one are complete, and it has npages pages */
static void
others(uint32_t npages)
{
	advfs_check_res_t res = check(false, false);
	advfs_file_t f;
	uint32_t i, vd, blk;

	CHECK(res.nerr == 0 && res.nleak == 0);
	for (i = 0; i < NFILES; i++) {
		if (advfs_file_open(&dom, FIRST + i, &f) != ADVFS_E_OK) {
			CHECK(!"file is gone");
			continue;
		}
		CHECK(f.map.npages == (i == 0 ? npages : 1U));
		CHECK(advfs_map_find(&f.map, 0, &vd, &blk) &&
		    blk == BLK + 100U * i);
		CHECK(f.attr.mode == (S_IFREG | 0644U));
		advfs_file_close(&f);
	}
}

static advfs_xtra_xt_t *
chain_rec(advfs_bmt_page_t *pg, uint32_t k)
{
	return advfs_rec_find(&pg->bsMCA[CHAIN + k], ADVFS_BSR_XTRA_XTNTS,
	    sizeof(advfs_xtra_xt_t), NULL);
}

static void
jrnl_add(advfs_jrnl_t *j, uint32_t agent, void *data, size_t len)
{
	advfs_jrec_t *r = &j->rec[j->nrec];
	advfs_jtxn_t *t = &j->txn[j->ntxn++];

	/* Each record is a transaction, with a commit record behind it */
	memset(r, 0, sizeof(*r));
	r->lsn = 2U * j->nrec + 1U;
	r->agent = agent;
	r->redo = true;
	r->len = (uint32_t)len;
	r->data = data;
	memset(t, 0, sizeof(*t));
	t->id = j->ntxn;
	t->commit_lsn = r->lsn + 1U;
	t->first = j->nrec++;
	t->nrec = 1;
	t->committed = true;
	j->highest = t->commit_lsn;
}

static void
name_rec(struct ftx_dir_rec *d, uint32_t dir, uint32_t page)
{
	memset(d, 0, sizeof(*d));
	d->version = ADVFS_W32(2);
	d->dir_tag = ADVFS_W32(dir);
	d->page_idx = ADVFS_W32(page);
	d->namecount = ADVFS_W16(4);
	d->entry_size = ADVFS_W16((uint16_t)(ADVFS_DIR_ENTRY_TAG_OFF(4) + 8U));
	d->child_tag = ADVFS_W32(FIRST);
	d->child_seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
	memcpy(d->name, "late", 4);
	d->slot_size = ADVFS_W32(ADVFS_DIR_USABLE_SZ);
}

static int
bad_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	(void)ctx;
	(void)off;
	(void)buf;
	(void)len;
	return ADVFS_E_IO;
}

/* A journal of 4 pages, which a new volume does not have */
static void
make_log(void)
{
	advfs_bmt_page_t rbmt;
	advfs_extent_rec_t *xr;

	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &rbmt) ==
	    ADVFS_E_OK);
	xr = advfs_rec_find(&rbmt.bsMCA[ADVFS_RSV_LOG], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.xCnt = ADVFS_W16(2);
	xr->firstXtnt.bsXA[0].bfPage = 0;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(4000);
	xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(4);
	xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &rbmt) ==
	    ADVFS_E_OK);
	advfs_dom_load(&dom);
}

/*
 * A name is put into page 1 of a directory whose map on disk lacks that page:
 * the record of the map comes later.  And a name is put into a directory that
 * is deleted later, and whose tag is that of another directory at the end.
 */
static void
replay_names(void)
{
	advfs_jrec_t recs[8];
	advfs_jtxn_t txns[8];
	struct ftx_dir_rec grown, old;
	struct ftx_xtnt_rec x;
	struct ftx_tag_rec gone, again;
	uint8_t page[ADVFS_PGSZ], before[ADVFS_PGSZ];
	uint32_t i, vd = 1, blk = 0, v32;
	advfs_replay_t res;
	advfs_io_ops_t io;
	advfs_bmt_page_t pg;
	advfs_fs_stat_t *st;
	advfs_jrnl_t j;
	advfs_file_t f;

	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	for (i = 1; i <= 2; i++) {
		st = advfs_rec_find(&pg.bsMCA[i], ADVFS_BMTR_FS_STAT,
		    sizeof(*st), NULL);
		CHECK(st != NULL);
		if (st != NULL)
			st->advfs_st_mode = ADVFS_W32(S_IFDIR | 0755U);
	}
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);

	memset(&j, 0, sizeof(j));
	j.rec = recs;
	j.txn = txns;
	name_rec(&grown, FIRST + 1U, 1);
	name_rec(&old, FIRST + 2U, 0);
	memset(&x, 0, sizeof(x));
	x.version = ADVFS_W32(1);
	x.tag_num = ADVFS_W32(FIRST + 1U);
	x.new_xcnt = ADVFS_W16(2);
	extent(&x.new_xt[0], 1, 0, 2);
	extent(&x.new_xt[1], 1, 2, 2);
	memset(&gone, 0, sizeof(gone));
	gone.version = ADVFS_W32(1);
	gone.slot = ADVFS_W32(FIRST + 2U);
	again = gone;
	CHECK(advfs_tag_read(&dom, FIRST + 2U, &again.new_val) == ADVFS_E_OK);

	jrnl_add(&j, FTA_FS_INSERT_V1, &grown, sizeof(grown));
	jrnl_add(&j, FTA_FS_INSERT_V1, &old, sizeof(old));
	jrnl_add(&j, FTA_BS_XTNT_UPD_REC_V1, &x, sizeof(x));
	jrnl_add(&j, FTA_BS_TAG_WRITE_V1, &gone, sizeof(gone));
	jrnl_add(&j, FTA_BS_TAG_WRITE_V1, &again, sizeof(again));

	CHECK(advfs_dom_read(&dom, 1, BLK + 200U, before) == ADVFS_E_OK);
	CHECK(advfs_jrnl_replay(&dom, &j, j.highest, &res, stdout) ==
	    ADVFS_E_OK);
	CHECK(res.ntxn == 5 && res.nrec == 4 && res.nfail == 0);

	CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
	CHECK(advfs_map_find(&f.map, 1, &vd, &blk));
	CHECK(advfs_dom_read(&dom, vd, blk, page) == ADVFS_E_OK);
	advfs_file_close(&f);
	memcpy(&v32, page, 4);
	CHECK(ADVFS_R32(v32) == FIRST && memcmp(page + 8, "late", 4) == 0);
	CHECK(advfs_dom_read(&dom, 1, BLK + 200U, page) == ADVFS_E_OK);
	CHECK(memcmp(page, before, sizeof(page)) == 0);

	/* Up to the record of the map both directories get their names */
	fill();
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(advfs_jrnl_replay(&dom, &j, 6, &res, NULL) == ADVFS_E_OK);
	CHECK(res.ntxn == 3 && res.nrec == 3 && res.nfail == 0);
	CHECK(advfs_dom_read(&dom, 1, BLK + 200U, page) == ADVFS_E_OK);
	CHECK(memcmp(page + 8, "late", 4) == 0);

	/* A record that cannot free the tag does not hide the name */
	fill();
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	gone.version = ADVFS_W32(2);
	CHECK(advfs_jrnl_replay(&dom, &j, j.highest, &res, NULL) ==
	    ADVFS_E_OK);
	CHECK(res.nrec == 4 && res.nfail == 1 && res.err == 0);
	CHECK(advfs_dom_read(&dom, 1, BLK + 200U, page) == ADVFS_E_OK);
	CHECK(memcmp(page + 8, "late", 4) == 0);

	/* A read error is not the fault of the journal */
	fill();
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	io = dom.vol[0].io;
	dom.vol[0].io.read = bad_read;
	CHECK(advfs_jrnl_apply(&dom, &recs[1], false) == ADVFS_E_IO);
	CHECK(advfs_jrnl_replay(&dom, &j, 4, &res, NULL) == ADVFS_E_IO);
	CHECK(res.err == ADVFS_E_IO);
	dom.vol[0].io = io;
}

/* Give the second file an attribute, in an mcell of its own */
static void
fill_prop(void)
{
	advfs_bmt_page_t pg;
	advfs_mcell_t *mc;
	advfs_pl_head_t *h;
	uint32_t off = 0;

	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	mc = &pg.bsMCA[CHAIN + 2U];
	memset(mc, 0, sizeof(*mc));
	mc->tag = pg.bsMCA[1].tag;
	h = rec_add(mc, &off, ADVFS_BSR_PROPLIST_HEAD, sizeof(*h) + 16U);
	h->namelen = ADVFS_W32(7);
	h->valuelen = ADVFS_W32(5);
	memcpy(h + 1, "user.a", 7);
	memcpy((uint8_t *)(h + 1) + 8, "value", 5);
	pg.bsMCA[1].nextVdIndex = ADVFS_W16(1);
	pg.bsMCA[1].nextMCId.page = PAGE;
	pg.bsMCA[1].nextMCId.cell = CHAIN + 2U;
	pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - CHAIN - 3U);
	pg.nextfreeMCId.cell = CHAIN + 3U;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
}

/* Make the attribute from fill_prop so long that it needs two mcells */
static void
long_prop(advfs_bmt_page_t *pg, bool tiny)
{
	advfs_mcell_t *mc = &pg->bsMCA[CHAIN + 2U];
	advfs_pl_head_t *h;
	advfs_pl_data_t *d;
	uint32_t off = 0;

	memset(mc->bsMR0, 0, sizeof(mc->bsMR0));
	h = rec_add(mc, &off, ADVFS_BSR_PROPLIST_HEAD, ADVFS_PL_REC);
	memset(h + 1, 'v', ADVFS_PL_REC - sizeof(*h));
	h->pl_num = ADVFS_W32(3);
	h->namelen = ADVFS_W32(7);
	h->valuelen = ADVFS_W32(300);
	memcpy(h + 1, "user.a", 7);
	mc->nextVdIndex = ADVFS_W16(1);
	mc->nextMCId.page = PAGE;
	mc->nextMCId.cell = CHAIN + 3U;

	mc = &pg->bsMCA[CHAIN + 3U];
	memset(mc, 0, sizeof(*mc));
	mc->tag = pg->bsMCA[1].tag;
	off = 0;
	if (tiny)
		(void)rec_add(mc, &off, ADVFS_BSR_PROPLIST_HEAD, 0);
	d = rec_add(mc, &off, ADVFS_BSR_PROPLIST_DATA, ADVFS_PL_REC);
	memset(d, 'v', ADVFS_PL_REC);
	d->pl_num = ADVFS_W32(3);
	d->pl_seg = 0;
	pg->freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - CHAIN - 4U);
	pg->nextfreeMCId.cell = CHAIN + 4U;
}

/* The second file still has all it had, and nprop attributes */
static void
has_prop(uint32_t nprop)
{
	advfs_props_t p;
	advfs_file_t f;

	others(40);
	if (advfs_file_open(&dom, FIRST + 1U, &f) != ADVFS_E_OK)
		return;
	CHECK(f.tag.seq == ADVFS_R32(f.mc.tag.seq));
	CHECK(advfs_props_load(&dom, &f, &p) == ADVFS_E_OK);
	CHECK(p.why == NULL && p.nprop == nprop);
	if (p.nprop == 1)
		CHECK(p.prop[0].bad == NULL && p.prop[0].valuelen == 5 &&
		    strcmp(p.prop[0].name, "user.a") == 0 &&
		    memcmp(p.prop[0].value, "value", 5) == 0);
	advfs_props_free(&p);
	advfs_file_close(&f);
}

static void
props(void)
{
	advfs_check_res_t res;
	advfs_bmt_page_t pg;
	advfs_mcell_rec_t hdr;
	advfs_mcell_t *mc;
	advfs_props_t p;
	advfs_file_t f;
	uint64_t flags = ADVFS_W64(ADVFS_PL_DELETED);
	uint32_t i;

	fill_prop();
	res = check(true, true);
	CHECK(res.nerr == 0 && res.nleft == 0);
	has_prop(1);

	printf("== a wrong sequence in the primary mcell\n");
	fill_prop();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	pg.bsMCA[1].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 77U);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	res = check(true, true);
	CHECK(res.nerr > 0 && res.nleft == 0);
	has_prop(1);

	printf("== a wrong sequence in all mcells of a file\n");
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	pg.bsMCA[0].tag.seq = pg.bsMCA[CHAIN].tag.seq =
	    pg.bsMCA[CHAIN + 1U].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 77U);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	res = check(true, true);
	CHECK(res.nerr > 0 && res.nleft == 0);
	others(40);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	for (i = 0; i < 2; i++)
		CHECK(ADVFS_R32(pg.bsMCA[CHAIN + i].tag.seq) ==
		    (ADVFS_TD_IN_USE | 1U));

	/* Too short to be an entry, in front of the records of the file */
	for (i = 0; i < 2; i++) {
		printf("== a short attribute in the primary mcell%s\n",
		    i ? ", deleted" : "");
		fill_prop();
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		mc = &pg.bsMCA[1];
		memmove(mc->bsMR0 + 12, mc->bsMR0, ADVFS_BSC_R_SZ - 12U);
		memset(mc->bsMR0, 0, 12);
		memset(&hdr, 0, sizeof(hdr));
		hdr.bCnt = 12;
		hdr.type = ADVFS_BSR_PROPLIST_HEAD;
		memcpy(mc->bsMR0, &hdr, sizeof(hdr));
		if (i == 1)
			memcpy(mc->bsMR0 + sizeof(hdr), &flags, sizeof(flags));
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		res = check(true, true);
		CHECK(res.nerr > 0 && res.nleft == 0);
		has_prop(1);
	}

	/*
	 * A long attribute, and in front of its second part an entry that is
	 * too short.  Then both parts from different times.
	 */
	for (i = 0; i < 2; i++) {
		printf("== a long attribute%s\n", i ?
		    " with a part of an older file" :
		    ", its second part behind a short one");
		fill_prop();
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		long_prop(&pg, i == 0);
		if (i == 1)
			pg.bsMCA[CHAIN + 3U].tag.seq =
			    ADVFS_W32(ADVFS_TD_IN_USE | 9U);
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		if (i == 1) {
			/* The primary mcell has the sequence of that part */
			pg.bsMCA[1].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 9U);
			CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE,
			    &pg) == ADVFS_E_OK);
		}
		CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
		CHECK(advfs_props_load(&dom, &f, &p) == ADVFS_E_OK);
		CHECK(p.ncell == (i == 0 ? 3U : 2U));
		advfs_props_free(&p);
		advfs_file_close(&f);
		res = check(true, true);
		CHECK(res.nerr > 0 && res.nleft == 0);
		others(40);
		CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
		CHECK(advfs_props_load(&dom, &f, &p) == ADVFS_E_OK);
		CHECK(p.why == NULL && p.nprop == (i == 0 ? 1U : 0U));
		if (p.nprop == 1)
			CHECK(p.prop[0].bad == NULL &&
			    p.prop[0].valuelen == 300 &&
			    p.prop[0].value[299] == 'v');
		advfs_props_free(&p);
		advfs_file_close(&f);
	}

	printf("== an attribute in an mcell without a sequence\n");
	fill_prop();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	pg.bsMCA[CHAIN + 2U].tag.seq = 0;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	res = check(true, true);
	CHECK(res.nerr > 0 && res.nleft == 0);
	has_prop(0);

	printf("== a list of attributes that goes on on volume 0\n");
	fill_prop();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	pg.bsMCA[1].nextVdIndex = 0;
	pg.bsMCA[1].nextMCId.page = 0;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
	CHECK(advfs_props_load(&dom, &f, &p) == ADVFS_E_OK);
	CHECK(p.ncell == 1 && p.why != NULL &&
	    strcmp(p.why, "continues outside of the BMT") == 0);
	advfs_props_free(&p);
	advfs_file_close(&f);
	res = check(true, true);
	CHECK(res.nerr > 0 && res.nleft == 0);
	has_prop(0);
}

/* The name of a file in the root directory, behind the last one */
static void
root_name(const char *name, uint32_t tag)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_dirent_t de;
	uint32_t off = 0, len = (uint32_t)strlen(name), toff, v32, rest;
	uint16_t v16;

	CHECK(advfs_dom_read(&dom, 1, ROOT_BLK, page) == ADVFS_E_OK);
	while (advfs_dirent_decode(page, off, &de) == 1)
		off += de.size;
	rest = de.size;
	toff = (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(len);
	v32 = ADVFS_W32(tag);
	memcpy(page + off, &v32, 4);
	memcpy(page + off + toff, &v32, 4);
	v16 = ADVFS_W16((uint16_t)(toff + 8U));
	memcpy(page + off + 4, &v16, 2);
	v16 = ADVFS_W16((uint16_t)len);
	memcpy(page + off + 6, &v16, 2);
	memcpy(page + off + 8, name, len);
	v32 = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
	memcpy(page + off + toff + 4, &v32, 4);
	off += toff + 8U;
	memset(page + off, 0, 8);
	v16 = ADVFS_W16((uint16_t)(rest - toff - 8U));
	memcpy(page + off + 4, &v16, 2);
	CHECK(advfs_dom_write(&dom, 1, ROOT_BLK, page) == ADVFS_E_OK);
}

/* The second page of the tag directory comes from here */
#define FAR_TAG	(ADVFS_TD_TAGS_PG + 5U)

static struct {
	int		(*read)(void *, uint64_t, void *, size_t);
	uint64_t	  off;
	advfs_tdir_pg_t	  td;
	bool		  fail;
} second;

static int
second_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	if (off != second.off)
		return second.read(ctx, off, buf, len);
	if (second.fail || len != sizeof(second.td))
		return ADVFS_E_IO;
	memcpy(buf, &second.td, sizeof(second.td));
	return 0;
}

/*
 * A file whose tag is on the second page of the tag directory.  That page
 * cannot be read, or the first page says that it is not used.  The file must
 * not lose its mcell, its block and its name.
 */
static void
tag_pages(void)
{
	advfs_check_res_t res;
	advfs_bmt_page_t pg;
	advfs_extent_rec_t *xr;
	advfs_tag_record_t rec;
	advfs_tdir_pg_t td;
	advfs_sbm_page_t sbm;
	advfs_file_t f;
	uint32_t i, s, blk = BLK + 100U * (NFILES - 1U), num;

	second.read = dom.vol[0].io.read;
	for (i = 0; i < 2; i++) {
		second.fail = false;
		fill();
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		pg.bsMCA[NFILES - 1U].tag.num = ADVFS_W32(FAR_TAG);
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		memset(&second.td, 0, sizeof(second.td));
		second.td.tpPgHdr.currPage = ADVFS_W32(1);
		second.td.tpPgHdr.nextFreeMap = ADVFS_W16(1);
		second.td.tpPgHdr.numAllocTMaps = ADVFS_W16(1);
		for (s = 1; s < ADVFS_TD_TAGS_PG; s++)
			second.td.tMapA[s].u.free_slot.nextFreeMap = ADVFS_W32(
			    s + 1U == ADVFS_TD_TAGS_PG ? 0 :
			    s == 4 ? 6U : s + 1U);
		CHECK(advfs_tag_read(&dom, FIRST + NFILES - 1U, &rec) ==
		    ADVFS_E_OK);
		second.td.tMapA[5] = rec;
		memset(&rec, 0, sizeof(rec));
		CHECK(advfs_tag_write(&dom, FIRST + NFILES - 1U, &rec) ==
		    ADVFS_E_OK);
		CHECK(advfs_tag_relink(&dom, false) == ADVFS_E_OK);
		root_name("far", FAR_TAG);

		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) ==
		    ADVFS_E_OK);
		xr = advfs_rec_find(&pg.bsMCA[ADVFS_RSV_TAGDIR],
		    ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(2);
		second.off = ((uint64_t)ADVFS_R32(
		    xr->firstXtnt.bsXA[0].vdBlk) + 1U) * ADVFS_PGSZ;
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) ==
		    ADVFS_E_OK);
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_TAGDIR, 0, &td) ==
		    ADVFS_E_OK);
		td.tMapA[0].u.anchor.unInitPg = ADVFS_W32(i == 0 ? 2 : 1);
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_TAGDIR, 0, &td) ==
		    ADVFS_E_OK);

		dom.vol[0].io.read = second_read;
		second.fail = i == 0;
		res = check(true, true);
		if (i == 0)
			CHECK(res.nio > 0);
		else
			CHECK(res.nerr > 0 && res.nleft == 0 && res.nio == 0);
		second.fail = false;
		advfs_dom_load(&dom);
		CHECK(dom.td_pages == 2);
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_TAGDIR, 0, &td) ==
		    ADVFS_E_OK && ADVFS_R32(td.tMapA[0].u.anchor.unInitPg) ==
		    2);
		CHECK(advfs_file_open(&dom, FAR_TAG, &f) == ADVFS_E_OK);
		CHECK(f.map.npages == 1 && f.map.run[0].blk == blk);
		advfs_file_close(&f);
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_SBM, 0, &sbm) ==
		    ADVFS_E_OK && (ADVFS_R32(sbm.map[blk / 32U]) >>
		    (blk % 32U)) & 1U);
		CHECK(advfs_path_lookup(&dom, "/far", &num) == ADVFS_E_OK &&
		    num == FAR_TAG);
		/* Nothing is wrong once the page is back */
		res = check(true, true);
		CHECK(res.nleft == 0 && res.nleak_left == 0);
		advfs_dom_discard(&dom);
		dom.vol[0].io.read = second.read;
	}
}

/* lost+found has the name for a file already, but another file has it */
static void
name_taken(void)
{
	advfs_check_res_t res;
	uint8_t page[ADVFS_PGSZ];
	advfs_dirent_t de;
	advfs_file_t f;
	uint32_t num, off, vd, blk;

	fill();
	res = check(true, false);
	CHECK(advfs_path_lookup(&dom, "/lost+found", &num) == ADVFS_E_OK);
	CHECK(advfs_file_open(&dom, num, &f) == ADVFS_E_OK);
	CHECK(advfs_map_find(&f.map, 0, &vd, &blk));
	advfs_file_close(&f);
	CHECK(advfs_dom_read(&dom, vd, blk, page) == ADVFS_E_OK);
	for (off = 0; off < ADVFS_DIR_USABLE_SZ; off += de.size) {
		if (advfs_dirent_decode(page, off, &de) < 0)
			break;
		if (strcmp(de.name, "#10") == 0)
			page[off + 8U + 2U] = '1';
		else if (strcmp(de.name, "#11") == 0)
			memset(page + off, 0, 4);
	}
	CHECK(advfs_dom_write(&dom, vd, blk, page) == ADVFS_E_OK);
	res = check(true, false);
	CHECK(res.nleak == 1 && res.nleft == 0 && res.nleak_left == 0);
	CHECK(advfs_path_lookup(&dom, "/lost+found/#11", &num) ==
	    ADVFS_E_OK && num == 10);
	CHECK(advfs_path_lookup(&dom, "/lost+found/#11.1", &num) ==
	    ADVFS_E_OK && num == 11);
	others(40);
}

/* The mcells behind that of the fileset are not free */
static void
fileset_chain(void)
{
	advfs_check_res_t res;
	advfs_bmt_page_t pg, first;
	advfs_mcell_t *mc;

	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, 0, &first) ==
	    ADVFS_E_OK);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	mc = &pg.bsMCA[CHAIN + 2U];
	memset(mc, 0, sizeof(*mc));
	mc->tag = first.bsMCA[0].tag;
	first.bsMCA[0].nextVdIndex = ADVFS_W16(1);
	first.bsMCA[0].nextMCId.page = PAGE;
	first.bsMCA[0].nextMCId.cell = CHAIN + 2U;
	pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - CHAIN - 3U);
	pg.nextfreeMCId.cell = CHAIN + 3U;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, 0, &first) ==
	    ADVFS_E_OK);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	res = check(true, true);
	CHECK(res.nerr == 0 && res.nleft == 0 && res.nleak_left == 0);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(ADVFS_R32(pg.bsMCA[CHAIN + 2U].tag.num) == ADVFS_TAG_FILESET);
}

/* Records that would damage what they write to are refused */
static void
bad_records(void)
{
	static const uint32_t slack[] = { 0, 2, 4, 8 };
	struct ftx_dir_rec d;
	struct ftx_vd_add_rec v;
	struct ftx_stat_rec a;
	struct ftx_tag_rec t;
	struct ftx_mcell_rec m;
	advfs_extent_rec_t *xr;
	advfs_domain_root_t dr;
	uint8_t page[ADVFS_PGSZ], good[ADVFS_PGSZ];
	advfs_bmt_page_t pg;
	advfs_fs_stat_t *st;
	advfs_jrec_t r;
	uint32_t i, sz;
	uint16_t v16;

	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	st = advfs_rec_find(&pg.bsMCA[1], ADVFS_BMTR_FS_STAT, sizeof(*st),
	    NULL);
	CHECK(st != NULL);
	if (st == NULL)
		return;
	st->advfs_st_mode = ADVFS_W32(S_IFDIR | 0755U);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	name_rec(&d, FIRST + 1U, 0);
	sz = ADVFS_R16(d.entry_size);
	memset(&r, 0, sizeof(r));
	r.agent = FTA_FS_INSERT_V1;
	r.redo = true;
	r.data = (uint8_t *)&d;
	r.len = sizeof(d);
	for (i = 0; i < 4; i++) {
		d.slot_size = ADVFS_W32(sz + slack[i]);
		CHECK(advfs_jrnl_apply(&dom, &r, false) ==
		    (slack[i] == 2 ? ADVFS_E_CORRUPT : ADVFS_E_OK));
		CHECK(advfs_dom_read(&dom, 1, BLK + 100U, page) ==
		    ADVFS_E_OK);
		if (slack[i] == 2)
			continue;
		/* The slack is too small for an entry of its own */
		memcpy(&v16, page + 4, 2);
		CHECK(ADVFS_R16(v16) == sz + slack[i]);
	}

	d.slot_size = ADVFS_W32(sz);
	d.namecount = 0;
	CHECK(advfs_jrnl_apply(&dom, &r, false) == ADVFS_E_CORRUPT);
	d.namecount = ADVFS_W16(4);
	d.name[1] = '/';
	CHECK(advfs_jrnl_apply(&dom, &r, false) == ADVFS_E_CORRUPT);
	d.name[1] = 'a';
	d.child_tag = 0;
	CHECK(advfs_jrnl_apply(&dom, &r, false) == ADVFS_E_CORRUPT);
	d.child_tag = ADVFS_W32(FIRST);
	CHECK(advfs_jrnl_apply(&dom, &r, false) == ADVFS_E_OK);
	/* A map that leads to the tag directory */
	xr = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr != NULL)
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(
		    dom.vol[0].rsv[ADVFS_RSV_TAGDIR].run[0].blk);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(advfs_jrnl_apply(&dom, &r, false) == ADVFS_E_CORRUPT);

	memset(&v, 0, sizeof(v));
	v.version = ADVFS_W32(1);
	v.vd_index = ADVFS_W32(2);
	v.old_vd_count = ADVFS_W32(1);
	v.new_vd_count = ADVFS_W32(2);
	v.saved_member.vdIndex = ADVFS_W32(2);
	v.saved_member.vdBlkCnt = ADVFS_W32(1U << 17);
	v.saved_member.stgCluster = ADVFS_W32(ADVFS_PGSZ_IN_BLKS);
	r.agent = FTA_BS_VD_ADD_V1;
	r.data = (uint8_t *)&v;
	r.len = sizeof(v);
	CHECK(advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, good) == ADVFS_E_OK);
	for (i = 0; i < 3; i++) {
		memcpy(&dr, good, sizeof(dr));
		if (i == 1)
			dr.ods_version = ADVFS_W32(LAST_VALID_FS_VERSION + 1U);
		else if (i == 2)
			dr.rbmt_blk = ADVFS_W32(MSFS_RESERVED_BLKS + 1U);
		memcpy(page, good, sizeof(page));
		memcpy(page, &dr, sizeof(dr));
		CHECK(advfs_dom_write(&dom, 1, MSFS_FAKE_SB_BLK, page) ==
		    ADVFS_E_OK);
		CHECK(advfs_jrnl_apply(&dom, &r, false) ==
		    (i == 0 ? ADVFS_E_OK : ADVFS_E_CORRUPT));
	}
	CHECK(advfs_dom_write(&dom, 1, MSFS_FAKE_SB_BLK, good) == ADVFS_E_OK);
	v.new_vd_count = ADVFS_W32(ADVFS_MAX_VDI + 1U);
	CHECK(advfs_jrnl_apply(&dom, &r, false) == ADVFS_E_CORRUPT);
	v.new_vd_count = ADVFS_W32(2);
	v.saved_member.vdBlkCnt = 0;
	CHECK(advfs_jrnl_apply(&dom, &r, false) == ADVFS_E_CORRUPT);

	memset(&a, 0, sizeof(a));
	a.version = ADVFS_W32(1);
	a.tag_num = ADVFS_W32(FIRST);
	a.new_nlink = ADVFS_W32(1);
	r.agent = FTA_FS_UPDATE_V1;
	r.data = (uint8_t *)&a;
	r.len = sizeof(a);
	CHECK(advfs_jrnl_apply(&dom, &r, false) == ADVFS_E_CORRUPT);
	a.new_mode = ADVFS_W32(S_IFREG | 0644U);
	CHECK(advfs_jrnl_apply(&dom, &r, false) == ADVFS_E_OK);

	memset(&t, 0, sizeof(t));
	t.version = ADVFS_W32(1);
	t.slot = ADVFS_W32(FIRST);
	t.new_val.u.inuse.seqNo = ADVFS_W16(ADVFS_TD_IN_USE | 1U);
	r.agent = FTA_BS_TAG_WRITE_V1;
	r.data = (uint8_t *)&t;
	r.len = sizeof(t);
	CHECK(advfs_jrnl_apply(&dom, &r, false) == ADVFS_E_CORRUPT);

	/* A page of the BMT that is damaged is left alone */
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS + 1U);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	memset(&m, 0, sizeof(m));
	m.version = ADVFS_W32(1);
	m.bmt_page = ADVFS_W32(PAGE);
	r.agent = FTA_BS_BMT_FREE_MCELL_V1;
	r.data = (uint8_t *)&m;
	r.len = sizeof(m);
	CHECK(advfs_jrnl_apply(&dom, &r, false) == ADVFS_E_CORRUPT);
}

static uint64_t bad_off;	/* of the page that cannot be read */
static int (*good_read)(void *ctx, uint64_t off, void *buf, size_t len);

static int
page_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	return off / ADVFS_PGSZ == bad_off / ADVFS_PGSZ ? ADVFS_E_IO :
	    good_read(ctx, off, buf, len);
}

/* A record must not be dropped because of an error or damage elsewhere */
static void
replay_errors(void)
{
	advfs_jrec_t recs[4], r;
	advfs_jtxn_t txns[4];
	struct ftx_dir_rec d;
	struct ftx_sbm_rec b;
	struct ftx_tag_rec t;
	advfs_domain_root_t dr;
	advfs_replay_t res;
	uint8_t sb[ADVFS_PGSZ];
	advfs_bmt_page_t pg, rbmt;
	advfs_extent_rec_t *xr;
	advfs_fs_stat_t *st;
	advfs_jrnl_t j;
	uint32_t vd, blk, tag;

	/* The first file as a directory whose map goes on on another page */
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	st = advfs_rec_find(&pg.bsMCA[0], ADVFS_BMTR_FS_STAT, sizeof(*st),
	    NULL);
	CHECK(xr != NULL && st != NULL);
	if (xr == NULL || st == NULL)
		return;
	xr->chainMCId.page = PAGE + 1U;
	st->advfs_st_mode = ADVFS_W32(S_IFDIR | 0755U);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	name_rec(&d, FIRST, 0);
	memset(&j, 0, sizeof(j));
	j.rec = recs;
	j.txn = txns;
	jrnl_add(&j, FTA_FS_INSERT_V1, &d, sizeof(d));
	good_read = dom.vol[0].io.read;
	dom.vol[0].io.read = page_read;
	CHECK(advfs_map_find(&dom.vol[0].rsv[ADVFS_RSV_BMT], PAGE + 1U, &vd,
	    &blk));
	bad_off = (uint64_t)blk * ADVFS_PGSZ;
	CHECK(advfs_jrnl_replay(&dom, &j, j.highest, &res, NULL) ==
	    ADVFS_E_IO);

	/* Not being able to read the tag directory is not a free tag */
	bad_off = (uint64_t)dom.vol[0].rsv[ADVFS_RSV_TAGDIR].run[0].blk *
	    ADVFS_PGSZ;
	advfs_dom_discard(&dom);
	advfs_dom_load(&dom);
	CHECK(dom.td_pages == 0 && dom.td_err == ADVFS_E_IO);
	CHECK(advfs_jrnl_apply(&dom, &recs[0], false) == ADVFS_E_IO);
	CHECK(advfs_jrnl_replay(&dom, &j, j.highest, &res, NULL) ==
	    ADVFS_E_IO);
	/* Nor is a name missing if its directory cannot be read */
	bad_off = (uint64_t)ROOT_BLK * ADVFS_PGSZ;
	advfs_dom_load(&dom);
	CHECK(dom.td_err == ADVFS_E_OK);
	CHECK(advfs_path_lookup(&dom, "/none", &tag) == ADVFS_E_CORRUPT);
	dom.vol[0].io.read = good_read;
	CHECK(advfs_path_lookup(&dom, "/none", &tag) == ADVFS_E_NOENT);

	/* The same with a damaged map of the tag directory */
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &rbmt) ==
	    ADVFS_E_OK);
	xr = advfs_rec_find(&rbmt.bsMCA[ADVFS_RSV_TAGDIR], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.xCnt = ADVFS_W16(ADVFS_BMT_XTNTS + 1U);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &rbmt) ==
	    ADVFS_E_OK);
	CHECK(advfs_jrnl_replay(&dom, &j, j.highest, &res, NULL) ==
	    ADVFS_E_CORRUPT);
	CHECK(res.nfail == 1 && res.rest);

	/* A volume that was taken out later does not matter, but one that is
	 * missing does */
	fill();
	memset(&b, 0, sizeof(b));
	b.version = ADVFS_W32(1);
	b.vd_index = ADVFS_W32(2);
	b.start_cluster = ADVFS_W32(500);
	b.count = ADVFS_W32(1);
	memset(&j, 0, sizeof(j));
	j.rec = recs;
	j.txn = txns;
	jrnl_add(&j, FTA_BS_SBM_ALLOC_BITS_V1, &b, sizeof(b));
	CHECK(advfs_jrnl_replay(&dom, &j, j.highest, &res, NULL) ==
	    ADVFS_E_OK);
	CHECK(res.nfail == 0);
	CHECK(advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, sb) == ADVFS_E_OK);
	memcpy(&dr, sb, sizeof(dr));
	dr.vd_count = ADVFS_W32(2);
	dr.crc32c = ADVFS_W32(advfs_crc32c(&dr,
	    offsetof(advfs_domain_root_t, crc32c)));
	memcpy(sb, &dr, sizeof(dr));
	CHECK(advfs_dom_write(&dom, 1, MSFS_FAKE_SB_BLK, sb) == ADVFS_E_OK);
	CHECK(advfs_jrnl_replay(&dom, &j, j.highest, &res, NULL) ==
	    ADVFS_E_CORRUPT);
	b.vd_index = 0;
	CHECK(advfs_jrnl_apply(&dom, &recs[0], false) == ADVFS_E_CORRUPT);

	/* An old page of a clean journal that cannot be read does not matter,
	 * but it does if the journal is in use */
	fill();
	make_log();
	memset(&j, 0, sizeof(j));
	j.highest = 7;
	CHECK(advfs_jrnl_clear(&dom, &j) == ADVFS_E_OK);
	bad_off = 4002ULL * ADVFS_PGSZ;
	dom.vol[0].io.read = page_read;
	CHECK(advfs_jrnl_load(&dom, &j, false) == ADVFS_E_OK && j.clean);
	advfs_jrnl_free(&j);
	CHECK(advfs_jrnl_load(&dom, &j, true) == ADVFS_E_IO);
	advfs_jrnl_free(&j);
	memset(sb, 0, sizeof(sb));
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_LOG, 0, sb) == ADVFS_E_OK);
	CHECK(advfs_jrnl_load(&dom, &j, false) == ADVFS_E_IO);
	advfs_jrnl_free(&j);
	dom.vol[0].io.read = good_read;

	/* The page of a new tag that is undone was not there before */
	fill();
	memset(&t, 0, sizeof(t));
	t.version = ADVFS_W32(1);
	t.slot = ADVFS_W32(100U * ADVFS_TD_TAGS_PG + 5U);
	memset(&r, 0, sizeof(r));
	r.agent = FTA_BS_TAG_WRITE_V1;
	r.data = (uint8_t *)&t;
	r.len = sizeof(t);
	CHECK(advfs_jrnl_apply(&dom, &r, true) == ADVFS_E_OK);
	CHECK(advfs_jrnl_apply(&dom, &r, false) != ADVFS_E_OK);
}

/* A file whose attributes are all lost was not deleted: it has data */
static void
attr_lost(void)
{
	advfs_check_res_t res;
	advfs_bmt_page_t pg;
	advfs_fs_stat_t *st;
	advfs_file_t f;
	uint32_t i;

	for (i = 0; i < 2; i++) {
		fill();
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		st = advfs_rec_find(&pg.bsMCA[1], ADVFS_BMTR_FS_STAT,
		    sizeof(*st), NULL);
		CHECK(st != NULL);
		if (st == NULL)
			return;
		memset(st, 0, sizeof(*st));
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		res = check(true, i == 1);
		CHECK((res.nleft == 0) == (i == 1));
		CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
		CHECK(f.map.nblks == 1 && f.attr.nlink == 1);
		advfs_file_close(&f);
	}
}

/* The header of the attributes is damaged, or that of the map in front of it */
static void
attr_header(void)
{
	static const struct {
		uint32_t type, size, map;
		bool sure;
	} d[] = {
		{ 247, 100, 78, true },		/* a type that nothing has */
		{ ADVFS_BSR_NIL, 100, 78, true },
		{ ADVFS_BMTR_FS_STAT, 99, 78, true },
		{ ADVFS_BMTR_FS_STAT, 0xff64, 78, true },
		{ ADVFS_BMTR_FS_STAT, 100, 82, true },
		{ 247, 99, 78, false },
	};
	const uint32_t off = 80;
	advfs_check_res_t res;
	advfs_mcell_rec_t hdr;
	advfs_bmt_page_t pg;
	advfs_file_t f;
	advfs_attr_t was;
	uint32_t i, all;
	uint8_t *p;

	for (i = 0; i < 2 * sizeof(d) / sizeof(d[0]); i++) {
		all = i % 2;
		fill();
		CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
		was = f.attr;
		advfs_file_close(&f);
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		p = pg.bsMCA[1].bsMR0;
		memcpy(&hdr, p + off, sizeof(hdr));
		CHECK(hdr.type == ADVFS_BMTR_FS_STAT && hdr.bCnt == 100);
		hdr.type = d[i / 2].type;
		hdr.bCnt = d[i / 2].size & 0xffffU;
		memcpy(p + off, &hdr, sizeof(hdr));
		memcpy(&hdr, p, sizeof(hdr));
		CHECK(hdr.bCnt == 78);
		hdr.bCnt = d[i / 2].map & 0xffffU;
		memcpy(p, &hdr, sizeof(hdr));
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		CHECK(check(false, false).nleft > 0);
		res = check(true, all == 1);
		CHECK((res.nleft == 0) == (all == 1 || d[i / 2].sure));
		CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
		CHECK(f.has_attr == (all == 1 || d[i / 2].sure));
		/* It gets a name in lost+found, so its directory changes */
		f.attr.dir = was.dir;
		CHECK(!f.has_attr || memcmp(&was, &f.attr, sizeof(was)) == 0);
		advfs_file_close(&f);
		if (res.nleft == 0)
			CHECK(check(false, false).nerr == 0);
	}

	/* Nothing there, or a record of another kind: from an old volume */
	for (i = 0; i < 2; i++) {
		fill();
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		p = pg.bsMCA[1].bsMR0;
		memset(p + off, 0, 100);
		if (i == 1) {
			memset(&hdr, 0, sizeof(hdr));
			hdr.type = ADVFS_BSR_ATTR;
			hdr.bCnt = 60;
			memcpy(p + off, &hdr, sizeof(hdr));
		}
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		CHECK(check(false, false).nerr == 0);
	}
}

/* The header of an extent map is damaged, also of one with more mcells */
static void
map_header(void)
{
	static const struct {
		uint32_t type, size;
	} d[] = { { 9, 78 }, { ADVFS_BSR_NIL, 78 }, { ADVFS_BSR_XTNTS, 70 },
	    { ADVFS_BSR_XTNTS, 0xff4e }, { 0, 0 } };
	advfs_extent_rec_t *xr;
	advfs_mcell_rec_t hdr;
	advfs_bmt_page_t pg;
	advfs_file_t f;
	uint32_t i, k;

	for (i = 0; i < 2 * sizeof(d) / sizeof(d[0]); i++) {
		k = i % 2;		/* the one with 40 pages, or with one */
		fill();
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		memcpy(&hdr, pg.bsMCA[k].bsMR0, sizeof(hdr));
		CHECK(hdr.type == ADVFS_BSR_XTNTS && hdr.bCnt == 78);
		hdr.type = d[i / 2].type & 0xffU;
		hdr.bCnt = d[i / 2].size & 0xffffU;
		memcpy(pg.bsMCA[k].bsMR0, &hdr, sizeof(hdr));
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		/* Once, and that nothing is repaired leaves it as it is */
		CHECK(check(false, false).nerr == 1);
		/* Only -y repairs one with more mcells */
		CHECK((check(true, false).nleft == 0) == (k == 1));
		CHECK(check(true, true).nleft == 0);
		CHECK(advfs_file_open(&dom, FIRST + k, &f) == ADVFS_E_OK);
		CHECK(f.map.err == ADVFS_MAP_OK && f.has_attr);
		CHECK(f.map.nblks == (k == 0 ? 40U : 1U));
		advfs_file_close(&f);
		CHECK(check(false, false).nerr == 0);
	}

	/* Both headers of one file */
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) == ADVFS_E_OK);
	memcpy(&hdr, pg.bsMCA[1].bsMR0, sizeof(hdr));
	hdr.type = 200;
	memcpy(pg.bsMCA[1].bsMR0, &hdr, sizeof(hdr));
	memcpy(&hdr, pg.bsMCA[1].bsMR0 + 80, sizeof(hdr));
	hdr.type = 201;
	memcpy(pg.bsMCA[1].bsMR0 + 80, &hdr, sizeof(hdr));
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(check(true, false).nleft > 0);
	CHECK(check(true, true).nleft == 0);
	others(40);

	/* The safe repairs do not trust a map with a block that is not in use,
	 * or with too few or too many pages */
	for (i = 0; i < 3; i++) {
		fill();
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		xr = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		if (i == 0)
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(ADVFS_R32(
			    xr->firstXtnt.bsXA[0].vdBlk) + 1U);
		else
			xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(i == 1 ? 0 :
			    2);
		memcpy(&hdr, pg.bsMCA[1].bsMR0, sizeof(hdr));
		hdr.type = 9;
		memcpy(pg.bsMCA[1].bsMR0, &hdr, sizeof(hdr));
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		CHECK(check(true, false).nleft > 0);
		CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
		CHECK(f.map.err == ADVFS_MAP_NOREC);
		advfs_file_close(&f);
	}
}

/* A page of a directory that has nothing but "." and ".." */
static void
make_dir_page(uint8_t page[ADVFS_PGSZ], uint32_t tag)
{
	const uint32_t seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
	uint32_t i, off = 0, toff, v32;
	uint16_t v16;

	memset(page, 0, ADVFS_PGSZ);
	for (i = 1; i <= 2; i++) {
		toff = (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(i);
		v32 = ADVFS_W32(i == 1 ? tag : ADVFS_TAG_ROOT);
		memcpy(page + off, &v32, 4);
		memcpy(page + off + toff, &v32, 4);
		memcpy(page + off + toff + 4, &seq, 4);
		v16 = ADVFS_W16((uint16_t)(toff + 8U));
		memcpy(page + off + 4, &v16, 2);
		v16 = ADVFS_W16((uint16_t)i);
		memcpy(page + off + 6, &v16, 2);
		memset(page + off + 8, '.', i);
		off += toff + 8U;
	}
	v16 = ADVFS_W16((uint16_t)(ADVFS_DIR_USABLE_SZ - off));
	memcpy(page + off + 4, &v16, 2);
}

/* What can be behind a damaged header of the attributes of file FIRST + 1, and
 * what may come of it: the safe repairs leave all of these alone */
static void
attr_body(void)
{
	enum { GARB, SUID, SGID, CHR, HUGE_SIZE, SHORT, DIRTYPE, FIFO, HIGH,
	    INO, ATIME, MTIME, CTIME, NOLINK, NBODY };
	const uint32_t off = 80;
	uint8_t want[ADVFS_PGSZ], page[ADVFS_PGSZ];
	advfs_fs_stat_t st;
	advfs_mcell_rec_t hdr;
	advfs_bmt_page_t pg;
	advfs_file_t f;
	uint32_t i, mode, vd, blk;
	uint8_t *p;
	bool keep;

	memset(want, 'w', sizeof(want));
	for (i = 0; i < NBODY; i++) {
		fill();
		CHECK(advfs_dom_write(&dom, 1, BLK + 100U, want) ==
		    ADVFS_E_OK);
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		p = pg.bsMCA[1].bsMR0 + off;
		memcpy(&hdr, p, sizeof(hdr));
		CHECK(hdr.type == ADVFS_BMTR_FS_STAT);
		hdr.type = 247;
		memcpy(p, &hdr, sizeof(hdr));
		memcpy(&st, p + sizeof(hdr), sizeof(st));
		mode = S_IFREG | 0644U;
		st.advfs_st_uid = st.advfs_st_gid = ADVFS_W32(1000);
		switch (i) {
		case GARB: memset(&st, 0xa5, sizeof(st)); break;
		case SUID: mode |= S_ISUID; break;
		case SGID: mode |= S_ISGID; break;
		case CHR: mode = S_IFCHR | 0666U; break;
		case HUGE_SIZE:
			st.advfs_st_size = (int64_t)ADVFS_W64(1ULL << 62);
			break;
		case SHORT: st.advfs_st_size = 0; break;
		case DIRTYPE: mode = S_IFDIR | 0755U; break;
		case FIFO: mode = S_IFIFO | 0666U; break;
		case HIGH: mode |= 0x10000U; break;
		case INO: st.advfs_st_ino.num = ADVFS_W32(FIRST); break;
		case ATIME:
			st.advfs_st_uatime = (int32_t)ADVFS_W32(1000000U);
			break;
		case MTIME:
			st.advfs_st_umtime = (int32_t)ADVFS_W32(1000000U);
			break;
		case CTIME:
			st.advfs_st_uctime = (int32_t)ADVFS_W32(UINT32_MAX);
			break;
		case NOLINK: st.advfs_st_nlink = 0; break;
		}
		if (i != GARB)
			st.advfs_st_mode = ADVFS_W32(mode);
		memcpy(p + sizeof(hdr), &st, sizeof(st));
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);

		CHECK(check(true, false).nleft > 0);
		CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
		CHECK(!f.has_attr);
		advfs_file_close(&f);
		if (i == NOLINK) {
			/* No name, no links: it was deleted, or not.  In
			 * lost+found it has one again. */
			CHECK(check(true, true).nleft == 0);
			continue;
		}

		CHECK(check(true, true).nleft == 0);
		if (advfs_file_open(&dom, FIRST + 1U, &f) != ADVFS_E_OK) {
			CHECK(!"file is gone");
			continue;
		}
		keep = i == SUID || i == SGID || i == SHORT;
		CHECK(f.has_attr && f.attr.mode == (S_IFREG |
		    (keep ? 0644U : 0600U)));
		CHECK(f.attr.uid == (keep ? 1000U : 0) &&
		    f.attr.gid == (keep ? 1000U : 0));
		CHECK(f.attr.size == (i == SHORT ? 0 : ADVFS_PGSZ));
		CHECK(advfs_map_find(&f.map, 0, &vd, &blk) &&
		    blk == BLK + 100U &&
		    advfs_dom_read(&dom, vd, blk, page) == ADVFS_E_OK &&
		    memcmp(page, want, sizeof(page)) == 0);
		advfs_file_close(&f);
		CHECK(check(false, false).nerr == 0);
	}

	/* The new ones say in which directory the file is */
	fill();
	root_name("name", FIRST + 1U);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) == ADVFS_E_OK);
	memset(pg.bsMCA[1].bsMR0 + off, 0xa5, sizeof(hdr) + sizeof(st));
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(check(true, true).nleft == 0);
	CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
	CHECK(f.has_attr && f.attr.mode == (S_IFREG | 0600U));
	CHECK(f.attr.dir.num == ADVFS_TAG_ROOT && f.attr.dir.seq != 0);
	advfs_file_close(&f);
	CHECK(check(false, false).nerr == 0);

	/* A type that other records have does not hide them */
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) == ADVFS_E_OK);
	memcpy(&hdr, pg.bsMCA[1].bsMR0 + off, sizeof(hdr));
	hdr.type = ADVFS_BSR_ATTR;
	memcpy(pg.bsMCA[1].bsMR0 + off, &hdr, sizeof(hdr));
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(check(false, false).nerr > 0);
	CHECK(check(true, false).nleft == 0);
	others(40);

	/* A directory whose attributes say that it is a file */
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) == ADVFS_E_OK);
	memcpy(&hdr, pg.bsMCA[1].bsMR0 + off, sizeof(hdr));
	hdr.type = 247;
	memcpy(pg.bsMCA[1].bsMR0 + off, &hdr, sizeof(hdr));
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	make_dir_page(page, FIRST + 1U);
	CHECK(advfs_dom_write(&dom, 1, BLK + 100U, page) == ADVFS_E_OK);
	CHECK(check(true, false).nleft > 0);
	CHECK(check(true, true).nleft == 0);
	CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
	CHECK(f.has_attr && f.attr.mode == (S_IFDIR | 0700U));
	advfs_file_close(&f);
	CHECK(check(false, false).nerr == 0);

	/* A directory with a damaged "." is still one */
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) == ADVFS_E_OK);
	memcpy(pg.bsMCA[1].bsMR0 + off, &hdr, sizeof(hdr));
	memcpy(&st, pg.bsMCA[1].bsMR0 + off + sizeof(hdr), sizeof(st));
	st.advfs_st_mode = ADVFS_W32(S_IFDIR | 0750U);
	memcpy(pg.bsMCA[1].bsMR0 + off + sizeof(hdr), &st, sizeof(st));
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	page[8] = '!';
	page[0] ^= 1U;
	CHECK(advfs_dom_write(&dom, 1, BLK + 100U, page) == ADVFS_E_OK);
	CHECK(check(true, false).nleft > 0);
	CHECK(check(true, true).nleft == 0);
	CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
	CHECK(f.has_attr && f.attr.mode == (S_IFDIR | 0750U));
	advfs_file_close(&f);
	CHECK(check(false, false).nerr == 0);
}

/*
 * The header of the extent map of file FIRST + 1 is damaged, and its block is
 * one that another file has, or nothing.  Nobody may lose a block to it.
 */
static void
map_over(void)
{
	enum { NAMED, NO_TAG, NO_HEADER, IN_CHAIN, OWN_CHAIN_HDR, LEAKED,
	    XTRA_TYPE, NO_VOLUME, OTHER_SIZE, NOVER };
	uint8_t want[ADVFS_PGSZ], page[ADVFS_PGSZ];
	advfs_extent_rec_t *xr;
	advfs_mcell_rec_t hdr;
	advfs_tag_record_t rec;
	advfs_bmt_page_t pg;
	advfs_file_t f;
	uint32_t i, vd, blk, other, over;

	memset(want, 'o', sizeof(want));
	for (i = 0; i < NOVER; i++) {
		fill();
		/* A block of file FIRST + 2, or the last one of FIRST */
		other = i == IN_CHAIN || i == OWN_CHAIN_HDR ||
		    i == NO_VOLUME ? 0 : 2;
		over = i == LEAKED ? BLK + 101U : i == NO_VOLUME ? BLK + 81U :
		    other == 0 ? BLK + 78U : BLK + 200U;
		CHECK(advfs_dom_write(&dom, 1, over, want) == ADVFS_E_OK);
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		xr = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		if (xr == NULL) {
			CHECK(!"no extents");
			return;
		}
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(over);
		memcpy(&hdr, pg.bsMCA[1].bsMR0, sizeof(hdr));
		hdr.type = i == XTRA_TYPE ? ADVFS_BSR_XTRA_XTNTS : 9;
		memcpy(pg.bsMCA[1].bsMR0, &hdr, sizeof(hdr));
		if (i == NO_VOLUME) {
			/* The last extent of the first chained mcell has two
			 * pages now, and nothing says which volume is next */
			chain_rec(&pg, 0)->xCnt = ADVFS_W16(31);
			chain_rec(&pg, 0)->bsXA[30].vdBlk =
			    ADVFS_W32(BLK + 80U);
			pg.bsMCA[CHAIN].nextVdIndex = 0;
			CHECK(advfs_sbm_modify(&dom, 1, BLK + 80U, 2, true) ==
			    ADVFS_E_OK);
		}
		if (i == OTHER_SIZE)	/* the module does not look at it */
			((advfs_extent_rec_t *)(void *)(pg.bsMCA[2].bsMR0 +
			    sizeof(hdr)))->blksPerPage = ADVFS_W32(17);
		if (i == NO_HEADER)
			memcpy(pg.bsMCA[2].bsMR0, &hdr, sizeof(hdr));
		if (i == OWN_CHAIN_HDR) {
			memcpy(&hdr, pg.bsMCA[CHAIN + 1U].bsMR0, sizeof(hdr));
			hdr.type = 200;
			memcpy(pg.bsMCA[CHAIN + 1U].bsMR0, &hdr, sizeof(hdr));
		}
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		if (i == NO_TAG) {
			memset(&rec, 0, sizeof(rec));
			CHECK(advfs_tag_write(&dom, FIRST + 2U, &rec) ==
			    ADVFS_E_OK);
			CHECK(advfs_tag_relink(&dom, true) == ADVFS_E_OK);
		}
		if (i == LEAKED)
			CHECK(advfs_sbm_modify(&dom, 1, over, 1, true) ==
			    ADVFS_E_OK);

		CHECK(check(true, false).nleft > 0);
		CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
		CHECK(f.map.err == ADVFS_MAP_NOREC);
		advfs_file_close(&f);
		(void)check(true, true);

		/* The first one does not have the block of the other one */
		if (advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK) {
			/* Not even a copy of its contents */
			CHECK((f.map.err == ADVFS_MAP_OK) == (i == LEAKED));
			/* Whose contents these were is not known */
			CHECK(f.attr.mode == (S_IFREG |
			    (i == LEAKED ? 0600U : 0644U)));
			advfs_file_close(&f);
		}
		if (i == LEAKED || i == OWN_CHAIN_HDR || i == NO_VOLUME)
			continue;
		if (advfs_file_open(&dom, FIRST + other, &f) != ADVFS_E_OK) {
			CHECK(!"the other file is gone");
			continue;
		}
		CHECK(f.attr.mode == (S_IFREG | 0644U));
		if (i == NO_HEADER) {
			/* Either can be right, so both stay as they are */
			CHECK(f.map.err == ADVFS_MAP_NOREC);
			advfs_file_close(&f);
			continue;
		}
		CHECK(f.map.npages == (other == 0 ? 40U : 1U));
		CHECK(advfs_map_find(&f.map, f.map.npages - 1U, &vd, &blk) &&
		    blk == over &&
		    advfs_dom_read(&dom, vd, blk, page) == ADVFS_E_OK &&
		    memcmp(page, want, sizeof(page)) == 0);
		advfs_file_close(&f);
		CHECK(check(false, false).nerr == 0);
	}
}

/*
 * The header of an extent map is damaged, and a block of a chained mcell is
 * that of another file.  The rest can be good, so the file is not freed, but it
 * gets no copy of the block either.
 */
static void
chain_over(void)
{
	advfs_mcell_rec_t hdr;
	advfs_bmt_page_t pg;
	advfs_file_t f;

	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) == ADVFS_E_OK);
	memcpy(&hdr, pg.bsMCA[0].bsMR0, sizeof(hdr));
	hdr.type = 9;
	memcpy(pg.bsMCA[0].bsMR0, &hdr, sizeof(hdr));
	chain_rec(&pg, 0)->bsXA[3].vdBlk = ADVFS_W32(BLK + 200U);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(check(true, true).nleft == 1);
	CHECK(advfs_file_open(&dom, FIRST, &f) == ADVFS_E_OK);
	CHECK(f.map.err == ADVFS_MAP_NOREC && f.attr.mode == (S_IFREG | 0644U));
	advfs_file_close(&f);
	CHECK(advfs_file_open(&dom, FIRST + 2U, &f) == ADVFS_E_OK);
	CHECK(f.map.err == ADVFS_MAP_OK && f.map.npages == 1);
	advfs_file_close(&f);
}

/* Entries that all lead to the same blocks do not add up without an end */
static void
endless_map(void)
{
	uint32_t p, pgs = dom.vol[0].pgs;
	advfs_bmt_page_t pg;
	advfs_file_t f;

	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	for (p = 0; p < ADVFS_BMT_XTRA_XTNTS; p++) {
		chain_rec(&pg, 0)->bsXA[p].bfPage = ADVFS_W32(2U + p *
		    (pgs - 1U));
		chain_rec(&pg, 0)->bsXA[p].vdBlk = 0;
	}
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(advfs_file_open(&dom, FIRST, &f) == ADVFS_E_OK);
	CHECK(f.map.err != ADVFS_MAP_OK && f.map.nblks <= pgs);
	advfs_file_close(&f);
	CHECK(check(true, true).nleft == 0);
}

/* Maps that the kernel module takes, and once wrote itself */
static void
odd_maps(void)
{
	advfs_check_res_t res;
	advfs_bmt_page_t pg;
	advfs_extent_rec_t *xr;
	advfs_fs_stat_t *st;
	advfs_file_t f;
	uint32_t vd, blk;

	/* The second file has only its page 5 */
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	xr = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	st = advfs_rec_find(&pg.bsMCA[1], ADVFS_BMTR_FS_STAT, sizeof(*st),
	    NULL);
	CHECK(xr != NULL && st != NULL);
	if (xr == NULL || st == NULL)
		return;
	xr->firstXtnt.bsXA[0].bfPage = ADVFS_W32(5);
	xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(6);
	st->advfs_st_size = (int64_t)ADVFS_W64(6U * ADVFS_PGSZ);
	/* Page 2 of the first file has two entries, the later one counts */
	chain_rec(&pg, 0)->bsXA[1].bfPage = ADVFS_W32(2);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(advfs_sbm_modify(&dom, 1, BLK + 4U, 1, false) == ADVFS_E_OK);
	CHECK(advfs_sbm_modify(&dom, 1, BLK + 7U, 1, true) == ADVFS_E_OK);

	CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
	CHECK(f.map.err == ADVFS_MAP_OK && f.map.npages == 6 &&
	    f.map.nblks == 1);
	CHECK(!advfs_map_find(&f.map, 0, &vd, &blk));
	CHECK(!advfs_map_find(&f.map, 4, &vd, &blk));
	CHECK(advfs_map_find(&f.map, 5, &vd, &blk) && blk == BLK + 100U);
	advfs_file_close(&f);
	CHECK(advfs_file_open(&dom, FIRST, &f) == ADVFS_E_OK);
	CHECK(f.map.err == ADVFS_MAP_OK && f.map.npages == 40);
	CHECK(advfs_map_find(&f.map, 2, &vd, &blk) && blk == BLK + 6U);
	CHECK(advfs_map_find(&f.map, 3, &vd, &blk) && blk == BLK + 7U);
	CHECK(advfs_map_find(&f.map, 4, &vd, &blk) && blk == BLK + 8U);
	advfs_file_close(&f);
	res = check(true, true);
	CHECK(res.nerr == 0 && res.nfixed == res.nleak);
}

/* The metadata of a volume is on it, also if the chain says otherwise */
static void
reserved_volume(void)
{
	advfs_map_t *map = &dom.vol[0].rsv[ADVFS_RSV_BMT];
	advfs_bmt_page_t pg;
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_mcell_t *mc;
	uint32_t off = 0, cell, npages = map->npages;

	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) == ADVFS_E_OK);
	xr = advfs_rec_find(&pg.bsMCA[map->cell[0].cell], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	CHECK(xr != NULL && ADVFS_R16(xr->firstXtnt.xCnt) == 2);
	if (xr == NULL)
		return;
	/* The last entry goes to an mcell of its own */
	cell = pg.nextfreeMCId.cell;
	mc = &pg.bsMCA[cell];
	memset(mc, 0, sizeof(*mc));
	xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
	xx->xCnt = ADVFS_W16(1);
	xx->bsXA[0] = xr->firstXtnt.bsXA[1];
	xr->firstXtnt.xCnt = ADVFS_W16(1);
	xr->chainVdIndex = ADVFS_W32(2);
	xr->chainMCId.page = 0;
	xr->chainMCId.cell = cell & 0x1fU;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) == ADVFS_E_OK);
	advfs_dom_load(&dom);
	map = &dom.vol[0].rsv[ADVFS_RSV_BMT];
	CHECK(map->err == ADVFS_MAP_OK && map->npages == npages &&
	    map->ncell == 2);
}

/* A volume without its attributes is known by the volume table */
static void
no_vol_attr(void)
{
	uint8_t page[ADVFS_PGSZ];
	uint32_t cnt;

	fill();
	cnt = dom.vol[0].vd_blk_cnt;
	memset(page, 0, sizeof(page));
	CHECK(advfs_dom_write(&dom, 1, MSFS_RESERVED_BLKS, page) ==
	    ADVFS_E_OK);
	CHECK(advfs_dom_identify(&dom) == ADVFS_E_OK);
	CHECK(cnt != 0 && dom.vol[0].vd_blk_cnt == cnt);
	CHECK(advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, page) == ADVFS_E_OK);
	((advfs_vol_member_t *)(void *)(page + ADVFS_VOL_MEMBER_TBL_OFF))->
	    vdIndex = ADVFS_W32(3);
	CHECK(advfs_dom_write(&dom, 1, MSFS_FAKE_SB_BLK, page) ==
	    ADVFS_E_OK);
	CHECK(advfs_dom_identify(&dom) == ADVFS_E_OK && dom.vol[0].vd == 3);
	advfs_dom_discard(&dom);
	CHECK(advfs_dom_identify(&dom) == ADVFS_E_OK && dom.vol[0].vd == 1);
}

/* Attributes for another volume, and no superblock.  That can still have a
 * volume table with this size; 0: it has not, and the attributes have none.
 * both: the attributes have this size, too. */
static void
lose_super(uint32_t entry, bool both)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_vol_member_t *vm;
	advfs_bmt_page_t pg;
	advfs_vol_attr_t *va;

	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) == ADVFS_E_OK);
	va = advfs_rec_find(&pg.bsMCA[ADVFS_RBMT_ATTR_CELL], ADVFS_BSR_VD_ATTR,
	    sizeof(*va), NULL);
	CHECK(va != NULL);
	if (va == NULL)
		return;
	va->vdIndex = ADVFS_W16(0xffff);
	if (entry == 0 || both)
		va->vdBlkCnt = ADVFS_W32(entry);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) == ADVFS_E_OK);
	CHECK(advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, page) == ADVFS_E_OK);
	memset(page, 0, sizeof(advfs_domain_root_t));
	vm = (void *)(page + ADVFS_VOL_MEMBER_TBL_OFF);
	if (entry == 0)
		memset(vm, 0, sizeof(*vm));
	else
		vm->vdBlkCnt = ADVFS_W32(entry);
	CHECK(advfs_dom_write(&dom, 1, MSFS_FAKE_SB_BLK, page) == ADVFS_E_OK);
	CHECK(advfs_dom_identify(&dom) == ADVFS_E_OK);
}

/* What the repair of the superblock brings up must not be left to the next
 * run, and must not be another size than the one that was good */
static void
lost_super(void)
{
	advfs_check_res_t res;
	uint32_t cnt, i;

	fill();
	cnt = dom.vol[0].vd_blk_cnt;
	CHECK(cnt > 1);
	for (i = 0; i < 4U; i++) {
		lose_super(i == 0 ? 0 : i == 1U ? cnt : cnt / 2U, i == 3U);
		/* Two damaged places are no answer, also if they agree */
		CHECK(dom.vol[0].vd_blk_cnt == 0);
		res = check(true, true);
		CHECK(!res.fatal && res.nfixed > 1 && res.nleft == 0);
		CHECK(advfs_dom_identify(&dom) == ADVFS_E_OK);
		CHECK(dom.vol[0].vd_blk_cnt == cnt);
		res = check(false, false);
		CHECK(!res.fatal && res.nerr == 0 && res.nleak == 0);
	}
}

/* The rest of a damaged map of the log is not made free */
static void
log_map(void)
{
	advfs_check_res_t res;
	advfs_bmt_page_t pg;
	advfs_mcell_t *mc, was;
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	uint32_t i, off = 0, cell;

	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) == ADVFS_E_OK);
	CHECK(dom.vol[0].rsv[ADVFS_RSV_LOG].ncell == 1);
	i = dom.vol[0].rsv[ADVFS_RSV_LOG].cell[0].cell;
	xr = advfs_rec_find(&pg.bsMCA[i], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL && ADVFS_R32(pg.freeMcellCnt) > 1);
	if (xr == NULL)
		return;
	cell = pg.nextfreeMCId.cell;
	mc = &pg.bsMCA[cell];
	pg.nextfreeMCId = mc->nextMCId;
	pg.freeMcellCnt = ADVFS_W32(ADVFS_R32(pg.freeMcellCnt) - 1U);
	memset(mc, 0, sizeof(*mc));
	mc->tag = pg.bsMCA[i].tag;
	xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
	xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
	xx->xCnt = ADVFS_W16(ADVFS_BMT_XTRA_XTNTS + 1U);
	was = *mc;
	xr->chainVdIndex = ADVFS_W32(1);
	xr->chainMCId.page = 0;
	xr->chainMCId.cell = cell & 0x1fU;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) == ADVFS_E_OK);
	res = check(true, true);
	CHECK(res.nleft > 0);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) == ADVFS_E_OK);
	CHECK(memcmp(&pg.bsMCA[cell], &was, sizeof(was)) == 0);
}

static bool
allocated(uint32_t blk)
{
	advfs_sbm_page_t sbm;
	uint32_t n = blk % ADVFS_SBM_BITS;

	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_SBM, blk / ADVFS_SBM_BITS,
	    &sbm) == ADVFS_E_OK);
	return (ADVFS_R32(sbm.map[n / 32U]) >> (n % 32U)) & 1U;
}

/* The second file has three blocks from blk on, of which another has some, and
 * nfree single blocks are free */
static void
share(uint32_t blk, uint32_t nfree)
{
	advfs_extent_rec_t *xr;
	advfs_fs_stat_t *st;
	advfs_bmt_page_t pg;
	uint32_t b;

	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	xr = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	st = advfs_rec_find(&pg.bsMCA[1], ADVFS_BMTR_FS_STAT, sizeof(*st),
	    NULL);
	CHECK(xr != NULL && st != NULL);
	if (xr == NULL || st == NULL)
		return;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(blk);
	xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(3);
	st->advfs_st_size = (int64_t)ADVFS_W64(3 * ADVFS_PGSZ);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	for (b = 0; b < dom.vol[0].pgs; b++) {
		if (!allocated(b) && (b % 2U == 0 || b < FAR ||
		    b >= FAR + 2U * nfree))
			CHECK(advfs_sbm_modify(&dom, 1, b, 1, true) ==
			    ADVFS_E_OK);
	}
}

static void
shared_blocks(void)
{
	advfs_check_res_t res;
	uint8_t page[ADVFS_PGSZ], now[ADVFS_PGSZ];
	uint32_t nfree, vd, blk;
	advfs_fs_stat_t *st;
	advfs_bmt_page_t pg;
	advfs_file_t f;

	for (nfree = 0; nfree < 2; nfree++) {
		printf("== a shared block, %u blocks are free\n", nfree);
		share(BLK + 1U, nfree);
		res = check(true, true);
		CHECK(res.nerr > 0 && res.nleft == 0 && res.nleak_left == 0);
		CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
		CHECK(f.map.npages == 3 && f.map.nblks == 3);
		CHECK(advfs_map_find(&f.map, 1, &vd, &blk) && blk != BLK + 2U);
		/* In one piece if there is space, or only the shared one */
		CHECK(advfs_map_find(&f.map, 0, &vd, &blk) &&
		    (blk == BLK + 1U) == (nfree == 1));
		advfs_file_close(&f);
	}

	/* Nothing is freed because the map of the first file is not complete */
	printf("== a directory shares a block, no space for a copy\n");
	share(BLK - 1U, 0);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	st = advfs_rec_find(&pg.bsMCA[1], ADVFS_BMTR_FS_STAT, sizeof(*st),
	    NULL);
	CHECK(st != NULL);
	if (st != NULL)
		st->advfs_st_mode = ADVFS_W32(S_IFDIR | 0755U);
	pg.bsMCA[CHAIN].tag.num = 0;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(advfs_dom_read(&dom, 1, BLK, page) == ADVFS_E_OK);
	res = check(true, true);
	CHECK(res.nleft > 0 && res.fatal);
	CHECK(advfs_dom_read(&dom, 1, BLK, now) == ADVFS_E_OK);
	CHECK(memcmp(page, now, sizeof(page)) == 0);

	printf("== blocks of the metadata, no space for a copy\n");
	share(MSFS_RESERVED_BLKS, 0);
	res = check(true, true);
	CHECK(res.nerr > 0 && res.nleft == 0);
	CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
	CHECK(f.map.npages == 3 && f.map.nblks < 3);
	advfs_file_close(&f);
}

/* Ways to lose a file, of which only the reference to it is damaged */
enum lose {
	SLOT_ZERO, SLOTS_ZERO, SLOT_OTHER, SLOT_NOWHERE, CELL_TAG,
	CELL_TAG_OTHER, CHAIN_END, CHAIN_OTHER, CHAIN_NOWHERE, CHAIN_SECOND,
	CHAIN_BOTH, LOSE_END
};

static void
lose(enum lose how)
{
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	uint32_t i;

	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(advfs_tag_read(&dom, FIRST, &rec) == ADVFS_E_OK);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	switch (how) {
	case SLOT_ZERO:
	case SLOTS_ZERO:
		memset(&rec, 0, sizeof(rec));
		for (i = 1; i < NFILES && how == SLOTS_ZERO; i++)
			CHECK(advfs_tag_write(&dom, FIRST + i, &rec) ==
			    ADVFS_E_OK);
		break;
	case SLOT_OTHER:
		rec.u.inuse.bfMCId.cell = 1;
		break;
	case SLOT_NOWHERE:
		rec.u.inuse.bfMCId.page = 0x7ffffffU;
		break;
	case CELL_TAG:
		pg.bsMCA[0].tag.num = ADVFS_W32(0x12345678U);
		break;
	case CELL_TAG_OTHER:
		pg.bsMCA[0].tag.num = ADVFS_W32(FIRST + 1U);
		break;
	case CHAIN_BOTH:
		memset(&pg.bsMCA[CHAIN].nextMCId, 0,
		    sizeof(pg.bsMCA[CHAIN].nextMCId));
		/* FALLTHROUGH */
	case CHAIN_END:
		memset(&xr->chainMCId, 0, sizeof(xr->chainMCId));
		break;
	case CHAIN_OTHER:
		xr->chainMCId.cell = 1;
		break;
	case CHAIN_NOWHERE:
		xr->chainMCId.page = 0x7ffffffU;
		break;
	case CHAIN_SECOND:
		memset(&pg.bsMCA[CHAIN].nextMCId, 0,
		    sizeof(pg.bsMCA[CHAIN].nextMCId));
		break;
	case LOSE_END:
		break;
	}
	CHECK(advfs_tag_write(&dom, FIRST, &rec) == ADVFS_E_OK);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
}

/*
 * The safe repairs free nothing that can still be a file, and with all repairs
 * it is a file again.
 */
static void
lost_files(void)
{
	advfs_tag_record_t rec;
	advfs_check_res_t res;
	advfs_log_pg_t log;
	advfs_bmt_page_t pg, now;
	advfs_extent_rec_t *x, *v;
	advfs_fs_stat_t *st;
	advfs_file_t f;
	uint32_t i;
	int how;

	for (how = 0; how < 2 * LOSE_END; how++) {
		printf("== lost file, case %d %s a name\n", how / 2,
		    how % 2 ? "with" : "without");
		fill();
		if (how % 2) {
			/* The names are in lost+found */
			res = check(true, false);
			CHECK(res.nleft == 0 && res.nleak_left == 0);
		}
		lose((enum lose)(how / 2));
		res = check(false, false);
		CHECK(res.nerr > 0);
		res = check(true, false);
		CHECK(res.nerr > 0);
		/* A name, or the same sequence number, tells enough to repair
		 * the tag */
		CHECK((how % 2 && how / 2 <= SLOTS_ZERO) ||
		    how / 2 == SLOT_OTHER || how / 2 == SLOT_NOWHERE ?
		    res.nunsafe == 0 && res.nleft == 0 :
		    res.nunsafe > 0 && res.nleft > 0);
		res = check(true, true);
		CHECK(res.nleft == 0 && !res.fatal);
		others(40);
	}

	/* The first extent in front of a lost mcell has no known end */
	for (how = 0; how < 7; how++) {
		printf("== lost mcell in a chain, case %d\n", how);
		fill();
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		if (how == 0)
			pg.bsMCA[CHAIN].tag.num = 0;
		else if (how == 1)
			pg.bsMCA[CHAIN].tag.num = ADVFS_W32(FIRST + 1U);
		else if (how == 2)
			chain_rec(&pg, 0)->xCnt = ADVFS_W16(99);
		else if (how == 3)
			memset(pg.bsMCA[CHAIN].bsMR0, 0, ADVFS_BSC_R_SZ);
		if (how >= 5) {
			/* All blocks behind the last extent are those of a file
			 * with a higher tag */
			x = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS,
			    sizeof(*x), NULL);
			v = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS,
			    sizeof(*v), NULL);
			CHECK(x != NULL && v != NULL);
			if (x == NULL || v == NULL)
				return;
			x->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(FAR);
			v->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(FAR + 1U);
			v->firstXtnt.bsXA[1].bfPage = ADVFS_W32(33);
			CHECK(advfs_sbm_modify(&dom, 1, FAR, 34, true) ==
			    ADVFS_E_OK);
		}
		if (how == 5)
			memset(&pg.bsMCA[CHAIN], 0x5a, sizeof(pg.bsMCA[0]));
		if (how == 4 || how == 6) {
			pg.bsMCA[CHAIN].tag.num = 0;
			CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE,
			    &pg) == ADVFS_E_OK);
			lose(CHAIN_END);
			CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE,
			    &pg) == ADVFS_E_OK);
		}
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		res = check(true, true);
		CHECK(advfs_file_open(&dom, FIRST, &f) == ADVFS_E_OK);
		if (how == 1) {
			/* Only its tag is wrong, and the file it names has no
			 * use for it */
			CHECK(res.nleft == 0 && !res.fatal);
			CHECK(f.map.npages == 40U &&
			    f.map.err == ADVFS_MAP_OK);
		} else {
			CHECK(res.nleft > 0 && !res.fatal);
			CHECK(f.map.npages < 34U &&
			    f.map.err != ADVFS_MAP_OK);
		}
		advfs_file_close(&f);
		/* The end of the file is still there */
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &now) ==
		    ADVFS_E_OK);
		CHECK(memcmp(&now.bsMCA[CHAIN + 1U], &pg.bsMCA[CHAIN + 1U],
		    sizeof(advfs_mcell_t)) == 0);
		for (i = 34; i < 40; i++)
			CHECK(allocated(BLK + 2U * i));
	}

	printf("== mcells that a crash left behind a sparse file\n");
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	chain_rec(&pg, 0)->bsXA[ADVFS_BMT_XTRA_XTNTS - 1U].vdBlk =
	    ADVFS_W32(ADVFS_XTNT_TERM);
	memset(&pg.bsMCA[CHAIN].nextMCId, 0,
	    sizeof(pg.bsMCA[CHAIN].nextMCId));
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	/* The file has pages there, says its size: so the reference is lost */
	res = check(true, false);
	CHECK(res.nleft > 0 && res.nunsafe > 0);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &now) ==
	    ADVFS_E_OK);
	CHECK(memcmp(&now.bsMCA[CHAIN + 1U], &pg.bsMCA[CHAIN + 1U],
	    sizeof(advfs_mcell_t)) == 0);
	/* They are behind the size */
	st = advfs_rec_find(&pg.bsMCA[0], ADVFS_BMTR_FS_STAT, sizeof(*st),
	    NULL);
	CHECK(st != NULL);
	if (st != NULL)
		st->advfs_st_size = 0;
	advfs_dom_discard(&dom);
	fill();
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	res = check(false, false);
	CHECK(res.nleak > 0 && res.nunsafe == 0);

	printf("== a deleted file is not lost\n");
	fill();
	(void)check(true, false);
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	st = advfs_rec_find(&pg.bsMCA[0], ADVFS_BMTR_FS_STAT, sizeof(*st),
	    NULL);
	CHECK(st != NULL);
	if (st != NULL)
		st->advfs_st_nlink = 0;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	memset(&rec, 0, sizeof(rec));
	CHECK(advfs_tag_write(&dom, FIRST, &rec) == ADVFS_E_OK);
	CHECK(advfs_tag_relink(&dom, true) == ADVFS_E_OK);
	res = check(true, false);
	CHECK(res.nerr == 0 && res.nleak > 0 && res.nleak_left == 0);

	printf("== two files with one tag\n");
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	pg.bsMCA[2].tag = pg.bsMCA[1].tag;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(advfs_tag_write(&dom, FIRST + 1U, &rec) == ADVFS_E_OK);
	CHECK(advfs_tag_write(&dom, FIRST + 2U, &rec) == ADVFS_E_OK);
	CHECK(advfs_tag_relink(&dom, true) == ADVFS_E_OK);
	res = check(true, false);
	CHECK(res.nleft >= 2);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	for (i = 1; i <= 2; i++)
		CHECK(ADVFS_R32(pg.bsMCA[i].tag.num) == FIRST + 1U);
	res = check(true, true);
	CHECK(res.nleft == 0 && !res.fatal);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	for (i = 1; i <= 2; i++) {
		CHECK(advfs_file_open(&dom, ADVFS_R32(pg.bsMCA[i].tag.num),
		    &f) == ADVFS_E_OK);
		CHECK(f.cell.page == PAGE && f.cell.cell == i &&
		    f.map.npages == 1);
		advfs_file_close(&f);
	}

	printf("== a tag directory that is too short\n");
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	for (i = 1; i <= 2; i++) {
		pg.bsMCA[i].tag.num = ADVFS_W32(100000U + i);
		CHECK(advfs_tag_write(&dom, FIRST + i, &rec) == ADVFS_E_OK);
	}
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	res = check(true, true);
	CHECK(res.fatal);

	printf("== a journal that was not replayed\n");
	fill();
	make_log();
	lose(SLOT_ZERO);
	memset(&log, 0, sizeof(log));
	log.hdr.thisPageLSN.num = ADVFS_W32(0x7fffff00U);
	log.hdr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	log.hdr.pgSafe = ADVFS_W16(ADVFS_LOG_CLEAN);
	log.trlr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++)
		memcpy((uint8_t *)&log + i * ADVFS_BS_BLKSIZE,
		    &log.hdr.thisPageLSN.num, 4);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_LOG, 0, &log) == ADVFS_E_OK);
	i = dom.nchanged;
	res = check(true, true);
	CHECK(res.nfixed == 0 && res.nerr > 0 && dom.nchanged == i);
	CHECK(advfs_file_open(&dom, FIRST, &f) == ADVFS_E_NOENT);
}

int
main(void)
{
	char path[] = IMAGES_DIR "/clean_64m.img";
	char *const paths[] = { path };
	advfs_check_res_t res;
	advfs_bmt_page_t pg;
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_fs_stat_t *st;
	advfs_mcell_t *mc;
	uint8_t page[ADVFS_PGSZ];
	advfs_file_t f;
	uint32_t off, v32;

	if (advfs_dom_open(&dom, paths, 1, ADVFS_DOM_RW) != ADVFS_E_OK) {
		printf("test_check: cannot open %s: run make fixtures\n", path);
		return 1;
	}

	printf("== files without a name\n");
	fill();
	res = check(true, false);
	CHECK(res.nerr == 0 && res.nleft == 0);
	others(40);

	lost_files();
	shared_blocks();

	printf("== an extent map with pages out of order\n");
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	chain_rec(&pg, 1)->bsXA[0].bfPage = ADVFS_W32(5);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	res = check(true, true);
	CHECK(res.nerr > 0 && res.nleft == 0);
	others(33);

	printf("== a chain with a loop\n");
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	pg.bsMCA[CHAIN + 1U].nextVdIndex = ADVFS_W16(1);
	pg.bsMCA[CHAIN + 1U].nextMCId.page = PAGE;
	pg.bsMCA[CHAIN + 1U].nextMCId.cell = CHAIN;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	res = check(true, true);
	CHECK(res.nerr > 0 && res.nleft == 0);
	others(40);

	printf("== a chain that goes back to the primary mcell\n");
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	mc = &pg.bsMCA[0];
	xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	st = advfs_rec_find(mc, ADVFS_BMTR_FS_STAT, sizeof(*st), NULL);
	xr->chainMCId.cell = 0;
	/* Another extent record behind the attributes, with one entry */
	off = (uint32_t)((uint8_t *)st - mc->bsMR0) + (uint32_t)sizeof(*st);
	off = (off + 3U) & ~3U;
	xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS, 12);
	xx->xCnt = ADVFS_W16(1);
	extent(&xx->bsXA[0], 0, 1, 40);		/* page 1 again */
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	res = check(true, true);
	CHECK(res.nerr > 0 && res.nleft == 0);
	others(40);

	printf("== a wrong file type stays without permission to repair it\n");
	fill();
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(advfs_dom_read(&dom, 1, ROOT_BLK, page) ==
	    ADVFS_E_OK);
	/* It starts like a directory, and has a size that -p corrects */
	v32 = ADVFS_W32(FIRST + 1U);
	memcpy(page, &v32, 4);
	memcpy(page + 12, &v32, 4);
	CHECK(advfs_dom_write(&dom, 1, BLK + 100U, page) ==
	    ADVFS_E_OK);
	st = advfs_rec_find(&pg.bsMCA[1], ADVFS_BMTR_FS_STAT, sizeof(*st),
	    NULL);
	st->advfs_st_mode = ADVFS_W32(0644U);
	st->advfs_st_size = (int64_t)ADVFS_W64(5);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	res = check(true, false);
	CHECK(res.nleft > 0);
	CHECK(advfs_file_open(&dom, FIRST + 1U, &f) == ADVFS_E_OK);
	CHECK(f.attr.mode == 0644U);
	CHECK(f.attr.size == ADVFS_PGSZ);
	advfs_file_close(&f);

	printf("== extended attributes\n");
	props();

	printf("== the second page of the tag directory\n");
	tag_pages();

	printf("== a name in lost+found that is taken\n");
	name_taken();

	printf("== mcells behind that of the fileset\n");
	fileset_chain();

	printf("== a file without its attributes\n");
	attr_lost();

	printf("== a damaged header of the attributes\n");
	attr_header();

	printf("== a damaged header of the extent map\n");
	map_header();

	printf("== wrong attributes behind a damaged header\n");
	attr_body();

	printf("== a damaged map with blocks of another file\n");
	map_over();
	chain_over();

	printf("== a map larger than the domain\n");
	endless_map();

	printf("== maps with a hole in front, and with an empty run\n");
	odd_maps();

	printf("== the volume in the chain of a metadata file\n");
	reserved_volume();

	printf("== a volume without attributes\n");
	no_vol_attr();
	lost_super();

	printf("== a damaged map of the journal\n");
	log_map();

	printf("== the journal's names wait for the maps\n");
	replay_names();

	printf("== a replay after errors and without a volume\n");
	replay_errors();

	printf("== damaged records of the journal\n");
	bad_records();

	advfs_dom_discard(&dom);
	advfs_dom_close(&dom);
	printf("test_check: %d failed\n", nfail);
	return nfail != 0;
}
