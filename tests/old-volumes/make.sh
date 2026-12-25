#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Make volumes with an old module and the mkfs of the same time, see README.md.
# They and the listings of their files get into the results of the test.
set -u
M=/mnt/test O=/out/volumes bad=0
fail() { echo "FAIL: $*"; bad=1; }
mkdir -p $O
cp /images/list.py /images/fill.py /tmp/
MKFS=/opt/advfs/mkfs_advfs
[ ! -e /images/mkfs ] || MKFS=/images/mkfs
umount $M 2> /dev/null

# The first one can only write to image files
rm -f /tmp/new.img; truncate -s 32m /tmp/new.img
$MKFS -s 32m -d compat -f default /tmp/new.img < /dev/null || exit 1
dd if=/tmp/new.img of=/dev/vda bs=1M conv=fsync status=none
save() { # name device MB
	sync
	dd if="$2" of="$O/$1.img" bs=1M count="$3" iflag=direct status=none
}
list() { python3 /tmp/list.py $M > "$O/$1.list"; }
mnt() { mount -t advfs /dev/vda $M || { fail "mount"; exit 1; }; }

# What the first one could not do yet
simple=
case $(uname -r) in 6.*) simple=simple ;; esac
mnt
python3 /tmp/fill.py $M base $simple || fail "base"
umount $M
save clean /dev/vda 32
mnt; list clean; umount $M
# What the module itself does not read from a copy is no test for others
dd if=$O/clean.img of=/dev/vda bs=1M conv=fsync status=none
mnt; python3 /tmp/list.py $M | diff $O/clean.list - || fail "clean"; umount $M
# Its replay of the journal loses files, so there is no dirty volume of it
[ -z "$simple" ] || exit $bad
mnt
python3 /tmp/fill.py $M more || fail "more"
list dirty; save dirty /dev/vda 32
umount $M
dd if=$O/dirty.img of=/dev/vda bs=1M conv=fsync status=none
mnt; python3 /tmp/list.py $M | diff $O/dirty.list - || fail "dirty"; umount $M
# A second volume, with files on both. It takes all of the device.
dd if=/tmp/new.img of=/dev/vda bs=1M conv=fsync status=none
mnt
python3 - $M /dev/vdb <<'P' || fail "second volume"
import fcntl, os, struct, sys
buf = bytearray(struct.pack("256sII", sys.argv[2].encode(), 0, 0))
fcntl.ioctl(os.open(sys.argv[1], os.O_RDONLY), 1 << 30 | len(buf) << 16 | ord('A') << 8 | 1, buf)
P
python3 /tmp/fill.py $M base || fail "base"
for i in 1 2 3 4 5 6; do yes "file $i" | head -c 6000000 > $M/big$i || fail "big$i"; done
sync
python3 /tmp/fill.py $M more || fail "more"
list two; save two.1 /dev/vda 32; save two.2 /dev/vdb 64
umount $M
dmesg | tail -n 5
exit $bad
