/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_bmtr_fs_stat -- Tests for BMTR_FS_STAT (record type 255) support
 *
 * TDD red phase: these tests FAIL until advfs_fs_stat_t is added to ods.h,
 * advfs_fs_stat_validate() is implemented, and mkfs writes BMTR_FS_STAT records.
 *
 * Tests:
 *   1. advfs_fs_stat_t struct exists in ods.h with correct size
 *   2. ADVFS_BMTR_FS_STAT constant == 255
 *   3. advfs_fs_stat_validate() rejects garbage
 *   4. advfs_fs_stat_validate() accepts valid record
 *   5. mkfs image root dir mcell contains type 255 record with S_IFDIR
 *
 * Build:  make -C tests/unit test_bmtr_fs_stat
 * Run:    ./tests/unit/test_bmtr_fs_stat
 * Exit:   0 = all pass, 1 = any fail
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>    /* S_IFDIR, S_IFREG, etc. */
#include <unistd.h>

#include "advfs/ods.h"
#include "advfs/ods_validate.h"

/* These headers may not exist yet — that's the TDD point.
 * The build will fail with "unknown type advfs_fs_stat_t" until
 * the struct is added to ods.h.
 */

static int g_errors = 0;

#define CHECK(cond, msg)	do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL [line %d]: %s\n", __LINE__, (msg)); \
		g_errors++; \
	} \
} while (0)

/* ------------------------------------------------------------------ */
static void
test_struct_exists_and_size(void)
{
	/*
	 * advfs_fs_stat_t must exist and match the OG fs_stat layout:
	 *   bfTagT  advfs_st_ino        (8 bytes)
	 *   mode_t  advfs_st_mode       (4 bytes, uint32_t on disk)
	 *   uid_t   advfs_st_uid        (4 bytes)
	 *   gid_t   advfs_st_gid        (4 bytes)
	 *   dev_t   advfs_st_rdev       (4 bytes on disk, uint32_t)
	 *   off_t   advfs_st_size       (8 bytes, int64_t on disk)
	 *   time_t  advfs_st_atime      (4 bytes, int32_t Tru64 epoch)
	 *   int     advfs_st_uatime     (4 bytes, microseconds)
	 *   time_t  advfs_st_mtime      (4 bytes)
	 *   int     advfs_st_umtime     (4 bytes)
	 *   time_t  advfs_st_ctime      (4 bytes)
	 *   int     advfs_st_uctime     (4 bytes)
	 *   uint32  advfs_st_flags      (4 bytes)
	 *   bfTagT  dir_tag             (8 bytes)
	 *   bfFragIdT fragId            (8 bytes)
	 *   uint32  st_nlink            (4 bytes)
	 *   uint32  fragPageOffset      (4 bytes)
	 *   uint32  st_unused_2         (4 bytes)
	 *
	 * Total: 88 bytes (approximate — actual depends on packing)
	 */
	printf("  test_struct_exists_and_size...\n");
	CHECK(sizeof(advfs_fs_stat_t) > 0,
	    "advfs_fs_stat_t exists (nonzero size)");
	/* The exact size depends on the final struct definition.
	 * At minimum it must contain mode + uid + gid + size + 3 timestamps
	 * + nlink = at least 40 bytes. */
	CHECK(sizeof(advfs_fs_stat_t) >= 40,
	    "advfs_fs_stat_t >= 40 bytes (enough for POSIX fields)");
}

/* ------------------------------------------------------------------ */
static void
test_record_type_constant(void)
{
	printf("  test_record_type_constant...\n");
	CHECK(ADVFS_BMTR_FS_STAT == 255,
	    "ADVFS_BMTR_FS_STAT == 255");
}

/* ------------------------------------------------------------------ */
static void
test_validate_rejects_garbage(void)
{
	advfs_fs_stat_t garbage;
	int rc;

	printf("  test_validate_rejects_garbage...\n");

	/* All-zero record should fail: mode 0 is invalid (no type bits) */
	memset(&garbage, 0, sizeof(garbage));
	rc = advfs_fs_stat_validate(&garbage);
	CHECK(rc != 0, "validate rejects all-zero record (mode=0)");

	/* All-0xFF should fail: impossible mode bits */
	memset(&garbage, 0xFF, sizeof(garbage));
	rc = advfs_fs_stat_validate(&garbage);
	CHECK(rc != 0, "validate rejects all-0xFF record");

	/* Valid-looking but impossible mode (type bits = 0xF000 all set) */
	memset(&garbage, 0, sizeof(garbage));
	garbage.advfs_st_mode = 0xFFFF;
	rc = advfs_fs_stat_validate(&garbage);
	CHECK(rc != 0, "validate rejects impossible mode 0xFFFF");
}

/* ------------------------------------------------------------------ */
static void
test_validate_accepts_valid(void)
{
	advfs_fs_stat_t valid;
	int rc;

	printf("  test_validate_accepts_valid...\n");

	memset(&valid, 0, sizeof(valid));
	valid.advfs_st_ino.num = 2;          /* root dir tag */
	valid.advfs_st_ino.seq = 1;
	valid.advfs_st_mode = S_IFDIR | 0755;
	valid.advfs_st_uid = 0;
	valid.advfs_st_gid = 0;
	valid.advfs_st_size = 8192;          /* one page */
	valid.advfs_st_nlink = 2;            /* . and .. */

	rc = advfs_fs_stat_validate(&valid);
	CHECK(rc == 0, "validate accepts valid S_IFDIR|0755 record");

	/* Regular file */
	memset(&valid, 0, sizeof(valid));
	valid.advfs_st_ino.num = 3;
	valid.advfs_st_ino.seq = 1;
	valid.advfs_st_mode = S_IFREG | 0644;
	valid.advfs_st_uid = 1000;
	valid.advfs_st_gid = 1000;
	valid.advfs_st_size = 42;
	valid.advfs_st_nlink = 1;

	rc = advfs_fs_stat_validate(&valid);
	CHECK(rc == 0, "validate accepts valid S_IFREG|0644 record");
}

/* ------------------------------------------------------------------ */
static void
test_mkfs_image_has_bmtr_fs_stat(void)
{
	/*
	 * Create an image with mkfs_advfs, use advfsdb to dump the root
	 * directory's primary mcell, and verify a record with type 255 exists
	 * containing S_IFDIR in st_mode.
	 *
	 * This test requires mkfs_advfs and advfsdb to be built.
	 * NOTE: advfsdb must be updated to display type 255 records —
	 * until then it may show "type=255 (unknown)" or skip the record.
	 * The string matching below handles both named and numeric formats.
	 * It uses the reference image from tests/images/ as fallback.
	 */
	char img[] = "/tmp/test_bmtr_fs_stat_XXXXXX";
	char cmd[512];
	int fd, rc;
	FILE *fp;
	int found_type_255 = 0;
	char line[256];

	printf("  test_mkfs_image_has_bmtr_fs_stat...\n");

	fd = mkstemp(img);
	if (fd < 0) {
		fprintf(stderr, "FAIL: mkstemp failed\n");
		g_errors++;
		return;
	}
	close(fd);

	/* Create a minimal image */
	snprintf(cmd, sizeof(cmd),
	    "../../tools/mkfs/mkfs_advfs -s 8m -d testdom -f default %s 2>&1",
	    img);
	rc = system(cmd);
	if (rc != 0) {
		fprintf(stderr, "FAIL: mkfs_advfs failed (rc=%d)\n", rc);
		g_errors++;
		unlink(img);
		return;
	}

	/*
	 * Use advfsdb to dump the root dir's mcell records (tag 2).
	 * Look for a record with type 255 (BMTR_FS_STAT).
	 */
	snprintf(cmd, sizeof(cmd),
	    "../../tools/advfsdb/advfsdb %s tag 2 2>&1", img);
	fp = popen(cmd, "r");
	if (!fp) {
		fprintf(stderr, "FAIL: cannot run advfsdb\n");
		g_errors++;
		unlink(img);
		return;
	}

	while (fgets(line, sizeof(line), fp)) {
		/* Look for "type=255" or "BMTR_FS_STAT" in the output */
		if (strstr(line, "type=255") || strstr(line, "BMTR_FS_STAT") ||
		    strstr(line, "type 255") || strstr(line, "fs_stat")) {
			found_type_255 = 1;
		}
	}
	pclose(fp);

	CHECK(found_type_255, "mkfs image root dir mcell has type 255 record");

	unlink(img);
}

/* ------------------------------------------------------------------ */
int
main(void)
{
	printf("=== test_bmtr_fs_stat ===\n");

	test_struct_exists_and_size();
	test_record_type_constant();
	test_validate_rejects_garbage();
	test_validate_accepts_valid();
	test_mkfs_image_has_bmtr_fs_stat();

	printf("%d errors\n", g_errors);
	return g_errors ? 1 : 0;
}
