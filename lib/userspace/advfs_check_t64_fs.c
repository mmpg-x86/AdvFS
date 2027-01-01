/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_check_t64_fs.c -- what the filesets of a Tru64 domain are for: files,
 * the names in the directories and their index, the frags and the quotas.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "advfs/ods_tru64.h"
#include "advfs/advfs_errno.h"
#include "advfs_check_t64.h"

#define KB		1024U
#define PG_KB		(ADVFS_PGSZ / KB)
#define BLK_KB		(KB / ADVFS_BS_BLKSIZE)
#define ROOT_TAG	2U
#define LAST_ROOT_TAG	5U	/* .tags and the two quota files are only in
				 * the root directory */

/* What is known of a file */
#define F_USED		0x001U	/* it has a tag */
#define F_STAT		0x002U	/* it has attributes */
#define F_INDEX		0x004U	/* that of a directory */
#define F_INDEXED	0x008U	/* its directory was found */
#define F_DEAD		0x010U	/* only kept for a clone */
#define F_NOQUOTA	0x020U
#define F_WALK		0x040U	/* on the way up from another one */
#define F_ROOTED	0x080U	/* a way leads up to the root */
#define F_DOT		0x100U	/* "." is wrong in this directory */
#define F_DOTDOT	0x200U	/* ".." has another name, or is free */

struct file {
	uint32_t	 seq, flags;
	advfs_cell_ref_t cell;
	uint32_t	 mode, uid, gid, nlink;
	uint32_t	 kb, slot;	/* its frag */
	uint32_t	 found;		/* names that lead to it */
	uint32_t	 pages;		/* that have blocks */
	uint32_t	 idx_pages;	/* those of the index of a directory */
	advfs_tag_t	 dir;		/* where it says that it is */
	advfs_tag_t	 dotdot;	/* and its ".." */
	uint32_t	 parent;	/* where the name of a directory is */
	uint32_t	 name_page, name_off;	/* and its place there */
};

struct set_ck {
	struct t64_ck	*ck;
	const advfs_t64_set_t *s;
	char		 nm[4U * ADVFS_BFS_NAME_SZ + 32U];
	struct file	*f;		/* by tag */
	uint32_t	 nf;
	advfs_fileset_entry_t attr;
};

/* A record of a directory.  The hash is 0 if it is free. */
struct entry {
	uint64_t	 off, hash;
	uint32_t	 size;
	bool		 used, lost;	/* lost: free, but in no index */
	bool		 dots;		/* it has to be "." or ".." */
};

struct entries {
	struct entry	*e;
	uint32_t	 n, alloc;
};

/* What is in a tree of an index */
struct leaves {
	advfs_t64_idx_entry_t *e;
	uint32_t	 n, alloc;
};

/* Room for one more.  False: there is no memory. */
static bool
grow(struct t64_ck *ck, void **p, uint32_t n, uint32_t *alloc, size_t size)
{
	uint32_t want;
	void *q;

	if (n < *alloc)
		return true;
	want = *alloc == 0 ? 256U : *alloc * 2U;
	q = realloc(*p, want * size);
	if (q == NULL) {
		ck->res->nomem = true;
		return false;
	}
	*p = q;
	*alloc = want;
	return true;
}

static bool
is_dir(const struct file *f)
{
	return (f->mode & S_IFMT) == S_IFDIR;
}

/* How -y can repair what is wrong with a name.  num is the directory. */
static struct t64_cure *
cure_add(struct set_ck *sc, enum t64_cure_kind kind, uint32_t num,
    uint32_t page, uint32_t off)
{
	static struct t64_cure none;
	struct t64_ck *ck = sc->ck;
	struct t64_cure *c;

	if (!grow(ck, (void **)&ck->cure, ck->ncure, &ck->cure_alloc,
	    sizeof(*c)))
		return &none;
	c = &ck->cure[ck->ncure++];
	memset(c, 0, sizeof(*c));
	c->kind = kind;
	c->set = sc->s->tag;
	c->num = num;
	c->cell = sc->f[num].cell;
	c->page = page;
	c->off = off;
	return c;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

/* The size of a file, and the frag that has the end of it */
static void
file_size(struct set_ck *sc, uint32_t num, const advfs_t64_stat_t *st,
    const advfs_map_t *map)
{
	struct t64_ck *ck = sc->ck;
	const int64_t size = (int64_t)ADVFS_R64((uint64_t)st->size);
	const uint32_t page = ADVFS_R32(st->fragPage);
	const uint32_t rest = (uint32_t)(size % ADVFS_PGSZ);
	const advfs_run_t *last = map->nrun > 0 ? &map->run[map->nrun - 1U] :
	    NULL;
	struct file *f = &sc->f[num];
	const char *why = NULL;

	if (size < 0) {
		advfs_t64_problem(ck, ERR, "%s: tag %u has the size %lld.",
		    sc->nm, num, (long long)size);
		return;
	}
	f->kb = ADVFS_R32(st->fragType);
	f->slot = ADVFS_R32(st->fragSlot);
	if (f->kb == 0) {
		/* The map can have a page more, which is not written yet */
		if ((f->mode & S_IFMT) == S_IFREG && map->err ==
		    ADVFS_MAP_OK && last != NULL && last->page + last->cnt -
		    1U > (uint64_t)size / ADVFS_PGSZ)
			advfs_t64_problem(ck, LEAK, "%s: tag %u has %u pages, "
			    "but its size is only %lld bytes.", sc->nm, num,
			    last->page + last->cnt, (long long)size);
		return;
	}
	if (f->kb > ADVFS_T64_FRAG_MAX)
		why = "has a size that no frag has";
	else if (is_dir(f))
		why = "belongs to a directory";
	else if (page != (uint64_t)size / ADVFS_PGSZ)
		why = "is not the last page";
	/* It keeps a larger one when the file gets a little shorter */
	else if (f->kb < (rest + KB - 1U) / KB)
		why = "is smaller than the last page";
	else if (map->err == ADVFS_MAP_OK && advfs_map_run(map, page) != NULL)
		why = "is for a page that has blocks, too";
	if (why == NULL)
		return;
	advfs_t64_problem(ck, ERR, "%s: the frag of tag %u (%u KB for page %u, "
	    "the file has %lld bytes) %s.", sc->nm, num, f->kb, page,
	    (long long)size, why);
	if (f->kb > ADVFS_T64_FRAG_MAX)
		f->kb = 0;
}

/* A short target is in the mcells, a long one in a page */
static void
link_target(struct set_ck *sc, uint32_t num, const advfs_t64_stat_t *st,
    const advfs_map_t *map)
{
	const advfs_t64_t *t = &sc->ck->t;
	const uint64_t size = ADVFS_R64((uint64_t)st->size);
	uint8_t pg[ADVFS_PGSZ];
	const void *rec;
	advfs_mcell_t mc;
	uint32_t len;

	rec = advfs_t64_rec(t, false, &sc->f[num].cell, ADVFS_T64_FS_DATA, 1,
	    &len, &mc);
	if (rec == NULL) {
		if (map->err != ADVFS_MAP_OK)
			return;		/* reported */
		len = advfs_t64_page(t, map, 0, pg) == ADVFS_E_OK ?
		    ADVFS_PGSZ : 0;
		rec = pg;
	}
	if (size == 0 || size > len || memchr(rec, 0, (size_t)size) != NULL)
		advfs_t64_problem(sc->ck, ERR, "%s: tag %u is a symbolic link "
		    "of %llu bytes, but its target is %s.", sc->nm, num,
		    (unsigned long long)size, len == 0 ? "lost" : "shorter");
}

static uint32_t
map_pages(const advfs_map_t *map)
{
	uint32_t i, n = 0;

	for (i = 0; i < map->nrun; i++)
		n += map->run[i].cnt;
	return n;
}

/* Whether a page of a file has no blocks.  Mostly that is a hole, but nothing
 * tells it from a page that the map has lost. */
static bool
lacks_pages(const struct file *f, const advfs_t64_stat_t *st,
    const advfs_map_t *map)
{
	const uint64_t size = ADVFS_R64((uint64_t)st->size);
	uint64_t need = (size + ADVFS_PGSZ - 1U) / ADVFS_PGSZ, have = 0, to;
	const advfs_run_t *r;
	uint32_t i;

	if (f->flags & F_DEAD)
		return false;
	/* The index of a directory has no size */
	if (f->flags & F_INDEX)
		need = map->npages;
	else if (!is_dir(f) && (f->mode & S_IFMT) != S_IFREG)
		return false;
	if (f->kb != 0)
		need = ADVFS_R32(st->fragPage);
	for (i = 0; i < map->nrun; i++) {
		r = &map->run[i];
		to = r->page + (uint64_t)r->cnt;
		if (r->blk < ADVFS_PERM_HOLE_START && r->page < need)
			have += (to < need ? to : need) - r->page;
	}
	return have < need;
}

/* The attributes of a file */
static void
file_check(struct set_ck *sc, uint32_t num)
{
	struct t64_ck *ck = sc->ck;
	struct file *f = &sc->f[num];
	const advfs_t64_attr_t *at;
	const advfs_t64_stat_t *sr;
	advfs_t64_stat_t st;
	advfs_mcell_t mc;
	advfs_file_t of;
	uint32_t len;
	int rc;

	rc = advfs_t64_file(sc->s, &f->cell, &of);
	if (rc == ADVFS_E_NOMEM)
		ck->res->nomem = true;
	if (rc != ADVFS_E_OK)
		return;			/* reported with the tables */
	at = advfs_rec_find(&of.mc, ADVFS_BSR_ATTR, sizeof(*at), NULL);
	if (at != NULL && (ADVFS_R16(at->deleteWithClone) != 0 ||
	    ADVFS_R32(at->state) != ADVFS_T64_BSRA_VALID))
		f->flags |= F_DEAD;
	f->pages = map_pages(&of.map);
	if (num == sc->s->frag_tag)
		goto out;
	if (advfs_t64_rec(&ck->t, false, &f->cell, ADVFS_T64_INDEX_FILE, 0,
	    &len, &mc) != NULL) {
		f->flags |= F_INDEX;
		/* Else it can be another record with a wrong type */
		if (len != sizeof(advfs_t64_index_t))
			advfs_t64_problem(ck, ERR, "%s: tag %u has a record of "
			    "an index with %u bytes.", sc->nm, num, len);
		memset(&st, 0, sizeof(st));
		ck->nlacks += lacks_pages(f, &st, &of.map);
		goto out;
	}
	sr = advfs_t64_rec(&ck->t, false, &f->cell, ADVFS_BMTR_FS_STAT,
	    sizeof(*sr), NULL, &mc);
	if (sr == NULL) {
		if (!(f->flags & F_DEAD))
			advfs_t64_problem(ck, ERR, "%s: tag %u has no "
			    "attributes.", sc->nm, num);
		goto out;
	}
	st = *sr;
	f->flags |= F_STAT;
	f->mode = ADVFS_R32(st.mode);
	f->uid = ADVFS_R32(st.uid);
	f->gid = ADVFS_R32(st.gid);
	f->nlink = ADVFS_R32(st.nlink);
	if (ck->t.version < ADVFS_T64_RBMT_VERSION)
		f->nlink &= 0xffffU;
	f->dir.num = ADVFS_R32(st.dir_tag.num);
	f->dir.seq = ADVFS_R32(st.dir_tag.seq);
	switch (f->mode & S_IFMT) {
	case S_IFREG:
	case S_IFDIR:
	case S_IFLNK:
	case S_IFCHR:
	case S_IFBLK:
	case S_IFIFO:
	case S_IFSOCK:
		break;
	default:
		advfs_t64_problem(ck, ERR, "%s: tag %u has the mode %o, which "
		    "is no kind of file.", sc->nm, num, f->mode);
	}
	file_size(sc, num, &st, &of.map);
	ck->nlacks += lacks_pages(f, &st, &of.map);
	if ((f->mode & S_IFMT) == S_IFLNK)
		link_target(sc, num, &st, &of.map);
	if (is_dir(f))
		ck->res->ndirs++;
out:
	advfs_map_free(&of.map);
}

/* ------------------------------------------------------------------ */
/* Index of a directory                                               */
/* ------------------------------------------------------------------ */

/* was: idx_hash_filename_int(), where a char has a sign */
static uint64_t
name_hash(const char *s)
{
	uint64_t h = 0, g;

	for (; *s != '\0'; s++) {
		h = (h << 4) + (uint64_t)(int64_t)(signed char)*s;
		g = h & 0xf000000000000000ULL;
		h ^= g >> 56;
		h &= ~g;
	}
	return h << 8;
}

struct tree {
	struct set_ck	*sc;
	const advfs_map_t *map;
	uint32_t	 left;		/* pages that were not used yet */
	int64_t		 next[ADVFS_T64_IDX_LEVELS + 1U];	/* the page
					 * before leads to it, -2: none yet */
	int64_t		 prev[ADVFS_T64_IDX_LEVELS + 1U];	/* that page */
	bool		 space;		/* the tree of the free space */
	struct leaves	*lv;
	uint64_t	 key;		/* the last one of the leaves */
	const char	*why;
};

/* All leaves below a page.  False: something is wrong with the tree. */
static bool
tree_walk(struct tree *tr, uint32_t page, uint32_t level)
{
	advfs_t64_idx_page_t *pg;
	uint64_t key;
	uint32_t i, n;

	if (tr->left == 0) {
		tr->why = tr->lv->n == 0 && map_pages(tr->map) == 0 ?
		    "has no page" : "uses a page twice";
		return false;
	}
	tr->left--;
	pg = malloc(sizeof(*pg));
	if (pg == NULL) {
		tr->sc->ck->res->nomem = true;
		return false;
	}
	if (advfs_t64_page(&tr->sc->ck->t, tr->map, page, pg) != ADVFS_E_OK)
		tr->why = "leads to a page that cannot be read";
	else if (ADVFS_R64(pg->count) > ADVFS_T64_IDX_NODES)
		tr->why = "has a page with too many entries";
	else if (tr->next[level] != -2 && tr->next[level] != (int64_t)page)
		tr->why = "has pages that do not lead to the next one";
	/* In the tree of the names it only tells if a page is the first one */
	else if (tr->space ? (int32_t)ADVFS_R32((uint32_t)pg->left) !=
	    tr->prev[level] : (pg->left != 0) != (tr->prev[level] == -1))
		tr->why = "has pages that do not lead to the one before";
	if (tr->why != NULL)
		goto out;
	n = (uint32_t)ADVFS_R64(pg->count);
	tr->next[level] = (int32_t)ADVFS_R32((uint32_t)pg->right);
	tr->prev[level] = page;
	for (i = 0; i < n && tr->why == NULL; i++) {
		key = ADVFS_R64(pg->e[i].key);
		if (level == 0) {
			if (tr->lv->n > 0 && key < tr->key)
				tr->why = "is not in order";
			tr->key = key;
			if (!grow(tr->sc->ck, (void **)&tr->lv->e, tr->lv->n,
			    &tr->lv->alloc, sizeof(*tr->lv->e)))
				goto out;
			tr->lv->e[tr->lv->n].key = key;
			tr->lv->e[tr->lv->n].val = ADVFS_R64(pg->e[i].val);
			tr->lv->n++;
			continue;
		}
		if (ADVFS_R64(pg->e[i].val) >= tr->map->npages)
			tr->why = "leads to a page that does not exist";
		else if (!tree_walk(tr, (uint32_t)ADVFS_R64(pg->e[i].val),
		    level - 1U))
			break;
		/* The last page of a level has all that is higher */
		else if (tr->lv->n > 0 && tr->key > key &&
		    (i + 1U < n || tr->next[level] >= 0))
			tr->why = "has a page with the wrong highest entry";
	}
	free(pg);
	return tr->why == NULL && i == n;
out:
	free(pg);
	return false;
}

static const char *
tree_load(struct set_ck *sc, const advfs_map_t *map, uint32_t root,
    uint32_t levels, bool space, struct leaves *lv)
{
	struct tree tr;
	uint32_t i;

	memset(&tr, 0, sizeof(tr));
	tr.sc = sc;
	tr.map = map;
	tr.left = map_pages(map);
	tr.lv = lv;
	tr.space = space;
	if (levels > ADVFS_T64_IDX_LEVELS)
		return "has too many levels";
	for (i = 0; i <= levels; i++) {
		tr.next[i] = -2;
		tr.prev[i] = -1;
	}
	if (!tree_walk(&tr, root, levels))
		return tr.why;
	for (i = 0; i <= levels; i++) {
		if (tr.next[i] != -1)
			return "does not have all of its pages";
	}
	return NULL;
}

static int
entry_cmp(const void *a, const void *b)
{
	const struct entry *x = a, *y = b;

	if (x->hash != y->hash)
		return x->hash < y->hash ? -1 : 1;
	return x->off < y->off ? -1 : x->off > y->off;
}

static int
leaf_cmp(const void *a, const void *b)
{
	const advfs_t64_idx_entry_t *x = a, *y = b;

	if (x->key != y->key)
		return x->key < y->key ? -1 : 1;
	return x->val < y->val ? -1 : x->val > y->val;
}

/* Whether the tree of the names has those of the directory, sorted by hash */
static const char *
names_compare(const struct entries *names, struct leaves *lv)
{
	uint32_t i;

	if (lv->n != names->n)
		return lv->n < names->n ? "does not have all names" :
		    "has more names than the directory";
	/* Names with the same hash can be in any order */
	if (lv->n > 0)
		qsort(lv->e, lv->n, sizeof(*lv->e), leaf_cmp);
	for (i = 0; i < lv->n; i++) {
		if (lv->e[i].key != names->e[i].hash ||
		    lv->e[i].val != names->e[i].off)
			return "has other names than the directory";
	}
	return NULL;
}

/* Whether the other tree has the free space of the directory */
static const char *
space_compare(const struct entries *all, const struct leaves *lv)
{
	const struct entry *e;
	uint64_t sum = 0, from, to;
	uint32_t i, k = 0;
	bool in;

	for (i = 0; i < lv->n; i++) {
		if (lv->e[i].val > UINT32_MAX || (i > 0 && lv->e[i - 1U].key +
		    lv->e[i - 1U].val > lv->e[i].key))
			return "has free space twice";
		sum += lv->e[i].val;
	}
	for (i = 0; i < all->n; i++) {
		e = &all->e[i];
		while (k < lv->n && lv->e[k].key + lv->e[k].val <= e->off)
			k++;
		from = k < lv->n ? lv->e[k].key : UINT64_MAX;
		to = k < lv->n ? from + lv->e[k].val : UINT64_MAX;
		in = from < e->off + e->size;
		if (e->used && in)
			return "says that a name is free space";
		if (!e->used && (!in || from > e->off || to <
		    e->off + e->size)) {
			if (!in && e->lost)
				continue;
			return "does not have all of the free space";
		}
		if (!e->used)
			sum -= e->size;
	}
	return sum != 0 ? "has free space that is not there" : NULL;
}

/* Whether advfsdb metadump has left the index out */
static bool
index_left_out(struct set_ck *sc, const advfs_map_t *map, uint32_t root)
{
	advfs_t64_idx_page_t *pg = malloc(sizeof(*pg));
	bool res = false;

	if (pg == NULL)
		sc->ck->res->nomem = true;
	else if (advfs_t64_page(&sc->ck->t, map, root, pg) == ADVFS_E_OK)
		res = pg->count == 0 && memcmp(pg->e, ADVFS_T64_IDX_LEFT_OUT,
		    sizeof(ADVFS_T64_IDX_LEFT_OUT)) == 0;
	free(pg);
	return res;
}

static void
index_check(struct set_ck *sc, uint32_t num, struct entries *all,
    const struct entries *names, bool broken)
{
	struct t64_ck *ck = sc->ck;
	const advfs_tag_t *tp;
	const advfs_t64_index_t *ip;
	advfs_t64_index_t ix;
	struct leaves lv = { NULL, 0, 0 };
	const char *why = NULL;
	advfs_mcell_t mc;
	advfs_tag_t tag;
	advfs_file_t f;
	int rc;

	tp = advfs_t64_rec(&ck->t, false, &sc->f[num].cell,
	    ADVFS_T64_DIR_INDEX, sizeof(*tp), NULL, &mc);
	if (tp == NULL)
		return;			/* it works without, only slower */
	tag.num = ADVFS_R32(tp->num);
	tag.seq = ADVFS_R32(tp->seq);
	if (tag.num >= sc->nf || !(sc->f[tag.num].flags & F_INDEX) ||
	    sc->f[tag.num].seq != tag.seq)
		why = "does not exist";
	else if (sc->f[tag.num].flags & F_INDEXED)
		why = "is that of another directory, too";
	if (why != NULL)
		goto out;
	sc->f[tag.num].flags |= F_INDEXED;
	sc->f[num].idx_pages = sc->f[tag.num].pages;
	ip = advfs_t64_rec(&ck->t, false, &sc->f[tag.num].cell,
	    ADVFS_T64_INDEX_FILE, sizeof(*ip), NULL, &mc);
	if (ip == NULL) {
		why = "does not say where it begins";
		goto out;
	}
	ix.fname_page = ADVFS_R32(ip->fname_page);
	ix.ffree_page = ADVFS_R32(ip->ffree_page);
	ix.fname_levels = ADVFS_R32(ip->fname_levels);
	ix.ffree_levels = ADVFS_R32(ip->ffree_levels);
	rc = advfs_t64_file(sc->s, &sc->f[tag.num].cell, &f);
	if (rc != ADVFS_E_OK) {
		ck->res->nomem |= rc == ADVFS_E_NOMEM;
		return;
	}
	if (f.map.err != ADVFS_MAP_OK)
		goto done;		/* reported */
	if (index_left_out(sc, &f.map, ix.fname_page) &&
	    index_left_out(sc, &f.map, ix.ffree_page)) {
		ck->nleft_out++;
		goto done;
	}
	why = tree_load(sc, &f.map, ix.fname_page, ix.fname_levels,
	    false, &lv);
	if (why == NULL && !broken && !ck->res->nomem)
		why = names_compare(names, &lv);
	lv.n = 0;
	if (why == NULL && !ck->res->nomem)
		why = tree_load(sc, &f.map, ix.ffree_page, ix.ffree_levels,
		    true, &lv);
	if (why == NULL && !broken && !ck->res->nomem)
		why = space_compare(all, &lv);
done:
	free(lv.e);
	advfs_map_free(&f.map);
out:
	if (why != NULL) {
		advfs_t64_problem(ck, NAME, "%s: the index of directory %u "
		    "(tag %u) %s.", sc->nm, num, tag.num, why);
		(void)cure_add(sc, CURE_INDEX, num, 0, 0);
	}
}

/* ------------------------------------------------------------------ */
/* Directories                                                        */
/* ------------------------------------------------------------------ */

/* The first two entries of a directory.  False: it can be that of another
 * file. */
static bool
dots_check(struct set_ck *sc, uint32_t num, const advfs_dirent_t *de,
    uint32_t first, const char *nm)
{
	const char *want = first == 1U ? "." : "..";
	struct file *f = &sc->f[num];
	const bool named = strcmp(de->name, want) == 0;

	if (first == 2U)
		f->dotdot = de->tag;
	if (named && (first == 1U ? de->tag.num == num &&
	    de->tag.seq == f->seq : de->tag.num == f->dir.num &&
	    de->tag.seq == f->dir.seq))
		return true;
	if (!named && de->tag.num != (first == 1U ? num : f->dir.num)) {
		advfs_t64_problem(sc->ck, ERR, "%s: directory %u has \"%s\" for "
		    "tag %u where \"%s\" has to be.", sc->nm, num, nm,
		    de->tag.num, want);
		return false;
	}
	if (first == 1U)
		f->flags |= F_DOT;
	else if (!named)
		f->flags |= F_DOTDOT;
	if (named && first == 2U)
		advfs_t64_problem(sc->ck, NAME, "%s: directory %u says that it "
		    "is in %u, but its \"..\" is %u.", sc->nm, num, f->dir.num,
		    de->tag.num);
	else
		advfs_t64_problem(sc->ck, NAME, "%s: directory %u has \"%s\" "
		    "for tag %u as its \"%s\".", sc->nm, num, nm, de->tag.num,
		    want);
	return true;
}

/* One that has a name, at page, off.  first: 1 and 2 are the first two of the
 * directory. */
static void
name_check(struct set_ck *sc, uint32_t num, const advfs_dirent_t *de,
    uint32_t page, uint32_t off, uint32_t first)
{
	struct t64_ck *ck = sc->ck;
	char nm[4U * ADVFS_DIR_MAX_NAME + 8U];
	const char *why = NULL;
	struct t64_cure *c;
	struct file *f;
	bool other;

	(void)advfs_name_str(de->name, de->namelen, nm, sizeof(nm));
	f = de->tag.num < sc->nf ? &sc->f[de->tag.num] : NULL;
	if (first <= 2U) {
		(void)dots_check(sc, num, de, first, nm);
		return;
	}
	if (f == NULL || !(f->flags & F_USED))
		why = "does not exist";
	else if (f->seq != de->tag.seq)
		why = "is another file now";
	else if (f->flags & F_INDEX) {
		/* It can be a file whose attributes are damaged */
		advfs_t64_problem(ck, ERR, "%s: directory %u has the name "
		    "\"%s\" for tag %u, which is the index of a directory.",
		    sc->nm, num, nm, de->tag.num);
		return;
	} else if (de->tag.num == sc->s->frag_tag)
		why = "is no file that can have a name";
	else if (de->tag.num > ROOT_TAG && de->tag.num <=
	    LAST_ROOT_TAG && num != ROOT_TAG)
		why = "can only be in the root directory";
	if (why != NULL) {
		advfs_t64_problem(ck, NAME, "%s: directory %u has the name "
		    "\"%s\" for tag %u, which %s.", sc->nm, num, nm,
		    de->tag.num, why);
		c = cure_add(sc, CURE_DROP, num, page, off);
		if (f != NULL && (f->flags & F_USED) &&
		    de->tag.num > LAST_ROOT_TAG &&
		    de->tag.num != sc->s->frag_tag)
			c->tag.num = de->tag.num;
		return;
	}
	f->found++;
	if (strcmp(de->name, ".") == 0 || strcmp(de->name, "..") == 0) {
		advfs_t64_problem(ck, NAME, "%s: directory %u has \"%s\" twice.",
		    sc->nm, num, nm);
		(void)cure_add(sc, CURE_DROP, num, page, off);
		return;
	}
	if (!is_dir(f))
		return;
	if (f->parent != 0 || de->tag.num == ROOT_TAG) {
		advfs_t64_problem(ck, NAME, "%s: directory %u has a second name, "
		    "\"%s\" in directory %u.", sc->nm, de->tag.num, nm, num);
		/* The one that the directory knows of stays */
		other = de->tag.num != ROOT_TAG && f->dir.num == num &&
		    f->parent != num;
		if (!other) {
			(void)cure_add(sc, CURE_DROP, num, page, off);
			return;
		}
		(void)cure_add(sc, CURE_DROP, f->parent, f->name_page,
		    f->name_off);
	}
	f->parent = num;
	f->name_page = page;
	f->name_off = off;
}

/* Whether this name is not needed, as the file has others */
static bool
more_names(const struct set_ck *sc, uint32_t num)
{
	return num >= sc->nf || !(sc->f[num].flags & F_USED) ||
	    (!is_dir(&sc->f[num]) && sc->f[num].found > 1U);
}

/* Of a name that is there twice, the one stays that its file needs */
static void
names_once(struct set_ck *sc)
{
	struct t64_cure *c;
	uint32_t i, p;

	for (i = 0; i < sc->ck->ncure; i++) {
		c = &sc->ck->cure[i];
		if (c->kind != CURE_TWICE || c->set != sc->s->tag ||
		    c->other == 0 || more_names(sc, c->tag.num) ||
		    !more_names(sc, c->other))
			continue;
		p = c->page;
		c->page = c->page2;
		c->page2 = p;
		p = c->off;
		c->off = c->off2;
		c->off2 = p;
	}
}

/* If a name is for an older file with the same tag, and the one of now has no
 * name but says that it is in this directory, the number in the name is wrong.
 */
static void
names_again(struct set_ck *sc)
{
	struct t64_ck *ck = sc->ck;
	struct t64_cure *c;
	struct file *f;
	uint32_t i;

	for (i = 0; i < ck->ncure; i++) {
		c = &ck->cure[i];
		if (c->kind != CURE_DROP || c->set != sc->s->tag ||
		    c->tag.num == 0)
			continue;
		f = &sc->f[c->tag.num];
		/* Or if it says that it has more names than were found */
		if (is_dir(f) ? f->parent != 0 : f->found != 0 &&
		    f->found >= f->nlink)
			continue;
		if ((is_dir(f) || f->found == 0) && (f->dir.num != c->num ||
		    f->dir.seq != sc->f[c->num].seq))
			continue;
		c->kind = CURE_TAG;
		c->tag.seq = f->seq;
		f->found++;
		if (is_dir(f)) {
			f->parent = c->num;
			f->name_page = c->page;
			f->name_off = c->off;
		}
	}
}

/* Whether each directory is where it says.  Only after all names were seen.
 * "." and ".." count for where they have to lead, as they are corrected. */
static void
parents_check(struct set_ck *sc)
{
	struct t64_cure *c;
	uint32_t i, k, up;
	struct file *f;

	for (i = 1; i < sc->nf; i++) {
		f = &sc->f[i];
		if (!is_dir(f))
			continue;
		up = i == ROOT_TAG ? ROOT_TAG : f->parent;
		if (f->flags & F_DOT) {
			c = cure_add(sc, CURE_DOT, i, 0, 0);
			c->tag.num = i;
			c->tag.seq = f->seq;
		}
		f->found++;
		k = up != 0 ? up : f->dotdot.num;
		if (k != 0 && k < sc->nf)
			sc->f[k].found++;
		if (up == 0)
			continue;	/* reported with the links */
		if (f->dir.num != up || f->dir.seq != sc->f[up].seq) {
			advfs_t64_problem(sc->ck, NAME, "%s: directory %u is in "
			    "%u, but says that it is in %u.", sc->nm, i, up,
			    f->dir.num);
			c = cure_add(sc, CURE_PARENT, i, 0, 0);
			c->tag.num = up;
			c->tag.seq = sc->f[up].seq;
		}
		if ((f->flags & F_DOTDOT) || f->dotdot.num != up ||
		    f->dotdot.seq != sc->f[up].seq) {
			c = cure_add(sc, CURE_DOTDOT, i, 0, 0);
			c->tag.num = up;
			c->tag.seq = sc->f[up].seq;
		}
	}
}

/* A page of a directory.  False: a part of it cannot be used. */
static bool
dir_page(struct set_ck *sc, uint32_t num, uint32_t page, uint8_t *pg,
    struct entries *all, struct entries *names)
{
	struct t64_ck *ck = sc->ck;
	advfs_dir_block_t db;
	advfs_dirent_t de;
	struct entry *e;
	uint32_t off, size, last = 0, k, seq, nent = 0;
	uint16_t v16, nlen;
	bool ok = true;
	int kind;

	for (off = 0; off < ADVFS_PGSZ; off += size) {
		size = 0;
		if (ADVFS_DIRBLKSIZ - off % ADVFS_DIRBLKSIZ >=
		    ADVFS_DIR_ENTRY_MIN) {
			memcpy(&v16, pg + off + 4, sizeof(v16));
			size = ADVFS_R16(v16);
		}
		if (size < ADVFS_DIR_ENTRY_MIN || size % 4U != 0 ||
		    size > ADVFS_DIRBLKSIZ - off % ADVFS_DIRBLKSIZ) {
			advfs_t64_problem(ck, ERR, "%s: directory %u, page %u: "
			    "the entry at %u has a size of %u bytes.", sc->nm,
			    num, page, off, size);
			return false;
		}
		/* The last one has the end of the page in its size */
		if (off + size == ADVFS_PGSZ) {
			last = off;
			v16 = ADVFS_W16((uint16_t)(off < ADVFS_DIR_USABLE_SZ ?
			    ADVFS_DIR_USABLE_SZ - off : 0));
			memcpy(pg + off + 4, &v16, sizeof(v16));
		}
		if (off > ADVFS_DIR_USABLE_SZ - ADVFS_DIR_ENTRY_MIN) {
			memset(&de, 0, sizeof(de));
			kind = 0;
		} else {
			kind = advfs_dirent_decode(pg, off, &de);
		}
		if (kind < 0) {
			advfs_t64_problem(ck, ERR, "%s: directory %u, page %u: "
			    "the entry at %u is damaged.", sc->nm, num, page,
			    off);
			ok = false;
		}
		/* Tru64 reads the name up to its end */
		if (kind == 1 && pg[off + 8U + de.namelen] != 0)
			advfs_t64_problem(ck, ERR, "%s: directory %u, page %u: "
			    "the name at %u has no end.", sc->nm, num, page,
			    off);
		nent++;
		if (kind == 1)
			name_check(sc, num, &de, page, off, page == 0 ?
			    nent : 3U);
		else if (page == 0 && nent <= 2U && kind == 0) {
			advfs_t64_problem(ck, NAME, "%s: directory %u has no "
			    "\"%s\".", sc->nm, num, nent == 1U ? "." : "..");
			sc->f[num].flags |= nent == 1U ? F_DOT : F_DOTDOT;
		}
		if (!grow(ck, (void **)&all->e, all->n, &all->alloc,
		    sizeof(*all->e)))
			return false;
		e = &all->e[all->n++];
		e->off = (uint64_t)page * ADVFS_PGSZ + off;
		e->size = size;
		e->used = kind != 0;
		e->hash = kind == 1 ? name_hash(de.name) : 0;
		e->lost = false;
		e->dots = page == 0 && nent <= 2U;
		if (kind == 0) {
			memcpy(&nlen, pg + off + 6, sizeof(nlen));
			k = (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(ADVFS_R16(nlen));
			if (k + sizeof(advfs_tag_t) <= size && off + k +
			    sizeof(advfs_tag_t) <= ADVFS_PGSZ) {
				memcpy(&seq, pg + off + k + 4U, sizeof(seq));
				e->lost = seq == UINT32_MAX;
			}
			continue;
		}
		if (kind != 1)
			continue;
		if (!grow(ck, (void **)&names->e, names->n, &names->alloc,
		    sizeof(*names->e)))
			return false;
		names->e[names->n++] = *e;
	}
	memcpy(&db, pg + ADVFS_DIR_BLOCK_OFF, sizeof(db));
	if (ADVFS_R32(db.lastEntry_offset) != last) {
		(void)cure_add(sc, CURE_LAST, num, page, last);
		advfs_t64_problem(ck, NAME, "%s: directory %u, page %u: the last "
		    "entry is at %u, but the page says %u.", sc->nm, num, page,
		    last, ADVFS_R32(db.lastEntry_offset));
	}
	if (ADVFS_R32(db.pageType) != ADVFS_DIR_PAGE_SEQ) {
		(void)cure_add(sc, CURE_LAST, num, page, last);
		advfs_t64_problem(ck, NAME, "%s: directory %u, page %u has the "
		    "type %u.", sc->nm, num, page, ADVFS_R32(db.pageType));
	}
	return ok;
}

/* The name at a place of the directory, for a comparison */
static bool
name_at(const struct set_ck *sc, const advfs_map_t *map, uint64_t at,
    advfs_dirent_t *de)
{
	const uint32_t off = (uint32_t)(at % ADVFS_PGSZ);
	uint8_t pg[ADVFS_PGSZ];
	uint16_t v16;

	if (off > ADVFS_DIR_USABLE_SZ - ADVFS_DIR_ENTRY_MIN ||
	    advfs_t64_page(&sc->ck->t, map, (uint32_t)(at / ADVFS_PGSZ), pg) !=
	    ADVFS_E_OK)
		return false;
	memcpy(&v16, pg + off + 4, sizeof(v16));
	if (ADVFS_R16(v16) > ADVFS_DIR_USABLE_SZ - off) {
		v16 = ADVFS_W16((uint16_t)(ADVFS_DIR_USABLE_SZ - off));
		memcpy(pg + off + 4, &v16, sizeof(v16));
	}
	return advfs_dirent_decode(pg, off, de) == 1;
}

static void
names_twice(struct set_ck *sc, uint32_t num, const advfs_map_t *map,
    const struct entries *names)
{
	char nm[4U * ADVFS_DIR_MAX_NAME + 8U];
	const struct entry *e = names->e;
	advfs_dirent_t a, b;
	struct t64_cure *c;
	uint32_t i, k;
	bool same;

	for (i = 1; i < names->n; i++) {
		/* One in place of "." or ".." gets the right name */
		if (e[i].hash != e[i - 1U].hash || e[i].dots ||
		    !name_at(sc, map, e[i].off, &b))
			continue;
		/* Others with the same hash can be between the two */
		for (k = i, same = false; !same && k > 0 && i - k < 100U &&
		    e[k - 1U].hash == e[i].hash; k--)
			same = !e[k - 1U].dots &&
			    name_at(sc, map, e[k - 1U].off, &a) &&
			    strcmp(a.name, b.name) == 0;
		if (!same)
			continue;
		advfs_t64_problem(sc->ck, NAME, "%s: directory %u has the name "
		    "\"%s\" twice.", sc->nm, num, advfs_name_str(b.name,
		    b.namelen, nm, sizeof(nm)));
		c = cure_add(sc, CURE_TWICE, num, (uint32_t)(e[i].off /
		    ADVFS_PGSZ), (uint32_t)(e[i].off % ADVFS_PGSZ));
		c->tag.num = b.tag.num;
		c->page2 = (uint32_t)(e[k].off / ADVFS_PGSZ);
		c->off2 = (uint32_t)(e[k].off % ADVFS_PGSZ);
		c->other = a.tag.num;
	}
}

/* Whether a page behind the end of a directory has names of files that exist.
 * Then the size can be wrong, and not the page. */
static bool
names_behind(const struct set_ck *sc, const advfs_map_t *map, uint32_t end)
{
	const struct file *f;
	uint32_t i, page, off, size;
	uint8_t pg[ADVFS_PGSZ];
	advfs_dirent_t de;
	uint16_t v16;

	for (i = 0; i < map->nrun; i++) {
		page = map->run[i].page > end ? map->run[i].page : end;
		for (; page < map->run[i].page + map->run[i].cnt; page++) {
			/* What cannot be read can have them, too */
			if (map->run[i].blk < ADVFS_PERM_HOLE_START &&
			    advfs_t64_page(&sc->ck->t, map, page, pg) !=
			    ADVFS_E_OK)
				return true;
			for (off = 0; off <= ADVFS_DIR_USABLE_SZ -
			    ADVFS_DIR_ENTRY_MIN; off += size) {
				memcpy(&v16, pg + off + 4, sizeof(v16));
				size = ADVFS_R16(v16);
				if (size < ADVFS_DIR_ENTRY_MIN || size % 4U)
					break;
				if (!name_at(sc, map, (uint64_t)page *
				    ADVFS_PGSZ + off, &de) ||
				    de.tag.num >= sc->nf)
					continue;
				f = &sc->f[de.tag.num];
				if ((f->flags & F_USED) &&
				    f->seq == de.tag.seq)
					return true;
			}
		}
	}
	return false;
}

static void
dir_check(struct set_ck *sc, uint32_t num)
{
	struct t64_ck *ck = sc->ck;
	struct entries all = { NULL, 0, 0 }, names = { NULL, 0, 0 };
	uint8_t pg[ADVFS_PGSZ];
	uint32_t i, k, at = 0, end;
	bool broken = false;
	advfs_file_t f;
	int rc;

	rc = advfs_t64_file(sc->s, &sc->f[num].cell, &f);
	if (rc != ADVFS_E_OK) {
		ck->res->nomem |= rc == ADVFS_E_NOMEM;
		return;
	}
	if (f.attr.size <= 0 || f.attr.size % ADVFS_PGSZ != 0 ||
	    f.attr.size / ADVFS_PGSZ > UINT32_MAX) {
		advfs_t64_problem(ck, ERR, "%s: directory %u has the size %lld, "
		    "which is not one of whole pages.", sc->nm, num,
		    (long long)f.attr.size);
		end = f.map.npages;
	} else {
		end = (uint32_t)(f.attr.size / ADVFS_PGSZ);
	}
	for (i = 0; i < f.map.nrun && !ck->res->nomem; i++) {
		const advfs_run_t *r = &f.map.run[i];

		if (r->page != at || at >= end)
			break;
		for (k = 0; k < r->cnt && at < end && !ck->res->nomem;
		    k++, at++) {
			if (advfs_t64_page(&ck->t, &f.map, at, pg) !=
			    ADVFS_E_OK) {
				advfs_t64_problem(ck, ERR, "%s: page %u of "
				    "directory %u cannot be read.", sc->nm,
				    at, num);
				broken = true;
			} else if (!dir_page(sc, num, at, pg, &all, &names)) {
				broken = true;
			}
		}
	}
	if (at < end && f.map.err == ADVFS_MAP_OK && !ck->res->nomem)
		advfs_t64_problem(ck, ERR, "%s: directory %u has %u pages, but "
		    "page %u has no blocks.", sc->nm, num, end, at);
	else if (map_pages(&f.map) > end && names_behind(sc, &f.map, end))
		advfs_t64_problem(ck, ERR, "%s: directory %u has %u pages "
		    "behind its end, and there are names in them.", sc->nm, num,
		    map_pages(&f.map) - end);
	else if (map_pages(&f.map) > end)
		advfs_t64_problem(ck, LEAK, "%s: directory %u has %u pages "
		    "behind its end.", sc->nm, num, map_pages(&f.map) - end);
	broken |= at < end;
	if (names.n > 0)
		qsort(names.e, names.n, sizeof(*names.e), entry_cmp);
	if (!ck->res->nomem) {
		names_twice(sc, num, &f.map, &names);
		index_check(sc, num, &all, &names, broken);
	}
	free(all.e);
	free(names.e);
	advfs_map_free(&f.map);
}

/* Whether the way up from each directory ends at the root */
static void
dirs_rooted(struct set_ck *sc)
{
	struct file *f = sc->f;
	uint32_t i, k, n;

	for (i = 1; i < sc->nf; i++) {
		if (!is_dir(&f[i]) || (f[i].flags & F_ROOTED))
			continue;
		for (k = i; k != ROOT_TAG && f[k].parent != 0 &&
		    !(f[k].flags & (F_WALK | F_ROOTED)); k = f[k].parent)
			f[k].flags |= F_WALK;
		/* One without a name is reported with the links */
		if (f[k].flags & F_WALK) {
			advfs_t64_problem(sc->ck, NAME, "%s: directory %u is in "
			    "itself, and no way leads there from the root.",
			    sc->nm, k);
			(void)cure_add(sc, CURE_TWICE, f[k].parent,
			    f[k].name_page, f[k].name_off);
		}
		for (k = i; f[k].flags & F_WALK; k = n) {
			n = f[k].parent;
			f[k].flags = (f[k].flags & ~F_WALK) | F_ROOTED;
		}
	}
}

/* No directory has this index.  One with attributes is not only that. */
static void
index_unused(struct set_ck *sc, uint32_t num)
{
	const advfs_cell_ref_t *cell = &sc->f[num].cell;
	advfs_mcell_t mc;
	uint32_t len;
	const char *why = "";

	/* It is the index that -y took from a directory if its record is right.
	 * Its pages can be damaged then. */
	if (advfs_t64_rec(&sc->ck->t, false, cell, ADVFS_BMTR_FS_STAT, 0, NULL,
	    &mc) != NULL)
		why = ", and it has the attributes of a file";
	else if (advfs_t64_rec(&sc->ck->t, false, cell, ADVFS_T64_INDEX_FILE, 0,
	    &len, &mc) == NULL || len != sizeof(advfs_t64_index_t))
		why = ", and its record is damaged";
	advfs_t64_problem(sc->ck, why[0] != 0 ? ERR : NAME, "%s: tag %u is the "
	    "index of a directory, but no directory has it%s.", sc->nm, num,
	    why);
	if (why[0] == 0)
		(void)cure_add(sc, CURE_UNUSED, num, 0, 0);
}

/* Whether a file can get a name in the directory where it says that it is.  Not
 * in one that is in the file itself.  Others on the way up without a name get
 * one as well. */
static bool
can_stay(const struct set_ck *sc, uint32_t num)
{
	const struct file *f = &sc->f[num], *d;
	uint32_t up, left = sc->nf;

	do {
		up = f->parent;
		if (up == 0) {
			up = f->dir.num;
			d = up != 0 && up < sc->nf ? &sc->f[up] : NULL;
			if (d == NULL || !is_dir(d) || d->seq != f->dir.seq)
				return f != &sc->f[num];
		}
		if (up == num)
			return false;
		f = &sc->f[up];
	} while (up != ROOT_TAG && left-- > 0);
	return true;
}

/* A file without a name gets one where it says that it is, or in the root
 * directory.  Tru64 has no lost+found, and its fixfdmn does the same. */
static void
name_lost(struct set_ck *sc, uint32_t num)
{
	const struct file *f = &sc->f[num];
	const bool there = num > LAST_ROOT_TAG && can_stay(sc, num);
	struct t64_cure *c;

	if (num == ROOT_TAG || !is_dir(&sc->f[ROOT_TAG])) {
		advfs_t64_problem(sc->ck, ERR, "%s: there is no root "
		    "directory.", sc->nm);
		return;
	}
	if (num > LAST_ROOT_TAG && f->dir.num != 0 && f->dir.num < sc->nf &&
	    f->dir.num != sc->s->frag_tag &&
	    (sc->f[f->dir.num].flags & F_USED) &&
	    sc->f[f->dir.num].seq == f->dir.seq && !is_dir(&sc->f[f->dir.num])) {
		/* Its name can be there, if only the mode is damaged */
		advfs_t64_problem(sc->ck, ERR, "%s: tag %u says that it is in "
		    "%u, which is no directory.", sc->nm, num, f->dir.num);
		return;
	}
	c = cure_add(sc, CURE_NAME, there ? f->dir.num : ROOT_TAG, 0, 0);
	c->tag.num = num;
	c->tag.seq = f->seq;
	c->file = f->cell;
	c->root = sc->f[ROOT_TAG].cell;
	c->is_dir = is_dir(f);
	c->other = f->dir.num != c->num || f->dir.seq != sc->f[c->num].seq;
}

/* Whether a name that leads nowhere is in the directory of this file.  It can
 * be that of the file. */
static bool
name_dropped(const struct set_ck *sc, const struct file *f)
{
	const struct t64_cure *c;
	uint32_t i;

	for (i = 0; i < sc->ck->ncure; i++) {
		c = &sc->ck->cure[i];
		if (c->kind == CURE_DROP && c->set == sc->s->tag &&
		    c->num == f->dir.num)
			return true;
	}
	return false;
}

static void
links_check(struct set_ck *sc)
{
	struct t64_ck *ck = sc->ck;
	const struct file *f;
	uint32_t i;

	for (i = 1; i < sc->nf; i++) {
		f = &sc->f[i];
		if ((f->flags & (F_INDEX | F_INDEXED | F_DEAD)) == F_INDEX)
			index_unused(sc, i);
		if ((f->flags & F_DEAD) && f->found > 0 && sc->s->orig_tag == 0)
			advfs_t64_problem(ck, ERR, "%s: tag %u has a name, but "
			    "says that it was deleted.", sc->nm, i);
		if (!(f->flags & F_STAT) || (f->flags & F_DEAD))
			continue;
		if (f->found == 0 && f->nlink == 0 && name_dropped(sc, f))
			advfs_t64_problem(ck, ERR, "%s: tag %u has no link, but "
			    "a name in its directory leads nowhere.", sc->nm,
			    i);
		else if (f->found == 0 && f->nlink == 0)
			advfs_t64_problem(ck, LEAK, "%s: tag %u was deleted "
			    "while it was in use, and is still there.", sc->nm,
			    i);
		else if (f->found == 0 || (is_dir(f) && i != ROOT_TAG &&
		    f->parent == 0)) {
			advfs_t64_problem(ck, NAME, "%s: no name leads to tag "
			    "%u, a %s in directory %u.", sc->nm, i, is_dir(f) ?
			    "directory" : "file", f->dir.num);
			name_lost(sc, i);
		} else if (f->found != f->nlink) {
			advfs_t64_problem(ck, NAME, "%s: tag %u has %u links, "
			    "but says %u.", sc->nm, i, f->found, f->nlink);
			cure_add(sc, f->nlink == 0 ? CURE_ALIVE : CURE_LINKS,
			    i, 0, 0)->links = f->found;
		}
	}
}

/* ------------------------------------------------------------------ */
/* Frags                                                              */
/* ------------------------------------------------------------------ */

#define S_USED		0x01U
#define S_FREE		0x02U
#define NO_LIST		0xffU

struct frags {
	const advfs_map_t *map;
	uint32_t	 ngrp;
	uint8_t		*slot;		/* one for each KB of the file */
	uint8_t		*type;		/* of each group, NO_LIST: not known */
	uint8_t		*list;		/* that a group is in */
};

/* The KB of a group where the frags begin, and those that they have */
static void
grp_layout(const struct set_ck *sc, uint32_t kb, uint32_t *first,
    uint32_t *end)
{
	/* From version 4 on they do not cross pages without need */
	*first = 1U;
	if (sc->ck->t.version >= ADVFS_T64_RBMT_VERSION && kb == 4U)
		*first = 4U;
	else if (sc->ck->t.version >= ADVFS_T64_RBMT_VERSION &&
	    (kb == 2U || kb == 6U))
		*first = 2U;
	*end = *first + (ADVFS_T64_FRAG_GRP_KB - *first) / kb * kb;
}

/* The frags of the files */
static void
frags_used(struct set_ck *sc, struct frags *fr)
{
	const uint64_t nslot = (uint64_t)fr->ngrp * ADVFS_T64_FRAG_GRP_KB;
	const struct file *f;
	const char *why;
	uint32_t i, k, grp, in, first, end;

	for (i = 1; i < sc->nf; i++) {
		f = &sc->f[i];
		if (f->kb == 0)
			continue;
		grp = f->slot / ADVFS_T64_FRAG_GRP_KB;
		in = f->slot % ADVFS_T64_FRAG_GRP_KB;
		grp_layout(sc, f->kb, &first, &end);
		why = NULL;
		if ((uint64_t)f->slot + f->kb > nslot || fr->type[grp] ==
		    NO_LIST)
			why = "is not in the frag file";
		else if (fr->type[grp] != f->kb)
			why = "is in a group of another size";
		else if (in < first || in + f->kb > end ||
		    (in - first) % f->kb != 0)
			why = "is where no frag of this size begins";
		for (k = 0; why == NULL && k < f->kb; k++) {
			if (fr->slot[f->slot + k] & S_USED)
				why = "is that of another file, too";
		}
		if (why != NULL) {
			advfs_t64_problem(sc->ck, ERR, "%s: the frag of tag %u "
			    "(%u KB at %u) %s.", sc->nm, i, f->kb, f->slot,
			    why);
			continue;
		}
		for (k = 0; k < f->kb; k++)
			fr->slot[f->slot + k] |= S_USED;
	}
}

/* One more free frag of a group */
static const char *
frag_free(struct frags *fr, uint32_t grp, uint32_t in, uint32_t kb,
    uint32_t first, uint32_t end)
{
	uint8_t *s = &fr->slot[grp * ADVFS_T64_FRAG_GRP_KB];
	uint32_t k;

	if (in < first || in + kb > end || (in - first) % kb != 0)
		return "goes to a place where no frag begins";
	for (k = 0; k < kb; k++) {
		if (s[in + k] & S_FREE)
			return "has a frag twice";
		if (s[in + k] & S_USED)
			return "has a frag that a file uses";
	}
	for (k = 0; k < kb; k++)
		s[in + k] |= S_FREE;
	return NULL;
}

/* Before version 3 a group has its list in the free frags */
static const char *
grp_list_v0(struct set_ck *sc, struct frags *fr, uint32_t grp,
    const advfs_t64_frag_hdr_t *h, uint32_t *n)
{
	const uint32_t kb = ADVFS_R32(h->fragType);
	uint32_t f, last = NONE, first, end, w[3];
	uint8_t pg[ADVFS_PGSZ];
	const char *why;

	grp_layout(sc, kb, &first, &end);
	for (f = ADVFS_R32(h->nextFreeFrag); f != NONE;
	    last = f, f = ADVFS_R32(w[0])) {
		if (f / ADVFS_T64_FRAG_GRP_KB != grp)
			return "goes to another group";
		why = frag_free(fr, grp, f % ADVFS_T64_FRAG_GRP_KB, kb, first,
		    end);
		if (why != NULL)
			return why;
		if (advfs_t64_page(&sc->ck->t, fr->map, f / PG_KB, pg) !=
		    ADVFS_E_OK)
			return "goes to a page that cannot be read";
		memcpy(w, pg + f % PG_KB * KB, sizeof(w));
		if (ADVFS_R32(w[1]) != f || ADVFS_R32(w[2]) != kb)
			return "has a frag without the header of a free one";
		(*n)++;
	}
	return last != ADVFS_R32(h->lastFreeFrag) ?
	    "does not end where the group says" : NULL;
}

static const char *
grp_list(struct set_ck *sc, struct frags *fr, uint32_t grp,
    const advfs_t64_frag_hdr_t *h, uint32_t *n)
{
	const uint32_t kb = ADVFS_R32(h->fragType);
	uint32_t s, first, end;
	const char *why;

	grp_layout(sc, kb, &first, &end);
	for (s = ADVFS_R16(h->freeList[0]); s != ADVFS_T64_FRAG_NULL;
	    s = ADVFS_R16(h->freeList[s])) {
		if (s >= ADVFS_T64_FRAG_GRP_KB)
			return "goes to a place where no frag begins";
		why = frag_free(fr, grp, s, kb, first, end);
		if (why != NULL)
			return why;
		(*n)++;
	}
	return NULL;
}

/* The header of a group.  The types are needed before the frags of files. */
static void
grp_head(struct set_ck *sc, struct frags *fr, uint32_t grp,
    const advfs_t64_frag_hdr_t *h)
{
	const advfs_t64_set_t *s = sc->s;
	const uint32_t page = grp * ADVFS_T64_FRAG_GRP_PGS;
	const uint32_t kb = ADVFS_R32(h->fragType);
	const uint32_t first = ADVFS_R32(h->firstFrag);
	const char *why = NULL;

	if (kb > ADVFS_T64_FRAG_MAX)
		why = "a type that does not exist";
	else
		fr->type[grp] = (uint8_t)kb;
	if (why == NULL && ADVFS_R32(h->self) != page)
		why = "the number of another page";
	else if (why == NULL && memcmp(&h->setId.dirTag, s->orig_tag != 0 ?
	    &sc->attr.origSetTag : &sc->attr.bfSetId.dirTag,
	    sizeof(h->setId.dirTag)) != 0)
		why = "the number of another fileset";
	else if (why == NULL && memcmp(&h->setId.domainId,
	    &sc->attr.bfSetId.domainId, sizeof(h->setId.domainId)) != 0)
		why = "the id of another domain";
	else if (why == NULL && ADVFS_R32(h->version) != 0 &&
	    (ADVFS_R32(h->version) != 1U ||
	    ADVFS_R32(h->nextFreeFrag) != NONE ||
	    ADVFS_R32(h->lastFreeFrag) != NONE ||
	    (first != grp * ADVFS_T64_FRAG_GRP_KB + 1U &&
	    (kb != 0 || first != 0))))
		why = "a damaged header";
	if (why != NULL)
		advfs_t64_problem(sc->ck, ERR, "%s: the group of frags at page "
		    "%u has %s.", sc->nm, page, why);
}

/* The free frags of a group, after those of the files */
static void
grp_free(struct set_ck *sc, struct frags *fr, uint32_t grp,
    const advfs_t64_frag_hdr_t *h)
{
	struct t64_ck *ck = sc->ck;
	const uint32_t page = grp * ADVFS_T64_FRAG_GRP_PGS;
	const uint32_t kb = fr->type[grp];
	const uint8_t *s = &fr->slot[grp * ADVFS_T64_FRAG_GRP_KB];
	uint32_t n = 0, i, first, end, lost = 0;
	const char *why;

	if (kb == NO_LIST)
		return;
	if (kb == 0) {
		/* What the lists of one without a size have is not used */
		if (h->freeFrags != 0)
			advfs_t64_problem(ck, ERR, "%s: the group of frags at "
			    "page %u is free, but says that it has %d free "
			    "ones.", sc->nm, page,
			    (int32_t)ADVFS_R32((uint32_t)h->freeFrags));
	} else {
		why = ADVFS_R32(h->version) == 0 ?
		    grp_list_v0(sc, fr, grp, h, &n) :
		    grp_list(sc, fr, grp, h, &n);
		if (why != NULL) {
			advfs_t64_problem(ck, ERR, "%s: the list of free frags "
			    "of the group at page %u %s.", sc->nm, page, why);
			return;
		}
		if (ADVFS_R32((uint32_t)h->freeFrags) != n)
			advfs_t64_problem(ck, ERR, "%s: the group of frags at "
			    "page %u has %u free ones, but says %d.", sc->nm,
			    page, n,
			    (int32_t)ADVFS_R32((uint32_t)h->freeFrags));
		grp_layout(sc, kb, &first, &end);
		for (i = first; i < end; i += kb)
			lost += s[i] == 0;
		if (lost > 0)
			advfs_t64_problem(ck, LEAK, "%s: %u frags of the group "
			    "at page %u are not free, but no file has them.",
			    sc->nm, lost, page);
	}
	if (sc->s->orig_tag != 0)
		return;			/* it does not use the lists */
	if (fr->list[grp] == NO_LIST && (n > 0 || kb == 0))
		advfs_t64_problem(ck, LEAK, "%s: the group of frags at page %u "
		    "has free ones, but is in no list.", sc->nm, page);
	else if (fr->list[grp] != NO_LIST && n == 0 && kb != 0)
		advfs_t64_problem(ck, ERR, "%s: the group of frags at page %u "
		    "has no free ones, but is in a list of those that have.",
		    sc->nm, page);
}

/* The lists of the groups with free frags, one for each size */
static void
grp_lists(struct set_ck *sc, struct frags *fr)
{
	struct t64_ck *ck = sc->ck;
	const advfs_fileset_entry_t *a = &sc->attr;
	uint8_t pg[ADVFS_PGSZ];
	advfs_t64_frag_hdr_t h;
	uint32_t kb, p, last, grp, nfree = 0;
	const char *why;

	for (kb = 0; kb < ADVFS_BFS_FRAG_MAX; kb++) {
		why = NULL;
		for (p = ADVFS_R32(a->fragGrps[kb].firstFreeGrp), last = NONE;
		    p != NONE; last = p, p = ADVFS_R32(h.nextFreeGrp)) {
			grp = p / ADVFS_T64_FRAG_GRP_PGS;
			if (p % ADVFS_T64_FRAG_GRP_PGS != 0 ||
			    grp >= fr->ngrp || advfs_t64_page(&ck->t, fr->map,
			    p, pg) != ADVFS_E_OK)
				why = "does not exist";
			else if (fr->list[grp] != NO_LIST)
				why = "was there before";
			else if (fr->type[grp] != kb)
				why = "is one of another size";
			if (why != NULL)
				break;
			memcpy(&h, pg, sizeof(h));
			fr->list[grp] = (uint8_t)kb;
			nfree += kb == 0;
		}
		if (why != NULL)
			advfs_t64_problem(ck, ERR, "%s: the list of groups with "
			    "free frags of %u KB goes to page %u, which %s.",
			    sc->nm, kb, p, why);
		/* Nobody uses the end of the list of free groups */
		else if (kb != 0 && last !=
		    ADVFS_R32(a->fragGrps[kb].lastFreeGrp))
			advfs_t64_problem(ck, ERR, "%s: the list of groups with "
			    "free frags of %u KB ends at page %d, but the "
			    "fileset says %d.", sc->nm, kb, (int32_t)last,
			    (int32_t)ADVFS_R32(a->fragGrps[kb].lastFreeGrp));
		if (why != NULL && kb == 0)
			nfree = NONE;
	}
	if (nfree != NONE && nfree != ADVFS_R32(a->freeFragGrps))
		advfs_t64_problem(ck, ERR, "%s: there are %u free groups of "
		    "frags, but the fileset says %u.", sc->nm, nfree,
		    ADVFS_R32(a->freeFragGrps));
}

/* Whether a group of frags has only some of its pages.  Tru64 takes them all
 * or none, and no frag would miss the page of a free one. */
static bool
frags_lack(const advfs_map_t *map)
{
	uint32_t i, n, grp = 0, have = 0;
	const advfs_run_t *r;
	uint64_t page, to;

	for (i = 0; i < map->nrun; i++) {
		r = &map->run[i];
		if (r->blk >= ADVFS_PERM_HOLE_START)
			continue;
		to = r->page + (uint64_t)r->cnt;
		for (page = r->page; page < to; page += n) {
			if (page / ADVFS_T64_FRAG_GRP_PGS != grp) {
				if (have % ADVFS_T64_FRAG_GRP_PGS != 0)
					return true;
				grp = (uint32_t)(page / ADVFS_T64_FRAG_GRP_PGS);
				have = 0;
			}
			n = ADVFS_T64_FRAG_GRP_PGS -
			    (uint32_t)(page % ADVFS_T64_FRAG_GRP_PGS);
			if (n > to - page)
				n = (uint32_t)(to - page);
			have += n;
		}
	}
	return have % ADVFS_T64_FRAG_GRP_PGS != 0;
}

static void
frags_check(struct set_ck *sc)
{
	struct t64_ck *ck = sc->ck;
	const advfs_run_t *r;
	uint8_t pg[ADVFS_PGSZ];
	advfs_t64_frag_hdr_t h;
	struct frags fr;
	uint32_t i, grp, pass, end;

	/* Without them the open has told it */
	if (!sc->s->has_frags || sc->s->frags.map.err != ADVFS_MAP_OK)
		return;
	memset(&fr, 0, sizeof(fr));
	fr.map = &sc->s->frags.map;
	ck->nlacks += frags_lack(fr.map);
	r = fr.map->nrun > 0 ? &fr.map->run[fr.map->nrun - 1U] : NULL;
	end = r != NULL ? r->page + r->cnt : 0;
	fr.ngrp = end / ADVFS_T64_FRAG_GRP_PGS;
	fr.slot = calloc((size_t)fr.ngrp + 1U, ADVFS_T64_FRAG_GRP_KB);
	fr.type = malloc((size_t)fr.ngrp + 1U);
	fr.list = malloc((size_t)fr.ngrp + 1U);
	if (fr.slot == NULL || fr.type == NULL || fr.list == NULL) {
		ck->res->nomem = true;
		goto out;
	}
	memset(fr.type, NO_LIST, (size_t)fr.ngrp + 1U);
	memset(fr.list, NO_LIST, (size_t)fr.ngrp + 1U);
	for (pass = 0; pass < 2U; pass++) {
		for (i = 0; i < fr.map->nrun; i++) {
			r = &fr.map->run[i];
			grp = (r->page + ADVFS_T64_FRAG_GRP_PGS - 1U) /
			    ADVFS_T64_FRAG_GRP_PGS;
			for (; grp < fr.ngrp && grp * ADVFS_T64_FRAG_GRP_PGS <
			    r->page + r->cnt; grp++) {
				if (advfs_t64_page(&ck->t, fr.map, grp *
				    ADVFS_T64_FRAG_GRP_PGS, pg) != ADVFS_E_OK) {
					if (pass == 0)
						advfs_t64_problem(ck, ERR,
						    "%s: page %u of the frag "
						    "file cannot be read.",
						    sc->nm, grp *
						    ADVFS_T64_FRAG_GRP_PGS);
					continue;
				}
				memcpy(&h, pg, sizeof(h));
				if (pass == 0)
					grp_head(sc, &fr, grp, &h);
				else
					grp_free(sc, &fr, grp, &h);
			}
		}
		if (pass > 0)
			break;
		frags_used(sc, &fr);
		if (sc->s->orig_tag == 0)
			grp_lists(sc, &fr);
	}
out:
	free(fr.slot);
	free(fr.type);
	free(fr.list);
}

/* ------------------------------------------------------------------ */
/* Quotas                                                             */
/* ------------------------------------------------------------------ */

struct usage {
	uint32_t	 id;
	uint32_t	 files;
	uint64_t	 blks;		/* of 512 bytes */
	uint64_t	 idx;		/* those of the indexes of directories,
					 * which Tru64 does not always count */
	/* Of its deleted files, see dels_find() */
	uint32_t	 del_files;
	uint64_t	 del_blks;
	bool		 unsure;	/* for some of them it is not known */
};

static int
usage_cmp(const void *a, const void *b)
{
	const struct usage *x = a, *y = b;

	return x->id < y->id ? -1 : x->id > y->id;
}

/* What the quota file has for an id.  An entry can be in two pages. */
static void
quota_entry(const struct set_ck *sc, const advfs_map_t *map, uint32_t id,
    uint8_t *pg, uint32_t *have, struct usage *u)
{
	const bool v4 = sc->ck->t.version >= ADVFS_T64_RBMT_VERSION;
	const uint32_t size = v4 ? sizeof(advfs_t64_dqblk_t) :
	    sizeof(advfs_t64_dqblk_v3_t);
	advfs_t64_dqblk_v3_t q3;
	advfs_t64_dqblk_t q4;
	uint8_t buf[sizeof(q4)];
	uint64_t at = (uint64_t)id * size;
	uint32_t i;

	for (i = 0; i < size; i += 4U, at += 4U) {
		if (*have != (uint32_t)(at / ADVFS_PGSZ)) {
			*have = (uint32_t)(at / ADVFS_PGSZ);
			if (advfs_t64_page(&sc->ck->t, map, *have, pg) !=
			    ADVFS_E_OK)
				memset(pg, 0, ADVFS_PGSZ);
		}
		memcpy(buf + i, pg + at % ADVFS_PGSZ, 4U);
	}
	u->id = id;
	if (v4) {
		memcpy(&q4, buf, sizeof(q4));
		u->blks = ADVFS_R64(q4.curblocks);
		u->files = ADVFS_R32(q4.curinodes);
	} else {
		memcpy(&q3, buf, sizeof(q3));
		u->blks = ADVFS_R32(q3.curblocks);
		u->files = ADVFS_R32(q3.curinodes);
	}
}

/* What the quotas count of a deleted file, for its owners */
static void
del_count(struct t64_ck *ck, const advfs_t64_stat_t *st, struct t64_del *d)
{
	advfs_mcell_t mc;
	advfs_map_t map;
	uint32_t kb;
	int rc;

	d->unsure = true;
	d->uid = ADVFS_R32(st->uid);
	d->gid = ADVFS_R32(st->gid);
	kb = ADVFS_R32(st->fragType);
	/* Tru64 does not always count the index of a directory */
	if (kb > ADVFS_T64_FRAG_MAX || advfs_t64_rec(&ck->t, false, &d->cell,
	    ADVFS_T64_DIR_INDEX, 0, NULL, &mc) != NULL)
		return;
	rc = advfs_t64_map(&ck->t, false, &d->cell, &map);
	if (rc != ADVFS_E_OK) {
		ck->res->nomem |= rc == ADVFS_E_NOMEM;
		return;
	}
	d->blks = (uint64_t)map_pages(&map) * ADVFS_T64_PG_BLKS +
	    (uint64_t)kb * BLK_KB;
	d->unsure = map.err != ADVFS_MAP_OK;
	advfs_map_free(&map);
}

/*
 * The deleted files of this fileset that the quotas still count.  The last user
 * of a file takes it off them, and in the same transaction Tru64 sets its state
 * to ADVFS_T64_BSRA_INVALID.  After a crash the next mount does that for those
 * that are in the list with ADVFS_T64_BSRA_DELETING.  The index of a directory
 * has no owner, so it is not one of them.
 * was: bs_close_one(), del_clean_mcell_list()
 */
static void
dels_find(struct set_ck *sc)
{
	struct t64_ck *ck = sc->ck;
	const advfs_t64_attr_t *at;
	const advfs_t64_stat_t *st;
	const struct t64_table *tb;
	struct t64_del *d;
	advfs_cell_ref_t c;
	advfs_mcell_t mc;
	uint32_t i, k, n;

	for (i = 0; i < ck->t.dom->nvol; i++) {
		tb = &ck->bmt[i];
		for (k = 0; k < tb->npages * ADVFS_BSPG_CELLS; k++) {
			if ((tb->cell[k].flags & C_DEL) == 0 ||
			    tb->cell[k].set != sc->s->tag)
				continue;
			c.vd = tb->vd;
			c.page = k / ADVFS_BSPG_CELLS;
			c.cell = k % ADVFS_BSPG_CELLS;
			at = advfs_t64_rec(&ck->t, false, &c, ADVFS_BSR_ATTR,
			    sizeof(*at), NULL, &mc);
			if (at == NULL || ADVFS_R32(at->state) !=
			    ADVFS_T64_BSRA_DELETING)
				continue;
			st = advfs_t64_rec(&ck->t, false, &c,
			    ADVFS_BMTR_FS_STAT, sizeof(*st), NULL, &mc);
			if (st == NULL)
				continue;
			if (ck->ndel == ck->del_alloc) {
				n = 2U * ck->del_alloc + 16U;
				d = realloc(ck->del, n * sizeof(*d));
				if (d == NULL) {
					ck->res->nomem = true;
					return;
				}
				ck->del = d;
				ck->del_alloc = n;
			}
			d = &ck->del[ck->ndel++];
			memset(d, 0, sizeof(*d));
			d->set = sc->s->tag;
			d->cell = c;
			del_count(ck, st, d);
		}
	}
}

static void
quota_compare(struct set_ck *sc, uint32_t num, bool group,
    const struct usage *is, const struct usage *says)
{
	const uint64_t files = (uint64_t)is->files + is->del_files;
	const uint64_t blks = is->blks + is->del_blks;
	const bool same = files == says->files && says->blks >= blks &&
	    says->blks - blks <= is->idx;
	struct t64_ck *ck = sc->ck;
	struct t64_quota *q;
	uint32_t n;

	if (same && is->del_files == 0)
		return;
	if (!same && !is->unsure)
		advfs_t64_problem(ck, LEAK, "%s: %s %u has %llu files with "
		    "%llu blocks, but the quota file says %u with %llu.",
		    sc->nm, group ? "group" : "user", says->id,
		    (unsigned long long)files, (unsigned long long)blks,
		    says->files, (unsigned long long)says->blks);
	if (ck->nquota == ck->quota_alloc) {
		n = 2U * ck->quota_alloc + 64U;
		q = realloc(ck->quota, n * sizeof(*q));
		if (q == NULL) {
			ck->res->nomem = true;
			return;
		}
		ck->quota = q;
		ck->quota_alloc = n;
	}
	q = &ck->quota[ck->nquota++];
	q->set = sc->s->tag;
	q->num = num;
	q->seq = sc->f[num].seq;
	q->cell = sc->f[num].cell;
	q->group = group;
	q->id = says->id;
	q->files = is->files;
	q->says_files = says->files;
	q->says_blks = says->blks;
	/* With what Tru64 has counted of the indexes */
	q->blks = is->blks + (same ? says->blks - blks : 0);
}

static void
quota_file(struct set_ck *sc, uint32_t num, bool group)
{
	struct t64_ck *ck = sc->ck;
	const uint32_t size = ck->t.version >= ADVFS_T64_RBMT_VERSION ?
	    sizeof(advfs_t64_dqblk_t) : sizeof(advfs_t64_dqblk_v3_t);
	const struct usage none = { 0 };
	const struct t64_del *d;
	uint32_t i, k = 0, n = 0, page, have = NONE;
	uint8_t pg[ADVFS_PGSZ];
	struct usage *u, says;
	uint64_t id, next = 0, end;
	const struct file *fp;
	advfs_file_t f;
	int rc;

	rc = advfs_t64_file(sc->s, &sc->f[num].cell, &f);
	if (rc != ADVFS_E_OK || f.map.err != ADVFS_MAP_OK) {
		ck->res->nomem |= rc == ADVFS_E_NOMEM;
		if (rc == ADVFS_E_OK)
			advfs_map_free(&f.map);
		return;			/* reported */
	}
	u = calloc((size_t)sc->nf + ck->ndel + 1U, sizeof(*u));
	if (u == NULL) {
		ck->res->nomem = true;
		advfs_map_free(&f.map);
		return;
	}
	for (i = 1; i < sc->nf; i++) {
		fp = &sc->f[i];
		if ((fp->flags & (F_STAT | F_DEAD | F_NOQUOTA)) != F_STAT)
			continue;
		u[n].id = group ? fp->gid : fp->uid;
		u[n].files = 1;
		u[n].blks = (uint64_t)fp->pages * ADVFS_T64_PG_BLKS +
		    (uint64_t)fp->kb * BLK_KB;
		u[n].idx = (uint64_t)fp->idx_pages * ADVFS_T64_PG_BLKS;
		n++;
	}
	for (i = 0; i < ck->ndel; i++) {
		d = &ck->del[i];
		if (d->set != sc->s->tag)
			continue;
		u[n].id = group ? d->gid : d->uid;
		u[n].del_files = 1;
		u[n].del_blks = d->blks;
		u[n].unsure = d->unsure;
		n++;
	}
	qsort(u, n, sizeof(*u), usage_cmp);
	for (i = 1; i < n; i++) {
		if (u[i].id == u[k].id) {
			u[k].files += u[i].files;
			u[k].blks += u[i].blks;
			u[k].idx += u[i].idx;
			u[k].del_files += u[i].del_files;
			u[k].del_blks += u[i].del_blks;
			u[k].unsure |= u[i].unsure;
		} else {
			u[++k] = u[i];
		}
	}
	n = n > 0 ? k + 1U : 0;

	/* The entries of all pages, and the ids that have none */
	for (i = 0, k = 0; i < f.map.nrun; i++) {
		for (page = f.map.run[i].page; page < f.map.run[i].page +
		    f.map.run[i].cnt; page++) {
			id = (uint64_t)page * ADVFS_PGSZ / size;
			end = (((uint64_t)page + 1U) * ADVFS_PGSZ + size -
			    1U) / size;
			for (id = id > next ? id : next; id < end && id <=
			    UINT32_MAX; id++) {
				for (; k < n && u[k].id < id; k++) {
					says = none;
					says.id = u[k].id;
					quota_compare(sc, num, group, &u[k], &says);
				}
				quota_entry(sc, &f.map, (uint32_t)id, pg,
				    &have, &says);
				if (k < n && u[k].id == id)
					quota_compare(sc, num, group, &u[k++],
					    &says);
				else
					quota_compare(sc, num, group, &none, &says);
			}
			next = end;
		}
	}
	for (; k < n; k++) {
		says = none;
		says.id = u[k].id;
		quota_compare(sc, num, group, &u[k], &says);
	}
	free(u);
	advfs_map_free(&f.map);
}

/* A clone has the quota files of the time when it was made, and nobody uses
 * them */
static void
quotas_check(struct set_ck *sc)
{
	uint32_t c[8];
	uint32_t i, num;

	if (sc->s->orig_tag != 0)
		return;
	memcpy(c, &sc->attr.fsContext, sizeof(c));
	for (i = 0; i < 2U; i++) {
		num = ADVFS_R32(c[4U + 2U * i]);
		if (num < sc->nf)
			sc->f[num].flags |= F_NOQUOTA;
	}
	dels_find(sc);
	for (i = 0; i < 2U && !sc->ck->res->nomem; i++) {
		num = ADVFS_R32(c[4U + 2U * i]);
		if (num == 0)
			continue;
		if (num >= sc->nf || !(sc->f[num].flags & F_STAT) ||
		    sc->f[num].seq != ADVFS_R32(c[5U + 2U * i]))
			advfs_t64_problem(sc->ck, ERR, "%s: the quota file of "
			    "the %ss, tag %u, does not exist.", sc->nm, i == 0 ?
			    "user" : "group", num);
		else
			quota_file(sc, num, i == 1U);
	}
}

/* ------------------------------------------------------------------ */

void
advfs_t64_check_files(struct t64_ck *ck, const advfs_t64_set_t *s)
{
	char nm[4U * ADVFS_BFS_NAME_SZ + 8U];
	const uint32_t pages = s->src.td_pages;
	const advfs_fileset_entry_t *a;
	advfs_mcell_t mc;
	struct set_ck sc;
	advfs_tag_t tag;
	uint32_t i;

	memset(&sc, 0, sizeof(sc));
	sc.ck = ck;
	sc.s = s;
	(void)snprintf(sc.nm, sizeof(sc.nm), "Fileset \"%s\"",
	    advfs_name_str(s->name, (uint32_t)strlen(s->name), nm,
	    sizeof(nm)));
	a = advfs_t64_rec(&ck->t, false, &s->cell, ADVFS_BSR_BFS_ATTR,
	    sizeof(*a), NULL, &mc);
	if (a == NULL)
		return;			/* reported when it was opened */
	sc.attr = *a;
	sc.nf = pages * ADVFS_TD_TAGS_PG;
	sc.f = calloc((size_t)sc.nf + 1U, sizeof(*sc.f));
	if (sc.f == NULL) {
		ck->res->nomem = true;
		return;
	}
	for (i = 1; i < sc.nf && !ck->res->nomem; i++) {
		if (advfs_t64_tag(&ck->t, &s->tagdir, pages, i, &tag,
		    &sc.f[i].cell) != ADVFS_E_OK)
			continue;
		sc.f[i].seq = tag.seq;
		sc.f[i].flags = F_USED;
		file_check(&sc, i);
	}
	if (sc.nf <= ROOT_TAG || !is_dir(&sc.f[ROOT_TAG]))
		advfs_t64_problem(ck, ERR, "%s has no root directory.", sc.nm);
	for (i = 1; i < sc.nf && !ck->res->nomem; i++) {
		if (is_dir(&sc.f[i]))
			dir_check(&sc, i);
	}
	if (!ck->res->nomem) {
		names_again(&sc);
		names_once(&sc);
		parents_check(&sc);
		dirs_rooted(&sc);
		links_check(&sc);
		frags_check(&sc);
	}
	if (!ck->res->nomem)
		quotas_check(&sc);
	free(sc.f);
}
