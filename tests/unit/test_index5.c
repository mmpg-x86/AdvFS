/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_index5 -- the index of a folder of version 5
 *
 * usage: test_index5 [histories]
 */
#include <stdio.h>
#include <stdlib.h>

#include "index5_vectors.h"

int
main(int argc, char **argv)
{
	uint32_t seed, n = argc > 1 ? (uint32_t)atoi(argv[1]) : 300;
	uint32_t line, highest = 0, same = 0, bad = 0;
	static struct index5_test t;

	for (seed = 0; seed < INDEX5_HASHES; seed++) {
		line = index5_hash_run(&index5_hashes[seed]);
		if (line != 0 && ++bad)
			printf("FAIL: hash %u: index5_vectors.h:%u\n", seed,
			    line);
	}
	for (seed = 0; seed < INDEX5_DAMAGES; seed++) {
		line = index5_damaged(&t, (enum index5_damage)seed);
		if (line != 0 && ++bad)
			printf("FAIL: damage %u: index5_vectors.h:%u\n", seed,
			    line);
	}
	for (seed = 1; seed <= n; seed++) {
		line = index5_run(&t, seed, 2000);
		if (line != 0 && bad++ < 10)
			printf("FAIL: history %u: index5_vectors.h:%u\n", seed,
			    line);
		if (t.highest > highest)
			highest = t.highest;
		if (t.same > same)
			same = t.same;
	}
	/* Else the test has not seen what it is for */
	if (highest < 5 || same < 10) {
		printf("FAIL: trees up to height %u, %u names with one hash\n",
		    highest, same);
		bad++;
	}
	printf("%u histories, trees up to height %u, %u names with one hash, %u failures\n",
	    n, highest, same, bad);
	return bad != 0;
}
