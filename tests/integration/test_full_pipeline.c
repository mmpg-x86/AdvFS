/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_full_pipeline -- AdvFS userspace toolchain integration test
 *
 * Exercises the full pipeline:
 *   mkfs → advfsdb verify → advfs-replay scan → fsck → fsck --verify
 * and then damages images to see fsck find it and --repair undo it.
 *
 * Each step checks exit code and key output strings.
 * Catches regressions where one tool change breaks the pipeline.
 *
 * Exits 0 (all pass) or 1 (any fail).
 * Exits 77 if required tools cannot be found.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "advfs/ods.h"

#ifndef MKFS_PATH
#define MKFS_PATH    "../../tools/mkfs/mkfs_advfs"
#endif
#ifndef ADVFSDB_PATH
#define ADVFSDB_PATH "../../tools/advfsdb/advfsdb"
#endif
#ifndef FSCK_PATH
#define FSCK_PATH    "../../tools/fsck/fsck_advfs"
#endif
#ifndef REPLAY_PATH
#define REPLAY_PATH  "../../tools/advfs-replay/advfs-replay"
#endif

#define PIPELINE_IMG "/tmp/test_pipeline_advfs.img"

static int failures = 0;

static void
fail(const char *step, const char *reason)
{
	fprintf(stderr, "  FAIL [%s]: %s\n", step, reason);
	failures++;
}

static void
pass(const char *step)
{
	fprintf(stdout, "  ok: %s\n", step);
}

/*
 * run_tool -- fork+exec tool with args, capture stdout+stderr into buf.
 * Returns exit status, or -1 on fork/exec error.
 */
static int
run_tool(const char *path, char *const argv[],
    char *buf, size_t bufsz)
{
	int   pfd[2];
	pid_t pid;
	int   status;
	size_t total = 0;
	ssize_t nr;

	if (buf != NULL && bufsz > 0)
		buf[0] = '\0';

	if (pipe(pfd) < 0)
		return -1;

	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (pid == 0) {
		close(pfd[0]);
		dup2(pfd[1], STDOUT_FILENO);
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[1]);
		execv(path, argv);
		perror(path);
		_exit(127);
	}
	close(pfd[1]);

	if (buf != NULL && bufsz > 1) {
		while (total < bufsz - 1U) {
			nr = read(pfd[0], buf + total, bufsz - 1U - total);
			if (nr <= 0)
				break;
			total += (size_t)nr;
		}
		buf[total] = '\0';
	}
	close(pfd[0]);

	if (waitpid(pid, &status, 0) < 0)
		return -1;
	if (!WIFEXITED(status))
		return -1;
	return WEXITSTATUS(status);
}

/* Check if a tool binary is executable */
static int
tool_exists(const char *path)
{
	struct stat st;
	return (stat(path, &st) == 0 && (st.st_mode & S_IXUSR) != 0);
}

/* ------------------------------------------------------------------ */
/* Pipeline steps                                                     */
/* ------------------------------------------------------------------ */

/*
 * Step 1: mkfs — create an image.
 */
static int
step_mkfs(const char *size)
{
	char *argv[] = {
		(char *)"mkfs_advfs",
		(char *)"-s", (char *)(uintptr_t)size,
		(char *)"-b", (char *)"8192",
		(char *)"-d", (char *)"pipedom",
		(char *)"-f", (char *)"default",
		(char *)PIPELINE_IMG,
		NULL
	};
	char  out[512];
	int   rc;

	unlink(PIPELINE_IMG);
	rc = run_tool(MKFS_PATH, argv, out, sizeof(out));
	if (rc != 0) {
		fprintf(stderr, "    mkfs output: %s\n", out);
		fail("mkfs", "exited non-zero");
		return -1;
	}
	pass("mkfs: image created");
	return 0;
}

/*
 * Step 2: advfsdb verify — must exit 0 and print "verify: OK".
 */
static int
step_advfsdb_verify(void)
{
	char *argv[] = {
		(char *)"advfsdb",
		(char *)PIPELINE_IMG,
		(char *)"verify",
		NULL
	};
	char  out[2048];
	int   rc;

	rc = run_tool(ADVFSDB_PATH, argv, out, sizeof(out));
	if (rc != 0) {
		fprintf(stderr, "    advfsdb output: %s\n", out);
		fail("advfsdb verify", "exited non-zero");
		return -1;
	}
	if (strstr(out, "verify: OK") == NULL) {
		fprintf(stderr, "    advfsdb output: %s\n", out);
		fail("advfsdb verify", "output missing 'verify: OK'");
		return -1;
	}
	pass("advfsdb verify: OK");
	return 0;
}

/*
 * Step 3: advfs-replay scan — must exit 0 and print "log is clean".
 */
static int
step_replay_scan(void)
{
	char *argv[] = {
		(char *)"advfs-replay",
		(char *)PIPELINE_IMG,
		(char *)"scan",
		NULL
	};
	char  out[2048];
	int   rc;

	rc = run_tool(REPLAY_PATH, argv, out, sizeof(out));
	if (rc != 0) {
		fprintf(stderr, "    replay output: %s\n", out);
		fail("advfs-replay scan", "exited non-zero");
		return -1;
	}
	if (strstr(out, "log is clean") == NULL) {
		fprintf(stderr, "    replay output: %s\n", out);
		fail("advfs-replay scan", "output missing 'log is clean'");
		return -1;
	}
	pass("advfs-replay scan: log is clean");
	return 0;
}

/*
 * Step 4: fsck — must exit 0.
 */
static int
step_fsck(void)
{
	char *argv[] = {
		(char *)"fsck_advfs",
		(char *)PIPELINE_IMG,
		NULL
	};
	char  out[4096];
	int   rc;

	rc = run_tool(FSCK_PATH, argv, out, sizeof(out));
	if (rc != 0) {
		fprintf(stderr, "    fsck output: %s\n", out);
		fail("fsck", "exited non-zero");
		return -1;
	}
	pass("fsck: exited 0");
	return 0;
}

/*
 * Step 5: advfsdb verify after fsck — still clean.
 */
static int
step_advfsdb_verify_post_fsck(void)
{
	char *argv[] = {
		(char *)"advfsdb",
		(char *)PIPELINE_IMG,
		(char *)"verify",
		NULL
	};
	char  out[2048];
	int   rc;

	rc = run_tool(ADVFSDB_PATH, argv, out, sizeof(out));
	if (rc != 0) {
		fprintf(stderr, "    advfsdb (post-fsck) output: %s\n", out);
		fail("advfsdb verify (post-fsck)", "exited non-zero");
		return -1;
	}
	if (strstr(out, "verify: OK") == NULL) {
		fprintf(stderr, "    advfsdb (post-fsck) output: %s\n", out);
		fail("advfsdb verify (post-fsck)", "missing 'verify: OK'");
		return -1;
	}
	pass("advfsdb verify (post-fsck): OK");
	return 0;
}

/* Read or write one 8K block of the image */
static int
img_blk(uint32_t blk, void *buf, int wr)
{
	off_t   off = (off_t)blk * ADVFS_PGSZ;
	ssize_t n = -1;
	int     fd = open(PIPELINE_IMG, wr ? O_WRONLY : O_RDONLY);

	if (fd >= 0) {
		n = wr ? pwrite(fd, buf, ADVFS_PGSZ, off) :
		    pread(fd, buf, ADVFS_PGSZ, off);
		close(fd);
	}
	if (n == (ssize_t)ADVFS_PGSZ)
		return 0;
	fail("image", "cannot access a block");
	return -1;
}

static int
run_fsck(int repair)
{
	char *check[] = { (char *)"fsck_advfs", (char *)PIPELINE_IMG, NULL };
	char *fix[]   = { (char *)"fsck_advfs", (char *)"--repair",
	    (char *)PIPELINE_IMG, NULL };
	char  out[8192];

	return run_tool(FSCK_PATH, repair ? fix : check, out, sizeof(out));
}

/*
 * Damage block `blk' of a clean image: put `bad' in place of `good'. fsck
 * must see it, --repair must bring back `good' and leave a clean image.
 * Without `fixable' --repair must write nothing.
 */
static int
damage_blk(const char *what, uint32_t blk, void *good, void *bad, int fixable)
{
	uint8_t now[ADVFS_PGSZ];

	if (img_blk(blk, bad, 1) != 0)
		return -1;
	if (run_fsck(0) != 4) {
		fail(what, "fsck did not report the damage");
		return -1;
	}
	if (run_fsck(1) != (fixable ? 1 : 4)) {
		fail(what, "wrong exit status of the repair");
		return -1;
	}
	if (img_blk(blk, now, 0) != 0)
		return -1;
	if (memcmp(now, fixable ? good : bad, sizeof(now)) != 0) {
		fail(what, fixable ? "not repaired" : "repair wrote to it");
		return -1;
	}
	if (!fixable && img_blk(blk, good, 1) != 0)
		return -1;
	if (run_fsck(0) != 0) {
		fail(what, "image not clean afterwards");
		return -1;
	}
	pass(what);
	return 0;
}

/* The primary extent array of RBMT cell `cell' */
static advfs_prim_xt_t *
rsvd_xtnt(uint32_t *rbmt, uint32_t cell)
{
	advfs_mcell_t     *mc = &((advfs_bmt_page_t *)(void *)rbmt)->bsMCA[cell];
	uint8_t           *p = mc->bsMR0;
	advfs_mcell_rec_t  hdr;

	for (;;) {
		memcpy(&hdr, p, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_XTNTS)
			return &((advfs_extent_rec_t *)(void *)
			    (p + sizeof(hdr)))->firstXtnt;
		if (hdr.type == ADVFS_BSR_NIL || hdr.bCnt < sizeof(hdr) ||
		    p + hdr.bCnt + sizeof(hdr) > mc->bsMR0 + ADVFS_BSC_R_SZ)
			return NULL;
		p += ((size_t)hdr.bCnt + 3U) & ~(size_t)3U;
	}
}

/*
 * Step 6: fsck --repair. A 2 GiB volume has more than one bitmap page and
 * mkfs puts the bitmap itself where a later page describes it.
 */
static int
step_fsck_repair(void)
{
	enum { WORDS = ADVFS_PGSZ / 4, BITS = (WORDS - 2) * 32 };
	uint32_t         rbmt[WORDS], good[WORDS], bad[WORDS], tags[WORDS];
	advfs_prim_xt_t *sbm, *dir;
	uint32_t         sbm_blk, sbm_pg, bit;

	if (step_mkfs("2g") != 0)
		return -1;
	if (run_fsck(0) != 0) {
		fail("fsck 2g", "clean image reported as damaged");
		return -1;
	}
	if (img_blk(MSFS_RESERVED_BLKS, rbmt, 0) != 0)
		return -1;
	sbm = rsvd_xtnt(rbmt, 1);
	dir = rsvd_xtnt(rbmt, 2);
	if (sbm == NULL || dir == NULL) {
		fail("fsck repair", "no extent record in the RBMT");
		return -1;
	}

	sbm_blk = sbm->bsXA[0].vdBlk;
	sbm_pg  = sbm_blk / BITS;
	bit     = sbm_blk % BITS;
	if (sbm_pg == 0) {
		fail("fsck repair", "bitmap is described by its first page");
		return -1;
	}
	if (img_blk(sbm_blk + sbm_pg, good, 0) != 0)
		return -1;
	memcpy(bad, good, sizeof(bad));
	bad[2 + bit / 32] &= ~(1U << (bit % 32));
	bad[1] ^= 1U << (bit % 32);
	if (damage_blk("fsck: lost bit in a later bitmap page",
	    sbm_blk + sbm_pg, good, bad, 1) != 0)
		return -1;

	if (img_blk(dir->bsXA[0].vdBlk, good, 0) != 0)
		return -1;
	memcpy(bad, good, sizeof(bad));
	((advfs_tdir_pg_t *)(void *)bad)->tMapA[0].u.anchor.freeListHead = 0;
	if (damage_blk("fsck: lost free tag list", dir->bsXA[0].vdBlk,
	    good, bad, 1) != 0)
		return -1;

	/* An empty tag directory extent must not hide the tag directory */
	if (img_blk(dir->bsXA[0].vdBlk, tags, 0) != 0)
		return -1;
	memcpy(good, rbmt, sizeof(good));
	dir->bsXA[1].bfPage = 0;
	if (damage_blk("fsck: empty tag directory extent",
	    MSFS_RESERVED_BLKS, good, rbmt, 0) != 0)
		return -1;
	dir->bsXA[1].bfPage = rsvd_xtnt(good, 2)->bsXA[1].bfPage;

	/* Bitmap repair must not write to the tag directory */
	sbm->bsXA[0].vdBlk = dir->bsXA[0].vdBlk;
	if (damage_blk("fsck: bitmap extent points to the tag directory",
	    MSFS_RESERVED_BLKS, good, rbmt, 0) != 0 ||
	    img_blk(dir->bsXA[0].vdBlk, bad, 0) != 0)
		return -1;
	if (memcmp(tags, bad, sizeof(tags)) != 0) {
		fail("fsck repair", "bitmap written over the tag directory");
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int
main(void)
{
	int any_missing = 0;

	fprintf(stdout, "test_full_pipeline: AdvFS userspace toolchain\n\n");

	/* Check all required tools exist before running the pipeline */
	if (!tool_exists(MKFS_PATH)) {
		fprintf(stderr, "  SKIP: %s not found\n", MKFS_PATH);
		any_missing = 1;
	}
	if (!tool_exists(ADVFSDB_PATH)) {
		fprintf(stderr, "  SKIP: %s not found\n", ADVFSDB_PATH);
		any_missing = 1;
	}
	if (!tool_exists(FSCK_PATH)) {
		fprintf(stderr, "  SKIP: %s not found\n", FSCK_PATH);
		any_missing = 1;
	}
	if (!tool_exists(REPLAY_PATH)) {
		fprintf(stderr, "  SKIP: %s not found\n", REPLAY_PATH);
		any_missing = 1;
	}
	if (any_missing) {
		fprintf(stderr, "  One or more tools not built. "
		    "Run: make -C ../.. all\n");
		return 77;
	}

	fprintf(stdout, "Pipeline:\n");

	if (step_mkfs("64m")           != 0) goto done;
	if (step_advfsdb_verify()      != 0) goto done;
	if (step_replay_scan()         != 0) goto done;
	if (step_fsck()                != 0) goto done;
	if (step_advfsdb_verify_post_fsck() != 0) goto done;
	if (step_fsck_repair()         != 0) goto done;

done:
	unlink(PIPELINE_IMG);

	fprintf(stdout, "\n");
	if (failures == 0) {
		fprintf(stdout, "test_full_pipeline: all steps PASSED\n");
		return 0;
	}
	fprintf(stderr, "test_full_pipeline: %d step(s) FAILED\n", failures);
	return 1;
}
