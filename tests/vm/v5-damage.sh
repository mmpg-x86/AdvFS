#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Damaged volumes of version 5: whatever is in them, a mount must not harm the kernel.
# The checksums are right, so the damage gets behind the first check. For
# scripts/qemu-xfstests.sh, which runs it in a VM. It fills a volume, which can take
# minutes with KASAN, and then mounts damaged ones for two minutes:
#   scripts/qemu-xfstests.sh -t 900 <bzImage> <advfs.ko> tests/vm/v5-damage.sh
# scripts/fuzz-mounts.sh runs it for longer and keeps the images that harm the kernel.
# kernel parameters: kasan_multi_shot
# test images: tests/fuzz/mount
set -u
umount /mnt/test 2>/dev/null
mkdir -p /mnt/test /mnt/v5
mount -t tmpfs -o size=2g none /mnt/v5 || exit 1
SEED=1 SECONDS_LEFT=120 KIB=4
# shellcheck disable=SC1091 # only with fuzz-mounts.sh
[ ! -f /images/settings ] || . /images/settings
python3 /images/damage.py guest /out "$SEED" "$SECONDS_LEFT" "$KIB"
rc=$?
# fuzz-mounts.sh reads this one. 77 is a size of blocks that the kernel cannot mount.
echo $rc > /out/status
[ $rc = 0 ] || [ $rc = 77 ]
