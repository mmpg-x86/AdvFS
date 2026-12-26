# SPDX-License-Identifier: GPL-2.0-only
# tools/defrag standalone Makefile, for Linux only
CC     ?= cc
CFLAGS ?= -O2 -g -fno-strict-aliasing -std=c99 -Wall -Wextra -Werror
override CFLAGS += -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
PROG   = defrag_advfs

.PHONY: all clean

all: $(PROG)

$(PROG): main.c
	$(CC) $(CFLAGS) -o $@ main.c

clean:
	rm -f $(PROG) *.o
