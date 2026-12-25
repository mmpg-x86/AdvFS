/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_cell5 -- checks of cells and folders of version 5
 *
 * The KUnit tests of the module use the same cases.
 */
#include <stdio.h>

#include "cell5_vectors.h"

int
main(void)
{
	size_t i, n = sizeof(cell5_vectors) / sizeof(cell5_vectors[0]);
	size_t na = sizeof(cell5_access_vectors) /
	    sizeof(cell5_access_vectors[0]);
	size_t nf = sizeof(folder5_vectors) / sizeof(folder5_vectors[0]);
	static uint8_t blk[4096];
	advfs5_cell_t c;
	const char *why;
	int bad = 0, line;

	for (i = 0; i < n; i++) {
		why = cell5_run(&cell5_vectors[i], &c);
		if (why) {
			printf("FAIL: %s: %s\n", cell5_vectors[i].name, why);
			bad++;
		}
	}
	for (i = 0; i < na; i++) {
		const struct cell5_access_vector *v = &cell5_access_vectors[i];

		cell5_make(&c, v->base);
		cell5_change((uint8_t *)&c, v->change);
		if (advfs5_cell_access(&c) != v->want) {
			printf("FAIL: access, case %zu\n", i);
			bad++;
		}
	}
	for (i = 0; i < nf; i++) {
		why = folder5_run(&folder5_vectors[i], blk);
		if (why) {
			printf("FAIL: %s: %s\n", folder5_vectors[i].name, why);
			bad++;
		}
	}
	line = cell5_run_owners(&c);
	if (line) {
		printf("FAIL: owners, case %d\n", line);
		bad++;
	}
	line = cell5_run_places();
	if (line) {
		printf("FAIL: places, line %d\n", line);
		bad++;
	}
	printf("%zu cells, %zu marks, %zu folders, %d failures\n", n, na, nf,
	    bad);
	return bad != 0;
}
