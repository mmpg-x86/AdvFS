/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_cell.c -- cells of version 5, and where files are
 */

#include "advfs/advfs_compat.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"

#define NSEC		1000000000U
#define MAX_SIZE	0x7FFFFFFFFFFFFFFFULL
#define HDR		((uint32_t)sizeof(advfs5_cellrec_t))

/* ------------------------------------------------------------------ */
/* Places                                                             */
/* ------------------------------------------------------------------ */

uint32_t
advfs5_per_blk(uint32_t blk_size, uint32_t size)
{
	return (blk_size - (uint32_t)sizeof(advfs5_blk_t)) / size;
}

uint32_t
advfs5_cells_per_blk(uint32_t blk_size)
{
	uint32_t n = advfs5_per_blk(blk_size, ADVFS5_CELL_SIZE);

	/* The address has room for that many */
	return n < ADVFS5_CELL_MAX_PER_BLK ? n : ADVFS5_CELL_MAX_PER_BLK;
}

uint32_t
advfs5_group_blks(uint32_t blk_size)
{
	return advfs5_per_blk(blk_size, 1) * 8;
}

bool
advfs5_is_map(uint32_t blk_size, uint64_t blk)
{
	uint32_t rem;

	advfs_div64(blk, advfs5_group_blks(blk_size), &rem);
	return rem == 0;
}

uint64_t
advfs5_filenum_blk(uint32_t blk_size, uint64_t file, uint32_t *entry)
{
	uint64_t k = advfs_div64(file,
	    advfs5_per_blk(blk_size, sizeof(advfs5_filenum_t)), entry);
	uint32_t rem;

	/* The first block of each group is its map */
	return k + advfs_div64(k, advfs5_group_blks(blk_size) - 1, &rem) + 1;
}

uint64_t
advfs5_cell_addr(uint32_t vd, uint64_t blk, uint32_t cell)
{
	if (blk >> ADVFS5_CELL_BLK_BITS || cell >= ADVFS5_CELL_MAX_PER_BLK)
		return 0;
	return advfs5_addr(vd, blk << ADVFS5_CELL_BITS | cell);
}

bool
advfs5_cell_pos(uint32_t blk_size, uint64_t addr, struct advfs5_cell_pos *pos)
{
	if (!advfs5_addr_valid(addr))
		return false;
	pos->vd = advfs5_addr_vd(addr);
	pos->blk = advfs5_addr_blk(addr) >> ADVFS5_CELL_BITS;
	pos->cell = (uint32_t)addr & (ADVFS5_CELL_MAX_PER_BLK - 1);
	return pos->cell < advfs5_cells_per_blk(blk_size) &&
	    !advfs5_is_map(blk_size, pos->blk);
}

/* ------------------------------------------------------------------ */
/* Pieces                                                             */
/* ------------------------------------------------------------------ */

bool
advfs5_extent_get(const advfs5_extent_t *e, uint64_t end, uint32_t blk_size,
    struct advfs5_extent *x)
{
	uint64_t at = ADVFS_R64(e->at), addr = at & ADVFS5_EXT_ADDR;
	uint32_t rem;

	x->off = ADVFS_R64(e->off);
	if (end > advfs_div64(MAX_SIZE, blk_size, &rem) + 1 || x->off >= end)
		return false;
	x->len = end - x->off;
	x->blk = advfs5_addr_blk(addr);
	x->vd = advfs5_addr_vd(addr);
	x->unwritten = (at & ADVFS5_EXT_UNWRITTEN) != 0;
	if (at & ADVFS5_EXT_HOLE)
		return at == ADVFS5_EXT_HOLE;
	return (at & ~(ADVFS5_EXT_ADDR | ADVFS5_EXT_UNWRITTEN)) == 0 &&
	    advfs5_addr_valid(addr) &&
	    x->blk + x->len <= ADVFS5_ADDR_BLK_MASK + 1;
}

/* ------------------------------------------------------------------ */
/* Owners                                                             */
/* ------------------------------------------------------------------ */

/* The owner decides which records there can be */
enum role {
	ROLE_NONE,		/* no such owner */
	ROLE_FILE,
	ROLE_FIXED,		/* a file of the filesystem itself */
	ROLE_DIRECTORY,		/* of the files of a fileset */
	ROLE_VOLUME,
	ROLE_FS,
};

static enum role
role_of(uint64_t fileset, uint64_t file)
{
	uint64_t vd = file >> 8;

	if (fileset) {
		if (fileset > ADVFS5_MAX_FILESET || file < ADVFS5_FILE_ROOT)
			return ROLE_NONE;
		return ROLE_FILE;
	}
	if (file > ADVFS5_DIRECTORY_FILE(0) &&
	    file <= ADVFS5_DIRECTORY_FILE(ADVFS5_MAX_FILESET))
		return ROLE_DIRECTORY;
	if (vd == 0 || vd > ADVFS5_MAX_VD)
		return ROLE_NONE;
	switch (file & 0xFF) {
	case ADVFS5_FIXED_CELLS:
	case ADVFS5_FIXED_BITMAP:
	case ADVFS5_FIXED_SUMMARY:
		return ROLE_FIXED;
	case ADVFS5_FIXED_WORK:
	case ADVFS5_FIXED_FILESETS:
		return vd == 1 ? ROLE_FIXED : ROLE_NONE;
	case ADVFS5_FIXED_VOLUME:
		return ROLE_VOLUME;
	case ADVFS5_FIXED_FS:
		return vd == 1 ? ROLE_FS : ROLE_NONE;
	}
	return ROLE_NONE;
}

#define BIT_OF(type)	(1U << (type))
#define ONE_FORM	(BIT_OF(ADVFS5_CR_EXTENTS) | BIT_OF(ADVFS5_CR_ROOT))

/* Records that can be in a cell, as bits */
static uint32_t
allowed(enum role role, bool first)
{
	const uint32_t file = BIT_OF(ADVFS5_CR_FILE) | ONE_FORM;
	const uint32_t vols = BIT_OF(ADVFS5_CR_VOLS);
	const uint32_t any = BIT_OF(ADVFS5_CR_DATA) | BIT_OF(ADVFS5_CR_ATTR);

	switch (role) {
	case ROLE_FILE:
		return first ? file | any : any | BIT_OF(ADVFS5_CR_ATTR_MORE);
	case ROLE_FIXED:
		return first ? file : 0;
	case ROLE_DIRECTORY:
		return first ? file | BIT_OF(ADVFS5_CR_FILESET) : 0;
	case ROLE_VOLUME:
		return first ? BIT_OF(ADVFS5_CR_VOLUME) |
		    BIT_OF(ADVFS5_CR_RESERVED) : 0;
	case ROLE_FS:
		return first ? BIT_OF(ADVFS5_CR_FS) | vols : vols;
	case ROLE_NONE:
		break;
	}
	return 0;
}

/* Those that have to be in its first cell */
static uint32_t
needed(enum role role)
{
	switch (role) {
	case ROLE_FILE:
	case ROLE_FIXED:
		return BIT_OF(ADVFS5_CR_FILE);
	case ROLE_DIRECTORY:
		return BIT_OF(ADVFS5_CR_FILE) | BIT_OF(ADVFS5_CR_FILESET);
	case ROLE_VOLUME:
		return BIT_OF(ADVFS5_CR_VOLUME);
	case ROLE_FS:
		return BIT_OF(ADVFS5_CR_FS) | BIT_OF(ADVFS5_CR_VOLS);
	case ROLE_NONE:
		break;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Records                                                            */
/* ------------------------------------------------------------------ */

static uint32_t
round8(uint32_t len)
{
	return (len + 7) & ~7U;
}

/* The record at byte off, or NULL if there is no whole one */
static const advfs5_cellrec_t *
rec_at(const advfs5_cell_t *c, uint32_t off)
{
	uint32_t used = ADVFS_R16(c->used), len;
	const advfs5_cellrec_t *r;

	if (used > ADVFS5_CELL_ROOM || off + HDR > used)
		return NULL;
	r = (const advfs5_cellrec_t *)(c->recs + off);
	len = ADVFS_R16(r->len);
	return len < HDR || round8(len) > used - off ? NULL : r;
}

const advfs5_cellrec_t *
advfs5_cellrec_next(const advfs5_cell_t *c, const advfs5_cellrec_t *prev)
{
	uint32_t off = 0;

	if (prev)
		off = (uint32_t)((const uint8_t *)prev - c->recs) +
		    round8(ADVFS_R16(prev->len));
	return rec_at(c, off);
}

static bool
is_known(const advfs5_cellrec_t *r)
{
	uint32_t type = ADVFS_R16(r->type);

	return type >= ADVFS5_CR_FILE && type <= ADVFS5_CR_RESERVED &&
	    r->version == ADVFS5_CR_VERSION;
}

const void *
advfs5_cellrec_find(const advfs5_cell_t *c, uint32_t type)
{
	const advfs5_cellrec_t *r = NULL;

	while ((r = advfs5_cellrec_next(c, r)) != NULL)
		if (ADVFS_R16(r->type) == type && is_known(r))
			return r + 1;
	return NULL;
}

/* A name with zeros up to its end */
static bool
name_valid(const uint8_t *name, uint32_t size, bool can_be_empty)
{
	uint32_t i = 0;

	while (i < size && name[i])
		i++;
	if (i == 0 && !can_be_empty)
		return false;
	while (i < size && !name[i])
		i++;
	return i == size;
}

static bool
file_valid(const advfs5_file_t *f)
{
	switch (ADVFS_R16(f->mode) >> ADVFS5_FT_SHIFT) {
	case ADVFS5_FT_FIFO:
	case ADVFS5_FT_CHR:
	case ADVFS5_FT_DIR:
	case ADVFS5_FT_BLK:
	case ADVFS5_FT_REG:
	case ADVFS5_FT_LNK:
	case ADVFS5_FT_SOCK:
		break;
	default:
		return false;
	}
	return ADVFS_R64(f->size) <= MAX_SIZE &&
	    ADVFS_R32(f->atime_ns) < NSEC && ADVFS_R32(f->mtime_ns) < NSEC &&
	    ADVFS_R32(f->ctime_ns) < NSEC && ADVFS_R32(f->btime_ns) < NSEC;
}

/* A list with n entries and the end */
static bool
list_valid(const advfs5_extent_t *e, uint32_t n, uint32_t blk_size)
{
	struct advfs5_extent x;
	uint32_t i;

	if (n == 0 || e[0].off || e[n].at)
		return false;
	for (i = 0; i < n; i++)
		if (!advfs5_extent_get(&e[i], ADVFS_R64(e[i + 1].off),
		    blk_size, &x))
			return false;
	return true;
}

static bool
root_valid(const advfs5_root_t *t)
{
	return advfs5_addr_valid(ADVFS_R64(t->root)) && t->height != 0 &&
	    t->height <= ADVFS5_TREE_MAX_HEIGHT &&
	    t->type == ADVFS5_TREE_EXTENTS && t->count != 0;
}

/* The list of the blocks of a value, or as much of it as is in this cell. There
 * are no holes in it. */
static enum advfs5_cell_state
attr_list_check(const advfs5_extent_t *e, uint32_t len, uint32_t value,
    uint32_t blk_size, bool goes_on)
{
	uint32_t i, n = len / (uint32_t)sizeof(*e);
	uint64_t blks = (value + blk_size - 1) / blk_size;
	struct advfs5_extent x;

	if (n == 0 || len % sizeof(*e))
		return ADVFS5_CELL_REC_LEN;
	if (e[0].off)
		return ADVFS5_CELL_REC_VALUE;
	for (i = 0; i < n; i++) {
		bool last = i == n - 1;

		if (last && i && !e[i].at)
			return ADVFS_R64(e[i].off) == blks ? ADVFS5_CELL_OK :
			    ADVFS5_CELL_REC_VALUE;
		/* Where the last one here ends is in the next cell */
		if (!advfs5_extent_get(&e[i], last ? blks :
		    ADVFS_R64(e[i + 1].off), blk_size, &x) ||
		    x.vd == 0 || x.unwritten || x.off + x.len > blks)
			return ADVFS5_CELL_REC_VALUE;
	}
	return goes_on ? ADVFS5_CELL_OK : ADVFS5_CELL_REC_LEN;
}

/* len bytes are after the 8 bytes of the record. The value or its list goes on
 * in the next cell if it is not complete, so nothing can follow. */
static enum advfs5_cell_state
attr_check(const advfs5_attr_t *a, uint32_t len, uint32_t blk_size,
    bool goes_on)
{
	const uint8_t *name = (const uint8_t *)(a + 1);
	uint32_t i, n, value;

	if (len < sizeof(*a))
		return ADVFS5_CELL_REC_LEN;
	n = round8(a->name_len);
	value = ADVFS_R32(a->value_len);
	if (len - sizeof(*a) < n)
		return ADVFS5_CELL_REC_LEN;
	len -= (uint32_t)sizeof(*a) + n;
	if (a->space < ADVFS5_ATTR_USER || a->space > ADVFS5_ATTR_ACL_DEFAULT ||
	    (a->name_len == 0) != (a->space >= ADVFS5_ATTR_ACL) ||
	    (ADVFS_R16(a->flags) & ~ADVFS5_ATTR_BLKS) ||
	    value > ADVFS5_ATTR_MAX_VALUE)
		return ADVFS5_CELL_REC_VALUE;
	for (i = 0; i < n; i++)
		if ((name[i] != 0) != (i < a->name_len))
			return ADVFS5_CELL_REC_VALUE;
	if (ADVFS_R16(a->flags) & ADVFS5_ATTR_BLKS)
		return attr_list_check((const advfs5_extent_t *)(const void *)
		    (name + n), len, value, blk_size, goes_on);
	return len > value || (len < value && !goes_on) ?
	    ADVFS5_CELL_REC_LEN : ADVFS5_CELL_OK;
}

static enum advfs5_cell_state
vols_check(const advfs5_vols_t *v, uint32_t len, bool first)
{
	const advfs5_vol_t *e = (const advfs5_vol_t *)(v + 1);
	uint32_t i, n, last = 0;

	if (len < sizeof(*v))
		return ADVFS5_CELL_REC_LEN;
	n = ADVFS_R16(v->count);
	if (n == 0 || n > ADVFS5_VOLS_PER_REC ||
	    len != sizeof(*v) + n * sizeof(*e))
		return ADVFS5_CELL_REC_LEN;
	for (i = 0; i < n; i++, e++) {
		uint32_t vd = ADVFS_R16(e->vd_index);
		uint32_t state = ADVFS_R16(e->state);

		if (vd <= last || vd > ADVFS5_MAX_VD ||
		    state < ADVFS5_VOL_IN_USE || state > ADVFS5_VOL_REMOVING ||
		    !e->blk_cnt || !e->member)
			return ADVFS5_CELL_REC_VALUE;
		last = vd;
	}
	/* Volume 1 is always there, and comes first, in the first cell. Entry n
	 * cannot have a number below n + 1. */
	n = ADVFS_R16(v->first);
	last = ADVFS_R16(((const advfs5_vol_t *)(v + 1))->vd_index);
	if ((n == 0) != first || (n == 0) != (last == 1) || n >= last)
		return ADVFS5_CELL_REC_VALUE;
	return ADVFS5_CELL_OK;
}

/* A record of a known type and version. goes_on: it is the last one, and
 * another cell follows. */
static enum advfs5_cell_state
rec_check(const advfs5_cell_t *c, const advfs5_cellrec_t *r, uint32_t blk_size,
    bool goes_on)
{
	/* Of the records that always have the same length */
	static const uint8_t fixed[] = {
		[ADVFS5_CR_FILE] = sizeof(advfs5_file_t),
		[ADVFS5_CR_ROOT] = sizeof(advfs5_root_t),
		[ADVFS5_CR_FILESET] = sizeof(advfs5_fileset_t),
		[ADVFS5_CR_VOLUME] = sizeof(advfs5_volume_t),
		[ADVFS5_CR_FS] = sizeof(advfs5_fs_t),
		[ADVFS5_CR_RESERVED] = sizeof(advfs5_reserved_t),
	};
	const uint32_t ext = (uint32_t)sizeof(advfs5_extent_t);
	const void *p = r + 1;
	uint32_t type = ADVFS_R16(r->type), len = ADVFS_R16(r->len) - HDR;
	uint32_t off, max;
	bool ok = true;

	if (fixed[type] && len != fixed[type])
		return ADVFS5_CELL_REC_LEN;

	switch (type) {
	case ADVFS5_CR_FILE:
		ok = file_valid(p);
		break;
	case ADVFS5_CR_EXTENTS:
		if (len % ext || len < 2 * ext)
			return ADVFS5_CELL_REC_LEN;
		ok = list_valid(p, len / ext - 1, blk_size);
		break;
	case ADVFS5_CR_ROOT:
		ok = root_valid(p);
		break;
	case ADVFS5_CR_DATA:
	case ADVFS5_CR_ATTR_MORE:
		if (len <= sizeof(advfs5_part_t))
			return ADVFS5_CELL_REC_LEN;
		len -= (uint32_t)sizeof(advfs5_part_t);
		off = ADVFS_R32(((const advfs5_part_t *)p)->off);
		max = type == ADVFS5_CR_DATA ? ADVFS5_DATA_MAX :
		    ADVFS5_ATTR_MAX_VALUE;
		ok = off < max && len <= max - off;
		break;
	case ADVFS5_CR_ATTR:
		return attr_check(p, len, blk_size, goes_on);
	case ADVFS5_CR_FILESET:
		ok = name_valid(((const advfs5_fileset_t *)p)->name, 64,
		    false);
		break;
	case ADVFS5_CR_VOLUME: {
		const advfs5_volume_t *v = p;

		ok = ADVFS_R16(v->vd_index) == ADVFS_R64(c->file) >> 8 &&
		    v->member;
		break;
	}
	case ADVFS5_CR_FS: {
		const advfs5_fs_t *f = p;
		uint32_t n = ADVFS_R16(f->nr_vols);

		ok = f->next_member && n != 0 && n <= ADVFS5_MAX_VD &&
		    ADVFS_R32(f->btime_ns) < NSEC &&
		    name_valid(f->name, 64, true);
		break;
	}
	case ADVFS5_CR_VOLS:
		return vols_check(p, len, c->kind == ADVFS5_CELL_FIRST);
	}
	return ok ? ADVFS5_CELL_OK : ADVFS5_CELL_REC_VALUE;
}

/* ------------------------------------------------------------------ */
/* Cells                                                              */
/* ------------------------------------------------------------------ */

/* Is this part of the contents inside of a file of this size, which is tiny? */
static bool
data_fits(const advfs5_part_t *p, uint64_t size)
{
	const advfs5_cellrec_t *r = (const advfs5_cellrec_t *)
	    (const void *)p - 1;
	uint32_t len = ADVFS_R16(r->len) - HDR - (uint32_t)sizeof(*p);

	/* The sum is checked before, see rec_check() */
	return size <= ADVFS5_DATA_MAX && ADVFS_R32(p->off) + len <= size;
}

/* The records of a first cell agree with each other. False if not, or if type
 * is missing. */
static bool
forms_agree(const advfs5_cell_t *c, uint32_t *type)
{
	const advfs5_file_t *f = advfs5_cellrec_find(c, ADVFS5_CR_FILE);
	const advfs5_root_t *root = advfs5_cellrec_find(c, ADVFS5_CR_ROOT);
	const advfs5_extent_t *list = advfs5_cellrec_find(c,
	    ADVFS5_CR_EXTENTS);
	const void *data = advfs5_cellrec_find(c, ADVFS5_CR_DATA);
	uint64_t count = 0;
	uint32_t ft;

	/* It has a newer version */
	if (!f)
		return true;
	ft = ADVFS_R16(f->mode) >> ADVFS5_FT_SHIFT;
	if (list) {
		const advfs5_cellrec_t *r = (const advfs5_cellrec_t *)
		    (const void *)list - 1;

		*type = ADVFS5_CR_EXTENTS;
		count = (ADVFS_R16(r->len) - HDR) / sizeof(*list) - 1;
	} else if (root) {
		*type = ADVFS5_CR_ROOT;
		count = ADVFS_R64(root->count);
	}
	if (list || root) {
		if (data || (list && root) || (ft != ADVFS5_FT_REG &&
		    ft != ADVFS5_FT_DIR && ft != ADVFS5_FT_LNK))
			return false;
	} else if (data && ft != ADVFS5_FT_REG && ft != ADVFS5_FT_LNK) {
		*type = ADVFS5_CR_DATA;
		return false;
	}
	if (data && !data_fits(data, ADVFS_R64(f->size))) {
		*type = ADVFS5_CR_DATA;
		return false;
	}
	/* A newer version of one of them can have pieces too */
	*type = ADVFS5_CR_FILE;
	return count == ADVFS_R64(f->extents) ||
	    (!list && !root && advfs5_cell_access(c) != ADVFS5_READ_WRITE);
}

enum advfs5_cell_state
advfs5_cell_check(const advfs5_cell_t *c, uint32_t blk_size,
    const struct advfs5_cell_owner *owner, uint32_t *type)
{
	uint64_t file = ADVFS_R64(c->file), fileset = ADVFS_R64(c->fileset);
	uint32_t used = ADVFS_R16(c->used), off, seen = 0, place, here;
	bool first = c->kind == ADVFS5_CELL_FIRST;
	const advfs5_cellrec_t *r;
	struct advfs5_cell_pos pos;
	enum role role;

	*type = 0;
	if (c->kind > ADVFS5_CELL_MORE)
		return ADVFS5_CELL_BAD_KIND;
	if (c->kind == ADVFS5_CELL_FREE)
		return owner ? ADVFS5_CELL_IS_FREE : ADVFS5_CELL_OK;

	role = role_of(fileset, file);
	if (role == ROLE_NONE || (owner && (fileset != owner->fileset ||
	    file != owner->file || ADVFS_R32(c->reuse) != owner->reuse)))
		return ADVFS5_CELL_OWNER;
	place = ADVFS_R16(c->place);
	if (first != (place == 0) || (owner && place != owner->place))
		return ADVFS5_CELL_PLACE;
	if (c->next && !advfs5_cell_pos(blk_size, ADVFS_R64(c->next), &pos))
		return ADVFS5_CELL_NEXT;

	if (used > ADVFS5_CELL_ROOM || used % 8)
		return ADVFS5_CELL_USED;
	here = allowed(role, first);
	for (off = 0; off < used; off += round8(ADVFS_R16(r->len))) {
		enum advfs5_cell_state state;
		uint32_t t;

		*type = 0;
		r = rec_at(c, off);
		if (!r)
			return ADVFS5_CELL_USED;
		t = ADVFS_R16(r->type);
		if (t < ADVFS5_CR_FILE || t > ADVFS5_CR_RESERVED)
			continue;
		*type = t;
		/* There can be more than one of these two */
		if (!(here & BIT_OF(t)) || (seen & BIT_OF(t) &&
		    t != ADVFS5_CR_DATA && t != ADVFS5_CR_ATTR) ||
		    ((t == ADVFS5_CR_FILE || t == ADVFS5_CR_ATTR_MORE) && off))
			return ADVFS5_CELL_REC_PLACE;
		seen |= BIT_OF(t);
		if (!is_known(r))
			continue;
		state = rec_check(c, r, blk_size, c->next && off +
		    round8(ADVFS_R16(r->len)) == used);
		if (state != ADVFS5_CELL_OK)
			return state;
	}
	if (first) {
		uint32_t missing = needed(role) & ~seen;

		for (*type = 0; missing; missing >>= 1, (*type)++)
			if (missing & 1)
				return ADVFS5_CELL_REC_PLACE;
		if (!forms_agree(c, type))
			return ADVFS5_CELL_REC_VALUE;
	}
	*type = 0;
	return ADVFS5_CELL_OK;
}

/* A newer record of a type that the file cannot be used without, whatever it
 * says itself */
static bool
is_vital(const advfs5_cellrec_t *r)
{
	uint32_t type = ADVFS_R16(r->type);

	return type >= ADVFS5_CR_FILE && type <= ADVFS5_CR_RESERVED &&
	    type != ADVFS5_CR_ATTR && type != ADVFS5_CR_ATTR_MORE;
}

enum advfs5_access
advfs5_cell_access(const advfs5_cell_t *c)
{
	enum role role = role_of(ADVFS_R64(c->fileset), ADVFS_R64(c->file));
	enum advfs5_access access = ADVFS5_READ_WRITE;
	const advfs5_cellrec_t *r = NULL;
	const advfs5_file_t *f = advfs5_cellrec_find(c, ADVFS5_CR_FILE);
	const advfs5_fileset_t *s = advfs5_cellrec_find(c, ADVFS5_CR_FILESET);

	if ((f && (ADVFS_R32(f->flags) & ~ADVFS5_FL_KNOWN)) ||
	    (s && (ADVFS_R32(s->flags) & ~ADVFS5_FSET_KNOWN)))
		access = ADVFS5_READ_ONLY;
	while ((r = advfs5_cellrec_next(c, r)) != NULL) {
		if (is_known(r))
			continue;
		if (role == ROLE_VOLUME || role == ROLE_FS || is_vital(r))
			return ADVFS5_REFUSE;
		switch (r->unknown) {
		case ADVFS5_UNKNOWN_KEEP:
			break;
		case ADVFS5_UNKNOWN_READ:
			access = ADVFS5_READ_ONLY;
			break;
		default:
			return ADVFS5_REFUSE;
		}
	}
	return access;
}

const char *
advfs5_cell_strstate(enum advfs5_cell_state state)
{
	static const char *const text[ADVFS5_CELL_STATES] = {
		[ADVFS5_CELL_OK] = "ok",
		[ADVFS5_CELL_BAD_KIND] = "unknown kind of cell",
		[ADVFS5_CELL_IS_FREE] = "free",
		[ADVFS5_CELL_OWNER] = "belongs to another file",
		[ADVFS5_CELL_PLACE] = "another place in the chain",
		[ADVFS5_CELL_NEXT] = "impossible address of the next cell",
		[ADVFS5_CELL_USED] = "the records do not fit",
		[ADVFS5_CELL_REC_PLACE] = "a record is missing or cannot be there",
		[ADVFS5_CELL_REC_LEN] = "a record has a wrong length",
		[ADVFS5_CELL_REC_VALUE] = "a record has an impossible value",
	};

	return (unsigned int)state < ADVFS5_CELL_STATES ? text[state] :
	    "unknown";
}
