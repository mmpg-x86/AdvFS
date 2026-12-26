/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade_run.h -- carry out an upgrade to version 5
 */

#ifndef _ADVFS_UPGRADE_RUN_H_
#define _ADVFS_UPGRADE_RUN_H_

#include <stdio.h>

#include "advfs5_vol.h"
#include "advfs_dom.h"

struct advfs_upgrade_how {
	const char	*undo;		/* new file that leads back, or NULL:
					 * what is needed after a torn write is
					 * printed instead */
	uint64_t	 log_size;	/* bytes, 0: the usual size */
	bool		 index;		/* large folders get one */
	bool		 verbose;
	/* For tests: gets all writes, and must do them, too.  NULL: none */
	const struct advfs5_sink *sink;
};

/* What the volume is afterwards */
enum advfs_upgrade_state {
	ADVFS_UPGRADE_OLD,		/* version 4, with all its files */
	ADVFS_UPGRADE_UNSURE,		/* the one write that decides failed */
	ADVFS_UPGRADE_NEW,		/* version 5, but something is left to
					 * do */
	ADVFS_UPGRADE_UNCHECKED,	/* version 5, with nothing left to do,
					 * but the check of it did not end
					 * well */
	ADVFS_UPGRADE_DONE
};

/*
 * Upgrade the volume of dom, which was opened to write, and in which
 * advfs_check() has found nothing.  All else is looked at here.  The volume
 * stays one of version 4 until a single sector is written, and is a complete
 * one of version 5 from then on.  dom can only be closed afterwards.
 *
 * ADVFS_E_OK: the volume is ADVFS_UPGRADE_DONE, and the check of version 5
 * finds nothing.  Another error is said in out or on stderr.
 */
int advfs_upgrade_run(advfs_dom_t *dom, const struct advfs_upgrade_how *how,
    FILE *out, enum advfs_upgrade_state *state);

#endif /* _ADVFS_UPGRADE_RUN_H_ */
