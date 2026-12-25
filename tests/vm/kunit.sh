#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The KUnit tests of the module, which have run when it was loaded. For a
# kernel with CONFIG_KUNIT and a module built with CONFIG_ADVFS_KUNIT_TEST=y.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/kunit.sh
set -u
dmesg | sed 's/^\[[ 0-9.]*\] //' > /tmp/dmesg
if ! grep -q "# Subtest: advfs$" /tmp/dmesg; then
	echo "Not run: the module has no KUnit tests"
	exit 0
fi
sed -n '/# Subtest: advfs$/,/^\(not \)\?ok [0-9]* advfs$/p' /tmp/dmesg
grep -q "^ok [0-9]* advfs$" /tmp/dmesg
