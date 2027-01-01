# SPDX-License-Identifier: GPL-2.0-only
# lib/userspace standalone Makefile -- builds libadvfs_userspace.a
CC     ?= cc
CFLAGS ?= -std=c99 -Wall -Wextra -Werror
# Always add lib-local paths
override CFLAGS += -I../../include -I../advfs/include -Iinclude -D_POSIX_C_SOURCE=200809L -D_FILE_OFFSET_BITS=64
LIB    = libadvfs_userspace.a
OBJS   = advfs_io_posix.o advfs_dom.o advfs_jrnl.o advfs_check.o advfs_salvage.o advfs_props.o \
         advfs_vdump.o advfs_t64.o advfs_metadump.o advfs_metadump_t64.o advfs_scramble.o advfs_compare.o \
         advfs_check_t64.o advfs_check_t64_rec.o advfs_check_t64_fs.o advfs_t64_replay.o advfs_repair_t64.o advfs_repair_t64_fs.o

.PHONY: all clean

all: $(LIB)

$(LIB): $(OBJS)
	ar rcs $@ $^

%.o: %.c $(wildcard include/*.h ../advfs/include/*.h ../../include/advfs/*.h)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(LIB) $(OBJS)
