/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_hdr5 -- checks of the volume header of version 5
 *
 * The KUnit tests of the module use the same cases.
 */
#include <stdio.h>

#include "hdr5_vectors.h"

int
main(void)
{
	size_t i, n = sizeof(hdr5_vectors) / sizeof(hdr5_vectors[0]);
	size_t na = sizeof(hdr5_access_vectors) /
	    sizeof(hdr5_access_vectors[0]);
	advfs5_hdr_t h;
	int bad = 0;

	for (i = 0; i < n; i++) {
		const struct hdr5_vector *v = &hdr5_vectors[i];
		enum advfs5_hdr_state got = hdr5_run(v, &h);

		if (got == v->want)
			continue;
		printf("FAIL: %s: %s, not %s\n", v->name,
		    advfs5_hdr_strstate(got), advfs5_hdr_strstate(v->want));
		bad++;
	}
	for (i = 0; i < na; i++) {
		const struct hdr5_access_vector *v = &hdr5_access_vectors[i];

		hdr5_base(&h);
		h.incompat = ADVFS_W64(v->incompat);
		h.ro_compat = ADVFS_W64(v->ro_compat);
		h.log_incompat = ADVFS_W64(v->log_incompat);
		if (advfs5_hdr_access(&h, false) != v->clean ||
		    advfs5_hdr_access(&h, true) != v->replay) {
			printf("FAIL: marks, case %zu\n", i);
			bad++;
		}
	}
	printf("%zu headers, %zu marks, %d failures\n", n, na, bad);
	return bad != 0;
}
