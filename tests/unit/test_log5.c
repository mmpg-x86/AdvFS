/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_log5 -- the log of version 5
 *
 * The KUnit tests of the module use the same cases.
 */
#include <stdio.h>

#include "log5_vectors.h"

int
main(void)
{
	static struct log5_mem mem;
	size_t i, n = sizeof(log5_vectors) / sizeof(log5_vectors[0]);
	size_t ng = sizeof(log5_geo_vectors) / sizeof(log5_geo_vectors[0]);
	uint32_t rule = log5_run_rules();
	uint32_t unseen = log5_run_errors(&mem);
	int bad = 0;

	for (i = 0; i < n; i++) {
		const char *why = log5_run(&log5_vectors[i], &mem);

		if (why) {
			printf("FAIL: %s: %s\n", log5_vectors[i].name, why);
			bad++;
		}
	}
	for (i = 0; i < ng; i++) {
		if (advfs5_log_geo_valid(&log5_geo_vectors[i].geo) !=
		    log5_geo_vectors[i].valid) {
			printf("FAIL: geometry, case %zu\n", i);
			bad++;
		}
	}
	if (rule) {
		printf("FAIL: what may be written, step %u\n", rule);
		bad++;
	}
	if (unseen) {
		printf("FAIL: an error of read %u is not noticed\n", unseen);
		bad++;
	}
	printf("%zu logs, %zu geometries, %d failures\n", n, ng, bad);
	return bad != 0;
}
