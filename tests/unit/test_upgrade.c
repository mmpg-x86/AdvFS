/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_upgrade -- what forbids the upgrade of a volume to version 5, the limits
 * in quota files, and the new side of small volumes.
 *
 * All changes are made in memory, on a copy of clean_64m.img.
 */
#include <sys/stat.h>
#include <sys/wait.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_dir.h"
#include "advfs/ods_log.h"
#include "advfs_check.h"
#include "advfs_dom.h"
#include "advfs_io_posix.h"
#include "advfs_jrnl.h"
#include "advfs_upgrade.h"
#include "advfs_vfsquota.h"

#ifndef IMAGES_DIR
#define IMAGES_DIR "../images"
#endif

#define PAGE	2U		/* BMT page for the files */
#define ROOT	416U		/* block of the root directory */
#define BLK	2000U		/* file with tag t has block BLK + t */

#define T_USER	10U		/* tags, in cells 0 to 3 */
#define T_GROUP	11U
#define T_FILE	20U
#define T_LINK	21U
#define NFILES	4U
#define CHAIN	NFILES		/* cell for more of a file */

static const uint32_t tags[NFILES] = { T_USER, T_GROUP, T_FILE, T_LINK };

static char image[] = "/tmp/test_upgrade.XXXXXX";
static char out[16384];
static advfs_dom_t dom;
static int nfail;

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: line %d: %s\n%s\n", __LINE__, #x, out);	\
		nfail++;						\
	}								\
} while (0)

#include "upgrade_build.h"

/* ------------------------------------------------------------------ */
/* Quota files                                                        */
/* ------------------------------------------------------------------ */

/* Blocks of the file: the tree for the ids 0, 2000 and 2001 */
enum { Q_HDR, Q_ROOT, Q_L2, Q_L3, Q_LOW, Q_2000, Q_DATA, Q_NBLK };
#define QBLK	1024U

static uint8_t quota[2][ADVFS_PGSZ];

static void
put32(uint8_t *p, uint32_t v)
{
	v = ADVFS_W32(v);
	memcpy(p, &v, sizeof(v));
}

static void
put64(uint8_t *p, uint64_t v)
{
	v = ADVFS_W64(v);
	memcpy(p, &v, sizeof(v));
}

static uint8_t *
qentry(uint8_t *q, uint32_t version, uint32_t slot)
{
	return q + Q_DATA * QBLK + 16U + (size_t)slot * (version == 0 ? 48U :
	    72U);
}

/* The limits are v to v + 3, the times v + 4 and v + 5 */
static void
put_entry(uint8_t *p, uint32_t version, uint32_t id, uint32_t v)
{
	put32(p, id);
	if (version == 0) {
		put32(p + 4, v);
		put32(p + 8, v + 1U);
		put32(p + 12, 77);	/* files in use */
		put32(p + 16, v + 2U);
		put32(p + 20, v + 3U);
		put64(p + 24, 88);	/* bytes in use */
		put64(p + 32, v + 4U);
		put64(p + 40, v + 5U);
	} else {
		put64(p + 8, v);
		put64(p + 16, v + 1U);
		put64(p + 24, 77);
		put64(p + 32, v + 2U);
		put64(p + 40, v + 3U);
		put64(p + 48, 88);
		put64(p + 56, v + 4U);
		put64(p + 64, v + 5U);
	}
}

static void
link_blk(uint8_t *q, uint32_t blk, uint32_t slot, uint32_t to)
{
	put32(q + (size_t)blk * QBLK + (size_t)slot * 4U, to);
}

static void
make_quota(uint8_t *q, enum advfs_vq_type type, uint32_t version)
{
	memset(q, 0, ADVFS_PGSZ);
	put32(q, type == ADVFS_VQ_USER ? 0xd9c01f11U : 0xd9c01927U);
	put32(q + 4, version);
	put32(q + 8, 604800);
	put32(q + 12, 86400);
	put32(q + 20, Q_NBLK);
	link_blk(q, Q_ROOT, 0, Q_L2);
	link_blk(q, Q_L2, 0, Q_L3);
	link_blk(q, Q_L3, 0, Q_LOW);
	link_blk(q, Q_L3, 2000U >> 8, Q_2000);
	link_blk(q, Q_LOW, 0, Q_DATA);
	link_blk(q, Q_2000, 2000U & 255U, Q_DATA);
	link_blk(q, Q_2000, 2001U & 255U, Q_DATA);
	q[Q_DATA * QBLK + 8U] = 3;
	/* Not in the order of the ids, and with a free one between them.  The
	 * kernel writes a 1 into an empty entry of id 0. */
	put_entry(qentry(q, version, 0), version, 2001, 0);
	put64(qentry(q, version, 0) + (version == 0 ? 32 : 56), 0);
	put64(qentry(q, version, 0) + (version == 0 ? 40 : 64), 0);
	put_entry(qentry(q, version, 1), version, 2000, 100);
	put64(qentry(q, version, 3) + (version == 0 ? 40 : 64), 1);
}

/* ------------------------------------------------------------------ */
/* The volume                                                         */
/* ------------------------------------------------------------------ */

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

static uint32_t
end_of(const advfs_mcell_t *mc)
{
	advfs_mcell_rec_t hdr;
	uint32_t off = 0;

	for (;;) {
		memcpy(&hdr, mc->bsMR0 + off, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL)
			return off;
		off += ((uint32_t)hdr.bCnt + 3U) & ~3U;
	}
}

static void
set_nnames(const char *const names[NFILES], uint32_t n)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_dirent_t de;
	uint32_t off = 0, i, nlen, toff, esz;
	uint16_t v16;

	CHECK(advfs_dom_read(&dom, 1, ROOT, page) == ADVFS_E_OK);
	for (i = 0; i < 2U; i++) {	/* "." and ".." */
		CHECK(advfs_dirent_decode(page, off, &de) == 1);
		off += de.size;
	}
	for (i = 0; i < n; i++) {
		nlen = (uint32_t)strlen(names[i]);
		toff = (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(nlen);
		esz = toff + 8U;
		memset(page + off, 0, esz);
		put32(page + off, tags[i]);
		v16 = ADVFS_W16((uint16_t)esz);
		memcpy(page + off + 4, &v16, 2);
		v16 = ADVFS_W16((uint16_t)nlen);
		memcpy(page + off + 6, &v16, 2);
		memcpy(page + off + 8, names[i], nlen);
		put32(page + off + toff, tags[i]);
		put32(page + off + toff + 4, ADVFS_TD_IN_USE | 1U);
		off += esz;
	}
	memset(page + off, 0, ADVFS_DIR_USABLE_SZ - off);
	v16 = ADVFS_W16((uint16_t)(ADVFS_DIR_USABLE_SZ - off));
	memcpy(page + off + 4, &v16, 2);
	CHECK(advfs_dom_write(&dom, 1, ROOT, page) == ADVFS_E_OK);
}

static void
set_names(const char *const names[NFILES])
{
	set_nnames(names, NFILES);
}

static const char *const good_names[NFILES] = { "aquota.user",
    "aquota.group", "file", "link" };

/* A good volume with four files */
static void
fill(void)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_bmt_page_t pg;
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_fs_stat_t *st;
	advfs_mcell_t *mc;
	uint32_t i, off;

	advfs_dom_discard(&dom);
	advfs_dom_load(&dom);
	make_quota(quota[0], ADVFS_VQ_USER, 1);
	make_quota(quota[1], ADVFS_VQ_GROUP, 0);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	for (i = 0; i < NFILES; i++) {
		mc = &pg.bsMCA[i];
		memset(mc, 0, sizeof(*mc));
		mc->tag.num = ADVFS_W32(tags[i]);
		mc->tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
		off = 0;
		xr = rec_add(mc, &off, ADVFS_BSR_XTNTS, sizeof(*xr));
		xr->blksPerPage = ADVFS_W32(ADVFS_PGSZ_IN_BLKS);
		xr->firstXtnt.mcellCnt = ADVFS_W16(1);
		xr->firstXtnt.xCnt = ADVFS_W16(2);
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK + tags[i]);
		xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(1);
		xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		st = rec_add(mc, &off, ADVFS_BMTR_FS_STAT, sizeof(*st));
		st->advfs_st_ino.num = ADVFS_W32(tags[i]);
		st->advfs_st_ino.seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
		st->advfs_st_mode = ADVFS_W32(tags[i] == T_LINK ?
		    S_IFLNK | 0777U : S_IFREG | 0600U);
		st->advfs_st_nlink = ADVFS_W32(1);
		st->advfs_st_size = (int64_t)ADVFS_W64(tags[i] == T_LINK ? 4U :
		    (uint64_t)ADVFS_PGSZ);

		memset(&rec, 0, sizeof(rec));
		rec.u.inuse.seqNo = ADVFS_W16(ADVFS_TD_IN_USE | 1U);
		rec.u.inuse.vdIndex = ADVFS_W16(1);
		rec.u.inuse.bfMCId.page = PAGE;
		rec.u.inuse.bfMCId.cell = i & 0x1fU;
		CHECK(advfs_tag_write(&dom, tags[i], &rec) == ADVFS_E_OK);
		CHECK(advfs_sbm_modify(&dom, 1, BLK + tags[i], 1, true) ==
		    ADVFS_E_OK);
		memset(page, 0, sizeof(page));
		memcpy(page, "file", 4);
		CHECK(advfs_dom_write(&dom, 1, BLK + tags[i], i < 2U ?
		    quota[i] : page) == ADVFS_E_OK);
	}
	pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - NFILES);
	pg.nextfreeMCId.page = PAGE;
	pg.nextfreeMCId.cell = NFILES;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(advfs_tag_relink(&dom, false) == ADVFS_E_OK);
	set_names(good_names);
}

static int
check(bool verbose)
{
	FILE *fp = tmpfile();
	size_t n;
	int rc;

	if (fp == NULL)
		return -1;
	rc = advfs_upgrade_check(&dom, verbose, fp);
	rewind(fp);
	n = fread(out, 1, sizeof(out) - 1U, fp);
	out[n] = '\0';
	fclose(fp);
	return rc;
}

/* Read a cell of a table, call stmt with it as mc, and write it */
#define IN_CELL(file, page_, cell_, stmt) do {				\
	advfs_bmt_page_t pg_;						\
	advfs_mcell_t *mc;						\
	CHECK(advfs_rsv_read(&dom, 1, file, page_, &pg_) == ADVFS_E_OK);\
	mc = &pg_.bsMCA[cell_];						\
	stmt;								\
	CHECK(advfs_rsv_write(&dom, 1, file, page_, &pg_) == ADVFS_E_OK);\
} while (0)

/* The same for a record of the file with that index */
#define IN_REC(i, type, name, stmt)					\
	IN_CELL(ADVFS_RSV_BMT, PAGE, i, {				\
		type *r = advfs_rec_find(mc, name, sizeof(*r), NULL);	\
		CHECK(r != NULL);					\
		if (r != NULL) { stmt; } })
#define IN_STAT(i, stmt)						\
	IN_REC(i, advfs_fs_stat_t, ADVFS_BMTR_FS_STAT, stmt)

/* The volume must be refused with this text and a way out, and nothing else
 * must be wrong */
#define REFUSED(text) do {						\
	CHECK(check(false) == ADVFS_E_CORRUPT);				\
	CHECK(strstr(out, text) != NULL);				\
	CHECK(strstr(out, "Way out: ") != NULL ||			\
	    strstr(out, "Repair it with") != NULL ||			\
	    strstr(out, "rename ") != NULL);				\
	CHECK(strstr(out, "[ERR]") == NULL);				\
	fill();								\
} while (0)

/* An attribute in the first cell of a file */
static void
add_attr(uint32_t i, const char *name, const void *value, uint32_t len)
{
	const uint32_t nlen = (uint32_t)strlen(name) + 1U;

	IN_CELL(ADVFS_RSV_BMT, PAGE, i, {
		uint32_t off = end_of(mc);
		uint32_t nsz = (nlen + 7U) & ~7U;
		advfs_pl_head_t *h = rec_add(mc, &off,
		    ADVFS_BSR_PROPLIST_HEAD, sizeof(*h) + nsz +
		    ((len + 7U) & ~7U));
		CHECK(off <= ADVFS_BSC_R_SZ);
		h->namelen = ADVFS_W32(nlen);
		h->valuelen = ADVFS_W32(len);
		memcpy(h + 1, name, nlen);
		memcpy((uint8_t *)(h + 1) + nsz, value, len);
	});
}

/* Take the cell CHAIN for more of file i, after what is in its first cell */
static void
take_cell(uint32_t i, bool map)
{
	advfs_bmt_page_t pg;
	advfs_extent_rec_t *xr;
	advfs_mcell_t *mc;

	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	mc = &pg.bsMCA[CHAIN];
	memset(mc, 0, sizeof(*mc));
	mc->tag = pg.bsMCA[i].tag;
	if (map) {
		xr = advfs_rec_find(&pg.bsMCA[i], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		xr->chainVdIndex = ADVFS_W32(1);
		xr->chainMCId.page = PAGE;
		xr->chainMCId.cell = CHAIN;
	} else {
		pg.bsMCA[i].nextVdIndex = ADVFS_W16(1);
		pg.bsMCA[i].nextMCId.page = PAGE;
		pg.bsMCA[i].nextMCId.cell = CHAIN;
	}
	pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - CHAIN - 1U);
	pg.nextfreeMCId.cell = CHAIN + 1U;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
}

/* File 20 gets a second page, and a third one that is in another cell */
static void
long_map(void)
{
	const uint32_t blk = BLK + 100U;

	take_cell(2, true);
	IN_REC(2, advfs_extent_rec_t, ADVFS_BSR_XTNTS, {
		r->firstXtnt.mcellCnt = ADVFS_W16(2);
		r->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(blk);
	});
	IN_STAT(2, r->advfs_st_size = (int64_t)ADVFS_W64(3ULL * ADVFS_PGSZ));
	IN_CELL(ADVFS_RSV_BMT, PAGE, CHAIN, {
		uint32_t off = 0;
		advfs_xtra_xt_t *xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS,
		    sizeof(*xx));
		xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
		xx->xCnt = ADVFS_W16(2);
		xx->bsXA[0].bfPage = ADVFS_W32(2);
		xx->bsXA[0].vdBlk = ADVFS_W32(blk + 2U);
		xx->bsXA[1].bfPage = ADVFS_W32(3);
		xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	});
	CHECK(advfs_sbm_modify(&dom, 1, blk, 1, true) == ADVFS_E_OK);
	CHECK(advfs_sbm_modify(&dom, 1, blk + 2U, 1, true) == ADVFS_E_OK);
}

/* ------------------------------------------------------------------ */

static void
load_quota(enum advfs_vq_type type, advfs_vq_t *q)
{
	const uint32_t tag = type == ADVFS_VQ_USER ? T_USER : T_GROUP;
	advfs_file_t f;

	CHECK(advfs_file_open(&dom, tag, &f) == ADVFS_E_OK);
	CHECK(advfs_vq_load(&dom, &f, type, q) == ADVFS_E_OK);
	advfs_file_close(&f);
}

static void
test_quota(void)
{
	advfs_vq_t q;
	uint32_t t;

	for (t = 0; t < 2U; t++) {
		load_quota((enum advfs_vq_type)t, &q);
		CHECK(q.why == NULL && q.version == 1U - t);
		CHECK(q.kib_grace == 604800U && q.files_grace == 86400U);
		CHECK(q.nids == 3U && q.n == 2U);
		if (q.n == 2U) {
			CHECK(q.e[0].id == 2000U && q.e[1].id == 2001U);
			CHECK(q.e[0].files_hard == 100U);
			CHECK(q.e[0].files_soft == 101U);
			CHECK(q.e[0].kib_hard == 102U);
			CHECK(q.e[0].kib_soft == 103U);
			CHECK(q.e[0].kib_until == 104U);
			CHECK(q.e[0].files_until == 105U);
			CHECK(q.e[1].files_hard == 0 && q.e[1].kib_soft == 3U);
		}
		advfs_vq_free(&q);
	}
	/* 64 bits, and a time without a soft limit */
	put64(qentry(quota[0], 1, 1) + 32, 1ULL << 40);
	put64(qentry(quota[0], 1, 1) + 40, 0);
	CHECK(advfs_dom_write(&dom, 1, BLK + T_USER, quota[0]) == ADVFS_E_OK);
	load_quota(ADVFS_VQ_USER, &q);
	CHECK(q.n == 2U && q.e[0].kib_hard == 1ULL << 40 &&
	    q.e[0].kib_until == 0);
	advfs_vq_free(&q);
	fill();
}

static const struct {
	uint32_t	at, val;
	const char	*why;
} spoiled[] = {
	{ 0,			1, "no format that is known" },
	{ 4,			2, "no format that is known" },
	{ 20,			9, "shorter than its header" },
	{ 20,			1, "shorter than its header" },
	{ 20,			Q_NBLK - 1U, "a block that it does not have" },
	{ Q_ROOT * QBLK + 4U,	Q_NBLK, "a block that it does not have" },
	{ Q_ROOT * QBLK + 4U,	1, "a block that it does not have" },
	{ Q_ROOT * QBLK + 4U,	Q_L3, "in its tree twice" },
	{ Q_L3 * QBLK,		Q_L2, "in its tree twice" },
	{ Q_LOW * QBLK,		Q_L3, "has entries, too" },
	{ Q_L3 * QBLK + 4U,	Q_DATA, "in its tree twice" },
	{ Q_LOW * QBLK + 4U,	Q_DATA, "not where the tree says" },
	{ Q_DATA * QBLK + 16U,	2000, "two entries" },
};

static void
test_spoiled(void)
{
	advfs_vq_t q;
	size_t i;

	for (i = 0; i < sizeof(spoiled) / sizeof(spoiled[0]); i++) {
		put32(quota[0] + spoiled[i].at, spoiled[i].val);
		CHECK(advfs_dom_write(&dom, 1, BLK + T_USER, quota[0]) ==
		    ADVFS_E_OK);
		load_quota(ADVFS_VQ_USER, &q);
		if (q.why == NULL || strstr(q.why, spoiled[i].why) == NULL) {
			printf("FAIL: %s: %s\n", spoiled[i].why,
			    q.why ? q.why : "no error");
			nfail++;
		}
		advfs_vq_free(&q);
		REFUSED("/aquota.user: the limits cannot be read: ");
	}
	IN_STAT(0, r->advfs_st_size = (int64_t)ADVFS_W64(2047ULL));
	REFUSED("it is too short");
	/* Those of groups are not those of users */
	CHECK(advfs_dom_write(&dom, 1, BLK + T_GROUP, quota[0]) == ADVFS_E_OK);
	REFUSED("/aquota.group: the limits cannot be read: ");
}

static void
test_good(void)
{
	CHECK(check(false) == ADVFS_E_OK);
	CHECK(strstr(out, "5 files and directories\n2 of them will get "
	    "another number") != NULL);
	CHECK(strstr(out, "/aquota.user: 2 users have limits, quotas will be "
	    "on for users\n") != NULL);
	CHECK(strstr(out, "/aquota.group: 2 groups have limits") != NULL);
	CHECK(strstr(out, "KiB") == NULL);
	CHECK(check(true) == ADVFS_E_OK);
	CHECK(strstr(out, "/aquota.user: id 2000: KiB 103 soft, 102 hard, "
	    "until 104; files 101 soft, 100 hard, until 105\n") != NULL);

	/* Id 0 has a limit, and nobody else */
	put_entry(qentry(quota[0], 1, 1), 1, 0, 5);
	memset(qentry(quota[0], 1, 3), 0, 72);
	put32(quota[0] + Q_2000 * QBLK + 4U * (2000U & 255U), 0);
	put32(quota[0] + Q_2000 * QBLK + 4U * (2001U & 255U), 0);
	CHECK(advfs_dom_write(&dom, 1, BLK + T_USER, quota[0]) == ADVFS_E_OK);
	CHECK(check(false) == ADVFS_E_OK);
	CHECK(strstr(out, "the limits of id 0 are left out") != NULL);
	CHECK(strstr(out, "/aquota.user: no limits, quotas will be off") !=
	    NULL);
	fill();

	/* What changes, but does not forbid it */
	IN_STAT(2, r->advfs_st_flags = ADVFS_W32(ADVFS_UF_IMMUTABLE |
	    ADVFS_UF_NODUMP));
	IN_STAT(3, r->advfs_st_umtime = (int32_t)ADVFS_W32(1000000U));
	CHECK(check(false) == ADVFS_E_OK);
	CHECK(strstr(out, "file 20: its owner made it immutable") != NULL);
	CHECK(strstr(out, "1 of them have a time with a wrong part") != NULL);
	IN_STAT(2, r->advfs_st_flags = ADVFS_W32(ADVFS_SF_IMMUTABLE));
	CHECK(check(false) == ADVFS_E_OK);
	CHECK(strstr(out, "its owner") == NULL);
	fill();
}

static void
test_files(void)
{
	static const char *const old[NFILES] = { "aquota.user", "aquota.group",
	    "quota.group", "link" };
	static const char *const linked[NFILES] = { "a", "aquota.group",
	    "file", "aquota.user" };

	IN_STAT(2, r->advfs_st_flags = ADVFS_W32(8U));
	REFUSED("file 20: it has flags that are not known here");
	/* The root directory cannot be replaced */
	IN_CELL(ADVFS_RSV_BMT, 0, 1, {
		advfs_fs_stat_t *r = advfs_rec_find(mc, ADVFS_BMTR_FS_STAT,
		    sizeof(*r), NULL);
		CHECK(r != NULL);
		if (r != NULL)
			r->advfs_st_flags = ADVFS_W32(8U);
	});
	CHECK(check(false) == ADVFS_E_CORRUPT);
	CHECK(strstr(out, "Way out: make a new volume") != NULL);
	REFUSED("file 2: it has flags that are not known here");
	IN_STAT(2, r->frag_id = ADVFS_W32(1U));
	REFUSED("file 20: it has a fragment");
	IN_STAT(2, r->_reserved = ADVFS_W32(1U));
	REFUSED("file 20: it has a fragment");
	IN_STAT(3, r->advfs_st_size = (int64_t)ADVFS_W64(4096ULL));
	REFUSED("file 21: the target of this symbolic link is empty or");
	IN_STAT(3, r->advfs_st_size = (int64_t)ADVFS_W64(5ULL));
	REFUSED("file 21: the target of this symbolic link has a zero");
	set_names(old);
	REFUSED("/quota.group: this can have limits in the oldest format");
	set_names(linked);
	REFUSED("/aquota.user: the limits cannot be read: it is not a reg");
}

/* The value of an access list */
static uint32_t
acl(uint8_t *p, const uint16_t *e, uint32_t n)
{
	uint32_t i;

	put32(p, 2);
	for (i = 0; i < n; i++) {
		put32(p + 4U + 8U * i, (uint32_t)e[i] | 6U << 16);
		put32(p + 8U + 8U * i, 1000U + i);
	}
	return 4U + 8U * n;
}

static void
test_attrs(void)
{
	static const uint16_t plain[] = { 1, 4, 32 }, order[] = { 1, 32, 4 };
	static const uint16_t part[] = { 1, 4 }, no_mask[] = { 1, 2, 4, 32 };
	static const uint16_t mask[] = { 1, 2, 4, 16, 32 };
	static const char access[] = "system.posix_acl_access";
	uint8_t v[64];
	uint32_t n;

	add_attr(2, "user.a", "value", 5);
	add_attr(3, "trusted.a", "value", 5);
	CHECK(check(false) == ADVFS_E_OK);
	fill();
	n = acl(v, plain, 3);
	add_attr(2, access, v, n);
	CHECK(check(false) == ADVFS_E_OK);
	fill();
	v[0] = 1;
	add_attr(2, access, v, n);
	REFUSED("\"system.posix_acl_access\" is not a right access list");
	add_attr(2, access, v, acl(v, order, 3));
	REFUSED("is not a right access list");
	add_attr(2, access, v, acl(v, part, 2));
	REFUSED("is not a right access list");
	take_cell(2, false);
	add_attr(CHAIN, "system.posix_acl_default", v, acl(v, plain, 3));
	REFUSED("is only for directories");
	/* In a cell of its own */
	take_cell(2, false);
	add_attr(CHAIN, access, v, acl(v, no_mask, 4));
	REFUSED("is not a right access list");
	take_cell(2, false);
	add_attr(CHAIN, access, v, acl(v, mask, 5));
	CHECK(check(false) == ADVFS_E_OK);
	fill();

	add_attr(2, "DEC_ACL", "value", 5);
	REFUSED("the attribute \"DEC_ACL\" has a name that version 5 has no");
	add_attr(2, "user.", "value", 5);
	REFUSED("the attribute \"user.\" has a name that");
	add_attr(2, "system.other", "value", 5);
	REFUSED("the attribute \"system.other\" has a name that");
	add_attr(2, "user.a", "1", 1);
	add_attr(2, "user.a", "2", 1);
	REFUSED("the attribute \"user.a\" is there twice");
}

static void
test_records(void)
{
	/* An unknown kind, and known ones in the wrong place */
	IN_CELL(ADVFS_RSV_BMT, PAGE, 2, {
		uint32_t off = end_of(mc);
		(void)rec_add(mc, &off, 77, 8);
	});
	REFUSED("file 20: a record that is not known in this place: type 77, "
	    "version 0, 8 bytes");
	IN_CELL(ADVFS_RSV_BMT, PAGE, 2, {
		uint32_t off = end_of(mc);
		(void)rec_add(mc, &off, ADVFS_BSR_ATTR, 8);
	});
	REFUSED("file 20: a record that is not known in this place: type 2,");
	IN_CELL(ADVFS_RSV_BMT, PAGE, 3, mc->bsMR0[3] = 1);
	REFUSED("file 21: a record that is not known in this place: type 1, "
	    "version 1");
	take_cell(2, false);
	IN_CELL(ADVFS_RSV_BMT, PAGE, CHAIN, {
		uint32_t off = 0;
		(void)rec_add(mc, &off, 77, 8);
	});
	REFUSED("file 20: a record that is not known in this place: type 77");
	long_map();
	CHECK(check(false) == ADVFS_E_OK);
	/* The map has only the first of them, and has no place for another */
	IN_CELL(ADVFS_RSV_BMT, PAGE, CHAIN, mc->bsMR0[3] = 1);
	REFUSED("file 20: a record that is not known in this place: type 5, "
	    "version 1");
	IN_CELL(ADVFS_RSV_BMT, 0, 0, {
		uint32_t off = end_of(mc);
		(void)rec_add(mc, &off, 77, 8);
	});
	REFUSED("fileset: a record that is not known in this place: type 77");
	IN_CELL(ADVFS_RSV_RBMT, 0, 1, {
		uint32_t off = end_of(mc);
		(void)rec_add(mc, &off, 77, 8);
	});
	REFUSED("metadata of the volume, cell 0.1: a record that is not known");
	IN_CELL(ADVFS_RSV_RBMT, 0, ADVFS_RBMT_LAST_CELL, {
		uint32_t off = end_of(mc);
		(void)rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS, 8);
	});
	REFUSED("metadata of the volume, cell 0.27: a record that is not");
	IN_REC(2, advfs_extent_rec_t, ADVFS_BSR_XTNTS,
	    r->segmentSize = ADVFS_W32(8));
	REFUSED("file 20: an extent map of a kind that is not known here");
}

static void
fileset(void (*change)(advfs_fileset_entry_t *))
{
	IN_CELL(ADVFS_RSV_BMT, 0, 0, {
		advfs_fileset_entry_t *fe = advfs_rec_find(mc,
		    ADVFS_BSR_BFS_ATTR, sizeof(*fe), NULL);
		CHECK(fe != NULL);
		if (fe != NULL)
			change(fe);
	});
}

static void
has_clone(advfs_fileset_entry_t *fe)
{
	fe->numClones = ADVFS_W32(1);
}

static void
has_frags(advfs_fileset_entry_t *fe)
{
	fe->fragBfTag.num = ADVFS_W32(1);
}

static void
is_deleted(advfs_fileset_entry_t *fe)
{
	fe->state = ADVFS_W16(ADVFS_BFS_ODS_DELETED);
}

static void
test_volume(void)
{
	fileset(has_clone);
	REFUSED("The fileset has clones, or is one.");
	fileset(has_frags);
	REFUSED("The fileset has something that is not known here.");
	fileset(is_deleted);
	REFUSED("The fileset is not in a valid state.");
	IN_CELL(ADVFS_RSV_RBMT, 0, ADVFS_RBMT_ATTR_CELL, {
		advfs_domain_mattr_t *ma = advfs_rec_find(mc,
		    ADVFS_BSR_DMN_MATTR, sizeof(*ma), NULL);
		CHECK(ma != NULL);
		if (ma != NULL)
			ma->delPendingBfSet.num = ADVFS_W32(1);
	});
	REFUSED("A fileset is being deleted");

	/* A leak is enough: a file could be in it */
	CHECK(advfs_sbm_modify(&dom, 1, 3000, 1, true) == ADVFS_E_OK);
	REFUSED("The volume has errors or leaks.");
	dom.tru64 = true;
	CHECK(check(false) == ADVFS_E_CORRUPT);
	CHECK(strstr(out, "A volume of Tru64 UNIX cannot be upgraded.\nWay "
	    "out: make a new volume") != NULL);
	dom.tru64 = false;
}

/* ------------------------------------------------------------------ */
/* The new side                                                       */
/* ------------------------------------------------------------------ */

/* All of the files is in the copy, whatever the volume has */
static void
test_build(void)
{
	static const uint16_t mask[] = { 1, 2, 4, 16, 32 };
	uint8_t v[64];
	uint32_t i;

	CHECK(check(false) == ADVFS_E_OK);
	build_it(image, stdout);
	/* Ends in each half of a page, and with a page behind the end */
	for (i = 0; i <= 2U * ADVFS_PGSZ; i += ADVFS_UPGRADE_BLK / 2U) {
		long_map();
		IN_STAT(2, r->advfs_st_size = (int64_t)ADVFS_W64((uint64_t)i));
		CHECK(check(false) == ADVFS_E_OK);
		build_it(image, stdout);
		fill();
	}
	IN_STAT(2, r->advfs_st_flags = ADVFS_W32(ADVFS_UF_IMMUTABLE |
	    ADVFS_SF_APPEND | ADVFS_UF_NODUMP));
	IN_STAT(3, r->advfs_st_umtime = (int32_t)ADVFS_W32(1000000U));
	IN_STAT(0, r->advfs_st_mtime = (int32_t)ADVFS_W32(0x80000000U));
	add_attr(2, "user.a", "value", 5);
	add_attr(2, "trusted.empty", "", 0);
	take_cell(2, false);
	add_attr(CHAIN, "system.posix_acl_access", v, acl(v, mask, 5));
	CHECK(check(false) == ADVFS_E_OK);
	build_it(image, stdout);
	fill();
}

/* Change something in version 4 when the copy is made: the comparison finds it */
#define FOUND(text) do {						\
	FILE *fp = tmpfile();						\
	b.log = fp;							\
	CHECK(built_compare(&b) == ADVFS_E_OK);				\
	CHECK(b.ndiff > 0);						\
	rewind(fp);							\
	out[fread(out, 1, sizeof(out) - 1U, fp)] = '\0';		\
	fclose(fp);							\
	CHECK(strstr(out, text) != NULL);				\
	fill_again();							\
} while (0)

static void
fill_again(void)
{
	fill();
	long_map();
	IN_STAT(2, r->advfs_st_size = (int64_t)ADVFS_W64(2ULL * ADVFS_PGSZ));
	add_attr(2, "user.a", "value", 5);
}

static void
test_compare(void)
{
	static const char *const swapped[NFILES] = { "aquota.user",
	    "aquota.group", "link", "file" };
	static const char *const other[NFILES] = { "aquota.user",
	    "aquota.group", "file", "lint" };
	uint8_t page[ADVFS_PGSZ];
	struct built b;

	fill_again();
	built_open(&b, image, stdout);
	CHECK(built_good(&b));

	IN_STAT(2, r->advfs_st_mode = ADVFS_W32(S_IFREG | 0601U));
	FOUND("File 20 of version 4: the mode is 33152, not 33153");
	IN_STAT(2, r->advfs_st_uid = ADVFS_W32(1));
	FOUND("the owner is 0, not 1");
	IN_STAT(2, r->advfs_st_gid = ADVFS_W32(1));
	FOUND("the group is 0, not 1");
	IN_STAT(2, r->advfs_st_nlink = ADVFS_W32(2));
	FOUND("the number of links is 1, not 2");
	IN_STAT(2, r->advfs_st_size = (int64_t)ADVFS_W64(16383ULL));
	FOUND("the size is 16384, not 16383");
	IN_STAT(2, r->advfs_st_atime = (int32_t)ADVFS_W32(1));
	FOUND("the time of the last access is");
	IN_STAT(2, r->advfs_st_mtime = (int32_t)ADVFS_W32(1));
	FOUND("the time of the last change is");
	IN_STAT(2, r->advfs_st_ctime = (int32_t)ADVFS_W32(1));
	FOUND("the time of the last change of its record is");
	IN_STAT(2, r->advfs_st_uatime = (int32_t)ADVFS_W32(1));
	FOUND("the ns of the last access is 0, not 1000");
	IN_STAT(2, r->advfs_st_umtime = (int32_t)ADVFS_W32(1));
	FOUND("the ns of the last change is 0, not 1000");
	IN_STAT(2, r->advfs_st_uctime = (int32_t)ADVFS_W32(1));
	FOUND("the ns of the last change of its record is 0, not 1000");
	IN_STAT(2, r->advfs_st_flags = ADVFS_W32(ADVFS_SF_IMMUTABLE));
	FOUND("the flags are 0");

	/* Contents */
	IN_REC(2, advfs_extent_rec_t, ADVFS_BSR_XTNTS,
	    r->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK + 50U));
	FOUND("block 0 is at another place");
	IN_REC(2, advfs_extent_rec_t, ADVFS_BSR_XTNTS,
	    r->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM));
	FOUND("it had 2 blocks, and 2 of 4 are at the same place");
	IN_CELL(ADVFS_RSV_BMT, PAGE, CHAIN, {
		advfs_xtra_xt_t *r = advfs_rec_find(mc, ADVFS_BSR_XTRA_XTNTS,
		    sizeof(*r), NULL);
		r->bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	});
	FOUND("0 of 2 blocks behind its end are at the same place, not 0");
	memset(page, 0, sizeof(page));
	memcpy(page, "fine", 4);
	CHECK(advfs_dom_write(&dom, 1, BLK + T_LINK, page) == ADVFS_E_OK);
	FOUND("File 21 of version 4: it links to another name");

	/* Names */
	set_names(other);
	FOUND("\"lint\" is missing");
	set_names(other);
	FOUND("\"link\" is new");
	set_names(other);
	FOUND("File 21 of version 4: it has no name");
	set_names(swapped);
	FOUND("File 20 of version 4: the mode is");

	/* Attributes */
	fill();
	long_map();
	IN_STAT(2, r->advfs_st_size = (int64_t)ADVFS_W64(2ULL * ADVFS_PGSZ));
	FOUND("a new attribute has no old one");
	fill();
	add_attr(2, "user.a", "valuf", 5);
	FOUND("attribute user.a has another value");
	fill();
	add_attr(2, "user.a", "valu", 4);
	FOUND("attribute user.a has another value");
	add_attr(2, "user.b", "value", 5);
	FOUND("1 attributes, not 2");

	/* Quotas */
	put_entry(qentry(quota[0], 1, 1), 1, 2000, 200);
	CHECK(advfs_dom_write(&dom, 1, BLK + T_USER, quota[0]) == ADVFS_E_OK);
	FOUND("File 10 of version 4: the limits of 2000 are other ones");
	put32(quota[0] + Q_2000 * QBLK + 4U * (2000U & 255U), 0);
	CHECK(advfs_dom_write(&dom, 1, BLK + T_USER, quota[0]) == ADVFS_E_OK);
	FOUND("the limits of 2000 are other ones");

	b.ndiff = 0;
	b.log = stdout;
	CHECK(built_compare(&b) == ADVFS_E_OK && b.ndiff == 0);
	built_close(&b);
	fill();
}

/* A file that was deleted while it was open has no name.  Neither the check nor
 * the plan lets it through, so it cannot get lost without a word. */
static void
test_no_name(void)
{
	static const char *const other[NFILES] = { "aquota.user",
	    "aquota.group", "link", "file" };
	advfs_upgrade_plan_t plan;
	uint32_t i;

	for (i = 0; i < 2U; i++) {
		/* Without the last name, and with a record that says so or not */
		set_nnames(other, NFILES - 1U);
		if (i == 0)
			IN_STAT(2, r->advfs_st_nlink = 0);
		CHECK(check(false) == ADVFS_E_CORRUPT);
		CHECK(strstr(out, "The volume has errors or leaks.") != NULL);
		CHECK(advfs_upgrade_plan(&dom, 0, false, &plan, stdout) ==
		    ADVFS_E_CORRUPT);
		advfs_upgrade_plan_free(&plan);
		fill();
	}
}

static int
count_put(void *ctx, uint64_t blk, const void *buf)
{
	(void)blk;
	(void)buf;
	++*(uint64_t *)ctx;
	return ADVFS_E_OK;
}

static int
no_put(void *ctx, uint64_t blk, const void *buf)
{
	(void)ctx;
	(void)blk;
	(void)buf;
	return ADVFS_E_IO;
}

/* Nothing is written if the volume or the plan is not as it was */
static void
test_plan(void)
{
	advfs_upgrade_plan_t plan;
	uint64_t n = 0, all, blk;

	CHECK(advfs_upgrade_plan(&dom, 0, false, &plan, stdout) == ADVFS_E_OK);
	CHECK(plan.enough);
	CHECK(advfs_upgrade_build(&dom, &plan, count_put, &n) == ADVFS_E_OK);
	CHECK(n > 0);
	all = n;
	CHECK(advfs_upgrade_build(&dom, &plan, no_put, NULL) == ADVFS_E_IO);
	/* Each block of the plan is needed */
	for (blk = 0, n = 0; blk < plan.nblk; blk++) {
		if ((plan.blk[blk / 8U] >> blk % 8U & 1U) == 0)
			continue;
		plan.blk[blk / 8U] ^= (uint8_t)(1U << blk % 8U);
		n = 0;
		CHECK(advfs_upgrade_build(&dom, &plan, count_put, &n) ==
		    ADVFS_E_CORRUPT);
		CHECK(n <= all);
		plan.blk[blk / 8U] ^= (uint8_t)(1U << blk % 8U);
	}
	/* One too many */
	plan.blk[0] ^= 1U;
	CHECK(advfs_upgrade_build(&dom, &plan, count_put, &n) ==
	    ADVFS_E_CORRUPT);
	plan.blk[0] ^= 1U;
	plan.h.log_blk ^= ADVFS_W64(64ULL);
	CHECK(advfs_upgrade_build(&dom, &plan, count_put, &n) ==
	    ADVFS_E_CORRUPT);
	plan.h.log_blk ^= ADVFS_W64(64ULL);
	/* A file has got something since then, or has lost it */
	add_attr(2, "user.a", "value", 5);
	CHECK(advfs_upgrade_build(&dom, &plan, count_put, &n) ==
	    ADVFS_E_CORRUPT);
	fill();
	IN_STAT(2, r->advfs_st_uid = ADVFS_W32(1));
	CHECK(advfs_upgrade_build(&dom, &plan, count_put, &n) ==
	    ADVFS_E_CORRUPT);
	fill();
	plan.nsum++;
	CHECK(advfs_upgrade_build(&dom, &plan, count_put, &n) ==
	    ADVFS_E_CORRUPT);
	plan.nsum -= 2U;
	CHECK(advfs_upgrade_build(&dom, &plan, count_put, &n) ==
	    ADVFS_E_CORRUPT);
	plan.nsum++;
	plan.enough = false;
	CHECK(advfs_upgrade_build(&dom, &plan, count_put, &n) ==
	    ADVFS_E_SIZE_OVERFLOW);
	advfs_upgrade_plan_free(&plan);
}

static int
fsck(const char *args)
{
	char cmd[512];
	size_t n;
	FILE *fp;
	int st;

	snprintf(cmd, sizeof(cmd), "%s %s %s 2>&1", FSCK_PATH, args, image);
	fp = popen(cmd, "r");
	if (fp == NULL)
		return -1;
	n = fread(out, 1, sizeof(out) - 1U, fp);
	out[n] = '\0';
	st = pclose(fp);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void
test_program(void)
{
	CHECK(fsck("-n --upgrade") == 0);
	CHECK(strstr(out, "Nothing on this volume forbids the upgrade") !=
	    NULL);
	CHECK(fsck("--upgrade") == 16);
	CHECK(strstr(out, "can only be tried yet") != NULL);
	CHECK(fsck("-p --upgrade") == 16);
	CHECK(fsck("-y --upgrade") == 16);
	CHECK(fsck("-n --upgrade --strict") == 16);
	CHECK(fsck("-n --upgrade -S /nonexistent") == 16);
}

int
main(void)
{
	char *paths[] = { image };
	char cmd[256];
	int fd = mkstemp(image);

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (fd < 0)
		return 1;
	close(fd);
	snprintf(cmd, sizeof(cmd), "cp %s/clean_64m.img %s", IMAGES_DIR,
	    image);
	if (system(cmd) != 0) {
		printf("test_upgrade: no clean_64m.img: run make fixtures\n");
		(void)unlink(image);
		return 1;
	}
	test_program();
	CHECK(advfs_dom_open(&dom, paths, 1, 0) == ADVFS_E_OK);
	fill();
	test_good();
	test_quota();
	test_spoiled();
	test_files();
	test_attrs();
	test_records();
	test_volume();
	test_build();
	test_compare();
	test_no_name();
	test_plan();
	advfs_dom_close(&dom);

	(void)unlink(image);
	printf("test_upgrade: %d failed\n", nfail);
	return nfail != 0;
}
