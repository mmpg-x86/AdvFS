/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_map5 -- changes of the map of a file of version 5
 *
 * usage: test_map5 [histories]
 */
#include <stdio.h>
#include <stdlib.h>

#include "map5_vectors.h"

int
main(int argc, char **argv)
{
	uint32_t seed, n = argc > 1 ? (uint32_t)atoi(argv[1]) : 300;
	uint32_t line, highest = 0, bad = 0;
	static struct map5_test t;

	for (seed = 1; seed <= n; seed++) {
		line = map5_run(&t, seed, 1500);
		if (line != 0 && bad++ < 10)
			printf("FAIL: history %u: map5_vectors.h:%u\n", seed,
			    line);
		if (t.highest > highest)
			highest = t.highest;
	}
	/* Else the test has not seen what it is for */
	if (highest < 5) {
		printf("FAIL: no tree was higher than %u\n", highest);
		bad++;
	}
	printf("%u histories, trees up to height %u, %u failures\n", n, highest,
	    bad);
	return bad != 0;
}
