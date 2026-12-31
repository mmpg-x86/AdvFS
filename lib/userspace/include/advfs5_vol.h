/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_vol.h -- the blocks of a volume of version 5
 *
 * advfs_dom.h is for the versions before it, which share nothing
 * with this one but the place of the header.
 */

#ifndef _ADVFS5_VOL_H_
#define _ADVFS5_VOL_H_

#include <stdbool.h>
#include <stdint.h>

#include "advfs5_blk.h"
#include "advfs5_hdrs.h"

/* Gets what would be written, in place of the device.  Both return ADVFS_E_. */
struct advfs5_sink {
	int		(*write)(void *ctx, uint64_t pos, const void *buf,
			    size_t len);
	int		(*flush)(void *ctx);
	void		*ctx;
};

typedef struct advfs5_dev {
	const char	*path;
	int		 fd;
	bool		 rw;
	uint32_t	 sector;	/* that the drive writes as a whole, 0 if
					 * not known */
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
	const struct advfs5_sink *sink;	/* set by the caller, or NULL */
	bool		 cut_log;	/* set by the caller: a log that is
					 * damaged ends in front of that */
} advfs5_dev_t;

/* Whether fd is a volume of version 5, also if its header is damaged */
enum advfs5_kind advfs5_vol_kind(int fd);

/* The blocks of a volume that its device has.  A damaged header can say more. */
uint64_t advfs5_vol_blks(const advfs5_dev_t *v);

/* The physical sector of a device, 0 if it is not known */
uint32_t advfs5_vol_sector(int fd);

/*
 * Open a volume or an image, and read its header and the copies.  Returns
 * ADVFS_E_CORRUPT without a good one: only hdrs can be used then, and it has to
 * be closed.  With another error, which is reported, it is not open.  *v cannot
 * be copied, as h leads into it.
 *
 * With rw it is locked until it is closed, and one that is in use is refused.
 */
int advfs5_vol_open(advfs5_dev_t *v, const char *path, bool rw);
void advfs5_vol_close(advfs5_dev_t *v);

/* Two open volumes change their places */
void advfs5_vol_swap(advfs5_dev_t *a, advfs5_dev_t *b);

/* len bytes at byte pos, and make all writes durable.  ADVFS_E_IO if not. */
int advfs5_vol_write(const advfs5_dev_t *v, uint64_t pos, const void *buf,
    size_t len);
int advfs5_vol_flush(const advfs5_dev_t *v);

/* Whether the header is lost, or a copy contradicts it, and the others are
 * certain enough to write it again */
bool advfs5_vol_lost(const advfs5_dev_t *v);

/* Why such a header cannot be written again, or NULL */
const char *advfs5_vol_no_restore(const advfs5_dev_t *v);

/*
 * Write such a header again.  *v then uses it.  The check of the filesystem
 * must have passed with the copy, as the module trusts the header more.
 */
int advfs5_vol_restore(advfs5_dev_t *v);

/* Make the header and its copies equal, also after a change that was
 * interrupted.  Only if the header is a good one, and after a replay of the
 * log. */
int advfs5_vol_copies(const advfs5_dev_t *v);

/* Read the header and its copies again */
int advfs5_vol_reread(advfs5_dev_t *v);

/* Read len bytes at byte pos.  0 or errno, and ENODATA or EILSEQ
 * only if the drive says that it cannot read them any more. */
int advfs5_vol_pread(const advfs5_dev_t *v, uint64_t pos, void *buf,
    size_t len);

/* Read block blk to buf, which has blk_size bytes.  Returns ADVFS_E_IO if that
 * fails, ADVFS_E_SIZE_OVERFLOW if the volume has no such block */
int advfs5_vol_read(const advfs5_dev_t *v, uint64_t blk, void *buf);

/*
 * The same for a block of metadata.  Without an error *state says whether it is
 * one that belongs there, and to owner if that is not NULL.
 */
int advfs5_vol_meta(const advfs5_dev_t *v, uint64_t blk,
    const struct advfs5_blk_owner *owner, void *buf,
    enum advfs5_blk_state *state);

#endif /* _ADVFS5_VOL_H_ */
