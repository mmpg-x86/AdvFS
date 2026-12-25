/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_fix.c -- changes that make a filesystem of version 5 right again
 */
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs5_fix.h"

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
	free(fix->cells);
	free(fix->first);
	free(fix->area);
	free(fix->sum);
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
	return rc;
}
