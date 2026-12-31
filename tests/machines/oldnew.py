#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""oldnew.py -- volumes of one build have to work with every later one

oldnew.py make <v4|v5> <name of the build> <folder>
    Volumes that this build writes: unmounted, left by a crash, and with two disks and a crash.
oldnew.py check <v4|v5> <folder>
    Each is read on a disk that cannot be written to, then mounted for writing (which replays
    the log), compared, changed, crashed, compared, and checked with fsck_advfs.

Runs in a VM, from tests/vm/machine-oldnew.sh. scripts/machines/oldnew.sh keeps the volumes of
all builds. tests/old-volumes has a few of version 4 for good, which this does not replace.
"""
import fcntl, glob, hashlib, lzma, os, random, struct, subprocess, sys, time

M, VDA, VDB, MIB = "/mnt/test", "/dev/vda", "/dev/vdb", 1 << 20
SIZE = {VDA: 96, VDB: 64}
MODE, FORMAT = sys.argv[1:3]
OPT = "usrquota,grpquota" + (",prjquota,experimental" if FORMAT == "v5" else "")
FSSTRESS = "/xfstests/ltp/fsstress"
bad = 0

def run(*cmd, ok=True):
    p = subprocess.run(cmd, capture_output=True, text=True, errors="replace", stdin=subprocess.DEVNULL)
    if ok and p.returncode:
        raise RuntimeError(f"{' '.join(cmd)}: exit {p.returncode}\n{(p.stdout + p.stderr)[-1500:]}")
    return p

def listing():
    r = run("python3", "/images/list.py", M)
    return {l.split("|")[0]: l for l in r.stdout.splitlines()}

def mount(devs, *more):
    o = ",".join([OPT] + ([f"volumes={devs[1]}"] if len(devs) > 1 else []) + list(more))
    run("dmesg", "-C")
    p = run("mount", "-t", "advfs", "-o", o, devs[0], M, ok=False)
    if p.returncode:
        raise RuntimeError(f"no mount with {o}: {p.stderr}\n{run('dmesg').stdout[-1500:]}")
    line = [l for l in open("/proc/mounts") if f" {M} " in l][-1]
    if "ro" not in more and " rw" not in line:
        raise RuntimeError("mounted read-only\n" + run("dmesg").stdout[-1500:])

def shutdown():
    fd = os.open(M, os.O_RDONLY)
    fcntl.ioctl(fd, 0x8004587D, struct.pack("I", 2))
    os.close(fd)
    run("umount", M)

def sha(devs):
    h = hashlib.sha1()
    for d in devs:
        with open(d, "rb") as f:
            while b := f.read(MIB):
                h.update(b)
    return h.hexdigest()

def new():
    for d in (VDA, VDB):
        run("dd", "if=/dev/zero", f"of={d}", "bs=1M", f"count={SIZE[d]}", "conv=fsync")
        run("dmsetup", "remove", "o" + d[-1], ok=False)
        run("dmsetup", "create", "o" + d[-1], "--table", f"0 {SIZE[d] * 2048} linear {d} 0")
    return ["/dev/mapper/oa", "/dev/mapper/ob"]

def mkfs(dev):
    if FORMAT == "v5":
        run("/opt/advfs/mkfs_advfs", "-F", "-x", "v5", "-b", "4k", dev)
    else:
        run("/opt/advfs/mkfs_advfs", "-F", "-s", f"{SIZE[VDA]}m", "-d", "compat", "-f", "default", dev)

def make(build, out):
    rnd = random.Random(build)
    for kind in ("clean", "crash", "two"):
        devs = new()
        mkfs(devs[0])
        mount(devs[:1])
        if kind == "two":
            fd = os.open(M, os.O_RDONLY)
            fcntl.ioctl(fd, 1 << 30 | 264 << 16 | ord("A") << 8 | 1, struct.pack("256sII", devs[1].encode(), 0, 0))
            os.close(fd)
        else:
            devs = devs[:1]
        run("python3", "/images/fill.py", M, "base")
        os.makedirs(f"{M}/s")
        run(FSSTRESS, "-d", f"{M}/s", "-p", "4", "-n", "400", "-s", str(rnd.randrange(1 << 30)))
        os.sync()
        if kind != "clean":     # what is only in the log
            run("python3", "/images/fill.py", M, "more")
            os.sync()
        want = "\n".join(listing().values()) + "\n"
        if kind == "clean":
            run("umount", M)
            mount(devs)         # reading can change times
            want = "\n".join(listing().values()) + "\n"
            run("umount", M)
        else:
            shutdown()
        base = f"{out}/{FORMAT}-{build}.{kind}"
        open(base + ".list", "w").write(want)
        for i, d in enumerate(devs):
            with open(d, "rb") as f, lzma.open(f"{base}.{i + 1}.img.xz", "wb", preset=1) as o:
                while b := f.read(MIB):
                    o.write(b)
        print(f"made {base}: {len(want.splitlines())} files", flush=True)

def change():
    """New files, longer files, and files that go. Returns what must be there, and what not"""
    want, gone = {}, []
    old = [f"{top}/{f}" for top, _, fs in os.walk(M) for f in fs
           if os.path.isfile(f"{top}/{f}") and not os.path.islink(f"{top}/{f}")]
    old = [p for p in sorted(old) if os.stat(p).st_nlink == 1 and os.path.getsize(p) < 4 * MIB]
    random.Random(1).shuffle(old)
    for p in old[:20]:
        try:
            b = open(p, "rb").read()
            with open(p, "r+b") as f:
                f.seek(len(b) // 2)
                f.write(b"changed")
                f.seek(max(len(b), len(b) // 2 + 7))
                f.write(b"end" * 3000)
        except PermissionError:     # chattr +i or +a from fsstress
            continue
        n = len(b) // 2
        want[p] = b[:n] + b"changed" + b[n + 7:] + b"end" * 3000
    for p in old[20:40]:
        try:
            os.unlink(p)
            gone.append(p)
        except PermissionError:
            pass
    os.makedirs(f"{M}/new")
    for i in range(100):
        want[f"{M}/new/{i}"] = b = b"new %d " % i * (i * 100)
        open(f"{M}/new/{i}", "wb").write(b)
    return want, gone

def compare(a, b, but=()):
    d = [k for k in sorted(set(a) | set(b)) if a.get(k) != b.get(k) and not k.startswith(tuple(but) or ("//",))]
    if d:
        raise RuntimeError(f"{len(d)} files are different:\n" +
                           "\n".join(f"  was {a.get(k)}\n  is  {b.get(k)}"[:500] for k in d[:4]))

def check(base):
    want = {l.split("|")[0]: l for l in open(base + ".list").read().splitlines()}
    imgs = sorted(glob.glob(base + ".*.img.xz"))
    def put():
        devs = new()[:len(imgs)]
        for d, i in zip(devs, imgs):
            with lzma.open(i) as f, open(d, "wb") as o:
                while b := f.read(MIB):
                    o.write(b)
                os.fsync(o.fileno())
        return devs
    devs = put()
    was = sha(devs)
    if base.endswith("clean"):
        p = run("/opt/advfs/fsck_advfs", "-n", *devs, ok=False)
        if p.returncode:
            raise RuntimeError("fsck_advfs before: " + p.stdout[-1500:])
        run("blockdev", "--setro", *devs)
        mount(devs, "ro")
        compare(want, listing())
        run("umount", M)
        run("blockdev", "--setrw", *devs)
        if sha(devs) != was:
            raise RuntimeError("reading has written to the volume")
    mount(devs)
    compare(want, listing())
    run("umount", M)
    mount(devs)
    wrote, gone = change()
    os.sync()
    now = listing()
    shutdown()
    mount(devs)
    compare(now, listing())
    for p, b in wrote.items():
        if open(p, "rb").read() != b:
            raise RuntimeError(f"{p} has other contents after the crash")
    for p in gone:
        if os.path.lexists(p):
            raise RuntimeError(f"{p} is there again after the crash")
    run("umount", M)
    p = run("/opt/advfs/fsck_advfs", "-n", *devs, ok=False)
    if p.returncode:
        raise RuntimeError("fsck_advfs afterwards: " + p.stdout[-1500:])

run("umount", M, ok=False)
if MODE == "make":
    make(sys.argv[3], sys.argv[4])
else:
    bases = sorted(p[:-5] for p in glob.glob(f"{sys.argv[3]}/{FORMAT}-*.list"))
    for b in bases:
        began = time.time()
        try:
            check(b)
            print(f"ok   {os.path.basename(b)}, {time.time() - began:.0f} s", flush=True)
        except (RuntimeError, OSError) as e:
            bad += 1
            print(f"FAIL: {os.path.basename(b)}: {e}", flush=True)
            run("umount", M, ok=False)
    print(f"{len(bases)} volumes, {bad} bad")
sys.exit(bool(bad))
