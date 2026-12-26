#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The index of large folders of version 5: many names come and go, also with a crash in
# between, a volume of the index is removed, and an index that is damaged is not used.
# After each step the volume is checked by v5check if that is in the guest tools.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-index.sh
set -u
M=/mnt/test W=/mnt/v5
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=4g none $W || exit 1
cat > /tmp/v5img.py <<'P'
"""v5img.py bit <image>: folders can have an index.
v5img.py index <image> <how>: change all blocks of indexes, or only count them"""
import struct, sys
CMD, IMAGE = sys.argv[1:3]
table = []
for i in range(256):
    for _ in range(8):
        i = i >> 1 ^ (0x82F63B78 if i & 1 else 0)
    table.append(i)

def crc32c(b):
    c = 0xFFFFFFFF
    for x in b:
        c = c >> 8 ^ table[(c ^ x) & 255]
    return c ^ 0xFFFFFFFF

f = open(IMAGE, "r+b")

def get(at, n):
    f.seek(at)
    return bytearray(f.read(n))

def put(at, b):
    f.seek(at)
    f.write(b)

first = get(131072, 512)
size, far = struct.unpack_from("<I", first, 64)[0], struct.unpack_from("<Q", first, 128)[0]
if CMD == "bit":
    for at in 131072, 196608, far:
        h = get(at, 512)
        struct.pack_into("<Q", h, 88, struct.unpack_from("<Q", h, 88)[0] | 1)
        struct.pack_into("<I", h, 508, crc32c(h[:508]))
        put(at, h)
else:
    how, n = sys.argv[3], 0
    f.seek(0, 2)
    for at in range(262144, f.tell(), size):
        h = get(at, 200)
        if h[:4] != b"AV5T" or h[128:130] != b"\2\0" or at // size != \
                struct.unpack_from("<Q", h, 24)[0] & (1 << 52) - 1:
            continue
        n += 1
        if how == "count" or how != "crc" and h[131]:
            continue
        b = get(at, size)
        if how == "crc":
            b[300] ^= 1
        else:
            # Another block of the folder in each entry, or one behind its end
            for i in range(struct.unpack_from("<I", b, 132)[0]):
                b[192 + 16 * i + 8] ^= 1
                if how == "end":
                    b[192 + 16 * i + 12] |= 1
            b[4:8] = bytes(4)
            struct.pack_into("<I", b, 4, crc32c(b))
        put(at, b)
    print(n)
P
cat > /tmp/v5names.py <<'P'
"""v5names.py <command> <folder> ..."""
import ctypes, errno, os, pickle, random, struct, subprocess, sys
CMD, D, ARGS = sys.argv[1], sys.argv[2], sys.argv[3:]

def name(rnd, most):
    n = rnd.randrange(most)
    # Always the same length for a number
    return f"{n}-".ljust([1, 12, 30, 90, 255][n * 7 % 5], "x")[:255]

def drop():
    with open("/proc/sys/vm/drop_caches", "w") as f:
        f.write("2")

def compare(want, others=()):
    drop()
    for n, ino in want.items():
        if os.lstat(f"{D}/{n}").st_ino != ino:
            sys.exit(f"{n}: another file")
    for n in others:
        if os.path.lexists(f"{D}/{n}"):
            sys.exit(f"{n} is there")
    got = {e.name: e.inode() for e in os.scandir(D)}
    if got != want:
        sys.exit(f"{len(got)} names, not {len(want)}, "
                 f"{len(got.items() ^ want.items())} differ")

def is_dir(p):
    return os.path.isdir(p) and not os.path.islink(p)

if CMD == "stir":
    # seed, operations, names, file for the state, share of new names
    rnd = random.Random(int(ARGS[0]))
    most, more = int(ARGS[2]), float(ARGS[4])
    have = {e.name: e.inode() for e in os.scandir(D)} if os.path.isdir(D) else {}
    os.makedirs(D, exist_ok=True)
    os.makedirs(D + ".other", exist_ok=True)
    seen = set()
    for op in range(int(ARGS[1])):
        n, m = name(rnd, most), name(rnd, most)
        a, b, o = f"{D}/{n}", f"{D}/{m}", f"{D}.other/{m}"
        seen |= {n, m}
        what = rnd.random()
        if n not in have:
            if what > more:
                continue
            if what < 0.05:
                os.mkdir(a)
            elif what < 0.1 and have:
                p = rnd.choice(list(have))
                if is_dir(f"{D}/{p}"):
                    os.symlink(p, a)
                else:
                    os.link(f"{D}/{p}", a, follow_symlinks=False)
            else:
                os.close(os.open(a, os.O_CREAT | os.O_EXCL))
            have[n] = os.lstat(a).st_ino
        elif what < more / 2:
            # To another name, which can be there, or out of the folder and back
            if n == m or m in have and (is_dir(a) or is_dir(b) or
                                        have[n] == have[m]):
                continue
            if rnd.random() < 0.3 and not is_dir(a):
                os.rename(a, o)
                os.rename(o, b)
            else:
                os.rename(a, b)
            have[m] = have.pop(n)
        elif what > 1 - (1 - more / 2) / 2:
            os.rmdir(a) if is_dir(a) else os.unlink(a)
            del have[n]
        if op % 2000 == 1999:
            drop()
    compare(have, seen - set(have))
    with open(ARGS[3], "wb") as f:
        pickle.dump(have, f)
    print(f"{len(have)} names in {os.stat(D).st_size >> 10} KiB")
elif CMD == "check":
    with open(ARGS[0], "rb") as f:
        compare(pickle.load(f), ["nothing", "x" * 255])
elif CMD == "same":
    # After a crash: what the folder lists can be found, and the other way round
    os.makedirs(D, exist_ok=True)
    got = {e.name: e.inode() for e in os.scandir(D)}
    compare(got)
    rnd = random.Random(1)
    for _ in range(3000):
        n = name(rnd, int(ARGS[0]))
        if os.path.lexists(f"{D}/{n}") != (n in got):
            sys.exit(f"{n}: listed: {n in got}")
elif CMD == "many":
    os.makedirs(D, exist_ok=True)
    for i in range(int(ARGS[0])):
        os.close(os.open(f"{D}/file{i}", os.O_CREAT | os.O_EXCL))
elif CMD == "grow":
    # In half of them, only a rename makes the folder longer, and so also its index
    for i in range(int(ARGS[0])):
        d = f"{D}/{i}"
        os.makedirs(d)
        for n in range(1200):
            os.close(os.open(f"{d}/{n}", os.O_CREAT | os.O_EXCL))
            if i % 2:
                os.rename(f"{d}/{n}", f"{d}/{n:0200}")
        drop()
        for n in range(1200):
            if os.path.lexists(f"{d}/{n}") == (i % 2 == 1):
                sys.exit(f"{d}/{n}: before the rename")
        if len(os.listdir(d)) != 1200:
            sys.exit(f"{d}: {len(os.listdir(d))} names")
elif CMD == "swap":
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.renameat2(-100, D.encode(), -100, ARGS[0].encode(), 2):
        sys.exit(f"exchange: {os.strerror(ctypes.get_errno())}")
elif CMD == "limit":
    # The limit of a user is so that the folder can have its fourth block or an index
    libc = ctypes.CDLL(None, use_errno=True)
    libc.quotactl(ctypes.c_uint(0x800002 << 8), ARGS[0].encode(), 5, None)
    def quota(blks):
        b = struct.pack("<8QII", blks * int(ARGS[1]), 0, 0, 0, 0, 0, 0, 0, 1, 0)
        if libc.quotactl(ctypes.c_uint(0x800008 << 8), ARGS[0].encode(), 1000, b):
            sys.exit(f"no limit: {os.strerror(ctypes.get_errno())}")
    quota(4)
    os.mkdir(D)
    os.chown(D, 1000, 1000)
    os.close(os.open(D + ".file", os.O_CREAT))
    os.chmod(D + ".file", 0o666)
    os.setegid(1000)
    os.seteuid(1000)
    n = 0
    try:
        while True:
            os.link(D + ".file", f"{D}/{n:0250}")
            n += 1
    except OSError as e:
        if e.errno != errno.EDQUOT:
            raise
    size = os.stat(D).st_size // 1024 // int(ARGS[1])
    print(f"{n} names, {size} blocks")
    if size != 4 or len(os.listdir(D)) != n:
        sys.exit(f"the folder has {size} blocks")
elif CMD == "known":
    # Remove, rename and add names that the kernel still knows, while the index on the
    # disk gets a damage
    l = sorted(os.listdir(D))
    for n in l:
        os.lstat(f"{D}/{n}")
    os.sync()
    subprocess.run(["python3", "/tmp/v5img.py", "index", *ARGS], check=True)
    with open("/proc/sys/vm/drop_caches", "w") as f:
        f.write("1")
    os.unlink(f"{D}/{l[0]}")
    os.rename(f"{D}/{l[1]}", f"{D}/{l[1]}.new")
    want = sorted(l[2:] + [l[1] + ".new"])
    if sorted(os.listdir(D)) != want:
        sys.exit("other names after the damage")
elif CMD == "less":
    # In another order, and all but so many
    l = os.listdir(D)
    random.Random(5).shuffle(l)
    for n in l[int(ARGS[0]):]:
        p = f"{D}/{n}"
        os.rmdir(p) if is_dir(p) else os.unlink(p)
P
echo 4 > /proc/sys/vm/drop_caches	# no message for each time
bad=0
declare -a V
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
py() { python3 /tmp/v5names.py "$@"; }
# The images are only changed while no device has them in its cache
detach() {
	local i
	for i in "${!V[@]}"; do [ -z "${V[$i]}" ] || losetup -d "${V[$i]}"; V[$i]=; done
}
attach() { V[$1]=$(losetup -f --show "$W/$1.img"); }
image() {	# number, size
	truncate -s 0 "$W/$1.img"
	truncate -s "$2" "$W/$1.img"
}
mnt() {		# another volume
	mount -t advfs -o "experimental${1:+,volumes=$1}" "${V[1]}" $M 2>/tmp/err
}
check() {	# what
	command -v v5check >/dev/null || return 0
	v5check $W/1.img > /tmp/check 2>&1 && { tail -n 2 /tmp/check; return 0; }
	fail "$*: v5check"; head -n 20 /tmp/check; return 1
}
ioc() {		# number, path, volume
	python3 -c 'import fcntl, os, struct, sys
fcntl.ioctl(os.open(sys.argv[1], os.O_RDONLY), 1 << 30 | 264 << 16 | ord("A") << 8 |
            int(sys.argv[2]), struct.pack("256sII", sys.argv[3].encode(),
                                          int(sys.argv[4]), 0))' $M "$@"
}
down() {	# how
	python3 -c 'import fcntl, os, struct, sys
fcntl.ioctl(os.open(sys.argv[1], os.O_RDONLY), 0x8004587d,
            struct.pack("I", int(sys.argv[2])))' $M "$1"
}
mkfs() {	# KiB of a block, "old" without the bit
	detach
	image 1 600m
	/opt/advfs/mkfs_advfs -F -x v5 -b "$1"k $W/1.img > /tmp/err 2>&1 || return 1
	[ "${2:-}" = old ] || python3 /tmp/v5img.py bit $W/1.img
	attach 1
}
trusted() { ! dmesg | grep -q "index is not used"; }

# Check it while it is not mounted, and mount it again
again() {
	umount $M
	check "$@"
	mnt || { fail "$*: no mount: $(cat /tmp/err)"; return 1; }
}

stir() {	# KiB of a block, seed
	local n=$((1000 + 3000 * ($2 % 3)))
	mkfs "$1"
	mnt || { fail "stir $*: no mount"; return; }
	py stir $M/d "$2" 12000 $n /tmp/state 1 || fail "stir $*: more"
	again "stir $*" || return
	py check $M/d /tmp/state || fail "stir $*: another mount"
	py stir $M/d "$2"1 12000 $n /tmp/state 0.5 || fail "stir $*: less"
	again "stir $*, less" || return
	py check $M/d /tmp/state || fail "stir $*: another mount, less"
	py less $M/d 5 || fail "stir $*: 5 names"
	again "stir $*, 5 names" || return
	py stir $M/d "$2"2 3000 $n /tmp/state 1 || fail "stir $*: more again"
	py less $M/d 0 && rmdir $M/d $M/d.other || fail "stir $*: delete"
	umount $M
	check "stir $*, deleted"
	trusted || fail "stir $*: an index was wrong"
}

large() {	# KiB of a block, names
	local free now
	mkfs "$1"
	mnt || { fail "large $*: no mount"; return; }
	mkdir $M/x
	rmdir $M/x
	again "large $*, empty" || return
	free=$(stat -f -c %f $M)
	py many $M/d "$2" || fail "large $*: create"
	[ "$(ls -f $M/d | wc -l)" = $(($2 + 2)) ] || fail "large $*: list"
	again "large $*" || return
	py less $M/d 1000 || fail "large $*: remove"
	again "large $*, 1000 names" || return
	py less $M/d 0 && rmdir $M/d || fail "large $*: delete"
	again "large $*, deleted" || return
	now=$(stat -f -c %f $M)
	# The files with the cells and the numbers stay larger
	[ $(((free - now) * $1)) -lt $(($2 * 3 / 4 + 1024)) ] ||
	    fail "large $*: $free blocks were free, and now $now"
	umount $M
	trusted || fail "large $*: an index was wrong"
}

crash() {	# KiB of a block
	local i kid
	mkfs "$1"
	for i in $(seq 1 12); do
		mnt || { fail "crash $1 $i: no mount: $(cat /tmp/err)"; return; }
		py same $M/d 3000 || fail "crash $1 $i: names"
		py stir $M/d "$i" 200000 3000 /tmp/state 0.8 > /dev/null 2>&1 & kid=$!
		sleep "$((i % 4 + 1)).$((i % 10))"
		down $((1 + i % 2))
		wait $kid
		again "crash $1 $i" > /dev/null || return
		umount $M
	done
	trusted || fail "crash $1: an index was wrong"
}

damage() {	# KiB of a block, how
	local n
	mkfs "$1"
	mnt || { fail "damage $*: no mount"; return; }
	py stir $M/d 3 6000 4000 /tmp/state 1 > /dev/null || fail "damage $*: names"
	# A mount writes the blocks again that are in the last segment of the log
	again "damage $*, before" > /dev/null || return
	touch $M/file
	umount $M
	detach
	n=$(python3 /tmp/v5img.py index $W/1.img "$2")
	[ "$n" -gt 0 ] || fail "damage $*: no index"
	attach 1
	dmesg -C
	mnt || { fail "damage $*: no mount"; return; }
	py check $M/d /tmp/state || fail "damage $*: names"
	trusted && fail "damage $*: not found"
	py stir $M/d 4 6000 4000 /tmp/state 0.8 || fail "damage $*: more changes"
	umount $M
	dmesg -C
	[ "$2" = crc ] || check "damage $*"
	mnt || { fail "damage $*: no mount after it"; return; }
	py check $M/d /tmp/state || fail "damage $*: names after it"
	# There is a mark in the folder now
	trusted || fail "damage $*: no mark"
	# The folder goes, and what cannot be read of its index stays in use
	rm -rf $M/d || fail "damage $*: delete"
	umount $M
	mnt || { fail "damage $*: no mount after the deletion"; return; }
	dmesg | grep "cannot be deleted" && fail "damage $*: the folder stays"
	[ "$2" != crc ] || dmesg | grep -q "index of file .* is damaged, and" ||
	    fail "damage $*: nothing was given up"
	umount $M
}

volumes() {	# KiB of a block
	local i kid
	mkfs "$1"
	image 2 300m
	attach 2
	mnt || { fail "volumes $1: no mount"; return; }
	ioc 1 "${V[2]}" 0 || fail "volumes $1: add"
	# Folders on both volumes
	for i in 1 2 3 4; do
		py stir $M/d$i $i 5000 3000 /tmp/state$i 1 || fail "volumes $1: names"
	done
	py stir $M/d1 7 60000 3000 /tmp/state1 0.8 & kid=$!
	ioc 2 "" 2 || fail "volumes $1: remove"
	wait $kid || fail "volumes $1: changes while it was removed"
	for i in 1 2 3 4; do
		py check $M/d$i /tmp/state$i || fail "volumes $1: folder $i"
	done
	again "volumes $1" || return
	for i in 1 2 3 4; do
		py check $M/d$i /tmp/state$i || fail "volumes $1: folder $i, mounted"
	done
	umount $M
	trusted || fail "volumes $1: an index was wrong"
}

moves() {	# KiB of a block
	mkfs "$1"
	mnt || { fail "moves $1: no mount"; return; }
	py grow $M/g 4 || fail "moves $1: grow"
	py many $M/a 9000 || fail "moves $1: a"
	py many $M/b/b 9000 || fail "moves $1: b"
	mkdir $M/c
	mv $M/a $M/c/a || fail "moves $1: a to another folder"
	py swap $M/c/a $M/b/b || fail "moves $1: exchange"
	[ "$(stat -c %i $M/c/a/..) $(stat -c %i $M/b/b/..)" = \
	    "$(stat -c %i $M/c) $(stat -c %i $M/b)" ] || fail "moves $1: .."
	trusted || fail "moves $1: an index was wrong"
	again "moves $1" || return
	rm -r $M/a $M/b $M/c $M/g 2>/dev/null
	again "moves $1, deleted" && umount $M
	trusted || fail "moves $1: an index was wrong in the end"
}

known() {	# KiB of a block, how
	mkfs "$1"
	mnt || { fail "known $*: no mount"; return; }
	py many $M/d 9000 || fail "known $*: names"
	again "known $*, before" > /dev/null || return
	touch $M/file
	again "known $*, before" > /dev/null || return
	dmesg -C
	py known $M/d $W/1.img "$2" || fail "known $*: a change failed"
	trusted && fail "known $*: not found"
	umount $M
	dmesg -C
}

limit() {	# KiB of a block
	mkfs "$1"
	mnt || { fail "limit $1: no mount"; return; }
	py limit $M/d "${V[1]}" "$1" || fail "limit $1"
	umount $M
	check "limit $1"
}

old() {		# KiB of a block
	mkfs "$1" old
	mnt || { fail "old $1: no mount"; return; }
	py stir $M/d 3 6000 4000 /tmp/state 1 || fail "old $1: names"
	umount $M
	check "old $1"
	detach
	[ "$(python3 /tmp/v5img.py index $W/1.img count)" = 0 ] ||
	    fail "old $1: there is an index"
}

page=$(getconf PAGESIZE)
for bs in ${V5_BLOCKS:-4 16 64}; do
	echo "== blocks of $bs KiB"
	dmesg -C
	mkfs "$bs" || { fail "mkfs $bs: $(cat /tmp/err)"; continue; }
	if ! mnt; then
		[ $((bs * 1024)) -gt "$page" ] && { echo "not with this kernel"; continue; }
		fail "$bs: no mount: $(cat /tmp/err)"
		continue
	fi
	umount $M
	for seed in $(seq 1 "${V5_COUNT:-3}"); do stir "$bs" "$seed"; done
	large "$bs" "${V5_NAMES:-60000}"
	crash "$bs"
	volumes "$bs"
	moves "$bs"
	limit "$bs"
	old "$bs"
	for how in crc block end; do damage "$bs" $how; known "$bs" $how; done
done
detach
umount $W
echo "$bad failures"
[ $bad = 0 ]
