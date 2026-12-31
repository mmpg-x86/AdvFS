/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * v5.c -- fsck_advfs for volumes of version 5
 *
 * If the volume was changed from version 4 and that was interrupted, it is
 * finished first.
 *
 * The check is made on what the log says after its replay in memory.  Only if
 * nothing is wrong with that, the log is replayed to the disk, and the copies
 * of the header are made equal to it.  A writable mount does both, too.  Then
 * leaks are freed and the sums of the free space and the use in the quotas
 * corrected, through the log.
 * That is certain, as the check knows the owner of each block then.  -y also
 * writes a damaged header again, from its newest copy, if the check finds
 * nothing wrong with that one, and fixed cells from a copy that is older.  In the
 * same way it makes a new log if a segment that was durable is damaged, and it
 * corrects errors in files and folders if the check knows what is right.  All
 * that is only written if no other error is left: lost cells and damaged blocks
 * of cells are not repaired yet.  Files without a name get one in the folder
 * lost+found when nothing else is wrong any more.  An index of a folder that is
 * wrong, or not kept up, is made empty first, then its blocks are freed, and
 * then it is made again: -p does that, too, as the names in the folder always count.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#include "advfs/advfs_errno.h"
#include "advfs5_check.h"
#include "advfs5_fs.h"
#include "advfs5_jrnl.h"
#include "advfs5_lost.h"
#include "advfs5_salvage.h"
#include "advfs5_vol.h"
#include "advfs_upgrade_end.h"

#include "fsck.h"

#define MAX_PASS	16U	/* a repair can show other errors */

/* The header and its copies.  Returns how much is wrong with them. */
static uint32_t
headers(const advfs5_dev_t *v, bool *differ)
{
	const char *why = NULL;
	uint32_t nerr = 0;

	if (v->hdrs.lost || v->hdrs.conflict) {
		printf("[ERR]  %s: %s\n", v->path, v->hdrs.lost ?
		    "the header is damaged, and one of its copies was used" :
		    "the header and its copies contradict each other");
		why = advfs5_vol_no_restore(v);
		nerr++;
	} else if (v->hdrs.best != ADVFS5_COPY_MAIN) {
		printf("[OLD]  %s: a change of the header was interrupted, and "
		    "a copy has it already\n", v->path);
		*differ = true;
	} else if (!advfs5_hdrs_same(&v->hdrs)) {
		printf("[OLD]  %s: the copies of the header are not equal to "
		    "it\n", v->path);
		*differ = true;
	}
	if (nerr > 0 || *differ)
		advfs5_hdrs_print(&v->hdrs, stdout);
	if (why != NULL)
		printf("The header cannot be written again: %s\n", why);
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

/* Everything on the disk has to be right now.  With more there can be errors that
 * the next pass repairs, and *more says whether there are. */
static int
again(advfs5_dev_t *v, uint32_t n, bool full, bool *more)
{
	FILE *null = fopen("/dev/null", "w");
	advfs5_check_res_t r;
	uint32_t i;
	bool ok = null != NULL;

	for (i = 0; ok && i < n; i++)
		ok = advfs5_vol_reread(&v[i]) == ADVFS_E_OK &&
		    advfs5_hdrs_same(&v[i].hdrs);
	ok = ok && advfs5_check(v, n, null, &r) == ADVFS_E_OK &&
	    !r.replay && !r.cut && !r.missing && !r.newer;
	/* With records that are not known these are left as they are */
	if (ok && r.nerr + r.nfix + (r.unknown ? 0 : r.nleak + r.nold +
	    r.nstale + (full ? 0 : r.nempty)) > 0) {
		ok = more != NULL;
		if (ok)
			*more = true;
	}
	if (null != NULL)
		fclose(null);
	if (ok)
		return EX_CLEAN;
	printf("[ERR]  the volume is not as it was written; run fsck again\n");
	return EX_OPER;
}

/* Why the volumes may not be written, or NULL.  Lost headers are no reason. */
static const char *
read_only(advfs5_dev_t *v, uint32_t n)
{
	const char *why = "the log cannot be read again";
	advfs5_jrnl_t j;

	if (advfs5_jrnl_load(&j, v, n) == ADVFS_E_OK) {
		why = advfs5_jrnl_refuse_lost(&j);
		advfs5_jrnl_free(&j);
	}
	return why;
}

/* All headers that are lost.  The next steps need them. */
static int
restore(advfs5_dev_t *v, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++) {
		if (!advfs5_vol_lost(&v[i]) ||
		    advfs5_vol_restore(&v[i]) == ADVFS_E_OK)
			continue;
		printf("[ERR]  %s: writing the header failed; run fsck again\n",
		    v[i].path);
		return EX_OPER;
	}
	return EX_CLEAN;
}

/* The headers, the log and the copies of the header, and what is in fix */
static int
write_out(advfs5_dev_t *v, uint32_t n, const advfs5_check_res_t *r, bool copies,
    const advfs5_fix_t *fix, bool full, bool *more)
{
	int ret = restore(v, n);
	uint32_t i;

	if (ret == EX_CLEAN)
		ret = replay(v, n, r->replay && !r->cut);
	for (i = 0; i < n && ret == EX_CLEAN && copies; i++) {
		if (advfs5_vol_copies(&v[i]) == ADVFS_E_OK)
			continue;
		printf("[ERR]  %s: writing the copies of the header failed\n",
		    v[i].path);
		ret = EX_OPER;
	}
	/* The new log comes at the end of that, also without repairs */
	if (ret == EX_CLEAN && (r->cut || fix->ncells + fix->nfirst +
	    fix->narea + fix->nsum + fix->nblock + fix->npatch > 0) &&
	    advfs5_fix_write(fix, v, n, r->newest) != ADVFS_E_OK) {
		printf("[ERR]  writing the repairs failed; run fsck again%s\n",
		    r->cut ? ", and replace the drive if that does not help" :
		    "");
		ret = EX_OPER;
	}
	return ret == EX_CLEAN ? again(v, n, full, more) : ret;
}

/* Files without a name are all that is wrong */
static int
lost_names(advfs5_dev_t *v, uint32_t n, const advfs5_check_res_t *r,
    const advfs5_fix_t *fix, bool *more)
{
	size_t done;
	int rc = advfs5_lost_names(v, n, r->newest, fix->lost, fix->nlost,
	    stdout, &done);

	if (rc == ADVFS_E_OK)
		return again(v, n, false, more);
	if (rc == ADVFS_E_SIZE_OVERFLOW)
		printf("NOT CLEAN: there is no space for the names of %zu "
		    "files; delete something, and run fsck again\n",
		    fix->nlost - done);
	else
		printf("[ERR]  writing the names failed; run fsck again\n");
	return rc == ADVFS_E_SIZE_OVERFLOW ? EX_LEFT : EX_OPER;
}

/* Folders whose index can be made again are all that is left.  *done of them
 * get one.  Without space for the others, *full is set. */
static int
indexes(advfs5_dev_t *v, uint32_t n, const advfs5_check_res_t *r,
    const advfs5_fix_t *fix, size_t *done, bool *full, bool *more)
{
	int rc = advfs5_make_indexes(v, n, r->newest, fix->index, fix->nindex,
	    done);

	if (rc == ADVFS_E_SIZE_OVERFLOW) {
		printf("There is no space for the indexes of all large "
		    "folders.  They work without one, but looking for a name "
		    "takes longer.\n");
		*full = true;
	} else if (rc != ADVFS_E_OK) {
		printf("[ERR]  writing the index of a folder failed; run fsck "
		    "again\n");
		return EX_OPER;
	}
	return again(v, n, *full, more);
}

/* What the last line says of an error: which run repairs it */
static const char *
advice(const advfs5_check_res_t *r, bool only_fix, bool only_lost, bool back,
    enum mode mode)
{
	if (only_fix && r->nmend > 0)
		return "; \"fsck_advfs -y\" repairs that";
	if (only_fix)
		return back ? "; \"fsck_advfs -y\" goes back to the older cells" :
		    "; \"fsck_advfs -p\" repairs that";
	if (!only_lost)
		return mode == M_CHECK || r->nerr == 0 ? "" :
		    ", as this repair of version 5 is not there yet";
	if (r->cut)
		return "; make a copy of the volume first, then \"fsck_advfs "
		    "-y\" makes a new log";
	return back ? "; \"fsck_advfs -y\" writes the header again, and goes "
	    "back to the older cells" :
	    "; \"fsck_advfs -y\" writes the header again";
}

/* After a repair the next check can find something else */
static const char *
nothing(bool first)
{
	return first ? "nothing was written" : "nothing more was written";
}

/* What the check says, with nerr more errors, where nlost are headers or a log
 * that can be written again.  EX_CLEAN if -y can go on.  There can be leaks. */
static int
verdict(int rc, const advfs5_check_res_t *r, uint32_t nerr, uint32_t nlost,
    enum mode mode, bool first)
{
	const bool only_lost = nerr == nlost && r->nerr == 0;
	/* Repairs that only -y makes */
	const bool back = r->nback + r->nmend > 0 && mode != M_ALL;

	if (rc == ADVFS_E_NOENT || r->missing) {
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
	if (r->replay && !r->cut && mode == M_CHECK)
		printf("The volume was not unmounted: the log was replayed in "
		    "memory only.\n");
	printf("%" PRIu64 " files, %" PRIu64 " folders, %" PRIu64 " other, %"
	    PRIu64 " of %" PRIu64 " blocks in use\n", r->nfile, r->nfolder,
	    r->nother, r->nused, r->nblk);
	if (r->newer) {
		printf("NOT KNOWN: the volume has something that this program "
		    "does not know\n");
		return EX_OPER;
	}
	if (nerr + r->nerr > 0 ? mode != M_ALL || !only_lost :
	    r->nfix > 0 && (mode == M_CHECK || back)) {
		printf("NOT CLEAN: %" PRIu64 " errors, %" PRIu64 " leaks%s%s%s\n",
		    nerr + r->nerr + r->nfix, r->nleak, mode == M_CHECK ? "" :
		    "; ", mode == M_CHECK ? "" : nothing(first), advice(r,
		    nerr + r->nerr == 0, only_lost, back, mode));
		return EX_LEFT;
	}
	return EX_CLEAN;
}

/* What a repair means for the quotas */
static void
quotas(const advfs5_check_res_t *r)
{
	static const char *const kind[] = { "users", "groups", "projects" };
	const uint32_t max = sizeof(r->off) / sizeof(r->off[0]);
	uint32_t i;

	for (i = 0; i < r->noff && i < max; i++)
		printf("The quotas for %s of fileset %" PRIu64 " were turned "
		    "off, so their limits are not enforced.\n",
		    kind[r->off[i].file - ADVFS5_FILE_USRQUOTA],
		    r->off[i].fileset);
	if (r->noff > max)
		printf("The same for %u more quotas.\n", r->noff - max);
	if (r->noff > 0)
		printf("Turn them on again: that counts the files.\n");
	if (r->nuse > 0)
		printf("The use of %" PRIu64 " users, groups and projects was "
		    "corrected in the quotas.\n", r->nuse);
}

/* The last line if nothing is written */
static int
leaks(const advfs5_check_res_t *r, bool strict, const char *why)
{
	if (why != NULL)
		printf("%s left as it is: %s\n", r->nleak + r->nold > 0 ||
		    r->nstale + r->nempty == 0 ? "The free space is" :
		    "The index of a folder is", why);
	if (r->nleak == 0) {
		printf("CLEAN\n");
		return EX_CLEAN;
	}
	printf("%s: %" PRIu64 " leaks%s\n", strict ? "NOT CLEAN" : "CLEAN",
	    r->nleak, why != NULL ? "" :
	    ", \"fsck_advfs -p\" frees the space");
	return strict ? EX_LEFT : EX_CLEAN;
}

/* Whether a volume was changed from version 4, but not to the end */
static bool
unfinished(const advfs5_dev_t *v, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		if (advfs_upgrade_left(&v[i]))
			return true;
	return false;
}

/* Finish that.  *done is set if something was written. */
static int
finish(advfs5_dev_t *v, uint32_t n, bool *done)
{
	uint32_t i;
	int rc;

	if (!unfinished(v, n) || read_only(v, n) != NULL)
		return EX_CLEAN;
	for (i = 0; i < n; i++) {
		if (!advfs_upgrade_left(&v[i]))
			continue;
		rc = advfs_upgrade_end(v, n, i);
		if (rc == ADVFS_E_OK) {
			printf("%s: the upgrade to version 5 was finished.\n",
			    v[i].path);
			*done = true;
		} else if (rc != ADVFS_E_CORRUPT) {
			printf("[ERR]  %s: finishing the upgrade to version 5 "
			    "failed; run fsck again\n", v[i].path);
			return EX_OPER;
		}
	}
	return EX_CLEAN;
}

/* One check, and then the repairs.  *more is set if there has to be another one
 * after that, and *full if there is no space for an index. */
static int
pass(advfs5_dev_t *v, uint32_t n, enum mode mode, bool strict, bool first,
    bool *full, bool *more)
{
	bool differ, any = false, lost = false, names, build;
	uint64_t cells;
	advfs5_check_res_t r, left;
	advfs5_fix_t fix;
	size_t done = 0;
	uint32_t i, nerr = 0, nlost = 0;
	const char *why = NULL, *keep = NULL;
	int rc, ret;

	for (i = 0; i < n; i++) {
		differ = false;
		nerr += headers(&v[i], &differ);
		any = any || differ;
		nlost += advfs5_vol_lost(&v[i]);
		lost = lost || v[i].hdrs.lost;
	}
	rc = advfs5_check_fix(v, n, stdout, &r, mode != M_CHECK ? &fix : NULL);
	/* No header is written if the filesystem as a whole forbids it */
	if (nlost > 0 && rc == ADVFS_E_OK && !r.missing && !r.newer &&
	    (why = read_only(v, n)) != NULL) {
		printf("The header cannot be written again: %s\n", why);
		nlost = 0;
		why = NULL;
	}
	any = any || nlost > 0;		/* the copies can differ, too */
	/* Another error, which the check has printed */
	if (rc == ADVFS_E_OK && r.cut) {
		nerr++;
		why = r.missing || r.newer ? NULL : read_only(v, n);
		if (why == NULL)
			nlost++;
		else
			printf("There can be no new log: %s\n", why);
		why = NULL;
	}
	if (*full)
		r.nempty = 0;
	left = r;
	if (rc == ADVFS_E_OK && r.unknown && !r.missing && !r.newer &&
	    r.nfix + r.nleak + r.nold > 0) {
		keep = "there are records that this program does not know, and "
		    "what looks wrong can be right because of them.  Use a "
		    "newer fsck_advfs";
		if (nerr + r.nerr + r.nfix > 0) {
			printf("NOT CLEAN: %" PRIu64 " errors, %" PRIu64
			    " leaks: this cannot be repaired: %s; %s\n", nerr +
			    r.nerr + r.nfix, r.nleak, keep, nothing(first));
			if (mode != M_CHECK)
				advfs5_fix_free(&fix);
			return EX_LEFT;
		}
		/* The log and the headers have nothing to do with that */
		r.nleak = r.nold = r.nstale = r.nempty = 0;
	}
	ret = verdict(rc, &r, nerr, nlost, mode, first);
	/* -p says so, too */
	if (ret == EX_CLEAN && mode == M_CHECK && any &&
	    (why = read_only(v, n)) != NULL) {
		printf("NOT CLEAN: the copies of the header cannot be written "
		    "again: %s\n", why);
		return EX_LEFT;
	}
	if (ret == EX_CLEAN && mode == M_CHECK && unfinished(v, n) &&
	    (why = read_only(v, n)) != NULL) {
		printf("NOT CLEAN: the upgrade to version 5 has not finished, "
		    "and cannot be finished: %s\n", why);
		return EX_LEFT;
	}
	if (ret == EX_CLEAN && mode == M_CHECK && unfinished(v, n)) {
		printf("NOT CLEAN: the upgrade to version 5 has not finished.  "
		    "Nothing is damaged, but the volume can only be mounted "
		    "read-only; \"fsck_advfs -p\" finishes it\n");
		return EX_LEFT;
	}
	/* Leaks do no harm */
	if (ret == EX_CLEAN && mode != M_CHECK && !r.replay && !any &&
	    r.nfix + r.nleak + r.nold + r.nstale + r.nempty > 0)
		why = read_only(v, n);
	if (why != NULL && r.nfix > 0) {
		printf("NOT CLEAN: this cannot be repaired: %s; %s\n", why,
		    nothing(first));
		advfs5_fix_free(&fix);
		return EX_LEFT;
	}
	if (ret != EX_CLEAN || mode == M_CHECK || why != NULL) {
		if (mode != M_CHECK)
			advfs5_fix_free(&fix);
		if (ret == EX_CLEAN)
			ret = leaks(&left, strict, keep != NULL ? keep : why);
		return ret;
	}
	/* That takes space, so everything else has to be right first.  A patch
	 * takes the file from the list of files to be deleted: the kernel must
	 * not see it there when it has a name. */
	names = r.nlost > 0 && !r.replay && !any && fix.npatch == 0 &&
	    r.nfix + r.nleak + r.nold == r.nlost;
	/* The same is true for an index */
	build = r.nempty > 0 && !r.replay && !any && r.nfix + r.nleak +
	    r.nold + r.nstale == 0;
	more = mode == M_ALL || r.nindex + r.nstale + r.nempty > 0 ? more :
	    NULL;
	if (names)
		ret = lost_names(v, n, &r, &fix, more);
	else if (build)
		ret = indexes(v, n, &r, &fix, &done, full, more);
	else if (r.replay || any || r.nfix + r.nleak + r.nold + r.nstale > 0)
		ret = write_out(v, n, &r, any, &fix, *full, more);
	cells = fix.ncells / 2U;
	advfs5_fix_free(&fix);
	if (ret != EX_CLEAN)
		return ret;
	if (lost)
		printf("The header was written again from a copy.\n");
	if (r.cut)
		printf("A new log was made.  All that could be replayed was "
		    "replayed before.\n");
	else if (r.replay)
		printf("The volume was not unmounted: the log was replayed.\n");
	if (any)
		printf("The copies of the header were written again.\n");
	if (cells > 0)
		printf("The fixed cells were written again from their copy.\n");
	if (r.nmend > r.nlost)
		printf("%" PRIu64 " errors in files and folders were "
		    "repaired.\n", r.nmend - r.nlost);
	quotas(&r);
	if (done > 0)
		printf("The indexes of %zu folders were made again.\n", done);
	if (r.nindex > 0)
		printf("%" PRIu64 " wrong indexes of folders were dropped.\n",
		    r.nindex);
	if (r.nfix - r.nmend - r.nuse - r.nindex > cells)
		printf("The bitmap or its summary was repaired.\n");
	if (r.nleak > 0)
		printf("Freed %" PRIu64 " areas that nothing used.\n",
		    r.nleak);
	if (r.nold > 0)
		printf("The sums of the free space were corrected.\n");
	any = any || r.cut || r.nfix + r.nleak + r.nold + r.nstale +
	    done > 0 || (more != NULL && *more);
	if (keep != NULL) {
		ret = leaks(&left, strict, keep);
		return ret == EX_CLEAN && any ? EX_FIXED : ret;
	}
	if (more != NULL && *more)
		return EX_FIXED;
	printf("CLEAN%s\n", any ? ": repaired" : "");
	return any ? EX_FIXED : EX_CLEAN;
}

static int
run(advfs5_dev_t *v, uint32_t n, enum mode mode, bool strict)
{
	bool more = false, any = false, full = false;
	const char *why;
	uint32_t i;
	int ret;

	/* This comes before all other writes */
	if (mode != M_CHECK) {
		ret = finish(v, n, &any);
		if (ret != EX_CLEAN)
			return ret;
	}
	ret = pass(v, n, mode, strict, !any, &full, &more);
	for (i = 1; more && ret == EX_FIXED && i < MAX_PASS; i++) {
		printf("There is more to repair now:\n");
		more = false;
		any = true;
		ret = pass(v, n, mode, strict, false, &full, &more);
	}
	if (more && ret == EX_FIXED) {
		printf("NOT CLEAN: run fsck again\n");
		return EX_LEFT;
	}
	/* With a repair it can be possible now */
	if (mode != M_CHECK && (ret == EX_CLEAN || ret == EX_FIXED)) {
		if (finish(v, n, &any) != EX_CLEAN)
			return EX_OPER;
		if (unfinished(v, n)) {
			why = read_only(v, n);
			printf("NOT CLEAN: the upgrade to version 5 cannot be "
			    "finished%s%s\n", why != NULL ? ": " : "",
			    why != NULL ? why : "");
			return EX_LEFT;
		}
	}
	return any && ret == EX_CLEAN ? EX_FIXED : ret;
}

static void
close_all(advfs5_dev_t *v, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		advfs5_vol_close(&v[i]);
	free(v);
}

/* Open the volumes, and leave out those that do not belong to the others any
 * more: *nused are left.  NULL: this has been reported.  All *nopen have to be
 * closed with close_all(). */
static advfs5_dev_t *
open_all(char *const *paths, uint32_t n, bool rw, uint32_t *nopen,
    uint32_t *nused)
{
	advfs5_dev_t *v = calloc(n, sizeof(*v));
	int rc = ADVFS_E_OK;
	uint32_t i;

	*nopen = 0;
	*nused = n;
	if (v == NULL) {
		fprintf(stderr, "fsck_advfs: not enough memory\n");
		return NULL;
	}
	for (i = 0; i < n && rc == ADVFS_E_OK; i++) {
		rc = advfs5_vol_open(&v[i], paths[i], rw);
		if (rc == ADVFS_E_CORRUPT)
			fprintf(stderr, "%s: there is no good header of "
			    "version 5.  Leave it out if it was removed from "
			    "the filesystem.\n", paths[i]);
		*nopen = i + 1U;
		if (rc != ADVFS_E_OK)
			continue;
		v[i].cut_log = true;
		if (v[i].in_use)
			printf("%s: the volume is in use: what is reported "
			    "can be wrong.\n", paths[i]);
		if (v[i].newer) {
			printf("%s: the volume has features that this program "
			    "does not know\n", paths[i]);
			rc = ADVFS_E_BAD_VERSION;
		}
	}
	if (rc == ADVFS_E_OK) {
		rc = advfs5_fs_pick(v, nused, stdout);
		if (rc != ADVFS_E_OK)
			fprintf(stderr, "fsck_advfs: not enough memory\n");
	}
	if (rc == ADVFS_E_OK)
		return v;
	close_all(v, *nopen);
	return NULL;
}

int
v5_run(char *const *paths, uint32_t n, enum mode mode, bool strict)
{
	uint32_t nopen, nused;
	advfs5_dev_t *v = open_all(paths, n, mode != M_CHECK, &nopen, &nused);
	int ret;

	if (v == NULL)
		return EX_OPER;
	ret = run(v, nused, mode, strict);
	close_all(v, nopen);
	return ret;
}

int
v5_save(char *const *paths, uint32_t n, const char *dir)
{
	uint32_t nopen, nused;
	advfs5_dev_t *v = open_all(paths, n, false, &nopen, &nused);
	int rc;

	if (v == NULL)
		return EX_OPER;
	rc = advfs5_salvage(v, nused, dir, 0, stdout);
	close_all(v, nopen);
	return rc == ADVFS_E_OK ? EX_CLEAN : rc == ADVFS_E_CORRUPT ? EX_LEFT :
	    EX_OPER;
}
