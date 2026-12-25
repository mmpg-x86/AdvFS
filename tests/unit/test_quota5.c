/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_quota5 -- use and limits of users and groups of version 5
 */
#include <stdio.h>

#include "quota5_vectors.h"

int
main(void)
{
	uint32_t line, bad = 0;
	size_t i;

	for (i = 0; i < QUOTA5_VECTORS; i++) {
		line = quota5_run(&quota5_vectors[i]);
		if (line != 0) {
			printf("FAIL: %s: quota5_vectors.h:%u\n",
			    quota5_vectors[i].what, line);
			bad++;
		}
	}
	printf("%zu changes, %u failures\n", QUOTA5_VECTORS, bad);
	return bad != 0;
}
