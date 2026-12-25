/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fsck_advfs -- check and repair an AdvFS domain
 *
 * Usage: fsck_advfs [-n | -p | -y] [-v] [--strict] volume ...
 *        fsck_advfs -S directory volume ...
 *
 * Without an option, or with -n, nothing is written.  -p makes the repairs
 * that cannot lose anything and stops if there is more to do; -y (--repair)
 * makes all repairs.  -S copies all files that can be read to a directory.
 *
 * A journal that needs replay is replayed first, in memory if nothing may be
 * written.  Repairs are tried in memory too, and go to the disk only when a
 * whole check of the result has nothing more to repair.
 *
 * Space and files that nothing refers to are leaks.  A crash can leave them
 * behind and they do no harm, so they do not make a volume unclean, unless
 * --strict is given.
 *
 * The exit status is that of fsck(8): 0 clean, 1 repaired, 4 errors left,
 * 8 operational error, 16 usage.
 */

#include <stdio.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_validate.h"
#include "advfs_check.h"
#include "advfs_jrnl.h"
#include "advfs_salvage.h"

#define EX_CLEAN	0
#define EX_FIXED	1
#define EX_LEFT		4
#define EX_OPER		8
#define EX_USAGE_	16

enum mode { M_CHECK, M_PREEN, M_ALL };

static int
usage(void)
{
	fprintf(stderr,
	    "usage: fsck_advfs [-n | -p | -y] [-v] [--strict] volume ...\n"
	    "       fsck_advfs -S directory volume ...\n"
	    "  -n        check only (default)\n"
	    "  -p, -a    make the repairs that cannot lose anything\n"
	    "  -y        make all repairs (also --repair)\n"
	    "  -v        print every message\n"
	    "  --strict  space or files without owner count as errors\n"
	    "  -S dir    copy all files that can be read to dir\n");
	return EX_USAGE_;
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
    bool *replayed)
{
	advfs_replay_t rr;
	advfs_jrnl_t j;
	int rc, ret = EX_CLEAN;

	*replayed = false;
	*junk = 0;
	rc = advfs_jrnl_load(dom, &j, false);
	if (rc == ADVFS_E_IO || rc == ADVFS_E_NOMEM) {
		printf("[ERR]  the journal cannot be read\n");
		advfs_jrnl_free(&j);
		return EX_OPER;
	}
	if (rc != ADVFS_E_OK) {
		/* The check has more to say about a damaged map */
		printf("[ERR]  there is no usable journal\n");
		(*nerr)++;
		goto out;
	}
	*junk = j.njunk;
	if (j.njunk > 0)
		printf("[ERR]  %u of %u pages of the journal are damaged%s\n",
		    j.njunk, j.npages, j.clean && !j.empty ? "" :
		    ": the last changes can be missing");
	if (j.clean)
		goto out;
	/* What was on them would be lost for good */
	if (j.njunk > 0 && mode == M_PREEN)
		(*nerr)++;

	rc = advfs_jrnl_replay(dom, &j, 0, &rr, stdout);
	if (rc == ADVFS_E_OK && rr.nfail == 0) {
		*replayed = mode == M_ALL ||
		    (mode == M_PREEN && j.njunk == 0);
		printf("The volume was not unmounted: replayed %u "
		    "transactions%s.\n", rr.ntxn,
		    *replayed ? "" : " in memory only");
		goto out;
	}

	if (rr.err != 0 || rc == ADVFS_E_IO || rc == ADVFS_E_NOMEM) {
		printf("[ERR]  the journal cannot be replayed: %s\n",
		    rr.err == ADVFS_E_IO || rc == ADVFS_E_IO ?
		    "read error" : "not enough memory");
		ret = EX_OPER;
		goto out;
	}

	/* The kernel does not mount such a volume for writing */
	(*nerr)++;
	if (rc != ADVFS_E_OK) {
		printf("[ERR]  the journal cannot be replayed (error %d)\n",
		    rc);
		advfs_dom_discard(dom);
		advfs_dom_load(dom);
		if (mode == M_ALL) {
			printf("       going on without it\n");
			if (advfs_jrnl_clear(dom, &j) != ADVFS_E_OK)
				ret = EX_OPER;
		}
	} else {
		printf("[ERR]  %u records of the journal cannot be "
		    "replayed%s\n", rr.nfail,
		    mode == M_ALL ? ": going on without them" : "");
	}
out:
	advfs_jrnl_free(&j);
	return ret;
}

/* Write only what the replay changed, without the repairs */
static int
replay_only(advfs_dom_t *dom)
{
	advfs_replay_t rr;
	advfs_jrnl_t j;
	int rc;

	advfs_dom_discard(dom);
	advfs_dom_load(dom);
	rc = advfs_jrnl_load(dom, &j, false);
	if (rc == ADVFS_E_OK)
		rc = advfs_jrnl_replay(dom, &j, 0, &rr, NULL);
	advfs_jrnl_free(&j);
	if (rc == ADVFS_E_OK)
		rc = advfs_dom_commit(dom);
	if (rc != ADVFS_E_OK)
		printf("[ERR]  writing the replayed pages failed\n");
	return rc;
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
	    verbose, false };
	advfs_check_res_t r;
	uint32_t jerr = 0, junk;
	bool replayed, changed;
	int ret;

	ret = replay(dom, mode, &jerr, &junk, &replayed);
	if (ret != EX_CLEAN)
		return ret;
	if (mode == M_CHECK && junk > 0)
		jerr++;

	/* Without a usable one -y goes on, as nobody can replay it */
	opt.no_journal = mode == M_ALL && jerr > 0;
	advfs_check(dom, &opt, &r);
	summary(&r);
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
		if (replayed && replay_only(dom) != ADVFS_E_OK)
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
	if (changed && advfs_dom_commit(dom) != ADVFS_E_OK) {
		printf("[ERR]  writing the repairs failed; run fsck again\n");
		return EX_OPER;
	}
	if (r.nfixed > 0)
		printf("%u repairs written.\n", r.nfixed);
	if (junk > 0)
		printf("Cleared the damaged pages of the journal.\n");
	if (jerr > 0 && !changed)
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

int
main(int argc, char *argv[])
{
	enum mode mode = M_CHECK;
	const char *salvage = NULL;
	bool verbose = false, strict = false, ok = true;
	const advfs_volume_t *v;
	advfs_dom_t dom;
	int i, ret, nmode = 0;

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
		} else if (strcmp(a, "-S") == 0) {
			if (++i >= argc)
				return usage();
			salvage = argv[i];
		} else {
			for (ok = *++a != '\0'; ok && *a != '\0'; a++)
				ok = letter(*a, &mode, &nmode, &verbose);
		}
		if (!ok)
			return usage();
	}
	if (i >= argc || (salvage != NULL && mode != M_CHECK))
		return usage();

	/* Messages of the library go to stderr: keep the order */
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (advfs_dom_open(&dom, &argv[i], argc - i,
	    mode != M_CHECK ? ADVFS_DOM_RW : 0) != ADVFS_E_OK)
		return EX_OPER;
	if (no_advfs(&dom)) {
		advfs_dom_close(&dom);
		return EX_OPER;
	}
	if (dom.in_use)
		printf("The volume is in use: what is reported can be "
		    "wrong.\n");
	if (salvage != NULL && (v = advfs_dom_foreign(&dom, true)) != NULL) {
		printf("Nothing saved: volume %u, %s, is part of another "
		    "domain.\n", v->vd, v->path);
		ret = EX_OPER;
	} else if (salvage != NULL) {
		ret = advfs_salvage(&dom, salvage, stdout);
		ret = ret == ADVFS_E_OK ? EX_CLEAN :
		    ret == ADVFS_E_CORRUPT ? EX_LEFT : EX_OPER;
	} else {
		ret = run(&dom, mode, verbose, strict);
	}
	advfs_dom_close(&dom);
	return ret;
}
