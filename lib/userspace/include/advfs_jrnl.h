/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_jrnl.h -- read and replay the journal of an AdvFS domain.
 *
 * Follows the rules of the kernel module (advfs_recovery.c), so that a
 * volume looks the same after either has replayed it.  Changes go through
 * advfs_dom_write() and stay in memory until advfs_dom_commit().
 */

#ifndef _ADVFS_JRNL_H_
#define _ADVFS_JRNL_H_

#include "advfs/ods_log.h"
#include "advfs_dom.h"

typedef struct advfs_jrec {
	uint32_t	 lsn;		/* with the bias of the journal */
	uint32_t	 num;		/* the LSN as it is on the disk */
	uint32_t	 page;		/* page of the log */
	uint32_t	 agent;		/* 0: commit record */
	bool		 redo;
	uint32_t	 len;		/* bytes of data */
	uint8_t		*data;
} advfs_jrec_t;

/* A transaction: records [first, first + nrec) of the journal */
typedef struct advfs_jtxn {
	uint32_t	id;
	uint32_t	commit_lsn;
	uint32_t	first;
	uint32_t	nrec;
	bool		committed;
	bool		partial;	/* the log lacks some of its records */
	uint32_t	bad;		/* LSN of a damaged record behind the last
					 * transaction, or 0 */
} advfs_jtxn_t;

typedef struct advfs_jrnl {
	uint32_t	 npages;
	uint32_t	*lsn;		/* of each page, 0 if it is not valid or
					 * from an earlier mount */
	uint32_t	 bias;		/* added to all LSNs here, but not to
					 * marker_lsn, if they are low */
	bool		 stale;		/* all records are from before the last
					 * mount or unmount */
	uint32_t	 nvalid;
	uint32_t	 ntorn;		/* pages that were written in part */
	uint32_t	 njunk;		/* pages that are not of a journal */
	uint32_t	 head;		/* page with the highest LSN */
	uint32_t	 highest;
	uint32_t	 marker_lsn;	/* of the clean marker */
	bool		 clean;		/* nothing to replay */
	bool		 empty;		/* never written to */
	uint32_t	 stable_lsn;	/* commits up to here are on disk */
	bool		 lost;		/* a page that is needed is missing */

	advfs_jrec_t	*rec;		/* in LSN order */
	uint32_t	 nrec;
	uint32_t	 nrec_alloc;
	advfs_jtxn_t	*txn;
	uint32_t	 ntxn;
	uint32_t	 ntxn_alloc;
} advfs_jrnl_t;

/* What a replay did */
typedef struct advfs_replay {
	uint32_t	ntxn;		/* transactions replayed */
	uint32_t	nrec;		/* records applied */
	uint32_t	nundo;		/* records undone */
	uint32_t	nfail;		/* records that could not be applied */
	bool		rest;		/* with ADVFS_E_CORRUPT: all that can
					 * be replayed is, enough to read
					 * files, but not to write */
	int		err;		/* ADVFS_E_IO or _NOMEM if the last of
					 * them failed for that, or 0 */
} advfs_replay_t;

/*
 * Fill the pages that are not those of a journal with zeros, as if new.  A
 * clean journal stays clean.  Only after advfs_check(): the map of a damaged
 * volume can lead to the blocks of a file.
 */
int  advfs_jrnl_scrub(advfs_dom_t *dom);

/*
 * One page of the log, from memory or read.  The result, or *safe, says
 * whether it is a complete record page; the words that hold the LSN on disk
 * are then put back.
 */
bool advfs_jrnl_decode(const void *page, advfs_log_pg_t *pg);
int  advfs_jrnl_page(advfs_dom_t *dom, uint32_t page, advfs_log_pg_t *pg,
    bool *safe);

/*
 * Read the journal.  With all set, the records of a clean journal are read
 * too.  ADVFS_E_CORRUPT: there is no usable log.
 */
int  advfs_jrnl_load(advfs_dom_t *dom, advfs_jrnl_t *j, bool all);
void advfs_jrnl_free(advfs_jrnl_t *j);

/*
 * Replay the journal, names last.  Stops after the commit record to_lsn if
 * that is not 0; the bias has been added to it.  The journal is left as it is,
 * see advfs_jrnl_clear().
 * Records that cannot be applied are counted and reported to log, if there is
 * one; the caller decides whether to write what the others changed.
 * ADVFS_E_CORRUPT: a transaction that is needed is incomplete, a volume is
 * missing, or the maps of the metadata are damaged.
 * ADVFS_E_IO, ADVFS_E_NOMEM: it stopped there, the journal can be right.
 */
int  advfs_jrnl_replay(advfs_dom_t *dom, const advfs_jrnl_t *j,
    uint32_t to_lsn, advfs_replay_t *res, FILE *log);

/* The number of files that were deleted while in use.  The kernel only looks
 * for them when it replays a journal. */
int  advfs_jrnl_orphans(advfs_dom_t *dom, uint32_t *n);

/*
 * After a replay, or to give up the journal: mark it clean.  Or, if there are
 * files that were deleted while in use, keep it as one to replay, and add an
 * empty transaction that says that everything before it is on the disk.
 */
int  advfs_jrnl_clear(advfs_dom_t *dom, const advfs_jrnl_t *j);
int  advfs_jrnl_keep(advfs_dom_t *dom, const advfs_jrnl_t *j);

/*
 * Zero the old records, after one of these and the commit, or after the commit
 * of repairs.  Else they stay there, and if a crash damages the first page that
 * the next mount writes, they are replayed over everything that is newer.
 *
 * Writes to the disk at once.  After an error the journal is as good as
 * before.  checked: advfs_check() has found that no file has blocks of the
 * journal.  Else the result is ADVFS_E_CORRUPT, and nothing is written, if
 * there is something else than a journal in one of its pages.
 */
int  advfs_jrnl_reset(advfs_dom_t *dom, bool checked);

/* Apply (or undo) a single record */
int  advfs_jrnl_apply(advfs_dom_t *dom, const advfs_jrec_t *r, bool undo);

/* Link the free tags of all pages and set their counts.  With holes, leave out
 * pages that the tag directory does not have; without, they are an error. */
int  advfs_tag_relink(advfs_dom_t *dom, bool holes);

/* A record in words */
const char *advfs_jrnl_agent(uint32_t agent);
void advfs_jrec_str(const advfs_jrec_t *r, char *buf, size_t sz);
/* All transactions with their records */
void advfs_jrnl_print(const advfs_jrnl_t *j, FILE *out);

/* Set or clear bits of the storage bitmap */
int  advfs_sbm_modify(advfs_dom_t *dom, uint32_t vd, uint32_t blk,
    uint32_t cnt, bool set);

#endif /* _ADVFS_JRNL_H_ */
