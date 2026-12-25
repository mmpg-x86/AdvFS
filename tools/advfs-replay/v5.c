/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * v5.c -- advfs-replay for volumes of version 5
 */
#include <stdio.h>
#include <stdlib.h>

#include "advfs/advfs_errno.h"
#include "advfs5_jrnl.h"

#include "replay.h"

static int
run(advfs5_jrnl_t *j, enum command what, bool dry)
{
	bool ok;

	if (what == REPLAY && !dry) {
		fprintf(stderr, "advfs-replay: this cannot replay the log of "
		    "version 5 yet, only with --dry-run; nothing was "
		    "changed\n");
		return 1;
	}
	advfs5_jrnl_print(j, what == SCAN || what == DUMP, stdout);
	ok = j->state == ADVFS5_LOG_OK && j->replay == ADVFS5_LOG_OK;
	if (ok)
		ok = advfs5_jrnl_blocks(j, what == DUMP || what == REPLAY,
		    stdout);
	advfs5_jrnl_result(j, stdout);
	if (what == VERIFY)
		printf("verify: %s\n", ok ? "OK" : "FAIL");
	return !ok;
}

int
v5_run(char *const *paths, uint32_t n, enum command what, bool dry)
{
	advfs5_vol_t *v = calloc(n, sizeof(*v));
	advfs5_jrnl_t j;
	uint32_t i, nopen;
	int rc = ADVFS_E_OK, ret = 1;

	if (v == NULL) {
		fprintf(stderr, "advfs-replay: not enough memory\n");
		return 1;
	}
	for (nopen = 0; nopen < n && rc == ADVFS_E_OK; nopen++) {
		rc = advfs5_vol_open(&v[nopen], paths[nopen]);
		if (rc == ADVFS_E_CORRUPT)
			fprintf(stderr, "%s: there is no good header of "
			    "version 5\n", paths[nopen]);
		else if (rc == ADVFS_E_OK && v[nopen].in_use)
			printf("%s: the volume is in use: what is reported "
			    "can be wrong.\n", paths[nopen]);
	}
	if (rc == ADVFS_E_OK) {
		rc = advfs5_jrnl_load(&j, v, n);
		if (rc == ADVFS_E_OK) {
			ret = run(&j, what, dry);
			advfs5_jrnl_free(&j);
		} else {
			fprintf(stderr, "advfs-replay: %s\n",
			    rc == ADVFS_E_NOENT ? "the log is on volume 1, "
			    "which is not given" : rc == ADVFS_E_NOMEM ?
			    "not enough memory" : "these are not volumes of "
			    "the same file system, or the header is wrong");
		}
	}
	for (i = 0; i < nopen; i++)
		advfs5_vol_close(&v[i]);
	free(v);
	return ret;
}
