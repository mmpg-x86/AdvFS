/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_newvol5 -- the metadata of volumes that are added in version 5
 */
#include <stdio.h>

#include "newvol5_vectors.h"

static struct newvol5_test t;

int
main(void)
{
	uint32_t line, bad = 0;
	size_t i;

	for (i = 0; i < NEWVOL5_VECTORS; i++) {
		line = newvol5_run(&t, &newvol5_vectors[i]);
		if (line != 0) {
			printf("FAIL: %s: newvol5_vectors.h:%u\n",
			    newvol5_vectors[i].what, line);
			bad++;
		}
	}
	printf("%zu volumes, %u failures\n", NEWVOL5_VECTORS, bad);
	return bad != 0;
}
