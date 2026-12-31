#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Memory and the disk fail while the filesystem is used, see tests/machines/faults.py.
# For scripts/qemu-xfstests.sh, which runs it in a VM. The seed and the format come from
# scripts/machines/fuzz.sh.
# TOMOYO panics when it gets no memory, so it stays off.
# kernel parameters: lsm=capability
# test images: tests/machines
set -u
umount /mnt/test 2>/dev/null
mkdir -p /mnt/test
FORMAT=v4 SEED=$RANDOM WORK=240
# shellcheck disable=SC1091 # made by scripts/machines/fuzz.sh
[ ! -f /images/settings ] || . /images/settings
python3 /images/faults.py "$FORMAT" /dev/vdb "$WORK" "$SEED" 2>&1 | tee /out/faults.txt
[ "${PIPESTATUS[0]}" = 0 ]
