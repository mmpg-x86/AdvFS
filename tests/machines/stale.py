#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""stale.py -- does a file ever show what was on the disk before?

stale.py work <folder> <ledger> <seconds> [fail]
    Writes files, zeroes and punches ranges of them, reserves space and truncates, and syncs
    only now and then. It ends with 0 too when the filesystem stops or is full. With "fail"
    the kernel refuses disk requests of this program (fail_make_request with its task filter)
    while it zeroes what is not on the disk yet, or writes it there. The log is for others to
    write, so the filesystem goes on, and the size of the file gets to the disk.
stale.py check <folder> <ledger>
    After a crash or errors: each 512 bytes of a file are zeros or what this program has
    written there, and nothing older than the last fsync(). Then the files go.

Each 512 bytes name their file, place and version, so the contents of other files and of
removed ones are seen. junk() leaves something in the free blocks for that, because those
of a new or trimmed disk are zeros. Often a large piece is appended and zeroed or punched
before it is on the disk, while somebody else makes the log go there all the time.
The ledger has a line for each operation before it begins, and one after each fsync().
load.py and faults.py use this.
"""
import ctypes, errno, mmap, os, random, sys, threading, time

U = 512
MAX = 24576     # units, 12 MiB
KEEP, PUNCH, ZERO = 1, 2, 16
MODES = {"zero": ZERO, "zerokeep": ZERO | KEEP, "punch": PUNCH | KEEP, "alloc": 0, "keep": KEEP}
GONE = (errno.EIO, errno.EROFS, errno.ENODEV, errno.ENXIO, errno.ESHUTDOWN, errno.EUCLEAN,
        errno.ENOSPC, errno.EDQUOT, errno.ENOMEM)


class Stale(Exception):
    pass


def unit(name, u, ver):
    head = f"{name} {u} {ver}|".encode()
    return (head * (U // len(head) + 1))[:U]


def junk(top, mib):
    """Free blocks get the contents of another file"""
    path = f"{top}/junk"
    fd = os.open(path, os.O_WRONLY | os.O_CREAT, 0o600)
    try:
        for i in range(mib):
            os.write(fd, (b"old contents of another file %6d\n" % i) * 29960)
        os.fsync(fd)
    except OSError as e:
        if e.errno not in GONE:
            raise
    finally:
        os.close(fd)
        os.unlink(path)
    os.sync()


class Syncs:
    """The inodes go to the log all the time. Files with new blocks can be among them"""
    def __init__(self, top):
        self.top, self.on = top, True

    def __enter__(self):
        self.t = threading.Thread(target=self.go)
        self.t.start()

    def __exit__(self, *a):
        self.on = False
        self.t.join()

    def go(self):
        try:
            fd = os.open(self.top + "/.sync", os.O_RDWR | os.O_CREAT, 0o600)
            while self.on:
                os.fchmod(fd, random.randrange(64) | 0o600)
                LIBC.syncfs(fd)
                time.sleep(0.002)
            os.close(fd)
        except OSError:
            pass


def spread(r):
    """A range. Many begin or end in the middle of a block or page"""
    a = r.choice((1, 1, 2, 8, 16, 128))
    start = r.randrange(MAX // a) * a
    n = r.choice((1, 3, 8, 16, 17, 64, 200, 1000, 2000))
    return start, min(max(n // a, 1) * a, MAX - start)


LIBC = ctypes.CDLL(None, use_errno=True)


def call(f, *args):
    """Python has no fallocate() with a mode, and no sync_file_range()"""
    if f(*args):
        e = ctypes.get_errno()
        raise OSError(e, os.strerror(e))


def falloc(fd, mode, start, n):
    call(LIBC.fallocate, fd, mode, ctypes.c_long(start * U), ctypes.c_long(n * U))


class State:
    """What a file can have: for each unit the value that is safe, and those since then.
    0 is zeros."""
    def __init__(self):
        self.now, self.size = [0] * MAX, 0
        self.may = {}           # unit: older values that are possible too
        self.sizes = {0}

    def apply(self, ver, kind, start, n):
        end = start + n
        if kind == "trunc":
            new, size, hit = 0, start, range(start, MAX)
        else:
            new = ver if kind in ("write", "direct") else 0
            size = self.size if kind in ("punch", "zerokeep", "keep") else max(self.size, end)
            hit = range(0) if kind in ("alloc", "keep") else range(start, end)
        for u in hit:
            if self.now[u] != new:
                self.may.setdefault(u, set()).add(self.now[u])
                self.now[u] = new
        # A write can end anywhere in between
        self.sizes |= {self.size, size}
        self.size = size

    def sync(self):
        self.may.clear()
        self.sizes = {self.size}


def look(path, name, st):
    with open(path, "rb") as f:
        got = f.read()
    if not min(st.sizes) * U <= len(got) <= max(st.sizes) * U:
        raise Stale(f"{name}: {len(got)} bytes, and it has to be {sorted(s * U for s in st.sizes)}")
    for u in range(0, (len(got) + U - 1) // U):
        b = got[u * U:(u + 1) * U]
        ok = {st.now[u]} | st.may.get(u, set())
        # Memory can change while it goes to the disk. If the next write of it fails, or the
        # power goes, a part of a sector is new and the rest is old. Both have to be allowed.
        want = [(unit(name, u, v) if v else bytes(U))[:len(b)] for v in ok]
        if b not in want and any(c not in w for c, w in zip(b, zip(*want))):
            what = ("an older version of it" if b.startswith(f"{name} {u} ".encode()) else
                    "zeros" if not any(b) else "the contents of something else")
            raise Stale(f"{name}: at {u * U} there is {what}: {b[:60]!r}, "
                        f"allowed are the versions {sorted(ok)}")


def ledger(path):
    """All files: name, State. None: not synced yet, it can be missing"""
    files = {}
    if os.path.exists(path):
        for l in open(path, encoding="ascii", errors="replace"):
            if not l.endswith("\n"):
                break
            w = l.split()
            if w[0] == "new":
                files[w[1]] = [State(), False]
            elif w[0] == "going":
                files[w[1]][1] = False
            elif w[0] == "gone":
                files.pop(w[1], None)
            elif w[0] == "sync":
                files[w[1]][0].sync()
                files[w[1]][1] = True
            else:
                files[w[1]][0].apply(int(w[2]), w[0], int(w[3]), int(w[4]))
    return files


def check(top, led):
    files = ledger(led)
    for name, (st, safe) in files.items():
        try:
            look(f"{top}/{name}", name, st)
        except FileNotFoundError:
            if safe:
                raise Stale(f"{name} is gone, and was synced") from None
    if os.path.isdir(top):
        for name in os.listdir(top):
            os.unlink(f"{top}/{name}")
        fd = os.open(top, os.O_RDONLY)
        os.fsync(fd)
        os.close(fd)
    open(led, "w").close()
    return len(files)


def write(fd, name, ver, start, n):
    data = b"".join(unit(name, u, ver) for u in range(start, start + n))
    at = 0
    while at < len(data):
        at += os.pwrite(fd, data[at:], start * U + at)


def direct(path, name, ver, start, n):
    buf = mmap.mmap(-1, n * U)
    buf.write(b"".join(unit(name, u, ver) for u in range(start, start + n)))
    fd = os.open(path, os.O_WRONLY | os.O_DIRECT)
    try:
        if os.pwrite(fd, buf, start * U) != n * U:
            raise OSError(errno.ENOSPC, "short write")
    finally:
        os.close(fd)


def failing(on):
    with open("/proc/self/make-it-fail", "w") as f:
        f.write(str(int(on)))


def refuse(fd, kind, start, n):
    """With errors for this program only. Was there one?"""
    failing(True)
    try:
        if kind == "data":
            call(LIBC.sync_file_range, fd, ctypes.c_long(start * U), ctypes.c_long(n * U), 7)
        else:
            falloc(fd, MODES[kind], start, n)
    except OSError as e:
        if e.errno != errno.EIO:
            raise
        return True
    finally:
        failing(False)
    return False


def work(top, led, secs, fail=False):
    r = random.Random(time.time_ns() ^ os.getpid())
    end = time.time() + secs
    os.makedirs(top, exist_ok=True)
    d = os.open(top, os.O_RDONLY)
    os.fsync(d)
    root = os.open(os.path.dirname(top), os.O_RDONLY)
    os.fsync(root)
    os.close(root)
    log = open(led, "a", buffering=1)
    files, steps, errors = {}, 0, 0
    while time.time() < end:
        if len(files) < 6:
            name = f"z{time.time_ns():x}"
            log.write(f"new {name}\n")
            fd = os.open(f"{top}/{name}", os.O_RDWR | os.O_CREAT | os.O_EXCL, 0o644)
            files[name] = [fd, State(), 0, r.randrange(5, 40)]
        name = r.choice(list(files))
        fd, st, ver, life = files[name]
        path = f"{top}/{name}"
        if ver > life:
            # Before the file goes: also right from the disk, when it is in no cache
            os.fsync(fd)
            os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
            st.sync()
            look(path, name, st)
            os.close(fd)
            log.write(f"going {name}\n")
            os.unlink(path)
            os.fsync(d)
            log.write(f"gone {name}\n")
            del files[name]
            continue
        ver = files[name][2] = ver + 1
        if r.random() < 0.2:
            n = r.choice((3000, 8000, 16000))
            if st.size + n > MAX:
                log.write(f"trunc {name} {ver} 0 0\n")
                os.ftruncate(fd, 0)
                st.apply(ver, "trunc", 0, 0)
                ver = files[name][2] = ver + 1
            start = st.size
            log.write(f"write {name} {ver} {start} {n}\n")
            with Syncs(top):
                write(fd, name, ver, start, n)
                st.apply(ver, "write", start, n)
                ver = files[name][2] = ver + 1
                if fail and r.random() < 0.3:
                    if refuse(fd, "data", start, n):
                        errors += 1
                        os.close(files.pop(name)[0])    # check() looks at it
                        continue
                kind = r.choice(("zero", "zerokeep", "punch"))
                start, n = start + r.randrange(200), n - 200 - r.randrange(200)
                log.write(f"{kind} {name} {ver} {start} {n}\n")
                if not fail:
                    open(led + ".now", "w").close()     # a good moment for a cut
                    falloc(fd, MODES[kind], start, n)
                    if os.path.exists(led + ".now"):
                        os.unlink(led + ".now")
                elif refuse(fd, kind, start, n):
                    errors += 1
                    os.close(files.pop(name)[0])
                    continue
                st.apply(ver, kind, start, n)
            steps += 1
            continue
        kind = r.choice(("write", "write", "write", "direct", "zero", "zero", "zerokeep",
                         "punch", "punch", "alloc", "keep", "trunc"))
        start, n = spread(r)
        if kind == "direct":
            start, n = start & ~7, (n + 7) & ~7
            n = min(n, MAX - start)
        log.write(f"{kind} {name} {ver} {start} {n}\n")
        if kind == "write":
            write(fd, name, ver, start, n)
        elif kind == "direct":
            direct(path, name, ver, start, n)
        elif kind == "trunc":
            os.ftruncate(fd, start * U)
        else:
            falloc(fd, MODES[kind], start, n)
        st.apply(ver, kind, start, n)
        what = r.random()
        if what < 0.3:
            os.fsync(fd)
            os.fsync(d)
            log.write(f"sync {name}\n")
            st.sync()
        elif what < 0.4:
            # The data go to the disk, but nobody asks for the log
            call(LIBC.sync_file_range, fd, ctypes.c_long(0), ctypes.c_long(0), 7)
        steps += 1
    return steps, errors


if __name__ == "__main__":
    try:
        if sys.argv[1] == "work":
            print("steps, errors:", work(*sys.argv[2:4], float(sys.argv[4]), "fail" in sys.argv[5:]))
        else:
            print(check(sys.argv[2], sys.argv[3]), "files are right")
    except Stale as e:
        print("FAIL:", e)
        sys.exit(1)
    except (OSError, MemoryError) as e:
        if sys.argv[1] != "work" or getattr(e, "errno", errno.ENOMEM) not in GONE:
            print("FAIL:", type(e).__name__, e)
            sys.exit(1)
