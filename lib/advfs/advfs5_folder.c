/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_folder.c -- blocks of folders of version 5
 */

#include "advfs/advfs_compat.h"
#include "advfs/ods_endian.h"
#include "advfs5_folder.h"

#define START	((uint32_t)(sizeof(advfs5_blk_t) + sizeof(advfs5_folder_t)))
#define ENTRY	((uint32_t)sizeof(advfs5_dirent_t))

uint32_t
advfs5_dirent_len(uint32_t name_len)
{
	return (ENTRY + name_len + 7) & ~7U;
}

static const advfs5_dirent_t *
entry_at(const void *blk, uint32_t off)
{
	return (const advfs5_dirent_t *)((const uint8_t *)blk + off);
}

/* Is this the name "." (1) or ".." (2)? */
static uint32_t
dots(const advfs5_dirent_t *e)
{
	const uint8_t *name = (const uint8_t *)(e + 1);

	if (!e->file || name[0] != '.')
		return 0;
	if (e->name_len == 1)
		return 1;
	return e->name_len == 2 && name[1] == '.' ? 2 : 0;
}

static enum advfs5_folder_state
entry_check(const advfs5_dirent_t *e)
{
	const uint8_t *name = (const uint8_t *)(e + 1);
	uint32_t i, want;

	if (!e->file)
		return e->name_len || e->type ? ADVFS5_FOLDER_FREE :
		    ADVFS5_FOLDER_OK;
	want = advfs5_dirent_len(e->name_len);
	if (e->name_len == 0 || want > ADVFS_R16(e->len))
		return ADVFS5_FOLDER_NAME;
	for (i = e->name_len; i < want - ENTRY; i++)
		if (name[i])
			return ADVFS5_FOLDER_NAME;
	for (i = 0; i < e->name_len; i++)
		if (name[i] == 0 || name[i] == '/')
			return ADVFS5_FOLDER_NAME;
	switch (e->type) {
	case ADVFS5_FT_FIFO:
	case ADVFS5_FT_CHR:
	case ADVFS5_FT_DIR:
	case ADVFS5_FT_BLK:
	case ADVFS5_FT_REG:
	case ADVFS5_FT_LNK:
	case ADVFS5_FT_SOCK:
		return ADVFS5_FOLDER_OK;
	}
	return ADVFS5_FOLDER_TYPE;
}

enum advfs5_folder_state
advfs5_folder_check(const void *blk, uint32_t size, uint32_t *at)
{
	const advfs5_blk_t *h = blk;
	const advfs5_folder_t *f = (const advfs5_folder_t *)(h + 1);
	uint32_t off, len, largest = 0, n = 0;

	for (off = START; off < size; off += len, n++) {
		const advfs5_dirent_t *e = entry_at(blk, off);
		enum advfs5_folder_state state;
		uint64_t file;
		uint32_t want;

		*at = off;
		if (size - off < ENTRY)
			return ADVFS5_FOLDER_LEN;
		len = ADVFS_R16(e->len);
		if (len < ENTRY || len % 8 || len > size - off)
			return ADVFS5_FOLDER_LEN;
		state = entry_check(e);
		if (state != ADVFS5_FOLDER_OK)
			return state;
		/* The first two of a folder, and nowhere else */
		want = h->pos == 0 && n < 2 ? n + 1 : 0;
		if (dots(e) != want || (want && e->type != ADVFS5_FT_DIR) ||
		    (want == 1 && (e->file != h->file ||
		    e->reuse != h->reuse)))
			return ADVFS5_FOLDER_DOTS;
		/* The root folder has no other name, and the files of the
		 * filesystem itself have none */
		file = ADVFS_R64(e->file);
		if (file && file < ADVFS5_FILE_FIRST &&
		    !(want && file == ADVFS5_FILE_ROOT))
			return ADVFS5_FOLDER_FILE;
		if (!e->file && len > largest)
			largest = len;
	}
	*at = 0;
	if (h->pos == 0 && n < 2)
		return ADVFS5_FOLDER_DOTS;
	return ADVFS_R16(f->largest) == largest ? ADVFS5_FOLDER_OK :
	    ADVFS5_FOLDER_LARGEST;
}

const advfs5_dirent_t *
advfs5_dirent_next(const void *blk, uint32_t size, const advfs5_dirent_t *prev)
{
	uint32_t off = START;

	if (prev)
		off = (uint32_t)((const uint8_t *)prev - (const uint8_t *)blk) +
		    ADVFS_R16(prev->len);
	/* All was checked, but the memory can have changed */
	if (off < size && (size - off < ENTRY ||
	    ADVFS_R16(entry_at(blk, off)->len) < ENTRY ||
	    ADVFS_R16(entry_at(blk, off)->len) > size - off))
		return NULL;
	return off < size ? entry_at(blk, off) : NULL;
}

/* Returns the place after it */
static uint32_t
put_dots(uint8_t *blk, uint32_t off, uint8_t n, uint64_t file, uint32_t reuse)
{
	advfs5_dirent_t *e = (advfs5_dirent_t *)(blk + off);
	uint32_t len = advfs5_dirent_len(n);

	e->file = ADVFS_W64(file);
	e->reuse = ADVFS_W32(reuse);
	e->len = ADVFS_W16((uint16_t)len);
	e->name_len = n;
	e->type = ADVFS5_FT_DIR;
	memset(e + 1, 0, len - ENTRY);
	memset(e + 1, '.', n);
	return off + len;
}

void
advfs5_folder_init(void *blk, uint32_t size, uint64_t parent,
    uint32_t parent_reuse)
{
	const advfs5_blk_t *h = blk;
	advfs5_folder_t *f = (advfs5_folder_t *)((uint8_t *)blk + sizeof(*h));
	advfs5_dirent_t *e;
	uint32_t off = START;

	if (parent) {
		off = put_dots(blk, off, 1, ADVFS_R64(h->file),
		    ADVFS_R32(h->reuse));
		off = put_dots(blk, off, 2, parent, parent_reuse);
	}
	memset((uint8_t *)blk + off, 0, size - off);
	e = (advfs5_dirent_t *)((uint8_t *)blk + off);
	e->len = ADVFS_W16((uint16_t)(size - off));
	memset(f, 0, sizeof(*f));
	f->largest = e->len;
}

/* ------------------------------------------------------------------ */
/* Changes                                                            */
/* ------------------------------------------------------------------ */

static void
set_largest(void *blk, uint32_t size)
{
	advfs5_folder_t *f = (advfs5_folder_t *)((uint8_t *)blk +
	    sizeof(advfs5_blk_t));
	const advfs5_dirent_t *e = NULL;
	uint16_t largest = 0;

	while ((e = advfs5_dirent_next(blk, size, e)) != NULL)
		if (!e->file && ADVFS_R16(e->len) > largest)
			largest = ADVFS_R16(e->len);
	f->largest = ADVFS_W16(largest);
}

advfs5_dirent_t *
advfs5_folder_find(void *blk, uint32_t size, const void *name,
    uint32_t name_len)
{
	const advfs5_dirent_t *e = NULL;

	while ((e = advfs5_dirent_next(blk, size, e)) != NULL)
		if (e->file && e->name_len == name_len &&
		    memcmp(e + 1, name, name_len) == 0)
			return (advfs5_dirent_t *)((uint8_t *)blk +
			    ((const uint8_t *)e - (const uint8_t *)blk));
	return NULL;
}

void
advfs5_folder_replace(advfs5_dirent_t *e, uint64_t file, uint32_t reuse,
    uint32_t type)
{
	e->file = ADVFS_W64(file);
	e->reuse = ADVFS_W32(reuse);
	e->type = (uint8_t)type;
}

advfs5_dirent_t *
advfs5_folder_add(void *blk, uint32_t size, const void *name,
    uint32_t name_len, uint64_t file, uint32_t reuse, uint32_t type)
{
	uint32_t need = advfs5_dirent_len(name_len), off = START, len;
	advfs5_dirent_t *e, *rest;

	for (;; off += len) {
		if (off >= size)
			return NULL;
		e = (advfs5_dirent_t *)((uint8_t *)blk + off);
		len = ADVFS_R16(e->len);
		if (!e->file && len >= need)
			break;
	}
	/* What is too short for an entry stays with this one */
	if (len - need >= ENTRY) {
		rest = (advfs5_dirent_t *)((uint8_t *)e + need);
		memset(rest, 0, sizeof(*rest));
		rest->len = ADVFS_W16((uint16_t)(len - need));
		e->len = ADVFS_W16((uint16_t)need);
	} else {
		need = len;
	}
	e->name_len = (uint8_t)name_len;
	advfs5_folder_replace(e, file, reuse, type);
	memset(e + 1, 0, need - ENTRY);
	memcpy(e + 1, name, name_len);
	set_largest(blk, size);
	return e;
}

void
advfs5_folder_remove(void *blk, uint32_t size, advfs5_dirent_t *e)
{
	uint32_t off = START, at = (uint32_t)((uint8_t *)e - (uint8_t *)blk);
	uint32_t end = at + ADVFS_R16(e->len), start = at;
	const advfs5_dirent_t *p;

	/* Is the one before it free? */
	for (; off < at; off += ADVFS_R16(p->len)) {
		p = entry_at(blk, off);
		if (!p->file && off + ADVFS_R16(p->len) == at)
			start = off;
	}
	if (end < size) {
		p = entry_at(blk, end);
		if (!p->file)
			end += ADVFS_R16(p->len);
	}
	memset((uint8_t *)blk + start, 0, end - start);
	e = (advfs5_dirent_t *)((uint8_t *)blk + start);
	e->len = ADVFS_W16((uint16_t)(end - start));
	set_largest(blk, size);
}

bool
advfs5_folder_empty(const void *blk, uint32_t size)
{
	const advfs5_dirent_t *e = NULL;
	uint32_t left = size - START;

	while ((e = advfs5_dirent_next(blk, size, e)) != NULL) {
		if (e->file && !dots(e))
			return false;
		left -= ADVFS_R16(e->len);
	}
	/* Nobody knows what is behind a wrong entry */
	return left == 0;
}

const char *
advfs5_folder_strstate(enum advfs5_folder_state state)
{
	static const char *const text[ADVFS5_FOLDER_STATES] = {
		[ADVFS5_FOLDER_OK] = "ok",
		[ADVFS5_FOLDER_LEN] = "an entry has a wrong length",
		[ADVFS5_FOLDER_FREE] = "a free entry has a name or a type",
		[ADVFS5_FOLDER_NAME] = "impossible name",
		[ADVFS5_FOLDER_TYPE] = "unknown type of file",
		[ADVFS5_FOLDER_DOTS] = "\".\" or \"..\" is wrong, or in the wrong place",
		[ADVFS5_FOLDER_FILE] = "a file that cannot have a name",
		[ADVFS5_FOLDER_LARGEST] = "wrong size of the largest free entry",
	};

	return (unsigned int)state < ADVFS5_FOLDER_STATES ? text[state] :
	    "unknown";
}
