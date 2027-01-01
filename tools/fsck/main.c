/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fsck_advfs -- check and repair an AdvFS domain
 *
 * Usage: fsck_advfs [-n | -p | -y [--drop-parts]] [-v] [--strict] volume ...
 *        fsck_advfs -S directory volume ...
 *
 * Without an option, or with -n, nothing is written.  -p makes the repairs
 * that cannot lose anything and stops if there is more to do; -y (--repair)
 * makes all repairs.  What is left of a file that has a name but not its start
 * is kept, and only freed with --drop-parts.  -S copies all files that can be
 * read to a directory.
 *
 * A journal that needs replay is replayed first, in memory if nothing may be
 * written.  Repairs are tried in memory too, and go to the disk only when a
 * whole check of the result has nothing more to repair.  The replayed journal
 * is written before them.
 *
 * Of volumes made by Tru64 UNIX only the log is written, and what can be counted
 * again, and only if there is no other error.
 *
 * Space and files that nothing refers to are leaks.  A crash can leave them
 * behind and they do no harm, so they do not make a volume unclean, unless
 * --strict is given.
 *
 * The exit status is that of fsck(8): 0 clean, 1 repaired, 4 errors left,
 * 8 operational error, 16 usage.
 */

#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_validate.h"
#include "advfs_check.h"
#include "advfs_io_posix.h"
#include "advfs_jrnl.h"
#include "advfs_salvage.h"
#include "advfs_t64.h"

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
	    "usage: fsck_advfs [-n | -p | -y [--drop-parts]] [-v] [--strict] "
	    "volume ...\n"
	    "       fsck_advfs -S directory volume ...\n"
	    "  -n        check only (default)\n"
	    "  -p, -a    make the repairs that cannot lose anything\n"
	    "  -y        make all repairs (also --repair)\n"
	    "  --drop-parts\n"
	    "            with -y: free what is left of files without a start\n"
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

/* A signal has to wait: half of the changes on the disk is worse than before */
static void
signals_hold(sigset_t *old)
{
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, SIGHUP);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	(void)sigprocmask(SIG_BLOCK, &set, old);
}

/* Write the changes.  With empty the old records of the journal go, too. */
static int
write_out(advfs_dom_t *dom, bool empty)
{
	sigset_t old;
	int rc, ret = EX_CLEAN;

	signals_hold(&old);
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
	(void)advfs_dom_identify(dom);	/* as it was when it was opened */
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
	(void)advfs_dom_identify(dom);	/* as it was when it was opened */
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

/*
 * What --drop-parts has to do after a check that says nothing and keeps nothing
 * in memory: go on, leave it because something else needs a repair, or not
 * free anything because the next check will say what stops it.
 */
enum drop { D_GO, D_LEFT, D_STOP, D_FAIL };

static enum drop
drop_first(advfs_dom_t *dom, const advfs_check_opt_t *opt)
{
	advfs_check_opt_t quiet = *opt;
	advfs_check_res_t r;
	bool changed;

	quiet.out = fopen("/dev/null", "w");
	if (quiet.out == NULL) {
		printf("[ERR]  /dev/null cannot be opened, nothing was "
		    "repaired\n");
		return D_FAIL;
	}
	advfs_check(dom, &quiet, &r);
	fclose(quiet.out);
	changed = r.nfixed > 0 || dom->nchanged > 0;
	advfs_dom_discard(dom);
	(void)advfs_dom_identify(dom);	/* as it was when it was opened */
	advfs_dom_load(dom);
	if (r.fatal || r.missing_vol || r.nio > 0 || r.unstable || r.nomem)
		return D_STOP;
	return changed ? D_LEFT : D_GO;
}

static int
run(advfs_dom_t *dom, enum mode mode, bool verbose, bool strict, bool drop)
{
	advfs_check_opt_t opt = { stdout, mode != M_CHECK, mode == M_ALL,
	    verbose, false, NULL, NULL, false };
	advfs_check_res_t r;
	uint32_t jerr = 0, junk;
	bool replayed, changed, dirty;
	enum drop first = D_STOP;
	int ret;

	ret = replay(dom, mode, &jerr, &junk, &replayed, stdout);
	if (ret != EX_CLEAN)
		return ret;
	dirty = dom->nchanged > 0;
	if (mode == M_CHECK && junk > 0)
		jerr++;

	/* Without a usable one -y goes on, as nobody can replay it */
	opt.no_journal = mode == M_ALL && jerr > 0;
	if (drop)
		first = dirty || junk > 0 || jerr > 0 ? D_LEFT :
		    drop_first(dom, &opt);
	if (first == D_FAIL)
		return EX_OPER;
	if (first == D_LEFT) {
		printf("NOT CLEAN: something else needs a repair first, so "
		    "nothing was written.  Run fsck_advfs -y without "
		    "--drop-parts, and read what it says about parts of "
		    "files: that is what --drop-parts frees.\n");
		return EX_LEFT;
	}
	opt.drop_parts = first == D_GO;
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
			printf("INCOMPLETE: %s\n", r.no_super ? "the superblock "
			    "of a volume is destroyed, see above" : "give all "
			    "volumes of the domain, and no others");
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
		printf("Nothing repaired: %s.\n", r.no_super ? "the superblock "
		    "of a volume is destroyed, see above" : "give all volumes "
		    "of the domain, and no others");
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
	if (mode == M_ALL && r.nowhere != 0)
		printf("An mcell with the tag of file %u fits nowhere in the "
		    "extent map of that file.  Either a power cut has left it "
		    "over, or it is a lost part of the map of this file, or "
		    "of another one if its tag is damaged.  Nothing tells "
		    "which, so nothing is freed that could belong to a file.  "
		    "Delete no file yet: \"An mcell that fits nowhere\" in "
		    "fsck_advfs.md tells how to go on.\n", r.nowhere);
	if (r.nstart == 1)
		printf("File %u has a name, but its start is lost.", r.part);
	else if (r.nstart > 1)
		printf("%u files have a name, but their start is lost.",
		    r.nstart);
	if (r.nstart > 0)
		printf("  The rest is kept, as it can be the only copy.  \"A "
		    "file without its start\" in fsck_advfs.md tells how to "
		    "save it and how to go on.\n");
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

/* What is to be repaired on a domain made by Tru64 UNIX */
struct t64_job {
	enum mode	 mode;
	const advfs_check_res_t *res;
	bool		 wrote;
	bool		 nomem;
	advfs_t64_fixed_t fixed;	/* besides the log */
	int		 ret;
};

/* Why the changes in the log of a domain cannot be written, or NULL */
static const char *
t64_refuse(const struct t64_job *job, const advfs_t64_t *t)
{
	const advfs_check_res_t *r = job->res;
	uint32_t i;

	if (r->nio > 0)
		return "Not everything could be read";
	if (r->nunsafe > 0)
		return "Such errors on a volume made by Tru64 UNIX cannot be "
		    "repaired yet";
	if (r->nname > 0 && job->mode == M_PREEN)
		return "Repairs of names can lose some of them, so this needs "
		    "-y";
	if (t->older)
		return "Volumes older than version 3 are only checked";
	if (t->dom->nvol > 1U)
		return "Domains with more than one volume are only checked";
	for (i = 0; i < t->nset; i++) {
		if (t->set[i].orig_tag != 0)
			return "Domains with clones are only checked";
	}
	if (t->replay.unfinished > 0)
		return "Only Tru64 UNIX can take back the changes that were "
		    "not finished";
	/* What is in those pages is lost then */
	if (job->mode == M_PREEN && t->replay.torn &&
	    t->replay.left > ADVFS_T64_LOG_WRITE)
		return "The last changes can be missing, so this needs -y";
	if (job->mode == M_PREEN && t->replay.newer > 0)
		return "The log seems to be older than the disk, but a power "
		    "cut can look like this too, so this needs -y to replay "
		    "the log";
	if (job->mode == M_PREEN && t->replay.unsure)
		return "The log can be older than the disk, so this needs -y";
	return NULL;
}

/* The safe repairs, in memory.  They are only good if the check finds no error
 * then.  Returns why nothing can be written, or NULL. */
static const char *
t64_safe(struct t64_job *job, advfs_t64_t *t)
{
	advfs_check_res_t r;
	FILE *none;
	int rc;

	rc = advfs_t64_repair(t, &job->fixed);
	job->nomem = rc == ADVFS_E_NOMEM;
	if (job->nomem)
		return "Not enough memory";
	if (rc != ADVFS_E_OK)
		return job->res->nerr > 0 ? "The errors cannot be repaired" :
		    "The leaks cannot be repaired";
	if (job->fixed.pages == 0)
		return job->res->nerr > 0 ? "The errors cannot be repaired" :
		    NULL;
	if (job->fixed.pages > ADVFS_T64_LOG_WRITE ||
	    job->fixed.pages > t->replay.npages / 4U)
		return "There are more repairs than one record of the log can "
		    "have";
	/* So that -p can also go on with it after a power cut */
	if (job->mode == M_PREEN &&
	    job->fixed.pages + t->replay.left > ADVFS_T64_LOG_WRITE)
		return "So many repairs at once need -y";
	none = fopen("/dev/null", "w");
	if (none == NULL)
		return "/dev/null cannot be opened";
	t->dom->no_log = true;
	advfs_t64_check(t->dom, none, false, &r);
	t->dom->no_log = false;
	(void)fclose(none);
	job->nomem = r.nomem;
	if (r.nomem)
		return "Not enough memory";
	return r.nerr > 0 || r.nio > 0 || r.fatal ?
	    "The repairs would leave errors" : NULL;
}

/* The domain was checked, with the changes of its log in memory: write them,
 * and the repairs */
static void
t64_repair(void *arg, advfs_t64_t *t)
{
	struct t64_job *job = arg;
	const char *why;
	sigset_t old;
	int rc;

	why = t64_refuse(job, t);
	if (why == NULL) {
		why = t64_safe(job, t);
		/* Leaks do no harm, so the log is written without that */
		if (why != NULL && job->res->nerr == 0 && !job->nomem) {
			printf("%s: they stay.\n", why);
			memset(&job->fixed, 0, sizeof(job->fixed));
			why = NULL;
		}
	}
	/* An unmounted domain has the changes on the disk, but a log of version
	 * 4 can still be replayed */
	if (!t->replay.crash && t->replay.pages == 0 &&
	    t->replay.unfinished == 0 && job->res->nerr == 0 &&
	    job->fixed.pages == 0)
		return;
	if (why != NULL) {
		memset(&job->fixed, 0, sizeof(job->fixed));
		printf("%s: nothing was written.\n", why);
		job->ret = job->res->nio > 0 || job->nomem ? EX_OPER : EX_LEFT;
		return;
	}
	if (advfs_dom_in_use(t->dom)) {
		job->ret = EX_OPER;
		return;
	}
	printf("The %s written to the volume now.  You should have a copy of "
	    "the volume.\n", job->fixed.pages > 0 ? "repairs are" :
	    "log is");
	signals_hold(&old);
	rc = advfs_t64_replay_write(t, job->fixed.pages > 0);
	(void)sigprocmask(SIG_SETMASK, &old, NULL);
	job->wrote = rc == ADVFS_E_OK;
	if (rc == ADVFS_E_OK) {
		if (job->fixed.files > 0)
			printf("Finished the deletion of %u files.\n",
			    job->fixed.files);
		if (job->fixed.names > 0)
			printf("Took %u names out of their directories.\n",
			    job->fixed.names);
		if (job->fixed.attrs > 0)
			printf("Corrected the link count or the parent of a "
			    "file %u times.\n", job->fixed.attrs);
		if (job->fixed.found > 0)
			printf("Gave %u files without a name the name #TAG, "
			    "where they were or in the\nroot directory.\n",
			    job->fixed.found);
		if (job->fixed.indexes > 0)
			printf("Removed the indexes of %u directories.  They "
			    "work without.\n", job->fixed.indexes);
		if (job->fixed.kb > 0)
			printf("Freed %llu KB that no file has.\n",
			    (unsigned long long)job->fixed.kb);
		return;
	}
	job->ret = EX_OPER;
	if (rc == ADVFS_E_CORRUPT || rc == ADVFS_E_NOMEM)
		printf("[ERR]  %s: nothing was written\n",
		    rc == ADVFS_E_NOMEM ? "not enough memory" :
		    "the log cannot be written to this volume");
	else
		printf("[ERR]  writing the changes failed; run fsck again\n");
}

/* A domain made by Tru64 UNIX */
static int
run_tru64(advfs_dom_t *dom, enum mode mode, bool verbose, bool strict)
{
	struct t64_job job;
	advfs_check_res_t r;
	FILE *none;

	memset(&job, 0, sizeof(job));
	job.mode = mode;
	job.res = &r;
	job.ret = EX_CLEAN;
	advfs_t64_check_then(dom, stdout, verbose, &r,
	    mode == M_CHECK ? NULL : t64_repair, &job);
	/* What counts is what is on the disk now.  It is the same as before, so
	 * say it only once. */
	if (job.wrote) {
		none = fopen("/dev/null", "w");
		advfs_t64_check(dom, none != NULL ? none : stdout, verbose,
		    &r);
		if (none != NULL)
			(void)fclose(none);
		if (none != NULL && (r.nerr > 0 || r.fatal))
			advfs_t64_check(dom, stdout, verbose, &r);
	}
	if (r.nio > 0)
		printf("%u read errors: the device may be failing, copy it "
		    "first.\n", r.nio);
	if (r.nomem)
		return EX_OPER;
	if (r.missing_vol) {
		printf("INCOMPLETE: give all volumes of the domain, and no "
		    "others\n");
		return EX_OPER;
	}
	/* The volumes do not belong together */
	if (r.fatal && r.nerr == 0)
		return EX_OPER;
	if (!r.fatal)
		printf("%u filesets, %u files, %llu of %llu mcells in use\n",
		    r.nother, r.nfiles, (unsigned long long)r.nused,
		    (unsigned long long)r.ntotal);
	if (r.nerr > 0) {
		printf("NOT CLEAN: %u errors, %u leaks\n", r.nerr, r.nleak);
		return r.nio > 0 || job.ret == EX_OPER ? EX_OPER : EX_LEFT;
	}
	if (r.nio > 0) {
		printf("NOT KNOWN: not everything could be read\n");
		return EX_OPER;
	}
	if (job.ret == EX_OPER)
		return EX_OPER;		/* it was said why */
	if (job.ret != EX_CLEAN) {
		printf("NOT CLEAN: the log has to be replayed\n");
		return job.ret;
	}
	if (r.nleak > 0) {
		printf("%s: %s%u leaks\n", strict ? "NOT CLEAN" : "CLEAN",
		    !job.wrote ? "" : job.fixed.pages > 0 ? "repaired, " :
		    "the log was replayed, ", r.nleak);
		if (strict)
			return EX_LEFT;
	} else {
		printf("CLEAN%s\n", !job.wrote ? "" : job.fixed.pages > 0 ?
		    ": repaired" : ": the log was replayed");
	}
	return job.wrote && job.fixed.pages > 0 ? EX_FIXED : EX_CLEAN;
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
	bool verbose = false, strict = false, drop = false, ok = true;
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
		} else if (strcmp(a, "--drop-parts") == 0) {
			drop = true;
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
	if (i >= argc || (salvage != NULL && mode != M_CHECK) ||
	    (drop && mode != M_ALL))
		return usage();

	if (!advfs_io_posix_std())
		return EX_OPER;
	/* Messages of the library go to stderr: keep the order */
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (advfs_dom_open(&dom, &argv[i], argc - i,
	    ADVFS_DOM_TRU64 | (mode != M_CHECK ? ADVFS_DOM_RW : 0)) !=
	    ADVFS_E_OK)
		return EX_OPER;
	if (!dom.tru64 && no_advfs(&dom)) {
		advfs_dom_close(&dom);
		return EX_OPER;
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
	} else if (dom.tru64) {
		ret = run_tru64(&dom, mode, verbose, strict);
	} else {
		ret = run(&dom, mode, verbose, strict, drop);
	}
	advfs_dom_close(&dom);
	return ret;
}
