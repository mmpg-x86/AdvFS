#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Volumes are damaged at random, and the tools have to save what they can, see
# tests/machines/monkey.py. For scripts/qemu-xfstests.sh, which runs it in a VM.
# scripts/machines/monkey.sh makes the folder with the settings and the tools, and has
# copies of this file with other numbers, so that several VMs run at once.
# kernel modules: loop
# test images: tests/machines
set -u
umount /mnt/test 2>/dev/null
mkdir -p /mnt/test
FORMAT=v4 SEED=$RANDOM
# shellcheck disable=SC1091 # made by scripts/machines/monkey.sh
. /images/settings || exit 1
n=$(sed 's/.*-\([0-9]\)\.sh$/\1/; t; s/.*/1/' /out/test)
secs=$(($(cat /out/limit) - 240))
if [ "$n" = 3 ] && [ -d /images/tru64 ] && [ "$FORMAT" = v4 ]; then
	python3 /images/monkey.py tru64 "$secs" "$((SEED * 10 + n))" /images/tru64
else
	python3 /images/monkey.py "$FORMAT" "$secs" "$((SEED * 10 + n))" /dev/vda /dev/vdb /dev/vdc
fi 2>&1 | tee /out/monkey.txt
[ "${PIPESTATUS[0]}" = 0 ]
