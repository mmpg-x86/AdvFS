/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fsck_advfs -- check and repair an AdvFS domain
 *
 * Usage: fsck_advfs [-n | -p | -y] [-v] [--strict] volume ...
 *        fsck_advfs -S directory volume ...
 *        fsck_advfs -n --upgrade [-l size] volume
 *        fsck_advfs -U undo-file [-l size] volume
 *        fsck_advfs -R undo-file volume
 *
 * Without an option, or with -n, nothing is written.  -p makes the repairs
 * that cannot lose anything and stops if there is more to do; -y (--repair)
 * makes all repairs.  -S copies all files that can be read to a directory.
 * --upgrade tells whether a volume of version 4 can become one of version 5,
 * -U makes it one, and -R takes that back.
 *
 * A journal that needs replay is replayed first, in memory if nothing may be
 * written.  Repairs are tried in memory too, and go to the disk only when a
 * whole check of the result has nothing more to repair.  The replayed journal
 * is written before them.
 *
 * Space and files that nothing refers to are leaks.  A crash can leave them
 * behind and they do no harm, so they do not make a volume unclean, unless
 * --strict is given.
 *
 * The exit status is that of fsck(8): 0 clean, 1 repaired, 4 errors left,
 * 8 operational error, 16 usage.
 *
 * Volumes of version 5 have a part of their own, v5.c.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_validate.h"
#include "advfs5_jrnl.h"
#include "advfs5_vol.h"
#include "advfs_check.h"
#include "advfs_io_posix.h"
#include "advfs_jrnl.h"
#include "advfs_salvage.h"
#include "advfs_upgrade.h"
#include "advfs_upgrade_back.h"
#include "advfs_upgrade_restore.h"
#include "advfs_upgrade_run.h"
#include "advfs_upgrade_undo.h"

#include "fsck.h"

static int
usage(void)
{
	fprintf(stderr,
	    "usage: fsck_advfs [-n | -p | -y] [-v] [--strict] volume ...\n"
	    "       fsck_advfs -S directory volume ...\n"
	    "       fsck_advfs -n --upgrade [-l size] volume\n"
	    "       fsck_advfs -U undo-file [-l size] volume\n"
	    "       fsck_advfs -R undo-file volume\n"
	    "       fsck_advfs [-n] --finish-upgrade volume\n"
	    "  -n        check only (default)\n"
	    "  -p, -a    make the repairs that cannot lose anything\n"
	    "  -y        make all repairs (also --repair)\n"
	    "  -v        print every message\n"
	    "  --strict  space or files without owner count as errors\n"
	    "  -S dir    copy all files that can be read to dir\n"
	    "  --upgrade  tell whether the volume can be changed to version "
	    "5\n"
	    "  -U file   change it to version 5.  What leads back goes to a new "
	    "file on\n"
	    "            another volume; \"none\" does without one\n"
	    "  -R file   make it version 4 again, if nothing has written to it "
	    "since\n"
	    "  -l size   size of the new log, such as 16m\n"
	    "  --finish-upgrade  write the header again that a power cut has "
	    "damaged in an\n"
	    "            upgrade, if there is no undo file; -n only tells "
	    "whether it can be\n");
	return EX_USAGE_;
}

static enum advfs5_kind
kind(const char *path)
{
	enum advfs5_kind k = ADVFS5_KIND_NO;
	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);

	if (fd >= 0) {
		k = advfs5_vol_kind(fd);
		(void)close(fd);
	}
	return k;
}

/* Whether it certainly has version 5, with a header that can be used */
static bool
is_v5(const char *path)
{
	advfs5_dev_t v;
	bool good;
	int rc;

	if (kind(path) != ADVFS5_KIND_YES)
		return false;
	rc = advfs5_vol_open(&v, path, false);
	good = rc == ADVFS_E_OK;
	advfs5_vol_close(&v);
	return good;
}

/* Whether the upgrade got to clearing what is left of version 4 */
static bool
first_cleared(int fd)
{
	static const uint8_t zero[512];
	uint8_t top[512];		/* where that page has its header */

	return pread(fd, top, sizeof(top), (off_t)ADVFS_UPGRADE_FIRST *
	    ADVFS_PGSZ) == (ssize_t)sizeof(top) &&
	    memcmp(top, zero, sizeof(top)) == 0;
}

/* The open volume can have version 5, but its main header does not say so: show
 * what is known of it, and what helps */
static void
show_hdrs(const char *path, int fd, bool in_use)
{
	bool good, left = false;
	advfs5_hdrs_t hs;
	int i;

	good = advfs5_hdrs_read(fd, advfs_io_posix_size(fd), &hs);
	printf("%s:%s\n", path, in_use ? " it is in use, so this can be wrong" :
	    "");
	advfs5_hdrs_print(&hs, stdout);
	for (i = 0; i < ADVFS5_COPIES; i++)
		left = left || hs.copy[i].state == ADVFS5_HDR_UNFINISHED;
	if (left && !good) {
		printf("An upgrade to version 5 was interrupted, or the header "
		    "was damaged later.  With its\nundo file, \"fsck_advfs -R "
		    "undo-file %s\" makes the volume one of\nversion 4 again, "
		    "if nothing has written to it since.  ", path);
		if (first_cleared(fd))
			printf("Without that file,\n\"fsck_advfs -n "
			    "--finish-upgrade %s\" tells whether the\nheader "
			    "of version 5 can be written again.\n", path);
		else
			printf("Without that file, write the\n96 bytes that "
			    "the upgrade has printed, and 416 zeros, to byte "
			    "%u, and then run\n\"fsck_advfs -n\"\n",
			    ADVFS5_HDR_POS);
	}
}

/* advfs_dom_open() has refused it */
static void
show_v5(const char *path)
{
	advfs5_dev_t v;
	int rc;

	if (kind(path) == ADVFS5_KIND_NO)
		return;
	rc = advfs5_vol_open(&v, path, false);
	if (rc == ADVFS_E_OK || rc == ADVFS_E_CORRUPT)
		show_hdrs(path, v.fd, v.in_use);
	advfs5_vol_close(&v);
}

/* Neither a superblock nor the first page of the RBMT */
static bool
no_advfs(advfs_dom_t *dom)
{
	uint8_t pg[ADVFS_PGSZ];
	uint32_t i, magic;

	for (i = 0; i < dom->nvol; i++) {
		if (advfs_dom_read(dom, dom->vol[i].vd, MSFS_FAKE_SB_BLK,
		    pg) != ADVFS_E_OK)
			return false;	/* not known */
		memcpy(&magic, pg + MSFS_MAGIC_OFFSET, sizeof(magic));
		if (ADVFS_R32(magic) == MSFS_MAGIC)
			continue;
		if (advfs_dom_read(dom, dom->vol[i].vd, MSFS_RESERVED_BLKS,
		    pg) != ADVFS_E_OK)
			return false;
		if (advfs_bmt_page_validate((const void *)pg) == ADVFS_E_OK)
			continue;
		fprintf(stderr, "fsck_advfs: %s: this is not an AdvFS "
		    "volume\n", dom->vol[i].path);
		return true;
	}
	return false;
}

/*
 * Replay the journal in memory.  Returns an exit code, EX_CLEAN to go on.
 * Nothing is written before the check has seen that the maps of the metadata,
 * which the replay goes by, are right.
 */
static int
replay(advfs_dom_t *dom, enum mode mode, uint32_t *nerr, uint32_t *junk,
    bool *replayed, FILE *out)
{
	advfs_replay_t rr;
	advfs_jrnl_t j;
	int rc, ret = EX_CLEAN;

	*replayed = false;
	*junk = 0;
	rc = advfs_jrnl_load(dom, &j, false);
	if (rc == ADVFS_E_IO || rc == ADVFS_E_NOMEM) {
		fprintf(out, "[ERR]  the journal cannot be read\n");
		advfs_jrnl_free(&j);
		return EX_OPER;
	}
	if (rc != ADVFS_E_OK) {
		/* The check has more to say about a damaged map */
		fprintf(out, "[ERR]  there is no usable journal\n");
		(*nerr)++;
		goto out;
	}
	*junk = j.njunk;
	if (j.njunk > 0)
		fprintf(out, "[ERR]  %u of %u pages of the journal are damaged%s\n",
		    j.njunk, j.npages, j.clean && !j.empty ? "" :
		    ": the last changes can be missing");
	if (j.clean)
		goto out;
	/* What was on them would be lost for good */
	if (j.njunk > 0 && mode == M_PREEN)
		(*nerr)++;

	rc = advfs_jrnl_replay(dom, &j, 0, &rr, out);
	if (rc == ADVFS_E_OK)
		rc = advfs_jrnl_clear(dom, &j);
	if (rc == ADVFS_E_OK && rr.nfail == 0) {
		*replayed = mode == M_ALL ||
		    (mode == M_PREEN && j.njunk == 0);
		fprintf(out, "The volume was not unmounted: replayed %u "
		    "transactions%s.\n", rr.ntxn,
		    *replayed ? "" : " in memory only");
		goto out;
	}

	if (rr.err != 0 || rc == ADVFS_E_IO || rc == ADVFS_E_NOMEM ||
	    advfs_dom_nio(dom) > 0) {
		fprintf(out, "[ERR]  the journal cannot be replayed: %s\n",
		    rr.err == ADVFS_E_IO || rc == ADVFS_E_IO ||
		    advfs_dom_nio(dom) > 0 ?
		    "read error" : "not enough memory");
		ret = EX_OPER;
		goto out;
	}

	/* The kernel does not mount such a volume for writing */
	(*nerr)++;
	if (rc != ADVFS_E_OK) {
		fprintf(out, "[ERR]  the journal cannot be replayed (error %d)\n",
		    rc);
		advfs_dom_discard(dom);
		advfs_dom_load(dom);
		if (mode == M_ALL) {
			fprintf(out, "       going on without it\n");
			if (advfs_jrnl_clear(dom, &j) != ADVFS_E_OK)
				ret = EX_OPER;
		}
	} else {
		fprintf(out, "[ERR]  %u records of the journal cannot be "
		    "replayed%s\n", rr.nfail,
		    mode == M_ALL ? ": going on without them" : "");
	}
out:
	advfs_jrnl_free(&j);
	return ret;
}

/* The old records are of no use after a repair, only a danger */
static int
reset(advfs_dom_t *dom)
{
	if (advfs_jrnl_reset(dom, true) == ADVFS_E_OK)
		return EX_CLEAN;
	printf("[ERR]  the changes are written, but the old records of the "
	    "journal cannot be cleared\n");
	return EX_OPER;
}

/*
 * Write the changes.  A signal has to wait: half of them on the disk is worse
 * than before.  With empty the old records of the journal go, too.
 */
static int
write_out(advfs_dom_t *dom, bool empty)
{
	sigset_t set, old;
	int rc, ret = EX_CLEAN;

	sigemptyset(&set);
	sigaddset(&set, SIGHUP);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	(void)sigprocmask(SIG_BLOCK, &set, &old);
	rc = advfs_dom_commit(dom);
	if (rc != ADVFS_E_OK) {
		printf("[ERR]  writing the changes failed; run fsck again\n");
		ret = EX_OPER;
	} else if (empty) {
		ret = reset(dom);
	}
	(void)sigprocmask(SIG_SETMASK, &old, NULL);
	return ret;
}

/* Write only what the replay changed, without the repairs */
static int
replay_only(advfs_dom_t *dom)
{
	advfs_replay_t rr;
	advfs_jrnl_t j;
	uint32_t n = 0;
	int rc;

	advfs_dom_discard(dom);
	advfs_dom_load(dom);
	rc = advfs_jrnl_load(dom, &j, false);
	if (rc == ADVFS_E_OK)
		rc = advfs_jrnl_replay(dom, &j, 0, &rr, NULL);
	if (rc == ADVFS_E_OK)
		rc = advfs_jrnl_orphans(dom, &n);
	if (rc == ADVFS_E_OK)
		rc = n > 0 ? advfs_jrnl_keep(dom, &j) :
		    advfs_jrnl_clear(dom, &j);
	advfs_jrnl_free(&j);
	if (rc != ADVFS_E_OK) {
		printf("[ERR]  the journal cannot be replayed again\n");
		return EX_OPER;
	}
	return write_out(dom, true);
}

/*
 * Write the replayed journal, or that it is given up, and then make the
 * repairs in r again.  If they went to the disk together, a crash half way
 * would leave a journal that is replayed over a part of them.
 */
static int
replay_first(advfs_dom_t *dom, enum mode mode, const advfs_check_opt_t *opt,
    const advfs_check_res_t *r, uint32_t junk)
{
	advfs_check_opt_t quiet = *opt;
	uint32_t nerr = 0, njunk;
	advfs_check_res_t again;
	bool replayed;
	FILE *null;
	int ret;

	null = fopen("/dev/null", "w");
	if (null == NULL) {
		printf("[ERR]  /dev/null cannot be opened, nothing was "
		    "repaired\n");
		return EX_OPER;
	}
	advfs_dom_discard(dom);
	advfs_dom_load(dom);
	ret = replay(dom, mode, &nerr, &njunk, &replayed, null);
	if (ret == EX_CLEAN && junk > 0 &&
	    advfs_jrnl_scrub(dom) != ADVFS_E_OK)
		ret = EX_OPER;
	if (ret != EX_CLEAN)
		printf("[ERR]  the journal cannot be replayed again, nothing "
		    "was repaired\n");
	else
		ret = write_out(dom, true);
	if (ret == EX_CLEAN) {
		quiet.out = null;
		advfs_check(dom, &quiet, &again);
		if (again.nomem || again.fatal || again.unstable ||
		    again.nfixed != r->nfixed || again.nleft != r->nleft ||
		    advfs_dom_nio(dom) > 0) {
			printf("[ERR]  the journal was replayed, but the "
			    "repairs cannot be made again; run fsck again\n");
			ret = EX_OPER;
		}
	}
	fclose(null);
	return ret;
}

/* Whether the kernel can mount the volume without a replay */
static bool
journal_ok(advfs_dom_t *dom)
{
	advfs_jrnl_t j;
	bool ok;

	advfs_dom_load(dom);
	ok = advfs_jrnl_load(dom, &j, false) == ADVFS_E_OK && j.clean;
	advfs_jrnl_free(&j);
	return ok;
}

static void
summary(const advfs_check_res_t *r)
{
	if (r->fatal)
		return;
	printf("%u files, %u directories, %u other, %llu of %llu blocks "
	    "allocated\n", r->nfiles, r->ndirs, r->nother,
	    (unsigned long long)r->nused, (unsigned long long)r->ntotal);
}

static int
run(advfs_dom_t *dom, enum mode mode, bool verbose, bool strict)
{
	advfs_check_opt_t opt = { stdout, mode != M_CHECK, mode == M_ALL,
	    verbose, false, NULL, NULL };
	advfs_check_res_t r;
	uint32_t jerr = 0, junk;
	bool replayed, changed, dirty;
	int ret;

	ret = replay(dom, mode, &jerr, &junk, &replayed, stdout);
	if (ret != EX_CLEAN)
		return ret;
	dirty = dom->nchanged > 0;
	if (mode == M_CHECK && junk > 0)
		jerr++;

	/* Without a usable one -y goes on, as nobody can replay it */
	opt.no_journal = mode == M_ALL && jerr > 0;
	advfs_check(dom, &opt, &r);
	summary(&r);
	/* Also those that did not stop the check */
	if (r.nio < advfs_dom_nio(dom))
		r.nio = advfs_dom_nio(dom);
	if (r.nio > 0)
		printf("%u read errors: the device may be failing, copy it "
		    "first.\n", r.nio);

	if (r.nomem)
		return EX_OPER;		/* says nothing about the volume */

	if (mode == M_CHECK) {
		if (r.missing_vol) {
			printf("INCOMPLETE: give all volumes of the domain, "
			    "and no others\n");
			return EX_OPER;
		}
		if (jerr + r.nerr > 0) {
			printf("NOT CLEAN: %u errors, %u leaks\n",
			    jerr + r.nerr, r.nleak);
			return r.nio ? EX_OPER : EX_LEFT;
		}
		if (r.nio > 0) {
			printf("NOT KNOWN: not everything could be read\n");
			return EX_OPER;
		}
		if (r.nleak > 0) {
			printf("%s: %u leaks, \"fsck_advfs -p\" frees "
			    "the space or puts the files in lost+found\n",
			    strict ? "NOT CLEAN" : "CLEAN",
			    r.nleak);
			return strict ? EX_LEFT : EX_CLEAN;
		}
		printf("CLEAN\n");
		return EX_CLEAN;
	}

	if (r.missing_vol) {
		printf("Nothing repaired: give all volumes of the domain, and "
		    "no others.\n");
		return EX_OPER;
	}
	if (r.nio > 0) {
		printf("NOT CLEAN: nothing was written because of the read "
		    "errors, not even the journal was replayed.\n");
		return EX_OPER;
	}
	if (r.fatal || r.unstable) {
		printf("NOT CLEAN: this damage cannot be repaired.  Nothing "
		    "was written, not even the journal was replayed.  Save "
		    "the files with -S.\n");
		return EX_LEFT;
	}
	if (mode == M_PREEN && (r.nunsafe > 0 || jerr > 0)) {
		/* The replay could write to blocks that are also a file's */
		replayed = replayed && !r.shared;
		if (replayed && replay_only(dom) != EX_CLEAN)
			return EX_OPER;
		printf("NOT CLEAN: some repairs can lose data, so nothing "
		    "%swas repaired.  Use -y to make all of them, or -S first "
		    "to save the files.\n", replayed ? "but the journal " : "");
		return EX_LEFT;
	}
	/* Not before the check gave a file its own copy of shared blocks */
	if (junk > 0 && advfs_jrnl_scrub(dom) != ADVFS_E_OK) {
		printf("[ERR]  the damaged pages of the journal cannot be "
		    "cleared, nothing was repaired\n");
		return EX_OPER;
	}
	changed = dom->nchanged > 0;
	/* The replay alone could write to blocks that are also a file's */
	if (dirty && r.nfixed > 0 && !r.shared &&
	    replay_first(dom, mode, &opt, &r, junk) != EX_CLEAN)
		return EX_OPER;
	/* While something is wrong the blocks can also be those of a file */
	if (changed && write_out(dom, r.nleft == 0 || !r.shared) != EX_CLEAN)
		return EX_OPER;
	if (r.nfixed > 0)
		printf("%u repairs written.\n", r.nfixed);
	if (r.nfreed > 0)
		printf("Freed %llu blocks that were allocated, but that "
		    "nothing used.\n", (unsigned long long)r.nfreed);
	if (junk > 0)
		printf("Cleared the damaged pages of the journal.\n");
	if (jerr > 0 && !journal_ok(dom))
		r.nleft += jerr;
	if (r.nleft > 0 || (strict && r.nleak_left > 0)) {
		printf("NOT CLEAN: %u errors and %u leaks are left\n", r.nleft,
		    r.nleak_left);
		return EX_LEFT;
	}
	if (r.nfixed == 0 && jerr == 0 && junk == 0) {
		printf("CLEAN: %s\n", replayed ?
		    "the journal was replayed, nothing else to fix" :
		    "nothing to fix");
		return EX_CLEAN;
	}
	printf("CLEAN: repaired\n");
	return EX_FIXED;
}

/* One letter of an option.  False if there is no such option. */
static bool
letter(char c, enum mode *mode, int *nmode, bool *verbose)
{
	enum mode m;

	switch (c) {
	case 'n':
		m = M_CHECK;
		break;
	case 'p':
	case 'a':
		m = M_PREEN;
		break;
	case 'y':
		m = M_ALL;
		break;
	case 'v':
		*verbose = true;
		return true;
	case 'f':
		return true;	/* there is no other way */
	default:
		return false;
	}
	/* Two different ones: do not guess which one was meant */
	if ((*nmode)++ > 0 && m != *mode)
		return false;
	*mode = m;
	return true;
}

/* A number of bytes for the log, 0 if it cannot have so many */
static uint64_t
log_bytes(const char *s)
{
	unsigned int shift = 0;
	uint64_t v;
	char *end;

	if (*s < '0' || *s > '9')
		return 0;	/* strtoull() takes a sign and spaces */
	errno = 0;
	v = (uint64_t)strtoull(s, &end, 10);
	if (*end == 'k' || *end == 'K')
		shift = 10;
	else if (*end == 'm' || *end == 'M')
		shift = 20;
	if (shift != 0)
		end++;
	if (errno != 0 || *end != '\0' || v > ADVFS5_JRNL_NEW_MAX)
		return 0;
	v <<= shift;
	return v < advfs5_jrnl_min(ADVFS_UPGRADE_BLK) ||
	    v > ADVFS5_JRNL_NEW_MAX || v % ADVFS5_HDR_UNIT != 0 ? 0 : v;
}

/* Change it to version 5 */
static int
upgrade(advfs_dom_t *dom, const char *undo, uint64_t log_size, bool verbose)
{
	const bool none = strcmp(undo, "none") == 0;
	const struct advfs_upgrade_how how = {
		.undo = none ? NULL : undo, .log_size = log_size,
		.verbose = verbose,
	};
	enum advfs_upgrade_state state;
	int rc;

	/* Whether it is clean or not, this has the reason, and a way out */
	if (dom->nvol != 1U || dom->vol[0].vd != 1U ||
	    !advfs_dom_complete(dom)) {
		(void)advfs_upgrade_check(dom, verbose, stdout);
		printf("The volume was not changed.\n");
		return EX_OPER;
	}
	/* Leaks, too, are gone after a repair, and not after this */
	rc = run(dom, M_CHECK, verbose, true);
	if (rc != EX_CLEAN || dom->nchanged > 0) {
		printf("The volume was not changed: only one that is clean and "
		    "unmounted can be upgraded.%s\n", rc == EX_CLEAN ||
		    rc == EX_LEFT ? "  Run \"fsck_advfs -p\" first." : "");
		return EX_OPER;
	}
	(void)advfs_upgrade_run(dom, &how, stdout, &state);
	switch (state) {
	case ADVFS_UPGRADE_OLD:
		printf("The volume still has version 4, with all its files.\n");
		return EX_OPER;
	case ADVFS_UPGRADE_UNSURE:
		printf("It is not known whether the volume has version 4 or 5 "
		    "now: \"fsck_advfs -n\" tells it.\n");
		return EX_OPER;
	case ADVFS_UPGRADE_NEW:
		printf("The volume has version 5, but the upgrade has not "
		    "finished.  Run \"fsck_advfs -p\".\n");
		return EX_OPER;
	case ADVFS_UPGRADE_UNCHECKED:
		printf("The volume has version 5, but its check did not end "
		    "well.  Do not mount or repair it\nyet: \"fsck_advfs -n\" "
		    "checks it again.\n");
		if (!none)
			printf("Until something writes to it, and a repair "
			    "does, too, \"fsck_advfs -R %s\"\nmakes it version "
			    "4 again.\n", undo);
		return EX_OPER;
	case ADVFS_UPGRADE_DONE:
		break;
	}
	printf("The volume has version 5 now.\n");
	if (!none)
		printf("Mount it read-only first, and look at the files.  Until "
		    "something writes to it,\n\"fsck_advfs -R %s\" makes it "
		    "version 4 again.  After that only a backup does.\n",
		    undo);
	return EX_FIXED;
}

static int
go_back(char *path, const char *undo)
{
	const struct advfs_back_how how = { .undo = undo };
	enum advfs_back_state state;
	const int rc = advfs_upgrade_back(path, &how, stdout, &state);

	if (rc == ADVFS_E_OK) {
		printf("The volume has version 4.\n");
		return state == ADVFS_BACK_NOTHING ? EX_CLEAN : EX_FIXED;
	}
	if (state == ADVFS_BACK_NOTHING)
		printf("The volume was not changed%s.\n",
		    rc == ADVFS_E_CORRUPT ? "" : rc == ADVFS_E_NOMEM ?
		    ": there is not enough memory" :
		    ": not everything could be opened and read");
	else if (state == ADVFS_BACK_UNSURE)
		printf("Not everything could be written.  Do the same again; "
		    "the undo file is still needed.\n");
	else if (state == ADVFS_BACK_UNCHECKED)
		printf("The volume has version 4, but its check did not end "
		    "well: \"fsck_advfs -n\" checks it\nagain.\n");
	else
		printf("The volume has version 4, but not all of what the "
		    "upgrade had left could be cleared.\n");
	return EX_OPER;
}

/* The header is damaged, and the undo file is lost */
static int
finish_upgrade(const char *path, bool write)
{
	const struct advfs_restore_how how = { .write = write };
	enum advfs_restore_state state;
	const int rc = advfs_upgrade_restore(path, &how, stdout, &state);

	if (rc == ADVFS_E_OK && !write) {
		printf("The volume had version 5, without errors, and its "
		    "header can be written again.\nWith the undo file, "
		    "\"fsck_advfs -R\" is the better way: it goes back to "
		    "version 4.\nIf the volume was in use with version 4 "
		    "after an upgrade that was given up, this\nbrings back the "
		    "day of that upgrade, and all changes since then are "
		    "lost.  Then copy\nthe volume first, and try "
		    "\"fsck_advfs -S\".\n");
		return EX_CLEAN;
	}
	if (rc == ADVFS_E_OK) {
		printf("The volume has version 5, and its upgrade is "
		    "finished.\n");
		return EX_FIXED;
	}
	if (state == ADVFS_RESTORE_NOTHING)
		printf("The volume was not changed%s.\n",
		    rc == ADVFS_E_CORRUPT ? "" : rc == ADVFS_E_NOMEM ?
		    ": there is not enough memory" :
		    ": not everything could be opened and read");
	else if (state == ADVFS_RESTORE_UNSURE)
		printf("The header could not be written.  Do the same "
		    "again.\n");
	else
		printf("The volume has version 5, but the upgrade has not "
		    "finished.  Run \"fsck_advfs -p\".\n");
	return EX_OPER;
}

/* A copy of the header of an upgrade that was given up.  Nobody may take it for
 * the header later. */
static int
forget_upgrade(advfs_dom_t *dom, int ret)
{
	bool any = false;
	uint32_t i;
	int rc;

	for (i = 0; i < dom->nvol; i++) {
		rc = advfs_upgrade_forget(dom->vol[i].fd, dom->vol[i].path,
		    &any);
		if (rc != ADVFS_E_OK) {
			printf("%s: what is left of an upgrade to version 5 "
			    "could not be cleared\n", dom->vol[i].path);
			return EX_OPER;
		}
		if (any) {
			printf("%s: what was left of an upgrade to version 5 "
			    "was cleared\n", dom->vol[i].path);
			ret = EX_FIXED;
		}
	}
	return ret;
}

/* Only a trial: nothing is written */
static int
try_upgrade(advfs_dom_t *dom, uint64_t log_size, bool verbose)
{
	advfs_upgrade_plan_t plan;
	int rc = advfs_upgrade_check(dom, verbose, stdout);

	if (rc == ADVFS_E_OK) {
		rc = advfs_upgrade_plan(dom, log_size, false, &plan, stdout);
		if (rc == ADVFS_E_OK && !plan.enough)
			rc = ADVFS_E_CORRUPT;
		advfs_upgrade_plan_free(&plan);
	}
	if (rc == ADVFS_E_OK) {
		printf("Nothing on this volume forbids the upgrade to version "
		    "5.\n");
		return EX_CLEAN;
	}
	printf("%s\n", rc == ADVFS_E_CORRUPT ?
	    "This volume cannot be upgraded as it is." : rc == ADVFS_E_NOMEM ?
	    "Not known: there is not enough memory.  Try it on a larger "
	    "machine." :
	    "Not known: not everything could be read.  The device may be "
	    "failing, copy it first.");
	return EX_OPER;
}

int
main(int argc, char *argv[])
{
	enum mode mode = M_CHECK;
	const char *salvage = NULL, *undo = NULL, *back = NULL, *log = NULL;
	const char **file;
	uint64_t log_size = 0;
	bool verbose = false, strict = false, up = false, ok = true;
	bool end = false;
	const advfs_volume_t *v;
	advfs_dom_t dom;
	int i, k, rc, flags, ret, nmode = 0;

	for (i = 1; i < argc && argv[i][0] == '-'; i++) {
		const char *a = argv[i];

		if (strcmp(a, "--") == 0) {
			i++;
			break;
		}
		if (strcmp(a, "--repair") == 0) {
			ok = letter('y', &mode, &nmode, &verbose);
		} else if (strcmp(a, "--strict") == 0) {
			strict = true;
		} else if (strcmp(a, "--upgrade") == 0) {
			up = true;
		} else if (strcmp(a, "--finish-upgrade") == 0) {
			end = true;
		} else if (strcmp(a, "-S") == 0 || strcmp(a, "-U") == 0 ||
		    strcmp(a, "-R") == 0 || strcmp(a, "-l") == 0) {
			file = a[1] == 'S' ? &salvage : a[1] == 'U' ? &undo :
			    a[1] == 'R' ? &back : &log;
			if (++i >= argc || (*file != NULL && a[1] != 'S'))
				return usage();
			*file = argv[i];
		} else {
			for (ok = *++a != '\0'; ok && *a != '\0'; a++)
				ok = letter(*a, &mode, &nmode, &verbose);
		}
		if (!ok)
			return usage();
	}
	if (i >= argc || (salvage != NULL && mode != M_CHECK))
		return usage();
	if (up && (salvage != NULL || strict || mode != M_CHECK))
		return usage();
	if (end && (up || strict || undo != NULL || back != NULL ||
	    salvage != NULL || mode != M_CHECK || argc - i != 1))
		return usage();
	if (up && nmode == 0) {
		fprintf(stderr, "fsck_advfs: --upgrade is only a trial, "
		    "together with -n; -U changes the volume\n");
		return EX_USAGE_;
	}
	/* These do one thing, to one volume.  Those who give several to -U get
	 * the reason later. */
	if ((undo != NULL || back != NULL) && (up || strict || nmode > 0 ||
	    salvage != NULL || (undo != NULL && back != NULL) ||
	    (back != NULL && argc - i != 1)))
		return usage();
	if (log != NULL && ((!up && undo == NULL) ||
	    (log_size = log_bytes(log)) == 0)) {
		fprintf(stderr, "fsck_advfs: -l is for the log of an upgrade, "
		    "with %llu KiB to %u MiB in steps of 64 KiB\n",
		    (unsigned long long)advfs5_jrnl_min(ADVFS_UPGRADE_BLK) /
		    1024U, ADVFS5_JRNL_NEW_MAX >> 20);
		return EX_USAGE_;
	}

	if (!advfs_io_posix_std())
		return EX_OPER;
	/* Messages of the library go to stderr: keep the order */
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (back != NULL)
		return go_back(argv[i], back);
	if (end)
		return finish_upgrade(argv[i], nmode == 0);
	flags = mode != M_CHECK || undo != NULL ? ADVFS_DOM_RW :
	    salvage != NULL ? ADVFS_DOM_TRU64 : 0;
	rc = advfs_dom_open(&dom, &argv[i], argc - i, flags | ADVFS_DOM_NEWER);
	if (rc == ADVFS_E_BAD_VERSION && is_v5(argv[i])) {
		if (up || undo != NULL) {
			printf("%s has version 5 already.\n", argv[i]);
			return EX_OPER;
		}
		if (salvage == NULL)
			return v5_run(&argv[i], (uint32_t)(argc - i), mode,
			    strict);
		fprintf(stderr, "fsck_advfs: %s has version 5 of the format, "
		    "and -S does not know it yet\n", argv[i]);
		return EX_OPER;
	}
	if (rc == ADVFS_E_BAD_VERSION) {
		/* If there was no message this has it, and ends the same */
		for (k = i; k < argc && kind(argv[k]) != ADVFS5_KIND_YES; k++)
			;
		if (k < argc && advfs_dom_open(&dom, &argv[i], argc - i,
		    flags) == ADVFS_E_OK)
			advfs_dom_close(&dom);
		for (; i < argc; i++)
			show_v5(argv[i]);
	}
	if (rc != ADVFS_E_OK)
		return EX_OPER;
	if (!dom.tru64 && no_advfs(&dom)) {
		advfs_dom_close(&dom);
		return EX_OPER;
	}
	for (k = 0; k < (int)dom.nvol; k++) {
		if (dom.vol[k].doubt)
			show_hdrs(dom.vol[k].path, dom.vol[k].fd, dom.in_use);
	}
	if (dom.in_use)
		printf("The volume is in use: what is reported can be "
		    "wrong.\n");
	if (salvage != NULL && !dom.tru64 &&
	    (v = advfs_dom_foreign(&dom, true)) != NULL) {
		printf("Nothing saved: volume %u, %s, is part of another "
		    "domain.\n", v->vd, v->path);
		ret = EX_OPER;
	} else if (salvage != NULL) {
		ret = advfs_salvage(&dom, salvage, 0, stdout);
		ret = ret == ADVFS_E_OK ? EX_CLEAN :
		    ret == ADVFS_E_CORRUPT ? EX_LEFT : EX_OPER;
	} else if (up) {
		ret = try_upgrade(&dom, log_size, verbose);
	} else if (undo != NULL) {
		ret = upgrade(&dom, undo, log_size, verbose);
	} else {
		ret = run(&dom, mode, verbose, strict);
		if (mode != M_CHECK && (ret == EX_CLEAN || ret == EX_FIXED))
			ret = forget_upgrade(&dom, ret);
	}
	advfs_dom_close(&dom);
	return ret;
}
