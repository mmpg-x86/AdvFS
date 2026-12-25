#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""v5-powercut.py [-n cuts] [-s seed] [-l cuts] [-t tools] <run directory>...

Cut the power at some of the writes that v5-powercut.sh has recorded.  All that
was complete before the last flush is on the disk then.  Of the writes after it
each sector is there or not, and a page can be destroyed.  fsck_advfs -n must
find no error, fsck_advfs -p must leave a clean volume, and the names must be
those after one of the operations since the last fsync.  With -l they are only
read at each so many cuts before the repair, too: each ls replays the log in
memory then, which takes long with large blocks."""
import argparse, gzip, os, pickle, random, stat, struct, subprocess, sys
import tempfile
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
    if r > 0.9:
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

def job(a):
    tools, d, seed, cuts, each = a
    rnd = random.Random(seed)
    writes = load(d + "/writes")
    states, marks = pickle.load(open(d + "/states", "rb"))
    fsck = tools + "/fsck/fsck_advfs"
    db = tools + "/advfsdb/advfsdb"
    bad, seen, nreplay = [], set(), 0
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
                if flags & FLUSH:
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
            before = look(db, img) if cut % each == 0 else None
            rc, text = run(fsck, "-p", img)
            if rc not in (0, 1):
                fail(f"fsck -p: {rc}\n{text[:1500]}")
            rc, text = run(fsck, "-n", img)
            if rc or "replay" in text or "[" in text:
                fail(f"after fsck -p: {rc}\n{text[:1500]}")
            names = look(db, img)
            if before not in (None, names):
                fail("other names after fsck -p")
            lo = marks[nmark - 1] if nmark else 0
            hi = marks[nmark] if nmark < len(marks) else len(states) - 1
            for k in range(lo, len(states)):
                if names == model(states[k]):
                    seen.add(k)
                    if k > hi:
                        fail(f"state {k} before it was made: {lo} to {hi}")
                    break
            else:
                want = model(states[lo])
                if isinstance(names, str):
                    fail("ls: " + names[:500])
                else:
                    diff = sorted(names.items() ^ want.items())[:6]
                    fail(f"names of no state from {lo}: {str(diff)[:900]}")
        os.close(fd)
    return d, seed, len(points), len(writes), nreplay, len(seen), bad

def main():
    p = argparse.ArgumentParser()
    p.add_argument("-n", type=int, default=50)
    p.add_argument("-s", type=int, default=1)
    p.add_argument("-c", type=int, default=1, help="seeds for each run")
    p.add_argument("-j", type=int, default=8)
    p.add_argument("-l", type=int, default=1)
    p.add_argument("-t", default=os.path.dirname(os.path.realpath(__file__)) +
                   "/../../tools")
    p.add_argument("runs", nargs="+")
    a = p.parse_args()
    nbad = 0
    with Pool(a.j) as pool:
        for d, seed, cuts, nwr, nrep, nseen, bad in pool.imap_unordered(job,
                [(os.path.realpath(a.t), d, a.s + i, a.n, a.l) for d in a.runs
                 for i in range(a.c)]):
            print(f"{os.path.basename(d)}, seed {seed}: {cuts} cuts in {nwr} "
                  f"writes, {nrep} with a log to replay, {nseen} different "
                  f"states, {len(bad)} failures", flush=True)
            nbad += len(bad)
            for n, what in bad[:4]:
                print(f"  before write {n}: {what}")
    return nbad != 0

if __name__ == "__main__":
    sys.exit(main())
