/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * damage.c -- make volumes for compare.py, damage them, and list their files.
 *
 *	damage build seed image		add directories and files to an empty volume
 *	damage long seed image		the same, with extent maps of many mcells
 *	damage dir seed image ...	damage around one directory
 *	damage any seed image ...	and also files, parents and the root
 *	damage map seed image ...	mix up the mcells of two extent maps
 *	damage tags seed image ...	damage the tag directory
 *	damage first seed image ...	another tag in the first mcell of a file
 *	damage number seed image ...	the same wrong tag number in its mcells
 *	damage parts seed image ...	several kinds of damage in one file
 *	damage list image ...		all files, and all names
 *	damage pages image ...		a fingerprint of each page of all files
 *	damage supers image ...		0 if the module takes all superblocks
 *	damage cells image ...		all files that the mcells know
 *	damage blocks image ...		blocks that are allocated, and of files
 *
 * The damage makes it look as if nobody needs a file: its tag is lost, another
 * file has its blocks, and the directory with its name is damaged in several
 * ways.  A fsck that frees it then has lost it.  With "tags" only the tags of
 * many files are lost, mostly, and their names are still there.
 */
/* For the functions that put files on a volume */
#define main unit_main
#include "../unit/test_fsck.c"
#undef main

#define NFILES	8192U
#define BAD_REC	77		/* a type that no record has */

struct file {
	uint32_t	 num, seq, mode, parent;
	advfs_file_t	 f;
};

enum op { TAG_CLEAR, TAG_SEQ, TAG_OTHER, TAG_CELL, TAG_FREE, NLINK, DIR_TAG,
	UNLINKED, MODE, STAT_REC, SIZE, MAP, PAGE_ZERO, PAGE_SECTOR, PAGE_JUNK,
	PAGE_BYTES, PAGES_FREE, PAGES_FREE_2, PAGE_OWNED, FILE_FREE, NAME, NAMES,
	CELL_SEQ, CELL_ZERO, CELL_COPY, CELL_BYTE, CHAIN_BYTE, ANY_REC, UP_NAME,
	UP_CELL, UP_PAGE, NOPS };

static const char *const op_name[] = { "tag-clear", "tag-seq", "tag-other",
	"tag-cell", "tag-free", "nlink", "dir-tag", "unlinked", "mode",
	"stat-rec", "size", "map", "page-zero", "page-sector", "page-junk",
	"page-bytes", "pages-free", "pages-free-2", "page-owned", "file-free",
	"name", "names", "cell-seq", "cell-zero", "cell-copy", "cell-byte",
	"chain-byte", "any-rec", "up-name", "up-cell", "up-page" };

static struct file *file;
static uint32_t nfile;
static uint64_t state;

static uint32_t
rnd(uint32_t n)
{
	state ^= state << 13;
	state ^= state >> 7;
	state ^= state << 17;
	return n > 0 ? (uint32_t)((state >> 11) % n) : 0;
}

static bool
percent(uint32_t n)
{
	return rnd(100) < n;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

static bool
is_dir(const struct file *x)
{
	return S_ISDIR(x->mode);
}

static struct file *
find(uint32_t num)
{
	uint32_t i;

	for (i = 0; i < nfile; i++) {
		if (file[i].num == num)
			return &file[i];
	}
	return NULL;
}

static void
scan(advfs_dom_t *dom)
{
	const uint32_t ntags = dom->td_pages * ADVFS_TD_TAGS_PG;
	struct file *x;
	uint32_t i;

	file = calloc(NFILES, sizeof(*file));
	if (file == NULL)
		exit(16);
	for (i = ADVFS_TAG_ROOT; i < ntags; i++) {
		if (nfile == NFILES) {
			fprintf(stderr, "damage: too many files\n");
			exit(16);
		}
		x = &file[nfile];
		if (advfs_file_open(dom, i, &x->f) != ADVFS_E_OK)
			continue;
		if (!x->f.has_attr) {
			advfs_file_close(&x->f);
			continue;
		}
		x->num = i;
		x->seq = ADVFS_R32(x->f.mc.tag.seq);
		x->mode = x->f.attr.mode;
		x->parent = x->f.attr.dir.num;
		nfile++;
	}
}

/* ------------------------------------------------------------------ */
/* Damage                                                             */
/* ------------------------------------------------------------------ */

static advfs_bmt_page_t bmt;
static uint32_t ncell_changed;		/* pages of it, by cell_put() */

static advfs_mcell_t *
cell_get(advfs_dom_t *dom, const advfs_cell_ref_t *c)
{
	return advfs_rsv_read(dom, c->vd, ADVFS_RSV_BMT, c->page, &bmt) ==
	    ADVFS_E_OK ? &bmt.bsMCA[c->cell] : NULL;
}

/* A volume that is not damaged as it was told would look like a good repair */
static void
must(int rc, const char *what)
{
	if (rc == ADVFS_E_OK)
		return;
	fprintf(stderr, "damage: %s failed (error %d)\n", what, rc);
	exit(16);
}

static void
cell_put(advfs_dom_t *dom, const advfs_cell_ref_t *c)
{
	advfs_bmt_page_t old;

	must(advfs_rsv_read(dom, c->vd, ADVFS_RSV_BMT, c->page, &old),
	    "reading a page of the BMT");
	ncell_changed += memcmp(&old, &bmt, sizeof(old)) != 0;
	must(advfs_rsv_write(dom, c->vd, ADVFS_RSV_BMT, c->page, &bmt),
	    "changing a page of the BMT");
}

static void
tag_op(advfs_dom_t *dom, const struct file *x, enum op op,
    const struct file *other)
{
	advfs_tag_record_t r;

	if (advfs_tag_read(dom, op == TAG_OTHER ? other->num : x->num, &r) !=
	    ADVFS_E_OK)
		return;
	if (op == TAG_CLEAR)
		memset(&r, 0, sizeof(r));
	else if (op == TAG_SEQ)
		r.u.inuse.seqNo = ADVFS_W16((uint16_t)(x->seq + 1U + rnd(3)));
	else if (op == TAG_OTHER)
		r.u.inuse.seqNo = ADVFS_W16((uint16_t)(x->seq + rnd(2)));
	else if (op == TAG_CELL)
		r.u.inuse.bfMCId.cell = rnd(ADVFS_BSPG_CELLS) & 0x1fU;
	else
		r.u.inuse.seqNo &= ADVFS_W16(0x7fff);
	(void)advfs_tag_write(dom, x->num, &r);
}

static void
stat_op(advfs_dom_t *dom, const struct file *x, enum op op)
{
	static const uint32_t modes[] = { 0, S_IFREG | 0644U, S_IFLNK | 0777U,
	    0755U, S_IFSOCK, 0x3000U, 0xffffffffU };
	advfs_mcell_t *mc = cell_get(dom, &x->f.cell);
	advfs_fs_stat_t *st;

	st = mc == NULL ? NULL : advfs_rec_find(mc, ADVFS_BMTR_FS_STAT,
	    sizeof(*st), NULL);
	if (st == NULL)
		return;
	if (op == NLINK || op == UNLINKED)
		st->advfs_st_nlink = 0;
	if (op == DIR_TAG || op == UNLINKED)
		st->dir_tag.num = 0;
	if (op == MODE)
		st->advfs_st_mode = ADVFS_W32(modes[rnd(7)]);
	if (op == SIZE)
		st->advfs_st_size = (int64_t)ADVFS_W64(percent(50) ? 0 :
		    (uint64_t)rnd(5) * ADVFS_PGSZ + rnd(2) * 100U);
	if (op == STAT_REC)
		((advfs_mcell_rec_t *)(void *)st - 1)->type = BAD_REC;
	cell_put(dom, &x->f.cell);
}

static void
map_op(advfs_dom_t *dom, const struct file *x)
{
	advfs_mcell_t *mc = cell_get(dom, &x->f.cell);
	advfs_extent_rec_t *xr;
	advfs_extent_t *xt;

	xr = mc == NULL ? NULL : advfs_rec_find(mc, ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	if (xr == NULL)
		return;
	xt = xr->firstXtnt.bsXA;
	switch (rnd(12)) {
	case 0:
		xt[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		break;
	case 1:
		xt[1].bfPage = 0;
		break;
	case 2:
		xr->firstXtnt.xCnt = ADVFS_W16((uint16_t)rnd(5));
		break;
	case 3:
		xt[0].vdBlk = ADVFS_W32(0x7fffff00U);
		break;
	case 4:
		xt[1].bfPage = ADVFS_W32(1U + rnd(3));
		break;
	case 5:
		xt[0].bfPage = ADVFS_W32(1U + rnd(3));
		break;
	case 6:
		xt[1].vdBlk = ADVFS_W32(BLK + rnd(80));
		break;
	case 7:
		xr->firstXtnt.mcellCnt = ADVFS_W16((uint16_t)rnd(4));
		break;
	case 8:
		xr->chainVdIndex = ADVFS_W32(1);
		xr->chainMCId.page = rnd(3) & 0x7ffffffU;
		xr->chainMCId.cell = rnd(ADVFS_BSPG_CELLS) & 0x1fU;
		break;
	case 9:
		xr->blksPerPage = ADVFS_W32(rnd(20));
		break;
	case 10:
		((advfs_mcell_rec_t *)(void *)xr - 1)->type = BAD_REC;
		break;
	default:
		xr->firstXtnt.xCnt = ADVFS_W16(9);
		break;
	}
	cell_put(dom, &x->f.cell);
}

/* Let the first extent of a file be a run of blocks of another one */
static bool
steal(advfs_dom_t *dom, const struct file *x, uint32_t blk, uint32_t cnt)
{
	advfs_mcell_t *mc = cell_get(dom, &x->f.cell);
	advfs_extent_rec_t *xr;

	xr = mc == NULL ? NULL : advfs_rec_find(mc, ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	if (xr == NULL || ADVFS_R16(xr->firstXtnt.xCnt) < 2U)
		return false;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(blk);
	if (ADVFS_R32(xr->firstXtnt.bsXA[1].vdBlk) == ADVFS_XTNT_TERM)
		xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(cnt);
	cell_put(dom, &x->f.cell);
	return true;
}

/* Erase the entries of a directory for this tag, or give them another sequence
 * number or tag.  All of them if it is 0. */
static void
names_op(advfs_dom_t *dom, const struct file *x, uint32_t num)
{
	uint32_t p, vd, blk, off, tag, val, how = rnd(3);
	uint8_t pg[ADVFS_PGSZ];
	advfs_dirent_t de;
	int kind;

	for (p = 0; p < x->f.map.npages; p++) {
		if (!advfs_map_find(&x->f.map, p, &vd, &blk) ||
		    advfs_dom_read(dom, vd, blk, pg) != ADVFS_E_OK)
			continue;
		for (off = 0; off < ADVFS_DIR_USABLE_SZ; off += de.size) {
			kind = advfs_dirent_decode(pg, off, &de);
			if (kind == -1 || de.size == 0)
				break;
			if (kind != 1 || de.name[0] == '.' ||
			    (num != 0 && de.tag.num != num))
				continue;
			tag = off + (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(
			    de.namelen);
			if (how == 0) {
				memset(pg + off, 0, 4);
				if (percent(50))
					memset(pg + tag, 0, 8);
			} else if (how == 1) {
				val = ADVFS_W32(ADVFS_TD_IN_USE | (2U +
				    rnd(4)));
				memcpy(pg + tag + 4, &val, 4);
			} else {
				val = ADVFS_W32(rnd(60));
				memcpy(pg + tag, &val, 4);
				if (percent(50))
					memcpy(pg + off, &val, 4);
			}
		}
		(void)advfs_dom_write(dom, vd, blk, pg);
	}
}

static void
page_op(advfs_dom_t *dom, const struct file *x, enum op op)
{
	uint32_t vd, blk, i, n, page = 0;
	uint8_t pg[ADVFS_PGSZ];

	if (percent(50))
		page = rnd(x->f.map.npages);
	if (!advfs_map_find(&x->f.map, page, &vd, &blk) ||
	    advfs_dom_read(dom, vd, blk, pg) != ADVFS_E_OK)
		return;
	if (op == PAGE_ZERO)
		memset(pg, 0, sizeof(pg));
	else if (op == PAGE_SECTOR)
		memset(pg + 512U * rnd(16), 0, 512);
	n = op == PAGE_JUNK ? ADVFS_PGSZ : op == PAGE_BYTES ? 1U + rnd(8) : 0;
	for (i = 0; i < n; i++)
		pg[op == PAGE_JUNK ? i : rnd(percent(70) ? 256 :
		    ADVFS_PGSZ)] = (uint8_t)rnd(256);
	(void)advfs_dom_write(dom, vd, blk, pg);
}

/* The bitmap says that these pages are free */
static void
pages_free(advfs_dom_t *dom, const struct file *x, uint32_t from)
{
	uint32_t p, vd, blk;

	for (p = from; p < x->f.map.npages; p++) {
		if (advfs_map_find(&x->f.map, p, &vd, &blk))
			(void)advfs_sbm_modify(dom, vd, blk, 1, false);
	}
}

/* An old copy of the first mcell */
static void
cell_copy(advfs_dom_t *dom, const struct file *x)
{
	advfs_mcell_t *mc = cell_get(dom, &x->f.cell), copy;
	advfs_cell_ref_t c = x->f.cell;
	bool used = false;
	uint32_t i;

	if (mc == NULL)
		return;
	copy = *mc;
	if (percent(30))
		c.page = rnd(4);
	c.cell = rnd(ADVFS_BSPG_CELLS);
	if (percent(50))
		copy.tag.seq = ADVFS_W32(x->seq + rnd(3) - 1U);
	for (i = 0; i < nfile; i++)
		used |= file[i].f.cell.vd == c.vd &&
		    file[i].f.cell.page == c.page &&
		    file[i].f.cell.cell == c.cell;
	if (c.cell == x->f.cell.cell || (used && !percent(20)))
		return;
	mc = cell_get(dom, &c);
	if (mc != NULL) {
		*mc = copy;
		cell_put(dom, &c);
	}
}

static void
cell_op(advfs_dom_t *dom, const struct file *x, enum op op)
{
	advfs_cell_ref_t c = x->f.cell;
	advfs_mcell_t *mc;
	void *rec;

	if (op == CHAIN_BYTE) {
		if (x->f.map.ncell < 2U)
			return;
		c = x->f.map.cell[1U + rnd(x->f.map.ncell - 1U)];
	}
	mc = cell_get(dom, &c);
	if (mc == NULL)
		return;
	if (op == CELL_SEQ)
		mc->tag.seq = ADVFS_W32(percent(80) ? ADVFS_TD_IN_USE |
		    (1U + rnd(5)) : rnd(3));
	else if (op == CELL_ZERO)
		memset(mc, 0, sizeof(*mc));
	else if (op == CELL_BYTE || op == CHAIN_BYTE)
		((uint8_t *)mc)[rnd(op == CELL_BYTE ? 200 : sizeof(*mc))] ^=
		    (uint8_t)(1U + rnd(255));
	else {
		rec = advfs_rec_find(mc, percent(60) ? ADVFS_BSR_XTNTS :
		    ADVFS_BMTR_FS_STAT, 4, NULL);
		if (rec != NULL)
			((advfs_mcell_rec_t *)rec - 1)->type =
			    (uint8_t)(70U + rnd(9));
	}
	cell_put(dom, &c);
}

/* @x: what is damaged, mostly a directory.  @f: the file that counts. */
static void
damage(advfs_dom_t *dom, const struct file *x, const struct file *f, enum op op)
{
	const struct file *up = find(x->parent), *other;
	uint32_t i, vd, blk;

	if (up == x)
		up = NULL;
	printf(" %s", op_name[op]);
	switch (op) {
	case TAG_CLEAR: case TAG_SEQ: case TAG_OTHER: case TAG_CELL:
	case TAG_FREE:
		tag_op(dom, x, op, &file[rnd(nfile)]);
		break;
	case NLINK: case DIR_TAG: case UNLINKED: case MODE: case STAT_REC:
	case SIZE:
		stat_op(dom, x, op);
		break;
	case MAP:
		map_op(dom, x);
		break;
	case PAGE_ZERO: case PAGE_SECTOR: case PAGE_JUNK: case PAGE_BYTES:
		page_op(dom, x, op);
		break;
	case PAGES_FREE: case PAGES_FREE_2:
		pages_free(dom, x, op == PAGES_FREE_2);
		break;
	case FILE_FREE:
		pages_free(dom, f, 0);
		break;
	case PAGE_OWNED:
		if (!advfs_map_find(&x->f.map, rnd(x->f.map.npages), &vd, &blk))
			break;
		for (i = 0; i < 9U; i++) {
			other = &file[rnd(nfile)];
			if (S_ISREG(other->mode) && other->f.cell.vd == vd &&
			    steal(dom, other, blk, 1))
				break;
		}
		break;
	case NAME: case NAMES:
		names_op(dom, x, op == NAME ? f->num : 0);
		break;
	case CELL_COPY:
		cell_copy(dom, x);
		break;
	case CELL_SEQ: case CELL_ZERO: case CELL_BYTE: case CHAIN_BYTE:
	case ANY_REC:
		cell_op(dom, x, op);
		break;
	case UP_NAME:
		if (up != NULL)
			names_op(dom, up, x->num);
		break;
	case UP_CELL:
		if (up != NULL)
			cell_op(dom, up, CELL_ZERO);
		break;
	case UP_PAGE:
		if (up != NULL)
			page_op(dom, up, PAGE_ZERO);
		break;
	case NOPS:
		break;
	}
}

/* A directory with files, one of these files, and a file that gets its blocks,
 * or NULL if there is none.  With any the first one can be in another
 * directory. */
static bool
choose(struct file **d, struct file **f, struct file **g, bool any)
{
	uint32_t t;

	for (t = 0; t < 40000U; t++) {
		*d = &file[rnd(nfile)];
		*f = &file[rnd(nfile)];
		*g = &file[rnd(nfile)];
		if (is_dir(*d) && ((*d)->num != ADVFS_TAG_ROOT || t > 400U ||
		    percent(8)))
			break;
	}
	any = any && percent(25);
	for (t = 0; t < 40000U; t++, *f = &file[rnd(nfile)]) {
		if (t == 20000U)
			any = true;
		if (S_ISREG((*f)->mode) && (*f)->num > ADVFS_TAG_ROOT &&
		    (*f)->f.map.nrun == 1U && (*f)->f.map.nblks ==
		    (*f)->f.map.run[0].cnt && (any || (*f)->parent ==
		    (*d)->num))
			break;
	}
	if (t == 40000U)
		return false;
	for (; t < 80000U; t++, *g = &file[rnd(nfile)]) {
		if (*g != *f && S_ISREG((*g)->mode) && (*g)->num >
		    ADVFS_TAG_ROOT && (*g)->f.map.nrun > 0 &&
		    (*g)->f.cell.vd == (*f)->f.map.run[0].vd)
			return true;
	}
	/* With several volumes all mcells can be on another one */
	*g = NULL;
	return true;
}

/* Nothing but the directory and its parent */
static void
damage_dir(advfs_dom_t *dom, const struct file *d, const struct file *f)
{
	static const enum op ops[] = { NLINK, DIR_TAG, UNLINKED, UNLINKED, MODE,
	    MAP, MAP, MAP, PAGE_ZERO, PAGE_JUNK, PAGE_SECTOR, UP_NAME, UP_CELL,
	    UP_PAGE, TAG_SEQ, TAG_FREE, TAG_CLEAR, PAGES_FREE, PAGES_FREE_2,
	    PAGE_OWNED, FILE_FREE };
	uint32_t n = 1U + rnd(4);

	/* As a directory that was deleted */
	if (percent(50)) {
		damage(dom, d, f, TAG_CLEAR);
		damage(dom, d, f, UNLINKED);
		damage(dom, d, f, UP_NAME);
	}
	while (n-- > 0)
		damage(dom, d, f, ops[rnd(sizeof(ops) / sizeof(ops[0]))]);
}

static void
damage_any(advfs_dom_t *dom, const struct file *d, const struct file *f)
{
	static const enum op ops[] = { TAG_CLEAR, TAG_SEQ, TAG_OTHER, TAG_CELL,
	    NLINK, DIR_TAG, MODE, STAT_REC, MAP, MAP, MAP, PAGE_ZERO, PAGE_ZERO,
	    PAGE_SECTOR, PAGE_SECTOR, NAME, NAMES, CELL_SEQ, UP_NAME, UP_NAME,
	    UP_CELL, PAGES_FREE, PAGE_OWNED, PAGE_OWNED, CELL_COPY, SIZE,
	    CHAIN_BYTE, CELL_BYTE, PAGE_BYTES };
	const struct file *up = find(d->parent), *root = find(ADVFS_TAG_ROOT);
	const bool light = percent(35);
	uint32_t n = light ? 1U + rnd(2) : 2U + rnd(5);

	if (!light && percent(45)) {
		damage(dom, d, f, percent(75) ? TAG_CLEAR : TAG_SEQ);
		damage(dom, d, f, UNLINKED);
		if (percent(60))
			damage(dom, d, f, UP_NAME);
	}
	if (percent(25))
		damage(dom, f, f, UNLINKED);
	if (percent(15))
		damage(dom, percent(40) && root != NULL ? root : d, f, ANY_REC);
	while (n-- > 0)
		damage(dom, percent(12) && up != NULL ? up : d, f,
		    ops[rnd(sizeof(ops) / sizeof(ops[0]))]);
}

/* Mcell c of a map says that it goes on in mcell to.  In the first one the map
 * has the reference. */
static void
map_next(advfs_dom_t *dom, const advfs_cell_ref_t *c, bool first,
    const advfs_cell_ref_t *to)
{
	advfs_mcell_t *mc = cell_get(dom, c);
	advfs_extent_rec_t *xr;

	if (mc == NULL)
		return;
	if (first) {
		xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
		if (xr == NULL)
			return;
		xr->chainVdIndex = ADVFS_W32(to->vd);
		xr->chainMCId.page = to->page & 0x7ffffffU;
		xr->chainMCId.cell = to->cell & 0x1fU;
	} else {
		mc->nextVdIndex = ADVFS_W16((uint16_t)to->vd);
		mc->nextMCId.page = to->page & 0x7ffffffU;
		mc->nextMCId.cell = to->cell & 0x1fU;
	}
	cell_put(dom, c);
}

/* Two files with several mcells in their extent maps: one of these gets the tag
 * of the other file, or leads to an mcell of that */
static bool
damage_maps(advfs_dom_t *dom)
{
	uint32_t n = percent(60) ? 1U : 2U + rnd(2), t, i, k;
	const struct file *x = NULL, *y = NULL;
	const advfs_cell_ref_t *a, *b;
	advfs_mcell_t *mc;

	for (t = 0; t < 40000U; t++) {
		x = &file[rnd(nfile)];
		y = &file[rnd(nfile)];
		if (x != y && x->f.map.ncell > 2U && y->f.map.ncell > 2U)
			break;
	}
	if (t == 40000U)
		return false;
	printf("files %u and %u:", x->num, y->num);
	while (n-- > 0) {
		i = rnd(x->f.map.ncell);
		k = 1U + rnd(y->f.map.ncell - 1U);
		a = &x->f.map.cell[i];
		b = &y->f.map.cell[k];
		if (percent(50)) {
			mc = cell_get(dom, b);
			if (mc == NULL)
				continue;
			printf(" tag-%u.%u", b->page, b->cell);
			mc->tag.num = ADVFS_W32(x->num);
			if (percent(30))
				mc->tag.seq = ADVFS_W32(x->seq + rnd(2));
			cell_put(dom, b);
			continue;
		}
		printf(" next-%u.%u-%u.%u", a->page, a->cell, b->page, b->cell);
		map_next(dom, a, i == 0, b);
		if (i + 1U < x->f.map.ncell && percent(40)) {
			/* And the other way round */
			printf(" and back");
			map_next(dom, &y->f.map.cell[k - 1U], k == 1U,
			    &x->f.map.cell[i + 1U]);
		}
	}
	return true;
}

/*
 * A file with further mcells in its extent map gets another tag in the first
 * one, which has no extents if the domain has several volumes, and maybe in one
 * of the others.  Mostly its own tag is lost, too.
 */
static bool
damage_first(advfs_dom_t *dom)
{
	const struct file *x = NULL, *y;
	const advfs_cell_ref_t *c;
	advfs_mcell_t *mc;
	uint32_t t, k, n;

	for (t = 0; t < 40000U; t++) {
		x = &file[rnd(nfile)];
		if (x->f.map.ncell > 1U)
			break;
	}
	if (t == 40000U)
		return false;
	printf("file %u:", x->num);
	if (percent(85))
		damage(dom, x, x, percent(80) ? TAG_CLEAR : TAG_SEQ);
	n = percent(70) ? 1U : 2U;
	for (k = percent(85) ? 0 : 1U; n-- > 0;
	    k = 1U + rnd(x->f.map.ncell - 1U)) {
		c = &x->f.map.cell[k];
		mc = cell_get(dom, c);
		if (mc == NULL)
			continue;
		y = &file[rnd(nfile)];
		printf(" tag-%u.%u", c->page, c->cell);
		mc->tag.num = ADVFS_W32(percent(80) ? y->num :
		    y->num + nfile);
		if (percent(30))
			mc->tag.seq = ADVFS_W32(y->seq + rnd(2));
		cell_put(dom, c);
	}
	if (percent(15))
		damage(dom, x, x, percent(50) ? CHAIN_BYTE : MAP);
	return true;
}

/* A file with several mcells: many of them have the tag of other files, and its
 * chain can lead to those of others, or back */
static bool
damage_strange(advfs_dom_t *dom)
{
	const struct file *x = NULL, *y, *z;
	const advfs_cell_ref_t *c;
	const bool same = percent(60), tag = percent(70);
	advfs_mcell_t *mc;
	uint32_t t, k, n;

	for (t = 0; t < 40000U; t++) {
		x = &file[rnd(nfile)];
		if (x->f.map.ncell > 1U)
			break;
	}
	if (t == 40000U)
		return false;
	printf("file %u:", x->num);
	if (tag)
		damage(dom, x, x, percent(80) ? TAG_CLEAR : TAG_SEQ);
	y = &file[rnd(nfile)];
	n = percent(80) ? 1U + rnd(x->f.map.ncell + 1U) : 0;
	for (k = percent(75) ? 0 : 1U; n-- > 0;
	    k = 1U + rnd(x->f.map.ncell - 1U)) {
		c = &x->f.map.cell[k];
		mc = cell_get(dom, c);
		if (mc == NULL)
			continue;
		if (!same)
			y = &file[rnd(nfile)];
		printf(" tag-%u.%u", c->page, c->cell);
		mc->tag.num = ADVFS_W32(percent(80) ? y->num :
		    y->num + nfile);
		if (percent(30))
			mc->tag.seq = ADVFS_W32(y->seq + rnd(2));
		cell_put(dom, c);
	}
	for (n = percent(50) ? 1U + rnd(2) : 0; n > 0; n--) {
		k = rnd(x->f.map.ncell);
		z = percent(20) ? x : &file[rnd(nfile)];
		if (z->f.map.ncell == 0)
			continue;
		c = &z->f.map.cell[rnd(z->f.map.ncell)];
		printf(" next-%u-%u.%u-of-%u", k, c->page, c->cell, z->num);
		map_next(dom, &x->f.map.cell[k], k == 0, c);
	}
	/* A link can be the one that was there */
	return tag || ncell_changed > 0;
}

/*
 * The first mcells of a file all have the tag number of another one, or one that
 * nobody has, but not the same sequence number.  The map goes on as long as the
 * number is the same, also behind an mcell without extents.
 */
static bool
damage_number(advfs_dom_t *dom)
{
	const struct file *x = NULL, *y = NULL;
	const advfs_cell_ref_t *c;
	advfs_xtra_xt_t *xx;
	advfs_mcell_t *mc;
	uint32_t t, k, n, num, seq;

	for (t = 0; t < 40000U; t++) {
		x = &file[rnd(nfile)];
		y = &file[rnd(nfile)];
		if (x != y && x->f.map.ncell > 2U)
			break;
	}
	if (t == 40000U)
		return false;
	printf("file %u:", x->num);
	if (percent(90))
		damage(dom, x, x, percent(80) ? TAG_CLEAR : TAG_SEQ);
	num = percent(80) ? y->num : y->num + nfile;
	n = percent(20) ? x->f.map.ncell : 2U + rnd(x->f.map.ncell - 1U);
	seq = y->seq + 1U + rnd(3);
	for (k = 0; k < n; k++) {
		c = &x->f.map.cell[k];
		mc = cell_get(dom, c);
		if (mc == NULL)
			continue;
		/* The first two are mostly the same, and the others often not */
		if (k > 0 && percent(k == 1U ? 30 : 60))
			seq = percent(30) ? x->seq : y->seq + rnd(5);
		printf(" tag-%u.%u-%u.%x", c->page, c->cell, num, seq);
		mc->tag.num = ADVFS_W32(num);
		mc->tag.seq = ADVFS_W32(seq);
		cell_put(dom, c);
	}
	if (n < 3U || percent(60))
		return true;
	/* One in the middle has no extents, or its first page is that of the
	 * last one in front of it.  The map goes on behind it, too. */
	c = &x->f.map.cell[1U + rnd(n - 2U)];
	mc = cell_get(dom, c);
	xx = mc == NULL ? NULL : advfs_rec_find(mc, ADVFS_BSR_XTRA_XTNTS,
	    sizeof(*xx), NULL);
	if (xx == NULL)
		return true;
	if (percent(50) || xx->bsXA[0].bfPage == 0) {
		printf(" empty-%u.%u", c->page, c->cell);
		xx->xCnt = 0;
	} else {
		printf(" page-%u.%u", c->page, c->cell);
		xx->bsXA[0].bfPage = ADVFS_W32(ADVFS_R32(xx->bsXA[0].bfPage) -
		    1U);
	}
	cell_put(dom, c);
	return true;
}

/* The number of a file, or in so many percent of all cases one that is free */
static uint32_t
any_num(uint32_t pct)
{
	const uint32_t num = file[rnd(nfile)].num;

	return percent(pct) ? num + nfile : num;
}

/* A page number or a place in an mcell of a map */
static void
part_extent(advfs_dom_t *dom, const advfs_cell_ref_t *c, bool first)
{
	static const uint32_t add[] = { 1, 2, 5, 0xffffffffU };
	advfs_mcell_t *mc = cell_get(dom, c);
	advfs_extent_rec_t *xr = NULL;
	advfs_xtra_xt_t *xx = NULL;
	advfs_extent_t *x;
	uint32_t n, i, len = 0, room = ADVFS_BMT_XTNTS, blk, pgs = 0;

	for (i = 0; i < dom->nvol; i++) {
		if (dom->vol[i].vd == c->vd)
			pgs = dom->vol[i].pgs;
	}
	if (pgs <= 200U)
		return;
	if (mc != NULL && first)
		xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	else if (mc != NULL)
		xx = advfs_rec_find(mc, ADVFS_BSR_XTRA_XTNTS,
		    offsetof(advfs_xtra_xt_t, bsXA), &len);
	if (xr == NULL && xx == NULL)
		return;
	if (xx != NULL)
		room = (len - (uint32_t)offsetof(advfs_xtra_xt_t, bsXA)) /
		    (uint32_t)sizeof(advfs_extent_t);
	x = xr != NULL ? xr->firstXtnt.bsXA : xx->bsXA;
	n = xr != NULL ? ADVFS_R16(xr->firstXtnt.xCnt) : ADVFS_R16(xx->xCnt);
	if (n == 0 || n > room)
		return;
	i = rnd(n < 4U ? n : 4U);
	if (percent(50)) {
		printf(" page-%u.%u.%u", c->page, c->cell, i);
		x[i].bfPage = ADVFS_W32(ADVFS_R32(x[i].bfPage) + add[rnd(4)]);
	} else {
		blk = 200U + rnd(pgs - 200U);
		printf(" block-%u.%u.%u-%u", c->page, c->cell, i, blk);
		x[i].vdBlk = ADVFS_W32(blk);
	}
	cell_put(dom, c);
}

/* Something else in a file that lost its tag, or has a wrong chain: the repair
 * of the one can make fsck believe the other */
static void
part_op(advfs_dom_t *dom, const struct file *x)
{
	const uint32_t n = x->f.map.ncell, k = rnd(n), what = rnd(100);
	const advfs_cell_ref_t *c = &x->f.map.cell[k], *to;
	const struct file *y;
	advfs_mcell_t *mc;

	if (what < 25U && k > 0) {
		mc = cell_get(dom, c);
		if (mc == NULL)
			return;
		printf(" tag-%u.%u", c->page, c->cell);
		if (percent(70))
			mc->tag.num = ADVFS_W32(any_num(50));
		else
			mc->tag.seq = ADVFS_W32(x->seq + 1U + rnd(3));
		cell_put(dom, c);
	} else if (what < 50U) {
		y = percent(40) ? x : &file[rnd(nfile)];
		if (y->f.map.ncell == 0)
			y = x;
		to = &y->f.map.cell[rnd(y->f.map.ncell)];
		printf(" next-%u-%u.%u-of-%u", k, to->page, to->cell, y->num);
		map_next(dom, c, k == 0, to);
	} else if (what < 75U) {
		part_extent(dom, c, k == 0);
	} else if (what < 90U) {
		damage(dom, x, x, SIZE);
	} else if (k > 0) {
		mc = cell_get(dom, c);
		if (mc == NULL)
			return;
		printf(" zero-%u.%u", c->page, c->cell);
		memset(mc->bsMR0, 0, sizeof(mc->bsMR0));
		cell_put(dom, c);
	}
}

/* One or two files with several mcells, each with more than one damage.  Often
 * it lost its tag, and the first mcell has a wrong one. */
static bool
damage_parts(advfs_dom_t *dom)
{
	const struct file *x = NULL;
	uint32_t n = percent(70) ? 1U : 2U, t, k;
	advfs_mcell_t *mc;
	bool any = false;

	while (n-- > 0) {
		for (t = 0; t < 40000U; t++) {
			x = &file[rnd(nfile)];
			if (x->f.map.ncell > 2U)
				break;
		}
		if (t == 40000U)
			return false;
		printf(" %s %u:", is_dir(x) ? "directory" : "file", x->num);
		if (percent(70)) {
			damage(dom, x, x, TAG_CLEAR);
			any = true;
			mc = percent(85) ? cell_get(dom, &x->f.cell) : NULL;
			if (mc != NULL) {
				mc->tag.num = ADVFS_W32(any_num(65));
				printf(" tag-%u", ADVFS_R32(mc->tag.num));
				cell_put(dom, &x->f.cell);
			}
			if (percent(15))
				damage(dom, x, x, UNLINKED);
		}
		for (k = 1U + rnd(3); k > 0; k--)
			part_op(dom, x);
	}
	return any || ncell_changed > 0;
}

/* One word of an mcell in use, or of the first page of a directory, is wrong */
static bool
damage_word(advfs_dom_t *dom)
{
	const struct file *x;
	uint8_t page[ADVFS_PGSZ];
	uint32_t vd = 0, blk = 0, c, at, t, v, was, n;
	advfs_cell_ref_t r = { 0, 0, 0 };
	advfs_mcell_t *mc = NULL;
	uint8_t *p;

	t = rnd(100);
	if (t < 75U) {
		for (n = 0; n < 40000U; n++) {
			r.vd = dom->vol[rnd(dom->nvol)].vd;
			x = &file[rnd(nfile)];
			r.page = percent(20) || x->f.map.ncell == 0 ? 0 :
			    x->f.map.cell[rnd(x->f.map.ncell)].page;
			r.cell = rnd(ADVFS_BSPG_CELLS);
			mc = cell_get(dom, &r);
			if (mc != NULL && mc->tag.num != 0)
				break;
		}
		if (n == 40000U)
			return false;
		p = (uint8_t *)mc;
		at = rnd(percent(70) ? 40U : sizeof(*mc) / 4U) * 4U;
		printf("mcell %u.%u of %u on volume %u, tag %u,", r.page,
		    r.cell, at, r.vd, ADVFS_R32(mc->tag.num));
	} else {
		x = &file[rnd(nfile)];
		for (n = 0; n < 40000U && (!is_dir(x) ||
		    !advfs_map_find(&x->f.map, 0, &vd, &blk)); n++)
			x = &file[rnd(nfile)];
		if (n == 40000U)
			return false;
		must(advfs_dom_read(dom, vd, blk, page), "reading a directory");
		p = page;
		at = rnd(percent(70) ? 64U : ADVFS_PGSZ / 4U) * 4U;
		printf("directory %u at %u,", x->num, at);
	}
	memcpy(&was, p + at, sizeof(was));
	c = rnd(5);
	v = c == 0 ? 0 : c == 1 ? was ^ ADVFS_W32(1U << rnd(32)) :
	    c == 2 ? ADVFS_W32(rnd(4096)) : c == 3 ?
	    ADVFS_W32(ADVFS_R32(was) + 1U) : ADVFS_W32((rnd(65536) << 16) |
	    rnd(65536));
	if (v == was)
		v = ~was;
	printf(" %x is %x", ADVFS_R32(was), ADVFS_R32(v));
	memcpy(p + at, &v, sizeof(v));
	if (p == page)
		must(advfs_dom_write(dom, vd, blk, page),
		    "changing a directory");
	else
		cell_put(dom, &r);
	return true;
}

/* All of the superblock of a volume is gone */
static void
damage_super(advfs_dom_t *dom)
{
	const uint32_t vd = dom->vol[rnd(dom->nvol)].vd;
	uint8_t pg[ADVFS_PGSZ];

	printf(" super-%u", vd);
	memset(pg, percent(50) ? 0 : 'x', sizeof(pg));
	(void)advfs_dom_write(dom, vd, MSFS_FAKE_SB_BLK, pg);
}

/* Some sectors of the tag directory, and maybe one of the BMT.  A write to a
 * wrong place makes a copy of another sector. */
static int
damage_tags(advfs_dom_t *dom, const struct file *d, const struct file *f,
    const struct file *g)
{
	static const enum op ops[] = { UP_NAME, PAGE_ZERO, PAGE_SECTOR,
	    PAGE_BYTES, MAP, CELL_ZERO, CELL_COPY, CELL_BYTE, CHAIN_BYTE,
	    STAT_REC, NAMES };
	const enum advfs_rsv where[] = { ADVFS_RSV_TAGDIR, ADVFS_RSV_BMT };
	const struct file *x;
	uint8_t pg[ADVFS_PGSZ], from[ADVFS_PGSZ];
	uint32_t i, k, n, page, sec, what;
	int rc = ADVFS_E_OK;

	if (percent(40) && g != NULL && steal(dom, g,
	    f->f.map.run[0].blk, f->f.map.run[0].cnt))
		printf(" its-blocks");
	for (i = 0; i < 2U; i++) {
		if (i == 1U && percent(40))
			break;
		x = percent(70) ? f : d;
		page = i == 0 ? x->num / ADVFS_TD_TAGS_PG : percent(50) ?
		    x->f.cell.page : rnd(4);
		if (advfs_rsv_read(dom, i == 0 ? 1U : x->f.cell.vd, where[i],
		    page, pg) != ADVFS_E_OK)
			continue;
		n = i == 1U ? 1U + rnd(2) : percent(40) ? 1U : 1U + rnd(16);
		sec = i == 1U ? (percent(40) ? rnd(16) : (uint32_t)
		    (offsetof(advfs_bmt_page_t, bsMCA) + x->f.cell.cell *
		    sizeof(advfs_mcell_t)) / 512U) : percent(60) ?
		    (uint32_t)(offsetof(advfs_tdir_pg_t, tMapA) + x->num %
		    ADVFS_TD_TAGS_PG * sizeof(advfs_tag_record_t)) / 512U :
		    rnd(16);
		what = rnd(3);
		printf(" %s-page %u sector %u+%u %s", i == 0 ? "tag" : "bmt",
		    page, sec, n, what == 0 ? "zero" : what == 1U ? "junk" :
		    "copy");
		if (advfs_rsv_read(dom, i == 0 ? 1U : x->f.cell.vd, where[i ^
		    percent(20)], percent(60) ? x->f.cell.page : rnd(4),
		    from) != ADVFS_E_OK)
			memset(from, 0, sizeof(from));
		for (k = sec * 512U; k < ADVFS_PGSZ && k < (sec + n) * 512U;
		    k++)
			pg[k] = what == 0 ? 0 : what == 1U ? (uint8_t)rnd(256) :
			    from[k];
		rc |= advfs_rsv_write(dom, i == 0 ? 1U : x->f.cell.vd, where[i],
		    page, pg);
	}
	for (n = percent(50) ? 0 : 1U + rnd(2); n > 0; n--)
		damage(dom, percent(50) ? d : &file[rnd(nfile)], f,
		    ops[rnd(sizeof(ops) / sizeof(ops[0]))]);
	return rc;
}

static int
do_damage(char *const paths[], int n, const char *kind)
{
	const bool any = strcmp(kind, "any") == 0;
	const bool tags = strcmp(kind, "tags") == 0;
	struct file *d, *f, *g;
	advfs_dom_t dom;
	int rc;

	if (advfs_dom_open(&dom, paths, n, ADVFS_DOM_RW) != ADVFS_E_OK)
		return 2;
	scan(&dom);
	if (nfile > 0 && strcmp(kind, "map") == 0) {
		if (!damage_maps(&dom))
			return 3;
		goto write;
	}
	if (nfile > 0 && strcmp(kind, "first") == 0) {
		if (!damage_first(&dom))
			return 3;
		goto write;
	}
	if (nfile > 0 && strcmp(kind, "strange") == 0) {
		if (!damage_strange(&dom))
			return 3;
		goto write;
	}
	if (nfile > 0 && strcmp(kind, "number") == 0) {
		if (!damage_number(&dom))
			return 3;
		goto write;
	}
	if (nfile > 0 && strcmp(kind, "parts") == 0) {
		if (!damage_parts(&dom))
			return 3;
		goto write;
	}
	if (nfile > 0 && strcmp(kind, "word") == 0) {
		if (!damage_word(&dom))
			return 3;
		putchar('\n');
		rc = advfs_dom_commit(&dom);
		advfs_dom_close(&dom);
		return rc != ADVFS_E_OK;
	}
	if (nfile == 0 || !choose(&d, &f, &g, any))
		return 3;
	printf("directory %u in %u, file %u in %u, other file %u:", d->num,
	    d->parent, f->num, f->parent, g != NULL ? g->num : 0U);
	if (tags) {
		rc = damage_tags(&dom, d, f, g);
		putchar('\n');
		if (rc == ADVFS_E_OK)
			rc = advfs_dom_commit(&dom);
		advfs_dom_close(&dom);
		return rc != ADVFS_E_OK;
	}
	if (percent(85) && g != NULL && steal(&dom, g, f->f.map.run[0].blk,
	    f->f.map.run[0].cnt))
		printf(" its-blocks");
	if (percent(90)) {
		printf(" its");
		damage(&dom, f, f, percent(75) ? TAG_CLEAR : TAG_SEQ + rnd(3));
	}
	if (any)
		damage_any(&dom, d, f);
	else
		damage_dir(&dom, d, f);
	if (percent(dom.nvol > 1U ? 30 : 5))
		damage_super(&dom);
write:
	putchar('\n');
	rc = advfs_tag_relink(&dom, true);
	if (rc == ADVFS_E_OK)
		rc = advfs_dom_commit(&dom);
	advfs_dom_close(&dom);
	return rc != ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* New volumes                                                        */
/* ------------------------------------------------------------------ */

struct plan {
	uint32_t	 tag, up;
	bool		 dir, two;	/* two pages */
};

/* A directory with the parent up, and maybe a second page without names */
static int
plan_dir(advfs_dom_t *dom, const struct plan *p, uint32_t cell)
{
	const uint32_t blk = BLK + p->tag, val = ADVFS_W32(p->up);
	const uint16_t size = ADVFS_W16(ADVFS_DIR_USABLE_SZ);
	uint8_t pg[ADVFS_PGSZ];
	advfs_extent_rec_t *xr;
	advfs_dirent_t de;
	uint32_t off;
	int rc;

	rc = make_dir(dom, p->tag, p->tag);
	rc |= advfs_dom_read(dom, 1, blk, pg);
	for (off = 0; advfs_dirent_decode(pg, off, &de) == 1; off += de.size) {
		if (strcmp(de.name, "..") != 0)
			continue;
		memcpy(pg + off, &val, 4);
		memcpy(pg + off + ADVFS_DIR_ENTRY_TAG_OFF(2), &val, 4);
	}
	rc |= advfs_dom_write(dom, 1, blk, pg);
	if (!p->two)
		return rc;
	rc |= advfs_rsv_read(dom, 1, ADVFS_RSV_BMT, PAGE, &bmt);
	xr = advfs_rec_find(&bmt.bsMCA[cell], ADVFS_BSR_XTNTS, sizeof(*xr),
	    NULL);
	if (xr == NULL)
		return -1;
	xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(2);
	rc |= advfs_rsv_write(dom, 1, ADVFS_RSV_BMT, PAGE, &bmt);
	rc |= advfs_sbm_modify(dom, 1, blk + 1U, 1, true);
	memset(pg, 0, sizeof(pg));
	memcpy(pg + 4, &size, 2);
	return rc | advfs_dom_write(dom, 1, blk + 1U, pg);
}

static int
do_build(char *const paths[])
{
	uint32_t i, j, ndir, n, tag = 10U + rnd(3), blk, dirs[8];
	const char *names[1];
	struct plan p[32];
	char name[16], data[64];
	advfs_dom_t dom;
	int rc = 0;

	if (advfs_dom_open(&dom, paths, 1, ADVFS_DOM_RW) != ADVFS_E_OK)
		return 2;
	memset(p, 0, sizeof(p));
	ndir = 2U + rnd(4);
	n = ndir + 5U + rnd(12);
	for (i = 0; i < n; i++, tag += 2U + rnd(2))
		p[i].tag = tag;
	/* Directories are before and behind their files */
	for (i = 0; i < ndir; ) {
		j = rnd(n);
		if (p[j].dir)
			continue;
		p[j].dir = true;
		p[j].two = percent(30);
		p[j].up = i > 0 && percent(40) ? p[dirs[rnd(i)]].tag :
		    ADVFS_TAG_ROOT;
		dirs[i++] = j;
	}
	for (i = 0; i < n; i++) {
		if (!p[i].dir)
			p[i].up = percent(15) ? ADVFS_TAG_ROOT :
			    p[dirs[rnd(ndir)]].tag;
	}
	for (i = 0; i < n; i++) {
		in_dir = p[i].up;
		nlink = 1;
		snprintf(data, sizeof(data), "data of %u %u\n", p[i].tag,
		    rnd(100000));
		if (!p[i].dir) {
			rc |= add_file(&dom, i, p[i].tag, S_IFREG | 0644U,
			    (int64_t)strlen(data), data, true);
			continue;
		}
		nlink = 2;
		for (j = 0; j < n; j++)
			nlink += p[j].dir && p[j].up == p[i].tag;
		rc |= add_file(&dom, i, p[i].tag, S_IFDIR | 0755U,
		    (p[i].two ? 2 : 1) * ADVFS_PGSZ, "", true);
		rc |= plan_dir(&dom, &p[i], i);
	}
	for (i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "%c%u", p[i].dir ? 'd' : 'f',
		    p[i].tag);
		names[0] = name;
		blk = p[i].up == ADVFS_TAG_ROOT ? ROOT : BLK + p[i].up;
		for (j = 0; j < n; j++)
			blk += p[j].tag == p[i].up && p[j].two && percent(50);
		rc |= add_names_at(&dom, blk, names, &p[i].tag, 1);
	}
	rc |= advfs_tag_relink(&dom, true);
	rc |= advfs_dom_commit(&dom);
	advfs_dom_close(&dom);
	return rc != 0;
}

/* So many blocks are for each of these files */
#define LONG_BLKS	280U

/*
 * A file with an extent map of 3 to 6 mcells in the BMT pages 3 and 4.  Its
 * extents have up to 3 pages, some are holes, and between their blocks can be
 * free ones.  used: the mcells that have been given to a file.
 */
static int
long_file(advfs_dom_t *dom, uint32_t idx, uint32_t tag, uint32_t *used)
{
	uint32_t blk = LONG + idx * LONG_BLKS, npage = 0, ncell, i, k, n, len;
	uint32_t off, bit;
	advfs_cell_ref_t c[6];
	uint8_t page[ADVFS_PGSZ];
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_fs_stat_t *st;
	advfs_extent_t *x;
	advfs_mcell_t *mc;
	bool hole = true;
	int rc;

	ncell = 3U + rnd(4);
	c[0].vd = 1;
	c[0].page = PAGE;
	c[0].cell = idx;
	for (i = 1; i < ncell; i++) {
		do {
			bit = rnd(24);
		} while ((*used >> bit) & 1U);
		*used |= 1U << bit;
		c[i].vd = 1;
		c[i].page = 3U + bit % 2U;
		c[i].cell = 4U + bit / 2U;
	}
	rc = add_file(dom, idx, tag, S_IFREG | 0644U, 0, "", true);
	rc |= advfs_sbm_modify(dom, 1, BLK + tag, 1, false);
	for (i = 0; i < ncell; i++) {
		mc = cell_get(dom, &c[i]);
		if (mc == NULL)
			return -1;
		if (i == 0) {
			xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr),
			    NULL);
			if (xr == NULL)
				return -1;
			xr->firstXtnt.mcellCnt = ADVFS_W16((uint16_t)ncell);
			x = xr->firstXtnt.bsXA;
			n = 2;
			xx = NULL;
		} else {
			memset(mc, 0, sizeof(*mc));
			mc->tag.num = ADVFS_W32(tag);
			mc->tag.seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
			mc->linkSegment = ADVFS_W16((uint16_t)i);
			off = 0;
			xx = rec_add(mc, &off, ADVFS_BSR_XTRA_XTNTS,
			    sizeof(*xx));
			xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
			x = xx->bsXA;
			n = 1U + rnd(4);
		}
		for (k = 0; k < n; k++) {
			len = 1U + rnd(3);
			x[k].bfPage = ADVFS_W32(npage);
			hole = !hole && percent(30);
			if (hole) {
				x[k].vdBlk = ADVFS_W32(ADVFS_PERM_HOLE_START);
				npage += len;
				continue;
			}
			/* Two extents that touch would be one */
			blk += 1U + rnd(3);
			x[k].vdBlk = ADVFS_W32(blk);
			rc |= advfs_sbm_modify(dom, 1, blk, len, true);
			while (len-- > 0) {
				memset(page, (int)(tag + npage), sizeof(page));
				snprintf((char *)page, 40, "page %u of %u\n",
				    npage++, tag);
				rc |= advfs_dom_write(dom, 1, blk++, page);
			}
		}
		if (i + 1U == ncell) {
			x[k].bfPage = ADVFS_W32(npage);
			x[k++].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		}
		if (xx != NULL)
			xx->xCnt = ADVFS_W16((uint16_t)k);
		cell_put(dom, &c[i]);
		if (i > 0)
			map_next(dom, &c[i - 1U], i == 1U, &c[i]);
	}
	mc = cell_get(dom, &c[0]);
	st = mc == NULL ? NULL : advfs_rec_find(mc, ADVFS_BMTR_FS_STAT,
	    sizeof(*st), NULL);
	if (st == NULL)
		return -1;
	st->advfs_st_size = (int64_t)ADVFS_W64((uint64_t)npage * ADVFS_PGSZ);
	cell_put(dom, &c[0]);
	return rc;
}

/* Two or three files with long extent maps */
static int
do_long(char *const paths[])
{
	static const char *const names[] = { "one", "two", "three" };
	static const uint32_t tags[] = { 10, 11, 12 };
	const uint32_t n = 2U + rnd(2);
	uint32_t i, used = 0;
	advfs_dom_t dom;
	int rc = 0;

	if (advfs_dom_open(&dom, paths, 1, ADVFS_DOM_RW) != ADVFS_E_OK)
		return 2;
	in_dir = ADVFS_TAG_ROOT;
	for (i = 0; i < n; i++)
		rc |= long_file(&dom, i, tags[i], &used);
	rc |= add_names(&dom, names, tags, n);
	rc |= advfs_tag_relink(&dom, true);
	rc |= advfs_dom_commit(&dom);
	advfs_dom_close(&dom);
	return rc != 0;
}

/* ------------------------------------------------------------------ */
/* What is on a volume                                                */
/* ------------------------------------------------------------------ */

static int
list_name(const advfs_dirent_t *de, void *arg)
{
	const struct file *x = arg;
	char buf[1100];

	if (strcmp(de->name, ".") != 0 && strcmp(de->name, "..") != 0)
		printf("N %u %u %s\n", x->num, de->tag.num,
		    advfs_name_str(de->name, de->namelen, buf, sizeof(buf)));
	return 0;
}

/* Of the pages that a file has, and where they are in it.  Damage can give it
 * an endless hole.  What is behind the end of the file is no part of it.  With
 * print that of each page alone is printed. */
static uint64_t
file_hash(advfs_dom_t *dom, const advfs_file_t *f, bool print)
{
	const uint64_t size = f->has_attr && f->attr.size >= 0 ?
	    (uint64_t)f->attr.size : UINT64_MAX;
	const uint64_t start = 14695981039346656037ULL;
	uint64_t hash = start, word, at;
	const advfs_run_t *r;
	uint8_t pg[ADVFS_PGSZ];
	uint32_t i, p, k;
	bool there;

	for (i = 0; i < f->map.nrun; i++) {
		r = &f->map.run[i];
		for (p = 0; r->blk != ADVFS_XTNT_TERM && p < r->cnt; p++) {
			at = ((uint64_t)r->page + p) * ADVFS_PGSZ;
			if (at >= size)
				break;
			there = advfs_dom_read(dom, r->vd, r->blk + p, pg) ==
			    ADVFS_E_OK;
			if (!there && print)
				continue;	/* this page is lost */
			if (!there)
				memset(pg, 0xa5, sizeof(pg));
			if (size - at < ADVFS_PGSZ)
				memset(pg + (size - at), 0,
				    ADVFS_PGSZ - (size_t)(size - at));
			if (print)
				hash = start;
			hash = (hash ^ (r->page + p)) * 1099511628211ULL;
			for (k = 0; k < ADVFS_PGSZ; k += 8U) {
				memcpy(&word, pg + k, 8);
				hash = (hash ^ word) * 1099511628211ULL;
				hash ^= hash >> 29;
			}
			if (print)
				printf("%u %016llx\n", f->tag.num,
				    (unsigned long long)hash);
		}
	}
	return hash;
}

static uint64_t
cell_hash(const advfs_mcell_t *mc, uint64_t hash)
{
	uint32_t i;

	for (i = 0; i < sizeof(*mc); i++)
		hash = (hash ^ ((const uint8_t *)mc)[i]) * 1099511628211ULL;
	return hash;
}

/* A number that changes with any byte of the mcells of a file */
static uint64_t
cells_hash(advfs_dom_t *dom, const advfs_file_t *f)
{
	uint64_t hash = 14695981039346656037ULL;
	const advfs_mcell_t *mc;
	uint32_t i;

	for (i = 0; i < f->map.ncell; i++) {
		mc = cell_get(dom, &f->map.cell[i]);
		if (mc != NULL)
			hash = cell_hash(mc, hash);
	}
	return hash;
}

/* Print where the mcells with a tag are that are not in the free list */
static void
print_cells(advfs_dom_t *dom, const advfs_cell_ref_t *c)
{
	const advfs_mcell_t *mc = cell_get(dom, c);
	uint32_t cell, n;
	bool used = true;

	if (mc == NULL)
		return;
	cell = bmt.nextfreeMCId.cell;
	for (n = 0; n < ADVFS_R32(bmt.freeMcellCnt) && n < ADVFS_BSPG_CELLS &&
	    cell < ADVFS_BSPG_CELLS; n++) {
		used &= cell != c->cell;
		cell = bmt.bsMCA[cell].nextMCId.cell;
	}
	if (used && mc->tag.num != 0)
		printf("M %u %u.%u.%u %016llx\n", ADVFS_R32(mc->tag.num),
		    c->vd, c->page, c->cell, (unsigned long long)
		    cell_hash(mc, 0));
}

/* What could still be copied from the volume without its tag directory */
static int
do_cells(char *const paths[], int n)
{
	advfs_tag_record_t r;
	advfs_cell_ref_t c;
	advfs_dom_t dom;
	advfs_file_t f;
	uint32_t i;

	if (advfs_dom_open(&dom, paths, n, 0) != ADVFS_E_OK)
		return 2;
	for (i = ADVFS_TAG_ROOT; i < dom.td_pages * ADVFS_TD_TAGS_PG; i++) {
		if (advfs_tag_read(&dom, i, &r) == ADVFS_E_OK &&
		    (ADVFS_R16(r.u.inuse.seqNo) & ADVFS_TD_IN_USE))
			printf("T %u\n", i);
	}
	for (i = 0; i < dom.nvol; i++) {
		c.vd = dom.vol[i].vd;
		for (c.page = 0; c.page <
		    dom.vol[i].rsv[ADVFS_RSV_BMT].npages; c.page++) {
			for (c.cell = 0; c.cell < ADVFS_BSPG_CELLS; c.cell++) {
				print_cells(&dom, &c);
				if (advfs_file_open_cell(&dom, &c, &f) !=
				    ADVFS_E_OK)
					continue;
				if (f.has_attr && f.tag.num != 0 &&
				    f.map.err == ADVFS_MAP_OK)
					printf("C %u %016llx %o %lld "
					    "%016llx\n",
					    ADVFS_R32(f.mc.tag.num),
					    (unsigned long long)
					    cells_hash(&dom, &f),
					    f.attr.mode & S_IFMT,
					    (long long)f.attr.size,
					    (unsigned long long)
					    file_hash(&dom, &f,
					    false));
				advfs_file_close(&f);
			}
		}
	}
	advfs_dom_close(&dom);
	return 0;
}

/* Which blocks the storage bitmaps have as in use, and which ones are of files
 * that are no directories */
static int
do_blocks(char *const paths[], int n)
{
	advfs_sbm_page_t pg;
	const advfs_run_t *r;
	advfs_dom_t dom;
	uint32_t i, k, b;

	if (advfs_dom_open(&dom, paths, n, 0) != ADVFS_E_OK)
		return 2;
	scan(&dom);
	for (i = 0; i < dom.nvol; i++) {
		for (b = 0; b < dom.vol[i].pgs; b++) {
			if (b % ADVFS_SBM_BITS == 0 && advfs_rsv_read(&dom,
			    dom.vol[i].vd, ADVFS_RSV_SBM, b / ADVFS_SBM_BITS,
			    &pg) != ADVFS_E_OK) {
				advfs_dom_close(&dom);
				return 3;	/* nothing tells what is free */
			}
			k = b % ADVFS_SBM_BITS;
			if (ADVFS_R32(pg.map[k / 32U]) >> k % 32U & 1U)
				printf("A %u %u\n", dom.vol[i].vd, b);
		}
	}
	for (i = 0; i < nfile; i++) {
		if (file[i].f.map.err != ADVFS_MAP_OK)
			printf("X %u 0\n", file[i].num);	/* not all */
		for (k = 0; k < file[i].f.map.nrun && !is_dir(&file[i]); k++) {
			r = &file[i].f.map.run[k];
			for (b = 0; r->blk != ADVFS_XTNT_TERM && b < r->cnt;
			    b++)
				printf("F %u %u\n", r->vd, r->blk + b);
		}
	}
	advfs_dom_close(&dom);
	return 0;
}

static int
do_list(char *const paths[], int n, bool pages)
{
	uint32_t i, bad;
	advfs_dom_t dom;

	if (advfs_dom_open(&dom, paths, n, 0) != ADVFS_E_OK)
		return 2;
	scan(&dom);
	for (i = 0; i < nfile; i++) {
		struct file *x = &file[i];

		if (pages) {
			(void)file_hash(&dom, &x->f, true);
			continue;
		}
		printf("F %u %o %lld %016llx\n", x->num, x->mode & S_IFMT,
		    is_dir(x) ? 0LL : (long long)x->f.attr.size,
		    is_dir(x) ? 0ULL : (unsigned long long)
		    file_hash(&dom, &x->f, false));
		if (is_dir(x))
			(void)advfs_dir_walk(&dom, &x->f, list_name, x, &bad);
	}
	advfs_dom_close(&dom);
	return fflush(stdout) != 0 || ferror(stdout) ? 1 : 0;
}

/* Whether all volumes have a domain root, with the same uuid */
static int
do_supers(char *const paths[], int n)
{
	advfs_domain_root_t dr, first;
	uint8_t pg[ADVFS_PGSZ];
	advfs_dom_t dom;
	uint32_t i;
	int bad = 0;

	if (advfs_dom_open(&dom, paths, n, 0) != ADVFS_E_OK)
		return 2;
	memset(&first, 0, sizeof(first));
	for (i = 0; i < dom.nvol && bad == 0; i++) {
		if (advfs_dom_read(&dom, dom.vol[i].vd, MSFS_FAKE_SB_BLK, pg) !=
		    ADVFS_E_OK)
			memset(pg, 0, sizeof(pg));
		memcpy(&dr, pg, sizeof(dr));
		if (i == 0)
			first = dr;
		bad = advfs_domain_root_validate(&dr) != ADVFS_E_OK ||
		    memcmp(&dr.domain_uuid, &first.domain_uuid,
		    sizeof(dr.domain_uuid)) != 0;
	}
	advfs_dom_close(&dom);
	return bad;
}

int
main(int argc, char *argv[])
{
	const char *what = argc > 2 ? argv[1] : "";
	uint32_t i;

	if (strcmp(what, "list") == 0 || strcmp(what, "pages") == 0)
		return do_list(argv + 2, argc - 2, what[0] == 'p');
	if (strcmp(what, "supers") == 0)
		return do_supers(argv + 2, argc - 2);
	if (strcmp(what, "cells") == 0)
		return do_cells(argv + 2, argc - 2);
	if (strcmp(what, "blocks") == 0)
		return do_blocks(argv + 2, argc - 2);
	if (argc < 4) {
		fprintf(stderr, "usage: damage build|long|dir|any|map|tags|"
		    "first|strange|parts|number|word seed image ...\n"
		    "       damage list|pages|supers|cells|blocks image ...\n");
		return 16;
	}
	state = strtoull(argv[2], NULL, 10) * 0x9e3779b97f4a7c15ULL +
	    88172645463325252ULL;
	for (i = 0; i < 9U; i++)
		(void)rnd(2);
	if (strcmp(what, "build") == 0)
		return do_build(argv + 3);
	if (strcmp(what, "long") == 0)
		return do_long(argv + 3);
	return do_damage(argv + 3, argc - 3, what);
}
