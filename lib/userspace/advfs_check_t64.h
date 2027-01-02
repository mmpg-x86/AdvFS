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

/* SAFE: an error in something that can be counted again from the rest */
enum t64_sev { ERR, LEAK, SAFE };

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
	uint32_t	 nlacks;	/* files that have no blocks for some of
					 * their pages */
	struct t64_quota *quota;	/* what the quota files should say */
	uint32_t	 nquota, quota_alloc;
	struct t64_del	*del;		/* deleted files in the quotas */
	uint32_t	 ndel, del_alloc;
};

/* A file in a list of deleted ones that had a user at the crash.  The mount
 * that frees it takes it off the quotas.  They have to count it until then. */
struct t64_del {
	uint32_t	 set;		/* the tag of the fileset */
	advfs_cell_ref_t cell;		/* its primary mcell */
	uint32_t	 uid, gid;
	uint64_t	 blks;
	bool		 unsure;	/* it can have more */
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
	uint64_t	 says_blks;	/* the file now */
};

void advfs_t64_problem(struct t64_ck *ck, enum t64_sev sev, const char *fmt,
    ...) __attribute__((format(printf, 3, 4)));

/* The same, with where in front of it */
void advfs_t64_vproblem(struct t64_ck *ck, enum t64_sev sev, const char *where,
    const char *fmt, va_list ap) __attribute__((format(printf, 4, 0)));

/* Whether one more line of this kind is shown, for those that are no problem of
 * their own.  Each format at its own address is a kind. */
bool advfs_t64_show(struct t64_ck *ck, const char *fmt);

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

/* The end of a list of mcells */
bool advfs_t64_nil(const advfs_mcell_id_t *id);
/* The fileset with this tag, or NULL */
const advfs_t64_set_t *advfs_t64_set_of(const struct t64_ck *ck, uint32_t tag);
/* The mcell in the table of all files, or with rsvd in that of the reserved
 * ones.  NULL: there is none at this place. */
struct t64_cellst *advfs_t64_cell_at(const struct t64_ck *ck, bool rsvd,
    const advfs_cell_ref_t *c);

#endif /* _ADVFS_CHECK_T64_H_ */
