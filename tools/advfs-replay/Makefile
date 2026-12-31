# SPDX-License-Identifier: GPL-2.0-only
# tools/advfs-replay standalone Makefile
CC     ?= cc
CFLAGS ?= -std=c99 -Wall -Wextra -Werror
# Always add required paths (works even when CFLAGS overridden by parent make)
override CFLAGS += -I../../include -I../../lib/userspace/include \
                   -D_POSIX_C_SOURCE=200809L -D_FILE_OFFSET_BITS=64
PROG   = advfs-replay
LIBU   = ../../lib/userspace/libadvfs_userspace.a

.PHONY: all clean

all: $(PROG)

# make there finds out if they are up to date
$(LIBU): FORCE
	$(MAKE) -C ../../lib/userspace CC=$(CC)

$(PROG): main.c $(LIBU)
	$(CC) $(CFLAGS) -o $@ main.c $(LIBU)

FORCE:

clean:
	rm -f $(PROG) *.o
