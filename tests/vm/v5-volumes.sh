#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Version 5: add volumes to a mounted filesystem, and use them.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-volumes.sh
# kernel modules: dm-delay
set -u
M=/mnt/test W=/mnt/v5
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=4g none $W || exit 1
cat > /tmp/v5vols.py <<'P'
"""v5vols.py <command> <mountpoint> ..."""
import ctypes, errno, fcntl, hashlib, os, random, struct, sys

CMD, M = sys.argv[1:3]
ARGS = sys.argv[3:]
BLK = os.statvfs(M).f_bsize >> 12	# in 4 KiB
libc = ctypes.CDLL(None)

def ioctl(nr, path, vd, flags=0):
    fd = os.open(M, os.O_RDONLY)
    try:
        fcntl.ioctl(fd, 1 << 30 | 264 << 16 | ord("A") << 8 | nr,
                    struct.pack("256sII", path.encode(), vd, flags))
        return "OK"
    except OSError as e:
        return errno.errorcode[e.errno]
    finally:
        os.close(fd)

def data(name, size):
    seed = hashlib.sha256(name.encode()).digest()
    return (seed * (size // 32 + 1))[:size]

if CMD == "add":
    # path, what it returns, a number for it
    got = ioctl(1, ARGS[0], int(ARGS[2]) if len(ARGS) > 2 else 0)
    if got != ARGS[1]:
        sys.exit(f"{CMD} {ARGS[0]}: {got}, not {ARGS[1]}")
elif CMD == "down":
    fd = os.open(M, os.O_RDONLY)
    fcntl.ioctl(fd, int(ARGS[1], 0), struct.pack("I", int(ARGS[0])))
elif CMD == "join":
    # Images of volumes 1 and 2. A file has a block at the end of one volume's piece, and
    # the next one is on the other volume, with the next number. Writing and reading both
    # at once must not take them for neighbours.
    SIZE, PART = BLK << 12, 1 << 30
    f = os.open(f"{M}/joined", os.O_RDWR | os.O_CREAT)

    def put(pos, what, n=1):
        os.pwrite(f, b"".join(data(f"{what} {pos + i * SIZE}", SIZE)
                              for i in range(n)), pos)
        os.fsync(f)

    def where(pos, what):
        """volume and block"""
        buf = bytearray(struct.pack("QQIIII56x", pos, SIZE, 1, 0, 1, 0))
        fcntl.ioctl(f, 0xc020660b, buf)
        start, phys = struct.unpack_from("QQ", buf, 32)
        phys += pos - start
        for vd, image in enumerate(ARGS[:2], 1):
            with open(image, "rb") as i:
                i.seek(phys)
                if i.read(SIZE) == data(f"{what} {pos}", SIZE):
                    return vd, phys // SIZE
        sys.exit(f"byte {pos} is on no volume")

    vols = []
    for i in range(64):
        put(i * PART + PART // 2, "part")
        vols.append(where(i * PART + PART // 2, "part")[0])
    hits = 0
    for first, second in ((1, 2), (2, 1)):
        at = [i for i in range(63) if vols[i:i + 2] == [first, second]]
        if not at:
            sys.exit(f"no part on volume {first} in front of one on {second}: {vols}")
        pos = (at[0] + 1) * PART - SIZE
        for i in range(60):
            put(pos + SIZE, "first")
            put(pos, "first")
            (v, a), (w, b) = where(pos, "first"), where(pos + SIZE, "first")
            if v != w and b == a + 1:
                hits += 1
                put(pos, "second", 2)
                os.posix_fadvise(f, 0, 0, os.POSIX_FADV_DONTNEED)
                for p in (pos, pos + SIZE):
                    if os.pread(f, SIZE, p) != data(f"second {p}", SIZE):
                        sys.exit(f"byte {p} was not written to its volume")
                    where(p, "second")
                break
            # The volume that is behind the other one gives away some blocks
            n, vd = (a + 1 - b, w) if b < a + 1 else (b - a - 1, v)
            if v != w and n:
                os.posix_fallocate(f, vols.index(vd) * PART + (i + 2) * (4 << 20),
                                   min(n * SIZE, 3 << 20))
            libc.fallocate(f, 3, ctypes.c_long(pos), ctypes.c_long(2 * SIZE))
    os.close(f)
    os.unlink(f"{M}/joined")
    if hits != 2:
        sys.exit(f"only {hits} of 2 pairs of blocks with numbers that go on")
elif CMD == "write":
    # name, MiB: files of many sizes in a few folders, up to that or until it is full
    rnd = random.Random(ARGS[0])
    left = int(ARGS[1]) << 20
    nr = 0
    os.makedirs(f"{M}/{ARGS[0]}", exist_ok=True)
    while left > 0:
        size = rnd.choice((0, 100, 5000, 70000, 300000, 3000000, 20000000))
        size = rnd.randrange(size + 1)
        top = f"{ARGS[0]}/{nr % 7}"
        name = f"{top}/{nr}-{size}"
        try:
            os.makedirs(f"{M}/{top}", exist_ok=True)
            with open(f"{M}/{name}", "wb", buffering=0) as f:
                want = data(name, size)
                while want:
                    want = want[f.write(want):]
                if nr % 5 == 0:
                    os.setxattr(f.fileno(), "user.x", data(name, 3000))
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
            if os.path.exists(f"{M}/{name}"):
                os.unlink(f"{M}/{name}")
            break
        left -= size + 4096
        nr += 1
    print(f"{ARGS[0]}: {nr} files")
elif CMD == "check":
    nr = 0
    for top in ARGS:
        for d, _, names in os.walk(f"{M}/{top}"):
            for n in names:
                name = os.path.relpath(f"{d}/{n}", M)
                num, size = map(int, n.split("-"))
                with open(f"{M}/{name}", "rb") as f:
                    if f.read() != data(name, size):
                        sys.exit(f"{name}: wrong contents")
                    if num % 5 == 0 and \
                            os.getxattr(f.fileno(), "user.x") != data(name, 3000):
                        sys.exit(f"{name}: wrong attribute")
                nr += 1
    print(f"{nr} files are right")
P
bad=0
declare -a V
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
py() { local c=$1; shift; python3 /tmp/v5vols.py "$c" $M "$@"; }
check() {	# what, numbers of the volumes
	local what=$1 i files=()
	shift
	command -v v5check >/dev/null || return 0
	for i; do files+=("$W/$i.img"); done
	v5check "${files[@]}" > /tmp/check 2>&1 && { tail -n 1 /tmp/check; return 0; }
	fail "$what: v5check"; head -n 20 /tmp/check; return 1
}
device() {	# number, size
	[ -z "${V[$1]:-}" ] || losetup -d "${V[$1]}"
	rm -f "$W/$1.img"
	truncate -s "$2" "$W/$1.img"
	V[$1]=$(losetup -f --show "$W/$1.img")
}
mnt() {		# numbers of the other volumes
	local o=experimental
	# An option can only have 255 bytes, so there can be more than one
	while [ $# -gt 1 ]; do o=$o,volumes=${V[$1]}:${V[$2]}; shift 2; done
	[ $# = 0 ] || o=$o,volumes=${V[$1]}
	mount -t advfs -o "$o" "${V[1]}" $M
}
size() { stat -f -c '%b * %S / 1048576' $M | xargs expr; }

adding() {	# KiB of a block
	local bs=$1 i before
	echo "== blocks of $bs KiB: add volumes"
	device 1 200m; device 2 300m; device 3 512k
	/opt/advfs/mkfs_advfs -F -x v5 -b "$bs"k "${V[1]}" > /tmp/err 2>&1 ||
	    { fail "mkfs $bs: $(cat /tmp/err)"; return 1; }
	if ! mnt; then
		[ $((bs * 1024)) -gt "$page" ] && { echo "no blocks of $bs KiB"; return 1; }
		fail "$bs: no mount"; return 1
	fi
	py write a 1000 || fail "$bs: write a"
	before=$(size)
	py add "${V[1]}" EEXIST || py add "${V[1]}" EBUSY || fail "$bs: volume 1 again"
	py add "${V[2]}" EEXIST 1 || fail "$bs: number 1 again"
	py add "${V[2]}" EINVAL 256 || fail "$bs: number 256"
	py add /dev/nothing ENOENT || fail "$bs: no device"
	py add "${V[3]}" EINVAL || fail "$bs: too small"
	py add "${V[3]}:x" EINVAL || fail "$bs: a colon"
	# Something else was on it
	yes old | head -c 300m > "${V[2]}"
	py add "${V[2]}" OK || { fail "$bs: add"; return 0; }
	[ "$(size)" -gt $((before + 280)) ] || fail "$bs: $before MiB, then $(size)"
	grep -q "volumes=${V[2]}" /proc/mounts || fail "$bs: /proc/mounts"
	py join $W/1.img $W/2.img || fail "$bs: join"
	py write b 1000 || fail "$bs: write b"
	[ "$(du -sm $M | cut -f1)" -gt 400 ] || fail "$bs: only $(du -sm $M) MiB"
	py check a b || fail "$bs: check"
	umount $M
	check "$bs: two volumes" 1 2
	mnt 2>/dev/null && { fail "$bs: a mount without volume 2"; umount $M; }
	mnt 2 || { fail "$bs: no mount with two"; return 0; }
	py check a b || fail "$bs: check after the mount"
	mount -o remount,ro $M || fail "$bs: remount ro"
	py add "${V[3]}" EROFS || fail "$bs: add, read-only"
	mount -o remount,rw $M || fail "$bs: remount rw"
	rm -r $M/a
	# So many that the table needs more cells, with holes in the numbers
	for i in $(seq 4 30); do
		device "$i" 24m
		py add "${V[$i]}" OK $((i * 3)) || fail "$bs: add $i"
	done
	py write c 1000 || fail "$bs: write c"
	py check b c || fail "$bs: check with many"
	[ "$(grep " $M " /proc/mounts | grep -o "volumes=" | wc -l)" = 28 ] ||
	    fail "$bs: /proc/mounts with many"
	df -h $M | tail -n 1
	py down 1 "$DOWN" || fail "$bs: down"
	umount $M
	mnt 2 $(seq 4 30) || { fail "$bs: no mount with many"; return 0; }
	py check b c || fail "$bs: check after going down"
	umount $M
	check "$bs: many volumes" 1 2 $(seq 4 30)
}

# The filesystem fails while a volume is added
crash() {	# KiB of a block
	local i kid with=0 without=0 early=0
	echo "== blocks of $1 KiB: fail while a volume is added"
	device 1 200m; device 2 300m
	/opt/advfs/mkfs_advfs -F -x v5 -b "$1"k "${V[1]}" > /tmp/err 2>&1 || return
	# Only writes are slow
	dmsetup create slow --table "0 $(blockdev --getsz "${V[2]}") delay ${V[2]} 0 0 ${V[2]} 0 20" ||
	    { fail "no dm-delay"; return; }
	for i in $(seq 1 32); do
		mnt || { fail "crash $1: no mount"; break; }
		py write "x$i" 3 > /dev/null || fail "crash $1: write"
		sync
		py add /dev/mapper/slow OK 2>/dev/null & kid=$!
		sleep "$(awk "BEGIN { print $i * $CRASH / 32 }")"
		py down $((1 + i % 2)) "$DOWN" 2>/dev/null
		wait $kid && early=$((early + 1))
		umount $M
		if mount -t advfs -o experimental,volumes=/dev/mapper/slow "${V[1]}" $M 2>/dev/null; then
			with=$((with + 1))
			py check "x$i" > /dev/null || fail "crash $1: check"
			umount $M
			check "crash $1: with volume 2" 1 2 > /dev/null
			/opt/advfs/mkfs_advfs -F -x v5 -b "$1"k "${V[1]}" > /tmp/err 2>&1 ||
			    { fail "mkfs: $(cat /tmp/err)"; break; }
			continue
		fi
		without=$((without + 1))
		mnt || { fail "crash $1: neither with nor without it"; break; }
		py check $(seq -f x%g 1 "$i") > /dev/null || fail "crash $1: check"
		umount $M
		check "crash $1: without volume 2" 1 > /dev/null || break
	done
	echo "$with with the volume, $without without, $early after the end"
	dmsetup remove slow || fail "dmsetup remove"
}

DOWN=${DOWN:-0x8004587d}
CRASH=${CRASH:-0.4}
page=$(getconf PAGESIZE)
modprobe dm-delay
for bs in ${V5_BLOCKS:-4 16 64}; do
	adding "$bs" || break
	crash "$bs"
done
echo "$bad failures"
[ $bad = 0 ]
