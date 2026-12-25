/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_vol.c -- the blocks of a volume of version 5
 */
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"

#include "advfs5_vol.h"
#include "advfs_dom.h"
#include "advfs_io_posix.h"

/* 0 if it cannot be read */
static uint32_t
magic_at(int fd, uint64_t pos, advfs5_hdr_t *h)
{
	advfs_io_ops_t io;

	advfs_io_posix_init(&io, &fd);
	return io.read(io.ctx, pos, h, sizeof(*h)) == 0 ?
	    ADVFS_R32(h->magic) : 0;
}

bool
advfs5_vol_is(int fd, bool *unfinished)
{
	advfs5_hdr_t h;
	uint32_t magic;

	*unfinished = false;
	/* Both versions have their first magic number there.  A good old one
	 * counts until the change is done, and so does one that mkfs_advfs has
	 * written later. */
	magic = magic_at(fd, ADVFS5_HDR_POS, &h);
	if (magic == ADVFS_MAGIC_V5 || magic == MSFS_MAGIC)
		return magic == ADVFS_MAGIC_V5;
	if (magic_at(fd, ADVFS5_HDR_NEAR_POS, &h) != ADVFS_MAGIC_V5)
		return false;
	*unfinished = advfs5_hdr_check(&h, ADVFS5_HDR_NEAR_POS) ==
	    ADVFS5_HDR_UNFINISHED;
	return !*unfinished;
}

int
advfs5_vol_open(advfs5_vol_t *v, const char *path)
{
	struct stat st;

	memset(v, 0, sizeof(*v));
	v->path = path;
	v->fd = -1;
	/* Linux refuses O_EXCL on a device that is mounted */
	if (stat(path, &st) == 0 && S_ISBLK(st.st_mode)) {
		v->fd = open(path, O_RDONLY | O_EXCL | O_CLOEXEC);
		v->in_use = v->fd < 0 && errno == EBUSY;
	}
	/* It can be a FIFO */
	if (v->fd < 0)
		v->fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (v->fd < 0 || fstat(v->fd, &st) != 0) {
		fprintf(stderr, "%s: %s\n", path, strerror(errno));
		advfs5_vol_close(v);
		return ADVFS_E_IO;
	}
	if (!S_ISBLK(st.st_mode) && !S_ISREG(st.st_mode)) {
		fprintf(stderr, "%s: not a block device or an image file\n",
		    path);
		advfs5_vol_close(v);
		return ADVFS_E_IO;
	}
	v->in_use = v->in_use || advfs_image_in_use(&st);
	if (!advfs5_hdrs_read(v->fd, advfs_io_posix_size(v->fd), &v->hdrs))
		return ADVFS_E_CORRUPT;
	v->h = &v->hdrs.copy[v->hdrs.best].h;
	v->vd = ADVFS_R16(v->h->vd_index);
	v->blk_size = ADVFS_R32(v->h->blk_size);
	v->blk_bits = advfs5_hdr_blk_bits(v->h);
	v->nblk = ADVFS_R64(v->h->blk_cnt);
	v->newer = advfs5_hdr_access(v->h, false) == ADVFS5_REFUSE;
	return ADVFS_E_OK;
}

void
advfs5_vol_close(advfs5_vol_t *v)
{
	if (v->fd >= 0)
		close(v->fd);
	v->fd = -1;
	v->h = NULL;
}

int
advfs5_vol_read(const advfs5_vol_t *v, uint64_t blk, void *buf)
{
	advfs_io_ops_t io;
	int fd = v->fd;

	if (v->h == NULL || blk >= v->nblk)
		return ADVFS_E_SIZE_OVERFLOW;
	advfs_io_posix_init(&io, &fd);
	return io.read(io.ctx, blk << v->blk_bits, buf, v->blk_size) == 0 ?
	    ADVFS_E_OK : ADVFS_E_IO;
}

int
advfs5_vol_meta(const advfs5_vol_t *v, uint64_t blk,
    const struct advfs5_blk_owner *owner, void *buf,
    enum advfs5_blk_state *state)
{
	int rc = advfs5_vol_read(v, blk, buf);

	if (rc == ADVFS_E_OK)
		*state = advfs5_blk_check(buf, v->blk_size, v->h->meta_uuid,
		    advfs5_addr(v->vd, blk), owner);
	return rc;
}
