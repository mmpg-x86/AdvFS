/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_check.h -- check the consistency of an AdvFS domain and repair it.
 *
 * The journal has to be replayed first (advfs_jrnl_replay).  Repairs go
 * through advfs_dom_write() and stay in memory until advfs_dom_commit().  Do
 * not commit them if the result has fatal, nomem, missing_vol, unstable or read
 * errors: they are incomplete then, and advfs_dom_discard() drops them.
 */

#ifndef _ADVFS_CHECK_H_
#define _ADVFS_CHECK_H_

#include <stdio.h>

#include "advfs_dom.h"

typedef struct advfs_check_opt {
	FILE		*out;
	bool		 fix_safe;	/* repairs that cannot lose anything */
	bool		 fix_all;	/* the others too */
	bool		 verbose;	/* no limit for messages of one kind */
	bool		 no_journal;	/* repair although the journal is not
					 * clean, and lose what is in it */
	/* If set, called for each file whose extent map leaves out an mcell */
	void		(*left_out)(void *arg, uint32_t tag);
	void		*arg;
	bool		 drop_parts;	/* with fix_all: free what is left of a
					 * file without its start */
	bool		 move_root;	/* with fix_all, if root_away was set
					 * and the repairs are written */
} advfs_check_opt_t;

typedef struct advfs_check_res {
	uint32_t	nerr;		/* errors that the first pass found */
	uint32_t	nunsafe;	/* those that need fix_all */
	uint32_t	nleak;		/* leaks that the first pass found */
	uint32_t	nlost;		/* those that are blocks without a
					 * file: perhaps a map lacks them */
	bool		incomplete;	/* the first pass did not look for
					 * them, as not all owners are known */
	uint32_t	nfixed;		/* repairs made */
	uint64_t	nfreed;		/* blocks that they freed as leaks */
	uint32_t	nleft;		/* errors the last pass still found */
	uint32_t	nleak_left;
	uint32_t	nowhere;	/* a file with an mcell that fits
					 * nowhere in its map, or 0 */
	uint32_t	nparts;		/* errors left for a file without its
					 * start, which is kept */
	uint32_t	nstart;		/* these files, */
	uint32_t	part;		/* and the tag of one */
	uint32_t	nio;		/* read errors */
	uint32_t	rounds;
	bool		fatal;		/* the domain cannot be read */
	bool		nomem;		/* ... for lack of memory */
	bool		missing_vol;	/* or one too many */
	bool		no_super;	/* or one that nobody can tell */
	bool		 shared;	/* blocks had several owners */
	bool		unstable;	/* repairs did not come to an end */
	bool		 root_away;	/* the first page of the root directory
					 * is not where mkfs puts it, but that
					 * block is free */
	uint32_t	root_from;	/* move_root moved it from here, */
	uint32_t	root_to;	/* to there, or 0 if it did not, */
	uint32_t	root_old;	/* and what was there to this block */
	/* What there is */
	uint32_t	nfiles, ndirs, nother;
	uint64_t	nused, ntotal;	/* blocks */
} advfs_check_res_t;

/*
 * Check the domain, and repair it if opt says so.  An error is something
 * that makes the file system lose or mix up data, or stop.  A leak is space
 * or a file that nothing refers to: a crash between the transactions of one
 * system call can leave these behind, and they do no harm.
 */
void advfs_check(advfs_dom_t *dom, const advfs_check_opt_t *opt,
    advfs_check_res_t *res);

#endif /* _ADVFS_CHECK_H_ */
