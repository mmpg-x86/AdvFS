/* SPDX-License-Identifier: GPL-2.0-only */
/* Blocks whose data could not be written, see advfs_unwritten.c */
#ifndef ADVFS_UNWRITTEN_H
#define ADVFS_UNWRITTEN_H

#include <linux/fs.h>
#include <linux/iomap.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

struct bio;

struct advfs_unwritten {
	spinlock_t		lock;		/* irq-safe, for all of this */
	struct list_head	ranges;
	struct list_head	ioends;		/* done, for work to look at */
	struct work_struct	work;
	/* Changes with the ranges: what a lookup has said about blocks is not
	 * true any more */
	u32			gen;
	/* Why they could not be cleared last time */
	int			err;
	/* Of a regular file: up to here the blocks have what was written to
	 * them, or zeros. The size on disk is never more. It only changes with
	 * the lock of the extent map, too. */
	loff_t			safe_size;
};

typedef int (*advfs_uw_begin_t)(struct inode *inode, loff_t pos, loff_t length,
    unsigned int flags, struct iomap *iomap, struct iomap *srcmap);

/* Direct writes go through the page cache then */
static inline bool advfs_uw_any(const struct advfs_unwritten *uw)
{
	return !list_empty_careful(&uw->ranges);
}

int	advfs_uw_init(void);
void	advfs_uw_exit(void);
void	advfs_uw_init_inode(struct advfs_unwritten *uw);
void	advfs_uw_cut(struct inode *inode, struct advfs_unwritten *uw,
	    loff_t size);
int	advfs_uw_advance(struct advfs_unwritten *uw, loff_t size);
void	advfs_uw_trim(struct inode *inode, struct advfs_unwritten *uw,
	    loff_t pos, unsigned int flags, struct iomap *iomap);
int	advfs_uw_fix(struct inode *inode, struct advfs_unwritten *uw,
	    struct mutex *map_lock, advfs_uw_begin_t begin);
void	advfs_uw_no_place(struct inode *inode, struct advfs_unwritten *uw,
	    loff_t pos);
int	advfs_uw_remove_folio(struct address_space *mapping,
	    struct folio *folio, struct advfs_unwritten *uw);
bool	advfs_uw_wants(struct advfs_unwritten *uw,
	    const struct iomap_ioend *ioend);
void	advfs_uw_end_bio(struct bio *bio, struct advfs_unwritten *uw);

#endif
