/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_overwrite.c -- keep data from being lost by mistake
 */

#ifdef __linux__
#define _GNU_SOURCE	/* SEEK_DATA */
#endif

#include <sys/stat.h>

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "advfs/ods.h"
#include "advfs/ods5.h"
#include "advfs/ods_endian.h"

#include "advfs_dom.h"
#include "advfs_io_posix.h"
#include "advfs_overwrite.h"

/* Where other file systems, partition tables and volume managers sign */
static const struct {
	uint32_t	off;
	uint8_t		len;
	const char	*magic;
	const char	*name;
} signatures[] = {
	{ 0,      4, "XFSB",			"XFS" },
	{ 0,      4, "\x45\x3d\xcd\x28",	"cramfs" },
	{ 0,      4, "\xce\xfa\xad\x1b",	"BFS" },
	{ 0,      4, "hsqs",			"squashfs" },
	{ 0,      6, "LUKS\xba\xbe",		"LUKS" },
	{ 0,      4, "\xfc\x4e\x2b\xa9",	"a RAID member" },
	{ 32,     4, "NXSB",			"APFS" },
	{ 3,      8, "NTFS    ",		"NTFS" },
	{ 3,      8, "EXFAT   ",		"exFAT" },
	{ 54,     3, "FAT",			"FAT" },
	{ 82,     5, "FAT32",			"FAT" },
	{ 512,    8, "EFI PART",		"a GPT partition table" },
	{ 4096,   8, "EFI PART",		"a GPT partition table" },
	/* Disks of Tru64 UNIX have one, too */
	{ 64,     4, "\x57\x45\x56\x82",	"a BSD disklabel" },
	{ 512,    4, "\x57\x45\x56\x82",	"a BSD disklabel" },
	{ 0,      8, "LABELONE",		"LVM" },
	{ 512,    8, "LABELONE",		"LVM" },
	{ 1024,   8, "LABELONE",		"LVM" },
	{ 1536,   8, "LABELONE",		"LVM" },
	{ 510,    2, "\x55\xaa",		"a boot sector" },
	{ 1024,   4, "\x10\x20\xf5\xf2",	"F2FS" },
	{ 1024,   4, "\xe2\xe1\xf5\xe0",	"EROFS" },
	{ 1024,   2, "H+",			"HFS+" },
	{ 1024,   2, "HX",			"HFS+" },
	{ 1030,   2, "\x34\x34",		"NILFS2" },
	{ 1040,   2, "\x7f\x13",		"MINIX" },
	{ 1040,   2, "\x8f\x13",		"MINIX" },
	{ 1040,   2, "\x68\x24",		"MINIX" },
	{ 1040,   2, "\x78\x24",		"MINIX" },
	{ 1048,   2, "\x5a\x4d",		"MINIX" },
	{ 1080,   2, "\x53\xef",		"ext2, ext3 or ext4" },
	{ 4096,   4, "\xfc\x4e\x2b\xa9",	"a RAID member" },
	{ 4120,   8, "\xc6\x85\x73\xf6\x4e\x1a\x45\xca", "bcache" },
	{ 4120,   8, "\xc6\x85\x73\xf6\x66\xce\x90\xa9", "bcachefs" },
	{ 9564,   4, "\x19\x01\x54\x19",	"UFS2" },
	{ 9564,   4, "\x54\x19\x01\x00",	"UFS" },
	/* MSFS_MAGIC, for blocks of 512 bytes */
	{ ADVFS_TRU64_MAGIC_OFF, 4, "\x53\x19\x08\x11",
	    "an AdvFS volume of Tru64 UNIX" },
	{ 32768,  4, "JFS1",			"JFS" },
	{ 32769,  5, "CD001",			"ISO 9660" },
	{ 32769,  5, "BEA01",			"UDF" },
	{ 65536,  4, "\x01\x16\x19\x70",	"GFS2" },
	{ 65588,  6, "ReIsEr",			"ReiserFS" },
	{ 65600,  8, "_BHRfS_M",		"Btrfs" },
	{ 66908,  4, "\x19\x01\x54\x19",	"UFS2" },
};

/* Swap space signs at the end of a page, of any size.  With the image of a
 * hibernated system it has another signature. */
static bool
is_swap(const uint8_t *buf, size_t len)
{
	static const char *const magic[] = { "SWAPSPACE2", "SWAP-SPACE",
	    "S1SUSPEND", "S2SUSPEND", "ULSUSPEND",
	    "\xed\xc3\x02\xe9\x98\x56\xe5\x0c" };
	size_t pg, i;

	for (pg = 4096; pg <= 65536U && pg <= len; pg *= 2U) {
		for (i = 0; i < sizeof(magic) / sizeof(magic[0]); i++) {
			if (memcmp(buf + pg - 10U, magic[i],
			    strlen(magic[i])) == 0)
				return true;
		}
	}
	return false;
}

/* What signs at the end: RAID with metadata 0.90 or 1.0, and GPT.  Sets where
 * it is.  An end that cannot be read can have any of them. */
static const char *
tail_signature(int fd, uint64_t *off)
{
	static const char raid[] = "\xfc\x4e\x2b\xa9";
	uint64_t sz = advfs_io_posix_size(fd), at[4];
	uint8_t buf[8];
	ssize_t n;
	int i;

	if (sz < 2U * 65536U)
		return NULL;
	at[0] = (sz & ~(uint64_t)65535U) - 65536U;
	at[1] = ((sz / 512U - 16U) & ~(uint64_t)7U) * 512U;
	at[2] = (sz / 512U - 1U) * 512U;
	at[3] = (sz / 4096U - 1U) * 4096U;	/* sectors of 4 KiB */
	for (i = 0; i < 4; i++) {
		*off = at[i];
		do {
			n = pread(fd, buf, sizeof(buf), (off_t)at[i]);
		} while (n < 0 && errno == EINTR);
		if (n != (ssize_t)sizeof(buf))
			return "an end that cannot be read";
		if (i < 2 ? memcmp(buf, raid, 4) == 0 :
		    memcmp(buf, "EFI PART", 8) == 0)
			return i < 2 ? "a RAID member" :
			    "a GPT partition table";
	}
	return NULL;
}

/* Whether len bytes from off on are zeros.  Those behind the end are. */
static bool
only_zeros(int fd, uint64_t off, uint64_t len)
{
	static uint8_t buf[8U * ADVFS_PGSZ];
	size_t want;
	ssize_t n;

	for (; len > 0; off += (uint64_t)n, len -= (uint64_t)n) {
		want = len < sizeof(buf) ? (size_t)len : sizeof(buf);
		do {
			n = pread(fd, buf, want, (off_t)off);
		} while (n < 0 && errno == EINTR);
		if (n < 0)
			return false;	/* not known */
		if (n == 0)
			break;
		if (buf[0] != 0 ||
		    memcmp(buf, buf + 1, (size_t)n - 1U) != 0)
			return false;
	}
	return true;
}

/*
 * Whether there is nothing behind the start of the target.  All of an image is
 * read, but its holes.  On a device that would take hours: look where the
 * first partition of a disk begins, and at some other places.
 */
static bool
rest_empty(int fd, bool is_blk)
{
	const uint64_t mb = 1024U * 1024U;
	uint64_t sz = advfs_io_posix_size(fd), at;
	off_t from = 0, to;

	if (is_blk) {
		for (at = mb; at < sz; at *= 2U) {
			if (!only_zeros(fd, at, mb / 4U))
				return false;
		}
		return sz < mb || only_zeros(fd, sz - mb, mb);
	}
#ifdef SEEK_DATA
	while ((from = lseek(fd, from, SEEK_DATA)) >= 0) {
		to = lseek(fd, from, SEEK_HOLE);
		if (to <= from)
			break;
		if (!only_zeros(fd, (uint64_t)from, (uint64_t)(to - from)))
			return false;
		from = to;
	}
	if (from < 0 && errno == ENXIO)
		return true;		/* no more data */
	from = 0;
#endif
	to = (off_t)sz;
	return only_zeros(fd, (uint64_t)from, (uint64_t)to);
}

bool
advfs_may_overwrite(const char *prog, int fd, const char *path)
{
	/* All common file systems have something in the first 256 KiB */
	static uint8_t buf[(MSFS_RESERVED_BLKS + 1) * ADVFS_PGSZ];
	const char *what = NULL, *tail;
	uint64_t off;
	FILE *tty;
	bool ours, newer;
	size_t i, len = 0;
	uint32_t magic, old;
	struct stat st;
	ssize_t n;
	int c, first;

	if (fstat(fd, &st) != 0) {
		fprintf(stderr, "%s: fstat %s: %s\n", prog, path,
		    strerror(errno));
		return false;
	}
	while (len < sizeof(buf)) {
		n = pread(fd, buf + len, sizeof(buf) - len, (off_t)len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			fprintf(stderr, "%s: read %s: %s\n", prog, path,
			    strerror(errno));
			return false;
		}
		if (n == 0)
			break;
		len += (size_t)n;
	}
	tail = tail_signature(fd, &off);
	magic = 0;
	i = (size_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ + MSFS_MAGIC_OFFSET;
	if (i + sizeof(magic) <= len)
		memcpy(&magic, buf + i, sizeof(magic));
	ours = ADVFS_R32(magic) == MSFS_MAGIC;
	i = (size_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ + ADVFS_DOMAIN_ROOT_OFF;
	if (i + sizeof(magic) <= len)
		memcpy(&magic, buf + i, sizeof(magic));
	newer = ADVFS_R32(magic) == ADVFS_MAGIC_V5;
	old = ADVFS_W32(MSFS_MAGIC);

	/*
	 * Others first: they may leave the AdvFS magic behind, while mkfs
	 * removes theirs.
	 */
	for (i = 0; i < sizeof(signatures) / sizeof(signatures[0]); i++) {
		/* Left from before the module added the disk to a domain */
		if ((ours || newer) &&
		    signatures[i].off == ADVFS_TRU64_MAGIC_OFF &&
		    memcmp(signatures[i].magic, &old, 4) == 0)
			continue;
		if (signatures[i].off + signatures[i].len <= len &&
		    memcmp(buf + signatures[i].off, signatures[i].magic,
		    signatures[i].len) == 0) {
			what = signatures[i].name;
			break;
		}
	}
	if (what == NULL && is_swap(buf, len))
		what = "swap space";
	/* ZFS has 128 uberblocks, one for each KiB, and uses some of them */
	for (i = 131072; what == NULL && i + 4U <= len; i += 1024U) {
		if (memcmp(buf + i, "\x0c\xb1\xba\x00", 4) == 0)
			what = "ZFS";
	}
	if (what == NULL)
		what = tail;
	if (what == NULL && newer)
		what = "an AdvFS volume of version 5";
	if (what == NULL && ours)
		what = "an AdvFS volume";
	for (i = 0; i < len && what == NULL; i++) {
		if (buf[i] != 0)
			what = "data";
	}
	if (what == NULL && !rest_empty(fd, S_ISBLK(st.st_mode) != 0))
		what = "data";
	if (what == NULL)
		return true;
	/* The messages can go to a file */
	tty = isatty(STDIN_FILENO) ? fopen("/dev/tty", "w") : NULL;
	if (tty == NULL) {
		fprintf(stderr, "%s: %s has %s on it, use -F to "
		    "overwrite it\n", prog, path, what);
		return false;
	}
	fprintf(tty, "%s has %s on it.  Overwrite it? (y/N) ", path, what);
	fclose(tty);
	first = c = getchar();
	while (c != '\n' && c != EOF)
		c = getchar();
	return first == 'y' || first == 'Y';
}
