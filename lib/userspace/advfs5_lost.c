/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_lost.c -- names for files of version 5 that have lost theirs, and new
 * indexes for folders
 *
 * Each step is one commit of the log, so that it is there completely or not at
 * all.  The blocks of a step are changed in memory first.
 */
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods5_file.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"
#include "advfs5_folder.h"
#include "advfs5_index.h"
#include "advfs5_map.h"
#include "advfs5_space.h"
#include "advfs5_tree.h"

#include "advfs5_fs.h"
#include "advfs5_jrnl.h"
#include "advfs5_lost.h"

#define MAX_BLKS	64U
#define NAME		"lost+found"
#define ENTRIES(blk)	((void *)((uint8_t *)(blk) + sizeof(advfs5_blk_t)))

/* A cell of a block in memory */
struct at_cell {
	advfs5_cell_t	*c;
	uint64_t	 addr;		/* of the cell */
};

struct edit {
	advfs5_view_t	 fs;		/* of the disk, without the log */
	advfs5_jrnl_t	 j;
	const advfs5_dev_t *vol[ADVFS5_MAX_VD + 1];	/* by number */
	bool		 leaves[ADVFS5_MAX_VD + 1];	/* it is being removed */
	uint64_t	 area[ADVFS5_MAX_VD + 1];	/* of the bitmap, where
					 * the last block was free */
	uint32_t	 size;		/* of a block */
	uint32_t	 max;		/* blocks in a step */
	uint64_t	 sec;
	uint32_t	 nsec;
	int		 rc;		/* the first error */
	/* The blocks that this step has changed */
	struct { uint64_t addr; uint8_t *data; } blk[MAX_BLKS];
	uint32_t	 nblk;
	uint8_t		*tmp;		/* one more, to look at */
	/* Of the fileset */
	uint64_t	 fileset;
	uint64_t	 dir_cell;	/* address */
	uint32_t	 dir_reuse;
	advfs5_map_t	 dir;		/* its file directory */
	/* The folder for the names */
	uint64_t	 num;		/* 0 if there is none yet */
	uint32_t	 reuse;
	uint64_t	 cell;
	advfs5_map_t	 map;
	uint64_t	 room;		/* the blocks before this one are full */
};

static void *
fail(struct edit *e, int rc)
{
	if (e->rc == ADVFS_E_OK)
		e->rc = rc;
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

static uint8_t *
in_step(const struct edit *e, uint64_t addr)
{
	uint32_t i;

	for (i = 0; i < e->nblk; i++) {
		if (e->blk[i].addr == addr)
			return e->blk[i].data;
	}
	return NULL;
}

/* A block to look at, until the next one is read */
static uint8_t *
look(struct edit *e, uint64_t addr, const struct advfs5_blk_owner *owner)
{
	const uint32_t vd = advfs5_addr_vd(addr);
	uint8_t *data = in_step(e, addr);
	enum advfs5_blk_state state;
	int rc;

	if (data != NULL)
		return data;
	if (addr == 0 || vd > ADVFS5_MAX_VD || e->vol[vd] == NULL)
		return fail(e, ADVFS_E_CORRUPT);
	rc = advfs5_vol_meta(e->vol[vd], advfs5_addr_blk(addr), owner, e->tmp,
	    &state);
	if (rc != ADVFS_E_OK || state != ADVFS5_BLK_OK)
		return fail(e, rc != ADVFS_E_OK ? rc : ADVFS_E_CORRUPT);
	return e->tmp;
}

static uint8_t *
add_blk(struct edit *e, uint64_t addr)
{
	uint8_t *data;

	if (e->nblk == MAX_BLKS)
		return fail(e, ADVFS_E_CORRUPT);
	data = calloc(1, e->size);
	if (data == NULL)
		return fail(e, ADVFS_E_NOMEM);
	e->blk[e->nblk].addr = addr;
	e->blk[e->nblk++].data = data;
	return data;
}

/* A block to change */
static uint8_t *
get(struct edit *e, uint64_t addr, const struct advfs5_blk_owner *owner)
{
	uint8_t *data = in_step(e, addr);

	if (data != NULL)
		return data;
	if (look(e, addr, owner) == NULL)
		return NULL;
	data = add_blk(e, addr);
	return data == NULL ? NULL : memcpy(data, e->tmp, e->size);
}

static uint8_t *
make(struct edit *e, uint64_t addr, const struct advfs5_blk_owner *owner)
{
	uint8_t *data = add_blk(e, addr);

	if (data != NULL)
		advfs5_blk_init(data, e->size, e->vol[advfs5_addr_vd(addr)]->h->
		    meta_uuid, addr, owner);
	return data;
}

static void
forget(struct edit *e)
{
	while (e->nblk > 0)
		free(e->blk[--e->nblk].data);
}

/* Write what this step has changed */
static bool
commit(struct edit *e)
{
	advfs5_change_t c[MAX_BLKS];
	const advfs5_hdr_t *h;
	uint8_t *data;
	uint32_t i, vd;
	uint64_t blk;

	/* The two blocks with the fixed cells have to be equal */
	for (i = 0; e->rc == ADVFS_E_OK && i < e->nblk; i++) {
		vd = advfs5_addr_vd(e->blk[i].addr);
		blk = advfs5_addr_blk(e->blk[i].addr);
		h = e->vol[vd]->h;
		if (blk == ADVFS_R64(h->meta_blk) && in_step(e, advfs5_addr(vd,
		    ADVFS_R64(h->meta_copy))) == NULL) {
			data = add_blk(e, advfs5_addr(vd,
			    ADVFS_R64(h->meta_copy)));
			if (data == NULL)
				break;
			memcpy(data, e->blk[i].data, e->size);
			((advfs5_blk_t *)(void *)data)->addr = ADVFS_W64(
			    advfs5_addr(vd, ADVFS_R64(h->meta_copy)));
		}
		c[i].vd = vd;
		c[i].blk = blk;
		c[i].data = e->blk[i].data;
	}
	if (e->nblk > e->max)
		fail(e, ADVFS_E_CORRUPT);
	if (e->rc == ADVFS_E_OK)
		e->rc = advfs5_jrnl_commit(&e->j, c, e->nblk);
	advfs5_fs_changed(&e->fs);
	forget(e);
	return e->rc == ADVFS_E_OK;
}

static uint64_t
map_addr(const advfs5_map_t *map, uint64_t pos)
{
	struct advfs5_extent x;

	if (!advfs5_map_find(map, pos, &x) || x.vd == 0 || x.unwritten)
		return 0;
	return advfs5_addr(x.vd, x.blk + pos - x.off);
}

/* ------------------------------------------------------------------ */
/* Cells                                                              */
/* ------------------------------------------------------------------ */

static struct advfs5_blk_owner
cells_owner(uint32_t vd, uint64_t pos)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_CELLS,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_CELLS), .pos = pos,
	};

	return owner;
}

/* A cell to change, or c->c is NULL */
static struct at_cell
get_cell(struct edit *e, uint64_t addr, const struct advfs5_cell_owner *owner)
{
	struct at_cell at = { NULL, addr };
	struct advfs5_blk_owner cells;
	struct advfs5_cell_pos pos;
	uint32_t type;
	uint8_t *blk;

	if (!advfs5_cell_pos(e->size, addr, &pos)) {
		fail(e, ADVFS_E_CORRUPT);
		return at;
	}
	cells = cells_owner(pos.vd, pos.blk);
	blk = get(e, map_addr(&e->fs.cells[pos.vd], pos.blk), &cells);
	if (blk == NULL)
		return at;
	at.c = (advfs5_cell_t *)ENTRIES(blk) + pos.cell;
	if (advfs5_cell_check(at.c, e->size, owner, &type) != ADVFS5_CELL_OK ||
	    advfs5_cellrec_find(at.c, ADVFS5_CR_FILE) == NULL)
		at.c = fail(e, ADVFS_E_CORRUPT);
	return at;
}

/* A record of the cell, which has it */
static void *
rec(advfs5_cell_t *c, uint32_t type)
{
	const uint8_t *p = advfs5_cellrec_find(c, type);

	return p == NULL ? NULL : (uint8_t *)c + (p - (const uint8_t *)c);
}

static struct at_cell
get_file(struct edit *e, uint64_t num, uint32_t reuse, uint64_t addr)
{
	const struct advfs5_cell_owner owner = {
		.fileset = e->fileset, .file = num, .reuse = reuse,
	};

	return get_cell(e, addr, &owner);
}

/* The one of the file directory */
static struct at_cell
get_dir(struct edit *e)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_DIRECTORY_FILE(e->fileset),
		.reuse = e->dir_reuse,
	};

	return get_cell(e, e->dir_cell, &owner);
}

/* The times and the counter of a file that has changed */
static void
touch(const struct edit *e, advfs5_file_t *f, bool contents)
{
	f->ctime = ADVFS_W64(e->sec);
	f->ctime_ns = ADVFS_W32(e->nsec);
	if (contents) {
		f->mtime = f->ctime;
		f->mtime_ns = f->ctime_ns;
	}
	f->change = ADVFS_W64(ADVFS_R64(f->change) + 1U);
}

/* What the fileset has more now */
static void
count(struct edit *e, uint64_t files, uint64_t blks)
{
	struct at_cell at = get_dir(e);
	advfs5_fileset_t *s;

	if (at.c == NULL)
		return;
	s = rec(at.c, ADVFS5_CR_FILESET);
	if (s == NULL) {
		fail(e, ADVFS_E_CORRUPT);
		return;
	}
	s->files = ADVFS_W64(ADVFS_R64(s->files) + files);
	s->blks = ADVFS_W64(ADVFS_R64(s->blks) + blks);
}

/* ------------------------------------------------------------------ */
/* Free blocks                                                        */
/* ------------------------------------------------------------------ */

/* The map of one of the files with fixed cells */
static bool
fixed_map(struct edit *e, uint32_t vd, uint32_t cell, advfs5_map_t *map)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(vd, cell),
	};
	advfs5_cell_t c;
	int rc;

	memset(map, 0, sizeof(*map));
	rc = advfs5_fs_cell(&e->fs, advfs5_cell_addr(vd, ADVFS5_FIXED_BLK,
	    cell), &owner, &c);
	if (rc == ADVFS_E_OK)
		rc = advfs5_fs_map(&e->fs, &c, map);
	if (rc != ADVFS_E_OK) {
		advfs5_map_free(map);
		fail(e, rc);
	}
	return rc == ADVFS_E_OK;
}

/* Take a block of area i of the bitmap.  Returns its number on the volume. */
static uint64_t
take_bit(struct edit *e, uint32_t vd, const advfs5_map_t *bitmap, uint64_t i,
    advfs5_area_t *a, bool tree)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_BITMAP,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_BITMAP), .pos = i,
	};
	uint8_t *bits = get(e, map_addr(bitmap, i), &owner);
	uint32_t bit;

	if (bits == NULL)
		return 0;
	bit = advfs5_bits_next(bits, e->size, 0, false);
	if (!advfs5_bits_change(bits, e->size, bit, 1, true)) {
		fail(e, ADVFS_E_CORRUPT);
		return 0;
	}
	advfs5_area_count(bits, e->size, a);
	if (tree)
		a->flags |= ADVFS_W32(ADVFS5_AREA_TREES);
	return i * advfs5_group_blks(e->size) + bit;
}

/* The address of a block of this volume that was free, or 0 */
static uint64_t
take_on(struct edit *e, uint32_t vd, bool tree)
{
	const uint32_t per = advfs5_per_blk(e->size, sizeof(advfs5_area_t));
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_SUMMARY,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_SUMMARY),
	};
	advfs5_map_t bitmap, sum;
	const advfs5_area_t *a;
	uint64_t n, i, addr = 0, blk = 0;
	uint8_t *data;

	if (!fixed_map(e, vd, ADVFS5_FIXED_BITMAP, &bitmap))
		return 0;
	if (!fixed_map(e, vd, ADVFS5_FIXED_SUMMARY, &sum)) {
		advfs5_map_free(&bitmap);
		return 0;
	}
	a = NULL;
	/* All of them, but from the last place on: a large volume can have
	 * many full ones in front of that */
	i = e->area[vd];
	for (n = 0; n < bitmap.end; n++, i++) {
		if (i >= bitmap.end)
			i = 0;
		if (a == NULL || i % per == 0) {
			owner.pos = ADVFS5_SUM_BLK(0) + i / per;
			addr = map_addr(&sum, owner.pos);
			data = look(e, addr, &owner);
			if (data == NULL)
				break;
			a = ENTRIES(data);
		}
		if (a[i % per].free == 0)
			continue;
		data = get(e, addr, &owner);
		if (data != NULL)
			blk = take_bit(e, vd, &bitmap, i, (advfs5_area_t *)
			    ENTRIES(data) + i % per, tree);
		e->area[vd] = i;
		break;
	}
	advfs5_map_free(&bitmap);
	advfs5_map_free(&sum);
	return blk == 0 ? 0 : advfs5_addr(vd, blk);
}

/* Look at volume first before the others.  With only, not at those.  One that is
 * being removed gets nothing new, but for its own cells. */
static uint64_t
take(struct edit *e, uint32_t first, bool only, bool tree)
{
	uint64_t addr = only || !e->leaves[first] ? take_on(e, first, tree) : 0;
	uint32_t vd;

	for (vd = 1; vd <= ADVFS5_MAX_VD && addr == 0 && !only &&
	    e->rc == ADVFS_E_OK; vd++) {
		if (vd != first && e->vol[vd] != NULL && !e->leaves[vd])
			addr = take_on(e, vd, tree);
	}
	return addr;
}

/* ------------------------------------------------------------------ */
/* One more block at the end of a file                                */
/* ------------------------------------------------------------------ */

struct grow {
	struct edit	*e;
	struct advfs5_blk_owner tree;
	uint32_t	 vd;
	bool		 only;
	uint32_t	 n;		/* new blocks of the tree */
};

static void *
tree_get(void *ctx, uint64_t addr)
{
	struct grow *g = ctx;

	return get(g->e, addr, &g->tree);
}

static void *
tree_alloc(void *ctx, uint64_t *addr)
{
	struct grow *g = ctx;

	*addr = take(g->e, g->vd, g->only, true);
	if (*addr == 0)
		return fail(g->e, ADVFS_E_SIZE_OVERFLOW);
	g->n++;
	return make(g->e, *addr, &g->tree);
}

/* A file that grows loses none */
static bool
tree_free(void *ctx, uint64_t addr)
{
	struct grow *g = ctx;

	(void)addr;
	fail(g->e, ADVFS_E_CORRUPT);
	return false;
}

/* What the cell says about the blocks of the file, which goes from there.
 * Returns the place of its record, which is the first one behind the file
 * record: nothing can follow an attribute that goes on in the next cell. */
static uint32_t
load_map(advfs5_cell_t *c, struct advfs5_map *m)
{
	const advfs5_extent_t *x = advfs5_cellrec_find(c, ADVFS5_CR_EXTENTS);
	const advfs5_root_t *root = advfs5_cellrec_find(c, ADVFS5_CR_ROOT);
	const advfs5_cellrec_t *r;
	uint32_t len;

	memset(m, 0, sizeof(*m));
	r = (const advfs5_cellrec_t *)(const void *)c->recs;
	len = (ADVFS_R16(r->len) + 7U) & ~7U;
	if (x != NULL) {
		r = (const advfs5_cellrec_t *)(const void *)x - 1;
		m->count = (ADVFS_R16(r->len) - (uint32_t)sizeof(*r)) /
		    sizeof(*x) - 1U;
		memcpy(m->list, x, (m->count + 1U) * sizeof(*x));
		len = (uint32_t)((const uint8_t *)r - c->recs);
		advfs5_cellrec_remove(c, r);
	} else if (root != NULL) {
		m->root = ADVFS_R64(root->root);
		m->height = root->height;
		m->count = ADVFS_R64(root->count);
		r = (const advfs5_cellrec_t *)(const void *)root - 1;
		len = (uint32_t)((const uint8_t *)r - c->recs);
		advfs5_cellrec_remove(c, r);
	}
	return len;
}

static bool
add_map(advfs5_cell_t *c, const struct advfs5_map *m)
{
	const uint32_t len = (uint32_t)((m->count + 1U) *
	    sizeof(advfs5_extent_t));
	advfs5_root_t *root;
	void *p;

	if (m->height == 0) {
		p = advfs5_cellrec_add(c, ADVFS5_CR_EXTENTS, len);
		if (p != NULL)
			memcpy(p, m->list, len);
		return p != NULL;
	}
	root = advfs5_cellrec_add(c, ADVFS5_CR_ROOT, sizeof(*root));
	if (root == NULL)
		return false;
	root->root = ADVFS_W64(m->root);
	root->height = (uint8_t)m->height;
	root->type = ADVFS5_TREE_EXTENTS;
	root->count = ADVFS_W64(m->count);
	return true;
}

/* The record goes to the place that load_map() gave */
static bool
save_map(advfs5_cell_t *c, const struct advfs5_map *m, uint32_t at)
{
	const uint32_t len = ADVFS_R16(c->used) - at;
	uint8_t rest[sizeof(c->recs)];
	uint32_t used;

	memcpy(rest, c->recs + at, len);
	memset(c->recs + at, 0, len);
	c->used = ADVFS_W16((uint16_t)at);
	if (!add_map(c, m))
		return false;
	used = ADVFS_R16(c->used);
	if (len > ADVFS5_CELL_ROOM - used)
		return false;
	memcpy(c->recs + used, rest, len);
	c->used = ADVFS_W16((uint16_t)(used + len));
	return true;
}

/*
 * Add a block to the file with this cell, which has size bytes in whole blocks,
 * and all of them there.  The new one has nothing but its header.  With only it
 * has to be on volume vd.  *blks gets how many blocks the file has more.
 */
static uint8_t *
grow(struct edit *e, struct at_cell at, uint32_t magic, uint32_t vd, bool only,
    uint64_t *blks)
{
	advfs5_file_t *f = rec(at.c, ADVFS5_CR_FILE);
	struct advfs5_blk_owner owner = {
		.magic = magic, .fileset = ADVFS_R64(at.c->fileset),
		.file = ADVFS_R64(at.c->file), .reuse = ADVFS_R32(at.c->reuse),
		.pos = ADVFS_R64(f->size) / e->size,
	};
	struct grow g = {
		.e = e, .tree = owner, .vd = vd, .only = only,
	};
	struct advfs5_map_io io = {
		.ctx = &g, .blk_size = e->size,
		.tree_max = advfs5_tree_max(e->size), .get = tree_get,
		.alloc = tree_alloc, .free = tree_free,
	};
	const uint64_t addr = take(e, vd, only, false);
	struct advfs5_extent x = {
		.off = owner.pos, .len = 1, .blk = advfs5_addr_blk(addr),
		.vd = advfs5_addr_vd(addr),
	};
	struct advfs5_map m;
	uint32_t at_map;

	if (addr == 0)
		return fail(e, ADVFS_E_SIZE_OVERFLOW);
	g.tree.magic = ADVFS5_BLK_TREE;
	g.tree.pos = 0;
	at_map = load_map(at.c, &m);
	io.list_max = advfs5_cell_room(at.c) / (uint32_t)sizeof(m.list[0]) - 1U;
	if (io.list_max > ADVFS5_LIST_MAX)
		io.list_max = ADVFS5_LIST_MAX;
	/* The error of a function above is the first one */
	if (advfs5_map_set(&m, &io, &x) != ADVFS5_MAP_OK ||
	    !save_map(at.c, &m, at_map))
		return fail(e, ADVFS_E_CORRUPT);
	f = rec(at.c, ADVFS5_CR_FILE);
	f->size = ADVFS_W64((owner.pos + 1U) * e->size);
	f->blks = ADVFS_W64(ADVFS_R64(f->blks) + 1U + g.n);
	f->extents = ADVFS_W64(m.count);
	touch(e, f, true);
	*blks += 1U + g.n;
	return make(e, addr, &owner);
}

/* ------------------------------------------------------------------ */
/* A free cell, and a free number                                     */
/* ------------------------------------------------------------------ */

/* A file whose blocks have maps that say which of them are full */
struct pool {
	const advfs5_map_t *map;
	struct advfs5_blk_owner owner;
	uint32_t	 per;		/* entries in a block */
	bool		 (*is_free)(const void *entries, uint64_t pos,
			    uint32_t i);
};

static uint32_t
free_one(const struct pool *p, const uint8_t *blk, uint64_t pos)
{
	uint32_t i;

	for (i = 0; i < p->per; i++) {
		if (p->is_free(blk + sizeof(advfs5_blk_t), pos, i))
			return i;
	}
	return p->per;
}

/* A block with a free entry, whose number goes to *entry.  NULL without an error
 * if there is none. */
static uint8_t *
find_free(struct edit *e, struct pool *p, uint64_t *pos, uint32_t *entry)
{
	const uint32_t group = advfs5_group_blks(e->size);
	const uint32_t magic = p->owner.magic;
	uint64_t first;
	uint32_t bit;
	uint8_t *blk;

	for (first = 0; first < p->map->end; first += group) {
		for (bit = 0; bit < group; bit++) {
			p->owner.magic = ADVFS5_BLK_MAP;
			p->owner.pos = first;
			blk = look(e, map_addr(p->map, first), &p->owner);
			p->owner.magic = magic;
			if (blk == NULL)
				return NULL;
			bit = advfs5_bits_next(blk, e->size, bit, false);
			if (bit >= group || first + bit >= p->map->end)
				break;
			p->owner.pos = first + bit;
			blk = look(e, map_addr(p->map, first + bit), &p->owner);
			if (blk == NULL)
				return NULL;
			*entry = free_one(p, blk, first + bit);
			if (*entry < p->per) {
				*pos = first + bit;
				return get(e, map_addr(p->map, *pos),
				    &p->owner);
			}
		}
	}
	return NULL;
}

/* The entry of this block is in use now.  If it was the last free one, the map
 * has to say so. */
static void
used_one(struct edit *e, struct pool *p, const uint8_t *blk, uint64_t pos)
{
	const uint32_t group = advfs5_group_blks(e->size);
	const uint32_t magic = p->owner.magic;
	uint8_t *map;

	if (free_one(p, blk, pos) < p->per)
		return;
	p->owner.magic = ADVFS5_BLK_MAP;
	p->owner.pos = pos - pos % group;
	/* A new one is not in the map of the file yet, but in this step */
	map = pos < p->map->end ? get(e, map_addr(p->map, p->owner.pos),
	    &p->owner) : NULL;
	p->owner.magic = magic;
	if (map != NULL)
		(void)advfs5_bits_change(map, e->size, (uint32_t)(pos % group),
		    1, true);
}

/* A block at the end, with a map before it if a group starts there */
static uint8_t *
more(struct edit *e, struct pool *p, struct at_cell at, uint32_t vd, bool only,
    uint64_t *pos)
{
	uint64_t blks = 0;
	uint8_t *blk;

	*pos = p->map->end;
	if (advfs5_is_map(e->size, *pos)) {
		blk = grow(e, at, ADVFS5_BLK_MAP, vd, only, &blks);
		if (blk == NULL)
			return NULL;
		(void)advfs5_bits_change(blk, e->size, 0, 1, true);
		++*pos;
	}
	return grow(e, at, p->owner.magic, vd, only, &blks);
}

static bool
cell_free(const void *entries, uint64_t pos, uint32_t i)
{
	const advfs5_cell_t *c = entries;

	return c[i].kind == ADVFS5_CELL_FREE && (pos != ADVFS5_FIXED_BLK ||
	    i >= ADVFS5_FIXED_COUNT);
}

/* A free cell of the volume, of which the caller makes one in use.  With add the
 * file of cells gets another block if there is none. */
static struct at_cell
new_cell(struct edit *e, uint32_t vd, bool add,
    const struct advfs5_cell_owner *owner)
{
	const struct advfs5_cell_owner fixed = {
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_CELLS),
	};
	struct pool p = {
		.map = &e->fs.cells[vd], .owner = cells_owner(vd, 0),
		.per = advfs5_cells_per_blk(e->size), .is_free = cell_free,
	};
	struct at_cell at = { NULL, 0 };
	uint32_t i = 0;
	uint64_t pos;
	uint8_t *blk = find_free(e, &p, &pos, &i);

	if (blk == NULL && add && e->rc == ADVFS_E_OK) {
		at = get_cell(e, advfs5_cell_addr(vd, ADVFS5_FIXED_BLK,
		    ADVFS5_FIXED_CELLS), &fixed);
		if (at.c != NULL)
			blk = more(e, &p, at, vd, true, &pos);
		at.c = NULL;
	}
	if (blk == NULL)
		return at;
	at.c = (advfs5_cell_t *)ENTRIES(blk) + i;
	at.addr = advfs5_cell_addr(vd, pos, i);
	advfs5_cell_init(at.c, owner);
	used_one(e, &p, blk, pos);
	return at;
}

static bool
number_free(const void *entries, uint64_t pos, uint32_t i)
{
	const advfs5_filenum_t *f = entries;

	/* The first block with numbers is the one behind the first map */
	return f[i].cell == 0 && ADVFS_R32(f[i].reuse) != ADVFS5_MAX_REUSE &&
	    (pos != 1 || i >= ADVFS5_FILE_FIRST);
}

/* The entry of a free number, which goes to *num */
static advfs5_filenum_t *
new_number(struct edit *e, uint64_t *num)
{
	const uint32_t group = advfs5_group_blks(e->size);
	struct pool p = {
		.map = &e->dir, .owner = {
			.magic = ADVFS5_BLK_FILES,
			.file = ADVFS5_DIRECTORY_FILE(e->fileset),
			.reuse = e->dir_reuse,
		},
		.per = advfs5_per_blk(e->size, sizeof(advfs5_filenum_t)),
		.is_free = number_free,
	};
	struct advfs5_cell_pos cell;
	advfs5_filenum_t *f;
	struct at_cell at;
	uint32_t i = 0;
	uint64_t pos;
	uint8_t *blk = find_free(e, &p, &pos, &i);

	if (blk == NULL && e->rc == ADVFS_E_OK) {
		at = get_dir(e);
		if (at.c != NULL && advfs5_cell_pos(e->size, at.addr, &cell))
			blk = more(e, &p, at, cell.vd, false, &pos);
	}
	if (blk == NULL)
		return NULL;
	/* Each group has a map first, which has no numbers */
	*num = (pos - pos / group - 1U) * p.per + i;
	f = (advfs5_filenum_t *)ENTRIES(blk) + i;
	f->reuse = ADVFS_W32(ADVFS_R32(f->reuse) + 1U);
	f->cell = ADVFS_W64(1ULL);	/* until the cell is there */
	used_one(e, &p, blk, pos);
	return f;
}

/* ------------------------------------------------------------------ */
/* Folders                                                            */
/* ------------------------------------------------------------------ */

/* The map of a file as it is on the disk */
static bool
read_map(struct edit *e, const struct advfs5_cell_owner *owner, uint64_t addr,
    advfs5_map_t *map)
{
	advfs5_cell_t c;
	int rc = advfs5_fs_cell(&e->fs, addr, owner, &c);

	advfs5_map_free(map);
	if (rc == ADVFS_E_OK)
		rc = advfs5_fs_map(&e->fs, &c, map);
	if (rc != ADVFS_E_OK)
		fail(e, rc);
	return rc == ADVFS_E_OK;
}

static bool
read_folder(struct edit *e, uint64_t num, uint32_t reuse, uint64_t cell,
    advfs5_map_t *map)
{
	const struct advfs5_cell_owner owner = {
		.fileset = e->fileset, .file = num, .reuse = reuse,
	};

	return read_map(e, &owner, cell, map);
}

/* The entry with this name, to look at, or NULL */
static const advfs5_dirent_t *
find_name(struct edit *e, uint64_t folder, uint32_t reuse,
    const advfs5_map_t *map, const char *name)
{
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FOLDER, .fileset = e->fileset,
		.file = folder, .reuse = reuse,
	};
	const advfs5_dirent_t *d;
	uint8_t *blk;

	for (; owner.pos < map->end; owner.pos++) {
		blk = look(e, map_addr(map, owner.pos), &owner);
		if (blk == NULL)
			return NULL;
		d = advfs5_folder_find(blk, e->size, name,
		    (uint32_t)strlen(name));
		if (d != NULL)
			return d;
	}
	return NULL;
}

/* Add a name to the folder with this cell and map.  *from is the first block
 * that can have room, and goes up. */
static bool
add_name(struct edit *e, struct at_cell at, const advfs5_map_t *map,
    uint64_t *from, const char *name, uint64_t num, uint32_t reuse,
    uint32_t type)
{
	const uint32_t len = (uint32_t)strlen(name);
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FOLDER, .fileset = e->fileset,
		.file = ADVFS_R64(at.c->file), .reuse = ADVFS_R32(at.c->reuse),
	};
	struct advfs5_cell_pos cell;
	const advfs5_folder_t *f;
	uint64_t blks = 0;
	uint8_t *blk = NULL;
	advfs5_root_t *ix;

	for (owner.pos = *from; owner.pos < map->end; owner.pos++) {
		blk = look(e, map_addr(map, owner.pos), &owner);
		if (blk == NULL)
			return false;
		f = ENTRIES(blk);
		if (ADVFS_R16(f->largest) >= advfs5_dirent_len(len))
			break;
		blk = NULL;
	}
	*from = owner.pos;
	if (blk != NULL) {
		blk = get(e, map_addr(map, owner.pos), &owner);
	} else if (advfs5_cell_pos(e->size, at.addr, &cell)) {
		blk = grow(e, at, ADVFS5_BLK_FOLDER, cell.vd, false, &blks);
		if (blk != NULL)
			advfs5_folder_init(blk, e->size, 0, 0);
		count(e, 0, blks);
	}
	if (blk == NULL || e->rc != ADVFS_E_OK)
		return false;
	touch(e, rec(at.c, ADVFS5_CR_FILE), true);
	/* The index does not have the name, so nobody may use it from now on.
	 * The next pass of fsck makes it again. */
	ix = rec(at.c, ADVFS5_CR_INDEX);
	if (ix != NULL)
		ix->state = ADVFS5_INDEX_OLD;
	if (advfs5_folder_add(blk, e->size, name, len, num, reuse, type) ==
	    NULL)
		fail(e, ADVFS_E_CORRUPT);
	return e->rc == ADVFS_E_OK;
}

static void
add_link(struct at_cell at)
{
	advfs5_file_t *f = rec(at.c, ADVFS5_CR_FILE);

	f->nlink = ADVFS_W32(ADVFS_R32(f->nlink) + 1U);
}

/* The entry of a file in the file directory */
static bool
find_file(struct edit *e, uint64_t num, advfs5_filenum_t *f)
{
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FILES,
		.file = ADVFS5_DIRECTORY_FILE(e->fileset),
		.reuse = e->dir_reuse,
	};
	uint32_t i;
	uint8_t *blk;

	owner.pos = advfs5_filenum_blk(e->size, num, &i);
	blk = look(e, map_addr(&e->dir, owner.pos), &owner);
	if (blk == NULL)
		return false;
	*f = ((const advfs5_filenum_t *)ENTRIES(blk))[i];
	return true;
}

/* A new folder with this name in the root folder, whose cell is on volume vd.
 * False without an error if there is no free one, and none was to be added. */
static bool
make_folder_on(struct edit *e, uint32_t vd, bool add,
    const advfs5_filenum_t *root, const advfs5_map_t *map, const char *name)
{
	struct at_cell top = get_file(e, ADVFS5_FILE_ROOT,
	    ADVFS_R32(root->reuse), ADVFS_R64(root->cell));
	struct advfs5_cell_owner owner = { .fileset = e->fileset };
	uint64_t blks = 0, from = 0;
	struct at_cell at;
	advfs5_filenum_t *n;
	advfs5_file_t *f;
	uint8_t *blk;

	n = top.c == NULL ? NULL : new_number(e, &owner.file);
	if (n == NULL)
		return false;
	owner.reuse = ADVFS_R32(n->reuse);
	at = new_cell(e, vd, add, &owner);
	if (at.c == NULL)
		return false;
	f = advfs5_cellrec_add(at.c, ADVFS5_CR_FILE, sizeof(*f));
	if (f == NULL)
		return fail(e, ADVFS_E_SIZE_OVERFLOW) != NULL;
	n->cell = ADVFS_W64(at.addr);
	f->mode = ADVFS_W16((uint16_t)(ADVFS5_FT_DIR << ADVFS5_FT_SHIFT |
	    0700U));
	f->nlink = ADVFS_W32(2);
	f->parent = ADVFS_W64((uint64_t)ADVFS5_FILE_ROOT);
	f->parent_reuse = root->reuse;
	touch(e, f, true);
	f->atime = f->btime = f->ctime;
	f->atime_ns = f->btime_ns = f->ctime_ns;
	blk = grow(e, at, ADVFS5_BLK_FOLDER, advfs5_addr_vd(map_addr(map, 0)),
	    false, &blks);
	if (blk == NULL)
		return false;
	advfs5_folder_init(blk, e->size, ADVFS5_FILE_ROOT,
	    ADVFS_R32(root->reuse));
	count(e, 1, blks);
	add_link(top);
	if (!add_name(e, top, map, &from, name, owner.file, owner.reuse,
	    ADVFS5_FT_DIR) || !commit(e))
		return false;
	e->num = owner.file;
	e->reuse = owner.reuse;
	e->cell = at.addr;
	return true;
}

static bool
make_folder(struct edit *e, const advfs5_filenum_t *root,
    const advfs5_map_t *map, const char *name)
{
	uint32_t vd, add;

	/* Only if all cells of all volumes are in use, there are more */
	for (add = 0; add < 2U; add++) {
		for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
			if (e->vol[vd] == NULL || e->leaves[vd])
				continue;
			if (make_folder_on(e, vd, add != 0, root, map, name))
				return true;
			/* Another volume can have space.  What was changed for
			 * this one must not stay in the step. */
			forget(e);
			if (e->rc != ADVFS_E_OK &&
			    e->rc != ADVFS_E_SIZE_OVERFLOW)
				return false;
			e->rc = ADVFS_E_OK;
		}
	}
	return fail(e, ADVFS_E_SIZE_OVERFLOW) != NULL;
}

/* ------------------------------------------------------------------ */
/* Files without a name                                               */
/* ------------------------------------------------------------------ */

/* The maps of files that can have changed */
static bool
load_maps(struct edit *e)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_DIRECTORY_FILE(e->fileset),
		.reuse = e->dir_reuse,
	};
	advfs5_map_t map;
	uint32_t vd;

	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		if (e->vol[vd] == NULL)
			continue;
		/* The old one is good enough to find the fixed cells */
		if (!fixed_map(e, vd, ADVFS5_FIXED_CELLS, &map))
			return false;
		advfs5_map_free(&e->fs.cells[vd]);
		e->fs.cells[vd] = map;
	}
	return read_map(e, &owner, e->dir_cell, &e->dir);
}

/* Go on with this fileset */
static bool
open_fileset(struct edit *e, uint64_t fileset)
{
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FILES,
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FILESETS),
	};
	advfs5_filenum_t f;
	advfs5_map_t map;
	uint32_t i;
	uint8_t *blk;

	e->fileset = fileset;
	if (!fixed_map(e, 1, ADVFS5_FIXED_FILESETS, &map))
		return false;
	owner.pos = advfs5_filenum_blk(e->size, fileset, &i);
	blk = look(e, map_addr(&map, owner.pos), &owner);
	advfs5_map_free(&map);
	if (blk == NULL)
		return false;
	f = ((const advfs5_filenum_t *)ENTRIES(blk))[i];
	e->dir_cell = ADVFS_R64(f.cell);
	e->dir_reuse = ADVFS_R32(f.reuse);
	return load_maps(e);
}

/* Find or make the folder for the names of this fileset */
static bool
open_folder(struct edit *e, uint64_t fileset, FILE *out)
{
	const advfs5_dirent_t *d = NULL;
	advfs5_filenum_t root, f;
	advfs5_map_t map;
	char name[32];
	uint32_t i;

	memset(&map, 0, sizeof(map));
	e->num = 0;
	e->room = 0;
	if (!open_fileset(e, fileset) ||
	    !find_file(e, ADVFS5_FILE_ROOT, &root) ||
	    !read_folder(e, ADVFS5_FILE_ROOT, ADVFS_R32(root.reuse),
	    ADVFS_R64(root.cell), &map)) {
		advfs5_map_free(&map);
		return false;
	}
	/* Something else can have the name */
	snprintf(name, sizeof(name), "%s", NAME);
	for (i = 1; e->num == 0 && e->rc == ADVFS_E_OK; i++) {
		d = find_name(e, ADVFS5_FILE_ROOT, ADVFS_R32(root.reuse), &map,
		    name);
		if (d == NULL)
			break;
		if (d->type == ADVFS5_FT_DIR) {
			e->num = ADVFS_R64(d->file);
			e->reuse = ADVFS_R32(d->reuse);
			if (find_file(e, e->num, &f))
				e->cell = ADVFS_R64(f.cell);
		} else {
			snprintf(name, sizeof(name), "%s.%u", NAME, i);
		}
	}
	if (e->num == 0 && e->rc == ADVFS_E_OK &&
	    make_folder(e, &root, &map, name) && load_maps(e))
		fprintf(out, "fileset %" PRIu64 ": made the folder /%s\n",
		    fileset, name);
	advfs5_map_free(&map);
	return e->rc == ADVFS_E_OK && read_folder(e, e->num, e->reuse, e->cell,
	    &e->map);
}

/* A folder has a new parent */
static void
new_parent(struct edit *e, const struct advfs5_fix_lost *l)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FOLDER, .fileset = l->fileset,
		.file = l->file, .reuse = l->reuse,
	};
	advfs5_dirent_t *d;
	advfs5_map_t map;
	uint8_t *blk;

	memset(&map, 0, sizeof(map));
	if (!read_folder(e, l->file, l->reuse, l->cell, &map)) {
		advfs5_map_free(&map);
		return;
	}
	blk = get(e, map_addr(&map, 0), &owner);
	advfs5_map_free(&map);
	if (blk == NULL)
		return;
	d = advfs5_folder_find(blk, e->size, "..", 2);
	if (d == NULL)
		fail(e, ADVFS_E_CORRUPT);
	else
		advfs5_folder_replace(d, e->num, e->reuse, ADVFS5_FT_DIR);
}

static bool
name_file(struct edit *e, const struct advfs5_fix_lost *l, FILE *out)
{
	struct at_cell file, folder;
	advfs5_file_t *f;
	char name[64];
	uint32_t i;

	snprintf(name, sizeof(name), "#%" PRIu64, l->file);
	for (i = 1; find_name(e, e->num, e->reuse, &e->map, name) != NULL; i++)
		snprintf(name, sizeof(name), "#%" PRIu64 ".%u", l->file, i);
	if (e->rc != ADVFS_E_OK)
		return false;
	file = get_file(e, l->file, l->reuse, l->cell);
	folder = get_file(e, e->num, e->reuse, e->cell);
	if (file.c == NULL || folder.c == NULL)
		return false;
	f = rec(file.c, ADVFS5_CR_FILE);
	f->nlink = ADVFS_W32(l->nlink);
	f->parent = ADVFS_W64(e->num);
	f->parent_reuse = ADVFS_W32(e->reuse);
	touch(e, f, false);
	if (l->type == ADVFS5_FT_DIR) {
		new_parent(e, l);
		add_link(folder);
	}
	if (!add_name(e, folder, &e->map, &e->room, name, l->file, l->reuse,
	    l->type) || !commit(e))
		return false;
	fprintf(out, "fileset %" PRIu64 ": %s %" PRIu64 " is \"%s\" in the "
	    "folder for lost files now\n", l->fileset, l->type ==
	    ADVFS5_FT_DIR ? "folder" : "file", l->file, name);
	/* It can have grown */
	return e->room < e->map.end || (load_maps(e) && read_folder(e, e->num,
	    e->reuse, e->cell, &e->map));
}

/* ------------------------------------------------------------------ */
/* The index of a large folder                                        */
/* ------------------------------------------------------------------ */

static const void *
tree_look(void *ctx, uint64_t addr)
{
	struct grow *g = ctx;

	return look(g->e, addr, &g->tree);
}

/* The most blocks that one more name can change, with the bitmap and its
 * summary for each new block, and the cells of the folder and the fileset */
#define INDEX_BLKS	(ADVFS5_INDEX_MAX_HEIGHT +		\
			3U * ADVFS5_INDEX_NEW_BLKS + 4U)

/* All names of the folder, but not "." and "..", in the order of the index */
static bool
read_names(struct edit *e, const struct advfs5_folder_at *x,
    const advfs5_map_t *map, advfs5_names_t *l)
{
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FOLDER, .fileset = x->fileset,
		.file = x->file, .reuse = x->reuse,
	};
	const advfs5_dirent_t *d;
	const uint8_t *blk;

	for (; owner.pos < map->end; owner.pos++) {
		blk = look(e, map_addr(map, owner.pos), &owner);
		if (blk == NULL)
			return false;
		for (d = NULL; (d = advfs5_dirent_next(blk, e->size, d)) !=
		    NULL; ) {
			if (d->file != 0 && !advfs5_names_add(l,
			    e->vol[1]->h->hash_seed, d, owner.pos))
				return fail(e, ADVFS_E_NOMEM) != NULL;
		}
	}
	advfs5_names_sort(l);
	return true;
}

/* What the record of the folder says after a step with nblk new blocks */
static bool
save_index(struct edit *e, const struct advfs5_folder_at *x,
    const struct advfs5_index *ix, uint64_t nblk, bool last)
{
	struct at_cell at = get_file(e, x->file, x->reuse, x->cell);
	advfs5_root_t *root;
	advfs5_file_t *f;

	if (at.c == NULL)
		return false;
	root = rec(at.c, ADVFS5_CR_INDEX);
	if (root == NULL)
		return fail(e, ADVFS_E_CORRUPT) != NULL;
	root->root = ADVFS_W64(ix->root);
	root->height = (uint8_t)ix->height;
	root->count = ADVFS_W64(ix->count);
	/* Nobody believes a part of an index */
	root->state = last ? ADVFS5_INDEX_GOOD : ADVFS5_INDEX_OLD;
	f = rec(at.c, ADVFS5_CR_FILE);
	f->blks = ADVFS_W64(ADVFS_R64(f->blks) + nblk);
	count(e, 0, nblk);
	return e->rc == ADVFS_E_OK && commit(e);
}

static bool
make_index(struct edit *e, const struct advfs5_folder_at *x)
{
	struct grow g = {
		.e = e, .tree = {
			.magic = ADVFS5_BLK_TREE, .fileset = x->fileset,
			.file = x->file, .reuse = x->reuse,
		}, .vd = 1,
	};
	const struct advfs5_map_io io = {
		.ctx = &g, .blk_size = e->size,
		.tree_max = advfs5_tree_max(e->size), .get = tree_get,
		.alloc = tree_alloc, .free = tree_free, .look = tree_look,
	};
	struct advfs5_index ix = { 0, 0, 0 };
	struct advfs5_cell_pos pos;
	advfs5_map_t map;
	advfs5_names_t l;
	size_t i;
	bool ok;

	memset(&map, 0, sizeof(map));
	memset(&l, 0, sizeof(l));
	if (!read_folder(e, x->file, x->reuse, x->cell, &map)) {
		advfs5_map_free(&map);
		return false;
	}
	if (advfs5_cell_pos(e->size, x->cell, &pos))
		g.vd = pos.vd;
	(void)read_names(e, x, &map, &l);
	advfs5_map_free(&map);
	for (i = 0; e->rc == ADVFS_E_OK && i < l.n; i++) {
		if (advfs5_index_add(&ix, &io, l.e[i].key >>
		    ADVFS5_INDEX_POS_BITS, l.e[i].blk) != ADVFS5_MAP_OK) {
			fail(e, ADVFS_E_CORRUPT);
			break;
		}
		if (i + 1U == l.n || e->nblk + INDEX_BLKS <= e->max)
			continue;
		if (!save_index(e, x, &ix, g.n, false))
			break;
		g.n = 0;
	}
	advfs5_names_free(&l);
	ok = e->rc == ADVFS_E_OK && save_index(e, x, &ix, g.n, true);
	forget(e);
	return ok;
}

/* ------------------------------------------------------------------ */
/* All of them                                                        */
/* ------------------------------------------------------------------ */

/* Get ready to write.  NULL after an error, which is in *rc. */
static struct edit *
edit_open(const advfs5_dev_t *vol, uint32_t nvol, uint64_t newest, int *rc)
{
	struct edit *e = calloc(1, sizeof(*e));
	advfs5_vol_t tab[ADVFS5_MAX_VD + 1];
	struct timespec now;
	uint32_t i;

	*rc = e == NULL ? ADVFS_E_NOMEM : advfs5_fs_open(&e->fs, vol, nvol);
	if (*rc != ADVFS_E_OK) {
		free(e);
		return NULL;
	}
	/* What the steps write is not in this copy of the log */
	advfs5_jrnl_free(&e->fs.jrnl);
	e->fs.jrnl.state = ADVFS5_LOG_CALLER;
	for (i = 0; i < nvol; i++)
		e->vol[vol[i].vd] = &vol[i];
	/* The check has read it before */
	if (advfs5_fs_table(&e->fs, tab) == ADVFS_E_OK)
		for (i = 1; i <= ADVFS5_MAX_VD; i++)
			e->leaves[i] = ADVFS_R16(tab[i].state) ==
			    ADVFS5_VOL_REMOVING;
	e->size = vol->blk_size;
	e->tmp = malloc(e->size);
	(void)clock_gettime(CLOCK_REALTIME, &now);
	e->sec = (uint64_t)now.tv_sec;
	e->nsec = (uint32_t)now.tv_nsec;
	*rc = advfs5_jrnl_load(&e->j, vol, nvol);
	if (*rc != ADVFS_E_OK) {
		advfs5_fs_close(&e->fs);
		free(e->tmp);
		free(e);
		return NULL;
	}
	if (e->j.top < newest)
		e->j.top = newest;
	e->max = advfs5_jrnl_room(&e->j);
	e->max = e->max < MAX_BLKS ? e->max : MAX_BLKS;
	e->rc = e->tmp == NULL ? ADVFS_E_NOMEM : e->j.cut != ADVFS5_LOG_OK ?
	    ADVFS_E_CORRUPT : advfs5_jrnl_begin(&e->j);
	return e;
}

/* Returns the first error */
static int
edit_close(struct edit *e)
{
	int rc = e->rc, end;

	forget(e);
	/* Nothing was written of a step that failed before that */
	if (rc == ADVFS_E_OK || rc == ADVFS_E_SIZE_OVERFLOW) {
		end = advfs5_jrnl_end(&e->j);
		rc = end != ADVFS_E_OK ? end : rc;
	}
	advfs5_jrnl_free(&e->j);
	advfs5_map_free(&e->dir);
	advfs5_map_free(&e->map);
	advfs5_fs_close(&e->fs);
	free(e->tmp);
	free(e);
	return rc;
}

int
advfs5_lost_names(const advfs5_dev_t *vol, uint32_t nvol, uint64_t newest,
    const struct advfs5_fix_lost *l, size_t n, FILE *out, size_t *done)
{
	struct edit *e;
	int rc;

	*done = 0;
	e = edit_open(vol, nvol, newest, &rc);
	if (e == NULL)
		return rc;
	for (; e->rc == ADVFS_E_OK && *done < n; l++) {
		if ((e->fileset != l->fileset &&
		    !open_folder(e, l->fileset, out)) || !name_file(e, l, out))
			break;
		++*done;
	}
	return edit_close(e);
}

int
advfs5_make_indexes(const advfs5_dev_t *vol, uint32_t nvol, uint64_t newest,
    const struct advfs5_folder_at *x, size_t n, size_t *done)
{
	struct edit *e;
	int rc;

	*done = 0;
	e = edit_open(vol, nvol, newest, &rc);
	if (e == NULL)
		return rc;
	for (; e->rc == ADVFS_E_OK && *done < n; x++) {
		if ((e->fileset != x->fileset &&
		    !open_fileset(e, x->fileset)) || !make_index(e, x))
			break;
		++*done;
	}
	return edit_close(e);
}
