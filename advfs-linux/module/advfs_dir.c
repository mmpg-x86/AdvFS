// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_dir.c -- directory operations for the advfs kernel module.
 *
 * Implements lookup and readdir (iterate_shared) using the inline
 * directory iterators from ods_dir.h and the cached extent array
 * from advfs_inode_info.
 *
 * Phase 1 Step 1.4.
 */

#include "advfs_internal.h"
#include <linux/posix_acl.h>
#include <linux/exportfs.h>
#include <linux/filelock.h>

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

/*
 * Read one directory page given the directory's cached extent map.
 * Returns 0 on success, -errno on failure.
 */
int advfs_read_dir_page(struct inode *dir, uint32_t page_idx,
    void *buf)
{
	struct advfs_volume *vol;
	advfs_blk_t vdblk;
	int err;

	if (advfs_is_shutdown(dir->i_sb))
		return -EIO;
	err = advfs_map_page(dir, page_idx, &vol, &vdblk);
	if (err)
		return err == -ENOENT ? -EIO : err;

	if (vol->io.read(vol->io.ctx, vdblk * ADVFS_PGSZ, buf,
	    ADVFS_PGSZ) != ADVFS_E_OK)
		return -EIO;

	return 0;
}

/*
 * Total directory pages from the cached extent array.
 * The terminator entry's bfPage gives the page count.
 */
static uint32_t advfs_dir_page_count(struct advfs_inode_info *ii)
{
	const struct advfs_xt_map *map;
	uint32_t pages = 0;

	rcu_read_lock();
	map = rcu_dereference(ii->xt);
	if (map && map->count >= 2)
		pages = READ_ONCE(map->e[map->count - 1].bfPage);
	rcu_read_unlock();
	return pages;
}

/* ------------------------------------------------------------------ */
/* advfs_lookup                                                       */
/* ------------------------------------------------------------------ */

/* The entry of a name */
struct advfs_dir_pos {
	uint32_t	pg;
	uint32_t	off;		/* in the page */
	uint32_t	size;
	advfs_tag_t	tag;
};

/*
 * Where a name is. -ENOENT if the directory does not have it. The caller has
 * locked the directory, except for "..", which does not use the index. index
 * says that one can be made: not if a transaction has changed the directory,
 * as this reads the pages without the change.
 */
static int advfs_dir_find(struct inode *dir, const char *name, uint32_t len,
    struct advfs_dir_pos *pos, bool index)
{
	uint32_t npages = advfs_dir_page_count(ADVFS_I(dir));
	uint32_t pages[4], i;
	int err = -ENOENT;
	uint8_t *page;
	int known = -1;

	if (len != 2 || memcmp(name, "..", 2))
		known = advfs_dindex_lookup(dir, npages, name, len, pages,
		    ARRAY_SIZE(pages), index);
	if (!known)
		return -ENOENT;
	if (known > 0)
		npages = known;

	page = kmalloc(ADVFS_PGSZ, GFP_NOFS);
	if (!page)
		return -ENOMEM;

	for (i = 0; i < npages; i++) {
		const advfs_dir_entry_t *e;
		advfs_dir_iter_t it;

		pos->pg = known > 0 ? pages[i] : i;
		err = advfs_read_dir_page(dir, pos->pg, page);
		if (err) {
			if (!advfs_is_shutdown(dir->i_sb))
				pr_warn_ratelimited("dir page %u read failed for ino %llu\n",
				    dir->i_sb->s_id, pos->pg,
				    (unsigned long long)dir->i_ino);
			break;
		}
		err = -ENOENT;

		advfs_dir_iter_init(&it, page);
		while ((e = advfs_dir_iter_next(&it)) != NULL) {
			const advfs_tag_t *ftag;

			if (ADVFS_R32(e->tag_num) == 0 ||
			    ADVFS_R16(e->namecount) != len)
				continue;
			pos->size = ADVFS_R16(e->size);
			pos->off = it.offset - pos->size;
			/* It can be the last one in the page. A damaged one
			 * does not hide the names behind it. */
			if (pos->size < offsetof(advfs_dir_entry_t, name) +
			    len || memcmp(e->name, name, len))
				continue;
			if (pos->size < ADVFS_DIR_ENTRY_TAG_OFF(len) +
			    sizeof(advfs_tag_t)) {
				advfs_corrupt(dir->i_sb, "ino %llu: a name has no room for its tag\n",
				    (unsigned long long)dir->i_ino);
				err = -EUCLEAN;
				goto out;
			}
			ftag = advfs_dir_entry_tag(e);
			pos->tag.num = ADVFS_R32(ftag->num);
			pos->tag.seq = ADVFS_R32(ftag->seq);
			err = 0;
			goto out;
		}
	}
out:
	kfree(page);
	return err;
}

static struct dentry *advfs_lookup(struct inode *dir, struct dentry *dentry,
    unsigned int flags)
{
	struct inode *inode = NULL;
	struct advfs_dir_pos pos;
	int err;

	if (dentry->d_name.len > ADVFS_DIR_MAX_NAME)
		return ERR_PTR(-ENAMETOOLONG);

	err = advfs_dir_find(dir, dentry->d_name.name, dentry->d_name.len,
	    &pos, true);
	if (!err)
		inode = advfs_iget(dir->i_sb, pos.tag);
	else if (err != -ENOENT)
		return ERR_PTR(err);
	/* A name for a file that does not exist is damage */
	if (inode == ERR_PTR(-ESTALE)) {
		advfs_corrupt(dir->i_sb, "ino %llu has a name for tag %u, which is not in use or has no links\n",
		    (unsigned long long)dir->i_ino, pos.tag.num);
		inode = ERR_PTR(-EUCLEAN);
	}
	return d_splice_alias(inode, dentry);
}

/* ------------------------------------------------------------------ */
/* File handles, for NFS and open_by_handle_at()                      */
/* ------------------------------------------------------------------ */

static struct inode *advfs_fh_inode(struct super_block *sb, u64 ino, u32 gen)
{
	advfs_tag_t tag = { .num = ino, .seq = gen };

	/* Tag 1 is the tag directory's own */
	if (ino < 2 || ino > U32_MAX)
		return ERR_PTR(-ESTALE);
	return advfs_iget(sb, tag);
}

static struct dentry *advfs_fh_to_dentry(struct super_block *sb,
    struct fid *fid, int fh_len, int fh_type)
{
	return generic_fh_to_dentry(sb, fid, fh_len, fh_type, advfs_fh_inode);
}

static struct dentry *advfs_fh_to_parent(struct super_block *sb,
    struct fid *fid, int fh_len, int fh_type)
{
	return generic_fh_to_parent(sb, fid, fh_len, fh_type, advfs_fh_inode);
}

static struct dentry *advfs_get_parent(struct dentry *child)
{
	struct advfs_dir_pos pos;
	int err = advfs_dir_find(d_inode(child), "..", 2, &pos, false);

	return err ? ERR_PTR(err) :
	    d_obtain_alias(advfs_iget(child->d_sb, pos.tag));
}

/* What nfsd has told a client must survive a crash */
static int advfs_commit_metadata(struct inode *inode)
{
	int err = advfs_sync_inode(inode);
	int ret = advfs_log_force(ADVFS_SB(inode->i_sb));

	return err ? err : ret;
}

const struct export_operations advfs_export_ops = {
	.encode_fh    = generic_encode_ino32_fh,
	.commit_metadata = advfs_commit_metadata,
	.fh_to_dentry = advfs_fh_to_dentry,
	.fh_to_parent = advfs_fh_to_parent,
	.get_parent   = advfs_get_parent,
};

/* ------------------------------------------------------------------ */
/* advfs_readdir                                                      */
/* ------------------------------------------------------------------ */

/* The last pages that advfs_dtype() has read. Files that were made one after the
 * other are next to each other in both. */
struct advfs_dtype_pages {
	advfs_tdir_pg_t		*tdir;
	advfs_bmt_page_t	*bmt;
	uint32_t		tdir_page;
	uint32_t		bmt_page;
	uint32_t		vd;		/* 0: bmt has no page */
	bool			have_tdir;
};

/*
 * The type of a file. Directories do not have it on disk, but overlayfs needs
 * it to see whiteouts, and it spares others a stat of each file.
 */
static unsigned int advfs_dtype(struct super_block *sb, uint32_t tag,
    uint32_t seq, struct advfs_dtype_pages *p)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	const advfs_tag_record_t *tr;
	const advfs_mcell_rec_t *hdr;
	struct advfs_volume *vol;
	advfs_mcell_id_t mcid;
	uint32_t vd;

	if (!p->have_tdir || p->tdir_page != tag / ADVFS_TD_TAGS_PG) {
		p->tdir_page = tag / ADVFS_TD_TAGS_PG;
		p->have_tdir = !advfs_tagdir_get(sbi, p->tdir_page, p->tdir);
		if (!p->have_tdir)
			return DT_UNKNOWN;
	}
	tr = &p->tdir->tMapA[tag % ADVFS_TD_TAGS_PG];
	if (!(ADVFS_R16(tr->u.inuse.seqNo) & ADVFS_TD_IN_USE) ||
	    ADVFS_R16(tr->u.inuse.seqNo) != seq)
		return DT_UNKNOWN;
	mcid = tr->u.inuse.bfMCId;
	vd = ADVFS_R16(tr->u.inuse.vdIndex);
	if (mcid.cell >= ADVFS_BSPG_CELLS)
		return DT_UNKNOWN;

	if (!p->vd || p->vd != vd || p->bmt_page != mcid.page) {
		vol = advfs_extent_volume(sbi, vd);
		p->vd = 0;
		if (!vol || advfs_bmt_get(vol, mcid.page, p->bmt))
			return DT_UNKNOWN;
		p->vd = vd;
		p->bmt_page = mcid.page;
	}
	/* The pages are from different times, if files come and go */
	if (ADVFS_R32(p->bmt->bsMCA[mcid.cell].tag.num) != tag)
		return DT_UNKNOWN;
	hdr = advfs_mcell_find_rec(&p->bmt->bsMCA[mcid.cell],
	    ADVFS_BMTR_FS_STAT);
	if (!hdr || hdr->bCnt < sizeof(*hdr) + sizeof(advfs_fs_stat_t))
		return DT_UNKNOWN;
	return fs_umode_to_dtype(ADVFS_R32(
	    ((const advfs_fs_stat_t *)(hdr + 1))->advfs_st_mode));
}

/* The size of the entry is right already. An empty name would be the folder itself
 * for programs, and they could go into it for ever. */
static bool advfs_dir_name_ok(const advfs_dir_entry_t *e)
{
	uint32_t len = ADVFS_R16(e->namecount);

	return len && len <= NAME_MAX &&
	    ADVFS_DIR_ENTRY_TAG_OFF(len) + sizeof(advfs_tag_t) <=
	    ADVFS_R16(e->size) &&
	    !memchr(e->name, 0, len) && !memchr(e->name, '/', len);
}

static int advfs_readdir(struct file *file, struct dir_context *ctx)
{
	struct inode *dir = file_inode(file);
	struct advfs_inode_info *dii = ADVFS_I(dir);
	uint32_t npages = advfs_dir_page_count(dii);
	struct advfs_dtype_pages types = { };
	uint32_t start_page;
	uint8_t *page_buf;
	uint32_t pg;
	int err = 0;

	if (!dir_emit_dots(file, ctx))
		return 0;

	/*
	 * Position encoding: ctx->pos 0 and 1 are used by dir_emit_dots.
	 * From pos >= 2, we encode: pos = 2 + page_idx * ADVFS_DIR_USABLE_SZ + byte_offset
	 */
	if (ctx->pos < 2)
		ctx->pos = 2;

	start_page = (ctx->pos - 2) / ADVFS_DIR_USABLE_SZ;

	page_buf = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	types.tdir = kmalloc(sizeof(*types.tdir), GFP_KERNEL);
	types.bmt = kmalloc(sizeof(*types.bmt), GFP_KERNEL);
	if (!page_buf || !types.tdir || !types.bmt) {
		err = -ENOMEM;
		goto out;
	}

	for (pg = start_page; pg < npages; pg++) {
		advfs_dir_iter_t it;
		const advfs_dir_entry_t *e;

		if (fatal_signal_pending(current)) {
			err = -EINTR;
			goto out;
		}
		cond_resched();
		err = advfs_read_dir_page(dir, pg, page_buf);
		if (err)
			goto out;

		advfs_dir_iter_init(&it, page_buf);
		while ((e = advfs_dir_iter_next(&it)) != NULL) {
			uint32_t entry_off = it.offset - ADVFS_R16(e->size);
			loff_t entry_pos;

			if (ADVFS_R32(e->tag_num) == 0)
				continue;

			/* Skip . and .. — already emitted by dir_emit_dots */
			if (ADVFS_R16(e->namecount) == 1 && e->name[0] == '.')
				continue;
			if (ADVFS_R16(e->namecount) == 2 &&
			    e->name[0] == '.' && e->name[1] == '.')
				continue;

			entry_pos = 2 + (loff_t)pg * ADVFS_DIR_USABLE_SZ +
			    entry_off;
			if (entry_pos < ctx->pos)
				continue;
			/* The type can take two more pages to read */
			if (fatal_signal_pending(current)) {
				err = -EINTR;
				goto out;
			}
			cond_resched();
			if (!advfs_dir_name_ok(e)) {
				advfs_corrupt(dir->i_sb, "ino %llu: bad name at %lld, the others are listed\n",
				    (unsigned long long)dir->i_ino,
				    entry_pos - 2);
				continue;
			}

			if (!dir_emit(ctx, e->name, ADVFS_R16(e->namecount),
			    ADVFS_R32(e->tag_num), advfs_dtype(dir->i_sb,
			    ADVFS_R32(e->tag_num),
			    ADVFS_R32(advfs_dir_entry_tag(e)->seq), &types)))
				goto out;
			ctx->pos = entry_pos + 1;
		}
	}

	/* Mark end of directory */
	ctx->pos = 2 + (loff_t)npages * ADVFS_DIR_USABLE_SZ;
out:
	kfree(types.bmt);
	kfree(types.tdir);
	kfree(page_buf);
	return err;
}

/* ------------------------------------------------------------------ */
/* Tag directory alloc/free                                           */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* FTA_BS_TAG_WRITE_V1 agent callbacks (Phase 3.1g)                  */
/* ------------------------------------------------------------------ */

/* Put val into the slot of a tag. Replay only. */
static int tag_write_replay(struct super_block *sb, const void *rec,
    uint32_t len, bool redo)
{
	const struct ftx_tag_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint32_t page, slot;
	advfs_tdir_pg_t *tdir;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;
	page = r->slot / ADVFS_TD_TAGS_PG;
	slot = r->slot % ADVFS_TD_TAGS_PG;

	/* Undo comes before redo, so the transaction that added the page may
	 * not have been replayed yet. Then there is nothing to undo. */
	if (!redo && page >= sbi->tagdir.pages)
		return 0;

	tdir = kmalloc(sizeof(*tdir), GFP_NOFS);
	if (!tdir)
		return -ENOMEM;
	err = advfs_tagdir_get(sbi, page, tdir);
	if (!err) {
		tdir->tMapA[slot] = redo ? r->new_val : r->old_val;
		err = advfs_tagdir_put(sbi, page, tdir);
	}
	kfree(tdir);
	return err;
}

int fta_tag_write_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	return tag_write_replay(sb, rec, len, true);
}

int fta_tag_write_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	return tag_write_replay(sb, rec, len, false);
}

/*
 * Recovery: FTA_BS_TAG_WRITE_V1 records carry the slot but not the free
 * list or the count in the page header. Once all slots are replayed, relink
 * the free ones of every page and count the others.
 */
static void tag_rebuild_page(advfs_tdir_pg_t *tdir, uint32_t page)
{
	uint16_t in_use = 0, dead = 0;
	uint32_t slot, head = 0;

	/* 0 ends the list, so slot 0 is not used on any page */
	for (slot = ADVFS_TD_TAGS_PG - 1; slot > 0; slot--) {
		advfs_tag_record_t *tr = &tdir->tMapA[slot];

		if (tr->u.inuse.seqNo & ADVFS_TD_IN_USE) {
			in_use++;
			continue;
		}
		if (tr->u.free_slot.seqNo == ADVFS_TD_DEAD_SLOT) {
			dead++;
			continue;
		}
		tr->u.free_slot.nextFreeMap = head;
		head = slot;
	}
	if (page == 0)
		tdir->tMapA[0].u.anchor.freeListHead = head;
	tdir->tpPgHdr.nextFreeMap = head;
	/* Dead slots stay allocated for good (see advfs_tdir_pg_hdr_t) */
	tdir->tpPgHdr.numAllocTMaps = in_use + dead;
	tdir->tpPgHdr.numDeadTMaps = dead;
}

int advfs_tag_rebuild_free_list(struct advfs_sb_info *sbi)
{
	advfs_tdir_pg_t *tdir;
	uint32_t page;
	int err = 0;

	tdir = kmalloc(sizeof(*tdir), GFP_KERNEL);
	if (!tdir)
		return -ENOMEM;

	for (page = 0; page < sbi->tagdir.pages && !err; page++) {
		err = advfs_tagdir_get(sbi, page, tdir);
		if (err)
			break;
		tag_rebuild_page(tdir, page);
		err = advfs_tagdir_put(sbi, page, tdir);
	}
	kfree(tdir);
	return err;
}

/* ------------------------------------------------------------------ */
/* Tag directory alloc/free (Phase 3.1g: FTX pin_page)               */
/* ------------------------------------------------------------------ */

/* The head of the free list of a page. Page 0 has it in two places. */
static void tag_set_free_head(advfs_tdir_pg_t *tdir, uint32_t page,
    uint32_t slot)
{
	if (page == 0)
		tdir->tMapA[0].u.anchor.freeListHead = slot;
	tdir->tpPgHdr.nextFreeMap = slot;
}

/* This slot has had all its sequence numbers. With another one, an old name or
 * handle could mean the new file. So it counts as allocated from now on. */
static void tag_retire(advfs_tdir_pg_t *tdir, uint32_t slot)
{
	tdir->tMapA[slot].u.free_slot.nextFreeMap = 0;
	tdir->tpPgHdr.numDeadTMaps++;
}

/* The first free slot of a page, 0 if there is none. Older modules have left
 * dead ones in the list, these go. */
static uint32_t tag_first_free(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle, advfs_tdir_pg_t *tdir, uint32_t page,
    struct buffer_head *bh)
{
	uint32_t slot, next;

	for (;;) {
		slot = page ? tdir->tpPgHdr.nextFreeMap :
		    tdir->tMapA[0].u.anchor.freeListHead;
		/* The caller looks at the others */
		if (!slot || slot >= ADVFS_TD_TAGS_PG ||
		    tdir->tMapA[slot].u.free_slot.seqNo != ADVFS_TD_DEAD_SLOT)
			return slot;
		next = tdir->tMapA[slot].u.free_slot.nextFreeMap;
		if (next >= ADVFS_TD_TAGS_PG)
			return slot;
		tag_retire(tdir, slot);
		tag_set_free_head(tdir, page, next);
		tdir->tpPgHdr.numAllocTMaps++;
		advfs_meta_account(handle, &sbi->tagdir, page, false);
		advfs_ftx_mark_dirty(handle, bh);
	}
}

/* Log the slot of a tag as it is now in tdir, the pinned copy of its page */
static int tag_log(struct advfs_sb_info *sbi, struct advfs_ftx_handle *handle,
    const advfs_tdir_pg_t *tdir, uint32_t num, const advfs_tag_record_t *old)
{
	struct ftx_tag_rec rec = { .version = 1, .slot = num };

	rec.old_val = *old;
	rec.new_val = tdir->tMapA[num % ADVFS_TD_TAGS_PG];
	return advfs_ftx_done(sbi, handle, FTA_BS_TAG_WRITE_V1,
	    &rec, sizeof(rec), &rec, sizeof(rec));
}

/* As a child of parent. advfs_make_file_room() has seen to a free tag. */
int advfs_tag_alloc(struct super_block *sb,
    struct advfs_ftx_handle *parent, advfs_tag_t *tag_out)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle handle;
	advfs_tag_record_t old, *tr;
	struct buffer_head *bh;
	advfs_tdir_pg_t *tdir;
	uint32_t page, slot;
	uint16_t seq;
	int err;

	err = advfs_ftx_start(sbi, parent, &handle);
	if (err)
		return err;

	mutex_lock(&sbi->tagdir_lock);

	for (;;) {
		err = advfs_meta_find_free(sbi, &sbi->tagdir, &page);
		if (err)
			goto fail;
		tdir = advfs_tagdir_pin(sbi, &handle, page, &bh);
		if (IS_ERR(tdir)) {
			err = PTR_ERR(tdir);
			goto fail;
		}
		slot = tag_first_free(sbi, &handle, tdir, page, bh);
		if (slot)
			break;
		/* This transaction has taken the last one */
		sbi->tagdir.hint = page + 1;
	}

	err = -EUCLEAN;
	if (slot >= ADVFS_TD_TAGS_PG)
		goto fail;
	tr = &tdir->tMapA[slot];
	old = *tr;
	if ((old.u.inuse.seqNo & ADVFS_TD_IN_USE) ||
	    old.u.free_slot.seqNo >= ADVFS_TD_DEAD_SLOT ||
	    old.u.free_slot.nextFreeMap >= ADVFS_TD_TAGS_PG)
		goto fail;

	/* The next slot becomes the new list head */
	seq = (old.u.free_slot.seqNo + 1) | ADVFS_TD_IN_USE;
	tr->u.inuse.seqNo = seq;
	tr->u.inuse.vdIndex = 1;
	tr->u.inuse.bfMCId.page = 0;
	tr->u.inuse.bfMCId.cell = 0;
	tag_set_free_head(tdir, page, old.u.free_slot.nextFreeMap);
	tdir->tpPgHdr.numAllocTMaps++;
	advfs_meta_account(&handle, &sbi->tagdir, page, false);

	tag_out->num = page * ADVFS_TD_TAGS_PG + slot;
	tag_out->seq = seq;

	advfs_ftx_mark_dirty(&handle, bh);

	/* Release tagdir_lock BEFORE ftx_done (lock ordering: level 5 → 4) */
	mutex_unlock(&sbi->tagdir_lock);
	return tag_log(sbi, &handle, tdir, tag_out->num, &old);

fail:
	mutex_unlock(&sbi->tagdir_lock);
	advfs_ftx_fail(sbi, &handle);
	return err;
}

/* As a child of parent */
int advfs_tag_free(struct super_block *sb,
    struct advfs_ftx_handle *parent, advfs_tag_t *tag)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint32_t page = tag->num / ADVFS_TD_TAGS_PG;
	uint32_t slot = tag->num % ADVFS_TD_TAGS_PG;
	struct advfs_ftx_handle handle;
	advfs_tag_record_t old, *tr;
	struct buffer_head *bh;
	advfs_tdir_pg_t *tdir;
	int err;

	if (slot == 0)
		return -EINVAL;

	err = advfs_ftx_start(sbi, parent, &handle);
	if (err)
		return err;

	mutex_lock(&sbi->tagdir_lock);

	tdir = advfs_tagdir_pin(sbi, &handle, page, &bh);
	if (IS_ERR(tdir)) {
		mutex_unlock(&sbi->tagdir_lock);
		advfs_ftx_fail(sbi, &handle);
		return PTR_ERR(tdir);
	}

	/* Guard: if slot is not IN_USE, skip the free to prevent
	 * double-free creating a free-list cycle (C6: exploitable
	 * via crafted image). */
	tr = &tdir->tMapA[slot];
	old = *tr;
	if (!(old.u.inuse.seqNo & ADVFS_TD_IN_USE)) {
		mutex_unlock(&sbi->tagdir_lock);
		advfs_ftx_fail(sbi, &handle);
		return 0;	/* already free — idempotent */
	}

	/* Clear IN_USE, reinsert into free list */
	tr->u.free_slot.seqNo = old.u.inuse.seqNo & ~ADVFS_TD_IN_USE;
	if (tr->u.free_slot.seqNo == ADVFS_TD_DEAD_SLOT) {
		tag_retire(tdir, slot);
	} else {
		tr->u.free_slot.nextFreeMap = page ? tdir->tpPgHdr.nextFreeMap :
		    tdir->tMapA[0].u.anchor.freeListHead;
		tag_set_free_head(tdir, page, slot);
		if (tdir->tpPgHdr.numAllocTMaps > 0)
			tdir->tpPgHdr.numAllocTMaps--;
		advfs_meta_account(&handle, &sbi->tagdir, page, true);
	}

	advfs_ftx_mark_dirty(&handle, bh);

	/* Release tagdir_lock BEFORE ftx_done */
	mutex_unlock(&sbi->tagdir_lock);
	return tag_log(sbi, &handle, tdir, tag->num, &old);
}

/* ------------------------------------------------------------------ */
/* FTA_BS_BMT_ALLOC_MCELL_V1 agent callbacks (Phase 3.1d)            */
/* ------------------------------------------------------------------ */

int fta_bmt_alloc_mcell_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	/* Redo: the cell allocation already happened in-place via pin_page.
	 * The BMT page on disk may or may not reflect it (crash timing).
	 * Since we don't store the full cell contents in the redo record
	 * (only free-list metadata), redo is a no-op for the cell contents.
	 * The free-list state is embedded in the page written by ftx_done.
	 * If the page reached disk, redo is unnecessary. If not, we can't
	 * reconstruct the cell from just the mcell_rec. Acceptable: the
	 * cell init will be re-done by the next create operation. */
	return 0;
}

/*
 * Finish a transaction level whose change is one mcell: log the mcell as it
 * is now in bmt, the pinned copy of page bmt_page of vol's BMT, or of its RBMT
 * if agent is FTA_BS_RBMT_PUT_REC_V1.
 */
int advfs_ftx_done_cell(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *handle, struct advfs_volume *vol,
    uint32_t agent, uint32_t bmt_page, const advfs_bmt_page_t *bmt,
    uint32_t cell)
{
	struct ftx_cell_rec *r;
	int err;

	r = kzalloc(sizeof(*r), GFP_NOFS);
	if (!r) {
		advfs_ftx_fail(sbi, handle);
		return -ENOMEM;
	}
	r->version = 1;
	r->vd_index = vol->vd_index;
	r->bmt_page = bmt_page;
	r->cell = cell;
	r->nextfree = bmt->nextfreeMCId;
	r->free_cnt = bmt->freeMcellCnt;
	r->mc = bmt->bsMCA[cell];

	err = advfs_ftx_done(sbi, handle, agent, r, sizeof(*r), NULL, 0);
	kfree(r);
	return err;
}

/* Replay r into the page at blk. bmt is the page afterwards. */
int advfs_cell_redo(struct advfs_volume *vol, advfs_blk_t blk,
    const struct ftx_cell_rec *r, advfs_bmt_page_t *bmt)
{
	uint64_t off = blk * ADVFS_PGSZ;

	/* mcell_alloc() takes nextfree without looking at the mcell */
	if (r->cell >= ADVFS_BSPG_CELLS || r->free_cnt > ADVFS_BSPG_CELLS ||
	    (r->free_cnt && r->nextfree.cell >= ADVFS_BSPG_CELLS))
		return -EUCLEAN;
	if (!vol->io.write)
		return -EROFS;
	if (vol->io.read(vol->io.ctx, off, bmt, sizeof(*bmt)) != ADVFS_E_OK)
		return -EIO;

	bmt->nextfreeMCId = r->nextfree;
	bmt->freeMcellCnt = r->free_cnt;
	bmt->bsMCA[r->cell] = r->mc;

	/* Checked after the change: the record may be what repairs the
	 * page, but it must not leave one that no reader accepts. */
	if (advfs_bmt_page_validate(bmt) != ADVFS_E_OK)
		return -EUCLEAN;
	return vol->io.write(vol->io.ctx, off, bmt, sizeof(*bmt)) ==
	    ADVFS_E_OK ? 0 : -EIO;
}

int fta_bmt_put_rec_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_cell_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_volume *vol;
	advfs_bmt_page_t *bmt;
	advfs_blk_t blk;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	vol = advfs_redo_volume(sbi, r->vd_index, &err);
	if (!vol)
		return err;
	err = advfs_meta_blk(&vol->bmt, r->bmt_page, &blk);
	if (err)
		return err;

	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;
	err = advfs_cell_redo(vol, blk, r, bmt);
	kfree(bmt);
	return err;
}

int fta_bmt_alloc_mcell_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_mcell_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_bmt_page_t *bmt;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	/* Undo: restore BMT free list to pre-alloc state */
	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;

	err = advfs_bmt_get(advfs_vol1(sbi), r->bmt_page, bmt);
	if (err) {
		kfree(bmt);
		return err;
	}

	/* Restore free list head and count.
	 * Use prev_free_page (not bmt_page) for correct cross-page
	 * free list restoration (review C13). */
	bmt->nextfreeMCId.cell = r->prev_free_cell;
	bmt->nextfreeMCId.page = r->prev_free_page;
	bmt->freeMcellCnt = r->prev_free_count;

	err = advfs_bmt_put(advfs_vol1(sbi), r->bmt_page, bmt);
	kfree(bmt);
	return err;
}

/*
 * FTA_BS_BMT_FREE_MCELL_V1 redo/undo — real callbacks for mcell_free.
 *
 * C2 fix: mcell_free previously reused the alloc agent whose redo was a
 * no-op. If the system crashed after log commit but before buffer
 * writeback, the free was permanently lost (leaked mcell). This redo
 * callback re-executes the free-list push from the record.
 */
int fta_bmt_free_mcell_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_mcell_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;
	if (r->cell >= ADVFS_BSPG_CELLS)
		return -EUCLEAN;

	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;

	err = advfs_bmt_get(advfs_vol1(sbi), r->bmt_page, bmt);
	if (err) {
		kfree(bmt);
		return err;
	}

	/* Idempotency (review R5 fix): check free-list-head rather than
	 * tag content.  The old check (tag.num == 0) relied on an implicit
	 * invariant that tag 0 is always the anchor; this check directly
	 * tests whether this cell is already the free-list head with the
	 * expected incremented count — semantically cleaner and robust
	 * against future refactors of tag semantics. */
	mc = &bmt->bsMCA[r->cell];
	if (bmt->nextfreeMCId.cell == r->cell &&
	    bmt->nextfreeMCId.page == r->bmt_page &&
	    bmt->freeMcellCnt > r->prev_free_count) {
		kfree(bmt);
		return 0;
	}

	/* Re-execute the free-list push */
	mc->nextMCId.cell = r->prev_free_cell;
	mc->nextMCId.page = r->prev_free_page;
	bmt->nextfreeMCId.cell = r->cell;
	bmt->nextfreeMCId.page = r->bmt_page;
	bmt->freeMcellCnt = r->prev_free_count + 1;

	/* Clear cell metadata */
	memset(&mc->tag, 0, sizeof(mc->tag));
	memset(&mc->bfSetTag, 0, sizeof(mc->bfSetTag));
	memset(mc->bsMR0, 0, ADVFS_BSC_R_SZ);

	err = advfs_bmt_put(advfs_vol1(sbi), r->bmt_page, bmt);
	kfree(bmt);
	return err;
}

int fta_bmt_free_mcell_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_mcell_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_bmt_page_t *bmt;
	int err;

	if (len < sizeof(*r))
		return -EUCLEAN;
	if (r->version != 1)
		return -EOPNOTSUPP;

	/* Undo free = restore free list to pre-free state.
	 * We cannot restore the cell contents (they were cleared),
	 * but that's acceptable: the undo path only runs during
	 * ftx_fail (before log commit), so the cell contents are
	 * still in the pinned buffer_head. */
	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;

	err = advfs_bmt_get(advfs_vol1(sbi), r->bmt_page, bmt);
	if (err) {
		kfree(bmt);
		return err;
	}

	bmt->nextfreeMCId.cell = r->prev_free_cell;
	bmt->nextfreeMCId.page = r->prev_free_page;
	bmt->freeMcellCnt = r->prev_free_count;

	err = advfs_bmt_put(advfs_vol1(sbi), r->bmt_page, bmt);
	kfree(bmt);
	return err;
}

/* ------------------------------------------------------------------ */
/* BMT mcell alloc (Phase 3.1d: FTX pin_page, no Phase 2 journal)    */
/* ------------------------------------------------------------------ */

/*
 * A primary mcell holds BSR_XTNTS and BMTR_FS_STAT and becomes the mcell the
 * tag directory names for the tag. Any other mcell of the file holds an empty
 * BSR_XTRA_XTNTS record and leaves the tag directory alone.
 * attr has the attributes of a primary mcell and is NULL for the others. If
 * from is given, the records and the link of the mcell come from there.
 */
static int mcell_alloc(struct super_block *sb,
    struct advfs_ftx_handle *parent, struct advfs_volume *vol,
    advfs_tag_t tag, const struct advfs_new_attr *attr,
    const advfs_mcell_t *from,
    advfs_mcell_id_t *mcid_out)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	advfs_mcell_id_t mcid;
	struct advfs_ftx_handle handle;
	struct buffer_head *bh;
	uint32_t page;
	int err;

	err = advfs_ftx_start(sbi, parent, &handle);
	if (err)
		return err;

	mutex_lock(&vol->bmt_alloc_lock);

	for (;;) {
		err = advfs_meta_find_free(sbi, &vol->bmt, &page);
		if (err)
			goto fail;
		bmt = advfs_bmt_pin(sbi, &handle, vol, page, &bh);
		if (IS_ERR(bmt)) {
			err = PTR_ERR(bmt);
			goto fail;
		}
		if (bmt->freeMcellCnt)
			break;
		/* This transaction has taken the last one */
		vol->bmt.hint = page + 1;
	}

	/* Take next free cell */
	mcid = bmt->nextfreeMCId;
	if (mcid.cell >= ADVFS_BSPG_CELLS) {
		err = -EUCLEAN;
		goto fail;
	}
	mcid.page = page;
	mc = &bmt->bsMCA[mcid.cell];

	/* Advance free list */
	bmt->nextfreeMCId = mc->nextMCId;
	bmt->freeMcellCnt--;
	advfs_meta_account(&handle, &vol->bmt, page, false);

	/* Initialize the cell in-place in pinned buffer */
	memset(mc, 0, sizeof(*mc));
	mc->tag = tag;
	mc->bfSetTag.num = 1;
	mc->bfSetTag.seq = (uint32_t)(ADVFS_TD_IN_USE | 1U);
	mc->nextVdIndex = 0;
	mc->nextMCId.cell = 0;
	mc->nextMCId.page = 0;

	if (from) {
		mc->nextVdIndex = from->nextVdIndex;
		mc->nextMCId = from->nextMCId;
		mc->linkSegment = from->linkSegment;
		memcpy(mc->bsMR0, from->bsMR0, sizeof(mc->bsMR0));
	} else if (!attr) {
		advfs_mcell_rec_t hdr;
		advfs_xtra_xt_t *xtra;

		hdr.bCnt = sizeof(advfs_mcell_rec_t) + sizeof(advfs_xtra_xt_t);
		hdr.type = ADVFS_BSR_XTRA_XTNTS;
		hdr.version = 0;
		memcpy(mc->bsMR0, &hdr, sizeof(hdr));
		xtra = (advfs_xtra_xt_t *)(mc->bsMR0 + sizeof(hdr));
		xtra->blksPerPage = ADVFS_PGSZ_IN_BLKS;
	} else {
		/* BSR_XTNTS (empty) + BMTR_FS_STAT */
		uint8_t *p = mc->bsMR0;
		advfs_mcell_rec_t hdr;
		advfs_extent_rec_t *xr;
		advfs_fs_stat_t *fst;

		/* BSR_XTNTS */
		hdr.bCnt = sizeof(advfs_mcell_rec_t) + sizeof(advfs_extent_rec_t);
		hdr.type = ADVFS_BSR_XTNTS;
		hdr.version = 0;
		memcpy(p, &hdr, sizeof(hdr));
		xr = (advfs_extent_rec_t *)(p + sizeof(hdr));
		memset(xr, 0, sizeof(*xr));
		xr->type = ADVFS_BSXMT_APPEND;
		xr->blksPerPage = ADVFS_PGSZ_IN_BLKS;
		xr->firstXtnt.mcellCnt = 1;
		xr->firstXtnt.xCnt = 1;
		xr->firstXtnt.bsXA[0].bfPage = 0;
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_XTNT_TERM;
		p += ((size_t)hdr.bCnt + 3U) & ~3U;

		/* BMTR_FS_STAT */
		hdr.bCnt = sizeof(advfs_mcell_rec_t) + sizeof(advfs_fs_stat_t);
		hdr.type = ADVFS_BMTR_FS_STAT;
		hdr.version = 0;
		memcpy(p, &hdr, sizeof(hdr));
		fst = (advfs_fs_stat_t *)(p + sizeof(hdr));
		memset(fst, 0, sizeof(*fst));
		fst->advfs_st_mode = ADVFS_W32(attr->mode);
		fst->advfs_st_uid = ADVFS_W32(from_kuid(sb->s_user_ns,
		    attr->uid));
		fst->advfs_st_gid = ADVFS_W32(from_kgid(sb->s_user_ns,
		    attr->gid));
		fst->advfs_st_nlink = ADVFS_W32(attr->nlink);
		fst->dir_tag.num = ADVFS_W32(attr->dir_tag.num);
		fst->dir_tag.seq = ADVFS_W32(attr->dir_tag.seq);
		fst->advfs_st_rdev = ADVFS_W32(new_encode_dev(attr->rdev));
		advfs_stat_times(fst, attr->time, attr->time, attr->time);
		p += ((size_t)hdr.bCnt + 3U) & ~3U;

		/* NIL terminator */
		memset(p, 0, sizeof(advfs_mcell_rec_t));
	}

	advfs_ftx_mark_dirty(&handle, bh);

	/* B2 fix (review): release bmt_alloc_lock BEFORE ftx_done.
	 * bmt_alloc_lock is level 5; ftx_done acquires log_lock (level 4).
	 * Holding 5 across 4 is a lock ordering violation.
	 * The pinned buffer modifications are in-memory only until the root
	 * commits them, and there is one root transaction at a time. */
	mutex_unlock(&vol->bmt_alloc_lock);

	err = advfs_ftx_done_cell(sbi, &handle, vol, FTA_BS_BMT_PUT_REC_V1,
	    page, bmt, mcid.cell);
	if (err)
		return err;

	/* Let the tag name this mcell. The slot was logged with bfMCId 0/0
	 * when the tag was allocated, so this needs a record of its own. */
	if (attr) {
		struct ftx_tag_rec redo = { .version = 1, .slot = tag.num };
		uint32_t slot = tag.num % ADVFS_TD_TAGS_PG;
		advfs_tdir_pg_t *tdir;

		err = advfs_ftx_start(sbi, parent, &handle);
		if (err)
			return err;

		mutex_lock(&sbi->tagdir_lock);
		tdir = advfs_tagdir_pin(sbi, &handle,
		    tag.num / ADVFS_TD_TAGS_PG, &bh);
		if (!IS_ERR(tdir)) {
			tdir->tMapA[slot].u.inuse.bfMCId = mcid;
			redo.new_val = tdir->tMapA[slot];
			advfs_ftx_mark_dirty(&handle, bh);
		}
		mutex_unlock(&sbi->tagdir_lock);
		if (IS_ERR(tdir)) {
			advfs_ftx_fail(sbi, &handle);
			return PTR_ERR(tdir);
		}
		err = advfs_ftx_done(sbi, &handle, FTA_BS_TAG_WRITE_V1,
		    &redo, sizeof(redo), NULL, 0);
		if (err)
			return err;
	}

	*mcid_out = mcid;
	return 0;

fail:
	mutex_unlock(&vol->bmt_alloc_lock);
	advfs_ftx_fail(sbi, &handle);
	return err;
}

/* As children of parent, after advfs_make_file_room() or
 * advfs_make_mcell_room(). Primary mcells and those of attributes are on
 * volume 1, those of extent maps on the volume that the extents are on. */
int advfs_mcell_alloc(struct super_block *sb,
    struct advfs_ftx_handle *parent, advfs_tag_t tag,
    const struct advfs_new_attr *attr, advfs_mcell_id_t *mcid_out)
{
	return mcell_alloc(sb, parent, advfs_vol1(ADVFS_SB(sb)), tag, attr,
	    NULL, mcid_out);
}

int advfs_mcell_alloc_xtra(struct super_block *sb,
    struct advfs_ftx_handle *parent, struct advfs_volume *vol,
    advfs_tag_t tag, advfs_mcell_id_t *mcid_out)
{
	return mcell_alloc(sb, parent, vol, tag, NULL, NULL, mcid_out);
}

int advfs_mcell_alloc_rec(struct super_block *sb,
    struct advfs_ftx_handle *parent, advfs_tag_t tag,
    const advfs_mcell_t *from, advfs_mcell_id_t *mcid_out)
{
	return mcell_alloc(sb, parent, advfs_vol1(ADVFS_SB(sb)), tag, NULL,
	    from, mcid_out);
}

/* ------------------------------------------------------------------ */
/* BMT mcell free (returns mcell to BMT free list on unlink)          */
/* ------------------------------------------------------------------ */

/* Only if it belongs to the file tag */
int advfs_mcell_free(struct super_block *sb,
    struct advfs_ftx_handle *parent, struct advfs_volume *vol,
    advfs_mcell_id_t mcid, uint32_t tag)
{
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle handle;
	struct buffer_head *bh;
	advfs_bmt_page_t *bmt;
	advfs_mcell_t *mc;
	int err;

	if (mcid.cell >= ADVFS_BSPG_CELLS)
		return -EINVAL;

	err = advfs_ftx_start(sbi, parent, &handle);
	if (err)
		return err;

	mutex_lock(&vol->bmt_alloc_lock);

	bmt = advfs_bmt_pin(sbi, &handle, vol, mcid.page, &bh);
	if (IS_ERR(bmt)) {
		mutex_unlock(&vol->bmt_alloc_lock);
		advfs_ftx_fail(sbi, &handle);
		return PTR_ERR(bmt);
	}

	mc = &bmt->bsMCA[mcid.cell];
	if (ADVFS_R32(mc->tag.num) != tag) {
		mutex_unlock(&vol->bmt_alloc_lock);
		advfs_ftx_fail(sbi, &handle);
		advfs_corrupt(sb, "tag %u: mcell %u/%u is of tag %u\n", tag,
		    mcid.page, mcid.cell, ADVFS_R32(mc->tag.num));
		return -EUCLEAN;
	}

	/* Push cell onto free list head */
	mc->nextMCId = bmt->nextfreeMCId;
	bmt->nextfreeMCId = mcid;
	bmt->freeMcellCnt++;
	advfs_meta_account(&handle, &vol->bmt, mcid.page, true);

	/* Clear cell contents — tag, bfSetTag, and full record area.
	 * Clearing bsMR0 prevents stale records from appearing in
	 * advfsdb/fsck or being misinterpreted on realloc (C18: dv). */
	memset(&mc->tag, 0, sizeof(mc->tag));
	memset(&mc->bfSetTag, 0, sizeof(mc->bfSetTag));
	memset(mc->bsMR0, 0, ADVFS_BSC_R_SZ);

	advfs_ftx_mark_dirty(&handle, bh);

	mutex_unlock(&vol->bmt_alloc_lock);

	return advfs_ftx_done_cell(sbi, &handle, vol, FTA_BS_BMT_PUT_REC_V1,
	    mcid.page, bmt, mcid.cell);
}

/* ------------------------------------------------------------------ */
/* Directory entry add/remove                                         */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* FTA_FS_INSERT/REMOVE agent callbacks (Phase 3.1g stubs)           */
/* ------------------------------------------------------------------ */

/*
 * Dir entry recovery helper: read a dir page by looking up the parent
 * directory's extent map from tag dir → mcell → BSR_XTNTS.
 *
 * -ENOENT if there is no such directory: a later transaction in the log
 * removed it, and its pages reached the disk. The callbacks have nothing to
 * do then.
 */
static int
dir_recovery_map(struct advfs_sb_info *sbi, uint32_t dir_tag,
    uint32_t page_idx, advfs_blk_t *vdblk_out)
{
	advfs_tdir_pg_t *tdir;
	advfs_bmt_page_t *bmt;
	advfs_tag_record_t trec;
	advfs_mcell_id_t mcid;
	struct advfs_volume *vol;
	advfs_blk_t vdblk;
	int rc;

	/* Step 1: tag dir → mcell location */
	tdir = kmalloc(sizeof(*tdir), GFP_KERNEL);
	if (!tdir)
		return -ENOMEM;
	rc = advfs_tagdir_get(sbi, dir_tag / ADVFS_TD_TAGS_PG, tdir);
	if (!rc)
		trec = tdir->tMapA[dir_tag % ADVFS_TD_TAGS_PG];
	kfree(tdir);
	if (rc)
		return rc;

	/* A free slot has no mcell: bfMCId is the free list link there */
	mcid = trec.u.inuse.bfMCId;
	if (!(trec.u.inuse.seqNo & ADVFS_TD_IN_USE))
		return -ENOENT;
	if (mcid.cell >= ADVFS_BSPG_CELLS)
		return -EUCLEAN;

	/* Step 2: mcell → BSR_XTNTS → vdblk for page_idx */
	bmt = kmalloc(sizeof(*bmt), GFP_KERNEL);
	if (!bmt)
		return -ENOMEM;
	rc = advfs_bmt_get(advfs_vol1(sbi), mcid.page, bmt);
	if (rc) {
		kfree(bmt);
		return rc;
	}
	if (bmt->bsMCA[mcid.cell].tag.num == 0)
		rc = -ENOENT;
	else if (bmt->bsMCA[mcid.cell].tag.num != dir_tag)
		rc = -EUCLEAN;
	else
		rc = advfs_mcell_map_page(sbi, &bmt->bsMCA[mcid.cell],
		    advfs_vol1(sbi)->vd_index, page_idx, &vol, &vdblk);
	kfree(bmt);
	if (rc)
		return rc;

	/* The caller reads and writes the page on volume 1 */
	if (vol != advfs_vol1(sbi))
		return -EUCLEAN;

	*vdblk_out = vdblk;
	return 0;
}

static int
dir_recovery_read_page(struct advfs_sb_info *sbi, uint32_t dir_tag,
    uint32_t page_idx, void *buf)
{
	advfs_blk_t vdblk;
	int rc;

	rc = dir_recovery_map(sbi, dir_tag, page_idx, &vdblk);
	if (rc)
		return rc;

	/* Step 3: read the dir page */
	rc = advfs_vol1(sbi)->io.read(advfs_vol1(sbi)->io.ctx,
	    vdblk * ADVFS_PGSZ, buf, ADVFS_PGSZ);
	return rc == ADVFS_E_OK ? 0 : -EIO;
}

static int
dir_recovery_write_page(struct advfs_sb_info *sbi, uint32_t dir_tag,
    uint32_t page_idx, const void *buf)
{
	advfs_blk_t vdblk;
	int rc;

	rc = dir_recovery_map(sbi, dir_tag, page_idx, &vdblk);
	if (rc)
		return rc;

	/* C8 defense-in-depth: guard against NULL io.write on RO mount.
	 * Normally unreachable because recovery is gated by j->active,
	 * but protects against future callers. */
	if (!advfs_vol1(sbi)->io.write)
		return -EROFS;
	rc = advfs_vol1(sbi)->io.write(advfs_vol1(sbi)->io.ctx,
	    vdblk * ADVFS_PGSZ, buf, ADVFS_PGSZ);
	return rc == ADVFS_E_OK ? 0 : -EIO;
}

/*
 * Version 1 records end before slot_size. The entry has to lie inside the
 * page; every callback writes at least the tag at its start.
 */
static int dir_rec_check(const struct ftx_dir_rec *r, uint32_t len)
{
	if (len < offsetof(struct ftx_dir_rec, slot_size))
		return -EUCLEAN;
	if (r->version != 1 && (r->version != 2 || len < sizeof(*r)))
		return -EOPNOTSUPP;
	if (r->entry_offset > ADVFS_DIR_USABLE_SZ - 4 ||
	    r->entry_size > ADVFS_DIR_USABLE_SZ - r->entry_offset)
		return -EUCLEAN;
	return 0;
}

int fta_dir_insert_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_dir_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint8_t *page_buf, *ent = NULL;
	uint8_t *ep;
	uint32_t entry_sz, ent_len, tag_off, slot_sz;
	int err;

	err = dir_rec_check(r, len);
	if (err)
		return err;
	/* C3 fix (review): validate untrusted namecount from log record */
	if (r->namecount > ADVFS_DIR_MAX_NAME)
		return -EUCLEAN;

	/* Invariant: r->entry_size carries the *post-absorb* expanded
	 * value (including any slack absorbed when the remainder was too
	 * small for a standalone entry).  The redo callback does NOT
	 * have its own absorb branch — it trusts entry_size to be final.
	 * If dir_add_entry's absorb logic ever changes, the redo record
	 * must continue to carry the expanded on-disk size. */
	entry_sz = r->entry_size;
	tag_off = 8U + (uint32_t)r->namecount +
	    (4U - ((uint32_t)r->namecount % 4U));
	ent_len = tag_off + 8U;
	if (entry_sz < ent_len)
		return -EUCLEAN;

	page_buf = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	ent = kzalloc(ent_len, GFP_KERNEL);
	if (!page_buf || !ent) {
		err = -ENOMEM;
		goto out;
	}

	err = dir_recovery_read_page(sbi, r->dir_tag, r->page_idx, page_buf);
	if (err) {
		if (err == -ENOENT)
			err = 0;
		goto out;
	}

	/* The entry without the slack behind its hidden tag */
	{
		uint32_t tnum_le = ADVFS_W32(r->child_tag);
		uint32_t seq_le = ADVFS_W32(r->child_seq);
		uint16_t sz16_le = ADVFS_W16((uint16_t)entry_sz);
		uint16_t nc16_le = ADVFS_W16(r->namecount);

		memcpy(ent + 0, &tnum_le, 4);
		memcpy(ent + 4, &sz16_le, 2);
		memcpy(ent + 6, &nc16_le, 2);
		memcpy(ent + 8, r->name, r->namecount);
		memcpy(ent + tag_off, &tnum_le, 4);
		memcpy(ent + tag_off + 4, &seq_le, 4);
	}

	/* Write entry at recorded offset (idempotent — absolute values) */
	ep = page_buf + r->entry_offset;

	if (r->version == 1) {
		/* The record does not say how much of the page the insert
		 * took. A free entry that is still in place tells. */
		uint32_t half = ADVFS_PGSZ / 2;
		uint32_t etag;
		uint16_t esz;

		memcpy(&etag, ep, 4);
		memcpy(&esz, ep + 4, 2);
		slot_sz = ADVFS_R16(esz);
		if (etag != 0 || slot_sz < entry_sz) {
			/* Anything else means that the insert reached the
			 * disk, in full or, if the entry lies across the
			 * two blocks of the page, with its first part. */
			if (r->entry_offset < half &&
			    r->entry_offset + ent_len > half &&
			    !memcmp(ep, ent, half - r->entry_offset)) {
				memcpy(ep, ent, ent_len);
				err = dir_recovery_write_page(sbi, r->dir_tag,
				    r->page_idx, page_buf);
			}
			goto out;
		}
	} else {
		slot_sz = r->slot_size;
	}
	if (slot_sz < entry_sz ||
	    slot_sz > ADVFS_DIR_USABLE_SZ - r->entry_offset) {
		err = -EUCLEAN;
		goto out;
	}

	memset(ep, 0, slot_sz);
	memcpy(ep, ent, ent_len);

	/* What the slot had more than the entry needs is a free entry.
	 * The page behind the slot is not part of the insert: it can hold
	 * entries that no record in the log brings back. */
	if (slot_sz - entry_sz >= ADVFS_DIR_ENTRY_MIN) {
		uint16_t rem_sz = ADVFS_W16((uint16_t)(slot_sz - entry_sz));

		memcpy(ep + entry_sz + 4, &rem_sz, 2);
	}

	err = dir_recovery_write_page(sbi, r->dir_tag, r->page_idx, page_buf);
out:
	kfree(ent);
	kfree(page_buf);
	return err;
}

int fta_dir_insert_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_dir_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint8_t *page_buf;
	uint32_t zero = 0;
	int err;

	err = dir_rec_check(r, len);
	if (err)
		return err;
	if (r->namecount > ADVFS_DIR_MAX_NAME)
		return -EUCLEAN;

	/* Undo insert = zero the tag_num (mark entry deleted) */
	page_buf = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!page_buf)
		return -ENOMEM;

	err = dir_recovery_read_page(sbi, r->dir_tag, r->page_idx, page_buf);
	if (err) {
		kfree(page_buf);
		return err == -ENOENT ? 0 : err;
	}

	memcpy(page_buf + r->entry_offset, &zero, 4);

	err = dir_recovery_write_page(sbi, r->dir_tag, r->page_idx, page_buf);
	kfree(page_buf);
	return err;
}

int fta_dir_remove_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	const struct ftx_dir_rec *r = rec;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	uint8_t *page_buf;
	uint32_t zero = 0;
	int err;

	err = dir_rec_check(r, len);
	if (err)
		return err;

	/* Redo remove = zero the tag_num (mark entry deleted) */
	page_buf = kmalloc(ADVFS_PGSZ, GFP_KERNEL);
	if (!page_buf)
		return -ENOMEM;

	err = dir_recovery_read_page(sbi, r->dir_tag, r->page_idx, page_buf);
	if (err) {
		kfree(page_buf);
		return err == -ENOENT ? 0 : err;
	}

	memcpy(page_buf + r->entry_offset, &zero, 4);

	err = dir_recovery_write_page(sbi, r->dir_tag, r->page_idx, page_buf);
	kfree(page_buf);
	return err;
}

int fta_dir_remove_undo(struct super_block *sb,
    const void *rec, uint32_t len)
{
	/* Undo remove = re-insert the entry. Use insert_redo with the
	 * same record (the dir_rec stores the full entry content). */
	return fta_dir_insert_redo(sb, rec, len);
}

/* ------------------------------------------------------------------ */
/* Directory entry add: find or make room, then pin via FTX           */
/* ------------------------------------------------------------------ */

/* Free bytes in a directory: sz of them at off in page pg */
struct advfs_dir_slot {
	uint32_t pg;
	uint32_t off;
	uint32_t sz;
};

/*
 * Find need free bytes in a row. Free entries that follow each other count as
 * one: removed names are never merged on disk, and pages full of small free
 * entries would have no room for a longer name.
 */
static int advfs_dir_find_slot(struct inode *dir, uint32_t need,
    struct advfs_dir_slot *slot)
{
	uint32_t npages = advfs_dir_page_count(ADVFS_I(dir));
	uint8_t *buf;
	uint32_t pg;

	buf = kmalloc(ADVFS_PGSZ, GFP_NOFS);
	if (!buf)
		return -ENOMEM;

	for (pg = advfs_dindex_room(dir, npages, 0, need); pg < npages;
	    pg = advfs_dindex_room(dir, npages, pg + 1, need)) {
		const advfs_dir_entry_t *e;
		uint32_t run = 0, most = 0;
		advfs_dir_iter_t it;
		int err;

		err = advfs_read_dir_page(dir, pg, buf);
		if (err) {
			kfree(buf);
			return err;
		}

		advfs_dir_iter_init(&it, buf);
		while ((e = advfs_dir_iter_next(&it)) != NULL) {
			if (ADVFS_R32(e->tag_num) != 0) {
				run = 0;
				continue;
			}
			run += ADVFS_R16(e->size);
			most = max(most, run);
			if (run < need)
				continue;
			slot->pg = pg;
			slot->off = it.offset - run;
			slot->sz = run;
			kfree(buf);
			return 0;
		}
		advfs_dindex_no_room(dir, pg, most);
	}
	kfree(buf);
	return -ENOSPC;
}

/* Write a page and wait for it. The commit that follows flushes the cache of
 * the device. */
static int advfs_write_page_sync(struct advfs_volume *vol, advfs_blk_t vdblk,
    const void *page)
{
	loff_t off = (loff_t)vdblk * ADVFS_PGSZ;

	if (vol->io.write(vol->io.ctx, off, page, ADVFS_PGSZ) != ADVFS_E_OK)
		return -EIO;
	return sync_blockdev_range(vol->bdev, off, off + ADVFS_PGSZ - 1);
}

/* Write a directory page whose entries end at off, the last one at last. It
 * is on disk before a commit can put it into the extent map. */
static int advfs_dir_write_page(struct advfs_volume *vol, advfs_blk_t vdblk,
    uint8_t *page, uint32_t last, uint32_t off)
{
	uint16_t free_le = ADVFS_W16((uint16_t)(ADVFS_DIR_USABLE_SZ - off));
	advfs_dir_block_t trailer;

	memcpy(page + off + 4, &free_le, 2);

	trailer.lastEntry_offset = ADVFS_W32(last);
	trailer.largestFreeSpace = ADVFS_W32(ADVFS_DIR_USABLE_SZ - off);
	trailer.pageType = ADVFS_W32(ADVFS_DIR_PAGE_SEQ);
	memcpy(page + ADVFS_DIR_BLOCK_OFF, &trailer, sizeof(trailer));

	return advfs_write_page_sync(vol, vdblk, page);
}

/*
 * Add an empty page to a directory. It is on disk, and in the extent map
 * there, before a transaction puts a name into it: replaying the entry looks
 * the page up through that map. A crash in between leaves an empty page.
 */
static int advfs_dir_add_page(struct inode *dir, struct advfs_dir_slot *slot)
{
	/* Journal replay of directory entries only knows volume 1 */
	struct advfs_volume *vol = advfs_vol1(ADVFS_SB(dir->i_sb));
	uint32_t pg = advfs_dir_page_count(ADVFS_I(dir));
	advfs_blk_t vdblk;
	uint8_t *page;
	int err;

	/* Without a first page there is no ".." either: an old image */
	if (pg == 0 || pg >= ADVFS_MAX_CHAIN_DEPTH)
		return -ENOSPC;

	/* Nor can the map of an old directory without attributes be written.
	 * Find that out before a block is allocated for it. */
	err = advfs_store_inode(dir);
	if (err)
		return err == -ENODATA ? -ENOSPC : err;

	page = kzalloc(ADVFS_PGSZ, GFP_NOFS);
	if (!page)
		return -ENOMEM;

	err = advfs_extent_fill(dir, pg, 1, vol, false);
	if (err < 0)
		goto out;
	err = advfs_map_page(dir, pg, &vol, &vdblk);
	if (!err)
		err = advfs_dir_write_page(vol, vdblk, page, 0, 0);
	if (!err) {
		i_size_write(dir, ((loff_t)pg + 1) * ADVFS_PGSZ);
		err = advfs_store_inode(dir);
	}
	if (err)
		advfs_shrink(dir, (loff_t)pg * ADVFS_PGSZ);
	else
		advfs_dindex_new_page(dir, pg);

	slot->pg = pg;
	slot->off = 0;
	slot->sz = ADVFS_DIR_USABLE_SZ;
out:
	kfree(page);
	return err;
}

/*
 * Find the place for a new name, in a new page if need be. The caller holds
 * the lock of the directory until advfs_dir_add_entry() has used the slot,
 * and has no transaction yet: a new page takes several of its own.
 */
static int advfs_dir_make_room(struct inode *dir, uint32_t namelen,
    struct advfs_dir_slot *slot)
{
	int err;

	if (namelen > ADVFS_DIR_MAX_NAME)
		return -ENAMETOOLONG;

	/* It can get another block */
	err = dquot_initialize(dir);
	if (err)
		return err;

	err = advfs_dir_find_slot(dir, ADVFS_DIR_ENTRY_TAG_OFF(namelen) +
	    sizeof(advfs_tag_t), slot);
	if (err == -ENOSPC)
		err = advfs_dir_add_page(dir, slot);
	return err;
}

static int advfs_dir_add_entry(struct inode *dir,
    struct advfs_ftx_handle *parent, const struct advfs_dir_slot *slot,
    const char *name, int namelen, advfs_tag_t tag)
{
	struct advfs_sb_info *sbi = ADVFS_SB(dir->i_sb);
	uint32_t found_pg = slot->pg, found_off = slot->off;
	uint32_t found_sz = slot->sz;
	uint32_t pad, entry_sz, tag_off;
	advfs_blk_t found_vdblk;
	int err;

	pad = 4U - ((uint32_t)namelen % 4U);
	entry_sz = 8U + (uint32_t)namelen + pad + 8U;

	/* FTX pin the target dir page and write entry */
	{
		struct advfs_ftx_handle handle;
		struct buffer_head *bh;
		struct ftx_dir_rec redo;
		struct advfs_volume *vol;
		uint8_t *ep;

		if (advfs_map_page(dir, found_pg, &vol, &found_vdblk))
			return -EUCLEAN;

		err = advfs_ftx_start(sbi,
		    parent ? parent : FTX_NILH, &handle);
		if (err)
			return err;

		bh = advfs_ftx_pin_page(sbi, &handle,
		    vol->bdev, found_vdblk);
		if (!bh) {
			advfs_ftx_fail(sbi, &handle);
			return -EIO;
		}

		{
			void *pbuf = advfs_ftx_pin_buf(&handle, bh);

			if (WARN_ON_ONCE(!pbuf)) {
				advfs_ftx_fail(sbi, &handle);
				return -EIO;
			}
			ep = (uint8_t *)pbuf + found_off;
		}

		memset(ep, 0, found_sz);
		{
			uint32_t tnum_le = ADVFS_W32(tag.num);
			uint16_t sz16_le = ADVFS_W16((uint16_t)entry_sz);
			uint16_t nc16_le = ADVFS_W16((uint16_t)namelen);

			memcpy(ep + 0, &tnum_le, 4);
			memcpy(ep + 4, &sz16_le, 2);
			memcpy(ep + 6, &nc16_le, 2);
		}
		memcpy(ep + 8, name, namelen);
		tag_off = 8U + (uint32_t)namelen + pad;
		{
			uint32_t tnum_le = ADVFS_W32(tag.num);
			uint32_t seq_le = ADVFS_W32(tag.seq);

			memcpy(ep + tag_off, &tnum_le, 4);
			memcpy(ep + tag_off + 4, &seq_le, 4);
		}

		/*
		 * Write a free-space remainder entry if enough room.
		 * Minimum valid entry is ADVFS_DIR_ENTRY_MIN (12) bytes.
		 * If the remainder is too small, absorb it into the
		 * current entry by expanding entry_sz (the size field
		 * already written above stays as-is — the padding is
		 * invisible to the iterator which advances by `size`).
		 */
		if (found_sz >= entry_sz + ADVFS_DIR_ENTRY_MIN) {
			uint8_t *rem = ep + entry_sz;
			uint32_t rem_tag = 0;
			uint16_t rem_sz = ADVFS_W16(
			    (uint16_t)(found_sz - entry_sz));
			uint16_t rem_nc = 0;

			memset(rem, 0, found_sz - entry_sz);
			memcpy(rem + 0, &rem_tag, 4);	/* tag_num = 0 */
			memcpy(rem + 4, &rem_sz, 2);	/* size (LE) */
			memcpy(rem + 6, &rem_nc, 2);	/* namecount = 0 */
		} else if (found_sz > entry_sz) {
			/* Remainder too small for a valid entry.
			 * Expand this entry's size to absorb the slack.
			 * Re-write the size field at ep+4.
			 *
			 * Tag location is namecount-based, not size-based
			 * (ADVFS_DIR_ENTRY_TAG_OFF uses namecount), so
			 * expanding size does not invalidate the tag
			 * (review R2 observation). */
			entry_sz = found_sz;
			{
				uint16_t expanded = ADVFS_W16(
				    (uint16_t)entry_sz);
				memcpy(ep + 4, &expanded, 2);
			}
		}

		advfs_ftx_mark_dirty(&handle, bh);

		/* Build redo record — entry_sz reflects absorbed slack
		 * so crash recovery replays the correct (expanded) size
		 * and doesn't leave dead bytes between entries (R2 fix:
		 * review NEW-1, MUST-FIX). */
		memset(&redo, 0, sizeof(redo));
		redo.version = 2;
		redo.slot_size = found_sz;
		redo.dir_tag = ADVFS_I(dir)->tag.num;
		redo.page_idx = found_pg;
		redo.entry_offset = found_off;
		redo.entry_size = (uint16_t)entry_sz;
		redo.namecount = (uint16_t)namelen;
		redo.child_tag = tag.num;
		redo.child_seq = tag.seq;
		memcpy(redo.name, name, min_t(int, namelen, 255));
		advfs_dindex_added(dir, found_pg, name, namelen);

		return advfs_ftx_done(sbi, &handle, FTA_FS_INSERT_V1,
		    &redo, sizeof(redo), &redo, sizeof(redo));
	}
}

/* ------------------------------------------------------------------ */
/* Directory entry remove (Phase 3.1g: scan-then-pin via FTX)        */
/* ------------------------------------------------------------------ */

int advfs_dir_remove_entry(struct inode *dir,
    struct advfs_ftx_handle *parent,
    const char *name, int namelen)
{
	struct advfs_sb_info *sbi = ADVFS_SB(dir->i_sb);
	struct advfs_dir_pos pos;
	advfs_blk_t found_vdblk;
	int err;

	err = advfs_dir_find(dir, name, namelen, &pos, false);
	if (err)
		return err;

	/* Phase 2: FTX pin the target dir page and zero tag_num */
	{
		struct advfs_ftx_handle handle;
		struct buffer_head *bh;
		struct ftx_dir_rec undo;
		struct advfs_volume *vol;
		uint32_t zero = 0;

		if (advfs_map_page(dir, pos.pg, &vol, &found_vdblk))
			return -EUCLEAN;

		err = advfs_ftx_start(sbi,
		    parent ? parent : FTX_NILH, &handle);
		if (err)
			return err;

		bh = advfs_ftx_pin_page(sbi, &handle,
		    vol->bdev, found_vdblk);
		if (!bh) {
			advfs_ftx_fail(sbi, &handle);
			return -EIO;
		}

		/* Zero the tag_num to mark as deleted */
		{
			void *pbuf = advfs_ftx_pin_buf(&handle, bh);

			if (WARN_ON_ONCE(!pbuf)) {
				advfs_ftx_fail(sbi, &handle);
				return -EIO;
			}
			memcpy((uint8_t *)pbuf + pos.off, &zero, 4);
		}

		advfs_ftx_mark_dirty(&handle, bh);

		/* Build undo record (for restore on ftx_fail) */
		memset(&undo, 0, sizeof(undo));
		undo.version = 2;
		undo.slot_size = pos.size;
		undo.dir_tag = ADVFS_I(dir)->tag.num;
		undo.page_idx = pos.pg;
		undo.entry_offset = pos.off;
		undo.entry_size = pos.size;
		undo.namecount = (uint16_t)namelen;
		undo.child_tag = pos.tag.num;
		undo.child_seq = pos.tag.seq;
		memcpy(undo.name, name, min_t(int, namelen, 255));
		advfs_dindex_removed(dir, pos.pg);

		return advfs_ftx_done(sbi, &handle, FTA_FS_REMOVE_V1,
		    &undo, sizeof(undo), &undo, sizeof(undo));
	}
}

/* ------------------------------------------------------------------ */
/* advfs_create                                                       */
/* ------------------------------------------------------------------ */

/* A directory gets or loses a name in the transaction of parent. Its times and
 * links are on disk with the name. */
static int advfs_dir_log_change(struct inode *dir,
    struct advfs_ftx_handle *parent)
{
	inode_set_mtime_to_ts(dir, inode_set_ctime_current(dir));
	return advfs_log_attr(dir, parent);
}

/* The transaction has been committed */
static void advfs_dir_changed(struct inode *dir)
{
	if (IS_DIRSYNC(dir))
		advfs_log_force(ADVFS_SB(dir->i_sb));
}

/* The attributes of a new file in dir, as inode_init_owner() sets them */
static void advfs_new_attr_init(struct advfs_new_attr *attr,
    advfs_idmap_t *idmap, struct inode *dir, umode_t mode, uint32_t nlink)
{
	struct user_namespace *ns = dir->i_sb->s_user_ns;

	attr->uid = mapped_fsuid(idmap, ns);
	attr->gid = mapped_fsgid(idmap, ns);
	if (dir->i_mode & S_ISGID) {
		attr->gid = dir->i_gid;
		if (S_ISDIR(mode))
			mode |= S_ISGID;
	}
	attr->mode = mode;
	attr->nlink = nlink;
	attr->dir_tag = nlink ? ADVFS_I(dir)->tag : (advfs_tag_t){ };
	attr->rdev = 0;
	attr->time = current_time(dir);
}

/*
 * A new file that has no name yet, and no links. For what takes more than one
 * transaction to complete: after a crash before it gets its name, recovery
 * deletes it, and there never is a name for something that is not complete.
 */
static struct inode *advfs_new_inode(advfs_idmap_t *idmap,
    struct inode *dir, umode_t mode, dev_t rdev)
{
	struct super_block *sb = dir->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle handle;
	struct advfs_new_attr attr;
	advfs_mcell_id_t mcid;
	struct inode *inode;
	advfs_tag_t tag;
	int tries = ADVFS_ROOM_TRIES;
	int err;

	advfs_new_attr_init(&attr, idmap, dir, mode, 0);
	attr.rdev = rdev;

	do {
		err = advfs_make_file_room(sbi);
		if (err)
			return ERR_PTR(err);
		err = advfs_ftx_start(sbi, FTX_NILH, &handle);
		if (err)
			return ERR_PTR(err);
		err = advfs_tag_alloc(sb, &handle, &tag);
		if (!err)
			err = advfs_mcell_alloc(sb, &handle, tag, &attr,
			    &mcid);
		if (err)
			advfs_ftx_fail(sbi, &handle);
	} while (err == -ENOSPC && --tries);
	if (err)
		return ERR_PTR(err);
	err = advfs_ftx_done(sbi, &handle, FTA_FS_CREATE_V1,
	    NULL, 0, NULL, 0);
	if (err)
		return ERR_PTR(err);

	inode = advfs_iget_unlinked(sb, tag);

	/* Nothing names the tag yet, so nothing else can free it */
	if (IS_ERR(inode) && !advfs_ftx_start(sbi, FTX_NILH, &handle)) {
		err = advfs_tag_free(sb, &handle, &tag);
		if (!err)
			err = advfs_mcell_free(sb, &handle,
			    advfs_vol1(ADVFS_SB(sb)), mcid, tag.num);
		if (err)
			advfs_ftx_fail(sbi, &handle);
		else
			advfs_ftx_done(sbi, &handle, FTA_FS_REMOVE_V1,
			    NULL, 0, NULL, 0);
	}
	return inode;
}

/* Give a complete inode its name in dir, and dir the link of its ".." */
static int advfs_name_inode(struct inode *dir, struct dentry *dentry,
    const struct advfs_dir_slot *slot, struct inode *inode)
{
	struct advfs_sb_info *sbi = ADVFS_SB(dir->i_sb);
	bool is_dir = S_ISDIR(inode->i_mode);
	unsigned int links = dir->i_nlink;
	struct advfs_ftx_handle handle;
	int err;

	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		return err;

	err = advfs_dir_add_entry(dir, &handle, slot, dentry->d_name.name,
	    dentry->d_name.len, ADVFS_I(inode)->tag);
	/* For a directory, "." is the second one */
	set_nlink(inode, is_dir ? 2 : 1);
	ADVFS_I(inode)->dir_tag = ADVFS_I(dir)->tag;
	if (!err)
		err = advfs_log_attr(inode, &handle);
	if (!err) {
		if (is_dir)
			inc_nlink(dir);
		err = advfs_dir_log_change(dir, &handle);
	}
	if (err) {
		/* Before the next transaction can start: it could be the one
		 * that writes these inodes */
		if (is_dir)
			set_nlink(dir, links);
		clear_nlink(inode);
		ADVFS_I(inode)->dir_tag = (advfs_tag_t){ };
		advfs_ftx_fail(sbi, &handle);
		return err;
	}
	err = advfs_ftx_done(sbi, &handle, FTA_FS_CREATE_V1, NULL, 0, NULL, 0);
	if (err) {
		if (is_dir)
			set_nlink(dir, links);
		clear_nlink(inode);
		ADVFS_I(inode)->dir_tag = (advfs_tag_t){ };
		return err;
	}
	advfs_dir_changed(dir);
	return 0;
}

/*
 * A new file with the ACLs that its directory gives it and the attributes of
 * the security module, but without a name. posix_acl_create() also applies
 * the umask.
 */
static struct inode *advfs_new_acl_inode(advfs_idmap_t *idmap,
    struct inode *dir, umode_t mode, dev_t rdev, const struct qstr *name)
{
	struct advfs_new_acl acl = { NULL };
	struct inode *inode;
	int err;

	err = posix_acl_create(dir, &mode, &acl.dfl, &acl.access);
	if (err)
		return ERR_PTR(err);
	inode = advfs_new_inode(idmap, dir, mode, rdev);
	if (!IS_ERR(inode)) {
		err = dquot_initialize(inode);
		if (!err)
			err = dquot_alloc_inode(inode);
		if (err) {
			/* It was not counted, so do not take it away again */
			dquot_drop(inode);
			inode->i_flags |= S_NOQUOTA;
		}
		if (!err)
			err = advfs_init_acl(inode, &acl);
		if (!err)
			err = advfs_init_security(inode, dir, name);
		if (err) {
			iput(inode);
			inode = ERR_PTR(err);
		}
	}
	posix_acl_release(acl.dfl);
	posix_acl_release(acl.access);
	return inode;
}

static int advfs_mknod(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode, dev_t rdev)
{
	struct super_block *sb = dir->i_sb;
	struct advfs_sb_info *sbi = ADVFS_SB(sb);
	struct advfs_ftx_handle root_handle;
	struct advfs_new_acl acl = { NULL };
	struct advfs_new_attr attr;
	umode_t acl_mode = mode;
	advfs_tag_t tag;
	advfs_mcell_id_t mcid;
	struct inode *inode;
	struct advfs_dir_slot slot;
	int tries = ADVFS_ROOM_TRIES;
	int err;

	err = advfs_dir_make_room(dir, dentry->d_name.len, &slot);
	if (err)
		return err;

	/* With ACLs, security labels or quota it takes more than one
	 * transaction */
	err = posix_acl_create(dir, &acl_mode, &acl.dfl, &acl.access);
	if (err)
		return err;
	if (acl.dfl || acl.access || advfs_has_labels(dir) ||
	    sb_any_quota_loaded(sb)) {
		posix_acl_release(acl.dfl);
		posix_acl_release(acl.access);
		inode = advfs_new_acl_inode(idmap, dir, mode, rdev,
		    &dentry->d_name);
		if (IS_ERR(inode))
			return PTR_ERR(inode);
		err = advfs_name_inode(dir, dentry, &slot, inode);
		if (err)
			iput(inode);
		else
			d_instantiate(dentry, inode);
		return err;
	}

	advfs_new_attr_init(&attr, idmap, dir, acl_mode, 1);
	attr.rdev = rdev;

again:
	err = advfs_make_file_room(sbi);
	if (err)
		return err;

	/* Root FTX: all child operations commit atomically */
	err = advfs_ftx_start(sbi, FTX_NILH, &root_handle);
	if (err)
		return err;

	err = advfs_tag_alloc(sb, &root_handle, &tag);
	if (err)
		goto fail;

	err = advfs_mcell_alloc(sb, &root_handle, tag, &attr, &mcid);
	if (err)
		goto fail;

	err = advfs_dir_add_entry(dir, &root_handle, &slot,
	    dentry->d_name.name, dentry->d_name.len, tag);
	if (!err)
		err = advfs_dir_log_change(dir, &root_handle);
	if (err)
		goto fail;

	/* Commit all child records atomically */
	err = advfs_ftx_done(sbi, &root_handle, FTA_FS_CREATE_V1,
	    NULL, 0, NULL, 0);
	if (err)
		return err;
	advfs_dir_changed(dir);

	/* The mcell on disk has everything the inode needs */
	inode = advfs_iget(sb, tag);
	if (IS_ERR(inode))
		return PTR_ERR(inode);

	d_instantiate(dentry, inode);
	return 0;

fail:
	advfs_ftx_fail(sbi, &root_handle);
	if (err == -ENOSPC && --tries)
		goto again;
	return err;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
static int advfs_create(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
#else
static int advfs_create(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode, bool excl)
#endif
{
	return advfs_mknod(idmap, dir, dentry, mode, 0);
}

/* ------------------------------------------------------------------ */
/* advfs_unlink                                                       */
/* ------------------------------------------------------------------ */

/*
 * A directory in dir is gone. Older versions of this module did not count a
 * directory that was moved to another one, so the count of dir can be too low.
 * It must not get to 0 then, or dir would be deleted with all that is in it.
 */
static void advfs_drop_parent_link(struct inode *dir)
{
	if (dir->i_nlink > 2)
		drop_nlink(dir);
	else
		pr_warn_ratelimited("directory %llu has too few links, run fsck\n",
		    dir->i_sb->s_id, (unsigned long long)dir->i_ino);
}

static int advfs_unlink(struct inode *dir, struct dentry *dentry)
{
	struct advfs_sb_info *sbi = ADVFS_SB(dir->i_sb);
	struct advfs_ftx_handle root_handle;
	struct inode *inode = d_inode(dentry);
	unsigned int links = inode->i_nlink, dir_links = dir->i_nlink;
	int err;

	err = advfs_ftx_start(sbi, FTX_NILH, &root_handle);
	if (err)
		return err;

	err = advfs_dir_remove_entry(dir, &root_handle,
	    dentry->d_name.name, dentry->d_name.len);
	if (err) {
		advfs_ftx_fail(sbi, &root_handle);
		return err;
	}

	/* An empty directory has two links (its name and "."), and rmdir
	 * removes both, and the link that its ".." was. */
	inode_set_ctime_current(inode);
	if (S_ISDIR(inode->i_mode)) {
		clear_nlink(inode);
		advfs_drop_parent_link(dir);
	} else {
		drop_nlink(inode);
	}
	err = advfs_dir_log_change(dir, &root_handle);
	/* Without a link it stays until the last user is gone, see
	 * advfs_evict_inode(), or until recovery finds it */
	if (!err)
		err = advfs_log_attr(inode, &root_handle);
	if (err)
		advfs_ftx_fail(sbi, &root_handle);
	else
		err = advfs_ftx_done(sbi, &root_handle, FTA_FS_REMOVE_V1,
		    NULL, 0, NULL, 0);
	if (err) {
		set_nlink(inode, links);
		set_nlink(dir, dir_links);
		return err;
	}

	mark_inode_dirty(inode);
	advfs_dir_changed(dir);

	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_mkdir / advfs_rmdir                                          */
/* ------------------------------------------------------------------ */

/* Write one entry at buf. Returns the entry size. */
static uint32_t advfs_dir_put_entry(uint8_t *buf, const char *name,
    uint32_t namelen, advfs_tag_t tag)
{
	uint32_t tag_off = ADVFS_DIR_ENTRY_TAG_OFF(namelen);
	uint32_t entry_sz = tag_off + sizeof(advfs_tag_t);
	uint32_t num_le = ADVFS_W32(tag.num);
	uint32_t seq_le = ADVFS_W32(tag.seq);
	uint16_t sz_le = ADVFS_W16((uint16_t)entry_sz);
	uint16_t nc_le = ADVFS_W16((uint16_t)namelen);

	memcpy(buf + 0, &num_le, 4);
	memcpy(buf + 4, &sz_le, 2);
	memcpy(buf + 6, &nc_le, 2);
	memcpy(buf + 8, name, namelen);
	memcpy(buf + tag_off, &num_le, 4);
	memcpy(buf + tag_off + 4, &seq_le, 4);
	return entry_sz;
}

/*
 * Give a new directory its first page: ".", ".." and one free entry that
 * covers the rest. Same layout as write_rootdir_page() in mkfs.
 *
 * The inode must not be reachable by name yet. On error the caller drops
 * the inode with nlink 0, and evict frees the page through the extent map.
 */
static int advfs_dir_init_page(struct inode *inode, struct inode *parent)
{
	struct super_block *sb = inode->i_sb;
	struct advfs_inode_info *ii = ADVFS_I(inode);
	/* Journal replay of directory entries only knows volume 1, where
	 * the mcell lives too. */
	struct advfs_volume *vol = advfs_vol1(ADVFS_SB(sb));
	advfs_blk_t vdblk;
	uint32_t off, last;
	uint8_t *page;
	int err;

	page = kzalloc(ADVFS_PGSZ, GFP_NOFS);
	if (!page)
		return -ENOMEM;

	err = advfs_extent_fill(inode, 0, 1, vol, false);
	if (err >= 0)
		err = advfs_map_page(inode, 0, &vol, &vdblk);
	if (err)
		goto out;

	last = advfs_dir_put_entry(page, ".", 1, ii->tag);
	off = last + advfs_dir_put_entry(page + last, "..", 2,
	    ADVFS_I(parent)->tag);
	err = advfs_dir_write_page(vol, vdblk, page, last, off);
	if (!err)
		i_size_write(inode, ADVFS_PGSZ);
out:
	kfree(page);
	return err;
}

/*
 * The directory is complete on disk before its name is added, so a crash
 * in between never leaves a broken one. Recovery deletes it.
 */
static int advfs_do_mkdir(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
{
	struct advfs_dir_slot slot;
	struct inode *inode;
	int err;

	err = advfs_dir_make_room(dir, dentry->d_name.len, &slot);
	if (err)
		return err;

	inode = advfs_new_acl_inode(idmap, dir, mode | S_IFDIR, 0,
	    &dentry->d_name);
	if (IS_ERR(inode))
		return PTR_ERR(inode);

	err = advfs_dir_init_page(inode, dir);

	/* Log the extent map ahead of any entry in this directory:
	 * replaying an entry looks the page up through that map. */
	if (!err)
		err = advfs_store_inode(inode);
	if (!err)
		err = advfs_name_inode(dir, dentry, &slot, inode);
	if (err) {
		iput(inode);
		return err;
	}

	d_instantiate(dentry, inode);
	return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
static struct dentry *advfs_mkdir(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
{
	return ERR_PTR(advfs_do_mkdir(idmap, dir, dentry, mode));
}
#else
static int advfs_mkdir(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
{
	return advfs_do_mkdir(idmap, dir, dentry, mode);
}
#endif

/* 0 if only "." and ".." are in it */
int advfs_dir_check_empty(struct inode *dir)
{
	struct advfs_inode_info *dii = ADVFS_I(dir);
	uint32_t npages = advfs_dir_page_count(dii);
	uint8_t *buf;
	uint32_t pg;
	int err = 0;

	buf = kmalloc(ADVFS_PGSZ, GFP_NOFS);
	if (!buf)
		return -ENOMEM;

	for (pg = 0; pg < npages && !err; pg++) {
		advfs_dir_iter_t it;
		const advfs_dir_entry_t *e;

		err = advfs_read_dir_page(dir, pg, buf);
		if (err)
			break;

		advfs_dir_iter_init(&it, buf);
		while ((e = advfs_dir_iter_next(&it)) != NULL) {
			uint16_t nc;

			if (ADVFS_R32(e->tag_num) == 0)
				continue;
			nc = ADVFS_R16(e->namecount);
			if (nc == 1 && e->name[0] == '.')
				continue;
			if (nc == 2 && e->name[0] == '.' && e->name[1] == '.')
				continue;
			err = -ENOTEMPTY;
			break;
		}
	}

	kfree(buf);
	return err;
}

static int advfs_rmdir(struct inode *dir, struct dentry *dentry)
{
	int err = advfs_dir_check_empty(d_inode(dentry));

	return err ? err : advfs_unlink(dir, dentry);
}

/* ------------------------------------------------------------------ */
/* advfs_rename                                                       */
/* ------------------------------------------------------------------ */

/* Let a name in a directory stand for another file */
static int advfs_dir_set_tag(struct inode *dir,
    struct advfs_ftx_handle *handle, const char *name, uint32_t len,
    advfs_tag_t tag)
{
	struct advfs_sb_info *sbi = ADVFS_SB(dir->i_sb);
	struct advfs_ftx_handle child;
	struct advfs_dir_pos pos;
	struct advfs_volume *vol;
	struct ftx_dir_rec redo;
	struct buffer_head *bh;
	uint16_t size_le;
	advfs_blk_t vdblk;
	uint8_t *page;
	int err;

	err = advfs_dir_find(dir, name, len, &pos, false);
	if (err)
		return err == -ENOENT ? -EUCLEAN : err;
	if (advfs_map_page(dir, pos.pg, &vol, &vdblk))
		return -EUCLEAN;
	bh = advfs_ftx_pin_page(sbi, handle, vol->bdev, vdblk);
	if (!bh)
		return -EIO;
	page = advfs_ftx_pin_buf(handle, bh);
	if (!page)
		return -EIO;

	advfs_dir_put_entry(page + pos.off, name, len, tag);
	/* The entry can be padded: keep its size, or the iterator would go on
	 * inside the padding */
	size_le = ADVFS_W16((uint16_t)pos.size);
	memcpy(page + pos.off + 4, &size_le, 2);
	advfs_ftx_mark_dirty(handle, bh);

	/* Replayed as an insert that takes exactly this entry */
	memset(&redo, 0, sizeof(redo));
	redo.version = 2;
	redo.slot_size = pos.size;
	redo.dir_tag = ADVFS_I(dir)->tag.num;
	redo.page_idx = pos.pg;
	redo.entry_offset = pos.off;
	redo.entry_size = (uint16_t)pos.size;
	redo.namecount = len;
	redo.child_tag = tag.num;
	redo.child_seq = tag.seq;
	memcpy(redo.name, name, len);

	err = advfs_ftx_start(sbi, handle, &child);
	if (err)
		return err;
	return advfs_ftx_done(sbi, &child, FTA_FS_INSERT_V1, &redo,
	    sizeof(redo), NULL, 0);
}

/* Point ".." of a directory that moves to another parent at that parent. */
static int advfs_dir_set_parent(struct inode *inode,
    struct advfs_ftx_handle *handle, struct inode *parent)
{
	/* Directories from before mkdir allocated a page have no ".." */
	if (advfs_dir_page_count(ADVFS_I(inode)) == 0)
		return 0;
	return advfs_dir_set_tag(inode, handle, "..", 2, ADVFS_I(parent)->tag);
}

/* rename() with RENAME_EXCHANGE: the names stay and change their files */
static int advfs_exchange(struct inode *old_dir, struct dentry *old_dentry,
    struct inode *new_dir, struct dentry *new_dentry)
{
	struct advfs_sb_info *sbi = ADVFS_SB(old_dir->i_sb);
	struct inode *a = d_inode(old_dentry), *b = d_inode(new_dentry);
	unsigned int old_links = old_dir->i_nlink;
	unsigned int new_links = new_dir->i_nlink;
	advfs_tag_t a_dir = ADVFS_I(a)->dir_tag, b_dir = ADVFS_I(b)->dir_tag;
	struct advfs_ftx_handle handle;
	int err;

	err = advfs_ftx_start(sbi, FTX_NILH, &handle);
	if (err)
		return err;

	err = advfs_dir_set_tag(old_dir, &handle, old_dentry->d_name.name,
	    old_dentry->d_name.len, ADVFS_I(b)->tag);
	if (!err)
		err = advfs_dir_set_tag(new_dir, &handle,
		    new_dentry->d_name.name, new_dentry->d_name.len,
		    ADVFS_I(a)->tag);
	if (!err && old_dir != new_dir) {
		if (S_ISDIR(a->i_mode))
			err = advfs_dir_set_parent(a, &handle, new_dir);
		if (!err && S_ISDIR(b->i_mode))
			err = advfs_dir_set_parent(b, &handle, old_dir);
		/* The links that ".." is */
		if (!err && S_ISDIR(a->i_mode) != S_ISDIR(b->i_mode)) {
			if (S_ISDIR(a->i_mode)) {
				advfs_drop_parent_link(old_dir);
				inc_nlink(new_dir);
			} else {
				inc_nlink(old_dir);
				advfs_drop_parent_link(new_dir);
			}
		}
	}
	ADVFS_I(a)->dir_tag = ADVFS_I(new_dir)->tag;
	ADVFS_I(b)->dir_tag = ADVFS_I(old_dir)->tag;
	inode_set_ctime_current(a);
	inode_set_ctime_current(b);
	if (!err)
		err = advfs_log_attr(a, &handle);
	if (!err)
		err = advfs_log_attr(b, &handle);
	if (!err)
		err = advfs_dir_log_change(old_dir, &handle);
	if (!err && old_dir != new_dir)
		err = advfs_dir_log_change(new_dir, &handle);
	if (err)
		advfs_ftx_fail(sbi, &handle);
	else
		err = advfs_ftx_done(sbi, &handle, FTA_FS_INSERT_V1, NULL, 0,
		    NULL, 0);
	if (err) {
		set_nlink(old_dir, old_links);
		set_nlink(new_dir, new_links);
		ADVFS_I(a)->dir_tag = a_dir;
		ADVFS_I(b)->dir_tag = b_dir;
		return err;
	}

	advfs_dir_changed(old_dir);
	if (new_dir != old_dir)
		advfs_dir_changed(new_dir);
	return 0;
}

static int advfs_rename(advfs_idmap_t *idmap,
    struct inode *old_dir, struct dentry *old_dentry,
    struct inode *new_dir, struct dentry *new_dentry,
    unsigned int flags)
{
	struct advfs_sb_info *sbi = ADVFS_SB(old_dir->i_sb);
	struct advfs_ftx_handle root_handle;
	struct inode *old_inode = d_inode(old_dentry);
	struct inode *new_inode = d_inode(new_dentry);
	bool is_dir = S_ISDIR(old_inode->i_mode);
	unsigned int old_links = old_dir->i_nlink;
	unsigned int new_links = new_dir->i_nlink;
	unsigned int target_links = new_inode ? new_inode->i_nlink : 0;
	advfs_tag_t old_tag = ADVFS_I(old_inode)->dir_tag;
	struct inode *whiteout = NULL;
	struct advfs_dir_slot slot;
	int err;

	if (flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE | RENAME_WHITEOUT))
		return -EINVAL;
	if (flags & RENAME_EXCHANGE)
		return advfs_exchange(old_dir, old_dentry, new_dir,
		    new_dentry);

	if (is_dir && new_inode) {
		err = advfs_dir_check_empty(new_inode);
		if (err)
			return err;
	}

	err = advfs_dir_make_room(new_dir, new_dentry->d_name.len, &slot);
	if (err)
		return err;

	/* For overlayfs: takes the old name. Without a link so far. */
	if (flags & RENAME_WHITEOUT) {
		whiteout = advfs_new_acl_inode(idmap, old_dir,
		    S_IFCHR | WHITEOUT_MODE, WHITEOUT_DEV,
		    &old_dentry->d_name);
		if (IS_ERR(whiteout))
			return PTR_ERR(whiteout);
	}

	/* Root FTX: all rename steps commit atomically.
	 * Order: remove-target → add-new → remove-source (R2-1 fix). */
	err = advfs_ftx_start(sbi, FTX_NILH, &root_handle);
	if (err) {
		iput(whiteout);
		return err;
	}

	/* Step 1: Remove target if it exists */
	if (new_inode) {
		err = advfs_dir_remove_entry(new_dir, &root_handle,
		    new_dentry->d_name.name, new_dentry->d_name.len);
		if (err)
			goto fail;
	}

	/* Step 2: Add to new dir */
	err = advfs_dir_add_entry(new_dir, &root_handle, &slot,
	    new_dentry->d_name.name, new_dentry->d_name.len,
	    ADVFS_I(old_inode)->tag);
	if (err)
		goto fail;

	/* Step 3: Remove from old dir */
	if (whiteout) {
		err = advfs_dir_set_tag(old_dir, &root_handle,
		    old_dentry->d_name.name, old_dentry->d_name.len,
		    ADVFS_I(whiteout)->tag);
		set_nlink(whiteout, 1);
		ADVFS_I(whiteout)->dir_tag = ADVFS_I(old_dir)->tag;
		if (!err)
			err = advfs_log_attr(whiteout, &root_handle);
	} else {
		err = advfs_dir_remove_entry(old_dir, &root_handle,
		    old_dentry->d_name.name, old_dentry->d_name.len);
	}
	if (err)
		goto fail;

	if (is_dir && old_dir != new_dir) {
		err = advfs_dir_set_parent(old_inode, &root_handle, new_dir);
		if (err)
			goto fail;
	}

	/* The links that the names were, in the same transaction */
	if (new_inode) {
		inode_set_ctime_current(new_inode);
		if (is_dir) {
			clear_nlink(new_inode);
			advfs_drop_parent_link(new_dir);
		} else {
			drop_nlink(new_inode);
		}
		err = advfs_log_attr(new_inode, &root_handle);
	}
	if (is_dir && old_dir != new_dir) {
		advfs_drop_parent_link(old_dir);
		inc_nlink(new_dir);
	}
	ADVFS_I(old_inode)->dir_tag = ADVFS_I(new_dir)->tag;
	inode_set_ctime_current(old_inode);
	if (!err)
		err = advfs_log_attr(old_inode, &root_handle);
	if (!err)
		err = advfs_dir_log_change(old_dir, &root_handle);
	if (!err && old_dir != new_dir)
		err = advfs_dir_log_change(new_dir, &root_handle);
	if (err)
		goto fail;

	err = advfs_ftx_done(sbi, &root_handle, FTA_FS_REMOVE_V1,
	    NULL, 0, NULL, 0);
	if (err)
		goto restore;

	if (new_inode)
		mark_inode_dirty(new_inode);
	advfs_dir_changed(old_dir);
	if (new_dir != old_dir)
		advfs_dir_changed(new_dir);
	iput(whiteout);
	return 0;

fail:
	advfs_ftx_fail(sbi, &root_handle);
restore:
	if (whiteout) {
		clear_nlink(whiteout);
		iput(whiteout);		/* deletes it */
	}
	if (new_inode)
		set_nlink(new_inode, target_links);
	ADVFS_I(old_inode)->dir_tag = old_tag;
	set_nlink(new_dir, new_links);
	set_nlink(old_dir, old_links);
	return err;
}

/* ------------------------------------------------------------------ */
/* advfs_link                                                         */
/* ------------------------------------------------------------------ */

static int advfs_link(struct dentry *old_dentry, struct inode *dir,
    struct dentry *dentry)
{
	struct advfs_sb_info *sbi = ADVFS_SB(dir->i_sb);
	struct advfs_ftx_handle root_handle;
	struct inode *inode = d_inode(old_dentry);
	advfs_tag_t old_tag = ADVFS_I(inode)->dir_tag;
	struct advfs_dir_slot slot;
	int err;

	err = advfs_dir_make_room(dir, dentry->d_name.len, &slot);
	if (err)
		return err;

	err = advfs_ftx_start(sbi, FTX_NILH, &root_handle);
	if (err)
		return err;

	err = advfs_dir_add_entry(dir, &root_handle, &slot,
	    dentry->d_name.name, dentry->d_name.len, ADVFS_I(inode)->tag);
	if (err) {
		advfs_ftx_fail(sbi, &root_handle);
		return err;
	}

	inc_nlink(inode);
	ADVFS_I(inode)->dir_tag = ADVFS_I(dir)->tag;
	inode_set_ctime_current(inode);
	err = advfs_log_attr(inode, &root_handle);
	if (!err)
		err = advfs_dir_log_change(dir, &root_handle);
	if (err)
		advfs_ftx_fail(sbi, &root_handle);
	else
		err = advfs_ftx_done(sbi, &root_handle, FTA_FS_LINK_V1,
		    NULL, 0, NULL, 0);
	if (err) {
		drop_nlink(inode);
		ADVFS_I(inode)->dir_tag = old_tag;
		return err;
	}

	mark_inode_dirty(inode);
	advfs_dir_changed(dir);
	ihold(inode);
	d_instantiate(dentry, inode);
	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_symlink                                                      */
/* ------------------------------------------------------------------ */

/* Write the target to the first page of the symlink. It is read through the
 * page cache, straight from the disk, so it has to be there and not only in
 * a buffer. */
static int advfs_symlink_fill(struct inode *inode, const char *symname,
    uint32_t len)
{
	struct advfs_volume *vol;
	advfs_blk_t vdblk;
	void *buf;
	int err;

	buf = kzalloc(ADVFS_PGSZ, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	memcpy(buf, symname, len);

	err = advfs_extent_fill(inode, 0, 1, NULL, false);
	if (err >= 0)
		err = advfs_map_page(inode, 0, &vol, &vdblk);
	if (err)
		goto out;

	err = advfs_write_page_sync(vol, vdblk, buf);
	if (!err)
		i_size_write(inode, len);
out:
	kfree(buf);
	return err;
}

/* As with mkdir, the symlink is complete before it gets its name */
static int advfs_symlink(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, const char *symname)
{
	uint32_t len = strlen(symname);
	struct advfs_dir_slot slot;
	struct inode *inode;
	int err;

	if (len >= ADVFS_PGSZ)
		return -ENAMETOOLONG;

	err = advfs_dir_make_room(dir, dentry->d_name.len, &slot);
	if (err)
		return err;

	inode = advfs_new_acl_inode(idmap, dir, S_IFLNK | 0777, 0,
	    &dentry->d_name);
	if (IS_ERR(inode))
		return PTR_ERR(inode);

	err = advfs_symlink_fill(inode, symname, len);
	if (!err)
		err = advfs_store_inode(inode);
	if (!err)
		err = advfs_name_inode(dir, dentry, &slot, inode);
	if (err) {
		iput(inode);
		return err;
	}

	d_instantiate(dentry, inode);
	return 0;
}

/* ------------------------------------------------------------------ */
/* advfs_tmpfile                                                      */
/* ------------------------------------------------------------------ */

static int advfs_tmpfile(advfs_idmap_t *idmap, struct inode *dir,
    struct file *file, umode_t mode)
{
	struct inode *inode = advfs_new_acl_inode(idmap, dir, mode, 0,
	    NULL);

	if (IS_ERR(inode))
		return PTR_ERR(inode);

	/* d_tmpfile() takes one link away */
	set_nlink(inode, 1);
	d_tmpfile(file, inode);
	return finish_open_simple(file, 0);
}

/* ------------------------------------------------------------------ */
/* Operations structs                                                 */
/* ------------------------------------------------------------------ */

const struct inode_operations advfs_dir_iops = {
	.lookup  = advfs_lookup,
	.create  = advfs_create,
	.mknod   = advfs_mknod,
	.symlink = advfs_symlink,
	.unlink  = advfs_unlink,
	.mkdir   = advfs_mkdir,
	.rmdir   = advfs_rmdir,
	.rename  = advfs_rename,
	.link    = advfs_link,
	.tmpfile = advfs_tmpfile,
	.setattr = advfs_setattr,
	.getattr = advfs_getattr,
	.listxattr = advfs_listxattr,
	.get_inode_acl = advfs_get_acl,
	.set_acl = advfs_set_acl,
	.fileattr_get = advfs_fileattr_get,
	.fileattr_set = advfs_fileattr_set,
};

const struct file_operations advfs_dir_fops = {
	.llseek         = default_llseek,
	.read           = generic_read_dir,
	.iterate_shared = advfs_readdir,
	.setlease       = generic_setlease,
	.fsync          = advfs_fsync,
	.unlocked_ioctl = advfs_ioctl,
	.compat_ioctl   = advfs_ioctl,
};
