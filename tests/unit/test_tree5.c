/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_tree5 -- blocks of trees of version 5
 *
 * The KUnit tests of the module use the same cases.
 */
#include <stdio.h>

#include "tree5_vectors.h"

int
main(void)
{
	size_t i, n = sizeof(tree5_vectors) / sizeof(tree5_vectors[0]);
	static uint8_t blk[4096];
	const char *why;
	int bad = 0;

	for (i = 0; i < n; i++) {
		why = tree5_run(&tree5_vectors[i], blk);
		if (why == NULL)
			continue;
		printf("FAIL: %s: %s\n", tree5_vectors[i].name, why);
		bad++;
	}
	i = (size_t)tree5_run_finds(blk);
	if (i != 0) {
		printf("FAIL: line or case %zu\n", i);
		bad++;
	}
	printf("%zu blocks, %d failures\n", n, bad);
	return bad != 0;
}
