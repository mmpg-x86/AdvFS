/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_check_t64.h -- between the parts of the check of Tru64 domains.
 */

#ifndef _ADVFS_CHECK_T64_H_
#define _ADVFS_CHECK_T64_H_

#include <stdarg.h>
#include <stdio.h>

#include "advfs_check.h"
#include "advfs_t64.h"

#define MAX_MSGS	20U	/* of one kind */
#define MAX_KINDS	64U
#define NONE		ADVFS_XTNT_TERM
/* What the tag directories have as their fileset (was: staticRootTagDirTag) */
#define ROOT_SET	(0U - 2U)

/* SAFE: an error in something that can be counted again from the rest.
 * NAME: one in the names that can be repaired, but that loses what was there */
enum t64_sev { ERR, LEAK, SAFE, NAME };

/* What is known of an mcell */
#define C_USED		0x01U	/* it has a tag */
#define C_PRIM		0x02U	/* the first one of a file */
#define C_SEEN		0x04U	/* a chain has it */
#define C_FREE		0x08U	/* it is in the list of its page */
#define C_LOST		0x10U	/* its page cannot be read */
#define C_DEL		0x20U	/* the first one of a file in a list of deleted
				 * files */

struct t64_cellst {
	uint32_t	 set, set_seq, num, seq;
	uint32_t	 flags;
};

/* The mcells of a BMT, or of an RBMT */
struct t64_table {
	const advfs_map_t *map;
	bool		 rsvd;		/* that of the reserved files */
	uint32_t	 vd;
	uint32_t	 npages;
	struct t64_cellst *cell;
};

/*
 * What repairs an error in the names.  Only those of the first kind that there
 * are can be made at once: the others can be different then.
 */
enum t64_cure_kind {
	CURE_ALIVE,		/* as CURE_LINKS, if it says that it has none:
				 * without a name it would be a deleted one */
	CURE_LAST,		/* the last entry of the page is at off */
	CURE_DROP,		/* take out the entry at page, off */
	CURE_TAG,		/* it is for tag */
	CURE_TWICE,		/* as CURE_DROP: the name is there twice, here
				 * for tag, and for the file other at page2,
				 * off2 */
	CURE_NAME,		/* the file tag, whose primary mcell is file,
				 * gets a name in this directory, or if that is
				 * full, in the root directory.  other: it says
				 * that it is in another one */
	CURE_DOT,		/* the first entry of page 0 is "." */
	CURE_DOTDOT,		/* the second one is "..", for tag */
	CURE_PARENT,		/* the directory is in tag */
	CURE_LINKS,		/* the file has links names */
	CURE_INDEX,		/* the directory goes on without its index */
	CURE_UNUSED		/* the file is an index that no directory has */
};

struct t64_cure {
	enum t64_cure_kind kind;
	uint32_t	 set;		/* the tag of the fileset */
	uint32_t	 num;		/* the directory, or the file */
	advfs_cell_ref_t cell;		/* its primary mcell */
	uint32_t	 page, off;
	uint32_t	 page2, off2, other;
	uint32_t	 links;
	advfs_tag_t	 tag;
	advfs_cell_ref_t file, root;
	bool		 is_dir;
};

struct t64_ck {
	advfs_t64_t	 t;
	FILE		*out;
	bool		 verbose;
	advfs_check_res_t *res;
	struct t64_table *bmt, *rbmt;	/* for each volume; version 3 has no
					 * RBMT */
	uint32_t	 setdir_pages;	/* of the directory of the filesets */
	const char	*kind[MAX_KINDS];
	uint32_t	 kindcnt[MAX_KINDS];
	uint32_t	 nkinds;
	uint32_t	 nleft_out;	/* indexes that metadump left out */
	uint32_t	 nsafe;		/* problems that are SAFE */
	uint32_t	 nname;		/* problems that are NAME */
	uint32_t	 nlacks;	/* files that have no blocks for some of
					 * their pages */
	struct t64_quota *quota;	/* what the quota files should say */
	uint32_t	 nquota, quota_alloc;
	struct t64_del	*del;		/* deleted files in the quotas */
	uint32_t	 ndel, del_alloc;
	struct t64_cure	*cure;		/* for the problems that are NAME */
	uint32_t	 ncure, cure_alloc;
};

/* A file in a list of deleted ones that had a user at the crash.  The mount
 * that frees it takes it off the quotas.  They have to count it until then. */
struct t64_del {
	uint32_t	 set;		/* the tag of the fileset */
	advfs_cell_ref_t cell;		/* its primary mcell */
	uint32_t	 uid, gid;
	uint64_t	 blks;
	bool		 unsure;	/* these are not known */
	bool		 gone;		/* the repair has finished it */
};

/* An entry of a quota file that is wrong, or will be when a deleted file is
 * gone.  files and blks are without those of struct t64_del. */
struct t64_quota {
	uint32_t	 set;		/* the tag of the fileset */
	uint32_t	 num, seq;	/* the tag of the quota file */
	advfs_cell_ref_t cell;		/* its primary mcell */
	bool		 group;
	uint32_t	 id;		/* of the user or the group */
	uint32_t	 files;
	uint64_t	 blks;
	uint32_t	 says_files;	/* the file now */
	uint64_t	 says_blks;
};

void advfs_t64_problem(struct t64_ck *ck, enum t64_sev sev, const char *fmt,
    ...) __attribute__((format(printf, 3, 4)));

/* The same, with where in front of it */
void advfs_t64_vproblem(struct t64_ck *ck, enum t64_sev sev, const char *where,
    const char *fmt, va_list ap) __attribute__((format(printf, 4, 0)));

/* What each table is called */
const char *advfs_t64_table_name(const struct t64_ck *ck,
    const struct t64_table *tb);

/*
 * The parts of an mcell that can be judged without the rest of its file.
 * heads: it is the one with the heads of the lists, and belongs to no file.
 */
void advfs_t64_check_cell(struct t64_ck *ck, const struct t64_table *tb,
    uint32_t page, uint32_t cell, const advfs_mcell_t *mc, bool heads);

/* What the files of a fileset say about themselves, their names, the frags and
 * the quotas */
void advfs_t64_check_files(struct t64_ck *ck, const advfs_t64_set_t *s);

/*
 * Repair the names, as far as it can be done before the next check: in memory,
 * with advfs_t64_change() of w.  ADVFS_E_CORRUPT: there is no repair.
 */
int advfs_t64_cure(advfs_t64_t *w, const struct t64_ck *ck,
    advfs_t64_fixed_t *fixed);

/* Mark the blocks of a file as free in the storage bitmap, in the same way */
int advfs_t64_blocks_give(advfs_t64_t *w, const struct t64_ck *ck,
    const advfs_map_t *file);

/* The end of a list of mcells */
bool advfs_t64_nil(const advfs_mcell_id_t *id);
/* The fileset with this tag, or NULL */
const advfs_t64_set_t *advfs_t64_set_of(const struct t64_ck *ck, uint32_t tag);
/* The mcell in the table of all files, or with rsvd in that of the reserved
 * ones.  NULL: there is none at this place. */
struct t64_cellst *advfs_t64_cell_at(const struct t64_ck *ck, bool rsvd,
    const advfs_cell_ref_t *c);

#endif /* _ADVFS_CHECK_T64_H_ */
