/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * main.c -- run a fuzzer without libFuzzer
 *
 * usage: fuzz_x [-r changes] file...
 *
 * Runs each file, and with -r also so many inputs that are made from it by simple
 * changes, always the same ones. This finds much less than libFuzzer, but any
 * compiler can build it.
 */

#include <unistd.h>

#include "fuzz.h"

#define MAX_INPUT	(1U << 17)

static uint64_t rnd_state;

static uint32_t
rnd(uint32_t n)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 7;
	rnd_state ^= rnd_state << 17;
	return (uint32_t)(rnd_state >> 33) % n;
}

/* In memory of just this size, so that reads behind the end are found */
static void
run(const uint8_t *data, size_t size)
{
	uint8_t *copy = malloc(size ? size : 1);

	FUZZ_CHECK(copy != NULL);
	memcpy(copy, data, size);
	(void)LLVMFuzzerTestOneInput(copy, size);
	free(copy);
}

static size_t
change(uint8_t *p, size_t n)
{
	static const uint8_t good[] = { 0, 1, 2, 7, 8, 0x7F, 0x80, 0xFF };
	uint32_t i, times = 1 + rnd(4);

	for (i = 0; i < times && n; i++) {
		size_t at = rnd((uint32_t)n);

		switch (rnd(5)) {
		case 0:
			p[at] ^= (uint8_t)(1U << rnd(8));
			break;
		case 1:
			p[at] = good[rnd(sizeof(good))];
			break;
		case 2:
			p[at] = (uint8_t)rnd(256);
			break;
		case 3:
			p[at] = (uint8_t)(p[at] + rnd(17) - 8);
			break;
		case 4:
			if (rnd(8) == 0)
				n = at;
			else
				memmove(p + at, p + rnd((uint32_t)n), 1);
			break;
		}
	}
	return n;
}

int
main(int argc, char **argv)
{
	static uint8_t data[MAX_INPUT], work[MAX_INPUT];
	unsigned long changes = 0, i, runs = 0;
	int c;

	while ((c = getopt(argc, argv, "r:")) != -1) {
		if (c != 'r')
			return 2;
		changes = strtoul(optarg, NULL, 10);
	}
	for (; optind < argc; optind++) {
		FILE *f = fopen(argv[optind], "rb");
		size_t n;

		if (f == NULL) {
			perror(argv[optind]);
			return 2;
		}
		n = fread(data, 1, sizeof(data), f);
		fclose(f);
		run(data, n);
		runs++;
		for (i = 0; i < changes; i++, runs++) {
			rnd_state = 88172645463325252ULL + i;
			(void)rnd(2);
			memcpy(work, data, n);
			run(work, change(work, n));
		}
	}
	printf("%lu inputs, no failures\n", runs);
	return 0;
}
