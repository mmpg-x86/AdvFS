#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Makes the volumes for tests/machines/sizes.py, which compares two versions of fsck_advfs.
# For scripts/qemu-xfstests.sh, which runs it in a VM. They are in the folder "domains" of
# the results.
# kernel modules: loop
# test images: tests/machines
set -u
umount /mnt/test 2>/dev/null
mkdir -p /mnt/test /out/domains
python3 /images/sizes.py make "$(cat /images/seconds)" "$(cat /images/seed)" /out/domains 2>&1 | tee /out/sizes.txt
[ "${PIPESTATUS[0]}" = 0 ]
