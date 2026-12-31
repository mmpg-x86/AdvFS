#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# fsck_advfs -p and -y must write the log of a volume made by Tru64 UNIX to the
# places of its pages, and make the free lists, the counters and the storage
# bitmap right again.  Wherever the power fails, the next run must come to the
# same result, also if a write or a flush has failed before.  With any other
# damage they must write nothing.
"""Usage: test-repair.py fsck_trace image-directory [seed [runs]]"""

import glob
import importlib
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

from mktru64 import Case, small_and_large                       # noqa: E402
from tru64fs import (BLK, CELLS, M_BMT, M_RBMT, MCELL,        # noqa: E402
                     NIL32, PG, PGBLKS, SET_ROOT, VD_DISMOUNTED, VD_MOUNTED,
                     FileSet, mcid, rsvd_tag)

deleted_file = importlib.import_module('test-check').deleted_file
CHECK = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'check.py')

FILES = 60
nfail = 0


def fail(*what):
    global nfail
    nfail += 1
    if nfail <= 30:
        print('FAIL:', *what)


class Volume:
    """A volume with changes of many files that are only in its log.  back: and
    a last one that puts a page back, 'all' of it or all 'but one' file, and
    that does not count, as the log is not complete there: see lose()"""

    def __init__(self, tmp, version, nrec, rng, big=False, first=0,
                 back=None):
        c = Case(tmp, 'v%d-log' % version)
        self.path = c.base + '.img'
        self.name = 'version %d, %d records from %d%s' % (
            version, nrec, first, ', large ones' if big else '')
        self.dom = c.domain(version=version)
        s = FileSet(self.dom, 'set')
        small_and_large(s)
        for i in range(FILES):
            s.file('/f%d' % i, i)
        self.dom.finish(VD_MOUNTED, False)
        v = self.dom.vols[0]
        base = bytes(v.mm)
        self.want = bytearray(base)
        self.base = base
        self.changes = []       # place, bytes, and where the two ids are
        self.place = {}         # and for that its page, and where this is
        self.bmt = bmt = rsvd_tag(1, M_BMT if version >= 4 else M_RBMT)
        for i in range(nrec):
            cell, at, _ = s.lookup('/f%d' % rng.randrange(FILES)).bf.find_rec(
                255)
            page = cell.mc >> 5
            start = v.bmt_off(page)
            # The two ids of the owner
            data = struct.pack('<2I', rng.randrange(60000), i)
            off = at + 12 - start
            self.want[start + off:start + off + 8] = data
            if big and off + 8 <= 7900:
                off, data = 0, bytes(self.want[start:start + 7900])
            self.changes.append((start + off, data, at + 12))
            self.place[at + 12] = page, start
            self.dom.log_done([(SET_ROOT, bmt, page, [(off, data)])])
            if i < first:       # it is on the disk
                v.mm[start + off:start + off + len(data)] = data
        if back:
            data = bytearray(base[start:start + 7900])
            if back != 'all':
                struct.pack_into('<2I', data, at + 12 - start, 60001, nrec)
            self.dom.log_done([(SET_ROOT, bmt, page, [(0, bytes(data))])])
            self.name += ', and one that puts back %s' % back
        self.dom.write_log(first)
        self.size = len(base)
        at = self.dom.log_blk * BLK
        self.log = at, at + self.dom.log_pages * PG
        self.state = v.vd_attr_off + 8
        self.dom.close()
        with open(self.path, 'rb') as f:
            self.before = f.read()

    def lose(self, back, before=None, blocks=()):
        """The page of the log with this distance from the last one was never
        written, so the last ones do not count.  It still has what it had in the
        volume before, or nothing.  Some blocks of it can be written."""
        lsn = [struct.unpack_from('<I', self.before, at)[0]
               for at in range(*self.log, PG)]
        no = (lsn.index(max(lsn)) - back) % len(lsn)
        at = self.log[0] + no * PG
        page = self.before[at:at + PG]
        blank = bytearray(PG)
        blank[4:16] = page[4:16]
        struct.pack_into('<I', blank, 32, no + 1)
        blank[PG - 12:] = page[PG - 12:]
        if before:
            blank = bytearray(before.before[at:at + PG])
        for b in blocks:
            blank[b * BLK:(b + 1) * BLK] = page[b * BLK:(b + 1) * BLK]
        self.before = self.before[:at] + bytes(blank) + self.before[at + PG:]
        self.name += ', %d pages behind %s one%s' % (
            back, 'an incomplete' if blocks else 'a missing',
            ' of a full log' if before else '')
        self.lost = no

    def recovered(self, t, blocks):
        """Tru64 UNIX wanted to put a record behind the end that lose() made,
        and only these blocks of it were written.  Its LSN is as far behind the
        last record as that of fsck_advfs is behind the newest page."""
        def word(at):
            return struct.unpack_from('<I', self.before, at)[0]
        t.put(self.before)
        rc, out, groups = t.run('-p', t.img)
        if rc != 0 or len(groups) < 2 or len(groups[1]) != 1:
            fail(self.name, 'no record: exit status', rc, out)
            return
        at, rec = groups[1][0]
        newest = max(word(a) for a in range(*self.log, PG))
        h = at - PG + 32
        while word(h + 4) != 0:
            h += word(h + 32) * 4
        lsn = word(h + 40) + struct.unpack_from('<I', rec)[0] - newest
        rec = bytearray(rec)
        struct.pack_into('<I', rec, 0, lsn)
        struct.pack_into('<I', rec, 32 + 40, lsn)
        for b in range(1, PGBLKS):
            struct.pack_into('<I', rec, b * BLK,
                             lsn | struct.unpack_from('<I', rec, b * BLK)[0] &
                             1)
        self.before = bytearray(self.before)
        for b in blocks:
            self.before[at + b * BLK:at + (b + 1) * BLK] = \
                rec[b * BLK:(b + 1) * BLK]
        self.before = bytes(self.before)
        self.name += ', blocks %s of the record of a recovery' % (blocks,)

    def part(self):
        """The only record goes on in a page that was never written, so nothing
        is to be done"""
        at = self.log[0] + 32
        words, more = struct.unpack_from('<I', self.before, at + 36)[0], 1 << 31
        self.before = bytearray(self.before)
        struct.pack_into('<I', self.before, at + 36, words + 500)
        struct.pack_into('<I', self.before, at + 44, more)
        self.before = bytes(self.before)
        self.want = self.base
        self.name += ', not complete'

    def rest(self, data):
        """All but the log and the state"""
        data = bytearray(data)
        data[self.log[0]:self.log[1]] = bytes(self.log[1] - self.log[0])
        data[self.state:self.state + 4] = bytes(4)
        return data


class Test:
    def __init__(self, prog, images, tmp):
        self.prog = os.path.abspath(prog)
        self.images = images
        self.tmp = tmp
        self.trace = os.path.join(tmp, 'trace')
        self.img = os.path.join(tmp, 'x.img')

    def run(self, mode, *vols, **env):
        """Exit status, output, and the writes in groups between flushes"""
        with open(self.trace, 'wb'):
            pass
        r = subprocess.run([self.prog, mode, *vols], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=300,
                           env=dict(os.environ, TRACE_WRITES=self.trace,
                                    **env))
        with open(self.trace, 'rb') as f:
            data = f.read()
        groups, at = [[]], 0
        self.forgot = False
        while at < len(data):
            off, n = struct.unpack_from('<2Q', data, at)
            at += 16
            if n:
                groups[-1].append((off, data[at:at + n]))
                at += n
            elif off == 0:
                groups.append([])
            elif off == 2:
                self.forgot = True
        return r.returncode, r.stdout.decode(errors='replace'), groups

    def put(self, data):
        with open(self.img, 'wb') as f:
            f.write(data)

    def get(self):
        with open(self.img, 'rb') as f:
            return f.read()

    def clean(self, what, rest, vol):
        """The volume is right, and nobody looks at the old log again"""
        data = self.get()
        if vol.rest(data) != rest:
            fail(what, 'the pages are not those of the log')
        if struct.unpack_from('<I', data, vol.state)[0] != VD_DISMOUNTED:
            fail(what, 'it is not unmounted')
        for mode in '-n', '-p', '-y':
            rc, out, groups = self.run(mode, self.img)
            if rc != 0 or 'from the log' in out or groups != [[]]:
                fail(what, mode, 'after the repair: exit status', rc, out)
        # An old version 4 looks at the log even then
        struct.pack_into('<I', data := bytearray(data), vol.state, VD_MOUNTED)
        self.put(data)
        rc, out, _ = self.run('-n', self.img)
        if rc != 0 or 'last changes of 0 pages' not in out:
            fail(what, 'the log still has changes', rc, out)


def states(groups, rng, most):
    """What the disk can have after a power cut: all groups before a flush, and
    any part of the next one"""
    out, done = [], []
    for g in groups:
        for i in range(len(g)):
            out.append(done + g[:i + 1])
            # Only some sectors of the last write
            off, data = g[i]
            some = [(off + k, data[k:k + BLK]) for k in range(0, len(data), BLK)
                    if rng.random() < 0.5]
            out.append(done + g[:i] + some)
        for _ in range(3 if len(g) > 1 else 0):
            out.append(done + [w for w in g if rng.random() < 0.5])
        done = done + g
    return out if len(out) <= most else rng.sample(out, most)


def patched(data, writes):
    data = bytearray(data)
    for off, d in writes:
        data[off:off + len(d)] = d
    return data


def failures(t, vol, mode, rest):
    """Each write and each flush fails once, and then the program runs again"""
    n = 0
    for var, what in ('FAIL_WRITE', 'write'), ('FAIL_FLUSH', 'flush'):
        for i in range(1, 10000):
            t.put(vol.before)
            rc, out, groups = t.run(mode, t.img, **{var: str(i)})
            name = '%s, %s, %s %d fails' % (vol.name, mode, what, i)
            if '%s %d fails' % (what, i) not in out:
                break
            n += 1
            if rc != 8 or 'run fsck again' not in out:
                fail(name, 'exit status', rc, out)
            if what == 'flush' and not t.forgot:
                fail(name, 'the pages in memory are still there')
            # What is in memory, and what the disk has for sure
            memory = t.get()
            disk = patched(vol.before, [w for g in groups[:-1] for w in g])
            if memory != patched(disk, groups[-1]):
                fail(name, 'not all writes are known')
            for seen in memory, disk:
                t.put(seen)
                rc, out, groups = t.run(mode, t.img)
                if rc != 0:
                    fail(name, 'then exit status', rc, out)
                t.put(patched(disk, [w for g in groups for w in g]))
                rc, out, _ = t.run(mode, t.img)
                if rc != 0:
                    fail(name, 'then on the disk: exit status', rc, out)
                t.clean(name, rest, vol)
    return n


def power_cuts(t, vol, rng, mode, most, rest=None):
    t.put(vol.before)
    rc, out, groups = t.run(mode, t.img)
    what = vol.name + ', ' + mode
    if rc != 0 or 'CLEAN: the log was replayed' not in out or \
            'copy of the volume' not in out:
        fail(what, 'exit status', rc, out)
        return 0
    if [len(g) for g in groups[1:]] != [1, 1, 0] or \
            (not groups[0] and vol.want != vol.base):
        fail(what, 'the order of the writes is', [len(g) for g in groups])
    rest = rest or vol.rest(t.get())
    t.clean(what, rest, vol)
    cuts = states(groups, rng, most)
    for i, writes in enumerate(cuts):
        t.put(patched(vol.before, writes))
        rc, out, _ = t.run('-n', t.img)
        if rc != 0:
            fail(what, 'power cut', i, 'exit status of -n', rc, out)
        rc, out, _ = t.run(mode, t.img)
        if rc != 0:
            fail(what, 'power cut', i, 'exit status', rc, out)
        t.clean('%s, power cut %d' % (what, i), rest, vol)
    return len(cuts)


def logs(t, rng):
    n = nfailed = 0
    for version in 3, 4:
        for nrec, big, first in ((1, False, 0), (400, False, 0),
                                 (400, False, 250), (600, True, 500)):
            vol = Volume(t.tmp, version, nrec, rng, big, first)
            n += power_cuts(t, vol, rng, rng.choice(('-p', '-y')), 12,
                            vol.rest(vol.want))
        for nrec, big, back in (300, False, 1), (1500, False, 3), \
                (120, True, 25):
            vol = Volume(t.tmp, version, nrec, rng, big)
            vol.lose(back)
            n += power_cuts(t, vol, rng, rng.choice(('-p', '-y')), 40)
        # The page behind the end has blocks of one write, and then, after a
        # crash while the new record is written, of two
        for nrec, full in (100, False), (620, True):
            seed = rng.random()
            first = 500 if full else 0
            vol = Volume(t.tmp, version, nrec, random.Random(seed), True, first)
            before = Volume(t.tmp, version, nrec - 9, random.Random(seed), True,
                            first) if full else None
            vol.lose(4, before, rng.sample(range(16), rng.randrange(1, 16)))
            n += power_cuts(t, vol, rng, rng.choice(('-p', '-y')), 40)
        # Another one behind that page is missing, or not complete, too
        for blocks in (), (0, 1, 2, 5, 8):
            vol = Volume(t.tmp, version, 60, rng, True)
            vol.lose(4)
            vol.lose(rng.randrange(1, 4), None, blocks)
            n += power_cuts(t, vol, rng, '-p', 40)
        # The recovery of Tru64 UNIX was stopped there, too
        for nrec, big in (300, False), (62, True):
            vol = Volume(t.tmp, version, nrec, rng, big)
            vol.lose(rng.randrange(1, 4))
            vol.recovered(t, sorted(rng.sample(range(16),
                                               rng.randrange(1, 16))))
            n += power_cuts(t, vol, rng, rng.choice(('-p', '-y')), 60)
        # A file was made and removed, and nothing of both is in its place
        for nrec, back in (3, 'but one'), (40, 'but one'), (3, 'all'), \
                (40, 'all'):
            vol = Volume(t.tmp, version, nrec, rng, back=back)
            vol.lose(0, None, [0] + rng.sample(range(1, 16),
                                               rng.randrange(8, 15)))
            n += power_cuts(t, vol, rng, '-p', 12, vol.rest(vol.want))
        vol = Volume(t.tmp, version, 1, rng)
        vol.part()
        n += power_cuts(t, vol, rng, rng.choice(('-p', '-y')), 40,
                        vol.rest(vol.want))
        vol = Volume(t.tmp, version, 30, rng)
        nfailed += failures(t, vol, rng.choice(('-p', '-y')),
                            vol.rest(vol.want))
    print('%d power cuts, %d failed writes and flushes' % (n, nfailed))


def failed_reads(t, rng, count):
    """With a read error nothing is written, or all of it"""
    for version in 3, 4:
        vol = Volume(t.tmp, version, 50, rng)
        rest = vol.rest(vol.want)

        def fails(n, mode):
            t.put(vol.before)
            rc, out, groups = t.run(mode, t.img, FAIL_READ=str(n))
            return 'read %d fails' % n in out, rc, out, groups

        t.put(vol.before)
        _, healthy, _ = t.run('-n', t.img)
        low, high = 1, 2        # how many reads there are
        while fails(high, '-p')[0]:
            low, high = high, 2 * high
        while high - low > 1:
            mid = (low + high) // 2
            low, high = (mid, high) if fails(mid, '-p')[0] else (low, mid)
        for n in sorted(rng.sample(range(1, low + 1), min(count, low))):
            what = 'version %d, read %d of %d fails' % (version, n, low)
            failed, rc, out, _ = fails(n, '-n')
            # The replay reads the sectors again, and then nothing is missing
            if failed and rc == 0 and \
                    out.replace('read %d fails\n' % n, '') != healthy:
                fail(what, '-n finds nothing', out)
            _, rc, out, groups = fails(n, '-y')
            data = t.get()
            if data == vol.before:
                if rc not in (4, 8):
                    fail(what, 'nothing is written, but the exit status is', rc,
                         out)
                continue
            t.run('-y', t.img)
            if vol.rest(t.get()) != rest:
                fail(what, 'something else was written', rc, out)
        print('version %d: a program with %d reads' % (version, low))


def images(t):
    """Healthy volumes, and those that are only checked"""
    for img in sorted(glob.glob(os.path.join(t.images, '*.img'))):
        if img.endswith('.2.img') or 'dirtylog' in img:
            continue
        vols = [img]
        if img.endswith('.1.img'):
            vols = sorted(glob.glob(img[:-5] + '*.img'))
        # Runs at the same time would lock each other out
        copies = [os.path.join(t.tmp, 'i%d.img' % i)
                  for i in range(len(vols))]
        for v, c in zip(vols, copies):
            shutil.copy(v, c)
        vols = copies
        want, _, _ = t.run('-n', *vols)
        for mode in '-p', '-y':
            rc, out, groups = t.run(mode, *vols)
            if rc != want or groups != [[]]:
                fail(os.path.basename(img), mode, 'exit status', rc,
                     'instead of', want, 'or it has written', out)


def state_off(data):
    """The state of the volume, which is in the third word of its attributes"""
    page = 32 * BLK
    at = data.find(struct.pack('<HBB', 40, 3, 0), page, page + PG)
    return at + 4 + 8 if at >= 0 else None


def refused(t):
    """Not unmounted, but the repair is not for them"""
    for case, why in (('v2-small', 'older than version 3'),
                      ('v2-frags', 'older than version 3'),
                      ('v3-clone', 'clones'), ('v4-clone', 'clones'),
                      ('v3-volumes', 'more than one'),
                      ('v4-volumes', 'more than one')):
        vols = sorted(glob.glob(os.path.join(t.images, case + '*.img')))
        copies = []
        for i, v in enumerate(vols):
            with open(v, 'rb') as f:
                data = bytearray(f.read())
            at = state_off(data)
            if at is None:
                fail(case, 'has no state')
                return
            struct.pack_into('<I', data, at, VD_MOUNTED)
            copies.append(os.path.join(t.tmp, 'r%d.img' % i))
            with open(copies[-1], 'wb') as f:
                f.write(data)
        rc, out, _ = t.run('-n', *copies)
        if rc != 0 or 'was not unmounted' not in out:
            fail(case, 'is not healthy:', rc, out)
        for mode in '-p', '-y':
            rc, out, groups = t.run(mode, *copies)
            if rc != 4 or groups != [[]] or why not in out or \
                    'nothing was written' not in out:
                fail(case, mode, 'exit status', rc, out)


def log_damage(t, rng, runs):
    """One sector or one bit of the log is damaged, and some pages or all of
    them are on the disk already.  None goes back to older contents without
    a word.  A log has no checksums, so a bit in the changes themselves is not
    found.  Pages do not say how new they are either, so if the damage hides most
    of what a page lost, that is not found.  This is rare: 3 of 22,400 runs."""
    count = {}
    missed = []
    for version in 3, 4:
        for nrec, big, first in (100, False, 0), (1500, False, 0), \
                (60, True, 0), (600, True, 500):
            vol = Volume(t.tmp, version, nrec, rng, big, first)
            seen = {}           # for each place of two ids: what it had when
            for i, (_, _, ids) in enumerate(vol.changes):
                seen.setdefault(ids, {vol.base[ids:ids + 8]: -1})
            now = bytearray(vol.base)
            for i, (off, data, ids) in enumerate(vol.changes):
                now[off:off + len(data)] = data
                seen[ids][bytes(now[ids:ids + 8])] = i
            used = [p for p in range(*vol.log, PG)
                    if vol.before[p:p + 4] != bytes(4)]
            for _ in range(runs // 8):
                data = bytearray(vol.before)
                some = rng.random() < 0.3
                upto = {}
                for i, (off, new, _) in enumerate(vol.changes):
                    page = off // PG
                    if page not in upto:
                        upto[page] = rng.randrange(first, nrec) \
                            if some else nrec
                    if i < upto[page]:
                        data[off:off + len(new)] = new
                at = rng.choice(used) + rng.randrange(PG // BLK) * BLK
                kind = rng.choice(('zero', 'random', 'bit', 'word'))
                if kind == 'zero':
                    data[at:at + BLK] = bytes(BLK)
                elif kind == 'random':
                    data[at:at + BLK] = rng.randbytes(BLK)
                else:
                    bit = rng.randrange(32 if kind == 'word' else 8 * BLK)
                    data[at + bit // 8] ^= 1 << bit % 8
                mode = rng.choice(('-p', '-p', '-y'))
                t.put(data)
                rc, out, groups = t.run(mode, t.img)
                new = t.get()
                what = '%s, %s, %s in page %d, sector %d, %s in place' % (
                    vol.name, mode, kind, (at - vol.log[0]) // PG,
                    at % PG // BLK, 'some' if some else 'all')
                back = [ids for ids, was in seen.items()
                        if was.get(new[ids:ids + 8], nrec) <
                        was[bytes(data[ids:ids + 8])]]
                told = 'go back to older contents' in \
                    out[:out.find('The log is written')]
                if rc not in (0, 4, 8):
                    fail(what, 'exit status', rc, out)
                # The change can be in the damaged sector itself, or its record
                # begins there.  Then nothing tells this from a crash.
                lost = all(at - 8 <= vol.before.find(
                    data[ids:ids + 8], *vol.log) < at + BLK + 200
                    for ids in back) or big and at % PG == 0
                # If some pages lack later changes, or only the last write is
                # damaged, a crash could leave that, so -p only tells it
                unclear = some or at // PG == used[-1] // PG
                if back and not lost and not (told and (mode == '-y' or
                                                        unclear)):
                    missed.append((what, len(back), 'older', out))
                key = mode, rc, bool(back)
                count[key] = count.get(key, 0) + 1
    if len(missed) > 1 + runs // 1000:
        for m in missed:
            fail(*m)
    print('damaged logs:', ', '.join('%s exit %d%s: %d' % (
        mode, rc, ' older' if back else '', n)
        for (mode, rc, back), n in sorted(count.items())))


class Broken:
    """A volume with files, and what can be counted again in it"""

    def __init__(self, tmp, version, prepare=None):
        d = Case(tmp, 'safe%d' % version).domain(version=version)
        self.name = 'version %d' % version
        self.s = s = FileSet(d, 'set')
        small_and_large(s)
        for i in range(200):
            s.file('/f%d' % i, i * 100)
        for i in range(0, 200, 7):
            s.unlink('/f%d' % i)
        if prepare:
            prepare(d, s)
        v = d.vols[0]
        d.finish(VD_MOUNTED if prepare else VD_DISMOUNTED)
        self.v4 = version >= 4
        self.end = NIL32 if self.v4 else 0
        self.bmt = [v.bmt_off(p) for p in range(len(v.bmt))]
        self.first = 0 if self.v4 else 1
        self.head = v.free_head_off()
        self.dirs = [d.tagdir_blk * BLK, s.dirbf.pg(0)[1]]
        self.sbm = v.sbm * BLK
        self.bits = len(v.used)
        self.log = d.log_blk * BLK, d.log_blk * BLK + d.log_pages * PG
        self.state = v.vd_attr_off + 8
        path = v.path
        d.close()
        with open(path, 'rb') as f:
            self.before = f.read()
        self.cells = [(p, i) for p in range(self.first, len(self.bmt))
                      for i in range(CELLS) if self.cell_free(p, i)]
        self.slots = [(o, i) for o in self.dirs for i in range(1, 1022)
                      if not self.word(o + 16 + i * 8) & 0x8000]

    def word(self, at, data=None):
        return struct.unpack_from('<I', data or self.before, at)[0]

    def cell_off(self, page, cell):
        return self.bmt[page] + 16 + cell * MCELL

    def cell_free(self, page, cell, data=None):
        at = self.cell_off(page, cell)
        return (page, cell) != (self.first, 0) and \
            self.word(at + 8, data) == 0 == self.word(at + 16, data)

    def rest(self, data):
        """Without what can be counted again"""
        data = bytearray(data)
        data[self.log[0]:self.log[1]] = bytes(self.log[1] - self.log[0])
        data[self.sbm:self.sbm + PG] = bytes(PG)
        for at in self.state, self.head:
            data[at:at + 4] = bytes(4)
        for o in self.bmt[self.first:]:
            data[o:o + 12] = bytes(12)
        for p, i in self.cells:
            at = self.cell_off(p, i)
            data[at:at + MCELL] = bytes(MCELL)
        for o in self.dirs:
            data[o:o + 12] = bytes(12)
            data[o + 16:o + 20] = bytes(4)
        for o, i in self.slots:
            at = o + 20 + i * 8
            data[at:at + 4] = bytes(4)
        return data

    def hurt(self, data, rng):
        def put(at, *vals, size='I'):
            struct.pack_into('<' + size, data, at, rng.choice(vals))
        some = rng.getrandbits(32)
        page = rng.randrange(self.first, min(len(self.bmt), self.first + 12))
        o = self.bmt[page]
        d = rng.choice(self.dirs)
        kind = rng.randrange(12)
        if kind == 0:           # blocks that are in use, or free
            for _ in range(rng.choice((1, 3, 40))):
                bit = rng.randrange(self.bits)
                data[self.sbm + 8 + bit // 8] ^= 1 << bit % 8
        elif kind == 1:
            put(self.sbm + 4, 0, some)
        elif kind == 2:
            put(o, 0, some & ~31, mcid(page, rng.randrange(CELLS)), mcid(page + 1, 3))
        elif kind == 3:
            put(o + 4, 0, NIL32, some, page, page + 1)
        elif kind == 4:
            put(o + 8, 0, 1, 2, CELLS)
        elif kind == 5:
            put(self.head, 0, NIL32, some, page)
        elif kind == 6:
            p, i = rng.choice(self.cells)
            put(self.cell_off(p, i), 0, some, mcid(p, i),
                mcid(p, rng.randrange(CELLS)))
        elif kind == 7:         # nobody has it
            p, i = rng.choice(self.cells[:200])
            struct.pack_into('<6I', data, self.cell_off(p, i), 0, 0, 9000,
                             0x8001, 1, 0x8001)
        elif kind == 8:
            put(d + rng.choice((0, 4)), 0, 1, 2, some)
        elif kind == 9:
            put(d + rng.choice((8, 10, 12)), 0, 1, 2, 1022, 1023,
                some & 0xffff, size='H')
        elif kind == 10:
            put(d + 16, 0, 1, 2, some)
        else:
            at, i = rng.choice(self.slots)
            put(at + 20 + i * 8, 0, 1, i + 1, 1022, 1023, some)
        return kind


def good(t, what, vol, rest):
    """After the repair: nothing is left to do, and the files are there"""
    rc, out, groups = t.run('-n', t.img)
    if rc != 0 or 'CLEAN\n' not in out or 'LEAK' in out:
        fail(what, 'not clean after the repair:', rc, out)
    for mode in '-p', '-y':
        rc, out, groups = t.run(mode, t.img)
        if rc != 0 or groups != [[]]:
            fail(what, 'a second', mode, 'writes something:', rc, out)
    r = subprocess.run([sys.executable, CHECK, t.img], stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT)
    if r.returncode != 0:
        fail(what, 'check.py:', r.stdout.decode(errors='replace'))
    data = t.get()
    if vol.rest(data) != rest:
        fail(what, 'something else has changed')
    return data


def safe(t, rng, runs):
    """What can be counted again, and power cuts while that is written"""
    n = cuts = 0
    for version in 3, 4:
        vol = Broken(t.tmp, version)
        rest = vol.rest(vol.before)
        for i in range(runs // 2):
            data = bytearray(vol.before)
            kinds = [vol.hurt(data, rng) for _ in range(rng.choice((1, 1, 2,
                                                                    5)))]
            data = bytes(data)
            t.put(data)
            what = '%s, %s, run %d' % (vol.name, kinds, i)
            want, before, _ = t.run('-n', t.img)
            mode = rng.choice(('-p', '-y'))
            rc, out, groups = t.run(mode, t.img)
            if want == 0 and 'LEAK' not in before:
                if groups != [[]]:
                    fail(what, 'was clean, but is written', out)
                continue
            if rc != 1 or 'CLEAN: repaired' not in out or groups == [[]]:
                fail(what, mode, 'exit status', rc, out, '-n says', before)
                continue
            n += 1
            good(t, what, vol, rest)
            if i % 8:
                continue
            for k, writes in enumerate(states(groups, rng, 12)):
                cut = bytearray(data)
                for off, d in writes:
                    cut[off:off + len(d)] = d
                t.put(cut)
                rc, out, _ = t.run(mode, t.img)
                if rc not in (0, 1):
                    fail(what, 'power cut', k, 'exit status', rc, out)
                good(t, '%s, power cut %d' % (what, k), vol, rest)
                cuts += 1
    print('%d volumes repaired, and %d power cuts' % (n, cuts))


def damage(t, rng, runs):
    """Whatever is wrong: -n decides, and else nothing is written"""
    fixed = 0
    for version in 3, 4:
        vol = Volume(t.tmp, version, 200, rng)
        used = [p for p in range(0, vol.size, PG)
                if any(vol.before[p:p + PG])]
        meta = [p for p in used if p < 2 << 20 or
                vol.log[0] <= p < vol.log[0] + 40 * PG]
        full = [i for p in meta for i in range(p, p + PG) if vol.before[i]]
        for _ in range(runs // 2):
            data = bytearray(vol.before)
            for _ in range(rng.choice((1, 1, 1, 2, 5))):
                at = rng.choice(full)
                n = rng.choice((1, 1, 2, 4, 8, 512, PG))
                data[at:at + n] = rng.choice((
                    bytes(n), b'\xff' * n, rng.randbytes(n)))
            data = data[:vol.size]
            mode = rng.choice(('-p', '-y'))
            t.put(data)
            want, before, _ = t.run('-n', t.img)
            rc, out, groups = t.run(mode, t.img)
            what = 'damaged version %d, %s' % (version, mode)
            wrote = groups != [[]]
            if rc not in (0, 1, 4, 8) or 'Sanitizer' in out:
                fail(what, 'exit status', rc, out)
            elif rc not in (0, 1) and wrote:
                fail(what, 'has written; -n says', want, before, out)
            elif want != 0 and rc == 0:
                fail(what, 'finds nothing, but -n does', before, out)
            elif want == 0 and rc > 1 and 'nothing was written' not in out:
                fail(what, 'does not say why', out)
            if not wrote:
                continue
            fixed += 1
            rc, out, groups = t.run('-y', t.img)
            if rc != 0 or groups != [[]]:
                fail(what, 'is not clean after the repair', rc, out)
    print('%d of %d damaged volumes could be repaired' % (fixed, runs))


def main(argv):
    if len(argv) < 3:
        sys.stderr.write(__doc__)
        return 16
    seed = int(argv[3]) if argv[3:] else 1
    runs = int(argv[4]) if argv[4:] else 200
    rng = random.Random(seed)
    with tempfile.TemporaryDirectory(prefix='advfs-repair-') as tmp:
        t = Test(argv[1], argv[2], tmp)
        images(t)
        refused(t)
        logs(t, rng)
        failed_reads(t, rng, min(runs, 200))
        log_damage(t, rng, runs)
        safe(t, rng, runs)
        damage(t, rng, runs)
    print('FAIL: %d' % nfail if nfail else 'PASS')
    return nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
