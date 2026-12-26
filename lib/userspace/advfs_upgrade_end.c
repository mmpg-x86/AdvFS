/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade_end.c -- finish an upgrade that was interrupted
 *
 * The volume is a complete one of version 5.  All of this can be done again, so
 * it does not matter where the power fails, as long as the identifier goes
 * last.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods.h"
#include "advfs/ods_endian.h"
#include "advfs5_check.h"
#include "advfs5_fs.h"
#include "advfs5_space.h"
#include "advfs_dom.h"
#include "advfs_upgrade_end.h"

#define SECTOR		512U
#define ID_SECTOR	(ADVFS5_HDR_POS + MSFS_MAGIC_OFFSET / SECTOR * SECTOR)
#define OLD_POS		((uint64_t)MSFS_RESERVED_BLKS * ADVFS_PGSZ)

static int
read_id(const advfs5_dev_t *v, uint8_t page[4096], uint32_t *id)
{
	if (advfs5_vol_pread(v, ADVFS5_HDR_POS, page, 4096) != 0)
		return ADVFS_E_IO;
	memcpy(id, page + MSFS_MAGIC_OFFSET, sizeof(*id));
	*id = ADVFS_R32(*id);
	return ADVFS_E_OK;
}

bool
advfs_upgrade_left(const advfs5_dev_t *v)
{
	uint8_t page[4096];
	uint32_t id;

	return v->h != NULL && v->hdrs.best == ADVFS5_COPY_MAIN &&
	    read_id(v, page, &id) == ADVFS_E_OK && id == MSFS_MAGIC;
}

/* Whether the bitmap has these blocks of volume vd as free.  They have their
 * bits in its first block. */
static int
is_free(advfs5_view_t *fs, uint32_t vd, uint32_t blk, uint32_t cnt, bool *res)
{
	const struct advfs5_cell_owner cell = {
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_BITMAP),
	};
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_BITMAP, .file = cell.file,
	};
	uint8_t *buf = malloc(fs->blk_size);
	advfs5_map_t map;
	advfs5_cell_t c;
	int rc;

	if (buf == NULL)
		return ADVFS_E_NOMEM;
	memset(&map, 0, sizeof(map));
	rc = advfs5_fs_cell(fs, advfs5_cell_addr(vd, ADVFS5_FIXED_BLK,
	    ADVFS5_FIXED_BITMAP), &cell, &c);
	if (rc == ADVFS_E_OK)
		rc = advfs5_fs_map(fs, &c, &map);
	if (rc == ADVFS_E_OK)
		rc = advfs5_fs_block(fs, &map, &owner, buf);
	if (rc == ADVFS_E_OK)
		*res = advfs5_bits_next(buf, fs->blk_size, blk, true) >=
		    blk + cnt;
	advfs5_map_free(&map);
	free(buf);
	return rc;
}

/* Whether the bitmap is right, without any doubt */
static bool
no_errors(const advfs5_dev_t *v, uint32_t n)
{
	FILE *null = fopen("/dev/null", "w");
	advfs5_check_res_t r;
	bool ok;

	if (null == NULL)
		return false;
	ok = advfs5_check(v, n, null, &r) == ADVFS_E_OK && r.nerr == 0 &&
	    r.nfix == 0 && !r.replay && !r.cut && !r.missing && !r.newer &&
	    !r.unknown;
	fclose(null);
	return ok;
}

/* Clear the old metadata.  On a volume that never had version 4 its place is an
 * ordinary one, and can have anything.  It does no harm if it stays. */
static int
clear_old(advfs5_dev_t *v, uint32_t n, uint32_t at)
{
	static const uint8_t zero[ADVFS_PGSZ];
	advfs5_dev_t *d = &v[at];
	const uint32_t first = (uint32_t)(OLD_POS >> d->blk_bits);
	const uint32_t cnt = (uint32_t)((OLD_POS + ADVFS_PGSZ - 1U) >>
	    d->blk_bits) - first + 1U;
	advfs5_view_t fs;
	bool ok = false;
	int rc;

	if (!no_errors(v, n))
		return ADVFS_E_OK;
	memset(&fs, 0, sizeof(fs));
	rc = advfs5_fs_open(&fs, v, n);
	if (rc == ADVFS_E_OK)
		rc = is_free(&fs, d->vd, first, cnt, &ok);
	advfs5_fs_close(&fs);
	if (rc != ADVFS_E_OK || !ok)
		return rc;
	rc = advfs5_vol_write(d, OLD_POS, zero, sizeof(zero));
	return rc == ADVFS_E_OK ? advfs5_vol_flush(d) : rc;
}

int
advfs_upgrade_end(advfs5_dev_t *v, uint32_t n, uint32_t at)
{
	advfs5_dev_t *d = &v[at];
	uint8_t page[4096];
	uint32_t id;
	int rc;

	if (!advfs_upgrade_left(d) || d->hdrs.conflict || d->hdrs.cut ||
	    advfs5_hdrs_access(d->h, true) != ADVFS5_READ_WRITE)
		return ADVFS_E_CORRUPT;
	rc = clear_old(v, n, at);
	if (rc == ADVFS_E_OK)
		rc = advfs5_vol_copies(d);
	if (rc == ADVFS_E_OK)
		rc = advfs5_vol_reread(d);
	/* Only with good copies on the disk */
	if (rc == ADVFS_E_OK && (d->hdrs.best != ADVFS5_COPY_MAIN ||
	    !advfs5_hdrs_same(&d->hdrs)))
		rc = ADVFS_E_IO;
	if (rc == ADVFS_E_OK)
		rc = read_id(d, page, &id);
	if (rc != ADVFS_E_OK)
		return rc;
	memset(page + MSFS_MAGIC_OFFSET, 0, sizeof(id));
	rc = advfs5_vol_write(d, ID_SECTOR, page + ID_SECTOR - ADVFS5_HDR_POS,
	    SECTOR);
	return rc == ADVFS_E_OK ? advfs5_vol_flush(d) : rc;
}
