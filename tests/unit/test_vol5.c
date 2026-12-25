/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_vol5 -- which volumes have version 5, their metadata blocks, and what
 * advfsdb and fsck_advfs show of them
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods.h"
#include "advfs5_vol.h"
#include "hdr5_vectors.h"

#define SIZE	(8U << 20)

static int fd, nfail;
static char out[65536];

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: line %d: %s\n", __LINE__, #x);		\
		nfail++;						\
	}								\
} while (0)

static void
put(uint64_t pos, uint32_t blk_size, uint32_t flags)
{
	advfs5_hdr_t h;

	hdr5_base(&h);
	h.blk_size = ADVFS_W32(blk_size);
	h.align_size = ADVFS_W32(blk_size);
	h.blk_cnt = ADVFS_W64(SIZE / blk_size);
	h.meta_blk = ADVFS_W64(ADVFS5_RESERVED / blk_size);
	h.meta_copy = ADVFS_W64(ADVFS5_RESERVED / blk_size + 2U);
	h.log_blk = ADVFS_W64((1U << 20) / blk_size);
	h.log_blk_cnt = ADVFS_W64((1U << 20) / blk_size);
	h.far_pos = 0;
	h.flags = ADVFS_W32(flags);
	h.pos = ADVFS_W64(pos);
	advfs5_hdr_seal(&h);
	CHECK(pwrite(fd, &h, sizeof(h), (off_t)pos) == (ssize_t)sizeof(h));
}

static void
put_magic(uint64_t pos, uint32_t magic)
{
	magic = ADVFS_W32(magic);
	CHECK(pwrite(fd, &magic, 4, (off_t)pos) == 4);
}

static void
kinds(void)
{
	CHECK(advfs5_vol_kind(fd) == ADVFS5_KIND_NO);
	put(ADVFS5_HDR_NEAR_POS, 4096, 0);
	CHECK(advfs5_vol_kind(fd) == ADVFS5_KIND_YES);
	/* A superblock of version 4 that is damaged is no proof */
	put_magic(ADVFS5_HDR_POS, MSFS_MAGIC);
	CHECK(advfs5_vol_kind(fd) == ADVFS5_KIND_UNSURE);
	put_magic(ADVFS5_HDR_POS, ADVFS_MAGIC_V5);
	CHECK(advfs5_vol_kind(fd) == ADVFS5_KIND_YES);
	/* The mark, and the same with a wrong checksum */
	put_magic(ADVFS5_HDR_POS, 0);
	put(ADVFS5_HDR_NEAR_POS, 4096, ADVFS5_HDR_UPGRADING);
	CHECK(advfs5_vol_kind(fd) == ADVFS5_KIND_UNSURE);
	put_magic(ADVFS5_HDR_NEAR_POS + 40U, 1);
	CHECK(advfs5_vol_kind(fd) == ADVFS5_KIND_YES);
}

static void
blocks(const char *path, uint32_t blk_size)
{
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_CELLS, .file = 256, .pos = 1,
	};
	const uint64_t at = ADVFS5_RESERVED / blk_size;
	enum advfs5_blk_state state;
	static uint8_t buf[1U << ADVFS5_MAX_BLK_BITS];
	advfs5_dev_t v;

	put(ADVFS5_HDR_POS, blk_size, 0);
	CHECK(advfs5_vol_open(&v, path, false) == ADVFS_E_OK);
	CHECK(v.vd == 1 && v.blk_size == blk_size &&
	    v.nblk == SIZE / blk_size && !v.in_use);
	advfs5_blk_init(buf, blk_size, v.h->meta_uuid, advfs5_addr(1, at),
	    &owner);
	advfs5_blk_seal(buf, blk_size, 5);
	CHECK(pwrite(fd, buf, blk_size, (off_t)(at * blk_size)) ==
	    (ssize_t)blk_size);
	CHECK(advfs5_vol_meta(&v, at, &owner, buf, &state) == ADVFS_E_OK &&
	    state == ADVFS5_BLK_OK);
	owner.pos = 2;
	CHECK(advfs5_vol_meta(&v, at, &owner, buf, &state) == ADVFS_E_OK &&
	    state == ADVFS5_BLK_POS);
	CHECK(advfs5_vol_meta(&v, at, NULL, buf, &state) == ADVFS_E_OK &&
	    state == ADVFS5_BLK_OK);
	/* The same block in another place */
	CHECK(pwrite(fd, buf, blk_size, (off_t)((at + 1U) * blk_size)) ==
	    (ssize_t)blk_size);
	CHECK(advfs5_vol_meta(&v, at + 1U, NULL, buf, &state) == ADVFS_E_OK &&
	    state == ADVFS5_BLK_ADDR);
	owner.pos = 1;
	advfs5_blk_init(buf, blk_size, v.h->meta_uuid, advfs5_addr(1, at + 2U),
	    &owner);
	advfs5_blk_seal(buf, blk_size, 5);
	CHECK(pwrite(fd, buf, blk_size, (off_t)((at + 2U) * blk_size)) ==
	    (ssize_t)blk_size);
	CHECK(advfs5_vol_read(&v, v.nblk - 1U, buf) == ADVFS_E_OK);
	CHECK(advfs5_vol_read(&v, v.nblk, buf) == ADVFS_E_SIZE_OVERFLOW);
	advfs5_vol_close(&v);
}

/* Run a tool on the volume, it has to exit with rc and print want */
static void
tool(int line, const char *prog, const char *path, const char *cmd, int rc,
    const char *want)
{
	char buf[1024];
	size_t n, len = 0;
	FILE *f;
	int st;

	snprintf(buf, sizeof(buf), "'%s' %s %s 2>&1", prog, path, cmd);
	f = popen(buf, "r");
	CHECK(f != NULL);
	if (f == NULL)
		return;
	while (len < sizeof(out) - 1 &&
	    (n = fread(out + len, 1, sizeof(out) - 1 - len, f)) > 0)
		len += n;
	out[len] = '\0';
	st = pclose(f);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != rc ||
	    strstr(out, want) == NULL) {
		printf("FAIL: line %d: %s: status %d, no \"%s\" in\n%s\n",
		    line, buf, st, want, out);
		nfail++;
	}
}

#define DB(cmd, rc, want)	\
	tool(__LINE__, ADVFSDB_PATH, path, cmd, rc, want)
#define FSCK(opt, want)	\
	tool(__LINE__, FSCK_PATH, opt, path, 8, want)

/* blocks() has left cells in block 4 of 64 KiB, and a copy of them behind */
static void
tools(const char *path)
{
	char cmd[128];

	put(ADVFS5_HDR_NEAR_POS, 65536, 0);
	DB("header", 0, "block size     65536 bytes");
	CHECK(strstr(out, "at byte 131072: generation 7, used") != NULL);
	CHECK(strstr(out, "log            16 blocks at block 16") != NULL);
	DB("block 4", 0, "volume 1: metadata\n  kind           cells\n");
	CHECK(strstr(out, "file           256\n") != NULL);
	CHECK(strstr(out, "position       1\n") != NULL);
	CHECK(strstr(out, "log segment    5\n") != NULL);
	CHECK(strstr(out, "  0000  41 56 35 43 ") != NULL);
	DB("block 5", 1, "(volume 1, block 4)");
	DB("block 0x7f", 0, "  0000  00 00");
	DB("block 128", 1, "volume 1 has 128 blocks");
	DB("block 4x", 2, "not a block number");
	DB("block 4 as bmt", 2, "version 5");
	DB("owner 4", 2, "version 5");
	snprintf(cmd, sizeof(cmd), "-v 2 %s", path);
	tool(__LINE__, ADVFSDB_PATH, cmd, "block 4", 2, "volume 2 is not given");
	snprintf(cmd, sizeof(cmd), "--rw %s", path);
	tool(__LINE__, ADVFSDB_PATH, cmd, "block 4", 2, "are not for");
	tool(__LINE__, ADVFSDB_PATH, "-v 0", path, 2, "from 1");
	FSCK("-n", "near copy at byte 196608: generation 7\n");
	CHECK(strstr(out, "version 5") != NULL);
	FSCK("-p", "nothing was changed");
	FSCK("-y", "nothing was changed");

	/* Damaged metadata, a damaged copy, then no good one at all */
	put_magic(ADVFS5_RESERVED + 100U, 1);
	DB("header", 1, "used, its metadata: wrong checksum\n");
	put_magic(ADVFS5_RESERVED + 2U * 65536U + 100U, 1);
	DB("header", 1, "wrong checksum, its metadata (copy): ");
	put_magic(ADVFS5_HDR_NEAR_POS + 40U, 1);
	DB("header", 1, "near copy at byte 196608: ");
	FSCK("-n", "generation 7, used");
	put_magic(ADVFS5_HDR_POS + 40U, 1);
	DB("header", 1, "no good header");
	DB("block 4", 2, "no good header");
	FSCK("-y", "nothing was changed");
}

int
main(void)
{
	char path[] = "/tmp/test_vol5.XXXXXX";
	static uint8_t buf[1U << ADVFS5_MAX_BLK_BITS];
	advfs5_dev_t v;

	fd = mkstemp(path);
	if (fd < 0 || ftruncate(fd, (off_t)SIZE) != 0) {
		perror(path);
		return 1;
	}
	CHECK(advfs5_vol_open(&v, path, false) == ADVFS_E_CORRUPT &&
	    v.h == NULL);
	advfs5_vol_close(&v);
	CHECK(advfs5_vol_open(&v, "/nonexistent", false) == ADVFS_E_IO);
	kinds();
	blocks(path, 4096);
	blocks(path, 16384);
	blocks(path, 65536);
	tools(path);
	/* The last block is not there */
	put(ADVFS5_HDR_POS, 65536, 0);
	CHECK(ftruncate(fd, (off_t)SIZE - 1) == 0);
	CHECK(advfs5_vol_open(&v, path, false) == ADVFS_E_OK && v.hdrs.cut);
	CHECK(advfs5_vol_read(&v, v.nblk - 1U, buf) == ADVFS_E_IO);
	advfs5_vol_close(&v);

	(void)unlink(path);
	printf("test_vol5: %d failed\n", nfail);
	return nfail != 0;
}
