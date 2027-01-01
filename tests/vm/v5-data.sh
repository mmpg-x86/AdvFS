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
import ctypes, errno, fcntl, mmap, os, pickle, random, struct, sys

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
                        ["direct"] * 4 + ["punch", "zero", "alloc", "alloc"] +
                        ["collapse", "insert"])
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
        elif what in ("collapse", "insert"):
            bs = os.fstatvfs(fd).f_bsize
            pos, n = pos // bs * bs, (n // bs + 1) * bs
            took = what == "collapse" and pos + n < size or \
                what == "insert" and pos < size
            ret = libc.fallocate(fd, 8 if what == "collapse" else 32,
                                 ctypes.c_long(pos), ctypes.c_long(n))
            if ret != (0 if took else -1) or \
                    ret and ctypes.get_errno() != errno.EINVAL:
                sys.exit(f"{what} {n} at {pos} of {size}: {ret}, "
                         f"{os.strerror(ctypes.get_errno())}")
            # A crash can be between two of these steps
            if took and what == "collapse":
                self.put(f, pos, bytes(n))
                f.old.append(f.data[:pos] + f.data[pos + n:] + bytes(n))
                self.cut(f, size - n)
            elif took:
                self.cut(f, size + n)
                f.old.append(f.data[:pos] + bytes(n) + f.data[pos:size])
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

# A tree with a record for each second block. When the last block is gone, the tree
# must be gone too.
holes() {	# block size
	mkfs $1 $(($1 > 16 ? 600 : 100))
	mnt rw || { fail "holes $1: no mount"; return; }
	python3 - $M $(($1 * 1024)) <<'P' || fail "holes $1"
import ctypes, os, random, sys
mnt, bs = sys.argv[1], int(sys.argv[2])
libc = ctypes.CDLL(None, use_errno=True)
def punch(fd, blk, n):
    if libc.fallocate(fd, 3, ctypes.c_long(blk * bs), ctypes.c_long(n * bs)):
        sys.exit(f"punch: {os.strerror(ctypes.get_errno())}")
def used(fd):
    return os.fstat(fd).st_blocks * 512 // bs
rnd = random.Random(1)
N = 8000 if bs < 65536 else 3000
for how in "single", "backwards", "all", "but one":
    fd = os.open(f"{mnt}/{how}", os.O_RDWR | os.O_CREAT)
    for k in range(0, N, 2):
        os.posix_fallocate(fd, k * bs, bs)
    os.ftruncate(fd, N * bs)
    trees = used(fd) - N // 2
    if trees < 1:
        sys.exit("there is no tree")
    if how == "all":
        punch(fd, 0, N)
    elif how == "but one":
        punch(fd, 4, N - 4)
        punch(fd, 0, 2)
    else:
        l = list(range(0, N, 2))
        rnd.shuffle(l) if how == "single" else l.reverse()
        for k in l:
            punch(fd, k, 1)
    n = used(fd) - (how == "but one")
    print(f"{how}: {trees} blocks of the tree, then {n}")
    if n > (3 if how == "but one" else 0):
        sys.exit(f"{how}: {n} blocks of the tree are left")
    if os.fstat(fd).st_size != N * bs:
        sys.exit(f"{how}: the size has changed")
    os.pwrite(fd, b"x" * bs, (N - 1) * bs)
    os.fsync(fd)
P
	umount $M
	check "holes $1"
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

# Ranges are put into a file with many pieces and taken out, without room for the blocks
# that its map can need for that
shift_full() {	# block size
	mkfs $1 $(($1 > 4 ? 300 : 100))
	mnt rw || { fail "shift_full $1: no mount"; return; }
	python3 - $M $(($1 * 1024)) <<'P' || fail "shift_full $1"
import ctypes, errno, os, sys
mnt, bs = sys.argv[1], int(sys.argv[2])
libc = ctypes.CDLL(None, use_errno=True)
N = 1500 if bs > 16384 else 6000
def shift(mode):
    # At the start, so that everything moves
    if libc.fallocate(fd, mode, ctypes.c_long(bs), ctypes.c_long(bs)) == 0:
        return True
    if ctypes.get_errno() != errno.ENOSPC:
        sys.exit(os.strerror(ctypes.get_errno()))
def block(k):
    return b"%16d" % k * (bs // 16)
def check(more):
    for k in range(N):
        at = 2 * k + (more if k else 0)
        if os.pread(fd, bs, at * bs) != block(k):
            sys.exit(f"block {k} is different, {more} more")
fd = os.open(f"{mnt}/f", os.O_RDWR | os.O_CREAT)
for k in range(N):
    os.pwrite(fd, block(k), 2 * k * bs)
os.fsync(fd)
big = os.open(f"{mnt}/big", os.O_RDWR | os.O_CREAT)
size, step = 0, 1 << 20
while step >= bs:
    try:
        os.posix_fallocate(big, size, step)
        size += step
    except OSError as e:
        if e.errno != errno.ENOSPC:
            raise
        step //= 2
end = os.fstat(fd).st_size
large = bs <= 16384		# else the pieces are all in the cell or one leaf
if (shift(32) or shift(8)) and large:
    sys.exit("moved without room")
if large and os.fstat(fd).st_size != end:
    sys.exit("another size after ENOSPC")
if large:
    check(0)
    os.ftruncate(big, size - 1200 * bs)
    n = 0
    while n < 2000 and shift(32):
        n += 1
    st = os.statvfs(mnt)
    print(f"{n} blocks put in, {st.f_bavail} of {st.f_blocks} free")
    if not n:
        sys.exit("nothing was put in")
    if n < 2000 and st.f_bavail < 10:
        sys.exit("it took all that was free")
    check(n)
    os.ftruncate(big, 0)
    for i in range(n):
        if not shift(8):
            sys.exit(f"not taken out: {i}")
    check(0)
P
	umount $M
	check "shift_full $1"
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
    for n in range(100 * mib // bs):        # a fast machine would fill the volume
        os.write(fd, block)
    signal.pause()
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

# Pieces of files are put together: with holes, unwritten blocks, while others use the
# file, on a full volume, and with a crash in the middle
together() {	# block size
	mkfs $1 $(($1 > 16 ? 600 : 200))
	mnt rw || { fail "together $1: no mount"; return; }
	cat > /tmp/together.py <<'P'
import ctypes, errno, fcntl, hashlib, mmap, os, random, signal, struct, sys, time
mnt, bs, how = sys.argv[1], int(sys.argv[2]), sys.argv[3]
libc, c = ctypes.CDLL(None, use_errno=True), ctypes.c_long
def extents(name):
    fd = os.open(f"{mnt}/{name}", os.O_RDONLY)
    a = bytearray(struct.pack("=QQLLLL", 0, 1 << 62, 1, 0, 4000, 0)) + bytes(56 * 4000)
    fcntl.ioctl(fd, 0xc020660b, a)
    os.close(fd)
    out = []
    for i in range(struct.unpack_from("=L", a, 20)[0]):
        log, phys, n, _, _, fl = struct.unpack_from("=QQQQQL", a, 32 + 56 * i)
        out.append((log, phys, n, bool(fl & 0x800)))
    return out
def pieces(name):
    n, end = 0, None
    for log, phys, size, _ in extents(name):
        n += end != (log, phys)
        end = (log + size, phys + size)
    return n
def state(name):
    """which bytes are data, unwritten and holes"""
    out = []
    for log, _, n, un in extents(name):
        if out and out[-1][0] + out[-1][1] == log and out[-1][2] == un:
            out[-1][1] += n
        else:
            out.append([log, n, un])
    return out
def defrag(name):
    fd = os.open(f"{mnt}/{name}", os.O_RDONLY)
    try:
        r = fcntl.ioctl(fd, 0xc0204104, struct.pack("4Q", 0, (1 << 64) - 1, 0, 0))
    finally:
        os.close(fd)
    return struct.unpack("4Q", r)[2]
def digest(name):
    return hashlib.sha256(open(f"{mnt}/{name}", "rb").read()).hexdigest()
def scatter(name, blocks, seed):
    rnd, at = random.Random(seed), list(range(blocks))
    rnd.shuffle(at)
    fd = os.open(f"{mnt}/{name}", os.O_RDWR | os.O_CREAT)
    for n, b in enumerate(at):
        if b % 97 == 5:
            continue                            # a hole
        if b % 31 == 7:
            os.posix_fallocate(fd, b * bs, bs)  # unwritten, or a hole that is none
        else:
            os.pwrite(fd, rnd.randbytes(bs), b * bs)
        if n % 50 == 0:
            os.fsync(fd)
    os.pwrite(fd, b"end", blocks * bs)
    os.fsync(fd)
    os.close(fd)

if how == "check":                              # after a crash
    want = open("/tmp/together.sum").read()
    if digest("c") != want:
        sys.exit("other contents after a crash")
    defrag("c")
    os.sync()
    if digest("c") != want:
        sys.exit("other contents after a crash and another time")
    st = os.stat(f"{mnt}/c")
    n = sum(x[2] for x in extents("c"))
    if st.st_blocks * 512 > n + 16 * bs:
        sys.exit(f"{st.st_blocks * 512} bytes are used for {n}")
    sys.exit()
if how == "crash":
    scatter("c", 1500, 3)
    os.sync()
    open("/tmp/together.sum", "w").write(digest("c"))
    if not os.fork():
        try:
            defrag("c")
        except OSError:
            pass
        os._exit(0)
    time.sleep(float(sys.argv[4]))
    fd = os.open(mnt, os.O_RDONLY)
    fcntl.ioctl(fd, 0x8004587d, struct.pack("I", int(sys.argv[5])))
    os.wait()
    sys.exit()

scatter("a", 1500, 1)
before, st, what, n = digest("a"), os.stat(f"{mnt}/a"), state("a"), pieces("a")
moved = defrag("a")
os.sync()
now = os.stat(f"{mnt}/a")
print(f"{n} pieces, {pieces('a')} after {moved // 1024} KiB")
if digest("a") != before or state("a") != what:
    sys.exit("other contents")
if (st.st_mtime_ns, st.st_ctime_ns, st.st_size) != (now.st_mtime_ns, now.st_ctime_ns, now.st_size):
    sys.exit("other times or size")
holes = sum(1 for i, x in enumerate(what) if i and what[i - 1][0] + what[i - 1][1] != x[0]) + 1
if n < 100 or pieces("a") > holes + 1:
    sys.exit(f"not together, there are {holes} parts")
if now.st_blocks > st.st_blocks + 8 * bs // 512:
    sys.exit(f"{now.st_blocks} sectors, before {st.st_blocks}")
if defrag("a"):
    sys.exit("again some work")
open("/proc/sys/vm/drop_caches", "w").write("3")
if digest("a") != before:
    sys.exit("other contents on the disk")

# Others write, read and map it
size, end = 600 * bs, time.time() + 8
fd = os.open(f"{mnt}/u", os.O_RDWR | os.O_CREAT)
kids = []
for k in range(4):                              # each has its own blocks
    kids.append(os.fork())
    if kids[-1]:
        continue
    rnd, want = random.Random(k), {}
    fd = os.open(f"{mnt}/u", os.O_RDWR | (os.O_DIRECT if k == 1 else 0))
    buf = mmap.mmap(-1, bs)
    m = mmap.mmap(fd, 0) if k == 2 and os.ftruncate(fd, size) is None else None
    while time.time() < end:
        b = rnd.randrange(150) * 4 + k
        if b in want and rnd.random() < 0.5:
            if k == 1:
                os.preadv(fd, [buf], b * bs)
                got = buf[:]
            else:
                got = m[b * bs:(b + 1) * bs] if m else os.pread(fd, bs, b * bs)
            if got != want[b]:
                print(f"process {k}, block {b} is different")
                os._exit(1)
        elif k != 2 and rnd.random() < 0.2:
            if libc.fallocate(fd, 3, c(b * bs), c(bs)):
                os._exit(2)
            want[b] = bytes(bs)
        else:
            buf[:] = want[b] = rnd.randbytes(16) * (bs // 16)
            if m:
                m[b * bs:(b + 1) * bs] = want[b]
            else:
                os.pwritev(fd, [buf], b * bs)
    os._exit(0)
n = moved = busy = 0
while time.time() < end:
    try:
        moved += defrag("u")
        n += 1
    except OSError as e:
        if e.errno != errno.EBUSY:              # a mapped page is dirty again
            raise
        busy += 1
if any([os.waitpid(k, 0)[1] for k in kids]):
    sys.exit("a process failed")
print(f"{n} times with others, {moved // 1024} KiB, {busy} times busy")

# Blocks in the place that it needs for itself
def last_block():
    fd, low, high = os.open(f"{mnt}/last", os.O_RDWR | os.O_CREAT), 0, 1 << 63
    while high - low > 1:
        mid = (low + high) // 2
        try:
            os.ftruncate(fd, mid)
            low = mid
        except OSError:
            high = mid
    os.close(fd)
    os.unlink(f"{mnt}/last")
    return low // bs
keep, last = 1, last_block()
scatter("p", 200, 5)
fd = os.open(f"{mnt}/p", os.O_RDWR)
for b in range(last - 60, last, 2):
    if libc.fallocate(fd, keep, c(b * bs), c(bs)):
        sys.exit("no block behind the end")
os.close(fd)
before = digest("p")
defrag("p")
if digest("p") != before or pieces("p") > 10:
    sys.exit(f"{pieces('p')} pieces with blocks at the last place")
start = last - (4 << 20) // bs
fd = os.open(f"{mnt}/far", os.O_RDWR | os.O_CREAT)
os.pwrite(fd, b"x" * bs, (start - 3) * bs)
os.fsync(fd)
os.pwrite(fd, b"y" * bs, (start - 2) * bs)
if libc.fallocate(fd, keep, c((start - 1) * bs), c(2 * bs)):
    sys.exit("no block behind a far end")
os.fsync(fd)
defrag("far")
if os.pread(fd, 2 * bs, (start - 3) * bs) != b"x" * bs + b"y" * bs:
    sys.exit("other contents of a far block")
os.close(fd)
os.unlink(f"{mnt}/far")

# No free place is better than what the file has
part = 5 << 20
fds = [os.open(f"{mnt}/{n}", os.O_RDWR | os.O_CREAT) for n in ("two", "between")]
for at in range(2):
    for fd in fds:
        os.posix_fallocate(fd, at * part, part)
        os.pwrite(fd, bytes([at + 1]) * part, at * part)
        os.fsync(fd)

# Not much space left
fd = os.open(f"{mnt}/fill", os.O_RDWR | os.O_CREAT)
size = 64 << 20
while size >= bs:
    try:
        os.posix_fallocate(fd, os.fstat(fd).st_size, size)
    except OSError:
        size //= 2
size = os.fstat(fd).st_size
for at in range(0, size - (9 << 20), 9 << 20):
    if libc.fallocate(fd, 3, c(at), c(9 << 19)):
        sys.exit("no hole")
n, before = pieces("two"), digest("two")
moved = defrag("two")
print(f"{n} pieces, {pieces('two')} after {moved // 1024} KiB without a better place")
# One of these holes is better for a file that got more than the two pieces
if (pieces("two") >= n if moved else pieces("two") != n) or digest("two") != before:
    sys.exit("useless work")
for at in range(0, size, 9 << 20):
    try:
        os.posix_fallocate(fd, at, min(9 << 20, size - at))
    except OSError as e:                        # its map can need a block more
        if e.errno != errno.ENOSPC:
            raise
before = digest("u")
defrag("u")
if digest("u") != before:
    sys.exit("other contents on a full volume")
P
	python3 /tmp/together.py $M $(($1 * 1024)) use || fail "together $1"
	umount $M
	check "together $1"
	for i in 0.02:1 0.05:2 0.1:1 0.2:2 0.3:1; do
		mkfs $1 $(($1 > 16 ? 600 : 200))
		mnt rw || { fail "together $1: no mount"; return; }
		python3 /tmp/together.py $M $(($1 * 1024)) crash ${i%:*} ${i#*:} ||
		    fail "together $1, crash $i"
		umount $M
		check "together $1, crash $i"
		mnt rw && python3 /tmp/together.py $M $(($1 * 1024)) check ||
		    fail "together $1, after crash $i"
		umount $M
		check "together $1, after crash $i"
	done
}

# The device gets to know which blocks are free, also while others write
trim() {	# block size
	mkfs $1 $(($1 > 16 ? 600 : 200))
	mnt rw || { fail "trim $1: no mount"; return; }
	cat > /tmp/trim.py <<'P'
import errno, fcntl, os, random, struct, sys, time
mnt, bs, image = sys.argv[1], int(sys.argv[2]), sys.argv[3]
def trim(start=0, size=(1 << 64) - 1, least=0):
    fd = os.open(mnt, os.O_RDONLY)
    try:
        r = fcntl.ioctl(fd, 0xc0185879, struct.pack("3Q", start, size, least))
    finally:
        os.close(fd)
    return struct.unpack("3Q", r)[1]
def used():
    return os.stat(image).st_blocks * 512
def fails(want, *a):
    try:
        trim(*a)
    except OSError as e:
        if e.errno == want:
            return
        raise
    sys.exit(f"no error {errno.errorcode[want]}")
st = os.statvfs(mnt)
free, total = st.f_bfree * bs, st.f_blocks * bs
keep = random.Random(1).randbytes(8 << 20)
with open(f"{mnt}/keep", "wb") as f:
    f.write(keep)
with open(f"{mnt}/gone", "wb") as f:
    f.write(random.Random(2).randbytes(64 << 20))
os.sync()
os.unlink(f"{mnt}/gone")
os.sync()
time.sleep(1)
before = used()
n = trim()
if n < free - (16 << 20) or n > free or used() > before - (48 << 20):
    sys.exit(f"{n} bytes, {used()} are used and before {before}")
if trim(least=total) != 0 or not 0 < trim(total // 2, 16 << 20) <= 16 << 20:
    sys.exit("other lengths")
fails(errno.EINVAL, total * 2)
fails(errno.EINVAL, (1 << 64) - 10)
fails(errno.EINVAL, 0, bs - 1)
open("/proc/sys/vm/drop_caches", "w").write("3")
if open(f"{mnt}/keep", "rb").read() != keep:
    sys.exit("other contents")
# Little space, and all the time some of it is on its way
fd = os.open(f"{mnt}/fill", os.O_RDWR | os.O_CREAT)
while os.statvfs(mnt).f_bavail * bs > 24 << 20:
    os.posix_fallocate(fd, os.fstat(fd).st_size, 4 << 20)
os.sync()
end, kids = time.time() + 10, []
for k in range(4):
    kids.append(os.fork())
    if kids[-1]:
        continue
    try:
        r, i = random.Random(k), 0
        while time.time() < end:
            i += 1
            data = r.randbytes(bs) * r.randrange(1, (4 << 20) // bs)
            fd = os.open(f"{mnt}/w{k}", os.O_RDWR | os.O_CREAT | os.O_TRUNC)
            os.write(fd, data)
            os.fsync(fd)
            os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
            if os.pread(fd, len(data), 0) != data:
                raise ValueError("other contents")
            os.close(fd)
        os._exit(0)
    except BaseException as e:
        print("trim:", k, i, repr(e))
        sys.stdout.flush()
        os._exit(1)
n = 0
while time.time() < end:
    trim()
    n += 1
if any([os.waitpid(k, 0)[1] for k in kids]):
    sys.exit("a process failed")
print(f"{n} times with others")
P
	python3 /tmp/trim.py $M $(($1 * 1024)) $I || fail "trim $1"
	umount $M
	check "trim $1"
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

# Take ranges out of a file with many pieces, and put some in. Then the same with the
# filesystem going down at some time: a part can have moved, but no block is lost, there
# twice, or in another order.
shifts() {	# block size
	local i how
	mkfs $1
	mnt rw || { fail "shifts $1: no mount"; return; }
	cat > /tmp/v5shift.py <<'P'
import ctypes, errno, fcntl, os, struct, sys, threading, time
how, path = sys.argv[1:3]
libc = ctypes.CDLL(None, use_errno=True)
fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
bs = os.fstatvfs(fd).f_bsize
N = 40000 * 4096 // bs          # pieces, with a hole behind each one
OUT = 200                       # blocks
def block(i):
    return struct.pack("<Q", i + 1) * (bs // 8)
def move(mode, at, n, want=0):
    ret = libc.fallocate(fd, mode, ctypes.c_long(at), ctypes.c_long(n))
    err = ctypes.get_errno() if ret else 0
    if err != want:
        sys.exit(f"mode {mode}, {n} at {at}: error {err}, not {want}")
def numbers():
    """What is in each block, 0 for a hole"""
    got = []
    os.lseek(fd, 0, 0)
    while True:
        d = os.read(fd, bs * 256)
        if not d:
            return got
        for i in range(0, len(d), bs):
            n = struct.unpack_from("<Q", d, i)[0]
            if d[i:i + bs] != struct.pack("<Q", n) * (len(d[i:i + bs]) // 8):
                sys.exit(f"block {len(got)} is damaged")
            got.append(n)
def fill(n):
    os.ftruncate(fd, 0)
    for i in range(n):
        os.pwrite(fd, block(2 * i), 2 * i * bs)
    # And something behind the end
    if libc.fallocate(fd, 1, ctypes.c_long(2 * n * bs), ctypes.c_long(50 * bs)):
        sys.exit("fallocate")
    return [i + 1 if i % 2 == 0 else 0 for i in range(2 * n - 1)]
if how == "same":
    want = fill(3000)
    end = len(want) * bs
    # What cannot be
    move(8, 1, bs, errno.EINVAL)
    move(8, 0, bs + 1, errno.EINVAL)
    move(8, 0, end, errno.EINVAL)
    move(8, end - bs, bs, errno.EINVAL)
    move(32, end, bs, errno.EINVAL)
    move(32, bs + 1, bs, errno.EINVAL)
    move(32, 0, (1 << 63) - (1 << 16), errno.EFBIG)
    for mode, at, n in ((8, 0, 1), (32, 0, 1), (8, 1001, 3), (32, 501, 700),
                        (32, 500, 1), (8, 300, 900), (8, 2000, 2),
                        (32, -1, 5), (32, 77, 40000)):
        at %= len(want)
        move(mode, at * bs, n * bs)
        if mode == 8:
            del want[at:at + n]
        else:
            want[at:at] = [0] * n
        if numbers() != want:
            sys.exit(f"mode {mode}, {n} at {at}: other contents")
    # In the middle of one piece, which has two halves then
    os.ftruncate(fd, 0)
    os.posix_fallocate(fd, 0, 100 * bs)
    os.pwrite(fd, b"".join(block(i) for i in range(100)), 0)
    os.fsync(fd)
    move(32, 50 * bs, 7 * bs)
    move(8, 20 * bs, 10 * bs)
    want = [i + 1 for i in range(100)]
    want[50:50] = [0] * 7
    del want[20:30]
    if numbers() != want:
        sys.exit("one piece: other contents")
elif how == "holes":
    # More holes in a row than one transaction looks at: they stay divided at the ends of
    # the blocks of the tree. And holes in the map up to the largest offset.
    PART = 20000
    end = 16 * PART * 2 + 10
    for i in range(16):
        for n in range(i * PART, (i + 1) * PART):
            if libc.fallocate(fd, 0, ctypes.c_long(2 * n * bs), ctypes.c_long(bs)):
                sys.exit("fallocate")
        if libc.fallocate(fd, 3, ctypes.c_long(2 * i * PART * bs),
                          ctypes.c_long(2 * PART * bs)):
            sys.exit("punch")
    for top in range((1 << 63) - (1 << 20) & -bs, (1 << 63) - (1 << 21), -2 * bs):
        libc.fallocate(fd, 1, ctypes.c_long(top), ctypes.c_long(bs))
    libc.fallocate(fd, 3, ctypes.c_long((1 << 63) - (1 << 22)), ctypes.c_long(1 << 21))
    os.pwrite(fd, block(1), 0)
    os.pwrite(fd, block(2), end * bs)
    for mode, at, n, size, second in ((32, 1, 5, end + 6, end + 5),
                                      (8, 1, 7, end - 1, end - 2)):
        move(mode, at * bs, n * bs)
        if os.fstat(fd).st_size != size * bs or \
                os.pread(fd, bs, second * bs) != block(2) or \
                os.pread(fd, bs, 0) != block(1) or \
                os.lseek(fd, bs, os.SEEK_DATA) != second * bs:
            sys.exit(f"mode {mode}: the second block is not where it has to be")
elif how in ("out", "in"):
    fill(N)
    os.fsync(fd)
    top = os.open(os.path.dirname(path), os.O_RDONLY)
    def down():
        time.sleep(float(sys.argv[3]))
        fcntl.ioctl(top, 0x8004587D, struct.pack("I", 1))
    t = threading.Thread(target=down)
    t.start()
    ret = libc.fallocate(fd, 8 if how == "out" else 32,
                         ctypes.c_long(1000 * bs), ctypes.c_long(OUT * bs))
    print(f"{how}: {'done' if not ret else 'an error'} before it went down")
    t.join()
else:
    got = [n for n in numbers() if n]
    all = [i + 1 for i in range(0, 2 * N - 1, 2)]
    without = [n for n in all if how == "check-in" or
               not 1000 <= n - 1 < 1000 + OUT]
    if got != all and got != without:
        sys.exit(f"{len(got)} blocks with data, not {len(all)} or {len(without)}")
P
	python3 /tmp/v5shift.py same $M/a || fail "shifts $1"
	[ "$1" != 4 ] || timeout 600 python3 /tmp/v5shift.py holes $M/b || fail "shifts $1, holes"
	umount $M
	check "shifts $1"
	for how in out in; do
		for i in 0.02 0.1 0.3 0.6 1 2; do
			mkfs $1
			mnt rw || { fail "shifts $1: no mount"; return; }
			python3 /tmp/v5shift.py $how $M/a $i || fail "shifts $1: $how"
			umount $M
			mnt rw || { fail "shifts $1: no mount after it"; return; }
			python3 /tmp/v5shift.py check-$how $M/a || fail "shifts $1: $how, $i s"
			umount $M
			check "shifts $1: $how, $i s"
		done
	done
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
	holes $bs
	shift_full $bs
	small $bs
	ahead $bs
	together $bs
	trim $bs
	shifts $bs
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
