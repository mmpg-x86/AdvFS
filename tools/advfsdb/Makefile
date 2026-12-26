# SPDX-License-Identifier: GPL-2.0-only
# tools/advfsdb standalone Makefile
CC     ?= cc
CFLAGS ?= -O2 -g -fno-strict-aliasing -std=c99 -Wall -Wextra -Werror
# Always add required paths (works even when CFLAGS overridden by parent make)
override CFLAGS += -I../../include -I../../lib/advfs/include \
                   -I../../lib/userspace/include \
                   -D_POSIX_C_SOURCE=200809L -D_FILE_OFFSET_BITS=64
PROG   = advfsdb
SRCS   = main.c v5.c v5files.c
LIBA   = ../../lib/advfs/libadvfs.a
LIBU   = ../../lib/userspace/libadvfs_userspace.a

.PHONY: all clean

all: $(LIBA) $(LIBU) $(PROG)

$(LIBA):
	$(MAKE) -C ../../lib/advfs CC=$(CC)

$(LIBU):
	$(MAKE) -C ../../lib/userspace CC=$(CC)

$(PROG): $(SRCS) advfsdb.h $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LIBU) $(LIBA)

clean:
	rm -f $(PROG) *.o
