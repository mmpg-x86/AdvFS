/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade_undo.h -- what leads back from an upgrade to version 5
 *
 * The upgrade leaves all metadata of version 4 where it is, except two pages.
 * The undo file has these, and a checksum for each of the others, which proves
 * that nothing has changed them since.
 */

#ifndef _ADVFS_UPGRADE_UNDO_H_
#define _ADVFS_UPGRADE_UNDO_H_

#include <stdio.h>

#include "advfs_dom.h"
#include "advfs_upgrade.h"

/* The two pages of version 4 that the upgrade writes to: that of the
 * superblock, and the first one of the metadata */
#define ADVFS_UPGRADE_SB	((uint32_t)MSFS_FAKE_SB_BLK)
#define ADVFS_UPGRADE_FIRST	((uint32_t)MSFS_RESERVED_BLKS)

/* The copy of the header h for byte pos.  mark: it says that the upgrade is not
 * finished, so nobody uses it. */
void advfs_upgrade_copy(const advfs5_hdr_t *h, uint64_t pos, bool mark,
    uint8_t buf[ADVFS_UPGRADE_BLK]);

/* To read what is on the disk, and not what is in the page cache */
typedef struct advfs_upgrade_disk {
	int		 fd;
	bool		 direct;	/* false: the cache is dropped first */
	uint8_t		*mem;		/* a page, aligned */
} advfs_upgrade_disk_t;

int  advfs_upgrade_disk_open(advfs_upgrade_disk_t *d, int fd);
void advfs_upgrade_disk_close(advfs_upgrade_disk_t *d);
/* len bytes at pos to d->mem, both multiples of 4096 and at most a page */
int  advfs_upgrade_disk_read(const advfs_upgrade_disk_t *d, uint64_t pos,
    size_t len);

/* A page of the metadata of version 4 */
typedef struct advfs_upgrade_page {
	uint32_t	page;
	uint32_t	crc;
} advfs_upgrade_page_t;

/* The start of the undo file.  Numbers are little-endian, as on the volume. */
typedef struct advfs_undo_head {
	uint8_t		magic[8];
	uint32_t	version;
	uint32_t	crc;		/* CRC32C of the file, with 0 here */
	uint64_t	dev_size;	/* bytes */
	uint64_t	npage;		/* that follow this head */
	uint8_t		spare[4096 - 32];
	uint8_t		sb[ADVFS_PGSZ];		/* the pages as they were */
	uint8_t		first[ADVFS_PGSZ];
	uint8_t		anchor[2][ADVFS_UPGRADE_BLK];
	uint8_t		hdr[4096];	/* the new header is in front */
} advfs_undo_head_t;

ADVFS_STATIC_ASSERT(sizeof(advfs_undo_head_t) == 32768, advfs_undo_head_sz);

#define ADVFS_UNDO_MAGIC	"AdvFSbak"
#define ADVFS_UNDO_VERSION	1U

typedef struct advfs_undo_data {
	advfs_undo_head_t head;
	advfs_upgrade_page_t *page;	/* in the byte order of the machine */
	size_t		 n, alloc;
} advfs_undo_data_t;

/*
 * Take the two pages and all checksums from the disk.  The domain must be of
 * version 4 made by us, with one volume.
 */
int  advfs_undo_take(advfs_undo_data_t *u, advfs_dom_t *dom,
    const advfs_upgrade_disk_t *d);
void advfs_undo_free(advfs_undo_data_t *u);

/* Whether the metadata of version 4 on the disk is that of u.  With all the two
 * pages have to be the same, too.  ADVFS_E_CORRUPT: it is not, and *page is the
 * first one that differs. */
int  advfs_undo_same(const advfs_undo_data_t *u, const advfs_upgrade_disk_t *d,
    bool all, uint32_t *page);

/* Write u for this plan to a new file, durably.  Messages go to stderr. */
int  advfs_undo_write(advfs_undo_data_t *u, const advfs_upgrade_plan_t *plan,
    int vol_fd, const char *path);
/* Read it again.  ADVFS_E_CORRUPT if it is not a good undo file. */
int  advfs_undo_read(advfs_undo_data_t *u, const char *path);

#endif /* _ADVFS_UPGRADE_UNDO_H_ */
