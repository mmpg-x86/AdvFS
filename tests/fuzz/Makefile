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

.PHONY: all check check-image histories clean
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

clean:
	rm -f hist5 fuzz_fsck fuzz_fsck.img fuzz_new.img fuzz_one.img
	rm -f fuzz_two.1.img fuzz_two.2.img
