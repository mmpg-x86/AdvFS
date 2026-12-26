/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_upgrade_run.c -- carry out an upgrade to version 5
 *
 * The order of the writes is what keeps the volume safe.  Until the header is
 * written, only blocks that version 4 does not use have changed.  That header
 * is one sector, which a drive writes as a whole or not at all.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_endian.h"
#include "advfs5_check.h"
#include "advfs5_crc.h"
#include "advfs5_hdr.h"
#include "advfs_io_posix.h"
#include "advfs_upgrade.h"
#include "advfs_upgrade_run.h"
#include "advfs_upgrade_undo.h"

#define SECTOR		512U

/* Bytes of the old superblock that are not 0 on a filesystem with one volume */
#define SB_USED		96U

struct run {
	advfs_dom_t	*dom;
	const struct advfs_upgrade_how *how;
	FILE		*out;
	advfs_upgrade_plan_t plan;
	advfs_undo_data_t undo;
	advfs_upgrade_disk_t disk;
	advfs5_dev_t	 raw;		/* the volume, without any care */
	advfs5_dev_t	 v;		/* as it will be, with the new header */
	uint64_t	 may_pos;	/* what can be written now beside the */
	uint64_t	 may_len;	/* blocks of the plan, in bytes */
	bool		 may_plan;	/* those can be */
	const char	*step;		/* for a message */
	bool		 saved;		/* the undo file is written */
	bool		 unsaved;	/* it cannot be written */
	bool		 copies;	/* those of the header can be there */
	bool		 held;		/* signals wait, and mask was before */
	sigset_t	 mask;
};

/* ------------------------------------------------------------------ */
/* Writing                                                            */
/* ------------------------------------------------------------------ */

static bool
bit(const uint8_t *bits, uint64_t n)
{
	return (bits[n / 8U] >> n % 8U & 1U) != 0;
}

/* All writes come through here */
static int
put(struct run *r, uint64_t pos, const void *buf, size_t len)
{
	const uint64_t end = pos + len;
	uint64_t blk;
	bool ok = pos >= r->may_pos && end <= r->may_pos + r->may_len;

	if (!ok && r->may_plan && len > 0) {
		ok = end <= r->plan.nblk * ADVFS_UPGRADE_BLK;
		for (blk = pos / ADVFS_UPGRADE_BLK; ok &&
		    blk <= (end - 1U) / ADVFS_UPGRADE_BLK; blk++)
			ok = bit(r->plan.blk, blk) && !bit(r->plan.old, blk);
	}
	if (!ok) {
		fprintf(r->out, "A write to byte %" PRIu64 " is not planned\n",
		    pos);
		return ADVFS_E_CORRUPT;
	}
	return advfs5_vol_write(&r->raw, pos, buf, len);
}

/* Only len bytes at pos, and wait until they are on the disk */
static int
put_only(struct run *r, uint64_t pos, const void *buf, size_t len)
{
	int rc;

	r->may_plan = false;
	r->may_pos = pos;
	r->may_len = len;
	rc = put(r, pos, buf, len);
	r->may_len = 0;
	return rc == ADVFS_E_OK ? advfs5_vol_flush(&r->raw) : rc;
}

static int
put_blk(void *ctx, uint64_t blk, const void *buf)
{
	return put(ctx, blk * ADVFS_UPGRADE_BLK, buf, ADVFS_UPGRADE_BLK);
}

/* The far one first: a near one leads to it */
static int
put_copies(struct run *r, bool mark)
{
	const uint64_t pos[2] = {
		ADVFS_R64(r->plan.h.far_pos), ADVFS5_HDR_NEAR_POS
	};
	uint8_t buf[ADVFS_UPGRADE_BLK];
	int i, rc = ADVFS_E_OK;

	for (i = 0; i < 2 && rc == ADVFS_E_OK; i++) {
		if (pos[i] == 0)
			continue;
		advfs_upgrade_copy(&r->plan.h, pos[i], mark, buf);
		rc = put_only(r, pos[i], buf, sizeof(buf));
	}
	for (i = 0; i < 2 && rc == ADVFS_E_OK; i++) {
		if (pos[i] == 0)
			continue;
		advfs_upgrade_copy(&r->plan.h, pos[i], mark, buf);
		rc = advfs_upgrade_disk_read(&r->disk, pos[i], sizeof(buf));
		if (rc == ADVFS_E_OK &&
		    memcmp(r->disk.mem, buf, sizeof(buf)) != 0) {
			fprintf(r->out, "The copy of the header at byte %"
			    PRIu64 " is not on the disk as it was written\n",
			    pos[i]);
			rc = ADVFS_E_IO;
		}
	}
	return rc;
}

/*
 * The upgrade stops, and the volume stays one of version 4.  A copy that is left
 * could be taken for its header much later, when that is damaged.  With an
 * error here the undo file still leads to them.
 */
static int
drop_copies(struct run *r)
{
	static const uint8_t zero[ADVFS_UPGRADE_BLK];
	const uint64_t far = ADVFS_R64(r->plan.h.far_pos);
	int rc = ADVFS_E_OK, err;

	/* Try both: the near one is where a later repair looks */
	if (far != 0)
		rc = put_only(r, far, zero, sizeof(zero));
	err = put_only(r, ADVFS5_HDR_NEAR_POS, zero, sizeof(zero));
	return rc == ADVFS_E_OK ? err : rc;
}

/* ------------------------------------------------------------------ */
/* Before the header is written                                       */
/* ------------------------------------------------------------------ */

static bool
is_v5(const uint8_t *buf)
{
	advfs5_hdr_t h;

	memcpy(&h, buf, sizeof(h));
	return ADVFS_R32(h.magic) == ADVFS_MAGIC_V5;
}

/*
 * An earlier try can have left copies of its header.  Nobody may take them for
 * those of this one.  The far one can be in a file by now: then it is contents.
 */
static int
clear_old(struct run *r)
{
	static const uint8_t zero[ADVFS_UPGRADE_BLK];
	advfs5_hdr_t h;
	enum advfs5_hdr_state state;
	uint64_t pos, i;
	bool ours;
	int rc;

	rc = advfs_upgrade_disk_read(&r->disk, ADVFS5_HDR_NEAR_POS,
	    ADVFS_UPGRADE_BLK);
	if (rc != ADVFS_E_OK || !is_v5(r->disk.mem))
		return rc;
	memcpy(&h, r->disk.mem, sizeof(h));
	pos = ADVFS_R64(h.far_pos);
	state = advfs5_hdr_check(&h, ADVFS5_HDR_NEAR_POS);
	ours = (state == ADVFS5_HDR_OK || state == ADVFS5_HDR_UNFINISHED) &&
	    pos % ADVFS5_HDR_UNIT == 0 && pos >= ADVFS5_RESERVED &&
	    pos / ADVFS_UPGRADE_BLK < r->plan.nblk &&
	    r->plan.nblk - pos / ADVFS_UPGRADE_BLK >=
	    ADVFS5_HDR_UNIT / ADVFS_UPGRADE_BLK;
	for (i = 0; i < ADVFS5_HDR_UNIT / ADVFS_UPGRADE_BLK && ours; i++)
		ours = !bit(r->plan.old, pos / ADVFS_UPGRADE_BLK + i);
	if (ours) {
		rc = advfs_upgrade_disk_read(&r->disk, pos, ADVFS_UPGRADE_BLK);
		if (rc == ADVFS_E_OK && is_v5(r->disk.mem))
			rc = put_only(r, pos, zero, sizeof(zero));
	}
	/* This one leads to the other, so it goes last */
	return rc == ADVFS_E_OK ? put_only(r, ADVFS5_HDR_NEAR_POS, zero,
	    sizeof(zero)) : rc;
}

/* All of the log, so that it owns its space, see advfs5_jrnl_fill() */
static int
fill_log(struct run *r)
{
	const uint64_t start = ADVFS_R64(r->plan.h.log_blk) * ADVFS_UPGRADE_BLK;
	const uint64_t len = ADVFS_R64(r->plan.h.log_blk_cnt) *
	    ADVFS_UPGRADE_BLK;
	const size_t part = 1U << 20;
	uint8_t *zero = calloc(1, part);
	uint64_t at;
	int rc = ADVFS_E_OK;

	if (zero == NULL)
		return ADVFS_E_NOMEM;
	for (at = 0; at < len && rc == ADVFS_E_OK; at += part)
		rc = put(r, start + at, zero, len - at < part ?
		    (size_t)(len - at) : part);
	free(zero);
	return rc;
}

static int
put_new(struct run *r)
{
	static const uint8_t zero[ADVFS5_HDR_UNIT];
	const uint64_t far = ADVFS_R64(r->plan.h.far_pos);
	int rc = clear_old(r);

	r->may_plan = true;
	if (rc == ADVFS_E_OK && far != 0)
		rc = put(r, far, zero, sizeof(zero));
	if (rc == ADVFS_E_OK)
		rc = fill_log(r);
	if (rc == ADVFS_E_OK)
		rc = advfs_upgrade_build(r->dom, &r->plan, put_blk, r);
	r->may_plan = false;
	return rc == ADVFS_E_OK ? advfs5_vol_flush(&r->raw) : rc;
}

/* From here on all is read from the disk */
static void
drop_cache(const struct run *r)
{
#ifdef POSIX_FADV_DONTNEED
	(void)posix_fadvise(r->raw.fd, 0, 0, POSIX_FADV_DONTNEED);
#else
	(void)r;
#endif
}

static int
new_on_disk(struct run *r)
{
	const advfs_upgrade_sum_t *s = r->plan.sum;
	const uint64_t far = ADVFS_R64(r->plan.h.far_pos);
	uint64_t i;
	uint32_t j;
	int rc = ADVFS_E_OK;

	for (i = 0; i < r->plan.nsum && rc == ADVFS_E_OK; i++) {
		rc = advfs_upgrade_disk_read(&r->disk, s[i].blk *
		    ADVFS_UPGRADE_BLK, ADVFS_UPGRADE_BLK);
		if (rc == ADVFS_E_OK && advfs5_crc32c(r->disk.mem,
		    ADVFS_UPGRADE_BLK) != s[i].crc) {
			fprintf(r->out, "Block %" PRIu64 " is not on the disk "
			    "as it was written\n", s[i].blk);
			return ADVFS_E_IO;
		}
	}
	for (i = 0; i < ADVFS5_HDR_UNIT && far != 0 && rc == ADVFS_E_OK;
	    i += ADVFS_UPGRADE_BLK) {
		rc = advfs_upgrade_disk_read(&r->disk, far + i,
		    ADVFS_UPGRADE_BLK);
		for (j = 0; j < ADVFS_UPGRADE_BLK && rc == ADVFS_E_OK; j++)
			if (r->disk.mem[j] != 0)
				rc = ADVFS_E_IO;
	}
	return rc;
}

/* Whether the check of version 5 has nothing at all to say */
static int
check_new(struct run *r, const advfs5_dev_t *v)
{
	advfs5_check_res_t res;
	int rc = advfs5_check(v, 1, r->out, &res);

	if (rc == ADVFS_E_OK && !advfs5_check_nothing(&res))
		rc = ADVFS_E_CORRUPT;
	return rc;
}

static int
compare(struct run *r)
{
	advfs5_view_t fs;
	uint64_t ndiff = 0;
	int rc;

	memset(&fs, 0, sizeof(fs));
	rc = advfs5_fs_open(&fs, &r->v, 1);
	if (rc == ADVFS_E_OK)
		rc = advfs_upgrade_compare(r->dom, &fs, r->out, &ndiff);
	advfs5_fs_close(&fs);
	return rc == ADVFS_E_OK && ndiff != 0 ? ADVFS_E_CORRUPT : rc;
}

static int
old_on_disk(struct run *r)
{
	uint32_t page = 0;
	int rc = advfs_undo_same(&r->undo, &r->disk, true, &page);

	if (rc == ADVFS_E_CORRUPT)
		fprintf(r->out, "Page %" PRIu32 " of version 4 has changed: "
		    "something else writes to this volume\n", page);
	return rc;
}

/* What is needed if the sector of the header is torn */
static int
print_sb(const struct run *r)
{
	uint32_t i;

	for (i = SB_USED; i < SECTOR; i++)
		if (r->undo.head.sb[i] != 0) {
			fprintf(r->out, "This volume cannot be upgraded "
			    "without an undo file: its superblock has more "
			    "than usual\n");
			return ADVFS_E_CORRUPT;
		}
	fprintf(r->out, "There is no undo file.  Keep these %u bytes.  If the "
	    "power fails in the moment\nof the change and the header is "
	    "damaged, then they and %u zeros, written to\nbyte %u, make it a "
	    "volume of version 4 again:\n", SB_USED, SECTOR - SB_USED,
	    ADVFS5_HDR_POS);
	for (i = 0; i < SB_USED; i++)
		fprintf(r->out, "%02x%s", r->undo.head.sb[i],
		    i % 32U == 31U ? "\n" : i % 4U == 3U ? " " : "");
	return fflush(r->out) == 0 && !ferror(r->out) ? ADVFS_E_OK :
	    ADVFS_E_IO;
}

static int
prepare(struct run *r)
{
	advfs_volume_t *vol = &r->dom->vol[0];
	int rc;

	if (!r->dom->rw || r->dom->nchanged != 0 || r->dom->nvol != 1U ||
	    r->dom->tru64)
		return ADVFS_E_CORRUPT;
	r->raw = (advfs5_dev_t){
		.path = vol->path, .fd = vol->fd, .rw = true,
		.sink = r->how->sink,
	};
	rc = advfs_upgrade_disk_open(&r->disk, vol->fd);
	if (rc != ADVFS_E_OK)
		return rc;
	if (!r->disk.direct)
		fprintf(r->out, "Direct reads do not work here, so the cache "
		    "is dropped before what\nwas written is read again\n");
	/* The checksums come first, so that they are those of what the check
	 * and the plan have seen, or of something older */
	drop_cache(r);
	advfs_dom_load(r->dom);
	rc = advfs_undo_take(&r->undo, r->dom, &r->disk);
	if (rc != ADVFS_E_OK)
		return rc;
	advfs_dom_load(r->dom);
	rc = advfs_upgrade_check(r->dom, r->how->verbose, r->out);
	if (rc == ADVFS_E_OK)
		rc = advfs_upgrade_plan(r->dom, r->how->log_size,
		    r->how->index, &r->plan, r->out);
	if (rc == ADVFS_E_OK && !r->plan.enough)
		rc = ADVFS_E_SIZE_OVERFLOW;
	if (rc != ADVFS_E_OK)
		return rc;
	r->v = (advfs5_dev_t){
		.path = vol->path, .fd = vol->fd, .h = &r->plan.h, .vd = 1,
		.blk_size = ADVFS_UPGRADE_BLK, .blk_bits = 12,
		.nblk = r->plan.nblk,
	};
	if (r->how->undo == NULL)
		return print_sb(r);
	rc = advfs_undo_write(&r->undo, &r->plan, vol->fd, r->how->undo);
	r->saved = rc == ADVFS_E_OK;
	r->unsaved = rc == ADVFS_E_IO;
	return rc;
}

/* ------------------------------------------------------------------ */
/* The steps                                                          */
/* ------------------------------------------------------------------ */

/* From the first copy on, nobody who gets impatient may stop it halfway: that
 * would leave the copies.  A signal waits until the end. */
static void
hold_signals(sigset_t *old)
{
	static const int sig[] = { SIGHUP, SIGINT, SIGPIPE, SIGQUIT, SIGTERM };
	sigset_t set;
	size_t i;

	(void)sigemptyset(&set);
	for (i = 0; i < sizeof(sig) / sizeof(sig[0]); i++)
		(void)sigaddset(&set, sig[i]);
	(void)sigprocmask(SIG_BLOCK, &set, old);
}

/* The volume has version 5, and still has something of version 4 */
static int
finish(struct run *r)
{
	static const uint8_t zero[ADVFS_PGSZ];
	const uint64_t at = MSFS_MAGIC_OFFSET / SECTOR * SECTOR;
	uint8_t sector[SECTOR];
	uint32_t id;
	int rc;

	rc = put_only(r, (uint64_t)ADVFS_UPGRADE_FIRST * ADVFS_PGSZ, zero,
	    sizeof(zero));
	if (rc == ADVFS_E_OK)
		rc = put_copies(r, false);
	if (rc != ADVFS_E_OK)
		return rc;
	/* While this is there, the upgrade is not finished: so it goes last */
	memcpy(sector, r->undo.head.sb + at, sizeof(sector));
	memset(sector + MSFS_MAGIC_OFFSET - at, 0, sizeof(uint32_t));
	rc = put_only(r, ADVFS5_HDR_POS + at, sector, sizeof(sector));
	if (rc == ADVFS_E_OK)
		rc = advfs_upgrade_disk_read(&r->disk, ADVFS5_HDR_POS,
		    ADVFS_UPGRADE_BLK);
	if (rc != ADVFS_E_OK)
		return rc;
	memcpy(&id, r->disk.mem + MSFS_MAGIC_OFFSET, sizeof(id));
	return id == 0 ? ADVFS_E_OK : ADVFS_E_IO;
}

/* The volume as everybody finds it now */
static int
check_result(struct run *r)
{
	advfs5_dev_t v = { .path = r->raw.path, .fd = r->raw.fd };
	const uint64_t far = ADVFS_R64(r->plan.h.far_pos);
	int rc;

	drop_cache(r);
	rc = advfs5_vol_reread(&v);
	if (rc == ADVFS_E_OK && (!advfs5_hdrs_same(&v.hdrs) ||
	    memcmp(v.h, &r->plan.h, sizeof(*v.h)) != 0))
		rc = ADVFS_E_CORRUPT;
	if (rc == ADVFS_E_OK)
		rc = check_new(r, &v);
	if (rc != ADVFS_E_OK)
		return rc;
	if (far != 0)
		fprintf(r->out, "The header has copies at byte %u and at byte %"
		    PRIu64 "\n", ADVFS5_HDR_NEAR_POS, far);
	else
		fprintf(r->out, "The header has a copy at byte %u.  There was "
		    "no place for one far from it\n", ADVFS5_HDR_NEAR_POS);
	return rc;
}

static int
steps(struct run *r, enum advfs_upgrade_state *state)
{
	int rc;

	r->step = "preparing it";
	rc = prepare(r);
	if (rc == ADVFS_E_OK) {
		r->step = "writing the new metadata";
		rc = put_new(r);
	}
	if (rc == ADVFS_E_OK) {
		r->step = "reading the new metadata again";
		drop_cache(r);
		rc = new_on_disk(r);
	}
	if (rc == ADVFS_E_OK) {
		r->step = "the check of the new metadata";
		rc = check_new(r, &r->v);
	}
	if (rc == ADVFS_E_OK) {
		r->step = "comparing the files";
		rc = compare(r);
	}
	/* As late as possible */
	if (rc == ADVFS_E_OK) {
		r->step = "reading the old metadata again";
		rc = old_on_disk(r);
	}
	if (rc == ADVFS_E_OK) {
		r->step = "writing the copies of the header";
		hold_signals(&r->mask);
		r->copies = r->held = true;
		rc = put_copies(r, true);
	}
	if (rc != ADVFS_E_OK)
		return rc;

	/* This decides.  It is one sector, or a part of one that keeps its
	 * other bytes. */
	*state = ADVFS_UPGRADE_UNSURE;
	r->step = "writing the header";
	rc = put_only(r, ADVFS5_HDR_POS, &r->plan.h, sizeof(r->plan.h));
	if (rc != ADVFS_E_OK)
		return rc;
	*state = ADVFS_UPGRADE_NEW;
	r->step = "clearing what is left of version 4";
	rc = finish(r);
	if (rc == ADVFS_E_OK) {
		*state = ADVFS_UPGRADE_UNCHECKED;
		r->step = "the check of the result";
		rc = check_result(r);
	}
	if (rc == ADVFS_E_OK)
		*state = ADVFS_UPGRADE_DONE;
	return rc;
}

int
advfs_upgrade_run(advfs_dom_t *dom, const struct advfs_upgrade_how *how,
    FILE *out, enum advfs_upgrade_state *state)
{
	struct run r = { .dom = dom, .how = how, .out = out };
	int rc;

	*state = ADVFS_UPGRADE_OLD;
	rc = steps(&r, state);
	if (rc != ADVFS_E_OK)
		fprintf(out, "The upgrade stopped at %s: %s\n", r.step,
		    r.unsaved ? "the undo file could not be written" :
		    rc == ADVFS_E_IO ? "a read or write failed" :
		    rc == ADVFS_E_NOMEM ? "there is not enough memory" :
		    rc == ADVFS_E_SIZE_OVERFLOW ? "there is not enough space" :
		    "something is not as it should be");
	/* Nothing has to lead back from an upgrade that has not taken place.
	 * But with this file the copies of the header can be cleared. */
	if (*state == ADVFS_UPGRADE_OLD && r.copies &&
	    drop_copies(&r) == ADVFS_E_OK)
		r.copies = false;
	if (*state == ADVFS_UPGRADE_OLD && r.saved && !r.copies)
		(void)unlink(how->undo);
	if (r.disk.mem != NULL)
		advfs_upgrade_disk_close(&r.disk);
	advfs_undo_free(&r.undo);
	advfs_upgrade_plan_free(&r.plan);
	if (r.held)
		(void)sigprocmask(SIG_SETMASK, &r.mask, NULL);
	return rc;
}
