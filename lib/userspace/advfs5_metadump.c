/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_metadump.c -- copy the metadata of a filesystem of version 5 without
 * the contents of files
 *
 * The check reads all blocks of metadata, and says which ones that were.
 */
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods5_log.h"
#include "advfs/ods_endian.h"
#include "advfs5_check.h"
#include "advfs5_crc.h"
#include "advfs5_folder.h"
#include "advfs5_fs.h"
#include "advfs5_metadump.h"
#include "advfs5_index.h"
#include "advfs5_tree.h"
#include "advfs_io_posix.h"
#include "advfs_scramble.h"

#define HDR_LEN		4096U		/* that has to fit for a header */

struct md5 {
	advfs5_view_t	 fs;
	advfs5_seen_t	 seen;
	FILE		*log;
	bool		 scramble;
	uint8_t		 key[16];
	uint8_t		*buf;		/* one block */
	uint64_t	 nleft;		/* blocks and cells that were left
					 * out */
	bool		 bad;
};

static bool
is_set(const uint8_t *bits, uint64_t n)
{
	return bits[n / 8U] >> n % 8U & 1U;
}

/* ------------------------------------------------------------------ */
/* Other names, and no contents                                       */
/* ------------------------------------------------------------------ */

/* A name in a field of len bytes, which ends at the first zero */
static void
field(const struct md5 *md, uint8_t *name, size_t len)
{
	size_t n = 0;

	while (n < len && name[n] != '\0')
		n++;
	advfs_scramble(md->key, name, n);
	memset(name + n, 0, len - n);
}

static uint32_t
crc_of_zeros(uint32_t len)
{
	static const uint8_t zero[ADVFS5_ATTR_MAX_VALUE];

	return advfs5_crc32c(zero, len < sizeof(zero) ? len : sizeof(zero));
}

/* The first record of an attribute.  A list of blocks stays. */
static void
attribute(const struct md5 *md, uint8_t *p, uint32_t len)
{
	advfs5_attr_t *a = (void *)p;
	const uint32_t name = ((uint32_t)a->name_len + 7U) & ~7U;

	/* The check of the cell has seen that the name is inside */
	p += sizeof(*a);
	len -= (uint32_t)sizeof(*a);
	advfs_scramble(md->key, p, a->name_len);
	memset(p + a->name_len, 0, name - a->name_len);
	if (!(ADVFS_R16(a->flags) & ADVFS5_ATTR_BLKS))
		memset(p + name, 0, len - name);
	a->crc32c = ADVFS_W32(crc_of_zeros(ADVFS_R32(a->value_len)));
}

/* Fields that nobody reads yet, in a record with the length that its type has */
static void
spares(uint32_t type, uint8_t *p, uint32_t len)
{
	advfs5_file_t *f = (void *)p;
	advfs5_volume_t *v = (void *)p;
	advfs5_fs_t *fs = (void *)p;
	advfs5_vol_t *e;
	uint32_t i;

	switch (type) {
	case ADVFS5_CR_FILE:
		f->spare1 = 0;
		memset(f->spare2, 0, sizeof(f->spare2));
		break;
	case ADVFS5_CR_ROOT:
	case ADVFS5_CR_INDEX:
		memset(((advfs5_root_t *)(void *)p)->spare, 0,
		    sizeof(((advfs5_root_t *)NULL)->spare));
		break;
	case ADVFS5_CR_DATA:
	case ADVFS5_CR_ATTR_MORE:
		((advfs5_part_t *)(void *)p)->spare = 0;
		break;
	case ADVFS5_CR_ATTR:
		((advfs5_attr_t *)(void *)p)->spare = 0;
		break;
	case ADVFS5_CR_FILESET:
		((advfs5_fileset_t *)(void *)p)->spare = 0;
		break;
	case ADVFS5_CR_VOLUME:
		v->spare1 = 0;
		memset(v->spare2, 0, sizeof(v->spare2));
		break;
	case ADVFS5_CR_FS:
		fs->spare1 = 0;
		memset(fs->spare2, 0, sizeof(fs->spare2));
		break;
	case ADVFS5_CR_VOLS:
		((advfs5_vols_t *)(void *)p)->spare = 0;
		e = (void *)(p + sizeof(advfs5_vols_t));
		for (i = 0; i < (len - sizeof(advfs5_vols_t)) / sizeof(*e);
		    i++) {
			e[i].spare1 = 0;
			memset(e[i].spare2, 0, sizeof(e[i].spare2));
		}
		break;
	case ADVFS5_CR_RESERVED:
		memset(p, 0, len);
		break;
	default:
		break;
	}
}

/* more: a list of blocks goes on here.  False if something in the cell is not
 * known, as that can be a name. */
static bool
cell(const struct md5 *md, advfs5_cell_t *c, bool more)
{
	const advfs5_cellrec_t *r = NULL;
	uint32_t len, end = 0;
	uint8_t *p;

	if (c->kind == ADVFS5_CELL_FREE) {
		memset(c, 0, sizeof(*c));
		return true;
	}
	memset(c->spare, 0, sizeof(c->spare));
	while ((r = advfs5_cellrec_next(c, r)) != NULL) {
		if (!advfs5_cellrec_known(r))
			return false;
		p = c->recs + ((const uint8_t *)(r + 1) - c->recs);
		memset(((advfs5_cellrec_t *)(void *)p - 1)->spare, 0,
		    sizeof(r->spare));
		len = ADVFS_R16(r->len) - (uint32_t)sizeof(*r);
		spares(ADVFS_R16(r->type), p, len);
		end = (uint32_t)(p - c->recs) + len;
		memset(p + len, 0, ((end + 7U) & ~7U) - end);
		end = (end + 7U) & ~7U;
		switch (ADVFS_R16(r->type)) {
		case ADVFS5_CR_DATA:
			/* It can be the target of a link */
			memset(p + sizeof(advfs5_part_t), 'x', len -
			    sizeof(advfs5_part_t));
			break;
		case ADVFS5_CR_ATTR:
			attribute(md, p, len);
			break;
		case ADVFS5_CR_ATTR_MORE:
			if (!more)
				memset(p + sizeof(advfs5_part_t), 0, len -
				    sizeof(advfs5_part_t));
			break;
		case ADVFS5_CR_FILESET:
			field(md, ((advfs5_fileset_t *)(void *)p)->name,
			    sizeof(((advfs5_fileset_t *)NULL)->name));
			break;
		case ADVFS5_CR_FS:
			field(md, ((advfs5_fs_t *)(void *)p)->name,
			    sizeof(((advfs5_fs_t *)NULL)->name));
			break;
		default:
			break;		/* only numbers */
		}
	}
	/* What was there before */
	memset(c->recs + end, 0, sizeof(c->recs) - end);
	return true;
}

static void
cells(struct md5 *md)
{
	const uint32_t size = md->fs.blk_size, per = advfs5_cells_per_blk(size);
	const advfs5_blk_t *b = (const void *)md->buf;
	advfs5_cell_t *c = (void *)(md->buf + sizeof(*b));
	const uint32_t vd = (uint32_t)(ADVFS_R64(b->file) / 256U);
	const uint64_t pos = ADVFS_R64(b->pos);
	uint32_t i, type;
	bool more;

	for (i = 0; i < per; i++) {
		more = vd <= ADVFS5_MAX_VD &&
		    pos < md->seen.nmore[vd] / per &&
		    is_set(md->seen.more[vd], pos * per + i);
		if (advfs5_cell_check(&c[i], size, NULL, &type) ==
		    ADVFS5_CELL_OK && cell(md, &c[i], more))
			continue;
		memset(&c[i], 0, sizeof(c[i]));
		md->nleft++;
	}
	/* Behind the last one */
	memset(&c[per], 0, size - sizeof(*b) - per * sizeof(*c));
}

static bool
folder(const struct md5 *md)
{
	const uint32_t size = md->fs.blk_size;
	const enum advfs5_folder_state state = advfs5_folder_check(md->buf,
	    size, &(uint32_t){ 0 });
	const advfs5_dirent_t *e = NULL;
	advfs5_folder_t *h = (void *)(md->buf + sizeof(advfs5_blk_t));
	uint8_t *p;

	if (state != ADVFS5_FOLDER_OK && state != ADVFS5_FOLDER_LARGEST)
		return false;
	memset(h->spare, 0, sizeof(h->spare));
	while ((e = advfs5_dirent_next(md->buf, size, e)) != NULL) {
		p = md->buf + ((const uint8_t *)(e + 1) - md->buf);
		advfs_scramble(md->key, p, e->name_len);
		memset(p + e->name_len, 0, ADVFS_R16(e->len) - sizeof(*e) -
		    e->name_len);
	}
	return true;
}

/* n entries, of size bytes each, are used in the block at the byte from */
static void
clear_from(struct md5 *md, uint64_t from, uint64_t n, uint32_t size)
{
	const uint32_t max = md->fs.blk_size;

	if (from < max && n < (max - from) / size)
		memset(md->buf + from + n * size, 0, max - from - n * size);
}

/* What is behind the last block of the volume counts as used */
static void
bitmap(struct md5 *md, uint64_t pos)
{
	const uint32_t vd = (uint32_t)(ADVFS_R64(((const advfs5_blk_t *)
	    (const void *)md->buf)->file) / 256U);
	const uint32_t bits = advfs5_group_blks(md->fs.blk_size);
	uint8_t *p = md->buf + sizeof(advfs5_blk_t);
	uint64_t nblk, i;

	if (vd > ADVFS5_MAX_VD || md->fs.vol[vd] == NULL)
		return;
	nblk = md->fs.vol[vd]->nblk;
	for (i = pos > nblk / bits ? 0 : pos < nblk / bits ? bits :
	    nblk % bits; i < bits; i++)
		p[i / 8U] |= (uint8_t)(1U << i % 8U);
}

static void
summary(struct md5 *md, uint64_t pos)
{
	const uint32_t size = md->fs.blk_size;
	const uint32_t vd = (uint32_t)(ADVFS_R64(((const advfs5_blk_t *)
	    (const void *)md->buf)->file) / 256U);
	advfs5_summary_t *h = (void *)(md->buf + sizeof(advfs5_blk_t));
	const uint32_t bits = advfs5_group_blks(size);
	uint32_t l = 0, len = sizeof(advfs5_area_t), per;
	uint64_t n;

	if (pos < ADVFS5_SUM_BLK(0)) {
		memset(h->spare, 0, sizeof(h->spare));
		clear_from(md, sizeof(advfs5_blk_t), 1, sizeof(*h));
		return;
	}
	if (vd > ADVFS5_MAX_VD || md->fs.vol[vd] == NULL)
		return;
	/* The entries of the level, and then those before this block */
	n = (md->fs.vol[vd]->nblk + bits - 1U) / bits;
	for (; l < (pos >> 32) - 1U && n > 1U; l++) {
		per = advfs5_per_blk(size, len);
		n = (n + per - 1U) / per;
		len = sizeof(advfs5_areas_t);
	}
	per = advfs5_per_blk(size, len);
	pos = (pos & UINT32_MAX) * per;
	clear_from(md, sizeof(advfs5_blk_t), n > pos ? n - pos : 0, len);
}

/* Blocks with numbers only: their spare fields, and what follows them */
static void
numbers(struct md5 *md)
{
	const uint32_t size = md->fs.blk_size;
	advfs5_blk_t *b = (void *)md->buf;
	uint8_t *p = md->buf + sizeof(*b);
	const uint64_t pos = ADVFS_R64(b->pos);
	advfs5_tree_t *t = (void *)p;
	advfs5_filenum_t *f = (void *)p;
	advfs5_work_t *w = (void *)p;
	uint32_t i, n;

	switch (ADVFS_R32(b->magic)) {
	case ADVFS5_BLK_TREE:
		memset(t->spare, 0, sizeof(t->spare));
		clear_from(md, sizeof(*b) + sizeof(*t), ADVFS_R32(t->count),
		    sizeof(advfs5_extent_t));
		break;
	case ADVFS5_BLK_FILES:
		n = advfs5_per_blk(size, sizeof(*f));
		for (i = 0; i < n; i++)
			f[i].spare = 0;
		clear_from(md, sizeof(*b), n, sizeof(*f));
		break;
	case ADVFS5_BLK_WORK:
		n = advfs5_per_blk(size, sizeof(*w));
		for (i = 0; i < n; i++) {
			w[i].spare = 0;
			if (w[i].file == 0)
				memset(&w[i], 0, sizeof(w[i]));
		}
		clear_from(md, sizeof(*b), n, sizeof(*w));
		break;
	case ADVFS5_BLK_BITMAP:
		bitmap(md, pos);
		break;
	case ADVFS5_BLK_SUMMARY:
		summary(md, pos);
		break;
	default:
		break;			/* bits, or quotas */
	}
}

/* ------------------------------------------------------------------ */
/* The index of a folder, for the other names                         */
/* ------------------------------------------------------------------ */

static bool
is_again(const advfs5_view_t *fs, uint64_t addr)
{
	size_t i;

	for (i = 0; i < fs->nagain; i++) {
		if (fs->again[i].addr == addr)
			return true;
	}
	return false;
}

/* The names in the folder, as they are and as they will be.  Errors as for
 * advfs5_fs_block(). */
static int
both_names(struct md5 *md, const struct advfs5_folder_at *x,
    const advfs5_cell_t *c, advfs5_names_t *is, advfs5_names_t *will)
{
	const uint8_t *seed = md->fs.vol[1]->h->hash_seed;
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FOLDER, .fileset = x->fileset,
		.file = x->file, .reuse = x->reuse,
	};
	const advfs5_dirent_t *e;
	advfs5_map_t map;
	uint32_t at;
	int rc, twice;

	memset(&map, 0, sizeof(map));
	rc = advfs5_fs_map(&md->fs, c, &map);
	for (; rc == ADVFS_E_OK && owner.pos < map.end; owner.pos++) {
		rc = advfs5_fs_block(&md->fs, &map, &owner, md->buf);
		if (rc == ADVFS_E_OK && advfs5_folder_check(md->buf,
		    md->fs.blk_size, &at) != ADVFS5_FOLDER_OK)
			rc = ADVFS_E_CORRUPT;
		for (twice = 0; rc == ADVFS_E_OK && twice < 2; twice++) {
			for (e = NULL; (e = advfs5_dirent_next(md->buf,
			    md->fs.blk_size, e)) != NULL; ) {
				if (e->file != 0 && !advfs5_names_add(twice ?
				    will : is, seed, e, owner.pos))
					rc = ADVFS_E_NOMEM;
			}
			if (twice == 0)
				(void)folder(md);
		}
	}
	advfs5_map_free(&map);
	return rc;
}

/* The blocks of the tree from addr on get the keys and blocks in l, from number
 * *next on.  *first gets the first key. */
static int
new_keys(struct md5 *md, uint64_t addr, const advfs5_names_t *l, size_t *next,
    uint64_t *first)
{
	const uint32_t size = md->fs.blk_size;
	uint8_t *data = malloc(size);
	advfs5_tree_t *t = (void *)(data + sizeof(advfs5_blk_t));
	advfs5_extent_t *e = (void *)(t + 1);
	uint64_t key;
	uint32_t i;
	int rc;

	if (data == NULL)
		return ADVFS_E_NOMEM;
	rc = advfs5_fs_raw(&md->fs, advfs5_addr_vd(addr), advfs5_addr_blk(addr),
	    data);
	/* advfs5_fs_index() has seen that the blocks are right, and l has as
	 * many names */
	for (i = 0; rc == ADVFS_E_OK && i < ADVFS_R32(t->count); i++) {
		if (t->level == 0) {
			key = l->e[*next].key;
			e[i].off = ADVFS_W64(key);
			e[i].at = ADVFS_W64(l->e[(*next)++].blk);
		} else {
			rc = new_keys(md, ADVFS_R64(e[i].at), l, next, &key);
			if (i > 0)
				e[i].off = ADVFS_W64(key);
		}
		if (i == 0)
			*first = key;
	}
	if (rc != ADVFS_E_OK) {
		free(data);
		return rc;
	}
	advfs5_blk_seal(data, size, 0);
	return advfs5_fs_again(&md->fs, addr, data) ? rc : ADVFS_E_NOMEM;
}

/*
 * The index of this folder for the names that the copy has.  One that is wrong
 * gets none, and then its blocks are left out.  ADVFS_E_OK or ADVFS_E_NOMEM.
 */
static int
other_index(struct md5 *md, const struct advfs5_folder_at *x)
{
	const struct advfs5_cell_owner owner = {
		.fileset = x->fileset, .file = x->file, .reuse = x->reuse,
	};
	advfs5_names_t ix, is, will;
	const advfs5_root_t *r;
	uint64_t first;
	advfs5_cell_t c;
	size_t i = 0;
	int rc;

	memset(&ix, 0, sizeof(ix));
	memset(&is, 0, sizeof(is));
	memset(&will, 0, sizeof(will));
	rc = advfs5_fs_cell(&md->fs, x->cell, &owner, &c);
	r = rc == ADVFS_E_OK ? advfs5_cellrec_find(&c, ADVFS5_CR_INDEX) : NULL;
	if (r != NULL && r->height > 0 && r->hash == ADVFS5_HASH_SIPHASH_2_4) {
		rc = advfs5_fs_index(&md->fs, &c, r, &ix);
		if (rc == ADVFS_E_OK)
			rc = both_names(md, x, &c, &is, &will);
		if (rc == ADVFS_E_OK && advfs5_names_differ(&ix, &is) == NULL) {
			/* Names with the same hash get their positions */
			advfs5_names_sort(&will);
			for (i = 1; i < will.n; i++) {
				if (will.e[i].key == (will.e[i - 1U].key &
				    ~(uint64_t)ADVFS5_INDEX_MAX_SAME))
					will.e[i].key = will.e[i - 1U].key + 1U;
			}
			i = 0;
			rc = new_keys(md, ADVFS_R64(r->root), &will, &i,
			    &first);
		}
	}
	advfs5_names_free(&ix);
	advfs5_names_free(&is);
	advfs5_names_free(&will);
	return rc == ADVFS_E_NOMEM ? rc : ADVFS_E_OK;
}

/* The block in md->buf.  False if it has to be left out. */
static bool
scramble_blk(struct md5 *md, uint32_t vd, uint64_t blk)
{
	const uint32_t size = md->fs.blk_size;
	advfs5_blk_t *b = (void *)md->buf;
	bool ok = true;
	uint32_t at;

	if (advfs5_blk_check(md->buf, size, md->fs.vol[vd]->h->meta_uuid,
	    advfs5_addr(vd, blk), NULL) != ADVFS5_BLK_OK)
		return false;
	switch (ADVFS_R32(b->magic)) {
	case ADVFS5_BLK_CELLS:
		cells(md);
		break;
	case ADVFS5_BLK_FOLDER:
		ok = folder(md);
		break;
	case ADVFS5_BLK_TREE:
		/* The hash of a name can tell what it was.  A damaged block can
		 * have some, too, whatever it says of itself. */
		ok = advfs5_tree_check(md->buf, size, &at) == ADVFS5_TREE_OK &&
		    (ADVFS_R16(((const advfs5_tree_t *)(const void *)(b +
		    1))->type) != ADVFS5_TREE_NAMES ||
		    is_again(&md->fs, advfs5_addr(vd, blk)));
		numbers(md);
		break;
	case ADVFS5_BLK_MAP:
	case ADVFS5_BLK_FILES:
	case ADVFS5_BLK_BITMAP:
	case ADVFS5_BLK_SUMMARY:
	case ADVFS5_BLK_WORK:
	case ADVFS5_BLK_QUOTA:
		numbers(md);
		break;
	default:
		ok = false;
	}
	/* The log starts again, so no block may name a segment of the old */
	b->spare1 = 0;
	memset(b->spare2, 0, sizeof(b->spare2));
	if (ok)
		advfs5_blk_seal(md->buf, size, 0);
	return ok;
}

/* ------------------------------------------------------------------ */
/* Images                                                             */
/* ------------------------------------------------------------------ */

/* False if it could not be written, with errno */
static bool
put(int fd, uint64_t pos, const void *p, size_t len)
{
	const uint8_t *data = p;
	size_t i;
	ssize_t n;

	for (i = 0; i < len && data[i] == 0; i++)
		;
	if (i == len)
		return true;		/* a hole */
	for (i = 0; i < len; i += (size_t)n) {
		n = pwrite(fd, data + i, len - i, (off_t)(pos + i));
		if (n < 0 && errno == EINTR)
			n = 0;
		else if (n <= 0)
			return false;
	}
	return true;
}

static bool
is_zero(const uint8_t *p, size_t len)
{
	while (len > 0 && p[len - 1U] == 0)
		len--;
	return len == 0;
}

static bool
put_headers(struct md5 *md, const advfs5_dev_t *v, int fd)
{
	const advfs5_copy_t *c;
	advfs5_hdr_t h;
	uint32_t i;

	for (i = 0; i < ADVFS5_COPIES; i++) {
		c = &v->hdrs.copy[i];
		if (c->pos == 0 || c->pos > v->hdrs.size - HDR_LEN)
			continue;
		if (c->err != 0) {
			fprintf(md->log, "Volume %u, byte %" PRIu64 " cannot "
			    "be read.\n", v->vd, c->pos);
			md->bad = true;
			continue;
		}
		/* One that is damaged can still show how that happened, but
		 * without its magic number it can be anything */
		if (md->scramble ? c->state != ADVFS5_HDR_OK :
		    c->state == ADVFS5_HDR_NONE) {
			md->nleft += !is_zero((const uint8_t *)&c->h,
			    sizeof(c->h));
			continue;
		}
		/* What follows it can be anything */
		h = c->h;
		if (md->scramble) {
			h.spare1 = 0;
			memset(h.spare2, 0, sizeof(h.spare2));
			memset(h.spare3, 0, sizeof(h.spare3));
			advfs5_hdr_seal(&h);
		}
		if (!put(fd, c->pos, &h, sizeof(h)))
			return false;
	}
	return true;
}

/* The bytes of the log at p that are not from a time before the log: an anchor,
 * or a whole page of the ring */
static size_t
log_part(const advfs5_dev_t *v, const uint8_t *p)
{
	const advfs5_anchor_t *a = (const void *)p;
	const advfs5_logpg_t *pg = (const void *)p;

	if (ADVFS_R32(a->magic) == ADVFS5_ANCHOR_MAGIC &&
	    memcmp(a->meta_uuid, v->h->meta_uuid, sizeof(a->meta_uuid)) == 0 &&
	    ADVFS_R32(a->crc32c) == advfs5_crc32c(a, offsetof(advfs5_anchor_t,
	    crc32c)))
		return sizeof(*a);
	if (ADVFS_R32(pg->magic) == ADVFS5_LOGPG_MAGIC &&
	    memcmp(pg->meta_uuid, v->h->meta_uuid,
	    sizeof(pg->meta_uuid)) == 0 && ADVFS_R32(pg->crc32c) ==
	    advfs5_crc32c_hole(p, ADVFS5_LOG_PGSZ, offsetof(advfs5_logpg_t,
	    crc32c)))
		return ADVFS5_LOG_PGSZ;
	return 0;
}

static bool
put_log(struct md5 *md, const advfs5_dev_t *v, int fd)
{
	const uint64_t pos = ADVFS_R64(v->h->log_blk) << v->blk_bits;
	const uint64_t len = ADVFS_R64(v->h->log_blk_cnt) << v->blk_bits;
	const uint64_t last = advfs5_log_anchor_off(&md->fs.jrnl.geo, 1);
	uint8_t page[ADVFS5_LOG_PGSZ];
	uint64_t i;
	size_t n;

	for (i = 0; v->vd == 1 && !md->scramble && i < len; i += sizeof(page)) {
		if (advfs5_vol_pread(v, pos + i, page, sizeof(page)) != 0) {
			fprintf(md->log, "Volume %u, byte %" PRIu64 " cannot "
			    "be read.\n", v->vd, pos + i);
			md->bad = true;
			continue;
		}
		/* mkfs does not clear the ring, so other pages are normal, but
		 * not in the places of the anchors */
		n = log_part(v, page);
		if (n == 0 && (i == 0 || i == last) &&
		    !is_zero(page, sizeof(page)))
			md->nleft++;
		if (!put(fd, pos + i, page, n))
			return false;
	}
	return true;
}

static int
tail_cmp(const void *pa, const void *pb)
{
	const advfs5_tail_t *a = pa, *b = pb;

	if (a->vd != b->vd)
		return a->vd < b->vd ? -1 : 1;
	return a->blk < b->blk ? -1 : a->blk > b->blk;
}

/* What follows the value in its last block can be anything */
static void
clear_tail(struct md5 *md, uint32_t vd, uint64_t blk)
{
	const advfs5_tail_t key = { .vd = vd, .blk = blk }, *t;

	t = md->seen.ntail == 0 ? NULL : bsearch(&key, md->seen.tail,
	    md->seen.ntail, sizeof(key), tail_cmp);
	if (t != NULL)
		memset(md->buf + t->len, 0, md->fs.blk_size - t->len);
}

/* Whether block blk of the volume, which is in md->buf, is what the check has
 * found in it.  What is in its place can be the contents of a file if it is
 * damaged, or if only the log has the metadata. */
static bool
plain_blk(struct md5 *md, const advfs5_dev_t *v, uint64_t blk, bool meta)
{
	if (meta && advfs5_blk_check(md->buf, v->blk_size, v->h->meta_uuid,
	    advfs5_addr(v->vd, blk), NULL) == ADVFS5_BLK_OK)
		return true;
	if (is_set(md->seen.value[v->vd], blk)) {
		clear_tail(md, v->vd, blk);
		return true;
	}
	if (advfs5_jrnl_find(&md->fs.jrnl, v->vd, blk) == NULL &&
	    !is_zero(md->buf, v->blk_size))
		md->nleft++;
	return false;
}

/* Block blk of the volume.  False only if it could not be written. */
static bool
put_blk(struct md5 *md, const advfs5_dev_t *v, int fd, uint64_t blk,
    uint64_t *n)
{
	const bool meta = is_set(md->seen.meta[v->vd], blk);
	const int rc = md->scramble ? advfs5_fs_raw(&md->fs, v->vd, blk,
	    md->buf) : advfs5_vol_read(v, blk, md->buf);

	if (rc != ADVFS_E_OK) {
		fprintf(md->log, "Volume %u, block %" PRIu64 " cannot be "
		    "read.\n", v->vd, blk);
		md->bad = true;
		return true;
	}
	if (!md->scramble && !plain_blk(md, v, blk, meta))
		return true;
	if (md->scramble && (!meta || !scramble_blk(md, v->vd, blk))) {
		md->nleft += meta;
		return true;
	}
	(*n)++;
	return put(fd, blk << v->blk_bits, md->buf, v->blk_size);
}

static int
put_vol(struct md5 *md, const advfs5_dev_t *v, const char *out)
{
	const int fd = open(out, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	uint64_t blk, n = 0;
	bool ok;

	if (fd < 0) {
		fprintf(stderr, "%s: %s\n", out, strerror(errno));
		return ADVFS_E_IO;
	}
	ok = ftruncate(fd, (off_t)v->hdrs.size) == 0 &&
	    put_headers(md, v, fd) && put_log(md, v, fd);
	for (blk = 0; ok && blk < v->nblk; blk++) {
		if (blk % 8U == 0 && md->seen.meta[v->vd][blk / 8U] == 0 &&
		    md->seen.value[v->vd][blk / 8U] == 0)
			blk += 7U;
		else if (is_set(md->seen.meta[v->vd], blk) ||
		    is_set(md->seen.value[v->vd], blk))
			ok = put_blk(md, v, fd, blk, &n);
	}
	ok = ok && fsync(fd) == 0;
	if (!ok)
		fprintf(stderr, "%s: %s\n", out, strerror(errno));
	if (close(fd) != 0 && ok) {
		fprintf(stderr, "%s: %s\n", out, strerror(errno));
		ok = false;
	}
	if (!ok) {
		(void)unlink(out);
		return ADVFS_E_IO;
	}
	fprintf(md->log, "%s: volume %u, %" PRIu64 " of %" PRIu64 " blocks\n",
	    out, v->vd, n, v->nblk);
	return ADVFS_E_OK;
}

/* An empty log for the image of volume 1 */
static int
new_log(const char *out)
{
	advfs5_dev_t v;
	int rc = advfs5_vol_open(&v, out, true);

	if (rc != ADVFS_E_OK && rc != ADVFS_E_CORRUPT)
		return rc;
	if (rc == ADVFS_E_OK)
		rc = advfs5_jrnl_format(&v);
	advfs5_vol_close(&v);
	if (rc != ADVFS_E_OK)
		fprintf(stderr, "%s: the new log cannot be written\n", out);
	return rc == ADVFS_E_OK ? rc : ADVFS_E_IO;
}

/* ------------------------------------------------------------------ */

/* A block that the log has.  The check of the images looks at it, too. */
static void
see_logged(uint32_t vd, uint64_t blk, void *arg)
{
	struct md5 *md = arg;
	enum advfs5_blk_state state;

	if (md->fs.vol[vd] == NULL)
		return;
	if (advfs5_vol_meta(md->fs.vol[vd], blk, NULL, md->buf, &state) ==
	    ADVFS_E_OK && state == ADVFS5_BLK_OK)
		md->seen.meta[vd][blk / 8U] |= (uint8_t)(1U << blk % 8U);
}

/* Which blocks they are */
static int
find_blocks(struct md5 *md, const advfs5_dev_t *vol, uint32_t nvol)
{
	FILE *null = fopen("/dev/null", "w");
	advfs5_check_res_t res;
	int rc;

	if (null == NULL) {
		fprintf(stderr, "/dev/null: %s\n", strerror(errno));
		return ADVFS_E_IO;
	}
	rc = advfs5_check_seen(vol, nvol, null, &res, &md->seen);
	fclose(null);
	if (rc == ADVFS_E_NOENT) {
		fprintf(stderr, "The log is on volume 1, which is not "
		    "given.\n");
		return rc;
	}
	if (rc != ADVFS_E_OK && rc != ADVFS_E_IO) {
		fprintf(stderr, rc == ADVFS_E_NOMEM ? "not enough memory\n" :
		    "These volumes are not of one filesystem.\n");
		return rc;
	}
	if (rc == ADVFS_E_IO)
		fprintf(md->log, "Not everything could be read.\n");
	if (res.missing)
		fprintf(md->log, "A volume of the filesystem is missing.\n");
	if (res.nerr > 0)
		fprintf(md->log, "The filesystem has errors, which can hide "
		    "blocks of metadata.\n");
	md->bad = rc == ADVFS_E_IO || res.missing || res.nerr > 0;
	return ADVFS_E_OK;
}

static int
dump(struct md5 *md, const advfs5_dev_t *vol, uint32_t nvol, char *const out[])
{
	const advfs5_jrnl_t *j = &md->fs.jrnl;
	uint32_t i, done;
	size_t n;
	int rc = ADVFS_E_OK;

	if (!md->scramble) {
		advfs5_jrnl_each(j, see_logged, md);
		if (md->seen.ntail > 0)
			qsort(md->seen.tail, md->seen.ntail,
			    sizeof(*md->seen.tail), tail_cmp);
		md->nleft += md->seen.nother;
	} else if (j->state != ADVFS5_LOG_OK || j->replay != ADVFS5_LOG_OK) {
		fprintf(md->log, "The log cannot be used, and it is left "
		    "out.\n");
		md->bad = true;
	}
	for (n = 0; rc == ADVFS_E_OK && md->scramble && n < md->seen.nindex;
	    n++)
		rc = other_index(md, &md->seen.index[n]);
	if (rc != ADVFS_E_OK) {
		fprintf(stderr, "not enough memory\n");
		return rc;
	}
	for (done = 0; done < nvol && rc == ADVFS_E_OK; done++)
		rc = put_vol(md, &vol[done], out[done]);
	/* The last one has removed its own */
	if (rc != ADVFS_E_OK)
		done--;
	for (i = 0; i < nvol && rc == ADVFS_E_OK && md->scramble; i++) {
		if (vol[i].vd == 1)
			rc = new_log(out[i]);
	}
	for (i = 0; rc != ADVFS_E_OK && i < done; i++)
		(void)unlink(out[i]);
	if (md->nleft > 0)
		fprintf(md->log, "%" PRIu64 " blocks or cells do not look like "
		    "metadata, and are left out.\n", md->nleft);
	return rc != ADVFS_E_OK ? rc : md->bad || md->nleft > 0 ?
	    ADVFS_E_CORRUPT : ADVFS_E_OK;
}

int
advfs5_metadump(const advfs5_dev_t *vol, uint32_t nvol, char *const out[],
    bool scramble, FILE *log)
{
	struct md5 *md = calloc(1, sizeof(*md));
	int rc = ADVFS_E_NOMEM;

	if (md == NULL) {
		fprintf(stderr, "not enough memory\n");
		return rc;
	}
	md->log = log;
	md->scramble = scramble;
	md->buf = malloc(vol[0].blk_size);
	if (md->buf == NULL)
		fprintf(stderr, "not enough memory\n");
	else
		rc = scramble ? advfs_scramble_key(md->key) : ADVFS_E_OK;
	if (rc == ADVFS_E_OK)
		rc = find_blocks(md, vol, nvol);
	if (rc == ADVFS_E_OK) {
		rc = advfs5_fs_open(&md->fs, vol, nvol);
		if (rc != ADVFS_E_OK)
			fprintf(stderr, "not enough memory\n");
		if (rc == ADVFS_E_OK) {
			rc = dump(md, vol, nvol, out);
			advfs5_fs_close(&md->fs);
		}
	}
	advfs5_seen_free(&md->seen);
	free(md->buf);
	free(md);
	return rc;
}
