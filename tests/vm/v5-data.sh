#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Contents of files of version 5. After each step the volume is checked by
# v5check if that is in the guest tools. For scripts/qemu-xfstests.sh, which runs
# it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-data.sh
set -u
M=/mnt/test W=/mnt/v5 I=/mnt/v5/vol.img
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=3g none $W || exit 1
page=$(getconf PAGESIZE)
cat > /tmp/v5data.py <<'P'
"""v5data.py <mountpoint> <seed> <operations> <how> <state>
Random changes of the contents of files, and the same in a model. how: "end"
compares at the end, "flush" and "crash" stop the filesystem with and without
what is only in memory.
v5data.py check <mountpoint> <state>
After a crash each word of a file must be what it was at some time since the last
fsync. Words have the numbers of the file and of the operation, so data from a
block that belonged to somebody else is found."""
import ctypes, fcntl, mmap, os, pickle, random, struct, sys

libc = ctypes.CDLL(None, use_errno=True)
FILES, MAX = 12, 1 << 20

class File:
    def __init__(self, nr):
        self.nr = nr
        self.old = [b""]        # since the last fsync, the last one is now
    @property
    def data(self):
        return self.old[-1]

class Test:
    def __init__(self, mnt, seed):
        self.mnt, self.rnd = mnt, random.Random(seed)
        self.files = [File(i) for i in range(FILES)]
        self.op = 0
    def path(self, f):
        return os.path.join(self.mnt, f"f{f.nr}")
    def place(self, f):
        # Often near to what there is, or to a border of a block
        r = self.rnd
        x = r.choice([r.randrange(MAX), r.randrange(70000), len(f.data),
                      r.randrange(MAX) & ~65535, r.randrange(MAX) & ~4095])
        return min(MAX, max(0, x + r.choice([0, 0, r.randrange(-5000, 5000)])))
    def fill(self, pos, n, f):
        w = struct.pack("<Q", 0xAD5 << 52 | f.nr + 1 << 32 | self.op)
        return (w * (n // 8 + 2))[pos % 8:pos % 8 + n]
    def put(self, f, pos, data):
        d = f.data + bytes(max(0, pos - len(f.data)))
        f.old.append(d[:pos] + data + d[pos + len(data):])
    def cut(self, f, size):
        f.old.append(f.data[:size] + bytes(max(0, size - len(f.data))))
    def compare(self, f, pos, got, want):
        if got != want:
            i = next((i for i, (a, b) in enumerate(zip(got, want)) if a != b),
                     min(len(got), len(want)))
            sys.exit(f"file {f.nr}, operation {self.op}: byte {pos + i} of "
                     f"{len(f.data)} is {got[i:i + 16].hex()}, not "
                     f"{want[i:i + 16].hex()}")
    def step(self):
        r = self.rnd
        self.op += 1
        f = r.choice(self.files)
        what = r.choice(["write"] * 6 + ["append"] * 3 + ["read"] * 3 +
                        ["cut"] * 3 + ["map"] * 2 + ["part"] * 3 +
                        ["fsync", "fsync", "drop", "again", "sync", "vec"] +
                        ["direct"] * 4 + ["punch", "zero", "alloc", "alloc"])
        fd = os.open(self.path(f), os.O_RDWR | os.O_CREAT, 0o644)
        size, pos = len(f.data), self.place(f)
        n = r.choice([r.randrange(1, 200), r.randrange(1, 9000), 4096,
                      r.randrange(1, 300000)])
        if what in ("write", "append", "vec"):
            if what == "append":
                pos = size
            data = self.fill(pos, n, f)
            k = r.randrange(n + 1)
            got = os.pwritev(fd, [data[:k], data[k:]], pos) if what == "vec" \
                else os.pwrite(fd, data, pos)
            if got != n:
                sys.exit(f"wrote {got} of {n}")
            self.put(f, pos, data)
        elif what == "direct":
            # Whole blocks, sectors, and what goes over the end
            unit = r.choice([512, 4096, 65536])
            pos &= -unit
            n = max(unit, n & -unit)
            d = os.open(self.path(f), os.O_RDWR | os.O_DIRECT |
                        r.choice([0, 0, os.O_DSYNC]))
            with mmap.mmap(-1, n) as m:
                if r.random() < 0.3:
                    got = os.preadv(d, [m], pos)
                    self.compare(f, pos, m[:got], f.data[pos:pos + n])
                else:
                    m[:] = data = self.fill(pos, n, f)
                    if os.pwritev(d, [m], pos) != n:
                        sys.exit("a short direct write")
                    self.put(f, pos, data)
            os.close(d)
        elif what in ("punch", "zero", "alloc"):
            # As the flags of fallocate(): 1 keeps the size
            mode = {"punch": 3, "zero": r.choice([16, 17]),
                    "alloc": r.randrange(2)}[what]
            if libc.fallocate(fd, mode, ctypes.c_long(pos), ctypes.c_long(n)):
                sys.exit(f"{what}: {os.strerror(ctypes.get_errno())}")
            if what != "alloc":
                k = min(size, pos + n)
                if pos < k:
                    self.put(f, pos, bytes(k - pos))
            if not mode & 1 and pos + n > size:
                self.cut(f, pos + n)
        elif what == "read":
            self.compare(f, pos, os.pread(fd, n, pos), f.data[pos:pos + n])
        elif what == "cut":
            os.ftruncate(fd, pos)
            self.cut(f, pos)
        elif what == "map" and size:
            pos = r.randrange(size)
            n = min(n, size - pos)
            with mmap.mmap(fd, size) as m:
                self.compare(f, pos, m[pos:pos + n], f.data[pos:pos + n])
                data = self.fill(pos, n, f)
                m[pos:pos + n] = data
                end = -size % mmap.PAGESIZE
                if end and r.random() < 0.5:
                    # Behind the end, which nobody may see later
                    at = ctypes.c_char.from_buffer(m)
                    ctypes.memset(ctypes.addressof(at) + size, 0xee, end)
                    del at
            self.put(f, pos, data)
        elif what == "fsync":
            r.choice([os.fsync, os.fdatasync])(fd)
            del f.old[:-1]
        elif what == "sync":
            os.sync()
            for g in self.files:
                del g.old[:-1]
        elif what == "part":
            # Writeback of a part, and sometimes wait for it
            libc.sync_file_range(fd, ctypes.c_long(pos), ctypes.c_long(n),
                                 r.choice([2, 7]))
        elif what == "drop":
            open("/proc/sys/vm/drop_caches", "w").write("3")
        elif what == "again":
            # Other files get its blocks
            os.close(fd)
            os.unlink(self.path(f))
            fd = os.open(self.path(f), os.O_RDWR | os.O_CREAT | os.O_EXCL, 0o644)
            self.cut(f, 0)
        if os.fstat(fd).st_size != len(f.data):
            sys.exit(f"{what}: size {os.fstat(fd).st_size}, not {len(f.data)}")
        os.close(fd)
    def all(self):
        for f in self.files:
            if os.path.exists(self.path(f)):
                self.compare(f, 0, open(self.path(f), "rb").read(), f.data)
            elif f.data:
                sys.exit(f"file {f.nr} is missing")

def after_crash(f, got):
    sizes = [len(d) for d in f.old]
    if not min(sizes) <= len(got) <= max(sizes):
        return f"{len(got)} bytes, not {min(sizes)} to {max(sizes)}"
    def part(d, pos, n):
        return d[pos:pos + n].ljust(n, b"\0")
    for pos in range(0, len(got), 4096):
        g = got[pos:pos + 4096]
        if any(g == part(d, pos, len(g)) for d in reversed(f.old)):
            continue
        # Written while it was changed
        for i in range(0, len(g), 8):
            w = g[i:i + 8]
            if not any(w == part(d, pos + i, len(w)) for d in f.old):
                return (f"byte {pos + i} of {len(got)}: {w.hex()}, not one of "
                        f"{[part(d, pos + i, len(w)).hex() for d in f.old][-9:]}")
    return None

def main(mnt, seed, count, how, state):
    t = Test(mnt, int(seed))
    for i in range(int(count)):
        t.step()
        if i % 200 == 0:
            t.all()
    if how != "crash":
        t.all()
        for f in t.files:
            del f.old[:-1]
    pickle.dump(t.files, open(state, "wb"))
    if how != "end":
        fcntl.ioctl(os.open(mnt, os.O_RDONLY), 0x8004587D,
                    struct.pack("I", 1 if how == "flush" else 2))
    print(f"seed {seed}, {how}: {sum(len(f.data) for f in t.files) >> 10} KiB")

if sys.argv[1] == "check":
    same = 0
    files = pickle.load(open(sys.argv[3], "rb"))
    for f in files:
        p = os.path.join(sys.argv[2], f"f{f.nr}")
        got = open(p, "rb").read() if os.path.exists(p) else b""
        err = after_crash(f, got)
        if err:
            sys.exit(f"file {f.nr}: {err}")
        same += got == f.data
        # What was written behind the end before the crash must not come back
        fd = os.open(p, os.O_RDWR | os.O_CREAT, 0o644)
        far = len(got) + 200000
        if f.nr % 2:
            os.pwrite(fd, b"end", far)
        else:
            os.pwrite(fd, b"x", len(got))
            os.pwrite(fd, b"\0", len(got))
            os.ftruncate(fd, far)
        os.fsync(fd)
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
        if any(os.pread(fd, 200000, len(got))):
            sys.exit(f"file {f.nr}: old data behind the end")
        os.ftruncate(fd, len(got))
        os.close(fd)
    print(f"{same} of {len(files)} files have everything")
else:
    main(*sys.argv[1:])
P
bad=0 V=
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
mnt() { mount -t advfs -o "experimental,$1" "$V" $M 2>/tmp/err; }
check() {
	command -v v5check >/dev/null || return 0
	v5check $I > /tmp/check 2>&1 && { tail -n 1 /tmp/check; return 0; }
	fail "$*: v5check"; head -n 20 /tmp/check; return 1
}

# mkfs <KiB of a block> [MiB]: V is a device with a new filesystem. What the
# volume had before is not zero, so that everybody who sees it notices.
mkfs() {
	[ -z "$V" ] || losetup -d "$V"
	V=
	rm -f $I
	head -c $((${2:-300} << 20)) /dev/zero | tr '\0' '\307' > $I
	/opt/advfs/mkfs_advfs -F -x v5 -b "$1"k $I > /tmp/err 2>&1 || return 1
	V=$(losetup -f --show $I)
}

data() {	# block size, seed, operations, how
	mkfs $1
	mnt rw || { fail "$*: no mount"; return; }
	python3 /tmp/v5data.py $M "$2" "$3" "$4" /tmp/state || fail "$*: operations"
	umount $M || fail "$*: umount"
	[ "$4" = end ] && check "$*"
	mnt rw || { fail "$*: no mount after it"; return; }
	python3 /tmp/v5data.py check $M /tmp/state || fail "$*: other contents"
	umount $M
	check "$*, mounted again"
}

# Until the volume is full, with files in small pieces
full() {	# block size
	mkfs $1 $(($1 > 16 ? 300 : 100))
	mnt rw || { fail "full $1: no mount"; return; }
	python3 - $M $(($1 * 1024)) <<'P' || fail "full $1"
import errno, os, random, sys
mnt, bs = sys.argv[1], int(sys.argv[2])
rnd = random.Random(3)
def block(i, k):
    return b"%4d%12d" % (i, k) * (bs // 16)
for turn in range(3):
    have, i = {}, 0
    fds = [os.open(f"{mnt}/{turn}.{i}", os.O_RDWR | os.O_CREAT) for i in range(20)]
    while True:
        i, k = rnd.randrange(20), rnd.randrange(1 << 30)
        try:
            n = os.pwrite(fds[i], block(i, k), k * bs)
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
            break
        have[i, k] = n
        if len(have) % 5000 == 0:
            os.sync()
    for fd in fds:
        os.fsync(fd)
    open("/proc/sys/vm/drop_caches", "w").write("3")
    for (i, k), n in have.items():
        if os.pread(fds[i], bs, k * bs)[:n] != block(i, k)[:n]:
            sys.exit(f"file {i} block {k} is different")
    st = os.statvfs(mnt)
    print(f"{len(have)} blocks, {st.f_bavail} of {st.f_blocks} free")
    # Everything goes, by a truncate or with the file
    for i, fd in enumerate(fds):
        if i % 2:
            os.ftruncate(fd, 0)
        os.close(fd)
        os.unlink(f"{mnt}/{turn}.{i}")
P
	umount $M
	check "full $1"
}

# The programs of xfstests
# Data in every other block of what fallocate() got, on a volume where nothing
# else can be made any more. The maps need blocks for the pieces, from the
# reserve, and write() has already worked.
pieces() {	# block size
	mkfs $1 $(($1 > 16 ? 300 : 100))
	mnt rw || { fail "pieces $1: no mount"; return; }
	python3 - $M $(($1 * 1024)) <<'P' || fail "pieces $1"
import errno, os, sys
mnt, bs = sys.argv[1], int(sys.argv[2])
def until_full(f):
    n = 0
    try:
        while True:
            f(n)
            n += 1
    except OSError as e:
        if e.errno != errno.ENOSPC:
            raise
    return n
files = []
def big(n):
    fd = os.open(f"{mnt}/big{n}", os.O_RDWR | os.O_CREAT)
    files.append(fd)
    os.posix_fallocate(fd, 0, 300 * bs)
until_full(big)
# As many pieces as there can be, in the smallest files too
until_full(lambda n: os.posix_fallocate(files[0], (300 + n) * bs, bs))
until_full(lambda n: os.close(os.open(f"{mnt}/f{n}", os.O_CREAT | os.O_EXCL)))
st = os.statvfs(mnt)
print(f"{len(files)} files, {st.f_bfree} of {st.f_blocks} free")
want = []
for i, fd in enumerate(files):
    for k in range(0, os.fstat(fd).st_size // bs, 2):
        data = b"%7d%9d" % (i, k) * (bs // 16)
        assert os.pwrite(fd, data, k * bs) == bs
        want.append((fd, k, data))
for fd in files:
    os.fsync(fd)
st = os.statvfs(mnt)
print(f"{len(want)} blocks written, {st.f_bfree} of {st.f_blocks} free")
open("/proc/sys/vm/drop_caches", "w").write("3")
for fd, k, data in want:
    if os.pread(fd, bs, k * bs) != data:
        sys.exit(f"block {k} is different")
    if os.pread(fd, bs, (k + 1) * bs).strip(bytes(1)):
        sys.exit(f"block {k + 1} is not empty")
P
	umount $M
	check "pieces $1"
	mnt rw && rm -rf $M/* || fail "pieces $1: not deleted"
	umount $M
	check "pieces $1, deleted"
}

# Many small files at once: the blocks that their maps could need are more than there
# are, but none of them is needed
small() {	# block size
	mkfs $1 $(($1 > 16 ? 300 : 40))
	mnt rw || { fail "small $1: no mount"; return; }
	python3 - $M $(($1 * 1024)) <<'P' || fail "small $1"
import errno, os, sys
mnt, bs = sys.argv[1], int(sys.argv[2])
os.mkdir(f"{mnt}/d")
free, n = os.statvfs(mnt).f_bfree, 0
try:
    while True:
        with open(f"{mnt}/d/{n}", "w") as f:
            f.write(f"file {n}")
        n += 1
except OSError as e:
    if e.errno != errno.ENOSPC:
        raise
print(f"{n} small files in {free} blocks")
if n < free * 3 // 4:
    sys.exit("too few")
os.sync()
for i in range(n):
    if open(f"{mnt}/d/{i}").read() != f"file {i}":
        sys.exit(f"other contents: {i}")
P
	umount $M
	check "small $1"
}

# Files that grow together are in few pieces, and what they got for that goes away
ahead() {	# block size
	mkfs $1 $(($1 > 16 ? 1200 : 400))
	mnt rw || { fail "ahead $1: no mount"; return; }
	python3 - $M $(($1 * 1024)) <<'P' || fail "ahead $1"
import errno, fcntl, os, signal, struct, sys, time
mnt, bs = sys.argv[1], int(sys.argv[2])
mib = 1 << 20
def pieces(fd):
    a = bytearray(struct.pack("=QQLLLL", 0, 1 << 62, 1, 0, 0, 0))
    fcntl.ioctl(fd, 0xc020660b, a)
    return struct.unpack_from("=L", a, 20)[0]
def used(name):
    return os.stat(f"{mnt}/{name}").st_blocks * 512
def tight(name, what):
    size = os.stat(f"{mnt}/{name}").st_size
    if used(name) > ((size + bs - 1) // bs + 1) * bs:   # and a tree
        sys.exit(f"{what}: {name} has {used(name)} bytes for {size}")
def free():
    st = os.statvfs(mnt)
    return st.f_bfree
def new(name):
    return os.open(f"{mnt}/{name}", os.O_RDWR | os.O_CREAT, 0o666)

before = free()
fds = [new(f"g{i}") for i in range(4)]
block = bytes(range(256)) * (bs // 256)
for n in range(16 * mib // bs):
    for i, fd in enumerate(fds):
        os.write(fd, block)
more = [used(f"g{i}") for i in range(4)]
for fd in fds:
    os.fsync(fd)
    n = pieces(fd)
    if n > 40:
        sys.exit(f"{n} pieces for 16 MiB")
    print(f"{n} pieces", end=", ")
print(f"most ahead: {(max(more) - 16 * mib) // 1024} KiB")
if max(more) == 16 * mib:
    sys.exit("nothing was ahead")
for i, fd in enumerate(fds):
    os.close(fd)
    tight(f"g{i}", "closed")

# More than the end of the blocks ahead, less than that, holes, and a truncate
fd = new("mix")
for n in range(min(300, 6 * mib // bs)):
    os.write(fd, block * (n % 5 + 1))
os.pwrite(fd, block, 40 * mib)
os.ftruncate(fd, 41 * mib)
os.lseek(fd, 0, 2)
for n in range(100):
    os.write(fd, block)
os.ftruncate(fd, 30 * mib + 5)
if os.pread(fd, bs, 0) != block or os.pread(fd, bs, 20 * mib).strip(bytes(1)):
    sys.exit("other contents")
os.close(fd)
tight("mix", "truncated")

# What somebody has asked for stays
fd = new("asked")
os.write(fd, block * (mib // bs))
libc = __import__("ctypes").CDLL(None, use_errno=True)
c = __import__("ctypes").c_long
if libc.fallocate(fd, 1, c(0), c(8 * mib)):
    sys.exit("no fallocate")
os.write(fd, block)
os.close(fd)
if used("asked") // bs - 8 * mib // bs not in (0, 1):
    sys.exit(f"8 MiB were allocated, there are {used('asked')} bytes")

# A process that is killed
kid = os.fork()
if not kid:
    fd = new("killed")
    while True:
        os.write(fd, block)
time.sleep(0.5)
os.kill(kid, signal.SIGKILL)
os.waitpid(kid, 0)
tight("killed", "killed")

# Files that are opened for each piece keep it, until the memory is needed
for n in range(200):
    fd = os.open(f"{mnt}/log", os.O_WRONLY | os.O_CREAT | os.O_APPEND)
    os.write(fd, block)
    os.close(fd)

# Open files with blocks ahead, and then all of the space is needed
for n in ("killed", "g0", "g1", "g2", "g3", "mix", "asked"):
    os.unlink(f"{mnt}/{n}")
fds = [new(f"o{i}") for i in range(8)]
for n in range(4 * mib // bs):
    for fd in fds:
        os.write(fd, block)
fd, size = new("rest"), 0
try:
    while True:
        size += os.write(fd, block * 16)
except OSError as e:
    if e.errno != errno.ENOSPC:
        raise
for f in fds:
    os.fsync(f)
os.fsync(fd)
for i in range(8):
    tight(f"o{i}", "no space")
print(f"{size // mib} MiB more, {free()} blocks free")
for fd in fds + [fd]:
    os.close(fd)
os.sync()
for i in range(8):
    os.unlink(f"{mnt}/o{i}")
os.unlink(f"{mnt}/rest")
os.unlink(f"{mnt}/log")
if before - free() > 64:
    sys.exit(f"{before - free()} blocks are missing")
P
	umount $M
	check "ahead $1"
}

stress() {	# block size, seed
	local d=/xfstests/ltp ops i
	[ -x $d/fsx ] && [ -x $d/fsstress ] || return 0
	mkfs $1 600
	mnt rw || { fail "stress $*: no mount"; return; }
	# The first two with direct I/O, in sectors and in pages
	for i in 1 2 3 4; do
		case $i in
		1) set -- "$1" "$2" -Z -r 512 -w 512 -t 512;;
		2) set -- "$1" "$2" -Z -r 4096 -w 4096 -t 4096;;
		*) set -- "$1" "$2";;
		esac
		$d/fsx "${@:3}" -q -N 20000 -S $(($2 * 10 + i)) -l 600000 -o 70000 \
		    $M/fsx$i > /tmp/fsx$i 2>&1 &
	done
	ops="-f creat=4 -f mkdir=1 -f link=1 -f rename=3 -f unlink=4 -f write=20
	    -f writev=5 -f truncate=8 -f read=5 -f mread=5 -f mwrite=10
	    -f dwrite=8 -f dread=4 -f awrite=6 -f aread=3 -f uring_write=4
	    -f fallocate=2 -f punch=3 -f zero=2 -f fsync=2 -f fdatasync=2 -f sync=1 -f stat=1 -f fiemap=2"
	mkdir $M/s
	$d/fsstress -d $M/s -p 6 -n 100000 -s "$2" -z $ops > /dev/null 2>&1 &
	i=$!
	for _ in 1 2 3 4 5 6 7 8 9 10; do
		sleep 1.5
		echo 3 > /proc/sys/vm/drop_caches
	done
	kill $i 2>/dev/null
	wait $i 2>/dev/null
	while pgrep -x fsstress > /dev/null; do sleep 0.2; done
	wait
	for i in 1 2 3 4; do
		grep -q 'All .*operations completed A-OK' /tmp/fsx$i || {
			fail "stress $*: fsx $i"
			grep -m 1 -A 12 -E 'BAD|rror|mapped|doread|dowrite' /tmp/fsx$i
		}
	done
	(cd $M && find . -type f -print0 | xargs -0 sha256sum) > /tmp/sums
	if [ $(($2 % 2)) = 1 ]; then
		sync -f $M
		python3 -c "import fcntl, os
fcntl.ioctl(os.open('$M', 0), 0x8004587D, b'\2\0\0\0')"
	fi
	umount $M || fail "stress $*: umount"
	mnt rw || { fail "stress $*: no mount after it"; return; }
	(cd $M && sha256sum --quiet -c /tmp/sums) || fail "stress $*: contents"
	umount $M
	check "stress $*: $(wc -l < /tmp/sums) files"
}

for bs in ${V5_BLOCKS:-4 16 64}; do
	if ! mkfs $bs; then
		cat /tmp/err; echo "mkfs does not know version 5"; exit 77
	fi
	dmesg -C
	if ! mnt rw; then
		if [ $((bs * 1024)) -gt "$page" ] &&
		    dmesg | grep -q 'can only use up to'; then
			echo "blocks of $bs KiB: not with this kernel"
		else
			fail "$bs: no mount: $(cat /tmp/err)"
		fi
		continue
	fi
	umount $M
	full $bs
	pieces $bs
	small $bs
	ahead $bs
	for seed in $(seq "${V5_SEED:-1}" $((${V5_SEED:-1} + ${V5_COUNT:-3} - 1))); do
		for how in end flush crash; do
			data $bs $seed ${V5_OPS:-1500} $how
		done
		stress $bs $seed
	done
	echo "blocks of $bs KiB: done"
done
[ -z "$V" ] || losetup -d "$V"
umount $W
[ $bad = 0 ]
