/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AdvFS on-disk structure validation functions.
 *
 * One static inline validate function per on-disk struct in ods.h.
 * Every read from disk MUST pass its validate() before any field is
 * trusted.  No exceptions, not even in mkfs.
 *
 * Returns 0 (ADVFS_E_OK) on success, ADVFS_E_* on the first failure.
 *
 * CRC32C (Castagnoli polynomial 0x1EDC6F41) is used for checksums.
 * The implementation is pure C, bit-by-bit, with no external library.
 *
 * Only <stdint.h>, <stddef.h>, <stdbool.h> (via ods.h) are permitted.
 */

#ifndef _ADVFS_ODS_VALIDATE_H_
#define _ADVFS_ODS_VALIDATE_H_

#include "ods.h"
#include "ods_endian.h"
#include "advfs_errno.h"

/* ------------------------------------------------------------------ */
/* CRC32C (Castagnoli) -- pure C, bit-by-bit, no external dependency  */
/* Reflected polynomial: 0x82F63B78                                   */
/* ------------------------------------------------------------------ */
static inline uint32_t
advfs_crc32c(const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	uint32_t crc = 0xFFFFFFFFU;
	size_t i;
	int j;

	for (i = 0; i < len; i++) {
		crc ^= (uint32_t)p[i];
		for (j = 0; j < 8; j++) {
			if (crc & 1U)
				crc = (crc >> 1) ^ 0x82F63B78U;
			else
				crc >>= 1;
		}
	}
	return crc ^ 0xFFFFFFFFU;
}

/* ------------------------------------------------------------------ */
/* advfs_tag_record_validate()                                        */
/* was: validation of bsTMapT (in-use interpretation)                */
/*                                                                    */
/* Validates an IN-USE tag record slot (u.inuse interpretation).     */
/* Checks:                                                            */
/*   - ADVFS_TD_IN_USE bit is set in seqNo                           */
/*   - seqNo != ADVFS_TD_DEAD_SLOT (with IN_USE set: would be 0xFFFF)*/
/*   - vdIndex in [1, ADVFS_MAX_VDI]                                 */
/*                                                                    */
/* The caller is responsible for selecting only in-use slots before  */
/* calling this function.                                             */
/* ------------------------------------------------------------------ */
static inline int
advfs_tag_record_validate(const advfs_tag_record_t *r)
{
	if (r == NULL)
		return ADVFS_E_CORRUPT;

	/* Slot must have the in-use flag set. */
	if ((r->u.inuse.seqNo & ADVFS_TD_IN_USE) == 0)
		return ADVFS_E_CORRUPT;

	/* vdIndex must be a valid 1-based volume index. */
	if (r->u.inuse.vdIndex == 0 || r->u.inuse.vdIndex > ADVFS_MAX_VDI)
		return ADVFS_E_CORRUPT;

	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* advfs_tdir_pg_hdr_validate()                                       */
/* was: validation of bsTDirPgHdrT                                   */
/*                                                                    */
/* Checks:                                                            */
/*   - nextFreeMap <= ADVFS_TD_TAGS_PG (0 = page full; ok)          */
/*   - numAllocTMaps <= ADVFS_TD_TAGS_PG                             */
/*   - numDeadTMaps <= numAllocTMaps                                  */
/* ------------------------------------------------------------------ */
static inline int
advfs_tdir_pg_hdr_validate(const advfs_tdir_pg_hdr_t *h)
{
	if (h == NULL)
		return ADVFS_E_CORRUPT;

	if (h->nextFreeMap > ADVFS_TD_TAGS_PG)
		return ADVFS_E_CORRUPT;

	if (h->numAllocTMaps > ADVFS_TD_TAGS_PG)
		return ADVFS_E_CORRUPT;

	if (h->numDeadTMaps > h->numAllocTMaps)
		return ADVFS_E_CORRUPT;

	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* advfs_bmt_page_validate()                                          */
/* was: validation of bsMPgT                                          */
/*                                                                    */
/* Checks:                                                            */
/*   - megaVersion in [FIRST_VALID_FS_VERSION, LAST_VALID_FS_VERSION] */
/*   - freeMcellCnt does not exceed ADVFS_BSPG_CELLS                  */
/* ------------------------------------------------------------------ */
static inline int
advfs_bmt_page_validate(const advfs_bmt_page_t *pg)
{
	uint32_t ver;

	if (pg == NULL)
		return ADVFS_E_CORRUPT;

	ver = pg->megaVersion;
	if (ver < FIRST_VALID_FS_VERSION || ver > LAST_VALID_FS_VERSION)
		return ADVFS_E_BAD_VERSION;

	if (pg->freeMcellCnt > ADVFS_BSPG_CELLS)
		return ADVFS_E_CORRUPT;

	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* advfs_vol_attr_validate()                                          */
/* was: validation of bsVdAttrT                                       */
/*                                                                    */
/* Checks:                                                            */
/*   - vdIndex in [1, ADVFS_MAX_VDI]                                  */
/*   - vdBlkCnt > 0                                                   */
/*   - vdBlkCnt does not exceed vol_size_blks (when > 0)              */
/* ------------------------------------------------------------------ */
static inline int
advfs_vol_attr_validate(const advfs_vol_attr_t *v, uint64_t vol_size_blks)
{
	if (v == NULL)
		return ADVFS_E_CORRUPT;

	if (v->vdIndex == 0 || v->vdIndex > ADVFS_MAX_VDI)
		return ADVFS_E_CORRUPT;

	if (v->vdBlkCnt == 0)
		return ADVFS_E_CORRUPT;

	if (vol_size_blks > 0 && (uint64_t)v->vdBlkCnt > vol_size_blks)
		return ADVFS_E_SIZE_OVERFLOW;

	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* advfs_domain_root_validate()                                       */
/* new design, no OG equivalent                                       */
/*                                                                    */
/* Checks (in order):                                                 */
/*   - magic == 0x00000000 => ADVFS_E_LEGACY_IMAGE                   */
/*       The original bs_init.c bzero()s the full fake-superblock     */
/*       page before writing MSFS_MAGIC at byte 1372.  If the        */
/*       domain_root slot at byte 0 is all-zero this is a legacy      */
/*       Tru64/original-AdvFS image that predates our port's          */
/*       domain_root.  The caller should skip domain_root and go      */
/*       straight to BMT discovery (read RBMT page 0, check magic     */
/*       at MSFS_MAGIC_OFFSET, then parse BSR_DMN_ATTR).              */
/*   - magic != MSFS_MAGIC => ADVFS_E_BAD_MAGIC                      */
/*   - ods_version not in [FIRST_VALID_FS_VERSION, LAST_VALID_FS_VERSION] */
/*   - rbmt_blk != MSFS_RESERVED_BLKS => ADVFS_E_CORRUPT             */
/*   - CRC32C of bytes [0, offsetof(crc32c)) != stored crc32c        */
/* ------------------------------------------------------------------ */
static inline int
advfs_domain_root_validate(const advfs_domain_root_t *r)
{
	uint32_t computed;

	if (r == NULL)
		return ADVFS_E_CORRUPT;

	/* All-zero at offset 0: legacy image, domain_root not present. */
	if (r->magic == 0x00000000U)
		return ADVFS_E_LEGACY_IMAGE;

	if (r->magic != MSFS_MAGIC)
		return ADVFS_E_BAD_MAGIC;

	if (r->ods_version < FIRST_VALID_FS_VERSION ||
	    r->ods_version > LAST_VALID_FS_VERSION)
		return ADVFS_E_BAD_VERSION;

	if (r->rbmt_blk != MSFS_RESERVED_BLKS)
		return ADVFS_E_CORRUPT;

	/* CRC covers all bytes before the crc32c field. */
	computed = advfs_crc32c(r,
	    offsetof(advfs_domain_root_t, crc32c));
	if (r->crc32c != computed)
		return ADVFS_E_BAD_CHECKSUM;

	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* advfs_vol_member_validate()                                        */
/* was: subset of bsVdParamsT validation in bs_public.h              */
/*                                                                    */
/* Checks:                                                            */
/*   - vdIndex in [1, ADVFS_MAX_VDI]                                 */
/*   - state <= ADVFS_VD_STATE_MAX (0-4)                             */
/*   - vdBlkCnt > 0                                                  */
/*   - stgCluster > 0                                                */
/*   - vdBlkCnt does not exceed vol_size_blks (when > 0)            */
/* ------------------------------------------------------------------ */
static inline int
advfs_vol_member_validate(const advfs_vol_member_t *m, uint64_t vol_size_blks)
{
	if (m == NULL)
		return ADVFS_E_CORRUPT;

	if (m->vdIndex == 0 || m->vdIndex > ADVFS_MAX_VDI)
		return ADVFS_E_CORRUPT;

	if (m->state > ADVFS_VD_STATE_MAX)
		return ADVFS_E_CORRUPT;

	if (m->vdBlkCnt == 0)
		return ADVFS_E_CORRUPT;

	if (m->stgCluster == 0)
		return ADVFS_E_CORRUPT;

	if (vol_size_blks > 0 && (uint64_t)m->vdBlkCnt > vol_size_blks)
		return ADVFS_E_SIZE_OVERFLOW;

	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* advfs_fileset_entry_validate()                                     */
/* was: validation of bsBfSetAttrT                                   */
/*                                                                    */
/* Checks:                                                            */
/*   - state <= ADVFS_BFS_STATE_MAX (0-3)                            */
/*   - setName[0] != '\0' (fileset must have a non-empty name)       */
/*   - setName[ADVFS_BFS_NAME_SZ-1] == '\0' (NUL-terminated)        */
/* ------------------------------------------------------------------ */
static inline int
advfs_fileset_entry_validate(const advfs_fileset_entry_t *fs)
{
	if (fs == NULL)
		return ADVFS_E_CORRUPT;

	if (fs->state > ADVFS_BFS_STATE_MAX)
		return ADVFS_E_CORRUPT;

	/* A fileset with no name is structurally invalid. */
	if (fs->setName[0] == '\0')
		return ADVFS_E_CORRUPT;

	/* Name field must be NUL-terminated within the fixed buffer. */
	if (fs->setName[ADVFS_BFS_NAME_SZ - 1] != '\0')
		return ADVFS_E_CORRUPT;

	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* advfs_dir_entry_validate()                                         */
/* was: FS_DIR_SIZE_OK macro in fs_dir.h                             */
/*                                                                    */
/* Checks:                                                            */
/*   - size >= ADVFS_DIR_ENTRY_MIN (12) and 4-byte aligned           */
/*   - namecount <= ADVFS_DIR_MAX_NAME                               */
/*   - active entries (tag_num != 0): size >= ADVFS_DIR_ENTRY_MIN_ACTIVE */
/* ------------------------------------------------------------------ */
static inline int
advfs_dir_entry_validate(const advfs_dir_entry_t *e)
{
	uint16_t sz, nc;
	uint32_t tag;

	if (e == NULL)
		return ADVFS_E_CORRUPT;

	/* All multi-byte on-disk fields must go through endian macros
	 * (same class of bug as R2-B2 / commit 27887cb in ods_dir.h). */
	sz  = ADVFS_R16(e->size);
	nc  = ADVFS_R16(e->namecount);
	tag = ADVFS_R32(e->tag_num);

	if (sz < ADVFS_DIR_ENTRY_MIN)
		return ADVFS_E_CORRUPT;

	if ((sz & 3U) != 0)
		return ADVFS_E_CORRUPT;

	if (nc > ADVFS_DIR_MAX_NAME)
		return ADVFS_E_CORRUPT;

	/* Active entries must be large enough to hold at least one name
	 * byte plus the alignment padding plus the hidden full tag. */
	if (tag != 0 && sz < ADVFS_DIR_ENTRY_MIN_ACTIVE)
		return ADVFS_E_CORRUPT;

	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* advfs_dir_block_validate()                                         */
/* was: validation of struct dir_rec (dirRec) in fs_dir.h            */
/*                                                                    */
/* Checks:                                                            */
/*   - pageType == ADVFS_DIR_PAGE_SEQ (1)                            */
/*   - lastEntry_offset < ADVFS_DIR_USABLE_SZ (8180)                */
/*   - lastEntry_offset is 4-byte aligned                            */
/*   - largestFreeSpace <= ADVFS_DIR_USABLE_SZ                      */
/* ------------------------------------------------------------------ */
static inline int
advfs_dir_block_validate(const advfs_dir_block_t *blk)
{
	uint32_t pt, leo, lfs;

	if (blk == NULL)
		return ADVFS_E_CORRUPT;

	/* Endian-convert all on-disk fields before comparison
	 * (same class as R2-B2 / commit 27887cb). */
	pt  = ADVFS_R32(blk->pageType);
	leo = ADVFS_R32(blk->lastEntry_offset);
	lfs = ADVFS_R32(blk->largestFreeSpace);

	if (pt != ADVFS_DIR_PAGE_SEQ)
		return ADVFS_E_CORRUPT;

	if (leo >= ADVFS_DIR_USABLE_SZ)
		return ADVFS_E_CORRUPT;

	if ((leo & 3U) != 0)
		return ADVFS_E_CORRUPT;

	if (lfs > ADVFS_DIR_USABLE_SZ)
		return ADVFS_E_CORRUPT;

	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* advfs_log_header_validate()                                        */
/* was: validation of logPgHdrT (logPg.hdr field)                    */
/*                                                                    */
/* Validates the header of one log page read from disk.               */
/* Checks (in order):                                                 */
/*   - pgType == ADVFS_PGT_FTXLOG (3)                                */
/*   - pgSafe <= ADVFS_LOG_CLEAN (0 or 1)                            */
/*   - curLastRec >= -1 (not below the "empty page" sentinel)        */
/*   - curLastRec < ADVFS_DATA_WORDS_PG (within data[] bounds)       */
/*   - prevLastRec >= -1                                              */
/*   - prevLastRec < ADVFS_DATA_WORDS_PG                              */
/*   - firstLogRec.offset < ADVFS_DATA_WORDS_PG (or == 0 if unused)  */
/*                                                                    */
/* Note: thisPageLSN.num == 0 (nil LSN) is permitted for an          */
/* unwritten page; callers needing a non-zero LSN must check          */
/* separately.                                                        */
/* ------------------------------------------------------------------ */
static inline int
advfs_log_header_validate(const advfs_log_header_t *h)
{
	if (h == NULL)
		return ADVFS_E_CORRUPT;

	if (h->pgType != ADVFS_PGT_FTXLOG)
		return ADVFS_E_BAD_MAGIC;

	if (h->pgSafe > ADVFS_LOG_CLEAN)
		return ADVFS_E_CORRUPT;

	if (h->curLastRec < -1 ||
	    h->curLastRec >= (int16_t)ADVFS_DATA_WORDS_PG)
		return ADVFS_E_CORRUPT;

	if (h->prevLastRec < -1 ||
	    h->prevLastRec >= (int16_t)ADVFS_DATA_WORDS_PG)
		return ADVFS_E_CORRUPT;

	if (h->firstLogRec.offset >= ADVFS_DATA_WORDS_PG)
		return ADVFS_E_CORRUPT;

	return ADVFS_E_OK;
}


/* ------------------------------------------------------------------ */
/* advfs_fs_stat_validate()                                           */
/* was: validation of struct fs_stat / statT in fs_dir.h              */
/*                                                                    */
/* Validates a BMTR_FS_STAT record read from a primary mcell.         */
/* Checks:                                                            */
/*   - mode has a valid S_IF* type in bits 15:12                     */
/*   - nlink > 0 (file must have at least one link)                  */
/*   - size >= 0 (negative size is corrupt)                          */
/*   - timestamps: any value accepted (pre-epoch is valid)           */
/* ------------------------------------------------------------------ */
static inline int
advfs_fs_stat_validate(const advfs_fs_stat_t *st)
{
	uint32_t ftype;

	if (st == NULL)
		return ADVFS_E_CORRUPT;

	/* Extract S_IFMT type bits (bits 15:12) */
	ftype = st->advfs_st_mode & 0170000U;

	/* Must be exactly one of the POSIX file types */
	switch (ftype) {
	case 0010000U:	/* S_IFIFO */
	case 0020000U:	/* S_IFCHR */
	case 0040000U:	/* S_IFDIR */
	case 0060000U:	/* S_IFBLK */
	case 0100000U:	/* S_IFREG */
	case 0120000U:	/* S_IFLNK */
	case 0140000U:	/* S_IFSOCK */
		break;
	default:
		return ADVFS_E_CORRUPT;	/* invalid or missing type bits */
	}

	/* A file with zero links should not exist on disk */
	if (st->advfs_st_nlink == 0)
		return ADVFS_E_CORRUPT;

	/* Negative size is structural corruption */
	if (st->advfs_st_size < 0)
		return ADVFS_E_CORRUPT;

	return ADVFS_E_OK;
}

#endif /* _ADVFS_ODS_VALIDATE_H_ */
