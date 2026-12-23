# SPDX-License-Identifier: GPL-2.0-only
# tools/advfs-replay standalone Makefile
CC     ?= cc
CFLAGS = -std=c99 -Wall -Wextra -Werror -I../../include -D_POSIX_C_SOURCE=200809L
PROG   = advfs-replay

.PHONY: all clean

all: $(PROG)

$(PROG): main.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(PROG) *.o
