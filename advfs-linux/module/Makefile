# SPDX-License-Identifier: GPL-2.0-only
#
# Standalone Makefile for advfs kernel module development.
# Usage: make -C /lib/modules/$(uname -r)/build M=$(pwd) modules
#

KDIR ?= /lib/modules/$(shell uname -r)/build

.PHONY: modules clean

modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
