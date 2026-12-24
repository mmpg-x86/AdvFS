# SPDX-License-Identifier: GPL-2.0-only
# tests/integration standalone Makefile
CC      ?= cc
CFLAGS   = -std=c99 -Wall -Wextra -Werror -D_POSIX_C_SOURCE=200809L -I../../include

MKFS_PATH    ?= $(abspath ../../tools/mkfs/mkfs_advfs)
ADVFSDB_PATH ?= $(abspath ../../tools/advfsdb/advfsdb)
FSCK_PATH    ?= $(abspath ../../tools/fsck/fsck_advfs)
REPLAY_PATH  ?= $(abspath ../../tools/advfs-replay/advfs-replay)

TESTS = test_full_pipeline

.PHONY: all check clean

all: $(TESTS)

check: all
	@echo "=== Running integration tests ==="
	@for t in $(TESTS); do \
		printf "  %-36s" "$$t:"; \
		if ./$$t > /tmp/$$t.log 2>&1; then \
			echo "PASS"; \
		elif grep -q '^  SKIP:' /tmp/$$t.log 2>/dev/null; then \
			echo "SKIP"; \
		else \
			echo "FAIL"; cat /tmp/$$t.log; exit 1; \
		fi; \
	done
	@echo "=== Integration tests done ==="

test_full_pipeline: test_full_pipeline.c
	$(CC) $(CFLAGS) \
	    -DMKFS_PATH='"$(MKFS_PATH)"' \
	    -DADVFSDB_PATH='"$(ADVFSDB_PATH)"' \
	    -DFSCK_PATH='"$(FSCK_PATH)"' \
	    -DREPLAY_PATH='"$(REPLAY_PATH)"' \
	    -o $@ $<

clean:
	rm -f $(TESTS) *.o
