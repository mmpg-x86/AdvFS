/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz_folder.c -- a block of a folder, and changes of its names
 *
 * Input: marks, the position, file and reuse counter of the block, the length of what
 * follows, the entries, then changes. What the input does not fill is one free entry.
 * Or a new block, and then changes.
 */

#include "advfs/ods_endian.h"
#include "advfs5_blk.h"
#include "advfs5_folder.h"
#include "advfs5_index.h"
#include "fuzz.h"

#define RAW		0x08U	/* not even the end of the block is repaired */
#define NEW		0x10U	/* a new block, not one from the input */
#define EACH		0x20U	/* each number of the first entries changes */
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

static bool
is_type(uint8_t type)
{
	return type == 1 || type == 2 || type == 4 || type == 6 || type == 8 ||
	    type == 10 || type == 12;
}

/* What is in a block, to see that a change leaves the rest of it alone */
struct sum {
	uint32_t	entries;	/* with the free ones */
	uint32_t	largest;	/* of the free ones */
	uint64_t	names;		/* a sum over all names */
};

static uint64_t
entry_sum(const advfs5_dirent_t *e)
{
	uint64_t x = ADVFS_R64(e->file) * 31 + ADVFS_R32(e->reuse);
	uint32_t i;

	for (i = 0; i < e->name_len; i++)
		x = x * 0x100000001B3ULL ^ ((const uint8_t *)(e + 1))[i];
	return (x * 0x100000001B3ULL ^ e->type) * 0x9E3779B97F4A7C15ULL;
}

/* What the text says about a block, again */
static bool
is_right(const uint8_t *blk, uint32_t bs, struct sum *sum)
{
	const advfs5_blk_t *h = (const advfs5_blk_t *)blk;
	uint32_t off = START, len, i;

	memset(sum, 0, sizeof(*sum));
	for (; off < bs; off += len, sum->entries++) {
		const advfs5_dirent_t *e = (const advfs5_dirent_t *)(blk + off);
		const uint8_t *name = (const uint8_t *)(e + 1);
		const uint32_t n = sum->entries;
		uint64_t file;

		if (bs - off < sizeof(*e))
			return false;
		len = ADVFS_R16(e->len);
		if (len < sizeof(*e) || len % 8 || len > bs - off)
			return false;
		file = ADVFS_R64(e->file);
		if (file == 0) {
			if (e->name_len || e->type || (h->pos == 0 && n < 2))
				return false;
			if (len > sum->largest)
				sum->largest = len;
			continue;
		}
		if (!e->name_len || 16U + e->name_len > len ||
		    !is_type(e->type) || memchr(name, '/', e->name_len) ||
		    memchr(name, 0, e->name_len))
			return false;
		for (i = e->name_len; i % 8; i++)
			if (name[i])
				return false;
		if (h->pos == 0 && n < 2) {
			/* "." is the folder itself, ".." can be the root */
			if (!is_dots(e, n + 1) || e->type != 4 ||
			    (file < 16 && file != 2))
				return false;
			if (n == 0 && (e->file != h->file ||
			    e->reuse != h->reuse))
				return false;
		} else if (is_dots(e, 1) || is_dots(e, 2) || file < 16) {
			return false;
		}
		sum->names += entry_sum(e);
	}
	/* "The first block starts with the entries "." and ".."" */
	return h->pos != 0 || sum->entries >= 2;
}

/* All functions that read give the same */
static enum advfs5_folder_state
check(const uint8_t *blk, uint32_t bs, struct sum *sum)
{
	const advfs5_blk_t *h = (const advfs5_blk_t *)blk;
	const advfs5_folder_t *f = (const advfs5_folder_t *)(h + 1);
	const advfs5_dirent_t *e = NULL;
	uint32_t at = 0, n = 0, names = 0;
	enum advfs5_folder_state state = advfs5_folder_check(blk, bs, &at);

	FUZZ_CHECK(at < bs && advfs5_folder_strstate(state)[0] != '\0');
	if (!is_right(blk, bs, sum)) {
		FUZZ_CHECK(state != ADVFS5_FOLDER_OK &&
		    state != ADVFS5_FOLDER_LARGEST);
		return state;
	}
	FUZZ_CHECK(state == (ADVFS_R16(f->largest) == sum->largest ?
	    ADVFS5_FOLDER_OK : ADVFS5_FOLDER_LARGEST));
	for (; (e = advfs5_dirent_next(blk, bs, e)) != NULL; n++)
		names += e->file && !is_dots(e, 1) && !is_dots(e, 2);
	FUZZ_CHECK(n == sum->entries);
	FUZZ_CHECK(advfs5_folder_empty(blk, bs) == (names == 0));
	return state;
}

/* The entry at this place was cut in two */
static bool
is_rest(const uint8_t *old, const uint8_t *blk, uint32_t at)
{
	return ((const advfs5_dirent_t *)(old + at))->len !=
	    ((const advfs5_dirent_t *)(blk + at))->len;
}

/* Returns the state that the block has to have then */
static enum advfs5_folder_state
change(uint8_t *blk, uint32_t bs, struct fuzz_in *in, struct sum *sum,
    enum advfs5_folder_state state)
{
	static const uint8_t seed[16] = { 5, 6, 7 };
	uint8_t op = fuzz_u8(in), *name, *old;
	uint32_t len = 1 + fuzz_u8(in) % ADVFS5_NAME_MAX, i, at;
	const advfs5_dirent_t *e = NULL, *before = NULL;
	advfs5_dirent_t *w;

	if (op & 1) {
		for (i = fuzz_u8(in) % sum->entries; i != ~0U; i--) {
			before = e;
			e = advfs5_dirent_next(blk, bs, e);
		}
		if (!e->file || is_dots(e, 1) || is_dots(e, 2))
			return state;
		w = (advfs5_dirent_t *)(blk + ((const uint8_t *)e - blk));
		sum->names -= entry_sum(w);
		if (op & 2) {
			/* The free entries are as before */
			advfs5_folder_replace(w, 99, 7, ADVFS5_FT_REG);
			sum->names += entry_sum(w);
			return state;
		}
		/* It becomes one with the free ones on both sides */
		sum->entries -= before != NULL && !before->file;
		e = advfs5_dirent_next(blk, bs, w);
		sum->entries -= e != NULL && !e->file;
		advfs5_folder_remove(blk, bs, w);
		return ADVFS5_FOLDER_OK;
	}
	/* Just as long as there is room, or nearly */
	if (op & 0x40 && sum->largest >= 24 && sum->largest <= 256)
		len = sum->largest - 16 - len % 24;
	if (len - 1 >= ADVFS5_NAME_MAX)
		len = 1;
	/* In memory of just this size */
	name = malloc(len);
	old = malloc(bs);
	FUZZ_CHECK(name != NULL && old != NULL);
	memcpy(old, blk, bs);
	for (i = 0; i < len; i++)
		name[i] = (uint8_t)('a' + (op >> 1) % 20);
	FUZZ_CHECK(advfs5_name_hash(seed, name, len) !=
	    advfs5_name_hash(seed, name, len - 1));
	w = advfs5_folder_find(blk, bs, name, len);
	if (w != NULL) {
		FUZZ_CHECK(w->name_len == len &&
		    memcmp(w + 1, name, len) == 0);
	} else {
		w = advfs5_folder_add(blk, bs, name, len, 77, 1, ADVFS5_FT_DIR);
		FUZZ_CHECK((w != NULL) == (sum->largest >=
		    advfs5_dirent_len(len)));
		if (w != NULL) {
			at = (uint32_t)((uint8_t *)w - blk);
			FUZZ_CHECK(at >= START && at + ADVFS_R16(w->len) <= bs);
			FUZZ_CHECK(ADVFS_R64(w->file) == 77 && w->type == 4 &&
			    ADVFS_R32(w->reuse) == 1);
			FUZZ_CHECK(advfs5_folder_find(blk, bs, name, len) == w);
			sum->names += entry_sum(w);
			/* What is behind the name is another one, if it can be */
			sum->entries += is_rest(old, blk, at);
			FUZZ_CHECK(ADVFS_R16(w->len) <
			    advfs5_dirent_len(len) + 16);
			state = ADVFS5_FOLDER_OK;
		} else {
			FUZZ_CHECK(memcmp(old, blk, bs) == 0);
		}
	}
	free(old);
	free(name);
	return state;
}

/* Every number in the first len bytes, a little more and less */
static void
each(uint8_t *blk, uint32_t bs, uint32_t len)
{
	static const uint8_t how[] = { 33 << 2, 31 << 2, 33 << 2 | 1,
		31 << 2 | 1 };
	uint32_t i;
	struct fuzz_field f;
	struct sum sum;
	uint64_t old;

	for (f.len = 1; f.len <= 8; f.len *= 2) {
		for (f.off = sizeof(advfs5_blk_t); f.off < START + len;
		    f.off += f.len) {
			for (i = 0; i < 4; i++) {
				struct fuzz_in in = { &how[i], 1 };

				memcpy(&old, blk + f.off, f.len);
				fuzz_hit(&in, blk, &f);
				(void)check(blk, bs, &sum);
				memcpy(blk + f.off, &old, f.len);
			}
		}
	}
}

int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct fuzz_in in = { data, size };
	uint8_t marks = fuzz_u8(&in);
	struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_FOLDER,
		.fileset = 1 };
	uint32_t bs = fuzz_blk_size(marks), i, n;
	enum advfs5_folder_state state, want;
	uint8_t *blk = fuzz_alloc(bs);
	struct sum sum, was;

	owner.pos = fuzz_u8(&in);
	owner.file = fuzz_u16(&in);
	owner.reuse = fuzz_u8(&in);
	if (marks & NEW && owner.file < ADVFS5_FILE_FIRST)
		owner.file = ADVFS5_FILE_ROOT;
	advfs5_blk_init(blk, bs, uuid, advfs5_addr(1, 500), &owner);
	n = fuzz_u16(&in);
	if (marks & NEW) {
		memset(blk + sizeof(advfs5_blk_t), 0xA5, bs -
		    sizeof(advfs5_blk_t));
		advfs5_folder_init(blk, bs, owner.pos ? 0 : 16 + n,
		    owner.reuse);
		FUZZ_CHECK(check(blk, bs, &sum) == ADVFS5_FOLDER_OK);
		FUZZ_CHECK(sum.entries == (owner.pos ? 1 : 3) &&
		    advfs5_folder_empty(blk, bs));
	} else {
		if (n > in.n)
			n = (uint32_t)in.n;
		if (n > bs - START)
			n = bs - START;
		fill(blk, bs, in.p, n, marks & RAW);
		in.p += n;
		in.n -= n;
		if (marks & EACH)
			each(blk, bs, n < 480 ? n : 480);
	}

	state = check(blk, bs, &sum);
	/* The module uses a block with a wrong "largest" too */
	if (state == ADVFS5_FOLDER_OK || state == ADVFS5_FOLDER_LARGEST) {
		for (i = 0; i < 24 && in.n; i++) {
			was = sum;
			want = change(blk, bs, &in, &was, state);
			state = check(blk, bs, &sum);
			FUZZ_CHECK(state == want && sum.names == was.names &&
			    sum.entries == was.entries);
		}
	} else {
		/* Nothing is promised for such a block, but these stay in it */
		const advfs5_dirent_t *e = NULL;

		for (i = 0; (e = advfs5_dirent_next(blk, bs, e)) != NULL; i++)
			FUZZ_CHECK(i <= bs / 16 && (const uint8_t *)e +
			    ADVFS_R16(e->len) <= blk + bs);
		(void)advfs5_folder_empty(blk, bs);
	}
	free(blk);
	return 0;
}
