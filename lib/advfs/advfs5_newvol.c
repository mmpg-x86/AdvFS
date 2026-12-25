/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_newvol.c -- the metadata of a volume that is added to a filesystem of
 * version 5
 */
#include "advfs/ods_endian.h"
#include "advfs5_newvol.h"

#define CELL_BLKS	3U
#define RESERVE_PART	20U		/* of the volume, but not more than */
#define RESERVE_MAX	(64U << 20)	/* bytes */

static uint64_t
div_up(uint64_t a, uint32_t b)
{
	uint32_t rem;

	return advfs_div64(a + b - 1, b, &rem);
}

bool
advfs5_newvol_plan(struct advfs5_newvol *v)
{
	const uint32_t bs = v->blk_size, unit = ADVFS5_HDR_UNIT / bs;
	uint64_t at = ADVFS5_RESERVED / bs, n;
	uint32_t rem;

	/* Else what follows is not in order */
	if (v->nblk < 4U * at || v->nblk > ADVFS5_ADDR_BLK_MASK)
		return false;
	v->cells = at;
	at += CELL_BLKS;
	v->bitmap_cnt = div_up(v->nblk, advfs5_group_blks(bs));
	v->summary = at++;
	n = v->bitmap_cnt;
	for (v->levels = 0; v->levels == 0 || n > 1; v->levels++) {
		if (v->levels == ADVFS5_SUM_MAX_LEVELS)
			return false;
		n = div_up(n, advfs5_per_blk(bs, v->levels == 0 ?
		    sizeof(advfs5_area_t) : sizeof(advfs5_areas_t)));
		v->level[v->levels] = n;
		at += n;
	}
	v->bitmap = at;
	at += v->bitmap_cnt;
	v->used = at;
	/* The last whole unit is for the copy of the header */
	v->far_copy = (advfs_div64(v->nblk, unit, &rem) - 1U) * unit;
	v->meta_copy = v->far_copy - 1U;
	if (v->meta_copy < v->nblk / 2U || v->meta_copy <= v->used)
		return false;
	v->reserve = advfs_div64(v->nblk, RESERVE_PART, &rem);
	if (v->reserve > RESERVE_MAX / bs)
		v->reserve = RESERVE_MAX / bs;
	v->free = v->meta_copy - v->used + v->nblk - (v->far_copy + unit);
	/* What is in front of the cells has no blocks of metadata */
	v->count = v->used - v->cells + 1U;
	return true;
}

/* ------------------------------------------------------------------ */
/* Cells                                                              */
/* ------------------------------------------------------------------ */

static void *
blk_begin(const struct advfs5_newvol *v, void *blk, uint64_t at, uint32_t magic,
    uint32_t file, uint64_t pos)
{
	const struct advfs5_blk_owner owner = {
		.magic = magic, .file = ADVFS5_FIXED_FILE(v->vd, file),
		.pos = pos,
	};

	advfs5_blk_init(blk, v->blk_size, v->uuid, advfs5_addr(v->vd, at),
	    &owner);
	return (uint8_t *)blk + sizeof(advfs5_blk_t);
}

static advfs5_cell_t *
fixed_cell(const struct advfs5_newvol *v, void *cells, uint32_t n)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(v->vd, n),
	};
	advfs5_cell_t *c = (advfs5_cell_t *)cells + n;

	advfs5_cell_init(c, &owner);
	return c;
}

/* The first cell of a file with this many pieces, which has room for them */
static advfs5_extent_t *
fixed_file(const struct advfs5_newvol *v, void *cells, uint32_t n,
    uint64_t blks, uint64_t size, uint32_t pieces)
{
	advfs5_cell_t *c = fixed_cell(v, cells, n);
	advfs5_file_t *f = advfs5_cellrec_add(c, ADVFS5_CR_FILE, sizeof(*f));

	f->mode = ADVFS_W16(ADVFS5_FT_REG << ADVFS5_FT_SHIFT | 0600U);
	f->nlink = ADVFS_W32(1);
	f->atime = f->mtime = f->ctime = f->btime = ADVFS_W64(v->sec);
	f->atime_ns = f->mtime_ns = f->ctime_ns = f->btime_ns =
	    ADVFS_W32(v->nsec);
	f->change = ADVFS_W64(1ULL);
	f->extents = ADVFS_W64((uint64_t)pieces);
	f->blks = ADVFS_W64(blks);
	f->size = ADVFS_W64(size * v->blk_size);
	return advfs5_cellrec_add(c, ADVFS5_CR_EXTENTS,
	    (pieces + 1U) * (uint32_t)sizeof(advfs5_extent_t));
}

static void
fixed_cells(const struct advfs5_newvol *v, void *cells)
{
	advfs5_volume_t *r;
	advfs5_extent_t *e;
	advfs5_cell_t *c;
	uint64_t at = v->summary, off = 0, n = 1;
	uint32_t i;

	e = fixed_file(v, cells, ADVFS5_FIXED_CELLS, CELL_BLKS, CELL_BLKS, 1);
	e[0].at = ADVFS_W64(advfs5_addr(v->vd, v->cells));
	e[1].off = ADVFS_W64((uint64_t)CELL_BLKS);

	e = fixed_file(v, cells, ADVFS5_FIXED_BITMAP, v->bitmap_cnt,
	    v->bitmap_cnt, 1);
	e[0].at = ADVFS_W64(advfs5_addr(v->vd, v->bitmap));
	e[1].off = ADVFS_W64(v->bitmap_cnt);

	/* Its header, and then a hole in front of each level */
	e = fixed_file(v, cells, ADVFS5_FIXED_SUMMARY, v->bitmap - v->summary,
	    ADVFS5_SUM_BLK(v->levels - 1U) + 1U, 2U * v->levels + 1U);
	for (i = 0; i <= v->levels; i++) {
		if (i > 0) {
			off = ADVFS5_SUM_BLK(i - 1U);
			n = v->level[i - 1U];
		}
		e->off = ADVFS_W64(off);
		(e++)->at = ADVFS_W64(advfs5_addr(v->vd, at));
		at += n;
		/* This is the end behind the last one */
		e->off = ADVFS_W64(off + n);
		if (i < v->levels)
			(e++)->at = ADVFS_W64((uint64_t)ADVFS5_EXT_HOLE);
	}

	c = fixed_cell(v, cells, ADVFS5_FIXED_VOLUME);
	r = advfs5_cellrec_add(c, ADVFS5_CR_VOLUME, sizeof(*r));
	r->reserve = ADVFS_W64(v->reserve);
	r->vd_index = ADVFS_W16((uint16_t)v->vd);
	r->nr_vols = ADVFS_W16((uint16_t)v->nr_vols);
	r->member = ADVFS_W64(v->member);
	(void)advfs5_cellrec_add(c, ADVFS5_CR_RESERVED,
	    sizeof(advfs5_reserved_t));
}

/* ------------------------------------------------------------------ */
/* Free space                                                         */
/* ------------------------------------------------------------------ */

/* The first block behind blk where all blocks up to it are in use, or none */
static uint64_t
same_until(const struct advfs5_newvol *v, uint64_t blk, bool *used)
{
	const uint64_t at[] = { v->used, v->meta_copy, v->far_copy +
	    ADVFS5_HDR_UNIT / v->blk_size,
	    /* There is nothing behind the end that could be free */
	    v->nblk, ~0ULL };
	uint32_t i;

	for (i = 0; blk >= at[i]; i++)
		;
	*used = i % 2U == 0;
	return at[i];
}

/* What the summary has for a block of the bitmap. bits is the bitmap in it, or
 * NULL. */
static void
make_area(const struct advfs5_newvol *v, uint64_t nr, uint8_t *bits,
    advfs5_area_t *a)
{
	const uint32_t group = advfs5_group_blks(v->blk_size);
	const uint64_t first = nr * group, end = first + group;
	uint32_t free = 0, longest = 0, head = 0, tail = 0, runs = 0, len, i;
	uint64_t at, next;
	bool used;

	for (at = first; at < end; at = next) {
		next = same_until(v, at, &used);
		if (next > end)
			next = end;
		len = (uint32_t)(next - at);
		if (!used) {
			free += len;
			longest = len > longest ? len : longest;
			head = at == first ? len : head;
			tail = next == end ? len : tail;
			runs++;
			continue;
		}
		for (i = (uint32_t)(at - first); bits != NULL &&
		    i < (uint32_t)(next - first); i++) {
			if (i % 8U == 0 && (uint32_t)(next - first) - i >= 8U) {
				bits[i / 8U] = 0xff;
				i += 7U;
			} else {
				bits[i / 8U] |= (uint8_t)(1U << i % 8U);
			}
		}
	}
	memset(a, 0, sizeof(*a));
	a->free = ADVFS_W32(free);
	a->longest = ADVFS_W32(longest);
	a->head = ADVFS_W32(head);
	a->tail = ADVFS_W32(tail);
	a->runs = ADVFS_W32(runs);
}

/* Entry nr of level 1 or above, from the areas below it */
static void
make_areas(const struct advfs5_newvol *v, uint32_t level, uint64_t nr,
    advfs5_areas_t *s)
{
	const uint32_t bs = v->blk_size;
	uint64_t per = advfs5_per_blk(bs, sizeof(advfs5_area_t)), i, free = 0;
	uint32_t longest = 0;
	advfs5_area_t a;

	while (--level > 0)
		per *= advfs5_per_blk(bs, sizeof(advfs5_areas_t));
	for (i = nr * per; i < (nr + 1U) * per && i < v->bitmap_cnt; i++) {
		make_area(v, i, NULL, &a);
		free += ADVFS_R32(a.free);
		if (ADVFS_R32(a.longest) > longest)
			longest = ADVFS_R32(a.longest);
	}
	s->free = ADVFS_W64(free);
	s->longest = ADVFS_W32(longest);
}

/* Block i of the summary, which begins with its header */
static void
make_summary(const struct advfs5_newvol *v, uint64_t i, void *blk)
{
	const uint64_t at = v->summary + i;
	advfs5_summary_t *s;
	uint32_t level, n, k;
	void *p;

	if (i == 0) {
		s = blk_begin(v, blk, at, ADVFS5_BLK_SUMMARY,
		    ADVFS5_FIXED_SUMMARY, 0);
		s->version = ADVFS_W32(ADVFS5_SUM_VERSION);
		s->levels = (uint8_t)v->levels;
		s->count = ADVFS_W64(v->bitmap_cnt);
		return;
	}
	i--;
	for (level = 0; i >= v->level[level]; level++)
		i -= v->level[level];
	p = blk_begin(v, blk, at, ADVFS5_BLK_SUMMARY, ADVFS5_FIXED_SUMMARY,
	    ADVFS5_SUM_BLK(level) + i);
	if (level == 0) {
		n = advfs5_per_blk(v->blk_size, sizeof(advfs5_area_t));
		for (k = 0; k < n && i * n + k < v->bitmap_cnt; k++)
			make_area(v, i * n + k, NULL, (advfs5_area_t *)p + k);
		return;
	}
	n = advfs5_per_blk(v->blk_size, sizeof(advfs5_areas_t));
	for (k = 0; k < n && i * n + k < v->level[level - 1U]; k++)
		make_areas(v, level, i * n + k, (advfs5_areas_t *)p + k);
}

/* ------------------------------------------------------------------ */
/* All of it                                                          */
/* ------------------------------------------------------------------ */

uint64_t
advfs5_newvol_blk(const struct advfs5_newvol *v, uint64_t i, void *blk)
{
	uint64_t at = i == v->count - 1U ? v->meta_copy : v->cells + i;
	advfs5_area_t a;
	uint8_t *p;

	if (at >= v->bitmap && at < v->used) {
		p = blk_begin(v, blk, at, ADVFS5_BLK_BITMAP,
		    ADVFS5_FIXED_BITMAP, at - v->bitmap);
		make_area(v, at - v->bitmap, p, &a);
	} else if (at >= v->summary && at < v->bitmap) {
		make_summary(v, at - v->summary, blk);
	} else if (at == v->cells) {
		/* Only its own bit, and that of the fixed cells if they fill
		 * their block. The spare one is not for other files. */
		p = blk_begin(v, blk, at, ADVFS5_BLK_MAP, ADVFS5_FIXED_CELLS, 0);
		p[0] = advfs5_cells_per_blk(v->blk_size) > ADVFS5_FIXED_COUNT ?
		    1 : 3;
	} else if (at == v->cells + 2U) {
		(void)blk_begin(v, blk, at, ADVFS5_BLK_CELLS,
		    ADVFS5_FIXED_CELLS, 2);
	} else {
		/* The fixed cells or their copy */
		fixed_cells(v, blk_begin(v, blk, at, ADVFS5_BLK_CELLS,
		    ADVFS5_FIXED_CELLS, ADVFS5_FIXED_BLK));
	}
	/* No segment of the log has it */
	advfs5_blk_seal(blk, v->blk_size, 0);
	return at;
}

void
advfs5_newvol_hdr(const struct advfs5_newvol *v, const advfs5_hdr_t *one,
    uint64_t size, advfs5_hdr_t *h)
{
	*h = *one;
	h->generation = ADVFS_W64(1ULL);
	h->blk_cnt = ADVFS_W64(v->nblk);
	h->vd_index = ADVFS_W16((uint16_t)v->vd);
	h->log_blk = 0;
	h->log_blk_cnt = 0;
	h->meta_blk = ADVFS_W64(v->cells + ADVFS5_FIXED_BLK);
	h->meta_copy = ADVFS_W64(v->meta_copy);
	h->far_pos = ADVFS_W64(v->far_copy * v->blk_size);
	h->dev_size = ADVFS_W64(size);
	h->member = ADVFS_W64(v->member);
}
