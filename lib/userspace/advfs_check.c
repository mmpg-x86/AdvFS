/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_check.c -- check the consistency of an AdvFS domain and repair it.
 * See advfs_check.h.
 *
 * A round looks at everything once, from the superblock down to the storage
 * bitmap, and repairs what it is allowed to as it goes.  Rounds repeat until
 * one has nothing left to repair, because a repair can uncover other
 * problems: the names of a file that had to be removed, for example.
 */

#include <sys/stat.h>

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "advfs/ods_validate.h"
#include "advfs/advfs_errno.h"
#include "advfs_check.h"
#include "advfs_jrnl.h"
#include "advfs_props.h"

#define MAX_TRIES	(1U << 22)	/* in a round, see has_home_name() */
#define MAX_ROUNDS	10U
#define MAX_MSGS	20U		/* of one kind in a round */
#define MAX_KINDS	128U
#define MIN_DATA_BLK	(MSFS_RESERVED_BLKS + 128U)	/* as the module */
#define LOST_FOUND	"lost+found"
#define MAX_RAW		65536U		/* extents behind damaged headers */
/* Where the attributes of a file are in its mcell, behind its extent map */
#define ATTR_OFF	((sizeof(advfs_mcell_rec_t) + \
			    sizeof(advfs_extent_rec_t) + 3U) & ~(size_t)3)

/* What is known about a volume */
struct volst {
	uint32_t	 vd;
	uint32_t	 pgs;
	uint8_t		*used;		/* blocks something refers to */
	uint8_t		*rsv;		/* those of the reserved bitfiles */
	uint8_t		*dup;		/* blocks with several owners */
	uint8_t		*sbm;		/* the storage bitmap */
	bool		 sbm_doubt;	/* it can be at a wrong place */
	uint8_t		*maps;		/* blocks that a file has on disk */
	uint32_t	 ndup;
	uint32_t	 pad;		/* mkfs has blocks below this one, and */
	uint32_t	 pad_from;	/* from here to pad_to, allocated */
	uint32_t	 pad_to;	/* although nothing uses them */
	uint8_t		*cell;		/* mcells in use, 28 for each page */
	uint32_t	 bmt_pages;
	uint8_t		*own;		/* see map_owners() */
	uint8_t		*twice;		/* blocks that several mcells have */
	uint64_t	 nown;		/* blocks counted for it, some twice */
	uint64_t	 nkept;		/* the same for stray_keep() */
	bool		 leaks;		/* it has blocks without an owner */
	bool		 aside;		/* see aside_kept() */
};

/* Extents behind a damaged header */
struct raw {
	advfs_cell_ref_t ref;
	uint32_t	 blk, cnt;
};

enum { T_FREE, T_FILE, T_DIR, T_BAD };

/* Whether it is known which files have a name */
enum { N_UNKNOWN, N_SOME, N_ALL };

/* What is known about a tag */
struct tagst {
	uint8_t		 state;
	bool		 has_attr;
	bool		 guess;		/* the type is not what is on disk */
	bool		 junk;		/* wrong type, and nothing in it */
	bool		 broken;	/* its map or a name has an error left */
	bool		 stays;		/* a wrong entry is left, others are known */
	bool		 twice;		/* such an entry is a name of it */
	bool		 gap;		/* a directory that lacks pages */
	bool		 no_target;	/* a symlink without its target */
	bool		 deleted;	/* while it was in use */
	bool		 fresh;		/* its attributes are new */
	bool		 unsure;	/* it can have blocks of another file */
	uint32_t	 in;		/* a directory that has a name of it */
	uint16_t	 seq;
	uint32_t	 nlink;		/* as stored */
	uint32_t	 names;		/* directory entries, without . and .. */
	uint32_t	 subdirs;
	uint32_t	 children;
	uint32_t	 parent;	/* of a directory */
	uint32_t	 dot;		/* what "." is, 0 without one */
	uint32_t	 dotdot;
	uint32_t	 npages;
	/* The first mcell of the file, as the mcells say; volume 0: none */
	advfs_cell_ref_t home;
	uint16_t	 home_seq;
	uint8_t		 ntwin;		/* mcells that could be home, up to 3 */
	advfs_cell_ref_t twin[2];	/* the first two, if there are more */
	bool		 home_named;	/* a directory has it */
	bool		 any_name;	/* or a name of any file with this tag, */
	bool		 more_names;	/* and not all have the same sequence */
	uint16_t	 name_seq;	/* number, which is this one */
	bool		 dark;		/* can have names that are not known */
	bool		 named;		/* see find_named() */
	bool		 lost;		/* in use, but leads to no file */
	bool		 doubt;		/* home can be that of another tag */
	bool		 strays;	/* see strays_find() */
	const char	*odd;		/* why its map can be damaged */
};

/* An mcell that goes on with the extent map of a file */
struct xtra {
	uint32_t	 num, seq;
	uint32_t	 page;		/* of its first extent */
	advfs_cell_ref_t ref;
};

/* An mcell with a tag that nothing leads to */
struct stray {
	uint32_t	 num, seq;
	bool		 named;		/* a directory has the file, */
	bool		 maybe;		/* or its tag with a sequence number of
					 * no file, so one can be damaged */
	bool		 first;		/* starts an extent map */
	bool		 filled;	/* has something of a file */
	bool		 kept;		/* claimed, but not for a file */
	bool		 gone;		/* nothing is left of its file */
	bool		 drop;		/* the owner does not want it */
	advfs_cell_ref_t ref;
};

/* An allocation, or with cnt 0 an mcell whose claim changed */
struct claim {
	uint32_t	 vd;
	uint32_t	 blk;
	uint32_t	 cnt;
	advfs_cell_ref_t cell;
	bool		 was;
};

/* An mcell, or with cnt blocks, of a file that got a tag again */
struct held {
	uint32_t	 num;		/* the new tag */
	uint32_t	 vd, blk, cnt;
	advfs_cell_ref_t cell;
};

/* Pages that a file has lost when its extent map was repaired */
struct cut {
	uint32_t	 num, seq;
	uint32_t	 page, end;	/* 0: up to its next block */
	uint32_t	 doubt;		/* pages in front of these that can be
					 * wrong */
	bool		 no_size;	/* nor is it known how large it was */
	advfs_cell_ref_t next;		/* the mcell of another file where the
					 * map went on */
};

/* A repair that did not work, known by the text of its message */
struct failed {
	char		*msg;
	uint32_t	 times;
};

struct ck {
	advfs_dom_t	*dom;
	const advfs_check_opt_t *opt;
	advfs_check_res_t *res;
	struct volst	*vol;
	struct tagst	*tag;
	uint32_t	 ntags;
	uint32_t	 lost_found;
	bool		 incomplete;	/* owners of blocks can be missing */
	bool		 owners;	/* all mcells in use are claimed */
	bool		 names_lost;	/* some names could not be read */
	uint32_t	 names_at;	/* rfixed when they were read */
	uint32_t	 names_tries;	/* files opened again for them */
	uint8_t		 named;		/* N_, for named of the tags */
	bool		 maps;		/* those of the volumes are set */
	bool		 crowded;	/* no space to separate shared blocks */
	bool		 maybe_behind;	/* a file is kept only because one of
					 * the sizes of its volume is smaller */
	/* For each volume, in the order of the domain: where the first block
	 * is that such a file has, and the end of all that is in use, or that a
	 * map with a damaged header has. */
	uint32_t	 stake[ADVFS_MAX_VDI], end[ADVFS_MAX_VDI];
	bool		 keep_sizes;	/* a volume can be smaller, and the
					 * places that say so stay as they are */
	bool		 sizes_kept;	/* so far */
	bool		 sbm_kept;	/* a storage bitmap stays as it is */
	bool		 waits;		/* hold is only for now */
	bool		 hold;		/* only report */
	bool		 each;		/* print all messages of a kind */
	uint32_t	 moved;		/* a file that got its tag back from
					 * other mcells in any round, or 0 */
	bool		 dir_gaps;	/* a directory lacks pages */
	bool		 no_leaks;	/* the first round found none */
	bool		 doubt;		/* a file can have blocks that are not
					 * its own, see check_missed() */
	bool		 mixed;		/* blocks still have several owners */
	bool		 nomem;
	uint32_t	 round;
	uint32_t	 rfixed, rerr, rleak;	/* of this round */
	const char	*kind[MAX_KINDS];
	uint32_t	 kindcnt[MAX_KINDS];
	uint32_t	 nkinds;
	char		 msg[1400];	/* of the last problem */
	struct claim	*claim;		/* made by the current repair */
	uint32_t	 nclaim, claim_alloc;
	struct held	*held;		/* of any round */
	uint32_t	 nheld;
	struct cut	*cut;
	uint32_t	 ncut;
	struct failed	*failed;
	uint32_t	 nfailed, failed_alloc;
	/* Tags freed in any round.  Their mcells must not bring them back. */
	uint8_t		*freed;
	uint32_t	 nfreed;	/* tags that the map has room for */
	bool		 forgot;	/* it was cleared, for the last round */
	uint32_t	 guess;		/* a file whose map goes on in more
					 * mcells after a repair, in any round,
					 * or 0 */
	bool		 careful;	/* that left pages over: repair no
					 * extent map */
	uint32_t	 nloose;	/* mcells and runs of blocks that were
					 * freed in any round, and maps that
					 * were cut in front of the end of the
					 * file */
	uint32_t	 ncopied;	/* runs that a file got a copy of, as
					 * another one had a block of them, in
					 * any round */
	uint32_t	 nbehind;	/* files behind the end of the tag
					 * directory, */
	uint32_t	 behind;	/* and the tag of one */
	/* All mcells with extents only, by file and page */
	struct xtra	*xtra;
	uint32_t	 nxtra, xtra_alloc;
	/* See strays_find(), by file */
	struct stray	*stray;
	uint32_t	 nstray, stray_alloc;
	/* All extents behind damaged headers, once map_owners() was called */
	struct raw	*raw;
	uint32_t	 nraw, raw_alloc;
	enum { OWN_NOT_YET, OWN_KNOWN, OWN_UNKNOWN } own;
};

enum sev {
	LEAK,			/* harmless, repair is safe */
	SAFE,			/* error, but the repair loses nothing */
	RISK,			/* the repair can lose something */
	NOFIX			/* there is no repair */
};

/* ------------------------------------------------------------------ */
/* Reporting                                                          */
/* ------------------------------------------------------------------ */

static struct failed *
failed_find(struct ck *ck, const char *msg)
{
	uint32_t i;

	for (i = 0; i < ck->nfailed; i++) {
		if (strcmp(ck->failed[i].msg, msg) == 0)
			return &ck->failed[i];
	}
	return NULL;
}

static void
failed_add(struct ck *ck, const char *msg)
{
	struct failed *f = failed_find(ck, msg);

	if (f == NULL) {
		if (ck->nfailed == ck->failed_alloc) {
			uint32_t want = ck->failed_alloc * 2U + 16U;

			f = realloc(ck->failed, want * sizeof(*f));
			if (f == NULL) {
				ck->nomem = true;
				return;
			}
			ck->failed = f;
			ck->failed_alloc = want;
		}
		f = &ck->failed[ck->nfailed];
		f->times = 0;
		f->msg = strdup(msg);
		if (f->msg == NULL) {
			ck->nomem = true;
			return;
		}
		ck->nfailed++;
	}
	f->times++;
}

/*
 * Report a problem.  True if the caller shall repair it.  Its changes are a
 * unit: they end with done(), which takes them back if something failed.
 */
static bool __attribute__((format(printf, 3, 4)))
prob(struct ck *ck, enum sev sev, const char *fmt, ...)
{
	bool fix = false, later;
	uint32_t i;
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(ck->msg, sizeof(ck->msg), fmt, ap);
	va_end(ap);
	if (sev == LEAK || sev == SAFE)
		fix = ck->opt->fix_safe;
	else if (sev == RISK)
		fix = ck->opt->fix_all;
	later = fix && ck->hold && ck->waits;
	fix = fix && !ck->hold;
	if (fix) {
		const struct failed *f = failed_find(ck, ck->msg);

		/* Try again once, there can be more free space by then */
		if (f != NULL && f->times >= 2U)
			fix = false;
		else
			advfs_dom_save(ck->dom);
	}

	if (sev == LEAK)
		ck->rleak++;
	else
		ck->rerr++;
	/* A repair can bring up what was hidden, so later rounds count, too */
	if (sev == RISK || sev == NOFIX)
		ck->res->nunsafe++;

	for (i = 0; i < ck->nkinds && ck->kind[i] != fmt; i++)
		;
	if (i == ck->nkinds && i < MAX_KINDS) {
		ck->kind[i] = fmt;
		ck->kindcnt[i] = 0;
		ck->nkinds++;
	}
	if (i < MAX_KINDS && ck->kindcnt[i]++ >= MAX_MSGS &&
	    !ck->opt->verbose && !ck->each) {
		if (ck->kindcnt[i] == MAX_MSGS + 1U)
			fprintf(ck->opt->out,
			    "        (more of this kind are only counted)\n");
		return fix;
	}
	fputs(sev == LEAK ? "[LEAK] " : "[ERR]  ", ck->opt->out);
	fputs(ck->msg, ck->opt->out);
	fputs(fix ? ": repairing\n" : later ? ": this waits for the other "
	    "repairs\n" : "\n", ck->opt->out);
	return fix;
}

/* ------------------------------------------------------------------ */
/* Bitmaps                                                            */
/* ------------------------------------------------------------------ */

static bool
bit_get(const uint8_t *map, uint32_t n)
{
	return (map[n / 8U] >> (n % 8U)) & 1U;
}

static void
bit_set(uint8_t *map, uint32_t n)
{
	map[n / 8U] |= (uint8_t)(1U << (n % 8U));
}

static void
bit_clear(uint8_t *map, uint32_t n)
{
	map[n / 8U] &= (uint8_t)~(1U << (n % 8U));
}

static struct volst *
vol_st(struct ck *ck, uint32_t vd)
{
	uint32_t i;

	for (i = 0; i < ck->dom->nvol; i++) {
		if (ck->vol[i].vd == vd)
			return &ck->vol[i];
	}
	return NULL;
}

static uint8_t *
cell_map(struct ck *ck, const advfs_cell_ref_t *c, uint32_t *bit)
{
	struct volst *v = vol_st(ck, c->vd);

	if (v == NULL || c->page >= v->bmt_pages ||
	    c->cell >= ADVFS_BSPG_CELLS)
		return NULL;
	*bit = c->page * ADVFS_BSPG_CELLS + c->cell;
	return v->cell;
}

static bool
cell_claimed(struct ck *ck, const advfs_cell_ref_t *c)
{
	uint32_t bit;
	uint8_t *m = cell_map(ck, c, &bit);

	return m == NULL || bit_get(m, bit);
}

/* Remember a claim, for claim_undo() */
static void
claim_note(struct ck *ck, uint32_t vd, uint32_t blk, uint32_t cnt,
    const advfs_cell_ref_t *cell, bool was)
{
	struct claim *cl;

	if (ck->nclaim == ck->claim_alloc) {
		uint32_t want = ck->claim_alloc * 2U + 16U;

		cl = realloc(ck->claim, want * sizeof(*cl));
		if (cl == NULL) {
			ck->nomem = true;
			return;
		}
		ck->claim = cl;
		ck->claim_alloc = want;
	}
	cl = &ck->claim[ck->nclaim++];
	memset(cl, 0, sizeof(*cl));
	cl->vd = vd;
	cl->blk = blk;
	cl->cnt = cnt;
	if (cell != NULL)
		cl->cell = *cell;
	cl->was = was;
}

static void
cell_claim(struct ck *ck, const advfs_cell_ref_t *c, bool set)
{
	uint32_t bit;
	uint8_t *m = cell_map(ck, c, &bit);

	if (m == NULL || bit_get(m, bit) == set)
		return;
	if (ck->dom->savepoint)
		claim_note(ck, 0, 0, 0, c, !set);
	if (set)
		bit_set(m, bit);
	else
		bit_clear(m, bit);
}

/* Take back what a failed repair has claimed */
static void
claim_undo(struct ck *ck, const struct claim *cl)
{
	struct volst *v = vol_st(ck, cl->vd);
	uint32_t i, bit;
	uint8_t *m;

	if (cl->cnt == 0) {
		m = cell_map(ck, &cl->cell, &bit);
		if (m != NULL && cl->was)
			bit_set(m, bit);
		else if (m != NULL)
			bit_clear(m, bit);
		return;
	}
	for (i = cl->blk; v != NULL && i < cl->blk + cl->cnt; i++) {
		bit_clear(v->used, i);
		bit_clear(v->sbm, i);
	}
}

/* ------------------------------------------------------------------ */
/* Ending a repair                                                    */
/* ------------------------------------------------------------------ */

/* The outcome of a repair */
static void
done(struct ck *ck, int rc, const char *what)
{
	uint32_t i;

	if (rc == ADVFS_E_OK) {
		advfs_dom_keep(ck->dom);
		ck->nclaim = 0;
		ck->rfixed++;
		return;
	}
	advfs_dom_undo(ck->dom);
	for (i = ck->nclaim; i > 0; i--)
		claim_undo(ck, &ck->claim[i - 1U]);
	ck->nclaim = 0;
	failed_add(ck, ck->msg);
	if (rc == ADVFS_E_NOMEM)
		ck->nomem = true;
	fprintf(ck->opt->out, "[ERR]  %s failed (error %d)\n", what, rc);
}

static bool
cell_in(const advfs_cell_ref_t *c, const advfs_cell_ref_t *list, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++) {
		if (memcmp(c, &list[i], sizeof(*c)) == 0)
			return true;
	}
	return false;
}

static void
cut_add(struct ck *ck, const struct cut *c)
{
	struct cut *p;

	p = realloc(ck->cut, (ck->ncut + 1U) * sizeof(*p));
	if (p == NULL) {
		ck->nomem = true;
		return;
	}
	ck->cut = p;
	p[ck->ncut++] = *c;
}

/* What is lost with a damaged map that is going to be written as it was read */
static void
cuts_note(struct ck *ck, uint32_t num, uint32_t seq, const advfs_file_t *f)
{
	const advfs_map_t *map = &f->map;
	struct cut c = { num, seq, 0, 0, 0, f->has_attr && f->attr.size < 0,
	    { 0, 0, 0 } };
	const advfs_run_t *x;
	uint32_t i, k, tail = map->nrun;

	/* A hole at the end can be there because the next entry is damaged */
	while (map->err != ADVFS_MAP_RANGE && tail > 0 &&
	    map->run[tail - 1U].blk == ADVFS_XTNT_TERM)
		tail--;
	/* A damaged entry also tells where the blocks in front of it end.  If
	 * its page is wrong, some of a hole there was no hole. */
	for (i = 0; i < tail; i++) {
		x = &map->run[i];
		if (!x->bad)
			continue;
		for (k = i; k > 0 && map->run[k - 1U].blk == ADVFS_XTNT_TERM &&
		    !map->run[k - 1U].bad; )
			k--;
		c.page = map->run[k].page;
		c.end = x->page + x->cnt;
		c.doubt = i > 0 && x[-1].blk != ADVFS_XTNT_TERM ?
		    x[-1].cnt - 1U : 0;
		cut_add(ck, &c);
	}
	if (map->err == ADVFS_MAP_RANGE)
		return;
	c.page = c.end = c.doubt = 0;
	if (tail > 0) {
		x = &map->run[tail - 1U];
		c.page = x->page + x->cnt;
		/* With a wrong reference to the next mcell all entries that
		 * were read are good */
		if (map->err == ADVFS_MAP_ORDER && !(map->ncell > 1U &&
		    cell_in(&map->cell[map->ncell - 1U], map->cell,
		    map->ncell - 1U)))
			c.doubt = x->cnt - 1U;
	}
	cut_add(ck, &c);
}

#define NO_END	UINT64_MAX

/* Pages of a file for one message, joined with those of the next cut */
struct cutmsg {
	uint32_t	 num;
	uint32_t	 lines;		/* of this file */
	uint64_t	 page, end;	/* end 0: none, NO_END: not known */
	bool		 parts;		/* there are good ones between them */
};

static void
cutmsg_flush(struct ck *ck, struct cutmsg *m)
{
	if (m->end == NO_END)
		fprintf(ck->opt->out, "tag %u: %s it had from page %llu on "
		    "is lost, and its size is not known\n", m->num,
		    m->parts ? "some of what" : "what",
		    (unsigned long long)m->page);
	else if (m->end != 0)
		fprintf(ck->opt->out, "tag %u: what it had in %spages "
		    "%llu-%llu is lost, and they read as zeros\n", m->num,
		    m->parts ? "parts of the " : "",
		    (unsigned long long)m->page,
		    (unsigned long long)m->end - 1U);
	m->end = 0;
	m->parts = false;
}

/* Those of a damaged map come in ascending order, but a file can have been
 * repaired more than once */
static void
cutmsg_add(struct ck *ck, struct cutmsg *m, uint64_t page, uint64_t end)
{
	if (m->end != 0 && page >= m->page && (page <= m->end ||
	    m->lines >= MAX_MSGS)) {
		m->parts |= page > m->end;
		if (end > m->end)
			m->end = end;
		return;
	}
	cutmsg_flush(ck, m);
	m->page = page;
	m->end = end;
	m->lines++;
}

/* What the files lack whose maps were cut off, after the last round: mcells
 * behind the bad place can be linked again by then */
static void
cuts_print(struct ck *ck)
{
	struct cutmsg m = { 0, 0, 0, 0, false };
	uint64_t pages = 0, end;
	const advfs_run_t *x;
	const struct cut *c;
	advfs_file_t f;
	bool open = false, skip = true;
	uint32_t i, k = 0, doubts = 0;

	for (i = 0; i < ck->ncut; i++) {
		c = &ck->cut[i];
		if (i == 0 || c->num != c[-1].num || c->seq != c[-1].seq) {
			cutmsg_flush(ck, &m);
			if (open)
				advfs_file_close(&f);
			open = advfs_file_open(ck->dom, c->num, &f) ==
			    ADVFS_E_OK;		/* or it was removed */
			skip = !open || f.tag.seq != c->seq || !f.has_attr ||
			    (f.attr.mode & S_IFMT) != S_IFREG;
			if (!skip)
				pages = (f.attr.size + ADVFS_PGSZ - 1U) /
				    ADVFS_PGSZ;
			m.num = c->num;
			m.lines = doubts = 0;
			k = 0;
		} else if (c->page < c[-1].page) {
			k = 0;
		}
		if (skip)
			continue;
		if (c->doubt > 0 && doubts++ < MAX_MSGS) {
			cutmsg_flush(ck, &m);
			fprintf(ck->opt->out, "tag %u: its pages %u-%u can "
			    "have wrong contents\n", c->num, c->page -
			    c->doubt, c->page - 1U);
		} else if (c->doubt > 0 && doubts == MAX_MSGS + 1U) {
			cutmsg_flush(ck, &m);
			fprintf(ck->opt->out, "tag %u: pages in front of "
			    "other lost ones can have wrong contents, too\n",
			    c->num);
		}
		end = c->end != 0 && (c->end < pages || c->no_size) ? c->end :
		    c->no_size ? NO_END : pages;
		for (; k < f.map.nrun; k++) {
			x = &f.map.run[k];
			if (x->blk == ADVFS_XTNT_TERM ||
			    (uint64_t)x->page + x->cnt <= c->page)
				continue;
			if (x->page < end)
				end = x->page;
			break;
		}
		if (c->page < end)
			cutmsg_add(ck, &m, c->page, end);
	}
	cutmsg_flush(ck, &m);
	if (open)
		advfs_file_close(&f);
}

static void
io_error(struct ck *ck, uint32_t vd, const char *what, uint32_t page)
{
	ck->res->nio++;
	ck->incomplete = true;
	ck->rerr++;
	fprintf(ck->opt->out, "[ERR]  volume %u: read error, %s %u\n", vd,
	    what, page);
}

/* ------------------------------------------------------------------ */
/* Owners                                                             */
/* ------------------------------------------------------------------ */

/* Note the owner of blocks.  True if some of them have one already. */
static bool
claim_blocks(struct ck *ck, uint32_t vd, uint32_t blk, uint32_t cnt)
{
	struct volst *v = vol_st(ck, vd);
	bool dup = false;
	uint32_t b;

	if (v == NULL)
		return false;
	for (b = blk; b < blk + cnt && b < v->pgs; b++) {
		if (bit_get(v->used, b)) {
			if (!bit_get(v->dup, b)) {
				bit_set(v->dup, b);
				v->ndup++;
			}
			dup = true;
		} else {
			bit_set(v->used, b);
		}
	}
	return dup;
}

/* ------------------------------------------------------------------ */
/* Changes                                                            */
/* ------------------------------------------------------------------ */

/* Whether an mcell has the attributes of a file.  The module clears those that
 * it frees. */
static bool
has_attrs(const advfs_mcell_t *mc)
{
	return advfs_rec_find(mc, ADVFS_BMTR_FS_STAT, sizeof(advfs_fs_stat_t),
	    NULL) != NULL;
}

/*
 * Whether an mcell is free.  Until all files have claimed theirs, one with a
 * tag can still belong to a file that was not looked at yet, and so can one
 * with the attributes of a file, if its tag was lost.
 */
static bool
cell_free(struct ck *ck, const advfs_cell_ref_t *c, const advfs_bmt_page_t *pg)
{
	const advfs_mcell_t *mc;

	if (cell_claimed(ck, c))
		return false;
	mc = &pg->bsMCA[c->cell];
	return ck->owners || (mc->tag.num == 0 && !has_attrs(mc));
}

/* Write the free list of a BMT page */
static int
bmt_relink(struct ck *ck, uint32_t vd, uint32_t page)
{
	advfs_bmt_page_t pg;
	advfs_cell_ref_t c = { vd, page, 0 };
	advfs_mcell_id_t next;
	uint32_t i, n = 0;
	int rc;

	rc = advfs_rsv_read(ck->dom, vd, ADVFS_RSV_BMT, page, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	memset(&next, 0, sizeof(next));
	for (i = ADVFS_BSPG_CELLS; i > 0; i--) {
		c.cell = i - 1U;
		if (!cell_free(ck, &c, &pg))
			continue;
		memset(&pg.bsMCA[c.cell], 0, sizeof(pg.bsMCA[c.cell]));
		pg.bsMCA[c.cell].nextMCId = next;
		next.cell = c.cell & 0x1fU;
		next.page = page & 0x7ffffffU;
		n++;
	}
	pg.nextfreeMCId = next;
	pg.freeMcellCnt = ADVFS_W32(n);
	return advfs_rsv_write(ck->dom, vd, ADVFS_RSV_BMT, page, &pg);
}

/* Give up an mcell */
static int
cell_release(struct ck *ck, const advfs_cell_ref_t *c)
{
	advfs_bmt_page_t pg;
	int rc;

	rc = advfs_rsv_read(ck->dom, c->vd, ADVFS_RSV_BMT, c->page, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	memset(&pg.bsMCA[c->cell], 0, sizeof(pg.bsMCA[c->cell]));
	rc = advfs_rsv_write(ck->dom, c->vd, ADVFS_RSV_BMT, c->page, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	cell_claim(ck, c, false);
	return bmt_relink(ck, c->vd, c->page);
}

/* Whether an mcell was free before the repairs.  Only such a place can be
 * written without harm while another page still leads to the old mcells. */
static bool
cell_unused(struct ck *ck, const advfs_cell_ref_t *c)
{
	advfs_bmt_page_t pg;

	return advfs_rsv_read_disk(ck->dom, c->vd, ADVFS_RSV_BMT, c->page,
	    &pg) == ADVFS_E_OK && pg.bsMCA[c->cell].tag.num == 0;
}

/* Take a free mcell on a volume; its content is up to the caller.  One that
 * was freed in this run can be taken in the next one. */
static int
cell_alloc(struct ck *ck, uint32_t vd, advfs_cell_ref_t *c)
{
	struct volst *v = vol_st(ck, vd);
	advfs_bmt_page_t pg;

	if (v == NULL)
		return ADVFS_E_NOENT;
	c->vd = vd;
	for (c->page = 0; c->page < v->bmt_pages; c->page++) {
		if (advfs_rsv_read(ck->dom, vd, ADVFS_RSV_BMT, c->page, &pg) !=
		    ADVFS_E_OK || advfs_bmt_page_validate(&pg) != ADVFS_E_OK)
			continue;
		for (c->cell = 0; c->cell < ADVFS_BSPG_CELLS; c->cell++) {
			/* 0/0 ends a chain, so nothing can refer to it */
			if (!cell_free(ck, c, &pg) ||
			    (c->page == 0 && c->cell == 0) ||
			    !cell_unused(ck, c))
				continue;
			cell_claim(ck, c, true);
			return bmt_relink(ck, vd, c->page);
		}
	}
	return ADVFS_E_NOENT;
}

/* Find cnt free blocks in a row and allocate them */
static int
blocks_alloc(struct ck *ck, uint32_t vd, uint32_t cnt, uint32_t *blk)
{
	struct volst *v = vol_st(ck, vd);
	uint32_t b, run = 0, i;

	if (v == NULL || v->sbm == NULL || v->sbm_doubt)
		return ADVFS_E_IO;	/* not the same as a full volume */
	for (b = MIN_DATA_BLK; b < v->pgs; b++) {
		if (bit_get(v->used, b) || bit_get(v->sbm, b)) {
			run = 0;
			continue;
		}
		if (++run < cnt)
			continue;
		*blk = b + 1U - cnt;
		for (i = *blk; i <= b; i++) {
			bit_set(v->used, i);
			bit_set(v->sbm, i);
		}
		claim_note(ck, vd, *blk, cnt, NULL, false);
		return advfs_sbm_modify(ck->dom, vd, *blk, cnt, true);
	}
	return ADVFS_E_NOENT;
}

static int
cell_read(struct ck *ck, const advfs_cell_ref_t *c, advfs_bmt_page_t *pg)
{
	return advfs_rsv_read(ck->dom, c->vd, ADVFS_RSV_BMT, c->page, pg);
}

static int
cell_write(struct ck *ck, const advfs_cell_ref_t *c,
    const advfs_bmt_page_t *pg)
{
	return advfs_rsv_write(ck->dom, c->vd, ADVFS_RSV_BMT, c->page, pg);
}

/* An entry of an extent map that is to be written */
struct xt {
	advfs_extent_t	 x;
	uint32_t	 vd;		/* 0: a hole or the end, on any volume */
};

/* An mcell that is to be written, with the entries that it gets */
struct xt_cell {
	advfs_cell_ref_t ref;		/* the volume is known first */
	uint32_t	 first, n;
	bool		 have;		/* ref is complete */
};

static int
add_extent(struct xt **x, uint32_t *n, uint32_t *alloc, uint32_t page,
    uint32_t vd, uint32_t blk)
{
	if (*n == *alloc) {
		uint32_t want = *alloc ? *alloc * 2U : 16U;
		struct xt *p = realloc(*x, want * sizeof(*p));

		if (p == NULL)
			return ADVFS_E_NOMEM;
		*x = p;
		*alloc = want;
	}
	(*x)[*n].x.bfPage = ADVFS_W32(page);
	(*x)[*n].x.vdBlk = ADVFS_W32(blk);
	(*x)[*n].vd = vd;
	(*n)++;
	return ADVFS_E_OK;
}

/*
 * Divide the entries into mcells.  An extent is on the volume of the mcell
 * that lists it.  c[0] is the primary mcell; there have to be nx + 1.
 */
static uint32_t
map_divide(const struct xt *x, uint32_t nx, struct xt_cell *c, uint32_t vd)
{
	uint32_t i, k = 0, max = ADVFS_BMT_XTNTS;
	bool any = false;		/* c[k] can still go anywhere */

	c[0].ref.vd = vd;
	for (i = 0; i < nx; i++) {
		if (c[k].n == max || (x[i].vd != 0 && !any &&
		    x[i].vd != c[k].ref.vd)) {
			c[++k].first = i;
			c[k].ref.vd = vd;
			max = ADVFS_BMT_XTRA_XTNTS;
			any = true;
		}
		if (x[i].vd != 0 && any) {
			c[k].ref.vd = x[i].vd;
			any = false;
		}
		c[k].n++;
	}
	return k + 1U;
}

/*
 * Whether the new chain can take the place of the old one with one write: all
 * mcells of the old one are on one page, and the primary mcell, which is on
 * another, still leads to the first of them and has the same extents.
 */
static bool
chain_in_place(struct ck *ck, const advfs_file_t *f, const struct xt *x,
    const struct xt_cell *c, uint32_t n)
{
	const advfs_cell_ref_t *old = f->map.cell, *at = NULL;
	const advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	uint32_t i;

	if (n < 2U || f->map.ncell < 2U || c[1].ref.vd != old[1].vd ||
	    advfs_rsv_read_disk(ck->dom, f->cell.vd, ADVFS_RSV_BMT,
	    f->cell.page, &pg) != ADVFS_E_OK)
		return false;
	xr = advfs_rec_find(&pg.bsMCA[f->cell.cell], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	if (xr == NULL || ADVFS_R16(xr->firstXtnt.xCnt) != c[0].n ||
	    ADVFS_R32(xr->chainVdIndex) != old[1].vd ||
	    xr->chainMCId.page != old[1].page ||
	    xr->chainMCId.cell != old[1].cell)
		return false;
	for (i = 0; i < c[0].n; i++) {
		if (memcmp(&xr->firstXtnt.bsXA[i], &x[i].x,
		    sizeof(x[i].x)) != 0)
			return false;
	}
	for (i = 1; i < f->map.ncell; i++) {
		if (cell_unused(ck, &old[i]))
			continue;
		if (at == NULL)
			at = &old[i];
		if (old[i].vd != at->vd || old[i].page != at->page)
			return false;
	}
	return true;
}

/*
 * Find mcells for a map.  Those of the old chain are taken again only if they
 * change in the same write as the first one, if all others change in one write,
 * or if this run has added them.
 * The others become free, and new ones take their place, so that the file has
 * either the old chain or the new one if the run ends half way.
 */
static int
map_cells(struct ck *ck, const advfs_file_t *f, const struct xt *x,
    struct xt_cell *c, uint32_t n)
{
	const bool place = chain_in_place(ck, f, x, c, n);
	const advfs_cell_ref_t *old = f->map.cell;
	uint32_t i, k;
	int rc;

	for (i = 1; i < f->map.ncell; i++) {
		/* A chain with a loop has some twice, or the primary one */
		if (cell_in(&old[i], &f->cell, 1) ||
		    cell_in(&old[i], old + 1, i - 1U))
			continue;
		for (k = 1; k < n; k++) {
			if (!c[k].have && c[k].ref.vd == old[i].vd)
				break;
		}
		if (!place &&
		    (old[i].vd != f->cell.vd || old[i].page != f->cell.page) &&
		    !cell_unused(ck, &old[i]))
			k = n;
		if (k < n) {
			c[k].ref = old[i];
			c[k].have = true;
			continue;
		}
		rc = cell_release(ck, &old[i]);
		if (rc != ADVFS_E_OK)
			return rc;
	}
	for (k = 1; k < n; k++) {
		if (c[k].have)
			continue;
		rc = cell_alloc(ck, c[k].ref.vd, &c[k].ref);
		if (rc != ADVFS_E_OK)
			return rc;
		c[k].have = true;
	}
	return ADVFS_E_OK;
}

/*
 * Write the extent map of a file from f->map.run: up to two entries go into
 * the primary mcell, the others into a chain of mcells.
 */
static int
map_store(struct ck *ck, advfs_file_t *f)
{
	struct xt *x = NULL;
	struct xt_cell *c = NULL;
	advfs_cell_ref_t *list;
	uint32_t nx = 0, xalloc = 0, n, i, k;
	uint32_t page = 0, end_vd = 0, end_blk = 0;
	advfs_mcell_t *mc;
	advfs_extent_rec_t *xr;
	advfs_xtra_xt_t *xx;
	advfs_mcell_rec_t hdr;
	advfs_bmt_page_t pg;
	int rc = ADVFS_E_OK;

	/* The size tells about a hole at the end */
	while (f->map.nrun > 0 &&
	    f->map.run[f->map.nrun - 1U].blk == ADVFS_XTNT_TERM)
		f->map.npages = f->map.run[--f->map.nrun].page;
	f->map.odd = NULL;

	for (i = 0; i < f->map.nrun && rc == ADVFS_E_OK; i++) {
		const advfs_run_t *r = &f->map.run[i];
		bool hole = r->blk == ADVFS_XTNT_TERM;
		uint32_t vd = hole ? 0 : r->vd;

		if (nx == 0 || vd != end_vd || (!hole && end_blk != r->blk))
			rc = add_extent(&x, &nx, &xalloc, page, vd, r->blk);
		page += r->cnt;
		end_vd = vd;
		end_blk = hole ? 0 : r->blk + r->cnt;
	}
	if (rc == ADVFS_E_OK)
		rc = add_extent(&x, &nx, &xalloc, page, 0, ADVFS_XTNT_TERM);
	if (rc != ADVFS_E_OK)
		goto out;

	c = calloc(nx + 1U, sizeof(*c));
	if (c == NULL) {
		rc = ADVFS_E_NOMEM;
		goto out;
	}
	n = map_divide(x, nx, c, f->cell.vd);
	c[0].ref = f->cell;
	rc = map_cells(ck, f, x, c, n);
	if (rc == ADVFS_E_OK)
		rc = cell_read(ck, &f->cell, &pg);
	if (rc != ADVFS_E_OK)
		goto out;
	mc = &pg.bsMCA[f->cell.cell];
	xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (xr == NULL) {
		rc = ADVFS_E_CORRUPT;
		goto out;
	}
	xr->firstXtnt.xCnt = ADVFS_W16((uint16_t)c[0].n);
	xr->firstXtnt.mcellCnt = ADVFS_W16((uint16_t)n);
	memset(xr->firstXtnt.bsXA, 0, sizeof(xr->firstXtnt.bsXA));
	for (i = 0; i < c[0].n; i++)
		xr->firstXtnt.bsXA[i] = x[i].x;
	xr->chainVdIndex = 0;
	memset(&xr->chainMCId, 0, sizeof(xr->chainMCId));
	if (n > 1) {
		xr->chainVdIndex = ADVFS_W32(c[1].ref.vd);
		xr->chainMCId.page = c[1].ref.page & 0x7ffffffU;
		xr->chainMCId.cell = c[1].ref.cell & 0x1fU;
	}
	f->mc = *mc;
	rc = cell_write(ck, &f->cell, &pg);

	for (k = 1; k < n && rc == ADVFS_E_OK; k++) {
		rc = cell_read(ck, &c[k].ref, &pg);
		if (rc != ADVFS_E_OK)
			break;
		mc = &pg.bsMCA[c[k].ref.cell];
		memset(mc, 0, sizeof(*mc));
		mc->tag = f->mc.tag;
		mc->bfSetTag = f->mc.bfSetTag;
		if (k + 1U < n) {
			mc->nextVdIndex = ADVFS_W16((uint16_t)c[k + 1U].ref.vd);
			mc->nextMCId.page = c[k + 1U].ref.page & 0x7ffffffU;
			mc->nextMCId.cell = c[k + 1U].ref.cell & 0x1fU;
		}
		memset(&hdr, 0, sizeof(hdr));
		hdr.bCnt = sizeof(hdr) + sizeof(*xx);
		hdr.type = ADVFS_BSR_XTRA_XTNTS;
		memcpy(mc->bsMR0, &hdr, sizeof(hdr));
		xx = (advfs_xtra_xt_t *)(mc->bsMR0 + sizeof(hdr));
		xx->blksPerPage = ADVFS_W16(ADVFS_PGSZ_IN_BLKS);
		xx->xCnt = ADVFS_W16((uint16_t)c[k].n);
		for (i = 0; i < c[k].n; i++)
			xx->bsXA[i] = x[c[k].first + i].x;
		rc = cell_write(ck, &c[k].ref, &pg);
	}
	if (rc == ADVFS_E_OK) {
		/* So that it can be stored again */
		list = calloc(n, sizeof(*list));
		if (list == NULL) {
			rc = ADVFS_E_NOMEM;
			goto out;
		}
		for (k = 0; k < n; k++)
			list[k] = c[k].ref;
		free(f->map.cell);
		f->map.cell = list;
		f->map.ncell = f->map.ncell_alloc = n;
	}
out:
	free(x);
	free(c);
	return rc;
}

/* Write mode, size and link count */
static int
attr_store(struct ck *ck, const advfs_file_t *f)
{
	advfs_bmt_page_t pg;
	advfs_fs_stat_t *st;
	int rc;

	rc = cell_read(ck, &f->cell, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	st = advfs_rec_find(&pg.bsMCA[f->cell.cell], ADVFS_BMTR_FS_STAT,
	    sizeof(*st), NULL);
	if (st == NULL)
		return ADVFS_E_CORRUPT;
	st->advfs_st_mode = ADVFS_W32(f->attr.mode);
	st->advfs_st_nlink = ADVFS_W32(f->attr.nlink);
	st->advfs_st_size = (int64_t)ADVFS_W64((uint64_t)f->attr.size);
	st->dir_tag.num = ADVFS_W32(f->attr.dir.num);
	st->dir_tag.seq = ADVFS_W32(f->attr.dir.seq);
	return cell_write(ck, &f->cell, &pg);
}

static int
tag_clear(struct ck *ck, uint32_t num)
{
	advfs_tag_record_t rec;
	uint16_t seq;
	int rc;

	rc = advfs_tag_read(ck->dom, num, &rec);
	if (rc != ADVFS_E_OK)
		return rc;
	seq = ADVFS_R16(rec.u.inuse.seqNo) & (uint16_t)~ADVFS_TD_IN_USE;
	memset(&rec, 0, sizeof(rec));
	rec.u.free_slot.seqNo = ADVFS_W16(seq);
	rc = advfs_tag_write(ck->dom, num, &rec);
	if (rc == ADVFS_E_OK)
		rc = advfs_tag_relink(ck->dom, true);
	if (rc != ADVFS_E_OK)
		return rc;
	ck->tag[num].state = T_FREE;
	return ADVFS_E_OK;
}

/* Nothing shall bring back the file with this tag any more */
static int
tag_forget(struct ck *ck, uint32_t num)
{
	if (num >= ck->nfreed) {
		uint8_t *map = realloc(ck->freed, ck->ntags / 8U + 1U);

		if (map == NULL) {
			ck->nomem = true;
			return ADVFS_E_NOMEM;
		}
		memset(map + (ck->nfreed + 7U) / 8U, 0, ck->ntags / 8U + 1U -
		    (ck->nfreed + 7U) / 8U);
		ck->freed = map;
		ck->nfreed = (ck->ntags / 8U + 1U) * 8U;
	}
	bit_set(ck->freed, num);
	return ADVFS_E_OK;
}

/* Remember what a file has before its mcells get another tag, see held_lost() */
static int
held_add(struct ck *ck, uint32_t num, const advfs_map_t *map,
    const advfs_props_t *props)
{
	const uint32_t n = map->nrun + map->ncell + props->ncell;
	struct held *p, *h;
	uint32_t i;

	p = realloc(ck->held, ((size_t)ck->nheld + n) * sizeof(*p));
	if (p == NULL)
		return n == 0 ? ADVFS_E_OK : ADVFS_E_NOMEM;
	ck->held = p;
	memset(p + ck->nheld, 0, n * sizeof(*p));
	for (i = 0; i < n; i++) {
		h = &p[ck->nheld];
		h->num = num;
		if (i < map->nrun) {
			if (map->run[i].blk == ADVFS_XTNT_TERM)
				continue;
			h->vd = map->run[i].vd;
			h->blk = map->run[i].blk;
			h->cnt = map->run[i].cnt;
		} else {
			h->cell = i - map->nrun < map->ncell ?
			    map->cell[i - map->nrun] :
			    props->cell[i - map->nrun - map->ncell];
		}
		ck->nheld++;
	}
	return ADVFS_E_OK;
}

/* Forget what a file had.  empty: only if it has no blocks. */
static void
held_drop(struct ck *ck, uint32_t num, bool empty)
{
	uint32_t i, n = 0;

	for (i = 0; i < ck->nheld && empty; i++) {
		if (ck->held[i].num == num && ck->held[i].cnt > 0)
			return;
	}
	for (i = 0; i < ck->nheld; i++) {
		if (ck->held[i].num != num)
			ck->held[n++] = ck->held[i];
	}
	ck->nheld = n;
}

/* A file got a copy of blocks that it shared, and can have other mcells */
static void
held_renew(struct ck *ck, uint32_t num)
{
	advfs_props_t props;
	advfs_file_t f;
	uint32_t i;
	int rc;

	for (i = 0; i < ck->nheld && ck->held[i].num != num; i++)
		continue;
	if (i == ck->nheld || advfs_file_open(ck->dom, num, &f) != ADVFS_E_OK)
		return;
	rc = advfs_props_load(ck->dom, &f, &props);
	if (rc == ADVFS_E_OK) {
		held_drop(ck, num, false);
		rc = held_add(ck, num, &f.map, &props);
		advfs_props_free(&props);
	}
	if (rc == ADVFS_E_NOMEM)
		ck->nomem = true;
	advfs_file_close(&f);
}

/*
 * Give up a file.  The next round finds its mcells and blocks without owner.
 * But while the owners of some are not known, nothing of that is freed, and
 * then another run would take the first mcell for a file that lost its tag.
 * So that one goes with the tag, like in the kernel module.  It is not in the
 * free list yet, which can be damaged.  A tag that leads to another mcell is
 * wrong itself, and that mcell can be a part of the file.
 */
static int
tag_give_up(struct ck *ck, uint32_t num)
{
	const advfs_cell_ref_t *c = &ck->tag[num].home;
	advfs_tag_record_t rec;
	advfs_bmt_page_t pg;
	int rc;

	rc = advfs_tag_read(ck->dom, num, &rec);
	if (rc == ADVFS_E_OK)
		rc = tag_clear(ck, num);
	if (rc == ADVFS_E_OK)
		rc = tag_forget(ck, num);
	if (rc != ADVFS_E_OK || c->vd == 0 ||
	    ADVFS_R16(rec.u.inuse.vdIndex) != c->vd ||
	    rec.u.inuse.bfMCId.page != c->page ||
	    rec.u.inuse.bfMCId.cell != c->cell ||
	    ADVFS_R16(rec.u.inuse.seqNo) != ck->tag[num].home_seq)
		return rc;
	rc = cell_read(ck, c, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	memset(&pg.bsMCA[c->cell], 0, sizeof(pg.bsMCA[c->cell]));
	return cell_write(ck, c, &pg);
}

/* An empty file is not worth a tag, even if it got one again */
static int
tag_free(struct ck *ck, uint32_t num)
{
	int rc = tag_give_up(ck, num);

	if (rc == ADVFS_E_OK)
		held_drop(ck, num, true);
	return rc;
}

/* A free tag that no lost file has or had, and the sequence number for its next
 * use.  0: there is none. */
static uint32_t
tag_new(struct ck *ck, uint16_t *seq)
{
	advfs_tag_record_t rec;
	uint32_t num;
	uint16_t old;

	for (num = ADVFS_TAG_ROOT + 1U; num < ck->ntags; num++) {
		if (ck->tag[num].state != T_FREE || ck->tag[num].lost ||
		    ck->tag[num].home_seq != 0 || ck->tag[num].strays ||
		    advfs_tag_read(ck->dom, num, &rec) != ADVFS_E_OK)
			continue;
		old = ADVFS_R16(rec.u.free_slot.seqNo);
		if ((old & ADVFS_TD_IN_USE) || old + 1U >= ADVFS_TD_DEAD_SLOT)
			continue;
		*seq = (uint16_t)((old + 1U) | ADVFS_TD_IN_USE);
		return num;
	}
	return 0;
}

/* Append a page to a directory */
static int
dir_append(struct ck *ck, advfs_file_t *f, uint8_t page[ADVFS_PGSZ],
    uint32_t *blk)
{
	advfs_dir_block_t tr;
	advfs_run_t *run;
	uint16_t v16;
	int rc;

	rc = blocks_alloc(ck, f->cell.vd, 1, blk);
	if (rc != ADVFS_E_OK)
		return rc;
	run = realloc(f->map.run, (f->map.nrun + 1U) * sizeof(*run));
	if (run == NULL)
		return ADVFS_E_NOMEM;
	f->map.run = run;
	f->map.nrun_alloc = f->map.nrun + 1U;
	run += f->map.nrun++;
	memset(run, 0, sizeof(*run));
	run->page = f->map.npages++;
	run->cnt = 1;
	run->blk = *blk;
	run->vd = f->cell.vd;
	rc = map_store(ck, f);
	if (rc != ADVFS_E_OK)
		return rc;
	f->attr.size = (int64_t)f->map.npages * ADVFS_PGSZ;
	/* The root of an old volume can be without attributes */
	rc = f->has_attr ? attr_store(ck, f) : ADVFS_E_OK;
	if (rc != ADVFS_E_OK)
		return rc;

	memset(page, 0, ADVFS_PGSZ);
	v16 = ADVFS_W16(ADVFS_DIR_USABLE_SZ);
	memcpy(page + 4, &v16, 2);
	memset(&tr, 0, sizeof(tr));
	tr.largestFreeSpace = ADVFS_W32(ADVFS_DIR_USABLE_SZ);
	tr.pageType = ADVFS_W32(ADVFS_DIR_PAGE_SEQ);
	memcpy(page + ADVFS_DIR_BLOCK_OFF, &tr, sizeof(tr));
	return advfs_dom_write(ck->dom, f->cell.vd, *blk, page);
}

/* Put a name into the free space of sz bytes at off */
static void
put_entry(uint8_t *page, uint32_t off, uint32_t sz, const char *name,
    uint32_t tag, uint32_t seq)
{
	uint32_t nlen = (uint32_t)strlen(name);
	uint32_t toff = (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(nlen);
	uint32_t esz = toff + 8U, v32;
	uint16_t v16;

	memset(page + off, 0, sz);
	if (sz - esz >= ADVFS_DIR_ENTRY_MIN) {
		v16 = ADVFS_W16((uint16_t)(sz - esz));
		memcpy(page + off + esz + 4U, &v16, 2);
	} else {
		esz = sz;
	}
	v32 = ADVFS_W32(tag);
	memcpy(page + off, &v32, 4);
	memcpy(page + off + toff, &v32, 4);
	v16 = ADVFS_W16((uint16_t)esz);
	memcpy(page + off + 4U, &v16, 2);
	v16 = ADVFS_W16((uint16_t)nlen);
	memcpy(page + off + 6U, &v16, 2);
	memcpy(page + off + 8U, name, nlen);
	v32 = ADVFS_W32(seq);
	memcpy(page + off + toff + 4U, &v32, 4);
}

/* Set the trailer from the entries of the page */
static void
dir_trailer(uint8_t *page)
{
	uint32_t off, last = 0, free_sz = 0, run = 0;
	advfs_dir_block_t tr;
	advfs_dirent_t de;

	for (off = 0; off < ADVFS_DIR_USABLE_SZ; off += de.size) {
		int kind = advfs_dirent_decode(page, off, &de);

		if (kind == -1)
			break;
		/* Free entries next to each other can take one name */
		run = kind == 0 ? run + de.size : 0;
		if (kind != 0)
			last = off;
		if (run > free_sz)
			free_sz = run;
	}
	memset(&tr, 0, sizeof(tr));
	tr.lastEntry_offset = ADVFS_W32(last);
	tr.largestFreeSpace = ADVFS_W32(free_sz);
	tr.pageType = ADVFS_W32(ADVFS_DIR_PAGE_SEQ);
	memcpy(page + ADVFS_DIR_BLOCK_OFF, &tr, sizeof(tr));
}

/* Add a name to a directory */
static int
dir_add(struct ck *ck, uint32_t dir, const char *name, uint32_t child)
{
	uint32_t need = (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(strlen(name)) + 8U;
	uint32_t pg, vd, blk, off, start;
	uint8_t page[ADVFS_PGSZ];
	advfs_dirent_t de;
	advfs_file_t f;
	int rc, kind;

	rc = advfs_file_open(ck->dom, dir, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	for (pg = 0; pg < f.map.npages; pg++) {
		if (!advfs_map_find(&f.map, pg, &vd, &blk) ||
		    advfs_dom_read(ck->dom, vd, blk, page) != ADVFS_E_OK)
			continue;
		start = UINT32_MAX;
		for (off = 0; off < ADVFS_DIR_USABLE_SZ; off += de.size) {
			kind = advfs_dirent_decode(page, off, &de);
			if (kind == -1)
				break;
			if (kind != 0) {
				start = UINT32_MAX;
				continue;
			}
			if (start == UINT32_MAX)
				start = off;
			if (off + de.size - start >= need)
				goto found;
		}
	}
	rc = dir_append(ck, &f, page, &blk);
	if (rc != ADVFS_E_OK)
		goto out;
	vd = f.cell.vd;
	start = off = 0;
	de.size = ADVFS_DIR_USABLE_SZ;
found:
	put_entry(page, start, off + de.size - start, name, child,
	    ck->tag[child].seq);
	dir_trailer(page);
	rc = advfs_dom_write(ck->dom, vd, blk, page);
out:
	advfs_file_close(&f);
	return rc;
}

/*
 * Change the entries of a directory that have a certain name, or that name a
 * certain tag: give them another tag, or free them if that is 0.
 */
static int
dir_change(struct ck *ck, uint32_t dir, const char *name, uint32_t child,
    uint32_t new_tag)
{
	uint32_t pg, vd, blk, off, v32, toff;
	uint8_t page[ADVFS_PGSZ];
	advfs_dirent_t de;
	advfs_file_t f;
	int rc, kind;

	rc = advfs_file_open(ck->dom, dir, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	for (pg = 0; pg < f.map.npages && rc == ADVFS_E_OK; pg++) {
		bool changed = false;

		if (!advfs_map_find(&f.map, pg, &vd, &blk))
			continue;
		rc = advfs_dom_read(ck->dom, vd, blk, page);
		for (off = 0; rc == ADVFS_E_OK && off < ADVFS_DIR_USABLE_SZ;
		    off += de.size) {
			kind = advfs_dirent_decode(page, off, &de);
			if (kind == -1)
				break;
			if (kind != 1)
				continue;
			if (name != NULL ? strcmp(de.name, name) != 0 :
			    de.tag.num != child || strcmp(de.name, ".") == 0 ||
			    strcmp(de.name, "..") == 0)
				continue;
			v32 = ADVFS_W32(new_tag);
			memcpy(page + off, &v32, 4);
			if (new_tag != 0) {
				toff = (uint32_t)
				    ADVFS_DIR_ENTRY_TAG_OFF(de.namelen);
				memcpy(page + off + toff, &v32, 4);
				v32 = ADVFS_W32(ck->tag[new_tag].seq);
				memcpy(page + off + toff + 4U, &v32, 4);
			}
			changed = true;
		}
		if (changed && rc == ADVFS_E_OK) {
			dir_trailer(page);
			rc = advfs_dom_write(ck->dom, vd, blk, page);
		}
	}
	advfs_file_close(&f);
	return rc;
}

/* Count a new directory in the links of the one that it is in */
static int
link_add(struct ck *ck, uint32_t dir)
{
	advfs_file_t f;
	int rc;

	if (!ck->tag[dir].has_attr)
		return ADVFS_E_OK;
	rc = advfs_file_open(ck->dom, dir, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	if (f.attr.nlink < UINT32_MAX)
		f.attr.nlink++;
	rc = attr_store(ck, &f);
	if (rc == ADVFS_E_OK)
		ck->tag[dir].nlink = f.attr.nlink;
	advfs_file_close(&f);
	return rc;
}

/* Write into the attributes of a file which directory it is in now */
static int
parent_store(struct ck *ck, uint32_t num, uint32_t dir)
{
	advfs_file_t f;
	int rc;

	if (!ck->tag[num].has_attr)
		return ADVFS_E_OK;
	rc = advfs_file_open(ck->dom, num, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	f.attr.dir.num = dir;
	f.attr.dir.seq = ck->tag[dir].seq;
	rc = attr_store(ck, &f);
	advfs_file_close(&f);
	return rc;
}

/* Make a directory in the root directory.  Returns its tag, 0 on error. */
static uint32_t
make_dir(struct ck *ck, const char *name)
{
	advfs_mcell_rec_t hdr;
	advfs_extent_rec_t *xr;
	advfs_fs_stat_t *st;
	advfs_tag_record_t rec;
	advfs_bmt_page_t pg;
	advfs_cell_ref_t c;
	advfs_mcell_t *mc;
	advfs_file_t f;
	uint8_t page[ADVFS_PGSZ], *p;
	uint32_t num, blk;
	uint16_t seq;
	int64_t now = (int64_t)time(NULL);
	int rc;

	num = tag_new(ck, &seq);
	if (num == 0)
		return 0;
	if (cell_alloc(ck, 1, &c) != ADVFS_E_OK ||
	    cell_read(ck, &c, &pg) != ADVFS_E_OK)
		return 0;

	memset(&rec, 0, sizeof(rec));
	rec.u.inuse.seqNo = ADVFS_W16(seq);
	rec.u.inuse.vdIndex = ADVFS_W16((uint16_t)c.vd);
	rec.u.inuse.bfMCId.page = c.page & 0x7ffffffU;
	rec.u.inuse.bfMCId.cell = c.cell & 0x1fU;

	mc = &pg.bsMCA[c.cell];
	memset(mc, 0, sizeof(*mc));
	mc->tag.num = ADVFS_W32(num);
	mc->tag.seq = ADVFS_W32(seq);
	mc->bfSetTag.num = ADVFS_W32(ADVFS_TAG_FILESET);
	mc->bfSetTag.seq = ADVFS_W32(ck->tag[ADVFS_TAG_FILESET].seq);
	p = mc->bsMR0;
	memset(&hdr, 0, sizeof(hdr));
	hdr.bCnt = sizeof(hdr) + sizeof(*xr);
	hdr.type = ADVFS_BSR_XTNTS;
	memcpy(p, &hdr, sizeof(hdr));
	xr = (advfs_extent_rec_t *)(p + sizeof(hdr));
	xr->type = ADVFS_W32(ADVFS_BSXMT_APPEND);
	xr->blksPerPage = ADVFS_W32(ADVFS_PGSZ_IN_BLKS);
	xr->firstXtnt.mcellCnt = ADVFS_W16(1);
	xr->firstXtnt.xCnt = ADVFS_W16(1);
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	p += (hdr.bCnt + 3U) & ~3U;
	hdr.bCnt = sizeof(hdr) + sizeof(*st);
	hdr.type = ADVFS_BMTR_FS_STAT;
	memcpy(p, &hdr, sizeof(hdr));
	st = (advfs_fs_stat_t *)(p + sizeof(hdr));
	st->advfs_st_mode = ADVFS_W32(S_IFDIR | 0700U);
	st->advfs_st_nlink = ADVFS_W32(2);
	st->dir_tag.num = ADVFS_W32(ADVFS_TAG_ROOT);
	st->dir_tag.seq = ADVFS_W32(ck->tag[ADVFS_TAG_ROOT].seq);
	st->advfs_st_atime = (int64_t)ADVFS_W64((uint64_t)now);
	st->advfs_st_mtime = st->advfs_st_atime;
	st->advfs_st_ctime = st->advfs_st_atime;

	rc = cell_write(ck, &c, &pg);
	if (rc == ADVFS_E_OK)
		rc = advfs_tag_write(ck->dom, num, &rec);
	if (rc == ADVFS_E_OK)
		rc = advfs_tag_relink(ck->dom, true);
	if (rc != ADVFS_E_OK)
		return 0;
	memset(&ck->tag[num], 0, sizeof(ck->tag[num]));
	ck->tag[num].state = T_DIR;
	ck->tag[num].has_attr = true;
	ck->tag[num].seq = seq;
	ck->tag[num].nlink = 2;

	rc = advfs_file_open(ck->dom, num, &f);
	if (rc != ADVFS_E_OK) {
		memset(&ck->tag[num], 0, sizeof(ck->tag[num]));
		return 0;
	}
	rc = dir_append(ck, &f, page, &blk);
	if (rc == ADVFS_E_OK) {
		put_entry(page, 0, ADVFS_DIR_USABLE_SZ, ".", num, seq);
		put_entry(page, 20, ADVFS_DIR_USABLE_SZ - 20U, "..",
		    ADVFS_TAG_ROOT, ck->tag[ADVFS_TAG_ROOT].seq);
		dir_trailer(page);
		rc = advfs_dom_write(ck->dom, f.cell.vd, blk, page);
	}
	advfs_file_close(&f);
	if (rc == ADVFS_E_OK)
		rc = dir_add(ck, ADVFS_TAG_ROOT, name, num);
	if (rc == ADVFS_E_OK)
		rc = link_add(ck, ADVFS_TAG_ROOT);
	if (rc != ADVFS_E_OK) {
		memset(&ck->tag[num], 0, sizeof(ck->tag[num]));
		return 0;
	}
	ck->tag[num].names = 1;
	ck->tag[num].parent = ck->tag[num].dotdot = ADVFS_TAG_ROOT;
	ck->tag[num].dot = num;
	ck->tag[num].npages = 1;
	ck->tag[ADVFS_TAG_ROOT].subdirs++;
	return num;
}

/* ------------------------------------------------------------------ */
/* Superblock                                                         */
/* ------------------------------------------------------------------ */

/* Entry i of the volume table; false behind its end */
static bool
member_get(const uint8_t *sb, uint32_t i, advfs_vol_member_t *vm)
{
	size_t off = ADVFS_VOL_MEMBER_TBL_OFF + i * sizeof(*vm);

	if (off + sizeof(*vm) > MSFS_MAGIC_OFFSET)
		return false;
	memcpy(vm, sb + off, sizeof(*vm));
	return true;
}

static bool
member_ok(const advfs_vol_member_t *vm, uint32_t i)
{
	return vm->vdIndex != 0 &&
	    advfs_vol_member_validate(vm, 0) == ADVFS_E_OK &&
	    ADVFS_R32(vm->vdIndex) == i + 1U;
}

static void
member_make(advfs_vol_member_t *vm, const advfs_volume_t *v,
    const advfs_domain_id_t *id)
{
	memset(vm, 0, sizeof(*vm));
	vm->vdIndex = ADVFS_W32(v->vd);
	vm->state = ADVFS_W32(ADVFS_VD_MOUNTED);
	vm->vdBlkCnt = ADVFS_W32(v->vd_blk_cnt != 0 ? v->vd_blk_cnt : v->pgs);
	vm->stgCluster = ADVFS_W32(ADVFS_PGSZ_IN_BLKS);
	vm->vdMntId = *id;
}

/* Whether a place has a smaller size of a volume than the one that is used, and
 * it is one that the volume can have */
static bool
size_differs(const advfs_volume_t *v)
{
	return v->least != 0 && v->least < (v->vd_blk_cnt != 0 ?
	    v->vd_blk_cnt : v->pgs);
}

static bool
sizes_differ(const struct ck *ck)
{
	uint32_t i;

	for (i = 0; i < ck->dom->nvol; i++) {
		if (size_differs(&ck->dom->vol[i]))
			return true;
	}
	return false;
}

/* Index and size in the attributes of the volumes; see vol_identify */
static void
check_vol_attr(struct ck *ck)
{
	uint8_t buf[ADVFS_PGSZ];
	const advfs_bmt_page_t *pg = (const void *)buf;
	advfs_vol_attr_t *va;
	uint32_t i, cnt;
	bool fix;

	for (i = 0; i < ck->dom->nvol; i++) {
		const advfs_volume_t *v = &ck->dom->vol[i];

		/* The repairs below write it to all places */
		if (v->size_doubt)
			(void)prob(ck, RISK, "volume %u: it is not sure that "
			    "its size is %u blocks", v->vd, v->vd_blk_cnt);
		if (advfs_rsv_read(ck->dom, v->vd, ADVFS_RSV_RBMT, 0, buf) !=
		    ADVFS_E_OK)
			continue;	/* reported already */
		va = advfs_rec_find(&pg->bsMCA[ADVFS_RBMT_ATTR_CELL],
		    ADVFS_BSR_VD_ATTR, sizeof(*va), NULL);
		if (va == NULL) {
			(void)prob(ck, NOFIX, "volume %u has no volume "
			    "attributes", v->vd);
			continue;
		}
		cnt = v->vd_blk_cnt != 0 ? v->vd_blk_cnt : v->pgs;
		if (ADVFS_R16(va->vdIndex) == v->vd &&
		    ADVFS_R32(va->vdBlkCnt) == cnt)
			continue;
		if (v->vd_blk_cnt == 0) {
			/* member_make does the same */
			fix = prob(ck, RISK, "volume %u: nothing tells its "
			    "size, only that of its device, %u blocks", v->vd,
			    cnt);
		} else {
			fix = prob(ck, SAFE, "volume %u, %u blocks: its "
			    "attributes are for volume %u with %u blocks",
			    v->vd, cnt, ADVFS_R16(va->vdIndex),
			    ADVFS_R32(va->vdBlkCnt));
		}
		if (fix) {
			va->vdIndex = ADVFS_W16((uint16_t)v->vd);
			va->vdBlkCnt = ADVFS_W32(cnt);
			done(ck, advfs_rsv_write(ck->dom, v->vd,
			    ADVFS_RSV_RBMT, 0, buf), "writing the RBMT");
		}
	}
}

#define VD_UNKNOWN	UINT32_MAX

static bool
not_given(struct ck *ck, uint32_t vd)
{
	return vd != 0 && vd <= ADVFS_MAX_VDI &&
	    advfs_dom_vol(ck->dom, vd) == NULL;
}

/*
 * The index of a volume that has mcells of files here and that was not given,
 * or 0.  An mcell is where the tag directory or another mcell says.  Nothing
 * was checked by now, so this also looks at damaged pages; a free mcell has no
 * tag.  VD_UNKNOWN: a part of the tag directory is missing.  After a read
 * error nothing is written.
 */
static uint32_t
volume_missing(struct ck *ck)
{
	advfs_tdir_pg_t td;
	advfs_bmt_page_t pg;
	uint32_t i, p, k, vd;
	int rc;

	for (p = 0; p < ck->dom->td_pages; p++) {
		rc = advfs_rsv_read(ck->dom, 1, ADVFS_RSV_TAGDIR, p, &td);
		if (rc == ADVFS_E_CORRUPT)
			return VD_UNKNOWN;
		if (rc != ADVFS_E_OK) {
			io_error(ck, 1, "tag directory page", p);
			continue;
		}
		for (k = p == 0 ? 1U : 0U; k < ADVFS_TD_TAGS_PG; k++) {
			vd = ADVFS_R16(td.tMapA[k].u.inuse.vdIndex);
			if ((ADVFS_R16(td.tMapA[k].u.inuse.seqNo) &
			    ADVFS_TD_IN_USE) && not_given(ck, vd))
				return vd;
		}
	}
	for (i = 0; i < ck->dom->nvol; i++) {
		const advfs_volume_t *v = &ck->dom->vol[i];

		for (p = 0; p < v->rsv[ADVFS_RSV_BMT].npages; p++) {
			rc = advfs_rsv_read(ck->dom, v->vd, ADVFS_RSV_BMT, p,
			    &pg);
			if (rc == ADVFS_E_IO)
				io_error(ck, v->vd, "BMT page", p);
			if (rc != ADVFS_E_OK)
				continue;
			for (k = 0; k < ADVFS_BSPG_CELLS; k++) {
				const advfs_mcell_t *mc = &pg.bsMCA[k];
				const advfs_extent_rec_t *xr;

				if (mc->tag.num == 0)
					continue;
				/* Attributes and extents have a chain each */
				vd = ADVFS_R16(mc->nextVdIndex);
				if (not_given(ck, vd))
					return vd;
				xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS,
				    sizeof(*xr), NULL);
				vd = xr != NULL ? ADVFS_R32(xr->chainVdIndex) :
				    0;
				if (not_given(ck, vd))
					return vd;
			}
		}
	}
	return 0;
}

/* The uuid of the domain from a good domain root on a volume other than 1.  All
 * volumes have the same, or they are not mounted together. */
static bool
other_uuid(struct ck *ck, const advfs_domain_id_t *id, advfs_uuid_t *uuid)
{
	uint8_t buf[ADVFS_PGSZ];
	advfs_domain_root_t dr;
	const advfs_volume_t *v;
	uint32_t i;

	for (i = 0; i < ck->dom->nvol; i++) {
		v = &ck->dom->vol[i];
		if (v->vd == 1 || advfs_dom_read(ck->dom, v->vd,
		    MSFS_FAKE_SB_BLK, buf) != ADVFS_E_OK)
			continue;
		memcpy(&dr, buf, sizeof(dr));
		if (advfs_domain_root_validate(&dr) != ADVFS_E_OK ||
		    memcmp(&dr.domain_id, id, sizeof(*id)) != 0)
			continue;
		memcpy(uuid, &dr.domain_uuid, sizeof(*uuid));
		return true;
	}
	return false;
}

/*
 * The first volumes of the port did not have a domain root, and no kernel
 * module mounts them without one.  All that it needs is in other places.
 * This also makes the missing entries of the volume table, which is on the
 * same page, buf.
 */
static bool
root_make(struct ck *ck, uint8_t *buf, advfs_domain_root_t *dr)
{
	advfs_bmt_page_t pg;
	advfs_vol_member_t vm;
	const advfs_domain_attr_t *da = NULL;
	const advfs_volume_t *w;
	advfs_domain_id_t id;
	advfs_uuid_t uuid;
	uint32_t crc, i, n = 0;
	bool known;

	if (advfs_rsv_read(ck->dom, 1, ADVFS_RSV_RBMT, 0, &pg) == ADVFS_E_OK)
		da = advfs_rec_find(&pg.bsMCA[ADVFS_RBMT_ATTR_CELL],
		    ADVFS_BSR_DMN_ATTR, sizeof(*da), NULL);
	if (da != NULL) {
		id = da->bfDomainId;
		/* A root for less volumes than there are would let the domain
		 * be mounted without the others */
		i = volume_missing(ck);
		if (i != 0) {
			if (i == VD_UNKNOWN)
				(void)prob(ck, NOFIX, "the domain root and "
				    "a part of the tag directory are missing");
			else
				(void)prob(ck, NOFIX, "the domain root is "
				    "missing, and volume %u of the domain was "
				    "not given", i);
			ck->res->missing_vol = true;
			return false;
		}
		for (i = 0; i < ck->dom->nvol; i++) {
			w = &ck->dom->vol[i];
			if (advfs_vol_member(ck->dom, w, &id))
				continue;
			(void)prob(ck, NOFIX, "the domain root is missing, "
			    "and volume %u does not tell its domain", w->vd);
			ck->res->missing_vol = true;
			return false;
		}
	}
	known = da != NULL && other_uuid(ck, &id, &uuid);
	if (da != NULL && !known && ck->dom->nvol > 1) {
		(void)prob(ck, NOFIX, "the domain root is missing, and no "
		    "other volume has a good one");
		ck->res->fatal = true;
		return false;
	}
	if (!prob(ck, da != NULL ? RISK : NOFIX, "the domain root is missing, "
	    "the volume cannot be mounted"))
		return false;

	for (i = 0; i < ADVFS_MAX_VDI && member_get(buf, i, &vm); i++) {
		w = advfs_dom_vol(ck->dom, i + 1U);
		if (!member_ok(&vm, i)) {
			if (w == NULL)
				continue;
			member_make(&vm, w, &id);
			memcpy(buf + ADVFS_VOL_MEMBER_TBL_OFF +
			    i * sizeof(vm), &vm, sizeof(vm));
		}
		n++;
	}
	memset(dr, 0, sizeof(*dr));
	dr->magic = ADVFS_W32(MSFS_MAGIC);
	dr->ods_version = ADVFS_W32(BFD_ODS_LAST_VERSION);
	dr->vd_count = ADVFS_W32(n);
	dr->domain_id = id;
	dr->rbmt_blk = ADVFS_W32(MSFS_RESERVED_BLKS);

	/* Without others any uuid will do, but not another one each time */
	if (known) {
		memcpy(&dr->domain_uuid, &uuid, sizeof(uuid));
	} else {
		crc = ADVFS_W32(advfs_crc32c(&id, sizeof(id)));
		memcpy(&dr->domain_uuid, &id, sizeof(id));
		memcpy((uint8_t *)&dr->domain_uuid + 8, &crc, sizeof(crc));
		((uint8_t *)&dr->domain_uuid)[6] = 0x80;	/* version 8 */
		((uint8_t *)&dr->domain_uuid)[8] = 0x80;
	}
	return true;
}

static void
check_super(struct ck *ck)
{
	uint8_t buf[ADVFS_PGSZ], rbuf[ADVFS_PGSZ];
	advfs_bmt_page_t *rbmt = (void *)rbuf;
	advfs_domain_attr_t *da;
	const advfs_volume_t *v = advfs_dom_vol(ck->dom, 1), *w;
	advfs_domain_root_t dr;
	advfs_vol_member_t vm;
	advfs_uuid_t uuid;
	uint32_t magic, i, members = 0, vds, cnt;
	bool changed = false, bad = false, kept = false, agree = false;
	int rc;

	for (i = 0; i < ck->dom->nvol; i++) {
		w = &ck->dom->vol[i];
		if (w->vd_blk_cnt > w->dev_pgs)
			(void)prob(ck, NOFIX, "volume %u has %u blocks, but "
			    "%s only %u", w->vd, w->vd_blk_cnt, w->path,
			    w->dev_pgs);
	}
	if (advfs_dom_read(ck->dom, 1, MSFS_FAKE_SB_BLK, buf) != ADVFS_E_OK) {
		io_error(ck, 1, "superblock at", MSFS_FAKE_SB_BLK);
		return;
	}
	w = advfs_dom_foreign(ck->dom, true);
	if (w != NULL) {
		/* Its blocks have nothing to do with the files here */
		(void)prob(ck, NOFIX, "volume %u, %s, is part of another "
		    "domain", w->vd, w->path);
		ck->res->missing_vol = true;
		return;
	}

	memcpy(&magic, buf + MSFS_MAGIC_OFFSET, 4);
	if (ADVFS_R32(magic) != MSFS_MAGIC) {
		if (prob(ck, SAFE, "superblock: the magic number is %08x",
		    ADVFS_R32(magic))) {
			magic = ADVFS_W32(MSFS_MAGIC);
			memcpy(buf + MSFS_MAGIC_OFFSET, &magic, 4);
			changed = true;
		}
	}

	memcpy(&dr, buf, sizeof(dr));
	rc = advfs_domain_root_validate(&dr);
	if (rc == ADVFS_E_LEGACY_IMAGE) {
		/* With the magic number the checksum tells if the rest is
		 * there, and then the number of volumes counts, too */
		magic = dr.magic;
		dr.magic = ADVFS_W32(MSFS_MAGIC);
		if (advfs_domain_root_validate(&dr) == ADVFS_E_OK) {
			rc = ADVFS_E_OK;
			bad = prob(ck, SAFE, "domain root: the magic number "
			    "is missing");
		} else {
			dr.magic = magic;
		}
	}
	if (rc == ADVFS_E_LEGACY_IMAGE) {
		if (!root_make(ck, buf, &dr))
			goto out;
		bad = true;
	} else if (rc == ADVFS_E_BAD_CHECKSUM) {
		if (prob(ck, SAFE, "domain root: wrong checksum"))
			bad = true;
	} else if (rc != ADVFS_E_OK) {
		if (prob(ck, RISK, "domain root is damaged (error %d)", rc)) {
			dr.magic = ADVFS_W32(MSFS_MAGIC);
			dr.ods_version = ADVFS_W32(BFD_ODS_LAST_VERSION);
			dr.rbmt_blk = ADVFS_W32(MSFS_RESERVED_BLKS);
			bad = true;
		} else {
			kept = true;
		}
	}

	if (advfs_rsv_read(ck->dom, 1, ADVFS_RSV_RBMT, 0, rbuf) == ADVFS_E_OK) {
		da = advfs_rec_find(&rbmt->bsMCA[ADVFS_RBMT_ATTR_CELL],
		    ADVFS_BSR_DMN_ATTR, sizeof(*da), NULL);
		for (i = 0; i < ck->dom->nvol && rc == ADVFS_E_OK; i++)
			agree = agree || (ck->dom->vol[i].vd != 1 &&
			    advfs_vol_member(ck->dom, &ck->dom->vol[i],
			    &dr.domain_id));
		if (da != NULL && memcmp(&da->bfDomainId, &dr.domain_id,
		    sizeof(dr.domain_id)) != 0 &&
		    prob(ck, RISK, "domain root and RBMT have different "
		    "domain ids")) {
			/* Another volume can tell which one is right */
			if (agree) {
				da->bfDomainId = dr.domain_id;
				done(ck, advfs_rsv_write(ck->dom, 1,
				    ADVFS_RSV_RBMT, 0, rbuf),
				    "writing the RBMT");
			} else {
				dr.domain_id = da->bfDomainId;
				bad = true;
			}
		}
	}

	/* A damaged root and volume table say nothing about other volumes */
	if (rc != ADVFS_E_OK && volume_missing(ck) != 0) {
		(void)prob(ck, NOFIX, "the domain root is damaged, and a volume "
		    "of the domain was not given");
		ck->res->missing_vol = true;
		return;
	}

	/* Of a damaged root any part can be wrong, and that of another volume
	 * is good */
	if (rc != ADVFS_E_OK && other_uuid(ck, &dr.domain_id, &uuid) &&
	    memcmp(&uuid, &dr.domain_uuid, sizeof(uuid)) != 0 &&
	    prob(ck, SAFE, "domain root: the UUID is not that of the other "
	    "volumes")) {
		memcpy(&dr.domain_uuid, &uuid, sizeof(uuid));
		bad = true;
	}

	/* The member table ends at the magic number at the latest */
	vds = ADVFS_R32(dr.vd_count);
	for (i = 0; i < ADVFS_MAX_VDI && member_get(buf, i, &vm); i++) {
		if (!member_ok(&vm, i))
			continue;
		members++;
		if (advfs_dom_vol(ck->dom, i + 1U) == NULL) {
			fprintf(ck->opt->out, "Volume %u of the domain was "
			    "not given.\n", i + 1U);
			ck->res->missing_vol = true;
			ck->incomplete = true;
			continue;
		}
		w = advfs_dom_vol(ck->dom, i + 1U);
		cnt = w->vd_blk_cnt != 0 ? w->vd_blk_cnt : w->pgs;
		/* A size that was not used must not count in the next round,
		 * when other repairs have made this entry a good one */
		if (ADVFS_R32(vm.vdBlkCnt) != cnt &&
		    prob(ck, w->vd_blk_cnt != 0 ? SAFE : RISK, "volume %u has "
		    "%u blocks, but %u in the volume table", i + 1U, cnt,
		    ADVFS_R32(vm.vdBlkCnt))) {
			vm.vdBlkCnt = ADVFS_W32(cnt);
			memcpy(buf + ADVFS_VOL_MEMBER_TBL_OFF + i * sizeof(vm),
			    &vm, sizeof(vm));
			changed = true;
		}
	}
	for (i = 0; i < ADVFS_MAX_VDI && member_get(buf, i, &vm); i++) {
		w = advfs_dom_vol(ck->dom, i + 1U);
		if ((vm.vdIndex == 0 && (w == NULL || members == 0)) ||
		    member_ok(&vm, i))
			continue;
		if (w != NULL && w->vd != 1 && (members >= vds ||
		    !advfs_vol_member(ck->dom, w, &dr.domain_id))) {
			(void)prob(ck, NOFIX, "volume %u is not in the volume "
			    "table", i + 1U);
			continue;
		}
		if (w != NULL) {
			members++;
			if (prob(ck, SAFE, "entry %u of the volume table is "
			    "damaged", i + 1U)) {
				member_make(&vm, w, &dr.domain_id);
				memcpy(buf + ADVFS_VOL_MEMBER_TBL_OFF +
				    i * sizeof(vm), &vm, sizeof(vm));
				changed = true;
			}
			continue;
		}
		/* With the right number of others there is no such volume */
		if (members != vds) {
			(void)prob(ck, NOFIX, "entry %u of the volume table is "
			    "damaged", i + 1U);
			if (rc == ADVFS_E_OK && members < vds)
				ck->res->missing_vol = true;
			members++;
		} else if (prob(ck, RISK, "entry %u of the volume table is "
		    "for no volume", i + 1U)) {
			memset(buf + ADVFS_VOL_MEMBER_TBL_OFF + i * sizeof(vm),
			    0, sizeof(vm));
			changed = true;
		}
	}
	if (members == 0) {
		if (prob(ck, SAFE, "the volume table is empty")) {
			member_make(&vm, v, &dr.domain_id);
			memcpy(buf + ADVFS_VOL_MEMBER_TBL_OFF, &vm,
			    sizeof(vm));
			changed = true;
		}
	} else if (vds > members && rc == ADVFS_E_OK) {
		/* The number has a checksum, so the entry must be gone */
		(void)prob(ck, NOFIX, "the domain has %u volumes, but only %u "
		    "are in the volume table", vds, members);
		ck->res->missing_vol = true;
	} else if (vds != members && !kept &&
	    prob(ck, vds > members ? RISK : SAFE, "domain root: %u volumes, "
	    "but %u in the table", vds, members)) {
		dr.vd_count = ADVFS_W32(members);
		bad = true;
	}
	if (bad) {
		dr.crc32c = ADVFS_W32(advfs_crc32c(&dr,
		    offsetof(advfs_domain_root_t, crc32c)));
		memcpy(buf, &dr, sizeof(dr));
		changed = true;
	}
out:
	if (changed)
		done(ck, advfs_dom_write(ck->dom, 1, MSFS_FAKE_SB_BLK, buf),
		    "writing the superblock");
}

/* The own entry of a volume in its volume table is damaged, but its copy of the
 * domain root is good.  Nothing but the tools reads this entry. */
static void
fix_member(struct ck *ck, const advfs_volume_t *v, uint8_t buf[],
    const advfs_domain_root_t *dr)
{
	advfs_vol_member_t vm;
	bool fix;

	/* This also writes its size, see check_roots() */
	ck->hold = ck->waits = ck->keep_sizes && size_differs(v);
	fix = prob(ck, SAFE, "volume %u: its entry of the volume table is "
	    "damaged", v->vd);
	ck->hold = ck->waits = false;
	if (!fix)
		return;
	member_make(&vm, v, &dr->domain_id);
	memcpy(buf + ADVFS_VOL_MEMBER_TBL_OFF, &vm, sizeof(vm));
	done(ck, advfs_dom_write(ck->dom, v->vd, MSFS_FAKE_SB_BLK, buf),
	    "writing the superblock");
}

/* As only the owner can know what disk this is, nothing may be written */
static void
super_destroyed(struct ck *ck, const advfs_volume_t *v)
{
	(void)prob(ck, NOFIX, "volume %u: the superblock of %s is destroyed, "
	    "and it can be the wrong disk or an older copy.  \"A destroyed "
	    "superblock\" in fsck_advfs.md tells how to go on", v->vd, v->path);
	ck->res->missing_vol = ck->res->no_super = true;
}

/*
 * The domain root on volume 1 is damaged and stays so.  Look for volumes with a
 * destroyed superblock all the same, as otherwise the journal would be replayed
 * to what can be the wrong disk.  The id of the domain is that of volume 1, or
 * what the root still has.
 */
static void
check_supers(struct ck *ck, const advfs_domain_id_t *id)
{
	uint8_t buf[ADVFS_PGSZ];
	const advfs_bmt_page_t *pg = (const void *)buf;
	const advfs_domain_attr_t *da = NULL;
	advfs_domain_id_t attr = *id;
	advfs_domain_root_t dr;
	const advfs_volume_t *v;
	uint32_t i;

	if (advfs_rsv_read(ck->dom, 1, ADVFS_RSV_RBMT, 0, buf) == ADVFS_E_OK)
		da = advfs_rec_find(&pg->bsMCA[ADVFS_RBMT_ATTR_CELL],
		    ADVFS_BSR_DMN_ATTR, sizeof(*da), NULL);
	if (da != NULL)
		attr = da->bfDomainId;
	for (i = 0; i < ck->dom->nvol; i++) {
		v = &ck->dom->vol[i];
		if (advfs_vol_member(ck->dom, v, &attr) ||
		    advfs_vol_member(ck->dom, v, id))
			continue;
		if (advfs_dom_read(ck->dom, v->vd, MSFS_FAKE_SB_BLK, buf) !=
		    ADVFS_E_OK) {
			io_error(ck, v->vd, "superblock at", MSFS_FAKE_SB_BLK);
			continue;
		}
		memcpy(&dr, buf, sizeof(dr));
		if (advfs_domain_root_validate(&dr) != ADVFS_E_OK)
			super_destroyed(ck, v);
	}
}

/*
 * The module mounts a volume only with a domain root that has the uuid of that
 * on volume 1.  The number of volumes in it can be an old one.  If the whole
 * superblock is destroyed, only the owner can tell what disk this is: one that
 * was taken out has the id of the domain in its attributes, too, and an older
 * copy cannot always be told from the right one.
 */
static void
check_roots(struct ck *ck)
{
	advfs_domain_root_t dr, dr2;
	uint8_t buf[ADVFS_PGSZ];
	const advfs_volume_t *v;
	advfs_vol_member_t vm;
	uint32_t i, magic;
	bool valid, same, fix;

	if (advfs_dom_read(ck->dom, 1, MSFS_FAKE_SB_BLK, buf) != ADVFS_E_OK)
		return;		/* reported already */
	memcpy(&dr, buf, sizeof(dr));
	if (advfs_domain_root_validate(&dr) != ADVFS_E_OK) {
		check_supers(ck, &dr.domain_id);
		return;
	}
	for (i = 0; i < ck->dom->nvol; i++) {
		v = &ck->dom->vol[i];
		if (v->vd == 1)
			continue;
		if (advfs_dom_read(ck->dom, v->vd, MSFS_FAKE_SB_BLK, buf) !=
		    ADVFS_E_OK) {
			io_error(ck, v->vd, "superblock at", MSFS_FAKE_SB_BLK);
			continue;
		}
		memcpy(&dr2, buf, sizeof(dr2));
		valid = advfs_domain_root_validate(&dr2) == ADVFS_E_OK;
		same = valid && memcmp(&dr2.domain_uuid, &dr.domain_uuid,
		    sizeof(dr.domain_uuid)) == 0;
		if (!advfs_vol_member(ck->dom, v, &dr.domain_id)) {
			if (same && memcmp(&dr2.domain_id, &dr.domain_id,
			    sizeof(dr.domain_id)) == 0) {
				fix_member(ck, v, buf, &dr);
				continue;
			}
			super_destroyed(ck, v);
			continue;
		}
		if (same)
			continue;
		/* This also writes its size, see below */
		ck->hold = ck->waits = ck->keep_sizes && size_differs(v);
		fix = prob(ck, valid ? RISK : SAFE, "volume %u: its copy of "
		    "the domain root is %s, so it cannot be mounted", v->vd,
		    valid ? "that of another domain" : "damaged");
		ck->hold = ck->waits = false;
		if (!fix)
			continue;
		magic = ADVFS_W32(MSFS_MAGIC);
		memcpy(buf, &dr, sizeof(dr));
		memcpy(buf + MSFS_MAGIC_OFFSET, &magic, sizeof(magic));
		/* Its own entry counts again now, and could have another size.
		 * With another index it is a copy of the table. */
		if (member_get(buf, 0, &vm) && (member_ok(&vm, v->vd - 1U) ||
		    advfs_vol_member_validate(&vm, 0) != ADVFS_E_OK)) {
			member_make(&vm, v, &dr.domain_id);
			memcpy(buf + ADVFS_VOL_MEMBER_TBL_OFF, &vm,
			    sizeof(vm));
		}
		done(ck, advfs_dom_write(ck->dom, v->vd, MSFS_FAKE_SB_BLK,
		    buf), "writing the superblock");
	}
}

/* ------------------------------------------------------------------ */
/* Reserved bitfiles                                                  */
/* ------------------------------------------------------------------ */

static const char *const rsv_name[ADVFS_NRSV] = {
	"RBMT", "storage bitmap", "tag directory", "log", "BMT", "misc"
};

/* False if the domain cannot be checked any further */
static bool
check_reserved(struct ck *ck)
{
	uint8_t buf[ADVFS_PGSZ];
	const advfs_bmt_page_t *pg = (const void *)buf;
	uint32_t i, f, r;
	bool ok = true;

	if (vol_st(ck, 1) == NULL) {
		(void)prob(ck, NOFIX, "the first volume of the domain is "
		    "missing");
		ck->res->missing_vol = true;
		return false;
	}
	for (i = 0; i < ck->dom->nvol; i++) {
		advfs_volume_t *v = &ck->dom->vol[i];
		struct volst *s = &ck->vol[i];

		if (advfs_dom_read(ck->dom, v->vd, MSFS_RESERVED_BLKS, buf) !=
		    ADVFS_E_OK) {
			io_error(ck, v->vd, "RBMT at block",
			    MSFS_RESERVED_BLKS);
			return false;
		}
		if (advfs_bmt_page_validate(pg) != ADVFS_E_OK) {
			(void)prob(ck, NOFIX, "volume %u: the first page of "
			    "the RBMT is damaged", v->vd);
			return false;
		}

		(void)claim_blocks(ck, v->vd, 0, MSFS_RESERVED_BLKS + 1U);
		for (f = 0; f < ADVFS_NRSV; f++) {
			const advfs_map_t *m = &v->rsv[f];

			/* A volume added later only has these two */
			if (v->vd != 1 && f != ADVFS_RSV_SBM &&
			    f != ADVFS_RSV_BMT)
				continue;
			if (m->err != ADVFS_MAP_OK) {
				(void)prob(ck, NOFIX, "volume %u: the map of "
				    "the %s %s", v->vd, rsv_name[f], m->why);
				if (f != ADVFS_RSV_LOG && f != ADVFS_RSV_MISC)
					ok = false;
				/* Its other blocks are not free */
				ck->incomplete = true;
				for (r = 0; f == ADVFS_RSV_LOG && r < m->nrun;
				    r++) {
					if (m->run[r].blk != ADVFS_XTNT_TERM)
						(void)claim_blocks(ck,
						    m->run[r].vd, m->run[r].blk,
						    m->run[r].cnt);
				}
				continue;
			}
			if (f == ADVFS_RSV_MISC)
				continue;	/* the first 32 blocks */
			for (r = 0; r < m->nrun; r++) {
				const advfs_run_t *x = &m->run[r];

				if (x->blk == ADVFS_XTNT_TERM) {
					(void)prob(ck, NOFIX, "volume %u: the "
					    "%s has a hole", v->vd,
					    rsv_name[f]);
					if (f != ADVFS_RSV_LOG &&
					    f != ADVFS_RSV_TAGDIR)
						ok = false;
					continue;
				}
				if (f == ADVFS_RSV_RBMT && r == 0 &&
				    x->blk == MSFS_RESERVED_BLKS) {
					if (x->cnt > 1)
						(void)claim_blocks(ck, x->vd,
						    x->blk + 1U, x->cnt - 1U);
					continue;
				}
				if (!claim_blocks(ck, x->vd, x->blk, x->cnt))
					continue;
				/* A repair of one would damage the other */
				(void)prob(ck, NOFIX, "volume %u: blocks "
				    "%u-%u of the %s also belong to other "
				    "metadata", x->vd, x->blk,
				    x->blk + x->cnt - 1U, rsv_name[f]);
				ok = false;
			}
		}
		if (v->rsv[ADVFS_RSV_BMT].npages == 0 ||
		    v->rsv[ADVFS_RSV_SBM].npages <= (v->pgs - 1U) /
		    ADVFS_SBM_BITS) {
			(void)prob(ck, NOFIX, "volume %u: the BMT or the "
			    "storage bitmap is too short", v->vd);
			ok = false;
		}
		if (v->vd == 1 && ck->dom->td_pages == 0) {
			(void)prob(ck, NOFIX, "the tag directory cannot be "
			    "read");
			ok = false;
		} else if (v->vd == 1 && ck->dom->td_err == ADVFS_E_IO) {
			io_error(ck, 1, "tag directory behind page",
			    ck->dom->td_pages - 1U);
		}
		if (!ok)
			continue;

		/* mkfs sets more space aside for the first pages than they
		 * use: up to the 16 blocks for the root directory, behind
		 * the 16 for the tag directory, and around the bitmap */
		if (v->vd == 1) {
			s->pad = v->rsv[ADVFS_RSV_TAGDIR].run[0].blk + 32U;
			s->pad_from = v->rsv[ADVFS_RSV_SBM].run[0].blk;
			s->pad_to = s->pad_from +
			    v->rsv[ADVFS_RSV_SBM].npages * 16U;
		}
		memcpy(s->rsv, s->used, s->pgs / 8U + 1U);
	}
	return ok;
}

/* Load the storage bitmap */
static void
load_sbm(struct ck *ck)
{
	advfs_sbm_page_t pg;
	uint32_t i, p, w, b;
	uint64_t n;

	for (i = 0; i < ck->dom->nvol; i++) {
		struct volst *s = &ck->vol[i];

		s->sbm_doubt = advfs_vol_sbm_doubt(&ck->dom->vol[i]);
		for (p = 0; p <= (s->pgs - 1U) / ADVFS_SBM_BITS; p++) {
			if (advfs_rsv_read(ck->dom, s->vd, ADVFS_RSV_SBM, p,
			    &pg) != ADVFS_E_OK) {
				io_error(ck, s->vd, "storage bitmap page", p);
				free(s->sbm);
				s->sbm = NULL;
				break;
			}
			for (w = 0; w < ADVFS_SBM_WORDS; w++) {
				uint32_t v = ADVFS_R32(pg.map[w]);

				for (b = 0; v != 0; b++, v >>= 1) {
					n = (uint64_t)p * ADVFS_SBM_BITS +
					    w * 32U + b;
					if ((v & 1U) && n < s->pgs)
						bit_set(s->sbm,
						    (uint32_t)n);
				}
			}
		}
	}
}

/* Headers of the BMT pages.  The mcells are looked at with their files. */
static void
check_bmt_headers(struct ck *ck)
{
	advfs_bmt_page_t pg;
	uint32_t i, p;
	int rc;

	for (i = 0; i < ck->dom->nvol; i++) {
		struct volst *s = &ck->vol[i];

		for (p = 0; p < s->bmt_pages; p++) {
			rc = advfs_rsv_read(ck->dom, s->vd, ADVFS_RSV_BMT, p,
			    &pg);
			if (rc != ADVFS_E_OK) {
				io_error(ck, s->vd, "BMT page", p);
				continue;
			}
			if (advfs_bmt_page_validate(&pg) == ADVFS_E_OK &&
			    pg.pageId == p)
				continue;
			if (!prob(ck, RISK, "volume %u: the header of BMT "
			    "page %u is damaged", s->vd, p)) {
				if (advfs_bmt_page_validate(&pg) != ADVFS_E_OK)
					ck->incomplete = true;
				continue;
			}
			/* The free list is made anew further down */
			pg.pageId = p & 0x7ffffffU;
			pg.freeMcellCnt = 0;
			/* Property lists are read by the version */
			if (advfs_bmt_page_validate(&pg) != ADVFS_E_OK)
				pg.megaVersion = BFD_ODS_LAST_VERSION;
			memset(&pg.nextfreeMCId, 0, sizeof(pg.nextfreeMCId));
			done(ck, advfs_rsv_write(ck->dom, s->vd, ADVFS_RSV_BMT,
			    p, &pg), "writing the BMT page");
		}
	}
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

static bool
type_ok(uint32_t mode)
{
	switch (mode & S_IFMT) {
	case S_IFREG: case S_IFDIR: case S_IFLNK: case S_IFCHR:
	case S_IFBLK: case S_IFIFO: case S_IFSOCK:
		return true;
	default:
		return false;
	}
}

/* A directory starts with an entry "." that has its own tag */
static bool
looks_like_dir(struct ck *ck, const advfs_file_t *f)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_dirent_t de;
	uint32_t vd, blk;

	return advfs_map_find(&f->map, 0, &vd, &blk) &&
	    advfs_dom_read(ck->dom, vd, blk, page) == ADVFS_E_OK &&
	    advfs_dirent_decode(page, 0, &de) == 1 &&
	    de.tag.num == f->tag.num && strcmp(de.name, ".") == 0;
}

/* Whether an mcell has a tag and a part of a file.  The module clears those that
 * it frees. */
static bool
cell_filled(const advfs_mcell_t *mc)
{
	return mc->tag.num != 0 &&
	    (advfs_rec_find(mc, ADVFS_BSR_XTNTS,
	    sizeof(advfs_extent_rec_t), NULL) != NULL ||
	    advfs_rec_find(mc, ADVFS_BSR_XTRA_XTNTS,
	    offsetof(advfs_xtra_xt_t, bsXA), NULL) != NULL || has_attrs(mc));
}

/*
 * The mcells on the free list of a page, one bit for each.  If one of them is
 * filled, it is in use, and the list leads to it because it is damaged.  Then
 * nobody can say where it went wrong, and it does not count at all.
 */
static uint32_t
free_cells(const advfs_bmt_page_t *pg)
{
	uint32_t cells = 0, c = pg->nextfreeMCId.cell, n;
	const advfs_mcell_t *mc;

	for (n = ADVFS_R32(pg->freeMcellCnt); n > 0 &&
	    c < ADVFS_BSPG_CELLS && !(cells & (1U << c)); n--) {
		mc = &pg->bsMCA[c];
		if (cell_filled(mc))
			return 0;
		cells |= 1U << c;
		c = mc->nextMCId.cell;
	}
	return cells;
}

static int
xtra_cmp(const void *a, const void *b)
{
	const struct xtra *x = a, *y = b;

	if (x->num != y->num)
		return x->num < y->num ? -1 : 1;
	if (x->seq != y->seq)
		return x->seq < y->seq ? -1 : 1;
	return x->page < y->page ? -1 : x->page > y->page;
}

/* Remember the mcell if it goes on with an extent map */
static void
xtra_add(struct ck *ck, const advfs_mcell_t *mc, const advfs_cell_ref_t *c)
{
	const advfs_xtra_xt_t *xx;
	struct xtra *x;
	uint32_t want;

	xx = advfs_rec_find(mc, ADVFS_BSR_XTRA_XTNTS,
	    offsetof(advfs_xtra_xt_t, bsXA) + sizeof(advfs_extent_t), NULL);
	if (xx == NULL || xx->xCnt == 0)
		return;
	if (ck->nxtra == ck->xtra_alloc) {
		want = ck->xtra_alloc * 2U + 64U;
		x = realloc(ck->xtra, want * sizeof(*x));
		if (x == NULL) {
			ck->nomem = true;
			return;
		}
		ck->xtra = x;
		ck->xtra_alloc = want;
	}
	x = &ck->xtra[ck->nxtra++];
	x->num = ADVFS_R32(mc->tag.num);
	x->seq = ADVFS_R32(mc->tag.seq);
	x->page = ADVFS_R32(xx->bsXA[0].bfPage);
	x->ref = *c;
}

/* Whether an mcell is the same as the one at c, byte for byte */
static bool
cell_same(struct ck *ck, const advfs_cell_ref_t *c, const advfs_mcell_t *mc)
{
	advfs_bmt_page_t pg;

	return cell_read(ck, c, &pg) == ADVFS_E_OK &&
	    memcmp(&pg.bsMCA[c->cell], mc, sizeof(*mc)) == 0;
}

/* Another mcell at c has the same tag and sequence as the first one of a file
 * that is known so far */
static void
home_twin(struct ck *ck, struct tagst *t, const advfs_mcell_t *mc,
    const advfs_cell_ref_t *c)
{
	if (t->home.vd != 0) {
		if (cell_same(ck, &t->home, mc))
			return;
		t->twin[0] = t->home;
		t->twin[1] = *c;
		t->ntwin = 2;
		t->home.vd = 0;
	} else {
		t->ntwin = 3;
	}
}

static bool
cell_is(const advfs_cell_ref_t *a, const advfs_cell_ref_t *b)
{
	return a->vd == b->vd && a->page == b->page && a->cell == b->cell;
}

/*
 * Another tag can lead to one of two such mcells, and not have any other: then
 * it is the one of that file, with a damaged tag, and the other one is at home.
 */
static void
find_twins(struct ck *ck)
{
	advfs_tag_record_t rec;
	advfs_bmt_page_t pg;
	advfs_cell_ref_t c;
	struct tagst *t;
	uint32_t num, has;

	for (num = ADVFS_TAG_ROOT; num < ck->ntags; num++) {
		if (ck->tag[num].home_seq != 0 ||
		    advfs_tag_read(ck->dom, num, &rec) != ADVFS_E_OK ||
		    !(ADVFS_R16(rec.u.inuse.seqNo) & ADVFS_TD_IN_USE))
			continue;
		c.vd = ADVFS_R16(rec.u.inuse.vdIndex);
		c.page = rec.u.inuse.bfMCId.page;
		c.cell = rec.u.inuse.bfMCId.cell;
		if (c.cell >= ADVFS_BSPG_CELLS ||
		    cell_read(ck, &c, &pg) != ADVFS_E_OK)
			continue;
		has = ADVFS_R32(pg.bsMCA[c.cell].tag.num);
		if (has >= ck->ntags || ck->tag[has].ntwin != 2)
			continue;
		t = &ck->tag[has];
		if (cell_is(&t->twin[0], &c))
			t->home = t->twin[1];
		else if (cell_is(&t->twin[1], &c))
			t->home = t->twin[0];
		else
			continue;
		t->ntwin = 0;
	}
}

/*
 * The mcells know their tags, so a file can be found without the tag
 * directory.  Two mcells with the same tag and sequence tell nothing, unless
 * one is a copy of the other, so that both lead to the same file.  See also
 * find_twins().
 */
static void
find_homes(struct ck *ck)
{
	advfs_bmt_page_t pg;
	advfs_cell_ref_t c;
	struct tagst *t;
	uint32_t i, num, seq, listed;
	bool twins = false;

	for (i = 0; i < ck->dom->nvol; i++) {
		c.vd = ck->vol[i].vd;
		for (c.page = 0; c.page < ck->vol[i].bmt_pages; c.page++) {
			if (advfs_rsv_read(ck->dom, c.vd, ADVFS_RSV_BMT,
			    c.page, &pg) != ADVFS_E_OK ||
			    advfs_bmt_page_validate(&pg) != ADVFS_E_OK)
				continue;	/* reported already */
			listed = free_cells(&pg);
			for (c.cell = 0; c.cell < ADVFS_BSPG_CELLS; c.cell++) {
				const advfs_mcell_t *mc = &pg.bsMCA[c.cell];

				num = ADVFS_R32(mc->tag.num);
				seq = ADVFS_R32(mc->tag.seq);
				if ((listed & (1U << c.cell)) || num == 0)
					continue;
				xtra_add(ck, mc, &c);
				if (seq > UINT16_MAX ||
				    (num < ck->nfreed &&
				    bit_get(ck->freed, num)) ||
				    !(seq & ADVFS_TD_IN_USE) ||
				    mc->linkSegment != 0 ||
				    (num == ADVFS_TAG_FILESET ?
				    advfs_rec_find(mc, ADVFS_BSR_BFS_ATTR,
				    sizeof(advfs_fileset_entry_t), NULL) :
				    advfs_rec_find(mc, ADVFS_BMTR_FS_STAT,
				    sizeof(advfs_fs_stat_t), NULL)) == NULL)
					continue;
				if (num >= ck->ntags) {
					ck->nbehind++;
					ck->behind = num;
					continue;
				}
				t = &ck->tag[num];
				if (seq < t->home_seq)
					continue;
				if (seq == t->home_seq) {
					home_twin(ck, t, mc, &c);
					twins = twins || t->ntwin == 2;
					continue;
				}
				t->home = c;
				t->home_seq = (uint16_t)seq;
				t->ntwin = 0;
			}
		}
	}
	if (twins)
		find_twins(ck);
	if (ck->nxtra > 0)
		qsort(ck->xtra, ck->nxtra, sizeof(*ck->xtra), xtra_cmp);
}

static int
home_name(const advfs_dirent_t *de, void *arg)
{
	struct ck *ck = arg;
	struct tagst *t;

	if (de->tag.num >= ck->ntags || strcmp(de->name, ".") == 0 ||
	    strcmp(de->name, "..") == 0)
		return 0;
	t = &ck->tag[de->tag.num];
	if (de->tag.seq == t->home_seq)
		t->home_named = true;
	t->more_names |= t->any_name && de->tag.seq != t->name_seq;
	t->any_name = true;
	t->name_seq = (uint16_t)de->tag.seq;
	return 0;
}

/* Whether the mode is that of something else than a directory */
static bool
known_other(const advfs_file_t *f)
{
	const uint32_t type = f->has_attr ? f->attr.mode & S_IFMT : 0;

	return type == S_IFREG || type == S_IFLNK || type == S_IFCHR ||
	    type == S_IFBLK || type == S_IFIFO || type == S_IFSOCK;
}

/* The names in an open file, if it is a directory or could be one.  Its tag is
 * dark if there can be more of them after a repair. */
static void
home_dir(struct ck *ck, const advfs_file_t *f, struct tagst *t)
{
	uint32_t bad;

	if (looks_like_dir(ck, f)) {
		(void)advfs_dir_walk(ck->dom, f, home_name, ck, &bad);
		/* A map can also have lost its end */
		t->dark = bad > 0 || f->map.err != ADVFS_MAP_OK ||
		    (f->has_attr && f->attr.size / ADVFS_PGSZ >
		    (int64_t)f->map.npages);
	} else if (f->tag.num == ADVFS_TAG_ROOT || !known_other(f)) {
		/* The root directory is one, whatever its mode says */
		t->dark = true;
	} else {
		/* The mode can be wrong, and the pages tell it.  But that is
		 * no reason to keep all files that have no name. */
		t->dark = f->map.err != ADVFS_MAP_OK;
		return;
	}
	if (t->dark)
		ck->names_lost = true;
}

/* Open the file with this tag as find_home_names() has to see it.  Without
 * attributes it is not at home, but can still be a directory. */
static int
home_open(struct ck *ck, uint32_t num, advfs_file_t *f)
{
	const struct tagst *t = &ck->tag[num];

	return t->home.vd != 0 ? advfs_file_open_cell(ck->dom, &t->home, f) :
	    advfs_file_open(ck->dom, num, f);
}

/*
 * Which of the files at home have a name.  Not every module stored in which
 * directory a file is, so this looks at all of them.  names_lost stays from one
 * round to the next: a repair can cut a directory, and then nothing shows it any
 * more.
 *
 * A directory that was deleted long ago can still be here, and its blocks can
 * have a new owner.  Damage can look the same, so its names count as lost, too.
 *
 * With again only those are looked at whose names were not known.
 */
static void
find_home_names(struct ck *ck, bool again)
{
	advfs_file_t f;
	uint32_t num;
	int rc;

	ck->names_at = ck->rfixed;
	for (num = ADVFS_TAG_ROOT; num < ck->ntags; num++) {
		struct tagst *t = &ck->tag[num];

		if (again && !t->dark)
			continue;
		ck->names_tries += again;
		rc = home_open(ck, num, &f);
		if (rc != ADVFS_E_OK) {
			/* It can be a directory */
			t->dark = t->home.vd != 0 || rc != ADVFS_E_NOENT;
			if (t->home.vd != 0)
				ck->names_lost = true;
			continue;
		}
		home_dir(ck, &f, t);
		advfs_file_close(&f);
	}
}

/* Whether a directory has a name for the file at home.  A repair can have made
 * one readable since the last look. */
static bool
has_home_name(struct ck *ck, uint32_t num)
{
	const struct tagst *t = &ck->tag[num];

	if (!t->home_named && ck->names_at != ck->rfixed &&
	    ck->names_tries < MAX_TRIES)
		find_home_names(ck, true);
	return t->home_named;
}

/* Whether a file with this tag can have a name.  It has no first mcell. */
static bool
lost_named(struct ck *ck, uint32_t num, uint32_t seq)
{
	const struct tagst *t = &ck->tag[num];

	(void)has_home_name(ck, num);
	return ck->names_lost || t->more_names ||
	    (t->any_name && t->name_seq == (uint16_t)seq);
}

/* Make the tag lead to the first mcell of its file */
static bool
tag_restore(struct ck *ck, uint32_t num)
{
	const struct tagst *t = &ck->tag[num];
	advfs_tag_record_t good;
	int rc;

	memset(&good, 0, sizeof(good));
	good.u.inuse.seqNo = ADVFS_W16(t->home_seq);
	good.u.inuse.vdIndex = ADVFS_W16((uint16_t)t->home.vd);
	good.u.inuse.bfMCId.page = t->home.page & 0x7ffffffU;
	good.u.inuse.bfMCId.cell = t->home.cell & 0x1fU;
	rc = advfs_tag_write(ck->dom, num, &good);
	if (rc == ADVFS_E_OK)
		rc = advfs_tag_relink(ck->dom, true);
	done(ck, rc, "writing the tag");
	return rc == ADVFS_E_OK;
}

/*
 * The tag directory does not lead to a file with tag num; rec is what it has.
 * If the file is there nevertheless, the tag is damaged and not the file.
 * True: this has been reported, and *fixed says whether it was repaired.
 */
static bool
tag_damaged(struct ck *ck, uint32_t num, const advfs_tag_record_t *rec,
    bool *fixed)
{
	const struct tagst *t = &ck->tag[num];

	*fixed = false;
	if (t->home.vd == 0)
		return false;
	/* It can be the mcell of a file that was deleted long ago */
	if (num > ADVFS_TAG_ROOT &&
	    ADVFS_R16(rec->u.inuse.seqNo) != t->home_seq &&
	    !has_home_name(ck, num))
		return false;
	if (!prob(ck, SAFE, "tag %u is damaged, its file starts at mcell "
	    "%u.%u on volume %u", num, t->home.page, t->home.cell,
	    t->home.vd))
		return true;
	*fixed = tag_restore(ck, num);
	return true;
}

/* ------------------------------------------------------------------ */
/* Broken chains of mcells                                            */
/* ------------------------------------------------------------------ */

/* Let the chain of extents go on at to behind the mcell at.  The first mcell of
 * a file has the reference in its extent record. */
static int
chain_link(struct ck *ck, const advfs_cell_ref_t *at, bool first,
    const advfs_cell_ref_t *to)
{
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_mcell_t *mc;
	int rc;

	rc = cell_read(ck, at, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	mc = &pg.bsMCA[at->cell];
	if (first) {
		xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
		if (xr == NULL)
			return ADVFS_E_CORRUPT;
		xr->chainVdIndex = ADVFS_W32(to->vd);
		xr->chainMCId.page = to->page & 0x7ffffffU;
		xr->chainMCId.cell = to->cell & 0x1fU;
	} else {
		mc->nextVdIndex = ADVFS_W16((uint16_t)to->vd);
		mc->nextMCId.page = to->page & 0x7ffffffU;
		mc->nextMCId.cell = to->cell & 0x1fU;
	}
	return cell_write(ck, at, &pg);
}

/* The mcells of the file num in the list start at this index */
static uint32_t
chain_first(const struct ck *ck, uint32_t num)
{
	uint32_t lo = 0, hi = ck->nxtra, i;

	while (lo < hi) {
		i = lo + (hi - lo) / 2U;
		if (ck->xtra[i].num < num)
			lo = i + 1U;
		else
			hi = i;
	}
	return lo;
}

/* Whether any mcell of the file is not in its map.  If it cannot come behind
 * that, one of those in the map is wrong. */
static bool
chain_left(struct ck *ck, const advfs_file_t *f, uint32_t seq)
{
	const struct xtra *x;
	uint32_t i;

	for (i = chain_first(ck, f->tag.num); i < ck->nxtra; i++) {
		x = &ck->xtra[i];
		if (x->num != f->tag.num)
			break;
		if (x->seq == seq && !cell_claimed(ck, &x->ref) &&
		    !cell_in(&x->ref, f->map.cell, f->map.ncell))
			return true;
	}
	return false;
}

/*
 * The first mcell of the file that can come behind the have ones of its chain
 * in cell, or NULL.  only is false if another one starts with the same page:
 * one of them is an old copy.
 */
static const struct xtra *
chain_find(struct ck *ck, const advfs_file_t *f, uint32_t seq,
    const advfs_cell_ref_t *cell, uint32_t have, bool *only)
{
	const struct xtra *x, *found = NULL;
	uint32_t i;

	*only = true;
	for (i = chain_first(ck, f->tag.num); i < ck->nxtra &&
	    ck->xtra[i].num == f->tag.num; i++) {
		x = &ck->xtra[i];
		if (x->seq != seq || x->page < f->map.npages ||
		    (x->page == f->map.npages && f->map.open) ||
		    cell_claimed(ck, &x->ref) || cell_in(&x->ref, cell, have))
			continue;
		if (found != NULL) {
			*only = x->page != found->page;
			break;
		}
		found = x;
	}
	return found;
}

/* The mcell behind the one at, or false at the end of the chain.  Older volumes
 * leave the volume out. */
static bool
chain_next(const advfs_bmt_page_t *pg, const advfs_cell_ref_t *at, bool first,
    advfs_cell_ref_t *to)
{
	const advfs_mcell_t *mc = &pg->bsMCA[at->cell];
	const advfs_extent_rec_t *xr;

	if (first) {
		xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
		if (xr == NULL)
			return false;
		to->vd = ADVFS_R32(xr->chainVdIndex);
		to->page = xr->chainMCId.page;
		to->cell = xr->chainMCId.cell;
	} else {
		to->vd = ADVFS_R16(mc->nextVdIndex);
		to->page = mc->nextMCId.page;
		to->cell = mc->nextMCId.cell;
	}
	if (to->vd == 0)
		to->vd = at->vd;
	return to->page != 0 || to->cell != 0;
}

/*
 * Note the blocks of all files, as their maps are now.  Those behind the file
 * that is being checked have not claimed theirs yet.
 */
static bool
chain_owners(struct ck *ck)
{
	const advfs_run_t *r;
	struct volst *s;
	advfs_file_t f;
	uint32_t i, num, b;
	int rc;

	if (ck->maps)
		return true;
	for (i = 0; i < ck->dom->nvol; i++) {
		s = &ck->vol[i];
		if (s->maps == NULL)
			s->maps = calloc(1, s->pgs / 8U + 1U);
		if (s->maps == NULL) {
			ck->nomem = true;
			return false;
		}
	}
	for (num = 1; num < ck->ntags; num++) {
		rc = advfs_file_open(ck->dom, num, &f);
		if (rc != ADVFS_E_OK && ck->tag[num].home.vd != 0)
			rc = advfs_file_open_cell(ck->dom, &ck->tag[num].home,
			    &f);
		if (rc == ADVFS_E_NOMEM || rc == ADVFS_E_IO)
			return false;
		if (rc != ADVFS_E_OK)
			continue;
		for (i = 0; i < f.map.nrun; i++) {
			r = &f.map.run[i];
			s = vol_st(ck, r->vd);
			if (r->blk == ADVFS_XTNT_TERM || s == NULL)
				continue;
			for (b = r->blk; b < s->pgs && b - r->blk < r->cnt; b++)
				bit_set(s->maps, b);
		}
		advfs_file_close(&f);
	}
	ck->maps = true;
	return true;
}

/*
 * Whether the blocks that map has from page on are allocated.  The run at page
 * itself only got its length from the mcell that is to be linked, so no other
 * file may have its blocks.
 */
static bool
chain_blocks(struct ck *ck, const advfs_map_t *map, uint32_t page)
{
	const struct volst *s;
	const advfs_run_t *r;
	uint32_t i, b;

	for (i = 0; i < map->nrun; i++) {
		r = &map->run[i];
		if (r->page < page || r->blk == ADVFS_XTNT_TERM)
			continue;
		s = vol_st(ck, r->vd);
		if (s == NULL || s->sbm == NULL || r->blk >= s->pgs ||
		    r->cnt > s->pgs - r->blk)
			return false;
		for (b = r->blk; b - r->blk < r->cnt; b++) {
			if (!bit_get(s->sbm, b) ||
			    (r->page == page &&
			    (bit_get(s->used, b) || bit_get(s->maps, b))))
				return false;
		}
	}
	return true;
}

/*
 * Whether an mcell can be lost behind the start of the run at page.  Nothing
 * tells how long a hole was.  Other runs seem to be longer than in the map if
 * the block behind them is allocated, and no file has it.
 */
static bool
chain_lost(struct ck *ck, const advfs_map_t *map, uint32_t page)
{
	const struct volst *s;
	const advfs_run_t *r;
	uint32_t i, b;

	for (i = 0; i < map->nrun; i++) {
		r = &map->run[i];
		if (r->page > page || page - r->page >= r->cnt)
			continue;
		s = vol_st(ck, r->vd);
		b = r->blk + r->cnt;
		return r->page + r->cnt - page > 1U &&
		    (r->blk == ADVFS_XTNT_TERM || s == NULL || (b < s->pgs &&
		    bit_get(s->sbm, b) && !bit_get(s->used, b) &&
		    !bit_get(s->maps, b)));
	}
	return false;
}

/* The page behind the last one that the size of a file covers */
static uint32_t
file_end(const advfs_file_t *f)
{
	uint64_t n;

	if (!f->has_attr || f->attr.size < 0)
		return UINT32_MAX;
	n = ((uint64_t)f->attr.size + ADVFS_PGSZ - 1U) / ADVFS_PGSZ;
	return n < UINT32_MAX ? (uint32_t)n : UINT32_MAX;
}

/* Whether a map has the block, and for which page */
static bool
map_has(const advfs_map_t *map, uint32_t vd, uint32_t blk, uint32_t *page)
{
	const advfs_run_t *r;
	uint32_t i;

	for (i = 0; i < map->nrun; i++) {
		r = &map->run[i];
		if (r->blk != ADVFS_XTNT_TERM && r->vd == vd &&
		    blk >= r->blk && blk - r->blk < r->cnt) {
			*page = r->page + (blk - r->blk);
			return true;
		}
	}
	return false;
}

/* Whether a block cannot be one of a file: it is free, or two have it */
static bool
blk_bad(struct ck *ck, uint32_t vd, uint32_t blk)
{
	const struct volst *s = vol_st(ck, vd);

	return s == NULL || s->sbm == NULL || blk >= s->pgs ||
	    !bit_get(s->sbm, blk) || bit_get(s->dup, blk);
}

/* Whether the map has such a block for one of cnt pages */
static bool
map_bad(struct ck *ck, const advfs_map_t *map, uint32_t page, uint32_t cnt)
{
	const advfs_run_t *r;
	uint32_t i, b;

	for (i = 0; i < map->nrun; i++) {
		r = &map->run[i];
		if (r->blk == ADVFS_XTNT_TERM)
			continue;
		b = r->page < page ? page - r->page : 0;
		for (; b < r->cnt && (r->page + b) - page < cnt; b++) {
			if (blk_bad(ck, r->vd, r->blk + b))
				return true;
		}
	}
	return false;
}

/*
 * Whether the file has lost pages with the mcell at c: they are not in its map,
 * but their blocks are allocated, and nobody has them.  hole: whether the map
 * has nothing at all for one of them.  moved: whether the map has one of the
 * blocks, but for another page, or a bad block where the mcell has a hole.  If
 * the block there is good, then the mcell is one from before the hole was
 * filled, or was never linked after the hole was made.
 *
 * A crash can leave mcells with extents behind that never were in the map, or
 * are not any more.  The module allocates and frees the blocks of those
 * together with the reference, but for large changes it takes several
 * transactions, and then this is true for them as well.
 */
static bool
cell_missed(struct ck *ck, const advfs_file_t *f, const advfs_cell_ref_t *c,
    bool *hole, bool *moved)
{
	const struct volst *s = vol_st(ck, c->vd);
	uint32_t i, n, len, page, blk, cnt, vd, b;
	const advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	bool missed = false, mapped;

	*hole = *moved = false;
	if (s == NULL || s->sbm == NULL ||
	    cell_read(ck, c, &pg) != ADVFS_E_OK)
		return false;		/* that is reported elsewhere */
	xx = advfs_rec_find(&pg.bsMCA[c->cell], ADVFS_BSR_XTRA_XTNTS,
	    offsetof(advfs_xtra_xt_t, bsXA), &len);
	if (xx == NULL)
		return false;
	n = (len - (uint32_t)offsetof(advfs_xtra_xt_t, bsXA)) /
	    (uint32_t)sizeof(advfs_extent_t);
	if (n > ADVFS_R16(xx->xCnt))
		n = ADVFS_R16(xx->xCnt);
	for (i = 0; i < n; i++) {
		page = ADVFS_R32(xx->bsXA[i].bfPage);
		blk = ADVFS_R32(xx->bsXA[i].vdBlk);
		/* Nothing tells how long the last one is */
		cnt = i + 1U < n ? ADVFS_R32(xx->bsXA[i + 1U].bfPage) : page;
		cnt = cnt > page ? cnt - page : 1U;
		if (blk == ADVFS_XTNT_TERM || blk == ADVFS_PERM_HOLE_START) {
			/* The extent in front of it can seem to go on here */
			*moved = *moved || map_bad(ck, &f->map, page, cnt);
			continue;
		}
		for (; cnt > 0 && page < file_end(f) && blk < s->pgs;
		    cnt--, page++, blk++) {
			mapped = advfs_map_find(&f->map, page, &vd, &b);
			if (!bit_get(s->sbm, blk) ||
			    (mapped && vd == c->vd && b == blk))
				continue;
			if (bit_get(s->used, blk)) {
				*moved = *moved ||
				    map_has(&f->map, c->vd, blk, &b);
				continue;
			}
			missed = true;
			*hole = *hole || !mapped;
		}
	}
	return missed;
}

enum need {
	NEED_NOT,
	NEED_MAYBE,	/* it lacks its pages, or has others in their place */
	NEED_UNKNOWN,	/* the file cannot be read */
	NEED_HAS	/* it is in its map */
};

/* Whether the file num needs the mcell at c */
static enum need
cell_needed(struct ck *ck, uint32_t num, const advfs_cell_ref_t *c)
{
	enum need need = NEED_NOT;
	bool hole, moved = false;
	const struct xtra *x;
	advfs_bmt_page_t pg;
	advfs_file_t f;
	uint32_t i, seq;
	int rc;

	if (num >= ck->ntags)
		return NEED_NOT;
	rc = advfs_file_open(ck->dom, num, &f);
	if (rc != ADVFS_E_OK && ck->tag[num].home.vd != 0)
		rc = advfs_file_open_cell(ck->dom, &ck->tag[num].home, &f);
	if (rc == ADVFS_E_NOMEM)
		ck->nomem = true;
	if (rc == ADVFS_E_NOENT) {
		/* A file that lost its tag and first mcell can still have a
		 * name.  Then this is a part of it, like the others. */
		if (cell_read(ck, c, &pg) != ADVFS_E_OK)
			return NEED_UNKNOWN;
		seq = ADVFS_R32(pg.bsMCA[c->cell].tag.seq);
		for (i = chain_first(ck, num); i < ck->nxtra &&
		    ck->xtra[i].num == num; i++) {
			x = &ck->xtra[i];
			if (x->seq == seq && !cell_in(&x->ref, c, 1) &&
			    !cell_claimed(ck, &x->ref) &&
			    lost_named(ck, num, seq))
				return NEED_MAYBE;
		}
		return NEED_NOT;
	}
	if (rc != ADVFS_E_OK)
		return NEED_UNKNOWN;
	if (cell_in(c, f.map.cell, f.map.ncell))
		need = NEED_HAS;
	else if (f.map.err != ADVFS_MAP_OK || f.map.npages < file_end(&f) ||
	    cell_missed(ck, &f, c, &hole, &moved) || moved)
		need = NEED_MAYBE;
	advfs_file_close(&f);
	return need;
}

/*
 * Whether the damaged reference in the mcell at can be right, and lead to an
 * mcell that is lost and had pages in front of page.  *other: it leads to one
 * that could have them, but another file has it.
 */
static bool
chain_gap(struct ck *ck, const advfs_file_t *f, const advfs_cell_ref_t *at,
    bool first, uint32_t page, bool *other)
{
	const advfs_xtra_xt_t *xx;
	const advfs_mcell_t *mc;
	advfs_bmt_page_t pg;
	advfs_cell_ref_t to;
	uint32_t num, start;
	int rc;

	*other = false;
	if (cell_read(ck, at, &pg) != ADVFS_E_OK || (first && advfs_rec_find(
	    &pg.bsMCA[at->cell], ADVFS_BSR_XTNTS, sizeof(advfs_extent_rec_t),
	    NULL) == NULL))
		return true;
	if (!chain_next(&pg, at, first, &to))
		return false;
	if (to.cell >= ADVFS_BSPG_CELLS || cell_in(&to, f->map.cell,
	    f->map.ncell))
		return false;
	rc = cell_read(ck, &to, &pg);
	if (rc == ADVFS_E_CORRUPT)
		return false;		/* outside of the BMT */
	if (rc != ADVFS_E_OK || advfs_bmt_page_validate(&pg) != ADVFS_E_OK)
		return true;
	/* An interrupted repair can have freed it: it had the tag of another
	 * file, or was taken for a leak.  Then the length of the extent in
	 * front of it is not known. */
	if (free_cells(&pg) & (1U << to.cell))
		return page - f->map.npages > 1U;
	mc = &pg.bsMCA[to.cell];
	num = ADVFS_R32(mc->tag.num);
	if (num == 0 || num == f->tag.num)
		return true;
	/* The first mcell of another file is not the lost one */
	if (advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(advfs_extent_rec_t),
	    NULL) != NULL)
		return false;
	/* It has the tag of another file, but can have the missing pages, or
	 * nothing that makes sense */
	xx = advfs_rec_find(mc, ADVFS_BSR_XTRA_XTNTS,
	    offsetof(advfs_xtra_xt_t, bsXA) + sizeof(advfs_extent_t), NULL);
	if (xx == NULL)
		return true;
	start = ADVFS_R32(xx->bsXA[0].bfPage);
	if (start < f->map.npages || start >= page)
		return false;
	/* If that file has it in its map, it can have these pages by chance */
	*other = cell_claimed(ck, &to) ||
	    cell_needed(ck, num, &to) >= NEED_UNKNOWN;
	return !*other;
}

/* Of a mistake in an extent map.  When nothing tells which mcell is of which
 * file, all of them stay.  Otherwise the next run would find other ones. */
static enum sev
map_sev(const struct ck *ck)
{
	return ck->careful ? NOFIX : RISK;
}

/* Give the mcell at c this tag */
static int
cell_retag(struct ck *ck, const advfs_cell_ref_t *c, uint32_t num, uint32_t seq)
{
	advfs_bmt_page_t pg;
	int rc = cell_read(ck, c, &pg);

	if (rc != ADVFS_E_OK)
		return rc;
	pg.bsMCA[c->cell].tag.num = ADVFS_W32(num);
	pg.bsMCA[c->cell].tag.seq = ADVFS_W32(seq);
	return cell_write(ck, c, &pg);
}

/*
 * The extent map of a file leads to an mcell with the tag of another one.  If
 * that file does not need it, and it has pages that this one lacks, with blocks
 * that no other file has, then only the tag is wrong.  If the other file can
 * lack them as well, two things would have to be wrong there and here.  Then this
 * one has to be complete with it.  True if it was repaired; then f is the file
 * as it is now.  With *doubt the mcell can be a part of this file, but not for
 * sure.
 */
static bool
chain_retag(struct ck *ck, advfs_file_t *f, uint32_t seq, bool *doubt)
{
	const advfs_cell_ref_t *at;
	const struct volst *s;
	const advfs_run_t *r;
	const struct xtra *x;
	advfs_bmt_page_t pg;
	advfs_cell_ref_t to;
	advfs_file_t g;
	uint32_t num, i, b;
	enum need need;
	bool only, sure;
	int rc;

	*doubt = false;
	if (f->map.err != ADVFS_MAP_CHAIN || f->map.ncell == 0 ||
	    f->map.npages >= file_end(f))
		return false;
	at = &f->map.cell[f->map.ncell - 1U];
	/* What is behind an mcell of an older file is not of this one */
	if (cell_read(ck, at, &pg) != ADVFS_E_OK ||
	    pg.bsMCA[at->cell].tag.seq != f->mc.tag.seq ||
	    !chain_next(&pg, at, f->map.ncell == 1U, &to) ||
	    to.cell >= ADVFS_BSPG_CELLS || cell_claimed(ck, &to) ||
	    cell_in(&to, f->map.cell, f->map.ncell) ||
	    cell_read(ck, &to, &pg) != ADVFS_E_OK ||
	    advfs_bmt_page_validate(&pg) != ADVFS_E_OK ||
	    (free_cells(&pg) & (1U << to.cell)) != 0)
		return false;
	num = ADVFS_R32(pg.bsMCA[to.cell].tag.num);
	if (num == 0 || num == f->tag.num)
		return false;
	need = cell_needed(ck, num, &to);
	if (need == NEED_HAS || !chain_owners(ck))
		return false;

	/* Try it, before saying so */
	advfs_dom_save(ck->dom);
	rc = cell_retag(ck, &to, f->tag.num, seq);
	if (rc == ADVFS_E_OK)
		rc = advfs_file_open(ck->dom, f->tag.num, &g);
	advfs_dom_undo(ck->dom);
	if (rc != ADVFS_E_OK) {
		ck->nomem |= rc == ADVFS_E_NOMEM;
		return false;
	}
	sure = g.map.ncell > f->map.ncell && g.map.npages > f->map.npages &&
	    g.map.err != ADVFS_MAP_IO && g.map.err != ADVFS_MAP_ORDER &&
	    chain_blocks(ck, &g.map, f->map.npages);
	for (i = 0; sure && i < g.map.nrun; i++) {
		r = &g.map.run[i];
		s = vol_st(ck, r->vd);
		if (r->blk == ADVFS_XTNT_TERM || !cell_in(&r->cell, &to, 1))
			continue;
		for (b = r->blk; b - r->blk < r->cnt; b++)
			sure = sure && !bit_get(s->used, b) &&
			    !bit_get(s->maps, b);
	}
	/* One of its own mcells can have these pages, too */
	x = chain_find(ck, f, seq, g.map.cell, g.map.ncell, &only);
	if (x != NULL && (need != NEED_NOT || x->page < g.map.npages))
		sure = false;
	if (sure && (need == NEED_UNKNOWN || (need == NEED_MAYBE &&
	    (g.map.err != ADVFS_MAP_OK || g.map.npages != file_end(f))))) {
		*doubt = true;
		sure = false;
	}
	advfs_file_close(&g);
	if (!sure || !prob(ck, map_sev(ck), "tag %u: mcell %u.%u on volume %u "
	    "of its extent map has the tag %u, but no file with that needs it",
	    f->tag.num, to.page, to.cell, to.vd, num))
		return false;
	rc = cell_retag(ck, &to, f->tag.num, seq);
	if (rc == ADVFS_E_OK)
		rc = advfs_file_open(ck->dom, f->tag.num, &g);
	done(ck, rc, "writing the mcell");
	if (rc != ADVFS_E_OK)
		return false;
	ck->guess = f->tag.num;
	advfs_file_close(f);
	*f = g;
	return true;
}

/*
 * The extent map of a file ends with an error.  If that is because of a wrong
 * reference to the next mcell, the others are still there with their tag, and
 * they know which pages of the file they have.  An extent ends where the next
 * one starts, so if an mcell between them is lost, a link would give the file
 * blocks that it never had.  False if there are mcells that were not linked,
 * and this was reported; otherwise f is the file as it is now.
 *
 * A map can also end without an error although the reference is lost, if there
 * is a hole at that place.  But a crash while a file grows leaves mcells behind
 * that were never part of it.  Those are behind its size, which the module
 * writes in the same transaction as the reference.
 */
static bool
chain_repair(struct ck *ck, advfs_file_t *f, uint32_t seq)
{
	const advfs_cell_ref_t *at;
	const struct xtra *x;
	uint32_t have, pages = 0;
	bool only, good = false, sure, hole, moved, other, doubt;
	advfs_file_t g;
	int rc;

again:
	while (chain_retag(ck, f, seq, &doubt))
		;
	have = f->map.ncell;
	sure = false;
	if (f->map.err != ADVFS_MAP_OK && f->map.err != ADVFS_MAP_CHAIN &&
	    f->map.err != ADVFS_MAP_END && f->map.err != ADVFS_MAP_ORDER)
		return true;
	if (f->map.err == ADVFS_MAP_ORDER) {
		/* Only if it goes back to an mcell that it has already */
		if (have < 2U || !cell_in(&f->map.cell[have - 1U],
		    f->map.cell, have - 1U))
			return true;
		have--;
	}
	if (have == 0)
		return true;
	x = chain_find(ck, f, seq, f->map.cell, have, &only);
	if (x == NULL && doubt && !chain_left(ck, f, seq)) {
		/* Without it the rest of the file would be lost */
		(void)prob(ck, NOFIX, "tag %u: its extent map ends at page %u, "
		    "and the next mcell has the tag of another file, which can "
		    "need it", f->tag.num, f->map.npages);
		return false;
	}
	/* What is behind the end of a complete file is no part that it lost */
	if (x == NULL ||
	    (f->map.err == ADVFS_MAP_OK && file_end(f) <= x->page))
		return true;
	/* It never was a part of the file if the map has an end there */
	if (f->map.err == ADVFS_MAP_OK && f->map.nent > 0 &&
	    x->page == f->map.npages &&
	    !cell_missed(ck, f, &x->ref, &hole, &moved))
		return true;
	at = &f->map.cell[have - 1U];

	if (only && !chain_gap(ck, f, at, have == 1U, x->page, &other) &&
	    chain_owners(ck)) {
		/* Try it, before saying that it is the next one */
		advfs_dom_save(ck->dom);
		rc = chain_link(ck, at, have == 1U, &x->ref);
		if (rc == ADVFS_E_OK)
			rc = advfs_file_open(ck->dom, f->tag.num, &g);
		if (rc == ADVFS_E_OK) {
			good = g.map.err == ADVFS_MAP_OK;
			pages = g.map.npages;
			sure = pages > f->map.npages &&
			    g.map.err != ADVFS_MAP_IO &&
			    chain_blocks(ck, &g.map, f->map.npages) &&
			    !(other && chain_lost(ck, &g.map,
			    f->map.npages));
			advfs_file_close(&g);
		}
		advfs_dom_undo(ck->dom);
		if (rc == ADVFS_E_NOMEM)
			ck->nomem = true;
	}
	if (!sure) {
		(void)prob(ck, NOFIX, "tag %u: its extent map ends at page %u, "
		    "and what is between that and mcell %u.%u on volume %u, "
		    "with page %u, is not known", f->tag.num, f->map.npages,
		    x->ref.page, x->ref.cell, x->ref.vd, x->page);
		return false;
	}
	if (!prob(ck, map_sev(ck), "tag %u: its extent map ends at page %u, "
	    "but there are mcells with %s up to page %u", f->tag.num,
	    f->map.npages, good ? "the rest," : "more,", pages))
		return false;
	rc = chain_link(ck, at, have == 1U, &x->ref);
	if (rc == ADVFS_E_OK)
		rc = advfs_file_open(ck->dom, f->tag.num, &g);
	done(ck, rc, "linking the mcells");
	if (rc != ADVFS_E_OK)
		return false;
	ck->guess = f->tag.num;
	advfs_file_close(f);
	*f = g;
	/* The next reference can be wrong, too */
	goto again;
}

/* Whether a record is one that can be behind the extent map of a file */
static bool
known_rec(const advfs_mcell_rec_t *hdr)
{
	return hdr->type > ADVFS_BSR_NIL && hdr->type <= ADVFS_BSR_MAX &&
	    hdr->type != ADVFS_BSR_XTNTS && hdr->bCnt > sizeof(*hdr) &&
	    hdr->bCnt <= ADVFS_BSC_R_SZ - ATTR_OFF;
}

/* Whether this field of a record can be the microseconds of a time */
static bool
usec_ok(int32_t t)
{
	return ADVFS_R32((uint32_t)t) < 1000000U;
}

/* The same, but one of the first two entries can be damaged */
static bool
can_be_dir(struct ck *ck, const advfs_file_t *f)
{
	const uint32_t second = (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(1) + 8U;
	uint8_t page[ADVFS_PGSZ];
	advfs_dirent_t de;
	uint32_t vd, blk;

	if (!advfs_map_find(&f->map, 0, &vd, &blk) ||
	    advfs_dom_read(ck->dom, vd, blk, page) != ADVFS_E_OK)
		return false;
	return (advfs_dirent_decode(page, 0, &de) == 1 &&
	    strcmp(de.name, ".") == 0) ||
	    (advfs_dirent_decode(page, second, &de) == 1 &&
	    strcmp(de.name, "..") == 0);
}

/*
 * Whether what is behind a damaged header can be the attributes of a file.  All
 * of it has to make sense, and the type has to be what the contents say.
 */
static bool
attr_likely(struct ck *ck, const advfs_file_t *f, const advfs_fs_stat_t *st,
    const advfs_attr_t *a)
{
	const uint32_t type = a->mode & S_IFMT;
	const uint32_t ino = ADVFS_R32(st->advfs_st_ino.num);

	if (a->mode > 0177777U || !type_ok(a->mode) ||
	    (type == S_IFDIR ? !can_be_dir(ck, f) : looks_like_dir(ck, f)))
		return false;
	if (type != S_IFREG && type != S_IFDIR && type != S_IFLNK &&
	    (f->map.npages != 0 || a->size != 0))
		return false;
	/* Not every module stored the tag here */
	return a->size >= 0 && a->size / ADVFS_PGSZ < INT32_MAX &&
	    a->nlink <= UINT16_MAX && a->dir.num < ck->ntags &&
	    (ino == 0 || ino == f->tag.num) && usec_ok(st->advfs_st_uatime) &&
	    usec_ok(st->advfs_st_umtime) && usec_ok(st->advfs_st_uctime);
}

/* Whether a file or directory has the pages for a size, and no others */
static bool
size_fits(int64_t size, uint32_t pgs)
{
	return size >= 0 && (uint64_t)size <= (uint64_t)pgs * ADVFS_PGSZ &&
	    (uint64_t)size + ADVFS_PGSZ > (uint64_t)pgs * ADVFS_PGSZ;
}

/* Attributes for a file whose own ones make no sense */
static void
attr_new(struct ck *ck, const advfs_file_t *f, advfs_fs_stat_t *st)
{
	const bool dir = f->tag.num == ADVFS_TAG_ROOT || looks_like_dir(ck, f);
	const int64_t size = (int64_t)ADVFS_R64((uint64_t)st->advfs_st_size);

	/* The size is right if the file has the pages for it */
	if (dir || !size_fits(size, f->map.npages))
		st->advfs_st_size = (int64_t)ADVFS_W64(
		    (uint64_t)f->map.npages * ADVFS_PGSZ);
	st->advfs_st_mode = ADVFS_W32(f->tag.num == ADVFS_TAG_ROOT ?
	    S_IFDIR | 0755U : dir ? S_IFDIR | 0700U : S_IFREG | 0600U);
	st->advfs_st_uid = st->advfs_st_gid = 0;
	st->advfs_st_nlink = ADVFS_W32(dir ? 2U : 1U);
	memset(&st->advfs_st_ino, 0, sizeof(st->advfs_st_ino));
	memset(&st->dir_tag, 0, sizeof(st->dir_tag));
	st->advfs_st_rdev = st->advfs_st_flags = 0;
	st->advfs_st_atime = st->advfs_st_mtime = st->advfs_st_ctime = 0;
	st->advfs_st_uatime = st->advfs_st_umtime = st->advfs_st_uctime = 0;
	st->frag_id = st->frag_offset = 0;
}

/*
 * A file without attributes can be from before there were any, and then there
 * is nothing where they belong, or another record.  If there is something else,
 * its type or size is damaged, or the size of the extent map in front of it.
 * Without them a directory would be taken for a file.
 *
 * The damage can go on behind the header.  So the safe repairs only write one
 * if the contents agree with the pages of the file.  And no file gets the
 * rights of another user, or becomes a device, because of such a record.
 */
static void
check_attr_rec(struct ck *ck, advfs_file_t *f)
{
	static const uint8_t none[sizeof(advfs_mcell_rec_t) +
	    sizeof(advfs_fs_stat_t)];
	const char *how = "";
	advfs_mcell_rec_t map, hdr;
	advfs_fs_stat_t st;
	advfs_bmt_page_t pg;
	advfs_attr_t a;
	uint32_t type;
	uint8_t *p;
	bool whole, likely, sure;
	int rc;

	/* Without a map they can only be out of reach, see check_map_rec() */
	if (f->has_attr || f->map.err == ADVFS_MAP_NOREC)
		return;
	memcpy(&map, f->mc.bsMR0, sizeof(map));
	memcpy(&hdr, f->mc.bsMR0 + ATTR_OFF, sizeof(hdr));
	memcpy(&st, f->mc.bsMR0 + ATTR_OFF + sizeof(hdr), sizeof(st));
	if (map.type != ADVFS_BSR_XTNTS ||
	    memcmp(f->mc.bsMR0 + ATTR_OFF, none, sizeof(none)) == 0)
		return;

	memset(&a, 0, sizeof(a));
	advfs_attr_decode(&st, &a);
	type = a.mode & S_IFMT;
	whole = hdr.type == ADVFS_BMTR_FS_STAT && hdr.bCnt == sizeof(none);
	likely = attr_likely(ck, f, &st, &a);
	sure = likely && f->map.err == ADVFS_MAP_OK && a.nlink > 0 &&
	    (type == S_IFREG || looks_like_dir(ck, f)) &&
	    size_fits(a.size, f->map.npages) &&
	    (hdr.type == ADVFS_BMTR_FS_STAT || hdr.bCnt == sizeof(none));
	/* Another record, unless there is no doubt */
	if (known_rec(&hdr) && !sure)
		return;
	if (whole) {
		;		/* only the one in front of it is damaged */
	} else if (!likely) {
		how = ", and wrong contents: it becomes a file that only root "
		    "can use";
		attr_new(ck, f, &st);
	} else if (type == S_IFCHR || type == S_IFBLK) {
		how = ", and says that it is a device: it becomes an empty "
		    "file";
		attr_new(ck, f, &st);
	} else if (a.mode & (S_ISUID | S_ISGID)) {
		how = ", and set-id bits, which are taken away";
		sure = false;
		st.advfs_st_mode = ADVFS_W32(a.mode &
		    ~(uint32_t)(S_ISUID | S_ISGID));
	}
	if (ck->tag[f->tag.num].unsure && type == S_IFREG)
		st.advfs_st_mode = ADVFS_W32(ADVFS_R32(st.advfs_st_mode) &
		    (S_IFMT | 0700U));
	if (!prob(ck, sure ? SAFE : RISK, "tag %u: the record with its "
	    "attributes has a damaged header%s", f->tag.num, how)) {
		/* What it is, and what is in it, is not known */
		ck->tag[f->tag.num].broken = true;
		return;
	}
	rc = cell_read(ck, &f->cell, &pg);
	if (rc == ADVFS_E_OK) {
		p = pg.bsMCA[f->cell.cell].bsMR0;
		map.bCnt = sizeof(map) + sizeof(advfs_extent_rec_t);
		memcpy(p, &map, sizeof(map));
		hdr.type = ADVFS_BMTR_FS_STAT;
		hdr.bCnt = sizeof(none);
		hdr.version = 0;
		memcpy(p + ATTR_OFF, &hdr, sizeof(hdr));
		memcpy(p + ATTR_OFF + sizeof(hdr), &st, sizeof(st));
		rc = cell_write(ck, &f->cell, &pg);
	}
	if (rc == ADVFS_E_OK) {
		f->mc = pg.bsMCA[f->cell.cell];
		advfs_attr_decode(&st, &f->attr);
		f->has_attr = true;
		ck->tag[f->tag.num].fresh = true;
	}
	done(ck, rc, "writing the attributes");
}

static void
check_attr(struct ck *ck, advfs_file_t *f, struct tagst *t)
{
	uint32_t num = f->tag.num, i, mode = f->attr.mode, guess;
	bool changed = false, wrong = false;
	int64_t want;

	if (!f->has_attr) {
		/* Volumes from before there were attributes */
		t->state = num == ADVFS_TAG_ROOT || looks_like_dir(ck, f) ?
		    T_DIR : T_FILE;
		if (t->state == T_FILE)
			ck->res->nfiles++;
		else
			ck->res->ndirs++;
		return;
	}
	if (num == ADVFS_TAG_ROOT ? (f->attr.mode & S_IFMT) != S_IFDIR :
	    !type_ok(f->attr.mode)) {
		bool dir = num == ADVFS_TAG_ROOT || looks_like_dir(ck, f);

		/* Go on with what it is most likely.  No links do not tell
		 * that it was deleted then. */
		wrong = true;
		f->attr.mode = dir ? S_IFDIR | 0755U : S_IFREG | 0600U;
		if (prob(ck, RISK, "tag %u: wrong file type in mode %o", num,
		    mode)) {
			mode = f->attr.mode;
			if (f->attr.nlink == 0)
				f->attr.nlink = 1;
			changed = true;
		} else {
			t->guess = true;
		}
	}
	t->state = (f->attr.mode & S_IFMT) == S_IFDIR ? T_DIR : T_FILE;

	want = (int64_t)f->map.npages * ADVFS_PGSZ;
	if (t->state == T_DIR) {
		ck->res->ndirs++;
		if (f->attr.size > want)
			ck->dir_gaps = t->gap = true;
		/* While the map lacks a part the size tells that it does */
		if (f->attr.size != want && f->map.err == ADVFS_MAP_OK &&
		    !t->broken && prob(ck, SAFE, "directory %u: size is %lld "
		    "instead of %lld", num, (long long)f->attr.size,
		    (long long)want)) {
			f->attr.size = want;
			changed = true;
		}
	} else if ((f->attr.mode & S_IFMT) == S_IFREG) {
		ck->res->nfiles++;
		if (f->attr.size < 0 &&
		    prob(ck, RISK, "tag %u: size is negative", num)) {
			f->attr.size = want;
			changed = true;
		}
	} else {
		ck->res->nother++;
	}
	if (changed) {
		/* A guess that nobody allowed stays out of the volume */
		guess = f->attr.mode;
		f->attr.mode = mode;
		done(ck, attr_store(ck, f), "writing the attributes");
		f->attr.mode = guess;
	}

	/* An empty file still has its owner, mode, times and attributes, but
	 * with a wrong type there is no trusting those */
	t->junk = wrong && f->map.nblks == 0 &&
	    (f->attr.mode & S_IFMT) == S_IFREG && f->attr.size == 0;
	for (i = 0; i < f->map.nrun && t->state == T_FILE; i++)
		if (f->map.run[i].blk != ADVFS_XTNT_TERM)
			t->junk = false;
	t->deleted = !wrong && advfs_attr_deleted(&f->attr);
}

/* A symlink without its target is worth nothing */
static bool
symlink_ok(const advfs_file_t *f)
{
	uint32_t vd, blk;

	return !f->has_attr || (f->attr.mode & S_IFMT) != S_IFLNK ||
	    (f->attr.size > 0 && f->attr.size < ADVFS_PGSZ &&
	    advfs_map_find(&f->map, 0, &vd, &blk));
}

/* End a chain of mcells behind c */
static int
chain_cut(struct ck *ck, const advfs_cell_ref_t *c)
{
	advfs_bmt_page_t pg;
	int rc;

	rc = cell_read(ck, c, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	pg.bsMCA[c->cell].nextVdIndex = 0;
	memset(&pg.bsMCA[c->cell].nextMCId, 0,
	    sizeof(pg.bsMCA[c->cell].nextMCId));
	return cell_write(ck, c, &pg);
}

/* Mark an entry of a property list as deleted */
static int
prop_delete(struct ck *ck, const advfs_props_t *p, const advfs_prop_t *e)
{
	const advfs_cell_ref_t *c = &p->cell[e->cell];
	advfs_bmt_page_t pg;
	advfs_mcell_rec_t hdr;
	uint32_t len;
	uint64_t flags;
	uint8_t *rec;
	int rc;

	rc = cell_read(ck, c, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	rec = pg.bsMCA[c->cell].bsMR0 + e->off;
	memcpy(&hdr, rec, sizeof(hdr));
	if (hdr.bCnt >= sizeof(hdr) + sizeof(advfs_pl_head_t)) {
		memcpy(&flags, rec + sizeof(hdr), sizeof(flags));
		flags |= ADVFS_W64(ADVFS_PL_DELETED);
		memcpy(rec + sizeof(hdr), &flags, sizeof(flags));
	} else {
		/* No room for the flag: move up what is behind the record,
		 * which can be the extents and attributes of the file */
		len = (hdr.bCnt + 3U) & ~3U;
		if (hdr.bCnt < sizeof(hdr) || len > ADVFS_BSC_R_SZ - e->off)
			return ADVFS_E_CORRUPT;
		memmove(rec, rec + len, ADVFS_BSC_R_SZ - e->off - len);
		rec = pg.bsMCA[c->cell].bsMR0 + ADVFS_BSC_R_SZ - len;
		memset(rec, 0, len);
		hdr.type = ADVFS_BSR_NIL;
		hdr.bCnt = sizeof(hdr);
		memcpy(rec, &hdr, sizeof(hdr));
	}
	return cell_write(ck, c, &pg);
}

/* Extended attributes and ACLs.  Their mcells belong to the file. */
static void
check_props(struct ck *ck, uint32_t num, advfs_props_t *p)
{
	uint32_t i, n, nfix = 0;
	int pass, rc;

	for (n = 1; n < p->ncell; n++) {
		if (cell_claimed(ck, &p->cell[n])) {
			p->why = "continues in an mcell that is in use";
			break;
		}
		cell_claim(ck, &p->cell[n], true);
	}
	if (p->io) {
		io_error(ck, p->cell[n - 1U].vd, "extended attributes of tag",
		    num);
		ck->incomplete = true;
		return;		/* an entry can go on in what was not read */
	}
	if (p->why != NULL) {
		if (prob(ck, RISK, "tag %u: the list of extended attributes "
		    "%s", num, p->why))
			done(ck, chain_cut(ck, &p->cell[n - 1U]),
			    "writing the mcell");
		else
			ck->incomplete = true;
		return;		/* the next round looks at what is left */
	}
	/*
	 * First those too short for the deleted flag.  Their removal moves the
	 * records behind them, so go from the end, and leave the others to the
	 * next round: they can be complete then.
	 */
	for (pass = 0; pass < 2 && nfix == 0; pass++) {
		for (i = p->nprop; i-- > 0;) {
			if (p->prop[i].bad == NULL ||
			    p->prop[i].tiny != (pass == 0))
				continue;
			if (!prob(ck, RISK, "tag %u: an extended attribute %s",
			    num, p->prop[i].bad))
				continue;
			rc = prop_delete(ck, p, &p->prop[i]);
			done(ck, rc, "removing the attribute");
			/* Also after an error: it can work the next time */
			nfix++;
		}
	}
}

/* Give mcells the sequence number of the tag */
static int
cells_set_seq(struct ck *ck, const advfs_cell_ref_t *cell, uint32_t ncell,
    uint32_t seq)
{
	advfs_bmt_page_t pg;
	uint32_t i;
	int rc;

	for (i = 0; i < ncell; i++) {
		rc = cell_read(ck, &cell[i], &pg);
		if (rc != ADVFS_E_OK)
			return rc;
		pg.bsMCA[cell[i].cell].tag.seq = ADVFS_W32(seq);
		rc = cell_write(ck, &cell[i], &pg);
		if (rc != ADVFS_E_OK)
			return rc;
	}
	return ADVFS_E_OK;
}

/*
 * The sequence number of the mcells that go on with the extent map.  The
 * kernel does not free them with a wrong one.
 */
static void
check_map_seq(struct ck *ck, const advfs_file_t *f, uint32_t seq)
{
	advfs_bmt_page_t pg;
	uint32_t i, have;

	for (i = 1; i < f->map.ncell; i++) {
		if (cell_read(ck, &f->map.cell[i], &pg) != ADVFS_E_OK)
			return;		/* reported with the map */
		have = ADVFS_R32(pg.bsMCA[f->map.cell[i].cell].tag.seq);
		if (have == seq)
			continue;
		if (prob(ck, RISK, "tag %u: sequence %x, but %x in an mcell "
		    "of its extent map", f->tag.num, seq, have))
			done(ck, cells_set_seq(ck, &f->map.cell[1],
			    f->map.ncell - 1U, seq), "writing the mcells");
		return;
	}
}

/*
 * The extents in an mcell, and the mcell that goes on with them.  raw: its
 * header is damaged, but this looks like extents.
 */
static uint32_t
cell_extents(const advfs_mcell_t *mc, const advfs_extent_t **x,
    advfs_cell_ref_t *next, bool *raw)
{
	const advfs_extent_rec_t *xr, *xr0;
	const advfs_xtra_xt_t *xx = NULL, *xx0 = NULL;
	advfs_mcell_rec_t hdr;
	uint32_t n, len = 0, len0;

	*raw = false;
	/* One kind of extents can have the header of the other one.  If it has
	 * not, a wrong blksPerPage is no reason to leave out a file. */
	xr = xr0 = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (xr != NULL && ADVFS_R32(xr->blksPerPage) != ADVFS_PGSZ_IN_BLKS)
		xr = NULL;
	if (xr0 == NULL)
		xx = xx0 = advfs_rec_find(mc, ADVFS_BSR_XTRA_XTNTS,
		    offsetof(advfs_xtra_xt_t, bsXA), &len);
	len0 = len;
	if (xx != NULL && ADVFS_R16(xx->blksPerPage) != ADVFS_PGSZ_IN_BLKS)
		xx = NULL;
	if (xr == NULL && xx == NULL) {
		*raw = true;
		memcpy(&hdr, mc->bsMR0, sizeof(hdr));
		xr = (const void *)(mc->bsMR0 + sizeof(hdr));
		xx = (const void *)(mc->bsMR0 + sizeof(hdr));
		len = sizeof(*xx);
		if (ADVFS_R32(xr->blksPerPage) != ADVFS_PGSZ_IN_BLKS)
			xr = NULL;
		if (ADVFS_R16(xx->blksPerPage) != ADVFS_PGSZ_IN_BLKS ||
		    (known_rec(&hdr) && hdr.type != ADVFS_BSR_XTRA_XTNTS))
			xx = NULL;
		if (xr == NULL && xx == NULL) {
			*raw = false;
			xr = xr0;
			xx = xx0;
			len = len0;
		}
	}
	memset(next, 0, sizeof(*next));
	if (xr != NULL) {
		*x = xr->firstXtnt.bsXA;
		n = ADVFS_R16(xr->firstXtnt.xCnt);
		next->vd = ADVFS_R32(xr->chainVdIndex);
		next->page = xr->chainMCId.page;
		next->cell = xr->chainMCId.cell;
		return n < ADVFS_BMT_XTNTS ? n : ADVFS_BMT_XTNTS;
	}
	if (xx == NULL)
		return 0;
	*x = xx->bsXA;
	n = ADVFS_R16(xx->xCnt);
	len = (len - (uint32_t)offsetof(advfs_xtra_xt_t, bsXA)) /
	    (uint32_t)sizeof(advfs_extent_t);
	next->vd = ADVFS_R16(mc->nextVdIndex);
	next->page = mc->nextMCId.page;
	next->cell = mc->nextMCId.cell;
	return n < len ? n : len;
}

static bool
raw_add(struct ck *ck, const advfs_cell_ref_t *c, uint32_t blk, uint32_t cnt)
{
	struct raw *r;
	uint32_t want;

	if (ck->nraw == MAX_RAW)
		return false;
	if (ck->nraw == ck->raw_alloc) {
		want = ck->raw_alloc * 2U + 64U;
		r = realloc(ck->raw, want * sizeof(*r));
		if (r == NULL) {
			ck->nomem = true;
			return false;
		}
		ck->raw = r;
		ck->raw_alloc = want;
	}
	r = &ck->raw[ck->nraw++];
	r->ref = *c;
	r->blk = blk;
	r->cnt = cnt;
	return true;
}

/* The blocks of extent i of the n in an mcell.  False if it has none.  Not
 * sure: nothing tells its end, or only the mcell of another file than tag. */
static bool
cell_run_end(struct ck *ck, const struct volst *s, const advfs_extent_t *x,
    uint32_t i, uint32_t n, const advfs_cell_ref_t *next,
    const advfs_tag_t *tag, uint32_t *blk, uint32_t *cnt, bool *sure)
{
	const uint32_t page = ADVFS_R32(x[i].bfPage);
	const advfs_extent_t *y;
	advfs_cell_ref_t last;
	advfs_bmt_page_t pg;
	uint32_t end = page;
	bool raw, other = false;

	*blk = ADVFS_R32(x[i].vdBlk);
	if (*blk == ADVFS_XTNT_TERM || *blk == ADVFS_PERM_HOLE_START ||
	    *blk >= s->pgs)
		return false;
	if (i + 1U < n)
		end = ADVFS_R32(x[i + 1U].bfPage);
	else if (next->vd != 0 && next->cell < ADVFS_BSPG_CELLS &&
	    cell_read(ck, next, &pg) == ADVFS_E_OK &&
	    cell_extents(&pg.bsMCA[next->cell], &y, &last, &raw) > 0) {
		end = ADVFS_R32(y[0].bfPage);
		other = tag != NULL && memcmp(&pg.bsMCA[next->cell].tag, tag,
		    sizeof(*tag)) != 0;
	}
	*sure = end > page && !other;
	*cnt = end > page && !other ? end - page : 1U;
	if (*cnt > s->pgs - *blk)
		*cnt = s->pgs - *blk;
	return true;
}

static bool
cell_run(struct ck *ck, const struct volst *s, const advfs_extent_t *x,
    uint32_t i, uint32_t n, const advfs_cell_ref_t *next, uint32_t *blk,
    uint32_t *cnt)
{
	bool sure;

	return cell_run_end(ck, s, x, i, n, next, NULL, blk, cnt, &sure);
}

/* Note the blocks of an mcell.  False if there is no end of them: mcells with
 * random numbers can have the same blocks again and again. */
static bool
cell_owns(struct ck *ck, struct volst *s, const advfs_mcell_t *mc,
    const advfs_cell_ref_t *c)
{
	const advfs_extent_t *x;
	advfs_cell_ref_t next;
	uint32_t i, b, n, blk, cnt;
	bool raw;

	n = cell_extents(mc, &x, &next, &raw);
	/* Old modules did not store the volume */
	if (next.vd == 0 && (next.page != 0 || next.cell != 0))
		next.vd = c->vd;
	for (i = 0; i < n; i++) {
		if (!cell_run(ck, s, x, i, n, &next, &blk, &cnt))
			continue;
		s->nown += cnt;
		if (s->nown > 4ULL * s->pgs)
			return false;
		if (raw && !raw_add(ck, c, blk, cnt))
			return false;
		for (b = 0; !raw && b < cnt; b++) {
			if (bit_get(s->own, blk + b))
				bit_set(s->twice, blk + b);
			bit_set(s->own, blk + b);
		}
	}
	return true;
}

/* Whether some block of a volume is allocated, but no mcell has it */
static bool
has_leaks(const struct ck *ck, const struct volst *s, uint8_t *map)
{
	uint32_t i, b;

	memcpy(map, s->own, s->pgs / 8U + 1U);
	for (i = 0; i < ck->nraw; i++) {
		if (ck->raw[i].ref.vd != s->vd)
			continue;
		for (b = 0; b < ck->raw[i].cnt; b++)
			bit_set(map, ck->raw[i].blk + b);
	}
	for (b = s->pad; b < s->pgs; b++) {
		if (bit_get(s->sbm, b) && !bit_get(map, b) &&
		    !bit_get(s->rsv, b) &&
		    (b < s->pad_from || b >= s->pad_to))
			return true;
	}
	return false;
}

/*
 * Find out which blocks the mcells have, all of them: also those of files that
 * have no name or no tag, or a damaged header.  False if that is not possible.
 */
static bool
map_owners(struct ck *ck)
{
	advfs_bmt_page_t pg;
	advfs_cell_ref_t c;
	struct volst *s;
	uint8_t *map;
	uint32_t i;

	if (ck->own != OWN_NOT_YET)
		return ck->own == OWN_KNOWN;
	ck->own = OWN_UNKNOWN;
	for (i = 0; i < ck->dom->nvol; i++) {
		s = &ck->vol[i];
		s->own = calloc(1, s->pgs / 8U + 1U);
		s->twice = calloc(1, s->pgs / 8U + 1U);
		if (s->own == NULL || s->twice == NULL) {
			ck->nomem = true;
			return false;
		}
		c.vd = s->vd;
		for (c.page = 0; c.page < s->bmt_pages; c.page++) {
			if (advfs_rsv_read(ck->dom, c.vd, ADVFS_RSV_BMT,
			    c.page, &pg) != ADVFS_E_OK ||
			    advfs_bmt_page_validate(&pg) != ADVFS_E_OK)
				return false;
			for (c.cell = 0; c.cell < ADVFS_BSPG_CELLS; c.cell++) {
				if ((pg.bsMCA[c.cell].tag.num != 0 ||
				    has_attrs(&pg.bsMCA[c.cell])) &&
				    !cell_owns(ck, s, &pg.bsMCA[c.cell], &c))
					return false;
			}
		}
	}
	for (i = 0; i < ck->dom->nvol; i++) {
		s = &ck->vol[i];
		map = malloc(s->pgs / 8U + 1U);
		if (map == NULL) {
			ck->nomem = true;
			return false;
		}
		s->leaks = s->sbm == NULL || has_leaks(ck, s, map);
		free(map);
	}
	ck->own = OWN_KNOWN;
	return true;
}

/* Whether some block of the domain is in use without an owner.  It can be one
 * of any file: the mcells of a file, and its blocks, can be on several volumes.
 * Needs map_owners(). */
static bool
any_leaks(const struct ck *ck)
{
	uint32_t i;

	for (i = 0; i < ck->dom->nvol; i++) {
		if (ck->vol[i].leaks)
			return true;
	}
	return false;
}

/* Whether another mcell has a block of those in the ones behind c, which are
 * not damaged, or the volume itself uses it */
static bool
chain_shared(struct ck *ck, const advfs_cell_ref_t *c)
{
	const advfs_extent_t *x;
	const struct volst *s;
	advfs_cell_ref_t at = *c, next;
	advfs_bmt_page_t pg;
	uint32_t i, k, b, n, blk, cnt, tag = 0;
	uint64_t left = 0;
	bool raw;

	/* A damaged chain can go around in a circle.  No file has more blocks
	 * than there are. */
	for (i = 0; i < ck->dom->nvol; i++)
		left += ck->vol[i].pgs;
	for (k = 0; k < ADVFS_MAX_CHAIN; k++, at = next) {
		s = vol_st(ck, at.vd);
		if (s == NULL || at.cell >= ADVFS_BSPG_CELLS ||
		    cell_read(ck, &at, &pg) != ADVFS_E_OK)
			return false;
		/* The map ends in front of an mcell of another file */
		if (k == 0)
			tag = pg.bsMCA[at.cell].tag.num;
		if (pg.bsMCA[at.cell].tag.num != tag)
			return false;
		n = cell_extents(&pg.bsMCA[at.cell], &x, &next, &raw);
		if (next.vd == 0 && (next.page != 0 || next.cell != 0))
			next.vd = at.vd;
		for (i = 0; i < n && !raw; i++) {
			if (!cell_run(ck, s, x, i, n, &next, &blk, &cnt))
				continue;
			if (cnt > left)
				return false;
			left -= cnt;
			for (b = blk; b - blk < cnt; b++) {
				if (bit_get(s->twice, b) || bit_get(s->rsv, b))
					return true;
			}
		}
		if (next.vd == 0)
			return false;
	}
	return false;
}

/*
 * Whether another mcell has a block of those in c, which has a damaged header,
 * or the volume itself uses it.  *same: the other one has a damaged header as
 * well, so either of them can be right.  *behind: these blocks are only on the
 * volume if it is larger than one of its sizes says.
 */
static bool
map_shared(struct ck *ck, const advfs_cell_ref_t *c, bool *same, bool *behind)
{
	const struct volst *s = vol_st(ck, c->vd);
	const struct raw *r, *o;
	const uint32_t least = advfs_dom_vol(ck->dom, c->vd)->least;
	uint32_t i, k, b, first = UINT32_MAX;

	*same = *behind = false;
	for (i = 0; i < ck->nraw; i++) {
		r = &ck->raw[i];
		if (!cell_in(&r->ref, c, 1))
			continue;
		for (b = r->blk; b - r->blk < r->cnt; b++) {
			if (!bit_get(s->own, b) && !bit_get(s->rsv, b))
				continue;
			*behind = least != 0 && b >= least;
			if (!*behind) {
				*same = false;
				return true;
			}
			if (b < first)
				first = b;
			break;
		}
		for (k = 0; k < ck->nraw && !*same; k++) {
			o = &ck->raw[k];
			*same = !cell_in(&o->ref, c, 1) && o->ref.vd == c->vd &&
			    o->blk < r->blk + r->cnt &&
			    r->blk < o->blk + o->cnt;
		}
	}
	i = (uint32_t)(s - ck->vol);
	*behind = first != UINT32_MAX;
	if (*behind && i < ADVFS_MAX_VDI && first < ck->stake[i])
		ck->stake[i] = first;
	return *same || *behind;
}

/*
 * Whether a map that ends in the first mcell is the right one beyond doubt.  It
 * has the pages for the size, and all its blocks are in use.  If they were not
 * those of the file, its own ones would be in use as well, without an owner.
 */
static bool
map_sure(struct ck *ck, const advfs_file_t *f, const advfs_extent_rec_t *xr,
    int64_t size)
{
	const struct volst *s = vol_st(ck, f->cell.vd);
	const advfs_extent_t *x = xr->firstXtnt.bsXA;
	const uint32_t cnt = ADVFS_R16(xr->firstXtnt.xCnt);
	const uint32_t blk = ADVFS_R32(x[0].vdBlk), pgs = ADVFS_R32(x[1].bfPage);
	uint32_t b;

	if (s == NULL || s->sbm == NULL || any_leaks(ck) ||
	    ADVFS_R32(xr->chainVdIndex) != 0 || ADVFS_R32(x[0].bfPage) != 0)
		return false;
	if (cnt == 1)
		return blk == ADVFS_XTNT_TERM && size == 0;
	if (cnt != 2 || ADVFS_R32(x[1].vdBlk) != ADVFS_XTNT_TERM ||
	    pgs == 0 || !size_fits(size, pgs) || blk >= s->pgs ||
	    pgs > s->pgs - blk)
		return false;
	for (b = 0; b < pgs; b++)
		if (!bit_get(s->sbm, blk + b))
			return false;
	return true;
}

/* Write the header of the extent map, and read the file again */
static int
map_rec_write(struct ck *ck, const advfs_file_t *f, advfs_file_t *g)
{
	advfs_mcell_rec_t map;
	advfs_bmt_page_t pg;
	int rc;

	rc = cell_read(ck, &f->cell, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	memset(&map, 0, sizeof(map));
	map.type = ADVFS_BSR_XTNTS;
	map.bCnt = sizeof(map) + sizeof(advfs_extent_rec_t);
	memcpy(pg.bsMCA[f->cell.cell].bsMR0, &map, sizeof(map));
	rc = cell_write(ck, &f->cell, &pg);
	return rc != ADVFS_E_OK ? rc : advfs_file_open(ck->dom, f->tag.num, g);
}

/* Whether the type of a file agrees with what it has */
static bool
type_fits(struct ck *ck, const advfs_file_t *f)
{
	const uint32_t type = f->attr.mode & S_IFMT;

	if (!f->has_attr || !type_ok(f->attr.mode) ||
	    f->map.err != ADVFS_MAP_OK ||
	    (type == S_IFDIR) != looks_like_dir(ck, f))
		return false;
	return f->map.npages == 0 || type == S_IFREG || type == S_IFDIR ||
	    type == S_IFLNK;
}

/*
 * Whether other mcells of this file have more of its map, with blocks.  One that
 * has none can be left behind.
 */
static bool
map_goes_on(struct ck *ck, uint32_t num, uint32_t seq)
{
	const advfs_extent_t *x;
	advfs_cell_ref_t next;
	advfs_bmt_page_t pg;
	uint32_t i, k, n;
	bool raw;

	for (i = 0; i < ck->nxtra; i++) {
		if (ck->xtra[i].num != num || ck->xtra[i].seq != seq ||
		    cell_read(ck, &ck->xtra[i].ref, &pg) != ADVFS_E_OK)
			continue;
		n = cell_extents(&pg.bsMCA[ck->xtra[i].ref.cell], &x, &next,
		    &raw);
		for (k = 0; k < n; k++) {
			if (ADVFS_R32(x[k].vdBlk) < ADVFS_PERM_HOLE_START)
				return true;
		}
	}
	return false;
}

/* Whether a file has mcells with more extents than its first one leads to */
static bool
has_more(const struct ck *ck, uint32_t num, uint32_t seq)
{
	uint32_t i;

	for (i = 0; i < ck->nxtra; i++) {
		if (ck->xtra[i].num == num && ck->xtra[i].seq == seq)
			return true;
	}
	return false;
}

/* Whether the record with the extent map of a file is there, and only the number
 * of its extents is impossible.  If the first one is not for page 0, it is not
 * only the number. */
static bool
map_bad_count(const advfs_file_t *f, uint32_t *n)
{
	const advfs_extent_rec_t *xr;

	xr = advfs_rec_find(&f->mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (xr == NULL || ADVFS_R32(xr->blksPerPage) != ADVFS_PGSZ_IN_BLKS ||
	    ADVFS_R32(xr->firstXtnt.bsXA[0].bfPage) != 0)
		return false;
	*n = ADVFS_R16(xr->firstXtnt.xCnt);
	return *n > ADVFS_BMT_XTNTS;
}

/* Whether all blocks of the first mcell of a file are in use, and nothing else
 * has them.  *any: there are some. */
static bool
cell_alone(struct ck *ck, const advfs_cell_ref_t *c, const advfs_mcell_t *mc,
    bool *any)
{
	const struct volst *s = vol_st(ck, c->vd);
	const advfs_extent_t *x;
	advfs_cell_ref_t next;
	uint32_t i, b, k, n, blk, cnt;
	bool raw;

	*any = false;
	if (s->sbm == NULL)
		return false;
	n = cell_extents(mc, &x, &next, &raw);
	/* Its extents are damaged as well */
	if (raw)
		return false;
	if (next.vd == 0 && (next.page != 0 || next.cell != 0))
		next.vd = c->vd;
	for (i = 0; i < n; i++) {
		if (!cell_run(ck, s, x, i, n, &next, &blk, &cnt))
			continue;
		*any = true;
		for (b = blk; b - blk < cnt; b++) {
			if (bit_get(s->twice, b) || bit_get(s->rsv, b) ||
			    !bit_get(s->sbm, b))
				return false;
		}
		for (k = 0; k < ck->nraw; k++) {
			if (!cell_in(&ck->raw[k].ref, c, 1) &&
			    ck->raw[k].ref.vd == c->vd &&
			    ck->raw[k].blk < blk + cnt &&
			    blk < ck->raw[k].blk + ck->raw[k].cnt)
				return false;
		}
	}
	return true;
}

/*
 * How many extents the first mcell of a file has if the number is damaged, or 0
 * if that is not sure.  The last extent of a map has no blocks, and if no other
 * mcell goes on, it is here: behind the blocks of the first one, or the first
 * one itself.  With other mcells the second one can be an old one, unless it has
 * blocks: those of old ones are free by now, or belong to something else.  Or
 * they have leaked.  But then the other mcells begin at page 0, or the blocks
 * that the first one has behind the page of the old one are in use as well.
 */
static uint32_t
map_count(struct ck *ck, const advfs_file_t *f)
{
	const advfs_extent_rec_t *xr;
	const advfs_extent_t *x;
	const struct volst *s = vol_st(ck, f->cell.vd);
	advfs_cell_ref_t next;
	uint32_t blk, cnt, b;
	bool any, more, sure;

	xr = advfs_rec_find(&f->mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	if (xr == NULL || s == NULL)
		return 0;
	x = xr->firstXtnt.bsXA;
	more = xr->chainVdIndex != 0 || xr->chainMCId.page != 0 ||
	    xr->chainMCId.cell != 0;
	/* If there are others that it does not lead to, more is wrong */
	if (!more && has_more(ck, f->tag.num, ADVFS_R32(f->mc.tag.seq)))
		return 0;
	if (ADVFS_R32(x[0].vdBlk) == ADVFS_XTNT_TERM)
		return more ? 0 : 1;
	if (ADVFS_R32(x[0].vdBlk) >= ADVFS_PERM_HOLE_START ||
	    ADVFS_R32(x[1].bfPage) == 0 ||
	    (more ? ADVFS_R32(x[1].vdBlk) >= ADVFS_PERM_HOLE_START :
	    ADVFS_R32(x[1].vdBlk) != ADVFS_XTNT_TERM) ||
	    !map_owners(ck) || !cell_alone(ck, &f->cell, &f->mc, &any) || !any)
		return 0;
	if (!more)
		return 2;
	next.vd = ADVFS_R32(xr->chainVdIndex);
	next.page = xr->chainMCId.page;
	next.cell = xr->chainMCId.cell;
	if (next.vd == 0)
		next.vd = f->cell.vd;
	if (!cell_run_end(ck, s, x, 1, 2, &next, &f->mc.tag, &blk, &cnt,
	    &sure) || !sure)
		return 0;
	b = ADVFS_R32(x[0].vdBlk) + ADVFS_R32(x[1].bfPage);
	if (b < s->pgs && bit_get(s->sbm, b) && !bit_get(s->own, b) &&
	    !bit_get(s->rsv, b))
		return 0;
	return 2;
}

/* Store how many extents the first mcell of a file has */
static int
map_count_write(struct ck *ck, const advfs_file_t *f, uint32_t cnt)
{
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	int rc;

	rc = cell_read(ck, &f->cell, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	xr = advfs_rec_find(&pg.bsMCA[f->cell.cell], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	if (xr == NULL)
		return ADVFS_E_CORRUPT;
	xr->firstXtnt.xCnt = ADVFS_W16((uint16_t)cnt);
	return cell_write(ck, &f->cell, &pg);
}

/* Whether the first extent in the mcells behind the first one of the file num,
 * at c, is not the one of page 0.  A map always begins there, with a hole if
 * need be.  If the reference is wrong, the mcells with its tag tell it. */
static bool
chain_late(struct ck *ck, uint32_t num, const advfs_cell_ref_t *c)
{
	const advfs_extent_t *x;
	advfs_cell_ref_t at = *c, next;
	advfs_bmt_page_t pg;
	uint32_t k, n, seq = 0;
	bool raw, late = false;

	for (k = 0; k < ADVFS_MAX_CHAIN; k++, at = next) {
		if (vol_st(ck, at.vd) == NULL || at.cell >= ADVFS_BSPG_CELLS ||
		    cell_read(ck, &at, &pg) != ADVFS_E_OK)
			break;
		if (k == 0)
			seq = ADVFS_R32(pg.bsMCA[at.cell].tag.seq);
		n = cell_extents(&pg.bsMCA[at.cell], &x, &next, &raw);
		if (n > 0 && x[0].bfPage == 0)
			return false;
		if (ADVFS_R32(pg.bsMCA[at.cell].tag.num) != num)
			break;
		if (n > 0)
			return true;
		if (next.vd == 0 && (next.page != 0 || next.cell != 0))
			next.vd = at.vd;
	}
	for (k = 0; k < ck->nxtra; k++) {
		if (ck->xtra[k].num != num || ck->xtra[k].seq != seq)
			continue;
		if (ck->xtra[k].page == 0)
			return false;
		late = true;
	}
	return late;
}

/*
 * A damaged header of the extent map, with a map behind it.  Without it all
 * blocks of the file would be lost.  But if they are those of another file as
 * well, the map is wrong, and that file can be one that nothing leads to by
 * now.  Returns true if it was reported, but not repaired.
 */
static bool
check_map_rec(struct ck *ck, advfs_file_t *f)
{
	const uint32_t num = f->tag.num;
	advfs_mcell_rec_t map;
	advfs_extent_rec_t xr;
	advfs_file_t g;
	bool sure = false, same, behind, unsure;
	uint32_t n;
	int rc;

	if (f->map.err != ADVFS_MAP_NOREC)
		return false;
	memcpy(&map, f->mc.bsMR0, sizeof(map));
	memcpy(&xr, f->mc.bsMR0 + sizeof(map), sizeof(xr));
	n = ADVFS_R16(xr.firstXtnt.xCnt);
	if ((map.type == ADVFS_BSR_XTNTS &&
	    map.bCnt == sizeof(map) + sizeof(xr)) ||
	    ADVFS_R32(xr.blksPerPage) != ADVFS_PGSZ_IN_BLKS ||
	    n > ADVFS_BMT_XTNTS)
		return false;
	/* With several volumes the first mcell can be without extents */
	if (n == 0 && xr.chainMCId.page == 0 && xr.chainMCId.cell == 0)
		return false;
	if (!map_owners(ck)) {
		(void)prob(ck, NOFIX, "tag %u: the record with its extent map "
		    "has a damaged header, and it is not known whether other "
		    "files have its blocks", num);
		return true;
	}
	if (map_shared(ck, &f->cell, &same, &behind)) {
		if (behind) {
			(void)prob(ck, NOFIX, "tag %u: the record with its "
			    "extent map has a damaged header, and something "
			    "else has some of its blocks, but these can be "
			    "behind the end of the volume", num);
			ck->maybe_behind = true;
			return true;
		}
		if (!same)
			return false;
		(void)prob(ck, NOFIX, "tag %u: the record with its extent map "
		    "has a damaged header, and so has another one with the "
		    "same blocks", num);
		return true;
	}
	/* The rest can be most of the file, and good.  But a copy of the block
	 * would show the other file to the owner of this one. */
	if (chain_shared(ck, &f->cell)) {
		(void)prob(ck, NOFIX, "tag %u: the record with its extent map "
		    "has a damaged header, and something else has some of its "
		    "blocks", num);
		return true;
	}
	if (n == 0 && chain_late(ck, num, &f->cell)) {
		(void)prob(ck, NOFIX, "tag %u: the record with its extent map "
		    "has a damaged header and no extents, but the rest of the "
		    "map does not start at page 0", num);
		return true;
	}

	advfs_dom_save(ck->dom);
	rc = map_rec_write(ck, f, &g);
	if (rc == ADVFS_E_OK) {
		sure = map_sure(ck, f, &xr, g.attr.size) && type_fits(ck, &g);
		advfs_file_close(&g);
	}
	advfs_dom_undo(ck->dom);
	/* If the map is wrong, its right blocks are some of those that nobody
	 * has, and the ones that it leads to can be from a deleted file */
	unsure = !sure && any_leaks(ck);
	if (!prob(ck, sure ? SAFE : RISK, "tag %u: the record with its extent "
	    "map has a damaged header%s", num, unsure ? ", and it is not sure "
	    "that the blocks are its own: only the owner can use it then" : ""))
		return true;
	rc = map_rec_write(ck, f, &g);
	if (rc == ADVFS_E_OK && unsure && g.has_attr &&
	    (g.attr.mode & S_IFMT) == S_IFREG) {
		g.attr.mode &= S_IFMT | 0700U;
		rc = attr_store(ck, &g);
		if (rc != ADVFS_E_OK)
			advfs_file_close(&g);
	}
	if (rc == ADVFS_E_OK) {
		ck->tag[num].unsure = unsure;
		advfs_file_close(f);
		*f = g;
	}
	done(ck, rc, "writing the extent map");
	return false;
}

/* CELL_EMPTY: that of an empty file, probably of ours */
enum whose { CELL_OURS, CELL_EMPTY, CELL_COPY, CELL_DOUBT };

/*
 * The tag num leads to the mcell mc at c, which has the tag of another file.
 * Either that tag is damaged, or the mcell was overwritten with the one of the
 * other file, at other: then its contents, owner and mode are those of the
 * other file, and this one is lost.  other is NULL if there is no such file.
 * Then the mcell can still be that of a file that was deleted since, if a write
 * was lost.  The blocks of the right one would have no owner in that case, but
 * if both files are empty, nothing tells them apart.
 */
static enum whose
cell_whose(struct ck *ck, uint32_t num, uint32_t seq, const advfs_cell_ref_t *c,
    const advfs_mcell_t *mc, const advfs_cell_ref_t *other)
{
	const uint32_t has = ADVFS_R32(mc->tag.num);
	const advfs_extent_rec_t *xr;
	const advfs_fs_stat_t *st;
	advfs_cell_ref_t next;
	advfs_bmt_page_t pg;
	uint32_t ino, mode;
	bool any, plain;

	xr = advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	st = advfs_rec_find(mc, ADVFS_BMTR_FS_STAT, sizeof(*st), NULL);
	ino = ADVFS_R32(st->advfs_st_ino.num);
	mode = ADVFS_R32(st->advfs_st_mode);
	next.vd = ADVFS_R32(xr->chainVdIndex);
	next.page = xr->chainMCId.page;
	next.cell = xr->chainMCId.cell;
	if (next.vd == 0 && (next.page != 0 || next.cell != 0))
		next.vd = c->vd;
	/* An empty file, which gives nobody anything */
	plain = next.vd == 0 && st->advfs_st_size == 0 &&
	    (mode & (S_IFMT | 06000U)) == S_IFREG;
	if (other != NULL) {
		/* This can be the right mcell of the other file */
		if (other->cell >= ADVFS_BSPG_CELLS ||
		    cell_read(ck, other, &pg) != ADVFS_E_OK ||
		    advfs_bmt_page_validate(&pg) != ADVFS_E_OK ||
		    ADVFS_R32(pg.bsMCA[other->cell].tag.num) != has)
			return CELL_DOUBT;
		if (ino == has)
			return CELL_COPY;
		/* Empty files that were made together can be the same */
		if (memcmp(pg.bsMCA[other->cell].bsMR0, mc->bsMR0,
		    sizeof(mc->bsMR0)) == 0 && !plain)
			return CELL_COPY;
	}
	/* Not every module stored the tag here */
	if (ino != 0 && ino != num)
		return CELL_DOUBT;
	if (next.vd != 0 && next.cell < ADVFS_BSPG_CELLS &&
	    cell_read(ck, &next, &pg) == ADVFS_E_OK &&
	    ADVFS_R32(pg.bsMCA[next.cell].tag.num) != num)
		return CELL_DOUBT;
	if (!map_owners(ck) || !cell_alone(ck, c, mc, &any))
		return CELL_DOUBT;
	if (ino == num)
		return CELL_OURS;
	if ((!any && !plain) || ADVFS_R32(mc->tag.seq) != seq ||
	    (next.vd == 0 && has_more(ck, num, seq)))
		return CELL_DOUBT;
	if (any_leaks(ck))
		return CELL_DOUBT;
	return any ? CELL_OURS : CELL_EMPTY;
}

/* Whether a tag that is not in use belongs to a file nevertheless: there is a
 * name for the one in the mcell mc, or this program has freed the tag */
static bool
tag_missed(struct ck *ck, uint32_t num, const advfs_mcell_t *mc)
{
	if (num < ck->nfreed && bit_get(ck->freed, num))
		return true;
	if (ck->tag[num].home_seq != ADVFS_R32(mc->tag.seq))
		return false;
	return has_home_name(ck, num);
}

/*
 * The tag num leads to an mcell that has the tag of another file, although
 * that one is somewhere else: so the tag in the mcell can be damaged.  True if
 * it was repaired.  *told: it was reported, and nothing may be repaired.
 */
static bool
cell_tag_fix(struct ck *ck, uint32_t num, const advfs_tag_record_t *rec,
    bool *told)
{
	advfs_cell_ref_t c = { ADVFS_R16(rec->u.inuse.vdIndex),
	    rec->u.inuse.bfMCId.page, rec->u.inuse.bfMCId.cell }, at;
	const advfs_cell_ref_t *other = NULL;
	advfs_tag_record_t orec;
	advfs_bmt_page_t pg;
	advfs_fs_stat_t *st;
	advfs_mcell_t *mc;
	enum whose whose;
	bool missed = false;
	uint32_t has;
	int rc;

	*told = false;
	/* The file is where another mcell has the right tag */
	if (ck->tag[num].home_seq != 0 || cell_claimed(ck, &c) ||
	    cell_read(ck, &c, &pg) != ADVFS_E_OK ||
	    advfs_bmt_page_validate(&pg) != ADVFS_E_OK ||
	    (free_cells(&pg) & (1U << c.cell)))
		return false;
	mc = &pg.bsMCA[c.cell];
	has = ADVFS_R32(mc->tag.num);
	st = advfs_rec_find(mc, ADVFS_BMTR_FS_STAT, sizeof(*st), NULL);
	if (mc->linkSegment != 0 || st == NULL ||
	    advfs_rec_find(mc, ADVFS_BSR_XTNTS, sizeof(advfs_extent_rec_t),
	    NULL) == NULL)
		return false;
	if (has != 0 && has < ck->ntags) {
		if (advfs_tag_read(ck->dom, has, &orec) != ADVFS_E_OK ||
		    memcmp(&orec.u.inuse.bfMCId, &rec->u.inuse.bfMCId,
		    sizeof(orec.u.inuse.bfMCId)) == 0)
			return false;
		at.vd = ADVFS_R16(orec.u.inuse.vdIndex);
		at.page = orec.u.inuse.bfMCId.page;
		at.cell = orec.u.inuse.bfMCId.cell;
		if (ADVFS_R16(orec.u.inuse.seqNo) & ADVFS_TD_IN_USE)
			other = &at;
		else if (ck->tag[has].home.vd != 0 &&
		    !cell_is(&ck->tag[has].home, &c))
			other = &ck->tag[has].home;	/* lost its tag */
		else
			missed = tag_missed(ck, has, mc);
	}
	whose = missed ? CELL_DOUBT : cell_whose(ck, num,
	    ADVFS_R16(rec->u.inuse.seqNo), &c, mc, other);
	if (whose == CELL_COPY)
		return false;
	if (whose == CELL_DOUBT) {
		(void)prob(ck, NOFIX, "tag %u: its mcell %u.%u on volume %u "
		    "has the tag %u, and it is not known which file it "
		    "belongs to", num, c.page, c.cell, c.vd, has);
		/* So the tag in it does not get this mcell either */
		if (has < ck->ntags)
			ck->tag[has].doubt = true;
		*told = true;
		return false;
	}
	if (!prob(ck, RISK, "tag %u: its mcell %u.%u on volume %u has the tag "
	    "%u%s", num, c.page, c.cell, c.vd, has, whose == CELL_EMPTY ?
	    ", and can be the one of a deleted empty file: only the owner in "
	    "it can use the file then" : ""))
		return false;
	if (whose == CELL_EMPTY)
		st->advfs_st_mode = ADVFS_W32(ADVFS_R32(st->advfs_st_mode) &
		    (S_IFMT | 0700U));
	mc->tag.num = ADVFS_W32(num);
	mc->tag.seq = ADVFS_W32(ADVFS_R16(rec->u.inuse.seqNo));
	rc = cell_write(ck, &c, &pg);
	done(ck, rc, "writing the mcell");
	return rc == ADVFS_E_OK;
}

/* The mcell behind the last one that a map has */
static void
cut_next(struct ck *ck, const advfs_file_t *f, advfs_cell_ref_t *next)
{
	const advfs_cell_ref_t *at;
	const advfs_extent_t *x;
	advfs_bmt_page_t pg;
	bool raw;

	if (f->map.ncell == 0)
		return;
	at = &f->map.cell[f->map.ncell - 1U];
	if (cell_read(ck, at, &pg) != ADVFS_E_OK)
		return;
	(void)cell_extents(&pg.bsMCA[at->cell], &x, next, &raw);
	if (next->vd == 0)
		next->vd = at->vd;
}

static void
check_file(struct ck *ck, uint32_t num)
{
	struct tagst *t = &ck->tag[num];
	advfs_tag_record_t rec;
	advfs_props_t props;
	advfs_file_t f;
	uint32_t i, n, cnt;
	bool fixed, whole, told;
	int rc;

	rc = advfs_tag_read(ck->dom, num, &rec);
	if (rc == ADVFS_E_IO && num <= ADVFS_TAG_ROOT) {
		if (!ck->res->fatal)	/* both tags are on one page */
			io_error(ck, 1, "tag directory page",
			    num / ADVFS_TD_TAGS_PG);
		ck->res->fatal = true;
		return;
	}
	if (rc != ADVFS_E_OK && rc != ADVFS_E_NOENT && num > ADVFS_TAG_ROOT) {
		/* There can be a file.  Its page is reported elsewhere. */
		t->state = T_BAD;
		t->broken = true;
		ck->incomplete = true;
		return;
	}
	if (rc == ADVFS_E_OK && !(ADVFS_R16(rec.u.inuse.seqNo) &
	    ADVFS_TD_IN_USE) && tag_damaged(ck, num, &rec, &fixed)) {
		if (!fixed)
			goto damaged;
		rc = advfs_tag_read(ck->dom, num, &rec);
	}
	if (rc != ADVFS_E_OK || !(ADVFS_R16(rec.u.inuse.seqNo) &
	    ADVFS_TD_IN_USE)) {
		if (num != ADVFS_TAG_FILESET && num != ADVFS_TAG_ROOT)
			return;
		(void)prob(ck, NOFIX, "tag %u (%s) is not in use", num,
		    num == ADVFS_TAG_ROOT ? "root directory" : "fileset");
		ck->res->fatal = true;
		return;
	}
	t->seq = ADVFS_R16(rec.u.inuse.seqNo);
	t->state = T_BAD;

	rc = advfs_file_open(ck->dom, num, &f);
	if (rc != ADVFS_E_OK && rc != ADVFS_E_IO &&
	    tag_damaged(ck, num, &rec, &fixed)) {
		if (!fixed)
			goto damaged;
		t->seq = t->home_seq;
		rc = advfs_file_open(ck->dom, num, &f);
	}
	if (rc == ADVFS_E_CORRUPT && num > ADVFS_TAG_ROOT) {
		if (cell_tag_fix(ck, num, &rec, &told))
			rc = advfs_file_open(ck->dom, num, &f);
		else if (told) {
			t->broken = true;
			ck->incomplete = true;
			return;
		}
	}
	if (rc == ADVFS_E_IO) {
		io_error(ck, f.cell.vd, "BMT page", f.cell.page);
		t->broken = true;
		return;
	}
	if (rc != ADVFS_E_OK && t->home.vd != 0 && num > ADVFS_TAG_ROOT) {
		/* Its file has no name.  See check_lost(). */
		t->lost = t->broken = true;
		return;
	}
	if (rc != ADVFS_E_OK) {
		if (num <= ADVFS_TAG_ROOT) {
			(void)prob(ck, NOFIX, "tag %u (%s) has no valid mcell",
			    num, num == ADVFS_TAG_ROOT ? "root directory" :
			    "fileset");
			ck->res->fatal = true;
		} else if (prob(ck, RISK, "tag %u has no valid mcell (%u.%u "
		    "on volume %u)", num, f.cell.page, f.cell.cell,
		    f.cell.vd)) {
			done(ck, tag_clear(ck, num), "freeing the tag");
			if (t->state == T_FREE)
				return;
		}
		t->broken = true;
		ck->incomplete = true;
		return;
	}
	cell_claim(ck, &f.cell, true);

	if (num == ADVFS_TAG_FILESET) {
		const advfs_fileset_entry_t *fs;

		fs = advfs_rec_find(&f.mc, ADVFS_BSR_BFS_ATTR, sizeof(*fs),
		    NULL);
		if (fs == NULL ||
		    advfs_fileset_entry_validate(fs) != ADVFS_E_OK)
			(void)prob(ck, NOFIX, "the attributes of the fileset "
			    "are damaged");
		/* No module gives it more, but then it is not free either */
		for (i = 1; i < f.map.ncell; i++)
			cell_claim(ck, &f.map.cell[i], true);
		for (i = 0; i < f.map.nrun; i++) {
			if (f.map.run[i].blk != ADVFS_XTNT_TERM)
				(void)claim_blocks(ck, f.map.run[i].vd,
				    f.map.run[i].blk, f.map.run[i].cnt);
		}
		if (advfs_props_load(ck->dom, &f, &props) != ADVFS_E_OK ||
		    props.why != NULL || (f.map.err != ADVFS_MAP_OK &&
		    f.map.err != ADVFS_MAP_NOREC))
			ck->incomplete = true;
		for (i = 1; i < props.ncell; i++)
			cell_claim(ck, &props.cell[i], true);
		advfs_props_free(&props);
		t->state = T_FILE;
		advfs_file_close(&f);
		return;
	}

	told = check_map_rec(ck, &f);
	if (advfs_props_load(ck->dom, &f, &props) != ADVFS_E_OK) {
		(void)prob(ck, NOFIX, "tag %u: not enough memory", num);
		ck->incomplete = true;
	}
	whole = chain_repair(ck, &f, t->seq);
	check_map_seq(ck, &f, t->seq);
	if (ADVFS_R32(f.mc.tag.seq) != t->seq && props.ncell > 0 &&
	    prob(ck, RISK, "tag %u: sequence %x, but %x in its mcell", num,
	    t->seq, ADVFS_R32(f.mc.tag.seq))) {
		done(ck, cells_set_seq(ck, props.cell, props.ncell, t->seq),
		    "writing the mcell");
		f.mc.tag.seq = ADVFS_W32(t->seq);
	}

	for (i = 1; i < f.map.ncell; i++) {
		if (cell_claimed(ck, &f.map.cell[i]) &&
		    f.map.err == ADVFS_MAP_OK) {
			/* A loop, without entries that would show it */
			f.map.err = ADVFS_MAP_CHAIN;
			f.map.why = "has a chain of mcells with a loop";
		}
		cell_claim(ck, &f.map.cell[i], true);
	}
	check_props(ck, num, &props);
	advfs_props_free(&props);

	if (f.map.err == ADVFS_MAP_IO) {
		io_error(ck, f.cell.vd, "extent map of tag", num);
		t->broken = true;
	} else if (told) {
		t->broken = true;
		ck->incomplete = true;
	} else if (f.map.err == ADVFS_MAP_NOREC) {
		if (num == ADVFS_TAG_ROOT) {
			(void)prob(ck, NOFIX, "the root directory %s",
			    f.map.why);
			ck->res->fatal = true;
		} else if (map_bad_count(&f, &n)) {
			cnt = map_count(ck, &f);
			/* The next round reads the map */
			if (prob(ck, cnt > 0 ? RISK : NOFIX,
			    "tag %u: the record with its extent map has %u "
			    "extents, but there is only room for %u", num, n,
			    ADVFS_BMT_XTNTS))
				done(ck, map_count_write(ck, &f, cnt),
				    "writing the extent map");
		} else if (map_goes_on(ck, num, t->seq)) {
			(void)prob(ck, NOFIX, "tag %u %s, but other mcells "
			    "have more of its map", num, f.map.why);
		} else if (prob(ck, RISK, "tag %u %s", num, f.map.why)) {
			done(ck, tag_free(ck, num), "freeing the tag");
			if (t->state == T_FREE) {
				advfs_file_close(&f);
				return;
			}
		}
		t->broken = true;
		ck->incomplete = true;
	} else if (!whole) {
		t->broken = true;
		ck->incomplete = true;
	} else if (f.map.err != ADVFS_MAP_OK) {
		if (prob(ck, map_sev(ck), "tag %u %s, behind page %u", num,
		    f.map.why, f.map.npages)) {
			n = ck->ncut;
			cuts_note(ck, num, t->seq, &f);
			if (f.map.err == ADVFS_MAP_CHAIN && ck->ncut > n)
				cut_next(ck, &f, &ck->cut[n].next);
			rc = map_store(ck, &f);
			done(ck, rc, "writing the extent map");
			if (rc == ADVFS_E_OK) {
				f.map.err = ADVFS_MAP_OK;
				ck->nloose += f.map.npages < file_end(&f);
			} else {
				ck->ncut = n;
			}
		}
		if (f.map.err != ADVFS_MAP_OK) {
			t->broken = true;
			ck->incomplete = true;
		}
	}

	check_attr_rec(ck, &f);
	check_attr(ck, &f, t);
	t->no_target = !symlink_ok(&f);
	t->has_attr = f.has_attr;
	t->nlink = f.attr.nlink;
	t->npages = f.map.npages;
	t->odd = f.map.odd;
	for (i = 0; i < f.map.nrun; i++) {
		if (f.map.run[i].blk != ADVFS_XTNT_TERM)
			(void)claim_blocks(ck, f.map.run[i].vd,
			    f.map.run[i].blk, f.map.run[i].cnt);
	}
	advfs_file_close(&f);
	return;

damaged:
	/* Nothing may be taken from it */
	t->seq = t->home_seq;
	t->state = T_BAD;
	t->broken = true;
	ck->incomplete = true;
	if (num <= ADVFS_TAG_ROOT)
		ck->res->fatal = true;
}

/* Whether a run of blocks has one that nothing uses so far */
static bool
blocks_unused(struct ck *ck, uint32_t vd, uint32_t blk, uint32_t cnt)
{
	const struct volst *s = vol_st(ck, vd);
	uint32_t b;

	for (b = blk; s != NULL && b < s->pgs && b - blk < cnt; b++) {
		if (!bit_get(s->used, b))
			return true;
	}
	return false;
}

/* Whether one of the sizes of a volume ends before this one */
static bool
maybe_behind(struct ck *ck, uint32_t vd, uint32_t end)
{
	const advfs_volume_t *v = advfs_dom_vol(ck->dom, vd);

	return v != NULL && v->least != 0 && end > v->least;
}

/* Whether a tag is in use, with this sequence number */
static bool
tag_in_use(const struct ck *ck, uint32_t num, uint32_t seq)
{
	return num < ck->ntags && ck->tag[num].state != T_FREE &&
	    ck->tag[num].seq == seq;
}

static int
stray_cmp(const void *a, const void *b)
{
	const struct stray *x = a, *y = b;

	if (x->num != y->num)
		return x->num < y->num ? -1 : 1;
	if (x->seq != y->seq)
		return x->seq < y->seq ? -1 : 1;
	if (x->ref.vd != y->ref.vd)
		return x->ref.vd < y->ref.vd ? -1 : 1;
	if (x->ref.page != y->ref.page)
		return x->ref.page < y->ref.page ? -1 : 1;
	return x->ref.cell < y->ref.cell ? -1 : x->ref.cell > y->ref.cell;
}

static void
stray_add(struct ck *ck, const advfs_mcell_t *mc, const advfs_cell_ref_t *c)
{
	struct stray *x;
	uint32_t want;

	if (ck->nstray == ck->stray_alloc) {
		want = ck->stray_alloc * 2U + 64U;
		x = realloc(ck->stray, want * sizeof(*x));
		if (x == NULL) {
			ck->nomem = true;
			ck->incomplete = true;
			return;
		}
		ck->stray = x;
		ck->stray_alloc = want;
	}
	x = &ck->stray[ck->nstray++];
	x->num = ADVFS_R32(mc->tag.num);
	x->seq = ADVFS_R32(mc->tag.seq);
	x->named = x->maybe = x->kept = x->drop = false;
	x->first = advfs_rec_find(mc, ADVFS_BSR_XTNTS,
	    sizeof(advfs_extent_rec_t), NULL) != NULL;
	x->filled = cell_filled(mc);
	x->gone = false;
	if (x->num < ck->ntags)
		ck->tag[x->num].strays = true;
	x->ref = *c;
}

/* The first mcell of a file in the list, or the end of it */
static uint32_t
stray_first(const struct ck *ck, uint32_t num, uint32_t seq)
{
	uint32_t lo = 0, hi = ck->nstray, mid;

	while (lo < hi) {
		mid = lo + (hi - lo) / 2U;
		if (ck->stray[mid].num < num || (ck->stray[mid].num == num &&
		    ck->stray[mid].seq < seq))
			lo = mid + 1U;
		else
			hi = mid;
	}
	return lo;
}

/* Whether nothing leads to an mcell in the list so far, and its tag was not
 * given up either */
static bool
is_stray(struct ck *ck, const struct stray *x)
{
	return !cell_claimed(ck, &x->ref) &&
	    !(x->num < ck->nfreed && bit_get(ck->freed, x->num));
}

/* The first mcell in the list of a file, or NULL */
static const struct stray *
stray_find(const struct ck *ck, uint32_t num, uint32_t seq)
{
	const uint32_t i = stray_first(ck, num, seq);

	return i < ck->nstray && ck->stray[i].num == num &&
	    ck->stray[i].seq == seq ? &ck->stray[i] : NULL;
}

/* Whether there still are mcells with this tag that nothing leads to.  Those
 * that the owner does not want count as long as they cannot be freed. */
static bool
stray_left(struct ck *ck, uint32_t num)
{
	uint32_t i;

	for (i = stray_first(ck, num, 0); i < ck->nstray &&
	    ck->stray[i].num == num; i++) {
		if (tag_in_use(ck, num, ck->stray[i].seq))
			continue;	/* of the file with this tag now */
		if (ck->stray[i].drop && !ck->incomplete)
			continue;
		if (ck->stray[i].kept || is_stray(ck, &ck->stray[i]))
			return true;
	}
	return false;
}

/* Whether stray_keep() has claimed all that is left with this tag */
static bool
stray_kept(struct ck *ck, uint32_t num)
{
	uint32_t i;

	for (i = stray_first(ck, num, 0); i < ck->nstray &&
	    ck->stray[i].num == num; i++) {
		if (tag_in_use(ck, num, ck->stray[i].seq))
			continue;	/* of the file with this tag now */
		if (ck->stray[i].drop && !ck->incomplete)
			continue;
		if (is_stray(ck, &ck->stray[i]))
			return false;
	}
	return true;
}

/* The file whose map was cut in front of this mcell, or 0 */
static uint32_t
cut_at(const struct ck *ck, const advfs_cell_ref_t *c)
{
	uint32_t i;

	for (i = 0; i < ck->ncut; i++) {
		if (cell_is(&ck->cut[i].next, c))
			return ck->cut[i].num;
	}
	return 0;
}

/* Whether a block is allocated, but nothing uses it */
static bool
blk_leaked(const struct volst *s, uint32_t b)
{
	return bit_get(s->sbm, b) && !bit_get(s->used, b) && b >= s->pad &&
	    (b < s->pad_from || b >= s->pad_to);
}

/* Whether block blk + n can be of the run from blk on in the mcell at c, which
 * map_owners() took for cnt blocks.  The first one always is. */
static bool
run_has(const struct ck *ck, const struct volst *s, const advfs_cell_ref_t *c,
    uint32_t blk, uint32_t cnt, uint32_t n)
{
	const uint32_t b = blk + n;
	const struct raw *r;
	uint32_t i;

	if (n == 0)
		return true;
	if (b >= s->pgs || !blk_leaked(s, b) ||
	    bit_get(n < cnt ? s->twice : s->own, b))
		return false;
	for (i = 0; i < ck->nraw; i++) {
		r = &ck->raw[i];
		if (r->ref.vd == s->vd && !cell_is(&r->ref, c) &&
		    b >= r->blk && b - r->blk < r->cnt)
			return false;
	}
	return true;
}

/*
 * The next part of a run if nothing tells its end, from block *at of it on: what
 * follows, is in use, and no file and no other mcell has.  Something else can
 * have blocks in the middle.  Returns how many blocks it has, or 0.  Without the
 * owners of all blocks, nothing may be freed if this is to keep them.
 */
static uint32_t
run_part(struct ck *ck, const struct volst *s, const advfs_cell_ref_t *c,
    uint32_t blk, uint32_t cnt, uint32_t *at, bool keep)
{
	uint32_t n;

	if (s->sbm == NULL || !map_owners(ck)) {
		ck->incomplete = ck->incomplete || keep;
		return *at == 0 ? 1U : 0;
	}
	while (*at < cnt && !run_has(ck, s, c, blk, cnt, *at))
		++*at;
	for (n = 0; run_has(ck, s, c, blk, cnt, *at + n); n++)
		;
	return n;
}

/* Say where some pages of a file are that has lost its start */
static void
stray_show(struct ck *ck, const struct stray *x, uint32_t page, uint32_t blk,
    uint32_t cnt, const char *note, bool shared, uint32_t *shown)
{
	const uint32_t was = cut_at(ck, &x->ref);

	if (shown == NULL || ((*shown)++ >= MAX_MSGS && !ck->opt->verbose))
		return;
	fprintf(ck->opt->out, "        file %u: pages %u-%u are in blocks "
	    "%u-%u of volume %u%s%s", x->num, page, page + cnt - 1U, blk,
	    blk + cnt - 1U, x->ref.vd, note, shared ?
	    ", and some of these blocks can be of something else, too" : "");
	if (was != 0)
		fprintf(ck->opt->out, ", or they are of file %u, whose map "
		    "went on there", was);
	fputc('\n', ck->opt->out);
	if (*shown == MAX_MSGS && !ck->opt->verbose)
		fprintf(ck->opt->out, "        (use -v for more)\n");
}

/* Say what an mcell has.  With keep, claim it and its blocks, so that they stay,
 * and everything else can be repaired. */
static void
stray_keep(struct ck *ck, struct stray *x, bool keep, uint32_t *shown)
{
	struct volst *s = vol_st(ck, x->ref.vd);
	const advfs_extent_t *xt;
	advfs_cell_ref_t next;
	advfs_bmt_page_t pg;
	uint32_t i, b, n, blk, cnt, at, part;
	bool raw, sure, shared;

	if (cell_read(ck, &x->ref, &pg) != ADVFS_E_OK) {
		ck->incomplete = true;
		return;
	}
	if (keep) {
		cell_claim(ck, &x->ref, true);
		x->kept = true;
	}
	n = cell_extents(&pg.bsMCA[x->ref.cell], &xt, &next, &raw);
	if (next.vd == 0 && (next.page != 0 || next.cell != 0))
		next.vd = x->ref.vd;
	for (i = 0; i < n; i++) {
		if (!cell_run_end(ck, s, xt, i, n, &next,
		    &pg.bsMCA[x->ref.cell].tag, &blk, &cnt, &sure))
			continue;
		if (!sure)
			(void)cell_run(ck, s, xt, i, n, &next, &blk, &cnt);
		for (at = 0; (part = sure ? cnt - at : run_part(ck, s,
		    &x->ref, blk, cnt, &at, keep)) > 0; at += part) {
			s->nkept += part;
			if (s->nkept > 4ULL * s->pgs) {
				/* Random numbers, see cell_owns() */
				ck->incomplete = ck->incomplete || keep;
				return;
			}
			shared = false;
			for (b = blk + at; b - blk - at < part; b++) {
				shared |= bit_get(s->used, b) ||
				    (s->twice != NULL && bit_get(s->twice, b));
				if (keep)
					bit_set(s->used, b);
			}
			stray_show(ck, x, ADVFS_R32(xt[i].bfPage) + at,
			    blk + at, part, sure ? "" : at + part > 1U ?
			    ", but it can be fewer" :
			    ", and it is not known if more follow", shared,
			    shown);
		}
	}
}

/* Whether the names in a file count.  Its first page can be damaged, and
 * check_dir() still finds those in the others. */
static bool
has_names(struct ck *ck, const advfs_file_t *f)
{
	return looks_like_dir(ck, f) || (f->has_attr &&
	    (f->attr.mode & S_IFMT) == S_IFDIR);
}

static int
stray_name(const advfs_dirent_t *de, void *arg)
{
	struct ck *ck = arg;
	uint32_t i;

	if (strcmp(de->name, ".") == 0 || strcmp(de->name, "..") == 0 ||
	    tag_in_use(ck, de->tag.num, de->tag.seq))
		return 0;
	for (i = stray_first(ck, de->tag.num, 0); i < ck->nstray &&
	    ck->stray[i].num == de->tag.num; i++) {
		if (ck->stray[i].seq == de->tag.seq)
			ck->stray[i].named = true;
		ck->stray[i].maybe = true;
	}
	return 0;
}

/*
 * The mcells that nothing leads to, except those that were freed, and which of
 * them are of a file that still has a name.  The module removes the name of a
 * file before it frees its mcells, so a crash does not leave these behind: it
 * is the tag that was lost.
 */
static void
strays_find(struct ck *ck)
{
	advfs_bmt_page_t pg;
	advfs_cell_ref_t c;
	advfs_file_t f;
	uint32_t i, num, listed, bad;

	ck->nstray = 0;
	for (i = 0; i < ck->dom->nvol; i++) {
		c.vd = ck->vol[i].vd;
		for (c.page = 0; c.page < ck->vol[i].bmt_pages; c.page++) {
			if (cell_read(ck, &c, &pg) != ADVFS_E_OK ||
			    advfs_bmt_page_validate(&pg) != ADVFS_E_OK)
				continue;	/* reported already */
			listed = free_cells(&pg);
			for (c.cell = 0; c.cell < ADVFS_BSPG_CELLS; c.cell++) {
				num = ADVFS_R32(pg.bsMCA[c.cell].tag.num);
				if (num != 0 && !(listed & (1U << c.cell)) &&
				    !cell_claimed(ck, &c) &&
				    !(num < ck->nfreed &&
				    bit_get(ck->freed, num)))
					stray_add(ck, &pg.bsMCA[c.cell], &c);
			}
		}
	}
	if (ck->nstray == 0)
		return;
	qsort(ck->stray, ck->nstray, sizeof(*ck->stray), stray_cmp);

	for (num = ADVFS_TAG_ROOT; num < ck->ntags; num++) {
		if (home_open(ck, num, &f) != ADVFS_E_OK)
			continue;	/* see find_home_names() */
		if (ck->tag[num].state == T_DIR || has_names(ck, &f))
			(void)advfs_dir_walk(ck->dom, &f, stray_name, ck,
			    &bad);
		advfs_file_close(&f);
	}
	/* One of them can be a directory, too.  If its first page is damaged,
	 * its names count after check_stray_file() has given it a tag. */
	for (i = 0; i < ck->nstray; i++) {
		if (!ck->stray[i].first || advfs_file_open_cell(ck->dom,
		    &ck->stray[i].ref, &f) != ADVFS_E_OK)
			continue;
		if (looks_like_dir(ck, &f)) {
			(void)advfs_dir_walk(ck->dom, &f, stray_name, ck,
			    &bad);
			if (bad > 0 || f.map.err != ADVFS_MAP_OK)
				ck->names_lost = true;
		}
		advfs_file_close(&f);
	}
}

/* Whether nothing would be lost with a file that nothing leads to.  tag: it has
 * one that is in use, so it was not deleted. */
static bool
file_gone(struct ck *ck, const advfs_file_t *f, bool tag)
{
	const advfs_run_t *r;
	uint32_t i;

	if (f->has_attr && advfs_attr_deleted(&f->attr))
		return true;
	/* What is behind the damage is not known */
	if (f->map.err != ADVFS_MAP_OK)
		return false;
	if (f->map.nblks == 0)
		return !f->has_attr && !ck->names_lost;
	/* Its blocks can be those of other files now.  Nor is it known whose
	 * they are if the volume can end before them. */
	for (i = 0; i < f->map.nrun; i++) {
		r = &f->map.run[i];
		if (r->blk != ADVFS_XTNT_TERM &&
		    (blocks_unused(ck, r->vd, r->blk, r->cnt) ||
		    (tag && maybe_behind(ck, r->vd, r->blk + r->cnt))))
			return false;
	}
	/* Or the map of one of those is damaged, and has too many blocks.  If
	 * a directory cannot be read, this file can have a name there. */
	return !ck->names_lost;
}

static int
not_found(const advfs_dirent_t *de, void *arg)
{
	char name[16];

	(void)arg;
	snprintf(name, sizeof(name), "#%u", de->tag.num);
	return strcmp(de->name, ".") != 0 && strcmp(de->name, "..") != 0 &&
	    strcmp(de->name, name) != 0;
}

/* Whether a file is an undamaged directory that is empty, or has nothing but
 * files that this program gave a name */
static bool
is_lost_found(struct ck *ck, const advfs_file_t *f)
{
	uint32_t bad = 0;

	return f->has_attr && (f->attr.mode & S_IFMT) == S_IFDIR &&
	    f->map.err == ADVFS_MAP_OK && looks_like_dir(ck, f) &&
	    advfs_dir_walk(ck->dom, f, not_found, NULL, &bad) == 0 && bad == 0;
}

/* Whether a file can have the tag that its first mcell has: nothing else uses
 * it, and no other mcell says that it starts a file with this tag */
static bool
own_tag(struct ck *ck, const struct stray *x)
{
	advfs_tag_record_t rec;
	const struct tagst *t;
	uint32_t i;

	if (x->num <= ADVFS_TAG_ROOT || x->num >= ck->ntags)
		return false;
	t = &ck->tag[x->num];
	if (t->state != T_FREE || t->lost || t->home_seq != 0 ||
	    !(x->seq & ADVFS_TD_IN_USE) || x->seq > UINT16_MAX ||
	    advfs_tag_read(ck->dom, x->num, &rec) != ADVFS_E_OK ||
	    (ADVFS_R16(rec.u.free_slot.seqNo) & ADVFS_TD_IN_USE))
		return false;
	for (i = stray_first(ck, x->num, 0); i < ck->nstray &&
	    ck->stray[i].num == x->num; i++) {
		if (ck->stray[i].first && !cell_is(&ck->stray[i].ref, &x->ref))
			return false;
	}
	return true;
}

/* Whether a directory has a name for a file with this tag */
static bool
tag_named(const struct ck *ck, const struct stray *x)
{
	const struct stray *y = stray_find(ck, x->num, x->seq);

	return y != NULL && y->named;
}

/* Call fn for the mcells behind the first one of x as far as its map goes on,
 * no matter which tags they have, until it returns true */
static bool
later_cells(struct ck *ck, const struct stray *x, bool (*fn)(struct ck *ck,
    const advfs_mcell_t *mc, const advfs_cell_ref_t *c, void *arg), void *arg)
{
	advfs_bmt_page_t pg;
	advfs_map_t map;
	bool found = false;
	uint32_t i, n;

	memset(&map, 0, sizeof(map));
	(void)advfs_map_load(ck->dom, ADVFS_RSV_BMT, &x->ref,
	    ADVFS_MAP_ANY_TAG, &map);
	n = map.ncell;
	/* If its first page is too low, the last one is of something else */
	if (map.err == ADVFS_MAP_ORDER && n > 0 &&
	    !cell_is(&map.last_cell, &map.cell[n - 1U]))
		n--;
	for (i = 1; i < n && !found && !cell_claimed(ck, &map.cell[i]) &&
	    cell_read(ck, &map.cell[i], &pg) == ADVFS_E_OK; i++)
		found = fn(ck, &pg.bsMCA[map.cell[i].cell], &map.cell[i], arg);
	advfs_map_free(&map);
	return found;
}

static bool
cell_has_tag(const advfs_mcell_t *mc, const struct stray *x)
{
	return ADVFS_R32(mc->tag.num) == x->num &&
	    ADVFS_R32(mc->tag.seq) == x->seq;
}

struct later {
	struct stray	 x;
	bool		 named;		/* only a tag with a name */
	uint32_t	 cnt;
	uint32_t	 num, seq;	/* the new tag */
	int		 rc;
};

static bool
later_own(struct ck *ck, const advfs_mcell_t *mc, const advfs_cell_ref_t *c,
    void *arg)
{
	struct later *l = arg;

	(void)c;
	l->x.num = ADVFS_R32(mc->tag.num);
	l->x.seq = ADVFS_R32(mc->tag.seq);
	return own_tag(ck, &l->x) && (!l->named || tag_named(ck, &l->x));
}

static bool
later_count(struct ck *ck, const advfs_mcell_t *mc, const advfs_cell_ref_t *c,
    void *arg)
{
	struct later *l = arg;

	(void)ck;
	(void)c;
	l->cnt += cell_has_tag(mc, &l->x);
	return false;
}

/* Whether an mcell has the number of the file, but the sequence number of
 * another lost one.  The map does not stop there, and either can have it. */
static bool
later_shared(struct ck *ck, const advfs_mcell_t *mc, const advfs_cell_ref_t *c,
    void *arg)
{
	struct later *l = arg;
	const uint32_t seq = ADVFS_R32(mc->tag.seq);
	uint32_t i;

	(void)c;
	if (ADVFS_R32(mc->tag.num) != l->x.num || seq == l->x.seq)
		return false;
	for (i = stray_first(ck, l->x.num, seq); i < ck->nstray &&
	    ck->stray[i].num == l->x.num && ck->stray[i].seq == seq; i++) {
		if (ck->stray[i].first && !ck->stray[i].gone &&
		    !cell_is(&ck->stray[i].ref, &l->x.ref)) {
			l->seq = seq;
			return true;
		}
	}
	return false;
}

/* Whether an mcell has neither the new tag nor that of the first one.  Counts
 * those with the new one. */
static bool
later_other(struct ck *ck, const advfs_mcell_t *mc, const advfs_cell_ref_t *c,
    void *arg)
{
	struct later *l = arg;
	const struct stray new = { .num = l->num, .seq = l->seq };

	(void)ck;
	(void)c;
	if (cell_has_tag(mc, &new)) {
		l->cnt++;
		return false;
	}
	return !cell_has_tag(mc, &l->x);
}

/* The tag of the first of these mcells that the file can have.  named: only one
 * with a name. */
static bool
later_tag(struct ck *ck, struct stray *x, bool named)
{
	struct later l = { .x = *x, .named = named };

	if (!later_cells(ck, x, later_own, &l))
		return false;
	x->num = l.x.num;
	x->seq = l.x.seq;
	return true;
}

/* How many mcells behind the first one of x have its tag, if this is of no
 * other file */
static uint32_t
tag_rest(struct ck *ck, const struct stray *x)
{
	uint32_t i, n = 0;

	if (tag_in_use(ck, x->num, x->seq))
		return 0;
	for (i = stray_first(ck, x->num, x->seq); i < ck->nstray &&
	    ck->stray[i].num == x->num && ck->stray[i].seq == x->seq; i++) {
		if (cell_is(&ck->stray[i].ref, &x->ref))
			continue;
		if (ck->stray[i].first)
			return 0;	/* they can be of that one */
		n++;
	}
	return n;
}

/* The tag with a name that is in the other mcells of a file.  If others have
 * the tag of the first one, but its map does not get to them, the tag is right
 * and the map is wrong.  The map also has to get to all mcells with the name,
 * and to none of another file.  If not, x gets the tag, but with *doubt: the map
 * would be cut there, and what it has behind that would become free. */
static bool
name_tag(struct ck *ck, struct stray *x, bool *doubt)
{
	const uint32_t rest = tag_rest(ck, x);
	struct later l = { .x = *x };
	struct stray new = *x;

	*doubt = false;

	if (rest > 0) {
		(void)later_cells(ck, x, later_count, &l);
		if (l.cnt < rest)
			return false;
	}
	if (!later_tag(ck, &new, true))
		return false;
	l.cnt = 0;
	l.num = new.num;
	l.seq = new.seq;
	*doubt = later_cells(ck, x, later_other, &l) ||
	    l.cnt < tag_rest(ck, &new);
	*x = new;
	return true;
}

/* The tag that a file had: that of its first mcell, or if this is damaged that
 * of a later one.  One with a name is better than one without.  With a new tag
 * the later ones would no longer be a part of it. */
static bool
old_tag(struct ck *ck, struct stray *x)
{
	const bool own = own_tag(ck, x);
	struct stray new = *x;
	bool doubt;

	if (!(own && tag_named(ck, x)) && name_tag(ck, &new, &doubt) &&
	    !doubt) {
		*x = new;
		return true;
	}
	return own || later_tag(ck, x, false);
}

/* Write a tag to the mcells of a list that no other file has.  Those of a map
 * can have the new one already, and it ends at the first one of another file. */
static int
cells_retag(struct ck *ck, const advfs_cell_ref_t *cell, uint32_t n,
    uint32_t old, uint32_t num, uint32_t seq)
{
	advfs_bmt_page_t pg;
	advfs_mcell_t *mc;
	uint32_t i;
	int rc = ADVFS_E_OK;

	for (i = 0; i < n && rc == ADVFS_E_OK; i++) {
		rc = cell_read(ck, &cell[i], &pg);
		if (rc != ADVFS_E_OK)
			break;
		mc = &pg.bsMCA[cell[i].cell];
		if (ADVFS_R32(mc->tag.num) != old &&
		    ADVFS_R32(mc->tag.num) != num)
			break;
		if (cell_claimed(ck, &cell[i]))
			continue;
		mc->tag.num = ADVFS_W32(num);
		mc->tag.seq = ADVFS_W32(seq);
		rc = cell_write(ck, &cell[i], &pg);
	}
	return rc;
}

/*
 * Give a file a tag again.  Returns it, or 0.  If the old one is that of
 * another file, or damaged, it gets a new one, and its names are not known.
 */
static uint32_t
file_adopt(struct ck *ck, const struct stray *x)
{
	const advfs_cell_ref_t *c = &x->ref;
	struct stray old = *x;
	advfs_tag_record_t rec;
	advfs_props_t props;
	advfs_map_t all;
	advfs_file_t f;
	uint32_t num;
	uint16_t seq = 0;
	int rc;

	if (old_tag(ck, &old)) {
		num = old.num;
		seq = (uint16_t)old.seq;
		if (num != x->num || seq != x->seq)
			ck->moved = num;
	} else {
		num = tag_new(ck, &seq);
	}
	/* As it is now: with the new tag in only some mcells, its map would
	 * end at the next one */
	rc = num == 0 ? ADVFS_E_NOENT :
	    advfs_file_open_cell(ck->dom, c, &f);
	if (rc != ADVFS_E_OK) {
		done(ck, rc, "finding a free tag");
		return 0;
	}
	memset(&all, 0, sizeof(all));
	(void)advfs_map_load(ck->dom, ADVFS_RSV_BMT, c, ADVFS_MAP_ANY_TAG,
	    &all);
	rc = advfs_props_load(ck->dom, &f, &props);
	if (rc == ADVFS_E_OK && (f.map.err == ADVFS_MAP_IO ||
	    all.err == ADVFS_MAP_IO))
		rc = ADVFS_E_IO;
	if (rc == ADVFS_E_OK)
		rc = held_add(ck, num, &f.map, &props);
	/* The first mcell is in both lists */
	if (rc == ADVFS_E_OK)
		rc = cells_retag(ck, all.cell, all.ncell, x->num, num, seq);
	if (rc == ADVFS_E_OK)
		rc = cells_retag(ck, props.cell, props.ncell, x->num, num,
		    seq);
	advfs_map_free(&all);
	advfs_props_free(&props);
	advfs_file_close(&f);
	if (rc == ADVFS_E_OK) {
		memset(&rec, 0, sizeof(rec));
		rec.u.inuse.seqNo = ADVFS_W16(seq);
		rec.u.inuse.vdIndex = ADVFS_W16((uint16_t)c->vd);
		rec.u.inuse.bfMCId.page = c->page & 0x7ffffffU;
		rec.u.inuse.bfMCId.cell = c->cell & 0x1fU;
		rc = advfs_tag_write(ck->dom, num, &rec);
	}
	if (rc == ADVFS_E_OK)
		rc = advfs_tag_relink(ck->dom, true);
	done(ck, rc, "writing the tag");
	return rc == ADVFS_E_OK ? num : 0;
}

/* All mcells of a file that nothing leads to: with keep they stay.  With show,
 * where its pages are, so that a person can copy them.  Returns how many lines
 * that took. */
static uint32_t
strays_keep(struct ck *ck, uint32_t num, uint32_t seq, bool keep, bool show)
{
	uint32_t shown = 0;
	uint32_t i;

	for (i = stray_first(ck, num, seq); i < ck->nstray &&
	    ck->stray[i].num == num && ck->stray[i].seq == seq; i++) {
		if (is_stray(ck, &ck->stray[i]))
			stray_keep(ck, &ck->stray[i], keep,
			    show ? &shown : NULL);
	}
	return shown;
}

/* Show what an mcell has that is neither of the file with the new tag nor of
 * the one with that of the first mcell */
static bool
later_show(struct ck *ck, const advfs_mcell_t *mc, const advfs_cell_ref_t *c,
    void *arg)
{
	struct later *l = arg;
	const struct stray new = { .num = l->num, .seq = l->seq };
	uint32_t i;

	if (cell_has_tag(mc, &new) || cell_has_tag(mc, &l->x))
		return false;
	for (i = 0; i < ck->nstray; i++) {
		if (cell_is(&ck->stray[i].ref, c))
			stray_keep(ck, &ck->stray[i], false, &l->cnt);
	}
	return false;
}

/* Say where the pages of a file are whose mcells have different tags.  x is its
 * first mcell, with the wrong tag. */
static void
later_list(struct ck *ck, const struct stray *x, const struct stray *new)
{
	struct later l = { .x = *x, .num = new->num, .seq = new->seq };

	(void)strays_keep(ck, x->num, x->seq, false, true);
	(void)strays_keep(ck, new->num, new->seq, false, true);
	(void)later_cells(ck, x, later_show, &l);
}

/*
 * A file whose tag does not lead to it, and that no directory has.  It can be
 * an old one whose tag was given up, so it does not come back without being
 * asked for.  But a run that ends half way can leave a new lost+found so.
 */
static void
check_lost_file(struct ck *ck, uint32_t num)
{
	struct tagst *t = &ck->tag[num];
	const struct stray first = { .num = num, .seq = t->home_seq,
	    .ref = t->home };
	struct stray old = first;
	advfs_file_t f;
	bool gone = cell_claimed(ck, &t->home), ours = false, doubt;
	const struct stray *x = stray_find(ck, num, t->home_seq);
	const bool named = !gone && ((x != NULL && x->named) ||
	    has_home_name(ck, num));
	int rc;

	if (!gone) {
		rc = advfs_file_open_cell(ck->dom, &t->home, &f);
		if (rc != ADVFS_E_OK) {
			io_error(ck, t->home.vd, "BMT page", t->home.page);
			return;
		}
		/* A deleted file has no name */
		gone = !named && !(x != NULL && x->maybe) &&
		    file_gone(ck, &f, t->lost);
		ours = !t->lost && is_lost_found(ck, &f);
		advfs_file_close(&f);
	}
	if (gone) {
		if (!t->lost) {
			if (tag_forget(ck, num) != ADVFS_E_OK)
				ck->incomplete = true;
			return;
		}
		if (prob(ck, RISK, "tag %u leads to no file, and nothing is "
		    "left of the one that it had", num)) {
			done(ck, tag_free(ck, num), "freeing the tag");
			if (t->state == T_FREE)
				return;
		}
		ck->incomplete = true;
		return;
	}
	/* The first mcell can have a wrong tag that is free by chance */
	if (!t->lost && !ours && !named && name_tag(ck, &old, &doubt)) {
		if (doubt) {
			(void)prob(ck, NOFIX, "volume %u: mcell %u.%u has a "
			    "file with tag %u, but later mcells and a name "
			    "have tag %u, and some of its mcells can be of "
			    "another file", t->home.vd, t->home.page,
			    t->home.cell, num, old.num);
			later_list(ck, &first, &old);
			ck->res->fatal = ck->opt->fix_all;
		} else if (prob(ck, RISK, "volume %u: mcell %u.%u has a "
		    "file with tag %u, but later mcells and a name have tag "
		    "%u", t->home.vd, t->home.page, t->home.cell, num,
		    old.num)) {
			old.num = num;
			old.seq = t->home_seq;
			num = file_adopt(ck, &old);
			if (num != 0) {
				memset(&t->home, 0, sizeof(t->home));
				t->home_seq = 0;
				check_file(ck, num);
				return;
			}
		}
		t->state = T_BAD;
		t->broken = true;
		ck->incomplete = true;
		return;
	}
	if (prob(ck, ours || named ? SAFE : RISK,
	    "tag %u does not lead to its file, which has %s "
	    "name and starts at mcell %u.%u on volume %u", num,
	    named ? "a" : "no", t->home.page, t->home.cell, t->home.vd) &&
	    tag_restore(ck, num)) {
		t->lost = t->broken = false;
		check_file(ck, num);
		return;
	}
	t->state = T_BAD;
	t->broken = true;
	ck->incomplete = true;
}

/* Whether an mcell is a copy of the first one of its file, which is in use */
static bool
home_copy(struct ck *ck, const struct stray *x)
{
	const struct tagst *t;
	advfs_bmt_page_t pg;

	if (!tag_in_use(ck, x->num, x->seq))
		return false;
	t = &ck->tag[x->num];
	/* The tag can also lead to another mcell than that, with x as home */
	return t->home.vd != 0 && t->home_seq == x->seq &&
	    !cell_is(&t->home, &x->ref) && cell_claimed(ck, &t->home) &&
	    cell_read(ck, &x->ref, &pg) == ADVFS_E_OK &&
	    cell_same(ck, &t->home, &pg.bsMCA[x->ref.cell]);
}

/* Whether nothing is left of a file that no tag leads to.  False if its map
 * cannot be read. */
static bool
stray_gone(struct ck *ck, struct stray *x)
{
	const bool named = x->maybe && !tag_in_use(ck, x->num, x->seq);
	advfs_file_t f;

	if (advfs_file_open_cell(ck->dom, &x->ref, &f) != ADVFS_E_OK)
		return false;
	x->gone = !named && (home_copy(ck, x) ||
	    file_gone(ck, &f, false));
	advfs_file_close(&f);
	return true;
}

/* Whether two files that no tag leads to can have the same mcells.  With a new
 * tag for one of them the other would lose these. */
static bool
check_shared(struct ck *ck)
{
	const struct stray *x;
	struct later l;
	bool found = false;
	uint32_t i;

	for (i = 0; i < ck->nstray; i++) {
		if (ck->stray[i].first && is_stray(ck, &ck->stray[i]))
			(void)stray_gone(ck, &ck->stray[i]);
	}
	for (i = 0; i < ck->nstray; i++) {
		x = &ck->stray[i];
		if (!x->first || x->gone || !is_stray(ck, x))
			continue;
		memset(&l, 0, sizeof(l));
		l.x = *x;
		if (!later_cells(ck, x, later_shared, &l))
			continue;
		found = true;
		(void)prob(ck, NOFIX, "volume %u: mcell %u.%u has a file with "
		    "tag %u that no tag leads to, but later mcells can be of "
		    "another one with the same tag and sequence %x",
		    x->ref.vd, x->ref.page, x->ref.cell, x->num,
		    l.seq & ~ADVFS_TD_IN_USE);
		(void)strays_keep(ck, x->num, x->seq, false, true);
		(void)strays_keep(ck, x->num, l.seq, false, true);
	}
	return found;
}

/* A file with the tag of another one, or with one that several have.  True if
 * its mcells have to stay as they are. */
static bool
check_stray_file(struct ck *ck, struct stray *x)
{
	uint32_t num;

	if (!stray_gone(ck, x) || x->gone)
		return false;
	num = prob(ck, RISK, "volume %u: mcell %u.%u has a file with tag %u, "
	    "but the tag does not lead to it", x->ref.vd, x->ref.page,
	    x->ref.cell, x->num) ? file_adopt(ck, x) : 0;
	if (num == 0)
		return true;
	check_file(ck, num);
	return false;
}

/* A name or an mcell of this file is kept, but its tag is free.  A new file must
 * not get the same tag with the same sequence number: it would have them. */
static void
tag_raise(struct ck *ck, uint32_t num, uint32_t seq)
{
	advfs_tag_record_t rec;

	/* No tag has more than 16 bits of it */
	if (seq > UINT16_MAX)
		return;
	seq &= ~ADVFS_TD_IN_USE;
	if (num >= ck->ntags || ck->tag[num].state == T_BAD ||
	    advfs_tag_read(ck->dom, num, &rec) != ADVFS_E_OK ||
	    (ADVFS_R16(rec.u.inuse.seqNo) & ADVFS_TD_IN_USE) ||
	    ADVFS_R16(rec.u.free_slot.seqNo) >= seq)
		return;
	if (!prob(ck, SAFE, "tag %u is free with sequence %x, but something of "
	    "a file with sequence %x is left", num,
	    ADVFS_R16(rec.u.free_slot.seqNo), seq))
		return;
	rec.u.free_slot.seqNo = ADVFS_W16((uint16_t)seq);
	done(ck, advfs_tag_write(ck->dom, num, &rec), "writing the tag");
}

/*
 * A file of which only other mcells than the first are known.  They do not make
 * a file, but as long as that can have a name, a person has to look at them.
 */
static void
check_stray_part(struct ck *ck, const struct stray *x)
{
	uint32_t i;

	if (tag_in_use(ck, x->num, x->seq))
		return;			/* see check_left() */
	if (x->maybe && x->num < ck->ntags && !ck->opt->drop_parts) {
		(void)prob(ck, NOFIX, "volume %u: mcell %u.%u has a part of "
		    "file %u, which has a name, but its tag and its first "
		    "mcell are lost", x->ref.vd, x->ref.page, x->ref.cell,
		    x->num);
		ck->res->nparts++;
		ck->res->nstart++;
		ck->res->part = x->num;
		(void)strays_keep(ck, x->num, x->seq, true, true);
		tag_raise(ck, x->num, x->seq);
		return;
	}
	if (!x->maybe && !ck->names_lost)
		return;
	if (!prob(ck, RISK, "volume %u: mcell %u.%u has a part of file %u, "
	    "which %s", x->ref.vd, x->ref.page, x->ref.cell, x->num, !x->maybe ?
	    "can have a name in a directory that is damaged" :
	    x->num < ck->ntags ? "has lost its start, and is not wanted" :
	    "has a name, but there is no place for its tag")) {
		/* check_left() has to see the rest, as with -y */
		(void)strays_keep(ck, x->num, x->seq, true, false);
		return;
	}
	if (ck->opt->drop_parts &&
	    strays_keep(ck, x->num, x->seq, false, true) > 0 && !ck->incomplete)
		fprintf(ck->opt->out, "        These blocks of file %u become "
		    "free if nothing else uses them.  Only the first run with "
		    "-y could tell if they can be of another file.\n", x->num);
	for (i = stray_first(ck, x->num, x->seq); i < ck->nstray &&
	    ck->stray[i].num == x->num && ck->stray[i].seq == x->seq; i++)
		ck->stray[i].drop = ck->opt->drop_parts;
	/* check_bmt_free() does it, and only that counts as a repair: with a
	 * problem that is found before it nothing is freed */
	advfs_dom_keep(ck->dom);
	ck->nclaim = 0;
}

/*
 * What is about to be freed because nothing leads to it, but can still be a
 * file.  The kernel module frees the first mcell of a file together with its
 * tag, so this is never what a crash leaves behind.
 */
static void
check_lost(struct ck *ck)
{
	const struct stray *x, *last = NULL;
	const struct tagst *t;
	uint32_t i, num;
	bool keep = false;

	strays_find(ck);
	for (num = ADVFS_TAG_ROOT + 1U; num < ck->ntags; num++) {
		t = &ck->tag[num];
		if (t->doubt)
			continue;	/* reported */
		if (t->lost || (t->state == T_FREE && t->home.vd != 0 &&
		    !cell_claimed(ck, &t->home)))
			check_lost_file(ck, num);
	}
	if (ck->incomplete)
		return;

	/* check_tree() would remove the names of the files that stay so */
	if (check_shared(ck)) {
		ck->incomplete = true;
		ck->res->fatal = ck->opt->fix_all;
		return;
	}
	for (i = 0; i < ck->nstray; i++) {
		if (ck->stray[i].first && is_stray(ck, &ck->stray[i]))
			keep = check_stray_file(ck, &ck->stray[i]) || keep;
	}
	if (keep) {
		/* Nothing is freed, and the others can be parts of these */
		ck->incomplete = true;
		ck->res->fatal = ck->opt->fix_all;
		return;
	}
	for (i = 0; i < ck->nstray; i++) {
		x = &ck->stray[i];
		if (!is_stray(ck, x) || x->gone || (!x->maybe && !x->filled) ||
		    (last != NULL && last->num == x->num &&
		    last->seq == x->seq))
			continue;
		last = x;		/* once for each file */
		check_stray_part(ck, x);
	}
}

/* Allocate the first free blocks from *from on, up to max of them */
static int
blocks_some(struct ck *ck, uint32_t vd, uint32_t max, uint32_t *from,
    uint32_t *blk, uint32_t *cnt)
{
	struct volst *v = vol_st(ck, vd);
	uint32_t b = *from, n;

	if (v->sbm_doubt)
		return ADVFS_E_IO;
	while (b < v->pgs && (bit_get(v->used, b) || bit_get(v->sbm, b)))
		b++;
	for (n = 0; n < max && n < v->pgs - b && !bit_get(v->used, b + n) &&
	    !bit_get(v->sbm, b + n); n++) {
		bit_set(v->used, b + n);
		bit_set(v->sbm, b + n);
	}
	if (n == 0)
		return ADVFS_E_NOENT;
	claim_note(ck, vd, b, n, NULL, false);
	*blk = b;
	*cnt = n;
	*from = b + n;
	return advfs_sbm_modify(ck->dom, vd, b, n, true);
}

/* Whether the volume has cnt free blocks */
static bool
blocks_left(const struct volst *v, uint32_t cnt)
{
	uint32_t b;

	for (b = MIN_DATA_BLK; v->sbm != NULL && b < v->pgs && cnt > 0; b++) {
		if (!bit_get(v->used, b) && !bit_get(v->sbm, b))
			cnt--;
	}
	return cnt == 0;
}

enum { DUP_NONE, DUP_FILE, DUP_META };

/*
 * Whether a block has an owner already, and what.  Only up to the first page of
 * the RBMT no file can have one.  For all others, the map of the metadata can be
 * the damaged one, and lead to a block of the file.  What is in the block does
 * not tell: a file can have the same.
 */
static int
dup_kind(const struct volst *s, const uint8_t *seen, uint32_t blk)
{
	if (!bit_get(s->dup, blk) || !bit_get(seen, blk))
		return DUP_NONE;
	return blk <= MSFS_RESERVED_BLKS ? DUP_META : DUP_FILE;
}

/*
 * Copy only the blocks of a run that another file has, to wherever there is
 * space.  A block that no file can have becomes a hole.  The runs that the file
 * had before are still there, for the caller.
 */
static int
dup_pieces(struct ck *ck, advfs_file_t *f, uint32_t r, const struct volst *s,
    const uint8_t *seen, bool raw)
{
	const advfs_run_t x = f->map.run[r];
	uint32_t i, k, n, m, to, from = MIN_DATA_BLK;
	uint32_t tail = f->map.nrun - r - 1U;
	advfs_run_t *run;
	int kind, rc = ADVFS_E_OK;

	run = malloc(((size_t)r + x.cnt + tail) * sizeof(*run));
	if (run == NULL)
		return ADVFS_E_NOMEM;
	memcpy(run, f->map.run, r * sizeof(*run));
	for (i = 0, n = r; i < x.cnt && rc == ADVFS_E_OK; i += m, n++) {
		kind = dup_kind(s, seen, x.blk + i);
		for (m = 1; i + m < x.cnt &&
		    dup_kind(s, seen, x.blk + i + m) == kind; m++)
			;
		to = kind == DUP_META ? ADVFS_XTNT_TERM : x.blk + i;
		if (kind == DUP_FILE)
			rc = blocks_some(ck, x.vd, m, &from, &to, &m);
		for (k = 0; kind == DUP_FILE && k < m && rc == ADVFS_E_OK; k++)
			rc = advfs_dom_copy(ck->dom, x.vd, x.blk + i + k,
			    to + k, raw);
		run[n] = x;
		run[n].page = x.page + i;
		run[n].blk = to;
		run[n].cnt = m;
	}
	if (rc != ADVFS_E_OK) {
		free(run);
		return rc;
	}
	memcpy(&run[n], &f->map.run[r + 1U], tail * sizeof(*run));
	f->map.run = run;
	f->map.nrun = f->map.nrun_alloc = n + tail;
	return ADVFS_E_OK;
}

/*
 * Look at the blocks of a run.  If one of them has an owner already, the file
 * gets a copy of the run.  Without enough space in one piece, or if no file can
 * have one of them, only of these blocks.  Returns the number of runs that it is
 * now.
 */
static uint32_t
dup_run(struct ck *ck, advfs_file_t *f, uint32_t r, uint8_t *seen)
{
	const advfs_run_t x = f->map.run[r];
	const struct volst *s = vol_st(ck, x.vd);
	/* Only the replay and the repairs of a directory change its pages.  The
	 * data of a file changes with the metadata that has the same block. */
	const bool dir = ck->tag[f->tag.num].state == T_DIR;
	bool clash = false, cut = false, fix = false;
	advfs_run_t *old = f->map.run;
	uint32_t b, to = 0, nrun = f->map.nrun, need = 0, pieces = 1;
	uint32_t zeros = 0;
	int kind, rc;

	for (b = x.blk; b < x.blk + x.cnt; b++) {
		kind = dup_kind(s, seen, b);
		clash = clash || kind != DUP_NONE;
		need += kind == DUP_FILE;
		zeros += kind == DUP_META;
	}
	if (clash && f->map.err == ADVFS_MAP_OK && !blocks_left(s, need)) {
		/* The leaks can be enough for the next round */
		(void)prob(ck, NOFIX, "tag %u: some of the blocks %u-%u at "
		    "page %u have another owner, and there is no space for a "
		    "copy", f->tag.num, x.blk, x.blk + x.cnt - 1U, x.page);
		ck->crowded = true;
		clash = false;
	}
	/* What was not read of a map would be lost if it was written */
	if (clash)
		fix = prob(ck, f->map.err == ADVFS_MAP_OK ? map_sev(ck) : NOFIX,
		    "tag %u: some of the blocks %u-%u at page %u have another "
		    "owner", f->tag.num, x.blk, x.blk + x.cnt - 1U, x.page);
	/* Then two directories can have the same page, and what is right for
	 * one is wrong for the other */
	if (clash && !fix)
		ck->mixed = true;
	if (fix) {
		/* A copy of the whole run would have the superblock, too */
		rc = zeros > 0 ? ADVFS_E_NOENT :
		    blocks_alloc(ck, x.vd, x.cnt, &to);
		if (rc == ADVFS_E_NOENT) {
			cut = true;
			rc = dup_pieces(ck, f, r, s, seen, !dir);
		} else {
			for (b = 0; b < x.cnt && rc == ADVFS_E_OK; b++)
				rc = advfs_dom_copy(ck->dom, x.vd, x.blk + b,
				    to + b, !dir);
			if (rc == ADVFS_E_OK)
				f->map.run[r].blk = to;
		}
		/* It can drop some at the end */
		pieces = f->map.nrun - nrun + 1U;
		if (rc == ADVFS_E_OK)
			rc = map_store(ck, f);
		if (rc != ADVFS_E_OK) {
			pieces = 1;
			if (f->map.run != old)
				free(f->map.run);
			f->map.run = old;
			f->map.nrun = f->map.nrun_alloc = nrun;
			f->map.run[r].blk = x.blk;
		} else if (f->map.run != old) {
			free(old);
		}
		done(ck, rc, "separating the blocks");
		if (rc != ADVFS_E_OK)
			ck->mixed = true;
		else
			ck->ncopied++;
		/* These are the first ones of the run */
		if (rc == ADVFS_E_OK && zeros > 0)
			fprintf(ck->opt->out, "        tag %u: pages %u-%u led "
			    "to blocks that no file can have, and read as "
			    "zeros now\n", f->tag.num, x.page,
			    x.page + zeros - 1U);
		if (rc == ADVFS_E_OK && !cut)
			return 1;	/* the old blocks are not its own */
	}
	for (b = x.blk; b < x.blk + x.cnt; b++)
		bit_set(seen, b);
	return pieces;
}

/*
 * Blocks with several owners.  The first one keeps them, metadata before
 * files, and the others get a copy, as nobody can tell whose data it is.
 */
static void
check_dups(struct ck *ck)
{
	uint8_t **seen;
	uint32_t i, num, r, n, fixed;
	bool any = false;

	for (i = 0; i < ck->dom->nvol; i++)
		any = any || ck->vol[i].ndup > 0;
	if (!any)
		return;
	if (ck->round == 1)
		ck->res->shared = true;
	seen = calloc(ck->dom->nvol, sizeof(*seen));
	for (i = 0; seen != NULL && i < ck->dom->nvol; i++) {
		seen[i] = malloc(ck->vol[i].pgs / 8U + 1U);
		if (seen[i] == NULL) {
			ck->nomem = true;
			goto out;
		}
		memcpy(seen[i], ck->vol[i].rsv, ck->vol[i].pgs / 8U + 1U);
	}
	if (seen == NULL) {
		ck->nomem = true;
		return;
	}

	/*
	 * Blocks behind the end of a file are less likely to be its own, as
	 * with a damaged map, so these come last.
	 */
	for (num = 0; num < 2U * ck->ntags; num++) {
		uint32_t tag = num % ck->ntags;
		advfs_file_t f;
		uint32_t end;

		if (ck->tag[tag].state != T_FILE &&
		    ck->tag[tag].state != T_DIR)
			continue;
		if (tag < ADVFS_TAG_ROOT ||
		    advfs_file_open(ck->dom, tag, &f) != ADVFS_E_OK)
			continue;
		end = file_end(&f);
		fixed = ck->rfixed;
		for (r = 0; r < f.map.nrun; r += n) {
			const advfs_run_t *x = &f.map.run[r];
			const struct volst *s = vol_st(ck, x->vd);

			n = 1;
			if (x->blk != ADVFS_XTNT_TERM && s != NULL &&
			    (x->page + x->cnt > end) == (num >= ck->ntags))
				n = dup_run(ck, &f, r, seen[s - ck->vol]);
		}
		advfs_file_close(&f);
		if (ck->rfixed > fixed)
			held_renew(ck, tag);
	}
out:
	for (i = 0; i < ck->dom->nvol; i++)
		free(seen[i]);
	free(seen);
}

/* ------------------------------------------------------------------ */
/* Directories                                                        */
/* ------------------------------------------------------------------ */

/* The names of a directory, to find those it has twice */
struct names {
	char		**slot;
	uint32_t	  size;
	uint32_t	  n;
};

static uint32_t
name_hash(const char *s)
{
	uint32_t h = 2166136261U;

	for (; *s != '\0'; s++)
		h = (h ^ (uint8_t)*s) * 16777619U;
	return h;
}

/* 1: added, 0: was there, -1: no memory */
static int
names_add(struct names *ns, const char *name)
{
	uint32_t i, h;

	if ((ns->n + 1U) * 2U > ns->size) {
		uint32_t nsz = ns->size ? ns->size * 2U : 128U;
		char **ne = calloc(nsz, sizeof(*ne));

		if (ne == NULL)
			return -1;
		for (i = 0; i < ns->size; i++) {
			if (ns->slot[i] == NULL)
				continue;
			h = name_hash(ns->slot[i]) & (nsz - 1U);
			while (ne[h] != NULL)
				h = (h + 1U) & (nsz - 1U);
			ne[h] = ns->slot[i];
		}
		free(ns->slot);
		ns->slot = ne;
		ns->size = nsz;
	}
	h = name_hash(name) & (ns->size - 1U);
	while (ns->slot[h] != NULL) {
		if (strcmp(ns->slot[h], name) == 0)
			return 0;
		h = (h + 1U) & (ns->size - 1U);
	}
	ns->slot[h] = strdup(name);
	if (ns->slot[h] == NULL)
		return -1;
	ns->n++;
	return 1;
}

static void
names_free(struct names *ns)
{
	uint32_t i;

	for (i = 0; i < ns->size; i++)
		free(ns->slot[i]);
	free(ns->slot);
}

/* Whether an entry that can be read, but has a problem, stays.  What it was the
 * name of has none that is known then, but must not be freed because of that. */
static bool
entry_stays(struct ck *ck, uint32_t dir, bool fixed)
{
	if (!fixed)
		ck->tag[dir].stays = true;
	return !fixed;
}

/* Check a name.  False if the entry has to go. */
static bool
check_name(struct ck *ck, uint32_t dir, const advfs_dirent_t *de, int kind,
    struct names *ns)
{
	char nm[4U * ADVFS_DIR_MAX_NAME + 8U];
	struct tagst *t;
	uint32_t num = de->tag.num;
	int rc;

	(void)advfs_name_str(de->name, de->namelen, nm, sizeof(nm));
	if (kind != 1) {
		if (prob(ck, RISK, "directory %u: the entry at offset %u of "
		    "page %u is damaged", dir, de->off, de->page))
			return false;
		/* It can be the name of any file */
		ck->tag[dir].broken = true;
		return true;
	}
	if (strcmp(de->name, ".") == 0) {
		/* check_tree() makes a wrong one right */
		if (ck->tag[dir].dot == 0) {
			ck->tag[dir].dot = num;
			return true;
		}
		return !prob(ck, SAFE, "directory %u has several \".\"", dir);
	}
	if (strcmp(de->name, "..") == 0) {
		if (ck->tag[dir].dotdot == 0) {
			ck->tag[dir].dotdot = num;
			return true;
		}
		return !prob(ck, SAFE, "directory %u has several \"..\"", dir);
	}
	if (num > ADVFS_TAG_ROOT && num < ck->ntags &&
	    !tag_in_use(ck, num, de->tag.seq) && ck->tag[num].state != T_BAD &&
	    stray_left(ck, num)) {
		(void)prob(ck, NOFIX, "directory %u: \"%s\" is tag %u, which "
		    "does not lead to its file, but there are mcells of it",
		    dir, nm, num);
		if (stray_kept(ck, num)) {
			ck->res->nparts++;
			tag_raise(ck, num, de->tag.seq);
			/* So the directory is not empty */
			ck->tag[dir].children++;
			return true;
		}
		/* It could not be read until now */
		ck->incomplete = true;
		return entry_stays(ck, dir, false);
	}
	if (num >= ck->ntags || num <= ADVFS_TAG_ROOT ||
	    ck->tag[num].state == T_FREE)
		return entry_stays(ck, dir, prob(ck, RISK, "directory %u: "
		    "\"%s\" is tag %u, which is not in use", dir, nm, num));
	t = &ck->tag[num];
	/* Without its page in the tag directory there is no sequence */
	if (t->seq != 0 && de->tag.seq != t->seq)
		return entry_stays(ck, dir, prob(ck, RISK, "directory %u: "
		    "\"%s\" is an older file with tag %u (sequence %x, now "
		    "%x)", dir, nm, num, de->tag.seq, t->seq));
	if (t->state == T_DIR && t->parent != 0)
		return entry_stays(ck, dir, prob(ck, RISK, "directory %u: "
		    "\"%s\" is directory %u, which already has a name in "
		    "directory %u", dir, nm, num, t->parent));
	rc = names_add(ns, de->name);
	if (rc < 0)
		ck->nomem = true;
	if (rc == 0) {
		t->twice = entry_stays(ck, dir, prob(ck, RISK, "directory %u "
		    "has the name \"%s\" twice", dir, nm));
		return t->twice;
	}

	t->names++;
	t->in = dir;
	ck->tag[dir].children++;
	if (t->state == T_DIR) {
		t->parent = dir;
		ck->tag[dir].subdirs++;
	}
	return true;
}

static int
named_fn(const advfs_dirent_t *de, void *arg)
{
	struct ck *ck = arg;

	if (de->tag.num < ck->ntags &&
	    de->tag.seq == ck->tag[de->tag.num].seq &&
	    strcmp(de->name, ".") != 0 && strcmp(de->name, "..") != 0)
		ck->tag[de->tag.num].named = true;
	return 0;
}

/* Which files have a name in any directory.  False if not all of the names can
 * be read. */
static bool
find_named(struct ck *ck)
{
	uint32_t num, bad;
	advfs_file_t f;
	int rc;

	if (ck->named != N_UNKNOWN)
		return ck->named == N_ALL;
	ck->named = N_SOME;
	for (num = ADVFS_TAG_ROOT; num < ck->ntags; num++) {
		if (ck->tag[num].state == T_BAD)
			return false;
		if (ck->tag[num].state != T_DIR)
			continue;
		if (advfs_file_open(ck->dom, num, &f) != ADVFS_E_OK)
			return false;
		rc = f.map.err != ADVFS_MAP_OK ? 1 :
		    advfs_dir_walk(ck->dom, &f, named_fn, ck, &bad);
		advfs_file_close(&f);
		if (rc != 0 || bad != 0)
			return false;
	}
	ck->named = N_ALL;
	return true;
}

/*
 * Whether an entry with another sequence number is still the name of the file:
 * the file has one link, says that it is in this directory, and has no other
 * name anywhere.
 */
static bool
seq_damaged(struct ck *ck, uint32_t dir, const advfs_dirent_t *de)
{
	const uint32_t num = de->tag.num;
	struct tagst *t;
	advfs_file_t f;
	bool own;

	if (num >= ck->ntags || num <= ADVFS_TAG_ROOT ||
	    strcmp(de->name, ".") == 0 || strcmp(de->name, "..") == 0)
		return false;
	t = &ck->tag[num];
	if ((t->state != T_FILE && t->state != T_DIR) || t->seq == 0 ||
	    de->tag.seq == t->seq || t->guess || !find_named(ck) ||
	    t->named || advfs_file_open(ck->dom, num, &f) != ADVFS_E_OK)
		return false;
	own = f.has_attr && f.attr.dir.num == dir &&
	    (t->state == T_DIR || f.attr.nlink == 1);
	advfs_file_close(&f);
	/* There is only one */
	t->named = own;
	return own;
}

static void
check_dir_page(struct ck *ck, uint32_t dir, uint32_t pg, uint32_t vd,
    uint32_t blk, struct names *ns)
{
	char nm[4U * ADVFS_DIR_MAX_NAME + 8U];
	uint8_t page[ADVFS_PGSZ];
	uint32_t off, prev = UINT32_MAX;
	advfs_dir_block_t tr;
	advfs_dirent_t de;
	bool changed = false;
	uint32_t v32;
	uint16_t v16;
	int kind;

	if (advfs_dom_read(ck->dom, vd, blk, page) != ADVFS_E_OK) {
		io_error(ck, vd, "directory page at block", blk);
		ck->tag[dir].broken = true;
		return;
	}
	for (off = 0; off < ADVFS_DIR_USABLE_SZ; off += de.size) {
		kind = advfs_dirent_decode(page, off, &de);
		de.page = pg;
		if (kind == -1) {
			if (!prob(ck, RISK, "directory %u: nothing readable "
			    "from offset %u of page %u on", dir, off, pg)) {
				ck->tag[dir].broken = true;
				break;
			}
			/* The rest becomes one free entry */
			memset(page + off, 0, ADVFS_DIR_USABLE_SZ - off);
			if (ADVFS_DIR_USABLE_SZ - off < ADVFS_DIR_ENTRY_MIN) {
				v16 = ADVFS_W16((uint16_t)
				    (ADVFS_DIR_USABLE_SZ - prev));
				memcpy(page + prev + 4U, &v16, 2);
			} else {
				v16 = ADVFS_W16((uint16_t)
				    (ADVFS_DIR_USABLE_SZ - off));
				memcpy(page + off + 4U, &v16, 2);
			}
			changed = true;
			break;
		}
		prev = off;
		if (kind == 1 && seq_damaged(ck, dir, &de)) {
			v32 = ck->tag[de.tag.num].seq;
			(void)advfs_name_str(de.name, de.namelen, nm,
			    sizeof(nm));
			if (!prob(ck, RISK, "directory %u: \"%s\" has a wrong "
			    "sequence number for tag %u (%x, the file has %x)",
			    dir, nm, de.tag.num, de.tag.seq, v32)) {
				ck->tag[dir].broken = true;
				continue;
			}
			de.tag.seq = v32;
			v32 = ADVFS_W32(v32);
			memcpy(page + off + ADVFS_DIR_ENTRY_TAG_OFF(
			    de.namelen) + 4U, &v32, sizeof(v32));
			changed = true;
		}
		if (kind == 0 || check_name(ck, dir, &de, kind, ns))
			continue;
		memset(page + off, 0, 4);
		changed = true;
	}
	memcpy(&tr, page + ADVFS_DIR_BLOCK_OFF, sizeof(tr));
	if (advfs_dir_block_validate(&tr) != ADVFS_E_OK &&
	    prob(ck, SAFE, "directory %u: the trailer of page %u is damaged",
	    dir, pg))
		changed = true;
	if (changed) {
		dir_trailer(page);
		done(ck, advfs_dom_write(ck->dom, vd, blk, page),
		    "writing the directory page");
	}
}

static void
check_dir(struct ck *ck, uint32_t dir)
{
	struct names ns = { NULL, 0, 0 };
	advfs_file_t f;
	uint32_t r, i, page, holes = 0;

	if (advfs_file_open(ck->dom, dir, &f) != ADVFS_E_OK)
		return;
	for (r = 0; r < f.map.nrun; r++) {
		const advfs_run_t *x = &f.map.run[r];

		if (x->blk == ADVFS_XTNT_TERM) {
			holes++;
			continue;
		}
		for (i = 0; i < x->cnt; i++)
			check_dir_page(ck, dir, x->page + i, x->vd,
			    x->blk + i, &ns);
	}
	names_free(&ns);
	if (holes > 0)
		ck->dir_gaps = ck->tag[dir].gap = true;

	/* Close the gaps.  The size is put right in the next round. */
	if (holes > 0 && f.map.err == ADVFS_MAP_OK &&
	    prob(ck, SAFE, "directory %u has %u holes", dir, holes)) {
		for (r = i = page = 0; r < f.map.nrun; r++) {
			if (f.map.run[r].blk == ADVFS_XTNT_TERM)
				continue;
			f.map.run[i] = f.map.run[r];
			f.map.run[i].page = page;
			page += f.map.run[i++].cnt;
		}
		f.map.nrun = i;
		f.map.npages = page;
		done(ck, map_store(ck, &f), "writing the extent map");
	}
	advfs_file_close(&f);
}

/* Whether a directory can be reached from the root */
static bool
reachable(struct ck *ck, uint32_t num, uint8_t *ok)
{
	uint32_t cur = num, steps = 0;

	while (cur != ADVFS_TAG_ROOT && !bit_get(ok, cur)) {
		cur = ck->tag[cur].parent;
		if (cur == 0 || steps++ > ck->ntags)
			return false;
	}
	/* All on the way are, too */
	for (cur = num; cur != ADVFS_TAG_ROOT && !bit_get(ok, cur);
	    cur = ck->tag[cur].parent)
		bit_set(ok, cur);
	return true;
}

static uint32_t
lost_found(struct ck *ck, bool *made)
{
	char path[sizeof(LOST_FOUND) + 8U] = "/" LOST_FOUND;
	uint32_t num, i;

	*made = false;
	for (i = 1; ck->lost_found == 0 && i < 10U; i++) {
		if (advfs_path_lookup(ck->dom, path, &num) != ADVFS_E_OK) {
			ck->lost_found = make_dir(ck, path + 1);
			*made = ck->lost_found != 0;
			break;
		}
		if (num < ck->ntags && ck->tag[num].state == T_DIR &&
		    !ck->tag[num].broken && !ck->tag[num].stays)
			ck->lost_found = num;
		/* The name can be that of a file */
		snprintf(path, sizeof(path), "/" LOST_FOUND ".%u", i);
	}
	return ck->lost_found;
}

struct find {
	const char	*name;
	bool		 found;
};

static int
find_fn(const advfs_dirent_t *de, void *arg)
{
	struct find *fi = arg;

	fi->found = strcmp(de->name, fi->name) == 0;
	return fi->found;
}

static bool
dir_has(struct ck *ck, uint32_t dir, const char *name)
{
	struct find fi = { name, false };
	advfs_file_t f;

	if (advfs_file_open(ck->dom, dir, &f) != ADVFS_E_OK)
		return false;
	(void)advfs_dir_walk(ck->dom, &f, find_fn, &fi, NULL);
	advfs_file_close(&f);
	return fi.found;
}

/* Give a file or directory without a name one in lost+found */
static bool
reconnect(struct ck *ck, uint32_t num)
{
	bool made;
	uint32_t lf = lost_found(ck, &made);
	char name[32];
	uint32_t i;
	int rc = ADVFS_E_NOENT;

	snprintf(name, sizeof(name), "#%u", num);
	/* Someone can have used that name for another file */
	for (i = 1; lf != 0 && i < 1000U && dir_has(ck, lf, name); i++)
		snprintf(name, sizeof(name), "#%u.%u", num, i);
	if (lf != 0)
		rc = dir_add(ck, lf, name, num);
	if (rc == ADVFS_E_OK)
		rc = parent_store(ck, num, lf);
	if (rc == ADVFS_E_OK && ck->tag[num].state == T_DIR)
		rc = link_add(ck, lf);
	done(ck, rc, "adding a name to " LOST_FOUND);
	if (rc != ADVFS_E_OK) {
		if (made) {
			/* It was made just now, and is gone again */
			memset(&ck->tag[lf], 0, sizeof(ck->tag[lf]));
			ck->tag[ADVFS_TAG_ROOT].subdirs--;
			if (ck->tag[ADVFS_TAG_ROOT].has_attr)
				ck->tag[ADVFS_TAG_ROOT].nlink--;
			ck->lost_found = 0;
		}
		return false;
	}
	ck->tag[num].names++;
	ck->tag[lf].children++;
	if (ck->tag[num].state == T_DIR) {
		ck->tag[num].parent = lf;
		ck->tag[lf].subdirs++;
	}
	return true;
}

static void
check_tree(struct ck *ck)
{
	uint8_t *ok;
	uint32_t num;
	struct tagst *t;
	bool all = true, known = true, hold = ck->hold;

	for (num = ADVFS_TAG_ROOT; num < ck->ntags; num++) {
		if (ck->tag[num].state == T_DIR)
			check_dir(ck, num);
	}
	ok = calloc(1, ck->ntags / 8U + 1U);
	if (ok == NULL) {
		ck->nomem = true;
		return;
	}
	for (num = ADVFS_TAG_ROOT; num < ck->ntags; num++) {
		if (ck->tag[num].state == T_BAD ||
		    (ck->tag[num].state == T_DIR && ck->tag[num].broken))
			known = false;
		if (ck->tag[num].state == T_DIR && ck->tag[num].stays)
			all = false;
	}
	all = all && known;

	/*
	 * Without all directories there is no telling what has no name.  With a
	 * wrong entry left there is, but it can be the name of one of them.
	 */
	ck->hold = hold || !all;
	for (num = ADVFS_TAG_ROOT + 1U; num < ck->ntags && known; num++) {
		t = &ck->tag[num];
		if (t->state != T_FILE && t->state != T_DIR)
			continue;
		/*
		 * A symlink gets its target before its name, so without a name
		 * it is only one that was never finished.
		 */
		if (t->no_target && t->names > 0) {
			if (prob(ck, t->broken ? map_sev(ck) : RISK,
			    "symlink %u has lost its target", num))
				done(ck, tag_free(ck, num), "freeing the tag");
			continue;
		}
		if (t->names > 0) {
			if (t->state != T_DIR || reachable(ck, num, ok))
				continue;
			/* Below a directory without a name, or in a circle */
			{
				uint32_t up = num, steps = 0;

				while (ck->tag[up].parent != 0 &&
				    steps++ <= ck->ntags)
					up = ck->tag[up].parent;
				if (ck->tag[up].parent == 0)
					continue;
			}
			if (prob(ck, RISK, "directory %u is below itself",
			    num)) {
				uint32_t up = t->parent;
				int rc;

				/* It loses its name only for a new one */
				rc = dir_change(ck, up, NULL, num, 0);
				if (rc != ADVFS_E_OK) {
					done(ck, rc, "removing the name");
					continue;
				}
				if (!reconnect(ck, num))
					continue;
				ck->tag[up].children--;
				ck->tag[up].subdirs--;
				t->names = 1;
			}
			continue;
		}
		if (t->twice)
			continue;
		if (t->deleted && t->children == 0) {
			/* The next replay by the kernel does the same */
			if (prob(ck, LEAK, "%s %u was deleted while it was in "
			    "use", t->state == T_DIR ? "directory" : "file",
			    num))
				done(ck, tag_free(ck, num), "freeing the tag");
			continue;
		}
		/* What was never finished counts as deleted: a file gets its
		 * links together with its name */
		if (!t->guess && (t->state == T_DIR ? t->npages == 0 &&
		    t->children == 0 : t->junk || t->no_target)) {
			if (prob(ck, LEAK, "%s %u has no name and is empty",
			    t->state == T_DIR ? "directory" : "file", num))
				done(ck, tag_free(ck, num), "freeing the tag");
			continue;
		}
		if (prob(ck, LEAK, "%s %u has no name", t->state == T_DIR ?
		    "directory" : "file", num))
			(void)reconnect(ck, num);
	}
	ck->hold = hold;
	free(ok);

	for (num = ADVFS_TAG_ROOT; num < ck->ntags; num++) {
		uint32_t up = num == ADVFS_TAG_ROOT ? num :
		    ck->tag[num].parent;

		t = &ck->tag[num];
		if (t->state != T_DIR || t->npages == 0 || t->broken ||
		    t->stays)
			continue;
		if (t->dot == 0) {
			if (prob(ck, SAFE, "directory %u has no \".\"", num))
				done(ck, dir_add(ck, num, ".", num),
				    "adding the name");
		} else if (t->dot != num) {
			if (prob(ck, SAFE, "directory %u: \".\" is tag %u",
			    num, t->dot))
				done(ck, dir_change(ck, num, ".", 0, num),
				    "changing the name");
		}
		if (up == 0 || t->dotdot == up)
			continue;
		if (t->dotdot == 0) {
			if (prob(ck, SAFE, "directory %u has no \"..\"", num))
				done(ck, dir_add(ck, num, "..", up),
				    "adding the name");
		} else if (prob(ck, SAFE, "directory %u: \"..\" is %u instead "
		    "of %u", num, t->dotdot, up)) {
			done(ck, dir_change(ck, num, "..", 0, up),
			    "changing the name");
		}
	}

	for (num = ADVFS_TAG_ROOT; num < ck->ntags && all; num++) {
		uint32_t want;
		advfs_file_t f;
		int rc;

		t = &ck->tag[num];
		if ((t->state != T_FILE && t->state != T_DIR) || !t->has_attr)
			continue;
		/* What the damage has left does not tell where it is */
		if (t->fresh && t->in != 0 && !ck->hold) {
			advfs_dom_save(ck->dom);
			done(ck, parent_store(ck, num, t->in),
			    "writing the attributes");
		}
		want = t->state == T_DIR ? 2U + t->subdirs : t->names;
		if (t->nlink == want || (t->names == 0 &&
		    num != ADVFS_TAG_ROOT))
			continue;
		if (!prob(ck, SAFE, "tag %u: %u links instead of %u", num,
		    t->nlink, want))
			continue;
		rc = advfs_file_open(ck->dom, num, &f);
		if (rc != ADVFS_E_OK) {
			done(ck, rc, "reading the attributes");
			continue;
		}
		f.attr.nlink = want;
		done(ck, attr_store(ck, &f), "writing the attributes");
		advfs_file_close(&f);
	}
}

/* ------------------------------------------------------------------ */
/* Free space                                                         */
/* ------------------------------------------------------------------ */

/* An mcell with the tag of a file that is in use */
static bool
cell_of_file(struct ck *ck, uint32_t num, uint32_t seq,
    const advfs_cell_ref_t *c)
{
	const struct tagst *t;

	if (num < ADVFS_TAG_ROOT || num >= ck->ntags || cell_claimed(ck, c) ||
	    (num < ck->nfreed && bit_get(ck->freed, num)))
		return false;
	t = &ck->tag[num];
	return (t->state == T_FILE || t->state == T_DIR) && !t->deleted &&
	    seq == t->seq;
}

static void
check_bmt_free(struct ck *ck)
{
	advfs_bmt_page_t pg;
	uint32_t i, p, n, cnt, orphans, filled, listed;
	int rc;

	for (i = 0; i < ck->dom->nvol; i++) {
		struct volst *s = &ck->vol[i];
		advfs_cell_ref_t c = { s->vd, 0, 0 };

		for (p = 0; p < s->bmt_pages; p++) {
			bool bad = false, used = false;
			const advfs_mcell_t *mc;

			if (advfs_rsv_read(ck->dom, s->vd, ADVFS_RSV_BMT, p,
			    &pg) != ADVFS_E_OK) {
				if (!ck->incomplete)
					io_error(ck, s->vd, "BMT page", p);
				continue;
			}
			if (advfs_bmt_page_validate(&pg) != ADVFS_E_OK)
				continue;	/* reported already */
			c.page = p;
			listed = 0;
			cnt = ADVFS_R32(pg.freeMcellCnt);
			c.cell = pg.nextfreeMCId.cell;
			for (n = 0; n < cnt && !bad; n++) {
				if (c.cell >= ADVFS_BSPG_CELLS ||
				    (listed & (1U << c.cell)))
					bad = true;
				else if (cell_claimed(ck, &c))
					used = true;
				if (bad)
					break;
				listed |= 1U << c.cell;
				c.cell = pg.bsMCA[c.cell].nextMCId.cell;
			}
			orphans = filled = 0;
			for (c.cell = 0; c.cell < ADVFS_BSPG_CELLS; c.cell++) {
				if (cell_claimed(ck, &c))
					continue;
				/* What check_left() gave up can be in the list
				 * already, see free_cells().  If its file is
				 * not there, the next round can need it. */
				mc = &pg.bsMCA[c.cell];
				if (!(listed & (1U << c.cell)) ||
				    (cell_filled(mc) && cell_of_file(ck,
				    ADVFS_R32(mc->tag.num),
				    ADVFS_R32(mc->tag.seq), &c))) {
					orphans++;
					filled += cell_filled(mc);
				}
			}
			if (ck->incomplete && !bad && (used || orphans))
				continue;	/* owners are not known */
			if (bad || used) {
				if (!prob(ck, ck->incomplete ? NOFIX : SAFE,
				    "volume %u: the free list of BMT page %u "
				    "%s", s->vd, p, used ?
				    "has mcells that are in use" :
				    "is damaged"))
					continue;
			} else if (orphans > 0) {
				if (!prob(ck, LEAK, "volume %u: BMT page %u "
				    "has %u mcells without owner", s->vd, p,
				    orphans))
					continue;
			} else {
				continue;
			}
			rc = bmt_relink(ck, s->vd, p);
			if (rc == ADVFS_E_OK)
				ck->nloose += filled;
			done(ck, rc, "writing the free list");
		}
	}
}

/* The RBMT has fixed mcells, the chains of the maps, and free ones */
static void
check_rbmt_free(struct ck *ck)
{
	const advfs_volume_t *v = advfs_dom_vol(ck->dom, 1);
	uint32_t used = 1U << ADVFS_RBMT_LAST_CELL, listed = 0, f, i, n, cell;
	advfs_mcell_id_t next;
	advfs_bmt_page_t pg;
	bool bad = false, more;

	if (advfs_rsv_read(ck->dom, 1, ADVFS_RSV_RBMT, 0, &pg) != ADVFS_E_OK)
		return;
	for (i = 0; i <= ADVFS_RBMT_ATTR_CELL; i++)
		used |= 1U << i;
	for (f = 0; f < ADVFS_NRSV; f++) {
		/* Its other mcells are unknown, and can still be of use */
		if (v->rsv[f].err != ADVFS_MAP_OK)
			return;
		for (i = 0; i < v->rsv[f].ncell; i++) {
			if (v->rsv[f].cell[i].page == 0)
				used |= 1U << v->rsv[f].cell[i].cell;
		}
	}
	/* Tru64 can have put more records behind the fixed mcells */
	do {
		more = false;
		for (i = 0; i < ADVFS_BSPG_CELLS; i++) {
			next = pg.bsMCA[i].nextMCId;
			if (!(used & (1U << i)) || next.page != 0 ||
			    next.cell >= ADVFS_BSPG_CELLS ||
			    (used & (1U << next.cell)))
				continue;
			used |= 1U << next.cell;
			more = true;
		}
	} while (more);
	cell = pg.nextfreeMCId.cell;
	for (n = ADVFS_R32(pg.freeMcellCnt); n > 0 && !bad; n--) {
		if (cell >= ADVFS_BSPG_CELLS ||
		    ((used | listed) & (1U << cell))) {
			bad = true;
		} else {
			listed |= 1U << cell;
			cell = pg.bsMCA[cell].nextMCId.cell;
		}
	}
	if (!bad && (used | listed) == (1U << ADVFS_BSPG_CELLS) - 1U)
		return;
	if (!prob(ck, bad ? SAFE : LEAK, "the free list of the RBMT %s",
	    bad ? "is damaged" : "does not have all free mcells"))
		return;
	memset(&next, 0, sizeof(next));
	for (n = 0, i = ADVFS_BSPG_CELLS; i > 0; i--) {
		if (used & (1U << (i - 1U)))
			continue;
		memset(&pg.bsMCA[i - 1U], 0, sizeof(pg.bsMCA[0]));
		pg.bsMCA[i - 1U].nextMCId = next;
		next.cell = (i - 1U) & 0x1fU;
		n++;
	}
	pg.nextfreeMCId = next;
	pg.freeMcellCnt = ADVFS_W32(n);
	done(ck, advfs_rsv_write(ck->dom, 1, ADVFS_RSV_RBMT, 0, &pg),
	    "writing the RBMT");
}

static void
check_tag_free(struct ck *ck)
{
	advfs_tdir_pg_t td;
	uint8_t seen[ADVFS_TD_TAGS_PG / 8U + 1U];
	uint32_t p, s, n, nfree, in_use, dead, head;
	bool relink = false;

	for (p = 0; p < ck->dom->td_pages; p++) {
		const char *why = NULL;
		int rc = advfs_rsv_read(ck->dom, 1, ADVFS_RSV_TAGDIR, p, &td);

		if (rc != ADVFS_E_OK) {
			ck->incomplete = true;
			if (rc != ADVFS_E_CORRUPT)	/* a hole is known */
				io_error(ck, 1, "tag directory page", p);
			continue;
		}
		n = ADVFS_R32(td.tMapA[0].u.anchor.unInitPg);
		if (p == 0 && n > 0 && n < ck->dom->td_pages &&
		    prob(ck, SAFE, "the tag directory has %u pages, not %u",
		    ck->dom->td_pages, n)) {
			td.tMapA[0].u.anchor.unInitPg =
			    ADVFS_W32(ck->dom->td_pages);
			done(ck, advfs_rsv_write(ck->dom, 1, ADVFS_RSV_TAGDIR,
			    0, &td), "writing the tag directory");
		}
		nfree = in_use = dead = 0;
		for (s = 1; s < ADVFS_TD_TAGS_PG; s++) {
			uint16_t seq = ADVFS_R16(td.tMapA[s].u.free_slot.seqNo);

			if (seq & ADVFS_TD_IN_USE)
				in_use++;
			else if (seq == ADVFS_TD_DEAD_SLOT)
				dead++;
			else
				nfree++;
		}
		head = p == 0 ? ADVFS_R32(td.tMapA[0].u.anchor.freeListHead) :
		    ADVFS_R16(td.tpPgHdr.nextFreeMap);
		if (p == 0 && head != ADVFS_R16(td.tpPgHdr.nextFreeMap))
			why = "has two different heads";
		memset(seen, 0, sizeof(seen));
		for (s = head, n = 0; s != 0 && why == NULL; n++) {
			if (s >= ADVFS_TD_TAGS_PG || bit_get(seen, s) ||
			    (ADVFS_R16(td.tMapA[s].u.free_slot.seqNo) &
			    ADVFS_TD_IN_USE)) {
				why = "is damaged";
				break;
			}
			bit_set(seen, s);
			s = ADVFS_R32(td.tMapA[s].u.free_slot.nextFreeMap);
		}
		if (why == NULL && n != nfree)
			why = "does not have all free tags";
		/* Dead tags count as allocated, but older modules differ */
		if (why == NULL &&
		    ADVFS_R16(td.tpPgHdr.numAllocTMaps) != in_use + dead &&
		    ADVFS_R16(td.tpPgHdr.numAllocTMaps) != in_use)
			why = "has a wrong count";
		if (why == NULL && ADVFS_R16(td.tpPgHdr.numDeadTMaps) >
		    ADVFS_R16(td.tpPgHdr.numAllocTMaps))
			why = "has a wrong count";
		if (why != NULL && prob(ck, SAFE, "tag directory page %u: the "
		    "free list %s", p, why))
			relink = true;
	}
	if (relink)
		done(ck, advfs_tag_relink(ck->dom, true),
		    "writing the free lists");
}

static void
sbm_run(struct ck *ck, const struct volst *s, uint32_t from, uint32_t to,
    bool set)
{
	int rc;

	if (!set && ck->round == 1)
		ck->res->nlost++;
	if (prob(ck, set ? SAFE : LEAK, set ?
	    "volume %u: blocks %u-%u are in use, but marked free" :
	    "volume %u: blocks %u-%u are allocated, but nothing uses them",
	    s->vd, from, to - 1U)) {
		rc = advfs_sbm_modify(ck->dom, s->vd, from, to - from, set);
		if (rc == ADVFS_E_OK && !set) {
			ck->res->nfreed += to - from;
			ck->nloose++;
		}
		done(ck, rc, "writing the storage bitmap");
	}
}

/* Whether mkfs set a block aside, and nobody has it or a file that should not.
 * The root directory has the first of its 16 blocks. */
static bool
blk_closed(const struct volst *s, uint32_t b)
{
	return !bit_get(s->rsv, b) && b + 16U != s->pad &&
	    (b < s->pad || (b >= s->pad_from && b < s->pad_to));
}

/* Whether a file has blocks that mkfs set aside on a volume */
static bool
file_aside(struct ck *ck, const struct volst *s, uint32_t num)
{
	const advfs_run_t *r;
	bool found = false;
	advfs_file_t f;
	uint32_t i, b;
	int rc;

	rc = advfs_file_open(ck->dom, num, &f);
	if (rc != ADVFS_E_OK) {
		ck->nomem |= rc == ADVFS_E_NOMEM;
		return false;
	}
	for (i = 0; i < f.map.nrun && !found; i++) {
		r = &f.map.run[i];
		if (r->vd != s->vd || r->blk >= ADVFS_PERM_HOLE_START)
			continue;
		for (b = 0; b < r->cnt && r->blk + b < s->pgs && !found; b++)
			found = blk_closed(s, r->blk + b);
	}
	advfs_file_close(&f);
	return found;
}

/*
 * Whether the space that mkfs set aside on a volume still is that.  The module
 * never allocates it.  But after -y made a lost bitmap new, it was free, and
 * files can have it, and some images are made with files there.  So if some of
 * it is free, or more files than one or two damaged ones have it, it is not.
 */
static bool
aside_kept(struct ck *ck, const struct volst *s)
{
	uint32_t b, num, n = 0;
	bool taken = false;

	if (s->sbm == NULL || s->pad_to == 0)
		return false;
	for (b = 0; b < s->pad_to && b < s->pgs; b++) {
		if (!blk_closed(s, b))
			continue;
		if (!bit_get(s->sbm, b))
			return false;
		taken |= bit_get(s->used, b);
	}
	for (num = ADVFS_TAG_ROOT; taken && num < ck->ntags && n < 3U; num++) {
		if (ck->tag[num].state == T_FILE || ck->tag[num].state == T_DIR)
			n += file_aside(ck, s, num);
	}
	return taken && n < 3U;
}

/* How a file can have a block that is not its own */
enum { P_GOOD, P_FREE, P_ASIDE };

static int
blk_place(const struct volst *s, uint32_t b)
{
	if (!bit_get(s->sbm, b))
		return P_FREE;
	return s->aside && blk_closed(s, b) ? P_ASIDE : P_GOOD;
}

/* Whether something on the domain can be at a wrong place, or lacks a part, and
 * another block is allocated that nothing uses: that can be the right one */
static bool
wrong_and_leaks(struct ck *ck)
{
	/* An older damage of a file that got its tag back is repaired by now */
	bool wrong = ck->dir_gaps || ck->moved != 0;
	bool leak = false;
	struct volst *s;
	uint32_t i, b;

	for (i = 0; i < ck->dom->nvol; i++) {
		s = &ck->vol[i];
		for (b = 0; s->sbm != NULL && b < s->pgs && !leak; b++)
			leak = blk_leaked(s, b);
	}
	for (i = 0; i < ck->dom->nvol && leak; i++) {
		s = &ck->vol[i];
		s->aside = aside_kept(ck, s);
		for (b = 0; s->sbm != NULL && b < s->pgs && !wrong; b++)
			wrong = bit_get(s->used, b) &&
			    blk_place(s, b) != P_GOOD;
	}
	return wrong && leak;
}

/*
 * Whether something that a file had before it got its tag back is of no file
 * now, so that it would be freed.  The repair of the tag was wrong then, and
 * nothing is written.
 */
static bool
held_lost(struct ck *ck)
{
	const struct held *h;
	const struct volst *s;
	uint32_t i, b;

	for (i = 0; i < ck->nheld; i++) {
		h = &ck->held[i];
		if (h->cnt == 0 && !cell_claimed(ck, &h->cell)) {
			(void)prob(ck, NOFIX, "volume %u: mcell %u.%u was of "
			    "a file that got its tag back, and would be freed",
			    h->cell.vd, h->cell.page, h->cell.cell);
			return true;
		}
		s = h->cnt == 0 ? NULL : vol_st(ck, h->vd);
		for (b = h->blk; s != NULL && b - h->blk < h->cnt; b++) {
			if (b < s->pgs && bit_get(s->used, b))
				continue;
			(void)prob(ck, NOFIX, "volume %u: block %u was of a "
			    "file that got its tag back, and would be freed",
			    h->vd, b);
			return true;
		}
	}
	return false;
}

/* The blocks of a file at a run of its map that are marked free, or that no
 * file can have.  Returns how many of them stay marked free. */
static uint32_t
wrong_place(struct ck *ck, uint32_t num, const advfs_run_t *r)
{
	static const char *const what[] = {
		[P_FREE] = "marked free",
		[P_ASIDE] = "set aside by mkfs",
	};
	static const char fmt[] = "tag %u: blocks %u-%u of volume %u, for its "
	    "page %u, are %s: its data can be in blocks that nothing uses";
	struct volst *s = vol_st(ck, r->vd);
	uint32_t b, n, k, nfree = 0;
	int p;

	if (s == NULL || s->sbm == NULL)
		return 0;
	for (b = 0; b < r->cnt && r->blk + b < s->pgs; b += n) {
		p = blk_place(s, r->blk + b);
		for (n = 1; n < r->cnt - b && r->blk + b + n < s->pgs &&
		    blk_place(s, r->blk + b + n) == p; n++)
			;
		if (p == P_GOOD)
			continue;
		/* If the bitmap can be at a wrong place, check_sbm() decides
		 * what to do.  What mkfs set aside is not marked free. */
		if (ck->opt->fix_all && (s->sbm_doubt || p == P_ASIDE)) {
			fputs("        ", ck->opt->out);
			fprintf(ck->opt->out, fmt, num, r->blk + b,
			    r->blk + b + n - 1U, s->vd, r->page + b, what[p]);
			fputc('\n', ck->opt->out);
			continue;
		}
		if (prob(ck, RISK, fmt, num, r->blk + b, r->blk + b + n - 1U,
		    s->vd, r->page + b, what[p]))
			done(ck, advfs_sbm_modify(ck->dom, s->vd, r->blk + b, n,
			    true), "writing the storage bitmap");
		else if (p == P_FREE)
			nfree += n;
		for (k = 0; k < n; k++)		/* this was reported */
			bit_set(s->sbm, r->blk + b + k);
	}
	return nfree;
}

/*
 * If the map of a file leads to blocks that are marked free, or that mkfs set
 * aside, it can be a wrong place.  The right one then looks like a leak.  The
 * same is so for a page that a directory lacks: it never has a hole.  Nothing
 * tells that from a damaged bitmap with a leak, so only -y may free it, and it
 * has to name the file.  Returns how many blocks were only reported.
 */
static uint32_t
wrong_places(struct ck *ck)
{
	static const char fmt[] = "directory %u lacks pages: they can be in "
	    "blocks that nothing uses";
	advfs_file_t f;
	uint32_t num, i, nfree = 0;
	int rc;

	/* Later nothing tells any more which files these were */
	ck->each = ck->opt->fix_all;
	for (num = ADVFS_TAG_ROOT; num < ck->ntags; num++) {
		if (ck->tag[num].state != T_FILE && ck->tag[num].state != T_DIR)
			continue;
		if (ck->tag[num].gap && !ck->opt->fix_all) {
			(void)prob(ck, RISK, fmt, num);
		} else if (ck->tag[num].gap) {
			fputs("        ", ck->opt->out);
			fprintf(ck->opt->out, fmt, num);
			fputc('\n', ck->opt->out);
		}
		rc = advfs_file_open(ck->dom, num, &f);
		if (rc != ADVFS_E_OK) {
			if (rc == ADVFS_E_NOMEM)
				ck->nomem = true;
			continue;
		}
		for (i = 0; i < f.map.nrun; i++) {
			if (f.map.run[i].blk < ADVFS_PERM_HOLE_START)
				nfree += wrong_place(ck, num, &f.map.run[i]);
		}
		advfs_file_close(&f);
	}
	ck->each = false;
	return nfree;
}

static void
check_sbm(struct ck *ck)
{
	bool hold = ck->hold, undo = false;
	uint32_t i, b, from, nfree = 0;
	int what, prev;

	if (!ck->incomplete && wrong_and_leaks(ck)) {
		/* More than one mistake is there, and the one that is repaired
		 * stopped fsck from freeing what can be the data of a file */
		undo = ck->opt->fix_all && ck->moved != 0;
		ck->hold = hold = hold || undo;
		nfree = wrong_places(ck);
	}
	/* A map that stays damaged can lead to blocks of another file.  If these
	 * were marked as used, the next run would take the map for a better
	 * one than this run did. */
	if (ck->careful && ck->incomplete)
		hold = true;
	for (i = 0; i < ck->dom->nvol; i++) {
		struct volst *s = &ck->vol[i];

		if (s->sbm == NULL)
			continue;
		/* A file needs the smaller size of this volume.  To write the
		 * bitmap to a wrong place would make that look right, and rule
		 * the size out. */
		ck->hold = i < ADVFS_MAX_VDI && ck->stake[i] != UINT32_MAX &&
		    s->sbm_doubt;
		ck->sbm_kept |= ck->hold;
		ck->hold |= hold;
		ck->res->ntotal += s->pgs;
		for (b = 0, from = 0, prev = 0; b <= s->pgs; b++) {
			what = 0;
			if (b < s->pgs) {
				bool used = bit_get(s->used, b);
				bool alloc = bit_get(s->sbm, b);

				if (alloc)
					ck->res->nused++;
				if (used && !alloc)
					what = 1;
				if (what == 0 && !ck->incomplete &&
				    blk_leaked(s, b))
					what = 2;
			}
			if (what == prev)
				continue;
			if (prev != 0)
				sbm_run(ck, s, from, b, prev == 1);
			from = b;
			prev = what;
		}
	}
	ck->res->nused -= nfree;	/* they only count as used here */
	ck->hold = hold;
	if (undo) {
		fprintf(ck->opt->out, "File %u got its tag back, but a file "
		    "can have wrong blocks, and what nothing uses can be the "
		    "right ones.  So all of this is undone.\n", ck->moved);
		ck->res->fatal = true;
	}
}

/* ------------------------------------------------------------------ */
/* Mcells that nothing leads to                                       */
/* ------------------------------------------------------------------ */

/* Blocks in mcells of a file that are not in its map */
struct piece {
	uint32_t	 vd, blk, cnt;
};

/* All pieces that the file of x has lost.  False: not enough memory. */
static bool
left_pieces(struct ck *ck, const struct xtra *x, struct piece **piece,
    uint32_t *npiece)
{
	uint32_t i, k, n, len, page, end, alloc = 0;
	const advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;
	const struct xtra *y;
	struct piece *p;

	*piece = NULL;
	*npiece = 0;
	for (i = 0; i < ck->nxtra; i++) {
		y = &ck->xtra[i];
		if (y->num != x->num || y->seq != x->seq ||
		    cell_claimed(ck, &y->ref) ||
		    cell_read(ck, &y->ref, &pg) != ADVFS_E_OK)
			continue;
		xx = advfs_rec_find(&pg.bsMCA[y->ref.cell],
		    ADVFS_BSR_XTRA_XTNTS, offsetof(advfs_xtra_xt_t, bsXA),
		    &len);
		if (xx == NULL)
			continue;
		n = (len - (uint32_t)offsetof(advfs_xtra_xt_t, bsXA)) /
		    (uint32_t)sizeof(advfs_extent_t);
		if (n > ADVFS_R16(xx->xCnt))
			n = ADVFS_R16(xx->xCnt);
		for (k = 0; k < n; k++) {
			if (*npiece == alloc) {
				alloc = alloc * 2U + 64U;
				p = realloc(*piece, alloc * sizeof(*p));
				if (p == NULL) {
					free(*piece);
					ck->nomem = true;
					return false;
				}
				*piece = p;
			}
			p = &(*piece)[*npiece];
			page = ADVFS_R32(xx->bsXA[k].bfPage);
			end = k + 1U < n ?
			    ADVFS_R32(xx->bsXA[k + 1U].bfPage) : page;
			p->vd = y->ref.vd;
			p->blk = ADVFS_R32(xx->bsXA[k].vdBlk);
			/* Nothing tells how long the last one is */
			p->cnt = end > page ? end - page : 1U;
			if (p->blk != ADVFS_XTNT_TERM &&
			    p->blk != ADVFS_PERM_HOLE_START)
				(*npiece)++;
		}
	}
	return true;
}

/*
 * Whether a block that the map has cannot be one of the file: it is free, or
 * it is in another file as well, or in an mcell that is left over.
 */
static bool
blk_wrong(struct ck *ck, const struct piece *p, uint32_t np, uint32_t vd,
    uint32_t blk)
{
	uint32_t i;

	if (blk_bad(ck, vd, blk))
		return true;
	for (i = 0; i < np; i++) {
		if (p[i].vd == vd && blk >= p[i].blk &&
		    blk - p[i].blk < p[i].cnt)
			return true;
	}
	return false;
}

/* The page behind the last one of an mcell with n extents.  False: not known */
static bool
cell_end(struct ck *ck, const struct xtra *x, const advfs_mcell_t *mc,
    const advfs_xtra_xt_t *xx, uint32_t n, uint32_t *end)
{
	const advfs_xtra_xt_t *yy;
	advfs_bmt_page_t pg;
	advfs_cell_ref_t c;

	*end = ADVFS_R32(xx->bsXA[n - 1U].bfPage);
	if (ADVFS_R32(xx->bsXA[n - 1U].vdBlk) == ADVFS_XTNT_TERM &&
	    ADVFS_R16(mc->nextVdIndex) == 0)
		return true;
	/* The last extent, or hole, goes on up to the next mcell */
	c.vd = ADVFS_R16(mc->nextVdIndex);
	c.page = mc->nextMCId.page;
	c.cell = mc->nextMCId.cell;
	if (c.cell >= ADVFS_BSPG_CELLS || cell_read(ck, &c, &pg) != ADVFS_E_OK)
		return false;
	mc = &pg.bsMCA[c.cell];
	yy = advfs_rec_find(mc, ADVFS_BSR_XTRA_XTNTS,
	    offsetof(advfs_xtra_xt_t, bsXA) + sizeof(yy->bsXA[0]), NULL);
	if (yy == NULL || ADVFS_R16(yy->xCnt) == 0 ||
	    ADVFS_R32(mc->tag.num) != x->num ||
	    ADVFS_R32(mc->tag.seq) != x->seq ||
	    ADVFS_R32(yy->bsXA[0].bfPage) <= *end)
		return false;
	*end = ADVFS_R32(yy->bsXA[0].bfPage);
	return true;
}

/* Whether the map has wrong blocks for a page of the mcell */
static bool
pages_wrong(struct ck *ck, const advfs_file_t *f, const struct xtra *x,
    const struct piece *piece, uint32_t npiece)
{
	uint32_t n, len, page, end, vd, blk;
	const advfs_xtra_xt_t *xx;
	advfs_bmt_page_t pg;

	if (cell_read(ck, &x->ref, &pg) != ADVFS_E_OK)
		return true;
	xx = advfs_rec_find(&pg.bsMCA[x->ref.cell], ADVFS_BSR_XTRA_XTNTS,
	    offsetof(advfs_xtra_xt_t, bsXA), &len);
	if (xx == NULL)
		return true;
	n = (len - (uint32_t)offsetof(advfs_xtra_xt_t, bsXA)) /
	    (uint32_t)sizeof(advfs_extent_t);
	if (n > ADVFS_R16(xx->xCnt))
		n = ADVFS_R16(xx->xCnt);
	if (n == 0)
		return false;
	if (!cell_end(ck, x, &pg.bsMCA[x->ref.cell], xx, n, &end) &&
	    end < f->map.npages)
		end++;
	if (end > f->map.npages)
		end = f->map.npages;
	for (page = x->page; page < end; page++) {
		if (advfs_map_find(&f->map, page, &vd, &blk) &&
		    blk_wrong(ck, piece, npiece, vd, blk))
			return true;
	}
	return false;
}

/*
 * Whether block blk2 has a copy of the metadata in blk from before a repair.  A
 * file can have such blocks in a damaged map, and gets a copy of all of them.
 * Then the repair goes on and changes a BMT page or a bitmap.
 */
static bool
meta_copy(struct ck *ck, uint32_t vd, uint32_t blk, uint32_t vd2, uint32_t blk2)
{
	const struct volst *s = vol_st(ck, vd);
	uint32_t w[ADVFS_PGSZ / 4U], w2[ADVFS_PGSZ / 4U];
	uint32_t i, same = 0, other = 0;
	advfs_bmt_page_t pg, pg2;

	if (s == NULL || blk >= s->pgs || !bit_get(s->rsv, blk) ||
	    advfs_dom_read(ck->dom, vd, blk, &pg) != ADVFS_E_OK ||
	    advfs_dom_read(ck->dom, vd2, blk2, &pg2) != ADVFS_E_OK)
		return false;
	if (advfs_bmt_page_validate(&pg) == ADVFS_E_OK &&
	    advfs_bmt_page_validate(&pg2) == ADVFS_E_OK &&
	    pg.pageId == pg2.pageId && pg.megaVersion == pg2.megaVersion)
		return true;
	/* The others do not say what they are.  Data that has nothing to do
	 * with the metadata has none of its numbers at the same place. */
	memcpy(w, &pg, sizeof(w));
	memcpy(w2, &pg2, sizeof(w2));
	for (i = 0; i < ADVFS_PGSZ / 4U; i++) {
		if (w[i] != w2[i])
			other++;
		else if (w[i] != 0)
			same++;
	}
	return same >= 16U && same / 4U > other;
}

/* Whether the map has the same data as these n extents of an mcell, which end
 * at page end */
static bool
extents_same(struct ck *ck, const advfs_file_t *f, uint32_t vd,
    const advfs_extent_t *x, uint32_t n, uint32_t end)
{
	const bool dir = ck->tag[f->tag.num].state == T_DIR;
	uint32_t i, page, next, vd2, blk, b;
	const struct volst *s;
	bool hole;

	for (i = 0; i < n; i++) {
		page = ADVFS_R32(x[i].bfPage);
		b = ADVFS_R32(x[i].vdBlk);
		hole = b == ADVFS_XTNT_TERM || b == ADVFS_PERM_HOLE_START;
		next = i + 1U < n ? ADVFS_R32(x[i + 1U].bfPage) : end;
		if (next < page || next > end)
			return false;
		for (; page < next; page++, b += !hole) {
			if (!advfs_map_find(&f->map, page, &vd2, &blk)) {
				if (!hole)
					return false;
				if (page >= f->map.npages)
					break;
				continue;
			}
			s = vol_st(ck, vd2);
			if (hole ? s == NULL || blk >= s->pgs ||
			    !bit_get(s->rsv, blk) :
			    !advfs_dom_same(ck->dom, vd2, blk, vd, b, !dir) &&
			    !meta_copy(ck, vd2, blk, vd, b))
				return false;
		}
	}
	return true;
}

/*
 * Whether the map has the same data for all pages of the mcell, only in other
 * blocks.  An interrupted separation of shared blocks leaves such an mcell: it
 * leads to the copies, but nothing leads to it yet.  The file loses nothing
 * without it.  A page of the metadata is no data of the file, so the copy has
 * a hole instead.
 *
 * The separation can also end while it frees the old mcells.  Then the next one
 * can be free or have another use, and does not tell where the last extent ends
 * (known is false).  But the first block of it that is lost would be one that is
 * allocated and that nobody has.
 */
static bool
pages_same(struct ck *ck, const advfs_file_t *f, const struct xtra *x,
    bool known)
{
	uint32_t n, len, end, b;
	const advfs_xtra_xt_t *xx;
	const struct volst *s;
	advfs_bmt_page_t pg;

	if (cell_read(ck, &x->ref, &pg) != ADVFS_E_OK)
		return false;
	xx = advfs_rec_find(&pg.bsMCA[x->ref.cell], ADVFS_BSR_XTRA_XTNTS,
	    offsetof(advfs_xtra_xt_t, bsXA), &len);
	if (xx == NULL)
		return false;
	n = (len - (uint32_t)offsetof(advfs_xtra_xt_t, bsXA)) /
	    (uint32_t)sizeof(advfs_extent_t);
	if (n > ADVFS_R16(xx->xCnt))
		n = ADVFS_R16(xx->xCnt);
	if (n == 0)
		return false;
	end = ADVFS_R32(xx->bsXA[n - 1U].bfPage);
	b = ADVFS_R32(xx->bsXA[n - 1U].vdBlk);
	s = vol_st(ck, x->ref.vd);
	if (known) {
		if (!cell_end(ck, x, &pg.bsMCA[x->ref.cell], xx, n, &end))
			return false;
	} else if (b != ADVFS_XTNT_TERM && b != ADVFS_PERM_HOLE_START) {
		if (s == NULL || s->sbm == NULL)
			return false;
		for (end++, b++; b < s->pgs && bit_get(s->sbm, b) &&
		    !bit_get(s->used, b); b++)
			end++;
	}
	return end <= f->map.npages &&
	    extents_same(ck, f, x->ref.vd, xx->bsXA, n, end);
}

/*
 * Whether the mcell is damaged, and the map has all that can be read of it.
 * The repair of such a map leaves out what is behind the damage, and if it is
 * interrupted, then the old mcell still is there.  It cannot be put back: the
 * map would only be damaged again.
 */
static bool
cell_damaged(struct ck *ck, const advfs_file_t *f, const struct xtra *x)
{
	const struct volst *s = vol_st(ck, x->ref.vd);
	bool hole, wrong, bad = false, some = false;
	uint32_t i, n, len, page, end, blk;
	const advfs_xtra_xt_t *xx;
	const advfs_mcell_t *mc;
	advfs_bmt_page_t pg;

	if (s == NULL || cell_read(ck, &x->ref, &pg) != ADVFS_E_OK)
		return false;
	mc = &pg.bsMCA[x->ref.cell];
	xx = advfs_rec_find(mc, ADVFS_BSR_XTRA_XTNTS,
	    offsetof(advfs_xtra_xt_t, bsXA), &len);
	if (xx == NULL)
		return false;
	n = (len - (uint32_t)offsetof(advfs_xtra_xt_t, bsXA)) /
	    (uint32_t)sizeof(advfs_extent_t);
	if (n > ADVFS_R16(xx->xCnt))
		n = ADVFS_R16(xx->xCnt);
	for (i = 0; i < n; i++) {
		page = ADVFS_R32(xx->bsXA[i].bfPage);
		blk = ADVFS_R32(xx->bsXA[i].vdBlk);
		hole = blk == ADVFS_XTNT_TERM || blk == ADVFS_PERM_HOLE_START;
		wrong = !hole && blk >= s->pgs;
		end = page + 1U;
		if (i + 1U < n) {
			end = ADVFS_R32(xx->bsXA[i + 1U].bfPage);
			/* Nothing behind that is in the map.  It can be this
			 * page that is damaged, or the next one, so the extent
			 * has no known end. */
			if (end <= page)
				break;
			/* If only the block is wrong, the map goes on */
			wrong = wrong || (!hole && end - page > s->pgs - blk);
			if (!hole && !wrong && i + 2U < n &&
			    ADVFS_R32(xx->bsXA[i + 2U].bfPage) <= end)
				end = page + 1U;
		} else if (!hole && ADVFS_R16(mc->nextVdIndex) == 0 &&
		    mc->nextMCId.page == 0 && mc->nextMCId.cell == 0) {
			break;
		}
		bad = bad || wrong;
		if (hole || wrong)
			continue;
		if (!extents_same(ck, f, x->ref.vd, &xx->bsXA[i], 1, end))
			return false;
		some = true;
	}
	/* If nothing can be read, the map has to end there */
	return (bad || i < n) && (some || f->map.npages ==
	    ADVFS_R32(xx->bsXA[0].bfPage));
}

/*
 * Whether the map of a directory has all blocks of the mcell, for any page.  An
 * interrupted repair that closed holes leaves mcells of the other map, with
 * other pages for the same blocks.  A directory has lost nothing then, as the
 * names in a block do not depend on its page.  Nothing tells for sure how long
 * the last extent is, as the next mcell can be free or have another use now.
 * But the first block of it that is lost would be one that nobody has.
 */
static bool
dir_whole(struct ck *ck, const advfs_file_t *f, const struct xtra *x)
{
	const advfs_xtra_xt_t *xx;
	const struct volst *s = vol_st(ck, x->ref.vd);
	uint32_t i, n, len, page, next, blk, at;
	advfs_bmt_page_t pg;

	if (ck->tag[f->tag.num].state != T_DIR || s == NULL ||
	    cell_read(ck, &x->ref, &pg) != ADVFS_E_OK)
		return false;
	xx = advfs_rec_find(&pg.bsMCA[x->ref.cell], ADVFS_BSR_XTRA_XTNTS,
	    offsetof(advfs_xtra_xt_t, bsXA), &len);
	if (xx == NULL)
		return false;
	n = (len - (uint32_t)offsetof(advfs_xtra_xt_t, bsXA)) /
	    (uint32_t)sizeof(advfs_extent_t);
	if (n > ADVFS_R16(xx->xCnt))
		n = ADVFS_R16(xx->xCnt);
	if (n == 0 || s->sbm == NULL)
		return false;
	for (i = 0; i < n; i++) {
		page = ADVFS_R32(xx->bsXA[i].bfPage);
		blk = ADVFS_R32(xx->bsXA[i].vdBlk);
		next = i + 1U < n ? ADVFS_R32(xx->bsXA[i + 1U].bfPage) :
		    page + 1U;
		if (next <= page)
			return false;
		if (blk == ADVFS_XTNT_TERM || blk == ADVFS_PERM_HOLE_START) {
			/* The extent in front of it can seem to go on here */
			if (map_bad(ck, &f->map, page, next - page))
				return false;
			continue;
		}
		for (; page < next; page++, blk++) {
			if (blk >= s->pgs ||
			    !map_has(&f->map, x->ref.vd, blk, &at))
				return false;
		}
		if (i + 1U < n)
			continue;
		while (blk < s->pgs && map_has(&f->map, x->ref.vd, blk, &at))
			blk++;
		if (blk < s->pgs && bit_get(s->sbm, blk) &&
		    !bit_get(s->used, blk))
			return false;
	}
	return true;
}

/*
 * Put an mcell back into the chain that leaves it out, behind the one with the
 * number at.  This is only right if all others stay in the chain.
 *
 * An extent has no length of its own.  If there is no hole in front of the gap,
 * the last extent there seems to go on up to the next mcell, over blocks that
 * are not the file's.  So the map can have other blocks for the pages of this
 * mcell and still be the wrong one.  But if nothing is wrong with those blocks,
 * then this mcell is an old copy, for example from before the file was moved.
 */
static int
cell_insert(struct ck *ck, const advfs_file_t *f, const struct xtra *x,
    uint32_t at, const struct piece *piece, uint32_t npiece)
{
	uint32_t i, b, vd, blk, blk2, page;
	bool other = false, wrong = false, had;
	const struct volst *s;
	const advfs_run_t *r;
	advfs_file_t g;
	int rc;

	rc = chain_link(ck, &f->map.cell[at], at == 0, &x->ref);
	if (rc != ADVFS_E_OK)
		return rc;
	rc = advfs_file_open(ck->dom, f->tag.num, &g);
	if (rc != ADVFS_E_OK)
		return rc;
	if (g.map.err != ADVFS_MAP_OK || g.map.npages < f->map.npages)
		rc = ADVFS_E_CORRUPT;
	for (i = 0; i < f->map.ncell && rc == ADVFS_E_OK; i++) {
		if (!cell_in(&f->map.cell[i], g.map.cell, g.map.ncell))
			rc = ADVFS_E_CORRUPT;
	}
	/* Nor may it take blocks that the others have, or that are free */
	for (i = 0; i < g.map.nrun && rc == ADVFS_E_OK; i++) {
		r = &g.map.run[i];
		s = vol_st(ck, r->vd);
		for (b = 0; b < r->cnt; b++) {
			page = r->page + b;
			had = advfs_map_find(&f->map, page, &vd, &blk);
			if (r->blk == ADVFS_XTNT_TERM) {
				other = other || had;
				wrong = wrong || (had && blk_wrong(ck, piece,
				    npiece, vd, blk));
				continue;
			}
			if (had && vd == r->vd && blk == r->blk + b)
				continue;
			other = other || had;
			wrong = wrong || (had && blk_wrong(ck, piece, npiece,
			    vd, blk));
			blk = r->blk + b;
			if (s == NULL || s->sbm == NULL ||
			    !bit_get(s->sbm, blk) || bit_get(s->dup, blk) ||
			    (bit_get(s->used, blk) &&
			    /* Only this file has it, and not there any more */
			    (!map_has(&f->map, r->vd, blk, &page) ||
			    (advfs_map_find(&g.map, page, &vd, &blk2) &&
			    vd == r->vd && blk2 == blk)))) {
				rc = ADVFS_E_CORRUPT;
				break;
			}
		}
	}
	if (rc == ADVFS_E_OK && other && !wrong)
		rc = ADVFS_E_CORRUPT;
	advfs_file_close(&g);
	return rc;
}

/* Where cell_insert() can put an mcell.  False: nowhere */
static bool
cell_place(struct ck *ck, const advfs_file_t *f, const struct xtra *x,
    const struct piece *piece, uint32_t npiece, uint32_t *at)
{
	uint32_t i;
	int rc;

	for (i = f->map.ncell; i-- > 0; ) {
		advfs_dom_save(ck->dom);
		rc = cell_insert(ck, f, x, i, piece, npiece);
		advfs_dom_undo(ck->dom);
		if (rc == ADVFS_E_NOMEM)
			ck->nomem = true;
		if (rc == ADVFS_E_OK || ck->nomem) {
			*at = i;
			return !ck->nomem;
		}
	}
	return false;
}

/* The next record in an mcell.  NULL at the end, and *type is ADVFS_BSR_NIL if
 * that is as it should be. */
static const uint8_t *
cell_rec(const advfs_mcell_t *mc, uint32_t *off, uint8_t *type, uint32_t *len)
{
	advfs_mcell_rec_t hdr;
	const uint8_t *rec;

	*type = ADVFS_BSR_NIL;
	if (*off + sizeof(hdr) > ADVFS_BSC_R_SZ)
		return NULL;
	rec = mc->bsMR0 + *off;
	memcpy(&hdr, rec, sizeof(hdr));
	*type = hdr.type;
	if (hdr.type == ADVFS_BSR_NIL || hdr.bCnt < sizeof(hdr) ||
	    hdr.bCnt > ADVFS_BSC_R_SZ - *off)
		return NULL;
	*off += (hdr.bCnt + 3U) & ~3U;
	*len = hdr.bCnt - (uint32_t)sizeof(hdr);
	return rec + sizeof(hdr);
}

/*
 * Whether the attribute with this head has a newer value in p, or was deleted.
 * The module links a new value and only then frees the mcells of a long old
 * one, and a crash can come in between.
 */
static bool
prop_replaced(const advfs_props_t *p, const uint8_t *rec, uint32_t len)
{
	advfs_pl_head_t h;
	uint32_t i, n;

	if (len < sizeof(h))
		return false;
	memcpy(&h, rec, sizeof(h));
	if (ADVFS_R64(h.flags) & ADVFS_PL_DELETED)
		return true;
	n = ADVFS_R32(h.namelen);
	if (n < 2U || n > len - sizeof(h))
		return false;
	for (i = 0; i < p->nprop; i++) {
		if (p->prop[i].bad == NULL && p->prop[i].namelen == n - 1U &&
		    memcmp(p->prop[i].name, rec + sizeof(h), n - 1U) == 0)
			return true;
	}
	return false;
}

/* Mcells with extended attributes of files, but in no list */
struct left {
	advfs_cell_ref_t ref;
	uint32_t	 num, seq;
};

/* The numbers of the entries in the mcell are those of attributes that were
 * replaced: their heads are in the mcells left[] with the same tag */
static bool
props_old(struct ck *ck, const struct left *left, uint32_t nleft,
    const struct left *l, const advfs_props_t *p)
{
	advfs_bmt_page_t pg, pg2;
	uint32_t i, off = 0, off2, len, num, n2;
	const uint8_t *rec, *head;
	uint8_t type, type2;
	bool found;

	if (cell_read(ck, &l->ref, &pg) != ADVFS_E_OK)
		return false;
	while ((rec = cell_rec(&pg.bsMCA[l->ref.cell], &off, &type, &len)) !=
	    NULL) {
		if (type == ADVFS_BSR_PROPLIST_HEAD) {
			if (!prop_replaced(p, rec, len))
				return false;
			continue;
		}
		if (type != ADVFS_BSR_PROPLIST_DATA ||
		    len < sizeof(advfs_pl_data_t))
			return false;
		memcpy(&num, rec, sizeof(num));
		found = false;
		for (i = 0; i < nleft && !found; i++) {
			if (left[i].num != l->num || left[i].seq != l->seq ||
			    cell_read(ck, &left[i].ref, &pg2) != ADVFS_E_OK)
				continue;
			off2 = 0;
			while (!found && (head = cell_rec(
			    &pg2.bsMCA[left[i].ref.cell], &off2, &type2,
			    &len)) != NULL) {
				if (type2 != ADVFS_BSR_PROPLIST_HEAD ||
				    len < sizeof(advfs_pl_head_t))
					continue;
				memcpy(&n2, head + offsetof(advfs_pl_head_t,
				    pl_num), sizeof(n2));
				found = n2 == num &&
				    prop_replaced(p, head, len);
			}
		}
		if (!found)
			return false;
	}
	return type == ADVFS_BSR_NIL;
}

/* Which mcells of files have something else than extents */
static struct left *
left_find(struct ck *ck, uint32_t *nleft)
{
	struct left *left = NULL, *q;
	uint32_t i, alloc = 0, listed;
	const advfs_mcell_t *mc;
	advfs_bmt_page_t pg;
	advfs_cell_ref_t c;

	*nleft = 0;
	for (i = 0; i < ck->dom->nvol; i++) {
		c.vd = ck->vol[i].vd;
		for (c.page = 0; c.page < ck->vol[i].bmt_pages; c.page++) {
			if (advfs_rsv_read(ck->dom, c.vd, ADVFS_RSV_BMT,
			    c.page, &pg) != ADVFS_E_OK ||
			    advfs_bmt_page_validate(&pg) != ADVFS_E_OK)
				continue;
			listed = free_cells(&pg);
			for (c.cell = 0; c.cell < ADVFS_BSPG_CELLS; c.cell++) {
				mc = &pg.bsMCA[c.cell];
				if ((listed & (1U << c.cell)) ||
				    !cell_of_file(ck, ADVFS_R32(mc->tag.num),
				    ADVFS_R32(mc->tag.seq), &c) ||
				    advfs_rec_find(mc, ADVFS_BSR_XTNTS,
				    sizeof(advfs_extent_rec_t), NULL) !=
				    NULL ||
				    advfs_rec_find(mc, ADVFS_BSR_XTRA_XTNTS,
				    offsetof(advfs_xtra_xt_t, bsXA), NULL) !=
				    NULL)
					continue;
				if (*nleft == alloc) {
					alloc = alloc * 2U + 16U;
					q = realloc(left, alloc * sizeof(*q));
					if (q == NULL) {
						free(left);
						ck->nomem = true;
						return NULL;
					}
					left = q;
				}
				left[*nleft].ref = c;
				left[*nleft].num = ADVFS_R32(mc->tag.num);
				left[(*nleft)++].seq = ADVFS_R32(mc->tag.seq);
			}
		}
	}
	return left;
}

/*
 * Mcells with extents of a file that are not in its map.  First those that can
 * be put back, or that nothing can be done about.  old: those whose pages the
 * map has with other blocks, so one of them is an old copy.  True if nothing
 * may be freed.
 */
static bool
check_missed(struct ck *ck, bool old, bool keep)
{
	uint32_t i, last = 0, at = 0, npiece;
	bool hole, moved, missed, place, wrong;
	const struct xtra *x;
	struct piece *piece;
	advfs_file_t f;

	for (i = 0; i < ck->nxtra && !ck->nomem; i++) {
		x = &ck->xtra[i];
		if (x->num == last || !cell_of_file(ck, x->num, x->seq,
		    &x->ref))
			continue;
		if (advfs_file_open(ck->dom, x->num, &f) != ADVFS_E_OK) {
			keep = true;
			continue;
		}
		missed = cell_missed(ck, &f, &x->ref, &hole, &moved);
		if ((missed || moved) && cell_damaged(ck, &f, x)) {
			if (!old && ck->opt->left_out != NULL)
				ck->opt->left_out(ck->opt->arg, x->num);
			if (old && prob(ck, keep ? NOFIX : RISK, "tag %u: "
			    "mcell %u.%u on volume %u is damaged, and its "
			    "extent map has all that can be read of it",
			    x->num, x->ref.page, x->ref.cell, x->ref.vd))
				done(ck, ADVFS_E_OK, "");  /* it is freed */
			else
				keep = keep || old;
			advfs_file_close(&f);
			continue;
		}
		if ((!missed && !moved) || dir_whole(ck, &f, x) ||
		    !left_pieces(ck, x, &piece, &npiece)) {
			advfs_file_close(&f);
			continue;
		}
		place = cell_place(ck, &f, x, piece, npiece, &at);
		wrong = hole ||
		    (pages_wrong(ck, &f, x, piece, npiece) &&
		    !pages_same(ck, &f, x, true) &&
		    !pages_same(ck, &f, x, false));
		/* Blocks that the file got again are nothing it has lost */
		if (!missed && !place && !wrong)
			;
		else if (old && !place && !wrong) {
			if (prob(ck, keep ? NOFIX : RISK, "tag %u: mcell %u.%u "
			    "on volume %u has other blocks for page %u than "
			    "its extent map", x->num, x->ref.page, x->ref.cell,
			    x->ref.vd, x->page))
				done(ck, ADVFS_E_OK, "");  /* it is freed */
			else
				keep = true;
		} else if (!old && (place || wrong)) {
			keep = ck->doubt = true;
			last = x->num;		/* the next round has more */
			if (ck->opt->left_out != NULL)
				ck->opt->left_out(ck->opt->arg, x->num);
			if (prob(ck, place ? map_sev(ck) : NOFIX, "tag %u: its "
			    "extent map leaves out mcell %u.%u on volume %u, "
			    "which has page %u", x->num, x->ref.page,
			    x->ref.cell, x->ref.vd, x->page))
				done(ck, cell_insert(ck, &f, x, at, piece,
				    npiece), "linking the mcell");
			else if (!place)
				ck->res->nowhere = x->num;
		}
		free(piece);
		advfs_file_close(&f);
	}
	return keep;
}

/*
 * Files with a map that can be read, but that the module does not write.  A
 * damaged entry can leave out blocks, and then they look like those that a
 * crash has left behind.  This is no error if there are none.  True if nothing
 * may be freed.
 */
static bool
check_odd(struct ck *ck)
{
	const struct volst *s;
	bool leaked = false, keep = false;
	uint32_t i, b, num;
	advfs_file_t f;
	int rc;

	for (i = 0; i < ck->dom->nvol && !leaked; i++) {
		s = &ck->vol[i];
		for (b = 0; s->sbm != NULL && b < s->pgs && !leaked; b++)
			leaked = blk_leaked(s, b);
	}
	/* Those of later rounds are from files that a repair has freed */
	if (ck->round == 1 && !leaked)
		ck->no_leaks = true;
	if (ck->no_leaks)
		return false;
	for (num = ADVFS_TAG_ROOT; leaked && num < ck->ntags; num++) {
		const struct tagst *t = &ck->tag[num];

		if (t->odd == NULL || t->deleted ||
		    (t->state != T_FILE && t->state != T_DIR))
			continue;
		if (!prob(ck, map_sev(ck), "tag %u %s, and blocks that nothing "
		    "uses can be from it", num, t->odd)) {
			keep = true;
			continue;
		}
		rc = advfs_file_open(ck->dom, num, &f);
		if (rc == ADVFS_E_OK) {
			rc = map_store(ck, &f);
			advfs_file_close(&f);
		}
		done(ck, rc, "writing the extent map");
		keep = keep || rc != ADVFS_E_OK;
	}
	return keep;
}

/*
 * What is about to be freed, but has the tag of a file that is there: one wrong
 * reference can lead around a part of the file, and all that is left makes
 * sense.  Only free what a crash can have left behind.
 */
static void
check_left(struct ck *ck)
{
	struct left *left;
	advfs_props_t p;
	advfs_file_t f;
	uint32_t i, nleft, last = 0;
	bool keep;
	int rc;

	keep = check_missed(ck, false, false);
	keep = check_missed(ck, true, keep);
	if (!keep)
		keep = check_odd(ck);

	left = left_find(ck, &nleft);
	for (i = 0; i < nleft && !ck->nomem; i++) {
		if (left[i].num == last)
			continue;
		rc = advfs_file_open(ck->dom, left[i].num, &f);
		if (rc == ADVFS_E_OK) {
			rc = advfs_props_load(ck->dom, &f, &p);
			advfs_file_close(&f);
		}
		if (rc != ADVFS_E_OK) {
			keep = true;
			continue;
		}
		if (!props_old(ck, left, nleft, &left[i], &p)) {
			last = left[i].num;
			if (prob(ck, keep ? NOFIX : RISK, "tag %u: mcell %u.%u "
			    "on volume %u has something of it, like extended "
			    "attributes, but nothing leads to it", left[i].num,
			    left[i].ref.page, left[i].ref.cell,
			    left[i].ref.vd))
				done(ck, ADVFS_E_OK, "");  /* it is freed */
			else
				keep = true;
		}
		advfs_props_free(&p);
	}
	free(left);
	ck->incomplete = ck->incomplete || keep;
}

/* ------------------------------------------------------------------ */
/* Rounds                                                             */
/* ------------------------------------------------------------------ */

static void
round_free(struct ck *ck)
{
	uint32_t i;

	for (i = 0; ck->vol != NULL && i < ck->dom->nvol; i++) {
		free(ck->vol[i].used);
		free(ck->vol[i].rsv);
		free(ck->vol[i].dup);
		free(ck->vol[i].sbm);
		free(ck->vol[i].maps);
		free(ck->vol[i].own);
		free(ck->vol[i].twice);
		free(ck->vol[i].cell);
	}
	free(ck->vol);
	free(ck->tag);
	free(ck->xtra);
	free(ck->raw);
	free(ck->stray);
	ck->stray = NULL;
	ck->nstray = ck->stray_alloc = 0;
	ck->raw = NULL;
	ck->nraw = ck->raw_alloc = 0;
	ck->xtra = NULL;
	ck->nxtra = ck->xtra_alloc = 0;
	ck->vol = NULL;
	ck->tag = NULL;
}

static bool
round_init(struct ck *ck)
{
	uint32_t i;
	size_t n;

	ck->rfixed = ck->rerr = ck->rleak = 0;
	ck->names_tries = 0;
	ck->nkinds = 0;
	ck->incomplete = ck->owners = ck->maps = false;
	ck->crowded = ck->maybe_behind = ck->doubt = ck->mixed = false;
	ck->own = OWN_NOT_YET;
	memset(ck->stake, 0xff, sizeof(ck->stake));
	ck->sbm_kept = ck->dir_gaps = false;
	memset(ck->end, 0, sizeof(ck->end));
	ck->named = N_UNKNOWN;
	ck->lost_found = ck->nbehind = 0;
	ck->res->nparts = ck->res->nstart = 0;
	ck->res->fatal = ck->res->missing_vol = false;
	ck->res->no_super = false;
	ck->res->nowhere = 0;
	ck->res->nfiles = ck->res->ndirs = ck->res->nother = 0;
	ck->res->nused = ck->res->ntotal = 0;
	ck->res->nio = 0;

	ck->ntags = ck->dom->td_pages * ADVFS_TD_TAGS_PG;
	ck->tag = calloc(ck->ntags + 1U, sizeof(*ck->tag));
	ck->vol = calloc(ck->dom->nvol, sizeof(*ck->vol));
	if (ck->tag == NULL || ck->vol == NULL)
		return false;
	for (i = 0; i < ck->dom->nvol; i++) {
		const advfs_volume_t *v = &ck->dom->vol[i];
		struct volst *s = &ck->vol[i];

		s->vd = v->vd;
		s->pgs = v->pgs;
		s->bmt_pages = v->rsv[ADVFS_RSV_BMT].npages;
		n = s->pgs / 8U + 1U;
		s->used = calloc(1, n);
		s->rsv = calloc(1, n);
		s->dup = calloc(1, n);
		s->sbm = calloc(1, n);
		s->cell = calloc(1, (size_t)s->bmt_pages *
		    ADVFS_BSPG_CELLS / 8U + 1U);
		if (s->used == NULL || s->rsv == NULL || s->dup == NULL ||
		    s->sbm == NULL || s->cell == NULL)
			return false;
		/* 0/0 ends a chain, so an added volume does not use it */
		if (s->vd != 1 && s->bmt_pages != 0)
			bit_set(s->cell, 0);
	}
	return true;
}

static void
check_round(struct ck *ck)
{
	uint32_t num;
	int rc;

	/* The repairs, or the replay, can have changed what the volumes say
	 * about themselves.  The next program looks at that again, so what it
	 * finds has to be reported here. */
	/* As long as the sizes are kept, the choice is that of the first round:
	 * a file that was repaired must not change it */
	rc = ck->round == 1 || !ck->sizes_kept ?
	    advfs_dom_identify(ck->dom) : ADVFS_E_OK;
	advfs_dom_load(ck->dom);
	if (!round_init(ck)) {
		ck->nomem = true;
		return;
	}
	if (rc != ADVFS_E_OK) {
		(void)prob(ck, NOFIX, "two volumes have the same index");
		ck->res->fatal = true;
		return;
	}
	if (ck->round == 1)
		ck->keep_sizes = ck->sizes_kept = sizes_differ(ck);
	if (!check_reserved(ck)) {
		ck->res->fatal = true;
		return;
	}
	ck->hold = ck->waits = ck->keep_sizes;
	check_vol_attr(ck);
	check_super(ck);
	ck->hold = ck->waits = false;
	ck->sizes_kept = ck->keep_sizes;
	if (ck->res->missing_vol) {
		/* What is on that volume would only be reported as damage */
		ck->res->fatal = true;
		return;
	}
	if (ck->res->fatal)
		return;
	check_roots(ck);
	/* A repair must not write to what can be the wrong disk.  -S does not
	 * write, and has to know which files lack a part. */
	if (ck->res->missing_vol && ck->opt->left_out == NULL) {
		ck->res->fatal = true;
		return;
	}
	load_sbm(ck);
	check_bmt_headers(ck);
	find_homes(ck);
	/* One can have a damaged tag.  With more it is the tag directory, and
	 * their names would be removed. */
	if (ck->nbehind > 1U) {
		(void)prob(ck, NOFIX, "the tag directory has %u tags, but "
		    "there are %u files with higher ones, like %u", ck->ntags,
		    ck->nbehind, ck->behind);
		ck->res->fatal = true;
		return;
	}
	/* Before the first repair of a directory */
	find_home_names(ck, false);
	for (num = ADVFS_TAG_FILESET; num < ck->ntags; num++)
		check_file(ck, num);
	if (ck->res->fatal)
		return;
	check_lost(ck);
	if (ck->res->fatal)
		return;
	/* Without all owners it can report too much, but that is only told */
	if (!ck->incomplete || ck->opt->left_out != NULL)
		check_left(ck);
	ck->owners = !ck->incomplete;
	/* What is wrong with the blocks of a file tells that another mcell is
	 * right, so this has to stay until that is in its place.  A directory
	 * that lacks a part, or has another one, cannot be repaired either. */
	ck->hold = ck->doubt;
	/* Before a file can get other blocks */
	if (!ck->incomplete && held_lost(ck)) {
		ck->res->fatal = true;
		return;
	}
	check_dups(ck);
	/* A repair of a directory could write to a block of another file, or
	 * close a hole whose pages are in an mcell that its map lacks */
	ck->hold = ck->doubt || ck->crowded || ck->mixed ||
	    (ck->careful && ck->incomplete);
	check_tree(ck);
	ck->hold = ck->doubt;
	if (!ck->incomplete && held_lost(ck)) {
		ck->res->fatal = true;
		return;
	}
	check_rbmt_free(ck);
	check_bmt_free(ck);
	check_tag_free(ck);
	if (ck->round == 1)
		ck->res->incomplete = ck->incomplete;
	check_sbm(ck);
	ck->hold = false;
}

/* What is only in the journal looks like damage until it is replayed */
static bool
journal_clean(advfs_dom_t *dom)
{
	advfs_jrnl_t j;
	bool clean;

	clean = advfs_jrnl_load(dom, &j, false) == ADVFS_E_OK && j.clean;
	advfs_jrnl_free(&j);
	return clean;
}

/* The end of what is in use on each volume.  A map with a damaged header can
 * stay as it is, and then only ck->raw has its blocks. */
static void
used_ends(struct ck *ck)
{
	const struct raw *r;
	const struct volst *s;
	uint32_t i, k, b;

	for (i = 0; ck->vol != NULL && i < ck->dom->nvol &&
	    i < ADVFS_MAX_VDI; i++) {
		if (ck->vol[i].used == NULL)
			continue;
		for (b = ck->vol[i].pgs; b > ck->end[i]; b--) {
			if (bit_get(ck->vol[i].used, b - 1U))
				ck->end[i] = b;
		}
	}
	for (k = 0; ck->vol != NULL && k < ck->nraw; k++) {
		r = &ck->raw[k];
		s = vol_st(ck, r->ref.vd);
		i = s == NULL ? ADVFS_MAX_VDI : (uint32_t)(s - ck->vol);
		if (i < ADVFS_MAX_VDI && r->blk + r->cnt > ck->end[i])
			ck->end[i] = r->blk + r->cnt;
	}
}

/*
 * Whether the sizes that the next run will choose after the repairs keep the
 * files as well.  They can be other ones than now.  Nothing that is in use may
 * be behind the new end of its volume, and where a file needs the smaller size,
 * there still has to be one in front of its first such block.
 */
static bool
sizes_keep(struct ck *ck)
{
	advfs_dom_t *dom = ck->dom;
	uint32_t i;

	if (dom->nvol > ADVFS_MAX_VDI)
		return false;
	for (i = 0; i < dom->nvol; i++)
		dom->vol[i].least = 0;
	if (advfs_dom_identify(dom) != ADVFS_E_OK)
		return false;
	advfs_dom_load(dom);
	for (i = 0; i < dom->nvol; i++) {
		if (ck->end[i] > dom->vol[i].pgs ||
		    (ck->stake[i] != UINT32_MAX &&
		    (!size_differs(&dom->vol[i]) ||
		    dom->vol[i].least > ck->stake[i])))
			return false;
	}
	return true;
}

static void
ck_free(struct ck *ck)
{
	free(ck->cut);
	while (ck->nfailed > 0)
		free(ck->failed[--ck->nfailed].msg);
	free(ck->failed);
	free(ck->freed);
	free(ck->claim);
	free(ck->held);
}

/*
 * Whether a map that ended too early was given more mcells, and then there were
 * blocks or mcells that nothing used, or a map was cut in front of the end of
 * its file.  So pages can be missing, and what is left over can be them.  Or two
 * files had the same block, and then one of them has lost its own.
 */
static bool
guess_lost(const struct ck *ck)
{
	return ck->guess != 0 && ck->nloose + ck->ncopied > 0 &&
	    !ck->res->fatal && !ck->res->unstable && ck->res->nio == 0;
}

void
advfs_check(advfs_dom_t *dom, const advfs_check_opt_t *opt,
    advfs_check_res_t *res)
{
	advfs_check_opt_t o = *opt;
	struct advfs_undo *start = NULL;
	uint32_t guess = 0;
	struct ck ck;
	int rc;

	/* Some of the others need the safe ones */
	o.fix_safe |= o.fix_all;
	if (o.fix_safe && !o.no_journal && !journal_clean(dom)) {
		fprintf(opt->out, "The journal was not replayed, so nothing "
		    "is repaired.\n");
		o.fix_safe = o.fix_all = false;
	}
	memset(res, 0, sizeof(*res));
	if (o.fix_all && !o.drop_parts &&
	    advfs_dom_mark(dom, &start) != ADVFS_E_OK) {
		fprintf(opt->out, "Not enough memory.\n");
		res->fatal = res->nomem = true;
		return;
	}
again:
	memset(res, 0, sizeof(*res));
	memset(&ck, 0, sizeof(ck));
	ck.dom = dom;
	ck.opt = &o;
	ck.res = res;
	ck.careful = guess != 0;
	res->guess = guess;
	for (ck.round = 1; ; ck.round++) {
		if (ck.sizes_kept && !ck.keep_sizes)
			fprintf(opt->out, "Checking again, and repairing the "
			    "sizes of the volumes.\n");
		else if (ck.round == 2)
			fprintf(opt->out, "Checking again after the "
			    "repairs.\n");
		check_round(&ck);
		used_ends(&ck);
		round_free(&ck);
		if (ck.round == 1) {
			res->nerr = ck.rerr;
			res->nleak = ck.rleak;
		}
		res->rounds = ck.round;
		res->nfixed += ck.rfixed;
		res->nleft = ck.rerr;
		res->nleak_left = ck.rleak;
		if (ck.nomem) {
			fprintf(opt->out, "Not enough memory.\n");
			res->fatal = res->nomem = true;
			break;
		}
		/* With read errors nothing may be written anyway, and the
		 * next round could miss them */
		if (res->fatal || res->nio > 0)
			break;
		/* The next run does not know which tags were freed in this
		 * one, and can keep more because of their mcells */
		if (ck.rfixed == 0 && ck.rerr > 0 && ck.nfreed > 0 &&
		    !ck.forgot && ck.round < MAX_ROUNDS) {
			ck.forgot = true;
			memset(ck.freed, 0, ck.nfreed / 8U);
			continue;
		}
		if (ck.rfixed == 0) {
			/* No file needs the smaller size, so the sizes can be
			 * repaired, too */
			if (!ck.keep_sizes || ck.maybe_behind || !o.fix_safe)
				break;
			ck.keep_sizes = false;
		}
		if (ck.round == MAX_ROUNDS) {
			res->unstable = true;
			break;
		}
	}
	if (o.fix_all && !o.drop_parts && !ck.careful && guess_lost(&ck)) {
		fprintf(opt->out, "The extent map of file %u got more "
		    "mcells, but pages of a file can still be missing.  %s, "
		    "so all of this is undone.  Checking again without "
		    "repairs of extent maps.\n", ck.guess, ck.nloose > 0 ?
		    "What nothing uses can be these pages" :
		    "Two files have the same block");
		guess = ck.guess;
		ck_free(&ck);
		rc = advfs_dom_rewind(dom, &start);
		if (rc == ADVFS_E_OK)
			rc = advfs_dom_identify(dom);
		if (rc == ADVFS_E_OK) {
			advfs_dom_load(dom);
			goto again;
		}
		fprintf(opt->out, "The volume cannot be checked again.\n");
		res->fatal = true;
		res->nomem = rc == ADVFS_E_NOMEM;
		return;
	}
	advfs_dom_unmark(&start);
	if (o.drop_parts && guess_lost(&ck))
		fprintf(opt->out, "The extent map of file %u got more "
		    "mcells, but pages of a file can still be missing.  %s.\n",
		    ck.guess, ck.nloose > 0 ?
		    "What was freed can have been these pages" :
		    "Two files had the same block, and each has a copy now");
	/* Without the tag of a file, which has a new one now, the next run or
	 * a person could no longer find out what was wrong.  But --drop-parts
	 * needs everything else to be repaired. */
	if (ck.nheld > 0 && !res->fatal && res->nleft > res->nparts) {
		fprintf(opt->out, "A file got a tag again, but not everything "
		    "can be repaired.  So all of this is undone.\n");
		res->fatal = true;
	}
	/* The repairs, and the replay, are not only in blocks of their own */
	if (ck.crowded && o.fix_all)
		res->fatal = true;
	/* With one size everywhere, the next run would free that file */
	if (ck.maybe_behind && o.fix_all && (!ck.keep_sizes ||
	    !sizes_keep(&ck)))
		res->fatal = true;
	else if (ck.maybe_behind && o.fix_all)
		fprintf(opt->out, "What the volumes say about their sizes was "
		    "not repaired: with the larger one, the next run would "
		    "free a file.\n%s", ck.sbm_kept ? "The storage bitmap was "
		    "not repaired either: it does not seem to be where the "
		    "volume says.\n" : "");
	/* Nothing is written in these cases */
	if (!res->fatal && res->nio == 0 && !res->unstable &&
	    advfs_dom_nio(dom) == 0)
		cuts_print(&ck);
	ck_free(&ck);
}
