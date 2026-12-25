/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_vfsquota.c -- read the limits in a quota file of Linux.
 * See advfs_vfsquota.h.
 *
 * The file has blocks of 1024 bytes.  Block 0 starts with a header.  Block 1 is
 * the root of a tree with 4 levels.  Each of its blocks has 256 block numbers,
 * for 8 bits of the id, and 0 where there is nothing.  The last level leads to
 * a block with entries, in any order.
 */

#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs_vfsquota.h"

#define BLK_SZ		1024U
#define PER_BLK		(BLK_SZ / 4U)	/* block numbers */
#define LEVELS		4U
#define ROOT_BLK	1U
#define BLK_HDR		16U		/* in front of the entries */

#define PER_PAGE	(ADVFS_PGSZ / BLK_SZ)

struct load {
	advfs_dom_t	*dom;
	const advfs_file_t *f;
	advfs_vq_t	*q;
	uint32_t	 nblk;
	uint32_t	 entry_sz;
	uint8_t		*seen;		/* a byte for each block */
	uint8_t		 page[ADVFS_PGSZ];
	uint32_t	 have;		/* page + 1 */
};

#define SEEN_TREE	1U
#define SEEN_DATA	2U

static uint32_t
get32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return ADVFS_R32(v);
}

static uint64_t
get64(const uint8_t *p)
{
	uint64_t v;

	memcpy(&v, p, sizeof(v));
	return ADVFS_R64(v);
}

static int
read_blk(struct load *l, uint32_t blk, uint8_t *buf)
{
	const uint32_t page = blk / PER_PAGE;
	int rc;

	if (l->have != page + 1U) {
		l->have = 0;
		rc = advfs_file_page(l->dom, l->f, page, l->page);
		if (rc != ADVFS_E_OK)
			return rc;
		l->have = page + 1U;
	}
	memcpy(buf, l->page + (size_t)(blk % PER_PAGE) * BLK_SZ, BLK_SZ);
	return ADVFS_E_OK;
}

static void
decode(const struct load *l, const uint8_t *p, advfs_vq_entry_t *e)
{
	memset(e, 0, sizeof(*e));
	e->id = get32(p);
	if (l->q->version == 0) {
		e->files_hard = get32(p + 4);
		e->files_soft = get32(p + 8);
		e->kib_hard = get32(p + 16);
		e->kib_soft = get32(p + 20);
		e->kib_until = get64(p + 32);
		e->files_until = get64(p + 40);
	} else {
		e->files_hard = get64(p + 8);
		e->files_soft = get64(p + 16);
		e->kib_hard = get64(p + 32);
		e->kib_soft = get64(p + 40);
		e->kib_until = get64(p + 56);
		e->files_until = get64(p + 64);
	}
	/* The time only counts above a soft limit.  An entry of id 0 with
	 * nothing in it has a 1 there, or it would look like a free one. */
	if (e->kib_soft == 0)
		e->kib_until = 0;
	if (e->files_soft == 0)
		e->files_until = 0;
}

static bool
is_free(const uint8_t *p, uint32_t len)
{
	while (len > 0)
		if (p[--len] != 0)
			return false;
	return true;
}

/* The entry of id, which has to be in block blk */
static int
load_entry(struct load *l, uint32_t blk, uint32_t id)
{
	advfs_vq_t *q = l->q;
	advfs_vq_entry_t e, *n;
	uint8_t buf[BLK_SZ];
	uint32_t off, alloc, found = 0;
	int rc;

	if (l->seen[blk] == SEEN_TREE) {
		q->why = "a block of the tree has entries, too";
		return ADVFS_E_OK;
	}
	l->seen[blk] = SEEN_DATA;
	rc = read_blk(l, blk, buf);
	if (rc != ADVFS_E_OK)
		return rc;
	memset(&e, 0, sizeof(e));
	for (off = BLK_HDR; off + l->entry_sz <= BLK_SZ; off += l->entry_sz) {
		if (get32(buf + off) != id || is_free(buf + off, l->entry_sz))
			continue;
		decode(l, buf + off, &e);
		found++;
	}
	if (found != 1U) {
		q->why = found == 0 ? "an entry is not where the tree says" :
		    "an id has two entries";
		return ADVFS_E_OK;
	}
	q->nids++;
	if (e.kib_hard == 0 && e.kib_soft == 0 && e.files_hard == 0 &&
	    e.files_soft == 0)
		return ADVFS_E_OK;
	if (q->n == q->alloc) {
		alloc = q->alloc ? q->alloc * 2U : 16U;
		n = realloc(q->e, (size_t)alloc * sizeof(*n));
		if (n == NULL)
			return ADVFS_E_NOMEM;
		q->e = n;
		q->alloc = alloc;
	}
	q->e[q->n++] = e;
	return ADVFS_E_OK;
}

static int
load_tree(struct load *l, uint32_t blk, uint32_t level, uint32_t id)
{
	uint8_t buf[BLK_SZ];
	uint32_t i, next;
	int rc;

	/* So that each block is read once, and there is no circle */
	if (l->seen[blk] != 0) {
		l->q->why = "a block is in its tree twice";
		return ADVFS_E_OK;
	}
	l->seen[blk] = SEEN_TREE;
	rc = read_blk(l, blk, buf);
	for (i = 0; rc == ADVFS_E_OK && l->q->why == NULL && i < PER_BLK;
	    i++) {
		next = get32(buf + (size_t)i * 4U);
		if (next == 0)
			continue;
		if (next <= ROOT_BLK || next >= l->nblk) {
			l->q->why = "its tree leads to a block that it does "
			    "not have";
			break;
		}
		if (level + 1U < LEVELS)
			rc = load_tree(l, next, level + 1U, id << 8 | i);
		else
			rc = load_entry(l, next, id << 8 | i);
	}
	return rc;
}

int
advfs_vq_load(advfs_dom_t *dom, const advfs_file_t *f, enum advfs_vq_type type,
    advfs_vq_t *q)
{
	static const uint32_t magic[] = { 0xd9c01f11U, 0xd9c01927U };
	const uint64_t size = f->attr.size > 0 ? (uint64_t)f->attr.size : 0;
	uint8_t buf[BLK_SZ];
	struct load *l;
	int rc;

	memset(q, 0, sizeof(*q));
	if (f->map.err != ADVFS_MAP_OK) {
		q->why = "its blocks are not known";
		return ADVFS_E_OK;
	}
	if (size < 2U * BLK_SZ) {
		q->why = "it is too short";
		return ADVFS_E_OK;
	}
	l = calloc(1, sizeof(*l));
	if (l == NULL)
		return ADVFS_E_NOMEM;
	l->dom = dom;
	l->f = f;
	l->q = q;
	rc = read_blk(l, 0, buf);
	if (rc != ADVFS_E_OK)
		goto out;
	q->version = get32(buf + 4);
	if (get32(buf) != magic[type] || q->version > 1U) {
		q->why = "it has no format that is known here";
		goto out;
	}
	q->kib_grace = get32(buf + 8);
	q->files_grace = get32(buf + 12);
	l->nblk = get32(buf + 20);
	if (l->nblk <= ROOT_BLK || l->nblk > size / BLK_SZ) {
		q->why = "it is shorter than its header says";
		goto out;
	}
	l->entry_sz = q->version == 0 ? 48U : 72U;
	l->seen = calloc(l->nblk, 1);
	rc = l->seen == NULL ? ADVFS_E_NOMEM : load_tree(l, ROOT_BLK, 0, 0);
out:
	free(l->seen);
	free(l);
	if (rc != ADVFS_E_OK)
		advfs_vq_free(q);
	return rc;
}

void
advfs_vq_free(advfs_vq_t *q)
{
	free(q->e);
	memset(q, 0, sizeof(*q));
}
