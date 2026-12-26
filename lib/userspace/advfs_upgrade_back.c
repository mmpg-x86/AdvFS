/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade_back.c -- take back an upgrade to version 5
 *
 * All of the old metadata is still there, in blocks that version 5 has as free,
 * and the undo file has the two pages that are not.  Any write to the volume
 * can have changed that.  So each page is compared with its checksum first.
 */
#include <sys/ioctl.h>
#include <sys/stat.h>
#ifdef __linux__
#include <linux/fs.h>
#endif

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods5_log.h"
#include "advfs/ods_endian.h"
#include "advfs/ods_validate.h"
#include "advfs5_hdr.h"
#include "advfs_check.h"
#include "advfs_dom.h"
#include "advfs_io_posix.h"
#include "advfs_upgrade.h"
#include "advfs_upgrade_back.h"
#include "advfs_upgrade_undo.h"

#define SECTOR		512U
#define FIRST_POS	((uint64_t)ADVFS_UPGRADE_FIRST * ADVFS_PGSZ)
/* Only a write of all of it makes a sector good that cannot be read, and the
 * page cache has pages of 4 KiB */
#define BLIND_LEN	(ADVFS_PGSZ / 2U)
#define COPY_BLKS	(ADVFS5_HDR_UNIT / ADVFS_UPGRADE_BLK)

/* What the sector of the header is */
enum sector {
	S_NEW,			/* the header that the upgrade wrote */
	S_OLD,			/* the superblock from before it */
	S_TORN,			/* neither has a right checksum */
	S_OTHER
};

struct back {
	char		*path;
	char		 again[32];	/* to open it while it is open */
	FILE		*out;
	advfs_undo_data_t undo;
	advfs5_hdr_t	 h;		/* of the upgrade */
	advfs5_dev_t	 v;		/* to write */
	advfs_upgrade_disk_t disk;
	uint8_t		 sb[ADVFS_PGSZ];	/* as it is now */
	uint32_t	 sector;	/* the logical one: a torn write damages
					 * all of it, and nothing else */
	uint32_t	 lost;		/* bytes at its start that say nothing:
					 * the header, or its whole sector */
	bool		 blind;		/* they cannot be read, or are what a
					 * torn write_back() has left */
	enum sector	 is;
};

static int
no(const struct back *b, const char *why)
{
	fprintf(b->out, "There is no way back: %s\n", why);
	return ADVFS_E_CORRUPT;
}

/* ------------------------------------------------------------------ */
/* What is there                                                      */
/* ------------------------------------------------------------------ */

static bool
good_sb(const uint8_t *sb)
{
	advfs_domain_root_t dr;

	memcpy(&dr, sb, sizeof(dr));
	return ADVFS_R32(dr.magic) == MSFS_MAGIC && ADVFS_R32(dr.crc32c) ==
	    advfs_crc32c(&dr, offsetof(advfs_domain_root_t, crc32c));
}

static uint32_t
logical_sector(int fd)
{
#ifdef BLKSSZGET
	struct stat st;
	int size;

	if (fstat(fd, &st) == 0 && S_ISBLK(st.st_mode) &&
	    ioctl(fd, BLKSSZGET, &size) == 0 && size > (int)SECTOR)
		return (uint32_t)size;
#else
	(void)fd;
#endif
	return SECTOR;
}

static int
read_sb(struct back *b)
{
	advfs5_hdr_t h;
	enum advfs5_hdr_state state;

	b->lost = SECTOR;
	if (!b->blind)
		b->blind = advfs_upgrade_disk_read(&b->disk, ADVFS5_HDR_POS,
		    ADVFS_PGSZ) != ADVFS_E_OK;
	if (b->blind) {
		/* All that write_back() then writes last, as one piece */
		b->lost = BLIND_LEN;
		if (advfs_upgrade_disk_read(&b->disk, ADVFS5_HDR_POS + b->lost,
		    ADVFS_PGSZ - b->lost) != ADVFS_E_OK)
			return ADVFS_E_IO;
		memmove(b->disk.mem + b->lost, b->disk.mem, ADVFS_PGSZ -
		    b->lost);
		memset(b->disk.mem, 0, b->lost);
	}
	memcpy(b->sb, b->disk.mem, ADVFS_PGSZ);
	/* The last write of a way back like that can be torn, too: then there
	 * is a superblock, but not the identifier behind it */
	if (!b->blind && memcmp(b->sb, b->undo.head.sb, SECTOR) == 0 &&
	    memcmp(b->sb + MSFS_MAGIC_OFFSET, b->undo.head.sb +
	    MSFS_MAGIC_OFFSET, sizeof(uint32_t)) != 0) {
		b->blind = true;
		b->lost = BLIND_LEN;
	}
	memcpy(&h, b->sb, sizeof(h));
	state = advfs5_hdr_check(&h, ADVFS5_HDR_POS);
	if (b->blind)
		b->is = S_TORN;
	else if (memcmp(b->sb, b->undo.head.hdr, SECTOR) == 0)
		b->is = S_NEW;
	else if (memcmp(b->sb, b->undo.head.sb, SECTOR) == 0)
		b->is = S_OLD;
	else
		b->is = !good_sb(b->sb) && (state == ADVFS5_HDR_NONE ||
		    state == ADVFS5_HDR_CRC) ? S_TORN : S_OTHER;
	if (b->is == S_TORN && !b->blind)
		b->lost = b->sector;
	return ADVFS_E_OK;
}

/* The log of the new volume has changed with the first writable mount */
static int
same_anchors(struct back *b)
{
	const uint64_t first = ADVFS_R64(b->h.log_blk);
	const uint64_t last = first + ADVFS_R64(b->h.log_blk_cnt) - 1U;
	int i, rc = ADVFS_E_OK;

	for (i = 0; i < 2 && rc == ADVFS_E_OK; i++) {
		rc = advfs_upgrade_disk_read(&b->disk, (i == 0 ? first : last) *
		    ADVFS_UPGRADE_BLK, ADVFS_UPGRADE_BLK);
		if (rc == ADVFS_E_OK && memcmp(b->disk.mem,
		    b->undo.head.anchor[i], ADVFS_UPGRADE_BLK) != 0)
			return no(b, "the volume was mounted to write, or "
			    "repaired, after the upgrade.  Only a backup "
			    "leads back");
	}
	return rc;
}

/*
 * The two pages that the upgrade writes to have no checksum.  They have to be
 * as it leaves them: the superblock behind the header, or behind its logical
 * sector if that is torn, as it was, but perhaps without the identifier, and
 * the first page of the metadata as it was, or cleared.  A way back that was
 * interrupted can leave a part of each.
 */
static int
same_pages(struct back *b)
{
	static const uint8_t zero[ADVFS_PGSZ];
	const uint8_t *old = b->undo.head.first;
	const uint32_t from = b->lost;
	uint8_t sb[ADVFS_PGSZ];
	bool id, ok = true, cleared;
	uint32_t i;
	int rc;

	memcpy(sb, b->undo.head.sb, sizeof(sb));
	id = memcmp(b->sb + from, sb + from, sizeof(sb) - from) == 0;
	memset(sb + MSFS_MAGIC_OFFSET, 0, sizeof(uint32_t));
	if (!id && memcmp(b->sb + from, sb + from, sizeof(sb) - from) != 0)
		return no(b, "the superblock is not as the upgrade has left "
		    "it");

	rc = advfs_upgrade_disk_read(&b->disk, FIRST_POS, ADVFS_PGSZ);
	if (rc != ADVFS_E_OK)
		return rc;
	cleared = memcmp(b->disk.mem, zero, ADVFS_PGSZ) == 0;
	for (i = 0; i < ADVFS_PGSZ && ok; i += SECTOR)
		ok = memcmp(b->disk.mem + i, zero, SECTOR) == 0 ||
		    memcmp(b->disk.mem + i, old + i, SECTOR) == 0;
	/* With a header that says nothing, version 4 could have been in use.  The
	 * way back only starts with this page when the identifier is there. */
	if (b->is == S_TORN)
		ok = cleared || (ok && id);
	return ok ? ADVFS_E_OK : no(b, "the first page of the metadata of "
	    "version 4 is not as the upgrade has left it");
}

/* The check of version 4, with the two pages of the undo file */
static int
check_old(struct back *b, bool over)
{
	const advfs_check_opt_t opt = { .out = b->out };
	char *paths[] = { b->path };
	advfs_check_res_t res;
	advfs_dom_t dom;
	int rc;

	rc = advfs_dom_open(&dom, paths, 1, over ? ADVFS_DOM_OVER : 0);
	if (rc != ADVFS_E_OK)
		return rc;
	if (over) {
		rc = advfs_dom_write(&dom, 1, ADVFS_UPGRADE_SB,
		    b->undo.head.sb);
		if (rc == ADVFS_E_OK)
			rc = advfs_dom_write(&dom, 1, ADVFS_UPGRADE_FIRST,
			    b->undo.head.first);
		if (rc == ADVFS_E_OK)
			rc = advfs_dom_identify(&dom);
		if (rc == ADVFS_E_OK)
			advfs_dom_load(&dom);
	}
	if (rc == ADVFS_E_OK) {
		advfs_check(&dom, &opt, &res);
		if (res.nomem)
			rc = ADVFS_E_NOMEM;
		else if (res.nio != 0)
			rc = ADVFS_E_IO;
		else if (res.fatal || res.missing_vol || res.nerr != 0)
			rc = ADVFS_E_CORRUPT;
	}
	advfs_dom_close(&dom);
	return rc;
}

static int
prove(struct back *b)
{
	uint32_t page = 0;
	int rc;

	rc = same_anchors(b);
	if (rc == ADVFS_E_OK)
		rc = same_pages(b);
	if (rc != ADVFS_E_OK)
		return rc;
	rc = advfs_undo_same(&b->undo, &b->disk, false, &page);
	if (rc == ADVFS_E_CORRUPT) {
		fprintf(b->out, "Page %" PRIu32 " of version 4 has changed\n",
		    page);
		return no(b, "something has written to the volume after the "
		    "upgrade");
	}
	if (rc == ADVFS_E_OK)
		rc = check_old(b, true);
	return rc == ADVFS_E_CORRUPT ? no(b, "the old metadata has errors") :
	    rc;
}

/* ------------------------------------------------------------------ */
/* Writing                                                            */
/* ------------------------------------------------------------------ */

static int
put(struct back *b, uint64_t pos, const void *buf, size_t len)
{
	int rc = advfs5_vol_write(&b->v, pos, buf, len);

	return rc == ADVFS_E_OK ? advfs5_vol_flush(&b->v) : rc;
}

/* Both copies: with the mark, or zeros */
static int
put_copies(struct back *b, bool clear)
{
	/* The near one leads to the other, so it goes last */
	const uint64_t pos[2] = {
		ADVFS_R64(b->h.far_pos), ADVFS5_HDR_NEAR_POS
	};
	uint8_t buf[ADVFS_UPGRADE_BLK];
	int i, rc = ADVFS_E_OK;

	for (i = 0; i < 2 && rc == ADVFS_E_OK; i++) {
		if (pos[i] == 0)
			continue;
		if (clear)
			memset(buf, 0, sizeof(buf));
		else
			advfs_upgrade_copy(&b->h, pos[i], true, buf);
		rc = put(b, pos[i], buf, sizeof(buf));
	}
	return rc;
}

static int
clear_log(struct back *b)
{
	static const uint8_t zero[ADVFS_UPGRADE_BLK];
	const uint64_t first = ADVFS_R64(b->h.log_blk);
	const uint64_t last = first + ADVFS_R64(b->h.log_blk_cnt) - 1U;
	int rc = put(b, first * ADVFS_UPGRADE_BLK, zero, sizeof(zero));

	return rc == ADVFS_E_OK ? put(b, last * ADVFS_UPGRADE_BLK, zero,
	    sizeof(zero)) : rc;
}

static int
write_back(struct back *b)
{
	const uint8_t *sb = b->undo.head.sb;
	const uint32_t len = b->blind ? BLIND_LEN : SECTOR;
	int rc;

	/* With the identifier, it is an upgrade that is not finished, and
	 * nothing mounts it to write.  So that comes first. */
	rc = put(b, ADVFS5_HDR_POS + len, sb + len, ADVFS_PGSZ - len);
	if (rc == ADVFS_E_OK)
		rc = put(b, FIRST_POS, b->undo.head.first, ADVFS_PGSZ);
	if (rc == ADVFS_E_OK)
		rc = put_copies(b, false);
	/* This decides */
	if (rc == ADVFS_E_OK)
		rc = put(b, ADVFS5_HDR_POS, sb, len);
	/* So that this undo file cannot be used again, later */
	if (rc == ADVFS_E_OK)
		rc = clear_log(b);
	return rc == ADVFS_E_OK ? put_copies(b, true) : rc;
}

/* ------------------------------------------------------------------ */
/* Version 4 already                                                  */
/* ------------------------------------------------------------------ */

/* Whether version 4 does not use any of these blocks */
static bool
unused(const advfs_upgrade_plan_t *plan, uint64_t blk, uint32_t cnt)
{
	bool ok = blk < plan->nblk && cnt <= plan->nblk - blk;
	uint32_t i;

	for (i = 0; i < cnt && ok; i++)
		ok = (plan->old[(blk + i) / 8U] >> (blk + i) % 8U & 1U) == 0;
	return ok;
}

/* Clear the block at byte pos if it has something of this upgrade: its UUID is
 * at byte off of it */
static int
clear_ours(struct back *b, uint64_t pos, size_t off, bool *any)
{
	static const uint8_t zero[ADVFS_UPGRADE_BLK];
	int rc = advfs_upgrade_disk_read(&b->disk, pos, ADVFS_UPGRADE_BLK);

	if (rc != ADVFS_E_OK || memcmp(b->disk.mem + off, b->h.meta_uuid,
	    sizeof(b->h.meta_uuid)) != 0)
		return rc;
	*any = true;
	return put(b, pos, zero, sizeof(zero));
}

/* The upgrade did not get to its header.  Files can have taken the blocks that
 * it has written since then.  *any: something was there, or can still be. */
static int
clear_rest(struct back *b, bool *any)
{
	const size_t hdr = offsetof(advfs5_hdr_t, meta_uuid);
	const size_t anchor = offsetof(advfs5_anchor_t, meta_uuid);
	const uint64_t first = ADVFS_R64(b->h.log_blk);
	const uint64_t last = first + ADVFS_R64(b->h.log_blk_cnt) - 1U;
	const uint64_t far = ADVFS_R64(b->h.far_pos);
	advfs_upgrade_plan_t plan;
	char *paths[] = { b->path };
	FILE *null = fopen("/dev/null", "w");
	advfs_dom_t dom;
	int rc;

	if (null == NULL)
		return ADVFS_E_IO;
	memset(&plan, 0, sizeof(plan));
	rc = advfs_dom_open(&dom, paths, 1, 0);
	if (rc == ADVFS_E_OK) {
		/* This is where it is known what version 4 uses, if it was
		 * unmounted and has no errors */
		rc = advfs_upgrade_check(&dom, false, null);
		if (rc == ADVFS_E_OK)
			rc = advfs_upgrade_plan(&dom, 0, false, &plan, null);
		advfs_dom_close(&dom);
	}
	fclose(null);
	if (rc == ADVFS_E_OK && unused(&plan, first, 1))
		rc = clear_ours(b, first * ADVFS_UPGRADE_BLK, anchor, any);
	if (rc == ADVFS_E_OK && unused(&plan, last, 1))
		rc = clear_ours(b, last * ADVFS_UPGRADE_BLK, anchor, any);
	if (rc == ADVFS_E_OK && far != 0 &&
	    unused(&plan, far / ADVFS_UPGRADE_BLK, COPY_BLKS))
		rc = clear_ours(b, far, hdr, any);
	if (rc == ADVFS_E_OK)
		rc = clear_ours(b, ADVFS5_HDR_NEAR_POS, hdr, any);
	advfs_upgrade_plan_free(&plan);
	fprintf(b->out, "The volume has version 4 already, and its files were "
	    "left as they are\n");
	if (rc == ADVFS_E_OK && *any)
		fprintf(b->out, "What the upgrade had left behind was "
		    "cleared\n");
	else if (rc != ADVFS_E_OK) {
		fprintf(b->out, "Something of the upgrade can be left in free "
		    "blocks, which does no harm\n");
		*any = true;
	}
	return rc == ADVFS_E_IO ? rc : ADVFS_E_OK;
}

/* ------------------------------------------------------------------ */

/* The numbers in a header that this program has made itself.  It is not trusted
 * more than any other. */
static bool
good_undo(struct back *b)
{
	const advfs_undo_head_t *u = &b->undo.head;
	advfs_domain_root_t dr;

	memcpy(&b->h, u->hdr, sizeof(b->h));
	memcpy(&dr, u->sb, sizeof(dr));
	return advfs5_hdr_check(&b->h, ADVFS5_HDR_POS) == ADVFS5_HDR_OK &&
	    ADVFS_R32(b->h.blk_size) == ADVFS_UPGRADE_BLK &&
	    ADVFS_R64(b->h.log_blk_cnt) > 1U &&
	    advfs_domain_root_validate(&dr) == ADVFS_E_OK;
}

static int
back(struct back *b, const struct advfs_back_how *how,
    enum advfs_back_state *state)
{
	bool any = false;
	int rc;

	rc = advfs5_vol_open(&b->v, b->path, true);
	/* Without a good header it is open, too */
	if (b->v.fd < 0)
		return rc;
#ifdef __NetBSD__
	/* A block device can only be opened once.  This is a dup() of it. */
	snprintf(b->again, sizeof(b->again), "/dev/fd/%d", b->v.fd);
	b->path = b->again;
#endif
	b->v.sink = how->sink;
	b->blind = how->blind;
	b->sector = how->sector != 0 ? how->sector : logical_sector(b->v.fd);
	if (b->sector > ADVFS_PGSZ / 2U)
		return no(b, "the drive has sectors of more than 4 KiB");
	if (advfs_io_posix_size(b->v.fd) != ADVFS_R64(b->undo.head.dev_size))
		return no(b, "the undo file is for a volume of another size");
	rc = advfs_upgrade_disk_open(&b->disk, b->v.fd);
	if (rc == ADVFS_E_OK)
		rc = read_sb(b);
	if (rc != ADVFS_E_OK)
		return rc;
	if (b->is == S_OLD) {
		rc = clear_rest(b, &any);
		/* Only if it is certain that nothing was left */
		if (rc != ADVFS_E_OK || any)
			*state = ADVFS_BACK_OLD;
		return rc;
	}
	if (b->is == S_OTHER)
		return no(b, "the undo file is not of this volume, or its "
		    "header has changed since the upgrade");
	rc = prove(b);
	if (rc != ADVFS_E_OK)
		return rc;
	*state = ADVFS_BACK_UNSURE;
	rc = write_back(b);
	if (rc == ADVFS_E_OK) {
		*state = ADVFS_BACK_UNCHECKED;
		rc = check_old(b, false);
	}
	if (rc == ADVFS_E_OK)
		*state = ADVFS_BACK_OLD;
	return rc;
}

int
advfs_upgrade_back(char *path, const struct advfs_back_how *how, FILE *out,
    enum advfs_back_state *state)
{
	struct back b = { .path = path, .out = out };
	int rc;

	*state = ADVFS_BACK_NOTHING;
	b.v.fd = -1;
	rc = advfs_undo_read(&b.undo, how->undo);
	if (rc == ADVFS_E_OK && !good_undo(&b))
		rc = ADVFS_E_CORRUPT;
	if (rc == ADVFS_E_CORRUPT)
		(void)no(&b, "this is no good undo file");
	if (rc == ADVFS_E_OK)
		rc = back(&b, how, state);
	if (b.disk.mem != NULL)
		advfs_upgrade_disk_close(&b.disk);
	advfs5_vol_close(&b.v);
	advfs_undo_free(&b.undo);
	return rc;
}
