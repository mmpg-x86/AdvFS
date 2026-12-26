/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfsdb.h -- what the source files of advfsdb share
 */

#ifndef _ADVFSDB_H_
#define _ADVFSDB_H_

#include <stdint.h>

#include "advfs5_vol.h"

#define EX_BAD		1
#define EX_USE		2

/* Print a message, returns EX_BAD */
int fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Whether none of these files exists.  Prints the first one that does. */
bool names_free(char *const names[], uint32_t n);

/* len is a multiple of 16 */
void hex_dump(const uint8_t *buf, uint32_t len);

/* For the type in a file mode */
char type_char(uint32_t mode);
const char *type_name(uint32_t mode);

void print_time(const char *what, int64_t sec, int32_t nsec);

/*
 * Run the command cmd on the volumes in paths, the first of which has version
 * 5.  set names a fileset, or is NULL.  vd is the number of the volume that
 * block numbers are on, or 0.  Returns the exit status.
 */
int v5_run(char **paths, uint32_t npaths, const char *set, uint32_t vd,
    const char *cmd, int argc, char **argv);

/* Say that -f is not for this command, and return the exit status */
int v5_no_set(const char *cmd);

/* The commands that need all of the filesystem.  -1 if cmd is none of them. */
int v5_files(const advfs5_dev_t *v, uint32_t nvol, const char *set,
    const char *cmd, int argc, char **argv);

#endif /* _ADVFSDB_H_ */
