// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_meta.c -- blocks, maps and cells of version 5
 */

#include <linux/bio.h>
#include <linux/buffer_head.h>

#include "advfs_v5.h"

/* The last block that a file can have, and one more */
#define V5_MAX_BLKS(vs)		((1ULL << 63) >> (vs)->blk_bits)

/* ------------------------------------------------------------------ */
/* Blocks                                                             */
/* ------------------------------------------------------------------ */

static struct buffer_head *v5_read_blk(struct super_block *sb, uint32_t vd,
    uint64_t blk, bool *cached)
{
	struct v5_sb *vs = V5_SB(sb);
	struct v5_vol *vol = vd <= ADVFS5_MAX_VD ? READ_ONCE(vs->vol[vd]) :
	    NULL;
	struct buffer_head *bh;
	int ret;

	if (!vol || blk >= vol->nblk) {
		advfs_corrupt(sb, "there is no block %llu on volume %u\n", blk,
		    vd);
		return ERR_PTR(-EUCLEAN);
	}
	bh = __getblk(vol->bdev, blk, vs->blk_size);
	if (!bh)
		return ERR_PTR(-ENOMEM);
	if (!buffer_uptodate(bh)) {
		/* Nobody can see the new contents as checked */
		lock_buffer(bh);
		if (!buffer_uptodate(bh))
			clear_buffer_advfs_checked(bh);
		unlock_buffer(bh);
	}
	ret = bh_read(bh, REQ_META);
	if (ret < 0) {
		pr_err_ratelimited("volume %u, block %llu: cannot be read\n",
		    sb->s_id, vd, blk);
		advfs_report_error(sb, -EIO);
		brelse(bh);
		return ERR_PTR(-EIO);
	}
	/* 0 if it was not in memory */
	*cached = ret;
	return bh;
}

int advfs_v5_copy_io(struct block_device *bdev, sector_t sector, void *buf,
    size_t len, enum req_op op)
{
	struct bio *bio;
	int err = -EIO;

	if (!is_vmalloc_addr(buf))
		return bdev_rw_virt(bdev, sector, buf, len, op);
	bio = bio_alloc(bdev, DIV_ROUND_UP(len, PAGE_SIZE), op, GFP_NOFS);
	bio->bi_iter.bi_sector = sector;
	if (!WARN_ON_ONCE(!bio_add_vmalloc(bio, buf, len)))
		err = submit_bio_wait(bio);
	if (op == REQ_OP_READ)
		invalidate_kernel_vmap_range(buf, len);
	bio_put(bio);
	return err;
}

/* The device of a volume that goes away is only closed after that */
static struct buffer_head *v5_read(struct super_block *sb, uint32_t vd,
    uint64_t blk, bool *cached)
{
	struct v5_sb *vs = V5_SB(sb);
	const int idx = srcu_read_lock(&vs->vol_srcu);
	struct buffer_head *bh = v5_read_blk(sb, vd, blk, cached);

	srcu_read_unlock(&vs->vol_srcu, idx);
	return bh;
}

/* What is wrong with a block, or NULL */
static const char *v5_check(const struct v5_sb *vs, const void *blk,
    uint64_t addr)
{
	enum advfs5_folder_state folder;
	enum advfs5_blk_state state;
	enum advfs5_tree_state tree;
	uint32_t at;

	state = advfs5_blk_check(blk, vs->blk_size, vs->uuid, addr, NULL);
	if (state != ADVFS5_BLK_OK)
		return advfs5_blk_strstate(state);
	switch (ADVFS_R32(((const advfs5_blk_t *)blk)->magic)) {
	case ADVFS5_BLK_TREE:
		tree = advfs5_tree_check(blk, vs->blk_size, &at);
		return tree == ADVFS5_TREE_OK ? NULL :
		    advfs5_tree_strstate(tree);
	case ADVFS5_BLK_FOLDER:
		folder = advfs5_folder_check(blk, vs->blk_size, &at);
		/* The last one is only a hint for new names */
		return folder == ADVFS5_FOLDER_OK ||
		    folder == ADVFS5_FOLDER_LARGEST ? NULL :
		    advfs5_folder_strstate(folder);
	}
	return NULL;
}

struct buffer_head *advfs_v5_bread(struct super_block *sb, uint64_t addr,
    const struct advfs5_blk_owner *owner)
{
	struct v5_sb *vs = V5_SB(sb);
	const char *why = NULL;
	struct buffer_head *bh;
	bool cached;

	bh = v5_read(sb, advfs5_addr_vd(addr), advfs5_addr_blk(addr), &cached);
	if (IS_ERR(bh))
		return bh;
	if (!cached || !buffer_advfs_checked(bh)) {
		lock_buffer(bh);
		/* Another reader can have checked it, and then a transaction
		 * has changed it, so that its checksum is wrong now */
		if (!buffer_advfs_checked(bh))
			why = v5_check(vs, bh->b_data, addr);
		if (!why)
			set_buffer_advfs_checked(bh);
		unlock_buffer(bh);
	}
	if (!why) {
		enum advfs5_blk_state state = advfs5_blk_fits(bh->b_data,
		    owner);

		if (state == ADVFS5_BLK_OK)
			return bh;
		why = advfs5_blk_strstate(state);
	}
	advfs_corrupt(sb, "volume %u, block %llu, for file %llu of fileset %llu: %s\n",
	    advfs5_addr_vd(addr), advfs5_addr_blk(addr), owner->file,
	    owner->fileset, why);
	brelse(bh);
	return ERR_PTR(-EUCLEAN);
}

struct buffer_head *advfs_v5_bread_raw(struct super_block *sb, uint32_t vd,
    uint64_t blk)
{
	bool cached;

	return v5_read(sb, vd, blk, &cached);
}

/* ------------------------------------------------------------------ */
/* Maps                                                               */
/* ------------------------------------------------------------------ */

/* What was in it is gone. Its lock is ready since it was allocated. */
int advfs_v5_map_init(struct v5_map *map, const advfs5_cell_t *c)
{
	const advfs5_extent_t *list = advfs5_cellrec_find(c,
	    ADVFS5_CR_EXTENTS);
	const advfs5_root_t *root = advfs5_cellrec_find(c, ADVFS5_CR_ROOT);

	map->nr = map->height = 0;
	map->root = 0;
	map->owner.magic = ADVFS5_BLK_TREE;
	map->owner.fileset = ADVFS_R64(c->fileset);
	map->owner.file = ADVFS_R64(c->file);
	map->owner.reuse = ADVFS_R32(c->reuse);
	if (list) {
		const advfs5_cellrec_t *r = (const void *)list;
		size_t len = ADVFS_R16(r[-1].len) - sizeof(*r);

		map->list = kmemdup(list, len, GFP_KERNEL_ACCOUNT);
		if (!map->list)
			return -ENOMEM;
		map->nr = len / sizeof(*list) - 1;
	} else if (root) {
		map->root = ADVFS_R64(root->root);
		map->height = root->height;
	}
	return 0;
}

void advfs_v5_map_free(struct v5_map *map)
{
	kfree(map->list);
	map->list = NULL;
	map->nr = map->height = 0;
}

struct v5_names *advfs_v5_names_new(const struct advfs5_cell_owner *owner)
{
	struct v5_names *n = kzalloc(sizeof(*n), GFP_NOFS | __GFP_ACCOUNT);
	unsigned int i;

	if (!n)
		return NULL;
	init_rwsem(&n->map.sem);
	n->map.names = true;
	n->map.owner = (struct advfs5_blk_owner){ .magic = ADVFS5_BLK_TREE,
		.fileset = owner->fileset, .file = owner->file,
		.reuse = owner->reuse };
	for (i = 0; i < V5_NAMES_ROOM; i++)
		n->room[i] = ~0ULL;
	n->cur = ~0ULL;
	return n;
}

int advfs_v5_names_init(struct v5_inode *vi, const advfs5_cell_t *c)
{
	const advfs5_root_t *root = advfs5_cellrec_find(c, ADVFS5_CR_INDEX);
	const struct advfs5_cell_owner owner = {
		.fileset = ADVFS_R64(c->fileset), .file = ADVFS_R64(c->file),
		.reuse = ADVFS_R32(c->reuse) };
	struct v5_names *n;

	if (!root)
		return 0;
	n = advfs_v5_names_new(&owner);
	if (!n)
		return -ENOMEM;
	n->map.root = ADVFS_R64(root->root);
	n->map.height = root->height;
	n->map.count = ADVFS_R64(root->count);
	n->map.state = root->state;
	n->map.here = true;
	/* One with another hash than ours is still a tree that has its blocks */
	n->wrong = root->hash != ADVFS5_HASH_SIPHASH_2_4 ||
	    !advfs_v5_has_index(V5_SB(vi->vfs_inode.i_sb));
	vi->names = n;
	return 0;
}

int advfs_v5_names_find(struct super_block *sb, struct v5_map *map, uint64_t key,
    uint64_t *blk)
{
	const int idx = srcu_read_lock(&V5_SB(sb)->vol_srcu);
	struct advfs5_tree_want want = { .end = ~0ULL };
	struct buffer_head *bh;
	bool ok = true, leaf;
	uint64_t addr;
	int err = 0;

	/* See advfs_v5_map_bread() */
	down_read(&map->sem);
	*blk = map->root;
	want.level = map->height - 1;
	leaf = !map->height;
	if (leaf)
		*blk = ~0ULL;
	while (!leaf && ok) {
		bh = advfs_v5_bread(sb, *blk, &map->owner);
		if (IS_ERR(bh)) {
			err = PTR_ERR(bh);
			break;
		}
		leaf = !want.level;
		addr = *blk;
		ok = advfs5_index_step(bh->b_data, key, &want, blk);
		if (!ok)
			advfs_corrupt(sb, "file %llu of fileset %llu: block %llu of volume %u does not fit into the index\n",
			    map->owner.file, map->owner.fileset,
			    advfs5_addr_blk(addr), advfs5_addr_vd(addr));
		brelse(bh);
	}
	up_read(&map->sem);
	srcu_read_unlock(&V5_SB(sb)->vol_srcu, idx);
	return ok ? err : -EUCLEAN;
}

/* The last piece in a tree that does not start behind blk */
static int v5_tree_lookup(struct super_block *sb, const struct v5_map *map,
    uint64_t blk, struct advfs5_extent *x)
{
	struct advfs5_tree_want want = { .level = map->height - 1,
		.end = ~0ULL };
	uint64_t addr = map->root;
	struct buffer_head *bh;
	uint32_t entry;
	bool leaf;

	do {
		bh = advfs_v5_bread(sb, addr, &map->owner);
		if (IS_ERR(bh))
			return PTR_ERR(bh);
		if (advfs5_tree_fits(bh->b_data, &want) != ADVFS5_TREE_OK) {
			brelse(bh);
			goto bad;
		}
		entry = advfs5_tree_find(bh->b_data, blk);
		leaf = !want.level;
		if (!leaf)
			addr = advfs5_tree_child(bh->b_data, entry, &want);
		else if (!advfs5_tree_piece(bh->b_data, V5_SB(sb)->blk_size,
		    entry, x))
			x = NULL;
		brelse(bh);
	} while (!leaf);
	if (x)
		return 0;
bad:
	advfs_corrupt(sb, "file %llu of fileset %llu: block %llu of volume %u does not fit into the tree\n",
	    map->owner.file, map->owner.fileset, advfs5_addr_blk(addr),
	    advfs5_addr_vd(addr));
	return -EUCLEAN;
}

/* Has the volume these blocks for files? */
bool advfs_v5_has_blks(const struct v5_sb *vs, const struct advfs5_extent *x)
{
	const struct v5_vol *vol = READ_ONCE(vs->vol[x->vd]);
	uint64_t log = ADVFS_R64(vs->hdr.log_blk);

	if (!vol || x->blk >= vol->nblk || x->len > vol->nblk - x->blk)
		return false;
	return x->vd != 1 || x->blk + x->len <= log ||
	    x->blk >= log + ADVFS_R64(vs->hdr.log_blk_cnt);
}

static int v5_find_piece(struct super_block *sb, const struct v5_map *map,
    uint64_t blk, struct advfs5_extent *x)
{
	struct v5_sb *vs = V5_SB(sb);
	int err;

	memset(x, 0, sizeof(*x));
	if (map->list) {
		uint32_t i = map->nr - 1;

		/* The first one has offset 0 */
		while (i && ADVFS_R64(map->list[i].off) > blk)
			i--;
		if (!advfs5_extent_get(&map->list[i],
		    ADVFS_R64(map->list[i + 1].off), vs->blk_size, x))
			return -EUCLEAN;
	} else if (map->height) {
		err = v5_tree_lookup(sb, map, blk, x);
		if (err)
			return err;
	}
	if (blk >= x->off + x->len) {
		x->off += x->len;
		x->len = max(V5_MAX_BLKS(vs), blk + 1) - x->off;
		x->vd = 0;
		x->unwritten = false;
	} else if (x->vd && !advfs_v5_has_blks(vs, x)) {
		advfs_corrupt(sb, "file %llu of fileset %llu cannot have the blocks %llu to %llu of volume %u\n",
		    map->owner.file, map->owner.fileset, x->blk,
		    x->blk + x->len - 1, x->vd);
		return -EUCLEAN;
	}
	return 0;
}

int advfs_v5_lookup(struct super_block *sb, struct v5_map *map, uint64_t blk,
    struct advfs5_extent *x)
{
	int err;

	down_read(&map->sem);
	err = v5_find_piece(sb, map, blk, x);
	up_read(&map->sem);
	return err;
}

static struct buffer_head *v5_map_bread(struct super_block *sb,
    struct v5_map *map, const struct advfs5_blk_owner *owner)
{
	struct advfs5_extent x;
	int err = v5_find_piece(sb, map, owner->pos, &x);

	if (err)
		return ERR_PTR(err);
	if (!x.vd || x.unwritten) {
		advfs_corrupt(sb, "file %llu of fileset %llu: block %llu is missing\n",
		    owner->file, owner->fileset, owner->pos);
		return ERR_PTR(-EUCLEAN);
	}
	return advfs_v5_bread(sb, advfs5_addr(x.vd, x.blk + owner->pos - x.off),
	    owner);
}

struct buffer_head *advfs_v5_map_bread(struct super_block *sb,
    struct v5_map *map, const struct advfs5_blk_owner *owner)
{
	struct v5_sb *vs = V5_SB(sb);
	struct buffer_head *bh;
	int idx = srcu_read_lock(&vs->vol_srcu);

	/* A block of metadata that is in use only gets another place when a volume
	 * is removed, and then the old one need not have the last contents */
	down_read(&map->sem);
	bh = v5_map_bread(sb, map, owner);
	up_read(&map->sem);
	srcu_read_unlock(&vs->vol_srcu, idx);
	return bh;
}

/* ------------------------------------------------------------------ */
/* Cells                                                              */
/* ------------------------------------------------------------------ */

static int v5_read_cell(struct super_block *sb, uint64_t addr,
    const struct advfs5_cell_owner *owner, advfs5_cell_t *c)
{
	struct advfs5_blk_owner cells = { .magic = ADVFS5_BLK_CELLS };
	struct v5_sb *vs = V5_SB(sb);
	struct v5_vol *vol;
	enum advfs5_cell_state state;
	struct advfs5_cell_pos pos;
	struct buffer_head *bh;
	uint32_t type;

	if (!advfs5_cell_pos(vs->blk_size, addr, &pos))
		goto bad;
	vol = READ_ONCE(vs->vol[pos.vd]);
	if (!vol)
		goto bad;
	if (pos.blk == ADVFS5_FIXED_BLK) {
		bh = READ_ONCE(vol->fixed);
		if (!bh)	/* it is only being added */
			goto bad;
		get_bh(bh);
	} else {
		cells.file = ADVFS5_FIXED_FILE(pos.vd, ADVFS5_FIXED_CELLS);
		cells.pos = pos.blk;
		bh = advfs_v5_map_bread(sb, &vol->cells, &cells);
		if (IS_ERR(bh))
			return PTR_ERR(bh);
	}
	/* The end of a transaction changes the buffer with this lock */
	lock_buffer(bh);
	memcpy(c, bh->b_data + sizeof(advfs5_blk_t) + pos.cell * sizeof(*c),
	    sizeof(*c));
	unlock_buffer(bh);
	brelse(bh);
	state = advfs5_cell_check(c, vs->blk_size, owner, &type);
	if (state == ADVFS5_CELL_OK)
		return 0;
	advfs_corrupt(sb, "file %llu of fileset %llu, cell %u in block %llu on volume %u: %s, type of the record: %u\n",
	    owner->file, owner->fileset, pos.cell, pos.blk, pos.vd,
	    advfs5_cell_strstate(state), type);
	return -EUCLEAN;
bad:
	advfs_corrupt(sb, "file %llu of fileset %llu: there is no cell 0x%llx\n",
	    owner->file, owner->fileset, addr);
	return -EUCLEAN;
}

int advfs_v5_read_cell(struct super_block *sb, uint64_t addr,
    const struct advfs5_cell_owner *owner, advfs5_cell_t *c)
{
	struct v5_sb *vs = V5_SB(sb);
	const int idx = srcu_read_lock(&vs->vol_srcu);
	const int err = v5_read_cell(sb, addr, owner, c);

	srcu_read_unlock(&vs->vol_srcu, idx);
	return err;
}

int advfs_v5_cell_place(struct super_block *sb, uint64_t addr, uint32_t *vd,
    uint64_t *at)
{
	struct v5_sb *vs = V5_SB(sb);
	const int idx = srcu_read_lock(&vs->vol_srcu);
	struct advfs5_cell_pos pos;
	struct advfs5_extent x;
	struct buffer_head *bh;
	struct v5_vol *vol = NULL;
	int err = -EUCLEAN;

	if (advfs5_cell_pos(vs->blk_size, addr, &pos))
		vol = READ_ONCE(vs->vol[pos.vd]);
	if (vol)
		err = advfs_v5_lookup(sb, &vol->cells, pos.blk, &x);
	if (!err && (!x.vd || x.unwritten))
		err = -EUCLEAN;
	if (!err) {
		*vd = x.vd;
		*at = (x.blk + pos.blk - x.off) << vs->blk_bits;
		/* This one is read from there, whatever the map says */
		if (pos.blk == ADVFS5_FIXED_BLK) {
			bh = READ_ONCE(vol->fixed);
			*vd = pos.vd;
			*at = bh ? (uint64_t)bh->b_blocknr * bh->b_size : 0;
		}
		*at += sizeof(advfs5_blk_t) + pos.cell * sizeof(advfs5_cell_t);
	}
	srcu_read_unlock(&vs->vol_srcu, idx);
	return err;
}

int advfs_v5_file_lookup(struct super_block *sb, struct v5_map *dir,
    uint64_t dir_file, uint32_t dir_reuse, uint64_t file, uint64_t *cell,
    uint32_t *reuse)
{
	struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_FILES,
		.file = dir_file, .reuse = dir_reuse };
	const advfs5_filenum_t *e;
	struct advfs5_extent x;
	struct buffer_head *bh;
	uint32_t entry;
	int err;

	owner.pos = advfs5_filenum_blk(V5_SB(sb)->blk_size, file, &entry);
	/* A number that was never used needs no block */
	err = advfs_v5_lookup(sb, dir, owner.pos, &x);
	if (err)
		return err;
	if (!x.vd)
		return -ENOENT;
	bh = advfs_v5_map_bread(sb, dir, &owner);
	if (IS_ERR(bh))
		return PTR_ERR(bh);
	e = (const void *)(bh->b_data + sizeof(advfs5_blk_t));
	lock_buffer(bh);
	*cell = ADVFS_R64(e[entry].cell);
	*reuse = ADVFS_R32(e[entry].reuse);
	unlock_buffer(bh);
	brelse(bh);
	return *cell ? 0 : -ENOENT;
}
