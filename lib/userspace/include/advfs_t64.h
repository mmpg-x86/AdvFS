/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_t64.h -- read the files of a domain made by Tru64 UNIX.
 *
 * For volumes of the on-disk versions 3 and 4 that can be damaged.  Nothing
 * is ever written to them.  The log is not replayed, as only Tru64 can do
 * that; what was in it and not yet in its place is missing.
 */

#ifndef _ADVFS_T64_H_
#define _ADVFS_T64_H_

#include <stdio.h>

#include "advfs_dom.h"
#include "advfs_salvage.h"

struct advfs_t64;

/* A fileset.  A clone reads what it does not have from its original. */
typedef struct advfs_t64_set {
	struct advfs_t64 *t;
	uint32_t	 tag;		/* in the directory of the filesets */
	uint32_t	 orig_tag;	/* of the original, 0: not a clone */
	struct advfs_t64_set *orig;	/* NULL also if it is lost */
	uint32_t	 nclone;	/* that it says it has */
	uint32_t	 frag_tag;	/* 0: no frag file */
	char		 name[ADVFS_BFS_NAME_SZ + 1];	/* can be empty */
	advfs_cell_ref_t cell;		/* primary mcell of the tag directory,
					 * volume 0: lost */
	advfs_map_t	 tagdir;
	advfs_file_t	 frags;
	bool		 has_frags;
	advfs_src_t	 src;		/* for advfs_salvage */
} advfs_t64_set_t;

/* The primary mcell of a file, found without the tag directory */
typedef struct advfs_t64_home {
	uint32_t	 set, num, seq;
	advfs_cell_ref_t cell;
} advfs_t64_home_t;

/* What the names of the properties of Tru64 get in front, and how those of its
 * access control lists start then */
#define ADVFS_T64_PROP		"user.tru64."
#define ADVFS_T64_ACL		ADVFS_T64_PROP "DEC_ACL"

typedef struct advfs_t64 {
	advfs_dom_t	*dom;
	FILE		*log;
	uint32_t	 version;
	uint32_t	 nbad;		/* problems reported to log */
	uint64_t	 max_pgs;	/* no file has more */
	advfs_t64_set_t	*set;
	uint32_t	 nset;
	uint32_t	 ndel;		/* others, which are being deleted */
	advfs_t64_home_t *home;		/* sorted; from all mcells */
	uint32_t	 nhome, home_alloc;
	bool		 have_homes;
	advfs_t64_home_t *shared;	/* files with blocks of others */
	uint32_t	 nshared;
	bool		 leaks;		/* blocks in use without a file */
	/* Changes can be in the log and not in their place.  With version 4
	 * that is possible also after a clean unmount. */
	bool		 log_used;
	bool		 nomem;
} advfs_t64_t;

/*
 * Read what the volumes say about themselves and the filesets.  dom was opened
 * with ADVFS_DOM_TRU64 and has only such volumes; their maps in vol[].rsv have
 * block numbers of 512 bytes afterwards.  Damage is reported to log and
 * counted in nbad.  Only fails without memory, or if there is no fileset.
 */
int  advfs_t64_open(advfs_t64_t *t, advfs_dom_t *dom, FILE *log);
void advfs_t64_close(advfs_t64_t *t);

/* Make a directory for a fileset in the open directory top, and open it.  name
 * gets its name: that of the fileset, if it can be one.  -1: errno */
int  advfs_t64_set_dir(const advfs_t64_set_t *set, int top, char *name,
    size_t size);

/* What the blocks of a bitfile are */
enum advfs_t64_use {
	ADVFS_T64_USE_BMT,		/* or the RBMT */
	ADVFS_T64_USE_SBM,
	ADVFS_T64_USE_TAGS,		/* a tag directory */
	ADVFS_T64_USE_LOG,
	ADVFS_T64_USE_BOOT,
	ADVFS_T64_USE_FRAGS,
	ADVFS_T64_USE_INDEX,		/* of a directory */
	ADVFS_T64_USE_DIR,
	ADVFS_T64_USE_LINK,
	ADVFS_T64_USE_DATA		/* a file, or not known */
};

typedef struct advfs_t64_bf {
	enum advfs_t64_use use;
	uint32_t	 vd;		/* where its primary mcell is */
	const advfs_map_t *map;		/* its own blocks */
	uint32_t	 pages;		/* those behind were never written, and
					 * have what was there before */
	uint32_t	 mode;		/* 0: it has no attributes */
	int64_t		 size;
	bool		 in_cell;	/* the target of a link is there */
} advfs_t64_bf_t;

/*
 * Call fn for each bitfile that has a primary mcell, also for those without a
 * tag, and for those that are being deleted.  A clone only has the blocks that
 * are its own.  Stops if fn returns something else than 0, and returns that.
 */
int  advfs_t64_bitfiles(const advfs_t64_t *t,
    int (*fn)(void *arg, const advfs_t64_bf_t *bf), void *arg);

/* Whether this can be the page of a BMT with this number */
bool advfs_t64_bmt_page_ok(const advfs_t64_t *t, const advfs_bmt_page_t *pg,
    uint32_t page);

#endif /* _ADVFS_T64_H_ */
