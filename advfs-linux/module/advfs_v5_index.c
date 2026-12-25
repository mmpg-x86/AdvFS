// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_index.c -- where the names of a large folder are, in memory
 *
 * On disk a folder is a row of blocks with names in no order. The first look
 * for a name in a folder with more than a few blocks makes an index of it: a
 * hash table from names to blocks, and for each block a limit to the longest
 * free entry in it.
 *
 * The index is only a hint, and its users look into the block themselves. It has
 * every name of the folder, but also those that are gone, as a transaction that
 * removes a name can fail. With too many of these it is made again. A block can
 * have less room than the index says, never more.
 *
 * It is made before a transaction, as only the transaction can see its own
 * changes. A folder without one works too, but all its blocks are looked at.
 *
 * Whoever looks for a name has the inode lock at least shared, and whoever
 * changes the folder and its index has it for himself.
 */

#include <linux/buffer_head.h>
#include <linux/hash.h>
#include <linux/sched/signal.h>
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

static uint64_t folder_blks(struct inode *dir)
{
	return i_size_read(dir) >> V5_SB(dir->i_sb)->blk_bits;
}

/* Make the index if there should be one. Not in a transaction. The only error is
 * -EINTR, if the process is to end. */
int advfs_v5_index_make(struct inode *dir)
{
	struct v5_inode *vi = V5_I(dir);
	uint64_t blks = folder_blks(dir);
	struct v5_index *ix;
	int err = 0;

	if (smp_load_acquire(&vi->index) || blks < INDEX_MIN_BLKS ||
	    blks > INDEX_MAX_BLKS)
		return 0;
	if (mutex_lock_killable(&vi->index_lock))
		return -EINTR;
	if (!vi->index && (!vi->index_wait ||
	    time_after(jiffies, vi->index_wait))) {
		ix = index_make(dir, blks);
		if (!IS_ERR(ix)) {
			smp_store_release(&vi->index, ix);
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
bool advfs_v5_index_find(struct inode *dir, const struct qstr *name,
    uint64_t *blk)
{
	const struct v5_index *ix = smp_load_acquire(&V5_I(dir)->index);
	uint32_t hash = name_hash(name);
	const struct index_name *n;
	uint64_t found = U64_MAX;

	if (!ix)
		return *blk < folder_blks(dir);
	hlist_for_each_entry(n, &ix->table[hash_32(hash, ix->bits)], node)
		if (n->hash == hash && n->blk >= *blk)
			found = min_t(uint64_t, found, n->blk);
	*blk = found;
	/* A block that a transaction could not add has names in the index */
	return found < folder_blks(dir);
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
	index_free(V5_I(dir)->index);
	V5_I(dir)->index = NULL;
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
