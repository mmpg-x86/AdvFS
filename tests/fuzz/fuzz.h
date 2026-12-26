/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * fuzz.h -- what the fuzzers for lib/advfs have in common
 *
 * Each fuzz_*.c has LLVMFuzzerTestOneInput(). With clang it is linked with
 * libFuzzer, and else with main.c, which only runs files.
 */

#ifndef _ADVFS_FUZZ_H
#define _ADVFS_FUZZ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

#define FUZZ_CHECK(x)							\
	do {								\
		if (!(x)) {						\
			fprintf(stderr, "%s:%d: wrong: %s\n", __FILE__,	\
			    __LINE__, #x);				\
			abort();					\
		}							\
	} while (0)

/*
 * A rule of the format that the library is known not to check. With FUZZ_STRICT
 * these fail too. When the library is changed, make it a FUZZ_CHECK().
 */
#ifdef FUZZ_STRICT
#define FUZZ_KNOWN(x)	FUZZ_CHECK(x)
#else
#define FUZZ_KNOWN(x)	((void)(x))
#endif

/* The input, from which numbers are taken. Behind its end there are zeros. */
struct fuzz_in {
	const uint8_t	*p;
	size_t		n;
};

static inline uint64_t
fuzz_bytes(struct fuzz_in *in, uint32_t bytes)
{
	uint64_t x = 0;
	uint32_t i;

	for (i = 0; i < bytes && in->n; i++, in->p++, in->n--)
		x |= (uint64_t)*in->p << 8 * i;
	return x;
}

static inline uint8_t
fuzz_u8(struct fuzz_in *in)
{
	return (uint8_t)fuzz_bytes(in, 1);
}

static inline uint16_t
fuzz_u16(struct fuzz_in *in)
{
	return (uint16_t)fuzz_bytes(in, 2);
}

/* A number of any size: small ones, those next to a power of 2, or all bits */
static inline uint64_t
fuzz_num(struct fuzz_in *in)
{
	uint8_t kind = fuzz_u8(in);

	switch (kind >> 6) {
	case 0:
		return kind & 0x3F;
	case 1:
		return (1ULL << (kind & 0x3F)) - 1 +
		    (uint64_t)(int64_t)(int8_t)fuzz_u8(in);
	case 2:
		return fuzz_bytes(in, 1 + (kind & 3));
	}
	return fuzz_bytes(in, 8);
}

/* 4, 16 or 64 KiB, mostly the first one */
static inline uint32_t
fuzz_blk_size(uint8_t kind)
{
	kind &= 7;
	return kind == 7 ? 65536 : kind == 6 ? 16384 : 4096;
}

/* Memory that ends where the block ends, and is aligned like a buffer */
static inline uint8_t *
fuzz_alloc(size_t size)
{
	uint8_t *p = NULL;

	FUZZ_CHECK(posix_memalign((void **)&p, 64, size) == 0);
	return p;
}

#endif /* _ADVFS_FUZZ_H */
