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
#include "advfs5_tree.h"

#include "advfs5_fs.h"
#include "advfs5_index.h"
#include "advfs5_spare.h"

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

static size_t *
again_chain(const advfs5_view_t *fs, uint64_t addr)
{
	return &fs->again_hash[addr * 0x9E3779B97F4A7C15ULL >>
	    (64U - fs->again_bits)];
}

const uint8_t *
advfs5_fs_find_again(const advfs5_view_t *fs, uint64_t addr)
{
	const uint8_t *data = NULL;
	size_t i;

	if (fs->nagain == 0)
		return NULL;
	/* If there are two, the first one that was made counts */
	for (i = *again_chain(fs, addr); i != 0; i = fs->again[i - 1U].next) {
		if (fs->again[i - 1U].addr == addr)
			data = fs->again[i - 1U].data;
	}
	return data;
}

int
advfs5_fs_raw(advfs5_view_t *fs, uint32_t vd, uint64_t blk, void *buf)
{
	const advfs5_jblk_t *b;
	const uint8_t *again;
	int rc;

	if (vd > ADVFS5_MAX_VD || fs->vol[vd] == NULL) {
		snprintf(fs->why, sizeof(fs->why), "volume %u is missing", vd);
		return ADVFS_E_NOENT;
	}
	if (blk >= fs->vol[vd]->nblk)
		return bad(fs, "volume %u has no block %" PRIu64, vd, blk);
	again = advfs5_fs_find_again(fs, advfs5_addr(vd, blk));
	if (again != NULL) {
		memcpy(buf, again, fs->blk_size);
		return ADVFS_E_OK;
	}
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

/* This good block was read, and it can be not for the first time */
static void
see_spares(advfs5_view_t *fs, uint64_t addr, void *buf)
{
	uint32_t i;

	if (fs->nspare == sizeof(fs->spare) / sizeof(fs->spare[0]) ||
	    !advfs5_blk_spares(buf, fs->blk_size, false))
		return;
	for (i = 0; i < fs->nspare; i++)
		if (fs->spare[i] == addr)
			return;
	fs->spare[fs->nspare++] = addr;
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
	see_spares(fs, addr, buf);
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
	map->whole = rc == ADVFS_E_OK;
	if (rc == ADVFS_E_OK && map->n != ADVFS_R64(root->count))
		return bad(fs, "its tree has %zu pieces, but should have %"
		    PRIu64, map->n, ADVFS_R64(root->count));
	return rc;
}

/* ------------------------------------------------------------------ */
/* The index of a folder                                              */
/* ------------------------------------------------------------------ */

void
advfs5_names_free(advfs5_names_t *ix)
{
	free(ix->e);
	free(ix->tree);
	memset(ix, 0, sizeof(*ix));
}

static bool
names_room(advfs5_names_t *ix, size_t n)
{
	size_t alloc;
	void *more;

	if (ix->ntree == ix->tree_alloc) {
		alloc = 2U * ix->tree_alloc + 16U;
		more = realloc(ix->tree, alloc * sizeof(*ix->tree));
		if (more == NULL)
			return false;
		ix->tree = more;
		ix->tree_alloc = alloc;
	}
	if (ix->alloc - ix->n < n) {
		alloc = 2U * ix->alloc + n;
		more = realloc(ix->e, alloc * sizeof(*ix->e));
		if (more == NULL)
			return false;
		ix->e = more;
		ix->alloc = alloc;
	}
	return true;
}

/* The part of the tree from this block on */
static int
names_load(advfs5_view_t *fs, advfs5_names_t *ix, uint64_t addr,
    const struct advfs5_blk_owner *owner, const struct advfs5_tree_want *w)
{
	uint8_t *buf = malloc(fs->blk_size);
	const advfs5_tree_t *t = (const void *)(buf + sizeof(advfs5_blk_t));
	const advfs5_extent_t *e = (const void *)(t + 1);
	struct advfs5_tree_want next = *w;
	enum advfs5_tree_state state;
	uint32_t i, n, at;
	uint64_t key;
	int rc;

	if (buf == NULL)
		return no_memory(fs);
	rc = advfs5_fs_meta(fs, addr, owner, buf);
	if (rc != ADVFS_E_OK)
		goto out;
	state = ADVFS_R16(t->type) != ADVFS5_TREE_NAMES ? ADVFS5_TREE_BAD_TYPE :
	    advfs5_tree_check(buf, fs->blk_size, &at);
	n = ADVFS_R32(t->count);
	/* A block above the leaves begins where its parent says */
	for (i = t->level != 0; state == ADVFS5_TREE_OK && i < n; i++) {
		key = ADVFS_R64(e[i].off);
		if (key < w->first || (key == w->first && t->level != 0) ||
		    key >= w->end)
			state = ADVFS5_TREE_BAD_PARENT;
	}
	if (state == ADVFS5_TREE_OK && t->level != w->level)
		state = ADVFS5_TREE_BAD_PARENT;
	if (state != ADVFS5_TREE_OK) {
		rc = bad(fs, "volume %u, block %" PRIu64 ": %s",
		    advfs5_addr_vd(addr), advfs5_addr_blk(addr),
		    advfs5_tree_strstate(state));
		goto out;
	}
	if (!names_room(ix, w->level == 0 ? n : 0)) {
		rc = no_memory(fs);
		goto out;
	}
	ix->tree[ix->ntree++] = addr;
	for (i = 0; i < n && w->level == 0; i++) {
		ix->e[ix->n].key = ADVFS_R64(e[i].off);
		ix->e[ix->n++].blk = ADVFS_R64(e[i].at);
	}
	next.level--;
	for (i = 0; i < n && w->level > 0 && rc == ADVFS_E_OK; i++) {
		next.first = i == 0 ? w->first : ADVFS_R64(e[i].off);
		next.end = i + 1U < n ? ADVFS_R64(e[i + 1U].off) : w->end;
		rc = names_load(fs, ix, ADVFS_R64(e[i].at), owner, &next);
	}
out:
	free(buf);
	return rc;
}

int
advfs5_fs_index(advfs5_view_t *fs, const advfs5_cell_t *c,
    const advfs5_root_t *root, advfs5_names_t *ix)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_TREE, .fileset = ADVFS_R64(c->fileset),
		.file = ADVFS_R64(c->file), .reuse = ADVFS_R32(c->reuse),
	};
	const struct advfs5_tree_want w = {
		.level = root->height - 1U, .end = UINT64_MAX,
	};

	memset(ix, 0, sizeof(*ix));
	return root->height == 0 ? ADVFS_E_OK : names_load(fs, ix,
	    ADVFS_R64(root->root), &owner, &w);
}

bool
advfs5_names_add(advfs5_names_t *l, const uint8_t seed[16],
    const advfs5_dirent_t *e, uint64_t blk)
{
	const uint8_t *name = (const uint8_t *)(e + 1);
	struct advfs5_name_at *more;

	if (name[0] == '.' && (e->name_len == 1 || (e->name_len == 2 &&
	    name[1] == '.')))
		return true;
	if (l->n == l->alloc) {
		more = realloc(l->e, (2U * l->n + 64U) * sizeof(*more));
		if (more == NULL)
			return false;
		l->e = more;
		l->alloc = 2U * l->n + 64U;
	}
	l->e[l->n].key = advfs5_index_key(advfs5_name_hash(seed, name,
	    e->name_len), 0);
	l->e[l->n++].blk = blk;
	return true;
}

static int
name_at_cmp(const void *pa, const void *pb)
{
	const struct advfs5_name_at *a = pa, *b = pb;

	if (a->key != b->key)
		return a->key < b->key ? -1 : 1;
	return a->blk < b->blk ? -1 : a->blk > b->blk;
}

void
advfs5_names_sort(advfs5_names_t *l)
{
	if (l->n > 0)
		qsort(l->e, l->n, sizeof(*l->e), name_at_cmp);
}

const char *
advfs5_names_differ(advfs5_names_t *ix, advfs5_names_t *l)
{
	const uint64_t mask = ADVFS5_INDEX_MAX_SAME;
	uint64_t pos = 0, last = 0;
	size_t i;

	for (i = 0; i < ix->n; i++) {
		pos = i > 0 && ix->e[i].key - (ix->e[i].key & mask) == last ?
		    pos + 1U : 0;
		if ((ix->e[i].key & mask) != pos)
			return "names with the same hash have a gap";
		ix->e[i].key -= pos;
		last = ix->e[i].key;
	}
	if (ix->n != l->n)
		return "it does not have as many names as the folder";
	advfs5_names_sort(ix);
	advfs5_names_sort(l);
	for (i = 0; i < ix->n; i++) {
		if (ix->e[i].key != l->e[i].key || ix->e[i].blk != l->e[i].blk)
			return "it does not lead to all names";
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Trees whose upper blocks are damaged                               */
/* ------------------------------------------------------------------ */

#define MAX_FIRST	16U	/* old and new first blocks of one tree */

struct remake {
	advfs5_view_t	*fs;
	struct advfs5_blk_owner owner;
	uint32_t	 max;		/* entries in a block */
	uint64_t	 first;		/* of the level below the damage */
	struct tree_walk walk;
};

static void
again_drop(advfs5_view_t *fs, size_t n)
{
	const struct advfs5_again *a;

	while (fs->nagain > n) {
		a = &fs->again[--fs->nagain];
		/* The newest one is the first of its chain */
		*again_chain(fs, a->addr) = a->next;
		free(a->data);
	}
}

/* Twice as much room for these blocks, and as many chains */
static bool
again_grow(advfs5_view_t *fs)
{
	const uint32_t bits = fs->again_bits == 0 ? 6U : fs->again_bits + 1U;
	struct advfs5_again *a = realloc(fs->again, sizeof(*a) << bits);
	size_t *hash, *chain, i;

	if (a == NULL)
		return false;
	fs->again = a;
	hash = calloc((size_t)1 << bits, sizeof(*hash));
	if (hash == NULL)
		return false;
	free(fs->again_hash);
	fs->again_hash = hash;
	fs->again_bits = bits;
	for (i = 0; i < fs->nagain; i++) {
		chain = again_chain(fs, a[i].addr);
		a[i].next = *chain;
		*chain = i + 1U;
	}
	return true;
}

/* The block is read from data now, which belongs to fs then */
bool
advfs5_fs_again(advfs5_view_t *fs, uint64_t addr, uint8_t *data)
{
	struct advfs5_again *a;
	size_t *chain;

	if ((fs->again_bits == 0 || fs->nagain >> fs->again_bits != 0) &&
	    !again_grow(fs)) {
		free(data);
		return false;
	}
	chain = again_chain(fs, addr);
	a = &fs->again[fs->nagain++];
	a->addr = addr;
	a->data = data;
	a->next = *chain;
	*chain = fs->nagain;
	return true;
}

/* A block of the tree at this level that begins with this key.  A right one has
 * right entries, but the blocks that they lead to can be wrong. */
static const advfs5_tree_t *
remake_read(struct remake *m, uint64_t addr, uint32_t level, uint64_t first,
    uint8_t *buf)
{
	const advfs5_tree_t *t = (const void *)(buf + sizeof(advfs5_blk_t));
	const advfs5_extent_t *e = (const void *)(t + 1);
	uint32_t i, n;

	if (!advfs5_addr_valid(addr) || advfs5_fs_meta(m->fs, addr, &m->owner,
	    buf) != ADVFS_E_OK)
		return NULL;
	n = ADVFS_R32(t->count);
	if (ADVFS_R16(t->type) != ADVFS5_TREE_EXTENTS ||
	    t->version != ADVFS5_TREE_VERSION || t->level != level || n == 0 ||
	    n > m->max || ADVFS_R64(t->first) != first ||
	    ADVFS_R64(e[0].off) != first || ADVFS_R64(t->end) <= first ||
	    (t->right != 0 && !advfs5_addr_valid(ADVFS_R64(t->right))))
		return NULL;
	for (i = 1; i < n; i++) {
		if (ADVFS_R64(e[i].off) <= ADVFS_R64(e[i - 1U].off) ||
		    ADVFS_R64(e[i].off) >= ADVFS_R64(t->end))
			return NULL;
	}
	return t;
}

/* Whether the blocks that the n entries lead to are those of this range.  If
 * so, *right gets what comes behind them. */
static bool
children_fit(struct remake *m, const struct tree_want *w,
    const advfs5_extent_t *e, uint32_t n, uint8_t *buf, uint64_t *right)
{
	const advfs5_tree_t *t;
	uint64_t next = m->walk.right[w->level - 1U], first = w->first;
	uint32_t i;

	for (i = 0; i < n; i++) {
		if (ADVFS_R64(e[i].off) != first ||
		    (next != ANY && next != ADVFS_R64(e[i].at)))
			return false;
		t = remake_read(m, ADVFS_R64(e[i].at), w->level - 1U, first,
		    buf);
		if (t == NULL)
			return false;
		first = ADVFS_R64(t->end);
		next = ADVFS_R64(t->right);
	}
	*right = next;
	return next == 0 ? w->end == UINT64_MAX : first == w->end;
}

/* Make the block at addr again from those below, which lead to each other */
static bool
remake_blk(struct remake *m, uint64_t addr, const struct tree_want *w,
    uint64_t right, uint8_t *buf)
{
	uint8_t *data = calloc(1, m->fs->blk_size);
	advfs5_tree_t *t = (void *)(data + sizeof(advfs5_blk_t));
	advfs5_extent_t *e = (void *)(t + 1);
	uint64_t next = m->walk.right[w->level - 1U], first = w->first;
	const advfs5_tree_t *b;
	uint32_t n = 0;

	if (data == NULL)
		return false;
	advfs5_blk_init(data, m->fs->blk_size, m->fs->vol[advfs5_addr_vd(
	    addr)]->h->meta_uuid, addr, &m->owner);
	if (next == ANY)
		next = m->first;
	do {
		b = n == m->max ? NULL : remake_read(m, next, w->level - 1U,
		    first, buf);
		if (b == NULL) {
			free(data);
			return false;
		}
		e[n].off = ADVFS_W64(first);
		e[n++].at = ADVFS_W64(next);
		first = ADVFS_R64(b->end);
		next = ADVFS_R64(b->right);
	} while (next != 0 && first != w->end);
	if (next == 0 ? w->end != UINT64_MAX : w->end == UINT64_MAX) {
		free(data);
		return false;
	}
	t->type = ADVFS_W16(ADVFS5_TREE_EXTENTS);
	t->version = ADVFS5_TREE_VERSION;
	t->level = (uint8_t)w->level;
	t->count = ADVFS_W32(n);
	t->first = ADVFS_W64(w->first);
	t->end = ADVFS_W64(w->end);
	t->right = ADVFS_W64(right);
	advfs5_blk_seal(data, m->fs->blk_size, 0);
	return advfs5_fs_again(m->fs, addr, data);
}

static bool remake_tree(struct remake *m, uint64_t addr,
    const struct tree_want *w, uint64_t right);

/* The blocks below this one, which is in buf.  There is space for one more
 * behind it. */
static bool
remake_below(struct remake *m, const struct tree_want *w, uint64_t right,
    uint8_t *buf)
{
	const advfs5_tree_t *t = (const void *)(buf + sizeof(advfs5_blk_t));
	const advfs5_extent_t *e = (const void *)(t + 1);
	const uint32_t n = ADVFS_R32(t->count);
	uint8_t *low = buf + m->fs->blk_size;
	struct tree_want next = *w;
	uint64_t behind = 0;
	uint32_t i;

	m->walk.right[w->level] = right;
	if (w->level == 1U)
		return children_fit(m, w, e, n, low, &m->walk.right[0]);
	/* The neighbour of the last one is below the neighbour */
	if (right != 0) {
		t = remake_read(m, right, w->level, w->end, low);
		if (t == NULL)
			return false;
		behind = ADVFS_R64(((const advfs5_extent_t *)(const void *)(
		    t + 1))->at);
	}
	next.level--;
	for (i = 0; i < n; i++) {
		next.first = ADVFS_R64(e[i].off);
		next.end = i + 1U < n ? ADVFS_R64(e[i + 1U].off) : w->end;
		if (!remake_tree(m, ADVFS_R64(e[i].at), &next, i + 1U < n ?
		    ADVFS_R64(e[i + 1U].at) : behind))
			return false;
	}
	return true;
}

/* The part of the tree from this block on, whose right neighbour is known.  The
 * block can be an old one, so it is also made again if it is good, but does not
 * lead to all below it. */
static bool
remake_tree(struct remake *m, uint64_t addr, const struct tree_want *w,
    uint64_t right)
{
	const size_t was = m->fs->nagain;
	const struct tree_walk walk = m->walk;
	const advfs5_tree_t *t;
	uint8_t *buf;
	bool ok;

	if (!advfs5_addr_valid(addr) || m->fs->vol[advfs5_addr_vd(addr)] ==
	    NULL)
		return false;
	buf = malloc(2U * (size_t)m->fs->blk_size);
	if (buf == NULL)
		return false;
	t = remake_read(m, addr, w->level, w->first, buf);
	ok = t != NULL && ADVFS_R64(t->end) == w->end &&
	    ADVFS_R64(t->right) == right && remake_below(m, w, right, buf);
	if (!ok) {
		again_drop(m->fs, was);
		m->walk = walk;
		ok = remake_blk(m, addr, w, right, buf) && remake_read(m, addr,
		    w->level, w->first, buf) != NULL &&
		    remake_below(m, w, right, buf);
	}
	free(buf);
	return ok;
}

/* The same with only one of the first ones */
static bool
remake_with(advfs5_view_t *fs, const advfs5_cell_t *c,
    const advfs5_root_t *root, uint64_t first)
{
	struct tree_want w = { .level = root->height - 1U, .end = UINT64_MAX };
	struct remake m = { .fs = fs, .first = first };
	advfs5_map_t map;
	uint32_t i;
	bool ok;

	w.owner.magic = ADVFS5_BLK_TREE;
	w.owner.fileset = ADVFS_R64(c->fileset);
	w.owner.file = ADVFS_R64(c->file);
	w.owner.reuse = ADVFS_R32(c->reuse);
	m.owner = w.owner;
	m.max = advfs5_tree_max(fs->blk_size);
	for (i = 0; i < ADVFS5_TREE_MAX_HEIGHT; i++)
		m.walk.right[i] = ANY;
	if (!remake_tree(&m, ADVFS_R64(root->root), &w, 0))
		return false;
	/* That has another look at everything, and counts the pieces */
	ok = advfs5_fs_map(fs, c, &map) == ADVFS_E_OK;
	advfs5_map_free(&map);
	return ok;
}

bool
advfs5_fs_tree_again(advfs5_view_t *fs, const advfs5_cell_t *c,
    const uint64_t *first, size_t nfirst)
{
	const advfs5_root_t *root = advfs5_cellrec_find(c, ADVFS5_CR_ROOT);
	const size_t was = fs->nagain;
	uint32_t found = 0;
	uint64_t good = 0;
	size_t i;

	if (root == NULL || root->height < 2U ||
	    root->height > ADVFS5_TREE_MAX_HEIGHT)
		return false;
	/* Only at the start of the file nothing else leads there */
	if (remake_with(fs, c, root, 0))
		return true;
	again_drop(fs, was);
	/* Each of them has a look at the whole tree */
	for (i = 0; i < nfirst && nfirst <= MAX_FIRST && found < 2U; i++) {
		if (remake_with(fs, c, root, first[i])) {
			good = first[i];
			found++;
		}
		again_drop(fs, was);
	}
	return found == 1U && remake_with(fs, c, root, good);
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

/* A block of cells that a look at a whole volume found */
struct found {
	uint64_t	pos;
	uint64_t	blk;
	uint64_t	seq;
};

/* By their place in the cell file, and the latest one of a place first */
static int
found_cmp(const void *a, const void *b)
{
	const struct found *x = a, *y = b;

	if (x->pos != y->pos)
		return x->pos < y->pos ? -1 : 1;
	if (x->seq != y->seq)
		return x->seq > y->seq ? -1 : 1;
	return x->blk < y->blk ? -1 : x->blk > y->blk;
}

static int
found_add(advfs5_view_t *fs, struct found **f, size_t *n, size_t *alloc,
    uint64_t blk, const advfs5_blk_t *h)
{
	const size_t want = *alloc != 0 ? *alloc * 2U : 256U;
	struct found *more;

	if (*n == *alloc) {
		more = realloc(*f, want * sizeof(**f));
		if (more == NULL)
			return no_memory(fs);
		*f = more;
		*alloc = want;
	}
	(*f)[*n].pos = ADVFS_R64(h->pos);
	(*f)[*n].blk = blk;
	(*f)[*n].seq = ADVFS_R64(h->seq);
	(*n)++;
	return ADVFS_E_OK;
}

/* Append a piece, or a gap with volume 0 */
static int
found_put(advfs5_view_t *fs, advfs5_map_t *map, uint32_t vd, uint64_t blk,
    uint64_t len)
{
	struct advfs5_extent *x = map->n > 0 ? &map->x[map->n - 1U] : NULL;
	const size_t want = map->alloc != 0 ? map->alloc * 2U : 64U;

	if (x != NULL && vd != 0 && x->vd == vd && x->blk + x->len == blk) {
		x->len += len;
		map->end += len;
		return ADVFS_E_OK;
	}
	if (map->n == map->alloc) {
		x = realloc(map->x, want * sizeof(*x));
		if (x == NULL)
			return no_memory(fs);
		map->x = x;
		map->alloc = want;
	}
	x = &map->x[map->n++];
	memset(x, 0, sizeof(*x));
	x->off = map->end;
	x->len = len;
	x->blk = blk;
	x->vd = vd;
	map->end += len;
	return ADVFS_E_OK;
}

int
advfs5_fs_find_cells(advfs5_view_t *fs, uint32_t vd, uint64_t *cnt,
    uint64_t *nbad)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_CELLS,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_CELLS),
	};
	advfs5_map_t map;
	struct found *f = NULL;
	size_t n = 0, alloc = 0, i;
	uint64_t blk, end;
	uint8_t *buf;
	int rc = ADVFS_E_OK;

	*cnt = *nbad = 0;
	if (vd > ADVFS5_MAX_VD || fs->vol[vd] == NULL) {
		snprintf(fs->why, sizeof(fs->why), "volume %u is missing", vd);
		return ADVFS_E_NOENT;
	}
	end = advfs5_vol_blks(fs->vol[vd]);
	memset(&map, 0, sizeof(map));
	buf = malloc(fs->blk_size);
	if (buf == NULL)
		return no_memory(fs);
	for (blk = 0; rc == ADVFS_E_OK && blk < end; blk++) {
		const advfs5_blk_t *h = (const void *)buf;
		struct advfs5_blk_owner own = owner;

		if (advfs5_fs_raw(fs, vd, blk, buf) != ADVFS_E_OK) {
			(*nbad)++;
			continue;
		}
		if (ADVFS_R32(h->magic) != ADVFS5_BLK_CELLS)
			continue;
		/* The place is what is looked for.  A cell file has no more
		 * blocks than its volume. */
		own.pos = ADVFS_R64(h->pos);
		if (own.pos < end &&
		    advfs5_blk_check(buf, fs->blk_size,
		    fs->vol[vd]->h->meta_uuid, advfs5_addr(vd, blk), &own) ==
		    ADVFS5_BLK_OK)
			rc = found_add(fs, &f, &n, &alloc, blk, h);
	}
	free(buf);
	if (n > 0)
		qsort(f, n, sizeof(*f), found_cmp);
	for (i = 0; rc == ADVFS_E_OK && i < n; i++) {
		if (i > 0 && f[i].pos == f[i - 1U].pos)
			continue;
		if (f[i].pos > map.end)
			rc = found_put(fs, &map, 0, 0, f[i].pos - map.end);
		if (rc == ADVFS_E_OK)
			rc = found_put(fs, &map, vd, f[i].blk, 1);
		(*cnt)++;
	}
	free(f);
	if (rc != ADVFS_E_OK) {
		advfs5_map_free(&map);
		return rc;
	}
	advfs5_map_free(&fs->cells[vd]);
	fs->cells[vd] = map;
	advfs5_fs_changed(fs);
	return ADVFS_E_OK;
}

void
advfs5_fs_close(advfs5_view_t *fs)
{
	uint32_t i;

	for (i = 0; i <= ADVFS5_MAX_VD; i++)
		advfs5_map_free(&fs->cells[i]);
	advfs5_fs_changed(fs);
	again_drop(fs, 0);
	free(fs->again);
	fs->again = NULL;
	free(fs->again_hash);
	fs->again_hash = NULL;
	fs->again_bits = 0;
	advfs5_jrnl_free(&fs->jrnl);
}

/* ------------------------------------------------------------------ */
/* The table of volumes                                               */
/* ------------------------------------------------------------------ */

int
advfs5_fs_table(advfs5_view_t *fs, advfs5_vol_t tab[ADVFS5_MAX_VD + 1])
{
	struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FS),
	};
	uint64_t addr = advfs5_cell_addr(1, ADVFS5_FIXED_BLK, ADVFS5_FIXED_FS);
	const advfs5_vols_t *t;
	const advfs5_vol_t *e;
	const advfs5_fs_t *f;
	advfs5_cell_t c;
	uint32_t i, n = 0, all = 0;
	int rc;

	memset(tab, 0, (ADVFS5_MAX_VD + 1U) * sizeof(*tab));
	for (; addr != 0; addr = ADVFS_R64(c.next), owner.place++) {
		if (owner.place > ADVFS5_MAX_VD || advfs5_addr_vd(addr) != 1)
			return bad(fs, "the table of volumes never ends");
		rc = advfs5_fs_cell(fs, addr, &owner, &c);
		if (rc != ADVFS_E_OK)
			return rc;
		if (advfs5_cell_access(&c) != ADVFS5_READ_WRITE)
			return bad(fs, "the table of volumes has something "
			    "that is not known here");
		f = advfs5_cellrec_find(&c, ADVFS5_CR_FS);
		if (f != NULL)
			all = ADVFS_R16(f->nr_vols);
		t = advfs5_cellrec_find(&c, ADVFS5_CR_VOLS);
		e = (const void *)(t + 1);
		/* The check of the cell has seen that the numbers are right */
		for (i = 0; t != NULL && i < ADVFS_R16(t->count); i++, n++)
			tab[ADVFS_R16(e[i].vd_index)] = e[i];
	}
	return n == all ? ADVFS_E_OK : bad(fs, "the table of volumes has %u "
	    "volumes, and not %u", n, all);
}

int
advfs5_fs_pick(advfs5_dev_t *v, uint32_t *n, FILE *out)
{
	advfs5_vol_t tab[ADVFS5_MAX_VD + 1];
	const advfs5_vol_t *e;
	advfs5_view_t *fs;
	uint32_t i, one = *n;
	bool adding;
	int rc;

	for (i = 0; i < *n; i++) {
		if (v[i].h == NULL || v[i].vd != 1)
			continue;
		/* Volume 1 is never removed */
		if (one != *n)
			return ADVFS_E_OK;
		one = i;
	}
	if (*n < 2 || one == *n)
		return ADVFS_E_OK;
	fs = malloc(sizeof(*fs));
	if (fs == NULL)
		return ADVFS_E_NOMEM;
	rc = advfs5_fs_open(fs, &v[one], 1);
	if (rc == ADVFS_E_OK) {
		/* What is only in a damaged log is not known */
		if (fs->jrnl.state != ADVFS5_LOG_OK ||
		    fs->jrnl.replay != ADVFS5_LOG_OK ||
		    fs->jrnl.cut != ADVFS5_LOG_OK)
			rc = ADVFS_E_CORRUPT;
		else
			rc = advfs5_fs_table(fs, tab);
		advfs5_fs_close(fs);
	}
	free(fs);
	if (rc != ADVFS_E_OK)
		return rc == ADVFS_E_NOMEM ? rc : ADVFS_E_OK;
	for (i = 0; i < *n;) {
		if (i == one || v[i].h == NULL || memcmp(v[i].h->meta_uuid,
		    v[one].h->meta_uuid, sizeof(v[i].h->meta_uuid)) != 0) {
			i++;
			continue;
		}
		e = &tab[v[i].vd];
		adding = e->member == v[i].h->member &&
		    ADVFS_R16(e->state) == ADVFS5_VOL_ADDING;
		if (e->vd_index != 0 && e->member == v[i].h->member &&
		    !adding) {
			i++;
			continue;
		}
		fprintf(out, "%s: it is not used.  As volume %u with member "
		    "number %" PRIu64 " it %s.\n", v[i].path, v[i].vd,
		    ADVFS_R64(v[i].h->member), adding ? "was being added to "
		    "the filesystem when that was interrupted, and has nothing "
		    "yet" : "does not belong to the filesystem any more");
		--*n;
		if (one == *n)
			one = i;
		advfs5_vol_swap(&v[i], &v[*n]);
	}
	return ADVFS_E_OK;
}
