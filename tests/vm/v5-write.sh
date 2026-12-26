#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Writable mounts of version 5. After each step the volume is checked by v5check
# if that is in the guest tools, and by another mount. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-write.sh
set -u
M=/mnt/test W=/mnt/v5 I=/mnt/v5/vol.img
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=2g none $W || exit 1
page=$(getconf PAGESIZE)
cat > /tmp/v5ops.py <<'P'
"""v5ops.py <mountpoint> <seed> <operations> <how> <state>
Random changes of names, and the same in a model. how: "end" compares at the end,
"flush" and "crash" stop the filesystem with and without its last transactions.
v5ops.py check <mountpoint> <state>
The files must be those after one of the operations since the last fsync."""
import ctypes, errno, fcntl, os, pickle, random, stat, struct, sys

libc = ctypes.CDLL(None, use_errno=True)
def rename(a, b, flags):
    if libc.renameat2(-100, os.fsencode(a), -100, os.fsencode(b), flags):
        e = ctypes.get_errno()
        raise OSError(e, os.strerror(e))

def look(mnt):
    """path -> number, type and mode, links, target or device, uid"""
    out = {}
    def one(path):
        p = os.path.join(mnt, path)
        st = os.lstat(p)
        out[path] = (st.st_ino, st.st_mode, st.st_nlink,
                     os.readlink(p) if stat.S_ISLNK(st.st_mode) else st.st_rdev, st.st_uid)
        if stat.S_ISDIR(st.st_mode):
            if path and os.stat(p + "/..").st_ino != out[os.path.dirname(path)][0]:
                sys.exit(f"{path}: wrong ..")
            for n in os.listdir(p):
                one(os.path.join(path, n))
    one("")
    return out

class Model:
    def __init__(self, mnt, rnd):
        self.mnt, self.rnd = mnt, rnd
        self.names = {"": 0}            # path -> key
        self.files = {0: [stat.S_IFDIR | 0o755, 2, 0, 0]}
        self.next, self.open, self.between = 1, [], None
    def state(self):
        return {p: (k, *self.files[k]) for p, k in self.names.items()}
    def dirs(self):
        return [p for p, k in self.names.items() if stat.S_ISDIR(self.files[k][0])]
    def kids(self, path):
        return [p for p in self.names if p.startswith(path + "/")]
    def new_name(self):
        d = self.rnd.choice(self.dirs())
        n = self.rnd.choice(["a", "b", "c", "f"]) + str(self.rnd.randrange(400))
        if self.rnd.random() < 0.3:
            n += "x" * self.rnd.randrange(250)
        return os.path.join(d, n)
    def drop(self, path):
        k = self.names.pop(path)
        f = self.files[k]
        if stat.S_ISDIR(f[0]):
            f[1] = 0
            self.files[self.names[os.path.dirname(path)]][1] -= 1
        else:
            f[1] -= 1
    def put(self, path, k):
        self.names[path] = k
        if stat.S_ISDIR(self.files[k][0]):
            self.files[self.names[os.path.dirname(path)]][1] += 1
    def add(self, path, mode, target=0):
        self.files[self.next] = [mode, 1 + stat.S_ISDIR(mode), target, 0]
        self.put(path, self.next)
        self.next += 1
    def step(self):
        r, full = self.rnd, lambda p: os.path.join(self.mnt, p)
        paths = [p for p in self.names if p]
        # As many as there are, so that the number of files goes up and down
        what = r.choice(["file"] * 5 + ["dir", "link", "sym", "dev", "tmp"] +
                        ["unlink"] * (2 + len(paths) // 60) + ["rename"] * 4 +
                        ["swap", "chmod", "open"])
        new = self.new_name()
        old = r.choice(paths) if paths else None
        want, got = 0, 0
        isdir = lambda p: stat.S_ISDIR(self.files[self.names[p]][0])
        there = errno.EEXIST if new in self.names else 0
        try:
            if what == "file":
                want = there
                os.close(os.open(full(new), os.O_CREAT | os.O_EXCL, 0o640))
                self.add(new, stat.S_IFREG | 0o640)
            elif what == "dir":
                want = there
                os.mkdir(full(new), 0o750)
                self.add(new, stat.S_IFDIR | 0o750)
            elif what == "sym":
                want, t = there, "t" * r.choice([1, 100, 272, 273, 1000, 4095])
                os.symlink(t, full(new))
                self.add(new, stat.S_IFLNK | 0o777, t)
            elif what == "dev":
                want, t = there, os.makedev(r.randrange(4096), r.randrange(1 << 20))
                os.mknod(full(new), stat.S_IFCHR | 0o600, t)
                self.add(new, stat.S_IFCHR | 0o600, t)
            elif what == "tmp":
                want = there
                fd = os.open(full(os.path.dirname(new)), os.O_TMPFILE | os.O_WRONLY, 0o600)
                if r.random() < 0.5:
                    self.open.append(fd)
                    want = 0
                else:
                    try:
                        if libc.linkat(-100, b"/proc/self/fd/%d" % fd, -100,
                                       os.fsencode(full(new)), 0x400):
                            raise OSError(ctypes.get_errno(), "linkat")
                    finally:
                        os.close(fd)
                    self.add(new, stat.S_IFREG | 0o600)
            elif what == "open":
                if old and stat.S_ISREG(self.files[self.names[old]][0]):
                    self.open.append(os.open(full(old), os.O_RDONLY))
            elif old is None:
                return
            elif what == "link":
                want = errno.EPERM if isdir(old) else there
                if isdir(old) and there:
                    want = there
                os.link(full(old), full(new), follow_symlinks=False)
                self.names[new] = self.names[old]
                self.files[self.names[old]][1] += 1
            elif what == "unlink":
                if isdir(old):
                    want = errno.ENOTEMPTY if self.kids(old) else 0
                    os.rmdir(full(old))
                else:
                    os.unlink(full(old))
                self.drop(old)
            elif what == "chmod":
                f = self.files[self.names[old]]
                os.chown(full(old), r.randrange(3), -1, follow_symlinks=False)
                f[3] = os.lstat(full(old)).st_uid
                self.between = self.state()     # there can be a crash here
                if not stat.S_ISLNK(f[0]):
                    os.chmod(full(old), 0o600 | r.randrange(64))
                    f[0] = os.lstat(full(old)).st_mode
            elif what == "rename":
                if r.random() < 0.3:
                    new = r.choice(paths)
                    there = errno.EEXIST
                k, flags = self.names[old], r.choice([0, 0, 1])
                if there and flags:
                    want = there
                elif (new + "/").startswith(old + "/") and new != old:
                    want = errno.EINVAL
                elif (old + "/").startswith(new + "/") and new != old:
                    want = errno.ENOTEMPTY
                elif there and new != old:
                    if isdir(old) != isdir(new):
                        want = errno.EISDIR if isdir(new) else errno.ENOTDIR
                    elif isdir(new) and self.kids(new):
                        want = errno.ENOTEMPTY
                rename(full(old), full(new), flags)
                if new != old and self.names.get(new) != k:
                    sub = [(p, self.names.pop(p)) for p in self.kids(old)]
                    if new in self.names:
                        self.drop(new)
                    links = self.files[k][1]
                    self.drop(old)
                    self.files[k][1] = links
                    self.put(new, k)
                    for p, i in sub:
                        self.names[new + p[len(old):]] = i
            elif what == "swap":
                new = r.choice(paths)
                if (new + "/").startswith(old + "/") or (old + "/").startswith(new + "/"):
                    return
                rename(full(old), full(new), 2)
                a, b = [[(p[len(x):], self.names.pop(p)) for p in [x] + self.kids(x)]
                        for x in (old, new)]
                up = [self.files[self.names[os.path.dirname(x)]] for x in (old, new)]
                da, db = [stat.S_ISDIR(self.files[x[0][1]][0]) for x in (a, b)]
                up[0][1] += db - da
                up[1][1] += da - db
                for x, l in ((new, a), (old, b)):
                    for rest, k in l:
                        self.names[x + rest] = k
        except OSError as e:
            got = e.errno
        if got != want:
            sys.exit(f"{what} {old!r:.60} {new!r:.60}: error {got}, not {want}")
        if len(self.open) > 20:
            os.close(self.open.pop(r.randrange(20)))

def same(got, want):
    """Numbers of files are others, but the same for the same file"""
    if got.keys() != want.keys():
        return f"names: {sorted(got.keys() ^ want.keys())[:5]}"
    keys = {}
    for p, (ino, *g) in got.items():
        k, *w = want[p]
        if g != w or keys.setdefault(ino, k) != k:
            return f"{p[:60]!r}: {str(g)[:200]}, not {str(w)[:200]}"
    return len(set(x[0] for x in want.values())) != len(keys) and "numbers"

def main(mnt, seed, count, how, file):
    rnd = random.Random(int(seed))
    m = Model(mnt, rnd)
    os.umask(0)
    os.chmod(mnt, 0o755)
    states = [m.state()]
    fd = os.open(mnt, os.O_RDONLY)
    for i in range(int(count)):
        m.between = None
        m.step()
        if how == "crash":
            if m.between:
                states.append(m.between)
            if rnd.random() < 0.01:
                os.fsync(fd)
                states = []
            states.append(m.state())
    err = same(look(mnt), m.state())
    if err:
        sys.exit("before the end: " + err)
    if how != "crash":
        states = [m.state()]
    pickle.dump(states, open(file, "wb"))
    if how != "end":
        fcntl.ioctl(fd, 0x8004587D, struct.pack("I", 1 if how == "flush" else 2))
    print(f"seed {seed}, {how}: {len(m.names)} names, {len(m.open)} open files")

if sys.argv[1] == "check":
    got = look(sys.argv[2])
    states = pickle.load(open(sys.argv[3], "rb"))
    err = [same(got, s) for s in states]
    if all(err):
        # What is different from the one that is most like it
        far = lambda s: sum(s.get(p, (0,))[1:] != got.get(p, (0,))[1:]
                            for p in s.keys() | got.keys())
        n = min(range(len(states)), key=lambda i: far(states[i]))
        sys.exit(f"none of {len(states)} states, {far(states[n])} files are not as in "
                 f"state {n + 1}: {err[n]}")
    print(f"state {err.index(False) + 1} of {len(states)}, {len(got)} names")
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
# A header without its place and its checksum
hdr() { od -An -tx1 -j $(($1 + 24)) -N 484 $I | sha256sum; }
# 1 byte in the volume is another one
spoil() {
	printf "\\x$(printf %02x $(($(od -An -tu1 -j "$1" -N1 $I) ^ 255)))" |
	    dd of=$I bs=1 seek="$1" conv=notrunc 2>/dev/null
}

mounts() {	# block size
	local far=$(($(stat -c %s $I) / 65536 * 65536 - 65536)) a
	a=$(sha256sum < $I)
	mount -t advfs "$V" $M && {
		touch $M/x 2>/dev/null && fail "$1: written without experimental"
		umount $M
	}
	[ "$a" = "$(sha256sum < $I)" ] || fail "$1: changed without experimental"
	mnt rw,norecovery && { grep -q " $M advfs ro" /proc/mounts ||
	    fail "$1: writable with norecovery"; umount $M; }

	# Copies that differ are equal after the mount
	losetup -d "$V"
	spoil 196700
	spoil $((far + 100))
	# The copy of the block with the cells of the metadata
	meta=$(od -An -tu8 -j $((131072 + 176)) -N8 $I)
	spoil $((meta * $1 * 1024 + 1000))
	V=$(losetup -f --show $I)
	mnt rw || { fail "$1: no mount: $(cat /tmp/err)"; return; }
	grep -q " $M advfs rw" /proc/mounts || fail "$1: not writable"
	sync -f $M
	mount -o remount,ro $M || fail "$1: remount,ro"
	check "$1: remounted"
	mount -o remount,rw $M || fail "$1: remount,rw"
	umount $M
	mount -t advfs -o ro "$V" $M
	mount -i -o remount,rw $M 2>/dev/null &&
	    fail "$1: writable without experimental"
	mount -i -o remount,rw,experimental $M && touch $M/new && rm $M/new ||
	    fail "$1: not writable after ro"
	umount $M
	sync
	for pos in 196608 $far; do
		[ "$(hdr 131072)" = "$(hdr $pos)" ] ||
		    fail "$1: the copy of the header at $pos is still wrong"
	done
	check "$1: empty mount"
}

# The device can be made read-only after remount,ro, so nothing may come later
quiet() {	# block size
	local a
	mkfs $1
	mnt rw || { fail "quiet $1: no mount"; return; }
	mkdir $M/d
	touch $M/d/{1..200}
	mount -o remount,ro $M || fail "quiet $1: remount,ro"
	a=$(sha256sum < $I)
	sleep 35	# longer than blocks wait for more of the journal
	[ "$a" = "$(sha256sum < $I)" ] || fail "quiet $1: written while read-only"
	check "quiet $1"
	# Also not by the unmount: fsck may have worked meanwhile
	umount $M
	[ "$a" = "$(sha256sum < $I)" ] || fail "quiet $1: written by umount"
	mnt rw && mount -o remount,ro $M || fail "quiet $1: remount,ro again"
	mount -o remount,rw $M && touch $M/d/new || fail "quiet $1: remount,rw"
	umount $M
	check "quiet $1, mounted again"
}

# Other contents of the device since it got read-only, as after going back to a
# snapshot: then what is in memory does not fit, and it must not get writable
changed() {	# block size
	local old=$W/old.img how
	mkfs $1
	mnt rw || { fail "changed $1: no mount"; return; }
	echo one > $M/one
	umount $M
	cp $I $old
	for how in "rw first" "ro first"; do
		mnt rw || { fail "changed $1, $how: no mount"; return; }
		echo two > $M/two
		if [ "$how" = "ro first" ]; then
			umount $M
			mnt ro || { fail "changed $1, $how: no mount"; return; }
		else
			mount -o remount,ro $M || fail "changed $1, $how: remount,ro"
		fi
		dd if=$old of=$I bs=1M conv=notrunc,nocreat 2>/dev/null
		mount -i -o remount,rw,experimental $M 2>/dev/null &&
		    fail "changed $1, $how: writable"
		dmesg | tail -n 5 | grep -q 'changed since the mount' ||
		    fail "changed $1, $how: no message"
		umount $M
		cmp $I $old || fail "changed $1, $how: written"
		mnt rw && [ "$(ls $M)" = one ] ||
		    fail "changed $1, $how: no mount after it"
		umount $M
		check "changed $1, $how"
		cp $I $old
	done
	# Only the header, as after a repair
	mnt ro
	spoil 131088
	mount -i -o remount,rw,experimental $M 2>/dev/null &&
	    fail "changed $1: writable with another header"
	spoil 131088
	mount -i -o remount,rw,experimental $M ||
	    fail "changed $1: not writable with the right header"
	umount $M
	rm $old
}

# The volume without its journal
nolog() {	# block size
	local at n
	at=$(od -An -tu8 -j $((131072 + 104)) -N8 $I)
	n=$(od -An -tu8 -j $((131072 + 112)) -N8 $I)
	(dd bs="$1k" count=$((at)); dd bs="$1k" skip=$((at + n))) < $I \
	    2>/dev/null | sha256sum
}

# A header that says that the metadata is where a file is, with the right checksum
moved() {	# block size, how many of its copies
	local a far
	mkfs $1
	mnt rw || { fail "moved $*: no mount"; return; }
	seq 200000 > $M/file
	umount $M
	losetup -d "$V"
	far=$(($(stat -c %s $I) / 65536 * 65536 - 65536))
	python3 - $I $(($1 * 1024)) $2 131072 196608 $far <<'P' || fail "moved $*"
import struct, sys
def crc32c(data):
    c = 0xffffffff
    for b in data:
        c ^= b
        for _ in range(8):
            c = c >> 1 ^ (0x82f63b78 if c & 1 else 0)
    return c ^ 0xffffffff
name, bs, copies = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
with open(name, "r+b") as f:
    f.seek(int(sys.argv[4]))
    h = f.read(512)
    if crc32c(h[:508]) != struct.unpack("<I", h[508:])[0]:
        sys.exit("other checksum")
    meta, copy = struct.unpack("<Q", h[120:128])[0], struct.unpack("<Q", h[176:184])[0]
    # A block with the same contents, but at another place
    f.seek(meta * bs)
    blk = bytearray(f.read(bs))
    to = copy - 5
    f.seek(to * bs)
    f.write(blk)
    for pos in sys.argv[4:4 + copies]:
        f.seek(int(pos))
        h = bytearray(f.read(512))
        h[120:128] = struct.pack("<Q", copy)
        h[176:184] = struct.pack("<Q", to)
        h[508:] = struct.pack("<I", crc32c(h[:508]))
        f.seek(int(pos))
        f.write(h)
P
	a=$(nolog $1)
	V=$(losetup -f --show $I)
	mnt rw && { fail "moved $*: writable"; umount $M; }
	[ "$a" = "$(nolog $1)" ] || fail "moved $*: written"
	dmesg | tail -n 5 | grep -E "metadata is|do not agree" ||
	    fail "moved $*: other error"
	dmesg -C
}

# File handles: also guessed ones, for files that are just being created or deleted
handles() {	# block size
	mkfs $1
	mnt rw || { fail "handles $1: no mount"; return; }
	dmesg -C
	python3 - $M $V <<'P' || fail "handles $1"
import ctypes, errno, os, struct, subprocess, sys, time
M, I = sys.argv[1:]
libc = ctypes.CDLL(None, use_errno=True)

def handle(path):
    buf = ctypes.create_string_buffer(struct.pack("Ii", 128, 0) + bytes(128))
    mnt = ctypes.c_int()
    if libc.name_to_handle_at(-100, path.encode(), buf, ctypes.byref(mnt), 0):
        sys.exit(f"{path}: no handle, {os.strerror(ctypes.get_errno())}")
    n, kind = struct.unpack_from("Ii", buf.raw)
    return kind, buf.raw[8:8 + n]

def open_handle(root, kind, data):
    fd = libc.open_by_handle_at(root, struct.pack("Ii", len(data), kind) + data, os.O_RDONLY)
    return fd if fd >= 0 else -ctypes.get_errno()

root = os.open(M, os.O_RDONLY)
os.mkdir(f"{M}/d")
for i in range(8):
    with open(f"{M}/d/{i}", "w") as f:
        f.write(f"file {i}")
known = [handle(f"{M}/d/{i}") for i in range(8)]
end, kids = time.time() + 20, []
for k in range(8):
    kids.append(os.fork())
    if kids[-1]:
        continue
    n = opened = 0
    while time.time() < end:
        n += 1
        if k < 4:       # new files get the numbers of the old ones
            for j in range(4):
                with open(f"{M}/d/new{k}{j}", "w") as f:
                    f.write("x" * 5000)
            for j in range(4):
                os.unlink(f"{M}/d/new{k}{j}")
            continue
        if n % 50 == 1:
            try:
                kind, data = handle(f"{M}/d/new{n % 4}0") if os.path.exists(f"{M}/d/new{n % 4}0") \
                    else known[7]
            except SystemExit:
                kind, data = known[7]
            num, reuse = struct.unpack_from("<QI", data)
        fd = open_handle(root, kind, struct.pack("<QI", num + n % 5, reuse + n % 7) + data[12:])
        if fd >= 0:
            opened += 1
            os.close(fd)
        elif -fd not in (errno.ESTALE, errno.ENOMEM):
            print(f"guessed handle: {os.strerror(-fd)}")
            os._exit(1)
    if k >= 4 and not opened:
        print("no guessed handle was right")
    os._exit(0)
if any([os.waitpid(k, 0)[1] for k in kids]):
    sys.exit("a process failed")
os.unlink(f"{M}/d/3")
os.close(root)
subprocess.run(["umount", M], check=True)
subprocess.run(["mount", "-t", "advfs", "-o", "experimental", I, M], check=True)
root = os.open(M, os.O_RDONLY)
for i, (kind, data) in enumerate(known):
    fd = open_handle(root, kind, data)
    if i == 3:
        if fd != -errno.ESTALE:
            sys.exit(f"handle of a deleted file: {fd}")
    elif fd < 0 or os.read(fd, 100) != f"file {i}".encode():
        sys.exit(f"handle {i} after a mount: {fd}")
P
	dmesg | grep -E "damaged|corrupt|WARNING" && fail "handles $1: messages"
	umount $M
	check "handles $1"
}

# rename() that leaves a device 0:0 with the old name, as overlayfs needs it
whiteouts() {	# block size
	mkfs $1
	mnt rw || { fail "whiteouts $1: no mount"; return; }
	python3 - $M <<'P' || fail "whiteouts $1"
import ctypes, os, stat, sys
libc = ctypes.CDLL(None, use_errno=True)
m = sys.argv[1]
def whiteout(a, b):
    if libc.renameat2(-100, a.encode(), -100, b.encode(), 4):
        sys.exit(f"{a}: {os.strerror(ctypes.get_errno())}")
    st = os.lstat(a)
    assert stat.S_ISCHR(st.st_mode) and not st.st_rdev and st.st_nlink == 1
os.mkdir(f"{m}/d"); os.mkdir(f"{m}/e")
for i in range(300):
    with open(f"{m}/d/{i}", "w") as f:
        f.write(f"{i}")
for i in range(300):
    to = [f"{m}/d/new{i}", f"{m}/e/new{i}", f"{m}/d/{i + 1}"][i % 3]
    ino = os.stat(f"{m}/d/{i}").st_ino
    if i % 3 != 2 or i == 299:
        to = to if i != 299 else f"{m}/e/last"
    whiteout(f"{m}/d/{i}", to)
    assert os.stat(to).st_ino == ino
    if i % 3 == 2 and i != 299:     # a file is there again for the next one
        assert open(to).read() == f"{i}"
os.mkdir(f"{m}/d/sub")
whiteout(f"{m}/d/sub", f"{m}/e/sub")
assert os.stat(f"{m}/d").st_nlink == 2 and os.stat(f"{m}/e").st_nlink == 3
P
	a=$(ls -lR --time-style=+ $M | sha256sum)
	umount $M
	check "whiteouts $1"
	mnt rw && [ "$a" = "$(ls -lR --time-style=+ $M | sha256sum)" ] ||
	    fail "whiteouts $1: other files"
	rm -rf $M/d $M/e || fail "whiteouts $1: not deleted"
	umount $M
	check "whiteouts $1, deleted"
}

# A read-only mount gets writable for the first time, after a crash, while others
# read what was only in the journal
later() {	# block size
	local a i n r
	mkfs $1
	mnt rw || { fail "later $1: no mount"; return; }
	mkdir $M/d{1..20}
	for i in {1..400}; do echo "file $i" > $M/d$((i % 20 + 1))/f$i; done
	head -c 5000000 /dev/urandom > $M/long
	python3 - $M <<'P'
import fcntl, os, struct, sys
m = sys.argv[1]
os.sync()
# Files that have to be deleted, and a crash after they are durable
fd = [os.open(f"{m}/d1/gone{i}", os.O_CREAT | os.O_RDWR) for i in range(50)]
for i, f in enumerate(fd):
    os.write(f, bytes(20000))
    os.fsync(f)
    os.unlink(f"{m}/d1/gone{i}")
d = os.open(m, os.O_RDONLY)
os.fsync(d)
fcntl.ioctl(d, 0x8004587D, struct.pack("I", 2))
P
	umount $M
	mnt ro || { fail "later $1: read-only"; return; }
	a=$(find $M -type f -exec sha256sum {} + | sort | sha256sum)
	n=$(df --output=iused $M | tail -n 1)
	for r in 1 2 3; do
		( for i in {1..15}; do
			echo 3 > /proc/sys/vm/drop_caches
			[ "$a" = "$(find $M -type f -exec sha256sum {} + | sort |
			    sha256sum)" ] || echo "reader $r, round $i"
		done > /tmp/reader$r 2>&1 ) &
	done
	sleep 1
	mount -o remount,rw $M || fail "later $1: remount,rw"
	[ $((n - 50)) = $(($(df --output=iused $M | tail -n 1))) ] ||
	    fail "later $1: files are not deleted"
	wait
	cat /tmp/reader[123]
	[ ! -s /tmp/reader1 ] && [ ! -s /tmp/reader2 ] && [ ! -s /tmp/reader3 ] ||
	    fail "later $1: other contents"
	[ "$a" = "$(find $M -type f -exec sha256sum {} + | sort | sha256sum)" ] ||
	    fail "later $1: other contents after it"
	for i in {1..300}; do echo more > $M/d3/m$i; done
	rm $M/d2/f*
	umount $M
	check "later $1"
	mnt ro && [ "$(cat $M/d3/m*)" = "$(yes more | head -300)" ] ||
	    fail "later $1: lost files"
	umount $M
}

# mkfs <KiB of a block> [MiB]: V is a device with a new filesystem
mkfs() {
	[ -z "$V" ] || losetup -d "$V"
	V=
	rm -f $I
	truncate -s "${2:-300}m" $I
	/opt/advfs/mkfs_advfs -x v5 -b "$1"k $I > /tmp/err 2>&1 || return 1
	V=$(losetup -f --show $I)
}

names() {	# block size, seed, operations, how
	mkfs $1
	mnt rw || { fail "$*: no mount"; return; }
	python3 /tmp/v5ops.py $M "$2" "$3" "$4" /tmp/state || fail "$*: operations"
	umount $M
	if [ "$4" = end ]; then
		check "$*"
		mount -t advfs "$V" $M
	else
		# The files that were open are deleted now
		mnt rw || { fail "$*: no mount after it"; return; }
	fi
	python3 /tmp/v5ops.py check $M /tmp/state || fail "$*: other files"
	umount $M
	check "$*, mounted again"
}

# Many at the same time, with little memory. Every other time without an end.
stress() {	# block size, seed
	local f=/xfstests/ltp/fsstress ops i
	[ -x $f ] || return 0
	mkfs $1
	mnt rw || { fail "stress $*: no mount"; return; }
	ops="-f creat=8 -f mkdir=4 -f link=3 -f symlink=3 -f mknod=2 -f rename=5
	    -f rnoreplace=2 -f rexchange=2 -f unlink=6 -f rmdir=2 -f chown=2
	    -f getdents=2 -f stat=3 -f readlink=1 -f fsync=1 -f sync=1"
	$f -d $M/s -p 8 -n 100000 -s "$2" -z $ops > /dev/null 2>&1 &
	for i in 1 2 3 4 5 6 7 8; do sleep 1; echo 3 > /proc/sys/vm/drop_caches; done
	[ $(($2 % 2)) = 0 ] || python3 -c "import fcntl, os
fcntl.ioctl(os.open('$M', 0), 0x8004587D, b'\2\0\0\0')"
	kill $!
	wait
	while pgrep -x fsstress > /dev/null; do sleep 0.2; done
	umount $M || fail "stress $*: umount"
	mnt rw || { fail "stress $*: no mount after it"; return; }
	find $M | wc -l
	umount $M
	check "stress $*"
	mnt rw && rm -rf $M/s
	[ -z "$(ls $M)" ] || fail "stress $*: not empty"
	umount $M
	check "stress $*, deleted"
}

# A folder with many names, which has an index in memory
large() {	# block size
	mkfs $1
	mnt rw || { fail "large $1: no mount"; return; }
	python3 - $M/d <<'P' || fail "large $1"
import os, random, sys
d, rnd, have = sys.argv[1], random.Random(5), set()
os.mkdir(d)
for i in range(30000):
    n = f"{rnd.randrange(12000)}" + "y" * rnd.randrange(60)
    if have and i % 7 == 0 and n not in have:
        # Inside of the folder, which can make it larger
        old = next(iter(have))
        os.rename(f"{d}/{old}", f"{d}/{n}")
        have.remove(old)
        have.add(n)
        continue
    if have and rnd.random() < (0.2 if i < 20000 else 0.8):
        n = rnd.choice(sorted(have)) if i % 50 == 0 else next(iter(have))
        os.unlink(f"{d}/{n}")
        have.remove(n)
    elif n in have:
        try:
            os.open(f"{d}/{n}", os.O_CREAT | os.O_EXCL)
            sys.exit(f"{n} was made again")
        except FileExistsError:
            pass
    else:
        os.close(os.open(f"{d}/{n}", os.O_CREAT | os.O_EXCL))
        have.add(n)
# The names from the index, and not those that the VFS knows
keep = os.open(d, 0)
open("/proc/sys/vm/drop_caches", "w").write("2")
if not all(os.path.exists(f"{d}/{n}") for n in have):
    sys.exit("a name cannot be found")
if set(os.listdir(d)) != have or any(os.path.exists(f"{d}/{i}z") for i in range(500)):
    sys.exit("other names")
print(f"{len(have)} names, {os.stat(d).st_size} bytes")
P
	umount $M
	check "large $1"
}

# As many names as there is room for, and then all of them go. A deletion can need
# blocks, for the first entry in the list of unfinished work and others.
full() {	# block size
	mkfs $1 $(($1 > 16 ? 300 : 64))
	mnt rw || { fail "full $1: no mount"; return; }
	python3 - $M <<'P' || fail "full $1"
import errno, os, sys
mnt, n = sys.argv[1], 0
def until_full(make):
    global n
    d = 0
    while True:
        try:
            if n % 5000 == 0:
                d = n
                os.mkdir(f"{mnt}/d{d}")
            make(f"{mnt}/d{d}/{n}")
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
            return
        n += 1
# Folders have a block each, files only a part of one, and names even less
until_full(os.mkdir)
until_full(lambda p: os.close(os.open(p, os.O_CREAT | os.O_EXCL)))
st = os.statvfs(mnt)
print(f"{n} names, {st.f_bavail} of {st.f_blocks} blocks free, reserve {st.f_bfree}")
P
	umount $M
	check "full $1"
	mnt rw || { fail "full $1: no mount after it"; return; }
	# The list of open files without a name needs more than one block
	python3 - $M <<'P' || fail "full $1: open files cannot be deleted"
import os, sys
fds = []
for d, dirs, names in os.walk(sys.argv[1], topdown=False):
    if len(fds) < 400 and d != sys.argv[1]:
        for n in names:
            fds.append(os.open(os.path.join(d, n), os.O_RDONLY))
            os.unlink(os.path.join(d, n))
        if not os.listdir(d):
            fds.append(os.open(d, os.O_RDONLY))
            os.rmdir(d)
print(len(fds), "open files are deleted")
sys.exit(len(fds) < 400)
P
	rm -rf $M/* || fail "full $1: files cannot be deleted"
	[ -z "$(ls $M)" ] || fail "full $1: not empty"
	df $M | tail -n 1
	umount $M
	check "full $1, deleted"
}

for bs in 4 16 64; do
	if ! mkfs $bs; then
		echo "mkfs does not know version 5"; exit 77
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
	check "$bs: new"
	mounts $bs
	[ $bs != 4 ] || quiet $bs
	changed $bs
	later $bs
	moved $bs 1
	moved $bs 3
	whiteouts $bs
	handles $bs
	large $bs
	full $bs
	for seed in $(seq "${V5_SEED:-1}" $((${V5_SEED:-1} + ${V5_COUNT:-3} - 1))); do
		for how in end flush crash; do
			names $bs $seed ${V5_OPS:-1500} $how
		done
		stress $bs $seed
	done
	echo "blocks of $bs KiB: done"
done
[ -z "$V" ] || losetup -d "$V"
umount $W
[ $bad = 0 ]
