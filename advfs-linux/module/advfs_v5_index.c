// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_index.c -- where the names of a large folder are
 *
 * On disk a folder is a row of blocks with names in no order. It gets an index on the
 * disk with its fourth block, see advfs5_index.h, which each transaction changes that
 * changes the names. If the filesystem or the folder does not have that, or something
 * is wrong with it, then the first look for a name in a folder with more than a few
 * blocks makes one in memory: a hash table from names to blocks, and for each block a
 * limit to the longest free entry in it.
 *
 * The one in memory is only a hint, and its users look into the block themselves. It has
 * every name of the folder, but also those that are gone, as a transaction that
 * removes a name can fail. With too many of these it is made again. A block can
 * have less room than the index says, never more.
 *
 * It is made before a transaction, as only the transaction can see its own
 * changes. A folder without one works too, but all its blocks are looked at.
 *
 * Whoever looks for a name has the inode lock at least shared, and whoever
 * changes the folder and its index has it for himself. So whoever gets that lock can
 * also free the index: the kernel asks for this when memory is short, see
 * index_scan(), as a folder can be in use for a long time.
 */

#include <linux/buffer_head.h>
#include <linux/hash.h>
#include <linux/sched/signal.h>
#include <linux/shrinker.h>
#include <linux/stringhash.h>

#include "advfs_v5.h"

/* Smaller folders have no index, and neither have larger ones */
#define INDEX_MIN_BLKS	3U
#define INDEX_MAX_BLKS	(1U << 24)
#define INDEX_MAX_BITS	22

/* After an error there is no index for so long */
#define INDEX_WAIT	(30 * HZ)

struct index_name {
	struct hlist_node	node;
	uint32_t		hash;
	uint32_t		blk;
};

struct v5_index {
	struct hlist_head	*table;
	uint32_t		bits;	/* the table has 1 << bits lists */
	uint32_t		names;	/* in the table */
	uint32_t		gone;	/* so many were removed */
	uint32_t		blks, max_blks;	/* used, and room, in free */
	uint16_t		*free;
	struct inode		*dir;
	struct list_head	lru;	/* in v5_sb, with index_lock */
	bool			used;	/* since index_scan() has seen it */
};

static uint32_t name_hash(const struct qstr *name)
{
	return full_name_hash(NULL, name->name, name->len);
}

static bool index_add(struct v5_index *ix, uint32_t hash, uint32_t blk)
{
	struct index_name *n = kmalloc(sizeof(*n), GFP_NOFS | __GFP_ACCOUNT);

	if (!n)
		return false;
	n->hash = hash;
	n->blk = blk;
	hlist_add_head(&n->node, &ix->table[hash_32(hash, ix->bits)]);
	ix->names++;
	if (ix->dir)
		atomic_long_inc(&V5_SB(ix->dir->i_sb)->index_names);
	return true;
}

static void index_free(struct v5_index *ix)
{
	struct hlist_node *next;
	struct index_name *n;
	uint32_t i;

	if (!ix)
		return;
	for (i = 0; ix->table && i < 1U << ix->bits; i++) {
		hlist_for_each_entry_safe(n, next, &ix->table[i], node)
			kfree(n);
		cond_resched();
	}
	kvfree(ix->table);
	kvfree(ix->free);
	kfree(ix);
}

/* -EINTR if the process is to end, and another error if there is no memory or a
 * block is damaged */
static struct v5_index *index_make(struct inode *dir, uint32_t blks)
{
	const uint32_t size = V5_SB(dir->i_sb)->blk_size;
	struct v5_index *ix = kzalloc(sizeof(*ix), GFP_NOFS);
	uint32_t blk;
	int err = -ENOMEM;

	if (!ix)
		return ERR_PTR(err);
	/* About 100 names fit into 4 KiB. The index is made again when the
	 * folder is four times as large. */
	ix->bits = clamp(ilog2(blks) + ilog2(size) - 5, 8,
	    INDEX_MAX_BITS);
	ix->blks = blks;
	ix->max_blks = roundup_pow_of_two(blks + 1);
	ix->table = kvcalloc(1U << ix->bits, sizeof(*ix->table),
	    GFP_NOFS | __GFP_ACCOUNT);
	ix->free = kvmalloc_array(ix->max_blks, sizeof(*ix->free),
	    GFP_NOFS | __GFP_ACCOUNT);
	if (!ix->table || !ix->free)
		goto fail;
	for (blk = 0; blk < blks; blk++) {
		const struct advfs5_blk_owner owner =
		    advfs_v5_folder_owner(dir, blk);
		const advfs5_dirent_t *e = NULL;
		struct buffer_head *bh;
		bool ok = true;

		bh = fatal_signal_pending(current) ? ERR_PTR(-EINTR) :
		    advfs_v5_map_bread(dir->i_sb, &V5_I(dir)->map, &owner);
		if (IS_ERR(bh)) {
			err = PTR_ERR(bh);
			goto fail;
		}
		ix->free[blk] = U16_MAX;
		while (ok && (e = advfs5_dirent_next(bh->b_data, size, e))) {
			const struct qstr name = QSTR_INIT((const char *)
			    (e + 1), e->name_len);

			if (e->file)
				ok = index_add(ix, name_hash(&name), blk);
		}
		brelse(bh);
		if (!ok)
			goto fail;
		cond_resched();
	}
	return ix;
fail:
	index_free(ix);
	return ERR_PTR(err);
}

/* From here on others can find it, and the shrinker too */
static void index_set(struct inode *dir, struct v5_index *ix)
{
	struct v5_sb *vs = V5_SB(dir->i_sb);

	ix->dir = dir;
	ix->used = true;
	atomic_long_add(ix->names, &vs->index_names);
	smp_store_release(&V5_I(dir)->index, ix);
	spin_lock(&vs->index_lock);
	list_add_tail(&ix->lru, &vs->indexes);
	vs->index_count++;
	spin_unlock(&vs->index_lock);
}

/* The caller has index_lock, and nobody uses the index */
static struct v5_index *index_take(struct inode *dir)
{
	struct v5_sb *vs = V5_SB(dir->i_sb);
	struct v5_index *ix = V5_I(dir)->index;

	lockdep_assert_held(&vs->index_lock);
	if (!ix)
		return NULL;
	V5_I(dir)->index = NULL;
	list_del(&ix->lru);
	vs->index_count--;
	atomic_long_sub(ix->names, &vs->index_names);
	return ix;
}

static unsigned long index_count(struct shrinker *s, struct shrink_control *sc)
{
	const struct v5_sb *vs = s->private_data;

	return atomic_long_read(&vs->index_names) ?: SHRINK_EMPTY;
}

/*
 * Free the indexes that were not used for the longest time. This can be in a
 * transaction, and with any lock, also that of a folder, so it does not wait for
 * one. An inode stays while its index is in the list, as it takes it out first.
 */
static unsigned long index_scan(struct shrinker *s, struct shrink_control *sc)
{
	struct v5_sb *vs = s->private_data;
	unsigned long names = 0;
	uint32_t left;

	spin_lock(&vs->index_lock);
	for (left = vs->index_count; left && names < sc->nr_to_scan; left--) {
		struct v5_index *ix;
		struct inode *dir;

		if (list_empty(&vs->indexes))
			break;
		ix = list_first_entry(&vs->indexes, struct v5_index, lru);
		dir = ix->dir;
		if (READ_ONCE(ix->used) || !inode_trylock(dir)) {
			WRITE_ONCE(ix->used, false);
			list_move_tail(&ix->lru, &vs->indexes);
			cond_resched_lock(&vs->index_lock);
			continue;
		}
		index_take(dir);
		inode_unlock(dir);
		spin_unlock(&vs->index_lock);
		names += ix->names;
		index_free(ix);
		spin_lock(&vs->index_lock);
	}
	spin_unlock(&vs->index_lock);
	if (!names)
		return SHRINK_STOP;
	/* It frees whole ones, which can be more than it was asked for */
	sc->nr_scanned = max(sc->nr_scanned, names);
	return names;
}

int advfs_v5_index_init(struct super_block *sb)
{
	struct v5_sb *vs = V5_SB(sb);

	vs->index_shrinker = shrinker_alloc(0, "advfs-v5-index:%s", sb->s_id);
	if (!vs->index_shrinker)
		return -ENOMEM;
	vs->index_shrinker->count_objects = index_count;
	vs->index_shrinker->scan_objects = index_scan;
	vs->index_shrinker->private_data = vs;
	shrinker_register(vs->index_shrinker);
	return 0;
}

void advfs_v5_index_exit(struct super_block *sb)
{
	shrinker_free(V5_SB(sb)->index_shrinker);
	V5_SB(sb)->index_shrinker = NULL;
}

static uint64_t folder_blks(struct inode *dir)
{
	return i_size_read(dir) >> V5_SB(dir->i_sb)->blk_bits;
}

/* ------------------------------------------------------------------ */
/* On the disk                                                        */
/* ------------------------------------------------------------------ */

/* Is there an index on the disk that can be used? */
bool advfs_v5_index_good(struct inode *dir)
{
	const struct v5_names *n = smp_load_acquire(&V5_I(dir)->names);

	return n && n->map.here && n->map.state == ADVFS5_INDEX_GOOD &&
	    !READ_ONCE(n->wrong);
}

/* From now on there is one in memory. The next change of the folder makes a mark in
 * the one on the disk, as it is not kept up any more. */
void advfs_v5_index_wrong(struct inode *dir, const char *why)
{
	struct v5_names *n = V5_I(dir)->names;

	if (!n || xchg(&n->wrong, true))
		return;
	advfs_err(dir->i_sb, "folder %llu of %s: %s. Its index is not used any more, fsck makes a new one.\n",
	    V5_I(dir)->file, V5_I(dir)->set->name, why);
}

uint64_t advfs_v5_index_hash(struct inode *dir, const struct qstr *name)
{
	return advfs5_name_hash(V5_SB(dir->i_sb)->hdr.hash_seed, name->name,
	    name->len);
}

/* Does the inode still need its part of the index, as the folder can get one? */
static bool names_missing(struct inode *dir)
{
	const struct v5_inode *vi = V5_I(dir);

	return !smp_load_acquire(&vi->names) &&
	    advfs_v5_has_index(V5_SB(dir->i_sb)) && !vi->read_only &&
	    !sb_rdonly(dir->i_sb);
}

/* ------------------------------------------------------------------ */
/* Look for names                                                     */
/* ------------------------------------------------------------------ */

/* Make the index in memory if there should be one. Not in a transaction. The only
 * error is -EINTR, if the process is to end. */
int advfs_v5_index_make(struct inode *dir)
{
	struct v5_inode *vi = V5_I(dir);
	uint64_t blks = folder_blks(dir);
	struct v5_index *ix;
	int err = 0;

	if (blks < INDEX_MIN_BLKS || advfs_v5_index_good(dir) ||
	    (!names_missing(dir) && (blks > INDEX_MAX_BLKS ||
	    smp_load_acquire(&vi->index))))
		return 0;
	if (mutex_lock_killable(&vi->index_lock))
		return -EINTR;
	if (names_missing(dir)) {
		const struct advfs5_cell_owner owner = advfs_v5_file_owner(dir);

		smp_store_release(&vi->names, advfs_v5_names_new(&owner));
	}
	if (!vi->index && blks <= INDEX_MAX_BLKS && (!vi->index_wait ||
	    time_after(jiffies, vi->index_wait))) {
		ix = index_make(dir, blks);
		if (!IS_ERR(ix)) {
			index_set(dir, ix);
		} else if (ix == ERR_PTR(-EINTR)) {
			err = -EINTR;
		} else {
			vi->index_wait = (jiffies + INDEX_WAIT) | 1;
		}
	}
	mutex_unlock(&vi->index_lock);
	return err;
}

/* The next block, from *blk on, that can have the name. False if there is
 * none. */
static bool index_find(struct inode *dir, const struct qstr *name,
    uint64_t *blk)
{
	struct v5_index *ix = smp_load_acquire(&V5_I(dir)->index);
	uint32_t hash = name_hash(name);
	const struct index_name *n;
	uint64_t found = U64_MAX;

	if (!ix)
		return *blk < folder_blks(dir);
	if (!READ_ONCE(ix->used))
		WRITE_ONCE(ix->used, true);
	hlist_for_each_entry(n, &ix->table[hash_32(hash, ix->bits)], node)
		if (n->hash == hash && n->blk >= *blk)
			found = min_t(uint64_t, found, n->blk);
	*blk = found;
	/* A block that a transaction could not add has names in the index */
	return found < folder_blks(dir);
}

/* Look for a name in the blocks that can have it, one after the other */
void advfs_v5_find_begin(struct inode *dir, const struct qstr *name,
    struct v5_find *f)
{
	f->name = name;
	f->blk = ~0ULL;
	f->pos = 0;
	/* "." and ".." are not in it, but in the first block */
	f->disk = advfs_v5_index_good(dir) && !advfs_v5_is_dots(name);
	if (f->disk)
		f->hash = advfs_v5_index_hash(dir, name);
}

/* False if there is no other. If advfs_v5_index_good() has changed until then, the
 * answer is not worth anything. */
bool advfs_v5_find_next(struct inode *dir, struct v5_find *f)
{
	int err;

	if (!f->disk) {
		f->blk++;
		return index_find(dir, f->name, &f->blk);
	}
	if (f->pos == ADVFS5_INDEX_MAX_SAME)
		return false;
	err = advfs_v5_names_find(dir->i_sb, &V5_I(dir)->names->map,
	    advfs5_index_key(f->hash, f->pos++), &f->blk);
	if (err) {
		advfs_v5_index_wrong(dir, "a block of the index cannot be used");
		return false;
	}
	if (f->blk == ~0ULL)
		return false;
	if (f->blk >= folder_blks(dir)) {
		advfs_v5_index_wrong(dir, "an entry of the index is behind the end");
		return false;
	}
	return true;
}

/* The name is not in this block. Then another one with the same hash has to be. */
void advfs_v5_find_miss(struct inode *dir, struct v5_find *f, const void *data)
{
	const uint32_t size = V5_SB(dir->i_sb)->blk_size;
	const uint64_t key = advfs5_index_key(f->hash, 0);
	const advfs5_dirent_t *e = NULL;

	if (!f->disk)
		return;
	while ((e = advfs5_dirent_next(data, size, e))) {
		const struct qstr name = QSTR_INIT((const char *)(e + 1),
		    e->name_len);

		if (e->file && advfs5_index_key(advfs_v5_index_hash(dir, &name),
		    0) == key)
			return;
	}
	advfs_v5_index_wrong(dir, "an entry of the index has the wrong block");
}

/* The next block, from *blk on, that can have a free entry of len bytes */
bool advfs_v5_index_room(struct inode *dir, uint32_t len, uint64_t *blk)
{
	const struct v5_index *ix = V5_I(dir)->index;
	uint64_t blks = folder_blks(dir);

	for (; ix && *blk < min_t(uint64_t, blks, ix->blks); ++*blk)
		if (ix->free[*blk] >= len)
			break;
	return *blk < blks;
}

/* The caller has the inode lock for himself in what follows, and nobody else
 * uses the index */

/* A block has a longest free entry of so many bytes */
void advfs_v5_index_set_room(struct inode *dir, uint64_t blk, uint32_t len)
{
	struct v5_index *ix = V5_I(dir)->index;

	if (ix && blk < ix->blks)
		ix->free[blk] = min_t(uint32_t, len, U16_MAX);
}

void advfs_v5_index_drop(struct inode *dir)
{
	struct v5_sb *vs = V5_SB(dir->i_sb);
	struct v5_index *ix;

	if (!V5_I(dir)->index)
		return;
	spin_lock(&vs->index_lock);
	ix = index_take(dir);
	spin_unlock(&vs->index_lock);
	index_free(ix);
}

/* The inode goes away. Nobody has locked it, except perhaps the shrinker: that can just
 * have taken the index, and has the lock of the inode until it gives index_lock back. So
 * this also waits for index_lock if there is no index. */
void advfs_v5_index_evict(struct inode *inode)
{
	struct v5_sb *vs = V5_SB(inode->i_sb);
	struct v5_index *ix;

	if (!S_ISDIR(inode->i_mode))
		return;
	spin_lock(&vs->index_lock);
	ix = index_take(inode);
	spin_unlock(&vs->index_lock);
	index_free(ix);
}

/* The block gets the name, and is perhaps a new one */
void advfs_v5_index_add(struct inode *dir, const struct qstr *name,
    uint64_t blk)
{
	struct v5_index *ix = V5_I(dir)->index;

	if (!ix)
		return;
	if (blk >= ix->blks) {
		if (blk >= ix->max_blks || (ix->bits < INDEX_MAX_BITS &&
		    ix->names >> ix->bits > 4)) {
			advfs_v5_index_drop(dir);
			return;
		}
		while (ix->blks <= blk)
			ix->free[ix->blks++] = U16_MAX;
	}
	if (!index_add(ix, name_hash(name), blk))
		advfs_v5_index_drop(dir);
}

/* The block loses a name */
void advfs_v5_index_remove(struct inode *dir, uint64_t blk)
{
	struct v5_index *ix = V5_I(dir)->index;

	if (!ix)
		return;
	if (++ix->gone > ix->names / 2 + 1000)
		advfs_v5_index_drop(dir);
	else
		advfs_v5_index_set_room(dir, blk, U16_MAX);
}
