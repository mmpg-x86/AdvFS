#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Version 5: turn on a feature of a mounted filesystem with three volumes. All volumes
# are on one disk that logs its writes, so the test can cut the power behind each of
# them: the filesystem has the feature or not, and volume 1 has it before the others.
# Then the same with writes that fail, and while others work. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-features.sh
set -u
M=/mnt/test W=/mnt/v5
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=6g none $W || exit 1
SIZE=(0 128 64 64)	# MiB of each volume
START=(0 0 128 192)
cat > /tmp/v5feat.py <<'P'
"""v5feat.py <command> ..."""
import errno, fcntl, os, struct, sys, threading, time
CMD, ARGS = sys.argv[1], sys.argv[2:]
MIB = 1 << 20
VOLS = (0, 128 * MIB), (128 * MIB, 64 * MIB), (192 * MIB, 64 * MIB)
MAIN, NEAR = 131072, 196608
IOC = 3 << 30 | 64 << 16 | ord("A") << 8 | 6
FLUSH, FUA, DISCARD, MARK = 1, 2, 4, 8

def features(path, *add, spare=0):
    b = bytearray(struct.pack("<8Q", *(add or (0, 0, 0)), 0, 0, 0, 0, spare))
    fd = os.open(path, os.O_RDONLY)
    try:
        fcntl.ioctl(fd, IOC, b)
    finally:
        os.close(fd)
    return struct.unpack("<8Q", b)

def log(path):
    """The writes: number, flags, byte, length, where the data is, name of a mark"""
    f = open(path, "rb")
    magic, version, nr, sector = struct.unpack("<QQQI", f.read(28))
    if magic != 0x6A736677736872 or version != 1:
        sys.exit("this is no log")
    at = sector
    for i in range(nr):
        f.seek(at)
        where, count, flags, data = struct.unpack("<4Q", f.read(32))
        name = f.read(data) if flags & MARK else b""
        at += sector
        yield i, flags, where * sector, count * sector, at, name
        if not flags & (DISCARD | MARK):
            at += count * sector

if CMD == "on":
    # mountpoint, what is on after that or the name of an error, what to turn on
    try:
        got = str(features(ARGS[0], *map(int, ARGS[2:]))[1])
    except OSError as e:
        got = errno.errorcode[e.errno]
    if got != ARGS[1]:
        sys.exit(f"{got}, not {ARGS[1]}")
elif CMD == "wrong":
    # What nobody knows, and a field that must be 0
    known = features(ARGS[0])[3:6]
    if known != (0, 1, 0):
        sys.exit(f"the module knows {known}")
    for add, spare, want in ((1 << 63, 0, 0), 0, errno.EOPNOTSUPP), \
            ((0, 2, 0), 0, errno.EOPNOTSUPP), ((0, 3, 0), 0, errno.EOPNOTSUPP), \
            ((0, 0, 1), 0, errno.EOPNOTSUPP), ((0, 1, 0), 1, errno.EINVAL):
        try:
            features(ARGS[0], *add, spare=spare)
        except OSError as e:
            if e.errno != want:
                sys.exit(f"{add}: {e}")
        else:
            sys.exit(f"{add}: no error")
    os.seteuid(1000)
    try:
        features(ARGS[0], 0, 1, 0)
    except PermissionError:
        pass
    else:
        sys.exit("anybody can do it")
    if features(ARGS[0])[1]:
        sys.exit("it is on")
elif CMD == "busy":
    # Others create and delete files in a large folder and in new ones meanwhile
    stop, errors = False, []
    def work(n):
        i = 0
        try:
            while not stop:
                d = f"{ARGS[0]}/big" if i % 2 else f"{ARGS[0]}/new"
                os.makedirs(d, exist_ok=True)
                fd = os.open(f"{d}/t{n}-{i}", os.O_CREAT | os.O_EXCL | os.O_WRONLY)
                os.write(fd, b"x" * 5000)
                if i % 16 == 0:
                    os.fsync(fd)
                os.close(fd)
                if i >= 2000:
                    os.unlink(f"{d}/t{n}-{i - 2000}")
                i += 1
        except OSError as e:
            errors.append(e)
    threads = [threading.Thread(target=work, args=(n,)) for n in range(8)]
    for t in threads:
        t.start()
    time.sleep(0.5)
    got = features(ARGS[0], 0, 1, 0)[1]
    time.sleep(1)
    stop = True
    for t in threads:
        t.join()
    if errors or got != 1:
        sys.exit(f"{got} {errors}")
elif CMD == "entries":
    # log: the writes between the two marks, and which of them are to a header
    on = flushed = False
    for i, flags, at, n, _, name in log(ARGS[0]):
        if name:
            on = name.startswith(b"begin")
            if on:
                print(i, "begin")
        elif on and not n:
            flushed = bool(flags & FLUSH)  # that of the next write
        elif on:
            flushed = flushed or bool(flags & FLUSH)
            v = [k for k, (start, size) in enumerate(VOLS) if start <= at < start + size][0]
            off = at - VOLS[v][0]
            what = "main" if off <= MAIN < off + n else \
                "near" if off <= NEAR < off + n else "other"
            print(i, what, v + 1, "durable" if flags & FUA and flushed else "-", off)
            flushed = False
elif CMD == "replay":
    # log, image, last entry
    f, out = open(ARGS[0], "rb"), open(ARGS[1], "r+b")
    for i, flags, at, n, data, name in log(ARGS[0]):
        if i > int(ARGS[2]):
            break
        if name or not n:
            continue
        out.seek(at)
        if flags & DISCARD:
            out.write(bytes(n))
        else:
            f.seek(data)
            out.write(f.read(n))
elif CMD == "headers":
    # Of each volume, whether the far copy, the near one and the header have it
    f = open(ARGS[0], "rb")
    def get(at):
        f.seek(at)
        return struct.unpack("<Q", f.read(8))[0]
    for start, _ in VOLS:
        far = get(start + MAIN + 128)
        print(*(get(start + at + 88) & 1 for at in (far, NEAR, MAIN)), sep="", end=" ")
elif CMD == "index":
    # image, size of a block: how many leaves of the index of a folder it has
    b, size = open(ARGS[0], "rb").read(), int(ARGS[1])
    print(sum(b[at:at + 4] == b"AV5T" and b[at + 128:at + 130] == b"\2\0"
              for at in range(0, len(b), size)))
P
bad=0
declare -a L V
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
py() { python3 /tmp/v5feat.py "$@"; }
headers() { py headers "$1" | sed 's/ $//'; }
# Volume $1 on the disk $2
table() { echo "0 $((SIZE[$1] * 2048)) linear $2 $((START[$1] * 2048))"; }
volumes() {
	local i
	for i in 1 2 3; do
		dmsetup create "vol$i" --table "$(table $i "$1")" || return 1
		V[$i]=/dev/mapper/vol$i
	done
}
gone() {
	local i
	for i in 1 2 3; do dmsetup remove --retry "vol$i" 2>/dev/null; done
}
swap_table() {	# volume, file with its new table
	dmsetup suspend --noflush --nolockfs "vol$1" && dmsetup load "vol$1" "$2" &&
	    dmsetup resume "vol$1" || fail "table of volume $1"
}
images() { rm -f "${W:?}"/{disk,good,cut,log,c1,c2,c3}.img; }
mnt() { mount -t advfs -o "${1:-rw},experimental,volumes=${V[2]}:${V[3]}" "${V[1]}" $M; }
add() {
	python3 -c 'import fcntl, os, struct, sys
fcntl.ioctl(os.open(sys.argv[1], os.O_RDONLY), 1 << 30 | 264 << 16 | ord("A") << 8 | 1,
            struct.pack("256sII", sys.argv[2].encode(), 0, 0))' $M "$1"
}
down() {
	python3 -c 'import fcntl, os, struct, sys
fcntl.ioctl(os.open(sys.argv[1], os.O_RDONLY), 0x8004587d, struct.pack("I", 1))' $M
}
check() {	# what, image
	command -v v5check >/dev/null || return 0
	local i
	for i in 1 2 3; do
		dd if="$2" of=$W/c$i.img bs=1M skip=${START[$i]} count=${SIZE[$i]} status=none
	done
	v5check $W/c1.img $W/c2.img $W/c3.img > /tmp/check 2>&1 && return
	# A folder that was large before does not get an index
	grep -q ERR /tmp/check && ! grep ERR /tmp/check | grep -qv "but no index" && return
	fail "$1: v5check"; head -n 20 /tmp/check
}
contents() { (cd $M && find . -type f -print0 | sort -z | xargs -0 sha256sum | sha256sum); }

# A filesystem in $W/disk.img, with a folder that is worth an index
make_fs() {	# KiB of a block
	images
	truncate -s 256m $W/disk.img
	L[0]=$(losetup -f --show $W/disk.img)
	volumes "${L[0]}" || { fail "$1: volumes"; return 1; }
	/opt/advfs/mkfs_advfs -F -x v5 -b "$1"k "${V[1]}" > /tmp/err 2>&1 ||
	    { fail "mkfs $1: $(cat /tmp/err)"; return 1; }
	mount -t advfs -o experimental "${V[1]}" $M || { fail "$1: no mount"; return 1; }
	add "${V[2]}" && add "${V[3]}" || fail "$1: add"
	mkdir $M/big
	seq -f "$M/big/a file with a name that is not short, number %.0f" 6000 |
	    xargs -d '\n' touch
	dd if=/dev/urandom of=$M/data bs=1M count=8 status=none
	py on $M 0 || fail "$1: it is on already"
	umount $M
}

# The power goes behind each write
cuts() {	# KiB of a block
	local want last n=0 has=0 what vols v got old kind durable lines e
	make_fs "$1" || return
	gone
	cp $W/disk.img $W/good.img
	truncate -s 1g $W/log.img
	L[1]=$(losetup -f --show $W/log.img)
	dmsetup create logged --table \
	    "0 $((256 * 2048)) log-writes ${L[0]} ${L[1]}" || { fail "log-writes"; return; }
	volumes /dev/mapper/logged
	mnt || { fail "$1: no mount"; return; }
	want=$(contents)
	py wrong $M || fail "$1: what must be refused"
	sync -f $M; sleep 0.2
	dmsetup message logged 0 mark begin
	py on $M 1 0 1 0 || fail "$1: turn it on"
	dmsetup message logged 0 mark end
	py on $M 1 0 1 0 || fail "$1: turn it on again"
	umount $M
	gone
	dmsetup remove --retry logged
	losetup -d "${L[1]}"; losetup -d "${L[0]}"
	mapfile -t lines < <(py entries $W/log.img)
	[ "$(printf '%s\n' "${lines[@]}" | grep -c durable)" = 9 ] &&
	    [ ${#lines[@]} = 10 ] ||
	    { fail "$1: not nine durable writes"; printf '%s\n' "${lines[@]}"; }
	for e in "${lines[@]}"; do
		read -r last kind v durable _ <<< "$e"
		cp $W/good.img $W/cut.img
		py replay $W/log.img $W/cut.img "$last"
		read -ra vols <<< "$(headers $W/cut.img)"
		what="$1, cut behind write $last to $kind ${v:-} (${vols[*]})"
		[ "${vols[1]}${vols[2]}" = 000000 ] || [ "${vols[0]}" = 111 ] ||
		    fail "$what: volume 1 is not the first one"
		for v in "${vols[@]}"; do
			case $v in 000|100|110|111) ;; *) fail "$what: order" ;; esac
		done
		got=0
		[ "${vols[0]}" = 000 ] || got=1
		has=$((has + got)); n=$((n + 1))
		L[0]=$(losetup -f --show $W/cut.img)
		volumes "${L[0]}"
		old=$(sha256sum < $W/cut.img)
		if mnt ro; then
			py on $M $got || fail "$what: read-only"
			py on $M EROFS 0 1 0 || fail "$what: turned on read-only"
			[ "$(contents)" = "$want" ] || fail "$what: contents, read-only"
			umount $M
		else
			fail "$what: no read-only mount"
		fi
		[ "$old" = "$(sha256sum < $W/cut.img)" ] || fail "$what: written read-only"
		if mnt; then
			py on $M $got || fail "$what: after the mount"
			[ "$(contents)" = "$want" ] || fail "$what: contents"
			touch $M/big/new || fail "$what: a new file"
			py on $M 1 0 1 0 || fail "$what: turn it on after that"
			umount $M
		else
			fail "$what: no mount"
		fi
		gone; losetup -d "${L[0]}"
		vols=("$(headers $W/cut.img)")
		[ "${vols[0]}" = "111 111 111" ] || fail "$what: in the end ${vols[0]}"
		check "$what" $W/cut.img
	done
	echo "$n cuts, $has with the feature"
	[ $n = 10 ] && [ $has = 9 ] || fail "$1: number of cuts"
}

# One write fails, on each volume and in each place
errors() {	# KiB of a block
	local i at far place want vols e
	make_fs "$1" || return
	mnt || { fail "$1: no mount"; return; }
	want=$(contents)
	umount $M
	gone; losetup -d "${L[0]}"
	cp $W/disk.img $W/good.img
	for i in 1 2 3; do
		far=$(od -A n -t u8 -j $((START[i] * 1048576 + 131072 + 128)) -N 8 $W/good.img)
		for place in far near main; do
			case $place in far) at=$far ;; near) at=196608 ;; main) at=131072 ;; esac
			at=$((at / 512))
			cp $W/good.img $W/disk.img
			L[0]=$(losetup -f --show $W/disk.img)
			volumes "${L[0]}"
			mnt || { fail "$1: no mount"; return; }
			# 64 KiB without a disk. Not flakey: that fails the flush before
			# a write to any other place, too.
			{ echo "0 $at linear ${L[0]} $((START[i] * 2048))"
			  echo "$at 128 error"
			  e=$((at + 128))
			  [ $e -ge $((SIZE[i] * 2048)) ] ||
			      echo "$e $((SIZE[i] * 2048 - e)) linear ${L[0]} $((START[i] * 2048 + e))"
			} > /tmp/bad
			table $i "${L[0]}" > /tmp/good
			swap_table $i /tmp/bad
			py on $M EIO 0 1 0 || fail "$1: volume $i, $place: no error"
			[ $i = 1 ] && e=0 || e=1
			py on $M $e || fail "$1: volume $i, $place: after the error"
			read -ra vols <<< "$(headers $W/disk.img)"
			[ $e = 1 ] || [ "${vols[1]}${vols[2]}" = 000000 ] ||
			    fail "$1: volume $i, $place: ${vols[*]}"
			touch $M/big/new || fail "$1: volume $i, $place: a new file"
			swap_table $i /tmp/good
			if [ $place = near ]; then
				# The next mount does it, or finds that volume 1 was not changed
				umount $M
				vols=("$(headers $W/disk.img)")
				mnt || { fail "$1: volume $i, $place: no mount"; return; }
				py on $M 1 || fail "$1: volume $i, $place: after the mount"
			else
				py on $M 1 0 1 0 || fail "$1: volume $i, $place: again"
			fi
			rm $M/big/new
			vols=("$(headers $W/disk.img)")
			[ "${vols[0]}" = "111 111 111" ] ||
			    fail "$1: volume $i, $place: in the end ${vols[0]}"
			[ "$(contents)" = "$want" ] || fail "$1: volume $i, $place: contents"
			umount $M; gone; losetup -d "${L[0]}"
			check "$1: volume $i, $place" $W/disk.img
		done
	done
	echo "9 writes that fail"
}

# Folders that get large after it have an index, also while others work
busy() {	# KiB of a block
	local n
	make_fs "$1" || return
	mnt || { fail "$1: no mount"; return; }
	ls -l $M/big > /dev/null
	py busy $M || fail "$1: while others work"
	seq -f "$M/new/a file with a name that is not short, number %.0f" 6000 |
	    xargs -d '\n' touch || fail "$1: touch"
	n=$(ls $M/big | wc -l)
	sync -f $M
	down
	umount $M
	check "$1: after a crash" $W/disk.img
	mnt || { fail "$1: no mount after a crash"; return; }
	py on $M 1 || fail "$1: after a crash"
	[ "$(ls $M/big | wc -l)" = "$n" ] || fail "$1: not $n names after a crash"
	umount $M
	n=$(py index $W/disk.img $(($1 * 1024)))
	[ "$n" -gt 0 ] || fail "$1: the folder has no index"
	mnt || { fail "$1: no mount"; return; }
	seq -f "$M/big/a file with a name that is not short, number %.0f" 6000 |
	    xargs -d '\n' rm || fail "$1: rm"
	umount $M; gone; losetup -d "${L[0]}"
	check "$1: in the end" $W/disk.img
	echo "$n blocks of indexes"
}

page=$(getconf PAGESIZE)
modprobe dm-log-writes
for bs in ${V5_BLOCKS:-4 16 64}; do
	[ $((bs * 1024)) -gt "$page" ] && ! [ -d /sys/kernel/mm/transparent_hugepage ] && break
	echo "== blocks of $bs KiB"
	cuts "$bs"
	errors "$bs"
	busy "$bs"
done
images
echo "$bad failures"
[ $bad = 0 ]
