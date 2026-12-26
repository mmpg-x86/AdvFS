/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_build.h -- lay out a filesystem of version 5 in the blocks of a volume
 * that are free
 *
 * The caller says which blocks may not be used, which ones have the contents of
 * files, and then each file with its names.  This finds blocks for all metadata,
 * and gives each block of it to a function.  Without that function nothing
 * changes but the result, which says how much space is needed: the same calls
 * always give the same layout.
 *
 * There is one volume and one fileset.
 */

#ifndef _ADVFS5_BUILD_H_
#define _ADVFS5_BUILD_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "advfs/ods5_file.h"
#include "advfs5_blk.h"
#include "advfs5_fs.h"

#define ADVFS5_BUILD_FILESET	1U	/* number of the fileset */

/* A folder with so many blocks gets an index */
#define ADVFS5_BUILD_INDEX_MIN	4U

/* Takes a sealed block, or one with the value of an attribute */
typedef int (*advfs5_put_t)(void *ctx, uint64_t blk, const void *buf);

/* Where the blocks of a file are, with holes, from its block 0 on */
typedef struct advfs5_list {
	advfs5_extent_t	*e;		/* as on the disk, without the end */
	size_t		 n, alloc;
	uint64_t	 end;
	uint64_t	 blks;		/* that are not in a hole */
} advfs5_list_t;

struct advfs5_build_attr {
	uint8_t		 space;		/* ADVFS5_ATTR_ */
	uint8_t		 name_len;
	const void	*name;
	const void	*value;
	uint32_t	 len;		/* one block at most */
};

typedef struct advfs5_new_file {
	uint64_t	 fileset, num;
	uint32_t	 reuse;
	advfs5_file_t	 rec;		/* extents is set here.  blks has the
					 * blocks of an index, and gets the sum
					 * of all. */
	advfs5_list_t	 list;
	const void	*target;	/* of a link, with the size in rec */
	const struct advfs5_build_attr *attr;
	size_t		 nattr;
	advfs5_root_t	 index;		/* type 0: none */
	const advfs5_fileset_t *fset;	/* only for a file directory */
	uint64_t	 cell;		/* result: address of the first one */
} advfs5_new_file_t;

typedef struct advfs5_build {
	advfs5_hdr_t	 h;		/* sealed for the place of the main one */
	uint32_t	 size;		/* of a block */
	uint64_t	 nblk;
	uint64_t	 sec;		/* the time for all that is new */
	uint32_t	 nsec;
	uint8_t		*taken;		/* a bit for each block that must stay as
					 * it is */
	uint8_t		*used;		/* ... that version 5 uses */
	uint8_t		*made;		/* ... that has something new, with the log
					 * and the copy of the header */
	advfs5_put_t	 put;		/* or NULL */
	void		*ctx;
	int		 rc;		/* the first error */
	uint64_t	 nmade;		/* blocks, also those without a place */
	uint64_t	 over;		/* blocks for which there was no place */
	uint64_t	 longest;	/* free area, in blocks, if there is none for
					 * the log */
	/* Inside */
	uint64_t	 next;		/* no block before it is free */
	uint8_t		*trees;		/* for each block of the bitmap */
	advfs5_list_t	 bitmap, summary, cells;
	uint32_t	 levels;
	uint64_t	 level[ADVFS5_SUM_MAX_LEVELS];	/* blocks */
	uint64_t	 room, nroom;	/* blocks for more cells */
	uint8_t		*cell_buf;	/* block cpos of the cell file */
	uint64_t	 cpos;		/* where the next cell goes */
	uint32_t	 cidx;
	uint8_t		*buf;
} advfs5_build_t;

/* What the header gets from the caller.  The rest is found here. */
struct advfs5_build_opt {
	uint8_t		 uuid[16];	/* the visible one */
	uint8_t		 meta_uuid[16];
	uint8_t		 hash_seed[16];
	uint64_t	 dev_size;	/* bytes */
	uint64_t	 log_size;	/* bytes */
	uint32_t	 align;		/* of the parts of the log, 4096 or more */
	bool		 index;		/* large folders get one */
	uint64_t	 sec;
	uint32_t	 nsec;
};

/* The first error is kept in b->rc, and all calls after it do nothing.  A lack of
 * space is none: see b->over. */
int  advfs5_build_open(advfs5_build_t *b, uint32_t blk_size, uint64_t nblk);
void advfs5_build_close(advfs5_build_t *b);

/* These blocks must not be written, or already belong to files */
void advfs5_build_take(advfs5_build_t *b, uint64_t blk, uint64_t cnt);
void advfs5_build_keep(advfs5_build_t *b, uint64_t blk, uint64_t cnt);
uint64_t advfs5_build_nfree(const advfs5_build_t *b);

/* After all advfs5_build_take(): choose the places of the log, the copies, the
 * bitmap and its summary.  The log itself is up to the caller. */
int  advfs5_build_start(advfs5_build_t *b, const struct advfs5_build_opt *o,
    advfs5_put_t put, void *ctx);

/* Add a piece behind the others, perhaps after a hole */
bool advfs5_list_add(advfs5_list_t *l, uint64_t off, uint64_t len, uint64_t blk,
    bool unwritten);
void advfs5_list_free(advfs5_list_t *l);

/* A block for a file with a metadata owner, which is in buf until
 * advfs5_build_put() */
uint64_t advfs5_build_blk(advfs5_build_t *b, advfs5_list_t *l, uint64_t pos,
    const struct advfs5_blk_owner *owner, void *buf);
void advfs5_build_put(advfs5_build_t *b, uint64_t blk, void *buf);

/* A folder: begin, all names, end.  f->fileset, num and reuse are set before, and
 * list, index, size and blks by the end. */
struct advfs5_new_folder {
	advfs5_new_file_t *f;
	uint8_t		*buf;
	uint64_t	 blk, pos;
	advfs5_names_t	 names;
};
void advfs5_build_folder(advfs5_build_t *b, struct advfs5_new_folder *d,
    advfs5_new_file_t *f, uint64_t parent, uint32_t parent_reuse);
void advfs5_build_name(advfs5_build_t *b, struct advfs5_new_folder *d,
    const char *name, uint32_t len, uint64_t file, uint32_t reuse,
    uint32_t type);
void advfs5_build_folder_end(advfs5_build_t *b, struct advfs5_new_folder *d);

/* The cells of a file, and the tree of its list */
int  advfs5_build_file(advfs5_build_t *b, advfs5_new_file_t *f);

/* The rest: the file directory with these n entries, the record of the fileset,
 * the fixed cells, the bitmap and its summary.  Then b->h can be used. */
int  advfs5_build_finish(advfs5_build_t *b, const advfs5_filenum_t *e,
    uint64_t n, const advfs5_fileset_t *fset);

#endif /* _ADVFS5_BUILD_H_ */
