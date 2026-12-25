/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_folder.h -- blocks of folders of version 5
 *
 * For the kernel and for the tools. No I/O.
 */

#ifndef _ADVFS5_FOLDER_H
#define _ADVFS5_FOLDER_H

#include "advfs/advfs_compat.h"
#include "advfs/ods5_file.h"

/* What is wrong with a block, in the order of the checks */
enum advfs5_folder_state {
	ADVFS5_FOLDER_OK = 0,
	ADVFS5_FOLDER_LEN,	/* entries do not end where they should */
	ADVFS5_FOLDER_FREE,	/* a free entry with a name or a type */
	ADVFS5_FOLDER_NAME,	/* empty, too long, or a byte that cannot be in
				 * a name */
	ADVFS5_FOLDER_TYPE,
	ADVFS5_FOLDER_DOTS,	/* "." and ".." are not where they should be */
	ADVFS5_FOLDER_FILE,	/* root folder or a file without a name */
	ADVFS5_FOLDER_LARGEST,	/* all entries are right, but not the size of
				 * the largest free one */
	ADVFS5_FOLDER_STATES
};

/*
 * A block of size bytes, of which advfs5_blk_check() has checked the header and
 * the owner. at gets the byte of the entry with the error. Whether a name is
 * there twice is not checked.
 */
enum advfs5_folder_state advfs5_folder_check(const void *blk, uint32_t size,
    uint32_t *at);

/* The entry after prev, the first one with NULL, and NULL after the last one.
 * Only in a block that is right. Free entries are not left out. */
const advfs5_dirent_t *advfs5_dirent_next(const void *blk, uint32_t size,
    const advfs5_dirent_t *prev);

/* Bytes that an entry with such a name needs */
uint32_t advfs5_dirent_len(uint32_t name_len);

/* The first entries of a new block: one that is free, or "." and ".." and one
 * that is free. parent is 0 for a block that is not the first one. The file and
 * its reuse counter come from the header of the block. */
void advfs5_folder_init(void *blk, uint32_t size, uint64_t parent,
    uint32_t parent_reuse);

/*
 * Changes of a block that is right. Entries in use never move.
 */

/* The entry with this name, or NULL */
advfs5_dirent_t *advfs5_folder_find(void *blk, uint32_t size, const void *name,
    uint32_t name_len);

/* Add an entry in the first free place that is large enough, NULL if there is
 * none. Whether the name is there already, and whether the name, the number and
 * the type can be, is up to the caller: 1 to 255 bytes without '/' and 0. */
advfs5_dirent_t *advfs5_folder_add(void *blk, uint32_t size, const void *name,
    uint32_t name_len, uint64_t file, uint32_t reuse, uint32_t type);

/* Remove an entry. It joins the free ones next to it. */
void advfs5_folder_remove(void *blk, uint32_t size, advfs5_dirent_t *e);

/* Let a name be that of another file */
void advfs5_folder_replace(advfs5_dirent_t *e, uint64_t file, uint32_t reuse,
    uint32_t type);

/* Is there nothing but free entries, "." and ".."? */
bool advfs5_folder_empty(const void *blk, uint32_t size);

/* A few words for a message, never NULL */
const char *advfs5_folder_strstate(enum advfs5_folder_state state);

#endif /* _ADVFS5_FOLDER_H */
