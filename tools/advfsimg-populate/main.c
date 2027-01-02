/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfsimg-populate -- inject files and directories into a fresh AdvFS image
 *
 * Adds to an existing mkfs_advfs image:
 *   tag 2   -- root directory (.) [from mkfs, updated here]
 *   tag 3   -- hello.txt
 *   tag 4   -- readme.txt
 *   tag 5   -- numbers.dat (292 bytes)
 *   tag 6   -- subdir/ (subdirectory)
 *   tag 7   -- link.txt -> "hello.txt" (symlink)
 *   tag 8   -- bigfile.dat (24576 bytes, 3 pages)
 *   tag 9   -- subdir/nested/ (nested subdirectory)
 *   tag 10  -- subdir/nested/deep/ (deeper subdirectory)
 *   tag 11  -- subdir/nested/testfile.txt
 *   tags 12..121 -- file_000.dat .. file_109.dat (110 small files)
 *
 * Usage: advfsimg-populate <image>
 *
 * The image must be as mkfs_advfs has made it: one with files or errors is
 * refused.  It is modified in-place.
 *
 * Layout (64m+ image):
 *   BMT pages 0-4 at blocks 48-52 (5 pages, 140 cells)
 *   Tagdir page 0 (1022 slots, plenty for ~120 tags)
 *   Root directory: 1 page, where mkfs put it (~120 entries)
 *   Data blocks at 128+ for file content
 *
 * mkfs gives the BMT more pages than that.  The blocks behind it are
 * allocated but have no owner, so there is no need to change the bitmap.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>

#include "advfs/ods.h"
#include "advfs/ods_validate.h"
#include "advfs/ods_endian.h"
#include "advfs/advfs_errno.h"
#include "advfs_check.h"
#include "advfs_dom.h"
#include "advfs_io_posix.h"
#include "advfs_jrnl.h"

/* Block number to byte offset (all blocks are in ADVFS page units) */
#define BLK_OFF(blk)	((off_t)(blk) * (off_t)ADVFS_PGSZ)

/*
 * Tag assignments.  mkfs creates tags 1 (fileset) and 2 (root dir).
 * We add tags 3+ for populated content.
 */
#define TAG_ROOTDIR		2U
#define TAG_HELLO		3U
#define TAG_README		4U
#define TAG_NUMBERS		5U
#define TAG_SUBDIR		6U
#define TAG_SYMLINK		7U
#define TAG_BIGFILE		8U
#define TAG_NESTED		9U
#define TAG_DEEP		10U
#define TAG_NESTED_FILE		11U
#define TAG_BULK_FIRST		12U
#define TAG_BULK_COUNT		110U
#define TAG_BULK_LAST		(TAG_BULK_FIRST + TAG_BULK_COUNT - 1U)

/* Total tags we create (not counting mkfs tags 1-2) */
#define TOTAL_NEW_TAGS		(TAG_BULK_LAST - TAG_HELLO + 1U)

/*
 * BMT geometry.  mkfs creates 20 BMT pages from block 48 on, with 28 cells
 * each.  Cells 0 (fileset) and 1 (root dir) are used.  We need ~120 cells,
 * the first 5 pages (5 * 28 = 140 cells).
 */
#define TOTAL_BMT_PAGES		5U
#define BMT_BASE_BLK		48U	/* from mkfs layout */

/* Data block assignments: behind the BMT, allocated but without owner */
#define DATA_FIRST_BLK		128U
#define DATA_BLK_HELLO		(DATA_FIRST_BLK + 0U)
#define DATA_BLK_README		(DATA_FIRST_BLK + 1U)
#define DATA_BLK_NUMBERS	(DATA_FIRST_BLK + 2U)
#define DATA_BLK_SUBDIR		(DATA_FIRST_BLK + 3U)
/* symlink: inline data in a data block */
#define DATA_BLK_SYMLINK	(DATA_FIRST_BLK + 4U)
/* bigfile: 3 contiguous pages */
#define DATA_BLK_BIGFILE	(DATA_FIRST_BLK + 5U)
#define BIGFILE_PAGES		3U
#define DATA_BLK_NESTED		(DATA_FIRST_BLK + 8U)
#define DATA_BLK_DEEP		(DATA_FIRST_BLK + 9U)
#define DATA_BLK_NESTED_FILE	(DATA_FIRST_BLK + 10U)
/* Bulk files: 110 data blocks starting here */
#define DATA_BLK_BULK_FIRST	(DATA_FIRST_BLK + 11U)
#define DATA_END_BLK		(DATA_BLK_BULK_FIRST + TAG_BULK_COUNT)

/* bfSetTag for files in the default fileset (tag 1, seqNo=0x8001) */
#define FS_SET_TAG_NUM		1U
#define FS_SET_TAG_SEQ		((uint32_t)(ADVFS_TD_IN_USE | 1U))

/*
 * Base timestamp for files.  Each file gets a unique mtime by adding
 * an offset (in seconds) to this base.  This satisfies the test
 * requirement that not all files share the same mtime.
 */
#define MTIME_BASE		1710000000ULL	/* ~2024-03-09 */
#define MTIME_STEP		3600ULL		/* 1 hour apart */

/* ------------------------------------------------------------------ */
/* I/O helpers                                                         */
/* ------------------------------------------------------------------ */

static int
read_blk(int fd, uint32_t blk, void *buf, size_t sz)
{
	ssize_t n = pread(fd, buf, sz, BLK_OFF(blk));
	if (n < 0 || (size_t)n != sz) {
		fprintf(stderr, "populate: pread block %u failed\n", blk);
		return -1;
	}
	return 0;
}

static int
write_blk(int fd, uint32_t blk, const void *buf, size_t sz)
{
	ssize_t n = pwrite(fd, buf, sz, BLK_OFF(blk));
	if (n < 0 || (size_t)n != sz) {
		fprintf(stderr, "populate: pwrite block %u failed\n", blk);
		return -1;
	}
	return 0;
}

/* Write multiple contiguous pages */
static int
write_blks(int fd, uint32_t blk, const void *buf, uint32_t npages)
{
	size_t sz = (size_t)npages * ADVFS_PGSZ;
	ssize_t n = pwrite(fd, buf, sz, BLK_OFF(blk));
	if (n < 0 || (size_t)n != sz) {
		fprintf(stderr, "populate: pwrite blocks %u-%u failed\n",
		    blk, blk + npages - 1);
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Record helpers (same as mkfs/advfsdb)                              */
/* ------------------------------------------------------------------ */

static const void *
find_record(const advfs_mcell_t *mc, uint8_t want)
{
	const uint8_t    *p   = mc->bsMR0;
	const uint8_t    *end = mc->bsMR0 + ADVFS_BSC_R_SZ;
	advfs_mcell_rec_t hdr;

	while (p + sizeof(hdr) <= end) {
		memcpy(&hdr, p, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL)
			break;
		if (hdr.bCnt < (uint16_t)sizeof(hdr))
			break;
		if (hdr.type == want)
			return p + sizeof(hdr);
		p += ((size_t)hdr.bCnt + 3U) & ~3U;
	}
	return NULL;
}

static uint8_t *
bmtr_ptr(advfs_mcell_t *mc)
{
	advfs_mcell_rec_t hdr;
	uint8_t          *p   = mc->bsMR0;
	uint8_t          *end = mc->bsMR0 + ADVFS_BSC_R_SZ;
	size_t            step;

	while (p + sizeof(hdr) <= end) {
		memcpy(&hdr, p, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL)
			return p;
		if (hdr.bCnt < sizeof(hdr))
			return NULL;
		step = ((size_t)hdr.bCnt + 3U) & ~3U;
		p += step;
	}
	return NULL;
}

static void *
bmtr_put(advfs_mcell_t *mc, uint8_t type, uint16_t body_sz)
{
	advfs_mcell_rec_t hdr;
	uint8_t          *p = bmtr_ptr(mc);
	size_t            advance;
	uint8_t          *body, *next_nil;

	if (p == NULL)
		return NULL;

	advance = ((size_t)(sizeof(hdr) + body_sz) + 3U) & ~3U;
	if (p + advance + sizeof(hdr) > mc->bsMR0 + ADVFS_BSC_R_SZ)
		return NULL;

	memset(&hdr, 0, sizeof(hdr));
	hdr.bCnt    = (uint16_t)(body_sz + (uint16_t)sizeof(hdr));
	hdr.type    = type;
	hdr.version = 0;
	memcpy(p, &hdr, sizeof(hdr));

	body = p + sizeof(hdr);
	memset(body, 0, body_sz);

	next_nil = p + advance;
	memset(&hdr, 0, sizeof(hdr));
	hdr.bCnt = (uint16_t)sizeof(hdr);
	hdr.type = ADVFS_BSR_NIL;
	memcpy(next_nil, &hdr, sizeof(hdr));

	return body;
}

static void
init_nil(advfs_mcell_t *mc)
{
	advfs_mcell_rec_t hdr;

	memset(&hdr, 0, sizeof(hdr));
	hdr.bCnt = (uint16_t)sizeof(hdr);
	hdr.type = ADVFS_BSR_NIL;
	memcpy(mc->bsMR0, &hdr, sizeof(hdr));
}

/* ------------------------------------------------------------------ */
/* Navigation: where mkfs put the BMT and the directories              */
/* ------------------------------------------------------------------ */

/* The first extent of the file whose primary mcell is cell of BMT page blk */
static int
get_run(int fd, uint32_t blk, uint32_t cell, const char *what,
    uint32_t *out_blk, uint32_t *out_pages)
{
	advfs_bmt_page_t          pg;
	const advfs_extent_rec_t *xr;

	if (read_blk(fd, blk, &pg, sizeof(pg)) != 0)
		return -1;
	if (advfs_bmt_page_validate(&pg) != ADVFS_E_OK) {
		fprintf(stderr, "populate: block %u is not a valid BMT page\n",
		    blk);
		return -1;
	}
	xr = (const advfs_extent_rec_t *)(const void *)
	    find_record(&pg.bsMCA[cell], ADVFS_BSR_XTNTS);
	if (xr == NULL || xr->firstXtnt.xCnt != 2U ||
	    xr->firstXtnt.bsXA[0].bfPage != 0 ||
	    xr->firstXtnt.bsXA[0].vdBlk == ADVFS_XTNT_TERM ||
	    xr->firstXtnt.bsXA[1].bfPage == 0) {
		fprintf(stderr, "populate: %s has no extent\n", what);
		return -1;
	}
	*out_blk = xr->firstXtnt.bsXA[0].vdBlk;
	*out_pages = xr->firstXtnt.bsXA[1].bfPage;
	return 0;
}

/*
 * Whether the volume is without errors and without files: names and mcells
 * that are there would be overwritten.  The check also finds a root directory
 * that has blocks of something else.
 */
static bool
is_new(advfs_dom_t *dom)
{
	advfs_check_opt_t opt = { stderr, false, false, false, false,
	    NULL, NULL, false, false };
	advfs_check_res_t res;
	advfs_jrnl_t j;
	bool clean;
	int rc;

	rc = advfs_jrnl_load(dom, &j, false);
	/* Without a journal yet there is nothing to replay */
	clean = rc == ADVFS_E_CORRUPT || (rc == ADVFS_E_OK && j.clean);
	advfs_jrnl_free(&j);
	advfs_check(dom, &opt, &res);
	if (clean && !res.fatal && res.nerr == 0 && res.nleak == 0 &&
	    res.nfiles == 0 && res.ndirs == 1 && res.nother == 0)
		return true;
	fprintf(stderr, "populate: this is not a new volume, nothing "
	    "written\n");
	return false;
}

/* Nothing is written if the layout is not that of a new volume */
static int
get_layout(int fd, uint32_t *bmt, uint32_t *tagdir, uint32_t *rootdir)
{
	uint32_t nbmt, ntag, nroot, npgs;
	off_t    sz = lseek(fd, 0, SEEK_END);

	if (get_run(fd, MSFS_RESERVED_BLKS, 4, "the BMT", bmt, &nbmt) != 0 ||
	    get_run(fd, MSFS_RESERVED_BLKS, 2, "the tag directory", tagdir,
	    &ntag) != 0)
		return -1;
	if (*bmt != BMT_BASE_BLK || nbmt <= TOTAL_BMT_PAGES ||
	    nbmt > DATA_FIRST_BLK - BMT_BASE_BLK) {
		fprintf(stderr, "populate: the BMT is not where mkfs puts "
		    "it\n");
		return -1;
	}
	if (get_run(fd, *bmt, 1, "the root directory", rootdir, &nroot) != 0)
		return -1;
	npgs = sz < 0 || sz / ADVFS_PGSZ > (off_t)UINT32_MAX ? 0 :
	    (uint32_t)(sz / ADVFS_PGSZ);
	if (*tagdir < DATA_END_BLK || *tagdir >= npgs ||
	    ntag > npgs - *tagdir || *rootdir < DATA_END_BLK ||
	    *rootdir >= npgs ||
	    (*rootdir >= *tagdir && *rootdir - *tagdir < ntag)) {
		fprintf(stderr, "populate: the directories are not where mkfs "
		    "puts them\n");
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Initialize a fresh BMT page                                         */
/* ------------------------------------------------------------------ */

static void
init_bmt_page(advfs_bmt_page_t *page, uint32_t page_id)
{
	uint32_t i;

	memset(page, 0, sizeof(*page));
	page->megaVersion  = BFD_ODS_LAST_VERSION;
	page->pageId       = page_id;
	page->nextFreePg   = page_id + 1U;	/* mkfs makes more pages */
	page->freeMcellCnt = ADVFS_BSPG_CELLS;
	page->nextfreeMCId.cell = 0;
	page->nextfreeMCId.page = page_id;

	for (i = 0; i < ADVFS_BSPG_CELLS; i++) {
		init_nil(&page->bsMCA[i]);
		page->bsMCA[i].nextMCId.cell = i + 1U;
		page->bsMCA[i].nextMCId.page = page_id;
	}
	page->bsMCA[ADVFS_BSPG_CELLS - 1U].nextMCId.cell = 0;
	page->bsMCA[ADVFS_BSPG_CELLS - 1U].nextMCId.page = page_id;
}

/* ------------------------------------------------------------------ */
/* add_file_mcell -- write one BSR_XTNTS + BMTR_FS_STAT mcell         */
/* ------------------------------------------------------------------ */

static void
add_file_mcell(advfs_bmt_page_t *bmt, uint32_t cell,
    uint32_t tag_num, uint32_t data_blk, uint32_t npages,
    uint32_t mode, uint32_t nlink, int64_t size,
    uint32_t parent_tag, uint64_t mtime_sec)
{
	advfs_mcell_t      *mc = &bmt->bsMCA[cell];
	advfs_extent_rec_t *xr;
	advfs_fs_stat_t    *st;

	mc->tag.num      = tag_num;
	mc->tag.seq      = (uint32_t)(ADVFS_TD_IN_USE | tag_num);
	mc->bfSetTag.num = FS_SET_TAG_NUM;
	mc->bfSetTag.seq = FS_SET_TAG_SEQ;
	mc->nextVdIndex  = 0;
	mc->nextMCId.cell = 0;
	mc->nextMCId.page = 0;
	mc->linkSegment  = 0;
	init_nil(mc);

	xr = (advfs_extent_rec_t *)bmtr_put(mc, ADVFS_BSR_XTNTS,
	    (uint16_t)sizeof(*xr));
	if (xr == NULL) {
		fprintf(stderr,
		    "populate: bmtr_put XTNTS failed (cell %u)\n", cell);
		return;
	}
	xr->type              = ADVFS_BSXMT_APPEND;
	xr->blksPerPage       = ADVFS_PGSZ_IN_BLKS;
	xr->firstXtnt.mcellCnt = 1;
	xr->firstXtnt.xCnt   = 2;
	xr->firstXtnt.bsXA[0].bfPage = 0;
	xr->firstXtnt.bsXA[0].vdBlk  = data_blk;
	xr->firstXtnt.bsXA[1].bfPage = npages;
	xr->firstXtnt.bsXA[1].vdBlk  = ADVFS_XTNT_TERM;
	memset(&xr->chainMCId, 0, sizeof(xr->chainMCId));

	st = (advfs_fs_stat_t *)bmtr_put(mc, ADVFS_BMTR_FS_STAT,
	    (uint16_t)sizeof(*st));
	if (st == NULL) {
		fprintf(stderr,
		    "populate: bmtr_put FS_STAT failed (cell %u)\n", cell);
		return;
	}
	st->advfs_st_ino.num = ADVFS_W32(tag_num);
	st->advfs_st_ino.seq = ADVFS_W32(ADVFS_TD_IN_USE | tag_num);
	st->advfs_st_mode    = ADVFS_W32(mode);
	st->advfs_st_uid     = ADVFS_W32(0);
	st->advfs_st_gid     = ADVFS_W32(0);
	st->advfs_st_rdev    = ADVFS_W32(0);
	st->advfs_st_size    = ADVFS_W64((uint64_t)size);
	st->advfs_st_atime   = ADVFS_W64(mtime_sec);
	st->advfs_st_uatime  = ADVFS_W32(0);
	st->advfs_st_mtime   = ADVFS_W64(mtime_sec);
	st->advfs_st_umtime  = ADVFS_W32(0);
	st->advfs_st_ctime   = ADVFS_W64(mtime_sec);
	st->advfs_st_uctime  = ADVFS_W32(0);
	st->advfs_st_flags   = ADVFS_W32(0);
	st->dir_tag.num      = ADVFS_W32(parent_tag);
	st->dir_tag.seq      = ADVFS_W32(ADVFS_TD_IN_USE | parent_tag);
	st->frag_id          = ADVFS_W32(0);
	st->advfs_st_nlink   = ADVFS_W32(nlink);
	st->frag_offset      = ADVFS_W32(0);
	st->_reserved        = ADVFS_W32(0);
	if (advfs_fs_stat_validate(st) != ADVFS_E_OK) {
		fprintf(stderr,
		    "populate: fs_stat validate FAILED (tag %u) — aborting\n",
		    tag_num);
		exit(1);
	}
}

/* ------------------------------------------------------------------ */
/* BMT cell addressing: convert tag to (page, cell) within BMT        */
/* ------------------------------------------------------------------ */

/*
 * Tags 1 and 2 are pre-allocated by mkfs in BMT page 0 cells 0-1.
 * For tags 3+, we pack linearly: tag N -> BMT cell (N - 1).
 * Cell 0 = tag 1 (fileset), cell 1 = tag 2 (root dir),
 * cell 2 = tag 3 (hello.txt), etc.
 * Page = cell_index / 28, cell = cell_index % 28.
 */
static void
tag_to_bmt(uint32_t tag_num, uint32_t *out_page, uint32_t *out_cell)
{
	uint32_t idx = tag_num - 1U;	/* tag 1 -> cell 0, tag 2 -> cell 1 */

	*out_page = idx / ADVFS_BSPG_CELLS;
	*out_cell = idx % ADVFS_BSPG_CELLS;
}

/* ------------------------------------------------------------------ */
/* Directory page builder                                              */
/* ------------------------------------------------------------------ */

static uint16_t
dir_entry_size(uint32_t nc)
{
	uint32_t pad = 4U - (nc % 4U);	/* always 1-4, never 0 */
	return (uint16_t)(8U + nc + pad + 8U);
}

static uint16_t
put_dir_entry(uint8_t *buf, uint32_t tag_num, const char *name)
{
	uint32_t nc  = (uint32_t)strlen(name);
	uint32_t pad = 4U - (nc % 4U);
	uint16_t sz  = dir_entry_size(nc);
	uint32_t tag_off = 8U + nc + pad;
	uint32_t full_seq = (uint32_t)(ADVFS_TD_IN_USE | tag_num);

	memset(buf, 0, sz);
	memcpy(buf + 0, &tag_num, 4);
	memcpy(buf + 4, &sz,      2);
	{
		uint16_t nc16 = (uint16_t)nc;
		memcpy(buf + 6, &nc16, 2);
	}
	memcpy(buf + 8, name, nc);
	memcpy(buf + tag_off + 0, &tag_num,  4);
	memcpy(buf + tag_off + 4, &full_seq, 4);
	return sz;
}

typedef struct dir_entry_spec {
	uint32_t    tag;
	const char *name;
} dir_entry_spec_t;

static int
write_dir_page(int fd, uint32_t blk,
    const dir_entry_spec_t *entries, uint32_t nentries)
{
	uint8_t          page[ADVFS_PGSZ];
	advfs_dir_block_t trailer;
	uint32_t         off = 0;
	uint32_t         last_off = 0;
	uint32_t         i;

	memset(page, 0, sizeof(page));

	for (i = 0; i < nentries; i++) {
		uint16_t sz;

		if (entries[i].tag == 0)
			break;
		if (off + (uint32_t)dir_entry_size(
		    (uint32_t)strlen(entries[i].name)) >
		    (uint32_t)ADVFS_DIR_USABLE_SZ) {
			fprintf(stderr,
			    "populate: dir page %u overflow at entry %u\n",
			    blk, i);
			return -1;
		}
		last_off = off;
		sz = put_dir_entry(&page[off], entries[i].tag,
		    entries[i].name);
		off += sz;
	}

	/* A free entry covers the rest, or the kernel finds no space */
	if (off < (uint32_t)ADVFS_DIR_USABLE_SZ) {
		uint16_t fsz = ADVFS_W16((uint16_t)(ADVFS_DIR_USABLE_SZ - off));

		memcpy(&page[off + 4], &fsz, sizeof(fsz));
	}

	/* Trailer */
	memset(&trailer, 0, sizeof(trailer));
	trailer.lastEntry_offset = last_off;
	trailer.largestFreeSpace = (uint32_t)ADVFS_DIR_USABLE_SZ - off;
	trailer.pageType         = ADVFS_DIR_PAGE_SEQ;
	memcpy(&page[ADVFS_DIR_BLOCK_OFF], &trailer, sizeof(trailer));

	if (advfs_dir_block_validate(
	    (const advfs_dir_block_t *)(const void *)
	    &page[ADVFS_DIR_BLOCK_OFF]) != ADVFS_E_OK) {
		fprintf(stderr,
		    "populate: dir trailer validate failed (block %u)\n",
		    blk);
		return -1;
	}

	if (write_blk(fd, blk, page, sizeof(page)) != 0)
		return -1;

	/* Read-back validate */
	{
		uint8_t vpage[ADVFS_PGSZ];

		if (read_blk(fd, blk, vpage, sizeof(vpage)) != 0)
			return -1;
		if (advfs_dir_block_validate(
		    (const advfs_dir_block_t *)(const void *)
		    &vpage[ADVFS_DIR_BLOCK_OFF]) != ADVFS_E_OK) {
			fprintf(stderr,
			    "populate: dir page %u validate"
			    " failed after write\n", blk);
			return -1;
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* File content writers                                                */
/* ------------------------------------------------------------------ */

static int
write_text_file(int fd, uint32_t blk, const char *text)
{
	uint8_t  page[ADVFS_PGSZ];
	size_t   len = strlen(text);
	uint8_t  verify[ADVFS_PGSZ];

	if (len > sizeof(page)) {
		fprintf(stderr, "populate: text too large for one page\n");
		return -1;
	}
	memset(page, 0, sizeof(page));
	memcpy(page, text, len);

	if (write_blk(fd, blk, page, sizeof(page)) != 0)
		return -1;
	if (read_blk(fd, blk, verify, sizeof(verify)) != 0)
		return -1;
	if (memcmp(page, verify, len) != 0) {
		fprintf(stderr,
		    "populate: file block %u read-back mismatch\n", blk);
		return -1;
	}
	return 0;
}

static int
write_numbers_file(int fd, uint32_t blk)
{
	uint8_t  page[ADVFS_PGSZ];
	char     line[32];
	size_t   off = 0;
	int      n;

	memset(page, 0, sizeof(page));
	for (n = 0; n < 100; n++) {
		int written;
		written = snprintf(line, sizeof(line), "%d\n", n);
		if (written < 0 || (size_t)written + off >= sizeof(page))
			break;
		memcpy(page + off, line, (size_t)written);
		off += (size_t)written;
	}

	if (write_blk(fd, blk, page, sizeof(page)) != 0)
		return -1;

	{
		uint8_t verify[ADVFS_PGSZ];
		if (read_blk(fd, blk, verify, sizeof(verify)) != 0)
			return -1;
		if (verify[0] != '0') {
			fprintf(stderr,
			    "populate: numbers.dat read-back mismatch\n");
			return -1;
		}
	}
	return 0;
}

/*
 * write_bigfile -- 3-page file with known pattern for content
 * validation.  Each page starts with "PAGE N\n" followed by
 * sequential bytes.
 */
static int
write_bigfile(int fd, uint32_t first_blk, uint32_t npages)
{
	uint8_t *buf;
	uint32_t pg;
	size_t   total = (size_t)npages * ADVFS_PGSZ;

	buf = calloc(npages, ADVFS_PGSZ);
	if (buf == NULL) {
		fprintf(stderr, "populate: calloc bigfile failed\n");
		return -1;
	}

	for (pg = 0; pg < npages; pg++) {
		uint8_t *p = buf + (size_t)pg * ADVFS_PGSZ;
		int hdr_len;
		size_t i;

		hdr_len = snprintf((char *)p, ADVFS_PGSZ,
		    "PAGE %u\n", pg);
		if (hdr_len < 0)
			hdr_len = 0;
		/* Fill rest with sequential bytes */
		for (i = (size_t)hdr_len; i < ADVFS_PGSZ; i++)
			p[i] = (uint8_t)(i & 0xFFU);
	}

	if (write_blks(fd, first_blk, buf, npages) != 0) {
		free(buf);
		return -1;
	}

	/* Read-back spot check: first byte of each page */
	{
		uint8_t verify[ADVFS_PGSZ];
		for (pg = 0; pg < npages; pg++) {
			if (read_blk(fd, first_blk + pg, verify,
			    sizeof(verify)) != 0) {
				free(buf);
				return -1;
			}
			if (verify[0] != 'P') {
				fprintf(stderr,
				    "populate: bigfile page %u read-back"
				    " mismatch\n", pg);
				free(buf);
				return -1;
			}
		}
	}

	free(buf);
	(void)total;
	return 0;
}

/*
 * write_bulk_file -- write a small data page for a numbered file.
 * Content: "file_NNN content\n" for cross-validation.
 */
static int
write_bulk_file(int fd, uint32_t blk, uint32_t file_idx)
{
	uint8_t page[ADVFS_PGSZ];
	int     len;

	memset(page, 0, sizeof(page));
	len = snprintf((char *)page, sizeof(page),
	    "file_%03u content\n", file_idx);
	if (len < 0)
		return -1;

	return write_blk(fd, blk, page, sizeof(page));
}

/* ------------------------------------------------------------------ */
/* update_bmt_pages -- create/update all BMT pages with mcells        */
/* ------------------------------------------------------------------ */

static int
update_bmt_pages(int fd, uint32_t bmt_blk)
{
	advfs_bmt_page_t  pages[TOTAL_BMT_PAGES];
	uint32_t          pg, i;
	uint32_t          tag_num;
	uint32_t          bmt_pg, bmt_cell;
	uint64_t          mtime;

	/* Read existing page 0 */
	if (read_blk(fd, bmt_blk, &pages[0], sizeof(pages[0])) != 0)
		return -1;
	if (advfs_bmt_page_validate(&pages[0]) != ADVFS_E_OK) {
		fprintf(stderr, "populate: BMT page 0 validate failed\n");
		return -1;
	}

	/* Verify mkfs created root dir in cell 1 */
	if (pages[0].bsMCA[1].tag.num != TAG_ROOTDIR) {
		fprintf(stderr,
		    "populate: BMT cell 1 not root dir"
		    " (old mkfs? run new mkfs first)\n");
		return -1;
	}

	/* Initialize pages 1..N-1 as fresh BMT pages */
	for (pg = 1; pg < TOTAL_BMT_PAGES; pg++)
		init_bmt_page(&pages[pg], pg);

	/*
	 * Add mcells for all new tags (3 through TAG_BULK_LAST).
	 * Each tag gets a unique mtime offset from MTIME_BASE.
	 */
	mtime = MTIME_BASE;

	/* Tag 3: hello.txt */
	tag_to_bmt(TAG_HELLO, &bmt_pg, &bmt_cell);
	add_file_mcell(&pages[bmt_pg], bmt_cell, TAG_HELLO,
	    DATA_BLK_HELLO, 1, S_IFREG | 0644U, 1,
	    14, TAG_ROOTDIR, mtime);
	mtime += MTIME_STEP;

	/* Tag 4: readme.txt */
	tag_to_bmt(TAG_README, &bmt_pg, &bmt_cell);
	add_file_mcell(&pages[bmt_pg], bmt_cell, TAG_README,
	    DATA_BLK_README, 1, S_IFREG | 0644U, 1,
	    29, TAG_ROOTDIR, mtime);
	mtime += MTIME_STEP;

	/* Tag 5: numbers.dat */
	tag_to_bmt(TAG_NUMBERS, &bmt_pg, &bmt_cell);
	add_file_mcell(&pages[bmt_pg], bmt_cell, TAG_NUMBERS,
	    DATA_BLK_NUMBERS, 1, S_IFREG | 0644U, 1,
	    292, TAG_ROOTDIR, mtime);
	mtime += MTIME_STEP;

	/* Tag 6: subdir/ -- nlink=4 (self + . + nested + nested/deep? no:
	 * nlink = 2 (. + ..) + count_of_child_dirs.
	 * subdir has one child dir (nested), so nlink=3. */
	tag_to_bmt(TAG_SUBDIR, &bmt_pg, &bmt_cell);
	add_file_mcell(&pages[bmt_pg], bmt_cell, TAG_SUBDIR,
	    DATA_BLK_SUBDIR, 1, S_IFDIR | 0755U, 3,
	    ADVFS_PGSZ, TAG_ROOTDIR, mtime);
	mtime += MTIME_STEP;

	/* Tag 7: link.txt -> "hello.txt" (symlink) */
	tag_to_bmt(TAG_SYMLINK, &bmt_pg, &bmt_cell);
	add_file_mcell(&pages[bmt_pg], bmt_cell, TAG_SYMLINK,
	    DATA_BLK_SYMLINK, 1, S_IFLNK | 0777U, 1,
	    9, TAG_ROOTDIR, mtime);	/* strlen("hello.txt") = 9 */
	mtime += MTIME_STEP;

	/* Tag 8: bigfile.dat (3 pages = 24576 bytes) */
	tag_to_bmt(TAG_BIGFILE, &bmt_pg, &bmt_cell);
	add_file_mcell(&pages[bmt_pg], bmt_cell, TAG_BIGFILE,
	    DATA_BLK_BIGFILE, BIGFILE_PAGES, S_IFREG | 0644U, 1,
	    (int64_t)BIGFILE_PAGES * ADVFS_PGSZ,
	    TAG_ROOTDIR, mtime);
	mtime += MTIME_STEP;

	/* Tag 9: subdir/nested/ -- nlink=3 (. + .. + deep) */
	tag_to_bmt(TAG_NESTED, &bmt_pg, &bmt_cell);
	add_file_mcell(&pages[bmt_pg], bmt_cell, TAG_NESTED,
	    DATA_BLK_NESTED, 1, S_IFDIR | 0755U, 3,
	    ADVFS_PGSZ, TAG_SUBDIR, mtime);
	mtime += MTIME_STEP;

	/* Tag 10: subdir/nested/deep/ -- nlink=2 (. + ..) */
	tag_to_bmt(TAG_DEEP, &bmt_pg, &bmt_cell);
	add_file_mcell(&pages[bmt_pg], bmt_cell, TAG_DEEP,
	    DATA_BLK_DEEP, 1, S_IFDIR | 0755U, 2,
	    ADVFS_PGSZ, TAG_NESTED, mtime);
	mtime += MTIME_STEP;

	/* Tag 11: subdir/nested/testfile.txt */
	tag_to_bmt(TAG_NESTED_FILE, &bmt_pg, &bmt_cell);
	add_file_mcell(&pages[bmt_pg], bmt_cell, TAG_NESTED_FILE,
	    DATA_BLK_NESTED_FILE, 1, S_IFREG | 0644U, 1,
	    22, TAG_NESTED, mtime);
	mtime += MTIME_STEP;

	/* Tags 12..121: file_000.dat .. file_109.dat */
	for (i = 0; i < TAG_BULK_COUNT; i++) {
		char name[32];

		tag_num = TAG_BULK_FIRST + i;
		tag_to_bmt(tag_num, &bmt_pg, &bmt_cell);

		snprintf(name, sizeof(name), "file_%03u.dat", i);
		(void)name;  /* name only used for directory entries */

		add_file_mcell(&pages[bmt_pg], bmt_cell, tag_num,
		    DATA_BLK_BULK_FIRST + i, 1, S_IFREG | 0644U, 1,
		    18, TAG_ROOTDIR, mtime);
		mtime += MTIME_STEP;
	}

	/*
	 * Update root dir mcell (cell 1, page 0):
	 * nlink = 2 (. + ..) + 1 (subdir) = 3
	 */
	{
		advfs_fs_stat_t *rst;

		rst = (advfs_fs_stat_t *)(uintptr_t)find_record(
		    &pages[0].bsMCA[1], ADVFS_BMTR_FS_STAT);
		if (rst != NULL)
			rst->advfs_st_nlink = ADVFS_W32(3);
	}

	/* Update free cell counts and chain heads for all pages */
	for (pg = 0; pg < TOTAL_BMT_PAGES; pg++) {
		uint32_t used = 0;
		uint32_t first_free = ADVFS_BSPG_CELLS; /* sentinel */

		for (i = 0; i < ADVFS_BSPG_CELLS; i++) {
			if (pages[pg].bsMCA[i].tag.num != 0 ||
			    pages[pg].bsMCA[i].tag.seq != 0)
				used++;
			else if (first_free == ADVFS_BSPG_CELLS)
				first_free = i;
		}
		pages[pg].freeMcellCnt = ADVFS_BSPG_CELLS - used;
		if (first_free < ADVFS_BSPG_CELLS) {
			pages[pg].nextfreeMCId.cell = first_free;
			pages[pg].nextfreeMCId.page = pg;
		} else {
			pages[pg].nextfreeMCId.cell = 0;
			pages[pg].nextfreeMCId.page = 0;
		}
	}

	/* Write all pages and validate */
	for (pg = 0; pg < TOTAL_BMT_PAGES; pg++) {
		advfs_bmt_page_t verify;

		if (write_blk(fd, bmt_blk + pg, &pages[pg],
		    sizeof(pages[pg])) != 0)
			return -1;
		if (read_blk(fd, bmt_blk + pg, &verify,
		    sizeof(verify)) != 0)
			return -1;
		if (advfs_bmt_page_validate(&verify) != ADVFS_E_OK) {
			fprintf(stderr,
			    "populate: BMT page %u validate"
			    " failed after write\n", pg);
			return -1;
		}
		fprintf(stderr,
		    "populate: BMT page %u written"
		    " (freeMcellCnt=%u)\n",
		    pg, verify.freeMcellCnt);
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* update_tagdir -- allocate slots for all new tags                   */
/* ------------------------------------------------------------------ */

static int
update_tagdir(int fd, uint32_t tagdir_blk)
{
	advfs_tdir_pg_t tdir;
	advfs_tdir_pg_t verify;
	uint32_t        t, bmt_pg, bmt_cell;

	if (read_blk(fd, tagdir_blk, &tdir, sizeof(tdir)) != 0)
		return -1;
	if (advfs_tdir_pg_hdr_validate(&tdir.tpPgHdr) != ADVFS_E_OK) {
		fprintf(stderr, "populate: tagdir page 0 validate failed\n");
		return -1;
	}

	/* Verify slot 2 (root dir) is already allocated by mkfs */
	if (!(tdir.tMapA[TAG_ROOTDIR].u.inuse.seqNo & ADVFS_TD_IN_USE)) {
		fprintf(stderr,
		    "populate: tagdir slot 2 not allocated"
		    " (old mkfs? run new mkfs first)\n");
		return -1;
	}

	/* Allocate slots for tags 3 through TAG_BULK_LAST */
	for (t = TAG_HELLO; t <= TAG_BULK_LAST; t++) {
		tag_to_bmt(t, &bmt_pg, &bmt_cell);

		tdir.tMapA[t].u.inuse.seqNo =
		    (uint16_t)(ADVFS_TD_IN_USE | t);
		tdir.tMapA[t].u.inuse.vdIndex = 1;
		tdir.tMapA[t].u.inuse.bfMCId.page = bmt_pg;
		tdir.tMapA[t].u.inuse.bfMCId.cell = bmt_cell;
	}

	tdir.tpPgHdr.numAllocTMaps = TAG_BULK_LAST;
	tdir.tpPgHdr.nextFreeMap   = TAG_BULK_LAST + 1U;
	tdir.tMapA[0].u.anchor.freeListHead = TAG_BULK_LAST + 1U;

	if (write_blk(fd, tagdir_blk, &tdir, sizeof(tdir)) != 0)
		return -1;

	if (read_blk(fd, tagdir_blk, &verify, sizeof(verify)) != 0)
		return -1;
	if (advfs_tdir_pg_hdr_validate(&verify.tpPgHdr) != ADVFS_E_OK) {
		fprintf(stderr,
		    "populate: tagdir page 0 validate"
		    " failed after write\n");
		return -1;
	}
	fprintf(stderr,
	    "populate: tagdir page 0 updated"
	    " (slots 2-%u allocated, numAllocTMaps=%u)\n",
	    TAG_BULK_LAST, verify.tpPgHdr.numAllocTMaps);
	return 0;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int
main(int argc, char *argv[])
{
	char        *imgpath;
	advfs_dom_t  dom;
	int          fd;
	uint32_t     bmt_blk, tagdir_blk, rootdir_blk;
	uint32_t     i;

	/*
	 * Root directory entries: ., .., then all files and subdirs.
	 * Each entry is ~24-32 bytes; 8180 usable bytes per page.
	 * ~120 entries × ~28 bytes = ~3360 bytes.  Fits in one page.
	 */
	dir_entry_spec_t rootdir_entries[256];
	uint32_t         rootdir_count = 0;

	/* Subdirectory entries */
	static const dir_entry_spec_t subdir_entries[] = {
		{ TAG_SUBDIR,  "."      },
		{ TAG_ROOTDIR, ".."     },
		{ TAG_NESTED,  "nested" },
		{ 0, NULL }
	};
	static const dir_entry_spec_t nested_entries[] = {
		{ TAG_NESTED,  "."            },
		{ TAG_SUBDIR,  ".."           },
		{ TAG_DEEP,    "deep"         },
		{ TAG_NESTED_FILE, "testfile.txt" },
		{ 0, NULL }
	};
	static const dir_entry_spec_t deep_entries[] = {
		{ TAG_DEEP,    "." },
		{ TAG_NESTED,  ".." },
		{ 0, NULL }
	};

	if (argc != 2) {
		fprintf(stderr, "usage: advfsimg-populate <image>\n");
		return 2;
	}
	imgpath = argv[1];

	/* No message may go into the volume */
	if (!advfs_io_posix_std())
		return 1;
	/* This also keeps other programs out */
	if (advfs_dom_open(&dom, &imgpath, 1, ADVFS_DOM_RW) != ADVFS_E_OK)
		return 1;
	fd = dom.vol[0].fd;

	/* 0. Is there room, and where are the directories? */
	if (!is_new(&dom) ||
	    get_layout(fd, &bmt_blk, &tagdir_blk, &rootdir_blk) != 0)
		goto fail;

	fprintf(stderr,
	    "populate: image %s (bmt_blk=%u tagdir_blk=%u)\n",
	    imgpath, bmt_blk, tagdir_blk);

	/* 1. Create/update all BMT pages with mcells */
	if (update_bmt_pages(fd, bmt_blk) != 0)
		goto fail;

	/* 2. Update tagdir with all new tag slots */
	if (update_tagdir(fd, tagdir_blk) != 0)
		goto fail;

	/* 3. Build root directory entries */
	rootdir_entries[rootdir_count++] =
	    (dir_entry_spec_t){ TAG_ROOTDIR, "." };
	rootdir_entries[rootdir_count++] =
	    (dir_entry_spec_t){ TAG_ROOTDIR, ".." };
	rootdir_entries[rootdir_count++] =
	    (dir_entry_spec_t){ TAG_HELLO, "hello.txt" };
	rootdir_entries[rootdir_count++] =
	    (dir_entry_spec_t){ TAG_README, "readme.txt" };
	rootdir_entries[rootdir_count++] =
	    (dir_entry_spec_t){ TAG_NUMBERS, "numbers.dat" };
	rootdir_entries[rootdir_count++] =
	    (dir_entry_spec_t){ TAG_SUBDIR, "subdir" };
	rootdir_entries[rootdir_count++] =
	    (dir_entry_spec_t){ TAG_SYMLINK, "link.txt" };
	rootdir_entries[rootdir_count++] =
	    (dir_entry_spec_t){ TAG_BIGFILE, "bigfile.dat" };

	/* 110 bulk files */
	{
		static char bulk_names[TAG_BULK_COUNT][16];
		for (i = 0; i < TAG_BULK_COUNT; i++) {
			snprintf(bulk_names[i], sizeof(bulk_names[i]),
			    "file_%03u.dat", i);
			rootdir_entries[rootdir_count++] =
			    (dir_entry_spec_t){
			    TAG_BULK_FIRST + i, bulk_names[i] };
		}
	}
	rootdir_entries[rootdir_count] =
	    (dir_entry_spec_t){ 0, NULL };

	/* 4. Write hello.txt */
	if (write_text_file(fd, DATA_BLK_HELLO,
	    "Hello, AdvFS!\n") != 0)
		goto fail;

	/* 5. Write readme.txt */
	if (write_text_file(fd, DATA_BLK_README,
	    "This is readme.txt on AdvFS.\n") != 0)
		goto fail;

	/* 6. Write numbers.dat */
	if (write_numbers_file(fd, DATA_BLK_NUMBERS) != 0)
		goto fail;

	/* 7. Write subdir directory page */
	if (write_dir_page(fd, DATA_BLK_SUBDIR, subdir_entries,
	    3) != 0)
		goto fail;

	/* 8. Write symlink data (target path as inline content) */
	if (write_text_file(fd, DATA_BLK_SYMLINK,
	    "hello.txt") != 0)
		goto fail;

	/* 9. Write bigfile.dat (3 pages) */
	if (write_bigfile(fd, DATA_BLK_BIGFILE, BIGFILE_PAGES) != 0)
		goto fail;
	fprintf(stderr,
	    "populate: bigfile.dat written (blocks %u-%u, %u bytes)\n",
	    DATA_BLK_BIGFILE, DATA_BLK_BIGFILE + BIGFILE_PAGES - 1,
	    BIGFILE_PAGES * ADVFS_PGSZ);

	/* 10. Write nested dir pages */
	if (write_dir_page(fd, DATA_BLK_NESTED, nested_entries, 4) != 0)
		goto fail;
	if (write_dir_page(fd, DATA_BLK_DEEP, deep_entries, 2) != 0)
		goto fail;

	/* 11. Write testfile.txt in nested dir */
	if (write_text_file(fd, DATA_BLK_NESTED_FILE,
	    "nested test file here\n") != 0)
		goto fail;

	/* 12. Write 110 bulk files */
	for (i = 0; i < TAG_BULK_COUNT; i++) {
		if (write_bulk_file(fd, DATA_BLK_BULK_FIRST + i, i) != 0)
			goto fail;
	}
	fprintf(stderr,
	    "populate: %u bulk files written (blocks %u-%u)\n",
	    TAG_BULK_COUNT, DATA_BLK_BULK_FIRST,
	    DATA_BLK_BULK_FIRST + TAG_BULK_COUNT - 1);

	/* The names come last, when everything that they lead to is there */
	if (fsync(fd) != 0) {
		perror("fsync");
		goto fail;
	}
	if (write_dir_page(fd, rootdir_blk, rootdir_entries,
	    rootdir_count) != 0)
		goto fail;
	fprintf(stderr,
	    "populate: root directory written (block %u, %u entries)\n",
	    rootdir_blk, rootdir_count);
	if (fsync(fd) != 0) {
		perror("fsync");
		goto fail;
	}

	advfs_dom_close(&dom);
	fprintf(stderr,
	    "populate: done — %u files/dirs added to %s\n"
	    "  (original: hello.txt, readme.txt, numbers.dat, subdir/)\n"
	    "  (new: link.txt, bigfile.dat, nested dirs, %u bulk files)\n",
	    TOTAL_NEW_TAGS, imgpath, TAG_BULK_COUNT);
	return 0;

fail:
	advfs_dom_close(&dom);
	return 1;
}
