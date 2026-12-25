/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_hdrs5 -- which of the copies of a version 5 header is used
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs5_hdrs.h"
#include "hdr5_vectors.h"

#define FAR_POS		(512ULL * ADVFS5_HDR_UNIT)
#define SIZE		(FAR_POS + ADVFS5_HDR_UNIT + 5000U)

static int fd, nfail;

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: line %d: %s\n", __LINE__, #x);		\
		nfail++;						\
	}								\
} while (0)

#define META		64U	/* as in hdr5_base() */
#define META_COPY	70U

static void
put_far(uint64_t pos, uint64_t generation, uint8_t uuid, uint64_t far_pos)
{
	advfs5_hdr_t h;

	hdr5_base(&h);
	h.blk_cnt = ADVFS_W64((FAR_POS + ADVFS5_HDR_UNIT) / 4096U);
	h.log_blk = ADVFS_W64(80);
	h.meta_copy = ADVFS_W64(META_COPY);
	h.log_blk_cnt = ADVFS_W64(512);
	h.far_pos = ADVFS_W64(far_pos);
	h.pos = ADVFS_W64(pos);
	h.generation = ADVFS_W64(generation);
	h.meta_uuid[0] = uuid;
	advfs5_hdr_seal(&h);
	CHECK(pwrite(fd, &h, sizeof(h), (off_t)pos) == (ssize_t)sizeof(h));
}

static void
put(uint64_t pos, uint64_t generation, uint8_t uuid)
{
	put_far(pos, generation, uuid, FAR_POS);
}

/* The first block of the metadata of all these headers, or its copy */
static void
put_block(uint64_t at, uint8_t uuid)
{
	const struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_CELLS, .file = 256, .pos = 1,
	};
	uint8_t blk[4096];
	advfs5_hdr_t h;

	hdr5_base(&h);
	h.meta_uuid[0] = uuid;
	advfs5_blk_init(blk, sizeof(blk), h.meta_uuid, advfs5_addr(1, at),
	    &owner);
	advfs5_blk_seal(blk, sizeof(blk), 5);
	CHECK(pwrite(fd, blk, sizeof(blk), (off_t)at * 4096) ==
	    (ssize_t)sizeof(blk));
}

static void
put_meta(uint8_t uuid)
{
	put_block(META, uuid);
	put_block(META_COPY, uuid);
}

static void
wipe(uint64_t pos)
{
	static const uint8_t zero[4096];

	CHECK(pwrite(fd, zero, sizeof(zero), (off_t)pos) ==
	    (ssize_t)sizeof(zero));
}

/* The place that is used, or -1 */
static int
best(bool same)
{
	advfs5_hdrs_t hs;
	bool ok = advfs5_hdrs_read(fd, SIZE, &hs);

	advfs5_hdrs_print(&hs, stdout);
	CHECK(ok == (hs.best >= 0));
	CHECK(!hs.cut);
	CHECK(advfs5_hdrs_same(&hs) == same);
	return hs.best;
}

/* Whether they contradict each other, and which one is right is clear */
static bool
agree(bool conflict, bool clear)
{
	advfs5_hdrs_t hs;

	return advfs5_hdrs_read(fd, SIZE, &hs) && hs.conflict == conflict &&
	    (!conflict || advfs5_hdrs_clear(&hs) == clear);
}

int
main(void)
{
	char path[] = "/tmp/test_hdrs5.XXXXXX";
	advfs5_hdrs_t hs;
	advfs5_copy_t c;
	uint64_t nerr = 0;

	fd = mkstemp(path);
	if (fd < 0 || unlink(path) != 0 || ftruncate(fd, (off_t)SIZE) != 0) {
		perror(path);
		return 1;
	}
	CHECK(best(false) == -1);
	CHECK(!advfs5_hdrs_search(fd, SIZE, 0, &c, &nerr));

	put_meta(1);
	put(FAR_POS, 7, 1);
	put(ADVFS5_HDR_NEAR_POS, 7, 1);
	put(ADVFS5_HDR_POS, 7, 1);
	CHECK(best(true) == ADVFS5_COPY_MAIN);

	/* A change that was interrupted: far copy, near copy, header */
	put(FAR_POS, 8, 1);
	CHECK(best(false) == ADVFS5_COPY_FAR);
	CHECK(agree(false, false));
	wipe(ADVFS5_HDR_POS);
	CHECK(best(false) == ADVFS5_COPY_FAR);
	put(ADVFS5_HDR_POS, 7, 1);
	put(ADVFS5_HDR_NEAR_POS, 8, 1);
	CHECK(best(false) == ADVFS5_COPY_NEAR);
	CHECK(agree(false, false));
	put(ADVFS5_HDR_POS, 8, 1);
	CHECK(best(true) == ADVFS5_COPY_MAIN);
	/* A copy from before the change */
	put(FAR_POS, 7, 1);
	CHECK(best(false) == ADVFS5_COPY_MAIN);
	CHECK(agree(false, false));

	/* No power cut leaves these.  Two against one is clear, but not against
	 * a newer one. */
	put(FAR_POS, 6, 1);
	CHECK(best(false) == ADVFS5_COPY_MAIN);
	CHECK(agree(true, true));
	put(FAR_POS, 10, 1);
	CHECK(best(false) == ADVFS5_COPY_MAIN);
	CHECK(agree(true, false));
	put(FAR_POS, 8, 1);
	put(ADVFS5_HDR_NEAR_POS, 6, 1);
	CHECK(agree(true, true));
	put(ADVFS5_HDR_POS, 6, 1);
	put(ADVFS5_HDR_NEAR_POS, 8, 1);
	CHECK(best(false) == ADVFS5_COPY_MAIN);
	CHECK(agree(true, false));
	/* The same generation with something else in it */
	put(ADVFS5_HDR_POS, 8, 1);
	put_far(ADVFS5_HDR_NEAR_POS, 8, 1, 0);
	CHECK(best(false) == ADVFS5_COPY_MAIN);
	CHECK(agree(true, true));
	put(FAR_POS, 7, 1);
	CHECK(agree(true, false));
	/* Each is newer by one than the one before it */
	put(ADVFS5_HDR_NEAR_POS, 9, 1);
	put(FAR_POS, 10, 1);
	CHECK(best(false) == ADVFS5_COPY_FAR);
	CHECK(agree(true, false));
	put(FAR_POS, 8, 1);
	put(ADVFS5_HDR_NEAR_POS, 8, 1);
	CHECK(best(true) == ADVFS5_COPY_MAIN);

	/* One copy after the other is lost, and the last one is found although
	 * nothing says where it is */
	wipe(ADVFS5_HDR_POS);
	CHECK(best(false) == ADVFS5_COPY_NEAR);
	wipe(ADVFS5_HDR_NEAR_POS);
	CHECK(best(false) == ADVFS5_COPY_FAR);

	/* What an older file system left there does not count */
	put(FAR_POS, 99, 2);
	put(ADVFS5_HDR_POS, 1, 1);
	CHECK(best(false) == ADVFS5_COPY_MAIN);

	/* Without the header the copy counts that has metadata of its own, also
	 * if it is the older one */
	wipe(ADVFS5_HDR_POS);
	put(ADVFS5_HDR_NEAR_POS, 1, 1);
	CHECK(best(false) == ADVFS5_COPY_NEAR);
	put_meta(2);
	CHECK(best(false) == ADVFS5_COPY_FAR);
	/* One of the two blocks is enough */
	put_block(META, 3);
	CHECK(best(false) == ADVFS5_COPY_FAR);
	put_block(META, 2);
	put_block(META_COPY, 3);
	CHECK(best(false) == ADVFS5_COPY_FAR);
	CHECK(advfs5_hdrs_read(fd, SIZE, &hs) && !hs.unsure &&
	    hs.copy[ADVFS5_COPY_NEAR].other);
	/* Also if it is not where the older one had its far copy */
	put_far(ADVFS5_HDR_NEAR_POS, 1, 1, 0);
	CHECK(best(false) == ADVFS5_COPY_FAR);
	put_far(ADVFS5_HDR_NEAR_POS, 1, 1, FAR_POS - ADVFS5_HDR_UNIT);
	CHECK(best(false) == ADVFS5_COPY_FAR);
	put(ADVFS5_HDR_NEAR_POS, 1, 1);
	/* If none has, one is only good enough to look at */
	put_meta(3);
	CHECK(best(false) == ADVFS5_COPY_NEAR);
	CHECK(advfs5_hdrs_read(fd, SIZE, &hs) && hs.unsure);
	/* But the header always counts */
	put(ADVFS5_HDR_POS, 1, 1);
	CHECK(advfs5_hdrs_read(fd, SIZE, &hs) && !hs.unsure &&
	    hs.best == ADVFS5_COPY_MAIN &&
	    hs.copy[ADVFS5_COPY_MAIN].meta[0].state == ADVFS5_BLK_UUID);

	wipe(ADVFS5_HDR_NEAR_POS);

	/* An image in a file of the volume is in another place than it says */
	put(ADVFS5_HDR_POS, 9, 3);
	CHECK(advfs5_hdrs_read(fd, SIZE, &hs));
	CHECK(pwrite(fd, &hs.copy[0].h, sizeof(hs.copy[0].h),
	    20 * (off_t)ADVFS5_HDR_UNIT) == (ssize_t)sizeof(hs.copy[0].h));
	CHECK(advfs5_hdrs_search(fd, SIZE, 0, &c, &nerr) &&
	    c.pos == ADVFS5_HDR_POS);
	CHECK(advfs5_hdrs_search(fd, SIZE, c.pos + 1U, &c, &nerr) &&
	    c.pos == FAR_POS);
	CHECK(!advfs5_hdrs_search(fd, SIZE, c.pos + 1U, &c, &nerr));
	CHECK(nerr == 0);

	/* The volume does not fit on the device */
	CHECK(advfs5_hdrs_read(fd, FAR_POS, &hs) && hs.cut);

	/* Reading fails */
	close(fd);
	CHECK(!advfs5_hdrs_read(fd, SIZE, &hs) && hs.copy[0].err != 0);
	(void)advfs5_hdrs_search(fd, 1U << 20, 0, &c, &nerr);
	CHECK(nerr == 16);

	printf("test_hdrs5: %d failed\n", nfail);
	return nfail != 0;
}
