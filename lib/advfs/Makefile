# SPDX-License-Identifier: GPL-2.0-only
# lib/advfs standalone Makefile -- builds libadvfs.a
CC     ?= cc
CFLAGS ?= -std=c99 -Wall -Wextra -Werror
# Always add lib-local paths (works even when CFLAGS overridden from parent make)
override CFLAGS += -I../../include -Iinclude -D_POSIX_C_SOURCE=200809L
LIB    = libadvfs.a
OBJS   = advfs_bmt.o advfs_extents.o advfs_t64_log.o

.PHONY: all clean

all: $(LIB)

$(LIB): $(OBJS)
	ar rcs $@ $^

%.o: %.c $(wildcard include/*.h ../../include/advfs/*.h)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(LIB) $(OBJS)
