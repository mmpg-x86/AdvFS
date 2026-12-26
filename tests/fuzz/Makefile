# SPDX-License-Identifier: GPL-2.0-only
# Damages volumes at random, in memory, and repairs them.  Built with the
# sanitizers, so it compiles the library sources itself.
CC      ?= cc
CFLAGS   = -std=c99 -Wall -Wextra -Werror -O1 -g \
           -fsanitize=address,undefined -fno-sanitize-recover=undefined \
           -I../../include -I../../lib/advfs/include \
           -I../../lib/userspace/include \
           -D_XOPEN_SOURCE=700 -D_DEFAULT_SOURCE -D_FILE_OFFSET_BITS=64
LIB      = ../../lib/userspace
SRCS     = $(addprefix $(LIB)/advfs_,dom.c jrnl.c check.c props.c io_posix.c \
               scramble.c) \
           $(wildcard $(LIB)/advfs5_*.c ../../lib/advfs/advfs5_*.c)
MKFS    ?= ../../tools/mkfs/mkfs_advfs
FILL    ?= ../../tools/advfsimg-populate/advfsimg-populate
FSCK    ?= ../../tools/fsck/fsck_advfs
SEED    ?= 1
RUNS    ?= 1000
# So many processes share the files whose references are damaged
JOBS    ?= $(shell nproc 2>/dev/null || echo 4)
# Every which file it is
STEP    ?= $(JOBS)

# A new volume, and two that the kernel module has written: with files in many
# extents and extended attributes, the second one with two volumes
OLD      = ../old-volumes/1d1c797
VOL_NEW  = fuzz_new.img
VOL_ONE  = fuzz_one.img
VOL_TWO  = fuzz_two.1.img fuzz_two.2.img

# Runs of hist5 in each of these processes, for 16 and 64 KiB each
HISTS   ?= 200
SEEDS   ?= 1 2 3 4 5 6
DEV5     = -DMKFS_PATH='"$(abspath $(MKFS))"' \
           -DFSCK_PATH='""' -DADVFSDB_PATH='""' -DREPLAY_PATH='""' \
           -DFAULT_PATH='""'

# The volumes of all old formats, with one piece of damage in their metadata at a
# time, or two that belong together.  These are always the same OLD_COUNT for each
# volume, OLD_LONG in a run of about five minutes, or others with another
# OLD_FIRST.
OLD_DIR   = old
OLD_COUNT ?= 300
OLD_LONG  ?= 2000
OLD_FIRST ?= 0
OLD_N     = $$(ls $(OLD_DIR)/*.img | grep -vc '[.]2[.]img')
# All that tests/old-volumes has
OLD_LEAST = $$(ls ../old-volumes/*.img.xz | grep -vc '[.]2[.]img')
# More of Tru64 than tests/old-volumes has
OLD_MADE  = v4-clone v4-proplists v4-volumes v4-dirtylog v3-half-raised
OLD_SRCS  = $(filter-out %/advfs_io_posix.c %/advfs_vdump.c, \
               $(wildcard $(LIB)/*.c)) \
            $(wildcard ../../lib/advfs/*.c) ../../tools/fsck/v5.c
OLD_FLAGS = $(filter-out -D_XOPEN_SOURCE=700 -D_DEFAULT_SOURCE,$(CFLAGS)) \
           -D_POSIX_C_SOURCE=200809L -I../../tools/fsck
OLD_DEPS = fuzz_old.c $(OLD_SRCS) ../../tools/fsck/main.c \
           $(wildcard ../../lib/*/include/*.h ../../include/advfs/*.h)
CLANG    ?= clang
# All calls that make or change something by name go through fuzz_copy.c
COPY_COUNT ?= 100
COPY_SRCS = migrate_main.c $(OLD_SRCS)
COMMA     = ,
COPY_WRAP = $(addprefix -Wl$(COMMA)--wrap=,openat openat64 open open64 mkdir \
               mkdirat symlinkat linkat mkfifoat mknodat unlinkat fchownat \
               fchmodat utimensat lsetxattr pwrite64)
COPY_DEPS = fuzz_copy.c migrate_main.c ../../tools/advfs-migrate/main.c \
            $(OLD_DEPS)

.PHONY: all check check-image check-old check-old-long check-copy histories \
	clean
.DELETE_ON_ERROR:

all: fuzz_fsck

fuzz_fsck: fuzz_fsck.c $(SRCS) $(wildcard ../../lib/*/include/*.h ../../include/advfs/*.h)
	$(CC) $(CFLAGS) -o $@ fuzz_fsck.c $(SRCS)

# Uses the volume and the helpers of a unit test
hist5: hist5.c ../unit/test_mkfs5.c $(SRCS) $(wildcard ../../lib/*/include/*.h ../../include/advfs/*.h)
	$(CC) $(CFLAGS) $(DEV5) -o $@ hist5.c $(SRCS)

# How often fsck_advfs -y cannot repair a volume of version 5 with a damaged log
histories: hist5 $(MKFS) $(FSCK)
	for k in 16 64; do for s in $(SEEDS); do \
	    echo $$k $(HISTS) $$s $(abspath $(FSCK)); done; done | \
	    xargs -P $(JOBS) -L 1 ./hist5

fuzz_new.img: $(MKFS) $(FILL)
	$(MKFS) -F -s 64m $@ >/dev/null
	$(FILL) $@ >/dev/null

fuzz_one.img: $(OLD).clean.img.xz
	xz -dc $< >$@

# This one was not unmounted, so its journal has to be replayed
fuzz_two.2.img: $(OLD).two.1.img.xz $(OLD).two.2.img.xz $(FSCK)
	xz -dc $(OLD).two.1.img.xz >fuzz_two.1.img
	xz -dc $(OLD).two.2.img.xz >$@
	$(FSCK) -p $(VOL_TWO) >/dev/null || test $$? -eq 1

fuzz_two.1.img: fuzz_two.2.img

# IMAGE: other volumes, copies of all those of a domain in use
ifdef IMAGE
check: check-image
else
check: fuzz_fsck $(VOL_NEW) $(VOL_ONE) $(VOL_TWO)
	./fuzz_fsck $(SEED) $(RUNS) $(VOL_NEW)
	$(MAKE) check-image IMAGE="$(VOL_ONE)"
	$(MAKE) check-image IMAGE="$(VOL_TWO)"
endif

check-image: fuzz_fsck $(IMAGE)
	./fuzz_fsck $(SEED) $(RUNS) $(IMAGE)
	seq 0 $$(($(JOBS) - 1)) | \
	    xargs -P $(JOBS) -I N ./fuzz_fsck refs N $(STEP) $(IMAGE)

$(OLD_DIR)/ready: $(wildcard ../old-volumes/*.img.xz ../tru64-image/*tru64*.py)
	mkdir -p $(OLD_DIR)
	PYTHONDONTWRITEBYTECODE=1 python3 ../tru64-image/mktru64.py $(OLD_DIR) \
	    $(OLD_MADE) >/dev/null
	for f in ../old-volumes/*.img.xz; do \
		xz -dc $$f | dd conv=sparse bs=64k status=none \
		    of=$(OLD_DIR)/$$(basename $$f .xz) || exit 1; \
	done
	touch $@

sweep_old: $(OLD_DEPS)
	$(CC) $(OLD_FLAGS) -DSWEEP -o $@ fuzz_old.c $(OLD_SRCS)

# One line for each volume, or more if something is wrong
check-old: sweep_old $(OLD_DIR)/ready
	seq 0 $$(($(OLD_N) - 1)) | ADVFS_FUZZ_IMAGES=$(OLD_DIR) xargs -P $(JOBS) \
	    -I N ./sweep_old N $(OLD_FIRST) 1 $(OLD_COUNT) 2>&1 | \
	    grep -a 'failures\|is lost\|: wrong\|status\|Sanitizer\|runtime\|says\|left:\|contents of\|has a block\|has mode\|cannot repair [0-9]\|no test' | \
	    tee old.log
	test $$(grep -ac ', 0 failures' old.log) -eq $(OLD_N)
	test $(OLD_N) -ge $(OLD_LEAST)

check-old-long:
	$(MAKE) check-old OLD_COUNT=$(OLD_LONG)

# With libFuzzer: ADVFS_FUZZ_IMAGES=old ./fuzz_old -close_fd_mask=2 -max_len=160 DIR
fuzz_old: $(OLD_DEPS)
	$(CLANG) $(filter-out -Werror,$(OLD_FLAGS)) -fsanitize=fuzzer \
	    -o $@ fuzz_old.c $(OLD_SRCS)

sweep_copy: $(COPY_DEPS)
	$(CC) $(OLD_FLAGS) -DSWEEP -o $@ fuzz_copy.c $(COPY_SRCS) $(COPY_WRAP)

# The same damage, but the files are copied to a directory in /dev/shm
check-copy: sweep_copy $(OLD_DIR)/ready
	seq 0 $$(($(OLD_N) - 1)) | ADVFS_FUZZ_IMAGES=$(OLD_DIR) xargs -P $(JOBS) \
	    -I N ./sweep_copy N $(OLD_FIRST) 1 $(COPY_COUNT) 2>&1 | \
	    grep -a 'failures\|, exit\|: wrong\|status\|Sanitizer\|runtime\|no test' | \
	    tee copy.log
	test $$(grep -ac ', 0 failures' copy.log) -eq $(OLD_N)

fuzz_copy: $(COPY_DEPS)
	$(CLANG) $(filter-out -Werror,$(OLD_FLAGS)) -fsanitize=fuzzer \
	    -o $@ fuzz_copy.c $(COPY_SRCS) $(COPY_WRAP)

# The unpacked volumes in $(OLD_DIR) stay
clean:
	rm -f hist5 fuzz_fsck fuzz_fsck.img fuzz_new.img fuzz_one.img
	rm -f fuzz_two.1.img fuzz_two.2.img
	rm -f fuzz_old sweep_old old.log fuzz_copy sweep_copy copy.log
