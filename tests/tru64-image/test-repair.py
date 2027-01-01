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
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

from mktru64 import Case, small_and_large                       # noqa: E402
from tru64fs import (BLK, CELLS, M_BMT, M_LOG, M_MISC, M_RBMT,  # noqa: E402
                     M_SBM, MCELL, NIL32, PG, PGBLKS, R_DIR_INDEX, R_FS_STAT,
                     R_INDEX, SET_ROOT, VD_DISMOUNTED, VD_MOUNTED,
                     FileSet, mcid, records, rsvd_tag)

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
            # The time of the last access, which nothing else depends on
            data = struct.pack('<2I', rng.randrange(60000), i)
            off = at + 32 - start
            self.want[start + off:start + off + 8] = data
            if big and off + 8 <= 7900:
                off, data = 0, bytes(self.want[start:start + 7900])
            self.changes.append((start + off, data, at + 12))
            self.place[at + 12] = page, start
            self.dom.log_done([(SET_ROOT, bmt, page, [(off, data)])])
            if i < first:       # it is on the disk
                v.mm[start + off:start + off + len(data)] = data
        if back:
            # A record has room for 7900 bytes, with the two ids
            off = max(at + 20 - start - 7900, 0)
            data = bytearray(base[start + off:start + off + 7900])
            if back != 'all':
                struct.pack_into('<2I', data, at + 12 - start - off, 60001, nrec)
            self.dom.log_done([(SET_ROOT, bmt, page, [(off, bytes(data))])])
            self.name += ', and one that puts back %s' % back
        self.dom.write_log(first)
        self.size = len(base)
        at = self.dom.log_blk * BLK
        self.log = at, at + self.dom.log_pages * PG
        self.state = v.vd_attr_off + 8
        self.pages = [v.bmt_off(p) for p in range(len(v.bmt))]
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


def failures(t, vol, mode, rest, clean=None, before=None):
    """Each write and each flush fails once, and then the program runs again"""
    n = 0
    before = before or vol.before
    clean = clean or (lambda name: t.clean(name, rest, vol))
    for var, what in ('FAIL_WRITE', 'write'), ('FAIL_FLUSH', 'flush'):
        for i in range(1, 10000):
            t.put(before)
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
            disk = patched(before, [w for g in groups[:-1] for w in g])
            if memory != patched(disk, groups[-1]):
                fail(name, 'not all writes are known')
            for seen in memory, disk:
                t.put(seen)
                rc, out, groups = t.run(mode, t.img)
                if rc not in (0, 1):
                    fail(name, 'then exit status', rc, out)
                t.put(patched(disk, [w for g in groups for w in g]))
                rc, out, _ = t.run(mode, t.img)
                if rc not in (0, 1):
                    fail(name, 'then on the disk: exit status', rc, out)
                clean(name)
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


RSVD = 32 * BLK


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

    def __init__(self, tmp, version, prepare=None, files=200):
        d = Case(tmp, 'safe%d' % version).domain(version=version)
        self.name = 'version %d' % version
        self.s = s = FileSet(d, 'set')
        small_and_large(s)
        for i in range(files):
            s.file('/f%d' % i, i % 200 * 100)
        for i in range(files - 200, files, 7):
            s.unlink('/f%d' % i)
        tag = prepare(d, s) if prepare else 0
        v = d.vols[0]
        d.finish(VD_MOUNTED if prepare else VD_DISMOUNTED)
        self.v4 = version >= 4
        self.end = NIL32 if self.v4 else 0
        self.bmt = [v.bmt_off(p) for p in range(len(v.bmt))]
        self.first = 0 if self.v4 else 1
        self.head = v.free_head_off()
        self.dirs = [d.tagdir_blk * BLK, s.dirbf.pg(0)[1]]
        self.gone = self.dirs[1] + 16 + tag * 8
        self.quota = [s.lookup(n).bf.pg(0)[1] for n in ('/quota.user',
                                                        '/quota.group')]
        self.sbm = v.sbm * BLK
        self.bits = min(len(v.used), 65472)     # those of its first page
        self.log = d.log_blk * BLK, d.log_blk * BLK + d.log_pages * PG
        self.state = v.vd_attr_off + 8
        path = v.path
        d.close()
        with open(path, 'rb') as f:
            self.before = f.read()
        self.cells = [(p, i) for p in range(self.first, len(self.bmt))
                      for i in range(CELLS) if self.cell_free(p, i)]
        # The first page of metadata, which has the mcells of reserved files
        self.rsvd = [RSVD + 16 + i * MCELL for i in range(CELLS)
                     if self.word(RSVD + 24 + i * MCELL) == 0 ==
                     self.word(RSVD + 32 + i * MCELL)]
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
        data[RSVD:RSVD + 12] = bytes(12)
        for at in self.rsvd:
            data[at:at + MCELL] = bytes(MCELL)
        for o in self.dirs:
            data[o:o + 12] = bytes(12)
            data[o + 16:o + 20] = bytes(4)
        for o, i in self.slots:
            at = o + 20 + i * 8
            data[at:at + 4] = bytes(4)
        return data

    def hurt(self, data, rng, used):
        def put(at, *vals, size='I'):
            struct.pack_into('<' + size, data, at, rng.choice(vals))
        some = rng.getrandbits(32)
        page = rng.randrange(self.first, min(len(self.bmt), self.first + 12))
        o = self.bmt[page]
        d = rng.choice(self.dirs)
        kind = rng.randrange(14)
        if kind == 0:           # blocks that are in use, or free
            # Both in one volume would be the sign of a wrong map
            for _ in range(rng.choice((1, 3, 40))):
                bit = rng.randrange(self.bits)
                if data[self.sbm + 8 + bit // 8] >> bit % 8 & 1 == used:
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
        elif kind == 11:
            # Other values of the first and the third are no header of a page
            at = rng.choice((0, 4, 8))
            put(RSVD + at, 0, 1, 2, *{0: (some & ~31,), 4: (NIL32, some),
                                      8: (CELLS,)}[at])
        elif kind == 12:
            put(rng.choice(self.rsvd), 0, some, mcid(0, rng.randrange(CELLS)))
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
    if not vol.v4 and any(vol.word(o + 4, data) == NIL32 for o in vol.bmt):
        fail(what, 'a page of the BMT leads to the end of version 4')
    if vol.rest(data) != rest:
        fail(what, 'something else has changed')
    return data


def full_pages(t, vol, rest):
    """The list of the pages with free mcells goes round in full ones"""
    full = [p for p in range(vol.first, len(vol.bmt))
            if not any(vol.cell_free(p, i) for i in range(CELLS))]
    if not full and not vol.v4:
        fail(vol.name, 'has no full page')
    if full and not vol.v4:
        data = bytearray(vol.before)
        struct.pack_into('<I', data, vol.bmt[full[0]] + 4, NIL32)
        t.put(data)
        rc, out, _ = t.run('-p', t.img)
        if rc != 1:
            fail(vol.name, 'a full page with the end of version 4', rc, out)
        good(t, vol.name + ', a full page', vol, rest)
    for ring in [full[:n] for n in (1, 2) if len(full) >= n]:
        data = bytearray(vol.before)
        struct.pack_into('<I', data, vol.head, ring[0])
        for p, after in zip(ring, ring[1:] + ring[:1]):
            struct.pack_into('<I', data, vol.bmt[p] + 4, after)
        t.put(data)
        what = '%s, a ring of %d full pages' % (vol.name, len(ring))
        rc, out, _ = t.run('-p', t.img)
        if rc != 1:
            fail(what, 'exit status', rc, out)
        good(t, what, vol, rest)


def full_tags(t):
    """The same with the tags: page 0 of a fileset has no free one"""
    vol = Broken(t.tmp, 4, files=1300)
    at = vol.dirs[1]
    data = bytearray(vol.before)
    for i in range(1, 1022):
        if not vol.word(at + 16 + i * 8) & 0x8000:
            return fail(vol.name, 'page 0 of the tags is not full')
    struct.pack_into('<I', data, at + 4, 1)
    struct.pack_into('<I', data, at + 16, 1)
    t.put(data)
    rc, out, _ = t.run('-p', t.img)
    if rc != 1:
        fail(vol.name, 'a ring of a full page of tags: exit status', rc, out)
    good(t, 'a ring of a full page of tags', vol, vol.rest(vol.before))


def safe(t, rng, runs):
    """What can be counted again, and power cuts while that is written"""
    n = cuts = nfailed = 0
    for version in 3, 4:
        vol = Broken(t.tmp, version)
        rest = vol.rest(vol.before)
        full_pages(t, vol, rest)
        for i in range(runs // 2):
            data = bytearray(vol.before)
            used = rng.randrange(2)
            kinds = [vol.hurt(data, rng, used)
                     for _ in range(rng.choice((1, 1, 2, 5)))]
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
            if i % 40 == 0:
                nfailed += failures(t, vol, mode, rest, lambda name:
                                    good(t, what + name, vol, rest), data)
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
    print('%d volumes repaired, %d power cuts, %d failed writes and flushes' %
          (n, cuts, nfailed))


def frag_gap(t):
    """The file with the frags has lost some pages of a group, and its map shows
    no error.  The frags of other files are in these blocks."""
    for name, kind, head in ('v3-frags', 6, 4), ('v4-frags', 5, 0):
        with open(os.path.join(t.images, name + '.img'), 'rb') as f:
            data = bytearray(f.read())
        at = [o + head for c, o in records(data, kind)
              if struct.unpack_from('<I', data, c + 8)[0] == 1 and
              struct.unpack_from('<I', data, c + 16)[0] == 1][0]
        n, = struct.unpack_from('<H', data, at + 2)
        ext = [struct.unpack_from('<2I', data, at + 4 + i * 8)
               for i in range(n)]
        ext.insert(1, (ext[1][0] - 8, NIL32))
        struct.pack_into('<H', data, at + 2, n + 1)
        for i, e in enumerate(ext):
            struct.pack_into('<2I', data, at + 4 + i * 8, *e)
        t.put(data)
        for mode in '-p', '-y':
            rc, out, groups = t.run(mode, t.img)
            if rc != 4 or groups != [[]] or \
                    'have no blocks for some of their pages' not in out or \
                    '64 KB are in use, but no file has them' not in out:
                fail(name, 'a gap in the frags', mode, 'exit status', rc, out)


def wrong_maps(t):
    """A map that leads to a wrong place, or has lost its end, and shows no
    error.  The blocks that no file has are then those of the file, so they must
    not be freed."""
    def moved(data):
        at = [o for _, o in records(data, 5)][-1]
        struct.pack_into('<I', data, at + 8,
                         len(data) // BLK - 4 * PG // BLK & -(PG // BLK))

    def short(data):
        at = [o for _, o in records(data, 1) if any(data[o + 4:o + 8])][-1]
        data[at + 4:at + 12] = bytes(8)

    for name in glob.glob(os.path.join(t.images, 'v[34]-extents.img')):
        with open(name, 'rb') as f:
            before = f.read()
        for damage, text in (moved, 'free in the storage bitmap'), (
                short, 'have no blocks for some of their pages'):
            data = bytearray(before)
            damage(data)
            t.put(data)
            for mode in '-p', '-y':
                rc, out, groups = t.run(mode, t.img)
                if rc != 4 or groups != [[]] or text not in out or \
                        'KB are in use, but no file has them' not in out:
                    fail(os.path.basename(name), damage.__name__, mode,
                         'exit status', rc, out)


def lost_meta(t, rng):
    """One wrong word in the map of a file that the volume itself needs, or a
    link less between the mcells of a file.  What these have lost looks like
    blocks and mcells without an owner, and must not be freed."""
    def first(data, cell, kind=1):
        """Where the count of extents of a reserved file is"""
        at = RSVD + 16 + cell * MCELL
        return [o for c, o in records(data, kind) if c == at][0] + 58

    for version in 3, 4:
        name = os.path.join(t.images, 'v%d-proplists.img' % version)
        with open(name, 'rb') as f:
            before = f.read()
        bmt, _ = rsvd_tag(1, M_BMT if version >= 4 else M_RBMT)
        ends = [o for c, o in records(before, 5)
                if struct.unpack_from('<I', before, c + 8)[0] == bmt]
        # The count and the extents: the place, the old word and the new one
        end = ends[-1] + 4 + 8 * (struct.unpack_from(
            '<H', before, ends[-1] + 2)[0] - 1)
        pages, = struct.unpack_from('<I', before, end)
        misc = first(before, M_MISC)
        cases = [
            ('the boot blocks are lost', misc, '<H', 3, 1),
            ('the boot blocks have lost a page', misc + 18, '<I', 4, 3),
            ('the log has lost a page', first(before, M_LOG) + 10, '<I', 512,
             511),
            ('the BMT has lost its last page', end, '<I', pages, pages - 1)]
        if version >= 4:
            cases.append(('the RBMT is lost', first(before, 0) + 10, '<I', 1,
                          0))
        else:
            cases.append(('the bitmap has lost a page', first(before, M_SBM) +
                          10, '<I', 2, 1))
        links = []
        for page in {c // PG * PG for c, _ in records(before, 2)} | \
                {c // PG * PG for c, _ in records(before, 5)}:
            for off in range(page + 16, page + 16 + CELLS * MCELL, MCELL):
                link, tag, fileset = struct.unpack_from('<I4xI4xI', before, off)
                if link and 0 < tag < 1 << 31 and 0 < fileset < 1 << 31:
                    links.append(off)
        if len(links) < 20:
            fail(name, 'has only', len(links), 'links between mcells')
        for at in rng.sample(links, min(len(links), 12)):
            # The mcell and its volume
            cases.append(('a link between mcells is lost', at, '6s', None,
                          bytes(6)))
        for what, at, fmt, old, new in cases:
            what = 'version %d: %s' % (version, what)
            if old not in (None, struct.unpack_from(fmt, before, at)[0]):
                fail(what, 'found', struct.unpack_from(fmt, before, at)[0])
                continue
            data = bytearray(before)
            struct.pack_into(fmt, data, at, new)
            t.put(data)
            for mode in '-p', '-y':
                rc, out, groups = t.run(mode, t.img)
                if rc != 4 or groups != [[]]:
                    fail(what, mode, 'exit status', rc, out)


def deletions(t, rng):
    """Files whose deletion was not finished, and quotas that are behind"""
    cuts = nfailed = 0
    for version in 3, 4:
        for part, tag_free in (False, True), (False, False), (True, True):
            def prepare(d, s):
                return deleted_file(d, s, part, tag_free)

            vol = Broken(t.tmp, version, prepare)
            vol.name += ', deleted file, part %s, tag free %s' % (part,
                                                                  tag_free)
            for quota in False, True:
                data = bytearray(vol.before)
                if quota:
                    # user 0 and group 0: more blocks, and files than there are
                    vol.name += ', quotas'
                    for m in vol.quota:
                        for at in (m + 8, m + 20) if version < 4 else \
                                (m + 16, m + 32):
                            struct.pack_into('<I', data, at, rng.choice((
                                0, 12345)))
                data = bytes(data)
                t.put(data)
                mode = rng.choice(('-p', '-y'))
                rc, out, groups = t.run(mode, t.img)
                if rc != 1 or 'Finished the deletion of 1 files.' not in out \
                        or 'CLEAN: repaired\n' not in out:
                    fail(vol.name, mode, 'exit status', rc, out)
                    continue
                # Nothing that was in use before, but was not of that file, is
                # another one
                after = t.get()
                vol.cells = [(p, i) for p in range(vol.first, len(vol.bmt))
                             for i in range(CELLS)
                             if vol.cell_free(p, i, after)]
                rest = vol.rest(after)
                good(t, vol.name, vol, rest)
                want = vol.rest(vol.before)
                # The list of deleted files is behind that of the pages
                want[vol.head + 8:vol.head + 16] = bytes(8)
                for m in vol.quota:
                    want[m:m + 48] = rest[m:m + 48]
                want[vol.gone + 4:vol.gone + 8] = rest[vol.gone + 4:
                                                       vol.gone + 8]
                want[vol.gone:vol.gone + 4] = rest[vol.gone:vol.gone + 4]
                if want != rest:
                    fail(vol.name, 'something else has changed')
                for k, writes in enumerate(states(groups, rng, 20)):
                    t.put(patched(data, writes))
                    rc, out, _ = t.run(mode, t.img)
                    if rc not in (0, 1):
                        fail(vol.name, 'power cut', k, 'exit status', rc, out)
                    good(t, '%s, power cut %d' % (vol.name, k), vol, rest)
                    cuts += 1
                nfailed += failures(t, vol, mode, rest, lambda name:
                                    good(t, name, vol, rest), data)
    print('Deleted files: %d power cuts, %d failed writes and flushes' %
          (cuts, nfailed))


def deleted_quotas(t):
    """The quotas count a deleted file whose last user was there at the crash,
    and the mount that frees it takes it off them.  Which files fsck_advfs
    finishes is not asked here: after it the quotas have to fit those left."""
    ids = 0, 7, 9, 100, 3000
    gone = (                    # size, uid, gid, without a user, only its end
        (5 * PG, 0, 0, False, False), (5 * PG, 100, 7, False, False),
        (PG + 3000, 100, 9, False, False), (3000, 0, 0, False, False),
        (2 * PG, 9, 3000, False, False), (PG + 2000, 3000, 100, False, False),
        (3 * PG, 100, 100, True, False), (PG + 1000, 7, 0, True, False),
        (5 * PG, 100, 0, False, True))
    n = 0
    for version in 3, 4:
        size, blks, files = (32, 8, 20) if version < 4 else (48, 16, 32)
        for some in gone, gone[:2] + gone[4:5], gone[2:4], gone[5:8]:
            d = Case(t.tmp, 'dquota%d' % version).domain(version=version)
            s = FileSet(d, 'set')
            small_and_large(s)
            for i, own in enumerate((0, 100, 3000)):
                s.file('/own%d' % i, i * PG + 1000 * i, uid=own, gid=own)
            for i, (length, uid, gid, tag_free, part) in enumerate(some):
                deleted_file(d, s, part, tag_free, '/gone%d' % i, length, uid,
                             gid)
            d.finish(VD_MOUNTED)
            # Where it is, tag, blocks, user, group
            dels = [(f.bf.prim.off + 8, f.tag[0],
                     len(f.bf.map) * 16 + f.frag[1] * 2, f.uid, f.gid)
                    for f in s.deleted]
            at = []
            for name in '/quota.user', '/quota.group':
                q = s.lookup(name)
                at.append({i: q.bf.pg(i * size // PG)[1] + i * size % PG
                           for i in ids if i * size // PG in q.bf.map})
            path = d.vols[0].path
            d.close()
            with open(path, 'rb') as f:
                before = f.read()

            def says(data, k):
                return {i: (struct.unpack_from('<Q', data, o + blks)[0],
                            struct.unpack_from('<I', data, o + files)[0])
                        for i, o in at[k].items()}

            def mounted(data):
                """What they say when the next mount has freed the rest"""
                use = says(data, 0), says(data, 1)
                for at, tag, cnt, *owners in dels:
                    if struct.unpack_from('<I', data, at)[0] == tag:
                        for u, own in zip(use, owners):
                            u[own] = u[own][0] - cnt, u[own][1] - 1
                return use

            live = mounted(before)
            what = 'version %d, %d deleted files with owners' % (version,
                                                                 len(some))
            # As they should be, as if the files had gone, and all wrong
            for wrong in None, live, [dict.fromkeys(a, (5, 9)) for a in at]:
                data = bytearray(before)
                for k in (0, 1) if wrong else ():
                    for i, o in at[k].items():
                        struct.pack_into('<Q', data, o + blks, wrong[k][i][0])
                        struct.pack_into('<I', data, o + files, wrong[k][i][1])
                t.put(data)
                rc, out, _ = t.run('-n', t.img)
                if rc != 0 or ('the quota file says' in out) != (
                        wrong is not None and wrong != (says(before, 0),
                                                        says(before, 1))):
                    fail(what, 'quotas', wrong, '-n', rc, out)
                for mode in '-p', '-y':
                    t.put(data)
                    rc, out, _ = t.run(mode, t.img)
                    if rc not in (0, 1) or '[ERR' in out:
                        fail(what, mode, 'exit status', rc, out)
                    after = t.get()
                    r = subprocess.run([sys.executable, CHECK, '-d', t.img],
                                       stdout=subprocess.PIPE,
                                       stderr=subprocess.STDOUT)
                    if r.returncode != 0:
                        fail(what, mode, 'check.py:',
                             r.stdout.decode(errors='replace'))
                    if mounted(after) != live:
                        fail(what, mode, 'quotas after the next mount:',
                             mounted(after), 'not', live)
                    for again in '-p', '-y':
                        rc, out, groups = t.run(again, t.img)
                        if rc != 0 or groups != [[]] or 'quota' in out:
                            fail(what, mode, 'and', again, rc, out)
                    n += 1
    # Tru64 can count the index of a directory.  That stays in the quotas.
    d = Case(t.tmp, 'dquota-index').domain(version=4)
    s = FileSet(d, 'set')
    s.mkdir('/many')
    for i in range(700):
        s.mknod('/many/entry-%d' % i, stat.S_IFIFO | 0o600)
    deleted_file(d, s, False, False, '/gone0', 5 * PG)
    deleted_file(d, s, False, False, '/gone1', PG + 3000)
    d.finish(VD_MOUNTED)
    at = [s.lookup(name).bf.pg(0) for name in ('/quota.user', '/quota.group')]
    pages = s.lookup('/many').index.npages
    for m, o in at:
        blks, = struct.unpack_from('<Q', m, o + 16)
        struct.pack_into('<Q', m, o + 16, blks + 16 * pages)
    at = [o for _, o in at]
    dels = [(f.bf.prim.off + 8, len(f.bf.map) * 16 + f.frag[1] * 2)
            for f in s.deleted]
    path = d.vols[0].path
    d.close()
    with open(path, 'rb') as f:
        data = f.read()
    for mode in '-p', '-y':
        t.put(data)
        rc, out, _ = t.run(mode, t.img)
        after = t.get()
        want = blks + 16 * pages - sum(
            cnt for o, cnt in dels if not any(after[o:o + 4]))
        if rc != 1 or any(struct.unpack_from('<Q', after, o + 16)[0] != want
                          for o in at):
            fail('quotas with the blocks of an index,', mode, rc, out)
    print('%d repairs with the quotas of deleted files' % n)


def unknown_quotas(t):
    """Deleted files of user 100, whose quotas are 5 files too high: a directory
    with an index, whose blocks Tru64 may have counted or not, and a file that
    fsck_advfs finishes.  So the number of files is known, and the least number
    of blocks, but not if there are too many.  The index itself is not in the
    quotas, so those of user 0 are known."""
    d = Case(t.tmp, 'dquota-unknown').domain(version=4)
    s = FileSet(d, 'set')
    small_and_large(s)
    s.file('/own', PG, uid=100, gid=100)
    deleted_file(d, s, False, False, '/many', 3 * PG, 100, 100)
    deleted_file(d, s, False, False, '/file', 5 * PG, 100, 100)
    deleted_file(d, s, False, False, '/index', 2 * PG)
    many, _, index = s.deleted
    many.bf.put_rec(R_DIR_INDEX, struct.pack('<2I', *index.tag))
    # No FS_STAT: the record with what an index file begins with
    cell, off, _ = index.bf.find_rec(R_FS_STAT)
    cell.vol.mm[off - 2] = R_INDEX
    del s.deleted[2]
    d.finish(VD_MOUNTED)
    at = [s.lookup(name).bf.pg(0) for name in ('/quota.user', '/quota.group')]
    path = d.vols[0].path
    owners = [(o, own) for _, o in at for own in (100, 0)]
    d.close()
    with open(path, 'rb') as f:
        before = f.read()

    def says(data):
        return [(struct.unpack_from('<I', data, o + own * 48 + 32)[0],
                 struct.unpack_from('<Q', data, o + own * 48 + 16)[0])
                for o, own in owners]

    right = says(before)
    gone = [(1, 5 * 16) if own else (0, 0) for _, own in owners]
    for files, blks in (0, 0), (5, 0), (0, -16), (-1, -48), (0, 1000), (9, 99):
        data = bytearray(before)
        for (o, own), (n, k) in zip(owners, right):
            struct.pack_into('<I', data, o + own * 48 + 32, n + files)
            struct.pack_into('<Q', data, o + own * 48 + 16, k + blks)
        for mode in '-n', '-p', '-y':
            t.put(data)
            rc, out, _ = t.run(mode, t.img)
            got = says(t.get())
            if mode == '-n':
                want = [(n + files, k + blks) for n, k in right]
            else:
                want = [(n - x, k - y + (max(blks, 0) if own else 0))
                        for (n, k), (x, y), (_, own) in
                        zip(right, gone, owners)]
            what = 'quotas that are not known', files, blks, mode
            if rc not in (0, 1) or '[ERR' in out or got != want or \
                    (re.search(' 100 has [0-9]+ files', out) is not None) != (
                        files != 0 or blks < 0) or \
                    ('can be too many' in out) != (blks > 0) or \
                    (' 0 has' in out) != (files != 0 or blks != 0):
                fail(*what, got, want, rc, out)
            if mode != '-n' and blks <= 0 and \
                    t.run('-n', t.img)[1].count('has') > 0:
                fail(*what, 'not right after the repair')


def leaks_stay(t, rng):
    """Leaks do no harm.  If -p cannot repair them, it still writes the log"""
    for version in 3, 4:
        vol = Volume(t.tmp, version, 120, rng, True)
        vol.lose(31)
        data = bytearray(vol.before)
        used = {start for _, start in vol.place.values()}
        at = max(a for a in vol.pages if a not in used and
                 struct.unpack_from('<I', data, a + 8)[0] > 1)
        # The first free mcell of a page is not in the list
        head, n = struct.unpack_from('<I4xI', data, at)
        cell = at + 16 + (head & 31) * MCELL
        data[at:at + 4] = data[cell:cell + 4]
        struct.pack_into('<I', data, at + 8, n - 1)
        t.put(data)
        rc, out, groups = t.run('-p', t.img)
        if rc != 0 or 'need -y: they stay' not in out or groups == [[]] or \
                'the log was replayed, ' not in out:
            fail('leaks stay, version %d:' % version, rc, out)
        rc, out, _ = t.run('-p', t.img)
        if rc != 1 or 'CLEAN: repaired\n' not in out:
            fail('leaks without the log, version %d:' % version, rc, out)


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
        full_tags(t)
        wrong_maps(t)
        frag_gap(t)
        lost_meta(t, rng)
        deletions(t, rng)
        deleted_quotas(t)
        unknown_quotas(t)
        leaks_stay(t, rng)
        damage(t, rng, runs)
    print('FAIL: %d' % nfail if nfail else 'PASS')
    return nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
