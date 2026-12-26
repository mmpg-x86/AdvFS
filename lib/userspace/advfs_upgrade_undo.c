/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade_undo.c -- what leads back from an upgrade to version 5
 */
#define _GNU_SOURCE	/* O_DIRECT */
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs/ods5_file.h"
#include "advfs5_crc.h"
#include "advfs5_hdr.h"
#include "advfs_io_posix.h"
#include "advfs_upgrade_undo.h"

void
advfs_upgrade_copy(const advfs5_hdr_t *h, uint64_t pos, bool mark,
    uint8_t buf[ADVFS_UPGRADE_BLK])
{
	advfs5_hdr_t c = *h;

	c.pos = ADVFS_W64(pos);
	if (mark)
		c.flags = ADVFS_W32(ADVFS_R32(c.flags) | ADVFS5_HDR_UPGRADING);
	advfs5_hdr_seal(&c);
	memset(buf, 0, ADVFS_UPGRADE_BLK);
	memcpy(buf, &c, sizeof(c));
}

/* ------------------------------------------------------------------ */
/* The disk                                                           */
/* ------------------------------------------------------------------ */

int
advfs_upgrade_disk_open(advfs_upgrade_disk_t *d, int fd)
{
	void *mem;

	d->fd = fd;
	d->direct = false;
	if (posix_memalign(&mem, ADVFS_PGSZ, ADVFS_PGSZ) != 0)
		return ADVFS_E_NOMEM;
	d->mem = mem;
#if defined(__linux__) && defined(O_DIRECT)
	{
		char path[64];
		int dfd;

		snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
		dfd = open(path, O_RDONLY | O_DIRECT | O_CLOEXEC);
		if (dfd < 0)
			return ADVFS_E_OK;
		/* Some file systems only refuse the first read */
		if (pread(dfd, mem, ADVFS_PGSZ, 0) != ADVFS_PGSZ) {
			close(dfd);
			return ADVFS_E_OK;
		}
		d->fd = dfd;
		d->direct = true;
	}
#endif
	return ADVFS_E_OK;
}

void
advfs_upgrade_disk_close(advfs_upgrade_disk_t *d)
{
	if (d->direct)
		close(d->fd);
	free(d->mem);
	memset(d, 0, sizeof(*d));
}

int
advfs_upgrade_disk_read(const advfs_upgrade_disk_t *d, uint64_t pos, size_t len)
{
	size_t done = 0;
	ssize_t n;

#ifdef POSIX_FADV_DONTNEED
	if (!d->direct)
		(void)posix_fadvise(d->fd, (off_t)pos, (off_t)len,
		    POSIX_FADV_DONTNEED);
#endif
	while (done < len) {
		n = pread(d->fd, d->mem + done, len - done,
		    (off_t)(pos + done));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return ADVFS_E_IO;
		done += (size_t)n;
	}
	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* The metadata of version 4                                          */
/* ------------------------------------------------------------------ */

static int
take_page(advfs_undo_data_t *u, const advfs_upgrade_disk_t *d, uint32_t page)
{
	advfs_upgrade_page_t *more;
	int rc;

	if (page == ADVFS_UPGRADE_SB || page == ADVFS_UPGRADE_FIRST)
		return ADVFS_E_OK;
	if (u->n == u->alloc) {
		more = realloc(u->page, (2U * u->alloc + 1024U) *
		    sizeof(*more));
		if (more == NULL)
			return ADVFS_E_NOMEM;
		u->page = more;
		u->alloc = 2U * u->alloc + 1024U;
	}
	rc = advfs_upgrade_disk_read(d, (uint64_t)page * ADVFS_PGSZ,
	    ADVFS_PGSZ);
	u->page[u->n].page = page;
	if (rc == ADVFS_E_OK)
		u->page[u->n++].crc = advfs5_crc32c(d->mem, ADVFS_PGSZ);
	return rc;
}

static int
take_map(advfs_undo_data_t *u, const advfs_upgrade_disk_t *d,
    const advfs_map_t *map)
{
	const advfs_run_t *r;
	uint32_t i;
	int rc = ADVFS_E_OK;

	if (map->err != ADVFS_MAP_OK)
		return map->err == ADVFS_MAP_IO ? ADVFS_E_IO : ADVFS_E_CORRUPT;
	for (r = map->run; r < map->run + map->nrun; r++)
		for (i = 0; i < r->cnt && r->blk != ADVFS_XTNT_TERM &&
		    rc == ADVFS_E_OK; i++)
			rc = take_page(u, d, r->blk + i);
	return rc;
}

/* Folders and targets of links.  The contents of other files stay in use in
 * version 5, so they are not old metadata. */
static int
take_file(advfs_undo_data_t *u, advfs_dom_t *dom,
    const advfs_upgrade_disk_t *d, uint32_t n)
{
	advfs_file_t f;
	uint32_t type;
	int rc;

	rc = advfs_file_open(dom, n, &f);
	if (rc != ADVFS_E_OK)
		return rc == ADVFS_E_NOENT ? ADVFS_E_OK : rc;
	type = f.has_attr ? f.attr.mode >> ADVFS5_FT_SHIFT : 0;
	if (type == ADVFS5_FT_DIR || type == ADVFS5_FT_LNK)
		rc = take_map(u, d, &f.map);
	advfs_file_close(&f);
	return rc;
}

int
advfs_undo_take(advfs_undo_data_t *u, advfs_dom_t *dom,
    const advfs_upgrade_disk_t *d)
{
	const uint64_t nnum = (uint64_t)dom->td_pages * ADVFS_TD_TAGS_PG;
	uint64_t n;
	uint32_t i;
	int rc;

	memset(u, 0, sizeof(*u));
	if (dom->tru64 || dom->nvol != 1U)
		return ADVFS_E_CORRUPT;
	rc = dom->td_err;
	if (rc == ADVFS_E_OK)
		rc = advfs_upgrade_disk_read(d, (uint64_t)ADVFS_UPGRADE_SB *
		    ADVFS_PGSZ, ADVFS_PGSZ);
	if (rc == ADVFS_E_OK) {
		memcpy(u->head.sb, d->mem, ADVFS_PGSZ);
		rc = advfs_upgrade_disk_read(d, (uint64_t)ADVFS_UPGRADE_FIRST *
		    ADVFS_PGSZ, ADVFS_PGSZ);
	}
	if (rc == ADVFS_E_OK)
		memcpy(u->head.first, d->mem, ADVFS_PGSZ);
	for (i = 0; i < ADVFS_NRSV && rc == ADVFS_E_OK; i++)
		rc = take_map(u, d, &dom->vol[0].rsv[i]);
	for (n = ADVFS_TAG_ROOT; n < nnum && rc == ADVFS_E_OK; n++)
		rc = take_file(u, dom, d, (uint32_t)n);
	return rc;
}

void
advfs_undo_free(advfs_undo_data_t *u)
{
	free(u->page);
	memset(u, 0, sizeof(*u));
}

int
advfs_undo_same(const advfs_undo_data_t *u, const advfs_upgrade_disk_t *d,
    bool all, uint32_t *page)
{
	size_t i;
	int rc;

	for (i = 0; i < u->n; i++) {
		*page = u->page[i].page;
		rc = advfs_upgrade_disk_read(d, (uint64_t)*page * ADVFS_PGSZ,
		    ADVFS_PGSZ);
		if (rc != ADVFS_E_OK)
			return rc;
		if (advfs5_crc32c(d->mem, ADVFS_PGSZ) != u->page[i].crc)
			return ADVFS_E_CORRUPT;
	}
	for (i = 0; i < 2U && all; i++) {
		*page = i == 0 ? ADVFS_UPGRADE_SB : ADVFS_UPGRADE_FIRST;
		rc = advfs_upgrade_disk_read(d, (uint64_t)*page * ADVFS_PGSZ,
		    ADVFS_PGSZ);
		if (rc != ADVFS_E_OK)
			return rc;
		if (memcmp(d->mem, i == 0 ? u->head.sb : u->head.first,
		    ADVFS_PGSZ) != 0)
			return ADVFS_E_CORRUPT;
	}
	return ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */
/* The file                                                           */
/* ------------------------------------------------------------------ */

static int
failed(const char *path, const char *why)
{
	fprintf(stderr, "%s: %s\n", path, why);
	return ADVFS_E_IO;
}

static bool
write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	ssize_t n;

	while (len > 0) {
		n = write(fd, p, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			errno = n < 0 ? errno : ENOSPC;
			return false;
		}
		p += n;
		len -= (size_t)n;
	}
	return true;
}

/* ADVFS_E_CORRUPT if the file ends before that */
static int
read_all(int fd, void *buf, size_t len)
{
	uint8_t *p = buf;
	ssize_t n;

	while (len > 0) {
		n = read(fd, p, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return n < 0 ? ADVFS_E_IO : ADVFS_E_CORRUPT;
		p += n;
		len -= (size_t)n;
	}
	return ADVFS_E_OK;
}

/* The name of a new file is only durable with its folder */
static bool
sync_folder(const char *path)
{
	const char *slash = strrchr(path, '/');
	char *dir = slash == NULL ? strdup(".") : strdup(path);
	bool ok;
	int fd;

	if (dir == NULL)
		return false;
	if (slash != NULL)
		dir[slash == path ? 1 : slash - path] = '\0';
	fd = open(dir, O_RDONLY | O_CLOEXEC);
	ok = fd >= 0 && fsync(fd) == 0;
	if (fd >= 0)
		close(fd);
	free(dir);
	return ok;
}

static uint32_t
file_crc(const advfs_undo_head_t *h, const void *page, size_t len)
{
	return advfs5_crc32c_more(advfs5_crc32c_hole(h, sizeof(*h),
	    offsetof(advfs_undo_head_t, crc)), page, len);
}

int
advfs_undo_write(advfs_undo_data_t *u, const advfs_upgrade_plan_t *plan,
    int vol_fd, const char *path)
{
	const size_t len = u->n * sizeof(*u->page);
	advfs_undo_head_t *h = &u->head;
	advfs_upgrade_page_t *e;
	struct stat st, vst;
	advfs_io_ops_t io;
	size_t i;
	int fd, rc = ADVFS_E_OK;

	memcpy(h->magic, ADVFS_UNDO_MAGIC, sizeof(h->magic));
	h->version = ADVFS_W32(ADVFS_UNDO_VERSION);
	h->dev_size = ADVFS_W64(advfs_io_posix_size(vol_fd));
	h->npage = ADVFS_W64((uint64_t)u->n);
	memcpy(h->anchor, plan->anchor, sizeof(h->anchor));
	memcpy(h->hdr, &plan->h, sizeof(plan->h));
	e = malloc(len + 1U);
	if (e == NULL)
		return ADVFS_E_NOMEM;
	for (i = 0; i < u->n; i++) {
		e[i].page = ADVFS_W32(u->page[i].page);
		e[i].crc = ADVFS_W32(u->page[i].crc);
	}
	h->crc = ADVFS_W32(file_crc(h, e, len));

	/* Never over an older one: it can be the only way back */
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0) {
		free(e);
		return failed(path, errno == EEXIST ? "there is a file with "
		    "this name already, which can be the only way back from "
		    "another upgrade" : strerror(errno));
	}
	if (fstat(fd, &st) != 0 || fstat(vol_fd, &vst) != 0)
		rc = failed(path, strerror(errno));
	else if (S_ISBLK(vst.st_mode) && st.st_dev == vst.st_rdev)
		rc = failed(path, "the undo file cannot be on the volume "
		    "itself");
	else if (!write_all(fd, h, sizeof(*h)) || !write_all(fd, e, len) ||
	    fsync(fd) != 0)
		rc = failed(path, strerror(errno));
	if (rc == ADVFS_E_OK && !sync_folder(path))
		rc = failed(path, "its folder cannot be written");
	/* Also out of the cache of its disk, which can be another one than that
	 * of the volume */
	advfs_io_posix_init(&io, &fd);
	if (rc == ADVFS_E_OK && io.flush(io.ctx) != 0)
		rc = failed(path, strerror(errno));
	if (close(fd) != 0 && rc == ADVFS_E_OK)
		rc = failed(path, strerror(errno));
	/* It is new, and of no use */
	if (rc != ADVFS_E_OK)
		(void)unlink(path);
	free(e);
	return rc;
}

int
advfs_undo_read(advfs_undo_data_t *u, const char *path)
{
	advfs_undo_head_t *h = &u->head;
	struct stat st;
	uint64_t n;
	size_t i;
	int fd, rc;

	memset(u, 0, sizeof(*u));
	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return failed(path, strerror(errno));
	rc = fstat(fd, &st) != 0 ? ADVFS_E_IO : !S_ISREG(st.st_mode) ?
	    ADVFS_E_CORRUPT : read_all(fd, h, sizeof(*h));
	if (rc == ADVFS_E_IO)
		(void)failed(path, strerror(errno));
	if (rc != ADVFS_E_OK)
		goto out;
	rc = ADVFS_E_CORRUPT;
	if (memcmp(h->magic, ADVFS_UNDO_MAGIC, sizeof(h->magic)) != 0 ||
	    ADVFS_R32(h->version) != ADVFS_UNDO_VERSION)
		goto out;
	n = ADVFS_R64(h->npage);
	if (n != ((uint64_t)st.st_size - sizeof(*h)) / sizeof(*u->page) ||
	    n * sizeof(*u->page) != (uint64_t)st.st_size - sizeof(*h) ||
	    n >= SIZE_MAX / sizeof(*u->page))
		goto out;
	u->page = malloc((size_t)n * sizeof(*u->page) + 1U);
	if (u->page == NULL) {
		rc = ADVFS_E_NOMEM;
		goto out;
	}
	rc = read_all(fd, u->page, (size_t)n * sizeof(*u->page));
	if (rc == ADVFS_E_IO)
		(void)failed(path, strerror(errno));
	if (rc != ADVFS_E_OK)
		goto out;
	rc = ADVFS_E_CORRUPT;
	if (ADVFS_R32(h->crc) != file_crc(h, u->page, (size_t)n *
	    sizeof(*u->page)))
		goto out;
	for (i = 0; i < n; i++) {
		u->page[i].page = ADVFS_R32(u->page[i].page);
		u->page[i].crc = ADVFS_R32(u->page[i].crc);
	}
	u->n = u->alloc = (size_t)n;
	rc = ADVFS_E_OK;
out:
	close(fd);
	if (rc != ADVFS_E_OK)
		advfs_undo_free(u);
	return rc;
}
