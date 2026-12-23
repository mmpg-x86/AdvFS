/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AdvFS extent arithmetic helpers.
 *
 * Provides pure-C, inline helpers for extent map lookups.
 * All functions are side-effect-free and require no I/O.
 *
 * Rules:
 *   - Only <stdint.h>, <stddef.h>, <stdbool.h> (via ods.h) are permitted.
 *   - No malloc, printf, or syscalls.
 *
 * The on-disk extent type (advfs_extent_t) is defined in ods.h.
 * This header provides the lookup helpers that operate on arrays of
 * advfs_extent_t as they appear in BSR_XTNTS / BSR_XTRA_XTNTS records.
 */

#ifndef _ADVFS_ODS_EXTENT_H_
#define _ADVFS_ODS_EXTENT_H_

#include "ods.h"

/*
 * advfs_extent_lookup -- translate a logical page to a disk block
 *
 * Scans the caller-supplied extent array (xtnt[0..cnt-1]) for the
 * extent that covers logical page pg.  The last entry in the array
 * must be a terminator (vdBlk == ADVFS_XTNT_TERM) that marks the end
 * of the map; it is not itself a valid extent.
 *
 * Returns:
 *   - The first disk block (in vdBlk units = ADVFS pages) of the run, or
 *   - ADVFS_PERM_HOLE_START if the extent is a permanent clone hole, or
 *   - ADVFS_XTNT_TERM (0xFFFFFFFF) if pg is not mapped.
 *
 * The caller must read cnt from the record header (advfs_prim_xt_t.xCnt
 * or advfs_xtra_xt_t.xCnt) and validate it before calling.
 *
 * was: bs_map_bf() / imm_get_xtnt_map() lookup core in bs_ims.c
 */
static inline uint32_t
advfs_extent_lookup(const advfs_extent_t *xtnt, uint32_t cnt, uint32_t pg)
{
	uint32_t i;

	if (xtnt == NULL || cnt < 2)
		return ADVFS_XTNT_TERM;

	for (i = 0; i + 1 < cnt; i++) {
		if (pg >= xtnt[i].bfPage && pg < xtnt[i + 1].bfPage) {
			/* Holes and terminators pass through unchanged. */
			if (xtnt[i].vdBlk == ADVFS_XTNT_TERM ||
			    xtnt[i].vdBlk == ADVFS_PERM_HOLE_START)
				return xtnt[i].vdBlk;

			return xtnt[i].vdBlk +
			    (pg - xtnt[i].bfPage);
		}
	}

	return ADVFS_XTNT_TERM;
}

#endif /* _ADVFS_ODS_EXTENT_H_ */
