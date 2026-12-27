/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_ods -- AdvFS on-disk structure unit tests (spec_001)
 *
 * Tests:
 *   1. Struct sizes match the on-disk layout (runtime confirmation
 *      of the compile-time ADVFS_STATIC_ASSERT checks in ods.h).
 *   2. advfs_bmt_page_validate() accepts valid versions (3 and 4)
 *      and rejects invalid ones (0, 2, 5, 31).
 *   3. advfs_vol_attr_validate() accepts valid attributes and rejects
 *      bad vdIndex, zero vdBlkCnt, and oversized vdBlkCnt.
 *
 * Exits 0 on all-pass, 1 on any failure.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/ods.h"
#include "advfs/ods_dir.h"
#include "advfs/ods_log.h"
#include "advfs/ods_validate.h"

static int g_errors = 0;

#define CHECK(cond, msg)	do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL [line %d]: %s\n", __LINE__, (msg)); \
		g_errors++; \
	} \
} while (0)

/* ------------------------------------------------------------------ */
static void
test_struct_sizes(void)
{
	CHECK(sizeof(advfs_mcell_id_t) == 4,   "sizeof advfs_mcell_id_t == 4");
	CHECK(sizeof(advfs_tag_t) == 8,        "sizeof advfs_tag_t == 8");
	CHECK(sizeof(advfs_domain_id_t) == 8,  "sizeof advfs_domain_id_t == 8");
	CHECK(sizeof(advfs_lsn_t) == 4,        "sizeof advfs_lsn_t == 4");
	CHECK(sizeof(advfs_mcell_rec_t) == 4,  "sizeof advfs_mcell_rec_t == 4");
	CHECK(sizeof(advfs_mcell_t) == 292,    "sizeof advfs_mcell_t == 292");
	CHECK(sizeof(advfs_bmt_page_t) == 8192,"sizeof advfs_bmt_page_t == 8192");
	CHECK(sizeof(advfs_vol_attr_t) == 36,  "sizeof advfs_vol_attr_t == 36");
	CHECK(sizeof(advfs_domain_attr_t) == 20,
	    "sizeof advfs_domain_attr_t == 20");
	CHECK(sizeof(advfs_domain_mattr_t) == 48,
	    "sizeof advfs_domain_mattr_t == 48");
	CHECK(sizeof(advfs_extent_t) == 8,     "sizeof advfs_extent_t == 8");
	CHECK(sizeof(advfs_del_link_t) == 8,   "sizeof advfs_del_link_t == 8");
	CHECK(sizeof(advfs_del_rst_t) == 18,   "sizeof advfs_del_rst_t == 18");
	CHECK(sizeof(advfs_prim_xt_t) == 20,   "sizeof advfs_prim_xt_t == 20");
	CHECK(sizeof(advfs_extent_rec_t) == 74,"sizeof advfs_extent_rec_t == 74");
	/* spec_002 */
	CHECK(sizeof(advfs_uuid_t) == 16,      "sizeof advfs_uuid_t == 16");
	CHECK(sizeof(advfs_domain_root_t) == 64,"sizeof advfs_domain_root_t == 64");
	/* spec_003 */
	CHECK(sizeof(advfs_vol_member_t) == 32,"sizeof advfs_vol_member_t == 32");
	/* spec_004 */
	CHECK(sizeof(advfs_bfset_id_t) == 16,  "sizeof advfs_bfset_id_t == 16");
	CHECK(sizeof(advfs_frag_grp_t) == 8,   "sizeof advfs_frag_grp_t == 8");
	CHECK(sizeof(advfs_fileset_entry_t) == 216,
	    "sizeof advfs_fileset_entry_t == 216");
	/* spec_005 */
	CHECK(sizeof(advfs_tag_record_t) == 8,   "sizeof advfs_tag_record_t == 8");
	CHECK(sizeof(advfs_tdir_pg_hdr_t) == 16, "sizeof advfs_tdir_pg_hdr_t == 16");
	CHECK(sizeof(advfs_tdir_pg_t) == 8192,   "sizeof advfs_tdir_pg_t == 8192");
	/* spec_006 */
	CHECK(sizeof(advfs_dir_entry_t) == 263,  "sizeof advfs_dir_entry_t == 263");
	CHECK(sizeof(advfs_dir_block_t) == 12,   "sizeof advfs_dir_block_t == 12");
	CHECK(ADVFS_DIR_BLOCK_OFF == 8180,       "ADVFS_DIR_BLOCK_OFF == 8180");
	/* spec_007 */
	CHECK(sizeof(advfs_log_rec_addr_t) == 8,  "sizeof advfs_log_rec_addr_t == 8");
	CHECK(sizeof(advfs_log_pg_hdr_t) == 32,   "sizeof advfs_log_pg_hdr_t == 32");
	CHECK(sizeof(advfs_log_pg_trlr_t) == 72,  "sizeof advfs_log_pg_trlr_t == 72");
	CHECK(sizeof(advfs_log_pg_t) == 8192,     "sizeof advfs_log_pg_t == 8192");
	CHECK(sizeof(advfs_log_rec_hdr_t) == 48,  "sizeof advfs_log_rec_hdr_t == 48");
	/* spec_007 aliases */
	CHECK(sizeof(advfs_log_header_t) == 32,   "sizeof advfs_log_header_t == 32");
	CHECK(sizeof(advfs_log_rec_t) == 48,      "sizeof advfs_log_rec_t == 48");
}

/* ------------------------------------------------------------------ */
static void
test_bmt_page_validate(void)
{
	advfs_bmt_page_t pg;

	memset(&pg, 0, sizeof(pg));

	/* Valid ODS versions */
	pg.megaVersion = 3;
	pg.freeMcellCnt = 0;
	CHECK(advfs_bmt_page_validate(&pg) == ADVFS_E_OK,
	    "megaVersion=3 should be valid");

	pg.megaVersion = 4;
	CHECK(advfs_bmt_page_validate(&pg) == ADVFS_E_OK,
	    "megaVersion=4 should be valid");

	/* Invalid: version 0 */
	pg.megaVersion = 0;
	CHECK(advfs_bmt_page_validate(&pg) == ADVFS_E_BAD_VERSION,
	    "megaVersion=0 should be ADVFS_E_BAD_VERSION");

	/* Invalid: version 1 (field-test only, never in production) */
	pg.megaVersion = 1;
	CHECK(advfs_bmt_page_validate(&pg) == ADVFS_E_BAD_VERSION,
	    "megaVersion=1 should be ADVFS_E_BAD_VERSION");

	/* Invalid: version 2 (pre-v3 domain) */
	pg.megaVersion = 2;
	CHECK(advfs_bmt_page_validate(&pg) == ADVFS_E_BAD_VERSION,
	    "megaVersion=2 should be ADVFS_E_BAD_VERSION");

	/* Invalid: version 5 (past LAST_VALID_FS_VERSION) */
	pg.megaVersion = 5;
	CHECK(advfs_bmt_page_validate(&pg) == ADVFS_E_BAD_VERSION,
	    "megaVersion=5 should be ADVFS_E_BAD_VERSION");

	/* Invalid: version 31 (max 5-bit value) */
	pg.megaVersion = 31;
	CHECK(advfs_bmt_page_validate(&pg) == ADVFS_E_BAD_VERSION,
	    "megaVersion=31 should be ADVFS_E_BAD_VERSION");

	/* Invalid: freeMcellCnt > ADVFS_BSPG_CELLS */
	pg.megaVersion = 4;
	pg.freeMcellCnt = ADVFS_BSPG_CELLS + 1;
	CHECK(advfs_bmt_page_validate(&pg) == ADVFS_E_CORRUPT,
	    "freeMcellCnt overflow should be ADVFS_E_CORRUPT");

	/* Valid: freeMcellCnt == ADVFS_BSPG_CELLS (fresh empty page) */
	pg.freeMcellCnt = ADVFS_BSPG_CELLS;
	CHECK(advfs_bmt_page_validate(&pg) == ADVFS_E_OK,
	    "freeMcellCnt==BSPG_CELLS should be valid");

	/* NULL pointer */
	CHECK(advfs_bmt_page_validate(NULL) == ADVFS_E_CORRUPT,
	    "NULL should be ADVFS_E_CORRUPT");
}

/* ------------------------------------------------------------------ */
static void
test_vol_attr_validate(void)
{
	advfs_vol_attr_t v;

	memset(&v, 0, sizeof(v));
	v.vdIndex = 1;
	v.vdBlkCnt = 65536;

	/* Valid base case */
	CHECK(advfs_vol_attr_validate(&v, 0) == ADVFS_E_OK,
	    "valid vol attr should pass");

	/* Valid: vdIndex at max */
	v.vdIndex = ADVFS_MAX_VDI;
	CHECK(advfs_vol_attr_validate(&v, 0) == ADVFS_E_OK,
	    "vdIndex=ADVFS_MAX_VDI should be valid");

	/* Invalid: vdIndex == 0 */
	v.vdIndex = 0;
	CHECK(advfs_vol_attr_validate(&v, 0) == ADVFS_E_CORRUPT,
	    "vdIndex=0 should be ADVFS_E_CORRUPT");

	/* Invalid: vdIndex > ADVFS_MAX_VDI */
	v.vdIndex = ADVFS_MAX_VDI + 1;
	CHECK(advfs_vol_attr_validate(&v, 0) == ADVFS_E_CORRUPT,
	    "vdIndex > ADVFS_MAX_VDI should be ADVFS_E_CORRUPT");

	/* Invalid: vdBlkCnt == 0 */
	v.vdIndex = 1;
	v.vdBlkCnt = 0;
	CHECK(advfs_vol_attr_validate(&v, 0) == ADVFS_E_CORRUPT,
	    "vdBlkCnt=0 should be ADVFS_E_CORRUPT");

	/* Invalid: vdBlkCnt exceeds vol_size_blks */
	v.vdBlkCnt = 65536;
	CHECK(advfs_vol_attr_validate(&v, 32768) == ADVFS_E_SIZE_OVERFLOW,
	    "vdBlkCnt > vol_size_blks should be ADVFS_E_SIZE_OVERFLOW");

	/* Valid: vdBlkCnt == vol_size_blks (exact fit) */
	CHECK(advfs_vol_attr_validate(&v, 65536) == ADVFS_E_OK,
	    "vdBlkCnt==vol_size_blks should be valid");

	/* Skipped when vol_size_blks == 0 (unknown size) */
	v.vdBlkCnt = 0xFFFFFFFFU;
	v.vdIndex = 1;
	CHECK(advfs_vol_attr_validate(&v, 0) == ADVFS_E_OK,
	    "vol_size_blks=0 should skip size check");

	/* NULL pointer */
	CHECK(advfs_vol_attr_validate(NULL, 0) == ADVFS_E_CORRUPT,
	    "NULL should be ADVFS_E_CORRUPT");
}

/* ------------------------------------------------------------------ */
static void
test_vol_member_validate(void)
{
	advfs_vol_member_t m;

	memset(&m, 0, sizeof(m));
	m.vdIndex    = 1;
	m.state      = ADVFS_VD_MOUNTED;
	m.vdBlkCnt   = 65536;
	m.stgCluster = 1;

	/* Valid base case */
	CHECK(advfs_vol_member_validate(&m, 0) == ADVFS_E_OK,
	    "valid vol member should pass");

	/* Valid: vdIndex at max */
	m.vdIndex = ADVFS_MAX_VDI;
	CHECK(advfs_vol_member_validate(&m, 0) == ADVFS_E_OK,
	    "vdIndex=ADVFS_MAX_VDI should be valid");

	/* Invalid: vdIndex == 0 */
	m.vdIndex = 0;
	CHECK(advfs_vol_member_validate(&m, 0) == ADVFS_E_CORRUPT,
	    "vdIndex=0 should be ADVFS_E_CORRUPT");

	/* Invalid: vdIndex > ADVFS_MAX_VDI */
	m.vdIndex = ADVFS_MAX_VDI + 1;
	CHECK(advfs_vol_member_validate(&m, 0) == ADVFS_E_CORRUPT,
	    "vdIndex > ADVFS_MAX_VDI should be ADVFS_E_CORRUPT");

	/* Valid: all state values 0-4 */
	m.vdIndex = 1;
	m.state = ADVFS_VD_VIRGIN;
	CHECK(advfs_vol_member_validate(&m, 0) == ADVFS_E_OK,
	    "state=ADVFS_VD_VIRGIN should be valid");
	m.state = ADVFS_VD_DISMOUNTED;
	CHECK(advfs_vol_member_validate(&m, 0) == ADVFS_E_OK,
	    "state=ADVFS_VD_DISMOUNTED should be valid");
	m.state = ADVFS_VD_ZOMBIE;
	CHECK(advfs_vol_member_validate(&m, 0) == ADVFS_E_OK,
	    "state=ADVFS_VD_ZOMBIE should be valid");

	/* Invalid: state > ADVFS_VD_STATE_MAX */
	m.state = ADVFS_VD_STATE_MAX + 1;
	CHECK(advfs_vol_member_validate(&m, 0) == ADVFS_E_CORRUPT,
	    "state > STATE_MAX should be ADVFS_E_CORRUPT");

	/* Invalid: vdBlkCnt == 0 */
	m.state    = ADVFS_VD_MOUNTED;
	m.vdBlkCnt = 0;
	CHECK(advfs_vol_member_validate(&m, 0) == ADVFS_E_CORRUPT,
	    "vdBlkCnt=0 should be ADVFS_E_CORRUPT");

	/* Invalid: stgCluster == 0 */
	m.vdBlkCnt   = 65536;
	m.stgCluster = 0;
	CHECK(advfs_vol_member_validate(&m, 0) == ADVFS_E_CORRUPT,
	    "stgCluster=0 should be ADVFS_E_CORRUPT");

	/* Invalid: vdBlkCnt exceeds vol_size_blks */
	m.stgCluster = 1;
	CHECK(advfs_vol_member_validate(&m, 32768) == ADVFS_E_SIZE_OVERFLOW,
	    "vdBlkCnt > vol_size_blks should be ADVFS_E_SIZE_OVERFLOW");

	/* Valid: exact fit */
	CHECK(advfs_vol_member_validate(&m, 65536) == ADVFS_E_OK,
	    "vdBlkCnt==vol_size_blks should be valid");

	/* Skipped when vol_size_blks == 0 */
	m.vdBlkCnt = 0xFFFFFFFFU;
	CHECK(advfs_vol_member_validate(&m, 0) == ADVFS_E_OK,
	    "vol_size_blks=0 should skip size check");

	/* NULL pointer */
	CHECK(advfs_vol_member_validate(NULL, 0) == ADVFS_E_CORRUPT,
	    "NULL should be ADVFS_E_CORRUPT");
}

/* ------------------------------------------------------------------ */
/* Helper: build a valid advfs_domain_root_t with correct CRC         */
/* ------------------------------------------------------------------ */
static void
make_domain_root(advfs_domain_root_t *r)
{
	memset(r, 0, sizeof(*r));
	r->magic       = MSFS_MAGIC;
	r->ods_version = BFD_ODS_LAST_VERSION;
	r->domain_id.tv_sec  = 1700000000;
	r->domain_id.tv_usec = 42;
	r->rbmt_blk    = MSFS_RESERVED_BLKS;
	r->vd_count    = 1;
	r->crc32c      = advfs_crc32c(r,
	    offsetof(advfs_domain_root_t, crc32c));
}

/* ------------------------------------------------------------------ */
static void
test_domain_root_validate(void)
{
	advfs_domain_root_t r;
	uint32_t saved;

	/* Valid base case */
	make_domain_root(&r);
	CHECK(advfs_domain_root_validate(&r) == ADVFS_E_OK,
	    "valid domain root should pass");

	/* Invalid: ods_version == 3, only Tru64 made those */
	r.ods_version = 3;
	r.crc32c = advfs_crc32c(&r, offsetof(advfs_domain_root_t, crc32c));
	CHECK(advfs_domain_root_validate(&r) == ADVFS_E_BAD_VERSION,
	    "ods_version=3 should be ADVFS_E_BAD_VERSION");

	/* Legacy image: magic == 0 (bzero'd fake-sb, no domain_root written) */
	make_domain_root(&r);
	r.magic = 0x00000000U;
	r.crc32c = advfs_crc32c(&r, offsetof(advfs_domain_root_t, crc32c));
	CHECK(advfs_domain_root_validate(&r) == ADVFS_E_LEGACY_IMAGE,
	    "magic=0 should be ADVFS_E_LEGACY_IMAGE");

	/* Invalid: wrong magic (non-zero, non-MSFS) */
	make_domain_root(&r);
	r.magic = 0xDEADBEEFU;
	r.crc32c = advfs_crc32c(&r, offsetof(advfs_domain_root_t, crc32c));
	CHECK(advfs_domain_root_validate(&r) == ADVFS_E_BAD_MAGIC,
	    "wrong magic should be ADVFS_E_BAD_MAGIC");

	/* Invalid: ods_version == 0 */
	make_domain_root(&r);
	r.ods_version = 0;
	r.crc32c = advfs_crc32c(&r, offsetof(advfs_domain_root_t, crc32c));
	CHECK(advfs_domain_root_validate(&r) == ADVFS_E_BAD_VERSION,
	    "ods_version=0 should be ADVFS_E_BAD_VERSION");

	/* Invalid: ods_version == 5 */
	make_domain_root(&r);
	r.ods_version = 5;
	r.crc32c = advfs_crc32c(&r, offsetof(advfs_domain_root_t, crc32c));
	CHECK(advfs_domain_root_validate(&r) == ADVFS_E_BAD_VERSION,
	    "ods_version=5 should be ADVFS_E_BAD_VERSION");

	/* Invalid: rbmt_blk wrong */
	make_domain_root(&r);
	r.rbmt_blk = 64;
	r.crc32c = advfs_crc32c(&r, offsetof(advfs_domain_root_t, crc32c));
	CHECK(advfs_domain_root_validate(&r) == ADVFS_E_CORRUPT,
	    "wrong rbmt_blk should be ADVFS_E_CORRUPT");

	/* Invalid: CRC mismatch (flip one byte after computing CRC) */
	make_domain_root(&r);
	saved = r.crc32c;
	r.crc32c = saved ^ 1U;
	CHECK(advfs_domain_root_validate(&r) == ADVFS_E_BAD_CHECKSUM,
	    "CRC mismatch should be ADVFS_E_BAD_CHECKSUM");

	/* Invalid: corrupt a data byte, leave CRC stale */
	make_domain_root(&r);
	r.vd_count = 99;
	/* crc32c not updated -> mismatch */
	CHECK(advfs_domain_root_validate(&r) == ADVFS_E_BAD_CHECKSUM,
	    "stale CRC after data change should be ADVFS_E_BAD_CHECKSUM");

	/* NULL pointer */
	CHECK(advfs_domain_root_validate(NULL) == ADVFS_E_CORRUPT,
	    "NULL should be ADVFS_E_CORRUPT");
}

/* ------------------------------------------------------------------ */
static void
test_fileset_entry_validate(void)
{
	advfs_fileset_entry_t fs;

	memset(&fs, 0, sizeof(fs));
	fs.state = ADVFS_BFS_ODS_VALID;
	/* setName: "default\0" padded with zeros — last byte is \0 */
	fs.setName[0] = 'd'; fs.setName[1] = 'e'; fs.setName[2] = 'f';
	fs.setName[3] = 'a'; fs.setName[4] = 'u'; fs.setName[5] = 'l';
	fs.setName[6] = 't'; fs.setName[7] = '\0';
	/* setName[ADVFS_BFS_NAME_SZ-1] already '\0' from memset */

	/* Valid base case */
	CHECK(advfs_fileset_entry_validate(&fs) == ADVFS_E_OK,
	    "valid fileset entry should pass");

	/* Valid: each state value */
	fs.state = ADVFS_BFS_ODS_UNKNOWN;
	CHECK(advfs_fileset_entry_validate(&fs) == ADVFS_E_OK,
	    "state=UNKNOWN should be valid");
	fs.state = ADVFS_BFS_ODS_INVALID;
	CHECK(advfs_fileset_entry_validate(&fs) == ADVFS_E_OK,
	    "state=INVALID should be valid");
	fs.state = ADVFS_BFS_ODS_DELETED;
	CHECK(advfs_fileset_entry_validate(&fs) == ADVFS_E_OK,
	    "state=DELETED should be valid");

	/* Invalid: state out of range */
	fs.state = ADVFS_BFS_STATE_MAX + 1;
	CHECK(advfs_fileset_entry_validate(&fs) == ADVFS_E_CORRUPT,
	    "state > STATE_MAX should be ADVFS_E_CORRUPT");

	/* Invalid: empty name */
	fs.state = ADVFS_BFS_ODS_VALID;
	fs.setName[0] = '\0';
	CHECK(advfs_fileset_entry_validate(&fs) == ADVFS_E_CORRUPT,
	    "empty setName should be ADVFS_E_CORRUPT");

	/* Invalid: name not NUL-terminated (last byte non-zero) */
	fs.setName[0] = 'x';
	fs.setName[ADVFS_BFS_NAME_SZ - 1] = 'x';
	CHECK(advfs_fileset_entry_validate(&fs) == ADVFS_E_CORRUPT,
	    "unterminated setName should be ADVFS_E_CORRUPT");

	/* NULL pointer */
	CHECK(advfs_fileset_entry_validate(NULL) == ADVFS_E_CORRUPT,
	    "NULL should be ADVFS_E_CORRUPT");
}

/* ------------------------------------------------------------------ */
static void
test_tag_record_validate(void)
{
	advfs_tag_record_t r;

	memset(&r, 0, sizeof(r));
	r.u.inuse.seqNo   = (uint16_t)(ADVFS_TD_IN_USE | 1U);
	r.u.inuse.vdIndex = 1;

	/* Valid in-use slot */
	CHECK(advfs_tag_record_validate(&r) == ADVFS_E_OK,
	    "valid in-use tag record should pass");

	/* Valid: vdIndex at max */
	r.u.inuse.vdIndex = (uint16_t)ADVFS_MAX_VDI;
	CHECK(advfs_tag_record_validate(&r) == ADVFS_E_OK,
	    "vdIndex=ADVFS_MAX_VDI should be valid");

	/* Invalid: ADVFS_TD_IN_USE bit clear (free slot) */
	r.u.free_slot.seqNo   = 1;
	r.u.free_slot._pad    = 0;
	r.u.free_slot.nextFreeMap = 0;
	CHECK(advfs_tag_record_validate(&r) == ADVFS_E_CORRUPT,
	    "free-list slot (IN_USE clear) should be ADVFS_E_CORRUPT");

	/* Invalid: vdIndex == 0 */
	r.u.inuse.seqNo   = (uint16_t)(ADVFS_TD_IN_USE | 1U);
	r.u.inuse.vdIndex = 0;
	CHECK(advfs_tag_record_validate(&r) == ADVFS_E_CORRUPT,
	    "vdIndex=0 should be ADVFS_E_CORRUPT");

	/* Invalid: vdIndex > ADVFS_MAX_VDI */
	r.u.inuse.vdIndex = (uint16_t)(ADVFS_MAX_VDI + 1);
	CHECK(advfs_tag_record_validate(&r) == ADVFS_E_CORRUPT,
	    "vdIndex > ADVFS_MAX_VDI should be ADVFS_E_CORRUPT");

	/* NULL pointer */
	CHECK(advfs_tag_record_validate(NULL) == ADVFS_E_CORRUPT,
	    "NULL should be ADVFS_E_CORRUPT");
}

/* ------------------------------------------------------------------ */
static void
test_tdir_pg_hdr_validate(void)
{
	advfs_tdir_pg_hdr_t h;

	memset(&h, 0, sizeof(h));
	h.currPage      = 0;
	h.nextFreeMap   = 1;
	h.numAllocTMaps = 5;
	h.numDeadTMaps  = 1;

	/* Valid base case */
	CHECK(advfs_tdir_pg_hdr_validate(&h) == ADVFS_E_OK,
	    "valid tdir page header should pass");

	/* Valid: page full (nextFreeMap == 0) */
	h.nextFreeMap = 0;
	CHECK(advfs_tdir_pg_hdr_validate(&h) == ADVFS_E_OK,
	    "nextFreeMap=0 (page full) should be valid");

	/* Valid: nextFreeMap at max */
	h.nextFreeMap = (uint16_t)ADVFS_TD_TAGS_PG;
	CHECK(advfs_tdir_pg_hdr_validate(&h) == ADVFS_E_OK,
	    "nextFreeMap=ADVFS_TD_TAGS_PG should be valid");

	/* Invalid: nextFreeMap > ADVFS_TD_TAGS_PG */
	h.nextFreeMap = (uint16_t)(ADVFS_TD_TAGS_PG + 1);
	CHECK(advfs_tdir_pg_hdr_validate(&h) == ADVFS_E_CORRUPT,
	    "nextFreeMap > ADVFS_TD_TAGS_PG should be ADVFS_E_CORRUPT");

	/* Invalid: numAllocTMaps > ADVFS_TD_TAGS_PG */
	h.nextFreeMap   = 0;
	h.numAllocTMaps = (uint16_t)(ADVFS_TD_TAGS_PG + 1);
	CHECK(advfs_tdir_pg_hdr_validate(&h) == ADVFS_E_CORRUPT,
	    "numAllocTMaps overflow should be ADVFS_E_CORRUPT");

	/* Invalid: numDeadTMaps > numAllocTMaps */
	h.numAllocTMaps = 3;
	h.numDeadTMaps  = 4;
	CHECK(advfs_tdir_pg_hdr_validate(&h) == ADVFS_E_CORRUPT,
	    "numDeadTMaps > numAllocTMaps should be ADVFS_E_CORRUPT");

	/* NULL pointer */
	CHECK(advfs_tdir_pg_hdr_validate(NULL) == ADVFS_E_CORRUPT,
	    "NULL should be ADVFS_E_CORRUPT");
}

/* ------------------------------------------------------------------ */
static void
test_dir_entry_validate(void)
{
	advfs_dir_entry_t e;

	memset(&e, 0, sizeof(e));
	e.tag_num   = 1;
	e.size      = 20;   /* min active: hdr(8)+name(1)+pad(3)+tag(8)=20 */
	e.namecount = 1;
	e.name[0]   = 'a';

	/* Valid active entry */
	CHECK(advfs_dir_entry_validate(&e) == ADVFS_E_OK,
	    "valid active entry should pass");

	/* Valid free/deleted entry (tag_num==0) with minimum size */
	e.tag_num = 0;
	e.size    = 12;
	CHECK(advfs_dir_entry_validate(&e) == ADVFS_E_OK,
	    "free entry size=12 should pass");

	/* Invalid: size too small */
	e.size = 8;
	CHECK(advfs_dir_entry_validate(&e) == ADVFS_E_CORRUPT,
	    "size=8 should be ADVFS_E_CORRUPT");

	/* Invalid: size not 4-byte aligned */
	e.size = 13;
	CHECK(advfs_dir_entry_validate(&e) == ADVFS_E_CORRUPT,
	    "size=13 (unaligned) should be ADVFS_E_CORRUPT");

	/* Invalid: namecount too large */
	e.size      = 272;
	e.namecount = ADVFS_DIR_MAX_NAME + 1;
	CHECK(advfs_dir_entry_validate(&e) == ADVFS_E_CORRUPT,
	    "namecount > MAX_NAME should be ADVFS_E_CORRUPT");

	/* Invalid: active entry below min_active size */
	e.tag_num   = 1;
	e.size      = 12;  /* < ADVFS_DIR_ENTRY_MIN_ACTIVE=20 */
	e.namecount = 1;
	CHECK(advfs_dir_entry_validate(&e) == ADVFS_E_CORRUPT,
	    "active entry size=12 should be ADVFS_E_CORRUPT");

	/* NULL pointer */
	CHECK(advfs_dir_entry_validate(NULL) == ADVFS_E_CORRUPT,
	    "NULL should be ADVFS_E_CORRUPT");
}

/* ------------------------------------------------------------------ */
static void
test_dir_block_validate(void)
{
	advfs_dir_block_t blk;

	memset(&blk, 0, sizeof(blk));
	blk.pageType         = ADVFS_DIR_PAGE_SEQ;
	blk.lastEntry_offset = 0;     /* first and only entry at offset 0 */
	blk.largestFreeSpace = 8160;

	/* Valid base case */
	CHECK(advfs_dir_block_validate(&blk) == ADVFS_E_OK,
	    "valid dir_block should pass");

	/* Valid: lastEntry_offset at max meaningful value */
	blk.lastEntry_offset = ADVFS_DIR_USABLE_SZ - 12; /* last possible */
	CHECK(advfs_dir_block_validate(&blk) == ADVFS_E_OK,
	    "lastEntry_offset near limit should pass");

	/* Invalid: wrong pageType */
	blk.lastEntry_offset = 0;
	blk.pageType = 0;
	CHECK(advfs_dir_block_validate(&blk) == ADVFS_E_CORRUPT,
	    "pageType=0 should be ADVFS_E_CORRUPT");

	/* Invalid: lastEntry_offset >= ADVFS_DIR_USABLE_SZ */
	blk.pageType         = ADVFS_DIR_PAGE_SEQ;
	blk.lastEntry_offset = ADVFS_DIR_USABLE_SZ;
	CHECK(advfs_dir_block_validate(&blk) == ADVFS_E_CORRUPT,
	    "lastEntry_offset==USABLE_SZ should be ADVFS_E_CORRUPT");

	/* Invalid: lastEntry_offset not 4-byte aligned */
	blk.lastEntry_offset = 5;
	CHECK(advfs_dir_block_validate(&blk) == ADVFS_E_CORRUPT,
	    "lastEntry_offset=5 (unaligned) should be ADVFS_E_CORRUPT");

	/* Invalid: largestFreeSpace exceeds usable area */
	blk.lastEntry_offset = 0;
	blk.largestFreeSpace = ADVFS_DIR_USABLE_SZ + 1;
	CHECK(advfs_dir_block_validate(&blk) == ADVFS_E_CORRUPT,
	    "largestFreeSpace overflow should be ADVFS_E_CORRUPT");

	/* Valid: largestFreeSpace == ADVFS_DIR_USABLE_SZ (empty page) */
	blk.largestFreeSpace = ADVFS_DIR_USABLE_SZ;
	CHECK(advfs_dir_block_validate(&blk) == ADVFS_E_OK,
	    "largestFreeSpace==USABLE_SZ should pass");

	/* NULL pointer */
	CHECK(advfs_dir_block_validate(NULL) == ADVFS_E_CORRUPT,
	    "NULL should be ADVFS_E_CORRUPT");
}

/* ------------------------------------------------------------------ */
/* Helper: build a valid advfs_log_header_t                           */
/* ------------------------------------------------------------------ */
static void
make_log_header(advfs_log_header_t *h)
{
	memset(h, 0, sizeof(*h));
	h->pgType        = ADVFS_PGT_FTXLOG;
	h->pgSafe        = ADVFS_LOG_CLEAN;
	h->curLastRec    = 12;	/* one record header worth of words */
	h->prevLastRec   = -1;	/* no previous record */
	h->firstLogRec.page   = 0;
	h->firstLogRec.offset = 0;
	h->firstLogRec.lsn.num = 2;  /* LSN_MIN */
	h->thisPageLSN.num = 2;
	h->dmnId.tv_sec  = 1700000000;
	h->dmnId.tv_usec = 0;
}

/* ------------------------------------------------------------------ */
static void
test_log_header_validate(void)
{
	advfs_log_header_t h;

	make_log_header(&h);

	/* Valid base case */
	CHECK(advfs_log_header_validate(&h) == ADVFS_E_OK,
	    "valid log header should pass");

	/* Valid: pgSafe == ADVFS_LOG_DIRTY */
	h.pgSafe = ADVFS_LOG_DIRTY;
	CHECK(advfs_log_header_validate(&h) == ADVFS_E_OK,
	    "pgSafe=DIRTY should be valid");

	/* Valid: curLastRec == -1 (empty page) */
	make_log_header(&h);
	h.curLastRec = -1;
	CHECK(advfs_log_header_validate(&h) == ADVFS_E_OK,
	    "curLastRec==-1 (empty page) should be valid");

	/* Valid: curLastRec at max (last word of data[]) */
	h.curLastRec = (int16_t)(ADVFS_DATA_WORDS_PG - 1);
	CHECK(advfs_log_header_validate(&h) == ADVFS_E_OK,
	    "curLastRec at max should be valid");

	/* Invalid: wrong pgType */
	make_log_header(&h);
	h.pgType = ADVFS_PGT_BMT;
	CHECK(advfs_log_header_validate(&h) == ADVFS_E_BAD_MAGIC,
	    "wrong pgType should be ADVFS_E_BAD_MAGIC");

	/* Invalid: pgSafe > 1 */
	make_log_header(&h);
	h.pgSafe = 2;
	CHECK(advfs_log_header_validate(&h) == ADVFS_E_CORRUPT,
	    "pgSafe=2 should be ADVFS_E_CORRUPT");

	/* Invalid: curLastRec < -1 */
	make_log_header(&h);
	h.curLastRec = -2;
	CHECK(advfs_log_header_validate(&h) == ADVFS_E_CORRUPT,
	    "curLastRec < -1 should be ADVFS_E_CORRUPT");

	/* Invalid: curLastRec >= ADVFS_DATA_WORDS_PG */
	make_log_header(&h);
	h.curLastRec = (int16_t)ADVFS_DATA_WORDS_PG;
	CHECK(advfs_log_header_validate(&h) == ADVFS_E_CORRUPT,
	    "curLastRec >= DATA_WORDS_PG should be ADVFS_E_CORRUPT");

	/* Invalid: prevLastRec < -1 */
	make_log_header(&h);
	h.prevLastRec = -2;
	CHECK(advfs_log_header_validate(&h) == ADVFS_E_CORRUPT,
	    "prevLastRec < -1 should be ADVFS_E_CORRUPT");

	/* Invalid: firstLogRec.offset >= ADVFS_DATA_WORDS_PG */
	make_log_header(&h);
	h.firstLogRec.offset = (uint16_t)ADVFS_DATA_WORDS_PG;
	CHECK(advfs_log_header_validate(&h) == ADVFS_E_CORRUPT,
	    "firstLogRec.offset out of range should be ADVFS_E_CORRUPT");

	/* NULL pointer */
	CHECK(advfs_log_header_validate(NULL) == ADVFS_E_CORRUPT,
	    "NULL should be ADVFS_E_CORRUPT");
}

/* ------------------------------------------------------------------ */
static void
test_log_iter(void)
{
	advfs_log_pg_t pg;
	advfs_log_iter_t it;
	advfs_log_rec_hdr_t *rec0, *rec1;
	const advfs_log_rec_hdr_t *r;

	memset(&pg, 0, sizeof(pg));
	pg.hdr.pgType = ADVFS_PGT_FTXLOG;
	pg.hdr.pgSafe = ADVFS_LOG_CLEAN;
	pg.hdr.curLastRec = -1;

	/* Write two minimal records into data[]. */
	rec0 = (advfs_log_rec_hdr_t *)(void *)&pg.data[0];
	rec0->wordCnt       = ADVFS_LOG_REC_HDR_WORDS;
	rec0->clientWordCnt = 0;
	rec0->lsn.num       = 2;
	rec0->segment       = 0;
	/* nextRec points to second record on same page */
	rec0->nextRec.page   = 0;
	rec0->nextRec.offset = ADVFS_LOG_REC_HDR_WORDS;
	rec0->nextRec.lsn.num = 4;

	rec1 = (advfs_log_rec_hdr_t *)(void *)&pg.data[ADVFS_LOG_REC_HDR_WORDS];
	rec1->wordCnt       = ADVFS_LOG_REC_HDR_WORDS;
	rec1->clientWordCnt = 0;
	rec1->lsn.num       = 4;
	rec1->segment       = 0;
	/* nextRec == logEndOfRecords (all-zero sentinel) */
	memset(&rec1->nextRec, 0, sizeof(rec1->nextRec));

	/* End sentinel: wordCnt == 0 at next offset */
	pg.data[2 * ADVFS_LOG_REC_HDR_WORDS] = 0;

	/* advfs_log_is_clean */
	CHECK(advfs_log_is_clean(&pg.hdr) == true,
	    "advfs_log_is_clean should return true for CLEAN page");
	pg.hdr.pgSafe = ADVFS_LOG_DIRTY;
	CHECK(advfs_log_is_clean(&pg.hdr) == false,
	    "advfs_log_is_clean should return false for DIRTY page");
	pg.hdr.pgSafe = ADVFS_LOG_CLEAN;

	/* Walk: should get two records then NULL */
	advfs_log_iter_init(&it, &pg);
	CHECK(it.done == false, "iter should not be done after init");

	r = advfs_log_iter_next(&it);
	CHECK(r != NULL,         "first iter_next should return rec0");
	CHECK(r == (const advfs_log_rec_hdr_t *)(const void *)&pg.data[0],
	    "first iter_next should point to data[0]");
	CHECK(r->lsn.num == 2,   "first rec lsn should be 2");

	r = advfs_log_iter_next(&it);
	CHECK(r != NULL,         "second iter_next should return rec1");
	CHECK(r->lsn.num == 4,   "second rec lsn should be 4");

	r = advfs_log_iter_next(&it);
	CHECK(r == NULL,         "third iter_next should return NULL (sentinel)");
	CHECK(it.done == true,   "iter should be done after sentinel");

	/* A length that wraps around must not lead back to rec0 */
	rec1->wordCnt = 0U - ADVFS_LOG_REC_HDR_WORDS;
	advfs_log_iter_init(&it, &pg);
	r = advfs_log_iter_next(&it);
	CHECK(r != NULL,         "rec0 should be there before a bad length");
	r = advfs_log_iter_next(&it);
	CHECK(r == NULL,         "a length that wraps should end the walk");

	/* NULL page: iter_next immediately returns NULL */
	advfs_log_iter_init(&it, NULL);
	CHECK(it.done == true,   "NULL page should set done=true");
	r = advfs_log_iter_next(&it);
	CHECK(r == NULL,         "iter_next on NULL-init iter should return NULL");
}

/* ------------------------------------------------------------------ */
int
main(void)
{
	printf("test_ods: running struct size checks...\n");
	test_struct_sizes();

	printf("test_ods: running advfs_bmt_page_validate()...\n");
	test_bmt_page_validate();

	printf("test_ods: running advfs_vol_attr_validate()...\n");
	test_vol_attr_validate();

	printf("test_ods: running advfs_domain_root_validate()...\n");
	test_domain_root_validate();

	printf("test_ods: running advfs_vol_member_validate()...\n");
	test_vol_member_validate();

	printf("test_ods: running advfs_fileset_entry_validate()...\n");
	test_fileset_entry_validate();

	printf("test_ods: running advfs_tag_record_validate()...\n");
	test_tag_record_validate();

	printf("test_ods: running advfs_tdir_pg_hdr_validate()...\n");
	test_tdir_pg_hdr_validate();

	printf("test_ods: running advfs_dir_entry_validate()...\n");
	test_dir_entry_validate();

	printf("test_ods: running advfs_dir_block_validate()...\n");
	test_dir_block_validate();

	printf("test_ods: running advfs_log_header_validate()...\n");
	test_log_header_validate();

	printf("test_ods: running advfs_log_iter (ods_log.h)...\n");
	test_log_iter();

	if (g_errors > 0) {
		fprintf(stderr, "test_ods: %d test(s) FAILED\n", g_errors);
		return 1;
	}
	printf("test_ods: all tests passed\n");
	return 0;
}
