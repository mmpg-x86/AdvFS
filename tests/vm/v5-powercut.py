#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""v5-powercut.py [-n cuts] [-s seed] [-l cuts] [-F] [-t tools] <run dir>...

Cut the power at some of the writes that v5-powercut.sh or v5-powercut-data.sh
has recorded.  All that was complete before the last flush is on the disk then.
Of the writes after it each sector is there or not, and a page of metadata can
be destroyed.  fsck_advfs -n must find no error, fsck_advfs -p must leave a clean
volume, and the names must be those after one of the operations since the last
fsync.  With -l they are only read at each so many cuts before the repair, too:
each ls replays the log in memory then, which takes long with large blocks.

For the contents of files, what was synced must be there.  What was written
later can be there or not, and nothing else can: not what the drive had before,
nor what is of another file.

With -F a flush that comes with a write of the log is ignored, as if the module
had forgotten it.  The test has to fail then."""
import argparse, bisect, collections, gzip, os, pickle, random, stat, struct
import subprocess, sys, tempfile
from multiprocessing import Pool

FLUSH, FUA, DISCARD, MARK = 1, 2, 4, 8
SECTOR = 512

def load(path):
    """[(position, bytes or number of zeros, flags)]"""
    f = open(path, "rb")
    magic, _, n, sec = struct.unpack("<QQQI", f.read(28))
    assert magic == 0x6a736677736872
    pos, out = sec, []
    for _ in range(n):
        f.seek(pos)
        at, nr, flags, dlen = struct.unpack("<QQQQ", f.read(32))
        pos += sec
        data = b""
        if flags & MARK:
            f.seek(pos - sec + 32)
            data = f.read(dlen)
        elif not flags & DISCARD:
            f.seek(pos)
            data = f.read(nr * sec)
            pos += nr * sec
        out.append((at * sec, nr * sec if flags & DISCARD else data, flags))
    return out

def contents(data):
    """Whether it is what v5-powercut-data.sh has in its files"""
    return not data.strip(b"\0") or any(data[i:i + 16] * 4 == data[i:i + 64] and
               data[i:i + 16].strip(b"\0") for i in range(0, len(data), 64))

def put(fd, rnd, at, data):
    """A write that no flush has made durable"""
    r = rnd.random()
    if r < 0.3:
        return
    if r < 0.5:
        os.pwrite(fd, data, at)
        return
    for i in range(0, len(data), SECTOR):
        if rnd.random() < 0.5:
            os.pwrite(fd, data[i:i + SECTOR], at + i)
    # No checksum can tell of a page of a file
    if r > 0.9 and not contents(data):
        i = rnd.randrange(max(1, len(data) // 4096)) * 4096
        os.pwrite(fd, b"\x5a" * min(4096, len(data) - i), at + i)

def run(*cmd):
    p = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT)
    return p.returncode, p.stdout.decode(errors="replace")

def look(db, img):
    """path -> type and mode, links, owner"""
    out, todo = {}, [""]
    while todo:
        d = todo.pop()
        rc, text = run(db, img, "ls", "-l", "/" + d)
        if rc:
            return text
        for line in text.splitlines():
            _, mode, links, owner, _, name = line.split(None, 5)
            if name in (".", ".."):
                continue
            p = os.path.join(d, name)
            out[p] = (mode, int(links), int(owner.split(":")[0]))
            if mode[0] == "d":
                todo.append(p)
    return out

LETTER = {stat.S_IFREG: "-", stat.S_IFDIR: "d", stat.S_IFLNK: "l",
          stat.S_IFCHR: "c"}
def model(state):
    return {p: (LETTER[stat.S_IFMT(m)] + "%04o" % stat.S_IMODE(m), n, uid)
            for p, (_, m, n, _, uid) in state.items() if p}

class Names:
    """The names of v5-powercut.sh: those after one of its operations"""
    def __init__(self, d, db):
        self.db = db
        self.states, self.marks = pickle.load(open(d + "/states", "rb"))
        self.seen = set()

    def look(self, img):
        return look(self.db, img)

    def check(self, names, nmark):
        states, marks = self.states, self.marks
        lo = marks[nmark - 1] if nmark else 0
        hi = marks[nmark] if nmark < len(marks) else len(states) - 1
        for k in range(lo, len(states)):
            if names == model(states[k]):
                self.seen.add(k)
                if k > hi:
                    yield f"state {k} before it was made: {lo} to {hi}"
                return
        want = model(states[lo])
        if isinstance(names, str):
            yield "ls: " + names[:500]
        else:
            diff = sorted(names.items() ^ want.items())[:6]
            yield f"names of no state from {lo}: {str(diff)[:900]}"

UNIT = 64
class File:
    """The contents that are synced, and all operations of the file"""
    def __init__(self):
        self.ops, self.syncs, self.done = [], [], 0
        self.size, self.units = 0, []

    def apply(self, n):
        """All before operation n of the test is on the disk"""
        while self.done < len(self.ops) and self.ops[self.done][0] < n:
            _, what, off, len_, w = self.ops[self.done]
            self.done += 1
            if what == "size":
                self.size = off
                del self.units[off // UNIT:]
                continue
            a, b = off // UNIT, (off + len_) // UNIT
            if what == "write":
                self.size = max(self.size, off + len_)
            else:
                b = min(b, len(self.units))
            if b > a:
                self.units += [0] * (b - len(self.units))
                self.units[a:b] = [w] * (b - a)

class Data:
    """What v5-powercut-data.sh has in its files"""
    def __init__(self, d, db):
        self.db = db
        self.ops, self.marks = pickle.load(open(d + "/ops", "rb"))
        self.seen = set()
        self.files = collections.defaultdict(File)
        self.names = collections.defaultdict(list)  # name -> [(op, file)]
        self.renames = []
        self.syncs, self.roots = [], []
        for i, (what, *a) in enumerate(self.ops):
            if what == "write":
                self.files[a[0]].ops.append((i, what, *a[1:]))
            elif what == "zero":
                self.files[a[0]].ops.append((i, what, *a[1:], 0))
            elif what == "size":
                self.files[a[0]].ops.append((i, what, a[1], 0, 0))
            elif what == "name":
                self.names[a[0]].append((i, a[1]))
            elif what == "rename":
                self.names[a[0]].append((i, 0))
                self.names[a[1]].append((i, a[2]))
                self.renames.append((i, *a))
            elif what == "fsync":
                self.files[a[0]].syncs.append(i)
            elif what == "sync":
                self.syncs.append(i)
            elif what == "root":
                self.roots.append(i)

    def look(self, img):
        """path -> "dir" or the contents"""
        out, todo = {}, [""]
        while todo:
            d = todo.pop()
            rc, text = run(self.db, img, "ls", "-l", "/" + d)
            if rc:
                return text
            for line in text.splitlines():
                _, mode, _, _, size, name = line.split(None, 5)
                if name in (".", ".."):
                    continue
                p = os.path.join(d, name)
                if mode[0] == "d":
                    out[p] = "dir"
                    todo.append(p)
                    continue
                p1 = subprocess.run([self.db, img, "cat", "/" + p],
                                    stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE) \
                    if size != "0" else None
                out[p] = p1.stdout if p1 else b""
                if p1 and (p1.returncode or len(p1.stdout) != int(size)):
                    return f"cat {p}: {p1.returncode}, {len(p1.stdout)} of " \
                        f"{size} bytes: {p1.stderr[:300]}"
        return out

    @staticmethod
    def last(l, n):
        """The last operation of the list before number n, or -1"""
        i = bisect.bisect_left(l, n)
        return l[i - 1] if i else -1

    def wrong(self, k, data, lo, hi):
        """What cannot be in file k if the power fails between operations lo
        and hi, or None"""
        f = self.files[k]
        n = max(self.last(f.syncs, lo), self.last(self.syncs, lo))
        f.apply(n)
        late = [o for o in f.ops[f.done:] if o[0] < hi]
        small = large = size = f.size
        zero, writes = [], {}
        for _, what, off, len_, w in late:
            if what == "size":
                size = off
                zero.append((off // UNIT, 1 << 60))
            elif what == "zero":
                zero.append((off // UNIT, (off + len_) // UNIT))
            else:
                size = max(size, off + len_)
                writes[w] = (off // UNIT, (off + len_) // UNIT)
            small, large = min(small, size), max(large, size)
        if not small <= len(data) <= large:
            return f"{len(data)} bytes, and not {small} to {large}"
        for u, (a, b) in enumerate(zip(
                struct.iter_unpack("<IIQ48x", data),
                struct.iter_unpack("16x48s", data))):
            was = f.units[u] if u < len(f.units) else 0
            if a == (0, 0, 0) and b[0] == bytes(48):
                if was and not any(x <= u < y for x, y in zero):
                    return f"byte {u * UNIT} is zero, and not of write {was}"
            elif a[0] != k or a[2] != u or \
                    b[0] != data[u * UNIT:u * UNIT + 16] * 3:
                return f"byte {u * UNIT} is not of this file: " \
                    f"{data[u * UNIT:u * UNIT + UNIT]}"
            elif a[1] != was:
                x, y = writes.get(a[1], (0, 0))
                if not x <= u < y:
                    return f"byte {u * UNIT} is of write {a[1]}, and not {was}"
        # What is behind the end has to be there, too, if the file is longer
        for u in range(len(data) // UNIT, len(f.units)):
            if f.units[u] and not any(x <= u < y for x, y in zero):
                return f"byte {u * UNIT} is missing"
        return None

    def check(self, found, nmark):
        if isinstance(found, str):
            yield found[:500]
            return
        marks = self.marks
        lo = marks[nmark - 1] if nmark else 0
        hi = marks[nmark] if nmark < len(marks) else len(self.ops)
        self.seen.add(nmark)
        sync = self.last(self.syncs, lo)
        root = max(sync, self.last(self.roots, lo))
        where, owner = {}, {}   # name -> operation, file -> name
        for name, l in self.names.items():
            # From the last one on that is known to be on the disk
            can = [(-1, 0)]
            for i, k in l:
                if i >= hi:
                    break
                if i < (sync if "/" in name else root) or k not in (0, "dir") \
                        and self.last(self.files[k].syncs, lo) > i:
                    can = []
                can.append((i, k))
            data = found.get(name)
            if data is None or data == "dir":
                where[name] = [i for i, k in can
                               if k == (0 if data is None else "dir")]
                if not where[name]:
                    yield f"{name} is {'missing' if data is None else data}: " \
                        f"{can}"
                continue
            why, where[name] = [], []
            for i, k in can:
                if k in (0, "dir"):
                    continue
                x = self.wrong(k, data, lo, hi)
                why.append((k, x))
                if x is None:
                    where[name].append(i)
                    if data.strip(b"\0") and owner.setdefault(k, name) != name:
                        yield f"{name} is also {owner[k]}"
            if not where[name]:
                yield f"{name}, synced before {lo}, operations to {hi}: {why}"
        for name in found.keys() - self.names.keys():
            yield f"{name} was never made"
        # Both names of a rename change, or none
        for i, old, new, k in self.renames:
            if i < hi and where[old] and where[new] and \
                    not {x >= i for x in where[old]} & \
                    {x >= i for x in where[new]}:
                yield f"half of the rename of {old} to {new}"

def job(a):
    tools, d, seed, cuts, each, noflush = a
    rnd = random.Random(seed)
    writes = load(d + "/writes")
    fsck = tools + "/fsck/fsck_advfs"
    db = tools + "/advfsdb/advfsdb"
    test = (Data if os.path.exists(d + "/ops") else Names)(d, db)
    bad, nreplay = [], 0
    points = sorted(rnd.sample(range(1, len(writes) + 1),
                               min(cuts, len(writes))))
    with tempfile.TemporaryDirectory(dir="/dev/shm") as t:
        base, img = t + "/base", t + "/img"
        with open(base, "wb") as f, gzip.open(d + "/vol.gz") as g:
            while b := g.read(1 << 20):
                f.seek(len(b), 1) if b.count(0) == len(b) else f.write(b)
            f.truncate()
        fd = os.open(base, os.O_RDWR)
        loose, done, nmark = [], 0, 0
        for cut, n in enumerate(points):
            for at, data, flags in writes[done:n]:
                if flags & MARK:
                    # dm-log-writes has marks of its own
                    nmark += data[:1] == b"m"
                    continue
                if flags & FLUSH and not (noflush and flags & FUA):
                    for x in loose:
                        os.pwrite(fd, x[1], x[0])
                    loose = []
                if flags & DISCARD:
                    # A module of version 5 has none yet
                    bad.append((n, "discard"))
                elif flags & FUA:
                    # An older write to the same place is gone, too
                    loose.append((at, data))
                    keep = [x for x in loose[:-1]
                            if x[0] < at + len(data) and at < x[0] + len(x[1])]
                    for x in keep + [(at, data)]:
                        os.pwrite(fd, x[1], x[0])
                    loose = [x for x in loose[:-1] if x not in keep]
                elif data:
                    loose.append((at, data))
            done = n
            subprocess.run(["cp", "--sparse=always", base, img], check=True)
            i = os.open(img, os.O_RDWR)
            for x in loose:
                put(i, rnd, *x)
            os.close(i)

            first = t + "/first"
            def fail(what):
                bad.append((n, what))
                keep = f"{d}/bad-{n}-{seed}.img"
                if not os.path.exists(keep):
                    # Without what fsck wrote
                    subprocess.run(["cp", "--sparse=always", first, keep])

            subprocess.run(["cp", "--sparse=always", img, first], check=True)
            rc, text = run(fsck, "-n", img)
            nreplay += "replayed in memory" in text
            if rc or "[" in text:
                fail(f"fsck -n: {rc}\n{text[:1500]}")
            before = test.look(img) if cut % each == 0 else None
            rc, text = run(fsck, "-p", img)
            if rc not in (0, 1):
                fail(f"fsck -p: {rc}\n{text[:1500]}")
            rc, text = run(fsck, "-n", img)
            if rc or "replay" in text or "[" in text:
                fail(f"after fsck -p: {rc}\n{text[:1500]}")
            names = test.look(img)
            if before not in (None, names):
                fail("other names or contents after fsck -p")
            for what in test.check(names, nmark):
                fail(what)
        os.close(fd)
    return d, seed, len(points), len(writes), nreplay, len(test.seen), bad

def main():
    p = argparse.ArgumentParser()
    p.add_argument("-n", type=int, default=50)
    p.add_argument("-s", type=int, default=1)
    p.add_argument("-c", type=int, default=1, help="seeds for each run")
    p.add_argument("-j", type=int, default=8)
    p.add_argument("-l", type=int, default=1)
    p.add_argument("-F", action="store_true")
    p.add_argument("-t", default=os.path.dirname(os.path.realpath(__file__)) +
                   "/../../tools")
    p.add_argument("runs", nargs="+")
    a = p.parse_args()
    nbad = 0
    with Pool(a.j) as pool:
        for d, seed, cuts, nwr, nrep, nseen, bad in pool.imap_unordered(job,
                [(os.path.realpath(a.t), d, a.s + i, a.n, a.l, a.F)
                 for d in a.runs for i in range(a.c)]):
            print(f"{os.path.basename(d)}, seed {seed}: {cuts} cuts in {nwr} "
                  f"writes, {nrep} with a log to replay, {nseen} different "
                  f"states, {len(bad)} failures", flush=True)
            nbad += len(bad)
            for n, what in bad[:4]:
                print(f"  before write {n}: {what}")
    return nbad != 0

if __name__ == "__main__":
    sys.exit(main())
