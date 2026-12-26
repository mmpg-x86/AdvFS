#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Volumes of version 5 with files of all kinds, mounted read-only. The program
# that makes them shares no code with the module or the tools, only the text of
# the design. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-read.sh
set -u
M=/mnt/test W=/mnt/v5
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=1g none $W || exit 1

cat > /tmp/v5img.py <<'P'
"""v5img.py make <dir> <block size> <volumes> [replay] [copy]
   v5img.py check <dir> <mountpoint> <fileset>
   v5img.py damage <dir> <seed>         valid checksums, and wrong contents
   v5img.py walk <mountpoint>           use all files, with any result"""
import hashlib, json, os, random, stat, struct, sys

TAB = []
for i in range(256):
    for _ in range(8):
        i = i >> 1 ^ (0x82F63B78 if i & 1 else 0)
    TAB.append(i)

def crc32c(data, crc=0):
    crc ^= 0xFFFFFFFF
    for b in bytes(data):
        crc = TAB[(crc ^ b) & 255] ^ crc >> 8
    return crc ^ 0xFFFFFFFF

HOLE, UNWRITTEN = 1 << 60, 1 << 61
NONE = (1 << 64) - 1
UUID = bytes(range(0x40, 0x50))
FIFO, CHR, DIR, BLK, REG, LNK, SOCK = 1, 2, 4, 6, 8, 10, 12
MIB = 1 << 20

def pad8(b):
    return bytes(b) + bytes(-len(b) % 8)

def addr(vd, blk):
    return vd << 52 | blk

def merge(pieces):
    out = []
    for off, n, at in pieces:
        if out and out[-1][2] + out[-1][1] == at:
            out[-1] = out[-1][0], out[-1][1] + n, out[-1][2]
        else:
            out.append((off, n, at))
    return out

class Image:
    def __init__(self, out, bs, nvols, replay, copy):
        self.out, self.bs, self.nvols = out, bs, nvols
        self.replay, self.copy = replay, copy
        self.rnd = random.Random(bs + nvols)
        self.f, self.nblk, self.used, self.next = {}, {}, {}, {}
        self.cells, self.cellblk = {}, {}
        self.meta = {}                  # (vd, blk) -> block without checksum
        self.trees = set()
        self.log_len = {4096: 2, 16384: 8, 65536: 32}[bs] * MIB
        size = max(160 * MIB, 8 * self.log_len)
        for vd in range(1, nvols + 1):
            self.f[vd] = open(f"{out}/vol{vd}.img", "wb+")
            self.nblk[vd] = size // bs + 5 * vd     # not a round number
            self.f[vd].truncate(self.nblk[vd] * bs)
            self.used[vd] = set(range(262144 // bs))
            self.used[vd].add(self.nblk[vd] // 2 + 7)
            self.next[vd] = 262144 // bs
        self.far = {vd: (n * bs // 65536 - 1) * 65536 for vd, n in
                    self.nblk.items()}
        for vd in self.f:
            self.used[vd] |= {(self.far[vd] + i) // bs for i in range(0, 65536, bs)}
        self.log = 8 * MIB // bs
        self.used[1] |= set(range(self.log, self.log + self.log_len // bs))
        self.per = min((bs - 128) // 496, 128)
        self.fixed = {vd: [None] * 8 for vd in self.f}
        self.free_cells = {vd: [] for vd in self.f}
        self.nr_cell_blks = {vd: 2 for vd in self.f}
        for vd in self.f:
            self.cells[vd] = {}
            self.free_cells[vd] = [(1, i) for i in range(8, self.per)]

    # ---- blocks
    def alloc(self, n=1, vd=None, gap=False):
        vd = vd or self.rnd.randint(1, self.nvols)
        at = self.next[vd] + (self.rnd.randint(1, 3) if gap else 0)
        while any(b in self.used[vd] for b in range(at, at + n)):
            at += 1
        assert at + n < self.nblk[vd]
        self.used[vd] |= set(range(at, at + n))
        self.next[vd] = at + n
        return vd, at

    def write(self, vd, blk, data):
        self.f[vd].seek(blk * self.bs)
        self.f[vd].write(data)

    def put(self, vd, blk, magic, fileset, file, reuse, pos, body):
        head = struct.pack("<4sI16sQQIIQQQ56x", magic, 0, UUID, addr(vd, blk),
                           file, reuse, 0, 0, pos, fileset)
        assert len(head) == 128 and len(body) <= self.bs - 128, len(body)
        self.meta[vd, blk] = head + bytes(body) + bytes(self.bs - 128 - len(body))

    # ---- cells
    def new_cell(self, vd=None):
        vd = vd or self.rnd.randint(1, self.nvols)
        if not self.free_cells[vd]:
            blk = self.nr_cell_blks[vd]
            self.nr_cell_blks[vd] += 1
            self.free_cells[vd] = [(blk, i) for i in range(self.per)]
        return (vd,) + self.free_cells[vd].pop(0)

    def chain(self, fileset, file, reuse, lists, first=None):
        """One cell for each list of records. Returns the address of the first."""
        at = [first or self.new_cell()]
        at += [self.new_cell(1 if first else None) for _ in lists[1:]]
        num = [a[0] << 52 | a[1] << 7 | a[2] for a in at]
        for i, recs in enumerate(lists):
            body = b"".join(pad8(r) for r in recs)
            assert len(body) <= 456, (file, len(body))
            nxt = num[i + 1] if i + 1 < len(num) else 0
            cell = struct.pack("<QQQIHHB7x", file, fileset, nxt, reuse, i,
                               len(body), 2 if i else 1) + body
            self.cells[at[i][0]][at[i][1:]] = cell + bytes(496 - len(cell))
        return num[0]

    @staticmethod
    def rec(kind, body, version=1, unknown=0):
        return struct.pack("<HHBBxx", kind, 8 + len(body), version, unknown) + bytes(body)

    @staticmethod
    def file_rec(m, blks, extents):
        t = lambda k: m.get(k, (1700000000, 5))
        times = [t(k) for k in ("atime", "mtime", "ctime", "btime")]
        body = struct.pack("<QQqqqqIIIIQQQIIIIIHHIIII32x", m["size"], blks,
            *[x[0] for x in times], *[x[1] for x in times], 1, extents,
            m["parent"], m["parent_reuse"], m["nlink"], m["uid"], m["gid"], 0,
            m["type"] << 12 | m["mode"], 0, m["flags"], *m.get("rdev", (0, 0)), 0)
        assert len(body) == 160
        return Image.rec(1, body)

    # ---- pieces
    def map_recs(self, fileset, file, reuse, pieces, fanout, vd=None):
        """The record for [(offset, length, address)], and blocks of the tree"""
        if not pieces:
            return None, 0
        end = pieces[-1][0] + pieces[-1][1]
        ents = [(o, a) for o, n, a in pieces]
        if not fanout:
            body = b"".join(struct.pack("<QQ", *e) for e in ents)
            return self.rec(2, body + struct.pack("<QQ", end, 0)), 0
        level, blks, count = 0, 0, len(ents)
        while True:
            parts = [ents[i:i + fanout] for i in range(0, len(ents), fanout)]
            at = [self.alloc(1, vd, True) for _ in parts]
            for i, p in enumerate(parts):
                last = i == len(parts) - 1
                e = parts[i + 1][0][0] if not last else NONE if level else end
                right = 0 if last else addr(*at[i + 1])
                body = struct.pack("<HBBIQQQ32x", 1, 1, level, len(p), p[0][0],
                                   e, right)
                body += b"".join(struct.pack("<QQ", *x) for x in p)
                self.put(*at[i], b"AV5T", fileset, file, reuse, 0, body)
                self.trees.add(at[i])
                blks += 1
            ents = [(p[0][0], addr(*a)) for p, a in zip(parts, at)]
            level += 1
            if len(parts) == 1:
                return self.rec(3, struct.pack("<QBB6xQ", ents[0][1], level, 1,
                                               count)), blks

    # ---- attributes
    def attr(self, space, name, value):
        """The bytes of the record, and blocks"""
        blks = 0
        head = struct.pack("<BBHIII", space, len(name),
                           len(value) > min(self.bs // 4, 4096), len(value),
                           crc32c(value), 0) + pad8(name)
        if len(value) <= min(self.bs // 4, 4096):
            return head, value, 1, 0
        out, off = b"", 0
        total = -(-len(value) // self.bs)
        while off < total:
            n = min(self.rnd.randint(1, 2), total - off)
            vd, blk = self.alloc(n, None, True)
            data = value[off * self.bs:(off + n) * self.bs]
            # what is behind the value has to be ignored
            self.write(vd, blk, data + b"\xEE" * (n * self.bs - len(data)))
            out += struct.pack("<QQ", off, addr(vd, blk))
            off += n
            blks += n
        return head, out + struct.pack("<QQ", total, 0), 16, blks

    def pack(self, first, attrs, tiny):
        """Spread records over cells"""
        cells, room = [list(first)], 456 - sum(len(pad8(r)) for r in first)
        def new():
            nonlocal room
            cells.append([])
            room = 456
        def add(r):
            nonlocal room
            cells[-1].append(r)
            room -= len(pad8(r))
            assert room >= 0
        off = 0
        while off < len(tiny):
            if room < 40:
                new()
            n = min(room - 16, len(tiny) - off, self.rnd.choice([7, 100, 440]))
            add(self.rec(4, struct.pack("<II", off, 0) + tiny[off:off + n]))
            off += n
        for head, data, unit, _ in attrs:
            if room < 8 + len(head) + 32:
                new()
            n = min((room - 8 - len(head)) // unit * unit, len(data))
            add(self.rec(5, head + data[:n]))
            while n < len(data):
                new()
                k = min(440 // unit * unit, len(data) - n)
                add(self.rec(6, struct.pack("<II", n, 0) + data[n:n + k]))
                n += k
        return cells

    # ---- the filesystem
    def bits(self, full):
        b = bytearray(self.bs - 128)
        for i in full:
            b[i // 8] |= 1 << i % 8
        return b

    def directory(self, file, reuse, entries, vd=1):
        """A file directory. entries: number -> (cell, reuse). Its pieces"""
        per = (self.bs - 128) // 16
        n = max(entries) // per + 1
        at = [self.alloc(1, vd) for _ in range(n + 1)]
        full = [0]
        for k in range(n):
            body = b"".join(struct.pack("<QII", *entries.get(i, (0, 0)), 0)
                            for i in range(k * per, (k + 1) * per))
            if all(i in entries for i in range(max(16, k * per), (k + 1) * per)):
                full.append(k + 1)
            self.put(*at[k + 1], b"AV5F", 0, file, reuse, k + 1, body)
        self.put(*at[0], b"AV5M", 0, file, reuse, 0, self.bits(full))
        return merge([(i, 1, addr(*a)) for i, a in enumerate(at)])

    def finish(self, sets):
        bs = self.bs
        meta = lambda size: {"size": size, "type": REG, "mode": 0o600, "nlink": 1,
            "uid": 0, "gid": 0, "flags": 0, "parent": 0, "parent_reuse": 0}
        def whole_file(pieces):
            blks = sum(p[1] for p in pieces if p[2] != HOLE)
            end = pieces[-1][0] + pieces[-1][1] if pieces else 0
            return self.file_rec(meta(end * bs), blks, len(pieces))
        def fixed(vd, n, pieces):
            recs = [whole_file(pieces)]
            if pieces:
                recs.append(self.map_recs(0, 0, 0, pieces, 0)[0])
            self.chain(0, vd * 256 + n, 0, [recs], (vd, 1, n))
        # filesets
        entries = {}
        for num, s in sets.items():
            reuse = 10 + num
            pieces = self.directory((1 << 32) + num, reuse, s["entries"])
            recs = [whole_file(pieces),
                    self.map_recs(0, 0, 0, pieces, 0)[0],
                    self.rec(7, struct.pack("<64sQQ32xI12xqQQII", s["name"].encode(),
                        len(s["entries"]), s["blks"], s["flags"], 0, 0, 0, 0, 0))]
            entries[num] = self.chain(0, (1 << 32) + num, reuse, [recs],
                                      self.new_cell(1)), reuse
        fixed(1, 4, self.directory(260, 0, entries))
        fixed(1, 3, [])
        # volumes
        vols = [struct.pack("<HHIQQ16x", vd, 1, 0, self.nblk[vd], 70 + vd)
                for vd in self.f]
        table = [self.rec(10, struct.pack("<HHI", i, len(vols[i:i + 2]), 0) +
                 b"".join(vols[i:i + 2])) for i in range(0, len(vols), 2)]
        fs = self.rec(9, struct.pack("<QqIHH64s40x", 80, 1700000000, 0,
                                     self.nvols, 0, b"test"))
        self.chain(0, 262, 0, [[fs, table[0]]] + [[t] for t in table[1:]], (1, 1, 6))
        copies = {}
        for vd in self.f:
            self.chain(0, vd * 256 + 5, 0, [[self.rec(8, struct.pack("<QHHIQ40x",
                self.nblk[vd] // 20, vd, self.nvols, 0, 70 + vd)),
                self.rec(11, bytes(64))]], (vd, 1, 5))
            at = [self.alloc(1, vd) for _ in range(self.nr_cell_blks[vd])]
            copy = self.nblk[vd] // 2 + 7
            copies[vd] = at[1][1], copy
            pieces = merge([(i, 1, addr(*a)) for i, a in enumerate(at)])
            fixed(vd, 0, pieces)
            # free space
            group = (bs - 128) * 8
            nmap = -(-self.nblk[vd] // group)
            assert nmap <= (bs - 128) // 24
            _, bitmap = self.alloc(nmap, vd)
            _, summary = self.alloc(2, vd)
            fixed(vd, 1, [(0, nmap, addr(vd, bitmap))])
            fixed(vd, 2, [(0, 1, addr(vd, summary)), (1, (1 << 32) - 1, HOLE),
                          (1 << 32, 1, addr(vd, summary + 1))])
            areas = b""
            for m in range(nmap):
                used = [b in self.used[vd] or b >= self.nblk[vd]
                        for b in range(m * group, (m + 1) * group)]
                runs, n = [], 0
                for u in used + [True]:
                    if u and n:
                        runs.append(n)
                    n = 0 if u else n + 1
                tree = any(m * group <= b < (m + 1) * group for v, b in self.trees
                           if v == vd)
                head = used.index(True) if True in used else group
                tail = used[::-1].index(True) if True in used else group
                areas += struct.pack("<IIIIII", sum(runs), max(runs or [0]), head,
                                     tail, len(runs), tree)
                self.put(vd, bitmap + m, b"AV5B", 0, vd * 256 + 1, 0, m,
                         self.bits(i for i, u in enumerate(used) if u))
            self.put(vd, summary, b"AV5S", 0, vd * 256 + 2, 0, 0,
                     struct.pack("<IB3xQ", 1, 1, nmap))
            self.put(vd, summary + 1, b"AV5S", 0, vd * 256 + 2, 0, 1 << 32, areas)
            # cells
            full = [0]
            for i, (_, b) in enumerate(at[1:], 1):
                c = [self.cells[vd].get((i, k)) for k in range(self.per)]
                if all(c[8:] if i == 1 else c):
                    full.append(i)
                body = b"".join(x or bytes(496) for x in c)
                self.put(vd, b, b"AV5C", 0, vd * 256, 0, i, body)
                if i == 1:
                    self.put(vd, copy, b"AV5C", 0, vd * 256, 0, i, body)
            self.put(*at[0], b"AV5M", 0, vd * 256, 0, 0, self.bits(full))
        self.write_all(copies)

    def seal(self, b, seq=0):
        b = b[:4] + bytes(4) + b[8:48] + struct.pack("<Q", seq) + b[56:]
        return b[:4] + struct.pack("<I", crc32c(b)) + b[8:]

    def write_all(self, copies):
        logged = []
        if self.replay:
            logged = self.rnd.sample(sorted(self.meta), min(len(self.meta),
                                     self.log_len // 8 // self.bs))
            # and the cells that all begins with, which have a copy
            cells = [(vd, blk) for vd, two in copies.items() for blk in two]
            logged = [at for at in logged if at not in cells] + cells
        for (vd, blk), data in self.meta.items():
            if (vd, blk) in logged:
                old = bytearray(data)
                old[128:] = bytes(b ^ 0x55 for b in old[128:])
                self.write(vd, blk, self.seal(bytes(old), 1))
            else:
                self.write(vd, blk, self.seal(data))
        if self.copy:
            for vd in self.f:
                self.write(vd, copies[vd][0], b"damaged!" * 64)
        self.write_log([(at, self.meta[at]) for at in logged])
        for vd, f in self.f.items():
            for pos in (self.far[vd], 196608, 131072):
                h = struct.pack("<4sIQQ16s16sQIIHHIQQQQQQQQH6x16sQQ324x",
                    struct.pack("<I", MAGIC), 2, 3, pos, UUID, UUID, self.nblk[vd],
                    self.bs, UNIT, vd, 0, 0, 0, 0, 0, self.log if vd == 1 else 0,
                    self.log_len // self.bs if vd == 1 else 0, copies[vd][0],
                    self.far[vd], self.nblk[vd] * self.bs, 1, bytes(range(16)),
                    70 + vd, copies[vd][1])
                assert len(h) == 508
                f.seek(pos)
                f.write(h + struct.pack("<I", crc32c(h)))
            f.close()

    def write_log(self, blocks):
        """An empty segment, and then one with half of the blocks each"""
        ring = self.log_len // 4096 - 2 * (UNIT // 4096)
        pos, prev = 0, 0
        start = self.log * self.bs + UNIT
        half = len(blocks) // 2
        parts = [[]] + ([blocks[:half], blocks[half:]] if blocks else [])
        for seq, part in enumerate(parts, 1):
            recs = b""
            for (vd, blk), data in part:
                data = self.seal(data, seq)
                recs += struct.pack("<HHIH6xQ", 1, 0, 24 + self.bs, vd, blk) + data
            slen = 64 + len(recs)
            pages = -(-(slen + 32) // 4032)
            pages = -(-pages // (UNIT // 4096)) * (UNIT // 4096)
            stream = struct.pack("<4sHHQQIIQQQII", b"AVLS", 1, 64, seq, pos, pages,
                prev, seq - 1, seq, seq, len(part), 0) + recs
            crcs = b""
            for i in range(pages):
                body = stream[i * 4032:(i + 1) * 4032]
                page = struct.pack("<4sI16sQQIII12x", b"AVLP", 0, UUID, 7, seq, i,
                                   pages, len(body)) + body
                page += bytes(4096 - len(page))
                if i == pages - 1:
                    page = page[:-32] + struct.pack("<4sIQQII", b"AVLF", pages, seq,
                                                    slen, crc32c(crcs), 0)
                prev = crc32c(page)
                crcs += struct.pack("<I", prev)
                page = page[:4] + struct.pack("<I", prev) + page[8:]
                self.f[1].seek(start + (pos + i) * 4096)
                self.f[1].write(page)
            pos += pages
        assert pos < ring
        for which in (0, 1):
            a = struct.pack("<4sI16sQQQQQIIIIIIQ28x", b"AVLA", 1, UUID, 9, 7, 0, 1,
                ring, 0 if blocks else 1, which, UNIT, min(ring // 4, 16384) //
                (UNIT // 4096) * (UNIT // 4096), 4, 0, 1)
            assert len(a) == 124
            self.f[1].seek(self.log * self.bs + (which and UNIT + ring * 4096))
            self.f[1].write(a + struct.pack("<I", crc32c(a)))

UNIT = 4096
MAGIC = 0

class Set:
    """The files of a fileset"""
    def __init__(self, im, num, name):
        self.im, self.num, self.name = im, num, name
        self.n = 16 + im.rnd.randint(0, 3)
        self.files, self.entries, self.blks = {}, {}, 0
        self.add("", DIR, mode=0o755, number=2)

    def add(self, path, kind, number=0, link=None, **k):
        """path: bytes are kept as they are"""
        if link is not None:
            f = self.files[link]
            f["m"]["nlink"] += 1
        else:
            if not number:
                number, self.n = self.n, self.n + 1
            m = dict(type=kind, mode=0o644, uid=0, gid=0, nlink=2 if kind == DIR
                     else 1, size=0, flags=0)
            m.update({x: k.pop(x) for x in list(k) if x in m or x in ("rdev",
                      "atime", "mtime", "ctime", "btime")})
            f = dict(m=m, number=number, reuse=self.im.rnd.randint(1, 9), kids=[],
                     k=k)
        self.files[path] = f
        if path:
            dirname, _, base = path.rpartition("/")
            up = self.files[dirname]
            up["kids"].append((base, f))
            if link is None:
                f["m"].update(parent=up["number"], parent_reuse=up["reuse"])
                if kind == DIR:
                    up["m"]["nlink"] += 1
        else:
            f["m"].update(parent=2, parent_reuse=f["reuse"])

    def write_folder(self, f):
        im, bs = self.im, self.im.bs
        blocks, cur, room = [], None, 0
        def ent(num, reuse, length, name, kind):
            return struct.pack("<QIHBB", num, reuse, length, len(name), kind) + name
        def start():
            nonlocal cur, room
            cur, room = [], bs - 144
            blocks.append(cur)
        def add(num, reuse, name, kind, extra=0):
            nonlocal room
            n = (16 + len(name) + 7) // 8 * 8 + extra
            cur.append(pad(ent(num, reuse, n, name, kind), n))
            room -= n
        pad = lambda b, n: b + bytes(n - len(b))
        start()
        add(f["number"], f["reuse"], b".", DIR)
        add(f["m"]["parent"], f["m"]["parent_reuse"], b"..", DIR)
        for name, kid in f["kids"]:
            name = os.fsencode(name)
            if room < 16 + 264 + 48:
                if room:
                    add(0, 0, b"", 0, room - 16)
                start()
            if im.rnd.random() < 0.2:       # a free one before it
                add(0, 0, b"", 0, im.rnd.choice([0, 8, 16]))
                cur[-1] = cur[-1][:16] + b"\xAA" * (len(cur[-1]) - 16)
            add(kid["number"], kid["reuse"], name, kid["m"]["type"],
                im.rnd.choice([0, 0, 8]))
        if room:
            add(0, 0, b"", 0, room - 16)
        pieces = []
        for i, b in enumerate(blocks):
            at = im.alloc(1, None, i % 3 == 0)
            free = [len(e) for e in b if e[:8] == bytes(8)]
            im.put(*at, b"AV5D", self.num, f["number"], f["reuse"], i,
                   struct.pack("<H14x", max(free or [0]) % 65536) + b"".join(b))
            pieces.append((i, 1, addr(*at)))
        f["m"]["size"] = len(blocks) * bs
        return merge(pieces), len(blocks)

    def write_data(self, f, data, layout):
        """layout: [(blocks, kind)] with kind "d", "h" or "u" """
        im, bs = self.im, self.im.bs
        pieces, off, blks = [], 0, 0
        for n, kind in layout:
            if kind == "h":
                pieces.append((off, n, HOLE))
            else:
                vd, blk = im.alloc(n, None, True)
                blks += n
                if kind == "u":
                    im.write(vd, blk, b"\xDD" * (n * bs))
                else:
                    d = data(off * bs, n * bs)
                    im.write(vd, blk, d + b"\xCC" * (n * bs - len(d)))
                pieces.append((off, n, addr(vd, blk) | (UNWRITTEN if kind == "u"
                                                        else 0)))
            off += n
        return pieces, blks

    def done(self):
        im, manifest, seen = self.im, {}, {}
        for path, f in self.files.items():
            m, k = f["m"], f["k"]
            if f["number"] in seen:
                manifest[path] = manifest[seen[f["number"]]]
                continue
            seen[f["number"]] = path
            tiny, pieces, blks, want = b"", [], 0, {}
            if m["type"] == DIR:
                pieces, blks = self.write_folder(f)
                want["names"] = sorted(n for n, _ in f["kids"])
            elif "tiny" in k:
                tiny = k["tiny"]
                m["size"] = len(tiny)
                want["sum"] = hashlib.sha256(tiny).hexdigest()
                want["tiny"] = True
            elif "layout" in k:
                size, bs = m["size"], im.bs
                blob, holes, off = {}, [], 0
                def data(at, n):
                    n = max(0, min(n, size - at))
                    blob[at] = im.rnd.randbytes(n)
                    return blob[at]
                pieces, blks = self.write_data(f, data, k["layout"])
                h = hashlib.sha256()
                if size < 1 << 30:
                    whole = bytearray(size)
                    for at, b in blob.items():
                        whole[at:at + len(b)] = b
                    h.update(whole)
                    want["sum"] = h.hexdigest()
                want["parts"] = [(at, hashlib.sha256(b).hexdigest(), len(b))
                                 for at, b in blob.items() if b]
                want["holes"] = [(o * bs, n * bs) for o, n, a in pieces
                                 if a & (HOLE | UNWRITTEN)]
            elif m["type"] == REG:
                want["sum"] = hashlib.sha256(bytes(m["size"])).hexdigest()
            if m["type"] == LNK:
                want["target"] = os.fsdecode(tiny or k["target"])
                if not tiny:
                    b = k["target"]
                    m["size"] = len(b)
                    pieces, blks = self.write_data(f, lambda a, n: b[a:a + n],
                                                   [(-(-len(b) // im.bs), "d")])
            attrs = [im.attr(*a) for a in k.get("attrs", [])]
            fan = k.get("fanout", 0 if len(pieces) < 16 else 20)
            rec, tree = im.map_recs(self.num, f["number"], f["reuse"], pieces, fan)
            total = blks + tree + sum(a[3] for a in attrs)
            self.blks += total
            first = [im.file_rec(m, total, len(pieces))]
            first += [rec] if rec else []
            first += k.get("recs", [])
            cells = im.pack(first, attrs, tiny)
            self.entries[f["number"]] = im.chain(self.num, f["number"], f["reuse"],
                                                 cells), f["reuse"]
            want.update({x: m.get(x) for x in ("type", "mode", "uid", "gid", "nlink",
                "size", "atime", "mtime", "ctime", "btime", "rdev", "flags")})
            want.update(ino=f["number"], blocks=total * im.bs // 512,
                        error=k.get("error"),
                        attrs=[(s, os.fsdecode(n), v.hex())
                               for s, n, v in k.get("attrs", [])])
            manifest[path] = want
        return manifest

def acl(*entries):
    return struct.pack("<I", 2) + b"".join(struct.pack("<HHI", *e) for e in entries)

ACL = acl((1, 6, NONE & 0xFFFFFFFF), (2, 7, 1234), (4, 4, 0xFFFFFFFF),
          (16, 6, 0xFFFFFFFF), (32, 4, 0xFFFFFFFF))

def make(out, bs, nvols, *more):
    global UNIT, MAGIC
    MAGIC = V5MAGIC
    UNIT = 16384 if bs == 16384 else 4096
    im = Image(out, bs, nvols, "replay" in more, "copy" in more)
    rnd = im.rnd
    s = Set(im, 1, "root")
    s.add("empty", REG, mode=0o4711, uid=100000, gid=4000000000,
          mtime=(-5, 999999999), atime=(1 << 33, 1), ctime=(0, 0), btime=(77, 7))
    s.add("no-btime", REG, btime=(0, 0))
    limit = min(bs // 2, 4096)
    for n in (1, 7, 8, 255, 256, 1000, limit - 1, limit):
        s.add(f"tiny-{n}", REG, tiny=rnd.randbytes(n))
    s.add("only-hole", REG, size=3 * bs + 5)
    s.add("one", REG, size=1, layout=[(1, "d")])
    s.add("full", REG, size=2 * bs, layout=[(2, "d")])
    s.add("large", REG, size=9 * MIB + 123, layout=[(3 * MIB // bs, "d"),
          (5 * MIB // bs, "d"), (1 * MIB // bs + 1, "d")])
    s.add("behind-end", REG, size=bs + 9, layout=[(2, "d"), (3, "u"), (1, "h"),
                                                  (2, "u")])
    s.add("holes", REG, size=11 * bs - 100, layout=[(1, "h"), (2, "d"), (1, "u"),
          (3, "d"), (2, "h"), (2, "d")])
    s.add("hole-at-end", REG, size=9 * bs + 1, layout=[(1, "d"), (9, "h")])
    s.add("unwritten", REG, size=4 * bs, layout=[(4, "u")])
    mix = lambda n: [(rnd.randint(1, 3), "dddhu"[rnd.randrange(5)] if i % 2 else "d")
                     for i in range(n)]
    for name, n, fan in (("tree-1", 1, 5), ("tree-leaf", 200, (bs - 192) // 16),
                         ("tree-2", 600, (bs - 192) // 16), ("tree-deep", 300, 3),
                         ("tree-8", 200, 2)):
        lay = mix(n if bs < 65536 else n // 4 + 1)
        if name == "tree-8":
            lay = lay[:130 if bs < 65536 else 40]
        s.add(name, REG, size=sum(x[0] for x in lay) * bs - 77, layout=lay, fanout=fan)
    s.add("far", REG, size=(1 << 45) + 5 * bs, layout=[(1, "d"),
          ((1 << 45) // bs - 1, "h"), (2, "d"), (1, "h"), (2, "d")])
    # folders
    s.add("dir", DIR, mode=0o2750, uid=5, gid=6)
    s.add("dir/file", REG, tiny=b"in a folder\n")
    s.add("dir/sub", DIR)
    s.add("dir/sub/deep", DIR, attrs=[(5, b"", ACL), (4, b"", ACL)])
    s.add("dir/sub/deep/link", REG, link="dir/file")
    s.add("n" * 255, REG, tiny=b"n")
    s.add(os.fsdecode(b"not-utf8-\xff\xfe"), REG, tiny=b"8")
    s.add("many", DIR)
    for i in range(1500):
        s.add(f"many/{i}-" + "x" * (i % 90), REG)
    # links, devices
    s.add("ln", LNK, mode=0o777, tiny=b"dir/file")
    s.add("ln-long", LNK, mode=0o777, tiny=b"./" * (limit // 2 - 20) + b"one")
    s.add("ln-block", LNK, mode=0o777, target=b"/" + b"y" * 3000)
    s.add("null", CHR, mode=0o666, rdev=(1, 3))
    s.add("disk", BLK, mode=0o660, rdev=(259, 1000000))
    s.add("fifo", FIFO)
    s.add("sock", SOCK)
    # attributes
    s.add("attrs", REG, tiny=b"with attributes", mode=0o664, attrs=[
        (1, b"a", b"short"), (1, b"empty", b""), (1, b"n" * 250, b"long name"),
        (1, b"some", rnd.randbytes(700)), (1, b"most", rnd.randbytes(min(bs // 4, 4096))),
        (1, b"blocks", rnd.randbytes(min(bs // 4, 4096) + 1)),
        (1, b"max", rnd.randbytes(65536)), (2, b"t", b"for root"),
        (3, b"test", b"security"), (4, b"", ACL)])
    s.add("many-attrs", REG, size=bs, layout=[(1, "d")], attrs=[
        (1, b"%d" % i, rnd.randbytes(i * 5)) for i in range(60)])
    s.add("ln-attr", LNK, mode=0o777, tiny=b"x", attrs=[(2, b"on-link", b"1")])
    # marks
    s.add("append", REG, flags=1)
    s.add("fixed", REG, flags=2 | 0x40)
    s.add("all-marks", REG, flags=0x7F)
    if "unknown" in more:
        s.add("unknown-read", REG, tiny=b"can be read", recs=[im.rec(200, b"?" * 9, 1, 1)])
        s.add("unknown-refuse", REG, recs=[im.rec(200, b"?", 1, 0)], error=95)
        s.add("unknown-mark", REG, tiny=b"new mark", flags=0x100)
    t = Set(im, 5, "home")
    t.add("other", REG, tiny=b"another fileset")
    t.add("blocks", REG, size=5 * bs, layout=[(5, "d")])
    all_sets = [(s, 0), (t, 0)]
    if "unknown" in more:
        all_sets.append((Set(im, 7, "newer"), 16))
    sets, result = {}, {}
    for x, flags in all_sets:
        result[x.name] = x.done()
        sets[x.num] = dict(name=x.name, entries=x.entries, blks=x.blks, flags=flags)
    im.finish(sets)
    free = sum(im.nblk[v] - len(im.used[v]) for v in im.f)
    json.dump(dict(sets=result, bs=bs, free=free, blocks=sum(im.nblk.values()),
                   reserve=sum(n // 20 for n in im.nblk.values())),
              open(f"{out}/files.json", "w"))

V5MAGIC = 0x53466441

SPACE = {1: "user.", 2: "trusted.", 3: "security.", 4: "system.posix_acl_access",
         5: "system.posix_acl_default"}

def check(d, mnt, name):
    want = json.load(open(f"{d}/files.json"))
    bs, bad = want["bs"], 0
    def is_(path, what, got, exp):
        nonlocal bad
        if got != exp:
            bad += 1
            if bad < 20:
                print(f"{path[:80]!r}: {what} is {str(got)[:200]}, not {str(exp)[:200]}")
    files = want["sets"][name]
    ns = lambda t: (t or (1700000000, 5))[0] * 10**9 + (t or (0, 5))[1]
    for path, w in files.items():
        p = os.path.join(mnt, path)
        try:
            st = os.lstat(p)
        except OSError as e:
            is_(path, "error", e.errno, w["error"])
            continue
        is_(path, "error", None, w["error"])
        for what, got, exp in (("mode", st.st_mode, w["type"] << 12 | w["mode"]),
                ("uid", st.st_uid, w["uid"]), ("gid", st.st_gid, w["gid"]),
                ("nlink", st.st_nlink, w["nlink"]), ("size", st.st_size, w["size"]),
                ("number", st.st_ino, w["ino"]), ("blocks", st.st_blocks, w["blocks"]),
                ("atime", st.st_atime_ns, ns(w["atime"])),
                ("mtime", st.st_mtime_ns, ns(w["mtime"])),
                ("ctime", st.st_ctime_ns, ns(w["ctime"])),
                ("block size", st.st_blksize, bs)):
            is_(path, what, got, exp)
        if w["rdev"]:
            is_(path, "device", [os.major(st.st_rdev), os.minor(st.st_rdev)], w["rdev"])
        attrs = {SPACE[s] + n: v for s, n, v in w["attrs"] if len(SPACE[s] + n) < 256}
        names = os.listxattr(p, follow_symlinks=False)
        is_(path, "list of attributes", sorted(names), sorted(attrs))
        for n in names:
            is_(path, n, os.getxattr(p, n, follow_symlinks=False).hex(), attrs.get(n))
        if w["type"] == DIR:
            is_(path, "names", sorted(os.listdir(p)), w["names"])
        elif w["type"] == LNK:
            is_(path, "target", os.readlink(p), w["target"])
        elif w["type"] == REG:
            with open(p, "rb") as f:
                if "sum" in w:
                    # in another order, and then all of it
                    f.seek(max(0, st.st_size - 5000))
                    f.read(100)
                    f.seek(0)
                    is_(path, "contents", hashlib.sha256(f.read()).hexdigest(), w["sum"])
                for at, sha, n in w.get("parts", []):
                    f.seek(at)
                    is_(path, f"contents at {at}", hashlib.sha256(f.read(n)).hexdigest(), sha)
                if path in ("holes", "hole-at-end"):
                    is_(path, "hole", os.lseek(f.fileno(), 0, os.SEEK_HOLE),
                        0 if path == "holes" else bs)
                    is_(path, "data", os.lseek(f.fileno(), 0, os.SEEK_DATA),
                        bs if path == "holes" else 0)
    v = os.statvfs(mnt)
    is_("statfs", "size", (v.f_bsize, v.f_blocks, v.f_bfree, v.f_bavail),
        (bs, want["blocks"], want["free"], want["free"] - want["reserve"]))
    try:
        open(os.path.join(mnt, "new"), "w")
        is_("new", "write", "possible", "an error")
    except OSError as e:
        is_("new", "error of a write", e.errno, 30)
    print(f"{len(files)} files, {bad} errors")
    return bad

def damage(d, seed):
    rnd = random.Random(int(seed))
    bs = json.load(open(f"{d}/files.json"))["bs"]
    found = {}
    names = sorted(n for n in os.listdir(d) if n.endswith(".img"))
    for name in names:
        with open(f"{d}/{name}", "rb") as f:
            for pos in range(262144, os.path.getsize(f.name), bs):
                f.seek(pos)
                magic = f.read(4)
                if magic[:3] == b"AV5":
                    found.setdefault(magic, []).append((name, pos, bs, 4))
                elif magic in (b"AVLP", b"AVLA"):
                    found.setdefault(magic, []).append((name, pos, 4096, 4))
    found[b"head"] = [(names[0], 131072, 512, 508)]
    # Each kind as often as any other
    for _ in range(rnd.choice([1, 3, 10, 40])):
        kind = rnd.choice(sorted(found))
        if kind == b"head" and rnd.random() < 0.8:
            continue
        name, pos, n, at = rnd.choice(found[kind])
        with open(f"{d}/{name}", "rb+") as f:
            f.seek(pos)
            b = bytearray(f.read(n))
            end = max(256, n - b[::-1].find(bytes([next((x for x in b[::-1] if x), 0)])))
            for _ in range(rnd.choice([1, 1, 2, 8])):
                k = rnd.randrange(8 if rnd.random() < 0.1 else min(128, n - 8), end) \
                    if end > 128 else rnd.randrange(8, end)
                how = rnd.randrange(4)
                if how == 0:
                    b[k] ^= 1 << rnd.randrange(8)
                elif how == 1:
                    b[k] = rnd.choice([0, 1, 127, 128, 255])
                else:
                    k &= ~7
                    new = rnd.choice([0, 1, NONE, 1 << 63, HOLE, addr(1, 70),
                        rnd.getrandbits(64), struct.unpack_from("<Q", b, k)[0] +
                        rnd.choice([-1, 1, 8, 1 << 32])])
                    struct.pack_into("<Q", b, k, new & NONE)
            b[at:at + 4] = bytes(4)
            c = crc32c(b[:508]) if at == 508 else crc32c(b)
            b[at:at + 4] = struct.pack("<I", c)
            f.seek(pos)
            f.write(b)

def walk(mnt):
    n = 0
    def quiet(f, *a, **k):
        try:
            return f(*a, **k)
        except (OSError, ValueError):
            return None
    os.statvfs(mnt)
    todo = [mnt]
    while todo and n < 6000:
        p, n = todo.pop(), n + 1
        st = quiet(os.lstat, p)
        for a in quiet(os.listxattr, p, follow_symlinks=False) or []:
            quiet(os.getxattr, p, a, follow_symlinks=False)
        if not st:
            continue
        if stat.S_ISDIR(st.st_mode) and p.count("/") < 12:
            todo += [os.path.join(p, x) for x in quiet(os.listdir, p) or []]
        elif stat.S_ISLNK(st.st_mode):
            quiet(os.readlink, p)
        elif stat.S_ISREG(st.st_mode):
            fd = quiet(os.open, p, os.O_RDONLY)
            if fd is None:
                continue
            for pos in range(0, min(st.st_size, 12 * MIB), MIB):
                quiet(os.pread, fd, MIB, pos)
            quiet(os.pread, fd, MIB, max(0, st.st_size - 1000))
            pos = 0
            for i in range(50):
                pos = quiet(os.lseek, fd, pos, os.SEEK_DATA if i % 2 else os.SEEK_HOLE)
                if pos is None:
                    break
            os.close(fd)
    print(f"{n} files")

if __name__ == "__main__":
    if sys.argv[1] == "damage":
        damage(*sys.argv[2:])
    elif sys.argv[1] == "walk":
        walk(sys.argv[2])
    elif sys.argv[1] == "make":
        make(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), *sys.argv[5:])
    else:
        sys.exit(check(*sys.argv[2:]) != 0)
P

bad=0 loops=
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
# attach <dir>: V is the first volume, and O the option with the others
attach() {
	loops= V= O=
	for f in "$1"/vol*.img; do
		l=$(losetup -f --show "$f") || return 1
		loops="$loops $l"
		if [ -z "$V" ]; then V=$l; else O=${O:+$O:}$l; fi
	done
	O=${O:+,volumes=$O}
}
detach() { [ -z "$loops" ] || losetup -d $loops; loops=; }
mnt() { mount -t advfs -o "ro$1" "$V" "${2:-$M}" 2>/tmp/err; }
sums() { cat "$1"/vol*.img | sha256sum; }
page=$(getconf PAGESIZE)

case_() {	# block size, volumes, more
	local bs=$1 d=$W/i name="$*"
	rm -rf $d; mkdir -p $d $M.2
	python3 /tmp/v5img.py make $d "$@" || { fail "$name: no image"; return; }
	attach $d || { fail "$name: no loop device"; return; }
	before=$(sums $d)
	dmesg -C
	if ! mnt ",fileset=root$O"; then
		if [ "$bs" -gt "$page" ] && dmesg | grep -q 'can only use up to'; then
			echo "$name: not with this kernel"
		else
			fail "$name: no mount: $(cat /tmp/err)"
		fi
		detach; return
	fi
	python3 /tmp/v5img.py check $d $M root || fail "$name: root"
	# The other fileset of the same filesystem, at the same time
	if mnt ",fileset=home$O" $M.2; then
		python3 /tmp/v5img.py check $d $M.2 home || fail "$name: home"
		umount $M
		echo 3 > /proc/sys/vm/drop_caches
		python3 /tmp/v5img.py check $d $M.2 home || fail "$name: home, alone"
		umount $M.2
	else
		fail "$name: no mount of home: $(cat /tmp/err)"; umount $M
	fi
	mnt "$O" && { fail "$name: mounted without the name of a fileset"; umount $M; }
	case $name in *unknown*)
		mnt ",fileset=newer$O" && { fail "$name: mounted a fileset with an unknown mark"; umount $M; }
		dmesg | grep -q 'fileset 7 has records or marks' || fail "$name: nothing says why" ;;
	esac
	mnt ",fileset=no$O" && { fail "$name: mounted a fileset that is not there"; umount $M; }
	if [ -n "$O" ]; then
		mnt ",fileset=root" && { fail "$name: mounted without its volumes"; umount $M; }
	fi
	# Many readers, and little memory
	if mnt ",fileset=root$O"; then
		for i in 1 2 3 4; do python3 /tmp/v5img.py walk $M > /dev/null & done
		for i in 1 2 3 4 5; do echo 3 > /proc/sys/vm/drop_caches; sleep 0.3; done
		wait
		python3 /tmp/v5img.py check $d $M root || fail "$name: root, again"
		umount $M
	fi
	# Without the replay files can be missing
	if mnt ",norecovery,fileset=root$O"; then
		python3 /tmp/v5img.py walk $M > /dev/null
		case $name in *replay*) ;; *)
			python3 /tmp/v5img.py check $d $M root || fail "$name: norecovery" ;;
		esac
		umount $M
	fi
	[ "$before" = "$(sums $d)" ] || fail "$name: the volume was written"
	detach
	echo "$name: done"
}

new_() {	# block size: an empty filesystem of mkfs, if it knows version 5
	rm -rf $W/i; mkdir $W/i
	truncate -s 200m $W/i/vol1.img
	if ! /opt/advfs/mkfs_advfs -x v5 -b $(($1 / 1024))k $W/i/vol1.img > /tmp/err 2>&1; then
		/opt/advfs/mkfs_advfs 2>&1 | grep -q -- '-x' &&
			fail "mkfs: $(cat /tmp/err)"
		return
	fi
	attach $W/i || { fail "no loop device"; return; }
	dmesg -C
	if mnt ""; then
		[ -z "$(ls -A $M)" ] || fail "mkfs $1: not empty"
		[ "$(stat -c '%F %i %h %o' $M)" = "directory 2 2 $1" ] ||
			fail "mkfs $1: root is $(stat $M)"
		df $M | tail -n 1
		umount $M; echo "mkfs $1: done"
	elif [ "$1" -le "$page" ]; then
		fail "mkfs $1: no mount: $(cat /tmp/err)"
	fi
	detach
}

if [ -z "${V5_DAMAGE:-}" ]; then
	for bs in 4096 16384 65536; do
		case_ $bs 1
		case_ $bs 3 replay
		case_ $bs 1 copy
		case_ $bs 1 copy replay
		case_ $bs 2 unknown
		new_ $bs
	done
fi

# Nothing of this has a right result, only the kernel must be fine
for seed in $(seq "${V5_SEED:-1}" $((${V5_SEED:-1} + ${V5_DAMAGE:-10} - 1))); do
	if [ $((seed % 20)) = 1 ] || [ ! -d $W/good ]; then
		rm -rf $W/good; mkdir $W/good
		set -- 4096 2; [ $((seed / 20 % 3)) = 1 ] && set -- 16384 2
		[ $((seed / 20 % 3)) = 2 ] && set -- 4096 1
		python3 /tmp/v5img.py make $W/good "$@" $([ $((seed / 20 % 2)) = 1 ] || echo replay)
	fi
	rm -rf $W/i; cp -r --sparse=always $W/good $W/i
	python3 /tmp/v5img.py damage $W/i $seed || fail "seed $seed"
	attach $W/i || { fail "no loop device"; break; }
	for o in fileset=root fileset=home fileset=root,norecovery; do
		if mnt ",$o$O"; then
			timeout 60 python3 /tmp/v5img.py walk $M > /tmp/walk ||
				fail "seed $seed, $o: $(tail -n 1 /tmp/walk)"
			echo "seed $seed, $o: $(cat /tmp/walk)"
			umount $M || fail "seed $seed, $o: umount"
		else
			echo "seed $seed, $o: no mount"
		fi
	done
	detach
done
umount $W
[ $bad = 0 ]
