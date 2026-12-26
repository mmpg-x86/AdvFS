/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade_back.h -- take back an upgrade to version 5
 */

#ifndef _ADVFS_UPGRADE_BACK_H_
#define _ADVFS_UPGRADE_BACK_H_

#include <stdio.h>

#include "advfs5_vol.h"

/* What the volume is afterwards */
enum advfs_back_state {
	ADVFS_BACK_NOTHING,		/* as before: nothing was written.  With
					 * ADVFS_E_OK it has version 4, and
					 * nothing was left to do. */
	ADVFS_BACK_UNSURE,		/* a write failed: try it again */
	ADVFS_BACK_UNCHECKED,		/* version 4, but the check of it did
					 * not end well */
	ADVFS_BACK_OLD			/* version 4 */
};

struct advfs_back_how {
	const char	*undo;		/* the undo file */
	/* For tests */
	const struct advfs5_sink *sink;	/* see advfs_upgrade_run.h, or NULL */
	uint32_t	 sector;	/* logical one, 0: ask the drive */
	bool		 blind;		/* the header cannot be read */
};

/*
 * Make the volume at path one of version 4 again, with the undo file of its
 * upgrade.  That is only possible as long as nothing has written to it, which
 * is proved before the first write.  A header that is damaged is no reason
 * against it.
 *
 * If the volume has version 4 already, only what a try has left behind is
 * cleared: the files can be newer than the undo file.
 *
 * ADVFS_E_CORRUPT: it cannot go back, and out has the reason.
 */
int advfs_upgrade_back(char *path, const struct advfs_back_how *how, FILE *out,
    enum advfs_back_state *state);

#endif /* _ADVFS_UPGRADE_BACK_H_ */
