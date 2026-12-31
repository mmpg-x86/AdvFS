#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Write logs with the generator of tests/tru64-image, let HP's recovery and our
# own tools replay them, and compare every byte of the volume with what has to
# come out.
"""Usage: test-recover.py [directory for the volumes]"""

import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'tru64-image'))
sys.dont_write_bytecode = True

from mktru64 import Case, small_and_large                       # noqa: E402
from tru64fs import (BLK, M_BMT, M_RBMT, PGBLKS, SET_ROOT, VD_DISMOUNTED,
                     VD_MOUNTED, Domain, FileSet, rsvd_tag)     # noqa: E402

META, DATA, META_META = 1, 2, 3         # the passes, as the disk has them
IMAGE = 7900                            # most of a page fits in a record
nfail = nwrote = 0


class Log:
    """A volume, and changes of it that are only in its log"""

    def __init__(self, tmp, version):
        c = Case(tmp, 'v%d' % version)
        self.version = version
        self.path = c.base + '.img'
        self.dom = c.domain(version=version)
        self.set = FileSet(self.dom, 'set')
        small_and_large(self.set)
        self.dom.finish(VD_MOUNTED, False)
        self.vol = self.dom.vols[0]
        self.base = bytes(self.vol.mm)
        self.bmt = rsvd_tag(1, M_BMT if version >= 4 else M_RBMT)
        cell, self.stat, _ = self.set.lookup('/one').bf.find_rec(255)
        self.page = cell.mc >> 5
        self.start()

    def start(self):
        self.vol.mm[:] = self.base
        self.dom.log_recs = []
        self.now = bytearray(self.base)         # with all changes so far
        self.states = []                        # after each record

    def record(self, tag, page, at, off, data, level=0, rpass=META,
               new=True, st=SET_ROOT):
        """Change a page at this byte of the volume: one record"""
        self.now[at + off:at + off + len(data)] = data
        self.dom.log_done([(st, tag, page, [(off, bytes(data))])],
                          level, rpass)
        if not new:             # it belongs to the one before
            recs = self.dom.log_recs
            recs[-1] = recs[-1][:4] + (recs[-2][4],) + recs[-1][5:]
        self.states.append((at + off, bytes(data)))

    def uid(self, uid, whole=False, **kw):
        """Give /one another owner, with a record of 4 bytes or of the page"""
        at = self.vol.bmt_off(self.page)
        off = self.stat + 12 - at
        data = struct.pack('<I', uid)
        if whole:
            page = bytearray(self.now[at:at + IMAGE])
            page[off:off + 4] = data
            off, data = 0, page
        self.record(self.bmt, self.page, at, off, data, **kw)

    def write(self, first, lost=()):
        """Write the log.  The replay begins with this record.  Of the pages
        in lost, some blocks stay as they were."""
        self.dom.write_log(first)
        for page, blocks in lost:
            at = (self.dom.log_blk + page * PGBLKS) * BLK
            for b in blocks:
                self.vol.mm[at + b * BLK:at + (b + 1) * BLK] = \
                    self.base[at + b * BLK:at + (b + 1) * BLK]
        self.vol.mm.flush()
        self.before = bytes(self.vol.mm)

    def expect(self, first, end):
        """The volume after these records"""
        want = bytearray(self.before)
        for at, data in self.states[first:end]:
            want[at:at + len(data)] = data
        return bytes(want)

    def ours(self, name, status, want):
        """What our tools see, without a change of the volume"""
        global nfail
        copy = self.path + '.copy'
        before = bytes(self.vol.mm)
        r = subprocess.run([os.path.join(HERE, 'replayed'), self.path, copy],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=300)
        got = b''
        if r.returncode == 0:
            with open(copy, 'rb') as f:
                got = f.read()
        if (r.returncode != status or (status == 0 and got != want) or
                bytes(self.vol.mm) != before):
            nfail += 1
            print('FAIL: our tools, version %d, %s: exit status %d\n%s' % (
                self.version, name, r.returncode,
                r.stdout.decode(errors='replace')))

    def rest(self, data):
        """All but the log and the state of the volume"""
        data = bytearray(data)
        at = self.dom.log_blk * BLK
        n = self.dom.log_pages * PGBLKS * BLK
        data[at:at + n] = bytes(n)
        at = self.vol.vd_attr_off + 8
        data[at:at + 4] = bytes(4)
        return data

    def repaired(self, name, status, want, must):
        """fsck_advfs -p writes what HP's recovery does.  After that there is
        nothing left for that one, and fixfdmn finds nothing.  must: it may not
        refuse the volume."""
        global nfail, nwrote
        copy = self.path[:-4] + '-repaired.img'
        with open(copy, 'wb') as f:
            f.write(self.vol.mm)
        r = subprocess.run([os.path.join(HERE, '..', 'tru64-image', 'fsck_san'),
                            '-p', copy], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=300)
        out = r.stdout.decode(errors='replace')
        with open(copy, 'rb') as f:
            got = f.read()
        what = 'FAIL: fsck_advfs -p, version %d, %s:' % (self.version, name)
        if r.returncode != 0:
            # Some of the changes make no sense in a real volume
            if must or r.returncode != 4 or got != bytes(self.vol.mm):
                nfail += 1
                print(what, 'exit status %d\n%s' % (r.returncode, out))
            return
        nwrote += 1
        if status != 0 or self.rest(got) != self.rest(want):
            nfail += 1
            print(what, 'it is not what comes out of the recovery\n' + out)
        for cmd in (['./recover', copy], ['./judge.sh', copy]):
            r = subprocess.run(cmd, stdout=subprocess.PIPE, cwd=HERE,
                               stderr=subprocess.STDOUT, timeout=300)
            with open(copy, 'rb') as f:
                same = f.read() == got
            if r.returncode != 0 or not same:
                nfail += 1
                print(what, cmd[0], 'has more to do: exit status %d\n%s' % (
                    r.returncode, r.stdout.decode(errors='replace')))

    def check(self, name, status, want, ours=None, must=False):
        """ours: what our tools see if that is not the same"""
        global nfail
        self.ours(name, 4 if status == 1 else 0, ours or want)
        self.repaired(name, status, want, must)
        r = subprocess.run([os.path.join(HERE, 'recover'), self.path],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=300)
        got = bytes(self.vol.mm)
        name = 'version %d, %s' % (self.version, name)
        if r.returncode != status or got != want:
            nfail += 1
            at = next((i for i in range(0, len(want), BLK)
                       if got[i:i + BLK] != want[i:i + BLK]), None)
            print('FAIL: %s: exit status %d, first other block: %s\n%s' % (
                name, r.returncode, at if at is None else at // BLK,
                r.stdout.decode(errors='replace')))
        else:
            print('ok   %s' % name)


def small(log):
    """Many records of a few bytes, of which only the later ones are active"""
    log.start()
    for i in range(300):
        log.uid(1000 + i)
    log.write(100)
    log.check('small records', 0, log.expect(100, 300))


def order(log):
    """The pass of a record counts for files and the RBMT.  The other metadata
    comes in the order of the log, before all files."""
    log.start()
    d = log.set.lookup('/dir').bf
    at = d.pg(0)[1]
    st, tag = log.set.tag, d.tag
    log.uid(1, rpass=DATA)
    log.record(tag, 0, at, 40, b'data', rpass=DATA, st=st)
    log.uid(2)
    # A tag directory is a file of the domain's own set
    log.record(st, 0, log.set.dirbf.pg(0)[1], 8184, b'tags', rpass=DATA)
    # HP's code never applies this one
    log.record(tag, 0, at, 40, b'meta', rpass=META, st=st)
    log.write(0)
    log.check('order of the passes', 0, log.expect(0, 4))
    if log.version < 4:
        return
    log.start()
    at = log.vol.meta_blk * BLK
    log.uid(4)
    # The last bytes of page 0 of the RBMT, behind the mcells
    log.record(rsvd_tag(1, M_RBMT), 0, at, 7900, b'rbmt', rpass=META_META)
    log.write(0)
    log.check('a change of the RBMT', 0, log.expect(0, 2))


def nested(log):
    """Records of parts of a transaction, and the one that ends it"""
    log.start()
    for i in range(20):
        log.uid(10 * i, level=2)
        log.uid(10 * i + 1, level=1, new=False)
        log.uid(10 * i + 2, new=False)
    log.write(0)
    log.check('parts of transactions', 0, log.expect(0, 60))


def wrapped(log):
    """A log that was full, and goes on at its first page"""
    log.start()
    n = log.dom.log_pages + 90
    for i in range(n):
        log.uid(100000 + i, True)
    log.write(n - 100)
    log.check('a log that begins again', 0, log.expect(n - 100, n))
    # The machine stopped while these pages were written.  What comes behind
    # such a page does not count.
    log.write(n - 100, [(89, range(3, 9))])
    log.check('the last page is not complete', 0, log.expect(n - 100, n - 1))
    log.write(n - 100, [(60, range(15, 16))])
    log.check('a page before the end is not complete', 0,
              log.expect(n - 100, n - 30))


def unfinished(log):
    """What has to be undone needs more of the kernel: nothing is written"""
    log.start()
    log.uid(1)
    log.uid(2, level=1)
    log.write(0)
    # Nothing in these records tells how to undo them, so Tru64 lets them be
    log.check('a transaction without end', 2, log.before, log.expect(0, 2))


def damaged(log):
    """A record for a page that the BMT does not have"""
    log.start()
    log.uid(1)
    log.record(log.bmt, 5000, 0, 0, b'')
    log.write(0)
    log.check('a page that is not there', 1, log.before)


def empty(log):
    """Nothing to do"""
    log.start()
    for i in range(5):
        log.dom.log_done()
    log.write(4)
    log.check('no changes', 0, log.before)


def late(log):
    """The domain was unmounted, so the disk has all of the log.  If its last
    page is damaged, what is before that is older than the disk.  HP's recovery
    applies it all the same."""
    if log.version < 4:
        return                  # it has no need of the log then
    log.start()
    for i in range(300):
        log.uid(2000 + i)
    log.dom.set_vd_state(VD_DISMOUNTED)
    log.write(0)
    want = log.expect(0, 300)
    log.vol.mm[:] = want
    log.vol.mm.flush()
    log.ours('unmounted', 0, want)
    last = max(p for p in range(log.dom.log_pages) if struct.unpack_from(
        '<I', want, (log.dom.log_blk + p * PGBLKS) * BLK)[0])
    assert last > 1
    for p, off, what in ((last, 4, 'type'), (last, 5 * BLK, 'block'),
                         (last - 1, 5 * BLK, 'block of the page before'),
                         (last, 0, 'number')):
        at = (log.dom.log_blk + p * PGBLKS) * BLK + off
        old = bytes(log.vol.mm[at:at + 4])
        log.vol.mm[at:at + 4] = b'\0' * 4 if what == 'number' else b'\xff' * 4
        log.vol.mm.flush()
        log.ours('unmounted, damaged %s' % what, 0, bytes(log.vol.mm))
        log.vol.mm[at:at + 4] = old
    # A page of zeros was never written by Tru64, and a record is not the last
    # one because its pointer to the next one is gone
    page = (log.dom.log_blk + last * PGBLKS) * BLK
    old = bytes(log.vol.mm[page:page + PGBLKS * BLK])
    rec = 32                    # the third one of the page, behind its header
    for _ in range(2):
        rec = 32 + 4 * struct.unpack_from('<H', old, rec + 2)[0]
    assert struct.unpack_from('<I', old, rec + 4)[0]
    for new, what in ((bytes(PGBLKS * BLK), 'page of zeros'),
                      (old[:rec + 4] + bytes(4) + old[rec + 8:], 'record')):
        log.vol.mm[page:page + PGBLKS * BLK] = new
        log.vol.mm.flush()
        log.ours('unmounted, damaged %s' % what, 0, bytes(log.vol.mm))
        log.vol.mm[page:page + PGBLKS * BLK] = old
    log.dom.set_vd_state(VD_MOUNTED)


class Edge(Log):
    """A volume whose size is not a multiple of a page.  In version 3 a page can
    begin at any even block, and here one ends with the volume."""

    def __init__(self, tmp):
        self.version = 3
        self.path = os.path.join(tmp, 'edge.img')
        self.dom = Domain([self.path], 131078, version=3)
        self.set = FileSet(self.dom, 'set')
        self.vol = self.dom.vols[0]
        cursor, self.vol.cursor = self.vol.cursor, self.vol.nblks - PGBLKS
        self.set.mkdir('/end')
        self.vol.cursor = cursor
        self.dom.finish(VD_MOUNTED, False)
        self.base = bytes(self.vol.mm)

    def check_end(self):
        d = self.set.lookup('/end').bf
        at = d.pg(0)[1]
        assert at == len(self.base) - PGBLKS * BLK
        self.start()
        for off in 40, 4096, 7000, 8184:
            self.record(d.tag, 0, at, off, b'data', rpass=DATA,
                        st=self.set.tag)
        self.write(0)
        # recover.c only has pages at a multiple of their size
        self.ours('a page at the end of the volume', 0, self.expect(0, 4))


def main(argv):
    global nfail
    with tempfile.TemporaryDirectory(
            prefix='advfs-recover-', dir=argv[1] if argv[1:] else None) as tmp:
        for version in (3, 4):
            log = Log(tmp, version)
            for f in (empty, small, order, nested, wrapped, unfinished,
                      damaged, late):
                f(log)
            log.dom.close()
        log = Edge(tmp)
        log.check_end()
        log.dom.close()
    print('fsck_advfs -p has written %d volumes' % nwrote)
    if nwrote < 10:
        nfail += 1
    print('FAIL: %d' % nfail if nfail else 'PASS')
    return nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
