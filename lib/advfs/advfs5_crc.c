/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_crc.c -- CRC32C for version 5
 *
 * advfs_crc32c() in ods_validate.h is for the older versions. It goes bit by
 * bit, which is enough for a header, but not for whole blocks.
 */

#include "advfs/advfs_compat.h"
#include "advfs5_crc.h"

#ifdef ADVFS_KERNEL
#include <linux/crc32c.h>

#if !IS_ENABLED(CONFIG_CRC32)
#error "AdvFS needs a kernel with CONFIG_CRC32"
#endif

#define crc_add(crc, p, len)	crc32c(crc, p, len)
#else
#if defined(__x86_64__) && defined(__GNUC__) && !defined(_KERNEL)
/* The instruction of SSE4.2.  Whether the CPU has it is known at run time, but
 * no kernel has what the compiler needs for that. */
#define CRC_SSE
__attribute__((target("sse4.2")))
static uint32_t
crc_sse(uint32_t crc, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	uint64_t c = crc, v;

	for (; len >= sizeof(v); len -= sizeof(v), p += sizeof(v)) {
		memcpy(&v, p, sizeof(v));
		c = __builtin_ia32_crc32di(c, v);
	}
	while (len--)
		c = __builtin_ia32_crc32qi((uint32_t)c, *p++);
	return (uint32_t)c;
}
#endif

/* Two steps of 4 bits for each byte */
static uint32_t
crc_table(uint32_t crc, const void *buf, size_t len)
{
	static const uint32_t t[16] = {
		0x00000000U, 0x105EC76FU, 0x20BD8EDEU, 0x30E349B1U,
		0x417B1DBCU, 0x5125DAD3U, 0x61C69362U, 0x7198540DU,
		0x82F63B78U, 0x92A8FC17U, 0xA24BB5A6U, 0xB21572C9U,
		0xC38D26C4U, 0xD3D3E1ABU, 0xE330A81AU, 0xF36E6F75U,
	};
	const uint8_t *p = buf;

	while (len--) {
		crc ^= *p++;
		crc = crc >> 4 ^ t[crc & 15];
		crc = crc >> 4 ^ t[crc & 15];
	}
	return crc;
}

static uint32_t
crc_add(uint32_t crc, const void *buf, size_t len)
{
#ifdef CRC_SSE
	if (__builtin_cpu_supports("sse4.2"))
		return crc_sse(crc, buf, len);
#endif
	return crc_table(crc, buf, len);
}
#endif

uint32_t
advfs5_crc32c(const void *buf, size_t len)
{
	return advfs5_crc32c_more(0, buf, len);
}

uint32_t
advfs5_crc32c_more(uint32_t crc, const void *buf, size_t len)
{
	return ~crc_add(~crc, buf, len);
}

uint32_t
advfs5_crc32c_hole(const void *buf, size_t len, size_t off)
{
	const uint8_t *p = buf;
	const uint32_t zero = 0;
	uint32_t crc;

	crc = crc_add(0xFFFFFFFFU, p, off);
	crc = crc_add(crc, &zero, sizeof(zero));
	off += sizeof(zero);
	return ~crc_add(crc, p + off, len - off);
}
