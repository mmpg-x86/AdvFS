#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Version 5: what programs can ask the filesystem for: its label, and where
# extended attributes are. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-info.sh
set -u
M=/mnt/test W=/mnt/v5 I=/mnt/v5/vol.img
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=2g none $W || exit 1
page=$(getconf PAGESIZE)
cat > /tmp/info.py <<'P'
"""info.py <command> <mountpoint> ..."""
import errno, fcntl, os, random, struct, sys

CMD, M = sys.argv[1:3]
ARGS = sys.argv[3:]
GETLABEL, SETLABEL, FIEMAP = 0x81009431, 0x41009432, 0xc020660b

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

def fiemap(path, flags, start=0, length=(1 << 64) - 1, room=2000):
    fd = os.open(path, os.O_RDONLY)
    buf = bytearray(struct.pack("QQIIII", start, length, flags, 0, room, 0) +
                    bytes(56 * room))
    fcntl.ioctl(fd, FIEMAP, buf)
    os.close(fd)
    n = struct.unpack_from("I", buf, 20)[0]
    return [struct.unpack_from("QQQ16xI", buf, 32 + 56 * i) for i in range(n)]

if CMD == "label":
    # The one that is there, and then new ones with what comes back
    if label() != ARGS[0].encode():
        sys.exit(f"label {label()}, not {ARGS[0]}")
    for i in range(1, len(ARGS), 2):
        got = label(new=ARGS[i].encode())
        if got != ARGS[i + 1].encode():
            sys.exit(f"new label {ARGS[i]}: {got}, not {ARGS[i + 1]}")
elif CMD == "attrs":
    dev = open(ARGS[0], "rb", buffering=0)
    rnd = random.Random(5)
    for count, size in (0, 0), (1, 10), (50, 40), (3, 3000), (20, 5000), (4, 65536):
        p = f"{M}/a{count}-{size}"
        os.close(os.open(p, os.O_CREAT | os.O_WRONLY))
        values = [rnd.randbytes(size) for _ in range(count)]
        for i, v in enumerate(values):
            os.setxattr(p, f"user.{i}", v)
        os.sync()
        ext = fiemap(p, 3)
        if bool(ext) != bool(count):
            sys.exit(f"{p}: {ext}")
        if not ext:
            continue
        if [e[3] & 1 for e in ext] != [0] * (len(ext) - 1) + [1]:
            sys.exit(f"{p}: which one is the last? {ext}")
        # The offsets have no gap. All values are in these places of the device.
        end, data = 0, b""
        for off, at, length, flags in ext:
            if off != end:
                sys.exit(f"{p}: a gap in {ext}")
            end += length
            data += os.pread(dev.fileno(), length, at)
        for i, v in enumerate(values):
            if any(v[j:j + 16] not in data for j in range(0, size - 16, 400)):
                sys.exit(f"{p}: value {i} is somewhere else, {ext}")
        # A part of them, and a small array
        off, at, length, flags = ext[-1]
        if fiemap(p, 2, off, 1) != [ext[-1]]:
            sys.exit(f"{p}: the last one alone")
        if fiemap(p, 2, 0, room=1) != ext[:1]:
            sys.exit(f"{p}: the first one alone")
        if fiemap(p, 2, end) != []:
            sys.exit(f"{p}: behind the end")
        # No array: only the number of them
        fd = os.open(p, os.O_RDONLY)
        buf = bytearray(struct.pack("QQIIII", 0, (1 << 64) - 1, 2, 0, 0, 0))
        fcntl.ioctl(fd, FIEMAP, buf)
        if struct.unpack_from("I", buf, 20)[0] != len(ext):
            sys.exit(f"{p}: number of extents")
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
	py attrs "$L" || fail "$bs: attributes"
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
