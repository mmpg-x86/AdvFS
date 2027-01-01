#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Version 5: add volumes to a mounted filesystem, use them, and remove them.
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
import ctypes, errno, fcntl, hashlib, os, random, struct, sys, time

CMD, M = sys.argv[1:3]
ARGS = sys.argv[3:]
BLK = os.statvfs(M).f_bsize >> 12	# in 4 KiB
libc = ctypes.CDLL(None)
HOLES = 6000 // BLK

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

if CMD in ("add", "remove", "cancel"):
    # path or number, what it returns, a number for a new one
    if CMD == "add":
        got = ioctl(1, ARGS[0], int(ARGS[2]) if len(ARGS) > 2 else 0)
    else:
        got = ioctl(2, "", int(ARGS[0]), 1 if CMD == "cancel" else 0)
    if got != ARGS[1]:
        sys.exit(f"{CMD} {ARGS[0]}: {got}, not {ARGS[1]}")
elif CMD == "list":
    # What is returned: number, state and path of each one, or "-" for the mounted one
    fd = os.open(M, os.O_RDONLY)
    got, vd = [], 0
    while True:
        buf = bytearray(struct.pack("II312x", vd, 9))
        try:
            fcntl.ioctl(fd, 3 << 30 | 320 << 16 | ord("A") << 8 | 5, buf)
        except OSError as e:
            if e.errno != errno.ENOENT:
                raise
            break
        vd, state, size, free, member, a, b, c, d, path = \
            struct.unpack("IIQQQ4Q256s", buf)
        path = path.rstrip(b"\0").decode() or "-"
        if not free < size or not member or a or b or c or d:
            sys.exit(f"volume {vd}: {free} of {size} bytes are free, {a} {b} {c} {d}")
        got.append(f"{vd},{state},{path}")
        vd += 1
    if got != ARGS:
        sys.exit(f"volumes {got}, not {ARGS}")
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
    # Volume 1 is nearly full, so the other one has to be behind it both times
    for first, second in ((2, 1), (1, 2)):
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
            if v != w and 0 < n < 8:        # as the blocks above are taken
                for k in range(n):
                    put(vols.index(vd) * PART + (900 << 20) + (i * 8 + k) * 2 * SIZE, "step")
            elif v != w and n:
                os.posix_fallocate(f, vols.index(vd) * PART + (i + 2) * (16 << 20),
                                   min(n * SIZE, 12 << 20))
            libc.fallocate(f, 3, ctypes.c_long(pos), ctypes.c_long(2 * SIZE))
    os.close(f)
    os.unlink(f"{M}/joined")
    if hits != 2:
        sys.exit(f"only {hits} of 2 pairs of blocks with numbers that go on")
elif CMD == "freeze":
    # A process that has to go on after that
    fd = os.open(M, os.O_RDONLY)
    start = time.monotonic()
    fcntl.ioctl(fd, 0xc0045877, 0)
    took = time.monotonic() - start
    time.sleep(0.5)
    there = os.path.exists(f"/proc/{ARGS[0]}")
    fcntl.ioctl(fd, 0xc0045878, 0)
    print(f"freeze: {took:.2f} s")
    if not there:
        sys.exit("the freeze has waited for the end")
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
elif CMD == "stir":
    # name, file that ends it: files come, grow, move and go while a volume is removed
    rnd = random.Random(ARGS[0])
    top = f"{M}/{ARGS[0]}"
    os.makedirs(top, exist_ok=True)
    have, nr = {}, 0
    while not os.path.exists(ARGS[1]):
        nr += 1
        name = f"{nr}-0"
        try:
            with open(f"{top}/{name}", "w+b", buffering=0) as f:
                for i in range(rnd.randrange(40)):
                    f.seek(rnd.randrange(300) * 4096)
                    f.write(data(f"{nr} {i}", 6000))
                if nr % 3 == 0:
                    os.setxattr(f.fileno(), "user.y", data(name, 5000))
                if nr % 4 == 0:
                    os.fsync(f.fileno())
                f.seek(0)
                have[name] = hashlib.sha256(f.read()).digest()
            if len(have) > 200 // BLK:
                old = rnd.choice(sorted(have))
                os.unlink(f"{top}/{old}")
                del have[old]
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
            have.pop(name, None)
            if os.path.exists(f"{top}/{name}"):
                os.unlink(f"{top}/{name}")
    for name, want in have.items():
        with open(f"{top}/{name}", "rb") as f:
            if hashlib.sha256(f.read()).digest() != want:
                sys.exit(f"stir: {name} is wrong")
    if sorted(os.listdir(top)) != sorted(have):
        sys.exit("stir: other names")
    for name in have:
        os.unlink(f"{top}/{name}")
    os.rmdir(top)
    print(f"{nr} files while it was removed")
elif CMD == "special":
    # What is not only a file with contents
    top = f"{M}/special"
    if ARGS[0] == "make":
        os.mkdir(top)
        with open(f"{top}/holes", "wb", buffering=0) as f:
            for i in range(HOLES):
                f.seek(i * 3 * 65536)
                f.write(data(f"hole {i}", 512))
            os.posix_fallocate(f.fileno(), HOLES * 3 * 65536, 5 << 20)
        os.symlink("a" * 60, f"{top}/short")
        os.symlink("b" * 3000, f"{top}/long")
        os.mkfifo(f"{top}/fifo")
        os.mkdir(f"{top}/many")
        for i in range(4000):
            open(f"{top}/many/{'n' * 60}{i}", "w").close()
        os.link(f"{top}/holes", f"{top}/link")
        for i in range(30):
            os.setxattr(f"{top}/many", f"user.{i}", data(f"{i}", 40 + i * 100))
    else:
        with open(f"{top}/link", "rb") as f:
            for i in range(HOLES):
                f.seek(i * 3 * 65536)
                if f.read(512) != data(f"hole {i}", 512):
                    sys.exit(f"hole {i} is wrong")
        if os.readlink(f"{top}/short") != "a" * 60 or \
                os.readlink(f"{top}/long") != "b" * 3000:
            sys.exit("wrong link")
        if len(os.listdir(f"{top}/many")) != 4000:
            sys.exit("wrong folder")
        for i in range(0, 4000, 7):
            os.stat(f"{top}/many/{'n' * 60}{i}")
        for i in range(30):
            if os.getxattr(f"{top}/many", f"user.{i}") != data(f"{i}", 40 + i * 100):
                sys.exit(f"wrong attribute {i}")
elif CMD == "open":
    # A file without a name keeps its contents, until the file ARGS[1] is there
    with open(f"{M}/{ARGS[0]}", "w+b", buffering=0) as f:
        for i in range(8):
            f.write(data(f"open {i}", 5000000))
        os.unlink(f.name)
        open(ARGS[1] + ".ready", "w").close()
        while not os.path.exists(ARGS[1]):
            time.sleep(0.05)
        f.seek(0)
        for i in range(8):
            if f.read(5000000) != data(f"open {i}", 5000000):
                sys.exit("open file is wrong")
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
# Has the mount this volume? A disk that is none any more, or not yet, does not matter.
has() { grep " $M " /proc/mounts | grep -q "volumes=[^,]*$1"; }
size() { stat -f -c '%b * %S / 1048576' $M | xargs expr; }

adding() {	# KiB of a block
	local bs=$1 i before end=$((300 * 1048576 + 2048))
	echo "== blocks of $bs KiB: add volumes"
	# The end of the second one is behind its last block
	device 1 200m; device 2 $end; device 3 512k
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
	yes old | head -c $end > "${V[2]}"
	py add "${V[2]}" OK || { fail "$bs: add"; return 0; }
	[ "$(size)" -gt $((before + 280)) ] || fail "$bs: $before MiB, then $(size)"
	grep -q "volumes=${V[2]}" /proc/mounts || fail "$bs: /proc/mounts"
	py list 1,1,- "2,1,${V[2]}" || fail "$bs: list"
	[ "$(tail -c 2048 "${V[2]}" | tr -d '\0' | wc -c)" = 0 ] ||
	    fail "$bs: something is left at the end of the device"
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
	py list 1,1,- "2,1,${V[2]}" $(for i in $(seq 4 30); do
	    echo "$((i * 3)),1,${V[$i]}"; done) || fail "$bs: list of many"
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
	local i kid with=0 without=0 early=0 sum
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
		sum=$(sha256sum < $W/2.img)
		mount -t advfs -o experimental,volumes=/dev/mapper/slow "${V[1]}" $M ||
		    { fail "crash $1: no mount"; break; }
		if has /dev/mapper/slow; then
			with=$((with + 1))
			py check "x$i" > /dev/null || fail "crash $1: check"
			umount $M
			check "crash $1: with volume 2" 1 2 > /dev/null
			/opt/advfs/mkfs_advfs -F -x v5 -b "$1"k "${V[1]}" > /tmp/err 2>&1 ||
			    { fail "mkfs: $(cat /tmp/err)"; break; }
			continue
		fi
		without=$((without + 1))
		umount $M
		[ "$sum" = "$(sha256sum < $W/2.img)" ] ||
		    fail "crash $1: written to a disk that is no volume"
		mnt || { fail "crash $1: neither with nor without it"; break; }
		py check $(seq -f x%g 1 "$i") > /dev/null || fail "crash $1: check"
		umount $M
		check "crash $1: without volume 2" 1 > /dev/null || break
	done
	echo "$with with the volume, $without without, $early after the end"
	dmsetup remove slow || fail "dmsetup remove"
}

removing() {	# KiB of a block
	local bs=$1 i kids=()
	echo "== blocks of $bs KiB: remove volumes"
	device 1 200m; device 2 300m; device 3 400m
	/opt/advfs/mkfs_advfs -F -x v5 -b "$bs"k "${V[1]}" > /tmp/err 2>&1 || return
	mnt || { fail "$bs: no mount"; return; }
	py add "${V[2]}" OK || fail "$bs: add"
	py write a 100 || fail "$bs: write a"
	py special make || fail "$bs: special"
	py remove 0 EINVAL || fail "$bs: number 0"
	py remove 1 EBUSY || fail "$bs: volume 1"
	py remove 7 ENODEV || fail "$bs: no volume 7"
	py remove 300 EINVAL || py remove 300 ENODEV || fail "$bs: number 300"
	# Too much is on it
	py write b 1000 || fail "$bs: write b"
	i=$(size)
	py remove 2 ENOSPC || fail "$bs: no room"
	[ "$(size)" = "$i" ] || fail "$bs: $i MiB, then $(size)"
	py check a b || fail "$bs: check after that"
	# Then there is room, and others work on it
	py add "${V[3]}" OK || fail "$bs: add 3"
	rm -f /tmp/stop /tmp/stop.ready
	py stir s1 /tmp/stop & kids+=($!)
	py stir s2 /tmp/stop & kids+=($!)
	py open o /tmp/stop & kids+=($!)
	while [ ! -e /tmp/stop.ready ] && kill -0 "${kids[2]}"; do sleep 0.1; done
	py remove 2 OK & i=$!
	sleep 0.3
	# It does not wait for the end of the removal
	py list 1,1,- "2,3,${V[2]}" "3,1,${V[3]}" || fail "$bs: list while it is removed"
	py freeze $i || fail "$bs: freeze"
	wait $i || fail "$bs: remove 2"
	grep -q "${V[2]}" /proc/mounts && fail "$bs: still in /proc/mounts"
	touch /tmp/stop
	for i in "${kids[@]}"; do wait "$i" || fail "$bs: while it was removed"; done
	py remove 2 ENODEV || fail "$bs: remove 2 again"
	py list 1,1,- "3,1,${V[3]}" || fail "$bs: list without 2"
	# Nothing uses the device now
	losetup -d "${V[2]}" && [ -z "$(losetup -j $W/2.img)" ] ||
	    fail "$bs: the device is busy"
	V[2]=; rm -f $W/2.img
	py check a b || fail "$bs: check without 2"
	py special check || fail "$bs: special"
	py down 1 "$DOWN" || fail "$bs: down"
	umount $M
	mnt 3 || { fail "$bs: no mount without 2"; return; }
	py check a b || fail "$bs: check after the mount"
	py special check || fail "$bs: special after the mount"
	umount $M
	check "$bs: volume 2 removed" 1 3
	mnt 3 || { fail "$bs: no mount"; return; }
	rm -r $M/b
	py remove 3 OK || py remove 2 OK || fail "$bs: remove the other one"
	py check a || fail "$bs: check with one"
	umount $M
	check "$bs: one volume again" 1
	mnt || { fail "$bs: no mount with one"; return; }
	py check a || fail "$bs: check with one, after the mount"
	py special check || fail "$bs: special with one"
	umount $M
}

# Disks that were volumes once, or never, are still given to the mount
leftover() {	# KiB of a block
	local bs=$1 sum n
	echo "== blocks of $bs KiB: disks that are no volumes any more"
	device 1 200m; device 2 100m; device 3 100m; device 4 100m
	/opt/advfs/mkfs_advfs -F -x v5 -b "$bs"k "${V[1]}" > /tmp/err 2>&1 || return
	mnt || { fail "$bs: no mount"; return; }
	py add "${V[2]}" OK || fail "$bs: add 2"
	py write a 100 || fail "$bs: write a"
	py cancel 2 EINVAL || fail "$bs: cancel without a removal"
	py cancel 9 ENODEV || fail "$bs: cancel for no volume"
	umount $M
	# As it was before it was removed
	cp $W/2.img $W/old.img
	mnt 2 || fail "$bs: no mount with 2"
	py remove 2 OK || fail "$bs: remove 2"
	umount $M
	mnt 2 || fail "$bs: no mount with a disk without a header"
	has "${V[2]}" && fail "$bs: a disk without a header is used"
	umount $M
	cat $W/old.img > "${V[2]}"; sync "${V[2]}"
	sum=$(sha256sum < $W/2.img)
	for i in 1 2; do
		mnt 2 || { fail "$bs: no mount with the old disk"; break; }
		has "${V[2]}" && fail "$bs: the old disk is used"
		dmesg | tail -n 5 | grep -q "${V[2]} is not used" || fail "$bs: no message"
		umount $M
		mount -t advfs -o "ro,norecovery,volumes=${V[2]}" "${V[1]}" $M ||
		    fail "$bs: no mount without the journal"
		umount $M
		mnt 2 || fail "$bs: no mount after that"
		py write "b$i" 20 || fail "$bs: write b"
		py down 1 "$DOWN"
		umount $M
	done
	# Its number has another one now
	mnt; py add "${V[3]}" OK 2 || fail "$bs: add 3"
	py write c 100 || fail "$bs: write c"
	py down 1 "$DOWN"
	umount $M
	for i in "2 3" "3 2" "3 4 2"; do
		mnt $i || { fail "$bs: no mount with $i"; continue; }
		has "${V[3]}" || fail "$bs: $i: volume 2 is not there"
		has "${V[2]}" && fail "$bs: $i: the old disk is used"
		py check a b1 b2 c || fail "$bs: $i: check"
		umount $M
		mount -t advfs -o "ro,norecovery,volumes=${V[2]}:${V[3]}" "${V[1]}" $M ||
		    fail "$bs: $i: no mount without the journal"
		umount $M
		mnt $i || fail "$bs: $i: no mount after that"
		# A second mount has the same options
		(M=$M.2; mkdir -p $M; mnt $i && umount $M) || fail "$bs: $i: no second mount"
		(M=$M.2; mnt 4 2>/dev/null && umount $M) &&
		    fail "$bs: $i: a second mount without volume 2"
		py down 1 "$DOWN"
		umount $M
	done
	# And what is needed must be there, also for what the journal has
	n=$(sha256sum < $W/1.img)
	mnt 2 2>/dev/null && { fail "$bs: a mount with the old disk only"; umount $M; }
	mnt 4 2>/dev/null && { fail "$bs: a mount with an empty disk only"; umount $M; }
	for i in "${V[1]}:${V[3]}" "${V[3]}:${V[1]}" "${V[1]}"; do
		mount -t advfs -o "experimental,volumes=$i" "${V[2]}" $M 2>/dev/null &&
		    { fail "$bs: a mount by the old disk"; umount $M; }
	done
	[ "$n" = "$(sha256sum < $W/1.img)" ] || fail "$bs: written although a volume is missing"
	[ "$sum" = "$(sha256sum < $W/2.img)" ] || fail "$bs: written to the old disk"
	# Volume 1 can be the other one, but then this one cannot go
	mount -t advfs -o "experimental,volumes=${V[1]}" "${V[3]}" $M ||
	    fail "$bs: no mount by volume 2"
	py remove 2 EBUSY || fail "$bs: remove the volume that was mounted"
	umount $M
	mnt 3 || { fail "$bs: no mount in the end"; return; }
	py check a b1 b2 c || fail "$bs: check in the end"
	umount $M
	check "$bs: the old disk is not used" 1 3
	rm $W/old.img
	device 4 24m
}

# The filesystem fails while a volume is removed
crash_remove() {	# KiB of a block
	local i n kid with=0 without=0 early=0 both=1 took=0 start full=0 free cancels=0
	echo "== blocks of $1 KiB: fail while a volume is removed"
	device 1 200m; device 2 100m
	/opt/advfs/mkfs_advfs -F -x v5 -b "$1"k "${V[1]}" > /tmp/err 2>&1 || return
	for i in $(seq 1 49); do
		if [ $both = 1 ]; then
			mnt || { fail "crash $1: no mount"; break; }
			py add "${V[2]}" OK || { fail "crash $1: add"; break; }
			py write "y$i" 60 > /dev/null || fail "crash $1: write"
			[ "$i" -lt 3 ] || rm -rf "$M/y$((i - 2))"
			umount $M; both=2
			mnt 2 || { fail "crash $1: no mount with 2"; break; }
		fi
		n=$(sed -n 's/.*volume \([0-9]*\) added.*/\1/p' <(dmesg) | tail -n 1)
		if [ "$i" = 1 ]; then
			# How long does it take, in ms?
			start=$(date +%s%N)
			py remove "$n" OK || { fail "crash $1: remove"; break; }
			took=$((($(date +%s%N) - start) / 1000000))
			# Nothing of it is only in the log when its header is gone
			py down 2 "$DOWN"
			umount $M; both=1
			if mount -t advfs -o ro,norecovery "${V[1]}" $M; then
				py check "y$i" > /dev/null || fail "crash $1: check without the log"
				umount $M
			else
				fail "crash $1: without the log it needs the volume that was removed"
			fi
			continue
		fi
		py remove "$n" OK 2>/dev/null & kid=$!
		sleep "$(awk "BEGIN { print ($i % 16) * $took / 16000 }")"
		py down $((1 + i % 2)) "$DOWN" 2>/dev/null
		wait $kid && early=$((early + 1))
		umount $M
		mnt 2 || { fail "crash $1: no mount after it"; break; }
		if has "${V[2]}"; then
			with=$((with + 1))
			py check "y$i" > /dev/null || fail "crash $1: check with it"
			umount $M
			check "crash $1: volume 2 is there" 1 2 > /dev/null || break
			# It goes on from there
			mnt 2 || { fail "crash $1: no second mount"; break; }
			if [ $full = 0 ] && dmesg | tail -n 3 | grep -q "volume $n is being removed"; then
				# Without room, it is in use again
				full=1
				py write z 1000 > /dev/null || fail "crash $1: write z"
				free=$(stat -f -c %f $M)
				py remove "$n" ENOSPC || fail "crash $1: remove without room"
				[ "$(stat -f -c %f $M)" -gt "$free" ] ||
				    fail "crash $1: volume $n is not in use again"
				py check z > /dev/null || fail "crash $1: check z"
				rm -r $M/z
			elif dmesg | tail -n 3 | grep -q "volume $n is being removed"; then
				# Or somebody decides that
				cancels=$((cancels + 1))
				free=$(stat -f -c %f $M)
				py cancel "$n" OK || fail "crash $1: cancel"
				[ "$(stat -f -c %f $M)" -gt "$free" ] ||
				    fail "crash $1: volume $n is not in use after a cancel"
				py cancel "$n" EINVAL || fail "crash $1: cancel twice"
				py check "y$i" > /dev/null || fail "crash $1: check after a cancel"
				umount $M
				check "crash $1: cancelled" 1 2 > /dev/null || break
				mnt 2 || { fail "crash $1: no mount after a cancel"; break; }
				dmesg | tail -n 3 | grep -q "is being removed" &&
				    fail "crash $1: the cancel is forgotten"
			fi
			py remove "$n" OK || { fail "crash $1: remove again"; break; }
			umount $M
		fi
		without=$((without + 1))
		mountpoint -q $M && umount $M
		mnt || { fail "crash $1: neither with nor without it"; break; }
		py check "y$i" > /dev/null || fail "crash $1: check without it"
		umount $M
		check "crash $1: without volume 2" 1 > /dev/null || break
		both=1
	done
	mountpoint -q $M && umount $M
	[ $full = 1 ] && [ $cancels -gt 0 ] || fail "crash $1: no removal was only begun"
	echo "$with with the volume, $without without in the end, $early after the end, $cancels cancelled, $took ms"
}

DOWN=${DOWN:-0x8004587d}
CRASH=${CRASH:-0.4}
page=$(getconf PAGESIZE)
modprobe dm-delay
for bs in ${V5_BLOCKS:-4 16 64}; do
	adding "$bs" || break
	crash "$bs"
	removing "$bs"
	leftover "$bs"
	crash_remove "$bs"
done
echo "$bad failures"
[ $bad = 0 ]
