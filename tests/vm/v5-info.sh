#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Version 5: what programs can ask the filesystem for: its label. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-info.sh
set -u
M=/mnt/test W=/mnt/v5 I=/mnt/v5/vol.img
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=2g none $W || exit 1
page=$(getconf PAGESIZE)
cat > /tmp/info.py <<'P'
"""info.py <command> <mountpoint> ..."""
import errno, fcntl, os, sys

CMD, M = sys.argv[1:3]
ARGS = sys.argv[3:]
GETLABEL, SETLABEL = 0x81009431, 0x41009432

def label(want=None, new=None):
    """The label, or the name of the error"""
    fd = os.open(M, os.O_RDONLY)
    try:
        if new is not None:
            fcntl.ioctl(fd, SETLABEL, new.ljust(256, b"\0"))
            return new
        return fcntl.ioctl(fd, GETLABEL, bytes(256)).rstrip(b"\0")
    except OSError as e:
        return errno.errorcode[e.errno].encode()
    finally:
        os.close(fd)

if CMD == "label":
    # The one that is there, and then new ones with what comes back
    if label() != ARGS[0].encode():
        sys.exit(f"label {label()}, not {ARGS[0]}")
    for i in range(1, len(ARGS), 2):
        got = label(new=ARGS[i].encode())
        if got != ARGS[i + 1].encode():
            sys.exit(f"new label {ARGS[i]}: {got}, not {ARGS[i + 1]}")
P
bad=0
fail() { echo "FAIL: $*"; dmesg | tail -n 5; bad=$((bad + 1)); }
py() { local c=$1; shift; python3 /tmp/info.py "$c" $M "$@"; }

for bs in 4 16 64; do
	echo "== blocks of $bs KiB"
	rm -f $I; truncate -s 300m $I
	/opt/advfs/mkfs_advfs -F -x v5 -b "$bs"k $I > /tmp/err 2>&1 || { fail "mkfs: $(cat /tmp/err)"; continue; }
	L=$(losetup -f --show $I)
	if ! mount -t advfs -o experimental "$L" $M; then
		[ $((bs * 1024)) -gt "$page" ] || fail "$bs: no mount"
		losetup -d "$L"; continue
	fi
	py label "" first first "ü ä" "ü ä" || fail "$bs: label"
	long=$(printf '%063d' 7)
	py label "ü ä" "${long}8" EINVAL "$long" "$long" || fail "$bs: long label"
	grep -c "$long" "$L" > /dev/null || fail "$bs: the label is not on the disk yet"
	umount $M
	mount -t advfs -o ro,experimental "$L" $M || fail "$bs: mount ro"
	py label "$long" no EROFS || fail "$bs: label, read-only"
	umount $M
	mount -t advfs -o experimental "$L" $M || fail "$bs: mount"
	py label "$long" "" "" || fail "$bs: no label again"
	py label "" || fail "$bs: no label"
	umount $M
	! command -v v5check > /dev/null || v5check $I > /tmp/check 2>&1 || { fail "$bs: v5check"; head /tmp/check; }
	losetup -d "$L"
done
echo "$bad failures"
[ $bad = 0 ]
