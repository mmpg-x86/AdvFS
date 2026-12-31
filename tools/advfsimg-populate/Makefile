# SPDX-License-Identifier: GPL-2.0-only
# tools/advfsimg-populate standalone Makefile
CC     ?= cc
CFLAGS ?= -std=c99 -Wall -Wextra -Werror
# Always add required paths (works even when CFLAGS overridden by parent make)
override CFLAGS += -I../../include -I../../lib/advfs/include \
                   -I../../lib/userspace/include \
                   -D_POSIX_C_SOURCE=200809L -D_FILE_OFFSET_BITS=64
PROG   = advfsimg-populate
LIBA   = ../../lib/advfs/libadvfs.a
LIBU   = ../../lib/userspace/libadvfs_userspace.a

.PHONY: all clean

all: $(LIBA) $(LIBU) $(PROG)

# make there finds out if they are up to date
$(LIBA): FORCE
	$(MAKE) -C ../../lib/advfs CC=$(CC)

$(LIBU): FORCE
	$(MAKE) -C ../../lib/userspace CC=$(CC)

$(PROG): main.c $(LIBA) $(LIBU)
	$(CC) $(CFLAGS) -o $@ main.c $(LIBU) $(LIBA)

FORCE:

clean:
	rm -f $(PROG) *.o
