#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Many processes that change one volume of version 5 at the same time: files and
# names with a model for each process, a power cut in between, a full volume, and the
# limit of a user. After each part v5check looks at the volume, if that is in the
# guest tools. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-beside.sh
set -u
M=/mnt/test W=/mnt/v5 I=/mnt/v5/vol.img V=
SWITCH=/sys/module/advfs/parameters/txn_test
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=2g none $W || exit 1
cat > /tmp/many.py <<'P'
"""many.py run <mountpoint> <seed> <processes> <operations> <dir for states>
many.py check <mountpoint> <processes> <dir> [crash]
Each process changes files of its own, some of them in folders that all use. After a
crash those must be right that were synced and not changed again."""
import ctypes, errno, fcntl, os, pickle, random, struct, sys, time
libc = ctypes.CDLL(None, use_errno=True)

def content(seed, n):
    return random.Random(seed).randbytes(4096) * (n // 4096 + 1)

class One:
    def __init__(self, mnt, me, seed, out):
        self.mnt, self.me, self.out = mnt, me, out
        self.r = random.Random(seed * 1000 + me)
        self.files = {}     # path -> number of the file
        self.data = {}      # number -> bytearray
        self.synced = {}    # number -> (path, contents) since the last fsync
        self.next = 0
        self.log = open(f"{out}/{me}.log", "wb", buffering=0)
        os.mkdir(f"{mnt}/own{me}")
        for i in range(3):
            os.mkdir(f"{mnt}/own{me}/d{i}")
    def place(self):
        d = self.r.choice([f"own{self.me}", f"own{self.me}/d{self.r.randrange(3)}",
                           f"all{self.r.randrange(3)}"])
        self.next += 1
        return f"{d}/f{self.me}_{self.next}" + "x" * self.r.choice([0, 0, 3, 60])
    def touch(self, n):
        # What was synced of it need not be there any more
        if self.synced.pop(n, None):
            self.log.write(pickle.dumps(("gone", n)))
    def step(self):
        r, m = self.r, self.mnt
        what = r.random()
        if not self.files or what < 0.25:
            p = self.place()
            fd = os.open(f"{m}/{p}", os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            d = content(r.random(), 20000)[:r.choice([0, 100, 5000, 20000])]
            os.write(fd, d)
            os.close(fd)
            n = self.next
            self.files[p], self.data[n] = n, bytearray(d)
            return
        p = r.choice(list(self.files))
        n = self.files[p]
        d = self.data[n]
        if what < 0.45:
            off = r.randrange(len(d) + 10000)
            new = content(r.random(), 9000)[:r.randrange(1, 9000)]
            self.touch(n)
            fd = os.open(f"{m}/{p}", os.O_WRONLY)
            os.pwrite(fd, new, off)
            os.close(fd)
            if off > len(d):
                d.extend(bytes(off - len(d)))
            d[off:off + len(new)] = new
        elif what < 0.52:
            size = r.randrange(len(d) + 5000)
            self.touch(n)
            os.truncate(f"{m}/{p}", size)
            del d[size:]
            d.extend(bytes(size - len(d)))
        elif what < 0.64:
            q = self.place()
            self.touch(n)
            os.rename(f"{m}/{p}", f"{m}/{q}")
            self.files[q] = self.files.pop(p)
        elif what < 0.68:
            q = r.choice(list(self.files))
            k = self.files[q]
            self.touch(n)
            self.touch(k)
            os.rename(f"{m}/{p}", f"{m}/{q}")
            if n != k:
                self.files[q] = self.files.pop(p)
                self.drop(k)
        elif what < 0.72:
            q = self.place()
            os.link(f"{m}/{p}", f"{m}/{q}")
            self.files[q] = n
        elif what < 0.88:
            self.touch(n)
            os.unlink(f"{m}/{p}")
            del self.files[p]
            self.drop(n)
        elif what < 0.91:
            os.setxattr(f"{m}/{p}", "user.n", str(n).encode() * r.randrange(1, 200))
        elif what < 0.925:
            os.chmod(f"{m}/{p}", r.choice([0o600, 0o644, 0o755]))
            os.chown(f"{m}/{p}", r.randrange(5) * 1000, r.randrange(3) * 1000)
            os.utime(f"{m}/{p}", (r.randrange(1 << 32), r.randrange(1 << 32)))
        elif what < 0.94 and d:
            off = r.randrange(len(d))
            n4 = r.randrange(1, 12000)
            self.touch(n)
            fd = os.open(f"{m}/{p}", os.O_WRONLY)
            # A hole, and the size stays
            if libc.fallocate(fd, 3, ctypes.c_long(off), ctypes.c_long(n4)):
                raise OSError(ctypes.get_errno(), "punch")
            os.close(fd)
            end = min(len(d), off + n4)
            d[off:end] = bytes(end - off)
        elif what < 0.95:
            q = f"own{self.me}/new"
            os.mkdir(f"{m}/{q}")
            os.symlink("x" * r.randrange(1, 1500), f"{m}/{q}/link")
            os.unlink(f"{m}/{q}/link")
            os.rmdir(f"{m}/{q}")
        else:
            fd = os.open(f"{m}/{p}", os.O_RDWR)
            if os.pread(fd, len(d) + 1, 0) != d:
                raise Exception(f"{p}: other contents while it runs")
            os.fsync(fd)
            os.close(fd)
            self.synced[n] = True
            self.log.write(pickle.dumps(("there", n, p, bytes(d))))
    def drop(self, n):
        if n not in self.files.values():
            del self.data[n]

def run(mnt, seed, procs, ops, out):
    for i in range(3):
        os.mkdir(f"{mnt}/all{i}")
    pids = []
    for me in range(procs):
        pid = os.fork()
        if pid == 0:
            code = 1
            try:
                one = One(mnt, me, seed, out)
                for i in range(ops):
                    one.step()
                with open(f"{out}/{me}.end", "wb") as f:
                    pickle.dump({p: bytes(one.data[n]) for p, n in one.files.items()}, f)
                code = 0
            except OSError as e:
                # The end of a volume that was stopped
                code = 5 if e.errno in (errno.EIO, errno.EROFS) else 1
                if code == 1:
                    print(f"process {me}: {e}", flush=True)
            except BaseException as e:
                print(f"process {me}: {e!r}", flush=True)
            os._exit(code)
        pids.append(pid)
    codes = {os.waitstatus_to_exitcode(os.waitpid(p, 0)[1]) for p in pids}
    sys.exit(1 if 1 in codes else 5 if 5 in codes else 0)

def check(mnt, procs, out, crash):
    bad = have = 0
    for me in range(procs):
        want = {}
        if crash:
            there = {}
            with open(f"{out}/{me}.log", "rb") as f:
                while True:
                    try:
                        r = pickle.load(f)
                    except (EOFError, pickle.UnpicklingError):
                        break
                    if r[0] == "there":
                        there[r[1]] = r[2:]
                    else:
                        there.pop(r[1], None)
            want = dict(there.values())
        else:
            with open(f"{out}/{me}.end", "rb") as f:
                want = pickle.load(f)
        for p, d in want.items():
            have += 1
            try:
                with open(f"{mnt}/{p}", "rb") as f:
                    ok = f.read() == d
            except OSError as e:
                ok = False
            if not ok:
                bad += 1
                print(f"{p}: missing or other contents")
        if not crash:
            names = {f"all{i}/{x}" for i in range(3) for x in os.listdir(f"{mnt}/all{i}")
                     if x.startswith(f"f{me}_")}
            for d, dirs, files in os.walk(f"{mnt}/own{me}"):
                names |= {os.path.relpath(f"{d}/{x}", mnt) for x in files}
            if names != set(want):
                bad += 1
                print(f"process {me}: {len(names ^ set(want))} other names")
    print(f"{have} files checked")
    sys.exit(bad != 0)

if sys.argv[1] == "run":
    run(sys.argv[2], *map(int, sys.argv[3:6]), sys.argv[6])
check(sys.argv[2], int(sys.argv[3]), sys.argv[4], len(sys.argv) > 5)
P

bad=0
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
mnt() { mount -t advfs -o "experimental${1:+,$1}" "$V" $M 2>/tmp/err; }
check() {
	command -v v5check >/dev/null || return 0
	v5check $I > /tmp/check 2>&1 && { tail -n 1 /tmp/check; return 0; }
	fail "$*: v5check"; head -n 20 /tmp/check; return 1
}
# mkfs <KiB of a block> [MiB]: V is a device with a new filesystem
mkfs() {
	[ -z "$V" ] || losetup -d "$V"
	V=
	rm -f $I
	truncate -s "${2:-600}m" $I
	/opt/advfs/mkfs_advfs -x v5 -b "$1"k $I > /tmp/err 2>&1 || return 1
	V=$(losetup -f --show $I)
}
set_switch() { [ ! -w $SWITCH ] || echo "$1" > $SWITCH; }

many() {	# block size, seed, processes, switch
	rm -rf $W/out; mkdir $W/out
	mkfs "$1"
	mnt || { fail "many $*: no mount"; return; }
	set_switch "$4"
	python3 /tmp/many.py run $M "$2" "$3" "${V5_OPS:-1500}" $W/out ||
	    fail "many $*"
	echo 3 > /proc/sys/vm/drop_caches
	python3 /tmp/many.py check $M "$3" $W/out || fail "many $*: contents"
	umount $M
	check "many $*"
	mnt || { fail "many $*: no mount after it"; return; }
	python3 /tmp/many.py check $M "$3" $W/out || fail "many $*: later"
	rm -rf $M/own* $M/all*
	[ -z "$(ls $M)" ] || fail "many $*: not empty"
	umount $M
	check "many $*, deleted"
	set_switch 0
}

cut() {		# block size, seed, processes, switch
	local pid ret
	rm -rf $W/out; mkdir $W/out
	mkfs "$1"
	mnt || { fail "cut $*: no mount"; return; }
	set_switch "$4"
	python3 /tmp/many.py run $M "$2" "$3" 1000000 $W/out &
	pid=$!
	sleep $((2 + $2 % 5)).$2
	python3 -c "import fcntl, os
fcntl.ioctl(os.open('$M', 0), 0x8004587D, b'\2\0\0\0')"
	wait $pid
	ret=$?
	[ $ret = 5 ] || fail "cut $*: the processes ended with $ret"
	umount $M
	set_switch 0
	mnt || { fail "cut $*: no mount after it"; return; }
	python3 /tmp/many.py check $M "$3" $W/out crash || fail "cut $*: contents"
	umount $M
	check "cut $*"
}

# Files that only live for a moment. A transaction looks for a free cell, number and work
# entry, and with this switch others take and free these before it has them and after.
race() {	# block size, processes
	mkfs "$1"
	mnt || { fail "race $*: no mount"; return; }
	set_switch 4
	python3 - $M "$2" <<'P' || fail "race $*"
import os, sys
pids = []
for i in range(int(sys.argv[2])):
    pid = os.fork()
    if pid == 0:
        d = f"{sys.argv[1]}/{i}"
        os.mkdir(d)
        for n in range(150):
            for k in range(1 + n % 3):
                os.close(os.open(f"{d}/{k}", os.O_CREAT | os.O_EXCL | os.O_WRONLY))
            for k in range(1 + n % 3):
                os.unlink(f"{d}/{k}")
        os.rmdir(d)
        os._exit(0)
    pids.append(pid)
sys.exit(any([os.waitpid(p, 0)[1] for p in pids]))
P
	set_switch 0
	umount $M
	check "race $*"
	mnt || { fail "race $*: no mount after it"; return; }
	umount $M
}

# All write until there is no space, and delete all again. Nobody may hear that too
# early because others are writing.
full() {	# block size, processes
	local i free now left round
	mkfs "$1" $(($1 > 16 ? 400 : 100))
	mnt || { fail "full $*: no mount"; return; }
	mkdir $M/d
	free=$(stat -f -c %a $M)
	for round in 1 2 3; do
		for ((i = 0; i < $2; i++)); do
			( mkdir $M/d/$i; n=0
			while head -c $((RANDOM * 8 + 1)) /dev/zero > $M/d/$i/$n; do
				n=$((n + 1))
			done 2>/dev/null ) &
		done
		wait
		# The last one that fails needed at most 256 KiB
		left=$(($(stat -f -c %a $M) * $1))
		[ $left -lt 2048 ] || fail "full $*: $left KiB are left"
		rm -rf $M/d/*
		sync
	done
	umount $M
	check "full $*"
	mnt
	now=$(stat -f -c %a $M)
	# The files of numbers and cells stay as long as they are
	[ $((free - now)) -lt $((free / 10)) ] ||
	    fail "full $*: $free blocks were free, and now $now"
	umount $M
}

limit() {	# block size, processes
	local i use
	command -v setquota > /dev/null || return 0
	mkfs "$1"
	mnt usrquota || { fail "limit $*: no mount"; return; }
	{ quotacheck -uc $M && quotaon -u $M; } || fail "limit $*: quotaon"
	chmod 777 $M
	setquota -u 2000 0 40000 0 500 $M || { fail "limit $*: setquota"; umount $M; return; }
	for ((i = 0; i < $2; i++)); do
		setpriv --reuid 2000 --clear-groups python3 - $M/$i <<'P' &
import errno, os, sys
d = sys.argv[1]
os.mkdir(d)
for size in 70000, 1000:
    for i in range(1000):
        try:
            with open(f"{d}/{size}_{i}", "wb") as f:
                f.write(b"q" * size)
        except OSError as e:
            if e.errno != errno.EDQUOT:
                print(e)
            break
P
	done
	wait
	sync
	use=$(quota -u -v -w -p 2000 | awk '$1 ~ "^/dev" { gsub("\\*", ""); print $2, $6 }')
	echo "limit $*: $use"
	set -- "$@" $use
	{ [ "${3:-0}" -le 40000 ] && [ "${4:-0}" -le 500 ] &&
	    { [ "${3:-0}" -gt $((40000 - 2 * $1)) ] || [ "${4:-0}" = 500 ]; }; } ||
	    fail "limit $*: wrong use"
	umount $M
	check "limit $*"
}

for bs in ${V5_BLOCKS:-4 16 64}; do
	n=${V5_PROCS:-16}
	for seed in $(seq 1 "${V5_COUNT:-3}"); do
		many $bs "$seed" "$n" 0
		cut $bs "$seed" "$n" 0
	done
	many $bs 11 "$n" 2
	cut $bs 12 "$n" 2
	many $bs 13 "$n" 3
	race $bs "$n"
	full $bs "$n"
	limit $bs "$n"
	echo "blocks of $bs KiB: done"
done
[ -z "$V" ] || losetup -d "$V"
umount $W
echo "$bad failures"
[ $bad = 0 ]
