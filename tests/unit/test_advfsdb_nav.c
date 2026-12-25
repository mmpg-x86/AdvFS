/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_advfsdb_nav -- the commands of advfsdb on a new volume.
 *
 * mkfs makes the image.  Each command has to print what mkfs wrote, nothing
 * is written without --rw, and what is written with it is seen again.
 * tests/vm/tools-vs-kernel.sh does the same with files made by the kernel.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#include "advfs/ods.h"

#ifndef MKFS_PATH
#define MKFS_PATH "../../tools/mkfs/mkfs_advfs"
#endif
#ifndef ADVFSDB_PATH
#define ADVFSDB_PATH "../../tools/advfsdb/advfsdb"
#endif

#ifndef POPULATE_PATH
#define POPULATE_PATH "../../tools/advfsimg-populate/advfsimg-populate"
#endif

static char dir[] = "/tmp/advfsdb-nav-XXXXXX";
static char img[64], tool_out[65536];
static int nrun, nfail;

/* Run a command of the shell, return its exit status */
static int
run(const char *cmd)
{
	FILE *f = popen(cmd, "r");
	size_t n, len = 0;
	int st;

	tool_out[0] = '\0';
	if (f == NULL)
		return -1;
	while (len < sizeof(tool_out) - 1 &&
	    (n = fread(tool_out + len, 1, sizeof(tool_out) - 1 - len, f)) > 0)
		len += n;
	tool_out[len] = '\0';
	while (fgetc(f) != EOF)
		continue;
	st = pclose(f);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

/* advfsdb <opts> <image> <cmd> has to exit with rc and print want */
static void
db(const char *opts, const char *cmd, int rc, const char *want)
{
	char line[4096];
	int got;

	snprintf(line, sizeof(line), "'%s' %s %s %s 2>&1", ADVFSDB_PATH, opts,
	    img, cmd);
	got = run(line);
	nrun++;
	if ((rc == 0) != (got == 0) || got < 0 || got >= 126 ||
	    strstr(tool_out, want) == NULL) {
		printf("FAIL advfsdb %s %s: exit %d, no \"%s\" in:\n%s\n",
		    opts, cmd, got, want, tool_out);
		nfail++;
	}
}

static uint32_t
image_sum(void)
{
	FILE *f = fopen(img, "rb");
	uint32_t sum = 1;
	int c;

	if (f == NULL) {
		perror(img);
		unlink(img);
		rmdir(dir);
		exit(1);
	}
	while ((c = fgetc(f)) != EOF)
		sum = sum * 31 + (uint32_t)c;
	if (ferror(f)) {
		perror(img);
		unlink(img);
		rmdir(dir);
		exit(1);
	}
	fclose(f);
	return sum;
}

int
main(void)
{
	char line[8192];
	uint32_t before;

	if (mkdtemp(dir) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	snprintf(img, sizeof(img), "%s/a.img", dir);
	snprintf(line, sizeof(line), "'%s' -s 8m -f userdata %s 2>&1",
	    MKFS_PATH, img);
	if (run(line) != 0) {
		printf("mkfs failed: %s\n", tool_out);
		unlink(img);
		rmdir(dir);
		return 1;
	}
	before = image_sum();

	db("", "domain", 0, "volumes        1");
	db("", "volumes", 0, "blocks 1024");
	db("", "volumes", 0, "BMT                 20 pages, 48-67");
	db("", "fileset", 0, "Fileset \"userdata\"");
	db("", "ls", 0, "  tag=2       .\n");
	db("", "ls /", 0, "  tag=2       ..\n");
	db("", "ls -l /", 0, "d0755");
	db("", "dir 2", 0, "  tag=2       .\n");
	db("", "stat /", 0, "Attributes: directory");
	db("", "stat '#2'", 0, "blocks 416-416");
	db("", "tag 2", 0, "[0] bfPage=0 vdBlk=416");
	db("", "tag /", 0, "BMTR_FS_STAT");
	db("", "names 2", 0, "/\n");
	db("", "block 32", 0, "0010  06 00 00 00 01 00 00 00  FF FF FF FF");
	db("", "block 16 as super", 0, "magic 11081953 at 1372");
	db("", "block 32 as bmt", 0, "freeMcellCnt");
	db("", "block 400 as tagdir", 0, "numAllocTMaps");
	db("", "block 416 as tagdir", 1, "DAMAGED");
	db("", "block 400 as sbm", 0, "not current");
	db("", "block 416 as dir", 0, "..");
	db("", "owner 32", 0, "page 0 of the RBMT");
	db("", "owner 1000", 0, "free");
	db("", "frag", 0, "in more than one extent");
	db("", "orphans", 0, "0 files cannot be reached");
	db("", "log", 0, "clean");
	db("", "log replay --dry-run", 0, "");
	db("", "export json", 0, "\"files\"");
	db("", "verify", 0, "verify: OK");
	db("-r", "verify", 0, "verify: OK");

	/* Errors, not crashes */
	db("", "", 1, "usage");
	db("", "nothing", 1, "");
	db("", "ls /none", 1, "");
	db("", "stat '#900'", 1, "");
	db("", "tag 4294967295", 1, "");
	db("", "block 1024", 1, "");
	db("", "block 99999999999", 1, "");
	db("", "block 32 as nothing", 1, "");
	db("-v 2", "block 32", 1, "");

	/* Nothing is written without --rw */
	db("", "repair tag 2 mode 0700", 1, "--rw");
	db("", "poke 1000 0 ff", 1, "--rw");
	nrun++;
	if (image_sum() != before) {
		printf("FAIL: the image was changed without --rw\n");
		nfail++;
	}

	db("--rw", "repair tag 2 uid 1234", 0, "");
	db("", "ls -l /", 0, "1234:0");
	db("", "verify", 0, "verify: OK");
	db("--rw", "repair tag 2 nothing 1", 1, "");
	db("--rw", "poke 400 8 ffff", 0, "");
	db("", "verify", 1, "");

	/* No files on a volume whose root directory is in the RBMT */
	snprintf(line, sizeof(line), "'%s' -F -s 64m %s 2>&1", MKFS_PATH, img);
	nrun++;
	if (run(line) != 0) {
		printf("FAIL: cannot make a volume: %s\n", tool_out);
		nfail++;
	}
	snprintf(line, sizeof(line), "poke 48 %zu 20000000",
	    offsetof(advfs_bmt_page_t, bsMCA) + sizeof(advfs_mcell_t) +
	    offsetof(advfs_mcell_t, bsMR0) + sizeof(advfs_mcell_rec_t) +
	    offsetof(advfs_extent_rec_t, firstXtnt.bsXA[0].vdBlk));
	db("--rw", line, 0, "");
	db("", "tag 2", 0, "[0] bfPage=0 vdBlk=32");
	before = image_sum();
	snprintf(line, sizeof(line), "'%s' %s 2>&1", POPULATE_PATH, img);
	nrun++;
	if (run(line) == 0 || image_sum() != before) {
		printf("FAIL: files on a damaged volume\n");
		nfail++;
	}

	/* The same with files, links and directories in directories */
	snprintf(line, sizeof(line), "'%s' -F -s 64m %s 2>&1 && '%s' %s 2>&1",
	    MKFS_PATH, img, POPULATE_PATH, img);
	nrun++;
	if (run(line) != 0) {
		printf("FAIL: cannot make files: %s\n", tool_out);
		nfail++;
	}
	db("", "verify", 0, "verify: OK");
	/* Not on a volume that has files already */
	before = image_sum();
	snprintf(line, sizeof(line), "'%s' %s 2>&1", POPULATE_PATH, img);
	nrun++;
	if (run(line) == 0 || image_sum() != before) {
		printf("FAIL: files in place of others\n");
		nfail++;
	}
	db("", "ls", 0, "  tag=3       hello.txt\n");
	db("", "ls -l /subdir", 0, "nested");
	db("", "ls /hello.txt/x", 1, "");
	db("", "stat /link.txt", 0, "Target: hello.txt");
	db("", "cat /subdir/nested/testfile.txt", 0, "nested test file here\n");
	db("", "names 11", 0, "/subdir/nested/testfile.txt\n");
	db("", "stat /bigfile.dat", 0, "Extent map: 3 pages, 3 blocks, 1 runs");
	db("", "owner 134", 0, "/bigfile.dat");
	db("", "owner 416", 0, "\n  /\n");
	db("", "orphans", 0, "0 files cannot be reached");
	db("--rw", "repair tag 3 mode 0600", 0, "");
	db("", "stat /hello.txt", 0, "mode=0100600 ");
	db("", "verify", 0, "verify: OK");

	/* A size that cannot be right */
	db("--rw", "repair tag 3 size 4611686018427387904", 0, "");
	db("", "cat /hello.txt", 1, "Hello, AdvFS!\n");
	/* A hole at the end that is larger than the volume */
	db("--rw", "repair tag 3 size 100000000", 0, "");
	db("", "cat /hello.txt | wc -c", 0, "100000000\n");
	db("--rw", "repair tag 3 size 14", 0, "");
	db("", "names 99999", 1, "no name");
	/* numDeadTMaps */
	db("--rw", "poke 400 12 ffff", 0, "");
	db("", "verify", 1, "wrong count");
	db("--rw", "poke 400 12 0000", 0, "");
	db("", "verify", 0, "verify: OK");

	/* A file that lost its type is still copied out */
	db("--rw", "repair tag 3 mode 020600", 0, "");
	snprintf(line, sizeof(line), "'%s' %s salvage %s/out 2>&1; "
	    "test $? = 1 && cat %s/out/hello.txt && ls %s/out/file_109.dat",
	    ADVFSDB_PATH, img, dir, dir, dir);
	nrun++;
	if (run(line) != 0 || strstr(tool_out, "type is lost") == NULL ||
	    strstr(tool_out, "Hello, AdvFS!\n") == NULL ||
	    strstr(tool_out, "file_109.dat\n") == NULL) {
		printf("FAIL salvage:\n%s\n", tool_out);
		nfail++;
	}
	snprintf(line, sizeof(line), "rm -r %s/out", dir);
	if (run(line) != 0) {
		printf("FAIL: cannot remove %s/out\n", dir);
		nfail++;
	}

	/* A tag that is in use, but does not lead to an mcell, and a free one */
	db("--rw", "poke 400 108 ffffffff", 0, "");
	db("", "names 11", 1, "testfile.txt (the file is damaged)\n");
	db("", "export json", 1, "no valid mcell");
	db("", "frag", 1, "no valid mcell");
	db("", "orphans", 1, "no valid mcell");
	db("", "owner 1000", 1, "no valid mcell");
	db("--rw", "poke 400 104 0100", 0, "");
	db("", "names 11", 1, "testfile.txt (the file is gone)\n");
	/* A name that is damaged */
	db("", "export json", 0, "");
	db("--rw", "poke 416 6 ffff", 0, "");
	db("", "export json", 1, "], \"damaged\": true");

	unlink(img);
	rmdir(dir);
	printf("test_advfsdb_nav: %d checks, %d failed\n", nrun, nfail);
	return nfail != 0;
}
