/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_extents.c -- extent map resolution and walking.
 *
 * Kernel-portable: no libc calls, no malloc, no global state.
 * All I/O is through the advfs_io_ops_t abstraction.
 */

#include "advfs/advfs_compat.h"
#include "advfs/ods.h"
#include "advfs/advfs_io.h"
#include "advfs/advfs_errno.h"
#include "advfs_bmt.h"
#include "advfs_extents.h"

/*
 * Maximum mcell chain hops for extent walking.
 * A well-formed file should never need more than this.
 */
#define ADVFS_EXTENT_MAX_CHAIN	256U

/*
 * walk_xtnts_in_cell -- iterate BSR_XTNTS entries in one mcell and
 * call cb for each valid (non-terminator) extent.
 */
static int
walk_xtnts_in_cell(const advfs_mcell_t *mc,
    advfs_extent_cb_t cb, void *arg)
{
	const advfs_mcell_rec_t  *hdr;
	const advfs_extent_rec_t *xr;
	uint32_t                  xi, xcnt;
	int                       rc;

	hdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
	if (hdr == NULL)
		return ADVFS_E_OK;	/* no extents in this cell -- skip */

	/*
	 * R1: Validate bCnt covers the full advfs_extent_rec_t body before
	 * dereferencing it.  A corrupt bCnt could point past valid memory.
	 */
	if (hdr->bCnt < sizeof(advfs_mcell_rec_t) + sizeof(advfs_extent_rec_t))
		return ADVFS_E_CORRUPT;	/* N2: undersized record is corruption */

	xr   = (const advfs_extent_rec_t *)(const void *)(hdr + 1);
	xcnt = xr->firstXtnt.xCnt;
	if (xcnt > ADVFS_BMT_XTNTS)
		xcnt = ADVFS_BMT_XTNTS;

	for (xi = 0; xi + 1U < xcnt; xi++) {
		uint32_t fob  = xr->firstXtnt.bsXA[xi].bfPage;
		uint32_t vblk = xr->firstXtnt.bsXA[xi].vdBlk;
		uint32_t len;

		if (vblk == ADVFS_XTNT_TERM)
			break;

		len = xr->firstXtnt.bsXA[xi + 1U].bfPage - fob;
		if (len == 0)
			len = 1U;

		rc = cb(fob, vblk, len, arg);
		if (rc != ADVFS_E_OK)
			return rc;
	}
	return ADVFS_E_OK;
}

struct ew_state {
	advfs_extent_cb_t  cb;
	void              *arg;
};

static int
extent_walk_cb(const advfs_mcell_t *mc,
    uint32_t pg, uint32_t cell, void *arg)
{
	struct ew_state *st = (struct ew_state *)arg;

	(void)pg;
	(void)cell;
	return walk_xtnts_in_cell(mc, st->cb, st->arg);
}

int
advfs_extent_walk(advfs_io_ops_t *io, uint32_t bmt_blk,
    uint32_t start_pg, uint32_t start_cell,
    advfs_bmt_page_t *pg_buf,
    advfs_extent_cb_t cb, void *arg)
{
	struct ew_state st;

	st.cb  = cb;
	st.arg = arg;
	return advfs_bmt_walk_chain(io, bmt_blk, start_pg, start_cell,
	    extent_walk_cb, &st, ADVFS_EXTENT_MAX_CHAIN, pg_buf);
}

struct resolve_state {
	uint32_t  target_fob;
	uint32_t  vdblk;
	int       found;
};

static int
resolve_cb(uint32_t fob, uint32_t vdblk, uint32_t len, void *arg)
{
	struct resolve_state *rs = (struct resolve_state *)arg;

	/* R7: Guard against fob + len wrapping uint32_t on a corrupt image. */
	if (len > (uint32_t)(0xFFFFFFFFU - fob))
		return ADVFS_E_CORRUPT;	/* N2: arithmetic overflow is corruption */

	if (rs->target_fob >= fob && rs->target_fob < fob + len) {
		rs->vdblk = vdblk + (rs->target_fob - fob);
		rs->found = 1;
		return ADVFS_E_WALK_STOP;	/* R8: named constant for early stop */
	}
	return ADVFS_E_OK;
}

int
advfs_extent_resolve(advfs_io_ops_t *io, uint32_t bmt_blk,
    uint32_t start_pg, uint32_t start_cell,
    advfs_bmt_page_t *pg_buf,
    uint32_t fob, uint32_t *vdblk_out)
{
	struct resolve_state rs;
	int                  rc;

	rs.target_fob = fob;
	rs.vdblk      = 0;
	rs.found      = 0;

	rc = advfs_extent_walk(io, bmt_blk, start_pg, start_cell,
	    pg_buf, resolve_cb, &rs);

	if (rs.found) {
		*vdblk_out = rs.vdblk;
		return ADVFS_E_OK;
	}
	if (rc != ADVFS_E_OK && rc != ADVFS_E_WALK_STOP)
		return rc;

	return ADVFS_E_NOENT;
}
