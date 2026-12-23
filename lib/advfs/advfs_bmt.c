/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_bmt.c -- BMT page I/O, mcell record scanning, chain walking.
 *
 * Kernel-portable: no libc calls, no malloc, no global state.
 * All I/O is through the advfs_io_ops_t abstraction.
 */

#include "advfs/advfs_compat.h"
#include "advfs/ods.h"
#include "advfs/ods_validate.h"
#include "advfs/advfs_io.h"
#include "advfs/advfs_errno.h"
#include "advfs_bmt.h"

/*
 * advfs_bmt_read_page -- read and validate one BMT page.
 */
int
advfs_bmt_read_page(advfs_io_ops_t *io, uint32_t blk,
    advfs_bmt_page_t *pg_out)
{
	uint64_t off = (uint64_t)blk * (uint64_t)ADVFS_PGSZ;
	int      rc;

	rc = io->read(io->ctx, off, pg_out, sizeof(*pg_out));
	if (rc != ADVFS_E_OK)
		return ADVFS_E_IO;

	return advfs_bmt_page_validate(pg_out);
}

/*
 * advfs_mcell_find_rec -- find the first record of type rec_type.
 *
 * Reads the type and bCnt fields directly from the packed byte array
 * using byte offsets derived from the struct layout:
 *
 *   advfs_mcell_rec_t (4 bytes, packed, little-endian bitfields):
 *     bits  0-15: bCnt    (bytes 0-1)
 *     bits 16-23: type    (byte  2)
 *     bits 24-31: version (byte  3)
 */
const advfs_mcell_rec_t *
advfs_mcell_find_rec(const advfs_mcell_t *mc, uint16_t rec_type)
{
	const uint8_t *p   = mc->bsMR0;
	const uint8_t *end = mc->bsMR0 + ADVFS_BSC_R_SZ;
	uint16_t       bcnt;
	uint8_t        rtype;

	while (p + 4U <= end) {
		/* A zero bCnt word is the end-of-records sentinel. */
		if (p[0] == 0 && p[1] == 0)
			break;

		/* Read bCnt (LE uint16) from bytes 0-1, type from byte 2 */
		bcnt  = (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
		rtype = p[2];

		if (rtype == ADVFS_BSR_NIL)
			break;
		if (bcnt < 4U)		/* header must include itself */
			break;
		if (p + bcnt > end)	/* record would overflow cell */
			break;

		if ((uint16_t)rtype == rec_type)
			return (const advfs_mcell_rec_t *)(const void *)p;

		/* Advance to next record: round bCnt up to 4-byte boundary */
		p += ((size_t)bcnt + 3U) & ~(size_t)3U;
	}
	return NULL;
}

/*
 * LIMITATION: advfs_bmt_walk_chain assumes BMT pages are laid out
 * contiguously from bmt_blk (i.e. page N is at block bmt_blk + N).
 * This is always true for mkfs-created images.  On a fragmented
 * Tru64 volume the BMT has its own extent map, so bmt_blk + cur_pg
 * may not be the correct disk address for page cur_pg.
 * Planned fix: resolve BMT pages through the RBMT extent map; this is
 * required before validating real Tru64 images.
 */

/*
 * advfs_bmt_walk_chain -- walk an mcell chain, calling cb per cell.
 *
 * pg_buf is a caller-provided 8 KiB scratch buffer for BMT page reads.
 * In kernel context, allocate with kmem_alloc(sizeof(*pg_buf), KM_SLEEP).
 */
int
advfs_bmt_walk_chain(advfs_io_ops_t *io, uint32_t bmt_blk,
    uint32_t start_pg, uint32_t start_cell,
    advfs_mcell_cb_t cb, void *arg, uint32_t max_depth,
    advfs_bmt_page_t *pg_buf)
{
	uint32_t          cur_pg   = start_pg;
	uint32_t          cur_cell = start_cell;
	uint32_t          depth    = 0;
	int               rc;

	for (;;) {
		const advfs_mcell_t *mc;

		/* Guard against bmt_blk + cur_pg wrapping uint32_t */
		if (cur_pg > (uint32_t)(0xFFFFFFFFU - bmt_blk))
			return ADVFS_E_CORRUPT;	/* N2: arithmetic overflow, not bad magic */

		rc = advfs_bmt_read_page(io, bmt_blk + cur_pg, pg_buf);
		if (rc != ADVFS_E_OK)
			return rc;

		if (cur_cell >= ADVFS_BSPG_CELLS)
			return ADVFS_E_CORRUPT;

		mc = &pg_buf->bsMCA[cur_cell];

		rc = cb(mc, cur_pg, cur_cell, arg);
		if (rc != ADVFS_E_OK)
			return rc;

		if (mc->nextVdIndex == 0)
			break;

		if (depth >= max_depth)
			return ADVFS_E_CORRUPT;	/* chain too long / cycle */

		cur_pg   = mc->nextMCId.page;
		cur_cell = mc->nextMCId.cell;
		depth++;
	}
	return ADVFS_E_OK;
}
