#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Directories with thousands of names, which have an index in memory: names are
# added, moved, exchanged and removed at random, and the directory has to have
# exactly these, also when it is read again after a mount. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/large-dir.sh
set -u
DEV=/dev/vda M=/mnt/test
NAMES=${NAMES:-20000}
bad=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }

FORCE=
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && FORCE=-F
/opt/advfs/mkfs_advfs $FORCE -s 1000m -d large -f default $DEV >/dev/null || exit 1
mount -t advfs $DEV $M || exit 1

cat > /tmp/large.py <<'PY'
import ctypes, os, pickle, random, sys, time

M = "/mnt/test"
libc = ctypes.CDLL(None, use_errno=True)

def rename(a, b, flags):
    if libc.renameat2(-100, a.encode(), -100, b.encode(), flags):
        e = ctypes.get_errno()
        raise OSError(e, "%s, %s, %d: %s" % (a, b, flags, os.strerror(e)))

def check(names):
    """names: directory -> name -> inode number"""
    for d, want in names.items():
        have = {e.name: e.inode() for e in os.scandir(d)}
        if have != want:
            sys.exit("FAIL: %s has %d names, expected %d, %d are different" %
                (d, len(have), len(want), len(have.items() ^ want.items())))
        for n in random.sample(sorted(want), min(len(want), 2000)):
            if os.stat(d + "/" + n).st_ino != want[n]:
                sys.exit("FAIL: %s/%s is another file" % (d, n))
            if os.path.lexists(d + "/" + n + "-"):
                sys.exit("FAIL: %s/%s- exists" % (d, n))

if sys.argv[1] == "check":
    check(pickle.load(open("/tmp/names", "rb")))
    sys.exit()

r = random.Random(int(sys.argv[3]))
n = int(sys.argv[2])
dirs = [M + "/a", M + "/b"]
names = {}
serial = 0

def new():
    global serial
    serial += 1
    return "%d" % serial + "x" * r.choice((0, 0, 5, 30, 200))

for d in dirs:
    os.mkdir(d)
    names[d] = {}
t = time.time()
for i in range(n):
    x = new()
    os.close(os.open(dirs[0] + "/" + x, os.O_CREAT | os.O_EXCL))
    names[dirs[0]][x] = os.stat(dirs[0] + "/" + x).st_ino
print("%d files created in %.1f s" % (n, time.time() - t))
check(names)
t = time.time()
keys = {d: list(names[d]) for d in dirs}
def take(d):
    k = keys[d]
    i = r.randrange(len(k))
    k[i], k[-1] = k[-1], k[i]
    return k.pop()
for i in range(n):
    a, b = r.choice(dirs), r.choice(dirs)
    op = r.choice(("create", "unlink", "unlink", "move", "move", "over",
        "exchange", "again", "whiteout"))
    if len(keys[a]) < 2 or len(keys[b]) < 2:
        op = "create"
    if op == "create":
        x = new()
        os.close(os.open(b + "/" + x, os.O_CREAT | os.O_EXCL))
        names[b][x] = os.stat(b + "/" + x).st_ino
        keys[b].append(x)
    elif op == "unlink":
        x = take(a)
        os.unlink(a + "/" + x)
        del names[a][x]
    elif op in ("move", "whiteout"):
        x, y = take(a), new()
        rename(a + "/" + x, b + "/" + y, 4 if op == "whiteout" else 0)
        names[b][y] = names[a].pop(x)
        keys[b].append(y)
        if op == "whiteout":
            names[a][x] = os.stat(a + "/" + x).st_ino
            keys[a].append(x)
    elif op == "over":
        x, y = take(a), take(b)
        os.rename(a + "/" + x, b + "/" + y)
        names[b][y] = names[a].pop(x)
        keys[b].append(y)
    elif op == "exchange":
        x, y = take(a), take(b)
        rename(a + "/" + x, b + "/" + y, 2)
        names[a][x], names[b][y] = names[b][y], names[a][x]
        keys[a].append(x)
        keys[b].append(y)
    elif op == "again":         # the same name, removed and made
        x = take(a)
        for k in range(5):
            os.unlink(a + "/" + x)
            os.close(os.open(a + "/" + x, os.O_CREAT | os.O_EXCL))
        names[a][x] = os.stat(a + "/" + x).st_ino
        keys[a].append(x)
    if i % (n // 4) == 0:
        check(names)
print("%d changes in %.1f s" % (n, time.time() - t))
check(names)
pickle.dump(names, open("/tmp/names", "wb"))
PY

SEED=${SEED:-$RANDOM}
echo "seed $SEED"
python3 /tmp/large.py run "$NAMES" "$SEED" || fail run
umount $M
/opt/advfs/fsck_advfs -n $DEV > /tmp/fsck.log 2>&1 || { fail fsck; tail -n 5 /tmp/fsck.log; }
mount -t advfs $DEV $M || exit 1
python3 /tmp/large.py check || fail "after a mount"
start=$SECONDS
rm -rf ${M:?}/a ${M:?}/b || fail "rm -rf"
echo "removed in $((SECONDS - start)) s"
[ -z "$(ls -A $M)" ] || fail "not empty"
umount $M
/opt/advfs/fsck_advfs -n $DEV > /tmp/fsck.log 2>&1 || { fail "fsck, empty"; tail -n 5 /tmp/fsck.log; }
echo "$bad failures"
[ $bad = 0 ]
