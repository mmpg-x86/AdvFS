# SPDX-License-Identifier: GPL-2.0-only
# A collection of small volumes of all formats, also damaged ones, and a check
# that the tools change nothing they should not.  The tools are built with the
# sanitizers here.  Needs the images of ../tru64-image ("make tru64").
CC      ?= cc
# With the sanitizers gcc warns of variables that are always set
CFLAGS   = -std=c99 -Wall -Wextra -Werror -Wno-maybe-uninitialized -O1 -g \
           -fsanitize=address,undefined -fno-sanitize-recover=undefined \
           -I../../include -I../../lib/advfs/include \
           -I../../lib/userspace/include \
           -D_POSIX_C_SOURCE=200809L -D_FILE_OFFSET_BITS=64
SRCS     = $(wildcard ../../lib/advfs/*.c ../../lib/userspace/*.c)
HDRS     = $(wildcard ../../lib/*/include/*.h ../../include/advfs/*.h)
TOOLS    = san/fsck_advfs san/advfsdb san/advfs-replay san/advfs-migrate \
           san/advfs-vrestore
# How many damaged ones of each volume and kind of damage
COUNT   ?= 1
SEED    ?= 1
JOBS    ?= $(shell nproc 2>/dev/null || echo 4)

.PHONY: all check clean

all: $(TOOLS) volumes

san/fsck_advfs: ../../tools/fsck/main.c
san/advfsdb: ../../tools/advfsdb/main.c ../../tools/advfsdb/v5.c \
             ../../tools/advfsdb/advfsdb.h
san/advfs-replay: ../../tools/advfs-replay/main.c \
                  ../../tools/advfs-replay/v5.c ../../tools/advfs-replay/replay.h
san/advfs-migrate: ../../tools/advfs-migrate/main.c
san/advfs-vrestore: ../../tools/advfs-vrestore/main.c
$(TOOLS): $(SRCS) $(HDRS)
	mkdir -p san
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

volumes: make.py
	rm -rf volumes volumes.new
	python3 make.py ../.. volumes.new $(COUNT) $(SEED)
	mv volumes.new volumes

check: all
	python3 run.py san volumes -j $(JOBS)

clean:
	rm -rf san volumes volumes.new
