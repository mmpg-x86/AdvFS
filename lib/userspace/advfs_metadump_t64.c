/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_metadump_t64.c -- the same for a domain made by Tru64 UNIX.
 *
 * All bitfiles say which pages they have.  Those of the metadata go to a list,
 * and those of regular files are marked, as nothing of them may be copied.
 * Then the pages in the list are written, if they look like what they should
 * be.  Free blocks are in no map, so they are not looked at.
 */

#include <sys/stat.h>
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_tru64.h"
#include "advfs/ods_validate.h"

#include "advfs_io_posix.h"
#include "advfs_metadump.h"
#include "advfs_scramble.h"
#include "advfs_t64.h"

/* As for our own volumes: with more wrong words than these it is no bitmap */
#define SBM_WRONG_MAX	16U

#define TAGS_WRONG_MAX	16U	/* on a page of a tag directory */

#define KB		1024U
#define PG_KB		(ADVFS_PGSZ / KB)

#define INDEX_HEAD	32U
#define INDEX_ENTRY	16U

#define TARGET_MAX	4096U	/* a link and its NUL: PATH_MAX of Linux */

/* A page of metadata */
struct meta {
	enum advfs_t64_use use;
	uint32_t	 vol;		/* in dom->vol[] */
	uint32_t	 blk;		/* of 512 bytes */
	uint32_t	 page;		/* of the bitfile */
	uint32_t	 of;		/* bitmap: of dom->vol[of] */
};

struct dump {
	advfs_t64_t	*t;
	advfs_dom_t	*dom;
	FILE		*log;
	bool		 scramble;
	bool		 log_too;	/* copy what is in the log */
	uint8_t		 key[16];
	struct meta	*meta;
	size_t		 nmeta, meta_alloc;
	/* For each volume a bit for each one of its storage bitmap */
	uint8_t		**used;		/* a bitfile has it */
	uint8_t		**data;		/* that is a regular file */
	uint8_t		**done;		/* it is in the image */
	uint32_t	 bit_blks;	/* blocks for each bit */
	uint32_t	 nleft;		/* pages that were left out */
	uint32_t	 nword;		/* words of a bitmap that were changed */
	uint32_t	 nbad;
	bool		 nomem;
};

/* ---- Which pages ------------------------------------------------------- */

static uint64_t
nbits(const struct dump *d, uint32_t vol)
{
	return (d->dom->vol[vol].dev_pgs + 1ULL) * ADVFS_T64_PG_BLKS /
	    d->bit_blks;
}

static bool
bit(const uint8_t *map, uint64_t i)
{
	return map[i / 8U] >> (i % 8U) & 1U;
}

static bool
has_blk(uint32_t blk)
{
	return blk != ADVFS_XTNT_TERM && blk != ADVFS_PERM_HOLE_START;
}

/* Mark the blocks of cnt pages */
static void
mark_pages(const struct dump *d, uint8_t *const *bits, uint32_t vol,
    uint32_t blk, uint32_t cnt)
{
	const uint64_t to = (blk + (uint64_t)cnt * ADVFS_T64_PG_BLKS +
	    d->bit_blks - 1U) / d->bit_blks;
	uint64_t k;

	for (k = blk / d->bit_blks; k < to && k < nbits(d, vol); k++)
		bits[vol][k / 8U] |= (uint8_t)(1U << (k % 8U));
}

/* Mark the blocks of a map.  With skip not those of the pages 0, skip ... */
static void
mark(const struct dump *d, uint8_t *const *bits, const advfs_map_t *map,
    uint32_t skip)
{
	const advfs_volume_t *v;
	const advfs_run_t *r;
	uint32_t i, k, vol;

	for (i = 0; i < map->nrun; i++) {
		r = &map->run[i];
		v = advfs_dom_vol(d->dom, r->vd);
		if (!has_blk(r->blk) || v == NULL)
			continue;
		vol = (uint32_t)(v - d->dom->vol);
		if (skip == 0) {
			mark_pages(d, bits, vol, r->blk, r->cnt);
			continue;
		}
		for (k = 0; k < r->cnt; k++) {
			if ((r->page + k) % skip != 0)
				mark_pages(d, bits, vol, r->blk +
				    k * ADVFS_T64_PG_BLKS, 1);
		}
	}
}

/* Whether a block of a page is marked */
static bool
any_marked(const struct dump *d, uint8_t *const *bits, uint32_t vol,
    uint32_t blk)
{
	const uint64_t to = (blk + (uint64_t)ADVFS_T64_PG_BLKS + d->bit_blks -
	    1U) / d->bit_blks;
	uint64_t k;

	for (k = blk / d->bit_blks; k < to; k++) {
		if (k < nbits(d, vol) && bit(bits[vol], k))
			return true;
	}
	return false;
}

static void
list_page(struct dump *d, enum advfs_t64_use use, uint32_t vol, uint32_t blk,
    uint32_t page, uint32_t of)
{
	struct meta *m;

	if (d->nmeta == d->meta_alloc) {
		d->meta_alloc = d->meta_alloc ? d->meta_alloc * 2U : 1024U;
		m = realloc(d->meta, d->meta_alloc * sizeof(*m));
		if (m == NULL) {
			d->nomem = true;
			return;
		}
		d->meta = m;
	}
	m = &d->meta[d->nmeta++];
	m->use = use;
	m->vol = vol;
	m->blk = blk;
	m->page = page;
	m->of = of;
}

/* Pages 0, step, 2 * step ... of a bitfile go to the list */
static void
list(struct dump *d, const advfs_t64_bf_t *bf, uint32_t step)
{
	const advfs_volume_t *of = advfs_dom_vol(d->dom, bf->vd), *v;
	const advfs_run_t *r;
	uint32_t i, k;

	for (i = 0; i < bf->map->nrun; i++) {
		r = &bf->map->run[i];
		v = advfs_dom_vol(d->dom, r->vd);
		if (!has_blk(r->blk) || v == NULL || of == NULL)
			continue;
		for (k = 0; k < r->cnt && r->page + k < bf->pages; k++) {
			if ((r->page + k) % step != 0)
				continue;
			list_page(d, bf->use, (uint32_t)(v - d->dom->vol),
			    r->blk + k * ADVFS_T64_PG_BLKS, r->page + k,
			    (uint32_t)(of - d->dom->vol));
			if (d->nomem)
				return;
		}
	}
}

static int
page_read(const struct dump *d, uint32_t vol, uint32_t blk, void *buf)
{
	const advfs_volume_t *v = &d->dom->vol[vol];

	return v->io.read(v->io.ctx, (uint64_t)blk * ADVFS_BS_BLKSIZE, buf,
	    ADVFS_PGSZ) == 0 ? ADVFS_E_OK : ADVFS_E_IO;
}

/*
 * Before version 3 the list of the free frags of a group is in these, so the
 * other pages of such groups go to the list as well.  A clone has only pages of
 * its own here: without the header of the group nobody knows, and free_page()
 * looks for free frags in them.
 */
static void
list_free(struct dump *d, const advfs_t64_bf_t *bf)
{
	const advfs_run_t *r;
	const advfs_volume_t *v;
	advfs_t64_frag_hdr_t *h;
	uint8_t page[ADVFS_PGSZ];
	uint32_t i, k, p, blk, grp = UINT32_MAX;
	bool old = false;

	h = (void *)page;
	for (i = 0; i < bf->map->nrun; i++) {
		r = &bf->map->run[i];
		v = advfs_dom_vol(d->dom, r->vd);
		if (!has_blk(r->blk) || v == NULL)
			continue;
		for (k = 0; k < r->cnt && r->page + k < bf->pages; k++) {
			p = r->page + k;
			blk = r->blk + k * ADVFS_T64_PG_BLKS;
			if (p % ADVFS_T64_FRAG_GRP_PGS == 0) {
				grp = p;
				old = page_read(d, (uint32_t)(v - d->dom->vol),
				    blk, page) == ADVFS_E_OK &&
				    ADVFS_R32(h->self) == p && h->version == 0;
				continue;
			}
			if (p - p % ADVFS_T64_FRAG_GRP_PGS == grp && !old)
				continue;
			list_page(d, bf->use, (uint32_t)(v - d->dom->vol), blk,
			    p, 0);
			if (d->nomem)
				return;
		}
	}
}

/* Whether a link has its target in one page, with zeros behind it.  The type
 * can be damaged, and then this is the content of a file; but most have lines
 * or other modes. */
static bool
target_ok(const struct dump *d, const advfs_t64_bf_t *bf)
{
	const advfs_run_t *r = advfs_map_run(bf->map, 0);
	const advfs_volume_t *v = r == NULL ? NULL :
	    advfs_dom_vol(d->dom, r->vd);
	uint8_t page[ADVFS_PGSZ];
	uint32_t i, n;

	if ((bf->mode & 07777U) != 0777U || bf->size <= 0 ||
	    bf->size >= (int64_t)TARGET_MAX || bf->map->npages != 1 ||
	    v == NULL || !has_blk(r->blk) ||
	    page_read(d, (uint32_t)(v - d->dom->vol), r->blk, page) !=
	    ADVFS_E_OK)
		return false;
	n = (uint32_t)bf->size;
	for (i = 0; i < ADVFS_PGSZ; i++) {
		if (i < n ? page[i] < ' ' || page[i] == 127 : page[i] != 0)
			return false;
	}
	return true;
}

static int
bitfile(void *arg, const advfs_t64_bf_t *bf)
{
	struct dump *d = arg;

	mark(d, d->used, bf->map, 0);
	switch (bf->use) {
	case ADVFS_T64_USE_BOOT:
		break;
	case ADVFS_T64_USE_DATA:
		mark(d, d->data, bf->map, 0);
		break;
	case ADVFS_T64_USE_FRAGS:
		/* Only the headers of its groups.  The rest is of files. */
		mark(d, d->data, bf->map, ADVFS_T64_FRAG_GRP_PGS);
		list(d, bf, ADVFS_T64_FRAG_GRP_PGS);
		list_free(d, bf);
		break;
	case ADVFS_T64_USE_INDEX:
		list(d, bf, 1);
		break;
	case ADVFS_T64_USE_LINK:
		if (bf->map->nblks == 0)
			break;
		if (target_ok(d, bf)) {
			list(d, bf, 1);
		} else {
			mark(d, d->data, bf->map, 0);
			d->nleft++;
		}
		break;
	default:
		list(d, bf, 1);
		break;
	}
	return d->nomem ? ADVFS_E_NOMEM : 0;
}

/* ---- What is in them --------------------------------------------------- */

/* The entries of a directory.  No one goes over a border of 512 bytes.  Blocks
 * that do not look like that become zeros.  False if all do. */
static bool
dir_page(const struct dump *d, uint8_t *pg)
{
	uint32_t start, end, off, n, tag;
	advfs_dirent_t de;
	uint16_t size;
	bool any = false;
	int kind;

	for (start = 0; start < ADVFS_PGSZ; start += ADVFS_DIRBLKSIZ) {
		end = start + ADVFS_DIRBLKSIZ;
		if (end > ADVFS_DIR_USABLE_SZ)
			end = ADVFS_DIR_USABLE_SZ;
		for (off = start; off < end; off += de.size) {
			/* The last one can have the end of the page in it */
			memcpy(&size, pg + off + 4, sizeof(size));
			de.size = 0;
			kind = -1;
			if (ADVFS_R16(size) != ADVFS_PGSZ - off) {
				kind = advfs_dirent_decode(pg, off, &de);
			} else if (end - off >= ADVFS_DIR_ENTRY_MIN) {
				const uint16_t cut = ADVFS_W16(end - off);

				memcpy(pg + off + 4, &cut, sizeof(cut));
				kind = advfs_dirent_decode(pg, off, &de);
				memcpy(pg + off + 4, &size, sizeof(size));
			}
			if (kind == -1 || de.size > end - off) {
				memset(pg + off, 0, end - off);
				break;
			}
			any = true;
			if (!d->scramble)
				continue;
			if (kind != 1) {
				memset(pg + off + 8U, 0, de.size - 8U);
				continue;
			}
			n = de.namelen;
			tag = (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(n);
			/* "." and ".." only have dots, which stay */
			advfs_scramble(d->key, pg + off + 8U, n);
			memset(pg + off + 8U + n, 0, tag - 8U - n);
			tag += (uint32_t)sizeof(advfs_tag_t);
			memset(pg + off + tag, 0, de.size - tag);
		}
	}
	return any;
}

/* Keep only the first bytes of the free frags of a page, from KB i on: the next
 * one, its own number and its size.  False if there are none. */
static bool
free_page(uint8_t *pg, uint32_t page, uint32_t i)
{
	uint32_t k, w[3], first = page * PG_KB;
	bool any = false;

	for (; i < PG_KB; i++) {
		memcpy(w, pg + i * KB, sizeof(w));
		k = ADVFS_R32(w[0]);
		if (ADVFS_R32(w[1]) != first + i || w[2] == 0 ||
		    ADVFS_R32(w[2]) > ADVFS_T64_FRAG_MAX || (k != UINT32_MAX &&
		    k / ADVFS_T64_FRAG_GRP_KB !=
		    first / ADVFS_T64_FRAG_GRP_KB))
			memset(w, 0, sizeof(w));
		else
			any = true;
		memset(pg + i * KB, 0, KB);
		memcpy(pg + i * KB, w, sizeof(w));
	}
	return any;
}

/* The header of a group of frags, and nothing of the frags */
static bool
frag_page(uint8_t *pg, uint32_t page)
{
	advfs_t64_frag_hdr_t *h = (void *)pg;
	uint32_t i, slot;

	if (ADVFS_R32(h->self) != page ||
	    ADVFS_R32(h->fragType) > ADVFS_T64_FRAG_MAX ||
	    ADVFS_R32(h->version) > 1U)
		return false;
	for (i = 0; i < ADVFS_T64_FRAG_GRP_KB; i++) {
		slot = ADVFS_R16(h->freeList[i]);
		if (ADVFS_R32(h->version) == 0 ||
		    (slot >= ADVFS_T64_FRAG_GRP_KB &&
		    slot != ADVFS_T64_FRAG_NULL))
			h->freeList[i] = 0;
	}
	memset(pg + sizeof(*h), 0, KB - sizeof(*h));
	if (h->version == 0)
		(void)free_page(pg, page, 1);
	else
		memset(pg + KB, 0, ADVFS_PGSZ - KB);
	return true;
}

/* A page of a tag directory.  Some wrong tags are damage, many tell that it is
 * something else. */
static bool
tag_page(const struct dump *d, uint8_t *pg, uint32_t page)
{
	advfs_tdir_pg_t *td = (void *)pg;
	const advfs_tag_record_t *r;
	uint32_t i, n = 0;
	uint16_t seq;

	if (ADVFS_R32(td->tpPgHdr.currPage) != page ||
	    advfs_tdir_pg_hdr_validate(&td->tpPgHdr) != ADVFS_E_OK)
		return false;
	for (i = page == 0; i < ADVFS_TD_TAGS_PG; i++) {
		r = &td->tMapA[i];
		seq = ADVFS_R16(r->u.inuse.seqNo);
		if ((seq & ADVFS_TD_IN_USE) != 0 ?
		    ADVFS_R16(r->u.inuse.vdIndex) == 0 ||
		    ADVFS_R16(r->u.inuse.vdIndex) > ADVFS_MAX_VDI :
		    ADVFS_R32(r->u.free_slot.nextFreeMap) > ADVFS_TD_TAGS_PG)
			n++;
	}
	if (n > TAGS_WRONG_MAX)
		return false;
	if (d->scramble)
		advfs_tagdir_clean(td);
	return true;
}

/* A node of the index of a directory: a head of 32 bytes with the number of
 * its entries, and these in the order of their keys (was: idxNodeT) */
static bool
index_page(const struct dump *d, uint8_t *pg)
{
	uint64_t n, key, last = 0;
	uint32_t i;

	memcpy(&n, pg, sizeof(n));
	n = ADVFS_R64(n);
	if (n > (ADVFS_PGSZ - INDEX_HEAD) / INDEX_ENTRY)
		return false;
	for (i = 0; i < n; i++, last = key) {
		memcpy(&key, pg + INDEX_HEAD + i * INDEX_ENTRY, sizeof(key));
		key = ADVFS_R64(key);
		if (key < last)
			return false;
	}
	i = INDEX_HEAD + (uint32_t)n * INDEX_ENTRY;
	if (d->scramble) {
		/* A page that is wrong becomes zeros instead, so that
		 * fsck_advfs can tell these from damage */
		memset(pg, 0, ADVFS_PGSZ);
		memcpy(pg + INDEX_HEAD, ADVFS_T64_IDX_LEFT_OUT,
		    sizeof(ADVFS_T64_IDX_LEFT_OUT));
		return true;
	}
	memset(pg + i, 0, ADVFS_PGSZ - i);
	return true;
}

/* A page of the log.  It has names, and all that was written to files with
 * atomic writes.  So instead of it comes a page as in a log that was never used,
 * unless somebody asked for it. */
static bool
log_page(const struct dump *d, uint8_t *pg)
{
	advfs_log_pg_t *lp = (void *)pg;
	const advfs_domain_id_t id = lp->hdr.dmnId;

	if (ADVFS_R32(lp->hdr.pgType) != ADVFS_PGT_FTXLOG ||
	    ADVFS_R32(lp->trlr.pgType) != ADVFS_PGT_FTXLOG ||
	    memcmp(&id, &lp->trlr.dmnId, sizeof(id)) != 0)
		return false;
	if (d->log_too)
		return true;
	memset(pg, 0, ADVFS_PGSZ);
	lp->hdr.pgType = lp->trlr.pgType = ADVFS_W32(ADVFS_PGT_FTXLOG);
	lp->hdr.dmnId = lp->trlr.dmnId = id;
	return true;
}

/* The size of a record with extents: xCnt is at cnt, and they begin at xa */
static uint32_t
xtnts_size(const uint8_t *rec, uint32_t len, size_t cnt, size_t xa)
{
	uint16_t n;

	if (len < xa)
		return len + 1U;
	memcpy(&n, rec + cnt, sizeof(n));
	xa += ADVFS_R16(n) * sizeof(advfs_extent_t);
	/* A wrong number is damage that others should see */
	return xa > len ? len : (uint32_t)xa;
}

/* How many bytes of a record are numbers of a known meaning.  The rest can be
 * anything. */
static uint32_t
rec_size(uint32_t type, const uint8_t *rec, uint32_t len)
{
	uint32_t n;

	switch (type) {
	case ADVFS_BSR_XTNTS:
		n = xtnts_size(rec, len, offsetof(advfs_t64_xtnts_t,
		    firstXtnt.xCnt), offsetof(advfs_t64_xtnts_t,
		    firstXtnt.bsXA));
		return n > sizeof(advfs_t64_xtnts_t) ? n :
		    (uint32_t)sizeof(advfs_t64_xtnts_t);
	case ADVFS_BSR_XTRA_XTNTS:
		return xtnts_size(rec, len, offsetof(advfs_xtra_xt_t, xCnt),
		    offsetof(advfs_xtra_xt_t, bsXA));
	case ADVFS_T64_SHADOW_XTNTS:
		return xtnts_size(rec, len, offsetof(advfs_t64_shadow_t, xCnt),
		    offsetof(advfs_t64_shadow_t, bsXA));
	case ADVFS_BSR_ATTR:
		return 88;		/* was: bsBfAttrT */
	case ADVFS_BSR_VD_ATTR:
		return (uint32_t)sizeof(advfs_vol_attr_t);
	case ADVFS_BSR_DMN_ATTR:
		return (uint32_t)sizeof(advfs_domain_attr_t);
	case ADVFS_T64_FREE_LIST:
		return 4;		/* was: bsMcellFreeListT */
	case 9:				/* BSR_VD_IO_PARAMS */
		return 24;
	case ADVFS_T64_DEL_LIST:
		return 8;		/* was: delLinkRT */
	case ADVFS_BSR_DMN_MATTR:
		return (uint32_t)sizeof(advfs_domain_mattr_t);
	case 16:			/* BSR_BF_INHERIT_ATTR */
		return 60;
	case 17:			/* BSR_RSVD17 */
		return 32;
	case 18:			/* BSR_BFS_QUOTA_ATTR */
		return 60;
	case 21:			/* BSR_DMN_TRANS_ATTR */
		return 16;
	case 22:			/* BSR_DMN_SS_ATTR */
		return 56;
	case 23:			/* BSR_DMN_FREEZE_ATTR */
		return 28;
	case 249:			/* BMTR_FS_DIR_INDEX_FILE: a tag */
		return 8;
	case ADVFS_T64_INDEX_FILE:
		return 16;		/* was: bsIdxBmtRecT */
	case 251:			/* BMTR_FS_TIME */
		return 4;
	case 252:			/* BMTR_FS_UNDEL_DIR: a tag */
		return 8;
	case ADVFS_BMTR_FS_STAT:
		return (uint32_t)sizeof(advfs_t64_stat_t);
	default:
		return 0;
	}
}

static void
prop_head(const struct dump *d, uint8_t *rec, uint32_t len)
{
	const uint32_t hsz = d->t->version >= ADVFS_T64_RBMT_VERSION ?
	    (uint32_t)sizeof(advfs_pl_head_t) :
	    (uint32_t)sizeof(advfs_t64_pl_head_v3_t);
	uint32_t n, max;

	if (len < hsz) {
		memset(rec, 0, len);
		return;
	}
	memcpy(&max, rec + hsz - 8U, sizeof(max));	/* the name's length */
	max = ADVFS_R32(max);
	if (max > len - hsz)
		max = len - hsz;
	for (n = 0; n < max && rec[hsz + n] != '\0'; n++)
		;
	memset(rec + hsz + n, 0, len - hsz - n);
	advfs_scramble(d->key, rec + hsz, n);
}

/* Take what is no number out of a record */
static void
record(const struct dump *d, uint32_t type, uint8_t *rec, uint32_t len)
{
	uint32_t n, keep;

	switch (type) {
	case ADVFS_BSR_BFS_ATTR:
		if (len < sizeof(advfs_fileset_entry_t)) {
			memset(rec, 0, len);
			break;
		}
		memset(rec + sizeof(advfs_fileset_entry_t), 0, len -
		    sizeof(advfs_fileset_entry_t));
		rec += offsetof(advfs_fileset_entry_t, setName);
		for (n = 0; n < ADVFS_BFS_NAME_SZ && rec[n] != '\0'; n++)
			;
		memset(rec + n, 0, ADVFS_BFS_NAME_SZ - n);
		advfs_scramble(d->key, rec, n);
		break;
	case ADVFS_BSR_PROPLIST_HEAD:
		prop_head(d, rec, len);
		break;
	case ADVFS_BSR_PROPLIST_DATA:
		/* It can also begin with the end of a long name */
		keep = d->t->version >= ADVFS_T64_RBMT_VERSION ?
		    (uint32_t)sizeof(advfs_pl_data_t) : 0;
		if (keep > len)
			keep = 0;
		memset(rec + keep, 0, len - keep);
		break;
	case ADVFS_T64_FS_DATA:
		advfs_scramble_path(d->key, rec, len);
		break;
	default:
		n = rec_size(type, rec, len);
		if (n > len)
			n = 0;
		memset(rec + n, 0, len - n);
		break;
	}
}

static void
mcell(const struct dump *d, advfs_mcell_t *mc)
{
	uint32_t off = 0, pad;
	advfs_mcell_rec_t hdr;

	while (off + sizeof(hdr) <= ADVFS_BSC_R_SZ) {
		memcpy(&hdr, mc->bsMR0 + off, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL || hdr.bCnt < sizeof(hdr) ||
		    hdr.bCnt > ADVFS_BSC_R_SZ - off) {
			off += (uint32_t)sizeof(hdr);	/* it can be damaged */
			break;
		}
		/* A free one can have the lists of its volume, and what is left
		 * of a file */
		if (mc->tag.num == 0 && hdr.type != ADVFS_T64_FREE_LIST &&
		    hdr.type != ADVFS_T64_DEL_LIST)
			break;
		record(d, hdr.type, mc->bsMR0 + off + sizeof(hdr),
		    hdr.bCnt - (uint32_t)sizeof(hdr));
		off += hdr.bCnt;
		pad = (0U - off) & 3U;
		if (pad > ADVFS_BSC_R_SZ - off)
			pad = ADVFS_BSC_R_SZ - off;
		memset(mc->bsMR0 + off, 0, pad);
		off += pad;
	}
	if (off < ADVFS_BSC_R_SZ)
		memset(mc->bsMR0 + off, 0, ADVFS_BSC_R_SZ - off);
}

static bool
bmt_page(const struct dump *d, uint8_t *pg, uint32_t page)
{
	advfs_bmt_page_t *bmt = (void *)pg;
	uint32_t i;

	if (!advfs_t64_bmt_page_ok(d->t, bmt, page))
		return false;
	for (i = 0; d->scramble && i < ADVFS_BSPG_CELLS; i++)
		mcell(d, &bmt->bsMCA[i]);
	return true;
}

/* What a word of a bitmap, for the 32 bits from b, should be.  Bits behind the
 * end of the volume are in *behind. */
static uint32_t
sbm_word(const struct dump *d, uint32_t vol, uint64_t b, uint32_t *behind)
{
	const advfs_volume_t *v = &d->dom->vol[vol];
	const uint64_t end = v->vd_blk_cnt != 0 ? v->vd_blk_cnt / d->bit_blks :
	    nbits(d, vol);
	uint32_t k, used = 0;

	*behind = 0;
	for (k = 0; k < 32U; k++) {
		if (b + k >= end)
			*behind |= 1U << k;
		else if (b + k < nbits(d, vol) && bit(d->used[vol], b + k))
			used |= 1U << k;
	}
	return used;
}

/*
 * Nothing in a page of the storage bitmap says that it is one.  So words that
 * do not agree with the blocks in use are changed, but for those that are all 0
 * or all 1, which tell nothing.  With many of them it can be another page.
 */
static bool
sbm_page(struct dump *d, uint8_t *pg, const struct meta *m)
{
	const uint64_t first = (uint64_t)m->page * ADVFS_SBM_BITS;
	advfs_sbm_page_t *sbm = (void *)pg;
	uint32_t w, val, used, behind, n = 0, xor_val = 0;

	for (w = 0; w < ADVFS_SBM_WORDS; w++) {
		val = ADVFS_R32(sbm->map[w]);
		used = sbm_word(d, m->of, first + (uint64_t)w * 32U, &behind);
		if (val != 0 && val != UINT32_MAX &&
		    ((val & ~behind) != used || ((val & behind) != 0 &&
		    (val & behind) != behind))) {
			if (++n > SBM_WRONG_MAX)
				return false;
			sbm->map[w] = ADVFS_W32(used);
		}
		xor_val ^= sbm->map[w];
	}
	d->nword += n;
	sbm->lgSqNm = 0;
	sbm->xor_val = xor_val;
	return true;
}

/* Take out of a page what is not for others.  False: it does not look like what
 * it should be, and is not copied. */
static bool
page_clean(struct dump *d, const struct meta *m, uint8_t *pg)
{
	static const uint8_t zero[ADVFS_PGSZ];

	/* Pages that were never used are no trouble */
	if (memcmp(pg, zero, sizeof(zero)) == 0)
		return true;
	switch (m->use) {
	case ADVFS_T64_USE_BMT:
		return bmt_page(d, pg, m->page);
	case ADVFS_T64_USE_SBM:
		return sbm_page(d, pg, m);
	case ADVFS_T64_USE_TAGS:
		return tag_page(d, pg, m->page);
	case ADVFS_T64_USE_LOG:
		return log_page(d, pg);
	case ADVFS_T64_USE_FRAGS:
		return frag_page(pg, m->page);
	case ADVFS_T64_USE_DIR:
		return dir_page(d, pg);
	case ADVFS_T64_USE_LINK:
		if (d->scramble)
			advfs_scramble_path(d->key, pg, ADVFS_PGSZ);
		return true;
	case ADVFS_T64_USE_INDEX:
		return index_page(d, pg);
	default:
		return false;
	}
}

/* ---- The images -------------------------------------------------------- */

/* A damaged map can lead to a page of something else.  What says best what it
 * is comes first. */
static int
rank(enum advfs_t64_use use)
{
	switch (use) {
	case ADVFS_T64_USE_BMT:
		return 0;
	case ADVFS_T64_USE_LOG:
		return 1;
	case ADVFS_T64_USE_TAGS:
		return 2;
	case ADVFS_T64_USE_FRAGS:
		return 3;
	case ADVFS_T64_USE_SBM:
		return 4;
	case ADVFS_T64_USE_DIR:
		return 5;
	default:
		return 6;
	}
}

static int
cmp_u32(uint32_t a, uint32_t b)
{
	return a < b ? -1 : a > b;
}

static int
meta_cmp(const void *pa, const void *pb)
{
	const struct meta *a = pa, *b = pb;
	int c = rank(a->use) - rank(b->use);

	if (c == 0)
		c = cmp_u32(a->vol, b->vol);
	if (c == 0)
		c = cmp_u32(a->blk, b->blk);
	if (c == 0)
		c = cmp_u32(a->page, b->page);
	return c != 0 ? c : cmp_u32(a->of, b->of);
}

static int
write_at(int fd, uint64_t off, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	ssize_t n;

	while (len > 0) {
		n = pwrite(fd, p, len, (off_t)off);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += n;
		off += (uint64_t)n;
		len -= (size_t)n;
	}
	return 0;
}

/* The magic number is all that Tru64 has in its superblock */
static int
write_magic(const advfs_volume_t *v, int fd)
{
	uint32_t magic;

	if (v->io.read(v->io.ctx, ADVFS_TRU64_MAGIC_OFF, &magic,
	    sizeof(magic)) != 0 || ADVFS_R32(magic) != MSFS_MAGIC)
		return 0;
	return write_at(fd, ADVFS_TRU64_MAGIC_OFF, &magic, sizeof(magic));
}

static int
write_vol(struct dump *d, uint32_t vol, const char *out)
{
	const advfs_volume_t *v = &d->dom->vol[vol];
	uint8_t page[ADVFS_PGSZ];
	const struct meta *m;
	uint32_t npages = 0;
	bool made;
	size_t i;
	int fd, rc;

	fd = open(out, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	made = fd >= 0;
	if (!made || ftruncate(fd, (off_t)advfs_io_posix_size(v->fd)) != 0 ||
	    write_magic(v, fd) != 0)
		goto error;
	for (i = 0; i < d->nmeta; i++) {
		m = &d->meta[i];
		/* The first page of the BMT is there twice */
		if (m->vol != vol || (i > 0 && meta_cmp(m, m - 1) == 0))
			continue;
		if (page_read(d, vol, m->blk, page) != ADVFS_E_OK) {
			fprintf(d->log, "Volume %u, block %u cannot be "
			    "read.\n", v->vd, m->blk);
			d->nbad++;
			continue;
		}
		/* The other frags on the page are of files, so it is no
		 * loss to leave it out */
		if (m->use == ADVFS_T64_USE_FRAGS &&
		    m->page % ADVFS_T64_FRAG_GRP_PGS != 0) {
			if (any_marked(d, d->done, vol, m->blk) ||
			    !free_page(page, m->page, 0))
				continue;
		} else if (any_marked(d, d->data, vol, m->blk) ||
		    any_marked(d, d->done, vol, m->blk) ||
		    !page_clean(d, m, page)) {
			d->nleft++;
			continue;
		}
		if (write_at(fd, (uint64_t)m->blk * ADVFS_BS_BLKSIZE, page,
		    sizeof(page)) != 0)
			goto error;
		mark_pages(d, d->done, vol, m->blk, 1);
		npages++;
	}
	if (fsync(fd) != 0)
		goto error;
	rc = close(fd);
	fd = -1;
	if (rc != 0)
		goto error;
	fprintf(d->log, "%s: volume %u, %u of %u pages\n", out, v->vd, npages,
	    v->dev_pgs);
	return ADVFS_E_OK;
error:
	fprintf(stderr, "%s: %s\n", out, strerror(errno));
	if (fd >= 0)
		close(fd);
	if (made)
		unlink(out);
	return ADVFS_E_IO;
}

static int
dump_all(struct dump *d, char *const out[])
{
	uint32_t i;
	int rc;

	d->used = calloc(d->dom->nvol, sizeof(*d->used));
	d->data = calloc(d->dom->nvol, sizeof(*d->data));
	d->done = calloc(d->dom->nvol, sizeof(*d->done));
	if (d->used == NULL || d->data == NULL || d->done == NULL)
		return ADVFS_E_NOMEM;
	for (i = 0; i < d->dom->nvol; i++) {
		d->used[i] = calloc((size_t)(nbits(d, i) / 8U + 1U), 1);
		d->data[i] = calloc((size_t)(nbits(d, i) / 8U + 1U), 1);
		d->done[i] = calloc((size_t)(nbits(d, i) / 8U + 1U), 1);
		if (d->used[i] == NULL || d->data[i] == NULL ||
		    d->done[i] == NULL)
			return ADVFS_E_NOMEM;
		/* It has a fixed place, also if its map is damaged */
		list_page(d, ADVFS_T64_USE_BMT, i, MSFS_RESERVED_BLKS, 0, i);
		if (d->nomem)
			return ADVFS_E_NOMEM;
	}
	rc = advfs_t64_bitfiles(d->t, bitfile, d);
	if (rc == ADVFS_E_OK)
		qsort(d->meta, d->nmeta, sizeof(*d->meta), meta_cmp);
	for (i = 0; i < d->dom->nvol && rc == ADVFS_E_OK; i++)
		rc = write_vol(d, i, out[i]);
	/* Only the ones made here: the last one has removed its own */
	if (rc != ADVFS_E_OK && i > 0) {
		for (i--; i-- > 0;)
			unlink(out[i]);
	}
	return rc;
}

int
advfs_metadump_t64(advfs_dom_t *dom, char *const out[], bool scramble,
    bool log_too, FILE *log)
{
	struct dump d;
	advfs_t64_t t;
	uint32_t i;
	int rc;

	memset(&d, 0, sizeof(d));
	d.t = &t;
	d.dom = dom;
	d.log = log;
	d.scramble = scramble;
	d.log_too = log_too;
	if (scramble) {
		rc = advfs_scramble_key(d.key);
		if (rc != ADVFS_E_OK)
			return rc;
	}
	rc = advfs_t64_open(&t, dom, log, "", true);
	if (rc != ADVFS_E_OK)
		return rc == ADVFS_E_CORRUPT ? ADVFS_E_IO : rc;
	d.bit_blks = t.version >= ADVFS_T64_RBMT_VERSION ? ADVFS_T64_PG_BLKS :
	    2U;
	d.nbad = t.nbad;
	rc = dump_all(&d, out);
	if (rc == ADVFS_E_NOMEM)
		fprintf(stderr, "not enough memory\n");
	if (d.nleft > 0)
		fprintf(log, "%u pages of metadata do not look like that, and "
		    "are left out.\n", d.nleft);
	if (d.nword > 0)
		fprintf(log, "%u words of the storage bitmap do not agree with "
		    "the blocks in use, and are changed.\n", d.nword);
	if (rc == ADVFS_E_OK && d.nleft + d.nword + d.nbad > 0)
		rc = ADVFS_E_CORRUPT;
	for (i = 0; i < dom->nvol; i++) {
		if (d.used != NULL)
			free(d.used[i]);
		if (d.data != NULL)
			free(d.data[i]);
		if (d.done != NULL)
			free(d.done[i]);
	}
	free(d.used);
	free(d.data);
	free(d.done);
	free(d.meta);
	advfs_t64_close(&t);
	return rc;
}
