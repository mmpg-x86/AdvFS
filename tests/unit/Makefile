# SPDX-License-Identifier: GPL-2.0-only
CC               ?= cc
CFLAGS           ?= -O2 -g -fno-strict-aliasing -std=c99 -Wall -Wextra -Werror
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
FSCK_PATH        ?= $(abspath ../../tools/fsck/fsck_advfs)
ADVFSDB_PATH     ?= $(abspath ../../tools/advfsdb/advfsdb)
POPULATE_PATH    ?= $(abspath ../../tools/advfsimg-populate/advfsimg-populate)
VRESTORE_PATH    ?= $(abspath ../../tools/advfs-vrestore/advfs-vrestore)
REPLAY_PATH      ?= $(abspath ../../tools/advfs-replay/advfs-replay)
IMAGES_DIR       ?= $(abspath ../images)
TESTS             = test_ods test_mkfs test_advfsdb_nav test_validate \
                    test_replay test_layout test_corrupt \
                    test_lib test_regress_001 test_bmtr_fs_stat test_dom \
                    test_check test_salvage test_fsck test_jrnl \
                    test_vrestore test_metadump test_compare test_units \
                    test_hdr5 test_crc5 test_blk5 test_log5 test_cell5 test_hdrs5 \
                    test_vol5 test_jrnl5 test_mkfs5 test_tree5 test_map5 \
                    test_edit5 test_upgrade test_upgrade_plan test_upgrade_run \
                    test_upgrade_back test_newvol5 test_quota5 test_index5

.PHONY: check clean all fixtures

all: $(TESTS)

# Images for test_layout and test_corrupt, new ones for each run
fixtures:
	@cd $(IMAGES_DIR) && \
	$(MKFS_PATH) -F -s 8m clean_8m.img && \
	$(MKFS_PATH) -F -s 64m clean_64m.img && \
	$(MKFS_PATH) -F -s 256m clean_256m.img && \
	$(MKFS_PATH) -F -s 64m -f userdata named_fileset.img
	@xz -dc ../old-volumes/1d1c797.clean.img.xz > $(IMAGES_DIR)/upgrade_old.img
	@xz -dc ../upgrade/kinds.img.xz > $(IMAGES_DIR)/upgrade_kinds.img
	@xz -dc ../upgrade/names.img.xz > $(IMAGES_DIR)/upgrade_names.img
	@xz -dc ../upgrade/pieces.img.xz > $(IMAGES_DIR)/upgrade_pieces.img

check: all fixtures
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

# A change of the format has to reach all tests
$(TESTS): $(wildcard ../../include/advfs/*.h ../../lib/userspace/include/*.h)

test_ods: test_ods.c
	$(CC) $(CFLAGS) -o $@ $<

test_mkfs: test_mkfs.c
	$(CC) $(CFLAGS) -DMKFS_PATH='"$(MKFS_PATH)"' -o $@ $<

test_advfsdb_nav: test_advfsdb_nav.c
	$(CC) $(CFLAGS) \
	    -DMKFS_PATH='"$(MKFS_PATH)"' \
	    -DADVFSDB_PATH='"$(ADVFSDB_PATH)"' \
	    -DPOPULATE_PATH='"$(POPULATE_PATH)"' \
	    -o $@ $<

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
	    -o $@ test_lib.c $(UNITY_SRC) $(LIBU) $(LIBA)

test_regress_001: test_regress_001.c $(UNITY_SRC) $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) \
	    -o $@ test_regress_001.c $(UNITY_SRC) $(LIBU) $(LIBA)

io_fault.so: io_fault.c
	$(CC) $(CFLAGS) -shared -fPIC -o $@ io_fault.c -ldl

test_fsck: test_fsck.c log_image.h hdr5_vectors.h io_fault.so $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -DFAULT_PATH='"$(abspath io_fault.so)"' \
	    -DFSCK_PATH='"$(FSCK_PATH)"' \
	    -DADVFSDB_PATH='"$(ADVFSDB_PATH)"' \
	    -DREPLAY_PATH='"$(REPLAY_PATH)"' -o $@ test_fsck.c \
	    $(LIBU) $(LIBA)

test_jrnl: test_jrnl.c log_image.h $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -o $@ test_jrnl.c $(LIBU) $(LIBA)

test_vrestore: test_vrestore.c eio_preload.so
	$(CC) $(CFLAGS) -D_XOPEN_SOURCE=700 -DVRESTORE_PATH='"$(VRESTORE_PATH)"' \
	    -DPRELOAD_PATH='"$(abspath eio_preload.so)"' -o $@ test_vrestore.c

test_metadump: test_metadump.c $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -D_XOPEN_SOURCE=700 \
	    -DMKFS_PATH='"$(MKFS_PATH)"' \
	    -DFSCK_PATH='"$(FSCK_PATH)"' \
	    -DADVFSDB_PATH='"$(ADVFSDB_PATH)"' \
	    -DPOPULATE_PATH='"$(POPULATE_PATH)"' -o $@ test_metadump.c \
	    $(LIBU) $(LIBA)

eio_preload.so: eio_preload.c
	$(CC) -std=c99 -Wall -Wextra -Werror -shared -fPIC -o $@ eio_preload.c

test_units: test_units.c units_vectors.h ../../include/advfs/advfs_units.h
	$(CC) $(CFLAGS) -o $@ test_units.c

test_hdr5: test_hdr5.c hdr5_vectors.h $(LIBA)
	$(CC) $(CFLAGS) -o $@ test_hdr5.c $(LIBA)

test_crc5: test_crc5.c ../../lib/advfs/advfs5_crc.c
	$(CC) $(CFLAGS) -o $@ test_crc5.c

test_blk5: test_blk5.c blk5_vectors.h $(LIBA)
	$(CC) $(CFLAGS) -o $@ test_blk5.c $(LIBA)

test_log5: test_log5.c log5_vectors.h $(LIBA)
	$(CC) $(CFLAGS) -o $@ test_log5.c $(LIBA)

test_hdrs5: test_hdrs5.c hdr5_vectors.h $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -o $@ test_hdrs5.c $(LIBU) $(LIBA)

test_vol5: test_vol5.c hdr5_vectors.h $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -DFSCK_PATH='"$(FSCK_PATH)"' \
	    -DADVFSDB_PATH='"$(ADVFSDB_PATH)"' -o $@ test_vol5.c $(LIBU) $(LIBA)

test_jrnl5: test_jrnl5.c hdr5_vectors.h io_fault.so $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -DFAULT_PATH='"$(abspath io_fault.so)"' \
	    -DADVFSDB_PATH='"$(ADVFSDB_PATH)"' \
	    -DREPLAY_PATH='"$(REPLAY_PATH)"' -o $@ test_jrnl5.c $(LIBU) $(LIBA)

test_mkfs5: test_mkfs5.c io_fault.so $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -DMKFS_PATH='"$(MKFS_PATH)"' \
	    -DFAULT_PATH='"$(abspath io_fault.so)"' \
	    -DFSCK_PATH='"$(FSCK_PATH)"' \
	    -DADVFSDB_PATH='"$(ADVFSDB_PATH)"' \
	    -DREPLAY_PATH='"$(REPLAY_PATH)"' -o $@ test_mkfs5.c $(LIBU) $(LIBA)

test_cell5: test_cell5.c cell5_vectors.h $(LIBA)
	$(CC) $(CFLAGS) -o $@ test_cell5.c $(LIBA)

test_edit5: test_edit5.c edit5_vectors.h $(LIBA)
	$(CC) $(CFLAGS) -o $@ test_edit5.c $(LIBA)

test_index5: test_index5.c index5_vectors.h $(LIBA)
	$(CC) $(CFLAGS) -o $@ test_index5.c $(LIBA)

test_map5: test_map5.c map5_vectors.h $(LIBA)
	$(CC) $(CFLAGS) -o $@ test_map5.c $(LIBA)

test_newvol5: test_newvol5.c newvol5_vectors.h $(LIBA)
	$(CC) $(CFLAGS) -o $@ test_newvol5.c $(LIBA)

test_quota5: test_quota5.c quota5_vectors.h $(LIBA)
	$(CC) $(CFLAGS) -o $@ test_quota5.c $(LIBA)

test_tree5: test_tree5.c tree5_vectors.h $(LIBA)
	$(CC) $(CFLAGS) -o $@ test_tree5.c $(LIBA)

test_check: test_check.c $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -o $@ test_check.c $(LIBU) $(LIBA)

test_upgrade: test_upgrade.c upgrade_build.h $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -DFSCK_PATH='"$(FSCK_PATH)"' -o $@ test_upgrade.c \
	    $(LIBU) $(LIBA)

test_upgrade_plan: test_upgrade_plan.c upgrade_build.h $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -o $@ test_upgrade_plan.c $(LIBU) $(LIBA)

test_upgrade_run: test_upgrade_run.c upgrade_rec.h $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -DFSCK_PATH='"$(FSCK_PATH)"' \
	    -DMKFS_PATH='"$(MKFS_PATH)"' -o $@ test_upgrade_run.c \
	    $(LIBU) $(LIBA)

test_upgrade_back: test_upgrade_back.c upgrade_rec.h $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -DFSCK_PATH='"$(FSCK_PATH)"' \
	    -DMKFS_PATH='"$(MKFS_PATH)"' -o $@ test_upgrade_back.c \
	    $(LIBU) $(LIBA)

test_salvage: test_salvage.c $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -DMKFS_PATH='"$(MKFS_PATH)"' -o $@ test_salvage.c \
	    $(LIBU) $(LIBA)

test_compare: test_compare.c $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -DMKFS_PATH='"$(MKFS_PATH)"' \
	    -DPOPULATE_PATH='"$(POPULATE_PATH)"' -o $@ test_compare.c \
	    $(LIBU) $(LIBA)

test_bmtr_fs_stat: test_bmtr_fs_stat.c
	$(CC) $(CFLAGS) -o $@ test_bmtr_fs_stat.c

test_dom: test_dom.c $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -o $@ test_dom.c $(LIBU) $(LIBA)

$(LIBA):
	$(MAKE) -C ../../lib/advfs CC=$(CC)

$(LIBU):
	$(MAKE) -C ../../lib/userspace CC=$(CC)

clean:
	rm -f $(TESTS) *.o *.so
