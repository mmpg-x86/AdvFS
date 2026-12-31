#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""sizes.py -- compare what two versions of fsck_advfs save, above all with wrong sizes

sizes.py make <seconds> <seed> <folder for the volumes>
sizes.py run <seconds> <seed> <folder with volumes> <old fsck_advfs> <new fsck_advfs>
             <folder for results> [jobs]
    <seconds> can also be a number of cases, as 25000n

"make" runs in a VM (tests/vm/machine-sizes.sh): version 4 domains of one, two and three
volumes, with files of many extents, most of them close to the end of the volumes.

"run" needs no VM. The damage is mostly where the size of a volume is: its attributes, its
superblock, and the table in the superblock of volume 1. The devices can be larger than the
volumes. Both programs repair a copy of the same damaged domain, and then each copies the
files out with -S. A finding is
  - a file that is right after the old program, but not after the new one
  - a new program that crashes, or says that all is repaired when the next check says no
  - a new program that refuses what the old one repairs without a loss. The files that the domain
    was made with do not show if the last transactions are lost, so what the new one copies out
    of the damaged domain with -S has to be there too
The other way round it is only counted. Findings keep their volumes.
"""
import collections, hashlib, json, multiprocessing, os, random, re, shutil, struct, subprocess, sys, time

PG, MIB = 8192, 1 << 20
SB, RBMT = 16 * PG, 32 * PG
MAGIC = struct.pack("<I", 0x11081953)

# ---- in the VM

def sh(*cmd):
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode:
        raise SystemExit(f"FAIL {' '.join(cmd)}: {p.stdout}{p.stderr}")
    return p.stdout.strip()

def make(secs, seed, top):
    import fcntl
    M, rnd, stop, n = "/mnt/test", random.Random(seed), time.time() + secs, 0
    os.makedirs("/tmp/v", exist_ok=True)
    sh("mount", "-t", "tmpfs", "-o", "size=90%", "tmpfs", "/tmp/v")

    def write(name, fid, pages, step=1):
        fd = os.open(f"{M}/{name}", os.O_WRONLY | os.O_CREAT)
        for p in range(0, pages * step, step):
            os.pwrite(fd, (b"SZ%08x.%08x|" % (fid, p) * 410)[:PG], p * PG)
        return fd

    while time.time() < stop:
        nvol = rnd.choice((1, 1, 2, 2, 2, 3, 3))
        sizes = [rnd.choice((24, 32, 48, 64, 96, rnd.randrange(20, 100),
                             rnd.choice((516, 560, 600)) if rnd.random() < 0.5 else 40)) for _ in range(nvol)]
        paths = [f"/tmp/v/{i + 1}.img" for i in range(nvol)]
        for p, s in zip(paths, sizes):
            with open(p, "wb") as f:
                f.truncate(s * MIB)
        dev = [sh("losetup", "-f", "--show", p) for p in paths]
        sh("/opt/advfs/mkfs_advfs", "-F", "-l", rnd.choice(("272k", "1m", "4m")), dev[0])
        sh("mount", "-t", "advfs", dev[0], M)
        for x in dev[1:]:
            fd = os.open(M, os.O_RDONLY)
            fcntl.ioctl(fd, 1 << 30 | 264 << 16 | ord("A") << 8 | 1, struct.pack("256sII", x.encode(), 0, 0))
            os.close(fd)
        # Most space is taken for a while, so that files come behind it
        st = os.statvfs(M)
        free = st.f_bavail * st.f_frsize // PG
        fill, k, holes = int(free * rnd.choice((0, 0.3, 0.6, 0.8, 0.9))), 0, []
        while fill > 0:
            c = min(fill, rnd.choice((1, 3, 200, 900)) if k < 900 else 2000)
            os.close(write(f"filler{k}", 0xf0000000 + k, c))
            holes.append(f"filler{k}")
            fill, k = fill - c, k + 1
        os.sync()
        # Many extents: files that grow in turns, and files with holes
        live = [[f"f{i}", i, rnd.choice((1, 5, 40, 90, 300)), rnd.choice((1, 1, 1, 2, 3))]
                for i in range(rnd.randrange(6, 40))]
        st = os.statvfs(M)
        room = int(st.f_bavail * st.f_frsize // PG * rnd.choice((0.5, 0.8, 0.95)))
        keep = []
        for f in live:
            if f[2] + 4 < room:
                room -= f[2] + 4
                keep.append(f)
        at = {f[1]: 0 for f in keep}
        fds = {f[1]: os.open(f"{M}/{f[0]}", os.O_WRONLY | os.O_CREAT) for f in keep}
        while at:
            for name, fid, pages, step in keep:
                if fid in at:
                    for _ in range(rnd.choice((1, 1, 2, 5))):
                        if at[fid] < pages:
                            p = at[fid] * step
                            os.pwrite(fds[fid], (b"SZ%08x.%08x|" % (fid, p) * 410)[:PG], p * PG)
                            at[fid] += 1
                    if rnd.random() < 0.7:
                        os.fdatasync(fds[fid])
                    if at[fid] >= pages:
                        del at[fid]
        for fd in fds.values():
            os.close(fd)
        os.sync()
        for h in holes:
            os.unlink(f"{M}/{h}")
        os.sync()
        files = {f"f{f[1]}": hashlib.blake2b(open(f"{M}/{f[0]}", "rb").read()).hexdigest() for f in keep}
        dirty = rnd.random() < 0.25
        if dirty:
            for i in range(20):
                os.close(write(f"last{i}", 0xe0000000 + i, 2))
            fd = os.open(M, os.O_RDONLY)
            fcntl.ioctl(fd, 0x8004587D, struct.pack("I", 1))
            os.close(fd)
        ext = sh("filefrag", *(f"{M}/{f}" for f in files)) if not dirty and files else ""
        sh("umount", M)
        for d in dev:
            sh("losetup", "-d", d)
        r = subprocess.run(["/opt/advfs/fsck_advfs", "-n", *paths], capture_output=True, text=True)
        if r.returncode:
            raise SystemExit(f"FAIL fsck_advfs -n without damage: {r.stdout}{r.stderr}")
        d = f"{top}/{seed}-{n:03d}"
        os.makedirs(d)
        for p in paths:
            sh("cp", "--sparse=always", p, d)
        json.dump(dict(sizes=sizes, files=files, dirty=dirty), open(f"{d}/base.json", "w"))
        most = max([int(x) for x in re.findall(r": (\d+) extent", ext)] or [0])
        print(f"{d}: {sizes} MiB, {len(files)} files, up to {most} extents, dirty {dirty}", flush=True)
        n += 1
    print(n, "domains")

# ---- on the host

def u32(b, at):
    return struct.unpack_from("<I", b, at)[0]

def records(page, cell):
    """Offset in the page, type and length of the records of an mcell"""
    at = 16 + cell * 292 + 24
    end = 16 + (cell + 1) * 292
    while at + 4 <= end:
        n, t = struct.unpack_from("<HB", page, at)
        if t == 0 or n < 4 or at + n > end:
            return
        yield at + 4, t, n - 4
        at += (n + 3) // 4 * 4

class Domain:
    def __init__(self, path):
        self.path = path
        b = json.load(open(f"{path}/base.json"))
        self.files, self.sizes, self.dirty = b["files"], [s * MIB // PG for s in b["sizes"]], b["dirty"]
        self.vol = [f"{path}/{i + 1}.img" for i in range(len(self.sizes))]
        self.attr, self.meta, self.ends = [], [], []
        for i, v in enumerate(self.vol):
            with open(v, "rb") as f:
                d = f.read()
            page = d[RBMT:RBMT + PG]
            at = [a for c in range(28) for a, t, n in records(page, c) if t == 3]
            if len(at) != 1 or u32(page, at[0] + 16) != self.sizes[i]:
                raise SystemExit(f"FAIL {v}: attributes not found where they should be")
            self.attr.append(RBMT + at[0])
            zero, end = bytes(PG), 0
            for p in range(len(d) // PG):
                c = d[p * PG:p * PG + 16]
                if c[:2] == b"SZ" and c[2:3] == b"0":
                    end = p + 1
                elif c[:2] != b"SZ" and d[p * PG:(p + 1) * PG] != zero:
                    self.meta.append((i, p))
            self.ends.append(end)

def damage(d, rnd, dev, put, get):
    n = len(d.sizes)
    i = rnd.randrange(n)
    real, end = d.sizes[i], d.ends[i]
    def wrong():
        return max(0, rnd.choice((
            real - 1, real + 1, real // 2, real * 2, dev[i], dev[i] - 1, rnd.choice(d.sizes), rnd.randrange(33, real),
            rnd.randrange(33, dev[i] + 1), rnd.randrange(33, max(34, end)), rnd.randrange(33, max(34, end)), max(33, end - 1), end,
            (end + real) // 2, 32, 33, 0, 0xffffffff, rnd.randrange(1 << 32), real ^ 1 << rnd.randrange(20)))) & 0xffffffff
    places = {"attributes": (i, d.attr[i] + 16), "superblock": (i, SB + 64 + 8), "table": (0, SB + 64 + 32 * i + 8)}
    w = wrong()
    r = rnd.random()
    if r < 0.45:    # only sizes, the same wrong one or different ones, in one place or more
        for k in rnd.sample(sorted(places), rnd.choice((1, 1, 2, 2, 3))):
            put(*places[k], struct.pack("<I", w), f"size in the {k} of volume {i + 1}, was {real}, now {w}")
            if rnd.random() < 0.5:
                w = wrong()
    elif r < 0.85:  # something else in these places
        what = rnd.choice(("attributes", "superblock", "table", "root", "magic", "page of the superblock",
                           "page of the attributes", "header"))
        num = struct.pack("<I", rnd.choice((0, 0, 1, 2, 3, n, 5, 256, 257, 0xffffffff, rnd.randrange(1 << 32))))
        if what == "attributes":
            put(i, d.attr[i] + rnd.choice((-4, 0, 4, 8, 12, 12, 12, 20, 24, 28)), num, what)
        elif what == "superblock":
            put(i, SB + 64 + rnd.choice((0, 0, 4, 12, 16, 24)), num, what)
        elif what == "table":
            put(0, SB + 64 + 32 * i + rnd.choice((0, 0, 4, 12, 16, 24)), num, what)
        elif what == "root":
            put(i, SB + rnd.randrange(16) * 4, num, what)
        elif what == "magic":
            put(i, SB + 1372, num, what)
        elif what == "header":      # of the page, and of the first mcells
            put(i, RBMT + rnd.randrange(12) * 4 + rnd.choice((0, 0, 292, 584)), num, what)
        else:
            at = SB if "super" in what else RBMT
            size = rnd.choice((512, 512, 4096, PG))
            o = rnd.randrange(PG // size) * size
            put(i, at + o, rnd.choice((bytes(size), rnd.randbytes(size), get(rnd.randrange(n), at + o, size))), what)
    else:           # the bitmap, the BMT, or any other page of the filesystem
        i, p = rnd.choice(d.meta[:40] if rnd.random() < 0.5 else d.meta)
        at = p * PG + rnd.randrange(PG // 4) * 4
        kind = rnd.choice(("number", "number", "bytes", "page"))
        if kind == "number":
            b = struct.pack("<I", (u32(get(i, at, 4), 0) + rnd.choice((1, -1, 16, 4096, rnd.randrange(1 << 20)))) & 0xffffffff)
        elif kind == "bytes":
            b = rnd.choice((bytes(4), b"\xff" * 4, rnd.randbytes(4)))
        else:
            at, b = p * PG, rnd.choice((bytes(PG), rnd.randbytes(PG), b"\xff" * PG))
        put(i, at, b, f"{kind} in page {p}")

def saved(fsck, vols, files, tmp):
    """Which files does the program copy as they were?"""
    shutil.rmtree(tmp, ignore_errors=True)
    r = subprocess.run(["timeout", "-k", "5", "120", fsck, "-S", tmp, *vols], capture_output=True, text=True, errors="replace")
    have, cut, pages = collections.Counter(), {}, set()
    # Damage can take the right to read them
    subprocess.run(["chmod", "-R", "u+rwX", tmp], capture_output=True)
    for top, _, names in os.walk(tmp):
        for f in names:
            p = f"{top}/{f}"
            if os.path.isfile(p) and not os.path.islink(p):
                if os.path.getsize(p) > 1 << 28:    # no file of ours is that long
                    cut[f] = os.path.getsize(p)
                    continue
                b = open(p, "rb").read()
                have[hashlib.blake2b(b).hexdigest()] += 1
                # Each page says of which file it is, and which one, so names do not matter
                for i in range(0, len(b), PG):
                    m = re.match(rb"SZ([0-9a-f]{8})\.([0-9a-f]{8})\|", b[i:i + 20])
                    if m and int(m[2], 16) == i // PG and b[i:i + PG] == (m[0] * 410)[:len(b[i:i + PG])]:
                        pages.add((int(m[1], 16), i // PG))
                cut[f] = len(b)
    shutil.rmtree(tmp, ignore_errors=True)
    return {f for f, h in files.items() if h in have}, cut, r, pages

def one(args):
    seed, doms, tools, res = args
    rnd = random.Random(seed)
    d = rnd.choice(doms)
    work = f"{res}/work/{seed}"
    fast = f"/dev/shm/advfs-sizes-{os.getpid()}"
    os.makedirs(work, exist_ok=True)
    bad, log, tally = [], [], collections.Counter()
    try:
        vols = [f"{work}/{i + 1}.img" for i in range(len(d.vol))]
        dev = []
        for v, w, s in zip(d.vol, vols, d.sizes):
            subprocess.run(["cp", "--reflink=auto", "--sparse=always", v, w], check=True)
            s2 = s + rnd.choice((0, 0, 0, 1, 100, s // 2, s, 4 * s, 70000))
            os.truncate(w, s2 * PG)
            dev.append(s2)
        def get(i, at, n):
            with open(vols[i], "rb") as f:
                f.seek(at)
                return f.read(n)
        def put(i, at, b, why):
            was = get(i, at, len(b))
            with open(vols[i], "r+b") as f:
                f.seek(at)
                f.write(b)
            log.append(f"volume {i + 1}, byte {at}, {len(b)} bytes: {why}: {was[:16].hex()} to {b[:16].hex()}")
        for _ in range(rnd.choice((1, 1, 2, 2, 3, 4))):
            damage(d, rnd, dev, put, get)
        how = rnd.choice(("-y", "-y", "-y", "-p", "-S"))
        order = list(range(len(vols)))
        if rnd.random() < 0.1:
            rnd.shuffle(order)
        log.insert(0, f"seed {seed}: {d.path}, volumes of {d.sizes} pages, files end at {d.ends}, devices of {dev}, "
                   f"dirty {d.dirty}, fsck_advfs {how}, order {[i + 1 for i in order]}")
        kept, said, again = [], [], []
        first = saved(tools[1], [vols[i] for i in order], d.files, fast)[3]     # before any repair
        less = []       # pages that were right in that copy, and are not after the repair
        for k, fsck in enumerate(tools):
            mine = [f"{work}/{'old' if k == 0 else 'new'}-{i + 1}.img" for i in range(len(vols))]
            for v, m in zip(vols, mine):
                subprocess.run(["cp", "--reflink=auto", "--sparse=always", v, m], check=True)
            mine = [mine[i] for i in order]
            rc = None
            if how != "-S":
                r = subprocess.run(["timeout", "-k", "5", "120", fsck, how, *mine], capture_output=True, text=True, errors="replace")
                rc = r.returncode
                log.append(f"--- {'old' if k == 0 else 'new'} {how}: exit {rc}\n" + "\n".join((r.stdout + r.stderr).splitlines()[:40]))
                if k and (rc not in (0, 1, 4, 8) or re.search("Sanitizer|runtime error", r.stderr)):
                    bad.append("the new program crashes or hangs")
                if rc in (0, 1):
                    r = subprocess.run(["timeout", "-k", "5", "120", fsck, "-n", *mine], capture_output=True, text=True, errors="replace")
                    if r.returncode:
                        log.append(f"--- {'old' if k == 0 else 'new'} -n afterwards: exit {r.returncode}\n" + "\n".join((r.stdout + r.stderr).splitlines()[:20]))
                        tally[f"{'old' if k == 0 else 'new'}: said repaired, but was not"] += 1
                        if k:
                            bad.append("the new program says repaired, the next check says no")
            files, cut, r, now = saved(fsck, mine, d.files, fast)
            less.append(sorted(first - now))
            if rc in (0, 1) and less[-1]:
                tally[f"{'old' if k == 0 else 'new'} {how}: repaired, but pages are lost that -S has copied before"] += 1
            if k and (r.returncode not in (0, 1, 4, 8) or re.search("Sanitizer|runtime error", r.stderr)):
                bad.append("the new program crashes or hangs with -S")
            kept.append(files)
            said.append(rc)
            again.append(cut)
        tally["cases"] += 1
        tally[f"cases with {how}"] += 1
        tally[f"exit {how}: old {said[0]}, new {said[1]}"] += 1
        lost, won = kept[0] - kept[1], kept[1] - kept[0]
        log.append(f"--- {len(d.files)} files: {len(kept[0])} right with old, {len(kept[1])} with new")
        for k in (0, 1):
            if less[k]:
                log.append(f"{'old' if k == 0 else 'new'}: {len(less[k])} of {len(first)} pages that -S copied before are lost, of files " + ", ".join(sorted({f"{f:x}" for f, _ in less[k]})[:20]))
        if lost:
            tally["files that only old keeps"] += len(lost)
            tally[f"cases where old keeps more, {how}"] += 1
            bad.append(f"files that only the old program keeps, {how}, exit {said[0]} and {said[1]}")
            log.append("only old: " + ", ".join(f"{f} (new has {again[1].get(f, 'no file')})" for f in sorted(lost)[:20]))
        if said[0] in (0, 1) and said[1] not in (0, 1):
            tally["old repairs, new refuses"] += 1
            if kept[0] == set(d.files) and not less[0]:
                bad.append(f"the new program refuses what the old one repairs without a loss, {how}")
        if won:
            tally["files that only new keeps"] += len(won)
            tally[f"cases where new keeps more, {how}"] += 1
        if kept[0] != set(d.files) or kept[1] != set(d.files):
            tally["cases with lost files"] += 1
        if bad:
            c = f"{res}/case-{seed}"
            os.makedirs(c, exist_ok=True)
            open(f"{c}/log.txt", "w").write("\n".join(log) + "\n")
            for v in vols:
                subprocess.run(["zstd", "-q", "-f", "-3", v, "-o", f"{c}/{os.path.basename(v)}.zst"])
    except Exception as e:
        bad.append(f"the test itself: {type(e).__name__}: {e}")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    return seed, bad, tally, log[0] if log else ""

def run(much, seed, top, old, new, res, jobs=8):
    doms = [Domain(f"{top}/{x}") for x in sorted(os.listdir(top)) if os.path.exists(f"{top}/{x}/base.json")]
    os.makedirs(res, exist_ok=True)
    print(f"{len(doms)} domains, {sum(len(d.sizes) > 1 for d in doms)} with more than one volume", flush=True)
    many = int(much[:-1]) if much.endswith("n") else 0
    stop, total, kinds = time.time() + (0 if many else int(much)), collections.Counter(), collections.Counter()
    def seeds():
        s = seed
        while s < seed + many or time.time() < stop:
            yield s, doms, (old, new), res
            s += 1
    with multiprocessing.Pool(jobs) as pool:
        for s, bad, tally, first in feed(pool, seeds(), jobs):
            total += tally
            for b in dict.fromkeys(bad):
                kinds[b] += 1
                if kinds[b] <= 12:
                    print(f"FAIL {b}: {first}", flush=True)
    for k, v in sorted(total.items()):
        print(f"  {v:8} {k}")
    for k, v in kinds.most_common():
        print(f"FAIL {v} times: {k}")
    return 1 if kinds else 0

def feed(pool, args, jobs):
    """As imap_unordered, but it takes only as many as it can work on"""
    left = collections.deque()
    for a in args:
        left.append(pool.apply_async(one, (a,)))
        while len(left) >= jobs * 2:
            yield left.popleft().get()
    while left:
        yield left.popleft().get()

if __name__ == "__main__":
    if sys.argv[1] == "make":
        make(int(sys.argv[2]), int(sys.argv[3]), sys.argv[4])
    else:
        sys.exit(run(sys.argv[2], int(sys.argv[3]), *sys.argv[4:8], int((sys.argv[8:] or [8])[0])))
