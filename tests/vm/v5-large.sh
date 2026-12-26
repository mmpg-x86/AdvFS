#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Version 5: volumes, files, folders and logs of a size that other tests do not have.
# For scripts/qemu-xfstests.sh, which runs it in a VM with sparse disks of this size:
#   scripts/qemu-xfstests.sh -s 1P <bzImage> <advfs.ko> tests/vm/v5-large.sh
# V5_LARGE has the parts: volume, folder, log.
set -u
M=/mnt/test D=/dev/vda
umount $M 2>/dev/null
mkdir -p $M
cat > /tmp/v5large.py <<'P'
"""v5large.py <command> <mountpoint> ..."""
import errno, fcntl, os, random, struct, sys, threading, time

CMD, M = sys.argv[1:3]
GOINGDOWN = 0x8004587d

def going_down():
    fd = os.open(M, os.O_RDONLY)
    fcntl.ioctl(fd, GOINGDOWN, struct.pack("I", 2))
    os.close(fd)

def pattern(name, at, n):
    return (("%s %d;" % (name, at)).encode() * (n // 4 + 1))[:n]

def spots(size):
    """Where a file of this size is written: the ends, and places between"""
    rnd = random.Random(size)
    return sorted({0, size - 65536} |
                  {rnd.randrange(size // 65536) * 65536 for _ in range(200)})

if CMD == "fill":
    # Files that have nearly all blocks of the volume
    left = os.statvfs(M).f_bavail * os.statvfs(M).f_bsize
    big = min(8 << 50, left * 45 // 100) & ~65535
    begin = time.time()
    for name in "a", "b":
        fd = os.open(f"{M}/{name}", os.O_RDWR | os.O_CREAT)
        at = 0
        while at < big:
            n = min(big - at, 16 << 40)
            os.posix_fallocate(fd, at, n)
            at += n
        os.fsync(fd)
        for at in spots(big):
            os.pwrite(fd, pattern(name, at, 65536), at)
        os.fsync(fd)
        os.close(fd)
    print(f"  two files of {big >> 40} TiB: {time.time() - begin:.1f} s")
elif CMD == "read":
    for name in "a", "b":
        fd = os.open(f"{M}/{name}", os.O_RDONLY)
        size = os.fstat(fd).st_size
        for at in spots(size):
            if os.pread(fd, 65536, at) != pattern(name, at, 65536):
                sys.exit(f"{name}: wrong data at {at}")
        # Unwritten blocks close to the others
        if any(os.pread(fd, 4096, size // 2 + 12345)) and \
           (size // 2 + 12345) // 65536 * 65536 not in spots(size):
            sys.exit(f"{name}: something in unwritten blocks")
        os.close(fd)
elif CMD == "holes":
    # A map with many pieces all over the file
    fd = os.open(f"{M}/a", os.O_RDWR)
    size = os.fstat(fd).st_size
    begin = time.time()
    for i in range(20000):
        fallocate = i * (size // 20000) // 65536 * 65536 + 65536
        if fallocate not in spots(size):
            import ctypes
            libc = ctypes.CDLL(None, use_errno=True)
            if libc.fallocate(fd, 3, ctypes.c_long(fallocate),
                              ctypes.c_long(65536)):
                sys.exit(f"punch: {os.strerror(ctypes.get_errno())}")
    print(f"  20000 holes: {time.time() - begin:.1f} s")
elif CMD == "gone":
    begin = time.time()
    os.truncate(f"{M}/a", 65536)
    os.unlink(f"{M}/b")
    fd = os.open(M, os.O_RDONLY)
    os.fsync(fd)
    print(f"  truncate and delete: {time.time() - begin:.1f} s")
elif CMD == "names":
    # In one folder, in an order that has nothing to do with the hash
    n, procs = int(sys.argv[3]), 8
    begin = time.time()
    os.makedirs(f"{M}/d", exist_ok=True)
    kids = []
    for p in range(procs):
        kid = os.fork()
        if not kid:
            for i in range(p, n, procs):
                os.close(os.open(f"{M}/d/name-{i}", os.O_CREAT | os.O_EXCL))
            os._exit(0)
        kids.append(kid)
    if any(os.waitpid(k, 0)[1] for k in kids):
        sys.exit("no room for names")
    print(f"  {n} names: {n / (time.time() - begin):.0f} per s")
elif CMD == "find":
    # Those of step 3 are gone if step is 3
    n, step = int(sys.argv[3]), int(sys.argv[4])
    rnd = random.Random(1)
    begin = time.time()
    for _ in range(100000):
        i = rnd.randrange(n)
        gone = step and i % step == 0
        try:
            os.stat(f"{M}/d/name-{i}")
        except FileNotFoundError:
            if not gone:
                sys.exit(f"name-{i} is missing")
        else:
            if gone:
                sys.exit(f"name-{i} is still there")
    print(f"  100000 look-ups: {time.time() - begin:.1f} s")
    begin = time.time()
    seen = sum(1 for _ in os.scandir(f"{M}/d"))
    want = n - (n + step - 1) // step if step else n
    if seen != want:
        sys.exit(f"{seen} names, not {want}")
    print(f"  all names: {time.time() - begin:.1f} s")
elif CMD == "remove":
    n, step = int(sys.argv[3]), int(sys.argv[4])
    begin = time.time()
    for i in range(0, n, step):
        os.unlink(f"{M}/d/name-{i}")
    print(f"  {n // step} deleted: {n // step / (time.time() - begin):.0f} per s")
elif CMD == "empty":
    begin = time.time()
    n = 0
    for e in list(os.scandir(f"{M}/d")):
        os.unlink(e.path)
        n += 1
    os.rmdir(f"{M}/d")
    print(f"  {n} deleted: {n / (time.time() - begin):.0f} per s")
elif CMD == "load":
    # Values are metadata, so all of them go through the log. What was synced is
    # in the list outside of the file system.
    seed, least, done = int(sys.argv[3]), int(sys.argv[4]) << 20, sys.argv[5]
    total, lock, stop = [0], threading.Lock(), threading.Event()
    log = open(done, "w")
    def work(t):
        rnd, i = random.Random(seed * 100 + t), 0
        try:
            while not stop.is_set():
                path = f"{M}/f{t}-{i % 40}"
                size = rnd.choice((300, 5000, 30000, 60000))
                key = f"{seed}-{t}-{i}"
                fd = os.open(path, os.O_CREAT | os.O_RDWR)
                os.setxattr(fd, "user.v", pattern(key, 0, size))
                os.pwrite(fd, pattern(key, 1, 3000), 0)
                synced = rnd.random() < .1
                if synced:
                    os.fsync(fd)
                os.close(fd)
                with lock:
                    total[0] += size
                    log.write(f"{t} {i % 40} {key} {size} {int(synced)}\n")
                i += 1
                if rnd.random() < .05:
                    os.close(os.open(f"{M}/t{t}", os.O_CREAT))
                    os.rename(f"{M}/t{t}", f"{M}/u{t}")
        except OSError as e:
            if e.errno not in (errno.EIO, errno.EROFS) or not stop.is_set():
                print("  error:", e, flush=True)
                os._exit(1)
    kids = [threading.Thread(target=work, args=(t,)) for t in range(8)]
    for k in kids:
        k.start()
    while total[0] < least:
        time.sleep(.01)
    time.sleep(random.Random(seed).random() * .3)
    stop.set()
    going_down()
    for k in kids:
        k.join()
    log.close()
    print(f"  {total[0] >> 20} MiB of values", flush=True)
elif CMD == "after":
    # A file has the last synced value or a later one
    last, later = {}, {}
    for line in open(sys.argv[3]):
        t, i, key, size, synced = line.split()
        if synced == "1":
            last[t, i] = key
            later[t, i] = {}
        later.setdefault((t, i), {})[key] = int(size)
    for (t, i), keys in later.items():
        path = f"{M}/f{t}-{i}"
        try:
            v = os.getxattr(path, "user.v")
        except OSError as e:
            if (t, i) in last:
                sys.exit(f"{path}: {e}")
            continue
        key = v.split(b" ")[0].decode()
        num = [int(k.split("-")[2]) for k in keys]
        if v != pattern(key, 0, len(v)):
            sys.exit(f"{path}: a mixed value")
        if (t, i) in last and int(key.split("-")[2]) < min(num):
            sys.exit(f"{path}: older than what was synced")
P
bad=0
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
py() { local c=$1; shift; python3 /tmp/v5large.py "$c" $M "$@"; }
check() {
	command -v v5check >/dev/null || return 0
	v5check $D > /tmp/check 2>&1 && { tail -n 1 /tmp/check; return 0; }
	fail "$*: v5check"; head -n 20 /tmp/check; return 1
}
mkfs() {	# options
	blkdiscard -f $D 2>/dev/null
	/opt/advfs/mkfs_advfs -F -x v5 "$@" $D > /tmp/err 2>&1 ||
	    { fail "mkfs $*: $(cat /tmp/err)"; return 1; }
}
mem() { sync; echo 3 > /proc/sys/vm/drop_caches; awk '/MemAvailable/ { print $2 }' /proc/meminfo; }
mnt() { mount -t advfs -o experimental $D $M || { fail "no mount: $*"; return 1; }; }
timed() {	# what, command
	local a b
	a=$(date +%s%N); "${@:2}" || return 1; b=$(date +%s%N)
	echo "  $1: $(((b - a) / 1000000)) ms"
}

volume() {	# KiB of a block, size
	local before
	echo "== volume of $2, blocks of $1 KiB"
	timed mkfs mkfs -b "$1"k -s "$2" || return
	before=$(mem)
	timed "first mount" mnt "volume $*" || return
	echo "  memory: $(((before - $(mem)) / 1024)) MiB"
	df -h $M | tail -n 1
	py fill || fail "volume $*: fill"
	timed umount umount $M
	timed mount mnt "volume $*" || return
	py read || fail "volume $*: read"
	py holes || fail "volume $*: holes"
	py read || fail "volume $*: read after the holes"
	umount $M; check "volume $*"
	timed mount mnt "volume $*" || return
	py read || fail "volume $*: last read"
	py gone || fail "volume $*: delete"
	timed umount umount $M
	check "volume $*, empty"
}

folder() {	# KiB of a block, names
	echo "== folder with $2 names, blocks of $1 KiB"
	mkfs -b "$1"k -s 200g && mnt "folder $*" || return
	py names "$2" || fail "folder $*: names"
	umount $M; mnt "folder $*" || return
	py find "$2" 0 || fail "folder $*: find"
	py remove "$2" 3 || fail "folder $*: remove"
	umount $M; check "folder $*"; mnt "folder $*" || return
	py find "$2" 3 || fail "folder $*: find the rest"
	py empty || fail "folder $*: empty"
	umount $M; check "folder $*, empty"
}

log() {	# KiB of a block, size of the log, MiB of values, rounds
	local i
	echo "== log of $2, blocks of $1 KiB"
	mkfs -b "$1"k -s 100g -l "$2" && mnt "log $*" || return
	for ((i = 1; i <= $4; i++)); do
		py load $i "$3" /tmp/done || { fail "log $*: load $i"; break; }
		umount $M
		timed "mount after the end of power" mnt "log $*, $i" || return
		py after /tmp/done || { fail "log $*: after $i"; break; }
		umount $M
		check "log $*, $i" || return
		mnt "log $*, $i" || return
	done
	umount $M
}

page=$(getconf PAGESIZE)
[ "$(blockdev --getsize64 $D)" -ge $((1 << 50)) ] ||
    { echo "the disks need 1 PiB, see above"; exit 77; }
for part in ${V5_LARGE:-volume folder log}; do
	case $part in
	volume)	volume 4 64t
		volume 16 1024t
		volume 64 1024t ;;
	folder)	folder 4 4000000
		folder 64 2000000 ;;
	log)	log 4 2m 100 12
		log 64 32m 1000 6
		log 4 1g 3000 2 ;;
	esac
done
[ $bad = 0 ]
