/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_salvage.h -- copy files out of an AdvFS domain, damaged or not.
 */

#ifndef _ADVFS_SALVAGE_H_
#define _ADVFS_SALVAGE_H_

#include <sys/resource.h>
#include <sys/types.h>

#include <stdio.h>

#include "advfs_dom.h"
#include "advfs_props.h"

/*
 * The fileset that the files come from.  The functions do what those of
 * advfs_dom.h and advfs_props.h with such names do.
 */
typedef struct advfs_src advfs_src_t;

/* What parts of the volume are called in messages */
typedef struct advfs_src_words {
	const char	*num;		/* the number of a file */
	const char	*page;		/* what the data of a file is made of */
	const char	*cells;		/* where all files are described */
	const char	*cells_page;	/* a page of that */
} advfs_src_words_t;

typedef struct advfs_src_ops {
	int	(*open)(const advfs_src_t *src, uint32_t num, advfs_file_t *f);
	int	(*open_cell)(const advfs_src_t *src, const advfs_cell_ref_t *c,
		    advfs_file_t *f);
	/* Whether an open file, found by its mcell, is one of this fileset.
	 * NULL: there is only one. */
	bool	(*own)(const advfs_src_t *src, const advfs_file_t *f);
	/*
	 * The next three are for a source that has no runs in the maps of its
	 * files; the others leave them out.  Its map.npages and map.nblks only
	 * say how large a file is.
	 *
	 * copy: write the data of a file to fd, which is empty, and count what
	 * could not be read in *lost, and what was written behind the end of
	 * the file, which is no damage, in *behind.  ADVFS_E_CORRUPT: no such file is possible in the
	 * target.  left: whether a file without a name that was
	 * found by its mcell was not deleted.
	 */
	int	(*copy)(const advfs_src_t *src, const advfs_file_t *f, int fd,
		    uint32_t *lost, uint32_t *behind);
	bool	(*is_dir)(const advfs_src_t *src, const advfs_file_t *f);
	bool	(*left)(const advfs_src_t *src, const advfs_file_t *f);
	/* Page i of a run with blocks */
	int	(*read)(const advfs_src_t *src, const advfs_run_t *r,
		    uint32_t i, void *buf);
	int	(*walk)(const advfs_src_t *src, const advfs_file_t *dir,
		    int (*fn)(const advfs_dirent_t *de, void *arg), void *arg,
		    uint32_t *bad);
	int	(*props)(const advfs_src_t *src, const advfs_file_t *f,
		    advfs_props_t *p);
	/* target has room for a page */
	int	(*symlink)(const advfs_src_t *src, const advfs_file_t *f,
		    char *target);
	int	(*tag)(const advfs_src_t *src, uint32_t num,
		    advfs_tag_record_t *rec);
	int	(*tag_page)(const advfs_src_t *src, uint32_t page,
		    advfs_tdir_pg_t *td);
	/* The map of the BMT of dom->vol[i], and the state of a page of it.
	 * open_cell can still find something on one with ADVFS_E_CORRUPT. */
	const advfs_map_t *(*bmt)(const advfs_src_t *src, uint32_t i);
	int	(*bmt_page)(const advfs_src_t *src, uint32_t i, uint32_t page);
	/* The first slot of a tag directory page is in use, too, but not that
	 * of tag 0 */
	bool	first_slot;
	const advfs_src_words_t *words;	/* NULL: those of our own format */
	/* Calls fn for each file whose map leaves out a part, or has blocks of
	 * other files.  *nerr: all errors that were found and not reported.
	 * *nlost: areas that are allocated, but no file has them.  False if
	 * this cannot be checked. */
	bool	(*gaps)(const advfs_src_t *src,
		    void (*fn)(void *arg, uint32_t tag), void *arg,
		    uint32_t *nerr, uint32_t *nlost);
} advfs_src_ops_t;

struct advfs_src {
	const advfs_src_ops_t *op;
	advfs_dom_t	*dom;
	void		*set;		/* for op */
	uint32_t	 td_pages;	/* of the tag directory */
	uint32_t	 ncell;		/* on a page of the BMT */
	bool		 any_tag;	/* open finds files that are not in it */
	bool		 leaks;		/* it was reported that blocks have
					 * lost their file */
};

/*
 * Get src ready for a domain that is not from Tru64.  The journal is replayed
 * in memory: the caller has to drop that with advfs_dom_discard() and
 * advfs_dom_load().  Returns how many problems it has reported to log.
 */
uint32_t advfs_src_init(advfs_src_t *src, advfs_dom_t *dom, FILE *log);

/*
 * The copy is to replace the volume, and that can be trusted.  It also gets
 * set-id bits, file capabilities, all other extended attributes, sockets and
 * devices, and a directory of the caller gets the attributes of the root
 * directory.  Most of this needs root; what is not possible is reported.
 * Devices of Tru64 are never copied, as their numbers mean others here.
 */
#define ADVFS_COPY_ALL		0x1U

/* Allow as many open files as a walk with one open directory for each level
 * needs.  True: it has changed, and *was is the limit to set again. */
bool advfs_raise_nofile(struct rlimit *was);
/* Whether an extended attribute is copied with these flags */
bool advfs_copy_prop(const char *name, uint32_t flags);
/* The device that a copy gets.  False: none. */
bool advfs_copy_dev(const advfs_src_t *src, uint32_t rdev, dev_t *dev);

/* What was copied: files, problems, files without their set-id bits, and those
 * with an access control list of Tru64.  room is set before the first fileset,
 * UINT64_MAX for no limit but the volumes. */
typedef struct advfs_copy_sum {
	uint64_t	 room;		/* KB that may still be copied */
	uint32_t	 nfiles, nbad, npriv, nacl;
} advfs_copy_sum_t;

/*
 * Copy one fileset to an open, empty directory, which gets the attributes of
 * the root directory.  The counts are added to sum.  Only an error that stops
 * the copy is returned; the other problems are in sum, and reported to log.
 * top must belong to the caller and be closed to others (mode 0700), and what
 * advfs_salvage() says about the process is true here too.  For a fileset of
 * Tru64 look at nomem of its advfs_t64_t behind each call.
 */
int advfs_copy_fileset(const advfs_src_t *src, int top, uint32_t flags,
    FILE *log, advfs_copy_sum_t *sum);

/*
 * Copy everything that can be read to a new directory, or an empty one of the
 * caller.  Files without a name, or with one in a directory that is lost, go
 * to lost+found there.
 *
 * Files and directories get the mode, times, ACLs and extended attributes that
 * they have on the volume, and for root also the owner; a directory of the
 * caller keeps its own.  Without ADVFS_COPY_ALL in flags, set-id bits and file
 * capabilities are left out, as the volume does not have to be from a system
 * that is trusted here.
 *
 * The journal is replayed in memory for this, and all changes in memory are
 * dropped at the end; so there must be none before, and no savepoint.  The
 * umask, a limit and a signal of the process change meanwhile: it must not
 * have other threads that depend on them.  ADVFS_E_CORRUPT:
 * something is missing or not complete, and has been reported to log.
 */
int advfs_salvage(advfs_dom_t *dom, const char *dir, uint32_t flags,
    FILE *log);

/* A fileset that is copied to a directory with its name */
typedef struct advfs_copy_set {
	const advfs_src_t *src;
	const char	*name;		/* can be anything */
	uint32_t	 num;
} advfs_copy_set_t;

/*
 * What advfs_salvage() does, for n filesets that the caller has opened.  Each
 * gets a directory of its own, or without own_dirs the only one gets dir.
 * *nbad: problems that the source has reported itself, also while this runs.
 * *nomem: it had not enough memory.
 */
int advfs_salvage_sets(const advfs_copy_set_t *set, uint32_t n, bool own_dirs,
    const char *dir, uint32_t flags, const uint32_t *nbad, const bool *nomem,
    FILE *log);

/*
 * Make and open the directory for a fileset in top.  name gets what it is
 * called.  -1 and errno: that is not possible.
 */
int advfs_set_dir(const char *set_name, uint32_t num, int top, char *name,
    size_t size);

/*
 * Open the directory that files are copied to: a new one, or an empty one of
 * the caller.  Only the caller can enter it until its mode is set again;
 * *mode gets the old one, and *made says that it was not there.  -1: this has
 * been reported to stderr.
 */
int advfs_target_open(const char *dir, mode_t *mode, bool *made);

/* Say what follows from the last one of these */
void advfs_copy_acl_note(const advfs_copy_sum_t *sum, FILE *log);

#endif /* _ADVFS_SALVAGE_H_ */
