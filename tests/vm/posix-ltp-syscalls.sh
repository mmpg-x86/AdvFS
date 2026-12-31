#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A test suite of others on AdvFS and on ext4, see tests/machines/compare.py. For
# scripts/qemu-xfstests.sh, which runs it in a VM with the suites as ADVFS_TEST_IMAGES.
# kernel modules: ext4 loop
set -u
[ -f /images/compare.py ] || { echo "Not run: no suites"; exit 0; }
modprobe ext4 2>/dev/null
modprobe loop 2>/dev/null
umount /mnt/test 2>/dev/null
mkdir -p /mnt/test
exec python3 /images/compare.py ltp-syscalls
