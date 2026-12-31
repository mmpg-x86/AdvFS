/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_vol.c -- the blocks of a volume of version 5
 */
#define _GNU_SOURCE	/* O_DIRECT */
#include <sys/ioctl.h>
#include <sys/stat.h>
#ifdef __linux__
#include <linux/fs.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"

#include "advfs5_vol.h"
#include "advfs_dom.h"
#include "advfs_io_posix.h"

/* What direct I/O needs at most, but for drives with larger sectors */
#define DIRECT_ALIGN	4096U

enum advfs5_kind
advfs5_vol_kind(int fd)
{
	return advfs5_hdrs_kind(fd, advfs_io_posix_size(fd));
}

uint64_t
advfs5_vol_blks(const advfs5_dev_t *v)
{
	const uint64_t have = v->hdrs.size >> v->blk_bits;

	return v->hdrs.cut && have < v->nblk ? have : v->nblk;
}

uint32_t
advfs5_vol_sector(int fd)
{
#ifdef BLKPBSZGET
	unsigned int size;
	struct stat st;

	if (fstat(fd, &st) == 0 && S_ISBLK(st.st_mode) &&
	    ioctl(fd, BLKPBSZGET, &size) == 0)
		return size;
#else
	(void)fd;
#endif
	return 0;
}

static int
open_failed(advfs5_dev_t *v, const char *why)
{
	if (why != NULL)
		fprintf(stderr, "%s: %s\n", v->path, why);
	advfs5_vol_close(v);
	return ADVFS_E_IO;
}

int
advfs5_vol_reread(advfs5_dev_t *v)
{
	v->h = NULL;
	if (!advfs5_hdrs_read(v->fd, advfs_io_posix_size(v->fd), &v->hdrs))
		return ADVFS_E_CORRUPT;
	v->h = &v->hdrs.copy[v->hdrs.best].h;
	v->vd = ADVFS_R16(v->h->vd_index);
	v->blk_size = ADVFS_R32(v->h->blk_size);
	v->blk_bits = advfs5_hdr_blk_bits(v->h);
	v->nblk = ADVFS_R64(v->h->blk_cnt);
	v->newer = advfs5_hdrs_access(v->h, false) == ADVFS5_REFUSE;
	return ADVFS_E_OK;
}

int
advfs5_vol_open(advfs5_dev_t *v, const char *path, bool rw)
{
	/* It can be a FIFO */
	const int flags = (rw ? O_RDWR : O_RDONLY) | O_NONBLOCK | O_CLOEXEC;
	struct stat st;

	memset(v, 0, sizeof(*v));
	v->path = path;
	v->rw = rw;
	v->fd = -1;
	/* Linux refuses O_EXCL on a device that is mounted */
	if (stat(path, &st) == 0 && S_ISBLK(st.st_mode)) {
		v->fd = open(path, flags | O_EXCL);
		v->in_use = v->fd < 0 && errno == EBUSY;
		if (rw && v->in_use)
			return open_failed(v, "the device is mounted or in "
			    "use");
	}
	if (v->fd < 0)
		v->fd = open(path, flags);
	if (v->fd < 0 || fstat(v->fd, &st) != 0)
		return open_failed(v, strerror(errno));
	if (!S_ISBLK(st.st_mode) && !S_ISREG(st.st_mode))
		return open_failed(v, "not a block device or an image file");
	if (rw && !advfs_fd_lock(v->fd, path))
		return open_failed(v, NULL);
	if (rw && advfs_image_in_use(&st))
		return open_failed(v, "it is in use by a loop device");
	v->sector = advfs5_vol_sector(v->fd);
	v->in_use = v->in_use || advfs_image_in_use(&st);
	return advfs5_vol_reread(v);
}

void
advfs5_vol_close(advfs5_dev_t *v)
{
	if (v->fd >= 0)
		close(v->fd);
	v->fd = -1;
	v->h = NULL;
}

void
advfs5_vol_swap(advfs5_dev_t *a, advfs5_dev_t *b)
{
	const advfs5_dev_t t = *a;

	*a = *b;
	*b = t;
	/* That leads into the volume itself */
	a->h = a->h != NULL ? &a->hdrs.copy[a->hdrs.best].h : NULL;
	b->h = b->h != NULL ? &b->hdrs.copy[b->hdrs.best].h : NULL;
}

/* 0 or errno */
static int
read_all(int fd, uint64_t pos, void *buf, size_t len)
{
	uint8_t *p = buf;
	ssize_t n;

	while (len > 0) {
		n = pread(fd, p, len, (off_t)pos);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return n < 0 ? errno : EIO;
		p += n;
		pos += (uint64_t)n;
		len -= (size_t)n;
	}
	return 0;
}

int
advfs5_vol_pread(const advfs5_dev_t *v, uint64_t pos, void *buf, size_t len)
{
	int err = read_all(v->fd, pos, buf, len);
#if defined(__linux__) && defined(O_DIRECT)
	char path[64];
	void *mem;
	int fd;

	/* Through the page cache every error is EIO */
	if (err != EIO || pos % DIRECT_ALIGN != 0 ||
	    len % DIRECT_ALIGN != 0)
		return err;
	snprintf(path, sizeof(path), "/proc/self/fd/%d", v->fd);
	fd = open(path, O_RDONLY | O_DIRECT | O_CLOEXEC);
	if (fd < 0)
		return err;
	if (posix_memalign(&mem, DIRECT_ALIGN, len) == 0) {
		err = read_all(fd, pos, mem, len);
		/* Another try can work, but then the contents are in mem */
		if (err == 0)
			memcpy(buf, mem, len);
		free(mem);
	}
	(void)close(fd);
#endif
	return err;
}

int
advfs5_vol_read(const advfs5_dev_t *v, uint64_t blk, void *buf)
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
advfs5_vol_write(const advfs5_dev_t *v, uint64_t pos, const void *buf,
    size_t len)
{
	advfs_io_ops_t io;
	int fd = v->fd;

	if (v->sink != NULL)
		return v->sink->write(v->sink->ctx, pos, buf, len);
	advfs_io_posix_init(&io, &fd);
	return io.write(io.ctx, pos, buf, len) == 0 ? ADVFS_E_OK : ADVFS_E_IO;
}

int
advfs5_vol_flush(const advfs5_dev_t *v)
{
	advfs_io_ops_t io;
	int fd = v->fd;

	if (v->sink != NULL)
		return v->sink->flush(v->sink->ctx);
	advfs_io_posix_init(&io, &fd);
	return io.flush(io.ctx) == 0 ? ADVFS_E_OK : ADVFS_E_IO;
}

int
advfs5_vol_meta(const advfs5_dev_t *v, uint64_t blk,
    const struct advfs5_blk_owner *owner, void *buf,
    enum advfs5_blk_state *state)
{
	int rc = advfs5_vol_read(v, blk, buf);

	if (rc == ADVFS_E_OK)
		*state = advfs5_blk_check(buf, v->blk_size, v->h->meta_uuid,
		    advfs5_addr(v->vd, blk), owner);
	return rc;
}

/* Write the header h to byte pos, and flush */
static int
put_hdr(const advfs5_dev_t *v, const advfs5_hdr_t *h, uint64_t pos)
{
	uint8_t buf[4096] = { 0 };
	advfs5_hdr_t t = *h;
	int rc;

	t.pos = ADVFS_W64(pos);
	advfs5_hdr_seal(&t);
	memcpy(buf, &t, sizeof(t));
	rc = advfs5_vol_write(v, pos, buf, sizeof(buf));
	return rc == ADVFS_E_OK ? advfs5_vol_flush(v) : rc;
}

const char *
advfs5_vol_no_restore(const advfs5_dev_t *v)
{
	const advfs5_copy_t *c;
	int i;

	for (i = 0; i < ADVFS5_COPIES; i++) {
		c = &v->hdrs.copy[i];
		/* A good header can be there, and it can be newer */
		if (c->pos != 0 && c->err != 0)
			return "not all places of the header could be read";
		if (c->pos != 0 && c->state == ADVFS5_HDR_UNFINISHED)
			return "an upgrade to version 5 has not finished";
	}
	if (v->hdrs.conflict && !advfs5_hdrs_clear(&v->hdrs))
		return v->hdrs.lost ? "the copies contradict each other, and "
		    "nothing tells which one is right" :
		    "the places contradict each other, and nothing tells "
		    "which one is right.  A read-only mount still works, to "
		    "copy the files";
	if (v->hdrs.unsure)
		return "the metadata that the copy leads to is damaged";
	if (v->hdrs.cut)
		return "the volume is larger than its device";
	if (v->sector > ADVFS_R32(v->h->align_size))
		return "the drive has larger sectors than the volume was made "
		    "for";
	if (advfs5_hdrs_access(v->h, true) != ADVFS5_READ_WRITE)
		return "the volume has features that are not known here";
	return NULL;
}

bool
advfs5_vol_lost(const advfs5_dev_t *v)
{
	return v->h != NULL && (v->hdrs.lost || v->hdrs.conflict) &&
	    advfs5_vol_no_restore(v) == NULL;
}

int
advfs5_vol_restore(advfs5_dev_t *v)
{
	int rc;

	if (!advfs5_vol_lost(v))
		return ADVFS_E_CORRUPT;
	if (v->hdrs.lost) {
		rc = put_hdr(v, v->h, ADVFS5_HDR_POS);
		if (rc == ADVFS_E_OK)
			rc = advfs5_vol_reread(v);
	} else {
		rc = advfs5_vol_copies(v);
		if (rc == ADVFS_E_OK)
			rc = advfs5_vol_reread(v);
	}
	/* The drive did not keep it */
	return rc == ADVFS_E_OK && (v->hdrs.lost || v->hdrs.conflict) ?
	    ADVFS_E_IO : rc;
}

int
advfs5_vol_copies(const advfs5_dev_t *v)
{
	/* One after the other, and none that is good already.  The header is the
	 * last one: until then a copy can be newer than it. */
	static const int order[ADVFS5_COPIES] = {
		ADVFS5_COPY_FAR, ADVFS5_COPY_NEAR, ADVFS5_COPY_MAIN
	};
	uint64_t pos;
	uint32_t i;
	int rc;

	if (v->h == NULL || v->hdrs.lost || v->hdrs.cut ||
	    (v->hdrs.conflict && !advfs5_hdrs_clear(&v->hdrs)))
		return ADVFS_E_CORRUPT;
	/* One that was read as good can be only in the cache of the drive */
	rc = advfs5_vol_flush(v);
	if (rc != ADVFS_E_OK)
		return rc;
	for (i = 0; i < ADVFS5_COPIES; i++) {
		pos = order[i] == ADVFS5_COPY_FAR ? ADVFS_R64(v->h->far_pos) :
		    order[i] == ADVFS5_COPY_NEAR ? ADVFS5_HDR_NEAR_POS :
		    ADVFS5_HDR_POS;
		/* There can be no place for the far one */
		if (pos == 0 || advfs5_hdrs_equal(&v->hdrs, order[i]))
			continue;
		rc = put_hdr(v, v->h, pos);
		if (rc != ADVFS_E_OK)
			return rc;
	}
	return ADVFS_E_OK;
}
