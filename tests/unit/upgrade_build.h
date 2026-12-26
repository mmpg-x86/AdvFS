/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * upgrade_build.h -- upgrade a volume into a copy of it, and look at the result
 * in all ways that there are.  For test_upgrade.c and test_upgrade_plan.c, which
 * have a CHECK() and an open dom.
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs5_check.h"
#include "advfs5_hdr.h"
#include "advfs5_jrnl.h"
#include "advfs_upgrade.h"

static bool built_index;	/* large folders get one */

/* A copy of the image, that the new metadata goes to */
struct built {
	advfs_upgrade_plan_t plan;
	advfs5_dev_t	 v;
	advfs5_view_t	 fs;
	advfs5_check_res_t res;
	uint8_t		*put;		/* a bit for each block */
	uint64_t	 nput;
	int		 rc;		/* of the first step that failed */
	uint64_t	 ndiff;
	FILE		*log;
	char		 copy[64];
};

static int
built_put(void *ctx, uint64_t blk, const void *buf)
{
	struct built *b = ctx;

	/* Once, in the volume, and where the plan has it */
	CHECK(blk < b->plan.nblk);
	CHECK((b->put[blk / 8U] >> blk % 8U & 1U) == 0);
	CHECK((b->plan.blk[blk / 8U] >> blk % 8U & 1U) == 1U);
	b->put[blk / 8U] |= (uint8_t)(1U << blk % 8U);
	b->nput++;
	return advfs5_vol_write(&b->v, blk * ADVFS_UPGRADE_BLK, buf,
	    ADVFS_UPGRADE_BLK);
}

static int
built_compare(struct built *b)
{
	return advfs_upgrade_compare(&dom, &b->fs, b->log, &b->ndiff);
}

/* Without a copy of image only the plan is made.  Text goes to log. */
static void
built_open(struct built *b, const char *image, FILE *log)
{
	char cmd[256];
	int fd;

	memset(b, 0, sizeof(*b));
	b->v.fd = -1;
	b->log = log;
	b->rc = advfs_upgrade_plan(&dom, 0, built_index, &b->plan, log);
	if (b->rc != ADVFS_E_OK || !b->plan.enough || image == NULL)
		return;
	CHECK(b->plan.need <= b->plan.nfree);
	snprintf(b->copy, sizeof(b->copy), "/tmp/test_upgrade_to.XXXXXX");
	fd = mkstemp(b->copy);
	CHECK(fd >= 0);
	if (fd >= 0)
		close(fd);
	snprintf(cmd, sizeof(cmd), "cp --sparse=always %s %s", image, b->copy);
	CHECK(system(cmd) == 0);
	b->put = calloc((size_t)(b->plan.nblk / 8U) + 1U, 1);
	b->v.fd = open(b->copy, O_RDWR);
	CHECK(b->v.fd >= 0 && b->put != NULL);
	b->v.path = b->copy;
	b->v.rw = true;
	b->v.h = &b->plan.h;
	b->v.vd = 1;
	b->v.nblk = b->plan.nblk;
	b->v.blk_size = ADVFS_UPGRADE_BLK;
	b->v.blk_bits = 12;
	b->rc = advfs_upgrade_build(&dom, &b->plan, built_put, b);
	if (b->rc == ADVFS_E_OK)
		b->rc = advfs5_jrnl_format(&b->v);
	if (b->rc == ADVFS_E_OK)
		b->rc = advfs5_check(&b->v, 1, log, &b->res);
	if (b->rc == ADVFS_E_OK)
		b->rc = advfs5_fs_open(&b->fs, &b->v, 1);
	if (b->rc == ADVFS_E_OK)
		b->rc = built_compare(b);
}

static void
built_close(struct built *b)
{
	advfs5_fs_close(&b->fs);
	advfs_upgrade_plan_free(&b->plan);
	free(b->put);
	if (b->v.fd >= 0) {
		close(b->v.fd);
		(void)unlink(b->copy);
	}
}

/* Nothing at all may be wrong with the new side */
static bool
built_good(const struct built *b)
{
	return b->rc == ADVFS_E_OK && b->plan.enough && b->nput > 0 &&
	    b->res.nerr == 0 && b->res.nfix == 0 && b->res.nleak == 0 &&
	    b->res.nold == 0 && !b->res.replay && b->ndiff == 0;
}

/* Upgrade dom as it is in memory, whose other blocks are in image */
static void
build_it(const char *image, FILE *log)
{
	struct built b;

	built_open(&b, image, log);
	CHECK(built_good(&b));
	built_close(&b);
}
