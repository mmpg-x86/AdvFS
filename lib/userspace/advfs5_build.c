/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_build.c -- lay out a filesystem of version 5 in free blocks.
 * See advfs5_build.h.
 */

#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs5_build.h"
#include "advfs5_cell.h"
#include "advfs5_crc.h"
#include "advfs5_folder.h"
#include "advfs5_index.h"
#include "advfs5_space.h"
#include "advfs5_tree.h"

/* More room for cells is taken at a time, so that their file has few pieces */
#define ROOM_MIN	16U
#define ROOM_MAX	8192U

/* Blocks held back for metadata: a 20th of the volume, but not above */
#define RESERVE_PART	20U
#define RESERVE_MAX	(64ULL << 20)

#define REUSE		1U	/* of the fileset */

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

static bool
get_bit(const uint8_t *bits, uint64_t n)
{
	return bits[n / 8U] >> n % 8U & 1U;
}

static void
set_bits(uint8_t *bits, uint64_t n, uint64_t cnt)
{
	for (; cnt > 0 && n % 8U != 0; n++, cnt--)
		bits[n / 8U] |= (uint8_t)(1U << n % 8U);
	memset(bits + n / 8U, 0xff, (size_t)(cnt / 8U));
	for (n += cnt / 8U * 8U, cnt %= 8U; cnt > 0; n++, cnt--)
		bits[n / 8U] |= (uint8_t)(1U << n % 8U);
}

static void
clear_bit(uint8_t *bits, uint64_t n)
{
	bits[n / 8U] &= (uint8_t)~(1U << n % 8U);
}

static bool
is_free(const advfs5_build_t *b, uint64_t blk)
{
	return !get_bit(b->taken, blk) && !get_bit(b->used, blk);
}

/* The first free block from blk on, or nblk */
static uint64_t
next_free(const advfs5_build_t *b, uint64_t blk)
{
	while (blk < b->nblk) {
		if (blk % 8U == 0 &&
		    (b->taken[blk / 8U] | b->used[blk / 8U]) == 0xff)
			blk += 8U;
		else if (is_free(b, blk))
			return blk;
		else
			blk++;
	}
	return b->nblk;
}

/* How many are free from blk on, but not more than max */
static uint64_t
run_len(const advfs5_build_t *b, uint64_t blk, uint64_t max)
{
	uint64_t n = 0;

	while (n < max && blk + n < b->nblk) {
		if ((blk + n) % 8U == 0 && max - n >= 8U &&
		    b->nblk - (blk + n) >= 8U &&
		    (b->taken[(blk + n) / 8U] | b->used[(blk + n) / 8U]) == 0)
			n += 8U;
		else if (is_free(b, blk + n))
			n++;
		else
			break;
	}
	return n;
}

static void
make(advfs5_build_t *b, uint64_t blk, uint64_t cnt)
{
	set_bits(b->used, blk, cnt);
	set_bits(b->made, blk, cnt);
	b->nmade += cnt;
}

/* A block for something new.  Without a free one it gets a number behind the end,
 * so that all that is needed can be counted. */
static uint64_t
new_blk(advfs5_build_t *b)
{
	uint64_t blk;

	b->next = next_free(b, b->next);
	if (b->next < b->nblk) {
		blk = b->next++;
		make(b, blk, 1);
		return blk;
	}
	if (b->nroom > 0)
		return b->room + --b->nroom;
	b->nmade++;
	return b->nblk + b->over++;
}

/* A block for more cells */
static uint64_t
cell_blk(advfs5_build_t *b)
{
	uint64_t want = b->cells.end / 8U;

	if (b->nroom == 0) {
		want = want < ROOM_MIN ? ROOM_MIN : want > ROOM_MAX ? ROOM_MAX :
		    want;
		b->next = next_free(b, b->next);
		if (b->next == b->nblk)
			return new_blk(b);
		b->room = b->next;
		b->nroom = run_len(b, b->room, want);
		make(b, b->room, b->nroom);
		b->next += b->nroom;
	}
	b->nroom--;
	return b->room++;
}

/* What cells did not need is free again */
static void
free_room(advfs5_build_t *b)
{
	if (b->nroom > 0 && b->room < b->next)
		b->next = b->room;
	for (; b->nroom > 0; b->nroom--, b->room++, b->nmade--) {
		clear_bit(b->used, b->room);
		clear_bit(b->made, b->room);
	}
}

void
advfs5_build_take(advfs5_build_t *b, uint64_t blk, uint64_t cnt)
{
	if (blk > b->nblk || cnt > b->nblk - blk)
		b->rc = b->rc != ADVFS_E_OK ? b->rc : ADVFS_E_CORRUPT;
	else
		set_bits(b->taken, blk, cnt);
}

void
advfs5_build_keep(advfs5_build_t *b, uint64_t blk, uint64_t cnt)
{
	uint64_t i;

	if (blk > b->nblk || cnt > b->nblk - blk) {
		b->rc = b->rc != ADVFS_E_OK ? b->rc : ADVFS_E_CORRUPT;
		return;
	}
	/* One that has something new, or that another file has */
	for (i = blk; i < blk + cnt; i++)
		if (get_bit(b->used, i) || !get_bit(b->taken, i))
			b->rc = b->rc != ADVFS_E_OK ? b->rc : ADVFS_E_CORRUPT;
	set_bits(b->used, blk, cnt);
}

uint64_t
advfs5_build_nfree(const advfs5_build_t *b)
{
	uint64_t n = 0, blk, len;

	for (blk = 0; (blk = next_free(b, blk)) < b->nblk; blk += len) {
		len = run_len(b, blk, b->nblk);
		n += len;
	}
	return n;
}

static void
put(advfs5_build_t *b, uint64_t blk, const void *buf)
{
	if (b->put != NULL && b->rc == ADVFS_E_OK)
		b->rc = blk < b->nblk ? b->put(b->ctx, blk, buf) :
		    ADVFS_E_SIZE_OVERFLOW;
}

void
advfs5_build_put(advfs5_build_t *b, uint64_t blk, void *buf)
{
	if (b->put == NULL)
		return;
	/* No segment of the log has it */
	advfs5_blk_seal(buf, b->size, 0);
	put(b, blk, buf);
}

static uint8_t *
begin(const advfs5_build_t *b, uint64_t blk,
    const struct advfs5_blk_owner *owner, void *buf)
{
	advfs5_blk_init(buf, b->size, b->h.meta_uuid, advfs5_addr(1, blk),
	    owner);
	return (uint8_t *)buf + sizeof(advfs5_blk_t);
}

static bool
nomem(advfs5_build_t *b)
{
	if (b->rc == ADVFS_E_OK)
		b->rc = ADVFS_E_NOMEM;
	return false;
}

/* ------------------------------------------------------------------ */
/* Pieces                                                             */
/* ------------------------------------------------------------------ */

static bool
add_entry(advfs5_list_t *l, uint64_t off, uint64_t at)
{
	advfs5_extent_t *e;

	if (l->n == l->alloc) {
		e = realloc(l->e, (2U * l->n + 8U) * sizeof(*e));
		if (e == NULL)
			return false;
		l->e = e;
		l->alloc = 2U * l->n + 8U;
	}
	l->e[l->n].off = ADVFS_W64(off);
	l->e[l->n++].at = ADVFS_W64(at);
	return true;
}

bool
advfs5_list_add(advfs5_list_t *l, uint64_t off, uint64_t len, uint64_t blk,
    bool unwritten)
{
	const uint64_t at = advfs5_addr(1, blk) | (unwritten ?
	    (uint64_t)ADVFS5_EXT_UNWRITTEN : 0);
	const advfs5_extent_t *last = l->n > 0 ? &l->e[l->n - 1U] : NULL;

	if (off > l->end) {
		if (!add_entry(l, l->end, (uint64_t)ADVFS5_EXT_HOLE))
			return false;
		last = NULL;
	}
	/* It can go on from the last one */
	if ((last == NULL || (ADVFS_R64(last->at) & ADVFS5_EXT_HOLE) != 0 ||
	    ADVFS_R64(last->at) + (off - ADVFS_R64(last->off)) != at) &&
	    !add_entry(l, off, at))
		return false;
	l->end = off + len;
	l->blks += len;
	return true;
}

void
advfs5_list_free(advfs5_list_t *l)
{
	free(l->e);
	memset(l, 0, sizeof(*l));
}

uint64_t
advfs5_build_blk(advfs5_build_t *b, advfs5_list_t *l, uint64_t pos,
    const struct advfs5_blk_owner *owner, void *buf)
{
	const uint64_t blk = new_blk(b);

	if (!advfs5_list_add(l, pos, 1, blk, false))
		(void)nomem(b);
	(void)begin(b, blk, owner, buf);
	return blk;
}

/* The block of the volume that has block pos, which is not in a hole */
static uint64_t
list_blk(const advfs5_list_t *l, uint64_t pos)
{
	size_t lo = 0, hi = l->n, mid;

	while (hi - lo > 1U) {
		mid = lo + (hi - lo) / 2U;
		if (ADVFS_R64(l->e[mid].off) <= pos)
			lo = mid;
		else
			hi = mid;
	}
	return advfs5_addr_blk(ADVFS_R64(l->e[lo].at) & ADVFS5_EXT_ADDR) +
	    (pos - ADVFS_R64(l->e[lo].off));
}

/* ------------------------------------------------------------------ */
/* Trees                                                              */
/* ------------------------------------------------------------------ */

/* A tree that gets its entries in their order.  Each level has one block that is
 * not complete. */
struct tree {
	advfs5_build_t	*b;
	struct advfs5_blk_owner owner;
	uint32_t	 type;		/* ADVFS5_TREE_ */
	uint32_t	 max;		/* entries of a leaf */
	uint32_t	 height;
	uint64_t	 nblk;
	struct {
		uint8_t		*buf;
		uint64_t	 blk;
		uint32_t	 n;
	}		 l[ADVFS5_TREE_MAX_HEIGHT];
};

static advfs5_tree_t *
tree_head(uint8_t *buf)
{
	return (void *)(buf + sizeof(advfs5_blk_t));
}

static advfs5_extent_t *
tree_entry(uint8_t *buf)
{
	return (void *)(tree_head(buf) + 1);
}

static uint64_t
tree_blk(struct tree *t)
{
	const uint64_t blk = new_blk(t->b);

	if (blk < t->b->nblk)
		t->b->trees[blk / advfs5_group_blks(t->b->size)] = 1;
	t->nblk++;
	return blk;
}

static void
tree_begin(struct tree *t, uint32_t level, uint64_t blk, uint64_t key)
{
	advfs5_tree_t *h;

	(void)begin(t->b, blk, &t->owner, t->l[level].buf);
	h = tree_head(t->l[level].buf);
	h->type = ADVFS_W16((uint16_t)t->type);
	h->version = ADVFS5_TREE_VERSION;
	h->level = (uint8_t)level;
	/* A block of an index does not know which keys belong to it */
	if (t->type == ADVFS5_TREE_EXTENTS)
		h->first = ADVFS_W64(key);
	t->l[level].blk = blk;
	t->l[level].n = 0;
}

/* The block of this level is complete.  right is its neighbour, or 0. */
static void
tree_put(struct tree *t, uint32_t level, uint64_t end, uint64_t right)
{
	advfs5_tree_t *h = tree_head(t->l[level].buf);

	h->count = ADVFS_W32(t->l[level].n);
	if (t->type == ADVFS5_TREE_EXTENTS) {
		h->end = ADVFS_W64(end);
		h->right = ADVFS_W64(right);
	}
	advfs5_build_put(t->b, t->l[level].blk, t->l[level].buf);
}

static void
tree_add(struct tree *t, uint32_t level, uint64_t key, uint64_t at)
{
	const uint32_t top = t->type == ADVFS5_TREE_EXTENTS ?
	    ADVFS5_TREE_MAX_HEIGHT : ADVFS5_INDEX_MAX_HEIGHT;
	advfs5_extent_t *e;
	uint64_t new, old;

	if (t->b->rc != ADVFS_E_OK)
		return;
	if (level == top) {
		t->b->rc = ADVFS_E_SIZE_OVERFLOW;
		return;
	}
	if (t->l[level].buf == NULL) {
		t->l[level].buf = malloc(t->b->size);
		if (t->l[level].buf == NULL) {
			(void)nomem(t->b);
			return;
		}
		t->height = level + 1U;
		tree_begin(t, level, tree_blk(t), key);
	} else if (t->l[level].n == (level == 0 ? t->max :
	    advfs5_tree_max(t->b->size))) {
		e = tree_entry(t->l[level].buf);
		old = ADVFS_R64(e[0].off);
		new = tree_blk(t);
		tree_put(t, level, key, advfs5_addr(1, new));
		if (level + 1U < top && t->l[level + 1U].buf == NULL)
			tree_add(t, level + 1U, old,
			    advfs5_addr(1, t->l[level].blk));
		tree_begin(t, level, new, key);
		tree_add(t, level + 1U, key, advfs5_addr(1, new));
	}
	e = tree_entry(t->l[level].buf) + t->l[level].n;
	/* Above the leaves of an index the first one stands for all */
	if (t->type == ADVFS5_TREE_NAMES && level > 0 && t->l[level].n == 0)
		key = 0;
	e->off = ADVFS_W64(key);
	e->at = ADVFS_W64(at);
	t->l[level].n++;
}

static void
tree_end(struct tree *t, uint64_t end, uint64_t count, advfs5_root_t *r)
{
	uint32_t i;

	memset(r, 0, sizeof(*r));
	r->type = (uint8_t)t->type;
	if (t->type == ADVFS5_TREE_NAMES)
		r->hash = ADVFS5_HASH_SIPHASH_2_4;
	for (i = 0; i < t->height; i++) {
		if (t->b->rc == ADVFS_E_OK)
			tree_put(t, i, i == 0 ? end : ~0ULL, 0);
		free(t->l[i].buf);
	}
	if (t->height == 0)
		return;
	r->root = ADVFS_W64(advfs5_addr(1, t->l[t->height - 1U].blk));
	r->height = (uint8_t)t->height;
	r->count = ADVFS_W64(count);
}

/* ------------------------------------------------------------------ */
/* Cells                                                              */
/* ------------------------------------------------------------------ */

static struct advfs5_blk_owner
cells_owner(uint64_t pos)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_CELLS, .pos = pos,
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_CELLS),
	};

	return owner;
}

static uint64_t
cell_file_blk(advfs5_build_t *b)
{
	const uint64_t blk = cell_blk(b);

	if (!advfs5_list_add(&b->cells, b->cells.end, 1, blk, false))
		(void)nomem(b);
	return blk;
}

static void
put_cells(advfs5_build_t *b)
{
	if (b->rc == ADVFS_E_OK)
		advfs5_build_put(b, list_blk(&b->cells, b->cpos), b->cell_buf);
}

/* Where the next cell goes, and with skip the one after it */
static uint64_t
cell_addr(const advfs5_build_t *b, bool skip)
{
	uint64_t pos = b->cpos;
	uint32_t i = b->cidx + (skip ? 1U : 0);

	if (i == advfs5_cells_per_blk(b->size)) {
		i = 0;
		pos++;
		if (advfs5_is_map(b->size, pos))
			pos++;
	}
	return advfs5_cell_addr(1, pos, i);
}

static void
put_cell(advfs5_build_t *b, const advfs5_cell_t *c)
{
	struct advfs5_blk_owner owner;
	uint8_t *p = b->cell_buf + sizeof(advfs5_blk_t);

	if (b->rc != ADVFS_E_OK)
		return;
	if (b->cidx == 0) {
		/* The maps are written at the end */
		while (b->cells.end <= b->cpos && b->rc == ADVFS_E_OK)
			(void)cell_file_blk(b);
		if (b->rc != ADVFS_E_OK)
			return;
		owner = cells_owner(b->cpos);
		(void)begin(b, list_blk(&b->cells, b->cpos), &owner,
		    b->cell_buf);
	}
	memcpy(p + b->cidx * sizeof(*c), c, sizeof(*c));
	if (++b->cidx < advfs5_cells_per_blk(b->size))
		return;
	put_cells(b);
	b->cidx = 0;
	b->cpos++;
	if (advfs5_is_map(b->size, b->cpos))
		b->cpos++;
}

/* The cells of a file while they are filled */
struct chain {
	advfs5_build_t	*b;
	struct advfs5_cell_owner owner;
	advfs5_cell_t	 c;
};

static void
next_cell(struct chain *ch)
{
	ch->c.next = ADVFS_W64(cell_addr(ch->b, true));
	put_cell(ch->b, &ch->c);
	ch->owner.place++;
	advfs5_cell_init(&ch->c, &ch->owner);
}

static void *
add_rec(struct chain *ch, uint32_t type, size_t len)
{
	void *p = advfs5_cellrec_add(&ch->c, type, (uint32_t)len);
	static uint8_t none[ADVFS5_CELL_ROOM];

	if (p != NULL)
		return p;
	/* All that is added is smaller than the room that was seen */
	if (ch->b->rc == ADVFS_E_OK)
		ch->b->rc = ADVFS_E_CORRUPT;
	return none;
}

/* The blocks of the file in its first cell.  Returns those of a tree. */
static uint64_t
add_list(struct chain *ch, const advfs5_list_t *l)
{
	const size_t len = (l->n + 1U) * sizeof(advfs5_extent_t);
	struct tree t;
	advfs5_extent_t *e;
	size_t i;

	if (l->n == 0)
		return 0;
	if (len <= advfs5_cell_room(&ch->c)) {
		e = add_rec(ch, ADVFS5_CR_EXTENTS, len);
		memcpy(e, l->e, l->n * sizeof(*e));
		e[l->n].off = ADVFS_W64(l->end);
		return 0;
	}
	memset(&t, 0, sizeof(t));
	t.b = ch->b;
	t.owner.magic = ADVFS5_BLK_TREE;
	t.owner.fileset = ch->owner.fileset;
	t.owner.file = ch->owner.file;
	t.owner.reuse = ch->owner.reuse;
	t.type = ADVFS5_TREE_EXTENTS;
	t.max = advfs5_tree_max(ch->b->size);
	for (i = 0; i < l->n; i++)
		tree_add(&t, 0, ADVFS_R64(l->e[i].off), ADVFS_R64(l->e[i].at));
	tree_end(&t, l->end, l->n, add_rec(ch, ADVFS5_CR_ROOT,
	    sizeof(advfs5_root_t)));
	return t.nblk;
}

static void
add_target(struct chain *ch, const uint8_t *target, uint32_t len)
{
	const uint32_t head = (uint32_t)sizeof(advfs5_part_t);
	advfs5_part_t *p;
	uint32_t off, n;

	for (off = 0; off < len; off += n) {
		if (advfs5_cell_room(&ch->c) < head + 8U)
			next_cell(ch);
		n = advfs5_cell_room(&ch->c) - head;
		n = n < len - off ? n : len - off;
		p = add_rec(ch, ADVFS5_CR_DATA, head + n);
		p->off = ADVFS_W32(off);
		memcpy(p + 1, target + off, n);
	}
}

/* Returns the blocks of its value */
static uint64_t
add_attr(struct chain *ch, const struct advfs5_build_attr *a)
{
	const uint32_t head = (uint32_t)sizeof(advfs5_attr_t) +
	    ((a->name_len + 7U) & ~7U);
	const bool blks = a->len > ch->b->size / 4U || a->len > ADVFS5_DATA_MAX;
	const uint32_t len = blks ? 2U * (uint32_t)sizeof(advfs5_extent_t) :
	    a->len;
	advfs5_part_t *p;
	advfs5_extent_t *e;
	advfs5_attr_t *h;
	uint32_t n, off;
	uint64_t blk;

	if (a->len > ch->b->size) {
		if (ch->b->rc == ADVFS_E_OK)
			ch->b->rc = ADVFS_E_SIZE_OVERFLOW;
		return 0;
	}
	/* A list is not divided, and a part of a value has 8 bytes at least */
	n = blks || len < 8U ? len : 8U;
	if (advfs5_cell_room(&ch->c) < head + n)
		next_cell(ch);
	n = advfs5_cell_room(&ch->c) - head;
	n = n < len ? n : len;
	h = add_rec(ch, ADVFS5_CR_ATTR, head + n);
	h->space = a->space;
	h->name_len = a->name_len;
	h->value_len = ADVFS_W32(a->len);
	h->crc32c = ADVFS_W32(advfs5_crc32c(a->value, a->len));
	memcpy(h + 1, a->name, a->name_len);
	if (blks) {
		h->flags = ADVFS_W16((uint16_t)ADVFS5_ATTR_BLKS);
		blk = new_blk(ch->b);
		e = (void *)((uint8_t *)h + head);
		e[0].at = ADVFS_W64(advfs5_addr(1, blk));
		e[1].off = ADVFS_W64(1ULL);
		memset(ch->b->buf, 0, ch->b->size);
		memcpy(ch->b->buf, a->value, a->len);
		put(ch->b, blk, ch->b->buf);
		return 1;
	}
	if (n > 0)
		memcpy((uint8_t *)h + head, a->value, n);
	for (off = n; off < len; off += n) {
		next_cell(ch);
		n = advfs5_cell_room(&ch->c) - (uint32_t)sizeof(*p);
		n = n < len - off ? n : len - off;
		p = add_rec(ch, ADVFS5_CR_ATTR_MORE, sizeof(*p) + n);
		p->off = ADVFS_W32(off);
		memcpy(p + 1, (const uint8_t *)a->value + off, n);
	}
	return 0;
}

int
advfs5_build_file(advfs5_build_t *b, advfs5_new_file_t *f)
{
	struct chain ch = {
		.b = b, .owner = {
			.fileset = f->fileset, .file = f->num,
			.reuse = f->reuse,
		},
	};
	uint64_t blks = ADVFS_R64(f->rec.blks) + f->list.blks;
	advfs5_file_t *rec;
	uint8_t *p;
	size_t i;

	if (b->rc != ADVFS_E_OK)
		return b->rc;
	/* Its first cell is written when all of its blocks are known */
	f->cell = cell_addr(b, false);
	advfs5_cell_init(&ch.c, &ch.owner);
	rec = add_rec(&ch, ADVFS5_CR_FILE, sizeof(*rec));
	if (f->fset != NULL)
		memcpy(add_rec(&ch, ADVFS5_CR_FILESET, sizeof(*f->fset)),
		    f->fset, sizeof(*f->fset));
	if (f->index.type != 0) {
		p = add_rec(&ch, ADVFS5_CR_INDEX, sizeof(f->index));
		memcpy(p, &f->index, sizeof(f->index));
		/* Without it the folder can still be read */
		((advfs5_cellrec_t *)(void *)p - 1)->unknown =
		    ADVFS5_UNKNOWN_READ;
	}
	blks += add_list(&ch, &f->list);
	for (i = 0; i < f->nattr; i++)
		blks += f->attr[i].len > b->size / 4U ||
		    f->attr[i].len > ADVFS5_DATA_MAX;
	f->rec.blks = ADVFS_W64(blks);
	f->rec.extents = ADVFS_W64((uint64_t)f->list.n);
	*rec = f->rec;
	if (f->target != NULL)
		add_target(&ch, f->target, (uint32_t)ADVFS_R64(f->rec.size));
	for (i = 0; i < f->nattr; i++)
		(void)add_attr(&ch, &f->attr[i]);
	put_cell(b, &ch.c);
	return b->rc;
}

/* ------------------------------------------------------------------ */
/* Folders                                                            */
/* ------------------------------------------------------------------ */

static void
folder_blk(advfs5_build_t *b, struct advfs5_new_folder *d, uint64_t parent,
    uint32_t parent_reuse)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FOLDER, .fileset = d->f->fileset,
		.file = d->f->num, .reuse = d->f->reuse, .pos = d->pos,
	};

	d->blk = advfs5_build_blk(b, &d->f->list, d->pos, &owner, d->buf);
	advfs5_folder_init(d->buf, b->size, parent, parent_reuse);
}

void
advfs5_build_folder(advfs5_build_t *b, struct advfs5_new_folder *d,
    advfs5_new_file_t *f, uint64_t parent, uint32_t parent_reuse)
{
	memset(d, 0, sizeof(*d));
	d->f = f;
	d->buf = malloc(b->size);
	if (d->buf == NULL)
		(void)nomem(b);
	else if (b->rc == ADVFS_E_OK)
		folder_blk(b, d, parent, parent_reuse);
}

void
advfs5_build_name(advfs5_build_t *b, struct advfs5_new_folder *d,
    const char *name, uint32_t len, uint64_t file, uint32_t reuse,
    uint32_t type)
{
	const advfs5_dirent_t *e;

	if (b->rc != ADVFS_E_OK)
		return;
	e = advfs5_folder_add(d->buf, b->size, name, len, file, reuse, type);
	if (e == NULL) {
		advfs5_build_put(b, d->blk, d->buf);
		d->pos++;
		folder_blk(b, d, 0, 0);
		e = advfs5_folder_add(d->buf, b->size, name, len, file, reuse,
		    type);
	}
	if (e == NULL)
		b->rc = b->rc != ADVFS_E_OK ? b->rc : ADVFS_E_CORRUPT;
	else if ((ADVFS_R64(b->h.ro_compat) & ADVFS5_RO_COMPAT_INDEX) != 0 &&
	    !advfs5_names_add(&d->names, b->h.hash_seed, e, d->pos))
		(void)nomem(b);
}

static void
make_index(advfs5_build_t *b, struct advfs5_new_folder *d)
{
	struct tree t = {
		.b = b, .owner = {
			.magic = ADVFS5_BLK_TREE, .fileset = d->f->fileset,
			.file = d->f->num, .reuse = d->f->reuse,
		}, .type = ADVFS5_TREE_NAMES,
		/* There is room for a few more */
		.max = advfs5_tree_max(b->size) / 4U * 3U,
	};
	const struct advfs5_name_at *e;
	uint32_t same = 0;
	size_t i;

	advfs5_names_sort(&d->names);
	e = d->names.e;
	/* So many names cannot be in an index.  Without one the kernel looks at all
	 * blocks. */
	for (i = 1; i < d->names.n; i++) {
		same = e[i].key == e[i - 1U].key ? same + 1U : 0;
		if (same >= ADVFS5_INDEX_MAX_SAME)
			return;
	}
	for (i = 0; i < d->names.n; i++) {
		same = i > 0 && e[i].key == e[i - 1U].key ? same + 1U : 0;
		tree_add(&t, 0, e[i].key + same, e[i].blk);
	}
	tree_end(&t, 0, d->names.n, &d->f->index);
	d->f->rec.blks = ADVFS_W64(t.nblk);
}

void
advfs5_build_folder_end(advfs5_build_t *b, struct advfs5_new_folder *d)
{
	if (b->rc == ADVFS_E_OK) {
		advfs5_build_put(b, d->blk, d->buf);
		d->f->rec.size = ADVFS_W64(d->f->list.end * b->size);
		if (d->names.n > 0 && d->f->list.end >= ADVFS5_BUILD_INDEX_MIN)
			make_index(b, d);
	}
	advfs5_names_free(&d->names);
	free(d->buf);
	d->buf = NULL;
}

/* ------------------------------------------------------------------ */
/* Directories of files and of filesets                               */
/* ------------------------------------------------------------------ */

/* Whether no new file can get a number in this block */
static bool
dir_full(const advfs5_filenum_t *e, uint32_t per, uint64_t first)
{
	uint32_t i;

	for (i = 0; i < per; i++)
		if (first + i >= ADVFS5_FILE_FIRST && e[i].cell == 0 &&
		    ADVFS_R32(e[i].reuse) != ADVFS5_MAX_REUSE)
			return false;
	return true;
}

/* A file directory with these n entries, or that of the filesets */
static void
make_directory(advfs5_build_t *b, advfs5_new_file_t *f,
    const advfs5_filenum_t *e, uint64_t n)
{
	const uint32_t per = advfs5_per_blk(b->size, sizeof(*e));
	const uint32_t group = advfs5_group_blks(b->size);
	struct advfs5_blk_owner owner = { .file = f->num, .reuse = f->reuse };
	uint8_t *map = malloc(b->size), *p;
	uint64_t first, blk, map_blk = 0, len;

	if (map == NULL) {
		(void)nomem(b);
		return;
	}
	for (first = 0; (first == 0 || first < n) && b->rc == ADVFS_E_OK;
	    first += per) {
		if (advfs5_is_map(b->size, f->list.end)) {
			if (f->list.end > 0)
				advfs5_build_put(b, map_blk, map);
			owner.magic = ADVFS5_BLK_MAP;
			owner.pos = f->list.end;
			map_blk = advfs5_build_blk(b, &f->list, owner.pos,
			    &owner, map);
			map[sizeof(advfs5_blk_t)] = 1;
		}
		owner.magic = ADVFS5_BLK_FILES;
		owner.pos = f->list.end;
		blk = advfs5_build_blk(b, &f->list, owner.pos, &owner, b->buf);
		p = b->buf + sizeof(advfs5_blk_t);
		len = first < n ? n - first : 0;
		len = len < per ? len : per;
		if (len > 0)
			memcpy(p, e + first, (size_t)len * sizeof(*e));
		if (dir_full((const void *)p, per, first))
			set_bits(map + sizeof(advfs5_blk_t), owner.pos % group,
			    1);
		advfs5_build_put(b, blk, b->buf);
	}
	if (b->rc == ADVFS_E_OK)
		advfs5_build_put(b, map_blk, map);
	free(map);
	f->rec.size = ADVFS_W64(f->list.end * b->size);
}

/* ------------------------------------------------------------------ */
/* Free space                                                         */
/* ------------------------------------------------------------------ */

static void
add_area(advfs5_areas_t *s, uint64_t free, uint32_t longest, uint32_t flags)
{
	s->free = ADVFS_W64(ADVFS_R64(s->free) + free);
	s->flags |= ADVFS_W32(flags);
	if (longest > ADVFS_R32(s->longest))
		s->longest = ADVFS_W32(longest);
}

/* Block pos of the summary in b->buf */
static uint64_t
sum_blk(advfs5_build_t *b, uint64_t pos)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_SUMMARY, .pos = pos,
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_SUMMARY),
	};
	const uint64_t blk = list_blk(&b->summary, pos);

	(void)begin(b, blk, &owner, b->buf);
	return blk;
}

/* The bitmap and level 0 of the summary, and in sum what the next level has */
static void
write_bitmap(advfs5_build_t *b, advfs5_areas_t *sum, uint8_t *bits)
{
	const uint32_t group = advfs5_group_blks(b->size);
	const uint32_t per = advfs5_per_blk(b->size, sizeof(advfs5_area_t));
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_BITMAP,
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_BITMAP),
	};
	advfs5_area_t *a = (void *)(b->buf + sizeof(advfs5_blk_t));
	uint64_t i, first, blk, n, at = 0;
	uint8_t *p;
	uint32_t k;

	for (i = 0; i < b->bitmap.end && b->rc == ADVFS_E_OK; i++) {
		k = (uint32_t)(i % per);
		if (k == 0)
			at = sum_blk(b, ADVFS5_SUM_BLK(0) + i / per);
		owner.pos = i;
		blk = list_blk(&b->bitmap, i);
		p = begin(b, blk, &owner, bits);
		first = i * group;
		n = b->nblk - first < group ? b->nblk - first : group;
		/* What is behind the end counts as in use */
		set_bits(p, 0, group);
		memcpy(p, b->used + first / 8U, (size_t)(n / 8U));
		for (n = n / 8U * 8U; n < group && first + n < b->nblk; n++)
			if (!get_bit(b->used, first + n))
				clear_bit(p, n);
		advfs5_area_count(bits, b->size, &a[k]);
		if (b->trees[i] != 0)
			a[k].flags = ADVFS_W32(ADVFS5_AREA_TREES);
		add_area(&sum[i / per], ADVFS_R32(a[k].free),
		    ADVFS_R32(a[k].longest), ADVFS_R32(a[k].flags));
		advfs5_build_put(b, blk, bits);
		if (k == per - 1U || i == b->bitmap.end - 1U)
			advfs5_build_put(b, at, b->buf);
	}
}

/* The levels above it, and its header */
static void
write_summary(advfs5_build_t *b, advfs5_areas_t *sum)
{
	const uint32_t per = advfs5_per_blk(b->size, sizeof(advfs5_areas_t));
	advfs5_areas_t *a = (void *)(b->buf + sizeof(advfs5_blk_t)), s;
	advfs5_summary_t *h = (void *)(b->buf + sizeof(advfs5_blk_t));
	uint64_t i, blk;
	uint32_t l, k;

	for (l = 1; l < b->levels; l++) {
		for (i = 0; i < b->level[l]; i++) {
			blk = sum_blk(b, ADVFS5_SUM_BLK(l) + i);
			memset(&s, 0, sizeof(s));
			for (k = 0; k < per && i * per + k < b->level[l - 1U];
			    k++) {
				a[k] = sum[i * per + k];
				add_area(&s, ADVFS_R64(a[k].free),
				    ADVFS_R32(a[k].longest),
				    ADVFS_R32(a[k].flags));
			}
			/* What was there is in the block already */
			sum[i] = s;
			advfs5_build_put(b, blk, b->buf);
		}
	}
	blk = sum_blk(b, 0);
	h->version = ADVFS_W32(ADVFS5_SUM_VERSION);
	h->levels = (uint8_t)b->levels;
	h->count = ADVFS_W64(b->bitmap.end);
	advfs5_build_put(b, blk, b->buf);
}

/* ------------------------------------------------------------------ */
/* Fixed cells                                                        */
/* ------------------------------------------------------------------ */

static void
new_rec(const advfs5_build_t *b, advfs5_file_t *f)
{
	memset(f, 0, sizeof(*f));
	f->mode = ADVFS_W16(ADVFS5_FT_REG << ADVFS5_FT_SHIFT | 0600U);
	f->nlink = ADVFS_W32(1);
	f->atime = f->mtime = f->ctime = f->btime = ADVFS_W64(b->sec);
	f->atime_ns = f->mtime_ns = f->ctime_ns = f->btime_ns =
	    ADVFS_W32(b->nsec);
	f->change = ADVFS_W64(1ULL);
}

static void
begin_fixed(advfs5_build_t *b, struct chain *ch, uint32_t n)
{
	memset(ch, 0, sizeof(*ch));
	ch->b = b;
	ch->owner.file = ADVFS5_FIXED_FILE(1, n);
	advfs5_cell_init(&ch->c, &ch->owner);
}

static void
fixed_file(advfs5_build_t *b, advfs5_cell_t *cells, uint32_t n,
    const advfs5_list_t *l)
{
	advfs5_file_t *f;
	struct chain ch;
	uint64_t trees;

	begin_fixed(b, &ch, n);
	f = add_rec(&ch, ADVFS5_CR_FILE, sizeof(*f));
	new_rec(b, f);
	trees = add_list(&ch, l);
	f->extents = ADVFS_W64((uint64_t)l->n);
	f->blks = ADVFS_W64(l->blks + trees);
	f->size = ADVFS_W64(l->end * b->size);
	cells[n] = ch.c;
}

static void
fixed_volume(advfs5_build_t *b, advfs5_cell_t *cells)
{
	advfs5_volume_t *v;
	advfs5_vols_t *t;
	advfs5_vol_t *e;
	struct chain ch;
	advfs5_fs_t *f;
	uint64_t n = b->nblk / RESERVE_PART;

	begin_fixed(b, &ch, ADVFS5_FIXED_VOLUME);
	v = add_rec(&ch, ADVFS5_CR_VOLUME, sizeof(*v));
	if (n > RESERVE_MAX / b->size)
		n = RESERVE_MAX / b->size;
	v->reserve = ADVFS_W64(n);
	v->vd_index = ADVFS_W16(1);
	v->nr_vols = ADVFS_W16(1);
	v->member = b->h.member;
	(void)add_rec(&ch, ADVFS5_CR_RESERVED, sizeof(advfs5_reserved_t));
	cells[ADVFS5_FIXED_VOLUME] = ch.c;

	begin_fixed(b, &ch, ADVFS5_FIXED_FS);
	f = add_rec(&ch, ADVFS5_CR_FS, sizeof(*f));
	f->next_member = ADVFS_W64(ADVFS_R64(b->h.member) + 1U);
	f->btime = ADVFS_W64(b->sec);
	f->btime_ns = ADVFS_W32(b->nsec);
	f->nr_vols = ADVFS_W16(1);
	t = add_rec(&ch, ADVFS5_CR_VOLS, sizeof(*t) + sizeof(*e));
	t->count = ADVFS_W16(1);
	e = (void *)(t + 1);
	e->vd_index = ADVFS_W16(1);
	e->state = ADVFS_W16(ADVFS5_VOL_IN_USE);
	e->blk_cnt = ADVFS_W64(b->nblk);
	e->member = b->h.member;
	cells[ADVFS5_FIXED_FS] = ch.c;
}

/* The maps of the cell file: all blocks but the last one are full */
static void
cell_maps(advfs5_build_t *b)
{
	const uint32_t group = advfs5_group_blks(b->size);
	struct advfs5_blk_owner owner;
	uint64_t pos, blk, n, end = b->cells.end;
	uint8_t *p;

	if (b->cidx > 0)
		end--;
	for (pos = 0; pos < b->cells.end && b->rc == ADVFS_E_OK; pos += group) {
		owner = cells_owner(pos);
		owner.magic = ADVFS5_BLK_MAP;
		blk = list_blk(&b->cells, pos);
		p = begin(b, blk, &owner, b->buf);
		n = end > pos ? end - pos : 1U;
		set_bits(p, 0, n < group ? n : group);
		/* The spare fixed cells are not for other files */
		if (pos == 0 && advfs5_cells_per_blk(b->size) >
		    ADVFS5_FIXED_COUNT)
			clear_bit(p, ADVFS5_FIXED_BLK);
		advfs5_build_put(b, blk, b->buf);
	}
}

/* ------------------------------------------------------------------ */
/* Begin and end                                                      */
/* ------------------------------------------------------------------ */

int
advfs5_build_open(advfs5_build_t *b, uint32_t blk_size, uint64_t nblk)
{
	const size_t len = (size_t)(nblk / 8U + 1U);

	memset(b, 0, sizeof(*b));
	b->size = blk_size;
	b->nblk = nblk;
	b->taken = calloc(1, len);
	b->used = calloc(1, len);
	b->made = calloc(1, len);
	b->trees = calloc(1, (size_t)(nblk / advfs5_group_blks(blk_size) + 1U));
	b->buf = malloc(blk_size);
	b->cell_buf = malloc(blk_size);
	if (b->taken == NULL || b->used == NULL || b->made == NULL ||
	    b->trees == NULL || b->buf == NULL || b->cell_buf == NULL)
		(void)nomem(b);
	else if (nblk <= ADVFS5_RESERVED / blk_size)
		b->rc = ADVFS_E_SIZE_OVERFLOW;
	else
		set_bits(b->used, 0, ADVFS5_RESERVED / blk_size);
	return b->rc;
}

void
advfs5_build_close(advfs5_build_t *b)
{
	free(b->taken);
	free(b->used);
	free(b->made);
	free(b->trees);
	free(b->buf);
	free(b->cell_buf);
	advfs5_list_free(&b->bitmap);
	advfs5_list_free(&b->summary);
	advfs5_list_free(&b->cells);
	memset(b, 0, sizeof(*b));
}

/* The smallest free area with len blocks from a multiple of align on, or the block
 * at the end of the volume.  Also finds the largest one. */
static uint64_t
find_area(advfs5_build_t *b, uint64_t len, uint64_t align)
{
	uint64_t blk, at, n, best = b->nblk, best_n = 0;

	b->longest = 0;
	for (blk = 0; (blk = next_free(b, blk)) < b->nblk; blk += n) {
		n = run_len(b, blk, b->nblk);
		at = (blk + align - 1U) / align * align;
		if (at - blk >= n)
			continue;
		if (n - (at - blk) > b->longest)
			b->longest = n - (at - blk);
		if (n - (at - blk) >= len && (best == b->nblk || n < best_n)) {
			best = at;
			best_n = n;
		}
	}
	return best;
}

/* The last free unit of the volume, for the copy of the header, or 0 */
static uint64_t
far_unit(const advfs5_build_t *b)
{
	const uint64_t n = ADVFS5_HDR_UNIT / b->size;
	uint64_t at;

	for (at = b->nblk / n * n; at >= ADVFS5_RESERVED / b->size + n; ) {
		at -= n;
		if (run_len(b, at, n) == n)
			return at;
	}
	return 0;
}

/* The last free block */
static uint64_t
far_blk(advfs5_build_t *b)
{
	uint64_t blk = b->nblk;

	while (blk > 0)
		if (is_free(b, --blk)) {
			make(b, blk, 1);
			return blk;
		}
	return new_blk(b);
}

static void
start_space(advfs5_build_t *b)
{
	const uint32_t group = advfs5_group_blks(b->size);
	uint64_t n = (b->nblk + group - 1U) / group, i;
	uint32_t per = advfs5_per_blk(b->size, sizeof(advfs5_area_t));
	bool ok = true;

	for (i = 0; i < n && ok; i++)
		ok = advfs5_list_add(&b->bitmap, i, 1, new_blk(b), false);
	ok = ok && advfs5_list_add(&b->summary, 0, 1, new_blk(b), false);
	for (b->levels = 0; ok && (b->levels == 0 || n > 1U); b->levels++) {
		n = (n + per - 1U) / per;
		per = advfs5_per_blk(b->size, sizeof(advfs5_areas_t));
		b->level[b->levels] = n;
		for (i = 0; i < n && ok; i++)
			ok = advfs5_list_add(&b->summary,
			    ADVFS5_SUM_BLK(b->levels) + i, 1, new_blk(b),
			    false);
	}
	if (!ok)
		(void)nomem(b);
}

int
advfs5_build_start(advfs5_build_t *b, const struct advfs5_build_opt *o,
    advfs5_put_t put_fn, void *ctx)
{
	advfs5_hdr_t *h = &b->h;
	const uint64_t len = o->log_size / b->size;
	uint64_t log, far, copy;

	if (b->rc != ADVFS_E_OK)
		return b->rc;
	b->put = put_fn;
	b->ctx = ctx;
	b->sec = o->sec;
	b->nsec = o->nsec;
	memcpy(h->uuid, o->uuid, sizeof(h->uuid));
	memcpy(h->meta_uuid, o->meta_uuid, sizeof(h->meta_uuid));
	memcpy(h->hash_seed, o->hash_seed, sizeof(h->hash_seed));
	h->magic = ADVFS_W32(ADVFS_MAGIC_V5);
	h->layout_rev = ADVFS_W32(ADVFS5_LAYOUT_REV);
	h->generation = ADVFS_W64(1ULL);
	h->pos = ADVFS_W64((uint64_t)ADVFS5_HDR_POS);
	h->blk_cnt = ADVFS_W64(b->nblk);
	h->blk_size = ADVFS_W32(b->size);
	h->align_size = ADVFS_W32(o->align);
	h->vd_index = ADVFS_W16(1);
	h->ro_compat = ADVFS_W64(o->index ? (uint64_t)ADVFS5_RO_COMPAT_INDEX :
	    0);
	h->dev_size = ADVFS_W64(o->dev_size);
	h->hash_type = ADVFS_W16(ADVFS5_HASH_SIPHASH_2_4);
	h->member = ADVFS_W64(1ULL);

	/* It is the only part that has to be in one piece, so it comes first */
	log = find_area(b, len, o->align > b->size ? o->align / b->size : 1U);
	if (log < b->nblk) {
		b->longest = 0;
		make(b, log, len);
	} else {
		/* Go on, to find out how much is needed */
		b->nmade += len;
		b->over += len;
	}
	h->log_blk = ADVFS_W64(log);
	h->log_blk_cnt = ADVFS_W64(len);
	far = far_unit(b);
	if (far != 0)
		make(b, far, ADVFS5_HDR_UNIT / b->size);
	h->far_pos = ADVFS_W64(far * b->size);
	copy = far_blk(b);
	h->meta_copy = ADVFS_W64(copy);

	start_space(b);
	/* A map and the fixed cells */
	(void)cell_file_blk(b);
	h->meta_blk = ADVFS_W64(cell_file_blk(b));
	b->cpos = b->cells.end;
	advfs5_hdr_seal(h);
	return b->rc;
}

int
advfs5_build_finish(advfs5_build_t *b, const advfs5_filenum_t *e, uint64_t n,
    const advfs5_fileset_t *fset)
{
	advfs5_filenum_t sets[ADVFS5_BUILD_FILESET + 1U];
	advfs5_new_file_t dir, all;
	uint8_t *fixed = malloc(b->size);
	advfs5_areas_t *sum = calloc((size_t)b->level[0] + 1U, sizeof(*sum));
	struct advfs5_blk_owner owner = cells_owner(ADVFS5_FIXED_BLK);
	advfs5_cell_t *cells;

	memset(&dir, 0, sizeof(dir));
	memset(&all, 0, sizeof(all));
	memset(sets, 0, sizeof(sets));
	if (fixed == NULL || sum == NULL)
		(void)nomem(b);
	if (b->rc != ADVFS_E_OK)
		goto out;
	dir.num = ADVFS5_DIRECTORY_FILE(ADVFS5_BUILD_FILESET);
	dir.reuse = REUSE;
	dir.fset = fset;
	new_rec(b, &dir.rec);
	make_directory(b, &dir, e, n);
	(void)advfs5_build_file(b, &dir);

	sets[ADVFS5_BUILD_FILESET].cell = ADVFS_W64(dir.cell);
	sets[ADVFS5_BUILD_FILESET].reuse = ADVFS_W32(REUSE);
	all.num = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FILESETS);
	make_directory(b, &all, sets, ADVFS5_BUILD_FILESET + 1U);

	/* There are no more cells */
	if (b->cidx > 0)
		put_cells(b);
	free_room(b);
	cell_maps(b);
	cells = (void *)begin(b, ADVFS_R64(b->h.meta_blk), &owner, fixed);
	fixed_file(b, cells, ADVFS5_FIXED_CELLS, &b->cells);
	fixed_file(b, cells, ADVFS5_FIXED_BITMAP, &b->bitmap);
	fixed_file(b, cells, ADVFS5_FIXED_SUMMARY, &b->summary);
	fixed_file(b, cells, ADVFS5_FIXED_WORK, &(advfs5_list_t){ .n = 0 });
	fixed_file(b, cells, ADVFS5_FIXED_FILESETS, &all.list);
	fixed_volume(b, cells);

	/* All blocks have their place now */
	if (b->put != NULL && b->over == 0) {
		write_bitmap(b, sum, b->cell_buf);
		write_summary(b, sum);
	}
	advfs5_build_put(b, ADVFS_R64(b->h.meta_blk), fixed);
	((advfs5_blk_t *)(void *)fixed)->addr =
	    ADVFS_W64(advfs5_addr(1, ADVFS_R64(b->h.meta_copy)));
	advfs5_build_put(b, ADVFS_R64(b->h.meta_copy), fixed);
out:
	advfs5_list_free(&dir.list);
	advfs5_list_free(&all.list);
	free(sum);
	free(fixed);
	return b->rc;
}
