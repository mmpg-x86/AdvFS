/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * mkfs_advfs -- create a single-volume AdvFS ODS v4 image
 *
 * Usage: mkfs_advfs [-F] [-s size[kmgt]] [-l size[kmgt]] [-f fileset]
 *                   <device|image>
 *
 * Without -s the volume takes the whole device, or the size that the image
 * has.  Only blocks of 8192 bytes exist, so -b takes nothing else.  The
 * on-disk format has no place for a domain name: -d is accepted and ignored.
 * Without -l there is no journal yet: the first mount for writing makes one.
 * On a terminal mkfs_advfs asks before it overwrites data, unless -F is given.
 *
 * With -x v5 it makes a volume of version 5, which is still in development:
 * see v5.c.
 *
 * Implements the V4 disk initialisation sequence from:
 *   src/sys/external/gpl2/msfs/dist/bs/bs_init.c  (bs_disk_init)
 *
 * Rules:
 *   - All on-disk structs come from include/advfs/ods.h ONLY
 *   - Every write is immediately read back and validated
 *   - I/O goes through advfs_io_ops_t; no direct read()/write() calls
 *   - No malloc for page buffers -- fixed-size stack buffers
 */

#ifdef __linux__
#define _GNU_SOURCE	/* SEEK_DATA */
#endif
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <errno.h>

#include "advfs/ods.h"
#include "advfs/ods_validate.h"
#include "advfs/ods_endian.h"
#include "advfs/ods_dir.h"
#include "advfs/advfs_io.h"
#include "advfs5_vol.h"
#include "advfs_check.h"
#include "advfs_dom.h"
#include "advfs_io_posix.h"
#include "advfs/advfs_errno.h"

#include "mkfs.h"

/* ------------------------------------------------------------------ */
/* Local constants matching bs_init.c                                 */
/* ------------------------------------------------------------------ */

/* Storage cluster size for V4 (BS_CLUSTSIZE in bs_sbm.h) */
#define MK_STG_CLUSTER		16U

/* Initial page counts (INIT_*_PGS in bs_init.c) */
#define MK_INIT_RBMT_PGS	1U
#define MK_INIT_BMT_PGS		20U
#define MK_INIT_TAGDIR_PGS	1U

/* Pages zeroed at the end of a block device (1 MiB) */
#define MK_WIPE_TAIL_PGS	(1024U * 1024U / ADVFS_PGSZ)

/* Percent into volume where SBM is placed (metaPhysLocPct) */
#define MK_META_PCT		40U

/* RBMT reserved cell (BSPG_CELLS - 1) */
#define MK_RBMT_RSVD_CELL	(ADVFS_BSPG_CELLS - 1U)		/* 27 */

/* First free RBMT cell after reserved ones */
#define MK_BFM_RSVD_CELLS	7U

/* Default service class (defServiceClass = 1 in ms_public.c) */
#define MK_DEF_SVC_CLASS	1U

/* Boot blocks region (bootBlks = 32 in bs_init.c) */
#define MK_BOOT_BLKS		32U

/* Default log size pages (ADVFS_LOG_DEF_PGS) */
#define MK_LOG_DEF_PGS		ADVFS_LOG_DEF_PGS

/*
 * What the kernel takes: its largest transaction, a commit record and one page
 * more (LOG_MIN_PAGES and LOG_MAX_PAGES in advfs_log.c)
 */
#define MK_LOG_MIN_PGS		34U
#define MK_LOG_MAX_PGS		65536U

/* Default bmtXtntPgs minimum (BS_BMT_XPND_PGS = 128 in bs_bmt.h) */
#define MK_BMT_XPND_PGS		128U

/* staticRootTagDirTag = { .num = -BFM_BFSDIR, .seq = 0 } (ms_privates.c) */
#define MK_ROOT_TAG_NUM		((uint32_t)(-2))	/* -(BFM_BFSDIR=2) */
#define MK_ROOT_TAG_SEQ		0U

/* BS_BFTAG_RSVD_INIT(tag, vdIndex, bfm): tag.num = -(vdIndex), tag.seq = bfm */
#define MK_RSVD_TAG_NUM(vdi)	((uint32_t)(-(int32_t)(vdi)))

/* ------------------------------------------------------------------ */
/* POSIX I/O backend                                                   */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* bmtr helpers -- write typed records into an mcell's bsMR0 array    */
/* ------------------------------------------------------------------ */

/*
 * bmtr_ptr -- return pointer to the terminal NIL record in a cell.
 * bCnt in the OG code = sizeof(body) + sizeof(bsMRT).
 * Advance = roundup(bCnt, 4).
 */
static uint8_t *
bmtr_ptr(advfs_mcell_t *mc)
{
	advfs_mcell_rec_t hdr;
	uint8_t *p = mc->bsMR0;
	uint8_t *end = mc->bsMR0 + ADVFS_BSC_R_SZ;
	size_t step;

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

/*
 * bmtr_put -- append a typed record to an mcell.
 * body_sz is the size of the body ONLY (excluding the 4-byte header).
 * Returns pointer to zeroed body area, or NULL if no space.
 * bCnt = body_sz + sizeof(advfs_mcell_rec_t).
 */
static void *
bmtr_put(advfs_mcell_t *mc, uint8_t type, uint16_t body_sz)
{
	advfs_mcell_rec_t hdr;
	uint8_t *p = bmtr_ptr(mc);
	size_t advance;
	uint8_t *body;
	uint8_t *next_nil;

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

/* ------------------------------------------------------------------ */
/* roundup helper (integer)                                            */
/* ------------------------------------------------------------------ */
static uint32_t
mk_roundup(uint32_t v, uint32_t align)
{
	return (v + align - 1U) & ~(align - 1U);
}

/*
 * mk_sbm_set_bits -- set bits [bit_off .. bit_off+bit_cnt-1] in an SBM page.
 * Mirrors sbm_set_pg_bits() from bs_sbm.c.
 */
static void
mk_sbm_set_bits(advfs_sbm_page_t *pg, uint32_t bit_off, uint32_t bit_cnt)
{
	uint32_t end_bit;
	uint32_t first_word, last_word, word_bit;
	uint32_t mask;
	uint32_t i;
	const uint32_t all_set = 0xFFFFFFFFU;

	if (bit_cnt == 0)
		return;

	end_bit    = bit_off + bit_cnt - 1U;
	first_word = bit_off / 32U;
	last_word  = end_bit / 32U;
	word_bit   = first_word * 32U;

	mask = all_set << (bit_off - word_bit);

	if (first_word == last_word) {
		mask &= all_set >> (word_bit + 31U - end_bit);
		pg->map[first_word] |= mask;
		pg->xor_val ^= mask;
		return;
	}

	pg->map[first_word] |= mask;
	pg->xor_val ^= mask;

	for (i = first_word + 1U; i < last_word; i++) {
		pg->map[i] = all_set;
		pg->xor_val ^= all_set;
	}

	word_bit = last_word * 32U;
	mask = all_set >> (word_bit + 31U - end_bit);
	pg->map[last_word] |= mask;
	pg->xor_val ^= mask;
}

/* ------------------------------------------------------------------ */
/* Page layout parameters (computed from volume size)                 */
/* ------------------------------------------------------------------ */
typedef struct mk_layout {
	uint32_t vd_blk_cnt;
	uint32_t rbmt_first;
	uint32_t rbmt_blks;
	uint32_t bmt_first;
	uint32_t bmt_blks;
	uint32_t boot_first;
	uint32_t boot_blks;
	uint32_t tag_first;
	uint32_t tag_blks;
	uint32_t rootdir_first;
	uint32_t rootdir_blks;
	uint32_t sbm_first;
	uint32_t sbm_blks;
	uint32_t sbm_pgs;
	uint32_t log_first;	/* behind the SBM */
	uint32_t log_pgs;	/* 0: the first mount makes the journal */
} mk_layout_t;

static void
mk_compute_layout(uint32_t vd_blk_cnt, uint32_t log_pgs, mk_layout_t *L)
{
	uint32_t num_clusters, sbm_pgs;

	L->vd_blk_cnt = vd_blk_cnt;

	L->rbmt_first = MSFS_RESERVED_BLKS;
	L->rbmt_blks  = mk_roundup(ADVFS_PGSZ_IN_BLKS * MK_INIT_RBMT_PGS,
	    MK_STG_CLUSTER);

	L->bmt_first  = L->rbmt_first + L->rbmt_blks;
	L->bmt_blks   = mk_roundup(ADVFS_PGSZ_IN_BLKS * MK_INIT_BMT_PGS,
	    MK_STG_CLUSTER);

	L->boot_first = L->bmt_first + L->bmt_blks;
	L->boot_blks  = MK_BOOT_BLKS;

	L->tag_first  = L->boot_first + L->boot_blks;
	L->tag_blks   = mk_roundup(ADVFS_PGSZ_IN_BLKS * MK_INIT_TAGDIR_PGS,
	    MK_STG_CLUSTER);

	L->rootdir_first = L->tag_first + L->tag_blks;
	L->rootdir_blks  = mk_roundup(ADVFS_PGSZ_IN_BLKS, MK_STG_CLUSTER);

	L->sbm_first = mk_roundup((vd_blk_cnt / 100U) * MK_META_PCT,
	    MK_STG_CLUSTER);
	if (L->sbm_first < L->rootdir_first + L->rootdir_blks)
		L->sbm_first = L->rootdir_first + L->rootdir_blks;

	/*
	 * Each SBM cluster covers stg_cluster * 512 bytes = ADVFS_PGSZ bytes
	 * = 1 AdvFS page.  So num_clusters = num pages = vd_blk_cnt.
	 *
	 * Historical bug: this was vd_blk_cnt / MK_STG_CLUSTER, which
	 * double-divided (vd_blk_cnt is already in page units, MK_STG_CLUSTER
	 * is in 512B-block units).  That made the SBM 16× too small, causing
	 * ENOSPC after the kernel capped total_clusters to the actual volume
	 * size.  Fixed 2026-04-05.
	 */
	num_clusters = vd_blk_cnt;
	/* Rounded up; the sum could overflow on a volume of nearly 32 TiB */
	sbm_pgs = num_clusters / ADVFS_SBM_BITS;
	if (sbm_pgs == 0 || num_clusters % ADVFS_SBM_BITS != 0)
		sbm_pgs++;
	L->sbm_pgs  = sbm_pgs;
	L->sbm_blks = mk_roundup(ADVFS_PGSZ_IN_BLKS * sbm_pgs, MK_STG_CLUSTER);

	L->log_first = L->sbm_first + L->sbm_blks;
	L->log_pgs = log_pgs;
}

/* ------------------------------------------------------------------ */
/* make_fake_sb -- block 16: domain_root + MSFS_MAGIC + vol_member    */
/* ------------------------------------------------------------------ */
static void
make_fake_sb(uint8_t page[ADVFS_PGSZ], const mk_layout_t *L,
    const advfs_domain_id_t *dom_id, const advfs_uuid_t *dom_uuid)
{
	advfs_domain_root_t *root;
	advfs_vol_member_t  *member;
	uint32_t magic;

	memset(page, 0, ADVFS_PGSZ);

	root = (advfs_domain_root_t *)(void *)&page[ADVFS_DOMAIN_ROOT_OFF];
	root->magic       = MSFS_MAGIC;
	root->ods_version = BFD_ODS_LAST_VERSION;
	root->domain_id   = *dom_id;
	root->domain_uuid = *dom_uuid;
	root->rbmt_blk    = MSFS_RESERVED_BLKS;
	root->vd_count    = 1;
	root->flags       = 0;
	root->crc32c      = advfs_crc32c(root,
	    offsetof(advfs_domain_root_t, crc32c));

	magic = MSFS_MAGIC;
	memcpy(&page[MSFS_MAGIC_OFFSET], &magic, sizeof(magic));

	member = (advfs_vol_member_t *)(void *)&page[ADVFS_VOL_MEMBER_TBL_OFF];
	member->vdIndex    = 1;
	member->state      = ADVFS_VD_MOUNTED;
	member->vdBlkCnt   = L->vd_blk_cnt;
	member->stgCluster = MK_STG_CLUSTER;
	member->vdMntId    = *dom_id;
}

static int
write_fake_sb(advfs_io_ops_t *io, const mk_layout_t *L,
    const uint8_t page[ADVFS_PGSZ])
{
	const uint64_t off = (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ;
	uint8_t verify[ADVFS_PGSZ];

	if (io->write(io->ctx, off, page, ADVFS_PGSZ) != 0) {
		fprintf(stderr, "mkfs_advfs: write fake-sb failed\n");
		return -1;
	}
	if (io->read(io->ctx, off, verify, ADVFS_PGSZ) != 0) {
		fprintf(stderr, "mkfs_advfs: read-back fake-sb failed\n");
		return -1;
	}
	if (advfs_domain_root_validate(
	    (const advfs_domain_root_t *)(const void *)verify) != ADVFS_E_OK) {
		fprintf(stderr, "mkfs_advfs: domain_root validate failed\n");
		return -1;
	}
	if (advfs_vol_member_validate(
	    (const advfs_vol_member_t *)(const void *)
	    &verify[ADVFS_VOL_MEMBER_TBL_OFF],
	    (uint64_t)L->vd_blk_cnt) != ADVFS_E_OK) {
		fprintf(stderr, "mkfs_advfs: vol_member validate failed\n");
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* init_nil -- place a NIL terminator at start of bsMR0               */
/* ------------------------------------------------------------------ */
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
/* write_rbmt -- RBMT page 0 at block 32                              */
/* ------------------------------------------------------------------ */
static int
write_rbmt(advfs_io_ops_t *io, const mk_layout_t *L,
    const advfs_domain_id_t *dom_id)
{
	advfs_bmt_page_t page;
	advfs_bmt_page_t verify;
	advfs_mcell_t   *mc;
	advfs_extent_rec_t *xr;
	advfs_vol_attr_t    *va;
	advfs_domain_attr_t  *da;
	advfs_domain_mattr_t *dm;
	uint64_t off;
	uint32_t i;

	memset(&page, 0, sizeof(page));
	page.megaVersion  = BFD_ODS_LAST_VERSION;
	page.pageId       = 0;
	page.nextFreePg   = 0;
	/* bmt_init_page for RBMT uses numMcells = BSPG_CELLS-1 = 27 */
	page.freeMcellCnt = ADVFS_BSPG_CELLS - 1U;
	page.nextfreeMCId.cell = 0;
	page.nextfreeMCId.page = 0;

	/* Chain cells 0-26; cell 26 points to {0,0}; cell 27 separate */
	for (i = 0; i < ADVFS_BSPG_CELLS - 1U; i++) {
		init_nil(&page.bsMCA[i]);
		page.bsMCA[i].nextMCId.cell = i + 1U;
		page.bsMCA[i].nextMCId.page = 0;
	}
	page.bsMCA[ADVFS_BSPG_CELLS - 2U].nextMCId.cell = 0;
	page.bsMCA[ADVFS_BSPG_CELLS - 2U].nextMCId.page = 0;

	/* ---- Cell 0: BFM_RBMT ---------------------------------------- */
	mc = &page.bsMCA[0];
	mc->tag.num      = MK_RSVD_TAG_NUM(1);
	mc->tag.seq      = 0;
	mc->bfSetTag.num = MK_ROOT_TAG_NUM;
	mc->bfSetTag.seq = MK_ROOT_TAG_SEQ;
	mc->linkSegment  = 0;
	mc->nextVdIndex  = 1;
	mc->nextMCId.cell = 6;
	mc->nextMCId.page = 0;

	xr = (advfs_extent_rec_t *)bmtr_put(mc, ADVFS_BSR_XTNTS,
	    (uint16_t)sizeof(*xr));
	if (xr == NULL) { fprintf(stderr, "mkfs_advfs: RBMT xtnt\n"); return -1; }
	xr->type              = ADVFS_BSXMT_APPEND;
	xr->blksPerPage       = ADVFS_PGSZ_IN_BLKS;
	xr->firstXtnt.mcellCnt = 1;
	xr->firstXtnt.xCnt    = 2;
	xr->firstXtnt.bsXA[0].bfPage = 0;
	xr->firstXtnt.bsXA[0].vdBlk  = L->rbmt_first;
	xr->firstXtnt.bsXA[1].bfPage = MK_INIT_RBMT_PGS;
	xr->firstXtnt.bsXA[1].vdBlk  = ADVFS_XTNT_TERM;

	/* ---- Cell 1: BFM_SBM ----------------------------------------- */
	mc = &page.bsMCA[1];
	mc->tag.num      = MK_RSVD_TAG_NUM(1);
	mc->tag.seq      = 1;
	mc->bfSetTag.num = MK_ROOT_TAG_NUM;
	mc->bfSetTag.seq = MK_ROOT_TAG_SEQ;

	xr = (advfs_extent_rec_t *)bmtr_put(mc, ADVFS_BSR_XTNTS,
	    (uint16_t)sizeof(*xr));
	if (xr == NULL) { fprintf(stderr, "mkfs_advfs: SBM xtnt\n"); return -1; }
	xr->type              = ADVFS_BSXMT_APPEND;
	xr->blksPerPage       = ADVFS_PGSZ_IN_BLKS;
	xr->firstXtnt.mcellCnt = 1;
	xr->firstXtnt.xCnt    = 2;
	xr->firstXtnt.bsXA[0].bfPage = 0;
	xr->firstXtnt.bsXA[0].vdBlk  = L->sbm_first;
	xr->firstXtnt.bsXA[1].bfPage = L->sbm_pgs;
	xr->firstXtnt.bsXA[1].vdBlk  = ADVFS_XTNT_TERM;

	/* ---- Cell 2: BFM_BFSDIR -------------------------------------- */
	mc = &page.bsMCA[2];
	/* tag = BS_BFTAG_RSVD_INIT(vdIndex=1, BFM_BFSDIR=2) */
	mc->tag.num      = MK_RSVD_TAG_NUM(1);
	mc->tag.seq      = 2;
	mc->bfSetTag.num = MK_ROOT_TAG_NUM;
	mc->bfSetTag.seq = MK_ROOT_TAG_SEQ;

	xr = (advfs_extent_rec_t *)bmtr_put(mc, ADVFS_BSR_XTNTS,
	    (uint16_t)sizeof(*xr));
	if (xr == NULL) { fprintf(stderr, "mkfs_advfs: BFSDIR xtnt\n"); return -1; }
	xr->type              = ADVFS_BSXMT_APPEND;
	xr->blksPerPage       = ADVFS_PGSZ_IN_BLKS;
	xr->firstXtnt.mcellCnt = 1;
	xr->firstXtnt.xCnt    = 2;
	xr->firstXtnt.bsXA[0].bfPage = 0;
	xr->firstXtnt.bsXA[0].vdBlk  = L->tag_first;
	xr->firstXtnt.bsXA[1].bfPage = MK_INIT_TAGDIR_PGS;
	xr->firstXtnt.bsXA[1].vdBlk  = ADVFS_XTNT_TERM;

	/* ---- Cell 3: BFM_FTXLOG -------------------------------------- */
	mc = &page.bsMCA[3];
	mc->tag.num      = MK_RSVD_TAG_NUM(1);
	mc->tag.seq      = 3;
	mc->bfSetTag.num = MK_ROOT_TAG_NUM;
	mc->bfSetTag.seq = MK_ROOT_TAG_SEQ;

	xr = (advfs_extent_rec_t *)bmtr_put(mc, ADVFS_BSR_XTNTS,
	    (uint16_t)sizeof(*xr));
	if (xr == NULL) { fprintf(stderr, "mkfs_advfs: FTXLOG xtnt\n"); return -1; }
	xr->type              = ADVFS_BSXMT_APPEND;
	xr->blksPerPage       = ADVFS_PGSZ_IN_BLKS;
	xr->firstXtnt.mcellCnt = 1;
	xr->firstXtnt.xCnt    = 1;
	xr->firstXtnt.bsXA[0].bfPage = 0;
	xr->firstXtnt.bsXA[0].vdBlk  = ADVFS_XTNT_TERM;
	if (L->log_pgs > 0) {
		xr->firstXtnt.xCnt    = 2;
		xr->firstXtnt.bsXA[0].vdBlk  = L->log_first;
		xr->firstXtnt.bsXA[1].bfPage = L->log_pgs;
		xr->firstXtnt.bsXA[1].vdBlk  = ADVFS_XTNT_TERM;
	}

	/* ---- Cell 4: BFM_BMT ----------------------------------------- */
	mc = &page.bsMCA[4];
	mc->tag.num      = MK_RSVD_TAG_NUM(1);
	mc->tag.seq      = 4;
	mc->bfSetTag.num = MK_ROOT_TAG_NUM;
	mc->bfSetTag.seq = MK_ROOT_TAG_SEQ;

	xr = (advfs_extent_rec_t *)bmtr_put(mc, ADVFS_BSR_XTNTS,
	    (uint16_t)sizeof(*xr));
	if (xr == NULL) { fprintf(stderr, "mkfs_advfs: BMT xtnt\n"); return -1; }
	xr->type              = ADVFS_BSXMT_APPEND;
	xr->blksPerPage       = ADVFS_PGSZ_IN_BLKS;
	xr->firstXtnt.mcellCnt = 1;
	xr->firstXtnt.xCnt    = 2;
	xr->firstXtnt.bsXA[0].bfPage = 0;
	xr->firstXtnt.bsXA[0].vdBlk  = L->bmt_first;
	xr->firstXtnt.bsXA[1].bfPage = MK_INIT_BMT_PGS;
	xr->firstXtnt.bsXA[1].vdBlk  = ADVFS_XTNT_TERM;

	/* ---- Cell 5: BFM_MISC ---------------------------------------- */
	mc = &page.bsMCA[5];
	mc->tag.num      = MK_RSVD_TAG_NUM(1);
	mc->tag.seq      = 5;
	mc->bfSetTag.num = MK_ROOT_TAG_NUM;
	mc->bfSetTag.seq = MK_ROOT_TAG_SEQ;

	xr = (advfs_extent_rec_t *)bmtr_put(mc, ADVFS_BSR_XTNTS,
	    (uint16_t)sizeof(*xr));
	if (xr == NULL) { fprintf(stderr, "mkfs_advfs: MISC xtnt\n"); return -1; }
	xr->type              = ADVFS_BSXMT_APPEND;
	xr->blksPerPage       = ADVFS_PGSZ_IN_BLKS;
	xr->firstXtnt.mcellCnt = 1;
	/* Pages 0-1 (blocks 0-31) only; terminator at page 2 */
	xr->firstXtnt.xCnt    = 2;
	xr->firstXtnt.bsXA[0].bfPage = 0;
	xr->firstXtnt.bsXA[0].vdBlk  = 0;
	xr->firstXtnt.bsXA[1].bfPage = 2;
	xr->firstXtnt.bsXA[1].vdBlk  = ADVFS_XTNT_TERM;

	/* ---- Cell 6: BFM_RBMT_EXT ------------------------------------ */
	mc = &page.bsMCA[6];
	mc->tag.num      = MK_RSVD_TAG_NUM(1);
	mc->tag.seq      = 0;
	mc->bfSetTag.num = MK_ROOT_TAG_NUM;
	mc->bfSetTag.seq = MK_ROOT_TAG_SEQ;
	mc->linkSegment  = 1;
	mc->nextVdIndex  = 0;
	mc->nextMCId.cell = 0;
	mc->nextMCId.page = 0;

	va = (advfs_vol_attr_t *)bmtr_put(mc, ADVFS_BSR_VD_ATTR,
	    (uint16_t)sizeof(*va));
	if (va == NULL) { fprintf(stderr, "mkfs_advfs: VD_ATTR\n"); return -1; }
	va->vdMntId      = *dom_id;
	va->state        = ADVFS_VD_MOUNTED;
	va->vdIndex      = 1;
	va->jays_new_field = 0;
	va->vdBlkCnt     = L->vd_blk_cnt;
	va->stgCluster   = MK_STG_CLUSTER;
	va->maxPgSz      = ADVFS_PGSZ_IN_BLKS;
	va->bmtXtntPgs   = MK_BMT_XPND_PGS;
	va->serviceClass = MK_DEF_SVC_CLASS;

	da = (advfs_domain_attr_t *)bmtr_put(mc, ADVFS_BSR_DMN_ATTR,
	    (uint16_t)sizeof(*da));
	if (da == NULL) { fprintf(stderr, "mkfs_advfs: DMN_ATTR\n"); return -1; }
	da->bfDomainId      = *dom_id;
	da->maxVds          = 1;
	da->bfSetDirTag.num = MK_ROOT_TAG_NUM;
	da->bfSetDirTag.seq = MK_ROOT_TAG_SEQ;

	dm = (advfs_domain_mattr_t *)bmtr_put(mc, ADVFS_BSR_DMN_MATTR,
	    (uint16_t)sizeof(*dm));
	if (dm == NULL) { fprintf(stderr, "mkfs_advfs: DMN_MATTR\n"); return -1; }
	dm->seqNum             = 1;
	dm->uid                = 0;
	dm->gid                = 0;
	dm->mode               = 0755U;
	dm->vdCnt              = 1;
	dm->recoveryFailed     = 0;
	dm->bfSetDirTag.num    = MK_RSVD_TAG_NUM(1);
	dm->bfSetDirTag.seq    = 2;
	dm->ftxLogTag.num      = MK_RSVD_TAG_NUM(1);
	dm->ftxLogTag.seq      = 3;
	dm->ftxLogPgs          = L->log_pgs > 0 ? L->log_pgs : MK_LOG_DEF_PGS;

	/* ---- Cell 27: RBMT_RSVD_CELL (not on free list) -------------- */
	mc = &page.bsMCA[MK_RBMT_RSVD_CELL];
	mc->tag.num      = MK_RSVD_TAG_NUM(1);
	mc->tag.seq      = 0;
	mc->bfSetTag.num = MK_ROOT_TAG_NUM;
	mc->bfSetTag.seq = MK_ROOT_TAG_SEQ;
	mc->linkSegment  = 2;
	mc->nextVdIndex  = 0;
	mc->nextMCId.cell = 0;
	mc->nextMCId.page = 0;
	init_nil(mc);

	/* Free list starts at cell 7; freeMcellCnt = 27 - 7 = 20 */
	page.freeMcellCnt      = ADVFS_BSPG_CELLS - 1U - MK_BFM_RSVD_CELLS;
	page.nextfreeMCId.cell = MK_BFM_RSVD_CELLS;
	page.nextfreeMCId.page = 0;

	off = (uint64_t)L->rbmt_first * ADVFS_PGSZ;
	if (io->write(io->ctx, off, &page, sizeof(page)) != 0) {
		fprintf(stderr, "mkfs_advfs: write RBMT\n");
		return -1;
	}
	if (io->read(io->ctx, off, &verify, sizeof(verify)) != 0) {
		fprintf(stderr, "mkfs_advfs: read-back RBMT\n");
		return -1;
	}
	if (advfs_bmt_page_validate(&verify) != ADVFS_E_OK) {
		fprintf(stderr, "mkfs_advfs: RBMT page validate failed\n");
		return -1;
	}
	/* vol_attr is the first record body in cell 6 */
	{
		const uint8_t *rp = verify.bsMCA[6].bsMR0;
		advfs_mcell_rec_t hdr;
		memcpy(&hdr, rp, sizeof(hdr));
		if (hdr.type != ADVFS_BSR_VD_ATTR) {
			fprintf(stderr, "mkfs_advfs: cell6 not VD_ATTR\n");
			return -1;
		}
		if (advfs_vol_attr_validate(
		    (const advfs_vol_attr_t *)(const void *)(rp + sizeof(hdr)),
		    (uint64_t)L->vd_blk_cnt) != ADVFS_E_OK) {
			fprintf(stderr, "mkfs_advfs: vol_attr validate failed\n");
			return -1;
		}
	}

	(void)dom_id;
	return 0;
}

/* ------------------------------------------------------------------ */
/* write_bmt -- BMT page 0 at block 48                                */
/* Cell 0 holds the default fileset BSR_BFS_ATTR record.              */
/* ------------------------------------------------------------------ */
static int
write_bmt(advfs_io_ops_t *io, const mk_layout_t *L, const char *fs_name,
    const advfs_domain_id_t *dom_id, const struct timeval *create_tv)
{
	advfs_bmt_page_t page;
	advfs_bmt_page_t verify;
	advfs_mcell_t   *mc;
	advfs_fileset_entry_t *fs;
	uint64_t off;
	uint32_t i;

	memset(&page, 0, sizeof(page));
	page.megaVersion  = BFD_ODS_LAST_VERSION;
	page.pageId       = 0;
	page.nextFreePg   = (MK_INIT_BMT_PGS > 1U) ? 1U : (uint32_t)-1;
	/* Cells 0-1 allocated (fileset + root dir); cells 2..27 are free */
	page.freeMcellCnt = ADVFS_BSPG_CELLS - 2U;
	page.nextfreeMCId.cell = 2;
	page.nextfreeMCId.page = 0;

	/* All cells start as free-chain members */
	for (i = 0; i < ADVFS_BSPG_CELLS; i++) {
		init_nil(&page.bsMCA[i]);
		page.bsMCA[i].nextMCId.cell = i + 1U;
		page.bsMCA[i].nextMCId.page = 0;
	}
	page.bsMCA[ADVFS_BSPG_CELLS - 1U].nextMCId.cell = 0;
	page.bsMCA[ADVFS_BSPG_CELLS - 1U].nextMCId.page = 0;

	/* ---- Cell 0: default fileset entry --------------------------- */
	mc = &page.bsMCA[0];
	mc->tag.num      = 1;			/* tag slot 1 in root tagdir */
	mc->tag.seq      = (uint32_t)(ADVFS_TD_IN_USE | 1U);
	mc->bfSetTag.num = MK_ROOT_TAG_NUM;	/* belongs to root tagdir */
	mc->bfSetTag.seq = MK_ROOT_TAG_SEQ;
	mc->nextVdIndex  = 0;
	mc->nextMCId.cell = 0;
	mc->nextMCId.page = 0;
	init_nil(mc);

	fs = (advfs_fileset_entry_t *)bmtr_put(mc, ADVFS_BSR_BFS_ATTR,
	    (uint16_t)sizeof(*fs));
	if (fs == NULL) {
		fprintf(stderr, "mkfs_advfs: BMT cell0 BSR_BFS_ATTR\n");
		return -1;
	}
	fs->bfSetId.domainId = *dom_id;
	fs->bfSetId.dirTag.num = 1;
	fs->bfSetId.dirTag.seq = (uint32_t)(ADVFS_TD_IN_USE | 1U);
	fs->state   = ADVFS_BFS_ODS_VALID;
	fs->cloneId = 0;
	fs->cloneCnt = 0;
	fs->numClones = 0;
	fs->mode    = 0755U;
	strncpy(fs->setName, fs_name, ADVFS_BFS_NAME_SZ - 1U);
	fs->setName[ADVFS_BFS_NAME_SZ - 1U] = '\0';
	if (advfs_fileset_entry_validate(fs) != ADVFS_E_OK) {
		fprintf(stderr, "mkfs_advfs: fileset_entry validate failed\n");
		return -1;
	}

	/* ---- Cell 1: root directory (tag 2) ----------------------------- */
	{
		advfs_extent_rec_t *xr;
		advfs_fs_stat_t    *st;

		mc = &page.bsMCA[1];
		mc->tag.num      = 2;
		mc->tag.seq      = (uint32_t)(ADVFS_TD_IN_USE | 2U);
		mc->bfSetTag.num = 1;
		mc->bfSetTag.seq = (uint32_t)(ADVFS_TD_IN_USE | 1U);
		mc->nextVdIndex  = 0;
		mc->nextMCId.cell = 0;
		mc->nextMCId.page = 0;
		mc->linkSegment  = 0;
		init_nil(mc);

		/* BSR_XTNTS: one extent pointing to rootdir data page */
		xr = (advfs_extent_rec_t *)bmtr_put(mc, ADVFS_BSR_XTNTS,
		    (uint16_t)sizeof(*xr));
		if (xr == NULL) {
			fprintf(stderr, "mkfs_advfs: BMT cell1 BSR_XTNTS\n");
			return -1;
		}
		xr->type              = ADVFS_BSXMT_APPEND;
		xr->blksPerPage       = ADVFS_PGSZ_IN_BLKS;
		xr->firstXtnt.mcellCnt = 1;
		xr->firstXtnt.xCnt    = 2;
		xr->firstXtnt.bsXA[0].bfPage = 0;
		xr->firstXtnt.bsXA[0].vdBlk  = L->rootdir_first;
		xr->firstXtnt.bsXA[1].bfPage = 1;
		xr->firstXtnt.bsXA[1].vdBlk  = ADVFS_XTNT_TERM;
		memset(&xr->chainMCId, 0, sizeof(xr->chainMCId));

		/* BMTR_FS_STAT: POSIX attributes for root directory */
		st = (advfs_fs_stat_t *)bmtr_put(mc, ADVFS_BMTR_FS_STAT,
		    (uint16_t)sizeof(*st));
		if (st == NULL) {
			fprintf(stderr, "mkfs_advfs: BMT cell1 BMTR_FS_STAT\n");
			return -1;
		}
		st->advfs_st_ino.num = ADVFS_W32(2);
		st->advfs_st_ino.seq = ADVFS_W32(ADVFS_TD_IN_USE | 2U);
		st->advfs_st_mode    = ADVFS_W32(S_IFDIR | 0755U);
		st->advfs_st_uid     = ADVFS_W32(0);
		st->advfs_st_gid     = ADVFS_W32(0);
		st->advfs_st_rdev    = ADVFS_W32(0);
		st->advfs_st_size    = ADVFS_W64(ADVFS_PGSZ);
		st->advfs_st_atime   = ADVFS_W64((uint64_t)create_tv->tv_sec);
		st->advfs_st_uatime  = ADVFS_W32((uint32_t)create_tv->tv_usec);
		st->advfs_st_mtime   = ADVFS_W64((uint64_t)create_tv->tv_sec);
		st->advfs_st_umtime  = ADVFS_W32((uint32_t)create_tv->tv_usec);
		st->advfs_st_ctime   = ADVFS_W64((uint64_t)create_tv->tv_sec);
		st->advfs_st_uctime  = ADVFS_W32((uint32_t)create_tv->tv_usec);
		st->advfs_st_flags   = ADVFS_W32(0);
		st->dir_tag.num      = ADVFS_W32(2);
		st->dir_tag.seq      = ADVFS_W32(ADVFS_TD_IN_USE | 2U);
		st->frag_id          = ADVFS_W32(0);
		st->advfs_st_nlink   = ADVFS_W32(2);
		st->frag_offset      = ADVFS_W32(0);
		st->_reserved        = ADVFS_W32(0);
		if (advfs_fs_stat_validate(st) != ADVFS_E_OK) {
			fprintf(stderr,
			    "mkfs_advfs: root dir fs_stat validate failed\n");
			return -1;
		}
	}

	off = (uint64_t)L->bmt_first * ADVFS_PGSZ;
	if (io->write(io->ctx, off, &page, sizeof(page)) != 0) {
		fprintf(stderr, "mkfs_advfs: write BMT\n");
		return -1;
	}
	if (io->read(io->ctx, off, &verify, sizeof(verify)) != 0) {
		fprintf(stderr, "mkfs_advfs: read-back BMT\n");
		return -1;
	}
	if (advfs_bmt_page_validate(&verify) != ADVFS_E_OK) {
		fprintf(stderr, "mkfs_advfs: BMT page validate failed\n");
		return -1;
	}

	/* ---- Write empty BMT pages 1 .. MK_INIT_BMT_PGS-1 -------------- */
	for (i = 1; i < MK_INIT_BMT_PGS; i++) {
		advfs_bmt_page_t ep;
		uint32_t c;

		memset(&ep, 0, sizeof(ep));
		ep.megaVersion  = BFD_ODS_LAST_VERSION;
		ep.pageId       = i;
		ep.nextFreePg   = (i + 1U < MK_INIT_BMT_PGS)
		    ? i + 1U : (uint32_t)-1;
		ep.freeMcellCnt = ADVFS_BSPG_CELLS;
		ep.nextfreeMCId.cell = 0;
		ep.nextfreeMCId.page = i;

		/* Build free chain: cell 0 → 1 → ... → 27 → NIL */
		for (c = 0; c < ADVFS_BSPG_CELLS; c++) {
			init_nil(&ep.bsMCA[c]);
			if (c + 1U < ADVFS_BSPG_CELLS) {
				ep.bsMCA[c].nextMCId.cell = c + 1U;
				ep.bsMCA[c].nextMCId.page = i;
			} else {
				ep.bsMCA[c].nextMCId.cell = 0;
				ep.bsMCA[c].nextMCId.page = 0;
			}
		}

		off = (uint64_t)(L->bmt_first + i) * ADVFS_PGSZ;
		if (io->write(io->ctx, off, &ep, sizeof(ep)) != 0) {
			fprintf(stderr,
			    "mkfs_advfs: write BMT page %u\n", i);
			return -1;
		}
		if (io->read(io->ctx, off, &verify, sizeof(verify)) != 0) {
			fprintf(stderr,
			    "mkfs_advfs: read-back BMT page %u\n", i);
			return -1;
		}
		if (advfs_bmt_page_validate(&verify) != ADVFS_E_OK) {
			fprintf(stderr,
			    "mkfs_advfs: BMT page %u validate failed\n", i);
			return -1;
		}
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* write_tagdir -- tag directory page 0 at block 96                   */
/* Mirrors tagdir_init_pg0() from bs_init.c                           */
/* ------------------------------------------------------------------ */
static int
write_tagdir(advfs_io_ops_t *io, const mk_layout_t *L)
{
	advfs_tdir_pg_t page;
	advfs_tdir_pg_t verify;
	uint64_t off;
	uint32_t i;

	memset(&page, 0, sizeof(page));

	page.tpPgHdr.currPage     = 0;
	page.tpPgHdr.nextFreePage = 0;
	/* Slots 1-2 allocated (fileset + root dir); next free is slot 3 */
	page.tpPgHdr.nextFreeMap  = 3;
	page.tpPgHdr.numAllocTMaps = 2;
	page.tpPgHdr.numDeadTMaps  = 0;

	/* Slot 0: anchor -- freeListHead=3 because slots 1-2 are taken */
	page.tMapA[0].u.anchor.freeListHead = 3;
	page.tMapA[0].u.anchor.unInitPg     = 1;

	/* Slot 1: in-use, default fileset -> BMT page 0, cell 0 */
	page.tMapA[1].u.inuse.seqNo    = (uint16_t)(ADVFS_TD_IN_USE | 1U);
	page.tMapA[1].u.inuse.vdIndex  = 1;
	page.tMapA[1].u.inuse.bfMCId.cell = 0;
	page.tMapA[1].u.inuse.bfMCId.page = 0;

	/* Slot 2: in-use, root directory -> BMT page 0, cell 1 */
	page.tMapA[2].u.inuse.seqNo    = (uint16_t)(ADVFS_TD_IN_USE | 2U);
	page.tMapA[2].u.inuse.vdIndex  = 1;
	page.tMapA[2].u.inuse.bfMCId.cell = 1;
	page.tMapA[2].u.inuse.bfMCId.page = 0;

	/* Slots 3..1021: free list chain */
	for (i = 3; i < ADVFS_TD_TAGS_PG; i++) {
		page.tMapA[i].u.free_slot.seqNo      = 0;
		page.tMapA[i].u.free_slot.nextFreeMap =
		    (i + 1U < ADVFS_TD_TAGS_PG) ? (uint32_t)(i + 1U) : 0U;
	}

	off = (uint64_t)L->tag_first * ADVFS_PGSZ;
	if (io->write(io->ctx, off, &page, sizeof(page)) != 0) {
		fprintf(stderr, "mkfs_advfs: write tagdir\n");
		return -1;
	}
	if (io->read(io->ctx, off, &verify, sizeof(verify)) != 0) {
		fprintf(stderr, "mkfs_advfs: read-back tagdir\n");
		return -1;
	}
	if (advfs_tdir_pg_hdr_validate(&verify.tpPgHdr) != ADVFS_E_OK) {
		fprintf(stderr, "mkfs_advfs: tagdir hdr validate failed\n");
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* write_rootdir_page -- root directory data page with . and ..       */
/* ------------------------------------------------------------------ */

/*
 * mk_dir_entry_size -- bytes for one directory entry.
 * Layout: header(8) + name(nc) + pad((4 - nc%4), always 1-4) + tag(8)
 */
static uint16_t
mk_dir_entry_size(uint32_t nc)
{
	uint32_t pad = 4U - (nc % 4U);
	return (uint16_t)(8U + nc + pad + 8U);
}

/*
 * mk_put_dir_entry -- write one dir entry into buf.
 */
static uint16_t
mk_put_dir_entry(uint8_t *buf, uint32_t tag_num, const char *name)
{
	uint32_t nc  = (uint32_t)strlen(name);
	uint32_t pad = 4U - (nc % 4U);
	uint16_t sz  = mk_dir_entry_size(nc);
	uint32_t tag_off = 8U + nc + pad;
	uint32_t full_seq = (uint32_t)(ADVFS_TD_IN_USE | tag_num);

	{
		uint32_t tag_le  = ADVFS_W32(tag_num);
		uint16_t sz_le   = ADVFS_W16(sz);
		uint16_t nc16_le = ADVFS_W16((uint16_t)nc);
		uint32_t seq_le  = ADVFS_W32(full_seq);

		memset(buf, 0, sz);
		memcpy(buf + 0, &tag_le, 4);
		memcpy(buf + 4, &sz_le, 2);
		memcpy(buf + 6, &nc16_le, 2);
		memcpy(buf + 8, name, nc);
		memcpy(buf + tag_off + 0, &tag_le, 4);
		memcpy(buf + tag_off + 4, &seq_le, 4);
	}
	return sz;
}

static int
write_rootdir_page(advfs_io_ops_t *io, const mk_layout_t *L)
{
	uint8_t page[ADVFS_PGSZ];
	uint8_t verify[ADVFS_PGSZ];
	advfs_dir_block_t trailer;
	uint32_t off_in_pg = 0;
	uint64_t disk_off;

	memset(page, 0, sizeof(page));

	/* . entry (points to tag 2) */
	off_in_pg += mk_put_dir_entry(&page[off_in_pg], 2, ".");
	/* .. entry (root is its own parent, points to tag 2) */
	off_in_pg += mk_put_dir_entry(&page[off_in_pg], 2, "..");

	/*
	 * Free-space entry: covers all remaining usable space in the page.
	 * tag_num = 0 (free), size = remaining bytes, namecount = 0.
	 * Without this entry, the directory iterator stops at the end of
	 * ".." and never discovers the free space — causing ENOSPC on the
	 * very first file create.
	 */
	{
		uint32_t free_space = (uint32_t)ADVFS_DIR_USABLE_SZ - off_in_pg;
		uint32_t tag_zero = 0;
		uint16_t fsz  = ADVFS_W16((uint16_t)free_space);
		uint16_t fnc  = 0;	/* endian-invariant */

		memcpy(&page[off_in_pg + 0], &tag_zero, 4);	/* tag_num = 0 */
		memcpy(&page[off_in_pg + 4], &fsz, 2);		/* size */
		memcpy(&page[off_in_pg + 6], &fnc, 2);		/* namecount = 0 */
		/* rest of free entry is already zeroed by memset */
	}

	/* Directory block trailer at ADVFS_DIR_BLOCK_OFF */
	memset(&trailer, 0, sizeof(trailer));
	trailer.lastEntry_offset = off_in_pg - mk_dir_entry_size(2);
	/* largestFreeSpace is the size of the largest contiguous free
	 * region in the page.  For a freshly-formatted root directory
	 * with only "." and ".." entries, all remaining space is one
	 * contiguous free region. */
	trailer.largestFreeSpace = (uint32_t)ADVFS_DIR_USABLE_SZ - off_in_pg;
	trailer.pageType         = ADVFS_DIR_PAGE_SEQ;
	memcpy(&page[ADVFS_DIR_BLOCK_OFF], &trailer, sizeof(trailer));

	if (advfs_dir_block_validate(
	    (const advfs_dir_block_t *)(const void *)
	    &page[ADVFS_DIR_BLOCK_OFF]) != ADVFS_E_OK) {
		fprintf(stderr, "mkfs_advfs: rootdir trailer validate failed\n");
		return -1;
	}

	disk_off = (uint64_t)L->rootdir_first * ADVFS_PGSZ;
	if (io->write(io->ctx, disk_off, page, sizeof(page)) != 0) {
		fprintf(stderr, "mkfs_advfs: write rootdir page\n");
		return -1;
	}
	if (io->read(io->ctx, disk_off, verify, sizeof(verify)) != 0) {
		fprintf(stderr, "mkfs_advfs: read-back rootdir page\n");
		return -1;
	}
	if (advfs_dir_block_validate(
	    (const advfs_dir_block_t *)(const void *)
	    &verify[ADVFS_DIR_BLOCK_OFF]) != ADVFS_E_OK) {
		fprintf(stderr, "mkfs_advfs: rootdir page validate failed\n");
		return -1;
	}

	/* Iterator-based readback: walk the directory page with the same
	 * iterator the kernel uses.  This catches free-space sentinel bugs
	 * (like the missing free entry that caused the original ENOSPC). */
	{
		advfs_dir_iter_t dit;
		const advfs_dir_entry_t *de;
		int n_entries = 0;

		advfs_dir_iter_init(&dit, verify);
		while ((de = advfs_dir_iter_next(&dit)) != NULL)
			n_entries++;
		/* Expect at least 3: ".", "..", and the free-space entry */
		if (n_entries < 3) {
			fprintf(stderr,
			    "mkfs_advfs: rootdir iterator found only %d "
			    "entries (expected >= 3)\n", n_entries);
			return -1;
		}
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* write_sbm -- SBM page(s) at sbm_first                              */
/* Mirrors init_sbm() from bs_init.c                                  */
/* ------------------------------------------------------------------ */
static int
write_sbm(advfs_io_ops_t *io, const mk_layout_t *L)
{
	advfs_sbm_page_t page, verify;
	uint64_t off;
	uint32_t pg;
	uint32_t first_bits, second_bits;
	uint32_t sbm_first_page, sbm_first_bit;

	/*
	 * Despite their names, layout fields (*_first, *_blks) are
	 * effectively in page units: mk_compute_layout multiplies
	 * by ADVFS_PGSZ_IN_BLKS and rounds up to MK_STG_CLUSTER,
	 * then mkfs writes at offset = field * ADVFS_PGSZ.  Since
	 * each SBM bit = 1 page, field values map directly to SBM
	 * bit indices.  No division needed.
	 */

	/* first range: reserved + rbmt + bmt + boot + tag + rootdir */
	first_bits = MSFS_RESERVED_BLKS + L->rbmt_blks + L->bmt_blks +
	    L->boot_blks + L->tag_blks + L->rootdir_blks;

	/* second range: SBM itself (preallocBlks=0), and the journal */
	second_bits    = L->sbm_blks + L->log_pgs;
	sbm_first_page = L->sbm_first / ADVFS_SBM_BITS;
	sbm_first_bit  = L->sbm_first % ADVFS_SBM_BITS;

	for (pg = 0; pg < L->sbm_pgs; pg++) {
		uint32_t set_bits;

		memset(&page, 0, sizeof(page));

		if (first_bits > 0U) {
			set_bits = first_bits < ADVFS_SBM_BITS ?
			    first_bits : ADVFS_SBM_BITS;
			mk_sbm_set_bits(&page, 0, set_bits);
			first_bits -= set_bits;
		}

		if (second_bits > 0U && pg >= sbm_first_page) {
			if (pg == sbm_first_page) {
				uint32_t avail = ADVFS_SBM_BITS - sbm_first_bit;
				set_bits = second_bits < avail ?
				    second_bits : avail;
				mk_sbm_set_bits(&page, sbm_first_bit, set_bits);
			} else {
				set_bits = second_bits < ADVFS_SBM_BITS ?
				    second_bits : ADVFS_SBM_BITS;
				mk_sbm_set_bits(&page, 0, set_bits);
			}
			second_bits -= set_bits;
		}

		off = (uint64_t)(L->sbm_first + pg) * ADVFS_PGSZ;
		if (io->write(io->ctx, off, &page, sizeof(page)) != 0) {
			fprintf(stderr, "mkfs_advfs: write SBM page %u\n", pg);
			return -1;
		}
		if (io->read(io->ctx, off, &verify, sizeof(verify)) != 0 ||
		    memcmp(&page, &verify, sizeof(page)) != 0) {
			fprintf(stderr, "mkfs_advfs: read-back SBM page %u\n",
			    pg);
			return -1;
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* write_log -- an empty journal: only zeros, as the kernel makes it   */
/* ------------------------------------------------------------------ */
static int
write_log(advfs_io_ops_t *io, const mk_layout_t *L)
{
	uint8_t page[ADVFS_PGSZ], verify[ADVFS_PGSZ];
	uint64_t off;
	uint32_t pg;

	memset(page, 0, sizeof(page));
	for (pg = 0; pg < L->log_pgs; pg++) {
		off = (uint64_t)(L->log_first + pg) * ADVFS_PGSZ;
		if (io->write(io->ctx, off, page, sizeof(page)) != 0 ||
		    io->read(io->ctx, off, verify, sizeof(verify)) != 0 ||
		    memcmp(page, verify, sizeof(page)) != 0) {
			fprintf(stderr, "mkfs_advfs: write journal page %u\n",
			    pg);
			return -1;
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* parse_size -- parse "64m", "128k", "1g" etc.  0 if it is no size   */
/* ------------------------------------------------------------------ */
static uint64_t
parse_size(const char *s)
{
	uint64_t v;
	unsigned int shift = 0;
	char *end;

	if (*s < '0' || *s > '9')
		return 0;	/* strtoull() takes a sign and spaces */
	errno = 0;
	v = (uint64_t)strtoull(s, &end, 10);
	if (errno != 0)
		return 0;
	switch (*end) {
	case 'k': case 'K': shift = 10; break;
	case 'm': case 'M': shift = 20; break;
	case 'g': case 'G': shift = 30; break;
	case 't': case 'T': shift = 40; break;
	default: break;
	}
	if (shift != 0)
		end++;
	if (*end != '\0' || v > (UINT64_MAX >> shift))
		return 0;
	return v << shift;
}

/* Where other file systems, partition tables and volume managers sign */
static const struct {
	uint32_t	off;
	uint8_t		len;
	const char	*magic;
	const char	*name;
} signatures[] = {
	{ 0,      4, "XFSB",			"XFS" },
	{ 0,      4, "\x45\x3d\xcd\x28",	"cramfs" },
	{ 0,      4, "\xce\xfa\xad\x1b",	"BFS" },
	{ 0,      4, "hsqs",			"squashfs" },
	{ 0,      6, "LUKS\xba\xbe",		"LUKS" },
	{ 0,      4, "\xfc\x4e\x2b\xa9",	"a RAID member" },
	{ 32,     4, "NXSB",			"APFS" },
	{ 3,      8, "NTFS    ",		"NTFS" },
	{ 3,      8, "EXFAT   ",		"exFAT" },
	{ 54,     3, "FAT",			"FAT" },
	{ 82,     5, "FAT32",			"FAT" },
	{ 512,    8, "EFI PART",		"a GPT partition table" },
	{ 4096,   8, "EFI PART",		"a GPT partition table" },
	/* Disks of Tru64 UNIX have one, too */
	{ 64,     4, "\x57\x45\x56\x82",	"a BSD disklabel" },
	{ 512,    4, "\x57\x45\x56\x82",	"a BSD disklabel" },
	{ 0,      8, "LABELONE",		"LVM" },
	{ 512,    8, "LABELONE",		"LVM" },
	{ 1024,   8, "LABELONE",		"LVM" },
	{ 1536,   8, "LABELONE",		"LVM" },
	{ 510,    2, "\x55\xaa",		"a boot sector" },
	{ 1024,   4, "\x10\x20\xf5\xf2",	"F2FS" },
	{ 1024,   4, "\xe2\xe1\xf5\xe0",	"EROFS" },
	{ 1024,   2, "H+",			"HFS+" },
	{ 1024,   2, "HX",			"HFS+" },
	{ 1030,   2, "\x34\x34",		"NILFS2" },
	{ 1040,   2, "\x7f\x13",		"MINIX" },
	{ 1040,   2, "\x8f\x13",		"MINIX" },
	{ 1040,   2, "\x68\x24",		"MINIX" },
	{ 1040,   2, "\x78\x24",		"MINIX" },
	{ 1048,   2, "\x5a\x4d",		"MINIX" },
	{ 1080,   2, "\x53\xef",		"ext2, ext3 or ext4" },
	{ 4096,   4, "\xfc\x4e\x2b\xa9",	"a RAID member" },
	{ 4120,   8, "\xc6\x85\x73\xf6\x4e\x1a\x45\xca", "bcache" },
	{ 4120,   8, "\xc6\x85\x73\xf6\x66\xce\x90\xa9", "bcachefs" },
	{ 9564,   4, "\x19\x01\x54\x19",	"UFS2" },
	{ 9564,   4, "\x54\x19\x01\x00",	"UFS" },
	/* MSFS_MAGIC, for blocks of 512 bytes */
	{ ADVFS_TRU64_MAGIC_OFF, 4, "\x53\x19\x08\x11",
	    "an AdvFS volume of Tru64 UNIX" },
	{ 32768,  4, "JFS1",			"JFS" },
	{ 32769,  5, "CD001",			"ISO 9660" },
	{ 32769,  5, "BEA01",			"UDF" },
	{ 65536,  4, "\x01\x16\x19\x70",	"GFS2" },
	{ 65588,  6, "ReIsEr",			"ReiserFS" },
	{ 65600,  8, "_BHRfS_M",		"Btrfs" },
	{ 66908,  4, "\x19\x01\x54\x19",	"UFS2" },
};

/* Swap space signs at the end of a page, of any size.  With the image of a
 * hibernated system it has another signature. */
static bool
is_swap(const uint8_t *buf, size_t len)
{
	static const char *const magic[] = { "SWAPSPACE2", "SWAP-SPACE",
	    "S1SUSPEND", "S2SUSPEND", "ULSUSPEND",
	    "\xed\xc3\x02\xe9\x98\x56\xe5\x0c" };
	size_t pg, i;

	for (pg = 4096; pg <= 65536U && pg <= len; pg *= 2U) {
		for (i = 0; i < sizeof(magic) / sizeof(magic[0]); i++) {
			if (memcmp(buf + pg - 10U, magic[i],
			    strlen(magic[i])) == 0)
				return true;
		}
	}
	return false;
}

/* What signs at the end: RAID with metadata 0.90 or 1.0, and GPT.  Sets where
 * it is.  An end that cannot be read can have any of them. */
static const char *
tail_signature(int fd, uint64_t *off)
{
	static const char raid[] = "\xfc\x4e\x2b\xa9";
	uint64_t sz = advfs_io_posix_size(fd), at[4];
	uint8_t buf[8];
	ssize_t n;
	int i;

	if (sz < 2U * 65536U)
		return NULL;
	at[0] = (sz & ~(uint64_t)65535U) - 65536U;
	at[1] = ((sz / 512U - 16U) & ~(uint64_t)7U) * 512U;
	at[2] = (sz / 512U - 1U) * 512U;
	at[3] = (sz / 4096U - 1U) * 4096U;	/* sectors of 4 KiB */
	for (i = 0; i < 4; i++) {
		*off = at[i];
		do {
			n = pread(fd, buf, sizeof(buf), (off_t)at[i]);
		} while (n < 0 && errno == EINTR);
		if (n != (ssize_t)sizeof(buf))
			return "an end that cannot be read";
		if (i < 2 ? memcmp(buf, raid, 4) == 0 :
		    memcmp(buf, "EFI PART", 8) == 0)
			return i < 2 ? "a RAID member" :
			    "a GPT partition table";
	}
	return NULL;
}

/* Whether len bytes from off on are zeros.  Those behind the end are. */
static bool
only_zeros(int fd, uint64_t off, uint64_t len)
{
	static uint8_t buf[8U * ADVFS_PGSZ];
	size_t want;
	ssize_t n;

	for (; len > 0; off += (uint64_t)n, len -= (uint64_t)n) {
		want = len < sizeof(buf) ? (size_t)len : sizeof(buf);
		do {
			n = pread(fd, buf, want, (off_t)off);
		} while (n < 0 && errno == EINTR);
		if (n < 0)
			return false;	/* not known */
		if (n == 0)
			break;
		if (buf[0] != 0 ||
		    memcmp(buf, buf + 1, (size_t)n - 1U) != 0)
			return false;
	}
	return true;
}

/*
 * Whether there is nothing behind the start of the target.  All of an image is
 * read, but its holes.  On a device that would take hours: look where the
 * first partition of a disk begins, and at some other places.
 */
static bool
rest_empty(int fd, bool is_blk)
{
	const uint64_t mb = 1024U * 1024U;
	uint64_t sz = advfs_io_posix_size(fd), at;
	off_t from = 0, to;

	if (is_blk) {
		for (at = mb; at < sz; at *= 2U) {
			if (!only_zeros(fd, at, mb / 4U))
				return false;
		}
		return sz < mb || only_zeros(fd, sz - mb, mb);
	}
#ifdef SEEK_DATA
	while ((from = lseek(fd, from, SEEK_DATA)) >= 0) {
		to = lseek(fd, from, SEEK_HOLE);
		if (to <= from)
			break;
		if (!only_zeros(fd, (uint64_t)from, (uint64_t)(to - from)))
			return false;
		from = to;
	}
	if (from < 0 && errno == ENXIO)
		return true;		/* no more data */
	from = 0;
#endif
	to = (off_t)sz;
	return only_zeros(fd, (uint64_t)from, (uint64_t)to);
}

/* ------------------------------------------------------------------ */
/* may_overwrite -- keep data from being lost by mistake.              */
/* Asks if there is somebody to ask.  A script needs -F to replace     */
/* anything, also what is not known, or a volume of AdvFS.             */
/* ------------------------------------------------------------------ */
static bool
may_overwrite(int fd, const char *path, bool is_blk)
{
	/* All common file systems have something in the first 256 KiB */
	static uint8_t buf[(MSFS_RESERVED_BLKS + 1) * ADVFS_PGSZ];
	const char *what = NULL, *tail;
	uint64_t off;
	FILE *tty;
	bool ours, newer;
	size_t i, len = 0;
	uint32_t magic, old;
	ssize_t n;
	int c, first;

	while (len < sizeof(buf)) {
		n = pread(fd, buf + len, sizeof(buf) - len, (off_t)len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			fprintf(stderr, "mkfs_advfs: read %s: %s\n", path,
			    strerror(errno));
			return false;
		}
		if (n == 0)
			break;
		len += (size_t)n;
	}
	tail = tail_signature(fd, &off);
	magic = 0;
	i = (size_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ + MSFS_MAGIC_OFFSET;
	if (i + sizeof(magic) <= len)
		memcpy(&magic, buf + i, sizeof(magic));
	ours = ADVFS_R32(magic) == MSFS_MAGIC;
	i = (size_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ + ADVFS_DOMAIN_ROOT_OFF;
	if (i + sizeof(magic) <= len)
		memcpy(&magic, buf + i, sizeof(magic));
	newer = ADVFS_R32(magic) == ADVFS_MAGIC_V5;
	old = ADVFS_W32(MSFS_MAGIC);

	/*
	 * Others first: they may leave the AdvFS magic behind, while
	 * wipe_signatures() removes theirs.
	 */
	for (i = 0; i < sizeof(signatures) / sizeof(signatures[0]); i++) {
		/* Left from before the module added the disk to a domain */
		if ((ours || newer) &&
		    signatures[i].off == ADVFS_TRU64_MAGIC_OFF &&
		    memcmp(signatures[i].magic, &old, 4) == 0)
			continue;
		if (signatures[i].off + signatures[i].len <= len &&
		    memcmp(buf + signatures[i].off, signatures[i].magic,
		    signatures[i].len) == 0) {
			what = signatures[i].name;
			break;
		}
	}
	if (what == NULL && is_swap(buf, len))
		what = "swap space";
	/* ZFS has 128 uberblocks, one for each KiB, and uses some of them */
	for (i = 131072; what == NULL && i + 4U <= len; i += 1024U) {
		if (memcmp(buf + i, "\x0c\xb1\xba\x00", 4) == 0)
			what = "ZFS";
	}
	if (what == NULL)
		what = tail;
	if (what == NULL && newer)
		what = "an AdvFS volume of version 5";
	if (what == NULL && ours)
		what = "an AdvFS volume";
	for (i = 0; i < len && what == NULL; i++) {
		if (buf[i] != 0)
			what = "data";
	}
	if (what == NULL && !rest_empty(fd, is_blk))
		what = "data";
	if (what == NULL)
		return true;
	/* The messages can go to a file */
	tty = isatty(STDIN_FILENO) ? fopen("/dev/tty", "w") : NULL;
	if (tty == NULL) {
		fprintf(stderr, "mkfs_advfs: %s has %s on it, use -F to "
		    "overwrite it\n", path, what);
		return false;
	}
	fprintf(tty, "%s has %s on it.  Overwrite it? (y/N) ", path, what);
	fclose(tty);
	first = c = getchar();
	while (c != '\n' && c != EOF)
		c = getchar();
	return first == 'y' || first == 'Y';
}

bool
make_random(void *buf, uint32_t len)
{
	int fd = open("/dev/urandom", O_RDONLY);
	ssize_t n;

	if (fd < 0) {
		fprintf(stderr, "mkfs_advfs: /dev/urandom: %s\n",
		    strerror(errno));
		return false;
	}
	do {
		n = read(fd, buf, len);
	} while (n < 0 && errno == EINTR);
	close(fd);
	if (n != (ssize_t)len) {
		fprintf(stderr, "mkfs_advfs: cannot read /dev/urandom\n");
		return false;
	}
	return true;
}

/* A random (version 4) UUID */
static bool
make_uuid(advfs_uuid_t *uuid)
{
	if (!make_random(uuid->bytes, sizeof(uuid->bytes)))
		return false;
	uuid->bytes[6] = (uint8_t)((uuid->bytes[6] & 0x0fU) | 0x40U);
	uuid->bytes[8] = (uint8_t)((uuid->bytes[8] & 0x3fU) | 0x80U);
	return true;
}

/* Clear the superblock, so that nothing mounts what went wrong */
static void
invalidate(int fd)
{
	const off_t off = (off_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ;
	static const uint8_t page[ADVFS_PGSZ];
	uint8_t back[ADVFS_PGSZ];

	if (pwrite(fd, page, sizeof(page), off) != (ssize_t)sizeof(page) ||
	    fsync(fd) != 0 ||
	    pread(fd, back, sizeof(back), off) != (ssize_t)sizeof(back) ||
	    memcmp(page, back, sizeof(page)) != 0)
		fprintf(stderr, "mkfs_advfs: cannot clear the superblock: do "
		    "not use the volume\n");
}

/* Read the volume the way every other tool does, and check all of it */
static int
check_volume(int fd, const char *path, const uint8_t sb[ADVFS_PGSZ])
{
	advfs_check_opt_t opt = { stderr, false, false, false, false,
	    NULL, NULL };
	advfs_check_res_t res;
	struct stat a, b;
	char *paths[1];
	advfs_dom_t dom;
	int rc;
#ifdef __NetBSD__
	char fdpath[32];

	/* A block device can only be opened once.  This is a dup() of fd. */
	snprintf(fdpath, sizeof(fdpath), "/dev/fd/%d", fd);
	path = fdpath;
#endif

	paths[0] = strdup(path);
	if (paths[0] == NULL) {
		fprintf(stderr, "mkfs_advfs: out of memory\n");
		return -1;
	}
	rc = advfs_dom_open(&dom, paths, 1, 0);
	free(paths[0]);
	if (rc != ADVFS_E_OK)
		return -1;
	if (fstat(fd, &a) != 0 || fstat(dom.vol[0].fd, &b) != 0 ||
	    a.st_dev != b.st_dev || a.st_ino != b.st_ino) {
		fprintf(stderr, "mkfs_advfs: %s: this is another file now\n",
		    path);
		advfs_dom_close(&dom);
		return -1;
	}
	/* In memory: it is not on the disk yet */
	if (advfs_dom_write(&dom, 1, MSFS_FAKE_SB_BLK, sb) != ADVFS_E_OK ||
	    advfs_dom_identify(&dom) != ADVFS_E_OK) {
		fprintf(stderr, "mkfs_advfs: cannot check the new volume\n");
		advfs_dom_close(&dom);
		return -1;
	}
	advfs_check(&dom, &opt, &res);
	advfs_dom_close(&dom);
	if (res.fatal || res.nerr > 0 || res.nleak > 0) {
		fprintf(stderr, "mkfs_advfs: the new volume has errors\n");
		return -1;
	}
	return 0;
}

/* Whether a loop device uses the target */
static bool
in_loop(int fd, const char *path)
{
	struct stat st;

	if (fstat(fd, &st) == 0 && !advfs_image_in_use(&st))
		return false;
	fprintf(stderr, "mkfs_advfs: %s: a loop device uses it (mounted?)\n",
	    path);
	return true;
}

/* ------------------------------------------------------------------ */
/* open_target -- open an image file or block device for formatting    */
/*                                                                    */
/* A block device is opened O_EXCL, which Linux refuses with EBUSY     */
/* while the device is mounted or otherwise claimed.  Nothing is       */
/* written here, and all that follows uses the descriptor: the path    */
/* can lead to something else later.  *created says whether the image  */
/* is a new one, which needs may_create.                               */
/* ------------------------------------------------------------------ */
static int
open_target(const char *path, bool may_create, bool *is_blk, bool *created)
{
	struct stat st;
	int fd;

	*created = false;
	*is_blk = stat(path, &st) == 0 && S_ISBLK(st.st_mode);
	/* It can be a FIFO */
	fd = open(path, O_RDWR | O_NONBLOCK | (*is_blk ? O_EXCL : 0));
	if (fd < 0 && errno == ENOENT && may_create) {
		fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0644);
		*created = fd >= 0;
	}
	if (fd < 0) {
		fprintf(stderr, "mkfs_advfs: open %s: %s%s\n", path,
		    strerror(errno), errno == EBUSY ?
		    " (mounted or in use?)" : "");
		return -1;
	}

	/* Decide from the opened object; the path may have changed. */
	if (fstat(fd, &st) != 0) {
		fprintf(stderr, "mkfs_advfs: fstat %s: %s\n", path,
		    strerror(errno));
		goto fail;
	}
	if (*is_blk ? !S_ISBLK(st.st_mode) : !S_ISREG(st.st_mode)) {
		fprintf(stderr, "mkfs_advfs: %s: not a regular file or "
		    "block device\n", path);
		goto fail;
	}

	if (!advfs_fd_lock(fd, path))
		goto fail;
	if (in_loop(fd, path))
		goto fail;
	return fd;

fail:
	close(fd);
	return -1;
}

/* Make an image of img_size bytes, or see that a device has end bytes */
static int
size_target(int fd, const char *path, uint64_t end, uint64_t img_size,
    bool is_blk)
{
	uint8_t page[ADVFS_PGSZ];

	if (is_blk) {
		/* The last page must exist, or the volume cannot mount. */
		if (pread(fd, page, sizeof(page),
		    (off_t)(end - ADVFS_PGSZ)) != (ssize_t)sizeof(page)) {
			fprintf(stderr, "mkfs_advfs: %s: cannot read the last "
			    "page of the requested size (device too small?)\n",
			    path);
			return -1;
		}
	/* First whether the file system can hold it, while the old content is
	 * still there */
	} else if (ftruncate(fd, (off_t)img_size) != 0 ||
	    ftruncate(fd, 0) != 0 ||
	    ftruncate(fd, (off_t)img_size) != 0) {
		fprintf(stderr, "mkfs_advfs: ftruncate: %s\n",
		    strerror(errno));
		return -1;
	}
	return 0;
}

static int
flush(advfs_io_ops_t *io)
{
	if (io->flush(io->ctx) == 0)
		return 0;
	fprintf(stderr, "mkfs_advfs: flush failed\n");
	return -1;
}

static int
wipe(advfs_io_ops_t *io, uint64_t pg, uint64_t end)
{
	uint8_t page[ADVFS_PGSZ];

	memset(page, 0, sizeof(page));
	for (; pg < end; pg++) {
		if (io->write(io->ctx, pg * ADVFS_PGSZ, page,
		    sizeof(page)) != 0) {
			fprintf(stderr, "mkfs_advfs: wipe page %llu "
			    "failed\n", (unsigned long long)pg);
			return -1;
		}
	}
	return 0;
}

/* The place of the far copy of a version 5 volume that is there, or 0 */
static uint64_t
old_far_copy(int fd)
{
	const uint64_t size = advfs_io_posix_size(fd);
	advfs5_hdrs_t hs;
	uint64_t pos;

	if (!advfs5_hdrs_read(fd, size, &hs))
		return 0;
	pos = ADVFS_R64(hs.copy[hs.best].h.far_pos);
	return pos < size && size - pos >= ADVFS_PGSZ ? pos : 0;
}

/* All that is in front of the metadata of version 4, with the header and its
 * near copy, and the far copy at byte old */
static int
wipe_headers(advfs_io_ops_t *io, uint64_t old, uint64_t end)
{
	if (wipe(io, 0, MSFS_RESERVED_BLKS) != 0 ||
	    /* The new volume does not need it if it ends in front of it */
	    (old != 0 && wipe(io, old / ADVFS_PGSZ, old / ADVFS_PGSZ + 1U) !=
	    0 && old < end))
		return -1;
	return flush(io);
}

/* ------------------------------------------------------------------ */
/* wipe_signatures -- zero the pages up to the first one of the RBMT,  */
/* the far copy of the header of an old volume of version 5, and the   */
/* last 1 MiB of the device, and of a volume that is smaller, where    */
/* other filesystems, ZFS and RAID keep the signatures that blkid      */
/* looks for.  Must run before any metadata is written, because the    */
/* ranges can overlap it on a small device.                            */
/* ------------------------------------------------------------------ */
static int
wipe_signatures(advfs_io_ops_t *io, int fd, uint64_t blk_cnt, bool discard)
{
	uint8_t page[ADVFS_PGSZ];
	const uint64_t old = old_far_copy(fd);
	uint64_t pg = blk_cnt > MK_WIPE_TAIL_PGS ?
	    blk_cnt - MK_WIPE_TAIL_PGS : 0;
	uint64_t off, end = blk_cnt * ADVFS_PGSZ;
	uint64_t sz = advfs_io_posix_size(fd);
	int err;

	/* A power cut in the middle of it may not leave a header without its
	 * metadata, or the page that fsck makes a superblock of version 4 from.
	 * The blocks need not read as zeros after it, so all else is the
	 * same. */
	if (discard && (wipe_headers(io, old, end) != 0 ||
	    wipe(io, MSFS_RESERVED_BLKS, MSFS_RESERVED_BLKS + 1U) != 0 ||
	    flush(io) != 0))
		return -1;
	err = discard ? advfs_io_posix_discard(fd, 0, end) : 0;
	if (err != 0 && err != ENOTSUP)
		fprintf(stderr, "mkfs_advfs: the device cannot be discarded: "
		    "%s\n", strerror(err));
	/*
	 * An old superblock or header may not come back with new metadata
	 * behind it, or with an end that is lost.  So they go first, and the
	 * metadata page that a superblock of version 4 can be made from again.
	 * The far copy of a header would lead a search to the old volume.
	 */
	memset(page, 0, sizeof(page));
	if (wipe_headers(io, old, end) != 0 ||
	    wipe(io, MSFS_RESERVED_BLKS, MSFS_RESERVED_BLKS + 1U) != 0 ||
	    wipe(io, pg > MSFS_RESERVED_BLKS ? pg : MSFS_RESERVED_BLKS + 1U,
	    blk_cnt) != 0 || flush(io) != 0)
		return -1;
	off = sz > MK_WIPE_TAIL_PGS * ADVFS_PGSZ ?
	    sz - MK_WIPE_TAIL_PGS * ADVFS_PGSZ : 0;
	for (off = off > end ? off : end; off < sz; off += sizeof(page)) {
		if (io->write(io->ctx, off, page, sz - off < sizeof(page) ?
		    (size_t)(sz - off) : sizeof(page)) != 0)
			break;
	}
	/* The volume does not need it, so a later flush may not fail for it */
	if (off < sz || io->flush(io->ctx) != 0)
		fprintf(stderr, "mkfs_advfs: cannot clear the end of the "
		    "device\n");
	return 0;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */
static int
usage(void)
{
	fprintf(stderr,
	    "usage: mkfs_advfs [-F] [-s size[kmgt]] [-l size[kmgt]] "
	    "[-f fileset] <device|image>\n"
	    "  -F  overwrite whatever is there, without asking\n"
	    "  -s  size, by default that of the device or the image\n"
	    "  -l  size of the journal, 272k to 512m; without it the first "
	    "mount makes one\n"
	    "  -f  name of the fileset (default)\n"
	    "  -b 8192 and -d <domain> are accepted, but change nothing\n"
	    "  -x v5  make a volume of version 5.  EXPERIMENTAL: its format can "
	    "still\n     change, and then nothing can read it any more.  "
	    "With it:\n"
	    "     -b  block size, 4k (the default), 16k or 64k\n"
	    "     -l  size of the log, up to 1g and a quarter of the volume\n"
	    "     -d  name of the file system\n"
	    "     -K  do not discard the device first\n");
	return 1;
}

/* A volume of version 5.  The target is open, and closed here. */
static int
main_v5(struct v5 *m, int fd, bool is_blk, bool created, bool force)
{
	uint64_t end;
	advfs_io_ops_t io;

	if (m->size == 0)
		m->size = advfs_io_posix_size(fd);
	if (m->size == 0) {
		fprintf(stderr, "mkfs_advfs: %s: no size given, and there is "
		    "none to take\n", m->path);
		goto refused;
	}
	if (m->size > INT64_MAX) {
		fprintf(stderr, "mkfs_advfs: size too large\n");
		goto refused;
	}
	m->sector = advfs5_vol_sector(fd);
	if (!v5_plan(m))
		goto refused;
	if (!force && !may_overwrite(fd, m->path, is_blk)) {
		fprintf(stderr, "mkfs_advfs: nothing written\n");
		goto refused;
	}
	end = m->nblk * m->blk_size;
	/* The question can have waited for hours */
	if (in_loop(fd, m->path) ||
	    size_target(fd, m->path, end - end % ADVFS_PGSZ, m->size,
	    is_blk) != 0)
		goto refused;
	advfs_io_posix_init(&io, &fd);
	if ((is_blk && wipe_signatures(&io, fd, end / ADVFS_PGSZ,
	    !m->keep) != 0) ||
	    v5_make(m, fd) != 0) {
		invalidate(fd);
		close(fd);
		return 1;
	}
	close(fd);
	printf("mkfs_advfs: %s (version 5, EXPERIMENTAL: %llu blocks of %u "
	    "bytes, log of %llu MiB)\n", m->path, (unsigned long long)m->nblk,
	    m->blk_size, (unsigned long long)(m->log_cnt * m->blk_size >> 20));
	return 0;

refused:
	close(fd);
	if (created)
		(void)unlink(m->path);
	return 1;
}

int
main(int argc, char *argv[])
{
	const char *img_path    = NULL;
	const char *domain_name = NULL;
	const char *blk_arg = NULL;
	const char *log_arg = NULL;
	const char *fileset_name = "default";
	uint64_t    img_size    = 0;
	uint64_t    log_size    = 0;
	uint64_t    min_pgs;
	uint64_t    blk_size;
	uint32_t    vd_blk_cnt  = 0;
	int         fd = -1;
	int         opt;
	int         rc = 0;
	bool        is_blk, created, force = false;
	bool        v5 = false, keep = false;
	struct v5   m;
	uint8_t     sb[ADVFS_PGSZ];
	advfs_io_ops_t  io;
	mk_layout_t     layout;
	advfs_domain_id_t dom_id;
	advfs_uuid_t      dom_uuid;
	struct timeval    tv;

	/* Or the target gets the descriptor of the messages */
	if (!advfs_io_posix_std()) {
		perror("mkfs_advfs: /dev/null");
		return 1;
	}
	while ((opt = getopt(argc, argv, "FKs:l:b:d:f:x:")) != -1) {
		switch (opt) {
		case 's':
			img_size = parse_size(optarg);
			if (img_size == 0) {
				fprintf(stderr, "mkfs_advfs: \"%s\" is not a "
				    "size\n", optarg);
				return 1;
			}
			break;
		case 'l':
			log_arg = optarg;
			break;
		case 'F':
			force = true;
			break;
		case 'K':
			keep = true;
			break;
		case 'b':
			blk_arg = optarg;
			break;
		case 'x':
			if (strcmp(optarg, "v5") != 0)
				return usage();
			v5 = true;
			break;
		case 'd':
			domain_name = optarg;
			break;
		case 'f':
			fileset_name = optarg;
			if (*optarg == '\0' ||
			    strlen(optarg) >= ADVFS_BFS_NAME_SZ) {
				fprintf(stderr, "mkfs_advfs: a fileset name "
				    "has 1 to %d bytes\n",
				    ADVFS_BFS_NAME_SZ - 1);
				return 1;
			}
			break;
		default:
			return usage();
		}
	}

	if (optind < argc)
		img_path = argv[optind++];

	/* Legacy positional: mkfs_advfs <image> <size> */
	if (optind < argc && img_size == 0) {
		img_size = parse_size(argv[optind++]);
		if (img_size == 0)
			return usage();
	}
	if (img_path == NULL || optind < argc)
		return usage();
	if (log_arg != NULL)
		log_size = parse_size(log_arg);
	if (v5) {
		memset(&m, 0, sizeof(m));
		m.path = img_path;
		m.fileset = fileset_name;
		m.name = domain_name != NULL ? domain_name : "";
		m.size = img_size;
		m.log_size = log_size;
		m.keep = keep;
		blk_size = blk_arg == NULL ? 4096U : parse_size(blk_arg);
		if (blk_size != 4096U && blk_size != 16384U &&
		    blk_size != 65536U) {
			fprintf(stderr, "mkfs_advfs: version 5 has blocks of "
			    "4096, 16384 or 65536 bytes\n");
			return 1;
		}
		m.blk_size = (uint32_t)blk_size;
		if (strlen(m.name) >= 64U) {
			fprintf(stderr, "mkfs_advfs: a name has at most 63 "
			    "bytes\n");
			return 1;
		}
		if (log_arg != NULL && log_size == 0) {
			fprintf(stderr, "mkfs_advfs: \"%s\" is not a size\n",
			    log_arg);
			return 1;
		}
		fd = open_target(img_path, img_size != 0, &is_blk, &created);
		return fd < 0 ? 1 : main_v5(&m, fd, is_blk, created, force);
	}
	if (keep) {
		fprintf(stderr, "mkfs_advfs: -K is for version 5: version 4 "
		    "discards nothing\n");
		return 1;
	}
	if (blk_arg != NULL && parse_size(blk_arg) != ADVFS_PGSZ) {
		fprintf(stderr, "mkfs_advfs: the block size is always %u\n",
		    (unsigned)ADVFS_PGSZ);
		return 1;
	}
	if (log_arg != NULL && (log_size % ADVFS_PGSZ != 0 ||
	    log_size / ADVFS_PGSZ < MK_LOG_MIN_PGS ||
	    log_size / ADVFS_PGSZ > MK_LOG_MAX_PGS)) {
		fprintf(stderr, "mkfs_advfs: a journal has %u to %u pages of "
		    "%u bytes\n", MK_LOG_MIN_PGS, MK_LOG_MAX_PGS,
		    (unsigned)ADVFS_PGSZ);
		return 1;
	}
	fd = open_target(img_path, img_size != 0, &is_blk, &created);
	if (fd < 0)
		return 1;
	if (img_size == 0)
		img_size = advfs_io_posix_size(fd);
	if (img_size == 0) {
		fprintf(stderr, "mkfs_advfs: %s: no size given, and there is "
		    "none to take\n", img_path);
		goto refused;
	}

	/* The last two block numbers have another meaning in extent maps */
	if (img_size / ADVFS_PGSZ > ADVFS_PERM_HOLE_START) {
		fprintf(stderr, "mkfs_advfs: size too large\n");
		goto refused;
	}
	vd_blk_cnt = (uint32_t)(img_size / ADVFS_PGSZ);
	mk_compute_layout(vd_blk_cnt, (uint32_t)(log_size / ADVFS_PGSZ),
	    &layout);
	min_pgs = layout.log_pgs > 0 ?
	    (uint64_t)layout.log_first + layout.log_pgs :
	    (uint64_t)layout.sbm_first + layout.sbm_pgs;
	if (vd_blk_cnt < min_pgs) {
		fprintf(stderr, "mkfs_advfs: size too small for the metadata "
		    "%s(min %llu pages)\n", layout.log_pgs > 0 ?
		    "and the journal " : "", (unsigned long long)min_pgs);
		goto refused;
	}

	if (!force && !may_overwrite(fd, img_path, is_blk)) {
		fprintf(stderr, "mkfs_advfs: nothing written\n");
		goto refused;
	}
	/* The question can have waited for hours */
	if (in_loop(fd, img_path) || !make_uuid(&dom_uuid) ||
	    size_target(fd, img_path, (uint64_t)vd_blk_cnt * ADVFS_PGSZ,
	    img_size, is_blk) != 0)
		goto refused;

	advfs_io_posix_init(&io, &fd);

	gettimeofday(&tv, NULL);
	dom_id.tv_sec  = (int32_t)tv.tv_sec;
	dom_id.tv_usec = (int32_t)tv.tv_usec;

	/*
	 * The blocks can hold the journal of an earlier volume, so it has to
	 * be empty before the RBMT points to it.  And the superblock comes
	 * last: without it nothing mounts a volume that is not complete.
	 */
	if (is_blk && wipe_signatures(&io, fd, vd_blk_cnt, false) != 0)
		{ rc = 1; goto done; }
	if (write_log(&io, &layout) != 0 || flush(&io) != 0)
		{ rc = 1; goto done; }
	if (write_rbmt(&io, &layout, &dom_id) != 0)
		{ rc = 1; goto done; }
	if (write_bmt(&io, &layout, fileset_name, &dom_id, &tv) != 0)
		{ rc = 1; goto done; }
	if (write_tagdir(&io, &layout) != 0)
		{ rc = 1; goto done; }
	if (write_rootdir_page(&io, &layout) != 0)
		{ rc = 1; goto done; }
	if (write_sbm(&io, &layout) != 0)
		{ rc = 1; goto done; }
	make_fake_sb(sb, &layout, &dom_id, &dom_uuid);
	if (flush(&io) != 0 || check_volume(fd, img_path, sb) != 0 ||
	    write_fake_sb(&io, &layout, sb) != 0 || flush(&io) != 0)
		rc = 1;

done:
	if (rc != 0)
		invalidate(fd);
	close(fd);	/* everything is on the disk, or cleared */
	if (rc == 0)
		printf("mkfs_advfs: %s (%u blocks, domain '%s')\n",
		    img_path, vd_blk_cnt, domain_name != NULL ? domain_name :
		    "default");
	return rc;

refused:
	close(fd);
	if (created)
		(void)unlink(img_path);
	return 1;
}
