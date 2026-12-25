/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_edit5 -- changes of bitmaps, folders and cells of version 5
 *
 * usage: test_edit5 [histories]
 */
#include <stdio.h>
#include <stdlib.h>

#include "edit5_vectors.h"

int
main(int argc, char **argv)
{
	static const struct {
		const char	*name;
		uint32_t	(*run)(struct edit5_test *, uint32_t, uint32_t);
		uint32_t	changes;
	} tests[] = {
		{ "bits", edit5_bits, 40 },
		{ "names", edit5_folder, 400 },
		{ "records", edit5_cell, 400 },
	};
	uint32_t seed, i, line, n = argc > 1 ? (uint32_t)atoi(argv[1]) : 200;
	static struct edit5_test t;
	uint32_t bad = 0;

	for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		for (seed = 1; seed <= n; seed++) {
			line = tests[i].run(&t, seed, tests[i].changes);
			if (line != 0 && bad++ < 10)
				printf("FAIL: %s, history %u: edit5_vectors.h:%u\n",
				    tests[i].name, seed, line);
		}
	}
	printf("%u histories of each kind, %u failures\n", n, bad);
	return bad != 0;
}
