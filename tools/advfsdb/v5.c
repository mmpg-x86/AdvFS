/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * v5.c -- the commands of advfsdb for volumes of version 5
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs5_fs.h"
#include "advfs5_jrnl.h"
#include "advfs5_vol.h"

#include "advfsdb.h"

static const struct {
	uint32_t	 magic;
	const char	*name;
} kinds[] = {
	{ ADVFS5_BLK_CELLS, "cells" },
	{ ADVFS5_BLK_MAP, "map of full blocks" },
	{ ADVFS5_BLK_FILES, "file directory" },
	{ ADVFS5_BLK_TREE, "tree" },
	{ ADVFS5_BLK_BITMAP, "bitmap of the free space" },
	{ ADVFS5_BLK_SUMMARY, "summary of the bitmap" },
	{ ADVFS5_BLK_FOLDER, "folder" },
	{ ADVFS5_BLK_WORK, "unfinished work" },
};

static const char *
kind_name(uint32_t magic)
{
	size_t i;

	for (i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
		if (kinds[i].magic == magic)
			return kinds[i].name;
	}
	return "unknown";
}

static void
print_uuid(const char *name, const uint8_t uuid[16])
{
	unsigned int i;

	printf("  %-15s", name);
	for (i = 0; i < 16; i++)
		printf("%s%02x", i == 4 || i == 6 || i == 8 || i == 10 ?
		    "-" : "", uuid[i]);
	putchar('\n');
}

static void
print_num(const char *name, uint64_t val, const char *unit)
{
	printf("  %-15s%" PRIu64 "%s\n", name, val, unit);
}

/* Whether each good header leads to good metadata */
static bool
meta_ok(const advfs5_hdrs_t *hs)
{
	const advfs5_copy_t *c;
	int i;

	for (i = 0; i < ADVFS5_COPIES; i++) {
		c = &hs->copy[i];
		if (c->pos != 0 && c->err == 0 && c->state == ADVFS5_HDR_OK &&
		    (c->meta[0].err != 0 || c->meta[0].state != ADVFS5_BLK_OK ||
		    c->meta[1].err != 0 || c->meta[1].state != ADVFS5_BLK_OK))
			return false;
	}
	return true;
}

static int
cmd_header(const advfs5_dev_t *v)
{
	const advfs5_hdr_t *h = v->h;

	advfs5_hdrs_print(&v->hdrs, stdout);
	if (h == NULL)
		return fail("%s: there is no good header of version 5",
		    v->path);
	putchar('\n');
	print_num("layout", ADVFS_R32(h->layout_rev), "");
	print_num("generation", ADVFS_R64(h->generation), "");
	print_uuid("uuid", h->uuid);
	print_uuid("metadata uuid", h->meta_uuid);
	print_num("volume", ADVFS_R16(h->vd_index), "");
	print_num("member", ADVFS_R64(h->member), "");
	print_num("block size", ADVFS_R32(h->blk_size), " bytes");
	print_num("blocks", ADVFS_R64(h->blk_cnt), v->hdrs.cut ?
	    ", more than the device has" : "");
	print_num("alignment", ADVFS_R32(h->align_size), " bytes");
	print_num("device size", ADVFS_R64(h->dev_size), " bytes");
	if (ADVFS_R64(h->log_blk) != 0)
		printf("  %-15s%" PRIu64 " blocks at block %" PRIu64 "\n",
		    "log", ADVFS_R64(h->log_blk_cnt), ADVFS_R64(h->log_blk));
	else
		printf("  %-15son volume 1\n", "log");
	print_num("metadata at", ADVFS_R64(h->meta_blk), "");
	print_num("copy of it at", ADVFS_R64(h->meta_copy), "");
	printf("  %-15s0x%" PRIx64 " incompatible, 0x%" PRIx64 " read-only, "
	    "0x%" PRIx64 " log\n", "features", ADVFS_R64(h->incompat),
	    ADVFS_R64(h->ro_compat), ADVFS_R64(h->log_incompat));
	print_num("name hash", ADVFS_R16(h->hash_type),
	    ADVFS_R16(h->hash_type) == ADVFS5_HASH_SIPHASH_2_4 ?
	    " (SipHash-2-4)" : "");
	return advfs5_hdrs_same(&v->hdrs) && meta_ok(&v->hdrs) &&
	    !v->hdrs.cut ? 0 : EX_BAD;
}

static int
cmd_block(const advfs5_dev_t *v, const char *arg)
{
	enum advfs5_blk_state state;
	unsigned long long blk;
	const advfs5_blk_t *b;
	uint8_t *buf;
	char *end;
	int rc;

	errno = 0;
	blk = strtoull(arg, &end, arg[0] == '0' && (arg[1] == 'x' ||
	    arg[1] == 'X') ? 16 : 10);
	if (*arg < '0' || *arg > '9' || errno != 0 || *end != '\0') {
		(void)fail("\"%s\" is not a block number", arg);
		return EX_USE;
	}
	buf = malloc(v->blk_size);
	if (buf == NULL)
		return fail("out of memory");
	rc = advfs5_vol_meta(v, blk, NULL, buf, &state);
	if (rc != ADVFS_E_OK) {
		free(buf);
		if (rc == ADVFS_E_SIZE_OVERFLOW)
			return fail("volume %" PRIu32 " has %" PRIu64
			    " blocks", v->vd, v->nblk);
		return fail("volume %" PRIu32 ": block %llu cannot be read",
		    v->vd, blk);
	}
	printf("Block %llu (byte offset 0x%llX) of volume %" PRIu32 ": %s\n",
	    blk, blk << v->blk_bits, v->vd, state == ADVFS5_BLK_OK ?
	    "metadata" : advfs5_blk_strstate(state));
	if (state != ADVFS5_BLK_NONE) {
		b = (const void *)buf;
		printf("  %-15s%s\n", "kind", kind_name(ADVFS_R32(b->magic)));
		printf("  %-15s0x%" PRIx64 " (volume %" PRIu32 ", block %"
		    PRIu64 ")\n", "address", ADVFS_R64(b->addr),
		    advfs5_addr_vd(ADVFS_R64(b->addr)),
		    advfs5_addr_blk(ADVFS_R64(b->addr)));
		if (state == ADVFS5_BLK_UUID)
			print_uuid("metadata uuid", b->meta_uuid);
		print_num("fileset", ADVFS_R64(b->fileset), "");
		print_num("file", ADVFS_R64(b->file), "");
		print_num("reuse", ADVFS_R32(b->reuse), "");
		print_num("position", ADVFS_R64(b->pos), "");
		print_num("log segment", ADVFS_R64(b->seq), "");
	}
	hex_dump(buf, v->blk_size);
	free(buf);
	/* A block with data has nothing wrong */
	return state == ADVFS5_BLK_OK || state == ADVFS5_BLK_NONE ? 0 : EX_BAD;
}

static int
cmd_log(const advfs5_dev_t *v, uint32_t nvol)
{
	advfs5_jrnl_t j;
	bool ok;
	int rc;

	rc = advfs5_jrnl_load(&j, v, nvol);
	if (rc != ADVFS_E_OK)
		return fail("%s: %s", v->path, rc == ADVFS_E_NOENT ? "the log "
		    "is on volume 1" : rc == ADVFS_E_NOMEM ? "out of memory" :
		    "the log is too large");
	advfs5_jrnl_print(&j, true, stdout);
	ok = j.state == ADVFS5_LOG_OK && j.replay == ADVFS5_LOG_OK &&
	    advfs5_jrnl_blocks(&j, true, stdout);
	advfs5_jrnl_result(&j, stdout);
	advfs5_jrnl_free(&j);
	return ok ? 0 : EX_BAD;
}

int
v5_no_set(const char *cmd)
{
	(void)fail("\"%s\" is not about one fileset", cmd);
	return EX_USE;
}

/* The commands for one volume.  -1 if cmd is none of them. */
static int
one_volume(const advfs5_dev_t *v, uint32_t nvol, const char *set, uint32_t vd,
    const char *cmd, int argc, char **argv)
{
	const bool block = strcmp(cmd, "block") == 0 && argc == 1;
	const bool log = strcmp(cmd, "log") == 0 && argc == 0;
	uint32_t i;

	if (set != NULL && (block || log))
		return v5_no_set(cmd);
	for (i = 0; vd != 0 && i < nvol && v[i].vd != vd; i++)
		;
	if (i == nvol) {
		(void)fail("volume %" PRIu32 " is not given", vd);
		return EX_USE;
	}
	if (block)
		return cmd_block(&v[i], argv[0]);
	return log ? cmd_log(v, nvol) : -1;
}

/* Whether they belong to one filesystem, and no volume is there twice */
static bool
belong(const advfs5_dev_t *v, uint32_t nvol)
{
	uint32_t i, k;

	for (i = 1; i < nvol; i++) {
		if (memcmp(v[i].h->meta_uuid, v[0].h->meta_uuid,
		    sizeof(v[0].h->meta_uuid)) != 0 ||
		    v[i].blk_size != v[0].blk_size) {
			(void)fail("%s and %s are volumes of different file "
			    "systems", v[0].path, v[i].path);
			return false;
		}
		for (k = 0; k < i; k++) {
			if (v[k].vd != v[i].vd)
				continue;
			(void)fail("%s and %s are both volume %" PRIu32,
			    v[k].path, v[i].path, v[i].vd);
			return false;
		}
	}
	return true;
}

/* False if there is no use in going on.  *n counts those that are open, and *used
 * those of them that belong to the filesystem.  With raw that is not asked. */
static bool
open_all(advfs5_dev_t *v, uint32_t *n, uint32_t *used, char **paths,
    uint32_t npaths, bool header, bool raw)
{
	int rc;

	for (*n = 0; *n < npaths; (*n)++) {
		rc = advfs5_vol_open(&v[*n], paths[*n], false);
		if (rc != ADVFS_E_OK && rc != ADVFS_E_CORRUPT)
			return false;
		if (v[*n].in_use)
			fprintf(stderr, "%s: the volume is in use, what is "
			    "shown can be wrong\n", paths[*n]);
		if (v[*n].newer)
			fprintf(stderr, "%s: the volume has features that "
			    "this program does not know, what is shown can be "
			    "wrong\n", paths[*n]);
		if (v[*n].h == NULL && !header) {
			(void)fail("%s: there is no good header of version 5 "
			    "(see the command \"header\"), or the volume has "
			    "version 4 and its change to version 5 was "
			    "interrupted", paths[*n]);
			(*n)++;
			return false;
		}
	}
	*used = npaths;
	if (!raw && advfs5_fs_pick(v, used, stderr) != ADVFS_E_OK) {
		(void)fail("out of memory");
		return false;
	}
	return header || belong(v, *used);
}

int
v5_run(char **paths, uint32_t npaths, const char *set, uint32_t vd,
    const char *cmd, int argc, char **argv)
{
	const bool header = strcmp(cmd, "header") == 0;
	advfs5_dev_t *v = calloc(npaths, sizeof(*v));
	/* These are about the volumes as they were given */
	const bool raw = header || strcmp(cmd, "block") == 0 ||
	    strcmp(cmd, "metadump") == 0;
	uint32_t n, i, used;
	int ret = EX_USE;

	if (v == NULL)
		return fail("out of memory");
	if (header && set != NULL) {
		free(v);
		return v5_no_set(cmd);
	}
	if (header && npaths > 1) {
		(void)fail("\"header\" shows one volume");
		free(v);
		return EX_USE;
	}
	if (open_all(v, &n, &used, paths, npaths, header, raw)) {
		ret = header ? cmd_header(&v[0]) :
		    one_volume(v, used, set, vd, cmd, argc, argv);
		if (ret < 0)
			ret = v5_files(v, used, set, cmd, argc, argv);
		if (ret < 0) {
			(void)fail("%s has version 5 of the format, and "
			    "\"%s\" does not know it yet", paths[0], cmd);
			ret = EX_USE;
		}
	}
	for (i = 0; i < n; i++)
		advfs5_vol_close(&v[i]);
	free(v);
	return ret;
}
