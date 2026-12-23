/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_full_pipeline -- AdvFS userspace toolchain integration test
 *
 * Exercises the full pipeline:
 *   mkfs → advfsdb verify → advfs-replay scan → fsck → fsck --verify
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
 * Step 1: mkfs — create a 64 MiB image.
 */
static int
step_mkfs(void)
{
	char *argv[] = {
		(char *)"mkfs_advfs",
		(char *)"-s", (char *)"64m",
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

	if (step_mkfs()                != 0) goto done;
	if (step_advfsdb_verify()      != 0) goto done;
	if (step_replay_scan()         != 0) goto done;
	if (step_fsck()                != 0) goto done;
	if (step_advfsdb_verify_post_fsck() != 0) goto done;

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
