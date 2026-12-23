/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfsdb_advfs -- AdvFS filesystem debugger
 *
 * Commands:
 *   verify                 -- validate all on-disk structures
 *   domain                 -- show domain identity and attributes
 *   volumes                -- show volume membership and attributes
 *   block <n>              -- hex dump of block n (n * 8192 bytes)
 *   block <n> as bmt       -- hex dump decoded as BMT page
 *
 * Usage:
 *   advfsdb_advfs [--rw] <image> <command> [args...]
 *
 * All block numbers are in ADVFS_PGSZ (8192-byte) units.
 * Block n is at byte offset n * ADVFS_PGSZ on disk.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#include "advfs/ods.h"
#include "advfs/ods_validate.h"
#include "advfs/ods_endian.h"
#include "advfs/ods_dir.h"
#include "advfs/advfs_errno.h"
#include "advfs_bmt.h"
#include "advfs_extents.h"
#include "advfs_io_posix.h"

/* Block number to byte offset (all AdvFS block numbers are PGSZ units) */
#define BLK_OFF(blk)	((off_t)(blk) * (off_t)ADVFS_PGSZ)

/* ------------------------------------------------------------------ */
/* Context                                                             */
/* ------------------------------------------------------------------ */

typedef struct advfsdb_ctx {
	int		fd;
	int		rw;
	const char     *imgpath;
	advfs_io_ops_t	 io;		/* I/O ops backed by fd */
	/* lazily-loaded cached pages */
	uint8_t		 fakesb[ADVFS_PGSZ];
	advfs_bmt_page_t rbmt;
	bool		 fakesb_ok;
	bool		 rbmt_ok;
} advfsdb_ctx_t;

/* ------------------------------------------------------------------ */
/* I/O helpers                                                         */
/* ------------------------------------------------------------------ */

static int
read_blk(advfs_io_ops_t *io, uint32_t blk, void *buf, size_t sz)
{
	int rc = io->read(io->ctx, BLK_OFF(blk), buf, sz);
	if (rc != 0)
		fprintf(stderr, "advfsdb: I/O error at block %u\n", blk);
	return rc;
}

static int
load_fakesb(advfsdb_ctx_t *ctx)
{
	if (ctx->fakesb_ok)
		return 0;
	if (read_blk(&ctx->io, MSFS_FAKE_SB_BLK, ctx->fakesb,
	    sizeof(ctx->fakesb)) != 0)
		return -1;
	ctx->fakesb_ok = true;
	return 0;
}

static int
load_rbmt(advfsdb_ctx_t *ctx)
{
	uint64_t off;

	if (ctx->rbmt_ok)
		return 0;
	off = (uint64_t)MSFS_RESERVED_BLKS * (uint64_t)ADVFS_PGSZ;
	if (ctx->io.read(ctx->io.ctx, off,
	    &ctx->rbmt, sizeof(ctx->rbmt)) != ADVFS_E_OK)
		return -1;
	ctx->rbmt_ok = true;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Record body helper                                                  */
/* ------------------------------------------------------------------ */

/*
 * mc_rec_body -- find a record of type `want' in mc and return a
 * pointer to the record body (immediately past the 4-byte header).
 * Uses advfs_mcell_find_rec() from lib/advfs.  Returns NULL if the
 * record is not present or the record list is malformed.
 */
static const void *
mc_rec_body(const advfs_mcell_t *mc, uint8_t want)
{
	const advfs_mcell_rec_t *h = advfs_mcell_find_rec(mc, want);

	if (h == NULL)
		return NULL;
	return (const void *)(h + 1);
}

/* ------------------------------------------------------------------ */
/* scan_rbmt -- scan RBMT cells 0-6 for a named record type          */
/* ------------------------------------------------------------------ */

static const void *
scan_rbmt(advfsdb_ctx_t *ctx, uint8_t want, uint32_t *out_cell)
{
	uint32_t cell;

	for (cell = 0; cell < 7U; cell++) {
		const void *body = mc_rec_body(&ctx->rbmt.bsMCA[cell], want);
		if (body != NULL) {
			if (out_cell != NULL)
				*out_cell = cell;
			return body;
		}
	}
	return NULL;
}

static const char *
rbmt_cell_label(uint32_t cell)
{
	static const char * const labels[] = {
		"SBM (storage bitmap)",
		"BMT page 0",
		"RBMT self-map",
		"root tag directory",
		"transaction log",
		"default fileset BMT",
		"domain/volume attributes",
	};
	if (cell < 7U)
		return labels[cell];
	return NULL;
}

static const char *
vd_state_name(uint32_t state)
{
	switch (state) {
	case ADVFS_VD_VIRGIN:      return "VIRGIN";
	case ADVFS_VD_MOUNTED:     return "MOUNTED";
	case ADVFS_VD_DISMOUNTED:  return "DISMOUNTED";
	case ADVFS_VD_DMNT_INPROG: return "DMNT_INPROG";
	case ADVFS_VD_ZOMBIE:      return "ZOMBIE";
	default:                   return "?";
	}
}

/* ------------------------------------------------------------------ */
/* cmd_verify                                                          */
/* ------------------------------------------------------------------ */

static int
cmd_verify(advfsdb_ctx_t *ctx)
{
	const advfs_domain_root_t  *root;
	const advfs_vol_member_t   *member;
	const advfs_vol_attr_t     *va;
	const advfs_domain_attr_t  *da;
	const advfs_domain_mattr_t *dma;
	advfs_tdir_pg_t		    tdir;
	uint32_t		    magic_at_1372;
	uint32_t		    cell;
	int			    rc, errors = 0;

	/* ---- fake superblock ---- */
	if (load_fakesb(ctx) != 0) {
		fprintf(stdout, "[ERR] fake_sb: cannot read block %u\n",
		    MSFS_FAKE_SB_BLK);
		return 1;
	}

	memcpy(&magic_at_1372, &ctx->fakesb[MSFS_MAGIC_OFFSET], 4);
	if (magic_at_1372 != MSFS_MAGIC) {
		fprintf(stdout,
		    "[ERR] fake_sb: MSFS_MAGIC at +%u:"
		    " got 0x%08X want 0x%08X\n",
		    MSFS_MAGIC_OFFSET, magic_at_1372, MSFS_MAGIC);
		errors++;
	} else {
		fprintf(stdout, "[OK]  fake_sb: MSFS_MAGIC at +%u\n",
		    MSFS_MAGIC_OFFSET);
	}

	root = (const advfs_domain_root_t *)(const void *)
	    &ctx->fakesb[ADVFS_DOMAIN_ROOT_OFF];
	rc = advfs_domain_root_validate(root);
	if (rc == ADVFS_E_OK) {
		fprintf(stdout,
		    "[OK]  domain_root: magic=0x%08X version=%u crc32c=ok\n",
		    root->magic, root->ods_version);
	} else if (rc == ADVFS_E_LEGACY_IMAGE) {
		fprintf(stdout,
		    "[OK]  domain_root: legacy image (zero at +0),"
		    " using BMT discovery\n");
	} else {
		fprintf(stdout,
		    "[ERR] domain_root: validate failed (code %d)\n", rc);
		errors++;
	}

	member = (const advfs_vol_member_t *)(const void *)
	    &ctx->fakesb[ADVFS_VOL_MEMBER_TBL_OFF];
	rc = advfs_vol_member_validate(member, 0);
	if (rc == ADVFS_E_OK) {
		fprintf(stdout,
		    "[OK]  vol_member[0]: vdIndex=%u state=%s(%u)"
		    " vdBlkCnt=%u stgCluster=%u\n",
		    member->vdIndex,
		    vd_state_name(member->state), member->state,
		    member->vdBlkCnt, member->stgCluster);
	} else {
		fprintf(stdout,
		    "[ERR] vol_member[0]: validate failed (code %d)\n", rc);
		errors++;
	}

	/* ---- RBMT ---- */
	if (load_rbmt(ctx) != 0) {
		fprintf(stdout, "[ERR] RBMT: cannot read block %u\n",
		    MSFS_RESERVED_BLKS);
		return 1;
	}

	rc = advfs_bmt_page_validate(&ctx->rbmt);
	if (rc == ADVFS_E_OK) {
		fprintf(stdout,
		    "[OK]  RBMT page 0: megaVersion=%u freeMcellCnt=%u\n",
		    ctx->rbmt.megaVersion, ctx->rbmt.freeMcellCnt);
	} else {
		fprintf(stdout,
		    "[ERR] RBMT page 0: validate failed (code %d)\n", rc);
		errors++;
	}

	/* BSR_VD_ATTR */
	va = (const advfs_vol_attr_t *)(const void *)
	    scan_rbmt(ctx, ADVFS_BSR_VD_ATTR, &cell);
	if (va != NULL) {
		rc = advfs_vol_attr_validate(va, 0);
		if (rc == ADVFS_E_OK) {
			fprintf(stdout,
			    "[OK]  BSR_VD_ATTR (cell %u):"
			    " vdIndex=%u state=%s(%u) vdBlkCnt=%u\n",
			    cell, va->vdIndex,
			    vd_state_name(va->state), va->state,
			    va->vdBlkCnt);
		} else {
			fprintf(stdout,
			    "[ERR] BSR_VD_ATTR: validate failed (code %d)\n",
			    rc);
			errors++;
		}
	} else {
		fprintf(stdout,
		    "[ERR] BSR_VD_ATTR: not found in RBMT cells 0-6\n");
		errors++;
	}

	/* BSR_DMN_ATTR */
	da = (const advfs_domain_attr_t *)(const void *)
	    scan_rbmt(ctx, ADVFS_BSR_DMN_ATTR, &cell);
	if (da != NULL) {
		fprintf(stdout,
		    "[OK]  BSR_DMN_ATTR (cell %u):"
		    " bfDomainId={%d,%d} maxVds=%u\n",
		    cell,
		    da->bfDomainId.tv_sec, da->bfDomainId.tv_usec,
		    da->maxVds);
	} else {
		fprintf(stdout,
		    "[ERR] BSR_DMN_ATTR: not found in RBMT cells 0-6\n");
		errors++;
	}

	/* BSR_DMN_MATTR */
	dma = (const advfs_domain_mattr_t *)(const void *)
	    scan_rbmt(ctx, ADVFS_BSR_DMN_MATTR, &cell);
	if (dma != NULL) {
		fprintf(stdout,
		    "[OK]  BSR_DMN_MATTR (cell %u):"
		    " seqNum=%u vdCnt=%u recoveryFailed=%u\n",
		    cell, dma->seqNum, dma->vdCnt, dma->recoveryFailed);
	} else {
		fprintf(stdout,
		    "[ERR] BSR_DMN_MATTR: not found in RBMT cells 0-6\n");
		errors++;
	}

	/* ---- tagdir via RBMT cell 2 ---- */
	{
		uint32_t         tag_blk = 0;
		advfs_bmt_page_t pg_buf;

		if (advfs_extent_resolve(&ctx->io, MSFS_RESERVED_BLKS,
		    0, 2, &pg_buf, 0, &tag_blk) != ADVFS_E_OK) {
			fprintf(stdout,
			    "[ERR] tagdir: no extents in RBMT cell 2\n");
			errors++;
		} else if (ctx->io.read(ctx->io.ctx,
		    (uint64_t)tag_blk * (uint64_t)ADVFS_PGSZ,
		    &tdir, sizeof(tdir)) != ADVFS_E_OK) {
			fprintf(stdout,
			    "[ERR] tagdir: cannot read block %u\n", tag_blk);
			errors++;
		} else {
			rc = advfs_tdir_pg_hdr_validate(&tdir.tpPgHdr);
			if (rc == ADVFS_E_OK) {
				fprintf(stdout,
				    "[OK]  tagdir page 0 (block %u):"
				    " nextFreeMap=%u numAllocTMaps=%u\n",
				    tag_blk,
				    tdir.tpPgHdr.nextFreeMap,
				    tdir.tpPgHdr.numAllocTMaps);
			} else {
				fprintf(stdout,
				    "[ERR] tagdir page 0: validate failed"
				    " (code %d)\n", rc);
				errors++;
			}

			if (tdir.tpPgHdr.numAllocTMaps >= 1) {
				rc = advfs_tag_record_validate(
				    &tdir.tMapA[1]);
				if (rc == ADVFS_E_OK) {
					fprintf(stdout,
					    "[OK]  tagdir slot 1:"
					    " seqNo=0x%04X vdIndex=%u\n",
					    tdir.tMapA[1].u.inuse.seqNo,
					    tdir.tMapA[1].u.inuse.vdIndex);
				} else {
					fprintf(stdout,
					    "[ERR] tagdir slot 1:"
					    " validate failed (code %d)\n",
					    rc);
					errors++;
				}
			}
		}
	}

	/* ---- default fileset via RBMT cell 4 (BMT) ---- */
	{
		uint32_t          bmt_blk_v = 0;
		advfs_bmt_page_t  bmt_pg;
		advfs_bmt_page_t  pg_buf;

		if (advfs_extent_resolve(&ctx->io, MSFS_RESERVED_BLKS,
		    0, 4, &pg_buf, 0, &bmt_blk_v) != ADVFS_E_OK) {
			fprintf(stdout,
			    "[ERR] BMT: no extents in RBMT cell 4\n");
			errors++;
		} else if (advfs_bmt_read_page(&ctx->io, bmt_blk_v,
		    &bmt_pg) != ADVFS_E_OK) {
			fprintf(stdout,
			    "[ERR] BMT page 0: cannot read block %u\n",
			    bmt_blk_v);
			errors++;
		} else {
			const advfs_fileset_entry_t *fs =
			    (const advfs_fileset_entry_t *)(const void *)
			    mc_rec_body(&bmt_pg.bsMCA[0],
			    ADVFS_BSR_BFS_ATTR);
			if (fs == NULL) {
				fprintf(stdout,
				    "[ERR] BMT cell 0: BSR_BFS_ATTR"
				    " not found\n");
				errors++;
			} else {
				rc = advfs_fileset_entry_validate(fs);
				if (rc == ADVFS_E_OK) {
					fprintf(stdout,
					    "[OK]  BSR_BFS_ATTR:"
					    " state=%u name=\"%.*s\""
					    " cloneId=%u\n",
					    fs->state,
					    ADVFS_BFS_NAME_SZ - 1,
					    fs->setName,
					    fs->cloneId);
				} else {
					fprintf(stdout,
					    "[ERR] BSR_BFS_ATTR:"
					    " validate failed (code %d)\n",
					    rc);
					errors++;
				}
			}
		}
	}

	if (errors == 0) {
		fprintf(stdout, "verify: OK\n");
		return 0;
	}
	fprintf(stdout, "verify: FAILED (%d error(s))\n", errors);
	return 1;
}

/* ------------------------------------------------------------------ */
/* cmd_domain                                                          */
/* ------------------------------------------------------------------ */

static int
cmd_domain(advfsdb_ctx_t *ctx)
{
	const advfs_domain_root_t  *root;
	const advfs_domain_attr_t  *da;
	const advfs_domain_mattr_t *dma;
	uint32_t		    da_cell = 0, dma_cell = 0;

	if (load_fakesb(ctx) != 0 || load_rbmt(ctx) != 0)
		return 1;

	/* Domain root (fake superblock offset 0) */
	root = (const advfs_domain_root_t *)(const void *)
	    &ctx->fakesb[ADVFS_DOMAIN_ROOT_OFF];

	fprintf(stdout, "Domain\n");
	if (root->magic == 0U) {
		fprintf(stdout,
		    "  (legacy image: domain_root not present)\n");
	} else {
		fprintf(stdout, "  magic        0x%08X (MSFS_MAGIC)\n",
		    root->magic);
		fprintf(stdout, "  ods_version  %u\n", root->ods_version);
		fprintf(stdout, "  domain_id    {tv_sec=%d, tv_usec=%d}\n",
		    root->domain_id.tv_sec, root->domain_id.tv_usec);
		fprintf(stdout, "  rbmt_blk     %u"
		    " (block %u = first RBMT page)\n",
		    root->rbmt_blk, root->rbmt_blk);
		fprintf(stdout, "  vd_count     %u\n", root->vd_count);
	}
	fprintf(stdout, "\n");

	/* Domain attributes from RBMT */
	da = (const advfs_domain_attr_t *)(const void *)
	    scan_rbmt(ctx, ADVFS_BSR_DMN_ATTR, &da_cell);
	if (da != NULL) {
		fprintf(stdout,
		    "Domain attributes (BSR_DMN_ATTR, cell %u vd=1)\n",
		    da_cell);
		fprintf(stdout, "  bfDomainId   {tv_sec=%d, tv_usec=%d}\n",
		    da->bfDomainId.tv_sec, da->bfDomainId.tv_usec);
		fprintf(stdout, "  maxVds       %u\n", da->maxVds);
		fprintf(stdout,
		    "  bfSetDirTag  {num=%u, seq=0x%08X}\n",
		    da->bfSetDirTag.num, da->bfSetDirTag.seq);
	} else {
		fprintf(stdout, "Domain attributes: NOT FOUND in RBMT\n");
	}
	fprintf(stdout, "\n");

	/* Domain mutable attributes from RBMT */
	dma = (const advfs_domain_mattr_t *)(const void *)
	    scan_rbmt(ctx, ADVFS_BSR_DMN_MATTR, &dma_cell);
	if (dma != NULL) {
		fprintf(stdout,
		    "Domain mutable attributes (BSR_DMN_MATTR,"
		    " cell %u vd=1)\n", dma_cell);
		fprintf(stdout, "  seqNum        %u\n", dma->seqNum);
		fprintf(stdout, "  vdCnt         %u\n", dma->vdCnt);
		fprintf(stdout, "  uid/gid/mode  %u/%u/0%04o\n",
		    dma->uid, dma->gid, dma->mode);
		fprintf(stdout, "  recoveryFailed %u%s\n",
		    dma->recoveryFailed,
		    dma->recoveryFailed ? " (DIRTY)" : " (clean)");
		fprintf(stdout,
		    "  bfSetDirTag   {num=%u, seq=0x%08X}\n",
		    dma->bfSetDirTag.num, dma->bfSetDirTag.seq);
		fprintf(stdout,
		    "  ftxLogTag     {num=%u, seq=0x%08X}\n",
		    dma->ftxLogTag.num, dma->ftxLogTag.seq);
		fprintf(stdout, "  ftxLogPgs     %u\n", dma->ftxLogPgs);
	} else {
		fprintf(stdout,
		    "Domain mutable attributes: NOT FOUND in RBMT\n");
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* cmd_volumes                                                         */
/* ------------------------------------------------------------------ */

static int
cmd_volumes(advfsdb_ctx_t *ctx)
{
	const advfs_domain_root_t *root;
	const advfs_vol_member_t  *member;
	const advfs_vol_attr_t    *va;
	uint32_t		   i, vd_count;
	uint32_t		   va_cell = 0;

	if (load_fakesb(ctx) != 0 || load_rbmt(ctx) != 0)
		return 1;

	root = (const advfs_domain_root_t *)(const void *)
	    &ctx->fakesb[ADVFS_DOMAIN_ROOT_OFF];
	vd_count = (root->magic == MSFS_MAGIC) ? root->vd_count : 1U;

	fprintf(stdout, "Volume membership table"
	    " (fake superblock block %u):\n", MSFS_FAKE_SB_BLK);

	for (i = 0; i < vd_count && i < (uint32_t)ADVFS_MAX_VDI; i++) {
		member = (const advfs_vol_member_t *)(const void *)
		    &ctx->fakesb[ADVFS_VOL_MEMBER_TBL_OFF +
		    i * sizeof(advfs_vol_member_t)];
		fprintf(stdout, "\nVolume %u:\n", i + 1U);
		fprintf(stdout, "  vdIndex      %u\n", member->vdIndex);
		fprintf(stdout, "  state        %u", member->state);
		switch (member->state) {
		case ADVFS_VD_VIRGIN:
			fprintf(stdout, " (VIRGIN)\n");
			break;
		case ADVFS_VD_MOUNTED:
			fprintf(stdout, " (MOUNTED)\n");
			break;
		case ADVFS_VD_DISMOUNTED:
			fprintf(stdout, " (DISMOUNTED)\n");
			break;
		case ADVFS_VD_DMNT_INPROG:
			fprintf(stdout, " (DMNT_INPROG)\n");
			break;
		case ADVFS_VD_ZOMBIE:
			fprintf(stdout, " (ZOMBIE)\n");
			break;
		default:
			fprintf(stdout, "\n");
			break;
		}
		fprintf(stdout, "  vdBlkCnt     %u (512-byte blocks)\n",
		    member->vdBlkCnt);
		fprintf(stdout, "  stgCluster   %u\n", member->stgCluster);
		fprintf(stdout, "  vdMntId      {tv_sec=%d, tv_usec=%d}\n",
		    member->vdMntId.tv_sec, member->vdMntId.tv_usec);
	}
	fprintf(stdout, "\n");

	/* Volume attributes from RBMT */
	va = (const advfs_vol_attr_t *)(const void *)
	    scan_rbmt(ctx, ADVFS_BSR_VD_ATTR, &va_cell);
	if (va != NULL) {
		fprintf(stdout,
		    "Volume attributes (BSR_VD_ATTR, RBMT cell %u):\n",
		    va_cell);
		fprintf(stdout, "  vdIndex      %u\n", va->vdIndex);
		fprintf(stdout, "  state        %s(%u)\n",
		    vd_state_name(va->state), va->state);
		fprintf(stdout, "  vdBlkCnt     %u\n", va->vdBlkCnt);
		fprintf(stdout, "  stgCluster   %u\n", va->stgCluster);
		fprintf(stdout, "  maxPgSz      %u\n", va->maxPgSz);
		fprintf(stdout, "  bmtXtntPgs   %u\n", va->bmtXtntPgs);
		fprintf(stdout, "  serviceClass %u\n", va->serviceClass);
	} else {
		fprintf(stdout,
		    "Volume attributes: BSR_VD_ATTR not found in RBMT\n");
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/* cmd_block -- hex dump of block n                                   */
/* ------------------------------------------------------------------ */

static int
cmd_block(advfsdb_ctx_t *ctx, uint32_t blk)
{
	uint8_t  page[ADVFS_PGSZ];
	size_t   i, j;

	if (read_blk(&ctx->io, blk, page, sizeof(page)) != 0)
		return 1;

	fprintf(stdout, "Block %u (byte offset 0x%llX):\n",
	    blk, (unsigned long long)BLK_OFF(blk));

	for (i = 0; i < ADVFS_PGSZ; i += 16) {
		fprintf(stdout, "  %04zX  ", i);
		for (j = 0; j < 16; j++) {
			if (j == 8)
				fprintf(stdout, " ");
			fprintf(stdout, "%02X ", page[i + j]);
		}
		fprintf(stdout, " |");
		for (j = 0; j < 16; j++) {
			unsigned char c = page[i + j];
			fprintf(stdout, "%c",
			    (c >= 0x20 && c < 0x7F) ? (char)c : '.');
		}
		fprintf(stdout, "|\n");
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* cmd_block_as_bmt -- parse block as BMT page                        */
/* ------------------------------------------------------------------ */

static const char *
rec_type_name(uint8_t t)
{
	switch (t) {
	case ADVFS_BSR_NIL:       return "NIL";
	case ADVFS_BSR_XTNTS:     return "XTNTS";
	case ADVFS_BSR_ATTR:      return "ATTR";
	case ADVFS_BSR_VD_ATTR:   return "VD_ATTR";
	case ADVFS_BSR_DMN_ATTR:  return "DMN_ATTR";
	case ADVFS_BSR_XTRA_XTNTS: return "XTRA_XTNTS";
	case ADVFS_BSR_BFS_ATTR:  return "BFS_ATTR";
	case ADVFS_BSR_DMN_MATTR: return "DMN_MATTR";
	case ADVFS_BMTR_FS_STAT:  return "BMTR_FS_STAT";
	default:                  return "?";
	}
}

/*
 * print_xtnt_cb -- advfs_extent_cb_t callback that prints one extent entry.
 * arg is a pointer to a uint32_t index counter.
 */
static int
print_xtnt_cb(uint32_t fob, uint32_t vdblk, uint32_t len, void *arg)
{
	uint32_t *ip = (uint32_t *)arg;

	fprintf(stdout,
	    "      extent[%u]: fob=%u vdBlk=%u len=%u\n",
	    (*ip)++, fob, vdblk, len);
	return ADVFS_E_OK;
}

static int
cmd_block_as_bmt(advfsdb_ctx_t *ctx, uint32_t blk)
{
	advfs_bmt_page_t  pg;
	advfs_bmt_page_t  ext_buf;	/* scratch for advfs_extent_walk */
	uint32_t	  cell;
	int		  rc;

	if (ctx->io.read(ctx->io.ctx, BLK_OFF(blk), &pg,
	    sizeof(pg)) != ADVFS_E_OK)
		return 1;

	fprintf(stdout,
	    "Block %u as BMT page (byte offset 0x%llX):\n",
	    blk, (unsigned long long)BLK_OFF(blk));

	rc = advfs_bmt_page_validate(&pg);
	fprintf(stdout, "  megaVersion   %u%s\n", pg.megaVersion,
	    rc == ADVFS_E_OK ? "" : " [INVALID]");
	fprintf(stdout, "  pageId        %u\n", pg.pageId);
	fprintf(stdout, "  freeMcellCnt  %u\n", pg.freeMcellCnt);
	fprintf(stdout, "  nextFreePg    %u\n", pg.nextFreePg);
	fprintf(stdout, "\n");

	for (cell = 0; cell < ADVFS_BSPG_CELLS; cell++) {
		const advfs_mcell_t   *mc  = &pg.bsMCA[cell];
		const uint8_t         *p   = mc->bsMR0;
		const uint8_t         *end = mc->bsMR0 + ADVFS_BSC_R_SZ;
		advfs_mcell_rec_t      hdr;
		bool		       has_rec = false;
		const char	      *label;

		/* Peek at first record to skip empty cells */
		memcpy(&hdr, p, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL &&
		    mc->tag.num == 0 && mc->bfSetTag.num == 0)
			continue;

		/* System label for RBMT reserved cells (block 32, cells 0-6) */
		label = (blk == MSFS_RESERVED_BLKS)
		    ? rbmt_cell_label(cell) : NULL;

		if (label != NULL)
			fprintf(stdout, "  Cell %u  [%s]:\n", cell, label);
		else
			fprintf(stdout, "  Cell %u:\n", cell);

		fprintf(stdout, "    tag        {num=%u seq=0x%08X}\n",
		    mc->tag.num, mc->tag.seq);
		fprintf(stdout, "    bfSetTag   {num=%u seq=0x%08X}\n",
		    mc->bfSetTag.num, mc->bfSetTag.seq);
		fprintf(stdout,
		    "    nextMCId   {page=%u cell=%u} nextVdIndex=%u\n",
		    mc->nextMCId.page, mc->nextMCId.cell,
		    mc->nextVdIndex);

		while (p + sizeof(hdr) <= end) {
			memcpy(&hdr, p, sizeof(hdr));
			if (hdr.type == ADVFS_BSR_NIL)
				break;
			if (hdr.bCnt < (uint16_t)sizeof(hdr))
				break;

			fprintf(stdout,
			    "    record: type=%-12s (%u) bCnt=%u\n",
			    rec_type_name(hdr.type), hdr.type, hdr.bCnt);

			/* Decode XTNTS record: print the extent map */
			if (hdr.type == ADVFS_BSR_XTNTS) {
				const advfs_extent_rec_t *xr;
				uint32_t pxi = 0;

				xr = (const advfs_extent_rec_t *)
				    (const void *)(p + sizeof(hdr));
				fprintf(stdout,
				    "      xCnt=%u mcellCnt=%u"
				    " blksPerPage=%u\n",
				    xr->firstXtnt.xCnt,
				    xr->firstXtnt.mcellCnt,
				    xr->blksPerPage);
				(void)advfs_extent_walk(&ctx->io, blk, 0,
				    cell, &ext_buf, print_xtnt_cb, &pxi);
			} else if (hdr.type == ADVFS_BMTR_FS_STAT) {
				const advfs_fs_stat_t *st;
				st = (const advfs_fs_stat_t *)(const void *)
				    (p + sizeof(hdr));
				fprintf(stdout,
				    "      mode=0%o uid=%u gid=%u"
				    " size=%lld nlink=%u\n",
				    st->advfs_st_mode,
				    st->advfs_st_uid, st->advfs_st_gid,
				    (long long)st->advfs_st_size,
				    st->advfs_st_nlink);
			}

			has_rec = true;
			p += ((size_t)hdr.bCnt + 3U) & ~3U;
		}
		if (!has_rec)
			fprintf(stdout, "    (no records)\n");
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Navigation helpers                                                  */
/* ------------------------------------------------------------------ */

/*
 * get_tagdir_blk -- get the first block of the tag directory.
 * Navigates via RBMT cell 2 (BFM_BFSDIR) BSR_XTNTS.
 */
static int
get_tagdir_blk(advfsdb_ctx_t *ctx, uint32_t *out_blk)
{
	advfs_bmt_page_t pg_buf;

	if (advfs_extent_resolve(&ctx->io, MSFS_RESERVED_BLKS,
	    0, 2, &pg_buf, 0, out_blk) != ADVFS_E_OK) {
		fprintf(stderr,
		    "advfsdb: no extents in RBMT cell 2 (tagdir)\n");
		return -1;
	}
	return 0;
}

/*
 * get_bmt_blk -- get the first block of the BMT.
 * Navigates via RBMT cell 4 (BFM_BMT) BSR_XTNTS.
 */
static int
get_bmt_blk(advfsdb_ctx_t *ctx, uint32_t *out_blk)
{
	advfs_bmt_page_t pg_buf;

	if (advfs_extent_resolve(&ctx->io, MSFS_RESERVED_BLKS,
	    0, 4, &pg_buf, 0, out_blk) != ADVFS_E_OK) {
		fprintf(stderr,
		    "advfsdb: no extents in RBMT cell 4 (BMT)\n");
		return -1;
	}
	return 0;
}

/*
 * lookup_tag_slot -- read the tag record for tag_num from the tagdir.
 *
 * Returns:
 *   0  success, slot is in-use; fills out_seqNo, out_vdIndex, out_mcid
 *   1  slot is not in-use (tag not allocated)
 *  -1  error (bad tag_num, I/O failure)
 */
static int
lookup_tag_slot(advfsdb_ctx_t *ctx, uint32_t tag_num,
    uint32_t tagdir_blk, uint16_t *out_seqNo,
    uint16_t *out_vdIndex, advfs_mcell_id_t *out_mcid)
{
	uint32_t       page, slot;
	advfs_tdir_pg_t tdir;

	if (tag_num == 0) {
		fprintf(stderr, "advfsdb: tag 0 is not a valid tag number\n");
		return -1;
	}
	page = tag_num / ADVFS_TD_TAGS_PG;
	slot = tag_num % ADVFS_TD_TAGS_PG;

	if (slot == 0) {
		/*
		 * tag_num is a multiple of ADVFS_TD_TAGS_PG; slot 0 of
		 * any page is the anchor, not a real tag record.
		 */
		fprintf(stderr,
		    "advfsdb: tag %u maps to anchor slot (invalid)\n",
		    tag_num);
		return -1;
	}

	if (read_blk(&ctx->io, tagdir_blk + page, &tdir,
	    sizeof(tdir)) != 0)
		return -1;

	if ((tdir.tMapA[slot].u.inuse.seqNo & ADVFS_TD_IN_USE) == 0)
		return 1;   /* not in-use */

	*out_seqNo   = tdir.tMapA[slot].u.inuse.seqNo;
	*out_vdIndex = tdir.tMapA[slot].u.inuse.vdIndex;
	*out_mcid    = tdir.tMapA[slot].u.inuse.bfMCId;
	return 0;
}

/* ------------------------------------------------------------------ */
/* print_mcell_recs -- dump records in one mcell                      */
/* ------------------------------------------------------------------ */

static void
print_mcell_recs(const advfs_mcell_t *mc,
    advfs_io_ops_t *io, uint32_t bmt_blk, uint32_t pg, uint32_t cell)
{
	const uint8_t    *p   = mc->bsMR0;
	const uint8_t    *end = mc->bsMR0 + ADVFS_BSC_R_SZ;
	advfs_mcell_rec_t hdr;
	advfs_bmt_page_t  ext_buf;	/* scratch for advfs_extent_walk */
	bool              any = false;

	while (p + sizeof(hdr) <= end) {
		memcpy(&hdr, p, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL)
			break;
		if (hdr.bCnt < (uint16_t)sizeof(hdr))
			break;

		fprintf(stdout, "    rec: type=%-12s (%2u) bCnt=%u\n",
		    rec_type_name(hdr.type), hdr.type, hdr.bCnt);

		if (hdr.type == ADVFS_BSR_XTNTS) {
			const advfs_extent_rec_t *xr;
			uint32_t pxi = 0;

			xr = (const advfs_extent_rec_t *)(const void *)
			    (p + sizeof(hdr));
			fprintf(stdout,
			    "      xCnt=%u blksPerPage=%u\n",
			    xr->firstXtnt.xCnt, xr->blksPerPage);
			(void)advfs_extent_walk(io, bmt_blk, pg, cell,
			    &ext_buf, print_xtnt_cb, &pxi);
		} else if (hdr.type == ADVFS_BSR_BFS_ATTR) {
			const advfs_fileset_entry_t *fs;
			fs = (const advfs_fileset_entry_t *)(const void *)
			    (p + sizeof(hdr));
			fprintf(stdout,
			    "      state=%u name=\"%.*s\" cloneId=%u\n",
			    fs->state, ADVFS_BFS_NAME_SZ - 1,
			    fs->setName, fs->cloneId);
		} else if (hdr.type == ADVFS_BMTR_FS_STAT) {
			const advfs_fs_stat_t *st;
			st = (const advfs_fs_stat_t *)(const void *)
			    (p + sizeof(hdr));
			fprintf(stdout,
			    "      mode=0%o uid=%u gid=%u size=%lld nlink=%u\n",
			    ADVFS_R32(st->advfs_st_mode),
			    ADVFS_R32(st->advfs_st_uid),
			    ADVFS_R32(st->advfs_st_gid),
			    (long long)ADVFS_R64(st->advfs_st_size),
			    ADVFS_R32(st->advfs_st_nlink));
		}

		any = true;
		p += ((size_t)hdr.bCnt + 3U) & ~3U;
	}
	if (!any)
		fprintf(stdout, "    (no records)\n");
}

/* ------------------------------------------------------------------ */
/* cmd_tag -- show tag record + mcell chain                           */
/* ------------------------------------------------------------------ */

/* Context passed through advfs_bmt_walk_chain to tag_chain_cb. */
struct tag_chain_arg {
	advfs_io_ops_t *io;
	uint32_t        bmt_blk;
};

/*
 * tag_chain_cb -- advfs_bmt_walk_chain callback for cmd_tag.
 * Prints the tag, bfSetTag, nextMCId, and records for each mcell.
 */
static int
tag_chain_cb(const advfs_mcell_t *mc,
    uint32_t pg, uint32_t cell, void *arg)
{
	struct tag_chain_arg *tca = (struct tag_chain_arg *)arg;

	fprintf(stdout,
	    "  Cell {pg=%u cell=%u}:\n", pg, cell);
	fprintf(stdout,
	    "    tag       {num=%u seq=0x%08X}\n",
	    mc->tag.num, mc->tag.seq);
	fprintf(stdout,
	    "    bfSetTag  {num=%u seq=0x%08X}\n",
	    mc->bfSetTag.num, mc->bfSetTag.seq);
	fprintf(stdout,
	    "    nextMCId  {page=%u cell=%u} nextVdIndex=%u\n",
	    mc->nextMCId.page, mc->nextMCId.cell,
	    mc->nextVdIndex);
	print_mcell_recs(mc, tca->io, tca->bmt_blk, pg, cell);
	return ADVFS_E_OK;
}

static int
cmd_tag(advfsdb_ctx_t *ctx, uint32_t tag_num)
{
	uint32_t         tagdir_blk, bmt_blk;
	uint16_t         seqNo, vdIndex;
	advfs_mcell_id_t mcid;
	int              rc;

	if (load_rbmt(ctx) != 0)
		return 1;
	if (get_tagdir_blk(ctx, &tagdir_blk) != 0)
		return 1;
	if (get_bmt_blk(ctx, &bmt_blk) != 0)
		return 1;

	rc = lookup_tag_slot(ctx, tag_num, tagdir_blk,
	    &seqNo, &vdIndex, &mcid);
	if (rc < 0)
		return 1;
	if (rc == 1) {
		fprintf(stdout, "Tag %u: not allocated\n", tag_num);
		return 0;
	}

	fprintf(stdout, "Tag %u:\n", tag_num);
	fprintf(stdout, "  seqNo    0x%04X%s\n", seqNo,
	    (seqNo & ADVFS_TD_IN_USE) ? " (IN_USE)" : "");
	fprintf(stdout, "  vdIndex  %u\n", vdIndex);
	fprintf(stdout, "  bfMCId   {page=%u cell=%u}\n",
	    mcid.page, mcid.cell);
	fprintf(stdout, "\n");

	/* Walk the mcell chain via lib */
	fprintf(stdout, "Mcell chain (BMT first block %u):\n", bmt_blk);
	{
		struct tag_chain_arg tca;

		tca.io      = &ctx->io;
		tca.bmt_blk = bmt_blk;
		advfs_bmt_page_t walk_pg_buf;
		rc = advfs_bmt_walk_chain(&ctx->io, bmt_blk,
		    mcid.page, mcid.cell, tag_chain_cb, &tca, 64U, &walk_pg_buf);
	}
	if (rc != ADVFS_E_OK) {
		fprintf(stderr,
		    "advfsdb: chain walk error (code %d)\n", rc);
		return 1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* cmd_dir_by_tag -- list directory contents for a given tag         */
/* ------------------------------------------------------------------ */

/*
 * collect_cb / collect_ctx -- callback for advfs_extent_walk() that
 * accumulates volume block numbers into a caller-supplied array.
 */
struct collect_ctx {
	uint32_t *blk_out;
	uint32_t  max_blks;
	uint32_t  nblks;
};

static int
collect_cb(uint32_t fob, uint32_t vdblk, uint32_t len, void *arg)
{
	struct collect_ctx *cc = (struct collect_ctx *)arg;
	uint32_t b;

	(void)fob;
	for (b = 0; b < len && cc->nblks < cc->max_blks; b++)
		cc->blk_out[cc->nblks++] = vdblk + b;
	return ADVFS_E_OK;
}

static int
cmd_dir_by_tag(advfsdb_ctx_t *ctx, uint32_t tag_num)
{
	uint32_t         tagdir_blk, bmt_blk;
	uint16_t         seqNo, vdIndex;
	advfs_mcell_id_t mcid;
	uint32_t         blks[256];
	uint32_t         nblks, i;
	int              rc, found;

	if (load_rbmt(ctx) != 0)
		return 1;
	if (get_tagdir_blk(ctx, &tagdir_blk) != 0)
		return 1;
	if (get_bmt_blk(ctx, &bmt_blk) != 0)
		return 1;

	rc = lookup_tag_slot(ctx, tag_num, tagdir_blk,
	    &seqNo, &vdIndex, &mcid);
	if (rc < 0)
		return 1;
	if (rc == 1) {
		fprintf(stdout,
		    "(tag %u not allocated; directory is empty)\n",
		    tag_num);
		return 0;
	}

	{
		struct collect_ctx _cc;
		advfs_bmt_page_t   pg_buf;
		_cc.blk_out  = blks;
		_cc.max_blks = (uint32_t)(sizeof(blks) / sizeof(blks[0]));
		_cc.nblks    = 0;
		advfs_extent_walk(&ctx->io, bmt_blk, mcid.page, mcid.cell,
		    &pg_buf, collect_cb, &_cc);
		nblks = _cc.nblks;
	}
	if (nblks == 0) {
		fprintf(stdout, "(no data blocks; directory is empty)\n");
		return 0;
	}

	found = 0;
	for (i = 0; i < nblks; i++) {
		uint8_t                  page[ADVFS_PGSZ];
		const advfs_dir_block_t *trailer;
		advfs_dir_iter_t         it;
		const advfs_dir_entry_t *e;

		if (read_blk(&ctx->io, blks[i], page, sizeof(page)) != 0)
			continue;

		trailer = (const advfs_dir_block_t *)(const void *)
		    &page[ADVFS_DIR_BLOCK_OFF];
		if (advfs_dir_block_validate(trailer) != ADVFS_E_OK)
			continue;

		advfs_dir_iter_init(&it, page);
		while ((e = advfs_dir_iter_next(&it)) != NULL) {
			char     name_buf[ADVFS_DIR_MAX_NAME + 1];
			uint32_t nc;

			if (e->tag_num == 0)
				continue; /* free/deleted slot */

			nc = e->namecount;
			if (nc > ADVFS_DIR_MAX_NAME)
				nc = ADVFS_DIR_MAX_NAME;
			memcpy(name_buf, e->name, nc);
			name_buf[nc] = '\0';

			fprintf(stdout, "  tag=%-6u  %s\n",
			    e->tag_num, name_buf);
			found++;
		}
	}

	if (found == 0)
		fprintf(stdout, "(empty directory)\n");
	return 0;
}

/* ------------------------------------------------------------------ */
/* cmd_ls -- list root directory (tag 2)                             */
/* ------------------------------------------------------------------ */

static int
cmd_ls(advfsdb_ctx_t *ctx)
{
	return cmd_dir_by_tag(ctx, 2U);
}

/* ------------------------------------------------------------------ */
/* cmd_dir -- list directory for tag n                                */
/* ------------------------------------------------------------------ */

static int
cmd_dir(advfsdb_ctx_t *ctx, uint32_t tag_num)
{
	return cmd_dir_by_tag(ctx, tag_num);
}

/* ------------------------------------------------------------------ */
/* usage                                                               */
/* ------------------------------------------------------------------ */

static void
usage(const char *prog)
{
	fprintf(stderr,
	    "Usage: %s [--rw] <image> <command> [args]\n"
	    "Commands:\n"
	    "  verify              validate all on-disk structures\n"
	    "  domain              show domain identity and attributes\n"
	    "  volumes             show volume membership and attributes\n"
	    "  block <n>           hex dump of block n\n"
	    "  block <n> as bmt    decode block n as a BMT page\n"
	    "  tag <n>             show tag record + mcell chain for tag n\n"
	    "  ls                  list root directory (tag 2)\n"
	    "  dir <n>             list directory for tag n\n",
	    prog);
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int
main(int argc, char *argv[])
{
	advfsdb_ctx_t ctx;
	int           argi = 1;
	const char   *cmd;
	int           ret;

	memset(&ctx, 0, sizeof(ctx));

	/* Parse --rw */
	if (argi < argc && strcmp(argv[argi], "--rw") == 0) {
		ctx.rw = 1;
		argi++;
	}

	if (argi + 1 > argc) {
		usage(argv[0]);
		return 2;
	}

	ctx.imgpath = argv[argi++];
	ctx.fd = open(ctx.imgpath,
	    ctx.rw ? O_RDWR : O_RDONLY);
	if (ctx.fd < 0) {
		perror(ctx.imgpath);
		return 2;
	}
	advfs_io_posix_init(&ctx.io, &ctx.fd);

	if (argi >= argc) {
		usage(argv[0]);
		close(ctx.fd);
		return 2;
	}

	cmd = argv[argi++];

	if (strcmp(cmd, "verify") == 0) {
		ret = cmd_verify(&ctx);
	} else if (strcmp(cmd, "domain") == 0) {
		ret = cmd_domain(&ctx);
	} else if (strcmp(cmd, "volumes") == 0) {
		ret = cmd_volumes(&ctx);
	} else if (strcmp(cmd, "block") == 0) {
		uint32_t blk;
		if (argi >= argc) {
			fprintf(stderr,
			    "advfsdb: 'block' requires a block number\n");
			close(ctx.fd);
			return 2;
		}
		blk = (uint32_t)strtoul(argv[argi++], NULL, 0);
		/* Check for "as bmt" qualifier */
		if (argi + 1 < argc &&
		    strcmp(argv[argi], "as") == 0 &&
		    strcmp(argv[argi + 1], "bmt") == 0) {
			ret = cmd_block_as_bmt(&ctx, blk);
		} else {
			ret = cmd_block(&ctx, blk);
		}
	} else if (strcmp(cmd, "tag") == 0) {
		uint32_t tag_num;
		if (argi >= argc) {
			fprintf(stderr,
			    "advfsdb: 'tag' requires a tag number\n");
			close(ctx.fd);
			return 2;
		}
		tag_num = (uint32_t)strtoul(argv[argi++], NULL, 0);
		ret = cmd_tag(&ctx, tag_num);
	} else if (strcmp(cmd, "ls") == 0) {
		ret = cmd_ls(&ctx);
	} else if (strcmp(cmd, "dir") == 0) {
		uint32_t tag_num;
		if (argi >= argc) {
			fprintf(stderr,
			    "advfsdb: 'dir' requires a tag number\n");
			close(ctx.fd);
			return 2;
		}
		tag_num = (uint32_t)strtoul(argv[argi++], NULL, 0);
		ret = cmd_dir(&ctx, tag_num);
	} else {
		fprintf(stderr, "advfsdb: unknown command '%s'\n", cmd);
		usage(argv[0]);
		ret = 2;
	}

	close(ctx.fd);
	return ret;
}
