#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""load.py -- work on a filesystem, lose the power, and check that nothing is lost

load.py cuts <format> <seconds> <seed>
    Rounds on disks in memory (null_blk) that have a write cache. When the power fails the
    cache is lost. The volumes are used for 25 rounds, then there are new ones. Files that
    nobody has synced must be gone after some of the cuts, or the cuts are no cuts.
load.py soak <format> <seconds> <seed> <device> <ledger>
    One boot of a volume that is used for weeks, on a real drive. First everything that was
    safe before the last boot has to be there, and fsck_advfs must find nothing. Then there
    is work, until the machine resets itself without a sync, or unmounts. The ledger is a
    folder that is kept outside of the guest.

The format is v4 (ours) or v5. In each round fsstress runs beside programs that know what
they wrote, with quotas, while volumes are added and removed, the filesystem is frozen and
memory is taken away. Runs in a VM, from tests/vm/machine-load.sh. At the first problem it
ends with status 1, and what is needed to look at it is in /out.
"""
import errno, fcntl, functools, itertools, mmap, os, random, re, shutil, signal, struct, subprocess, sys, time, traceback
try:
    import stale
except ImportError:
    stale = None
    print("no stale.py: nobody looks for the old contents of other files", flush=True)
MODE, FORMAT, SECS, SEED = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
V5 = FORMAT == "v5"
M, CFG = "/mnt/test", "/sys/kernel/config/nullb"
LED = sys.argv[6] if MODE == "soak" else "/tmp/ledger"
FSSTRESS = "/xfstests/ltp/fsstress"
# AIM in the environment: short rounds on slow disks, and each ends with a power cut while a
# range is zeroed, for a closer look at that
AIM = bool(stale and os.environ.get("AIM"))
NVOL, WRITERS, RANGES = 4, 1 if AIM else 4, 2 * bool(stale) * (1 + AIM)
rnd = random.Random(SEED)
count = {}

def out(*a):
    print(f"[{time.monotonic():.0f}]", *a, flush=True)

def tally(what):
    count[what] = count.get(what, 0) + 1

class Bad(Exception):
    pass

def run(*cmd, ok=(0,), quiet=True):
    p = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    if p.returncode not in ok:
        raise Bad(f"{' '.join(cmd)}: exit {p.returncode}\n" +
                  "\n".join((p.stdout + p.stderr).splitlines()[:40]))
    return p.stdout

# ---- disks with a write cache that is lost

def put(path, v):
    with open(path, "w") as f:
        f.write(str(v))

def power(i, on):
    put(f"{CFG}/nullb{i}/power", int(on))

# The filesystem must not be on null_blk itself. When its power goes, the kernel takes the
# disk away, which syncs the filesystem first, and nothing would be lost. So there is a
# device-mapper disk above it, which first fails everything.

SIZE = {}

def table(i, kind):
    # Not the target "error": a flush that has no data succeeds there, and an fsync() after
    # the cut would say that what is lost is safe
    return f"0 {SIZE[i] << 11} " + (f"linear /dev/nullb{i} 0" if kind == "linear" else
        f"flakey /dev/nullb{i} 0 0 3600 2 error_reads error_writes")

def connect(i):
    power(i, 1)
    if not os.path.exists(f"/dev/mapper/d{i}"):
        # Fixed numbers, because the kernel shows the name dm-N
        run("dmsetup", "create", f"d{i}", "--major", DM_MAJOR, "--minor", str(i),
            "--table", table(i, "linear"))

def fail_all():
    """From here on nothing reaches the disks. What was not flushed is lost in off()."""
    for i in range(NVOL):       # volume 1 has the log, and goes first
        run("dmsetup", "suspend", "--noflush", "--nolockfs", f"d{i}")
        run("dmsetup", "load", f"d{i}", "--table", table(i, "fail"))
        run("dmsetup", "resume", f"d{i}")

def off(i):
    if os.path.exists(f"/dev/mapper/d{i}"):
        run("dmsetup", "remove", "--retry", f"d{i}")
    power(i, 0)

def cache_check():
    """A cut must lose what was written to the disk, but not what was flushed"""
    dev = f"/dev/mapper/d{NVOL - 1}"
    old, new = b"o" * 4096, b"n" * 4096
    for data, flags in ((old, os.O_SYNC), (new, 0)):
        buf = mmap.mmap(-1, 4096)
        buf.write(data)
        fd = os.open(dev, os.O_WRONLY | os.O_DIRECT | flags)
        os.pwrite(fd, buf, 8192)
        if data is old:
            os.fsync(fd)
            os.close(fd)
    # Closing it would flush
    fail_all()
    try:
        os.fsync(fd)
        raise Bad("the test is wrong: fsync() of a disk succeeds after a cut")
    except OSError:
        pass
    os.close(fd)
    for i in range(NVOL):
        off(i)
        connect(i)
    with open(dev, "rb") as f:
        f.seek(8192)
        got = f.read(4096)
    if got != old:
        raise Bad(f"the test is wrong: after a cut the disk has {got[:8]}, not the flushed data")

MBPS = 0        # 0: as fast as it can be

def new_disk(i, mib):
    d = f"{CFG}/nullb{i}"
    if os.path.isdir(d):
        off(i)
        os.rmdir(d)
    os.mkdir(d)
    for k, v in (("size", mib), ("blocksize", 4096), ("memory_backed", 1),
                 ("cache_size", rnd.choice((8, 32, 128))), ("discard", int(not MBPS)),
                 ("irqmode", 1), ("submit_queues", 4),
                 # A request that is larger than the limit allows in 20 ms waits forever,
                 # and fstrim makes such ones
                 ("max_sectors", 512), ("mbps", MBPS)):
        put(f"{d}/{k}", v)
    SIZE[i] = mib
    connect(i)

DM_MAJOR = next((l.split()[0] for l in open("/proc/devices") if l.endswith(" device-mapper\n")), "")
DEV = {i: f"/dev/dm-{i}" for i in range(NVOL)}

# ---- the filesystem

QUOTA = "usrquota,grpquota" + (",prjquota" if V5 else "")

LAST = []       # the volumes of version 4 when it was last used

def mount():
    """Version 5 gets all disks, and does not use those that are no volume. Version 4 wants
    exactly those that are. When a volume was just added or removed, nobody knows."""
    others = [DEV[i] for i in range(1, NVOL)]
    if V5:
        run("mount", "-t", "advfs", "-o", f"{QUOTA},experimental,volumes=" + ":".join(others),
            DEV[0], M)
        return
    sets = [c for n in range(NVOL) for c in itertools.combinations(others, n)]
    sets.sort(key=lambda c: len(set(c) ^ set(LAST)))
    first = None
    for c in sets:
        try:
            run("mount", "-t", "advfs", "-o", QUOTA + (",volumes=" + ":".join(c) if c else ""),
                DEV[0], M)
        except Bad as e:
            first = first or Bad(f"{e}\n" + run("dmesg"))
            continue
        if first:
            run("dmesg", "-c")
            tally("mounts with other volumes")
        return
    raise first

def members():
    line = next(l for l in open("/proc/mounts") if f" {M} " in l)
    m = re.search(r"volumes=([^ ,]*)", line)
    vols = [DEV[0]]
    for m in re.finditer(r"volumes=([^ ,]*)", line):
        # Version 4 shows names without a folder
        vols += [os.path.join("/dev", d)
                 for d in m.group(1).replace("\\072", ":").split(":") if d]
    return vols

def umount():
    for i in range(100):
        p = subprocess.run(["umount", M], capture_output=True, text=True)
        if p.returncode == 0:
            return
        time.sleep(0.2)
    raise Bad("umount: " + p.stderr)

def vol_ioctl(nr, path, vd):
    fd = os.open(M, os.O_RDONLY)
    try:
        fcntl.ioctl(fd, 1 << 30 | 264 << 16 | ord("A") << 8 | nr,
                    struct.pack("256sII", path.encode(), vd, 0))
        return 0
    except OSError as e:
        return e.errno
    finally:
        os.close(fd)

LOST = re.compile(r"^\[LEAK\] volume \d+: blocks (\d+)-(\d+) are allocated, but nothing uses them$", re.M)

def only_blocks(text):
    """Does fsck_advfs report lost blocks and nothing else? Its last line has their number"""
    n = re.search(r"^NOT CLEAN: (\d+) leaks, ", text, re.M)
    odd = [l for l in text.splitlines() if re.match(r"\[(?!OK)", l) and not LOST.match(l)]
    return bool(n) and not odd and int(n[1]) == len(LOST.findall(text))

def check(vols, when):
    fsck = "/opt/advfs/fsck_advfs"
    try:
        run(fsck, "-n", "--strict", *vols)
    except Bad as e:
        text = run(fsck, "-n", "--strict", *vols, ok=range(-64, 256))  # all of it
        if not only_blocks(text):
            raise Bad(f"after {when}: {e}")
        # Known: a file that gets more than 8 new areas at one fsync() has them marked before
        # its map is written. No data are lost, and -p gives the space back
        out(f"known: after {when}, blocks that no file has:",
            sum(int(b) - int(a) + 1 for a, b in LOST.findall(text)))
        tally("checks with lost blocks (known)")
        try:
            run(fsck, "-p", *vols, ok=(0, 1))
            run(fsck, "-n", "--strict", *vols)
        except Bad as e:
            raise Bad(f"after {when} and fsck_advfs -p: {e}")
    if V5 and shutil.which("v5check"):
        run("v5check", *vols)
    tally("checks")

# ---- programs that know what they wrote

def pattern(me, name, ver, size):
    head = f"{me}/{name}/{ver}/{size}|".encode()
    return (head * (size // len(head) + 1))[:size]

STOP = (errno.EIO, errno.EROFS, errno.ENODEV, errno.ENXIO, errno.ESHUTDOWN, errno.EUCLEAN)

class Writer:
    """Files are replaced, get longer, are changed in place, and go. For each there is a
    line in the ledger before (A) and after (D) it is safe. Kind, name, version, size."""
    def __init__(self, me):
        self.me, self.top = me, f"{M}/w{me}"
        self.log = f"{LED}/{me}"

    def load(self):
        done, tried = {}, {}
        if os.path.exists(self.log):
            for l in open(self.log):
                if not l.endswith("\n"):
                    break
                what, name, ver, size = l.split()
                e = (int(ver), int(size))
                if what == "D":
                    done[name] = e
                    tried[name] = []
                else:
                    tried.setdefault(name, []).append(e)
        return done, tried

    def verify(self):
        """version 0: there is no file"""
        done, tried = self.load()
        new = {}
        for name in set(done) | set(tried):
            allowed = [done.get(name, (0, 0))] + tried.get(name, [])
            path = f"{self.top}/{name}"
            try:
                with open(path, "rb") as f:
                    got = f.read()
            except FileNotFoundError:
                got = None
            if name[0] == "b":
                now = self.blocks(name, got, allowed)
            elif name[0] == "a":
                now = self.longer(name, got, allowed)
            else:
                now = next((a for a in allowed if (got is None if a[0] == 0 else
                            got == pattern(self.me, name, *a))), None)
            if now is None:
                raise Bad(f"writer {self.me}: {name}: " +
                          (f"{len(got)} bytes, {got[:60]}" if got is not None else "no file")
                          + f", but it has to be one of {allowed}")
            new[name] = now
        there = set(os.listdir(self.top)) if os.path.isdir(self.top) else set()
        for name in there - set(new):
            if not name.endswith(".new"):
                raise Bad(f"writer {self.me}: {name} was never written")
            os.unlink(f"{self.top}/{name}")
        with open(self.log, "w") as f:
            for name, (ver, size) in sorted(new.items()):
                f.write(f"D {name} {ver} {size}\n")
        return len(new)

    def longer(self, name, got, allowed):
        """The file has a longer and longer piece of one pattern. Of what nobody has synced
        yet, a later piece can be on the disk before an earlier one, which is zeros then"""
        if got is None:
            return allowed[0] if allowed[0][0] == 0 else None
        safe, want = allowed[0][1], self.stream(name, 0, len(got))
        if not safe <= len(got) <= max(a[1] for a in allowed) or got[:safe] != want[:safe]:
            return None
        if got != want:
            for i in (safe, *range(safe // 512 * 512 + 512, len(got), 512)):
                end = i // 512 * 512 + 512
                if got[i:end] != want[i:end] and any(got[i:end]):
                    return None
            tally("appended files with zeros where nothing was synced")
            # Finish what was interrupted, so that it is safe from here on
            fd = os.open(f"{self.top}/{name}", os.O_WRONLY)
            os.pwrite(fd, want[safe:], safe)
            os.fsync(fd)
            os.close(fd)
        return (max(a[0] for a in allowed), len(got))

    def stream(self, name, start, end):
        unit = f"{self.me}/{name}/%012d|"
        n = len(unit % 0)
        first = start // n
        b = "".join(unit % i for i in range(first, end // n + 1)).encode()
        return b[start - first * n:end - first * n]

    def blocks(self, name, got, allowed):
        """Each 4 KiB have a version that was safe, or a later one"""
        if got is None:
            return allowed[0] if allowed[0][0] == 0 else None
        if len(got) < allowed[0][1]:
            return None
        top = max(a[0] for a in allowed)
        safe = self.safe(name, allowed[0][0])
        for i in range(0, len(got), 4096):
            v = int.from_bytes(got[i:i + 8], "little")
            if v > top or got[i:i + 4096] != self.block(name, i, v) or (
                    v < safe.get(i // 4096, min(1, allowed[0][0]))):
                raise Bad(f"writer {self.me}: {name}: block at {i} has version {v}, "
                          f"allowed are {allowed}")
        if top > allowed[0][0]:
            # Finish what was interrupted, so that it is safe from here on
            fd = os.open(f"{self.top}/{name}", os.O_WRONLY)
            for i in self.places(name, top):
                os.pwrite(fd, self.block(name, i * 4096, top), i * 4096)
            os.fsync(fd)
            os.close(fd)
        return (top, len(got))

    def block(self, name, at, ver):
        return ver.to_bytes(8, "little") + pattern(self.me, f"{name}@{at}", ver, 4088)

    def safe(self, name, ver):
        """The last versions up to ver that have written each block. The first has
        written all."""
        last = {}
        for v in range(2, ver + 1):
            last |= dict.fromkeys(self.places(name, v), v)
        return last

    @staticmethod
    @functools.lru_cache(200000)
    def places(name, ver):
        r = random.Random(f"{name}{ver}")
        return {r.randrange(256) for _ in range(r.randrange(1, 9))}

    def work(self, end):
        """Until end, or until the filesystem is gone"""
        os.makedirs(self.top, exist_ok=True)
        d = os.open(self.top, os.O_RDONLY)
        os.fsync(d)
        top = os.open(M, os.O_RDONLY)
        os.fsync(top)
        os.close(top)
        done, _ = self.load()
        r = random.Random(time.time_ns() ^ self.me)
        log = open(self.log, "a", buffering=1)
        steps = 0
        while time.time() < end:
            name = r.choice("rrrab") + str(r.randrange(15))
            path = f"{self.top}/{name}"
            ver, size = done.get(name, (0, 0))
            new = (ver + 1, size)
            serial = int(time.time_ns() // 1000)
            if name[0] == "r" and ver and r.random() < 0.2:
                log.write(f"A {name} 0 0\n")
                os.unlink(path)
                os.fsync(d)
                new = (0, 0)
            elif name[0] == "r":
                new = (serial, r.choice((0, 100, 5000, 70000, 1000000)))
                data = pattern(self.me, name, *new)
                log.write(f"A {name} {new[0]} {new[1]}\n")
                fd = os.open(path + ".new", os.O_WRONLY | os.O_CREAT | os.O_TRUNC)
                put_all(fd, data)
                os.fsync(fd)
                os.close(fd)
                os.rename(path + ".new", path)
                os.fsync(d)
            elif name[0] == "a":
                if size > 2 << 20:
                    continue
                new = (serial, size + r.randrange(1, 200000))
                log.write(f"A {name} {new[0]} {new[1]}\n")
                fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_APPEND)
                put_all(fd, self.stream(name, size, new[1]))
                os.fsync(fd) if r.random() < 0.5 else os.fdatasync(fd)
                os.close(fd)
                if not ver:
                    os.fsync(d)
            else:
                new = (ver + 1, 1 << 20)
                log.write(f"A {name} {new[0]} {new[1] if ver else 0}\n")
                fd = os.open(path if ver else path + ".new", os.O_RDWR | os.O_CREAT)
                for i in range(256) if not ver else self.places(name, new[0]):
                    os.pwrite(fd, self.block(name, i * 4096, new[0]), i * 4096)
                os.fdatasync(fd) if ver else os.fsync(fd)
                os.close(fd)
                if not ver:
                    os.rename(path + ".new", path)
                    os.fsync(d)
            log.write(f"D {name} {new[0]} {new[1]}\n")
            done[name] = new
            steps += 1
        return steps

def put_all(fd, data):
    data = memoryview(data)
    while data:
        data = data[os.write(fd, data[:262144]):]

def child(f, *a):
    pid = os.fork()
    if pid:
        return pid
    code = 9
    try:
        signal.signal(signal.SIGTERM, signal.SIG_DFL)
        f(*a)
        code = 0
    except OSError as e:
        # A full disk ends it for this round only
        code = 0 if e.errno in STOP + (errno.ENOSPC, errno.EDQUOT) else 9
        if code:
            out(f"{f.__name__}: {e}")
    except BaseException as e:
        out(f"{f.__name__}: {type(e).__name__}: {e}")
    os._exit(code)

def writer(me, end):
    Writer(me).work(end)

def ranges(i, end):
    """Zeroes and punches ranges. What was on the disk before must not be seen"""
    stale.work(f"{M}/z{i}", f"{LED}/z{i}", end - time.time())

def zeroing(secs):
    """Waits until a range is zeroed that is not on the disk yet. See stale.py"""
    names = [f"{LED}/z{i}.now" for i in range(RANGES)]
    late = time.time() + secs
    while time.time() < late:
        if any(map(os.path.exists, names)):
            return True
        time.sleep(0.0005)
    return False

def unsynced(n, end):
    """Files that nobody syncs, except the kernel after some time"""
    d = f"{M}/u"
    os.makedirs(d, exist_ok=True)
    k = 0
    with open("/tmp/unsynced", "w", buffering=1) as log:
        while time.time() < end:
            name = f"{d}/{n}-{k}"
            with open(name, "wb") as f:
                f.write(pattern("u", name, n, 20000))
            log.write(name + "\n")
            k += 1
            time.sleep(0.2)

def lost(n):
    """How many of the last ones are gone after the cut"""
    names = open("/tmp/unsynced").read().split()[-10:] if os.path.exists("/tmp/unsynced") else []
    gone = 0
    for name in names:
        try:
            with open(name, "rb") as f:
                gone += f.read() != pattern("u", name, n, 20000)
        except FileNotFoundError:
            gone += 1
    count["cuts that lost unsynced files"] = count.get("cuts that lost unsynced files", 0) + (gone > 0)
    subprocess.run(["rm", "-rf", f"{M}/u"])
    if count["power"] >= 12 and not count["cuts that lost unsynced files"]:
        raise Bad("the test is wrong: no cut has lost anything that was not synced")
    return f"{gone} of {len(names)}"

def freezer(end, seed):
    r = random.Random(seed)
    while time.time() < end:
        time.sleep(r.random() * 6)
        if subprocess.run(["fsfreeze", "-f", M], capture_output=True).returncode == 0:
            time.sleep(r.random() * 1.5)
            subprocess.run(["fsfreeze", "-u", M], capture_output=True)

def volumes(end, seed):
    r = random.Random(seed)
    failed = set()
    fine = (0, errno.ENOSPC, errno.EBUSY, errno.EINTR, errno.EINVAL,
            errno.ENOENT) + STOP
    while time.time() < end:
        time.sleep(r.random() * 5)
        try:
            now = members()
        except StopIteration:
            return
        spare = [d for d in DEV.values() if d not in now]
        if spare and r.random() < 0.6:
            dev = r.choice(spare)
            got, what = vol_ioctl(1, dev, 0), "add"
            # If the last step of an add cannot get into the log, the filesystem stops. It still
            # has the device, but does not show it in /proc/mounts
            if got == errno.EIO:
                failed.add(dev)
            elif got == errno.EEXIST and dev in failed:
                got = errno.EIO
        else:
            got, what = vol_ioctl(2, "", r.randrange(2, 9)), "remove"
        with open("/tmp/vols", "a") as f:
            f.write(f"{what} {errno.errorcode.get(got, 'OK')}\n")
        # Version 5 says ENOMEM when it finds a file that is just being made. Known, so it is only
        # counted until kernel/v5-remove-room is in
        if V5 and what == "remove" and got == errno.ENOMEM:
            continue
        if got not in fine:
            raise Bad(f"{what} a volume: {os.strerror(got)}")

def others(end, seed):
    r = random.Random(seed)
    while time.time() < end:
        time.sleep(r.random() * 2)
        what = r.randrange(5)
        if what == 0:
            subprocess.run(["fstrim", M], capture_output=True)
        elif what == 1:
            subprocess.run(["sync", "-f", M], capture_output=True)
        elif what == 2:
            put("/proc/sys/vm/drop_caches", r.choice((1, 2, 3)))
        elif what == 3:
            subprocess.run(["repquota", "-ugP" if V5 else "-ug", M], capture_output=True)
        else:
            os.statvfs(M)

def make(dev, bs):
    if V5:
        run("/opt/advfs/mkfs_advfs", "-F", "-x", "v5", "-b", f"{bs}k", dev)
    else:
        size = int(run("blockdev", "--getsize64", dev)) >> 20
        run("/opt/advfs/mkfs_advfs", "-F", "-s", f"{size}m", "-d", "load", "-f", "default", dev)

# ---- one round

BUGS = re.compile(r"BUG:|WARNING:|KASAN|UBSAN|possible circular|blocked for more|Oops|"
                  r"general protection|does not own|run fsck|damaged")

def races(log):
    """The log without the KCSAN reports in which none of the two sides is ours. The page
    cache and the scheduler have some on purpose"""
    def ours(m):
        sides = re.findall(r"(?:read|write)[^\n]* of \d+ bytes by [^\n]*\n([^\n]*)", m[0])
        return m[0] if any("[advfs]" in l for l in sides) else ""
    return re.sub(r"[^\n]*BUG: KCSAN:.*?\n[^\n]*={20,}", ours, log, flags=re.S)

def kernel():
    log = races(run("dmesg", "-c"))
    hits = [l for l in log.splitlines() if BUGS.search(l) and "or is not there" not in l]
    if hits:
        raise Bad("kernel: " + "\n".join(hits[:10]))

def kernel_use():
    """What must not grow from round to round"""
    mem = dict(l.split(":") for l in open("/proc/meminfo"))
    use = [f"{k} {int(mem[k].split()[0]) // 1024} MiB" for k in ("SUnreclaim", "Percpu", "VmallocUsed")]
    if os.path.exists("/proc/lockdep_stats"):
        use += [" ".join(l.split()) for l in open("/proc/lockdep_stats")
                if re.match(r" *(lock-classes|dependency chains|dependency chain hlocks used)", l)]
    out("kernel:", ", ".join(use))

def verify():
    files = sum(Writer(i).verify() for i in range(WRITERS))
    for i in range(RANGES):
        try:
            n = stale.check(f"{M}/z{i}", f"{LED}/z{i}")
        except stale.Stale as e:
            raise Bad(f"ranges {i}: {e}")
        count["files with zeroed ranges"] = count.get("files with zeroed ranges", 0) + n
    return files

def fresh(n):
    global MBPS
    LAST.clear()
    # On a slow disk a cut hits the middle of an operation more often
    MBPS = 60 if AIM else rnd.choice((0, 0, 60))
    for i in range(NVOL):
        new_disk(i, 2048 if i == 0 else 1024)
    bs = rnd.choice((4, 4, 16, 64))
    shutil.rmtree(LED, ignore_errors=True)
    os.makedirs(LED)
    cache_check()
    make(DEV[0], bs)
    out(f"round {n}: new filesystem" + (f", {MBPS} MB/s" if MBPS else "") + (f", blocks of {bs} KiB" if V5 else ""))
    mount()

def round(n):
    if used() > 0.4:
        subprocess.run(["rm", "-rf", f"{M}/s"])
        tally("full")
    os.makedirs(f"{M}/s", exist_ok=True)
    if stale and used() < 0.5:
        stale.junk(M, rnd.choice((100, 300)))
    secs = rnd.uniform(2, 5) if AIM else rnd.uniform(3, 45)
    end = time.time() + secs + 1
    began = time.monotonic()
    stress = subprocess.Popen([FSSTRESS, "-d", f"{M}/s", "-p", str(2 if AIM else rnd.choice((2, 8, 24))),
                               "-n", "10000000", "-s", str(rnd.randrange(1 << 30))],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                              start_new_session=True)
    kids = [child(writer, i, end) for i in range(WRITERS)]
    kids += [child(ranges, i, end + 2) for i in range(RANGES)]
    kids.append(child(unsynced, n, end))
    kids += [child(f, end, rnd.random()) for f in (freezer, volumes, others)
             if not AIM and rnd.random() < 0.7]
    fill, cut = rnd.choice((0.5, 0.5, 0.7, 1)), time.time() + secs
    while time.time() < cut:
        time.sleep(min(0.3, max(0, cut - time.time())))
        if used() > fill:
            os.killpg(stress.pid, signal.SIGSTOP)
    how = "power" if AIM else rnd.choice(("power",) * 7 + ("down 0", "down 1", "down 2") + ("umount",) * 2)
    if how == "power":
        if AIM or RANGES and rnd.random() < 0.5:
            tally("power while a range is zeroed" if zeroing(3) else "power, no range was zeroed")
            if AIM:
                time.sleep(rnd.choice((0, 0, 0.01, 0.03)))
        fail_all()
    elif how != "umount":
        fd = os.open(M, os.O_RDONLY)
        try:
            fcntl.ioctl(fd, 0x8004587D, struct.pack("I", int(how[-1])))
        except OSError as e:
            out(f"{how}: {e}")
        os.close(fd)
    tally(how)
    if not V5 and os.path.ismount(M):
        LAST[:] = [d for d in members() if d != DEV[0]]
    # Nobody may be stuck in a freeze
    bad = []
    thaw = time.time()
    try:
        os.killpg(stress.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    left = set(kids)
    while left or stress.poll() is None:
        for k in list(left):
            pid, st = os.waitpid(k, os.WNOHANG)
            if pid:
                left.discard(k)
                if st:
                    bad.append(f"a program ended with {st:#x}")
        subprocess.run(["fsfreeze", "-u", M], capture_output=True)
        if time.time() - thaw > 400:
            raise Bad(f"stuck after {how}: {len(left)} programs, fsstress {stress.poll()}")
        time.sleep(0.1)
    subprocess.run(["pkill", "-9", "-x", "fsstress"])
    while subprocess.run(["pgrep", "-x", "fsstress"], capture_output=True).returncode == 0:
        time.sleep(0.1)
        if time.time() - thaw > 500:
            raise Bad(f"stuck after {how}: fsstress")
    if bad:
        raise Bad("; ".join(bad))
    t = [time.monotonic()]
    umount()
    if how == "power":
        for i in range(NVOL):
            off(i)
        for i in range(NVOL):
            connect(i)
    mount()
    t.append(time.monotonic())
    files = verify()
    gone = f", {lost(n)} unsynced files lost" if how == "power" else ""
    t.append(time.monotonic())
    vols = members()
    umount()
    check(vols, how)
    t.append(time.monotonic())
    kernel()
    mount()
    out(f"round {n}: {secs:.0f} s, {how}, {len(vols)} volumes, {files} files are right{gone}, "
        f"{t[0] - began:.0f} s until all had ended, then mount, read, check: " +
        ", ".join(f"{b - a:.1f}" for a, b in zip(t, t[1:])))

def used():
    s = os.statvfs(M)
    return 1 - s.f_bavail / s.f_blocks

def save(why):
    out("FAIL:", why)
    log = subprocess.run(["dmesg"], capture_output=True, text=True, errors="replace").stdout
    open("/out/long-dmesg.txt", "w").write(log)
    subprocess.run(f"cp -r {LED} /out/long-ledger", shell=True)
    subprocess.run(["umount", M], capture_output=True)
    for i in range(NVOL):
        try:
            # After a cut, what is on the disk and not what was in the cache
            if "flakey" in run("dmsetup", "table", f"d{i}", ok=(0, 1)):
                off(i)
            connect(i)
        except (Bad, OSError) as e:
            out(f"disk {i}: {e}")
        subprocess.run(f"dd if={DEV[i]} bs=1M iflag=direct status=none | "
                       f"xz -T4 -1 > /out/long-{i}.img.xz", shell=True)

# ---- one boot of an old volume

def soak(dev):
    global DEV, NVOL
    DEV, NVOL = {0: dev}, 1
    opts = QUOTA + (",experimental" if V5 else "")
    marker = f"{LED}/made"
    if not os.path.exists(marker):
        os.makedirs(LED, exist_ok=True)
        make(dev, 4)
        run("mount", "-t", "advfs", "-o", opts, dev, M)
        put(marker, time.time())
        put(f"{LED}/boots", 0)
        out("new volume")
    else:
        t = [time.monotonic()]
        run("mount", "-t", "advfs", "-o", opts, dev, M)     # replays the log
        t.append(time.monotonic())
        files = verify()
        t.append(time.monotonic())
        umount()
        check([dev], "boot")
        t.append(time.monotonic())
        kernel()
        run("mount", "-t", "advfs", "-o", opts, dev, M)
        boots = int(open(f"{LED}/boots").read()) + 1
        put(f"{LED}/boots", boots)
        out(f"boot {boots}: {files} files are right, {used():.0%} used, mount, read, "
            "check: " + ", ".join(f"{b - a:.1f}" for a, b in zip(t, t[1:])))
    if used() > 0.7:
        victims = sorted(d for d in os.listdir(M) if d.startswith("s"))
        for d in victims[:max(1, len(victims) // 2)]:
            subprocess.run(["rm", "-rf", f"{M}/{d}"])
        out(f"removed old folders, {used():.0%} used")
    top = f"{M}/s{int(time.time())}"
    os.makedirs(top)
    end = time.time() + SECS
    stress = subprocess.Popen([FSSTRESS, "-d", top, "-p", str(rnd.choice((2, 8, 16))),
                               "-n", "10000000", "-s", str(rnd.randrange(1 << 30))],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                              start_new_session=True)
    clean = rnd.random() < 0.25
    # Those that are in the way of a clean end stop before it. A reset hits all.
    kids = [child(f, i, end if clean else end + 600)
            for f, n in ((writer, WRITERS), (ranges, RANGES)) for i in range(n)]
    kids += [child(f, end - 10, rnd.random()) for f in (freezer, others)
             if rnd.random() < 0.7]
    while time.time() < end:
        time.sleep(1)
        if used() > 0.85:
            os.killpg(stress.pid, signal.SIGSTOP)
        for k in list(kids):
            pid, st = os.waitpid(k, os.WNOHANG)
            if pid:
                kids.remove(k)
                if st:
                    raise Bad(f"a program ended with {st:#x}")
    kernel()
    out("end:", "unmount" if clean else "reset")
    if not clean:
        put("/out/reset", "expected\n")
        time.sleep(rnd.random())
        put("/proc/sysrq-trigger", "b")
        time.sleep(60)
        raise Bad("the reset did not work")
    os.killpg(stress.pid, signal.SIGKILL)
    for k in kids:
        if os.waitpid(k, 0)[1]:
            raise Bad("a program failed")
    subprocess.run(["pkill", "-9", "-x", "fsstress"])
    stress.wait()
    umount()
    check([dev], "unmount")
    kernel()

if MODE == "soak":
    try:
        subprocess.run(["dmesg", "-c"], capture_output=True)
        soak(sys.argv[5])
    except Exception as e:
        if not isinstance(e, Bad):
            traceback.print_exc()
        out("FAIL:", e)
        log = subprocess.run(["dmesg"], capture_output=True, text=True, errors="replace").stdout
        open("/out/long-dmesg.txt", "w").write(log)
        sys.exit(1)
    sys.exit(0)

n = 0
try:
    subprocess.run(["dmesg", "-c"], capture_output=True)
    stop = time.time() + SECS
    while time.time() < stop:
        if n % 25 == 0:
            if n:
                umount()
            put("/proc/sys/vm/drop_caches", 3)
            kernel_use()
            fresh(n)
        n += 1
        round(n)
except Exception as e:
    if not isinstance(e, Bad):
        traceback.print_exc()
    save(e)
    sys.exit(1)
finally:
    if os.path.exists("/tmp/vols"):
        for l in open("/tmp/vols"):
            tally(l.strip())
    out(f"{n} rounds:", ", ".join(f"{k} {v}" for k, v in sorted(count.items())))
