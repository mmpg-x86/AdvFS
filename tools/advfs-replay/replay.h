/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * replay.h -- what the parts of advfs-replay share
 */
#ifndef _REPLAY_H_
#define _REPLAY_H_

#include "advfs_dom.h"
#include "advfs_t64.h"

enum cmd { CMD_SCAN, CMD_DUMP, CMD_VERIFY, CMD_REPLAY };

/* Volumes made by Tru64 UNIX.  CMD_REPLAY only shows what it would do.  The
 * exit status. */
int t64_log(advfs_dom_t *dom, enum cmd what);

#endif /* _REPLAY_H_ */
