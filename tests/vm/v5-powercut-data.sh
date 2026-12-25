#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Record what the module writes to volumes of version 5 while the contents of
# files change. The drive is full of another pattern before. On the host,
# tests/vm/v5-powercut.py then cuts the power at any of these writes, and
# looks whether a file has lost what was synced, or shows what is not its own:
#   scripts/qemu-xfstests.sh -o <dir> <bzImage> <advfs.ko> tests/vm/v5-powercut-data.sh
#   tests/vm/v5-powercut.py <dir>/tests-vm-v5-powercut-data.sh/run-*
# test images: tests/vm
set -u
M=/mnt/test SIZE=128
umount $M 2>/dev/null
mkdir -p $M
cat > /tmp/ops.py <<'P'
"""Every 64 bytes that are written say which file they are for, which write it
was, and where in the file they belong"""
import ctypes, mmap, os, pickle, random, struct, subprocess, sys, time
mnt, seed, count, out = sys.argv[1:]
U = 64
libc = ctypes.CDLL(None, use_errno=True)
r = random.Random(int(seed))
blk = os.statvfs(mnt).f_bsize
ops, marks = [], []         # marks: how many operations were done
names, size, nwrite = {}, {}, 0
root = os.open(mnt, os.O_RDONLY)
MAX = max(384 << 10, 6 * blk)

def path(n):
    return os.path.join(mnt, n)
def mark():
    marks.append(len(ops))
    subprocess.run(["dmsetup", "message", "w", "0", "mark", f"m{len(marks)}"],
                   check=True)
def text(k, w, off, n):
    return b"".join(struct.pack("<IIQ", k, w, i) * 4
                    for i in range(off // U, (off + n) // U))
def fallocate(fd, mode, off, n):
    if libc.fallocate(fd, mode, ctypes.c_long(off), ctypes.c_long(n)):
        e = ctypes.get_errno()
        raise OSError(e, os.strerror(e))
def place(k, any=False):
    """Part of a file, often whole blocks"""
    al = r.choice([U, 512, 4096, blk, blk])
    top = size[k] + (MAX // 4 if any or r.random() < 0.5 else 0)
    off = r.randrange(max(1, min(top, MAX - al) // al + 1)) * al
    n = r.choice([1, 1, 2, 3, 8, 24]) * al
    return off, min(n, MAX)
def write(fd, k, off, n, direct=False):
    global nwrite
    nwrite += 1
    data = text(k, nwrite, off, n)
    # What a cut can leave of it counts from here on
    ops.append(("write", k, off, n, nwrite))
    if direct:
        m = mmap.mmap(-1, n)
        m.write(data)
        done = os.pwritev(fd, [m], off)
    else:
        done = os.pwrite(fd, data, off)
    if done != n:
        sys.exit(f"short write: {done} of {n}")
    size[k] = max(size[k], off + n)
def sync(fd, k):
    if r.random() < 0.5:
        os.fsync(fd)
    else:
        os.fdatasync(fd)
    ops.append(("fsync", k))
    mark()
def new(n):
    k = len(size) + 1
    size[k] = 0
    ops.append(("name", n, k))
    names[n] = k
    return k, os.open(path(n), os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o644)

def reuse():
    """The blocks of a deleted file go to one that is not synced"""
    a, b, c = (f"{x}{len(ops)}" for x in "xyz")
    n = r.choice([1, 2, 5]) * blk
    k, fd = new(a)
    write(fd, k, 0, n)
    sync(fd, k)
    os.close(fd)
    ops.append(("name", a, 0))
    del names[a]
    os.unlink(path(a))
    os.sync()
    ops.append(("sync",))
    mark()
    k, fd = new(b)
    write(fd, k, 0, n)
    libc.sync_file_range(fd, ctypes.c_long(0), ctypes.c_long(0), 7)
    k2, fd2 = new(c)
    write(fd2, k2, 0, U)
    sync(fd2, k2)
    os.close(fd2)
    os.close(fd)

def folder(n):
    """Many small files in a folder that is deleted with them"""
    d = f"d{len(ops)}"
    ops.append(("name", d, "dir"))
    os.mkdir(path(d))
    l = [f"{d}/{i:04}" + "x" * r.randrange(60) for i in range(n)]
    for i, x in enumerate(l):
        k, fd = new(x)
        if i % 16 == 0:
            write(fd, k, 0, U * r.randrange(1, 100))
        os.close(fd)
    os.sync()
    ops.append(("sync",))
    mark()
    r.shuffle(l)
    for i, x in enumerate(l):
        ops.append(("name", x, 0))
        del names[x]
        os.unlink(path(x))
        if i % 200 == 199:
            os.fsync(root)
            ops.append(("root",))
            mark()
    ops.append(("name", d, 0))
    os.rmdir(path(d))

def step():
    x = r.random()
    old = r.choice(sorted(names)) if names else None
    if x < 0.015:
        return reuse()
    if x < 0.10 and len(names) < 24 or old is None:
        n = f"f{len(size)}"
        k, fd = new(n)
        for i in range(r.randrange(3)):
            write(fd, k, *place(k))
        if r.random() < 0.3:
            sync(fd, k)
        return os.close(fd)
    if x < 0.14 and len(names) > 6:
        ops.append(("name", old, 0))
        del names[old]
        return os.unlink(path(old))
    if x < 0.20:
        # A new version of a file, as programs save it
        k, fd = new(f"t{len(size)}")
        n = f"t{len(size) - 1}"
        write(fd, k, 0, max(U, r.randrange(size[names[old]] // U + 1) * U))
        if r.random() < 0.7:
            sync(fd, k)
        os.close(fd)
        ops.append(("rename", n, old, k))
        del names[n]
        names[old] = k
        return os.rename(path(n), path(old))
    if x < 0.21:
        os.sync()
        ops.append(("sync",))
        return mark()
    if x < 0.22:
        os.fsync(root)
        ops.append(("root",))
        return mark()
    if x < 0.225:
        return time.sleep(1.5)
    k = names[old]
    fd = os.open(path(old), os.O_RDWR)
    if x < 0.55:
        write(fd, k, *place(k))
        if r.random() < 0.2:
            libc.sync_file_range(fd, ctypes.c_long(0), ctypes.c_long(0), 7)
    elif x < 0.67:
        n = r.choice([1, 1, 2, 5]) * blk
        f2 = os.open(path(old), os.O_RDWR | os.O_DIRECT)
        write(f2, k, r.randrange((min(size[k], MAX) + blk) // blk) * blk, n, True)
        os.close(f2)
    elif x < 0.73:
        n = r.choice([0, size[k] // 2, size[k], size[k] + blk, r.randrange(MAX)])
        n = n // U * U
        ops.append(("size", k, n))
        size[k] = n
        os.ftruncate(fd, n)
    elif x < 0.77:
        off, n = place(k, True)
        keep = r.randrange(2)
        fallocate(fd, keep, off, n)
        if not keep and off + n > size[k]:
            ops.append(("size", k, off + n))
            size[k] = off + n
    elif x < 0.83:
        off, n = place(k)
        ops.append(("zero", k, off, n))
        # A hole, or zeros
        fallocate(fd, r.choice([3, 0x11]), off, n)
    else:
        sync(fd, k)
    os.close(fd)

os.fsync(root)
ops.append(("sync",))
mark()
for i in range(int(count)):
    step()
folder(1200)
for i in range(60):
    step()
bad = 0
for n, k in sorted(names.items()):
    if os.stat(path(n)).st_size != size[k]:
        bad = f"{n}: {os.stat(path(n)).st_size} bytes, and not {size[k]}"
pickle.dump((ops, marks), open(out, "wb"))
print(f"{len(ops)} operations, {len(marks)} marks, {nwrite} writes, "
      f"{len(names)} files")
sys.exit(bad or 0)
P
sed -n '/^cat > .tmp.save.py/,/^P$/p' /images/v5-powercut.sh | sed '1d;$d' > /tmp/save.py
[ -s /tmp/save.py ] || { echo "Not run: no save.py in v5-powercut.sh"; exit 0; }
bad=0
run() {	# block size, seed, size of the log, operations
	local d=/out/run-$1-$2 dev=/dev/vda
	mkdir -p "$d"
	python3 -c "
import sys
b = b'old contents of the drive, 64 B, not for the eyes of any file...'
assert len(b) == 64
for i in range($SIZE): sys.stdout.buffer.write(b * 16384)" |
	    dd of=$dev bs=1M iflag=fullblock conv=fsync 2>/dev/null
	# That is not to be lost to a discard
	mkfs_advfs -F -K -x v5 -b "$1"k -l "$3" -s ${SIZE}m $dev > "$d/mkfs" 2>&1 || {
		cat "$d/mkfs"; return 1; }
	sync
	dd if=$dev bs=1M count=$SIZE iflag=direct 2>/dev/null | gzip -1 > "$d/vol.gz"
	dmsetup create w --table "0 $((SIZE * 2048)) log-writes $dev /dev/vdc" || return 1
	mount -t advfs -o experimental /dev/mapper/w $M || {
		dmesg | tail -n 3; dmsetup remove w; return 1; }
	python3 /tmp/ops.py $M "$2" "$4" "$d/ops"
	local rc=$?
	umount $M && dmsetup remove w || return 1
	python3 /tmp/save.py /dev/vdc "$d/writes" || return 1
	return $rc
}
for seed in 1 2 3; do
	run 4 $seed 2m 1500 || bad=1
	run 16 $seed 8m 1500 || bad=1
	run 64 $seed 32m 1000 || bad=1
done
[ $bad = 0 ]
