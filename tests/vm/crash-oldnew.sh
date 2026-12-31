#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A volume that the newest module has left in a crash is used by older ones and comes back,
# see tests/machines/bounce.py. For scripts/qemu-xfstests.sh, which runs it in a VM.
# scripts/machines/bounce.sh makes the folder with the older builds and the settings.
set -u
[ -f /images/bounce.py ] || { echo "Not run: no older builds"; exit 0; }
WORK=600 SEED=$RANDOM
# shellcheck disable=SC1091 # made by scripts/machines/bounce.sh
. /images/settings
umount /mnt/test 2>/dev/null
mkdir -p /mnt/test
# The third disk is a large one
dmsetup create third --table "0 655360 linear /dev/vdc 0" || exit 1
new=/opt/advfs.ko
[ ! -f /images/new.ko ] || new=/images/new.ko
python3 /images/bounce.py "$WORK" "$SEED" $new /images/old /dev/vda /dev/vdb /dev/mapper/third 2>&1 |
    tee /out/long.txt
rc=${PIPESTATUS[0]}
dmesg | grep -E "BUG|WARNING|KASAN|corrupt" && exit 1
exit $rc
