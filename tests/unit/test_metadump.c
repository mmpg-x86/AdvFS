/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_metadump -- copies of the metadata of a volume.
 *
 * fsck has to say the same of the copy as of the volume, and no name and no
 * content of a file may be in it.  Extended attributes, two volumes and a
 * journal in use are in tests/vm/tools-vs-kernel.sh.
 */
#include <sys/wait.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_validate.h"
#include "advfs_dom.h"
#include "log_image.h"

static char dir[] = "/tmp/test_metadump.XXXXXX";
static char out[16384];
static int nfail;

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: line %d: %s\n%s\n", __LINE__, #x, out);	\
		nfail++;						\
	}								\
} while (0)

/* Run a command of the shell in dir.  Its output goes to out. */
static int
sh(const char *cmd)
{
	char line[2048], rest[4096];
	size_t n;
	FILE *fp;
	int st;

	snprintf(line, sizeof(line), "cd %s && { %s; } 2>&1", dir, cmd);
	fp = popen(line, "r");
	if (fp == NULL)
		return -1;
	n = fread(out, 1, sizeof(out) - 1U, fp);
	out[n] = '\0';
	while (fread(rest, 1, sizeof(rest), fp) > 0)
		;
	st = pclose(fp);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

enum damage {
	SBM_MAP,	/* the storage bitmap is where /hello.txt is */
	TWO_VOLUMES,	/* the domain has another volume */
	LOG_PAGE,	/* one page of the journal has other data */
	SBM_FREE,	/* the storage bitmap is where a deleted file was */
	SBM_TEXT,	/* the same, and that has only a few words */
	TAGS_FREE,	/* and so is the tag directory */
	LINK_TYPE,	/* /hello.txt has the type of a symlink */
	RECORDS,	/* records in its mcell have wrong lengths */
	SBM_LATER,	/* SBM_FREE, but the journal has the right map */
	SBM_BITS,	/* the storage bitmap has a bit only in the journal */
};

#define SECRET	"what is in a file"

/* A map of the first page of a reserved file leads to old data */
static int
old_data(advfs_dom_t *dom, uint32_t cell, bool few)
{
	const uint32_t blk = dom->vol[0].pgs - 2U;
	uint8_t buf[ADVFS_PGSZ];
	advfs_bmt_page_t *pg = (void *)buf;
	advfs_extent_rec_t *xr;
	int rc;

	memset(buf, 0, sizeof(buf));
	/* The header of a tag directory page has nothing against this */
	memcpy(buf, "abcdefgh", 8);
	memcpy(buf + 1000, SECRET, sizeof(SECRET));
	/* The first bits of a bitmap page */
	if (cell == ADVFS_RSV_SBM)
		memset(buf + 8, 0xff, 64);
	for (rc = 2000; rc < 8000; rc += 100)
		buf[rc] = 'x';
	if (few) {
		memset(buf, 0, sizeof(buf));
		memcpy(buf, SECRET, sizeof(SECRET));
	}
	rc = advfs_dom_write(dom, 1, blk, buf);
	if (rc == ADVFS_E_OK)
		rc = advfs_rsv_read(dom, 1, ADVFS_RSV_RBMT, 0, buf);
	if (rc != ADVFS_E_OK)
		return rc;
	xr = advfs_rec_find(&pg->bsMCA[cell], ADVFS_BSR_XTNTS, sizeof(*xr),
	    NULL);
	if (xr == NULL)
		return ADVFS_E_CORRUPT;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(blk);
	return advfs_rsv_write(dom, 1, ADVFS_RSV_RBMT, 0, buf);
}

/* A journal with one transaction, which has one record */
static int
one_record(advfs_dom_t *dom, uint32_t type, const void *rec, size_t len)
{
	const uint32_t commit[6] = { 0, 1, ADVFS_W32(7), 0xffffffffU,
	    ADVFS_W32(999), ADVFS_W32(1000) };
	uint32_t w[120];
	int rc;

	if (len > sizeof(w) - 8U)
		return ADVFS_E_CORRUPT;
	memset(w, 0, sizeof(w));
	w[0] = ADVFS_W32(type);
	w[1] = ADVFS_W32(1);
	memcpy(&w[2], rec, len);
	rc = log_page(dom, 0, 1000, w, 2U + (uint32_t)(len + 3U) / 4U);
	return rc | log_page(dom, 1, 1001, commit, 6);
}

/* The bitmap is only right after the replay */
static int
later(advfs_dom_t *dom, enum damage what)
{
	const uint32_t blk = dom->vol[0].rsv[ADVFS_RSV_TAGDIR].run[0].blk;
	struct ftx_cell_rec cell;
	struct ftx_sbm_rec bits;
	advfs_bmt_page_t pg;
	int rc;

	if (what == SBM_BITS) {
		memset(&bits, 0, sizeof(bits));
		bits.version = ADVFS_W32(1);
		bits.vd_index = ADVFS_W32(1);
		bits.start_cluster = ADVFS_W32(blk);
		bits.count = ADVFS_W32(1);
		rc = one_record(dom, FTA_BS_SBM_ALLOC_BITS_V1, &bits,
		    sizeof(bits));
		return rc | advfs_sbm_modify(dom, 1, blk, 1, false);
	}
	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_RBMT, 0, &pg);
	if (rc != ADVFS_E_OK)
		return rc;
	memset(&cell, 0, sizeof(cell));
	cell.version = ADVFS_W32(1);
	cell.vd_index = ADVFS_W32(1);
	cell.cell = ADVFS_W32(ADVFS_RSV_SBM);
	cell.nextfree = pg.nextfreeMCId;
	cell.free_cnt = pg.freeMcellCnt;
	cell.mc = pg.bsMCA[ADVFS_RSV_SBM];
	rc = one_record(dom, FTA_BS_RBMT_PUT_REC_V1, &cell, sizeof(cell));
	return rc | old_data(dom, ADVFS_RSV_SBM, false);
}

/* Change the primary mcell of /hello.txt */
static int
change_file(advfs_dom_t *dom, enum damage what)
{
	advfs_mcell_rec_t hdr;
	uint8_t buf[ADVFS_PGSZ];
	advfs_bmt_page_t *pg = (void *)buf;
	advfs_pl_head_t h;
	advfs_mcell_t *mc;
	advfs_fs_stat_t *st;
	advfs_file_t f;
	uint8_t *p;
	int rc;

	rc = advfs_file_open(dom, 3, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_BMT, f.cell.page, buf);
	mc = &pg->bsMCA[f.cell.cell];
	st = rc != ADVFS_E_OK ? NULL : advfs_rec_find(mc, ADVFS_BMTR_FS_STAT,
	    sizeof(*st), NULL);
	advfs_file_close(&f);
	if (st == NULL)
		return ADVFS_E_CORRUPT;
	if (what == LINK_TYPE) {
		st->advfs_st_mode = ADVFS_W32(S_IFLNK | 0777U);
		return advfs_rsv_write(dom, 1, ADVFS_RSV_BMT, f.cell.page,
		    buf);
	}
	/* The stat data is the last record.  8 bytes more, then an attribute
	 * whose name seems to go on to the end of the value. */
	p = (uint8_t *)st - sizeof(hdr);
	memcpy(&hdr, p, sizeof(hdr));
	hdr.bCnt += 8U;
	memcpy(p, &hdr, sizeof(hdr));
	p = (uint8_t *)(st + 1);
	memcpy(p, "rec-tail", 8);
	p += 8;
	if (p + sizeof(hdr) + sizeof(h) + 40U > mc->bsMR0 + ADVFS_BSC_R_SZ -
	    sizeof(hdr))
		return ADVFS_E_CORRUPT;
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = ADVFS_BSR_PROPLIST_HEAD;
	hdr.bCnt = sizeof(hdr) + sizeof(h) + 40U;
	memset(&h, 0, sizeof(h));
	h.namelen = ADVFS_W32(40);
	memcpy(p, &hdr, sizeof(hdr));
	memcpy(p + sizeof(hdr), &h, sizeof(h));
	p += sizeof(hdr) + sizeof(h);
	memset(p, 0, 44);
	memcpy(p, "security.selfmade", 17);
	memcpy(p + 24, "xattr-value", 11);
	return advfs_rsv_write(dom, 1, ADVFS_RSV_BMT, f.cell.page, buf);
}

static int
make_damage(advfs_dom_t *dom, enum damage what)
{
	uint8_t buf[ADVFS_PGSZ];
	advfs_domain_root_t *dr = (void *)buf;
	advfs_bmt_page_t *pg = (void *)buf;
	advfs_extent_rec_t *xr;
	advfs_file_t f;
	uint32_t vd, blk;
	bool found;
	int rc;

	if (what == SBM_FREE)
		return old_data(dom, ADVFS_RSV_SBM, false);
	if (what == SBM_LATER || what == SBM_BITS)
		return later(dom, what);
	if (what == SBM_TEXT)
		return old_data(dom, ADVFS_RSV_SBM, true);
	if (what == TAGS_FREE)
		return old_data(dom, ADVFS_RSV_TAGDIR, false);
	if (what == LINK_TYPE || what == RECORDS)
		return change_file(dom, what);
	if (what == LOG_PAGE) {
		memset(buf, 'x', sizeof(buf));
		return advfs_rsv_write(dom, 1, ADVFS_RSV_LOG, 3, buf);
	}
	if (what == TWO_VOLUMES) {
		rc = advfs_dom_read(dom, 1, MSFS_FAKE_SB_BLK, buf);
		if (rc != ADVFS_E_OK)
			return rc;
		dr->vd_count = ADVFS_W32(2);
		dr->crc32c = ADVFS_W32(advfs_crc32c(dr,
		    offsetof(advfs_domain_root_t, crc32c)));
		return advfs_dom_write(dom, 1, MSFS_FAKE_SB_BLK, buf);
	}
	rc = advfs_file_open(dom, 3, &f);
	if (rc != ADVFS_E_OK)
		return rc;
	found = advfs_map_find(&f.map, 0, &vd, &blk);
	advfs_file_close(&f);
	rc = advfs_rsv_read(dom, 1, ADVFS_RSV_RBMT, 0, buf);
	if (rc != ADVFS_E_OK)
		return rc;
	xr = advfs_rec_find(&pg->bsMCA[ADVFS_RSV_SBM], ADVFS_BSR_XTNTS,
	    sizeof(*xr), NULL);
	if (!found || xr == NULL)
		return ADVFS_E_CORRUPT;
	xr->firstXtnt.bsXA[0].vdBlk = ADVFS_W32(blk);
	return advfs_rsv_write(dom, 1, ADVFS_RSV_RBMT, 0, buf);
}

/* Change the volume b */
static int
damage(enum damage what)
{
	char path[64], *paths[] = { path };
	advfs_dom_t dom;
	int rc;

	snprintf(path, sizeof(path), "%s/b", dir);
	rc = advfs_dom_open(&dom, paths, 1, ADVFS_DOM_RW);
	if (rc != ADVFS_E_OK)
		return rc;
	rc = make_damage(&dom, what);
	if (rc == ADVFS_E_OK)
		rc = advfs_dom_commit(&dom);
	advfs_dom_close(&dom);
	return rc;
}

#define DB	"'" ADVFSDB_PATH "' "
#define FSCK	"'" FSCK_PATH "' -n "

int
main(void)
{
	static const char *const secret[] = {
		"hello.txt", "subdir", "nested", "testfile", "link.txt",
		"bigfile", "Hello, AdvFS", "nested test file",
	};
	char cmd[128];
	size_t i;

	if (mkdtemp(dir) == NULL) {
		perror(dir);
		return 1;
	}
	CHECK(sh("'" MKFS_PATH "' -s 64m a && '" POPULATE_PATH "' a") == 0);

	/* The names stay with -n, the contents never */
	CHECK(sh(DB "a metadump -n n") == 0);
	CHECK(sh(FSCK "n") == 0);
	CHECK(sh(DB "a ls -l > 1; " DB "n ls -l > 2; cmp 1 2") == 0);
	CHECK(sh(DB "n stat /link.txt") == 0 &&
	    strstr(out, "Target: hello.txt") != NULL);
	CHECK(sh("grep -a 'Hello, AdvFS' n") == 1);
	CHECK(sh(DB "a cat /hello.txt; " DB "n cat /hello.txt | tr -d '\\0'")
	    == 0 && strcmp(out, "Hello, AdvFS!\n") == 0);
	/* Others may not read it, and there is something to find in it */
	CHECK(sh("ls -l n") == 0 && strncmp(out, "-rw-------", 10) == 0);
	CHECK(sh("grep -a -q testfile n && grep -a -q 'Hello, AdvFS' a") == 0);

	CHECK(sh(DB "a metadump s") == 0);
	for (i = 0; i < sizeof(secret) / sizeof(secret[0]); i++) {
		snprintf(cmd, sizeof(cmd), "grep -a -c '%s' s", secret[i]);
		CHECK(sh(cmd) == 1);
	}
	CHECK(sh(FSCK "a > 1; " FSCK "s > 2; cmp 1 2") == 0);
	CHECK(sh(DB "s verify") == 0);
	/* The link still leads to the file: both names changed the same way */
	CHECK(sh("t=$(" DB "s stat '#3' > 1; " DB "s names 3); "
	    "l=$(" DB "a names | grep -n link.txt | cut -d: -f1); "
	    "n=$(" DB "s names | sed -n ${l}p | sed 's/^[^/]*//'); "
	    DB "s stat \"$n\" | grep \"Target: ${t#/}\"") == 0);
	/* Another key each time */
	CHECK(sh(DB "a metadump t; cmp s t") == 1);

	/* Nothing is overwritten, and there is one image for each volume */
	CHECK(sh("cp a b; " DB "a metadump b") != 0);
	CHECK(sh("cmp a b") == 0);
	CHECK(sh(DB "a metadump x y") != 0);
	CHECK(sh(DB "a metadump -n") != 0);
	CHECK(sh("ls x y") != 0);

	/* Damage is still there */
	CHECK(sh(DB "--rw b poke 400 16 0300 && " DB "b metadump c") == 0);
	CHECK(sh(FSCK "b > 1; " FSCK "c > 2; cmp 1 2 && cat 2") == 0 &&
	    strstr(out, "NOT CLEAN") != NULL);
	/* What is no directory any more is left out: it can be anything */
	CHECK(sh("n=$(" DB "a stat /subdir | sed -n "
	    "'s/.*vdBlk=\\([0-9]*\\).*/\\1/p;s/.*blocks \\([0-9]*\\)-.*/\\1/p'"
	    " | head -n 1); " DB "--rw b poke $n 8184 ffffffff && " DB
	    "b metadump d") != 0 && strstr(out, "left out") != NULL);
	CHECK(sh(DB "b metadump -n e") != 0 &&
	    strstr(out, "left out") != NULL);

	/* A map that leads to the data of a file */
	CHECK(sh("cp a b") == 0 && damage(SBM_MAP) == ADVFS_E_OK);
	CHECK(sh(DB "b metadump f") == 1 && strstr(out, "left out") != NULL);
	CHECK(sh(DB "b metadump -n g") == 1 &&
	    strstr(out, "left out") != NULL);
	CHECK(sh("grep -a 'Hello, AdvFS' f g") == 1);

	/* Maps that lead to what is left of files that are gone */
	CHECK(sh("cp a b") == 0 && damage(SBM_FREE) == ADVFS_E_OK);
	CHECK(sh(DB "b metadump f1") == 1 && strstr(out, "left out") != NULL);
	CHECK(sh(DB "b metadump -n g1") == 1 &&
	    strstr(out, "left out") != NULL);
	CHECK(sh("cp a b") == 0 && damage(SBM_TEXT) == ADVFS_E_OK);
	CHECK(sh(DB "b metadump f5") == 1 && strstr(out, "changed") != NULL);
	CHECK(sh(DB "b metadump -n g5") == 1 &&
	    strstr(out, "changed") != NULL);
	/* No four bytes of it */
	CHECK(sh("grep -a 'what\\|t is\\| in \\|file' f5") == 1);
	CHECK(sh("grep -a 'what\\| in a\\|a file' g5") == 1);
	CHECK(sh("cp a b") == 0 && damage(TAGS_FREE) == ADVFS_E_OK);
	CHECK(sh(DB "b metadump f2") == 1 && strstr(out, "left out") != NULL);
	CHECK(sh(DB "b metadump -n g2") == 1 &&
	    strstr(out, "left out") != NULL);
	CHECK(sh("grep -a '" SECRET "' f1 g1 f2 g2") == 1);
	CHECK(sh("grep -a -q '" SECRET "' b") == 0);
	/* A type and lengths that are wrong */
	CHECK(sh("cp a b") == 0 && damage(LINK_TYPE) == ADVFS_E_OK);
	CHECK(sh(DB "b metadump f3") == 1 && strstr(out, "left out") != NULL);
	CHECK(sh(DB "b metadump -n g3") == 1 &&
	    strstr(out, "left out") != NULL);
	CHECK(sh("grep -a 'Hello, AdvFS' f3 g3") == 1);
	CHECK(sh("cp a b") == 0 && damage(RECORDS) == ADVFS_E_OK);
	CHECK(sh(DB "b metadump f4; grep -a -q 'security[.]' f4") == 0);
	CHECK(sh("grep -a 'rec-tail\\|xattr-value\\|selfmade' f4") == 1);
	CHECK(sh("grep -a -q 'rec-tail' b && grep -a -q xattr-value b") == 0);
	CHECK(sh("cp a b") == 0 && damage(TWO_VOLUMES) == ADVFS_E_OK);
	CHECK(sh(DB "b metadump h") == 1 && strstr(out, "missing") != NULL);
	CHECK(sh("test -s h") == 0);
	CHECK(sh("rm b; '" MKFS_PATH "' -s 64m -l 1m b && " DB
	    "b metadump i") == 0);
	CHECK(damage(LOG_PAGE) == ADVFS_E_OK);
	CHECK(sh(DB "b metadump k") == 1 &&
	    strstr(out, "1 of 128 pages of the journal") != NULL);
	CHECK(sh(DB "b metadump -n l") == 1 &&
	    strstr(out, "left out") != NULL);
	CHECK(sh("grep -a -q xxxx l") == 1);

	/* A bitmap that is only right with the changes in the journal */
	CHECK(sh("cp i j") == 0 && sh("mv j b") == 0);
	CHECK(damage(SBM_LATER) == ADVFS_E_OK);
	CHECK(sh("grep -a -q '" SECRET "' b && " FSCK "b") == 0);
	CHECK(sh(DB "b metadump -n o") == 1 &&
	    strstr(out, "1 blocks of metadata") != NULL);
	CHECK(sh("grep -a '" SECRET "' o") == 1);
	CHECK(sh("cp i b") == 0 && damage(SBM_BITS) == ADVFS_E_OK);
	CHECK(sh(DB "b metadump -n p") == 0);
	CHECK(sh(FSCK "b > 1 && " FSCK "p > 2 && cmp 1 2") == 0);
	CHECK(sh(DB "p log replay --dry-run") == 0 &&
	    strstr(out, "blocks-alloc") != NULL);

	snprintf(cmd, sizeof(cmd), "rm -r %s", dir);
	if (system(cmd) != 0)
		nfail++;
	printf("test_metadump: %d failed\n", nfail);
	return nfail != 0;
}
