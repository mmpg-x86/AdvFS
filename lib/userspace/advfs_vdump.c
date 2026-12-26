/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_vdump.c -- read the backups that vdump of Tru64 UNIX makes.
 * See advfs_vdump.h.
 *
 * All numbers are little endian.  A block starts with a header of 256 bytes.
 * Records follow, each with a header of 16 bytes, or 24 in version 5.1.  A
 * record does not go over the end of a block: what is longer continues with a
 * new record in the next one, and that record does not tell which file it
 * belongs to or where in the file it is.
 *
 * Nothing in a backup is trusted: it can be damaged or made up.
 */

#include <sys/stat.h>

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs_vdump.h"

#define HDR		256U		/* header of a block */
#define MIN_BLK		2048U
#define MAX_BLK		(2048U * 1024U)
#define MAX_XOR		32U		/* data blocks for each spare one */
#define FRONT		(MAX_BLK + HDR)	/* what unread() can give back */
#define SECT		512U		/* where to look for lost blocks */
#define MAX_SYNC	64U		/* tries in a row without a good block */
#define MAX_PROPS	(16U << 20)	/* attributes of one file */
#define OUT_SZ		65536U
#define NSEEN		256U		/* how far back a repeated block is */
#define SKIP		4096U		/* what to leave out if not readable */
#define MAX_EIO		64U		/* read errors in a row */
#define MAX_EIO_TAPE	8U

/* Flags of a block */
#define BF_COMPRESSED	0x1U
#define BF_XOR_BLOCK	0x2U		/* a spare one */

/* Flags of a record.  One that is continued has SPAN, but only if it is not
 * compressed or has attributes; then it does not have CONTINUED. */
#define RF_CONTINUED	0x1U
#define RF_SPAN		0x2U

/* record_type_t */
enum {
	RT_NULL, RT_END_OF_VOL_SET, RT_FILLER, RT_DIR_HDR, RT_DIR_DATA,
	RT_DIR_ATTR, RT_BF_DIR_ATTR, RT_FILE_ATTR, RT_BF_FILE_ATTR,
	RT_FILE_DATA, RT_HARD_LINK, RT_DEV_ATTR, RT_SYM_LINK, RT_SUMMARY,
	RT_PROPLIST, RT_UQUOTA32, RT_GQUOTA32, RT_FQUOTA, RT_UQUOTA64,
	RT_GQUOTA64
};

/* Sizes of struct stat: since version 5.0 of the format, and before */
#define STAT_NEW	160U
#define STAT_OLD	80U

/* Codes of the compression.  Those of strings start with LZW_STRING. */
#define LZW_RESET	256U
#define LZW_TAG		258U		/* the first one */
#define LZW_STRING	259U
#define LZW_CODES	65536U

typedef struct {
	enum { LZ_DEAD, LZ_TAG, LZ_FIRST, LZ_RUN } state;
	uint16_t	prefix[LZW_CODES];
	uint8_t		suffix[LZW_CODES];
	uint8_t		stack[LZW_CODES];
	uint32_t	next;		/* the next code to define */
	uint32_t	old;		/* the last code */
	uint8_t		fin;		/* first byte of its string */
	bool		half;		/* a record ended inside of a code */
	uint8_t		low;
} lzw_t;

struct advfs_vdump {
	FILE		*log;
	advfs_vd_info_t	 info;
	advfs_vd_cb_t	 cb;
	void		*arg;
	int		 rc;		/* of cb; not 0: stop */

	/* Input */
	char *const	*files;
	int		 nfiles, next_file, fd;
	bool		 io_err;
	uint32_t	 neio;		/* read errors in a row */
	uint8_t		*in;		/* FRONT bytes, and those of a read */
	size_t		 in_off, in_len; /* what is not used yet */
	bool		 hole;		/* something is left out behind it */
	uint32_t	 nsync;		/* see MAX_SYNC */

	/*
	 * A group: xor_blocks blocks of data and the spare one, or a single
	 * block.  The buffer behind them is the next one to read to.
	 */
	uint8_t		*mem;
	uint8_t		*slot[MAX_XOR + 2U];
	bool		 good[MAX_XOR + 1U];
	uint32_t	 nslot;		/* blocks of data in a full group */
	bool		 held;		/* the last buffer is in use */
	bool		 held_good;
	bool		 eof;
	uint32_t	 bs;
	uint32_t	 rh;		/* size of the header of a record */
	uint32_t	 last;		/* number of the last block */
	struct {
		uint32_t	num;
		uint16_t	crc;
		bool		set;
	} seen[NSEEN];			/* the last blocks, by number */

	/* The current file */
	struct {
		bool		open;
		bool		started;	/* had data */
		bool		gap;	/* blocks are missing since gap_off */
		bool		pos_ok;	/* where in the file we are is known */
		bool		foreign; /* what comes is from another one */
		bool		open_gap; /* since from, and not in lost yet */
		bool		guess;	/* had data at a computed place */
		bool		unsure;	/* and that place can be wrong */
		int64_t		pos, gap_off, from;
		uint64_t	lost;
		advfs_vd_stat_t	st;
	} f;
	bool		 item;		/* there is something to get props */
	bool		 any_lost;
	uint8_t		*props;		/* not complete yet */
	size_t		 props_len, props_alloc;
	bool		 more_props;	/* the last record of them has SPAN */
	bool		 to_props;	/* where lzw_run() puts it */
	size_t		 out_len;
	uint8_t		 out[OUT_SZ];
	lzw_t		 lz;
};

static uint32_t
get16(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8;
}

static uint32_t
get32(const uint8_t *p)
{
	return get16(p) | get16(p + 2) << 16;
}

static uint64_t
get64(const uint8_t *p)
{
	return get32(p) | (uint64_t)get32(p + 4) << 32;
}

static void __attribute__((format(printf, 2, 3)))
bad(advfs_vdump_t *vd, const char *fmt, ...)
{
	va_list ap;

	vd->info.nbad++;
	va_start(ap, fmt);
	vfprintf(vd->log, fmt, ap);
	va_end(ap);
	fputc('\n', vd->log);
}

static uint16_t
crc16(uint16_t crc, const uint8_t *p, size_t len)
{
	static uint16_t tbl[256];
	uint32_t i, k, c;

	if (tbl[1] == 0) {
		for (i = 0; i < 256U; i++) {
			c = i;
			for (k = 0; k < 8U; k++)
				c = c & 1U ? c >> 1 ^ 0xa001U : c >> 1;
			tbl[i] = (uint16_t)c;
		}
	}
	while (len-- > 0)
		crc = (uint16_t)(crc >> 8 ^ tbl[(crc ^ *p++) & 0xffU]);
	return crc;
}

/* ---- Blocks ------------------------------------------------------------ */

/* Is this the header of any block, except a spare one? */
static bool
hdr_valid(const uint8_t *b)
{
	const uint32_t bs = get32(b);
	uint8_t h[HDR];

	if (bs < MIN_BLK || bs > MAX_BLK || bs % 1024U != 0 ||
	    get16(b + 20) > MAX_XOR || get16(b + 22) > get16(b + 20))
		return false;
	memcpy(h, b, HDR);
	memset(h + 16, 0, 4);		/* both checksums */
	return crc16(0, h, HDR) == get16(b + 16);
}

static bool
data_valid(const advfs_vdump_t *vd, const uint8_t *b)
{
	static const uint8_t zero[2];
	uint16_t crc;

	if (vd->info.xor_blocks == 0)
		return true;		/* has no checksum */
	crc = crc16(0, b, 18);
	crc = crc16(crc, zero, 2);
	return crc16(crc, b + 20, vd->bs - 20U) == get16(b + 18);
}

/* A block of this backup */
static bool
ours(const advfs_vdump_t *vd, const uint8_t *b)
{
	return get32(b) == vd->bs && get32(b + 24) == vd->info.id &&
	    get16(b + 20) == vd->info.xor_blocks &&
	    (vd->info.xor_blocks == 0 || get16(b + 22) > 0) && hdr_valid(b);
}

/*
 * A place that cannot be read: go on behind it.  What is left out is missing
 * in a block then, and read_block() finds the next one.  False: give up.
 */
static bool
skip_bad(advfs_vdump_t *vd, const char *name)
{
	const int err = errno;
	const uint32_t nth = vd->neio++;
	struct stat st;
	bool tape;
	off_t at;

	vd->io_err = true;
	if (err != EIO || fstat(vd->fd, &st) != 0) {
		bad(vd, "%s: %s", name, strerror(err));
		return false;
	}
	if (nth == 0)
		bad(vd, "%s: %s; going on behind it.", name, strerror(err));
	/* A tape is behind the bad block already */
	tape = S_ISCHR(st.st_mode);
	if (nth + 1U >= (tape ? MAX_EIO_TAPE : MAX_EIO)) {
		bad(vd, "%s: too many errors, the rest of it is left out.",
		    name);
		return false;
	}
	if (tape)
		return true;
	at = lseek(vd->fd, 0, SEEK_CUR);
	if (at < 0)
		return false;
	at += (off_t)SKIP << (nth < 8U ? nth : 8U);
	return lseek(vd->fd, at - at % (off_t)SKIP, SEEK_SET) >= 0;
}

/* Less than len only at the end, or before a hole */
static size_t
read_in(advfs_vdump_t *vd, uint8_t *buf, size_t len)
{
	size_t done = 0, n;
	ssize_t r;

	while (done < len) {
		if (vd->in_len > 0) {
			n = len - done;
			if (n > vd->in_len)
				n = vd->in_len;
			memcpy(buf + done, vd->in + vd->in_off, n);
			vd->in_off += n;
			vd->in_len -= n;
			done += n;
			continue;
		}
		if (vd->hole) {
			if (done > 0)
				break;
			vd->hole = false;
		}
		if (vd->fd < 0) {
			const char *name;

			if (vd->next_file == vd->nfiles)
				break;
			name = vd->files[vd->next_file++];
			vd->fd = strcmp(name, "-") == 0 ? dup(STDIN_FILENO) :
			    open(name, O_RDONLY);
			if (vd->fd < 0) {
				bad(vd, "%s: %s", name, strerror(errno));
				vd->io_err = vd->hole = true;
				continue;
			}
		}
		/* A tape gives one block, and no part of it */
		r = read(vd->fd, vd->in + FRONT, MAX_BLK);
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0) {
			vd->hole = true;
			if (skip_bad(vd, vd->files[vd->next_file - 1]))
				continue;
		}
		vd->neio = 0;
		if (r <= 0) {
			close(vd->fd);
			vd->fd = -1;
			continue;
		}
		vd->in_off = FRONT;
		vd->in_len = (size_t)r;
	}
	return done;
}

/* Give back the last len bytes of what read_in() gave, at p */
static void
unread(advfs_vdump_t *vd, const uint8_t *p, size_t len)
{
	vd->in_off -= len;
	vd->in_len += len;
	memcpy(vd->in + vd->in_off, p, len);
}

/* The next block, to the last buffer.  False: there is none */
static bool
read_block(advfs_vdump_t *vd, bool *good)
{
	uint8_t *b = vd->slot[vd->nslot + 1U];
	size_t n;
	uint32_t k;
	bool start;

	*good = vd->held_good;
	if (vd->held) {
		vd->held = false;
		return true;
	}
	if (vd->eof)
		return false;
again:
	n = read_in(vd, b, vd->bs);
	if (n < vd->bs && vd->hole) {
		/* The rest of this block is missing.  What comes next must not
		 * take its place; the numbers of the blocks tell the gap. */
		vd->hole = false;
		goto again;
	}
	if (n < vd->bs) {
		unread(vd, b, n);
		vd->eof = true;
		return false;
	}
	vd->info.nblocks++;
	start = ours(vd, b);
	*good = start && data_valid(vd, b);
	if (*good)
		vd->nsync = 0;
	if (*good && vd->info.xor_blocks > 0)
		return true;
	if (!start && hdr_valid(b) && get32(b + 24) != vd->info.id) {
		fprintf(vd->log, "Another backup starts here, it is left "
		    "out.\n");
		vd->eof = true;
		return false;
	}
	/* Something could be missing or too much: then find the next one.  A
	 * block without a checksum looks good if only its end is missing.  But
	 * a file can have a header in each sector, and each try costs as much
	 * as a whole block. */
	for (k = SECT; k + HDR <= vd->bs && vd->nsync < MAX_SYNC; k += SECT) {
		if (ours(vd, b + k) && (!start ||
		    get16(b + k + 14) == ((get16(b + 14) + 1U) & 0xffffU))) {
			unread(vd, b + k, vd->bs - k);
			vd->nsync++;
			goto again;
		}
	}
	return true;
}

/* read_block() again gives what it gave the last time */
static void
hold(advfs_vdump_t *vd, bool good)
{
	vd->held = true;
	vd->held_good = good;
}

static void
swap_in(advfs_vdump_t *vd, uint32_t i)
{
	uint8_t *b = vd->slot[i];

	vd->slot[i] = vd->slot[vd->nslot + 1U];
	vd->slot[vd->nslot + 1U] = b;
}

/*
 * Make block i, which has the number num if that is known, from the others and
 * the spare one, which is lost for it.  If that fails nothing is changed.
 */
static bool
restore_block(advfs_vdump_t *vd, uint32_t i, uint32_t n, int32_t num)
{
	uint8_t *x = vd->slot[vd->nslot];
	const uint8_t flags = x[4];
	uint32_t j, k;
	bool undo = false;

again:

	for (j = 0; j < n; j++) {
		if (j == i)
			continue;
		for (k = 0; k < vd->bs; k++)
			x[k] ^= vd->slot[j][k];
	}
	if (undo) {
		x[4] = flags;
		return false;
	}
	x[4] &= (uint8_t)~BF_XOR_BLOCK;
	/* The sum of blocks of two groups also has good checksums */
	if (!ours(vd, x) || !data_valid(vd, x) || get16(x + 22) != i + 1U ||
	    (num >= 0 && get16(x + 14) != (uint32_t)num)) {
		undo = true;
		goto again;
	}
	vd->slot[vd->nslot] = vd->slot[i];
	vd->slot[i] = x;
	vd->good[i] = true;
	vd->info.nfixed++;
	return true;
}

/*
 * Slot n has what can be the spare block behind pos blocks of data.  Make the
 * block that is damaged, or the last one if that is missing.
 */
static bool
use_spare(advfs_vdump_t *vd, uint32_t *pos, int32_t base)
{
	uint32_t i, nbad = 0, which = *pos;

	for (i = 0; i < *pos; i++) {
		if (!vd->good[i]) {
			nbad++;
			which = i;
		}
	}
	if (nbad > 1U || which == vd->nslot)
		return false;
	if (!restore_block(vd, which, *pos, base < 0 ? -1 :
	    (int32_t)(((uint32_t)base + which) & 0xffffU)))
		return false;
	if (which == *pos)
		++*pos;
	return true;
}

/* Read the blocks up to the next spare one.  Returns their number. */
static uint32_t
read_group(advfs_vdump_t *vd)
{
	const uint32_t n = vd->nslot;
	const uint8_t *b;
	uint32_t pos = 0, i, first;
	int32_t base = -1;		/* number of the first block */
	bool good, more;

	memset(vd->good, 0, sizeof(vd->good));
	if (vd->info.xor_blocks == 0) {
		if (!read_block(vd, &good))
			return 0;
		swap_in(vd, 0);
		vd->good[0] = good;
		return 1;
	}
	while (read_block(vd, &good)) {
		b = vd->slot[n + 1U];
		if (good) {
			i = get16(b + 22) - 1U;
			first = (get16(b + 14) - i) & 0xffffU;
			if (i < pos || (base >= 0 && first != (uint32_t)base)) {
				/* The spare block is missing, and maybe more */
				hold(vd, true);
				break;
			}
			base = (int32_t)first;
			swap_in(vd, i);
			vd->good[i] = true;
			pos = i + 1U;
			continue;
		}
		/*
		 * The spare one or a damaged one.  Only the last group has less
		 * than n blocks, so what comes next tells.
		 */
		swap_in(vd, n);
		more = pos < n && read_block(vd, &good);
		if (more) {
			hold(vd, good);
			b = vd->slot[n + 1U];
			first = (get16(b + 14) - get16(b + 22) + 1U) & 0xffffU;
			more = !good || (get16(b + 22) != 1U &&
			    (base < 0 || first == (uint32_t)base));
		}
		if (!more) {
			(void)use_spare(vd, &pos, base);
			break;
		}
		/* There can be anything behind the backup */
		if (!good && (vd->slot[n][4] & BF_XOR_BLOCK) &&
		    use_spare(vd, &pos, base))
			break;
		pos++;
	}
	return pos;
}

/* ---- Files ------------------------------------------------------------- */

static void
emit(advfs_vdump_t *vd, const advfs_vd_event_t *ev)
{
	if (vd->rc == 0)
		vd->rc = vd->cb(ev, vd->arg);
}

static void
drop_props(advfs_vdump_t *vd)
{
	if (vd->props_len > 0)
		bad(vd, "Extended attributes of inode %u are not complete.",
		    vd->f.st.ino);
	vd->props_len = 0;
	vd->more_props = false;
}

/* The other ones of this file cannot be read; its data can */
static void
stop_props(advfs_vdump_t *vd)
{
	drop_props(vd);
	vd->item = false;
	vd->lz.state = LZ_DEAD;
}

/* The file goes on at pos */
static void
end_gap(advfs_vdump_t *vd)
{
	if (vd->f.open_gap && vd->f.pos > vd->f.from)
		vd->f.lost += (uint64_t)(vd->f.pos - vd->f.from);
	vd->f.open_gap = false;
}

/* The last file, directory or link is done */
static void
end_item(advfs_vdump_t *vd)
{
	advfs_vd_event_t ev;

	drop_props(vd);
	vd->item = false;
	if (!vd->f.open)
		return;
	vd->f.open = false;
	memset(&ev, 0, sizeof(ev));
	ev.kind = ADVFS_VD_FILE_END;
	ev.st = vd->f.st;
	ev.keep = -1;
	/*
	 * What came after missing blocks belongs to this file only if it ends
	 * at the right place.
	 */
	if (vd->f.gap && !(vd->f.pos_ok && !vd->f.foreign &&
	    !vd->f.unsure && vd->f.pos == vd->f.st.size)) {
		ev.keep = vd->f.gap_off;
		ev.lost = vd->f.st.size > ev.keep ?
		    (uint64_t)(vd->f.st.size - ev.keep) : 0;
	} else if (vd->f.gap) {
		end_gap(vd);
		ev.lost = vd->f.lost;
	}
	emit(vd, &ev);
}

/* n blocks are missing here, or something else if n is 0 */
static void
lose(advfs_vdump_t *vd, uint32_t n)
{
	/* vdump leaves place for the filler behind the last record */
	const uint64_t len = (uint64_t)n * (vd->bs - HDR - 2U * vd->rh);

	vd->any_lost = true;
	vd->lz.state = LZ_DEAD;
	drop_props(vd);
	vd->item = false;
	if (!vd->f.open)
		return;
	if (!vd->f.gap) {
		if (vd->f.pos >= vd->f.st.size) {
			end_item(vd);
			return;
		}
		vd->f.gap = true;
		vd->f.gap_off = vd->f.pos;
	}
	if (!vd->f.open_gap) {
		vd->f.open_gap = true;
		vd->f.from = vd->f.pos;
	}
	/* If all of them were full of this file, it goes on behind them */
	if (n == 0 || vd->info.compressed)
		vd->f.pos_ok = false;
	else
		vd->f.pos += (int64_t)len;
}

static void
put(advfs_vdump_t *vd, const uint8_t *p, size_t len)
{
	advfs_vd_event_t ev;
	uint8_t *more;
	size_t want;

	if (len == 0)
		return;
	if (vd->to_props) {
		if (len > MAX_PROPS - vd->props_len) {
			stop_props(vd);
			return;
		}
		want = vd->props_len + len;
		if (want > vd->props_alloc) {
			want = want < 8192U ? 8192U : want * 2U;
			more = realloc(vd->props, want);
			if (more == NULL) {
				bad(vd, "Out of memory.");
				vd->rc = -1;
				return;
			}
			vd->props = more;
			vd->props_alloc = want;
		}
		memcpy(vd->props + vd->props_len, p, len);
		vd->props_len += len;
		return;
	}
	memset(&ev, 0, sizeof(ev));
	ev.kind = ADVFS_VD_DATA;
	ev.data = p;
	ev.len = len;
	ev.off = vd->f.pos;
	vd->f.pos += (int64_t)len;
	emit(vd, &ev);
}

static void
lzw_flush(advfs_vdump_t *vd)
{
	const size_t n = vd->out_len;

	vd->out_len = 0;
	put(vd, vd->out, n);
}

static void
lzw_byte(advfs_vdump_t *vd, uint8_t c)
{
	vd->out[vd->out_len++] = c;
	if (vd->out_len == OUT_SZ)
		lzw_flush(vd);
}

static void
lzw_start(advfs_vdump_t *vd)
{
	vd->lz.state = LZ_TAG;
	vd->lz.half = false;
}

/* False: this is not a code that can be here */
static bool
lzw_code(advfs_vdump_t *vd, uint32_t code)
{
	lzw_t *lz = &vd->lz;
	uint32_t c = code, n = 0;

	switch (lz->state) {
	case LZ_TAG:
		lz->state = LZ_FIRST;
		return code == LZW_TAG;
	case LZ_FIRST:
		if (code > 255U)
			return false;
		lz->old = code;
		lz->fin = (uint8_t)code;
		lz->next = LZW_STRING;
		lz->state = LZ_RUN;
		lzw_byte(vd, lz->fin);
		return true;
	default:
		break;
	}
	if (code == LZW_RESET) {
		lz->state = LZ_FIRST;
		return true;
	}
	if ((code > 255U && code < LZW_STRING) || code > lz->next)
		return false;
	if (code == lz->next) {
		/* The last string and its first byte: about to be defined */
		lz->stack[n++] = lz->fin;
		c = lz->old;
	}
	/* A prefix is always smaller than its code */
	while (c > 255U) {
		lz->stack[n++] = lz->suffix[c];
		c = lz->prefix[c];
	}
	lz->fin = (uint8_t)c;
	lzw_byte(vd, lz->fin);
	while (n > 0)
		lzw_byte(vd, lz->stack[--n]);
	if (lz->next < LZW_CODES) {
		lz->prefix[lz->next] = (uint16_t)lz->old;
		lz->suffix[lz->next++] = lz->fin;
	}
	lz->old = code;
	return true;
}

static void
lzw_run(advfs_vdump_t *vd, const uint8_t *p, size_t len)
{
	size_t i;
	bool ok = true;

	for (i = 0; i < len && ok && vd->rc == 0; i++) {
		if (vd->lz.state == LZ_DEAD)
			break;
		if (!vd->lz.half)
			vd->lz.low = p[i];
		else
			ok = lzw_code(vd, vd->lz.low | (uint32_t)p[i] << 8);
		vd->lz.half = !vd->lz.half;
	}
	lzw_flush(vd);
	if (!ok) {
		bad(vd, "Compressed data of inode %u is damaged.",
		    vd->f.st.ino);
		if (vd->to_props)
			stop_props(vd);
		else
			lose(vd, 0);
	}
}

static void
file_data(advfs_vdump_t *vd, const uint8_t *p, uint32_t len, uint32_t flags,
    uint64_t off)
{
	const bool seek = off != 0 && !(flags & RF_CONTINUED);

	if (!vd->f.open) {
		if (!vd->any_lost)
			bad(vd, "There is data without a file.");
		vd->any_lost = true;
		return;
	}
	if (vd->f.foreign)
		return;
	if (seek && (off > INT64_MAX / 2 || (int64_t)off <
	    (vd->f.gap ? vd->f.gap_off : vd->f.pos))) {
		if (!vd->f.gap)
			bad(vd, "Data of inode %u has a wrong place.",
			    vd->f.st.ino);
		lose(vd, 0);
		vd->f.foreign = true;
		return;
	}
	if (vd->f.gap && !seek) {
		/* The start of another file, whose name is lost */
		if (flags == 0)
			vd->f.foreign = true;
		if (flags == 0 || !vd->f.pos_ok)
			return;
		if (vd->f.open_gap)
			vd->f.guess = true;
	}
	if (seek) {
		/* If not the same, the data since then has a wrong place */
		if (vd->f.guess && vd->f.pos != (int64_t)off)
			vd->f.unsure = true;
		vd->f.guess = false;
		vd->f.pos = (int64_t)off;
		vd->f.pos_ok = true;
	}
	end_gap(vd);
	vd->to_props = false;
	if (vd->info.compressed) {
		if (flags == 0 || seek || !vd->f.started)
			lzw_start(vd);
		vd->f.started = true;
		lzw_run(vd, p, len);
	} else {
		vd->f.started = true;
		put(vd, p, len);
	}
}

/* An entry of getproplist(): four numbers, the name, the value */
static void
emit_props(advfs_vdump_t *vd)
{
	const uint8_t *p = vd->props;
	size_t left = vd->props_len;
	uint32_t size, nlen, vlen, nround;
	advfs_vd_event_t ev;

	vd->props_len = 0;
	while (left > 0 && vd->rc == 0) {
		if (left < 16U)
			break;
		size = get32(p);
		nlen = get32(p + 8);
		vlen = get32(p + 12);
		if (size < 24U || size > left || nlen < 2U ||
		    nlen > ADVFS_VD_NAME_MAX + 1U)
			break;
		nround = (nlen + 7U) & ~7U;
		if (nround > size - 16U || vlen > size - 16U - nround ||
		    memchr(p + 16, 0, nlen) != p + 16 + nlen - 1U)
			break;
		memset(&ev, 0, sizeof(ev));
		ev.kind = ADVFS_VD_PROP;
		ev.name = (const char *)p + 16;
		ev.data = p + 16 + nround;
		ev.len = vlen;
		emit(vd, &ev);
		p += size;
		left -= size;
	}
	if (left > 0 && vd->rc == 0)
		bad(vd, "Extended attributes of inode %u are damaged.",
		    vd->f.st.ino);
}

static void
prop_data(advfs_vdump_t *vd, const uint8_t *p, uint32_t len, uint32_t flags)
{
	if (!vd->item)
		return;
	vd->to_props = true;
	if (vd->info.compressed) {
		if (!vd->more_props && !(flags & RF_CONTINUED))
			lzw_start(vd);
		lzw_run(vd, p, len);
	} else {
		put(vd, p, len);
	}
	vd->more_props = vd->item && (flags & RF_SPAN);
	if (vd->item && !(flags & RF_SPAN) && vd->rc == 0)
		emit_props(vd);
}

static void
get_stat(const uint8_t *p, uint32_t size, advfs_vd_stat_t *st)
{
	const uint32_t at = size == STAT_NEW ? 120U : 40U;
	const uint32_t mt = size == STAT_NEW ? 128U : 48U;

	st->ino = get32(p + (size == STAT_NEW ? 112 : 4));
	st->mode = get32(p + 8);
	st->nlink = get16(p + 12);
	st->uid = get32(p + 16);
	st->gid = get32(p + 20);
	st->rdev = get32(p + 24);
	st->size = (int64_t)get64(p + 32);
	st->atime = (int32_t)get32(p + at);
	st->mtime = (int32_t)get32(p + mt);
	/* The same place in both */
	st->uatime = (int32_t)get32(p + 44);
	st->umtime = (int32_t)get32(p + 52);
}

/* A name of len bytes with the 0 behind it, or NULL */
static const char *
get_name(const uint8_t *p, uint32_t len)
{
	const char *s = (const char *)p;

	if (len < 2U || len > ADVFS_VD_NAME_MAX + 1U ||
	    memchr(p, 0, len) != p + len - 1U || strchr(s, '/') != NULL ||
	    strcmp(s, ".") == 0 || strcmp(s, "..") == 0)
		return NULL;
	return s;
}

/*
 * A record with a struct stat, some numbers and one or two names.  Its size
 * tells which struct stat it has.
 */
static bool
get_item(uint32_t type, const uint8_t *p, uint32_t len, advfs_vd_event_t *ev)
{
	static const uint32_t size[2] = { STAT_NEW, STAT_OLD };
	uint32_t i, s, fixed, n1, n2;
	const uint8_t *names;

	for (i = 0; i < 2U; i++) {
		s = size[i];
		n2 = 0;
		switch (type) {
		case RT_SYM_LINK:
			fixed = 16U + s;
			if (len < fixed)
				continue;
			n1 = get32(p + 8);
			n2 = get32(p + 12);
			break;
		case RT_HARD_LINK:
			fixed = 24U + s;
			if (len < fixed)
				continue;
			n1 = get32(p + 8);
			n2 = get32(p + 20 + s);
			break;
		default:
			fixed = 8U + s;
			if (len < fixed)
				continue;
			n1 = get32(p + 4 + s);
			break;
		}
		if (n1 <= len - fixed && n2 == len - fixed - n1)
			break;
	}
	if (i == 2U)
		return false;
	names = p + fixed;
	if (type == RT_SYM_LINK || type == RT_HARD_LINK) {
		get_stat(p + 16, s, &ev->st);
		ev->st.ino = get32(p);
	} else {
		get_stat(p, s, &ev->st);
	}
	switch (type) {
	case RT_SYM_LINK:
		ev->kind = ADVFS_VD_SYMLINK;
		ev->parent = get32(p + 4);
		ev->name = get_name(names, n1);
		if (n2 < 2U || memchr(names + n1, 0, n2) != names + n1 + n2 -
		    1U)
			return false;
		ev->target = (const char *)names + n1;
		return true;
	case RT_HARD_LINK:
		ev->kind = ADVFS_VD_LINK;
		ev->first_parent = get32(p + 4);
		ev->first_name = get_name(names, n1);
		ev->parent = get32(p + 16 + s);
		ev->name = get_name(names + n1, n2);
		return true;
	default:
		break;
	}
	ev->kind = type == RT_DIR_HDR ? ADVFS_VD_DIR :
	    type == RT_DIR_ATTR ? ADVFS_VD_DIR_ATTR :
	    type == RT_DEV_ATTR ? ADVFS_VD_DEV : ADVFS_VD_FILE;
	ev->parent = get32(p + s);
	ev->name = get_name(names, n1);
	if (ev->name == NULL && ev->parent == ev->st.ino && n1 == 2U &&
	    names[0] == '.' && names[1] == 0 &&
	    (type == RT_DIR_HDR || type == RT_DIR_ATTR))
		ev->name = ".";
	return true;
}

static void
new_item(advfs_vdump_t *vd, uint32_t type, const uint8_t *p, uint32_t len)
{
	advfs_vd_event_t ev;
	uint32_t mode;

	end_item(vd);
	memset(&ev, 0, sizeof(ev));
	if (!get_item(type, p, len, &ev) || ev.st.size < 0) {
		bad(vd, "Block %u: a file, link or directory has a damaged "
		    "record and is lost.", vd->last);
		vd->any_lost = true;
		return;
	}
	if (ev.name == NULL)
		bad(vd, "Inode %u has a name that is not possible.",
		    ev.st.ino);
	/* The record tells what it is.  A device record is also for pipes. */
	mode = ev.kind == ADVFS_VD_FILE ? S_IFREG :
	    ev.kind == ADVFS_VD_SYMLINK ? S_IFLNK :
	    ev.kind == ADVFS_VD_DIR || ev.kind == ADVFS_VD_DIR_ATTR ? S_IFDIR :
	    ev.st.mode & S_IFMT;
	if ((ev.st.mode & S_IFMT) != mode) {
		bad(vd, "Inode %u has mode %o, which is not that of its "
		    "record.", ev.st.ino, ev.st.mode);
		ev.st.mode = (ev.st.mode & 07777U) | mode;
	}
	memset(&vd->f, 0, sizeof(vd->f));
	vd->f.st = ev.st;
	vd->f.open = ev.kind == ADVFS_VD_FILE;
	vd->f.pos_ok = true;
	vd->item = ev.kind != ADVFS_VD_DIR && ev.kind != ADVFS_VD_LINK;
	emit(vd, &ev);
}

static void
read_records(advfs_vdump_t *vd, const uint8_t *b)
{
	const uint8_t *p = b + HDR, *r;
	uint32_t left = vd->bs - HDR, type, size, flags;
	uint64_t off;

	while (left >= vd->rh && vd->rc == 0 && !vd->info.complete) {
		type = get32(p);
		off = get32(p + 4);
		if (vd->rh == 24U) {
			size = get32(p + 8);
			flags = get16(p + 12);
			off |= (uint64_t)get32(p + 20) << 32;
		} else {
			size = get16(p + 8);
			flags = get16(p + 10);
			off |= (uint64_t)get32(p + 12) << 32;
		}
		if (type == RT_FILLER)
			return;
		r = p + vd->rh;
		left -= vd->rh;
		if (size > left || type == RT_NULL || type > RT_GQUOTA64) {
			bad(vd, "Block %u is damaged, the rest of it is left "
			    "out.", vd->last);
			vd->info.nlost++;
			lose(vd, 0);
			return;
		}
		if (type != RT_PROPLIST)
			drop_props(vd);
		switch (type) {
		case RT_END_OF_VOL_SET:
			end_item(vd);
			vd->info.complete = true;
			break;
		case RT_DIR_HDR:
		case RT_DIR_ATTR:
		case RT_FILE_ATTR:
		case RT_HARD_LINK:
		case RT_DEV_ATTR:
		case RT_SYM_LINK:
			new_item(vd, type, r, size);
			break;
		case RT_FILE_DATA:
			file_data(vd, r, size, flags, off);
			break;
		case RT_PROPLIST:
			prop_data(vd, r, size, flags);
			break;
		case RT_SUMMARY:
			if (size > 16U && get32(r) != 0) {
				size_t n = size - 16U;

				if (n >= sizeof(vd->info.source))
					n = sizeof(vd->info.source) - 1U;
				memcpy(vd->info.source, r + 16, n);
				vd->info.source[n] = '\0';
			}
			break;
		case RT_UQUOTA32:
		case RT_GQUOTA32:
		case RT_FQUOTA:
		case RT_UQUOTA64:
		case RT_GQUOTA64:
			end_item(vd);
			vd->info.nquota++;
			break;
		default:
			/* The entries of directories are not needed: each
			 * file has its name.  And settings of AdvFS. */
			break;
		}
		p = r + size;
		left -= size;
	}
}

static void
use_block(advfs_vdump_t *vd, const uint8_t *b)
{
	const uint32_t num = get16(b + 14);
	const uint32_t gap = (num - vd->last - 1U) & 0xffffU;
	const uint16_t crc = crc16(0, b, vd->bs);

	/*
	 * The number has 16 bits.  A tape can have a block twice, and then both
	 * are the same.  Otherwise so many are missing that it started again.
	 */
	if (gap >= 0x10000U - NSEEN && vd->seen[num % NSEEN].set &&
	    vd->seen[num % NSEEN].num == num &&
	    vd->seen[num % NSEEN].crc == crc) {
		bad(vd, "Block %u is there again; it is left out.", num);
		return;
	}
	if (gap > 0) {
		bad(vd, "%s%u block%s missing before block %u.",
		    gap >= 0x8000U ? "At least " : "", gap,
		    gap == 1U ? " is" : "s are", num);
		vd->info.nlost += gap;
		lose(vd, gap >= 0x8000U ? 0 : gap);
	}
	vd->last = num;
	vd->seen[num % NSEEN].num = num;
	vd->seen[num % NSEEN].crc = crc;
	vd->seen[num % NSEEN].set = true;
	read_records(vd, b);
}

/* Something that is not zero, as another backup; the rest of a tape block may
 * be zeros */
static bool
more_input(const advfs_vdump_t *vd)
{
	size_t i;

	for (i = 0; i < vd->in_len; i++) {
		if (vd->in[vd->in_off + i] != 0)
			return true;
	}
	return vd->held || vd->next_file < vd->nfiles;
}

int
advfs_vdump_read(advfs_vdump_t *vd, advfs_vd_cb_t cb, void *arg)
{
	uint32_t i, n;

	vd->cb = cb;
	vd->arg = arg;
	while (!vd->eof && vd->rc == 0 && !vd->info.complete) {
		n = read_group(vd);
		for (i = 0; i < n && vd->rc == 0 && !vd->info.complete; i++) {
			if (vd->good[i])
				use_block(vd, vd->slot[i]);
		}
	}
	if (vd->rc == 0 && !vd->info.complete) {
		bad(vd, "The end of the backup is missing.");
		lose(vd, 0);
		end_item(vd);
	}
	if (vd->info.complete && more_input(vd))
		bad(vd, "There is something else behind the end of the backup, "
		    "it is left out.");
	return vd->rc != 0 ? vd->rc : vd->io_err ? -1 : 0;
}

const advfs_vd_info_t *
advfs_vdump_info(const advfs_vdump_t *vd)
{
	return &vd->info;
}

void
advfs_vdump_close(advfs_vdump_t *vd)
{
	if (vd == NULL)
		return;
	if (vd->fd >= 0)
		close(vd->fd);
	free(vd->in);
	free(vd->mem);
	free(vd->props);
	free(vd);
}

advfs_vdump_t *
advfs_vdump_open(char *const *files, int n, FILE *log)
{
	advfs_vdump_t *vd = calloc(1, sizeof(*vd));
	uint8_t *start = malloc(FRONT);
	const uint8_t *b;
	const char *v;
	size_t have, at;
	uint32_t i;

	if (vd == NULL)
		goto nomem;
	vd->log = log;
	vd->files = files;
	vd->nfiles = n;
	vd->fd = -1;
	vd->in = malloc(FRONT + MAX_BLK);
	if (vd->in == NULL || start == NULL)
		goto nomem;
	/* The first block can be damaged, then a later one has to do */
	do {
		have = read_in(vd, start, FRONT);
		for (at = 0; at + HDR <= have; at += SECT) {
			if (hdr_valid(start + at))
				break;
		}
	} while (at + HDR > have && have > 0 && vd->hole);
	if (at + HDR > have) {
		fprintf(log, "This is not a backup made by vdump.\n");
		goto fail;
	}
	b = start + at;
	memcpy(vd->info.version, b + 28, 32);
	v = vd->info.version;
	/* vrestore compares them like this, too */
	if (strcmp(v, "5.1") > 0) {
		fprintf(log, "The format of this backup is too new.\n");
		goto fail;
	}
	vd->bs = get32(b);
	vd->rh = strcmp(v, "5.1") == 0 ? 24U : 16U;
	vd->info.block_size = vd->bs;
	vd->info.compressed = (get32(b + 4) & BF_COMPRESSED) != 0;
	vd->info.xor_blocks = get16(b + 20);
	vd->info.id = get32(b + 24);
	vd->info.date = get32(b + 60);
	at %= vd->bs;
	unread(vd, start + at, have - at);

	vd->nslot = vd->info.xor_blocks > 0 ? vd->info.xor_blocks : 1U;
	vd->mem = malloc((size_t)(vd->nslot + 2U) * vd->bs);
	if (vd->mem == NULL)
		goto nomem;
	for (i = 0; i < vd->nslot + 2U; i++)
		vd->slot[i] = vd->mem + (size_t)i * vd->bs;
	free(start);
	return vd;
nomem:
	fprintf(log, "Out of memory.\n");
fail:
	free(start);
	advfs_vdump_close(vd);
	return NULL;
}
