/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs-replay -- look at the journal of an AdvFS domain, and replay it
 *
 * Usage: advfs-replay [-V volume]... <volume> <command>
 *
 *   scan     the pages of the log and what a mount would replay
 *   dump     all records
 *   verify   look for pages that were written in part or make no sense
 *   replay [--dry-run] [--to-lsn n]
 *            replay the journal as the kernel does; with --to-lsn only up to
 *            that commit record, and the journal is then left as it is
 *
 * Only replay without --dry-run writes to the volume, and only when all of the
 * journal could be replayed.
 *
 * v5.c does the same for volumes of version 5.
 *
 * The exit status is 0, 1 if there is an error, and 2 for a usage error.
 */

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_validate.h"
#include "advfs5_vol.h"
#include "advfs_dom.h"
#include "advfs_io_posix.h"
#include "advfs_jrnl.h"

#include "replay.h"

static int
usage(void)
{
	fprintf(stderr,
	    "usage: advfs-replay [-V volume]... <volume> <scan|dump|verify>\n"
	    "       advfs-replay [-V volume]... <volume> replay [--dry-run] "
	    "[--to-lsn n]\n");
	return 2;
}

static uint32_t
to_replay(const advfs_jrnl_t *j)
{
	uint32_t i, n = 0;

	for (i = 0; i < j->ntxn && !j->clean; i++)
		n += j->txn[i].committed && j->txn[i].commit_lsn >
		    j->stable_lsn;
	return n;
}

/* Of these, the ones that are not complete.  Then nothing can be replayed. */
static uint32_t
incomplete(const advfs_jrnl_t *j)
{
	uint32_t i, n = 0;

	for (i = 0; i < j->ntxn && !j->clean; i++)
		n += j->txn[i].committed && j->txn[i].partial &&
		    j->txn[i].commit_lsn > j->stable_lsn;
	return n;
}

/* Say why the records do not count.  Whether that is an error. */
static bool
no_records(const advfs_jrnl_t *j)
{
	if (j->stale)
		printf("All records are from before the last mount or unmount, "
		    "and none is needed.\n");
	if (j->lost && j->clean) {
		printf("The log is clean, but not all of its old records can "
		    "be shown.\n");
		return false;
	}
	if (j->lost)
		printf("log: a page that is needed is missing, so it cannot "
		    "be replayed\n");
	return j->lost;
}

static int
cmd_scan(advfs_dom_t *dom, const advfs_jrnl_t *j)
{
	advfs_log_pg_t pg;
	uint32_t p, prev = 0, wraps = 0;
	bool safe;

	if (j->njunk > 0)
		printf("%u of %u pages are damaged\n", j->njunk, j->npages);
	if (j->empty) {
		if (j->njunk + j->ntorn > 0)
			printf("log: nothing in it can be read\n");
		else
			printf("log: %u pages without a record, log is clean\n",
			    j->npages);
		return j->njunk + j->ntorn > 0;
	}
	for (p = 0; p < j->npages; p++) {
		if (advfs_jrnl_page(dom, p, &pg, &safe) != ADVFS_E_OK) {
			printf("  page %-5u cannot be read\n", p);
			continue;
		}
		if (j->lsn[p] == 0) {
			if (safe)
				printf("  page %-5u lsn %-10u old\n", p,
				    ADVFS_R32(pg.hdr.thisPageLSN.num));
			continue;
		}
		if (j->lsn[p] < prev)
			wraps++;
		printf("  page %-5u lsn %-10u%s%s\n", p,
		    j->lsn[p] - j->bias,
		    j->lsn[p] < prev ? " wrap" : "",
		    p == j->head ? " head" : "");
		prev = j->lsn[p];
	}
	printf("scan: %u pages, %u with records, %u written in part, "
	    "wraps=%u\n", j->npages, j->nvalid, j->ntorn, wraps);
	if (no_records(j))
		return 1;
	if (incomplete(j) > 0) {
		printf("log: a transaction is not complete, so it cannot be "
		    "replayed\n");
		return 1;
	}
	if (j->clean)
		printf("log: nothing to replay, log is clean\n");
	else
		printf("log: %u transactions to replay%s\n", to_replay(j),
		    j->njunk > 0 ? ", but not with damaged pages" : "");
	return !j->clean && j->njunk > 0;
}

/* The journal cannot be read as a whole: say which pages are the reason */
static int
read_errors(advfs_dom_t *dom)
{
	const advfs_volume_t *v = advfs_dom_vol(dom, 1);
	uint32_t p, n = 0;
	advfs_log_pg_t pg;
	bool safe;

	for (p = 0; v != NULL && p < v->rsv[ADVFS_RSV_LOG].npages; p++) {
		if (advfs_jrnl_page(dom, p, &pg, &safe) == ADVFS_E_OK)
			continue;
		printf("[ERR] page %u cannot be read\n", p);
		n++;
	}
	printf("log: read errors on %u pages\n", n);
	return 1;
}

static int
cmd_verify(advfs_dom_t *dom, const advfs_jrnl_t *j)
{
	uint32_t p, nerr = 0, ntrlr = 0;
	advfs_log_pg_t pg;
	bool safe;

	for (p = 0; p < j->npages; p++) {
		if (advfs_jrnl_page(dom, p, &pg, &safe) != ADVFS_E_OK) {
			printf("[ERR] page %u cannot be read\n", p);
			nerr++;
		} else if (safe && (ADVFS_R32(pg.trlr.pgType) !=
		    ADVFS_PGT_FTXLOG || memcmp(&pg.trlr.dmnId, &pg.hdr.dmnId,
		    sizeof(pg.hdr.dmnId)) != 0)) {
			ntrlr++;
		}
	}
	if (ntrlr > 0) {
		printf("[ERR] the end of %u pages is damaged\n", ntrlr);
		nerr++;
	}
	if (j->njunk > 0) {
		printf("[ERR] %u pages are not those of a journal\n",
		    j->njunk);
		nerr++;
	}
	if (j->lost) {
		printf("[ERR] a page is missing that no crash can have left "
		    "out: the journal cannot be replayed\n");
		nerr++;
	}
	if (incomplete(j) > 0) {
		printf("[ERR] %u transactions have to be replayed, but are "
		    "not complete\n", incomplete(j));
		nerr++;
	}
	if (j->empty && j->ntorn > 0) {
		printf("[ERR] nothing in the journal can be read\n");
		nerr++;
	}
	/* The last page can be: its transaction did not happen then */
	if (j->ntorn > 0)
		printf("%u pages were written in part\n", j->ntorn);
	printf("%u pages, %u with records, %u transactions to replay\n",
	    j->npages, j->nvalid, to_replay(j));
	if (nerr > 0) {
		printf("verify: FAIL, %u errors\n", nerr);
		return 1;
	}
	printf("verify: OK\n");
	return 0;
}

/* Whether there is a transaction to replay that ends at lsn */
static bool
is_end(const advfs_jrnl_t *j, uint32_t lsn)
{
	uint32_t i;

	for (i = 0; i < j->ntxn; i++) {
		if (j->txn[i].committed && j->txn[i].commit_lsn == lsn)
			return lsn > j->stable_lsn;
	}
	return false;
}

static int
cmd_replay(advfs_dom_t *dom, const advfs_jrnl_t *j, uint32_t to_lsn, bool dry)
{
	const advfs_volume_t *v = advfs_dom_foreign(dom, false);
	advfs_replay_t rr;
	uint32_t n = 0;
	int rc;

	if (v != NULL) {
		fprintf(stderr, "%s: not a volume of the same domain, or its "
		    "superblock is damaged\n", v->path);
		return 1;
	}
	if (!advfs_dom_complete(dom)) {
		fprintf(stderr, "advfs-replay: give all volumes of the "
		    "domain\n");
		return 1;
	}

	if (j->njunk > 0)
		printf("%u of %u pages of the log are damaged: the last "
		    "changes can be missing.\n", j->njunk, j->npages);
	if (j->empty && j->njunk + j->ntorn > 0) {
		printf("log: nothing in it can be read\n");
		return 1;
	}
	if (j->clean) {
		printf("log: nothing to replay, log is clean\n");
		return 0;
	}
	/* What was on them would be lost for good */
	if (j->njunk > 0 && !dry) {
		printf("Nothing is written.  fsck_advfs -y goes on without "
		    "these pages.\n");
		return 1;
	}
	if (to_lsn != 0 && !is_end(j, to_lsn + j->bias)) {
		printf("No transaction that has to be replayed ends at lsn "
		    "%u.\n", to_lsn);
		return 1;
	}
	if (to_lsn != 0)
		to_lsn += j->bias;
	if (dry)
		advfs_jrnl_print(j, stdout);
	rc = advfs_jrnl_replay(dom, j, to_lsn, &rr, stdout);
	printf("%u transactions with %u records replayed, %u records undone, "
	    "%u failed\n", rr.ntxn, rr.nrec, rr.nundo, rr.nfail);
	if (rc == ADVFS_E_OK && rr.nfail == 0 && to_lsn == 0)
		rc = advfs_jrnl_orphans(dom, &n);
	if (rc == ADVFS_E_OK && rr.nfail == 0 && to_lsn == 0)
		rc = n > 0 ? advfs_jrnl_keep(dom, j) :
		    advfs_jrnl_clear(dom, j);
	if (rc != ADVFS_E_OK || rr.nfail > 0) {
		printf("The journal cannot be replayed, nothing is written.\n");
		return 1;
	}
	if (dry) {
		printf("%u blocks would change\n", dom->nchanged);
		if (j->njunk > 0)
			printf("But a replay writes nothing because of the "
			    "damaged pages.\n");
		return j->njunk > 0;
	}
	if (advfs_dom_commit(dom) != ADVFS_E_OK) {
		fprintf(stderr, "advfs-replay: writing failed\n");
		return 1;
	}
	rc = to_lsn == 0 ? advfs_jrnl_reset(dom, false) : ADVFS_E_OK;
	if (rc == ADVFS_E_CORRUPT) {
		printf("The old records are left in the log: it has a page "
		    "with other data.\n");
	} else if (rc != ADVFS_E_OK) {
		fprintf(stderr, "advfs-replay: the journal is replayed, but "
		    "its old records cannot be cleared\n");
		return 1;
	}
	if (n > 0)
		printf("%u files were deleted while they were in use: "
		    "fsck_advfs -p frees them\n", n);
	else if (to_lsn == 0)
		printf("log is clean\n");
	return 0;
}

static bool
is_v5(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	bool unfinished, ret;

	if (fd < 0)
		return false;	/* advfs_dom_open() says why */
	ret = advfs5_vol_is(fd, &unfinished);
	(void)close(fd);
	return ret;
}

int
main(int argc, char *argv[])
{
	enum command what;
	char *paths[ADVFS_MAX_VDI];
	bool dry = false;
	uint32_t to_lsn = 0;
	const char *cmd;
	advfs_jrnl_t j;
	advfs_dom_t dom;
	int npaths = 1, i, rc;

	for (i = 1; i + 1 < argc && strcmp(argv[i], "-V") == 0 &&
	    npaths < ADVFS_MAX_VDI; i += 2)
		paths[npaths++] = argv[i + 1];
	if (i + 1 >= argc || argv[i][0] == '-')
		return usage();
	paths[0] = argv[i++];
	cmd = argv[i++];
	if (strcmp(cmd, "scan") == 0)
		what = SCAN;
	else if (strcmp(cmd, "dump") == 0)
		what = DUMP;
	else if (strcmp(cmd, "verify") == 0)
		what = VERIFY;
	else if (strcmp(cmd, "replay") == 0)
		what = REPLAY;
	else
		return usage();
	for (; i < argc; i++) {
		if (what == REPLAY && strcmp(argv[i], "--dry-run") == 0)
			dry = true;
		else if (what != REPLAY || strcmp(argv[i], "--to-lsn") != 0 ||
		    i + 1 >= argc || !advfs_parse_u32(argv[++i], &to_lsn) ||
		    to_lsn == 0)
			return usage();
	}

	if (!advfs_io_posix_std())
		return 1;
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (is_v5(paths[0])) {
		if (to_lsn != 0) {
			fprintf(stderr, "advfs-replay: --to-lsn is not for "
			    "volumes of version 5\n");
			return 2;
		}
		return v5_run(paths, (uint32_t)npaths, what, dry);
	}
	if (advfs_dom_open(&dom, paths, npaths, what == REPLAY && !dry ?
	    ADVFS_DOM_RW : 0) != ADVFS_E_OK)
		return 1;
	if (dom.in_use)
		printf("The volume is in use: what is reported can be "
		    "wrong.\n");
	rc = advfs_jrnl_load(&dom, &j, what == DUMP);
	if (rc == ADVFS_E_IO) {
		rc = read_errors(&dom);
	} else if (rc == ADVFS_E_NOMEM) {
		fprintf(stderr, "advfs-replay: not enough memory\n");
		rc = 1;
	} else if (rc != ADVFS_E_OK) {
		fprintf(stderr, "advfs-replay: %s: there is no usable "
		    "journal\n", paths[0]);
		rc = 1;
	} else if (what == SCAN) {
		rc = cmd_scan(&dom, &j);
	} else if (what == DUMP) {
		advfs_jrnl_print(&j, stdout);
		printf("dump: %u records in %u transactions\n", j.nrec,
		    j.ntxn);
		rc = no_records(&j);
	} else if (what == VERIFY) {
		rc = cmd_verify(&dom, &j);
	} else {
		rc = cmd_replay(&dom, &j, to_lsn, dry);
	}
	advfs_jrnl_free(&j);
	advfs_dom_close(&dom);
	return rc;
}
