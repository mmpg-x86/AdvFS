/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_file.c -- filesets, files and folders of version 5, to read
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs5_crc.h"
#include "advfs5_folder.h"

#include "advfs5_file.h"

static int
no_memory(advfs5_view_t *fs)
{
	snprintf(fs->why, sizeof(fs->why), "not enough memory");
	return ADVFS_E_NOMEM;
}

/* A volume that is not given is no answer to whether something exists */
static int
not_given(int rc)
{
	return rc == ADVFS_E_NOENT ? ADVFS_E_IO : rc;
}

static int
newer(advfs5_view_t *fs, const char *what, uint64_t num)
{
	snprintf(fs->why, sizeof(fs->why), "%s %" PRIu64 " has something that "
	    "is not known here", what, num);
	return ADVFS_E_BAD_VERSION;
}

/* ------------------------------------------------------------------ */
/* Filesets                                                           */
/* ------------------------------------------------------------------ */

/* The map of the directory of filesets */
static int
sets_map(advfs5_view_t *fs, advfs5_map_t *map)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FILESETS),
	};
	enum advfs5_cell_state state;
	advfs5_cell_t c;
	uint32_t type;
	uint8_t *buf;
	size_t i;
	int rc;

	memset(map, 0, sizeof(*map));
	if (fs->vol[1] == NULL) {
		snprintf(fs->why, sizeof(fs->why), "volume 1 is missing");
		return ADVFS_E_IO;
	}
	buf = malloc(fs->blk_size);
	if (buf == NULL)
		return no_memory(fs);
	/* It is a fixed cell, so the copy of its block can help */
	rc = advfs5_fs_fixed(fs, 1, buf);
	memcpy(&c, buf + sizeof(advfs5_blk_t) + ADVFS5_FIXED_FILESETS *
	    sizeof(c), sizeof(c));
	free(buf);
	if (rc != ADVFS_E_OK)
		return not_given(rc);
	state = advfs5_cell_check(&c, fs->blk_size, &owner, &type);
	if (state != ADVFS5_CELL_OK) {
		snprintf(fs->why, sizeof(fs->why), "directory of filesets: %s",
		    advfs5_cell_strstate(state));
		return ADVFS_E_CORRUPT;
	}
	rc = advfs5_fs_map(fs, &c, map);
	/* It has none, and callers go through all numbers */
	for (i = 0; rc == ADVFS_E_OK && i < map->n; i++) {
		if (map->x[i].vd != 0 && !map->x[i].unwritten)
			continue;
		snprintf(fs->why, sizeof(fs->why), "directory of filesets: it "
		    "has a hole");
		rc = ADVFS_E_CORRUPT;
	}
	if (rc != ADVFS_E_OK)
		advfs5_map_free(map);
	return not_given(rc);
}

/* The numbers that fit into a directory with so many blocks */
static uint64_t
numbers(const advfs5_view_t *fs, uint64_t blks)
{
	const uint32_t group = advfs5_group_blks(fs->blk_size);
	const uint64_t maps = blks / group + (blks % group != 0);

	return (blks - maps) * advfs5_per_blk(fs->blk_size,
	    sizeof(advfs5_filenum_t));
}

/* Entry num of a directory.  A cell of 0 if there is none. */
static int
get_entry(advfs5_view_t *fs, const advfs5_map_t *map, uint64_t file,
    uint32_t reuse, uint64_t num, advfs5_filenum_t *e)
{
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FILES, .file = file, .reuse = reuse,
	};
	uint32_t n;
	uint8_t *buf;
	int rc;

	memset(e, 0, sizeof(*e));
	if (num >= numbers(fs, map->end))
		return ADVFS_E_OK;
	owner.pos = advfs5_filenum_blk(fs->blk_size, num, &n);
	buf = malloc(fs->blk_size);
	if (buf == NULL)
		return no_memory(fs);
	rc = advfs5_fs_block(fs, map, &owner, buf);
	if (rc == ADVFS_E_OK)
		memcpy(e, buf + sizeof(advfs5_blk_t) + n * sizeof(*e),
		    sizeof(*e));
	free(buf);
	return not_given(rc);
}

int
advfs5_set_entries(advfs5_view_t *fs, const advfs5_set_t *set, uint64_t num,
    uint32_t n, advfs5_filenum_t *e)
{
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FILES,
		.file = ADVFS5_DIRECTORY_FILE(set->num), .reuse = set->reuse,
	};
	const uint64_t end = numbers(fs, set->files.end);
	uint64_t pos, have = 0;		/* block 0 is a map */
	uint32_t i, at;
	uint8_t *buf;
	int rc = ADVFS_E_OK, err = ADVFS_E_OK;

	memset(e, 0, n * sizeof(*e));
	buf = malloc(fs->blk_size);
	if (buf == NULL)
		return no_memory(fs);
	for (i = 0; i < n && num + i < end; i++) {
		pos = advfs5_filenum_blk(fs->blk_size, num + i, &at);
		if (pos != have) {
			owner.pos = have = pos;
			rc = advfs5_fs_block(fs, &set->files, &owner, buf);
			if (rc != ADVFS_E_OK)
				err = not_given(rc);
		}
		if (rc == ADVFS_E_OK)
			memcpy(&e[i], buf + sizeof(advfs5_blk_t) +
			    at * sizeof(*e), sizeof(*e));
	}
	free(buf);
	return err;
}

/* Open the fileset with this entry of the directory */
static int
load_set(advfs5_view_t *fs, uint64_t num, const advfs5_filenum_t *e,
    advfs5_set_t *set)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_DIRECTORY_FILE(num),
		.reuse = ADVFS_R32(e->reuse),
	};
	const advfs5_fileset_t *rec;
	advfs5_cell_t c;
	int rc;

	set->num = num;
	set->reuse = owner.reuse;
	rc = advfs5_fs_cell(fs, ADVFS_R64(e->cell), &owner, &c);
	if (rc != ADVFS_E_OK)
		return not_given(rc);
	rec = advfs5_cellrec_find(&c, ADVFS5_CR_FILESET);
	if (rec == NULL || advfs5_cell_access(&c) == ADVFS5_REFUSE)
		return newer(fs, "fileset", num);
	set->rec = *rec;
	rc = advfs5_fs_map(fs, &c, &set->files);
	if (rc != ADVFS_E_OK)
		advfs5_map_free(&set->files);
	set->nfile = numbers(fs, set->files.end);
	return not_given(rc);
}

int
advfs5_set_open(advfs5_view_t *fs, uint64_t num, advfs5_set_t *set)
{
	advfs5_filenum_t e;
	advfs5_map_t map;
	int rc;

	memset(set, 0, sizeof(*set));
	rc = sets_map(fs, &map);
	if (rc != ADVFS_E_OK)
		return rc;
	rc = get_entry(fs, &map, ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FILESETS),
	    0, num, &e);
	advfs5_map_free(&map);
	if (rc != ADVFS_E_OK)
		return rc;
	if (e.cell == 0) {
		snprintf(fs->why, sizeof(fs->why), "there is no fileset %"
		    PRIu64, num);
		return ADVFS_E_NOENT;
	}
	return load_set(fs, num, &e, set);
}

void
advfs5_set_close(advfs5_set_t *set)
{
	advfs5_map_free(&set->files);
}

int
advfs5_sets_open(advfs5_view_t *fs, advfs5_sets_t *sets)
{
	int rc;

	memset(sets, 0, sizeof(*sets));
	rc = sets_map(fs, &sets->map);
	if (rc != ADVFS_E_OK)
		return rc;
	sets->num = 1;
	sets->buf = malloc(fs->blk_size);
	if (sets->buf != NULL)
		return ADVFS_E_OK;
	advfs5_sets_close(sets);
	return no_memory(fs);
}

void
advfs5_sets_close(advfs5_sets_t *sets)
{
	advfs5_map_free(&sets->map);
	free(sets->buf);
	memset(sets, 0, sizeof(*sets));
}

int
advfs5_sets_next(advfs5_view_t *fs, advfs5_sets_t *sets, advfs5_set_t *set)
{
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FILES,
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FILESETS),
	};
	const advfs5_filenum_t *e;
	struct advfs5_extent x;
	uint64_t num;
	uint32_t n;
	int rc;

	memset(set, 0, sizeof(*set));
	while (sets->num < numbers(fs, sets->map.end)) {
		num = sets->num++;
		owner.pos = advfs5_filenum_blk(fs->blk_size, num, &n);
		/* The first block is a map, so 0 is none of these */
		if (owner.pos != sets->pos) {
			sets->pos = 0;
			rc = advfs5_fs_block(fs, &sets->map, &owner, sets->buf);
			if (rc != ADVFS_E_OK) {
				/* Go on behind it, or behind the piece */
				if (rc != ADVFS_E_NOENT || !advfs5_map_find(
				    &sets->map, owner.pos, &x)) {
					x.off = owner.pos;
					x.len = 1;
				}
				sets->num = numbers(fs, x.off + x.len);
				return not_given(rc);
			}
			sets->pos = owner.pos;
		}
		e = (const void *)(sets->buf + sizeof(advfs5_blk_t));
		if (e[n].cell != 0)
			return load_set(fs, num, &e[n], set);
	}
	return ADVFS_E_NOENT;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

/* Add a cell.  False if there is no memory. */
static bool
add_cell(advfs5_fh_t *f, const advfs5_cell_t *c, uint64_t addr)
{
	advfs5_cell_t *cell;
	uint64_t *addrs;

	/* When the number is a power of 2 */
	if ((f->ncell & (f->ncell - 1U)) == 0) {
		cell = realloc(f->cell, (f->ncell * 2U + 1U) * sizeof(*cell));
		if (cell == NULL)
			return false;
		f->cell = cell;
		addrs = realloc(f->addr, (f->ncell * 2U + 1U) *
		    sizeof(*addrs));
		if (addrs == NULL)
			return false;
		f->addr = addrs;
	}
	f->cell[f->ncell] = *c;
	f->addr[f->ncell++] = addr;
	return true;
}

static int
load_chain(advfs5_view_t *fs, advfs5_fh_t *f, struct advfs5_cell_owner *owner)
{
	advfs5_cell_t c = f->cell[0];
	uint64_t addr;

	/* The place has 16 bits, so a loop ends at the latest there */
	while (c.next != 0) {
		addr = ADVFS_R64(c.next);
		owner->place++;
		if (advfs5_fs_cell(fs, addr, owner, &c) != ADVFS_E_OK) {
			f->cells_cut = true;
			/* The reason why the map is cut is told first */
			if (!f->map_cut)
				memcpy(f->why, fs->why, sizeof(f->why));
			return ADVFS_E_OK;
		}
		if (advfs5_cell_access(&c) == ADVFS5_REFUSE)
			return newer(fs, "file", f->num);
		if (!add_cell(f, &c, addr))
			return no_memory(fs);
		if (f->map.n == 0 && !f->map_cut &&
		    advfs5_cellrec_find(&c, ADVFS5_CR_DATA) != NULL)
			f->tiny = true;
	}
	return ADVFS_E_OK;
}

int
advfs5_file_open(advfs5_view_t *fs, const advfs5_set_t *set, uint64_t num,
    advfs5_fh_t *f)
{
	advfs5_filenum_t e;
	int rc;

	memset(f, 0, sizeof(*f));
	rc = get_entry(fs, &set->files, ADVFS5_DIRECTORY_FILE(set->num),
	    set->reuse, num, &e);
	if (rc != ADVFS_E_OK)
		return rc;
	if (e.cell == 0) {
		snprintf(fs->why, sizeof(fs->why), "there is no file %" PRIu64,
		    num);
		return ADVFS_E_NOENT;
	}
	return advfs5_file_open_at(fs, set, num, ADVFS_R32(e.reuse),
	    ADVFS_R64(e.cell), f);
}

int
advfs5_file_open_at(advfs5_view_t *fs, const advfs5_set_t *set, uint64_t num,
    uint32_t reuse, uint64_t addr, advfs5_fh_t *f)
{
	struct advfs5_cell_owner owner = {
		.fileset = set->num, .file = num, .reuse = reuse,
	};
	const advfs5_file_t *rec;
	advfs5_cell_t c;
	int rc;

	memset(f, 0, sizeof(*f));
	f->num = num;
	f->reuse = reuse;
	rc = advfs5_fs_cell(fs, addr, &owner, &c);
	if (rc != ADVFS_E_OK)
		return not_given(rc);
	rec = advfs5_cellrec_find(&c, ADVFS5_CR_FILE);
	if (rec == NULL || advfs5_cell_access(&c) == ADVFS5_REFUSE)
		return newer(fs, "file", num);
	f->rec = *rec;
	f->tiny = advfs5_cellrec_find(&c, ADVFS5_CR_DATA) != NULL;
	if (!add_cell(f, &c, addr)) {
		advfs5_file_close(f);
		return no_memory(fs);
	}
	if (advfs5_fs_map(fs, &c, &f->map) != ADVFS_E_OK) {
		f->map_cut = true;
		memcpy(f->why, fs->why, sizeof(f->why));
	}
	rc = load_chain(fs, f, &owner);
	if (rc != ADVFS_E_OK)
		advfs5_file_close(f);
	return rc;
}

void
advfs5_file_close(advfs5_fh_t *f)
{
	free(f->cell);
	free(f->addr);
	advfs5_map_free(&f->map);
	memset(f, 0, sizeof(*f));
}

uint32_t
advfs5_file_type(const advfs5_fh_t *f)
{
	return ADVFS_R16(f->rec.mode) >> ADVFS5_FT_SHIFT;
}

/* The contents in the cells.  They have to fill it from 0 to the size. */
static int
read_tiny(advfs5_view_t *fs, const advfs5_fh_t *f, uint8_t *buf)
{
	const uint64_t size = ADVFS_R64(f->rec.size);
	const advfs5_cellrec_t *r;
	const advfs5_part_t *part;
	uint32_t i, len;
	uint64_t at = 0;

	for (i = 0; i < f->ncell; i++) {
		r = NULL;
		while ((r = advfs5_cellrec_next(&f->cell[i], r)) != NULL) {
			if (ADVFS_R16(r->type) != ADVFS5_CR_DATA ||
			    r->version != ADVFS5_CR_VERSION)
				continue;
			part = (const void *)(r + 1);
			len = ADVFS_R16(r->len) - (uint32_t)(sizeof(*r) +
			    sizeof(*part));
			if (ADVFS_R32(part->off) != at || len > size - at ||
			    len > fs->blk_size - at)
				goto damaged;
			memcpy(buf + at, part + 1, len);
			at += len;
		}
	}
	if (at == size)
		return ADVFS_E_OK;
damaged:
	snprintf(fs->why, sizeof(fs->why), "a part of its contents is missing");
	return ADVFS_E_CORRUPT;
}

int
advfs5_file_read(advfs5_view_t *fs, const advfs5_fh_t *f, uint64_t blk,
    void *buf)
{
	const uint64_t size = ADVFS_R64(f->rec.size);
	const uint32_t last = (uint32_t)(size % fs->blk_size);
	struct advfs5_extent x;
	int rc = ADVFS_E_OK;

	memset(buf, 0, fs->blk_size);
	if (blk >= size / fs->blk_size + (last != 0))
		return ADVFS_E_OK;
	if (f->tiny)
		return blk == 0 ? read_tiny(fs, f, buf) : ADVFS_E_OK;
	if (!advfs5_map_find(&f->map, blk, &x)) {
		/* Without a map the contents can be in a cell that was not
		 * read */
		if (!f->map_cut && !(f->cells_cut && f->map.n == 0))
			return ADVFS_E_OK;
		memcpy(fs->why, f->why, sizeof(fs->why));
		return ADVFS_E_CORRUPT;
	}
	if (x.vd != 0 && !x.unwritten)
		rc = advfs5_fs_raw(fs, x.vd, x.blk + blk - x.off, buf);
	if (rc != ADVFS_E_OK)
		memset(buf, 0, fs->blk_size);
	else if (blk == size / fs->blk_size)
		memset((uint8_t *)buf + last, 0, fs->blk_size - last);
	return rc;
}

/* ------------------------------------------------------------------ */
/* Folders                                                            */
/* ------------------------------------------------------------------ */

int
advfs5_folder_walk(advfs5_view_t *fs, const advfs5_set_t *set,
    const advfs5_fh_t *folder, int (*fn)(const advfs5_name_t *, void *),
    void *arg, uint64_t *nbad)
{
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_FOLDER, .fileset = set->num,
		.file = folder->num, .reuse = folder->reuse,
	};
	enum advfs5_folder_state state;
	const advfs5_dirent_t *e;
	struct advfs5_extent x;
	advfs5_name_t n;
	uint8_t *buf;
	uint32_t at;
	int rc = ADVFS_E_OK;

	buf = malloc(fs->blk_size);
	if (buf == NULL)
		return no_memory(fs);
	/* Blocks can be missing at the end without another sign */
	if (folder->map_cut || folder->map.end == 0 ||
	    ADVFS_R64(folder->rec.size) != folder->map.end * fs->blk_size)
		(*nbad)++;
	while (rc == ADVFS_E_OK && owner.pos < folder->map.end) {
		if (!advfs5_map_find(&folder->map, owner.pos, &x) ||
		    x.vd == 0 || x.unwritten || fs->vol[x.vd] == NULL) {
			/* None of this can be read, and it can be huge */
			(*nbad)++;
			owner.pos = x.off + x.len;
			continue;
		}
		if (advfs5_fs_block(fs, &folder->map, &owner, buf) !=
		    ADVFS_E_OK) {
			(*nbad)++;
			owner.pos++;
			continue;
		}
		state = advfs5_folder_check(buf, fs->blk_size, &at);
		owner.pos++;
		if (state != ADVFS5_FOLDER_OK)
			(*nbad)++;
		/* That does not matter for the names */
		if (state != ADVFS5_FOLDER_OK && state != ADVFS5_FOLDER_LARGEST)
			continue;
		e = NULL;
		while (rc == ADVFS_E_OK &&
		    (e = advfs5_dirent_next(buf, fs->blk_size, e)) != NULL) {
			if (e->file == 0)
				continue;
			n.name = (const uint8_t *)(e + 1);
			n.len = e->name_len;
			n.num = ADVFS_R64(e->file);
			n.reuse = ADVFS_R32(e->reuse);
			n.type = e->type;
			rc = fn(&n, arg);
		}
	}
	free(buf);
	return rc;
}

struct lookup {
	const char	*name;
	size_t		 len;
	uint64_t	 num;
	uint32_t	 reuse;
};

static int
lookup_name(const advfs5_name_t *n, void *arg)
{
	struct lookup *l = arg;

	if (n->len != l->len || memcmp(n->name, l->name, l->len) != 0)
		return ADVFS_E_OK;
	l->num = n->num;
	l->reuse = n->reuse;
	return ADVFS_E_WALK_STOP;
}

int
advfs5_path_find(advfs5_view_t *fs, const advfs5_set_t *set, const char *path,
    uint64_t *num)
{
	struct lookup l;
	advfs5_fh_t f;
	uint64_t nbad;
	char *end;
	int rc;

	if (path[0] == '#') {
		errno = 0;
		*num = strtoull(path + 1, &end, 10);
		if (path[1] < '0' || path[1] > '9' || *end != '\0' ||
		    errno != 0) {
			snprintf(fs->why, sizeof(fs->why), "this is not a "
			    "number of a file");
			return ADVFS_E_NOENT;
		}
		return ADVFS_E_OK;
	}
	*num = ADVFS5_FILE_ROOT;
	for (l.name = path, l.reuse = 0; ; l.name += l.len) {
		rc = advfs5_file_open(fs, set, *num, &f);
		if (rc == ADVFS_E_NOENT || (rc == ADVFS_E_OK && l.reuse != 0 &&
		    f.reuse != l.reuse)) {
			advfs5_file_close(&f);
			snprintf(fs->why, sizeof(fs->why), "the name leads to "
			    "file %" PRIu64 ", which does not exist any more",
			    *num);
			return ADVFS_E_CORRUPT;
		}
		if (rc != ADVFS_E_OK)
			return rc;
		l.name += strspn(l.name, "/");
		l.len = strcspn(l.name, "/");
		if (l.len == 0) {
			advfs5_file_close(&f);
			return ADVFS_E_OK;
		}
		if (advfs5_file_type(&f) != ADVFS5_FT_DIR) {
			advfs5_file_close(&f);
			snprintf(fs->why, sizeof(fs->why), "a part of the "
			    "path is not a folder");
			return ADVFS_E_NOENT;
		}
		nbad = 0;
		rc = advfs5_folder_walk(fs, set, &f, lookup_name, &l, &nbad);
		advfs5_file_close(&f);
		if (rc == ADVFS_E_OK && nbad == 0) {
			snprintf(fs->why, sizeof(fs->why), "not found");
			return ADVFS_E_NOENT;
		}
		if (rc == ADVFS_E_OK) {
			snprintf(fs->why, sizeof(fs->why), "not found, but the "
			    "folder is damaged");
			return ADVFS_E_CORRUPT;
		}
		if (rc != ADVFS_E_WALK_STOP)
			return rc;
		*num = l.num;
	}
}

/* ------------------------------------------------------------------ */
/* Attributes                                                         */
/* ------------------------------------------------------------------ */

/* The one that is read, and whose value can go on in the next cells */
struct attr {
	advfs5_xattr_t	 x;
	uint8_t		 name[UINT8_MAX + 1];
	uint8_t		*value;		/* room for the largest one */
	uint8_t		*list;		/* of its blocks, the same */
	uint32_t	 got, crc;
	bool		 open;
};

#define VALUE_ROOM(fs)	(ADVFS5_ATTR_MAX_VALUE + (size_t)(fs)->blk_size)

/* Read the value from the blocks in the list.  NULL or what is wrong. */
static const char *
attr_blocks(advfs5_view_t *fs, struct attr *a)
{
	const advfs5_extent_t *e = (const void *)a->list;
	const uint32_t n = a->got / (uint32_t)sizeof(*e) - 1U;
	uint64_t at = 0, k;
	struct advfs5_extent x;
	uint32_t i;

	for (i = 0; i < n; i++) {
		if (!advfs5_extent_get(&e[i], ADVFS_R64(e[i + 1U].off),
		    fs->blk_size, &x) || x.vd == 0 || x.unwritten ||
		    x.off != at)
			return "has a wrong list of its blocks";
		for (k = 0; k < x.len; k++, at++) {
			if (at * fs->blk_size >= a->x.value_len)
				return "has too many blocks";
			if (advfs5_fs_raw(fs, x.vd, x.blk + k, a->value + at *
			    fs->blk_size) != ADVFS_E_OK)
				return "cannot be read";
		}
	}
	return at * fs->blk_size < a->x.value_len ?
	    "has not all of its blocks" : NULL;
}

/* It has all that there is */
static int
attr_done(struct attr *a, const char *why,
    int (*fn)(const advfs5_xattr_t *, void *), void *arg)
{
	a->open = false;
	if (why == NULL && advfs5_crc32c(a->value, a->x.value_len) != a->crc)
		why = "has a wrong checksum";
	a->x.why = why;
	a->x.value = why == NULL ? a->value : NULL;
	return fn(&a->x, arg);
}

/* More bytes of the value, or of the list */
static int
attr_more(advfs5_view_t *fs, struct attr *a, const uint8_t *p, uint32_t len,
    int (*fn)(const advfs5_xattr_t *, void *), void *arg)
{
	const advfs5_extent_t *e;

	if (len > ADVFS5_ATTR_MAX_VALUE - a->got)
		return attr_done(a, "is too long", fn, arg);
	memcpy((a->x.blks ? a->list : a->value) + a->got, p, len);
	a->got += len;
	if (!a->x.blks) {
		if (a->got < a->x.value_len)
			return ADVFS_E_OK;
		return attr_done(a, a->got == a->x.value_len ? NULL :
		    "has a wrong length", fn, arg);
	}
	if (a->got % sizeof(*e) != 0 || a->got < 2U * sizeof(*e))
		return ADVFS_E_OK;
	e = (const void *)(a->list + a->got - sizeof(*e));
	return e->at != 0 ? ADVFS_E_OK :
	    attr_done(a, attr_blocks(fs, a), fn, arg);
}

/* The next record of an attribute, or of its rest */
static int
attr_rec(advfs5_view_t *fs, struct attr *a, const advfs5_cellrec_t *r,
    int (*fn)(const advfs5_xattr_t *, void *), void *arg)
{
	const uint32_t len = ADVFS_R16(r->len) - (uint32_t)sizeof(*r);
	const advfs5_part_t *part = (const void *)(r + 1);
	const advfs5_attr_t *h = (const void *)(r + 1);
	uint32_t name;
	int rc = ADVFS_E_OK;

	if (ADVFS_R16(r->type) == ADVFS5_CR_ATTR_MORE) {
		if (!a->open)
			return ADVFS_E_OK;
		if (ADVFS_R32(part->off) != a->got)
			return attr_done(a, "has a part at a wrong place", fn,
			    arg);
		return attr_more(fs, a, (const uint8_t *)(part + 1), len -
		    (uint32_t)sizeof(*part), fn, arg);
	}
	if (a->open)
		rc = attr_done(a, "is not complete", fn, arg);
	if (rc != ADVFS_E_OK)
		return rc;
	memset(&a->x, 0, sizeof(a->x));
	memcpy(a->name, h + 1, h->name_len);
	a->x.name = a->name;
	a->x.name_len = h->name_len;
	a->x.space = h->space;
	a->x.value_len = ADVFS_R32(h->value_len);
	a->x.blks = ADVFS_R16(h->flags) & ADVFS5_ATTR_BLKS;
	a->crc = ADVFS_R32(h->crc32c);
	a->got = 0;
	a->open = true;
	if (a->x.value_len > ADVFS5_ATTR_MAX_VALUE)
		return attr_done(a, "is too long", fn, arg);
	name = (h->name_len + 7U) & ~7U;
	return attr_more(fs, a, (const uint8_t *)(h + 1) + name, len -
	    (uint32_t)sizeof(*h) - name, fn, arg);
}

int
advfs5_file_attrs(advfs5_view_t *fs, const advfs5_fh_t *f,
    int (*fn)(const advfs5_xattr_t *, void *), void *arg)
{
	const advfs5_cellrec_t *r;
	struct attr *a = calloc(1, sizeof(*a));
	int rc = ADVFS_E_OK;
	uint32_t i, type;

	if (a == NULL)
		return no_memory(fs);
	a->value = malloc(VALUE_ROOM(fs));
	a->list = malloc(VALUE_ROOM(fs));
	if (a->value == NULL || a->list == NULL)
		rc = no_memory(fs);
	for (i = 0; rc == ADVFS_E_OK && i < f->ncell; i++) {
		r = NULL;
		while (rc == ADVFS_E_OK &&
		    (r = advfs5_cellrec_next(&f->cell[i], r)) != NULL) {
			type = ADVFS_R16(r->type);
			if ((type == ADVFS5_CR_ATTR ||
			    type == ADVFS5_CR_ATTR_MORE) &&
			    r->version == ADVFS5_CR_VERSION)
				rc = attr_rec(fs, a, r, fn, arg);
		}
	}
	if (rc == ADVFS_E_OK && a->open)
		rc = attr_done(a, "is not complete", fn, arg);
	free(a->value);
	free(a->list);
	free(a);
	return rc;
}
