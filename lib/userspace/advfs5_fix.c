/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_fix.c -- changes that make a filesystem of version 5 right again
 */
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs5_folder.h"

#include "advfs5_fix.h"
#include "advfs5_fs.h"

#define PATCHED	16U		/* blocks with patches in one commit */

/* Room for one more in a list of n.  NULL if there is no memory. */
static void *
grow(void *list, size_t n, size_t size)
{
	/* When the number is a power of 2 */
	return (n & (n - 1U)) == 0 ? realloc(list, (n * 2U + 1U) * size) : list;
}

static uint8_t *
copy(const uint8_t *data, uint32_t size)
{
	uint8_t *p = malloc(size);

	if (p != NULL)
		memcpy(p, data, size);
	return p;
}

bool
advfs5_fix_area(advfs5_fix_t *fix, const struct advfs5_fix_area *a,
    uint32_t size)
{
	struct advfs5_fix_area *list = grow(fix->area, fix->narea,
	    sizeof(*list));

	if (list == NULL)
		return false;
	fix->area = list;
	list += fix->narea;
	*list = *a;
	list->bits.data = copy(a->bits.data, size);
	if (list->bits.data == NULL)
		return false;
	fix->narea++;
	return true;
}

static bool
add(advfs5_change_t **to, size_t *n, const advfs5_change_t *c, uint32_t size)
{
	advfs5_change_t *list = grow(*to, *n, sizeof(*list));

	if (list == NULL)
		return false;
	*to = list;
	list += *n;
	*list = *c;
	list->data = copy(c->data, size);
	if (list->data == NULL)
		return false;
	(*n)++;
	return true;
}

bool
advfs5_fix_cells(advfs5_fix_t *fix, const advfs5_change_t c[2], uint32_t size)
{
	return add(&fix->cells, &fix->ncells, &c[0], size) &&
	    add(&fix->cells, &fix->ncells, &c[1], size);
}

bool
advfs5_fix_first(advfs5_fix_t *fix, const advfs5_change_t *c, uint32_t size)
{
	return add(&fix->first, &fix->nfirst, c, size);
}

bool
advfs5_fix_sum(advfs5_fix_t *fix, const advfs5_change_t *c, uint32_t size)
{
	return add(&fix->sum, &fix->nsum, c, size);
}

bool
advfs5_fix_block(advfs5_fix_t *fix, uint64_t addr, uint8_t *data, uint32_t size)
{
	const advfs5_change_t c = {
		.vd = advfs5_addr_vd(addr), .blk = advfs5_addr_blk(addr),
		.data = data,
	};

	return add(&fix->block, &fix->nblock, &c, size);
}

bool
advfs5_fix_lost(advfs5_fix_t *fix, const struct advfs5_fix_lost *l)
{
	struct advfs5_fix_lost *list = grow(fix->lost, fix->nlost,
	    sizeof(*list));

	if (list == NULL)
		return false;
	fix->lost = list;
	list[fix->nlost++] = *l;
	return true;
}

bool
advfs5_fix_index(advfs5_fix_t *fix, const struct advfs5_folder_at *x)
{
	struct advfs5_folder_at *list = grow(fix->index, fix->nindex,
	    sizeof(*list));

	if (list == NULL)
		return false;
	fix->index = list;
	list[fix->nindex++] = *x;
	return true;
}

bool
advfs5_fix_patch(advfs5_fix_t *fix, uint64_t addr, uint32_t off,
    const void *data, uint32_t len, uint32_t clear)
{
	struct advfs5_fix_patch *p = grow(fix->patch, fix->npatch, sizeof(*p));

	if (p == NULL)
		return false;
	fix->patch = p;
	p += fix->npatch;
	memset(p, 0, sizeof(*p));
	p->addr = addr;
	p->nr = fix->npatch++;
	p->off = off;
	p->len = len;
	p->clear = clear;
	if (len > 0)
		memcpy(p->data, data, len);
	return true;
}

void
advfs5_fix_free(advfs5_fix_t *fix)
{
	size_t i;

	for (i = 0; i < fix->ncells; i++)
		free(fix->cells[i].data);
	for (i = 0; i < fix->nfirst; i++)
		free(fix->first[i].data);
	for (i = 0; i < fix->narea; i++)
		free(fix->area[i].bits.data);
	for (i = 0; i < fix->nsum; i++)
		free(fix->sum[i].data);
	for (i = 0; i < fix->nblock; i++)
		free(fix->block[i].data);
	free(fix->block);
	free(fix->lost);
	free(fix->index);
	free(fix->cells);
	free(fix->first);
	free(fix->area);
	free(fix->sum);
	free(fix->patch);
	memset(fix, 0, sizeof(*fix));
}

/* The areas with one block of level 0, from number i on, as many as fit in one
 * commit.  Returns how many, or 0 after an error, which is in *rc. */
static size_t
commit_areas(advfs5_jrnl_t *j, const advfs5_fix_t *fix, size_t i,
    advfs5_change_t *c, uint32_t max, int *rc)
{
	const struct advfs5_fix_area *a = &fix->area[i];
	const uint32_t vd = a->sum_vd, size = j->vol[1]->blk_size;
	enum advfs5_blk_state state;
	advfs5_area_t *sum;
	uint8_t *buf = malloc(size);
	uint32_t n = 0;

	*rc = buf == NULL ? ADVFS_E_NOMEM : j->vol[vd] == NULL ?
	    ADVFS_E_CORRUPT : ADVFS_E_OK;
	if (*rc != ADVFS_E_OK) {
		free(buf);
		return 0;
	}
	*rc = advfs5_vol_meta(j->vol[vd], a->sum_blk, NULL, buf, &state);
	if (*rc == ADVFS_E_OK && state != ADVFS5_BLK_OK)
		*rc = ADVFS_E_CORRUPT;
	sum = (void *)(buf + sizeof(advfs5_blk_t));
	for (; *rc == ADVFS_E_OK && n + 1U < max && i + n < fix->narea &&
	    a[n].sum_vd == vd && a[n].sum_blk == a->sum_blk; n++) {
		c[n] = a[n].bits;
		sum[a[n].entry] = a[n].sum;
	}
	c[n].vd = vd;
	c[n].blk = a->sum_blk;
	c[n].data = buf;
	if (*rc == ADVFS_E_OK)
		*rc = advfs5_jrnl_commit(j, c, n + 1U);
	free(buf);
	return *rc == ADVFS_E_OK ? n : 0;
}

/* Blocks that do not depend on each other, max in one commit */
static int
commit_list(advfs5_jrnl_t *j, const advfs5_change_t *c, size_t len,
    uint32_t max)
{
	int rc = ADVFS_E_OK;
	uint32_t n;
	size_t i;

	for (i = 0; rc == ADVFS_E_OK && i < len; i += n) {
		n = len - i < max ? (uint32_t)(len - i) : max;
		rc = advfs5_jrnl_commit(j, &c[i], n);
	}
	return rc;
}

static int
patch_cmp(const void *pa, const void *pb)
{
	const struct advfs5_fix_patch *a = pa, *b = pb;

	if (a->addr != b->addr)
		return a->addr < b->addr ? -1 : 1;
	return a->nr < b->nr ? -1 : a->nr > b->nr;
}

/* The first n patches at p are for the block in buf.  Returns their number, or
 * 0 if one is not inside of it. */
static size_t
patch_block(uint8_t *buf, uint32_t size, const struct advfs5_fix_patch *p,
    size_t n)
{
	advfs5_folder_t *f = (void *)(buf + sizeof(advfs5_blk_t));
	const advfs5_dirent_t *e = NULL;
	uint16_t largest = 0;
	size_t i;

	for (i = 0; i < n && p[i].addr == p->addr; i++) {
		if (p[i].len > sizeof(p->data) || p[i].off > size ||
		    p[i].clear > size || p[i].len + p[i].clear >
		    size - p[i].off)
			return 0;
		memcpy(buf + p[i].off, p[i].data, p[i].len);
		memset(buf + p[i].off + p[i].len, 0, p[i].clear);
	}
	if (ADVFS_R32(((advfs5_blk_t *)(void *)buf)->magic) !=
	    ADVFS5_BLK_FOLDER)
		return i;
	while ((e = advfs5_dirent_next(buf, size, e)) != NULL) {
		if (e->file == 0 && ADVFS_R16(e->len) > largest)
			largest = ADVFS_R16(e->len);
	}
	f->largest = ADVFS_W16(largest);
	return i;
}

/* The other block with the same fixed cells, if blk has them.  Else 0. */
static uint64_t
twin(const advfs5_hdr_t *h, uint64_t blk)
{
	if (blk == ADVFS_R64(h->meta_blk))
		return ADVFS_R64(h->meta_copy);
	return blk == ADVFS_R64(h->meta_copy) ? ADVFS_R64(h->meta_blk) : 0;
}

/* The blocks with patches, from number i on, as many as go into one commit.
 * Returns how many patches that were, or 0 after an error, which is in *rc. */
static size_t
commit_patches(advfs5_jrnl_t *j, const struct advfs5_fix_patch *p, size_t len,
    uint8_t *buf, uint32_t max, int *rc)
{
	const uint32_t size = j->vol[1]->blk_size;
	advfs5_change_t c[PATCHED];
	enum advfs5_blk_state state;
	uint64_t other;
	size_t i = 0, k;
	uint32_t n;

	/* One place is kept for a copy */
	for (n = 0; n + 1U < max && i < len; n++, i += k) {
		c[n].vd = advfs5_addr_vd(p[i].addr);
		c[n].blk = advfs5_addr_blk(p[i].addr);
		c[n].data = buf + (size_t)n * size;
		*rc = j->vol[c[n].vd] == NULL ? ADVFS_E_CORRUPT :
		    advfs5_vol_meta(j->vol[c[n].vd], c[n].blk, NULL, c[n].data,
		    &state);
		if (*rc == ADVFS_E_OK && state != ADVFS5_BLK_OK)
			*rc = ADVFS_E_CORRUPT;
		if (*rc != ADVFS_E_OK)
			return 0;
		k = patch_block(c[n].data, size, &p[i], len - i);
		if (k == 0) {
			*rc = ADVFS_E_CORRUPT;
			return 0;
		}
		/* Files can have cells there, too, and both have to be equal */
		other = twin(j->vol[c[n].vd]->h, c[n].blk);
		if (other == 0)
			continue;
		c[n + 1U] = c[n];
		n++;
		c[n].blk = other;
		c[n].data += size;
		memcpy(c[n].data, c[n - 1U].data, size);
		((advfs5_blk_t *)(void *)c[n].data)->addr =
		    ADVFS_W64(advfs5_addr(c[n].vd, other));
	}
	*rc = advfs5_jrnl_commit(j, c, n);
	return *rc == ADVFS_E_OK ? i : 0;
}

/* The log is clean, and it can be a new one */
static int
write_patches(const advfs5_fix_t *fix, const advfs5_dev_t *vol, uint32_t nvol,
    uint64_t newest)
{
	struct advfs5_fix_patch *p = malloc((fix->npatch + 1U) * sizeof(*p));
	uint8_t *buf = malloc((size_t)PATCHED * vol->blk_size);
	advfs5_jrnl_t j;
	uint32_t max;
	size_t i;
	int rc;

	if (p == NULL || buf == NULL) {
		free(p);
		free(buf);
		return ADVFS_E_NOMEM;
	}
	if (fix->npatch > 0)
		memcpy(p, fix->patch, fix->npatch * sizeof(*p));
	qsort(p, fix->npatch, sizeof(*p), patch_cmp);
	rc = advfs5_jrnl_load(&j, vol, nvol);
	if (rc == ADVFS_E_OK) {
		if (j.top < newest)
			j.top = newest;
		max = advfs5_jrnl_room(&j);
		max = max < PATCHED ? max : PATCHED;
		rc = max < 2U || j.cut != ADVFS5_LOG_OK ? ADVFS_E_CORRUPT :
		    advfs5_jrnl_begin(&j);
		if (rc == ADVFS_E_OK)
			rc = commit_list(&j, fix->block, fix->nblock, max);
		for (i = 0; rc == ADVFS_E_OK && i < fix->npatch; )
			i += commit_patches(&j, &p[i], fix->npatch - i, buf,
			    max, &rc);
		if (rc == ADVFS_E_OK)
			rc = advfs5_jrnl_end(&j);
		advfs5_jrnl_free(&j);
	}
	free(p);
	free(buf);
	return rc;
}

int
advfs5_fix_write(const advfs5_fix_t *fix, const advfs5_dev_t *vol,
    uint32_t nvol, uint64_t newest)
{
	advfs5_change_t *c;
	advfs5_jrnl_t j;
	uint32_t max;
	size_t i;
	int rc;

	rc = advfs5_jrnl_load(&j, vol, nvol);
	if (rc != ADVFS_E_OK)
		return rc;
	if (j.top < newest)
		j.top = newest;
	max = advfs5_jrnl_room(&j);
	c = calloc(max + 1U, sizeof(*c));
	if (c == NULL)
		rc = ADVFS_E_NOMEM;
	else if (max < 2U)
		rc = ADVFS_E_CORRUPT;	/* no log is that small */
	else
		rc = advfs5_jrnl_begin(&j);
	/* Both of a pair at once: they have to be equal */
	if (rc == ADVFS_E_OK)
		rc = commit_list(&j, fix->cells, fix->ncells, 2);
	if (rc == ADVFS_E_OK)
		rc = commit_list(&j, fix->first, fix->nfirst, max);
	for (i = 0; rc == ADVFS_E_OK && i < fix->narea; )
		i += commit_areas(&j, fix, i, c, max, &rc);
	if (rc == ADVFS_E_OK)
		rc = commit_list(&j, fix->sum, fix->nsum, max);
	if (rc == ADVFS_E_OK)
		rc = advfs5_jrnl_end(&j);
	free(c);
	advfs5_jrnl_free(&j);
	return rc == ADVFS_E_OK && fix->nblock + fix->npatch > 0 ?
	    write_patches(fix, vol, nvol, newest) : rc;
}
