#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Write logs with the generator of tests/tru64-image, let HP's recovery replay
# them, and compare every byte of the volume with what has to come out.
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
from tru64fs import (BLK, M_BMT, M_RBMT, PGBLKS, SET_ROOT, VD_MOUNTED,
                     FileSet, rsvd_tag)                         # noqa: E402

META, DATA, META_META = 1, 2, 3         # the passes, as the disk has them
IMAGE = 7900                            # most of a page fits in a record
nfail = 0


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
            recs[-1] = recs[-1][:4] + (recs[-2][4],)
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

    def check(self, name, status, want):
        global nfail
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
    log.check('a transaction without end', 2, log.before)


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


def main(argv):
    with tempfile.TemporaryDirectory(
            prefix='advfs-recover-', dir=argv[1] if argv[1:] else None) as tmp:
        for version in (3, 4):
            log = Log(tmp, version)
            for f in (empty, small, order, nested, wrapped, unfinished,
                      damaged):
                f(log)
            log.dom.close()
    print('FAIL: %d' % nfail if nfail else 'PASS')
    return nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
