/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * db.h -- between the parts of advfsdb.
 */

#ifndef _ADVFSDB_DB_H_
#define _ADVFSDB_DB_H_

#include <stdbool.h>
#include <stdint.h>

#include "advfs_dom.h"
#include "advfs_salvage.h"

#define EX_BAD		1
#define EX_USE		2
#define ARRAY_LEN(a)	(sizeof(a) / sizeof((a)[0]))

struct db {
	advfs_dom_t	 dom;
	advfs_src_t	 src;		/* the fileset that commands look at */
	bool		 rw;
	uint32_t	 vd;		/* volume that block numbers are on */
	bool		 damaged;	/* something is missing or can be wrong */
	int		 argc;		/* arguments of the command */
	char		**argv;
};

int  fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
bool num_arg(const char *s, const char *what, uint32_t *val);
int  file_arg(struct db *db, const char *s, uint32_t *tag);
int  file_open(struct db *db, const char *s, advfs_file_t *f);
/* The tags of the fileset are below this */
uint32_t ntags(const struct db *db);
bool next_file(struct db *db, uint32_t num, advfs_file_t *f);

const char *type_name(uint32_t mode);
const char *state_name(uint32_t state);
const char *rec_type_name(uint32_t t);
void print_attr(const advfs_file_t *f);
bool print_props(struct db *db, const advfs_file_t *f);
void print_runs(const advfs_file_t *f);

#endif /* _ADVFSDB_DB_H_ */
