/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_spare.c -- fields of version 5 that nothing uses yet
 *
 * Programs write zeros there and do not look at them, so that a later version
 * can use them.
 */
#include <sys/types.h>

#include <string.h>

#include "advfs/ods5_file.h"
#include "advfs/ods_endian.h"
#include "advfs5_cell.h"
#include "advfs5_folder.h"
#include "advfs5_spare.h"

static bool
take(void *field, size_t len, bool clear)
{
	const uint8_t *p = field;
	size_t i = 0;

	while (i < len && p[i] == 0)
		i++;
	if (i == len)
		return false;
	if (clear)
		memset(field, 0, len);
	return true;
}

/* All of them are looked at, also after the first one */
#define TAKE(field)	(any |= take(&(field), sizeof(field), clear))

/* A record that is known, whose length is right for its type */
static bool
record(uint32_t type, uint8_t *p, uint32_t len, bool clear)
{
	advfs5_file_t *f = (void *)p;
	advfs5_volume_t *v = (void *)p;
	advfs5_fs_t *fs = (void *)p;
	advfs5_vol_t *e;
	bool any = false;
	uint32_t i;

	switch (type) {
	case ADVFS5_CR_FILE:
		TAKE(f->spare1);
		TAKE(f->spare2);
		break;
	case ADVFS5_CR_ROOT:
	case ADVFS5_CR_INDEX:
		TAKE(((advfs5_root_t *)(void *)p)->spare);
		break;
	case ADVFS5_CR_DATA:
	case ADVFS5_CR_ATTR_MORE:
		TAKE(((advfs5_part_t *)(void *)p)->spare);
		break;
	case ADVFS5_CR_ATTR:
		TAKE(((advfs5_attr_t *)(void *)p)->spare);
		break;
	case ADVFS5_CR_FILESET:
		TAKE(((advfs5_fileset_t *)(void *)p)->spare);
		break;
	case ADVFS5_CR_VOLUME:
		TAKE(v->spare1);
		TAKE(v->spare2);
		break;
	case ADVFS5_CR_FS:
		TAKE(fs->spare1);
		TAKE(fs->spare2);
		break;
	case ADVFS5_CR_VOLS:
		TAKE(((advfs5_vols_t *)(void *)p)->spare);
		e = (void *)(p + sizeof(advfs5_vols_t));
		for (i = 0; i < (len - sizeof(advfs5_vols_t)) / sizeof(*e);
		    i++) {
			TAKE(e[i].spare1);
			TAKE(e[i].spare2);
		}
		break;
	case ADVFS5_CR_RESERVED:
		any = take(p, len, clear);
		break;
	default:
		break;
	}
	return any;
}

static bool
cell(advfs5_cell_t *c, uint32_t size, bool clear)
{
	const advfs5_cellrec_t *r = NULL;
	bool any = false;
	uint32_t type;
	uint8_t *p;

	/* The rest of a free one is what was there before */
	if (c->kind == ADVFS5_CELL_FREE ||
	    advfs5_cell_check(c, size, NULL, &type) != ADVFS5_CELL_OK)
		return false;
	TAKE(c->spare);
	while ((r = advfs5_cellrec_next(c, r)) != NULL) {
		if (!advfs5_cellrec_known(r))
			continue;
		p = c->recs + ((const uint8_t *)(r + 1) - c->recs);
		TAKE(((advfs5_cellrec_t *)(void *)p - 1)->spare);
		any |= record(ADVFS_R16(r->type), p, ADVFS_R16(r->len) -
		    (uint32_t)sizeof(*r), clear);
	}
	return any;
}

bool
advfs5_blk_spares(void *blk, uint32_t size, bool clear)
{
	advfs5_blk_t *b = blk;
	void *p = b + 1;
	advfs5_cell_t *c = p;
	advfs5_filenum_t *f = p;
	advfs5_work_t *w = p;
	bool any = false;
	uint32_t i, n;

	TAKE(b->spare1);
	TAKE(b->spare2);
	switch (ADVFS_R32(b->magic)) {
	case ADVFS5_BLK_CELLS:
		n = advfs5_cells_per_blk(size);
		for (i = 0; i < n; i++)
			any |= cell(&c[i], size, clear);
		break;
	case ADVFS5_BLK_FOLDER:
		TAKE(((advfs5_folder_t *)p)->spare);
		break;
	case ADVFS5_BLK_TREE:
		TAKE(((advfs5_tree_t *)p)->spare);
		break;
	case ADVFS5_BLK_FILES:
		n = advfs5_per_blk(size, sizeof(*f));
		for (i = 0; i < n; i++)
			TAKE(f[i].spare);
		break;
	case ADVFS5_BLK_WORK:
		n = advfs5_per_blk(size, sizeof(*w));
		for (i = 0; i < n; i++)
			TAKE(w[i].spare);
		break;
	case ADVFS5_BLK_SUMMARY:
		if (ADVFS_R64(b->pos) < ADVFS5_SUM_BLK(0))
			TAKE(((advfs5_summary_t *)p)->spare);
		break;
	default:
		break;			/* bits, or quotas */
	}
	return any;
}

bool
advfs5_hdr_spares(advfs5_hdr_t *h, bool clear)
{
	bool any = false;

	TAKE(h->spare1);
	TAKE(h->spare2);
	TAKE(h->spare3);
	return any;
}

bool
advfs5_anchor_spares(advfs5_anchor_t *a, bool clear)
{
	bool any = false;

	TAKE(a->spare1);
	TAKE(a->spare2);
	return any;
}
