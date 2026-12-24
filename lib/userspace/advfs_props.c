/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_props.c -- read the property list of a file.
 * See advfs_props.h.
 */

#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs/ods_validate.h"
#include "advfs_props.h"

/* What the head record and each data record of a long entry hold */
#define HEAD_BODY	(ADVFS_PL_REC - (uint32_t)sizeof(advfs_pl_head_t))
#define DATA_BODY	(ADVFS_PL_REC - (uint32_t)sizeof(advfs_pl_data_t))

#define ALIGN8(n)	(((n) + 7U) & ~7U)

void
advfs_props_free(advfs_props_t *p)
{
	uint32_t i;

	for (i = 0; i < p->nprop; i++)
		free(p->prop[i].value);
	free(p->prop);
	free(p->cell);
	free(p->mc);
	memset(p, 0, sizeof(*p));
}

static int
add_cell(advfs_props_t *p, const advfs_cell_ref_t *c, const advfs_mcell_t *mc)
{
	if (p->ncell == p->ncell_alloc) {
		uint32_t n = p->ncell_alloc ? p->ncell_alloc * 2U : 4U;
		advfs_cell_ref_t *cell = realloc(p->cell, n * sizeof(*cell));
		advfs_mcell_t *m;

		if (cell == NULL)
			return ADVFS_E_NOMEM;
		p->cell = cell;
		m = realloc(p->mc, n * sizeof(*m));
		if (m == NULL)
			return ADVFS_E_NOMEM;
		p->mc = m;
		p->ncell_alloc = n;
	}
	p->cell[p->ncell] = *c;
	p->mc[p->ncell++] = *mc;
	return ADVFS_E_OK;
}

/* Follow the chain.  *plain: the records have pl_num and pl_seg. */
static int
load_chain(advfs_dom_t *dom, const advfs_file_t *f, advfs_props_t *p,
    bool *plain)
{
	advfs_bmt_page_t pg;
	advfs_cell_ref_t c = f->cell, have = { 0, 0, 0 };
	const advfs_mcell_t *mc = &f->mc;
	bool loaded = false;
	uint32_t i, seq, want = 0;
	int rc;

	*plain = true;
	for (;;) {
		rc = add_cell(p, &c, mc);
		if (rc != ADVFS_E_OK)
			return rc;
		c.vd = ADVFS_R16(mc->nextVdIndex);
		c.page = mc->nextMCId.page;
		c.cell = mc->nextMCId.cell;
		if (c.page == 0 && c.cell == 0)
			return ADVFS_E_OK;
		if (p->ncell >= ADVFS_MAX_CHAIN) {
			p->why = "has no end";
			return ADVFS_E_OK;
		}
		if (c.cell >= ADVFS_BSPG_CELLS) {
			p->why = "continues in a cell that cannot exist";
			return ADVFS_E_OK;
		}
		for (i = 0; i < p->ncell; i++) {
			if (memcmp(&p->cell[i], &c, sizeof(c)) == 0) {
				p->why = "runs in a circle";
				return ADVFS_E_OK;
			}
		}
		if (!loaded || c.vd != have.vd || c.page != have.page) {
			rc = advfs_rsv_read(dom, c.vd, ADVFS_RSV_BMT, c.page,
			    &pg);
			if (rc == ADVFS_E_NOMEM)
				return rc;
			if (rc != ADVFS_E_OK) {
				p->io = rc == ADVFS_E_IO;
				p->why = p->io ? "cannot be read" :
				    "continues outside of the BMT";
				return ADVFS_E_OK;
			}
			if (advfs_bmt_page_validate(&pg) != ADVFS_E_OK) {
				p->why = "continues on a damaged BMT page";
				return ADVFS_E_OK;
			}
			have = c;
			loaded = true;
			if (pg.megaVersion < 4)
				*plain = false;
		}
		mc = &pg.bsMCA[c.cell];
		/* The primary mcell can be the one with the wrong sequence,
		 * but all others have the same */
		seq = ADVFS_R32(mc->tag.seq);
		if (p->ncell == 1)
			want = seq == f->tag.seq ? seq :
			    ADVFS_R32(f->mc.tag.seq);
		if (mc->tag.num != f->mc.tag.num || seq != want) {
			p->why = "continues in the mcell of another file";
			return ADVFS_E_OK;
		}
	}
}

/* The record at off, or false at the end of the records */
static bool
get_rec(const advfs_mcell_t *mc, uint32_t off, advfs_mcell_rec_t *hdr,
    uint32_t *len, uint32_t *next)
{
	if (off + sizeof(*hdr) > ADVFS_BSC_R_SZ)
		return false;
	memcpy(hdr, mc->bsMR0 + off, sizeof(*hdr));
	if (hdr->type == ADVFS_BSR_NIL || hdr->bCnt < sizeof(*hdr) ||
	    hdr->bCnt > ADVFS_BSC_R_SZ - off)
		return false;
	*len = hdr->bCnt - (uint32_t)sizeof(*hdr);
	*next = off + ((hdr->bCnt + 3U) & ~3U);
	return true;
}

/*
 * The data record seg of entry num, in an mcell behind *cell.  Data records
 * take up their mcell.  Returns its body, or NULL if it is not there.
 */
static const uint8_t *
get_data(const advfs_props_t *p, uint32_t *cell, uint32_t num, uint32_t seg)
{
	advfs_mcell_rec_t hdr;
	advfs_pl_data_t d;
	uint32_t i, off, len, next;

	for (i = *cell + 1U; i < p->ncell; i++) {
		for (off = 0; get_rec(&p->mc[i], off, &hdr, &len, &next);
		    off = next) {
			if (hdr.type != ADVFS_BSR_PROPLIST_DATA ||
			    len < sizeof(d))
				continue;
			memcpy(&d, p->mc[i].bsMR0 + off + sizeof(hdr),
			    sizeof(d));
			if (d.pl_num != num)
				continue;
			if (off != 0 || len < ADVFS_PL_REC ||
			    ADVFS_R32(d.pl_seg) != seg)
				return NULL;
			*cell = i;
			return p->mc[i].bsMR0 + sizeof(hdr) + sizeof(d);
		}
	}
	return NULL;
}

/* Decode the entry whose head is len bytes long and starts at rec */
static int
get_entry(const advfs_props_t *p, advfs_prop_t *e, const uint8_t *rec,
    uint32_t len)
{
	uint8_t buf[ADVFS_PL_ENTRY_MAX + DATA_BODY];
	uint32_t total, have, cell = e->cell, seg = 0;
	const uint8_t *body;
	advfs_pl_head_t h;

	if (len < sizeof(h)) {
		e->bad = "is too short";
		e->tiny = true;
		return ADVFS_E_OK;
	}
	memcpy(&h, rec, sizeof(h));
	e->namelen = ADVFS_R32(h.namelen);
	e->valuelen = ADVFS_R32(h.valuelen);
	if (e->namelen == 0 || e->namelen > ADVFS_PL_NAME_MAX ||
	    e->valuelen > ADVFS_PL_ENTRY_MAX ||
	    ALIGN8(e->namelen) + ALIGN8(e->valuelen) > ADVFS_PL_ENTRY_MAX) {
		e->bad = "has a wrong length";
		return ADVFS_E_OK;
	}
	total = ALIGN8(e->namelen) + ALIGN8(e->valuelen);

	/* A deleted record can have been used again for a shorter entry */
	have = (len < ADVFS_PL_REC ? len : ADVFS_PL_REC) -
	    (uint32_t)sizeof(h);
	memcpy(buf, rec + sizeof(h), have);
	if (have < total && have != HEAD_BODY) {
		e->bad = "is cut off";
		return ADVFS_E_OK;
	}
	while (have < total) {
		body = get_data(p, &cell, h.pl_num, seg++);
		if (body == NULL) {
			e->bad = "has lost a part of its value";
			return ADVFS_E_OK;
		}
		memcpy(buf + have, body, DATA_BODY);
		have += DATA_BODY;
	}

	memcpy(e->name, buf, e->namelen);
	e->name[e->namelen] = '\0';
	/* Names from Tru64 can be anything; the NUL counts */
	if (e->name[e->namelen - 1U] == '\0')
		e->namelen--;
	e->value = malloc(e->valuelen + 1U);
	if (e->value == NULL)
		return ADVFS_E_NOMEM;
	memcpy(e->value, buf + (total - ALIGN8(e->valuelen)), e->valuelen);
	return ADVFS_E_OK;
}

int
advfs_props_load(advfs_dom_t *dom, const advfs_file_t *f, advfs_props_t *p)
{
	advfs_mcell_rec_t hdr;
	uint32_t i, off, len, next;
	const uint8_t *rec;
	advfs_prop_t *e;
	uint64_t flags;
	bool plain;
	int rc;

	memset(p, 0, sizeof(*p));
	rc = load_chain(dom, f, p, &plain);
	for (i = 1; rc == ADVFS_E_OK && !plain && i < p->ncell; i++) {
		for (off = 0; get_rec(&p->mc[i], off, &hdr, &len, &next);
		    off = next)
			p->old = p->old || hdr.type == ADVFS_BSR_PROPLIST_HEAD;
	}
	for (i = 0; rc == ADVFS_E_OK && plain && i < p->ncell; i++) {
		for (off = 0; rc == ADVFS_E_OK &&
		    get_rec(&p->mc[i], off, &hdr, &len, &next); off = next) {
			if (hdr.type != ADVFS_BSR_PROPLIST_HEAD)
				continue;
			rec = p->mc[i].bsMR0 + off + sizeof(hdr);
			/* The module looks at the length first, too */
			if (len >= sizeof(advfs_pl_head_t)) {
				memcpy(&flags, rec, sizeof(flags));
				if (ADVFS_R64(flags) & ADVFS_PL_DELETED)
					continue;
			}
			if (p->nprop == p->nprop_alloc) {
				uint32_t n = p->nprop_alloc ?
				    p->nprop_alloc * 2U : 4U;

				e = realloc(p->prop, n * sizeof(*e));
				if (e == NULL) {
					rc = ADVFS_E_NOMEM;
					break;
				}
				p->prop = e;
				p->nprop_alloc = n;
			}
			e = &p->prop[p->nprop++];
			memset(e, 0, sizeof(*e));
			e->cell = i;
			e->off = off;
			rc = get_entry(p, e, rec, len);
		}
	}
	if (rc != ADVFS_E_OK)
		advfs_props_free(p);
	return rc;
}
