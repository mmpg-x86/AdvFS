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
rc=0
for s in advfs advfs_v5_txn; do
	sed -n "/# Subtest: $s$/,/^\(not \)\?ok [0-9]* $s$/p" /tmp/dmesg
	grep -q "^ok [0-9]* $s$" /tmp/dmesg || { echo "FAIL: $s"; rc=1; }
done
exit $rc
