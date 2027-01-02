/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_fsck -- the exit status of fsck_advfs, when it writes the replayed
 * journal, and what -S copies.
 *
 * The files are put on a copy of clean_64m.img without the kernel module.
 */
#include <sys/stat.h>
#include <sys/wait.h>

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_log.h"
#include "advfs/ods_validate.h"
#include "advfs_check.h"
#include "advfs_dom.h"
#include "advfs_jrnl.h"
#include "advfs_props.h"
#include "log_image.h"

#ifndef IMAGES_DIR
#define IMAGES_DIR "../images"
#endif

#define PAGE	2U		/* BMT page for the files */
#define ROOT	416U		/* block of the root directory */
#define LOG	3100U		/* first block of the journal */
#define BLK	2000U		/* file with tag t has block BLK + t */

static char dir[] = "/tmp/test_fsck.XXXXXX";
static char out[16384];
static int nfail;

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: line %d: %s\n%s\n", __LINE__, #x, out);	\
		nfail++;						\
	}								\
} while (0)

/* Run a command of the shell in dir.  Its output goes to out. */
static int
sh(const char *cmd)
{
	char line[1024], rest[4096];
	size_t n;
	FILE *fp;
	int st;

	snprintf(line, sizeof(line), "cd %s && { %s; } 2>&1", dir, cmd);
	fp = popen(line, "r");
	if (fp == NULL)
		return -1;
	n = fread(out, 1, sizeof(out) - 1U, fp);
	out[n] = '\0';
	/* Without a reader the command would end with a signal */
	while (fread(rest, 1, sizeof(rest), fp) > 0)
		;
	st = pclose(fp);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int
fsck(const char *args)
{
	char cmd[512];

	snprintf(cmd, sizeof(cmd), "%s %s", FSCK_PATH, args);
	return sh(cmd);
}

static int
replay(const char *args)
{
	char cmd[512];

	snprintf(cmd, sizeof(cmd), "%s %s", REPLAY_PATH, args);
	return sh(cmd);
}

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

/* Links of the files from add_file */
static uint32_t nlink = 1;
/* The directory that their attributes name */
static uint32_t in_dir;

/* A file with one page.  in_use: whether its tag is, or was cleared. */
static int
add_file(advfs_dom_t *dom, uint32_t cell, uint32_t tag, uint32_t mode,
    int64_t size, const char *data, bool in_use)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_bmt_page_t pg;
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_fs_stat_t *st;
	advfs_mcell_t *mc;
	uint32_t off = 0;
	int rc;

	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	mc = &pg.bsMCA[cell];
	memset(mc, 0, sizeof(*mc));
	mc->tag.num = ADVFS_W32(tag);
	mc->tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
	xr = rec_add(mc, &off, ADVFS_BSR_XTNTS, sizeof(*xr));
	xr->blksPerPage = ADVFS_W32(ADVFS_PGSZ_IN_BLKS);
	xr->firstXtnt.mcellCnt = ADVFS_W16(1);
	xr->firstXtnt.xCnt = ADVFS_W16(2);
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK + tag);
	xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(1);
	xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	st = rec_add(mc, &off, ADVFS_BMTR_FS_STAT, sizeof(*st));
	st->advfs_st_mode = ADVFS_W32(mode);
	st->advfs_st_nlink = ADVFS_W32(nlink);
	st->dir_tag.num = ADVFS_W32(in_dir);
	st->advfs_st_uid = ADVFS_W32(getuid());
	st->advfs_st_gid = ADVFS_W32(getgid());
	st->advfs_st_size = (int64_t)ADVFS_W64((uint64_t)size);
	pg.nextfreeMCId.page = PAGE;
	pg.nextfreeMCId.cell = (cell + 1U) & 0x1fU;
	pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - cell - 1U);
	rc |= advfs_rsv_write(dom, 1, ADVFS_RSV_BMT, PAGE, &pg);

	memset(&rec, 0, sizeof(rec));
	if (in_use) {
		rec.u.inuse.seqNo = ADVFS_W16(ADVFS_TD_IN_USE | 1U);
		rec.u.inuse.vdIndex = ADVFS_W16(1);
		rec.u.inuse.bfMCId.page = PAGE;
		rec.u.inuse.bfMCId.cell = cell & 0x1fU;
	}
	rc |= advfs_tag_write(dom, tag, &rec);
	rc |= advfs_sbm_modify(dom, 1, BLK + tag, 1, true);
	memset(page, 0, sizeof(page));
	memcpy(page, data, strlen(data));
	return rc | advfs_dom_write(dom, 1, BLK + tag, page);
}

/* Names in the directory at blk, in place of its free space behind ".." */
static int
add_names_at(advfs_dom_t *dom, uint32_t blk, const char *const names[],
    const uint32_t tags[], uint32_t n)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_dirent_t de;
	uint32_t off = 0, i, v32, nlen, toff, esz;
	uint16_t v16;

	if (advfs_dom_read(dom, 1, blk, page) != ADVFS_E_OK)
		return -1;
	while (advfs_dirent_decode(page, off, &de) == 1)
		off += de.size;
	for (i = 0; i <= n; i++) {
		if (i == n) {
			memset(page + off, 0, ADVFS_DIR_USABLE_SZ - off);
			v16 = ADVFS_W16((uint16_t)(ADVFS_DIR_USABLE_SZ - off));
			memcpy(page + off + 4, &v16, 2);
			break;
		}
		nlen = (uint32_t)strlen(names[i]);
		toff = (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(nlen);
		esz = toff + 8U;
		memset(page + off, 0, esz);
		v32 = ADVFS_W32(tags[i]);
		memcpy(page + off, &v32, 4);
		memcpy(page + off + toff, &v32, 4);
		v16 = ADVFS_W16((uint16_t)esz);
		memcpy(page + off + 4, &v16, 2);
		v16 = ADVFS_W16((uint16_t)nlen);
		memcpy(page + off + 6, &v16, 2);
		memcpy(page + off + 8, names[i], nlen);
		v32 = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
		memcpy(page + off + toff + 4, &v32, 4);
		off += esz;
	}
	return advfs_dom_write(dom, 1, blk, page);
}

static int
add_names(advfs_dom_t *dom, const char *const names[], const uint32_t tags[],
    uint32_t n)
{
	return add_names_at(dom, ROOT, names, tags, n);
}

/* Make the file with a tag a directory: "." has the tag self */
static int
make_dir(advfs_dom_t *dom, uint32_t tag, uint32_t self)
{
	static const char *const names[] = { ".", ".." };
	const uint32_t tags[] = { self, ADVFS_TAG_ROOT };
	uint8_t page[ADVFS_PGSZ];
	int rc;

	memset(page, 0, sizeof(page));
	rc = advfs_dom_write(dom, 1, BLK + tag, page);
	return rc | add_names_at(dom, BLK + tag, names, tags, 2);
}

/* What advfs_dom_commit() writes: whether a block of the journal, from LOG to
 * LOG + 3, comes before another one or without a flush in front of it */
static struct {
	int	(*write)(void *, uint64_t, const void *, size_t);
	int	(*flush)(void *);
	bool	 other, log, wrong;
} order;

static int
order_write(void *ctx, uint64_t off, const void *buf, size_t len)
{
	if (off / ADVFS_PGSZ >= LOG && off / ADVFS_PGSZ < LOG + 4U) {
		order.log = true;
		order.wrong |= order.other;
	} else {
		order.other = true;
		order.wrong |= order.log;
	}
	return order.write(ctx, off, buf, len);
}

static int
order_flush(void *ctx)
{
	order.other = false;
	return order.flush(ctx);
}

/* Put a transaction with one record into the journal */
static int
add_log(advfs_dom_t *dom, uint32_t agent, const void *rec, size_t sz)
{
	uint32_t w[256], commit[6] = { 0, 1, ADVFS_W32(7), 0xffffffffU,
	    ADVFS_W32(999), ADVFS_W32(1000) };
	int rc;

	memset(w, 0, sizeof(w));
	w[0] = ADVFS_W32(agent);
	w[1] = ADVFS_W32(1);
	memcpy(&w[2], rec, sz);
	rc = log_page(dom, 0, 1000, w, 2U + (uint32_t)(sz + 3U) / 4U);
	return rc | log_page(dom, 1, 1001, commit, 6);
}

/* Commit records of transactions without changes, but none at lsn miss.  All
 * are damaged if that is LOG_BAD.  Those from lsn more on say that the next one
 * belongs to them, if that is not 0. */
#define LOG_BAD		1U

static int
log_commits(advfs_dom_t *dom, uint32_t from, uint32_t to, uint32_t miss,
    uint32_t more)
{
	uint32_t w[7] = { 0, 1, ADVFS_W32(8), 0xffffffffU, ADVFS_W32(999) };
	uint32_t lsn;
	int rc = 0;

	for (lsn = from; lsn <= to; lsn++) {
		w[5] = ADVFS_W32(miss == LOG_BAD ? lsn + 1U : lsn);
		w[6] = ADVFS_W32(more != 0 && lsn >= more);
		if (lsn != miss)
			rc |= log_page(dom, lsn - 1000U, lsn, w, 7);
	}
	return rc;
}

/* Blocks blk and up are allocated, says the journal */
static int
log_blocks(advfs_dom_t *dom, uint32_t blk, uint32_t cnt)
{
	struct ftx_sbm_rec s;

	memset(&s, 0, sizeof(s));
	s.version = ADVFS_W32(1);
	s.vd_index = ADVFS_W32(1);
	s.start_cluster = ADVFS_W32(blk);
	s.count = ADVFS_W32(cnt);
	return add_log(dom, FTA_BS_SBM_ALLOC_BITS_V1, &s, sizeof(s));
}

/* Write a number to a block of c.img, a copy of a clean volume */
static void
poke(uint32_t blk, size_t off, uint32_t val, size_t sz)
{
	char path[64];
	int fd;

	CHECK(sh("cp clean.img c.img") == 0);
	snprintf(path, sizeof(path), "%s/c.img", dir);
	fd = open(path, O_WRONLY);
	val = ADVFS_W32(val);
	CHECK(fd >= 0 && pwrite(fd, &val, sz, (off_t)blk * ADVFS_PGSZ +
	    (off_t)off) == (ssize_t)sz);
	close(fd);
}

static int
open_dom(advfs_dom_t *dom, const char *name)
{
	char path[64];
	char *const paths[] = { path };

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	return advfs_dom_open(dom, paths, 1, ADVFS_DOM_RW);
}

static advfs_io_ops_t good_io;

/* A disk whose superblock cannot be read */
static int
no_super(void *ctx, uint64_t off, void *buf, size_t len)
{
	const uint64_t sb = (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ;

	if (off < sb + ADVFS_PGSZ && sb < off + len)
		return ADVFS_E_IO;
	return good_io.read(ctx, off, buf, len);
}

/* The superblock of the second volume cannot be read any more */
static void
check_unread(const char *name, const char *name2)
{
	char path[2][64];
	char *const paths[] = { path[0], path[1] };
	advfs_check_opt_t opt;
	advfs_check_res_t res;
	advfs_dom_t dom;
	FILE *f = tmpfile();
	size_t n;

	snprintf(path[0], sizeof(path[0]), "%s/%s", dir, name);
	snprintf(path[1], sizeof(path[1]), "%s/%s", dir, name2);
	CHECK(f != NULL);
	if (f == NULL)
		return;
	CHECK(advfs_dom_open(&dom, paths, 2, 0) == ADVFS_E_OK);
	good_io = dom.vol[1].io;
	dom.vol[1].io.read = no_super;
	memset(&opt, 0, sizeof(opt));
	opt.out = f;
	advfs_check(&dom, &opt, &res);
	advfs_dom_close(&dom);
	rewind(f);
	n = fread(out, 1, sizeof(out) - 1U, f);
	out[n] = 0;
	fclose(f);
	CHECK(res.nio > 0);
	CHECK(strstr(out, "volume 2: read error, superblock") != NULL);
}

/*
 * The header of an extent map is damaged, and volume 2 has a block that no file
 * has.  It can be the right one of this file, whose mcells and blocks can be on
 * any volume.  So the map is no proof, and what it leads to is only for the
 * owner.
 */
static void
leak_on_other(const char *name, const char *name2)
{
	char path[2][64], cmd[128];
	char *const paths[] = { path[0], path[1] };
	static const char *const names[] = { "map" };
	static const uint32_t tags[] = { 20 };
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	advfs_file_t f;
	uint32_t i;
	int rc;

	snprintf(path[0], sizeof(path[0]), "%s/%s", dir, name);
	snprintf(path[1], sizeof(path[1]), "%s/%s", dir, name2);
	for (i = 0; i < 2U; i++) {
		CHECK(advfs_dom_open(&dom, paths, 2, ADVFS_DOM_RW) ==
		    ADVFS_E_OK);
		if (i == 0)
			rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 4, "map\n",
			    true) | add_names(&dom, names, tags, 1);
		else
			rc = advfs_sbm_modify(&dom, 2, BLK + 70U, 1, true);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		pg.bsMCA[0].bsMR0[2] ^= 8U;
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);

		snprintf(cmd, sizeof(cmd), "-p %s %s", name, name2);
		CHECK(fsck(cmd) == (i == 0 ? 1 : 4));
		snprintf(cmd, sizeof(cmd), "-y %s %s", name, name2);
		CHECK(fsck(cmd) == (i == 0 ? 0 : 1));
		CHECK((strstr(out, "only the owner can use it") != NULL) ==
		    (i != 0));
		CHECK(advfs_dom_open(&dom, paths, 2, 0) == ADVFS_E_OK);
		CHECK(advfs_file_open(&dom, 20, &f) == ADVFS_E_OK);
		CHECK(f.map.err == ADVFS_MAP_OK && f.attr.mode ==
		    (S_IFREG | (i == 0 ? 0644U : 0600U)));
		advfs_file_close(&f);
		advfs_dom_close(&dom);
	}
}

/* Make name, a copy of the volume from, volume 2 of the same domain or of
 * another one.  There the storage bitmap is right behind the RBMT. */
static int
second_vol(const char *from, const char *name, bool same)
{
	advfs_vol_member_t vm;
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	uint8_t sb[ADVFS_PGSZ], sbm[ADVFS_PGSZ];
	advfs_vol_attr_t *va;
	advfs_dom_t dom;
	char cmd[128];
	uint32_t old;
	int rc;

	snprintf(cmd, sizeof(cmd), "cp %s %s", from, name);
	if (sh(cmd) != 0 || open_dom(&dom, name) != ADVFS_E_OK)
		return ADVFS_E_IO;
	rc = advfs_dom_read(&dom, 1, MSFS_RESERVED_BLKS, &pg);
	va = advfs_rec_find(&pg.bsMCA[ADVFS_RBMT_ATTR_CELL],
	    ADVFS_BSR_VD_ATTR, sizeof(*va), NULL);
	if (va == NULL)
		return ADVFS_E_CORRUPT;
	va->vdIndex = ADVFS_W16(2);
	pg.bsMCA[ADVFS_RBMT_ATTR_CELL].tag.num = ADVFS_W32(0U - 2U);
	xr = advfs_rec_find(&pg.bsMCA[ADVFS_RSV_SBM], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	if (xr == NULL || ADVFS_R32(xr->firstXtnt.bsXA[1].bfPage) != 1)
		return ADVFS_E_CORRUPT;
	old = ADVFS_R32(xr->firstXtnt.bsXA[0].vdBlk);
	rc |= advfs_sbm_modify(&dom, 1, old, 1, false);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_SBM, 0, sbm);
	rc |= advfs_dom_write(&dom, 1, MSFS_RESERVED_BLKS + 1U, sbm);
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(MSFS_RESERVED_BLKS + 1U);
	rc |= advfs_dom_write(&dom, 1, MSFS_RESERVED_BLKS, &pg);
	rc |= advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, sb);
	memcpy(&vm, sb + ADVFS_VOL_MEMBER_TBL_OFF, sizeof(vm));
	vm.vdIndex = ADVFS_W32(2);
	if (!same)
		((uint8_t *)&vm.vdMntId)[0] ^= 1U;
	memcpy(sb + ADVFS_VOL_MEMBER_TBL_OFF, &vm, sizeof(vm));
	rc |= advfs_dom_write(&dom, 1, MSFS_FAKE_SB_BLK, sb);
	rc |= advfs_dom_commit(&dom);
	advfs_dom_close(&dom);
	return rc;
}

/* Put volume 2 into the volume table of volume 1 */
static int
list_second(const char *name)
{
	uint8_t sb[ADVFS_PGSZ];
	advfs_domain_root_t dr;
	advfs_vol_member_t vm;
	advfs_dom_t dom;
	int rc;

	if (open_dom(&dom, name) != ADVFS_E_OK)
		return ADVFS_E_IO;
	rc = advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, sb);
	memcpy(&dr, sb, sizeof(dr));
	dr.vd_count = ADVFS_W32(2);
	dr.crc32c = ADVFS_W32(advfs_crc32c(&dr,
	    offsetof(advfs_domain_root_t, crc32c)));
	memcpy(sb, &dr, sizeof(dr));
	memcpy(&vm, sb + ADVFS_VOL_MEMBER_TBL_OFF, sizeof(vm));
	vm.vdIndex = ADVFS_W32(2);
	memcpy(sb + ADVFS_VOL_MEMBER_TBL_OFF + sizeof(vm), &vm, sizeof(vm));
	rc |= advfs_dom_write(&dom, 1, MSFS_FAKE_SB_BLK, sb);
	rc |= advfs_dom_commit(&dom);
	advfs_dom_close(&dom);
	return rc;
}

/* Move the n files of add_file() with the first mcells to volume 2, all but
 * their tags */
static int
files_to_second(advfs_dom_t *dom, uint32_t tag, uint32_t n,
    const advfs_bmt_page_t *before)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_tag_record_t rec;
	advfs_bmt_page_t pg;
	int rc;

	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_rsv_write(dom, 1, ADVFS_RSV_BMT, PAGE, before);
	rc |= advfs_rsv_write(dom, 2, ADVFS_RSV_BMT, PAGE, &pg);
	for (; n > 0; n--, tag++) {
		rc |= advfs_dom_read(dom, 1, BLK + tag, page);
		rc |= advfs_dom_write(dom, 2, BLK + tag, page);
		rc |= advfs_sbm_modify(dom, 1, BLK + tag, 1, false);
		rc |= advfs_sbm_modify(dom, 2, BLK + tag, 1, true);
		rc |= advfs_tag_read(dom, tag, &rec);
		rec.u.inuse.vdIndex = ADVFS_W16(2);
		rc |= advfs_tag_write(dom, tag, &rec);
	}
	return rc;
}

static int
file_to_second(advfs_dom_t *dom, uint32_t tag, const advfs_bmt_page_t *before)
{
	return files_to_second(dom, tag, 1, before);
}

/*
 * Give the file in mcell 0 of volume 2 more pages, CHAIN blocks from blk on.
 * Where they end is in mcell 1, but the link to it can be damaged: vd and cell.
 */
#define CHAIN	50U
static int
make_chain(advfs_dom_t *dom, uint32_t blk, uint32_t vd, uint32_t cell)
{
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_fs_stat_t *st;
	advfs_bmt_page_t pg;
	advfs_mcell_t *mc = &pg.bsMCA[1];
	uint32_t off = 0;
	int rc;

	rc = advfs_rsv_read(dom, 2, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	st = advfs_rec_find(&pg.bsMCA[0], ADVFS_BMTR_FS_STAT, sizeof(*st),
	    NULL);
	if (rc != ADVFS_E_OK || xr == NULL || st == NULL ||
	    pg.nextfreeMCId.cell != 1)
		return ADVFS_E_CORRUPT;
	xr->firstXtnt.mcellCnt = ADVFS_W16(2);
	xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(blk);
	xr->chainVdIndex = ADVFS_W32(vd);
	xr->chainMCId.page = PAGE;
	xr->chainMCId.cell = cell & 0x1fU;
	st->advfs_st_size = (int64_t)ADVFS_W64((1U + CHAIN) *
	    (uint64_t)ADVFS_PGSZ);
	pg.nextfreeMCId = mc->nextMCId;
	pg.freeMcellCnt = ADVFS_W32(ADVFS_R32(pg.freeMcellCnt) - 1U);
	memset(mc, 0, sizeof(*mc));
	mc->tag = pg.bsMCA[0].tag;
	mc->bfSetTag = pg.bsMCA[0].bfSetTag;
	mc->linkSegment = ADVFS_W16(1);
	xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
	xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
	xx->xCnt = ADVFS_W16(1);
	xx->bsXA[0].bfPage = ADVFS_W32(1U + CHAIN);
	xx->bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	rc = advfs_rsv_write(dom, 2, ADVFS_RSV_BMT, PAGE, &pg);
	return rc | advfs_sbm_modify(dom, 2, blk, CHAIN, true);
}

/*
 * Volume 1 has a wrong size in its entry, but round 1 takes that of the device.
 * What it repairs makes the entry a good one, so without a new size there round
 * 2 would cut the file off (what 0).  Or the block of a file is only on the
 * volume with the size of the device, and another file has it, too (what 1).
 * 2: the same, but the size cannot be: it is in front of the volume's own files.
 * 3: like 2, but only the storage bitmap is behind it.
 * 4: like 1, and once the end of the map of another file is repaired, the size
 *    in the attributes fits, so the next run takes that.
 * 5: like 1, and an old file without a tag has only blocks of file 21.
 * 6: like 4, but two other files with damaged maps have blocks behind the size
 *    of the next run, so nothing is written.
 * 7: like 4, and the storage bitmap is erased and behind the size.  If it was
 *    written, the next run would trust it, and rule the size out.
 *    A directory has the block of a file, and a copy cannot be allocated, so
 *    the directory must not be repaired.
 * 8: like 1, and the storage bitmap is erased, but in front of the size.
 * 9: like 1, and the length of the storage bitmap is wrong, so nothing is
 *    written.
 */
static void
size_rounds(uint32_t what)
{
	static const char *const names[] = { "one", "two", "three" };
	static const uint32_t tags[] = { 20, 21, 22 };
	static const char *const more[] = { "data", "dir" };
	static const uint32_t more_tags[] = { 26, 25 };
	const size_t mine = ADVFS_VOL_MEMBER_TBL_OFF;
	advfs_mcell_rec_t *hdr;
	uint8_t sb[ADVFS_PGSZ], map[2][ADVFS_PGSZ];
	advfs_bmt_page_t pg, rb;
	advfs_vol_member_t vm;
	advfs_vol_attr_t *va;
	advfs_extent_rec_t *xr;
	advfs_dom_t dom;
	advfs_file_t f;
	uint32_t i, cnt, least, sbm;
	int rc;

	printf("== the size of the device, %s\n", what == 0 ?
	    "and then another one" : what == 1 ?
	    "and a block that two files have" :
	    what == 2 ? "a size that cannot be, and a block that two files have" :
	    what == 3 ? "a size in front of the storage bitmap" : what == 4 ?
	    "and a third one after the repairs" : what == 6 ?
	    "and a third one that is too small" : what == 7 ?
	    "and an erased storage bitmap behind a size" : what == 8 ?
	    "and an erased storage bitmap" : what == 9 ?
	    "and a wrong length of the storage bitmap" :
	    "and an old file with the same block");
	CHECK(sh("cp clean.img f.img") == 0);
	CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
	cnt = dom.vol[0].vd_blk_cnt;
	CHECK(cnt == dom.vol[0].dev_pgs);
	rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 4, "one\n", true);
	rc |= add_file(&dom, 1, 21, S_IFREG | 0644U, 4, "two\n", true);
	rc |= add_file(&dom, 2, 22, S_IFREG | 0644U, 6, "three\n", true);
	rc |= add_names(&dom, names, tags, 3);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	for (i = 0; i < 2U; i++) {
		xr = advfs_rec_find(&pg.bsMCA[i], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr != NULL && (i == 0 || what > 0))
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(cnt -
			    (what == 4 || what == 6 ? 72U : 20U));
	}
	hdr = (advfs_mcell_rec_t *)(void *)pg.bsMCA[0].bsMR0;
	CHECK(hdr->type == ADVFS_BSR_XTNTS);
	if (what > 0) {
		/* That of file 22 has nothing to do with the size */
		hdr->type = 200;
		hdr = (advfs_mcell_rec_t *)(void *)pg.bsMCA[2].bsMR0;
		hdr->type = 200;
	}
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	if (what > 3U && what < 8U) {
		/* Its tag is free, and no directory has it */
		rc |= add_file(&dom, 3, 23, S_IFREG | 0644U, 4, "old\n", false);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[3], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		if (what != 5)
			xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(cnt - 42U);
		else
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(cnt - 20U);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	}
	for (i = 4; what == 6 && i < 6U; i++) {
		rc |= add_file(&dom, i, 20U + i, S_IFREG | 0644U, 4, "raw\n",
		    true);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[i], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(cnt - 10U);
		hdr = (advfs_mcell_rec_t *)(void *)pg.bsMCA[i].bsMR0;
		hdr->type = 200;
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	}
	if (what == 7) {
		rc |= add_file(&dom, 4, 26, S_IFREG | 0644U, 5, "data\n",
		    true);
		rc |= add_file(&dom, 5, 25, S_IFDIR | 0755U, 2 * ADVFS_PGSZ,
		    "", true);
		rc |= make_dir(&dom, 25, 25);
		rc |= add_names(&dom, more, more_tags, 2);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[5], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		/* Its second page is the block of the file */
		xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(2);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	}
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &rb);
	va = advfs_rec_find(&rb.bsMCA[ADVFS_RBMT_ATTR_CELL],
	    ADVFS_BSR_VD_ATTR, sizeof(*va), NULL);
	CHECK(va != NULL);
	if (va == NULL)
		return;
	if (what == 0) {
		hdr = (advfs_mcell_rec_t *)(void *)((uint8_t *)va -
		    sizeof(*hdr));
		hdr->type = 200;
	} else if (what == 4 || what == 6) {
		va->vdBlkCnt = ADVFS_W32(cnt - 52U);
	} else if (what == 7) {
		/* Behind the volume's own files, in front of the bitmap */
		va->vdBlkCnt = ADVFS_W32(cnt / 10U);
	} else {
		va->vdIndex = ADVFS_W16(0xffff);
	}
	xr = advfs_rec_find(&rb.bsMCA[ADVFS_RSV_SBM], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	sbm = ADVFS_R32(xr->firstXtnt.bsXA[0].vdBlk);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &rb);
	rc |= advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, sb);
	memcpy(&vm, sb + mine, sizeof(vm));
	least = what == 2 ? 41U : what == 3 ? sbm : cnt - (what == 4 ||
	    what == 6 ? 92U : 40U);
	if (what == 7 || what == 8) {
		memset(map[0], 0, sizeof(map[0]));
		rc |= advfs_dom_write(&dom, 1, sbm, map[0]);
	}
	if (what == 7)
		least = cnt - 11U;
	if (what == 9) {
		xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(cnt - 20U - sbm);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &rb);
	}
	vm.vdBlkCnt = ADVFS_W32(least);
	memcpy(sb + mine, &vm, sizeof(vm));
	if (what == 0)
		memset(sb, 0, 4);
	rc |= advfs_dom_write(&dom, 1, MSFS_FAKE_SB_BLK, sb);
	rc |= advfs_dom_read(&dom, 1, sbm, map[0]);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(sh("cp f.img g.img") == 0);
	CHECK(fsck("-p g.img") == 4);
	CHECK(sh("cmp f.img g.img") == 0);
	if (what == 2 || what == 3) {
		/* It is no reason to wait for anything */
		CHECK(fsck("-y f.img") == 1);
		CHECK(strstr(out, "waits") == NULL);
		CHECK(fsck("--strict f.img") == 0);
		return;
	}
	CHECK(fsck("-y f.img") == 4);
	if (what == 9) {
		CHECK(strstr(out, "but on a volume of this size") != NULL);
		CHECK(sh("cmp f.img g.img") == 0);
		return;
	}
	CHECK(strstr(out, "outside of the volume") == NULL);
	CHECK(strstr(out, "no valid extent record") == NULL);
	CHECK((strstr(out, "behind the end of the volume") != NULL) ==
	    (what != 0));
	if (what == 6) {
		CHECK(sh("cmp f.img g.img") == 0);
		return;
	}
	/* If the size was written, the next run would not know the other one,
	 * and free the file.  All other repairs are made. */
	if (what != 0) {
		CHECK(strstr(out, "sizes was not repaired") != NULL);
		CHECK((strstr(out, "bitmap was not repaired") != NULL) ==
		    (what == 7));
		CHECK(strstr(out, "with tag 23") == NULL);
		CHECK((strstr(out, "tag 23 does not lead to its file") !=
		    NULL) == (what == 4 || what == 7));
		CHECK(sh("cp f.img g.img") == 0);
		CHECK(fsck("-y f.img") == 4 && sh("cmp f.img g.img") == 0);
		CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
		CHECK(advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, sb) ==
		    ADVFS_E_OK);
		memcpy(&vm, sb + mine, sizeof(vm));
		CHECK(ADVFS_R32(vm.vdBlkCnt) == least);
		CHECK(advfs_dom_read(&dom, 1, sbm, map[1]) == ADVFS_E_OK);
		if (what == 7) {
			CHECK(memcmp(map[0], map[1], sizeof(map[0])) == 0);
			CHECK(advfs_dom_read(&dom, 1, BLK + 26U, map[1]) ==
			    ADVFS_E_OK);
			CHECK(memcmp(map[1], "data\n", 5) == 0);
		} else if (what == 8) {
			CHECK(memcmp(map[0], map[1], sizeof(map[0])) != 0);
			CHECK(strstr(out, "marked free") == NULL);
		}
		CHECK(advfs_file_open(&dom, 22, &f) == ADVFS_E_OK);
		CHECK(f.map.err == ADVFS_MAP_OK && f.map.nblks == 1);
		advfs_file_close(&f);
		advfs_dom_close(&dom);
		return;
	}
	CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
	CHECK(dom.vol[0].vd_blk_cnt == cnt);
	CHECK(advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, sb) == ADVFS_E_OK);
	memcpy(&vm, sb + mine, sizeof(vm));
	CHECK(ADVFS_R32(vm.vdBlkCnt) == cnt);
	CHECK(advfs_file_open(&dom, 20, &f) == ADVFS_E_OK);
	CHECK(f.map.err == ADVFS_MAP_OK && f.map.nblks == 1);
	advfs_file_close(&f);
	advfs_dom_close(&dom);
}

/*
 * The map of a file leads to a block that is marked free, and another block
 * seems to have no owner: one wrong word in the map looks like that, and then
 * that block has the data.  -p must not free it, and -y has to name the file.
 * With only one of both there is nothing to lose.
 *	0  both, 1  only the free block, 2  only the other one
 * A block that mkfs set aside is as wrong, although it is not marked free, but
 * not if the bitmap no longer has all of them:
 *	3  such a block, 4  another one of them is free
 * Then one of them that nothing uses can have the data:
 *	5  a free block, and no other one seems to have no owner
 */
static void
test_wrong_place(void)
{
	static const char *const names[] = { "one" };
	static const uint32_t tags[] = { 20 };
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t k, b;
	char msg[128];
	bool bad;
	int rc;

	for (k = 0; k < 6; k++) {
		printf("== the map of a file leads to a wrong block, %u\n", k);
		b = k < 3 || k == 5 ? BLK + 50U : 40U;
		bad = k == 0 || k == 3 || k == 5;
		CHECK(sh("cp clean.img f.img") == 0);
		CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 4, "one\n", true);
		rc |= add_names(&dom, names, tags, 1);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(b);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		if (k == 1 || k == 5)
			rc |= advfs_sbm_modify(&dom, 1, BLK + 20U, 1, false);
		if (k == 2)
			rc |= advfs_sbm_modify(&dom, 1, b, 1, true);
		if (k == 4)
			rc |= advfs_sbm_modify(&dom, 1, b + 1U, 1, false);
		if (k == 5)
			rc |= advfs_sbm_modify(&dom, 1, 41, 1, false);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(sh("cp f.img g.img") == 0);
		CHECK(fsck("-p g.img") == (bad ? 4 : 1));
		snprintf(msg, sizeof(msg), "tag 20: blocks %u-%u of volume 1, "
		    "for its page 0, are %s: its data", b, b,
		    k != 3 ? "marked free" : "set aside by mkfs");
		CHECK((strstr(out, msg) != NULL) == bad);
		if (bad) {
			CHECK(strstr(out, "Use -y to make all of them") !=
			    NULL);
			CHECK(sh("cmp f.img g.img") == 0);
			CHECK(fsck("-n f.img") == 4);
			CHECK(strstr(out, k == 5 ? " 447 of 8192 blocks "
			    "allocated" : " 449 of 8192 blocks allocated") !=
			    NULL);
			CHECK(strstr(out, msg) != NULL);
			CHECK(fsck("-y g.img") == 1);
			CHECK(strstr(out, msg) != NULL);
			CHECK((strstr(out, "blocks 2020-2020 are allocated, "
			    "but nothing uses them") != NULL) == (k != 5));
		}
		CHECK(fsck("--strict g.img") == 0);
	}
}

/*
 * The map of a directory ends too early.  If a block seems to have no owner, it
 * can have the names, so -p must not free it.
 *	0  such a block, 1  none
 */
static void
test_dir_gap(void)
{
	static const char *const names[] = { "one" }, *const sub[] = { "sub" };
	static const uint32_t tags[] = { 20 }, dirs[] = { 21 };
	static const char msg[] = "directory 21 lacks pages: they can be in";
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t k;
	int rc;

	for (k = 0; k < 2; k++) {
		printf("== a directory lacks a page, %u\n", k);
		CHECK(sh("cp clean.img f.img") == 0);
		CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
		in_dir = 21;
		rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 4, "one\n", true);
		in_dir = ADVFS_TAG_ROOT;
		nlink = 2;
		rc |= add_file(&dom, 1, 21, S_IFDIR | 0755U, ADVFS_PGSZ, "",
		    true);
		nlink = 1;
		in_dir = 0;
		rc |= make_dir(&dom, 21, 21);
		rc |= add_names_at(&dom, BLK + 21U, names, tags, 1);
		rc |= add_names(&dom, sub, dirs, 1);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		(void)fsck("-n f.img");
		CHECK(strstr(out, "lacks") == NULL);

		CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
		rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		xr->firstXtnt.xCnt = ADVFS_W16(1);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		if (k == 1)
			rc |= advfs_sbm_modify(&dom, 1, BLK + 21U, 1, false);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(sh("cp f.img g.img") == 0);
		CHECK(fsck("-p g.img") == (k == 0 ? 4 : 1));
		CHECK((strstr(out, msg) != NULL) == (k == 0));
		if (k == 0) {
			CHECK(sh("cmp f.img g.img") == 0);
			CHECK(fsck("-n f.img") == 4);
			CHECK(strstr(out, msg) != NULL);
			CHECK(fsck("-y g.img") == 1);
			CHECK(strstr(out, msg) != NULL);
			CHECK(strstr(out, "blocks 2021-2021 are allocated, but "
			    "nothing uses them") != NULL);
		}
		CHECK(fsck("--strict g.img") == 0);
	}
}

/* The map of a file has a wrong number of extents */
static int
break_map(advfs_dom_t *dom, uint32_t tag)
{
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	int rc;

	rc = advfs_tag_read(dom, tag, &rec);
	rc |= advfs_rsv_read(dom, 1, ADVFS_RSV_BMT, rec.u.inuse.bfMCId.page,
	    &pg);
	xr = advfs_rec_find(&pg.bsMCA[rec.u.inuse.bfMCId.cell],
	    ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (rc != ADVFS_E_OK || xr == NULL)
		return ADVFS_E_CORRUPT;
	xr->firstXtnt.xCnt = ADVFS_W16(99);
	return advfs_rsv_write(dom, 1, ADVFS_RSV_BMT,
	    rec.u.inuse.bfMCId.page, &pg);
}

/*
 * The same for the first page of the root directory.  Its block is one of those
 * that mkfs set aside, and the others of them never look like a leak.
 *	0  a hole  1  another place, which is free  2  one of the others
 *	3  a page without an owner that was of another directory
 *	4  such a page that was of the root directory  5  like 3, but the first
 *	round does not know all blocks that are used
 * After -y said that all is well, -p has nothing to do.
 */
static void
test_root_gap(void)
{
	static const char *const names[] = { "one" };
	static const uint32_t tags[] = { 20 };
	static const char *const want[] = {
		"tag 2 has a hole at the end, or two in a row, and blocks that "
		"nothing uses can be from it",
		"for its page 0, are marked free",
		"for its page 0, are set aside by mkfs",
		"directory 2 lacks pages: they can be in blocks",
		"directory 2 lacks pages: they can be in blocks",
		"directory 2 lacks pages: they can be in blocks" };
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t k;
	int rc;

	for (k = 0; k < 6; k++) {
		printf("== the root directory has lost its page, %u\n", k);
		CHECK(sh("cp clean.img f.img") == 0);
		CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 4, "one\n", true);
		rc |= add_names(&dom, names, tags, 1);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		rc = advfs_tag_read(&dom, ADVFS_TAG_ROOT, &rec);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT,
		    rec.u.inuse.bfMCId.page, &pg);
		xr = advfs_rec_find(&pg.bsMCA[rec.u.inuse.bfMCId.cell],
		    ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
		CHECK(rc == ADVFS_E_OK && xr != NULL);
		if (xr == NULL)
			return;
		xr->firstXtnt.bsXA[0].vdBlk = k == 0 ?
		    ADVFS_W32(ADVFS_XTNT_TERM) : k == 2 ? ADVFS_W32(100) :
		    ADVFS_W32(BLK + 50U);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT,
		    rec.u.inuse.bfMCId.page, &pg);
		if (k >= 3U) {
			rc |= make_dir(&dom, 50, k == 4U ? ADVFS_TAG_ROOT : 21);
			rc |= advfs_sbm_modify(&dom, 1, BLK + 50U, 1, true);
		}
		if (k == 5U)
			rc |= break_map(&dom, 20);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(sh("cp f.img g.img") == 0);
		CHECK(fsck("-p g.img") == 4);
		CHECK(sh("cmp f.img g.img") == 0);
		CHECK(fsck("-y g.img") == 1);
		CHECK(strstr(out, want[k]) != NULL);
		CHECK(fsck("-p g.img") == 0);
		CHECK(fsck("--strict g.img") == 0);
	}
}

/* The first entry in the map of a file */
static int
map_first(advfs_dom_t *dom, uint32_t tag, uint32_t blk)
{
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	int rc;

	rc = advfs_tag_read(dom, tag, &rec);
	rc |= advfs_rsv_read(dom, 1, ADVFS_RSV_BMT, rec.u.inuse.bfMCId.page,
	    &pg);
	xr = advfs_rec_find(&pg.bsMCA[rec.u.inuse.bfMCId.cell],
	    ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (rc != ADVFS_E_OK || xr == NULL)
		return ADVFS_E_CORRUPT;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(blk);
	return advfs_rsv_write(dom, 1, ADVFS_RSV_BMT,
	    rec.u.inuse.bfMCId.page, &pg);
}

/*
 * An older -y has given the root directory a new page, and a file got the block
 * of the first one.  It was open and without a name when the machine stopped.
 * -p has to free it, or the domain would not be mounted after each such crash.
 */
static void
root_reused(void)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_dom_t dom;
	int rc;

	printf("== the first block of the root directory is of a deleted file\n");
	CHECK(sh("cp clean.img f.img") == 0);
	CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
	nlink = 0;
	rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 4, "one\n", true);
	nlink = 1;
	rc |= advfs_dom_read(&dom, 1, ROOT, page);
	rc |= advfs_dom_write(&dom, 1, BLK + 50U, page);
	rc |= map_first(&dom, ADVFS_TAG_ROOT, BLK + 50U);
	rc |= map_first(&dom, 20, ROOT);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 50U, 1, true);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 20U, 1, false);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-p f.img") == 1);
	CHECK(strstr(out, "lacks pages") == NULL);
	CHECK(fsck("-p f.img") == 0);
	CHECK(fsck("--strict f.img") == 0);
}

/*
 * The entry of volume 2 says that it is smaller, and one of two files with the
 * same block behind that end has a damaged map.  The domain root in front of
 * the entry is damaged as well.  To write that must not change the entry, or the
 * next run would free the file.
 */
static void
size_second(void)
{
	static const char *const names[] = { "one", "two" };
	static const uint32_t tags[] = { 20, 21 };
	const size_t mine = ADVFS_VOL_MEMBER_TBL_OFF;
	char path[2][64];
	char *const paths[] = { path[0], path[1] };
	advfs_bmt_page_t pg, before;
	advfs_tag_record_t rec;
	advfs_vol_member_t vm;
	advfs_mcell_rec_t *hdr;
	advfs_extent_rec_t *xr;
	uint8_t sb[ADVFS_PGSZ];
	advfs_dom_t dom;
	uint32_t i, cnt;
	int rc;

	printf("== the size of volume 2, and its copy of the domain root\n");
	snprintf(path[0], sizeof(path[0]), "%s/w1.img", dir);
	snprintf(path[1], sizeof(path[1]), "%s/w2.img", dir);
	CHECK(sh("cp clean.img w1.img") == 0);
	CHECK(second_vol("w1.img", "w2.img", true) == ADVFS_E_OK);
	CHECK(list_second("w1.img") == ADVFS_E_OK);
	CHECK(advfs_dom_open(&dom, paths, 2, ADVFS_DOM_RW) == ADVFS_E_OK);
	cnt = dom.vol[1].vd_blk_cnt;
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &before);
	rc |= add_file(&dom, 0, 20, S_IFREG | 0644U, 4, "one\n", true);
	rc |= add_file(&dom, 1, 21, S_IFREG | 0644U, 4, "two\n", true);
	rc |= add_names(&dom, names, tags, 2);
	rc |= file_to_second(&dom, 20, &before);
	rc |= advfs_tag_read(&dom, 21, &rec);
	rec.u.inuse.vdIndex = ADVFS_W16(2);
	rc |= advfs_tag_write(&dom, 21, &rec);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 21U, 1, false);
	rc |= advfs_sbm_modify(&dom, 2, BLK + 20U, 1, false);
	rc |= advfs_sbm_modify(&dom, 2, cnt - 20U, 1, true);
	rc |= advfs_rsv_read(&dom, 2, ADVFS_RSV_BMT, PAGE, &pg);
	for (i = 0; i < 2; i++) {
		xr = advfs_rec_find(&pg.bsMCA[i], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr != NULL)
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(cnt - 20U);
	}
	hdr = (advfs_mcell_rec_t *)(void *)pg.bsMCA[0].bsMR0;
	CHECK(hdr->type == ADVFS_BSR_XTNTS);
	hdr->type = 200;
	rc |= advfs_rsv_write(&dom, 2, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_dom_read(&dom, 2, MSFS_FAKE_SB_BLK, sb);
	memcpy(&vm, sb + mine, sizeof(vm));
	vm.vdBlkCnt = ADVFS_W32(cnt - 40U);
	memcpy(sb + mine, &vm, sizeof(vm));
	sb[offsetof(advfs_domain_root_t, crc32c)] ^= 1U;
	rc |= advfs_dom_write(&dom, 2, MSFS_FAKE_SB_BLK, sb);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(fsck("-y w1.img w2.img") == 4);
	CHECK(strstr(out, "domain root is damaged, so it cannot be mounted: "
	    "this waits") != NULL);
	CHECK(strstr(out, "sizes was not repaired") != NULL);
	CHECK(sh("cp w1.img g1.img && cp w2.img g2.img") == 0);
	CHECK(fsck("-y w1.img w2.img") == 4);
	CHECK(sh("cmp w1.img g1.img && cmp w2.img g2.img") == 0);
	CHECK(advfs_dom_open(&dom, paths, 2, 0) == ADVFS_E_OK);
	CHECK(advfs_tag_read(&dom, 20, &rec) == ADVFS_E_OK);
	CHECK((ADVFS_R16(rec.u.inuse.seqNo) & ADVFS_TD_IN_USE) != 0);
	CHECK(advfs_dom_read(&dom, 2, MSFS_FAKE_SB_BLK, sb) == ADVFS_E_OK);
	memcpy(&vm, sb + mine, sizeof(vm));
	CHECK(ADVFS_R32(vm.vdBlkCnt) == cnt - 40U);
	advfs_dom_close(&dom);
}

/*
 * The size of volume 2 is in its attributes, in its own entry, and in the table
 * of volume 1.  If some of these are wrong in the same way, no file may be cut
 * off.
 */
static void
wrong_size(void)
{
	static const char *const names[] = { "far" };
	static const uint32_t tags[] = { 20 };
	static const struct {
		const char *what;
		bool attr, attr_bad, own, own_bad, table, brief, far,
		    doubt, near, zero, huge, refused, chain,
		    no_vol, no_cell, max, low, later;
	} t[] = {
		{ .what = "the table and its own entry",
		    .own = true, .table = true },
		{ .what = "the table and the attributes",
		    .attr = true, .table = true },
		{ .what = "its own entry and the attributes, both damaged",
		    .attr = true, .attr_bad = true, .own = true,
		    .own_bad = true },
		{ .what = "the table, and the device is too short",
		    .table = true, .brief = true },
		{ .what = "the table, and the other places are damaged",
		    .attr_bad = true, .own_bad = true, .table = true },
		{ .what = "the table and an extent, on a larger device",
		    .table = true, .far = true },
		{ .what = "the table, and it could be right",
		    .own_bad = true, .table = true, .brief = true,
		    .doubt = true },
		{ .what = "the table, and the others tell none",
		    .own_bad = true, .table = true, .near = true,
		    .zero = true },
		{ .what = "the table, and the attributes have a wrong index",
		    .attr_bad = true, .own_bad = true, .table = true,
		    .near = true },
		{ .what = "the table and damaged attributes, on a huge device",
		    .attr_bad = true, .own_bad = true, .table = true,
		    .near = true, .huge = true, .refused = true },
		{ .what = "all three, two of them damaged, on a huge device",
		    .attr_bad = true, .own = true, .own_bad = true,
		    .table = true, .near = true, .huge = true,
		    .refused = true },
		{ .what = "the table and its own entry, in an extent",
		    .own = true, .table = true, .chain = true },
		{ .what = "the same, and a link to a volume that is not there",
		    .own = true, .table = true, .chain = true, .no_vol = true },
		{ .what = "the same, and a link to a mcell that is not there",
		    .own = true, .table = true, .chain = true,
		    .no_cell = true },
		{ .what = "the table and its own entry, impossible",
		    .own = true, .table = true, .max = true },
		{ .what = "the table and the attributes, impossible",
		    .attr = true, .table = true, .max = true },
		{ .what = "all three, two of them agree, on a huge device",
		    .attr = true, .own = true, .table = true, .near = true,
		    .huge = true, .refused = true, .low = true },
		{ .what = "its own entry, which only counts after a repair",
		    .own = true, .own_bad = true, .brief = true,
		    .later = true },
		{ .what = "its own entry and an extent, on a huge device",
		    .own = true, .huge = true },
	};
	const size_t mine = ADVFS_VOL_MEMBER_TBL_OFF;
	char path[2][64], cmd[128];
	char *const paths[] = { path[0], path[1] };
	uint8_t sb[2][ADVFS_PGSZ];
	advfs_bmt_page_t pg, before;
	advfs_vol_member_t vm;
	advfs_vol_attr_t *va;
	advfs_extent_rec_t *xr;
	advfs_dom_t dom;
	advfs_file_t f;
	uint32_t i, k, cnt, wrong;
	int rc;

	snprintf(path[0], sizeof(path[0]), "%s/w1.img", dir);
	snprintf(path[1], sizeof(path[1]), "%s/w2.img", dir);
	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		printf("== a wrong size: %s\n", t[i].what);
		wrong = ADVFS_W32(t[i].max ? UINT32_MAX : BLK - 100U);
		CHECK(sh("cp clean.img w1.img") == 0);
		CHECK(second_vol("w1.img", "w2.img", true) == ADVFS_E_OK);
		CHECK(list_second("w1.img") == ADVFS_E_OK);
		CHECK(advfs_dom_open(&dom, paths, 2, ADVFS_DOM_RW) ==
		    ADVFS_E_OK);
		cnt = dom.vol[1].vd_blk_cnt;
		rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &before);
		rc |= add_file(&dom, 0, 20, S_IFREG | 0644U, 4, "far\n", true);
		rc |= add_names(&dom, names, tags, 1);
		rc |= file_to_second(&dom, 20, &before);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		CHECK(cnt > BLK + 20U);
		advfs_dom_close(&dom);
		/* The copy also has the root directory of volume 1 */
		CHECK(fsck("-y w1.img w2.img") == 1);
		CHECK(fsck("-n w1.img w2.img") == 0);

		CHECK(advfs_dom_open(&dom, paths, 2, ADVFS_DOM_RW) ==
		    ADVFS_E_OK);
		rc = advfs_dom_read(&dom, 2, MSFS_RESERVED_BLKS, &pg);
		for (k = 0; k < 2U; k++)
			rc |= advfs_dom_read(&dom, k + 1U, MSFS_FAKE_SB_BLK,
			    sb[k]);
		va = advfs_rec_find(&pg.bsMCA[ADVFS_RBMT_ATTR_CELL],
		    ADVFS_BSR_VD_ATTR, sizeof(*va), NULL);
		CHECK(va != NULL);
		if (va == NULL)
			return;
		if (t[i].attr)
			va->vdBlkCnt = wrong;
		if (t[i].attr_bad)
			va->vdIndex = ADVFS_W16(0xffff);
		if (t[i].zero)
			va->vdBlkCnt = 0;
		if (t[i].refused && !t[i].low)
			va->vdBlkCnt = ADVFS_W32(cnt - 40U);
		memcpy(&vm, sb[1] + mine, sizeof(vm));
		if (t[i].own)
			vm.vdBlkCnt = ((t[i].near && !t[i].low) ||
			    t[i].chain || t[i].later) ?
			    ADVFS_W32(cnt - 40U) : wrong;
		if ((t[i].brief && !t[i].later) || (t[i].near && !t[i].own))
			vm.vdIndex = ADVFS_W32(UINT32_MAX);
		memcpy(sb[1] + mine, &vm, sizeof(vm));
		/* With both nothing tells what volume it is */
		if (t[i].own_bad && vm.vdIndex != ADVFS_W32(UINT32_MAX))
			memset(sb[1], 0, 4);
		memcpy(&vm, sb[0] + mine + sizeof(vm), sizeof(vm));
		if (t[i].table)
			vm.vdBlkCnt = t[i].far ? ADVFS_W32(cnt + 40U) :
			    t[i].doubt || t[i].near || t[i].chain ?
			    ADVFS_W32(cnt - 40U) : wrong;
		memcpy(sb[0] + mine + sizeof(vm), &vm, sizeof(vm));
		if (t[i].far || t[i].near || t[i].huge) {
			/* Far fits only into the size that is too large */
			rc |= advfs_rsv_read(&dom, 2, ADVFS_RSV_BMT, PAGE,
			    &before);
			xr = advfs_rec_find(&before.bsMCA[0], ADVFS_BSR_XTNTS,
			    sizeof(*xr), NULL);
			CHECK(xr != NULL);
			if (xr != NULL)
				xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(
				    t[i].near ? cnt - 20U : cnt + 8U);
			rc |= advfs_rsv_write(&dom, 2, ADVFS_RSV_BMT, PAGE,
			    &before);
		}
		/* Without this it could be the right block of the file */
		if (t[i].far || t[i].near)
			rc |= advfs_sbm_modify(&dom, 2, BLK + 20U, 1, false);
		if (t[i].near) {
			rc |= advfs_sbm_modify(&dom, 2, cnt - 20U, 1, true);
		}
		if (t[i].chain)
			rc |= make_chain(&dom, cnt - CHAIN - 10U,
			    t[i].no_vol ? 77 : 2, t[i].no_cell ? 31 : 1);
		if (t[i].huge && !t[i].near)
			rc |= advfs_sbm_modify(&dom, 2, cnt + 8U, 1, true);
		rc |= advfs_dom_write(&dom, 2, MSFS_RESERVED_BLKS, &pg);
		for (k = 0; k < 2U; k++)
			rc |= advfs_dom_write(&dom, k + 1U, MSFS_FAKE_SB_BLK,
			    sb[k]);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		if (t[i].brief) {
			snprintf(cmd, sizeof(cmd), "truncate -s -%u w2.img",
			    8U * ADVFS_PGSZ);
			CHECK(sh(cmd) == 0);
		}

		if (t[i].doubt) {
			/* One place each: only -y may choose */
			CHECK(sh("cp w1.img v1.img && cp w2.img v2.img") == 0);
			CHECK(fsck("-p w1.img w2.img") == 4);
			CHECK(strstr(out, "it is not sure") != NULL);
			CHECK(sh("cmp w1.img v1.img && cmp w2.img v2.img") ==
			    0);
			continue;
		}
		if (t[i].far) {
			CHECK(sh("truncate -s +320K w2.img") == 0);
			/* That can be the right size, and the block of the
			 * file must not be freed */
			cnt += 40U;
			CHECK(fsck("-p w1.img w2.img") == 1);
		}
		/* The bitmap has only one page */
		if (t[i].huge)
			CHECK(sh("truncate -s 1G w2.img") == 0);
		if (t[i].refused) {
			/* None of the sizes can be right */
			CHECK(sh("cp w1.img v1.img && cp w2.img v2.img") == 0);
			CHECK(fsck("-p w1.img w2.img") == 4);
			CHECK(fsck("-y w1.img w2.img") == 4);
			CHECK(sh("cmp w1.img v1.img && cmp w2.img v2.img") ==
			    0);
			continue;
		}

		rc = fsck(t[i].max ? "-p w1.img w2.img" : "-y w1.img w2.img");
		CHECK(rc == 0 || rc == 1 || t[i].brief);
		CHECK(advfs_dom_open(&dom, paths, 2, 0) == ADVFS_E_OK);
		CHECK(dom.vol[1].vd_blk_cnt == cnt);
		if (!t[i].huge) {
			CHECK(advfs_file_open(&dom, 20, &f) == ADVFS_E_OK);
			CHECK(f.map.err == ADVFS_MAP_OK && f.map.nblks ==
			    (t[i].chain ? 1U + CHAIN : 1U) && f.attr.size ==
			    (t[i].chain ? (1U + CHAIN) * ADVFS_PGSZ : 4U));
			advfs_file_close(&f);
		}
		advfs_dom_close(&dom);
		if (!t[i].brief)
			CHECK(fsck("-n w1.img w2.img") == 0);
	}
}

/* The size is not sure, and the storage bitmap does not have the last block of
 * a file, either.  Whatever is chosen, that block must stay. */
static void
doubtful_size(void)
{
#define HUGE	131072U			/* the bitmap is too short for it */
#define LOW	(BLK - 100U)
#define NOIDX	1
#define NOMAGIC	2
	static const char *const names[] = { "far" };
	static const uint32_t tags[] = { 20 };
	/* The large sizes are what is added to the right one */
	static const struct {
		uint32_t dev;
		int far;
		uint32_t attr;
		int attr_add;
		bool attr_bad;
		uint32_t own;
		int own_add, own_bad;
		uint32_t table;
		int table_add;
	} t[] = {
		{ 60, -20, LOW, 0, false, 0, 0, NOIDX, 0, -40 },
		{ 0, -20, LOW, 0, false, 1, 0, 0, 0, -40 },
		{ HUGE, 8, UINT32_MAX, 0, true, LOW, 0, 0, 0, -40 },
		{ 60, 8, LOW, 0, false, 0, 0, NOMAGIC, UINT32_MAX, 0 },
		{ 60, -4, 1, 0, false, LOW, 0, 0, 0, -40 },
		{ HUGE, 8, 1, 0, true, LOW, 0, 0, 0, 0 },
		{ 0, -4, LOW, 0, false, 5, 0, 0, 0, -40 },
		{ 0, -20, LOW, 0, false, 0, -40, NOMAGIC, 0, -25 },
		{ HUGE, 8, LOW, 0, false, 0, -40, NOMAGIC, LOW, 0 },
		/* Two places agree, but one of them is damaged */
		{ HUGE, 8, LOW, 0, false, 0, -113, NOMAGIC, 0, -113 },
	};
	const size_t mine = ADVFS_VOL_MEMBER_TBL_OFF;
	char path[2][64], cmd[128];
	char *const paths[] = { path[0], path[1] };
	uint8_t sb[2][ADVFS_PGSZ];
	advfs_bmt_page_t pg, bmt;
	advfs_vol_member_t vm;
	advfs_vol_attr_t *va;
	advfs_extent_rec_t *xr;
	advfs_dom_t dom;
	advfs_file_t f;
	uint32_t i, k, cnt, far;
	int rc;

	printf("== a size that is not sure\n");
	snprintf(path[0], sizeof(path[0]), "%s/w1.img", dir);
	snprintf(path[1], sizeof(path[1]), "%s/w2.img", dir);
	CHECK(sh("cp clean.img w1.img") == 0);
	CHECK(second_vol("w1.img", "w2.img", true) == ADVFS_E_OK);
	CHECK(list_second("w1.img") == ADVFS_E_OK);
	CHECK(advfs_dom_open(&dom, paths, 2, ADVFS_DOM_RW) == ADVFS_E_OK);
	cnt = dom.vol[1].vd_blk_cnt;
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &bmt);
	rc |= add_file(&dom, 0, 20, S_IFREG | 0644U, 4, "far\n", true);
	rc |= add_names(&dom, names, tags, 1);
	rc |= file_to_second(&dom, 20, &bmt);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-y w1.img w2.img") == 1);
	CHECK(sh("cp w1.img d1.img && cp w2.img d2.img") == 0);
	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		/* 1: none at all */
#define SIZE(v, add) ADVFS_W32((v) == 1U ? 0 : (v) != 0 ? (v) : \
	cnt + (uint32_t)(add))
		CHECK(sh("cp d1.img w1.img && cp d2.img w2.img") == 0);
		CHECK(advfs_dom_open(&dom, paths, 2, ADVFS_DOM_RW) ==
		    ADVFS_E_OK);
		rc = advfs_dom_read(&dom, 2, MSFS_RESERVED_BLKS, &pg);
		for (k = 0; k < 2U; k++)
			rc |= advfs_dom_read(&dom, k + 1U, MSFS_FAKE_SB_BLK,
			    sb[k]);
		va = advfs_rec_find(&pg.bsMCA[ADVFS_RBMT_ATTR_CELL],
		    ADVFS_BSR_VD_ATTR, sizeof(*va), NULL);
		rc |= advfs_rsv_read(&dom, 2, ADVFS_RSV_BMT, PAGE, &bmt);
		xr = advfs_rec_find(&bmt.bsMCA[0], ADVFS_BSR_XTNTS,
		    sizeof(*xr), NULL);
		CHECK(va != NULL && xr != NULL);
		if (va == NULL || xr == NULL)
			return;
		va->vdBlkCnt = SIZE(t[i].attr, t[i].attr_add);
		if (t[i].attr_bad)
			va->vdIndex = ADVFS_W16(0xffff);
		memcpy(&vm, sb[1] + mine, sizeof(vm));
		vm.vdBlkCnt = SIZE(t[i].own, t[i].own_add);
		if (t[i].own_bad == NOIDX)
			vm.vdIndex = ADVFS_W32(UINT32_MAX);
		memcpy(sb[1] + mine, &vm, sizeof(vm));
		if (t[i].own_bad == NOMAGIC)
			memset(sb[1], 0, 4);
		memcpy(&vm, sb[0] + mine + sizeof(vm), sizeof(vm));
		vm.vdBlkCnt = SIZE(t[i].table, t[i].table_add);
		memcpy(sb[0] + mine + sizeof(vm), &vm, sizeof(vm));
		far = cnt + (uint32_t)t[i].far;
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(far);
		rc |= advfs_rsv_write(&dom, 2, ADVFS_RSV_BMT, PAGE, &bmt);
		rc |= advfs_sbm_modify(&dom, 2, BLK + 20U, 1, false);
		rc |= advfs_dom_write(&dom, 2, MSFS_RESERVED_BLKS, &pg);
		for (k = 0; k < 2U; k++)
			rc |= advfs_dom_write(&dom, k + 1U, MSFS_FAKE_SB_BLK,
			    sb[k]);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		snprintf(cmd, sizeof(cmd), "truncate -s %u w2.img",
		    (t[i].dev == HUGE ? HUGE : cnt + t[i].dev) * ADVFS_PGSZ);
		CHECK(sh(cmd) == 0);

		CHECK(sh("cp w1.img v1.img && cp w2.img v2.img") == 0);
		CHECK(fsck("-p w1.img w2.img") == 4);
		CHECK(sh("cmp w1.img v1.img && cmp w2.img v2.img") == 0);
		rc = fsck("-y w1.img w2.img");
		if (rc == 4) {
			CHECK(sh("cmp w1.img v1.img && cmp w2.img v2.img") ==
			    0);
			continue;
		}
		CHECK(rc == 1);
		CHECK(advfs_dom_open(&dom, paths, 2, 0) == ADVFS_E_OK);
		CHECK(dom.vol[1].vd_blk_cnt > far);
		CHECK(advfs_file_open(&dom, 20, &f) == ADVFS_E_OK);
		CHECK(f.map.err == ADVFS_MAP_OK && f.map.nblks == 1U &&
		    f.map.run[0].blk == far && f.attr.size == 4);
		advfs_file_close(&f);
		advfs_dom_close(&dom);
		CHECK(fsck("-n w1.img w2.img") == 0);
	}
#undef SIZE
#undef HUGE
#undef LOW
#undef NOIDX
#undef NOMAGIC
}

/* A domain of two volumes, where the second can be of another one */
static void
test_foreign(void)
{
	advfs_domain_root_t dr;
	advfs_domain_attr_t *da;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t i;
	int rc;

	printf("== a volume of another domain\n");
	CHECK(sh("cp a.img f1.img") == 0);
	CHECK(second_vol("f1.img", "f2.img", true) == ADVFS_E_OK);
	CHECK(second_vol("f1.img", "f3.img", false) == ADVFS_E_OK);
	CHECK(list_second("f1.img") == ADVFS_E_OK);
	CHECK(fsck("-y f1.img f2.img") <= 1);
	CHECK(fsck("f1.img f2.img") == 0);
	/* With a good domain root, and with one that -p does not repair */
	for (i = 0; i < 2; i++) {
		if (i == 1) {
			CHECK(open_dom(&dom, "f1.img") == ADVFS_E_OK);
			rc = advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, &pg);
			memcpy(&dr, &pg, sizeof(dr));
			dr.ods_version = ADVFS_W32(77);
			memcpy(&pg, &dr, sizeof(dr));
			rc |= advfs_dom_write(&dom, 1, MSFS_FAKE_SB_BLK, &pg);
			CHECK(rc == ADVFS_E_OK &&
			    advfs_dom_commit(&dom) == ADVFS_E_OK);
			advfs_dom_close(&dom);
		}
		CHECK(sh("cp f1.img w1.img && cp f3.img w3.img") == 0);
		CHECK(fsck("f1.img f3.img") == 8);
		CHECK(strstr(out, "part of another domain") != NULL);
		CHECK(fsck("-p f1.img f3.img") == 8);
		CHECK(fsck("-y f1.img f3.img") == 8);
		CHECK(sh(ADVFSDB_PATH " --rw -V f3.img f1.img "
		    "repair tag 2 uid 77") == 1);
		CHECK(strstr(out, "f3.img is not a volume of the same domain")
		    != NULL);
		CHECK(sh("cmp f1.img w1.img && cmp f3.img w3.img") == 0);
	}
	CHECK(sh(ADVFSDB_PATH " --rw -V f2.img f1.img repair tag 2 uid 0") ==
	    0);
	CHECK(fsck("-y f1.img f2.img") == 1);
	CHECK(fsck("f1.img f2.img") == 0);

	/* The id in the RBMT is wrong, says the second volume */
	CHECK(open_dom(&dom, "f1.img") == ADVFS_E_OK);
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &pg);
	da = advfs_rec_find(&pg.bsMCA[ADVFS_RBMT_ATTR_CELL],
	    ADVFS_BSR_DMN_ATTR, sizeof(*da), NULL);
	CHECK(rc == ADVFS_E_OK && da != NULL);
	if (da != NULL)
		((uint8_t *)&da->bfDomainId)[0] ^= 1U;
	rc = advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("f1.img f2.img") == 4);
	CHECK(fsck("-y f1.img f2.img") == 1);
	CHECK(fsck("f1.img f2.img") == 0);
}

#define ZERO_ROOT(img, bs, n) "dd if=/dev/zero of=" img " bs=" bs " seek=" n \
	" count=1 conv=notrunc"

/* Take all mcells of files from volume 2, so that it is empty */
static int
no_cells(const char *name)
{
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t p, k;
	int rc = ADVFS_E_OK;

	if (open_dom(&dom, name) != ADVFS_E_OK)
		return ADVFS_E_IO;
	for (p = 0; p < dom.vol[0].rsv[ADVFS_RSV_BMT].npages; p++) {
		rc |= advfs_rsv_read(&dom, 2, ADVFS_RSV_BMT, p, &pg);
		for (k = 0; k < ADVFS_BSPG_CELLS; k++) {
			if (ADVFS_R32(pg.bsMCA[k].tag.num) < 0x80000000U)
				memset(&pg.bsMCA[k].tag, 0,
				    sizeof(pg.bsMCA[k].tag));
		}
		rc |= advfs_rsv_write(&dom, 2, ADVFS_RSV_BMT, p, &pg);
	}
	rc |= advfs_dom_commit(&dom);
	advfs_dom_close(&dom);
	return rc;
}

/* Change the index in entry i of the volume table */
static int
set_member(const char *name, uint32_t i, uint32_t vd)
{
	const size_t at = ADVFS_VOL_MEMBER_TBL_OFF + i *
	    sizeof(advfs_vol_member_t);
	uint8_t sb[ADVFS_PGSZ];
	advfs_vol_member_t vm;
	advfs_dom_t dom;
	int rc;

	if (open_dom(&dom, name) != ADVFS_E_OK)
		return ADVFS_E_IO;
	rc = advfs_dom_read(&dom, dom.vol[0].vd, MSFS_FAKE_SB_BLK, sb);
	memcpy(&vm, sb + at, sizeof(vm));
	vm.vdIndex = ADVFS_W32(vd);
	memcpy(sb + at, &vm, sizeof(vm));
	rc |= advfs_dom_write(&dom, dom.vol[0].vd, MSFS_FAKE_SB_BLK, sb);
	rc |= advfs_dom_commit(&dom);
	advfs_dom_close(&dom);
	return rc;
}

/* A file without a tag and a name is no deleted one just because its block is
 * in the map of another file, if that one has blocks of a third file as well */
static void
test_clash(void)
{
	static const uint32_t tags[] = { 10, 11 };
	static const char *const names[] = { "wide", "good" };
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	int rc;

	printf("== a file whose block is in a wrong map\n");
	CHECK(sh("cp clean.img t.img") == 0);
	CHECK(open_dom(&dom, "t.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 3 * ADVFS_PGSZ, "wide\n",
	    true);
	rc |= add_file(&dom, 1, 11, S_IFREG | 0644U, 5, "good\n", true);
	rc |= add_file(&dom, 2, 12, S_IFREG | 0644U, 5, "lost\n", false);
	rc |= add_names(&dom, names, tags, 2);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(3);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-n t.img") == 4);
	CHECK(strstr(out, "tag 12 does not lead to its file") != NULL);
	CHECK(fsck("-y t.img") == 1);
	CHECK(fsck("--strict t.img") == 0);
	CHECK(sh("rm -rf q0 && mkdir q0") == 0);
	(void)fsck("-S q0 t.img");
	CHECK(sh("grep -qax lost \"$(find q0 -name '#12')\"") == 0);
	CHECK(sh("grep -qax good \"$(find q0 -name good)\"") == 0);
}

/* The same with a file that cannot be read: its blocks are not known then, and
 * the files are not all opened again for each one without a tag */
static void
test_clash_unread(void)
{
	static const uint32_t tags[] = { 10, 11 };
	static const char *const names[] = { "wide", "good" };
	advfs_extent_rec_t *xr;
	advfs_tag_record_t rec;
	advfs_bmt_page_t pg;
	uint32_t i, hits[2];
	const char *p;
	advfs_dom_t dom;
	char cmd[1024];
	uint32_t blk = 0;
	int rc;

	printf("== files whose blocks are in a wrong map, and one is unreadable\n");
	for (i = 0; i < 2U; i++) {
		CHECK(sh("cp clean.img t.img") == 0);
		CHECK(open_dom(&dom, "t.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 9 * ADVFS_PGSZ,
		    "wide\n", true);
		rc |= add_file(&dom, 1, 11, S_IFREG | 0644U, 5, "good\n", true);
		rc |= add_file(&dom, 2, 12, S_IFREG | 0644U, 5, "lost\n", false);
		if (i > 0) {
			rc |= add_file(&dom, 3, 13, S_IFREG | 0644U, 5,
			    "lost\n", false);
			rc |= add_file(&dom, 4, 14, S_IFREG | 0644U, 5,
			    "lost\n", false);
			rc |= add_file(&dom, 5, 15, S_IFREG | 0644U, 5,
			    "lost\n", false);
		}
		rc |= add_names(&dom, names, tags, 2);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(9);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		/* A file in another page of the BMT */
		memset(&rec, 0, sizeof(rec));
		rec.u.inuse.seqNo = ADVFS_W16(ADVFS_TD_IN_USE | 1U);
		rec.u.inuse.vdIndex = ADVFS_W16(1);
		rec.u.inuse.bfMCId.page = PAGE + 1U;
		rc |= advfs_tag_write(&dom, 20, &rec);
		blk = dom.vol[0].rsv[ADVFS_RSV_BMT].run[0].blk + PAGE + 1U;
		CHECK(dom.vol[0].rsv[ADVFS_RSV_BMT].run[0].cnt > PAGE + 1U);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		snprintf(cmd, sizeof(cmd), "FAULT_PAGE=%u LD_PRELOAD=%s %s -n "
		    "t.img", blk, FAULT_PATH, FSCK_PATH);
		CHECK(sh(cmd) == 8);
		for (p = out, hits[i] = 0; (p = strstr(p, "io_fault")) != NULL;
		    p++)
			hits[i]++;
	}
	printf("%u and %u reads failed\n", hits[0], hits[1]);
	CHECK(hits[0] > 0 && hits[0] == hits[1]);
}

/*
 * The superblock of volume 2 is destroyed, with its copy of the domain root and
 * its entry of the volume table.  Nothing tells for sure what disk this is, so
 * nothing is written, and the owner has to do it.
 */
static void
test_second_super(void)
{
	static const char *const names[] = { "one", "two", "three" };
	static const uint32_t tags[] = { 20, 21, 22 };
	static const char lost[] = "volume 2: the superblock of ";
	static const char entry[] = "volume 2: its entry of the volume table "
	    "is damaged";
	static const struct {
		const char *what, *cmd, *say;
		bool empty, other, unlisted, index;
		int check, preen, all;
	} t[] = {
		{ .what = "zeros", .say = lost, .check = 8, .preen = 8,
		    .all = 8 },
		{ .what = "junk", .cmd = "head -c 8192 /dev/zero | tr '\\0' x "
		    "| dd of=s2.img bs=8192 seek=16 conv=notrunc",
		    .say = lost, .check = 8, .preen = 8, .all = 8 },
		{ .what = "zeros, and the volume is empty", .empty = true,
		    .say = lost, .check = 8, .preen = 8, .all = 8 },
		{ .what = "zeros, and it is not in the table of volume 1",
		    .empty = true, .unlisted = true, .say = lost, .check = 8,
		    .preen = 8, .all = 8 },
		/* This still has the id and the uuid of the domain */
		{ .what = "only the magic number and its entry", .empty = true,
		    .cmd = "dd if=/dev/zero of=s2.img bs=4 seek=32768 count=1 "
		    "conv=notrunc && dd if=/dev/zero of=s2.img bs=4 seek=%u "
		    "count=%u conv=notrunc", .say = lost, .check = 8,
		    .preen = 8, .all = 8 },
		{ .what = "only its copy of the domain root",
		    .cmd = "dd if=/dev/zero of=s2.img bs=4 seek=32768 count=1 "
		    "conv=notrunc", .say = "volume 2: its copy of the domain "
		    "root is damaged", .check = 4, .preen = 1, .all = 1 },
		{ .what = "that of another domain", .other = true,
		    .cmd = "true", .say = "is part of another domain",
		    .check = 8, .preen = 8, .all = 8 },
		{ .what = "a disk with nothing on it",
		    .cmd = "dd if=/dev/zero of=s2.img bs=8192 count=8192 "
		    "conv=notrunc", .say = "this is not an AdvFS volume",
		    .check = 8, .preen = 8, .all = 8 },
		{ .what = "only the entry of the volume table",
		    .cmd = "dd if=/dev/zero of=s2.img bs=4 seek=%u count=%u "
		    "conv=notrunc", .say = entry, .check = 4, .preen = 1,
		    .all = 1 },
		{ .what = "only a wrong index in this entry", .index = true,
		    .cmd = "true", .say = entry, .check = 4, .preen = 1,
		    .all = 1 },
	};
	char path[2][64], cmd[200];
	char *const paths[] = { path[0], path[1] };
	advfs_domain_root_t dr, first;
	advfs_vol_member_t vm;
	advfs_bmt_page_t before;
	uint8_t sb[ADVFS_PGSZ];
	advfs_dom_t dom;
	advfs_file_t f;
	uint32_t i, k;
	int rc;

	snprintf(path[0], sizeof(path[0]), "%s/s1.img", dir);
	snprintf(path[1], sizeof(path[1]), "%s/s2.img", dir);
	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		printf("== the superblock of volume 2: %s\n", t[i].what);
		CHECK(sh("cp clean.img s1.img") == 0);
		CHECK(second_vol("s1.img", "s2.img", true) == ADVFS_E_OK);
		CHECK(no_cells("s2.img") == ADVFS_E_OK);
		if (!t[i].unlisted)
			CHECK(list_second("s1.img") == ADVFS_E_OK);
		CHECK(advfs_dom_open(&dom, paths, 2, ADVFS_DOM_RW) ==
		    ADVFS_E_OK);
		rc = ADVFS_E_OK;
		if (!t[i].empty) {
			rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE,
			    &before);
			for (k = 0; k < 3U; k++)
				rc |= add_file(&dom, k, tags[k], S_IFREG |
				    0644U, 4, "one\n", true);
			rc |= add_names(&dom, names, tags, 3);
			rc |= files_to_second(&dom, 20, 3, &before);
		}
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		if (!t[i].unlisted) {
			CHECK(fsck("-y s1.img s2.img") <= 1);
			CHECK(fsck("--strict s1.img s2.img") == 0);
		}
		if (t[i].other)
			CHECK(second_vol("s1.img", "s2.img", false) ==
			    ADVFS_E_OK);
		snprintf(cmd, sizeof(cmd), t[i].cmd != NULL ? t[i].cmd :
		    ZERO_ROOT("s2.img", "8192", "16"),
		    (unsigned)(MSFS_FAKE_SB_BLK * ADVFS_PGSZ +
		    ADVFS_VOL_MEMBER_TBL_OFF) / 4U,
		    (unsigned)sizeof(advfs_vol_member_t) / 4U);
		CHECK(sh(cmd) == 0);
		if (t[i].index)
			CHECK(set_member("s2.img", 0, 3) == ADVFS_E_OK);
		CHECK(sh("cp s1.img g1.img && cp s2.img g2.img") == 0);

		CHECK(fsck("-n s1.img s2.img") == t[i].check);
		CHECK(strstr(out, t[i].say) != NULL);
		/* The order of the volumes does not matter if they tell it */
		if (t[i].check == 4 && t[i].all == 1) {
			CHECK(fsck("-n s2.img s1.img") == 4);
			CHECK(strstr(out, t[i].say) != NULL);
		}
		CHECK(fsck("-p s1.img s2.img") == t[i].preen);
		if (t[i].preen != 1)
			CHECK(sh("cmp s1.img g1.img && cmp s2.img g2.img") ==
			    0);
		else
			CHECK(fsck("s1.img s2.img") == 0);
		/* With a damaged root on volume 1 as well: its version, or the
		 * block of the RBMT */
		for (k = 0; k < 2U; k++) {
			CHECK(sh("cp g1.img s1.img && cp g2.img s2.img") == 0);
			snprintf(cmd, sizeof(cmd), "printf '\\377\\377' | dd "
			    "of=s1.img bs=1 seek=%u conv=notrunc && "
			    "cp s1.img h1.img", (unsigned)MSFS_FAKE_SB_BLK *
			    ADVFS_PGSZ + (k == 0 ? 4U : 32U));
			CHECK(sh(cmd) == 0);
			rc = t[i].check == 8 ? 8 : 4;
			CHECK(fsck("-n s1.img s2.img") == rc);
			CHECK((strstr(out, lost) != NULL) == (t[i].say == lost));
			CHECK((strstr(out, "is destroyed, see above") !=
			    NULL) == (t[i].say == lost));
			CHECK(fsck("-p s1.img s2.img") == rc);
			CHECK(sh("cmp s1.img h1.img && cmp s2.img g2.img") ==
			    0);
		}
		CHECK(sh("cp g1.img s1.img && cp g2.img s2.img") == 0);
		CHECK(fsck("-y s1.img s2.img") == t[i].all);
		if (t[i].all != 1) {
			CHECK(sh("cmp s1.img g1.img && cmp s2.img g2.img") ==
			    0);
			if (t[i].say != lost || t[i].unlisted)
				continue;
			/* What the manual says for somebody who knows it */
			CHECK(sh("dd if=s1.img of=s2.img bs=8192 skip=16 "
			    "seek=16 count=1 conv=notrunc") == 0);
			CHECK(fsck("-y s1.img s2.img") == 1);
		}
		CHECK(fsck("--strict s1.img s2.img") == 0);
		CHECK(advfs_dom_open(&dom, paths, 2, 0) == ADVFS_E_OK);
		CHECK(advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, sb) ==
		    ADVFS_E_OK);
		memcpy(&first, sb, sizeof(first));
		CHECK(advfs_dom_read(&dom, 2, MSFS_FAKE_SB_BLK, sb) ==
		    ADVFS_E_OK);
		memcpy(&dr, sb, sizeof(dr));
		memcpy(&vm, sb + ADVFS_VOL_MEMBER_TBL_OFF, sizeof(vm));
		CHECK(advfs_domain_root_validate(&dr) == ADVFS_E_OK &&
		    memcmp(&dr.domain_uuid, &first.domain_uuid,
		    sizeof(dr.domain_uuid)) == 0);
		CHECK(advfs_vol_member_validate(&vm, 0) == ADVFS_E_OK &&
		    ADVFS_R32(vm.vdIndex) == 2U && ADVFS_R32(vm.vdBlkCnt) ==
		    dom.vol[1].vd_blk_cnt && memcmp(&vm.vdMntId, &dr.domain_id,
		    sizeof(vm.vdMntId)) == 0);
		if (!t[i].empty) {
			CHECK(advfs_file_open(&dom, 20, &f) == ADVFS_E_OK);
			CHECK(f.map.err == ADVFS_MAP_OK && f.map.nblks == 1 &&
			    f.cell.vd == 2);
			advfs_file_close(&f);
		}
		advfs_dom_close(&dom);
	}
}

/* The first mcell of the root directory does not tell that it is one, and the
 * tag directory does not have it */
static int
lose_root(advfs_dom_t *dom, bool cell)
{
	advfs_tag_record_t rec;
	advfs_bmt_page_t pg;
	advfs_file_t f;
	int rc;

	rc = advfs_file_open(dom, ADVFS_TAG_ROOT, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	advfs_file_close(&f);
	memset(&rec, 0, sizeof(rec));
	rc = advfs_tag_write(dom, ADVFS_TAG_ROOT, &rec);
	if (cell) {
		rc |= advfs_rsv_read(dom, 1, ADVFS_RSV_BMT, f.cell.page, &pg);
		memset(&pg.bsMCA[f.cell.cell].tag, 0,
		    sizeof(pg.bsMCA[f.cell.cell].tag));
		rc |= advfs_rsv_write(dom, 1, ADVFS_RSV_BMT, f.cell.page, &pg);
	}
	return rc;
}

/* Without the domain root no module mounts the domain.  With it, but for too
 * few volumes, it would be mounted without the others. */
static void
test_no_root(void)
{
	advfs_domain_root_t dr, old;
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	char cmd[400];
	uint32_t i;

	printf("== without the domain root\n");
	CHECK(sh("cp clean.img u.img && " ZERO_ROOT("u.img", "8192", "16")) ==
	    0);
	CHECK(fsck("u.img") == 4);
	CHECK(strstr(out, "the domain root is missing") != NULL);
	CHECK(sh("cp u.img w.img") == 0);
	CHECK(fsck("-p u.img") == 4);
	CHECK(sh("cmp u.img w.img") == 0);
	CHECK(fsck("-y u.img") == 1);
	CHECK(fsck("--strict u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	CHECK(dom.vol[0].io.read(dom.vol[0].io.ctx,
	    (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ, &dr, sizeof(dr)) == 0);
	CHECK(advfs_domain_root_validate(&dr) == ADVFS_E_OK &&
	    ADVFS_R32(dr.vd_count) == 1);
	advfs_dom_close(&dom);

	/* The BMT can say version 3, but there is no root for that */
	CHECK(sh("cp clean.img u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) == ADVFS_E_OK);
	pg.megaVersion = 3;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) == ADVFS_E_OK &&
	    advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh(ZERO_ROOT("u.img", "8192", "16")) == 0);
	CHECK(fsck("-y u.img") == 1);
	CHECK(fsck("u.img") == 0);

	/* Only its magic number is lost */
	CHECK(sh("cp clean.img u.img && " ZERO_ROOT("u.img", "4", "32768")) ==
	    0);
	CHECK(fsck("-p u.img") == 1);
	CHECK(sh("cmp u.img clean.img") == 0);

	/* Two volumes; a tag tells of the second one */
	CHECK(second_vol("clean.img", "u2.img", true) == ADVFS_E_OK);
	CHECK(second_vol("clean.img", "u3.img", false) == ADVFS_E_OK);
	CHECK(sh("cp clean.img u.img") == 0);
	CHECK(list_second("u.img") == ADVFS_E_OK);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	memset(&rec, 0, sizeof(rec));
	rec.u.inuse.seqNo = ADVFS_W16(ADVFS_TD_IN_USE | 1U);
	rec.u.inuse.vdIndex = ADVFS_W16(2);
	CHECK(advfs_tag_write(&dom, 30, &rec) == ADVFS_E_OK &&
	    advfs_dom_commit(&dom) == ADVFS_E_OK);
	CHECK(dom.vol[0].io.read(dom.vol[0].io.ctx,
	    (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ, &old, sizeof(old)) == 0);
	advfs_dom_close(&dom);
	CHECK(sh("cp u.img v.img") == 0);
	/* All of it is lost, or only the root and not the volume table */
	for (i = 0; i < 2U; i++) {
		CHECK(sh(i == 0 ? "cp v.img u.img && "
		    ZERO_ROOT("u.img", "8192", "16") : "cp v.img u.img && "
		    ZERO_ROOT("u.img", "64", "2048")) == 0);
		CHECK(sh("cp u.img w.img && cp u2.img w2.img") == 0);
		CHECK(fsck("-y u.img") == 8);
		CHECK(strstr(out, "volume 2 of the domain was not given") !=
		    NULL);
		CHECK(fsck("-y u.img u3.img") == 8);
		CHECK(sh("cmp u.img w.img && cmp u2.img w2.img") == 0);
		CHECK(fsck("-y u.img w2.img") == 1);
		CHECK(fsck("u.img w2.img") == 0);
		CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
		CHECK(dom.vol[0].io.read(dom.vol[0].io.ctx,
		    (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ, &dr,
		    sizeof(dr)) == 0);
		CHECK(memcmp(&dr, &old, sizeof(dr)) == 0);
		advfs_dom_close(&dom);
	}

	/* The copy of the root on volume 2 */
	for (i = 0; i < 2U; i++) {
		CHECK(sh("cp v.img u.img && cp u2.img w2.img && "
		    ZERO_ROOT("w2.img", "64", "2048")) == 0);
		CHECK(i == 0 || sh(ZERO_ROOT("u.img", "64", "2048")) == 0);
		CHECK(sh("cp u.img w.img && cp w2.img w3.img") == 0);
		CHECK(fsck("u.img w2.img") == 4);
		CHECK(fsck("-y u.img w2.img") == (i == 0 ? 1 : 4));
		if (i == 0) {
			CHECK(strstr(out, "volume 2: its copy") != NULL);
			CHECK(fsck("u.img w2.img") == 0);
			CHECK(sh("cmp -s w2.img w3.img") == 1);
		} else {
			/* Nobody knows the uuid any more */
			CHECK(strstr(out, "no other volume has a good one") !=
			    NULL);
			CHECK(sh("cmp u.img w.img && cmp w2.img w3.img") == 0);
		}
	}

	/* The uuid of volume 1 is damaged.  The good one of volume 2 stays. */
	CHECK(sh("cp v.img u.img && cp u2.img w2.img") == 0);
	/* This byte of a random UUID is never an X */
	snprintf(cmd, sizeof(cmd), "printf X | dd of=u.img bs=1 seek=%zu "
	    "conv=notrunc", MSFS_FAKE_SB_BLK * (size_t)ADVFS_PGSZ +
	    offsetof(advfs_domain_root_t, domain_uuid) + 6U);
	CHECK(sh(cmd) == 0);
	CHECK(fsck("-n u.img w2.img") == 4);
	CHECK(strstr(out, "the UUID is not that of the other volumes") !=
	    NULL);
	CHECK(fsck("-y u.img w2.img") == 1);
	CHECK(fsck("-n u.img w2.img") == 0);
	/* The superblock is at block 16 */
	CHECK(sh("cmp -i 131072 -n 8192 u2.img w2.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	CHECK(dom.vol[0].io.read(dom.vol[0].io.ctx,
	    (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ, &dr, sizeof(dr)) == 0);
	CHECK(memcmp(&dr, &old, sizeof(dr)) == 0);
	advfs_dom_close(&dom);
	check_unread("u.img", "w2.img");
	leak_on_other("u.img", "w2.img");

	/* Only the magic number and the entry of volume 2 are lost.  The number
	 * of volumes in the root is still right. */
	CHECK(sh("cp v.img u.img && " ZERO_ROOT("u.img", "4", "32768")) == 0);
	snprintf(cmd, sizeof(cmd), "dd if=/dev/zero of=u.img bs=4 seek=%u "
	    "count=%u conv=notrunc", (unsigned)(MSFS_FAKE_SB_BLK * ADVFS_PGSZ +
	    ADVFS_VOL_MEMBER_TBL_OFF + sizeof(advfs_vol_member_t)) / 4U,
	    (unsigned)sizeof(advfs_vol_member_t) / 4U);
	CHECK(sh(cmd) == 0);
	CHECK(sh("cp u.img w.img && cp u2.img w2.img") == 0);
	CHECK(fsck("u.img") == 8);
	CHECK(fsck("-y u.img") == 8);
	CHECK(strstr(out, "the domain has 2 volumes, but only 1") != NULL);
	CHECK(sh("cmp u.img w.img") == 0);

	/* The same with a wrong checksum: the number of volumes is not made
	 * smaller, and one that is too small is not taken for right */
	/* This byte of a random UUID is never an X */
	snprintf(cmd + strlen(cmd), sizeof(cmd) - strlen(cmd), " && "
	    "printf X | dd of=u.img bs=1 seek=%zu conv=notrunc",
	    MSFS_FAKE_SB_BLK * (size_t)ADVFS_PGSZ +
	    offsetof(advfs_domain_root_t, domain_uuid) + 6U);
	for (i = 0; i < 2U; i++) {
		CHECK(sh("cp v.img u.img") == 0 && sh(cmd) == 0);
		CHECK(sh("cp u.img w.img") == 0);
		CHECK(fsck("-y u.img") == 8);
		CHECK(strstr(out, "wrong checksum") != NULL);
		CHECK(strstr(out, "a volume of the domain was not given") !=
		    NULL);
		CHECK(sh("cmp u.img w.img") == 0);
		snprintf(cmd + strlen(cmd), sizeof(cmd) - strlen(cmd), " && "
		    "printf '\\001' | dd of=u.img bs=1 seek=%zu conv=notrunc",
		    MSFS_FAKE_SB_BLK * (size_t)ADVFS_PGSZ +
		    offsetof(advfs_domain_root_t, vd_count));
	}

	/* No tag tells of it, only the map of a file that also has attributes
	 * here, on a page with a damaged header */
	CHECK(sh("cp clean.img u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	CHECK(add_file(&dom, 0, 20, S_IFREG | 0644U, 5, "file\n", true) ==
	    ADVFS_E_OK);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	pg.bsMCA[0].nextVdIndex = ADVFS_W16(1);
	pg.bsMCA[0].nextMCId.page = PAGE;
	pg.bsMCA[0].nextMCId.cell = 1;
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr != NULL) {
		xr->chainVdIndex = ADVFS_W32(2);
		xr->chainMCId.page = 0;
		xr->chainMCId.cell = 5;
	}
	pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS + 1U);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh(ZERO_ROOT("u.img", "8192", "16") " && cp u.img w.img") == 0);
	CHECK(fsck("-y u.img") == 8);
	CHECK(strstr(out, "volume 2 of the domain was not given") != NULL);
	CHECK(sh("cmp u.img w.img") == 0);
#undef ZERO_ROOT
}

/*
 * Tags that do not lead to their files: the root directory, a directory and a
 * file, with what a damaged page can have.  The files are all there.
 */
static void
test_tags(void)
{
	static const uint32_t tags[] = { ADVFS_TAG_FILESET, ADVFS_TAG_ROOT,
	    20, 21 };
	static const char *const names[] = { "dir", "file" };
	static const uint8_t junk[][8] = {
		{ 0 },
		{ 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },
		{ 0x01, 0x80, 0x01, 0, 0, 0x05, 0, 0 },	/* another mcell */
		{ 0x01, 0 },			/* free, used once */
	};
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	advfs_tdir_pg_t td;
	advfs_dom_t dom;
	advfs_file_t f;
	uint32_t i, k;
	int rc;

	printf("== damaged tags\n");
	CHECK(sh("cp clean.img t.img") == 0);
	CHECK(open_dom(&dom, "t.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 20, S_IFDIR | 0755U, 0, "", true);
	rc |= add_file(&dom, 1, 21, S_IFREG | 0644U, 5, "file\n", true);
	rc |= add_names(&dom, names, tags + 2, 2);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	(void)fsck("-y t.img");
	CHECK(fsck("--strict t.img") == 0);
	for (k = 0; k < 4U * 5U; k++) {
		CHECK(sh("cp t.img u.img") == 0);
		CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
		memcpy(&rec, junk[k / 5U], sizeof(rec));
		for (i = 0; i < 4U; i++) {
			/* One of them, or all */
			if (k % 5U == i || k % 5U == 4U)
				CHECK(advfs_tag_write(&dom, tags[i], &rec) ==
				    ADVFS_E_OK);
		}
		CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(fsck("u.img") == 4);
		CHECK(strstr(out, "is damaged, its file starts at") != NULL);
		CHECK(fsck("-p u.img") == 1);
		CHECK(fsck("--strict u.img") == 0);
		CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
		CHECK(advfs_path_lookup(&dom, "/dir", &i) == ADVFS_E_OK &&
		    i == 20);
		CHECK(advfs_path_lookup(&dom, "/file", &i) == ADVFS_E_OK &&
		    i == 21);
		rc = advfs_file_open(&dom, 21, &f);
		CHECK(rc == ADVFS_E_OK && f.map.npages == 1);
		if (rc == ADVFS_E_OK)
			advfs_file_close(&f);
		advfs_dom_close(&dom);
	}

	/* Neither a name nor the tag lead to a file: nobody can tell why, so
	 * only -y does something, and that saves it */
	CHECK(sh("cp t.img u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	rc = add_file(&dom, 2, 22, S_IFREG | 0644U, 5, "lost\n", false);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh("cp u.img w.img") == 0);
	CHECK(fsck("-p u.img") == 4);
	CHECK(strstr(out, "tag 22 does not lead to its file") != NULL);
	CHECK(sh("cmp u.img w.img") == 0);
	CHECK(fsck("-y u.img") == 1);
	CHECK(fsck("--strict u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	CHECK(advfs_path_lookup(&dom, "/lost+found/#22", &i) == ADVFS_E_OK &&
	    i == 22);
	advfs_dom_close(&dom);

	/* A mcell of a file that was deleted does not bring it back */
	CHECK(sh("cp t.img u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	nlink = 0;
	rc = add_file(&dom, 2, 22, S_IFREG | 0644U, 5, "gone\n", false);
	nlink = 1;
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	(void)fsck("-y u.img");
	CHECK(strstr(out, "tag 22") == NULL);
	CHECK(fsck("--strict u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	CHECK(advfs_file_open(&dom, 22, &f) != ADVFS_E_OK);
	advfs_dom_close(&dom);

	/* Nor does that of a file that fsck itself gave up */
	CHECK(sh("cp clean.img u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 20, S_IFLNK | 0777U, 0, "", true);
	rc |= add_names(&dom, names, tags + 2, 1);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-y u.img") == 1);
	CHECK(strstr(out, "symlink 20 has lost its target") != NULL);
	CHECK(fsck("--strict u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	CHECK(advfs_path_lookup(&dom, "/dir", &i) != ADVFS_E_OK);
	advfs_dom_close(&dom);

	/* A tag directory with a hole does not stop the repair of a tag */
	CHECK(sh("cp t.img u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_TAGDIR, 0, &td) ==
	    ADVFS_E_OK);
	td.tMapA[0].u.anchor.unInitPg = 0;	/* what the map has */
	memset(&td.tMapA[ADVFS_TAG_ROOT], 0xff, sizeof(td.tMapA[0]));
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_TAGDIR, 0, &td) ==
	    ADVFS_E_OK);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) == ADVFS_E_OK);
	xr = advfs_rec_find(&pg.bsMCA[ADVFS_RSV_TAGDIR], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	CHECK(xr != NULL && ADVFS_R16(xr->firstXtnt.xCnt) == 2);
	if (xr != NULL) {
		i = ADVFS_R32(xr->firstXtnt.bsXA[1].bfPage) + 1U;
		xr->firstXtnt.mcellCnt = ADVFS_W16(2);
		xr->chainVdIndex = ADVFS_W32(1);
		xr->chainMCId.page = 0;
		xr->chainMCId.cell = 20;
		k = 0;
		memset(&pg.bsMCA[20], 0, sizeof(pg.bsMCA[20]));
		pg.bsMCA[20].tag = pg.bsMCA[ADVFS_RSV_TAGDIR].tag;
		xx = rec_add(&pg.bsMCA[20], &k, ADVFS_BSR_XTRA_XTNTS,
		    sizeof(*xx));
		xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
		xx->xCnt = ADVFS_W16(1);
		xx->bsXA[0].bfPage = ADVFS_W32(i);
		xx->bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	}
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) ==
	    ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	(void)fsck("-y u.img");
	CHECK(strstr(out, "the tag directory has a hole") != NULL);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	CHECK(advfs_path_lookup(&dom, "/file", &i) == ADVFS_E_OK && i == 21);
	advfs_dom_close(&dom);
}

/*
 * A symlink or a directory without a name, and with a damaged map.  It has lost
 * what it had, and is none that was never finished.  The map
 *	0  leads to a place behind the volume
 *	1  has an extent without pages
 *	2  has no entry
 */
static void
test_hurt_link(bool dir, uint32_t k)
{
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t i;
	int rc;

	printf("== a %s without a name and with a damaged map, %u\n",
	    dir ? "directory" : "symlink", k);
	CHECK(sh("cp clean.img s.img") == 0);
	CHECK(open_dom(&dom, "s.img") == ADVFS_E_OK);
	if (dir) {
		rc = add_file(&dom, 0, 20, S_IFDIR | 0755U, ADVFS_PGSZ, "",
		    true);
		rc |= make_dir(&dom, 20, 20);
	} else {
		rc = add_file(&dom, 0, 20, S_IFLNK | 0777U, 6, "target",
		    true);
	}
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	if (k == 0)
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(1U << 30);
	else if (k == 1)
		xr->firstXtnt.bsXA[1].bfPage = 0;
	else
		xr->firstXtnt.xCnt = 0;
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-p s.img") == 4);
	CHECK(dir || strstr(out, "file 20 has no name") != NULL);
	CHECK(strstr(out, "is empty") == NULL);
	CHECK(fsck("-y s.img") == 1);
	CHECK(strstr(out, "is empty") == NULL);
	CHECK(strstr(out, dir ? "directory 20 has no name: repairing" :
	    "symlink 20 has lost its target: repairing") != NULL);
	CHECK(fsck("--strict s.img") == 0);
	if (!dir)
		return;
	CHECK(open_dom(&dom, "s.img") == ADVFS_E_OK);
	CHECK(advfs_path_lookup(&dom, "/lost+found/#20", &i) == ADVFS_E_OK &&
	    i == 20);
	advfs_dom_close(&dom);
}

/*
 * A tag leads to an mcell with the tag of another file.  Only if that is all,
 * the file gets it back.  An mcell that was overwritten with the one of a file
 * that only its owner can read must not make that readable with another name.
 */
static void
test_cell_of_other(void)
{
	static const char *const names[] = { "open", "secret" };
	static const uint32_t tags[] = { 20, 21 };
	/* What happens to the file "open" */
	enum { BACK, GONE, DOUBT };
	static const struct {
		const char *what;
		int then;
	} t[] = {
		{ "only the tag", BACK },
		{ "all of it", GONE },
		{ "all of it, and the mode is another one now", DOUBT },
		{ "the tag, and the attributes name that file too", GONE },
		{ "the tag, and the attributes name a third file", DOUBT },
		{ "no tag, but the blocks of the other file", DOUBT },
		{ "all of a device", GONE },
		{ "the tag, and both files are empty and the same", BACK },
		{ "the tag, and there are extents of another file", DOUBT },
		{ "the right mcell of the other file", GONE },
		{ "the tag, and the attributes name this file", BACK },
		{ "all of an empty set-user-ID file", GONE },
		{ "no tag", BACK },
		{ "the right mcell of the other file, which has no tag", GONE },
		{ "a tag that is free, and the attributes name a third file",
		    DOUBT },
		{ "no tag, but shared blocks, and an mcell is freed later",
		    DOUBT },
		{ "no tag, but shared blocks, and an mcell is freed before",
		    DOUBT },
		{ "all of a deleted file", DOUBT },
		{ "all of a deleted file without blocks", DOUBT },
		{ "all of a deleted device", DOUBT },
		{ "the tag, and a block has no owner", DOUBT },
		{ "the tag, the attributes name this file, and a block has no "
		    "owner", BACK },
		{ "the tag with its sequence number", DOUBT },
		{ "all of a deleted file, but the rest of the map is there",
		    DOUBT },
		{ "no tag, and both of two maps are damaged", DOUBT },
		{ "all of a deleted empty file, and this one is empty", BACK },
	};
	advfs_extent_rec_t *xr[2];
	advfs_xtra_xt_t *xx;
	advfs_fs_stat_t *st[2];
	advfs_tag_record_t rec;
	advfs_bmt_page_t pg;
	advfs_mcell_t *mc, was;
	advfs_dom_t dom;
	uint32_t i, k, off;
	int rc;

	for (k = 0; k < sizeof(t) / sizeof(t[0]); k++) {
		printf("== an mcell has something of another file: %s\n",
		    t[k].what);
		CHECK(sh("cp clean.img o.img") == 0);
		CHECK(open_dom(&dom, "o.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 5, "open\n", true);
		rc |= add_file(&dom, 1, 21, S_IFREG | 0600U, 7, "secret\n",
		    true);
		rc |= add_names(&dom, names, tags, 2);
		if (k == 15 || k == 16)
			rc |= add_file(&dom, 2, k == 15 ? 25 : 15, S_IFREG |
			    0600U, 5, "last\n", true);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		mc = pg.bsMCA;
		off = 0;
		for (i = 0; i < 2; i++) {
			xr[i] = advfs_rec_find(&mc[i], ADVFS_BSR_XTNTS,
			    sizeof(*xr[i]), NULL);
			st[i] = advfs_rec_find(&mc[i], ADVFS_BMTR_FS_STAT,
			    sizeof(*st[i]), NULL);
			CHECK(xr[i] != NULL && st[i] != NULL);
			if (xr[i] == NULL || st[i] == NULL)
				return;
		}
		for (i = 0; i < 2 && (k == 6 || k == 7 || k == 11 ||
		    ((k == 18 || k == 19 || k == 25) && i == 0)); i++) {
			st[i]->advfs_st_size = 0;
			st[i]->advfs_st_mode = ADVFS_W32(k == 6 || k == 19 ?
			    S_IFCHR | 0666U : k == 7 || k == 18 || k == 25 ?
			    S_IFREG | 0644U :
			    S_IFREG | 04755U);
			xr[i]->firstXtnt.xCnt = ADVFS_W16(1);
			xr[i]->firstXtnt.bsXA[0].vdBlk =
			    ADVFS_W32(ADVFS_XTNT_TERM);
			memset(&xr[i]->firstXtnt.bsXA[1], 0,
			    sizeof(xr[i]->firstXtnt.bsXA[1]));
			/* The right one still has its block in case 18 */
			if (k != 18)
				rc |= advfs_sbm_modify(&dom, 1, BLK + tags[i],
				    1, false);
		}
		if (k == 1 || k == 2 || k == 6 || k == 11)
			mc[0] = mc[1];
		if (k == 2)
			st[0]->advfs_st_mode = ADVFS_W32(S_IFREG | 0644U);
		if (k == 3 || k == 4 || k == 10 || k == 14 || k == 21)
			st[0]->advfs_st_ino.num = ADVFS_W32(k == 3 ? 21 :
			    k == 10 || k == 21 ? 20 : 23);
		if (k == 5 || k == 15 || k == 16)
			xr[0]->firstXtnt.bsXA[0] = xr[1]->firstXtnt.bsXA[0];
		if (k != 9 && k != 13)
			mc[0].tag.num = k == 5 ||
			    k == 12 || k == 15 || k == 16 || k == 24 ? 0 : mc[1].tag.num;
		if (k == 14 || (k >= 17 && k <= 20) || k == 22 || k == 23 ||
		    k == 25)
			mc[0].tag.num = ADVFS_W32(22);
		/* The blocks of a deleted file are free */
		if (k == 17)
			rc |= advfs_sbm_modify(&dom, 1, BLK + 20U, 1, false);
		if (k == 20 || k == 21)
			rc |= advfs_sbm_modify(&dom, 1, BLK + 70U, 1, true);
		if (k == 24) {
			/* Behind the attributes is another map, and none can
			 * be used as it is */
			mc[0].bsMR0[2] = 77;
			off = 180;
			memcpy(rec_add(&mc[0], &off, ADVFS_BSR_XTNTS,
			    sizeof(*xr[0])), xr[1], sizeof(*xr[1]));
			xr[0] = advfs_rec_find(&mc[0], ADVFS_BSR_XTNTS,
			    sizeof(*xr[0]), NULL);
			CHECK(xr[0] != NULL);
			if (xr[0] == NULL)
				return;
			xr[0]->blksPerPage = ADVFS_W32(7);
		}
		if (k == 22)
			mc[0].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 2U);
		if (k == 9 || k == 13)
			memset(&mc[0], 0, sizeof(mc[0]));
		if (k == 8) {
			mc[2] = mc[0];
			mc[2].tag.num = ADVFS_W32(22);
			mc[2].linkSegment = ADVFS_W16(1);
			xr[0]->chainVdIndex = ADVFS_W32(1);
			xr[0]->chainMCId.page = PAGE;
			xr[0]->chainMCId.cell = 2;
			xr[0]->firstXtnt.mcellCnt = ADVFS_W16(2);
			pg.nextfreeMCId.cell = 3;
			pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - 3U);
		}
		if (k == 23) {
			mc[2] = mc[0];
			mc[2].tag.num = ADVFS_W32(20);
			mc[2].linkSegment = ADVFS_W16(1);
			memset(mc[2].bsMR0, 0, sizeof(mc[2].bsMR0));
			xx = rec_add(&mc[2], &off, ADVFS_BSR_XTRA_XTNTS,
			    sizeof(*xx));
			xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
			xx->xCnt = ADVFS_W16(2);
			xx->bsXA[0].bfPage = ADVFS_W32(1);
			xx->bsXA[0].vdBlk = ADVFS_W32(BLK + 71U);
			xx->bsXA[1].bfPage = ADVFS_W32(2);
			xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
			rc |= advfs_sbm_modify(&dom, 1, BLK + 71U, 1, true);
			pg.nextfreeMCId.cell = 3;
			pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - 3U);
		}
		if (k == 15 || k == 16) {
			/* The map of the third file goes on with page 0 */
			mc[3] = mc[2];
			mc[3].linkSegment = ADVFS_W16(1);
			memset(mc[3].bsMR0, 0, sizeof(mc[3].bsMR0));
			xx = rec_add(&mc[3], &off, ADVFS_BSR_XTRA_XTNTS,
			    sizeof(*xx));
			xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
			xx->xCnt = ADVFS_W16(1);
			xx->bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
			xr[0] = advfs_rec_find(&mc[2], ADVFS_BSR_XTNTS,
			    sizeof(*xr[0]), NULL);
			CHECK(xr[0] != NULL);
			if (xr[0] == NULL)
				return;
			xr[0]->chainVdIndex = ADVFS_W32(1);
			xr[0]->chainMCId.page = PAGE;
			xr[0]->chainMCId.cell = 3;
			xr[0]->firstXtnt.mcellCnt = ADVFS_W16(2);
			pg.nextfreeMCId.cell = 4;
			pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - 4U);
		}
		was = mc[0];
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		for (i = 0; i < 2 && (k == 9 || k == 13); i++) {
			/* The one of the other file leads to a free mcell */
			rc |= advfs_tag_read(&dom, tags[i], &rec);
			rec.u.inuse.bfMCId.cell = i == 0 ? 1 : 9;
			if (i == 1 && k == 13)
				memset(&rec, 0, sizeof(rec));
			rc |= advfs_tag_write(&dom, tags[i], &rec);
		}
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);

		CHECK(sh("cp o.img w.img") == 0);
		CHECK(fsck("-p o.img") == 4);
		if (k != 9 && k != 13)
			CHECK(sh("cmp o.img w.img") == 0);
		CHECK(fsck("-y o.img") == (t[k].then == DOUBT ? 4 : 1));
		CHECK((strstr(out, "not known which file") != NULL) ==
		    (t[k].then == DOUBT || k == 9 || k == 13));
		CHECK(open_dom(&dom, "o.img") == ADVFS_E_OK);
		CHECK(advfs_tag_read(&dom, 20, &rec) == ADVFS_E_OK);
		CHECK(((ADVFS_R16(rec.u.inuse.seqNo) & ADVFS_TD_IN_USE) != 0) ==
		    (t[k].then != GONE));
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		if (t[k].then == DOUBT)
			CHECK(memcmp(&pg.bsMCA[0], &was, sizeof(was)) == 0);
		CHECK(pg.bsMCA[3].tag.num == 0);
		if (k == 7 || k == 25) {
			/* The mode can be that of the deleted one */
			CHECK(strstr(out, "only the owner in it") != NULL);
			st[0] = advfs_rec_find(&pg.bsMCA[0],
			    ADVFS_BMTR_FS_STAT, sizeof(*st[0]), NULL);
			CHECK(st[0] != NULL && st[0]->advfs_st_mode ==
			    ADVFS_W32(S_IFREG | 0600U));
		} else {
			CHECK(strstr(out, "only the owner in it") == NULL);
		}
		advfs_dom_close(&dom);
		CHECK(sh("rm -rf so && mkdir so") == 0);
		rc = fsck("-S so o.img");
		CHECK(rc == (t[k].then == DOUBT || k == 6 ? 4 : 0));
		CHECK((sh("test -e so/open") == 0) == (t[k].then == BACK));
		if (k == 6 || k == 7 || k == 11 || k == 25)
			continue;
		CHECK(sh("cat so/secret") == 0 && strcmp(out, "secret\n") == 0);
		CHECK(sh("grep -rl secret so") == 0 &&
		    strcmp(out, "so/secret\n") == 0);
		if (t[k].then == BACK)
			CHECK(sh("cat so/open") == 0 &&
			    strcmp(out, "open\n") == 0);
	}
}

/*
 * A wrong place or a wrong length of the storage bitmap, on volume v.  A file
 * can have a copy of it in its blocks, so what is there proves nothing, and
 * nothing may be written.
 *	0  the place is the block of a file with a copy of the bitmap
 *	1  the same, and its length is wrong as well
 *	2  the same, and the number of extents of this file is damaged
 *	3  only the length is wrong
 *	4  the place is a free block
 *	5  the place is the block of a file, and the bitmap is erased
 */
static void
test_sbm_place(uint32_t v, uint32_t what)
{
	static const char *const names[] = { "copy" };
	static const uint32_t tags[] = { 20 };
	char path[2][64];
	char *const paths[] = { path[0], path[1] };
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg, bmt;
	uint8_t sbm[ADVFS_PGSZ];
	advfs_dom_t dom;
	char want[64];
	uint32_t blk, old;
	int rc;

	printf("== a wrong place of the storage bitmap of volume %u, %u\n", v,
	    what);
	CHECK(sh("cp clean.img p1.img") == 0);
	snprintf(path[0], sizeof(path[0]), "%s/p1.img", dir);
	snprintf(path[1], sizeof(path[1]), "%s/p2.img", dir);
	CHECK(second_vol("clean.img", "p2.img", true) == ADVFS_E_OK);
	CHECK(list_second("p1.img") == ADVFS_E_OK);
	CHECK(advfs_dom_open(&dom, paths, 2, ADVFS_DOM_RW) == ADVFS_E_OK);
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &bmt);
	rc |= add_file(&dom, 0, 20, S_IFREG | 0644U, ADVFS_PGSZ, "", true);
	rc |= add_names(&dom, names, tags, 1);
	if (v == 2)
		rc |= file_to_second(&dom, 20, &bmt);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-y p1.img p2.img") <= 1);
	CHECK(fsck("--strict p1.img p2.img") == 0);

	CHECK(advfs_dom_open(&dom, paths, 2, ADVFS_DOM_RW) == ADVFS_E_OK);
	rc = advfs_rsv_read(&dom, v, ADVFS_RSV_BMT, PAGE, &bmt);
	xr = advfs_rec_find(&bmt.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	blk = ADVFS_R32(xr->firstXtnt.bsXA[0].vdBlk);
	rc |= advfs_rsv_read(&dom, v, ADVFS_RSV_SBM, 0, sbm);
	if (what < 3)
		rc |= advfs_dom_write(&dom, v, blk, sbm);
	if (what == 2) {
		xr->firstXtnt.xCnt = ADVFS_W16(200);
		rc |= advfs_rsv_write(&dom, v, ADVFS_RSV_BMT, PAGE, &bmt);
	}
	rc |= advfs_dom_read(&dom, v, MSFS_RESERVED_BLKS, &pg);
	xr = advfs_rec_find(&pg.bsMCA[ADVFS_RSV_SBM], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	old = ADVFS_R32(xr->firstXtnt.bsXA[0].vdBlk);
	if (what == 5) {
		memset(sbm, 0, sizeof(sbm));
		rc |= advfs_dom_write(&dom, v, old, sbm);
	}
	if (what == 4)
		blk = BLK + 90U;
	if (what != 3)
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(blk);
	if (what > 0 && what < 4)
		xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(what == 3 ? 2 : 41);
	rc |= advfs_dom_write(&dom, v, MSFS_RESERVED_BLKS, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(sh("cp p1.img q1.img && cp p2.img q2.img") == 0);
	CHECK(fsck("-n p1.img p2.img") == 4);
	CHECK(fsck("-p p1.img p2.img") == 4);
	CHECK(fsck("-y p1.img p2.img") == 4);
	snprintf(want, sizeof(want), "this size it has 1 and starts at block "
	    "%u\n", old);
	CHECK(strstr(out, want) != NULL);
	CHECK(sh("cmp p1.img q1.img && cmp p2.img q2.img") == 0);
}

/* One place has the right size of a volume on a larger device, and another one
 * a wrong one.  The bitmap is good, and the message must not be about it. */
static void
test_sbm_told(void)
{
	const size_t mine = ADVFS_VOL_MEMBER_TBL_OFF;
	advfs_vol_member_t vm;
	uint8_t sb[ADVFS_PGSZ];
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t cnt;
	int rc;

	printf("== a wrong size of a volume that is smaller than its device\n");
	CHECK(sh("cp clean.img t.img") == 0);
	CHECK(open_dom(&dom, "t.img") == ADVFS_E_OK);
	cnt = dom.vol[0].vd_blk_cnt;
	rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 4, "one\n", true);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	/* Only the device is large enough for this */
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(cnt + 800U);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, sb);
	memcpy(&vm, sb + mine, sizeof(vm));
	vm.vdBlkCnt = ADVFS_W32(cnt - 1192U);
	memcpy(sb + mine, &vm, sizeof(vm));
	rc |= advfs_dom_write(&dom, 1, MSFS_FAKE_SB_BLK, sb);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh("truncate -s 128M t.img") == 0);
	(void)fsck("-n t.img");
	CHECK(strstr(out, "but on a volume of this size") == NULL);
}

/* Another size in one place, or in both, of a volume on a larger device.  copy:
 * what is at the place of the bitmap for that size, 1 a copy of it, 2 all
 * blocks in use, 3 old data that has those of the volume itself by chance */
static void
put_size(const char *name, uint32_t both, uint32_t cnt, uint32_t copy)
{
	const size_t mine = ADVFS_VOL_MEMBER_TBL_OFF;
	advfs_vol_member_t vm;
	uint8_t sb[ADVFS_PGSZ], sbm[ADVFS_PGSZ];
	advfs_vol_attr_t *va;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	char path[64];
	uint32_t i, x = 1;
	int rc, fd;

	CHECK(open_dom(&dom, name) == ADVFS_E_OK);
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_SBM, 0, sbm);
	rc |= advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, sb);
	memcpy(&vm, sb + mine, sizeof(vm));
	vm.vdBlkCnt = ADVFS_W32(cnt);
	memcpy(sb + mine, &vm, sizeof(vm));
	rc |= advfs_dom_write(&dom, 1, MSFS_FAKE_SB_BLK, sb);
	rc |= advfs_dom_read(&dom, 1, MSFS_RESERVED_BLKS, &pg);
	va = advfs_rec_find(&pg.bsMCA[ADVFS_RBMT_ATTR_CELL], ADVFS_BSR_VD_ATTR,
	    sizeof(*va), NULL);
	CHECK(va != NULL);
	if (va != NULL && both)
		va->vdBlkCnt = ADVFS_W32(cnt);
	rc |= advfs_dom_write(&dom, 1, MSFS_RESERVED_BLKS, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	if (!copy)
		return;
	/* Behind the end that the volume had */
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	for (i = 8; copy >= 2 && i < sizeof(sbm); i++) {
		x = x * 1103515245U + 12345U;
		sbm[i] |= copy == 2 ? 0xff : (uint8_t)(x >> 16);
	}
	fd = open(path, O_WRONLY);
	CHECK(fd >= 0 && pwrite(fd, sbm, sizeof(sbm), (off_t)advfs_sbm_place(1,
	    cnt) * ADVFS_PGSZ) == (ssize_t)sizeof(sbm));
	close(fd);
}

/*
 * The bitmap is where it was made, but the volume says that it is larger.
 *	0  in one place, which is put right
 *	1  in both, as an older fsck wrote it: that is no damage
 *	2  in both, and there is a bitmap at the place for that size
 *	3  the same in one place
 *	4  in one place, and all blocks of the page there are in use
 *	5  the same in both
 *	6  in one place, and old data is there
 *	7  the same in both
 */
static void
test_sbm_larger(void)
{
	advfs_dom_t dom;
	uint32_t k, cnt;
	bool both;

	for (k = 0; k < 8; k++) {
		both = k == 1 || k == 2 || k == 5 || k == 7;
		printf("== the bitmap is that of a smaller volume, %u\n", k);
		CHECK(sh("cp clean.img t.img && truncate -s 256M t.img") == 0);
		CHECK(open_dom(&dom, "t.img") == ADVFS_E_OK);
		cnt = dom.vol[0].vd_blk_cnt;
		advfs_dom_close(&dom);
		put_size("t.img", both, 3U * cnt, k / 2U);
		CHECK(sh("cp t.img u.img") == 0);
		if (k == 2 || k == 3 || both)
			CHECK(fsck("-p u.img") == (k == 2 || k == 3 ? 4 : 0));
		CHECK(fsck("-y t.img") == (k == 2 || k == 3 ? 4 : !both));
		if (k == 2 || k == 3 || both)
			CHECK(sh("cmp t.img u.img") == 0);
		if (k == 2 || k == 3)
			continue;
		CHECK(fsck("--strict t.img") == 0);
		CHECK(fsck("-p t.img") == 0);
		CHECK(open_dom(&dom, "t.img") == ADVFS_E_OK);
		CHECK(dom.vol[0].vd_blk_cnt == (both ? 3U * cnt : cnt));
		advfs_dom_close(&dom);
	}
}

/* -S replays the journal in memory.  If the bitmap is at a wrong place, that
 * must not change the file there. */
static void
test_sbm_salvage(void)
{
	static const char *const names[] = { "one" };
	static const uint32_t tags[] = { 20 };
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	uint8_t zero[ADVFS_PGSZ];
	advfs_dom_t dom;
	int rc;

	printf("== -S with a journal and a wrong place of the bitmap\n");
	memset(zero, 0, sizeof(zero));
	CHECK(sh("cp clean.img t.img") == 0);
	CHECK(open_dom(&dom, "t.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 20, S_IFREG | 0644U, ADVFS_PGSZ, "", true);
	rc |= add_names(&dom, names, tags, 1);
	rc |= advfs_dom_write(&dom, 1, BLK + 20U, zero);
	rc |= make_log(&dom, LOG, 4);
	rc |= log_blocks(&dom, BLK + 200U, 3);
	rc |= advfs_dom_read(&dom, 1, MSFS_RESERVED_BLKS, &pg);
	xr = advfs_rec_find(&pg.bsMCA[ADVFS_RSV_SBM], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	CHECK(rc == ADVFS_E_OK && xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK + 20U);
	rc |= advfs_dom_write(&dom, 1, MSFS_RESERVED_BLKS, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	(void)fsck("-S wp t.img");
	CHECK(sh("head -c 8192 /dev/zero | cmp - wp/one") == 0);
}

/* The place of the storage bitmap depends on the size of the volume */
static void
test_sbm_sizes(void)
{
	static const uint32_t pages[] = {
		512, 1000, 1599, 1600, 65472, 65473, 65500, 131072, 200001
	};
	char cmd[256];
	uint32_t i;

	for (i = 0; i < sizeof(pages) / sizeof(pages[0]); i++) {
		printf("== a volume of %u pages\n", pages[i]);
		snprintf(cmd, sizeof(cmd), "rm -f z.img && truncate -s %llu "
		    "z.img && " MKFS_PATH " z.img", (unsigned long long)
		    pages[i] * ADVFS_PGSZ);
		CHECK(sh(cmd) == 0);
		CHECK(fsck("--strict z.img") == 0);
	}
	CHECK(sh("rm -f z.img") == 0);
}

/*
 * A damaged record of a map: neither the file that the map of the storage
 * bitmap leads to nor the mcells behind a damaged primary mcell may be written
 * to without -y, and with it no other file may change.
 */
static void
test_maps(void)
{
	advfs_extent_rec_t *xr;
	advfs_mcell_rec_t hdr;
	advfs_bmt_page_t pg;
	advfs_file_t f;
	advfs_xtra_xt_t *xx;
	advfs_dom_t dom;
	advfs_mcell_t *mc;
	uint8_t page[ADVFS_PGSZ];
	uint32_t off = 0;
	int rc;

	printf("== the map of the storage bitmap leads to a file\n");
	CHECK(sh("cp clean.img u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	CHECK(add_file(&dom, 0, 20, S_IFREG | 0644U, 5, "file\n", true) ==
	    ADVFS_E_OK);
	CHECK(add_file(&dom, 1, 21, S_IFREG | 0644U, 5, "next\n", true) ==
	    ADVFS_E_OK);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) == ADVFS_E_OK);
	xr = advfs_rec_find(&pg.bsMCA[ADVFS_RSV_SBM], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	/* Also with a second page, as the bitmap of a larger volume has */
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK + 20U);
	xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(2);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &pg) == ADVFS_E_OK);
	CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh("cp u.img w.img") == 0);
	CHECK(fsck("-p u.img") == 4);
	CHECK(sh("cmp u.img w.img") == 0);
	CHECK(fsck("-y u.img") == 4);
	CHECK(strstr(out, "but on a volume of this size") != NULL);
	CHECK(sh("cmp u.img w.img") == 0);
	/* The bitmap stays where it is, and that is all */
	CHECK(sh("mkdir sm") == 0);
	CHECK(fsck("-S sm u.img") == 4);
	CHECK(sh("cat sm/lost+found/*20 sm/lost+found/*21") == 0);
	CHECK(strcmp(out, "file\nnext\n") == 0);

	printf("== a damaged record in front of a chain of extents\n");
	CHECK(sh("cp clean.img u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	CHECK(add_file(&dom, 0, 20, S_IFREG | 0644U, 2 * ADVFS_PGSZ, "file\n",
	    true) == ADVFS_E_OK);
	CHECK(add_file(&dom, 1, 21, S_IFREG | 0644U, 5, "next\n", true) ==
	    ADVFS_E_OK);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	mc = &pg.bsMCA[2];
	memset(mc, 0, sizeof(*mc));
	mc->tag = pg.bsMCA[0].tag;
	mc->linkSegment = ADVFS_W16(1);
	xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
	xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
	xx->xCnt = ADVFS_W16(1);
	xx->bsXA[0].bfPage = ADVFS_W32(2);
	xx->bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->chainVdIndex = ADVFS_W32(1);
	xr->chainMCId.page = PAGE;
	xr->chainMCId.cell = 2;
	xr->firstXtnt.mcellCnt = ADVFS_W16(2);
	xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(BLK + 40U);
	pg.nextfreeMCId.cell = 3;
	pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - 3U);
	memset(page, 'b', sizeof(page));
	rc = advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 40U, 1, true);
	rc |= advfs_dom_write(&dom, 1, BLK + 40U, page);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	CHECK(advfs_file_open(&dom, 20, &f) == ADVFS_E_OK);
	CHECK(f.map.err == ADVFS_MAP_OK && f.map.nblks == 2);
	advfs_file_close(&f);
	/* The size of the record is damaged now, and what is behind it */
	xr->blksPerPage = 0;
	memcpy(&hdr, pg.bsMCA[0].bsMR0, sizeof(hdr));
	hdr.bCnt = 8;
	memcpy(pg.bsMCA[0].bsMR0, &hdr, sizeof(hdr));
	rc = advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh("cp u.img w.img") == 0);
	CHECK(fsck("-p u.img") == 4);
	CHECK(sh("cmp u.img w.img") == 0);
	/* The mcell behind it has no blocks, so nothing leads to the file */
	CHECK(fsck("-y u.img") == 1);
	CHECK(fsck("--strict u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	CHECK(advfs_file_open(&dom, 21, &f) == ADVFS_E_OK);
	CHECK(f.map.err == ADVFS_MAP_OK && f.map.nblks == 1);
	advfs_file_close(&f);
	advfs_dom_close(&dom);
}

/* fsck_advfs with one of the faults of io_fault.c.  *hit: it happened. */
static int
fault(const char *what, uint32_t n, const char *args, bool *hit)
{
	char cmd[1024];
	int rc;

	snprintf(cmd, sizeof(cmd), "%s=%u LD_PRELOAD=%s %s %s", what, n,
	    FAULT_PATH, FSCK_PATH, args);
	rc = sh(cmd);
	*hit = strstr(out, "io_fault") != NULL;
	return rc;
}

/* Whether two images are the same but for the journal */
static bool
same(const char *a, const char *b)
{
	char cmd[512];

	snprintf(cmd, sizeof(cmd), "cp %s x1 && cp %s x2 && for i in x1 x2; "
	    "do dd if=/dev/zero of=$i bs=%u seek=%u count=4 conv=notrunc "
	    "2>/dev/null; done; cmp x1 x2", a, b, ADVFS_PGSZ, LOG);
	return sh(cmd) == 0;
}

/*
 * Stop fsck_advfs before each of its writes, and let its reads fail.  Another
 * run must then come to the same result as one without a fault.  While the
 * journal still has to be replayed there may be no repair on the disk: the
 * replay would go over it.
 */
static void
test_faults(void)
{
	static const char *const names[] = { "one", "two", "gone" };
	static const uint32_t tags[] = { 10, 11, 15 };
	static const char *const modes[] = { "-p", "-y" };
	advfs_dom_t dom;
	uint32_t m, k, nread, page;
	char cmd[128];
	bool hit;
	int rc;

	for (m = 0; m < 2; m++) {
		printf("== faults with %s\n", modes[m]);
		CHECK(sh("cp clean.img d.img") == 0);
		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 5, "one\n", true);
		nlink = 3;
		rc |= add_file(&dom, 1, 11, S_IFREG | 0644U, 5, "two\n", true);
		nlink = 1;
		/* Only -y takes away the name of a file that is not there */
		rc |= add_names(&dom, names, tags, 2U + m);
		rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 1, false);
		rc |= advfs_sbm_modify(&dom, 1, 3000, 2, true);
		rc |= make_log(&dom, LOG, 4);
		rc |= log_blocks(&dom, BLK + 10U, 1);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		page = dom.vol[0].rsv[ADVFS_RSV_TAGDIR].run[0].blk;
		advfs_dom_close(&dom);
		CHECK(sh("cp d.img good.img && cp d.img rep.img") == 0);
		snprintf(cmd, sizeof(cmd), "%s good.img", modes[m]);
		CHECK(fsck(cmd) == 1);
		CHECK(strstr(out, "replayed 1 transactions.") != NULL);
		CHECK(replay("rep.img replay") == 0);

		snprintf(cmd, sizeof(cmd), "%s w.img", modes[m]);
		for (k = 1, hit = true; hit && k < 200; k++) {
			CHECK(sh("cp d.img w.img") == 0);
			rc = fault("FAULT_WRITE", k, cmd, &hit);
			CHECK(rc == (hit ? 99 : 1));
			CHECK(replay("w.img scan") == 0);
			if (strstr(out, "log is clean") == NULL) {
				CHECK(sh("cp w.img v.img") == 0);
				CHECK(replay("v.img replay") == 0);
				CHECK(same("v.img", "rep.img"));
			}
			CHECK(fsck(cmd) <= 1);
			CHECK(same("w.img", "good.img"));
		}
		printf("%u writes\n", k - 2U);
		CHECK(k > 6 && k < 200);

		/* A check says nothing about what it could not read */
		CHECK(sh("cp d.img w.img") == 0);
		for (k = 1, hit = true; hit && k < 5000; k++) {
			rc = fault("FAULT_READ", k, "good.img", &hit);
			CHECK(rc == (hit ? 8 : 0));
		}
		nread = k - 2U;
		printf("%u reads\n", nread);
		for (k = 1, hit = true; hit && k < 20000; k += nread / 23U) {
			CHECK(sh("cp d.img w.img") == 0);
			rc = fault("FAULT_READ", k, cmd, &hit);
			CHECK(rc == (hit ? 8 : 1));
			if (strstr(out, "nothing was written") != NULL)
				CHECK(sh("cmp w.img d.img") == 0);
			else
				CHECK(k > 100);
			CHECK(fsck(cmd) <= 1);
			CHECK(same("w.img", "good.img"));
		}
		CHECK(!hit);

		/* The tag directory cannot be read at all */
		CHECK(sh("cp d.img w.img") == 0);
		CHECK(fault("FAULT_PAGE", page, "w.img", &hit) == 8 && hit);
		CHECK(fault("FAULT_PAGE", page, cmd, &hit) == 8 && hit);
		CHECK(sh("cmp w.img d.img") == 0);
	}

	/* The volume must not get the descriptor of the messages */
	CHECK(sh("cp d.img w.img") == 0);
	(void)fsck("-n w.img <&- >&- 2>&-");
	CHECK(sh("cmp w.img d.img") == 0);
	(void)fsck("-y w.img <&- >&- 2>&-");
	CHECK(same("w.img", "good.img"));
	CHECK(sh("cp rep.img w.img && cp d.img v.img") == 0);
	(void)replay("v.img replay <&- >&- 2>&-");
	CHECK(same("v.img", "w.img"));
}

/*
 * Stop the safe repairs at each write while they make lost+found, give back
 * blocks, and take away a deleted file.  Another run must be able to go on: no
 * repair may be left that is not a safe one.
 */
static void
test_cut(void)
{
	static const char *const names[] = { "one" };
	static const uint32_t tags[] = { 10 };
	advfs_dom_t dom;
	uint32_t k, i;
	char cmd[128];
	bool hit;
	int rc;

	for (i = 0; i < 2; i++) {
		printf("== the safe repairs end half way, %s journal\n",
		    i == 0 ? "clean" : "dirty");
		CHECK(sh("cp clean.img d.img") == 0);
		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 5, "one\n", true);
		rc |= add_file(&dom, 1, 11, S_IFREG | 0644U, 5, "lost\n",
		    true);
		nlink = 0;
		rc |= add_file(&dom, 2, 12, S_IFREG | 0644U, 5, "gone\n",
		    true);
		nlink = 1;
		rc |= add_names(&dom, names, tags, 1);
		rc |= advfs_sbm_modify(&dom, 1, 3000, 2, true);
		if (i == 1) {
			rc |= make_log(&dom, LOG, 4);
			rc |= log_blocks(&dom, BLK + 10U, 1);
		}
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(sh("cp d.img good.img") == 0);
		CHECK(fsck("-p good.img") == 1);
		CHECK(fsck("--strict good.img") == 0);
		for (k = 1, hit = true; hit && k < 200; k++) {
			CHECK(sh("cp d.img w.img") == 0);
			snprintf(cmd, sizeof(cmd), "-p w.img");
			rc = fault("FAULT_WRITE", k, cmd, &hit);
			CHECK(rc == (hit ? 99 : 1));
			CHECK(fsck("-p w.img") <= 1);
			CHECK(fsck("--strict w.img") == 0);
			CHECK(sh("rm -rf sh && mkdir sh") == 0);
			CHECK(fsck("-S sh w.img") == 0);
			CHECK(sh("cat $(find sh -type f | sort -r) | tr -d "
			    "'\\0'") == 0 && strcmp(out, "one\nlost\n") == 0);
		}
		printf("%u writes\n", k - 2U);
		CHECK(k > 6 && k < 200);
	}
}

/* A file of 40 pages, each with a run of its own from block LONG on, has them
 * in LONG_CELLS mcells behind the first one.  A new map needs only two. */
#define LONG		(BLK + 200U)
#define LONG_CELLS	8U

/*
 * Give the file of add_file() with that tag, in mcell cell, such a map.  The
 * chain goes to and fro between the BMT pages p[0] and p[1].
 */
static int
make_long(advfs_dom_t *dom, uint32_t cell, uint32_t tag, const uint32_t p[2])
{
	uint8_t page[ADVFS_PGSZ];
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	advfs_mcell_t *mc;
	uint32_t i, k, n, off;
	int rc = 0;

	for (i = 0; i < 40; i++) {
		memset(page, (int)('0' + i), sizeof(page));
		rc |= advfs_dom_write(dom, 1, LONG + 2U * i, page);
		rc |= advfs_sbm_modify(dom, 1, LONG + 2U * i, 1, true);
	}
	rc |= advfs_rsv_read(dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[cell], ADVFS_BSR_XTNTS, sizeof(*xr),
	    NULL);
	if (xr == NULL)
		return ADVFS_E_CORRUPT;
	xr->firstXtnt.mcellCnt = ADVFS_W16(1U + LONG_CELLS);
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(LONG);
	xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(1);
	xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(LONG + 2U);
	xr->chainVdIndex = ADVFS_W32(1);
	xr->chainMCId.page = p[0] & 0x7ffffffU;
	xr->chainMCId.cell = 4;
	rc |= advfs_rsv_write(dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	for (i = 2, k = 0; k < LONG_CELLS; k++) {
		rc |= advfs_rsv_read(dom, 1, ADVFS_RSV_BMT, p[k % 2U], &pg);
		mc = &pg.bsMCA[4U + k];
		memset(mc, 0, sizeof(*mc));
		mc->tag.num = ADVFS_W32(tag);
		mc->tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
		mc->linkSegment = ADVFS_W16((uint16_t)(k + 1U));
		if (k + 1U < LONG_CELLS) {
			mc->nextVdIndex = ADVFS_W16(1);
			mc->nextMCId.page = p[(k + 1U) % 2U] & 0x7ffffffU;
			mc->nextMCId.cell = (5U + k) & 0x1fU;
		}
		off = 0;
		xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
		xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
		for (n = 0; n < 5 && i < 40; n++, i++) {
			xx->bsXA[n].bfPage = ADVFS_W32(i);
			xx->bsXA[n].vdBlk = ADVFS_W32(LONG + 2U * i);
		}
		if (i == 40) {
			xx->bsXA[n].bfPage = ADVFS_W32(i);
			xx->bsXA[n++].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		}
		xx->xCnt = ADVFS_W16((uint16_t)n);
		rc |= advfs_rsv_write(dom, 1, ADVFS_RSV_BMT, p[k % 2U], &pg);
	}
	return rc;
}

/*
 * Two files with the same blocks, and not enough space for a copy in one
 * piece, so that the map of the second one needs another mcell.  That is not
 * on the same page as its first one.  k: 0 all blocks of the second file,
 * 1 some in the middle, 2 it has another mcell already, 3 one block is of the
 * metadata, 4 and more: it has a map from make_long(), 9: which also has one
 * block twice, 10 and 11: without the numbers of the volumes, as in old ones.
 */
static bool
make_shared(const char *image, uint32_t k)
{
	static const char *const names[] = { "one", "two" };
	static const uint32_t tags[] = { 10, 11 };
	static const uint32_t pages[][2] = { { 3, PAGE }, { PAGE, 3 },
	    { 3, 3 }, { 3, 4 }, { 1, 5 }, { 4, 3 }, { 5, 1 },
	    { 3, PAGE } };
	const uint32_t blk = k < 4 ? BLK + 60U : LONG + 40U;
	uint8_t page[ADVFS_PGSZ];
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	advfs_mcell_t *mc;
	advfs_sbm_page_t sbm;
	uint32_t i, b, vd, sb, off = 0, last, meta;
	advfs_dom_t dom;
	char cmd[64];
	int rc;

	snprintf(cmd, sizeof(cmd), "cp clean.img %s", image);
	if (sh(cmd) != 0 || open_dom(&dom, image) != ADVFS_E_OK)
		return false;
	/* One block, the storage bitmap */
	meta = advfs_dom_vol(&dom, 1)->rsv[ADVFS_RSV_SBM].run[0].blk;
	rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 4 * ADVFS_PGSZ, "", true);
	rc |= add_file(&dom, 1, 11, S_IFREG | 0644U,
	    (k == 2 ? 5 : k == 3 ? 6 : k > 3 ? 40 : 4) * ADVFS_PGSZ, "",
	    true);
	rc |= add_names(&dom, names, tags, 2);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 2, false);
	rc |= advfs_sbm_modify(&dom, 1, blk, 8, true);
	for (i = 0; i < 8; i++) {
		memset(page, (int)('a' + i), sizeof(page));
		rc |= advfs_dom_write(&dom, 1, blk + i, page);
	}
	if (k > 3)
		rc |= make_long(&dom, 1, 11, pages[k - 4U]);
	if (k == 9) {
		/* Page 26 is the last one of the fifth mcell */
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, 4, &pg);
		xx = advfs_rec_find(&pg.bsMCA[8], ADVFS_BSR_XTRA_XTNTS,
		    sizeof(*xx), NULL);
		if (xx == NULL)
			return false;
		xx->bsXA[4].vdBlk = ADVFS_W32(LONG + 20U);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, 4, &pg);
		rc |= advfs_sbm_modify(&dom, 1, LONG + 52U, 1, false);
	}
	for (i = 0; k >= 10 && i < LONG_CELLS; i++) {
		b = pages[k - 4U][i % 2U];
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, b, &pg);
		pg.bsMCA[4U + i].nextVdIndex = 0;
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, b, &pg);
	}
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	if (k >= 10) {
		xr = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		if (xr == NULL)
			return false;
		xr->chainVdIndex = 0;
	}
	for (i = 0; i < (k > 3 ? 1U : 2U); i++) {
		xr = advfs_rec_find(&pg.bsMCA[i], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		if (xr == NULL)
			return false;
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(blk);
		if (i == 0 && k == 1)
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(blk + 1U);
		xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(4);
		if (i == 0 && k == 1)
			xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(2);
		if (i == 1 && k == 2) {
			xr->firstXtnt.mcellCnt = ADVFS_W16(2);
			xr->firstXtnt.xCnt = ADVFS_W16(1);
			xr->chainVdIndex = ADVFS_W32(1);
			xr->chainMCId.page = 1;
			xr->chainMCId.cell = 20;
		}
		if (k == 3) {
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(meta - 4U);
			xr->firstXtnt.bsXA[1].bfPage =
			    ADVFS_W32(i == 0 ? 2 : 6);
		}
	}
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	if (k == 3)
		rc |= advfs_sbm_modify(&dom, 1, meta - 4U, 6, true);
	if (k == 2) {
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, 1, &pg);
		mc = &pg.bsMCA[20];
		memset(mc, 0, sizeof(*mc));
		mc->tag.num = ADVFS_W32(11);
		mc->tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
		mc->linkSegment = ADVFS_W16(1);
		xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
		xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
		xx->xCnt = ADVFS_W16(2);
		xx->bsXA[0].bfPage = ADVFS_W32(4);
		xx->bsXA[0].vdBlk = ADVFS_W32(blk + 6U);
		xx->bsXA[1].bfPage = ADVFS_W32(5);
		xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, 1, &pg);
	}
	/* Only every fourth block is free from here on */
	last = advfs_dom_vol(&dom, 1)->pgs;
	for (b = 0; b < last && rc == ADVFS_E_OK; b++) {
		if (!advfs_map_find(&advfs_dom_vol(&dom, 1)->rsv[ADVFS_RSV_SBM],
		    b / ADVFS_SBM_BITS, &vd, &sb) ||
		    advfs_dom_read(&dom, vd, sb, &sbm) != ADVFS_E_OK)
			return false;
		/* Nothing may look like the rest of that extent */
		if (k == 9 && b == LONG + 21U)
			continue;
		i = b % ADVFS_SBM_BITS;
		if (!(ADVFS_R32(sbm.map[i / 32U]) & (1U << (i % 32U))) &&
		    (b < BLK + 100U || b > BLK + 140U || b % 4U != 0))
			rc |= advfs_sbm_modify(&dom, 1, b, 1, true);
	}
	rc |= advfs_tag_relink(&dom, true);
	if (rc == ADVFS_E_OK)
		rc = advfs_dom_commit(&dom);
	advfs_dom_close(&dom);
	return rc == ADVFS_E_OK;
}

/* The same for -y, which separates shared blocks */
static void
test_cut_shared(void)
{
	uint32_t k, n;
	bool hit;
	int rc;

	for (k = 0; k < 12; k++) {
		printf("== the separation of shared blocks ends half way, %u\n",
		    k);
		CHECK(make_shared("d.img", k));
		CHECK(sh("cp d.img good.img") == 0);
		CHECK(sh("rm -rf q0 && mkdir q0") == 0 &&
		    fsck("-S q0 d.img") == 4);
		CHECK(strstr(out, "errors in the volume") != NULL);
		CHECK(fsck("-y good.img") == 1);
		CHECK(strstr(out, "have another owner") != NULL);
		CHECK(fsck("--strict good.img") == 0);
		for (n = 1, hit = true; hit && n < 200; n++) {
			CHECK(sh("cp d.img w.img") == 0);
			rc = fault("FAULT_WRITE", n, "-y w.img", &hit);
			CHECK(rc == (hit ? 99 : 1));
			CHECK(fsck("-y w.img") <= 1);
			CHECK(fsck("--strict w.img") == 0);
			CHECK(sh("rm -rf q1 && mkdir q1") == 0);
			CHECK(fsck("-S q1 w.img") == 0);
			if (k != 3)
				CHECK(sh("diff -r q0 q1") == 0);
		}
		CHECK(n > 6 && n < 200);
	}
}

/*
 * A map from make_long() with a damaged extent.  The repair leaves out what is
 * behind it, so the next run can find an old mcell that has more than the new
 * map, but cannot be put back.
 */
static void
test_cut_damaged(void)
{
	static const char *const names[] = { "long" };
	static const uint32_t tags[] = { 10 };
	/* All mcells on one page but the first, on two, and all on one */
	static const uint32_t pages[][2] = { { 3, 3 }, { 3, 4 },
	    { PAGE, PAGE } };
	/* The mcell, its extent, and the page it gets.  0: also no block */
	static const uint32_t bad[][3] = { { 2, 3, 0 }, { 7, 2, 0 },
	    { 3, 0, 1 } };
	static const char *const lost[] = {
		"tag 10: what it had in pages 14-16 is lost",
		"tag 10: what it had in pages 38-39 is lost",
		"tag 10: what it had in pages 16-21 is lost"
	};
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t j, k, n, i, at;
	bool hit;
	int rc;

	for (j = 0; j < 9; j++) {
		k = j / 3U;
		i = j % 3U;
		printf("== the repair of a damaged map ends half way, %u\n",
		    j);
		CHECK(sh("cp clean.img d.img") == 0);
		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 40 * ADVFS_PGSZ,
		    "", true);
		rc |= add_names(&dom, names, tags, 1);
		rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 1, false);
		rc |= make_long(&dom, 0, 10, pages[k]);
		at = pages[k][bad[i][0] % 2U];
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, at, &pg);
		xx = advfs_rec_find(&pg.bsMCA[4U + bad[i][0]],
		    ADVFS_BSR_XTRA_XTNTS, sizeof(*xx), NULL);
		CHECK(xx != NULL);
		if (xx == NULL)
			return;
		xx->bsXA[bad[i][1]].bfPage = ADVFS_W32(bad[i][2]);
		if (bad[i][2] == 0)
			xx->bsXA[bad[i][1]].vdBlk = 0;
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, at, &pg);
		rc |= advfs_tag_relink(&dom, true);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(sh("cp d.img good.img") == 0);
		CHECK(fsck("-y good.img") == 1);
		CHECK(strstr(out, "out of order") != NULL);
		CHECK(strstr(out, lost[i]) != NULL);
		CHECK(strstr(out, "wrong contents") == NULL);
		CHECK(fsck("--strict good.img") == 0);
		CHECK(sh("rm -rf q0 && mkdir q0") == 0);
		CHECK(fsck("-S q0 good.img") == 0);
		for (n = 1, hit = true; hit && n < 200; n++) {
			CHECK(sh("cp d.img w.img") == 0);
			rc = fault("FAULT_WRITE", n, "-y w.img", &hit);
			CHECK(rc == (hit ? 99 : 1));
			rc = fsck("-y w.img");
			/* This mcell alone looks valid, so if the mcells in
			 * front of it are gone, nothing says that it is the
			 * damaged one: a known limit */
			if (j == 5U && rc == 4) {
				CHECK(strstr(out, "leaves out mcell") != NULL);
				continue;
			}
			CHECK(rc <= 1);
			CHECK(fsck("--strict w.img") == 0);
			CHECK(sh("rm -rf q1 && mkdir q1") == 0);
			CHECK(fsck("-S q1 w.img") == 0);
			CHECK(sh("diff -r q0 q1") == 0);
		}
		CHECK(n > 3 && n < 200);
	}
}

/* An mcell of the file with tag 10 that is in no map: n extents of one page
 * from page on, with the blocks of make_long(), and a reference to cell next, or
 * an end */
static int
other_cell(advfs_dom_t *dom, uint32_t cell, uint32_t page, uint32_t n,
    uint32_t next)
{
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	advfs_mcell_t *mc;
	uint32_t i, off = 0;
	int rc;

	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_BMT, 4, &pg);
	mc = &pg.bsMCA[cell];
	memset(mc, 0, sizeof(*mc));
	mc->tag.num = ADVFS_W32(10);
	mc->tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
	mc->linkSegment = ADVFS_W16(3);
	if (next != 0) {
		mc->nextVdIndex = ADVFS_W16(1);
		mc->nextMCId.page = 4;
		mc->nextMCId.cell = next & 0x1fU;
	}
	xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
	xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
	for (i = 0; i < n; i++) {
		xx->bsXA[i].bfPage = ADVFS_W32(page + i);
		xx->bsXA[i].vdBlk = ADVFS_W32(LONG + 2U * (page + i));
	}
	if (next == 0) {
		xx->bsXA[n].bfPage = ADVFS_W32(page + n);
		xx->bsXA[n++].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	}
	xx->xCnt = ADVFS_W16((uint16_t)n);
	return rc | advfs_rsv_write(dom, 1, ADVFS_RSV_BMT, 4, &pg);
}

/*
 * A crash has left mcells of another map, with blocks for pages that are holes
 * in the one that is in use.  The file is whole.  But one wrong tag or
 * reference can make a damaged map look the same, so nothing is freed.  It says
 * so, and that is all that is left.
 *	0  the mcell starts inside of one of the map
 *	1  it starts in front of one, and ends inside of it
 *	2  it has all pages of one, and more
 *	3  like 0, and it leads to an mcell with pages between two of the map
 *	4  like 0, but the map has a block there that is free
 * When the owner has deleted the file, it is a leak.
 */
static void
test_other_map(void)
{
	static const uint32_t pages[2] = { 3, 3 };
	static const char *const names[] = { "long" };
	static const uint32_t tags[] = { 10 };
	/* The first page of the mcell, and how many it has */
	static const uint32_t at[][2] = { { 13, 3 }, { 16, 3 }, { 11, 7 },
	    { 13, 2 }, { 13, 3 } };
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t k, n;
	int rc;

	for (k = 0; k < 5; k++) {
		printf("== an mcell of another extent map, %u\n", k);
		CHECK(sh("cp clean.img d.img") == 0);
		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 40 * ADVFS_PGSZ,
		    "", true);
		rc |= add_names(&dom, names, tags, 1);
		rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 1, false);
		rc |= make_long(&dom, 0, 10, pages);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, 3, &pg);
		/* Pages 14 and 18 are holes, and in case 3 also page 16 */
		xx = advfs_rec_find(&pg.bsMCA[6], ADVFS_BSR_XTRA_XTNTS,
		    sizeof(*xx), NULL);
		CHECK(xx != NULL);
		if (xx == NULL)
			return;
		xx->bsXA[2].vdBlk = ADVFS_W32(ADVFS_PERM_HOLE_START);
		if (k == 3) {
			xx->bsXA[3].vdBlk = ADVFS_W32(ADVFS_PERM_HOLE_START);
			xx->xCnt = ADVFS_W16(4);
		}
		xx = advfs_rec_find(&pg.bsMCA[7], ADVFS_BSR_XTRA_XTNTS,
		    sizeof(*xx), NULL);
		CHECK(xx != NULL);
		if (xx == NULL)
			return;
		xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_PERM_HOLE_START);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, 3, &pg);
		rc |= other_cell(&dom, 4, at[k][0], at[k][1], k == 3 ? 5 : 0);
		if (k == 3)
			rc |= other_cell(&dom, 5, 16, 1, 0);
		if (k == 4)
			rc |= advfs_sbm_modify(&dom, 1, LONG + 2U * 15U, 1,
			    false);
		rc |= advfs_tag_relink(&dom, true);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(sh("cp d.img w.img") == 0);
		CHECK(fsck("-p w.img") == 4);
		CHECK(strstr(out, "leaves out mcell 4.4") != NULL);
		CHECK(strstr(out, "fits nowhere") == NULL);
		CHECK(sh("cmp d.img w.img") == 0);
		CHECK(sh("rm -rf q0 q1") == 0);
		CHECK(fsck("-S q0 d.img") == 4);
		for (n = 0; n < 2; n++) {
			CHECK(fsck("-y w.img") == 4);
			CHECK(strstr(out, "leaves out mcell 4.4") != NULL);
			CHECK(strstr(out, "An mcell with the tag of file "
			    "10 fits nowhere") != NULL);
			CHECK(strstr(out, "Delete no file yet") != NULL);
			CHECK(open_dom(&dom, "w.img") == ADVFS_E_OK);
			CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, 4, &pg) ==
			    ADVFS_E_OK);
			CHECK(ADVFS_R32(pg.bsMCA[4].tag.num) == 10);
			advfs_dom_close(&dom);
		}
		CHECK(fsck("-S q1 w.img") == 4);
		CHECK(sh("diff -r q0 q1") == 0);
	}

	CHECK(sh("cp clean.img d.img") == 0);
	CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
	rc = other_cell(&dom, 4, 13, 3, 0);
	for (n = 13; n < 16; n++)
		rc |= advfs_sbm_modify(&dom, 1, LONG + 2U * n, 1, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-p d.img") == 1);
	CHECK(fsck("--strict d.img") == 0);
}

/* Empty pages for a directory with a map from make_long() */
static int
long_dir(advfs_dom_t *dom)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_dir_block_t tr;
	uint32_t i;
	uint16_t v16;
	int rc = 0;

	for (i = 0; i < 40; i++) {
		memset(page, 0, sizeof(page));
		v16 = ADVFS_W16(ADVFS_DIR_USABLE_SZ);
		memcpy(page + 4, &v16, 2);
		memset(&tr, 0, sizeof(tr));
		tr.largestFreeSpace = ADVFS_W32(ADVFS_DIR_USABLE_SZ);
		tr.pageType = ADVFS_W32(ADVFS_DIR_PAGE_SEQ);
		memcpy(page + ADVFS_DIR_BLOCK_OFF, &tr, sizeof(tr));
		rc |= advfs_dom_write(dom, 1, LONG + 2U * i, page);
	}
	return rc;
}

/*
 * What is damaged in the map of make_long(), and what is told about it:
 *	0  an extent has a higher page, so the run in front of it seems longer
 *	1  it has a block behind the end of the volume
 *	2  both
 *	3  the next mcell is empty, and the run in front of that is a longer one
 *	4  the same, but it goes back to an mcell of the map
 *	5  an extent behind a hole has a block behind the end of the volume
 *	6  the same, and it has a page behind the end of the file
 *	7  like 3, and the size is negative
 */
static void
test_cut_lost(void)
{
	static const uint32_t pages[2] = { 3, 3 };
	static const char *const want[] = {
		"tag 10: its pages 13-15 can have wrong contents\n",
		"tag 10: what it had in pages 13-13 is lost,",
		"tag 10: what it had in pages 15-15 is lost,",
		"tag 10: what it had in pages 16-39 is lost,",
		"tag 10: what it had in pages 16-39 is lost,",
		"tag 10: what it had in pages 13-15 is lost,",
		"tag 10: what it had in pages 13-21 is lost,",
		"tag 10: what it had from page 16 on is lost, and its size is "
		    "not known\n"
	};
	advfs_fs_stat_t *st;
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t i, k;
	int rc;

	for (k = 0; k < 8; k++) {
		printf("== what a file has lost with a damaged extent, %u\n",
		    k);
		CHECK(sh("cp clean.img d.img") == 0);
		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 40 * ADVFS_PGSZ,
		    "long", false);
		rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 1, false);
		rc |= make_long(&dom, 0, 10, pages);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, 3, &pg);
		/* This one has the pages from 12 on */
		xx = advfs_rec_find(&pg.bsMCA[6], ADVFS_BSR_XTRA_XTNTS,
		    sizeof(*xx), NULL);
		CHECK(xx != NULL);
		if (xx == NULL)
			return;
		if (k == 0)
			xx->bsXA[1].bfPage = ADVFS_W32(16);
		if (k == 1 || k == 2)
			xx->bsXA[1].vdBlk = ADVFS_W32(0x7ffffff0U);
		if (k == 2) {
			xx->bsXA[1].bfPage = ADVFS_W32(15);
			for (i = 2; i < 5; i++)
				xx->bsXA[i].bfPage = ADVFS_W32(16);
		}
		if (k == 5 || k == 6) {
			xx->xCnt = ADVFS_W16(4);
			xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
			xx->bsXA[2].bfPage = ADVFS_W32(k == 5 ? 15 : 1000);
			xx->bsXA[2].vdBlk = ADVFS_W32(0x7ffffff0U);
			xx->bsXA[3] = xx->bsXA[4];
			if (k == 6)
				xx->bsXA[3].bfPage = ADVFS_W32(1001);
		}
		if (k == 3 || k == 4 || k == 7) {
			xx->xCnt = ADVFS_W16(2);
			xx->bsXA[1].bfPage = ADVFS_W32(16);
			xx->bsXA[1].vdBlk = ADVFS_W32(LONG + 32U);
			for (i = 7; i < 4U + LONG_CELLS; i++)
				memset(&pg.bsMCA[i], 0, sizeof(pg.bsMCA[i]));
		}
		if (k == 4)
			pg.bsMCA[6].nextMCId.cell = 4;
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, 3, &pg);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		st = advfs_rec_find(&pg.bsMCA[0], ADVFS_BMTR_FS_STAT,
		    sizeof(*st), NULL);
		CHECK(st != NULL);
		if (st == NULL)
			return;
		if (k == 7)
			st->advfs_st_size = -1;
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(fsck("-y d.img") == 1);
		CHECK(strstr(out, want[k]) != NULL);
		if (strstr(out, want[k]) == NULL)
			printf("%s instead of %s\n", out, want[k]);
		if (k == 2)
			CHECK(strstr(out, "tag 10: its pages 13-14 can have "
			    "wrong contents\n") != NULL);
		else
			CHECK(k == 0 || strstr(out, "wrong contents") == NULL);
		CHECK(fsck("--strict d.img") == 0);
		CHECK(strstr(out, "is lost") == NULL);
	}
}

/*
 * One file has a map that can be cut, but two others have the same blocks, and
 * these are more than there is space for.  Then nothing is written at all, so
 * nothing may be told to be lost.
 */
static void
test_cut_crowded(void)
{
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t i, cnt;
	int rc = 0;

	printf("== a map to cut, but no space to separate other files\n");
	CHECK(sh("cp clean.img d.img") == 0);
	CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
	cnt = advfs_dom_vol(&dom, 1)->pgs - BLK - 100U;
	CHECK(cnt > BLK + 100U);
	for (i = 0; i < 3; i++)
		rc |= add_file(&dom, i, 10U + i, S_IFREG | 0644U,
		    (i < 2 ? (int64_t)cnt : 1) * ADVFS_PGSZ, "", true);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 3, false);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 100U, cnt, true);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	for (i = 0; i < 3; i++) {
		xr = advfs_rec_find(&pg.bsMCA[i], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(i < 2 ? BLK + 100U :
		    0x7ffffff0U);
		if (i < 2)
			xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(cnt);
	}
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh("cp d.img good.img") == 0);
	CHECK(fsck("-y d.img") == 4);
	CHECK(strstr(out, "there is no space for a copy") != NULL);
	CHECK(strstr(out, "tag 12 has blocks outside of the volume") != NULL);
	CHECK(strstr(out, "is lost") == NULL);
	if (strstr(out, "is lost") != NULL || strstr(out, "no space") == NULL)
		printf("%s\n", out);
	CHECK(sh("cmp d.img good.img") == 0);
	/* The same when it first looks for other damage */
	CHECK(fsck("-y --drop-parts d.img") == 4);
	CHECK(strstr(out, "there is no space for a copy") != NULL);
	CHECK(strstr(out, "something else needs a repair") == NULL);
	CHECK(sh("cmp d.img good.img") == 0);
}

/*
 * A directory with a hole, and with a map from make_long().  The safe repairs
 * close the hole, so all behind it gets another place in the map.  If they end
 * half way they must be able to go on, without a repair that is not safe.
 */
static void
test_cut_dir(void)
{
	static const char *const names[] = { "sub", "file" };
	static const char *const dots[] = { ".", "..", "in" };
	static const uint32_t tags[] = { 11, 10 };
	static const uint32_t dtags[] = { 11, ADVFS_TAG_ROOT, 12 };
	static const uint32_t pages[][2] = { { 3, PAGE }, { PAGE, 3 },
	    { 3, 4 } };
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t k, n, i, cell;
	bool hit;
	int rc;

	for (k = 0; k < 3; k++) {
		printf("== closing a hole of a directory ends half way, %u\n",
		    k);
		CHECK(sh("cp clean.img d.img") == 0);
		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 5, "one\n", true);
		nlink = 2;
		in_dir = ADVFS_TAG_ROOT;
		rc |= add_file(&dom, 1, 11, S_IFDIR | 0755U,
		    40 * ADVFS_PGSZ, "", true);
		nlink = 1;
		in_dir = 0;
		rc |= add_file(&dom, 2, 12, S_IFREG | 0644U, 5, "two\n", true);
		rc |= add_names(&dom, names, tags, 2);
		rc |= advfs_sbm_modify(&dom, 1, BLK + 11U, 1, false);
		rc |= make_long(&dom, 1, 11, pages[k]);
		rc |= long_dir(&dom);
		rc |= add_names_at(&dom, LONG, dots, dtags, 2);
		rc |= add_names_at(&dom, LONG + 60U, &dots[2], &dtags[2], 1);
		/* Page 12 is the first one of the third mcell */
		cell = 6;
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, pages[k][0], &pg);
		xx = advfs_rec_find(&pg.bsMCA[cell], ADVFS_BSR_XTRA_XTNTS,
		    sizeof(*xx), NULL);
		CHECK(xx != NULL);
		if (xx == NULL)
			return;
		xx->bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, pages[k][0],
		    &pg);
		rc |= advfs_sbm_modify(&dom, 1, LONG + 24U, 1, false);
		rc |= advfs_tag_relink(&dom, true);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(sh("cp d.img good.img") == 0);
		CHECK(fsck("-p good.img") == 1);
		CHECK(strstr(out, "has 1 holes") != NULL);
		CHECK(fsck("--strict good.img") == 0);
		/* If a block has no owner, it can be the page of the hole */
		CHECK(sh("cp d.img e.img") == 0);
		CHECK(open_dom(&dom, "e.img") == ADVFS_E_OK);
		CHECK(advfs_sbm_modify(&dom, 1, LONG + 24U, 1, true) ==
		    ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(sh("cp e.img w.img") == 0);
		CHECK(fsck("-p w.img") == 4);
		CHECK(strstr(out, "directory 11 lacks pages") != NULL);
		CHECK(sh("cmp e.img w.img") == 0);
		CHECK(fsck("-y w.img") == 1);
		CHECK(strstr(out, "directory 11 lacks pages") != NULL);
		CHECK(fsck("--strict w.img") == 0);
		for (n = 1, hit = true; hit && n < 200; n++) {
			CHECK(sh("cp d.img w.img") == 0);
			rc = fault("FAULT_WRITE", n, "-p w.img", &hit);
			CHECK(rc == (hit ? 99 : 1));
			CHECK(fsck("-p w.img") <= 1);
			CHECK(fsck("--strict w.img") == 0);
			CHECK(sh("rm -rf sh && mkdir sh") == 0);
			CHECK(fsck("-S sh w.img") == 0);
			CHECK(sh("cat sh/file sh/sub/in | tr -d '\\0'") == 0 &&
			    strcmp(out, "one\ntwo\n") == 0);
		}
		printf("%u writes\n", n - 2U);
		CHECK(n > 3 && n < 200);
	}

	/* The third mcell has only a hole, and the second one leads around it,
	 * so its last extent seems to go on over blocks that are free */
	printf("== a hole of a directory that its map leaves out\n");
	CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, 3, &pg);
	xx = advfs_rec_find(&pg.bsMCA[6], ADVFS_BSR_XTRA_XTNTS, sizeof(*xx),
	    NULL);
	CHECK(xx != NULL);
	if (xx == NULL)
		return;
	xx->xCnt = ADVFS_W16(1);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, 3, &pg);
	for (i = 13; i < 17; i++)
		rc |= advfs_sbm_modify(&dom, 1, LONG + 2U * i, 1, false);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, 4, &pg);
	pg.bsMCA[5].nextMCId.page = 4;
	pg.bsMCA[5].nextMCId.cell = 7;
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, 4, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh("cp d.img w.img") == 0);
	CHECK(fsck("-p w.img") == 4);
	CHECK(strstr(out, "leaves out mcell 3.6") != NULL);
	CHECK(sh("cmp d.img w.img") == 0);
	CHECK(fsck("-y w.img") == 1);
	CHECK(fsck("--strict w.img") == 0);
}

/*
 * The record in front of a chain of extents is damaged.  The chain leads to the
 * pages of the file, so it must not be freed.
 *	0  its type, and it has no extent itself, as with several volumes
 *	1  its length, and it has no extent itself
 *	2  the count of its extents
 *	3  the same, and it has none
 *	4  all of it
 *	5  as 3, but the old extents are still behind the count
 *	6  as 2, but the second extent has no blocks, and can be an old one
 *	7  as 5, but the blocks of the old extents have leaked
 *	8  as 2, but it has only the first extent, with two pages, and the block
 *	   of an old one behind it has leaked
 *	9  as 2, and the reference to the chain is lost
 *	10 the same, and the file begins with a hole
 */
static void
test_map_head(void)
{
	static const uint32_t pages[2] = { 3, 3 };
	static const char *const names[] = { "long", "other" };
	static const uint32_t tags[] = { 10, 11 };
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_mcell_rec_t hdr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t k, n, off;
	int rc;

	for (k = 0; k < 14; k++) {
		printf("== a damaged record in front of a good chain, %u\n", k);
		CHECK(sh("cp clean.img d.img && rm -rf q0 q1 && mkdir q0 q1") ==
		    0);
		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 40 * ADVFS_PGSZ,
		    "", true);
		if (k > 11)
			rc |= add_file(&dom, 1, 11, S_IFREG | 0644U,
			    41 * ADVFS_PGSZ, "other\n", true);
		rc |= add_names(&dom, names, tags, k > 11 ? 2 : 1);
		rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 1, false);
		rc |= make_long(&dom, 0, 10, pages);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		if (k != 2 && k != 9 && k != 10) {
			xr->firstXtnt.xCnt = 0;
			memset(xr->firstXtnt.bsXA, 0,
			    sizeof(xr->firstXtnt.bsXA));
			rc |= advfs_sbm_modify(&dom, 1, LONG, 1, false);
			rc |= advfs_sbm_modify(&dom, 1, LONG + 2U, 1, false);
		}
		if (k > 11) {
			/* A hole, and then page 40 in an mcell of its own */
			xr = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS,
			    sizeof(*xr), NULL);
			CHECK(xr != NULL);
			if (xr == NULL)
				return;
			xr->chainVdIndex = ADVFS_W32(1);
			xr->chainMCId.page = PAGE & 0x7ffffffU;
			xr->chainMCId.cell = 2;
			memset(&pg.bsMCA[2], 0, sizeof(pg.bsMCA[2]));
			pg.bsMCA[2].tag = pg.bsMCA[1].tag;
			pg.bsMCA[2].linkSegment = ADVFS_W16(1);
			off = 0;
			xx = rec_add(&pg.bsMCA[2], &off, ADVFS_BSR_XTRA_XTNTS,
			    sizeof(*xx));
			xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
			xx->xCnt = ADVFS_W16(2);
			xx->bsXA[0].bfPage = ADVFS_W32(40);
			xx->bsXA[0].vdBlk = ADVFS_W32(BLK + 50U);
			xx->bsXA[1].bfPage = ADVFS_W32(41);
			xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
			rc |= advfs_sbm_modify(&dom, 1, BLK + 50U, 1, true);
		}
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(fsck("-p d.img") <= 1);
		CHECK(fsck("-S q0 d.img") == 0);

		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		if (k > 11) {
			/* And the reference is that of the other file */
			xr->chainMCId.page = PAGE & 0x7ffffffU;
			xr->chainMCId.cell = 2;
		}
		if (k < 2 || k > 10) {
			memcpy(&hdr, pg.bsMCA[0].bsMR0, sizeof(hdr));
			if (k == 1)
				hdr.bCnt = 4;
			else
				hdr.type = 200;
			memcpy(pg.bsMCA[0].bsMR0, &hdr, sizeof(hdr));
		} else if (k != 4) {
			xr->firstXtnt.xCnt = ADVFS_W16(200);
			if (k == 5 || k == 7 || k == 8) {
				xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(LONG);
				xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(1);
				xr->firstXtnt.bsXA[1].vdBlk =
				    ADVFS_W32(LONG + 2U);
			}
			if (k > 8) {
				xr->chainVdIndex = 0;
				memset(&xr->chainMCId, 0,
				    sizeof(xr->chainMCId));
			}
			if (k == 10)
				xr->firstXtnt.bsXA[0].vdBlk =
				    ADVFS_W32(ADVFS_XTNT_TERM);
			if (k == 6) {
				xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(LONG);
				xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(1);
				xr->firstXtnt.bsXA[1].vdBlk =
				    ADVFS_W32(ADVFS_XTNT_TERM);
				rc |= advfs_sbm_modify(&dom, 1, LONG, 1, true);
			}
		} else {
			memset(pg.bsMCA[0].bsMR0, 0, sizeof(hdr) + sizeof(*xr));
		}
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		if (k == 7 || k == 8) {
			rc |= advfs_sbm_modify(&dom, 1, LONG, 1, true);
			rc |= advfs_sbm_modify(&dom, 1, LONG + 2U, 1, true);
		}
		if (k < 2 || k == 7 || k == 12) {
			/* Without an extent in front it begins at page 0,
			 * and that is a hole if the map is a good one */
			rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, pages[0],
			    &pg);
			xx = advfs_rec_find(&pg.bsMCA[4], ADVFS_BSR_XTRA_XTNTS,
			    sizeof(*xx), NULL);
			CHECK(xx != NULL);
			if (xx == NULL)
				return;
			if (k != 7) {
				n = ADVFS_R16(xx->xCnt);
				memmove(&xx->bsXA[1], &xx->bsXA[0],
				    n * sizeof(xx->bsXA[0]));
				xx->xCnt = ADVFS_W16((uint16_t)(n + 1U));
				xx->bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
			}
			xx->bsXA[0].bfPage = 0;
			rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, pages[0],
			    &pg);
		}
		if (k == 8)
			rc |= advfs_sbm_modify(&dom, 1, LONG + 1U, 1, true);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);

		rc = fsck("-y d.img");
		if (k > 2 && k != 12) {
			/* Nobody can tell where the file begins, but the chain
			 * stays */
			CHECK(rc == 4);
			CHECK(strstr(out,
			    k == 4 ? "but other mcells have more of its map" :
			    k == 11 ? "the rest of the map does not start at "
			    "page 0" : k == 13 ? "tag 10" :
			    "has 200 extents, but there is only room for 2") !=
			    NULL);
			CHECK(sh("cp d.img again.img") == 0);
			CHECK(fsck("-y d.img") == 4);
			CHECK(sh("cmp d.img again.img") == 0);
			CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
			CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, pages[0],
			    &pg) == ADVFS_E_OK);
			CHECK(ADVFS_R32(pg.bsMCA[5].tag.num) == 10);
			advfs_dom_close(&dom);
			continue;
		}
		CHECK(rc == 1);
		CHECK(fsck("--strict d.img") == 0);
		CHECK(fsck("-S q1 d.img") == 0);
		CHECK(sh("cmp q0/long q1/long") == 0);
	}
}

/*
 * An empty file with a wrong number of extents, and behind its one there is an
 * old one.  garbage: the first one is no extent either, so nothing is known.
 */
static void
test_empty_count(bool garbage)
{
	static const char *const names[] = { "empty" };
	static const uint32_t tags[] = { 20 };
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	int rc;

	printf("== an empty file with a wrong number of extents%s\n", garbage ?
	    ", and no good one" : "");
	CHECK(sh("cp clean.img d.img") == 0);
	CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 0, "", true);
	rc |= add_names(&dom, names, tags, 1);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 20U, 1, false);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.xCnt = ADVFS_W16(200);
	xr->firstXtnt.bsXA[0].bfPage = garbage ? ADVFS_W32(UINT32_MAX) : 0;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(1);
	xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(BLK + 20U);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh("cp d.img g.img") == 0);
	CHECK(fsck("-p g.img") == 4);
	CHECK(sh("cmp d.img g.img") == 0);
	CHECK(fsck("-y g.img") == 1);
	CHECK((strstr(out, "has 200 extents, but there is only room for 2: "
	    "repairing") != NULL) == !garbage);
	CHECK(fsck("--strict g.img") == 0);
	CHECK(sh("rm -rf sh && mkdir sh") == 0);
	CHECK(fsck("-S sh g.img") == 0);
	CHECK(sh("test -f sh/empty && test ! -s sh/empty") ==
	    (garbage ? 1 : 0));
}

/*
 * A file is kept although its map is damaged, and its block is marked free.
 * The copy of a block that two other files have must not go there.
 * header: the one of the record is damaged, and not the number of extents.
 */
static void
test_kept_block(bool header)
{
	static const char *const names[] = { "kept", "one", "two" };
	static const uint32_t tags[] = { 20, 21, 22 };
	advfs_sbm_page_t sbm;
	advfs_extent_rec_t *xr;
	advfs_mcell_rec_t *hdr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	char cmd[128];
	uint32_t b;
	int rc;

	printf("== the block of a file with a damaged %s is free\n", header ?
	    "header" : "map");
	CHECK(sh("cp clean.img d.img") == 0);
	CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 5, "kept\n", true);
	rc |= add_file(&dom, 1, 21, S_IFREG | 0644U, 4, "one\n", true);
	rc |= add_file(&dom, 2, 22, S_IFREG | 0644U, 4, "two\n", true);
	rc |= add_names(&dom, names, tags, 3);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 20U, 1, false);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 22U, 1, false);
	/* The first free block is the one that fsck takes */
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_SBM, 0, &sbm);
	for (b = MSFS_RESERVED_BLKS + 128U; b < 8000U &&
	    (ADVFS_R32(sbm.map[b / 32U]) >> b % 32U & 1U) != 0; b++)
		;
	rc |= advfs_dom_copy(&dom, 1, BLK + 20U, b, false);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[2], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK + 21U);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(b);
	hdr = (void *)pg.bsMCA[0].bsMR0;
	if (header)
		hdr->type = 77;
	else
		xr->firstXtnt.xCnt = ADVFS_W16(200);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-y d.img") == (header ? 1 : 4));
	CHECK(strstr(out, "have another owner: repairing") != NULL);
	snprintf(cmd, sizeof(cmd), "dd if=d.img bs=8192 skip=%u count=1 "
	    "status=none | head -c 5 | grep -qx kept", b);
	CHECK(sh(cmd) == 0);
}

/* A sparse file whose first mcell has lost the way to the others.  Its map
 * ends well, as there is a hole. */
static void
test_hole(void)
{
	advfs_xtra_xt_t *xx;
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_mcell_t *mc;
	uint8_t page[ADVFS_PGSZ];
	uint32_t off, i, k;
	advfs_dom_t dom;
	int rc;

	printf("== a lost reference behind a hole\n");
	for (i = 0; i < 2; i++) {
		static const char *const names[] = { "sparse" };
		static const uint32_t tags[] = { 20 };

		CHECK(sh("cp clean.img h.img") == 0);
		CHECK(open_dom(&dom, "h.img") == ADVFS_E_OK);
		/* In the second case the mcell is behind the size, as after a
		 * crash while the file grew */
		rc = add_file(&dom, 0, 20, S_IFREG | 0644U,
		    i == 0 ? 4 * ADVFS_PGSZ : 5, "file\n", true);
		rc |= add_names(&dom, names, tags, 1);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		mc = &pg.bsMCA[1];
		memset(mc, 0, sizeof(*mc));
		mc->tag = pg.bsMCA[0].tag;
		mc->linkSegment = ADVFS_W16(1);
		off = 0;
		xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
		xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
		xx->xCnt = ADVFS_W16(2);
		xx->bsXA[0].bfPage = ADVFS_W32(2);
		xx->bsXA[0].vdBlk = ADVFS_W32(BLK + 40U);
		xx->bsXA[1].bfPage = ADVFS_W32(4);
		xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS,
		    sizeof(*xr), NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		pg.nextfreeMCId.cell = 2;
		pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - 2U);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		rc |= advfs_sbm_modify(&dom, 1, BLK + 40U, 2, true);
		memset(page, 'h', sizeof(page));
		for (k = 0; k < 2; k++)
			rc |= advfs_dom_write(&dom, 1, BLK + 40U + k, page);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);

		CHECK(sh("cp h.img w.img") == 0);
		if (i == 1) {
			(void)fsck("h.img");
			CHECK(strstr(out, "tag 20") == NULL);
			CHECK(fsck("-p h.img") == 1);
			CHECK(fsck("--strict h.img") == 0);
			continue;
		}
		CHECK(fsck("h.img") == 4);
		CHECK(fsck("-p h.img") == 4);
		CHECK(sh("cmp h.img w.img") == 0);
		CHECK(fsck("-y h.img") == 1);
		CHECK(fsck("--strict h.img") == 0);
		CHECK(sh("rm -rf sh && mkdir sh") == 0);
		CHECK(fsck("-S sh h.img") == 0);
		CHECK(sh("tail -c 16384 sh/sparse | tr -d h | wc -c") == 0);
		CHECK(atoi(out) == 0);
	}
}

/* What is wrong with the image of make_skip() */
enum { S_GOOD, S_BIT, S_SKIP, S_FREE, S_END, S_MOVED,
    S_LOST, S_COPY, S_ATTR, S_OLD_ATTR };

/* How its map is divided: every mcell has an entry for its end, or only the
 * last one.  Then the extent in front of a gap seems to go on over it, in
 * L_INSIDE just over the blocks that the lost mcell has. */
static enum { L_ENDS, L_FULL, L_INSIDE } layout;

/*
 * A file with five pages in three mcells, and one that nothing leads to, with
 * an extended attribute or other blocks for two of the pages.  Flips a bit of
 * the reference in the mcell cell.
 */
static bool
make_skip(const char *image, int what, uint32_t cell, uint32_t bit)
{
	static const char *const names[] = { "file" };
	static const uint32_t tags[] = { 20 };
	uint8_t page[ADVFS_PGSZ], *id, *vd;
	uint32_t off, i, nvd, first;
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_pl_head_t *h;
	advfs_bmt_page_t pg;
	uint32_t blk[2], k;
	advfs_mcell_t *mc;
	advfs_dom_t dom;
	char cmd[64];
	int rc;

	snprintf(cmd, sizeof(cmd), "cp clean.img %s", image);
	if (sh(cmd) != 0 || open_dom(&dom, image) != ADVFS_E_OK)
		return false;
	rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 5 * ADVFS_PGSZ, "0", true);
	rc |= add_names(&dom, names, tags, 1);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	for (i = 1; i < 4; i++) {
		mc = &pg.bsMCA[i];
		memset(mc, 0, sizeof(*mc));
		mc->tag = pg.bsMCA[0].tag;
		mc->linkSegment = ADVFS_W16((uint16_t)i);
		off = 0;
		if (i == 3 && what != S_COPY) {
			h = rec_add(mc, &off, ADVFS_BSR_PROPLIST_HEAD,
			    sizeof(*h) + 16U);
			memset(h, 0, sizeof(*h) + 16U);
			h->pl_num = ADVFS_W32(1);
			h->namelen = ADVFS_W32(7);
			h->valuelen = ADVFS_W32(5);
			memcpy(h->buffer, "user.a", 7);
			memcpy(h->buffer + 8, "value", 5);
			if (what == S_OLD_ATTR)
				h->flags = ADVFS_W64(ADVFS_PL_DELETED);
			break;
		}
		xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
		xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
		xx->xCnt = ADVFS_W16(2);
		first = i == 3 ? 1 : 2U * i - 1U;
		blk[0] = BLK + 40U * i;
		blk[1] = blk[0] + 1U;
		xx->bsXA[1].bfPage = ADVFS_W32(first + 2U);
		xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		if (i == 1 && layout != L_ENDS) {
			blk[0] = layout == L_FULL ? BLK + 40U : BLK + 22U;
			blk[1] = layout == L_FULL ? BLK + 50U : BLK + 21U;
			xx->bsXA[1].bfPage = ADVFS_W32(first + 1U);
			xx->bsXA[1].vdBlk = ADVFS_W32(blk[1]);
		}
		xx->bsXA[0].bfPage = ADVFS_W32(first);
		xx->bsXA[0].vdBlk = ADVFS_W32(blk[0]);
		for (k = 0; k < 2; k++) {
			rc |= advfs_sbm_modify(&dom, 1, blk[k], 1,
			    what != S_END && (what != S_FREE || i != 1));
			memset(page, (int)('0' + 2U * i + k), sizeof(page));
			rc |= advfs_dom_write(&dom, 1, blk[k], page);
		}
	}
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (xr == NULL)
		return false;
	xr->chainVdIndex = ADVFS_W32(1);
	xr->chainMCId.page = PAGE;
	xr->chainMCId.cell = 1;
	xr->firstXtnt.mcellCnt = ADVFS_W16(3);
	if (layout != L_ENDS)
		xr->firstXtnt.xCnt = ADVFS_W16(1);
	mc = &pg.bsMCA[1];
	mc->nextVdIndex = ADVFS_W16(1);
	mc->nextMCId.page = PAGE;
	mc->nextMCId.cell = 2;
	i = 3;
	if (what == S_MOVED)
		rc |= advfs_sbm_modify(&dom, 1, BLK + 21U, 2, true);
	if (what == S_LOST)
		mc->nextMCId.page = 0x7fffffU;
	if (what == S_FREE || what == S_SKIP || what == S_MOVED ||
	    what == S_LOST)
		xr->chainMCId.cell = 2;
	if (what == S_END)
		memset(&xr->chainMCId, 0, sizeof(xr->chainMCId));
	if (what >= S_COPY)
		i = 4;
	if (what == S_BIT) {
		id = cell == 0 ? (uint8_t *)&xr->chainMCId :
		    (uint8_t *)&mc->nextMCId;
		vd = cell == 0 ? (uint8_t *)&xr->chainVdIndex :
		    (uint8_t *)&mc->nextVdIndex;
		nvd = cell == 0 ? 32 : 16;
		if (bit < 32)
			id[bit / 8U] ^= (uint8_t)(1U << (bit % 8U));
		else if (bit < 32 + nvd)
			vd[(bit - 32U) / 8U] ^= (uint8_t)(1U << (bit % 8U));
	}
	pg.nextfreeMCId.cell = i & 0x1fU;
	pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - i);
	if (i == 3) {
		memset(&pg.bsMCA[3], 0, sizeof(pg.bsMCA[3]));
		pg.bsMCA[3].nextMCId.page = PAGE;
		pg.bsMCA[3].nextMCId.cell = 4;
	}
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_tag_relink(&dom, true);
	if (rc == ADVFS_E_OK)
		rc = advfs_dom_commit(&dom);
	advfs_dom_close(&dom);
	return rc == ADVFS_E_OK;
}

/* A reference that leads around a part of a file.  All that is left makes
 * sense, so only the tag in the other mcells tells it. */
static void
test_skip(void)
{
	uint32_t cell, bit;
	int rc;

	printf("== a reference that leads around a part of a file\n");
	for (layout = L_ENDS; layout <= L_INSIDE; layout++) {
		CHECK(make_skip("s.img", S_GOOD, 0, 0));
		CHECK(fsck("--strict s.img") == 0);
		CHECK(sh("rm -rf k0 && mkdir k0") == 0 &&
		    fsck("-S k0 s.img") == 0);

		for (cell = 0; cell < 2; cell++) {
			for (bit = 0; bit < (cell == 0 ? 64U : 48U); bit++) {
				CHECK(make_skip("k.img", S_BIT, cell, bit));
				CHECK(sh("cp k.img w.img") == 0);
				rc = fsck("-p k.img");
				CHECK(rc == 4 || rc == 1 || rc == 0);
				CHECK(sh("rm -rf k1 && mkdir k1") == 0);
				if (rc == 4)
					CHECK(sh("cmp k.img w.img") == 0);
				else
					CHECK(fsck("-S k1 k.img") == 0 &&
					    sh("cmp k0/file k1/file") == 0);
				CHECK(fsck("-y w.img") <= 1);
				CHECK(fsck("--strict w.img") == 0);
				CHECK(sh("rm -rf k1 && mkdir k1") == 0);
				CHECK(fsck("-S k1 w.img") == 0);
				CHECK(sh("cmp k0/file k1/file") == 0);
			}
		}

		CHECK(make_skip("k.img", S_SKIP, 0, 0));
		CHECK(sh("cp k.img w.img") == 0);
		CHECK(sh("rm -rf k1 && mkdir k1") == 0);
		CHECK(fsck("-S k1 k.img") == 4);
		CHECK(strstr(out, "\"file\" (tag 20): not complete: its extent "
		    "map leaves out a part") != NULL);
		/* This is told with a destroyed superblock on volume 2, too */
		CHECK(sh("cp k.img s1.img && rm -rf k1 && mkdir k1") == 0);
		CHECK(second_vol("s1.img", "s2.img", true) == ADVFS_E_OK);
		CHECK(no_cells("s2.img") == ADVFS_E_OK);
		CHECK(list_second("s1.img") == ADVFS_E_OK);
		CHECK(sh("dd if=/dev/zero of=s2.img bs=8192 seek=16 count=1 "
		    "conv=notrunc") == 0);
		CHECK(fsck("-S k1 s1.img s2.img") == 4);
		CHECK(strstr(out, "\"file\" (tag 20): not complete: its extent "
		    "map leaves out a part") != NULL);
		CHECK(fsck("k.img") == 4);
		CHECK(strstr(out, "tag 20: its extent map leaves out mcell") !=
		    NULL);
		CHECK(fsck("-p k.img") == 4);
		CHECK(sh("cmp k.img w.img") == 0);
		CHECK(fsck("-y k.img") == 1);
		CHECK(fsck("--strict k.img") == 0);
		CHECK(sh("rm -rf k1 && mkdir k1") == 0);
		CHECK(fsck("-S k1 k.img") == 0);
		CHECK(sh("cmp k0/file k1/file") == 0);

		/* It cannot be linked because its own reference is wrong, too,
		 * but nothing may take it */
		CHECK(make_skip("k.img", S_LOST, 0, 0));
		CHECK(sh("cp k.img w.img") == 0);
		CHECK(fsck("-p k.img") == 4);
		CHECK(strstr(out, "tag 20: its extent map leaves out mcell") !=
		    NULL);
		CHECK(sh("cmp k.img w.img") == 0);
		CHECK(fsck("-y k.img") == 4);
		CHECK(fsck("k.img") == 4);
		CHECK(strstr(out, "tag 20: its extent map leaves out mcell") !=
		    NULL);
	}
	layout = L_ENDS;
	CHECK(make_skip("s.img", S_GOOD, 0, 0));
	CHECK(sh("rm -rf k0 && mkdir k0") == 0 &&
	    fsck("-S k0 s.img") == 0);

	/* The blocks were never allocated: this is from a crash */
	CHECK(make_skip("k.img", S_FREE, 0, 0));
	CHECK(fsck("-p k.img") == 1);
	CHECK(fsck("--strict k.img") == 0);

	CHECK(make_skip("k.img", S_END, 0, 0));
	CHECK(fsck("-p k.img") == 1);
	CHECK(fsck("--strict k.img") == 0);

	/* An old copy of a part, whose blocks were not freed yet */
	CHECK(make_skip("k.img", S_COPY, 0, 0));
	CHECK(sh("cp k.img w.img") == 0);
	CHECK(fsck("-p k.img") == 4);
	CHECK(strstr(out, "has other blocks for page 1 than") != NULL);
	CHECK(sh("cmp k.img w.img") == 0);
	CHECK(fsck("-y k.img") == 1);
	CHECK(fsck("--strict k.img") == 0);
	CHECK(sh("rm -rf k1 && mkdir k1") == 0);
	CHECK(fsck("-S k1 k.img") == 0 && sh("cmp k0/file k1/file") == 0);

	/* The same without an end behind it: the file was moved */
	layout = L_FULL;
	CHECK(make_skip("k.img", S_MOVED, 0, 0));
	CHECK(sh("rm -rf k0 && mkdir k0") == 0 &&
	    fsck("-S k0 k.img") == 4);
	CHECK(sh("cp k.img w.img") == 0);
	CHECK(fsck("-p k.img") == 4);
	CHECK(strstr(out, "has other blocks for page 1 than") != NULL);
	CHECK(sh("cmp k.img w.img") == 0);
	CHECK(fsck("-y k.img") == 1);
	CHECK(fsck("--strict k.img") == 0);
	CHECK(sh("rm -rf k1 && mkdir k1") == 0);
	CHECK(fsck("-S k1 k.img") == 0 && sh("cmp k0/file k1/file") == 0);
	layout = L_ENDS;
	CHECK(make_skip("s.img", S_GOOD, 0, 0));
	CHECK(sh("rm -rf k0 && mkdir k0") == 0 &&
	    fsck("-S k0 s.img") == 0);

	/* An attribute that no list has */
	CHECK(make_skip("k.img", S_ATTR, 0, 0));
	CHECK(sh("cp k.img w.img") == 0);
	CHECK(fsck("k.img") == 4);
	CHECK(strstr(out, "tag 20: mcell") != NULL);
	CHECK(fsck("-p k.img") == 4);
	CHECK(sh("cmp k.img w.img") == 0);
	CHECK(fsck("-y k.img") == 1);
	CHECK(fsck("--strict k.img") == 0);
	/* But one that was deleted can be left by a crash */
	CHECK(make_skip("k.img", S_OLD_ATTR, 0, 0));
	CHECK(fsck("-p k.img") == 1);
	CHECK(fsck("--strict k.img") == 0);
}

/*
 * A map from make_long() whose first reference leads to a free mcell.  An
 * interrupted repair of another file can leave that, and also blocks that are
 * allocated and that nobody has.  They tell nothing about the pages that the
 * mcell had.
 */
static void
test_freed(void)
{
	static const char *const names[] = { "long" };
	static const uint32_t tags[] = { 10 };
	static const uint32_t pages[2] = { 3, 3 };
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	int rc;

	printf("== the next mcell of a map was freed\n");
	CHECK(sh("cp clean.img f.img") == 0);
	CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 40 * ADVFS_PGSZ, "", true);
	rc |= add_names(&dom, names, tags, 1);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 1, false);
	rc |= make_long(&dom, 0, 10, pages);
	/* It had the pages 2 to 6 */
	rc |= advfs_sbm_modify(&dom, 1, LONG + 2U, 6, true);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, pages[0], &pg);
	memset(&pg.bsMCA[4], 0, sizeof(pg.bsMCA[4]));
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, pages[0], &pg);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	/* The first run makes the list of free mcells */
	CHECK(fsck("-y f.img") == 4);
	CHECK(fsck("-y f.img") == 4);
	CHECK(strstr(out, "what is between that and mcell 3.5 on volume 1, "
	    "with page 7, is not known") != NULL);
}

/*
 * The map from test_freed() has blocks that are not known, so nothing without
 * an owner is freed.  A file that is given up must not come back then.
 */
static void
test_given_up(void)
{
	static const char *const names[] = { "long", "norec" };
	static const uint32_t tags[] = { 10, 12 };
	static const uint32_t pages[2] = { 3, 3 };
	advfs_mcell_rec_t *hdr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	int rc;

	printf("== a file is given up while owners are not known\n");
	CHECK(sh("cp clean.img u.img") == 0);
	CHECK(open_dom(&dom, "u.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 40 * ADVFS_PGSZ, "", true);
	rc |= add_file(&dom, 1, 12, S_IFREG | 0644U, 5, "12345", true);
	rc |= add_names(&dom, names, tags, 2);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 1, false);
	rc |= make_long(&dom, 0, 10, pages);
	rc |= advfs_sbm_modify(&dom, 1, LONG + 2U, 6, true);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, pages[0], &pg);
	memset(&pg.bsMCA[4], 0, sizeof(pg.bsMCA[4]));
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, pages[0], &pg);
	/* The other one has no extents any more, only wrong bytes */
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	hdr = (advfs_mcell_rec_t *)(void *)pg.bsMCA[1].bsMR0;
	CHECK(hdr->type == ADVFS_BSR_XTNTS);
	hdr->type = 200;
	memset(hdr + 1, 0xff, sizeof(advfs_extent_rec_t));
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-y u.img") == 4);
	CHECK(strstr(out, "tag 12 has no valid extent record: repairing") !=
	    NULL);
	CHECK(sh("cp u.img w.img") == 0);
	CHECK(fsck("-n u.img") == 4);
	CHECK(strstr(out, "tag 12") == NULL);
	CHECK(fsck("-y u.img") == 4);
	CHECK(strstr(out, "repairing") == NULL);
	CHECK(sh("cmp u.img w.img") == 0);
}

/*
 * Two wrong references in one file.  It has a page in each of the mcells 0 to
 * 4, and only the last has an entry for the end, so that no hole tells about
 * the gaps.
 */
static void
test_two(void)
{
	static const char *const names[] = { "file" };
	static const uint32_t tags[] = { 20 };
	static const char *const inner[] = { "in1", "in2", "in3", "in4" };
	static const uint32_t itags[] = { 31, 32, 33, 34 };
	uint8_t page[ADVFS_PGSZ];
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	advfs_mcell_t *mc;
	advfs_dom_t dom;
	uint32_t i, k, off;
	int rc;

	printf("== two references that lead around parts of a file\n");
	/* 0: a good one.  1: two gaps.  2: also a bad reference in what is
	 * left out.  3: like 1, but another file has the block behind.  4: like
	 * 3, with a directory that has a name on each page. */
	for (k = 0; k < 5; k++) {
		CHECK(sh("cp clean.img t2.img") == 0);
		CHECK(open_dom(&dom, "t2.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 5 * ADVFS_PGSZ, "0",
		    true);
		if (k == 4) {
			rc |= add_file(&dom, 0, 20, S_IFDIR | 0755U,
			    5 * ADVFS_PGSZ, "", true);
			rc |= make_dir(&dom, 20, 20);
		}
		rc |= add_names(&dom, names, tags, 1);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS,
		    sizeof(*xr), NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		xr->firstXtnt.xCnt = ADVFS_W16(1);
		xr->chainVdIndex = ADVFS_W32(1);
		xr->chainMCId.page = PAGE;
		xr->chainMCId.cell = k == 0 ? 1 : 2;
		for (i = 1; i < 5; i++) {
			mc = &pg.bsMCA[i];
			memset(mc, 0, sizeof(*mc));
			mc->tag = pg.bsMCA[0].tag;
			off = 0;
			xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS,
			    sizeof(*xx));
			xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
			xx->xCnt = ADVFS_W16(i == 4 ? 2 : 1);
			xx->bsXA[0].bfPage = ADVFS_W32(i);
			xx->bsXA[0].vdBlk = ADVFS_W32(BLK + 20U + 10U * i);
			xx->bsXA[1].bfPage = ADVFS_W32(i + 1U);
			xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
			if (i < 4) {
				mc->nextVdIndex = ADVFS_W16(1);
				mc->nextMCId.page = PAGE;
				mc->nextMCId.cell = (i + 1U) & 0x1fU;
			}
			memset(page, k == 4 ? 0 : (int)('0' + i), sizeof(page));
			rc |= advfs_dom_write(&dom, 1, BLK + 20U + 10U * i,
			    page);
			if (k == 4)
				rc |= add_names_at(&dom, BLK + 20U + 10U * i,
				    &inner[i - 1U], &itags[i - 1U], 1);
			rc |= advfs_sbm_modify(&dom, 1, BLK + 20U + 10U * i, 1,
			    true);
		}
		if (k == 1 || k >= 3)
			pg.bsMCA[2].nextMCId.cell = 4;
		if (k == 2)
			pg.bsMCA[1].nextMCId.page = 0x7fffffU;
		pg.nextfreeMCId.page = PAGE;
		pg.nextfreeMCId.cell = 5;
		pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - 5U);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		for (i = 0; k == 4 && i < 4; i++)
			rc |= add_file(&dom, 6U + i, itags[i], S_IFREG | 0644U,
			    3, inner[i], true);
		if (k >= 3) {
			static const char *const other[] = { "other" };
			static const uint32_t otags[] = { 41 };

			/* Right behind the block of page 2 */
			rc |= add_file(&dom, 5, 41, S_IFREG | 0644U, 6,
			    "other\n", true);
			rc |= add_names(&dom, other, otags, 1);
		}
		rc |= advfs_tag_relink(&dom, true);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);

		CHECK(sh("rm -rf k1 && mkdir k1") == 0);
		if (k == 0) {
			CHECK(fsck("--strict t2.img") == 0);
			CHECK(fsck("-S k1 t2.img") == 0);
			CHECK(sh("mv k1/file two") == 0);
			continue;
		}
		CHECK(fsck("-S k1 t2.img") == 4);
		CHECK(strstr(out, "leaves out a part") != NULL);
		CHECK(sh("rm -rf k1 && mkdir k1") == 0);
		CHECK(sh("cp t2.img w.img") == 0);
		CHECK(fsck("-p t2.img") == 4);
		CHECK(sh("cmp t2.img w.img") == 0);
		if (k == 2) {
			/* Nothing may take the lost mcell, however often */
			for (i = 0; i < 2; i++) {
				CHECK(fsck("-y t2.img") == 4);
				CHECK(strstr(out, "leaves out mcell 2.1") !=
				    NULL);
				CHECK(strstr(out, "other blocks") == NULL);
			}
			continue;
		}
		CHECK(fsck("-y t2.img") == 1);
		CHECK(strstr(out, "Freed") == NULL);
		CHECK(fsck("--strict t2.img") == 0);
		CHECK(fsck("-S k1 t2.img") == 0);
		if (k == 4)
			CHECK(sh("cd k1/file && cat in1 in2 in3 in4") == 0 &&
			    strcmp(out, "in1in2in3in4") == 0);
		else
			CHECK(sh("cmp two k1/file") == 0);
		if (k >= 3)
			CHECK(sh("cat k1/other") == 0 &&
			    strcmp(out, "other\n") == 0);
	}
}

/*
 * A file whose blocks were in one piece, until holes were punched into it.
 * Then the extent in front of an mcell that is left out seems to go on over
 * its holes, and has the right blocks everywhere else.  It has 8 pages.
 */
static void
test_holes(void)
{
	static const char *const names[] = { "file" };
	static const uint32_t tags[] = { 20 };
	/* The first page of an extent or hole in the mcells 1 to 3 */
	static const struct {
		uint32_t	n[3], page[3][2];
		bool		hole[3][2];
	} map[] = {
		/* It starts with a hole */
		{ { 2, 1, 2 }, { { 1, 2 }, { 4, 0 }, { 7, 8 } },
		    { { true, false }, { true, false }, { false, true } } },
		/* It ends with one */
		{ { 2, 2, 2 }, { { 1, 2 }, { 4, 5 }, { 7, 8 } },
		    { { false, true }, { false, true }, { false, true } } },
	};
	const uint32_t blk = BLK + 40U;
	uint8_t page[ADVFS_PGSZ];
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	uint32_t i, k, m, b, off, skip, sbm;
	advfs_mcell_t *mc;
	advfs_dom_t dom;
	bool hole, hit;
	int rc;

	printf("== an mcell with holes that is left out\n");
	for (m = 0; m < 2; m++) {
		/* 0: a good one.  Then the mcell that is left out.  3: none is,
		 * but there is one for a hole that was never made */
		for (skip = 0; skip < 4 - m; skip++) {
			CHECK(sh("cp clean.img h.img") == 0);
			CHECK(open_dom(&dom, "h.img") == ADVFS_E_OK);
			rc = add_file(&dom, 0, 20, S_IFREG | 0644U,
			    8 * ADVFS_PGSZ, "", true);
			rc |= advfs_sbm_modify(&dom, 1, BLK + 20U, 1, false);
			rc |= add_names(&dom, names, tags, 1);
			rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE,
			    &pg);
			xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS,
			    sizeof(*xr), NULL);
			CHECK(xr != NULL);
			if (xr == NULL)
				return;
			xr->firstXtnt.mcellCnt = ADVFS_W16(4);
			xr->firstXtnt.xCnt = ADVFS_W16(1);
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(blk);
			xr->chainVdIndex = ADVFS_W32(1);
			xr->chainMCId.page = PAGE;
			xr->chainMCId.cell = skip == 1 ? 2 : 1;
			for (b = 0, hole = false, i = 0; i < 3; i++) {
				mc = &pg.bsMCA[i + 1U];
				memset(mc, 0, sizeof(*mc));
				mc->tag = pg.bsMCA[0].tag;
				off = 0;
				xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS,
				    sizeof(*xx));
				xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
				xx->xCnt = ADVFS_W16((uint16_t)map[m].n[i]);
				for (k = 0; k < map[m].n[i]; k++) {
					for (; b < map[m].page[i][k]; b++) {
						memset(page, (int)('0' + b),
						    sizeof(page));
						rc |= advfs_dom_write(&dom, 1,
						    blk + b, page);
						if (!hole)
							rc |= advfs_sbm_modify(
							    &dom, 1, blk + b,
							    1, true);
					}
					hole = map[m].hole[i][k];
					xx->bsXA[k].bfPage = ADVFS_W32(b);
					xx->bsXA[k].vdBlk = ADVFS_W32(hole ?
					    ADVFS_XTNT_TERM : blk + b);
				}
				if (i < 2) {
					mc->nextVdIndex = ADVFS_W16(1);
					mc->nextMCId.page = PAGE;
					mc->nextMCId.cell = (skip == 2 &&
					    i == 0 ? 3U : i + 2U) & 0x1fU;
				}
			}
			k = 4;
			if (skip == 3) {
				/* As mcell 1, but page 2 is a hole, too */
				mc = &pg.bsMCA[k++];
				*mc = pg.bsMCA[1];
				mc->nextVdIndex = 0;
				memset(&mc->nextMCId, 0, sizeof(mc->nextMCId));
				off = 0;
				xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS,
				    sizeof(*xx));
				xx->xCnt = ADVFS_W16(4);
				xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
				xx->bsXA[2].bfPage = ADVFS_W32(3);
				xx->bsXA[2].vdBlk = ADVFS_W32(blk + 3U);
				xx->bsXA[3].bfPage = ADVFS_W32(4);
				xx->bsXA[3].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
			}
			pg.nextfreeMCId.cell = k & 0x1fU;
			pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - k);
			rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE,
			    &pg);
			sbm = dom.vol[0].rsv[ADVFS_RSV_SBM].run[0].blk;
			rc |= advfs_tag_relink(&dom, true);
			CHECK(rc == ADVFS_E_OK &&
			    advfs_dom_commit(&dom) == ADVFS_E_OK);
			advfs_dom_close(&dom);

			CHECK(sh("rm -rf h1 && mkdir h1") == 0);
			if (skip == 3) {
				CHECK(fsck("-p h.img") == 1);
				CHECK(strstr(out, "leaves out") == NULL);
				CHECK(fsck("--strict h.img") == 0);
				CHECK(fsck("-S h1 h.img") == 0);
				CHECK(sh("cmp holes h1/file") == 0);
				continue;
			}
			if (skip == 0) {
				CHECK(fsck("--strict h.img") == 0);
				CHECK(fsck("-S h1 h.img") == 0);
				CHECK(sh("mv h1/file holes") == 0);
				continue;
			}
			CHECK(fsck("-S h1 h.img") == 4);
			CHECK(strstr(out, "leaves out a part") != NULL);
			CHECK(sh("rm -rf h1 && mkdir h1") == 0);
			/* Nothing can be found without the storage bitmap */
			CHECK(fault("FAULT_PAGE", sbm, "-S h1 h.img", &hit) ==
			    4 && hit);
			CHECK(strstr(out, "cannot be checked") != NULL);
			CHECK(sh("rm -rf h1 && mkdir h1") == 0);
			CHECK(sh("cp h.img w.img") == 0);
			CHECK(fsck("-p h.img") == 4);
			CHECK(strstr(out, "leaves out mcell") != NULL);
			CHECK(sh("cmp h.img w.img") == 0);
			CHECK(fsck("-y h.img") == 1);
			CHECK(fsck("--strict h.img") == 0);
			CHECK(fsck("-S h1 h.img") == 0);
			CHECK(sh("cmp holes h1/file") == 0);
		}
	}
}

/* A map that can be read, but that no module writes, and blocks that nothing
 * uses: one can be the reason for the other */
static void
test_odd(void)
{
	static const struct {
		uint16_t	n;
		uint32_t	page[2], blk[2];
		const char	*msg;
	} odd[] = {
		{ 0, { 0, 1 }, { BLK + 20U, ADVFS_XTNT_TERM },
		    "has an extent map without an entry" },
		{ 2, { 0, 0 }, { BLK + 20U, ADVFS_XTNT_TERM },
		    "has an extent without pages" },
		{ 2, { 0, 1 }, { ADVFS_XTNT_TERM, ADVFS_XTNT_TERM },
		    "has a hole at the end" },
		{ 2, { 1, 2 }, { BLK + 60U, ADVFS_XTNT_TERM },
		    "has an extent map that starts behind page 0" },
	};
	static const char *const names[] = { "file" };
	static const uint32_t tags[] = { 20 };
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	advfs_xtra_xt_t *xx;
	uint32_t i, k, leak, off;
	int rc;

	printf("== extent maps that can be shorter than they were\n");
	for (i = 0; i < 2U * sizeof(odd) / sizeof(odd[0]); i++) {
		leak = i % 2U;
		CHECK(sh("cp clean.img o.img") == 0);
		CHECK(open_dom(&dom, "o.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 5, "file\n", true);
		rc |= add_names(&dom, names, tags, 1);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS,
		    sizeof(*xr), NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		xr->firstXtnt.xCnt = ADVFS_W16(odd[i / 2U].n);
		for (k = 0; k < 2; k++) {
			xr->firstXtnt.bsXA[k].bfPage =
			    ADVFS_W32(odd[i / 2U].page[k]);
			xr->firstXtnt.bsXA[k].vdBlk =
			    ADVFS_W32(odd[i / 2U].blk[k]);
		}
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		rc |= advfs_sbm_modify(&dom, 1, BLK + 20U, 1, leak != 0);
		if (odd[i / 2U].blk[0] == BLK + 60U)
			rc |= advfs_sbm_modify(&dom, 1, BLK + 60U, 1, true);
		rc |= advfs_tag_relink(&dom, true);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		if (leak == 0) {
			CHECK(fsck("--strict o.img") == 0);
			continue;
		}
		CHECK(sh("cp o.img w.img") == 0);
		CHECK(fsck("-p o.img") == 4);
		CHECK(strstr(out, odd[i / 2U].msg) != NULL);
		CHECK(sh("cmp o.img w.img") == 0);
		CHECK(fsck("-y o.img") == 1);
		CHECK(strstr(out, "Freed 1 blocks") != NULL);
		CHECK(fsck("--strict o.img") == 0);
	}
	/* An mcell that adds nothing: 0: without an entry, 1: with the end.
	 * 2: also a file that was deleted in use, whose blocks are free only
	 * after the first round: they are not from the other one. */
	for (i = 0; i < 3; i++) {
		CHECK(sh("cp clean.img o.img") == 0);
		CHECK(open_dom(&dom, "o.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 5, "file\n", true);
		rc |= add_names(&dom, names, tags, 1);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS,
		    sizeof(*xr), NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		if (i > 0)
			xr->firstXtnt.xCnt = 0;
		xr->chainVdIndex = ADVFS_W32(1);
		xr->chainMCId.page = PAGE;
		xr->chainMCId.cell = 1;
		memset(&pg.bsMCA[1], 0, sizeof(pg.bsMCA[1]));
		pg.bsMCA[1].tag = pg.bsMCA[0].tag;
		off = 0;
		xx = rec_add(&pg.bsMCA[1], &off, ADVFS_BSR_XTRA_XTNTS,
		    sizeof(*xx));
		xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
		xx->xCnt = ADVFS_W16(i > 0 ? 1 : 0);
		xx->bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		pg.nextfreeMCId.page = PAGE;
		pg.nextfreeMCId.cell = 2;
		pg.freeMcellCnt = ADVFS_W32(ADVFS_BSPG_CELLS - 2U);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		if (i > 0)
			rc |= advfs_sbm_modify(&dom, 1, BLK + 20U, 1, false);
		if (i < 2)
			rc |= advfs_sbm_modify(&dom, 1, BLK + 60U, 1, true);
		nlink = 0;
		if (i == 2)
			rc |= add_file(&dom, 2, 21, S_IFREG | 0644U, 5,
			    "gone\n", true);
		nlink = 1;
		rc |= advfs_tag_relink(&dom, true);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		if (i == 2) {
			CHECK(fsck("-p o.img") == 1);
			CHECK(strstr(out, "Freed 1 blocks") != NULL);
			CHECK(fsck("--strict o.img") == 0);
			continue;
		}
		CHECK(fsck("-p o.img") == 4);
		CHECK(strstr(out, i == 0 ? "has an mcell without extents" :
		    "has a chain of mcells without a page") != NULL);
		CHECK(fsck("-y o.img") == 1);
		CHECK(fsck("--strict o.img") == 0);
	}
	CHECK(sh("cp clean.img o.img") == 0);
	CHECK(open_dom(&dom, "o.img") == ADVFS_E_OK);
	CHECK(advfs_sbm_modify(&dom, 1, BLK + 20U, 3, true) == ADVFS_E_OK);
	CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-p o.img") == 1);
	CHECK(strstr(out, "Freed 3 blocks") != NULL);
}

/* Two directories with the same page: a repair for one of them would be damage
 * for the other, until it has a page of its own */
static void
test_same_page(void)
{
	static const char *const names[] = { "d1", "d2" };
	static const char *const inner[] = { "sub" };
	static const uint32_t tags[] = { 20, 21 }, itags[] = { 22 };
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t i;
	int rc = 0;

	printf("== two directories with the same page\n");
	CHECK(sh("cp clean.img sp.img") == 0);
	CHECK(open_dom(&dom, "sp.img") == ADVFS_E_OK);
	for (i = 0; i < 3; i++) {
		rc |= add_file(&dom, i, 20U + i, S_IFDIR | 0755U, ADVFS_PGSZ,
		    "", true);
		rc |= make_dir(&dom, 20U + i, 20U + i);
	}
	rc |= add_names(&dom, names, tags, 2);
	rc |= add_names_at(&dom, BLK + 20U, inner, itags, 1);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK + 20U);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 21U, 1, false);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(sh("cp sp.img w.img") == 0);
	CHECK(fsck("-p sp.img") == 4);
	CHECK(strstr(out, "have another owner") != NULL);
	CHECK(strstr(out, "repairing") == NULL);
	CHECK(sh("cmp sp.img w.img") == 0);
	CHECK(fsck("-y sp.img") == 1);
	CHECK(fsck("--strict sp.img") == 0);
	CHECK(sh("rm -rf k1 && mkdir k1") == 0 && fsck("-S k1 sp.img") == 0);
	CHECK(sh("test -d k1/d1/sub && test -d k1/d2") == 0);
}

/* The hole of a file got the number of a block of the metadata.  A copy of that
 * would show it to the owner of the file. */
static void
test_hole_meta(bool is_dir)
{
	static const char *const names[] = { "file" };
	static const uint32_t tags[] = { 20 };
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	int rc;

	printf("== a hole that leads to the superblock%s\n",
	    is_dir ? ", directory" : "");
	CHECK(sh("cp clean.img hm.img") == 0);
	CHECK(open_dom(&dom, "hm.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 20, is_dir ? S_IFDIR | 0755U : S_IFREG | 0644U,
	    ADVFS_PGSZ, "", true);
	rc |= add_names(&dom, names, tags, 1);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(MSFS_FAKE_SB_BLK);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 20U, 1, false);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(fsck("-y hm.img") == 1);
	CHECK(strstr(out, "have another owner") != NULL);
	CHECK(strstr(out, "tag 20: pages 0-0 led to blocks that no file can "
	    "have, and read as zeros now") != NULL);
	CHECK(fsck("--strict hm.img") == 0);
	CHECK(sh("rm -rf k1 && mkdir k1") == 0 && fsck("-S k1 hm.img") == 0);
	CHECK(sh(is_dir ? "test -d k1/file" :
	    "head -c 8192 /dev/zero | cmp - k1/file") == 0);
}

/*
 * The map of a part of the metadata leads to the block of a file.  Then -y must
 * not take what is there for metadata: earlier repairs can have written a header
 * to it, and the data of the file can look like one.
 */
static void
test_meta_file(enum advfs_rsv f)
{
	static const char *const names[] = { "file" };
	static const uint32_t tags[] = { 20 };
	uint8_t page[ADVFS_PGSZ];
	const uint32_t to = BLK + 20U;
	advfs_mcell_id_t next;
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	advfs_mcell_t *mc;
	advfs_dom_t dom;
	uint32_t i, n, at, end, blk, cell, k = 0, off = 0;
	char cmd[200];
	int rc;

	printf("== the map of reserved file %d leads to a file\n", (int)f);
	CHECK(sh("cp clean.img mf.img") == 0);
	CHECK(open_dom(&dom, "mf.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 20, S_IFREG | 0644U, ADVFS_PGSZ, "", true);
	rc |= add_names(&dom, names, tags, 1);
	if (f == ADVFS_RSV_LOG) {
		/* Not clean, so -y starts a new one */
		rc |= make_log(&dom, LOG, 4);
		rc |= log_blocks(&dom, BLK + 10U, 1);
	}
	CHECK(dom.vol[0].rsv[f].nrun == 1);
	if (dom.vol[0].rsv[f].nrun != 1)
		return;
	n = dom.vol[0].rsv[f].npages;
	blk = dom.vol[0].rsv[f].run[0].blk;
	/* The last page, one more, or the first */
	at = f == ADVFS_RSV_BMT ? n - 1U : f == ADVFS_RSV_TAGDIR ? n : 1U;
	end = f == ADVFS_RSV_TAGDIR ? n + 1U : n;

	for (i = 0; i < sizeof(page); i++)
		page[i] = (uint8_t)('A' + i % 26U);
	if (f == ADVFS_RSV_TAGDIR) {
		/* A number and zeros are a valid header of a tag page */
		memset(page, 0, sizeof(advfs_tdir_pg_hdr_t));
		*(uint32_t *)(void *)page = ADVFS_W32(at);
	}
	rc |= advfs_dom_write(&dom, 1, to, page);

	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &pg);
	xr = advfs_rec_find(&pg.bsMCA[f], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	cell = pg.nextfreeMCId.cell;
	CHECK(rc == ADVFS_E_OK && xr != NULL && cell < ADVFS_BSPG_CELLS);
	if (xr == NULL || cell >= ADVFS_BSPG_CELLS)
		return;
	mc = &pg.bsMCA[cell];
	next = mc->nextMCId;
	pg.nextfreeMCId = next;
	pg.freeMcellCnt = ADVFS_W32(ADVFS_R32(pg.freeMcellCnt) - 1U);
	memset(mc, 0, sizeof(*mc));
	mc->tag = pg.bsMCA[f].tag;
	xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
	xx->blksPerPage = ADVFS_W32(ADVFS_PGSZ_IN_BLKS);
	xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(at);
	if (f == ADVFS_RSV_LOG) {
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(to);
		xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(blk + 1U);
	} else {
		xx->bsXA[k].bfPage = ADVFS_W32(at);
		xx->bsXA[k++].vdBlk = ADVFS_W32(to);
	}
	xx->bsXA[k].bfPage = ADVFS_W32(end);
	xx->bsXA[k++].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	xx->xCnt = ADVFS_W16((uint16_t)k);
	xr->firstXtnt.mcellCnt = ADVFS_W16(2);
	xr->chainVdIndex = ADVFS_W16(1);
	xr->chainMCId.page = 0;
	xr->chainMCId.cell = cell & 0x1fU;
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &pg);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	(void)snprintf(cmd, sizeof(cmd),
	    "dd if=mf.img bs=8192 skip=%u count=1 of=want.bin 2>/dev/null", to);
	CHECK(sh(cmd) == 0);

	CHECK(fsck("-p mf.img") == 4);
	CHECK(fsck("-y mf.img") == 1);
	CHECK(strstr(out, "tag 20: some of the blocks") != NULL);
	CHECK(strstr(out, "read as zeros") == NULL);
	CHECK(fsck("--strict mf.img") == 0);
	CHECK(sh("rm -rf k1 && mkdir k1") == 0 && fsck("-S k1 mf.img") == 0);
	CHECK(sh("cmp want.bin k1/file") == 0);
}

/* The free list of a BMT page leads into a file */
static void
test_free_list(void)
{
	static const char *const names[] = { "file" };
	static const uint32_t tags[] = { 20 };
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	int rc;

	printf("== a free list that leads to a file in use\n");
	CHECK(sh("cp clean.img l2.img") == 0);
	CHECK(open_dom(&dom, "l2.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 20, S_IFREG | 0644U, 5, "file\n", true);
	rc |= add_names(&dom, names, tags, 1);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	pg.nextfreeMCId.cell = 0;
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	/* The tag is damaged, too: only the mcell knows the file */
	{
		advfs_tag_record_t rec;

		memset(&rec, 0, sizeof(rec));
		rec.u.inuse.seqNo = ADVFS_W16(ADVFS_TD_IN_USE | 1U);
		rec.u.inuse.vdIndex = ADVFS_W16(1);
		rec.u.inuse.bfMCId.page = PAGE;
		rec.u.inuse.bfMCId.cell = 9;
		rc |= advfs_tag_write(&dom, 20, &rec);
	}
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-p l2.img") == 1);
	CHECK(fsck("--strict l2.img") == 0);
	CHECK(sh("mkdir sl") == 0);
	CHECK(fsck("-S sl l2.img") == 0);
	CHECK(sh("cat sl/file") == 0 && strcmp(out, "file\n") == 0);
}

/* Take the page of a file from add_file() away, and give it an attribute */
static int
make_empty(advfs_dom_t *dom, uint32_t cell, uint32_t tag, uint32_t mtime)
{
	advfs_bmt_page_t pg;
	advfs_extent_rec_t *xr;
	advfs_fs_stat_t *st;
	advfs_pl_head_t *h;
	advfs_mcell_t *mc = &pg.bsMCA[cell];
	advfs_mcell_rec_t hdr;
	uint32_t off = 0;
	int rc;

	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	st = advfs_rec_find(mc, ADVFS_BMTR_FS_STAT, sizeof(*st), NULL);
	if (rc != ADVFS_E_OK || xr == NULL || st == NULL)
		return -1;
	xr->firstXtnt.xCnt = ADVFS_W16(1);
	memset(xr->firstXtnt.bsXA, 0, sizeof(xr->firstXtnt.bsXA));
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	st->advfs_st_mtime = (int64_t)ADVFS_W64(mtime);
	for (;;) {
		memcpy(&hdr, mc->bsMR0 + off, sizeof(hdr));
		if (hdr.type == 0)
			break;
		off += (hdr.bCnt + 3U) & ~3U;
	}
	h = rec_add(mc, &off, ADVFS_BSR_PROPLIST_HEAD, sizeof(*h) + 16U);
	memset(h, 0, sizeof(*h) + 16U);
	h->pl_num = ADVFS_W32(1);
	h->namelen = ADVFS_W32(7);
	h->valuelen = ADVFS_W32(5);
	memcpy(h->buffer, "user.a", 7);
	memcpy(h->buffer + 8, "value", 5);
	rc = advfs_rsv_write(dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	return rc | advfs_sbm_modify(dom, 1, BLK + tag, 1, false);
}

/* Entries in the root directory get another sequence number */
static int
make_older(advfs_dom_t *dom, const char *const names[], uint32_t n)
{
	const uint32_t seq = ADVFS_W32(ADVFS_TD_IN_USE | 2U);
	uint8_t page[ADVFS_PGSZ];
	advfs_dirent_t de;
	uint32_t off, i;
	int rc;

	rc = advfs_dom_read(dom, 1, ROOT, page);
	for (off = 0; advfs_dirent_decode(page, off, &de) == 1;
	    off += de.size) {
		for (i = 0; i < n; i++) {
			if (strcmp(de.name, names[i]) == 0)
				memcpy(page + off + ADVFS_DIR_ENTRY_TAG_OFF(
				    de.namelen) + 4U, &seq, sizeof(seq));
		}
	}
	return rc | advfs_dom_write(dom, 1, ROOT, page);
}

/*
 * Entries of older files.  Only one that can be nothing else than the name of
 * the file of today is damaged.
 */
static void
test_older(void)
{
	static const char *const names[] = { "older", "twolinks", "elsewhere",
	    "moved", "damaged", "right", "sub" };
	static const uint32_t tags[] = { 10, 11, 12, 13, 14, 10, 16 };
	static const char *const inner[] = { "here" };
	advfs_dom_t dom;
	int rc;

	printf("== names of older files\n");
	CHECK(sh("cp clean.img f.img") == 0);
	CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
	in_dir = ADVFS_TAG_ROOT;
	rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 3, "10\n", true);
	nlink = 2;
	rc |= add_file(&dom, 1, 11, S_IFREG | 0644U, 3, "11\n", true);
	nlink = 1;
	in_dir = 16;
	rc |= add_file(&dom, 2, 12, S_IFREG | 0644U, 3, "12\n", true);
	in_dir = ADVFS_TAG_ROOT;
	/* Its name is in a directory that comes later */
	rc |= add_file(&dom, 3, 13, S_IFREG | 0644U, 3, "13\n", true);
	rc |= add_file(&dom, 4, 14, S_IFREG | 0644U, 3, "14\n", true);
	nlink = 2;
	rc |= add_file(&dom, 5, 16, S_IFDIR | 0755U, ADVFS_PGSZ, "", true);
	rc |= make_dir(&dom, 16, 16);
	nlink = 1;
	in_dir = 0;
	rc |= add_names_at(&dom, BLK + 16U, inner, &tags[3], 1);
	rc |= add_names(&dom, names, tags, 7);
	rc |= make_older(&dom, names, 5);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	/* The directory gets its trailer first: without that not all is known */
	CHECK(fsck("-n f.img") == 4);
	CHECK(fsck("-y f.img") == 1);
	CHECK(strstr(out, "\"older\" is an older file") != NULL);
	CHECK(strstr(out, "\"twolinks\" is an older file") != NULL);
	CHECK(strstr(out, "\"elsewhere\" is an older file") != NULL);
	CHECK(strstr(out, "\"moved\" is an older file") != NULL);
	CHECK(strstr(out, "\"damaged\" has a wrong sequence number") != NULL);
	CHECK(fsck("--strict f.img") == 0);
	CHECK(fsck("-S s9 f.img") == 0);
	CHECK(sh("cd s9 && cat right damaged sub/here lost+found/*") == 0);
	CHECK(strcmp(out, "10\n14\n13\n11\n12\n") == 0);
	CHECK(sh("ls s9") == 0);
	CHECK(strcmp(out, "damaged\nlost+found\nright\nsub\n") == 0);
}

/* Files without a name, and an entry that leads to no file */
static void
test_wrong_entry(void)
{
	static const char *const names[] = { "gone", "named" };
	static const uint32_t tags[] = { 20, 10 };
	advfs_dom_t dom;
	int rc;

	printf("== files without a name, and a wrong entry\n");
	CHECK(sh("cp clean.img f.img") == 0);
	CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
	in_dir = ADVFS_TAG_ROOT;
	rc = add_file(&dom, 0, 10, S_IFREG | 0600U, 6, "named\n", true);
	rc |= add_file(&dom, 1, 11, S_IFREG | 0600U, 9, "nameless\n", true);
	rc |= add_file(&dom, 2, 12, S_IFREG | 0600U, 0, "", true);
	rc |= make_empty(&dom, 2, 12, 1236);
	in_dir = 0;
	rc |= add_names(&dom, names, tags, 2);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	/* The entry stays, but what has no name is known */
	CHECK(fsck("-n f.img") == 4);
	CHECK(strstr(out, "\"gone\" is tag 20, which is not in use\n") != NULL);
	CHECK(strstr(out, "file 10 has no name") == NULL);
	CHECK(strstr(out, "file 11 has no name\n") != NULL);
	CHECK(strstr(out, "file 12 has no name\n") != NULL);
	/* It can be the name of one of them, so they stay as they are */
	CHECK(sh("cp f.img g.img") == 0);
	CHECK(fsck("-p g.img") == 4);
	CHECK(strstr(out, "file 11 has no name\n") != NULL);
	CHECK(sh("cmp f.img g.img") == 0);
	CHECK(fsck("-y f.img") == 1);
	CHECK(strstr(out, "file 11 has no name: repairing") != NULL);
	CHECK(strstr(out, "file 12 has no name: repairing") != NULL);
	CHECK(fsck("--strict f.img") == 0);
	CHECK(fsck("-S s10 f.img") == 0);
	CHECK(sh("cd s10 && cat named lost+found/* && ls lost+found | wc -l")
	    == 0);
	CHECK(strcmp(out, "named\nnameless\n2\n") == 0);
}

/*
 * Empty files and directories without a name.  A crash does not leave one with
 * links, so its name was lost, and it still has its owner, mode, times and
 * attributes.
 */
static void
test_empty(void)
{
	static const char *const names[] = { "empty" };
	static const uint32_t tags[] = { 10 };
	advfs_props_t props;
	advfs_dom_t dom;
	advfs_file_t f;
	uint32_t i;
	int rc;

	printf("== empty files whose name is damaged\n");
	CHECK(sh("cp clean.img f.img") == 0);
	CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
	in_dir = ADVFS_TAG_ROOT;
	rc = add_file(&dom, 0, 10, S_IFREG | 0640U, 0, "", true);
	rc |= make_empty(&dom, 0, 10, 1234);
	rc |= add_file(&dom, 1, 11, S_IFREG | 0604U, 0, "", true);
	rc |= make_empty(&dom, 1, 11, 1235);
	/* A wrong type */
	rc |= add_file(&dom, 2, 12, 0600U, 0, "", true);
	rc |= make_empty(&dom, 2, 12, 1236);
	nlink = 2;
	rc |= add_file(&dom, 3, 13, S_IFDIR | 0710U, ADVFS_PGSZ, "", true);
	rc |= make_dir(&dom, 13, 13);
	/* Deleted, or never finished */
	in_dir = nlink = 0;
	rc |= add_file(&dom, 4, 14, S_IFREG | 0600U, 0, "", true);
	rc |= make_empty(&dom, 4, 14, 1237);
	nlink = 1;
	/* Its tag is lost, too */
	rc |= add_file(&dom, 5, 15, S_IFREG | 0444U, 0, "", false);
	rc |= make_empty(&dom, 5, 15, 1239);
	rc |= add_names(&dom, names, tags, 1);
	/* The sequence number in the entry of the first one */
	rc |= make_older(&dom, names, 1);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(fsck("-n f.img") == 4);
	CHECK(fsck("-y f.img") == 1);
	/* This is the only name of file 10, so it stays */
	CHECK(strstr(out, "\"empty\" has a wrong sequence number for tag 10 "
	    "(8002, the file has 8001): repairing") != NULL);
	CHECK(strstr(out, "file 10 has no name") == NULL);
	CHECK(strstr(out, "file 11 has no name:") != NULL);
	CHECK(strstr(out, "directory 13 has no name:") != NULL);
	CHECK(strstr(out, "file 14 was deleted while") != NULL);
	CHECK(strstr(out, "file 12 has no name and is empty") != NULL);
	CHECK(fsck("--strict f.img") == 0);
	CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
	for (i = 10; i < 16; i++) {
		rc = advfs_file_open(&dom, i, &f);
		CHECK((rc == ADVFS_E_OK) == (i != 12 && i != 14));
		if (rc != ADVFS_E_OK)
			continue;
		CHECK(f.attr.nlink == (i == 13 ? 2U : 1U));
		CHECK((f.attr.dir.num == ADVFS_TAG_ROOT) == (i == 10));
		CHECK(f.attr.mode == (i == 10 ? S_IFREG | 0640U : i == 11 ?
		    S_IFREG | 0604U : i == 15 ? S_IFREG | 0444U :
		    S_IFDIR | 0710U));
		if (i != 13) {
			CHECK(f.attr.mtime == (int64_t)i + 1224);
			CHECK(advfs_props_load(&dom, &f, &props) ==
			    ADVFS_E_OK);
			CHECK(props.nprop == 1 && props.prop[0].bad == NULL &&
			    strcmp(props.prop[0].name, "user.a") == 0 &&
			    props.prop[0].valuelen == 5 &&
			    memcmp(props.prop[0].value, "value", 5) == 0);
			advfs_props_free(&props);
		}
		advfs_file_close(&f);
	}
	advfs_dom_close(&dom);
}

/* The entries of files in the tag directory are damaged, and nothing else.  The
 * files have to come back, also those without a name. */
static void
test_lost_tags(void)
{
	static const char *const names[] = { "cleared", "wrong" };
	static const uint32_t tags[] = { 10, 11 };
	advfs_tag_record_t rec;
	advfs_dom_t dom;
	advfs_file_t f;
	uint32_t i;
	int rc;

	printf("== entries of the tag directory are damaged\n");
	CHECK(sh("cp clean.img f.img") == 0);
	CHECK(open_dom(&dom, "f.img") == ADVFS_E_OK);
	in_dir = ADVFS_TAG_ROOT;
	rc = add_file(&dom, 0, 10, S_IFREG | 0640U, 6, "first\n", false);
	rc |= add_file(&dom, 1, 11, S_IFREG | 0604U, 7, "second\n", true);
	rc |= add_file(&dom, 2, 12, S_IFREG | 0444U, 6, "third\n", false);
	rc |= add_file(&dom, 3, 13, S_IFREG | 0400U, 7, "fourth\n", true);
	rc |= add_names(&dom, names, tags, 2);
	/* An mcell that is free */
	memset(&rec, 0, sizeof(rec));
	rec.u.inuse.seqNo = ADVFS_W16(ADVFS_TD_IN_USE | 1U);
	rec.u.inuse.vdIndex = ADVFS_W16(1);
	rec.u.inuse.bfMCId.page = PAGE;
	rec.u.inuse.bfMCId.cell = 20;
	rc |= advfs_tag_write(&dom, 11, &rec);
	rc |= advfs_tag_write(&dom, 13, &rec);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(sh("cp f.img c.img") == 0);
	CHECK(fsck("-n f.img") == 4);
	/* The safe repairs may leave them, but not free them */
	rc = fsck("-p f.img");
	CHECK(rc == 1 || rc == 4);
	for (i = 0; i < 2; i++) {
		/* -p can have done it all with the first one */
		rc = fsck(i == 0 ? "-y f.img" : "-y c.img");
		CHECK(rc == 1 || (i == 0 && rc == 0));
		CHECK(fsck(i == 0 ? "--strict f.img" : "--strict c.img") == 0);
		CHECK(fsck(i == 0 ? "-S sa f.img" : "-S sb c.img") == 0);
		CHECK(sh(i == 0 ? "cd sa && cat cleared wrong lost+found/*" :
		    "cd sb && cat cleared wrong lost+found/*") == 0);
		CHECK(strcmp(out, "first\nsecond\nthird\nfourth\n") == 0);
	}
	CHECK(open_dom(&dom, "c.img") == ADVFS_E_OK);
	for (i = 10; i < 14; i++) {
		CHECK(advfs_file_open(&dom, i, &f) == ADVFS_E_OK);
		CHECK(f.attr.mode == (i == 10 ? S_IFREG | 0640U : i == 11 ?
		    S_IFREG | 0604U : i == 12 ? S_IFREG | 0444U :
		    S_IFREG | 0400U));
		advfs_file_close(&f);
	}
	advfs_dom_close(&dom);
	in_dir = 0;
}

/* The tag of a file is lost, another file claims its block, and the directory
 * with its name is damaged.  The safe repairs must not free it. */
static void
test_lost_name(void)
{
	static const char *const names[] = { "dir", "other" };
	static const uint32_t tags[] = { 21, 22 };
	static const char *const inner[] = { "kept" };
	static const uint32_t itags[] = { 20 };
	uint8_t page[ADVFS_PGSZ];
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dirent_t de;
	advfs_dom_t dom;
	uint32_t i, off;
	int rc;

	printf("== a tag and the name of its file are lost\n");
	CHECK(sh("cp clean.img g.img") == 0);
	CHECK(open_dom(&dom, "g.img") == ADVFS_E_OK);
	in_dir = 21;
	rc = add_file(&dom, 0, 20, S_IFREG | 0600U, 5, "kept\n", false);
	in_dir = ADVFS_TAG_ROOT;
	rc |= add_file(&dom, 1, 21, S_IFDIR | 0755U, ADVFS_PGSZ, "", true);
	rc |= add_file(&dom, 2, 22, S_IFREG | 0644U, 5, "none\n", true);
	in_dir = 0;
	rc |= add_names(&dom, names, tags, 2);
	rc |= make_dir(&dom, 21, 21);
	rc |= add_names_at(&dom, BLK + 21U, inner, itags, 1);

	/* Its name cannot be read */
	rc |= advfs_dom_read(&dom, 1, BLK + 21U, page);
	for (i = 0, off = 0; i < 2U &&
	    advfs_dirent_decode(page, off, &de) == 1; i++)
		off += de.size;
	memset(page + off, 0, 512);
	rc |= advfs_dom_write(&dom, 1, BLK + 21U, page);

	/* The map of the other one is damaged */
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[2], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK + 20U);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(fsck("-p g.img") == 4);
	CHECK(open_dom(&dom, "g.img") == ADVFS_E_OK);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(ADVFS_R32(pg.bsMCA[0].tag.num) == 20);
	advfs_dom_close(&dom);

	CHECK(fsck("-y g.img") == 1);
	CHECK(strstr(out, "tag 20 does not lead to its file") != NULL);
	CHECK(fsck("--strict g.img") == 0);
	CHECK(fsck("-S sg g.img") == 0);
	CHECK(sh("cat sg/lost+found/*20*") == 0);
	CHECK(strcmp(out, "kept\n") == 0);
}

/*
 * The tags of files are lost, but not their names.  Of file 20 there is a second
 * copy of the mcell, and file 22 claims its block.  The mcell of file 24 has the
 * tag 23, and its own tag leads to it.  Of file 3 only the second mcell is left,
 * and a new file must not get this tag.  All of them have a name, so nothing of
 * them may be freed.  deleted: that of file 3 is in a directory that looks as if
 * it was deleted, and that has nothing else.
 */
static void
test_named_cells(bool deleted)
{
	static const char *const names[] = { "copied", "other", "right",
	    "wrong", "part" };
	static const uint32_t tags[] = { 20, 22, 23, 24, 3 };
	const uint32_t blk = BLK + 40U;
	uint8_t page[ADVFS_PGSZ];
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx, *xy;
	advfs_sbm_page_t sbm;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t i, at = 0, v32, off = 0;
	const char *fresh = "new";
	char line[128];
	advfs_dirent_t de;
	uint16_t seq;
	int rc = 0;

	printf("== tags of files that have a name are lost, %d\n", deleted);
	CHECK(sh("cp clean.img h.img") == 0);
	CHECK(open_dom(&dom, "h.img") == ADVFS_E_OK);
	in_dir = ADVFS_TAG_ROOT;
	rc |= add_file(&dom, 0, 20, S_IFREG | 0600U, 5, "kept\n", false);
	rc |= add_file(&dom, 2, 22, S_IFREG | 0644U, 5, "none\n", true);
	rc |= add_file(&dom, 3, 23, S_IFREG | 0600U, 6, "right\n", false);
	rc |= add_file(&dom, 4, 24, S_IFREG | 0600U, 6, "wrong\n", true);
	rc |= add_file(&dom, 7, 26, S_IFREG | 0600U, 7, "noname\n", true);
	in_dir = 0;
	rc |= add_names(&dom, names, tags, deleted ? 4 : 5);
	if (deleted) {
		nlink = 0;
		rc |= add_file(&dom, 8, 27, S_IFDIR | 0755U, ADVFS_PGSZ, "",
		    true);
		nlink = 1;
		rc |= make_dir(&dom, 27, 27);
		rc |= add_names_at(&dom, BLK + 27U, names + 4, tags + 4, 1);
	}
	memset(page, 'p', sizeof(page));
	rc |= advfs_dom_write(&dom, 1, blk, page);
	rc |= advfs_sbm_modify(&dom, 1, blk, 1, true);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 22U, 1, false);

	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	pg.bsMCA[1] = pg.bsMCA[0];
	xr = advfs_rec_find(&pg.bsMCA[2], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK + 20U);
	pg.bsMCA[4].tag.num = ADVFS_W32(23);
	memset(&pg.bsMCA[6], 0, sizeof(pg.bsMCA[6]));
	pg.bsMCA[6].tag.num = ADVFS_W32(3);
	pg.bsMCA[6].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
	pg.bsMCA[6].linkSegment = ADVFS_W32(1);
	xx = rec_add(&pg.bsMCA[6], &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
	xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
	xx->xCnt = ADVFS_W16(2);
	xx->bsXA[0].bfPage = ADVFS_W32(5);
	xx->bsXA[0].vdBlk = ADVFS_W32(blk);
	xx->bsXA[1].bfPage = ADVFS_W32(6);
	xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	/* No tag can have the sequence of this mcell.  All else is repaired. */
	CHECK(sh("cp h.img h2.img") == 0);
	CHECK(open_dom(&dom, "h2.img") == ADVFS_E_OK);
	pg.bsMCA[6].tag.seq = ADVFS_W32(0x18001U);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK && advfs_tag_relink(&dom, true) == ADVFS_E_OK &&
	    advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-y h2.img") == 4);
	CHECK(strstr(out, "repairs written") != NULL);
	CHECK(strstr(out, "mcell 2.6 has a part of file 3, which has a name") !=
	    NULL);

	/* It is not known whose mcell file 24 has, so nothing is freed.  Then
	 * no name may go either. */
	CHECK(sh("cp h.img h2.img") == 0);
	CHECK(open_dom(&dom, "h2.img") == ADVFS_E_OK);
	CHECK(advfs_sbm_modify(&dom, 1, BLK + 24U, 1, false) == ADVFS_E_OK &&
	    advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	/* Nobody has seen yet what would be freed */
	CHECK(sh("cp h2.img h3.img") == 0);
	CHECK(fsck("-y --drop-parts h2.img") == 4);
	CHECK(strstr(out, "something else needs a repair first") != NULL);
	CHECK(sh("cmp h2.img h3.img") == 0);
	CHECK(fsck("-y h2.img") == 4);
	CHECK(fsck("-y --drop-parts h2.img") == 4);
	CHECK(strstr(out, "it is not known which file it belongs to") != NULL);
	CHECK(strstr(out, "\"part\" is tag 3, which does not lead to its "
	    "file, but") != NULL);
	CHECK(strstr(out, "\"part\" is tag 3, which is not in use") == NULL);

	/* The mcell that tells how long the extent is, is lost, and there is
	 * the one of another file now.  The next block is in use, and no file
	 * has it.  The one behind is of file 26, whose map has a hole now and
	 * does not lead to that mcell.  Then comes one without a file again. */
	CHECK(sh("cp h.img h2.img") == 0);
	CHECK(open_dom(&dom, "h2.img") == ADVFS_E_OK);
	pg.bsMCA[6].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
	xx->xCnt = ADVFS_W16(1);
	pg.bsMCA[6].nextVdIndex = ADVFS_W16(1);
	pg.bsMCA[6].nextMCId.page = PAGE;
	pg.bsMCA[6].nextMCId.cell = 10;
	pg.bsMCA[10] = pg.bsMCA[6];
	pg.bsMCA[10].tag.num = ADVFS_W32(23);
	memset(&pg.bsMCA[10].nextMCId, 0, sizeof(pg.bsMCA[10].nextMCId));
	xy = advfs_rec_find(&pg.bsMCA[10], ADVFS_BSR_XTRA_XTNTS, sizeof(*xy),
	    NULL);
	CHECK(xy != NULL);
	if (xy == NULL)
		return;
	xy->bsXA[0].bfPage = ADVFS_W32(9);
	xy->bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	pg.bsMCA[9] = pg.bsMCA[6];
	pg.bsMCA[9].tag = pg.bsMCA[7].tag;
	memset(&pg.bsMCA[9].nextMCId, 0, sizeof(pg.bsMCA[9].nextMCId));
	pg.bsMCA[9].nextVdIndex = 0;
	xy = advfs_rec_find(&pg.bsMCA[9], ADVFS_BSR_XTRA_XTNTS, sizeof(*xy),
	    NULL);
	xr = advfs_rec_find(&pg.bsMCA[7], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xy != NULL && xr != NULL);
	if (xy == NULL || xr == NULL)
		return;
	xy->xCnt = ADVFS_W16(2);
	xy->bsXA[0].bfPage = 0;
	xy->bsXA[0].vdBlk = ADVFS_W32(blk + 2U);
	xy->bsXA[1].bfPage = ADVFS_W32(1);
	xy->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	CHECK(advfs_sbm_modify(&dom, 1, blk + 1U, 3, true) == ADVFS_E_OK &&
	    advfs_sbm_modify(&dom, 1, BLK + 26U, 1, false) == ADVFS_E_OK);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK && advfs_tag_relink(&dom, true) == ADVFS_E_OK &&
	    advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-y h2.img") == 4);
	snprintf(line, sizeof(line), "file 3: pages 5-6 are in blocks %u-%u of "
	    "volume 1, but it can be fewer\n", blk, blk + 1U);
	CHECK(strstr(out, line) != NULL);
	snprintf(line, sizeof(line), "file 3: pages 8-8 are in blocks %u-%u of "
	    "volume 1, but it can be fewer\n", blk + 3U, blk + 3U);
	CHECK(strstr(out, line) != NULL);
	CHECK(strstr(out, "Freed") == NULL);
	CHECK(strstr(out, "leaves out mcell 2.9") != NULL);

	/* A file has the block, too */
	CHECK(open_dom(&dom, "h2.img") == ADVFS_E_OK);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) == ADVFS_E_OK);
	CHECK(pg.bsMCA[9].tag.num == ADVFS_W32(26));
	xr = advfs_rec_find(&pg.bsMCA[7], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(blk);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-y h2.img") == 4);
	CHECK(strstr(out, ", and some of these blocks can be of something "
	    "else, too") != NULL);

	for (i = 0; i < 3; i++) {
		CHECK(fsck(i == 0 ? "-p h.img" : "-y h.img") == 4);
		CHECK(i == 0 || strstr(out, "mcell 2.6 has a part of file 3, "
		    "which has a name") != NULL);
		CHECK(strstr(out, "\"part\" is tag 3, which does not lead to "
		    "its file, but") != NULL);
		CHECK(strstr(out, "tag 23, which is not in use") == NULL);
		CHECK((strstr(out, "repairs written") != NULL) == (i == 1));
		CHECK(open_dom(&dom, "h.img") == ADVFS_E_OK);
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
		    ADVFS_E_OK);
		CHECK(ADVFS_R32(pg.bsMCA[0].tag.num) == 20);
		CHECK(ADVFS_R32(pg.bsMCA[6].tag.num) == 3);
		CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_SBM, 0, &sbm) ==
		    ADVFS_E_OK);
		CHECK(ADVFS_R32(sbm.map[blk / 32U]) & 1U << blk % 32U);
		advfs_dom_close(&dom);
	}
	/* Everything else was repaired */
	CHECK(strstr(out, "2 errors and 0 leaks are left") != NULL);
	CHECK(sh("rm -rf s_h") == 0);
	CHECK(fsck("-S s_h h.img") == 4);
	CHECK(sh("cd s_h && cat copied right wrong lost+found/*26*") == 0);
	CHECK(strcmp(out, "kept\nright\nwrong\nnoname\n") == 0);

	/* A new file gets this tag as the module does it, see advfs_dir.c.  The
	 * old name and the mcell are none of it, and stay. */
	CHECK(open_dom(&dom, "h.img") == ADVFS_E_OK);
	rc = advfs_tag_read(&dom, 3, &rec);
	seq = ADVFS_R16(rec.u.free_slot.seqNo);
	CHECK(rc == ADVFS_E_OK && !(seq & ADVFS_TD_IN_USE));
	CHECK(seq > 0);			/* 0x8001 is the sequence of "part" */
	seq = (uint16_t)((seq + 1U) | ADVFS_TD_IN_USE);
	in_dir = ADVFS_TAG_ROOT;
	rc |= add_file(&dom, 9, 3, S_IFREG | 0600U, 4, "new\n", true);
	in_dir = 0;
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	pg.bsMCA[9].tag.seq = ADVFS_W32(seq);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_tag_read(&dom, 3, &rec);
	rec.u.inuse.seqNo = ADVFS_W16(seq);
	rc |= advfs_tag_write(&dom, 3, &rec);
	rc |= advfs_tag_relink(&dom, true);
	rc |= add_names(&dom, &fresh, tags + 4, 1);
	rc |= advfs_dom_read(&dom, 1, ROOT, page);
	for (off = 0; advfs_dirent_decode(page, off, &de) == 1; off += de.size)
		at = off + (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(de.namelen) + 4U;
	v32 = ADVFS_W32(seq);
	memcpy(page + at, &v32, 4);
	rc |= advfs_dom_write(&dom, 1, ROOT, page);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh("cp h.img h2.img") == 0);
	CHECK(fsck("-p h.img") == 4);
	CHECK(strstr(out, "\"part\" is tag 3, which does not lead to its "
	    "file, but") != NULL);
	CHECK(sh("cmp h.img h2.img") == 0);

	/* It says where the data is, and frees it only if that is wanted */
	CHECK(fsck("-y h.img") == 4);
	snprintf(line, sizeof(line), "file 3: pages 5-5 are in blocks %u-%u of "
	    "volume 1\n", blk, blk);
	CHECK(strstr(out, line) != NULL);
	CHECK(strstr(out, "File 3 has a name, but its start is lost") != NULL);
	snprintf(line, sizeof(line), "dd if=h.img bs=8192 skip=%u count=1 "
	    "2>/dev/null | tr -d p | wc -c", blk);
	CHECK(sh(line) == 0 && atoi(out) == 0);
	CHECK(fsck("-p --drop-parts h.img") == 16);
	CHECK(fsck("--drop-parts h.img") == 16);
	CHECK(fsck("-y --drop-parts h.img") == 1);
	CHECK(strstr(out, "CLEAN: repaired") != NULL);
	CHECK(strstr(out, "Freed 1 blocks") != NULL);
	CHECK(fsck("--strict h.img") == 0);
	CHECK(sh("rm -rf s_h && mkdir s_h") == 0 && fsck("-S s_h h.img") == 0);
	CHECK(sh("cd s_h && cat copied right wrong new; find . -name part") ==
	    0);
	CHECK(strcmp(out, "kept\nright\nwrong\nnew\n") == 0);
}

/*
 * A file with further mcells, and one of them has the tag of another file:
 *	0  the first one, which has no extents, as with several volumes, and its
 *	   own tag was cleared.  The other mcells tell which one that was.
 *	1  the last one, with the tag of a file that has only a name.  Then
 *	   the pages can be of both files.
 *	2  as 0, and the second one has the wrong tag, too.
 *	3  as 2, and both leave out the volume of the next one.
 *	4  as 0, but no file has the wrong tag.
 *	5  as 4, but the last one has it, too.
 *	6  the same, and the map does not get to the last one.  So the tag can be
 *	   right, and the map leads to the mcells of another file.
 *	7  as 4, and the last one has the tag of another file.  With its name the
 *	   file would be cut there, and the blocks of that mcell would be freed.
 *	8  as 4, and the map leads to a block that is marked free.
 *	9  as 4, and a page number is wrong, so that the map ends there.
 *	10 the same as 0, and the second one has another sequence number, too.
 *	11 as 2, with another sequence number in both, and a third one has the
 *	   wrong tag with one more.  The map goes on as long as the number is the
 *	   same, so a new tag has to go to all three.
 *	12 the wrong tag is in all mcells, and one without extents is between
 *	   them.  The map goes on behind it.
 *	13 as 12, but one in the middle has lost its extents.  The repair of the
 *	   map would free it.
 *	14 as 11, and another file has one of its blocks.  For the copy it gets
 *	   a shorter map, and its old mcells become free.
 */
static void
test_part_tags(void)
{
	static const uint32_t pages[2] = { 3, 3 };
	static const char *const names[] = { "long", "other" };
	static const uint32_t tags[] = { 10, 13 };
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	advfs_mcell_id_t chain;
	advfs_dom_t dom;
	uint32_t k, i;
	int rc;

	for (k = 0; k < 15; k++) {
		printf("== parts of a file with another tag, %u\n", k);
		CHECK(sh("cp clean.img d.img && rm -rf q0 q1 && mkdir q0 q1") ==
		    0);
		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 40 * ADVFS_PGSZ,
		    "", true);
		if (k != 1)
			rc |= add_file(&dom, 1, 13, S_IFREG | 0644U, 5,
			    "live\n", true);
		if (k == 14)
			rc |= add_file(&dom, 2, 5, S_IFREG | 0644U, ADVFS_PGSZ,
			    "", true);
		rc |= add_names(&dom, names, tags, 2);
		rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 1, false);
		rc |= make_long(&dom, 0, 10, pages);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		chain = xr->chainMCId;
		if (k != 1) {
			xr->firstXtnt.xCnt = 0;
			memset(xr->firstXtnt.bsXA, 0,
			    sizeof(xr->firstXtnt.bsXA));
			rc |= advfs_sbm_modify(&dom, 1, LONG, 1, false);
			rc |= advfs_sbm_modify(&dom, 1, LONG + 2U, 1, false);
		}
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		rc |= advfs_tag_relink(&dom, true);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		if (k != 1) {
			CHECK(fsck("-p d.img") <= 1);
			CHECK(fsck("-S q0 d.img") == 0);
		}

		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, k != 1 ? PAGE : 3,
		    &pg);
		pg.bsMCA[k != 1 ? 0 : 11].tag.num = ADVFS_W32(k >= 4 &&
		    k < 10 ? 30 : 13);
		if (k >= 11)
			pg.bsMCA[0].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 3U);
		if (k == 3) {
			xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS,
			    sizeof(*xr), NULL);
			CHECK(xr != NULL);
			if (xr == NULL)
				return;
			xr->chainVdIndex = 0;
		}
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, k != 1 ? PAGE : 3,
		    &pg);
		if (k == 5 || k == 6) {
			rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, pages[1],
			    &pg);
			CHECK(pg.bsMCA[11].tag.num == ADVFS_W32(10));
			pg.bsMCA[11].tag.num = ADVFS_W32(30);
			if (k == 6) {
				pg.bsMCA[10].nextVdIndex = 0;
				memset(&pg.bsMCA[10].nextMCId, 0,
				    sizeof(pg.bsMCA[10].nextMCId));
			}
			rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, pages[1],
			    &pg);
		}
		if (k == 2 || k == 3) {
			rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT,
			    chain.page, &pg);
			CHECK(pg.bsMCA[chain.cell].tag.num == ADVFS_W32(10));
			pg.bsMCA[chain.cell].tag.num = ADVFS_W32(13);
			if (k == 3)
				pg.bsMCA[chain.cell].nextVdIndex = 0;
			rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT,
			    chain.page, &pg);
		}
		if (k == 7) {
			rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, pages[0],
			    &pg);
			CHECK(pg.bsMCA[11].tag.num == ADVFS_W32(10));
			pg.bsMCA[11].tag.num = ADVFS_W32(13);
			rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, pages[0],
			    &pg);
		}
		if (k == 14) {
			rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
			xr = advfs_rec_find(&pg.bsMCA[2], ADVFS_BSR_XTNTS,
			    sizeof(*xr), NULL);
			CHECK(xr != NULL);
			if (xr == NULL)
				return;
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(LONG + 30U);
			rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE,
			    &pg);
			rc |= advfs_sbm_modify(&dom, 1, BLK + 5U, 1, false);
		}
		if (k == 11 || k == 14) {
			rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT,
			    chain.page, &pg);
			CHECK(pg.bsMCA[chain.cell].tag.num == ADVFS_W32(10));
			pg.bsMCA[chain.cell].tag.num = ADVFS_W32(13);
			pg.bsMCA[chain.cell].tag.seq = ADVFS_W32(
			    ADVFS_TD_IN_USE | 3U);
			rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT,
			    chain.page, &pg);
			rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, pages[1],
			    &pg);
			CHECK(pg.bsMCA[5].tag.num == ADVFS_W32(10));
			pg.bsMCA[5].tag.num = ADVFS_W32(13);
			pg.bsMCA[5].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 4U);
			rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, pages[1],
			    &pg);
		} else if (k >= 12) {
			rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, pages[0],
			    &pg);
			for (i = 4; i < 4U + LONG_CELLS; i++) {
				CHECK(pg.bsMCA[i].tag.num == ADVFS_W32(10));
				pg.bsMCA[i].tag.num = ADVFS_W32(13);
				pg.bsMCA[i].tag.seq = ADVFS_W32(
				    ADVFS_TD_IN_USE | 3U);
			}
			i = 5;
			if (k == 12) {
				i = 20;
				pg.bsMCA[i] = pg.bsMCA[5];
				pg.bsMCA[5].nextMCId.cell = i & 0x1fU;
			}
			xx = advfs_rec_find(&pg.bsMCA[i],
			    ADVFS_BSR_XTRA_XTNTS, sizeof(*xx), NULL);
			CHECK(xx != NULL);
			if (xx == NULL)
				return;
			xx->xCnt = 0;
			rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, pages[0],
			    &pg);
		} else if (k >= 8) {
			rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT,
			    chain.page, &pg);
			xx = advfs_rec_find(&pg.bsMCA[chain.cell],
			    ADVFS_BSR_XTRA_XTNTS, sizeof(*xx), NULL);
			CHECK(xx != NULL);
			if (xx == NULL)
				return;
			if (k == 8)
				xx->bsXA[1].vdBlk = ADVFS_W32(BLK + 50U);
			else
				xx->bsXA[0].bfPage = ADVFS_W32(ADVFS_R32(
				    xx->bsXA[0].bfPage) + 2U);
			if (k == 10)
				pg.bsMCA[chain.cell].tag.seq = ADVFS_W32(
				    ADVFS_TD_IN_USE | 3U);
			rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT,
			    chain.page, &pg);
		}
		if (k != 1) {
			memset(&rec, 0, sizeof(rec));
			rc |= advfs_tag_write(&dom, 10, &rec);
			rc |= advfs_tag_relink(&dom, true);
		}
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		if (k == 1) {
			CHECK(fsck("-y d.img") == 4);
			CHECK(strstr(out, ", or they are of file 10, whose map "
			    "went on there\n") != NULL);
			continue;
		}
		if (k == 11 || k == 12 || k == 14) {
			/* Whole, with its old tag or another one */
			CHECK(fsck("-y d.img") == 1);
			CHECK(fsck("--strict d.img") == 0);
			CHECK(fsck("-S q1 d.img") == 0);
			CHECK(sh("find q1 -type f -exec cmp -s q0/long {} \\; "
			    "-print | wc -l") == 0 && atoi(out) == 1);
			CHECK(sh("cmp q0/other q1/other") == 0);
			continue;
		}
		if (k >= 8) {
			CHECK(sh("cp d.img d2.img") == 0);
			CHECK(fsck("-y d.img") == 4);
			CHECK(strstr(out, k < 10 ? "can be of another file" :
			    k == 13 ? " was of a file that got its tag back, "
			    "and would be freed" : "So all of this is undone")
			    != NULL);
			CHECK(sh("cmp d.img d2.img") == 0);
			continue;
		}
		if (k >= 6) {
			CHECK(fsck("-y d.img") == 4);
			CHECK(strstr(out, "Freed ") == NULL);
			CHECK(strstr(out, k == 6 ? "tag 30 does not lead to "
			    "its file, which has no name" : "later mcells and "
			    "a name have tag 10, and some of its mcells can be "
			    "of another file") != NULL);
			/* Of each of its mcells, also the last one */
			CHECK(k == 6 || (strstr(out, "file 10: pages 2-2 are "
			    "in blocks ") != NULL && strstr(out, "file 13: "
			    "pages 37-37 are in blocks ") != NULL));
			continue;
		}
		CHECK(fsck("-y d.img") == 1);
		CHECK(fsck("--strict d.img") == 0);
		CHECK(fsck("-S q1 d.img") == 0);
		CHECK(sh("cmp q0/long q1/long && cmp q0/other q1/other") == 0);
	}
}

/*
 * A symlink without a target and without a name has lost its tag.  It gets one
 * again, and is removed then as one that was never finished.
 */
static void
test_lost_empty(void)
{
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	int rc;

	printf("== an empty symlink with the tag of another file\n");
	CHECK(sh("cp clean.img d.img") == 0);
	CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 13, S_IFREG | 0644U, 5, "live\n", true);
	rc |= add_file(&dom, 1, 10, S_IFLNK | 0777U, 0, "", false);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 1, false);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.xCnt = ADVFS_W16(1);
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	pg.bsMCA[1].tag.num = ADVFS_W32(13);
	pg.bsMCA[1].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 3U);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(fsck("-y d.img") == 1);
	CHECK(strstr(out, "but the tag does not lead to it: repairing") !=
	    NULL);
	CHECK(strstr(out, "has no name and is empty: repairing") != NULL);
	CHECK(fsck("--strict d.img") == 0);
}

/*
 * Two lost files have the number of a third one in their tags, but not the same
 * sequence number.  The map of the first one leads to the mcells of the other,
 * and nobody knows which one has them: neither must lose them for a new tag.
 */
static void
test_two_lost(void)
{
	static const uint32_t pages[2] = { 3, 3 };
	static const char *const names[] = { "other", "one", "two" };
	static const uint32_t tags[] = { 13, 10, 14 };
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t i;
	int rc;

	printf("== two lost files with the same wrong number\n");
	CHECK(sh("cp clean.img d.img") == 0);
	CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 40 * ADVFS_PGSZ, "", true);
	rc |= add_file(&dom, 1, 13, S_IFREG | 0644U, 5, "live\n", true);
	rc |= add_file(&dom, 2, 14, S_IFREG | 0644U, 40 * ADVFS_PGSZ, "", true);
	rc |= add_names(&dom, names, tags, 3);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 1, false);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 14U, 1, false);
	rc |= make_long(&dom, 0, 10, pages);
	/* Pages 22 to 39 are of the second file */
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, pages[0], &pg);
	for (i = 0; i < LONG_CELLS; i++) {
		pg.bsMCA[4U + i].tag.num = ADVFS_W32(13);
		pg.bsMCA[4U + i].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE |
		    (i < 4U ? 3U : 4U));
	}
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, pages[0], &pg);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	pg.bsMCA[0].tag.num = pg.bsMCA[2].tag.num = ADVFS_W32(13);
	pg.bsMCA[0].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 3U);
	pg.bsMCA[2].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 4U);
	xr = advfs_rec_find(&pg.bsMCA[2], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.xCnt = 0;
	xr->firstXtnt.mcellCnt = ADVFS_W16(1U + LONG_CELLS - 4U);
	memset(xr->firstXtnt.bsXA, 0, sizeof(xr->firstXtnt.bsXA));
	xr->chainVdIndex = ADVFS_W32(1);
	xr->chainMCId.page = pages[0] & 0x7ffffffU;
	xr->chainMCId.cell = 8;
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	memset(&rec, 0, sizeof(rec));
	rc |= advfs_tag_write(&dom, 10, &rec);
	rc |= advfs_tag_write(&dom, 14, &rec);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(sh("cp d.img e.img") == 0);
	CHECK(fsck("-y d.img") == 4 && strstr(out, "can be of another one with "
	    "the same tag and sequence 4") != NULL);
	CHECK(sh("cmp d.img e.img") == 0);
}

/*
 * Of file 3 only the second mcell is left.  Its name is in the second page of a
 * directory whose first page is damaged.  So the part has to be kept, and the
 * file 20, which has no name, comes to lost+found all the same.
 *	1  the tag of the directory is lost, too
 *	2  and its mcell has the tag of file 20
 *	3  as 0, and the part has six runs that are too long
 */
static void
test_part_dir(uint32_t kind)
{
	static const char *const names[] = { "dir" };
	static const uint32_t tags[] = { 21 };
	static const char *const inner[] = { "part" };
	static const uint32_t itags[] = { 3 };
	const uint32_t blk = BLK + 40U;
	uint8_t page[ADVFS_PGSZ];
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t off = 0;
	char line[128];
	uint32_t i;
	int rc;

	printf("== a part of a file with a name in a damaged directory, %u\n",
	    kind);
	CHECK(sh("cp clean.img d.img") == 0);
	CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
	in_dir = ADVFS_TAG_ROOT;
	rc = add_file(&dom, 0, 20, S_IFREG | 0600U, 7, "noname\n", true);
	nlink = 2;
	rc |= add_file(&dom, 1, 21, S_IFDIR | 0755U, 2U * ADVFS_PGSZ, "",
	    true);
	nlink = 1;
	in_dir = 0;
	rc |= add_names(&dom, names, tags, 1);
	rc |= make_dir(&dom, 21, 21);
	rc |= advfs_dom_copy(&dom, 1, BLK + 21U, BLK + 22U, false);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 22U, 1, true);
	rc |= advfs_dom_read(&dom, 1, BLK + 22U, page);
	memset(page, 0, 512);
	page[5] = 2;			/* one free entry of 512 bytes */
	rc |= advfs_dom_write(&dom, 1, BLK + 22U, page);
	rc |= add_names_at(&dom, BLK + 22U, inner, itags, 1);
	rc |= advfs_dom_read(&dom, 1, BLK + 21U, page);
	memset(page, 0xa5, 512);
	rc |= advfs_dom_write(&dom, 1, BLK + 21U, page);

	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(2);
	if (kind == 2)
		pg.bsMCA[1].tag.num = ADVFS_W32(20);
	memset(&pg.bsMCA[6], 0, sizeof(pg.bsMCA[6]));
	pg.bsMCA[6].tag.num = ADVFS_W32(3);
	pg.bsMCA[6].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
	pg.bsMCA[6].linkSegment = ADVFS_W32(1);
	xx = rec_add(&pg.bsMCA[6], &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
	xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
	xx->xCnt = ADVFS_W16(2);
	xx->bsXA[0].bfPage = ADVFS_W32(5);
	xx->bsXA[0].vdBlk = ADVFS_W32(blk);
	xx->bsXA[1].bfPage = ADVFS_W32(6);
	xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	if (kind == 3) {
		xx->xCnt = ADVFS_W16(7);
		for (i = 1; i < 7; i++) {
			xx->bsXA[i].bfPage = ADVFS_W32(i << 24);
			xx->bsXA[i].vdBlk = ADVFS_W32(i == 6 ? ADVFS_XTNT_TERM :
			    blk);
		}
	}
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_sbm_modify(&dom, 1, blk, 1, true);
	if (kind == 1 || kind == 2) {
		memset(&rec, 0, sizeof(rec));
		rc |= advfs_tag_write(&dom, 21, &rec);
	}
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(fsck("-y d.img") == 4);
	CHECK(strstr(out, "mcell 2.6 has a part of file 3, which has a name") !=
	    NULL);
	CHECK(fsck("-y d.img") == 4);
	CHECK(strstr(out, kind == 3 ? "3 errors and 0 leaks are left" :
	    "1 errors and 0 leaks are left") != NULL ||
	    strstr(out, "2 errors and 0 leaks are left") != NULL);
	CHECK(sh("rm -rf s_d") == 0);
	CHECK(fsck("-S s_d d.img") == 4);
	CHECK(sh("cat s_d/lost+found/*20*") == 0);
	CHECK(strcmp(out, "noname\n") == 0);
	/* It names them again before they are free */
	CHECK(fsck("-y --drop-parts d.img") == 1);
	snprintf(line, sizeof(line), "file 3: pages 5-5 are in blocks %u-%u of "
	    "volume 1\n", blk, blk);
	/* Those of kind 3 were too many to tell all, and come free as well */
	CHECK(kind == 3 || strstr(out, line) != NULL);
	CHECK(strstr(out, "These blocks of file 3 become free if ") != NULL);
	CHECK(strstr(out, kind == 3 ? "Freed 6136 blocks" : "Freed 1 blocks") !=
	    NULL);
	CHECK(fsck("--strict d.img") == 0);
}

/* The name of a file in the root directory has another sequence number */
static int
other_seq(advfs_dom_t *dom, uint32_t num)
{
	const uint32_t seq = ADVFS_W32(ADVFS_TD_IN_USE | 2U);
	uint8_t page[ADVFS_PGSZ];
	advfs_dirent_t de;
	uint32_t off;

	if (advfs_dom_read(dom, 1, ROOT, page) != ADVFS_E_OK)
		return ADVFS_E_IO;
	for (off = 0; off < ADVFS_DIR_USABLE_SZ; off += de.size) {
		if (advfs_dirent_decode(page, off, &de) < 0)
			return ADVFS_E_CORRUPT;
		if (de.tag_num == num)
			memcpy(page + off + ADVFS_DIR_ENTRY_TAG_OFF(de.namelen) +
			    4U, &seq, sizeof(seq));
	}
	return advfs_dom_write(dom, 1, ROOT, page);
}

/*
 * Two files have lost their tags, and a wrong reference in the first one leads to
 * the mcells of the second one.  Nothing tells whose these are, so neither may
 * get the name that is for them.
 *	0  the first mcell of the first file has a tag that is free, and that of the
 *	   second one the tag of a third file
 *	1  both have a free one
 *	2  both have that of the third file
 */
static void
test_lost_shared(void)
{
	static const uint32_t pages[2] = { 3, 3 };
	static const char *const names[] = { "one", "two", "three" };
	static const uint32_t tags[] = { 10, 11, 12 };
	static const uint32_t wrong[3][2] = { { 40, 12 }, { 40, 41 },
	    { 12, 12 } };
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t k, i;
	int rc;

	for (k = 0; k < 3; k++) {
		printf("== two lost files with the same mcells, %u\n", k);
		CHECK(sh("cp clean.img d.img") == 0);
		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 4, "one\n", true);
		rc |= add_file(&dom, 1, 11, S_IFREG | 0644U, 40 * ADVFS_PGSZ,
		    "", true);
		rc |= add_file(&dom, 2, 12, S_IFREG | 0644U, 6, "three\n",
		    true);
		rc |= add_names(&dom, names, tags, 3);
		rc |= advfs_sbm_modify(&dom, 1, BLK + 11U, 1, false);
		rc |= make_long(&dom, 1, 11, pages);
		/* Page 1 is a hole, so no block is left over if the first mcell
		 * is alone */
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(ADVFS_PERM_HOLE_START);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		rc |= advfs_sbm_modify(&dom, 1, LONG + 2U, 1, false);
		rc |= advfs_tag_relink(&dom, true);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(fsck("-p d.img") <= 1);
		CHECK(fsck("--strict d.img") == 0);

		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		xr->chainVdIndex = ADVFS_W32(1);
		xr->chainMCId.page = 3;
		xr->chainMCId.cell = 4;
		for (i = 0; i < 2; i++)
			pg.bsMCA[i].tag.num = ADVFS_W32(wrong[k][i]);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		memset(&rec, 0, sizeof(rec));
		rc |= advfs_tag_write(&dom, 10, &rec);
		rc |= advfs_tag_write(&dom, 11, &rec);
		rc |= advfs_tag_relink(&dom, true);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(sh("cp d.img w.img") == 0);
		for (i = 0; i < 2; i++) {
			CHECK(fsck("-y w.img") == 4);
			CHECK(strstr(out, "have tag 11, and some of its mcells "
			    "can be of another file") != NULL);
			CHECK(sh("cmp d.img w.img") == 0);
		}
	}
}

/*
 * The first mcell of a file has a tag that is free, and a page number in the
 * last mcell of its map is one too small, so that a page is at the place of a
 * hole and the map gets to one block more.  The file gets its tag back only
 * without the second damage.
 *	0  the page number is right
 *	1  that block is free
 *	2  another file has it
 *	3  the page number is right, but a third file has one of its blocks.
 *	   That one has lost its tag, too, and gets it back first.
 *	4  the same with a file without a name, which gets its tag back later
 */
static void
test_lost_shifted(void)
{
	static const uint32_t pages[2] = { 3, 3 };
	static const char *const names[] = { "one", "two", "three" };
	static const uint32_t tags[] = { 10, 11, 12 };
	const char *want;
	uint32_t last;
	advfs_extent_rec_t *xr;
	advfs_tag_record_t rec;
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg, bpg;
	advfs_dom_t dom;
	uint32_t k, i;
	int rc;

	for (k = 0; k < 5; k++) {
		last = k == 4 ? 50 : 12;
		want = k == 4 ? "and one of the two files got its tag back" :
		    "have tag 11, and some of its mcells can be of another "
		    "file";
		printf("== a lost file with a wrong page number, %u\n", k);
		CHECK(sh("cp clean.img d.img") == 0);
		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 4, "one\n", true);
		rc |= add_file(&dom, 1, 11, S_IFREG | 0644U, 40 * ADVFS_PGSZ,
		    "", true);
		rc |= add_file(&dom, 2, last, S_IFREG | 0644U, 6, "three\n",
		    true);
		rc |= add_names(&dom, names, tags, k == 4 ? 2 : 3);
		rc |= advfs_sbm_modify(&dom, 1, BLK + 11U, 1, false);
		rc |= make_long(&dom, 1, 11, pages);
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr),
		    NULL);
		CHECK(xr != NULL);
		if (xr == NULL)
			return;
		/* Page 36 is a hole */
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, 3, &bpg);
		xx = advfs_rec_find(&bpg.bsMCA[2U + LONG_CELLS],
		    ADVFS_BSR_XTRA_XTNTS, sizeof(*xx), NULL);
		CHECK(xx != NULL);
		if (xx == NULL)
			return;
		CHECK(ADVFS_R32(xx->bsXA[4].bfPage) == 36);
		xx->bsXA[4].vdBlk = ADVFS_W32(ADVFS_PERM_HOLE_START);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, 3, &bpg);
		rc |= advfs_sbm_modify(&dom, 1, LONG + 72U, 1, false);
		/* The block behind that of page 37 */
		if (k == 2) {
			rc |= advfs_sbm_modify(&dom, 1,
			    ADVFS_R32(xr->firstXtnt.bsXA[0].vdBlk), 1, false);
			rc |= advfs_sbm_modify(&dom, 1, LONG + 75U, 1, true);
			rc |= advfs_dom_copy(&dom, 1,
			    ADVFS_R32(xr->firstXtnt.bsXA[0].vdBlk), LONG + 75U,
			    false);
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(LONG + 75U);
			rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE,
			    &pg);
		}
		rc |= advfs_tag_relink(&dom, true);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		if (k < 4) {
			CHECK(fsck("-p d.img") <= 1);
			CHECK(fsck("--strict d.img") == 0);
		}

		CHECK(open_dom(&dom, "d.img") == ADVFS_E_OK);
		rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		pg.bsMCA[1].tag.num = ADVFS_W32(40);
		if (k >= 3) {
			xr = advfs_rec_find(&pg.bsMCA[2], ADVFS_BSR_XTNTS,
			    sizeof(*xr), NULL);
			CHECK(xr != NULL);
			if (xr == NULL)
				return;
			rc |= advfs_sbm_modify(&dom, 1,
			    ADVFS_R32(xr->firstXtnt.bsXA[0].vdBlk), 1, false);
			/* With a block of its own in front of that */
			rc |= advfs_sbm_modify(&dom, 1, LONG + 77U, 1, true);
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(LONG + 77U);
			CHECK(ADVFS_R32(xr->firstXtnt.bsXA[1].bfPage) == 1);
			xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(2);
		}
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
		if (k == 1 || k == 2) {
			rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, 3, &pg);
			xx = advfs_rec_find(&pg.bsMCA[3U + LONG_CELLS],
			    ADVFS_BSR_XTRA_XTNTS, sizeof(*xx), NULL);
			CHECK(xx != NULL);
			if (xx == NULL)
				return;
			CHECK(ADVFS_R32(xx->bsXA[0].bfPage) == 37);
			xx->bsXA[0].bfPage = ADVFS_W32(36);
			rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, 3, &pg);
		}
		memset(&rec, 0, sizeof(rec));
		rc |= advfs_tag_write(&dom, 11, &rec);
		if (k >= 3)
			rc |= advfs_tag_write(&dom, last, &rec);
		rc |= advfs_tag_relink(&dom, true);
		CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(sh("cp d.img w.img") == 0);
		for (i = 0; i < 2; i++) {
			CHECK(fsck("-y w.img") == (k > 0 ? 4 :
			    i == 0 ? 1 : 0));
			CHECK(k == 0 || strstr(out, want) != NULL);
			CHECK(k == 0 || sh("cmp d.img w.img") == 0);
		}
	}
}

/*
 * The tag of a file is lost, and the header of its attributes is damaged.  It
 * gets the same tag again, as names in damaged directories can lead to that.
 * And a part of file 3, while a directory has lost a name that can be its one:
 * -y frees that, and nothing else is left to do.
 * old: file 20 has an mcell that it does not use, and a name of an older file.
 */
static void
test_own_tag(bool old)
{
	static const char *const names[] = { "dir", "old" };
	static const uint32_t tags[] = { 21, 20 };
	static const char *const inner[] = { "kept" };
	static const uint32_t itags[] = { 20 };
	uint8_t page[ADVFS_PGSZ];
	advfs_mcell_rec_t *hdr;
	advfs_fs_stat_t *st;
	advfs_bmt_page_t pg;
	advfs_dirent_t de;
	advfs_xtra_xt_t *xx;
	advfs_file_t f;
	advfs_dom_t dom;
	uint32_t i, off;
	int rc;

	printf("== a file gets its own tag again, and a lost part, %d\n",
	    old);
	CHECK(sh("cp clean.img o.img") == 0);
	CHECK(open_dom(&dom, "o.img") == ADVFS_E_OK);
	in_dir = ADVFS_TAG_ROOT;
	rc = add_file(&dom, 0, 20, S_IFREG | 0600U, 5, "kept\n", true);
	rc |= add_file(&dom, 1, 21, S_IFDIR | 0755U, ADVFS_PGSZ, "", true);
	rc |= add_file(&dom, 2, 25, S_IFREG | 0600U, 4, "own\n", false);
	in_dir = 0;
	rc |= add_names(&dom, names, tags, old ? 2 : 1);
	rc |= other_seq(&dom, 20);
	rc |= make_dir(&dom, 21, 21);
	rc |= add_names_at(&dom, BLK + 21U, inner, itags, 1);

	rc |= advfs_dom_read(&dom, 1, BLK + 21U, page);
	for (i = 0, off = 0; i < 2U &&
	    advfs_dirent_decode(page, off, &de) == 1; i++)
		off += de.size;
	memset(page + off, 0, 512);
	rc |= advfs_dom_write(&dom, 1, BLK + 21U, page);

	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	st = advfs_rec_find(&pg.bsMCA[2], ADVFS_BMTR_FS_STAT, sizeof(*st),
	    NULL);
	CHECK(st != NULL);
	if (st == NULL)
		return;
	hdr = (advfs_mcell_rec_t *)st - 1;
	hdr->type = 77;
	memset(&pg.bsMCA[6], 0, sizeof(pg.bsMCA[6]));
	pg.bsMCA[6].tag.num = ADVFS_W32(3);
	pg.bsMCA[6].tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
	pg.bsMCA[6].linkSegment = ADVFS_W32(1);
	off = 0;
	xx = rec_add(&pg.bsMCA[6], &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
	xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
	xx->xCnt = ADVFS_W16(2);
	xx->bsXA[0].bfPage = ADVFS_W32(5);
	xx->bsXA[0].vdBlk = ADVFS_W32(BLK + 40U);
	xx->bsXA[1].bfPage = ADVFS_W32(6);
	xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	if (old) {
		pg.bsMCA[7] = pg.bsMCA[6];
		pg.bsMCA[7].tag = pg.bsMCA[0].tag;
	}
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(fsck("-y o.img") == 1);
	CHECK(strstr(out, "mcell 2.6 has a part of file 3, which can have a "
	    "name") != NULL);
	CHECK((strstr(out, "\"old\" is an older file with tag 20") != NULL) ==
	    old);
	CHECK(strstr(out, "but there are mcells of it") == NULL);
	CHECK(fsck("--strict o.img") == 0);
	CHECK(open_dom(&dom, "o.img") == ADVFS_E_OK);
	CHECK(advfs_file_open(&dom, 25, &f) == ADVFS_E_OK);
	advfs_file_close(&f);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(ADVFS_R32(pg.bsMCA[6].tag.num) == 0);
	advfs_dom_close(&dom);
	CHECK(sh("rm -rf s_o") == 0);
	CHECK(fsck("-S s_o o.img") == 0);
	CHECK(sh("cat s_o/lost+found/*25*") == 0);
	CHECK(strcmp(out, "own\n") == 0);
}

/*
 * The tag of a file is lost, and its first mcell has a damaged one.  Only the
 * mcell with its last page still has the right one, so the file gets that.
 */
static void
test_next_tag(void)
{
	static const char *const names[] = { "long" };
	static const uint32_t tags[] = { 25 };
	const uint32_t blk = BLK + 40U;
	uint8_t page[ADVFS_PGSZ];
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t off = 0;
	int rc;

	printf("== only the second mcell of a file has its tag\n");
	CHECK(sh("cp clean.img z.img") == 0);
	CHECK(open_dom(&dom, "z.img") == ADVFS_E_OK);
	in_dir = ADVFS_TAG_ROOT;
	rc = add_file(&dom, 0, 25, S_IFREG | 0600U, ADVFS_PGSZ + 5U, "long",
	    false);
	in_dir = 0;
	rc |= add_names(&dom, names, tags, 1);
	memset(page, 0, sizeof(page));
	memcpy(page, "last\n", 5);
	rc |= advfs_dom_write(&dom, 1, blk, page);
	rc |= advfs_sbm_modify(&dom, 1, blk, 1, true);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	memset(&pg.bsMCA[6], 0, sizeof(pg.bsMCA[6]));
	pg.bsMCA[6].tag = pg.bsMCA[0].tag;
	xx = rec_add(&pg.bsMCA[6], &off, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
	xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
	xx->xCnt = ADVFS_W16(2);
	xx->bsXA[0].bfPage = ADVFS_W32(1);
	xx->bsXA[0].vdBlk = ADVFS_W32(blk);
	xx->bsXA[1].bfPage = ADVFS_W32(2);
	xx->bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->chainVdIndex = ADVFS_W32(1);
	xr->chainMCId.page = PAGE;
	xr->chainMCId.cell = 6;
	pg.bsMCA[0].tag.num = ADVFS_W32(0x300019);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(fsck("-p z.img") == 4);
	CHECK(fsck("-y z.img") == 1);
	CHECK(fsck("--strict z.img") == 0);
	CHECK(sh("rm -rf s_z") == 0);
	CHECK(fsck("-S s_z z.img") == 0);
	CHECK(sh("tail -c 5 s_z/long") == 0);
	CHECK(strcmp(out, "last\n") == 0);
}

/*
 * The tag 20 leads to its file, of which the first mcell looks like a later one.
 * So the only other mcell with this tag, that of file 21 with a damaged one, is
 * where the file seems to start.  It is no copy, and both files have to stay.
 */
static void
test_wrong_home(void)
{
	static const char *const names[] = { "first" };
	static const uint32_t tags[] = { 20 };
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	int rc;

	printf("== the mcell of a file has the tag of another one\n");
	CHECK(sh("cp clean.img y.img") == 0);
	CHECK(open_dom(&dom, "y.img") == ADVFS_E_OK);
	in_dir = ADVFS_TAG_ROOT;
	rc = add_file(&dom, 0, 20, S_IFREG | 0600U, 6, "first\n", true);
	rc |= add_file(&dom, 1, 21, S_IFREG | 0600U, 7, "second\n", false);
	in_dir = 0;
	rc |= add_names(&dom, names, tags, 1);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	pg.bsMCA[0].linkSegment = ADVFS_W32(1);
	pg.bsMCA[1].tag.num = ADVFS_W32(20);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(fsck("-p y.img") == 4);
	CHECK(fsck("-y y.img") == 1);
	CHECK(fsck("--strict y.img") == 0);
	CHECK(sh("rm -rf s_y") == 0);
	CHECK(fsck("-S s_y y.img") == 0);
	CHECK(sh("cat s_y/first s_y/lost+found/*") == 0);
	CHECK(strcmp(out, "first\nsecond\n") == 0);
}

/*
 * D_UNLINKED to D_MODE have the map of D_MAP, too.  In the first two the
 * attributes are those of a deleted directory, and either its tag or its name
 * in the root says that it is not.  D_PAGE has an empty page in place of the
 * map.  From D_NOWHERE on the tag is gone, too: nothing names it and the map is
 * that of D_MAP, or only the page has names, or the name
 * in the root has another sequence number, or that was in a lost directory.
 * D_OLD is a deleted directory, and D_OLD_PAGE one with its first page: damage
 * can look the same, so -y keeps the file then, too.  In the last ones a map
 * with one wrong field hides the page with the name.
 */
enum dirdamage { D_MAP, D_CUT, D_END, D_HOLE, D_RECORD, D_UNLINKED, D_UNTAGGED,
	D_PAGE, D_ATTR, D_MODE, D_NOWHERE, D_NAMES, D_SEQ, D_PARENT,
	D_OLD, D_OLD_PAGE, D_TERM, D_FIRST, D_ZERO };

/* The same, but a repair of the directory leaves nothing that shows it.  Two
 * files have a damaged map: with the block of the file without a tag, and with
 * that of the directory if old. */
static void
lost_name(const char *what, uint32_t dirtag, enum dirdamage damage)
{
	static const char *const names[] = { "other", "more", "dir" };
	const uint32_t tags[] = { 22, 23, dirtag };
	static const char *const inner[] = { "kept" };
	static const uint32_t itags[] = { 20 };
	static const char *const dots[] = { ".", ".." };
	const uint32_t dtags[] = { dirtag, ADVFS_TAG_ROOT };
	static const uint32_t pages[] = { 3, 4 };
	advfs_xtra_xt_t *xx;
	advfs_extent_rec_t *xr;
	advfs_fs_stat_t *st;
	advfs_bmt_page_t pg;
	advfs_file_t f;
	advfs_dom_t dom;
	const bool old = damage == D_OLD || damage == D_OLD_PAGE;
	const bool map = damage == D_MAP || damage == D_UNLINKED ||
	    damage == D_UNTAGGED || damage == D_ATTR || damage == D_MODE ||
	    damage == D_NOWHERE;
	uint8_t page[ADVFS_PGSZ];
	advfs_mcell_rec_t *hdr;
	const bool no_tag = damage == D_UNTAGGED || damage == D_NAMES ||
	    damage == D_NOWHERE || damage == D_SEQ ||
	    damage == D_PARENT || damage >= D_TERM;
	const bool is_long = damage == D_CUT || damage == D_HOLE;
	uint32_t cell;
	int rc;

	printf("== a tag and the name of its file are lost: %s\n", what);
	CHECK(sh("cp clean.img g.img") == 0);
	CHECK(open_dom(&dom, "g.img") == ADVFS_E_OK);
	in_dir = dirtag;
	rc = add_file(&dom, 0, 20, S_IFREG | 0600U, 5, "kept\n", false);
	in_dir = ADVFS_TAG_ROOT;
	rc |= add_file(&dom, 1, dirtag, S_IFDIR | 0755U,
	    (is_long ? 40 : damage == D_END || damage == D_OLD_PAGE ? 2 : 1) *
	    ADVFS_PGSZ, "", !old && !no_tag);
	rc |= add_file(&dom, 2, 22, S_IFREG | 0644U, 5, "none\n", true);
	rc |= add_file(&dom, 3, 23, S_IFREG | 0644U, 5, "more\n", true);
	in_dir = 0;
	rc |= add_names(&dom, names, tags, old || damage == D_NAMES ||
	    damage == D_NOWHERE || damage == D_PARENT ||
	    damage >= D_TERM ? 2 : 3);
	if (damage == D_SEQ)
		rc |= other_seq(&dom, dirtag);
	if (damage == D_PARENT) {
		static const char *const up[] = { "up" };
		static const uint32_t utags[] = { 24 };

		in_dir = ADVFS_TAG_ROOT;
		rc |= add_file(&dom, 4, 24, S_IFDIR | 0755U, ADVFS_PGSZ, "",
		    true);
		in_dir = 0;
		rc |= add_names(&dom, up, utags, 1);
		rc |= make_dir(&dom, 24, 24);
		rc |= add_names_at(&dom, BLK + 24U, names + 2, tags + 2, 1);
	}
	if (damage != D_OLD && !is_long)
		rc |= make_dir(&dom, dirtag, dirtag);
	if (map || damage == D_RECORD || damage == D_NAMES ||
	    damage >= D_TERM)
		rc |= add_names_at(&dom, BLK + dirtag, inner, itags, 1);
	memset(page, 0, sizeof(page));
	if (damage == D_PAGE || damage == D_SEQ || damage == D_PARENT ||
	    damage == D_ZERO)
		rc |= advfs_dom_write(&dom, 1, BLK + dirtag, page);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	for (cell = 1; cell < 4U; cell++) {
		xr = advfs_rec_find(&pg.bsMCA[cell], ADVFS_BSR_XTNTS,
		    sizeof(*xr), NULL);
		st = advfs_rec_find(&pg.bsMCA[cell], ADVFS_BMTR_FS_STAT,
		    sizeof(*st), NULL);
		CHECK(xr != NULL && st != NULL);
		if (xr == NULL || st == NULL)
			return;
		if (cell == 2U)
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK + 20U);
		else if (cell == 3U && (damage == D_OLD ||
		    damage == D_ZERO))
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK + dirtag);
		else if (cell == 3U && old)	/* its second page */
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK + dirtag +
			    1U);
		if (cell == 1U && (old || damage == D_UNLINKED ||
		    no_tag || damage == D_PAGE))
			st->advfs_st_nlink = st->dir_tag.num = 0;
		if (cell == 1U && damage == D_MODE)
			st->advfs_st_mode = 0;
		if (cell == 1U && damage == D_ATTR) {
			hdr = (advfs_mcell_rec_t *)st - 1;
			hdr->type = 77;
		}
		if (cell == 1U && damage == D_OLD_PAGE)
			xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(2);
		else if (cell == 1U && damage == D_RECORD)
			xr->firstXtnt.xCnt = ADVFS_W16(9);
		else if (cell == 1U && damage == D_TERM)
			xr->firstXtnt.bsXA[0].vdBlk =
			    ADVFS_W32(ADVFS_XTNT_TERM);
		else if (cell == 1U && damage == D_FIRST)
			xr->firstXtnt.bsXA[1].bfPage = 0;
		else if (cell == 1U && map)
			xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(0x7fffff00U);
	}
	if (damage == D_PARENT)
		memset(&pg.bsMCA[4], 0, sizeof(pg.bsMCA[4]));
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	if (is_long) {
		rc |= advfs_sbm_modify(&dom, 1, BLK + dirtag, 1, false);
		rc |= make_long(&dom, 1, dirtag, pages);
		rc |= long_dir(&dom);
		rc |= add_names_at(&dom, LONG, dots, dtags, 2);
		/* Page 12 is the first one of the third mcell */
		rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, pages[0], &pg);
		xx = advfs_rec_find(&pg.bsMCA[6], ADVFS_BSR_XTRA_XTNTS,
		    sizeof(*xx), NULL);
		CHECK(xx != NULL);
		if (xx == NULL)
			return;
		if (damage == D_CUT)	/* out of order */
			xx->bsXA[0].bfPage = ADVFS_W32(1);
		else
			xx->bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, pages[0], &pg);
		rc |= advfs_sbm_modify(&dom, 1, LONG + 24U, 1, false);
	}
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	/* It writes nothing then, so the next time is the same */
	for (cell = 0; cell < 2U; cell++)
		CHECK(fsck("-p g.img") == 4);

	CHECK(fsck("-y g.img") == 1);
	CHECK(fsck("--strict g.img") == 0);
	CHECK(open_dom(&dom, "g.img") == ADVFS_E_OK);
	CHECK(advfs_file_open(&dom, 20, &f) == ADVFS_E_OK);
	CHECK(f.has_attr && f.attr.size == 5 && f.map.nblks == 1);
	advfs_file_close(&f);
	advfs_dom_close(&dom);
}

/* The directory with the name can be repaired, and only then the name is known.
 * The attributes of the file are those of a deleted one.  With other the mode of
 * the directory is wrong, too, and another file has the block of this one. */
static void
late_name(uint32_t dirtag, const char *mode, bool other)
{
	static const char *const names[] = { "dir" }, *const inner[] =
	    { "kept" };
	static const uint32_t itags[] = { 20 };
	advfs_fs_stat_t *st;
	advfs_mcell_rec_t *hdr;
	advfs_bmt_page_t pg;
	advfs_file_t f;
	advfs_dom_t dom;
	void *xr;
	int rc;

	printf("== a name is known after a repair of directory %u%s: %s\n",
	    dirtag, other ? ", which looks like a file" : "", mode);
	CHECK(sh("cp clean.img g.img") == 0);
	CHECK(open_dom(&dom, "g.img") == ADVFS_E_OK);
	in_dir = dirtag;
	rc = add_file(&dom, 0, 20, S_IFREG | 0600U, 5, "kept\n", false);
	in_dir = ADVFS_TAG_ROOT;
	rc |= add_file(&dom, 1, dirtag, S_IFDIR | 0755U, ADVFS_PGSZ, "", true);
	if (other)
		rc |= add_file(&dom, 2, 23, S_IFREG | 0600U, 5, "more\n", true);
	in_dir = 0;
	rc |= add_names(&dom, names, &dirtag, 1);
	rc |= make_dir(&dom, dirtag, dirtag);
	rc |= add_names_at(&dom, BLK + dirtag, inner, itags, 1);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	st = advfs_rec_find(&pg.bsMCA[other ? 1 : 0], ADVFS_BMTR_FS_STAT, sizeof(*st),
	    NULL);
	xr = advfs_rec_find(&pg.bsMCA[1], ADVFS_BSR_XTNTS,
	    sizeof(advfs_extent_rec_t), NULL);
	CHECK(st != NULL && xr != NULL);
	if (st == NULL || xr == NULL)
		return;
	if (other)
		st->advfs_st_mode = ADVFS_W32(S_IFREG | 0755U);
	else
		st->advfs_st_nlink = st->dir_tag.num = 0;
	hdr = (advfs_mcell_rec_t *)xr - 1;
	hdr->type = 77;
	xr = advfs_rec_find(&pg.bsMCA[2], ADVFS_BSR_XTNTS,
	    sizeof(advfs_extent_rec_t), NULL);
	CHECK(!other || xr != NULL);
	if (other && xr != NULL)
		((advfs_extent_rec_t *)xr)->firstXtnt.bsXA[0].vdBlk =
		    ADVFS_W32(BLK + 20);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_tag_relink(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(fsck(mode) == 1);
	CHECK(fsck("--strict g.img") == 0);
	CHECK(open_dom(&dom, "g.img") == ADVFS_E_OK);
	CHECK(advfs_file_open(&dom, 20, &f) == ADVFS_E_OK);
	CHECK(f.has_attr && f.attr.size == 5 && f.map.nblks == 1);
	advfs_file_close(&f);
	advfs_dom_close(&dom);
}

/* A free mcell has an old copy of the first one of a file.  It is in the list of
 * free ones, so it has to be cleared there. */
static void
filled_cell(void)
{
	static const char *const names[] = { "file" };
	static const uint32_t tags[] = { 20 };
	advfs_mcell_id_t next;
	advfs_bmt_page_t pg;
	advfs_dom_t dom;
	uint32_t c;
	void *xr;
	int rc;

	printf("== a free mcell has a copy of one in use\n");
	CHECK(sh("cp clean.img g.img") == 0);
	CHECK(open_dom(&dom, "g.img") == ADVFS_E_OK);
	in_dir = ADVFS_TAG_ROOT;
	rc = add_file(&dom, 0, 20, S_IFREG | 0600U, 5, "file\n", true);
	in_dir = 0;
	rc |= add_names(&dom, names, tags, 1);
	rc |= advfs_tag_relink(&dom, true);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	CHECK(rc == ADVFS_E_OK);
	c = pg.nextfreeMCId.cell;
	next = pg.bsMCA[c].nextMCId;
	CHECK(ADVFS_R32(pg.freeMcellCnt) > 1U && c != 0);
	pg.bsMCA[c] = pg.bsMCA[0];
	pg.bsMCA[c].nextMCId = next;
	xr = advfs_rec_find(&pg.bsMCA[c], ADVFS_BSR_XTNTS,
	    sizeof(advfs_extent_rec_t), NULL);
	CHECK(xr != NULL);
	if (xr != NULL)
		((advfs_mcell_rec_t *)xr - 1)->type = 77;
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(fsck("-n g.img") == 4);
	CHECK(fsck("-y g.img") == 1);
	CHECK(fsck("--strict g.img") == 0);
}

/* The same with the root directory, which nothing names.  It looks deleted and
 * has no tag, but its names are there.  With mode, it seems to be a regular file
 * instead, and its page is gone. */
static void
lost_root(bool mode)
{
	uint8_t page[ADVFS_PGSZ];
	static const char *const names[] = { "kept", "other" };
	static const uint32_t tags[] = { 20, 22 };
	advfs_extent_rec_t *xr;
	advfs_tag_record_t rec;
	advfs_fs_stat_t *st;
	advfs_bmt_page_t pg;
	advfs_file_t f;
	advfs_dom_t dom;
	uint32_t vd, blk;
	int rc;

	printf("== a tag is lost, and the root directory looks %s\n",
	    mode ? "like a file" : "deleted");
	CHECK(sh("cp clean.img g.img") == 0);
	CHECK(open_dom(&dom, "g.img") == ADVFS_E_OK);
	in_dir = ADVFS_TAG_ROOT;
	rc = add_file(&dom, 0, 20, S_IFREG | 0600U, 5, "kept\n", false);
	rc |= add_file(&dom, 2, 22, S_IFREG | 0644U, 5, "none\n", true);
	in_dir = 0;
	rc |= add_names(&dom, names, tags, 2);
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[2], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(xr != NULL);
	if (xr == NULL)
		return;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK + 20U);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);

	rc |= advfs_file_open(&dom, ADVFS_TAG_ROOT, &f);
	rc |= advfs_rsv_read(&dom, f.cell.vd, ADVFS_RSV_BMT, f.cell.page, &pg);
	st = advfs_rec_find(&pg.bsMCA[f.cell.cell], ADVFS_BMTR_FS_STAT,
	    sizeof(*st), NULL);
	CHECK(st != NULL);
	if (st == NULL)
		return;
	if (mode)
		st->advfs_st_mode = ADVFS_W32(S_IFREG | 0600U);
	else
		st->advfs_st_nlink = st->dir_tag.num = 0;
	rc |= advfs_rsv_write(&dom, f.cell.vd, ADVFS_RSV_BMT, f.cell.page, &pg);
	CHECK(advfs_map_find(&f.map, 0, &vd, &blk));
	advfs_file_close(&f);
	memset(&rec, 0, sizeof(rec));
	if (mode) {
		memset(page, 0xa5, sizeof(page));
		rc |= advfs_dom_write(&dom, vd, blk, page);
	}
	rc |= advfs_tag_write(&dom, mode ? 20 : ADVFS_TAG_ROOT, &rec);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);

	CHECK(fsck("-y g.img") == 1);
	CHECK(fsck("--strict g.img") == 0);
	CHECK(sh("rm -rf so && mkdir so") == 0);
	CHECK(fsck("-S so g.img") == 0);
	if (!mode) {
		CHECK(sh("cat so/kept") == 0 && strcmp(out, "kept\n") == 0);
		return;
	}
	CHECK(open_dom(&dom, "g.img") == ADVFS_E_OK);
	CHECK(advfs_file_open(&dom, 20, &f) == ADVFS_E_OK);
	CHECK(f.has_attr && f.attr.size == 5 && f.map.nblks == 1);
	advfs_file_close(&f);
	advfs_dom_close(&dom);
}

int
main(void)
{
	static const char *const names[] = { "suid", "lost+found", "twice",
	    "twice", "huge", "link" };
	static const uint32_t tags[] = { 10, 11, 12, 13, 14, 15 };
	static const char *const lnames[] = { "closed", "alias", "wrong",
	    "wrong2", "page", "pipe" };
	static const char *const inner[] = { "data" };
	static const char *const pnames[] = { "neg", "far", "gone" };
	static const uint32_t ptags[] = { 13, 14, 15 };
	static const char *const sub[] = { "sub" };
	static const uint32_t stags[] = { 10, 11 };
	advfs_xtra_xt_t *xx;
	static const uint32_t ltags[] = { 10, 11, 12, 12, 13, 14 };
	advfs_tag_record_t rec;
	struct ftx_cell_rec cr;
	advfs_extent_rec_t *xr;
	advfs_fs_stat_t *fst;
	advfs_bmt_page_t pg;
	advfs_log_header_t lh;
	advfs_domain_root_t dr;
	advfs_sbm_page_t sbm;
	advfs_dom_t dom;
	advfs_file_t f;
	advfs_jrnl_t j;
	advfs_replay_t rr;
	char cmd[512];
	struct stat st;
	uint32_t i;
	int rc;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (access(IMAGES_DIR "/clean_64m.img", R_OK) != 0) {
		printf("test_fsck: no clean_64m.img: run make fixtures\n");
		return 1;
	}
	if (mkdtemp(dir) == NULL)
		return 1;
	snprintf(cmd, sizeof(cmd), "cp %s/clean_64m.img a.img", IMAGES_DIR);
	CHECK(sh(cmd) == 0);

	printf("== options\n");
	CHECK(fsck("a.img") == 0);
	CHECK(fsck("-nv a.img") == 0);
	CHECK(fsck("-fy a.img") == 0);
	CHECK(fsck("-n -y a.img") == 16);
	CHECK(fsck("-py a.img") == 16);
	CHECK(fsck("-x a.img") == 16);
	CHECK(fsck("- a.img") == 16);
	CHECK(fsck("none.img") == 8);

	printf("== a leak\n");
	CHECK(open_dom(&dom, "a.img") == ADVFS_E_OK);
	rc = advfs_sbm_modify(&dom, 1, 3000, 1, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("a.img") == 0);
	CHECK(fsck("--strict a.img") == 4);
	CHECK(fsck("-p a.img") == 1);
	CHECK(fsck("--strict a.img") == 0);

	printf("== a journal\n");
	CHECK(open_dom(&dom, "a.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 5, "file\n", true);
	rc |= add_names(&dom, names, tags, 1);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 1, false);
	rc |= make_log(&dom, LOG, 4);
	rc |= log_blocks(&dom, BLK + 10U, 1);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh("cp a.img j.img && cp a.img k.img && cp a.img l.img") == 0);
	CHECK(fsck("--strict a.img") == 0);
	CHECK(sh("cmp a.img j.img") == 0);
	CHECK(fsck("-p a.img") == 0);
	CHECK(strstr(out, "the journal was replayed") != NULL);
	/* The old records are gone */
	CHECK(replay("a.img scan") == 0);
	CHECK(strstr(out, "without a record") != NULL);
	CHECK(fsck("-p a.img") == 0);
	CHECK(strstr(out, "nothing to fix") != NULL);

	printf("== advfs-replay\n");
	CHECK(sh("cp j.img r.img") == 0);
	CHECK(replay("r.img verify") == 0);
	CHECK(replay("r.img scan") == 0);
	CHECK(strstr(out, "log: 1 transactions to replay") != NULL);
	CHECK(replay("r.img replay --dry-run") == 0);
	CHECK(strstr(out, "blocks would change") != NULL);
	CHECK(sh("cmp r.img j.img") == 0);
	CHECK(replay("r.img replay --to-lsn 1000") == 1);
	CHECK(replay("r.img replay --to-lsn 1002") == 1);
	CHECK(sh("cmp r.img j.img") == 0);
	CHECK(replay("r.img replay --to-lsn 1001") == 0);
	CHECK(sh("cmp r.img j.img") == 1);
	CHECK(replay("r.img scan") == 0);
	CHECK(strstr(out, "log: 1 transactions to replay") != NULL);
	CHECK(replay("r.img replay") == 0);
	CHECK(strstr(out, "log is clean") != NULL);
	CHECK(fsck("--strict r.img") == 0);
	CHECK(strstr(out, "not unmounted") == NULL);

	test_foreign();

	/* Another volume, of the same domain and of another one */
	CHECK(sh("cp j.img r.img") == 0);
	for (i = 0; i < 2; i++) {
		CHECK(second_vol("j.img", "v.img", i == 1) == ADVFS_E_OK);
		CHECK(sh("cp v.img w.img") == 0);
		CHECK(replay("-V v.img r.img verify") == 0);
		CHECK(replay("-V v.img r.img replay") == (int)(1 - i));
		CHECK(i == 1 || strstr(out, "same domain") != NULL);
		CHECK(sh("cmp v.img w.img") == 0);
		CHECK(sh("cmp r.img j.img") == (int)i);
		if (i == 1)
			continue;
		CHECK(fsck("r.img v.img") == 8);
		CHECK(strstr(out, "part of another domain") != NULL);
		CHECK(fsck("-p r.img v.img") == 8);
		CHECK(fsck("-y r.img v.img") == 8);
		CHECK(sh("mkdir other") == 0);
		CHECK(fsck("-S other r.img v.img") == 8);
		CHECK(sh("rmdir other") == 0);
		CHECK(sh("cmp v.img w.img") == 0);
		CHECK(sh("cmp r.img j.img") == 0);
	}

	/* The end of a page of the journal */
	CHECK(sh("cp j.img o.img") == 0);
	CHECK(open_dom(&dom, "o.img") == ADVFS_E_OK);
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_LOG, 0, &pg);
	memset((uint8_t *)&pg + ADVFS_PGSZ - 12, 0x55, 12);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_LOG, 0, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(replay("o.img verify") == 1);
	CHECK(strstr(out, "the end of 1 pages") != NULL);

	/* A page inside a transaction whose record cannot be read */
	CHECK(sh("cp j.img o.img") == 0);
	CHECK(open_dom(&dom, "o.img") == ADVFS_E_OK);
	rc = log_page(&dom, 0, 1000, &rc, 1);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(replay("o.img scan") == 1);
	CHECK(strstr(out, "is not complete") != NULL);
	CHECK(replay("o.img verify") == 1);
	CHECK(replay("o.img replay") == 1);

	/* The journal is needed until everything else is on the disk */
	CHECK(sh("cp j.img o.img") == 0);
	CHECK(open_dom(&dom, "o.img") == ADVFS_E_OK);
	CHECK(advfs_jrnl_load(&dom, &j, false) == ADVFS_E_OK && !j.clean);
	CHECK(advfs_jrnl_replay(&dom, &j, 0, &rr, stdout) == ADVFS_E_OK);
	CHECK(advfs_jrnl_clear(&dom, &j) == ADVFS_E_OK);
	advfs_jrnl_free(&j);
	memset(&order, 0, sizeof(order));
	order.write = dom.vol[0].io.write;
	order.flush = dom.vol[0].io.flush;
	dom.vol[0].io.write = order_write;
	dom.vol[0].io.flush = order_flush;
	CHECK(dom.nchanged > 1 && advfs_dom_commit(&dom) == ADVFS_E_OK);
	CHECK(order.log && !order.wrong);
	advfs_dom_close(&dom);

	/* A page that is not one of a journal: something was on it */
	CHECK(sh("cp j.img o.img") == 0);
	CHECK(open_dom(&dom, "o.img") == ADVFS_E_OK);
	memset(&pg, 0x5a, sizeof(pg));
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_LOG, 2, &pg) == ADVFS_E_OK &&
	    advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh("cp o.img p.img") == 0);
	CHECK(replay("o.img scan") == 1);
	CHECK(strstr(out, "but not with damaged pages") != NULL);
	CHECK(replay("o.img replay --dry-run") == 1);
	CHECK(strstr(out, "1 transactions with 1 records") != NULL);
	CHECK(replay("o.img replay") == 1);
	CHECK(strstr(out, "Nothing is written") != NULL);
	CHECK(sh("cmp o.img p.img") == 0);
	/* A page of the journal without a record */
	CHECK(sh("cp j.img p.img") == 0);
	CHECK(open_dom(&dom, "p.img") == ADVFS_E_OK);
	i = 0;
	CHECK(log_page(&dom, 0, 1000, &i, 0) == ADVFS_E_OK &&
	    advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(replay("p.img verify") == 1);
	CHECK(replay("p.img scan") == 1);
	CHECK(replay("p.img replay") == 1);
	/* And none that can be read */
	CHECK(open_dom(&dom, "o.img") == ADVFS_E_OK);
	for (i = 0; i < 2; i++)
		CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_LOG, i, &pg) ==
		    ADVFS_E_OK);
	CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(replay("o.img replay") == 1);
	CHECK(strstr(out, "clean") == NULL);

	printf("== a journal with a gap, and whole transactions behind it\n");
	CHECK(sh("cp j.img g.img") == 0);
	CHECK(open_dom(&dom, "g.img") == ADVFS_E_OK);
	rc = log_commits(&dom, 1003, 1003, 0, 0);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-p g.img") == 0);
	CHECK(strstr(out, "replayed 1 transactions") != NULL);
	CHECK(fsck("--strict g.img") == 0);
	CHECK(strstr(out, "not unmounted") == NULL);
	/* Later records must not have an LSN that is on disk already */
	CHECK(open_dom(&dom, "g.img") == ADVFS_E_OK);
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_LOG, 0, &pg);
	memcpy(&lh, &pg, sizeof(lh));
	CHECK(rc == ADVFS_E_OK && ADVFS_R32(lh.thisPageLSN.num) == 1004);
	advfs_dom_close(&dom);

	/* A crash leaves gaps only near the end, and does not damage all ends
	 * of transactions.  The journal does not end at a commit record that
	 * says that more belongs to it, if there is another one. */
	for (i = 0; i < 8; i++) {
		static const struct {
			uint32_t miss, more, replayed;
		} t[] = {
			{ 1300, 0, 300 }, { 1010, 0, 0 }, { LOG_BAD, 0, 0 },
			{ 0, 1500, 500 }, { 1505, 1500, 500 },
			{ 1505, 1000, 505 }, { 0, 1000, 512 },
			{ 1010, 1000, 0 },
		};
		int bad = t[i].replayed == 0;

		snprintf(cmd, sizeof(cmd), "cp %s/clean_64m.img g.img",
		    IMAGES_DIR);
		CHECK(sh(cmd) == 0);
		CHECK(open_dom(&dom, "g.img") == ADVFS_E_OK);
		rc = make_log(&dom, 4000, 512);
		rc |= log_commits(&dom, 1000, 1511, t[i].miss, t[i].more);
		CHECK(rc == ADVFS_E_OK &&
		    advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(sh("cp g.img h.img") == 0);
		CHECK(replay("g.img scan") == bad);
		CHECK(replay("g.img verify") == bad);
		CHECK(replay("g.img replay --dry-run") == bad);
		CHECK(!bad || replay("g.img replay") == 1);
		CHECK(sh("cmp g.img h.img") == 0);
		CHECK(fsck("-p g.img") == (bad ? 4 : 0));
		snprintf(cmd, sizeof(cmd), "replayed %u transactions",
		    t[i].replayed);
		CHECK(strstr(out, bad ? "cannot be replayed" : cmd) != NULL);
	}

	printf("== a journal, and damage that -p leaves alone\n");
	CHECK(open_dom(&dom, "k.img") == ADVFS_E_OK);
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	fst = advfs_rec_find(&pg.bsMCA[0], ADVFS_BMTR_FS_STAT, sizeof(*fst),
	    NULL);
	if (rc != ADVFS_E_OK || fst == NULL) {
		printf("FAIL: line %d: no file\n", __LINE__);
		return 1;
	}
	fst->advfs_st_mode = ADVFS_W32(0644);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-p k.img") == 4);
	CHECK(strstr(out, "nothing but the journal") != NULL);
	CHECK(fsck("-n k.img") == 4);
	CHECK(strstr(out, "not unmounted") == NULL);
	CHECK(fsck("-y k.img") == 1);

	printf("== a journal that a file has a block of\n");
	CHECK(sh("cp j.img q.img") == 0);
	CHECK(open_dom(&dom, "q.img") == ADVFS_E_OK);
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (rc != ADVFS_E_OK || xr == NULL) {
		printf("FAIL: line %d: no file\n", __LINE__);
		return 1;
	}
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(LOG);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh("cp q.img t.img") == 0);
	CHECK(fsck("-p q.img") == 4);
	CHECK(strstr(out, "so nothing was repaired") != NULL);
	CHECK(sh("cmp q.img t.img") == 0);

	printf("== a hole in the storage bitmap\n");
	CHECK(sh("cp a.img q.img") == 0);
	CHECK(open_dom(&dom, "q.img") == ADVFS_E_OK);
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &pg);
	xr = advfs_rec_find(&pg.bsMCA[ADVFS_RSV_SBM], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	if (rc != ADVFS_E_OK || xr == NULL) {
		printf("FAIL: line %d: no storage bitmap\n", __LINE__);
		return 1;
	}
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-n q.img") == 4);
	CHECK(strstr(out, "has a hole") != NULL);
	CHECK(strstr(out, "read error") == NULL);

	printf("== the map of the journal is damaged\n");
	CHECK(sh("cp a.img q.img") == 0);
	CHECK(open_dom(&dom, "q.img") == ADVFS_E_OK);
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &pg);
	xr = advfs_rec_find(&pg.bsMCA[ADVFS_RSV_LOG], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	if (rc != ADVFS_E_OK || xr == NULL) {
		printf("FAIL: line %d: no journal\n", __LINE__);
		return 1;
	}
	xr->firstXtnt.bsXA[0].bfPage = ADVFS_W32(1);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_RBMT, 0, &pg);
	/* Something to repair, so that it writes */
	rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 1, false);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-y q.img") == 4);
	CHECK(strstr(out, "repairs written") != NULL);
	CHECK(open_dom(&dom, "q.img") == ADVFS_E_OK);
	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_SBM, 0, &sbm) == ADVFS_E_OK);
	CHECK((ADVFS_R32(sbm.map[LOG / 32U]) >> (LOG % 32U)) & 1U);
	advfs_dom_close(&dom);

	printf("== a journal, and damage without repair\n");
	CHECK(open_dom(&dom, "l.img") == ADVFS_E_OK);
	rc = lose_root(&dom, true);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh("cp l.img m.img") == 0);
	CHECK(fsck("-p l.img") == 4);
	CHECK(sh("cmp l.img m.img") == 0);
	CHECK(fsck("-y l.img") == 4);
	CHECK(sh("cmp l.img m.img") == 0);

	printf("== a journal that breaks the map of the tag directory\n");
	CHECK(sh("cp a.img n.img") == 0);
	CHECK(open_dom(&dom, "n.img") == ADVFS_E_OK);
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_RBMT, 0, &pg);
	memset(&cr, 0, sizeof(cr));
	cr.version = ADVFS_W32(1);
	cr.vd_index = ADVFS_W32(1);
	cr.cell = ADVFS_W32(ADVFS_RSV_TAGDIR);
	cr.nextfree = pg.nextfreeMCId;
	cr.free_cnt = pg.freeMcellCnt;
	cr.mc = pg.bsMCA[ADVFS_RSV_TAGDIR];
	xr = advfs_rec_find(&cr.mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (rc != ADVFS_E_OK || xr == NULL) {
		printf("FAIL: line %d: no map\n", __LINE__);
		return 1;
	}
	xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(5);
	rc |= add_log(&dom, FTA_BS_RBMT_PUT_REC_V1, &cr, sizeof(cr));
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(sh("cp n.img o.img") == 0);
	CHECK(fsck("-p n.img") == 4);
	CHECK(strstr(out, "damages the map") != NULL);
	CHECK(sh("cmp n.img o.img") == 0);

	printf("== index and size of the volume\n");
	snprintf(cmd, sizeof(cmd), "cp %s/clean_64m.img clean.img",
	    IMAGES_DIR);
	CHECK(sh(cmd) == 0);
	test_no_root();
	test_second_super();
	test_clash();
	test_clash_unread();
	test_tags();
	test_maps();
	for (i = 0; i < 6U; i++)
		test_hurt_link(i >= 3U, i % 3U);
	test_map_head();
	test_empty_count(false);
	test_empty_count(true);
	for (i = 0; i < 12U; i++)
		test_sbm_place(1U + i / 6U, i % 6U);
	test_sbm_told();
	test_sbm_sizes();
	test_sbm_larger();
	test_sbm_salvage();
	test_kept_block(false);
	test_kept_block(true);
	wrong_size();
	size_rounds(0);
	size_rounds(1);
	size_rounds(2);
	size_rounds(3);
	size_rounds(4);
	size_rounds(5);
	size_rounds(6);
	size_rounds(7);
	size_rounds(8);
	size_rounds(9);
	test_wrong_place();
	test_dir_gap();
	test_root_gap();
	root_reused();
	size_second();
	doubtful_size();
	test_cell_of_other();
	test_hole();
	test_free_list();
	test_skip();
	test_freed();
	test_given_up();
	test_two();
	test_holes();
	test_odd();
	test_same_page();
	test_hole_meta(false);
	test_hole_meta(true);
	test_meta_file(ADVFS_RSV_BMT);
	test_meta_file(ADVFS_RSV_TAGDIR);
	test_meta_file(ADVFS_RSV_LOG);
	test_faults();
	test_cut();
	test_cut_shared();
	test_cut_damaged();
	test_other_map();
	test_cut_lost();
	test_cut_crowded();
	test_cut_dir();

	printf("== a volume of version 5\n");
	for (i = 0; i < 6; i++) {
		advfs_domain_root_t dr;
		uint8_t sb[ADVFS_PGSZ];
		uint32_t magic;
		FILE *fp;
		char path[64];

		/* 0: complete.  1: the old second magic number is still there.
		 * 2: only the copy.  3: only the copy, while the volume still
		 * has version 4.  4: a version after that.  5: as 3, but the
		 * first sector is damaged. */
		CHECK(sh("cp clean.img c.img") == 0);
		snprintf(path, sizeof(path), "%s/c.img", dir);
		fp = fopen(path, "r+");
		CHECK(fp != NULL);
		if (fp == NULL)
			break;
		CHECK(fseek(fp, MSFS_FAKE_SB_BLK * ADVFS_PGSZ, SEEK_SET) == 0 &&
		    fread(sb, sizeof(sb), 1, fp) == 1);
		memcpy(&dr, sb, sizeof(dr));
		if (i != 4)
			dr.magic = ADVFS_W32(ADVFS_MAGIC_V5);
		dr.ods_version = ADVFS_W32(i == 4 ? 6 : 5);
		dr.crc32c = ADVFS_W32(advfs_crc32c(&dr,
		    offsetof(advfs_domain_root_t, crc32c)));
		memcpy(sb, &dr, sizeof(dr));
		if (i != 1 && i != 4) {
			magic = 0;
			memcpy(sb + MSFS_MAGIC_OFFSET, &magic, sizeof(magic));
		}
		if (i == 2 || i == 3 || i == 5) {
			CHECK(fseek(fp, 24 * ADVFS_PGSZ, SEEK_SET) == 0 &&
			    fwrite(sb, sizeof(sb), 1, fp) == 1);
			memset(sb, 0, sizeof(sb));
		}
		if (i != 3)
			CHECK(fseek(fp, MSFS_FAKE_SB_BLK * ADVFS_PGSZ,
			    SEEK_SET) == 0 &&
			    fwrite(sb, i == 5 ? 512 : sizeof(sb), 1, fp) == 1);
		CHECK(fclose(fp) == 0);
		CHECK(sh("cp c.img t.img && rm -rf v5 && mkdir v5") == 0);
		rc = i == 3 ? 0 : 8;
		CHECK(fsck("c.img") == rc);
		CHECK((strstr(out, "version 5") != NULL) == (rc != 0));
		CHECK((strstr(out, "or version 4") != NULL) ==
		    (i == 2 || i == 5));
		CHECK(fsck("-p c.img") == rc);
		CHECK(fsck("-y c.img") == rc);
		CHECK(fsck("-S v5 c.img") == rc);
		CHECK((replay("c.img replay") == 0) == (rc == 0));
		CHECK((strstr(out, "version 5") != NULL) == (rc != 0));
		CHECK(sh("cmp c.img t.img") == 0);
	}
	test_wrong_entry();
	test_empty();
	test_older();
	test_lost_tags();
	test_lost_name();
	test_part_tags();
	test_lost_shared();
	test_lost_shifted();
	test_lost_empty();
	test_two_lost();
	test_part_dir(0);
	test_part_dir(1);
	test_part_dir(2);
	test_part_dir(3);
	test_named_cells(false);
	test_named_cells(true);
	test_own_tag(false);
	test_own_tag(true);
	test_next_tag();
	test_wrong_home();
	late_name(19, "-p g.img", false);
	late_name(19, "-y g.img", false);
	late_name(19, "-y g.img", true);
	late_name(21, "-p g.img", false);
	late_name(21, "-y g.img", false);
	late_name(21, "-y g.img", true);
	lost_name("a map that is cut, before the file", 19, D_MAP);
	lost_name("a map that is cut, behind the file", 21, D_MAP);
	lost_name("a long map that is cut, before the file", 19, D_CUT);
	lost_name("a long map that is cut, behind the file", 21, D_CUT);
	lost_name("a map without its end, before the file", 19, D_END);
	lost_name("a map without its end, behind the file", 21, D_END);
	lost_name("a hole, before the file", 19, D_HOLE);
	lost_name("a hole, behind the file", 21, D_HOLE);
	lost_name("no map, before the file", 19, D_RECORD);
	lost_name("no map, behind the file", 21, D_RECORD);
	lost_name("no links, before the file", 19, D_UNLINKED);
	lost_name("no links, behind the file", 21, D_UNLINKED);
	lost_name("no links and no tag, before the file", 19, D_UNTAGGED);
	lost_name("no links and no tag, behind the file", 21, D_UNTAGGED);
	lost_name("no links and an empty page", 19, D_PAGE);
	lost_name("no attributes, before the file", 19, D_ATTR);
	lost_name("no attributes, behind the file", 21, D_ATTR);
	lost_name("no mode, before the file", 19, D_MODE);
	lost_name("no mode, behind the file", 21, D_MODE);
	lost_name("no links, no tag and no name", 19, D_NOWHERE);
	lost_name("no links, no tag and no name", 21, D_NOWHERE);
	lost_name("no links and no tag, but names", 19, D_NAMES);
	lost_name("no links and no tag, but names", 21, D_NAMES);
	lost_name("no links and no tag, and a name with another number", 19,
	    D_SEQ);
	lost_name("no links and no tag, below a lost directory", 19, D_PARENT);
	lost_name("no links and no tag, below a lost directory", 21, D_PARENT);
	filled_cell();
	lost_root(false);
	lost_root(true);
	lost_name("an old directory", 19, D_OLD);
	lost_name("an old directory with its first page", 21, D_OLD_PAGE);
	lost_name("a map without a block", 19, D_TERM);
	lost_name("a map without a block", 21, D_TERM);
	lost_name("a map without a page", 19, D_FIRST);
	lost_name("a map without a page", 21, D_FIRST);
	lost_name("no page, and its block is of another file", 19, D_ZERO);
	CHECK(sh("cp clean.img c.img") == 0);

	printf("== a volume of Tru64\n");
	poke(1, 9564 - ADVFS_PGSZ, MSFS_MAGIC, 4);
	/* What was on the disk before ours does not matter */
	CHECK(fsck("-n c.img") == 0);
	CHECK(sh("dd if=/dev/zero of=c.img bs=8k seek=16 count=1 "
	    "conv=notrunc") == 0);
	/* Not even if only the superblock is lost */
	CHECK(fsck("-n c.img") == 4);
	CHECK(sh("dd if=/dev/zero of=c.img bs=8k seek=32 count=1 "
	    "conv=notrunc") == 0);
	CHECK(sh("cp c.img t.img") == 0);
	/* It is checked as one of Tru64, but not repaired */
	CHECK(fsck("-n c.img") == 4);
	CHECK(strstr(out, "Volume 1: its attributes are lost") != NULL);
	CHECK(fsck("-y c.img") == 4);
	CHECK(strstr(out, "nothing was written") != NULL);
	CHECK(replay("c.img replay") == 1);
	CHECK(strstr(out, "Tru64") != NULL);
	CHECK(sh("cmp -s c.img t.img") == 0);
	for (rc = 0; rc < 6; rc++) {
		static const uint32_t vals[] = { 1000, 0x7fffffffU, 0 };
		size_t off = rc < 3 ? offsetof(advfs_bmt_page_t, bsMCA) +
		    ADVFS_RBMT_ATTR_CELL * sizeof(advfs_mcell_t) +
		    offsetof(advfs_mcell_t, bsMR0) + sizeof(advfs_mcell_rec_t) +
		    offsetof(advfs_vol_attr_t, vdBlkCnt) :
		    ADVFS_VOL_MEMBER_TBL_OFF +
		    offsetof(advfs_vol_member_t, vdBlkCnt);

		poke(rc < 3 ? MSFS_RESERVED_BLKS : MSFS_FAKE_SB_BLK, off,
		    vals[rc % 3], 4);
		CHECK(fsck("c.img") == 4);
		CHECK(fsck("-p c.img") == 1);
		CHECK(sh("cmp c.img clean.img") == 0);
	}
	poke(MSFS_RESERVED_BLKS, offsetof(advfs_bmt_page_t, bsMCA) +
	    ADVFS_RBMT_ATTR_CELL * sizeof(advfs_mcell_t) +
	    offsetof(advfs_mcell_t, bsMR0) + sizeof(advfs_mcell_rec_t) +
	    offsetof(advfs_vol_attr_t, vdIndex), 5, 2);
	CHECK(fsck("-p c.img") == 1);
	CHECK(sh("cmp c.img clean.img") == 0);
	/* The index in the volume table */
	poke(MSFS_FAKE_SB_BLK, ADVFS_VOL_MEMBER_TBL_OFF, 0, 4);
	CHECK(fsck("-p c.img") == 1);
	CHECK(sh("cmp c.img clean.img") == 0);
	poke(MSFS_FAKE_SB_BLK, ADVFS_VOL_MEMBER_TBL_OFF, 7, 4);
	CHECK(fsck("-p c.img") == 1);
	CHECK(sh("cmp c.img clean.img") == 0);

	printf("== a journal of something else\n");
	poke(LOG, 0, 0xffffffffU, 4);
	CHECK(open_dom(&dom, "c.img") == ADVFS_E_OK);
	rc = make_log(&dom, LOG, 4);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(replay("c.img scan") == 1);
	CHECK(strstr(out, "without a record") == NULL);
	CHECK(fsck("c.img") == 4);
	CHECK(strstr(out, "1 of 4 pages of the journal are damaged") != NULL);
	CHECK(fsck("-p c.img") == 1);
	CHECK(strstr(out, "Cleared the damaged pages") != NULL);
	CHECK(fsck("--strict c.img") == 0);

	printf("== a journal to replay with a damaged page\n");
	CHECK(sh("cp j.img clean.img") == 0);
	poke(LOG + 3U, 0, 0xffffffffU, 4);
	CHECK(sh("cp c.img w.img") == 0);
	CHECK(fsck("-p c.img") == 4);
	CHECK(strstr(out, "so nothing was repaired") != NULL);
	CHECK(sh("cmp c.img w.img") == 0);
	CHECK(fsck("-y c.img") == 1);
	CHECK(fsck("--strict c.img") == 0);

	printf("== a directory with a wrong \".\" or none\n");
	CHECK(sh("cp a.img clean.img") == 0);
	CHECK(sh("cp a.img c.img") == 0);
	CHECK(open_dom(&dom, "c.img") == ADVFS_E_OK);
	rc = advfs_dom_read(&dom, 1, ROOT, &pg);
	((uint8_t *)&pg)[0] = 7;
	((uint8_t *)&pg)[ADVFS_DIR_ENTRY_TAG_OFF(1)] = 7;
	rc |= advfs_dom_write(&dom, 1, ROOT, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-p c.img") == 1);
	CHECK(strstr(out, "\".\" is tag 7") != NULL);
	CHECK(fsck("--strict c.img") == 0);
	poke(ROOT, 0, 0, 4);
	CHECK(fsck("-p c.img") == 1);
	CHECK(strstr(out, "has no \".\"") != NULL);
	CHECK(fsck("--strict c.img") == 0);

	printf("== a domain with another volume that is not given\n");
	CHECK(sh("cp j.img r.img") == 0);
	CHECK(open_dom(&dom, "r.img") == ADVFS_E_OK);
	rc = advfs_dom_read(&dom, 1, MSFS_FAKE_SB_BLK, &pg);
	memcpy(&dr, &pg, sizeof(dr));
	dr.vd_count = ADVFS_W32(2);
	dr.crc32c = ADVFS_W32(advfs_crc32c(&dr,
	    offsetof(advfs_domain_root_t, crc32c)));
	memcpy(&pg, &dr, sizeof(dr));
	rc |= advfs_dom_write(&dom, 1, MSFS_FAKE_SB_BLK, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(replay("r.img replay") == 1);
	CHECK(strstr(out, "give all volumes") != NULL);

	printf("== a clean journal with a damaged marker\n");
	CHECK(sh("cp a.img clean.img") == 0);
	poke(LOG, offsetof(advfs_log_header_t, prevLastRec), 0x7fffU, 2);
	CHECK(fsck("c.img") == 4);
	CHECK(fsck("-p c.img") == 1);
	CHECK(fsck("--strict c.img") == 0);
	CHECK(strstr(out, "not unmounted") == NULL);

	printf("== a damaged page that looks like a marker\n");
	for (rc = 0; rc < 2; rc++) {
		CHECK(sh("cp j.img clean.img") == 0);
		CHECK(open_dom(&dom, "clean.img") == ADVFS_E_OK);
		memset(&lh, 0, sizeof(lh));
		lh.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
		lh.pgSafe = ADVFS_W16(ADVFS_LOG_DIRTY);
		lh.curLastRec = -1;
		lh.prevLastRec = 0x7fff;
		lh.thisPageLSN.num = ADVFS_W32(5);
		memset(&pg, 0, sizeof(pg));
		memcpy(&pg, &lh, sizeof(lh));
		/* The transaction is on pages 0 and 1: move it if needed */
		if (rc == 0) {
			uint8_t two[2][ADVFS_PGSZ];

			CHECK(advfs_dom_read(&dom, 1, LOG, two[0]) ==
			    ADVFS_E_OK);
			CHECK(advfs_dom_read(&dom, 1, LOG + 1U, two[1]) ==
			    ADVFS_E_OK);
			CHECK(advfs_dom_write(&dom, 1, LOG + 1U, two[0]) ==
			    ADVFS_E_OK);
			CHECK(advfs_dom_write(&dom, 1, LOG + 2U, two[1]) ==
			    ADVFS_E_OK);
		}
		CHECK(advfs_dom_write(&dom, 1, LOG + (rc == 0 ? 0U : 2U),
		    &pg) == ADVFS_E_OK);
		CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
		advfs_dom_close(&dom);
		CHECK(fsck("-p clean.img") == 4);
		CHECK(fsck("-y clean.img") == 1);
		CHECK(strstr(out, "replayed 1 transactions") != NULL);
		CHECK(fsck("--strict clean.img") == 0);
		CHECK(strstr(out, "not unmounted") == NULL);
	}

	printf("== the map of the journal leads to a file\n");
	CHECK(open_dom(&dom, "c.img") == ADVFS_E_OK);
	rc = advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (rc != ADVFS_E_OK || xr == NULL) {
		printf("FAIL: line %d: no file\n", __LINE__);
		return 1;
	}
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(LOG + 2U);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= advfs_sbm_modify(&dom, 1, BLK + 10U, 1, false);
	memset(&pg, 0, sizeof(pg));
	memcpy(&pg, "kept\n\377\377\377\377\377\377\377\377", 13);
	memset((uint8_t *)&pg + 13, 0xff, 200);
	rc |= advfs_dom_write(&dom, 1, LOG + 2U, &pg);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	/* Nobody else may write to it now */
	CHECK(fsck("-p c.img") == 8);
	CHECK(strstr(out, "another program") != NULL);
	CHECK(fsck("c.img") == 4);
	snprintf(cmd, sizeof(cmd), "%s/c.img", dir);
	close(open(cmd, O_RDONLY));
	CHECK(fsck("-p c.img") == 8);
	advfs_dom_close(&dom);
	CHECK(sh("cp c.img d.img") == 0);
	CHECK(fsck("-p c.img") == 4);
	CHECK(strstr(out, "lear") == NULL);
	CHECK(sh("cmp c.img d.img") == 0);
	CHECK(fsck("-y c.img") == 1);
	CHECK(fsck("--strict c.img") == 0);
	/* A new target gets the attributes of the root directory */
	CHECK(fsck("-S s0 c.img") == 0);
	snprintf(cmd, sizeof(cmd), "%s/s0", dir);
	CHECK(open_dom(&dom, "c.img") == ADVFS_E_OK);
	CHECK(advfs_file_open(&dom, ADVFS_TAG_ROOT, &f) == ADVFS_E_OK);
	CHECK(stat(cmd, &st) == 0 && (st.st_mode & 07777) == 0755 &&
	    st.st_mtime == (time_t)f.attr.mtime);
	advfs_file_close(&f);
	advfs_dom_close(&dom);
	snprintf(cmd, sizeof(cmd), "cat s0/%s", names[0]);
	CHECK(sh(cmd) == 0 && strcmp(out, "kept\n") == 0);

	printf("== salvage\n");
	CHECK(open_dom(&dom, "a.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 10, S_IFREG | 06755U, 5, "suid\n", true);
	rc |= add_file(&dom, 1, 11, S_IFREG | 0644U, 3, "lf\n", true);
	rc |= add_file(&dom, 2, 12, S_IFREG | 0644U, 2, "1\n", true);
	rc |= add_file(&dom, 3, 13, S_IFREG | 0644U, 2, "2\n", true);
	rc |= add_file(&dom, 4, 14, S_IFREG | 0644U, INT64_MAX, "huge\n",
	    true);
	rc |= add_file(&dom, 5, 15, S_IFLNK | 0777U, 6, "to\0xxx", true);
	rc |= add_file(&dom, 6, 16, S_IFREG | 0600U, 7, "orphan\n", true);
	rc |= add_file(&dom, 7, 17, S_IFREG | 0600U, 8, "cleared\n", false);
	rc |= add_names(&dom, names, tags, 6);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	/* The second one has a name, even if the entry is not repaired */
	CHECK(fsck("-n a.img") == 4);
	CHECK(strstr(out, "\"twice\" twice") != NULL);
	CHECK(strstr(out, "has no name\n") == NULL);
	CHECK(fsck("-S s1 a.img") == 4);
	CHECK(strstr(out, "Set-id bits") != NULL);
	CHECK(strstr(out, "cut off") != NULL);
	snprintf(cmd, sizeof(cmd), "%s/s1/suid", dir);
	CHECK(stat(cmd, &st) == 0 && (st.st_mode & 07777) == 0755);
	CHECK(sh("cat s1/suid s1/lost+found s1/twice s1/lost+found.1/*") == 0);
	CHECK(strstr(out, "suid\nlf\n1\n") != NULL);
	CHECK(strstr(out, "\n2\n") != NULL);
	CHECK(strstr(out, "orphan\n") != NULL);
	CHECK(strstr(out, "cleared\n") != NULL);
	CHECK(sh("head -c 5 s1/huge") == 0 && strcmp(out, "huge\n") == 0);
	CHECK(fsck("-S s1 a.img") == 8);	/* not empty */

	printf("== salvage without the tag of the root directory\n");
	CHECK(open_dom(&dom, "a.img") == ADVFS_E_OK);
	rc = lose_root(&dom, false);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-S s2 a.img") == 4);
	CHECK(sh("cat s2/suid s2/lost+found") == 0);
	CHECK(fsck("a.img") == 4);
	CHECK(fsck("-y a.img") == 1);

	printf("== salvage of links and types\n");
	snprintf(cmd, sizeof(cmd), "cp %s/clean_64m.img b.img", IMAGES_DIR);
	CHECK(sh(cmd) == 0);
	CHECK(open_dom(&dom, "b.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 10, S_IFDIR | 0600U, ADVFS_PGSZ, "", true);
	rc |= make_dir(&dom, 10, 10);
	nlink = 2;
	rc |= add_file(&dom, 1, 11, S_IFREG | 0644U, 7, "linked\n", true);
	nlink = 1;
	rc |= add_file(&dom, 2, 12, S_IFREG | 0644U, 6, "wrong\n", true);
	/* The mode is lost, and it starts like another directory */
	rc |= add_file(&dom, 3, 13, 0, ADVFS_PGSZ, "", true);
	rc |= make_dir(&dom, 13, 10);
	rc |= add_file(&dom, 4, 14, S_IFIFO | 0644U, 0, "", true);
	/* No blocks, only a hole */
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	xr = advfs_rec_find(&pg.bsMCA[4], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (xr != NULL)
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	rc |= add_names(&dom, lnames, ltags, 6);
	rc |= add_names_at(&dom, BLK + 10U, inner, &ltags[1], 1);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-S s3 b.img") == 4);
	CHECK(strstr(out, "\"alias\"") == NULL);
	snprintf(cmd, sizeof(cmd), "%s/s3/closed", dir);
	CHECK(stat(cmd, &st) == 0 && (st.st_mode & 07777) == 0600);
	CHECK(sh("chmod 700 s3/closed && test s3/closed/data -ef s3/alias && "
	    "cat s3/alias s3/wrong s3/wrong2") == 0);
	CHECK(strcmp(out, "linked\nwrong\nwrong\n") == 0);
	CHECK(sh("test s3/wrong -ef s3/wrong2") == 0);
	CHECK(sh("test -f s3/page && test -s s3/page && test -p s3/pipe") == 0);

	printf("== files without links\n");
	snprintf(cmd, sizeof(cmd), "cp %s/clean_64m.img b.img", IMAGES_DIR);
	CHECK(sh(cmd) == 0);
	CHECK(open_dom(&dom, "b.img") == ADVFS_E_OK);
	nlink = 0;
	rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 8, "deleted\n", true);
	in_dir = ADVFS_TAG_ROOT;
	rc |= add_file(&dom, 1, 11, S_IFREG | 0644U, 8, "damaged\n", true);
	nlink = 1;
	in_dir = 0;
	/* advfs-replay leaves the deleted one to the kernel, which only looks
	 * for it if there is something to replay */
	rc |= make_log(&dom, LOG, 4);
	rc |= log_commits(&dom, 1000, 1002, 0, 0);
	CHECK(advfs_jrnl_load(&dom, &j, false) == ADVFS_E_OK);
	CHECK(advfs_jrnl_replay(&dom, &j, 0, &rr, stdout) == ADVFS_E_OK);
	CHECK(advfs_jrnl_orphans(&dom, &i) == ADVFS_E_OK && i == 1);
	CHECK(advfs_jrnl_keep(&dom, &j) == ADVFS_E_OK);
	advfs_jrnl_free(&j);
	/* Not before the changes are written */
	CHECK(advfs_jrnl_reset(&dom, true) == ADVFS_E_IO);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	CHECK(advfs_jrnl_reset(&dom, true) == ADVFS_E_OK);
	CHECK(advfs_jrnl_load(&dom, &j, false) == ADVFS_E_OK);
	CHECK(!j.clean && !j.lost && j.ntxn == 1 && j.nrec == 0 &&
	    j.txn[0].committed &&
	    j.txn[0].commit_lsn - j.bias == 1003);
	advfs_jrnl_free(&j);
	advfs_dom_close(&dom);
	CHECK(fsck("-S s4 b.img") == 0);
	CHECK(sh("cat s4/lost+found/*") == 0 &&
	    strcmp(out, "damaged\n") == 0);
	CHECK(fsck("-n b.img") == 0);
	CHECK(strstr(out, "file 10 was deleted while") != NULL);
	CHECK(strstr(out, "file 11 has no name") != NULL);
	CHECK(fsck("-p b.img") == 1);
	CHECK(fsck("--strict b.img") == 0);
	CHECK(open_dom(&dom, "b.img") == ADVFS_E_OK);
	CHECK(advfs_file_open(&dom, 10, &f) != ADVFS_E_OK);
	rc = advfs_file_open(&dom, 11, &f);
	CHECK(rc == ADVFS_E_OK);
	if (rc == ADVFS_E_OK) {
		CHECK(f.attr.nlink == 1 && f.attr.dir.num > ADVFS_TAG_ROOT);
		advfs_file_close(&f);
	}
	advfs_dom_close(&dom);

	printf("== salvage of directories without a name, and damage\n");
	snprintf(cmd, sizeof(cmd), "cp %s/clean_64m.img b.img", IMAGES_DIR);
	CHECK(sh(cmd) == 0);
	CHECK(open_dom(&dom, "b.img") == ADVFS_E_OK);
	/* 12 has no name, 10 is in it, and 11 in that */
	in_dir = 12;
	rc = add_file(&dom, 0, 10, S_IFDIR | 0700U, ADVFS_PGSZ, "", true);
	in_dir = 10;
	rc |= add_file(&dom, 1, 11, S_IFREG | 0644U, 5, "deep\n", true);
	in_dir = 0;
	rc |= add_file(&dom, 2, 12, S_IFDIR | 0700U, ADVFS_PGSZ, "", true);
	rc |= make_dir(&dom, 10, 10);
	rc |= make_dir(&dom, 12, 12);
	rc |= add_names_at(&dom, BLK + 12U, sub, stags, 1);
	rc |= add_names_at(&dom, BLK + 10U, inner, &stags[1], 1);
	rc |= add_file(&dom, 3, 13, S_IFREG | 0644U, -1, "neg\n", true);
	rc |= add_file(&dom, 4, 14, S_IFREG | 0644U, INT64_MAX, "far\n", true);
	rc |= add_file(&dom, 5, 15, S_IFREG | 0644U, 5, "gone\n", true);
	rc |= add_file(&dom, 6, 16, S_IFREG | 0644U, 5, "gone\n", true);
	rc |= add_file(&dom, 7, 14, S_IFREG | 0644U, 5, "far\n", true);
	rc |= add_names(&dom, pnames, ptags, 3);
	/* Page 0x80000000 of file 14 is the only one with a block */
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	pg.bsMCA[7] = pg.bsMCA[4];
	memset(pg.bsMCA[7].bsMR0, 0, sizeof(pg.bsMCA[7].bsMR0));
	i = 0;
	xx = rec_add(&pg.bsMCA[7], &i, ADVFS_BSR_XTRA_XTNTS, sizeof(*xx));
	xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
	xx->xCnt = ADVFS_W16(1);
	xx->bsXA[0].bfPage = ADVFS_W32(0x80000001U);
	xx->bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	xr = advfs_rec_find(&pg.bsMCA[4], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (xr != NULL) {
		xr->firstXtnt.mcellCnt = ADVFS_W16(2);
		xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(0x80000000U);
		xr->firstXtnt.bsXA[1].vdBlk = xr->firstXtnt.bsXA[0].vdBlk;
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		xr->chainVdIndex = ADVFS_W32(1);
		xr->chainMCId.page = PAGE;
		xr->chainMCId.cell = 7;
	}
	/* The mcells of 15, which has a name, and 16 are overwritten */
	pg.bsMCA[5].tag.num = pg.bsMCA[6].tag.num = 0;
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	/* The tag must lead to the first mcell again */
	rc |= advfs_tag_read(&dom, 14, &rec);
	rec.u.inuse.bfMCId.cell = 4;
	rc |= advfs_tag_write(&dom, 14, &rec);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	/* Some file systems take a file of any size */
	snprintf(cmd, sizeof(cmd), "ulimit -f 100000; "
	    "%s -S s5 b.img", FSCK_PATH);
	CHECK(sh(cmd) == 4);
	CHECK(strstr(out, "\"neg\" (tag 13): the size is lost") != NULL);
	CHECK(strstr(out, "\"far\" (tag 14): not complete") != NULL);
	CHECK(strstr(out, "\"gone\" (tag 15): the file is lost") != NULL);
	CHECK(strstr(out, "\"#15\"") == NULL);
	CHECK(strstr(out, "\"#16\" (tag 16): the file is lost") != NULL);
	CHECK(strstr(out, "stopped early") == NULL);
	CHECK(sh("cat 's5/lost+found/#12/sub/data' && head -c 4 s5/neg && "
	    "ls s5/lost+found") == 0 &&
	    strcmp(out, "deep\nneg\n#12\n") == 0);

	printf("== salvage of files whose tags are damaged\n");
	snprintf(cmd, sizeof(cmd), "cp %s/clean_64m.img b.img", IMAGES_DIR);
	CHECK(sh(cmd) == 0);
	CHECK(open_dom(&dom, "b.img") == ADVFS_E_OK);
	rc = add_file(&dom, 0, 10, S_IFREG | 0644U, 6, "other\n", true);
	rc |= add_file(&dom, 1, 11, S_IFREG | 0644U, 5, "free\n", true);
	rc |= add_names(&dom, names, tags, 2);
	/* Further mcells of file 10 and of the root directory */
	rc |= advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	memset(&pg.bsMCA[2], 0, 2U * sizeof(pg.bsMCA[2]));
	pg.bsMCA[2].tag = pg.bsMCA[0].tag;
	pg.bsMCA[3].tag.num = ADVFS_W32(ADVFS_TAG_ROOT);
	rc |= advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg);
	for (i = 0; i < 2; i++) {
		uint32_t tag = i == 0 ? 10U : ADVFS_TAG_ROOT;

		rc |= advfs_tag_read(&dom, tag, &rec);
		rec.u.inuse.bfMCId.page = PAGE;
		rec.u.inuse.bfMCId.cell = (2U + i) & 0x1fU;
		rc |= advfs_tag_write(&dom, tag, &rec);
	}
	/* Only the bit is lost */
	rc |= advfs_tag_read(&dom, 11, &rec);
	rec.u.inuse.seqNo = ADVFS_W16(1);
	rc |= advfs_tag_write(&dom, 11, &rec);
	CHECK(rc == ADVFS_E_OK && advfs_dom_commit(&dom) == ADVFS_E_OK);
	advfs_dom_close(&dom);
	CHECK(fsck("-S s6 b.img") == 4);
	CHECK(strstr(out, "the root directory is lost") == NULL);
	CHECK(sh("cat 's6/lost+found/#10' 's6/lost+found/#11'") == 0 &&
	    strcmp(out, "other\nfree\n") == 0);
	/* It could lead to anywhere */
	CHECK(sh("mkdir real && ln -s real link") == 0);
	CHECK(fsck("-S link b.img") == 8);
	CHECK(fsck("-S link/ b.img") == 8);
	CHECK(sh("rmdir real") == 0);

	(void)sh("cd / && rm -r \"$OLDPWD\"");
	printf("test_fsck: %d failed\n", nfail);
	return nfail != 0;
}
