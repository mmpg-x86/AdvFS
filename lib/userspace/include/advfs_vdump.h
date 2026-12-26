/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_vdump.h -- read the backups that vdump of Tru64 UNIX makes.
 *
 * Such a backup, a save-set, is a row of blocks of one size.  First come all
 * directories, then the files, each with the inode number of its directory.
 * The format was taken from vdump and vrestore of HP (tapefmt.h, lzw.c).
 */

#ifndef _ADVFS_VDUMP_H_
#define _ADVFS_VDUMP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define ADVFS_VD_NAME_MAX	255U

/* What is used of struct stat of Tru64 UNIX */
typedef struct {
	uint32_t	ino;
	uint32_t	mode;
	uint32_t	nlink;
	uint32_t	uid;
	uint32_t	gid;
	uint32_t	rdev;
	int64_t		size;
	int32_t		atime, uatime;
	int32_t		mtime, umtime;
} advfs_vd_stat_t;

typedef enum {
	ADVFS_VD_DIR,		/* a directory; all of them come first */
	ADVFS_VD_DIR_ATTR,	/* again, before its files: st, ADVFS_VD_PROP */
	ADVFS_VD_FILE,		/* a file: ADVFS_VD_PROP, _DATA, _FILE_END */
	ADVFS_VD_DEV,		/* a device or a pipe */
	ADVFS_VD_SYMLINK,	/* to target */
	ADVFS_VD_LINK,		/* another name of the file st.ino */
	ADVFS_VD_PROP,		/* an extended attribute of the last one */
	ADVFS_VD_DATA,		/* data of the last file */
	ADVFS_VD_FILE_END	/* the last file has no more data */
} advfs_vd_kind_t;

typedef struct {
	advfs_vd_kind_t	 kind;
	advfs_vd_stat_t	 st;		/* not for _PROP and _DATA */
	uint32_t	 parent;	/* inode number of its directory */
	/*
	 * One component of a path, never "", "." or ".." and without a slash;
	 * NULL if the backup has something else.  The directory that was
	 * backed up has the name "." there, and it is its own parent.
	 * _PROP: the name of the attribute.
	 */
	const char	*name;
	const char	*target;	/* _SYMLINK */
	uint32_t	 first_parent;	/* _LINK: where the file itself is */
	const char	*first_name;
	const uint8_t	*data;		/* _DATA, _PROP */
	size_t		 len;
	int64_t		 off;		/* _DATA: place in the file */
	/*
	 * _FILE_END: the content is good up to keep, or all of it if keep is
	 * -1.  What was reported as data behind it can be from another file.
	 */
	int64_t		 keep;
	uint64_t	 lost;		/* _FILE_END: bytes missing before */
} advfs_vd_event_t;

/* Not 0: stop, and advfs_vdump_read returns it */
typedef int (*advfs_vd_cb_t)(const advfs_vd_event_t *ev, void *arg);

typedef struct advfs_vdump advfs_vdump_t;

typedef struct {
	char		version[33];	/* of the format */
	uint32_t	block_size;
	uint32_t	xor_blocks;	/* 0, or a spare block after as many */
	bool		compressed;
	uint32_t	id;		/* when it was started, */
	uint32_t	date;		/* seconds since 1970 */
	char		source[1026];	/* path of the directory, after _read */
	uint64_t	nblocks;	/* blocks read */
	uint64_t	nlost;		/* blocks that are damaged or missing */
	uint64_t	nfixed;		/* damaged, restored with a spare one */
	uint32_t	nquota;		/* records with quotas, left out */
	uint32_t	nbad;		/* problems reported */
	bool		complete;	/* the end was seen */
} advfs_vd_info_t;

/*
 * The backup is in the n files, one after the other as on several tapes; "-"
 * is the standard input.  Problems go to log.  NULL: there is no backup in
 * them, or no memory, and this has been reported.
 */
advfs_vdump_t *advfs_vdump_open(char *const *files, int n, FILE *log);
const advfs_vd_info_t *advfs_vdump_info(const advfs_vdump_t *vd);

/*
 * Read all of it, once.  0, what cb returned, or -1 if a file cannot be read;
 * nbad in the info tells whether anything is missing.
 */
int advfs_vdump_read(advfs_vdump_t *vd, advfs_vd_cb_t cb, void *arg);
void advfs_vdump_close(advfs_vdump_t *vd);

#endif /* _ADVFS_VDUMP_H_ */
