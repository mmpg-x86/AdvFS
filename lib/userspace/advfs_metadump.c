/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_metadump.c -- copy the metadata of a domain without the files' data.
 *
 * First each block gets a kind, from the maps of the reserved bitfiles and
 * from all primary mcells, also of files whose tag is lost.  Then the blocks
 * with a kind are written.
 */

#include <sys/stat.h>
#include <sys/types.h>

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_validate.h"

#include "advfs_dom.h"
#include "advfs_jrnl.h"
#include "advfs_metadump.h"

/* Kinds of blocks.  Of several the highest counts. */
enum {
	K_NONE, K_TARGET, K_DIR, K_LOG, K_SBM, K_TAGDIR, K_BMT, K_SUPER,
	K_MASK = 0x7f,
	K_DATA = 0x80		/* also part of a regular file */
};

struct md {
	advfs_dom_t	*dom;
	FILE		*log;
	bool		 scramble;
	uint8_t		 key[16];
	uint8_t		**kind;		/* of each block of each volume */
	uint32_t	 nleft;		/* pages that were left out */
	uint32_t	 nbad;
};

/* ---- Names ------------------------------------------------------------- */

static uint64_t
rotl(uint64_t x, unsigned int n)
{
	return x << n | x >> (64U - n);
}

static void
sip_round(uint64_t v[4])
{
	v[0] += v[1]; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32);
	v[2] += v[3]; v[3] = rotl(v[3], 16) ^ v[2];
	v[0] += v[3]; v[3] = rotl(v[3], 21) ^ v[0];
	v[2] += v[1]; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32);
}

/* SipHash-2-4: without the key nobody can try which name it was */
static uint64_t
sip(const uint8_t key[16], const uint8_t *p, size_t len)
{
	uint64_t k0 = 0, k1 = 0, m, v[4];
	size_t i, k;

	for (i = 0; i < 8U; i++) {
		k0 |= (uint64_t)key[i] << 8U * i;
		k1 |= (uint64_t)key[8U + i] << 8U * i;
	}
	v[0] = k0 ^ 0x736f6d6570736575ULL;
	v[1] = k1 ^ 0x646f72616e646f6dULL;
	v[2] = k0 ^ 0x6c7967656e657261ULL;
	v[3] = k1 ^ 0x7465646279746573ULL;
	for (i = 0; i <= len / 8U; i++) {
		m = i == len / 8U ? (uint64_t)(len & 0xffU) << 56 : 0;
		for (k = 0; k < 8U && i * 8U + k < len; k++)
			m |= (uint64_t)p[i * 8U + k] << 8U * k;
		v[3] ^= m;
		sip_round(v);
		sip_round(v);
		v[0] ^= m;
	}
	v[2] ^= 0xff;
	for (i = 0; i < 4U; i++)
		sip_round(v);
	return v[0] ^ v[1] ^ v[2] ^ v[3];
}

/* Another character of the same class.  Dots stay, so that no name turns into
 * "." or "..", and so do the characters that no name can have. */
static uint8_t
turn(uint8_t c, uint64_t by)
{
	static const char abc[] = "abcdefghijklmnopqrstuvwxyz"
	    "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_";
	static const char sign[] = " !\"#$%&'()*+,:;<=>?@[\\]^`{|}~";
	const char *at;

	if (c == '\0' || c == '/' || c == '.')
		return c;
	if (c >= 0x80U)
		return (uint8_t)(0x80U + (c - 0x80U + by % 0x80U) % 0x80U);
	at = strchr(abc, c);
	if (at != NULL)
		return (uint8_t)abc[((size_t)(at - abc) + by % 64U) % 64U];
	at = strchr(sign, c);
	if (at != NULL)
		return (uint8_t)sign[((size_t)(at - sign) +
		    by % (sizeof(sign) - 1U)) % (sizeof(sign) - 1U)];
	/* 1 to 31 and 127 */
	c = c == 127U ? 31U : (uint8_t)(c - 1U);
	c = (uint8_t)((c + by % 32U) % 32U);
	return c == 31U ? 127U : (uint8_t)(c + 1U);
}

/*
 * Each character is turned by a hash of those in front of it, and then of
 * those behind it.  Both can be undone with the key, so two names of the same
 * length are never the same afterwards.
 */
static void
scramble(const struct md *md, uint8_t *name, size_t len)
{
	size_t i;

	if ((len == 10U && memcmp(name, "lost+found", len) == 0) || len == 0)
		return;
	for (i = len; i-- > 0;)
		name[i] = turn(name[i], sip(md->key, name, i) + len);
	for (i = 0; i < len; i++)
		name[i] = turn(name[i], sip(md->key, name + i + 1U,
		    len - i - 1U) + len);
}

/* ---- Pages ------------------------------------------------------------- */

/* Zeros instead of what was deleted, and other names */
static void
dir_page(const struct md *md, uint8_t *pg)
{
	uint32_t off, n, tag;
	advfs_dirent_t de;
	int kind;

	for (off = 0; off < ADVFS_DIR_USABLE_SZ; off += de.size) {
		kind = advfs_dirent_decode(pg, off, &de);
		if (kind == -1) {
			n = off + 8U;
			if (n < ADVFS_DIR_USABLE_SZ)
				memset(pg + n, 0, ADVFS_DIR_USABLE_SZ - n);
			return;
		}
		if (kind != 1) {
			memset(pg + off + 8U, 0, de.size - 8U);
			continue;
		}
		n = de.namelen;
		tag = (uint32_t)ADVFS_DIR_ENTRY_TAG_OFF(n);
		scramble(md, pg + off + 8U, n);
		memset(pg + off + 8U + n, 0, tag - 8U - n);
		tag += (uint32_t)sizeof(advfs_tag_t);
		memset(pg + off + tag, 0, de.size - tag);
	}
}

/* Whether a page can be one of a directory */
static bool
dir_ok(const uint8_t *pg)
{
	advfs_dir_block_t end;
	advfs_dirent_t de;

	memcpy(&end, pg + ADVFS_DIR_BLOCK_OFF, sizeof(end));
	return advfs_dir_block_validate(&end) == ADVFS_E_OK &&
	    advfs_dirent_decode(pg, 0, &de) != -1;
}

static void
target_page(const struct md *md, uint8_t *pg)
{
	uint32_t at, n;

	for (at = 0; at < ADVFS_PGSZ && pg[at] != '\0'; at += n + 1U) {
		for (n = 0; at + n < ADVFS_PGSZ && pg[at + n] != '\0' &&
		    pg[at + n] != '/'; n++)
			;
		scramble(md, pg + at, n);
		if (at + n >= ADVFS_PGSZ || pg[at + n] == '\0') {
			memset(pg + at + n, 0, ADVFS_PGSZ - at - n);
			return;
		}
	}
	memset(pg + (at < ADVFS_PGSZ ? at : ADVFS_PGSZ), 0,
	    at < ADVFS_PGSZ ? ADVFS_PGSZ - at : 0);
}

/* The first record of an extended attribute.  The rest of a long value is in
 * data records. */
static void
prop_head(const struct md *md, uint8_t *rec, uint32_t len)
{
	static const char user[] = "user.", acl[] = "system.posix_acl_",
	    sec[] = "security.";
	const uint32_t room = len - (uint32_t)sizeof(advfs_pl_head_t);
	uint8_t *name = rec + sizeof(advfs_pl_head_t);
	advfs_pl_head_t h;
	uint32_t n;

	memcpy(&h, rec, sizeof(h));
	n = ADVFS_R32(h.namelen);
	if (n > room)
		n = room;
	while (n > 0 && name[n - 1U] == '\0')
		n--;
	/* An ACL has only numbers */
	if (n >= sizeof(acl) - 1U && memcmp(name, acl, sizeof(acl) - 1U) == 0)
		return;
	memset(name + n, 0, room - n);
	if (n >= sizeof(sec) - 1U && memcmp(name, sec, sizeof(sec) - 1U) == 0)
		return;
	if (n >= sizeof(user) - 1U &&
	    memcmp(name, user, sizeof(user) - 1U) == 0) {
		name += sizeof(user) - 1U;
		n -= (uint32_t)sizeof(user) - 1U;
	}
	scramble(md, name, n);
}

static void
mcell(const struct md *md, advfs_mcell_t *mc)
{
	uint32_t off = 0, len;
	advfs_mcell_rec_t hdr;
	uint8_t *rec;

	while (mc->tag.num != 0 && off + sizeof(hdr) <= ADVFS_BSC_R_SZ) {
		memcpy(&hdr, mc->bsMR0 + off, sizeof(hdr));
		if (hdr.type == ADVFS_BSR_NIL || hdr.bCnt < sizeof(hdr) ||
		    hdr.bCnt > ADVFS_BSC_R_SZ - off) {
			off += (uint32_t)sizeof(hdr);	/* it can be damaged */
			break;
		}
		rec = mc->bsMR0 + off + sizeof(hdr);
		len = hdr.bCnt - (uint32_t)sizeof(hdr);
		switch (hdr.type) {
		case ADVFS_BSR_XTNTS:
		case ADVFS_BSR_ATTR:
		case ADVFS_BSR_VD_ATTR:
		case ADVFS_BSR_DMN_ATTR:
		case ADVFS_BSR_XTRA_XTNTS:
		case ADVFS_BSR_DMN_MATTR:
		case ADVFS_BMTR_FS_STAT:
			break;
		case ADVFS_BSR_BFS_ATTR:
			if (len >= sizeof(advfs_fileset_entry_t)) {
				rec += offsetof(advfs_fileset_entry_t, setName);
				for (len = 0; len < ADVFS_BFS_NAME_SZ &&
				    rec[len] != '\0'; len++)
					;
				if (len != 7U || memcmp(rec, "default", 7) != 0)
					scramble(md, rec, len);
				break;
			}
			memset(rec, 0, len);
			break;
		case ADVFS_BSR_PROPLIST_HEAD:
			if (len >= sizeof(advfs_pl_head_t))
				prop_head(md, rec, len);
			else
				memset(rec, 0, len);
			break;
		case ADVFS_BSR_PROPLIST_DATA:
			if (len > sizeof(advfs_pl_data_t))
				memset(rec + sizeof(advfs_pl_data_t), 0,
				    len - sizeof(advfs_pl_data_t));
			break;
		default:
			memset(rec, 0, len);
			break;
		}
		len = hdr.bCnt;
		off += (len + 3U) & ~3U;
		if (off <= ADVFS_BSC_R_SZ)
			memset(mc->bsMR0 + off - ((0U - len) & 3U), 0,
			    (0U - len) & 3U);
	}
	if (off < ADVFS_BSC_R_SZ)
		memset(mc->bsMR0 + off, 0, ADVFS_BSC_R_SZ - off);
}

/* Whether a page looks like its kind.  If not, a damaged map can have led to
 * the data of a file. */
static bool
page_ok(uint32_t kind, const uint8_t *pg)
{
	static const uint8_t zero[ADVFS_PGSZ];
	const advfs_tdir_pg_t *td = (const void *)pg;
	uint32_t magic;

	if (kind & K_DATA)
		return false;
	switch (kind) {
	case K_BMT:
		return advfs_bmt_page_validate((const void *)pg) ==
		    ADVFS_E_OK;
	case K_TAGDIR:
		return advfs_tdir_pg_hdr_validate(&td->tpPgHdr) == ADVFS_E_OK;
	case K_SUPER:
		memcpy(&magic, pg + MSFS_MAGIC_OFFSET, sizeof(magic));
		return ADVFS_R32(magic) == MSFS_MAGIC;
	case K_DIR:
		return dir_ok(pg);
	case K_LOG:
		return advfs_log_header_validate((const void *)pg) ==
		    ADVFS_E_OK || memcmp(pg, zero, sizeof(zero)) == 0;
	default:
		return true;		/* nothing to check it by */
	}
}

/* Take the names out of a page */
static void
page_scramble(const struct md *md, uint32_t kind, uint8_t *pg)
{
	advfs_bmt_page_t *bmt = (void *)pg;
	uint32_t i;

	if (kind == K_BMT) {
		for (i = 0; i < ADVFS_BSPG_CELLS; i++)
			mcell(md, &bmt->bsMCA[i]);
	} else if (kind == K_DIR) {
		dir_page(md, pg);
	} else if (kind == K_TARGET) {
		target_page(md, pg);
	}
}

/* ---- Blocks ------------------------------------------------------------ */

static void
mark(struct md *md, uint32_t vd, uint32_t blk, uint32_t cnt, uint32_t kind)
{
	const advfs_volume_t *v = advfs_dom_vol(md->dom, vd);
	uint8_t *k;

	if (v == NULL || blk >= v->pgs)
		return;
	if (cnt > v->pgs - blk)
		cnt = v->pgs - blk;
	for (k = md->kind[v - md->dom->vol] + blk; cnt > 0; cnt--, k++) {
		if (kind == K_DATA)
			*k |= K_DATA;
		else if ((*k & K_MASK) < kind)
			*k = (uint8_t)((*k & K_DATA) | kind);
	}
}

static void
mark_map(struct md *md, const advfs_map_t *map, uint32_t kind)
{
	uint32_t i;

	for (i = 0; i < map->nrun; i++) {
		if (map->run[i].blk != ADVFS_XTNT_TERM)
			mark(md, map->run[i].vd, map->run[i].blk,
			    map->run[i].cnt, kind);
	}
}

static void
mark_file(struct md *md, const advfs_cell_ref_t *c)
{
	uint8_t page[ADVFS_PGSZ];
	advfs_file_t f;
	uint32_t vd, blk, type;

	if (advfs_file_open_cell(md->dom, c, &f) != ADVFS_E_OK)
		return;
	type = f.has_attr ? f.attr.mode & S_IFMT : 0;
	if (type == S_IFDIR) {
		mark_map(md, &f.map, K_DIR);
	} else if (type == S_IFLNK) {
		if (advfs_map_find(&f.map, 0, &vd, &blk))
			mark(md, vd, blk, 1, K_TARGET);
	} else if (type == 0 && advfs_map_find(&f.map, 0, &vd, &blk) &&
	    advfs_dom_read(md->dom, vd, blk, page) == ADVFS_E_OK &&
	    dir_ok(page)) {
		mark_map(md, &f.map, K_DIR);
	} else {
		mark_map(md, &f.map, K_DATA);
	}
	advfs_file_close(&f);
}

static void
mark_all(struct md *md)
{
	static const uint8_t kinds[ADVFS_NRSV] = {
		[ADVFS_RSV_RBMT] = K_BMT, [ADVFS_RSV_SBM] = K_SBM,
		[ADVFS_RSV_TAGDIR] = K_TAGDIR, [ADVFS_RSV_LOG] = K_LOG,
		[ADVFS_RSV_BMT] = K_BMT,
	};
	advfs_bmt_page_t pg;
	advfs_cell_ref_t c;
	uint32_t i, k;

	for (i = 0; i < md->dom->nvol; i++) {
		const advfs_volume_t *v = &md->dom->vol[i];

		mark(md, v->vd, MSFS_FAKE_SB_BLK, 1, K_SUPER);
		mark(md, v->vd, MSFS_RESERVED_BLKS, 1, K_BMT);
		for (k = 0; k < ADVFS_NRSV; k++) {
			if (kinds[k] != K_NONE)
				mark_map(md, &v->rsv[k], kinds[k]);
		}
		c.vd = v->vd;
		for (c.page = 0; c.page < v->rsv[ADVFS_RSV_BMT].npages;
		    c.page++) {
			if (advfs_rsv_read(md->dom, c.vd, ADVFS_RSV_BMT,
			    c.page, &pg) != ADVFS_E_OK)
				continue;	/* reported later */
			for (c.cell = 0; c.cell < ADVFS_BSPG_CELLS; c.cell++) {
				const advfs_mcell_t *mc = &pg.bsMCA[c.cell];

				if (mc->tag.num != 0 && mc->linkSegment == 0 &&
				    ADVFS_R32(mc->tag.num) !=
				    ADVFS_TAG_FILESET)
					mark_file(md, &c);
			}
		}
	}
}

static int
write_page(int fd, uint32_t blk, const uint8_t *pg)
{
	size_t done = 0;
	ssize_t n;

	while (done < ADVFS_PGSZ) {
		n = pwrite(fd, pg + done, ADVFS_PGSZ - done,
		    (off_t)blk * ADVFS_PGSZ + (off_t)done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

static int
write_vol(struct md *md, uint32_t i, const char *out)
{
	const advfs_volume_t *v = &md->dom->vol[i];
	uint8_t page[ADVFS_PGSZ];
	uint32_t blk, kind, npages = 0;
	bool made;
	int fd, rc;

	fd = open(out, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	made = fd >= 0;
	if (!made)
		goto error;
	if (ftruncate(fd, (off_t)v->dev_pgs * ADVFS_PGSZ) != 0)
		goto error;
	for (blk = 0; blk < v->pgs; blk++) {
		kind = md->kind[i][blk];
		if ((kind & K_MASK) == K_NONE ||
		    (md->scramble && (kind & K_MASK) == K_LOG))
			continue;
		rc = advfs_dom_read(md->dom, v->vd, blk, page);
		if (rc != ADVFS_E_OK) {
			fprintf(md->log, "Volume %u, block %u cannot be "
			    "read.\n", v->vd, blk);
			md->nbad++;
			continue;
		}
		if (!page_ok(kind, page)) {
			md->nleft++;
			continue;
		}
		if (md->scramble)
			page_scramble(md, kind, page);
		if (write_page(fd, blk, page) != 0)
			goto error;
		npages++;
	}
	if (fsync(fd) != 0)
		goto error;
	rc = close(fd);
	fd = -1;
	if (rc != 0)
		goto error;
	fprintf(md->log, "%s: volume %u, %u of %u blocks\n", out, v->vd,
	    npages, v->pgs);
	return ADVFS_E_OK;
error:
	fprintf(stderr, "%s: %s\n", out, strerror(errno));
	if (fd >= 0)
		close(fd);
	if (made)
		unlink(out);
	return ADVFS_E_IO;
}

/* The changes in the journal, because it will be empty */
static void
replay(struct md *md)
{
	advfs_replay_t rr;
	advfs_jrnl_t j;
	int rc;

	memset(&rr, 0, sizeof(rr));
	rc = advfs_jrnl_load(md->dom, &j, false);
	if (rc == ADVFS_E_OK && !j.clean) {
		rc = advfs_jrnl_replay(md->dom, &j, 0, &rr, md->log);
		if (rc != ADVFS_E_OK && !rr.rest) {
			advfs_dom_discard(md->dom);
			advfs_dom_load(md->dom);
		}
	}
	if (j.njunk > 0) {
		fprintf(md->log, "%u of %u pages of the journal are "
		    "damaged.\n", j.njunk, j.npages);
		md->nbad++;
	}
	advfs_jrnl_free(&j);
	if (rc != ADVFS_E_OK || rr.nfail > 0) {
		fprintf(md->log, "The journal cannot be used%s, and it is "
		    "left out.\n", rc == ADVFS_E_OK || rr.rest ?
		    " completely" : "");
		md->nbad++;
	}
}

static int
get_key(uint8_t key[16])
{
	const int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	const ssize_t n = fd < 0 ? -1 : read(fd, key, 16);

	if (fd >= 0)
		close(fd);
	if (n == 16)
		return ADVFS_E_OK;
	fprintf(stderr, "/dev/urandom cannot be read\n");
	return ADVFS_E_IO;
}

int
advfs_metadump(advfs_dom_t *dom, char *const out[], bool scrambled, FILE *log)
{
	struct md md;
	uint32_t i;
	int rc = ADVFS_E_OK;

	memset(&md, 0, sizeof(md));
	md.dom = dom;
	md.log = log;
	md.scramble = scrambled;
	if (!advfs_dom_complete(dom)) {
		fprintf(log, "A volume of the domain is missing.\n");
		md.nbad++;
	}
	if (scrambled) {
		rc = get_key(md.key);
		if (rc != ADVFS_E_OK)
			return rc;
		replay(&md);
	}
	md.kind = calloc(dom->nvol, sizeof(*md.kind));
	for (i = 0; md.kind != NULL && i < dom->nvol; i++) {
		md.kind[i] = calloc((size_t)dom->vol[i].pgs + 1U, 1);
		if (md.kind[i] == NULL)
			rc = ADVFS_E_NOMEM;
	}
	if (md.kind == NULL || rc != ADVFS_E_OK) {
		fprintf(stderr, "not enough memory\n");
		rc = ADVFS_E_NOMEM;
		goto out;
	}
	mark_all(&md);
	for (i = 0; i < dom->nvol && rc == ADVFS_E_OK; i++)
		rc = write_vol(&md, i, out[i]);
	/* Only the ones made here: the last one has removed its own */
	for (i = rc == ADVFS_E_OK ? 0 : i - 1U; i-- > 0;)
		unlink(out[i]);
	if (md.nleft > 0)
		fprintf(log, "%u blocks of metadata do not look like that, "
		    "and are left out.\n", md.nleft);
	if (rc == ADVFS_E_OK && md.nleft + md.nbad > 0)
		rc = ADVFS_E_CORRUPT;
out:
	for (i = 0; md.kind != NULL && i < dom->nvol; i++)
		free(md.kind[i]);
	free(md.kind);
	advfs_dom_discard(dom);
	advfs_dom_load(dom);
	return rc;
}
