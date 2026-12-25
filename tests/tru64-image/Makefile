# SPDX-License-Identifier: GPL-2.0-only
# Images in the Tru64 layout, and what fsck_advfs -S and advfs-migrate copy out
# of them.  Both are built with the sanitizers here.
CC      ?= cc
CFLAGS   = -std=c99 -Wall -Wextra -Werror -O1 -g \
           -fsanitize=address,undefined -fno-sanitize-recover=undefined \
           -I../../include -I../../lib/advfs/include \
           -I../../lib/userspace/include \
           -D_POSIX_C_SOURCE=200809L -D_FILE_OFFSET_BITS=64
LIBU     = ../../lib/userspace
SRCS     = $(wildcard ../../lib/advfs/*.c) \
           $(filter-out %/advfs_vdump.c,$(wildcard $(LIBU)/*.c))
IMAGES  ?= images
SEED    ?= 1
RUNS    ?= 200

.PHONY: all check clean

all: fsck_san migrate_san $(IMAGES)/done

HDRS     = $(wildcard $(LIBU)/include/*.h ../../include/advfs/*.h)

fsck_san: $(wildcard ../../tools/fsck/*.[ch]) $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

migrate_san: $(wildcard ../../tools/advfs-migrate/*.[ch]) $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

$(IMAGES)/done: mktru64.py tru64fs.py
	PYTHONDONTWRITEBYTECODE=1 python3 mktru64.py $(IMAGES)
	touch $@

check: all
	python3 test-salvage.py ./fsck_san $(IMAGES) $(SEED) $(RUNS)
	python3 test-migrate.py ./migrate_san $(IMAGES) $(SEED) $(RUNS)

clean:
	rm -rf fsck_san migrate_san images
