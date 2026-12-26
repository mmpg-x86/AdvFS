/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_check.c -- whether a filesystem of version 5 is as it should be
 *
 * Written from the design of the format and not from the code that makes such
 * volumes, so that an error in one of them shows up.
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods5_file.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"
#include "advfs5_crc.h"
#include "advfs5_folder.h"
#include "advfs5_index.h"

#include "advfs5_check.h"
#include "advfs5_fs.h"
#include "advfs5_space.h"
#include "advfs5_spare.h"
#include "advfs_dom.h"

#define MAX_LINES	1000U	/* more errors are only counted */
#define SEEN		0x80U	/* a file has this cell */
#define UNREAD		0x40U	/* its block is damaged, or it is */

/* An entry of a folder */
struct place {
	uint64_t	 addr;		/* of the block, or 0 */
	uint32_t	 off;
	uint32_t	 len;		/* of the entry */
};

/* A file of a fileset, by its number */
#define QUOTAS		3U	/* in the order of their files and marks */

struct file {
	uint64_t	 parent;
	uint32_t	 parent_reuse;
	uint32_t	 reuse;
	uint32_t	 nlink;		/* what the record says */
	uint32_t	 seen;		/* names that lead to it */
	uint8_t		 type;		/* 0: there is none, or it is bad */
	bool		 used;		/* the number */
	bool		 work;		/* it is in the list to be deleted */
	bool		 looked;	/* was_folder() knows the answer */
	bool		 folder;	/* which is this */
	bool		 told;		/* and it was printed */
	bool		 lost;		/* nothing leads to it */
	bool		 empty;		/* a folder or symbolic link whose
					 * contents are gone */
	uint64_t	 cell;		/* address of the first one */
	/* Whose it is, for the quotas */
	bool		 counted;
	uint32_t	 id[QUOTAS];	/* user, group and project */
	uint64_t	 blks;
	/* For a folder */
	struct place	 name;		/* the only one, or none */
	uint64_t	 in;		/* the folder with the name */
	uint32_t	 in_reuse;
	uint64_t	 walk;		/* the last one that came by */
	uint64_t	 up;		/* what ".." says, or 0 */
	uint32_t	 up_reuse;
	uint32_t	 up_off;	/* that entry, in block up_blk */
	uint64_t	 up_blk;	/* address */
	uint64_t	 index;		/* blocks of its index */
	uint64_t	 gone;		/* the same, if a repair drops it */
	char		*inside;	/* one of its names, if the record says
					 * that it has none itself */
	bool		 compare;	/* the index with the names */
};

/* An entry in the list of unfinished work */
struct work {
	advfs5_work_t	 e;		/* file is 0 when it was looked at */
	uint64_t	 blk;		/* address */
	uint32_t	 off;
};

/* A good first cell, and whose it is */
struct owned {
	uint64_t	 fileset, file;
	uint32_t	 reuse;
	uint64_t	 addr;
};

struct fileset {
	uint64_t	 num;
	struct file	*file;
	uint64_t	 nfile;
	uint64_t	 blks, count;
	uint64_t	 gone;		/* of blks, in indexes that are dropped
					 * by a repair */
	uint32_t	 flags;		/* ADVFS5_FSET_ */
	uint32_t	 off;		/* quotas to turn off */
	const char	*who;
};

/* A block of a tree in use that begins with key 0 */
struct tree_first {
	uint64_t	 addr;
	uint64_t	 fileset, file;
	uint32_t	 reuse;
};

/* Blocks with more than one owner */
struct shared {
	uint32_t	 vd;
	uint64_t	 blk, len;
};

#define MAX_SHARED	64U	/* of these the owners are printed */
#define FILE_MEM	330U	/* bytes of memory for a file with one name */

struct check {
	advfs5_view_t	 fs;
	advfs5_check_res_t *res;
	FILE		*out;
	int		 rc;		/* the first error that is no damage */
	uint64_t	 lines;
	uint64_t	 size[ADVFS5_MAX_VD + 1];	/* by the table */
	uint64_t	 absent[ADVFS5_MAX_VD + 1];	/* the same, of one
							 * that is missing */
	uint8_t		*used[ADVFS5_MAX_VD + 1];	/* bits */
	uint8_t		*trees[ADVFS5_MAX_VD + 1];	/* by area */
	uint8_t		*cell[ADVFS5_MAX_VD + 1];	/* kind and SEEN, or
							 * UNREAD */
	struct owned	*first;		/* in the order of owned_cmp() */
	size_t		 nfirst, first_alloc;
	bool		 unread;	/* there can be more of them */
	struct work	*work;
	size_t		 nwork;
	uint8_t		*buf;		/* one block */
	uint8_t		*value;		/* of an attribute */
	uint32_t	 bits;		/* in a block of the bitmap */
	bool		 is_short;	/* by its record a file should have more
					 * blocks than it has */
	bool		 no_bits;	/* a part of a bitmap cannot be read, so
					 * its leaks are not known */
	struct shared	 shared[MAX_SHARED];
	uint32_t	 nshared;
	bool		 more_shared;	/* than have a place there */
	bool		 again;		/* a tree was made again */
	bool		 have_trees;	/* all of these were looked for */
	struct tree_first *tree;
	size_t		 ntree, tree_alloc;
	advfs5_fix_t	*fix;		/* or NULL */
};

/* ------------------------------------------------------------------ */
/* Messages                                                           */
/* ------------------------------------------------------------------ */

static void
say(struct check *ck, const char *kind, const char *fmt, va_list ap)
{
	if (ck->lines++ < MAX_LINES) {
		fprintf(ck->out, "%-7s", kind);
		vfprintf(ck->out, fmt, ap);
		putc('\n', ck->out);
	} else if (ck->lines == MAX_LINES + 1U) {
		fprintf(ck->out, "        (more are only counted)\n");
	}
}

static void
err(struct check *ck, const char *fmt, ...)
{
	va_list ap;

	ck->res->nerr++;
	va_start(ap, fmt);
	say(ck, "[ERR]", fmt, ap);
	va_end(ap);
}

/* More about an error before it */
static void
note(struct check *ck, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	say(ck, "", fmt, ap);
	va_end(ap);
}

/* Not an error */
static void
remark(struct check *ck, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	say(ck, "[NOTE]", fmt, ap);
	va_end(ap);
}

/* An error that does not matter for the rest of the check, as it is known what
 * has to be there */
static void
fixable(struct check *ck, const char *fmt, ...)
{
	va_list ap;

	ck->res->nfix++;
	va_start(ap, fmt);
	say(ck, "[ERR]", fmt, ap);
	va_end(ap);
}

/* The same in files and folders.  patch() tells what repairs it. */
static void
mend(struct check *ck, const char *fmt, ...)
{
	va_list ap;

	ck->res->nfix++;
	ck->res->nmend++;
	va_start(ap, fmt);
	say(ck, "[ERR]", fmt, ap);
	va_end(ap);
}

/* Something else than the free space that a repair makes better, and no
 * error */
static void
stale(struct check *ck, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	say(ck, "[OLD]", fmt, ap);
	va_end(ap);
}

static void
leak(struct check *ck, const char *fmt, ...)
{
	va_list ap;

	ck->res->nleak++;
	va_start(ap, fmt);
	say(ck, "[LEAK]", fmt, ap);
	va_end(ap);
}

static void
old(struct check *ck, const char *fmt, ...)
{
	va_list ap;

	ck->res->nold++;
	va_start(ap, fmt);
	say(ck, "[OLD]", fmt, ap);
	va_end(ap);
}

/* A function of advfs5_fs.h has failed.  True if it has not. */
static bool
fine(struct check *ck, int rc, const char *who)
{
	if (rc == ADVFS_E_OK)
		return true;
	if (rc != ADVFS_E_CORRUPT && rc != ADVFS_E_NOENT &&
	    ck->rc == ADVFS_E_OK)
		ck->rc = rc;
	/* That a volume is missing was said once */
	if (rc != ADVFS_E_NOENT || !ck->res->missing)
		err(ck, "%s: %s", who, ck->fs.why);
	return false;
}

/* The last block of the piece with block blk if it has no blocks here: it can
 * be huge then.  Else blk. */
static uint64_t
no_blocks(const struct check *ck, const advfs5_map_t *map, uint64_t blk)
{
	struct advfs5_extent x;

	return advfs5_map_find(map, blk, &x) && ck->fs.vol[x.vd] == NULL ?
	    x.off + x.len - 1U : blk;
}

/* ------------------------------------------------------------------ */
/* Repairs in files and folders                                       */
/* ------------------------------------------------------------------ */

/* The address of block pos, which was read with this map */
static uint64_t
blk_addr(const advfs5_map_t *map, uint64_t pos)
{
	struct advfs5_extent x;

	if (!advfs5_map_find(map, pos, &x) || x.vd == 0)
		return 0;
	return advfs5_addr(x.vd, x.blk + pos - x.off);
}

/* Write len bytes to byte off of the block, and clear those behind them */
static void
patch(struct check *ck, uint64_t addr, uint32_t off, const void *data,
    uint32_t len, uint32_t clear)
{
	if (ck->fix != NULL && !advfs5_fix_patch(ck->fix, addr, off, data, len,
	    clear))
		ck->rc = ADVFS_E_NOMEM;
}

/* Byte off of the cell with address addr, which was read */
static void
patch_cell(struct check *ck, uint64_t addr, size_t off, const void *data,
    uint32_t len)
{
	struct advfs5_cell_pos pos;

	if (!advfs5_cell_pos(ck->fs.blk_size, addr, &pos))
		return;
	patch(ck, blk_addr(&ck->fs.cells[pos.vd], pos.blk),
	    (uint32_t)(sizeof(advfs5_blk_t) + pos.cell * sizeof(advfs5_cell_t) +
	    off), data, len, 0);
}

/* A field of the file record, which is the first one of the cell */
#define FIELD(field)	(offsetof(advfs5_cell_t, recs) +		\
	sizeof(advfs5_cellrec_t) + offsetof(advfs5_file_t, field))

static void
patch64(struct check *ck, uint64_t cell, size_t off, uint64_t n)
{
	n = ADVFS_W64(n);
	patch_cell(ck, cell, off, &n, sizeof(n));
}

static void
patch32(struct check *ck, uint64_t cell, size_t off, uint32_t n)
{
	n = ADVFS_W32(n);
	patch_cell(ck, cell, off, &n, sizeof(n));
}

/* ------------------------------------------------------------------ */
/* What is in use                                                     */
/* ------------------------------------------------------------------ */

static bool
is_set(const uint8_t *bits, uint64_t n)
{
	return bits[n / 8U] & 1U << n % 8U;
}

static void
add_shared(struct check *ck, uint32_t vd, uint64_t blk)
{
	struct shared *h = &ck->shared[ck->nshared];
	uint32_t i;

	/* A third owner */
	for (i = 0; i < ck->nshared; i++) {
		if (ck->shared[i].vd == vd && blk >= ck->shared[i].blk &&
		    blk - ck->shared[i].blk < ck->shared[i].len)
			return;
	}
	if (ck->nshared > 0 && h[-1].vd == vd && h[-1].blk + h[-1].len == blk) {
		h[-1].len++;
	} else if (ck->nshared < MAX_SHARED) {
		*h = (struct shared){ .vd = vd, .blk = blk, .len = 1 };
		ck->nshared++;
	} else {
		ck->more_shared = true;
	}
}

static void
mark(struct check *ck, uint32_t vd, uint64_t blk, uint64_t len,
    const char *who)
{
	uint8_t *bits = ck->used[vd];
	uint64_t i, first = 0, twice = 0;

	if (bits == NULL) {
		if (ck->absent[vd] == 0)
			err(ck, "%s: it has blocks on volume %u, which there "
			    "is not", who, vd);
		else if (blk >= ck->absent[vd] || len > ck->absent[vd] - blk)
			err(ck, "%s: it has blocks behind the end of volume %u",
			    who, vd);
		return;
	}
	for (i = blk; i < blk + len; i++) {
		/* The header can have a new size already */
		if (i >= ck->size[vd]) {
			err(ck, "%s: volume %u has no block %" PRIu64, who, vd,
			    i);
			return;
		}
		/* A large file has very many of them */
		if (i % 8U == 0 && blk + len - i >= 8U &&
		    ck->size[vd] - i >= 8U && bits[i / 8U] == 0) {
			bits[i / 8U] = 0xff;
			i += 7U;
			continue;
		}
		if (is_set(bits, i)) {
			if (twice++ == 0)
				first = i;
			add_shared(ck, vd, i);
		}
		bits[i / 8U] |= (uint8_t)(1U << i % 8U);
	}
	if (twice > 0)
		err(ck, "%s: %" PRIu64 " blocks have another owner too, the "
		    "first is %" PRIu64 " on volume %u", who, twice, first, vd);
}

/* Returns how many blocks there are, with those of the tree */
static uint64_t
mark_map(struct check *ck, const advfs5_map_t *map, const char *who)
{
	const struct advfs5_extent *x;
	uint64_t n = 0, blk;
	uint32_t vd;
	size_t i;

	for (i = 0; i < map->n; i++) {
		x = &map->x[i];
		if (x->vd == 0)
			continue;
		mark(ck, x->vd, x->blk, x->len, who);
		n += x->len;
	}
	for (i = 0; i < map->ntree; i++) {
		vd = advfs5_addr_vd(map->tree[i]);
		blk = advfs5_addr_blk(map->tree[i]);
		mark(ck, vd, blk, 1, who);
		if (ck->trees[vd] != NULL && blk < ck->fs.vol[vd]->nblk)
			ck->trees[vd][blk / ck->bits] = 1;
	}
	return n + map->ntree;
}

/* The n pieces at e have a value of len bytes, and all of them were read */
static void
see_value(struct check *ck, const advfs5_extent_t *e, uint32_t n, uint32_t len)
{
	const uint32_t size = ck->fs.blk_size;
	advfs5_seen_t *seen = ck->fs.seen;
	advfs5_tail_t *t;
	uint64_t at, blk, k;
	uint32_t i;

	if (seen == NULL || n == 0 || len == 0)
		return;
	if (seen->ntail == seen->tail_alloc) {
		t = realloc(seen->tail, (2U * seen->tail_alloc + 64U) *
		    sizeof(*t));
		if (t == NULL) {
			ck->rc = ADVFS_E_NOMEM;
			return;
		}
		seen->tail = t;
		seen->tail_alloc = 2U * seen->tail_alloc + 64U;
	}
	t = &seen->tail[seen->ntail++];
	for (i = 0; i < n; i++) {
		at = ADVFS_R64(e[i].at) & ADVFS5_EXT_ADDR;
		for (k = 0; k < ADVFS_R64(e[i + 1U].off) - ADVFS_R64(e[i].off);
		    k++) {
			blk = advfs5_addr_blk(at) + k;
			seen->value[advfs5_addr_vd(at)][blk / 8U] |=
			    (uint8_t)(1U << blk % 8U);
			t->vd = advfs5_addr_vd(at);
			t->blk = blk;
		}
	}
	t->len = (len - 1U) % size + 1U;
}

/* The list of an attribute goes on in this cell, which was read */
static void
see_more(struct check *ck, uint64_t addr)
{
	struct advfs5_cell_pos pos;
	uint64_t i;

	if (ck->fs.seen == NULL || !advfs5_cell_pos(ck->fs.blk_size, addr,
	    &pos))
		return;
	i = pos.blk * advfs5_cells_per_blk(ck->fs.blk_size) + pos.cell;
	if (i < ck->fs.seen->nmore[pos.vd])
		ck->fs.seen->more[pos.vd][i / 8U] |= (uint8_t)(1U << i % 8U);
}

/* A file has this cell.  False, with a message, if another one has it too. */
static bool
take_cell(struct check *ck, uint64_t addr, const char *who)
{
	struct advfs5_cell_pos pos;
	uint8_t *kind;

	/* Who reads it finds out that it does not exist */
	if (!advfs5_cell_pos(ck->fs.blk_size, addr, &pos) ||
	    ck->cell[pos.vd] == NULL || pos.blk >= ck->fs.cells[pos.vd].end)
		return true;
	kind = &ck->cell[pos.vd][pos.blk *
	    advfs5_cells_per_blk(ck->fs.blk_size) + pos.cell];
	if (*kind & SEEN) {
		err(ck, "%s: cell %u.%" PRIu64 ".%u has another owner too",
		    who, pos.vd, pos.blk, pos.cell);
		return false;
	}
	*kind |= SEEN;
	return true;
}

/* ------------------------------------------------------------------ */
/* Files of the filesystem itself                                     */
/* ------------------------------------------------------------------ */

/* The map of a group, for the blocks of the file from ck->group on */
struct group {
	uint8_t		*bits;
	uint64_t	 addr;		/* of the map */
	uint64_t	 first;
	bool		 ok;
	const char	*who;
};

static void
group_free(struct group *g)
{
	free(g->bits);
	g->bits = NULL;
}

/* The other value for a bit of the map */
static void
group_flip(struct check *ck, struct group *g, uint64_t bit)
{
	const uint32_t off = (uint32_t)(sizeof(advfs5_blk_t) + bit / 8U);

	g->bits[off] ^= (uint8_t)(1U << bit % 8U);
	patch(ck, g->addr, off, &g->bits[off], 1, 0);
}

/* Block pos of a file with maps.  True if it is not one of them, and then it is
 * in ck->buf. */
static bool
group_block(struct check *ck, struct group *g, const advfs5_map_t *map,
    struct advfs5_blk_owner *owner, uint64_t pos, uint32_t magic)
{
	const bool is_map = advfs5_is_map(ck->fs.blk_size, pos);

	if (g->bits == NULL) {
		g->bits = malloc(ck->fs.blk_size);
		if (g->bits == NULL) {
			ck->rc = ADVFS_E_NOMEM;
			return false;
		}
	}
	owner->magic = is_map ? ADVFS5_BLK_MAP : magic;
	owner->pos = pos;
	if (!is_map)
		return fine(ck, advfs5_fs_block(&ck->fs, map, owner, ck->buf),
		    g->who);
	g->first = pos;
	g->ok = fine(ck, advfs5_fs_block(&ck->fs, map, owner, g->bits),
	    g->who);
	g->addr = blk_addr(map, pos);
	if (g->ok && !is_set(g->bits + sizeof(advfs5_blk_t), 0)) {
		mend(ck, "%s: the map in block %" PRIu64 " calls itself free",
		    g->who, pos);
		group_flip(ck, g, 0);
	}
	return false;
}

/* Whether the map says of block pos that it is full */
static void
group_full(struct check *ck, struct group *g, uint64_t pos, bool full)
{
	if (!g->ok || is_set(g->bits + sizeof(advfs5_blk_t), pos - g->first) ==
	    full)
		return;
	mend(ck, "%s: block %" PRIu64 " is %s, but its map says something "
	    "else", g->who, pos, full ? "full" : "not full");
	group_flip(ck, g, pos - g->first);
}

/* ------------------------------------------------------------------ */
/* Trees                                                              */
/* ------------------------------------------------------------------ */

static bool
add_tree(struct check *ck, uint64_t addr, const advfs5_blk_t *b)
{
	struct tree_first *more;

	if (ck->ntree == ck->tree_alloc) {
		more = realloc(ck->tree, (2U * ck->ntree + 16U) *
		    sizeof(*more));
		if (more == NULL)
			return false;
		ck->tree = more;
		ck->tree_alloc = 2U * ck->ntree + 16U;
	}
	more = &ck->tree[ck->ntree++];
	more->addr = addr;
	more->fileset = ADVFS_R64(b->fileset);
	more->file = ADVFS_R64(b->file);
	more->reuse = ADVFS_R32(b->reuse);
	return true;
}

/* The blocks in use of area i of the volume */
static void
find_in_area(struct check *ck, uint32_t vd, uint64_t i, const uint8_t *bits,
    uint8_t *buf)
{
	const uint32_t size = ck->fs.blk_size;
	const advfs5_blk_t *b = (const void *)buf;
	const advfs5_tree_t *t = (const void *)(b + 1);
	uint32_t bit = 0;
	uint64_t blk;

	while ((bit = advfs5_bits_next(bits, size, bit, true)) < ck->bits) {
		blk = i * ck->bits + bit++;
		if (blk >= ck->fs.vol[vd]->nblk)
			return;
		if (advfs5_fs_raw(&ck->fs, vd, blk, buf) != ADVFS_E_OK ||
		    ADVFS_R32(b->magic) != ADVFS5_BLK_TREE || t->first != 0 ||
		    ADVFS_R16(t->type) == ADVFS5_TREE_NAMES ||
		    advfs5_blk_check(buf, size, ck->fs.vol[vd]->h->meta_uuid,
		    advfs5_addr(vd, blk), NULL) != ADVFS5_BLK_OK)
			continue;
		if (!add_tree(ck, advfs5_addr(vd, blk), b))
			ck->rc = ADVFS_E_NOMEM;
	}
}

/* The file of the cells can be the damaged one, so do not look there.  buf has
 * the fixed cells. */
static void
fixed_map(struct check *ck, uint32_t vd, uint32_t n, const uint8_t *buf,
    advfs5_map_t *map)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(vd, n),
	};
	const advfs5_cell_t *c = (const void *)(buf + sizeof(advfs5_blk_t));
	uint32_t type;

	memset(map, 0, sizeof(*map));
	if (advfs5_cell_check(&c[n], ck->fs.blk_size, &owner, &type) ==
	    ADVFS5_CELL_OK)
		(void)advfs5_fs_map(&ck->fs, &c[n], map);
}

/* Look for them in all areas with trees.  What cannot be read is left out, so
 * there can be too few of them. */
static void
find_trees(struct check *ck, uint32_t vd)
{
	const uint32_t size = ck->fs.blk_size;
	const uint32_t per = advfs5_per_blk(size, sizeof(advfs5_area_t));
	uint8_t *bits = malloc(3U * (size_t)size);
	uint8_t *sum = bits + size;
	const advfs5_area_t *a = (const void *)(sum + sizeof(advfs5_blk_t));
	struct advfs5_blk_owner b = {
		.magic = ADVFS5_BLK_BITMAP,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_BITMAP),
	}, s = {
		.magic = ADVFS5_BLK_SUMMARY,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_SUMMARY),
	};
	advfs5_map_t bitmap, summary;
	bool have = false;
	uint64_t i;

	if (bits == NULL) {
		ck->rc = ADVFS_E_NOMEM;
		return;
	}
	if (advfs5_fs_fixed(&ck->fs, vd, bits) != ADVFS_E_OK) {
		free(bits);
		return;
	}
	fixed_map(ck, vd, ADVFS5_FIXED_BITMAP, bits, &bitmap);
	fixed_map(ck, vd, ADVFS5_FIXED_SUMMARY, bits, &summary);
	for (i = 0; i < bitmap.end && i <= ck->fs.vol[vd]->nblk / ck->bits;
	    i++) {
		b.pos = i;
		s.pos = ADVFS5_SUM_BLK(0) + i / per;
		if (i % per == 0)
			have = advfs5_fs_block(&ck->fs, &summary, &s, sum) ==
			    ADVFS_E_OK;
		if (have && !(ADVFS_R32(a[i % per].flags) & ADVFS5_AREA_TREES))
			continue;
		if (advfs5_fs_block(&ck->fs, &bitmap, &b, bits) == ADVFS_E_OK)
			find_in_area(ck, vd, i, bits, sum + size);
	}
	advfs5_map_free(&bitmap);
	advfs5_map_free(&summary);
	free(bits);
}

/* The tree of the file is damaged.  Make the blocks above the leaves again if
 * that is possible.  No other file may have one of these blocks, which is found
 * out later as always. */
static bool
tree_again(struct check *ck, const advfs5_cell_t *c, const char *who)
{
	const advfs5_root_t *root = advfs5_cellrec_find(c, ADVFS5_CR_ROOT);
	const size_t was = ck->fs.nagain;
	char why[sizeof(ck->fs.why)];
	uint64_t *first;
	size_t i, n = 0;
	uint32_t vd;
	bool ok;

	if (root == NULL || root->height < 2U)
		return false;
	memcpy(why, ck->fs.why, sizeof(why));
	/* Only for the start of the file they have to be found */
	ok = advfs5_fs_tree_again(&ck->fs, c, NULL, 0);
	for (vd = 1; vd <= ADVFS5_MAX_VD && !ok && !ck->have_trees; vd++) {
		if (ck->fs.vol[vd] != NULL)
			find_trees(ck, vd);
	}
	ck->have_trees = ck->have_trees || !ok;
	first = malloc((ck->ntree + 1U) * sizeof(*first));
	if (first == NULL) {
		ck->rc = ADVFS_E_NOMEM;
		return false;
	}
	for (i = 0; i < ck->ntree; i++) {
		if (ck->tree[i].fileset == ADVFS_R64(c->fileset) &&
		    ck->tree[i].file == ADVFS_R64(c->file) &&
		    ck->tree[i].reuse == ADVFS_R32(c->reuse))
			first[n++] = ck->tree[i].addr;
	}
	ok = ok || advfs5_fs_tree_again(&ck->fs, c, first, n);
	free(first);
	memcpy(ck->fs.why, why, sizeof(why));
	if (!ok)
		return false;
	mend(ck, "%s: %s; the blocks below it say what was there", who, why);
	ck->again = true;
	for (i = was; i < ck->fs.nagain; i++) {
		if (ck->fix != NULL && !advfs5_fix_block(ck->fix,
		    ck->fs.again[i].addr, ck->fs.again[i].data,
		    ck->fs.blk_size))
			ck->rc = ADVFS_E_NOMEM;
	}
	return true;
}

/* The same once more, after load_map() */
static int
map_of(struct check *ck, const advfs5_cell_t *c, advfs5_map_t *map)
{
	const int rc = advfs5_fs_map(&ck->fs, c, map);

	return map->whole ? ADVFS_E_OK : rc;
}

/* All pieces of a file.  addr is the address of its cell, or 0 for a fixed
 * one. */
static bool
load_map(struct check *ck, const advfs5_cell_t *c, uint64_t addr,
    advfs5_map_t *map, const char *who)
{
	const advfs5_root_t *root = advfs5_cellrec_find(c, ADVFS5_CR_ROOT);
	int rc = advfs5_fs_map(&ck->fs, c, map);

	if (rc == ADVFS_E_CORRUPT && !map->whole && tree_again(ck, c, who)) {
		advfs5_map_free(map);
		rc = advfs5_fs_map(&ck->fs, c, map);
	}
	if (rc != ADVFS_E_CORRUPT || !map->whole || addr == 0)
		return fine(ck, rc, who);
	/* A cell that is older than the tree, or the other way round */
	if (map->n < ADVFS_R64(root->count))
		ck->is_short = true;
	mend(ck, "%s: %s", who, ck->fs.why);
	patch64(ck, addr, (size_t)((const uint8_t *)&root->count -
	    (const uint8_t *)c), map->n);
	patch64(ck, addr, FIELD(extents), map->n);
	return true;
}

/*
 * The first cell of a metadata file of the filesystem, which has no holes with
 * whole.  False if it has no usable map.  addr is the address of the cell, or 0
 * for a fixed one, whose copy has to change with it.
 */
static bool
meta_file(struct check *ck, const advfs5_cell_t *c, uint64_t addr,
    advfs5_map_t *map, bool whole, const char *who)
{
	void (*const say_it)(struct check *, const char *, ...) =
	    addr == 0 ? err : mend;
	const advfs5_file_t *f = advfs5_cellrec_find(c, ADVFS5_CR_FILE);
	uint64_t n, total = 0;
	uint32_t i;
	size_t k;

	memset(map, 0, sizeof(*map));
	if (advfs5_cell_access(c) != ADVFS5_READ_WRITE || f == NULL) {
		err(ck, "%s: it has something that is not known here", who);
		ck->res->newer = true;
		return false;
	}
	if (!load_map(ck, c, addr, map, who)) {
		advfs5_map_free(map);
		return false;
	}
	n = mark_map(ck, map, who);
	if (ADVFS_R64(f->blks) != n) {
		if (ADVFS_R64(f->blks) > n)
			ck->is_short = true;
		say_it(ck, "%s: it has %" PRIu64 " blocks, and not %" PRIu64,
		    who, n, ADVFS_R64(f->blks));
		if (addr != 0)
			patch64(ck, addr, FIELD(blks), n);
	}
	if (ADVFS_R64(f->size) != map->end * ck->fs.blk_size) {
		if (ADVFS_R64(f->size) > map->end * ck->fs.blk_size)
			ck->is_short = true;
		say_it(ck, "%s: it ends at block %" PRIu64 ", but has %" PRIu64
		    " bytes", who, map->end, ADVFS_R64(f->size));
		if (addr != 0)
			patch64(ck, addr, FIELD(size), map->end *
			    ck->fs.blk_size);
	}
	if (ADVFS_R16(f->mode) >> ADVFS5_FT_SHIFT != ADVFS5_FT_REG)
		err(ck, "%s: it has the type of another file", who);
	for (k = 0; whole && k < map->n; k++) {
		if (map->x[k].vd != 0 && !map->x[k].unwritten)
			continue;
		err(ck, "%s: it has a hole", who);
		advfs5_map_free(map);
		return false;
	}
	/* Or the loops over all of it take years */
	for (i = 1; i <= ADVFS5_MAX_VD; i++)
		total += ck->fs.vol[i] != NULL ? ck->fs.vol[i]->nblk : 0;
	if (whole && map->end > total && !ck->res->missing) {
		err(ck, "%s: it is larger than all volumes", who);
		advfs5_map_free(map);
		return false;
	}
	return true;
}

/* ------------------------------------------------------------------ */
/* Cells                                                              */
/* ------------------------------------------------------------------ */

static int
owned_cmp(const void *pa, const void *pb)
{
	const struct owned *a = pa, *b = pb;

	if (a->fileset != b->fileset)
		return a->fileset < b->fileset ? -1 : 1;
	if (a->file != b->file)
		return a->file < b->file ? -1 : 1;
	if (a->reuse != b->reuse)
		return a->reuse < b->reuse ? -1 : 1;
	return a->addr < b->addr ? -1 : a->addr > b->addr;
}

static bool
add_first(struct check *ck, const advfs5_cell_t *c, uint64_t addr)
{
	struct owned *o;
	size_t n;

	if (ck->nfirst == ck->first_alloc) {
		n = 2U * ck->first_alloc + 256U;
		o = realloc(ck->first, n * sizeof(*o));
		if (o == NULL)
			return false;
		ck->first = o;
		ck->first_alloc = n;
	}
	o = &ck->first[ck->nfirst++];
	o->fileset = ADVFS_R64(c->fileset);
	o->file = ADVFS_R64(c->file);
	o->reuse = ADVFS_R32(c->reuse);
	o->addr = addr;
	return true;
}

/* The first cells of a file with this number, *n of them.  The last one has the
 * highest counter. */
static const struct owned *
find_first(const struct check *ck, uint64_t fileset, uint64_t file, size_t *n)
{
	const struct owned want = { .fileset = fileset, .file = file };
	size_t lo = 0, hi = ck->nfirst, mid;

	while (lo < hi) {
		mid = lo + (hi - lo) / 2U;
		if (owned_cmp(&ck->first[mid], &want) < 0)
			lo = mid + 1U;
		else
			hi = mid;
	}
	for (*n = 0; lo + *n < ck->nfirst && ck->first[lo + *n].fileset ==
	    fileset && ck->first[lo + *n].file == file; )
		++*n;
	/* Without any there is no list */
	return *n > 0 ? &ck->first[lo] : NULL;
}

/* All cells of a volume, for themselves */
/* Whether each record is known.  Also in a cell that nothing leads to. */
static bool
all_known(const advfs5_cell_t *c)
{
	const advfs5_cellrec_t *r = NULL;

	while ((r = advfs5_cellrec_next(c, r)) != NULL) {
		if (!advfs5_cellrec_known(r))
			return false;
	}
	return true;
}

static void
check_cells(struct check *ck, uint32_t vd)
{
	const uint32_t per = advfs5_cells_per_blk(ck->fs.blk_size);
	const advfs5_map_t *map = &ck->fs.cells[vd];
	struct advfs5_blk_owner owner = {
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_CELLS),
	};
	enum advfs5_cell_state state;
	const advfs5_cell_t *c;
	struct group g;
	uint64_t pos;
	uint32_t i, type;
	char who[48];
	bool full;

	snprintf(who, sizeof(who), "cells of volume %u", vd);
	memset(&g, 0, sizeof(g));
	g.who = who;
	if (map->end > ck->fs.vol[vd]->nblk || map->end < 2U) {
		err(ck, "%s: their file cannot be used", who);
		return;
	}
	ck->cell[vd] = calloc((size_t)map->end, per);
	if (ck->cell[vd] == NULL) {
		ck->rc = ADVFS_E_NOMEM;
		return;
	}
	for (pos = 0; pos < map->end; pos++) {
		if (!group_block(ck, &g, map, &owner, pos, ADVFS5_BLK_CELLS)) {
			if (advfs5_is_map(ck->fs.blk_size, pos))
				continue;
			memset(&ck->cell[vd][pos * per], UNREAD, per);
			ck->unread = true;
			continue;
		}
		full = true;
		c = (const void *)(ck->buf + sizeof(advfs5_blk_t));
		for (i = 0; i < per; i++) {
			state = advfs5_cell_check(&c[i], ck->fs.blk_size, NULL,
			    &type);
			if (state != ADVFS5_CELL_OK)
				err(ck, "cell %u.%" PRIu64 ".%u: %s", vd, pos,
				    i, advfs5_cell_strstate(state));
			ck->cell[vd][pos * per + i] = state == ADVFS5_CELL_OK ?
			    c[i].kind : UNREAD;
			if (state != ADVFS5_CELL_OK)
				ck->unread = true;
			else if (c[i].kind != ADVFS5_CELL_FREE &&
			    !all_known(&c[i]))
				ck->res->unknown = true;
			if (state == ADVFS5_CELL_OK && c[i].kind ==
			    ADVFS5_CELL_FIRST && !add_first(ck, &c[i],
			    advfs5_cell_addr(vd, pos, i)))
				ck->rc = ADVFS_E_NOMEM;
			/* The spare fixed ones are not for files */
			if (c[i].kind == ADVFS5_CELL_FREE &&
			    (pos != ADVFS5_FIXED_BLK ||
			    i >= ADVFS5_FIXED_COUNT))
				full = false;
		}
		group_full(ck, &g, pos, full);
	}
	group_free(&g);
}

/* Whether cell i of the block goes on with a file that does not exist.  It says
 * itself whose it is. */
static bool
of_no_file(struct check *ck, uint32_t vd, uint64_t blk, uint32_t i)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_CELLS, .pos = blk,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_CELLS),
	};
	const advfs5_cell_t *c = (const void *)(ck->buf +
	    sizeof(advfs5_blk_t));
	size_t n;

	/* Its first cell can be a damaged one */
	if (ck->unread || advfs5_fs_block(&ck->fs, &ck->fs.cells[vd], &owner,
	    ck->buf) != ADVFS_E_OK || c[i].kind != ADVFS5_CELL_MORE ||
	    c[i].fileset == 0)
		return false;
	(void)find_first(ck, ADVFS_R64(c[i].fileset), ADVFS_R64(c[i].file), &n);
	return n == 0;
}

/* Cells that no file has.  Only when all files were looked at. */
static void
check_lost_cells(struct check *ck, uint32_t vd)
{
	const uint32_t per = advfs5_cells_per_blk(ck->fs.blk_size);
	const uint64_t n = ck->fs.cells[vd].end * per;
	uint64_t i, blk;
	uint32_t k;

	/* They can be of a file or fileset that this program does not
	 * understand.  That was said, and it has not looked at its cells. */
	if (ck->res->newer)
		return;
	for (i = 0; ck->cell[vd] != NULL && i < n; i++) {
		if (ck->cell[vd][i] == ADVFS5_CELL_FREE ||
		    (ck->cell[vd][i] & (SEEN | UNREAD)))
			continue;
		blk = i / per;
		k = (uint32_t)(i % per);
		if (!of_no_file(ck, vd, blk, k)) {
			err(ck, "cell %u.%" PRIu64 ".%u is in use, but nothing "
			    "leads to it", vd, blk, k);
			continue;
		}
		mend(ck, "cell %u.%" PRIu64 ".%u is a part of a file that does "
		    "not exist", vd, blk, k);
		patch(ck, blk_addr(&ck->fs.cells[vd], blk), (uint32_t)(
		    sizeof(advfs5_blk_t) + k * sizeof(advfs5_cell_t)), NULL, 0,
		    sizeof(advfs5_cell_t));
		/* It can have led to blocks */
		ck->is_short = true;
	}
}

/* ------------------------------------------------------------------ */
/* Attributes                                                         */
/* ------------------------------------------------------------------ */

/* An attribute that can go on in the next cell */
struct attr {
	bool		 open;
	bool		 blks;		/* the bytes are a list */
	uint32_t	 len, crc;	/* of the value */
	uint32_t	 got;		/* bytes */
};

/* Read the value of an attribute that has its own blocks */
static uint64_t
attr_blocks(struct check *ck, const struct attr *a, const char *who)
{
	const uint32_t size = ck->fs.blk_size;
	const uint32_t n = a->got / (uint32_t)sizeof(advfs5_extent_t) - 1U;
	const uint64_t blks = (a->len + size - 1U) / size;
	advfs5_extent_t *e = malloc(a->got);
	struct advfs5_extent x;
	uint64_t k, done = 0;
	uint32_t i, len;
	bool ok = true;

	if (e == NULL) {
		ck->rc = ADVFS_E_NOMEM;
		return 0;
	}
	memcpy(e, ck->value, a->got);
	for (i = 0; ok && i < n; i++) {
		if (!advfs5_extent_get(&e[i], ADVFS_R64(e[i + 1U].off), size,
		    &x) || x.vd == 0 || x.unwritten || x.off != done ||
		    x.len > blks - done) {
			err(ck, "%s: wrong list of the blocks of an attribute",
			    who);
			if (ck->fs.seen != NULL)
				ck->fs.seen->nother++;
			free(e);
			return done;
		}
		mark(ck, x.vd, x.blk, x.len, who);
		for (k = 0; ok && k < x.len; k++) {
			ok = fine(ck, advfs5_fs_raw(&ck->fs, x.vd, x.blk + k,
			    ck->buf), who);
			len = a->len - (uint32_t)(done + k) * size;
			if (ok)
				memcpy(ck->value + (done + k) * size, ck->buf,
				    len < size ? len : size);
		}
		done += x.len;
	}
	if (ok && done != blks) {
		err(ck, "%s: an attribute has %" PRIu64 " blocks, and not %"
		    PRIu64, who, done, blks);
		ok = false;
	} else if (ok && advfs5_crc32c(ck->value, a->len) != a->crc) {
		err(ck, "%s: the value of an attribute has a wrong checksum",
		    who);
		ok = false;
	}
	if (ok)
		see_value(ck, e, n, a->len);
	else if (ck->fs.seen != NULL)
		ck->fs.seen->nother++;
	free(e);
	return done;
}

/* Add len bytes, and look whether that is all.  Returns its blocks. */
static uint64_t
attr_add(struct check *ck, struct attr *a, const uint8_t *p, uint32_t len,
    const char *who)
{
	const advfs5_extent_t *e;

	if (len > ADVFS5_ATTR_MAX_VALUE - a->got) {
		a->open = false;
		err(ck, "%s: an attribute is too long", who);
		return 0;
	}
	memcpy(ck->value + a->got, p, len);
	a->got += len;
	if (!a->blks) {
		if (a->got < a->len)
			return 0;
		a->open = false;
		if (a->got > a->len || advfs5_crc32c(ck->value, a->len) !=
		    a->crc)
			err(ck, "%s: the value of an attribute has a wrong "
			    "length or checksum", who);
		return 0;
	}
	if (a->got % sizeof(*e) != 0 || a->got < 2U * sizeof(*e))
		return 0;
	e = (const void *)(ck->value + a->got - sizeof(*e));
	if (e->at != 0)
		return 0;
	a->open = false;
	return attr_blocks(ck, a, who);
}

/* The attributes in a cell.  Returns their blocks. */
static uint64_t
check_attrs(struct check *ck, struct attr *a, const advfs5_cell_t *c,
    const char *who)
{
	const advfs5_cellrec_t *r = NULL;
	const advfs5_attr_t *h;
	const advfs5_part_t *part;
	uint32_t len, name;
	uint64_t n = 0;
	bool more = a->open;

	while ((r = advfs5_cellrec_next(c, r)) != NULL) {
		len = ADVFS_R16(r->len) - (uint32_t)sizeof(*r);
		if (r->version != ADVFS5_CR_VERSION)
			continue;
		if (ADVFS_R16(r->type) == ADVFS5_CR_ATTR_MORE) {
			part = (const void *)(r + 1);
			if (!a->open || ADVFS_R32(part->off) != a->got) {
				err(ck, "%s: a part of an attribute is not "
				    "where it should be", who);
				a->open = more = false;
				continue;
			}
			more = false;
			n += attr_add(ck, a, (const uint8_t *)(part + 1), len -
			    (uint32_t)sizeof(*part), who);
		} else if (ADVFS_R16(r->type) == ADVFS5_CR_ATTR) {
			h = (const void *)(r + 1);
			name = (h->name_len + 7U) & ~7U;
			memset(a, 0, sizeof(*a));
			a->open = true;
			a->blks = ADVFS_R16(h->flags) & ADVFS5_ATTR_BLKS;
			a->len = ADVFS_R32(h->value_len);
			a->crc = ADVFS_R32(h->crc32c);
			n += attr_add(ck, a, (const uint8_t *)(h + 1) + name,
			    len - (uint32_t)sizeof(*h) - name, who);
		}
	}
	if (more && a->open) {
		err(ck, "%s: an attribute does not go on in the next cell",
		    who);
		a->open = false;
	}
	return n;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

/* The contents of a tiny file in this cell */
static void
check_data(struct check *ck, const advfs5_cell_t *c, uint64_t *got,
    const char *who)
{
	const advfs5_cellrec_t *r = NULL;
	const advfs5_part_t *part;

	while ((r = advfs5_cellrec_next(c, r)) != NULL) {
		if (ADVFS_R16(r->type) != ADVFS5_CR_DATA ||
		    r->version != ADVFS5_CR_VERSION)
			continue;
		part = (const void *)(r + 1);
		if (ADVFS_R32(part->off) != *got)
			err(ck, "%s: a part of its contents is missing", who);
		*got = ADVFS_R32(part->off) + ADVFS_R16(r->len) -
		    (uint64_t)sizeof(*r) - sizeof(*part);
	}
}

/* What may be done with the file of this cell.  fsck makes an index again after
 * a change of the folder, so that does not count. */
static enum advfs5_access
access_of(const advfs5_cell_t *cell)
{
	advfs5_cell_t c = *cell;
	const advfs5_cellrec_t *r = advfs5_cellrec_find(&c, ADVFS5_CR_INDEX);

	/* The contents of the record are behind its head */
	if (r != NULL && advfs5_cellrec_known(r - 1))
		advfs5_cellrec_remove(&c, r - 1);
	return advfs5_cell_access(&c);
}

/* The chain of cells behind the first one.  Returns blocks of attributes. */
static uint64_t
check_chain(struct check *ck, const advfs5_cell_t *first, uint64_t *data,
    const char *who)
{
	struct advfs5_cell_owner owner = {
		.fileset = ADVFS_R64(first->fileset),
		.file = ADVFS_R64(first->file),
		.reuse = ADVFS_R32(first->reuse),
	};
	advfs5_cell_t c = *first;
	struct attr a;
	uint64_t n = 0, addr;

	memset(&a, 0, sizeof(a));
	for (;;) {
		if (access_of(&c) != ADVFS5_READ_WRITE &&
		    !ck->res->newer) {
			ck->res->newer = true;
			err(ck, "%s: it has something that is not known here",
			    who);
		}
		check_data(ck, &c, data, who);
		n += check_attrs(ck, &a, &c, who);
		if (c.next == 0)
			break;
		addr = ADVFS_R64(c.next);
		owner.place++;
		/* A cell is only taken once, so this ends */
		if (!take_cell(ck, addr, who) || !fine(ck,
		    advfs5_fs_cell(&ck->fs, addr, &owner, &c), who))
			return n;
		if (a.open && a.blks)
			see_more(ck, addr);
	}
	if (a.open)
		err(ck, "%s: the end of an attribute is missing", who);
	return n;
}

/* ------------------------------------------------------------------ */
/* The index of a folder                                              */
/* ------------------------------------------------------------------ */

/* The first cell of the folder without the record, which means nothing there */
static void
remove_index(struct check *ck, const advfs5_cell_t *was, uint64_t addr,
    const advfs5_root_t *root)
{
	const uint8_t *from = (const uint8_t *)was;
	advfs5_cell_t c = *was;
	const size_t at = (size_t)((const uint8_t *)root - from) -
	    sizeof(advfs5_cellrec_t);
	const uint8_t *to = (const uint8_t *)&c;
	size_t i, n;

	advfs5_cellrec_remove(&c, (const void *)(to + at));
	for (i = 0; i < sizeof(c); i += n) {
		n = sizeof(c) - i < 16U ? sizeof(c) - i : 16U;
		if (memcmp(to + i, from + i, n) != 0)
			patch_cell(ck, addr, i, to + i, (uint32_t)n);
	}
}

/*
 * The index gets empty, and is marked as not kept up, so that the next pass can
 * free its blocks and then make it again.  They still count as those of the
 * folder now.  Without the mark in the header there must be no index at all.
 */
static void
drop_index(struct check *ck, struct fileset *s, struct file *file,
    const advfs5_cell_t *c, const advfs5_root_t *root, uint64_t blks,
    uint64_t gone)
{
	const size_t at = (size_t)((const uint8_t *)root - (const uint8_t *)c);
	const advfs5_root_t new = {
		.type = ADVFS5_TREE_NAMES, .hash = ADVFS5_HASH_SIPHASH_2_4,
		.state = ADVFS5_INDEX_OLD,
	};

	if (ADVFS_R64(ck->fs.vol[1]->h->ro_compat) & ADVFS5_RO_COMPAT_INDEX) {
		patch_cell(ck, file->cell, at, &new, 16);
		patch_cell(ck, file->cell, at + 16U, (const uint8_t *)&new +
		    16U, sizeof(new) - 16U);
	} else {
		remove_index(ck, c, file->cell, root);
	}
	patch64(ck, file->cell, FIELD(blks), blks - gone);
	file->gone = gone;
	s->gone += gone;
}

static bool
index_seen(advfs5_seen_t *seen, const struct advfs5_folder_at *x)
{
	struct advfs5_folder_at *more;

	if (seen->nindex == seen->index_alloc) {
		more = realloc(seen->index, (2U * seen->nindex + 16U) *
		    sizeof(*more));
		if (more == NULL)
			return false;
		seen->index = more;
		seen->index_alloc = 2U * seen->nindex + 16U;
	}
	seen->index[seen->nindex++] = *x;
	return true;
}

/*
 * The blocks of the index, and what can be wrong with it without a look at the
 * names.  n blocks of the folder are known before, and *blks says how many it
 * should have.  Returns how many the index has.  If its tree is damaged, that
 * is the rest of *blks.
 */
static uint64_t
see_index(struct check *ck, struct fileset *s, struct file *file,
    const advfs5_cell_t *c, uint64_t n, uint64_t blks, const char *who)
{
	const advfs5_root_t *root = advfs5_cellrec_find(c, ADVFS5_CR_INDEX);
	const bool may = ADVFS_R64(ck->fs.vol[1]->h->ro_compat) &
	    ADVFS5_RO_COMPAT_INDEX;
	const struct advfs5_folder_at x = {
		.fileset = s->num, .file = ADVFS_R64(c->file),
		.cell = file->cell, .reuse = ADVFS_R32(c->reuse),
	};
	advfs5_names_t ix;
	uint64_t nblk;
	uint32_t vd;
	size_t i;
	int rc;

	if (root == NULL)
		return 0;
	if (ck->fs.seen != NULL && !index_seen(ck->fs.seen, &x))
		ck->rc = ADVFS_E_NOMEM;
	rc = advfs5_fs_index(&ck->fs, c, root, &ix);
	for (i = 0; i < ix.ntree; i++) {
		vd = advfs5_addr_vd(ix.tree[i]);
		mark(ck, vd, advfs5_addr_blk(ix.tree[i]), 1, who);
		if (ck->trees[vd] != NULL && advfs5_addr_blk(ix.tree[i]) <
		    ck->fs.vol[vd]->nblk)
			ck->trees[vd][advfs5_addr_blk(ix.tree[i]) / ck->bits] =
			    1;
	}
	nblk = ix.ntree;
	if (rc == ADVFS_E_CORRUPT && blks > n + nblk)
		nblk = blks - n;
	if (rc != ADVFS_E_OK && rc != ADVFS_E_CORRUPT) {
		(void)fine(ck, rc, who);
	} else if (!may) {
		fixable(ck, "%s: it has an index, but the header says that no "
		    "folder has one", who);
		ck->res->nindex++;
		drop_index(ck, s, file, c, root, n + nblk, nblk);
	} else if (rc == ADVFS_E_CORRUPT) {
		fixable(ck, "%s: its index: %s", who, ck->fs.why);
		ck->res->nindex++;
		drop_index(ck, s, file, c, root, n + nblk, nblk);
	} else if (root->state != ADVFS5_INDEX_GOOD) {
		stale(ck, "%s: its index is not kept up any more", who);
		if (nblk > 0) {
			ck->res->nstale++;
			drop_index(ck, s, file, c, root, n + nblk, nblk);
		} else {
			ck->res->nempty++;
			if (ck->fix != NULL && !advfs5_fix_index(ck->fix, &x))
				ck->rc = ADVFS_E_NOMEM;
		}
	} else if (ix.n != ADVFS_R64(root->count)) {
		fixable(ck, "%s: its index has %zu names, and not %" PRIu64,
		    who, ix.n, ADVFS_R64(root->count));
		ck->res->nindex++;
		drop_index(ck, s, file, c, root, n + nblk, nblk);
	} else {
		file->compare = file->nlink > 0;
		file->index = nblk;
	}
	advfs5_names_free(&ix);
	return nblk;
}

/* Does the index have the names in l, and no others? */
static void
compare_index(struct check *ck, struct fileset *s, struct file *file,
    const advfs5_cell_t *c, advfs5_names_t *l, const char *who)
{
	const advfs5_root_t *root = advfs5_cellrec_find(c, ADVFS5_CR_INDEX);
	const char *why;
	advfs5_names_t ix;

	/* Another kind of hash is for a later program */
	if (root->hash != ADVFS5_HASH_SIPHASH_2_4)
		return;
	if (advfs5_fs_index(&ck->fs, c, root, &ix) != ADVFS_E_OK) {
		(void)fine(ck, ADVFS_E_IO, who);	/* it was good before */
		advfs5_names_free(&ix);
		return;
	}
	why = advfs5_names_differ(&ix, l);
	advfs5_names_free(&ix);
	if (why == NULL)
		return;
	fixable(ck, "%s: its index: %s", who, why);
	ck->res->nindex++;
	drop_index(ck, s, file, c, root, file->blks, file->index);
}

/* Quotas are not files of anybody */
static bool
is_counted(uint64_t num)
{
	return num == ADVFS5_FILE_ROOT || num >= ADVFS5_FILE_FIRST;
}

static void
count_file(struct check *ck, struct fileset *s, uint64_t num, uint8_t type,
    uint64_t blks)
{
	if (!is_counted(num))
		return;
	s->file[num].counted = true;
	s->file[num].blks = blks;
	s->count++;
	s->blks += blks;
	if (type == ADVFS5_FT_REG)
		ck->res->nfile++;
	else if (type == ADVFS5_FT_DIR)
		ck->res->nfolder++;
	else
		ck->res->nother++;
}

static void
check_file(struct check *ck, struct fileset *s, uint64_t num, uint64_t addr)
{
	struct file *file = &s->file[num];
	const struct advfs5_cell_owner owner = {
		.fileset = s->num, .file = num, .reuse = file->reuse,
	};
	uint64_t blks, n, data = 0, size;
	const advfs5_file_t *f;
	advfs5_map_t map;
	advfs5_cell_t c;
	char who[80];
	bool ok;

	snprintf(who, sizeof(who), "file %" PRIu64 " of fileset %" PRIu64, num,
	    s->num);
	file->used = true;
	file->cell = addr;
	if (!take_cell(ck, addr, who) ||
	    !fine(ck, advfs5_fs_cell(&ck->fs, addr, &owner, &c), who))
		return;
	f = advfs5_cellrec_find(&c, ADVFS5_CR_FILE);
	if (f == NULL) {
		err(ck, "%s: it has a newer version", who);
		ck->res->newer = true;
		return;
	}
	size = ADVFS_R64(f->size);
	blks = ADVFS_R64(f->blks);
	file->type = (uint8_t)(ADVFS_R16(f->mode) >> ADVFS5_FT_SHIFT);
	file->nlink = ADVFS_R32(f->nlink);
	file->parent = ADVFS_R64(f->parent);
	file->parent_reuse = ADVFS_R32(f->parent_reuse);
	file->id[0] = ADVFS_R32(f->uid);
	file->id[1] = ADVFS_R32(f->gid);
	file->id[2] = ADVFS_R32(f->project);

	ok = load_map(ck, &c, addr, &map, who);
	n = mark_map(ck, &map, who);
	/* No module writes a target like this, and nothing can check it */
	if (file->type == ADVFS5_FT_LNK && map.n > 0 && ck->fs.seen != NULL)
		ck->fs.seen->nother++;
	n += check_chain(ck, &c, &data, who);
	n += see_index(ck, s, file, &c, n, blks, who);
	if (ok && blks != n) {
		if (blks > n)
			ck->is_short = true;
		mend(ck, "%s: it has %" PRIu64 " blocks, and not %" PRIu64, who,
		    n, blks);
		patch64(ck, addr, FIELD(blks), n - file->gone);
		blks = n;
	}
	if (data > 0 && data != size) {
		mend(ck, "%s: it has %" PRIu64 " bytes, and not %" PRIu64, who,
		    data, size);
		patch64(ck, addr, FIELD(size), data);
		size = data;
	}
	if (num >= ADVFS5_FILE_USRQUOTA && num <= ADVFS5_FILE_PRJQUOTA &&
	    file->type != ADVFS5_FT_REG)
		err(ck, "%s: a quota that is not a regular file", who);
	/* Its blocks can be gone already if it is being deleted */
	if (file->type == ADVFS5_FT_LNK)
		file->empty = size == 0 || size > ADVFS5_DATA_MAX ||
		    (ok && data == 0 && map.n == 0);
	else if (file->type == ADVFS5_FT_DIR)
		file->empty = ok && map.end == 0;
	if (file->type == ADVFS5_FT_LNK && file->empty && file->nlink > 0)
		err(ck, "%s: a symbolic link without a right target", who);
	if (file->type == ADVFS5_FT_DIR && file->empty && file->nlink > 0) {
		err(ck, "%s: a folder with 0 blocks and %" PRIu64 " bytes", who,
		    size);
	} else if (file->type == ADVFS5_FT_DIR && ok &&
	    size != map.end * ck->fs.blk_size) {
		if (size > map.end * ck->fs.blk_size)
			ck->is_short = true;
		mend(ck, "%s: a folder with %" PRIu64 " blocks and %" PRIu64
		    " bytes", who, map.end, size);
		patch64(ck, addr, FIELD(size), map.end * ck->fs.blk_size);
	}
	count_file(ck, s, num, file->type, blks);
	advfs5_map_free(&map);
}

/* ------------------------------------------------------------------ */
/* Folders                                                            */
/* ------------------------------------------------------------------ */

struct name {
	const uint8_t	*name;		/* a byte with the length, and then the
					 * name */
	size_t		 nr;
	uint64_t	 file;
	struct place	 at;
};

/* All names of a folder */
struct names {
	uint8_t		*mem;
	size_t		 len, alloc;
	struct name	*name;
	size_t		 n, name_alloc;
};

static bool
same_name(const struct name *a, const struct name *b)
{
	return a->name[0] == b->name[0] &&
	    memcmp(a->name + 1, b->name + 1, a->name[0]) == 0;
}

static int
name_cmp(const void *pa, const void *pb)
{
	const struct name *a = pa, *b = pb;
	int c = a->name[0] != b->name[0] ? (int)a->name[0] - b->name[0] :
	    memcmp(a->name + 1, b->name + 1, a->name[0]);

	return c != 0 ? c : a->nr < b->nr ? -1 : a->nr > b->nr;
}

static bool
name_add(struct names *l, const advfs5_dirent_t *e, const struct place *at)
{
	const uint8_t len = e->name_len;
	struct name *more;
	uint8_t *mem;

	if (l->n == l->name_alloc) {
		more = realloc(l->name, (2U * l->n + 64U) * sizeof(*more));
		if (more == NULL)
			return false;
		l->name = more;
		l->name_alloc = 2U * l->n + 64U;
	}
	if (l->alloc - l->len < len + 1U) {
		mem = realloc(l->mem, 2U * l->alloc + 4096U);
		if (mem == NULL)
			return false;
		l->mem = mem;
		l->alloc = 2U * l->alloc + 4096U;
	}
	l->mem[l->len] = len;
	memcpy(l->mem + l->len + 1U, e + 1, len);
	l->len += len + 1U;
	l->name[l->n].nr = l->n;
	l->name[l->n].file = ADVFS_R64(e->file);
	l->name[l->n++].at = *at;
	return true;
}

/* For a message */
static const char *
name_str(const uint8_t *name, uint8_t len)
{
	static char buf[4U * ADVFS5_NAME_MAX + 8U];

	return advfs_name_str((const char *)name, len, buf, sizeof(buf));
}

/* Make this entry a free one with the same length */
static void
drop_name(struct check *ck, const struct place *at)
{
	const uint8_t none[2] = { 0, 0 };

	patch(ck, at->addr, at->off, NULL, 0, offsetof(advfs5_dirent_t, len));
	patch(ck, at->addr, at->off + (uint32_t)offsetof(advfs5_dirent_t,
	    name_len), none, sizeof(none), at->len -
	    (uint32_t)sizeof(advfs5_dirent_t));
}

static const char *
type_str(uint8_t type)
{
	return type == ADVFS5_FT_REG ? "regular file" :
	    type == ADVFS5_FT_DIR ? "folder" :
	    type == ADVFS5_FT_LNK ? "symbolic link" : "special file";
}

#define FOLDER_BLKS	16U	/* to look at */

/* Whether a file that does not say that it is a folder has a block of its own
 * folder.  Only for files with another error: its owner can write that, too. */
static bool
was_folder(struct check *ck, struct fileset *s, uint64_t num)
{
	struct file *f = &s->file[num];
	const struct advfs5_cell_owner cell = {
		.fileset = s->num, .file = num, .reuse = f->reuse,
	};
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FOLDER, .fileset = s->num, .file = num,
		.reuse = f->reuse,
	};
	struct advfs5_extent x;
	advfs5_map_t map;
	advfs5_cell_t c;
	uint64_t addr;
	uint8_t *buf;
	int rc;

	if (f->type == ADVFS5_FT_DIR || f->looked)
		return f->folder;
	f->looked = true;
	buf = malloc(ck->fs.blk_size);
	if (buf == NULL) {
		ck->rc = ADVFS_E_NOMEM;
		return false;
	}
	memset(&map, 0, sizeof(map));
	rc = advfs5_fs_cell(&ck->fs, f->cell, &cell, &c);
	if (rc == ADVFS_E_OK)
		rc = map_of(ck, &c, &map);
	for (; rc == ADVFS_E_OK && !f->folder && owner.pos < FOLDER_BLKS;
	    owner.pos++) {
		if (!advfs5_map_find(&map, owner.pos, &x))
			break;
		addr = blk_addr(&map, owner.pos);
		if (addr == 0 || x.unwritten)
			continue;
		rc = advfs5_fs_raw(&ck->fs, x.vd, advfs5_addr_blk(addr), buf);
		/* The number of the change does not count */
		f->folder = rc == ADVFS_E_OK && advfs5_blk_check(buf,
		    ck->fs.blk_size, ck->fs.vol[x.vd]->h->meta_uuid, addr,
		    &owner) == ADVFS5_BLK_OK;
	}
	/* What is damaged was found before, but not what cannot be read */
	if (rc != ADVFS_E_CORRUPT)
		(void)fine(ck, rc, s->who);
	advfs5_map_free(&map);
	free(buf);
	return f->folder;
}

static void
said_folder(struct check *ck, struct fileset *s, uint64_t num)
{
	if (s->file[num].told)
		return;
	s->file[num].told = true;
	err(ck, "%s: file %" PRIu64 " is a %s, but has blocks of a folder",
	    s->who, num, type_str(s->file[num].type));
}

/* The first one of two equal names stays, because that is what a mount finds */
static void
names_check(struct check *ck, struct fileset *s, struct names *l,
    const char *who)
{
	const struct name *n = l->name;
	struct file *f;
	size_t i, off;

	if (l->n == 0)
		return;
	for (i = off = 0; i < l->n; i++) {
		l->name[i].name = l->mem + off;
		off += l->mem[off] + 1U;
	}
	qsort(l->name, l->n, sizeof(*n), name_cmp);
	for (i = 1; i < l->n; i++) {
		if (!same_name(&n[i - 1U], &n[i]))
			continue;
		mend(ck, "%s: the name \"%s\" is there twice, the second one "
		    "is that of file %" PRIu64, who, name_str(n[i].name + 1,
		    n[i].name[0]), n[i].file);
		drop_name(ck, &n[i].at);
		f = &s->file[n[i].file];
		f->seen--;
		if (f->name.addr == n[i].at.addr && f->name.off == n[i].at.off)
			f->name.addr = 0;
	}
}

/*
 * Folder number num has a name here, and can have none anywhere else.  The one
 * that its record knows wins, or else the first one.  False if this name has to
 * go.
 */
static bool
folder_name(struct check *ck, struct fileset *s, uint64_t num, uint64_t folder,
    const struct place *at, const char *name, const char *who)
{
	const uint32_t reuse = s->file[folder].reuse;
	struct file *f = &s->file[num];

	if (f->name.addr != 0) {
		mend(ck, "%s: \"%s\" is another name of folder %" PRIu64
		    ", which is also in folder %" PRIu64, who, name, num,
		    f->in);
		if (f->parent != folder || f->parent_reuse != reuse ||
		    (f->in == folder && f->in_reuse == reuse)) {
			drop_name(ck, at);
			return false;
		}
		drop_name(ck, &f->name);
		f->seen--;
	}
	f->name = *at;
	f->in = folder;
	f->in_reuse = reuse;
	return true;
}

/* Entry e of the folder, which is at this place.  False if it has to go. */
static bool
check_name(struct check *ck, struct fileset *s, uint64_t folder,
    const struct place *at, const advfs5_dirent_t *e, const char *who)
{
	const uint8_t *name = (const uint8_t *)(e + 1);
	const uint64_t num = ADVFS_R64(e->file);
	struct file *here = &s->file[folder];
	struct file *f = num < s->nfile ? &s->file[num] : NULL;

	/* The check of the block has seen that these are in their place, and
	 * that "." is this folder.  They count when it is known whether the
	 * folder has a name. */
	if (e->name_len == 1 && name[0] == '.')
		return true;
	if (e->name_len == 2 && name[0] == '.' && name[1] == '.') {
		here->up = num;
		here->up_reuse = ADVFS_R32(e->reuse);
		here->up_blk = at->addr;
		here->up_off = at->off;
		return true;
	}
	if (f == NULL || !f->used || ADVFS_R32(e->reuse) != f->reuse) {
		if (f == NULL || !f->used)
			mend(ck, "%s: \"%s\" leads to file %" PRIu64 ", which "
			    "does not exist", who, name_str(name, e->name_len),
			    num);
		else
			mend(ck, "%s: \"%s\" is from another file with the "
			    "number %" PRIu64, who, name_str(name,
			    e->name_len), num);
		drop_name(ck, at);
		return false;
	}
	if (f->type == ADVFS5_FT_DIR && !folder_name(ck, s, num, folder, at,
	    name_str(name, e->name_len), who))
		return false;
	if (here->nlink == 0 && here->inside == NULL) {
		here->inside = strdup(name_str(name, e->name_len));
		if (here->inside == NULL)
			ck->rc = ADVFS_E_NOMEM;
	}
	f->seen++;
	if (f->type == 0)
		return true;	/* it was said that it is bad */
	/* The blocks of a folder show what it is.  Else only one of the two
	 * says that there is a folder or a link, and the names in it or its
	 * target would be lost. */
	if (e->type != f->type && was_folder(ck, s, num)) {
		said_folder(ck, s, num);
	} else if (e->type != f->type && f->type != ADVFS5_FT_DIR &&
	    (f->type != ADVFS5_FT_REG || e->type == ADVFS5_FT_DIR ||
	    e->type == ADVFS5_FT_LNK)) {
		err(ck, "%s: \"%s\" is a %s, but file %" PRIu64 " is a %s",
		    who, name_str(name, e->name_len), type_str(e->type), num,
		    type_str(f->type));
	} else if (e->type != f->type) {
		mend(ck, "%s: \"%s\" has the wrong type", who,
		    name_str(name, e->name_len));
		patch(ck, at->addr, at->off + (uint32_t)offsetof(
		    advfs5_dirent_t, type), &f->type, 1, 0);
	}
	return true;
}

/* Bytes of the entry at e, of which there are room, if it can be believed though
 * the block is damaged.  Else 0. */
static uint32_t
good_name(const struct fileset *s, const uint8_t *p, uint32_t room)
{
	const advfs5_dirent_t *e = (const void *)p;
	const uint8_t *name = (const uint8_t *)(e + 1);
	const uint64_t num = ADVFS_R64(e->file);
	uint32_t i, need;

	if (room < sizeof(*e) || num < ADVFS5_FILE_FIRST || num >= s->nfile ||
	    !s->file[num].used || s->file[num].type != e->type ||
	    s->file[num].reuse != ADVFS_R32(e->reuse) || e->name_len == 0)
		return 0;
	need = advfs5_dirent_len(e->name_len);
	if (need > room || ADVFS_R16(e->len) < need ||
	    ADVFS_R16(e->len) % 8U != 0 || ADVFS_R16(e->len) > room ||
	    (name[0] == '.' && (e->name_len == 1 || (e->name_len == 2 &&
	    name[1] == '.'))))
		return 0;
	for (i = 0; i < need - sizeof(*e); i++) {
		if (i < e->name_len ? name[i] == 0 || name[i] == '/' :
		    name[i] != 0)
			return 0;
	}
	return need;
}

/*
 * Make a new block of a folder for the one at addr, which is damaged, with the
 * names that are still good.  It is in ck->buf then.  False if there can be
 * none.
 */
static bool
new_block(struct check *ck, const struct fileset *s, uint64_t addr,
    const struct advfs5_blk_owner *owner, const char *who, const char *why)
{
	const uint32_t size = ck->fs.blk_size;
	const uint32_t start = sizeof(advfs5_blk_t) + sizeof(advfs5_folder_t);
	const uint32_t vd = advfs5_addr_vd(addr);
	const struct file *f = &s->file[owner->file];
	const advfs5_blk_t *h = (const void *)ck->buf;
	const advfs5_dirent_t *e;
	const uint8_t *uuid;
	uint64_t parent = 0;
	uint32_t off, len, n = 0;
	uint8_t *old;
	bool ours;

	if (addr == 0 || ck->fs.vol[vd] == NULL || advfs5_fs_raw(&ck->fs, vd,
	    advfs5_addr_blk(addr), ck->buf) != ADVFS_E_OK)
		return false;
	old = malloc(size);
	if (old == NULL) {
		ck->rc = ADVFS_E_NOMEM;
		return false;
	}
	memcpy(old, ck->buf, size);
	uuid = ck->fs.vol[vd]->h->meta_uuid;
	/* Names of another folder do not belong here */
	ours = memcmp(h->meta_uuid, uuid, sizeof(h->meta_uuid)) == 0 &&
	    ADVFS_R64(h->addr) == addr && advfs5_blk_fits(h, owner) ==
	    ADVFS5_BLK_OK;
	advfs5_blk_init(ck->buf, size, uuid, addr, owner);
	if (owner->pos == 0)
		parent = f->parent < ADVFS5_FILE_FIRST ? ADVFS5_FILE_ROOT :
		    f->parent;
	advfs5_folder_init(ck->buf, size, parent, f->parent_reuse);
	for (off = start; ours && off < size; off += len) {
		len = good_name(s, old + off, size - off);
		if (len == 0) {
			len = 8;
			continue;
		}
		e = (const void *)(old + off);
		if (advfs5_folder_add(ck->buf, size, e + 1, e->name_len,
		    ADVFS_R64(e->file), ADVFS_R32(e->reuse), e->type) != NULL)
			n++;
	}
	free(old);
	mend(ck, "%s: block %" PRIu64 ": %s; %u names in it are good", who,
	    owner->pos, why, n);
	if (ck->fix != NULL && !advfs5_fix_block(ck->fix, addr, ck->buf, size))
		ck->rc = ADVFS_E_NOMEM;
	return true;
}

static void
check_folder(struct check *ck, struct fileset *s, uint64_t num,
    uint64_t at_cell)
{
	const struct advfs5_cell_owner cell = {
		.fileset = s->num, .file = num, .reuse = s->file[num].reuse,
	};
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FOLDER, .fileset = s->num, .file = num,
		.reuse = s->file[num].reuse,
	};
	const advfs5_dirent_t *e;
	enum advfs5_folder_state state;
	struct advfs5_extent x;
	const uint64_t nmend = ck->res->nmend, nerr = ck->res->nerr;
	struct names l;
	advfs5_names_t in;
	struct place p;
	advfs5_map_t map;
	advfs5_cell_t c;
	uint32_t at;
	char who[80], why[sizeof(ck->fs.why)];
	int rc;

	snprintf(who, sizeof(who), "folder %" PRIu64 " of fileset %" PRIu64,
	    num, s->num);
	memset(&l, 0, sizeof(l));
	memset(&in, 0, sizeof(in));
	/* Errors in both were reported with the file */
	if (advfs5_fs_cell(&ck->fs, at_cell, &cell, &c) != ADVFS_E_OK)
		return;
	if (map_of(ck, &c, &map) != ADVFS_E_OK) {
		advfs5_map_free(&map);
		return;
	}
	for (owner.pos = 0; owner.pos < map.end; owner.pos++) {
		p.addr = advfs5_map_find(&map, owner.pos, &x) && !x.unwritten ?
		    blk_addr(&map, owner.pos) : 0;
		rc = advfs5_fs_block(&ck->fs, &map, &owner, ck->buf);
		memcpy(why, ck->fs.why, sizeof(why));
		if (rc != ADVFS_E_OK && (rc != ADVFS_E_CORRUPT ||
		    !new_block(ck, s, p.addr, &owner, who, why))) {
			memcpy(ck->fs.why, why, sizeof(why));
			(void)fine(ck, rc, who);
			owner.pos = no_blocks(ck, &map, owner.pos);
			continue;
		}
		state = advfs5_folder_check(ck->buf, ck->fs.blk_size, &at);
		if (state == ADVFS5_FOLDER_LARGEST) {
			mend(ck, "%s: block %" PRIu64 ": %s", who, owner.pos,
			    advfs5_folder_strstate(state));
			patch(ck, p.addr, 0, NULL, 0, 0);
		} else if (state != ADVFS5_FOLDER_OK) {
			snprintf(why, sizeof(why), "byte %u: %s", at,
			    advfs5_folder_strstate(state));
			if (!new_block(ck, s, p.addr, &owner, who, why)) {
				err(ck, "%s: block %" PRIu64 ": %s", who,
				    owner.pos, why);
				continue;
			}
		}
		e = NULL;
		while ((e = advfs5_dirent_next(ck->buf, ck->fs.blk_size, e)) !=
		    NULL) {
			p.off = (uint32_t)((const uint8_t *)e - ck->buf);
			p.len = ADVFS_R16(e->len);
			if (e->file == 0 || !check_name(ck, s, num, &p, e, who))
				continue;
			if (!name_add(&l, e, &p) || (s->file[num].compare &&
			    !advfs5_names_add(&in, ck->fs.vol[1]->h->hash_seed,
			    e, owner.pos))) {
				ck->rc = ADVFS_E_NOMEM;
				goto out;
			}
		}
	}
	names_check(ck, s, &l, who);
	if (!s->file[num].compare || ck->res->nerr != nerr)
		;
	else if (ck->res->nmend == nmend)
		compare_index(ck, s, &s->file[num], &c, &in, who);
	else
		/* No reader may use it with the repaired names.  The next pass
		 * makes it again. */
		patch_cell(ck, at_cell, (size_t)((const uint8_t *)
		    advfs5_cellrec_find(&c, ADVFS5_CR_INDEX) -
		    (const uint8_t *)&c) + offsetof(advfs5_root_t, state),
		    &(uint8_t){ ADVFS5_INDEX_OLD }, 1);
out:
	advfs5_names_free(&in);
	free(l.mem);
	free(l.name);
	advfs5_map_free(&map);
}

/* ------------------------------------------------------------------ */
/* Filesets                                                           */
/* ------------------------------------------------------------------ */

/* Is this file in the list to be deleted? */
static bool
has_work(const struct check *ck, uint64_t fileset, uint64_t file,
    uint32_t reuse)
{
	size_t i;

	for (i = 0; i < ck->nwork; i++) {
		if (ADVFS_R64(ck->work[i].e.file) == file &&
		    ADVFS_R64(ck->work[i].e.fileset) == fileset &&
		    ADVFS_R16(ck->work[i].e.kind) == ADVFS5_WORK_DELETE &&
		    ADVFS_R32(ck->work[i].e.reuse) == reuse)
			return true;
	}
	return false;
}

/* Whether a folder leads to it.  A folder needs a name, "." and ".." are not
 * enough. */
static bool
has_name(const struct fileset *s, uint64_t num)
{
	const struct file *f = &s->file[num];

	return num == ADVFS5_FILE_ROOT || (f->type == ADVFS5_FT_DIR ?
	    f->name.addr != 0 : f->seen > 0);
}

/* A mount with writes does what the list says, or refuses if it cannot be so.
 * What was looked at is taken from the list. */
static void
check_work(struct check *ck, struct fileset *s)
{
	struct work *w;
	struct file *f;
	uint64_t num;
	uint32_t kind;
	size_t i;
	bool drop;

	for (i = 0; i < ck->nwork; i++) {
		w = &ck->work[i];
		num = ADVFS_R64(w->e.file);
		kind = ADVFS_R16(w->e.kind);
		if (num == 0 || ADVFS_R64(w->e.fileset) != s->num)
			continue;
		w->e.file = 0;
		drop = false;
		f = num < s->nfile ? &s->file[num] : NULL;
		if (f == NULL || !f->used || f->reuse !=
		    ADVFS_R32(w->e.reuse)) {
			if (ck->res->missing)
				continue;
			mend(ck, "%s: file %" PRIu64 " is in the list of "
			    "unfinished work, but does not exist", s->who, num);
			drop = true;
		} else if (f->type == 0) {
			continue;	/* it was said that it is bad */
		} else if (kind == ADVFS5_WORK_DELETE && has_name(s, num)) {
			mend(ck, "%s: file %" PRIu64 " is to be deleted, but "
			    "has %u names", s->who, num, f->seen);
			drop = true;
		} else if (kind == ADVFS5_WORK_TRUNCATE && (!has_name(s, num) ||
		    f->type != ADVFS5_FT_REG)) {
			mend(ck, "%s: file %" PRIu64 " is to be truncated, but "
			    "%s", s->who, num, has_name(s, num) ?
			    "is not a regular file" : "has no name");
			drop = true;
		} else if (kind == ADVFS5_WORK_DELETE && f->work) {
			mend(ck, "%s: file %" PRIu64 " is to be deleted twice",
			    s->who, num);
			drop = true;
		} else if (kind == ADVFS5_WORK_DELETE) {
			f->work = true;
			drop = f->lost;		/* it was said why */
		}
		if (drop)
			patch(ck, w->blk, w->off, NULL, 0, sizeof(w->e));
	}
}

/* What the records of folders say, now that the names of all are known */
static void
check_parents(struct check *ck, struct fileset *s)
{
	struct file *f;
	uint64_t i;

	for (i = ADVFS5_FILE_FIRST; i < s->nfile; i++) {
		f = &s->file[i];
		if (f->name.addr == 0 || (f->parent == f->in &&
		    f->parent_reuse == f->in_reuse))
			continue;
		mend(ck, "%s: folder %" PRIu64 " is in folder %" PRIu64 ", but "
		    "says that it is in folder %" PRIu64, s->who, i, f->in,
		    f->parent);
		f->parent = f->in;
		f->parent_reuse = f->in_reuse;
		patch64(ck, f->cell, FIELD(parent), f->parent);
		patch32(ck, f->cell, FIELD(parent_reuse), f->parent_reuse);
	}
}

/* Folders whose names lead in a circle: one of them loses its name, and is found
 * as one without a name then */
static void
check_circles(struct check *ck, struct fileset *s)
{
	struct file *f;
	uint64_t i, k;

	for (i = ADVFS5_FILE_FIRST; i < s->nfile; i++) {
		/* Each one is passed once, and each name is in a folder */
		for (k = i; s->file[k].walk == 0 && k != ADVFS5_FILE_ROOT &&
		    s->file[k].name.addr != 0; k = s->file[k].in)
			s->file[k].walk = i;
		f = &s->file[k];
		if (f->walk != i || k == ADVFS5_FILE_ROOT || f->name.addr == 0)
			continue;
		mend(ck, "%s: folder %" PRIu64 " is not below the root, but "
		    "below itself", s->who, k);
		drop_name(ck, &f->name);
		f->name.addr = 0;
		f->seen--;
	}
}

/* Is it a file, and nothing leads to it?  One that is being deleted has no name
 * either. */
static bool
is_lost(const struct check *ck, const struct fileset *s, uint64_t num)
{
	const struct file *f = &s->file[num];

	return num >= ADVFS5_FILE_FIRST && f->type != 0 && !has_name(s, num) &&
	    (f->nlink != 0 || f->inside != NULL ||
	    !has_work(ck, s->num, num, f->reuse));
}

/* The entries "." and ".." of all folders, now that the folder with the name of
 * each of them is known */
static void
check_dots(struct check *ck, struct fileset *s)
{
	struct { uint64_t file; uint32_t reuse; } up;
	struct file *f;
	uint64_t i;
	bool wrong;

	for (i = ADVFS5_FILE_ROOT; i < s->nfile; i++) {
		f = &s->file[i];
		if (f->type != ADVFS5_FT_DIR)
			continue;
		/* It gets a new parent */
		f->lost = is_lost(ck, s, i);
		if (f->lost) {
			f->seen++;
			continue;
		}
		wrong = f->up_blk != 0 && (f->up != f->parent ||
		    f->up_reuse != f->parent_reuse);
		/* The check of names has made it right if there is one */
		if (wrong && f->parent != ADVFS5_FILE_ROOT &&
		    f->parent < ADVFS5_FILE_FIRST) {
			err(ck, "folder %" PRIu64 " of fileset %" PRIu64 ": it "
			    "says that it is in file %" PRIu64, i, s->num,
			    f->parent);
		} else if (wrong) {
			mend(ck, "folder %" PRIu64 " of fileset %" PRIu64
			    ": \"..\" leads to file %" PRIu64, i, s->num,
			    f->up);
			up.file = ADVFS_W64(f->parent);
			up.reuse = ADVFS_W32(f->parent_reuse);
			patch(ck, f->up_blk, f->up_off, &up.file,
			    sizeof(up.file), 0);
			patch(ck, f->up_blk, f->up_off + (uint32_t)offsetof(
			    advfs5_dirent_t, reuse), &up.reuse,
			    sizeof(up.reuse), 0);
		}
		/* A folder without a name was deleted while a program had it
		 * open.  The one that it was in can be gone, too, and its
		 * number can have another file. */
		if (!has_name(s, i))
			continue;
		if (f->up_blk == 0)
			continue;	/* its first block is damaged */
		f->seen++;
		if (f->parent < s->nfile && s->file[f->parent].reuse ==
		    f->parent_reuse)
			s->file[f->parent].seen++;
	}
}

/* A file or folder without a name.  Its other errors do not matter: the repair
 * makes what it needs for one new. */
static void
lost_file(struct check *ck, const struct fileset *s, uint64_t num)
{
	const struct file *f = &s->file[num];
	struct advfs5_fix_lost l = {
		.fileset = s->num, .file = num, .cell = f->cell,
		.reuse = f->reuse, .type = f->type,
	};

	/* A name would not make a good folder or link of it */
	if (f->empty) {
		err(ck, "%s: file %" PRIu64 " has no name and no contents, and "
		    "is not in the list of unfinished work", s->who, num);
		return;
	}
	if (f->inside != NULL)
		mend(ck, "%s: folder %" PRIu64 " has no name, but \"%s\" is in "
		    "it", s->who, num, f->inside);
	else if (f->nlink != 0)
		mend(ck, "%s: %s %" PRIu64 " has no name", s->who, f->type ==
		    ADVFS5_FT_DIR ? "folder" : "file", num);
	else
		mend(ck, "%s: file %" PRIu64 " has no name, and is not in the "
		    "list of unfinished work", s->who, num);
	ck->res->nlost++;
	l.nlink = f->type == ADVFS5_FT_DIR ? f->seen + 1U : 1U;
	if (ck->fix != NULL && !advfs5_fix_lost(ck->fix, &l))
		ck->rc = ADVFS_E_NOMEM;
}

/* Whether each file has all its names */
static void
check_links(struct check *ck, struct fileset *s)
{
	struct file *f;
	uint64_t i;

	for (i = ADVFS5_FILE_ROOT; i < s->nfile; i++) {
		f = &s->file[i];
		if (f->type == 0 || (i > ADVFS5_FILE_ROOT &&
		    i < ADVFS5_FILE_FIRST))
			continue;
		if (f->lost || is_lost(ck, s, i)) {
			f->lost = true;
			if (was_folder(ck, s, i))
				said_folder(ck, s, i);
			else
				lost_file(ck, s, i);
		} else if (f->nlink != f->seen && has_name(s, i) &&
		    was_folder(ck, s, i)) {
			said_folder(ck, s, i);
		} else if (f->nlink != f->seen && has_name(s, i)) {
			mend(ck, "%s: file %" PRIu64 " has %u names, and not %u",
			    s->who, i, f->seen, f->nlink);
			patch32(ck, f->cell, FIELD(nlink), f->seen);
		}
	}
}

/* ------------------------------------------------------------------ */
/* Quotas                                                             */
/* ------------------------------------------------------------------ */

static const char *const quota_kind[QUOTAS] = { "user", "group", "project" };

/* What the files of a user, group or project add up to */
struct use {
	uint32_t	 id;
	bool		 seen;		/* the quota has a place for it */
	uint64_t	 files, blks;
};

struct uses {
	struct use	*u;		/* sorted */
	size_t		 n;
	const char	*kind;
};

static int
use_cmp(const void *pa, const void *pb)
{
	const struct use *a = pa, *b = pb;

	return a->id < b->id ? -1 : a->id > b->id;
}

/* The same files are counted for the sums of the fileset */
static bool
count_uses(const struct fileset *s, uint64_t kind, struct uses *l)
{
	const struct file *f;
	size_t n = 0, k = 0;
	uint64_t i;

	l->kind = quota_kind[kind];
	l->n = 0;
	l->u = calloc((size_t)s->count + 1U, sizeof(*l->u));
	if (l->u == NULL)
		return false;
	for (i = 0; i < s->nfile; i++) {
		f = &s->file[i];
		if (!f->counted)
			continue;
		l->u[n].id = f->id[kind];
		l->u[n].files = 1;
		l->u[n++].blks = f->blks;
	}
	if (n == 0)
		return true;
	qsort(l->u, n, sizeof(*l->u), use_cmp);
	for (i = 1; i < n; i++) {
		if (l->u[i].id != l->u[k].id) {
			l->u[++k] = l->u[i];
			continue;
		}
		l->u[k].files++;
		l->u[k].blks += l->u[i].blks;
	}
	l->n = k + 1U;
	return true;
}

/* The first one that is not below id */
static struct use *
find_use(const struct uses *l, uint64_t id)
{
	size_t lo = 0, hi = l->n, mid;

	while (lo < hi) {
		mid = lo + (hi - lo) / 2U;
		if (l->u[mid].id < id)
			lo = mid + 1U;
		else
			hi = mid;
	}
	return l->u + lo;
}

/* Set the use.  The limits stay, but the grace time ends if there is no more
 * than the soft limit.  If it has to start, the next change does that. */
static void
patch_use(struct check *ck, uint64_t addr, uint32_t off,
    const advfs5_quota_t *q, const struct use *u)
{
	const uint64_t blks = ADVFS_W64(u->blks), files = ADVFS_W64(u->files);
	const uint64_t never = 0;

	patch(ck, addr, off + (uint32_t)offsetof(advfs5_quota_t, blks), &blks,
	    sizeof(blks), 0);
	patch(ck, addr, off + (uint32_t)offsetof(advfs5_quota_t, files), &files,
	    sizeof(files), 0);
	if (u->id == 0)		/* these are not ends, but lengths */
		return;
	if (u->blks <= ADVFS_R64(q->blks_soft))
		patch(ck, addr, off + (uint32_t)offsetof(advfs5_quota_t,
		    blks_until), &never, sizeof(never), 0);
	if (u->files <= ADVFS_R64(q->files_soft))
		patch(ck, addr, off + (uint32_t)offsetof(advfs5_quota_t,
		    files_until), &never, sizeof(never), 0);
}

/* Block pos of a quota is in ck->buf, if it is good */
static void
compare_uses(struct check *ck, const struct fileset *s, struct uses *l,
    uint64_t pos, uint64_t addr, bool good)
{
	const uint32_t per = advfs5_per_blk(ck->fs.blk_size,
	    sizeof(advfs5_quota_t));
	const advfs5_quota_t *q = (const void *)(ck->buf +
	    sizeof(advfs5_blk_t));
	struct use none, *u;
	uint64_t id;
	uint32_t i;

	if (pos > UINT32_MAX / per)
		return;
	u = find_use(l, pos * per);
	for (i = 0; i < per && pos * per + i <= UINT32_MAX; i++) {
		id = pos * per + i;
		memset(&none, 0, sizeof(none));
		none.id = (uint32_t)id;
		if (u < l->u + l->n && u->id == id) {
			none = *u;
			u++->seen = true;
		}
		if (!good || (ADVFS_R64(q[i].blks) == none.blks &&
		    ADVFS_R64(q[i].files) == none.files))
			continue;
		fixable(ck, "%s: %s %" PRIu64 " has %" PRIu64 " files with %"
		    PRIu64 " blocks, and not %" PRIu64 " with %" PRIu64
		    " as in the quotas", s->who, l->kind, id, none.files,
		    none.blks, ADVFS_R64(q[i].files), ADVFS_R64(q[i].blks));
		ck->res->nuse++;
		patch_use(ck, addr, (uint32_t)(sizeof(advfs5_blk_t) + i *
		    sizeof(*q)), &q[i], &none);
	}
}

/* A place in the quota that is not there cannot be made here.  Without the mark
 * of the fileset nobody trusts the quota, and turning it on counts again. */
static void
quota_off(struct check *ck, struct fileset *s, uint64_t num)
{
	const uint32_t n = ck->res->noff++;

	s->off |= ADVFS5_FSET_USRQUOTA << (num - ADVFS5_FILE_USRQUOTA);
	if (n < sizeof(ck->res->off) / sizeof(ck->res->off[0])) {
		ck->res->off[n].fileset = s->num;
		ck->res->off[n].file = num;
	}
}

/* Blocks with the use of users, groups or projects.  Many can be missing.  What
 * they say only counts with the mark of the fileset. */
static void
check_quota(struct check *ck, struct fileset *s, uint64_t num, uint64_t addr)
{
	const uint64_t kind = num - ADVFS5_FILE_USRQUOTA;
	const bool compare = (s->flags & (ADVFS5_FSET_USRQUOTA << kind)) &&
	    !ck->res->missing && !ck->res->newer;
	struct uses l = { .u = NULL };
	uint64_t missing = 0, first = 0;
	bool good, all;
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_QUOTA, .fileset = s->num, .file = num,
		.reuse = s->file[num].reuse,
	};
	const struct advfs5_cell_owner cell = {
		.fileset = s->num, .file = num, .reuse = s->file[num].reuse,
	};
	advfs5_map_t map;
	advfs5_cell_t c;
	uint64_t k;
	size_t i;

	if (advfs5_fs_cell(&ck->fs, addr, &cell, &c) != ADVFS_E_OK)
		return;
	if (compare && !count_uses(s, kind, &l)) {
		ck->rc = ADVFS_E_NOMEM;
		return;
	}
	all = map_of(ck, &c, &map) == ADVFS_E_OK;
	if (all) {
		for (i = 0; i < map.n; i++) {
			for (k = 0; map.x[i].vd != 0 && k < map.x[i].len;
			    k++) {
				owner.pos = map.x[i].off + k;
				good = fine(ck, advfs5_fs_block(&ck->fs, &map,
				    &owner, ck->buf), "quotas");
				if (!good && ck->fs.vol[map.x[i].vd] == NULL)
					break;
				if (compare)
					compare_uses(ck, s, &l, owner.pos,
					    blk_addr(&map, owner.pos), good);
			}
		}
	}
	advfs5_map_free(&map);
	for (i = 0; all && i < l.n; i++) {
		if (!l.u[i].seen && missing++ == 0)
			first = l.u[i].id;
	}
	if (missing > 0) {
		mend(ck, "%s: %" PRIu64 " %ss have files and no place in the "
		    "quotas, the first is %" PRIu64, s->who, missing, l.kind,
		    first);
		quota_off(ck, s, num);
	}
	free(l.u);
}

/* Quotas that are on, but have no file */
static void
check_no_quota(struct check *ck, struct fileset *s)
{
	uint64_t num;
	uint32_t i;

	if (ck->res->missing)
		return;
	for (i = 0; i < QUOTAS; i++) {
		num = ADVFS5_FILE_USRQUOTA + i;
		if ((s->flags & (ADVFS5_FSET_USRQUOTA << i)) &&
		    (num >= s->nfile || !s->file[num].used)) {
			mend(ck, "%s: the quotas for %ss are on, but file %"
			    PRIu64 " does not exist", s->who, quota_kind[i],
			    num);
			quota_off(ck, s, num);
		}
	}
}

/* Make room for n entries, of max at most.  *all has *alloc of them. */
static bool
more_entries(advfs5_filenum_t **all, uint64_t *alloc, uint64_t n, uint64_t max)
{
	advfs5_filenum_t *more;

	if (n <= *alloc)
		return true;
	n = n > max / 2U ? max : 2U * n;
	more = realloc(*all, (size_t)n * sizeof(**all));
	if (more == NULL)
		return false;
	*all = more;
	*alloc = n;
	return true;
}

/* Read all entries of a file directory.  Gives the addresses and counters, up to
 * the last block that is good: its size can be damaged, and then it seems to
 * have most of the volume. */
static advfs5_filenum_t *
read_directory(struct check *ck, const advfs5_map_t *map,
    struct advfs5_blk_owner *owner, uint64_t *nfile, const char *who)
{
	const uint32_t per = advfs5_per_blk(ck->fs.blk_size,
	    sizeof(advfs5_filenum_t));
	const advfs5_filenum_t *e;
	advfs5_filenum_t *all;
	struct group g;
	uint64_t pos, n = 0, good = 0, alloc = per;
	uint32_t i, spare;
	bool full;

	all = malloc(per * sizeof(*all));
	if (all == NULL) {
		ck->rc = ADVFS_E_NOMEM;
		return NULL;
	}
	memset(&g, 0, sizeof(g));
	g.who = who;
	for (pos = 0; pos < map->end; pos++) {
		if (advfs5_is_map(ck->fs.blk_size, pos)) {
			(void)group_block(ck, &g, map, owner, pos, 0);
			continue;
		}
		if (!group_block(ck, &g, map, owner, pos, ADVFS5_BLK_FILES)) {
			n += per;
			continue;
		}
		if (!more_entries(&all, &alloc, n + per, map->end * per)) {
			ck->rc = ADVFS_E_NOMEM;
			break;
		}
		for (; good < n; good++)
			all[good] = (advfs5_filenum_t){ .spare = UNREAD };
		good += per;
		e = (const void *)(ck->buf + sizeof(advfs5_blk_t));
		full = true;
		spare = 0;
		for (i = 0; i < per; i++, n++) {
			all[n] = e[i];
			all[n].spare = 0;
			if (e[i].cell != 0 ||
			    ADVFS_R32(e[i].reuse) == ADVFS5_MAX_REUSE)
				continue;
			/* The first numbers are not for all files */
			if (n < ADVFS5_FILE_FIRST)
				spare++;
			else
				full = false;
		}
		if (spare == 0 || !full)
			group_full(ck, &g, pos, full);
	}
	group_free(&g);
	*nfile = good;
	return all;
}

/* Entry i of a file directory leads to cell addr now, or to none */
static void
set_entry(struct check *ck, const advfs5_map_t *map, advfs5_filenum_t *e,
    uint64_t i, uint64_t addr, uint32_t reuse)
{
	uint32_t slot;
	const uint64_t pos = advfs5_filenum_blk(ck->fs.blk_size, i, &slot);

	e[i].cell = ADVFS_W64(addr);
	e[i].reuse = ADVFS_W32(reuse);
	patch(ck, blk_addr(map, pos), (uint32_t)(sizeof(advfs5_blk_t) +
	    slot * sizeof(*e)), &e[i], offsetof(advfs5_filenum_t, spare), 0);
}

/*
 * Each entry of a file directory has to lead to the first cell of its file.  The
 * cell says whose it is, so if the two do not agree, the cell is right.  A file
 * is only given up if there is no cell of it.  fileset is 0 for the directory of
 * filesets.
 */
static void
check_entries(struct check *ck, uint64_t fileset, const advfs5_map_t *map,
    advfs5_filenum_t *e, uint64_t nfile, const char *who)
{
	const struct owned *o;
	struct advfs5_cell_pos pos;
	uint64_t i, addr;
	uint32_t reuse;
	size_t n, k;

	if (ck->res->missing || ck->res->newer)
		return;
	for (i = fileset == 0 ? 1U : ADVFS5_FILE_ROOT; i < nfile; i++) {
		if (e[i].spare == UNREAD)
			continue;
		o = find_first(ck, fileset, fileset == 0 ?
		    ADVFS5_DIRECTORY_FILE(i) : i, &n);
		addr = ADVFS_R64(e[i].cell);
		reuse = ADVFS_R32(e[i].reuse);
		if (addr == 0 && n == 0)
			continue;
		for (k = 0; k < n && (o[k].addr != addr || o[k].reuse !=
		    reuse); k++)
			continue;
		if (k < n)
			continue;
		/* Only if it is known what is there */
		if (advfs5_cell_pos(ck->fs.blk_size, addr, &pos) &&
		    (ck->cell[pos.vd] == NULL ||
		    (pos.blk < ck->fs.cells[pos.vd].end &&
		    ck->cell[pos.vd][pos.blk * advfs5_cells_per_blk(
		    ck->fs.blk_size) + pos.cell] & UNREAD)))
			continue;
		if (n > 0) {
			for (k = 0; k + 1U < n && o[k].reuse != reuse; k++)
				continue;
			(void)advfs5_cell_pos(ck->fs.blk_size, o[k].addr, &pos);
			mend(ck, "%s: file %" PRIu64 " is in cell %u.%" PRIu64
			    ".%u, but its entry %s", who, i, pos.vd, pos.blk,
			    pos.cell, addr == 0 ? "is free" : "does not lead "
			    "there");
			set_entry(ck, map, e, i, o[k].addr, o[k].reuse);
			/* The cell can be older than the entry: then blocks
			 * can be the contents of the newer file */
			if (o[k].reuse != reuse)
				ck->is_short = true;
		} else if (fileset != 0) {
			mend(ck, "%s: the entry of file %" PRIu64 " does not "
			    "lead to a cell of that file", who, i);
			set_entry(ck, map, e, i, 0, reuse);
			/* Blocks can have been its contents */
			ck->is_short = true;
		}
	}
}

static void
check_files(struct check *ck, struct fileset *s, const advfs5_filenum_t *e)
{
	struct file *root = &s->file[ADVFS5_FILE_ROOT];
	uint64_t i;

	for (i = 0; i < s->nfile; i++) {
		s->file[i].reuse = ADVFS_R32(e[i].reuse);
		if (e[i].cell == 0)
			continue;
		if (i < ADVFS5_FILE_ROOT)
			err(ck, "%s: file %" PRIu64 " is in use, and must not",
			    s->who, i);
		else
			check_file(ck, s, i, ADVFS_R64(e[i].cell));
	}
	if (s->nfile > ADVFS5_FILE_ROOT && root->type == ADVFS5_FT_DIR &&
	    (root->parent != ADVFS5_FILE_ROOT ||
	    root->parent_reuse != root->reuse)) {
		mend(ck, "%s: the root folder has a parent", s->who);
		root->parent = ADVFS5_FILE_ROOT;
		root->parent_reuse = root->reuse;
		patch64(ck, root->cell, FIELD(parent), root->parent);
		patch32(ck, root->cell, FIELD(parent_reuse), root->reuse);
	}
	for (i = ADVFS5_FILE_ROOT; i < s->nfile; i++) {
		if (s->file[i].type == ADVFS5_FT_DIR)
			check_folder(ck, s, i, ADVFS_R64(e[i].cell));
		else if (s->file[i].type != 0 && i >= ADVFS5_FILE_USRQUOTA &&
		    i <= ADVFS5_FILE_PRJQUOTA)
			check_quota(ck, s, i, ADVFS_R64(e[i].cell));
	}
	check_no_quota(ck, s);
	if (s->nfile <= ADVFS5_FILE_ROOT || root->type != ADVFS5_FT_DIR)
		err(ck, "%s: there is no root folder", s->who);
	check_parents(ck, s);
	check_circles(ck, s);
	check_dots(ck, s);
	check_links(ck, s);
	check_work(ck, s);
}

static void
check_fileset(struct check *ck, uint64_t num, const advfs5_filenum_t *entry)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_DIRECTORY_FILE(num),
		.reuse = ADVFS_R32(entry->reuse),
	};
	struct advfs5_blk_owner blk = {
		.file = owner.file, .reuse = owner.reuse,
	};
	const advfs5_fileset_t *rec;
	uint64_t sums[2], i;
	uint32_t flags;
	advfs5_filenum_t *e;
	struct fileset s;
	advfs5_map_t map;
	advfs5_cell_t c;
	char who[48];
	bool wrong;

	snprintf(who, sizeof(who), "fileset %" PRIu64, num);
	memset(&s, 0, sizeof(s));
	s.num = num;
	s.who = who;
	if (!take_cell(ck, ADVFS_R64(entry->cell), who) || !fine(ck,
	    advfs5_fs_cell(&ck->fs, ADVFS_R64(entry->cell), &owner, &c), who))
		return;
	if (c.next != 0)
		err(ck, "%s: its cell has another one behind it", who);
	if (!meta_file(ck, &c, ADVFS_R64(entry->cell), &map, true, who))
		return;
	e = read_directory(ck, &map, &blk, &s.nfile, who);
	/* Also without any file there is a place for the root folder */
	s.file = e == NULL ? NULL : calloc((size_t)s.nfile + ADVFS5_FILE_FIRST,
	    sizeof(*s.file));
	if (s.file == NULL) {
		ck->rc = ADVFS_E_NOMEM;
		goto out;
	}
	rec = advfs5_cellrec_find(&c, ADVFS5_CR_FILESET);
	if (rec != NULL)
		s.flags = ADVFS_R32(rec->flags);
	check_entries(ck, num, &map, e, s.nfile, who);
	check_files(ck, &s, e);
	if (s.off != 0) {
		flags = ADVFS_W32(s.flags & ~s.off);
		patch_cell(ck, ADVFS_R64(entry->cell), (size_t)((const uint8_t *)
		    &rec->flags - (const uint8_t *)&c), &flags, sizeof(flags));
	}
	wrong = rec != NULL && (ADVFS_R64(rec->files) != s.count ||
	    ADVFS_R64(rec->blks) != s.blks);
	if (rec != NULL && !ck->res->missing && !ck->res->newer &&
	    (wrong || s.gone > 0)) {
		if (wrong)
			mend(ck, "%s: it has %" PRIu64 " files with %" PRIu64
			    " blocks, and not %" PRIu64 " with %" PRIu64, who,
			    s.count, s.blks, ADVFS_R64(rec->files),
			    ADVFS_R64(rec->blks));
		sums[0] = ADVFS_W64(s.count);
		sums[1] = ADVFS_W64(s.blks - s.gone);
		patch_cell(ck, ADVFS_R64(entry->cell), (size_t)((const uint8_t *)
		    &rec->files - (const uint8_t *)&c), sums, sizeof(sums));
	}
	for (i = 0; i < s.nfile; i++)
		free(s.file[i].inside);
out:
	free(s.file);
	free(e);
	advfs5_map_free(&map);
}

static void
check_filesets(struct check *ck, const advfs5_cell_t *fixed)
{
	static const char who[] = "directory of filesets";
	struct advfs5_blk_owner owner = {
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FILESETS),
	};
	advfs5_filenum_t *e;
	advfs5_map_t map;
	uint64_t i, n = 0;

	if (!meta_file(ck, &fixed[ADVFS5_FIXED_FILESETS], 0, &map, true, who))
		return;
	e = read_directory(ck, &map, &owner, &n, who);
	if (e != NULL)
		check_entries(ck, 0, &map, e, n, who);
	for (i = 0; e != NULL && i < n; i++) {
		if (e[i].cell == 0)
			continue;
		if (i == 0 || i > ADVFS5_MAX_FILESET)
			err(ck, "%s: %" PRIu64 " cannot be a fileset", who, i);
		else
			check_fileset(ck, i, &e[i]);
	}
	for (i = 0; e != NULL && !ck->res->missing && i < ck->nwork; i++) {
		if (ck->work[i].e.file != 0)
			err(ck, "list of unfinished work: file %" PRIu64 " is "
			    "in fileset %" PRIu64 ", which cannot be used",
			    ADVFS_R64(ck->work[i].e.file),
			    ADVFS_R64(ck->work[i].e.fileset));
	}
	free(e);
	advfs5_map_free(&map);
}

/* ------------------------------------------------------------------ */
/* Free space                                                         */
/* ------------------------------------------------------------------ */

/* The summary as it should be, one level after the other */
struct sums {
	advfs5_areas_t	*sum;		/* of the blocks of the last level */
	uint64_t	 n;
};

/* If 64 bits from bit n on are the same, which is so for most of a volume.  n
 * is a multiple of 64. */
static bool
all_same(const uint8_t *bits, uint64_t n)
{
	uint64_t x;

	memcpy(&x, bits + n / 8U, sizeof(x));
	return x == 0 || x == UINT64_MAX;
}

static void
area_of(const uint8_t *bits, uint32_t n, advfs5_area_t *a)
{
	uint32_t i, len, run = 0, free = 0, longest = 0, head = 0, runs = 0;

	for (i = 0; i < n; i += len) {
		len = i % 64U == 0 && n - i >= 64U && all_same(bits, i) ?
		    64U : 1U;
		if (is_set(bits, i)) {
			run = 0;
			continue;
		}
		free += len;
		runs += run == 0;
		run += len;
		if (run == i + len)
			head = run;
		if (run > longest)
			longest = run;
	}
	memset(a, 0, sizeof(*a));
	a->free = ADVFS_W32(free);
	a->longest = ADVFS_W32(longest);
	a->head = ADVFS_W32(head);
	a->tail = ADVFS_W32(run);
	a->runs = ADVFS_W32(runs);
}

/* A run of blocks where the bitmap is wrong in the same way */
struct wrong {
	uint64_t	 from;
	int		 kind;		/* 0: none */
};

static void
wrong_end(struct check *ck, struct wrong *w, uint32_t vd, uint64_t to)
{
	if (w->kind == 1)
		fixable(ck, "volume %u: blocks %" PRIu64 "-%" PRIu64 " are in "
		    "use, but marked free", vd, w->from, to - 1U);
	else if (w->kind == 2 && !ck->res->missing && !ck->res->newer)
		leak(ck, "volume %u: blocks %" PRIu64 "-%" PRIu64 " are "
		    "marked as used, but nothing uses them", vd, w->from,
		    to - 1U);
	else if (w->kind == 3)
		fixable(ck, "volume %u: blocks behind its end are marked free",
		    vd);
	w->kind = 0;
}

static void
compare_bits(struct check *ck, struct wrong *w, uint32_t vd, uint64_t first,
    const uint8_t *bits)
{
	bool want, is;
	uint64_t b;
	uint32_t i, len;
	int kind;

	for (i = 0; i < ck->bits; i += len) {
		b = first + i;
		len = i % 64U == 0 && ck->size[vd] >= 64U && b <=
		    ck->size[vd] - 64U && all_same(bits, i) &&
		    all_same(ck->used[vd], b) ? 64U : 1U;
		is = is_set(bits, i);
		want = b >= ck->size[vd] || is_set(ck->used[vd], b);
		kind = is == want ? 0 : is ? 2 : b >= ck->size[vd] ? 3 : 1;
		if (kind != w->kind) {
			wrong_end(ck, w, vd, b);
			w->kind = kind;
			w->from = b;
		}
		if (b < ck->size[vd])
			ck->res->nused += is ? len : 0;
	}
}

/* The block of a metadata file, for a change.  It can be on any volume, and has
 * volume 0 if there is none that can be read. */
static advfs5_change_t
change(const advfs5_map_t *map, uint64_t pos, uint8_t *data)
{
	advfs5_change_t c = { 0, 0, data };
	struct advfs5_extent x;

	if (advfs5_map_find(map, pos, &x) && !x.unwritten) {
		c.vd = x.vd;
		c.blk = x.blk + pos - x.off;
	}
	return c;
}

/* Block n of the bitmap as it should be.  True if it was not. */
static bool
fix_bits(const struct check *ck, uint32_t vd, uint64_t n, uint8_t *bits)
{
	const uint64_t first = n * ck->bits;
	bool changed = false;
	uint64_t b;
	uint32_t i;
	uint8_t want;

	for (i = 0; i < ck->bits / 8U; i++) {
		b = first + i * 8ULL;
		/* Those behind the end are marked as used */
		want = b < ck->size[vd] ? ck->used[vd][b / 8U] : 0xffU;
		if (b < ck->size[vd] && ck->size[vd] - b < 8U)
			want |= (uint8_t)(0xffU << (ck->size[vd] - b));
		changed = changed || bits[i] != want;
		bits[i] = want;
	}
	return changed;
}

enum got {
	GOT_IT,
	GOT_NEW,	/* it is damaged, and buf has a new one with zeros */
	GOT_ERROR
};

/* Block pos of the bitmap or the summary, which is the fixed file n.  What has
 * to be in them is known at the end, so damage is no error for the rest of the
 * check.  It is only told with who. */
static enum got
space_block(struct check *ck, const advfs5_map_t *map, uint32_t vd, uint32_t n,
    uint64_t pos, uint8_t *buf, const char *who)
{
	const struct advfs5_blk_owner owner = {
		.magic = n == ADVFS5_FIXED_BITMAP ? ADVFS5_BLK_BITMAP :
		    ADVFS5_BLK_SUMMARY,
		.file = ADVFS5_FIXED_FILE(vd, n),
		.pos = pos,
	};
	const int rc = advfs5_fs_block(&ck->fs, map, &owner, buf);
	const advfs5_change_t c = change(map, pos, buf);

	if (rc == ADVFS_E_OK)
		return GOT_IT;
	if (rc != ADVFS_E_CORRUPT || c.vd == 0 || ck->fs.vol[c.vd] == NULL) {
		(void)fine(ck, rc, who != NULL ? who : "free space");
		return GOT_ERROR;
	}
	if (who != NULL)
		fixable(ck, "%s: %s", who, ck->fs.why);
	advfs5_blk_init(buf, ck->fs.blk_size, ck->fs.vol[c.vd]->h->meta_uuid,
	    advfs5_addr(c.vd, c.blk), &owner);
	return GOT_NEW;
}

/* Block i of the bitmap in ck->buf, and its entry for the summary */
static enum got
bits_block(struct check *ck, const advfs5_map_t *map, uint32_t vd, uint64_t i,
    advfs5_area_t *a, const char *who)
{
	const enum got got = space_block(ck, map, vd, ADVFS5_FIXED_BITMAP, i,
	    ck->buf, who);

	if (got == GOT_NEW)
		(void)fix_bits(ck, vd, i, ck->buf + sizeof(advfs5_blk_t));
	if (got != GOT_ERROR)
		area_of(ck->buf + sizeof(advfs5_blk_t), ck->bits, a);
	if (got != GOT_ERROR && ck->trees[vd][i])
		a->flags = ADVFS_W32(ADVFS5_AREA_TREES);
	return got;
}

static void
add_sum(advfs5_areas_t *s, uint64_t free, uint32_t longest, uint32_t flags)
{
	s->free = ADVFS_W64(ADVFS_R64(s->free) + free);
	if (longest > ADVFS_R32(s->longest))
		s->longest = ADVFS_W32(longest);
	s->flags = ADVFS_W32(ADVFS_R32(s->flags) | flags);
}

/* The bitmap with level 0 of the summary, whose map can be NULL */
static void
check_bitmap(struct check *ck, uint32_t vd, const advfs5_map_t *map,
    const advfs5_map_t *summary, struct sums *s, const char *who)
{
	const uint32_t per = advfs5_per_blk(ck->fs.blk_size,
	    sizeof(advfs5_area_t));
	const advfs5_area_t *have = NULL;
	uint8_t *buf = malloc(ck->fs.blk_size);
	struct wrong w = { 0, 0 };
	advfs5_area_t a;
	uint32_t flags;
	enum got got;
	uint64_t i;

	if (buf == NULL) {
		ck->rc = ADVFS_E_NOMEM;
		return;
	}
	for (i = 0; i < map->end; i++) {
		if (summary != NULL && i % per == 0)
			have = space_block(ck, summary, vd,
			    ADVFS5_FIXED_SUMMARY, ADVFS5_SUM_BLK(0) + i / per,
			    buf, who) == GOT_IT ? (const void *)(buf +
			    sizeof(advfs5_blk_t)) : NULL;
		got = bits_block(ck, map, vd, i, &a, who);
		if (got != GOT_IT)
			ck->no_bits = true;
		if (got == GOT_ERROR) {
			wrong_end(ck, &w, vd, i * ck->bits);
			continue;
		}
		compare_bits(ck, &w, vd, i * ck->bits, ck->buf +
		    sizeof(advfs5_blk_t));
		flags = ADVFS_R32(have != NULL ? have[i % per].flags : a.flags);
		if (have != NULL && memcmp(&a, &have[i % per],
		    offsetof(advfs5_area_t, flags)) != 0)
			fixable(ck, "%s: the entry for area %" PRIu64 " does "
			    "not agree with the bitmap", who, i);
		if (have != NULL && !(flags & ADVFS5_AREA_TREES) &&
		    ck->trees[vd][i])
			fixable(ck, "%s: area %" PRIu64 " has blocks of trees, "
			    "but no mark for that", who, i);
		add_sum(&s->sum[i / per], ADVFS_R32(a.free),
		    ADVFS_R32(a.longest), flags);
	}
	wrong_end(ck, &w, vd, i * ck->bits);
	s->n = (map->end + per - 1U) / per;
	free(buf);
}

/* The levels with n areas */
static uint32_t
nr_levels(const struct check *ck, uint64_t n)
{
	const uint32_t per = advfs5_per_blk(ck->fs.blk_size,
	    sizeof(advfs5_areas_t));
	uint32_t levels = 1;

	n = (n + advfs5_per_blk(ck->fs.blk_size, sizeof(advfs5_area_t)) - 1U) /
	    advfs5_per_blk(ck->fs.blk_size, sizeof(advfs5_area_t));
	for (; n > 1U; n = (n + per - 1U) / per)
		levels++;
	return levels;
}

static bool
right_header(const struct check *ck, const advfs5_summary_t *h, uint64_t areas)
{
	return ADVFS_R32(h->version) == ADVFS5_SUM_VERSION &&
	    h->levels == nr_levels(ck, areas) && ADVFS_R64(h->count) == areas;
}

/* The levels above level 0.  They are only hints. */
static void
check_levels(struct check *ck, uint32_t vd, const advfs5_map_t *map,
    struct sums *s, uint64_t areas, const char *who)
{
	const uint32_t per = advfs5_per_blk(ck->fs.blk_size,
	    sizeof(advfs5_areas_t));
	const uint32_t levels = nr_levels(ck, areas);
	const uint8_t *p = ck->buf + sizeof(advfs5_blk_t);
	const advfs5_areas_t *a = (const void *)p;
	const advfs5_summary_t *h = (const void *)p;
	advfs5_areas_t sum;
	uint64_t i, k, n;
	enum got got;
	uint32_t l;

	got = space_block(ck, map, vd, ADVFS5_FIXED_SUMMARY, 0, ck->buf, who);
	if (got == GOT_ERROR)
		return;
	if (got == GOT_IT && ADVFS_R32(h->version) > ADVFS5_SUM_VERSION) {
		err(ck, "%s: version %" PRIu32 " is not known here", who,
		    ADVFS_R32(h->version));
		return;
	}
	if (got == GOT_IT && !right_header(ck, h, areas))
		fixable(ck, "%s: wrong header: %u levels and %" PRIu64
		    " areas", who, h->levels, ADVFS_R64(h->count));
	for (l = 1; l < levels; l++, s->n = n) {
		n = (s->n + per - 1U) / per;
		for (i = 0; i < n; i++) {
			memset(&sum, 0, sizeof(sum));
			got = space_block(ck, map, vd, ADVFS5_FIXED_SUMMARY,
			    ADVFS5_SUM_BLK(l) + i, ck->buf, who);
			if (got == GOT_ERROR)
				return;
			for (k = 0; k < per && i * per + k < s->n; k++) {
				if (got == GOT_IT && memcmp(&a[k],
				    &s->sum[i * per + k], sizeof(*a)) != 0)
					old(ck, "%s: entry %" PRIu64 " of "
					    "level %u", who, i * per + k, l);
				add_sum(&sum,
				    ADVFS_R64(s->sum[i * per + k].free),
				    ADVFS_R32(s->sum[i * per + k].longest),
				    ADVFS_R32(s->sum[i * per + k].flags));
			}
			s->sum[i] = sum;
		}
	}
}

/* When all blocks in use are known.  Both files were marked before. */
static void
check_space(struct check *ck, uint32_t vd, const advfs5_map_t *bitmap,
    const advfs5_map_t *summary)
{
	const uint64_t want = (ck->size[vd] + ck->bits - 1U) / ck->bits;
	struct sums s;
	char who[48];

	snprintf(who, sizeof(who), "bitmap of volume %u", vd);
	if (bitmap->end != want) {
		err(ck, "%s: it has %" PRIu64 " blocks, and not %" PRIu64, who,
		    bitmap->end, want);
		return;
	}
	s.n = 0;
	s.sum = calloc((size_t)want, sizeof(*s.sum));
	if (s.sum == NULL) {
		ck->rc = ADVFS_E_NOMEM;
		return;
	}
	snprintf(who, sizeof(who), "free space of volume %u", vd);
	check_bitmap(ck, vd, bitmap, summary->end > 0 ? summary : NULL, &s,
	    who);
	if (summary->end > 0)
		check_levels(ck, vd, summary, &s, want, who);
	free(s.sum);
}

/* Block n of level 0 of the summary in buf.  A new one gets what the bitmap has
 * now, and is written before that changes. */
static bool
fix_level0(struct check *ck, uint32_t vd, const advfs5_map_t *map,
    const advfs5_map_t *summary, uint64_t n, uint8_t *buf)
{
	const uint32_t per = advfs5_per_blk(ck->fs.blk_size,
	    sizeof(advfs5_area_t));
	advfs5_area_t *a = (void *)(buf + sizeof(advfs5_blk_t));
	const enum got got = space_block(ck, summary, vd, ADVFS5_FIXED_SUMMARY,
	    ADVFS5_SUM_BLK(0) + n, buf, NULL);
	advfs5_change_t c;
	uint32_t k;

	if (got != GOT_NEW)
		return got == GOT_IT;
	for (k = 0; k < per && n * per + k < map->end; k++) {
		if (bits_block(ck, map, vd, n * per + k, &a[k], NULL) ==
		    GOT_ERROR)
			return false;
	}
	c = change(summary, ADVFS5_SUM_BLK(0) + n, buf);
	return advfs5_fix_first(ck->fix, &c, ck->fs.blk_size);
}

/* The bitmap with level 0 of the summary, and the sums for the next one */
static bool
fix_bitmap(struct check *ck, uint32_t vd, const advfs5_map_t *map,
    const advfs5_map_t *summary, struct sums *s)
{
	const uint32_t per = advfs5_per_blk(ck->fs.blk_size,
	    sizeof(advfs5_area_t));
	uint8_t *buf = malloc(ck->fs.blk_size);
	const advfs5_area_t *have;
	struct advfs5_fix_area a;
	advfs5_change_t c;
	bool ok = buf != NULL;
	enum got got;
	uint64_t i;

	have = (const void *)(buf + (ok ? sizeof(advfs5_blk_t) : 0));
	for (i = 0; ok && i < map->end; i++) {
		if (i % per == 0)
			ok = fix_level0(ck, vd, map, summary, i / per, buf);
		got = ok ? bits_block(ck, map, vd, i, &a.sum, NULL) : GOT_ERROR;
		ok = got != GOT_ERROR;
		if (!ok)
			break;
		if (fix_bits(ck, vd, i, ck->buf + sizeof(advfs5_blk_t)))
			got = GOT_NEW;
		area_of(ck->buf + sizeof(advfs5_blk_t), ck->bits, &a.sum);
		a.sum.flags = have[i % per].flags;
		if (ck->trees[vd][i])
			a.sum.flags |= ADVFS_W32(ADVFS5_AREA_TREES);
		if (got == GOT_NEW || memcmp(&a.sum, &have[i % per],
		    sizeof(a.sum)) != 0) {
			a.bits = change(map, i, ck->buf);
			a.entry = (uint32_t)(i % per);
			c = change(summary, ADVFS5_SUM_BLK(0) + i / per, NULL);
			a.sum_vd = c.vd;
			a.sum_blk = c.blk;
			ok = advfs5_fix_area(ck->fix, &a, ck->fs.blk_size);
		}
		add_sum(&s->sum[i / per], ADVFS_R32(a.sum.free),
		    ADVFS_R32(a.sum.longest), ADVFS_R32(a.sum.flags));
	}
	s->n = (map->end + per - 1U) / per;
	free(buf);
	return ok;
}

static bool
fix_levels(struct check *ck, uint32_t vd, const advfs5_map_t *map,
    struct sums *s, uint64_t areas)
{
	const uint32_t per = advfs5_per_blk(ck->fs.blk_size,
	    sizeof(advfs5_areas_t));
	advfs5_summary_t *h = (void *)(ck->buf + sizeof(advfs5_blk_t));
	advfs5_areas_t *a = (void *)h;
	advfs5_areas_t sum, *new_sum;
	advfs5_change_t c;
	uint64_t i, k, n;
	uint32_t l;
	bool changed;
	enum got got;

	got = space_block(ck, map, vd, ADVFS5_FIXED_SUMMARY, 0, ck->buf, NULL);
	if (got == GOT_ERROR)
		return false;
	if (got == GOT_NEW || !right_header(ck, h, areas)) {
		h->version = ADVFS_W32(ADVFS5_SUM_VERSION);
		h->levels = (uint8_t)nr_levels(ck, areas);
		h->count = ADVFS_W64(areas);
		c = change(map, 0, ck->buf);
		if (!advfs5_fix_sum(ck->fix, &c, ck->fs.blk_size))
			return false;
	}
	for (l = 1; s->n > 1U; l++, s->n = n) {
		n = (s->n + per - 1U) / per;
		for (i = 0; i < n; i++) {
			got = space_block(ck, map, vd, ADVFS5_FIXED_SUMMARY,
			    ADVFS5_SUM_BLK(l) + i, ck->buf, NULL);
			if (got == GOT_ERROR)
				return false;
			memset(&sum, 0, sizeof(sum));
			changed = got == GOT_NEW;
			for (k = 0; k < per && i * per + k < s->n; k++) {
				new_sum = &s->sum[i * per + k];
				changed = changed || memcmp(&a[k], new_sum,
				    sizeof(*a)) != 0;
				a[k] = *new_sum;
				add_sum(&sum, ADVFS_R64(new_sum->free),
				    ADVFS_R32(new_sum->longest),
				    ADVFS_R32(new_sum->flags));
			}
			c = change(map, ADVFS5_SUM_BLK(l) + i, ck->buf);
			if (changed && !advfs5_fix_sum(ck->fix, &c,
			    ck->fs.blk_size))
				return false;
			s->sum[i] = sum;
		}
	}
	return true;
}

/* Only after a check without an error, so all maps are right */
static void
fix_space(struct check *ck, uint32_t vd, const advfs5_map_t *bitmap,
    const advfs5_map_t *summary)
{
	struct sums s = { calloc((size_t)bitmap->end, sizeof(*s.sum)), 0 };

	if ((s.sum == NULL || !fix_bitmap(ck, vd, bitmap, summary, &s) ||
	    !fix_levels(ck, vd, summary, &s, bitmap->end)) &&
	    ck->rc == ADVFS_E_OK && ck->res->nerr == 0)
		ck->rc = ADVFS_E_NOMEM;
	free(s.sum);
}

/* ------------------------------------------------------------------ */
/* Volumes                                                            */
/* ------------------------------------------------------------------ */

/* Whether the damaged block bad was written after the good one buf.  Any part of
 * its header can be damaged, but one that is right shows that it is ours. */
static bool
was_newer(const uint8_t *bad, const uint8_t *buf)
{
	const advfs5_blk_t *a = (const void *)bad, *b = (const void *)buf;

	return (a->magic == b->magic || a->file == b->file ||
	    memcmp(a->meta_uuid, b->meta_uuid, sizeof(a->meta_uuid)) == 0) &&
	    ADVFS_R64(a->seq) > ADVFS_R64(b->seq);
}

/* One of the two blocks with the fixed cells is damaged, and the other one is
 * in buf.  What makes both right goes to ck->fix. */
static void
one_copy(struct check *ck, uint32_t vd, uint64_t blk, const char *why,
    const uint8_t *buf, bool newer)
{
	const advfs5_hdr_t *h = ck->fs.vol[vd]->h;
	const uint32_t size = ck->fs.blk_size;
	const uint64_t at[2] = { ADVFS_R64(h->meta_blk),
	    ADVFS_R64(h->meta_copy) };
	advfs5_change_t c[2];
	uint8_t *data;
	uint32_t i;

	fixable(ck, "fixed cells of volume %u: %s, but block %" PRIu64 " has "
	    "them, too%s", vd, why, at[blk == at[0]], newer ?
	    ", from an earlier time" : "");
	if (newer)
		ck->res->nback++;
	if (ck->fix == NULL)
		return;
	data = malloc(2U * (size_t)size);
	if (data == NULL) {
		ck->rc = ADVFS_E_NOMEM;
		return;
	}
	for (i = 0; i < 2U; i++) {
		c[i].vd = vd;
		c[i].blk = at[i];
		c[i].data = data + (size_t)i * size;
		memcpy(c[i].data, buf, size);
		((advfs5_blk_t *)(void *)c[i].data)->addr =
		    ADVFS_W64(advfs5_addr(vd, at[i]));
	}
	if (!advfs5_fix_cells(ck->fix, c, size))
		ck->rc = ADVFS_E_NOMEM;
	free(data);
}

/* Both blocks with the fixed cells.  Only address and checksum differ. */
static bool
check_fixed(struct check *ck, uint32_t vd, uint8_t *buf)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_CELLS,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_CELLS),
		.pos = ADVFS5_FIXED_BLK,
	};
	const advfs5_hdr_t *h = ck->fs.vol[vd]->h;
	struct advfs5_cell_owner cell = { .fileset = 0 };
	enum advfs5_cell_state state;
	const advfs5_cell_t *c;
	advfs5_blk_t *b = (void *)ck->buf;
	const advfs5_blk_t *a = (const void *)buf;
	uint32_t i, type, n;
	char who[48], why[sizeof(ck->fs.why)];
	bool ok, ok2, newer;
	int rc, rc2;

	snprintf(who, sizeof(who), "fixed cells of volume %u", vd);
	rc = advfs5_fs_meta(&ck->fs, advfs5_addr(vd, ADVFS_R64(h->meta_blk)),
	    &owner, buf);
	memcpy(why, ck->fs.why, sizeof(why));
	rc2 = advfs5_fs_meta(&ck->fs, advfs5_addr(vd,
	    ADVFS_R64(h->meta_copy)), &owner, ck->buf);
	if (rc == ADVFS_E_CORRUPT && rc2 == ADVFS_E_OK) {
		newer = was_newer(buf, ck->buf);
		memcpy(buf, ck->buf, ck->fs.blk_size);
		one_copy(ck, vd, ADVFS_R64(h->meta_blk), why, buf, newer);
		ok = ok2 = true;
	} else if (rc == ADVFS_E_OK && rc2 == ADVFS_E_CORRUPT) {
		one_copy(ck, vd, ADVFS_R64(h->meta_copy), ck->fs.why, buf,
		    was_newer(ck->buf, buf));
		ok = ok2 = true;
	} else {
		ok2 = fine(ck, rc2, who);
		memcpy(ck->fs.why, why, sizeof(why));
		ok = fine(ck, rc, who);
	}
	if (rc != ADVFS_E_OK && rc2 != ADVFS_E_OK)
		return false;
	if (rc == ADVFS_E_OK && rc2 == ADVFS_E_OK) {
		b->addr = a->addr;
		b->crc32c = a->crc32c;
		if (memcmp(ck->buf, buf, ck->fs.blk_size) != 0)
			err(ck, "%s: the copy is different", who);
	} else if (rc != ADVFS_E_OK) {
		memcpy(buf, ck->buf, ck->fs.blk_size);
	}
	c = (const void *)(buf + sizeof(advfs5_blk_t));
	n = vd == 1 ? ADVFS5_FIXED_FS + 1U : ADVFS5_FIXED_VOLUME + 1U;
	for (i = 0; i < ADVFS5_FIXED_COUNT; i++) {
		if (i >= n || (vd != 1 && (i == ADVFS5_FIXED_WORK ||
		    i == ADVFS5_FIXED_FILESETS))) {
			if (c[i].kind != ADVFS5_CELL_FREE)
				err(ck, "%s: cell %u is in use, and must not",
				    who, i);
			continue;
		}
		cell.file = ADVFS5_FIXED_FILE(vd, i);
		state = advfs5_cell_check(&c[i], ck->fs.blk_size, &cell,
		    &type);
		if (state != ADVFS5_CELL_OK) {
			err(ck, "%s: cell %u: %s", who, i,
			    advfs5_cell_strstate(state));
			ok = ok2 = false;
		}
		if (i != ADVFS5_FIXED_FS && c[i].next != 0)
			err(ck, "%s: cell %u has another one behind it", who,
			    i);
		(void)take_cell(ck, advfs5_cell_addr(vd, ADVFS5_FIXED_BLK, i),
		    who);
	}
	return ok || ok2;
}

/* The header leads to the first fixed cells without the map of the cell file.
 * If the two do not agree, one of them is wrong, and what the header leads to
 * can belong to a file. */
static void
check_first(struct check *ck, uint32_t vd, const advfs5_map_t *map,
    const char *who)
{
	const uint64_t want = ADVFS_R64(ck->fs.vol[vd]->h->meta_blk);
	struct advfs5_extent x;
	uint64_t blk;

	if (!advfs5_map_find(map, ADVFS5_FIXED_BLK, &x) || x.vd == 0 ||
	    x.unwritten) {
		err(ck, "%s: it has no block %u", who, ADVFS5_FIXED_BLK);
		return;
	}
	blk = x.blk + (ADVFS5_FIXED_BLK - x.off);
	if (x.vd != vd || blk != want)
		err(ck, "%s: its block %u is block %" PRIu64 " of volume %u, "
		    "but the header says block %" PRIu64, who, ADVFS5_FIXED_BLK,
		    blk, x.vd, want);
}

/* What only this volume needs is on it, with the blocks of its tree, so that all
 * of it goes when the volume is removed */
static void
check_home(struct check *ck, uint32_t vd, const advfs5_map_t *map,
    const char *who)
{
	uint32_t other = vd;
	size_t i;

	for (i = 0; i < map->n && other == vd; i++)
		if (map->x[i].vd != 0)
			other = map->x[i].vd;
	for (i = 0; i < map->ntree && other == vd; i++)
		other = advfs5_addr_vd(map->tree[i]);
	if (other != vd)
		err(ck, "%s: it has blocks on volume %u", who, other);
}

static void
check_vol_entry(struct check *ck, const advfs5_vol_t *e)
{
	const uint32_t vd = ADVFS_R16(e->vd_index);
	const advfs5_dev_t *v = ck->fs.vol[vd];

	/* Both are left by a crash, and are no damage */
	if (ADVFS_R16(e->state) == ADVFS5_VOL_ADDING)
		fprintf(ck->out, "Volume %u was being added when that was "
		    "interrupted.  The next writable mount takes it out of the "
		    "table; then it can be added again.\n", vd);
	else if (ADVFS_R16(e->state) == ADVFS5_VOL_REMOVING)
		fprintf(ck->out, "Volume %u is being removed, and that is not "
		    "finished.  It is still needed.  Mount the filesystem, and "
		    "start the removal again or cancel it.\n", vd);
	if (v == NULL) {
		if (ADVFS_R16(e->state) == ADVFS5_VOL_ADDING)
			return;
		ck->res->missing = true;
		ck->absent[vd] = ADVFS_R64(e->blk_cnt);
		err(ck, "volume %u is missing: member %" PRIu64 ", %" PRIu64
		    " blocks", vd, ADVFS_R64(e->member), ADVFS_R64(e->blk_cnt));
		return;
	}
	if (e->member != v->h->member)
		err(ck, "volume %u is member %" PRIu64 ", and not %" PRIu64,
		    vd, ADVFS_R64(v->h->member), ADVFS_R64(e->member));
	ck->size[vd] = ADVFS_R64(e->blk_cnt);
	/* The header is changed first */
	if (ck->size[vd] > v->nblk) {
		err(ck, "volume %u has %" PRIu64 " blocks, and not %" PRIu64,
		    vd, v->nblk, ck->size[vd]);
		ck->size[vd] = v->nblk;
	}
}

/* Which volumes there are.  Before all that looks for blocks. */
static void
check_table(struct check *ck, const advfs5_cell_t *first)
{
	static const char who[] = "table of volumes";
	struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FS),
	};
	const advfs5_fs_t *f = advfs5_cellrec_find(first, ADVFS5_CR_FS);
	const advfs5_vols_t *t;
	const advfs5_vol_t *e;
	advfs5_cell_t c = *first;
	uint32_t i, n = 0, last = 0;
	uint64_t max = 0;

	for (;;) {
		/* What else is in the table counts */
		if (advfs5_cell_access(&c) != ADVFS5_READ_WRITE) {
			err(ck, "%s: it has something that is not known here",
			    who);
			ck->res->newer = true;
		}
		t = advfs5_cellrec_find(&c, ADVFS5_CR_VOLS);
		if (t != NULL && ADVFS_R16(t->first) != n)
			err(ck, "%s: a part of it is missing", who);
		e = t != NULL ? (const void *)(t + 1) : NULL;
		for (i = 0; t != NULL && i < ADVFS_R16(t->count); i++, n++) {
			if (ADVFS_R16(e[i].vd_index) <= last)
				err(ck, "%s: it is not in order", who);
			last = ADVFS_R16(e[i].vd_index);
			if (ADVFS_R64(e[i].member) > max)
				max = ADVFS_R64(e[i].member);
			check_vol_entry(ck, &e[i]);
		}
		if (c.next == 0)
			break;
		owner.place++;
		if (owner.place > ADVFS5_MAX_VD ||
		    advfs5_addr_vd(ADVFS_R64(c.next)) != 1) {
			err(ck, "%s: its cells leave volume 1 or never end",
			    who);
			break;
		}
		if (!take_cell(ck, ADVFS_R64(c.next), who) || !fine(ck,
		    advfs5_fs_cell(&ck->fs, ADVFS_R64(c.next), &owner, &c),
		    who))
			break;
	}
	if (f != NULL && !ck->res->newer && n != ADVFS_R16(f->nr_vols))
		err(ck, "%s: it has %u volumes, and not %u", who, n,
		    ADVFS_R16(f->nr_vols));
	if (f != NULL && ADVFS_R64(f->next_member) <= max)
		err(ck, "%s: the next member would be %" PRIu64 ", which was "
		    "in use", who, ADVFS_R64(f->next_member));
	for (i = 1; i <= ADVFS5_MAX_VD; i++) {
		if (ck->fs.vol[i] == NULL || ck->size[i] != 0)
			continue;
		if (!ck->res->newer)
			err(ck, "volume %u is not in the table", i);
		ck->size[i] = ck->fs.vol[i]->nblk;
	}
}

/* What no file has: the header and its copies, the log, and fixed cells */
static void
check_places(struct check *ck, uint32_t vd, const advfs5_cell_t *c)
{
	const advfs5_dev_t *v = ck->fs.vol[vd];
	const advfs5_volume_t *r = advfs5_cellrec_find(&c[ADVFS5_FIXED_VOLUME],
	    ADVFS5_CR_VOLUME);
	const uint32_t size = ck->fs.blk_size;
	const uint64_t far_pos = ADVFS_R64(v->h->far_pos);

	mark(ck, vd, 0, ADVFS5_RESERVED / size, "header");
	if (far_pos != 0)
		mark(ck, vd, far_pos / size, ADVFS5_HDR_UNIT / size,
		    "far copy of the header");
	mark(ck, vd, ADVFS_R64(v->h->log_blk), ADVFS_R64(v->h->log_blk_cnt),
	    "log");
	mark(ck, vd, ADVFS_R64(v->h->meta_copy), 1, "copy of the fixed cells");
	if (r == NULL || advfs5_cell_access(&c[ADVFS5_FIXED_VOLUME]) !=
	    ADVFS5_READ_WRITE) {
		err(ck, "volume %u: it has something that is not known here",
		    vd);
		ck->res->newer = true;
	} else if (r->member != v->h->member) {
		err(ck, "volume %u: its record says member %" PRIu64, vd,
		    ADVFS_R64(r->member));
	} else if (ADVFS_R64(r->reserve) > ck->size[vd]) {
		err(ck, "volume %u: more blocks are held back than there are",
		    vd);
	}
}

/* The list of unfinished work, whose blocks can be missing */
static void
load_work(struct check *ck, const advfs5_cell_t *fixed)
{
	static const char who[] = "list of unfinished work";
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_WORK,
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_WORK),
	};
	const uint32_t per = advfs5_per_blk(ck->fs.blk_size,
	    sizeof(advfs5_work_t));
	const advfs5_work_t *w = (const void *)(ck->buf +
	    sizeof(advfs5_blk_t));
	struct work *all;
	advfs5_map_t map;
	uint32_t i, kind;

	if (!meta_file(ck, &fixed[ADVFS5_FIXED_WORK], 0, &map, true, who))
		return;
	for (owner.pos = 0; owner.pos < map.end; owner.pos++) {
		if (!fine(ck, advfs5_fs_block(&ck->fs, &map, &owner, ck->buf),
		    who)) {
			owner.pos = no_blocks(ck, &map, owner.pos);
			continue;
		}
		all = realloc(ck->work, (ck->nwork + per) * sizeof(*all));
		if (all == NULL) {
			ck->rc = ADVFS_E_NOMEM;
			break;
		}
		ck->work = all;
		for (i = 0; i < per; i++) {
			if (w[i].file == 0)
				continue;
			kind = ADVFS_R16(w[i].kind);
			if (kind != ADVFS5_WORK_DELETE &&
			    kind != ADVFS5_WORK_TRUNCATE)
				err(ck, "%s: unknown kind %u", who, kind);
			all = &ck->work[ck->nwork++];
			all->e = w[i];
			all->blk = blk_addr(&map, owner.pos);
			all->off = (uint32_t)((const uint8_t *)&w[i] -
			    ck->buf);
		}
	}
	advfs5_map_free(&map);
}

static void
share(struct check *ck, uint32_t vd, uint64_t blk, uint64_t len,
    const char *who)
{
	const struct shared *h;
	uint64_t from, to;
	uint32_t i;

	for (i = 0; i < ck->nshared; i++) {
		h = &ck->shared[i];
		from = blk > h->blk ? blk : h->blk;
		to = blk + len < h->blk + h->len ? blk + len : h->blk + h->len;
		if (h->vd == vd && from < to)
			note(ck, "%s has blocks %" PRIu64 "-%" PRIu64 " of "
			    "volume %u", who, from, to - 1U, vd);
	}
}

/* Whose the first cell is */
static void
owner_name(const struct owned *o, char *who, size_t len)
{
	static const char *const what[] = {
		"cell file", "bitmap", "summary", "list of unfinished work",
		"directory of filesets",
	};
	const uint32_t cell = (uint32_t)(o->file % ADVFS5_FIXED_FILE(1, 0));

	if (o->fileset != 0)
		snprintf(who, len, "file %" PRIu64 " of fileset %" PRIu64,
		    o->file, o->fileset);
	else if (o->file >= ADVFS5_DIRECTORY_FILE(0))
		snprintf(who, len, "file directory of fileset %" PRIu64,
		    (uint64_t)(o->file - ADVFS5_DIRECTORY_FILE(0)));
	else
		snprintf(who, len, "%s of volume %" PRIu64, cell < sizeof(what)
		    / sizeof(what[0]) ? what[cell] : "a fixed cell",
		    o->file / ADVFS5_FIXED_FILE(1, 0));
}

/* Each error with a second owner names only that.  Nobody can say here which
 * one is right, so name all files that have such blocks. */
static void
name_owners(struct check *ck)
{
	const advfs5_hdr_t *h;
	const struct owned *o;
	advfs5_cell_t c;
	advfs5_map_t map;
	char who[64];
	uint32_t vd;
	size_t i, k;

	if (ck->nshared == 0)
		return;
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		if (ck->fs.vol[vd] == NULL)
			continue;
		h = ck->fs.vol[vd]->h;
		snprintf(who, sizeof(who), "header of volume %u", vd);
		share(ck, vd, 0, ADVFS5_RESERVED / ck->fs.blk_size, who);
		if (h->far_pos != 0)
			share(ck, vd, ADVFS_R64(h->far_pos) / ck->fs.blk_size,
			    ADVFS5_HDR_UNIT / ck->fs.blk_size, who);
		snprintf(who, sizeof(who), "log of volume %u", vd);
		share(ck, vd, ADVFS_R64(h->log_blk), ADVFS_R64(h->log_blk_cnt),
		    who);
		snprintf(who, sizeof(who), "copy of the fixed cells of volume "
		    "%u", vd);
		share(ck, vd, ADVFS_R64(h->meta_copy), 1, who);
	}
	/* These have the fixed cells, too */
	for (i = 0; i < ck->nfirst; i++) {
		const struct advfs5_cell_owner owner = {
			.fileset = ck->first[i].fileset,
			.file = ck->first[i].file,
			.reuse = ck->first[i].reuse,
		};

		o = &ck->first[i];
		if (advfs5_fs_cell(&ck->fs, o->addr, &owner, &c) != ADVFS_E_OK)
			continue;
		owner_name(o, who, sizeof(who));
		/* A part of it can be good, and was looked at, too */
		if (map_of(ck, &c, &map) == ADVFS_E_NOMEM)
			ck->rc = ADVFS_E_NOMEM;
		for (k = 0; k < map.n; k++) {
			if (map.x[k].vd != 0)
				share(ck, map.x[k].vd, map.x[k].blk,
				    map.x[k].len, who);
		}
		for (k = 0; k < map.ntree; k++)
			share(ck, advfs5_addr_vd(map.tree[k]),
			    advfs5_addr_blk(map.tree[k]), 1, who);
		advfs5_map_free(&map);
	}
	if (ck->more_shared)
		note(ck, "and there are more blocks with two owners");
}

/* Without the tree of the file of the cells no other cell can be read, so make
 * that again before anything else */
static void
load_cells(struct check *ck, uint32_t vd)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_CELLS),
	};
	advfs5_map_t *map = &ck->fs.cells[vd];
	advfs5_cell_t c;
	uint32_t type;
	char who[48];

	if (map->end > 0 || advfs5_fs_fixed(&ck->fs, vd, ck->buf) != ADVFS_E_OK)
		return;
	memcpy(&c, ck->buf + sizeof(advfs5_blk_t), sizeof(c));
	if (advfs5_cell_check(&c, ck->fs.blk_size, &owner, &type) !=
	    ADVFS5_CELL_OK)
		return;
	snprintf(who, sizeof(who), "cell file of volume %u", vd);
	if ((advfs5_fs_map(&ck->fs, &c, map) == ADVFS_E_CORRUPT &&
	    !map->whole && tree_again(ck, &c, who))) {
		advfs5_map_free(map);
		if (advfs5_fs_map(&ck->fs, &c, map) == ADVFS_E_OK)
			return;
	}
	advfs5_map_free(map);
}

static void
check_all(struct check *ck, uint8_t *fixed[])
{
	advfs5_map_t bitmap[ADVFS5_MAX_VD + 1], sum[ADVFS5_MAX_VD + 1], map;
	const advfs5_cell_t *c;
	uint32_t vd;
	char who[48];

	memset(bitmap, 0, sizeof(bitmap));
	memset(sum, 0, sizeof(sum));
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		if (ck->fs.vol[vd] == NULL)
			continue;
		load_cells(ck, vd);
		check_cells(ck, vd);
		if (!check_fixed(ck, vd, fixed[vd])) {
			free(fixed[vd]);
			fixed[vd] = NULL;
		}
	}
	if (fixed[1] == NULL)
		return;		/* nothing can be found without it */
	c = (const void *)(fixed[1] + sizeof(advfs5_blk_t));
	check_table(ck, &c[ADVFS5_FIXED_FS]);
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		if (fixed[vd] == NULL)
			continue;
		c = (const void *)(fixed[vd] + sizeof(advfs5_blk_t));
		check_places(ck, vd, c);
		snprintf(who, sizeof(who), "cell file of volume %u", vd);
		if (meta_file(ck, &c[ADVFS5_FIXED_CELLS], 0, &map, true,
		    who)) {
			check_first(ck, vd, &map, who);
			check_home(ck, vd, &map, who);
			advfs5_map_free(&map);
		}
		snprintf(who, sizeof(who), "bitmap of volume %u", vd);
		if (meta_file(ck, &c[ADVFS5_FIXED_BITMAP], 0, &bitmap[vd],
		    true, who) && bitmap[vd].end == 0)
			err(ck, "%s: it is empty", who);
		check_home(ck, vd, &bitmap[vd], who);
		snprintf(who, sizeof(who), "summary of volume %u", vd);
		if (meta_file(ck, &c[ADVFS5_FIXED_SUMMARY], 0, &sum[vd],
		    false, who) && sum[vd].end == 0)
			err(ck, "%s: it is empty", who);
		check_home(ck, vd, &sum[vd], who);
	}
	if (ck->nfirst > 0)
		qsort(ck->first, ck->nfirst, sizeof(*ck->first), owned_cmp);
	c = (const void *)(fixed[1] + sizeof(advfs5_blk_t));
	load_work(ck, c);
	check_filesets(ck, c);
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		if (fixed[vd] == NULL)
			continue;
		if (!ck->res->missing)
			check_lost_cells(ck, vd);
		if (bitmap[vd].end > 0)
			check_space(ck, vd, &bitmap[vd], &sum[vd]);
		ck->res->nblk += ck->size[vd];
	}
	name_owners(ck);
	if (ck->is_short && ck->res->nleak > 0)
		err(ck, "files have fewer blocks than they should have, and "
		    "blocks that nothing leads to can be theirs");
	else if (ck->is_short && ck->no_bits)
		err(ck, "files have fewer blocks than they should have, and "
		    "with a damaged bitmap nobody knows which are theirs");
	/* Old blocks can say something else than those that are lost */
	if (ck->again && ck->res->nleak > 0)
		err(ck, "the tree of a file is damaged, and blocks that "
		    "nothing leads to can be a part of it");
	else if (ck->again && ck->no_bits)
		err(ck, "the tree of a file is damaged, and with a damaged "
		    "bitmap nobody knows all of its blocks");
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		if (ck->fix != NULL && ck->rc == ADVFS_E_OK &&
		    ck->res->nerr == 0 && !ck->res->missing &&
		    !ck->res->newer && ck->res->nfix - ck->res->nmend -
		    ck->res->nuse - ck->res->nindex +
		    ck->res->nleak + ck->res->nold > 0 && fixed[vd] != NULL)
			fix_space(ck, vd, &bitmap[vd], &sum[vd]);
		advfs5_map_free(&bitmap[vd]);
		advfs5_map_free(&sum[vd]);
	}
}

static void
check_log(struct check *ck)
{
	const advfs5_jrnl_t *j = &ck->fs.jrnl;

	ck->res->cut = j->cut != ADVFS5_LOG_OK;
	advfs5_jrnl_lost(j, ck->out);
	if (j->state != ADVFS5_LOG_OK || j->replay != ADVFS5_LOG_OK)
		err(ck, "log: %s", advfs5_log_strstate(j->state !=
		    ADVFS5_LOG_OK ? j->state : j->replay));
	else if (!advfs5_jrnl_blocks(j, false, ck->out))
		err(ck, "log: these blocks in it are damaged");
	else
		ck->res->replay = !advfs5_jrnl_clean(j);
	if (j->state == ADVFS5_LOG_NEWER || j->replay == ADVFS5_LOG_NEWER)
		ck->res->newer = true;
	/* That is about the records, and a clean log has none */
	if ((j->state != ADVFS5_LOG_OK || j->replay != ADVFS5_LOG_OK ||
	    !advfs5_jrnl_clean(j)) &&
	    advfs5_hdrs_access(ck->fs.vol[1]->h, true) == ADVFS5_REFUSE &&
	    advfs5_hdrs_access(ck->fs.vol[1]->h, false) !=
	    ADVFS5_REFUSE) {
		err(ck, "log: it has features that are not known here");
		ck->res->newer = true;
	}
	/* That says nothing about the log */
	if (j->nomem)
		ck->rc = ADVFS_E_NOMEM;
	else if (j->io.error != 0)
		ck->rc = ADVFS_E_IO;
}

/* Fields that nobody uses yet, which a newer program can have used.  The module
 * does not look at them. */
static void
check_spares(struct check *ck, const advfs5_dev_t *dev, uint32_t ndev)
{
	const uint32_t max = sizeof(ck->fs.spare) / sizeof(ck->fs.spare[0]);
	struct advfs5_log_geo geo = ck->fs.jrnl.geo;
	struct advfs5_log_anchor a;
	uint8_t sector[512];
	bool any = ck->fs.nspare > 0;
	advfs5_hdr_t h;
	uint32_t i;
	int n;

	for (i = 0; i < ndev; i++) {
		h = *dev[i].h;
		if (advfs5_hdr_spares(&h, false)) {
			remark(ck, "volume %u: spare fields of the header are "
			    "not zero", dev[i].vd);
			any = true;
		}
	}
	for (n = 0; n < 2 && ck->fs.jrnl.state == ADVFS5_LOG_OK; n++) {
		if (advfs5_vol_pread(ck->fs.vol[1], (ADVFS_R64(
		    ck->fs.vol[1]->h->log_blk) << ck->fs.vol[1]->blk_bits) +
		    advfs5_log_anchor_off(&geo, n), sector, sizeof(sector)) !=
		    0 || advfs5_log_anchor_check(sector, &geo, n, &a) !=
		    ADVFS5_LOG_OK || !advfs5_anchor_spares((void *)sector,
		    false))
			continue;
		remark(ck, "log: spare fields of anchor %c are not zero",
		    "AB"[n]);
		any = true;
	}
	for (i = 0; i < ck->fs.nspare; i++)
		remark(ck, "volume %u, block %" PRIu64 ": spare fields are not "
		    "zero%s", advfs5_addr_vd(ck->fs.spare[i]),
		    advfs5_addr_blk(ck->fs.spare[i]), i + 1U == max ?
		    ", and there can be more like it" : "");
	if (any)
		note(ck, "That is no damage: a newer program can have written "
		    "them.");
}

static bool
seen_new(advfs5_seen_t *seen, const advfs5_view_t *fs, uint32_t vd)
{
	const uint64_t nblk = fs->vol[vd]->nblk;
	const size_t blks = (size_t)(nblk / 8U + 1U);
	const advfs5_map_t *map = &fs->cells[vd];

	/* With holes the end can be anywhere */
	seen->nmore[vd] = map->end <= nblk ? map->end *
	    advfs5_cells_per_blk(fs->blk_size) : 0;
	seen->meta[vd] = calloc(blks, 1);
	seen->value[vd] = calloc(blks, 1);
	seen->more[vd] = calloc((size_t)(seen->nmore[vd] / 8U + 1U), 1);
	return seen->meta[vd] != NULL && seen->value[vd] != NULL &&
	    seen->more[vd] != NULL;
}

/* These blocks were read before seen was there */
static void
see_trees(advfs5_seen_t *seen, const advfs5_view_t *fs, uint32_t vd)
{
	const advfs5_map_t *map = &fs->cells[vd];
	uint64_t blk;
	uint32_t v;
	size_t i;

	for (i = 0; i < map->ntree; i++) {
		v = advfs5_addr_vd(map->tree[i]);
		blk = advfs5_addr_blk(map->tree[i]);
		if (v <= ADVFS5_MAX_VD && seen->meta[v] != NULL &&
		    blk < fs->vol[v]->nblk)
			seen->meta[v][blk / 8U] |= (uint8_t)(1U << blk % 8U);
	}
}

void
advfs5_seen_free(advfs5_seen_t *seen)
{
	uint32_t vd;

	for (vd = 0; vd <= ADVFS5_MAX_VD; vd++) {
		free(seen->meta[vd]);
		free(seen->value[vd]);
		free(seen->more[vd]);
	}
	free(seen->tail);
	free(seen->index);
	memset(seen, 0, sizeof(*seen));
}

/* The blocks in use as the highest level of the summary has it, or 0 */
static uint64_t
sum_used(struct check *ck, uint32_t vd)
{
	const uint32_t size = ck->fs.blk_size;
	const uint64_t nblk = ck->fs.vol[vd]->nblk;
	const uint32_t top = nr_levels(ck, (nblk + ck->bits - 1U) / ck->bits) -
	    1U;
	const uint32_t len = top == 0 ? sizeof(advfs5_area_t) :
	    sizeof(advfs5_areas_t);
	const uint8_t *p = ck->buf + sizeof(advfs5_blk_t);
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_SUMMARY,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_SUMMARY),
		.pos = ADVFS5_SUM_BLK(top),
	};
	advfs5_map_t map;
	uint64_t free = 0;
	uint32_t i;

	if (advfs5_fs_fixed(&ck->fs, vd, ck->buf) != ADVFS_E_OK)
		return 0;
	fixed_map(ck, vd, ADVFS5_FIXED_SUMMARY, ck->buf, &map);
	if (advfs5_fs_block(&ck->fs, &map, &owner, ck->buf) == ADVFS_E_OK) {
		for (i = 0; i < advfs5_per_blk(size, len); i++)
			free += top == 0 ? ADVFS_R32(((const advfs5_area_t *)
			    (const void *)p)[i].free) : ADVFS_R64(((const
			    advfs5_areas_t *)(const void *)p)[i].free);
	} else {
		free = nblk;
	}
	advfs5_map_free(&map);
	return free < nblk ? nblk - free : 0;
}

/* Say it before the check takes hours, if the memory can be too small.  Without
 * the names of hard links, whose number nobody knows yet. */
static void
check_memory(struct check *ck)
{
#ifdef _SC_PHYS_PAGES
	const long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
	uint64_t need = 0, have;
	uint32_t vd;

	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		if (ck->fs.vol[vd] == NULL)
			continue;
		need += sum_used(ck, vd) / 8U;
		/* Each file has one cell or more */
		if (ck->fs.cells[vd].end <= ck->fs.vol[vd]->nblk)
			need += ck->fs.cells[vd].end *
			    advfs5_cells_per_blk(ck->fs.blk_size) * FILE_MEM;
	}
	if (pages <= 0 || size <= 0)
		return;
	have = (uint64_t)pages * (uint64_t)size;
	if (need > have)
		remark(ck, "the check can need %" PRIu64 " MiB of memory, and "
		    "there are %" PRIu64 " MiB", need >> 20, have >> 20);
#else
	(void)ck;
#endif
}

static int
check_it(const advfs5_dev_t *dev, uint32_t ndev, FILE *out,
    advfs5_check_res_t *res, advfs5_fix_t *fix, advfs5_seen_t *seen)
{
	uint8_t *fixed[ADVFS5_MAX_VD + 1] = { NULL };
	struct check *ck = calloc(1, sizeof(*ck));
	uint32_t i, vd;
	bool no_log, too_large = false;
	int rc;

	memset(res, 0, sizeof(*res));
	if (fix != NULL)
		memset(fix, 0, sizeof(*fix));
	if (ck == NULL)
		return ADVFS_E_NOMEM;
	ck->fix = fix;
	ck->res = res;
	ck->out = out;
	rc = advfs5_fs_open(&ck->fs, dev, ndev);
	if (rc != ADVFS_E_OK) {
		free(ck);
		return rc;
	}
	check_log(ck);
	/* All else can still be read, and has to be found */
	no_log = seen != NULL && ck->rc == ADVFS_E_IO;
	if (no_log)
		ck->rc = ADVFS_E_OK;
	ck->bits = advfs5_group_blks(ck->fs.blk_size);
	ck->buf = malloc(ck->fs.blk_size);
	ck->value = malloc(ADVFS5_ATTR_MAX_VALUE + ck->fs.blk_size);
	if (ck->buf == NULL || ck->value == NULL)
		ck->rc = ADVFS_E_NOMEM;
	for (i = 0; i < ndev; i++) {
		vd = dev[i].vd;
		/* Nothing that it can mean is checked here, so the volume is
		 * not known to be clean, also if it could still be read */
		if (advfs5_hdrs_access(dev[i].h, false) != ADVFS5_READ_WRITE) {
			err(ck, "volume %u has features that are not known "
			    "here", vd);
			res->newer = true;
		}
		if (dev[i].hdrs.cut)
			err(ck, "volume %u is larger than its device", vd);
		fixed[vd] = malloc(ck->fs.blk_size);
		ck->used[vd] = calloc((size_t)(dev[i].nblk / 8U + 1U), 1);
		ck->trees[vd] = calloc((size_t)(dev[i].nblk / ck->bits + 1U),
		    1);
		if (seen != NULL && !seen_new(seen, &ck->fs, vd))
			ck->rc = ADVFS_E_NOMEM;
		if (fixed[vd] != NULL && ck->used[vd] != NULL &&
		    ck->trees[vd] != NULL)
			continue;
		/* A damaged size can be anything, and that was said */
		if (dev[i].hdrs.cut && seen == NULL)
			too_large = true;
		else
			ck->rc = ADVFS_E_NOMEM;
	}
	if (too_large && ck->rc == ADVFS_E_OK)
		err(ck, "nothing else can be checked with that size");
	for (i = 0; seen != NULL && ck->rc == ADVFS_E_OK && i < ndev; i++)
		see_trees(seen, &ck->fs, dev[i].vd);
	ck->fs.seen = seen;
	if (ck->rc == ADVFS_E_OK && !too_large)
		check_memory(ck);
	if (ck->rc == ADVFS_E_OK && !too_large)
		check_all(ck, fixed);
	check_spares(ck, dev, ndev);
	if (no_log && ck->rc == ADVFS_E_OK)
		ck->rc = ADVFS_E_IO;
	/* No block may get to its place before the log has it */
	res->newest = ck->fs.newest;
	if (ck->fs.jrnl.state == ADVFS5_LOG_OK && !res->cut && !res->replay &&
	    res->newest < advfs5_jrnl_newest(&ck->fs.jrnl))
		res->newest = advfs5_jrnl_newest(&ck->fs.jrnl);
	if (ck->fs.jrnl.state == ADVFS5_LOG_OK && !res->cut &&
	    res->newest > ck->fs.jrnl.scan.last.seq)
		err(ck, "log: it ends with segment %" PRIu64 ", but a block "
		    "has a change from segment %" PRIu64,
		    ck->fs.jrnl.scan.last.seq, res->newest);
	if (res->cut && res->newest >= ADVFS5_JRNL_MAX)
		err(ck, "log: a block has a change from segment %" PRIu64
		    ", so there can be no new log", res->newest);
	rc = ck->rc;
	if (fix != NULL && (rc != ADVFS_E_OK || res->nerr > 0 ||
	    res->missing || res->newer || res->unknown))
		advfs5_fix_free(fix);
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		free(fixed[vd]);
		free(ck->used[vd]);
		free(ck->trees[vd]);
		free(ck->cell[vd]);
	}
	free(ck->work);
	free(ck->first);
	free(ck->tree);
	free(ck->buf);
	free(ck->value);
	advfs5_fs_close(&ck->fs);
	free(ck);
	return rc;
}

int
advfs5_check(const advfs5_dev_t *dev, uint32_t ndev, FILE *out,
    advfs5_check_res_t *res)
{
	return check_it(dev, ndev, out, res, NULL, NULL);
}

int
advfs5_check_fix(const advfs5_dev_t *dev, uint32_t ndev, FILE *out,
    advfs5_check_res_t *res, advfs5_fix_t *fix)
{
	return check_it(dev, ndev, out, res, fix, NULL);
}

int
advfs5_check_seen(const advfs5_dev_t *dev, uint32_t ndev, FILE *out,
    advfs5_check_res_t *res, advfs5_seen_t *seen)
{
	memset(seen, 0, sizeof(*seen));
	return check_it(dev, ndev, out, res, NULL, seen);
}
