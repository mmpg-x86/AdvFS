# SPDX-License-Identifier: GPL-2.0-only
# tools/advfs-volume standalone Makefile, for Linux only
CC     ?= cc
CFLAGS ?= -O2 -g -fno-strict-aliasing -std=c99 -Wall -Wextra -Werror
# Always add required paths (works even when CFLAGS overridden by parent make)
override CFLAGS += -I../../include -I../../lib/advfs/include \
                   -I../../lib/userspace/include \
                   -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
PROG   = advfs-volume
LIBA   = ../../lib/advfs/libadvfs.a
LIBU   = ../../lib/userspace/libadvfs_userspace.a

.PHONY: all clean

all: $(LIBA) $(LIBU) $(PROG)

$(LIBA):
	$(MAKE) -C ../../lib/advfs CC=$(CC)

$(LIBU):
	$(MAKE) -C ../../lib/userspace CC=$(CC)

$(PROG): main.c $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -o $@ main.c $(LIBU) $(LIBA)

clean:
	rm -f $(PROG) *.o
