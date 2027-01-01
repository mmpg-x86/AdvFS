#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Let lib/advfs/advfs_t64_log.c write records to the log of a volume, and HP's
# recovery replay them.  Every byte of the volume is compared with what has to
# come out, also if some pages of a record did not reach the disk.
"""Usage: test-log-writer.py [seed]"""

import ctypes
import importlib.util
import os
import random
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location(
    'test_recover', os.path.join(HERE, 'test-recover.py'))
base = importlib.util.module_from_spec(spec)
spec.loader.exec_module(base)

from tru64fs import (BLK, M_RBMT, PGBLKS, SET_ROOT, rsvd_tag)   # noqa: E402

PG = 8192
MAXPGS = 64                     # in one record
ALL = range(PGBLKS)             # the blocks of a page
u16, u32 = ctypes.c_uint16, ctypes.c_uint32

lib = ctypes.CDLL(os.path.join(HERE, 'build', 'log-writer.so'))
lib.advfs_t64_rec_add.restype = ctypes.c_bool


class Addr(ctypes.Structure):
    """advfs_log_rec_addr_t"""
    _fields_ = [('page', u16), ('offset', u16), ('lsn', u32)]


class LogState(ctypes.Structure):
    """advfs_t64_log_t"""
    _fields_ = [('pages', u32), ('page', u32), ('lsn', u32),
                ('dmn', u32 * 2), ('last', Addr)]


class Rec(ctypes.Structure):
    """advfs_t64_rec_t"""
    _fields_ = [('pg', ctypes.c_void_p), ('max', u32), ('pos', u32)]


def tag_of(t):
    return (u32 * 2)(*(x & 0xffffffff for x in t))


class Writer:
    """Records behind the end of a log.  log is one of test-recover.py."""

    def __init__(self, log, start_page=0, start_lsn=2):
        self.log = log
        log.start()
        for _ in range(5):
            log.dom.log_done()
        log.dom.write_log(4, start_page, start_lsn)
        log.vol.mm.flush()
        self.now = bytearray(log.vol.mm)        # with all changes so far
        self.recs = []          # (address, first page, pages, changes)
        self.state = LogState()
        # The five records are in one page, and each has the next LSN
        end, lsn = start_page % log.dom.log_pages, start_lsn + 8
        last = Addr(end, 92, lsn)
        lib.advfs_t64_log_init(ctypes.byref(self.state), log.dom.log_pages,
                               tag_of(log.dom.id), end, lsn,
                               ctypes.byref(last))

    def rec(self, changes, start=None, rpass=base.DATA):
        """A record with changes of (set tag, tag, page, place on the volume,
        [(offset, data)]).  The recovery begins at the record start, or here."""
        pgs = [ctypes.create_string_buffer(PG) for _ in range(MAXPGS)]
        pg = (ctypes.c_void_p * MAXPGS)(*map(ctypes.addressof, pgs))
        rec = Rec()
        lib.advfs_t64_rec_begin(ctypes.byref(rec), pg, MAXPGS)
        done = []
        for st, tag, page, at, parts in changes:
            for off, data in parts:
                self.now[at + off:at + off + len(data)] = data
                done.append((at + off, bytes(data)))
            rng = (u32 * (2 * len(parts)))(
                *(x for off, data in parts for x in (off, len(data))))
            assert lib.advfs_t64_rec_add(
                ctypes.byref(rec), tag_of(st), tag_of(tag), page,
                bytes(self.now[at:at + PG]), rng, len(parts))
        addr = Addr(self.state.page, 0, self.state.lsn)
        redo = None if start is None else ctypes.byref(self.recs[start][0])
        n = lib.advfs_t64_rec_end(ctypes.byref(rec), ctypes.byref(self.state),
                                  len(self.recs) + 1, rpass, redo)
        self.recs.append((addr, [p.raw for p in pgs[:n]], done))
        return len(self.recs) - 1

    def recovered(self, end):
        """What follows is written after a recovery that ended with this
        record.  The newest page is that of the last one."""
        addr, pgs, _ = self.recs[end]
        page = (addr.page + len(pgs) - 1) % self.log.dom.log_pages
        lib.advfs_t64_log_init(ctypes.byref(self.state),
                               self.log.dom.log_pages,
                               tag_of(self.log.dom.id), page, self.state.lsn,
                               ctypes.byref(addr))

    def write(self, lost=None):
        """Write all pages.  lost has the blocks that do not reach the disk,
        by (record, page of it)."""
        mm = self.log.vol.mm
        for i, (addr, pgs, _) in enumerate(self.recs):
            for k, pg in enumerate(pgs):
                page = (addr.page + k) % self.log.dom.log_pages
                at = (self.log.dom.log_blk + page * PGBLKS) * BLK
                for b in ALL:
                    if lost is None or b not in lost.get((i, k), ()):
                        mm[at + b * BLK:at + (b + 1) * BLK] = \
                            pg[b * BLK:(b + 1) * BLK]
        mm.flush()

    def check(self, name, first, end, must=False):
        """Of all records, the recovery has to replay these.  must: and
        fsck_advfs -p has to write it."""
        want = bytearray(self.log.vol.mm)
        for _, _, done in self.recs[first:end]:
            for at, data in done:
                want[at:at + len(data)] = data
        self.log.check(name, 0, bytes(want), must=must)

    # Changes for rec()

    def change(self, st, tag, page, at, off, data, whole):
        """With whole the record has the whole page"""
        if whole:
            new = bytearray(self.now[at:at + PG])
            new[off:off + len(data)] = data
            off, data = 0, bytes(new)
        return (st, tag, page, at, [(off, data)])

    def uid(self, uid, whole=False):
        """Another owner for /one"""
        log = self.log
        at = log.vol.bmt_off(log.page)
        return self.change(SET_ROOT, log.bmt, log.page, at,
                           log.stat + 12 - at, struct.pack('<I', uid), whole)

    def dir(self, data, off=40, whole=False):
        """Bytes in the page of /dir"""
        d = self.log.set.lookup('/dir').bf
        return self.change(self.log.set.tag, d.tag, 0, d.pg(0)[1], off, data,
                           whole)

    def tags(self, data, off=8184):
        """Bytes in the tag directory"""
        s = self.log.set
        return self.change(SET_ROOT, s.tag, 0, s.dirbf.pg(0)[1], off, data,
                           False)

    def rbmt(self, data):
        """Bytes behind the mcells of the RBMT"""
        return self.change(SET_ROOT, rsvd_tag(1, M_RBMT), 0,
                           self.log.vol.meta_blk * BLK, 7900, data, False)

    def large(self, uid=2):
        """Four pages of the log"""
        return [self.uid(uid, True), self.dir(b'crsh', 40, True),
                self.uid(uid + 1, True), self.dir(b'cr2h', 40, True)]


def records(log):
    w = Writer(log)
    a = w.rec([w.uid(111)])
    w.rec([w.dir(b'data')], a)
    w.rec([w.uid(333), w.tags(b'tags')], a)
    w.write()
    w.check('three small records', 0, 3)

    w = Writer(log)
    changes = [w.uid(7, True), w.dir(b'DIRX', 40, True), w.tags(b'TAGS')]
    if log.version >= 4:
        changes.append(w.rbmt(b'rbmt'))
    changes += [w.dir(b'dir2', 400, True), w.uid(8, True),
                w.dir(b'dir3', 800, True)]
    w.rec(changes)
    w.write()
    w.check('one large record for files of all kinds', 0, 1)

    w = Writer(log)
    st, tag, page, at, _ = w.dir(b'')
    w.rec([(st, tag, page, at, [(off, bytes([off // 16 % 251 + 1] * 8))
                                for off in range(0, PG, 16)]), w.uid(5)])
    w.write()
    w.check('512 ranges in a page', 0, 1)

    # Without changes it is what a clean unmount leaves
    w.rec([])
    w.write()
    w.check('a clean end', 2, 2)

    w = Writer(log, log.dom.log_pages - 2, 5000)
    a = w.rec([w.uid(1)])
    b = w.rec(w.large(), a)
    w.rec([w.tags(b'last')], b)
    w.write()
    w.check('a record over the end of the log', 0, 3)


def many_pages(log):
    w = Writer(log)
    changes = []
    for i in range(15):
        changes += [w.uid(100 + i, True), w.dir(b'%04d' % i, 40 + 8 * i, True)]
    a = w.rec(changes)
    w.rec([w.tags(b'aftr')], a)
    w.write()
    w.check('a record of 30 whole pages', 0, 2)
    w = Writer(log)
    a = w.rec([w.uid(1)])
    w.rec(changes, a)
    w.write({(1, 17): range(4, 16)})
    w.check('the same, torn in the middle', 0, 1)


def crashes(log):
    """The machine stops while the last record is being written, so that none
    of it counts.  In a log that was full, old pages stay in its place."""
    for name, lost in (
            ('first page lost', {0: ALL}), ('second page lost', {1: ALL}),
            ('last page lost', {3: ALL}), ('first page torn', {0: ALL[5:]}),
            ('third page torn', {2: ALL[1:3]}),
            ('only the last page', {0: ALL, 1: ALL, 2: ALL})):
        w = Writer(log)
        a = w.rec([w.uid(1), w.tags(b'one!')])
        w.rec(w.large(), a)
        w.write({(1, p): blocks for p, blocks in lost.items()})
        w.check('new log, ' + name, 0, 1)

        w = Writer(log)
        n = None
        for i in range(log.dom.log_pages + 40):
            n = w.rec([w.uid(1000 + i)], n)
        w.rec(w.large(), n)
        w.write({(n + 1, p): blocks for p, blocks in lost.items()})
        w.check('full log, ' + name, n, n + 1)

    # Two records are on their way, and of both something is missing
    for name, one, two in (
            ('one lost, and the first page of the next', ALL, {0: ALL}),
            ('one lost, and the next torn', ALL, {1: ALL[5:]}),
            ('one torn, and the next torn', ALL[3:], {0: ALL[5:], 2: ALL})):
        for full in 0, log.dom.log_pages + 40:
            w = Writer(log)
            n = a = w.rec([w.uid(1)])
            for i in range(full):
                n = w.rec([w.uid(1000 + i)], n)
            w.rec([w.uid(3, True)], n)
            w.rec(w.large(), n)
            w.write({(n + 1, 0): one,
                     **{(n + 2, p): blocks for p, blocks in two.items()}})
            w.check(('full log, ' if full else 'new log, ') + name, n, n + 1)

    # Two crashes: behind the record of the first recovery are pages that never
    # counted.  The record of the second one goes over such a page, and is torn.
    for full in 0, log.dom.log_pages + 40:
        for cut in ALL[1:], ALL[5:], ALL[15:], ALL[:3]:
            w = Writer(log)
            n = w.rec([w.uid(1)])
            for i in range(full):
                n = w.rec([w.uid(1000 + i)], n)
            w.rec(w.large(), n)
            w.recovered(n)
            w.rec([])
            w.rec(w.large() + [w.uid(9, True)], n + 2)
            w.recovered(n + 2)
            w.rec([])
            w.write({(n + 1, 0): ALL, (n + 3, 0): ALL, (n + 4, 0): cut})
            w.check('%s log, the record of a second recovery torn, %d blocks'
                    % ('full' if full else 'new', PGBLKS - len(cut)),
                    n + 2, n + 2, True)

    # A change is put back, in a log page that is not complete, and no metadata
    # was written.  The disk then looks as if it had that already.
    old = struct.unpack_from('<I', log.base, log.stat + 12)[0]
    for cut in ALL[1:], ALL[5:], ALL[15:], ALL[:1], ALL[3:9]:
        for more in [], [w.tags(b'new!')]:
            w = Writer(log)
            n = w.rec([w.uid(77)])
            w.rec([w.uid(old)] + more, n)
            w.write({(1, 0): cut})
            w.check('a change is put back%s, without blocks %d to %d' %
                    (' with another' if more else '', cut[0], cut[-1]), 0, 1,
                    True)

    # The recovery starts at a record that is not complete
    for before in 0, 1, 3:
        w = Writer(log)
        for i in range(before):
            w.rec([w.uid(1 + i)])
        w.rec(w.large())
        w.write({(before, p): ALL for p in range(1, len(w.recs[before][1]))})
        w.check('the first record not complete, %d before it' % before,
                before, before)

    # The last record goes on at the first page of the log, and one before it
    # is not there.  Only the address of the start, which each page of the last
    # record has, can tell where to look for that.
    w = Writer(log)
    for i in range(2 * log.dom.log_pages - 8):
        w.rec([])
    n = a = w.rec([w.uid(1)])
    for i in range(4):
        n = w.rec([w.uid(10 + i)], a)
    w.rec(w.large(), a)
    w.write({(n - 1, 0): ALL})
    w.check('full log, a record before the last one lost', a, n - 1)


def ranges(rnd):
    """Pieces of a page, in order, of any length and alignment"""
    marks = sorted(rnd.sample(range(PG + 1), 2 * rnd.choice(
        (1, 2, 5, 40, 300))))
    return [(a, rnd.randbytes(b - a)) for a, b in zip(marks[::2], marks[1::2])]


def anything(log, seed):
    """Random changes of /dir, which HP's code does not look at"""
    rnd = random.Random(seed)
    w = Writer(log, 0, 2 * rnd.randrange(1, 999))
    # The log can be empty, full, or full several times
    first = rnd.randrange(3 * log.dom.log_pages)
    for _ in range(first):
        w.rec([])
    st, tag, page, at, _ = w.dir(b'')
    end, lost = first + rnd.randrange(1, 9), None
    for i in range(first, end):
        w.rec([(st, tag, page, at, ranges(rnd))
               for _ in range(rnd.randrange(1, 9))] + [w.uid(i)],
              first if i > first else None)
    if rnd.random() < 0.5:
        end -= 1
        lost = {(end, rnd.randrange(len(w.recs[end][1]))): rnd.sample(
            ALL, rnd.randrange(1, PGBLKS + 1))}
    w.write(lost)
    w.check('random records, seed %d%s' % (seed, ', not complete'
                                           if lost else ''), first, end)


def main(argv):
    seed = int(argv[1]) if argv[1:] else 1
    with tempfile.TemporaryDirectory(prefix='advfs-log-writer-') as tmp:
        for version in (3, 4):
            log = base.Log(tmp, version)
            records(log)
            many_pages(log)
            crashes(log)
            for i in range(30):
                anything(log, seed + i)
            log.dom.close()
    print('FAIL: %d' % base.nfail if base.nfail else 'PASS')
    return base.nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
