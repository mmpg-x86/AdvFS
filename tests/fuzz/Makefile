# SPDX-License-Identifier: GPL-2.0-only
# Fuzzers for lib/advfs, see README.md
#
#   make          with libFuzzer, needs clang and its runtime
#   make check    run the inputs in corpus/ and small changes of them, any compiler
#   make SAN=-fsanitize=memory OUT=build/msan
#                 for the use of memory that nobody has set, also needs clang
#   make seeds IMAGES="a.img b.img"
#                 make corpus/ again, from new volumes of mkfs_advfs

OUT      ?= build
FUZZERS   = hdr cell folder tree map index log newvol space
CHANGES  ?= 500
CLANG    ?= clang
CFLAGS   ?= -O1 -g -Wall -Wextra -Werror
SAN      ?= -fsanitize=address,undefined -fno-sanitize-recover=all
override CFLAGS += -std=c99 -D_POSIX_C_SOURCE=200809L -I../../include \
	-I../../lib/advfs/include $(SAN)
# With FUZZ_STRICT=1, also rules that are known not to be checked are failures
ifdef FUZZ_STRICT
override CFLAGS += -DFUZZ_STRICT
endif
# The checksums of x86 are much faster than those in C, which PORTABLE=1 tests
ifndef PORTABLE
ifneq ($(shell grep -s sse4_2 /proc/cpuinfo),)
override CFLAGS += -msse4.2
endif
endif

LIB  = $(wildcard ../../lib/advfs/advfs5_*.c)
HDRS = $(wildcard *.h ../../lib/advfs/include/advfs5_*.h ../../include/advfs/*.h)

.PHONY: all check seeds clean

all: $(FUZZERS:%=$(OUT)/fuzz_%)

$(OUT)/fuzz_%: fuzz_%.c $(LIB) $(HDRS)
	@mkdir -p $(OUT)
	$(CLANG) $(CFLAGS) -fsanitize=fuzzer -o $@ $< $(LIB)

$(OUT)/run_%: fuzz_%.c main.c $(LIB) $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $< main.c $(LIB)

check: $(FUZZERS:%=$(OUT)/run_%)
	@for f in $(FUZZERS); do \
		printf '  %-8s' $$f; \
		$(OUT)/run_$$f -r $(CHANGES) corpus/$$f/* || exit 1; \
	done

$(OUT)/seeds: seeds.c $(LIB) $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(LIB)

seeds: $(OUT)/seeds
	$(OUT)/seeds corpus $(IMAGES)

clean:
	rm -rf $(OUT)
