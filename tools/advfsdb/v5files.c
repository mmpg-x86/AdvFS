/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * v5files.c -- filesets, folders and files of version 5 in advfsdb
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs5_check.h"
#include "advfs5_file.h"
#include "advfs5_metadump.h"
#include "advfs_dom.h"

#include "advfsdb.h"

#define SHOWN(n)	(4U * (n) + 8U)		/* with all bytes escaped */

struct db5 {
	advfs5_view_t	 fs;
	advfs5_set_t	 set;
	int		 argc;
	char		**argv;
};

/* Images to send to others */
static int
cmd_metadump(const advfs5_dev_t *v, uint32_t nvol, int argc, char **argv)
{
	const bool plain = argc > 0 && strcmp(argv[0], "-n") == 0;
	const int first = plain ? 1 : 0;
	int rc;

	if (argc - first != (int)nvol) {
		(void)fail("give an image for each volume, in the same order");
		return EX_USE;
	}
	if (!names_free(&argv[first], nvol))
		return EX_BAD;
	rc = advfs5_metadump(v, nvol, &argv[first], !plain, stdout);
	if (rc != ADVFS_E_OK && rc != ADVFS_E_CORRUPT)
		return EX_BAD;
	printf(plain ? "Names, the contents of tiny files, extended "
	    "attributes and targets of links are in it.\n" : "Names are "
	    "scrambled, but their lengths, dots, sizes, times and owners are "
	    "as they were.\n");
	return rc == ADVFS_E_OK ? 0 : EX_BAD;
}

/* The bytes of a name up to the first zero */
static uint32_t
name_len(const uint8_t *name, uint32_t max)
{
	uint32_t n = 0;

	while (n < max && name[n] != 0)
		n++;
	return n;
}

/* ------------------------------------------------------------------ */
/* The filesystem                                                     */
/* ------------------------------------------------------------------ */

static int
cmd_verify(const advfs5_dev_t *v, uint32_t nvol)
{
	advfs5_check_res_t r;
	uint32_t i, nerr = 0;
	int rc;

	for (i = 0; i < nvol; i++) {
		if (v[i].hdrs.lost) {
			printf("[ERR]  %s: the header is damaged, and one of "
			    "its copies was used\n", v[i].path);
			nerr++;
		} else if (v[i].hdrs.conflict) {
			printf("[ERR]  %s: the header and its copies "
			    "contradict each other\n", v[i].path);
			nerr++;
		} else if (!advfs5_hdrs_same(&v[i].hdrs)) {
			printf("[OLD]  %s: the copies of the header are not "
			    "equal to it\n", v[i].path);
		}
	}
	rc = advfs5_check(v, nvol, stdout, &r);
	if (rc == ADVFS_E_NOENT)
		return fail("the log is on volume 1, which is not given");
	if (rc == ADVFS_E_OK)
		printf("%s%" PRIu64 " files, %" PRIu64 " folders, %" PRIu64
		    " other, %" PRIu64 " of %" PRIu64 " blocks in use, %"
		    PRIu64 " leaks\n", r.replay ? "The log was replayed in "
		    "memory.\n" : "", r.nfile, r.nfolder, r.nother, r.nused,
		    r.nblk, r.nleak);
	if (rc != ADVFS_E_OK || r.missing || r.newer) {
		printf("verify: INCOMPLETE, %s\n", rc == ADVFS_E_NOMEM ?
		    "not enough memory" : rc != ADVFS_E_OK ?
		    "not all could be read" : r.missing ?
		    "give all volumes with -V" :
		    "there is something that this program does not know");
		return EX_BAD;
	}
	if (nerr + r.nerr + r.nfix > 0) {
		printf("verify: FAILED (%" PRIu64 " error(s))\n", nerr +
		    r.nerr + r.nfix);
		return EX_BAD;
	}
	printf("verify: OK\n");
	return 0;
}

/* The pieces of a metadata file, and how many blocks they have */
static void
print_pieces(const char *what, const advfs5_map_t *map)
{
	uint64_t n = 0;
	size_t i;

	for (i = 0; i < map->n; i++)
		n += map->x[i].vd != 0 ? map->x[i].len : 0;
	printf("  %-12s %10" PRIu64 " blocks", what, n);
	for (i = 0; i < map->n && i < 6U; i++) {
		if (map->x[i].vd == 0)
			printf(", hole");
		else
			printf(", %" PRIu64 "-%" PRIu64, map->x[i].blk,
			    map->x[i].blk + map->x[i].len - 1U);
	}
	printf("%s\n", i < map->n ? ", ..." : "");
}

/* Free space as the bitmap has it.  False if it cannot be read. */
static bool
print_free(advfs5_view_t *fs, uint32_t vd, const advfs5_map_t *map)
{
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_BITMAP,
		.file = ADVFS5_FIXED_FILE(vd, ADVFS5_FIXED_BITMAP),
	};
	const uint64_t nblk = fs->vol[vd]->nblk;
	const uint32_t bits = advfs5_group_blks(fs->blk_size);
	uint64_t blk, nfree = 0, areas = 0, len = 0, longest = 0;
	uint8_t *buf = malloc(fs->blk_size), byte = 0;
	uint32_t k = 0;

	if (buf == NULL)
		return fail("out of memory") == 0;
	for (blk = 0; blk < nblk; blk++, k++) {
		if (blk % bits == 0) {
			owner.pos = blk / bits;
			if (advfs5_fs_block(fs, map, &owner, buf) !=
			    ADVFS_E_OK) {
				free(buf);
				return fail("bitmap of volume %" PRIu32 ": %s",
				    vd, fs->why) == 0;
			}
			k = 0;
		}
		if (k % 8U == 0)
			byte = buf[sizeof(advfs5_blk_t) + k / 8U];
		if (byte >> k % 8U & 1U) {
			len = 0;
			continue;
		}
		nfree++;
		if (len++ == 0)
			areas++;
		if (len > longest)
			longest = len;
	}
	free(buf);
	printf("  %-12s %10" PRIu64 " blocks in %" PRIu64 " areas, the "
	    "longest has %" PRIu64 "\n", "free", nfree, areas, longest);
	return true;
}

static const char *
vol_state(uint32_t state)
{
	switch (state) {
	case ADVFS5_VOL_IN_USE:		return "in use";
	case ADVFS5_VOL_ADDING:		return "being added";
	case ADVFS5_VOL_REMOVING:	return "being removed";
	default:			return "?";
	}
}

/* The table of volumes, which begins in this cell of volume 1 */
static bool
print_table(advfs5_view_t *fs, const advfs5_cell_t *first)
{
	struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FS),
	};
	advfs5_cell_t c = *first;
	const advfs5_vols_t *t;
	const advfs5_vol_t *v;
	const advfs5_fs_t *r;
	char nm[SHOWN(sizeof(r->name))];
	uint32_t i;

	r = advfs5_cellrec_find(&c, ADVFS5_CR_FS);
	if (r != NULL)
		printf("Filesystem \"%s\", %u volume(s)\n", advfs_name_str(
		    (const char *)r->name, name_len(r->name, sizeof(r->name)),
		    nm, sizeof(nm)), ADVFS_R16(r->nr_vols));
	for (;;) {
		t = advfs5_cellrec_find(&c, ADVFS5_CR_VOLS);
		v = t != NULL ? (const void *)(t + 1) : NULL;
		for (i = 0; t != NULL && i < ADVFS_R16(t->count); i++) {
			if (v[i].vd_index == 0)
				continue;
			printf("  volume %u: %s, member %" PRIu64 ", %" PRIu64
			    " blocks\n", ADVFS_R16(v[i].vd_index),
			    vol_state(ADVFS_R16(v[i].state)),
			    ADVFS_R64(v[i].member), ADVFS_R64(v[i].blk_cnt));
		}
		/* All volumes fit in fewer cells than there are volumes */
		if (c.next == 0 || ++owner.place > ADVFS5_MAX_VD)
			break;
		if (advfs5_fs_cell(fs, ADVFS_R64(c.next), &owner, &c) !=
		    ADVFS_E_OK)
			return fail("table of volumes: %s", fs->why) == 0;
	}
	return true;
}

/* One volume, with the block of its fixed cells */
static bool
print_volume(advfs5_view_t *fs, uint32_t vd, const advfs5_cell_t *c)
{
	static const char *const what[] = { "cell file", "bitmap", "summary" };
	struct advfs5_cell_owner owner = { 0, 0, 0, 0 };
	const advfs5_volume_t *r;
	enum advfs5_cell_state st;
	advfs5_map_t map;
	uint32_t i, type;
	bool ok = true;

	for (i = 0; i <= ADVFS5_FIXED_VOLUME; i++) {
		if (i > ADVFS5_FIXED_SUMMARY && i < ADVFS5_FIXED_VOLUME)
			continue;
		owner.file = ADVFS5_FIXED_FILE(vd, i);
		st = advfs5_cell_check(&c[i], fs->blk_size, &owner, &type);
		if (st != ADVFS5_CELL_OK) {
			ok = fail("fixed cell %" PRIu32 " of volume %" PRIu32
			    ": %s", i, vd, advfs5_cell_strstate(st)) == 0;
			continue;
		}
		if (i == ADVFS5_FIXED_VOLUME) {
			r = advfs5_cellrec_find(&c[i], ADVFS5_CR_VOLUME);
			if (r != NULL)
				printf("  %-12s %10" PRIu64 " blocks\n",
				    "held back", ADVFS_R64(r->reserve));
			continue;
		}
		if (advfs5_fs_map(fs, &c[i], &map) != ADVFS_E_OK)
			ok = fail("%s of volume %" PRIu32 ": %s", what[i], vd,
			    fs->why) == 0;
		print_pieces(what[i], &map);
		if (i == ADVFS5_FIXED_BITMAP && !print_free(fs, vd, &map))
			ok = false;
		advfs5_map_free(&map);
	}
	return ok;
}

static int
cmd_volumes(struct db5 *db)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_FS),
	};
	advfs5_view_t *fs = &db->fs;
	uint8_t *buf = malloc(fs->blk_size);
	const advfs5_cell_t *c;
	enum advfs5_cell_state st;
	uint32_t vd, type;
	bool ok = true;

	if (buf == NULL)
		return fail("out of memory");
	c = (const void *)(buf + sizeof(advfs5_blk_t));
	for (vd = 1; vd <= ADVFS5_MAX_VD; vd++) {
		if (fs->vol[vd] == NULL)
			continue;
		if (advfs5_fs_fixed(fs, vd, buf) != ADVFS_E_OK) {
			ok = fail("volume %" PRIu32 ": %s", vd, fs->why) == 0;
			continue;
		}
		if (vd == 1) {
			st = advfs5_cell_check(&c[ADVFS5_FIXED_FS],
			    fs->blk_size, &owner, &type);
			if (st != ADVFS5_CELL_OK)
				ok = fail("record of the filesystem: %s",
				    advfs5_cell_strstate(st)) == 0;
			else if (!print_table(fs, &c[ADVFS5_FIXED_FS]))
				ok = false;
		}
		printf("Volume %" PRIu32 ": %s, %" PRIu64 " blocks of %" PRIu32
		    " bytes\n", vd, fs->vol[vd]->path, fs->vol[vd]->nblk,
		    fs->blk_size);
		if (!print_volume(fs, vd, c))
			ok = false;
	}
	free(buf);
	return ok ? 0 : EX_BAD;
}

static void
print_limit(const char *what, uint64_t used, uint64_t soft, uint64_t hard)
{
	printf("  %-12s %" PRIu64, what, used);
	if (soft != 0)
		printf(", soft limit %" PRIu64, ADVFS_R64(soft));
	if (hard != 0)
		printf(", hard limit %" PRIu64, ADVFS_R64(hard));
	putchar('\n');
}

/* After advfs5_sets_next() */
static int
set_failed(const struct db5 *db)
{
	if (db->set.num == 0)
		return fail("directory of filesets: %s", db->fs.why);
	return fail("fileset %" PRIu64 ": %s", db->set.num, db->fs.why);
}

static int
cmd_fileset(struct db5 *db)
{
	char nm[SHOWN(sizeof(db->set.rec.name))];
	const advfs5_fileset_t *r = &db->set.rec;
	advfs5_sets_t sets;
	uint32_t flags;
	int rc, ret = 0;

	if (advfs5_sets_open(&db->fs, &sets) != ADVFS_E_OK)
		return fail("%s", db->fs.why);
	while ((rc = advfs5_sets_next(&db->fs, &sets, &db->set)) !=
	    ADVFS_E_NOENT) {
		if (rc != ADVFS_E_OK) {
			ret = set_failed(db);
			continue;
		}
		flags = ADVFS_R32(r->flags);
		printf("Fileset %" PRIu64 " \"%s\"\n", db->set.num,
		    advfs_name_str((const char *)r->name, name_len(r->name,
		    sizeof(r->name)), nm, sizeof(nm)));
		print_limit("files", ADVFS_R64(r->files), r->files_soft,
		    r->files_hard);
		print_limit("blocks", ADVFS_R64(r->blks), r->blks_soft,
		    r->blks_hard);
		printf("  %-12s %" PRIu64 "\n", "numbers", db->set.nfile);
		if (flags != 0)
			printf("  %-12s 0x%x%s%s%s%s\n", "flags", flags,
			    flags & ADVFS5_FSET_USRQUOTA ? " usrquota" : "",
			    flags & ADVFS5_FSET_GRPQUOTA ? " grpquota" : "",
			    flags & ADVFS5_FSET_PRJQUOTA ? " prjquota" : "",
			    flags & ADVFS5_FSET_READONLY ? " readonly" : "");
		advfs5_set_close(&db->set);
	}
	advfs5_sets_close(&sets);
	return ret;
}

/* Open the first fileset, or the one with this name */
static bool
open_named(struct db5 *db, const char *want)
{
	const uint8_t *name = db->set.rec.name;
	const size_t max = sizeof(db->set.rec.name);
	advfs5_sets_t sets;
	bool found = false;
	int rc;

	if (advfs5_sets_open(&db->fs, &sets) != ADVFS_E_OK) {
		(void)fail("%s", db->fs.why);
		return false;
	}
	while (!found && (rc = advfs5_sets_next(&db->fs, &sets, &db->set)) !=
	    ADVFS_E_NOENT) {
		if (rc != ADVFS_E_OK) {
			(void)set_failed(db);
			/* Another one is not the first */
			if (want == NULL)
				break;
			continue;
		}
		found = want == NULL || (name_len(name, max) ==
		    strlen(want) && memcmp(name, want, strlen(want)) == 0);
		if (!found)
			advfs5_set_close(&db->set);
	}
	if (!found && (want != NULL || rc == ADVFS_E_NOENT))
		(void)fail("there is no fileset%s%s", want != NULL ? " " : "",
		    want != NULL ? want : "");
	advfs5_sets_close(&sets);
	return found;
}

/* Open the fileset that the user wants, or the first one */
static bool
open_set(struct db5 *db, const char *want)
{
	uint64_t num;
	char *end;

	if (want == NULL || want[0] != '#')
		return open_named(db, want);
	errno = 0;
	num = strtoull(want + 1, &end, 10);
	if (want[1] < '1' || want[1] > '9' || *end != '\0' || errno != 0) {
		(void)fail("\"%s\" is not a number of a fileset", want);
		return false;
	}
	if (advfs5_set_open(&db->fs, num, &db->set) == ADVFS_E_OK)
		return true;
	advfs5_set_close(&db->set);
	(void)fail("fileset %" PRIu64 ": %s", num, db->fs.why);
	return false;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

static int
open_file(struct db5 *db, const char *name, advfs5_fh_t *f)
{
	uint64_t num;

	if (advfs5_path_find(&db->fs, &db->set, name, &num) != ADVFS_E_OK ||
	    advfs5_file_open(&db->fs, &db->set, num, f) != ADVFS_E_OK)
		return fail("%s: %s", name, db->fs.why);
	return 0;
}

/* Damage of the file that open_file() has found.  Returns the exit status. */
static int
report_cut(const advfs5_fh_t *f)
{
	return f->cells_cut || f->map_cut ? fail("not complete: %s", f->why) :
	    0;
}

static void
print_map(const advfs5_fh_t *f)
{
	const struct advfs5_extent *x;
	size_t i;

	if (f->tiny) {
		printf("Contents: in the cells\n");
		return;
	}
	printf("Extent map: %" PRIu64 " blocks, %zu pieces, %zu blocks of a "
	    "tree\n", f->map.end, f->map.n, f->map.ntree);
	for (i = 0; i < f->map.n; i++) {
		x = &f->map.x[i];
		printf("  blocks %" PRIu64 "-%" PRIu64 ": ", x->off,
		    x->off + x->len - 1U);
		if (x->vd == 0)
			printf("hole\n");
		else
			printf("volume %u blocks %" PRIu64 "-%" PRIu64 "%s\n",
			    x->vd, x->blk, x->blk + x->len - 1U, x->unwritten ?
			    ", unwritten" : "");
	}
}

static const char *
space_name(uint32_t space)
{
	switch (space) {
	case ADVFS5_ATTR_USER:		return "user.";
	case ADVFS5_ATTR_TRUSTED:	return "trusted.";
	case ADVFS5_ATTR_SECURITY:	return "security.";
	case ADVFS5_ATTR_ACL:		return "access list";
	case ADVFS5_ATTR_ACL_DEFAULT:	return "default access list";
	default:			return "?";
	}
}

static int
print_attr(const advfs5_xattr_t *x, void *arg)
{
	char nm[SHOWN(UINT8_MAX)];
	bool *ok = arg;
	uint32_t i;

	printf("  %s%s = ", space_name(x->space),
	    advfs_name_str((const char *)x->name, x->name_len, nm,
	    sizeof(nm)));
	if (x->why != NULL) {
		printf("[ERR]  it %s\n", x->why);
		*ok = false;
		return ADVFS_E_OK;
	}
	for (i = 0; i < x->value_len && x->value[i] >= 0x20 &&
	    x->value[i] < 0x7f; i++)
		;
	if (i == x->value_len) {
		printf("\"%.*s\"\n", (int)i, (const char *)x->value);
		return ADVFS_E_OK;
	}
	printf("0x");
	for (i = 0; i < x->value_len; i++)
		printf("%02x", x->value[i]);
	putchar('\n');
	return ADVFS_E_OK;
}

static void
print_rec(const advfs5_fh_t *f)
{
	const advfs5_file_t *r = &f->rec;
	const uint32_t mode = ADVFS_R16(r->mode), flags = ADVFS_R32(r->flags);

	printf("File %" PRIu64 ", reuse %u, %u cells, the first is 0x%" PRIx64
	    "\n", f->num, f->reuse, f->ncell, f->addr[0]);
	printf("Attributes: %s\n", type_name(mode));
	printf("  mode=0%o uid=%u gid=%u project=%u nlink=%u size=%" PRIu64
	    " blks=%" PRIu64 " parent=%" PRIu64 "\n", mode, ADVFS_R32(r->uid),
	    ADVFS_R32(r->gid), ADVFS_R32(r->project), ADVFS_R32(r->nlink),
	    ADVFS_R64(r->size), ADVFS_R64(r->blks), ADVFS_R64(r->parent));
	if (advfs5_file_type(f) == ADVFS5_FT_CHR ||
	    advfs5_file_type(f) == ADVFS5_FT_BLK)
		printf("  device=%u:%u\n", ADVFS_R32(r->major),
		    ADVFS_R32(r->minor));
	if (flags != 0)
		printf("  flags=0x%x%s%s%s%s%s%s%s\n", flags,
		    flags & ADVFS5_FL_APPEND ? " append" : "",
		    flags & ADVFS5_FL_IMMUTABLE ? " immutable" : "",
		    flags & ADVFS5_FL_SYNC ? " sync" : "",
		    flags & ADVFS5_FL_NOATIME ? " noatime" : "",
		    flags & ADVFS5_FL_DIRSYNC ? " dirsync" : "",
		    flags & ADVFS5_FL_PROJINHERIT ? " projinherit" : "",
		    flags & ADVFS5_FL_NODUMP ? " nodump" : "");
	print_time("atime", (int64_t)ADVFS_R64(r->atime),
	    (int32_t)ADVFS_R32(r->atime_ns));
	print_time("mtime", (int64_t)ADVFS_R64(r->mtime),
	    (int32_t)ADVFS_R32(r->mtime_ns));
	print_time("ctime", (int64_t)ADVFS_R64(r->ctime),
	    (int32_t)ADVFS_R32(r->ctime_ns));
	if (r->btime != 0 || r->btime_ns != 0)
		print_time("btime", (int64_t)ADVFS_R64(r->btime),
		    (int32_t)ADVFS_R32(r->btime_ns));
}

/* False if it is damaged */
static bool
print_index(struct db5 *db, const advfs5_fh_t *f)
{
	const advfs5_root_t *r = f->ncell == 0 ? NULL :
	    advfs5_cellrec_find(&f->cell[0], ADVFS5_CR_INDEX);
	advfs5_names_t ix;
	int rc;

	if (r == NULL)
		return true;
	rc = advfs5_fs_index(&db->fs, &f->cell[0], r, &ix);
	printf("Index: %" PRIu64 " names, %u levels, %zu blocks%s\n",
	    ADVFS_R64(r->count), r->height, ix.ntree,
	    r->state == ADVFS5_INDEX_GOOD ? "" : ", not kept up any more");
	advfs5_names_free(&ix);
	return rc == ADVFS_E_OK || fail("%s", db->fs.why) == 0;
}

static int
cmd_stat(struct db5 *db)
{
	const uint32_t bs = db->fs.blk_size;
	uint8_t *buf;
	char *nm;
	advfs5_fh_t f;
	uint64_t size;
	bool ok = true;

	if (open_file(db, db->argv[0], &f) != 0)
		return EX_BAD;
	print_rec(&f);
	size = ADVFS_R64(f.rec.size);
	buf = malloc(bs);
	nm = malloc(SHOWN(ADVFS5_DATA_MAX));
	if (buf == NULL || nm == NULL) {
		ok = false;
		(void)fail("out of memory");
	} else if (advfs5_file_type(&f) == ADVFS5_FT_LNK && (size == 0 ||
	    size > ADVFS5_DATA_MAX)) {
		ok = fail("a target cannot have this length") == 0;
	} else if (advfs5_file_type(&f) == ADVFS5_FT_LNK) {
		if (advfs5_file_read(&db->fs, &f, 0, buf) == ADVFS_E_OK)
			printf("Target: %s\n", advfs_name_str(
			    (const char *)buf, (uint32_t)size, nm,
			    SHOWN(ADVFS5_DATA_MAX)));
		else
			ok = fail("target: %s", db->fs.why) == 0;
	}
	free(buf);
	free(nm);
	printf("Extended attributes:\n");
	if (advfs5_file_attrs(&db->fs, &f, print_attr, &ok) != ADVFS_E_OK)
		ok = fail("%s", db->fs.why) == 0;
	print_map(&f);
	if (!print_index(db, &f))
		ok = false;
	if (report_cut(&f) != 0)
		ok = false;
	advfs5_file_close(&f);
	return ok ? 0 : EX_BAD;
}

static const char *
rec_name(uint32_t type)
{
	static const char *const name[] = {
		[ADVFS5_CR_FILE] = "file",
		[ADVFS5_CR_EXTENTS] = "pieces",
		[ADVFS5_CR_ROOT] = "root of a tree",
		[ADVFS5_CR_DATA] = "contents",
		[ADVFS5_CR_ATTR] = "attribute",
		[ADVFS5_CR_ATTR_MORE] = "more of an attribute",
		[ADVFS5_CR_FILESET] = "fileset",
		[ADVFS5_CR_VOLUME] = "volume",
		[ADVFS5_CR_FS] = "filesystem",
		[ADVFS5_CR_VOLS] = "table of volumes",
		[ADVFS5_CR_RESERVED] = "reserved",
		[ADVFS5_CR_INDEX] = "index of a folder",
	};

	return type < sizeof(name) / sizeof(name[0]) && name[type] != NULL ?
	    name[type] : "unknown";
}

static int
cmd_tag(struct db5 *db)
{
	const advfs5_cellrec_t *r;
	struct advfs5_cell_pos pos;
	advfs5_fh_t f;
	uint32_t i;
	int ret;

	if (open_file(db, db->argv[0], &f) != 0)
		return EX_BAD;
	printf("File %" PRIu64 ", reuse %u\n", f.num, f.reuse);
	for (i = 0; i < f.ncell; i++) {
		if (!advfs5_cell_pos(db->fs.blk_size, f.addr[i], &pos))
			continue;
		printf("Cell %" PRIu32 ": volume %" PRIu32 " block %" PRIu64
		    " cell %" PRIu32 ", %u bytes of records\n", i, pos.vd,
		    pos.blk, pos.cell, ADVFS_R16(f.cell[i].used));
		for (r = advfs5_cellrec_next(&f.cell[i], NULL); r != NULL;
		    r = advfs5_cellrec_next(&f.cell[i], r))
			printf("  record %u (%s), version %u, %u bytes\n",
			    ADVFS_R16(r->type), rec_name(ADVFS_R16(r->type)),
			    r->version, ADVFS_R16(r->len));
	}
	ret = report_cut(&f);
	advfs5_file_close(&f);
	return ret;
}

static int
cmd_cat(struct db5 *db)
{
	const uint32_t bs = db->fs.blk_size;
	uint8_t *buf = malloc(bs);
	uint64_t blk, left, lost = 0;
	advfs5_fh_t f;
	size_t n;
	int ret;

	if (buf == NULL)
		return fail("out of memory");
	if (open_file(db, db->argv[0], &f) != 0) {
		free(buf);
		return EX_BAD;
	}
	left = ADVFS_R64(f.rec.size);
	for (blk = 0; left > 0; blk++, left -= n) {
		if (advfs5_file_read(&db->fs, &f, blk, buf) != ADVFS_E_OK) {
			memset(buf, 0, bs);
			lost++;
		}
		n = left < bs ? (size_t)left : bs;
		if (fwrite(buf, 1, n, stdout) != n) {
			(void)fail("writing failed");
			break;
		}
	}
	ret = left > 0 ? EX_BAD : 0;
	if (lost > 0)
		ret = fail("%" PRIu64 " blocks could not be read, zeros are in "
		    "their place", lost);
	if (report_cut(&f) != 0)
		ret = EX_BAD;
	advfs5_file_close(&f);
	free(buf);
	return ret;
}

struct ls {
	struct db5	*db;
	bool		 details;
	bool		 bad;
};

static int
ls_name(const advfs5_name_t *n, void *arg)
{
	struct ls *ls = arg;
	char nm[SHOWN(ADVFS5_NAME_MAX)];
	const advfs5_file_t *r;
	advfs5_fh_t f;
	uint32_t mode;

	(void)advfs_name_str((const char *)n->name, n->len, nm, sizeof(nm));
	if (!ls->details) {
		printf("  tag=%-6" PRIu64 "  %s\n", n->num, nm);
		return ADVFS_E_OK;
	}
	if (advfs5_file_open(&ls->db->fs, &ls->db->set, n->num, &f) !=
	    ADVFS_E_OK) {
		printf("  tag=%-6" PRIu64 "  ? (no file)%30s  %s\n", n->num,
		    "", nm);
		ls->bad = true;
		return ADVFS_E_OK;
	}
	r = &f.rec;
	mode = ADVFS_R16(r->mode);
	if (f.reuse != n->reuse)
		ls->bad = true;
	printf("  tag=%-6" PRIu64 "  %c%04o %5u %5u:%-5u %12" PRIu64 "  %s%s\n",
	    n->num, type_char(mode), mode & 07777U, ADVFS_R32(r->nlink),
	    ADVFS_R32(r->uid), ADVFS_R32(r->gid), ADVFS_R64(r->size), nm,
	    f.reuse != n->reuse ? "  (STALE: another file has the number)" :
	    "");
	advfs5_file_close(&f);
	return ADVFS_E_OK;
}

static int
cmd_ls(struct db5 *db)
{
	struct ls ls = { db, false, false };
	const char *name;
	uint64_t nbad = 0;
	advfs5_fh_t f;

	ls.details = db->argc > 0 && strcmp(db->argv[0], "-l") == 0;
	if (db->argc == 2 && !ls.details) {
		(void)fail("ls [-l] [file]");
		return EX_USE;
	}
	name = db->argc > (ls.details ? 1 : 0) ? db->argv[db->argc - 1] : "/";
	if (open_file(db, name, &f) != 0)
		return EX_BAD;
	if (advfs5_file_type(&f) != ADVFS5_FT_DIR) {
		advfs5_file_close(&f);
		return fail("%s: not a directory", name);
	}
	if (advfs5_folder_walk(&db->fs, &db->set, &f, ls_name, &ls, &nbad) !=
	    ADVFS_E_OK)
		ls.bad = fail("%s", db->fs.why) != 0;
	if (nbad > 0)
		printf("  (%" PRIu64 " damaged blocks or pieces)\n", nbad);
	if (report_cut(&f) != 0)
		ls.bad = true;
	advfs5_file_close(&f);
	return nbad > 0 || ls.bad ? EX_BAD : 0;
}

/* ------------------------------------------------------------------ */

static const struct {
	const char	*name;
	bool		 set;		/* in one fileset */
	int		(*fn)(struct db5 *db);
} cmds[] = {
	{ "volumes",	false,	cmd_volumes },
	{ "fileset",	false,	cmd_fileset },
	{ "ls",		true,	cmd_ls },
	{ "stat",	true,	cmd_stat },
	{ "tag",	true,	cmd_tag },
	{ "cat",	true,	cmd_cat },
};

int
v5_files(const advfs5_dev_t *v, uint32_t nvol, const char *set,
    const char *cmd, int argc, char **argv)
{
	const size_t n = sizeof(cmds) / sizeof(cmds[0]);
	bool bad = false;
	struct db5 db;
	size_t c;
	int rc, ret;

	if (strcmp(cmd, "verify") == 0)
		return set != NULL ? v5_no_set(cmd) : cmd_verify(v, nvol);
	if (strcmp(cmd, "metadump") == 0)
		return set != NULL ? v5_no_set(cmd) :
		    cmd_metadump(v, nvol, argc, argv);
	for (c = 0; c < n && strcmp(cmd, cmds[c].name) != 0; c++)
		;
	if (c == n)
		return -1;
	if (set != NULL && !cmds[c].set)
		return v5_no_set(cmd);
	memset(&db, 0, sizeof(db));
	db.argc = argc;
	db.argv = argv;
	rc = advfs5_fs_open(&db.fs, v, nvol);
	if (rc != ADVFS_E_OK)
		return fail("%s", rc == ADVFS_E_NOENT ? "the log is on volume "
		    "1, which is not given" : rc == ADVFS_E_NOMEM ?
		    "out of memory" : "the log is too large");
	if (db.fs.jrnl.state != ADVFS5_LOG_OK ||
	    db.fs.jrnl.replay != ADVFS5_LOG_OK) {
		fprintf(stderr, "The log is damaged: the blocks are shown as "
		    "they are on the disk\n");
		bad = true;
	}
	if (cmds[c].set && !open_set(&db, set)) {
		ret = EX_BAD;
	} else {
		ret = cmds[c].fn(&db);
		if (cmds[c].set)
			advfs5_set_close(&db.set);
	}
	advfs5_fs_close(&db.fs);
	return ret == 0 && bad ? EX_BAD : ret;
}
