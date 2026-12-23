# SPDX-License-Identifier: GPL-2.0-only
# tools/replay standalone Makefile
CC     ?= cc
CFLAGS = -std=c99 -Wall -Wextra -Werror -I../../include
PROG   = replay_advfs

.PHONY: all clean

all: $(PROG)

$(PROG): main.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(PROG) *.o
