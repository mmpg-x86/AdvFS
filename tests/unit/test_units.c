/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_units -- between bytes and blocks, for all block sizes
 *
 * The KUnit tests of the module use the same numbers.
 */
#include <stdio.h>

#include "advfs/advfs_units.h"
#include "units_vectors.h"

static int bad;

static void
check(const struct units_vector *v, const char *what, uint64_t got,
    uint64_t want)
{
	if (got == want)
		return;
	printf("FAIL: %u bits, %llu bytes: %s is %llu, not %llu\n", v->bits,
	    (unsigned long long)v->bytes, what, (unsigned long long)got,
	    (unsigned long long)want);
	bad++;
}

int
main(void)
{
	size_t i, n = sizeof(units_vectors) / sizeof(units_vectors[0]);

	for (i = 0; i < n; i++) {
		const struct units_vector *v = &units_vectors[i];
		uint64_t whole = v->bytes - v->bytes % (1U << v->bits);

		check(v, "rounded down", advfs_bytes_to_blks(v->bytes, v->bits),
		    v->down);
		check(v, "rounded up",
		    advfs_bytes_to_blks_up(v->bytes, v->bits), v->up);
		check(v, "back in bytes",
		    advfs_blks_to_bytes(v->down, v->bits), whole);
		check(v, "in sectors",
		    advfs_blks_to_sectors(v->down, v->bits), whole / 512);
	}
	printf("%zu sizes, %d failures\n", n, bad);
	return bad != 0;
}
