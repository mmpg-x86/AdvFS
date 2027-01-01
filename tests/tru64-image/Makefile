# SPDX-License-Identifier: GPL-2.0-only
# Images in the Tru64 layout, what fsck_advfs says about them and repairs, what it and
# advfs-migrate copy out of them, what advfsdb and advfs-replay show, what the
# metadump of advfsdb does, and what mkfs_advfs -T makes.  All are built with the
# sanitizers here.
CC      ?= cc
CFLAGS   = -std=c99 -Wall -Wextra -Werror -O1 -g \
           -fsanitize=address,undefined -fno-sanitize-recover=undefined \
           -I../../include -I../../lib/advfs/include \
           -I../../lib/userspace/include \
           -D_POSIX_C_SOURCE=200809L -D_FILE_OFFSET_BITS=64
LIBU     = ../../lib/userspace
LIBS     = $(wildcard ../../lib/advfs/*.c) \
           $(filter-out %/advfs_vdump.c,$(wildcard $(LIBU)/*.c))
HDRS     = $(wildcard $(LIBU)/include/*.h ../../include/advfs/*.h)
IMAGES  ?= images
SEED    ?= 1
RUNS    ?= 200
DUMPS   ?= 100
LOOKS   ?= 50
SALVAGE_TMPDIR ?= $(TMPDIR)

.PHONY: all check check-copy check-repair check-tools clean

all: fsck_san fsck_trace migrate_san advfsdb_san replay_san mkfs_san $(IMAGES)/done

fsck_san: ../../tools/fsck/main.c $(LIBS) $(HDRS)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

fsck_trace: ../../tools/fsck/main.c trace_writes.c $(LIBS) $(HDRS)
	$(CC) $(CFLAGS) -Wl,--wrap=pread64,--wrap=pwrite64,--wrap=fsync,--wrap=posix_fadvise64 -o $@ $(filter %.c,$^)

migrate_san: ../../tools/advfs-migrate/main.c $(LIBS) $(HDRS)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

advfsdb_san: $(wildcard ../../tools/advfsdb/*.c) $(LIBS) $(HDRS) \
    ../../tools/advfsdb/db.h
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

replay_san: $(wildcard ../../tools/advfs-replay/*.c) $(LIBS) $(HDRS) \
    ../../tools/advfs-replay/replay.h
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

mkfs_san: $(wildcard ../../tools/mkfs/*.c) $(LIBS) $(HDRS) \
    ../../tools/mkfs/mkfs.h
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

$(IMAGES)/done: mktru64.py tru64fs.py
	PYTHONDONTWRITEBYTECODE=1 python3 mktru64.py $(IMAGES)
	touch $@

# The parts can run side by side.  Each test belongs to one of them.
check: check-copy check-repair check-tools

# What fsck_advfs says, and what it and advfs-migrate copy out
check-copy: fsck_san migrate_san advfsdb_san $(IMAGES)/done
	python3 test-check.py ./fsck_san $(IMAGES) $(SEED) $(RUNS)
	TMPDIR="$(SALVAGE_TMPDIR)" python3 test-salvage.py ./fsck_san $(IMAGES) $(SEED) $(RUNS)
	python3 test-migrate.py ./migrate_san $(IMAGES) $(SEED) $(RUNS)
	PYTHONDONTWRITEBYTECODE=1 python3 test-clone.py ./fsck_san ./migrate_san \
	    ./advfsdb_san

# What fsck_advfs -p and -y write
check-repair: fsck_trace $(IMAGES)/done
	python3 test-repair.py ./fsck_trace $(IMAGES) $(SEED) $(RUNS)

# advfsdb, advfs-replay and mkfs_advfs
check-tools: advfsdb_san fsck_san replay_san mkfs_san $(IMAGES)/done
	python3 test-metadump.py ./advfsdb_san ./fsck_san $(IMAGES) $(SEED) \
	    $(DUMPS)
	python3 test-advfsdb.py ./advfsdb_san $(IMAGES) $(SEED) $(LOOKS)
	python3 test-replay.py ./replay_san $(IMAGES) $(SEED) $(RUNS)
	PYTHONDONTWRITEBYTECODE=1 python3 test-mkfs.py ./mkfs_san ./fsck_san

clean:
	rm -rf fsck_san fsck_trace migrate_san advfsdb_san replay_san mkfs_san images
