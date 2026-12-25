#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Changes of extended attributes and access lists of version 5. After each step
# the volume is checked by v5check if that is in the guest tools, and by another
# mount. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-attr.sh
set -u
M=/mnt/test W=/mnt/v5 I=/mnt/v5/vol.img
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=2g none $W || exit 1
page=$(getconf PAGESIZE)
cat > /tmp/v5attr.py <<'P'
"""v5attr.py <mountpoint> <seed> <operations> <how> <state>
Random changes of attributes, and the same in a model. how: "end" compares at the
end, "flush" and "crash" stop the filesystem with and without its last
transactions.
v5attr.py check <mountpoint> <state>
The attributes must be those after one of the operations since the last fsync."""
import errno, fcntl, os, pickle, random, stat, struct, sys

ACL, DEF = "system.posix_acl_access", "system.posix_acl_default"

def look(mnt):
    """file -> mode, attributes, contents"""
    out = {}
    for n in sorted(os.listdir(mnt)):
        p = f"{mnt}/{n}"
        st = os.lstat(p)
        names = os.listxattr(p, follow_symlinks=False)
        if len(set(names)) != len(names):
            sys.exit(f"{n}: a name is in the list twice")
        body = b""
        if stat.S_ISREG(st.st_mode):
            body = open(p, "rb").read()
        elif stat.S_ISLNK(st.st_mode):
            body = os.readlink(p).encode()
        out[n] = (st.st_mode, {a: os.getxattr(p, a, follow_symlinks=False)
                               for a in names}, body)
    return out

def acl(rnd, mode):
    """An access list that is more than the mode"""
    users = sorted(rnd.sample(range(1000, 60000), rnd.choice([1, 2, 5, 40, 300])))
    e = [(1, mode >> 6 & 7, 0xffffffff)]
    e += [(2, rnd.randrange(8), u) for u in users]
    e += [(4, rnd.randrange(8), 0xffffffff), (16, mode >> 3 & 7, 0xffffffff),
          (32, mode & 7, 0xffffffff)]
    return struct.pack("<I", 2) + b"".join(struct.pack("<HHI", *x) for x in e)

def with_mode(a, mode):
    """The list after chmod"""
    out = a[:4]
    for i in range(4, len(a), 8):
        tag, perm, who = struct.unpack_from("<HHI", a, i)
        perm = {1: mode >> 6 & 7, 16: mode >> 3 & 7, 32: mode & 7}.get(tag, perm)
        out += struct.pack("<HHI", tag, perm, who)
    return out

class Model:
    def __init__(self, mnt, rnd):
        self.mnt, self.rnd, self.next = mnt, rnd, 0
        self.f = {}                     # name -> [mode, attributes, contents]
        for kind in "ffffdl":
            self.new(kind)
    def state(self):
        return {n: (m, dict(a), c) for n, (m, a, c) in self.f.items()}
    def new(self, kind, target=None):
        n = f"{kind}{self.next}"
        p = f"{self.mnt}/{n}"
        self.next += 1
        body = b""
        if kind == "f":
            mode = stat.S_IFREG | 0o640
            os.close(os.open(p, os.O_CREAT | os.O_EXCL, 0o640))
        elif kind == "d":
            mode = stat.S_IFDIR | 0o750
            os.mkdir(p, 0o750)
        else:
            mode = stat.S_IFLNK | 0o777
            body = b"x" * self.rnd.choice([1, 100, 250, 900, 4000])
            os.symlink(body, p)
        self.f[n] = [mode, {}, body]
    def name(self, n):
        # A symbolic link has none for users
        space = "trusted." if n[0] == "l" else self.rnd.choice(
            ["user.", "user.", "trusted.", "security."])
        name = space + "a" + str(self.rnd.randrange(25))
        if self.rnd.random() < 0.15:
            name += "n" * (255 - len(name))
        return name
    def value(self):
        r = self.rnd
        size = r.choice([0, 1, r.randrange(60), r.randrange(300),
                         r.randrange(1100), 1024, 1025, r.randrange(4200), 4096,
                         4097, r.randrange(17000), r.randrange(65537), 65536])
        return r.randbytes(size)
    def step(self):
        r = self.rnd
        n = r.choice(list(self.f))
        f, p = self.f[n], f"{self.mnt}/{n}"
        x = r.random()
        if x < 0.55:
            a, v = self.name(n), self.value()
            flag = r.choice([0, 0, 0, os.XATTR_CREATE, os.XATTR_REPLACE])
            want = errno.EEXIST if flag == os.XATTR_CREATE and a in f[1] else \
                errno.ENODATA if flag == os.XATTR_REPLACE and a not in f[1] else 0
            try:
                os.setxattr(p, a, v, flag, follow_symlinks=False)
                got = 0
            except OSError as e:
                got = e.errno
            if got != want:
                sys.exit(f"{n}: set {a[:40]} to {len(v)} bytes, flag {flag}: "
                         f"error {got}, not {want}")
            if not got:
                f[1][a] = v
        elif x < 0.75:
            a = r.choice([k for k in f[1] if not k.startswith("system")] or
                         [self.name(n)])
            try:
                os.removexattr(p, a, follow_symlinks=False)
                got = True
            except OSError as e:
                if e.errno != errno.ENODATA:
                    raise
                got = False
            if got != (a in f[1]):
                sys.exit(f"{n}: {a[:40]} was there: {got}")
            f[1].pop(a, None)
        elif x < 0.80 and n[0] != "l":
            v = acl(r, f[0])
            os.setxattr(p, ACL, v)
            f[1][ACL] = v
        elif x < 0.83 and n[0] != "l":
            mode = r.randrange(0o1000)
            os.chmod(p, mode)
            f[0] = stat.S_IFMT(f[0]) | mode
            if ACL in f[1]:
                f[1][ACL] = with_mode(f[1][ACL], mode)
        elif x < 0.85 and ACL in f[1]:
            os.removexattr(p, ACL)
            del f[1][ACL]
        elif x < 0.93 and n[0] == "f":
            # The map of the blocks is in the first cell too
            at = r.randrange(40) * 8192
            data = r.randbytes(r.randrange(1, 9000))
            fd = os.open(p, os.O_WRONLY)
            os.pwrite(fd, data, at)
            if r.random() < 0.3:
                os.fsync(fd)
            os.close(fd)
            old = f[2].ljust(at, b"\0")
            f[2] = old[:at] + data + old[at + len(data):]
        elif x < 0.95:
            (os.rmdir if n[0] == "d" else os.unlink)(p)
            del self.f[n]
            self.new(n[0])
        elif x < 0.97:
            open("/proc/sys/vm/drop_caches", "w").write("3")

def same(got, want, body):
    if set(got) != set(want):
        return f"files {set(got) ^ set(want)}"
    for n in want:
        for i in range(2 + body):
            if got[n][i] == want[n][i]:
                continue
            if i != 1:
                return f"{n}: other {('mode', '', 'contents')[i]}"
            g, w = got[n][1], want[n][1]
            bad = [a for a in set(g) | set(w) if g.get(a) != w.get(a)]
            return f"{n}: {len(bad)} other attributes, {bad[0][:40]}: " \
                f"{len(g.get(bad[0], 'none'))} bytes, not " \
                f"{len(w.get(bad[0], 'none'))}"
    return None

def main(mnt, seed, count, how, file):
    rnd = random.Random(int(seed))
    os.umask(0)
    m = Model(mnt, rnd)
    fd = os.open(mnt, os.O_RDONLY)
    os.fsync(fd)
    states = [m.state()]
    for i in range(int(count)):
        m.step()
        if how == "crash":
            if rnd.random() < 0.02:
                os.fsync(fd)
                states = []
            states.append(m.state())
    err = same(look(mnt), m.state(), True)
    if err:
        sys.exit("before the end: " + err)
    if how != "crash":
        states = [m.state()]
    pickle.dump(states, open(file, "wb"))
    if how != "end":
        fcntl.ioctl(fd, 0x8004587D, struct.pack("I", 1 if how == "flush" else 2))
    print(f"seed {seed}, {how}: {sum(len(f[1]) for f in m.f.values())} attributes")

if sys.argv[1] == "check":
    # The contents have no order with the attributes
    got = look(sys.argv[2])
    states = pickle.load(open(sys.argv[3], "rb"))
    err = [same(got, s, len(states) == 1) for s in states]
    if all(err):
        sys.exit(f"none of {len(states)} states: {err[-1]}")
    print(f"state {err.index(None) + 1} of {len(states)}")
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

# mkfs <KiB of a block>: V is a device with a new filesystem
mkfs() {
	[ -z "$V" ] || losetup -d "$V"
	V=
	rm -f $I
	truncate -s 300m $I
	/opt/advfs/mkfs_advfs -x v5 -b "$1"k $I > /tmp/err 2>&1 || return 1
	V=$(losetup -f --show $I)
}

changes() {	# block size, seed, operations, how
	mkfs $1
	mnt rw || { fail "$*: no mount"; return; }
	python3 /tmp/v5attr.py $M "$2" "$3" "$4" /tmp/state ||
	    fail "$*: operations"
	umount $M
	if [ "$4" = end ]; then
		check "$*"
		mount -t advfs "$V" $M
	else
		mnt rw || { fail "$*: no mount after it"; return; }
	fi
	python3 /tmp/v5attr.py check $M /tmp/state || fail "$*: other attributes"
	umount $M
	check "$*, mounted again"
}

# So many that the file cannot be deleted in one transaction, and a crash after
# that. No block may be lost.
many() {	# block size
	local before after
	mkfs $1
	mnt rw || { fail "many $1: no mount"; return; }
	# The list of unfinished work and the cells stay
	python3 - $M <<'P' || fail "many $1"
import errno, os, sys
m = sys.argv[1]
for name, size, most in ("small", 200, 6000), ("large", 5000, 1000):
    p = f"{m}/{name}"
    open(p, "w").close()
    n = 0
    try:
        for n in range(most):
            os.setxattr(p, f"user.{n:05d}", bytes([n % 256]) * size)
    except OSError as e:
        if e.errno != errno.ENOSPC:
            raise
    for k in range(0, n, 97):
        if os.getxattr(p, f"user.{k:05d}") != bytes([k % 256]) * size:
            sys.exit(f"{name}: attribute {k}")
    print(f"{name}: {n} attributes")
P
	umount $M
	check "many $1"
	mnt rw || { fail "many $1: no mount after it"; return; }
	before=$(stat -f -c %f $M)
	rm $M/large $M/small
	sync -f $M
	after=$(stat -f -c %f $M)
	[ -z "$(ls $M)" ] && [ "$after" -gt "$before" ] ||
	    fail "many $1: not deleted"
	umount $M
	dmesg | grep "cannot be deleted" && fail "many $1: deletion"
	check "many $1, deleted"
}

# Two attributes that need several cells each get new values in turn. The gaps that
# this leaves have to be used again.
turns() {	# block size
	mkfs $1
	mnt rw || { fail "turns $1: no mount"; return; }
	python3 - $M <<'P' || fail "turns $1"
import os, sys
for size in 500, 1000:
    p = f"{sys.argv[1]}/{size}"
    open(p, "w").close()
    before = os.statvfs(sys.argv[1]).f_bfree
    for i in range(5000):
        os.setxattr(p, f"user.{i % 2}", bytes([i % 256]) * size)
    for i in 4998, 4999:
        assert os.getxattr(p, f"user.{i % 2}") == bytes([i % 256]) * size
    more = before - os.statvfs(sys.argv[1]).f_bfree
    print(f"{size} bytes: {more} blocks more")
    if more > 20:
        sys.exit("too many blocks")
P
	umount $M
	check "turns $1"
}

# chmod changes the mode and the access list together: after a crash both are old
# or both are new, and after an error nothing has changed
modes() {	# block size
	mkfs $1
	mnt rw || { fail "modes $1: no mount"; return; }
	python3 - $M <<'P' || fail "modes $1"
import errno, os, struct, sys
m = sys.argv[1]
def acl(mask):
    e = [(1, 6, 0xffffffff)] + [(2, 7, 1000 + i) for i in range(300)] + \
        [(4, 4, 0xffffffff), (16, mask, 0xffffffff), (32, 0, 0xffffffff)]
    return struct.pack("<I", 2) + b"".join(struct.pack("<HHI", *x) for x in e)
A = "system.posix_acl_access"
def state(p):
    a = os.getxattr(p, A)
    mask = [x for x in struct.iter_unpack("<HHI", a[4:]) if x[0] == 16][0][1]
    return os.stat(p).st_mode & 0o777, mask
files = [f"{m}/f{i}" for i in range(200)]
for p in files:
    open(p, "w").close()
    os.setxattr(p, A, acl(7))
    assert state(p) == (0o670, 7), state(p)
os.sync()
# A full volume: some work and some do not
fd = os.open(f"{m}/big", os.O_CREAT | os.O_RDWR)
for size in 1 << 20, 4096:
    try:
        while True:
            os.write(fd, bytes(size))
    except OSError as e:
        assert e.errno == errno.ENOSPC
try:
    i = 0
    while True:
        os.mkdir(f"{m}/d{i}")
        i += 1
except OSError as e:
    assert e.errno == errno.ENOSPC
done = 0
for p in files:
    try:
        os.chmod(p, 0o640)
        assert state(p) == (0o640, 4), state(p)
        done += 1
    except OSError as e:
        assert e.errno == errno.ENOSPC and state(p) == (0o670, 7), state(p)
print(f"full: {done} of {len(files)} changed")
assert done == len(files)
os.close(fd)
os.unlink(f"{m}/big")
os.sync()
for p in files:
    os.chmod(p, 0o600)
    assert state(p) == (0o600, 0), state(p)
P
	umount $M
	check "modes $1"
}

# A new file gets the list of its folder, and the mode that belongs to it
acls() {	# block size
	mkfs $1
	mnt rw || { fail "acls $1: no mount"; return; }
	python3 - $M <<'P' || fail "acls $1"
import os, stat, struct, sys
m = sys.argv[1]
A, D = "system.posix_acl_access", "system.posix_acl_default"
def acl(*e):
    return struct.pack("<I", 2) + b"".join(struct.pack("<HHI", *x) for x in e)
no = 0xffffffff
d = acl((1, 7, no), (2, 6, 1234), (4, 5, no), (16, 7, no), (32, 0, no))
os.umask(0)
os.mkdir(m + "/d")
os.setxattr(m + "/d", D, d)
os.close(os.open(m + "/d/f", os.O_CREAT, 0o644))
os.mkdir(m + "/d/e", 0o777)
os.mkfifo(m + "/d/p", 0o600)
os.symlink("f", m + "/d/l")
def look():
    want = acl((1, 6, no), (2, 6, 1234), (4, 5, no), (16, 4, no), (32, 0, no))
    if os.getxattr(m + "/d/f", A) != want:
        sys.exit("wrong list of the file")
    if stat.S_IMODE(os.stat(m + "/d/f").st_mode) != 0o640:
        sys.exit("wrong mode of the file")
    if os.getxattr(m + "/d/e", D) != d or os.getxattr(m + "/d/e", A) != d:
        sys.exit("wrong lists of the folder")
    if A not in os.listxattr(m + "/d/p"):
        sys.exit("no list of the fifo")
look()
open("/proc/sys/vm/drop_caches", "w").write("3")
look()
# A list that is the same as a mode is only a mode
os.setxattr(m + "/d/f", A, acl((1, 7, no), (4, 1, no), (32, 1, no)))
if os.listxattr(m + "/d/f") or stat.S_IMODE(os.stat(m + "/d/f").st_mode) != 0o711:
    sys.exit("the short list is still there")
# A new owner takes setuid away, and the list stays
os.setxattr(m + "/d/f", A, acl((1, 6, no), (2, 6, 1234), (4, 5, no), (16, 5, no), (32, 0, no)))
os.chmod(m + "/d/f", 0o6650)
os.chown(m + "/d/f", 5, 6)
if os.getxattr(m + "/d/f", A) != acl((1, 6, no), (2, 6, 1234), (4, 5, no), (16, 5, no), (32, 0, no)):
    sys.exit("wrong list after chown")
if stat.S_IMODE(os.stat(m + "/d/f").st_mode) != 0o650:
    sys.exit("wrong mode after chown")
P
	umount $M
	check "acls $1"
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
	acls $bs
	many $bs
	turns $bs
	modes $bs
	for seed in $(seq "${V5_SEED:-1}" $((${V5_SEED:-1} + ${V5_COUNT:-3} - 1))); do
		for how in end flush crash; do
			changes $bs $seed ${V5_OPS:-1000} $how
		done
	done
	echo "blocks of $bs KiB: done"
done
[ -z "$V" ] || losetup -d "$V"
umount $W
[ $bad = 0 ]
