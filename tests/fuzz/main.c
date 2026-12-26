/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * main.c -- run a fuzzer without libFuzzer
 *
 * usage: fuzz_x [-r changes] file...
 *
 * Runs each file, and with -r also so many inputs that are made from it by simple
 * changes, always the same ones. This finds much less than libFuzzer, but any
 * compiler can build it. The input that fails is in ./failed-input then.
 */

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include "fuzz.h"

#define MAX_INPUT	(1U << 17)

static uint64_t rnd_state;

/* For a report when an input fails */
static const char *file;
static unsigned long number;
static const uint8_t *input;
static size_t input_size;

static void
put(const char *s)
{
	(void)!write(STDERR_FILENO, s, strlen(s));
}

/* Only what a signal handler may do */
static void
failed(int sig)
{
	char text[24], *p = text + sizeof(text) - 1;
	unsigned long n = number;
	int fd;

	*p = '\0';
	do
		*--p = (char)('0' + n % 10);
	while (n /= 10);
	put("failed: ");
	put(file);
	put(", change ");
	put(p);
	fd = open("failed-input", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0 && write(fd, input, input_size) == (ssize_t)input_size)
		put(", saved in failed-input");
	put("\n");
	(void)signal(sig, SIG_DFL);
	(void)raise(sig);
}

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
	input = data;
	input_size = size;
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

/* What the sanitizers ask at their start. Then a report of them comes to failed(). */
const char *__asan_default_options(void);
const char *__ubsan_default_options(void);

const char *
__asan_default_options(void)
{
	return "abort_on_error=1";
}

const char *
__ubsan_default_options(void)
{
	return "abort_on_error=1:print_stacktrace=1";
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
	/* The sanitizers call abort() too, see above */
	(void)signal(SIGABRT, failed);
	for (; optind < argc; optind++) {
		FILE *f = fopen(argv[optind], "rb");
		size_t n;

		if (f == NULL) {
			perror(argv[optind]);
			return 2;
		}
		n = fread(data, 1, sizeof(data), f);
		fclose(f);
		file = argv[optind];
		number = 0;
		run(data, n);
		runs++;
		for (i = 0; i < changes; i++, runs++) {
			rnd_state = 88172645463325252ULL + i;
			number = i + 1;
			(void)rnd(2);
			memcpy(work, data, n);
			run(work, change(work, n));
		}
	}
	printf("%lu inputs, no failures\n", runs);
	return 0;
}
