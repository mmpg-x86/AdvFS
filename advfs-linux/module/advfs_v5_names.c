// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_names.c -- create, name, rename and delete files of version 5
 *
 * Each of these is one transaction. Only the blocks of a file that has lost its
 * last name are freed in several ones. Until then it is in the list of
 * unfinished work, and the next mount goes on if the power fails.
 *
 * The transaction changes the record of the file, and what is in the inode
 * changes when it has worked. The VFS has the locks of all folders, and of files
 * that lose or get a name.
 */

#include <linux/buffer_head.h>
#include <linux/delay.h>
#include <linux/namei.h>
#include <linux/posix_acl.h>

#include "advfs_v5.h"

/* The shortest entry. A block with less room is full. */
#define SHORTEST	24

/* The block of a folder that comes with the index. All names before it have to fit
 * into one transaction. */
#define INDEX_AT	3U

/* So many blocks are looked at for room before a large folder grows */
#define ROOM_LOOKS	16U

/* A cell has room for so much of the target of a symbolic link */
#define DATA_FIRST	(ADVFS5_CELL_ROOM - sizeof(advfs5_file_t) - 8 - 8 - \
			    sizeof(advfs5_part_t))
#define DATA_MORE	(ADVFS5_CELL_ROOM - 8 - sizeof(advfs5_part_t))

struct advfs5_cell_owner advfs_v5_file_owner(struct inode *inode)
{
	return (struct advfs5_cell_owner){
		.fileset = V5_I(inode)->set->num, .file = V5_I(inode)->file,
		.reuse = inode->i_generation };
}

/* ------------------------------------------------------------------ */
/* Records                                                            */
/* ------------------------------------------------------------------ */

/* The record in the first cell, to change it */
advfs5_file_t *advfs_v5_txn_file(struct v5_txn *t, struct inode *inode)
{
	const struct advfs5_cell_owner owner = advfs_v5_file_owner(inode);
	advfs5_cell_t *c = advfs_v5_txn_cell(t, V5_I(inode)->cell, &owner);

	return c ? (advfs5_file_t *)advfs5_cellrec_find(c, ADVFS5_CR_FILE) :
	    NULL;
}

/* What the inode has and other code changes without a transaction */
void advfs_v5_rec_from_inode(advfs5_file_t *f, struct inode *inode)
{
	struct timespec64 at = inode_get_atime(inode);
	struct timespec64 mt = inode_get_mtime(inode);
	struct timespec64 ct = inode_get_ctime(inode);

	f->mode = ADVFS_W16(inode->i_mode);
	f->uid = ADVFS_W32(i_uid_read(inode));
	f->gid = ADVFS_W32(i_gid_read(inode));
	f->atime = ADVFS_W64(at.tv_sec);
	f->atime_ns = ADVFS_W32(at.tv_nsec);
	f->mtime = ADVFS_W64(mt.tv_sec);
	f->mtime_ns = ADVFS_W32(mt.tv_nsec);
	f->ctime = ADVFS_W64(ct.tv_sec);
	f->ctime_ns = ADVFS_W32(ct.tv_nsec);
	f->flags = ADVFS_W32(V5_I(inode)->flags);
	f->project = ADVFS_W32(V5_I(inode)->project);
	f->change = ADVFS_W64(ADVFS_R64(f->change) + 1);
}

bool advfs_v5_rec_get(struct v5_txn *t, struct v5_rec *r, struct inode *inode)
{
	r->inode = inode;
	r->f = advfs_v5_txn_file(t, inode);
	if (r->f)
		advfs_v5_rec_from_inode(r->f, inode);
	return r->f;
}

void advfs_v5_rec_time(struct v5_rec *r, struct timespec64 now, bool contents)
{
	advfs5_file_t *f = r->f;

	r->contents = contents;
	f->ctime = ADVFS_W64(now.tv_sec);
	f->ctime_ns = ADVFS_W32(now.tv_nsec);
	if (contents) {
		f->mtime = f->ctime;
		f->mtime_ns = f->ctime_ns;
	}
}

static void rec_nlink(advfs5_file_t *f, int more)
{
	f->nlink = ADVFS_W32(ADVFS_R32(f->nlink) + more);
}

/* A folder gets more or fewer folders in it. With too few links it could be
 * taken for one without a name, and be deleted. */
static int folder_nlink(struct v5_txn *t, struct v5_rec *r, int more)
{
	const struct v5_inode *vi = V5_I(r->inode);

	if (more < 0 && ADVFS_R32(r->f->nlink) < 2U - more) {
		advfs_corrupt(r->inode->i_sb, "folder %llu of %s has fewer links than folders in it\n",
		    vi->file, vi->set->name);
		return advfs_v5_txn_fail(t, -EUCLEAN);
	}
	rec_nlink(r->f, more);
	return 0;
}

/* The transaction has worked, and another one cannot change the file before this
 * is done. The caller need not have the lock of the inode. */
void advfs_v5_rec_done(struct v5_rec *r)
{
	struct inode *inode = r->inode;
	const advfs5_file_t *f = &r->after;

	if (!inode)
		return;
	if (S_ISDIR(inode->i_mode))
		i_size_write(inode, ADVFS_R64(f->size));
	if (ADVFS_R32(f->nlink))
		set_nlink(inode, ADVFS_R32(f->nlink));
	else if (inode->i_nlink)
		clear_nlink(inode);
	inode->i_blocks = ADVFS_R64(f->blks) <<
	    (V5_SB(inode->i_sb)->blk_bits - SECTOR_SHIFT);
	if (r->contents)
		inode_set_mtime(inode, (s64)ADVFS_R64(f->mtime),
		    ADVFS_R32(f->mtime_ns));
	inode_set_ctime(inode, (s64)ADVFS_R64(f->ctime),
	    ADVFS_R32(f->ctime_ns));
}

/* ------------------------------------------------------------------ */
/* Entries of folders                                                 */
/* ------------------------------------------------------------------ */

static uint32_t largest_free(const void *blk)
{
	return ADVFS_R16(((const advfs5_folder_t *)(blk +
	    sizeof(advfs5_blk_t)))->largest);
}

/* A block at the end of a folder. For a new folder, parent is not NULL. */
static void *folder_grow(struct v5_txn *t, struct v5_rec *dir,
    struct inode *parent)
{
	struct super_block *sb = dir->inode->i_sb;
	struct v5_sb *vs = V5_SB(sb);
	const struct advfs5_cell_owner cell = advfs_v5_file_owner(dir->inode);
	struct v5_inode *vi = V5_I(dir->inode);
	struct advfs5_extent x = { .len = 1 }, last;
	struct advfs5_blk_owner owner;
	struct txn_map *m;
	uint64_t goal = 0;
	int64_t blks;
	void *data;

	x.off = ADVFS_R64(dir->f->size) >> vs->blk_bits;
	if (x.off && !advfs_v5_txn_lookup(t, &vi->map, x.off - 1, &last) &&
	    last.vd) {
		goal = last.blk + last.len;
		x.vd = last.vd;
	}
	owner = advfs_v5_folder_owner(dir->inode, x.off);
	if (!advfs_v5_alloc(t, &x.vd, goal, 1, &x.blk))
		return NULL;
	m = advfs_v5_txn_map(t, &vi->map, vi->cell, &cell);
	if (!m || advfs_v5_map_set(m, &x))
		return NULL;
	data = advfs_v5_init_blk(t, advfs5_addr(x.vd, x.blk), &owner);
	blks = advfs_v5_map_done(m, 1);
	if (!data || advfs_v5_txn_count(t, dir->inode, 0, blks))
		return NULL;
	/* The record can have moved */
	dir->f = advfs_v5_txn_file(t, dir->inode);
	if (!dir->f)
		return NULL;
	advfs5_folder_init(data, vs->blk_size, parent ? V5_I(parent)->file : 0,
	    parent ? parent->i_generation : 0);
	dir->f->size = ADVFS_W64((x.off + 1) << vs->blk_bits);
	return data;
}

/* The index gets all names of a block */
static int index_block(struct v5_txn *t, struct inode *dir, struct txn_map *m,
    const void *data, uint64_t blk)
{
	const uint32_t size = V5_SB(dir->i_sb)->blk_size;
	const advfs5_dirent_t *e = NULL;

	while ((e = advfs5_dirent_next(data, size, e))) {
		const struct qstr name = QSTR_INIT((const char *)(e + 1),
		    e->name_len);

		/* "." and ".." have a place of their own */
		if (!e->file || advfs_v5_is_dots(&name))
			continue;
		if (advfs_v5_names_add(m, advfs_v5_index_hash(dir, &name), blk))
			return -EIO;
	}
	return advfs_v5_txn_err(t);
}

/*
 * A block of the folder has got a name, or has lost it. The index on the disk is
 * changed with it, or does not count any more. A folder gets one when it gets the
 * block INDEX_AT, which is data then and has all names already.
 */
static int index_change(struct v5_txn *t, struct v5_rec *dir,
    const struct qstr *name, uint64_t blk, bool add, const void *data)
{
	const struct advfs5_cell_owner cell = advfs_v5_file_owner(dir->inode);
	struct v5_inode *vi = V5_I(dir->inode);
	struct v5_names *n = vi->names;
	const bool good = advfs_v5_index_good(dir->inode);
	struct txn_map *m;
	int64_t blks;
	bool made;

	if (!n)
		return 0;
	/* By a new name in the same transaction, when a file gets another one */
	made = advfs_v5_names_made(t, &n->map);
	if (n->map.here ? n->map.state != ADVFS5_INDEX_GOOD : !data && !made)
		return 0;
	m = advfs_v5_txn_map(t, &n->map, vi->cell, &cell);
	if (!m)
		return -EIO;
	if (!n->map.here && !made) {
		struct advfs5_blk_owner owner;
		struct buffer_head *bh;
		uint64_t i;

		/* It works without one too */
		if (!advfs_v5_names_room(m))
			return advfs_v5_txn_map_forget(m);
		if (n->no_room) {
			/* The last time there was no space for both */
			advfs_v5_names_old(m);
			goto done;
		}
		advfs_v5_txn_new_index(t, dir->inode);
		for (i = 0; i < blk; i++) {
			const void *p;
			int err;

			owner = advfs_v5_folder_owner(dir->inode, i);
			p = advfs_v5_txn_peek(t, &vi->map, &owner, &bh);
			if (!p)
				return -EIO;
			err = index_block(t, dir->inode, m, p, i);
			brelse(bh);
			if (err)
				return -EIO;
		}
		if (index_block(t, dir->inode, m, data, blk))
			return -EIO;
	} else if (!good && !made) {
		advfs_v5_names_old(m);
	} else {
		uint64_t hash = advfs_v5_index_hash(dir->inode, name);

		if (!made)
			advfs_v5_txn_indexed(t, dir->inode);
		if (add ? advfs_v5_names_add(m, hash, blk) :
		    advfs_v5_names_remove(m, hash, blk)) {
			if (advfs_v5_txn_err(t) == -EUCLEAN) {
				advfs_v5_index_wrong(dir->inode,
				    "a block of the index cannot be used");
				advfs_v5_txn_again(t);
			}
			return -EIO;
		}
	}
done:
	blks = advfs_v5_map_done(m, 0);
	if (advfs_v5_txn_count(t, dir->inode, 0, blks))
		return -EIO;
	/* The record can have moved */
	dir->f = advfs_v5_txn_file(t, dir->inode);
	return dir->f ? 0 : -EIO;
}

/* The longest free entry of a block, or -1 after an error */
static int block_room(struct v5_txn *t, struct inode *dir, uint64_t blk)
{
	const struct advfs5_blk_owner owner = advfs_v5_folder_owner(dir, blk);
	struct buffer_head *bh;
	const void *p = advfs_v5_txn_peek(t, &V5_I(dir)->map, &owner, &bh);
	int room = p ? largest_free(p) : -1;

	brelse(bh);
	return room;
}

/* Is there room for a name in this block, which can be a wrong number? */
static bool try_block(struct v5_txn *t, struct inode *dir, uint64_t blk,
    uint32_t need)
{
	return !advfs_v5_txn_err(t) && blk < i_size_read(dir) >>
	    V5_SB(dir->i_sb)->blk_bits && block_room(t, dir, blk) >= (int)need;
}

/*
 * A block with room for a name, in a folder with an index on the disk, or all ones if
 * it gets another block. Not all blocks are looked at: the one that got the last name,
 * those that have lost one, and if they are full some more, each time others.
 */
static uint64_t find_room(struct v5_txn *t, struct inode *dir, uint32_t need)
{
	const uint64_t blks = i_size_read(dir) >> V5_SB(dir->i_sb)->blk_bits;
	struct v5_names *n = V5_I(dir)->names;
	unsigned int i;

	if (try_block(t, dir, n->cur, need))
		return n->cur;
	for (i = 0; i < V5_NAMES_ROOM; i++) {
		if (try_block(t, dir, n->room[i], need))
			return n->room[i];
		n->room[i] = ~0ULL;
	}
	if (blks && try_block(t, dir, blks - 1, need))
		return blks - 1;
	for (i = 0; i < min_t(uint64_t, blks, ROOM_LOOKS) &&
	    !advfs_v5_txn_err(t); i++) {
		n->scan = n->scan + 1 < blks ? n->scan + 1 : 0;
		if (try_block(t, dir, n->scan, need))
			return n->scan;
	}
	return ~0ULL;
}

static int name_add(struct v5_txn *t, struct v5_rec *dir,
    const struct qstr *name, struct inode *inode)
{
	struct v5_sb *vs = V5_SB(inode->i_sb);
	struct v5_inode *vi = V5_I(dir->inode);
	const uint64_t blks = ADVFS_R64(dir->f->size) >> vs->blk_bits;
	const uint32_t need = advfs5_dirent_len(name->len);
	const bool disk = advfs_v5_index_good(dir->inode);
	uint64_t blk = disk ? find_room(t, dir->inode, need) : vi->room_blk;
	struct advfs5_blk_owner owner;
	void *data = NULL;

	for (; !disk && advfs_v5_index_room(dir->inode, need, &blk); blk++) {
		int room = block_room(t, dir->inode, blk);

		if (room < 0)
			return -EIO;
		if (room < SHORTEST && blk == vi->room_blk)
			vi->room_blk++;
		advfs_v5_index_set_room(dir->inode, blk, room);
		if (room >= need)
			break;
		cond_resched();
	}
	if (blk < blks) {
		owner = advfs_v5_folder_owner(dir->inode, blk);
		data = advfs_v5_txn_map_get(t, &vi->map, &owner);
	} else if (!advfs_v5_txn_err(t)) {
		blk = blks;
		data = folder_grow(t, dir, NULL);
	}
	if (!data)
		return -EIO;
	/* The largest free entry can be wrong on the disk */
	if (!advfs5_folder_add(data, vs->blk_size, name->name, name->len,
	    V5_I(inode)->file, inode->i_generation,
	    inode->i_mode >> ADVFS5_FT_SHIFT)) {
		advfs_corrupt(inode->i_sb, "folder %llu of %s: wrong size of the largest free entry\n",
		    vi->file, vi->set->name);
		return -EUCLEAN;
	}
	if (disk) {
		vi->names->cur = blk;
		/* It was for the time before */
		advfs_v5_index_drop(dir->inode);
	} else {
		/* Also if the transaction fails: then it has a name too many */
		advfs_v5_index_add(dir->inode, name, blk);
	}
	return index_change(t, dir, name, blk, true, blks == INDEX_AT &&
	    blk == blks ? data : NULL);
}

/* The entry with a name in the copy of its block. It has to be there. */
static advfs5_dirent_t *name_find(struct v5_txn *t, struct inode *dir,
    const struct qstr *name, void **data, uint64_t *where)
{
	struct v5_sb *vs = V5_SB(dir->i_sb);
	struct v5_inode *vi = V5_I(dir);
	struct advfs5_blk_owner owner;
	struct v5_find f;

	advfs_v5_find_begin(dir, name, &f);
	while (advfs_v5_find_next(dir, &f)) {
		struct buffer_head *bh;
		const void *p;
		bool here;

		owner = advfs_v5_folder_owner(dir, f.blk);
		p = advfs_v5_txn_peek(t, &vi->map, &owner, &bh);
		if (!p)
			return NULL;
		here = advfs5_folder_find((void *)p, vs->blk_size, name->name,
		    name->len);
		brelse(bh);
		if (here) {
			*data = advfs_v5_txn_map_get(t, &vi->map, &owner);
			*where = f.blk;
			return *data ? advfs5_folder_find(*data, vs->blk_size,
			    name->name, name->len) : NULL;
		}
		cond_resched();
	}
	if (f.disk) {
		/* The VFS has found it before */
		advfs_v5_index_wrong(dir, "a name is missing in the index");
		advfs_v5_txn_again(t);
	}
	advfs_v5_txn_fail(t, f.disk ? -EUCLEAN : -ENOENT);
	return NULL;
}

static int name_remove(struct v5_txn *t, struct v5_rec *r_dir,
    const struct qstr *name)
{
	struct inode *dir = r_dir->inode;
	struct v5_names *n = V5_I(dir)->names;
	advfs5_dirent_t *e;
	uint64_t blk;
	void *data;

	e = name_find(t, dir, name, &data, &blk);
	if (!e)
		return -EIO;
	advfs5_folder_remove(data, V5_SB(dir->i_sb)->blk_size, e);
	V5_I(dir)->room_blk = min(V5_I(dir)->room_blk, blk);
	if (n && n->room[n->next % V5_NAMES_ROOM] != blk)
		n->room[++n->next % V5_NAMES_ROOM] = blk;
	advfs_v5_index_remove(dir, blk);
	return index_change(t, r_dir, name, blk, false, NULL);
}

static int name_replace(struct v5_txn *t, struct inode *dir,
    const struct qstr *name, struct inode *inode)
{
	advfs5_dirent_t *e;
	uint64_t blk;
	void *data;

	e = name_find(t, dir, name, &data, &blk);
	if (!e)
		return -EIO;
	advfs5_folder_replace(e, V5_I(inode)->file, inode->i_generation,
	    inode->i_mode >> ADVFS5_FT_SHIFT);
	return 0;
}

/* 1 if the folder has only "." and "..", or an error */
static int folder_empty(struct inode *dir)
{
	struct v5_sb *vs = V5_SB(dir->i_sb);
	uint64_t blk, blks = i_size_read(dir) >> vs->blk_bits;

	for (blk = 0; blk < blks; blk++) {
		const struct advfs5_blk_owner owner =
		    advfs_v5_folder_owner(dir, blk);
		struct buffer_head *bh;
		bool empty;

		bh = advfs_v5_map_bread(dir->i_sb, &V5_I(dir)->map, &owner);
		if (IS_ERR(bh))
			return PTR_ERR(bh);
		empty = advfs5_folder_empty(bh->b_data, vs->blk_size);
		brelse(bh);
		if (!empty)
			return 0;
		cond_resched();
	}
	return 1;
}

/* ------------------------------------------------------------------ */
/* Unfinished work                                                    */
/* ------------------------------------------------------------------ */

static const struct advfs5_cell_owner work_cell = {
	.file = ADVFS5_FIXED_FILE(1, ADVFS5_FIXED_WORK) };
#define WORK_ADDR	advfs5_cell_addr(1, ADVFS5_FIXED_BLK, ADVFS5_FIXED_WORK)

static advfs5_work_t *work_at(void *blk, uint32_t i)
{
	return blk ? (advfs5_work_t *)(blk + sizeof(advfs5_blk_t)) + i : NULL;
}

static int work_add(struct v5_txn *t, struct inode *inode, uint32_t kind,
    uint64_t size, uint64_t *index)
{
	struct super_block *sb = inode->i_sb;
	struct v5_sb *vs = V5_SB(sb);
	const uint32_t per = advfs5_per_blk(vs->blk_size,
	    sizeof(advfs5_work_t));
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_WORK, .file = work_cell.file };
	struct advfs5_extent x = { .len = 1 };
	advfs5_work_t *w = NULL;
	struct txn_map *m;
	uint32_t i = 0, nr;
	/* A deletion takes over the entry of a truncate */
	const bool mine = V5_I(inode)->uncut && inode->i_nlink;

	if (mine)
		owner.pos = div_u64_rem(V5_I(inode)->work, per, &i);
	for (; !mine && !w && owner.pos < vs->work_blks; owner.pos++) {
		struct buffer_head *bh;
		void *p;

		p = (void *)advfs_v5_txn_peek(t, &vs->work, &owner, &bh);
		if (!p)
			return -EIO;
		/* Others change theirs meanwhile. Only a first look. */
		for (i = 0; i < per && data_race(work_at(p, i)->file); i++)
			;
		brelse(bh);
		if (i == per)
			continue;
		nr = advfs_v5_txn_mark(t);
		p = advfs_v5_txn_map_get(t, &vs->work, &owner);
		if (!p)
			return -EIO;
		/* The first ones can belong to other transactions */
		for (; i < per && !w; i++) {
			if (work_at(p, i)->file || !advfs_v5_txn_own_free(t,
			    work_at(p, i), sizeof(*w)))
				continue;
			if (!work_at(p, i)->file)
				w = work_at(p, i);
			else
				advfs_v5_txn_not_free(t);
		}
		if (advfs_v5_txn_err(t))
			return -EIO;
		if (w) {
			i--;
			break;
		}
		advfs_v5_txn_unused(t, nr);
	}
	if (mine) {
		w = work_at(advfs_v5_txn_map_get(t, &vs->work, &owner), i);
		if (w && !advfs_v5_txn_own_rest(t, w, sizeof(*w)))
			return -EIO;
	} else if (!w) {
		advfs5_cell_t *c;
		advfs5_file_t *f;

		if (!advfs_v5_txn_alone(t))
			return -EIO;
		x.off = owner.pos;
		i = 0;
		if (!advfs_v5_alloc(t, &x.vd, 0, 1, &x.blk))
			return -EIO;
		m = advfs_v5_txn_map(t, &vs->work, WORK_ADDR, &work_cell);
		if (!m || advfs_v5_map_set(m, &x))
			return -EIO;
		w = work_at(advfs_v5_init_blk(t, advfs5_addr(x.vd, x.blk),
		    &owner), 0);
		advfs_v5_map_done(m, 1);
		c = advfs_v5_txn_cell(t, WORK_ADDR, &work_cell);
		if (!c)
			return -EIO;
		f = (advfs5_file_t *)advfs5_cellrec_find(c, ADVFS5_CR_FILE);
		f->size = ADVFS_W64((x.off + 1) << vs->blk_bits);
		advfs_v5_txn_size(t, &vs->work_blks, x.off + 1);
	}
	if (!w)
		return -EIO;
	memset(w, 0, sizeof(*w));
	w->file = ADVFS_W64(V5_I(inode)->file);
	w->reuse = ADVFS_W32(inode->i_generation);
	w->kind = ADVFS_W16(kind);
	w->size = ADVFS_W64(size);
	w->fileset = ADVFS_W64(V5_I(inode)->set->num);
	*index = owner.pos * per + i;
	return 0;
}

static int work_remove(struct v5_txn *t, struct inode *inode, uint64_t index)
{
	struct v5_sb *vs = V5_SB(inode->i_sb);
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_WORK, .file = work_cell.file };
	advfs5_work_t *w;
	uint32_t i;

	owner.pos = div_u64_rem(index, advfs5_per_blk(vs->blk_size,
	    sizeof(*w)), &i);
	w = work_at(advfs_v5_txn_map_get(t, &vs->work, &owner), i);
	if (!w || !advfs_v5_txn_own_rest(t, w, sizeof(*w)))
		return -EIO;
	if (WARN_ON_ONCE(ADVFS_R64(w->file) != V5_I(inode)->file))
		return -EIO;
	memset(w, 0, sizeof(*w));
	return 0;
}

/* ------------------------------------------------------------------ */
/* Create                                                             */
/* ------------------------------------------------------------------ */

struct names;
static int rename_whiteout(struct v5_txn *t, struct names *a,
    struct inode *whiteout);
static void names_done(void *arg);

struct create {
	struct inode		*inode;		/* hashed by create_done() */
	struct inode		*dir;
	const struct qstr	*name;		/* NULL for one without */
	struct names		*rename;	/* it gets the old name */
	const char		*link;		/* target */
	uint32_t		link_len;
	struct v5_rec		dir_rec, rec;
	uint64_t		work;
	struct v5_attr		*attrs;
	bool			evm;
	bool			inserted;
};

static bool put_data(advfs5_cell_t *c, const char *data, uint32_t off,
    uint32_t len)
{
	advfs5_part_t *p = advfs5_cellrec_add(c, ADVFS5_CR_DATA,
	    sizeof(*p) + len);

	if (WARN_ON_ONCE(!p))
		return false;
	p->off = ADVFS_W32(off);
	memcpy(p + 1, data + off, len);
	return true;
}

static int put_link(struct v5_txn *t, struct create *a, advfs5_cell_t *c)
{
	struct advfs5_cell_owner owner = advfs_v5_file_owner(a->inode);
	uint32_t off, len = min_t(uint32_t, a->link_len, DATA_FIRST);
	uint64_t addr;

	if (!put_data(c, a->link, 0, len))
		return -EIO;
	for (off = len; off < a->link_len; off += len) {
		advfs5_cell_t *next;

		owner.place++;
		next = advfs_v5_new_cell(t, &owner, 0, &addr);
		if (!next)
			return -EIO;
		c->next = ADVFS_W64(addr);
		c = next;
		len = min_t(uint32_t, a->link_len - off, DATA_MORE);
		if (!put_data(c, a->link, off, len))
			return -EIO;
	}
	return 0;
}

static int create_txn(struct v5_txn *t, void *arg)
{
	struct create *a = arg;
	struct inode *inode = a->inode, *dir = a->dir;
	struct v5_inode *vi = V5_I(inode);
	struct advfs5_cell_owner owner;
	advfs5_filenum_t *num;
	advfs5_cell_t *c;
	advfs5_file_t *f;
	const struct v5_attr *attr;
	uint32_t reuse;
	int err;

	advfs_v5_txn_keep_reserve(t);
	advfs_v5_txn_use_limits(t);
	if (advfs_v5_new_num(t, vi->set, &vi->file, &reuse, &num))
		return -EIO;
	inode->i_generation = reuse;
	inode->i_ino = vi->file;
	vi->map.owner = (struct advfs5_blk_owner){
		.magic = ADVFS5_BLK_TREE, .fileset = vi->set->num,
		.file = vi->file, .reuse = reuse };
	owner = advfs_v5_file_owner(inode);
	c = advfs_v5_new_cell(t, &owner, 0, &vi->cell);
	if (!c)
		return -EIO;
	num->cell = ADVFS_W64(vi->cell);

	f = advfs5_cellrec_add(c, ADVFS5_CR_FILE, sizeof(*f));
	advfs_v5_rec_from_inode(f, inode);
	f->btime = ADVFS_W64(vi->btime.tv_sec);
	f->btime_ns = ADVFS_W32(vi->btime.tv_nsec);
	f->parent = ADVFS_W64(V5_I(dir)->file);
	f->parent_reuse = ADVFS_W32(dir->i_generation);
	f->nlink = ADVFS_W32(!a->name ? 0 : S_ISDIR(inode->i_mode) ? 2 : 1);
	f->size = ADVFS_W64(a->link_len);
	if (S_ISCHR(inode->i_mode) || S_ISBLK(inode->i_mode)) {
		f->major = ADVFS_W32(MAJOR(inode->i_rdev));
		f->minor = ADVFS_W32(MINOR(inode->i_rdev));
	}
	a->rec.inode = inode;
	a->rec.f = f;
	if (a->link && put_link(t, a, c))
		return -EIO;
	for (attr = a->attrs; attr; attr = attr->next) {
		err = advfs_v5_add_attr(t, inode, attr);
		if (err)
			return err;
	}
	if (S_ISDIR(inode->i_mode) && !folder_grow(t, &a->rec, dir))
		return -EIO;
	if (advfs_v5_txn_count(t, inode, 1, 0))
		return -EIO;
	if (a->rename) {
		if (rename_whiteout(t, a->rename, inode))
			return -EIO;
	} else if (a->name) {
		if (!advfs_v5_rec_get(t, &a->dir_rec, dir) ||
		    name_add(t, &a->dir_rec, a->name, inode))
			return -EIO;
		advfs_v5_rec_time(&a->dir_rec, inode_get_ctime(inode), true);
		if (S_ISDIR(inode->i_mode))
			rec_nlink(a->dir_rec.f, 1);
		a->dir_rec.after = *a->dir_rec.f;
	} else if (work_add(t, inode, ADVFS5_WORK_DELETE, 0, &a->work)) {
		return -EIO;
	}
	a->rec.after = *a->rec.f;
	return 0;
}

static void create_done(void *arg)
{
	struct create *a = arg;

	if (a->rename)
		names_done(a->rename);
	else
		advfs_v5_rec_done(&a->dir_rec);
	atomic64_inc(&V5_I(a->inode)->set->files);
	/* Before a file handle can find the number on the disk */
	a->inserted = !advfs_v5_insert(a->inode);
}

static int force_if_sync(struct inode *a, struct inode *b)
{
	if (!IS_DIRSYNC(a) && !(b && IS_DIRSYNC(b)))
		return 0;
	return advfs_log5_force(&V5_SB(a->i_sb)->log);
}

/* The attributes that a new file has from the start */
static int first_attrs(struct create *a, struct posix_acl *def,
    struct posix_acl *acl)
{
	int err = 0;

	if (def)
		err = advfs_v5_new_acl(&a->attrs, def, ACL_TYPE_DEFAULT);
	if (!err && acl)
		err = advfs_v5_new_acl(&a->attrs, acl, ACL_TYPE_ACCESS);
	if (!err)
		err = advfs_v5_new_security(&a->attrs, a->inode, a->dir,
		    a->name, &a->evm);
	return err;
}

static struct inode *create(advfs_idmap_t *idmap, struct inode *dir,
    const struct qstr *name, umode_t mode, dev_t rdev, const char *link,
    struct names *rename)
{
	struct create *a;
	struct super_block *sb = dir->i_sb;
	struct posix_acl *def = NULL, *acl = NULL;
	struct v5_inode *vi;
	struct inode *inode;
	int err;

	if (advfs_v5_read_only(dir))
		return ERR_PTR(-EROFS);
	if (name && name->len > ADVFS5_NAME_MAX)
		return ERR_PTR(-ENAMETOOLONG);
	if (name && advfs_v5_index_make(dir))
		return ERR_PTR(-EINTR);
	if (!S_ISLNK(mode)) {
		err = posix_acl_create(dir, &mode, &def, &acl);
		if (err)
			return ERR_PTR(err);
	}
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	inode = a ? new_inode(sb) : NULL;
	if (!inode) {
		kfree(a);
		err = -ENOMEM;
		goto out_acl;
	}
	vi = V5_I(inode);
	inode_init_owner(idmap, inode, dir, mode);
	simple_inode_init_ts(inode);
	vi->btime = inode_get_mtime(inode);
	vi->set = V5_I(dir)->set;
	/* As the files around it */
	vi->flags = V5_I(dir)->flags & (ADVFS5_FL_NOATIME |
	    ADVFS5_FL_NODUMP | ADVFS5_FL_SYNC);
	if (S_ISDIR(mode))
		vi->flags |= V5_I(dir)->flags & (ADVFS5_FL_DIRSYNC |
		    ADVFS5_FL_PROJINHERIT);
	if (V5_I(dir)->flags & ADVFS5_FL_PROJINHERIT)
		vi->project = V5_I(dir)->project;
	inode->i_rdev = rdev;
	a->inode = inode;
	a->dir = dir;
	a->name = name;
	a->rename = rename;
	if (link) {
		a->link = link;
		a->link_len = strlen(link);
		vi->tiny = kstrdup(link, GFP_KERNEL_ACCOUNT);
		err = vi->tiny ? 0 : -ENOMEM;
	} else {
		err = 0;
	}
	if (!err)
		err = first_attrs(a, def, acl);
	if (!err)
		err = advfs_v5_run_flush(sb, create_txn, create_done, a, true);
	advfs_v5_free_attrs(a->attrs);
	if (err) {
		/* There is nothing of it on the disk */
		vi->file = 0;
		set_nlink(inode, 1);
		make_bad_inode(inode);
		iput(inode);
		kfree(a);
		goto out_acl;
	}
	/* Its number was free a moment ago */
	if (WARN_ON_ONCE(!a->inserted ||
	    !advfs_v5_fill_file(inode, &a->rec.after))) {
		err = -EIO;
	} else {
		advfs_v5_set_link(inode);
		vi->work = a->work;
		cache_no_acl(inode);
		if (def)
			set_cached_acl(inode, ACL_TYPE_DEFAULT, def);
		if (acl)
			set_cached_acl(inode, ACL_TYPE_ACCESS, acl);
	}
	if (!err && a->evm && advfs_v5_new_evm(inode, dir, name))
		advfs_err(sb, "file %llu of %s has no checksum for EVM\n",
		    vi->file, vi->set->name);
	if (err && a->inserted) {
		iget_failed(inode);
	} else if (err) {
		make_bad_inode(inode);
		iput(inode);
	}
	kfree(a);
out_acl:
	posix_acl_release(def);
	posix_acl_release(acl);
	return err ? ERR_PTR(err) : inode;
}

static int create_named(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode, dev_t rdev, const char *link)
{
	struct inode *inode = create(idmap, dir, &dentry->d_name, mode, rdev,
	    link, NULL);

	if (IS_ERR(inode))
		return PTR_ERR(inode);
	d_instantiate_new(dentry, inode);
	return force_if_sync(dir, NULL);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
static int v5_create(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
#else
static int v5_create(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode, bool excl)
#endif
{
	return create_named(idmap, dir, dentry, mode, 0, NULL);
}

static int v5_mknod(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode, dev_t rdev)
{
	return create_named(idmap, dir, dentry, mode, rdev, NULL);
}

static int v5_symlink(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, const char *link)
{
	if (strlen(link) >= PATH_MAX)
		return -ENAMETOOLONG;
	return create_named(idmap, dir, dentry, S_IFLNK | 0777, 0, link);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
static struct dentry *v5_mkdir(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
{
	return ERR_PTR(create_named(idmap, dir, dentry, S_IFDIR | mode, 0,
	    NULL));
}
#else
static int v5_mkdir(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode)
{
	return create_named(idmap, dir, dentry, S_IFDIR | mode, 0, NULL);
}
#endif

static int v5_tmpfile(advfs_idmap_t *idmap, struct inode *dir,
    struct file *file, umode_t mode)
{
	struct inode *inode = create(idmap, dir, NULL, mode, 0, NULL,
	    NULL);

	if (IS_ERR(inode))
		return finish_open_simple(file, PTR_ERR(inode));
	/* d_tmpfile() takes the last name away */
	set_nlink(inode, 1);
	d_tmpfile(file, inode);
	unlock_new_inode(inode);
	return finish_open_simple(file, 0);
}

/* ------------------------------------------------------------------ */
/* Names                                                              */
/* ------------------------------------------------------------------ */

struct names {
	struct inode		*dir, *dir2;	/* dir2 can be the same */
	struct inode		*inode, *inode2;	/* the second one is that
							 * of the new name, or
							 * NULL */
	const struct qstr	*name, *name2;
	struct inode		*whiteout;	/* gets the old name, or NULL */
	bool			exchange;
	struct timespec64	now;
	struct v5_rec		r_dir, r_dir2, r_inode, r_inode2;
	uint64_t		work;
	bool			worked;		/* work is the number of an
						 * entry */
};

static void names_done(void *arg)
{
	struct names *a = arg;

	if (a->worked)
		V5_I(a->inode2 ? a->inode2 : a->inode)->work = a->work;
	advfs_v5_rec_done(&a->r_dir);
	advfs_v5_rec_done(&a->r_dir2);
	advfs_v5_rec_done(&a->r_inode);
	advfs_v5_rec_done(&a->r_inode2);
}

static int link_txn(struct v5_txn *t, void *arg)
{
	struct names *a = arg;

	advfs_v5_txn_keep_reserve(t);
	advfs_v5_txn_use_limits(t);
	a->worked = false;
	if (!advfs_v5_rec_get(t, &a->r_dir, a->dir) ||
	    !advfs_v5_rec_get(t, &a->r_inode, a->inode) ||
	    name_add(t, &a->r_dir, a->name, a->inode))
		return -EIO;
	/* O_TMPFILE, which gets its first name */
	if (!a->r_inode.f->nlink) {
		if (work_remove(t, a->inode, V5_I(a->inode)->work))
			return -EIO;
		a->r_inode.f->parent = ADVFS_W64(V5_I(a->dir)->file);
		a->r_inode.f->parent_reuse = ADVFS_W32(a->dir->i_generation);
	}
	rec_nlink(a->r_inode.f, 1);
	advfs_v5_rec_time(&a->r_inode, a->now, false);
	advfs_v5_rec_time(&a->r_dir, a->now, true);
	a->r_dir.after = *a->r_dir.f;
	a->r_inode.after = *a->r_inode.f;
	return 0;
}

/* All that is in a folder with this mark has its project */
static bool project_fits(struct inode *dir, struct inode *inode)
{
	return !(V5_I(dir)->flags & ADVFS5_FL_PROJINHERIT) ||
	    V5_I(dir)->project == V5_I(inode)->project;
}

static int v5_link(struct dentry *old, struct inode *dir,
    struct dentry *dentry)
{
	struct inode *inode = d_inode(old);
	struct names *a;
	int err;

	if (advfs_v5_read_only(dir) || advfs_v5_read_only(inode))
		return -EROFS;
	/* The VFS does it only between mounts */
	if (V5_I(dir)->set != V5_I(inode)->set || !project_fits(dir, inode))
		return -EXDEV;
	if (advfs_v5_index_make(dir))
		return -EINTR;
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	a->dir = dir;
	a->inode = inode;
	a->name = &dentry->d_name;
	a->now = current_time(inode);
	/* Without a name it was not in the list for that */
	err = V5_I(inode)->uncut ? advfs_v5_truncate(inode,
	    V5_I(inode)->disk_size, false) : 0;
	if (!err)
		err = advfs_v5_run_flush(dir->i_sb, link_txn, names_done, a,
		    true);
	if (!err) {
		ihold(inode);
		d_instantiate(dentry, inode);
		err = force_if_sync(dir, NULL);
	}
	kfree(a);
	return err;
}

/* A file loses a name, which for a folder is the only one */
static int lose_name(struct v5_txn *t, struct names *a, struct v5_rec *r)
{
	struct inode *inode = r->inode;

	if (S_ISDIR(inode->i_mode))
		r->f->nlink = 0;
	else if (r->f->nlink)
		rec_nlink(r->f, -1);
	advfs_v5_rec_time(r, a->now, false);
	r->after = *r->f;
	if (r->f->nlink)
		return 0;
	a->worked = true;
	return work_add(t, inode, ADVFS5_WORK_DELETE, 0, &a->work);
}

static int unlink_txn(struct v5_txn *t, void *arg)
{
	struct names *a = arg;

	a->worked = false;
	if (!advfs_v5_rec_get(t, &a->r_dir, a->dir) ||
	    !advfs_v5_rec_get(t, &a->r_inode, a->inode) ||
	    name_remove(t, &a->r_dir, a->name))
		return -EIO;
	if (S_ISDIR(a->inode->i_mode) && folder_nlink(t, &a->r_dir, -1))
		return -EIO;
	advfs_v5_rec_time(&a->r_dir, a->now, true);
	a->r_dir.after = *a->r_dir.f;
	return lose_name(t, a, &a->r_inode);
}

static int v5_unlink(struct inode *dir, struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	struct names *a;
	int err;

	if (advfs_v5_read_only(dir) || advfs_v5_read_only(inode))
		return -EROFS;
	if (advfs_v5_index_make(dir))
		return -EINTR;
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	a->dir = dir;
	a->inode = inode;
	a->name = &dentry->d_name;
	a->now = current_time(dir);
	err = advfs_v5_run_beside(dir->i_sb, unlink_txn, names_done, a);
	if (!err)
		err = force_if_sync(dir, NULL);
	kfree(a);
	advfs_v5_finish_lost(inode);
	return err;
}

static int v5_rmdir(struct inode *dir, struct dentry *dentry)
{
	int ret = folder_empty(d_inode(dentry));

	return ret < 0 ? ret : ret ? v5_unlink(dir, dentry) : -ENOTEMPTY;
}

/* A folder gets another parent. Files keep the one of their first name. */
static int set_parent(struct v5_txn *t, struct v5_rec *r, struct inode *from,
    struct inode *to)
{
	static const struct qstr up = QSTR_INIT("..", 2);
	struct inode *inode = r->inode;

	if (!S_ISDIR(inode->i_mode) &&
	    ADVFS_R64(r->f->parent) != V5_I(from)->file)
		return 0;
	r->f->parent = ADVFS_W64(V5_I(to)->file);
	r->f->parent_reuse = ADVFS_W32(to->i_generation);
	return S_ISDIR(inode->i_mode) ? name_replace(t, inode, &up, to) : 0;
}

static int rename_txn(struct v5_txn *t, void *arg)
{
	struct names *a = arg;
	struct inode *dir = a->dir, *dir2 = a->dir2;
	const bool move = dir != dir2;
	struct v5_rec *r_dir2 = move ? &a->r_dir2 : &a->r_dir;
	int more = 0, more2 = 0;	/* names of the folders */

	/* If a file goes away, this can free blocks */
	if (!a->inode2) {
		advfs_v5_txn_keep_reserve(t);
		advfs_v5_txn_use_limits(t);
	}
	a->worked = false;
	if (!advfs_v5_rec_get(t, &a->r_dir, dir) || (move &&
	    !advfs_v5_rec_get(t, &a->r_dir2, dir2)) ||
	    !advfs_v5_rec_get(t, &a->r_inode, a->inode) ||
	    (a->inode2 && !advfs_v5_rec_get(t, &a->r_inode2, a->inode2)))
		return -EIO;
	if (S_ISDIR(a->inode->i_mode)) {
		more--;
		more2++;
	}
	if (a->inode2 && S_ISDIR(a->inode2->i_mode)) {
		more2--;
		more += a->exchange;
	}
	if (a->inode2 ? name_replace(t, dir2, a->name2, a->inode) :
	    name_add(t, r_dir2, a->name2, a->inode))
		return -EIO;
	if (a->exchange || a->whiteout ? name_replace(t, dir, a->name,
	    a->whiteout ? a->whiteout : a->inode2) :
	    name_remove(t, &a->r_dir, a->name))
		return -EIO;
	if (move && (set_parent(t, &a->r_inode, dir, dir2) || (a->exchange &&
	    set_parent(t, &a->r_inode2, dir2, dir))))
		return -EIO;
	if (folder_nlink(t, r_dir2, more2) || folder_nlink(t, &a->r_dir, more))
		return -EIO;
	advfs_v5_rec_time(&a->r_dir, a->now, true);
	advfs_v5_rec_time(r_dir2, a->now, true);
	advfs_v5_rec_time(&a->r_inode, a->now, false);
	a->r_dir.after = *a->r_dir.f;
	r_dir2->after = *r_dir2->f;
	a->r_inode.after = *a->r_inode.f;
	if (a->exchange) {
		advfs_v5_rec_time(&a->r_inode2, a->now, false);
		a->r_inode2.after = *a->r_inode2.f;
	} else if (a->inode2) {
		return lose_name(t, a, &a->r_inode2);
	}
	return 0;
}

/* In the transaction that creates the whiteout */
static int rename_whiteout(struct v5_txn *t, struct names *a,
    struct inode *whiteout)
{
	a->whiteout = whiteout;
	return rename_txn(t, a);
}

static int v5_rename(advfs_idmap_t *idmap, struct inode *dir,
    struct dentry *dentry, struct inode *dir2, struct dentry *dentry2,
    unsigned int flags)
{
	struct inode *inode = d_inode(dentry), *inode2 = d_inode(dentry2);
	struct names *a;
	int err;

	if (flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE | RENAME_WHITEOUT))
		return -EINVAL;
	if (dentry2->d_name.len > ADVFS5_NAME_MAX)
		return -ENAMETOOLONG;
	if (advfs_v5_read_only(dir) || advfs_v5_read_only(dir2) ||
	    advfs_v5_read_only(inode) || (inode2 && advfs_v5_read_only(inode2)))
		return -EROFS;
	if (!project_fits(dir2, inode) ||
	    (flags & RENAME_EXCHANGE && !project_fits(dir, inode2)))
		return -EXDEV;
	if (inode2 && S_ISDIR(inode2->i_mode) && !(flags & RENAME_EXCHANGE)) {
		err = folder_empty(inode2);
		if (err <= 0)
			return err ? err : -ENOTEMPTY;
	}
	if (advfs_v5_index_make(dir) || advfs_v5_index_make(dir2))
		return -EINTR;
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	a->dir = dir;
	a->dir2 = dir2;
	a->inode = inode;
	a->inode2 = inode2;
	a->name = &dentry->d_name;
	a->name2 = &dentry2->d_name;
	a->exchange = flags & RENAME_EXCHANGE;
	a->now = current_time(dir);
	if (flags & RENAME_WHITEOUT) {
		inode = create(idmap, dir, a->name, S_IFCHR | WHITEOUT_MODE,
		    WHITEOUT_DEV, NULL, a);
		err = PTR_ERR_OR_ZERO(inode);
		if (!err) {
			unlock_new_inode(inode);
			iput(inode);
		}
	} else {
		err = advfs_v5_run_flush(dir->i_sb, rename_txn,
		    names_done, a, true);
	}
	if (!err)
		err = force_if_sync(dir, dir2);
	kfree(a);
	if (inode2)
		advfs_v5_finish_lost(inode2);
	return err;
}

/* ------------------------------------------------------------------ */
/* Delete                                                             */
/* ------------------------------------------------------------------ */

static unsigned int finish_test;
module_param(finish_test, uint, 0644);
MODULE_PARM_DESC(finish_test, "Version 5, for tests: truncates and deletions that a crash has interrupted are finished after the mount, with so many ms before each transaction");

struct cut {
	struct inode	*inode;
	uint64_t	end;		/* blocks that stay */
	bool		sized;		/* the file gets a new size */
	uint64_t	size;
	bool		more;
	bool		worked;
	uint64_t	work;
	struct v5_rec	rec;
};

/* After a crash, the blocks behind the new end of a file have to go before it
 * can grow. A file without a name is in the list already, for all its blocks. */
static int cut_work(struct v5_txn *t, struct cut *a)
{
	struct v5_inode *vi = V5_I(a->inode);

	if (!a->inode->i_nlink)
		return 0;
	if (vi->uncut)
		return a->more ? 0 : work_remove(t, a->inode, vi->work);
	if (!a->more || !a->sized)
		return 0;
	a->worked = true;
	return work_add(t, a->inode, ADVFS5_WORK_TRUNCATE, a->size, &a->work);
}

/* Free blocks from the end, as many as fit in a transaction */
static int cut_txn(struct v5_txn *t, void *arg)
{
	struct cut *a = arg;
	struct inode *inode = a->inode;
	struct v5_inode *vi = V5_I(inode);
	struct v5_sb *vs = V5_SB(inode->i_sb);
	const uint32_t bits = advfs5_group_blks(vs->blk_size);
	const struct advfs5_cell_owner owner = advfs_v5_file_owner(inode);
	struct advfs5_extent x;
	struct txn_map *m;
	uint64_t len = 0;
	int64_t blks;

	a->more = a->worked = false;
	if (!advfs_v5_rec_get(t, &a->rec, inode))
		return -EIO;
	if (a->sized)
		a->rec.f->size = ADVFS_W64(a->size);
	/* A cell that is full of other things has no room for a map */
	if (!vi->map.list && !vi->map.height) {
		a->rec.after = *a->rec.f;
		return cut_work(t, a);
	}
	a->more = true;
	m = advfs_v5_txn_map(t, &vi->map, vi->cell, &owner);
	while (m && !advfs_v5_txn_half_full(t)) {
		uint64_t stop = a->end;

		if (!advfs_v5_map_last(m, &x))
			return -EIO;
		/* So that the blocks are in few areas */
		if (x.vd && x.off + x.len > stop + 2ULL * bits)
			stop = x.off + x.len - 2ULL * bits;
		if (advfs_v5_map_cut(m, stop, &x))
			return -EIO;
		if (!x.len) {
			a->more = false;
			break;
		}
		if (!x.vd)
			continue;
		len += x.len;
		if (advfs_v5_free(t, x.vd, x.blk, x.len,
		    S_ISDIR(inode->i_mode)))
			return -EIO;
	}
	if (!m || !advfs_v5_map_last(m, &x))
		return -EIO;
	blks = advfs_v5_map_done(m, -(int64_t)len);
	a->rec.f = advfs_v5_txn_file(t, inode);
	if (!a->rec.f)
		return -EIO;
	/* A folder has no holes */
	if (S_ISDIR(inode->i_mode))
		a->rec.f->size = ADVFS_W64((x.off + x.len) << vs->blk_bits);
	a->rec.after = *a->rec.f;
	if (cut_work(t, a))
		return -EIO;
	return advfs_v5_txn_count(t, inode, 0, blks);
}

static void cut_done(void *arg)
{
	struct cut *a = arg;
	struct v5_inode *vi = V5_I(a->inode);

	advfs_v5_rec_done(&a->rec);
	if (a->worked)
		vi->work = a->work;
	if (a->sized || vi->uncut)
		vi->uncut = a->more;
	if (a->sized)
		vi->disk_size = a->size;
	a->sized = false;
}

/* Does the end of an interrupted deletion have to wait for the next mount? */
static bool finish_stopped(struct inode *inode)
{
	const unsigned int ms = READ_ONCE(finish_test);

	if (!V5_I(inode)->unfinished)
		return false;
	if (ms)
		msleep(ms);
	return READ_ONCE(V5_SB(inode->i_sb)->finish_stop);
}

/* With gone, the file has no name and no user */
static int cut(struct inode *inode, uint64_t blks, bool sized, uint64_t size,
    bool gone)
{
	struct v5_map *map = &V5_I(inode)->map;
	struct cut *a;
	int err;

	if (!map->list && !map->height && !sized)
		return 0;
	a = kzalloc(sizeof(*a), GFP_NOFS);
	if (!a)
		return -ENOMEM;
	a->inode = inode;
	a->end = blks;
	a->sized = sized;
	a->size = size;
	do {
		err = gone && finish_stopped(inode) ? -EINTR :
		    advfs_v5_run_beside(inode->i_sb, cut_txn, cut_done, a);
		cond_resched();
	} while (!err && a->more);
	kfree(a);
	return err;
}

int advfs_v5_truncate(struct inode *inode, uint64_t size, bool keep)
{
	const uint32_t blk_size = V5_SB(inode->i_sb)->blk_size;

	return cut(inode, DIV_ROUND_UP_ULL(keep ? MAX_LFS_FILESIZE : size,
	    blk_size), true, size, false);
}

struct delete {
	struct inode	*inode;
	bool		more;
};

/* Nothing is left but the cells and the blocks of attributes */
static int delete_txn(struct v5_txn *t, void *arg)
{
	struct delete *a = arg;
	struct inode *inode = a->inode;
	struct v5_inode *vi = V5_I(inode);
	struct advfs5_cell_owner owner = advfs_v5_file_owner(inode);
	uint64_t addr = vi->cell, next, blks = 0;
	struct v5_values v = {};
	int err;

	/* Many attributes take more than one transaction */
	a->more = false;
	if (!advfs_v5_txn_file(t, inode))
		return -EIO;
	err = advfs_v5_cut_cells(t, inode, false, &a->more);
	if (err)
		return err;
	if (a->more || advfs_v5_txn_half_full(t)) {
		a->more = true;
		return 0;
	}
	do {
		advfs5_cell_t *c;
		const advfs5_file_t *f;

		if (advfs_v5_txn_half_full(t))
			return -EUCLEAN;
		c = advfs_v5_txn_cell(t, addr, &owner);
		if (!c)
			return -EIO;
		f = owner.place ? NULL : advfs5_cellrec_find(c,
		    ADVFS5_CR_FILE);
		if (f)
			blks = ADVFS_R64(f->blks);
		next = ADVFS_R64(c->next);
		err = advfs_v5_free_values(t, &v, c);
		if (err || advfs_v5_free_cell(t, addr, &owner))
			return err ? err : -EIO;
		addr = next;
		owner.place++;
	} while (addr);
	if (advfs_v5_free_num(t, vi->set, vi->file) ||
	    advfs_v5_txn_count(t, inode, -1, -(int64_t)blks))
		return -EIO;
	return work_remove(t, inode, vi->work);
}

static void delete_done(void *arg)
{
	struct delete *a = arg;

	if (!a->more)
		atomic64_dec(&V5_I(a->inode)->set->files);
}

/* The blocks of the index of a folder */
static int cut_index_txn(struct v5_txn *t, void *arg)
{
	struct delete *a = arg;
	struct v5_inode *vi = V5_I(a->inode);
	const struct advfs5_cell_owner owner = advfs_v5_file_owner(a->inode);
	struct txn_map *m = advfs_v5_txn_map(t, &vi->names->map, vi->cell,
	    &owner);

	if (!m || advfs_v5_names_cut(m, &a->more))
		return -EIO;
	return advfs_v5_txn_count(t, a->inode, 0, advfs_v5_map_done(m, 0));
}

/* The last user of a file without a name is gone */
void advfs_v5_delete(struct inode *inode)
{
	struct delete a = { .inode = inode };
	const struct v5_names *n = V5_I(inode)->names;
	int err = cut(inode, 0, false, 0, true);

	a.more = n && n->map.height;
	while (!err && a.more) {
		err = finish_stopped(inode) ? -EINTR :
		    advfs_v5_run_beside(inode->i_sb, cut_index_txn, NULL, &a);
		cond_resched();
	}
	/* The folder can go without its index */
	if (a.more && (err == -EUCLEAN || err == -EIO) &&
	    !advfs_v5_shut_down(inode->i_sb)) {
		advfs_warn(inode->i_sb, "the index of file %llu of %s is damaged, and some of its blocks stay in use until fsck\n",
		    V5_I(inode)->file, V5_I(inode)->set->name);
		err = 0;
	}
	do {
		if (!err)
			err = finish_stopped(inode) ? -EINTR :
			    advfs_v5_run_beside(inode->i_sb, delete_txn,
			    delete_done, &a);
		cond_resched();
	} while (!err && a.more);
	if (err && err != -EINTR && !advfs_v5_shut_down(inode->i_sb))
		advfs_err(inode->i_sb, "file %llu of %s cannot be deleted, error %d. The next mount tries it again.\n",
		    V5_I(inode)->file, V5_I(inode)->set->name, err);
}

/*
 * Interrupted truncates and deletions. A mount spends a second on them at most, and
 * the rest is done in the background. All these files are in memory from the mount on:
 * what is known to be behind the end of a file (uncut) keeps others from writing to it
 * before it is gone, they do the rest of the truncate themselves then. A file without a
 * name has no other user.
 */
#define FINISH_TIME	HZ

struct unfinished {
	struct list_head	list;
	struct inode		*inode;
	bool			gone;		/* had no name from the start */
	bool			failed;
};

/* One transaction. For a file with a name the caller has the inode lock, if others can
 * know the file already. */
static int finish_step(struct inode *inode, bool *more)
{
	struct cut *a = kzalloc(sizeof(*a), GFP_NOFS);
	int err;

	if (!a)
		return -ENOMEM;
	a->inode = inode;
	if (inode->i_nlink)
		a->end = DIV_ROUND_UP_ULL(V5_I(inode)->disk_size,
		    V5_SB(inode->i_sb)->blk_size);
	err = advfs_v5_run_beside(inode->i_sb, cut_txn, cut_done, a);
	*more = a->more;
	kfree(a);
	return err;
}

/* The blocks of one file, but not when it had a name and has lost that: then it can
 * have users, and the last one deletes it. */
static int finish_blks(struct inode *inode, bool gone)
{
	struct super_block *sb = inode->i_sb;
	bool more = true, frozen;
	int err = 0;

	while (!err && more) {
		if (finish_stopped(inode))
			return -EINTR;
		inode_lock(inode);
		/* A freeze waits for this, and others wait for the lock */
		frozen = !sb_start_intwrite_trylock(sb);
		if (!frozen) {
			/* A writer can have done the rest */
			if (gone || (V5_I(inode)->uncut && inode->i_nlink))
				err = finish_step(inode, &more);
			else
				more = false;
			sb_end_intwrite(sb);
		}
		inode_unlock(inode);
		if (frozen) {
			sb_start_intwrite(sb);
			sb_end_intwrite(sb);
		}
		cond_resched();
	}
	return err;
}

static void finish_done(struct super_block *sb)
{
	advfs_info(sb, "finished deleting or truncating %u files\n",
	    V5_SB(sb)->finished);
}

/* It stays in memory, so that nobody can make the file longer without another try */
static void finish_failed(struct unfinished *u, int err)
{
	struct v5_inode *vi = V5_I(u->inode);

	advfs_err(u->inode->i_sb, "file %llu of %s cannot be truncated, error %d. The next mount tries it again, or run fsck.\n",
	    vi->file, vi->set->name, err);
	u->failed = true;
}

static void finish_work(struct work_struct *work)
{
	struct v5_sb *vs = container_of(work, struct v5_sb, finish_work);
	struct super_block *sb = vs->sbi.sb;
	struct unfinished *u, *next;
	bool all = true, any = false;
	int err;

	list_for_each_entry_safe(u, next, &vs->unfinished, list) {
		struct v5_inode *vi = V5_I(u->inode);

		if (READ_ONCE(vs->finish_stop) || advfs_v5_shut_down(sb))
			return;
		/* If it has lost its name since then, it can go */
		if (u->failed && u->inode->i_nlink) {
			all = false;
			continue;
		}
		err = u->failed ? 0 : finish_blks(u->inode, u->gone);
		if (err == -EINTR || advfs_v5_shut_down(sb))
			return;
		/* The deletion says itself what is wrong */
		if (err && !u->gone) {
			finish_failed(u, err);
			/* Perhaps nobody has seen that when the name went */
			if (u->inode->i_nlink) {
				all = false;
				continue;
			}
		}
		list_del(&u->list);
		if (u->inode->i_nlink)
			vi->unfinished = false;
		iput(u->inode);		/* this deletes it */
		kfree(u);
		vs->finished++;
		any = true;
	}
	if (all && any && !READ_ONCE(vs->finish_stop))
		finish_done(sb);
}

void advfs_v5_finish_init(struct v5_sb *vs)
{
	INIT_LIST_HEAD(&vs->unfinished);
	INIT_WORK(&vs->finish_work, finish_work);
}

void advfs_v5_finish_pause(struct v5_sb *vs)
{
	WRITE_ONCE(vs->finish_stop, true);
	cancel_work_sync(&vs->finish_work);
}

void advfs_v5_finish_resume(struct v5_sb *vs)
{
	WRITE_ONCE(vs->finish_stop, false);
	if (!list_empty(&vs->unfinished))
		queue_work(system_dfl_wq, &vs->finish_work);
}

/* A file whose truncate has failed can go when its last name does */
void advfs_v5_finish_lost(struct inode *inode)
{
	if (!inode->i_nlink && V5_I(inode)->unfinished)
		queue_work(system_dfl_wq, &V5_SB(inode->i_sb)->finish_work);
}

/* Nobody can change the files that are not finished any more, or read what is behind
 * their end. The next try to get writable finds unfinished set. */
static void finish_forget(struct inode *inode)
{
	V5_I(inode)->unfinished = true;
	V5_I(inode)->read_only = true;
	iput(inode);
}

void advfs_v5_finish_drop(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	struct unfinished *u, *next;

	advfs_v5_finish_pause(vs);
	if (list_empty(&vs->unfinished))
		return;
	/* What was written to them with mmap needs them as they are */
	if (sb->s_root && !advfs_v5_shut_down(sb))
		sync_filesystem(sb);
	list_for_each_entry_safe(u, next, &vs->unfinished, list) {
		list_del(&u->list);
		/* The end of the inode does not do it either */
		if (V5_I(u->inode)->uncut || !u->inode->i_nlink) {
			finish_forget(u->inode);
		} else {
			V5_I(u->inode)->unfinished = false;
			iput(u->inode);
		}
		kfree(u);
	}
}

/* Before anybody else can use the file. It is in the list after that if the time is
 * over, or if a truncate has failed, else it is finished. */
static int finish_now(struct inode *inode, unsigned long end)
{
	struct v5_sb *vs = V5_SB(inode->i_sb);
	struct unfinished *u;
	bool more = true;
	int err = 0;

	while (!err && more && !READ_ONCE(finish_test) &&
	    time_before(jiffies, end)) {
		err = finish_step(inode, &more);
		cond_resched();
	}
	if (advfs_v5_shut_down(inode->i_sb)) {
		finish_forget(inode);
		return -EIO;
	}
	/* The deletion tries it again, and says what is wrong */
	if (err ? !inode->i_nlink : !more) {
		V5_I(inode)->unfinished = !inode->i_nlink;
		iput(inode);
		vs->finished += !err;
		return 0;
	}
	u = kmalloc(sizeof(*u), GFP_KERNEL);
	if (!u) {
		finish_forget(inode);
		return -ENOMEM;
	}
	*u = (struct unfinished){ .inode = inode, .gone = !inode->i_nlink };
	V5_I(inode)->unfinished = true;
	list_add_tail(&u->list, &vs->unfinished);
	if (err)
		finish_failed(u, err);
	return 0;
}

/* Go on with what was not finished. For a mount that can write. */
int advfs_v5_finish_work(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);
	const uint32_t per = advfs5_per_blk(vs->blk_size,
	    sizeof(advfs5_work_t));
	struct advfs5_blk_owner owner = {
		.magic = ADVFS5_BLK_WORK, .file = work_cell.file };
	const unsigned long end = jiffies + FINISH_TIME;
	uint32_t i;
	int err;

	vs->finished = 0;
	WRITE_ONCE(vs->finish_stop, false);
	for (; owner.pos < vs->work_blks; owner.pos++) {
		for (i = 0; i < per; i++) {
			struct buffer_head *bh;
			struct v5_set *set;
			struct inode *inode;
			advfs5_work_t w;
			bool cut;

			bh = advfs_v5_map_bread(sb, &vs->work, &owner);
			if (IS_ERR(bh))
				return PTR_ERR(bh);
			w = *work_at(bh->b_data, i);
			brelse(bh);
			if (!w.file)
				continue;
			cut = ADVFS_R16(w.kind) == ADVFS5_WORK_TRUNCATE;
			if (!cut && ADVFS_R16(w.kind) != ADVFS5_WORK_DELETE) {
				advfs_err(sb, "the list of unfinished work has something that this module does not know, so the filesystem can only be mounted read-only\n");
				return -EROFS;
			}
			set = advfs_v5_get_set(sb, ADVFS_R64(w.fileset));
			if (IS_ERR(set))
				return PTR_ERR(set);
			if (set->uncounted) {
				advfs_err(sb, "unfinished work for file %llu of %s would make its quotas wrong, so the filesystem can only be mounted read-only\n",
				    ADVFS_R64(w.file), set->name);
				return -EROFS;
			}
			inode = advfs_v5_iget_deleted(sb, set,
			    ADVFS_R64(w.file),
			    ADVFS_R32(w.reuse));
			if (IS_ERR(inode)) {
				advfs_err(sb, "unfinished work for file %llu of %s: error %ld, run fsck\n",
				    ADVFS_R64(w.file), set->name,
				    PTR_ERR(inode));
				return PTR_ERR(inode);
			}
			V5_I(inode)->work = owner.pos * per + i;
			/* From a try before, see finish_forget() */
			if (V5_I(inode)->unfinished) {
				V5_I(inode)->unfinished = false;
				V5_I(inode)->read_only = false;
			}
			if (cut != !!inode->i_nlink ||
			    (cut && !S_ISREG(inode->i_mode))) {
				advfs_corrupt(sb, "file %llu of %s with mode %o and %u names is to be %s\n",
				    ADVFS_R64(w.file), set->name,
				    inode->i_mode, inode->i_nlink, cut ?
				    "truncated" : "deleted");
				V5_I(inode)->read_only = true;
				iput(inode);
				return -EUCLEAN;
			}
			if (cut && V5_I(inode)->read_only) {
				advfs_err(sb, "a truncate of file %llu of %s needs a newer module, so the filesystem can only be mounted read-only\n",
				    ADVFS_R64(w.file), set->name);
				iput(inode);
				return -EROFS;
			}
			/* It has something that only a newer module can delete */
			if (V5_I(inode)->read_only) {
				iput(inode);
				continue;
			}
			V5_I(inode)->uncut = cut;
			err = finish_now(inode, end);
			if (err)
				return err;
			cond_resched();
		}
	}
	if (!list_empty(&vs->unfinished))
		advfs_info(sb, "a crash has interrupted the truncate or the deletion of files, this goes on in the background\n");
	else if (vs->finished)
		finish_done(sb);
	advfs_v5_finish_resume(vs);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Attributes                                                         */
/* ------------------------------------------------------------------ */

static int attrs_txn(struct v5_txn *t, void *arg)
{
	struct inode *inode = arg;
	advfs5_file_t *f = advfs_v5_txn_file(t, inode);

	/* What the inode has now, and not before the lock */
	if (f)
		advfs_v5_rec_from_inode(f, inode);
	return 0;
}

/* Write what the inode has. A file that is deleted needs it no more. */
int advfs_v5_write_attrs(struct inode *inode)
{
	if (!inode->i_nlink || advfs_v5_read_only(inode))
		return 0;
	return advfs_v5_run_beside(inode->i_sb, attrs_txn, NULL, inode);
}

/* Another owner. This has a transaction of its own, as other ones write what the
 * inode has, and the quotas have to be those of what the record has. */
struct owner {
	struct inode	*inode;
	uint32_t	uid, gid;
	kuid_t		kuid;
	kgid_t		kgid;
	bool		new_mode;	/* without setuid */
	umode_t		mode;
};

static int owner_txn(struct v5_txn *t, void *arg)
{
	struct owner *a = arg;
	advfs5_file_t *f = advfs_v5_txn_file(t, a->inode);
	int err;

	if (!f)
		return -EIO;
	advfs_v5_txn_keep_reserve(t);
	advfs_v5_txn_use_limits(t);
	advfs_v5_rec_from_inode(f, a->inode);
	err = advfs_v5_quota_move(t, a->inode, a->uid, a->gid,
	    V5_I(a->inode)->project, ADVFS_R64(f->blks));
	if (err)
		return err;
	f->uid = ADVFS_W32(a->uid);
	f->gid = ADVFS_W32(a->gid);
	if (a->new_mode)
		f->mode = ADVFS_W16(a->mode);
	return 0;
}

static void owner_done(void *arg)
{
	struct owner *a = arg;

	a->inode->i_uid = a->kuid;
	a->inode->i_gid = a->kgid;
	if (a->new_mode)
		a->inode->i_mode = a->mode;
}

static int v5_chown(advfs_idmap_t *idmap, struct inode *inode,
    const struct iattr *attr)
{
	struct owner a = { .inode = inode, .kuid = inode->i_uid,
		.kgid = inode->i_gid, .mode = inode->i_mode };

	/* The new owner must never have a setuid file of the old one. If there is
	 * an ACL, the rest of the mode changes together with that. */
	if (attr->ia_valid & ATTR_MODE) {
		struct posix_acl *acl = NULL;

		if (IS_POSIXACL(inode) && !S_ISLNK(inode->i_mode))
			acl = get_inode_acl(inode, ACL_TYPE_ACCESS);
		if (IS_ERR(acl))
			return PTR_ERR(acl);
		if (acl)
			a.mode &= attr->ia_mode | ~(S_ISUID | S_ISGID);
		else
			a.mode = attr->ia_mode;
		posix_acl_release(acl);
	}
	a.new_mode = a.mode != inode->i_mode;

	if (attr->ia_valid & ATTR_UID)
		a.kuid = from_vfsuid(idmap, i_user_ns(inode),
		    attr->ia_vfsuid);
	if (attr->ia_valid & ATTR_GID)
		a.kgid = from_vfsgid(idmap, i_user_ns(inode),
		    attr->ia_vfsgid);
	if (uid_eq(a.kuid, inode->i_uid) && gid_eq(a.kgid, inode->i_gid))
		return 0;
	/* The new owner need not have room for them */
	advfs_v5_cut_ahead(inode);
	a.uid = from_kuid(i_user_ns(inode), a.kuid);
	a.gid = from_kgid(i_user_ns(inode), a.kgid);
	return advfs_v5_run_flush(inode->i_sb, owner_txn, owner_done, &a,
	    true);
}

int advfs_v5_setattr(advfs_idmap_t *idmap, struct dentry *dentry,
    struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	int err;

	if (advfs_v5_read_only(inode))
		return -EROFS;
	err = setattr_prepare(idmap, dentry, attr);
	if (!err)
		err = v5_chown(idmap, inode, attr);
	if (err)
		return err;
	if (attr->ia_valid & ATTR_MODE) {
		err = advfs_v5_acl_chmod(inode, attr->ia_mode);
		if (err)
			return err;
	}
	if (attr->ia_valid & ATTR_SIZE) {
		/* truncate() leaves these to the filesystem, which knows
		 * whether the size changes */
		if (attr->ia_size != i_size_read(inode) &&
		    !(attr->ia_valid & (ATTR_CTIME | ATTR_MTIME))) {
			attr->ia_ctime = current_time(inode);
			attr->ia_mtime = attr->ia_ctime;
			attr->ia_valid |= ATTR_CTIME | ATTR_MTIME;
		}
		err = advfs_v5_set_size(inode, attr->ia_size);
		if (err)
			return err;
	}
	setattr_copy(idmap, inode, attr);
	err = advfs_v5_write_attrs(inode);
	if (err)
		mark_inode_dirty(inode);
	return err;
}

/* What chattr can change here, and those only for folders */
#define FLAGS_DIR	(FS_DIRSYNC_FL | FS_PROJINHERIT_FL)
#define FLAGS_ALL	(FLAGS_DIR | FS_APPEND_FL | FS_IMMUTABLE_FL | \
			 FS_SYNC_FL | FS_NOATIME_FL | FS_NODUMP_FL)
#define XFLAGS_ALL	(FS_XFLAG_APPEND | FS_XFLAG_IMMUTABLE | \
			 FS_XFLAG_SYNC | FS_XFLAG_NOATIME | \
			 FS_XFLAG_NODUMP | FS_XFLAG_PROJINHERIT)

struct flags {
	struct inode		*inode;
	uint32_t		flags, project;
	struct timespec64	now;
};

static int flags_txn(struct v5_txn *t, void *arg)
{
	struct flags *a = arg;
	advfs5_file_t *f = advfs_v5_txn_file(t, a->inode);
	int err;

	if (!f)
		return -EIO;
	advfs_v5_rec_from_inode(f, a->inode);
	if (a->project != V5_I(a->inode)->project) {
		advfs_v5_txn_keep_reserve(t);
		advfs_v5_txn_use_limits(t);
		err = advfs_v5_quota_move(t, a->inode, i_uid_read(a->inode),
		    i_gid_read(a->inode), a->project, ADVFS_R64(f->blks));
		if (err)
			return err;
	}
	f->flags = ADVFS_W32(a->flags);
	f->project = ADVFS_W32(a->project);
	f->ctime = ADVFS_W64(a->now.tv_sec);
	f->ctime_ns = ADVFS_W32(a->now.tv_nsec);
	return 0;
}

static void flags_done(void *arg)
{
	struct flags *a = arg;

	V5_I(a->inode)->flags = a->flags;
	V5_I(a->inode)->project = a->project;
	inode_set_ctime_to_ts(a->inode, a->now);
	advfs_v5_show_flags(a->inode);
}

int advfs_v5_fileattr_set(advfs_idmap_t *idmap, struct dentry *dentry,
    advfs_fileattr_t *fa)
{
	struct inode *inode = d_inode(dentry);
	const uint32_t f = fa->flags;
	struct flags a = { .inode = inode, .project = fa->fsx_projid,
		.flags = (f & FS_APPEND_FL ? ADVFS5_FL_APPEND : 0) |
		    (f & FS_IMMUTABLE_FL ? ADVFS5_FL_IMMUTABLE : 0) |
		    (f & FS_SYNC_FL ? ADVFS5_FL_SYNC : 0) |
		    (f & FS_NOATIME_FL ? ADVFS5_FL_NOATIME : 0) |
		    (f & FS_DIRSYNC_FL ? ADVFS5_FL_DIRSYNC : 0) |
		    (f & FS_PROJINHERIT_FL ? ADVFS5_FL_PROJINHERIT : 0) |
		    (f & FS_NODUMP_FL ? ADVFS5_FL_NODUMP : 0) };
	struct timespec64 old;
	int err;

	if (advfs_v5_read_only(inode))
		return -EROFS;
	if (f & ~FLAGS_ALL || fa->fsx_xflags & ~XFLAGS_ALL ||
	    fa->fsx_extsize || fa->fsx_cowextsize ||
	    (!S_ISDIR(inode->i_mode) && f & FLAGS_DIR))
		return -EOPNOTSUPP;
	/* The new project need not have room for them */
	if (a.project != V5_I(inode)->project)
		advfs_v5_cut_ahead(inode);
	old = inode_get_ctime(inode);
	a.now = inode_set_ctime_current(inode);
	err = advfs_v5_run_flush(inode->i_sb, flags_txn, flags_done, &a,
	    true);
	if (err)
		inode_set_ctime_to_ts(inode, old);
	return err;
}

const struct inode_operations advfs_v5_dir_iops = {
	.lookup		= advfs_v5_dir_lookup,
	.create		= v5_create,
	.link		= v5_link,
	.unlink		= v5_unlink,
	.symlink	= v5_symlink,
	.mkdir		= v5_mkdir,
	.rmdir		= v5_rmdir,
	.mknod		= v5_mknod,
	.rename		= v5_rename,
	.tmpfile	= v5_tmpfile,
	.setattr	= advfs_v5_setattr,
	.getattr	= advfs_v5_getattr,
	.listxattr	= advfs_v5_listxattr,
	.get_inode_acl	= advfs_v5_get_acl,
	.set_acl	= advfs_v5_set_acl,
	.fileattr_get	= advfs_v5_fileattr_get,
	.fileattr_set	= advfs_v5_fileattr_set,
};
