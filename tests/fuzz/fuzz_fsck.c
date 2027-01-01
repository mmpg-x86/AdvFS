/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_fsck.c -- damage the metadata of a volume at random and repair it.
 *
 * Usage: fuzz_fsck <first seed> <runs> <volume>...
 *
 * Each run damages a few places, replays the journal, makes the safe repairs
 * and then all of them, and checks the volume again, all in memory.  It fails
 * if
 *   - the safe repairs free an mcell or a block of a file that the damage did
 *     not touch, even if nothing leads to the file any more,
 *   - a repair that says it is complete leaves something behind,
 *   - repairs do not come to an end,
 *   - the journal is not clean after a repair, or the superblock of a volume
 *     is not one that the kernel module takes,
 *   - more runs than usual end with errors that have no repair, with a volume
 *     that cannot be repaired at all, or with the loss of a file that the
 *     damage did not touch.  See limit().
 *   - the checker crashes (build it with the sanitizers).
 * A single run prints what the checker says.  The image has to be clean and
 * is not changed.
 */

#include <sys/stat.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/ods_validate.h"
#include "advfs/advfs_errno.h"
#include "advfs_check.h"
#include "advfs_jrnl.h"
#include "advfs_props.h"

/* The checker takes milliseconds for one volume */
#define TIMEOUT		60U

static uint64_t rng;
static char cur[128];		/* the run, for died() */

/* The sanitizers print their report, and then died() the seed */
const char *__asan_default_options(void);
const char *__ubsan_default_options(void);

const char *
__asan_default_options(void)
{
	return "abort_on_error=1";
}

const char *
__ubsan_default_options(void)
{
	return "abort_on_error=1:print_stacktrace=1";
}

static void
died(int sig)
{
	ssize_t n = write(STDOUT_FILENO, cur, strlen(cur));

	(void)n;
	signal(sig, SIG_DFL);
	raise(sig);
}

static uint32_t
rnd(uint32_t n)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return n == 0 ? 0 : (uint32_t)(rng >> 16) % n;
}

/* All blocks with metadata */
static struct { uint32_t vd, blk; } *meta;
static uint32_t nmeta;

static void
add_meta(uint32_t vd, uint32_t blk)
{
	meta = realloc(meta, (nmeta + 1U) * sizeof(*meta));
	if (meta == NULL)
		abort();
	meta[nmeta].vd = vd;
	meta[nmeta++].blk = blk;
}

static void
find_meta(advfs_dom_t *dom)
{
	static const enum advfs_rsv files[] = {
		ADVFS_RSV_SBM, ADVFS_RSV_TAGDIR, ADVFS_RSV_BMT, ADVFS_RSV_LOG
	};
	advfs_file_t f;
	uint32_t i, p, v, vd, blk, num;

	for (v = 0; v < dom->nvol; v++) {
		const advfs_map_t *rsv = dom->vol[v].rsv;

		add_meta(dom->vol[v].vd, MSFS_FAKE_SB_BLK);
		add_meta(dom->vol[v].vd, MSFS_RESERVED_BLKS);
		for (i = 0; i < 4; i++) {
			for (p = 0; p < rsv[files[i]].npages && p < 24; p++)
				if (advfs_map_find(&rsv[files[i]], p, &vd,
				    &blk))
					add_meta(vd, blk);
		}
		/* The tag directory and the BMT are where it hurts */
		for (i = 0; i < 12; i++) {
			if (advfs_map_find(&rsv[ADVFS_RSV_TAGDIR], 0, &vd,
			    &blk))
				add_meta(vd, blk);
			if (advfs_map_find(&rsv[ADVFS_RSV_BMT], i / 4U, &vd,
			    &blk))
				add_meta(vd, blk);
		}
	}
	for (num = ADVFS_TAG_ROOT; num < dom->td_pages * ADVFS_TD_TAGS_PG;
	    num++) {
		if (advfs_file_open(dom, num, &f) != ADVFS_E_OK)
			continue;
		for (p = 0; (f.attr.mode & S_IFMT) == S_IFDIR &&
		    p < f.map.npages; p++)
			if (advfs_map_find(&f.map, p, &vd, &blk))
				add_meta(vd, blk);
		advfs_file_close(&f);
	}
}

static void
damage(advfs_dom_t *dom)
{
	static const uint32_t vals[] = { 0, 1, 2, 3, 0xffffffffU, 0x7fffffffU,
	    0x8000U, 0xffffU, 28, 1022, 160, 0x80000000U };
	uint8_t pg[ADVFS_PGSZ], other[ADVFS_PGSZ];
	uint32_t n = 1U + rnd(6), i, vd, blk, off, v, len, tries = 100;

	while (n-- > 0) {
		i = rnd(nmeta);
		vd = meta[i].vd;
		blk = meta[i].blk;
		if (advfs_dom_read(dom, vd, blk, pg) != ADVFS_E_OK)
			continue;
		/* Most of a page is often empty: look for something */
		for (len = 0; len < 64; len++) {
			off = rnd(ADVFS_PGSZ / 4U) * 4U;
			memcpy(&v, pg + off, 4);
			if (v != 0)
				break;
		}
		switch (rnd(8)) {
		case 0:
			pg[off] ^= (uint8_t)(1U << rnd(8));
			break;
		case 1:
			v = rnd(UINT32_MAX);
			memcpy(pg + off, &v, 4);
			break;
		case 2:
		case 3:
			memcpy(pg + off, &vals[rnd(12)], 4);
			break;
		case 4:
			v += rnd(5) - 2U;
			memcpy(pg + off, &v, 4);
			break;
		case 5:		/* a sector that was not written */
			memset(pg + (off & ~511U), 0, 512);
			break;
		case 6:		/* or went to the wrong place */
			i = rnd(nmeta);
			if (advfs_dom_read(dom, meta[i].vd, meta[i].blk,
			    other) != ADVFS_E_OK)
				continue;
			memcpy(pg + (off & ~511U), other + (off & ~511U), 512);
			break;
		default:	/* one structure in place of another */
			len = 4U + rnd(73) * 4U;
			v = rnd((ADVFS_PGSZ - len) / 4U) * 4U;
			if (off > ADVFS_PGSZ - len)
				off = ADVFS_PGSZ - len;
			memcpy(other, pg + v, len);
			memcpy(pg + off, other, len);
			break;
		}
		/* Zeros in place of zeros are no damage */
		if (advfs_dom_read(dom, vd, blk, other) == ADVFS_E_OK &&
		    memcmp(pg, other, sizeof(pg)) == 0 && tries-- > 0)
			n++;
		else
			(void)advfs_dom_write(dom, vd, blk, pg);
	}
}

/* A write to the wrong place, or none: all of a superblock is gone */
static void
damage_super(advfs_dom_t *dom)
{
	uint8_t pg[ADVFS_PGSZ];
	uint32_t i, k;

	if (rnd(32) != 0)
		return;
	i = rnd(dom->nvol);
	k = rnd(nmeta);
	if (rnd(2) == 0 || advfs_dom_read(dom, meta[k].vd, meta[k].blk, pg) !=
	    ADVFS_E_OK)
		memset(pg, 0, sizeof(pg));
	(void)advfs_dom_write(dom, dom->vol[i].vd, MSFS_FAKE_SB_BLK, pg);
}

/* Whether the kernel module takes the superblocks of all volumes */
static bool
supers_ok(advfs_dom_t *dom)
{
	advfs_domain_root_t dr, first;
	uint8_t pg[ADVFS_PGSZ];
	uint32_t i;

	if (advfs_dom_read(dom, 1, MSFS_FAKE_SB_BLK, pg) != ADVFS_E_OK)
		return false;
	memcpy(&first, pg, sizeof(first));
	for (i = 0; i < dom->nvol; i++) {
		if (advfs_dom_read(dom, dom->vol[i].vd, MSFS_FAKE_SB_BLK, pg) !=
		    ADVFS_E_OK)
			return false;
		memcpy(&dr, pg, sizeof(dr));
		if (advfs_domain_root_validate(&dr) != ADVFS_E_OK ||
		    memcmp(&dr.domain_uuid, &first.domain_uuid,
		    sizeof(dr.domain_uuid)) != 0)
			return false;
	}
	return true;
}

/*
 * The files of the undamaged volume: how much they have, and a checksum of
 * their mcells.  A file whose mcells are the same after the damage can still
 * be found, whatever happened to its tag and its names.
 */
static struct file {
	uint32_t	num;
	advfs_cell_ref_t cell;
	uint32_t	npages, nblks;
	uint32_t	sum;
	bool		intact;
	uint32_t	alloc;		/* blocks that are allocated */
	uint32_t	data;		/* file_data() before the damage */
} *files;
static uint32_t nfiles;

static uint32_t
file_alloc(advfs_dom_t *dom, const advfs_file_t *f)
{
	advfs_sbm_page_t pg;
	uint32_t i, b, vd = 0, page = UINT32_MAX, n = 0;

	for (i = 0; i < f->map.nrun; i++) {
		const advfs_run_t *r = &f->map.run[i];

		for (b = r->blk; r->blk != ADVFS_XTNT_TERM &&
		    b < r->blk + r->cnt; b++) {
			if (vd != r->vd || page != b / ADVFS_SBM_BITS) {
				vd = r->vd;
				page = b / ADVFS_SBM_BITS;
				if (advfs_rsv_read(dom, vd, ADVFS_RSV_SBM,
				    page, &pg) != ADVFS_E_OK)
					return 0;
			}
			n += (ADVFS_R32(pg.map[b % ADVFS_SBM_BITS / 32U]) >>
			    (b % 32U)) & 1U;
		}
	}
	return n;
}

/*
 * A checksum of what a file is, however its mcells are linked: the size, the
 * place of each page, whether that is allocated, and the extended attributes.
 * 0 if there is no such file.
 */
static uint32_t
file_data(advfs_dom_t *dom, uint32_t num)
{
	uint32_t w[4], sum = 1, p;
	uint32_t i, n;
	advfs_props_t props;
	advfs_file_t f;

	if (advfs_file_open(dom, num, &f) != ADVFS_E_OK)
		return 0;
	/* The size of a directory is only that of its map */
	w[0] = (f.attr.mode & S_IFMT) == S_IFDIR ? 0 : (uint32_t)f.attr.size;
	w[1] = f.attr.mode;
	w[2] = f.map.err;
	w[3] = file_alloc(dom, &f);
	for (p = 0;; p++) {
		w[0] = advfs_crc32c(w, sizeof(w)) ^ sum;
		sum = advfs_crc32c(w, sizeof(w));
		while (p < f.map.npages &&
		    !advfs_map_find(&f.map, p, &w[1], &w[2]))
			p++;
		if (p >= f.map.npages)
			break;
		w[3] = p;
	}
	if (advfs_props_load(dom, &f, &props) == ADVFS_E_OK) {
		for (i = 0; i < props.nprop; i++) {
			w[0] = sum;
			w[1] = advfs_crc32c(props.prop[i].name,
			    props.prop[i].namelen);
			n = props.prop[i].bad != NULL ? 0 :
			    props.prop[i].valuelen;
			w[2] = n > 0 ? advfs_crc32c(props.prop[i].value, n) :
			    0;
			w[3] = n;
			sum = advfs_crc32c(w, sizeof(w));
		}
		advfs_props_free(&props);
	}
	advfs_file_close(&f);
	return sum == 0 ? 1 : sum;
}

/* The file at c, with its checksum and allocated blocks.  False: none. */
static bool
file_get(advfs_dom_t *dom, const advfs_cell_ref_t *c, struct file *o)
{
	advfs_bmt_page_t pg;
	advfs_file_t f;
	uint32_t i, sums[2] = { 0, 0 };
	bool ok;

	if (advfs_file_open_cell(dom, c, &f) != ADVFS_E_OK)
		return false;
	ok = f.map.err == ADVFS_MAP_OK && f.has_attr;
	for (i = 0; i < f.map.ncell && ok; i++) {
		ok = advfs_rsv_read(dom, f.map.cell[i].vd, ADVFS_RSV_BMT,
		    f.map.cell[i].page, &pg) == ADVFS_E_OK;
		sums[1] = advfs_crc32c(&pg.bsMCA[f.map.cell[i].cell],
		    sizeof(pg.bsMCA[0]));
		sums[0] = advfs_crc32c(sums, sizeof(sums));
	}
	o->num = f.tag.num;
	o->cell = *c;
	o->npages = f.map.npages;
	o->nblks = f.map.nblks;
	o->sum = sums[0];
	o->alloc = file_alloc(dom, &f);
	advfs_file_close(&f);
	return ok;
}

static int
has_name(const advfs_dirent_t *de, void *arg)
{
	(void)arg;
	return strcmp(de->name, ".") != 0 && strcmp(de->name, "..") != 0;
}

static void
find_files(advfs_dom_t *dom)
{
	uint32_t num;
	advfs_file_t f;

	files = calloc(dom->td_pages * ADVFS_TD_TAGS_PG, sizeof(*files));
	if (files == NULL)
		abort();
	for (num = ADVFS_TAG_ROOT + 1U; num < dom->td_pages * ADVFS_TD_TAGS_PG;
	    num++) {
		if (advfs_file_open(dom, num, &f) != ADVFS_E_OK)
			continue;
		/* Nothing is lost with an empty directory */
		if (f.map.nblks > 0 && ((f.attr.mode & S_IFMT) != S_IFDIR ||
		    advfs_dir_walk(dom, &f, has_name, NULL, NULL) != 0) &&
		    file_get(dom, &f.cell, &files[nfiles])) {
			files[nfiles].data = file_data(dom, num);
			nfiles++;
		}
		advfs_file_close(&f);
	}
}

/* Which files the damage did not touch */
static void
mark_files(advfs_dom_t *dom)
{
	struct file now;
	uint32_t i;

	for (i = 0; i < nfiles; i++) {
		memset(&now, 0, sizeof(now));
		files[i].intact = file_get(dom, &files[i].cell, &now) &&
		    now.sum == files[i].sum;
		files[i].alloc = now.alloc;
	}
}

/*
 * Whether the tag of a file leads to a copy of its first mcell, with the same
 * map and attributes.  A damaged sector can be one of another page: then there
 * are two such mcells, and the file is complete with either of them.
 */
static bool
file_copied(advfs_dom_t *dom, const struct file *was)
{
	struct file now;
	advfs_file_t f;
	bool ok;

	if (advfs_file_open(dom, was->num, &f) != ADVFS_E_OK)
		return false;
	ok = file_get(dom, &f.cell, &now) && now.sum == was->sum &&
	    file_data(dom, was->num) == was->data;
	advfs_file_close(&f);
	return ok;
}

/* How many of them have lost something */
static uint32_t
count_lost(advfs_dom_t *dom, bool tags)
{
	struct file now;
	uint32_t i, n = 0;
	advfs_file_t f;
	bool ok;

	for (i = 0; i < nfiles; i++) {
		if (!files[i].intact)
			continue;
		ok = file_get(dom, &files[i].cell, &now) &&
		    now.num != 0 && now.npages >= files[i].npages &&
		    now.nblks >= files[i].nblks &&
		    now.alloc >= files[i].alloc;
		if (ok && tags) {
			ok = advfs_file_open(dom, now.num, &f) ==
			    ADVFS_E_OK && memcmp(&f.cell, &now.cell,
			    sizeof(f.cell)) == 0;
			advfs_file_close(&f);
		}
		if (!ok && !file_copied(dom, &files[i]))
			n++;
	}
	return n;
}

/* The first file that is not what it was, or 0 */
static uint32_t
changed(advfs_dom_t *dom)
{
	uint32_t i;

	for (i = 0; i < nfiles; i++) {
		if (file_data(dom, files[i].num) != files[i].data)
			return files[i].num;
	}
	return 0;
}

/*
 * Look at all files, also at those with damaged mcells.  Returns the first one
 * that is gone, or 0.  *less: how many have fewer blocks than they had.  If an
 * entry of an extent map is damaged, so that it makes sense but leaves out
 * blocks, those look like blocks that a crash has left behind.
 */
static uint32_t
missing(advfs_dom_t *dom, uint32_t *less)
{
	uint32_t i, gone = 0;
	advfs_file_t f;
	int rc;

	for (i = 0; i < nfiles; i++) {
		rc = advfs_file_open(dom, files[i].num, &f);
		if (rc != ADVFS_E_OK && gone == 0)
			gone = files[i].num;
		if (rc == ADVFS_E_OK && f.map.nblks < files[i].nblks)
			(*less)++;
		advfs_file_close(&f);
	}
	return gone;
}

enum jstate { J_CLEAN, J_DIRTY, J_NONE };

/* Replay the journal and check, like fsck_advfs -y or -n.  The state of the
 * journal is that from before; J_NONE if there is no usable one.  *lost counts
 * the files that are gone after the safe repairs. */
static enum jstate
repair(advfs_dom_t *dom, FILE *out, advfs_check_res_t *res, bool fix,
    uint32_t *lost, uint32_t *gone, uint32_t *less)
{
	advfs_check_opt_t opt = { out, fix, false, true, true, NULL,
	    NULL, false };
	advfs_replay_t rr;
	advfs_jrnl_t j;
	bool junk, unstable = false;
	enum jstate st;
	int rc;

	memset(res, 0, sizeof(*res));
	if (fix)
		*lost = *gone = 0;
	if (advfs_dom_identify(dom) != ADVFS_E_OK) {
		res->fatal = true;
		return J_NONE;
	}
	advfs_dom_load(dom);
	rc = advfs_jrnl_load(dom, &j, false);
	st = rc != ADVFS_E_OK ? J_NONE : j.clean && j.njunk == 0 ? J_CLEAN :
	    J_DIRTY;
	junk = rc == ADVFS_E_OK && j.njunk > 0;
	if (fix && rc == ADVFS_E_OK && !j.clean) {
		advfs_dom_save(dom);
		if (advfs_jrnl_replay(dom, &j, 0, &rr, out) == ADVFS_E_OK) {
			(void)advfs_jrnl_clear(dom, &j);
			advfs_dom_keep(dom);
		} else {
			/* Go on without it, but with the damage */
			advfs_dom_undo(dom);
			advfs_dom_load(dom);
			(void)advfs_jrnl_clear(dom, &j);
		}
	}
	advfs_jrnl_free(&j);
	if (fix) {
		mark_files(dom);
		advfs_check(dom, &opt, res);
		*lost = count_lost(dom, false);
		*gone = res->fatal || res->nleft > 0 ? 0 : missing(dom, less);
		unstable = res->unstable;
		opt.fix_all = true;
	}
	advfs_check(dom, &opt, res);
	res->unstable = res->unstable || unstable;
	if (fix && junk && !res->fatal)
		(void)advfs_jrnl_scrub(dom);
	return st;
}

/* ------------------------------------------------------------------ */
/* Wrong references                                                   */
/* ------------------------------------------------------------------ */

#define NEXT	8U

/* The words with the volume and the mcell that comes next.  chain: in the
 * extent record.  False if the mcell has none. */
static bool
ref_words(advfs_mcell_t *mc, bool chain, uint8_t **vd, uint32_t *nvd,
    uint8_t **id)
{
	advfs_extent_rec_t *xr;

	if (!chain) {
		*vd = (uint8_t *)&mc->nextVdIndex;
		*nvd = sizeof(mc->nextVdIndex);
		*id = (uint8_t *)&mc->nextMCId;
		return true;
	}
	xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (xr == NULL)
		return false;
	*vd = (uint8_t *)&xr->chainVdIndex;
	*nvd = sizeof(xr->chainVdIndex);
	*id = (uint8_t *)&xr->chainMCId;
	return true;
}

/*
 * The safe repairs, and then all.  Counts what is lost without a word, and what
 * is reported but not put right: it can be unknown what was in front of an
 * mcell.  With one wrong reference nothing is beyond repair.  attr: it leads to
 * extended attributes.  The safe repairs report and keep those, but all repairs
 * give them up.
 */
static void
try_ref(advfs_dom_t *dom, FILE *out, uint32_t num, bool attr, const char *what,
    uint32_t *silent, uint32_t *lost, uint32_t *given)
{
	advfs_check_opt_t opt = { out, true, false, true, true, NULL,
	    NULL, false };
	advfs_check_res_t res;
	uint32_t tag;
	bool told;

	advfs_check(dom, &opt, &res);
	tag = changed(dom);
	told = res.nleft > 0;
	if (tag != 0 && !res.fatal && res.nleft == 0) {
		printf("tag %u, %s: the safe repairs end well, but tag %u is "
		    "not what it was\n", num, what, tag);
		(*silent)++;
	}
	opt.fix_all = true;
	advfs_check(dom, &opt, &res);
	tag = changed(dom);
	if (!res.fatal && tag == num && attr && told) {
		(*given)++;
	} else if (res.fatal || (tag != 0 && res.nleft == 0)) {
		printf("tag %u, %s: all repairs %s, but tag %u is not what it "
		    "was\n", num, what, res.fatal ? "give up" : "end well",
		    tag);
		(*silent)++;
	} else if (tag != 0 || res.nleft > 0) {
		(*lost)++;
	}
}

/*
 * Some damage has no repair, but it is rare.  True if it was not: then it is
 * the checker that does not repair what it could.  A few are always possible,
 * so that this makes sense for a small number of runs, too.
 */
static bool
limit(const char *what, uint32_t n, uint32_t runs, uint32_t percent)
{
	if (n <= 3U + (uint32_t)((uint64_t)runs * percent / 100U))
		return false;
	printf("%u of %u runs %s: that is too many\n", n, runs, what);
	return true;
}

/*
 * Flip each bit of each reference between mcells, one at a time, and let each
 * lead to the next NEXT mcells of the same file.  Takes every step-th file from
 * first on, so that several processes can share the work.
 */
static int
all_refs(advfs_dom_t *dom, FILE *out, uint32_t first, uint32_t step)
{
	uint32_t i, k, bit, nvd, nid = sizeof(advfs_mcell_id_t), runs = 0;
	uint32_t silent = 0, lost = 0, given = 0, ncell, n, nlong = 0, nprops = 0;
	const advfs_cell_ref_t *c, *to;
	advfs_props_t props;
	advfs_bmt_page_t pg;
	advfs_cell_ref_t *cell;
	uint8_t *vd, *id;
	advfs_file_t f;
	char what[80];

	if (first >= nfiles) {
		printf("There are only %u files.\n", nfiles);
		return 2;
	}
	for (i = 0; i < nfiles; i++) {
		if (advfs_file_open(dom, files[i].num, &f) != ADVFS_E_OK ||
		    advfs_props_load(dom, &f, &props) != ADVFS_E_OK)
			return 2;
		nlong += f.map.ncell > 2U;
		nprops += props.ncell > 1U;
		advfs_props_free(&props);
		advfs_file_close(&f);
	}
	printf("%u files, %u with a long extent map, %u with attributes in "
	    "other mcells\n", nfiles, nlong, nprops);
	if (nlong == 0 || nprops == 0) {
		printf("No reference to damage leads anywhere: this needs "
		    "another volume.\n");
		return 2;
	}
	for (i = first; i < nfiles; i += step) {
		if (advfs_file_open(dom, files[i].num, &f) != ADVFS_E_OK ||
		    advfs_props_load(dom, &f, &props) != ADVFS_E_OK)
			return 2;
		ncell = f.map.ncell + props.ncell;
		cell = calloc(ncell, sizeof(*cell));
		if (cell == NULL)
			return 2;
		/* The first mcell is in both, for its two references */
		memcpy(cell, f.map.cell, f.map.ncell * sizeof(*cell));
		memcpy(cell + f.map.ncell, props.cell,
		    props.ncell * sizeof(*cell));
		n = f.map.ncell;
		advfs_props_free(&props);
		advfs_file_close(&f);
		for (k = 0; k < ncell; k++) {
			c = &cell[k];
			for (bit = 0; ; bit++) {
				advfs_dom_discard(dom);
				advfs_dom_load(dom);
				if (advfs_rsv_read(dom, c->vd, ADVFS_RSV_BMT,
				    c->page, &pg) != ADVFS_E_OK ||
				    !ref_words(&pg.bsMCA[c->cell], k == 0,
				    &vd, &nvd, &id))
					return 2;
				if (bit < nvd * 8U) {
					vd[bit / 8U] ^= (uint8_t)(1U <<
					    (bit % 8U));
				} else if (bit < (nvd + nid) * 8U) {
					id[bit / 8U - nvd] ^= (uint8_t)(1U <<
					    (bit % 8U));
				} else if (bit < (nvd + nid) * 8U + ncell &&
				    bit < (nvd + nid) * 8U + NEXT) {
					to = &cell[(k + 1U + bit -
					    (nvd + nid) * 8U) % ncell];
					memset(vd, 0, nvd);
					vd[0] = (uint8_t)to->vd;
					((advfs_mcell_id_t *)(void *)id)->page =
					    to->page & 0x7ffffffU;
					((advfs_mcell_id_t *)(void *)id)->cell =
					    to->cell & 0x1fU;
				} else {
					break;
				}
				if (advfs_rsv_write(dom, c->vd, ADVFS_RSV_BMT,
				    c->page, &pg) != ADVFS_E_OK)
					return 2;
				snprintf(what, sizeof(what), "%s %u.%u, "
				    "change %u", k < n ? "extents" :
				    "attributes", c->page, c->cell, bit);
				snprintf(cur, sizeof(cur), "tag %u, %s: "
				    "died\n", files[i].num, what);
				alarm(TIMEOUT);
				try_ref(dom, out, files[i].num, k >= n, what,
				    &silent, &lost, &given);
				runs++;
			}
		}
		free(cell);
	}
	printf("%u wrong references: %u lost something without a word, %u "
	    "were not put right by all repairs, %u made them give up extended "
	    "attributes\n", runs, silent, lost, given);
	if (limit("were not put right", lost, runs, 3))
		silent++;
	return silent > 0;
}

int
main(int argc, char *argv[])
{
	uint32_t seed, i, runs, fatal = 0, left = 0, good = 0, bad = 0, r2 = 0;
	uint32_t lost, less = 0, gone = 0, ngone = 0, n, tag, parts = 0;
	uint32_t held = 0;
	int rc;
	bool refs;
	enum jstate st;
	advfs_check_res_t a, b;
	advfs_dom_t dom;
	FILE *out;

	setvbuf(stdout, NULL, _IOLBF, 0);
	refs = argc >= 3 && strcmp(argv[1], "refs") == 0;
	if (refs) {
		argc--;
		argv++;
	}
	if (argc < 4 || !advfs_parse_u32(argv[1], &seed) ||
	    !advfs_parse_u32(argv[2], &runs) || (refs && runs == 0)) {
		fprintf(stderr, "usage: fuzz_fsck <first seed> <runs> "
		    "<volume>...\n       fuzz_fsck refs <first file> <step> "
		    "<volume>...\n");
		return 2;
	}
	out = runs == 1 && !refs ? stdout : fopen("/dev/null", "w");
	if (out == NULL)
		return 2;
	if (advfs_dom_open(&dom, &argv[3], argc - 3, 0) != ADVFS_E_OK)
		return 2;
	find_meta(&dom);
	find_files(&dom);
	st = repair(&dom, out, &a, false, NULL, NULL, NULL);
	if (runs == 0 || st != J_CLEAN || a.fatal || a.nerr > 0) {
		printf("The volume is not clean.\n");
		advfs_dom_close(&dom);
		free(meta);
		return 2;
	}

	signal(SIGABRT, died);
	signal(SIGALRM, died);
	if (refs) {
		rc = all_refs(&dom, out, seed, runs);
		alarm(0);
		advfs_dom_close(&dom);
		free(meta);
		free(files);
		return rc;
	}
	for (i = 0; i < runs; i++, seed++) {
		snprintf(cur, sizeof(cur), "seed %u: died\n", seed);
		alarm(TIMEOUT);
		rng = 0x9e3779b97f4a7c15ULL * (seed + 1ULL);
		advfs_dom_discard(&dom);
		(void)advfs_dom_identify(&dom);
		advfs_dom_load(&dom);
		damage(&dom);
		damage_super(&dom);
		(void)repair(&dom, out, &a, true, &lost, &tag, &less);
		if (lost > 0) {
			printf("seed %u: the safe repairs lost %u files\n",
			    seed, lost);
			bad++;
			continue;
		}
		if (tag != 0) {
			printf("seed %u: the safe repairs end well, but tag "
			    "%u is gone\n", seed, tag);
			bad++;
			continue;
		}
		if (a.nomem) {
			printf("seed %u: not enough memory\n", seed);
			bad++;
			continue;
		}
		if (a.fatal) {
			fatal++;
			continue;
		}
		if (a.unstable) {
			printf("seed %u: the repairs do not come to an end\n",
			    seed);
			bad++;
			continue;
		}
		n = count_lost(&dom, true);
		if (n > 0)
			printf("seed %u: all repairs lost %u undamaged "
			    "files\n", seed, n);
		gone += n;
		ngone += n > 0;
		st = repair(&dom, out, &b, false, NULL, NULL, NULL);
		if (b.fatal ||
		    b.nerr != a.nleft || b.nleak != a.nleak_left) {
			printf("seed %u: %u errors and %u leaks after the "
			    "repair, which said %u and %u\n", seed, b.nerr,
			    b.nleak, a.nleft, a.nleak_left);
			bad++;
		} else if (st == J_DIRTY || (st == J_NONE && a.nleft == 0)) {
			printf("seed %u: the journal is not clean after the "
			    "repair\n", seed);
			bad++;
		} else if (a.nleft == 0 && !supers_ok(&dom)) {
			printf("seed %u: the domain cannot be mounted after "
			    "the repair\n", seed);
			bad++;
		} else if (a.nleft > 0 && a.nleft == a.nparts) {
			parts++;
		} else if (a.nleft > 0 && a.guess != 0) {
			held++;
		} else if (a.nleft > 0) {
			left++;
		} else {
			good++;
			if (a.rounds > 2)
				r2++;
		}
	}
	alarm(0);
	printf("%u runs: %u repaired (%u in more than one round), %u with "
	    "errors left, %u beyond repair, %u FAILED\n", runs, good, r2,
	    left, fatal, bad);
	printf("%u runs left only parts of files that have a name, but no "
	    "start\n", parts);
	printf("%u runs did not repair an extent map, as pages would be "
	    "missing\n", held);
	printf("%u files with undamaged mcells were lost by all repairs\n",
	    gone);
	printf("%u files had a damaged extent map that makes sense, and lost "
	    "blocks by the safe repairs\n", less);
	advfs_dom_close(&dom);
	free(meta);
	free(files);
	if (good + left + parts + held == 0)
		printf("No run was checked again.\n");
	/* In a domain of two volumes, the first mcell of a file is often in
	 * another page than the others */
	if (limit("have errors left", left, runs, 10) |
	    limit("left only parts of files", parts, runs, argc > 4 ? 25 : 8) |
	    limit("did not repair an extent map", held, runs, 8) |
	    limit("are beyond repair", fatal, runs, 8) |
	    limit("lost undamaged files", ngone, runs, 1))
		bad++;
	return bad > 0 || good + left + parts + held == 0;
}
