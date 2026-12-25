// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_tru64.c -- read-only access to domains written by Tru64 UNIX.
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

#include "advfs_internal.h"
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

#define T64_BLK			512
#define T64_PG_BLKS		16	/* a page of 8 KB */
#define T64_MCELLS		28	/* per BMT page */
#define T64_REC_BYTES		268	/* room for records in an mcell */
#define T64_RSVD_TAGS		6
#define T64_MAX_VD		256
#define T64_FIRST_VERSION	1	/* a guess, only if asked for */
#define T64_KNOWN_VERSION	2
#define T64_FRAGS_VERSION	3	/* new headers in the frag file */
#define T64_LAST_VERSION	4
#define T64_RBMT_VERSION	4	/* reserved files have their own BMT */

#define T64_XTNT_TERM		((u32)-1)	/* end of the extent before */
#define T64_PERM_HOLE		((u32)-2)	/* hole that a clone keeps */

/* Cells of page 0 */
#define T64_CELL_BMT0		0	/* RBMT in version 4, BMT in 3 */
#define T64_CELL_SBM		1
#define T64_CELL_SET_DIR	2	/* tag directory of the filesets */
#define T64_CELL_BMT		4	/* version 4 only */

/* Record types */
#define T64_BSR_NIL		0
#define T64_BSR_XTNTS		1
#define T64_BSR_ATTR		2
#define T64_BSR_VD_ATTR		3
#define T64_BSR_DMN_ATTR	4
#define T64_BSR_XTRA_XTNTS	5
#define T64_BSR_SHADOW_XTNTS	6
#define T64_BSR_BFS_ATTR	8
#define T64_BSR_DMN_MATTR	15
#define T64_BSR_PROPLIST_HEAD	19
#define T64_BSR_PROPLIST_DATA	20
#define T64_BMTR_FS_DATA	254
#define T64_BMTR_FS_STAT	255

#define T64_XMT_APPEND		0
#define T64_XMT_STRIPE		2

#define T64_VD_VIRGIN		0
#define T64_VD_DISMOUNTED	2

#define T64_BSRA_CREATING	1
#define T64_BSRA_VALID		3
#define T64_SAFETY_AGENT	2	/* data_safety */
#define T64_SAFETY_TEMPORARY	4
#define T64_BFS_VALID		1
#define T64_BFS_OUT_OF_SYNC	0x0001	/* fileset flag */
#define T64_TD_IN_USE		0x8000	/* in the seqNo of a tag map */

#define T64_PL_DELETED		(1ULL << 57)	/* flag of a property */
#define T64_PL_NAME_MAX		255
#define T64_PL_NUM_VERSION	4	/* the records have numbers */

#define T64_SET_NAME		32
/* No file has more mcells. A loop in the chain ends here. */
#define T64_MAX_CHAIN		100000

struct t64_tag {
	__le32 num;
	__le32 seq;
};

struct t64_bmt_page_hdr {
	__le32 next_free_mcid;
	__le32 next_free_pg;
	__le32 free_cnt;
	__le32 id_version;		/* 27 bits page number, 5 version */
};

struct t64_mcell {
	__le32 next_mcid;		/* 5 bits cell, 27 page */
	__le16 next_vd;
	__le16 link_segment;
	struct t64_tag tag;
	struct t64_tag set_tag;
	u8 rec[T64_REC_BYTES];
};

struct t64_rec_hdr {
	__le16 bcnt;			/* with this header */
	u8 type;
	u8 version;
};

struct t64_xtnt {
	__le32 page;
	__le32 blk;
};

struct t64_xtnts {			/* BSR_XTNTS */
	__le32 type;
	__le32 chain_vd;
	__le32 chain_mcid;
	__le32 rsvd[2];
	__le32 blks_per_page;
	__le32 segment_size;
	__le32 del_link[2];
	__le32 del_rst[5];
	__le16 mcell_cnt;
	__le16 xcnt;
	struct t64_xtnt x[2];
};

struct t64_shadow_xtnts {
	__le16 alloc_vd;
	__le16 mcell_cnt;
	__le16 blks_per_page;
	__le16 xcnt;
	struct t64_xtnt x[31];
};

struct t64_xtra_xtnts {
	__le16 blks_per_page;
	__le16 xcnt;
	struct t64_xtnt x[32];
};

struct t64_bf_attr {			/* BSR_ATTR, the first part */
	__le32 state;
	__le32 pg_blks;
	__le32 transition_id;
	__le32 clone_id;		/* 0: not a clone, or as the original */
	__le32 clone_cnt;
	__le32 max_clone_pgs;
	__le16 delete_with_clone;
	__le16 out_of_sync;
	__le32 data_safety;		/* T64_SAFETY_* */
};

struct t64_vd_attr {
	__le32 mnt_id[2];
	__le32 state;
	__le16 vd_index;
	__le16 unused;
	__le32 blk_cnt;
	__le32 stg_cluster;		/* blocks for each bit in the SBM */
};

struct t64_dmn_attr {
	__le32 domain_id[2];
	__le32 max_vds;
	struct t64_tag set_dir_tag;
};

struct t64_dmn_mattr {
	__le32 seq;
	struct t64_tag del_pending;
	__le32 uid;
	__le32 gid;
	__le32 mode;
	__le16 vd_cnt;
	__le16 recovery_failed;
	struct t64_tag set_dir_tag;
	struct t64_tag log_tag;
	__le32 log_pgs;
};

struct t64_bfs_attr {			/* a fileset, the first part */
	__le32 domain_id[2];
	struct t64_tag dir_tag;
	struct t64_tag frag_tag;
	struct t64_tag next_clone;
	struct t64_tag orig_tag;
	struct t64_tag next_del;
	__le16 state;
	__le16 flags;
	__le32 clone_id;		/* 0: not a clone */
	__le32 clone_cnt;
	__le32 num_clones;
	__le32 dev;
	__le32 free_frag_grps;
	__le32 quota_status;
	__le32 uid;
	__le32 gid;
	__le32 mode;
	char name[T64_SET_NAME];
	struct t64_tag root_tag;
	struct t64_tag tags_tag;
};

struct t64_stat {
	struct t64_tag ino;
	__le32 mode;
	__le32 uid;
	__le32 gid;
	__le32 rdev;
	__le64 size;
	__le32 atime, uatime;
	__le32 mtime, umtime;
	__le32 ctime, uctime;
	__le32 flags;
	struct t64_tag dir_tag;
	__le32 frag;			/* number of 1 KB in the frag file */
	__le32 frag_type;		/* its size in KB, 0: none */
	__le32 nlink;			/* 16 bits in version 3 */
	__le32 frag_page;		/* the page of the file it holds */
	__le32 unused;
};

struct t64_tagdir_hdr {
	__le32 page;
	__le32 next_free;
	__le16 next_free_map;
	__le16 alloc_maps;
	__le16 dead_maps;
	__le16 padding;
};

struct t64_tagmap {
	__le16 seq;
	__le16 vd;
	__le32 mcid;
};

#define T64_TAGS_PG	((ADVFS_PGSZ - sizeof(struct t64_tagdir_hdr)) / \
			 sizeof(struct t64_tagmap))
/* More than 8000 filesets are taken for damage */
#define T64_MAX_SET_PAGES	8

struct t64_dirent {
	__le32 tag;			/* 0: deleted */
	__le16 size;
	__le16 namelen;
	char name[];			/* then 1 to 4 zeros, a t64_tag */
};

struct t64_dir_end {			/* at the end of each page */
	__le32 last;			/* offset of the last entry */
	__le32 largest_free;
	__le32 type;
};

/* ------------------------------------------------------------------ */
/* In memory                                                          */
/* ------------------------------------------------------------------ */

struct t64_ext {
	u32 page;
	u32 blk;			/* T64_XTNT_TERM, T64_PERM_HOLE: none */
	u16 vd;
};

/* One stripe, or the whole file. The last entry only has the end. */
struct t64_list {
	struct t64_ext *e;
	u32 count, alloc;
};

struct t64_map {
	struct t64_list *stripe;
	u32 stripes;
	u32 segment;			/* pages in a row of a stripe */
	u64 pages;			/* that have blocks */
};

struct t64_file {
	struct t64_map map;
	struct t64_map *orig;		/* has what a clone does not */
	u32 orig_pages;			/* pages at the time of the clone */
};

struct t64_set {
	struct t64_set *orig;		/* NULL: not a clone */
	struct t64_file tagdir;
	struct t64_file frags;
	bool has_frags;
	bool bad;			/* damaged, cannot be mounted */
	u32 tag, tag_seq;
	u32 orig_tag;
	u32 root_tag, root_seq;
	u32 frag_tag;
	u32 tag_pages;			/* that are initialized */
	dev_t dev;
	char name[T64_SET_NAME + 1];
};

struct t64_vol {
	struct block_device *bdev;
	struct file *file;		/* NULL: the first one */
	struct t64_map rbmt;		/* version 4: BMT of reserved files */
	struct t64_map bmt;
	u32 blk_cnt;
	u32 cluster;
	u32 state;
	/* Pages that the replay of the log has changed, by first block */
	struct xarray pages;
};

struct t64_sb {
	struct t64_vol *vol[T64_MAX_VD + 1];	/* by vdIndex, from 1 */
	struct t64_set *sets;
	struct t64_file set_dir;	/* tag directory of the filesets */
	struct mutex free_lock;
	u64 free;			/* bytes */
	bool free_known;
	bool norecovery;
	bool experimental;
	bool replayed;
	u32 version;
	u32 set_count;
	u32 vol_count;
	u32 set_dir_tag;		/* negative, a reserved tag */
	u32 log_tag;			/* also reserved */
	u32 mattr_seq;
	u32 vd_cnt;			/* volumes in the domain */
	__le32 domain_id[2];
	char *volume_paths;
};

struct t64_inode {
	struct t64_file file;
	struct t64_set *set;
	u32 frag, frag_kb, frag_page;
	u32 vd, mcid;			/* primary mcell */
	bool logged;			/* its pages can be in t64_vol.pages */
	struct inode vfs_inode;
};

static struct kmem_cache *t64_inode_cache;

static inline struct t64_sb *T64_SB(struct super_block *sb)
{
	return sb->s_fs_info;
}

static inline struct t64_inode *T64_I(struct inode *inode)
{
	return container_of(inode, struct t64_inode, vfs_inode);
}

/* ------------------------------------------------------------------ */
/* Devices                                                            */
/* ------------------------------------------------------------------ */

/* Read from the page cache of the device */
static int t64_bdev_read(struct block_device *bdev, u64 pos, void *buf,
    size_t len)
{
	if (pos + len > bdev_nr_bytes(bdev))
		return -EIO;
	while (len) {
		struct folio *folio;
		size_t off, n;

		folio = read_mapping_folio(bdev->bd_mapping,
		    pos >> PAGE_SHIFT, NULL);
		if (IS_ERR(folio))
			return PTR_ERR(folio);
		off = offset_in_folio(folio, pos);
		n = min(len, folio_size(folio) - off);
		memcpy_from_folio(buf, folio, off, n);
		folio_put(folio);
		buf += n;
		pos += n;
		len -= n;
	}
	return 0;
}

static struct t64_vol *t64_vol(struct super_block *sb, u32 vd)
{
	return vd && vd <= T64_MAX_VD ? T64_SB(sb)->vol[vd] : NULL;
}

/* A part of the page that begins at this block, with the changes of the log */
static int t64_page_read(struct t64_vol *vol, u32 blk, u32 off,
    void *buf, size_t len)
{
	const u8 *page = xa_load(&vol->pages, blk);

	if (page) {
		memcpy(buf, page + off, len);
		return 0;
	}
	return t64_bdev_read(vol->bdev, (u64)blk * T64_BLK + off, buf, len);
}

/* ------------------------------------------------------------------ */
/* Extent maps                                                        */
/* ------------------------------------------------------------------ */

static bool t64_has_blk(u32 blk)
{
	return blk != T64_XTNT_TERM && blk != T64_PERM_HOLE;
}

static void t64_map_free(struct t64_map *map)
{
	u32 i;

	for (i = 0; i < map->stripes; i++)
		kvfree(map->stripe[i].e);
	kfree(map->stripe);
	memset(map, 0, sizeof(*map));
}

static void t64_file_free(struct t64_file *file)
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
static bool t64_map_lookup(const struct t64_map *map, u32 page, u32 *vd,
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

static bool t64_file_lookup(const struct t64_file *file, u32 page, u32 *vd,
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
static int t64_meta_read(struct super_block *sb, const struct t64_file *file,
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
 * @rsvd: an mcell of a reserved file. In version 4 these are in the RBMT.
 * Page 0 has a fixed place, and what it says leads to the others.
 */
static int t64_read_mcell(struct super_block *sb, bool rsvd, u32 vd, u32 mcid,
    struct t64_mcell *mc)
{
	struct t64_vol *vol = t64_vol(sb, vd);
	u32 page = mcid >> 5, cell = mcid & 31;
	u32 blk = MSFS_RESERVED_BLKS, count, evd;
	bool rbmt = rsvd && T64_SB(sb)->version >= T64_RBMT_VERSION;
	bool perm;

	if (!vol || cell >= T64_MCELLS)
		return -EUCLEAN;
	if (page || (!rsvd && T64_SB(sb)->version >= T64_RBMT_VERSION)) {
		if (!t64_map_lookup(rbmt ? &vol->rbmt : &vol->bmt, page, &evd,
		    &blk, &count, &perm))
			return -EUCLEAN;
	}
	return t64_page_read(vol, blk, sizeof(struct t64_bmt_page_hdr) +
	    cell * sizeof(*mc), mc, sizeof(*mc));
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

/* Look for a record in the mcells of a file. -ENODATA if it has none. */
static const void *t64_find_in_chain(struct super_block *sb, bool rsvd, u32 vd,
    u32 mcid, u8 type, size_t min, size_t *len, struct t64_mcell *mc)
{
	u32 tag = 0;
	u32 n;

	for (n = 0; vd && n < T64_MAX_CHAIN; n++) {
		const void *rec;
		int err = t64_read_mcell(sb, rsvd, vd, mcid, mc);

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
		if (fatal_signal_pending(current))
			return ERR_PTR(-EINTR);
		vd = le16_to_cpu(mc->next_vd);
		mcid = le32_to_cpu(mc->next_mcid);
	}
	return ERR_PTR(vd ? -EUCLEAN : -ENODATA);
}

/*
 * The extent map of the file with this primary mcell. *map is empty before.
 * The maps of the metadata tables are read with this too: an mcell in a later
 * page of a table is always described by one before, so it can be read as soon
 * as it is needed.
 */
static int t64_load_map(struct super_block *sb, bool rsvd, u32 vd, u32 mcid,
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
		if (xcnt > ARRAY_SIZE(xr->x))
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
static int t64_tag_lookup(struct super_block *sb, const struct t64_file *dir,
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
static bool t64_is_logged(const struct t64_bf_attr *attr)
{
	u32 safety = le32_to_cpu(attr->data_safety);

	return safety == T64_SAFETY_AGENT || safety == T64_SAFETY_TEMPORARY;
}

/* The map of a file of a fileset, with that of the original for a clone */
static int t64_open_file(struct super_block *sb, struct t64_set *set, u32 tag,
    u32 seq, u32 vd, u32 mcid, struct t64_file *file, bool *logged)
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
	      le32_to_cpu(attr->state) == T64_BSRA_CREATING))
		goto out;
	if (logged)
		*logged = t64_is_logged(attr);
	clone = set->orig && attr->clone_id;
	out_of_sync = clone && attr->out_of_sync;
	file->orig_pages = le32_to_cpu(attr->max_clone_pgs);
	err = t64_load_map(sb, false, vd, mcid, &file->map);
	if (err || !clone)
		goto out;

	if (out_of_sync) {
		/* There was no room to save a page before it was changed */
		advfs_err(sb, "file %u of clone %s is incomplete\n", tag,
		    set->name);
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

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
DECLARE_IOMAP_ITER_NEXT(t64_iomap_next);
#define T64_IOMAP	t64_iomap_next
#else
static const struct iomap_ops t64_iomap_ops;
#define T64_IOMAP	(&t64_iomap_ops)
#endif

static int t64_iomap_begin(struct inode *inode, loff_t pos, loff_t length,
    unsigned int flags, struct iomap *iomap, struct iomap *srcmap)
{
	struct super_block *sb = inode->i_sb;
	struct t64_inode *ti = T64_I(inode);
	u32 page = pos >> ADVFS_PGSHIFT;
	u32 vd, blk, count;

	if (pos >= sb->s_maxbytes)
		return -EFBIG;
	iomap->bdev = sb->s_bdev;
	iomap->type = IOMAP_HOLE;
	iomap->addr = IOMAP_NULL_ADDR;

	if (ti->frag_kb && page == ti->frag_page) {
		u32 kb = (pos & (ADVFS_PGSZ - 1)) / 1024;
		u32 slot = ti->frag + kb;

		iomap->offset = (loff_t)page * ADVFS_PGSZ + kb * 1024;
		if (kb >= ti->frag_kb) {
			iomap->length = (8 - kb) * 1024;
			return 0;
		}
		/* A frag can go on in the next page of the frag file */
		iomap->length = min(ti->frag_kb - kb, 8 - slot % 8) * 1024;
		if (!t64_file_lookup(&ti->set->frags, slot / 8, &vd, &blk,
		    &count)) {
			advfs_corrupt(sb, "file %lu: no frag %u\n",
			    (unsigned long)inode->i_ino, ti->frag);
			return -EUCLEAN;
		}
		iomap->addr = (u64)blk * T64_BLK + slot % 8 * 1024;
	} else {
		bool mapped = t64_file_lookup(&ti->file, page, &vd, &blk,
		    &count);

		/* Up to the frag at most */
		if (ti->frag_kb && page < ti->frag_page)
			count = min_t(u32, count, ti->frag_page - page);
		iomap->offset = (loff_t)page * ADVFS_PGSZ;
		iomap->length = (u64)count * ADVFS_PGSZ;
		if (!mapped)
			return 0;
		iomap->addr = (u64)blk * T64_BLK;
	}
	iomap->type = IOMAP_MAPPED;
	iomap->bdev = t64_vol(sb, vd)->bdev;
	return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
DEFINE_IOMAP_ITER_NEXT(t64_iomap_next, t64_iomap_begin);
#else
static const struct iomap_ops t64_iomap_ops = {
	.iomap_begin = t64_iomap_begin,
};
#endif

static int t64_read_folio(struct file *file, struct folio *folio)
{
	return advfs_iomap_read_folio(folio, T64_IOMAP);
}

static void t64_readahead(struct readahead_control *rac)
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
	const struct t64_inode *ti = T64_I(inode);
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

static loff_t t64_llseek(struct file *file, loff_t offset, int whence)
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

static int t64_getattr(advfs_idmap_t *idmap, const struct path *path,
    struct kstat *stat, u32 request_mask, unsigned int flags)
{
	struct inode *inode = d_inode(path->dentry);

	generic_fillattr(idmap, request_mask, inode, stat);
	stat->dev = T64_I(inode)->set->dev;
	stat->blksize = ADVFS_PGSZ;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Property lists                                                     */
/* ------------------------------------------------------------------ */

/*
 * Tru64 has a list of properties for a file: names with values, ACLs too. An
 * entry is a head record, and data records in the mcells behind it if it does
 * not fit into one. First the name, then the value, each with padding to 8
 * bytes. Here an entry NAME is the extended attribute user.NAME, so programs
 * that copy files take it along.
 */
struct t64_pl {
	struct super_block *sb;
	struct t64_mcell *mc;
	u32 next_vd, next_mcid, tag;
	u32 cells;			/* read so far */
	size_t off;			/* of the next record in mc */
	const u8 *data;			/* what is left of the entry in mc */
	size_t left;
	/* The entry */
	u32 namelen, valuelen;		/* the name has a NUL */
	char name[ALIGN(T64_PL_NAME_MAX + 1, 8)];
};

/* The next record of this type, -ENODATA if there is none */
static const void *t64_pl_rec(struct t64_pl *pl, u8 type, size_t min,
    size_t *len)
{
	for (;;) {
		struct t64_mcell *mc = pl->mc;
		int err;

		while (pl->cells &&
		    pl->off + sizeof(struct t64_rec_hdr) <= sizeof(mc->rec)) {
			const struct t64_rec_hdr *rh =
			    (const void *)&mc->rec[pl->off];
			size_t n = le16_to_cpu(rh->bcnt);

			if (rh->type == T64_BSR_NIL)
				break;
			/* A record for a whole page of mcells was possible
			 * before version 4.0 of the system. */
			if (n < sizeof(*rh) || pl->off + n > sizeof(mc->rec))
				return ERR_PTR(-EUCLEAN);
			pl->off += ALIGN(n, 4);
			if (rh->type != type)
				continue;
			if (n - sizeof(*rh) < min)
				return ERR_PTR(-EUCLEAN);
			*len = n - sizeof(*rh);
			return rh + 1;
		}
		if (!pl->next_vd)
			return ERR_PTR(-ENODATA);
		if (fatal_signal_pending(current))
			return ERR_PTR(-EINTR);
		cond_resched();
		if (pl->cells == T64_MAX_CHAIN)
			return ERR_PTR(-EUCLEAN);
		err = t64_read_mcell(pl->sb, false, pl->next_vd,
		    pl->next_mcid, mc);
		if (err)
			return ERR_PTR(err);
		if (!pl->cells++)
			pl->tag = le32_to_cpu(mc->tag.num);
		else if (le32_to_cpu(mc->tag.num) != pl->tag)
			return ERR_PTR(-EUCLEAN);
		pl->off = 0;
		pl->next_vd = le16_to_cpu(mc->next_vd);
		pl->next_mcid = le32_to_cpu(mc->next_mcid);
	}
}

/* The next bytes of the entry */
static int t64_pl_copy(struct t64_pl *pl, void *buf, size_t len)
{
	size_t num = T64_SB(pl->sb)->version >= T64_PL_NUM_VERSION ?
	    2 * sizeof(__le32) : 0;

	while (len) {
		size_t n;

		if (!pl->left) {
			const u8 *rec = t64_pl_rec(pl, T64_BSR_PROPLIST_DATA,
			    num + 1, &n);

			if (IS_ERR(rec))
				return PTR_ERR(rec) == -ENODATA ? -EUCLEAN :
				    PTR_ERR(rec);
			pl->data = rec + num;
			pl->left = n - num;
		}
		n = min(len, pl->left);
		memcpy(buf, pl->data, n);
		buf += n;
		len -= n;
		pl->data += n;
		pl->left -= n;
	}
	return 0;
}

/* Go to the next entry and read its name. -ENODATA behind the last one. */
static int t64_pl_next(struct t64_pl *pl)
{
	bool num = T64_SB(pl->sb)->version >= T64_PL_NUM_VERSION;
	/* Flags, in version 4 two words that do not matter, two lengths */
	size_t len, head = num ? 24 : 16;
	const u8 *rec;
	int err;

	do {
		rec = t64_pl_rec(pl, T64_BSR_PROPLIST_HEAD, head, &len);
		if (IS_ERR(rec))
			return PTR_ERR(rec);
	} while (get_unaligned_le64(rec) & T64_PL_DELETED);
	pl->namelen = get_unaligned_le32(rec + head - 8);
	pl->valuelen = get_unaligned_le32(rec + head - 4);
	if (!pl->namelen || pl->namelen > T64_PL_NAME_MAX + 1 ||
	    pl->valuelen > XATTR_SIZE_MAX)
		return -EUCLEAN;
	pl->data = rec + head;
	pl->left = len - head;
	err = t64_pl_copy(pl, pl->name, ALIGN(pl->namelen, 8));
	pl->name[pl->namelen - 1] = '\0';
	return err;
}

static struct t64_pl *t64_pl_open(struct inode *inode)
{
	struct t64_pl *pl = kzalloc(sizeof(*pl), GFP_KERNEL);

	if (!pl)
		return NULL;
	pl->mc = kmalloc(sizeof(*pl->mc), GFP_KERNEL);
	if (!pl->mc) {
		kfree(pl);
		return NULL;
	}
	pl->sb = inode->i_sb;
	pl->next_vd = T64_I(inode)->vd;
	pl->next_mcid = T64_I(inode)->mcid;
	return pl;
}

static void t64_pl_close(struct t64_pl *pl)
{
	kfree(pl->mc);
	kfree(pl);
}

static int t64_xattr_get(const struct xattr_handler *handler,
    struct dentry *dentry, struct inode *inode, const char *name,
    void *buffer, size_t size)
{
	struct t64_pl *pl = t64_pl_open(inode);
	int err;

	if (!pl)
		return -ENOMEM;
	do {
		err = t64_pl_next(pl);
	} while (!err && strcmp(pl->name, name));
	if (!err && buffer) {
		if (pl->valuelen > size)
			err = -ERANGE;
		else
			err = t64_pl_copy(pl, buffer, pl->valuelen);
	}
	if (!err)
		err = pl->valuelen;
	else if (err == -EUCLEAN)
		advfs_err(inode->i_sb, "file %lu: damaged property list\n",
		    (unsigned long)inode->i_ino);
	t64_pl_close(pl);
	return err;
}

static const struct xattr_handler t64_xattr_user = {
	.prefix	= XATTR_USER_PREFIX,
	.get	= t64_xattr_get,
};

static const struct xattr_handler * const t64_xattr_handlers[] = {
	&t64_xattr_user,
	NULL
};

static ssize_t t64_listxattr(struct dentry *dentry, char *buffer, size_t size)
{
	struct inode *inode = d_inode(dentry);
	struct t64_pl *pl = t64_pl_open(inode);
	ssize_t used = 0;
	int err;

	if (!pl)
		return -ENOMEM;
	while (!(err = t64_pl_next(pl))) {
		size_t n = XATTR_USER_PREFIX_LEN + strlen(pl->name) + 1;

		/* Too long with the prefix. Nobody could ask for these. */
		if (!pl->name[0] || n > XATTR_NAME_MAX + 1)
			continue;
		if (buffer) {
			if (used + n > size) {
				err = -ERANGE;
				break;
			}
			memcpy(buffer + used, XATTR_USER_PREFIX,
			    XATTR_USER_PREFIX_LEN);
			memcpy(buffer + used + XATTR_USER_PREFIX_LEN, pl->name,
			    n - XATTR_USER_PREFIX_LEN);
		}
		used += n;
		if (used > XATTR_LIST_MAX) {
			err = -E2BIG;
			break;
		}
	}
	if (err == -EUCLEAN)
		advfs_err(inode->i_sb, "file %lu: damaged property list\n",
		    (unsigned long)inode->i_ino);
	t64_pl_close(pl);
	return err == -ENODATA ? used : err;
}

static const struct file_operations t64_file_fops = {
	.llseek		= t64_llseek,
	.read_iter	= generic_file_read_iter,
	.mmap		= generic_file_readonly_mmap,
	.splice_read	= filemap_splice_read,
	.setlease	= generic_setlease,
};

static const struct inode_operations t64_file_iops = {
	.getattr	= t64_getattr,
	.listxattr	= t64_listxattr,
	.fiemap		= t64_fiemap,
};

static const struct inode_operations t64_fast_symlink_iops = {
	.getattr	= t64_getattr,
	.get_link	= simple_get_link,
};

static const struct inode_operations t64_symlink_iops = {
	.getattr	= t64_getattr,
	.get_link	= page_get_link,
};

static const struct inode_operations t64_special_iops = {
	.getattr	= t64_getattr,
};

/* ------------------------------------------------------------------ */
/* Directories                                                        */
/* ------------------------------------------------------------------ */

/* A page of a directory. Directories have no frag. */
static int t64_dir_page(struct inode *dir, u64 page, void *buf)
{
	return t64_meta_read(dir->i_sb, &T64_I(dir)->file, page * ADVFS_PGSZ,
	    buf, ADVFS_PGSZ);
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

static struct inode *t64_iget(struct super_block *sb, struct t64_set *set,
    u32 tag, u32 seq);

static struct dentry *t64_lookup(struct inode *dir, struct dentry *dentry,
    unsigned int flags)
{
	struct inode *inode = NULL;
	struct t64_tag tag;
	u64 page, pages;
	void *buf;
	int err = 0;

	if (dentry->d_name.len > NAME_MAX)
		return ERR_PTR(-ENAMETOOLONG);
	buf = kvmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	pages = DIV_ROUND_UP_ULL(i_size_read(dir), ADVFS_PGSZ);
	for (page = 0; page < pages && !inode; page++) {
		const struct t64_dirent *de;
		u32 off = 0;

		err = fatal_signal_pending(current) ? -EINTR :
		    t64_dir_page(dir, page, buf);
		if (err)
			break;
		while ((de = t64_next_dirent(dir, buf, &off, &tag))) {
			if (le16_to_cpu(de->namelen) == dentry->d_name.len &&
			    !memcmp(de->name, dentry->d_name.name,
			    dentry->d_name.len)) {
				inode = t64_iget(dir->i_sb, T64_I(dir)->set,
				    le32_to_cpu(tag.num),
				    le32_to_cpu(tag.seq));
				break;
			}
			off += le16_to_cpu(de->size);
		}
		cond_resched();
	}
	kvfree(buf);
	if (err)
		return ERR_PTR(err);
	if (IS_ERR(inode) && PTR_ERR(inode) == -ENOENT) {
		advfs_corrupt(dir->i_sb, "directory %lu: %pd does not exist\n",
		    (unsigned long)dir->i_ino, dentry);
		return ERR_PTR(-EUCLEAN);
	}
	return d_splice_alias(inode, dentry);
}

static const struct file_operations t64_dir_fops = {
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
	.iterate_shared	= t64_iterate,
	.setlease	= generic_setlease,
};

static const struct inode_operations t64_dir_iops = {
	.lookup		= t64_lookup,
	.getattr	= t64_getattr,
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

static int t64_fill_inode(struct inode *inode, u32 vd, u32 mcid)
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
	rdev = le32_to_cpu(st->rdev);
	ti->vd = vd;
	ti->mcid = mcid;
	ti->frag = le32_to_cpu(st->frag);
	ti->frag_kb = le32_to_cpu(st->frag_type);
	ti->frag_page = le32_to_cpu(st->frag_page);
	st = NULL;

	err = t64_open_file(sb, ti->set, inode->i_ino, inode->i_generation, vd,
	    mcid, &ti->file, &ti->logged);
	if (err)
		goto out;
	err = -EUCLEAN;
	if (ti->frag_kb && (ti->frag_kb > 7 || !ti->set->has_frags ||
	    ti->frag > U32_MAX - 8 || S_ISDIR(inode->i_mode)))
		goto out;
	inode_set_bytes(inode, ti->file.map.pages * ADVFS_PGSZ +
	    ti->frag_kb * 1024);

	err = 0;
	inode->i_mapping->a_ops = (T64_SB(sb)->replayed &&
	    (ti->logged || ti->frag_kb)) ||
	    t64_split_frag(ti) ? &t64_parts_aops : &t64_aops;
	switch (inode->i_mode & S_IFMT) {
	case S_IFREG:
		inode->i_op = &t64_file_iops;
		inode->i_fop = &t64_file_fops;
		break;
	case S_IFDIR:
		inode->i_op = &t64_dir_iops;
		inode->i_fop = &t64_dir_fops;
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
		init_special_inode(inode, inode->i_mode,
		    MKDEV(rdev >> 20, rdev & 0xfffff));
		break;
	default:
		err = -EUCLEAN;
	}
out:
	kfree(mc);
	return err;
}

static struct inode *t64_iget(struct super_block *sb, struct t64_set *set,
    u32 tag, u32 seq)
{
	struct t64_key key = { .set = set, .tag = tag };
	struct inode *inode;
	u32 vd, mcid;
	int err;

	err = t64_tag_lookup(sb, &set->tagdir, set->tag_pages, tag, &seq, &vd,
	    &mcid);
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

static struct inode *t64_alloc_inode(struct super_block *sb)
{
	struct t64_inode *ti;

	ti = alloc_inode_sb(sb, t64_inode_cache, GFP_KERNEL);
	if (!ti)
		return NULL;
	memset(&ti->file, 0, sizeof(ti->file));
	ti->set = NULL;
	ti->frag_kb = 0;
	return &ti->vfs_inode;
}

static void t64_evict_inode(struct inode *inode)
{
	truncate_inode_pages_final(&inode->i_data);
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
	u64 blks = 0;
	u32 vd;
	int err = 0;

	mutex_lock(&ts->free_lock);
	if (!ts->free_known) {
		err = t64_count_free(sb, &ts->free);
		/* Damaged bitmaps are no reason not to show the rest */
		if (err != -EINTR && err != -ENOMEM) {
			if (err)
				ts->free = 0;
			ts->free_known = true;
			err = 0;
		}
	}
	mutex_unlock(&ts->free_lock);
	if (err)
		return err;
	for (vd = 1; vd <= T64_MAX_VD; vd++)
		blks += ts->vol[vd] ? ts->vol[vd]->blk_cnt : 0;
	buf->f_type = sb->s_magic;
	buf->f_bsize = ADVFS_PGSZ;
	buf->f_blocks = blks / T64_PG_BLKS;
	buf->f_bfree = ts->free / ADVFS_PGSZ;
	buf->f_bavail = buf->f_bfree;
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
	if (ts->volume_paths)
		seq_show_option(m, "volumes", ts->volume_paths);
	return 0;
}

static const struct super_operations t64_sops = {
	.alloc_inode	= t64_alloc_inode,
	.free_inode	= t64_free_inode,
	.evict_inode	= t64_evict_inode,
	.statfs		= t64_statfs,
	.show_options	= t64_show_options,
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
	struct t64_bmt_page_hdr hdr;
	struct t64_mcell *mc;
	struct t64_vol *vol;
	__le32 magic;
	u32 vd, version;
	int err;

	mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	vol = kzalloc(sizeof(*vol), GFP_KERNEL);
	err = -ENOMEM;
	if (!mc || !vol)
		goto fail;
	xa_init(&vol->pages);
	err = t64_bdev_read(bdev, MSFS_FAKE_SB_BLK * T64_BLK +
	    MSFS_MAGIC_OFFSET, &magic, sizeof(magic));
	if (!err)
		err = t64_bdev_read(bdev, MSFS_RESERVED_BLKS * T64_BLK, &hdr,
		    sizeof(hdr));
	if (err)
		goto fail;
	version = le32_to_cpu(hdr.id_version) >> 27;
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
	err = t64_bdev_read(bdev, MSFS_RESERVED_BLKS * T64_BLK + sizeof(hdr) +
	    T64_CELL_BMT0 * sizeof(*mc), mc, sizeof(*mc));
	if (err)
		goto damaged;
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
	kfree(mc);
	return 0;

damaged_out:
	advfs_err(sb, "%pg: cannot read the metadata table: %d\n", bdev, err);
fail_out:
	ts->vol[vd] = NULL;
	t64_map_free(&vol->rbmt);
	t64_map_free(&vol->bmt);
	goto fail;
damaged:
	advfs_err(sb, "%pg: volume attributes are damaged: %d\n", bdev, err);
fail:
	kfree(vol);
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
static int t64_tag_pages(struct super_block *sb, const struct t64_file *dir,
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

/* ------------------------------------------------------------------ */
/* The log                                                            */
/* ------------------------------------------------------------------ */

/*
 * A domain that Tru64 did not unmount has its last changes only in the log.
 * They are done here in memory: a page that the log changes is copied to
 * vol->pages, and all reads of metadata look there first. Nothing is written
 * to the volume.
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
#define T64_LOG_WORDS		ADVFS_DATA_WORDS_PG
#define T64_LOG_HDR_WORDS	ADVFS_LOG_REC_HDR_WORDS
#define T64_LOG_MAX_PAGES	8192
#define T64_LOG_MAX_REC		65536	/* words */
/* Copies of pages in memory. A real log changes far fewer. */
#define T64_LOG_MAX_COPIES	65536
#define T64_LOG_LSN_WRAP	(1U << 29)
/* Changes at the same time. Tru64 has 100 slots for them. */
#define T64_LOG_MAX_OPEN	100
/* The fileset of the tag directories of all filesets */
#define T64_ROOT_SET		((u32)-2)
/* The most records in a page, each of them takes a number and a half bit */
#define T64_LOG_PAGE_LSNS	(2 * (T64_LOG_WORDS / \
				 (T64_LOG_HDR_WORDS + sizeof(struct t64_done) / 4)))

enum { T64_PASS_FIND = 0, T64_PASS_META = 1, T64_PASS_DATA = 2, T64_PASS_RBMT = 3 };

struct t64_done {			/* a record of the log */
	__le32 type;			/* 1 */
	s8 level;			/* negative: written by an undo */
	u8 pass;
	__le16 member;
	__le32 id;			/* of the tree */
	__le32 domain_id[2];
	__le16 redo_page;		/* recovery starts there */
	__le16 redo_offset;
	__le32 redo_lsn;
	__le32 agent;
	__le32 undo_bytes;
	__le32 root_done_bytes;
	__le32 op_redo_bytes;
};

struct t64_redo {			/* changes of one page */
	struct t64_tag set_tag;
	struct t64_tag tag;
	__le32 page;
	__le32 count;
	struct {
		__le32 off;
		__le32 len;
	} x[];
};

struct t64_log {
	struct super_block *sb;
	advfs_log_pg_t *pg;
	u8 *state;			/* of each page, T64_LP_* */
	u32 pages;
	u32 end;			/* the last page */
	u8 *rec;			/* the current record */
	u32 bytes;
	u32 copies;
	u32 lsn;			/* of the current record */
	advfs_log_rec_addr_t before;	/* of the same tree, the one that undo
					 * goes on with */
	/* Trees without their root so far, and their last record */
	struct t64_tree {
		u32 id;
		u32 lsn;
		u32 page, off;
	} open[T64_LOG_MAX_OPEN];
	u32 incomplete;
	struct xarray undone;		/* LSNs of records not to apply */

	/* The reserved files that are not in t64_vol */
	struct t64_map *sbm[T64_MAX_VD + 1];
	struct t64_file set_dir;

	/* The last fileset and file that were changed */
	u32 set_tag, set_seq, set_pages;
	struct t64_file set;
	u32 file_set, file_tag, file_seq;
	bool file_ok;
	struct t64_file file;
};

#define T64_LP_VALID	1
#define T64_LP_COMPLETE	2	/* else its last record was taken off */

/* LSNs wrap around, but those of a log are never far from each other */
static bool t64_lsn_gt(u32 a, u32 b)
{
	if (!a || !b)
		return a && !b;
	if (a < T64_LOG_LSN_WRAP || a > -T64_LOG_LSN_WRAP)
		return (s32)a > (s32)b;
	return a > b;
}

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
	const advfs_log_rec_hdr_t *rh = (const void *)&pg->data[off];
	u32 words;

	if (off > T64_LOG_WORDS - T64_LOG_HDR_WORDS)
		return NULL;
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
	return T64_LP_VALID;
}

/* The address is 0 or -1 then, but the LSN is always 0 */
static bool t64_log_is_last(const advfs_log_rec_hdr_t *rh)
{
	return !ADVFS_R32(rh->nextRec.lsn.num);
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
			*page = (*page + 1) % log->pages;
			*off = 0;
		}
		if (!more || last) {
			if (words == total &&
			    total * 4 >= sizeof(struct t64_done))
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
	const struct t64_done *done;
	u32 at = 0;

	for (;;) {
		rh = t64_log_hdr(&log->pg[page], at);
		if (!rh)
			return -EUCLEAN;
		if (t64_log_is_last(rh))
			break;
		at += ADVFS_R32(rh->wordCnt);
	}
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
	*start = le16_to_cpu(done->redo_page);
	*off = le16_to_cpu(done->redo_offset);
	*lsn = le32_to_cpu(done->redo_lsn);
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

		if (!log->state[page] || (i ? t64_lsn_gt(lsn, l) :
		    t64_lsn_gt(first_lsn, l + T64_LOG_PAGE_LSNS))) {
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

/* Pages can reach the disk in any order. So the log ends before the first one
 * that is missing. -ENODATA if there is nothing in it. */
static int t64_log_find_end(struct t64_log *log)
{
	u32 i, lsn = 0;
	bool used = false;
	int err;

	log->end = U32_MAX;
	for (i = 0; i < log->pages; i++) {
		u32 l = ADVFS_R32(log->pg[i].hdr.thisPageLSN.num);

		if (l)
			used = true;
		if (log->state[i] && (log->end == U32_MAX ||
		    t64_lsn_gt(l, lsn))) {
			log->end = i;
			lsn = l;
		}
	}
	if (log->end == U32_MAX)
		return used ? -EUCLEAN : -ENODATA;
	/* The start of the recovery can be another one for another end */
	for (i = 0; i < log->pages; i++) {
		cond_resched();
		if (fatal_signal_pending(current))
			return -EINTR;
		err = t64_log_check_range(log);
		if (err <= 0)
			return err;
	}
	return -EUCLEAN;
}

/* The copy of a page that begins at this block */
static u8 *t64_log_page(struct t64_log *log, u32 vd, u32 blk)
{
	struct t64_vol *vol = t64_vol(log->sb, vd);
	u8 *buf = xa_load(&vol->pages, blk);
	int err;

	if (buf)
		return buf;
	if (log->copies == T64_LOG_MAX_COPIES)
		return ERR_PTR(-EFBIG);
	buf = kvmalloc(ADVFS_PGSZ, GFP_KERNEL_ACCOUNT);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	err = t64_bdev_read(vol->bdev, (u64)blk * T64_BLK, buf, ADVFS_PGSZ);
	if (!err)
		err = xa_err(xa_store(&vol->pages, blk, buf, GFP_KERNEL));
	if (err) {
		kvfree(buf);
		return ERR_PTR(err);
	}
	log->copies++;
	return buf;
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

/* Is it the mcell of this file, and are the pages of the file logged? */
static int t64_log_check_file(struct super_block *sb, u32 set_tag, u32 tag,
    u32 vd, u32 mcid)
{
	const struct t64_bf_attr *attr;
	struct t64_mcell *mc = kmalloc(sizeof(*mc), GFP_KERNEL);
	int err;

	if (!mc)
		return -ENOMEM;
	err = t64_read_mcell(sb, false, vd, mcid, mc);
	if (!err && (le32_to_cpu(mc->tag.num) != tag ||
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
		err = t64_log_check_file(sb, set_tag, tag, vd, mcid);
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
static int t64_log_find_page(struct t64_log *log, const struct t64_redo *redo,
    u32 *vd, u32 *blk)
{
	u32 set_tag = le32_to_cpu(redo->set_tag.num);
	u32 set_seq = le32_to_cpu(redo->set_tag.seq);
	u32 tag = le32_to_cpu(redo->tag.num), seq = le32_to_cpu(redo->tag.seq);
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
	return t64_file_lookup(&log->file, le32_to_cpu(redo->page), vd, blk,
	    &count) ? 0 : -ENOENT;
}

/* Apply the changes of a record that belong to this pass */
static int t64_log_redo(struct t64_log *log, int pass)
{
	const struct t64_done *done = (const void *)log->rec;
	u64 pos = sizeof(*done);

	pos += ALIGN((u64)le32_to_cpu(done->undo_bytes), 4);
	pos += ALIGN((u64)le32_to_cpu(done->root_done_bytes), 4);
	pos += ALIGN((u64)le32_to_cpu(done->op_redo_bytes), 4);
	if (pos > log->bytes)
		return -EUCLEAN;
	while (pos < log->bytes) {
		const struct t64_redo *redo = (const void *)(log->rec + pos);
		u32 left = log->bytes - pos, count, i, tag, vd, blk;
		u8 *page = NULL;
		int err;

		if (left < sizeof(*redo))
			return -EUCLEAN;
		count = le32_to_cpu(redo->count);
		if (count > (left - sizeof(*redo)) / sizeof(redo->x[0]))
			return -EUCLEAN;
		tag = le32_to_cpu(redo->tag.num);
		if (!count) {
			/* changes nothing */
		} else if ((s32)tag < 0) {
			if (pass == T64_PASS_RBMT ? done->pass == pass :
			    pass == T64_PASS_META && done->pass != T64_PASS_RBMT) {
				err = t64_log_find_rsvd(log, tag,
				    le32_to_cpu(redo->page), &vd, &blk);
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

		pos += struct_size(redo, x, count);
		for (i = 0; i < count; i++) {
			u32 off = le32_to_cpu(redo->x[i].off);
			u32 len = le32_to_cpu(redo->x[i].len);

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

/* Note which trees have their root */
static int t64_log_track(struct t64_log *log, u32 page, u32 off)
{
	const struct t64_done *done = (const void *)log->rec;
	u32 id = le32_to_cpu(done->id), i;

	for (i = 0; i < log->incomplete && log->open[i].id != id; i++)
		;
	if (!done->level) {
		if (i < log->incomplete)
			log->open[i] = log->open[--log->incomplete];
		return 0;
	}
	if (i == T64_LOG_MAX_OPEN)
		return -EUCLEAN;
	if (i == log->incomplete)
		log->incomplete++;
	log->open[i] = (struct t64_tree){ id, log->lsn, page, off };
	return 0;
}

/* Go back from the last record of a tree without a root, as the undo does */
static int t64_log_undo(struct t64_log *log, const struct t64_tree *tree,
    u32 start, u32 start_lsn)
{
	const struct t64_done *done = (const void *)log->rec;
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
		    le32_to_cpu(done->id) != tree->id)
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
		if (!lsn || t64_lsn_gt(start_lsn, lsn))
			return 0;
		if (!t64_lsn_gt(log->lsn, lsn))
			return -EUCLEAN;
		page = ADVFS_R16(log->before.page);
		off = ADVFS_R16(log->before.offset);
	}
}

static int t64_log_pass(struct t64_log *log, int pass)
{
	const struct t64_done *done = (const void *)log->rec;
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
		if (le32_to_cpu(done->type) != 1 || memcmp(done->domain_id,
		    T64_SB(log->sb)->domain_id, sizeof(done->domain_id)))
			return -EUCLEAN;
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
		err = t64_log_undo(log, &log->open[i], start, lsn);
	return err;
}

static int t64_log_load(struct t64_log *log)
{
	struct super_block *sb = log->sb;
	struct t64_file file = {};
	u32 tag = -T64_SB(sb)->log_tag, i, n;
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
	if (!log->pg || !log->state || !log->rec)
		goto out;
	log->pages = n;
	for (i = 0; i < n; i++) {
		err = fatal_signal_pending(current) ? -EINTR :
		    t64_meta_read(sb, &file, (u64)i * ADVFS_PGSZ, &log->pg[i],
		    ADVFS_PGSZ);
		if (err)
			goto out;
		log->state[i] = t64_log_fix_page(&log->pg[i]);
		cond_resched();
	}
out:
	t64_file_free(&file);
	return err;
}

static int t64_replay(struct super_block *sb)
{
	struct t64_sb *ts = T64_SB(sb);
	struct t64_log *log = kvzalloc(sizeof(*log), GFP_KERNEL);
	u32 vd;
	int err = -ENOMEM;

	if (!log)
		return -ENOMEM;
	log->sb = sb;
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
		if (err == -ENODATA)
			err = 0;	/* nothing was ever written to it */
		goto out;
	}
	err = t64_log_pass(log, T64_PASS_FIND);
	if (err)
		goto out;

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
	ts->replayed = log->copies;
	advfs_info(sb, "log replayed in memory: %u pages changed\n",
	    log->copies);
	if (log->incomplete)
		advfs_warn(sb, "%u changes were not finished, files that were changed last can be missing or incomplete\n",
		    log->incomplete);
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
		    &set->frags, NULL);
	set->has_frags = !err;
	return err;
}

/* All filesets are opened, as a mount of another one gets this super block */
static int t64_load_sets(struct super_block *sb)
{
	struct t64_sb *ts = T64_SB(sb);
	struct t64_mcell *mc;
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
			continue;
		}
		if (err)
			goto out;
		ba = t64_find_in_chain(sb, false, vd, mcid, T64_BSR_BFS_ATTR,
		    sizeof(*ba), NULL, mc);
		if (IS_ERR(ba)) {
			err = PTR_ERR(ba);
			if (err != -ENODATA && err != -EUCLEAN && err != -EIO)
				goto out;
			advfs_warn(sb, "skipping fileset %u: %d\n", tag, err);
			continue;
		}
		if (le16_to_cpu(ba->state) != T64_BFS_VALID)
			continue;	/* being deleted */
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
		set->frag_tag = le32_to_cpu(ba->frag_tag.num);
		set->root_tag = le32_to_cpu(ba->root_tag.num);
		set->root_seq = le32_to_cpu(ba->root_tag.seq);
		if (ba->clone_id)
			set->orig_tag = le32_to_cpu(ba->orig_tag.num);
		memcpy(set->name, ba->name, T64_SET_NAME);
		if (le16_to_cpu(ba->flags) & T64_BFS_OUT_OF_SYNC)
			advfs_warn(sb, "clone %s is incomplete, the domain was full\n",
			    set->name);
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
			    !ts->sets[j].orig_tag)
				set->orig = &ts->sets[j];
		}
		err = set->orig_tag && !set->orig ? -EUCLEAN :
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

int advfs_tru64_fill_super(struct super_block *sb, struct fs_context *fc)
{
	const struct advfs_mount_opts *opts = fc->fs_private;
	struct inode *root = NULL;
	struct t64_sb *ts;
	u32 vd, i;
	int err;

	ts = kzalloc(sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	/* From here on advfs_tru64_kill_sb() frees everything */
	sb->s_fs_info = ts;
	sb->s_op = &t64_sops;
	sb->s_xattr = t64_xattr_handlers;
	mutex_init(&ts->free_lock);
	ts->norecovery = opts->norecovery;
	ts->experimental = opts->experimental;

	/* Version 3 allocates in units of 1 KB, and so do frags */
	if (!sb_set_blocksize(sb, 1024)) {
		advfs_err(sb, "volumes of Tru64 need a device with sectors of at most 1024 bytes\n");
		return -EINVAL;
	}
	sb->s_magic = MSFS_MAGIC;
	sb->s_flags |= SB_RDONLY;
	sb->s_time_gran = 1;
	sb->s_time_min = S32_MIN;
	sb->s_time_max = S32_MAX;
	sb->s_maxbytes = min_t(loff_t, MAX_LFS_FILESIZE,
	    (loff_t)U32_MAX * ADVFS_PGSZ);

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
		    (ts->vol[vd]->state != T64_VD_DISMOUNTED ||
		     ts->version >= T64_RBMT_VERSION))
			break;
	}
	if (vd <= T64_MAX_VD && ts->norecovery) {
		advfs_warn(sb, "the log is not replayed, files can be damaged or missing\n");
	} else if (vd <= T64_MAX_VD) {
		err = t64_replay(sb);
		if (err) {
			advfs_err(sb, "cannot replay the log: %d. Mount with norecovery to read the domain without its last changes.\n",
			    err);
			return err;
		}
	}

	err = t64_load_sets(sb);
	if (err)
		return err;
	for (i = 0; i < ts->set_count && IS_ERR_OR_NULL(root); i++) {
		if (!ts->sets[i].bad)
			root = t64_root(sb, &ts->sets[i]);
	}
	if (IS_ERR(root))
		return PTR_ERR(root);
	sb->s_root = d_make_root(root);
	if (!sb->s_root)
		return -ENOMEM;
	advfs_info(sb, "Tru64 domain, version %u, %u volumes, %u filesets, read-only\n",
	    ts->version, ts->vol_count, ts->set_count);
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

	/* The domain can be mounted already */
	if (ts->version < T64_KNOWN_VERSION &&
	    !((struct advfs_mount_opts *)fc->fs_private)->experimental)
		return invalf(fc, "a Tru64 domain of version %u needs the option experimental",
		    ts->version);

	for (i = 0; i < ts->set_count; i++) {
		if (name ? strcmp(ts->sets[i].name, name) :
		    ts->sets[i].orig_tag != 0)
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
			    ts->sets[i].orig_tag ? " (clone)" : "");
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
	unsigned long blk;
	void *page;
	u32 i;

	kill_block_super(sb);
	for (i = 0; i < ts->set_count; i++) {
		t64_file_free(&ts->sets[i].tagdir);
		t64_file_free(&ts->sets[i].frags);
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
		xa_for_each(&vol->pages, blk, page)
			kvfree(page);
		xa_destroy(&vol->pages);
		if (vol->file)
			advfs_close_volume(sb, vol->file);
		kfree(vol);
	}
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
	BUILD_BUG_ON(sizeof(struct t64_bfs_attr) != 136);
	BUILD_BUG_ON(sizeof(struct t64_stat) != 88);
	BUILD_BUG_ON(sizeof(struct t64_done) != 44);
	BUILD_BUG_ON(sizeof(struct t64_redo) != 24);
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
