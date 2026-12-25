/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_vol5 -- which volumes have version 5, and their metadata blocks
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods.h"
#include "advfs5_vol.h"
#include "hdr5_vectors.h"

#define SIZE	(8U << 20)

static int fd, nfail;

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
	bool unfinished;

	CHECK(!advfs5_vol_is(fd, &unfinished) && !unfinished);
	put(ADVFS5_HDR_NEAR_POS, 4096, 0);
	CHECK(advfs5_vol_is(fd, &unfinished) && !unfinished);
	/* A good superblock of version 4 counts */
	put_magic(ADVFS5_HDR_POS, MSFS_MAGIC);
	CHECK(!advfs5_vol_is(fd, &unfinished) && !unfinished);
	put_magic(ADVFS5_HDR_POS, ADVFS_MAGIC_V5);
	CHECK(advfs5_vol_is(fd, &unfinished) && !unfinished);
	/* The mark, and the same with a wrong checksum */
	put_magic(ADVFS5_HDR_POS, 0);
	put(ADVFS5_HDR_NEAR_POS, 4096, ADVFS5_HDR_UPGRADING);
	CHECK(!advfs5_vol_is(fd, &unfinished) && unfinished);
	put_magic(ADVFS5_HDR_NEAR_POS + 40U, 1);
	CHECK(advfs5_vol_is(fd, &unfinished) && !unfinished);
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
	advfs5_vol_t v;

	put(ADVFS5_HDR_POS, blk_size, 0);
	CHECK(advfs5_vol_open(&v, path) == ADVFS_E_OK);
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
	CHECK(advfs5_vol_read(&v, v.nblk - 1U, buf) == ADVFS_E_OK);
	CHECK(advfs5_vol_read(&v, v.nblk, buf) == ADVFS_E_SIZE_OVERFLOW);
	advfs5_vol_close(&v);
}

int
main(void)
{
	char path[] = "/tmp/test_vol5.XXXXXX";
	static uint8_t buf[1U << ADVFS5_MAX_BLK_BITS];
	advfs5_vol_t v;

	fd = mkstemp(path);
	if (fd < 0 || ftruncate(fd, (off_t)SIZE) != 0) {
		perror(path);
		return 1;
	}
	CHECK(advfs5_vol_open(&v, path) == ADVFS_E_CORRUPT && v.h == NULL);
	advfs5_vol_close(&v);
	CHECK(advfs5_vol_open(&v, "/nonexistent") == ADVFS_E_IO);
	kinds();
	blocks(path, 4096);
	blocks(path, 16384);
	blocks(path, 65536);
	/* The last block is not there */
	CHECK(ftruncate(fd, (off_t)SIZE - 1) == 0);
	CHECK(advfs5_vol_open(&v, path) == ADVFS_E_OK && v.hdrs.cut);
	CHECK(advfs5_vol_read(&v, v.nblk - 1U, buf) == ADVFS_E_IO);
	advfs5_vol_close(&v);

	(void)unlink(path);
	printf("test_vol5: %d failed\n", nfail);
	return nfail != 0;
}
