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
	K_MASK = 0x3f,
	K_BAD = 0x40,		/* does not look like a K_TAGDIR */
	K_DATA = 0x80		/* also part of a regular file */
};

/*
 * Nothing in a page of the storage bitmap says that it is one, so it is
 * compared with the blocks that are known to be in use.  Lost files make long
 * runs of wrong bits, but only few words that are neither all 0 nor all 1.
 */
#define SBM_WRONG_MAX	16U

#define TARGET_MAX	4096U	/* a symlink and its NUL: PATH_MAX of Linux */

/* A word of a storage bitmap page, and what it should be */
struct fix {
	uint32_t	 vol, blk;	/* the page is block blk of dom->vol[] */
	uint32_t	 word, val;
};

/* A page of a storage bitmap that was checked: this is what is copied */
#define SBM_HASH	1024U

struct sbm {
	struct sbm	*next;
	uint32_t	 vol, blk;	/* it is block blk of dom->vol[vol] */
	advfs_sbm_page_t pg;
};

struct md {
	advfs_dom_t	*dom;
	FILE		*log;
	bool		 scramble;
	uint8_t		 key[16];
	uint8_t		**kind;		/* of each block of each volume */
	struct sbm	*sbm[SBM_HASH];
	struct fix	*fix;		/* what is wrong in the bitmaps */
	size_t		 nfix, fix_alloc;
	uint32_t	 nleft;		/* pages that were left out */
	uint32_t	 nword;		/* words of a bitmap that were changed */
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
 * data records.  The lengths in it can be damaged, so a name ends at its first
 * NUL, and only the value of an ACL stays, which has only numbers. */
static void
prop_head(const struct md *md, uint8_t *rec, uint32_t len)
{
	static const char *const plain[] = { "user.", "security." };
	static const char *const acl[] = { "system.posix_acl_access",
	    "system.posix_acl_default" };
	const uint32_t room = len - (uint32_t)sizeof(advfs_pl_head_t);
	uint8_t *name = rec + sizeof(advfs_pl_head_t);
	advfs_pl_head_t h;
	uint32_t n, max, val, i;
	size_t k;

	memcpy(&h, rec, sizeof(h));
	max = ADVFS_R32(h.namelen);
	if (max > room)
		max = room;
	for (n = 0; n < max && name[n] != '\0'; n++)
		;
	for (i = 0; i < 2U; i++) {
		k = strlen(acl[i]);
		if (n != k || memcmp(name, acl[i], k) != 0)
			continue;
		val = (n + 8U) & ~7U;
		if (val > room)
			val = room;
		memset(name + n, 0, val - n);
		if (ADVFS_R32(h.valuelen) < room - val) {
			val += ADVFS_R32(h.valuelen);
			memset(name + val, 0, room - val);
		}
		return;
	}
	memset(name + n, 0, room - n);
	for (i = 0; i < sizeof(plain) / sizeof(plain[0]); i++) {
		k = strlen(plain[i]);
		if (n >= k && memcmp(name, plain[i], k) == 0) {
			name += k;
			n -= (uint32_t)k;
			break;
		}
	}
	scramble(md, name, n);
}

/* The size of a record that has only numbers, or 0 */
static uint32_t
rec_size(uint32_t type)
{
	switch (type) {
	case ADVFS_BSR_XTNTS:
		return (uint32_t)sizeof(advfs_extent_rec_t);
	case ADVFS_BSR_VD_ATTR:
		return (uint32_t)sizeof(advfs_vol_attr_t);
	case ADVFS_BSR_DMN_ATTR:
		return (uint32_t)sizeof(advfs_domain_attr_t);
	case ADVFS_BSR_XTRA_XTNTS:
		return (uint32_t)sizeof(advfs_xtra_xt_t);
	case ADVFS_BSR_DMN_MATTR:
		return (uint32_t)sizeof(advfs_domain_mattr_t);
	case ADVFS_BMTR_FS_STAT:
		return (uint32_t)sizeof(advfs_fs_stat_t);
	default:
		return 0;
	}
}

static void
mcell(const struct md *md, advfs_mcell_t *mc)
{
	uint32_t off = 0, len, n;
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
		case ADVFS_BSR_BFS_ATTR:
			if (len >= sizeof(advfs_fileset_entry_t)) {
				rec += offsetof(advfs_fileset_entry_t, setName);
				for (len = 0; len < ADVFS_BFS_NAME_SZ &&
				    rec[len] != '\0'; len++)
					;
				memset(rec + len, 0, ADVFS_BFS_NAME_SZ - len);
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
			/* What is behind the numbers can be anything */
			n = rec_size(hdr.type);
			if (n > len)
				n = 0;
			memset(rec + n, 0, len - n);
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

	/* These can have pages that were never used */
	if (((kind & K_MASK) == K_SBM || (kind & K_MASK) == K_TAGDIR ||
	    (kind & K_MASK) == K_LOG) && memcmp(pg, zero, sizeof(zero)) == 0)
		return true;
	if (kind & K_DATA)
		return false;
	if ((kind & K_BAD) && (kind & K_MASK) == K_TAGDIR)
		return false;
	switch (kind & K_MASK) {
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
		    ADVFS_E_OK;
	default:
		return true;		/* checked when it was marked */
	}
}

/* The superblock without what is between and behind its parts */
static void
super_page(uint8_t *pg, uint32_t vd)
{
	const uint32_t max = (MSFS_MAGIC_OFFSET - ADVFS_VOL_MEMBER_TBL_OFF) /
	    (uint32_t)sizeof(advfs_vol_member_t);
	uint32_t i, off = ADVFS_VOL_MEMBER_TBL_OFF, num;

	/* The first volume has all of them, the others only their own */
	for (i = 0; i < max; i++, off += (uint32_t)sizeof(advfs_vol_member_t)) {
		memcpy(&num, pg + off, sizeof(num));
		if (ADVFS_R32(num) != (i == 0 ? vd : i + 1U))
			memset(pg + off, 0, sizeof(advfs_vol_member_t));
	}
	memset(pg + off, 0, MSFS_MAGIC_OFFSET - off);
	off = MSFS_MAGIC_OFFSET + 4U;
	memset(pg + off, 0, ADVFS_PGSZ - off);
}

/* Slots that are not in use only have a sequence number and the next one */
static void
tagdir_page(uint8_t *pg)
{
	advfs_tdir_pg_t *td = (void *)pg;
	uint32_t i;

	td->tpPgHdr._pad = 0;
	i = ADVFS_R32(td->tpPgHdr.currPage) == 0 ? 1 : 0;	/* the anchor */
	for (; i < ADVFS_TD_TAGS_PG; i++) {
		if (ADVFS_R16(td->tMapA[i].u.inuse.seqNo) & ADVFS_TD_IN_USE)
			continue;
		td->tMapA[i].u.free_slot._pad = 0;
		if (ADVFS_R32(td->tMapA[i].u.free_slot.nextFreeMap) >
		    ADVFS_TD_TAGS_PG)
			td->tMapA[i].u.free_slot.nextFreeMap = 0;
	}
}

/* Take the names out of a page */
static void
page_scramble(const struct md *md, uint32_t vd, uint32_t kind, uint8_t *pg)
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
	} else if (kind == K_TAGDIR) {
		tagdir_page(pg);
	} else if (kind == K_SUPER) {
		super_page(pg, vd);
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
		if (kind == K_DATA || kind == K_BAD)
			*k |= (uint8_t)kind;
		else if ((*k & K_MASK) < kind)
			*k = (uint8_t)((*k & ~K_MASK) | kind);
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

/* The pages of the tag directory, which have their number */
static void
mark_tagdir(struct md *md, const advfs_map_t *map)
{
	uint8_t page[ADVFS_PGSZ];
	const advfs_tdir_pg_t *td = (const void *)page;
	const advfs_run_t *r;
	uint32_t i, k;

	mark_map(md, map, K_TAGDIR);
	for (i = 0; i < map->nrun; i++) {
		r = &map->run[i];
		for (k = 0; k < r->cnt && r->blk != ADVFS_XTNT_TERM; k++) {
			if (advfs_dom_read(md->dom, r->vd, r->blk + k, page) ==
			    ADVFS_E_OK && ADVFS_R32(td->tpPgHdr.currPage) !=
			    r->page + k)
				mark(md, r->vd, r->blk + k, 1, K_BAD);
		}
	}
}

/* Whether mkfs could set block b of a volume aside, although nothing uses it.
 * advfs_check() takes the same ones for allocated. */
static bool
set_aside(const advfs_volume_t *v, uint64_t b)
{
	const advfs_map_t *td = &v->rsv[ADVFS_RSV_TAGDIR];
	const advfs_map_t *sbm = &v->rsv[ADVFS_RSV_SBM];

	return v->vd == 1 &&
	    ((td->nrun > 0 && b < (uint64_t)td->run[0].blk + 32U) ||
	    (b >= sbm->run[0].blk &&
	    b < sbm->run[0].blk + (uint64_t)sbm->npages * 16U));
}

/*
 * Whether word w of a bitmap, for the 32 blocks from b, can be right by the
 * kinds of the blocks.  *val is what it should be.  Words that are all 0 or all
 * 1 tell nothing of the content of a file, and are kept as damage.
 */
static bool
sbm_word(const advfs_volume_t *v, const uint8_t *kind, uint64_t b, uint32_t w,
    uint32_t *val)
{
	uint32_t k, used = 0, aside = 0, behind = 0;
	bool ok;

	for (k = 0; k < 32U; k++) {
		if (b + k >= v->pgs)
			behind |= 1U << k;
		else if (b + k <= MSFS_RESERVED_BLKS ||
		    (kind[b + k] & (K_MASK | K_DATA)) != 0)
			used |= 1U << k;
		else if (set_aside(v, b + k))
			aside |= 1U << k;
	}
	ok = (w & ~(aside | behind)) == used &&
	    ((w & aside) == 0 || (w & aside) == aside) &&
	    ((w & behind) == 0 || (w & behind) == behind);
	*val = used | aside;
	return ok || w == 0 || w == UINT32_MAX;
}

/* Look at page idx of the bitmap of dom->vol[i], in block blk of dom->vol[at].
 * Whether it can be one.  What is wrong in it goes to md->fix. */
static int
sbm_check(struct md *md, uint32_t i, uint32_t idx, uint32_t at, uint32_t blk,
    const advfs_sbm_page_t *pg, bool *ok)
{
	const advfs_volume_t *v = &md->dom->vol[i];
	const uint64_t first = (uint64_t)idx * ADVFS_SBM_BITS;
	const size_t nfix = md->nfix;
	uint32_t w, val, n = 0;
	struct fix *fix;

	for (w = 0; w < ADVFS_SBM_WORDS; w++) {
		if (sbm_word(v, md->kind[i], first + (uint64_t)w * 32U,
		    ADVFS_R32(pg->map[w]), &val))
			continue;
		if (++n > SBM_WRONG_MAX)
			break;
		if (md->nfix == md->fix_alloc) {
			fix = realloc(md->fix, (md->fix_alloc + 64U) *
			    sizeof(*fix));
			if (fix == NULL) {
				fprintf(stderr, "not enough memory\n");
				return ADVFS_E_NOMEM;
			}
			md->fix = fix;
			md->fix_alloc += 64U;
		}
		fix = &md->fix[md->nfix++];
		fix->vol = at;
		fix->blk = blk;
		fix->word = w;
		fix->val = val;
	}
	*ok = n <= SBM_WRONG_MAX;
	if (!*ok)
		md->nfix = nfix;
	return ADVFS_E_OK;
}

/* Put the words right that can be anything, and the header */
static void
sbm_page(struct md *md, uint32_t vol, uint32_t blk, advfs_sbm_page_t *pg)
{
	uint32_t i, xor_val = 0;
	size_t k;

	for (k = 0; k < md->nfix; k++) {
		if (md->fix[k].vol != vol || md->fix[k].blk != blk)
			continue;
		pg->map[md->fix[k].word] = ADVFS_W32(md->fix[k].val);
		md->nword++;
	}
	for (i = 0; i < ADVFS_SBM_WORDS; i++)
		xor_val ^= pg->map[i];
	pg->lgSqNm = 0;
	pg->xor_val = xor_val;
}

/* The checked page in block blk of dom->vol[vol], or NULL */
static const advfs_sbm_page_t *
sbm_find(const struct md *md, uint32_t vol, uint32_t blk)
{
	const struct sbm *s;

	for (s = md->sbm[blk % SBM_HASH]; s != NULL; s = s->next) {
		if (s->vol == vol && s->blk == blk)
			return &s->pg;
	}
	return NULL;
}

static int
sbm_keep(struct md *md, uint32_t vol, uint32_t blk, const advfs_sbm_page_t *pg)
{
	struct sbm *s;

	if (sbm_find(md, vol, blk) != NULL)
		return ADVFS_E_OK;
	s = malloc(sizeof(*s));
	if (s == NULL) {
		fprintf(stderr, "not enough memory\n");
		return ADVFS_E_NOMEM;
	}
	s->vol = vol;
	s->blk = blk;
	s->pg = *pg;
	s->next = md->sbm[blk % SBM_HASH];
	md->sbm[blk % SBM_HASH] = s;
	return ADVFS_E_OK;
}

/* The pages of the storage bitmaps, when all other blocks are marked */
static int
mark_sbm(struct md *md)
{
	const advfs_volume_t *v, *at;
	const advfs_run_t *r;
	advfs_sbm_page_t pg;
	uint32_t i, j, k;
	bool ok;
	int rc;

	for (i = 0; i < md->dom->nvol; i++) {
		v = &md->dom->vol[i];
		for (j = 0; j < v->rsv[ADVFS_RSV_SBM].nrun; j++) {
			r = &v->rsv[ADVFS_RSV_SBM].run[j];
			at = advfs_dom_vol(md->dom, r->vd);
			for (k = 0; k < r->cnt && r->blk != ADVFS_XTNT_TERM &&
			    at != NULL; k++) {
				if (advfs_dom_read(md->dom, r->vd, r->blk + k,
				    &pg) != ADVFS_E_OK)
					continue;	/* reported later */
				rc = sbm_check(md, i, r->page + k,
				    (uint32_t)(at - md->dom->vol), r->blk + k,
				    &pg, &ok);
				/* Zeros are right too, so a wrong map can
				 * lead to any number of such pages */
				if (rc == ADVFS_E_OK && ok && r->page + k <=
				    (v->pgs - 1U) / ADVFS_SBM_BITS)
					rc = sbm_keep(md, (uint32_t)(at -
					    md->dom->vol), r->blk + k, &pg);
				if (rc != ADVFS_E_OK)
					return rc;
			}
		}
	}
	return ADVFS_E_OK;
}

/* Whether a file is a symlink as the module writes it: one page with the
 * target, and zeros behind it.  The type can be damaged, and a small file looks
 * the same.  But most have lines. */
static bool
target_ok(const struct md *md, const advfs_file_t *f, uint32_t *vd,
    uint32_t *blk)
{
	uint8_t page[ADVFS_PGSZ];
	uint32_t i, n;

	if ((f->attr.mode & 07777U) != 0777U ||
	    f->attr.size == 0 || f->attr.size >= TARGET_MAX ||
	    f->map.npages != 1 || !advfs_map_find(&f->map, 0, vd, blk) ||
	    advfs_dom_read(md->dom, *vd, *blk, page) != ADVFS_E_OK)
		return false;
	n = (uint32_t)f->attr.size;
	for (i = 0; i < ADVFS_PGSZ; i++) {
		if (i < n ? page[i] < ' ' || page[i] == 127 : page[i] != 0)
			return false;
	}
	return true;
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
		if (target_ok(md, &f, &vd, &blk)) {
			mark(md, vd, blk, 1, K_TARGET);
		} else if (f.map.nblks > 0) {
			mark_map(md, &f.map, K_DATA);
			md->nleft++;
		}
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
			if (k == ADVFS_RSV_TAGDIR)
				mark_tagdir(md, &v->rsv[k]);
			else if (kinds[k] != K_NONE)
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

/*
 * The blocks that are marked now, and the bitmap as it will be with the changes
 * in the journal.  Before them it does not agree with the maps, and can be
 * anything, so with -n too it is copied with them.  The replay of the copied
 * journal makes the same changes once more.
 */
static int
mark_blocks(struct md *md)
{
	advfs_replay_t rr;
	advfs_jrnl_t j;
	uint32_t i;
	FILE *null;
	int rc;

	if (!md->scramble) {
		null = fopen("/dev/null", "w");
		if (null == NULL) {
			fprintf(stderr, "/dev/null: %s\n", strerror(errno));
			return ADVFS_E_IO;
		}
		memset(&rr, 0, sizeof(rr));
		if (advfs_jrnl_load(md->dom, &j, false) == ADVFS_E_OK &&
		    !j.clean && advfs_jrnl_replay(md->dom, &j, 0, &rr, null) !=
		    ADVFS_E_OK && !rr.rest)
			advfs_dom_discard(md->dom);
		advfs_jrnl_free(&j);
		fclose(null);
		advfs_dom_load(md->dom);
	}
	mark_all(md);
	rc = mark_sbm(md);
	if (rc != ADVFS_E_OK || md->scramble)
		return rc;
	for (i = 0; i < md->dom->nvol; i++)
		memset(md->kind[i], 0, md->dom->vol[i].pgs);
	md->nleft = 0;
	advfs_dom_discard(md->dom);
	advfs_dom_load(md->dom);
	mark_all(md);
	return ADVFS_E_OK;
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
	const advfs_sbm_page_t *sbm;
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
		sbm = (kind & K_MASK) == K_SBM ? sbm_find(md, i, blk) : NULL;
		if (!page_ok(kind, page) ||
		    ((kind & K_MASK) == K_SBM && sbm == NULL)) {
			md->nleft++;
			continue;
		}
		if (sbm != NULL) {
			memcpy(page, sbm, sizeof(page));
			sbm_page(md, i, blk, (void *)page);
		}
		if (md->scramble)
			page_scramble(md, v->vd, kind & K_MASK, page);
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
	struct sbm *next;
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
	rc = mark_blocks(&md);
	if (rc != ADVFS_E_OK)
		goto out;
	for (i = 0; i < dom->nvol && rc == ADVFS_E_OK; i++)
		rc = write_vol(&md, i, out[i]);
	/* Only the ones made here: the last one has removed its own */
	for (i = rc == ADVFS_E_OK ? 0 : i - 1U; i-- > 0;)
		unlink(out[i]);
	if (md.nleft > 0)
		fprintf(log, "%u blocks of metadata do not look like that, "
		    "and are left out.\n", md.nleft);
	if (md.nword > 0)
		fprintf(log, "%u words of the storage bitmap do not agree with "
		    "the blocks in use, and are changed.\n", md.nword);
	if (rc == ADVFS_E_OK && md.nleft + md.nword + md.nbad > 0)
		rc = ADVFS_E_CORRUPT;
out:
	for (i = 0; md.kind != NULL && i < dom->nvol; i++)
		free(md.kind[i]);
	free(md.kind);
	free(md.fix);
	for (i = 0; i < SBM_HASH; i++) {
		for (; md.sbm[i] != NULL; md.sbm[i] = next) {
			next = md.sbm[i]->next;
			free(md.sbm[i]);
		}
	}
	advfs_dom_discard(dom);
	advfs_dom_load(dom);
	return rc;
}
