/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * v5.c -- fsck_advfs for volumes of version 5
 *
 * The check is made on what the log says after its replay in memory.  Only if
 * nothing is wrong with that, the log is replayed to the disk, and the copies
 * of the header are made equal to it.  A writable mount does both, too.  Other
 * repairs are not there yet.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#include "advfs/advfs_errno.h"
#include "advfs5_check.h"
#include "advfs5_jrnl.h"
#include "advfs5_vol.h"

#include "fsck.h"

/* The header and its copies.  Returns how much is wrong with them. */
static uint32_t
headers(const advfs5_dev_t *v, bool *differ)
{
	uint32_t nerr = 0;

	if (v->hdrs.best != ADVFS5_COPY_MAIN) {
		printf("[ERR]  %s: the header is damaged, and one of its "
		    "copies was used\n", v->path);
		nerr++;
	} else if (!advfs5_hdrs_same(&v->hdrs)) {
		printf("[OLD]  %s: the copies of the header are not equal to "
		    "it\n", v->path);
		*differ = true;
	}
	if (nerr > 0 || *differ)
		advfs5_hdrs_print(&v->hdrs, stdout);
	return nerr;
}

/* Before the first write: can this program change these volumes?  Then replay
 * the log to the disk, if it needs it. */
static int
replay(advfs5_dev_t *v, uint32_t n, bool need)
{
	const char *why;
	advfs5_jrnl_t j;
	int ret = EX_OPER;

	if (advfs5_jrnl_load(&j, v, n) != ADVFS_E_OK) {
		printf("[ERR]  the log cannot be read again\n");
		return EX_OPER;
	}
	why = advfs5_jrnl_refuse(&j);
	if (why != NULL) {
		printf("NOT CLEAN: %s: %s; nothing was written\n", need ?
		    "the log cannot be replayed" : "this cannot be repaired",
		    why);
		ret = EX_LEFT;
	} else if (need && advfs5_jrnl_write(&j) != ADVFS_E_OK) {
		printf("[ERR]  writing the log failed; run fsck again\n");
	} else {
		ret = EX_CLEAN;
	}
	advfs5_jrnl_free(&j);
	return ret;
}

/* Everything on the disk has to be right now */
static int
again(advfs5_dev_t *v, uint32_t n)
{
	FILE *null = fopen("/dev/null", "w");
	advfs5_check_res_t r;
	uint32_t i;
	bool ok = null != NULL;

	for (i = 0; ok && i < n; i++)
		ok = advfs5_vol_reread(&v[i]) == ADVFS_E_OK &&
		    advfs5_hdrs_same(&v[i].hdrs);
	ok = ok && advfs5_check(v, n, null, &r) == ADVFS_E_OK &&
	    r.nerr == 0 && !r.replay && !r.missing && !r.newer;
	if (null != NULL)
		fclose(null);
	if (ok)
		return EX_CLEAN;
	printf("[ERR]  the volume is not as it was written; run fsck again\n");
	return EX_OPER;
}

static int
run(advfs5_dev_t *v, uint32_t n, enum mode mode, bool strict)
{
	bool replayed, differ, any = false;
	advfs5_check_res_t r;
	uint32_t i, nerr = 0;
	int rc, ret;

	for (i = 0; i < n; i++) {
		differ = false;
		nerr += headers(&v[i], &differ);
		any = any || differ;
	}
	rc = advfs5_check(v, n, stdout, &r);
	if (rc == ADVFS_E_NOENT || r.missing) {
		printf("INCOMPLETE: give all volumes of the filesystem\n");
		return EX_OPER;
	}
	if (rc == ADVFS_E_CORRUPT) {
		printf("These volumes are not of one filesystem.\n");
		return EX_OPER;
	}
	if (rc != ADVFS_E_OK) {
		printf("NOT KNOWN: %s\n", rc == ADVFS_E_NOMEM ?
		    "not enough memory" : "not everything could be read");
		return EX_OPER;
	}
	if (r.replay && mode == M_CHECK)
		printf("The volume was not unmounted: the log was replayed in "
		    "memory only.\n");
	printf("%" PRIu64 " files, %" PRIu64 " folders, %" PRIu64 " other, %"
	    PRIu64 " of %" PRIu64 " blocks in use\n", r.nfile, r.nfolder,
	    r.nother, r.nused, r.nblk);
	if (r.newer) {
		printf("NOT KNOWN: the volume has something that this program "
		    "does not know\n");
		return EX_OPER;
	}
	if (nerr + r.nerr > 0) {
		printf("NOT CLEAN: %" PRIu64 " errors, %" PRIu64 " leaks%s\n",
		    nerr + r.nerr, r.nleak, mode == M_CHECK ? "" : "; nothing "
		    "was written, as the repair of version 5 is not there yet");
		return EX_LEFT;
	}

	replayed = r.replay && mode != M_CHECK;
	ret = mode != M_CHECK && (replayed || any) ? replay(v, n, replayed) :
	    EX_CLEAN;
	for (i = 0; i < n && ret == EX_CLEAN && any && mode != M_CHECK; i++) {
		if (advfs5_vol_copies(&v[i]) == ADVFS_E_OK)
			continue;
		printf("[ERR]  %s: writing the copies of the header failed\n",
		    v[i].path);
		ret = EX_OPER;
	}
	any = any && mode != M_CHECK;
	if (ret == EX_CLEAN && (replayed || any))
		ret = again(v, n);
	if (ret != EX_CLEAN)
		return ret;
	if (replayed)
		printf("The volume was not unmounted: the log was replayed.\n");
	if (any)
		printf("The copies of the header were written again.\n");
	if (r.nleak > 0) {
		printf("%s: %" PRIu64 " leaks\n", strict ? "NOT CLEAN" :
		    "CLEAN", r.nleak);
		return strict ? EX_LEFT : any ? EX_FIXED : EX_CLEAN;
	}
	printf("CLEAN%s\n", any ? ": repaired" : "");
	return any ? EX_FIXED : EX_CLEAN;
}

int
v5_run(char *const *paths, uint32_t n, enum mode mode, bool strict)
{
	advfs5_dev_t *v = calloc(n, sizeof(*v));
	uint32_t i, nopen;
	int rc = ADVFS_E_OK, ret = EX_OPER;

	if (v == NULL) {
		fprintf(stderr, "fsck_advfs: not enough memory\n");
		return EX_OPER;
	}
	for (nopen = 0; nopen < n && rc == ADVFS_E_OK; nopen++) {
		rc = advfs5_vol_open(&v[nopen], paths[nopen], mode != M_CHECK);
		if (rc == ADVFS_E_CORRUPT)
			fprintf(stderr, "%s: there is no good header of "
			    "version 5\n", paths[nopen]);
		if (rc != ADVFS_E_OK)
			continue;
		if (v[nopen].in_use)
			printf("%s: the volume is in use: what is reported "
			    "can be wrong.\n", paths[nopen]);
		if (v[nopen].newer) {
			printf("%s: the volume has features that this program "
			    "does not know\n", paths[nopen]);
			rc = ADVFS_E_BAD_VERSION;
		}
	}
	if (rc == ADVFS_E_OK)
		ret = run(v, n, mode, strict);
	for (i = 0; i < nopen; i++)
		advfs5_vol_close(&v[i]);
	free(v);
	return ret;
}
