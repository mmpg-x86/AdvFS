#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Damage folders of version 5 that the module has written, repair the volume with
# fsck_advfs -y, and look with the module whether each file is still there with
# its contents and attributes, and with a name. For scripts/qemu-xfstests.sh:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-lost.sh
set -u
export PATH=$PATH:/opt/advfs
DEV=/dev/vda M=/mnt/test
umount $M 2>/dev/null
mkdir -p $M
cat > /tmp/t.py <<'P'
import hashlib, os, pickle, random, stat, struct, sys
what, mnt, seed, blk = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]) << 10
r = random.Random(seed)

def make():
    dirs, files = [mnt], []
    for i in range(1500):
        d = r.choice(dirs)
        n = os.path.join(d, f"{i}" + "n" * r.randrange(1, 90))
        k = r.random()
        if k < 0.05 and len(dirs) < 60:
            os.mkdir(n)
            dirs.append(n)
        elif k < 0.12:
            os.symlink("t" * r.choice([5, 60, 1000, 3000]), n)
        elif k < 0.17 and files:
            os.link(r.choice(files), n)
        elif k < 0.2:
            os.mkfifo(n)
        else:
            with open(n, "wb") as f:
                f.write(r.randbytes(r.choice([0, 9, 100, 5000, 70000])))
                if r.random() < 0.1:
                    f.seek(3 * blk, 1)
                    f.write(b"end")
            files.append(n)
            if r.random() < 0.2:
                os.setxattr(n, "user.a", r.randbytes(r.choice([5, 900, 9000])))
            os.chmod(n, r.choice([0o600, 0o644, 0o4755]))

def look():
    """What is in each file, by its number, and its names"""
    have, names = {}, {}
    for d, sub, fs in os.walk(mnt):
        links = [x for x in sub if os.path.islink(os.path.join(d, x))]
        for n in [d] + [os.path.join(d, x) for x in fs + links]:
            s = os.lstat(n)
            names.setdefault(s.st_ino, []).append(n)
            c, x, size, mtime = b"", [], s.st_size, s.st_mtime_ns
            if stat.S_ISREG(s.st_mode):
                with open(n, "rb") as f:
                    c = hashlib.sha256(f.read()).digest()
            elif stat.S_ISLNK(s.st_mode):
                c = os.readlink(n)
            elif stat.S_ISDIR(s.st_mode):
                size = mtime = 0
            if stat.S_ISREG(s.st_mode) or stat.S_ISDIR(s.st_mode):
                x = [(a, os.getxattr(n, a)) for a in sorted(os.listxattr(n))]
            have[s.st_ino] = (s.st_mode, s.st_uid, size, mtime, c, x)
            if not stat.S_ISDIR(s.st_mode):
                links_of[s.st_ino] = s.st_nlink
    return have, names

def spoil(dev):
    f = open(dev, "r+b", buffering=0)
    l, pos = [], 0
    while True:
        b = f.read(blk)
        if len(b) < blk:
            break
        if b[:4] == b"AV5D" and \
                struct.unpack_from("<Q", b, 24)[0] & (1 << 52) - 1 == pos:
            l.append(pos)
        pos += 1
    n = min([1, 2, 5, len(l)][seed % 4], len(l))
    for p in r.sample(l, n):
        at = p * blk + r.randrange(blk // 512) * 512
        how = r.randrange(3)
        if how == 0:            # one bit
            f.seek(at)
            b = bytearray(f.read(512))
            b[r.randrange(512)] ^= 1 << r.randrange(8)
            f.seek(at)
            f.write(b)
        elif how == 1:          # a sector
            f.seek(at)
            f.write(r.randbytes(512))
        else:                   # all
            f.seek(p * blk)
            f.write(bytes(blk))
    os.fsync(f.fileno())
    print(f"{n} of {len(l)} folder blocks are damaged")

links_of = {}
if what == "make":
    make()
elif what == "save":
    with open("/tmp/state", "wb") as f:
        pickle.dump(look(), f)
elif what == "spoil":
    spoil(sys.argv[5])
else:
    with open("/tmp/state", "rb") as f:
        old, oldnames = pickle.load(f)
    new, names = look()
    bad = 0
    for i in old:
        if new.get(i) != old[i]:
            print(f"file {i}, {oldnames[i][0][:60]}:",
                  "is lost" if i not in new else "is different")
            bad += 1
    for i, n in links_of.items():
        if len(names[i]) != n:
            print(f"file {i}: {n} links, but {len(names[i])} names")
            bad += 1
    top = mnt + "/lost+found"
    more = [i for i in new if i not in old and names[i] != [top]]
    if more:
        print("files that were not there before:", more)
    lost = len(os.listdir(top)) if os.path.isdir(top) else 0
    print(f"{len(old)} files, {lost} in lost+found, {bad} wrong")
    sys.exit(bad > 0 or len(more) > 0)
P
bad=0 repaired=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }
one() {	# block size in KiB, seed
	local rc
	echo "== $1 KiB, $2"
	mkfs_advfs -F -x v5 -b "$1"k -l 32m $DEV > /dev/null 2>&1 || { fail mkfs; return; }
	mount -t advfs -o experimental $DEV $M || { fail mount; return; }
	python3 /tmp/t.py make $M "$2" "$1" || fail make
	sync
	python3 /tmp/t.py save $M "$2" "$1" || fail save
	umount $M || { fail umount; return; }
	fsck_advfs -n $DEV > /tmp/o || { tail -n 5 /tmp/o; fail "not clean before"; }
	python3 /tmp/t.py spoil $M "$2" "$1" $DEV || fail spoil
	fsck_advfs -y $DEV > /tmp/o; rc=$?
	tail -n 1 /tmp/o
	if [ $rc != 1 ]; then
		grep ERR /tmp/o | head -n 5
		fail "fsck_advfs -y exits with $rc"
		return
	fi
	fsck_advfs -n $DEV > /tmp/o || { tail -n 5 /tmp/o; fail "not clean after"; }
	mount -t advfs -o experimental $DEV $M || { fail "mount after"; return; }
	python3 /tmp/t.py compare $M "$2" "$1" || fail compare
	repaired=$((repaired + 1))
	# What was repaired can be changed again
	mkdir -p $M/lost+found/new/dir &&
		echo x > $M/lost+found/new/dir/file || fail write
	[ "$2" -lt 4 ] || find $M -mindepth 1 -delete || fail delete
	umount $M || fail "umount after"
	fsck_advfs -n $DEV > /tmp/o || { tail -n 5 /tmp/o; fail "not clean at the end"; }
}
for seed in 1 2 3 4 5 6 7 8; do
	for bs in 4 16 64; do
		one $bs $seed
	done
done
echo "$repaired repaired, $bad failures"
[ $bad = 0 ]
