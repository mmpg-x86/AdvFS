/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_replay -- Stage 3 gate: advfs-replay scan/dump/verify on clean image
 *
 * Tests:
 *   1. advfs-replay scan   -- exits 0, prints "log is clean"
 *   2. advfs-replay dump   -- exits 0 (no log pages to dump)
 *   3. advfs-replay verify -- exits 0 (no pages to verify)
 *   4. advfs-replay with bad command -- exits non-zero
 *
 * Exits 0 (all pass) or 1 (any fail).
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
#define MKFS_PATH	"../../tools/mkfs/mkfs_advfs"
#endif

#ifndef REPLAY_PATH
#define REPLAY_PATH	"../../tools/advfs-replay/advfs-replay"
#endif

static char image[] = "/tmp/test_replay.XXXXXX";

static int failures = 0;

static void
fail(const char *msg)
{
	fprintf(stderr, "  FAIL: %s\n", msg);
	failures++;
}

/*
 * run_mkfs -- create a fresh 64 MiB test image.
 * Returns 0 on success, -1 on failure.
 */
static int
run_mkfs(void)
{
	pid_t   pid;
	int     status;

	unlink(image);
	pid = fork();
	if (pid < 0) { perror("fork"); return -1; }
	if (pid == 0) {
		execl(MKFS_PATH, "mkfs_advfs",
		    "-s", "64m", "-b", "8192",
		    "-d", "replaydom", "-f", "default",
		    image, (char *)NULL);
		perror("execl " MKFS_PATH);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0) { perror("waitpid"); return -1; }
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "  mkfs_advfs exited %d\n",
		    WIFEXITED(status) ? WEXITSTATUS(status) : -1);
		return -1;
	}
	return 0;
}

/*
 * run_replay_capture -- run advfs-replay <img> <cmd>, capture stdout+stderr
 * into buf (up to bufsz-1 bytes), return exit status or -1 on fork error.
 */
static int
run_replay_capture(const char *img, const char *cmd,
    char *buf, size_t bufsz)
{
	int     pfd[2];
	pid_t   pid;
	int     status;
	ssize_t nr;
	size_t  total = 0;

	if (pipe(pfd) < 0) { perror("pipe"); return -1; }

	pid = fork();
	if (pid < 0) { perror("fork"); close(pfd[0]); close(pfd[1]); return -1; }
	if (pid == 0) {
		close(pfd[0]);
		dup2(pfd[1], STDOUT_FILENO);
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[1]);
		execl(REPLAY_PATH, "advfs-replay", img, cmd, (char *)NULL);
		perror("execl " REPLAY_PATH);
		_exit(127);
	}
	close(pfd[1]);

	/* Read all output */
	while (total < bufsz - 1U) {
		nr = read(pfd[0], buf + total, bufsz - 1U - total);
		if (nr <= 0)
			break;
		total += (size_t)nr;
	}
	buf[total] = '\0';
	close(pfd[0]);

	if (waitpid(pid, &status, 0) < 0) { perror("waitpid"); return -1; }
	if (!WIFEXITED(status))
		return -1;
	return WEXITSTATUS(status);
}

/*
 * run_replay_exit -- run advfs-replay <img> <cmd>, return exit code only.
 */
static int
run_replay_exit(const char *img, const char *cmd)
{
	char buf[4096];
	return run_replay_capture(img, cmd, buf, sizeof(buf));
}

static void
remove_image(void)
{
	(void)unlink(image);
}

int
main(void)
{
	char    out[4096];
	int     rc, fd;

	/* Two of these tests can run at the same time */
	fd = mkstemp(image);
	if (fd < 0) {
		perror("test_replay: mkstemp");
		return 1;
	}
	close(fd);
	(void)atexit(remove_image);

	/* ---- Test 0: create fresh mkfs image ---- */
	fprintf(stderr, "test_replay: creating fresh image via mkfs...\n");
	if (run_mkfs() != 0) {
		fprintf(stderr, "  FAIL: mkfs failed — cannot continue\n");
		return 1;
	}
	fprintf(stderr, "  ok: image created at %s\n", image);

	/* ---- Test 1: scan exits 0 and prints "log is clean" ---- */
	rc = run_replay_capture(image, "scan", out, sizeof(out));
	if (rc != 0) {
		fprintf(stderr, "  FAIL: advfs-replay scan exited %d\n", rc);
		fprintf(stderr, "  output: %s\n", out);
		fail("scan non-zero exit on clean image");
	} else if (strstr(out, "log is clean") == NULL) {
		fprintf(stderr, "  FAIL: scan output missing 'log is clean'\n");
		fprintf(stderr, "  output: %s\n", out);
		fail("scan did not print 'log is clean'");
	} else {
		fprintf(stderr, "  ok: scan exited 0, printed 'log is clean'\n");
	}

	/* ---- Test 2: dump exits 0 ---- */
	rc = run_replay_exit(image, "dump");
	if (rc != 0) {
		fprintf(stderr, "  FAIL: advfs-replay dump exited %d\n", rc);
		fail("dump non-zero exit on clean image");
	} else {
		fprintf(stderr, "  ok: dump exited 0\n");
	}

	/* ---- Test 3: verify exits 0 ---- */
	rc = run_replay_exit(image, "verify");
	if (rc != 0) {
		fprintf(stderr, "  FAIL: advfs-replay verify exited %d\n", rc);
		fail("verify non-zero exit on clean image");
	} else {
		fprintf(stderr, "  ok: verify exited 0\n");
	}

	/* ---- Test 4: bad command exits non-zero ---- */
	rc = run_replay_exit(image, "bogus_command");
	if (rc == 0) {
		fail("bad command incorrectly exited 0");
	} else {
		fprintf(stderr, "  ok: bad command exited %d (non-zero)\n", rc);
	}

	unlink(image);

	if (failures == 0) {
		fprintf(stderr, "test_replay: all tests passed (4/4)\n");
		return 0;
	}
	fprintf(stderr, "test_replay: %d test(s) FAILED\n", failures);
	return 1;
}
