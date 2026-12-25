// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_dindex.c -- where the names of a large directory are, in memory
 *
 * On disk a directory is a row of pages with names in no order. To find one,
 * or to find that there is none, takes all pages. So the first look into a
 * directory with more than a few pages makes an index of it: a hash table
 * from names to pages, and for every page a limit to the free space in it.
 *
 * The index is only a hint, for which all users read the page themselves:
 * - It has every name of the directory. It can also have names that are gone,
 *   as transactions that remove a name can fail. When too many names have been
 *   removed it is dropped, and made again when it is needed.
 * - Pages can have less free space than it says, never more.
 *
 * The inode lock keeps the directory from changing while the index is made or
 * used, and dir_lock protects the index from others that look for names.
 */

#include "advfs_internal.h"
#include <linux/hash.h>
#include <linux/stringhash.h>

/* A directory with fewer pages has no index, and neither has one with more */
#define DINDEX_MIN_PAGES	3
#define DINDEX_MAX_PAGES	(1U << 20)

struct advfs_dindex_name {
	struct hlist_node	node;
	uint32_t		hash;
	uint32_t		page;
};

struct advfs_dindex {
	struct hlist_head	*table;
	unsigned int		bits;	/* the table has 1 << bits lists */
	uint32_t		names;	/* in the table */
	uint32_t		gone;	/* of those, about as many were removed */
	uint32_t		pages;
	uint32_t		max_pages;	/* room in free */
	uint16_t		*free;	/* a page has no more in one piece */
};

static uint32_t dindex_hash(const char *name, uint32_t len)
{
	return full_name_hash(NULL, name, len);
}

static struct advfs_dindex_name *dindex_find(const struct advfs_dindex *ix,
    uint32_t hash, uint32_t page)
{
	struct advfs_dindex_name *n;

	hlist_for_each_entry(n, &ix->table[hash_32(hash, ix->bits)], node)
		if (n->hash == hash && n->page == page)
			return n;
	return NULL;
}

static int dindex_add(struct advfs_dindex *ix, uint32_t hash, uint32_t page)
{
	struct advfs_dindex_name *n;

	n = kmalloc(sizeof(*n), GFP_NOFS | __GFP_ACCOUNT);
	if (!n)
		return -ENOMEM;
	n->hash = hash;
	n->page = page;
	hlist_add_head(&n->node, &ix->table[hash_32(hash, ix->bits)]);
	ix->names++;
	return 0;
}

static void dindex_free(struct advfs_dindex *ix)
{
	struct advfs_dindex_name *n;
	struct hlist_node *next;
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

/* The longest free piece of a page. Free entries that follow each other count
 * as one. */
static uint32_t dindex_page_free(const void *page)
{
	const advfs_dir_entry_t *e;
	uint32_t run = 0, most = 0;
	advfs_dir_iter_t it;

	advfs_dir_iter_init(&it, page);
	while ((e = advfs_dir_iter_next(&it)) != NULL) {
		run = ADVFS_R32(e->tag_num) ? 0 : run + ADVFS_R16(e->size);
		most = max(most, run);
	}
	return most;
}

static struct advfs_dindex *dindex_make(struct inode *dir, uint32_t pages)
{
	struct advfs_dindex *ix;
	uint32_t pg;
	void *buf;
	int err = -ENOMEM;

	buf = kmalloc(ADVFS_PGSZ, GFP_NOFS);
	ix = kzalloc(sizeof(*ix), GFP_NOFS);
	if (!buf || !ix)
		goto fail;
	/* About 200 names fit into a page. When the directory has twice as
	 * many pages the index is made again, with a larger table. */
	ix->bits = clamp(ilog2(pages) + 7, 8, 20);
	ix->pages = pages;
	ix->max_pages = roundup_pow_of_two(pages + 1);
	ix->table = kvcalloc(1U << ix->bits, sizeof(*ix->table),
	    GFP_NOFS | __GFP_ACCOUNT);
	ix->free = kvmalloc_array(ix->max_pages, sizeof(*ix->free),
	    GFP_NOFS | __GFP_ACCOUNT);
	if (!ix->table || !ix->free)
		goto fail;

	for (pg = 0; pg < pages; pg++) {
		const advfs_dir_entry_t *e;
		advfs_dir_iter_t it;

		err = advfs_read_dir_page(dir, pg, buf);
		if (err)
			goto fail;
		ix->free[pg] = dindex_page_free(buf);
		advfs_dir_iter_init(&it, buf);
		while ((e = advfs_dir_iter_next(&it)) != NULL) {
			uint32_t len = ADVFS_R16(e->namecount);

			if (!ADVFS_R32(e->tag_num) ||
			    offsetof(advfs_dir_entry_t, name) + len >
			    ADVFS_R16(e->size))
				continue;
			err = dindex_add(ix, dindex_hash(e->name, len), pg);
			if (err)
				goto fail;
		}
		if (fatal_signal_pending(current)) {
			err = -EINTR;
			goto fail;
		}
		cond_resched();
	}
	kfree(buf);
	return ix;

fail:
	kfree(buf);
	dindex_free(ix);
	return ERR_PTR(err);
}

/* The index of a directory with that many pages, or NULL if it has none.
 * With make a new one is made if there is none or it is not good any more. */
static struct advfs_dindex *dindex_get(struct inode *dir, uint32_t pages,
    bool make)
{
	struct advfs_inode_info *ii = ADVFS_I(dir);
	struct advfs_dindex *ix = ii->dindex;

	lockdep_assert_held(&ii->dir_lock);
	if (pages < DINDEX_MIN_PAGES || pages > DINDEX_MAX_PAGES)
		return NULL;
	if (!make)
		return ix && ix->pages == pages ? ix : NULL;
	if (ix && (ix->pages != pages || ix->gone > ix->names / 2 + 64)) {
		dindex_free(ix);
		ix = NULL;
	}
	if (!ix && (!ii->dindex_retry ||
	    time_after(jiffies, ii->dindex_retry))) {
		ix = dindex_make(dir, pages);
		/* It works without. Do not read everything twice each time,
		 * but memory can be short for a moment only. */
		ii->dindex_retry = 0;
		if (IS_ERR(ix)) {
			if (PTR_ERR(ix) != -EINTR)
				ii->dindex_retry = (jiffies + 30 * HZ) | 1;
			ix = NULL;
		}
	}
	ii->dindex = ix;
	return ix;
}

/*
 * The pages of the directory that can have a name, at most max. Returns how
 * many, or -1 if all pages have to be looked at. make is false while there is
 * a transaction that may have changed the directory.
 */
int advfs_dindex_lookup(struct inode *dir, uint32_t pages, const char *name,
    uint32_t len, uint32_t *found, int max, bool make)
{
	struct advfs_inode_info *ii = ADVFS_I(dir);
	uint32_t hash = dindex_hash(name, len);
	struct advfs_dindex_name *n;
	struct advfs_dindex *ix;
	int count = -1;

	mutex_lock(&ii->dir_lock);
	ix = dindex_get(dir, pages, make);
	if (ix) {
		count = 0;
		hlist_for_each_entry(n, &ix->table[hash_32(hash, ix->bits)],
		    node) {
			if (n->hash != hash)
				continue;
			if (count == max) {
				count = -1;
				break;
			}
			found[count++] = n->page;
		}
	}
	mutex_unlock(&ii->dir_lock);
	return count;
}

/* The first page from start on that may have need free bytes in one piece. All
 * pages may if there is no index. */
uint32_t advfs_dindex_room(struct inode *dir, uint32_t pages, uint32_t start,
    uint32_t need)
{
	struct advfs_inode_info *ii = ADVFS_I(dir);
	struct advfs_dindex *ix;

	mutex_lock(&ii->dir_lock);
	ix = dindex_get(dir, pages, true);
	while (ix && start < pages && ix->free[start] < need)
		start++;
	mutex_unlock(&ii->dir_lock);
	return start;
}

/* A page has turned out to have no more than that. The directory is locked
 * for writing, and there is no transaction. */
void advfs_dindex_no_room(struct inode *dir, uint32_t page, uint32_t most)
{
	struct advfs_inode_info *ii = ADVFS_I(dir);

	mutex_lock(&ii->dir_lock);
	if (ii->dindex && page < ii->dindex->pages)
		ii->dindex->free[page] = most;
	mutex_unlock(&ii->dir_lock);
}

/* An empty page was added to the directory */
void advfs_dindex_new_page(struct inode *dir, uint32_t page)
{
	struct advfs_inode_info *ii = ADVFS_I(dir);
	struct advfs_dindex *ix;

	mutex_lock(&ii->dir_lock);
	ix = ii->dindex;
	if (ix && page == ix->pages && page < ix->max_pages) {
		ix->free[page] = ADVFS_DIR_USABLE_SZ;
		ix->pages++;
	} else if (ix) {
		/* Has to be made again, twice as large */
		dindex_free(ix);
		ii->dindex = NULL;
	}
	mutex_unlock(&ii->dir_lock);
}

/* A name was put into a page, in a transaction that can still fail */
void advfs_dindex_added(struct inode *dir, uint32_t page, const char *name,
    uint32_t len)
{
	struct advfs_inode_info *ii = ADVFS_I(dir);
	uint32_t hash = dindex_hash(name, len);
	struct advfs_dindex *ix;

	mutex_lock(&ii->dir_lock);
	ix = ii->dindex;
	if (ix && dindex_find(ix, hash, page)) {
		if (ix->gone)
			ix->gone--;
	} else if (ix && dindex_add(ix, hash, page)) {
		dindex_free(ix);
		ii->dindex = NULL;
	}
	mutex_unlock(&ii->dir_lock);
}

/* A name was removed from a page, in a transaction that can still fail */
void advfs_dindex_removed(struct inode *dir, uint32_t page)
{
	struct advfs_inode_info *ii = ADVFS_I(dir);

	mutex_lock(&ii->dir_lock);
	if (ii->dindex && page < ii->dindex->pages) {
		ii->dindex->gone++;
		ii->dindex->free[page] = ADVFS_DIR_USABLE_SZ;
	}
	mutex_unlock(&ii->dir_lock);
}

/* The inode goes away */
void advfs_dindex_drop(struct inode *dir)
{
	struct advfs_inode_info *ii = ADVFS_I(dir);

	dindex_free(ii->dindex);
	ii->dindex = NULL;
}
