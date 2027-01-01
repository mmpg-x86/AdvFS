/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_t64.h -- read the files of a domain made by Tru64 UNIX.
 *
 * For volumes of the on-disk versions 3 and 4 that can be damaged.  Nothing
 * is ever written to them.  What is only in the log is applied in memory.
 */

#ifndef _ADVFS_T64_H_
#define _ADVFS_T64_H_

#include <stdio.h>

#include "advfs/ods_tru64.h"

#include "advfs_check.h"
#include "advfs_dom.h"
#include "advfs_salvage.h"

struct advfs_t64;

/* A fileset.  A clone reads what it does not have from its original. */
typedef struct advfs_t64_set {
	struct advfs_t64 *t;
	uint32_t	 tag;		/* in the directory of the filesets */
	uint32_t	 orig_tag;	/* of the original, 0: not a clone */
	bool		 clone;		/* also one without a known original */
	struct advfs_t64_set *orig;	/* NULL also if it is lost */
	uint32_t	 next_tag;	/* of the clone of this one */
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

/* Blocks that the original has lost in a truncate, and that belong to a file of
 * its clone.  Tru64 gives them to it in the next step, or after a crash when it
 * mounts the domain. */
typedef struct advfs_t64_cut {
	advfs_t64_home_t home;		/* with the tags of the clone's file */
	bool		 listed;	/* in the list of deleted files */
	bool		 good;		/* as Tru64 makes them */
	uint32_t	 stripe;	/* which one this is from, 0: none */
} advfs_t64_cut_t;

/* What the names of the properties of Tru64 get in front, and how those of its
 * access control lists start then */
#define ADVFS_T64_PROP		"user.tru64."
#define ADVFS_T64_ACL		ADVFS_T64_PROP "DEC_ACL"

/* A crash can leave the pages of one write of the module in any order, and it
 * has no more than these.  Of Tru64 this is not known.  A larger record of the
 * repairs could not be read again. */
#define ADVFS_T64_LOG_WRITE	32U

/* What was found in the log */
typedef struct advfs_t64_replay {
	uint32_t	 records;	/* that the recovery starts with */
	uint32_t	 pages;		/* that are not the same on the disk */
	uint32_t	 unfinished;	/* changes that Tru64 would take back */
	bool		 cut;		/* what is behind a damaged place
					 * does not count */
	bool		 torn;		/* the last write is not complete */
	uint32_t	 left;		/* pages from its end to the newest one,
					 * which are left out if torn */
	uint32_t	 newer;		/* pages on the disk that have changes
					 * which are left out, so that the
					 * replay sets them back */
	uint32_t	 maybe;		/* the same, but it can also have been a
					 * crash */
	bool		 unsure;	/* if there are such pages */
	bool		 none;		/* no page of it has a record */
	bool		 junk;		/* but one of these was written */
	uint32_t	 npages;	/* of the log */
	uint32_t	 first, last;	/* those of the recovery, if there are
					 * records */
	uint32_t	 tag;		/* 0 - that of the log */
	uint32_t	 lsn;		/* the newest one; 0: no records */
	advfs_log_rec_addr_t rec;	/* the last record, as on the disk */
	advfs_domain_id_t dmn;		/* as on the disk */
	const char	*why;		/* it cannot be used */
	/* Set by advfs_t64_open() and advfs_t64_log_show(), not by the
	 * recovery: */
	bool		 crash;		/* the domain was not unmounted */
	/* Only by advfs_t64_log_show(): */
	bool		 need;		/* Tru64 looks at it at the next mount */
	uint32_t	 version;	/* of the domain */
	uint32_t	 nbad;		/* other problems that were reported */
} advfs_t64_replay_t;

/* What a page of the log is */
enum advfs_t64_logpg {
	ADVFS_T64_LOGPG_BLANK,		/* never had a record */
	ADVFS_T64_LOGPG_OK,
	ADVFS_T64_LOGPG_CUT,		/* its last record is not complete, and
					 * is left out */
	ADVFS_T64_LOGPG_TORN,		/* written in part, not usable */
	ADVFS_T64_LOGPG_BAD		/* not a page of this log */
};

/* A record of the log: a part of a change */
typedef struct advfs_t64_logrec {
	uint32_t	 page, off;	/* off in words */
	uint32_t	 lsn;
	uint32_t	 id;		/* of the change */
	int		 level, member;	/* both 0: the last part */
	uint32_t	 pass;		/* ADVFS_T64_PASS_* */
	uint32_t	 agent;
	uint32_t	 undo_bytes, root_done_bytes, op_redo_bytes;
	bool		 left_out;	/* as its change is not finished */
} advfs_t64_logrec_t;

/*
 * For programs that show the log.  page is called for each page, then rec for
 * each record of the recovery, followed by change for each page that it
 * changes.  Then apply is called for each of these that the recovery changes in
 * memory, with its place on a volume in bytes.  redo and x are as on the disk;
 * the ranges are inside of the page.  With a damaged log it ends early.
 */
typedef struct advfs_t64_watch {
	void	*ctx;
	void	(*page)(void *ctx, uint32_t no, uint32_t lsn,
		    enum advfs_t64_logpg what);
	void	(*rec)(void *ctx, const advfs_t64_logrec_t *rec);
	void	(*change)(void *ctx, const advfs_t64_redo_t *redo,
		    const advfs_t64_range_t *x);
	void	(*apply)(void *ctx, uint32_t lsn, uint32_t pass,
		    const advfs_t64_redo_t *redo, const advfs_t64_range_t *x,
		    uint32_t vd, uint64_t off);
} advfs_t64_watch_t;

struct advfs_t64_ovl;

typedef struct advfs_t64 {
	advfs_dom_t	*dom;
	FILE		*log;
	const char	*pre;		/* in front of each problem */
	uint32_t	 version;	/* 3 or 4; what is older counts as 3 */
	bool		 older;		/* a volume has version 2 */
	uint32_t	 nbad;		/* problems reported to log */
	uint32_t	 nsafe;		/* those that can be counted again */
	bool		 missing_vol;	/* the domain has more volumes */
	advfs_map_t	 setdir;	/* the directory of the filesets */
	uint64_t	 max_pgs;	/* no file has more */
	advfs_t64_set_t	*set;
	uint32_t	 nset;
	uint32_t	 ndel;		/* others, which are being deleted */
	advfs_t64_home_t *home;		/* sorted; from all mcells */
	uint32_t	 nhome, home_alloc;
	bool		 have_homes;
	bool		 short_homes;	/* and some of these were not read */
	advfs_t64_cut_t	*cut;		/* sorted; until have_cuts all files that
					 * are being deleted */
	uint32_t	 ncut, cut_alloc;
	bool		 have_cuts;
	bool		 cuts_unsure;	/* there can be more */
	advfs_t64_home_t *shared;	/* files with blocks of others */
	uint32_t	 nshared;
	bool		 leaks;		/* blocks in use without a file */
	advfs_t64_replay_t replay;	/* what the log had */
	struct advfs_t64_ovl *ovl;	/* the pages that it has changed */
	struct t64_ck	*ck;		/* for fn of advfs_t64_check_then() */
	bool		 nomem;
} advfs_t64_t;

/*
 * Read what the volumes say about themselves and the filesets.  dom was opened
 * with ADVFS_DOM_TRU64 and has only such volumes; their maps in vol[].rsv have
 * block numbers of 512 bytes afterwards.  Damage is reported to log and
 * counted in nbad.  Only fails without memory, or if a volume was given twice.
 * nset can be 0.
 * pre is what the lines about damage begin with.  With raw all is as on the
 * disk, without the changes that are only in the log.
 */
int  advfs_t64_open(advfs_t64_t *t, advfs_dom_t *dom, FILE *log,
    const char *pre, bool raw);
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
	uint32_t	 set, num;	/* its tags, 0 for a reserved file */
	bool		 dead;		/* it is being deleted */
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

/*
 * Parts, for those who look at the tables themselves.  With rsvd an mcell is
 * one of the table with the reserved files; in version 3 that is the BMT, too.
 */
/* A page of a bitfile.  ADVFS_E_CORRUPT: it has no block. */
int  advfs_t64_page(const advfs_t64_t *t, const advfs_map_t *map,
    uint32_t page, void *buf);
int  advfs_t64_cell(const advfs_t64_t *t, bool rsvd,
    const advfs_cell_ref_t *c, advfs_mcell_t *mc);
/* The mcell behind mc.  False at the end of the chain. */
bool advfs_t64_next(const advfs_mcell_t *mc, advfs_cell_ref_t *c);
/* Whether it is the first mcell of a file or of a tag directory */
bool advfs_t64_prim(const advfs_mcell_t *mc);
/*
 * Blocks that a file loses when it gets shorter or moves to another volume get
 * a primary mcell of their own, which goes to the list of deleted files (was:
 * odm_create_xtnt_rec()).  It has the tag of the file, but only the state is
 * set in its attributes, and the extents can begin anywhere in the file.
 */
bool advfs_t64_part(const advfs_mcell_t *mc);
/* The extents of a file; what is wrong with them is in map->err.  Only fails
 * without memory. */
int  advfs_t64_map(const advfs_t64_t *t, bool rsvd,
    const advfs_cell_ref_t *prim, advfs_map_t *map);
/* The first record of this type in the chain of a file, in the copy of its mcell
 * in *mc.  len can be NULL.  NULL: there is none with at least min bytes. */
const void *advfs_t64_rec(const advfs_t64_t *t, bool rsvd,
    const advfs_cell_ref_t *prim, uint32_t type, size_t min, uint32_t *len,
    advfs_mcell_t *mc);
/* The primary mcell of a tag in use, in a tag directory with this many pages.
 * Only the number and the sequence of *tag are set, in the order of the
 * host. */
int  advfs_t64_tag(const advfs_t64_t *t, const advfs_map_t *dir, uint32_t pages,
    uint32_t num, advfs_tag_t *tag, advfs_cell_ref_t *c);
/* How many pages of a tag directory are in use.  In a damaged one this looks at
 * all pages, so ask once and not for each tag. */
uint32_t advfs_t64_tag_pages(const advfs_t64_t *t, const advfs_map_t *dir);
/* The same with one page read.  In a damaged one it can be too many: then what
 * a tag leads to has to be compared with the tag. */
uint32_t advfs_t64_tag_limit(const advfs_t64_t *t, const advfs_map_t *dir);
/* The file of a set with this primary mcell, also if it is one of those that no
 * user sees.  Its map has all of its own blocks, and a clone those of the
 * original, but not the frag. */
int  advfs_t64_file(const advfs_t64_set_t *set, const advfs_cell_ref_t *c,
    advfs_file_t *f);

/*
 * Apply the log in memory: all reads of the volumes find the changed pages then,
 * until advfs_t64_replay_free().  If it cannot be used, res->why tells it, and
 * the volumes are as before.  The maps in vol[].rsv have to be loaded again.
 * watch can be NULL.  res was cleared by the caller, who can have set what is
 * not from the log.
 */
int  advfs_t64_replay(advfs_t64_t *t, const advfs_t64_watch_t *watch,
    advfs_t64_replay_t *res);
void advfs_t64_replay_free(advfs_t64_t *t);

/*
 * Write what advfs_t64_open() has taken from the log to its place, and mark the
 * domain as unmounted.  Before that the log gets a new record, so that nobody
 * replays the old ones again.  With repairs, what advfs_t64_change() did is
 * written too, as one record of the log.  So after a crash all of it is there,
 * or nothing.  At each moment the volume can be repaired in the same way again.
 * The caller has checked the domain.  Only for a domain that was opened with
 * ADVFS_DOM_RW, has one volume, and no unfinished changes.
 * ADVFS_E_CORRUPT: nothing was written.
 */
int  advfs_t64_replay_write(advfs_t64_t *t, bool repairs);

/*
 * Change a page of a bitfile in memory, as the log does it: all reads find the
 * new contents, and advfs_t64_replay_write() writes them.  map is that of the
 * bitfile, and set and tag are its tags as on the disk.  The first change can
 * fail with ADVFS_E_CORRUPT, if the log is not one that can be written.
 */
int  advfs_t64_change(advfs_t64_t *t, const advfs_tag_t *set,
    const advfs_tag_t *tag, const advfs_map_t *map, uint32_t page,
    const void *buf);
/* How many pages of the log these changes need */
uint32_t advfs_t64_change_pages(const advfs_t64_t *t);

/* Mark all blocks that a file has on the only volume.  A bit is for blks blocks
 * of 512 bytes.  *used is for the caller to free. */
int  advfs_t64_used(advfs_t64_t *t, uint8_t **used, uint64_t *nbits,
    uint32_t *blks);

/* What advfs_t64_repair() did */
typedef struct advfs_t64_fixed {
	uint32_t	 pages;		/* of the log; 0: nothing to do */
	uint32_t	 files;		/* deleted ones that are finished */
	uint32_t	 left;		/* those that only Tru64 can finish */
	uint64_t	 kb;		/* that are free now */
} advfs_t64_fixed_t;

/*
 * In fn of advfs_t64_check_then(), if there are no errors but those that can be
 * counted again: do that, free what no file has, and finish the deletions.  All
 * is done in memory, and has to be checked before it is written.
 */
int  advfs_t64_repair(advfs_t64_t *t, advfs_t64_fixed_t *fixed);

/* The attributes of a volume, and where they are on it in bytes */
int  advfs_t64_vol_attr(const advfs_t64_t *t, uint32_t vd, advfs_vol_attr_t *va,
    uint64_t *off);

/*
 * Show the log of the volumes, also if no recovery needs it.  Damage that is
 * not in the log is reported to out.  Only fails without memory, or if a volume
 * was given twice; else see res.
 */
int  advfs_t64_log_show(advfs_dom_t *dom, FILE *out, const char *pre,
    const advfs_t64_watch_t *watch, advfs_t64_replay_t *res);

/*
 * Check the domain and write what is wrong to out.  Nothing is repaired.
 * Without verbose the number of lines of one kind is limited.
 */
void advfs_t64_check(advfs_dom_t *dom, FILE *out, bool verbose,
    advfs_check_res_t *res);
/* The same, and then call fn with the open domain, which has the changes of the
 * log in memory.  It is not called if the volumes do not belong together. */
void advfs_t64_check_then(advfs_dom_t *dom, FILE *out, bool verbose,
    advfs_check_res_t *res, void (*fn)(void *arg, advfs_t64_t *t), void *arg);

#endif /* _ADVFS_T64_H_ */
