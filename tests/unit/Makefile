# SPDX-License-Identifier: GPL-2.0-only
CC               ?= cc
CFLAGS           ?= -std=c99 -Wall -Wextra -Werror
override CFLAGS  += -I../../include \
                    -I../../lib/advfs/include \
                    -I../../lib/userspace/include \
                    -I../unity \
                    -DIMAGES_DIR='"$(IMAGES_DIR)"' \
                    -D_POSIX_C_SOURCE=200809L
LIBA              = ../../lib/advfs/libadvfs.a
LIBU              = ../../lib/userspace/libadvfs_userspace.a
UNITY_SRC         = ../unity/unity.c
MKFS_PATH        ?= $(abspath ../../tools/mkfs/mkfs_advfs)
REPLAY_PATH      ?= $(abspath ../../tools/advfs-replay/advfs-replay)
IMAGES_DIR       ?= $(abspath ../images)
TESTS             = test_ods test_mkfs test_advfsdb_nav test_validate \
                    test_replay test_layout test_corrupt \
                    test_lib test_regress_001 test_bmtr_fs_stat

.PHONY: check clean all

all: $(TESTS)

check: all
	@echo "=== Running unit tests ==="
	@for t in $(TESTS); do \
		printf "  %-30s" "$$t:"; \
		if ./$$t > /tmp/$$t.log 2>&1; then \
			echo "PASS"; \
		else \
			rc=$$?; \
			if [ "$$rc" = "77" ]; then \
				echo "SKIP"; \
			else \
				echo "FAIL"; cat /tmp/$$t.log; exit 1; \
			fi; \
		fi; \
	done
	@echo "=== All tests passed ==="

test_ods: test_ods.c
	$(CC) $(CFLAGS) -o $@ $<

test_mkfs: test_mkfs.c
	$(CC) $(CFLAGS) -DMKFS_PATH='"$(MKFS_PATH)"' -o $@ $<

test_advfsdb_nav: test_advfsdb_nav.c
	$(CC) $(CFLAGS) -o $@ $<

test_validate: test_validate.c
	$(CC) $(CFLAGS) -o $@ $<

test_replay: test_replay.c
	$(CC) $(CFLAGS) \
	    -DMKFS_PATH='"$(MKFS_PATH)"' \
	    -DREPLAY_PATH='"$(REPLAY_PATH)"' \
	    -o $@ $<

test_layout: test_layout.c
	$(CC) $(CFLAGS) \
	    -DMKFS_PATH='"$(MKFS_PATH)"' \
	    -o $@ $<

test_corrupt: test_corrupt.c
	$(CC) $(CFLAGS) \
	    -o $@ $<

test_lib: test_lib.c $(UNITY_SRC) $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) \
	    -o $@ test_lib.c $(UNITY_SRC) $(LIBA) $(LIBU)

test_regress_001: test_regress_001.c $(UNITY_SRC) $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) \
	    -o $@ test_regress_001.c $(UNITY_SRC) $(LIBA) $(LIBU)

$(LIBA):
	$(MAKE) -C ../../lib/advfs CC=$(CC)

$(LIBU):
	$(MAKE) -C ../../lib/userspace CC=$(CC)

clean:
	rm -f $(TESTS) *.o
