/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * t64.c -- the commands of advfsdb for volumes made by Tru64 UNIX.
 *
 * Only those that need to know the layout are here; lists of files work through
 * advfs_src_t.  Block numbers count 512 bytes, as on the volumes themselves.
 */

#include <sys/stat.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_tru64.h"
#include "advfs/ods_validate.h"
#include "advfs_check.h"
#include "advfs_jrnl.h"

#include "db.h"

#define SET_NAME_BUF	(4U * ADVFS_BFS_NAME_SZ + 8U)
#define DIR_NAME_BUF	(4U * ADVFS_DIR_MAX_NAME + 8U)

static const char *const rsvd_name[ADVFS_T64_RSVD_TAGS] = {
	"RBMT", "storage bitmap", "filesets", "log", "BMT", "boot blocks"
};

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static const char *
set_str(const advfs_t64_set_t *s, char *buf, size_t sz)
{
	return advfs_name_str(s->name, (uint32_t)strlen(s->name), buf, sz);
}

/* Find the fileset that commands look at.  All is said if that fails. */
static int
set_choose(struct db *db)
{
	const advfs_t64_t *t = &db->t64;
	const char *arg = db->set_arg;
	char nm[SET_NAME_BUF];
	uint32_t i, num = 0;
	bool by_tag;

	if (arg == NULL && t->nset == 1) {
		db->set = &t->set[0];
		return 0;
	}
	by_tag = arg != NULL && arg[0] == '#' && advfs_parse_u32(arg + 1, &num);
	for (i = 0; i < t->nset && arg != NULL; i++) {
		if (by_tag ? t->set[i].tag != num :
		    strcmp(t->set[i].name, arg) != 0)
			continue;
		db->set = &t->set[i];
		return 0;
	}
	if (t->nset == 0)
		return fail("no fileset was found");
	if (arg != NULL)
		(void)fail("there is no fileset \"%s\"", arg);
	else
		(void)fail("select a fileset with -s");
	for (i = 0; i < t->nset; i++)
		fprintf(stderr, "  #%u \"%s\"\n", t->set[i].tag,
		    set_str(&t->set[i], nm, sizeof(nm)));
	return EX_USE;
}

int
t64_open(struct db *db, bool replay, bool need_set)
{
	int ret = 0;

	if (advfs_t64_open(&db->t64, &db->dom, stderr, "advfsdb: ", !replay) !=
	    ADVFS_E_OK)
		return EX_USE;
	if (advfs_dom_vol(&db->dom, db->vd) == NULL) {
		(void)fail("there is no volume %u", db->vd);
		return EX_USE;
	}
	if (need_set || db->set_arg != NULL)
		ret = set_choose(db);
	if (db->set != NULL)
		db->src = db->set->src;
	return ret;
}

static bool
is_blk(uint32_t blk)
{
	return blk != ADVFS_XTNT_TERM && blk != ADVFS_PERM_HOLE_START;
}

/* The page of a map that has this block, and the block in that page */
static bool
map_has(const advfs_map_t *map, uint32_t vd, uint32_t blk, uint32_t *page,
    uint32_t *off)
{
	uint32_t i;

	for (i = 0; i < map->nrun; i++) {
		const advfs_run_t *r = &map->run[i];

		if (!is_blk(r->blk) || r->vd != vd || blk < r->blk ||
		    (blk - r->blk) / ADVFS_T64_PG_BLKS >= r->cnt)
			continue;
		*page = r->page + (blk - r->blk) / ADVFS_T64_PG_BLKS;
		*off = (blk - r->blk) % ADVFS_T64_PG_BLKS;
		return true;
	}
	return false;
}

/* How many blocks one bit of the storage bitmap is for */
static uint32_t
bit_blks(const struct db *db)
{
	return db->t64.version >= ADVFS_T64_RBMT_VERSION ? ADVFS_T64_PG_BLKS :
	    2U;
}

/* ------------------------------------------------------------------ */
/* Records                                                            */
/* ------------------------------------------------------------------ */

static const char *
t64_rec_name(uint32_t type)
{
	switch (type) {
	case ADVFS_T64_SHADOW_XTNTS:	return "SHADOW_XTNTS";
	case ADVFS_T64_FREE_LIST:	return "MCELL_FREE_LIST";
	case ADVFS_T64_VD_IO:		return "VD_IO_PARAMS";
	case ADVFS_T64_DEL_LIST:	return "DEF_DEL_MCELL_LIST";
	case ADVFS_T64_INHERIT:		return "BF_INHERIT_ATTR";
	case ADVFS_T64_RSVD17:		return "RSVD17";
	case ADVFS_T64_QUOTA_ATTR:	return "BFS_QUOTA_ATTR";
	case ADVFS_T64_DMN_TRANS:	return "DMN_TRANS_ATTR";
	case ADVFS_T64_VFAST:		return "DMN_SS_ATTR";
	case ADVFS_T64_DMN_FREEZE:	return "DMN_FREEZE_ATTR";
	case ADVFS_T64_DIR_INDEX:	return "BMTR_FS_DIR_INDEX_FILE";
	case ADVFS_T64_INDEX_FILE:	return "BMTR_FS_INDEX_FILE";
	case ADVFS_T64_FS_TIME:		return "BMTR_FS_TIME";
	case ADVFS_T64_UNDEL_DIR:	return "BMTR_FS_UNDEL_DIR";
	case ADVFS_T64_FS_DATA:		return "BMTR_FS_DATA";
	default:			return rec_type_name(type);
	}
}

static void
t64_extents(const uint8_t *p, uint32_t len, uint32_t cnt)
{
	const uint32_t max = len / (uint32_t)sizeof(advfs_extent_t);
	advfs_extent_t x;
	uint32_t i, blk;

	if (cnt > max)
		printf("      (only %u entries fit)\n", max);
	for (i = 0; i < cnt && i < max; i++) {
		memcpy(&x, p + i * sizeof(x), sizeof(x));
		blk = ADVFS_R32(x.vdBlk);
		printf("      [%u] bfPage=%u ", i, ADVFS_R32(x.bfPage));
		if (blk == ADVFS_XTNT_TERM)
			printf("end or hole\n");
		else if (blk == ADVFS_PERM_HOLE_START)
			printf("hole, also in the original\n");
		else
			printf("vdBlk=%u\n", blk);
	}
}

/* The extent maps.  False if it is another type. */
static bool
print_xtnts(uint32_t type, const uint8_t *p, uint32_t len)
{
	static const char *const kinds[] = { "append", "stripe", "shadow" };
	const uint32_t first = offsetof(advfs_t64_xtnts_t, firstXtnt) +
	    offsetof(advfs_prim_xt_t, bsXA);
	advfs_t64_xtnts_t xr;
	advfs_t64_shadow_t sh;
	advfs_xtra_xt_t xx;
	uint32_t k;

	if (type == ADVFS_BSR_XTNTS && len >= sizeof(xr)) {
		memcpy(&xr, p, sizeof(xr));
		k = ADVFS_R32(xr.type);
		printf("      type=%u (%s) xCnt=%u mcellCnt=%u blksPerPage=%u "
		    "segmentSize=%u chain %u.%u on volume %u\n", k,
		    k < ARRAY_LEN(kinds) ? kinds[k] : "?",
		    ADVFS_R16(xr.firstXtnt.xCnt),
		    ADVFS_R16(xr.firstXtnt.mcellCnt),
		    ADVFS_R32(xr.blksPerPage), ADVFS_R32(xr.segmentSize),
		    (unsigned)xr.chainMCId.page, (unsigned)xr.chainMCId.cell,
		    ADVFS_R32(xr.chainVdIndex));
		/* Version 3 only has extents here in reserved files */
		if (ADVFS_R16(xr.firstXtnt.xCnt) != UINT16_MAX)
			t64_extents(p + first, len - first,
			    ADVFS_R16(xr.firstXtnt.xCnt));
		return true;
	}
	k = offsetof(advfs_t64_shadow_t, bsXA);
	if (type == ADVFS_T64_SHADOW_XTNTS && len >= k) {
		memcpy(&sh, p, k);
		printf("      volume=%u xCnt=%u mcellCnt=%u blksPerPage=%u\n",
		    ADVFS_R16(sh.allocVdIndex), ADVFS_R16(sh.xCnt),
		    ADVFS_R16(sh.mcellCnt), ADVFS_R16(sh.blksPerPage));
		t64_extents(p + k, len - k, ADVFS_R16(sh.xCnt));
		return true;
	}
	k = offsetof(advfs_xtra_xt_t, bsXA);
	if (type == ADVFS_BSR_XTRA_XTNTS && len >= k) {
		memcpy(&xx, p, k);
		printf("      xCnt=%u blksPerPage=%u\n", ADVFS_R16(xx.xCnt),
		    ADVFS_R16(xx.blksPerPage));
		t64_extents(p + k, len - k, ADVFS_R16(xx.xCnt));
		return true;
	}
	return false;
}

/* The attributes of a bitfile, and what a directory or an index has */
static bool
print_bf_rec(uint32_t type, const uint8_t *p, uint32_t len)
{
	static const char *const states[] = {
		"INVALID", "CREATING", "DELETING", "VALID"
	};
	advfs_t64_attr_t at;
	advfs_t64_stat_t st;
	advfs_t64_index_t ix;
	advfs_tag_t tag;
	uint32_t k;

	if (type == ADVFS_BSR_ATTR && len >= sizeof(at)) {
		memcpy(&at, p, sizeof(at));
		k = ADVFS_R32(at.state);
		printf("      state=%s bfPgSz=%u cloneId=%u cloneCnt=%u "
		    "maxClonePgs=%u deleteWithClone=%u outOfSyncClone=%u\n",
		    k < ARRAY_LEN(states) ? states[k] : "?",
		    ADVFS_R32(at.bfPgSz), ADVFS_R32(at.cloneId),
		    ADVFS_R32(at.cloneCnt), ADVFS_R32(at.maxClonePgs),
		    ADVFS_R16(at.deleteWithClone),
		    ADVFS_R16(at.outOfSyncClone));
	} else if (type == ADVFS_BMTR_FS_STAT && len >= sizeof(st)) {
		memcpy(&st, p, sizeof(st));
		printf("      mode=0%o uid=%u gid=%u size=%lld nlink=%u "
		    "rdev=%x parent=%u\n", ADVFS_R32(st.mode),
		    ADVFS_R32(st.uid), ADVFS_R32(st.gid),
		    (long long)ADVFS_R64((uint64_t)st.size),
		    ADVFS_R32(st.nlink), ADVFS_R32(st.rdev),
		    ADVFS_R32(st.dir_tag.num));
		printf("      frag: page=%u KB=%u slot=%u\n",
		    ADVFS_R32(st.fragPage), ADVFS_R32(st.fragType),
		    ADVFS_R32(st.fragSlot));
	} else if ((type == ADVFS_T64_DIR_INDEX ||
	    type == ADVFS_T64_UNDEL_DIR) && len >= sizeof(tag)) {
		memcpy(&tag, p, sizeof(tag));
		printf("      tag %u.%x\n", ADVFS_R32(tag.num),
		    ADVFS_R32(tag.seq));
	} else if (type == ADVFS_T64_INDEX_FILE && len >= sizeof(ix)) {
		memcpy(&ix, p, sizeof(ix));
		printf("      names: page %u, %u levels; free space: page %u, "
		    "%u levels\n", ADVFS_R32(ix.fname_page),
		    ADVFS_R32(ix.fname_levels), ADVFS_R32(ix.ffree_page),
		    ADVFS_R32(ix.ffree_levels));
	} else if (type == ADVFS_T64_FS_DATA) {
		char nm[4U * ADVFS_BSC_R_SZ + 8U];

		printf("      \"%s\"\n", advfs_name_str((const char *)p, len,
		    nm, sizeof(nm)));
	} else {
		return false;
	}
	return true;
}

/* What belongs to a domain, a volume or a fileset */
static void
print_dmn_rec(uint32_t type, const uint8_t *p, uint32_t len)
{
	char nm[SET_NAME_BUF];
	advfs_domain_mattr_t dma;
	advfs_t64_dmn_trans_t tr;
	advfs_fileset_entry_t fe;
	advfs_vol_attr_t va;
	uint32_t n;

	if (type == ADVFS_BSR_VD_ATTR && len >= sizeof(va)) {
		memcpy(&va, p, sizeof(va));
		printf("      vdIndex=%u state=%s vdBlkCnt=%u stgCluster=%u "
		    "serviceClass=%u\n", ADVFS_R16(va.vdIndex),
		    state_name(ADVFS_R32(va.state)), ADVFS_R32(va.vdBlkCnt),
		    ADVFS_R32(va.stgCluster), ADVFS_R32(va.serviceClass));
	} else if (type == ADVFS_BSR_DMN_MATTR && len >= sizeof(dma)) {
		memcpy(&dma, p, sizeof(dma));
		printf("      seqNum=%u vdCnt=%u ftxLogPgs=%u "
		    "delPendingBfSet=%u\n", ADVFS_R32(dma.seqNum),
		    ADVFS_R16(dma.vdCnt), ADVFS_R32(dma.ftxLogPgs),
		    ADVFS_R32(dma.delPendingBfSet.num));
	} else if (type == ADVFS_T64_DMN_TRANS && len >= sizeof(tr)) {
		memcpy(&tr, p, sizeof(tr));
		printf("      op=%u\n", ADVFS_R32(tr.op));
	} else if (type == ADVFS_BSR_BFS_ATTR && len >= sizeof(fe)) {
		memcpy(&fe, p, sizeof(fe));
		for (n = 0; n < ADVFS_BFS_NAME_SZ && fe.setName[n] != '\0';
		    n++)
			continue;
		printf("      name=\"%s\" state=%u cloneId=%u origSet=%u "
		    "nextClone=%u frag file=%u\n", advfs_name_str(fe.setName,
		    n, nm, sizeof(nm)), ADVFS_R16(fe.state),
		    ADVFS_R32(fe.cloneId), ADVFS_R32(fe.origSetTag.num),
		    ADVFS_R32(fe.nextCloneSetTag.num),
		    ADVFS_R32(fe.fragBfTag.num));
	}
}

static void
t64_mcell(const advfs_mcell_t *mc)
{
	uint32_t off = 0, len;
	advfs_mcell_rec_t hdr;
	const uint8_t *p;

	printf("    tag %d.%x, set %d.%x, next mcell %u.%u on volume %u, "
	    "segment %u\n", (int)ADVFS_R32(mc->tag.num),
	    ADVFS_R32(mc->tag.seq), (int)ADVFS_R32(mc->bfSetTag.num),
	    ADVFS_R32(mc->bfSetTag.seq), (unsigned)mc->nextMCId.page,
	    (unsigned)mc->nextMCId.cell, ADVFS_R16(mc->nextVdIndex),
	    ADVFS_R16(mc->linkSegment));
	while (off + sizeof(hdr) <= ADVFS_BSC_R_SZ) {
		memcpy(&hdr, mc->bsMR0 + off, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL)
			break;
		printf("    record: type=%s (%u) version=%u bCnt=%u\n",
		    t64_rec_name(hdr.type), (unsigned)hdr.type,
		    (unsigned)hdr.version, (unsigned)hdr.bCnt);
		if (hdr.bCnt < sizeof(hdr) || hdr.bCnt > ADVFS_BSC_R_SZ - off) {
			printf("      the length is wrong\n");
			break;
		}
		p = mc->bsMR0 + off + sizeof(hdr);
		len = hdr.bCnt - (uint32_t)sizeof(hdr);
		if (!print_xtnts(hdr.type, p, len) &&
		    !print_bf_rec(hdr.type, p, len))
			print_dmn_rec(hdr.type, p, len);
		off += (hdr.bCnt + 3U) & ~3U;
	}
	if (off == 0)
		printf("    (no records)\n");
}

/* ------------------------------------------------------------------ */
/* verify, domain, volumes, fileset                                   */
/* ------------------------------------------------------------------ */

int
t64_verify(struct db *db)
{
	advfs_check_res_t r;

	advfs_t64_check(&db->dom, stdout, false, &r);
	if (!r.fatal)
		printf("%u filesets, %u files, %llu of %llu mcells in use, "
		    "%u leaks\n", r.nother, r.nfiles,
		    (unsigned long long)r.nused, (unsigned long long)r.ntotal,
		    r.nleak);
	if (r.nomem) {
		printf("verify: INCOMPLETE, not enough memory\n");
		return EX_BAD;
	}
	if (r.missing_vol) {
		printf("verify: INCOMPLETE, give all volumes of the domain "
		    "with -V, and no others\n");
		return EX_BAD;
	}
	if (r.nerr > 0) {
		printf("verify: FAILED (%u error(s))\n", r.nerr);
		return EX_BAD;
	}
	if (r.fatal || r.nio > 0) {
		printf("verify: INCOMPLETE, not everything could be read\n");
		return EX_BAD;
	}
	printf("verify: OK\n");
	return 0;
}

int
t64_domain(struct db *db)
{
	const advfs_t64_t *t = &db->t64;
	const advfs_t64_replay_t *lg = &t->replay;
	const advfs_domain_mattr_t *p;
	const advfs_domain_attr_t *da;
	advfs_cell_ref_t c = { 0, 0, ADVFS_T64_CELL_RBMT };
	advfs_domain_mattr_t dma;
	advfs_mcell_t mc;
	uint32_t i, at = 0;
	int ret = 0;

	printf("Domain of Tru64 UNIX\n");
	printf("  version        %u\n", t->version);
	memset(&dma, 0, sizeof(dma));
	for (i = 0; i < db->dom.nvol; i++) {
		c.vd = db->dom.vol[i].vd;
		da = advfs_t64_rec(t, true, &c, ADVFS_BSR_DMN_ATTR,
		    sizeof(*da), NULL, &mc);
		if (da == NULL) {
			printf("  volume %u       attributes MISSING\n", c.vd);
			ret = EX_BAD;
		} else {
			printf("  volume %-3u     domain id %x.%x, room for %u "
			    "volumes\n", c.vd,
			    ADVFS_R32((uint32_t)da->bfDomainId.tv_sec),
			    ADVFS_R32((uint32_t)da->bfDomainId.tv_usec),
			    ADVFS_R32(da->maxVds));
		}
		/* The one with the highest number counts */
		p = advfs_t64_rec(t, true, &c, ADVFS_BSR_DMN_MATTR, sizeof(*p),
		    NULL, &mc);
		if (p != NULL && (at == 0 ||
		    ADVFS_R32(p->seqNum) > ADVFS_R32(dma.seqNum))) {
			dma = *p;
			at = c.vd;
		}
	}
	if (at == 0) {
		printf("Changeable domain attributes: MISSING\n");
		return EX_BAD;
	}
	printf("Changeable domain attributes, on volume %u\n", at);
	printf("  sequence       %u\n", ADVFS_R32(dma.seqNum));
	printf("  volumes        %u, %u of them given\n", ADVFS_R16(dma.vdCnt),
	    db->dom.nvol);
	printf("  owner          %u:%u mode 0%o\n", ADVFS_R32(dma.uid),
	    ADVFS_R32(dma.gid), ADVFS_R32(dma.mode));
	printf("  recovery       %s\n", ADVFS_R16(dma.recoveryFailed) != 0 ?
	    "FAILED before" : "ok");
	printf("  log pages      %u\n", ADVFS_R32(dma.ftxLogPgs));
	if (lg->why != NULL)
		printf("  log            cannot be used: %s\n", lg->why);
	else
		printf("  log            recovery reads %u records, %u pages "
		    "change, %u changes are not finished\n", lg->records,
		    lg->pages, lg->unfinished);
	printf("  filesets       %u, and %u that are being deleted\n", t->nset,
	    t->ndel);
	return lg->why != NULL ? EX_BAD : ret;
}

static void
print_map(const char *name, const advfs_map_t *m)
{
	uint32_t i;

	printf("  %-15s %6u pages", name, m->npages);
	for (i = 0; i < m->nrun && i < 6U; i++) {
		if (is_blk(m->run[i].blk))
			printf(", %u-%u", m->run[i].blk, m->run[i].blk +
			    m->run[i].cnt * ADVFS_T64_PG_BLKS - 1U);
		else
			printf(", hole");
	}
	printf("%s%s%s\n", i < m->nrun ? ", ..." : "",
	    m->err != ADVFS_MAP_OK ? " DAMAGED: " : "",
	    m->err != ADVFS_MAP_OK ? m->why : "");
}

/* The blocks of a volume.  If its attributes are lost, those of the device. */
static uint64_t
vol_blks(const advfs_volume_t *v)
{
	return v->vd_blk_cnt != 0 ? v->vd_blk_cnt :
	    (uint64_t)v->dev_pgs * ADVFS_T64_PG_BLKS;
}

/* Count the free space of a volume in the storage bitmap */
static int
print_free(const struct db *db, const advfs_volume_t *v, const advfs_map_t *m)
{
	uint64_t n = vol_blks(v) / bit_blks(db);
	uint64_t i, nfree = 0, run = 0, longest = 0;
	uint32_t areas = 0, b;
	advfs_sbm_page_t pg;

	/* The device can be larger than the volume */
	if (v->vd_blk_cnt == 0 && m->npages > 0 &&
	    n > (uint64_t)m->npages * ADVFS_SBM_BITS)
		n = (uint64_t)m->npages * ADVFS_SBM_BITS;
	for (i = 0; i < n; i++) {
		b = (uint32_t)(i % ADVFS_SBM_BITS);
		if (b == 0 && advfs_t64_page(&db->t64, m,
		    (uint32_t)(i / ADVFS_SBM_BITS), &pg) != ADVFS_E_OK)
			return fail("volume %u: page %u of the storage bitmap "
			    "cannot be read", v->vd,
			    (uint32_t)(i / ADVFS_SBM_BITS));
		if (ADVFS_R32(pg.map[b / 32U]) >> (b % 32U) & 1U) {
			run = 0;
			continue;
		}
		areas += run == 0;
		nfree++;
		if (++run > longest)
			longest = run;
	}
	printf("  free            %6llu blocks in %u areas, the longest has "
	    "%llu%s\n", (unsigned long long)nfree * bit_blks(db), areas,
	    (unsigned long long)longest * bit_blks(db), v->vd_blk_cnt != 0 ?
	    "" : " (at most, as the size of the volume is not known)");
	return 0;
}

int
t64_volumes(struct db *db)
{
	const advfs_t64_t *t = &db->t64;
	const bool v4 = t->version >= ADVFS_T64_RBMT_VERSION;
	const advfs_vol_attr_t *va;
	const advfs_volume_t *v;
	advfs_cell_ref_t c;
	advfs_mcell_t mc;
	advfs_map_t map;
	uint32_t i, k;
	int ret = 0;

	for (i = 0; i < db->dom.nvol; i++) {
		v = &db->dom.vol[i];
		c.vd = v->vd;
		c.page = 0;
		c.cell = ADVFS_T64_CELL_RBMT;
		printf("Volume %u: %s, %llu blocks of 512 bytes\n", v->vd,
		    v->path, (unsigned long long)v->dev_pgs *
		    ADVFS_T64_PG_BLKS);
		va = advfs_t64_rec(t, true, &c, ADVFS_BSR_VD_ATTR, sizeof(*va),
		    NULL, &mc);
		if (va == NULL) {
			printf("  attributes      MISSING\n");
			ret = EX_BAD;
		} else {
			printf("  attributes      state %s, %u blocks, %u for "
			    "each bit, service class %u\n",
			    state_name(ADVFS_R32(va->state)),
			    ADVFS_R32(va->vdBlkCnt), ADVFS_R32(va->stgCluster),
			    ADVFS_R32(va->serviceClass));
		}
		for (k = 0; k < ADVFS_T64_RSVD_TAGS; k++) {
			if (!v4 && k == ADVFS_T64_CELL_BMT)
				continue;
			c.cell = k;
			if (advfs_t64_map(t, true, &c, &map) != ADVFS_E_OK)
				return fail("not enough memory");
			if (map.err != ADVFS_MAP_OK)
				ret = EX_BAD;
			/* The log and the filesets are on one volume */
			if (map.nrun > 0 || map.err != ADVFS_MAP_OK)
				print_map(!v4 && k == ADVFS_T64_CELL_RBMT ?
				    "BMT" : rsvd_name[k], &map);
			if (k == ADVFS_T64_CELL_SBM &&
			    print_free(db, v, &map) != 0)
				ret = EX_BAD;
			advfs_map_free(&map);
		}
	}
	return ret;
}

static void
print_set(const advfs_t64_set_t *s)
{
	const advfs_t64_t *t = s->t;
	const advfs_fileset_entry_t *fe = NULL;
	char nm[SET_NAME_BUF];
	advfs_tag_record_t rec;
	advfs_mcell_t mc;
	uint32_t num, used = 0;
	const uint32_t n = s->src.td_pages * ADVFS_TD_TAGS_PG;

	printf("Fileset \"%s\"\n", set_str(s, nm, sizeof(nm)));
	printf("  tag          %u\n", s->tag);
	if (s->cell.vd != 0)
		fe = advfs_t64_rec(t, false, &s->cell, ADVFS_BSR_BFS_ATTR,
		    sizeof(*fe), NULL, &mc);
	if (fe != NULL) {
		printf("  id           %x.%x.%u.%x\n",
		    ADVFS_R32((uint32_t)fe->bfSetId.domainId.tv_sec),
		    ADVFS_R32((uint32_t)fe->bfSetId.domainId.tv_usec),
		    ADVFS_R32(fe->bfSetId.dirTag.num),
		    ADVFS_R32(fe->bfSetId.dirTag.seq));
		printf("  state        %u\n", ADVFS_R16(fe->state));
		printf("  owner        %u:%u mode 0%o\n", ADVFS_R32(fe->uid),
		    ADVFS_R32(fe->gid), ADVFS_R32(fe->mode));
		printf("  clones       %u\n", ADVFS_R32(fe->numClones));
	} else {
		printf("  attributes   MISSING\n");
	}
	if (s->orig_tag != 0)
		printf("  clone of     fileset %u%s\n", s->orig_tag,
		    s->orig == NULL ? ", which is LOST" : "");
	if (s->frag_tag != 0)
		printf("  frag file    tag %u, %u pages%s\n", s->frag_tag,
		    s->frags.map.npages, s->has_frags ? "" : ", LOST");
	for (num = 0; num < n; num++) {
		if (s->src.op->tag(&s->src, num, &rec) == ADVFS_E_OK &&
		    (ADVFS_R16(rec.u.inuse.seqNo) & ADVFS_TD_IN_USE))
			used++;
	}
	printf("  tags         %u in use, room for %u\n", used, n);
	print_map("  tag directory", &s->tagdir);
}

int
t64_fileset(struct db *db)
{
	const advfs_t64_t *t = &db->t64;
	const advfs_t64_set_t *s;
	uint32_t i;
	int ret = t->nset == 0 ? EX_BAD : 0;

	for (i = 0; i < t->nset; i++) {
		s = &t->set[i];
		if (db->set != NULL && db->set != s)
			continue;
		print_set(s);
		if (s->cell.vd == 0 || s->tagdir.err != ADVFS_MAP_OK ||
		    (s->orig_tag != 0 && s->orig == NULL) ||
		    (s->frag_tag != 0 && !s->has_frags))
			ret = EX_BAD;
	}
	if (t->nset == 0)
		printf("No fileset\n");
	return ret;
}

/* ------------------------------------------------------------------ */
/* tag                                                                */
/* ------------------------------------------------------------------ */

/* The mcells that were printed */
struct cells {
	advfs_cell_ref_t *c;
	uint32_t	 n, alloc;
};

/* Print an mcell, but each only once.  False if it was, or not readable. */
static bool
print_cell(const struct db *db, struct cells *cs, const advfs_cell_ref_t *c,
    advfs_mcell_t *mc)
{
	advfs_cell_ref_t *p;
	uint32_t i;

	for (i = 0; i < cs->n; i++) {
		if (cs->c[i].vd == c->vd && cs->c[i].page == c->page &&
		    cs->c[i].cell == c->cell)
			return false;
	}
	if (cs->n == cs->alloc) {
		p = realloc(cs->c, (cs->alloc + 64U) * sizeof(*p));
		if (p == NULL) {
			(void)fail("not enough memory");
			return false;
		}
		cs->c = p;
		cs->alloc += 64U;
	}
	cs->c[cs->n++] = *c;
	printf("  Mcell %u.%u on volume %u\n", c->page, c->cell, c->vd);
	if (advfs_t64_cell(&db->t64, false, c, mc) != ADVFS_E_OK) {
		printf("    cannot be read\n");
		return false;
	}
	t64_mcell(mc);
	return true;
}

/* A file, or with own one of those that no user sees, like the frag file */
static int
tag_open(struct db *db, uint32_t num, advfs_file_t *f, bool *own)
{
	advfs_cell_ref_t c;
	advfs_tag_t tag;
	int rc;

	*own = false;
	rc = tag_file(db, num, f);
	if (rc == ADVFS_E_OK)
		return rc;
	*own = true;
	rc = advfs_t64_tag(&db->t64, &db->set->tagdir, db->src.td_pages, num,
	    &tag, &c);
	if (rc == ADVFS_E_OK)
		rc = advfs_t64_file(db->set, &c, f);
	if (rc == ADVFS_E_OK && (f->tag.num != num || f->tag.seq != tag.seq)) {
		advfs_file_close(f);
		rc = ADVFS_E_CORRUPT;
	}
	return rc;
}

int
t64_tag(struct db *db)
{
	const char *arg = db->argv[0];
	struct cells cs = { NULL, 0, 0 };
	advfs_tag_record_t rec;
	advfs_cell_ref_t c;
	const advfs_t64_xtnts_t *xr;
	advfs_mcell_t mc, xmc;
	advfs_file_t f;
	uint32_t num;
	uint16_t seq;
	int ret = 0;
	bool own;

	/* A bare number is a tag here */
	if (!advfs_parse_u32(arg, &num) && file_arg(db, arg, &num) != 0)
		return EX_BAD;
	if (db->src.op->tag(&db->src, num, &rec) != ADVFS_E_OK) {
		printf("Tag %u: not in the tag directory\n", num);
		ret = EX_BAD;
	} else {
		seq = ADVFS_R16(rec.u.inuse.seqNo);
		if (seq & ADVFS_TD_IN_USE)
			printf("Tag %u.%x: mcell %u.%u on volume %u\n", num,
			    seq, (unsigned)rec.u.inuse.bfMCId.page,
			    (unsigned)rec.u.inuse.bfMCId.cell,
			    ADVFS_R16(rec.u.inuse.vdIndex));
		else
			printf("Tag %u: not allocated, sequence %x\n", num,
			    seq);
		if (!(seq & ADVFS_TD_IN_USE))
			return 0;
	}
	if (tag_open(db, num, &f, &own) != ADVFS_E_OK)
		return fail("there is no mcell of tag %u", num);
	c = f.cell;
	while (print_cell(db, &cs, &c, &mc) && advfs_t64_next(&mc, &c))
		continue;
	/* The other extents have a chain of their own */
	xr = advfs_t64_rec(&db->t64, false, &f.cell, ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL, &xmc);
	if (xr != NULL && ADVFS_R32(xr->chainVdIndex) != 0) {
		printf("  Its other extents:\n");
		c.vd = ADVFS_R32(xr->chainVdIndex);
		c.page = xr->chainMCId.page;
		c.cell = xr->chainMCId.cell;
		while (print_cell(db, &cs, &c, &mc) && advfs_t64_next(&mc, &c))
			continue;
	}
	free(cs.c);
	print_attr(&f);
	if (!own && !print_props(db, &f))
		ret = EX_BAD;
	print_runs(db, &f);
	if (f.map.err != ADVFS_MAP_OK)
		ret = EX_BAD;
	advfs_file_close(&f);
	return ret;
}

/* ------------------------------------------------------------------ */
/* block                                                              */
/* ------------------------------------------------------------------ */

static int
show_bmt(struct db *db, uint32_t blk, const uint8_t *page)
{
	static const uint8_t zero[sizeof(advfs_mcell_t)];
	const bool rsvd = blk == MSFS_RESERVED_BLKS;
	advfs_bmt_page_t pg;
	uint32_t i;
	bool ok;

	memcpy(&pg, page, sizeof(pg));
	ok = advfs_t64_bmt_page_ok(&db->t64, &pg, pg.pageId);
	printf("  megaVersion   %u%s\n", (unsigned)pg.megaVersion,
	    ok ? "" : " [INVALID]");
	printf("  pageId        %u\n", (unsigned)pg.pageId);
	printf("  freeMcellCnt  %u\n", ADVFS_R32(pg.freeMcellCnt));
	printf("  nextfreeMCId  %u.%u\n", (unsigned)pg.nextfreeMCId.page,
	    (unsigned)pg.nextfreeMCId.cell);
	printf("  nextFreePg    %d\n", (int)ADVFS_R32(pg.nextFreePg));
	for (i = 0; i < ADVFS_BSPG_CELLS; i++) {
		const advfs_mcell_t *mc = &pg.bsMCA[i];

		if (mc->tag.num == 0 && mc->bfSetTag.num == 0 &&
		    memcmp(mc->bsMR0, zero, sizeof(mc->bsMR0)) == 0)
			continue;
		printf("  Cell %u%s%s%s:\n", i,
		    rsvd && i < ADVFS_T64_RSVD_TAGS ? "  [" : "",
		    rsvd && i < ADVFS_T64_RSVD_TAGS ? rsvd_name[i] : "",
		    rsvd && i < ADVFS_T64_RSVD_TAGS ? "]" : "");
		t64_mcell(mc);
	}
	return ok ? 0 : EX_BAD;
}

/* No entry goes over a border of 512 bytes */
static int
show_dir(struct db *db, uint32_t blk, const uint8_t *page)
{
	uint8_t buf[ADVFS_PGSZ];
	char nm[DIR_NAME_BUF];
	advfs_dirent_t de;
	advfs_dir_block_t tr;
	uint32_t start, end, off;
	uint16_t size;
	int kind, ret = 0;

	(void)db;
	(void)blk;
	memcpy(buf, page, sizeof(buf));
	for (start = 0; start < ADVFS_PGSZ; start += ADVFS_DIRBLKSIZ) {
		end = start + ADVFS_DIRBLKSIZ;
		if (end > ADVFS_DIR_USABLE_SZ)
			end = ADVFS_DIR_USABLE_SZ;
		for (off = start; off < end; off += de.size) {
			/* The last one has the trailer in its size */
			memcpy(&size, buf + off + 4, sizeof(size));
			if (ADVFS_R16(size) == ADVFS_PGSZ - off) {
				if (end - off < ADVFS_DIR_ENTRY_MIN)
					break;
				size = ADVFS_W16((uint16_t)(end - off));
				memcpy(buf + off + 4, &size, sizeof(size));
			}
			kind = advfs_dirent_decode(buf, off, &de);
			if (kind == -1 || de.size > end - off) {
				printf("  %4u: nothing readable up to %u\n",
				    off, end);
				ret = EX_BAD;
				break;
			}
			printf("  %4u: size %-5u ", off, de.size);
			if (kind == 0) {
				printf("free\n");
			} else if (kind != 1) {
				printf("tag %u DAMAGED\n", de.tag_num);
				ret = EX_BAD;
			} else {
				printf("tag %u.%x \"%s\"\n", de.tag.num,
				    de.tag.seq, advfs_name_str(de.name,
				    de.namelen, nm, sizeof(nm)));
			}
		}
	}
	memcpy(&tr, page + ADVFS_DIR_BLOCK_OFF, sizeof(tr));
	printf("  trailer: last entry %u, largest free %u, type %u\n",
	    ADVFS_R32(tr.lastEntry_offset), ADVFS_R32(tr.largestFreeSpace),
	    ADVFS_R32(tr.pageType));
	return ret;
}

static int
show_sbm(struct db *db, uint32_t blk, const uint8_t *page)
{
	const advfs_cell_ref_t c = { db->vd, 0, ADVFS_T64_CELL_SBM };
	const uint32_t blks = bit_blks(db);
	uint32_t b, at = 0, off = 0, from = 0;
	uint64_t first = 0;
	advfs_sbm_page_t pg;
	advfs_map_t map;
	bool set, prev = false;

	memcpy(&pg, page, sizeof(pg));
	if (advfs_t64_map(&db->t64, true, &c, &map) != ADVFS_E_OK)
		return fail("not enough memory");
	if (map_has(&map, db->vd, blk, &at, &off) && off == 0)
		first = (uint64_t)at * ADVFS_SBM_BITS;
	else
		printf("  this is no page of the storage bitmap, the numbers "
		    "are those of its first one\n");
	advfs_map_free(&map);
	printf("  sequence %u, xor %08x, a bit is for %u blocks\n",
	    ADVFS_R32(pg.lgSqNm), ADVFS_R32(pg.xor_val), blks);
	for (b = 0; b <= ADVFS_SBM_BITS; b++) {
		set = b < ADVFS_SBM_BITS &&
		    (ADVFS_R32(pg.map[b / 32U]) >> (b % 32U) & 1U);
		if (set && !prev)
			from = b;
		if (!set && prev)
			printf("  allocated %llu-%llu\n",
			    (unsigned long long)(first + from) * blks,
			    (unsigned long long)(first + b) * blks - 1U);
		prev = set;
	}
	return 0;
}

static int
show_super(struct db *db, uint32_t blk, const uint8_t *page)
{
	uint32_t magic;

	(void)db;
	(void)blk;
	memcpy(&magic, page + MSFS_MAGIC_OFFSET, sizeof(magic));
	printf("  magic %08x at %u%s\n", ADVFS_R32(magic), MSFS_MAGIC_OFFSET,
	    ADVFS_R32(magic) == MSFS_MAGIC ? "" : " WRONG");
	return ADVFS_R32(magic) == MSFS_MAGIC ? 0 : EX_BAD;
}

/* The head of a group of frags */
static int
show_frag(struct db *db, uint32_t blk, const uint8_t *page)
{
	advfs_t64_frag_hdr_t h;
	uint32_t i, n = 0, max;

	(void)db;
	(void)blk;
	memcpy(&h, page, sizeof(h));
	printf("  self          page %u\n", ADVFS_R32(h.self));
	printf("  fragType      %u KB\n", ADVFS_R32(h.fragType));
	printf("  freeFrags     %d\n", (int)ADVFS_R32((uint32_t)h.freeFrags));
	printf("  nextFreeGrp   %d\n", (int)ADVFS_R32(h.nextFreeGrp));
	printf("  setId         %x.%x.%u.%x\n",
	    ADVFS_R32((uint32_t)h.setId.domainId.tv_sec),
	    ADVFS_R32((uint32_t)h.setId.domainId.tv_usec),
	    ADVFS_R32(h.setId.dirTag.num), ADVFS_R32(h.setId.dirTag.seq));
	printf("  version       %u\n", ADVFS_R32(h.version));
	if (ADVFS_R32(h.version) == 0) {
		printf("  free list     from %u to %u\n",
		    ADVFS_R32(h.nextFreeFrag), ADVFS_R32(h.lastFreeFrag));
		return 0;
	}
	printf("  firstFrag     slot %u\n", ADVFS_R32(h.firstFrag));
	if (ADVFS_R32(h.fragType) == 0 ||
	    ADVFS_R32(h.fragType) > ADVFS_T64_FRAG_MAX)
		return ADVFS_R32(h.fragType) == 0 ? 0 : EX_BAD;
	printf("  free list    ");
	max = ADVFS_T64_FRAG_GRP_KB / ADVFS_R32(h.fragType);
	for (i = ADVFS_R16(h.freeList[0]); i != ADVFS_T64_FRAG_NULL &&
	    i < ADVFS_T64_FRAG_GRP_KB && n < max; n++) {
		printf(" %u", i);
		i = ADVFS_R16(h.freeList[i]);
	}
	printf("%s\n", i == ADVFS_T64_FRAG_NULL ? "" : " DAMAGED");
	return i == ADVFS_T64_FRAG_NULL ? 0 : EX_BAD;
}

/* A page of the index of a directory */
static int
show_index(struct db *db, uint32_t blk, const uint8_t *page)
{
	advfs_t64_idx_page_t pg;
	uint64_t i, n;

	(void)db;
	(void)blk;
	memcpy(&pg, page, sizeof(pg));
	n = ADVFS_R64(pg.count);
	printf("  %llu entries, left %d, right %d%s\n", (unsigned long long)n,
	    (int)ADVFS_R32((uint32_t)pg.left),
	    (int)ADVFS_R32((uint32_t)pg.right),
	    n > ADVFS_T64_IDX_NODES ? " DAMAGED" : "");
	for (i = 0; i < n && i < ADVFS_T64_IDX_NODES; i++)
		printf("  %4u: %016llx %llu\n", (unsigned)i,
		    (unsigned long long)ADVFS_R64(pg.e[i].key),
		    (unsigned long long)ADVFS_R64(pg.e[i].val));
	return n > ADVFS_T64_IDX_NODES ? EX_BAD : 0;
}

static const struct {
	const char	*name;
	int		(*fn)(struct db *db, uint32_t blk, const uint8_t *pg);
} views[] = {
	{ "bmt",	show_bmt },
	{ "tagdir",	show_tagdir },
	{ "dir",	show_dir },
	{ "sbm",	show_sbm },
	{ "log",	show_log },
	{ "super",	show_super },
	{ "frag",	show_frag },
	{ "index",	show_index },
};

int
t64_block(struct db *db)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_run_t run;
	advfs_map_t map;
	uint32_t blk;
	size_t i;

	if (!num_arg(db->argv[0], "block number", &blk))
		return EX_USE;
	if (db->argc != 1 && (db->argc != 3 ||
	    strcmp(db->argv[1], "as") != 0)) {
		(void)fail("block <n> [as <type>]");
		return EX_USE;
	}
	for (i = 0; db->argc == 3 && i < ARRAY_LEN(views); i++) {
		if (strcmp(db->argv[2], views[i].name) == 0)
			break;
	}
	if (db->argc == 3 && i == ARRAY_LEN(views)) {
		(void)fail("types: bmt, tagdir, dir, sbm, log, super, frag, "
		    "index");
		return EX_USE;
	}
	memset(&run, 0, sizeof(run));
	run.cnt = 1;
	run.blk = blk;
	run.vd = db->vd;
	memset(&map, 0, sizeof(map));
	map.run = &run;
	map.nrun = map.npages = 1;
	if (advfs_t64_page(&db->t64, &map, 0, page) != ADVFS_E_OK)
		return fail("volume %u: block %u cannot be read", db->vd, blk);
	printf("Block %u (byte offset 0x%llX), 16 blocks%s%s:\n", blk,
	    (unsigned long long)blk * ADVFS_BS_BLKSIZE,
	    db->argc == 3 ? " as " : "", db->argc == 3 ? db->argv[2] : "");
	if (db->argc == 3)
		return views[i].fn(db, blk, page);
	hex_dump(page);
	return 0;
}

/* ------------------------------------------------------------------ */
/* owner                                                              */
/* ------------------------------------------------------------------ */

struct owner {
	struct db	*db;
	uint32_t	 blk;
	uint32_t	 n;		/* bitfiles that have it */
	bool		 bad;
};

static const advfs_t64_set_t *
set_of(const advfs_t64_t *t, uint32_t tag)
{
	uint32_t i;

	for (i = 0; i < t->nset; i++) {
		if (t->set[i].tag == tag)
			return &t->set[i];
	}
	return NULL;
}

/* The files with something in the KB of the frag file, or for kb UINT32_MAX
 * the file num, with their paths */
static bool
owner_files(struct db *db, const advfs_t64_set_t *s, uint32_t kb, uint32_t num)
{
	const advfs_src_t was = db->src;
	const advfs_run_t *r;
	uint32_t i, k, n = 0;
	advfs_file_t f;
	uint8_t *hit;
	bool ok = true;

	db->src = s->src;
	hit = calloc(ntags(db) + 1U, 1);
	if (hit == NULL) {
		db->src = was;
		(void)fail("not enough memory");
		return false;
	}
	if (kb == UINT32_MAX && num < ntags(db)) {
		hit[num] = 1;
		n++;
	}
	for (i = 0; i < ntags(db) && kb != UINT32_MAX; i++) {
		if (!next_file(db, i, &f))
			continue;
		for (k = 0; k < f.map.nrun; k++) {
			r = &f.map.run[k];
			if (r->vd != 0 || !is_blk(r->blk) || kb < r->blk ||
			    kb - r->blk >= r->idx)
				continue;
			printf("    page %u of tag %u (%s)\n", r->page, i,
			    type_name(f.attr.mode));
			hit[i] = 1;
			n++;
		}
		advfs_file_close(&f);
	}
	/* The walk does not call back for the root directory itself */
	if (ntags(db) > ADVFS_TAG_ROOT && hit[ADVFS_TAG_ROOT])
		printf("  /\n");
	if (n > 0)
		ok = print_paths(db, hit);
	else if (kb != UINT32_MAX)
		printf("    no file has this part\n");
	free(hit);
	db->src = was;
	return ok;
}

static int
owner_bf(void *arg, const advfs_t64_bf_t *bf)
{
	static const char *const uses[] = {
		"the BMT or RBMT", "the storage bitmap", "a tag directory",
		"the log", "the boot blocks", "the frag file",
		"the index of a directory", "a directory", "a symlink", "a file"
	};
	struct owner *o = arg;
	struct db *db = o->db;
	const advfs_t64_set_t *s;
	char nm[SET_NAME_BUF];
	uint32_t page, off, kb = UINT32_MAX;

	if (!map_has(bf->map, db->vd, o->blk, &page, &off))
		return 0;
	o->n++;
	printf("  block %u of page %u of %s", off, page, uses[bf->use]);
	if (bf->num == 0) {
		printf(" of volume %u\n", bf->vd);
		return 0;
	}
	/* That of a fileset is the file num of the directory of filesets */
	s = set_of(&db->t64, bf->use == ADVFS_T64_USE_TAGS ? bf->num :
	    bf->set);
	printf(", tag %u", bf->num);
	if (s != NULL)
		printf(", fileset \"%s\"", set_str(s, nm, sizeof(nm)));
	else
		printf(", fileset %d", (int)bf->set);
	printf("%s%s\n", bf->dead ? ", being deleted" : "",
	    page >= bf->pages ? ", never written" : "");
	if (s == NULL || bf->dead || bf->use == ADVFS_T64_USE_TAGS ||
	    bf->use == ADVFS_T64_USE_INDEX)
		return 0;
	if (bf->use == ADVFS_T64_USE_FRAGS) {
		kb = page * (ADVFS_PGSZ / 1024U) + off / 2U;
		if (kb % ADVFS_T64_FRAG_GRP_KB == 0) {
			printf("    head of a group of frags\n");
			return 0;
		}
	}
	if (!owner_files(db, s, kb, bf->num))
		o->bad = true;
	return 0;
}

int
t64_owner(struct db *db)
{
	const advfs_volume_t *v = advfs_dom_vol(&db->dom, db->vd);
	const advfs_cell_ref_t c = { db->vd, 0, ADVFS_T64_CELL_SBM };
	struct owner o = { db, 0, 0, false };
	advfs_sbm_page_t pg;
	advfs_map_t map;
	uint32_t b;
	bool alloc;
	int rc;

	if (!num_arg(db->argv[0], "block number", &o.blk))
		return EX_USE;
	if (o.blk >= vol_blks(v))
		return fail("volume %u has %llu blocks", v->vd,
		    (unsigned long long)vol_blks(v));
	if (advfs_t64_map(&db->t64, true, &c, &map) != ADVFS_E_OK)
		return fail("not enough memory");
	b = o.blk / bit_blks(db);
	if (v->vd_blk_cnt == 0 && map.err == ADVFS_MAP_OK &&
	    b / ADVFS_SBM_BITS >= map.npages) {
		advfs_map_free(&map);
		return fail("volume %u has no block %u", v->vd, o.blk);
	}
	rc = advfs_t64_page(&db->t64, &map, b / ADVFS_SBM_BITS, &pg);
	advfs_map_free(&map);
	b %= ADVFS_SBM_BITS;
	alloc = rc == ADVFS_E_OK &&
	    (ADVFS_R32(pg.map[b / 32U]) >> (b % 32U) & 1U);
	printf("Volume %u block %u: %s\n", v->vd, o.blk, rc != ADVFS_E_OK ?
	    "the storage bitmap cannot be read" : alloc ? "allocated" :
	    "free");
	if (advfs_t64_bitfiles(&db->t64, owner_bf, &o) != 0)
		return fail("not enough memory");
	if (o.n == 0)
		printf("  no owner\n");
	return rc != ADVFS_E_OK || o.bad || o.n > 1 || (o.n == 1) != alloc ?
	    EX_BAD : 0;
}
