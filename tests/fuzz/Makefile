# SPDX-License-Identifier: GPL-2.0-only
# Damages volumes at random, in memory, and repairs them.  Built with the
# sanitizers, so it compiles the library sources itself.
CC      ?= cc
CFLAGS   = -std=c99 -Wall -Wextra -Werror -O1 -g \
           -fsanitize=address,undefined -fno-sanitize-recover=undefined \
           -I../../include -I../../lib/userspace/include \
           -D_XOPEN_SOURCE=700 -D_DEFAULT_SOURCE -D_FILE_OFFSET_BITS=64
LIB      = ../../lib/userspace
SRCS     = $(addprefix $(LIB)/advfs_,dom.c jrnl.c check.c props.c io_posix.c)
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

.PHONY: all check check-image clean
.DELETE_ON_ERROR:

all: fuzz_fsck

fuzz_fsck: fuzz_fsck.c $(SRCS) $(wildcard $(LIB)/include/*.h ../../include/advfs/*.h)
	$(CC) $(CFLAGS) -o $@ fuzz_fsck.c $(SRCS)

fuzz_new.img: $(MKFS) $(FILL)
	$(MKFS) -F -s 64m $@ >/dev/null
	$(FILL) $@ >/dev/null

fuzz_empty.img: $(MKFS)
	$(MKFS) -F -s 64m $@ >/dev/null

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

.PHONY: compare
# OLD_FSCK: an older fsck_advfs.  The new one must keep every file it keeps.
compare: damage fuzz_empty.img $(FSCK)
	./compare.py -j $(JOBS) $(OLD_FSCK) $(FSCK) $(SEED) $(RUNS)

# It adds files with the functions of the unit test, which starts the tools
LIBS     = $(LIB)/libadvfs_userspace.a ../../lib/advfs/libadvfs.a
DAMAGE_CFLAGS = -std=c99 -Wall -Wextra -Werror -O2 -I../../include \
           -I../../lib/advfs/include -I../../lib/userspace/include -I../unity \
           -D_XOPEN_SOURCE=700 -D_DEFAULT_SOURCE -D_FILE_OFFSET_BITS=64 \
           -DIMAGES_DIR='"../images"' -DFSCK_PATH='"false"' \
           -DREPLAY_PATH='"false"' -DADVFSDB_PATH='"false"' \
           -DMKFS_PATH='"false"' \
           -DFAULT_PATH='"false"'

damage: damage.c ../unit/test_fsck.c $(LIBS)
	$(CC) $(DAMAGE_CFLAGS) -o $@ damage.c $(LIBS)

clean:
	rm -f damage fuzz_fsck fuzz_fsck.img fuzz_empty.img fuzz_new.img fuzz_one.img
	rm -f fuzz_two.1.img fuzz_two.2.img
