/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_file.h -- filesets, files and folders of version 5, to read
 *
 * All functions that return an int return ADVFS_E_OK or the errors of
 * advfs5_fs.h, and then fs->why has a few words.  But a volume that is not given
 * is ADVFS_E_IO here, and ADVFS_E_BAD_VERSION is something that is not known.
 */

#ifndef _ADVFS5_FILE_H_
#define _ADVFS5_FILE_H_

#include "advfs5_fs.h"

typedef struct advfs5_set {
	uint64_t	 num;
	uint32_t	 reuse;
	advfs5_fileset_t rec;
	advfs5_map_t	 files;		/* of its file directory */
	uint64_t	 nfile;		/* numbers in it, free ones too */
} advfs5_set_t;

/* How many numbers for filesets there are, with free ones and 0 */
int advfs5_set_count(advfs5_view_t *fs, uint64_t *n);

/* ADVFS_E_NOENT if there is no fileset with this number */
int advfs5_set_open(advfs5_view_t *fs, uint64_t num, advfs5_set_t *set);
void advfs5_set_close(advfs5_set_t *set);

typedef struct advfs5_fh {
	uint64_t	 num;
	uint32_t	 reuse;
	advfs5_cell_t	*cell;		/* all of its cells, that were read */
	uint64_t	*addr;		/* of each */
	uint32_t	 ncell;
	advfs5_file_t	 rec;
	advfs5_map_t	 map;
	bool		 tiny;		/* the contents are in cells */
	/* It can be used if one of the two is false, but not all is there */
	bool		 cells_cut;
	bool		 map_cut;
	char		 why[200];	/* for these */
} advfs5_fh_t;

/*
 * Open file num.  ADVFS_E_NOENT if the number is free.  After another error of
 * the first cell the file is not open.  What is wrong behind it is told in *f.
 */
int advfs5_file_open(advfs5_view_t *fs, const advfs5_set_t *set, uint64_t num,
    advfs5_fh_t *f);
void advfs5_file_close(advfs5_fh_t *f);

/* The type, ADVFS5_FT_ */
uint32_t advfs5_file_type(const advfs5_fh_t *f);

/* Block blk of the contents.  What is not there is zero, also behind the end of
 * the file in its last block. */
int advfs5_file_read(advfs5_view_t *fs, const advfs5_fh_t *f, uint64_t blk,
    void *buf);

typedef struct advfs5_name {
	const uint8_t	*name;		/* without a zero at its end */
	uint32_t	 len;
	uint64_t	 num;
	uint32_t	 reuse;
	uint32_t	 type;
} advfs5_name_t;

/*
 * Call fn for each name of a folder, until it returns another value than
 * ADVFS_E_OK, which is returned then.  Damaged blocks are left out and counted
 * in *nbad.
 */
int advfs5_folder_walk(advfs5_view_t *fs, const advfs5_set_t *set,
    const advfs5_fh_t *folder, int (*fn)(const advfs5_name_t *, void *),
    void *arg, uint64_t *nbad);

/*
 * The number that a path from the root stands for, or "#<number>".  Symbolic
 * links are not followed.  ADVFS_E_NOENT only if all of the folder could be
 * read.
 */
int advfs5_path_find(advfs5_view_t *fs, const advfs5_set_t *set,
    const char *path, uint64_t *num);

typedef struct advfs5_xattr {
	uint32_t	 space;		/* ADVFS5_ATTR_ */
	const uint8_t	*name;		/* without a zero at its end */
	uint32_t	 name_len;
	const uint8_t	*value;		/* NULL if it is damaged */
	uint32_t	 value_len;
	bool		 blks;		/* it has blocks of its own */
	const char	*why;		/* what is wrong, or NULL */
} advfs5_xattr_t;

/* Call fn for each attribute, in the same way */
int advfs5_file_attrs(advfs5_view_t *fs, const advfs5_fh_t *f,
    int (*fn)(const advfs5_xattr_t *, void *), void *arg);

#endif /* _ADVFS5_FILE_H_ */
