// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_tru64.c -- access to domains written by Tru64 UNIX.
 *
 * On these volumes a block number counts 512 bytes (not 8 KB), there is no
 * domain root, and several records have another layout than ours. So this is
 * a file system of its own: it shares the name, the mount options and the
 * opening of the devices with the rest of the module, and nothing else.
 *
 * On-disk versions 2 (AdvFS 1 and 2), 3 (Digital UNIX 3 and 4) and 4 (Tru64
 * UNIX 5). Version 2 only has older headers in the frag file, which are not
 * needed to read files: Tru64 itself takes such a volume for version 3, after
 * it has changed the number in the first page of each BMT. Version 1 was only
 * for field tests, and nothing says what it looks like. With the option
 * "experimental" it is read as if it were version 2, which is a guess.
 *
 * The layout is that of bs_ods.h, bs_public.h and fs_dir.h of the original
 * sources. All of it is little-endian, and all sizes are those of the Alpha.
 *
 * A domain has one or more volumes and one or more filesets. The super block
 * is for the domain. Every mount shows one fileset: its root is the root
 * directory of that fileset, and its files have a device number of their own,
 * as each fileset numbers its files from 1.
 *
 * What a file is made of:
 *  - The tag directory of the fileset maps the tag (inode number) to the
 *    primary mcell, a slot of 292 bytes in the BMT (metadata table) of a
 *    volume. More mcells are chained to it.
 *  - Mcells hold records: BSR_ATTR, BSR_XTNTS (extents), the stat data, the
 *    target of a short symlink, the property list.
 *  - The last page of a small file is a "frag": 1 to 7 KB in the frag file,
 *    which all files of the fileset share.
 *  - A clone (snapshot) shares the mcell of the original until that changes.
 *    After that its own map has the pages that were saved. All other pages
 *    are still those of the original.
 */

#include "advfs_tru64.h"
#include <linux/exportfs.h>
#include <linux/filelock.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/iomap.h>
#include <linux/pagemap.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/statfs.h>
#include <linux/unaligned.h>
#include <linux/xattr.h>

static struct kmem_cache *t64_inode_cache;

/* ------------------------------------------------------------------ */
/* Devices                                                            */
/* ------------------------------------------------------------------ */

struct t64_vol *t64_vol(struct super_block *sb, u32 vd)
{
	return vd && vd <= T64_MAX_VD ? T64_SB(sb)->vol[vd] : NULL;
}

/* ------------------------------------------------------------------ */
/* Extent maps                                                        */
/* ------------------------------------------------------------------ */

void t64_map_free(struct t64_map *map)
{
	u32 i;

	for (i = 0; i < map->stripes; i++)
		kvfree(map->stripe[i].e);
	kfree(map->stripe);
	memset(map, 0, sizeof(*map));
}

void t64_file_free(struct t64_file *file)
{
	t64_map_free(&file->map);
	if (file->orig) {
		t64_map_free(file->orig);
		kfree(file->orig);
		file->orig = NULL;
	}
}

static struct t64_list *t64_map_add_stripe(struct t64_map *map)
{
	struct t64_list *s;

	s = krealloc_array(map->stripe, map->stripes + 1, sizeof(*s),
	    GFP_KERNEL);
	if (!s)
		return NULL;
	map->stripe = s;
	memset(&s[map->stripes], 0, sizeof(*s));
	return &s[map->stripes++];
}

/* The extents of one record. They go on where those before have ended. */
static int t64_list_add(struct super_block *sb, struct t64_map *map,
    struct t64_list *s, u32 vd, const struct t64_xtnt *x, u32 n)
{
	const struct t64_vol *vol = t64_vol(sb, vd);
	u32 i;

	if (!n || !vol)
		return -EUCLEAN;
	if (s->count + n > s->alloc) {
		u32 want = max(s->alloc * 2, s->count + n);
		struct t64_ext *e;

		e = kvmalloc_array(want, sizeof(*e), GFP_KERNEL);
		if (!e)
			return -ENOMEM;
		if (s->count)
			memcpy(e, s->e, s->count * sizeof(*e));
		kvfree(s->e);
		s->e = e;
		s->alloc = want;
	}
	if (s->count) {
		if (le32_to_cpu(x[0].page) != s->e[s->count - 1].page ||
		    t64_has_blk(s->e[s->count - 1].blk))
			return -EUCLEAN;
		s->count--;
	} else if (x[0].page) {
		return -EUCLEAN;
	}
	for (i = 0; i < n; i++) {
		struct t64_ext *e = &s->e[s->count];

		e->page = le32_to_cpu(x[i].page);
		e->blk = le32_to_cpu(x[i].blk);
		e->vd = vd;
		if (i) {
			u32 pages = e->page - e[-1].page;

			if (e->page <= e[-1].page)
				return -EUCLEAN;
			if (t64_has_blk(e[-1].blk)) {
				if ((u64)e[-1].blk + (u64)pages * T64_PG_BLKS >
				    vol->blk_cnt)
					return -EUCLEAN;
				map->pages += pages;
			}
		}
		s->count++;
	}
	/* The last one has the end of the one before */
	return t64_has_blk(s->e[s->count - 1].blk) ? -EUCLEAN : 0;
}

/*
 * Where a page is. True if it has a block. *count says for how many pages
 * from this one on that is so, with the blocks in a row. A hole that the
 * clone has on purpose is told from what is not in the map by *perm.
 */
bool t64_map_lookup(const struct t64_map *map, u32 page, u32 *vd,
    u32 *blk, u32 *count, bool *perm)
{
	const struct t64_list *s;
	u32 lo, hi, left = U32_MAX;

	*perm = false;
	*count = U32_MAX - page;
	if (!map->stripes)
		return false;
	s = map->stripe;
	if (map->stripes > 1) {
		u32 row = map->stripes * map->segment;

		left = map->segment - page % map->segment;
		s += page % row / map->segment;
		page = page / row * map->segment + page % map->segment;
	}
	if (!s->count || page >= s->e[s->count - 1].page) {
		*count = min(*count, left);
		return false;
	}
	/* The last extent that starts at or before the page */
	lo = 0;
	hi = s->count - 1;
	while (hi - lo > 1) {
		u32 mid = lo + (hi - lo) / 2;

		if (s->e[mid].page <= page)
			lo = mid;
		else
			hi = mid;
	}
	*count = min(s->e[lo + 1].page - page, left);
	*perm = s->e[lo].blk == T64_PERM_HOLE;
	if (!t64_has_blk(s->e[lo].blk))
		return false;
	*vd = s->e[lo].vd;
	*blk = s->e[lo].blk + (page - s->e[lo].page) * T64_PG_BLKS;
	return true;
}

bool t64_file_lookup(const struct t64_file *file, u32 page, u32 *vd,
    u32 *blk, u32 *count)
{
	u32 ocount;
	bool perm;

	if (t64_map_lookup(&file->map, page, vd, blk, count, &perm))
		return true;
	if (perm || !file->orig || page >= file->orig_pages)
		return false;
	ocount = min(*count, file->orig_pages - page);
	if (t64_map_lookup(file->orig, page, vd, blk, count, &perm)) {
		*count = min(*count, ocount);
		return true;
	}
	*count = min(*count, ocount);
	return false;
}

/* Bytes of a file of the metadata. All of it has blocks. */
int t64_meta_read(struct super_block *sb, const struct t64_file *file,
    u64 pos, void *buf, size_t len)
{
	while (len) {
		size_t off = pos % ADVFS_PGSZ, n = min(len, ADVFS_PGSZ - off);
		u32 vd, blk, count;
		int err;

		if (pos / ADVFS_PGSZ >= U32_MAX ||
		    !t64_file_lookup(file, pos / ADVFS_PGSZ, &vd, &blk,
		    &count))
			return -EUCLEAN;
		err = t64_page_read(t64_vol(sb, vd), blk, off, buf, n);
		if (err)
			return err;
		buf += n;
		pos += n;
		len -= n;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Mcells and their records                                           */
/* ------------------------------------------------------------------ */

/*
 * The page with an mcell. @rsvd: that of a reserved file. In version 4 these are
 * in the RBMT. Page 0 has a fixed place, and what it says leads to the others.
 */
int t64_mcell_blk(struct super_block *sb, bool rsvd, u32 vd, u32 mcid,
    u32 *blk)
{
	struct t64_vol *vol = t64_vol(sb, vd);
	u32 page = mcid >> 5, count, evd;
	bool rbmt = rsvd && T64_SB(sb)->version >= T64_RBMT_VERSION;
	bool found, perm;

	if (!vol || (mcid & 31) >= T64_MCELLS)
		return -EUCLEAN;
	*blk = MSFS_RESERVED_BLKS;
	if (page || (!rsvd && T64_SB(sb)->version >= T64_RBMT_VERSION)) {
		down_read(&vol->bmt_sem);
		found = t64_map_lookup(rbmt ? &vol->rbmt : &vol->bmt, page,
		    &evd, blk, &count, &perm);
		up_read(&vol->bmt_sem);
		if (!found)
			return -EUCLEAN;
	}
	return 0;
}

int t64_read_mcell(struct super_block *sb, bool rsvd, u32 vd, u32 mcid,
    struct t64_mcell *mc)
{
	u32 blk;
	int err = t64_mcell_blk(sb, rsvd, vd, mcid, &blk);

	return err ? err : t64_page_read(t64_vol(sb, vd), blk,
	    T64_MCELL_OFF(mcid), mc, sizeof(*mc));
}

static const void *t64_find_rec(const struct t64_mcell *mc, u8 type,
    size_t min, size_t *len)
{
	size_t off = 0;

	while (off + sizeof(struct t64_rec_hdr) <= sizeof(mc->rec)) {
		const struct t64_rec_hdr *rh = (const void *)&mc->rec[off];
		size_t n = le16_to_cpu(rh->bcnt);

		if (rh->type == T64_BSR_NIL || n < sizeof(*rh) ||
		    off + n > sizeof(mc->rec))
			return NULL;
		if (rh->type == type) {
			if (n - sizeof(*rh) < min)
				return NULL;
			if (len)
				*len = n - sizeof(*rh);
			return rh + 1;
		}
		off += ALIGN(n, 4);
	}
	return NULL;
}

/* Look for a record in the mcells of a file, from @at on. That is the one with the
 * record then. -ENODATA if there is none. */
const void *t64_find_rec_at(struct super_block *sb, bool rsvd,
    struct t64_mcell_at *at, u8 type, size_t min, size_t *len,
    struct t64_mcell *mc)
{
	u32 tag = 0;
	u32 n;

	for (n = 0; at->vd && n < T64_MAX_CHAIN; n++) {
		const void *rec;
		int err = t64_read_mcell(sb, rsvd, at->vd, at->mcid, mc);

		if (err)
			return ERR_PTR(err);
		if (!n)
			tag = le32_to_cpu(mc->tag.num);
		else if (le32_to_cpu(mc->tag.num) != tag)
			return ERR_PTR(-EUCLEAN);
		rec = t64_find_rec(mc, type, min, len);
		if (rec)
			return rec;
		cond_resched();
		/* A transaction goes on, nobody could begin it again */
		if (READ_ONCE(T64_SB(sb)->bufs.writer) != current &&
		    fatal_signal_pending(current))
			return ERR_PTR(-EINTR);
		at->vd = le16_to_cpu(mc->next_vd);
		at->mcid = le32_to_cpu(mc->next_mcid);
	}
	return ERR_PTR(at->vd ? -EUCLEAN : -ENODATA);
}

const void *t64_find_in_chain(struct super_block *sb, bool rsvd, u32 vd,
    u32 mcid, u8 type, size_t min, size_t *len, struct t64_mcell *mc)
{
	struct t64_mcell_at at = { .vd = vd, .mcid = mcid };

	return t64_find_rec_at(sb, rsvd, &at, type, min, len, mc);
}

/*
 * The extent map of the file with this primary mcell. *map is empty before.
 * The maps of the metadata tables are read with this too: an mcell in a later
 * page of a table is always described by one before, so it can be read as soon
 * as it is needed.
 */
int t64_load_map(struct super_block *sb, bool rsvd, u32 vd, u32 mcid,
    struct t64_map *map)
{
	const struct t64_xtnts *xr;
	struct t64_mcell *mc;
	struct t64_list *s;
	u32 tag, type, xcnt, stalled = 0;
	int err;

	mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	if (!mc)
		return -ENOMEM;
	err = t64_read_mcell(sb, rsvd, vd, mcid, mc);
	if (err)
		goto out;
	tag = le32_to_cpu(mc->tag.num);
	xr = t64_find_rec(mc, T64_BSR_XTNTS, sizeof(*xr), NULL);
	if (!xr) {
		/* The records can also be in the next mcell */
		xr = t64_find_in_chain(sb, rsvd, vd, mcid, T64_BSR_XTNTS,
		    sizeof(*xr), NULL, mc);
		if (IS_ERR(xr)) {
			err = PTR_ERR(xr) == -ENODATA ? -EUCLEAN : PTR_ERR(xr);
			goto out;
		}
	}
	type = le32_to_cpu(xr->type);
	map->segment = le32_to_cpu(xr->segment_size);
	map->striped = type == T64_XMT_STRIPE;
	err = -EUCLEAN;
	if (type != T64_XMT_APPEND && type != T64_XMT_STRIPE)
		goto out;
	/* The map of the BMT is in use while the rest of it is read */
	if (type == T64_XMT_STRIPE && (!map->segment ||
	    map->segment > U32_MAX / T64_MAX_VD))
		goto out;
	if (le32_to_cpu(xr->blks_per_page) != T64_PG_BLKS)
		goto out;

	/* In version 3 only the reserved files have extents here. The others
	 * always have the first ones in a shadow record. */
	s = NULL;
	if (type == T64_XMT_APPEND &&
	    (rsvd || T64_SB(sb)->version >= T64_RBMT_VERSION)) {
		xcnt = le16_to_cpu(xr->xcnt);
		/* The record of the boot blocks has room for more than two */
		if (xcnt > ARRAY_SIZE(xr->x) &&
		    !t64_find_rec(mc, T64_BSR_XTNTS, offsetof(struct t64_xtnts,
		    x) + xcnt * sizeof(xr->x[0]), NULL))
			goto out;
		s = t64_map_add_stripe(map);
		if (!s) {
			err = -ENOMEM;
			goto out;
		}
		err = t64_list_add(sb, map, s, vd, xr->x, xcnt);
		if (err)
			goto out;
	}

	vd = le32_to_cpu(xr->chain_vd);
	mcid = le32_to_cpu(xr->chain_mcid);
	while (vd) {
		const struct t64_shadow_xtnts *sr;
		const struct t64_xtra_xtnts *er;
		const struct t64_xtnt *x;

		cond_resched();
		err = -EINTR;
		if (fatal_signal_pending(current))
			goto out;
		err = t64_read_mcell(sb, rsvd, vd, mcid, mc);
		if (err)
			goto out;
		err = -EUCLEAN;
		if (le32_to_cpu(mc->tag.num) != tag)
			goto out;
		sr = t64_find_rec(mc, T64_BSR_SHADOW_XTNTS,
		    offsetof(struct t64_shadow_xtnts, x), NULL);
		er = t64_find_rec(mc, T64_BSR_XTRA_XTNTS,
		    offsetof(struct t64_xtra_xtnts, x), NULL);
		if (sr) {
			/* A new stripe, or the only one */
			if (s && type != T64_XMT_STRIPE)
				goto out;
			xcnt = le16_to_cpu(sr->xcnt);
			x = sr->x;
			if (!t64_find_rec(mc, T64_BSR_SHADOW_XTNTS,
			    offsetof(struct t64_shadow_xtnts, x) + xcnt * sizeof(*x), NULL))
				goto out;
			if (map->stripes >= T64_MAX_VD)
				goto out;
			s = t64_map_add_stripe(map);
			if (!s) {
				err = -ENOMEM;
				goto out;
			}
		} else if (er && s) {
			xcnt = le16_to_cpu(er->xcnt);
			x = er->x;
			if (!t64_find_rec(mc, T64_BSR_XTRA_XTNTS,
			    offsetof(struct t64_xtra_xtnts, x) +
			    xcnt * sizeof(*x), NULL))
				goto out;
		} else {
			goto out;
		}
		/* A chain that is a loop does not get any further */
		if (xcnt > 1)
			stalled = 0;
		else if (++stalled > T64_MAX_VD)
			goto out;
		err = t64_list_add(sb, map, s, vd, x, xcnt);
		if (err)
			goto out;
		vd = le16_to_cpu(mc->next_vd);
		mcid = le32_to_cpu(mc->next_mcid);
	}
	err = 0;
out:
	kfree(mc);
	if (err)
		t64_map_free(map);
	return err;
}

/* ------------------------------------------------------------------ */
/* Files                                                              */
/* ------------------------------------------------------------------ */

/* The primary mcell of a tag. *seq is 0 for any, and is set to what it is. */
int t64_tag_lookup(struct super_block *sb, const struct t64_file *dir,
    u32 pages, u32 tag, u32 *seq, u32 *vd, u32 *mcid)
{
	struct t64_mcell *mc;
	struct t64_tagmap tm;
	int err;

	if (!tag || tag / T64_TAGS_PG >= pages)
		return -ENOENT;
	err = t64_meta_read(sb, dir, (u64)(tag / T64_TAGS_PG) * ADVFS_PGSZ +
	    sizeof(struct t64_tagdir_hdr) + tag % T64_TAGS_PG * sizeof(tm),
	    &tm, sizeof(tm));
	if (err)
		return err;
	if (!(le16_to_cpu(tm.seq) & T64_TD_IN_USE) ||
	    (*seq && *seq != le16_to_cpu(tm.seq)))
		return -ENOENT;
	*seq = le16_to_cpu(tm.seq);
	*vd = le16_to_cpu(tm.vd);
	*mcid = le32_to_cpu(tm.mcid);

	/* A damaged entry must not lead to another file */
	mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	if (!mc)
		return -ENOMEM;
	err = t64_read_mcell(sb, false, *vd, *mcid, mc);
	if (!err && le32_to_cpu(mc->tag.num) != tag)
		err = -EUCLEAN;
	kfree(mc);
	return err;
}

/* Does Tru64 log the changes of the data of this file? */
bool t64_is_logged(const struct t64_bf_attr *attr)
{
	u32 safety = le32_to_cpu(attr->data_safety);

	return safety == T64_SAFETY_AGENT || safety == T64_SAFETY_TEMPORARY;
}

/* The map of a file of a fileset, with that of the original for a clone */
static int t64_open_file(struct super_block *sb, struct t64_set *set, u32 tag,
    u32 seq, u32 vd, u32 mcid, struct t64_file *file, bool *logged,
    bool deleting)
{
	const struct t64_bf_attr *attr;
	struct t64_mcell *mc;
	bool clone, out_of_sync;
	int err;

	mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	if (!mc)
		return -ENOMEM;
	attr = t64_find_in_chain(sb, false, vd, mcid, T64_BSR_ATTR,
	    sizeof(*attr), NULL, mc);
	if (IS_ERR(attr)) {
		err = PTR_ERR(attr) == -ENODATA ? -EUCLEAN : PTR_ERR(attr);
		goto out;
	}
	err = -EUCLEAN;
	if (le32_to_cpu(attr->pg_blks) != T64_PG_BLKS)
		goto out;
	/* The original of a file in a clone can be deleted, but not yet gone.
	 * A new file gets valid after the root of its transaction. The replay
	 * does not do that. */
	err = -ESTALE;
	if (le32_to_cpu(attr->state) != T64_BSRA_VALID && !set->orig &&
	    !(T64_SB(sb)->replayed &&
	      le32_to_cpu(attr->state) == T64_BSRA_CREATING) &&
	    !(deleting && le32_to_cpu(attr->state) == T64_BSRA_DELETING))
		goto out;
	if (logged)
		*logged = t64_is_logged(attr);
	clone = set->orig && attr->clone_id;
	out_of_sync = clone && attr->out_of_sync;
	file->orig_pages = le32_to_cpu(attr->max_clone_pgs);
	err = t64_load_map(sb, false, vd, mcid, &file->map);
	if (err || !clone)
		goto out;

	/* Without an error, the original would give what it has there now */
	if (T64_SB(sb)->cuts_unknown || xa_load(&set->cut, tag)) {
		pr_err_ratelimited("file %u of clone %s is incomplete, a truncate of the original was not finished\n",
		    sb->s_id, tag, set->name);
		err = -EIO;
		goto out;
	}
	if (out_of_sync) {
		/* There was no room to save a page before it was changed */
		pr_err_ratelimited("file %u of clone %s is incomplete\n",
		    sb->s_id, tag, set->name);
		err = -EIO;
		goto out;
	}
	err = t64_tag_lookup(sb, &set->orig->tagdir, set->orig->tag_pages, tag,
	    &seq, &vd, &mcid);
	if (err == -ENOENT) {		/* it is gone, the clone has all */
		err = 0;
		goto out;
	}
	if (err)
		goto out;
	file->orig = kzalloc(sizeof(*file->orig), GFP_KERNEL);
	err = file->orig ? t64_load_map(sb, false, vd, mcid, file->orig) :
	    -ENOMEM;
out:
	kfree(mc);
	if (err)
		t64_file_free(file);
	return err;
}

/* t64_file_lookup() for the map of an inode, which can change */
bool t64_lookup_block(struct t64_inode *ti, u32 page, u32 *vd, u32 *blk,
    u32 *count)
{
	bool found;

	down_read(&ti->map_sem);
	found = t64_file_lookup(&ti->file, page, vd, blk, count);
	up_read(&ti->map_sem);
	return found;
}

/*
 * Blocks for a write to a hole. The new ones are cleared where the file has
 * something, so what the write leaves of them can be read from the volume.
 */
static int t64_fill_hole(struct inode *inode, loff_t pos, loff_t length,
    u32 count)
{
	u32 page = pos >> ADVFS_PGSHIFT;
	u64 want = DIV_ROUND_UP_ULL(pos + length, ADVFS_PGSZ) - page;

	return t64_fill(inode, page, min_t(u64, want, count), pos);
}

/* What the mapping of a block depends on, see advfs_iomap_valid() */
static u64 t64_map_cookie(const struct t64_inode *ti)
{
	return (u64)smp_load_acquire(&ti->uw.gen) << 32 | READ_ONCE(ti->cuts);
}

static bool t64_iomap_valid(struct inode *inode, const struct iomap *iomap)
{
	return iomap->validity_cookie == t64_map_cookie(T64_I(inode));
}

const struct iomap_write_ops t64_write_ops = {
	.iomap_valid = t64_iomap_valid,
};

/* With IOMAP_REPORT it is where the blocks are, whatever they have in them */
int t64_iomap_begin(struct inode *inode, loff_t pos, loff_t length,
    unsigned int flags, struct iomap *iomap, struct iomap *srcmap)
{
	struct super_block *sb = inode->i_sb;
	struct t64_inode *ti = T64_I(inode);
	u32 page = pos >> ADVFS_PGSHIFT;
	u32 vd, blk, count, frag_kb = t64_frag_size(ti);

	if (t64_is_shutdown(sb))
		return -EIO;
	if (pos >= sb->s_maxbytes)
		return -EFBIG;
	if (frag_kb && page == ti->frag_page &&
	    (flags & (IOMAP_WRITE | IOMAP_ZERO))) {
		int err = t64_fill(inode, page, 1, pos);

		if (err)
			return err;
		frag_kb = t64_frag_size(ti);
		if (frag_kb)
			return -EUCLEAN;
	}
	iomap->validity_cookie = t64_map_cookie(ti);
	iomap->bdev = sb->s_bdev;
	iomap->type = IOMAP_HOLE;
	iomap->addr = IOMAP_NULL_ADDR;

	if (frag_kb && page == ti->frag_page) {
		u32 kb = (pos & (ADVFS_PGSZ - 1)) / 1024;
		u32 slot = ti->frag + kb;

		iomap->offset = (loff_t)page * ADVFS_PGSZ + kb * 1024;
		if (kb >= frag_kb) {
			iomap->length = (8 - kb) * 1024;
			return 0;
		}
		/* A frag can go on in the next page of the frag file */
		iomap->length = min(frag_kb - kb, 8 - slot % 8) * 1024;
		if (!t64_file_lookup(&ti->set->frags, slot / 8, &vd, &blk,
		    &count)) {
			advfs_corrupt(sb, "file %lu: no frag %u\n",
			    (unsigned long)inode->i_ino, ti->frag);
			return -EUCLEAN;
		}
		iomap->addr = (u64)blk * T64_BLK + slot % 8 * 1024;
	} else {
		bool mapped = t64_lookup_block(ti, page, &vd, &blk, &count);

		if (!mapped && (flags & (IOMAP_WRITE | IOMAP_ZERO)) ==
		    IOMAP_WRITE) {
			int err;

			err = t64_fill_hole(inode, pos, length, count);
			if (err)
				return err;
			mapped = t64_lookup_block(ti, page, &vd, &blk, &count);
			if (WARN_ON_ONCE(!mapped))
				return -EIO;
		}

		/* Up to the frag at most */
		if (frag_kb && page < ti->frag_page)
			count = min_t(u32, count, ti->frag_page - page);
		iomap->offset = (loff_t)page * ADVFS_PGSZ;
		iomap->length = (u64)count * ADVFS_PGSZ;
		if (!mapped)
			return 0;
		iomap->addr = (u64)blk * T64_BLK;
	}
	iomap->type = IOMAP_MAPPED;
	iomap->bdev = t64_vol(sb, vd)->bdev;
	/* An O_DSYNC write can need the log too: the blocks can be new, also from
	 * a write before. So its data are not enough. */
	if ((flags & (IOMAP_WRITE | IOMAP_DIRECT)) ==
	    (IOMAP_WRITE | IOMAP_DIRECT))
		iomap->flags |= IOMAP_F_DIRTY;
	if (!(flags & IOMAP_REPORT))
		advfs_uw_trim(inode, &ti->uw, pos, flags, iomap);
	return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
DEFINE_IOMAP_ITER_NEXT(t64_iomap_next, t64_iomap_begin);
#else
const struct iomap_ops t64_iomap_ops = {
	.iomap_begin = t64_iomap_begin,
};
#endif

int t64_read_folio(struct file *file, struct folio *folio)
{
	return advfs_iomap_read_folio(folio, T64_IOMAP);
}

void t64_readahead(struct readahead_control *rac)
{
	advfs_iomap_readahead(rac, T64_IOMAP,
	    T64_SB(rac->mapping->host->i_sb)->vol_count > 1);
}

static const struct address_space_operations t64_aops = {
	.read_folio	= t64_read_folio,
	.readahead	= t64_readahead,
	.release_folio	= iomap_release_folio,
	.invalidate_folio = iomap_invalidate_folio,
	.migrate_folio	= filemap_migrate_folio,
	.is_partially_uptodate = iomap_is_partially_uptodate,
};

/* A folio of a file whose changes are in the log, or see t64_split_frag() */
static int t64_parts_read_folio(struct file *file, struct folio *folio)
{
	struct inode *inode = folio->mapping->host;
	struct super_block *sb = inode->i_sb;
	struct t64_inode *ti = T64_I(inode);
	loff_t pos = folio_pos(folio);
	size_t done = 0;
	void *buf;
	int err = 0;

	buf = kmalloc(1024, GFP_KERNEL);
	if (!buf)
		err = -ENOMEM;
	/* 1 KB is the smallest part that can be somewhere else, in a frag */
	for (; !err && done < folio_size(folio); done += 1024, pos += 1024) {
		u32 page = pos >> ADVFS_PGSHIFT, off = pos & (ADVFS_PGSZ - 1);
		const struct t64_file *from = &ti->file;
		u32 vd, blk, count;

		if (ti->frag_kb && page == ti->frag_page) {
			u32 slot = ti->frag + off / 1024;

			from = off / 1024 < ti->frag_kb ? &ti->set->frags :
			    NULL;
			page = slot / 8;
			off = slot % 8 * 1024;
		}
		if (from && t64_file_lookup(from, page, &vd, &blk, &count))
			err = t64_page_read(t64_vol(sb, vd), blk, off, buf,
			    1024);
		else if (from == &ti->set->frags)
			err = -EUCLEAN;
		else
			memset(buf, 0, 1024);
		if (!err)
			memcpy_to_folio(folio, done, buf, 1024);
	}
	kfree(buf);
	/* What is behind the end of the file can be seen with mmap */
	pos = i_size_read(inode);
	if (!err && pos < folio_pos(folio) + folio_size(folio))
		folio_zero_segment(folio, pos > folio_pos(folio) ?
		    offset_in_folio(folio, pos) : 0, folio_size(folio));
	folio_end_read(folio, !err);
	return err;
}

static const struct address_space_operations t64_parts_aops = {
	.read_folio	= t64_parts_read_folio,
	.migrate_folio	= filemap_migrate_folio,
};

loff_t t64_llseek(struct file *file, loff_t offset, int whence)
{
	struct inode *inode = file->f_mapping->host;

	switch (whence) {
	case SEEK_HOLE:
		offset = iomap_seek_hole(inode, offset, T64_IOMAP);
		break;
	case SEEK_DATA:
		offset = iomap_seek_data(inode, offset, T64_IOMAP);
		break;
	default:
		return generic_file_llseek(file, offset, whence);
	}
	if (offset < 0)
		return offset;
	return vfs_setpos(file, offset, inode->i_sb->s_maxbytes);
}

static int t64_fiemap(struct inode *inode, struct fiemap_extent_info *info,
    u64 start, u64 len)
{
	return iomap_fiemap(inode, info, start, len, T64_IOMAP);
}

/* Does direct I/O get what is on the volume, and is that all there is to it?
 * Tru64 logs what it writes to a fragment. On a read-only mount only the memory
 * can have that. */
static bool t64_can_dio(struct inode *inode)
{
	const struct t64_inode *ti = T64_I(inode);

	return S_ISREG(inode->i_mode) && !ti->logged && !ti->doubtful &&
	    !t64_is_quota(ti) &&
	    !(T64_SB(inode->i_sb)->replayed && ti->frag_kb);
}

int t64_getattr(advfs_idmap_t *idmap, const struct path *path,
    struct kstat *stat, u32 request_mask, unsigned int flags)
{
	struct inode *inode = d_inode(path->dentry);

	generic_fillattr(idmap, request_mask, inode, stat);
	generic_fill_statx_attr(inode, stat);
	stat->attributes_mask |= STATX_ATTR_NODUMP;
	if (READ_ONCE(T64_I(inode)->flags) & ADVFS_UF_NODUMP)
		stat->attributes |= STATX_ATTR_NODUMP;
	stat->dev = T64_I(inode)->set->dev;
	stat->blksize = ADVFS_PGSZ;
	if (!(request_mask & STATX_DIOALIGN) || !S_ISREG(inode->i_mode))
		return 0;
	/* For a file that cannot do it, both stay 0 */
	stat->result_mask |= STATX_DIOALIGN;
	if (t64_can_dio(inode)) {
		const struct t64_sb *ts = T64_SB(inode->i_sb);
		u32 vd;

		/* The file can be on any of the volumes */
		for (vd = 1; vd <= T64_MAX_VD; vd++) {
			struct block_device *bdev = ts->vol[vd] ?
			    ts->vol[vd]->bdev : NULL;

			if (!bdev)
				continue;
			stat->dio_mem_align = max(stat->dio_mem_align,
			    bdev_dma_alignment(bdev) + 1);
			stat->dio_offset_align = max(stat->dio_offset_align,
			    bdev_logical_block_size(bdev));
		}
	}
	return 0;
}

int t64_file_open(struct inode *inode, struct file *file)
{
	if (t64_is_shutdown(inode->i_sb))
		return -EIO;
	if (t64_can_dio(inode))
		file->f_mode |= FMODE_CAN_ODIRECT;
	return generic_file_open(inode, file);
}

/* @size: that of the file, which ends with a whole block, if it is read so far */
static ssize_t t64_dio_read_blocks(struct kiocb *iocb, struct iov_iter *to,
    loff_t size)
{
	size_t behind = 0;
	ssize_t ret;

	if (iov_iter_count(to) > size - iocb->ki_pos) {
		behind = iov_iter_count(to) - (size - iocb->ki_pos);
		iov_iter_truncate(to, size - iocb->ki_pos);
	}
	ret = iomap_dio_rw(iocb, to, T64_IOMAP, NULL, 0, NULL, 0);
	iov_iter_reexpand(to, iov_iter_count(to) + behind);
	return ret;
}

static ssize_t t64_dio_read(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	ssize_t ret = -ENOTBLK;
	loff_t size;

	if (!iov_iter_count(to))
		return 0;
	file_accessed(iocb->ki_filp);
	/* Who takes blocks away has the lock, and waits for those that have
	 * begun */
	inode_lock_shared(inode);
	size = i_size_read(inode);
	/* Tru64 can have left anything behind the end of a file. It would get
	 * into the buffer, behind the bytes that are reported. */
	if (iocb->ki_pos >= size)
		ret = 0;
	else if (iocb->ki_pos + (loff_t)iov_iter_count(to) <=
	    round_down(size, i_blocksize(inode)) ||
	    IS_ALIGNED(size, i_blocksize(inode)))
		ret = t64_dio_read_blocks(iocb, to, size);
	inode_unlock_shared(inode);
	return ret == -ENOTBLK ? filemap_read(iocb, to, 0) : ret;
}

ssize_t t64_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	if (t64_is_shutdown(file_inode(iocb->ki_filp)->i_sb))
		return -EIO;
	if (iocb->ki_flags & IOCB_DIRECT)
		return t64_dio_read(iocb, to);
	return generic_file_read_iter(iocb, to);
}

ssize_t t64_splice_read(struct file *in, loff_t *ppos,
    struct pipe_inode_info *pipe, size_t len, unsigned int flags)
{
	if (t64_is_shutdown(file_inode(in)->i_sb))
		return -EIO;
	return filemap_splice_read(in, ppos, pipe, len, flags);
}

/* Stop all changes, as if the power had failed. Also called when the device goes
 * away. See advfs_shutdown(). */
static void t64_shutdown(struct super_block *sb)
{
	t64_jnl_shutdown(sb);
	if (!xchg(&T64_SB(sb)->shutdown, true)) {
		advfs_info(sb, "shut down, unmount it\n");
		advfs_report_error(sb, -ESHUTDOWN);
	}
}

/* See advfs_ioctl_goingdown() */
static long t64_ioctl_goingdown(struct super_block *sb, u32 __user *arg)
{
	u32 mode;
	int err;

	if (get_user(mode, arg))
		return -EFAULT;
	/* It cannot be frozen any more */
	if (mode <= ADVFS_GOING_NOLOGFLUSH && t64_is_shutdown(sb))
		return 0;
	switch (mode) {
	case ADVFS_GOING_DEFAULT:
		err = bdev_freeze(sb->s_bdev);
		if (err)
			return err;
		t64_shutdown(sb);
		return bdev_thaw(sb->s_bdev);
	case ADVFS_GOING_LOGFLUSH:
		down_read(&sb->s_umount);
		sync_inodes_sb(sb);
		up_read(&sb->s_umount);
		if (T64_SB(sb)->jnl)
			t64_jnl_sync(sb);
		fallthrough;
	case ADVFS_GOING_NOLOGFLUSH:
		t64_shutdown(sb);
		return 0;
	default:
		return -EINVAL;
	}
}

long t64_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	if (cmd != ADVFS_IOC_GOINGDOWN)
		return -ENOTTY;
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	return t64_ioctl_goingdown(file_inode(file)->i_sb,
	    (u32 __user *)arg);
}

static const struct file_operations t64_file_fops = {
	.open		= t64_file_open,
	.llseek		= t64_llseek,
	.read_iter	= t64_read_iter,
	.mmap		= generic_file_readonly_mmap,
	.splice_read	= t64_splice_read,
	.setlease	= generic_setlease,
	.unlocked_ioctl	= t64_ioctl,
	.compat_ioctl	= t64_ioctl,
};

static const struct inode_operations t64_file_iops = {
	.getattr	= t64_getattr,
	.setattr	= t64_setattr,
	.listxattr	= t64_listxattr,
	.fiemap		= t64_fiemap,
	.fileattr_get	= t64_fileattr_get,
	.fileattr_set	= t64_fileattr_set,
};

static const struct inode_operations t64_fast_symlink_iops = {
	.getattr	= t64_getattr,
	.setattr	= t64_setattr,
	.get_link	= simple_get_link,
};

static const struct inode_operations t64_symlink_iops = {
	.getattr	= t64_getattr,
	.setattr	= t64_setattr,
	.get_link	= page_get_link,
};

static const struct inode_operations t64_special_iops = {
	.getattr	= t64_getattr,
	.setattr	= t64_setattr,
};

/* ------------------------------------------------------------------ */
/* Directories                                                        */
/* ------------------------------------------------------------------ */

/* A page of a directory. Directories have no frag. */
int t64_dir_page(struct inode *dir, u32 page, void *buf)
{
	u32 vd, blk, count;

	if (!t64_lookup_block(T64_I(dir), page, &vd, &blk, &count))
		return -EUCLEAN;
	return t64_page_read(t64_vol(dir->i_sb, vd), blk, 0, buf, ADVFS_PGSZ);
}

/*
 * The next entry in use at *off or behind it, NULL if the page has no more.
 * *off is where it is. No entry crosses a border of 512 bytes. So after a
 * damaged one it goes on at the next border, as Tru64 does.
 */
static const struct t64_dirent *t64_next_dirent(struct inode *dir,
    const void *buf, u32 *off, struct t64_tag *tag)
{
	const struct t64_dir_end *end = buf + ADVFS_PGSZ - sizeof(*end);
	u32 last = min_t(u32, le32_to_cpu(end->last),
	    ADVFS_PGSZ - sizeof(*end) - sizeof(struct t64_dirent));

	while (*off <= last) {
		const struct t64_dirent *de = buf + *off;
		u32 room = 512 - *off % 512;
		u32 size, len, need;

		if (room < sizeof(*de)) {
			*off += room;
			continue;
		}
		size = le16_to_cpu(de->size);
		if (size > room || size % 4 || size < sizeof(*de) + 4) {
			advfs_corrupt(dir->i_sb, "directory %lu: bad entry size %u\n",
			    (unsigned long)dir->i_ino, size);
			*off += room;
			continue;
		}
		if (de->tag) {
			len = le16_to_cpu(de->namelen);
			need = sizeof(*de) + ALIGN_DOWN(len, 4) + 4;
			if (len && len <= NAME_MAX &&
			    need + sizeof(*tag) <= size &&
			    !memchr(de->name, 0, len) &&
			    !memchr(de->name, '/', len)) {
				memcpy(tag, (const void *)de + need,
				    sizeof(*tag));
				if (tag->num == de->tag)
					return de;
			}
			advfs_corrupt(dir->i_sb, "directory %lu: bad entry at %u\n",
			    (unsigned long)dir->i_ino, *off);
		}
		*off += size;
	}
	return NULL;
}

static int t64_iterate(struct file *file, struct dir_context *ctx)
{
	struct inode *dir = file_inode(file);
	void *buf;
	int err = 0;

	if (t64_is_shutdown(dir->i_sb))
		return -EIO;
	if (ctx->pos < 0 || ctx->pos & 3)
		return -EINVAL;
	buf = kvmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	while (ctx->pos < i_size_read(dir)) {
		u64 page = ctx->pos / ADVFS_PGSZ;
		u32 want = ctx->pos % ADVFS_PGSZ, off = want & ~511;
		const struct t64_dirent *de;
		struct t64_tag tag;

		if (fatal_signal_pending(current)) {
			err = -EINTR;
			break;
		}
		err = t64_dir_page(dir, page, buf);
		if (err)
			break;
		/* The position can come from the user. Entries are found from
		 * the start of the 512 bytes. */
		while ((de = t64_next_dirent(dir, buf, &off, &tag))) {
			if (off >= want) {
				ctx->pos = page * ADVFS_PGSZ + off;
				if (!dir_emit(ctx, de->name,
				    le16_to_cpu(de->namelen),
				    le32_to_cpu(de->tag), DT_UNKNOWN))
					goto out;
			}
			off += le16_to_cpu(de->size);
		}
		ctx->pos = (page + 1) * ADVFS_PGSZ;
		cond_resched();
	}
out:
	kvfree(buf);
	return err;
}

/* -ENOENT: there is no such name */
static int t64_find_name(struct inode *dir, const char *name, u32 len,
    struct t64_tag *tag)
{
	u64 page, pages;
	void *buf;
	int err;

	if (t64_is_shutdown(dir->i_sb))
		return -EIO;
	buf = kvmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	pages = DIV_ROUND_UP_ULL(i_size_read(dir), ADVFS_PGSZ);
	for (page = 0; page < pages; page++) {
		const struct t64_dirent *de;
		u32 off = 0;

		err = fatal_signal_pending(current) ? -EINTR :
		    t64_dir_page(dir, page, buf);
		if (err)
			goto out;
		while ((de = t64_next_dirent(dir, buf, &off, tag))) {
			if (le16_to_cpu(de->namelen) == len &&
			    !memcmp(de->name, name, len))
				goto out;
			off += le16_to_cpu(de->size);
		}
		cond_resched();
	}
	err = -ENOENT;
out:
	kvfree(buf);
	return err;
}

/* The file with this name, or NULL */
static struct inode *t64_named(struct inode *dir, const char *name, u32 len)
{
	struct inode *inode;
	struct t64_tag tag;
	int err = t64_find_name(dir, name, len, &tag);

	if (err)
		return err == -ENOENT ? NULL : ERR_PTR(err);
	inode = t64_iget(dir->i_sb, T64_I(dir)->set, le32_to_cpu(tag.num),
	    le32_to_cpu(tag.seq));
	if (IS_ERR(inode) && PTR_ERR(inode) == -ENOENT) {
		advfs_corrupt(dir->i_sb, "directory %lu: %*pE does not exist\n",
		    (unsigned long)dir->i_ino, (int)len, name);
		return ERR_PTR(-EUCLEAN);
	}
	return inode;
}

struct dentry *t64_lookup(struct inode *dir, struct dentry *dentry,
    unsigned int flags)
{
	if (dentry->d_name.len > NAME_MAX)
		return ERR_PTR(-ENAMETOOLONG);
	return d_splice_alias(t64_named(dir, dentry->d_name.name,
	    dentry->d_name.len), dentry);
}

static const struct file_operations t64_dir_fops = {
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
	.iterate_shared	= t64_iterate,
	.fsync		= t64_fsync,
	.setlease	= generic_setlease,
	.unlocked_ioctl	= t64_ioctl,
	.compat_ioctl	= t64_ioctl,
};

static const struct inode_operations t64_dir_iops = {
	.lookup		= t64_lookup,
	.fileattr_get	= t64_fileattr_get,
	.fileattr_set	= t64_fileattr_set,
	.getattr	= t64_getattr,
	.setattr	= t64_setattr,
	.listxattr	= t64_listxattr,
};

/* ------------------------------------------------------------------ */
/* Inodes                                                             */
/* ------------------------------------------------------------------ */

struct t64_key {
	struct t64_set *set;
	u32 tag;
};

static int t64_iget_test(struct inode *inode, void *data)
{
	const struct t64_key *key = data;

	return inode->i_ino == key->tag && T64_I(inode)->set == key->set;
}

static int t64_iget_set(struct inode *inode, void *data)
{
	const struct t64_key *key = data;

	inode->i_ino = key->tag;
	T64_I(inode)->set = key->set;
	return 0;
}

/*
 * Can one block have parts of a frag from two volumes? Before 6.19 iomap adds
 * the second part to the bio of the first one if the sector fits, without a
 * look at the device. So such a file is read in small parts.
 */
static bool t64_split_frag(const struct t64_inode *ti)
{
	return LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0) && ti->frag_kb &&
	    T64_SB(ti->vfs_inode.i_sb)->vol_count > 1 &&
	    ti->frag % 8 + ti->frag_kb > 8;
}

int t64_fill_inode(struct inode *inode, u32 vd, u32 mcid)
{
	struct super_block *sb = inode->i_sb;
	struct t64_inode *ti = T64_I(inode);
	const struct t64_stat *st;
	struct t64_mcell *mc;
	const char *target;
	size_t len;
	u32 nlink, rdev;
	u64 size;
	int err;

	mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	if (!mc)
		return -ENOMEM;
	st = t64_find_in_chain(sb, false, vd, mcid, T64_BMTR_FS_STAT,
	    sizeof(*st), NULL, mc);
	if (IS_ERR(st)) {
		err = PTR_ERR(st) == -ENODATA ? -EUCLEAN : PTR_ERR(st);
		goto out;
	}
	err = -EUCLEAN;
	size = get_unaligned_le64(&st->size);
	if (size > sb->s_maxbytes)
		goto out;
	inode->i_mode = le32_to_cpu(st->mode);
	i_uid_write(inode, le32_to_cpu(st->uid));
	i_gid_write(inode, le32_to_cpu(st->gid));
	i_size_write(inode, size);
	ti->uw.safe_size = size;
	ti->stored_size = size;
	nlink = le32_to_cpu(st->nlink);
	if (T64_SB(sb)->version < T64_RBMT_VERSION)
		nlink &= 0xffff;
	set_nlink(inode, nlink);
	/* These are nanoseconds, unlike what the names say */
	inode_set_atime(inode, (s32)le32_to_cpu(st->atime),
	    le32_to_cpu(st->uatime) % NSEC_PER_SEC);
	inode_set_mtime(inode, (s32)le32_to_cpu(st->mtime),
	    le32_to_cpu(st->umtime) % NSEC_PER_SEC);
	inode_set_ctime(inode, (s32)le32_to_cpu(st->ctime),
	    le32_to_cpu(st->uctime) % NSEC_PER_SEC);
	ti->flags = le32_to_cpu(st->flags);
	/* Nothing could take them from other files, nor from a quota file */
	if ((S_ISREG(inode->i_mode) || S_ISDIR(inode->i_mode)) &&
	    !t64_is_quota(ti))
		advfs_set_inode_flags(inode, ti->flags);
	rdev = le32_to_cpu(st->rdev);
	ti->vd = vd;
	ti->mcid = mcid;
	ti->frag = le32_to_cpu(st->frag);
	ti->frag_kb = le32_to_cpu(st->frag_type);
	ti->frag_page = le32_to_cpu(st->frag_page);
	st = NULL;

	err = t64_open_file(sb, ti->set, inode->i_ino, inode->i_generation, vd,
	    mcid, &ti->file, &ti->logged, ti->deleting);
	if (err)
		goto out;
	err = -EUCLEAN;
	if (ti->frag_kb && (ti->frag_kb > 7 || !ti->set->has_frags ||
	    ti->frag > U32_MAX - 8 || S_ISDIR(inode->i_mode)))
		goto out;
	inode_set_bytes(inode, ti->file.map.pages * ADVFS_PGSZ +
	    ti->frag_kb * 1024);

	/* Its blocks can be given to another file too */
	ti->doubtful = T64_SB(sb)->jnl &&
	    !t64_all_used(t64_vol(sb, 1), &ti->file.map);
	if (ti->doubtful)
		advfs_warn(sb, "file %lu of %s has blocks that are free in the bitmap, it cannot be changed\n",
		    (unsigned long)inode->i_ino, ti->set->name);
	err = 0;
	inode->i_mapping->a_ops = (T64_SB(sb)->replayed &&
	    (ti->logged || ti->frag_kb)) ||
	    t64_split_frag(ti) ? &t64_parts_aops : &t64_aops;
	switch (inode->i_mode & S_IFMT) {
	case S_IFREG:
		inode->i_op = &t64_file_iops;
		inode->i_fop = T64_SB(sb)->jnl ? &t64_rw_file_fops :
		    &t64_file_fops;
		if (T64_SB(sb)->jnl && t64_is_quota(ti))
			inode->i_fop = &t64_quota_fops;
		if (!t64_can_overwrite(ti))
			break;
		inode->i_mapping->a_ops = &t64_rw_aops;
		err = t64_check_data(sb, &ti->file.map);
		break;
	case S_IFDIR:
		inode->i_op = T64_SB(sb)->jnl ? &t64_rw_dir_iops : &t64_dir_iops;
		inode->i_fop = &t64_dir_fops;
		target = t64_find_in_chain(sb, false, vd, mcid,
		    T64_BMTR_DIR_INDEX, 0, NULL, mc);
		ti->indexed = PTR_ERR(target) != -ENODATA;
		if (IS_ERR(target) && ti->indexed)
			err = PTR_ERR(target);
		break;
	case S_IFLNK:
		target = t64_find_in_chain(sb, false, vd, mcid,
		    T64_BMTR_FS_DATA, 1, &len, mc);
		if (!IS_ERR(target)) {
			char *link = kmemdup_nul(target,
			    min_t(u64, len, size), GFP_KERNEL);

			if (!link) {
				err = -ENOMEM;
				break;
			}
			inode->i_link = link;
			inode->i_op = &t64_fast_symlink_iops;
		} else if (PTR_ERR(target) == -ENODATA) {
			inode->i_op = &t64_symlink_iops;
			inode_nohighmem(inode);
		} else {
			err = PTR_ERR(target);
		}
		break;
	case S_IFCHR:
	case S_IFBLK:
	case S_IFIFO:
	case S_IFSOCK:
		inode->i_op = &t64_special_iops;
		/* 12 bits for the major number and 20 for the minor one, see
		 * bs_bfset_get_dev() of HP. Without anything in the upper half
		 * it is an old number with 8 bits for each, or major 0. */
		init_special_inode(inode, inode->i_mode, rdev >> 16 ?
		    MKDEV(rdev >> 20, rdev & 0xfffff) :
		    MKDEV(rdev >> 8, rdev & 0xff));
		break;
	default:
		err = -EUCLEAN;
	}
out:
	kfree(mc);
	return err;
}

static int t64_set_lookup(struct super_block *sb, struct t64_set *set,
    u32 tag, u32 *seq, u32 *vd, u32 *mcid)
{
	unsigned int nofs;
	int err;

	/* What it needs memory for may not wait for a transaction */
	nofs = memalloc_nofs_save();
	down_read(&T64_SB(sb)->tags_sem);
	err = t64_tag_lookup(sb, &set->tagdir, set->tag_pages, tag, seq, vd,
	    mcid);
	up_read(&T64_SB(sb)->tags_sem);
	memalloc_nofs_restore(nofs);
	return err;
}

struct inode *t64_iget(struct super_block *sb, struct t64_set *set,
    u32 tag, u32 seq)
{
	struct t64_key key = { .set = set, .tag = tag };
	struct inode *inode;
	u32 vd, mcid;
	int err;

	err = t64_set_lookup(sb, set, tag, &seq, &vd, &mcid);
	if (err == -EUCLEAN)
		advfs_corrupt(sb, "file %u of %s is damaged\n", tag, set->name);
	if (err)
		return ERR_PTR(err);
	inode = iget5_locked(sb, tag, t64_iget_test, t64_iget_set, &key);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!advfs_inode_is_new(inode))
		return inode;
	inode->i_generation = seq;
	err = t64_fill_inode(inode, vd, mcid);
	if (err) {
		if (err == -EUCLEAN)
			advfs_corrupt(sb, "file %u of %s is damaged\n", tag,
			    set->name);
		iget_failed(inode);
		return ERR_PTR(err);
	}
	unlock_new_inode(inode);
	return inode;
}

/* A new file has got this tag. The inode is locked until the file is complete. */
int t64_hash_new(struct inode *inode, u32 tag, u32 seq)
{
	struct t64_key key = { .set = T64_I(inode)->set, .tag = tag };

	inode->i_ino = tag;
	inode->i_generation = seq;
	return insert_inode_locked4(inode, tag, t64_iget_test, &key);
}

/* ------------------------------------------------------------------ */
/* File handles, for NFS and open_by_handle_at()                      */
/* ------------------------------------------------------------------ */

/* A domain has several filesets with the same tags, so a handle names both */
#define T64_FH		0xa1		/* fileset and file, a tag for each */
#define T64_FH_PARENT	0xa2		/* and the directory */
#define T64_FH_LEN	4		/* in units of 4 bytes */
#define T64_FH_PARENT_LEN 6

static int t64_encode_fh(struct inode *inode, __u32 *fh, int *max_len,
    struct inode *parent)
{
	const int len = parent ? T64_FH_PARENT_LEN : T64_FH_LEN;
	const struct t64_set *set = T64_I(inode)->set;
	bool fits = *max_len >= len;

	*max_len = len;
	if (!fits)
		return FILEID_INVALID;
	fh[0] = set->tag;
	fh[1] = set->tag_seq;
	fh[2] = inode->i_ino;
	fh[3] = inode->i_generation;
	if (!parent)
		return T64_FH;
	fh[4] = parent->i_ino;
	fh[5] = parent->i_generation;
	return T64_FH_PARENT;
}

/*
 * A handle can be of any file: one that is gone, one without a name that is
 * still open, or one that no name leads to, like the index of a directory. So
 * nothing here is damage of the volume.
 */
static struct inode *t64_fh_inode(struct super_block *sb, struct t64_set *set,
    u32 tag, u32 seq)
{
	struct t64_key key = { .set = set, .tag = tag };
	struct inode *inode;
	u32 vd, mcid;
	int err;

	if (!tag || !seq)
		return ERR_PTR(-ESTALE);
	inode = ilookup5(sb, tag, t64_iget_test, &key);
	if (!inode) {
		/* Not in the hash for a tag that has no file */
		err = t64_set_lookup(sb, set, tag, &seq, &vd, &mcid);
		if (err)
			return ERR_PTR(err == -ENOMEM ? err : -ESTALE);
		inode = iget5_locked(sb, tag, t64_iget_test, t64_iget_set,
		    &key);
		/* Or this file is being made right now. nfsd tells the client
		 * to try again. */
		if (!inode)
			return ERR_PTR(-ENOMEM);
		if (advfs_inode_is_new(inode)) {
			/* It can have been deleted until now. From here on
			 * that waits for this inode. */
			inode->i_generation = seq;
			err = t64_set_lookup(sb, set, tag, &seq, &vd, &mcid);
			if (!err)
				err = t64_fill_inode(inode, vd, mcid);
			if (err) {
				iget_failed(inode);
				return ERR_PTR(err == -EUCLEAN ||
				    err == -ENOENT ? -ESTALE : err);
			}
			unlock_new_inode(inode);
		}
	}
	if (is_bad_inode(inode) || inode->i_generation != seq) {
		iput(inode);
		return ERR_PTR(-ESTALE);
	}
	return inode;
}

static struct dentry *t64_fh_dentry(struct super_block *sb, const __u32 *fh,
    const __u32 *file)
{
	struct t64_sb *ts = T64_SB(sb);
	u32 i;

	if (t64_is_shutdown(sb))
		return ERR_PTR(-EIO);
	for (i = 0; i < ts->set_count; i++) {
		struct t64_set *set = &ts->sets[i];

		if (set->tag == fh[0] && set->tag_seq == fh[1] && !set->bad)
			return d_obtain_alias(t64_fh_inode(sb, set, file[0],
			    file[1]));
	}
	return ERR_PTR(-ESTALE);
}

static struct dentry *t64_fh_to_dentry(struct super_block *sb, struct fid *fid,
    int fh_len, int fh_type)
{
	if (fh_len < T64_FH_LEN || (fh_type != T64_FH &&
	    fh_type != T64_FH_PARENT))
		return NULL;
	return t64_fh_dentry(sb, fid->raw, fid->raw + 2);
}

static struct dentry *t64_fh_to_parent(struct super_block *sb, struct fid *fid,
    int fh_len, int fh_type)
{
	if (fh_len < T64_FH_PARENT_LEN || fh_type != T64_FH_PARENT)
		return NULL;
	return t64_fh_dentry(sb, fid->raw, fid->raw + 4);
}

static struct dentry *t64_get_parent(struct dentry *child)
{
	struct inode *dir = d_inode(child);
	struct t64_tag tag;
	int err;

	/* The root of a fileset that is not mounted */
	if (dir->i_ino == T64_I(dir)->set->root_tag)
		return ERR_PTR(-ESTALE);
	err = t64_find_name(dir, "..", 2, &tag);
	if (err)
		return ERR_PTR(err == -ENOENT ? -ESTALE : err);
	/* Both can have been removed since the handle was looked up */
	return d_obtain_alias(t64_fh_inode(dir->i_sb, T64_I(dir)->set,
	    le32_to_cpu(tag.num), le32_to_cpu(tag.seq)));
}

/* What nfsd has told a client must survive a crash */
static int t64_commit_metadata(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	int err, ret;

	if (!T64_SB(sb)->jnl)
		return 0;
	err = sync_inode_metadata(inode, 1);
	ret = t64_jnl_sync(sb);
	return err ? err : ret;
}

static const struct export_operations t64_export_ops = {
	.encode_fh	= t64_encode_fh,
	.fh_to_dentry	= t64_fh_to_dentry,
	.fh_to_parent	= t64_fh_to_parent,
	.get_parent	= t64_get_parent,
	.commit_metadata = t64_commit_metadata,
};

static struct inode *t64_alloc_inode(struct super_block *sb)
{
	struct t64_inode *ti;

	ti = alloc_inode_sb(sb, t64_inode_cache, GFP_KERNEL);
	if (!ti)
		return NULL;
	memset(&ti->file, 0, sizeof(ti->file));
	ti->set = NULL;
	ti->frag_kb = 0;
	ti->logged = false;
	ti->doubtful = false;
	ti->indexed = false;
	ti->deleting = false;
	ti->slot_page = 0;
	ti->cuts = 0;
	advfs_uw_init_inode(&ti->uw);
	ti->size_cuts = 0;
	ti->skips = 0;
	ti->stored_size = 0;
	ti->flags = 0;
	return &ti->vfs_inode;
}

static void t64_evict_inode(struct inode *inode)
{
	truncate_inode_pages_final(&inode->i_data);
	advfs_uw_cut(inode, &T64_I(inode)->uw, 0);
	if (T64_I(inode)->deleting)
		t64_delete_inode(inode);
	clear_inode(inode);
	t64_file_free(&T64_I(inode)->file);
}

static void t64_free_inode(struct inode *inode)
{
	if (S_ISLNK(inode->i_mode))
		kfree(inode->i_link);
	kmem_cache_free(t64_inode_cache, T64_I(inode));
}

static void t64_init_once(void *p)
{
	struct t64_inode *ti = p;

	mutex_init(&ti->map_lock);
	init_rwsem(&ti->map_sem);
	init_rwsem(&ti->attr_sem);
	inode_init_once(&ti->vfs_inode);
}

/* ------------------------------------------------------------------ */
/* Super block                                                        */
/* ------------------------------------------------------------------ */

/* Free space is only in the bitmaps, a bit for each cluster */
static int t64_count_free(struct super_block *sb, u64 *res)
{
	struct t64_sb *ts = T64_SB(sb);
	__le32 *buf;
	int err = 0;
	u32 vd;

	*res = 0;
	buf = kvmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	for (vd = 1; vd <= T64_MAX_VD && !err; vd++) {
		const struct t64_vol *vol = ts->vol[vd];
		struct t64_file sbm = {};
		u32 bits, used = 0, done = 0, page;

		if (!vol)
			continue;
		bits = vol->blk_cnt / vol->cluster;
		err = t64_load_map(sb, true, vd, T64_CELL_SBM, &sbm.map);
		/* Each page starts with two words that are no bits */
		for (page = 0; !err && done < bits; page++) {
			u32 i;

			if (fatal_signal_pending(current)) {
				err = -EINTR;
				break;
			}
			err = t64_meta_read(sb, &sbm, (u64)page * ADVFS_PGSZ,
			    buf, ADVFS_PGSZ);
			for (i = 2; !err && i < ADVFS_PGSZ / 4 && done < bits;
			    i++) {
				u32 w = le32_to_cpu(buf[i]);

				if (bits - done < 32)
					w &= (1U << (bits - done)) - 1;
				used += hweight32(w);
				done += min(32U, bits - done);
			}
			cond_resched();
		}
		t64_map_free(&sbm.map);
		*res += (u64)(bits - used) * vol->cluster * T64_BLK;
	}
	kvfree(buf);
	return err;
}

static int t64_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct super_block *sb = dentry->d_sb;
	struct t64_sb *ts = T64_SB(sb);
	u64 blks = 0, avail;
	u32 idle, some;
	u32 vd;
	int err = 0;

	mutex_lock(&ts->free_lock);
	if (ts->jnl) {
		t64_count_idle(t64_vol(sb, 1), &idle, &some);
		ts->free = (u64)idle * ADVFS_PGSZ;
	} else if (!ts->free_known) {
		err = t64_count_free(sb, &ts->free);
		/* Damaged bitmaps are no reason not to show the rest */
		if (err != -EINTR && err != -ENOMEM) {
			if (err)
				ts->free = 0;
			ts->free_known = true;
			err = 0;
		}
	}
	avail = ts->jnl ? some : ts->free / ADVFS_PGSZ;
	mutex_unlock(&ts->free_lock);
	if (err)
		return err;
	for (vd = 1; vd <= T64_MAX_VD; vd++)
		blks += ts->vol[vd] ? ts->vol[vd]->blk_cnt : 0;
	buf->f_type = sb->s_magic;
	buf->f_bsize = ADVFS_PGSZ;
	buf->f_blocks = blks / T64_PG_BLKS;
	buf->f_bfree = ts->free / ADVFS_PGSZ;
	buf->f_bavail = avail;
	buf->f_namelen = NAME_MAX;
	buf->f_fsid = u64_to_fsid(huge_encode_dev(
	    T64_I(d_inode(dentry))->set->dev));
	return 0;
}

static int t64_show_options(struct seq_file *m, struct dentry *root)
{
	const struct t64_sb *ts = T64_SB(root->d_sb);

	seq_show_option(m, "fileset", T64_I(d_inode(root))->set->name);
	if (ts->norecovery)
		seq_puts(m, ",norecovery");
	if (ts->experimental)
		seq_puts(m, ",experimental");
	if (ts->jnl)
		seq_puts(m, ",tru64_write");
	if (ts->volume_paths)
		seq_show_option(m, "volumes", ts->volume_paths);
	return 0;
}

static const struct super_operations t64_sops = {
	.alloc_inode	= t64_alloc_inode,
	.free_inode	= t64_free_inode,
	.write_inode	= t64_write_inode,
	.evict_inode	= t64_evict_inode,
	.put_super	= t64_stop_writing,
	.sync_fs	= t64_sync_fs,
	.freeze_fs	= t64_freeze_fs,
	.statfs		= t64_statfs,
	.show_options	= t64_show_options,
	.shutdown	= t64_shutdown,
};

bool advfs_tru64_sb(struct super_block *sb)
{
	return sb->s_op == &t64_sops;
}

/* Tru64 raises version 2 to 3, one volume of a domain after the other */
static u32 t64_raised(u32 version)
{
	return version == T64_KNOWN_VERSION ? T64_FRAGS_VERSION : version;
}

/*
 * What a volume says about itself and the domain, which is in the records of
 * the first reserved file. Takes over *file if there is no error.
 */
static int t64_add_volume(struct super_block *sb, struct block_device *bdev,
    struct file *file)
{
	struct t64_sb *ts = T64_SB(sb);
	const struct t64_dmn_mattr *ma;
	const struct t64_dmn_attr *da;
	const struct t64_vd_attr *va;
	const struct t64_bmt_page_hdr *hdr;
	struct t64_mcell *mc;
	struct t64_vol *vol;
	u8 *page;
	__le32 magic;
	u32 vd, version;
	int err;

	mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	page = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	vol = kzalloc(sizeof(*vol), GFP_KERNEL);
	err = -ENOMEM;
	if (!mc || !page || !vol)
		goto fail;
	xa_init(&vol->bufs);
	vol->all_bufs = &ts->bufs;
	init_rwsem(&vol->bmt_sem);
	mutex_init(&vol->space_lock);
	/* All reads go around the page cache of the device */
	err = sync_blockdev(bdev);
	if (!err)
		err = t64_bdev_read_page(bdev, MSFS_FAKE_SB_BLK, page);
	if (err)
		goto fail;
	memcpy(&magic, page + MSFS_MAGIC_OFFSET, sizeof(magic));
	err = t64_bdev_read_page(bdev, MSFS_RESERVED_BLKS, page);
	if (err)
		goto fail;
	hdr = (const void *)page;
	version = le32_to_cpu(hdr->id_version) >> 27;
	if (le32_to_cpu(magic) != MSFS_MAGIC || version < T64_FIRST_VERSION ||
	    version > T64_LAST_VERSION ||
	    (ts->vol_count && t64_raised(version) != t64_raised(ts->version))) {
		advfs_err(sb, "%pg: no volume of this domain, or an unknown version (%u)\n",
		    bdev, version);
		err = -EINVAL;
		goto fail;
	}
	if (version < T64_KNOWN_VERSION && !ts->experimental) {
		advfs_err(sb, "%pg: Tru64 volume of version %u, whose layout is not known. The mount option experimental reads it with the layout of version 2, which is a guess.\n",
		    bdev, version);
		err = -EINVAL;
		goto fail;
	}
	/* There can be both 2 and 3 */
	ts->version = max(ts->version, version);

	/* The first mcell leads to the one with the attributes of the volume,
	 * and so has the number of the volume */
	memcpy(mc, page + sizeof(*hdr) + T64_CELL_BMT0 * sizeof(*mc),
	    sizeof(*mc));
	vd = le16_to_cpu(mc->next_vd);
	err = -EUCLEAN;
	if (!vd || vd > T64_MAX_VD)
		goto damaged;
	if (ts->vol[vd]) {
		advfs_err(sb, "%pg: volume %u is given twice\n", bdev, vd);
		err = -EINVAL;
		goto fail;
	}
	vol->bdev = bdev;
	ts->vol[vd] = vol;
	va = t64_find_in_chain(sb, true, vd, T64_CELL_BMT0, T64_BSR_VD_ATTR,
	    sizeof(*va), NULL, mc);
	if (IS_ERR(va)) {
		err = PTR_ERR(va);
		goto damaged_out;
	}
	vol->blk_cnt = le32_to_cpu(va->blk_cnt);
	vol->cluster = le32_to_cpu(va->stg_cluster);
	vol->state = le32_to_cpu(va->state);
	if (le16_to_cpu(va->vd_index) != vd || !vol->cluster ||
	    vol->cluster > T64_PG_BLKS) {
		err = -EUCLEAN;
		goto damaged_out;
	}
	if ((u64)vol->blk_cnt * T64_BLK > bdev_nr_bytes(bdev))
		advfs_warn(sb, "%pg: volume has %u blocks of 512 bytes, the device only %llu\n",
		    bdev, vol->blk_cnt, (unsigned long long)bdev_nr_sectors(bdev));

	da = t64_find_in_chain(sb, true, vd, T64_CELL_BMT0, T64_BSR_DMN_ATTR,
	    sizeof(*da), NULL, mc);
	if (IS_ERR(da)) {
		err = PTR_ERR(da);
		goto damaged_out;
	}
	if (ts->vol_count &&
	    memcmp(ts->domain_id, da->domain_id, sizeof(ts->domain_id))) {
		advfs_err(sb, "%pg: volume is of another domain\n", bdev);
		err = -EINVAL;
		goto fail_out;
	}
	memcpy(ts->domain_id, da->domain_id, sizeof(ts->domain_id));

	/* More than one volume can have this. The highest number is valid. */
	ma = t64_find_in_chain(sb, true, vd, T64_CELL_BMT0, T64_BSR_DMN_MATTR,
	    sizeof(*ma), NULL, mc);
	if (!IS_ERR(ma)) {
		if (!ts->set_dir_tag || le32_to_cpu(ma->seq) > ts->mattr_seq) {
			ts->mattr_seq = le32_to_cpu(ma->seq);
			ts->set_dir_tag = le32_to_cpu(ma->set_dir_tag.num);
			ts->log_tag = le32_to_cpu(ma->log_tag.num);
			ts->vd_cnt = le16_to_cpu(ma->vd_cnt);
		}
	} else if (PTR_ERR(ma) != -ENODATA) {
		err = PTR_ERR(ma);
		goto damaged_out;
	}

	if (version >= T64_RBMT_VERSION) {
		err = t64_load_map(sb, true, vd, T64_CELL_BMT0, &vol->rbmt);
		if (!err)
			err = t64_load_map(sb, true, vd, T64_CELL_BMT,
			    &vol->bmt);
	} else {
		err = t64_load_map(sb, true, vd, T64_CELL_BMT0, &vol->bmt);
	}
	if (err)
		goto damaged_out;
	vol->file = file;
	ts->vol_count++;
	kfree(page);
	kfree(mc);
	return 0;

damaged_out:
	advfs_err(sb, "%pg: cannot read the metadata table: %d\n", bdev, err);
fail_out:
	ts->vol[vd] = NULL;
	t64_map_free(&vol->rbmt);
	t64_map_free(&vol->bmt);
	t64_vol_free_bufs(vol);
	goto fail;
damaged:
	advfs_err(sb, "%pg: volume attributes are damaged: %d\n", bdev, err);
fail:
	kfree(vol);
	kfree(page);
	kfree(mc);
	return err;
}

static int t64_add_volumes(struct super_block *sb, const char *paths)
{
	char *buf, *p, *path;
	int err = 0;

	p = buf = kstrdup(paths, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	while (!err && (path = strsep(&p, ":"))) {
		struct file *file;

		if (!*path)
			continue;
		file = advfs_open_volume(sb, path,
		    BLK_OPEN_READ | BLK_OPEN_RESTRICT_WRITES);
		if (IS_ERR(file)) {
			err = PTR_ERR(file);
			advfs_err(sb, "cannot open volume %s: %d\n", path, err);
			break;
		}
		if (file_bdev(file) == sb->s_bdev) {
			advfs_err(sb, "volume %s is given twice\n", path);
			err = -EINVAL;
		}
		if (!err)
			err = set_blocksize(file, sb->s_blocksize);
		if (!err)
			err = t64_add_volume(sb, file_bdev(file), file);
		if (err)
			advfs_close_volume(sb, file);
	}
	kfree(buf);
	return err;
}

/* The number of pages of a tag directory that are in use */
int t64_tag_pages(struct super_block *sb, const struct t64_file *dir,
    u32 *pages)
{
	__le32 first[2];
	int err;

	/* Tag 0 does not exist. Its place has the list of free pages and the
	 * first page that is not initialized. */
	err = t64_meta_read(sb, dir, sizeof(struct t64_tagdir_hdr), first,
	    sizeof(first));
	if (!err)
		*pages = le32_to_cpu(first[1]);
	return err;
}

static int t64_open_set(struct super_block *sb, struct t64_set *set)
{
	u32 seq = set->tag_seq, vd, mcid, pages;
	int err;

	err = t64_tag_pages(sb, &T64_SB(sb)->set_dir, &pages);
	if (!err)
		err = t64_tag_lookup(sb, &T64_SB(sb)->set_dir, pages, set->tag,
		    &seq, &vd, &mcid);
	/* The tag directory of a clone is a full copy */
	if (!err)
		err = t64_load_map(sb, false, vd, mcid, &set->tagdir.map);
	if (!err)
		set->tagdir_at = (struct t64_mcell_at){ .vd = vd, .mcid = mcid };
	if (!err)
		err = t64_tag_pages(sb, &set->tagdir, &set->tag_pages);
	if (!err)
		err = get_anon_bdev(&set->dev);
	return err;
}

static int t64_open_frags(struct super_block *sb, struct t64_set *set)
{
	u32 seq = 0, vd, mcid;
	int err;

	if (!set->frag_tag)
		return 0;
	err = t64_tag_lookup(sb, &set->tagdir, set->tag_pages, set->frag_tag,
	    &seq, &vd, &mcid);
	if (!err)
		err = t64_open_file(sb, set, set->frag_tag, seq, vd, mcid,
		    &set->frags, NULL, false);
	set->frag_seq = seq;
	set->has_frags = !err;
	return err;
}

/* The files of clones that have blocks in the list of a volume. Tru64 goes on
 * with a truncate that was not finished when it mounts the domain: what the
 * clone does not have yet of these blocks gets a part of it. */
static int t64_load_cuts_of(struct super_block *sb, u32 vd)
{
	struct t64_sb *ts = T64_SB(sb);
	struct t64_mcell_at at = { .vd = vd };
	u32 mcid, seen = 0, n = 0, limit = 1;
	const struct t64_bf_attr *attr;
	const struct t64_xtnts *xr;
	const __le32 *head;
	struct t64_mcell *mc;
	u32 i, blk, count;
	bool perm;
	int err;

	/* In the first page of the BMT that is not for the reserved files. A
	 * small volume of version 3 can be without it, and has no list then. */
	if (ts->version < T64_RBMT_VERSION) {
		if (!t64_map_lookup(&ts->vol[vd]->bmt, 1, &i, &blk, &count,
		    &perm))
			return 0;
		at.mcid = 1 << 5;
	}
	mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	if (!mc)
		return -ENOMEM;
	head = t64_find_rec_at(sb, false, &at, T64_BSR_DEL_LIST,
	    2 * sizeof(*head), NULL, mc);
	err = PTR_ERR_OR_ZERO(head);
	mcid = err ? 0 : le32_to_cpu(head[0]);
	while (mcid && !err) {
		err = -EUCLEAN;
		if (mcid == seen)	/* a loop */
			break;
		if (++n == limit) {
			seen = mcid;
			limit *= 2;
		}
		err = -EINTR;
		if (fatal_signal_pending(current))
			break;
		cond_resched();
		err = t64_read_mcell(sb, false, vd, mcid, mc);
		if (err)
			break;
		xr = t64_find_rec(mc, T64_BSR_XTNTS, sizeof(*xr), NULL);
		if (!xr) {
			err = -EUCLEAN;
			break;
		}
		mcid = le32_to_cpu(xr->del_link[0]);
		attr = t64_find_rec(mc, T64_BSR_ATTR, sizeof(*attr), NULL);
		if (!attr || !attr->clone_id ||
		    le32_to_cpu(attr->state) != T64_BSRA_VALID)
			continue;
		for (i = 0; i < ts->set_count && !err; i++) {
			if (ts->sets[i].tag == le32_to_cpu(mc->set_tag.num))
				err = xa_err(xa_store(&ts->sets[i].cut,
				    le32_to_cpu(mc->tag.num), xa_mk_value(1),
				    GFP_KERNEL));
		}
	}
	kfree(mc);
	return err;
}

static int t64_load_cuts(struct super_block *sb)
{
	struct t64_sb *ts = T64_SB(sb);
	int err = 0;
	u32 vd;

	for (vd = 1; vd <= T64_MAX_VD && !err; vd++) {
		if (ts->vol[vd])
			err = t64_load_cuts_of(sb, vd);
	}
	if (!err || err == -ENOMEM || err == -EINTR)
		return err;
	ts->cuts_unknown = true;
	advfs_err(sb, "the list of deleted files is damaged: %d. Files of a clone that changed in the original cannot be read.\n",
	    err);
	return 0;
}

/* All filesets are opened, as a mount of another one gets this super block */
static int t64_load_sets(struct super_block *sb)
{
	struct t64_sb *ts = T64_SB(sb);
	struct t64_mcell *mc;
	bool clones = false;
	u32 pages, tag, i, j;
	int err;

	/* A reserved tag has the volume and the cell in it */
	tag = -ts->set_dir_tag;
	if ((s32)ts->set_dir_tag >= 0 ||
	    !t64_vol(sb, tag / T64_RSVD_TAGS)) {
		advfs_err(sb, "no directory of the filesets\n");
		return -EUCLEAN;
	}
	err = t64_load_map(sb, true, tag / T64_RSVD_TAGS, tag % T64_RSVD_TAGS,
	    &ts->set_dir.map);
	if (!err)
		err = t64_tag_pages(sb, &ts->set_dir, &pages);
	if (err)
		return err;
	if (pages > T64_MAX_SET_PAGES) {
		advfs_warn(sb, "the directory of the filesets has %u pages, reading only %u\n",
		    pages, T64_MAX_SET_PAGES);
		pages = T64_MAX_SET_PAGES;
	}
	mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	if (!mc)
		return -ENOMEM;
	for (tag = 1; tag / T64_TAGS_PG < pages; tag++) {
		const struct t64_bfs_attr *ba;
		struct t64_set *set;
		struct t64_mcell_at at;
		u32 vd, mcid, seq = 0;

		cond_resched();
		if (fatal_signal_pending(current)) {
			err = -EINTR;
			goto out;
		}
		err = t64_tag_lookup(sb, &ts->set_dir, pages, tag, &seq, &vd,
		    &mcid);
		if (err == -ENOENT)
			continue;
		if (err == -EUCLEAN || err == -EIO) {
			pr_warn_ratelimited("skipping fileset %u: %d\n",
			    sb->s_id, tag, err);
			ts->bad_sets = true;
			continue;
		}
		if (err)
			goto out;
		at.vd = vd;
		at.mcid = mcid;
		ba = t64_find_rec_at(sb, false, &at, T64_BSR_BFS_ATTR,
		    sizeof(*ba), NULL, mc);
		if (IS_ERR(ba)) {
			err = PTR_ERR(ba);
			if (err != -ENODATA && err != -EUCLEAN && err != -EIO)
				goto out;
			advfs_warn(sb, "skipping fileset %u: %d\n", tag, err);
			ts->bad_sets = true;
			continue;
		}
		if (le16_to_cpu(ba->state) != T64_BFS_VALID) {
			ts->bad_sets = true;
			continue;	/* being deleted */
		}
		set = krealloc_array(ts->sets, ts->set_count + 1, sizeof(*set),
		    GFP_KERNEL);
		err = -ENOMEM;
		if (!set)
			goto out;
		ts->sets = set;
		set += ts->set_count++;
		memset(set, 0, sizeof(*set));
		set->tag = tag;
		set->tag_seq = seq;
		set->attr_at = at;
		set->frag_tag = le32_to_cpu(ba->frag_tag.num);
		set->root_tag = le32_to_cpu(ba->root_tag.num);
		set->root_seq = le32_to_cpu(ba->root_tag.seq);
		set->tags_tag = le32_to_cpu(ba->tags_tag.num);
		for (i = 0; i < T64_QUOTAS; i++) {
			set->quota_tag[i] = le32_to_cpu(ba->quota_tag[i].num);
			set->quota_seq[i] = le32_to_cpu(ba->quota_tag[i].seq);
		}
		memcpy(set->name, ba->name, T64_SET_NAME);
		set->clone_cnt = ba->clone_cnt;
		set->orig_tag = le32_to_cpu(ba->orig_tag.num);
		set->clone = ba->clone_id || set->orig_tag;
		/* Read as an original, what it does not have would be holes */
		if (!ba->clone_id != !set->orig_tag) {
			advfs_err(sb, "fileset %s is a clone, and its original is not known\n",
			    set->name);
			set->bad = true;
		}
		clones |= set->clone;
		if (le16_to_cpu(ba->flags) & T64_BFS_OUT_OF_SYNC)
			advfs_warn(sb, "clone %s is incomplete, the domain was full\n",
			    set->name);
	}

	for (i = 0; i < ts->set_count; i++)
		xa_init(&ts->sets[i].cut);
	if (clones) {
		err = t64_load_cuts(sb);
		if (err)
			goto out;
	}

	/* A damaged fileset does not keep the others from being read. The maps
	 * of a clone are read with the help of its original, so that is first. */
	for (i = 0; i < ts->set_count; i++) {
		struct t64_set *set = &ts->sets[i];

		cond_resched();
		if (fatal_signal_pending(current)) {
			err = -EINTR;
			goto out;
		}
		for (j = 0; set->orig_tag && j < ts->set_count; j++) {
			if (ts->sets[j].tag == set->orig_tag &&
			    !ts->sets[j].clone)
				set->orig = &ts->sets[j];
		}
		err = set->bad || (set->clone && !set->orig) ? -EUCLEAN :
		    t64_open_set(sb, set);
		if (err && err != -EUCLEAN && err != -ENOENT && err != -EIO)
			goto out;
		set->bad = err;
	}
	err = -EUCLEAN;
	for (i = 0; i < ts->set_count; i++) {
		struct t64_set *set = &ts->sets[i];
		int ret;

		if (set->orig && set->orig->bad)
			set->bad = true;
		ret = set->bad ? -EUCLEAN : t64_open_frags(sb, set);
		if (ret == -ENOMEM || ret == -EINTR) {
			err = ret;
			goto out;
		}
		if (set->bad)
			advfs_err(sb, "fileset %s is damaged\n", set->name);
		else if (ret)
			advfs_err(sb, "fileset %s: no frag file, small files cannot be read: %d\n",
			    set->name, ret);
		if (!set->bad)
			err = 0;
		ts->bad_sets |= ret != 0;
	}
	if (err)
		advfs_err(sb, "the domain has no fileset that can be read\n");
out:
	kfree(mc);
	return err;
}

static struct inode *t64_root(struct super_block *sb, struct t64_set *set)
{
	struct inode *inode = t64_iget(sb, set, set->root_tag, set->root_seq);

	if (!IS_ERR(inode) && !S_ISDIR(inode->i_mode)) {
		iput(inode);
		return ERR_PTR(-EUCLEAN);
	}
	return inode;
}

/* Who asks for quotas wants limits, and nothing here looks at them. mount(8)
 * names the kernel log, and newer ones print the message of @fc too. */
int advfs_tru64_no_quota(struct super_block *sb, struct fs_context *fc)
{
	if (!((const struct advfs_mount_opts *)fc->fs_private)->quota)
		return 0;
	advfs_err(sb, "quota limits are not supported on volumes of Tru64, mount it without usrquota and grpquota\n");
	return invalf(fc, "quota limits are not supported on volumes of Tru64, mount it without usrquota and grpquota");
}

int advfs_tru64_fill_super(struct super_block *sb, struct fs_context *fc)
{
	const struct advfs_mount_opts *opts = fc->fs_private;
	struct inode *root = NULL;
	struct t64_log_end end;
	struct t64_sb *ts;
	u32 vd, i;
	int err;
	bool clean = true;

	err = advfs_tru64_no_quota(sb, fc);
	if (err)
		return err;
	ts = kzalloc(sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	/* From here on advfs_tru64_kill_sb() frees everything */
	sb->s_fs_info = ts;
	sb->s_op = &t64_sops;
	sb->s_xattr = t64_xattr_handlers;
	sb->s_export_op = &t64_export_ops;
	mutex_init(&ts->free_lock);
	init_rwsem(&ts->rsvd_sem);
	init_rwsem(&ts->tags_sem);
	ts->norecovery = opts->norecovery;
	ts->experimental = opts->experimental;

	/* Version 3 allocates in units of 1 KB, and so do frags */
	if (!sb_set_blocksize(sb, 1024)) {
		advfs_err(sb, "volumes of Tru64 need a device with sectors of at most 1024 bytes\n");
		return -EINVAL;
	}
	sb->s_magic = MSFS_MAGIC;
	/* iomap tells whose writes it submits */
	sb->s_iflags |= SB_I_CGROUPWB;
	/* No file has security attributes */
	sb->s_flags |= SB_NOSEC;
	if (!opts->tru64_write)
		sb->s_flags |= SB_RDONLY;
	sb->s_time_gran = 1;
	sb->s_max_links = T64_LINK_MAX;
	sb->s_time_min = S32_MIN;
	sb->s_time_max = S32_MAX;
	sb->s_maxbytes = min_t(loff_t, MAX_LFS_FILESIZE,
	    (loff_t)U32_MAX * ADVFS_PGSZ);

	err = t64_bufs_init(sb, &ts->bufs);
	if (!err)
		err = t64_add_volume(sb, sb->s_bdev, NULL);
	if (!err && opts->volume_paths) {
		ts->volume_paths = kstrdup(opts->volume_paths, GFP_KERNEL);
		err = ts->volume_paths ?
		    t64_add_volumes(sb, opts->volume_paths) : -ENOMEM;
	}
	if (err)
		return err;
	if (!ts->set_dir_tag) {
		advfs_err(sb, "a volume of the domain is missing, give all of them with volumes=\n");
		return -EINVAL;
	}
	if (ts->vol_count != ts->vd_cnt) {
		advfs_err(sb, "the domain has %u volumes, %u are given. Use volumes= for the others.\n",
		    ts->vd_cnt, ts->vol_count);
		return -EINVAL;
	}

	/* As Tru64 does: version 4 can have changes in the log after a clean
	 * unmount too */
	for (vd = 1; vd <= T64_MAX_VD; vd++) {
		if (ts->vol[vd] && ts->vol[vd]->state != T64_VD_VIRGIN &&
		    ts->vol[vd]->state != T64_VD_DISMOUNTED)
			clean = false;
	}
	for (vd = 1; vd <= T64_MAX_VD; vd++) {
		if (ts->vol[vd] && ts->vol[vd]->state != T64_VD_VIRGIN &&
		    (ts->vol[vd]->state != T64_VD_DISMOUNTED ||
		     ts->version >= T64_RBMT_VERSION))
			break;
	}
	if (vd <= T64_MAX_VD && ts->norecovery) {
		advfs_warn(sb, "the log is not replayed, files can be damaged or missing\n");
	} else if (vd <= T64_MAX_VD || !sb_rdonly(sb)) {
		err = t64_replay(sb, clean, &end);
		if (err) {
			advfs_err(sb, "cannot replay the log: %d. Mount with norecovery to read the domain without its last changes.\n",
			    err);
			return err;
		}
	}

	err = t64_load_sets(sb);
	if (err)
		return err;
	/* Files in memory know what the replay has changed, so the domain gets
	 * writable before there are any */
	if (!sb_rdonly(sb)) {
		err = t64_start_writing(sb, &end);
		if (err)
			return err;
	}
	for (i = 0; i < ts->set_count && IS_ERR_OR_NULL(root); i++) {
		if (!ts->sets[i].bad)
			root = t64_root(sb, &ts->sets[i]);
	}
	if (!IS_ERR(root))
		sb->s_root = d_make_root(root);
	if (!sb->s_root) {
		/* There will be no t64_put_super() */
		t64_stop_writing(sb);
		return IS_ERR(root) ? PTR_ERR(root) : -ENOMEM;
	}
	advfs_info(sb, "Tru64 domain, version %u, %u volumes, %u filesets, %s\n",
	    ts->version, ts->vol_count, ts->set_count,
	    sb_rdonly(sb) ? "read-only" : "WRITABLE, which is not complete and only for tests");
	if (ts->version < T64_KNOWN_VERSION)
		advfs_warn(sb, "EXPERIMENTAL: the layout of version %u is a guess, check the contents of all files\n",
		    ts->version);
	return 0;
}

/*
 * Go from the root of the first fileset to that of the one asked for. Without
 * a name there has to be only one, clones not counted.
 */
int advfs_tru64_select(struct fs_context *fc, const char *name)
{
	struct super_block *sb = fc->root->d_sb;
	struct t64_sb *ts = T64_SB(sb);
	struct t64_set *set = NULL;
	struct dentry *root;
	struct inode *inode;
	u32 i, found = 0;
	int err;

	/* The domain can be mounted already */
	err = advfs_tru64_no_quota(sb, fc);
	if (err)
		return err;
	if (ts->version < T64_KNOWN_VERSION &&
	    !((struct advfs_mount_opts *)fc->fs_private)->experimental)
		return invalf(fc, "a Tru64 domain of version %u needs the option experimental",
		    ts->version);
	if (!sb_rdonly(sb) &&
	    !((struct advfs_mount_opts *)fc->fs_private)->tru64_write)
		return invalf(fc, "the domain is mounted for writing, which needs the option tru64_write here too");

	for (i = 0; i < ts->set_count; i++) {
		if (name ? strcmp(ts->sets[i].name, name) :
		    ts->sets[i].clone)
			continue;
		found++;
		set = &ts->sets[i];
	}
	if (found != 1) {
		if (name)
			advfs_err(sb, "no fileset %s\n", name);
		else
			advfs_err(sb, "the domain has more than one fileset, choose with fileset=\n");
		for (i = 0; i < ts->set_count; i++)
			advfs_err(sb, "fileset %s%s\n", ts->sets[i].name,
			    ts->sets[i].clone ? " (clone)" : "");
		return name ? -ENOENT : -EINVAL;
	}
	if (set->bad)
		return -EUCLEAN;
	if (T64_I(d_inode(fc->root))->set == set)
		return 0;
	inode = t64_root(sb, set);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	root = d_obtain_root(inode);
	if (IS_ERR(root))
		return PTR_ERR(root);
	dput(fc->root);
	fc->root = root;
	return 0;
}

void advfs_tru64_kill_sb(struct super_block *sb)
{
	struct t64_sb *ts = T64_SB(sb);
	u32 i;

	kill_block_super(sb);
	t64_bufs_exit(&ts->bufs);
	for (i = 0; i < ts->set_count; i++) {
		t64_file_free(&ts->sets[i].tagdir);
		t64_file_free(&ts->sets[i].frags);
		if (!xa_empty(&ts->sets[i].cut))
			xa_destroy(&ts->sets[i].cut);
		if (ts->sets[i].dev)
			free_anon_bdev(ts->sets[i].dev);
	}
	kfree(ts->sets);
	t64_file_free(&ts->set_dir);
	for (i = 1; i <= T64_MAX_VD; i++) {
		struct t64_vol *vol = ts->vol[i];

		if (!vol)
			continue;
		t64_map_free(&vol->rbmt);
		t64_map_free(&vol->bmt);
		t64_stop_space(vol);
		t64_vol_free_bufs(vol);
		if (vol->file)
			advfs_close_volume(sb, vol->file);
		kfree(vol);
	}
	kvfree(ts->rsvd);
	kfree(ts->volume_paths);
	kfree(ts);
}

int __init advfs_tru64_init(void)
{
	BUILD_BUG_ON(sizeof(struct t64_mcell) != 292);
	BUILD_BUG_ON(sizeof(struct t64_bmt_page_hdr) +
	    T64_MCELLS * sizeof(struct t64_mcell) > ADVFS_PGSZ);
	BUILD_BUG_ON(sizeof(struct t64_xtnts) != 76);
	BUILD_BUG_ON(sizeof(struct t64_shadow_xtnts) != 256);
	BUILD_BUG_ON(sizeof(struct t64_xtra_xtnts) != 260);
	BUILD_BUG_ON(sizeof(struct t64_bf_attr) != 32);
	BUILD_BUG_ON(sizeof(struct t64_dmn_mattr) != 48);
	BUILD_BUG_ON(sizeof(struct t64_bfs_attr) != 152);
	BUILD_BUG_ON(sizeof(struct t64_stat) != 88);
	BUILD_BUG_ON(T64_TAGS_PG != 1022);

	t64_inode_cache = kmem_cache_create("advfs_tru64_inode",
	    sizeof(struct t64_inode), 0, SLAB_RECLAIM_ACCOUNT | SLAB_ACCOUNT,
	    t64_init_once);
	return t64_inode_cache ? 0 : -ENOMEM;
}

/* After rcu_barrier() */
void advfs_tru64_exit(void)
{
	kmem_cache_destroy(t64_inode_cache);
}
