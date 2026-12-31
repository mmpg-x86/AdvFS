/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fsck.h -- the parts of fsck_advfs
 */

#ifndef _FSCK_H_
#define _FSCK_H_

#include <stdbool.h>
#include <stdint.h>

#define EX_CLEAN	0
#define EX_FIXED	1
#define EX_LEFT		4
#define EX_OPER		8
#define EX_USAGE_	16

enum mode { M_CHECK, M_PREEN, M_ALL };

/* Check the n volumes at paths, the first of which has version 5.  Returns the
 * exit status. */
int v5_run(char *const *paths, uint32_t n, enum mode mode, bool strict);

/* Copy what can be read of such volumes to dir */
int v5_save(char *const *paths, uint32_t n, const char *dir);

#endif /* _FSCK_H_ */
