/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_cell.c -- a cell with its records, and changes of it
 *
 * Input: marks, the 496 bytes of the cell, perhaps other numbers for some of its fields,
 * then changes.
 */

#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"
#include "fuzz.h"

#define NO_OWNER	0x08U
#define DAMAGE		0x10U	/* numbers in the cell change */
#define EACH		0x40U	/* each number changes a little */
#define OTHER		0x20U	/* and its owner, but not what is expected */

/* From a file number to its entry in the file directory, and back */
static void
file_entry(uint64_t file, uint32_t bs)
{
	const uint64_t group = (bs - 128) * 8U, per = (bs - 128) / 16;
	uint32_t entry = 0;
	uint64_t blk;

	file >>= 1;
	blk = advfs5_filenum_blk(bs, file, &entry);
	FUZZ_CHECK(entry < per && blk % group != 0);
	FUZZ_CHECK(!advfs5_is_map(bs, blk) &&
	    advfs5_is_map(bs, blk - blk % group));
	FUZZ_CHECK((blk - blk / group - 1) * per + entry == file);
}

static uint32_t
round8(uint32_t n)
{
	return (n + 7) & ~7U;
}

/* ------------------------------------------------------------------ */
/* What the text says about a cell, again                             */
/* ------------------------------------------------------------------ */

#define MAX_RECS	(ADVFS5_CELL_ROOM / 8)

/* A record of a known type */
struct rec {
	const uint8_t	*p;		/* behind its header */
	uint32_t	type, len;	/* without the header */
	bool		newer;		/* of a version that nobody knows */
	bool		last;		/* and the cell has a next one */
	uint8_t		unknown;
};

struct cell {
	struct rec	r[MAX_RECS];
	uint32_t	n;
	bool		strange;	/* has a record of an unknown type that can
					 * have pieces */
	uint32_t	bs;
	bool		first;
	char		owner;		/* f: file, x: fixed one, d: directory of a
					 * fileset, v: volume, s: filesystem, or 0 */
};

static char
owner_kind(uint64_t fileset, uint64_t file)
{
	const uint64_t vd = file / 256;

	if (fileset)
		return fileset <= 0xFFFFFFFFU && (file >= 16 ||
		    (file >= 2 && file <= 5)) ? 'f' : 0;
	if (file > 1ULL << 32)
		return file < 1ULL << 33 ? 'd' : 0;
	if (vd < 1 || vd > 255 || file % 256 > 6)
		return 0;
	/* Some are only on volume 1 */
	return (vd == 1 ? "xxxxxvs" : "xxx\0\0v\0")[file % 256];
}

/* The address of a block behind the headers of its volume */
static bool
is_blk(uint64_t addr, uint32_t bs)
{
	return addr >> 60 == 0 && addr >> 52 != 0 &&
	    addr << 12 >> 12 >= 262144 / bs;
}

static bool
is_next(const struct cell *c, uint64_t addr)
{
	const uint64_t blk = addr << 12 >> 19;
	const uint32_t cell = addr & 127, vd = (uint32_t)(addr >> 52);

	return vd >= 1 && vd <= 255 && cell < (c->bs - 128) / 496 &&
	    blk % ((c->bs - 128) * 8) != 0 && (blk != 1 || cell >= 8) &&
	    (vd == 1 || c->owner != 's');
}

/* Zeros follow after the first one */
static bool
is_name(const uint8_t *name, bool needed)
{
	uint32_t i, n = 0;

	for (i = 0; i < 64; i++)
		if (name[i] && n++ != i)
			return false;
	return n || !needed;
}

/* A piece up to end. With data, it has to have some. */
static bool
is_piece(const advfs5_extent_t *e, uint64_t end, uint32_t bs, bool data)
{
	const uint64_t off = ADVFS_R64(e->off), at = ADVFS_R64(e->at);

	if (off >= end || end > (1ULL << 63) / bs)
		return false;
	if (at == ADVFS5_EXT_HOLE)
		return !data;
	return (at & ADVFS5_EXT_UNWRITTEN ? !data : true) &&
	    is_blk(at & ~ADVFS5_EXT_UNWRITTEN, bs) &&
	    (at << 12 >> 12) + (end - off) <= 1ULL << 52;
}

static bool
is_attr(const struct cell *c, const struct rec *r)
{
	const advfs5_attr_t *a = (const advfs5_attr_t *)r->p;
	const uint8_t *name = (const uint8_t *)(a + 1);
	const advfs5_extent_t *e;
	uint32_t i, here, value, n, blks;

	if (r->len < sizeof(*a) || r->len < 16 + round8(a->name_len))
		return false;
	here = r->len - 16 - round8(a->name_len);
	value = ADVFS_R32(a->value_len);
	/* Access lists have no name, and all others have one */
	if (a->space < 1 || a->space > 5 || (a->space >= 4) != !a->name_len ||
	    ADVFS_R16(a->flags) > 1 || value > 65536)
		return false;
	for (i = 0; i < round8(a->name_len); i++)
		if (!name[i] != (i >= a->name_len))
			return false;
	if (!a->flags) {
		/* It goes on in the next cell */
		if (value > 4096 || value > c->bs / 4 || here > value)
			return false;
		return here == value || r->last;
	}
	e = (const advfs5_extent_t *)(const void *)(name + round8(a->name_len));
	n = here / 16;
	blks = (value + c->bs - 1) / c->bs;
	if (n == 0 || here % 16 || e[0].off)
		return false;
	for (i = 0; i < n; i++) {
		if (i == n - 1 && i && !e[i].at)
			return ADVFS_R64(e[i].off) == blks;
		if (!is_piece(&e[i], i == n - 1 ? blks : ADVFS_R64(e[i + 1].off),
		    c->bs, true) || (i < n - 1 && ADVFS_R64(e[i + 1].off) >
		    blks))
			return false;
	}
	return r->last;
}

static bool
is_volumes(const struct cell *c, const struct rec *r)
{
	const advfs5_vols_t *t = (const advfs5_vols_t *)r->p;
	const advfs5_vol_t *v = (const advfs5_vol_t *)(t + 1);
	uint32_t i, k, n, first;

	if (r->len < sizeof(*t))
		return false;
	n = ADVFS_R16(t->count);
	first = ADVFS_R16(t->first);
	if (n < 1 || n > 11 || r->len != 8 + n * 40)
		return false;
	for (i = 0; i < n; i++) {
		const uint32_t vd = ADVFS_R16(v[i].vd_index);
		const uint32_t state = ADVFS_R16(v[i].state);
		const uint64_t blks = ADVFS_R64(v[i].blk_cnt);

		/* By their numbers, of which entry i can have no less */
		if (vd > 255 || (i ? vd <= ADVFS_R16(v[i - 1].vd_index) :
		    vd <= first))
			return false;
		if (state < 1 || state > 3 || (vd == 1 && state != 1) ||
		    blks < 1 || blks > 1ULL << 52 || !v[i].member)
			return false;
		for (k = 0; k < i; k++)
			if (v[k].member == v[i].member)
				return false;
	}
	/* The first cell has the first entry, which is volume 1 */
	return c->first ? !first && ADVFS_R16(v[0].vd_index) == 1 :
	    first && ADVFS_R16(v[0].vd_index) != 1;
}

/* One record by itself */
static bool
is_rec(const struct cell *c, const struct rec *r, uint64_t file)
{
	const void *p = r->p;
	const advfs5_extent_t *e = p;
	const advfs5_root_t *t = p;
	const advfs5_file_t *f = p;
	const advfs5_volume_t *v = p;
	const advfs5_fs_t *fs = p;
	uint32_t i, off;

	switch (r->type) {
	case ADVFS5_CR_FILE:
		if (r->len != 160)
			return false;
		i = ADVFS_R16(f->mode) >> 12;
		return i && (i == 1 || i % 2 == 0) && i <= 12 &&
		    ADVFS_R64(f->size) <= (1ULL << 63) - c->bs &&
		    ADVFS_R32(f->atime_ns) < 1000000000 &&
		    ADVFS_R32(f->mtime_ns) < 1000000000 &&
		    ADVFS_R32(f->ctime_ns) < 1000000000 &&
		    ADVFS_R32(f->btime_ns) < 1000000000;
	case ADVFS5_CR_EXTENTS:
		if (r->len < 32 || r->len % 16 || e[0].off ||
		    e[r->len / 16 - 1].at)
			return false;
		for (i = 0; i < r->len / 16 - 1; i++)
			if (!is_piece(&e[i], ADVFS_R64(e[i + 1].off), c->bs,
			    false))
				return false;
		return true;
	case ADVFS5_CR_ROOT:
		return r->len == 24 && is_blk(ADVFS_R64(t->root), c->bs) &&
		    t->height >= 1 && t->height <= 8 && t->type == 1 &&
		    t->count && ADVFS_R64(t->count) <= 1ULL << 60;
	case ADVFS5_CR_INDEX:
		if (r->len != 24 || t->type != 2 || !t->hash || t->state > 1 ||
		    ADVFS_R64(t->count) > 1ULL << 60)
			return false;
		return t->count ? is_blk(ADVFS_R64(t->root), c->bs) &&
		    t->height >= 1 && t->height <= 6 : !t->root && !t->height;
	case ADVFS5_CR_DATA:
	case ADVFS5_CR_ATTR_MORE:
		if (r->len <= 8)
			return false;
		off = ADVFS_R32(((const advfs5_part_t *)p)->off);
		return (uint64_t)off + r->len - 8 <=
		    (r->type == ADVFS5_CR_DATA ? 4096 : 65536);
	case ADVFS5_CR_ATTR:
		return is_attr(c, r);
	case ADVFS5_CR_FILESET:
		return r->len == 160 && is_name(p, true);
	case ADVFS5_CR_VOLUME:
		return r->len == 64 && ADVFS_R16(v->vd_index) == file / 256 &&
		    v->member;
	case ADVFS5_CR_FS:
		return r->len == 128 && fs->next_member && fs->nr_vols &&
		    ADVFS_R16(fs->nr_vols) <= 255 &&
		    ADVFS_R32(fs->btime_ns) < 1000000000 &&
		    is_name(fs->name, false);
	case ADVFS5_CR_VOLS:
		return is_volumes(c, r);
	}
	return r->len == 64;
}

/* The first one of a type that can be read */
static const struct rec *
find(const struct cell *c, uint32_t type)
{
	uint32_t i;

	for (i = 0; i < c->n; i++)
		if (c->r[i].type == type && !c->r[i].newer)
			return &c->r[i];
	return NULL;
}

/* Do the records of a file fit to each other? */
static bool
is_file(const struct cell *c, uint64_t fileset, uint64_t file)
{
	const struct rec *r = find(c, ADVFS5_CR_FILE);
	const struct rec *list = find(c, ADVFS5_CR_EXTENTS);
	const struct rec *root = find(c, ADVFS5_CR_ROOT);
	const advfs5_file_t *f;
	uint64_t pieces = 0, size, end = 0;
	uint32_t type, i;
	bool newer = c->strange;

	if (r == NULL)
		return true;
	f = (const advfs5_file_t *)r->p;
	type = ADVFS_R16(f->mode) >> 12;
	size = ADVFS_R64(f->size);
	if ((fileset && file == 2 && type != ADVFS5_FT_DIR) ||
	    (find(c, ADVFS5_CR_INDEX) && type != ADVFS5_FT_DIR))
		return false;
	for (i = 0; i < c->n; i++) {
		r = &c->r[i];
		if (r->newer) {
			/* Attributes and an index can be left alone */
			newer |= r->unknown != ADVFS5_UNKNOWN_KEEP ||
			    (r->type != ADVFS5_CR_ATTR &&
			    r->type != ADVFS5_CR_ATTR_MORE &&
			    r->type != ADVFS5_CR_INDEX);
		} else if (r->type == ADVFS5_CR_DATA) {
			/* One of the three forms, and only tiny ones */
			if (list || root || size > 4096 ||
			    (type != ADVFS5_FT_REG && type != ADVFS5_FT_LNK))
				return false;
			end = ADVFS_R32(((const advfs5_part_t *)
			    (const void *)r->p)->off) + r->len - 8;
		}
	}
	if (end > size || (list && root))
		return false;
	if (list || root) {
		if (type != ADVFS5_FT_REG && type != ADVFS5_FT_DIR &&
		    type != ADVFS5_FT_LNK)
			return false;
		pieces = list ? list->len / 16 - 1 :
		    ADVFS_R64(((const advfs5_root_t *)
		    (const void *)root->p)->count);
		return pieces == ADVFS_R64(f->extents);
	}
	return f->extents == 0 || newer;
}

static bool
is_filesystem(const struct cell *c, bool more)
{
	const struct rec *f = find(c, ADVFS5_CR_FS);
	const struct rec *t = find(c, ADVFS5_CR_VOLS);
	const advfs5_vol_t *v;
	uint32_t i, n, all;

	if (f == NULL || t == NULL)
		return true;
	v = (const advfs5_vol_t *)(const void *)(t->p + 8);
	n = t->len / 40;
	all = ADVFS_R16(((const advfs5_fs_t *)(const void *)f->p)->nr_vols);
	/* The rest is in the next cell */
	if (more ? n >= all : n != all)
		return false;
	for (i = 0; i < n; i++)
		if (ADVFS_R64(v[i].member) >= ADVFS_R64(
		    ((const advfs5_fs_t *)(const void *)f->p)->next_member))
			return false;
	return true;
}

/* The state if it is one of the cell itself, or REC_VALUE for all that is about its
 * records */
static enum advfs5_cell_state
slow_check(const advfs5_cell_t *d, uint32_t bs,
    const struct advfs5_cell_owner *owner, struct cell *c)
{
	/* What can be where, by the kind of the owner */
	static const struct {
		char		owner;
		bool		first;
		uint32_t	types, needed;
	} where[] = {
		{ 'f', true, 0x103E, 0x002 }, { 'f', false, 0x0070, 0 },
		{ 'x', true, 0x000E, 0x002 }, { 'x', false, 0, 0 },
		{ 'd', true, 0x008E, 0x082 }, { 'd', false, 0, 0 },
		{ 'v', true, 0x0900, 0x100 }, { 'v', false, 0, 0 },
		{ 's', true, 0x0600, 0x600 }, { 's', false, 0x0400, 0 },
	};
	const uint64_t file = ADVFS_R64(d->file), set = ADVFS_R64(d->fileset);
	const uint32_t used = ADVFS_R16(d->used);
	uint32_t at, len, i, seen = 0, end = 0;

	memset(c, 0, sizeof(*c));
	c->bs = bs;
	c->first = d->kind == ADVFS5_CELL_FIRST;
	c->owner = owner_kind(set, file);
	if (d->kind > 2)
		return ADVFS5_CELL_BAD_KIND;
	if (d->kind == 0)
		return owner ? ADVFS5_CELL_IS_FREE : ADVFS5_CELL_OK;
	if (!c->owner || (owner && (owner->file != file || owner->fileset != set ||
	    owner->reuse != ADVFS_R32(d->reuse))))
		return ADVFS5_CELL_OWNER;
	if ((d->place == 0) != c->first || (owner && owner->place !=
	    ADVFS_R16(d->place)))
		return ADVFS5_CELL_PLACE;
	if (d->next && !is_next(c, ADVFS_R64(d->next)))
		return ADVFS5_CELL_NEXT;
	if (used > ADVFS5_CELL_ROOM || used % 8)
		return ADVFS5_CELL_USED;

	for (at = 0; at < used; at += round8(len)) {
		const advfs5_cellrec_t *h =
		    (const advfs5_cellrec_t *)(d->recs + at);
		struct rec *r = &c->r[c->n];

		len = ADVFS_R16(h->len);
		if (len < 8 || round8(len) > used - at)
			return ADVFS5_CELL_REC_VALUE;
		r->type = ADVFS_R16(h->type);
		if (r->type < 1 || r->type > 12) {
			c->strange |= h->unknown != ADVFS5_UNKNOWN_KEEP;
			continue;
		}
		r->p = (const uint8_t *)(h + 1);
		r->len = len - 8;
		r->newer = h->version != 1;
		r->unknown = h->unknown;
		r->last = d->next && at + round8(len) == used;
		/* These two are always the first ones */
		if ((r->type == ADVFS5_CR_FILE ||
		    r->type == ADVFS5_CR_ATTR_MORE) && at)
			return ADVFS5_CELL_REC_VALUE;
		/* There can be many parts of contents, and attributes */
		if (seen & 1U << r->type && r->type != ADVFS5_CR_DATA &&
		    r->type != ADVFS5_CR_ATTR)
			return ADVFS5_CELL_REC_VALUE;
		seen |= 1U << r->type;
		c->n++;
		if (r->newer)
			continue;
		if (!is_rec(c, r, file))
			return ADVFS5_CELL_REC_VALUE;
		if (r->type == ADVFS5_CR_DATA) {
			i = ADVFS_R32(((const advfs5_part_t *)
			    (const void *)r->p)->off);
			if (i < end)
				return ADVFS5_CELL_REC_VALUE;
			end = i + r->len - 8;
		}
	}
	for (i = 0; where[i].owner != c->owner || where[i].first != c->first; i++)
		;
	if (seen & ~where[i].types || where[i].needed & ~seen)
		return ADVFS5_CELL_REC_VALUE;
	if (c->first && (!is_file(c, set, file) ||
	    !is_filesystem(c, d->next != 0)))
		return ADVFS5_CELL_REC_VALUE;
	return ADVFS5_CELL_OK;
}

/* What may be done with a cell that is right, but perhaps newer than this code */
static enum advfs5_access
slow_access(const advfs5_cell_t *d, const struct cell *c)
{
	const advfs5_cellrec_t *h;
	bool only_read = false;
	uint32_t at;

	for (at = 0; at < ADVFS_R16(d->used); at += round8(ADVFS_R16(h->len))) {
		uint32_t type;
		const void *p;

		h = (const advfs5_cellrec_t *)(d->recs + at);
		p = h + 1;
		type = ADVFS_R16(h->type);
		if (type < 1 || type > 12 || h->version != 1) {
			/* Only attributes and an index are not needed */
			if (c->owner == 'v' || c->owner == 's' ||
			    (type >= 1 && type <= 12 && type != 5 &&
			    type != 6 && type != 12) ||
			    (h->unknown != 1 && h->unknown != 2))
				return ADVFS5_REFUSE;
			only_read |= h->unknown == 1;
			continue;
		}
		if (type == ADVFS5_CR_FILESET &&
		    ADVFS_R32(((const advfs5_fileset_t *)p)->flags) > 0xF)
			return ADVFS5_REFUSE;
		if (type == ADVFS5_CR_FILE &&
		    ADVFS_R32(((const advfs5_file_t *)p)->flags) > 0x7F)
			only_read = true;
		if (type == ADVFS5_CR_INDEX &&
		    ((const advfs5_root_t *)p)->hash != 1)
			only_read = true;
	}
	return only_read ? ADVFS5_READ_ONLY : ADVFS5_READ_WRITE;
}

/* A number somewhere in the cell gets another one */
static void
damage(advfs5_cell_t *c, struct fuzz_in *in)
{
	uint8_t what = fuzz_u8(in);
	uint32_t at = fuzz_u8(in) * 2U, used = ADVFS_R16(c->used);
	struct fuzz_field f = { 0, 1U << (what & 3) };

	if (what & 4 || used == 0 || used > ADVFS5_CELL_ROOM)
		at %= 40;
	else
		at = 40 + at % used;
	/* Most have a place that is a multiple of their size */
	f.off = at / f.len * f.len;
	fuzz_hit(in, c, &f);
}

/* An address that nobody can have is 0 */
static void
places(struct fuzz_in *in, uint32_t bs)
{
	uint32_t vd = fuzz_u16(in) % 300, cell = fuzz_u8(in);
	uint64_t blk = fuzz_num(in), addr = advfs5_cell_addr(vd, blk, cell);
	struct advfs5_cell_pos pos;
	bool right = vd >= 1 && vd <= 255 && cell < 128 && blk < 1ULL << 45;

	FUZZ_CHECK(addr == (right ? (uint64_t)vd << 52 | blk << 7 | cell : 0));
	right = right && cell < (bs - 128) / 496 &&
	    blk % ((bs - 128) * 8) != 0;
	FUZZ_CHECK(advfs5_cell_pos(bs, addr, &pos) == right);
	if (right)
		FUZZ_CHECK(pos.vd == vd && pos.blk == blk && pos.cell == cell);
	FUZZ_CHECK(strcmp(advfs5_cell_strstate(ADVFS5_CELL_STATES),
	    "unknown") == 0);
}

/* ------------------------------------------------------------------ */
/* Reading and changing                                               */
/* ------------------------------------------------------------------ */

/* The records of a cell that is right */
static uint32_t
walk(const advfs5_cell_t *c, bool right)
{
	const uint8_t *start = c->recs, *next = start;
	const advfs5_cellrec_t *r = NULL;
	uint32_t n = 0;

	while ((r = advfs5_cellrec_next(c, r)) != NULL) {
		uint32_t len = ADVFS_R16(r->len);

		FUZZ_CHECK((const uint8_t *)r == next && len >= sizeof(*r));
		next += round8(len);
		FUZZ_CHECK(next <= start + ADVFS_R16(c->used));
		FUZZ_CHECK(advfs5_cellrec_known(r) == (r->version == 1 &&
		    ADVFS_R16(r->type) >= 1 && ADVFS_R16(r->type) <= 12));
		n++;
	}
	FUZZ_CHECK(n == 0 || ADVFS_R16(c->used) <= ADVFS5_CELL_ROOM);
	FUZZ_CHECK(!right || next == start + ADVFS_R16(c->used));
	return n;
}

static const advfs5_cellrec_t *
nth(const advfs5_cell_t *c, uint32_t n)
{
	const advfs5_cellrec_t *r = advfs5_cellrec_next(c, NULL);

	while (n-- && r != NULL)
		r = advfs5_cellrec_next(c, r);
	return r;
}

/* One change, and what it must have left alone */
static void
change(advfs5_cell_t *c, struct fuzz_in *in, uint32_t n)
{
	uint8_t op = fuzz_u8(in), before[ADVFS5_CELL_ROOM];
	uint32_t len = fuzz_u16(in) % 600, type = fuzz_u8(in);
	uint32_t i, end;
	uint32_t used = ADVFS_R16(c->used), at, old, room = advfs5_cell_room(c);
	const advfs5_cellrec_t *r;
	uint8_t *p;
	bool fits, zeros = true;

	/* So large that it does not even fit into the number */
	if (type >= 250)
		len = ~0U - len;
	memcpy(before, c->recs, sizeof(before));
	for (i = used; i < sizeof(before); i++)
		zeros &= !before[i];
	if (op % 4 == 0 || n == 0) {
		p = advfs5_cellrec_add(c, type, len);
		FUZZ_CHECK((p != NULL) == (used + 8 <= ADVFS5_CELL_ROOM &&
		    len <= room));
		FUZZ_CHECK(memcmp(before, c->recs, used) == 0);
		if (p != NULL)
			memset(p, 0xA5, len);
		(void)walk(c, false);
		return;
	}
	r = nth(c, fuzz_u8(in) % n);
	at = (uint32_t)((const uint8_t *)r - c->recs);
	old = ADVFS_R16(r->len);
	switch (op % 4) {
	case 1:
		p = advfs5_cellrec_add_behind(c, r, type, len);
		if (p != NULL) {
			FUZZ_CHECK(p == c->recs + at + round8(old) + 8);
			memset(p, 0xA5, len);
		}
		FUZZ_CHECK(memcmp(before, c->recs, at + round8(old)) == 0);
		break;
	case 2:
		fits = advfs5_cellrec_resize(c, r, len);
		FUZZ_CHECK(fits == (len < 600 && used - round8(old) +
		    round8(len + 8) <= ADVFS5_CELL_ROOM));
		FUZZ_CHECK(!fits || ADVFS_R16(c->used) - at - round8(len + 8) ==
		    used - at - round8(old));
		FUZZ_CHECK(!fits || memcmp(before + at + round8(old),
		    c->recs + at + round8(len + 8), used - at - round8(old)) ==
		    0);
		FUZZ_CHECK(memcmp(before, c->recs, at) == 0);
		break;
	case 3:
		advfs5_cellrec_remove(c, r);
		FUZZ_CHECK(ADVFS_R16(c->used) == used - round8(old));
		FUZZ_CHECK(memcmp(before, c->recs, at) == 0);
		FUZZ_CHECK(memcmp(before + at + round8(old), c->recs + at,
		    used - at - round8(old)) == 0);
		break;
	}
	/* What is not used any more is empty again */
	end = ADVFS_R16(c->used);
	for (i = end; i < sizeof(before) && zeros; i++)
		FUZZ_CHECK(!c->recs[i]);
	(void)walk(c, false);
}

/* The library and the text have to agree about the cell */
static bool
compare(const advfs5_cell_t *c, uint32_t bs,
    const struct advfs5_cell_owner *owner, uint32_t *n)
{
	enum advfs5_cell_state state, want;
	struct advfs5_cell_pos pos;
	struct cell slow;
	uint32_t type, i;

	state = advfs5_cell_check(c, bs, owner, &type);
	FUZZ_CHECK(advfs5_cell_strstate(state)[0] != '\0');
	want = slow_check(c, bs, owner, &slow);
	if (want == ADVFS5_CELL_REC_VALUE)
		FUZZ_CHECK(state >= ADVFS5_CELL_USED && type <= 12);
	else
		FUZZ_CHECK(state == want);
	/* These may be asked about any cell */
	*n = walk(c, state == ADVFS5_CELL_OK && c->kind);
	if (state != ADVFS5_CELL_OK)
		return false;
	if (c->kind == ADVFS5_CELL_FREE)
		return true;
	FUZZ_CHECK(type == 0);
	for (i = 0; i < 20; i++) {
		const struct rec *r = find(&slow, i);

		FUZZ_CHECK(advfs5_cellrec_find(c, i) == (r ? r->p : NULL));
	}
	FUZZ_CHECK(advfs5_cell_access(c) == slow_access(c, &slow));
	if (c->next) {
		FUZZ_CHECK(advfs5_cell_pos(bs, ADVFS_R64(c->next), &pos));
		FUZZ_CHECK(pos.cell < 128 && pos.vd >= 1 && pos.vd <= 255);
		FUZZ_CHECK(advfs5_cell_addr(pos.vd, pos.blk, pos.cell) ==
		    ADVFS_R64(c->next));
	}
	return true;
}

/* Every number in the cell, one more and one less */
static void
each(const advfs5_cell_t *c, uint32_t bs)
{
	static const uint8_t how[] = { (32 + 1) << 2, (32 - 1) << 2 };
	const uint32_t used = ADVFS_R16(c->used);
	struct fuzz_field f;
	advfs5_cell_t other;
	uint32_t i, n;

	if (used > ADVFS5_CELL_ROOM)
		return;
	for (f.len = 1; f.len <= 8; f.len *= 2) {
		for (f.off = 0; f.off < 40 + used; f.off += f.len) {
			for (i = 0; i < 2; i++) {
				struct fuzz_in in = { &how[i], 1 };

				other = *c;
				fuzz_hit(&in, &other, &f);
				(void)compare(&other, bs, NULL, &n);
			}
		}
	}
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct fuzz_in in = { data, size };
	uint8_t marks = fuzz_u8(&in);
	uint32_t bs = fuzz_blk_size(marks), n, i;
	struct advfs5_cell_owner owner;
	advfs5_cell_t *c;
	bool ok;

	if (in.n < sizeof(*c))
		return 0;
	c = (advfs5_cell_t *)fuzz_alloc(sizeof(*c));
	memcpy(c, in.p, sizeof(*c));
	in.p += sizeof(*c);
	in.n -= sizeof(*c);
	owner.file = ADVFS_R64(c->file);
	owner.fileset = ADVFS_R64(c->fileset);
	owner.reuse = ADVFS_R32(c->reuse);
	owner.place = ADVFS_R16(c->place);
	file_entry(owner.file, bs);
	if (marks & DAMAGE) {
		places(&in, bs);
		for (i = 1 + fuzz_u8(&in) % 3; i; i--)
			damage(c, &in);
		/* The damage can also be a cell of another file */
		if (!(marks & OTHER)) {
			owner.file = ADVFS_R64(c->file);
			owner.fileset = ADVFS_R64(c->fileset);
			owner.reuse = ADVFS_R32(c->reuse);
			owner.place = ADVFS_R16(c->place);
		}
	}

	if (marks & EACH)
		each(c, bs);
	ok = compare(c, bs, marks & NO_OWNER ? NULL : &owner, &n);
	if (!ok || c->kind == ADVFS5_CELL_FREE)
		goto out;
	for (i = 0; i < 16 && in.n; i++) {
		change(c, &in, n);
		n = walk(c, false);
	}
out:
	free(c);
	return 0;
}
