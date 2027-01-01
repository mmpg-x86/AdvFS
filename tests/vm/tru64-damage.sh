#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Damaged volumes of Tru64: whatever is in them, reading them must not harm the
# kernel. Takes the images in $ADVFS_TEST_IMAGES, changes random bytes of the
# metadata, reads all files, and writes to them where that is possible. For
# scripts/qemu-xfstests.sh:
#   ADVFS_TEST_IMAGES=<dir> scripts/qemu-xfstests.sh <bzImage> <advfs.ko> \
#       tests/vm/tru64-damage.sh
# A kernel with KASAN sees the most. TRU64_SEED starts another series.
set -u
D=/dev/vda M=/mnt/test
umount $M 2>/dev/null
ls /images/*.img > /dev/null || exit 77
cat > /tmp/damage.py <<'P'
import glob, os, random, re, struct, subprocess, sys, time
DISK, MNT = sys.argv[1:3]
end = time.time() + int(sys.argv[3])
seed = int(sys.argv[4])
PG = 8192

def quiet(*cmd):
    try:
        return subprocess.run(cmd, stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, timeout=20).returncode == 0
    except subprocess.TimeoutExpired:
        return True

def read_all():
    late = time.time() + 30
    for top, dirs, files in os.walk(MNT, onerror=lambda e: None):
        if time.time() > late:
            print("stopped in", top[:200], len(top), dirs[:9], files[:9])
            return
        for name in files[:200]:
            path = os.path.join(top, name)
            try:
                st = os.lstat(path)
                for key in os.listxattr(path, follow_symlinks=False):
                    os.getxattr(path, key, follow_symlinks=False)
                if (st.st_mode & 0o170000) == 0o120000:
                    os.readlink(path)
                if (st.st_mode & 0o170000) != 0o100000:
                    continue
                with open(path, "rb") as f:
                    f.read(1 << 20)
                    f.seek(max(0, st.st_size - 70000))
                    f.read(70000)
                    try:
                        os.lseek(f.fileno(), 0, os.SEEK_HOLE)
                    except OSError:
                        pass
            except OSError:
                pass

def write_some(rnd):
    late = time.time() + 10
    for top, dirs, files in os.walk(MNT, onerror=lambda e: None):
        for name in files[:200]:
            if time.time() > late:
                return
            path = os.path.join(top, name)
            try:
                if (os.lstat(path).st_mode & 0o170000) != 0o100000:
                    continue
                os.utime(path, (rnd.randrange(1 << 30), 5))
                os.chmod(path, 0o600 + rnd.randrange(0o200))
            except OSError:
                pass
            try:
                with open(path, "r+b", buffering=0) as f:
                    size = os.fstat(f.fileno()).st_size
                    f.seek(rnd.randrange(size + 1))
                    f.write(rnd.randbytes(rnd.randrange(1, 20000)))
                    if not rnd.randrange(8):
                        os.fsync(f.fileno())
            except OSError:
                pass

def log_pages(data):
    """LSN and offset of the pages of the log, the oldest first"""
    found = []
    for at in range(0, len(data) - PG + 1, 512):
        lsn, kind = struct.unpack_from("<II", data, at)
        if kind == 3 and lsn and data[at + 4:at + 16] == data[at + PG - 12:at + PG]:
            found.append((lsn, at))
    return sorted(found)

def rewind(data, log):
    """Let the recovery start at the oldest page, not only for the last changes"""
    if not log:
        return []
    at = log[-1][1] + 32
    end = at + 2022 * 4
    while at + 92 <= end:
        lsn, = struct.unpack_from("<I", data, at + 4)
        words, = struct.unpack_from("<I", data, at + 32)
        if not lsn:
            return [(at + 68, struct.pack("<HHI", 0, 0, log[0][0]))]
        if words <= 12:
            break
        at += words * 4
    return []

def main():
    n = mounts = written = 0
    images = [i for i in sorted(glob.glob("/images/*.img"))
              if not i.endswith(".2.img")]
    # Loading an image takes long on a debug kernel: rather a few of them for
    # some time each, in another order for every seed
    random.Random(seed).shuffle(images)
    each = max(20, (end - time.time()) / len(images))
    for image in images:
        if n and time.time() >= end:
            break
        volumes = ""
        if image.endswith(".1.img"):
            with open(image[:-6] + ".2.img", "rb") as f, open("/dev/vdb", "wb") as g:
                g.write(f.read())
            volumes = ",volumes=/dev/vdb"
        with open(image, "rb") as f:
            data = f.read()
        with open(DISK, "wb") as f:
            f.write(data)
        # Pages that look like metadata: lots of zeros, but not only
        meta = [p for p in range(2, len(data) // PG)
                if PG // 3 < data.count(0, p * PG, (p + 1) * PG) < PG]
        names = {m.decode() for m in re.findall(rb"\0([a-z0-9]{3,12})\0{20}", data)}
        log = log_pages(data)
        start_early = rewind(data, log)
        stop = time.time() + each
        while time.time() < stop:
            rnd = random.Random(seed + n)
            n += 1
            changed = start_early[:] if rnd.random() < 0.5 else []
            in_log = log and rnd.random() < 0.4
            for _ in range(rnd.choice((1, 1, 3, 10, 50))):
                page = rnd.choice(log)[1] if in_log else rnd.choice(meta) * PG
                words = [i for i in range(0, PG, 4) if data[page + i:page + i + 4] != b"\0" * 4]
                at = page + (rnd.choice(words) if rnd.random() < 0.8 else rnd.randrange(0, PG, 4))
                old, = struct.unpack_from("<I", data, at)
                new = rnd.choice((0, 1, 0xffffffff, 0xfffffffe, 0x7fffffff, 0xffff,
                                  old ^ (1 << rnd.randrange(32)), old + 1, old - 1,
                                  old * 2, rnd.randrange(1 << 32), rnd.randrange(1 << 16)))
                changed.append((at, struct.pack("<I", new & 0xffffffff)))
            with open(DISK, "r+b") as f:
                for at, new in changed:
                    f.seek(at)
                    f.write(new)
            before = written
            for name in rnd.sample(sorted(names), min(2, len(names))) + [None]:
                opt = ("norecovery" if rnd.random() < 0.3 else "ro") + volumes
                opt += ",fileset=" + name if name else ""
                which = ",fileset=" + name if name else ""
                how = rnd.random()
                writable = how < 0.3 and quiet("mount", "-w", "-t", "advfs", "-o",
                    "tru64_write" + which, DISK, MNT)
                # Or read-only first, and writable with files in memory
                if 0.3 <= how < 0.45 and quiet("mount", "-r", "-t", "advfs", "-o", "ro" + which, DISK, MNT):
                    read_all()
                    writable = quiet("mount", "-o", "remount,rw,tru64_write", MNT)
                    if not writable:
                        read_all()
                        if not quiet("umount", MNT):
                            sys.exit("cannot unmount")
                if writable:
                    written += 1
                    read_all()
                    write_some(rnd)
                    quiet("sync")
                    if not quiet("umount", MNT):
                        sys.exit("cannot unmount")
                if not quiet("mount", "-t", "advfs", "-o", opt, DISK, MNT):
                    continue
                mounts += 1
                start = time.time()
                read_all()
                if time.time() - start > 25:
                    print("%s, seed %d: a lot to read" % (image, seed + n - 1))
                try:
                    os.statvfs(MNT)
                except OSError:
                    pass
                if not quiet("umount", MNT):
                    sys.exit("cannot unmount")
            with open(DISK, "r+b") as f:
                for at, new in changed:
                    f.seek(at)
                    f.write(data[at:at + len(new)])
                if written > before:
                    f.seek(0)
                    f.write(data)
    print("%d damaged images, %d mounts, %d of them for writing" %
          (n, mounts + written, written))
    sys.exit(mounts == 0)

main()
P
seed=${TRU64_SEED:-$((RANDOM * 32768 + RANDOM))}
echo "seed $seed"
python3 /tmp/damage.py $D $M "${TRU64_SECONDS:-120}" $seed
