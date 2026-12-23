/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AdvFS directory page parsing helpers.
 *
 * Provides pure-C, inline helpers for iterating directory entries and
 * locating the hidden full-tag field that follows each entry's name.
 * All functions are side-effect-free and require no I/O.
 *
 * Rules:
 *   - Only <stdint.h>, <stddef.h>, <stdbool.h> (via ods.h) are permitted.
 *   - No malloc, printf, or syscalls.
 *
 * The on-disk directory types (advfs_dir_entry_t, advfs_dir_block_t)
 * are defined in ods.h.  This header provides the helpers that operate
 * on a caller-supplied 8192-byte directory page buffer.
 *
 * was: GETTAGP macro + seq_search iteration logic in fs_dir.h /
 *      fs_dir_routines.c
 */

#ifndef _ADVFS_ODS_DIR_H_
#define _ADVFS_ODS_DIR_H_

#include "ods.h"
#include "ods_endian.h"

/*
 * ADVFS_DIR_ENTRY_TAG_OFF(namecount)
 *
 * Byte offset, from the start of an advfs_dir_entry_t, at which the
 * hidden full advfs_tag_t (8 bytes) begins.
 *
 * Formula (from GETTAGP in fs_dir.h):
 *   offset = sizeof(header) + namecount + (4 - namecount % 4)
 *          = 8 + namecount + (4 - namecount % 4)
 *
 * The padding term is always 1–4 (never 0), so the tag always starts
 * at least 4 bytes past the last name byte.  Only call this for active
 * entries (entry->tag_num != 0).
 *
 * was: GETTAGP() in fs_dir.h
 */
#define ADVFS_DIR_ENTRY_TAG_OFF(nc) \
	((size_t)(8U + (uint32_t)(nc) + (4U - (uint32_t)(nc) % 4U)))

/*
 * advfs_dir_entry_tag -- pointer to the hidden advfs_tag_t in an entry
 *
 * Returns a pointer into the page buffer at the tag's location.
 * The caller must have validated entry->size >= ADVFS_DIR_ENTRY_MIN_ACTIVE
 * before calling (i.e. the buffer really holds a complete tag).
 *
 * was: GETTAGP() in fs_dir.h
 */
static inline const advfs_tag_t *
advfs_dir_entry_tag(const advfs_dir_entry_t *e)
{
	return (const advfs_tag_t *)
	    ((const uint8_t *)e +
	    ADVFS_DIR_ENTRY_TAG_OFF(ADVFS_R16(e->namecount)));
}

/*
 * advfs_dir_iter_t -- iterator state for a single directory page
 *
 * Initialise with advfs_dir_iter_init(), then call advfs_dir_iter_next()
 * repeatedly until it returns NULL.
 *
 * The iterator walks ALL entries in the page (active and free), stopping
 * before the advfs_dir_block_t trailer.  Callers test entry->tag_num to
 * distinguish active entries from free space.
 */
typedef struct advfs_dir_iter {
	const uint8_t *page;	/* base of 8192-byte directory page */
	uint32_t       offset;	/* current byte offset within the page */
} advfs_dir_iter_t;

/*
 * advfs_dir_iter_init -- initialise an iterator over a directory page
 *
 * page must point to the start of an 8192-byte (ADVFS_DIR_PAGE_SZ)
 * buffer holding one directory page.  The caller is responsible for
 * verifying the page's advfs_dir_block_t before iterating.
 */
static inline void
advfs_dir_iter_init(advfs_dir_iter_t *it, const void *page)
{
	it->page   = (const uint8_t *)page;
	it->offset = 0;
}

/*
 * advfs_dir_iter_next -- advance to and return the next directory entry
 *
 * Returns a pointer to the current entry then advances the internal
 * offset by entry->size.  Returns NULL when:
 *   - the usable region (bytes 0–8179) is exhausted, or
 *   - the current entry has an invalid size (< ADVFS_DIR_ENTRY_MIN,
 *     not 4-byte aligned, or would overflow the usable region).
 *
 * On a corrupt entry the iterator stops and returns NULL; the caller
 * should treat the page as corrupt.
 *
 * was: the inner loop of seq_search() in fs_dir_routines.c
 */
static inline const advfs_dir_entry_t *
advfs_dir_iter_next(advfs_dir_iter_t *it)
{
	const advfs_dir_entry_t *e;
	uint16_t                 esz;
	uint32_t                 remaining;

	if (it->offset >= (uint32_t)ADVFS_DIR_USABLE_SZ)
		return NULL;

	e = (const advfs_dir_entry_t *)(it->page + it->offset);

	/* Read size with endian conversion — on-disk is LE.
	 * Writers use ADVFS_W16; readers must use ADVFS_R16 to
	 * avoid split-brain on BE hosts (review R2-B1). */
	esz = ADVFS_R16(e->size);

	/* Validate size before advancing. */
	if (esz < ADVFS_DIR_ENTRY_MIN)
		return NULL;
	if ((esz & 3U) != 0)
		return NULL;
	remaining = ADVFS_DIR_USABLE_SZ - it->offset;
	if (esz > remaining)
		return NULL;

	it->offset += esz;
	return e;
}

#endif /* _ADVFS_ODS_DIR_H_ */
