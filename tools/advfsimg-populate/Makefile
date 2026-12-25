# SPDX-License-Identifier: GPL-2.0-only
# tools/advfsimg-populate standalone Makefile
CC     ?= cc
CFLAGS ?= -std=c99 -Wall -Wextra -Werror
# Always add required paths (works even when CFLAGS overridden by parent make)
override CFLAGS += -I../../include -D_POSIX_C_SOURCE=200809L \
                   -D_FILE_OFFSET_BITS=64
PROG   = advfsimg-populate

.PHONY: all clean

all: $(PROG)

$(PROG): main.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(PROG) *.o
