// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_tru64_log.c -- the log of domains written by Tru64 UNIX.
 *
 * A domain that Tru64 did not unmount has its last changes only in the log.
 * They are done here in memory: a page that the log changes is pinned in the
 * cache of the metadata. Nothing is written to the volume.
 *
 * A change is a tree of subtransactions. Each writes a record when it is done,
 * with the bytes it has changed, and the last one is that of the root, at
 * level 0. If that is missing, Tru64 applies the others and then takes them
 * back with the undo functions of about 30 agents. It follows the links from
 * the last record to the ones before, and what has nothing for undo stays.
 * Some records are not on that way because others already rely on them, like a
 * new page of the BMT. So the records that are on it and have something for undo
 * are not applied here, and all others are.
 *
 * That is the same, except for a page which was already on its way to the disk:
 * what an unfinished change has done to it stays. So a file that was deleted or
 * renamed just before the crash can be missing, or its map can be shorter than
 * its size.
 *
 * What comes after the root (freeing the space of a deleted file and the like)
 * does not matter for reading.
 *
 * As in Tru64 the changes are applied in passes: the BMT of the reserved
 * files, the other reserved files, the files. A later one finds its pages with
 * the results of the one before.
 */

#include "advfs_tru64.h"
#include "advfs_t64_log.h"
#include <linux/sched/signal.h>

#define T64_LOG_WORDS		ADVFS_DATA_WORDS_PG
#define T64_LOG_HDR_WORDS	ADVFS_LOG_REC_HDR_WORDS
#define T64_LOG_MAX_REC		65536	/* words */
/* Changed pages in memory. A real log changes far fewer. */
#define T64_LOG_MAX_PINNED	65536
/* Changes at the same time. Tru64 has 100 slots for them. */
#define T64_LOG_MAX_OPEN	100
/* The most records in a page, each of them takes a number and a half bit */
#define T64_LOG_PAGE_LSNS	(2 * (T64_LOG_WORDS / \
				 (T64_LOG_HDR_WORDS + sizeof(advfs_t64_done_t) / 4)))

enum { T64_PASS_FIND = 0, T64_PASS_META = 1, T64_PASS_DATA = ADVFS_T64_PASS_DATA,
       T64_PASS_RBMT = ADVFS_T64_PASS_RBMT };

struct t64_log {
	struct super_block *sb;
	bool clean;			/* the domain was unmounted */
	bool doubt;			/* and the end can be missing */
	bool is_short;			/* the last page has lost a record */
	bool changes;			/* there is something to do again */
	advfs_log_pg_t *pg;
	u8 *state;			/* of each page, T64_LP_* */
	u32 pages;
	u32 end;			/* the last page */
	u32 newest;			/* without a look at missing ones */
	u8 *rec;			/* the current record */
	u32 bytes;
	u32 pinned;
	u32 lsn;			/* of the current record */
	struct t64_log_end *found;
	advfs_log_rec_addr_t before;	/* of the same tree, the one that undo
					 * goes on with */
	/* Trees without their root so far, and their last record */
	struct t64_tree {
		u32 id;
		u32 lsn;
		u32 page, off;
		bool undo;
	} open[T64_LOG_MAX_OPEN];
	u32 incomplete;
	struct xarray undone;		/* LSNs of records not to apply */

	/* The reserved files that are not in t64_vol */
	struct t64_map *sbm[T64_MAX_VD + 1];
	struct t64_file set_dir;

	/* The last fileset and file that were changed */
	u32 set_tag, set_seq;
	struct t64_file set;
	u32 file_set, file_tag, file_seq;
	bool file_ok;
	struct t64_file file;

	/* Only for t64_log_newer() */
	u8 *lost;			/* words of rec from damaged blocks */
	struct list_head seen;		/* struct t64_seen */
	u32 seen_count;
	bool absent;			/* a page lacks some of this record */
	bool whole;			/* nothing of it is missing */
	/* Whole records whose changes the disk has, and that it lacks. Those of
	 * "later" begin behind the first page that is missing. */
	u32 have, lack, later_have, later_lack;
	bool alone;			/* all pages there look like ours */
	bool later;			/* such a record of ours was there */
	u32 work;			/* what the search has cost */
};

/* A page that a record behind the end has changed */
struct t64_seen {
	struct list_head list;
	u32 vd, blk;
	bool maybe;			/* the disk has most of this record, */
	bool newer;			/* or of any, */
	bool sure;			/* or of one that no page lacks */
	const u8 *now;			/* after the replay */
	DECLARE_BITMAP(back, ADVFS_PGSZ);	/* bytes that would be lost */
	DECLARE_BITMAP(have, ADVFS_PGSZ);	/* bytes of a later record */
	u8 *disk;			/* before it */
};

/* More is only needed for a log that was made for that */
#define T64_NEWER_WORK		(1U << 28)
#define T64_NEWER_PAGES		4096

#define T64_LP_VALID	1
#define T64_LP_COMPLETE	2	/* else its last record was taken off */

static __le32 *t64_log_block(advfs_log_pg_t *pg, u32 i)
{
	return (__le32 *)((u8 *)pg + i * T64_BLK);
}

/* Was this block written together with the first one of the page? */
static bool t64_log_block_ok(advfs_log_pg_t *pg, u32 i)
{
	return !(le32_to_cpu(*t64_log_block(pg, i)) & 1) ==
	    !ADVFS_R16(pg->hdr.chkBit);
}

static const advfs_log_rec_hdr_t *t64_log_hdr(const advfs_log_pg_t *pg, u32 off)
{
	const advfs_log_rec_hdr_t *rh;
	u32 words;

	if (off > T64_LOG_WORDS - T64_LOG_HDR_WORDS)
		return NULL;
	rh = (const void *)&pg->data[off];
	words = ADVFS_R32(rh->wordCnt);
	if (words <= T64_LOG_HDR_WORDS || words > T64_LOG_WORDS - off)
		return NULL;
	return rh;
}

/*
 * The first word of each block has the LSN of the page, and the words that
 * belong there are in the trailer. If the last write of the page did not reach
 * all blocks, its last record can be damaged. Then the one before is the last.
 */
static u8 t64_log_fix_page(advfs_log_pg_t *pg)
{
	u32 lsn = ADVFS_R32(pg->hdr.thisPageLSN.num);
	int last = (s16)ADVFS_R16(pg->hdr.curLastRec);
	int prev = (s16)ADVFS_R16(pg->hdr.prevLastRec);
	const u32 hdr = sizeof(pg->hdr) / 4, blk = T64_BLK / 4;
	const advfs_log_rec_hdr_t *l, *p = NULL;
	u32 i, from = 1, to, torn = 0;

	if (!lsn || ADVFS_R32(pg->hdr.pgType) != ADVFS_PGT_FTXLOG ||
	    ADVFS_R32(pg->trlr.pgType) != ADVFS_PGT_FTXLOG ||
	    memcmp(&pg->hdr.dmnId, &pg->trlr.dmnId, sizeof(pg->hdr.dmnId)))
		return 0;
	if (!ADVFS_R16(pg->hdr.pgSafe))
		return T64_LP_VALID | T64_LP_COMPLETE;
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++) {
		if ((le32_to_cpu(*t64_log_block(pg, i)) & ~1U) != lsn)
			return 0;
		if (!t64_log_block_ok(pg, i))
			torn |= 1U << i;
	}
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++)
		memcpy(t64_log_block(pg, i), &pg->trlr.lsnOverwriteVal[i - 1],
		    sizeof(__le32));
	if (!torn)
		return T64_LP_VALID | T64_LP_COMPLETE;

	l = last < 0 ? NULL : t64_log_hdr(pg, last);
	if (!l)
		return 0;
	if (prev < 0) {
		/*
		 * The first block is from the first write of the page, and
		 * that one was complete. Only what came later is missing.
		 */
		prev = last;
	} else if (prev == last) {
		return 0;	/* it was the only one */
	} else {
		/* The blocks behind the record before, up to the last one */
		p = t64_log_hdr(pg, prev);
		if (!p)
			return 0;
		from = max((prev + ADVFS_R32(p->wordCnt) + hdr) / blk, 1U);
		to = min((last + ADVFS_R32(l->wordCnt) + hdr) / blk,
		    ADVFS_PGSZ_IN_BLKS - 1U);
		if (!to || !(torn & (1U << (ADVFS_PGSZ_IN_BLKS - 1) |
		    (from <= to ? GENMASK(to, from) : 0))))
			return T64_LP_VALID | T64_LP_COMPLETE;
	}
	memset(&pg->data[prev], 0, sizeof(advfs_log_rec_addr_t));
	pg->hdr.curLastRec = ADVFS_W16(prev);
	return T64_LP_VALID;
}

/* The address is 0 or -1 then, but the LSN is always 0 */
static bool t64_log_is_last(const advfs_log_rec_hdr_t *rh)
{
	return !ADVFS_R32(rh->nextRec.lsn.num);
}

/* The page has more behind the record that looks like its last one */
static bool t64_log_is_short(const advfs_log_pg_t *pg, u32 off)
{
	return (s16)ADVFS_R16(pg->hdr.curLastRec) != (int)off;
}

/*
 * Read the record at *page, *off and go to the next one. 1: that was the last
 * one. *page and *off are not valid then. log->bytes is 0 if it is not
 * complete.
 */
static int t64_log_read(struct t64_log *log, u32 *page, u32 *off)
{
	u32 words = 0, total = 0, steps = 0;

	log->bytes = 0;
	for (;;) {
		const advfs_log_rec_hdr_t *rh;
		bool more, last = false;
		u32 n;

		if (!log->state[*page])
			return -EUCLEAN;
		rh = t64_log_hdr(&log->pg[*page], *off);
		if (!rh)
			return -EUCLEAN;
		if (!steps++) {
			total = ADVFS_R32(rh->clientWordCnt);
			log->lsn = ADVFS_R32(rh->lsn.num);
			log->before = rh->prevClientRec;
		}
		n = ADVFS_R32(rh->wordCnt) - T64_LOG_HDR_WORDS;
		if (total > T64_LOG_MAX_REC || n > total - words)
			return -EUCLEAN;
		memcpy(log->rec + words * 4, rh + 1, n * 4);
		words += n;
		more = ADVFS_R32(rh->segment) & ADVFS_LOG_MORE_SEGS;

		if (!t64_log_is_last(rh)) {
			u32 next = ADVFS_R16(rh->nextRec.offset);

			if (ADVFS_R16(rh->nextRec.page) != *page || next <= *off)
				return -EUCLEAN;
			*off = next;
		} else if (*page == log->end) {
			last = true;
		} else {
			if (t64_log_is_short(&log->pg[*page], *off))
				return -EUCLEAN;
			*page = (*page + 1) % log->pages;
			*off = 0;
		}
		if (!more || last) {
			if (words == total &&
			    total * 4 >= sizeof(advfs_t64_done_t))
				log->bytes = total * 4;
			else if (!last)
				return -EUCLEAN;
			return last;
		}
	}
}

/* The start of the recovery is in the last record of a page. 1: that record is
 * not complete, and log->end is now an earlier page. */
static int t64_log_start(struct t64_log *log, u32 page, u32 *start, u32 *off,
    u32 *lsn)
{
	const advfs_log_rec_hdr_t *rh;
	const advfs_t64_done_t *done;
	u32 at = 0;

	for (;;) {
		rh = t64_log_hdr(&log->pg[page], at);
		if (!rh)
			return -EUCLEAN;
		if (t64_log_is_last(rh))
			break;
		at += ADVFS_R32(rh->wordCnt);
	}
	log->is_short |= t64_log_is_short(&log->pg[page], at);
	/* The first part of a record always has all of this */
	if (ADVFS_R32(rh->segment) & ~ADVFS_LOG_MORE_SEGS) {
		u32 first = ADVFS_R16(rh->firstSeg.page);
		u32 seg_lsn = ADVFS_R32(rh->firstSeg.lsn.num);

		if (first >= log->pages)
			return -EUCLEAN;
		rh = log->state[first] ? t64_log_hdr(&log->pg[first],
		    ADVFS_R16(rh->firstSeg.offset)) : NULL;
		if (!rh || ADVFS_R32(rh->lsn.num) != seg_lsn) {
			/* The page is from an earlier round */
			if (first == page)
				return -EUCLEAN;
			log->end = (first + log->pages - 1) % log->pages;
			return log->state[log->end] ? 1 : -EUCLEAN;
		}
	}
	if ((ADVFS_R32(rh->wordCnt) - T64_LOG_HDR_WORDS) * 4 < sizeof(*done))
		return -EUCLEAN;
	done = (const void *)(rh + 1);
	*start = ADVFS_R16(done->redo.page);
	*off = ADVFS_R16(done->redo.offset);
	*lsn = ADVFS_R32(done->redo.lsn.num);
	return *start < log->pages ? 0 : -EUCLEAN;
}

/* Go through the pages of the recovery. 1: log->end is now an earlier page */
static int t64_log_check_range(struct t64_log *log)
{
	const advfs_log_rec_hdr_t *rh;
	u32 i, page, n, off, first_lsn, lsn = 0;
	int err = t64_log_start(log, log->end, &page, &off, &first_lsn);

	if (err)
		return err;
	n = (log->end + log->pages - page) % log->pages + 1;
	for (i = 0; i < n; i++, page = (page + 1) % log->pages) {
		u32 l = ADVFS_R32(log->pg[page].hdr.thisPageLSN.num);

		if (!log->state[page] || (i ? advfs_t64_lsn_gt(lsn, l) :
		    advfs_t64_lsn_gt(first_lsn, l + T64_LOG_PAGE_LSNS))) {
			log->end = (page + log->pages - 1) % log->pages;
			return log->state[log->end] ? 1 : -EUCLEAN;
		}
		/* What is left of this one was on the disk before */
		if (!(log->state[page] & T64_LP_COMPLETE) && i < n - 1) {
			log->end = page;
			return 1;
		}
		lsn = l;
	}
	page = (log->end + log->pages - n + 1) % log->pages;
	rh = t64_log_hdr(&log->pg[page], off);
	return rh && ADVFS_R32(rh->lsn.num) == first_lsn ? 0 : -EUCLEAN;
}

/* Was no record ever written to the page? Tru64 gives all pages of a new log a
 * header and a trailer, and their number in the first word. */
static bool t64_log_blank(const struct t64_log *log, u32 page)
{
	const advfs_log_pg_t *pg = &log->pg[page];

	return !pg->hdr.thisPageLSN.num &&
	    ADVFS_R32(pg->hdr.pgType) == ADVFS_PGT_FTXLOG &&
	    ADVFS_R32(pg->trlr.pgType) == ADVFS_PGT_FTXLOG &&
	    !memcmp(&pg->hdr.dmnId, &pg->trlr.dmnId, sizeof(pg->hdr.dmnId)) &&
	    !memchr_inv(&pg->data[1], 0, sizeof(pg->data) - sizeof(pg->data[0]));
}

/*
 * Pages can reach the disk in any order. So the log ends before the first one
 * that is missing. -ENODATA if there is nothing in it.
 *
 * After an unmount all of them were there. If one is missing at the end then, it
 * can have been damaged later. The changes before it are older than what the
 * volumes have, so they must not be done again. The recovery of Tru64 does them.
 * It can also be from a crash in front of the last mount, and then the log has
 * all that was written to it.
 */
static int t64_log_find_end(struct t64_log *log)
{
	u32 i, lsn = 0, used = 0, newest;
	int err;

	log->end = U32_MAX;
	for (i = 0; i < log->pages; i++) {
		u32 l = ADVFS_R32(log->pg[i].hdr.thisPageLSN.num);

		used += l != 0;
		if (log->state[i] && (log->end == U32_MAX ||
		    advfs_t64_lsn_gt(l, lsn))) {
			log->end = i;
			lsn = l;
		}
	}
	log->found->lsn = lsn;
	/* Nothing has happened before the very first record is complete */
	if (log->end == U32_MAX) {
		if (used > 1 || (used && !log->pg[0].hdr.thisPageLSN.num))
			return -EUCLEAN;
		return -ENODATA;
	}
	newest = log->end;
	log->newest = newest;
	i = (newest + 1) % log->pages;
	log->doubt = log->clean && !log->state[i] && !t64_log_blank(log, i);
	/* The start of the recovery can be another one for another end */
	for (i = 0; i < log->pages; i++) {
		cond_resched();
		if (fatal_signal_pending(current))
			return -EINTR;
		err = t64_log_check_range(log);
		if (err < 0)
			return err;
		if (err)
			continue;
		if (log->clean && (log->is_short || log->end != newest ||
		    !(log->state[newest] & T64_LP_COMPLETE)))
			log->doubt = true;
		return 0;
	}
	return -EUCLEAN;
}

/* A page to change, by its first block. It stays in memory from now on. */
static u8 *t64_log_page(struct t64_log *log, u32 vd, u32 blk)
{
	struct t64_buf *b = t64_buf_get(t64_vol(log->sb, vd), blk);
	u8 *data;

	if (IS_ERR(b))
		return ERR_CAST(b);
	data = b->data;
	if (t64_buf_pin(b) && ++log->pinned > T64_LOG_MAX_PINNED)
		data = ERR_PTR(-EFBIG);
	t64_buf_put(b);
	return data;
}

/* Read the map of a reserved file again */
static int t64_log_remap(struct super_block *sb, u32 vd, u32 cell,
    struct t64_map *map)
{
	struct t64_map new = {};
	int err = t64_load_map(sb, true, vd, cell, &new);

	if (!err) {
		t64_map_free(map);
		*map = new;
	}
	return err;
}

/* All that is needed to find the pages of the next pass */
static int t64_log_remap_all(struct t64_log *log)
{
	struct super_block *sb = log->sb;
	bool rbmt = T64_SB(sb)->version >= T64_RBMT_VERSION;
	u32 vd, tag = -T64_SB(sb)->set_dir_tag;
	int err = 0;

	for (vd = 1; vd <= T64_MAX_VD && !err; vd++) {
		struct t64_vol *vol = t64_vol(sb, vd);

		if (!vol)
			continue;
		if (rbmt)
			err = t64_log_remap(sb, vd, T64_CELL_BMT0, &vol->rbmt);
		if (!err)
			err = t64_log_remap(sb, vd, rbmt ? T64_CELL_BMT :
			    T64_CELL_BMT0, &vol->bmt);
		if (!err)
			err = t64_log_remap(sb, vd, T64_CELL_SBM,
			    log->sbm[vd]);
	}
	if (!err)
		err = t64_log_remap(sb, tag / T64_RSVD_TAGS,
		    tag % T64_RSVD_TAGS, &log->set_dir.map);
	return err;
}

/* Where a page of a reserved file is */
static int t64_log_find_rsvd(struct t64_log *log, u32 tag, u32 page, u32 *vd,
    u32 *blk)
{
	struct super_block *sb = log->sb;
	bool rbmt = T64_SB(sb)->version >= T64_RBMT_VERSION, perm, again = false;
	u32 in = -tag / T64_RSVD_TAGS, cell = -tag % T64_RSVD_TAGS, count;
	struct t64_vol *vol = t64_vol(sb, in);
	struct t64_map *map;
	int err;

	if (cell == T64_CELL_SET_DIR) {
		if (tag != T64_SB(sb)->set_dir_tag)
			return -EUCLEAN;
		map = &log->set_dir.map;
	} else if (!vol) {
		return -EUCLEAN;
	} else if (cell == T64_CELL_BMT0) {
		map = rbmt ? &vol->rbmt : &vol->bmt;
	} else if (cell == T64_CELL_SBM) {
		map = log->sbm[in];
	} else if (rbmt && cell == T64_CELL_BMT) {
		map = &vol->bmt;
	} else {
		return -EUCLEAN;
	}
	/* The record before can have added the page to the file */
	while (!t64_map_lookup(map, page, vd, blk, &count, &perm)) {
		if (again)
			return -EUCLEAN;
		again = true;
		err = t64_log_remap(sb, in, cell, map);
		if (err)
			return err;
	}
	return 0;
}

/* Is it the mcell of this file, and are the pages of the file logged? The tag
 * directory can be older than the mcell here. */
static int t64_log_check_file(struct super_block *sb, u32 set_tag, u32 tag,
    u32 seq, u32 vd, u32 mcid)
{
	const struct t64_bf_attr *attr;
	struct t64_mcell *mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	int err;

	if (!mc)
		return -ENOMEM;
	err = t64_read_mcell(sb, false, vd, mcid, mc);
	if (!err && (le32_to_cpu(mc->tag.num) != tag ||
	    le32_to_cpu(mc->tag.seq) != seq ||
	    le32_to_cpu(mc->set_tag.num) != set_tag))
		err = -EUCLEAN;
	if (!err) {
		attr = t64_find_in_chain(sb, false, vd, mcid, T64_BSR_ATTR,
		    sizeof(*attr), NULL, mc);
		err = PTR_ERR_OR_ZERO(attr);
	}
	if (!err && !t64_is_logged(attr))
		err = -ENOENT;
	kfree(mc);
	return err;
}

/* The map of a file of a fileset, or of the tag directory of a fileset */
static int t64_log_open(struct t64_log *log, u32 set_tag, u32 tag, u32 seq,
    struct t64_file *file)
{
	struct super_block *sb = log->sb;
	bool is_set = set_tag == T64_ROOT_SET;
	u32 pages, vd, mcid;
	int err;

	if (is_set)
		err = t64_tag_pages(sb, &log->set_dir, &pages);
	else
		/* It is one of the pages that the log changes */
		err = t64_tag_pages(sb, &log->set, &pages);
	if (!err)
		err = t64_tag_lookup(sb, is_set ? &log->set_dir : &log->set,
		    pages, tag, &seq, &vd, &mcid);
	if (!err)
		err = t64_log_check_file(sb, set_tag, tag, seq, vd, mcid);
	if (!err)
		err = t64_load_map(sb, false, vd, mcid, &file->map);
	return err;
}

static bool t64_log_fatal(int err)
{
	return err == -ENOMEM || err == -EINTR || err == -EIO;
}

/* Where a page of a file is. -ENOENT: the file or the page is gone, as some
 * later change has removed it. */
static int t64_log_find_page(struct t64_log *log, const advfs_t64_redo_t *redo,
    u32 *vd, u32 *blk)
{
	u32 set_tag = ADVFS_R32(redo->set_tag.num);
	u32 set_seq = ADVFS_R32(redo->set_tag.seq);
	u32 tag = ADVFS_R32(redo->tag.num), seq = ADVFS_R32(redo->tag.seq);
	u32 count;
	int err;

	if ((s32)set_tag > 0 &&
	    (log->set_tag != set_tag || log->set_seq != set_seq)) {
		t64_file_free(&log->set);
		log->set_tag = 0;
		err = t64_log_open(log, T64_ROOT_SET, set_tag, set_seq,
		    &log->set);
		if (err)
			return t64_log_fatal(err) ? err : -ENOENT;
		log->set_tag = set_tag;
		log->set_seq = set_seq;
	} else if ((s32)set_tag <= 0 && set_tag != T64_ROOT_SET) {
		return -ENOENT;
	}
	if (!log->file_ok || log->file_set != set_tag ||
	    log->file_tag != tag || log->file_seq != seq) {
		t64_file_free(&log->file);
		log->file_ok = false;
		err = t64_log_open(log, set_tag, tag, seq, &log->file);
		if (err)
			return t64_log_fatal(err) ? err : -ENOENT;
		log->file_ok = true;
		log->file_set = set_tag;
		log->file_tag = tag;
		log->file_seq = seq;
	}
	return t64_file_lookup(&log->file, ADVFS_R32(redo->page), vd, blk,
	    &count) ? 0 : -ENOENT;
}

/* Apply the changes of a record that belong to this pass */
static int t64_log_redo(struct t64_log *log, int pass)
{
	const advfs_t64_done_t *done = (const void *)log->rec;
	u64 pos = sizeof(*done);

	pos += ALIGN((u64)ADVFS_R32(done->undo_bytes), 4);
	pos += ALIGN((u64)ADVFS_R32(done->root_done_bytes), 4);
	pos += ALIGN((u64)ADVFS_R32(done->op_redo_bytes), 4);
	if (pos > log->bytes)
		return -EUCLEAN;
	while (pos < log->bytes) {
		const advfs_t64_redo_t *redo = (const void *)(log->rec + pos);
		const advfs_t64_range_t *x = (const void *)(redo + 1);
		u32 left = log->bytes - pos, count, i, tag, vd, blk;
		u8 *page = NULL;
		int err;

		if (left < sizeof(*redo))
			return -EUCLEAN;
		count = ADVFS_R32(redo->count);
		if (count > (left - sizeof(*redo)) / sizeof(*x))
			return -EUCLEAN;
		tag = ADVFS_R32(redo->tag.num);
		if (!count) {
			/* changes nothing */
		} else if ((s32)tag < 0) {
			if (pass == T64_PASS_RBMT ? done->pass == pass :
			    pass == T64_PASS_META && done->pass != T64_PASS_RBMT) {
				err = t64_log_find_rsvd(log, tag,
				    ADVFS_R32(redo->page), &vd, &blk);
				if (err)
					return err;
				page = t64_log_page(log, vd, blk);
			}
		} else if (pass == T64_PASS_DATA && done->pass == pass) {
			err = t64_log_find_page(log, redo, &vd, &blk);
			if (!err)
				page = t64_log_page(log, vd, blk);
			else if (err != -ENOENT)
				return err;
		}
		if (IS_ERR(page))
			return PTR_ERR(page);

		pos += sizeof(*redo) + (u64)count * sizeof(*x);
		for (i = 0; i < count; i++) {
			u32 off = ADVFS_R32(x[i].off);
			u32 len = ADVFS_R32(x[i].len);

			/* With the same alignment as in the page */
			pos += off & 3;
			if (off > ADVFS_PGSZ || len > ADVFS_PGSZ - off ||
			    pos + len > log->bytes)
				return -EUCLEAN;
			if (page)
				memcpy(page + off, log->rec + pos, len);
			pos = ALIGN(pos + len, 4);
		}
	}
	return 0;
}

/*
 * Note which trees have their root. That can have work to do that begins after
 * it, such as to make a new file valid. The last root, when all of that is done,
 * is not a member of anything.
 */
static int t64_log_track(struct t64_log *log, u32 page, u32 off)
{
	const advfs_t64_done_t *done = (const void *)log->rec;
	u32 id = ADVFS_R32(done->id), i;

	if (sizeof(*done) + (u64)ADVFS_R32(done->undo_bytes) +
	    ADVFS_R32(done->root_done_bytes) + ADVFS_R32(done->op_redo_bytes) <
	    log->bytes)
		log->changes = true;
	for (i = 0; i < log->incomplete && log->open[i].id != id; i++)
		;
	if (!done->level && !done->member) {
		if (i < log->incomplete)
			log->open[i] = log->open[--log->incomplete];
		return 0;
	}
	if (i == T64_LOG_MAX_OPEN)
		return -EUCLEAN;
	if (i == log->incomplete)
		log->incomplete++;
	log->open[i] = (struct t64_tree){ id, log->lsn, page, off, done->level };
	return 0;
}

/* Go back from the last record of a tree without a root, as the undo does */
static int t64_log_undo(struct t64_log *log, const struct t64_tree *tree,
    u32 start, u32 start_lsn)
{
	const advfs_t64_done_t *done = (const void *)log->rec;
	u32 page = tree->page, off = tree->off, lsn = tree->lsn;
	/* The links of a damaged log can go round in a circle */
	u32 steps = log->pages * (ADVFS_PGSZ / sizeof(*done));
	int err;

	for (;;) {
		if (!steps--)
			return -EUCLEAN;
		cond_resched();
		if (fatal_signal_pending(current))
			return -EINTR;
		if (page >= log->pages || (page + log->pages - start) %
		    log->pages > (log->end + log->pages - start) % log->pages)
			return -EUCLEAN;
		err = t64_log_read(log, &page, &off);
		if (err < 0)
			return err;
		if (!log->bytes || log->lsn != lsn ||
		    ADVFS_R32(done->id) != tree->id)
			return -EUCLEAN;
		/* What comes after a root cannot be undone with it. A level
		 * below 0 is an undo from before the crash. */
		if (!done->level)
			return 0;
		if (done->level > 0 && done->undo_bytes) {
			err = xa_err(xa_store(&log->undone, lsn, xa_mk_value(1),
			    GFP_KERNEL));
			if (err)
				return err;
		}
		lsn = ADVFS_R32(log->before.lsn.num);
		if (!lsn || advfs_t64_lsn_gt(start_lsn, lsn))
			return 0;
		if (!advfs_t64_lsn_gt(log->lsn, lsn))
			return -EUCLEAN;
		page = ADVFS_R16(log->before.page);
		off = ADVFS_R16(log->before.offset);
	}
}

static int t64_log_pass(struct t64_log *log, int pass)
{
	const advfs_t64_done_t *done = (const void *)log->rec;
	u32 page, off, lsn, start, i, wraps = 0;
	int last, err;

	err = t64_log_start(log, log->end, &page, &off, &lsn);
	if (err)
		return err < 0 ? err : -EUCLEAN;
	start = page;
	do {
		u32 before = page, before_off = off;

		cond_resched();
		if (fatal_signal_pending(current))
			return -EINTR;
		last = t64_log_read(log, &page, &off);
		if (last < 0)
			return last;
		if (!last && page != before && page == start && wraps++)
			return -EUCLEAN;
		if (!log->bytes)
			break;		/* the end of it is missing */
		if (ADVFS_R32(done->type) != ADVFS_T64_LOG_DONE || memcmp(&done->dmn,
		    T64_SB(log->sb)->domain_id, sizeof(done->dmn)))
			return -EUCLEAN;
		log->found->last.page = ADVFS_W16(before);
		log->found->last.offset = ADVFS_W16(before_off);
		log->found->last.lsn.num = ADVFS_W32(log->lsn);
		if (pass == T64_PASS_FIND)
			err = t64_log_track(log, before, before_off);
		else if (!xa_load(&log->undone, log->lsn))
			err = t64_log_redo(log, pass);
		if (err)
			return err;
	} while (!last);
	if (pass != T64_PASS_FIND)
		return 0;
	for (i = 0; i < log->incomplete && !err; i++)
		if (log->open[i].undo)
			err = t64_log_undo(log, &log->open[i], start, lsn);
	return err;
}

static int t64_log_load(struct t64_log *log)
{
	struct super_block *sb = log->sb;
	struct t64_file file = {};
	u32 tag = -T64_SB(sb)->log_tag, i, n;
	u8 *page = NULL;
	int err;

	if ((s32)T64_SB(sb)->log_tag >= 0)
		return -EUCLEAN;
	err = t64_load_map(sb, true, tag / T64_RSVD_TAGS, tag % T64_RSVD_TAGS,
	    &file.map);
	if (err)
		return err;
	err = -EUCLEAN;
	if (!file.map.pages || file.map.pages > T64_LOG_MAX_PAGES)
		goto out;
	n = file.map.pages;
	err = -ENOMEM;
	log->pg = kvmalloc_array(n, sizeof(*log->pg), GFP_KERNEL);
	log->state = kvzalloc(n, GFP_KERNEL);
	log->rec = kvmalloc(T64_LOG_MAX_REC * 4, GFP_KERNEL);
	page = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!log->pg || !log->state || !log->rec || !page)
		goto out;
	log->pages = n;
	for (i = 0; i < n; i++) {
		u32 vd, blk, count;

		err = -EINTR;
		if (fatal_signal_pending(current))
			goto out;
		/* Not through the cache, the log is needed only once */
		err = -EUCLEAN;
		if (!t64_file_lookup(&file, i, &vd, &blk, &count))
			goto out;
		err = t64_page_copy(t64_vol(sb, vd), blk, page);
		if (err)
			goto out;
		memcpy(&log->pg[i], page, ADVFS_PGSZ);
		log->state[i] = t64_log_fix_page(&log->pg[i]);
		cond_resched();
	}
out:
	kfree(page);
	t64_file_free(&file);
	return err;
}

/* A page that one of the lost records has changed */
static struct t64_seen *t64_seen_get(struct t64_log *log, u32 vd, u32 blk)
{
	struct t64_vol *vol = t64_vol(log->sb, vd);
	struct t64_seen *s;
	int err;

	list_for_each_entry(s, &log->seen, list) {
		log->work++;
		if (s->vd == vd && s->blk == blk)
			return s;
	}
	if (log->seen_count++ == T64_NEWER_PAGES)
		return ERR_PTR(-E2BIG);
	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return ERR_PTR(-ENOMEM);
	s->disk = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	err = s->disk ? t64_bdev_read_page(vol->bdev, blk, s->disk) : -ENOMEM;
	if (err) {
		kfree(s->disk);
		kfree(s);
		return ERR_PTR(err);
	}
	s->vd = vd;
	s->blk = blk;
	/* Not there if the replay did not change it */
	s->now = t64_buf_pinned(vol, blk) ?: s->disk;
	/* The next record often has the same page */
	list_add(&s->list, &log->seen);
	return s;
}

/*
 * Compare a range of a page with what the record has for it at @pos. Of the
 * bytes that are not all the same, *back are those that the disk has and that
 * would be lost. Later records come first.
 */
static void t64_newer_range(struct t64_log *log, struct t64_seen *s, u32 off,
    u32 pos, u32 len, u32 *back, u32 *all)
{
	u32 i;

	log->work += len;
	for (i = 0; i < len; i++) {
		u8 want = log->rec[pos + i], disk = s->disk[off + i];
		u8 now = s->now[off + i];

		if (log->lost[(pos + i) / 4])
			continue;
		if (disk == want)
			__set_bit(off + i, s->have);
		else if (!test_bit(off + i, s->have))
			log->absent = true;
		if (disk == want && now != want) {
			++*back;
			__set_bit(off + i, s->back);
		}
		*all += disk != want || now != want;
	}
}

/*
 * Look for pages that have what the current record has changed, but would lose
 * it. They are t64_seen.maybe then. Its end can be missing, and some of it can
 * be damaged. A few bytes can also be the same by chance.
 */
static int t64_newer_pages(struct t64_log *log)
{
	const advfs_t64_done_t *done = (const void *)log->rec;
	u64 pos = sizeof(*done);

	pos += ALIGN((u64)ADVFS_R32(done->undo_bytes), 4);
	pos += ALIGN((u64)ADVFS_R32(done->root_done_bytes), 4);
	pos += ALIGN((u64)ADVFS_R32(done->op_redo_bytes), 4);
	while (pos + sizeof(advfs_t64_redo_t) <= log->bytes) {
		const advfs_t64_redo_t *redo = (const void *)(log->rec + pos);
		const advfs_t64_range_t *x = (const void *)(redo + 1);
		u32 count = ADVFS_R32(redo->count), i, vd, blk;
		u32 tag = ADVFS_R32(redo->tag.num), back = 0, all = 0;
		struct t64_seen *s = NULL;
		int err = -ENOENT;

		if (count > (log->bytes - pos - sizeof(*redo)) / sizeof(*x))
			break;
		pos += sizeof(*redo) + (u64)count * sizeof(*x);
		if (count && (s32)tag < 0)
			err = t64_log_find_rsvd(log, tag,
			    ADVFS_R32(redo->page), &vd, &blk);
		else if (count && done->pass == T64_PASS_DATA)
			err = t64_log_find_page(log, redo, &vd, &blk);
		if (t64_log_fatal(err))
			return err;
		/* To look for a file reads some pages, mostly from the cache */
		log->work += 512;
		/* The page can be of a file that is not there without it */
		if (!err)
			s = t64_seen_get(log, vd, blk);
		if (IS_ERR(s))
			return PTR_ERR(s);
		log->work += count;
		for (i = 0; i < count; i++) {
			u32 off = ADVFS_R32(x[i].off);
			u32 len = ADVFS_R32(x[i].len);

			pos += off & 3;
			if (off > ADVFS_PGSZ || len > ADVFS_PGSZ - off) {
				log->whole = false;
				return 0;
			}
			if (pos + len > log->bytes)
				log->whole = false;
			if (s && pos < log->bytes)
				t64_newer_range(log, s, off, pos,
				    min_t(u64, len, log->bytes - pos), &back,
				    &all);
			pos = ALIGN(pos + len, 4);
		}
		if (s && back > all / 2)
			s->maybe = true;
		if (log->work > T64_NEWER_WORK)
			return -E2BIG;
	}
	if (pos != log->bytes)
		log->whole = false;
	return 0;
}

/*
 * Can it be from advfs_t64_rec_end()? That begins each record on a page of its
 * own, and each one is a whole transaction. Tru64 fills its pages up, so most of
 * them look different.
 */
static bool t64_newer_alone(const advfs_log_pg_t *pg)
{
	return !pg->hdr.chkBit && !pg->hdr.curLastRec &&
	    ADVFS_R16(pg->hdr.prevLastRec) == 0xffff;
}

static bool t64_newer_ours(const struct t64_log *log)
{
	const advfs_t64_done_t *done = (const void *)log->rec;

	return log->alone && !log->before.lsn.num && !done->level &&
	    !done->member && !done->agent && !done->undo_bytes &&
	    !done->root_done_bytes && !done->op_redo_bytes;
}

/* Compare one record, and count it. @later: it begins behind the first page
 * that is missing. */
static int t64_newer_record(struct t64_log *log, bool later)
{
	struct t64_seen *s;
	bool have = false;
	int err;

	log->absent = false;
	log->later |= later && t64_newer_ours(log);
	err = t64_newer_pages(log);
	list_for_each_entry(s, &log->seen, list) {
		log->work++;
		have |= s->maybe;
		s->newer |= s->maybe;
		s->sure |= s->maybe && !log->absent && log->later;
		s->maybe = false;
	}
	if (log->whole && log->absent) {
		log->lack++;
		log->later_lack += later;
	} else if (log->whole && have) {
		log->have++;
		log->later_have += later;
	}
	return err ?: log->work > T64_NEWER_WORK ? -E2BIG : 0;
}

/*
 * Whether all pages count that look newer, or only those with t64_seen.sure.
 *
 * A change can put back what was there before, such as the removal of a new
 * file. Then a page that was never written looks as if it had it. A power cut
 * must not make a volume unusable, so more is needed than such a page. This
 * module waits for each record before it writes the next one. So if a record of
 * it begins behind the first page that is missing, that page was complete
 * before. Then a page counts if no page lacks what the same record changed.
 * Tru64 has several pages on their way at the same time, so there that is no
 * proof.
 *
 * The rest is the rule of is_damage() in fsck_advfs, which looks at all records
 * together. It is here so that the module never writes to a volume that
 * fsck_advfs -p refuses.
 */
static bool t64_newer_all(const struct t64_log *log)
{
	return (log->later_have && !log->later_lack) ||
	    (log->have >= 8 && log->have / 4 >= log->lack);
}

/*
 * How many of these pages are newer than the replay. A change can also put back
 * what was there before, and then a page that was never written looks as if it
 * had it. But the other changes of the replay are not on the disk then. Those
 * that are in a damaged part of the log are missing here, so it need not be
 * most of the page. In simulated crashes it was up to 27 percent.
 */
static u32 t64_newer_count(struct t64_log *log)
{
	const bool any = t64_newer_all(log);
	const struct t64_seen *s;
	u32 n = 0;

	list_for_each_entry(s, &log->seen, list) {
		u32 back = bitmap_weight(s->back, ADVFS_PGSZ), all = 0, i;

		if (!(any ? s->newer : s->sure) || !back)
			continue;
		for (i = 0; i < ADVFS_PGSZ; i++)
			all += s->disk[i] != s->now[i];
		n += back * 5 >= all * 2;
	}
	return n;
}

/*
 * Put the words back that belong in a page that is damaged. Returns the blocks
 * that do not have the LSN of most of them.
 */
static u32 t64_newer_fix(advfs_log_pg_t *pg)
{
	u32 lsn[ADVFS_PGSZ_IN_BLKS], i, k, bad = ~0U, most = 0;

	for (i = 0; i < ADVFS_PGSZ_IN_BLKS; i++)
		lsn[i] = le32_to_cpu(*t64_log_block(pg, i)) & ~1U;
	lsn[0] = ADVFS_R32(pg->hdr.thisPageLSN.num) & ~1U;
	for (i = 0; i < ADVFS_PGSZ_IN_BLKS; i++) {
		u32 n = 0, mask = 0;

		for (k = 0; k < ADVFS_PGSZ_IN_BLKS; k++) {
			if (lsn[k] == lsn[i])
				n++;
			else
				mask |= 1U << k;
		}
		if (n > most) {
			most = n;
			bad = mask;
		}
	}
	for (i = 1; i < ADVFS_PGSZ_IN_BLKS; i++)
		memcpy(t64_log_block(pg, i), &pg->trlr.lsnOverwriteVal[i - 1],
		    sizeof(__le32));
	return bad;
}

/*
 * Read a record that can be damaged, as far as it is there. Whether it begins
 * at this place and comes after the last one of the replay. @bad has the
 * damaged blocks of the pages from log->end on.
 */
static bool t64_newer_read(struct t64_log *log, const u32 *bad, u32 count,
    u32 i, u32 at)
{
	const u32 hdr = sizeof(log->pg->hdr) / 4 + T64_LOG_HDR_WORDS;
	const advfs_log_rec_hdr_t *rh;
	const advfs_t64_done_t *done;
	u32 lsn, words = 0;

	log->work++;
	rh = t64_log_hdr(&log->pg[(log->end + i) % log->pages], at);
	/* The first part of a record always has all of the header */
	if (!rh || ADVFS_R32(rh->segment) & ~ADVFS_LOG_MORE_SEGS ||
	    (ADVFS_R32(rh->wordCnt) - T64_LOG_HDR_WORDS) * 4 < sizeof(*done))
		return false;
	done = (const void *)(rh + 1);
	if (ADVFS_R32(done->type) != ADVFS_T64_LOG_DONE || memcmp(&done->dmn,
	    T64_SB(log->sb)->domain_id, sizeof(done->dmn)))
		return false;
	log->before = rh->prevClientRec;
	lsn = ADVFS_R32(rh->lsn.num);
	/* At most the records of the newest page and of the one behind it */
	if (!advfs_t64_lsn_gt(lsn, ADVFS_R32(log->found->last.lsn.num)) ||
	    advfs_t64_lsn_gt(lsn, advfs_t64_lsn_add(log->found->lsn,
	    T64_LOG_PAGE_LSNS)))
		return false;
	log->whole = true;
	for (;;) {
		u32 n = ADVFS_R32(rh->wordCnt) - T64_LOG_HDR_WORDS, k;
		u32 lost = i < count ? bad[i] : 0;

		if (n > T64_LOG_MAX_REC - words) {
			log->whole = false;
			break;
		}
		memcpy(log->rec + words * 4, rh + 1, n * 4);
		for (k = 0; k < n; k++) {
			u32 w = hdr + at + k, blk = w / (T64_BLK / 4);

			/* The last block has the first word of the others */
			log->lost[words + k] = (lost >> blk |
			    (w % (T64_BLK / 4) ? 0 :
			     lost >> (ADVFS_PGSZ_IN_BLKS - 1))) & 1;
			log->whole &= !log->lost[words + k];
		}
		words += n;
		if (!(ADVFS_R32(rh->segment) & ADVFS_LOG_MORE_SEGS))
			break;
		at = 0;
		rh = ++i < log->pages ? t64_log_hdr(&log->pg[(log->end + i) %
		    log->pages], 0) : NULL;
		/* The next page can be older, or have another record */
		if (!rh || !(ADVFS_R32(rh->segment) & ~ADVFS_LOG_MORE_SEGS)) {
			log->whole = false;
			break;
		}
		log->whole &= advfs_t64_lsn_gt(ADVFS_R32(rh->lsn.num), lsn);
	}
	log->bytes = words * 4;
	log->work += words;
	return true;
}

/*
 * A page gets to its place only after its changes are in the log. So after a
 * crash the disk has none of the changes that are behind the end of the log. If
 * it does, the log was damaged later, and the replay sets pages back. The
 * records there need not follow each other, so they are looked for everywhere.
 * What a page has cannot prove that, see t64_newer_all().
 *
 * What is damaged can hide such a change. If that is the last record, it looks
 * like a crash.
 */
static int t64_log_newer(struct t64_log *log)
{
	/* The page behind the newest one can be damaged too */
	u32 count = min((log->newest + log->pages - log->end) % log->pages + 2,
	    log->pages), i, at, lsn;
	/* The first missing record begins on the last page that counts if that
	 * is not complete, and else there or on the next one */
	const u32 behind = log->state[log->end] & T64_LP_COMPLETE ? 2 : 1;
	struct t64_seen *s, *next;
	u32 *bad;
	int err = -ENOMEM;

	INIT_LIST_HEAD(&log->seen);
	bad = kvcalloc(count, sizeof(*bad), GFP_KERNEL);
	log->lost = kvmalloc(T64_LOG_MAX_REC, GFP_KERNEL);
	if (!bad || !log->lost)
		goto out;
	/* They can be from before the last pass */
	t64_file_free(&log->set);
	log->set_tag = 0;
	log->file_ok = false;
	log->alone = true;
	for (i = 0; i < count; i++) {
		u32 page = (log->end + i) % log->pages;

		if (!log->state[page])
			bad[i] = t64_newer_fix(&log->pg[page]);
		else if (i && i < count - 1)
			log->alone &= t64_newer_alone(&log->pg[page]);
	}
	/* And those that the replay has read */
	err = t64_log_start(log, log->end, &i, &at, &lsn);
	if (err) {
		err = err < 0 ? err : -EUCLEAN;
		goto out;
	}
	for (; i != log->end; i = (i + 1) % log->pages)
		log->alone &= t64_newer_alone(&log->pg[i]);
	log->alone &= t64_newer_alone(&log->pg[i]);
	/* From the last one on, see t64_newer_range() */
	for (i = count; i-- > 0;) {
		for (at = T64_LOG_WORDS - T64_LOG_HDR_WORDS; at-- > 0;) {
			if (!t64_newer_read(log, bad, count, i, at))
				continue;
			err = t64_newer_record(log, i >= behind);
			if (err)
				goto out;
			cond_resched();
			if (fatal_signal_pending(current)) {
				err = -EINTR;
				goto out;
			}
		}
		cond_resched();
	}
	err = 0;
	log->found->newer = t64_newer_count(log);
out:
	list_for_each_entry_safe(s, next, &log->seen, list) {
		kfree(s->disk);
		kfree(s);
	}
	kvfree(log->lost);
	kvfree(bad);
	/* The replay itself is good without this */
	if (err == -E2BIG || err == -EIO) {
		log->found->unsure = true;
		err = 0;
	}
	return err;
}

/* The changes of the log are in memory then. @clean: the domain was unmounted.
 * @end is for t64_jnl_start(). */
int t64_replay(struct super_block *sb, bool clean, struct t64_log_end *end)
{
	struct t64_sb *ts = T64_SB(sb);
	struct t64_log *log = kvzalloc(sizeof(*log), GFP_KERNEL);
	u32 vd;
	int err = -ENOMEM;

	if (!log)
		return -ENOMEM;
	log->sb = sb;
	log->clean = clean;
	log->found = end;
	memset(end, 0, sizeof(*end));
	xa_init(&log->undone);
	for (vd = 1; vd <= T64_MAX_VD; vd++) {
		if (!ts->vol[vd])
			continue;
		log->sbm[vd] = kzalloc(sizeof(*log->sbm[vd]), GFP_KERNEL);
		if (!log->sbm[vd])
			goto out;
	}
	err = -EUCLEAN;
	if ((s32)ts->set_dir_tag >= 0 ||
	    !t64_vol(sb, -ts->set_dir_tag / T64_RSVD_TAGS))
		goto out;
	err = t64_log_load(log);
	if (!err)
		err = t64_log_find_end(log);
	if (err) {
		/* Nothing was ever written to it, or not all of the first page
		 * before a crash */
		if (err == -ENODATA) {
			err = 0;
			if (!t64_log_blank(log, 0))
				advfs_warn(sb, "the first page of the log is not complete, so nothing is replayed\n");
		}
		goto out;
	}
	err = t64_log_pass(log, T64_PASS_FIND);
	if (err)
		goto out;
	if (log->doubt && (log->changes || log->incomplete)) {
		advfs_warn(sb, "the end of the log is damaged. The domain was unmounted, so what is left can be older than the files, and is not replayed.\n");
		end->skipped = true;
		goto out;
	}

	err = t64_log_remap_all(log);
	if (!err && ts->version >= T64_RBMT_VERSION) {
		err = t64_log_pass(log, T64_PASS_RBMT);
		if (!err)
			err = t64_log_remap_all(log);
	}
	if (!err)
		err = t64_log_pass(log, T64_PASS_META);
	if (!err)
		err = t64_log_remap_all(log);
	if (!err)
		err = t64_log_pass(log, T64_PASS_DATA);
	if (err)
		goto out;
	end->page = log->end;
	end->incomplete = log->incomplete;
	ts->replayed = log->pinned;
	advfs_info(sb, "log replayed in memory: %u pages changed\n",
	    log->pinned);
	if (log->incomplete)
		advfs_warn(sb, "%u changes were not finished, files that were changed last can be missing or incomplete\n",
		    log->incomplete);
	/* After an unmount, see t64_log_find_end() */
	if (!clean)
		err = t64_log_newer(log);
out:
	for (vd = 1; vd <= T64_MAX_VD; vd++) {
		if (log->sbm[vd])
			t64_map_free(log->sbm[vd]);
		kfree(log->sbm[vd]);
	}
	t64_file_free(&log->set_dir);
	t64_file_free(&log->set);
	t64_file_free(&log->file);
	xa_destroy(&log->undone);
	kvfree(log->pg);
	kvfree(log->state);
	kvfree(log->rec);
	kvfree(log);
	return err;
}
