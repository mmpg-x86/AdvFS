# SPDX-License-Identifier: GPL-2.0-only
# lib/advfs standalone Makefile -- builds libadvfs.a
CC     ?= cc
CFLAGS ?= -O2 -g -fno-strict-aliasing -std=c99 -Wall -Wextra -Werror
# Always add lib-local paths (works even when CFLAGS overridden from parent make)
override CFLAGS += -I../../include -Iinclude -D_POSIX_C_SOURCE=200809L
LIB    = libadvfs.a
OBJS   = advfs_bmt.o advfs_extents.o advfs5_hdr.o advfs5_blk.o advfs5_crc.o \
          advfs5_log.o advfs5_run.o advfs5_cell.o advfs5_folder.o \
          advfs5_tree.o advfs5_map.o advfs5_space.o advfs5_quota.o \
          advfs5_newvol.o advfs5_index.o

.PHONY: all clean

all: $(LIB)

$(LIB): $(OBJS)
	ar rcs $@ $^

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

advfs_bmt.o: advfs_bmt.c include/advfs_bmt.h
advfs_extents.o: advfs_extents.c include/advfs_extents.h include/advfs_bmt.h
advfs5_blk.o: advfs5_blk.c include/advfs5_blk.h include/advfs5_crc.h \
              ../../include/advfs/ods5.h
advfs5_cell.o: advfs5_cell.c include/advfs5_cell.h include/advfs5_blk.h \
              include/advfs5_hdr.h ../../include/advfs/ods5.h \
              ../../include/advfs/ods5_file.h
advfs5_folder.o: advfs5_folder.c include/advfs5_folder.h \
              ../../include/advfs/ods5.h ../../include/advfs/ods5_file.h
advfs5_tree.o: advfs5_tree.c include/advfs5_tree.h include/advfs5_blk.h \
              include/advfs5_cell.h ../../include/advfs/ods5.h \
              ../../include/advfs/ods5_file.h
advfs5_space.o: advfs5_space.c include/advfs5_space.h include/advfs5_cell.h \
              include/advfs5_blk.h ../../include/advfs/ods5.h \
              ../../include/advfs/ods5_file.h
advfs5_newvol.o: advfs5_newvol.c include/advfs5_newvol.h \
              include/advfs5_blk.h include/advfs5_cell.h \
              ../../include/advfs/ods5.h ../../include/advfs/ods5_file.h
advfs5_quota.o: advfs5_quota.c include/advfs5_quota.h \
              ../../include/advfs/ods5.h ../../include/advfs/ods5_file.h
advfs5_map.o: advfs5_map.c include/advfs5_map.h include/advfs5_tree.h \
              include/advfs5_cell.h include/advfs5_blk.h \
              ../../include/advfs/ods5.h ../../include/advfs/ods5_file.h
advfs5_index.o: advfs5_index.c include/advfs5_index.h include/advfs5_map.h \
              include/advfs5_tree.h include/advfs5_cell.h \
              include/advfs5_blk.h ../../include/advfs/ods5.h \
              ../../include/advfs/ods5_file.h
advfs5_crc.o: advfs5_crc.c include/advfs5_crc.h
advfs5_run.o: advfs5_run.c include/advfs5_run.h include/advfs5_log.h \
              ../../include/advfs/ods5_log.h
advfs5_log.o: advfs5_log.c include/advfs5_log.h include/advfs5_crc.h \
              ../../include/advfs/ods5.h ../../include/advfs/ods5_log.h
advfs5_hdr.o: advfs5_hdr.c include/advfs5_hdr.h include/advfs5_crc.h \
              ../../include/advfs/ods5.h

clean:
	rm -f $(LIB) $(OBJS)
