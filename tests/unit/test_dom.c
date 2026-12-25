/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_dom -- changes to a volume are complete, also after an I/O error.
 *
 * Copy pages, overwrite what they were copied from, and let each write,
 * read and flush of the commit fail in turn.  Before and after a second
 * commit every page has to have the content that it was given.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs_dom.h"
#include "advfs_io_posix.h"

#ifndef IMAGES_DIR
#define IMAGES_DIR "../images"
#endif

#define NPAGES	100U

static uint8_t disk[NPAGES][ADVFS_PGSZ];
static int fail_at, ncall;

static int
count(void)
{
	return ++ncall == fail_at ? ADVFS_E_IO : ADVFS_E_OK;
}

static int
mem_read(void *ctx, uint64_t off, void *buf, size_t len)
{
	(void)ctx;
	if (count() != ADVFS_E_OK)
		return ADVFS_E_IO;
	if (off + len > sizeof(disk)) {
		/* A bitmap that has everything allocated */
		memset(buf, 0xff, len);
		return ADVFS_E_OK;
	}
	memcpy(buf, &disk[0][0] + off, len);
	return ADVFS_E_OK;
}

static int
mem_write(void *ctx, uint64_t off, const void *buf, size_t len)
{
	(void)ctx;
	if (off + len > sizeof(disk) || count() != ADVFS_E_OK)
		return ADVFS_E_IO;
	memcpy(&disk[0][0] + off, buf, len);
	return ADVFS_E_OK;
}

static int
mem_flush(void *ctx)
{
	(void)ctx;
	return count();
}

/* Pages 70 to 75 have to have these contents */
static int
right(advfs_dom_t *dom)
{
	static const uint8_t want[] = { 0xd0, 70, 0xd2, 72, 70, 75 };
	uint8_t page[ADVFS_PGSZ];
	uint32_t i;

	for (i = 0; i < sizeof(want); i++) {
		if (advfs_dom_read(dom, 1, 70 + i, page) != ADVFS_E_OK ||
		    page[0] != want[i] || page[ADVFS_PGSZ - 1U] != want[i])
			return 0;
	}
	return 1;
}

int
main(void)
{
	char path[] = IMAGES_DIR "/clean_64m.img";
	char *const paths[] = { path };
	uint8_t page[ADVFS_PGSZ];
	advfs_io_ops_t saved;
	advfs_dom_t dom;
	uint32_t i;
	int rc, nfail = 0;

	/* A volume to open; its content is not used after that */
	if (advfs_dom_open(&dom, paths, 1, ADVFS_DOM_RW) != ADVFS_E_OK)
		return 1;	/* "make fixtures" makes it */
	/* The size of a device that does not tell it */
	if (advfs_io_posix_size(dom.vol[0].fd) != 64ULL << 20 ||
	    advfs_io_posix_probe(dom.vol[0].fd) != 64ULL << 20) {
		printf("FAIL: the size of the image is wrong\n");
		nfail++;
	}
	saved = dom.vol[0].io;
	dom.vol[0].io.read = mem_read;
	dom.vol[0].io.write = mem_write;
	dom.vol[0].io.flush = mem_flush;

	for (fail_at = 1; fail_at < 1000; fail_at++) {
		for (i = 0; i < NPAGES; i++)
			memset(disk[i], (int)i, ADVFS_PGSZ);
		ncall = -1000;
		rc = advfs_dom_copy(&dom, 1, 70, 71, false) != ADVFS_E_OK ||
		    advfs_dom_copy(&dom, 1, 72, 73, false) != ADVFS_E_OK ||
		    advfs_dom_copy(&dom, 1, 71, 74, false) != ADVFS_E_OK;
		memset(page, 0xd0, sizeof(page));
		rc |= advfs_dom_write(&dom, 1, 70, page) != ADVFS_E_OK;
		memset(page, 0xd2, sizeof(page));
		rc |= advfs_dom_write(&dom, 1, 72, page) != ADVFS_E_OK;
		if (rc || !right(&dom)) {
			printf("FAIL: wrong before the commit\n");
			nfail++;
			break;
		}
		ncall = 0;
		rc = advfs_dom_commit(&dom);
		if (rc == ADVFS_E_OK && ncall < fail_at)
			break;		/* nothing left that can fail */
		ncall = -1000;
		if (rc == ADVFS_E_OK || !right(&dom)) {
			printf("FAIL: wrong after error %d\n", fail_at);
			nfail++;
		}
		/* After a failed read everything can be wrong */
		if (advfs_dom_nio(&dom) > 0 &&
		    advfs_dom_commit(&dom) == ADVFS_E_OK) {
			printf("FAIL: a commit after a read error\n");
			nfail++;
		}
		dom.vol[0].nio = 0;
		if (advfs_dom_commit(&dom) != ADVFS_E_OK || !right(&dom)) {
			printf("FAIL: wrong after a retry of %d\n", fail_at);
			nfail++;
		}
		advfs_dom_discard(&dom);
	}
	ncall = -1000;
	if (!right(&dom) || fail_at < 10 || fail_at == 1000)
		nfail++;

	/* A copy of what is on the disk, and one of that copy */
	for (i = 0; i < NPAGES; i++)
		memset(disk[i], (int)i, ADVFS_PGSZ);
	memset(page, 0xd0, sizeof(page));
	if (advfs_dom_write(&dom, 1, 70, page) != ADVFS_E_OK ||
	    advfs_dom_copy(&dom, 1, 70, 71, true) != ADVFS_E_OK ||
	    advfs_dom_copy(&dom, 1, 71, 72, true) != ADVFS_E_OK ||
	    advfs_dom_copy(&dom, 1, 70, 73, false) != ADVFS_E_OK ||
	    advfs_dom_read(&dom, 1, 72, page) != ADVFS_E_OK ||
	    page[0] != 70 || advfs_dom_read(&dom, 1, 73, page) != ADVFS_E_OK ||
	    page[0] != 0xd0) {
		printf("FAIL: wrong copy of a changed block\n");
		nfail++;
	}
	advfs_dom_discard(&dom);
	dom.vol[0].io = saved;
	advfs_dom_discard(&dom);
	advfs_dom_close(&dom);
	printf("test_dom: %d places to fail, %d failed\n", fail_at - 1, nfail);
	return nfail != 0 || fail_at < 10;
}
