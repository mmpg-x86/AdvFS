/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade_restore.h -- the header of an upgrade that was not finished
 */

#ifndef _ADVFS_UPGRADE_RESTORE_H_
#define _ADVFS_UPGRADE_RESTORE_H_

#include <stdbool.h>
#include <stdio.h>

#include "advfs5_vol.h"

/* What the volume is afterwards */
enum advfs_restore_state {
	ADVFS_RESTORE_NOTHING,		/* as before: nothing was written */
	ADVFS_RESTORE_UNSURE,		/* a write failed: try it again */
	ADVFS_RESTORE_NEW,		/* version 5, but the upgrade is not
					 * finished */
	ADVFS_RESTORE_DONE
};

struct advfs_restore_how {
	bool		 write;		/* false: only tell whether it can be
					 * done */
	/* For tests */
	const struct advfs5_sink *sink;	/* see advfs_upgrade_run.h, or NULL */
	bool		 blind;		/* the header cannot be read */
};

/*
 * The power failed during an upgrade, and the header is damaged.  If the upgrade
 * had already begun to clear version 4, the marked copy near the header is that of
 * a complete volume of version 5: write the header again as the upgrade did, and
 * finish the upgrade.
 *
 * All is proved before the first write.  One case cannot be told apart: an
 * upgrade that stopped earlier, a volume that stayed in use with version 4 and
 * has now lost both its superblock and its first page of metadata, and all that
 * version 5 looks at is as it was.  Then this brings back the day of that
 * upgrade.  So the user has to ask for it.
 *
 * ADVFS_E_CORRUPT: it cannot be done, and out has the reason.
 */
int advfs_upgrade_restore(const char *path, const struct advfs_restore_how *how,
    FILE *out, enum advfs_restore_state *state);

/*
 * Clear a marked copy near the header of a volume that is certainly one of
 * version 4 and has no errors, open to write as fd.  Version 4 has no use for
 * that place.  *any says whether there was one.
 */
int advfs_upgrade_forget(int fd, const char *path, bool *any);

#endif /* _ADVFS_UPGRADE_RESTORE_H_ */
