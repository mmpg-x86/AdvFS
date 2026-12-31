#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Kernel builds, git, SQLite and a container on AdvFS and on ext4, see
# tests/machines/programs.py. For scripts/qemu-xfstests.sh, which runs it in a VM with
#   QEMU_CPUS=8 QEMU_MEM=6000 ... -s 16G
# ADVFS_TEST_IMAGES has programs.py, linux.tar.xz, debs/ and maybe settings.
# kernel modules: overlay
set -u
[ -f /images/linux.tar.xz ] || { echo "Not run: no source of a kernel"; exit 0; }
PARTS=""
[ ! -f /images/settings ] || . /images/settings
umount /mnt/test 2> /dev/null
modprobe overlay 2> /dev/null
mountpoint -q /sys/fs/cgroup || mount -t cgroup2 cgroup2 /sys/fs/cgroup
mkdir -p /out/programs; bad=0
if [ "${FORMAT:-v4}" = v5 ]; then
	export MKFS="/opt/advfs/mkfs_advfs -F -x v5 -b 4k /dev/vda" OPT=experimental
else
	export MKFS="/opt/advfs/mkfs_advfs -F -s $(($(blockdev --getsize64 /dev/vda) >> 20))m -d compat -f default /dev/vda" OPT=
fi
# AdvFS first, so that its result is there early
python3 /images/programs.py advfs /out/programs $PARTS || bad=1
python3 /images/programs.py ext4 /out/programs $PARTS || bad=1
for f in /out/programs/ext4.*; do
	cmp "$f" "/out/programs/advfs.${f##*.}" || { echo "FAIL: ${f##*.} has another result on AdvFS"; bad=1; }
done
exit $bad
