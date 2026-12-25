/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_metadump.c -- copy the metadata of a filesystem of version 5 without
 * the contents of files
 *
 * The check reads all blocks of metadata, and says which ones that were.
 */
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs5_check.h"
#include "advfs5_crc.h"
#include "advfs5_folder.h"
#include "advfs5_fs.h"
#include "advfs5_metadump.h"
#include "advfs_io_posix.h"
#include "advfs_scramble.h"

#define HDR_LEN		4096U		/* that is written for a header */

struct md5 {
	advfs5_view_t	 fs;
	advfs5_seen_t	 seen;
	FILE		*log;
	bool		 scramble;
	uint8_t		 key[16];
	uint8_t		*buf;		/* one block */
	uint64_t	 nleft;		/* blocks and cells that were left
					 * out */
	bool		 bad;
};

static bool
is_set(const uint8_t *bits, uint64_t n)
{
	return bits[n / 8U] >> n % 8U & 1U;
}

/* ------------------------------------------------------------------ */
/* Other names, and no contents                                       */
/* ------------------------------------------------------------------ */

/* A name in a field of len bytes, which ends at the first zero */
static void
field(const struct md5 *md, uint8_t *name, size_t len)
{
	size_t n = 0;

	while (n < len && name[n] != '\0')
		n++;
	advfs_scramble(md->key, name, n);
	memset(name + n, 0, len - n);
}

static uint32_t
crc_of_zeros(uint32_t len)
{
	static const uint8_t zero[ADVFS5_ATTR_MAX_VALUE];

	return advfs5_crc32c(zero, len < sizeof(zero) ? len : sizeof(zero));
}

/* The first record of an attribute.  A list of blocks stays. */
static void
attribute(const struct md5 *md, uint8_t *p, uint32_t len)
{
	advfs5_attr_t *a = (void *)p;
	const uint32_t name = ((uint32_t)a->name_len + 7U) & ~7U;

	/* The check of the cell has seen that the name is inside */
	p += sizeof(*a);
	len -= (uint32_t)sizeof(*a);
	advfs_scramble(md->key, p, a->name_len);
	memset(p + a->name_len, 0, name - a->name_len);
	if (!(ADVFS_R16(a->flags) & ADVFS5_ATTR_BLKS))
		memset(p + name, 0, len - name);
	a->crc32c = ADVFS_W32(crc_of_zeros(ADVFS_R32(a->value_len)));
}

/* more: a list of blocks goes on here.  False if something in the cell is not
 * known, as that can be a name. */
static bool
cell(const struct md5 *md, advfs5_cell_t *c, bool more)
{
	const advfs5_cellrec_t *r = NULL;
	uint32_t len, end = 0;
	uint8_t *p;

	while (c->kind != ADVFS5_CELL_FREE &&
	    (r = advfs5_cellrec_next(c, r)) != NULL) {
		if (!advfs5_cellrec_known(r))
			return false;
		p = c->recs + ((const uint8_t *)(r + 1) - c->recs);
		len = ADVFS_R16(r->len) - (uint32_t)sizeof(*r);
		end = (uint32_t)(p - c->recs) + len;
		memset(p + len, 0, ((end + 7U) & ~7U) - end);
		end = (end + 7U) & ~7U;
		switch (ADVFS_R16(r->type)) {
		case ADVFS5_CR_DATA:
			/* It can be the target of a link */
			memset(p + sizeof(advfs5_part_t), 'x', len -
			    sizeof(advfs5_part_t));
			break;
		case ADVFS5_CR_ATTR:
			attribute(md, p, len);
			break;
		case ADVFS5_CR_ATTR_MORE:
			if (!more)
				memset(p + sizeof(advfs5_part_t), 0, len -
				    sizeof(advfs5_part_t));
			break;
		case ADVFS5_CR_FILESET:
			field(md, ((advfs5_fileset_t *)(void *)p)->name,
			    sizeof(((advfs5_fileset_t *)NULL)->name));
			break;
		case ADVFS5_CR_FS:
			field(md, ((advfs5_fs_t *)(void *)p)->name,
			    sizeof(((advfs5_fs_t *)NULL)->name));
			break;
		default:
			break;		/* only numbers */
		}
	}
	/* What was there before */
	memset(c->recs + end, 0, sizeof(c->recs) - end);
	return true;
}

static void
cells(struct md5 *md)
{
	const uint32_t size = md->fs.blk_size, per = advfs5_cells_per_blk(size);
	const advfs5_blk_t *b = (const void *)md->buf;
	advfs5_cell_t *c = (void *)(md->buf + sizeof(*b));
	const uint32_t vd = (uint32_t)(ADVFS_R64(b->file) / 256U);
	const uint64_t pos = ADVFS_R64(b->pos);
	uint32_t i, type;
	bool more;

	for (i = 0; i < per; i++) {
		more = vd <= ADVFS5_MAX_VD &&
		    pos < md->seen.nmore[vd] / per &&
		    is_set(md->seen.more[vd], pos * per + i);
		if (advfs5_cell_check(&c[i], size, NULL, &type) ==
		    ADVFS5_CELL_OK && cell(md, &c[i], more))
			continue;
		memset(&c[i], 0, sizeof(c[i]));
		md->nleft++;
	}
	/* Behind the last one */
	memset(&c[per], 0, size - sizeof(*b) - per * sizeof(*c));
}

static bool
folder(const struct md5 *md)
{
	const uint32_t size = md->fs.blk_size;
	const enum advfs5_folder_state state = advfs5_folder_check(md->buf,
	    size, &(uint32_t){ 0 });
	const advfs5_dirent_t *e = NULL;
	uint8_t *p;

	if (state != ADVFS5_FOLDER_OK && state != ADVFS5_FOLDER_LARGEST)
		return false;
	while ((e = advfs5_dirent_next(md->buf, size, e)) != NULL) {
		p = md->buf + ((const uint8_t *)(e + 1) - md->buf);
		advfs_scramble(md->key, p, e->name_len);
		memset(p + e->name_len, 0, ADVFS_R16(e->len) - sizeof(*e) -
		    e->name_len);
	}
	return true;
}

/* The block in md->buf.  False if it has to be left out. */
static bool
scramble_blk(struct md5 *md, uint32_t vd, uint64_t blk)
{
	const uint32_t size = md->fs.blk_size;
	const advfs5_blk_t *b = (const void *)md->buf;
	bool ok = true;

	if (advfs5_blk_check(md->buf, size, md->fs.vol[vd]->h->meta_uuid,
	    advfs5_addr(vd, blk), NULL) != ADVFS5_BLK_OK)
		return false;
	switch (ADVFS_R32(b->magic)) {
	case ADVFS5_BLK_CELLS:
		cells(md);
		break;
	case ADVFS5_BLK_FOLDER:
		ok = folder(md);
		break;
	case ADVFS5_BLK_MAP:
	case ADVFS5_BLK_FILES:
	case ADVFS5_BLK_TREE:
	case ADVFS5_BLK_BITMAP:
	case ADVFS5_BLK_SUMMARY:
	case ADVFS5_BLK_WORK:
	case ADVFS5_BLK_QUOTA:
		break;			/* only numbers */
	default:
		ok = false;
	}
	/* The log starts again, so no block may name a segment of the old */
	if (ok)
		advfs5_blk_seal(md->buf, size, 0);
	return ok;
}

/* ------------------------------------------------------------------ */
/* Images                                                             */
/* ------------------------------------------------------------------ */

/* False if it could not be written, with errno */
static bool
put(int fd, uint64_t pos, const void *p, size_t len)
{
	const uint8_t *data = p;
	size_t i;
	ssize_t n;

	for (i = 0; i < len && data[i] == 0; i++)
		;
	if (i == len)
		return true;		/* a hole */
	for (i = 0; i < len; i += (size_t)n) {
		n = pwrite(fd, data + i, len - i, (off_t)(pos + i));
		if (n < 0 && errno == EINTR)
			n = 0;
		else if (n <= 0)
			return false;
	}
	return true;
}

/* A part that is no block of metadata, as it is */
static bool
copy(struct md5 *md, const advfs5_dev_t *v, int fd, uint64_t pos, size_t len)
{
	uint8_t page[HDR_LEN];
	const int err = advfs5_vol_pread(v, pos, page, len);

	if (err == 0)
		return put(fd, pos, page, len);
	fprintf(md->log, "Volume %u, byte %" PRIu64 " cannot be read.\n",
	    v->vd, pos);
	md->bad = true;
	return true;
}

static bool
put_headers(struct md5 *md, const advfs5_dev_t *v, int fd)
{
	const uint64_t pos[] = { ADVFS5_HDR_POS, ADVFS5_HDR_NEAR_POS,
	    ADVFS_R64(v->h->far_pos) };
	/* What follows the header can be anything */
	const size_t len = md->scramble ? sizeof(advfs5_hdr_t) : HDR_LEN;
	uint32_t i;

	for (i = 0; i < 3U; i++) {
		if (pos[i] == 0 || pos[i] > v->hdrs.size - HDR_LEN ||
		    (md->scramble && v->hdrs.copy[i].state != ADVFS5_HDR_OK))
			continue;
		if (!copy(md, v, fd, pos[i], len))
			return false;
	}
	return true;
}

static bool
put_log(struct md5 *md, const advfs5_dev_t *v, int fd)
{
	const uint64_t pos = ADVFS_R64(v->h->log_blk) << v->blk_bits;
	const uint64_t len = ADVFS_R64(v->h->log_blk_cnt) << v->blk_bits;
	uint64_t i;

	for (i = 0; v->vd == 1 && !md->scramble && i < len; i += HDR_LEN) {
		if (!copy(md, v, fd, pos + i, HDR_LEN))
			return false;
	}
	return true;
}

/* Block blk of the volume.  False only if it could not be written. */
static bool
put_blk(struct md5 *md, const advfs5_dev_t *v, int fd, uint64_t blk,
    uint64_t *n)
{
	const bool meta = is_set(md->seen.meta[v->vd], blk);
	const int rc = md->scramble ? advfs5_fs_raw(&md->fs, v->vd, blk,
	    md->buf) : advfs5_vol_read(v, blk, md->buf);

	if (rc != ADVFS_E_OK) {
		fprintf(md->log, "Volume %u, block %" PRIu64 " cannot be "
		    "read.\n", v->vd, blk);
		md->bad = true;
		return true;
	}
	if (md->scramble && (!meta || !scramble_blk(md, v->vd, blk))) {
		md->nleft += meta;
		return true;
	}
	(*n)++;
	return put(fd, blk << v->blk_bits, md->buf, v->blk_size);
}

static int
put_vol(struct md5 *md, const advfs5_dev_t *v, const char *out)
{
	const int fd = open(out, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	uint64_t blk, n = 0;
	bool ok;

	if (fd < 0) {
		fprintf(stderr, "%s: %s\n", out, strerror(errno));
		return ADVFS_E_IO;
	}
	ok = ftruncate(fd, (off_t)v->hdrs.size) == 0 &&
	    put_headers(md, v, fd) && put_log(md, v, fd);
	for (blk = 0; ok && blk < v->nblk; blk++) {
		if (blk % 8U == 0 && md->seen.meta[v->vd][blk / 8U] == 0 &&
		    md->seen.value[v->vd][blk / 8U] == 0)
			blk += 7U;
		else if (is_set(md->seen.meta[v->vd], blk) ||
		    is_set(md->seen.value[v->vd], blk))
			ok = put_blk(md, v, fd, blk, &n);
	}
	ok = ok && fsync(fd) == 0;
	if (!ok)
		fprintf(stderr, "%s: %s\n", out, strerror(errno));
	if (close(fd) != 0 && ok) {
		fprintf(stderr, "%s: %s\n", out, strerror(errno));
		ok = false;
	}
	if (!ok) {
		(void)unlink(out);
		return ADVFS_E_IO;
	}
	fprintf(md->log, "%s: volume %u, %" PRIu64 " of %" PRIu64 " blocks\n",
	    out, v->vd, n, v->nblk);
	return ADVFS_E_OK;
}

/* An empty log for the image of volume 1 */
static int
new_log(const char *out)
{
	advfs5_dev_t v;
	int rc = advfs5_vol_open(&v, out, true);

	if (rc != ADVFS_E_OK && rc != ADVFS_E_CORRUPT)
		return rc;
	if (rc == ADVFS_E_OK)
		rc = advfs5_jrnl_format(&v);
	advfs5_vol_close(&v);
	if (rc != ADVFS_E_OK)
		fprintf(stderr, "%s: the new log cannot be written\n", out);
	return rc == ADVFS_E_OK ? rc : ADVFS_E_IO;
}

/* ------------------------------------------------------------------ */

/* A block that the log has.  The check of the images looks at it, too. */
static void
see_logged(uint32_t vd, uint64_t blk, void *arg)
{
	struct md5 *md = arg;
	enum advfs5_blk_state state;

	if (md->fs.vol[vd] == NULL)
		return;
	if (advfs5_vol_meta(md->fs.vol[vd], blk, NULL, md->buf, &state) ==
	    ADVFS_E_OK && state == ADVFS5_BLK_OK)
		md->seen.meta[vd][blk / 8U] |= (uint8_t)(1U << blk % 8U);
}

/* Which blocks they are */
static int
find_blocks(struct md5 *md, const advfs5_dev_t *vol, uint32_t nvol)
{
	FILE *null = fopen("/dev/null", "w");
	advfs5_check_res_t res;
	int rc;

	if (null == NULL) {
		fprintf(stderr, "/dev/null: %s\n", strerror(errno));
		return ADVFS_E_IO;
	}
	rc = advfs5_check_seen(vol, nvol, null, &res, &md->seen);
	fclose(null);
	if (rc == ADVFS_E_NOENT) {
		fprintf(stderr, "The log is on volume 1, which is not "
		    "given.\n");
		return rc;
	}
	if (rc != ADVFS_E_OK && rc != ADVFS_E_IO) {
		fprintf(stderr, rc == ADVFS_E_NOMEM ? "not enough memory\n" :
		    "These volumes are not of one filesystem.\n");
		return rc;
	}
	if (rc == ADVFS_E_IO)
		fprintf(md->log, "Not everything could be read.\n");
	if (res.missing)
		fprintf(md->log, "A volume of the filesystem is missing.\n");
	if (res.nerr > 0)
		fprintf(md->log, "The filesystem has errors, which can hide "
		    "blocks of metadata.\n");
	md->bad = rc == ADVFS_E_IO || res.missing || res.nerr > 0;
	return ADVFS_E_OK;
}

static int
dump(struct md5 *md, const advfs5_dev_t *vol, uint32_t nvol, char *const out[])
{
	const advfs5_jrnl_t *j = &md->fs.jrnl;
	uint32_t i, done;
	int rc = ADVFS_E_OK;

	if (!md->scramble)
		advfs5_jrnl_each(j, see_logged, md);
	else if (j->state != ADVFS5_LOG_OK || j->replay != ADVFS5_LOG_OK) {
		fprintf(md->log, "The log cannot be used, and it is left "
		    "out.\n");
		md->bad = true;
	}
	for (done = 0; done < nvol && rc == ADVFS_E_OK; done++)
		rc = put_vol(md, &vol[done], out[done]);
	/* The last one has removed its own */
	if (rc != ADVFS_E_OK)
		done--;
	for (i = 0; i < nvol && rc == ADVFS_E_OK && md->scramble; i++) {
		if (vol[i].vd == 1)
			rc = new_log(out[i]);
	}
	for (i = 0; rc != ADVFS_E_OK && i < done; i++)
		(void)unlink(out[i]);
	if (md->nleft > 0)
		fprintf(md->log, "%" PRIu64 " blocks or cells do not look like "
		    "metadata, and are left out.\n", md->nleft);
	return rc != ADVFS_E_OK ? rc : md->bad || md->nleft > 0 ?
	    ADVFS_E_CORRUPT : ADVFS_E_OK;
}

int
advfs5_metadump(const advfs5_dev_t *vol, uint32_t nvol, char *const out[],
    bool scramble, FILE *log)
{
	struct md5 *md = calloc(1, sizeof(*md));
	int rc = ADVFS_E_NOMEM;

	if (md == NULL) {
		fprintf(stderr, "not enough memory\n");
		return rc;
	}
	md->log = log;
	md->scramble = scramble;
	md->buf = malloc(vol[0].blk_size);
	if (md->buf == NULL)
		fprintf(stderr, "not enough memory\n");
	else
		rc = scramble ? advfs_scramble_key(md->key) : ADVFS_E_OK;
	if (rc == ADVFS_E_OK)
		rc = find_blocks(md, vol, nvol);
	if (rc == ADVFS_E_OK) {
		rc = advfs5_fs_open(&md->fs, vol, nvol);
		if (rc != ADVFS_E_OK)
			fprintf(stderr, "not enough memory\n");
		if (rc == ADVFS_E_OK) {
			rc = dump(md, vol, nvol, out);
			advfs5_fs_close(&md->fs);
		}
	}
	advfs5_seen_free(&md->seen);
	free(md->buf);
	free(md);
	return rc;
}
