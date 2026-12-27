/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_scramble.c -- take out of metadata what is not for others
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_validate.h"
#include "advfs_scramble.h"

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
void
advfs_scramble(const uint8_t key[16], uint8_t *name, size_t len)
{
	size_t i;

	if ((len == 10U && memcmp(name, "lost+found", len) == 0) || len == 0)
		return;
	for (i = len; i-- > 0;)
		name[i] = turn(name[i], sip(key, name, i) + len);
	for (i = 0; i < len; i++)
		name[i] = turn(name[i], sip(key, name + i + 1U,
		    len - i - 1U) + len);
}

/* The parts of a path, and zeros behind it */
void
advfs_scramble_path(const uint8_t key[16], uint8_t *path, size_t len)
{
	size_t at, n;

	for (at = 0; at < len && path[at] != '\0'; at += n + 1U) {
		for (n = 0; at + n < len && path[at + n] != '\0' &&
		    path[at + n] != '/'; n++)
			;
		advfs_scramble(key, path + at, n);
		if (at + n >= len || path[at + n] == '\0') {
			memset(path + at + n, 0, len - at - n);
			return;
		}
	}
	if (at < len)
		memset(path + at, 0, len - at);
}

void
advfs_tagdir_clean(advfs_tdir_pg_t *td)
{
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

int
advfs_scramble_key(uint8_t key[16])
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
