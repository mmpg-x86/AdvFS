/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_mkfs -- Stage 1 gate unit test
 *
 * Creates a 64 MiB AdvFS image using mkfs_advfs, then validates the
 * on-disk structures directly by pread()ing the image.
 * All block numbers are in ADVFS_PGSZ (8192-byte) units, so the byte
 * offset for block N is N * ADVFS_PGSZ.
 *
 * Test groups:
 *   1. Image geometry
 *   2. Fake superblock  (block 16, byte offset 16*8192)
 *   3. RBMT page 0      (block 32, byte offset 32*8192)
 *   4. Volume attributes record in RBMT
 *   5. Tag directory page (navigate via RBMT cell 2 extent)
 *   6. Default fileset entry (navigate via tagdir slot 1)
 *   7. Arguments
 *   8. A journal from mkfs
 *
 * Exits 0 (pass) or 1 (fail).
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "advfs/ods.h"
#include "advfs/ods_validate.h"
#include "advfs/advfs_errno.h"

#ifndef MKFS_PATH
#define MKFS_PATH "../../tools/mkfs/mkfs_advfs"
#endif

static char image[] = "/tmp/test_mkfs.XXXXXX";	/* $IMG for system() */
#define TEST_SIZE_BYTES	(64ULL * 1024ULL * 1024ULL)

/* Byte offset for an ADVFS block number (block numbers are PGSZ units) */
#define BLK_OFF(blk)	((off_t)(blk) * (off_t)ADVFS_PGSZ)

static int failures = 0;

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static void
check_fail(const char *msg)
{
	fprintf(stderr, "  FAIL: %s\n", msg);
	failures++;
}

static int
run_mkfs(void)
{
	pid_t pid;
	int status;

	pid = fork();
	if (pid < 0) { perror("fork"); return -1; }
	if (pid == 0) {
		execl(MKFS_PATH, "mkfs_advfs",
		    "-s", "64m", "-b", "8192",
		    "-d", "testdom", "-f", "default",
		    image, (char *)NULL);
		perror("execl " MKFS_PATH);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0) { perror("waitpid"); return -1; }
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "test_mkfs: mkfs_advfs exited %d\n",
		    WEXITSTATUS(status));
		return -1;
	}
	return 0;
}

static int
read_blk(int fd, uint32_t blk, void *buf, size_t sz)
{
	ssize_t n = pread(fd, buf, sz, BLK_OFF(blk));
	if (n < 0 || (size_t)n != sz) {
		fprintf(stderr, "  pread blk %u @ byte %lld failed\n",
		    blk, (long long)BLK_OFF(blk));
		return -1;
	}
	return 0;
}

/*
 * find_record -- scan an mcell's bsMR0 for a record of type `want'.
 * Returns pointer to the body (past the 4-byte header), or NULL.
 */
static const void *
find_record(const advfs_mcell_t *mc, uint8_t want)
{
	const uint8_t *p   = mc->bsMR0;
	const uint8_t *end = mc->bsMR0 + ADVFS_BSC_R_SZ;
	advfs_mcell_rec_t hdr;

	while (p + sizeof(hdr) <= end) {
		memcpy(&hdr, p, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL)
			break;
		if (hdr.bCnt < (uint16_t)sizeof(hdr))
			break;
		if (hdr.type == want)
			return p + sizeof(hdr);
		p += ((size_t)hdr.bCnt + 3U) & ~3U;
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Test group 1: image geometry                                       */
/* ------------------------------------------------------------------ */
static void
test_group1(int fd)
{
	struct stat st;
	uint8_t sample[512];
	ssize_t n;
	int all_zero;
	size_t i;

	fprintf(stderr, "Group 1: image geometry\n");

	if (fstat(fd, &st) != 0) {
		check_fail("fstat failed");
		return;
	}
	if ((uint64_t)st.st_size != TEST_SIZE_BYTES) {
		fprintf(stderr, "  FAIL: size=%lld expected %llu\n",
		    (long long)st.st_size,
		    (unsigned long long)TEST_SIZE_BYTES);
		failures++;
	} else {
		fprintf(stderr, "  PASS: file size %llu bytes\n",
		    (unsigned long long)TEST_SIZE_BYTES);
	}

	/* Read first 512 bytes at block 16 (should have data) */
	n = pread(fd, sample, sizeof(sample), BLK_OFF(MSFS_FAKE_SB_BLK));
	if (n < 0) {
		check_fail("pread block 16 failed");
		return;
	}
	all_zero = 1;
	for (i = 0; i < (size_t)n; i++) {
		if (sample[i] != 0) { all_zero = 0; break; }
	}
	if (all_zero)
		check_fail("block 16 is all zeros (mkfs wrote nothing there)");
	else
		fprintf(stderr, "  PASS: block 16 is not all-zero\n");
}

/* ------------------------------------------------------------------ */
/* Test group 2: fake superblock                                      */
/* ------------------------------------------------------------------ */
static void
test_group2(int fd, uint8_t page[ADVFS_PGSZ])
{
	const advfs_domain_root_t *root;
	const advfs_vol_member_t  *member;
	uint32_t magic_at_1372;
	uint32_t computed_crc;

	fprintf(stderr, "Group 2: fake superblock (block %u @ byte %lld)\n",
	    MSFS_FAKE_SB_BLK, (long long)BLK_OFF(MSFS_FAKE_SB_BLK));

	if (read_blk(fd, MSFS_FAKE_SB_BLK, page, ADVFS_PGSZ) != 0) {
		check_fail("read block 16 failed");
		return;
	}

	/* MSFS_MAGIC at MSFS_MAGIC_OFFSET (1372) */
	memcpy(&magic_at_1372, &page[MSFS_MAGIC_OFFSET], 4);
	if (magic_at_1372 != MSFS_MAGIC) {
		fprintf(stderr,
		    "  FAIL: MSFS_MAGIC at offset 1372: got 0x%08X want 0x%08X\n",
		    magic_at_1372, MSFS_MAGIC);
		failures++;
	} else {
		fprintf(stderr,
		    "  PASS: MSFS_MAGIC at byte %lld+1372\n",
		    (long long)BLK_OFF(MSFS_FAKE_SB_BLK));
	}

	/* domain_root at ADVFS_DOMAIN_ROOT_OFF (0) */
	root = (const advfs_domain_root_t *)(const void *)
	    &page[ADVFS_DOMAIN_ROOT_OFF];

	if (root->magic != MSFS_MAGIC) {
		fprintf(stderr, "  FAIL: domain_root.magic=0x%08X\n",
		    root->magic);
		failures++;
	} else {
		fprintf(stderr, "  PASS: domain_root.magic=0x%08X\n",
		    root->magic);
	}

	if (root->ods_version < FIRST_VALID_FS_VERSION ||
	    root->ods_version > LAST_VALID_FS_VERSION) {
		fprintf(stderr, "  FAIL: domain_root.ods_version=%u\n",
		    root->ods_version);
		failures++;
	} else {
		fprintf(stderr, "  PASS: domain_root.ods_version=%u (valid)\n",
		    root->ods_version);
	}

	if (root->rbmt_blk != MSFS_RESERVED_BLKS) {
		fprintf(stderr,
		    "  FAIL: domain_root.rbmt_blk=%u want %u\n",
		    root->rbmt_blk, MSFS_RESERVED_BLKS);
		failures++;
	} else {
		fprintf(stderr, "  PASS: domain_root.rbmt_blk=%u\n",
		    root->rbmt_blk);
	}

	if (root->vd_count != 1) {
		fprintf(stderr, "  FAIL: domain_root.vd_count=%u want 1\n",
		    root->vd_count);
		failures++;
	} else {
		fprintf(stderr, "  PASS: domain_root.vd_count=1\n");
	}

	computed_crc = advfs_crc32c(root,
	    offsetof(advfs_domain_root_t, crc32c));
	if (root->crc32c != computed_crc) {
		fprintf(stderr,
		    "  FAIL: domain_root CRC32C stored=0x%08X computed=0x%08X\n",
		    root->crc32c, computed_crc);
		failures++;
	} else {
		fprintf(stderr, "  PASS: domain_root CRC32C valid\n");
	}

	/* vol_member[0] at ADVFS_VOL_MEMBER_TBL_OFF (64) */
	member = (const advfs_vol_member_t *)(const void *)
	    &page[ADVFS_VOL_MEMBER_TBL_OFF];

	if (member->vdIndex != 1) {
		fprintf(stderr, "  FAIL: vol_member.vdIndex=%u want 1\n",
		    member->vdIndex);
		failures++;
	} else {
		fprintf(stderr, "  PASS: vol_member.vdIndex=1\n");
	}

	if (member->vdBlkCnt == 0) {
		check_fail("vol_member.vdBlkCnt == 0");
	} else {
		fprintf(stderr, "  PASS: vol_member.vdBlkCnt=%u\n",
		    member->vdBlkCnt);
	}

	if (member->state > ADVFS_VD_STATE_MAX) {
		fprintf(stderr,
		    "  FAIL: vol_member.state=%u > ADVFS_VD_STATE_MAX=%u\n",
		    member->state, ADVFS_VD_STATE_MAX);
		failures++;
	} else {
		fprintf(stderr, "  PASS: vol_member.state=%u\n",
		    member->state);
	}
}

/* ------------------------------------------------------------------ */
/* Test group 3: RBMT page                                            */
/* ------------------------------------------------------------------ */
static void
test_group3(const advfs_bmt_page_t *rbmt)
{
	uint32_t in_use;

	fprintf(stderr, "Group 3: RBMT page (block %u @ byte %lld)\n",
	    MSFS_RESERVED_BLKS, (long long)BLK_OFF(MSFS_RESERVED_BLKS));

	if (rbmt->megaVersion < FIRST_VALID_FS_VERSION ||
	    rbmt->megaVersion > LAST_VALID_FS_VERSION) {
		fprintf(stderr, "  FAIL: RBMT.megaVersion=%u\n",
		    rbmt->megaVersion);
		failures++;
	} else {
		fprintf(stderr, "  PASS: RBMT.megaVersion=%u\n",
		    rbmt->megaVersion);
	}

	if (rbmt->freeMcellCnt >= ADVFS_BSPG_CELLS) {
		fprintf(stderr,
		    "  FAIL: RBMT.freeMcellCnt=%u >= BSPG_CELLS=%u\n",
		    rbmt->freeMcellCnt, ADVFS_BSPG_CELLS);
		failures++;
	} else {
		fprintf(stderr, "  PASS: RBMT.freeMcellCnt=%u\n",
		    rbmt->freeMcellCnt);
	}

	/* Cell 0 is BFM_RBMT; its nextVdIndex chains to cell 6 */
	if (rbmt->bsMCA[0].nextVdIndex == 0 &&
	    rbmt->bsMCA[0].nextMCId.cell == 0 &&
	    rbmt->bsMCA[0].nextMCId.page == 0) {
		/* nextVdIndex==0 with empty chain is wrong: cell 0
		 * should have nextVdIndex=1 pointing to its extent chain */
		fprintf(stderr,
		    "  FAIL: RBMT cell 0 nextVdIndex=0 and chain nil\n");
		failures++;
	} else {
		fprintf(stderr,
		    "  PASS: RBMT cell 0 has non-nil chain info\n");
	}

	/* At least 7 mcells in use (reserved cells 0-6) */
	in_use = (ADVFS_BSPG_CELLS - 1U) - rbmt->freeMcellCnt;
	if (in_use < 7U) {
		fprintf(stderr,
		    "  FAIL: only %u cells in use, want >= 7\n", in_use);
		failures++;
	} else {
		fprintf(stderr,
		    "  PASS: %u cells in use (>= 7 reserved)\n", in_use);
	}
}

/* ------------------------------------------------------------------ */
/* Test group 4: volume attributes record                             */
/* ------------------------------------------------------------------ */
static void
test_group4(const advfs_bmt_page_t *rbmt)
{
	uint32_t cell;
	const advfs_vol_attr_t *va;

	fprintf(stderr, "Group 4: BSR_VD_ATTR in RBMT\n");

	/* Scan cells 0-6 for BSR_VD_ATTR (lives in cell 6, BFM_RBMT_EXT) */
	va = NULL;
	for (cell = 0; cell < 7U; cell++) {
		const void *body = find_record(&rbmt->bsMCA[cell],
		    ADVFS_BSR_VD_ATTR);
		if (body != NULL) {
			va = (const advfs_vol_attr_t *)(const void *)body;
			fprintf(stderr, "  found BSR_VD_ATTR in cell %u\n",
			    cell);
			break;
		}
	}

	if (va == NULL) {
		check_fail("BSR_VD_ATTR not found in RBMT cells 0-6");
		return;
	}

	if (va->vdIndex != 1) {
		fprintf(stderr, "  FAIL: vol_attr.vdIndex=%u want 1\n",
		    va->vdIndex);
		failures++;
	} else {
		fprintf(stderr, "  PASS: vol_attr.vdIndex=1\n");
	}

	if (va->vdBlkCnt == 0) {
		check_fail("vol_attr.vdBlkCnt == 0");
	} else {
		fprintf(stderr, "  PASS: vol_attr.vdBlkCnt=%u\n",
		    va->vdBlkCnt);
	}

	if (va->state > ADVFS_VD_STATE_MAX) {
		fprintf(stderr, "  FAIL: vol_attr.state=%u > max\n",
		    va->state);
		failures++;
	} else {
		fprintf(stderr, "  PASS: vol_attr.state=%u\n", va->state);
	}
}

/* ------------------------------------------------------------------ */
/* Test group 5: tag directory page                                   */
/* ------------------------------------------------------------------ */
static void
test_group5(int fd, const advfs_bmt_page_t *rbmt, uint32_t *out_tag_blk)
{
	const advfs_extent_rec_t *xr;
	uint32_t tag_blk;
	advfs_tdir_pg_t tdir;

	fprintf(stderr, "Group 5: tag directory page\n");
	*out_tag_blk = 0;

	/* Navigate: RBMT cell 2 (BFM_BFSDIR) BSR_XTNTS -> tag_blk */
	xr = (const advfs_extent_rec_t *)(const void *)
	    find_record(&rbmt->bsMCA[2], ADVFS_BSR_XTNTS);
	if (xr == NULL) {
		check_fail("no BSR_XTNTS in RBMT cell 2");
		return;
	}
	if (xr->firstXtnt.xCnt < 1U) {
		check_fail("RBMT cell 2 xCnt < 1");
		return;
	}
	tag_blk = xr->firstXtnt.bsXA[0].vdBlk;
	fprintf(stderr, "  tagdir at block %u (byte %lld)\n",
	    tag_blk, (long long)BLK_OFF(tag_blk));

	if (read_blk(fd, tag_blk, &tdir, sizeof(tdir)) != 0) {
		check_fail("read tagdir page failed");
		return;
	}

	/* Validate header */
	if (advfs_tdir_pg_hdr_validate(&tdir.tpPgHdr) != ADVFS_E_OK) {
		check_fail("tagdir header validate failed");
	} else {
		fprintf(stderr, "  PASS: tagdir header valid\n");
	}

	/* nextFreeMap must be > 0 (slots are available) */
	if (tdir.tpPgHdr.nextFreeMap == 0) {
		check_fail("tagdir.nextFreeMap == 0 (page full at mkfs?)");
	} else {
		fprintf(stderr, "  PASS: nextFreeMap=%u\n",
		    tdir.tpPgHdr.nextFreeMap);
	}

	/* numAllocTMaps == 2 (default fileset + root dir slots allocated) */
	if (tdir.tpPgHdr.numAllocTMaps != 2) {
		fprintf(stderr,
		    "  FAIL: numAllocTMaps=%u want 2\n",
		    tdir.tpPgHdr.numAllocTMaps);
		failures++;
	} else {
		fprintf(stderr, "  PASS: numAllocTMaps=2\n");
	}

	/* Slot 0 is the free-list anchor: freeListHead > 0 */
	if (tdir.tMapA[0].u.anchor.freeListHead == 0) {
		check_fail("tagdir slot 0 anchor.freeListHead == 0");
	} else {
		fprintf(stderr,
		    "  PASS: slot 0 anchor.freeListHead=%u\n",
		    tdir.tMapA[0].u.anchor.freeListHead);
	}

	/* Slot 1 must be in-use (default fileset) */
	if ((tdir.tMapA[1].u.inuse.seqNo & ADVFS_TD_IN_USE) == 0) {
		check_fail("tagdir slot 1 is not in-use");
	} else {
		fprintf(stderr, "  PASS: slot 1 in-use (seqNo=0x%04X)\n",
		    tdir.tMapA[1].u.inuse.seqNo);
	}

	*out_tag_blk = tag_blk;
}

/* ------------------------------------------------------------------ */
/* Test group 6: default fileset entry                                */
/* ------------------------------------------------------------------ */
static void
test_group6(int fd, const advfs_bmt_page_t *rbmt, uint32_t tag_blk)
{
	const advfs_extent_rec_t *xr;
	uint32_t bmt_blk;
	advfs_tdir_pg_t tdir;
	advfs_mcell_id_t mcid;
	uint16_t vd_idx;
	advfs_bmt_page_t bmt_pg;
	const advfs_fileset_entry_t *fs;

	fprintf(stderr, "Group 6: default fileset entry\n");

	if (tag_blk == 0) {
		check_fail("tag_blk == 0 (group 5 failed, cannot navigate)");
		return;
	}

	if (read_blk(fd, tag_blk, &tdir, sizeof(tdir)) != 0) {
		check_fail("re-read tagdir failed");
		return;
	}

	if ((tdir.tMapA[1].u.inuse.seqNo & ADVFS_TD_IN_USE) == 0) {
		check_fail("tagdir slot 1 not in-use");
		return;
	}

	vd_idx = tdir.tMapA[1].u.inuse.vdIndex;
	mcid   = tdir.tMapA[1].u.inuse.bfMCId;
	fprintf(stderr, "  slot 1 -> vdIndex=%u BMT page=%u cell=%u\n",
	    vd_idx, mcid.page, mcid.cell);

	if (vd_idx != 1) {
		fprintf(stderr, "  FAIL: slot 1 vdIndex=%u want 1\n",
		    vd_idx);
		failures++;
		return;
	}

	/* Navigate: RBMT cell 4 (BFM_BMT) BSR_XTNTS -> bmt_blk */
	xr = (const advfs_extent_rec_t *)(const void *)
	    find_record(&rbmt->bsMCA[4], ADVFS_BSR_XTNTS);
	if (xr == NULL) {
		check_fail("no BSR_XTNTS in RBMT cell 4 (BFM_BMT)");
		return;
	}
	bmt_blk = xr->firstXtnt.bsXA[0].vdBlk;
	fprintf(stderr, "  BMT at block %u (byte %lld)\n",
	    bmt_blk, (long long)BLK_OFF(bmt_blk));

	/* Read BMT page mcid.page (each BMT page is 1 block = ADVFS_PGSZ) */
	if (read_blk(fd, bmt_blk + mcid.page, &bmt_pg, sizeof(bmt_pg)) != 0) {
		check_fail("read BMT page failed");
		return;
	}

	if (mcid.cell >= ADVFS_BSPG_CELLS) {
		fprintf(stderr, "  FAIL: mcid.cell=%u >= BSPG_CELLS=%u\n",
		    mcid.cell, ADVFS_BSPG_CELLS);
		failures++;
		return;
	}

	fs = (const advfs_fileset_entry_t *)(const void *)
	    find_record(&bmt_pg.bsMCA[mcid.cell], ADVFS_BSR_BFS_ATTR);
	if (fs == NULL) {
		check_fail("BSR_BFS_ATTR not found in fileset mcell");
		return;
	}

	if (fs->state != ADVFS_BFS_ODS_VALID) {
		fprintf(stderr,
		    "  FAIL: fileset.state=%u want %d (VALID)\n",
		    fs->state, ADVFS_BFS_ODS_VALID);
		failures++;
	} else {
		fprintf(stderr, "  PASS: fileset.state=VALID\n");
	}

	if (fs->setName[0] == '\0') {
		check_fail("fileset.setName is empty");
	} else if (fs->setName[ADVFS_BFS_NAME_SZ - 1] != '\0') {
		check_fail("fileset.setName not NUL-terminated");
	} else {
		fprintf(stderr, "  PASS: fileset.setName=\"%.*s\"\n",
		    ADVFS_BFS_NAME_SZ - 1, fs->setName);
	}

	if (fs->cloneId != 0) {
		fprintf(stderr, "  FAIL: fileset.cloneId=%u want 0\n",
		    fs->cloneId);
		failures++;
	} else {
		fprintf(stderr, "  PASS: fileset.cloneId=0\n");
	}
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Test group 7: what mkfs refuses, and what it takes over            */
/* ------------------------------------------------------------------ */

/* Run mkfs_advfs without a terminal.  Its exit status. */
static int
mkfs_sh(const char *fmt)
{
	char cmd[4096];
	int st;

	snprintf(cmd, sizeof(cmd), "'%s' %s %s </dev/null >/dev/null 2>&1",
	    MKFS_PATH, fmt, image);
	st = system(cmd);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

static void
test_group7(void)
{
	static const char *const bad[] = {
		"-s 64mfoo", "-s -1", "-s ' 64m'", "-s +64m", "-s 0",
		"-s 99999999999999999999", "-s 17179869184g",
		"-s 35184372080640", "-s 1m",
		"-s 64m -b 4096", "-s 64m -b 8192x", "-s 64m -f ''",
		"-s 64m extra more",
		"-s 64m -l 264k", "-s 64m -l 1025k", "-s 64m -l 1g",
		"-s 64m -l x", "-s 64m -l 48m",
		("-s 64m -f 012345678901234567890123456789"
		    "012345678901234567890123456789")
	};
	char big[8], back[16], uuid[16], cmd[256];
	uint8_t page[ADVFS_PGSZ];
	struct stat st;
	size_t i;
	int fd;

	fprintf(stderr, "Group 7: arguments\n");
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		unlink(image);
		if (mkfs_sh(bad[i]) != 1 || access(image, F_OK) == 0) {
			fprintf(stderr, "  FAIL: accepts %s\n", bad[i]);
			failures++;
		}
		/* An image that is there stays as it is */
		snprintf(cmd, sizeof(cmd), "-F %s", bad[i]);
		if (system("printf XFSB >$IMG") != 0 ||
		    mkfs_sh(cmd) != 1 ||
		    system("printf XFSB | cmp -s - $IMG") != 0) {
			fprintf(stderr, "  FAIL: changes an image with %s\n",
			    bad[i]);
			failures++;
		}
	}
	/* Nor if the file system cannot hold one of that size */
	if (system("ulimit -f 1000; trap '' XFSZ; '" MKFS_PATH "' -F -s 64m "
	    "$IMG >/dev/null 2>&1") == 0 ||
	    system("printf XFSB | cmp -s - $IMG") != 0)
		check_fail("an image is lost if the new size is too large");
	/* The target may not get the descriptor of the messages */
	if (system("'" MKFS_PATH "' -s 64m $IMG"
	    " </dev/null >&0 2>&-") == 0 ||
	    system("printf XFSB | cmp -s - $IMG") != 0)
		check_fail("messages are written into the target");
	unlink(image);
	if (mkfs_sh("") != 1)
		check_fail("no size, but accepted");

	/* The size of an image that is there */
	fd = open(image, O_RDWR | O_CREAT, 0600);
	if (fd < 0 || ftruncate(fd, 32 << 20) != 0 || mkfs_sh("") != 0 ||
	    fstat(fd, &st) != 0 || st.st_size != 32 << 20)
		check_fail("the size of the image was not taken");

	/* A file system needs -F, also an old AdvFS volume.  UUIDs differ. */
	if (pread(fd, uuid, 16, 131072 + 16) != 16 || mkfs_sh("") != 1 ||
	    pread(fd, back, 16, 131072 + 16) != 16 ||
	    memcmp(uuid, back, 16) != 0)
		check_fail("replaces an AdvFS volume");
	if (mkfs_sh("-F") != 0 || pread(fd, back, 16, 131072 + 16) != 16 ||
	    memcmp(uuid, back, 16) == 0)
		check_fail("-F does not replace an AdvFS volume");
	if (pwrite(fd, "\x53\x19\x08\x11", 4, 9564) != 4 ||
	    system("'" MKFS_PATH "' $IMG </dev/null 2>&1 | "
	    "grep -q 'has an AdvFS volume on it'") != 0)
		check_fail("takes an AdvFS volume for one of Tru64");
	/* The start of its superblock says that it has version 5 */
	if (pwrite(fd, "AdFS", 4, 131072) != 4 ||
	    system("'" MKFS_PATH "' $IMG </dev/null 2>&1 | "
	    "grep -q 'has an AdvFS volume of version 5 on it'") != 0 ||
	    mkfs_sh("") != 1 || pread(fd, back, 4, 131072) != 4 ||
	    memcmp(back, "AdFS", 4) != 0)
		check_fail("replaces an AdvFS volume of version 5");
	if (pwrite(fd, "AdFS", 4, 24 * ADVFS_PGSZ) != 4 ||
	    mkfs_sh("-F") != 0 || pread(fd, back, 4, 24 * ADVFS_PGSZ) != 4 ||
	    memcmp(back, "\0\0\0\0", 4) != 0)
		check_fail("-F leaves a copy of the superblock of version 5");
	/* Unknown data does, too, wherever it is */
	for (i = 0; i < 4; i++) {
		static const off_t at[] = { 0, 1 << 20, 20 << 20,
		    (32 << 20) - 4 };

		if (ftruncate(fd, 0) != 0 || ftruncate(fd, 32 << 20) != 0 ||
		    pwrite(fd, "data", 4, at[i]) != 4 || mkfs_sh("") != 1 ||
		    pread(fd, big, 4, at[i]) != 4 ||
		    memcmp(big, "data", 4) != 0) {
			fprintf(stderr, "  FAIL: replaces data %zu\n", i);
			failures++;
		}
	}
	/* Written zeros are none */
	memset(page, 0, sizeof(page));
	if (ftruncate(fd, 0) != 0 || ftruncate(fd, 32 << 20) != 0 ||
	    pwrite(fd, page, sizeof(page), 20 << 20) != sizeof(page) ||
	    mkfs_sh("") != 0)
		check_fail("refuses an image of zeros");
	if (pwrite(fd, "XFSB", 4, 0) != 4 || mkfs_sh("") != 1 ||
	    pread(fd, big, 4, 0) != 4 || memcmp(big, "XFSB", 4) != 0)
		check_fail("replaces another file system");
	if (mkfs_sh("-F") != 0 || pread(fd, big, 4, 0) != 4 ||
	    memcmp(big, "XFSB", 4) == 0)
		check_fail("-F does not replace another file system");

	/* RAID signs at the end, and ZFS and swap space further in */
	for (i = 0; i < 12; i++) {
		static const struct {
			off_t		off;
			const char	*magic;
			size_t		len;
		} sig[] = {
			{ 1024, "LABELONE", 8 },
			{ (32 << 20) - 65536, "\xfc\x4e\x2b\xa9", 4 },
			{ (32 << 20) - 8192, "\xfc\x4e\x2b\xa9", 4 },
			{ 131072 + 5 * 1024, "\x0c\xb1\xba\x00", 4 },
			{ 65526, "SWAPSPACE2", 10 },
			{ 4086, "S1SUSPEND", 9 },
			{ 16374, "ULSUSPEND", 9 },
			{ 4096, "EFI PART", 8 },
			{ (32 << 20) - 4096, "EFI PART", 8 },
			{ 64, "\x57\x45\x56\x82", 4 },
			{ 512, "\x57\x45\x56\x82", 4 },
			{ 9564, "\x53\x19\x08\x11", 4 },	/* Tru64, for -F */
		};

		if (ftruncate(fd, 0) != 0 || ftruncate(fd, 32 << 20) != 0 ||
		    pwrite(fd, sig[i].magic, sig[i].len, sig[i].off) !=
		    (ssize_t)sig[i].len || mkfs_sh("") != 1 ||
		    pread(fd, back, sig[i].len, sig[i].off) !=
		    (ssize_t)sig[i].len ||
		    memcmp(back, sig[i].magic, sig[i].len) != 0) {
			fprintf(stderr, "  FAIL: replaces signature %zu\n", i);
			failures++;
		}
	}
	if (mkfs_sh("-F") != 0)
		check_fail("-F does not replace a volume of Tru64");
	/* Nothing may take it for one of Tru64 */
	if (pread(fd, back, 4, 9564) != 4 ||
	    memcmp(back, "\x53\x19\x08\x11", 4) == 0)
		check_fail("the signature of Tru64 is still in the image");

	/* Nor what another program is changing */
	if (flock(fd, LOCK_EX | LOCK_NB) != 0 || mkfs_sh("-F") == 0 ||
	    fstat(fd, &st) != 0 || st.st_size != 32 << 20)
		check_fail("replaces what another program is changing");
	if (fd >= 0)
		close(fd);
}

/* ------------------------------------------------------------------ */
/* Test group 8: a journal from mkfs                                  */
/* ------------------------------------------------------------------ */

/* mkfs checks the volume itself; look at the map, the pages and the end */
static void
test_group8(void)
{
	static const struct {
		const char	*args;
		uint32_t	 pgs;
	} t[] = {
		{ "-F -s 64m -l 272k", 34 },
		{ "-F -s 64m -l 8m", 1024 },
		/* Its bits take more than one page of the bitmap */
		{ "-F -s 1g -l 128m", 16384 },
	};
	uint8_t page[ADVFS_PGSZ];
	advfs_bmt_page_t rbmt;
	advfs_extent_rec_t xr;
	uint32_t blk, k, n, sbm_blk, bit;
	advfs_sbm_page_t sbm;
	struct stat st;
	size_t i;
	int fd;

	fprintf(stderr, "Group 8: the journal\n");
	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		fd = open(image, O_RDWR | O_CREAT, 0600);
		if (fd < 0 || mkfs_sh(t[i].args) != 0) {
			fprintf(stderr, "  FAIL: %s\n", t[i].args);
			failures++;
			if (fd >= 0)
				close(fd);
			continue;
		}
		if (pread(fd, &rbmt, sizeof(rbmt), (off_t)MSFS_RESERVED_BLKS *
		    ADVFS_PGSZ) != (ssize_t)sizeof(rbmt) ||
		    fstat(fd, &st) != 0) {
			check_fail("cannot read the RBMT");
			close(fd);
			continue;
		}
		memcpy(&xr, rbmt.bsMCA[3].bsMR0 + sizeof(advfs_mcell_rec_t),
		    sizeof(xr));
		blk = ADVFS_R32(xr.firstXtnt.bsXA[0].vdBlk);
		n = ADVFS_R32(xr.firstXtnt.bsXA[1].bfPage);
		if (ADVFS_R16(xr.firstXtnt.xCnt) != 2 || n != t[i].pgs ||
		    ((off_t)blk + n) * ADVFS_PGSZ > st.st_size)
			check_fail("wrong map of the journal");
		for (k = 0; k < n; k++) {
			if (pread(fd, page, sizeof(page), ((off_t)blk + k) *
			    ADVFS_PGSZ) != (ssize_t)sizeof(page) ||
			    page[0] != 0 ||
			    memcmp(page, page + 1, sizeof(page) - 1U) != 0) {
				check_fail("the journal is not empty");
				break;
			}
		}
		/* All its blocks are allocated, and the one behind is not */
		memcpy(&xr, rbmt.bsMCA[1].bsMR0 + sizeof(advfs_mcell_rec_t),
		    sizeof(xr));
		sbm_blk = ADVFS_R32(xr.firstXtnt.bsXA[0].vdBlk);
		for (k = blk; k <= blk + n; k++) {
			if ((k == blk || k % ADVFS_SBM_BITS == 0) &&
			    pread(fd, &sbm, sizeof(sbm), ((off_t)sbm_blk +
			    k / ADVFS_SBM_BITS) * ADVFS_PGSZ) !=
			    (ssize_t)sizeof(sbm)) {
				check_fail("cannot read the storage bitmap");
				break;
			}
			bit = k % ADVFS_SBM_BITS;
			if (((ADVFS_R32(sbm.map[bit / 32U]) >>
			    (bit % 32U)) & 1U) != (k < blk + n)) {
				check_fail("wrong bits for the journal");
				break;
			}
		}
		if (i == 2 && blk / ADVFS_SBM_BITS ==
		    (blk + n - 1U) / ADVFS_SBM_BITS)
			check_fail("the bits are all on one page");
		close(fd);
	}
	unlink(image);
}

static void
remove_image(void)
{
	(void)unlink(image);
}

int
main(void)
{
	int fd = -1;
	int rc = 0;
	uint8_t page[ADVFS_PGSZ];
	advfs_bmt_page_t rbmt;
	uint32_t tag_blk = 0;

	/* Two of these tests can run at the same time */
	fd = mkstemp(image);
	if (fd < 0) {
		perror("test_mkfs: mkstemp");
		return 1;
	}
	close(fd);
	(void)atexit(remove_image);
	(void)setenv("IMG", image, 1);
	unlink(image);

	fprintf(stderr, "test_mkfs: running mkfs_advfs ...\n");
	if (run_mkfs() != 0) {
		fprintf(stderr, "test_mkfs: FAIL (mkfs_advfs failed)\n");
		return 1;
	}

	fd = open(image, O_RDONLY);
	if (fd < 0) {
		perror("test_mkfs: open");
		return 1;
	}

	test_group1(fd);
	test_group2(fd, page);

	if (read_blk(fd, MSFS_RESERVED_BLKS, &rbmt, sizeof(rbmt)) != 0) {
		fprintf(stderr, "  FAIL: cannot read RBMT block %u\n",
		    MSFS_RESERVED_BLKS);
		failures++;
		goto done;
	}

	test_group3(&rbmt);
	test_group4(&rbmt);
	test_group5(fd, &rbmt, &tag_blk);
	test_group6(fd, &rbmt, tag_blk);

done:
	if (fd >= 0)
		close(fd);
	test_group7();
	test_group8();
	unlink(image);

	if (failures == 0) {
		fprintf(stderr, "test_mkfs: PASS\n");
		rc = 0;
	} else {
		fprintf(stderr, "test_mkfs: FAIL (%d checks failed)\n",
		    failures);
		rc = 1;
	}
	return rc;
}
