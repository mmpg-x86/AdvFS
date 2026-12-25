/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_fs.c -- cells, files and folders of version 5, to read
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"

#include "advfs5_fs.h"

static int
bad(advfs5_view_t *fs, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(fs->why, sizeof(fs->why), fmt, ap);
	va_end(ap);
	return ADVFS_E_CORRUPT;
}

static int
no_memory(advfs5_view_t *fs)
{
	snprintf(fs->why, sizeof(fs->why), "not enough memory");
	return ADVFS_E_NOMEM;
}

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

int
advfs5_fs_raw(advfs5_view_t *fs, uint32_t vd, uint64_t blk, void *buf)
{
	const advfs5_jblk_t *b;
	int rc;

	if (vd > ADVFS5_MAX_VD || fs->vol[vd] == NULL) {
		snprintf(fs->why, sizeof(fs->why), "volume %u is missing", vd);
		return ADVFS_E_NOENT;
	}
	if (blk >= fs->vol[vd]->nblk)
		return bad(fs, "volume %u has no block %" PRIu64, vd, blk);
	b = advfs5_jrnl_find(&fs->jrnl, vd, blk);
	if (b != NULL) {
		memcpy(buf, b->b.data, fs->blk_size);
		advfs5_blk_seal(buf, fs->blk_size, b->b.last);
		return ADVFS_E_OK;
	}
	rc = advfs5_vol_read(fs->vol[vd], blk, buf);
	if (rc != ADVFS_E_OK)
		snprintf(fs->why, sizeof(fs->why), "volume %u, block %" PRIu64
		    ": cannot be read", vd, blk);
	return rc;
}

int
advfs5_fs_meta(advfs5_view_t *fs, uint64_t addr,
    const struct advfs5_blk_owner *owner, void *buf)
{
	const uint32_t vd = advfs5_addr_vd(addr);
	const uint64_t blk = advfs5_addr_blk(addr);
	enum advfs5_blk_state state;
	int rc = advfs5_fs_raw(fs, vd, blk, buf);

	if (fs->seen != NULL && vd <= ADVFS5_MAX_VD && fs->vol[vd] != NULL &&
	    blk < fs->vol[vd]->nblk)
		fs->seen->meta[vd][blk / 8U] |= (uint8_t)(1U << blk % 8U);
	if (rc != ADVFS_E_OK)
		return rc;
	state = advfs5_blk_check(buf, fs->blk_size,
	    fs->vol[vd]->h->meta_uuid, addr, owner);
	if (state != ADVFS5_BLK_OK)
		return bad(fs, "volume %u, block %" PRIu64 ": %s", vd, blk,
		    advfs5_blk_strstate(state));
	if (ADVFS_R64(((advfs5_blk_t *)buf)->seq) > fs->newest)
		fs->newest = ADVFS_R64(((advfs5_blk_t *)buf)->seq);
	return ADVFS_E_OK;
}

int
advfs5_fs_fixed(advfs5_view_t *fs, uint32_t vd, void *buf)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_CELLS,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_CELLS),
		.pos = ADVFS5_FIXED_BLK,
	};
	const advfs5_hdr_t *h = fs->vol[vd]->h;
	char why[sizeof(fs->why)];
	int rc;

	rc = advfs5_fs_meta(fs, advfs5_addr(vd, ADVFS_R64(h->meta_blk)),
	    &owner, buf);
	if (rc == ADVFS_E_OK)
		return rc;
	memcpy(why, fs->why, sizeof(why));
	if (advfs5_fs_meta(fs, advfs5_addr(vd, ADVFS_R64(h->meta_copy)),
	    &owner, buf) == ADVFS_E_OK)
		return ADVFS_E_OK;
	memcpy(fs->why, why, sizeof(why));
	return rc;
}

/* ------------------------------------------------------------------ */
/* Pieces                                                             */
/* ------------------------------------------------------------------ */

bool
advfs5_map_find(const advfs5_map_t *map, uint64_t blk, struct advfs5_extent *x)
{
	size_t lo = 0, hi = map->n, mid;

	if (blk >= map->end)
		return false;
	/* The last one that does not start behind blk */
	while (hi - lo > 1U) {
		mid = lo + (hi - lo) / 2U;
		if (map->x[mid].off <= blk)
			lo = mid;
		else
			hi = mid;
	}
	*x = map->x[lo];
	return true;
}

void
advfs5_map_free(advfs5_map_t *map)
{
	free(map->x);
	free(map->tree);
	memset(map, 0, sizeof(*map));
}

/* Add n entries, whose last one ends at end */
static int
map_add(advfs5_view_t *fs, advfs5_map_t *map, const advfs5_extent_t *e,
    uint32_t n, uint64_t end)
{
	struct advfs5_extent *x;
	size_t want = map->n + n;
	uint32_t i;

	if (want > map->alloc) {
		want += map->alloc;
		x = realloc(map->x, want * sizeof(*x));
		if (x == NULL)
			return no_memory(fs);
		map->x = x;
		map->alloc = want;
	}
	for (i = 0; i < n; i++) {
		x = &map->x[map->n];
		if (!advfs5_extent_get(&e[i], i + 1U < n ?
		    ADVFS_R64(e[i + 1U].off) : end, fs->blk_size, x) ||
		    x->off != map->end)
			return bad(fs, "impossible piece at block %" PRIu64
			    " of the file", ADVFS_R64(e[i].off));
		if (x->vd != 0 && fs->vol[x->vd] != NULL &&
		    (x->blk >= fs->vol[x->vd]->nblk ||
		    x->len > fs->vol[x->vd]->nblk - x->blk))
			return bad(fs, "blocks %" PRIu64 "-%" PRIu64 " are "
			    "behind the end of volume %u", x->blk,
			    x->blk + x->len - 1U, x->vd);
		map->end = x->off + x->len;
		map->n++;
	}
	return ADVFS_E_OK;
}

/* What a tree block has to agree with */
struct tree_want {
	struct advfs5_blk_owner owner;
	uint32_t	 level;
	uint64_t	 first;		/* key */
	uint64_t	 end;		/* first key of the neighbour, or all
					 * ones */
};

/* For each level the address of the block that comes next, 0 behind the last
 * one, and ANY before the first one */
struct tree_walk {
	uint64_t	 right[ADVFS5_TREE_MAX_HEIGHT];
};

#define ANY	UINT64_MAX

static int
tree_load(advfs5_view_t *fs, advfs5_map_t *map, uint64_t addr,
    const struct tree_want *w, struct tree_walk *walk)
{
	const uint32_t max = advfs5_per_blk(fs->blk_size,
	    sizeof(advfs5_extent_t)) - (uint32_t)(sizeof(advfs5_tree_t) /
	    sizeof(advfs5_extent_t));
	uint8_t *buf = malloc(fs->blk_size);
	const advfs5_tree_t *t = (const void *)(buf + sizeof(advfs5_blk_t));
	const advfs5_extent_t *e = (const void *)(t + 1);
	struct tree_want next = *w;
	uint64_t *tree, end;
	uint32_t i, n;
	size_t alloc;
	int rc;

	if (buf == NULL)
		return no_memory(fs);
	rc = advfs5_fs_meta(fs, addr, &w->owner, buf);
	if (rc != ADVFS_E_OK)
		goto out;
	if (map->ntree == map->tree_alloc) {
		alloc = 2U * map->tree_alloc + 16U;
		tree = realloc(map->tree, alloc * sizeof(*tree));
		if (tree == NULL) {
			rc = no_memory(fs);
			goto out;
		}
		map->tree = tree;
		map->tree_alloc = alloc;
	}
	map->tree[map->ntree++] = addr;

	n = ADVFS_R32(t->count);
	end = ADVFS_R64(t->end);
	rc = bad(fs, "volume %u, block %" PRIu64 ": wrong header of the tree",
	    advfs5_addr_vd(addr), advfs5_addr_blk(addr));
	if (ADVFS_R16(t->type) != ADVFS5_TREE_EXTENTS ||
	    t->version != ADVFS5_TREE_VERSION || t->level != w->level ||
	    n == 0 || n > max || ADVFS_R64(t->first) != w->first ||
	    ADVFS_R64(e[0].off) != w->first ||
	    (t->right != 0 && !advfs5_addr_valid(ADVFS_R64(t->right))) ||
	    (walk->right[w->level] != ANY && walk->right[w->level] != addr))
		goto out;
	walk->right[w->level] = ADVFS_R64(t->right);
	/* Only the last leaf ends somewhere else than its neighbour begins */
	if (w->level == 0 && w->end == UINT64_MAX ? end <= w->first :
	    end != w->end)
		goto out;
	if (w->level == 0) {
		rc = map_add(fs, map, e, n, end);
		goto out;
	}
	next.level--;
	for (i = 0; i < n; i++) {
		next.first = ADVFS_R64(e[i].off);
		next.end = i + 1U < n ? ADVFS_R64(e[i + 1U].off) : end;
		if (next.first >= next.end || !advfs5_addr_valid(
		    ADVFS_R64(e[i].at)))
			goto out;
	}
	for (i = 0, rc = ADVFS_E_OK; i < n && rc == ADVFS_E_OK; i++) {
		next.first = ADVFS_R64(e[i].off);
		next.end = i + 1U < n ? ADVFS_R64(e[i + 1U].off) : end;
		rc = tree_load(fs, map, ADVFS_R64(e[i].at), &next, walk);
	}
out:
	free(buf);
	return rc;
}

int
advfs5_fs_map(advfs5_view_t *fs, const advfs5_cell_t *c, advfs5_map_t *map)
{
	const advfs5_extent_t *e = advfs5_cellrec_find(c, ADVFS5_CR_EXTENTS);
	const advfs5_root_t *root = advfs5_cellrec_find(c, ADVFS5_CR_ROOT);
	const advfs5_cellrec_t *r;
	struct tree_walk walk;
	struct tree_want w;
	uint32_t i, n;
	int rc;

	memset(map, 0, sizeof(*map));
	if (e != NULL) {
		r = (const advfs5_cellrec_t *)(const void *)e - 1;
		n = (ADVFS_R16(r->len) - (uint32_t)sizeof(*r)) /
		    (uint32_t)sizeof(*e) - 1U;
		return map_add(fs, map, e, n, ADVFS_R64(e[n].off));
	}
	if (root == NULL)
		return ADVFS_E_OK;
	memset(&w, 0, sizeof(w));
	w.owner.magic = ADVFS5_BLK_TREE;
	w.owner.fileset = ADVFS_R64(c->fileset);
	w.owner.file = ADVFS_R64(c->file);
	w.owner.reuse = ADVFS_R32(c->reuse);
	w.level = root->height - 1U;
	w.end = UINT64_MAX;
	for (i = 0; i < ADVFS5_TREE_MAX_HEIGHT; i++)
		walk.right[i] = i < root->height ? ANY : 0;
	rc = tree_load(fs, map, ADVFS_R64(root->root), &w, &walk);
	for (i = 0; rc == ADVFS_E_OK && i < root->height; i++) {
		if (walk.right[i] != 0)
			rc = bad(fs, "its tree goes on behind the last block");
	}
	if (rc == ADVFS_E_OK && map->n != ADVFS_R64(root->count))
		return bad(fs, "its tree has %zu pieces, but should have %"
		    PRIu64, map->n, ADVFS_R64(root->count));
	return rc;
}

/* ------------------------------------------------------------------ */
/* Cells                                                              */
/* ------------------------------------------------------------------ */

int
advfs5_fs_block(advfs5_view_t *fs, const advfs5_map_t *map,
    const struct advfs5_blk_owner *owner, void *buf)
{
	struct advfs5_extent x;
	uint64_t blk;

	if (!advfs5_map_find(map, owner->pos, &x) || x.vd == 0 || x.unwritten)
		return bad(fs, "its block %" PRIu64 " is missing", owner->pos);
	blk = x.blk + owner->pos - x.off;
	/* The one with the fixed cells has more cells, and a copy of all */
	if (owner->magic == ADVFS5_BLK_CELLS && owner->fileset == 0 &&
	    owner->file == ADVFS5_FIXED_FILE(x.vd, ADVFS5_FIXED_CELLS) &&
	    owner->pos == ADVFS5_FIXED_BLK && fs->vol[x.vd] != NULL &&
	    blk == ADVFS_R64(fs->vol[x.vd]->h->meta_blk))
		return advfs5_fs_fixed(fs, x.vd, buf);
	return advfs5_fs_meta(fs, advfs5_addr(x.vd, blk), owner, buf);
}

/* Good blocks with cells.  Each has one place where it can be. */
struct advfs5_cell_blks {
	uint32_t	 n;
	struct {
		uint32_t	 vd;	/* 0 if there is none */
		uint64_t	 pos;	/* in the cell file */
	}		*at;
	uint8_t		*data;
};

#define KEPT_BYTES	(8U << 20)

static struct advfs5_cell_blks *
kept_new(uint32_t blk_size)
{
	struct advfs5_cell_blks *k = calloc(1, sizeof(*k));

	if (k == NULL)
		return NULL;
	k->n = KEPT_BYTES / blk_size;
	k->at = calloc(k->n, sizeof(*k->at));
	k->data = malloc(KEPT_BYTES);
	if (k->at != NULL && k->data != NULL)
		return k;
	free(k->at);
	free(k->data);
	free(k);
	return NULL;
}

/* A block of the cell file of volume vd.  Many cells are in it, and its checksum
 * is not cheap. */
static int
cell_blk(advfs5_view_t *fs, uint32_t vd, uint64_t pos, const uint8_t **blk)
{
	const struct advfs5_blk_owner cells = {
		.magic = ADVFS5_BLK_CELLS,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_CELLS),
		.pos = pos,
	};
	struct advfs5_cell_blks *k = fs->kept;
	uint8_t *data;
	uint32_t i;
	int rc;

	if (k == NULL) {
		k = fs->kept = kept_new(fs->blk_size);
		if (k == NULL)
			return no_memory(fs);
	}
	i = (uint32_t)((pos + vd * 7ULL) % k->n);
	*blk = data = k->data + (size_t)i * fs->blk_size;
	if (k->at[i].vd == vd && k->at[i].pos == pos)
		return ADVFS_E_OK;
	k->at[i].vd = 0;
	rc = advfs5_fs_block(fs, &fs->cells[vd], &cells, data);
	if (rc == ADVFS_E_OK) {
		k->at[i].vd = vd;
		k->at[i].pos = pos;
	}
	return rc;
}

int
advfs5_fs_cell(advfs5_view_t *fs, uint64_t addr,
    const struct advfs5_cell_owner *owner, advfs5_cell_t *c)
{
	enum advfs5_cell_state state;
	struct advfs5_cell_pos pos;
	const uint8_t *blk;
	uint32_t type;
	int rc;

	if (!advfs5_cell_pos(fs->blk_size, addr, &pos))
		return bad(fs, "0x%" PRIx64 " is not the address of a cell",
		    addr);
	if (fs->vol[pos.vd] == NULL) {
		snprintf(fs->why, sizeof(fs->why), "volume %u is missing",
		    pos.vd);
		return ADVFS_E_NOENT;
	}
	rc = cell_blk(fs, pos.vd, pos.blk, &blk);
	if (rc != ADVFS_E_OK)
		return rc;
	memcpy(c, blk + sizeof(advfs5_blk_t) + (size_t)pos.cell * sizeof(*c),
	    sizeof(*c));
	state = advfs5_cell_check(c, fs->blk_size, owner, &type);
	if (state != ADVFS5_CELL_OK)
		return bad(fs, "cell %u.%" PRIu64 ".%u: %s", pos.vd, pos.blk,
		    pos.cell, advfs5_cell_strstate(state));
	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* The filesystem                                                     */
/* ------------------------------------------------------------------ */

static void
load_cells(advfs5_view_t *fs, uint32_t vd, void *buf)
{
	struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_CELLS),
	};
	advfs5_cell_t c;
	uint32_t type;

	if (advfs5_fs_fixed(fs, vd, buf) != ADVFS_E_OK)
		return;
	memcpy(&c, (uint8_t *)buf + sizeof(advfs5_blk_t), sizeof(c));
	if (advfs5_cell_check(&c, fs->blk_size, &owner, &type) !=
	    ADVFS5_CELL_OK || advfs5_fs_map(fs, &c, &fs->cells[vd]) !=
	    ADVFS_E_OK)
		advfs5_map_free(&fs->cells[vd]);
}

int
advfs5_fs_open(advfs5_view_t *fs, const advfs5_dev_t *vol, uint32_t nvol)
{
	uint8_t *buf;
	uint32_t i;
	int rc;

	memset(fs, 0, sizeof(*fs));
	rc = advfs5_jrnl_load(&fs->jrnl, vol, nvol);
	if (rc != ADVFS_E_OK)
		return rc;
	fs->blk_size = vol[0].blk_size;
	buf = malloc(fs->blk_size);
	if (buf == NULL) {
		advfs5_jrnl_free(&fs->jrnl);
		return ADVFS_E_NOMEM;
	}
	for (i = 0; i < nvol; i++)
		fs->vol[vol[i].vd] = &vol[i];
	for (i = 0; i < nvol; i++)
		load_cells(fs, vol[i].vd, buf);
	free(buf);
	return ADVFS_E_OK;
}

void
advfs5_fs_changed(advfs5_view_t *fs)
{
	if (fs->kept == NULL)
		return;
	free(fs->kept->at);
	free(fs->kept->data);
	free(fs->kept);
	fs->kept = NULL;
}

void
advfs5_fs_close(advfs5_view_t *fs)
{
	uint32_t i;

	for (i = 0; i <= ADVFS5_MAX_VD; i++)
		advfs5_map_free(&fs->cells[i]);
	advfs5_fs_changed(fs);
	advfs5_jrnl_free(&fs->jrnl);
}
