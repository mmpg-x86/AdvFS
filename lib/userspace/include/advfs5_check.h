/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_check.h -- whether a filesystem of version 5 is as it should be
 */

#ifndef _ADVFS5_CHECK_H_
#define _ADVFS5_CHECK_H_

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "advfs5_fix.h"
#include "advfs5_fs.h"
#include "advfs5_vol.h"

typedef struct advfs5_check_res {
	uint64_t	 nerr;		/* what is wrong */
	uint64_t	 nfix;		/* errors that leave no doubt what has
					 * to be there */
	uint64_t	 nback;		/* those of nfix where the repair goes
					 * back to an older state */
	uint64_t	 nmend;		/* those of nfix in files and folders,
					 * and not in the fixed cells, bitmap or
					 * summary */
	uint64_t	 nlost;		/* those of nmend that are files without
					 * a name */
	uint64_t	 nuse;		/* those of nfix in the use of a user,
					 * group or project in the quotas */
	uint64_t	 nindex;	/* those of nfix in the indexes of
					 * folders */
	uint64_t	 nstale;	/* indexes that are not kept up any more
					 * and have blocks, which is no error.
					 * The first repair makes them empty,
					 * so that their blocks are leaks. */
	uint64_t	 nempty;	/* the same without blocks: they can be
					 * made again */
	uint64_t	 nleak;		/* areas in use that nothing owns */
	uint64_t	 nold;		/* sums of the free space that are only
					 * hints, and wrong */
	uint64_t	 nfile, nfolder, nother;
	uint64_t	 nused, nblk;	/* blocks, on all volumes */
	bool		 replay;	/* the log has to be replayed: that was
					 * done in memory */
	bool		 cut;		/* cut_log of volume 1 was set, and the
					 * log is damaged: only a part of it was
					 * replayed.  Not in nerr. */
	uint32_t	 noff;		/* quotas that nmend turns off, and the
					 * first ones: fileset and number of the
					 * file */
	struct {
		uint64_t	 fileset, file;
	}		 off[8];
	uint64_t	 newest;	/* number of a segment in a block */
	bool		 missing;	/* not all volumes were given */
	bool		 newer;		/* has something that is not known here,
					 * and can own blocks */
	bool		 unknown;	/* a cell has a record that is not known
					 * here, with any mark: what looks like a
					 * leak or a wrong count can be right,
					 * and there is no repair for it */
} advfs5_check_res_t;

/* Whether the check has nothing at all to say, as for a new volume */
static inline bool
advfs5_check_nothing(const advfs5_check_res_t *r)
{
	return r->nerr + r->nfix + r->nleak + r->nold + r->nstale +
	    r->nempty == 0 && !r->replay && !r->cut && !r->missing &&
	    !r->newer && !r->unknown;
}

/*
 * Check the ndev volumes at dev, which were opened.  Only reads.  Each error is
 * a line in out, which starts with [ERR], [LEAK] or [OLD].  Without another
 * result than ADVFS_E_OK all has been looked at.
 */
int advfs5_check(const advfs5_dev_t *dev, uint32_t ndev, FILE *out,
    advfs5_check_res_t *res);

/*
 * The same, and what repairs those errors, frees all leaks and corrects the
 * sums goes to *fix, which the caller frees.  It stays empty if there is any
 * other error, or if something is missing or not known: what looks like a leak
 * can belong to it.
 */
int advfs5_check_fix(const advfs5_dev_t *dev, uint32_t ndev, FILE *out,
    advfs5_check_res_t *res, advfs5_fix_t *fix);

/*
 * The same without repairs, and *seen gets the blocks of metadata, as they are
 * after a replay of the log.  What a damaged block leads to is not there.  The
 * caller frees *seen, also after an error.
 */
int advfs5_check_seen(const advfs5_dev_t *dev, uint32_t ndev, FILE *out,
    advfs5_check_res_t *res, advfs5_seen_t *seen);
void advfs5_seen_free(advfs5_seen_t *seen);

#endif /* _ADVFS5_CHECK_H_ */
