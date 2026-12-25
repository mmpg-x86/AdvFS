/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * replay.h -- what the source files of advfs-replay share
 */

#ifndef _REPLAY_H_
#define _REPLAY_H_

#include <stdbool.h>
#include <stdint.h>

enum command { SCAN, DUMP, VERIFY, REPLAY };

/* The same for the n volumes at paths, of version 5.  The exit status. */
int v5_run(char *const *paths, uint32_t n, enum command what, bool dry);

#endif /* _REPLAY_H_ */
