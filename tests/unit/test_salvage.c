/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_salvage -- files copied out of a domain.
 *
 * What is copied has to be complete, or a problem is reported, and a damaged
 * volume cannot fill the disk.
 */
#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_dir.h"
#include "advfs_salvage.h"

#ifndef MKFS_PATH
#define MKFS_PATH "../../tools/mkfs/mkfs_advfs"
#endif

#define FIRST	10U		/* tag of the first file */
#define NFILES	12U
#define NNAMES	50U		/* of the first file */
#define PAGE	2U		/* BMT page of all files */
#define BLK	2000U		/* the data that all of them have */
#define NBLKS	2000U

static char dir[] = "/tmp/test_salvage.XXXXXX";
static advfs_dom_t dom;
static int nfail, sync_err;

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: line %d: %s\n", __LINE__, #x);		\
		nfail++;						\
	}								\
} while (0)

/* The library gets this one */
int
fsync(int fd)
{
	(void)fd;
	errno = sync_err;
	return sync_err != 0 ? -1 : 0;
}

static void *
rec_add(advfs_mcell_t *mc, uint32_t *off, uint8_t type, size_t sz)
{
	advfs_mcell_rec_t hdr;
	uint8_t *p = mc->bsMR0 + *off;

	memset(&hdr, 0, sizeof(hdr));
	hdr.bCnt = (uint16_t)(sizeof(hdr) + sz);
	hdr.type = type;
	memcpy(p, &hdr, sizeof(hdr));
	*off += (uint32_t)(sizeof(hdr) + sz + 3U) & ~3U;
	return p + sizeof(hdr);
}

/* Files with one link each; the first has many names and one page */
static void
fill(void)
{
	const uint32_t seq = ADVFS_W32(ADVFS_TD_IN_USE | 1U);
	uint8_t page[ADVFS_PGSZ];
	advfs_tag_record_t rec;
	advfs_extent_rec_t *xr;
	advfs_fs_stat_t *st;
	advfs_bmt_page_t pg;
	advfs_dirent_t de;
	advfs_mcell_t *mc;
	advfs_file_t f;
	uint32_t i, n, off, vd, blk, tag, toff, esz;
	uint16_t v16;
	char name[16];

	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	for (i = 0; i < NFILES; i++) {
		n = i == 0 ? 1U : NBLKS;
		mc = &pg.bsMCA[i];
		memset(mc, 0, sizeof(*mc));
		mc->tag.num = ADVFS_W32(FIRST + i);
		mc->tag.seq = seq;
		off = 0;
		xr = rec_add(mc, &off, ADVFS_BSR_XTNTS, sizeof(*xr));
		xr->blksPerPage = ADVFS_W32(ADVFS_PGSZ_IN_BLKS);
		xr->firstXtnt.mcellCnt = ADVFS_W16(1);
		xr->firstXtnt.xCnt = ADVFS_W16(2);
		xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(BLK);
		xr->firstXtnt.bsXA[1].bfPage = ADVFS_W32(n);
		xr->firstXtnt.bsXA[1].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
		st = rec_add(mc, &off, ADVFS_BMTR_FS_STAT, sizeof(*st));
		st->advfs_st_mode = ADVFS_W32(S_IFREG | 0640U);
		st->advfs_st_nlink = ADVFS_W32(1);
		st->advfs_st_uid = ADVFS_W32((uint32_t)getuid());
		st->advfs_st_gid = ADVFS_W32((uint32_t)getgid());
		st->advfs_st_size = (int64_t)ADVFS_W64(n * ADVFS_PGSZ);
		memset(&rec, 0, sizeof(rec));
		rec.u.inuse.seqNo = ADVFS_W16(ADVFS_TD_IN_USE | 1U);
		rec.u.inuse.vdIndex = ADVFS_W16(1);
		rec.u.inuse.bfMCId.page = PAGE;
		rec.u.inuse.bfMCId.cell = i & 0x1fU;
		CHECK(advfs_tag_write(&dom, FIRST + i, &rec) == ADVFS_E_OK);
	}
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);

	/* The names go to the free entry at the end of the root directory */
	CHECK(advfs_file_open(&dom, ADVFS_TAG_ROOT, &f) == ADVFS_E_OK);
	CHECK(advfs_map_find(&f.map, 0, &vd, &blk));
	advfs_file_close(&f);
	CHECK(advfs_dom_read(&dom, vd, blk, page) == ADVFS_E_OK);
	for (off = 0; off < ADVFS_DIR_USABLE_SZ; off += de.size) {
		if (advfs_dirent_decode(page, off, &de) == 0 && de.size > 4096)
			break;
	}
	CHECK(off < ADVFS_DIR_USABLE_SZ);
	for (i = 0; i < NNAMES + NFILES - 1U; i++) {
		snprintf(name, sizeof(name), "name%03u", i);
		tag = ADVFS_W32(i < NNAMES ? FIRST : FIRST + 1U + i - NNAMES);
		toff = (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(7U);
		esz = i + 2U == NNAMES + NFILES ? ADVFS_DIR_USABLE_SZ - off :
		    toff + 8U;
		memset(page + off, 0, toff + 8U);
		memcpy(page + off, &tag, 4);
		v16 = ADVFS_W16((uint16_t)esz);
		memcpy(page + off + 4U, &v16, 2);
		v16 = ADVFS_W16(7);
		memcpy(page + off + 6U, &v16, 2);
		memcpy(page + off + 8U, name, 7);
		memcpy(page + off + toff, &tag, 4);
		memcpy(page + off + toff + 4U, &seq, 4);
		off += esz;
	}
	CHECK(advfs_dom_write(&dom, vd, blk, page) == ADVFS_E_OK);
	memset(page, 'x', sizeof(page));
	CHECK(advfs_dom_write(&dom, 1, BLK, page) == ADVFS_E_OK);
	CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
}

/*
 * The size of the first file is 0 now, and its ACL cannot be read.  With keep
 * the ACL is good (rw-, r--, ---), but what comes behind it is lost.
 */
static void
damage(bool keep)
{
	static const uint8_t val[28] = { 2, 0, 0, 0,
	    1, 0, 6, 0, 0xff, 0xff, 0xff, 0xff,
	    4, 0, 4, 0, 0xff, 0xff, 0xff, 0xff,
	    32, 0, 0, 0, 0xff, 0xff, 0xff, 0xff };
	static const char name[] = "system.posix_acl_access";
	advfs_bmt_page_t pg;
	advfs_pl_head_t *h;
	advfs_fs_stat_t *st;
	uint32_t off;

	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	st = advfs_rec_find(&pg.bsMCA[0], ADVFS_BMTR_FS_STAT, sizeof(*st),
	    NULL);
	CHECK(st != NULL);
	if (st == NULL)
		return;
	st->advfs_st_size = 0;
	off = (uint32_t)((uint8_t *)(st + 1) - pg.bsMCA[0].bsMR0);
	h = rec_add(&pg.bsMCA[0], &off, ADVFS_BSR_PROPLIST_HEAD,
	    sizeof(*h) + sizeof(name) + (keep ? 32U : 0));
	h->namelen = ADVFS_W32(sizeof(name));
	h->valuelen = ADVFS_W32(sizeof(val));	/* maybe there is no room */
	memcpy(h->buffer, name, sizeof(name));
	if (keep) {
		memcpy(h->buffer + sizeof(name), val, sizeof(val));
		pg.bsMCA[0].nextMCId.page = 0x7ffffffU;
		pg.bsMCA[0].nextVdIndex = ADVFS_W16(1);
	}
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
}

/* A FIFO has rights, too */
static void
make_fifo(void)
{
	advfs_extent_rec_t *xr;
	advfs_bmt_page_t pg;
	advfs_fs_stat_t *st;

	CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	st = advfs_rec_find(&pg.bsMCA[0], ADVFS_BMTR_FS_STAT, sizeof(*st),
	    NULL);
	xr = advfs_rec_find(&pg.bsMCA[0], ADVFS_BSR_XTNTS, sizeof(*xr), NULL);
	CHECK(st != NULL && xr != NULL);
	if (st == NULL || xr == NULL)
		return;
	xr->firstXtnt.xCnt = ADVFS_W16(1);
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(ADVFS_XTNT_TERM);
	st->advfs_st_mode = ADVFS_W32(S_IFIFO | 0664U);
	CHECK(advfs_rsv_write(&dom, 1, ADVFS_RSV_BMT, PAGE, &pg) ==
	    ADVFS_E_OK);
	CHECK(advfs_dom_commit(&dom) == ADVFS_E_OK);
}

static mode_t
mode_of(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0 ? st.st_mode & 07777U : 0;
}

int
main(void)
{
	char img[64], out[64], path[96], cmd[256];
	char *const paths[] = { img };
	static char text[65536];
	struct stat st;
	uint32_t i, n = 0;
	FILE *log;

	if (mkdtemp(dir) == NULL) {
		perror(dir);
		return 1;
	}
	snprintf(img, sizeof(img), "%s/img", dir);
	snprintf(cmd, sizeof(cmd), "'%s' -s 64m %s >/dev/null", MKFS_PATH,
	    img);
	if (system(cmd) != 0 ||
	    advfs_dom_open(&dom, paths, 1, ADVFS_DOM_RW) != ADVFS_E_OK) {
		printf("test_salvage: cannot make a volume\n");
		return 1;
	}
	fill();

	/* All names of the first file are one file here, and as the others
	 * share their blocks, only some of them fit twice into the volume */
	snprintf(out, sizeof(out), "%s/new", dir);
	CHECK(advfs_salvage(&dom, out, 0, stdout) == ADVFS_E_CORRUPT);
	CHECK(mode_of(out) == 0755);
	snprintf(path, sizeof(path), "%s/name000", out);
	CHECK(stat(path, &st) == 0 && st.st_nlink == NNAMES &&
	    st.st_size == ADVFS_PGSZ && (st.st_mode & 07777U) == 0640);
	for (i = 1; i < NFILES; i++) {
		snprintf(path, sizeof(path), "%s/name%03u", out,
		    NNAMES + i - 1U);
		if (stat(path, &st) == 0) {
			CHECK(st.st_size == (off_t)NBLKS * ADVFS_PGSZ);
			n++;
		}
	}
	CHECK(n == 2U * dom.vol[0].pgs / NBLKS);

	/* A directory of the caller stays as it is */
	snprintf(out, sizeof(out), "%s/old", dir);
	CHECK(mkdir(out, 0700) == 0 && chmod(out, 0711) == 0);
	CHECK(advfs_salvage(&dom, out, 0, stdout) == ADVFS_E_CORRUPT);
	CHECK(mode_of(out) == 0711);

	/* The group bits were the mask of the ACL */
	damage(false);
	snprintf(out, sizeof(out), "%s/damaged", dir);
	log = tmpfile();
	CHECK(log != NULL &&
	    advfs_salvage(&dom, out, 0, log) == ADVFS_E_CORRUPT);
	snprintf(path, sizeof(path), "%s/name000", out);
	CHECK(stat(path, &st) == 0 && st.st_size == 0 &&
	    (st.st_mode & 07777U) == 0600);
	if (log != NULL) {
		rewind(log);
		text[fread(text, 1, sizeof(text) - 1U, log)] = '\0';
		fclose(log);
		CHECK(strstr(text, "the ACL is lost") != NULL);
		CHECK(strstr(text, "1 pages behind the end") != NULL);
		CHECK(strstr(text, "errors in the volume") != NULL);
	}

	damage(true);
	snprintf(out, sizeof(out), "%s/kept", dir);
	CHECK(advfs_salvage(&dom, out, 0, stdout) == ADVFS_E_CORRUPT);
	snprintf(path, sizeof(path), "%s/name000", out);
	CHECK(mode_of(path) == 0640);

	damage(false);
	make_fifo();
	snprintf(out, sizeof(out), "%s/fifo", dir);
	CHECK(advfs_salvage(&dom, out, 0, stdout) == ADVFS_E_CORRUPT);
	snprintf(path, sizeof(path), "%s/name000", out);
	CHECK(stat(path, &st) == 0 && S_ISFIFO(st.st_mode) &&
	    (st.st_mode & 07777U) == 0604);

	/* The disk is full, and that is known late */
	snprintf(out, sizeof(out), "%s/full", dir);
	sync_err = ENOSPC;
	CHECK(advfs_salvage(&dom, out, 0, stdout) == ADVFS_E_IO);

	advfs_dom_close(&dom);
	snprintf(cmd, sizeof(cmd), "rm -r %s", dir);
	if (system(cmd) != 0)
		nfail++;
	printf("test_salvage: %d failed\n", nfail);
	return nfail != 0;
}
