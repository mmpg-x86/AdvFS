# SPDX-License-Identifier: GPL-2.0-only
# lib/userspace standalone Makefile -- builds libadvfs_userspace.a
CC     ?= cc
CFLAGS ?= -O2 -g -fno-strict-aliasing -std=c99 -Wall -Wextra -Werror
# Always add lib-local paths
override CFLAGS += -I../../include -I../../lib/advfs/include -Iinclude -D_POSIX_C_SOURCE=200809L -D_FILE_OFFSET_BITS=64
LIB    = libadvfs_userspace.a
OBJS   = advfs_io_posix.o advfs_dom.o advfs_jrnl.o advfs_check.o advfs_salvage.o advfs_props.o \
         advfs_vfsquota.o advfs_upgrade.o advfs_upgrade_plan.o advfs_upgrade_cmp.o advfs_upgrade_undo.o \
         advfs_upgrade_run.o advfs_upgrade_end.o \
         advfs_upgrade_back.o advfs_upgrade_restore.o advfs_overwrite.o \
         advfs_vdump.o advfs_t64.o advfs_metadump.o advfs_scramble.o advfs_compare.o \
         advfs5_hdrs.o advfs5_vol.o advfs5_jrnl.o \
         advfs5_fs.o advfs5_check.o advfs5_file.o advfs5_fix.o \
         advfs5_lost.o advfs5_build.o \
         advfs5_metadump.o advfs5_spare.o advfs5_salvage.o

.PHONY: all clean

all: $(LIB)

$(LIB): $(OBJS)
	ar rcs $@ $^

%.o: %.c $(wildcard include/*.h ../../include/advfs/*.h)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(LIB) $(OBJS)
