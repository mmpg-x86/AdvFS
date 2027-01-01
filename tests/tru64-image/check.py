#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Check that an image from mktru64.py agrees with itself: free lists,
# the storage bitmap against all extent maps, the tag directories against
# the mcells, frag groups, directory pages and index files.  It does not
# show that the layout is right: it shares the constants of the writer.
"""Usage: check.py [-c] [-d] [-e] volume-1 [volume-2 ...]
       check.py -m volume
-c: after a crash, which can leave files with blocks behind their ends
    (a program can have reserved them too, with FALLOC_FL_KEEP_SIZE)
-d: there can be deleted files that still have blocks and mcells
-e: there can be extent records without extents, which a test has made
-m: only look if it was unmounted. If not, 1 is returned"""

import array
import mmap
import struct
import sys

NIL = 0xffffffff
PG = 8192
CRASHED = DELETED = EMPTY = False


class Bad(Exception):
    pass


def need(cond, *what):
    if not cond:
        raise Bad(' '.join(str(w) for w in what))


class Vol:
    def __init__(self, path):
        with open(path, 'rb') as f:
            # The size of a device is where it ends
            self.d = mmap.mmap(f.fileno(), f.seek(0, 2), access=mmap.ACCESS_READ)
        self.v4 = struct.unpack_from('<I', self.d, 32 * 512 + 12)[0] >> 27
        need(self.v4 in (2, 3, 4), 'version', self.v4)
        self.v4 = self.v4 == 4
        self.clust = 16 if self.v4 else 2
        self.seen = array.array('I', bytes(4 * (len(self.d) // (self.clust * 512))))
        self.owners = [None]            # seen has the numbers of these
        self.cells = set()

    def recs(self, off):
        out, o = [], off + 24
        while True:
            cnt, t = struct.unpack_from('<HB', self.d, o)
            need(o - off - 24 <= 264, 'records run out of the mcell')
            if not t:
                return out
            need(cnt >= 4, 'record size')
            out.append((t, self.d[o + 4:o + cnt]))
            o += (cnt + 3) & ~3

    def claim(self, blk, n, who):
        need(blk % self.clust == 0 and (blk + n) // self.clust <= len(self.seen),
             'blocks', blk, 'of', who)
        a, e = blk // self.clust, (blk + n) // self.clust
        had = self.seen[a:e]
        if any(had):
            i = next(i for i, k in enumerate(had) if k)
            need(False, 'block', (a + i) * self.clust, 'of', who, 'and',
                 self.owners[had[i]])
        if self.owners[-1] != who:
            self.owners.append(who)
        self.seen[a:e] = array.array('I', [len(self.owners) - 1]) * (e - a)


class Pages(dict):
    """The pages of a file, by number. Only where they are is in memory."""
    def __init__(self, vols):
        self.vols = vols

    def put(self, page, vd, off):
        dict.__setitem__(self, page, (off, vd))

    def __getitem__(self, page):
        off, vd = dict.__getitem__(self, page)
        return self.vols[vd - 1].d[off:off + PG]

    def get(self, page, default=None):
        return self[page] if page in self else default


def descs(b, cnt):
    return [struct.unpack_from('<2I', b, i * 8) for i in range(cnt)]


class Dom:
    def __init__(self, paths):
        self.vols = [Vol(p) for p in paths]
        self.v4 = self.vols[0].v4
        for i, v in enumerate(self.vols):
            v.idx = i + 1
            self.bmt(v)

    def rsvd(self, v, cell):
        return 32 * 512 + 16 + cell * 292

    def cell(self, vd, mc):
        v = self.vols[vd - 1]
        return v, v.pages[mc >> 5] * 512 + 16 + (mc & 31) * 292

    def bmt(self, v):
        cells = range(6) if self.v4 else (0, 1, 2, 3, 5)
        v.files = {}
        for c in cells:
            r = dict(v.recs(self.rsvd(v, c)))
            h = struct.unpack_from('<3I', r[1])
            n, x = struct.unpack_from('<2H', r[1], 56)
            m = [descs(r[1][60:], x)]
            vd, mc = h[1:]
            while vd:
                at = self.rsvd(v, mc) if mc < 32 else \
                    v.files[0][mc >> 5] * 512 + 16 + (mc & 31) * 292
                e = dict(v.recs(at))[5]
                m.append(descs(e[4:], struct.unpack_from('<H', e, 2)[0]))
                mc, vd = struct.unpack_from('<IH', v.d, at)
            need(len(m) == 1 or n == len(m), 'mcellCnt')
            pages = {}
            for d in m:
                for (p, b), (q, _) in zip(d, d[1:]):
                    if b < NIL - 1:
                        v.claim(b, (q - p) * 16, 'reserved %d' % c)
                        for i in range(q - p):
                            pages[p + i] = b + i * 16
            v.files[c] = pages
        v.pages = v.files[4 if self.v4 else 0]
        # the free lists
        v.free = set()
        v.deleted = {}
        first = 0 if self.v4 else 1
        end = NIL if self.v4 else 0
        head = v.recs(v.pages[first] * 512 + 16)[0]
        need(head[0] == 7, 'free list record')
        pg, listed = struct.unpack('<I', head[1])[0], set()
        while pg != end:
            need(pg not in listed, 'loop in the page list')
            listed.add(pg)
            pg, = struct.unpack_from('<I', v.d, v.pages[pg] * 512 + 4)
        for p in range(first, len(v.pages)):
            o = v.pages[p] * 512
            nf, _, cnt, pid = struct.unpack_from('<4I', v.d, o)
            need(pid & 0x7ffffff == p, 'pageId')
            need((cnt > 0) == (p in listed), 'page', p, 'list')
            for _ in range(cnt):
                need(nf >> 5 == p and nf not in v.free, 'free mcell')
                v.free.add(nf)
                c = o + 16 + (nf & 31) * 292
                need(v.d[c + 8:c + 24] == bytes(16), 'tag of a free mcell')
                nf, = struct.unpack_from('<I', v.d, c)
            need(nf == 0, 'end of the free cells')
        self.deleted(v, dict(v.recs(v.pages[first] * 512 + 16)).get(14, bytes(8)))

    def deleted(self, v, head):
        """The deferred delete list: tag, and tag of the fileset"""
        mc, prev = struct.unpack_from('<I', head)[0], 0
        while mc:
            need(DELETED and mc not in v.free, 'deleted file', mc)
            o = v.pages[mc >> 5] * 512 + 16 + (mc & 31) * 292
            r = dict(v.recs(o))
            state, = struct.unpack_from('<I', r[2])
            need(state in (0, 2), 'state of a deleted file')
            tag, stag = struct.unpack_from('<2I', v.d, o + 8), struct.unpack_from('<2I', v.d, o + 16)
            need((stag, tag) not in v.deleted, 'loop in the deleted files')
            v.deleted[stag, tag] = mc, state
            nxt, back = struct.unpack_from('<2I', r[1], 28)
            need(back == prev, 'list of deleted files')
            mc, prev = nxt, mc

    def use(self, vd, mc, tag, settag):
        v, o = self.cell(vd, mc)
        need(mc not in v.free and mc not in v.cells, 'mcell', vd, mc)
        v.cells.add(mc)
        got = struct.unpack_from('<4I', v.d, o + 8)
        need(got == (*tag, *settag), 'tags', got, tag, settag)
        return v, o

    def file(self, vd, mc, tag, settag):
        recs, pages, perm = [], Pages(self.vols), set()
        prim = (vd, mc)
        while vd:
            v, o = self.use(vd, mc, tag, settag)
            recs += v.recs(o)
            mc, vd = struct.unpack_from('<IH', v.d, o)
        need(recs[0][0] == 2 and recs[1][0] == 1, 'first records')
        x = recs[1][1]
        vd, mc = struct.unpack_from('<2I', x, 4)
        total, n = struct.unpack_from('<2H', x, 56)
        maps = [(prim[0], descs(x[60:], n))] if self.v4 else []
        while vd:
            v, o = self.use(vd, mc, tag, settag)
            (t, b), = v.recs(o)
            if maps:
                need(t == 5, 'extra extents')
                n, d = struct.unpack_from('<H', b, 2)[0], b[4:]
            else:
                need(t == 6, 'shadow extents')
                _, total, _, n = struct.unpack_from('<4H', b)
                d = b[8:]
            maps.append((vd, descs(d, n)))
            mc, vd = struct.unpack_from('<IH', v.d, o)
        need(total == len(maps) or not maps, 'mcellCnt', total, len(maps))
        at = 0
        for vd, d in maps:
            need(d[0][0] == at and d[-1][1] == NIL, 'extents', d, at)
            for (p, b), (q, _) in zip(d, d[1:]):
                need(q > p, 'order')
                if b == NIL - 1:
                    perm.update(range(p, q))
                elif b != NIL:
                    self.vols[vd - 1].claim(b, (q - p) * 16, (settag, tag))
                    for i in range(q - p):
                        pages.put(p + i, vd, (b + i * 16) * 512)
            # A hole belongs to what comes after it
            if d is not maps[-1][1]:
                need(len(d) < 2 or d[-2][1] < NIL - 1, 'a hole at the end of extents', d, at)
            need(len(d) > 1 or d is maps[0][1] or EMPTY, 'a record without extents', at)
            at = d[-1][0]
        return recs, pages, perm

    def tagdir(self, pages, stag=None):
        gone = {tag: (vd, *at) for vd, v in enumerate(self.vols, 1)
                for (s, tag), at in v.deleted.items() if s == stag}
        n = 0
        head, uninit = struct.unpack_from('<2I', pages[0], 16)
        listed = set()
        while head:
            need(head not in listed, 'loop in the tag pages')
            listed.add(head)
            head, = struct.unpack_from('<I', pages[head - 1], 4)
        for p in range(uninit):
            d = pages[p]
            cur, _, nxt, cnt, dead = struct.unpack_from('<2I3H', d)
            need(cur == p, 'tag page')
            need((nxt != 0) == (p + 1 in listed), 'tag page list', p)
            free = set()
            while nxt:
                need(nxt not in free, 'loop in the free tags')
                free.add(nxt)
                seq, nxt = struct.unpack_from('<H2xI', d, 8 + nxt * 8)
                need(not seq & 0x8000, 'free tag in use')
            used = 0
            for i in range(0 if p else 1, 1022):
                seq, vd, mc = struct.unpack_from('<2HI', d, 16 + i * 8)
                if seq == 0x7fff:
                    dead -= 1
                    need(i + 1 not in free, 'dead tag', p, i)
                    continue
                if (p * 1022 + i, seq | 0x8000) in gone:
                    del gone[p * 1022 + i, seq | 0x8000]
                    seq |= 0x8000
                need((seq & 0x8000 == 0) == (i + 1 in free), 'tag', p, i)
                if seq & 0x8000:
                    used += 1
                    yield (p * 1022 + i, seq), vd, mc
            need(used == cnt and not dead, 'count of tags', used, cnt, dead)
            n += used
        # The last user of a file has given its tag back, and sets state 0
        for tag, (vd, mc, state) in gone.items():
            need(state == 0, 'tag of a deleted file', tag)
            yield tag, vd, mc

    def check(self):
        root = (NIL - 1, 0)
        v = self.vols[0]
        b = v.files[2][0] * 512
        sets = {}
        for tag, vd, mc in self.tagdir([v.d[b:b + PG]]):
            sets[tag] = self.file(vd, mc, tag, root)
        done = {}
        order = sorted(sets, key=lambda t: struct.unpack_from(
            '<I', dict(sets[t][0])[8], 52)[0])
        nfiles = 0
        for stag in order:
            recs, pages, _ = sets[stag]
            a = dict(recs)[8]
            need(len(a) == 216, 'set attributes')
            orig = struct.unpack_from('<2I', a, 32)
            files = done[stag] = {}
            for tag, vd, mc in self.tagdir(pages, stag):
                w, o = self.cell(vd, mc)
                own = struct.unpack_from('<2I', w.d, o + 16) == stag
                if own:
                    f = self.file(vd, mc, tag, stag)
                    if orig[0]:
                        big = struct.unpack_from('<I', f[0][0][1], 20)[0]
                        old = done[orig][tag][1]
                        for p in range(big):
                            if p not in f[1] and p not in f[2] and p in old:
                                f[1][p] = old[p]
                    files[tag] = f
                else:
                    files[tag] = done[orig][tag]
                nfiles += 1
            self.files(files, a)
        for v in self.vols:
            self.sbm(v)
            n = len(v.pages) * 28 - len(v.free) - len(v.cells)
            need(n == (1 if self.v4 else 29), 'lost mcells', n)
        return len(sets), nfiles

    def files(self, files, attr):
        ftag = struct.unpack_from('<2I', attr, 16)
        frag = files[ftag][1]
        used = set()
        links = {}
        subdirs = {}
        for tag, (recs, pages, _) in files.items():
            st = [b for t, b in recs if t == 255]
            if not st:
                continue
            st, = st
            need(struct.unpack_from('<2I', st) == tag, 'st_ino')
            mode, = struct.unpack_from('<I', st, 8)
            size, = struct.unpack_from('<Q', st, 24)
            fr, typ, nlink, fpg = struct.unpack_from('<4I', st, 68)
            if typ:
                need(fpg == size // PG and fpg not in pages, 'frag page')
                need((size % PG + 1023) // 1024 == typ, 'frag type')
                for s in range(fr, fr + typ):
                    need(s not in used, 'frag slot used twice')
                    used.add(s)
                g, = struct.unpack_from('<I', frag[fr // 128 * 16], 16)
                need(g == typ, 'type of the frag group')
            elif mode & 0xf000 == 0x8000:
                need(CRASHED or max(pages, default=0) * PG <= size, 'size')
            links.setdefault(tag, [0, nlink])
            if struct.unpack_from('<I', recs[0][1])[0] != 3:
                need(nlink == 0, 'links of a deleted file')
                continue
            if mode & 0xf000 == 0x4000:
                need(sorted(pages) == list(range(size // PG)), 'dir size')
                self.dir(tag, recs, pages, files, links)
        for tag, (n, want) in links.items():
            need(n == want, 'links of', tag, n, want)
        self.frags(frag, used, attr)
        if self.v4 and attr[32:40] == bytes(8):
            self.quota(files, struct.unpack_from('<4I', attr, 136))

    def quota(self, files, tags):
        """What each user and each group has, in units of 512 bytes"""
        for i in range(2):
            use = {}
            for tag, (recs, pages, _) in files.items():
                st = [b for t, b in recs if t == 255]
                # The last user of a deleted file takes it off and sets state 0
                if st and tag not in (tags[:2], tags[2:]) and \
                        struct.unpack_from('<I', recs[0][1])[0] != 0:
                    own, = struct.unpack_from('<I', st[0], 12 + 4 * i)
                    u = use.setdefault(own, [0, 0])
                    u[0] += len(pages) * 16 + \
                        struct.unpack_from('<I', st[0], 72)[0] * 2
                    u[1] += 1
            pages = files[tags[2 * i:2 * i + 2]][1]
            for own in {*use, *(p * PG // 48 + k for p in pages
                                for k in range(172))}:
                e = b''.join(pages.get(o // PG, bytes(PG))[o % PG:o % PG + 4]
                             for o in range(own * 48, own * 48 + 48, 4))
                got = [*struct.unpack_from('<Q', e, 16),
                       *struct.unpack_from('<I', e, 32)]
                need(got == use.get(own, [0, 0]), 'quota of',
                     ('user', 'group')[i], own, got, use.get(own))

    def dir(self, tag, recs, pages, files, links):
        names, free = [], []
        for p in sorted(pages):
            d = pages[p]
            last, big, typ = struct.unpack_from('<3I', d, PG - 12)
            need(not big and typ == 1, 'end of a directory page')
            o = 0
            while o < PG:
                num, size, cnt = struct.unpack_from('<I2H', d, o)
                need(size % 4 == 0 and 12 <= size <= 512 - o % 512, 'entry')
                need((o == last) == (o + size == PG), 'last entry', o, last)
                if num:
                    e = o + 8 + cnt + 4 - cnt % 4
                    t = struct.unpack_from('<2I', d, e)
                    need(e + 8 <= o + size and t[0] == num and t in files,
                         'tag of an entry')
                    links.setdefault(t, [0, struct.unpack_from(
                        '<I', dict(files[t][0])[255], 76)[0]])[0] += 1
                    names.append((d[o + 8:o + 8 + cnt], p * PG + o))
                elif free and sum(free[-1]) == p * PG + o:
                    free[-1][1] += size
                else:
                    free.append([p * PG + o, size])
                o += size
        need(names[0][0] == b'.' and names[1][0] == b'..', 'dots')
        ix = [b for t, b in recs if t == 249]
        if not ix:                      # Tru64 can use a large one too
            return
        irec, ip, _ = files[struct.unpack('<2I', ix[0])]
        a = struct.unpack('<4I', dict(irec)[250])
        got = list(self.tree(ip, a[0], a[2]))
        need([k for k, _ in got] == sorted(k for k, _ in got), 'order')
        need(sorted(o for _, o in got) == sorted(o for _, o in names),
             'names in the index')
        need([list(e) for e in self.tree(ip, a[1], a[3])] == free, 'space')

    def tree(self, ip, page, level):
        n, _, right = struct.unpack_from('<Q2i', ip[page])
        for i in range(n):
            k, v = struct.unpack_from('<2Q', ip[page], 32 + i * 16)
            if not level:
                yield k, v
                continue
            for e in self.tree(ip, v, level - 1):
                need(e[0] <= k or (right < 0 and i == n - 1), 'key')
                yield e

    def frags(self, frag, used, attr):
        grps = [struct.unpack_from('<2I', attr, 152 + i * 8)
                for i in range(8)]
        nfree, = struct.unpack_from('<I', attr, 68)
        onlist = {}
        for t, (g, last) in enumerate(grps):
            prev = NIL
            while g != NIL:
                need(g not in onlist, 'group on two lists')
                onlist[g] = t
                prev, g = g, struct.unpack_from('<I', frag[g], 8)[0]
            need(prev == last, 'last group')
        # bs_bfs_clone() copies the lists, but not the number of groups
        if attr[32:40] == bytes(8):
            need(sum(t == 0 for t in onlist.values()) == nfree,
                 'free groups')
        for g in range(0, len(frag), 16):
            h = struct.unpack_from('<5Ii', frag[g])
            need(h[3] == g, 'self')
            lst = struct.unpack_from('<128H', frag[g], 48)
            s, free = lst[0], set()
            if not struct.unpack_from('<I', frag[g], 40)[0] and h[4]:
                # pre-ADVFS V3: linked through the free frags
                f, last = h[0], NIL
                while f != NIL:
                    need(f // 128 == g // 16 and f % 128 not in free,
                         'free frag of version 0')
                    n, me, t = struct.unpack_from('<3I', frag[f // 8],
                                                  f % 8 * 1024)
                    need((me, t) == (f, h[4]), 'header of a free frag')
                    free.add(f % 128)
                    f, last = n, f
                need(last == h[1], 'last free frag')
                s = 0xffff
            elif not struct.unpack_from('<I', frag[g], 40)[0]:
                s = 0xffff
            while s != 0xffff:
                need(s and s not in free, 'free slots')
                free.add(s)
                s = lst[s]
            need(len(free) == h[5], 'free frags', len(free), h[5])
            need((g in onlist) == (h[5] > 0 or h[4] == 0), 'group list')
            need(onlist.get(g, h[4]) == h[4], 'type of the group')
            if h[4]:
                n = sum(1 for u in used if u // 128 == g // 16)
                need(n + h[5] * h[4] == 127 // h[4] * h[4], 'lost frags')
                for s in free:
                    need(not used & set(range(g * 8 + s, g * 8 + s + h[4])),
                         'free frag in use')

    def sbm(self, v):
        bits = bytearray(len(v.seen))
        outside = []
        for p, b in v.files[1].items():
            w = struct.unpack_from('<2048I', v.d, b * 512)
            x = 0
            for i, u in enumerate(w[2:]):
                x ^= u
                for k in range(32) if u else ():
                    if u >> k & 1:
                        n = p * 65472 + i * 32 + k
                        if n < len(bits):
                            bits[n] = 1
                        else:
                            outside.append(n)
            need(x == w[1], 'xor')
        want = bytearray(k > 0 for k in v.seen)
        need(bits == want and not outside, 'bitmap', sum(bits), sum(want),
             [n for n in range(len(bits)) if bits[n] != want[n]][:5], outside[:5])


def main():
    global CRASHED, DELETED, EMPTY
    vols = sys.argv[1:]
    if vols[0] == '-m':
        v, attr, at = Vol(vols[1]), {}, 32 * 512 + 16
        while 3 not in attr:
            attr = dict(v.recs(at))
            at = 32 * 512 + 16 + struct.unpack_from('<I', v.d, at)[0] * 292
        return struct.unpack_from('<I', attr[3], 8)[0] == 1
    while vols[0] in ('-c', '-d', '-e'):
        opt = vols.pop(0)
        CRASHED |= opt == '-c'
        DELETED |= opt == '-d'
        EMPTY |= opt == '-e'
    try:
        d = Dom(vols)
        print('%s: %d file sets, %d files' % (vols[0], *d.check()))
    except Bad as e:
        print('%s: %s' % (vols[0], e))
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main() if sys.argv[1:] else sys.stderr.write(__doc__) and 16)
