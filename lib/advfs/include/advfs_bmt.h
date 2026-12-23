/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_bmt.h -- BMT page reading, mcell record finding, chain walking.
 *
 * All I/O goes through advfs_io_ops_t.  No OS calls, no malloc.
 * Safe to use in kernel or userspace with an appropriate io backend.
 */

#ifndef _ADVFS_BMT_H_
#define _ADVFS_BMT_H_

#include "advfs/advfs_compat.h"
#include "advfs/ods.h"
#include "advfs/advfs_io.h"
#include "advfs/advfs_errno.h"

int advfs_bmt_read_page(advfs_io_ops_t *io, uint32_t blk,
    advfs_bmt_page_t *pg_out);

const advfs_mcell_rec_t *advfs_mcell_find_rec(const advfs_mcell_t *mc,
    uint16_t rec_type);

/*
 * advfs_mcell_cb_t -- called for each mcell during a chain walk.
 * @mc:   pointer to the mcell -- valid only for the duration of this call.
 *        Caller must not store mc or dereference it after returning.
 * @pg:   BMT page index containing this mcell
 * @cell: cell index within the page (0..ADVFS_BSPG_CELLS-1)
 * @arg:  caller-supplied context pointer
 * Return ADVFS_E_OK to continue walk, ADVFS_E_WALK_STOP to stop early,
 *        any other error to abort and propagate.
 */
typedef int (*advfs_mcell_cb_t)(const advfs_mcell_t *mc,
    uint32_t pg, uint32_t cell, void *arg);

/*
 * advfs_bmt_walk_chain -- walk an mcell chain starting at (start_pg,
 * start_cell) within the BMT whose first block is bmt_blk.
 *
 * pg_buf: caller-provided scratch buffer (8 KiB).  Must be non-NULL.
 * In kernel context: kmem_alloc(sizeof(*pg_buf), KM_SLEEP).
 * In userspace: stack allocation is fine.
 *
 * max_depth: maximum chain hops; ADVFS_E_CORRUPT if exceeded.
 * Callbacks return ADVFS_E_OK to continue, ADVFS_E_WALK_STOP (or any
 * non-zero) to stop early.
 *
 * LIMITATION: assumes BMT pages are contiguous from bmt_blk.
 * Planned fix: resolve BMT pages through the RBMT extent map.
 */
int advfs_bmt_walk_chain(advfs_io_ops_t *io, uint32_t bmt_blk,
    uint32_t start_pg, uint32_t start_cell,
    advfs_mcell_cb_t cb, void *arg, uint32_t max_depth,
    advfs_bmt_page_t *pg_buf);

#endif /* _ADVFS_BMT_H_ */
