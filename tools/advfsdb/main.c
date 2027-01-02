/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfsdb -- AdvFS file system debugger
 *
 * Usage: advfsdb [-r] [-V volume]... [-v index] [-s fileset] [--rw]
 *                <volume> <command> [args]
 *
 * Shows what is on the volumes of a domain, down to single records, and
 * changes single fields with --rw.  Without --rw nothing is ever written.
 * -r replays the journal in memory first, as a mount would; without it, the
 * commands show the disk as it is.  The other volumes of the domain are given
 * with -V.
 *
 * A file is named by its path or by "#<tag>".  Block numbers are in units of
 * ADVFS_PGSZ (8192 bytes).  On volumes made by Tru64 UNIX they count 512 bytes,
 * as the volumes themselves do; -s selects one of their filesets.  Nothing can
 * be written there.
 *
 * The exit status is 0, 1 if something is wrong with the volume or not found,
 * and 2 for a usage error or a volume that cannot be opened.
 */

#include <sys/stat.h>

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "advfs/ods_tru64.h"
#include "advfs/ods_validate.h"
#include "advfs/advfs_errno.h"
#include "advfs_check.h"
#include "advfs_dom.h"
#include "advfs_io_posix.h"
#include "advfs_jrnl.h"
#include "advfs_metadump.h"
#include "advfs_props.h"
#include "advfs_salvage.h"

#include "db.h"

#define NAME_BUF	(4U * ADVFS_DIR_MAX_NAME + 8U)

static const char *const rsv_name[ADVFS_NRSV] = {
	"RBMT", "storage bitmap", "tag directory", "log", "BMT", "misc"
};

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

int
fail(const char *fmt, ...)
{
	va_list ap;

	fflush(stdout);
	fputs("advfsdb: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	return EX_BAD;
}

bool
num_arg(const char *s, const char *what, uint32_t *val)
{
	if (advfs_parse_u32(s, val))
		return true;
	(void)fail("\"%s\" is not a %s", s, what);
	return false;
}

static bool
is_dir(const advfs_file_t *f)
{
	/* Volumes from before there were attributes */
	if (!f->has_attr)
		return f->tag.num == ADVFS_TAG_ROOT;
	return (f->attr.mode & S_IFMT) == S_IFDIR;
}

struct lookup {
	const char	*name;
	size_t		 len;
	uint32_t	 tag;
};

static int
lookup_name(const advfs_dirent_t *de, void *arg)
{
	struct lookup *l = arg;

	if (de->namelen != l->len || memcmp(de->name, l->name, l->len) != 0)
		return 0;
	l->tag = de->tag.num;
	return 1;
}

/* What advfs_path_lookup() does, for all kinds of volumes */
static int
path_lookup(struct db *db, const char *path, uint32_t *tag)
{
	const advfs_src_t *src = &db->src;
	uint32_t cur = ADVFS_TAG_ROOT, bad;
	struct lookup l;
	advfs_file_t f;
	int rc;

	if (path[0] == '#')
		return advfs_parse_u32(path + 1, tag) ? ADVFS_E_OK :
		    ADVFS_E_NOENT;
	for (;;) {
		path += strspn(path, "/");
		if (*path == '\0')
			break;
		l.name = path;
		l.len = strcspn(path, "/");
		l.tag = 0;
		path += l.len;
		rc = src->op->open(src, cur, &f);
		if (rc != ADVFS_E_OK)
			return rc;
		if (f.has_attr && !is_dir(&f)) {
			advfs_file_close(&f);
			return ADVFS_E_NOENT;
		}
		rc = src->op->walk(src, &f, lookup_name, &l, &bad);
		if (f.map.err != ADVFS_MAP_OK)
			bad++;
		advfs_file_close(&f);
		if (rc == 0)
			return bad > 0 ? ADVFS_E_CORRUPT : ADVFS_E_NOENT;
		cur = l.tag;
	}
	*tag = cur;
	return ADVFS_E_OK;
}

/* The tag that a path or "#<tag>" stands for */
int
file_arg(struct db *db, const char *s, uint32_t *tag)
{
	int rc = path_lookup(db, s, tag);

	if (rc == ADVFS_E_OK)
		return 0;
	return fail("%s: %s", s, rc == ADVFS_E_NOENT ? "not found" :
	    "cannot be looked up");
}

/* Open a file of this fileset */
int
tag_file(struct db *db, uint32_t num, advfs_file_t *f)
{
	const advfs_src_ops_t *op = db->src.op;
	advfs_tag_record_t rec;
	int rc = op->open(&db->src, num, f);

	/* A clone also finds what was made later in the original */
	if (rc == ADVFS_E_OK && op->own != NULL && !op->own(&db->src, f) &&
	    (op->tag(&db->src, num, &rec) != ADVFS_E_OK ||
	    !(ADVFS_R16(rec.u.inuse.seqNo) & ADVFS_TD_IN_USE))) {
		advfs_file_close(f);
		rc = ADVFS_E_NOENT;
	}
	return rc;
}

int
file_open(struct db *db, const char *s, advfs_file_t *f)
{
	uint32_t tag;
	int rc;

	if (file_arg(db, s, &tag) != 0)
		return EX_BAD;
	rc = tag_file(db, tag, f);
	if (rc == ADVFS_E_NOENT)
		return fail("tag %u is not in use", tag);
	if (rc != ADVFS_E_OK)
		return fail("tag %u has no valid mcell", tag);
	return 0;
}

uint32_t
ntags(const struct db *db)
{
	return db->src.td_pages * ADVFS_TD_TAGS_PG;
}

static char
type_char(uint32_t mode)
{
	switch (mode & S_IFMT) {
	case S_IFREG:	return '-';
	case S_IFDIR:	return 'd';
	case S_IFLNK:	return 'l';
	case S_IFCHR:	return 'c';
	case S_IFBLK:	return 'b';
	case S_IFIFO:	return 'p';
	case S_IFSOCK:	return 's';
	default:	return '?';
	}
}

const char *
type_name(uint32_t mode)
{
	switch (mode & S_IFMT) {
	case S_IFREG:	return "file";
	case S_IFDIR:	return "directory";
	case S_IFLNK:	return "symlink";
	case S_IFCHR:	return "character device";
	case S_IFBLK:	return "block device";
	case S_IFIFO:	return "fifo";
	case S_IFSOCK:	return "socket";
	default:	return "unknown";
	}
}

static void
print_time(const char *what, int64_t sec, int32_t nsec)
{
	time_t t = (time_t)sec;
	struct tm tm;
	char buf[40];

	if (gmtime_r(&t, &tm) == NULL ||
	    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm) == 0)
		snprintf(buf, sizeof(buf), "?");
	printf("  %-6s %lld.%06d (%s UTC)\n", what, (long long)sec,
	    (int)(nsec / 1000), buf);
}

const char *
state_name(uint32_t state)
{
	switch (state) {
	case ADVFS_VD_VIRGIN:		return "VIRGIN";
	case ADVFS_VD_MOUNTED:		return "MOUNTED";
	case ADVFS_VD_DISMOUNTED:	return "DISMOUNTED";
	case ADVFS_VD_DMNT_INPROG:	return "DMNT_INPROG";
	case ADVFS_VD_ZOMBIE:		return "ZOMBIE";
	default:			return "?";
	}
}

/* Read a page of a reserved bitfile, with a message if that fails */
static bool
rsv_page(struct db *db, uint32_t vd, enum advfs_rsv file, uint32_t page,
    void *buf)
{
	if (advfs_rsv_read(&db->dom, vd, file, page, buf) == ADVFS_E_OK)
		return true;
	(void)fail("volume %u: page %u of the %s cannot be read", vd, page,
	    rsv_name[file]);
	return false;
}

/* Open a file for a list of all.  False without a message only if the tag is
 * not in use. */
bool
next_file(struct db *db, uint32_t num, advfs_file_t *f)
{
	const int rc = tag_file(db, num, f);

	if (rc != ADVFS_E_OK && rc != ADVFS_E_NOENT) {
		(void)fail("tag %u has no valid mcell", num);
		db->damaged = true;
	}
	return rc == ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* All names                                                          */
/* ------------------------------------------------------------------ */

/*
 * A walk through the tree from the root directory.  Each directory is visited
 * once, so names that make a circle do no harm.
 */
struct walk {
	struct db	*db;
	uint32_t	*parent;	/* of a directory, 0: not found yet */
	uint32_t	*queue;
	uint32_t	 head, tail;
	uint32_t	 dir;		/* the one that is read now */
	uint32_t	*names;		/* of each tag */
	bool		 stale;		/* the entry is not for this file */
	bool		 broken;	/* its file cannot be read */
	uint32_t	 nbad;		/* damaged pages and entries */
	void		(*fn)(struct walk *w, const advfs_dirent_t *de);
	void		*arg;
};

static int
walk_name(const advfs_dirent_t *de, void *arg)
{
	struct walk *w = arg;
	uint32_t num = de->tag.num;
	advfs_file_t f;
	int rc;

	if (strcmp(de->name, ".") == 0 || strcmp(de->name, "..") == 0)
		return 0;
	w->stale = true;
	/* A file of Tru64 can be found without the tag directory */
	if (num >= ntags(w->db)) {
		w->broken = true;
		if (w->fn != NULL)
			w->fn(w, de);
		return 0;
	}
	rc = w->db->src.op->open(&w->db->src, num, &f);
	w->broken = rc != ADVFS_E_OK && rc != ADVFS_E_NOENT;
	if (rc == ADVFS_E_OK) {
		if (f.tag.seq == de->tag.seq) {
			w->stale = false;
			w->names[num]++;
			if (is_dir(&f) && w->parent[num] == 0) {
				w->parent[num] = w->dir;
				w->queue[w->tail++] = num;
			}
		}
		advfs_file_close(&f);
	}
	if (w->fn != NULL)
		w->fn(w, de);
	return 0;
}

static void
walk_free(struct walk *w)
{
	free(w->parent);
	free(w->queue);
	free(w->names);
}

static bool
walk_tree(struct db *db, struct walk *w,
    void (*fn)(struct walk *w, const advfs_dirent_t *de), void *arg)
{
	uint32_t n = ntags(db) + 1U, bad;
	advfs_file_t f;

	memset(w, 0, sizeof(*w));
	w->db = db;
	w->fn = fn;
	w->arg = arg;
	w->parent = calloc(n, sizeof(*w->parent));
	w->queue = calloc(n, sizeof(*w->queue));
	w->names = calloc(n, sizeof(*w->names));
	if (w->parent == NULL || w->queue == NULL || w->names == NULL) {
		walk_free(w);
		(void)fail("not enough memory");
		return false;
	}
	if (ntags(db) <= ADVFS_TAG_ROOT)
		return true;
	w->parent[ADVFS_TAG_ROOT] = ADVFS_TAG_ROOT;
	w->names[ADVFS_TAG_ROOT] = 1;
	w->queue[w->tail++] = ADVFS_TAG_ROOT;
	while (w->head < w->tail) {
		w->dir = w->queue[w->head++];
		if (db->src.op->open(&db->src, w->dir, &f) != ADVFS_E_OK) {
			w->nbad++;
			continue;
		}
		(void)db->src.op->walk(&db->src, &f, walk_name, w, &bad);
		w->nbad += bad;
		advfs_file_close(&f);
	}
	if (w->nbad > 0)
		fprintf(stderr, "advfsdb: %u damaged pages or entries in "
		    "directories: names can be missing\n", w->nbad);
	return true;
}

struct find_name {
	uint32_t	child;
	uint32_t	seq;
	char		name[ADVFS_DIR_MAX_NAME + 1U];
	uint32_t	len;
};

static int
find_name(const advfs_dirent_t *de, void *arg)
{
	struct find_name *fn = arg;

	if (de->tag.num != fn->child || de->tag.seq != fn->seq || strcmp(de->name, ".") == 0 ||
	    strcmp(de->name, "..") == 0)
		return 0;
	memcpy(fn->name, de->name, sizeof(fn->name));
	fn->len = de->namelen;
	return 1;
}

/* Print the path of a directory that a walk has found */
static void
print_dir_path(struct walk *w, uint32_t dir)
{
	struct find_name fn;
	char nm[NAME_BUF];
	const advfs_src_t *src = &w->db->src;
	uint32_t d, n = 0, bad, *way;
	advfs_file_t f;

	/* The depth is up to the volume, so there is no recursion here */
	for (d = dir; d != ADVFS_TAG_ROOT; d = w->parent[d])
		n++;
	way = calloc(n + 1U, sizeof(*way));
	if (way == NULL) {
		printf("(not enough memory)");
		return;
	}
	for (n = 0, d = dir; d != ADVFS_TAG_ROOT; d = w->parent[d])
		way[n++] = d;
	while (n-- > 0) {
		memset(&fn, 0, sizeof(fn));
		fn.child = way[n];
		if (src->op->open(src, way[n], &f) == ADVFS_E_OK) {
			fn.seq = f.tag.seq;
			advfs_file_close(&f);
		}
		if (src->op->open(src, w->parent[way[n]], &f) == ADVFS_E_OK) {
			(void)src->op->walk(src, &f, find_name, &fn, &bad);
			advfs_file_close(&f);
		}
		printf("/%s", advfs_name_str(fn.name, fn.len, nm,
		    sizeof(nm)));
	}
	free(way);
}

/* ------------------------------------------------------------------ */
/* Records                                                            */
/* ------------------------------------------------------------------ */

const char *
rec_type_name(uint32_t t)
{
	switch (t) {
	case ADVFS_BSR_XTNTS:		return "XTNTS";
	case ADVFS_BSR_ATTR:		return "ATTR";
	case ADVFS_BSR_VD_ATTR:		return "VD_ATTR";
	case ADVFS_BSR_DMN_ATTR:	return "DMN_ATTR";
	case ADVFS_BSR_XTRA_XTNTS:	return "XTRA_XTNTS";
	case ADVFS_BSR_BFS_ATTR:	return "BFS_ATTR";
	case ADVFS_BSR_DMN_MATTR:	return "DMN_MATTR";
	case ADVFS_BSR_PROPLIST_HEAD:	return "PROPLIST_HEAD";
	case ADVFS_BSR_PROPLIST_DATA:	return "PROPLIST_DATA";
	case ADVFS_BMTR_FS_STAT:	return "BMTR_FS_STAT";
	default:			return "?";
	}
}

static void
print_extents(const uint8_t *p, uint32_t cnt, uint32_t max)
{
	advfs_extent_t x;
	uint32_t i;

	if (cnt > max)
		printf("      (only %u entries fit)\n", max);
	for (i = 0; i < cnt && i < max; i++) {
		memcpy(&x, p + i * sizeof(x), sizeof(x));
		if (ADVFS_R32(x.vdBlk) == ADVFS_XTNT_TERM)
			printf("      [%u] bfPage=%u end or hole\n", i,
			    ADVFS_R32(x.bfPage));
		else
			printf("      [%u] bfPage=%u vdBlk=%u\n", i,
			    ADVFS_R32(x.bfPage), ADVFS_R32(x.vdBlk));
	}
}

/* Name of a fileset, safe to print */
static const char *
set_name(const advfs_fileset_entry_t *fs, char *buf, size_t sz)
{
	uint32_t n;

	for (n = 0; n < ADVFS_BFS_NAME_SZ && fs->setName[n] != '\0'; n++)
		continue;
	return advfs_name_str((const char *)fs->setName, n, buf, sz);
}

static void
print_mcell(const advfs_mcell_t *mc)
{
	uint32_t off = 0, len;
	advfs_mcell_rec_t hdr;
	const uint8_t *p;

	printf("    tag %u.%x, set %u.%x, next mcell %u.%u on volume %u, "
	    "segment %u\n", ADVFS_R32(mc->tag.num), ADVFS_R32(mc->tag.seq),
	    ADVFS_R32(mc->bfSetTag.num), ADVFS_R32(mc->bfSetTag.seq),
	    (unsigned)mc->nextMCId.page, (unsigned)mc->nextMCId.cell,
	    ADVFS_R16(mc->nextVdIndex), ADVFS_R16(mc->linkSegment));

	while (off + sizeof(hdr) <= ADVFS_BSC_R_SZ) {
		memcpy(&hdr, mc->bsMR0 + off, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL)
			break;
		printf("    record: type=%s (%u) version=%u bCnt=%u\n",
		    rec_type_name(hdr.type), (unsigned)hdr.type,
		    (unsigned)hdr.version, (unsigned)hdr.bCnt);
		if (hdr.bCnt < sizeof(hdr) ||
		    hdr.bCnt > ADVFS_BSC_R_SZ - off) {
			printf("      the length is wrong\n");
			break;
		}
		p = mc->bsMR0 + off + sizeof(hdr);
		len = hdr.bCnt - (uint32_t)sizeof(hdr);
		if (hdr.type == ADVFS_BSR_XTNTS &&
		    len >= sizeof(advfs_extent_rec_t)) {
			advfs_extent_rec_t xr;

			memcpy(&xr, p, sizeof(xr));
			printf("      xCnt=%u mcellCnt=%u blksPerPage=%u "
			    "chain %u.%u on volume %u\n",
			    ADVFS_R16(xr.firstXtnt.xCnt),
			    ADVFS_R16(xr.firstXtnt.mcellCnt),
			    ADVFS_R32(xr.blksPerPage),
			    (unsigned)xr.chainMCId.page,
			    (unsigned)xr.chainMCId.cell,
			    ADVFS_R32(xr.chainVdIndex));
			print_extents(p + offsetof(advfs_extent_rec_t,
			    firstXtnt) + offsetof(advfs_prim_xt_t, bsXA),
			    ADVFS_R16(xr.firstXtnt.xCnt), ADVFS_BMT_XTNTS);
		} else if (hdr.type == ADVFS_BSR_XTRA_XTNTS &&
		    len >= sizeof(advfs_xtra_xt_t)) {
			advfs_xtra_xt_t xx;

			memcpy(&xx, p, sizeof(xx));
			printf("      xCnt=%u blksPerPage=%u\n",
			    ADVFS_R16(xx.xCnt), ADVFS_R16(xx.blksPerPage));
			print_extents(p + offsetof(advfs_xtra_xt_t, bsXA),
			    ADVFS_R16(xx.xCnt), ADVFS_BMT_XTRA_XTNTS);
		} else if (hdr.type == ADVFS_BMTR_FS_STAT &&
		    len >= sizeof(advfs_fs_stat_t)) {
			advfs_fs_stat_t st;
			advfs_attr_t a;

			memcpy(&st, p, sizeof(st));
			advfs_attr_decode(&st, &a);
			printf("      mode=0%o uid=%u gid=%u size=%lld "
			    "nlink=%u rdev=%x parent=%u\n", a.mode, a.uid,
			    a.gid, (long long)a.size, a.nlink, a.rdev,
			    a.dir.num);
		} else if (hdr.type == ADVFS_BSR_PROPLIST_HEAD &&
		    len >= sizeof(advfs_pl_head_t)) {
			advfs_pl_head_t h;

			memcpy(&h, p, sizeof(h));
			printf("      entry %u name %u bytes, value %u "
			    "bytes%s%s\n", ADVFS_R32(h.pl_num),
			    ADVFS_R32(h.namelen), ADVFS_R32(h.valuelen),
			    ADVFS_R64(h.flags) & ADVFS_PL_LARGE ?
			    ", large" : "", ADVFS_R64(h.flags) &
			    ADVFS_PL_DELETED ? ", deleted" : "");
		} else if (hdr.type == ADVFS_BSR_PROPLIST_DATA &&
		    len >= sizeof(advfs_pl_data_t)) {
			advfs_pl_data_t d;

			memcpy(&d, p, sizeof(d));
			printf("      entry %u part %u\n",
			    ADVFS_R32(d.pl_num), ADVFS_R32(d.pl_seg));
		} else if (hdr.type == ADVFS_BSR_BFS_ATTR &&
		    len >= sizeof(advfs_fileset_entry_t)) {
			char nm[4U * ADVFS_BFS_NAME_SZ + 8U];
			advfs_fileset_entry_t fs;

			memcpy(&fs, p, sizeof(fs));
			printf("      name=\"%s\" state=%u cloneId=%u\n",
			    set_name(&fs, nm, sizeof(nm)),
			    ADVFS_R16(fs.state), ADVFS_R32(fs.cloneId));
		} else if (hdr.type == ADVFS_BSR_VD_ATTR &&
		    len >= sizeof(advfs_vol_attr_t)) {
			advfs_vol_attr_t va;

			memcpy(&va, p, sizeof(va));
			printf("      vdIndex=%u state=%s vdBlkCnt=%u\n",
			    ADVFS_R16(va.vdIndex),
			    state_name(ADVFS_R32(va.state)),
			    ADVFS_R32(va.vdBlkCnt));
		}
		off += (hdr.bCnt + 3U) & ~3U;
	}
	if (off == 0)
		printf("    (no records)\n");
}

/* ------------------------------------------------------------------ */
/* verify                                                             */
/* ------------------------------------------------------------------ */

static int
cmd_verify(struct db *db)
{
	advfs_check_opt_t opt = { stdout, false, false, false, false,
	    NULL, NULL, false, false };
	advfs_check_res_t r;
	advfs_replay_t rr;
	advfs_tdir_pg_t td;
	advfs_jrnl_t j;
	uint32_t p, jerr = 0;
	int rc;

	rc = advfs_jrnl_load(&db->dom, &j, false);
	if (rc != ADVFS_E_OK) {
		printf("[ERR]  there is no usable journal\n");
		jerr = 1;
	} else if (j.njunk > 0) {
		printf("[ERR]  journal: %u of %u pages are damaged\n",
		    j.njunk, j.npages);
		jerr = 1;
	}
	if (rc == ADVFS_E_OK && !j.clean) {
		rc = advfs_jrnl_replay(&db->dom, &j, 0, &rr, stdout);
		if (rc != ADVFS_E_OK || rr.nfail > 0) {
			printf("[ERR]  the journal cannot be replayed\n");
			jerr = 1;
			/* Check what is on the disk, not a part of it */
			advfs_dom_discard(&db->dom);
			advfs_dom_load(&db->dom);
		} else {
			printf("[OK]  journal: replayed %u transactions in "
			    "memory\n", rr.ntxn);
		}
	} else if (jerr == 0) {
		printf("[OK]  journal: clean\n");
	}
	advfs_jrnl_free(&j);

	advfs_check(&db->dom, &opt, &r);
	for (p = 0; p < db->dom.td_pages && p < 8U; p++) {
		if (advfs_rsv_read(&db->dom, 1, ADVFS_RSV_TAGDIR, p, &td) ==
		    ADVFS_E_OK &&
		    advfs_tdir_pg_hdr_validate(&td.tpPgHdr) == ADVFS_E_OK)
			printf("[OK]  tagdir page %u: nextFreeMap=%u "
			    "numAllocTMaps=%u\n", p,
			    ADVFS_R16(td.tpPgHdr.nextFreeMap),
			    ADVFS_R16(td.tpPgHdr.numAllocTMaps));
	}
	if (!r.fatal)
		printf("%u files, %u directories, %u other, %llu of %llu "
		    "blocks allocated, %u leaks\n", r.nfiles, r.ndirs,
		    r.nother, (unsigned long long)r.nused,
		    (unsigned long long)r.ntotal, r.nleak);
	if (r.nomem) {
		printf("verify: INCOMPLETE, not enough memory\n");
		return EX_BAD;
	}
	if (r.missing_vol) {
		printf("verify: INCOMPLETE, give all volumes of the domain "
		    "with -V, and no others\n");
		return EX_BAD;
	}
	if (jerr + r.nerr > 0) {
		printf("verify: FAILED (%u error(s))\n", jerr + r.nerr);
		return EX_BAD;
	}
	printf("verify: OK\n");
	return 0;
}

/* ------------------------------------------------------------------ */
/* domain, volumes, fileset                                           */
/* ------------------------------------------------------------------ */

static int
cmd_domain(struct db *db)
{
	uint8_t sb[ADVFS_PGSZ];
	const advfs_domain_mattr_t *dma;
	const advfs_domain_attr_t *da;
	const advfs_mcell_t *mc;
	advfs_domain_root_t dr;
	advfs_bmt_page_t pg;
	int rc;

	if (advfs_dom_read(&db->dom, 1, MSFS_FAKE_SB_BLK, sb) != ADVFS_E_OK)
		return fail("the superblock cannot be read");
	memcpy(&dr, sb + ADVFS_DOMAIN_ROOT_OFF, sizeof(dr));
	rc = advfs_domain_root_validate(&dr);
	if (rc == ADVFS_E_LEGACY_IMAGE) {
		printf("Domain root: none\n");
	} else {
		uint32_t i;

		printf("Domain root (block %u)%s\n", MSFS_FAKE_SB_BLK,
		    rc == ADVFS_E_OK ? "" : rc == ADVFS_E_BAD_CHECKSUM ?
		    ": WRONG CHECKSUM" : ": DAMAGED");
		printf("  magic          %08x\n", ADVFS_R32(dr.magic));
		printf("  version        %u\n", ADVFS_R32(dr.ods_version));
		printf("  domain id      %x.%x\n",
		    ADVFS_R32((uint32_t)dr.domain_id.tv_sec),
		    ADVFS_R32((uint32_t)dr.domain_id.tv_usec));
		printf("  uuid           ");
		for (i = 0; i < sizeof(dr.domain_uuid.bytes); i++)
			printf("%s%02x", i == 4 || i == 6 || i == 8 ||
			    i == 10 ? "-" : "", dr.domain_uuid.bytes[i]);
		printf("\n  RBMT block     %u\n", ADVFS_R32(dr.rbmt_blk));
		printf("  volumes        %u\n", ADVFS_R32(dr.vd_count));
	}

	if (!rsv_page(db, 1, ADVFS_RSV_RBMT, 0, &pg))
		return EX_BAD;
	mc = &pg.bsMCA[ADVFS_RBMT_ATTR_CELL];
	da = advfs_rec_find(mc, ADVFS_BSR_DMN_ATTR, sizeof(*da), NULL);
	if (da == NULL) {
		printf("Domain attributes: MISSING\n");
	} else {
		printf("Domain attributes\n");
		printf("  domain id      %x.%x\n",
		    ADVFS_R32((uint32_t)da->bfDomainId.tv_sec),
		    ADVFS_R32((uint32_t)da->bfDomainId.tv_usec));
		printf("  max volumes    %u\n", ADVFS_R32(da->maxVds));
	}
	dma = advfs_rec_find(mc, ADVFS_BSR_DMN_MATTR, sizeof(*dma), NULL);
	if (dma == NULL) {
		printf("Changeable domain attributes: MISSING\n");
	} else {
		printf("Changeable domain attributes\n");
		printf("  sequence       %u\n", ADVFS_R32(dma->seqNum));
		printf("  volumes        %u\n", ADVFS_R16(dma->vdCnt));
		printf("  owner          %u:%u mode 0%o\n",
		    ADVFS_R32(dma->uid), ADVFS_R32(dma->gid),
		    ADVFS_R32(dma->mode));
		printf("  recovery %s\n", ADVFS_R16(dma->recoveryFailed) ?
		    "      FAILED before" : "      ok");
		printf("  log pages      %u\n", ADVFS_R32(dma->ftxLogPgs));
	}
	return da == NULL || dma == NULL ? EX_BAD : 0;
}

/* Count the free blocks of a volume, and the free areas by size */
static bool
free_space(struct db *db, const advfs_volume_t *v, uint32_t *nfree,
    uint32_t *nrun, uint32_t *longest, uint32_t hist[32])
{
	advfs_sbm_page_t pg;
	uint32_t b, bit, run = 0, k;

	*nfree = *nrun = *longest = 0;
	for (b = 0; b <= v->pgs; b++) {
		bit = b % ADVFS_SBM_BITS;
		if (b < v->pgs) {
			if (bit == 0 && !rsv_page(db, v->vd, ADVFS_RSV_SBM,
			    b / ADVFS_SBM_BITS, &pg))
				return false;
			if (!((ADVFS_R32(pg.map[bit / 32U]) >>
			    (bit % 32U)) & 1U)) {
				run++;
				continue;
			}
		}
		if (run == 0)
			continue;
		*nfree += run;
		(*nrun)++;
		if (run > *longest)
			*longest = run;
		for (k = 0; k < 31U && (run >> (k + 1U)) != 0; k++)
			;
		if (hist != NULL)
			hist[k] += run;
		run = 0;
	}
	return true;
}

static int
cmd_volumes(struct db *db)
{
	uint8_t sb[ADVFS_PGSZ];
	advfs_vol_member_t vm;
	uint32_t i, r, nfree, nrun, longest;
	int ret = 0;

	if (advfs_dom_read(&db->dom, 1, MSFS_FAKE_SB_BLK, sb) == ADVFS_E_OK) {
		printf("Volume table (block %u)\n", MSFS_FAKE_SB_BLK);
		for (i = 0; i < ADVFS_MAX_VDI; i++) {
			size_t off = ADVFS_VOL_MEMBER_TBL_OFF + i * sizeof(vm);

			if (off + sizeof(vm) > MSFS_MAGIC_OFFSET)
				break;
			memcpy(&vm, sb + off, sizeof(vm));
			if (vm.vdIndex == 0)
				continue;
			printf("  entry %u: volume %u state %s blocks %u%s\n",
			    i + 1U, ADVFS_R32(vm.vdIndex),
			    state_name(ADVFS_R32(vm.state)),
			    ADVFS_R32(vm.vdBlkCnt),
			    advfs_vol_member_validate(&vm, 0) == ADVFS_E_OK ?
			    "" : " DAMAGED");
		}
	}
	for (i = 0; i < db->dom.nvol; i++) {
		const advfs_volume_t *v = &db->dom.vol[i];

		printf("Volume %u: %s, %u blocks\n", v->vd, v->path, v->pgs);
		for (r = 0; r < ADVFS_NRSV; r++) {
			const advfs_map_t *m = &v->rsv[r];
			uint32_t k;

			/* A volume added later has only these two */
			if (v->vd != 1 && r != ADVFS_RSV_SBM &&
			    r != ADVFS_RSV_BMT && m->nrun == 0)
				continue;
			if (m->nent == 0 && m->nrun == 0 &&
			    m->err == ADVFS_MAP_OK)
				continue;
			printf("  %-15s %6u pages", rsv_name[r], m->npages);
			for (k = 0; k < m->nrun && k < 6U; k++) {
				if (m->run[k].blk == ADVFS_XTNT_TERM)
					printf(", hole");
				else
					printf(", %u-%u", m->run[k].blk,
					    m->run[k].blk + m->run[k].cnt - 1U);
			}
			printf("%s%s%s\n", k < m->nrun ? ", ..." : "",
			    m->err != ADVFS_MAP_OK ? " DAMAGED: " : "",
			    m->err != ADVFS_MAP_OK ? m->why : "");
			if (m->err != ADVFS_MAP_OK)
				ret = EX_BAD;
		}
		if (!free_space(db, v, &nfree, &nrun, &longest, NULL))
			ret = EX_BAD;
		else
			printf("  free            %6u blocks in %u areas, the "
			    "longest has %u\n", nfree, nrun, longest);
	}
	return ret;
}

static int
cmd_fileset(struct db *db)
{
	char nm[4U * ADVFS_BFS_NAME_SZ + 8U];
	const advfs_fileset_entry_t *fs;
	uint32_t num, used = 0;
	advfs_file_t f;
	int rc;

	if (advfs_file_open(&db->dom, ADVFS_TAG_FILESET, &f) != ADVFS_E_OK)
		return fail("the fileset has no valid mcell");
	fs = advfs_rec_find(&f.mc, ADVFS_BSR_BFS_ATTR, sizeof(*fs), NULL);
	advfs_file_close(&f);
	if (fs == NULL)
		return fail("the fileset has no attributes");
	rc = advfs_fileset_entry_validate(fs);
	for (num = ADVFS_TAG_ROOT; num < ntags(db); num++) {
		advfs_tag_record_t rec;

		if (advfs_tag_read(&db->dom, num, &rec) == ADVFS_E_OK &&
		    (ADVFS_R16(rec.u.inuse.seqNo) & ADVFS_TD_IN_USE))
			used++;
	}
	printf("Fileset \"%s\"%s\n", set_name(fs, nm, sizeof(nm)),
	    rc == ADVFS_E_OK ? "" : ": DAMAGED");
	printf("  tag          %u\n", ADVFS_TAG_FILESET);
	printf("  state        %u\n", ADVFS_R16(fs->state));
	printf("  owner        %u:%u mode 0%o\n", ADVFS_R32(fs->uid),
	    ADVFS_R32(fs->gid), ADVFS_R32(fs->mode));
	printf("  clones       %u\n", ADVFS_R32(fs->numClones));
	printf("  tags         %u in use, room for %u\n", used,
	    db->dom.td_pages * (ADVFS_TD_TAGS_PG - 1U));
	return rc == ADVFS_E_OK ? 0 : EX_BAD;
}

/* ------------------------------------------------------------------ */
/* tag, stat, cat, ls                                                 */
/* ------------------------------------------------------------------ */

void
print_runs(const struct db *db, const advfs_file_t *f)
{
	const uint32_t blks = db->dom.tru64 ? ADVFS_T64_PG_BLKS : 1U;
	uint32_t i, n = 0;

	for (i = 0; i < f->map.nrun; i++) {
		const advfs_run_t *r = &f->map.run[i];

		if (r->blk != ADVFS_XTNT_TERM && r->vd != 0 &&
		    r->blk != ADVFS_PERM_HOLE_START)
			n += r->cnt * blks;
	}
	printf("Extent map: %u pages, %u blocks, %u runs", f->map.npages, n,
	    f->map.nrun);
	if (!db->dom.tru64)
		printf(", %u mcells", f->map.ncell);
	printf("\n");
	for (i = 0; i < f->map.nrun; i++) {
		const advfs_run_t *r = &f->map.run[i];

		if (r->blk == ADVFS_XTNT_TERM)
			printf("  pages %u-%u: hole\n", r->page,
			    r->page + r->cnt - 1U);
		else if (r->blk == ADVFS_PERM_HOLE_START)
			printf("  pages %u-%u: hole, also in the original\n",
			    r->page, r->page + r->cnt - 1U);
		else if (r->vd == 0)
			printf("  page %u: %u KB at slot %u of the frag file\n",
			    r->page, r->idx, r->blk);
		else
			printf("  pages %u-%u: volume %u blocks %u-%u\n",
			    r->page, r->page + r->cnt - 1U, r->vd, r->blk,
			    r->blk + r->cnt * blks - 1U);
	}
	if (f->map.err != ADVFS_MAP_OK)
		printf("  DAMAGED: the file %s\n", f->map.why);
}

void
print_attr(const advfs_file_t *f)
{
	const advfs_attr_t *a = &f->attr;

	if (!f->has_attr) {
		printf("No attributes\n");
		return;
	}
	printf("Attributes: %s\n", type_name(a->mode));
	printf("  mode=0%o uid=%u gid=%u nlink=%u size=%lld rdev=%x "
	    "parent=%u\n", a->mode, a->uid, a->gid, a->nlink,
	    (long long)a->size, a->rdev, a->dir.num);
	if (a->flags != 0)
		printf("  flags=0x%x%s%s%s%s%s\n", a->flags,
		    a->flags & ADVFS_UF_NODUMP ? " nodump" : "",
		    a->flags & ADVFS_UF_IMMUTABLE ? " uimmutable" : "",
		    a->flags & ADVFS_UF_APPEND ? " uappend" : "",
		    a->flags & ADVFS_SF_IMMUTABLE ? " simmutable" : "",
		    a->flags & ADVFS_SF_APPEND ? " sappend" : "");
	print_time("atime", a->atime, a->atime_ns);
	print_time("mtime", a->mtime, a->mtime_ns);
	print_time("ctime", a->ctime, a->ctime_ns);
}

/* Extended attributes and ACLs.  False if some are damaged. */
bool
print_props(struct db *db, const advfs_file_t *f)
{
	char nm[4U * (ADVFS_PL_NAME_MAX + 1U)];
	advfs_props_t p;
	uint32_t i, k;
	bool ok = true;

	if (db->src.op->props(&db->src, f, &p) != ADVFS_E_OK) {
		(void)fail("not enough memory");
		return false;
	}
	if (p.nprop > 0 && p.ncell > 0)
		printf("Extended attributes: %u in %u mcells\n", p.nprop,
		    p.ncell - 1U);
	else if (p.nprop > 0)
		printf("Extended attributes: %u\n", p.nprop);
	for (i = 0; i < p.nprop; i++) {
		const advfs_prop_t *e = &p.prop[i];

		if (e->bad != NULL) {
			printf("  [ERR]  an attribute %s\n", e->bad);
			ok = false;
			continue;
		}
		printf("  %s = ", advfs_name_str(e->name, e->namelen, nm,
		    sizeof(nm)));
		for (k = 0; k < e->valuelen && e->value[k] >= 0x20 &&
		    e->value[k] < 0x7f; k++)
			;
		if (k == e->valuelen) {
			printf("\"%.*s\"\n", (int)k,
			    (const char *)e->value);
			continue;
		}
		printf("0x");
		for (k = 0; k < e->valuelen; k++)
			printf("%02x", e->value[k]);
		printf("\n");
	}
	if (p.old)
		printf("  extended attributes in the format of version 3 are "
		    "not shown\n");
	if (p.why != NULL) {
		printf("[ERR]  the list of extended attributes %s\n", p.why);
		ok = false;
	}
	advfs_props_free(&p);
	return ok;
}

static int
cmd_stat(struct db *db)
{
	char target[ADVFS_PGSZ], nm[4U * ADVFS_PGSZ + 8U];
	advfs_file_t f;
	int ret;

	if (file_open(db, db->argv[0], &f) != 0)
		return EX_BAD;
	/* The volume can have less of it than the size says */
	memset(target, 0, sizeof(target));
	printf("Tag %u.%x\n", f.tag.num, f.tag.seq);
	print_attr(&f);
	if (f.has_attr && (f.attr.mode & S_IFMT) == S_IFLNK &&
	    f.attr.size > 0 && f.attr.size < ADVFS_PGSZ &&
	    db->src.op->symlink(&db->src, &f, target) == ADVFS_E_OK)
		printf("Target: %s\n", advfs_name_str(target,
		    (uint32_t)f.attr.size, nm, sizeof(nm)));
	ret = print_props(db, &f) ? 0 : EX_BAD;
	print_runs(db, &f);
	if (f.map.err != ADVFS_MAP_OK)
		ret = EX_BAD;
	advfs_file_close(&f);
	return ret;
}

static int
cmd_tag(struct db *db)
{
	const char *arg = db->argv[0];
	advfs_tag_record_t rec;
	advfs_bmt_page_t pg;
	advfs_props_t props;
	advfs_file_t f;
	uint32_t num, i;
	uint16_t seq;
	int ret;

	/* A bare number is a tag here */
	if (!advfs_parse_u32(arg, &num) && file_arg(db, arg, &num) != 0)
		return EX_BAD;
	if (advfs_tag_read(&db->dom, num, &rec) != ADVFS_E_OK)
		return fail("there is no tag %u", num);
	seq = ADVFS_R16(rec.u.inuse.seqNo);
	if (!(seq & ADVFS_TD_IN_USE)) {
		printf("Tag %u: not allocated, sequence %x, next free %u\n",
		    num, seq, ADVFS_R32(rec.u.free_slot.nextFreeMap));
		return 0;
	}
	printf("Tag %u.%x: mcell %u.%u on volume %u\n", num, seq,
	    (unsigned)rec.u.inuse.bfMCId.page,
	    (unsigned)rec.u.inuse.bfMCId.cell,
	    ADVFS_R16(rec.u.inuse.vdIndex));
	if (advfs_file_open(&db->dom, num, &f) != ADVFS_E_OK)
		return fail("the mcell does not belong to tag %u", num);
	for (i = 0; i < f.map.ncell; i++) {
		const advfs_cell_ref_t *c = &f.map.cell[i];

		printf("  Mcell %u.%u on volume %u\n", c->page, c->cell,
		    c->vd);
		if (rsv_page(db, c->vd, ADVFS_RSV_BMT, c->page, &pg))
			print_mcell(&pg.bsMCA[c->cell]);
	}
	ret = 0;
	if (num != ADVFS_TAG_FILESET) {
		if (advfs_props_load(&db->dom, &f, &props) == ADVFS_E_OK) {
			for (i = 1; i < props.ncell; i++) {
				printf("  Mcell %u.%u on volume %u\n",
				    props.cell[i].page, props.cell[i].cell,
				    props.cell[i].vd);
				print_mcell(&props.mc[i]);
			}
			advfs_props_free(&props);
		}
		print_attr(&f);
		if (!print_props(db, &f) || f.map.err != ADVFS_MAP_OK)
			ret = EX_BAD;
		print_runs(db, &f);
	}
	advfs_file_close(&f);
	return ret;
}

static int
file_page(struct db *db, const advfs_file_t *f, uint32_t page, void *buf)
{
	const advfs_run_t *r = advfs_map_run(&f->map, page);

	if (r == NULL || r->blk == ADVFS_XTNT_TERM ||
	    r->blk == ADVFS_PERM_HOLE_START) {
		memset(buf, 0, ADVFS_PGSZ);
		return ADVFS_E_OK;
	}
	return db->src.op->read(&db->src, r, page - r->page, buf);
}

static int
cmd_cat(struct db *db)
{
	uint8_t buf[ADVFS_PGSZ];
	advfs_file_t f;
	uint32_t page, lost = 0;
	int64_t left, end;
	size_t n;
	int ret = 0;

	if (file_open(db, db->argv[0], &f) != 0)
		return EX_BAD;
	left = f.has_attr ? f.attr.size : (int64_t)f.map.npages * ADVFS_PGSZ;
	/* It can end in a hole of any size, but page numbers have 32 bits */
	end = (int64_t)f.map.npages * ADVFS_PGSZ;
	if (left > (int64_t)UINT32_MAX * ADVFS_PGSZ) {
		ret = fail("the size is %lld, but there are only %u pages: "
		    "the rest is left out", (long long)left, f.map.npages);
		left = end;
	} else if (left < 0) {
		ret = fail("the size is %lld, these are all pages",
		    (long long)left);
		left = end;
	}
	for (page = 0; left > 0; page++, left -= ADVFS_PGSZ) {
		if (file_page(db, &f, page, buf) != ADVFS_E_OK) {
			memset(buf, 0, sizeof(buf));
			lost++;
		}
		n = left < ADVFS_PGSZ ? (size_t)left : ADVFS_PGSZ;
		if (fwrite(buf, 1, n, stdout) != n) {
			ret = fail("writing failed");
			break;
		}
	}
	if (lost > 0)
		ret = fail("%u pages could not be read, zeros are in their "
		    "place", lost);
	if (f.map.err != ADVFS_MAP_OK)
		ret = fail("not complete: the file %s", f.map.why);
	advfs_file_close(&f);
	return ret;
}

struct ls {
	struct db	*db;
	bool		 details;
	uint32_t	 n;
};

static int
ls_name(const advfs_dirent_t *de, void *arg)
{
	struct ls *ls = arg;
	char nm[NAME_BUF];
	advfs_file_t f;

	(void)advfs_name_str(de->name, de->namelen, nm, sizeof(nm));
	ls->n++;
	if (!ls->details) {
		printf("  tag=%-6u  %s\n", de->tag.num, nm);
		return 0;
	}
	if (ls->db->src.op->open(&ls->db->src, de->tag.num, &f) !=
	    ADVFS_E_OK) {
		printf("  tag=%-6u  ? (no file)%30s  %s\n", de->tag.num, "",
		    nm);
		return 0;
	}
	printf("  tag=%-6u  %c%04o %5u %5u:%-5u %12lld  %s%s\n", de->tag.num,
	    type_char(f.attr.mode), f.attr.mode & 07777U, f.attr.nlink,
	    f.attr.uid, f.attr.gid, (long long)f.attr.size, nm,
	    f.tag.seq != de->tag.seq ? "  (STALE: another file has the tag)" :
	    "");
	advfs_file_close(&f);
	return 0;
}

static int
list(struct db *db, const char *name, bool details)
{
	struct ls ls = { db, details, 0 };
	advfs_file_t f;
	uint32_t bad = 0;

	if (file_open(db, name, &f) != 0)
		return EX_BAD;
	if (!is_dir(&f)) {
		advfs_file_close(&f);
		return fail("%s: not a directory", name);
	}
	(void)db->src.op->walk(&db->src, &f, ls_name, &ls, &bad);
	if (ls.n == 0)
		printf("(empty directory)\n");
	if (bad > 0)
		printf("  (%u damaged entries or pages)\n", bad);
	advfs_file_close(&f);
	return bad > 0 ? EX_BAD : 0;
}

static int
cmd_ls(struct db *db)
{
	bool details = db->argc > 0 && strcmp(db->argv[0], "-l") == 0;

	if (db->argc == 2 && !details) {
		(void)fail("ls [-l] [file]");
		return EX_USE;
	}
	return list(db, db->argc > (details ? 1 : 0) ?
	    db->argv[db->argc - 1] : "/", details);
}

static int
cmd_dir(struct db *db)
{
	char name[16];
	uint32_t num;

	if (!num_arg(db->argv[0], "tag", &num))
		return EX_USE;
	snprintf(name, sizeof(name), "#%u", num);
	return list(db, name, false);
}

static void
print_found(struct walk *w, const advfs_dirent_t *de)
{
	const uint32_t *want = w->arg;
	char nm[NAME_BUF];

	if (want != NULL && de->tag.num != *want)
		return;
	if (want == NULL)
		printf("%-8u ", de->tag.num);
	print_dir_path(w, w->dir);
	printf("/%s%s\n", advfs_name_str(de->name, de->namelen, nm,
	    sizeof(nm)), w->broken ? " (the file is damaged)" :
	    w->stale ? " (the file is gone)" : "");
}

/* All paths, or those of one tag */
static int
cmd_names(struct db *db)
{
	uint32_t num = 0, n;
	struct walk w;

	if (db->argc > 0 && !num_arg(db->argv[0], "tag", &num))
		return EX_USE;
	if (num == ADVFS_TAG_ROOT) {
		printf("/\n");
		return 0;
	}
	if (!walk_tree(db, &w, print_found, db->argc > 0 ? &num : NULL))
		return EX_BAD;
	n = db->argc == 0 ? 1U : num < ntags(db) ? w.names[num] : 0;
	walk_free(&w);
	return n > 0 ? 0 : fail("no name leads to a valid tag %u", num);
}

/* ------------------------------------------------------------------ */
/* block                                                              */
/* ------------------------------------------------------------------ */

void
hex_dump(const uint8_t *page)
{
	uint32_t i, j;
	bool same = false;

	for (i = 0; i < ADVFS_PGSZ; i += 16U) {
		if (i > 0 && i + 16U < ADVFS_PGSZ &&
		    memcmp(page + i, page + i - 16U, 16) == 0) {
			if (!same)
				printf("  *\n");
			same = true;
			continue;
		}
		same = false;
		printf("  %04X  ", i);
		for (j = 0; j < 16U; j++)
			printf("%s%02X ", j == 8U ? " " : "", page[i + j]);
		printf(" |");
		for (j = 0; j < 16U; j++)
			putchar(page[i + j] >= 0x20 && page[i + j] < 0x7f ?
			    page[i + j] : '.');
		printf("|\n");
	}
}

static int
show_bmt(struct db *db, uint32_t blk, const uint8_t *page)
{
	static const uint8_t zero[sizeof(advfs_mcell_t)];
	advfs_bmt_page_t pg;
	uint32_t i;
	int rc;

	(void)db;
	memcpy(&pg, page, sizeof(pg));
	rc = advfs_bmt_page_validate(&pg);
	printf("  megaVersion   %u%s\n", (unsigned)pg.megaVersion,
	    rc == ADVFS_E_OK ? "" : " [INVALID]");
	printf("  pageId        %u\n", (unsigned)pg.pageId);
	printf("  freeMcellCnt  %u\n", ADVFS_R32(pg.freeMcellCnt));
	printf("  nextfreeMCId  %u.%u\n", (unsigned)pg.nextfreeMCId.page,
	    (unsigned)pg.nextfreeMCId.cell);
	printf("  nextFreePg    %d\n", (int)ADVFS_R32(pg.nextFreePg));
	for (i = 0; i < ADVFS_BSPG_CELLS; i++) {
		const advfs_mcell_t *mc = &pg.bsMCA[i];

		/* A free one has nothing but the link to the next */
		if (mc->tag.num == 0 && mc->bfSetTag.num == 0 &&
		    memcmp(mc->bsMR0, zero, sizeof(mc->bsMR0)) == 0)
			continue;
		printf("  Cell %u%s%s%s:\n", i,
		    blk == MSFS_RESERVED_BLKS && i <= ADVFS_RBMT_ATTR_CELL ?
		    "  [" : "", blk != MSFS_RESERVED_BLKS ||
		    i > ADVFS_RBMT_ATTR_CELL ? "" : i < ADVFS_NRSV ?
		    rsv_name[i] : "attributes",
		    blk == MSFS_RESERVED_BLKS && i <= ADVFS_RBMT_ATTR_CELL ?
		    "]" : "");
		print_mcell(mc);
	}
	return rc == ADVFS_E_OK ? 0 : EX_BAD;
}

int
show_tagdir(struct db *db, uint32_t blk, const uint8_t *page)
{
	advfs_tdir_pg_t td;
	uint32_t i, first;
	bool ok;

	(void)blk;
	memcpy(&td, page, sizeof(td));
	ok = advfs_tdir_pg_hdr_validate(&td.tpPgHdr) == ADVFS_E_OK;
	if (!ok)
		printf("  DAMAGED, or not a page of the tag directory\n");
	first = ADVFS_R32(td.tpPgHdr.currPage) * ADVFS_TD_TAGS_PG;
	printf("  currPage      %u\n", ADVFS_R32(td.tpPgHdr.currPage));
	printf("  nextFreePage  %u\n", ADVFS_R32(td.tpPgHdr.nextFreePage));
	printf("  nextFreeMap   %u\n", ADVFS_R16(td.tpPgHdr.nextFreeMap));
	printf("  numAllocTMaps %u\n", ADVFS_R16(td.tpPgHdr.numAllocTMaps));
	printf("  numDeadTMaps  %u\n", ADVFS_R16(td.tpPgHdr.numDeadTMaps));
	if (first == 0)
		printf("  anchor: free list from %u, %u pages\n",
		    ADVFS_R32(td.tMapA[0].u.anchor.freeListHead),
		    ADVFS_R32(td.tMapA[0].u.anchor.unInitPg));
	for (i = first > 0 && db->dom.tru64 ? 0 : 1; i < ADVFS_TD_TAGS_PG; i++) {
		const advfs_tag_record_t *r = &td.tMapA[i];
		uint16_t seq = ADVFS_R16(r->u.inuse.seqNo);

		if (seq & ADVFS_TD_IN_USE)
			printf("  tag %u.%x: mcell %u.%u on volume %u\n",
			    first + i, seq, (unsigned)r->u.inuse.bfMCId.page,
			    (unsigned)r->u.inuse.bfMCId.cell,
			    ADVFS_R16(r->u.inuse.vdIndex));
		else if (seq == ADVFS_TD_DEAD_SLOT)
			printf("  tag %u: dead\n", first + i);
	}
	return ok ? 0 : EX_BAD;
}

static int
show_dir(struct db *db, uint32_t blk, const uint8_t *page)
{
	advfs_dir_block_t tr;
	advfs_dirent_t de;
	char nm[NAME_BUF];
	uint32_t off;
	int kind, ret = 0;

	(void)db;
	(void)blk;
	for (off = 0; off < ADVFS_DIR_USABLE_SZ; off += de.size) {
		kind = advfs_dirent_decode(page, off, &de);
		if (kind == -1) {
			printf("  %4u: nothing readable from here on\n", off);
			ret = EX_BAD;
			break;
		}
		printf("  %4u: size %-5u ", off, de.size);
		if (kind == 0) {
			printf("free\n");
			continue;
		}
		if (kind != 1) {
			/* The second copy of the tag was not looked at */
			printf("tag %u DAMAGED\n", de.tag_num);
			ret = EX_BAD;
			continue;
		}
		printf("tag %u.%x \"%s\"\n", de.tag.num, de.tag.seq,
		    advfs_name_str(de.name, de.namelen, nm, sizeof(nm)));
	}
	memcpy(&tr, page + ADVFS_DIR_BLOCK_OFF, sizeof(tr));
	if (advfs_dir_block_validate(&tr) != ADVFS_E_OK)
		ret = EX_BAD;
	printf("  trailer: last entry %u, largest free %u, type %u%s\n",
	    ADVFS_R32(tr.lastEntry_offset), ADVFS_R32(tr.largestFreeSpace),
	    ADVFS_R32(tr.pageType),
	    advfs_dir_block_validate(&tr) == ADVFS_E_OK ? "" : " DAMAGED");
	return ret;
}

static int
show_sbm(struct db *db, uint32_t blk, const uint8_t *page)
{
	advfs_sbm_page_t pg;
	uint32_t vd, first = 0, p, b, from = 0, at, x = 0;
	const advfs_volume_t *v = advfs_dom_vol(&db->dom, db->vd);
	bool set, prev = false;

	memcpy(&pg, page, sizeof(pg));
	for (p = 0; p < v->rsv[ADVFS_RSV_SBM].npages; p++) {
		if (advfs_map_find(&v->rsv[ADVFS_RSV_SBM], p, &vd, &at) &&
		    at == blk)
			first = p * ADVFS_SBM_BITS;
	}
	for (b = 0; b < ADVFS_SBM_WORDS; b++)
		x ^= ADVFS_R32(pg.map[b]);
	/* The kernel module does not keep it, so this is no damage */
	printf("  sequence %u, xor %08x (computed %08x)%s\n",
	    ADVFS_R32(pg.lgSqNm), ADVFS_R32(pg.xor_val), x,
	    x == ADVFS_R32(pg.xor_val) ? "" : " not current");
	for (b = 0; b <= ADVFS_SBM_BITS; b++) {
		set = b < ADVFS_SBM_BITS &&
		    ((ADVFS_R32(pg.map[b / 32U]) >> (b % 32U)) & 1U);
		if (set && !prev)
			from = b;
		if (!set && prev)
			printf("  allocated %u-%u\n", first + from,
			    first + b - 1U);
		prev = set;
	}
	return 0;
}

int
show_log(struct db *db, uint32_t blk, const uint8_t *page)
{
	const advfs_log_rec_hdr_t *rec;
	advfs_log_iter_t it;
	advfs_log_pg_t pg;
	int rc;

	(void)db;
	(void)blk;
	memcpy(&pg, page, sizeof(pg));
	rc = advfs_log_header_validate(&pg.hdr);
	printf("  lsn %u, type %u, %s, last record %d%s\n",
	    ADVFS_R32(pg.hdr.thisPageLSN.num), ADVFS_R32(pg.hdr.pgType),
	    ADVFS_R16(pg.hdr.pgSafe) == ADVFS_LOG_CLEAN ? "safe" : "not safe",
	    (int)(int16_t)ADVFS_R16((uint16_t)pg.hdr.curLastRec),
	    rc == ADVFS_E_OK ? "" : " DAMAGED");
	if (rc != ADVFS_E_OK)
		return EX_BAD;
	/* The first word of each sector is the LSN on the disk */
	(void)advfs_jrnl_decode(page, &pg);
	advfs_log_iter_init(&it, &pg);
	while ((rec = advfs_log_iter_next(&it)) != NULL)
		printf("  record lsn %u, %u words\n", ADVFS_R32(rec->lsn.num),
		    ADVFS_R32(rec->wordCnt));
	return 0;
}

static int
show_super(struct db *db, uint32_t blk, const uint8_t *page)
{
	advfs_domain_root_t dr;
	uint32_t magic;
	int rc;

	(void)db;
	(void)blk;
	memcpy(&dr, page, sizeof(dr));
	memcpy(&magic, page + MSFS_MAGIC_OFFSET, sizeof(magic));
	rc = advfs_domain_root_validate(&dr);
	printf("  magic %08x at %u%s\n", ADVFS_R32(magic), MSFS_MAGIC_OFFSET,
	    ADVFS_R32(magic) == MSFS_MAGIC ? "" : " WRONG");
	printf("  domain root: magic %08x, version %u, RBMT %u, volumes %u, "
	    "crc %08x (computed %08x)\n", ADVFS_R32(dr.magic),
	    ADVFS_R32(dr.ods_version), ADVFS_R32(dr.rbmt_blk),
	    ADVFS_R32(dr.vd_count), ADVFS_R32(dr.crc32c),
	    advfs_crc32c(&dr, offsetof(advfs_domain_root_t, crc32c)));
	return ADVFS_R32(magic) == MSFS_MAGIC && (rc == ADVFS_E_OK ||
	    rc == ADVFS_E_LEGACY_IMAGE) ? 0 : EX_BAD;
}

static const struct {
	const char	*name;
	int		(*fn)(struct db *db, uint32_t blk, const uint8_t *pg);
} views[] = {
	{ "bmt",	show_bmt },
	{ "tagdir",	show_tagdir },
	{ "dir",	show_dir },
	{ "sbm",	show_sbm },
	{ "log",	show_log },
	{ "super",	show_super },
};

static int
cmd_block(struct db *db)
{
	uint8_t page[ADVFS_PGSZ];
	uint32_t blk;
	size_t i;

	if (!num_arg(db->argv[0], "block number", &blk))
		return EX_USE;
	if (db->argc != 1 && (db->argc != 3 ||
	    strcmp(db->argv[1], "as") != 0)) {
		(void)fail("block <n> [as <type>]");
		return EX_USE;
	}
	for (i = 0; db->argc == 3 && i < ARRAY_LEN(views); i++) {
		if (strcmp(db->argv[2], views[i].name) == 0)
			break;
	}
	if (db->argc == 3 && i == ARRAY_LEN(views)) {
		(void)fail("types: bmt, tagdir, dir, sbm, log, super");
		return EX_USE;
	}
	if (advfs_dom_read(&db->dom, db->vd, blk, page) != ADVFS_E_OK)
		return fail("volume %u: block %u cannot be read", db->vd, blk);
	printf("Block %u (byte offset 0x%llX)%s%s:\n", blk,
	    (unsigned long long)blk * ADVFS_PGSZ, db->argc == 3 ? " as " : "",
	    db->argc == 3 ? db->argv[2] : "");
	if (db->argc == 3)
		return views[i].fn(db, blk, page);
	hex_dump(page);
	return 0;
}

/* What a block is used for */
/* The names of the files that have a mark in the array arg */
static void
print_owner(struct walk *w, const advfs_dirent_t *de)
{
	uint8_t *hit = w->arg;

	if (de->tag.num >= ntags(w->db) || !hit[de->tag.num] || w->stale)
		return;
	w->arg = NULL;		/* there can be several: say which one */
	print_found(w, de);
	w->arg = hit;
}

bool
print_paths(struct db *db, uint8_t *hit)
{
	struct walk w;

	if (!walk_tree(db, &w, print_owner, hit))
		return false;
	walk_free(&w);
	return true;
}

static int
cmd_owner(struct db *db)
{
	const advfs_volume_t *v = advfs_dom_vol(&db->dom, db->vd);
	uint32_t blk, r, i, num, n = 0, nhit = 0;
	uint8_t *hits;
	int ret = 0;
	advfs_sbm_page_t pg;
	advfs_file_t f;
	bool alloc;

	if (!num_arg(db->argv[0], "block number", &blk))
		return EX_USE;
	if (blk >= v->pgs)
		return fail("volume %u has %u blocks", v->vd, v->pgs);
	if (!rsv_page(db, v->vd, ADVFS_RSV_SBM, blk / ADVFS_SBM_BITS, &pg))
		return EX_BAD;
	i = blk % ADVFS_SBM_BITS;
	alloc = (ADVFS_R32(pg.map[i / 32U]) >> (i % 32U)) & 1U;
	printf("Volume %u block %u: %s\n", v->vd, blk, alloc ? "allocated" :
	    "free");
	if (blk == MSFS_FAKE_SB_BLK) {
		printf("  superblock\n");
		n++;
	}
	for (r = 0; r < ADVFS_NRSV; r++) {
		const advfs_map_t *m = &v->rsv[r];

		for (i = 0; i < m->nrun; i++) {
			const advfs_run_t *x = &m->run[i];

			if (x->blk == ADVFS_XTNT_TERM || blk < x->blk ||
			    blk - x->blk >= x->cnt)
				continue;
			printf("  page %u of the %s\n",
			    x->page + blk - x->blk, rsv_name[r]);
			n++;
		}
	}
	hits = calloc(ntags(db) + 1U, 1);
	if (hits == NULL)
		return fail("not enough memory");
	for (num = ADVFS_TAG_ROOT; num < ntags(db); num++) {
		if (!next_file(db, num, &f))
			continue;
		for (i = 0; i < f.map.nrun; i++) {
			const advfs_run_t *x = &f.map.run[i];

			if (x->blk == ADVFS_XTNT_TERM || x->vd != v->vd ||
			    blk < x->blk || blk - x->blk >= x->cnt)
				continue;
			printf("  page %u of tag %u (%s)\n",
			    x->page + blk - x->blk, num,
			    type_name(f.attr.mode));
			n++;
			nhit += num != ADVFS_TAG_ROOT;
			hits[num] = 1;
		}
		advfs_file_close(&f);
	}
	if (ntags(db) > ADVFS_TAG_ROOT && hits[ADVFS_TAG_ROOT])
		printf("  /\n");
	if (nhit > 0 && !print_paths(db, hits))
		ret = EX_BAD;
	free(hits);
	if (n == 0)
		printf("  no owner\n");
	return n > 1 || (n == 1 && !alloc) ? EX_BAD : ret;
}

/* ------------------------------------------------------------------ */
/* frag, orphans                                                      */
/* ------------------------------------------------------------------ */

static int
cmd_frag(struct db *db)
{
	uint32_t num, i, runs, nfiles = 0, nfrag = 0, nfree, nrun, longest;
	uint32_t hist[32];
	uint64_t blocks = 0, extents = 0;
	advfs_file_t f;

	for (num = ADVFS_TAG_ROOT; num < ntags(db); num++) {
		if (!next_file(db, num, &f))
			continue;
		/* A hole does not make a file fragmented */
		for (i = runs = 0; i < f.map.nrun; i++)
			runs += f.map.run[i].blk != ADVFS_XTNT_TERM;
		if (runs > 0) {
			nfiles++;
			extents += runs;
			blocks += f.map.nblks;
		}
		if (runs > 1) {
			nfrag++;
			printf("  tag %-8u %7u blocks in %5u extents, %u "
			    "mcells\n", num, f.map.nblks, runs, f.map.ncell);
		}
		advfs_file_close(&f);
	}
	printf("%u files with blocks, %u in more than one extent\n", nfiles,
	    nfrag);
	if (nfiles > 0)
		printf("%.2f extents for each file, %.1f blocks for each "
		    "extent\n", (double)extents / nfiles,
		    (double)blocks / (double)extents);
	for (i = 0; i < db->dom.nvol; i++) {
		const advfs_volume_t *v = &db->dom.vol[i];
		uint32_t k;

		memset(hist, 0, sizeof(hist));
		if (!free_space(db, v, &nfree, &nrun, &longest, hist))
			return EX_BAD;
		printf("Volume %u: %u free blocks in %u areas, the longest "
		    "has %u\n", v->vd, nfree, nrun, longest);
		for (k = 0; k < 32U; k++) {
			if (hist[k] > 0)
				printf("  areas from %10lu blocks: %5.1f%% of "
				    "the free space\n", 1UL << k,
				    100.0 * hist[k] / nfree);
		}
	}
	return 0;
}

static int
cmd_orphans(struct db *db)
{
	uint32_t num, n = 0;
	advfs_file_t f;
	struct walk w;

	if (!walk_tree(db, &w, NULL, NULL))
		return EX_BAD;
	for (num = ADVFS_TAG_ROOT; num < ntags(db); num++) {
		if (w.names[num] > 0 || !next_file(db, num, &f))
			continue;
		printf("  tag %-8u %-10s nlink %u size %lld blocks %u\n", num,
		    type_name(f.attr.mode), f.attr.nlink,
		    (long long)f.attr.size, f.map.nblks);
		advfs_file_close(&f);
		n++;
	}
	walk_free(&w);
	printf("%u files cannot be reached from the root directory\n", n);
	return n > 0 ? EX_BAD : 0;
}

/* ------------------------------------------------------------------ */
/* log                                                                */
/* ------------------------------------------------------------------ */

/* After a replay: so that the old records are never replayed again */
static int
reset_log(struct db *db)
{
	int rc = advfs_jrnl_reset(&db->dom, false);

	if (rc == ADVFS_E_CORRUPT)
		printf("The old records are left in the journal: it has a "
		    "page with other data.\n");
	else if (rc != ADVFS_E_OK)
		return fail("the journal is replayed, but its old records "
		    "cannot be cleared");
	return 0;
}

static int
cmd_log(struct db *db)
{
	bool replay = false, dry = false;
	advfs_replay_t rr;
	advfs_jrnl_t j;
	uint32_t n = 0;
	int i, rc, ret = 0;

	for (i = 0; i < db->argc; i++) {
		if (i == 0 && strcmp(db->argv[i], "replay") == 0) {
			replay = true;
		} else if (replay && strcmp(db->argv[i], "--dry-run") == 0) {
			dry = true;
		} else {
			(void)fail("log [replay [--dry-run]]");
			return EX_USE;
		}
	}
	if (replay && !dry && !db->rw) {
		(void)fail("log replay needs --rw or --dry-run");
		return EX_USE;
	}
	rc = advfs_jrnl_load(&db->dom, &j, !replay);
	if (rc != ADVFS_E_OK) {
		advfs_jrnl_free(&j);
		return fail("there is no usable journal");
	}
	printf("Journal: %u pages, %u with records, lsn up to %u, %s\n",
	    j.npages, j.nvalid, j.highest - j.bias, j.clean ? "clean" :
	    "needs replay");
	if (j.njunk > 0)
		printf("%u pages are damaged\n", j.njunk);
	if (!replay) {
		advfs_jrnl_print(&j, stdout);
	} else if (j.empty && j.njunk + j.ntorn > 0) {
		ret = fail("nothing in the journal can be read");
	} else if (!j.clean && !dry &&
	    advfs_dom_foreign(&db->dom, false) != NULL) {
		ret = fail("%s is not a volume of the same domain, or its "
		    "superblock is damaged",
		    advfs_dom_foreign(&db->dom, false)->path);
	} else if (!j.clean && !dry && !advfs_dom_complete(&db->dom)) {
		ret = fail("give all volumes of the domain");
	} else if (!j.clean && !dry && j.njunk > 0) {
		/* What was on them would be lost for good */
		ret = fail("nothing is written; fsck_advfs -y goes on "
		    "without these pages");
	} else if (!j.clean) {
		advfs_jrnl_print(&j, stdout);
		rc = advfs_jrnl_replay(&db->dom, &j, 0, &rr, stdout);
		printf("%u transactions with %u records replayed, %u records "
		    "undone, %u failed; %u blocks change\n", rr.ntxn, rr.nrec,
		    rr.nundo, rr.nfail, db->dom.nchanged);
		if (rc == ADVFS_E_OK && rr.nfail == 0)
			rc = advfs_jrnl_orphans(&db->dom, &n);
		if (rc == ADVFS_E_OK && rr.nfail == 0)
			rc = n > 0 ? advfs_jrnl_keep(&db->dom, &j) :
			    advfs_jrnl_clear(&db->dom, &j);
		if (n > 0)
			printf("%u files were deleted while they were in "
			    "use: the next mount or fsck_advfs -p frees "
			    "them\n", n);
		if (rc != ADVFS_E_OK || rr.nfail > 0)
			ret = fail("the replay failed, nothing is written");
		else if (dry && j.njunk > 0)
			ret = fail("a replay writes nothing because of the "
			    "damaged pages");
		else if (!dry && advfs_dom_commit(&db->dom) != ADVFS_E_OK)
			ret = fail("writing failed");
		else if (!dry)
			ret = reset_log(db);
	}
	advfs_jrnl_free(&j);
	return ret;
}

/* ------------------------------------------------------------------ */
/* export                                                             */
/* ------------------------------------------------------------------ */

/* Bytes above 127 are written as the character with that number */
static void
json_str(const char *s, uint32_t len)
{
	uint32_t i;

	putchar('"');
	for (i = 0; i < len; i++) {
		uint8_t c = (uint8_t)s[i];

		if (c == '"' || c == '\\')
			printf("\\%c", c);
		else if (c < 0x20 || c >= 0x7f)
			printf("\\u%04x", c);
		else
			putchar(c);
	}
	putchar('"');
}

static int
json_name(const advfs_dirent_t *de, void *arg)
{
	uint32_t *n = arg;

	printf("%s\n      {\"name\": ", (*n)++ > 0 ? "," : "");
	json_str(de->name, de->namelen);
	printf(", \"tag\": %u, \"seq\": %u}", de->tag.num, de->tag.seq);
	return 0;
}

/* The values are in hex.  False if some are damaged. */
static bool
json_props(struct db *db, const advfs_file_t *f)
{
	advfs_props_t p;
	uint32_t i, k, n = 0;
	bool ok;

	if (advfs_props_load(&db->dom, f, &p) != ADVFS_E_OK)
		return false;
	ok = p.why == NULL;
	for (i = 0; i < p.nprop; i++) {
		if (p.prop[i].bad != NULL) {
			ok = false;
			continue;
		}
		printf("%s{\"name\": ", n++ > 0 ? ", " : ", \"xattrs\": [");
		json_str(p.prop[i].name, p.prop[i].namelen);
		printf(", \"value\": \"");
		for (k = 0; k < p.prop[i].valuelen; k++)
			printf("%02x", p.prop[i].value[k]);
		printf("\"}");
	}
	if (n > 0)
		printf("]");
	advfs_props_free(&p);
	return ok;
}

static int
cmd_export(struct db *db)
{
	const advfs_fileset_entry_t *fs;
	uint32_t i, r, num, n = 0, k, bad;
	advfs_file_t f;
	bool damaged;

	if (strcmp(db->argv[0], "json") != 0) {
		(void)fail("export json");
		return EX_USE;
	}
	printf("{\n  \"volumes\": [");
	for (i = 0; i < db->dom.nvol; i++) {
		const advfs_volume_t *v = &db->dom.vol[i];

		printf("%s\n    {\"index\": %u, \"blocks\": %u, "
		    "\"block_size\": %u, \"metadata\": [", i > 0 ? "," : "",
		    v->vd, v->pgs, ADVFS_PGSZ);
		for (r = k = 0; r < ADVFS_NRSV; r++) {
			const advfs_map_t *m = &v->rsv[r];
			uint32_t x;

			for (x = 0; x < m->nrun; x++) {
				if (m->run[x].blk == ADVFS_XTNT_TERM)
					continue;
				printf("%s\n      {\"what\": \"%s\", \"page\": "
				    "%u, \"block\": %u, \"count\": %u}",
				    k++ > 0 ? "," : "", rsv_name[r],
				    m->run[x].page, m->run[x].blk,
				    m->run[x].cnt);
			}
		}
		printf("]}");
	}
	printf("],\n  \"fileset\": ");
	if (advfs_file_open(&db->dom, ADVFS_TAG_FILESET, &f) == ADVFS_E_OK &&
	    (fs = advfs_rec_find(&f.mc, ADVFS_BSR_BFS_ATTR, sizeof(*fs),
	    NULL)) != NULL) {
		for (i = 0; i < ADVFS_BFS_NAME_SZ && fs->setName[i]; i++)
			;
		json_str(fs->setName, i);
	} else {
		printf("null");
	}
	advfs_file_close(&f);
	printf(",\n  \"files\": [");
	for (num = ADVFS_TAG_ROOT; num < ntags(db); num++) {
		if (!next_file(db, num, &f))
			continue;
		printf("%s\n    {\"tag\": %u, \"seq\": %u, \"type\": \"%s\", "
		    "\"mode\": %u, \"uid\": %u, \"gid\": %u, \"nlink\": %u, "
		    "\"flags\": %u, \"parent\": %u, \"size\": %lld, "
		    "\"mtime\": %lld, "
		    "\"extents\": [",
		    n++ > 0 ? "," : "", num, f.tag.seq,
		    type_name(f.attr.mode), f.attr.mode & 07777U, f.attr.uid,
		    f.attr.gid, f.attr.nlink, f.attr.flags,
		    f.attr.dir.num, (long long)f.attr.size, (long long)f.attr.mtime);
		for (i = k = 0; i < f.map.nrun; i++) {
			const advfs_run_t *x = &f.map.run[i];

			if (x->blk != ADVFS_XTNT_TERM)
				printf("%s{\"page\": %u, \"volume\": %u, "
				    "\"block\": %u, \"count\": %u}",
				    k++ > 0 ? ", " : "", x->page, x->vd,
				    x->blk, x->cnt);
		}
		printf("]");
		damaged = !json_props(db, &f) || f.map.err != ADVFS_MAP_OK;
		if (is_dir(&f)) {
			k = 0;
			printf(", \"entries\": [");
			(void)advfs_dir_walk(&db->dom, &f, json_name, &k,
			    &bad);
			printf("]");
			damaged = damaged || bad > 0;
		}
		if (damaged) {
			printf(", \"damaged\": true");
			db->damaged = true;
		}
		printf("}");
		advfs_file_close(&f);
	}
	printf("]\n}\n");
	return 0;
}

/* ------------------------------------------------------------------ */
/* Changes                                                            */
/* ------------------------------------------------------------------ */

/* Changes are lost, or worse, if a mount replays the journal after them */
static int
may_write(struct db *db)
{
	const advfs_volume_t *v;
	advfs_jrnl_t j;
	bool clean;
	int rc;

	if (!db->rw) {
		(void)fail("this needs --rw");
		return EX_USE;
	}
	v = advfs_dom_foreign(&db->dom, false);
	if (v != NULL)
		return fail("%s is not a volume of the same domain, or its "
		    "superblock is damaged", v->path);
	rc = advfs_jrnl_load(&db->dom, &j, false);
	/* With a damaged map there is no journal that could be replayed */
	clean = rc == ADVFS_E_CORRUPT || (rc == ADVFS_E_OK && j.clean);
	advfs_jrnl_free(&j);
	if (rc != ADVFS_E_OK && rc != ADVFS_E_CORRUPT)
		return fail("the journal cannot be read");
	if (!clean)
		return fail("the journal needs replay: do \"log replay\" or "
		    "\"fsck_advfs -p\" first");
	return 0;
}

static bool
parse_i64(const char *s, int64_t *val)
{
	unsigned long long v = 0;
	bool oct = s[0] == '0', neg = s[0] == '-';
	const char *p = neg ? s + 1 : s;
	char *end;

	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		if (!isxdigit((unsigned char)s[2]) || strlen(s) > 18U)
			return false;
		v = strtoull(s, &end, 16);
		if (*end != '\0' || v > INT64_MAX)
			return false;
		*val = (int64_t)v;
		return true;
	}
	if (*p == '\0')
		return false;
	for (; *p != '\0'; p++) {
		if (*p < '0' || *p > (oct ? '7' : '9') || v > INT64_MAX / 10)
			return false;
		v = v * (oct ? 8U : 10U) + (unsigned)(*p - '0');
	}
	if (v > INT64_MAX)
		return false;
	*val = neg ? -(int64_t)v : (int64_t)v;
	return true;
}

static int
cmd_repair(struct db *db)
{
	static const struct {
		const char	*name;
		size_t		 off;
		size_t		 sz;
	} fields[] = {
#define FIELD(n, m)	{ n, offsetof(advfs_fs_stat_t, m), \
			  sizeof(((advfs_fs_stat_t *)0)->m) }
		FIELD("mode", advfs_st_mode),
		FIELD("uid", advfs_st_uid),
		FIELD("gid", advfs_st_gid),
		FIELD("rdev", advfs_st_rdev),
		FIELD("nlink", advfs_st_nlink),
		FIELD("flags", advfs_st_flags),
		FIELD("parent", dir_tag.num),
		FIELD("size", advfs_st_size),
		FIELD("atime", advfs_st_atime),
		FIELD("mtime", advfs_st_mtime),
		FIELD("ctime", advfs_st_ctime),
#undef FIELD
	};
	advfs_bmt_page_t pg;
	uint8_t *st;
	advfs_file_t f;
	int64_t val;
	uint32_t num, v32;
	uint64_t v64;
	size_t i;
	int rc;

	if (strcmp(db->argv[0], "tag") != 0) {
		(void)fail("repair tag <n> <field> <value>");
		return EX_USE;
	}
	if (!num_arg(db->argv[1], "tag", &num))
		return EX_USE;
	for (i = 0; i < ARRAY_LEN(fields); i++) {
		if (strcmp(db->argv[2], fields[i].name) == 0)
			break;
	}
	if (i == ARRAY_LEN(fields)) {
		(void)fail("fields: mode, uid, gid, rdev, nlink, flags, "
		    "parent, size, atime, mtime, ctime");
		return EX_USE;
	}
	if (!parse_i64(db->argv[3], &val) ||
	    (fields[i].sz == 4U && (val < 0 || val > UINT32_MAX)) ||
	    (strcmp(fields[i].name, "size") == 0 && val < 0)) {
		(void)fail("%s: \"%s\" is not a possible value",
		    fields[i].name, db->argv[3]);
		return EX_USE;
	}
	rc = may_write(db);
	if (rc != 0)
		return rc;
	if (advfs_file_open(&db->dom, num, &f) != ADVFS_E_OK)
		return fail("tag %u is not in use or has no valid mcell", num);
	advfs_file_close(&f);
	if (!rsv_page(db, f.cell.vd, ADVFS_RSV_BMT, f.cell.page, &pg))
		return EX_BAD;
	st = advfs_rec_find(&pg.bsMCA[f.cell.cell], ADVFS_BMTR_FS_STAT,
	    sizeof(advfs_fs_stat_t), NULL);
	if (st == NULL)
		return fail("tag %u has no attributes", num);
	if (fields[i].sz == 4U) {
		memcpy(&v32, st + fields[i].off, 4);
		/* As with chmod, permissions alone leave the type as it is */
		if (strcmp(fields[i].name, "mode") == 0 && val <= 07777)
			val |= ADVFS_R32(v32) & S_IFMT;
		printf("tag %u: %s was %u (0%o), is now %lld (0%llo)\n", num,
		    fields[i].name, ADVFS_R32(v32), ADVFS_R32(v32),
		    (long long)val, (unsigned long long)val);
		v32 = ADVFS_W32((uint32_t)val);
		memcpy(st + fields[i].off, &v32, 4);
	} else {
		memcpy(&v64, st + fields[i].off, 8);
		printf("tag %u: %s was %lld, is now %lld\n", num,
		    fields[i].name, (long long)ADVFS_R64(v64),
		    (long long)val);
		v64 = ADVFS_W64((uint64_t)val);
		memcpy(st + fields[i].off, &v64, 8);
	}
	if (advfs_rsv_write(&db->dom, f.cell.vd, ADVFS_RSV_BMT, f.cell.page,
	    &pg) != ADVFS_E_OK || advfs_dom_commit(&db->dom) != ADVFS_E_OK)
		return fail("writing failed");
	return 0;
}

/* Write bytes to a block, to repair or to damage it by hand */
static int
cmd_poke(struct db *db)
{
	uint8_t page[ADVFS_PGSZ];
	const char *hex = db->argv[2];
	uint32_t blk, off, i, n = (uint32_t)strlen(hex) / 2U;
	unsigned int v;
	int rc;

	if (!num_arg(db->argv[0], "block number", &blk) ||
	    !num_arg(db->argv[1], "offset", &off))
		return EX_USE;
	if (n == 0 || strlen(hex) % 2U != 0 ||
	    strspn(hex, "0123456789abcdefABCDEF") != strlen(hex) ||
	    off >= ADVFS_PGSZ || n > ADVFS_PGSZ - off) {
		(void)fail("poke <block> <offset> <hex bytes>, inside of the "
		    "block");
		return EX_USE;
	}
	if (!db->rw) {
		(void)fail("this needs --rw");
		return EX_USE;
	}
	if (advfs_dom_read(&db->dom, db->vd, blk, page) != ADVFS_E_OK)
		return fail("volume %u: block %u cannot be read", db->vd, blk);
	printf("block %u offset %u was ", blk, off);
	for (i = 0; i < n; i++) {
		printf("%02x", page[off + i]);
		if (sscanf(hex + 2U * i, "%2x", &v) != 1)
			return EX_USE;
		page[off + i] = (uint8_t)v;
	}
	printf("\n");
	rc = advfs_dom_write(&db->dom, db->vd, blk, page);
	if (rc != ADVFS_E_OK || advfs_dom_commit(&db->dom) != ADVFS_E_OK)
		return fail("writing failed");
	return 0;
}

/* Images to send to others.  The files' data is not in them. */
static int
cmd_metadump(struct db *db)
{
	bool plain = false, log_too = false;
	int first, rc;

	for (first = 0; first < db->argc; first++) {
		if (strcmp(db->argv[first], "-n") == 0)
			plain = true;
		else if (strcmp(db->argv[first], "-l") == 0)
			log_too = true;
		else
			break;
	}
	if (log_too && !db->dom.tru64)
		return fail("-l is only for volumes made by Tru64 UNIX");
	if (log_too && !plain)
		return fail("-l only works with -n: the log has names");

	if (db->argc - first != (int)db->dom.nvol)
		return fail("give an image for each volume, in the same "
		    "order");
	if (log_too)
		printf("WARNING: the log is copied, too.  It can have contents "
		    "of files.\n");
	if (db->dom.tru64)
		rc = advfs_metadump_t64(&db->dom, &db->argv[first], !plain,
		    log_too, stdout);
	else
		rc = advfs_metadump(&db->dom, &db->argv[first], !plain,
		    stdout);
	if (rc != ADVFS_E_OK && rc != ADVFS_E_CORRUPT)
		return EX_BAD;
	printf(plain ? "The names of all files, targets of links and extended "
	    "attributes are in it.\n" : "Names are scrambled, but their "
	    "lengths, dots, sizes, times and owners are as they were.\n");
	return rc == ADVFS_E_OK ? 0 : EX_BAD;
}

static int
cmd_salvage(struct db *db)
{
	return advfs_salvage(&db->dom, db->argv[0], 0, stdout) ==
	    ADVFS_E_OK ? 0 : EX_BAD;
}

/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */

static const struct {
	const char	*name;
	int		 min, max;	/* number of arguments */
	int		(*fn)(struct db *db);
	int		(*t64)(struct db *db);	/* NULL: not for Tru64 */
	enum { NONE, DOMAIN, FILESET } needs;	/* what is open for t64 */
	const char	*args;
	const char	*help;
} cmds[] = {
	{ "verify", 0, 0, cmd_verify, t64_verify, NONE,
	    "", "check everything, like fsck -n" },
	{ "domain", 0, 0, cmd_domain, t64_domain, DOMAIN,
	    "", "identity and attributes" },
	{ "volumes", 0, 0, cmd_volumes, t64_volumes, DOMAIN,
	    "", "volumes and their metadata" },
	{ "fileset", 0, 0, cmd_fileset, t64_fileset, DOMAIN,
	    "", "the fileset" },
	{ "ls", 0, 2, cmd_ls, cmd_ls, FILESET,
	    "[-l] [file]", "list a directory" },
	{ "dir", 1, 1, cmd_dir, cmd_dir, FILESET,
	    "<tag>", "list a directory by tag" },
	{ "stat", 1, 1, cmd_stat, cmd_stat, FILESET,
	    "<file>", "attributes and extents" },
	{ "cat", 1, 1, cmd_cat, cmd_cat, FILESET,
	    "<file>", "write the content to stdout" },
	{ "tag", 1, 1, cmd_tag, t64_tag, FILESET,
	    "<tag|file>", "tag, mcells and records" },
	{ "names", 0, 1, cmd_names, cmd_names, FILESET,
	    "[tag]", "all paths, or those of a tag" },
	{ "block", 1, 3, cmd_block, t64_block, DOMAIN,
	    "<n> [as <type>]",
	    "show a block; bmt, tagdir, dir, sbm, log, super; "
	    "on Tru64\n    also frag, index" },
	{ "owner", 1, 1, cmd_owner, t64_owner, DOMAIN,
	    "<n>", "what a block is used for" },
	{ "frag", 0, 0, cmd_frag, NULL, NONE,
	    "", "fragmentation of files and space" },
	{ "orphans", 0, 0, cmd_orphans, cmd_orphans, FILESET,
	    "", "files without a path" },
	{ "log", 0, 2, cmd_log, NULL, NONE,
	    "[replay [--dry-run]]",
	    "show or replay the journal" },
	{ "export", 1, 1, cmd_export, NULL, NONE,
	    "json", "all metadata as JSON" },
	{ "metadump", 1, ADVFS_MAX_VDI + 2, cmd_metadump, cmd_metadump, NONE,
	    "[-n [-l]] <image>...",
	    "copy the metadata; -n: real names, -l: log of Tru64" },
	{ "salvage", 1, 1, cmd_salvage, cmd_salvage, NONE,
	    "<dir>", "copy all files to dir" },
	{ "repair", 4, 4, cmd_repair, NULL, NONE,
	    "tag <n> <field> <value>",
	    "set an attribute (--rw)" },
	{ "poke", 3, 3, cmd_poke, NULL, NONE,
	    "<n> <offset> <hex>",
	    "write bytes to a block (--rw)" },
};

static int
usage(void)
{
	size_t i;

	fprintf(stderr, "usage: advfsdb [-r] [-V volume]... [-v index] "
	    "[-s fileset] [--rw]\n               <volume> <command> [args]\n"
	    "  -r         replay the journal in memory first\n"
	    "  -V volume  another volume of the domain\n"
	    "  -v index   the volume that block numbers are on (1)\n"
	    "  -s fileset a fileset by name or \"#<tag>\", only for "
	    "volumes of Tru64\n"
	    "  --rw       allow commands that write\n"
	    "A file is a path or \"#<tag>\".  Commands:\n");
	for (i = 0; i < ARRAY_LEN(cmds); i++)
		fprintf(stderr, "  %-8s %-24s %s\n", cmds[i].name,
		    cmds[i].args, cmds[i].help);
	return EX_USE;
}

static int
replay_first(struct db *db)
{
	advfs_replay_t rr;
	advfs_jrnl_t j;
	int rc, ret = 0;

	rc = advfs_jrnl_load(&db->dom, &j, false);
	if (rc != ADVFS_E_OK)
		ret = fail("there is no usable journal");
	else if (!j.clean && (advfs_jrnl_replay(&db->dom, &j, 0, &rr,
	    stderr) != ADVFS_E_OK || rr.nfail > 0))
		ret = fail("the journal cannot be replayed");
	advfs_jrnl_free(&j);
	return ret;
}

/* A command for volumes made by Tru64 UNIX */
static int
run_tru64(struct db *db, size_t c, bool replay)
{
	int ret = 0;

	if (cmds[c].t64 == NULL) {
		(void)fail("%s does not work with volumes made by Tru64 UNIX",
		    cmds[c].name);
		return EX_USE;
	}
	if (cmds[c].needs == NONE) {
		if (replay || db->set_arg != NULL) {
			(void)fail("%s has no use for %s", cmds[c].name,
			    replay ? "-r" : "-s");
			return EX_USE;
		}
	} else {
		ret = t64_open(db, replay, cmds[c].needs == FILESET);
	}
	if (ret == 0)
		ret = cmds[c].t64(db);
	if (cmds[c].needs != NONE)
		advfs_t64_close(&db->t64);
	return ret;
}

int
main(int argc, char *argv[])
{
	char *paths[ADVFS_MAX_VDI];
	bool replay = false;
	struct db db;
	int npaths = 1, i, ret;
	size_t c;

	memset(&db, 0, sizeof(db));
	db.vd = 1;
	for (i = 1; i < argc && argv[i][0] == '-'; i++) {
		if (strcmp(argv[i], "--rw") == 0) {
			db.rw = true;
		} else if (strcmp(argv[i], "-r") == 0) {
			replay = true;
		} else if (strcmp(argv[i], "-V") == 0 && i + 1 < argc &&
		    npaths < ADVFS_MAX_VDI) {
			paths[npaths++] = argv[++i];
		} else if (strcmp(argv[i], "-v") == 0 && i + 1 < argc) {
			if (!num_arg(argv[++i], "volume index", &db.vd))
				return EX_USE;
		} else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
			db.set_arg = argv[++i];
		} else {
			return usage();
		}
	}
	if (i + 1 >= argc)
		return usage();
	paths[0] = argv[i++];
	for (c = 0; c < ARRAY_LEN(cmds); c++) {
		if (strcmp(argv[i], cmds[c].name) == 0)
			break;
	}
	db.argc = argc - i - 1;
	db.argv = argv + i + 1;
	if (c == ARRAY_LEN(cmds)) {
		(void)fail("unknown command \"%s\"", argv[i]);
		return usage();
	}
	if (db.argc < cmds[c].min || db.argc > cmds[c].max) {
		(void)fail("%s %s", cmds[c].name, cmds[c].args);
		return EX_USE;
	}
	if (replay && db.rw) {
		(void)fail("-r is not for --rw: use \"log replay\"");
		return EX_USE;
	}

	/* No message may go into the volume */
	if (!advfs_io_posix_std())
		return EX_USE;
	if (advfs_dom_open(&db.dom, paths, npaths, db.rw ? ADVFS_DOM_RW :
	    ADVFS_DOM_TRU64) != ADVFS_E_OK)
		return EX_USE;
	if (db.dom.tru64) {
		ret = run_tru64(&db, c, replay);
	} else if (db.set_arg != NULL) {
		(void)fail("-s is only for volumes made by Tru64 UNIX");
		ret = EX_USE;
	} else if (advfs_dom_vol(&db.dom, db.vd) == NULL) {
		(void)fail("there is no volume %u", db.vd);
		ret = EX_USE;
	} else {
		ret = replay ? replay_first(&db) : 0;
		advfs_src_own(&db.src, &db.dom);
		if (ret == 0)
			ret = cmds[c].fn(&db);
	}
	if (ret == 0 && db.damaged)
		ret = EX_BAD;
	advfs_dom_close(&db.dom);
	if (fflush(stdout) != 0 || ferror(stdout))
		ret = fail("writing to stdout failed");
	return ret;
}
