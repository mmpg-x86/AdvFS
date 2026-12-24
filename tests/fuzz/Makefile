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
SEED    ?= 1
RUNS    ?= 1000
# Every which file has its references damaged
STEP    ?= 1
# Other volumes than a new one: copies of all those of a domain in use
IMAGE   ?= fuzz_fsck.img

.PHONY: all check clean

all: fuzz_fsck

fuzz_fsck: fuzz_fsck.c $(SRCS) $(wildcard $(LIB)/include/*.h ../../include/advfs/*.h)
	$(CC) $(CFLAGS) -o $@ fuzz_fsck.c $(SRCS)

fuzz_fsck.img: $(MKFS) $(FILL)
	$(MKFS) -s 64m $@ >/dev/null
	$(FILL) $@ >/dev/null || { rm -f $@; false; }

check: fuzz_fsck $(IMAGE)
	./fuzz_fsck $(SEED) $(RUNS) $(IMAGE)
	./fuzz_fsck refs 0 $(STEP) $(IMAGE)

clean:
	rm -f fuzz_fsck fuzz_fsck.img
