/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_validate -- the validators of ods_validate.h reject bad values.
 *
 * For each structure, start with a valid one.  Values at the limit of what
 * is allowed must pass, those just behind it must be rejected.  Flip each
 * bit of the domain root, all of which its checksum covers.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "advfs/ods.h"
#include "advfs/ods_validate.h"
#include "advfs/advfs_errno.h"

static int nrun, nfail;

static void
expect(int got, int want, const char *what, int line)
{
	nrun++;
	if (got != want) {
		printf("FAIL line %d: %s: got %d, not %d\n", line, what, got,
		    want);
		nfail++;
	}
}

/* Validate a copy of base with one field changed */
#define TRY(type, call, base, field, value, want) do {			\
	type x_ = (base);						\
	const type *p = &x_;						\
	x_.field = (value);						\
	expect((call), (want), #type " " #field " = " #value, __LINE__);	\
} while (0)

static void
test_crc(void)
{
	uint8_t buf[32];

	/* RFC 3720, B.4 */
	expect(advfs_crc32c("123456789", 9) == 0xE3069283U, 1, "crc", __LINE__);
	memset(buf, 0, sizeof(buf));
	expect(advfs_crc32c(buf, 32) == 0x8A9136AAU, 1, "crc of 0", __LINE__);
	memset(buf, 0xff, sizeof(buf));
	expect(advfs_crc32c(buf, 32) == 0x62A8AB43U, 1, "crc of ff", __LINE__);
}

static void
test_domain_root(void)
{
	advfs_domain_root_t r, x;
	size_t i, len = offsetof(advfs_domain_root_t, crc32c) +
	    sizeof(r.crc32c);

	memset(&r, 0, sizeof(r));
	expect(advfs_domain_root_validate(&r), ADVFS_E_LEGACY_IMAGE,
	    "empty domain root", __LINE__);
	r.magic = MSFS_MAGIC;
	r.ods_version = LAST_VALID_FS_VERSION;
	r.rbmt_blk = MSFS_RESERVED_BLKS;
	r.crc32c = advfs_crc32c(&r, offsetof(advfs_domain_root_t, crc32c));
	expect(advfs_domain_root_validate(&r), ADVFS_E_OK, "domain root",
	    __LINE__);
	expect(advfs_domain_root_validate(NULL), ADVFS_E_CORRUPT, "NULL",
	    __LINE__);
	for (i = 0; i < len * 8; i++) {
		x = r;
		((uint8_t *)&x)[i / 8] ^= (uint8_t)(1U << (i % 8));
		expect(advfs_domain_root_validate(&x) != ADVFS_E_OK, 1,
		    "bit of the domain root", __LINE__);
	}

	/* A right checksum does not make a wrong field right */
#define ROOT(field, value, want) do {					\
	x = r;								\
	x.field = (value);						\
	x.crc32c = advfs_crc32c(&x,					\
	    offsetof(advfs_domain_root_t, crc32c));			\
	expect(advfs_domain_root_validate(&x), (want),			\
	    "domain root " #field " = " #value, __LINE__);		\
} while (0)
	ROOT(magic, MSFS_MAGIC + 1, ADVFS_E_BAD_MAGIC);
	ROOT(ods_version, FIRST_VALID_FS_VERSION, ADVFS_E_OK);
	ROOT(ods_version, FIRST_VALID_FS_VERSION - 1, ADVFS_E_BAD_VERSION);
	ROOT(ods_version, LAST_VALID_FS_VERSION + 1, ADVFS_E_BAD_VERSION);
	ROOT(rbmt_blk, MSFS_RESERVED_BLKS - 1, ADVFS_E_CORRUPT);
	ROOT(rbmt_blk, 0, ADVFS_E_CORRUPT);
}

static void
test_volume(void)
{
	advfs_vol_member_t m;
	advfs_vol_attr_t v;

	memset(&m, 0, sizeof(m));
	m.vdIndex = 1;
	m.vdBlkCnt = 100;
	m.stgCluster = 1;
#define MEMBER(field, value, want) TRY(advfs_vol_member_t,		\
	advfs_vol_member_validate(p, 100), m, field, value, want)
	MEMBER(vdBlkCnt, 100, ADVFS_E_OK);
	MEMBER(vdBlkCnt, 101, ADVFS_E_SIZE_OVERFLOW);
	MEMBER(vdBlkCnt, 0, ADVFS_E_CORRUPT);
	MEMBER(vdIndex, 0, ADVFS_E_CORRUPT);
	MEMBER(vdIndex, ADVFS_MAX_VDI, ADVFS_E_OK);
	MEMBER(vdIndex, ADVFS_MAX_VDI + 1, ADVFS_E_CORRUPT);
	MEMBER(state, ADVFS_VD_STATE_MAX, ADVFS_E_OK);
	MEMBER(state, ADVFS_VD_STATE_MAX + 1, ADVFS_E_CORRUPT);
	MEMBER(stgCluster, 0, ADVFS_E_CORRUPT);
	expect(advfs_vol_member_validate(&m, 0), ADVFS_E_OK,
	    "volume of unknown size", __LINE__);
	expect(advfs_vol_member_validate(NULL, 0), ADVFS_E_CORRUPT, "NULL",
	    __LINE__);

	memset(&v, 0, sizeof(v));
	v.vdIndex = 1;
	v.vdBlkCnt = 100;
#define ATTR(field, value, want) TRY(advfs_vol_attr_t,			\
	advfs_vol_attr_validate(p, 100), v, field, value, want)
	ATTR(vdBlkCnt, 100, ADVFS_E_OK);
	ATTR(vdBlkCnt, 101, ADVFS_E_SIZE_OVERFLOW);
	ATTR(vdBlkCnt, 0, ADVFS_E_CORRUPT);
	ATTR(vdIndex, 0, ADVFS_E_CORRUPT);
	ATTR(vdIndex, ADVFS_MAX_VDI, ADVFS_E_OK);
	ATTR(vdIndex, ADVFS_MAX_VDI + 1, ADVFS_E_CORRUPT);
	expect(advfs_vol_attr_validate(NULL, 0), ADVFS_E_CORRUPT, "NULL",
	    __LINE__);
}

static void
test_bmt_and_tags(void)
{
	static advfs_bmt_page_t pg;
	advfs_tdir_pg_hdr_t h;
	advfs_tag_record_t t;

	pg.megaVersion = LAST_VALID_FS_VERSION;
#define PAGE(field, value, want) do {					\
	advfs_bmt_page_t save = pg;					\
	pg.field = (value);						\
	expect(advfs_bmt_page_validate(&pg), (want),			\
	    "BMT page " #field " = " #value, __LINE__);			\
	pg = save;							\
} while (0)
	PAGE(megaVersion, FIRST_VALID_FS_VERSION, ADVFS_E_OK);
	PAGE(megaVersion, FIRST_VALID_FS_VERSION - 1, ADVFS_E_BAD_VERSION);
	PAGE(megaVersion, LAST_VALID_FS_VERSION + 1, ADVFS_E_BAD_VERSION);
	PAGE(freeMcellCnt, ADVFS_BSPG_CELLS, ADVFS_E_OK);
	PAGE(freeMcellCnt, ADVFS_BSPG_CELLS + 1, ADVFS_E_CORRUPT);
	expect(advfs_bmt_page_validate(NULL), ADVFS_E_CORRUPT, "NULL",
	    __LINE__);

	memset(&h, 0, sizeof(h));
	h.numAllocTMaps = 5;
#define TDIR(field, value, want) TRY(advfs_tdir_pg_hdr_t,		\
	advfs_tdir_pg_hdr_validate(p), h, field, value, want)
	TDIR(nextFreeMap, ADVFS_TD_TAGS_PG - 1, ADVFS_E_OK);
	TDIR(nextFreeMap, ADVFS_TD_TAGS_PG, ADVFS_E_OK);
	TDIR(nextFreeMap, ADVFS_TD_TAGS_PG + 1, ADVFS_E_CORRUPT);
	TDIR(numAllocTMaps, ADVFS_TD_TAGS_PG, ADVFS_E_OK);
	TDIR(numAllocTMaps, ADVFS_TD_TAGS_PG + 1, ADVFS_E_CORRUPT);
	TDIR(numDeadTMaps, 5, ADVFS_E_OK);
	TDIR(numDeadTMaps, 6, ADVFS_E_CORRUPT);
	expect(advfs_tdir_pg_hdr_validate(NULL), ADVFS_E_CORRUPT, "NULL",
	    __LINE__);

	memset(&t, 0, sizeof(t));
	t.u.inuse.seqNo = ADVFS_TD_IN_USE | 1;
	t.u.inuse.vdIndex = 1;
#define TAG(field, value, want) TRY(advfs_tag_record_t,			\
	advfs_tag_record_validate(p), t, field, value, want)
	TAG(u.inuse.vdIndex, ADVFS_MAX_VDI, ADVFS_E_OK);
	TAG(u.inuse.vdIndex, ADVFS_MAX_VDI + 1, ADVFS_E_CORRUPT);
	TAG(u.inuse.vdIndex, 0, ADVFS_E_CORRUPT);
	TAG(u.inuse.seqNo, 1, ADVFS_E_CORRUPT);
	expect(advfs_tag_record_validate(NULL), ADVFS_E_CORRUPT, "NULL",
	    __LINE__);
}

static void
test_files(void)
{
	static advfs_dir_block_t b;
	advfs_fileset_entry_t f;
	advfs_dir_entry_t e;
	advfs_fs_stat_t s;
	uint32_t i, ok;

	memset(&f, 0, sizeof(f));
	memset(f.setName, 'x', ADVFS_BFS_NAME_SZ - 1);
#define SET(field, value, want) TRY(advfs_fileset_entry_t,		\
	advfs_fileset_entry_validate(p), f, field, value, want)
	SET(state, ADVFS_BFS_STATE_MAX, ADVFS_E_OK);
	SET(state, ADVFS_BFS_STATE_MAX + 1, ADVFS_E_CORRUPT);
	SET(setName[0], '\0', ADVFS_E_CORRUPT);
	SET(setName[ADVFS_BFS_NAME_SZ - 1], 'x', ADVFS_E_CORRUPT);
	expect(advfs_fileset_entry_validate(NULL), ADVFS_E_CORRUPT, "NULL",
	    __LINE__);

	memset(&e, 0, sizeof(e));
	e.tag_num = ADVFS_R32(7);
	e.size = ADVFS_R16(ADVFS_DIR_ENTRY_MIN_ACTIVE);
	e.namecount = ADVFS_R16(1);
#define ENT(field, value, want) TRY(advfs_dir_entry_t,			\
	advfs_dir_entry_validate(p), e, field, value, want)
	ENT(size, ADVFS_R16(ADVFS_DIR_ENTRY_MIN_ACTIVE), ADVFS_E_OK);
	ENT(size, ADVFS_R16(ADVFS_DIR_ENTRY_MIN_ACTIVE - 4), ADVFS_E_CORRUPT);
	ENT(size, ADVFS_R16(ADVFS_DIR_ENTRY_MIN_ACTIVE + 1), ADVFS_E_CORRUPT);
	ENT(size, ADVFS_R16(ADVFS_DIR_ENTRY_MIN_ACTIVE + 2), ADVFS_E_CORRUPT);
	ENT(size, 0, ADVFS_E_CORRUPT);
	e.size = ADVFS_R16(272);	/* header, name, a zero, and the tag */
	ENT(namecount, ADVFS_R16(ADVFS_DIR_MAX_NAME), ADVFS_E_OK);
	ENT(namecount, ADVFS_R16(ADVFS_DIR_MAX_NAME + 1), ADVFS_E_CORRUPT);
	e.tag_num = 0;
	ENT(size, ADVFS_R16(ADVFS_DIR_ENTRY_MIN), ADVFS_E_OK);
	ENT(size, ADVFS_R16(ADVFS_DIR_ENTRY_MIN - 4), ADVFS_E_CORRUPT);
	expect(advfs_dir_entry_validate(NULL), ADVFS_E_CORRUPT, "NULL",
	    __LINE__);

	b.pageType = ADVFS_R32(ADVFS_DIR_PAGE_SEQ);
#define DIRPG(field, value, want) do {					\
	uint32_t save = b.field;					\
	b.field = ADVFS_R32(value);					\
	expect(advfs_dir_block_validate(&b), (want),			\
	    "directory page " #field " = " #value, __LINE__);		\
	b.field = save;							\
} while (0)
	DIRPG(pageType, ADVFS_DIR_PAGE_SEQ, ADVFS_E_OK);
	DIRPG(pageType, ADVFS_DIR_PAGE_SEQ + 1, ADVFS_E_CORRUPT);
	DIRPG(pageType, 0, ADVFS_E_CORRUPT);
	DIRPG(lastEntry_offset, ADVFS_DIR_USABLE_SZ - ADVFS_DIR_ENTRY_MIN,
	    ADVFS_E_OK);
	DIRPG(lastEntry_offset, ADVFS_DIR_USABLE_SZ, ADVFS_E_CORRUPT);
	DIRPG(lastEntry_offset, 2, ADVFS_E_CORRUPT);
	DIRPG(largestFreeSpace, ADVFS_DIR_USABLE_SZ, ADVFS_E_OK);
	DIRPG(largestFreeSpace, ADVFS_DIR_USABLE_SZ + 1, ADVFS_E_CORRUPT);
	expect(advfs_dir_block_validate(NULL), ADVFS_E_CORRUPT, "NULL",
	    __LINE__);

	memset(&s, 0, sizeof(s));
	s.advfs_st_mode = 0100644;
	s.advfs_st_nlink = 1;
	/* 1 fifo, 2 char, 4 dir, 6 block, 8 regular, 10 symlink, 12 socket */
	for (i = 0; i < 16; i++) {
		ok = (0x1556U >> i) & 1U;
		TRY(advfs_fs_stat_t, advfs_fs_stat_validate(p), s,
		    advfs_st_mode, i << 12 | 07777,
		    ok ? ADVFS_E_OK : ADVFS_E_CORRUPT);
	}
	TRY(advfs_fs_stat_t, advfs_fs_stat_validate(p), s, advfs_st_nlink, 0,
	    ADVFS_E_OK);	/* deleted, but still in use */
	TRY(advfs_fs_stat_t, advfs_fs_stat_validate(p), s, advfs_st_size,
	    INT64_MAX, ADVFS_E_OK);
	TRY(advfs_fs_stat_t, advfs_fs_stat_validate(p), s, advfs_st_size, -1,
	    ADVFS_E_CORRUPT);
	expect(advfs_fs_stat_validate(NULL), ADVFS_E_CORRUPT, "NULL",
	    __LINE__);
}

static void
test_log(void)
{
	advfs_log_header_t h;

	memset(&h, 0, sizeof(h));
	h.pgType = ADVFS_PGT_FTXLOG;
	h.curLastRec = h.prevLastRec = -1;
#define LOG(field, value, want) TRY(advfs_log_header_t,			\
	advfs_log_header_validate(p), h, field, value, want)
	LOG(pgType, ADVFS_PGT_FTXLOG, ADVFS_E_OK);
	LOG(pgType, ADVFS_PGT_FTXLOG + 1, ADVFS_E_BAD_MAGIC);
	LOG(pgSafe, ADVFS_LOG_CLEAN, ADVFS_E_OK);
	LOG(pgSafe, ADVFS_LOG_CLEAN + 1, ADVFS_E_CORRUPT);
	LOG(curLastRec, ADVFS_DATA_WORDS_PG - 1, ADVFS_E_OK);
	LOG(curLastRec, ADVFS_DATA_WORDS_PG, ADVFS_E_CORRUPT);
	LOG(curLastRec, -2, ADVFS_E_CORRUPT);
	LOG(prevLastRec, ADVFS_DATA_WORDS_PG - 1, ADVFS_E_OK);
	LOG(prevLastRec, ADVFS_DATA_WORDS_PG, ADVFS_E_CORRUPT);
	LOG(prevLastRec, -2, ADVFS_E_CORRUPT);
	LOG(firstLogRec.offset, ADVFS_DATA_WORDS_PG - 1, ADVFS_E_OK);
	LOG(firstLogRec.offset, ADVFS_DATA_WORDS_PG, ADVFS_E_CORRUPT);
	expect(advfs_log_header_validate(NULL), ADVFS_E_CORRUPT, "NULL",
	    __LINE__);
}

int
main(void)
{
	test_crc();
	test_domain_root();
	test_volume();
	test_bmt_and_tags();
	test_files();
	test_log();
	printf("test_validate: %d checks, %d failed\n", nrun, nfail);
	return nfail != 0;
}
