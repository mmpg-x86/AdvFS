/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_crc5 -- the checksum of version 5, with the instruction of the CPU and
 * with the table, against the one of the older versions
 */
#include <stdio.h>
#include <string.h>

#include "advfs/ods_validate.h"

/* Both ways are static */
#include "../../lib/advfs/advfs5_crc.c"

int
main(void)
{
	static uint8_t buf[65536 + 8], copy[300];
	uint32_t want, x = 1;
	size_t i, at, len, n = 0;
	int bad = 0;

	for (i = 0; i < sizeof(buf); i++) {
		x = x * 1103515245U + 12345U;
		buf[i] = (uint8_t)(x >> 16);
	}
	bad += advfs5_crc32c("123456789", 9) != 0xE3069283U;
	bad += ~crc_table(~0U, "123456789", 9) != 0xE3069283U;
	bad += advfs5_crc32c(buf, 0) != 0;
	for (at = 0; at < 8U; at++) {
		for (len = 0; len <= 65536U; len += len < 280U ? 1U : 21752U) {
			want = advfs_crc32c(buf + at, len);
			n++;
			if (advfs5_crc32c(buf + at, len) == want &&
			    ~crc_table(~0U, buf + at, len) == want &&
			    advfs5_crc32c_more(advfs5_crc32c(buf + at, len / 3U),
			    buf + at + len / 3U, len - len / 3U) == want)
				continue;
			printf("FAIL: %zu bytes at %zu\n", len, at);
			bad++;
		}
	}
	memcpy(copy, buf, sizeof(copy));
	for (at = 0; at + 4U <= sizeof(copy); at++) {
		memset(copy + at, 0, 4);
		if (advfs5_crc32c_hole(buf, sizeof(copy), at) !=
		    advfs_crc32c(copy, sizeof(copy))) {
			printf("FAIL: hole at %zu\n", at);
			bad++;
		}
		memcpy(copy + at, buf + at, 4);
	}
	printf("%zu checksums, %d failures\n", n, bad);
	return bad != 0;
}
