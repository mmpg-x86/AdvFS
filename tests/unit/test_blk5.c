/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_blk5 -- the header of the metadata blocks of version 5
 *
 * The KUnit tests of the module use the same cases.
 */
#include <stdio.h>

#include "blk5_vectors.h"

int
main(void)
{
	static const uint32_t sizes[] = { 4096, 16384, 65536 };
	static uint8_t blk[65536];
	size_t i, k, n = sizeof(blk5_vectors) / sizeof(blk5_vectors[0]);
	size_t na = sizeof(blk5_addr_vectors) / sizeof(blk5_addr_vectors[0]);
	int bad = 0;

	for (i = 0; i < 2 * n * 3; i++) {
		const struct blk5_vector *v = &blk5_vectors[i / 6];
		bool scan = i & 1;
		enum advfs5_blk_state got, want = scan ? v->scan : v->want;

		k = i / 2 % 3;
		got = blk5_run(v, blk, sizes[k], scan);
		if (got == want)
			continue;
		printf("FAIL: %s, %u bytes%s: %s, not %s\n", v->name, sizes[k],
		    scan ? ", scan" : "", advfs5_blk_strstate(got),
		    advfs5_blk_strstate(want));
		bad++;
	}
	if (advfs5_blk_check(blk, 127, blk5_uuid, BLK5_ADDR, NULL) !=
	    ADVFS5_BLK_NONE) {
		printf("FAIL: too small\n");
		bad++;
	}
	if (blk5_golden(blk) != BLK5_GOLDEN_CRC) {
		printf("FAIL: checksum\n");
		bad++;
	}
	for (i = 0; i < na; i++) {
		const struct blk5_addr_vector *v = &blk5_addr_vectors[i];
		uint64_t addr = advfs5_addr(v->vd, v->blk);

		if (addr != v->addr || advfs5_addr_valid(addr) != !!v->addr ||
		    (addr && (advfs5_addr_vd(addr) != v->vd ||
		    advfs5_addr_blk(addr) != v->blk))) {
			printf("FAIL: address, case %zu\n", i);
			bad++;
		}
	}
	printf("%zu blocks, %zu addresses, %d failures\n", n, na, bad);
	return bad != 0;
}
