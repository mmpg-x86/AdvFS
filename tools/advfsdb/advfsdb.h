/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfsdb.h -- what the source files of advfsdb share
 */

#ifndef _ADVFSDB_H_
#define _ADVFSDB_H_

#include <stdint.h>

#define EX_BAD		1
#define EX_USE		2

/* Print a message, returns EX_BAD */
int fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* len is a multiple of 16 */
void hex_dump(const uint8_t *buf, uint32_t len);

/*
 * Run the command cmd on the volume at path, which has version 5.  vd is the
 * number that the user gave for it, or 0.  Returns the exit status.
 */
int v5_run(const char *path, uint32_t vd, const char *cmd, int argc,
    char **argv);

#endif /* _ADVFSDB_H_ */
