/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * v5.c -- mkfs_advfs for volumes of version 5
 *
 * Everything but the log and the two copies lies at the start of the volume,
 * without a gap: the cell file, the directory of filesets, the file directory
 * and the root folder of the only fileset, the summary and the bitmap.
 */
#include <sys/time.h>

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods5_file.h"
#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_cell.h"
#include "advfs5_check.h"
#include "advfs5_folder.h"
#include "advfs5_jrnl.h"
#include "advfs5_vol.h"
#include "advfs_io_posix.h"

#include "mkfs.h"

#define KIB		1024ULL
#define MIB		(1024ULL * KIB)
#define GIB		(1024ULL * MIB)
/* The format allows 1 GiB, but a mount after a crash needs up to 8 times as much
 * memory as the log has */
#define LOG_MAX		(256U * MIB)

#define FSET		1U	/* number of the only fileset */
#define REUSE		1U	/* of it and of its root folder */
#define CELL_BLKS	3U	/* a map, the fixed cells, and one more */
#define CELL_FSET	0U	/* cells in the last of them */
#define CELL_ROOT	1U
#define DIR_BLKS	2U	/* a map and one with entries */

/* Blocks held back for metadata: a 20th of the volume, but not above */
#define RESERVE_MAX	(64ULL * MIB)

/* While the blocks are written */
struct make {
	const struct v5	*m;
	advfs5_dev_t	 v;
	advfs5_hdr_t	 h;
	uint64_t	 sec;		/* the time, in all places */
	uint32_t	 nsec;
	uint8_t		*buf;		/* one block */
	advfs5_areas_t	*sum;		/* for the next level of the summary */
};

/* ------------------------------------------------------------------ */
/* Places                                                             */
/* ------------------------------------------------------------------ */

static uint64_t
div_up(uint64_t a, uint64_t b)
{
	return a / b + (a % b != 0);
}

static uint64_t
log_min(uint32_t blk_size)
{
	return blk_size == 65536U ? 32U * MIB : blk_size == 16384U ?
	    8U * MIB : 2U * MIB;
}

/* The size of the log in bytes, or 0 */
static uint64_t
log_bytes(const struct v5 *m)
{
	const uint64_t min = log_min(m->blk_size);
	uint64_t len = m->log_size;

	if (len == 0 && m->size < 8U * GIB) {
		len = m->size / 128U;
		if (len < min)
			len = min;
	} else if (len == 0) {
		len = m->size / 2048U;
		if (len < 64U * MIB)
			len = 64U * MIB;
		if (len > LOG_MAX)
			len = LOG_MAX;
	} else if (len < min || len > LOG_MAX) {
		fprintf(stderr, "mkfs_advfs: with blocks of %u bytes a log has "
		    "%u to %u MiB\n", m->blk_size, (unsigned)(min / MIB),
		    (unsigned)(LOG_MAX / MIB));
		return 0;
	}
	len -= len % ADVFS5_HDR_UNIT;
	if (len > m->size / 4U) {
		fprintf(stderr, "mkfs_advfs: a log of %u MiB needs a volume of "
		    "%u MiB\n", (unsigned)(len / MIB),
		    (unsigned)(len / MIB * 4U));
		return 0;
	}
	return len;
}

bool
v5_plan(struct v5 *m)
{
	const uint32_t bs = m->blk_size;
	const uint64_t log = log_bytes(m), far_len = ADVFS5_HDR_UNIT / bs;
	uint64_t at = ADVFS5_RESERVED / bs, n;

	if (log == 0)
		return false;
	if (m->sector > ADVFS5_HDR_UNIT) {
		fprintf(stderr, "mkfs_advfs: %s: sectors of %u bytes are too "
		    "large\n", m->path, m->sector);
		return false;
	}
	if (m->sector > bs)
		fprintf(stderr, "mkfs_advfs: %s has sectors of %u bytes: a "
		    "power cut can destroy more than one block, better use -b "
		    "%u\n", m->path, m->sector,
		    m->sector <= 16384U ? 16384U : 65536U);
	m->align = m->sector <= 4096U ? 4096U : m->sector <= 16384U ?
	    16384U : 65536U;
	m->nblk = m->size / bs;

	m->cells = at;
	at += CELL_BLKS;
	m->filesets = at;
	at += DIR_BLKS;
	m->files = at;
	at += DIR_BLKS;
	m->root = at++;
	m->bitmap_cnt = div_up(m->nblk, advfs5_group_blks(bs));
	m->summary = at++;
	n = m->bitmap_cnt;
	for (m->levels = 0; m->levels == 0 || n > 1U; m->levels++) {
		n = div_up(n, advfs5_per_blk(bs, m->levels == 0 ?
		    sizeof(advfs5_area_t) : sizeof(advfs5_areas_t)));
		m->level[m->levels] = n;
		at += n;
	}
	m->bitmap = at;
	at += m->bitmap_cnt;
	m->used = at;

	/* A unit has the alignment of all sectors and all blocks */
	m->log = div_up(at, far_len) * far_len;
	m->log_cnt = log / bs;
	m->far_copy = (m->nblk / far_len - 1U) * far_len;
	m->meta_copy = m->far_copy - 1U;
	if (m->meta_copy < m->nblk / 2U ||
	    m->meta_copy < m->log + m->log_cnt) {
		fprintf(stderr, "mkfs_advfs: %s: size too small\n", m->path);
		return false;
	}
	return true;
}

/* The first block behind blk where all blocks up to it are in use, or none */
static uint64_t
same_until(const struct v5 *m, uint64_t blk, bool *used)
{
	const uint64_t at[] = { 0, m->used, m->log, m->log + m->log_cnt,
	    m->meta_copy, m->far_copy + ADVFS5_HDR_UNIT / m->blk_size,
	    /* There is nothing behind the end that could be free */
	    m->nblk, UINT64_MAX };
	uint32_t i;

	for (i = 0; blk >= at[i + 1U]; i++)
		;
	*used = i % 2U == 0;
	return at[i + 1U];
}

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

/* Start a block of metadata in mk->buf */
static uint8_t *
begin(struct make *mk, uint64_t blk, uint32_t magic, uint64_t fileset,
    uint64_t file, uint32_t reuse, uint64_t pos)
{
	const struct advfs5_blk_owner owner = {
		.magic = magic, .fileset = fileset, .file = file,
		.reuse = reuse, .pos = pos,
	};

	advfs5_blk_init(mk->buf, mk->m->blk_size, mk->h.meta_uuid,
	    advfs5_addr(1, blk), &owner);
	return mk->buf + sizeof(advfs5_blk_t);
}

static bool
finish(struct make *mk, uint64_t blk)
{
	/* No segment of the log has it */
	advfs5_blk_seal(mk->buf, mk->m->blk_size, 0);
	return advfs5_vol_write(&mk->v, blk * mk->m->blk_size, mk->buf,
	    mk->m->blk_size) == ADVFS_E_OK;
}

/* Add a record with len bytes, and return them */
static void *
add_rec(advfs5_cell_t *c, uint32_t type, size_t len)
{
	uint32_t used = ADVFS_R16(c->used);
	advfs5_cellrec_t *r = (void *)(c->recs + used);

	r->type = ADVFS_W16((uint16_t)type);
	r->len = ADVFS_W16((uint16_t)(sizeof(*r) + len));
	r->version = ADVFS5_CR_VERSION;
	used += (uint32_t)(sizeof(*r) + len + 7U) & ~7U;
	c->used = ADVFS_W16((uint16_t)used);
	return r + 1;
}

static advfs5_cell_t *
cell(void *cells, uint32_t n, uint64_t fileset, uint64_t file, uint32_t reuse)
{
	advfs5_cell_t *c = (advfs5_cell_t *)cells + n;

	c->kind = ADVFS5_CELL_FIRST;
	c->fileset = ADVFS_W64(fileset);
	c->file = ADVFS_W64(file);
	c->reuse = ADVFS_W32(reuse);
	return c;
}

static advfs5_file_t *
add_file(const struct make *mk, advfs5_cell_t *c, uint32_t mode)
{
	advfs5_file_t *f = add_rec(c, ADVFS5_CR_FILE, sizeof(*f));

	f->mode = ADVFS_W16((uint16_t)mode);
	f->nlink = ADVFS_W32(1);
	f->atime = f->mtime = f->ctime = f->btime = ADVFS_W64(mk->sec);
	f->atime_ns = f->mtime_ns = f->ctime_ns = f->btime_ns =
	    ADVFS_W32(mk->nsec);
	f->change = ADVFS_W64(1ULL);
	return f;
}

/* The file has one piece */
static void
add_piece(const struct make *mk, advfs5_cell_t *c, advfs5_file_t *f,
    uint64_t blk, uint64_t cnt)
{
	advfs5_extent_t *e = add_rec(c, ADVFS5_CR_EXTENTS, 2U * sizeof(*e));

	e[0].at = ADVFS_W64(advfs5_addr(1, blk));
	e[1].off = ADVFS_W64(cnt);
	f->extents = ADVFS_W64(1ULL);
	f->blks = ADVFS_W64(cnt);
	f->size = ADVFS_W64(cnt * mk->m->blk_size);
}

static void
fixed_file(const struct make *mk, void *cells, uint32_t n, uint64_t blk,
    uint64_t cnt)
{
	advfs5_cell_t *c = cell(cells, n, 0, ADVFS5_FIXED_FILE(1, n), 0);
	advfs5_file_t *f = add_file(mk, c, ADVFS5_FT_REG << ADVFS5_FT_SHIFT |
	    0600U);

	if (cnt > 0)
		add_piece(mk, c, f, blk, cnt);
}

/* The header of the summary, and then a hole in front of each level */
static void
fixed_summary(const struct make *mk, void *cells)
{
	const struct v5 *m = mk->m;
	advfs5_cell_t *c = cell(cells, ADVFS5_FIXED_SUMMARY, 0,
	    ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_SUMMARY), 0);
	advfs5_file_t *f = add_file(mk, c, ADVFS5_FT_REG << ADVFS5_FT_SHIFT |
	    0600U);
	advfs5_extent_t *e = add_rec(c, ADVFS5_CR_EXTENTS,
	    (2U * m->levels + 2U) * sizeof(*e));
	uint64_t at = m->summary, off = 0, n = 1;
	uint32_t i;

	for (i = 0; i <= m->levels; i++) {
		if (i > 0) {
			off = ADVFS5_SUM_BLK(i - 1U);
			n = m->level[i - 1U];
		}
		e->off = ADVFS_W64(off);
		(e++)->at = ADVFS_W64(advfs5_addr(1, at));
		at += n;
		off += n;
		/* This is the end behind the last one */
		e->off = ADVFS_W64(off);
		if (i < m->levels)
			(e++)->at = ADVFS_W64((uint64_t)ADVFS5_EXT_HOLE);
	}
	f->extents = ADVFS_W64(2ULL * m->levels + 1U);
	f->blks = ADVFS_W64(at - m->summary);
	f->size = ADVFS_W64(off * m->blk_size);
}

static void
fixed_volume(const struct make *mk, void *cells)
{
	advfs5_cell_t *c = cell(cells, ADVFS5_FIXED_VOLUME, 0,
	    ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_VOLUME), 0);
	advfs5_volume_t *v = add_rec(c, ADVFS5_CR_VOLUME, sizeof(*v));
	uint64_t n = mk->m->nblk / 20U;

	if (n > RESERVE_MAX / mk->m->blk_size)
		n = RESERVE_MAX / mk->m->blk_size;
	v->reserve = ADVFS_W64(n);
	v->vd_index = ADVFS_W16(1);
	v->nr_vols = ADVFS_W16(1);
	v->member = mk->h.member;
	add_rec(c, ADVFS5_CR_RESERVED, sizeof(advfs5_reserved_t));
}

static void
fixed_fs(const struct make *mk, void *cells)
{
	advfs5_cell_t *c = cell(cells, ADVFS5_FIXED_FS, 0,
	    ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FS), 0);
	advfs5_fs_t *f = add_rec(c, ADVFS5_CR_FS, sizeof(*f));
	advfs5_vols_t *t = add_rec(c, ADVFS5_CR_VOLS, sizeof(*t) +
	    sizeof(advfs5_vol_t));
	advfs5_vol_t *v = (void *)(t + 1);

	f->next_member = ADVFS_W64(ADVFS_R64(mk->h.member) + 1U);
	f->btime = ADVFS_W64(mk->sec);
	f->btime_ns = ADVFS_W32(mk->nsec);
	f->nr_vols = ADVFS_W16(1);
	memcpy(f->name, mk->m->name, strlen(mk->m->name));
	t->count = ADVFS_W16(1);
	v->vd_index = ADVFS_W16(1);
	v->state = ADVFS_W16(ADVFS5_VOL_IN_USE);
	v->blk_cnt = ADVFS_W64(mk->m->nblk);
	v->member = mk->h.member;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

static bool
write_cells(struct make *mk)
{
	const struct v5 *m = mk->m;
	const uint64_t file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_CELLS);
	advfs5_fileset_t *s;
	advfs5_cell_t *c;
	advfs5_file_t *f;
	uint8_t *p;

	/* The map: only its own bit, and that of the fixed cells if they fill
	 * their block.  The spare one is not for other files. */
	p = begin(mk, m->cells, ADVFS5_BLK_MAP, 0, file, 0, 0);
	p[0] = advfs5_cells_per_blk(m->blk_size) > ADVFS5_FIXED_COUNT ? 1 : 3;
	if (!finish(mk, m->cells))
		return false;

	p = begin(mk, m->cells + 1U, ADVFS5_BLK_CELLS, 0, file, 0, 1);
	fixed_file(mk, p, ADVFS5_FIXED_CELLS, m->cells, CELL_BLKS);
	fixed_file(mk, p, ADVFS5_FIXED_BITMAP, m->bitmap, m->bitmap_cnt);
	fixed_summary(mk, p);
	fixed_file(mk, p, ADVFS5_FIXED_WORK, 0, 0);
	fixed_file(mk, p, ADVFS5_FIXED_FILESETS, m->filesets, DIR_BLKS);
	fixed_volume(mk, p);
	fixed_fs(mk, p);
	if (!finish(mk, m->cells + 1U))
		return false;
	((advfs5_blk_t *)(void *)mk->buf)->addr =
	    ADVFS_W64(advfs5_addr(1, m->meta_copy));
	if (!finish(mk, m->meta_copy))
		return false;

	p = begin(mk, m->cells + 2U, ADVFS5_BLK_CELLS, 0, file, 0, 2);
	c = cell(p, CELL_FSET, 0, ADVFS5_DIRECTORY_FILE(FSET), REUSE);
	f = add_file(mk, c, ADVFS5_FT_REG << ADVFS5_FT_SHIFT | 0600U);
	add_piece(mk, c, f, m->files, DIR_BLKS);
	s = add_rec(c, ADVFS5_CR_FILESET, sizeof(*s));
	memcpy(s->name, m->fileset, strlen(m->fileset));
	s->files = ADVFS_W64(1ULL);
	s->blks = ADVFS_W64(1ULL);
	s->btime = ADVFS_W64(mk->sec);
	c = cell(p, CELL_ROOT, FSET, ADVFS5_FILE_ROOT, REUSE);
	f = add_file(mk, c, ADVFS5_FT_DIR << ADVFS5_FT_SHIFT | 0755U);
	add_piece(mk, c, f, m->root, 1);
	f->nlink = ADVFS_W32(2);
	f->parent = ADVFS_W64((uint64_t)ADVFS5_FILE_ROOT);
	f->parent_reuse = ADVFS_W32(REUSE);
	return finish(mk, m->cells + 2U);
}

/* A file directory with one file, whose number is n */
static bool
write_dir(struct make *mk, uint64_t at, uint64_t file, uint32_t reuse,
    uint32_t n, uint32_t cell_no)
{
	advfs5_filenum_t *e;

	begin(mk, at, ADVFS5_BLK_MAP, 0, file, reuse, 0)[0] = 1;
	if (!finish(mk, at))
		return false;
	e = (void *)begin(mk, at + 1U, ADVFS5_BLK_FILES, 0, file, reuse, 1);
	e[n].cell = ADVFS_W64(advfs5_cell_addr(1, 2, cell_no));
	e[n].reuse = ADVFS_W32(REUSE);
	return finish(mk, at + 1U);
}

static bool
write_root(struct make *mk)
{
	(void)begin(mk, mk->m->root, ADVFS5_BLK_FOLDER, FSET, ADVFS5_FILE_ROOT,
	    REUSE, 0);
	advfs5_folder_init(mk->buf, mk->m->blk_size, ADVFS5_FILE_ROOT, REUSE);
	return finish(mk, mk->m->root);
}

/* ------------------------------------------------------------------ */
/* Free space                                                         */
/* ------------------------------------------------------------------ */

/* Set the bits of the bitmap block with this first block of the volume */
static void
make_bits(const struct v5 *m, uint8_t *bits, uint64_t first, advfs5_area_t *a)
{
	const uint64_t end = first + advfs5_group_blks(m->blk_size);
	uint32_t free = 0, longest = 0, head = 0, tail = 0, runs = 0, len;
	uint64_t at, next, i;
	bool used;

	for (at = first; at < end; at = next) {
		next = same_until(m, at, &used);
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
		for (i = at - first; i < next - first; i++) {
			if (i % 8U == 0 && next - first - i >= 8U) {
				bits[i / 8U] = 0xff;
				i += 7U;
			} else {
				bits[i / 8U] |= (uint8_t)(1U << i % 8U);
			}
		}
	}
	a->free = ADVFS_W32(free);
	a->longest = ADVFS_W32(longest);
	a->head = ADVFS_W32(head);
	a->tail = ADVFS_W32(tail);
	a->runs = ADVFS_W32(runs);
}

static void
add_area(advfs5_areas_t *s, uint64_t free, uint32_t longest)
{
	s->free = ADVFS_W64(ADVFS_R64(s->free) + free);
	if (longest > ADVFS_R32(s->longest))
		s->longest = ADVFS_W32(longest);
}

/* The bitmap, and level 0 of the summary: a second buffer has its block */
static bool
write_bitmap(struct make *mk, uint8_t *area)
{
	const struct v5 *m = mk->m;
	const uint64_t file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_BITMAP);
	const uint32_t n = advfs5_per_blk(m->blk_size, sizeof(advfs5_area_t));
	uint8_t *bitmap = mk->buf;
	advfs5_area_t *a = NULL;
	uint64_t i;
	bool ok = true;

	for (i = 0; i < m->bitmap_cnt && ok; i++) {
		if (i % n == 0) {
			mk->buf = area;
			a = (void *)begin(mk, m->summary + 1U + i / n,
			    ADVFS5_BLK_SUMMARY, 0, ADVFS5_FIXED_FILE(1,
			    ADVFS5_FIXED_SUMMARY), 0, ADVFS5_SUM_BLK(0) +
			    i / n);
			mk->buf = bitmap;
		}
		make_bits(m, begin(mk, m->bitmap + i, ADVFS5_BLK_BITMAP, 0,
		    file, 0, i), i * advfs5_group_blks(m->blk_size),
		    &a[i % n]);
		add_area(&mk->sum[i / n], ADVFS_R32(a[i % n].free),
		    ADVFS_R32(a[i % n].longest));
		ok = finish(mk, m->bitmap + i);
		if (ok && (i % n == n - 1U || i == m->bitmap_cnt - 1U)) {
			mk->buf = area;
			ok = finish(mk, m->summary + 1U + i / n);
			mk->buf = bitmap;
		}
	}
	return ok;
}

/* The levels above it, and the header of the summary */
static bool
write_summary(struct make *mk)
{
	const struct v5 *m = mk->m;
	const uint64_t file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_SUMMARY);
	const uint32_t n = advfs5_per_blk(m->blk_size, sizeof(advfs5_areas_t));
	uint64_t at = m->summary + 1U + m->level[0], i;
	advfs5_summary_t *s;
	advfs5_areas_t *a, sum;
	uint32_t l, k;

	for (l = 1; l < m->levels; l++) {
		for (i = 0; i < m->level[l]; i++) {
			a = (void *)begin(mk, at, ADVFS5_BLK_SUMMARY, 0, file,
			    0, ADVFS5_SUM_BLK(l) + i);
			memset(&sum, 0, sizeof(sum));
			for (k = 0; k < n && i * n + k < m->level[l - 1U];
			    k++) {
				a[k] = mk->sum[i * n + k];
				add_area(&sum, ADVFS_R64(a[k].free),
				    ADVFS_R32(a[k].longest));
			}
			/* What was there is in the block already */
			mk->sum[i] = sum;
			if (!finish(mk, at++))
				return false;
		}
	}
	s = (void *)begin(mk, m->summary, ADVFS5_BLK_SUMMARY, 0, file, 0, 0);
	s->version = ADVFS_W32(ADVFS5_SUM_VERSION);
	s->levels = (uint8_t)m->levels;
	s->count = ADVFS_W64(m->bitmap_cnt);
	return finish(mk, m->summary);
}

/* ------------------------------------------------------------------ */
/* The volume                                                         */
/* ------------------------------------------------------------------ */

static bool
make_header(struct make *mk)
{
	const struct v5 *m = mk->m;
	advfs5_hdr_t *h = &mk->h;

	memset(h, 0, sizeof(*h));
	if (!make_random(h->meta_uuid, sizeof(h->meta_uuid)) ||
	    !make_random(h->hash_seed, sizeof(h->hash_seed)))
		return false;
	/* As for a random UUID */
	h->meta_uuid[6] = (uint8_t)((h->meta_uuid[6] & 0x0fU) | 0x40U);
	h->meta_uuid[8] = (uint8_t)((h->meta_uuid[8] & 0x3fU) | 0x80U);
	memcpy(h->uuid, h->meta_uuid, sizeof(h->uuid));
	h->magic = ADVFS_W32(ADVFS_MAGIC_V5);
	h->layout_rev = ADVFS_W32(ADVFS5_LAYOUT_REV);
	h->generation = ADVFS_W64(1ULL);
	h->pos = ADVFS_W64((uint64_t)ADVFS5_HDR_POS);
	h->blk_cnt = ADVFS_W64(m->nblk);
	h->blk_size = ADVFS_W32(m->blk_size);
	h->align_size = ADVFS_W32(m->align);
	h->vd_index = ADVFS_W16(1);
	h->log_blk = ADVFS_W64(m->log);
	h->log_blk_cnt = ADVFS_W64(m->log_cnt);
	h->meta_blk = ADVFS_W64(m->cells + ADVFS5_FIXED_BLK);
	h->far_pos = ADVFS_W64(m->far_copy * m->blk_size);
	h->dev_size = ADVFS_W64(advfs_io_posix_size(mk->v.fd));
	h->hash_type = ADVFS_W16(ADVFS5_HASH_SIPHASH_2_4);
	h->member = ADVFS_W64(1ULL);
	h->meta_copy = ADVFS_W64(m->meta_copy);
	advfs5_hdr_seal(h);

	/* All others use it from here, although it is not on the disk */
	mk->v.h = h;
	mk->v.vd = 1;
	mk->v.nblk = m->nblk;
	mk->v.blk_size = m->blk_size;
	mk->v.blk_bits = advfs5_hdr_blk_bits(h);
	return advfs5_hdr_check(h, ADVFS5_HDR_POS) == ADVFS5_HDR_OK;
}

/* Not one of the copies may stay if the others are missing */
static void
clear_headers(struct make *mk)
{
	const uint64_t pos[] = { ADVFS_R64(mk->h.far_pos), ADVFS5_HDR_NEAR_POS,
	    ADVFS5_HDR_POS };
	bool ok = true;
	uint32_t i;

	memset(mk->buf, 0, mk->m->blk_size);
	for (i = 0; i < 3U; i++)
		ok = advfs5_vol_write(&mk->v, pos[i], mk->buf,
		    mk->m->blk_size) == ADVFS_E_OK && ok;
	if (advfs5_vol_flush(&mk->v) != ADVFS_E_OK || !ok)
		fprintf(stderr, "mkfs_advfs: cannot clear the header: do not "
		    "use the volume\n");
}

/* The copies first, as for each change of the header */
static bool
write_headers(struct make *mk)
{
	const uint64_t pos[] = { ADVFS_R64(mk->h.far_pos), ADVFS5_HDR_NEAR_POS,
	    ADVFS5_HDR_POS };
	uint32_t i;

	for (i = 0; i < 3U; i++) {
		/* The whole block, which has nothing else */
		memset(mk->buf, 0, mk->m->blk_size);
		mk->h.pos = ADVFS_W64(pos[i]);
		advfs5_hdr_seal(&mk->h);
		memcpy(mk->buf, &mk->h, sizeof(mk->h));
		if (advfs5_vol_write(&mk->v, pos[i], mk->buf,
		    mk->m->blk_size) != ADVFS_E_OK ||
		    advfs5_vol_flush(&mk->v) != ADVFS_E_OK)
			return false;
		if (advfs5_vol_read(&mk->v, pos[i] / mk->m->blk_size,
		    mk->buf) != 0 ||
		    memcmp(mk->buf, &mk->h, sizeof(mk->h)) != 0 ||
		    advfs5_hdr_check(&mk->h, pos[i]) != ADVFS5_HDR_OK) {
			fprintf(stderr, "mkfs_advfs: the header at byte %"
			    PRIu64 " is not as it was written\n", pos[i]);
			return false;
		}
	}
	return true;
}

static bool
write_all(struct make *mk, uint8_t *area)
{
	const uint64_t filesets = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FILESETS);

	if (!write_cells(mk) ||
	    !write_dir(mk, mk->m->filesets, filesets, 0, FSET, CELL_FSET) ||
	    !write_dir(mk, mk->m->files, ADVFS5_DIRECTORY_FILE(FSET), REUSE,
	    ADVFS5_FILE_ROOT, CELL_ROOT) || !write_root(mk) ||
	    !write_bitmap(mk, area) || !write_summary(mk) ||
	    advfs5_jrnl_format(&mk->v) != ADVFS_E_OK ||
	    advfs5_vol_flush(&mk->v) != ADVFS_E_OK) {
		fprintf(stderr, "mkfs_advfs: %s: writing failed\n",
		    mk->m->path);
		return false;
	}
	return true;
}

int
v5_make(const struct v5 *m, int fd)
{
	advfs5_check_res_t res;
	struct timeval tv;
	struct make mk;
	uint8_t *area;
	int ret = -1;

	memset(&mk, 0, sizeof(mk));
	mk.m = m;
	mk.v.path = m->path;
	mk.v.fd = fd;
	mk.v.rw = true;
	mk.v.sector = m->sector;
	gettimeofday(&tv, NULL);
	mk.sec = (uint64_t)tv.tv_sec;
	mk.nsec = (uint32_t)tv.tv_usec * 1000U;
	mk.buf = malloc(m->blk_size);
	area = malloc(m->blk_size);
	mk.sum = calloc((size_t)m->level[0], sizeof(*mk.sum));
	if (mk.buf == NULL || area == NULL || mk.sum == NULL) {
		fprintf(stderr, "mkfs_advfs: not enough memory\n");
		goto out;
	}
	if (!make_header(&mk)) {
		fprintf(stderr, "mkfs_advfs: %s: cannot make a header\n",
		    m->path);
		goto out;
	}
	if (!write_all(&mk, area))
		goto out;
	/* Read all of it as the other tools do.  They share the headers of the
	 * format and a few helpers with this file, but not the layout. */
	if (advfs5_check(&mk.v, 1, stderr, &res) != ADVFS_E_OK ||
	    res.nerr + res.nfix + res.nleak + res.nold > 0 || res.replay) {
		fprintf(stderr, "mkfs_advfs: the new volume has errors\n");
		goto out;
	}
	if (write_headers(&mk)) {
		ret = 0;
	} else {
		fprintf(stderr, "mkfs_advfs: %s: writing the header failed\n",
		    m->path);
		clear_headers(&mk);
	}
out:
	free(mk.buf);
	free(area);
	free(mk.sum);
	return ret;
}
