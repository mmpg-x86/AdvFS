/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade_restore.c -- the header of an upgrade that was not finished
 *
 * The upgrade clears the first page of the metadata of version 4 only after its
 * header is on the disk, and the way back writes that page before it takes the
 * header away.  So a page of zeros and a marked copy of the header together say
 * that the volume had version 5.
 */
#include <inttypes.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs5_check.h"
#include "advfs5_hdr.h"
#include "advfs_io_posix.h"
#include "advfs_upgrade.h"
#include "advfs_upgrade_end.h"
#include "advfs_upgrade_restore.h"
#include "advfs_upgrade_undo.h"

#define SECTOR		512U
#define FIRST_POS	((uint64_t)ADVFS_UPGRADE_FIRST * ADVFS_PGSZ)

struct restore {
	const char	*path;
	FILE		*out;
	advfs5_dev_t	 v;		/* as it is on the disk */
	advfs5_hdr_t	 h;		/* the header that is written */
	advfs_upgrade_disk_t disk;
	bool		 blind;		/* the header cannot be read */
};

static int
no(const struct restore *r, const char *why)
{
	fprintf(r->out, "The header cannot be written again: %s\n", why);
	return ADVFS_E_CORRUPT;
}

/* The header is damaged, and not one of version 4 */
static int
is_lost(struct restore *r)
{
	const advfs5_copy_t *c = &r->v.hdrs.copy[ADVFS5_COPY_MAIN];

	r->blind = r->blind || c->err != 0;
	if (!r->blind && c->state != ADVFS5_HDR_NONE &&
	    c->state != ADVFS5_HDR_CRC)
		return no(r, "it is not damaged, so \"fsck_advfs -p\" can "
		    "finish the upgrade");
	if (!r->blind && advfs5_hdrs_kind(r->v.fd, r->v.hdrs.size) ==
	    ADVFS5_KIND_NO)
		return no(r, "the volume has version 4");
	return ADVFS_E_OK;
}

/* Whether the disk has a copy of the header at pos, as the upgrade writes it */
static int
same_copy(struct restore *r, uint64_t pos, bool mark, bool *same)
{
	uint8_t buf[ADVFS_UPGRADE_BLK];
	int rc = advfs_upgrade_disk_read(&r->disk, pos, sizeof(buf));

	advfs_upgrade_copy(&r->h, pos, mark, buf);
	*same = rc == ADVFS_E_OK &&
	    memcmp(r->disk.mem, buf, sizeof(buf)) == 0;
	return rc;
}

/* Make the header from the copy near it */
static int
take_copy(struct restore *r)
{
	uint8_t buf[ADVFS_UPGRADE_BLK];
	bool same;
	int rc;

	rc = advfs_upgrade_disk_read(&r->disk, ADVFS5_HDR_NEAR_POS,
	    ADVFS_UPGRADE_BLK);
	if (rc != ADVFS_E_OK)
		return rc;
	memcpy(&r->h, r->disk.mem, sizeof(r->h));
	if (advfs5_hdr_check(&r->h, ADVFS5_HDR_NEAR_POS) !=
	    ADVFS5_HDR_UNFINISHED)
		return no(r, "the copy near it is not one of an upgrade that "
		    "was not finished");
	r->h.flags = ADVFS_W32(ADVFS_R32(r->h.flags) & ~ADVFS5_HDR_UPGRADING);
	advfs_upgrade_copy(&r->h, ADVFS5_HDR_POS, false, buf);
	memcpy(&r->h, buf, sizeof(r->h));
	if (advfs5_hdr_check(&r->h, ADVFS5_HDR_POS) != ADVFS5_HDR_OK ||
	    advfs5_hdrs_access(&r->h, true) != ADVFS5_READ_WRITE ||
	    ADVFS_R32(r->h.blk_size) != ADVFS_UPGRADE_BLK ||
	    ADVFS_R16(r->h.vd_index) != 1U || ADVFS_R64(r->h.log_blk_cnt) < 2U)
		return no(r, "the copy near it has something that an upgrade "
		    "does not write");
	if (ADVFS_R64(r->h.blk_cnt) > r->v.hdrs.size / ADVFS_UPGRADE_BLK)
		return no(r, "the volume is larger than its device");
	rc = same_copy(r, ADVFS5_HDR_NEAR_POS, true, &same);
	if (rc == ADVFS_E_OK && !same)
		return no(r, "the copy near it is not as an upgrade writes "
		    "it");
	return rc;
}

/* The far one is without the mark if the upgrade came so far */
static int
same_far(struct restore *r)
{
	const uint64_t far = ADVFS_R64(r->h.far_pos);
	bool same = far == 0;
	int rc = ADVFS_E_OK;

	if (!same)
		rc = same_copy(r, far, true, &same);
	if (rc == ADVFS_E_OK && !same)
		rc = same_copy(r, far, false, &same);
	return rc == ADVFS_E_OK && !same ? no(r, "its two copies are not "
	    "equal") : rc;
}

/* What the upgrade has done to version 4, and what it does last */
static int
is_cleared(struct restore *r)
{
	static const uint8_t zero[ADVFS_PGSZ];
	uint32_t id;
	int rc;

	rc = advfs_upgrade_disk_read(&r->disk, FIRST_POS, ADVFS_PGSZ);
	if (rc == ADVFS_E_OK && memcmp(r->disk.mem, zero, sizeof(zero)) != 0)
		return no(r, "the first page of the metadata of version 4 is "
		    "still there, so the volume may never have had version 5");
	if (rc != ADVFS_E_OK || r->blind)
		return rc;
	rc = advfs_upgrade_disk_read(&r->disk, ADVFS5_HDR_POS,
	    ADVFS_UPGRADE_BLK);
	if (rc != ADVFS_E_OK)
		return rc;
	memcpy(&id, r->disk.mem + MSFS_MAGIC_OFFSET, sizeof(id));
	return ADVFS_R32(id) == MSFS_MAGIC ? rc : no(r, "the identifier of "
	    "version 4 behind it is not there");
}

static int
cmp_log(void *ctx, uint64_t blk, const void *data)
{
	struct restore *r = ctx;
	const int rc = advfs_upgrade_disk_read(&r->disk,
	    blk * ADVFS_UPGRADE_BLK, ADVFS_UPGRADE_BLK);

	return rc == ADVFS_E_OK && memcmp(r->disk.mem, data,
	    ADVFS_UPGRADE_BLK) != 0 ? ADVFS_E_CORRUPT : rc;
}

/* The volume with this header: nothing has written to it, and it has no errors */
static int
is_whole(struct restore *r)
{
	const advfs5_dev_t v = {
		.path = r->path, .fd = r->v.fd, .h = &r->h, .vd = 1,
		.blk_size = ADVFS_UPGRADE_BLK, .blk_bits = 12,
		.nblk = ADVFS_R64(r->h.blk_cnt),
	};
	advfs5_check_res_t res;
	int rc = advfs_upgrade_log(&r->h, cmp_log, r);

	if (rc == ADVFS_E_CORRUPT)
		return no(r, "the log is not the empty one that an upgrade "
		    "writes");
	if (rc == ADVFS_E_OK)
		rc = advfs5_check(&v, 1, r->out, &res);
	if (rc == ADVFS_E_CORRUPT ||
	    (rc == ADVFS_E_OK && !advfs5_check_nothing(&res)))
		return no(r, "the volume has errors with it");
	return rc;
}

static int
put_header(struct restore *r)
{
	const uint32_t id = ADVFS_W32(MSFS_MAGIC);
	uint8_t buf[ADVFS_UPGRADE_BLK];
	int rc;

	/* Only a write of 4 KiB makes a sector good that cannot be read.  What
	 * is behind the header was zero but for the identifier. */
	memset(buf, 0, sizeof(buf));
	memcpy(buf, &r->h, sizeof(r->h));
	memcpy(buf + MSFS_MAGIC_OFFSET, &id, sizeof(id));
	rc = advfs5_vol_write(&r->v, ADVFS5_HDR_POS, buf, r->blind ?
	    sizeof(buf) : SECTOR);
	if (rc == ADVFS_E_OK)
		rc = advfs5_vol_flush(&r->v);
	return rc;
}

static int
restore(struct restore *r, const struct advfs_restore_how *how,
    enum advfs_restore_state *state)
{
	int rc;

	rc = advfs5_vol_open(&r->v, r->path, how->write);
	/* Without a good header it is open, too */
	if (r->v.fd < 0)
		return rc;
	r->v.sink = how->sink;
	rc = is_lost(r);
	if (rc == ADVFS_E_OK)
		rc = advfs_upgrade_disk_open(&r->disk, r->v.fd);
	if (rc == ADVFS_E_OK)
		rc = take_copy(r);
	if (rc == ADVFS_E_OK)
		rc = same_far(r);
	if (rc == ADVFS_E_OK)
		rc = is_cleared(r);
	if (rc == ADVFS_E_OK)
		rc = is_whole(r);
	if (rc != ADVFS_E_OK || !how->write)
		return rc;

	*state = ADVFS_RESTORE_UNSURE;
	rc = put_header(r);
	if (rc == ADVFS_E_OK)
		rc = advfs5_vol_reread(&r->v);
	if (rc != ADVFS_E_OK)
		return rc;
	*state = ADVFS_RESTORE_NEW;
	rc = advfs_upgrade_end(&r->v, 1, 0);
	if (rc == ADVFS_E_OK)
		*state = ADVFS_RESTORE_DONE;
	return rc;
}

int
advfs_upgrade_restore(const char *path, const struct advfs_restore_how *how,
    FILE *out, enum advfs_restore_state *state)
{
	struct restore r = { .path = path, .out = out, .blind = how->blind };
	int rc;

	*state = ADVFS_RESTORE_NOTHING;
	r.v.fd = -1;
	rc = restore(&r, how, state);
	if (r.disk.mem != NULL)
		advfs_upgrade_disk_close(&r.disk);
	advfs5_vol_close(&r.v);
	return rc;
}

int
advfs_upgrade_forget(int fd, const char *path, bool *any)
{
	static const uint8_t zero[ADVFS_UPGRADE_BLK];
	const advfs5_dev_t v = { .path = path, .fd = fd, .rw = true };
	advfs5_hdr_t h;
	int rc;

	*any = false;
	if (advfs5_vol_pread(&v, ADVFS5_HDR_NEAR_POS, &h, sizeof(h)) != 0)
		return ADVFS_E_IO;
	if (advfs5_hdr_check(&h, ADVFS5_HDR_NEAR_POS) != ADVFS5_HDR_UNFINISHED)
		return ADVFS_E_OK;
	*any = true;
	rc = advfs5_vol_write(&v, ADVFS5_HDR_NEAR_POS, zero, sizeof(zero));
	return rc == ADVFS_E_OK ? advfs5_vol_flush(&v) : rc;
}
