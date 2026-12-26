/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_jrnl5 -- the log of version 5 in an image, and what the tools say of it
 *
 * test_log5 has the damaged logs, here are the volumes around them.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs5_jrnl.h"
#include "hdr5_vectors.h"

#define BLK		4096U
#define NBLK		2048U
#define LOG_BLK		256U
#define LOG_CNT		256U
#define META		600U	/* a block that the log changes */

static char path[2][32] = {
	"/tmp/test_jrnl5.XXXXXX", "/tmp/test_jrnl5.XXXXXX"
};
static int fd[2], nfail;
static struct advfs5_log_geo geo;
static uint8_t want[BLK];
static char out[65536];

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: line %d: %s\n", __LINE__, #x);		\
		nfail++;						\
	}								\
} while (0)

static void
put(int f, uint64_t pos, const void *buf, size_t len)
{
	CHECK(pwrite(f, buf, len, (off_t)pos) == (ssize_t)len);
}

/* The header of volume vd of two */
static void
put_hdr(uint32_t vd)
{
	advfs5_hdr_t h;

	hdr5_base(&h);
	h.vd_index = ADVFS_W16(vd);
	h.blk_cnt = ADVFS_W64((uint64_t)NBLK);
	h.log_blk = ADVFS_W64(vd == 1 ? (uint64_t)LOG_BLK : 0);
	h.log_blk_cnt = ADVFS_W64(vd == 1 ? (uint64_t)LOG_CNT : 0);
	h.meta_blk = ADVFS_W64((uint64_t)META);
	h.meta_copy = ADVFS_W64(META + 1ULL);
	h.far_pos = ADVFS_W64((uint64_t)(NBLK - 16U) * BLK);
	advfs5_hdr_seal(&h);
	put(fd[vd - 1U], ADVFS5_HDR_POS, &h, sizeof(h));
	memcpy(geo.uuid, h.meta_uuid, sizeof(geo.uuid));
}

static void
put_seg(struct advfs5_log_build *b, uint8_t **page, struct advfs5_log_seg *s)
{
	uint32_t i;

	CHECK(advfs5_log_finish(b, &geo, 3, s));
	for (i = 0; i < s->pages; i++)
		put(fd[0], (uint64_t)LOG_BLK * BLK + advfs5_log_ring_off(&geo,
		    (s->pos + i) % geo.ring), page[i], ADVFS5_LOG_PGSZ);
}

/*
 * Segment 1 is empty, 2 has a whole block of volume vd, blk, and 3 a change of
 * it.  clean is for the anchors, whose tail is segment 1.
 */
static void
put_log(uint32_t vd, uint64_t blk, bool clean)
{
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_CELLS, .file = 256, .pos = 7,
	};
	struct advfs5_log_anchor a = {
		.generation = 4, .epoch = 3, .tail_seq = 1, .durable_seq = 2,
		.tail_pos = 252, .clean = clean,
	};
	struct advfs5_log_seg s = { .seq = 1, .pos = 252 };
	uint8_t sector[512], *page[4];
	struct advfs5_log_build b;
	uint32_t i;

	geo.unit = 1;
	geo.ring = LOG_CNT - 2U;
	geo.max_seg = 32;
	geo.max_flight = 4;
	for (i = 0; i < 4; i++) {
		page[i] = malloc(ADVFS5_LOG_PGSZ);
		CHECK(page[i] != NULL);
	}
	for (i = 0; i < 2; i++) {
		advfs5_log_anchor_fill(sector, &geo, (int)i, &a);
		put(fd[0], (uint64_t)LOG_BLK * BLK +
		    advfs5_log_anchor_off(&geo, (int)i), sector,
		    sizeof(sector));
	}
	advfs5_log_begin(&b, page, 4);
	put_seg(&b, page, &s);

	advfs5_blk_init(want, BLK, geo.uuid, advfs5_addr(vd, blk), &owner);
	memset(want + 200, 0x11, 1000);
	s = (struct advfs5_log_seg){ .seq = 2, .durable_seq = 1,
		.first_txn = 1, .last_txn = 5, .prev_crc = s.crc, .pos = 253 };
	advfs5_log_begin(&b, page, 4);
	CHECK(advfs5_log_add_whole(&b, vd, blk, want, BLK));
	put_seg(&b, page, &s);
	CHECK(s.pages == 2);

	memset(want + 400, 0x22, 16);
	s = (struct advfs5_log_seg){ .seq = 3, .durable_seq = 2,
		.first_txn = 6, .last_txn = 6, .prev_crc = s.crc, .pos = 1 };
	advfs5_log_begin(&b, page, 4);
	CHECK(advfs5_log_add_piece(&b, vd, blk, 2, 400, want + 400, 16));
	put_seg(&b, page, &s);
	for (i = 0; i < 4; i++)
		free(page[i]);
}

/* Run a tool with these volumes, it has to exit with rc and print text */
static void
tool(int line, const char *cmd, int rc, const char *text)
{
	size_t n, len = 0;
	char buf[1024];
	FILE *f;
	int st;

	snprintf(buf, sizeof(buf), "one=%s two=%s; db='%s' replay='%s'; "
	    "fault='%s'; exec 2>&1; %s", path[0], path[1], ADVFSDB_PATH,
	    REPLAY_PATH, FAULT_PATH, cmd);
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
	    strstr(out, text) == NULL) {
		printf("FAIL: line %d: %s: status %d, no \"%s\" in\n%s\n",
		    line, cmd, st, text, out);
		nfail++;
	}
}

#define TOOL(cmd, rc, text)	tool(__LINE__, cmd, rc, text)

static void
library(void)
{
	advfs5_dev_t v[2];
	const advfs5_jblk_t *b = NULL;
	advfs5_jrnl_t j;
	uint32_t i;

	CHECK(advfs5_vol_open(&v[0], path[1], false) == ADVFS_E_OK);
	CHECK(advfs5_vol_open(&v[1], path[0], false) == ADVFS_E_OK);
	CHECK(advfs5_jrnl_load(&j, v, 1) == ADVFS_E_NOENT);
	CHECK(advfs5_jrnl_load(&j, v, 2) == ADVFS_E_OK);
	CHECK(j.state == ADVFS5_LOG_OK && j.replay == ADVFS5_LOG_OK);
	CHECK(j.scan.last.seq == 3 && j.nblk == 1 && !j.missing);
	for (i = 0; b == NULL && i < 65536; i++)
		b = j.hash[i];
	CHECK(b != NULL && b->vd == 2 && b->blk == META && b->b.base == 2 &&
	    b->b.last == 3 && memcmp(b->b.data, want, BLK) == 0);
	CHECK(advfs5_jrnl_blocks(&j, false, stdout));
	advfs5_jrnl_free(&j);
	advfs5_vol_close(&v[0]);
	/* The same volume twice */
	CHECK(advfs5_vol_open(&v[0], path[0], false) == ADVFS_E_OK);
	CHECK(advfs5_jrnl_load(&j, v, 2) == ADVFS_E_CORRUPT);
	advfs5_vol_close(&v[0]);
	advfs5_vol_close(&v[1]);
}

/* The block of the log is in its place on volume vd, and the log is clean and
 * has only segment seq */
static void
in_place(uint32_t vd, unsigned int seq)
{
	char text[128];
	const advfs5_blk_t *h;
	uint8_t buf[BLK];

	CHECK(pread(fd[vd - 1U], buf, BLK, (off_t)META * BLK) == BLK);
	h = (const void *)buf;
	CHECK(advfs5_blk_check(buf, BLK, geo.uuid, advfs5_addr(vd, META),
	    NULL) == ADVFS5_BLK_OK && ADVFS_R64(h->seq) == 3);
	CHECK(memcmp(buf + sizeof(*h), want + sizeof(*h), BLK - sizeof(*h)) ==
	    0);
	snprintf(text, sizeof(text), "epoch %u, tail is segment %u at page %u, "
	    "durable up to %u, clean\n", seq, seq, seq - 2U, seq);
	TOOL("$replay -V $two $one scan", 0, text);
	CHECK(strstr(out, "the same") != NULL &&
	    strstr(out, "1 segments in use, 0 blocks") != NULL);
	/* Then nothing is written any more */
	TOOL("cp $one $one.old; $replay -V $two $one replay && "
	    "cmp $one $one.old && rm $one.old && echo same", 0,
	    "log is clean\nsame");
}

static void
replays(void)
{
	static const uint8_t zero[BLK], bad = 0x5A;
	uint32_t vd, k, n;
	char cmd[256];
	advfs5_hdr_t h;

	for (vd = 1; vd <= 2; vd++) {
		/* A power cut at each write, and then once more */
		for (n = 0, k = 1; k < 20; k++) {
			put_log(vd, META, false);
			put(fd[vd - 1U], (uint64_t)META * BLK, zero, BLK);
			snprintf(cmd, sizeof(cmd), "LD_PRELOAD=$fault "
			    "FAULT_WRITE=%u $replay -V $two $one replay; "
			    "echo status $?", k);
			TOOL(cmd, 0, "status ");
			if (strstr(out, "status 0\n") != NULL)
				break;
			CHECK(strstr(out, "status 99\n") != NULL);
			TOOL("$replay -V $two $one verify", 0, "verify: OK");
			TOOL("$replay -V $two $one replay", 0, "log is clean");
			n += strstr(out, "1 blocks written") != NULL;
			/* The new epoch was there, but only one anchor */
			in_place(vd, k == 6 ? 5 : 4);
		}
		/* Two anchors, a block, a segment, two anchors */
		CHECK(k == 7);
		CHECK(n == 5);
		in_place(vd, 4);
	}

	put_log(2, META, false);
	TOOL("$replay $one replay --dry-run", 1, "is not given");
	TOOL("cp $one $one.old; $replay $one replay", 1, "is not given");
	TOOL("cmp $one $one.old && echo same", 0, "same");
	/* A wrong mark: the block is not there */
	put_log(1, META, true);
	put(fd[0], (uint64_t)META * BLK, zero, BLK);
	TOOL("$replay -V $two $one replay", 0, "1 blocks written");
	in_place(1, 4);

	/* Without its header a volume is only read */
	put_log(1, META, false);
	put_hdr(1);
	CHECK(pread(fd[0], &h, sizeof(h), ADVFS5_HDR_POS) ==
	    (ssize_t)sizeof(h));
	h.pos = ADVFS_W64((uint64_t)ADVFS5_HDR_NEAR_POS);
	advfs5_hdr_seal(&h);
	put(fd[0], ADVFS5_HDR_NEAR_POS, &h, sizeof(h));
	put(fd[0], ADVFS5_HDR_POS, &bad, 1);
	TOOL("cp $one $one.old; $replay $one replay", 1, "header of a volume");
	h.pos = ADVFS_W64((uint64_t)ADVFS5_HDR_POS);
	h.log_incompat = ADVFS_W64(1ULL);
	advfs5_hdr_seal(&h);
	TOOL("cmp $one $one.old && echo same", 0, "same");
	put(fd[0], ADVFS5_HDR_POS, &h, sizeof(h));
	h.pos = ADVFS_W64((uint64_t)ADVFS5_HDR_NEAR_POS);
	advfs5_hdr_seal(&h);
	put(fd[0], ADVFS5_HDR_NEAR_POS, &h, sizeof(h));
	TOOL("cp $one $one.old; $replay $one replay", 1, "features");
	TOOL("cmp $one $one.old && rm $one.old && echo same", 0, "same");
	put(fd[0], ADVFS5_HDR_NEAR_POS, zero, sizeof(h));
	put_hdr(1);

	/* It says so if a copy of the header is missing or older */
	TOOL("$replay $one scan", 0, "copies are not the same");
	CHECK(pread(fd[0], &h, sizeof(h), ADVFS5_HDR_POS) ==
	    (ssize_t)sizeof(h));
	h.pos = ADVFS_W64((uint64_t)ADVFS5_HDR_NEAR_POS);
	advfs5_hdr_seal(&h);
	put(fd[0], ADVFS5_HDR_NEAR_POS, &h, sizeof(h));
	h.pos = h.far_pos;
	advfs5_hdr_seal(&h);
	put(fd[0], ADVFS_R64(h.far_pos), &h, sizeof(h));
	TOOL("$replay $one scan", 0, "");
	CHECK(strstr(out, "copies") == NULL);
	/* A clean log does not mean that all is well */
	TOOL("$replay $one replay", 0, "log is clean");
	put(fd[0], ADVFS5_HDR_POS, zero, 512);
	TOOL("$replay $one replay", 0, "the header is damaged, and the volume "
	    "cannot be mounted");
	CHECK(strstr(out, "log is clean") != NULL);
	/* The metadata that the copy leads to is not there */
	CHECK(strstr(out, "fsck_advfs -y") == NULL);
	put_hdr(1);
	h.generation = ADVFS_W64(ADVFS_R64(h.generation) - 1U);
	advfs5_hdr_seal(&h);
	put(fd[0], ADVFS_R64(h.far_pos), &h, sizeof(h));
	TOOL("$replay $one scan", 0, "copies are not the same");
	put(fd[0], ADVFS5_HDR_NEAR_POS, zero, sizeof(h));
	put(fd[0], ADVFS_R64(h.far_pos), zero, sizeof(h));
}

int
main(void)
{
	static const uint8_t bad = 0x5A;
	/* The header, the log, the far copy, and behind the end */
	static const uint64_t wrong[] = { 32, LOG_BLK, LOG_BLK + LOG_CNT - 1U,
	    NBLK - 16U, NBLK - 1U, NBLK };
	char cmd[256];
	size_t i;

	for (i = 0; i < 2; i++) {
		fd[i] = mkstemp(path[i]);
		if (fd[i] < 0 || ftruncate(fd[i], (off_t)NBLK * BLK) != 0) {
			perror(path[i]);
			return 1;
		}
		put_hdr((uint32_t)i + 1U);
	}

	put_log(2, META, false);
	library();
	TOOL("$replay -V $two $one verify", 0, "verify: OK");
	CHECK(strstr(out, "not given") == NULL);
	TOOL("$replay $one verify", 0, "not given");
	TOOL("$replay $two scan", 1, "volume 1");
	TOOL("$db $two log", 1, "volume 1");

	put_log(1, META, false);
	TOOL("cp $one $one.old; $db $one log", 0, "log: 3 segments in use, 1 "
	    "blocks to write\n");
	CHECK(strstr(out, "anchor B: generation 4") != NULL ||
	    strstr(out, "anchor B: the same") != NULL);
	CHECK(strstr(out, "segment 2: page 253, 2 pages, 1 records, "
	    "transactions 1 to 5, durable up to 1\n") != NULL);
	CHECK(strstr(out, "volume 1 block 600: segments 2 to 3, ") != NULL);
	TOOL("$replay $one scan", 0, "segment 3: page 1, 1 pages");
	TOOL("$replay $one dump", 0, "block 600");
	TOOL("$replay $one replay --dry-run", 0, "block 600");
	TOOL("$replay $one replay --to-lsn 3", 2, "--to-lsn");
	TOOL("cmp $one $one.old && rm $one.old && echo same", 0, "same");
	put_log(1, META, true);
	TOOL("$db $one log", 0, "although");

	replays();
	for (i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
		put_log(1, wrong[i], false);
		TOOL("$db $one log", 1, "cannot hold metadata");
		TOOL("$replay $one verify", 1, "verify: FAIL");
		TOOL("$replay $one replay", 1, "nothing was written");
	}

	/* Page 1 of the ring, with segment 3, cannot be read.  Only if the drive
	 * says so the log ends in front of it. */
	put_log(1, META, false);
	snprintf(cmd, sizeof(cmd), "LD_PRELOAD=$fault FAULT_PAGE=%u "
	    "FAULT_ERRNO=%d $replay $one verify", (LOG_BLK + 2U) / 2U,
	    ENODATA);
	TOOL(cmd, 0, "log: 2 segments in use");
	CHECK(strstr(out, "log: page 1 (byte 1056768) cannot be read") !=
	    NULL);
	snprintf(cmd, sizeof(cmd), "LD_PRELOAD=$fault FAULT_PAGE=%u "
	    "$replay $one replay", (LOG_BLK + 2U) / 2U);
	TOOL(cmd, 1, "says nothing about the log");
	CHECK(strstr(out, "nothing was written") != NULL);

	/* The end is torn, then something that was durable is damaged */
	put_log(1, META, false);
	put(fd[0], (uint64_t)LOG_BLK * BLK + advfs5_log_ring_off(&geo, 1) +
	    100U, &bad, 1);
	TOOL("$replay $one verify", 0, "log: 2 segments in use");
	put(fd[0], (uint64_t)LOG_BLK * BLK + advfs5_log_ring_off(&geo, 0) +
	    100U, &bad, 1);
	TOOL("$replay $one verify", 1, "segment 1 is the last one");
	put(fd[0], (uint64_t)LOG_BLK * BLK, &bad, 1);
	TOOL("$db $one log", 1, "anchor A: not valid");
	put(fd[0], (uint64_t)LOG_BLK * BLK + advfs5_log_anchor_off(&geo, 1),
	    &bad, 1);
	TOOL("$db $one log", 1, "no valid anchor");
	TOOL("$replay $one replay --dry-run", 1, "no valid anchor");

	(void)unlink(path[0]);
	(void)unlink(path[1]);
	printf("test_jrnl5: %d failed\n", nfail);
	return nfail != 0;
}
