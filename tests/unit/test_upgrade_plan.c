/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_upgrade_plan -- the new side of volumes that the module has filled, also
 * with little free space and with free space in many pieces.
 *
 *	test_upgrade_plan [-v] [-r tries] [image...]
 *
 * Free pages are only taken in memory: the images stay as they are.
 */
#include <sys/stat.h>

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods.h"
#include "advfs_check.h"
#include "advfs_dom.h"
#include "advfs_jrnl.h"
#include "advfs_upgrade.h"

#ifndef IMAGES_DIR
#define IMAGES_DIR "../images"
#endif

static advfs_dom_t dom;
static FILE *text;		/* what the functions say */
static const char *image;
static int nfail;

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: line %d: %s: %s\n", __LINE__, image, #x);	\
		nfail++;						\
	}								\
} while (0)

#include "upgrade_build.h"

static uint32_t seed = 1;

static uint32_t
rnd(uint32_t n)
{
	seed = seed * 1103515245U + 12345U;
	return (seed >> 8) % n;
}

/* The pages that version 4 has free, in f, which gets their number */
static uint32_t
free_pages(uint32_t *f)
{
	const uint32_t pgs = dom.vol[0].pgs;
	advfs_sbm_page_t pg;
	uint32_t i, n = 0;

	for (i = 0; i < pgs; i++) {
		if (i % ADVFS_SBM_BITS == 0)
			CHECK(advfs_rsv_read(&dom, 1, ADVFS_RSV_SBM,
			    i / ADVFS_SBM_BITS, &pg) == ADVFS_E_OK);
		if ((ADVFS_R32(pg.map[i % ADVFS_SBM_BITS / 32U]) >>
		    i % 32U & 1U) == 0)
			f[n++] = i;
	}
	return n;
}

static void
take(uint32_t page)
{
	CHECK(advfs_sbm_modify(&dom, 1, page, 1, true) == ADVFS_E_OK);
}

static bool
enough(void)
{
	struct built b;
	bool ok;

	built_open(&b, NULL, text);
	CHECK(b.rc == ADVFS_E_OK);
	ok = b.plan.enough;
	/* A lack of space always has a reason */
	CHECK(ok == (b.plan.need <= b.plan.nfree && b.plan.longest == 0));
	built_close(&b);
	return ok;
}

/* Take pages from the end, up to the last one that can be missing */
static void
test_little(const uint32_t *f, uint32_t n)
{
	uint32_t lo = 0, hi = n, mid, i;

	/* lo pages are too few, and hi are enough */
	while (hi - lo > 1U) {
		mid = lo + (hi - lo) / 2U;
		for (i = mid; i < n; i++)
			take(f[i]);
		if (enough())
			hi = mid;
		else
			lo = mid;
		advfs_dom_discard(&dom);
	}
	for (i = hi; i < n; i++)
		take(f[i]);
	build_it(image, text);
	take(f[hi - 1U]);
	CHECK(!enough());
	advfs_dom_discard(&dom);
}

/* Only some pages stay free.  Whatever the plan says has to be true. */
static bool
test_random(const uint32_t *f, uint32_t n)
{
	const uint32_t most = 1U + rnd(1U + rnd(400)), share = rnd(100);
	/* The log needs one large piece */
	const uint32_t keep = rnd(n), len = rnd(700);
	uint32_t i, k;
	bool ok;

	for (i = 0; i < n; i += k) {
		const bool used = rnd(100) < share;

		for (k = 0; k < most && i + k < n; k++)
			if (used && (i + k < keep || i + k - keep >= len))
				take(f[i + k]);
	}
	built_index = rnd(2) == 1U;
	ok = enough();
	if (ok)
		build_it(image, text);
	advfs_dom_discard(&dom);
	return ok;
}

static void
test_image(uint32_t tries, bool verbose)
{
	char *paths[] = { NULL };
	advfs_check_opt_t opts;
	advfs_check_res_t res;
	uint32_t *f, n, i, built = 0;
	struct built b;

	paths[0] = strdup(image);
	CHECK(advfs_dom_open(&dom, paths, 1, 0) == ADVFS_E_OK);
	CHECK(advfs_upgrade_check(&dom, false, text) == ADVFS_E_OK);
	built_open(&b, image, text);
	CHECK(built_good(&b));
	if (b.rc == ADVFS_E_OK && b.plan.enough) {
		/* Version 4 does not notice: all of it is in free blocks */
		advfs_dom_t old = dom;
		char *copy[] = { b.copy };

		CHECK(advfs_dom_open(&dom, copy, 1, 0) == ADVFS_E_OK);
		memset(&opts, 0, sizeof(opts));
		opts.out = text;
		advfs_check(&dom, &opts, &res);
		CHECK(res.nerr == 0 && res.nleak == 0);
		advfs_dom_close(&dom);
		dom = old;
	}
	if (verbose)
		printf("%s: %" PRIu64 " blocks needed, %" PRIu64 " free, %"
		    PRIu64 " written\n", image, b.plan.need, b.plan.nfree,
		    b.nput);
	built_close(&b);

	built_index = true;
	build_it(image, text);

	f = malloc(dom.vol[0].pgs * sizeof(*f));
	CHECK(f != NULL);
	n = free_pages(f);
	if (tries > 0)
		test_little(f, n);
	for (i = 0; i < tries && nfail == 0; i++) {
		built += test_random(f, n);
		if (nfail > 0)
			printf("%s: try %" PRIu32 "\n", image, i);
	}
	if (verbose)
		printf("%s: %" PRIu32 " of %" PRIu32 " tries had enough "
		    "space\n", image, built, tries);
	/* Both cases are there */
	CHECK(tries < 20U || (built > 0 && built < tries));
	free(f);
	advfs_dom_close(&dom);
	free(paths[0]);
}

static const char *const images[] = {
	IMAGES_DIR "/clean_8m.img", IMAGES_DIR "/clean_64m.img",
	IMAGES_DIR "/upgrade_old.img", IMAGES_DIR "/upgrade_kinds.img",
	IMAGES_DIR "/upgrade_names.img", IMAGES_DIR "/upgrade_pieces.img",
};

int
main(int argc, char *argv[])
{
	bool verbose = false;
	uint32_t tries = 30;
	int i, opt;

	while ((opt = getopt(argc, argv, "vr:s:")) != -1) {
		if (opt == 'v')
			verbose = true;
		else if (opt == 'r')
			tries = (uint32_t)strtoul(optarg, NULL, 10);
		else if (opt == 's')
			seed = (uint32_t)strtoul(optarg, NULL, 10);
		else
			return 2;
	}
	text = verbose ? stdout : fopen("/dev/null", "w");
	if (text == NULL)
		return 1;
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (i = 0; optind == argc && i < (int)(sizeof(images) /
	    sizeof(images[0])) && nfail == 0; i++) {
		image = images[i];
		test_image(tries, verbose);
	}
	for (i = optind; i < argc && nfail == 0; i++) {
		image = argv[i];
		test_image(tries, verbose);
	}
	printf("test_upgrade_plan: %d failed\n", nfail);
	return nfail != 0;
}
