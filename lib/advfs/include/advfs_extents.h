/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_extents.h -- extent map resolution and walking.
 *
 * All I/O goes through advfs_io_ops_t.  No OS calls, no malloc.
 */

#ifndef _ADVFS_EXTENTS_H_
#define _ADVFS_EXTENTS_H_

#include "advfs/advfs_compat.h"
#include "advfs/ods.h"
#include "advfs/advfs_io.h"
#include "advfs/advfs_errno.h"
#include "advfs_bmt.h"

/*
 * advfs_extent_cb_t -- callback for advfs_extent_walk().
 *
 * fob:   logical file-offset-block
 * vdblk: volume block of this run's first block
 * len:   length of run in ADVFS_PGSZ units
 *
 * Return ADVFS_E_OK to continue, ADVFS_E_WALK_STOP to stop early.
 */
typedef int (*advfs_extent_cb_t)(uint32_t fob, uint32_t vdblk,
    uint32_t len, void *arg);

/*
 * pg_buf: caller-provided 8 KiB scratch buffer for BMT page I/O.
 * Must be non-NULL.  Caller owns the allocation (stack or heap).
 */
int advfs_extent_walk(advfs_io_ops_t *io, uint32_t bmt_blk,
    uint32_t start_pg, uint32_t start_cell,
    advfs_bmt_page_t *pg_buf,
    advfs_extent_cb_t cb, void *arg);

int advfs_extent_resolve(advfs_io_ops_t *io, uint32_t bmt_blk,
    uint32_t start_pg, uint32_t start_cell,
    advfs_bmt_page_t *pg_buf,
    uint32_t fob, uint32_t *vdblk_out);

#endif /* _ADVFS_EXTENTS_H_ */
