/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_folder.c -- a block of a folder, and changes of its names
 *
 * Input: marks, the position, file and reuse counter of the block, the length of what
 * follows, the entries, then changes. What the input does not fill is one free entry.
 */

#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_folder.h"
#include "fuzz.h"

#define RAW		0x08U	/* not even the end of the block is repaired */
#define START		(sizeof(advfs5_blk_t) + sizeof(advfs5_folder_t))

static const uint8_t uuid[16] = { 5 };

static void
fill(uint8_t *blk, uint32_t bs, const uint8_t *p, size_t n, bool raw)
{
	advfs5_folder_t *f = (advfs5_folder_t *)(blk + sizeof(advfs5_blk_t));
	uint32_t off, len, largest = 0;

	memcpy(blk + START, p, n);
	if (raw)
		return;
	for (off = START; off + sizeof(advfs5_dirent_t) <= bs; off += len) {
		advfs5_dirent_t *e = (advfs5_dirent_t *)(blk + off);

		len = ADVFS_R16(e->len);
		if (len < sizeof(*e) || len % 8 || len > bs - off) {
			if (len == 0 || off >= START + n)
				len = bs - off;
			else
				break;
			e->len = ADVFS_W16((uint16_t)len);
		}
		if (!e->file && len > largest)
			largest = len;
	}
	f->largest = ADVFS_W16((uint16_t)largest);
}

static bool
is_dots(const advfs5_dirent_t *e, uint32_t n)
{
	return e->file && e->name_len == n && memcmp(e + 1, "..", n) == 0;
}

/* What the text says about a block */
static uint32_t
rules(const uint8_t *blk, uint32_t bs)
{
	const advfs5_blk_t *h = (const advfs5_blk_t *)blk;
	const advfs5_dirent_t *e = NULL;
	uint32_t n = 0, sum = START;

	for (; (e = advfs5_dirent_next(blk, bs, e)) != NULL; n++) {
		uint32_t len = ADVFS_R16(e->len);
		bool first = h->pos == 0 && n < 2;

		FUZZ_CHECK((const uint8_t *)e == blk + sum && len % 8 == 0);
		sum += len;
		FUZZ_CHECK(sum <= bs);
		if (!e->file) {
			FUZZ_CHECK(!first);
			continue;
		}
		FUZZ_CHECK(e->name_len && 16U + e->name_len <= len);
		FUZZ_CHECK(!memchr(e + 1, '/', e->name_len) &&
		    !memchr(e + 1, 0, e->name_len));
		FUZZ_CHECK(first ? is_dots(e, n + 1) :
		    !is_dots(e, 1) && !is_dots(e, 2));
	}
	FUZZ_CHECK(sum == bs);
	/* "The first block starts with the entries "." and ".."" */
	FUZZ_KNOWN(h->pos != 0 || n >= 2);
	return n;
}

static void
change(uint8_t *blk, uint32_t bs, struct fuzz_in *in, uint32_t n)
{
	uint8_t op = fuzz_u8(in), name[ADVFS5_NAME_MAX];
	uint32_t len = 1 + fuzz_u8(in) % ADVFS5_NAME_MAX, i, at;
	const advfs5_dirent_t *e = NULL;
	advfs5_dirent_t *w;

	if (op & 1) {
		for (i = fuzz_u8(in) % n; i != ~0U; i--)
			e = advfs5_dirent_next(blk, bs, e);
		if (!e->file || is_dots(e, 1) || is_dots(e, 2))
			return;
		w = (advfs5_dirent_t *)(blk + ((const uint8_t *)e - blk));
		if (op & 2)
			advfs5_folder_replace(w, 99, 7, ADVFS5_FT_REG);
		else
			advfs5_folder_remove(blk, bs, w);
		return;
	}
	for (i = 0; i < len; i++)
		name[i] = (uint8_t)('a' + (op >> 1) % 20);
	w = advfs5_folder_find(blk, bs, name, len);
	if (w != NULL) {
		FUZZ_CHECK(w->name_len == len);
		return;
	}
	w = advfs5_folder_add(blk, bs, name, len, 77, 1, ADVFS5_FT_DIR);
	if (w == NULL)
		return;
	at = (uint32_t)((uint8_t *)w - blk);
	FUZZ_CHECK(at >= START && at + ADVFS_R16(w->len) <= bs);
	FUZZ_CHECK(advfs5_folder_find(blk, bs, name, len) == w);
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct fuzz_in in = { data, size };
	uint8_t marks = fuzz_u8(&in);
	struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_FOLDER,
		.fileset = 1 };
	uint32_t bs = fuzz_blk_size(marks), at = 0, i, n;
	enum advfs5_folder_state state;
	uint8_t *blk = fuzz_alloc(bs);

	owner.pos = fuzz_u8(&in);
	owner.file = fuzz_u16(&in);
	owner.reuse = fuzz_u8(&in);
	advfs5_blk_init(blk, bs, uuid, advfs5_addr(1, 500), &owner);
	n = fuzz_u16(&in);
	if (n > in.n)
		n = (uint32_t)in.n;
	if (n > bs - START)
		n = bs - START;
	fill(blk, bs, in.p, n, marks & RAW);
	in.p += n;
	in.n -= n;

	state = advfs5_folder_check(blk, bs, &at);
	FUZZ_CHECK(at < bs);
	/* The module uses a block with a wrong "largest" too */
	if (state == ADVFS5_FOLDER_OK || state == ADVFS5_FOLDER_LARGEST) {
		n = rules(blk, bs);
		(void)advfs5_folder_empty(blk, bs);
		for (i = 0; i < 24 && in.n; i++) {
			change(blk, bs, &in, n);
			state = advfs5_folder_check(blk, bs, &at);
			FUZZ_CHECK(state == ADVFS5_FOLDER_OK ||
			    state == ADVFS5_FOLDER_LARGEST);
			n = rules(blk, bs);
		}
	} else {
		/* Nothing is promised for such a block, but these stay in it */
		const advfs5_dirent_t *e = NULL;

		for (i = 0; (e = advfs5_dirent_next(blk, bs, e)) != NULL; i++)
			FUZZ_CHECK(i <= bs / 16);
	}
	free(blk);
	return 0;
}
