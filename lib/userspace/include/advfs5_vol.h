/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_vol.h -- the blocks of a volume of version 5
 *
 * Only reads.  advfs_dom.h is for the versions before it, which share nothing
 * with this one but the place of the header.
 */

#ifndef _ADVFS5_VOL_H_
#define _ADVFS5_VOL_H_

#include <stdbool.h>
#include <stdint.h>

#include "advfs5_blk.h"
#include "advfs5_hdrs.h"

typedef struct advfs5_vol {
	const char	*path;
	int		 fd;
	bool		 in_use;	/* mounted: it can change while we read */
	advfs5_hdrs_t	 hdrs;
	const advfs5_hdr_t *h;		/* the one that counts, or NULL */
	/* From that header */
	uint32_t	 vd;
	uint32_t	 blk_size;	/* in bytes */
	unsigned int	 blk_bits;
	uint64_t	 nblk;
	bool		 newer;		/* has something incompatible that is not
					 * known here: only to look at */
} advfs5_vol_t;

/*
 * Whether fd is a volume of version 5, also if its header is damaged.  A volume
 * whose change to version 5 was interrupted is none: *unfinished is set if its
 * old superblock is damaged and there is a copy with the mark of this.  The far
 * copy does not matter, as a volume of version 4 can have an old one there.
 */
bool advfs5_vol_is(int fd, bool *unfinished);

/*
 * Open a volume or an image, and read its header and the copies.  Returns
 * ADVFS_E_CORRUPT without a good one: only hdrs can be used then, and it has to
 * be closed.  With another error, which is reported, it is not open.  *v cannot
 * be copied, as h leads into it.
 */
int advfs5_vol_open(advfs5_vol_t *v, const char *path);
void advfs5_vol_close(advfs5_vol_t *v);

/* Read block blk to buf, which has blk_size bytes.  Returns ADVFS_E_IO if that
 * fails, ADVFS_E_SIZE_OVERFLOW if the volume has no such block */
int advfs5_vol_read(const advfs5_vol_t *v, uint64_t blk, void *buf);

/*
 * The same for a block of metadata.  Without an error *state says whether it is
 * one that belongs there, and to owner if that is not NULL.
 */
int advfs5_vol_meta(const advfs5_vol_t *v, uint64_t blk,
    const struct advfs5_blk_owner *owner, void *buf,
    enum advfs5_blk_state *state);

#endif /* _ADVFS5_VOL_H_ */
