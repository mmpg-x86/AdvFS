#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Power cuts under PostgreSQL or MySQL, see tests/machines/dbcuts.py. Started by
# scripts/machines/db.sh, which prepares the databases and the settings.
# kernel modules: xfs configfs
set -u
ulimit -n 65536
FS=v4 WHAT=cuts-pg SEED=$RANDOM
. /images/settings
. /images/db-lib.sh
echo "$WHAT on $FS, seed $SEED"
umount /mnt/test 2>/dev/null
mount | grep -q /sys/kernel/config || mount -t configfs none /sys/kernel/config
# That of the kernel writes past its cache, see tests/machines/null_blk-cache.patch
insmod /images/null_blk.ko nr_devices=0 || exit 1
[ "$FS" != xfs ] || modprobe xfs
# The programs are on a disk of their own
mkfs.ext4 -q -F /dev/vda && mkdir -p /mnt/prog /opt/pg && mount /dev/vda /mnt/prog || exit 1
case $WHAT in
cuts-pg) unpack pg /mnt/prog && mount --bind /mnt/prog/opt/pg /opt/pg || exit 1 ;;
cuts-mysql) unpack mysql /mnt/prog || exit 1 ;;
esac
# Until some minutes before the VM is stopped. A slow start has taken a part already
read -r up _ < /proc/uptime
python3 /images/dbcuts.py "${WHAT#cuts-}" "$FS" $(($(cat /out/limit) - ${up%.*} - 480)) "$SEED" ${ARGS:-} 2>&1 |
	tee /out/long.txt
[ "${PIPESTATUS[0]}" = 0 ]
