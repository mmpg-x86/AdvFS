#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# advfs-replay must show the log of the images of mktru64.py, the changes that
# are only there, and what is wrong with a damaged log.  It must never crash or
# write.
"""Usage: test-replay.py advfs-replay image-directory [seed [runs]]"""

import glob
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

from mktru64 import Case, small_and_large                       # noqa: E402
from tru64fs import (FileSet, M_BMT, M_LOG, M_RBMT, SET_ROOT,   # noqa: E402
                     VD_MOUNTED, rsvd_tag)

PG = 8192
BLK = 512
nfail = 0


def fail(*what):
    global nfail
    nfail += 1
    if nfail <= 30:
        print('FAIL:', *what)


class Test:
    def __init__(self, prog, images):
        self.prog = os.path.abspath(prog)
        self.images = images
        self.tmp = tempfile.mkdtemp(prefix='advfs-tru64-')
        self.img = os.path.join(self.tmp, 'x.img')

    def run(self, vols, *cmd):
        more = [a for v in vols[1:] for a in ('-V', v)]
        try:
            r = subprocess.run([self.prog, *more, vols[0], *cmd],
                               stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, timeout=300)
        except subprocess.TimeoutExpired:
            return None, 'timeout'
        return r.returncode, r.stdout.decode(errors='replace')

    def want(self, vols, cmd, rc, *texts):
        got, out = self.run(vols, *cmd.split())
        if got != rc or any(not re.search(x, out, re.M) for x in texts):
            fail(os.path.basename(vols[0]), cmd, 'exit status', got,
                 'instead of', rc, 'or not', texts, out[-3000:])
        return out

    def write(self, data):
        with open(self.img, 'wb') as f:
            f.write(data)
        return [self.img]


def healthy(t):
    """The images of mktru64.py"""
    for img in sorted(glob.glob(os.path.join(t.images, '*.img'))):
        if img.endswith('.2.img'):
            continue
        vols = [img]
        if img.endswith('.1.img'):
            vols = sorted(glob.glob(img[:-5] + '*.img'))
        before = [os.stat(v).st_mtime_ns for v in vols]
        dirty = 'dirtylog' in img
        for cmd in ('scan', 'verify', 'dump', 'replay --dry-run'):
            out = t.want(vols, cmd, 0)
            if dirty and '1 pages are not the same' not in out:
                fail(img, cmd, 'does not show the changes', out)
            if not dirty and re.search('[1-9][0-9]* pages are not', out):
                fail(img, cmd, 'shows changes', out)
        if not dirty:
            t.want(vols, 'verify', 0, '^verify: OK$', ' 1 records$')
        if len(vols) > 1:
            t.want(vols[:1], 'verify', 1, 'has 2 volumes, but only 1',
                   '^verify: FAIL')
        if 'v3' in img and not dirty:
            t.want(vols, 'scan', 0, 'nothing to replay')
        t.want(vols, 'replay', 1, 'Nothing was changed', '--dry-run')
        t.want(vols, 'replay --dry-run --to-lsn 2', 2)
        if before != [os.stat(v).st_mtime_ns for v in vols]:
            fail(img, 'was written')


def domain(t, version, **kw):
    d = Case(t.tmp, 'log').domain(version=version, **kw)
    small_and_large(FileSet(d, 'set'))
    d.log_done()
    d.finish(VD_MOUNTED, False)
    return d


def changes(t, version):
    """A finished change, one that is not, and a file that was removed"""
    d = domain(t, version)
    v = d.vols[0]
    first = len(d.log_recs)
    bmt = rsvd_tag(1, M_BMT if version >= 4 else M_RBMT)
    place = v.bmt_off(0) // BLK
    d.log_done([(SET_ROOT, bmt, 0, [(4000, b'abcd'), (4100, b'efghijkl')])],
               agent=5)
    one = d.log_done([(SET_ROOT, bmt, 0, [(5000, b'more')])], level=1,
                     agent=7, undo=b'old bytes')
    d.log_done([(SET_ROOT, bmt, 0, [(6000, b'more')])], level=1, agent=8,
               undo=b'old', ftx=one)
    gone = d.sets[0].tag[0]
    d.log_done([((gone, 0x8001), (999, 0x8001), 3, [(8, b'data')])],
               agent=148)
    d.write_log(first)
    vols = [v.path]
    text = [r'^record lsn \d+ page 0 word \d+: change \d+ level 0 member 0 '
            r'pass 2 agent 5 bs_bmt_put_rec_v1$',
            r'^  BMT of volume 1 page 0: bytes 4000\+4, 4100\+8$',
            r'change %d level 1 .* bs_bmt_alloc_mcell_v1, left out$' % one,
            r'change %d level 1 .*_link_mcell_v1, left out$' % one,
            '^  9 bytes to undo, 0 for the end of the change, 0 to do again',
            r'^  tag 999\.8001 of fileset %d\.8001 page 3: bytes 8\+4$' % gone,
            '^log: 1 changes were not finished, 2 records are left out$',
            'was not unmounted, 1 pages are not the same']
    t.want(vols, 'dump', 0, '^dump: 4 records$', *text)
    out = t.want(vols, 'replay --dry-run', 0, *text)
    todo = [x for x in out.splitlines() if ' volume 1 block ' in x]
    if len(todo) != 1 or not re.fullmatch(
            r'  lsn \d+ +volume 1 block %d +BMT of volume 1 page 0: '
            r'bytes 4000\+4, 4100\+8' % place, todo[0]):
        fail('version', version, 'block', place, 'other changes', out)
    out = t.want(vols, 'scan', 0, ' 4 records$', '^  page 0 +lsn 2 .*first')
    if 'record lsn' in out:
        fail('version', version, 'scan shows records', out)

    data = bytearray(v.mm)
    log = d.log_blk * BLK

    def damaged(what, at, new, rc, *texts):
        bad = bytearray(data)
        bad[log + at:log + at + len(new)] = new
        t.want(t.write(bad), 'verify', rc, *texts)

    damaged('type', 5 * PG + 4, b'junk', 1, '^  page 5 .*not a page of this',
            ' 1 damaged$', '^verify: FAIL')
    damaged('torn', 7 * PG + 512, b'junk', 0)
    # The page in front of it is the last one
    damaged('torn', PG, struct.pack('<4IH', 100, M_LOG, *d.id, 1), 0,
            ' 1 written in part', 'last write is not complete',
            '^verify: OK')
    damaged('all', 0, bytes(PG), 1, 'no page has a record|cannot be used',
            '^verify: FAIL')
    # A record is damaged, but those in front of it are still shown
    off = 32 + 4 * int(re.search(r'word (\d+): .* agent 8 ', t.want(
        vols, 'dump', 0))[1])
    bad = bytearray(data)
    bad[log + off + 48] ^= 0xff                 # the type
    t.want(t.write(bad), 'dump', 1, ' agent 5 ', '^dump: 2 records$',
           '^log: it cannot be used: ', 'not finished is not known$')
    d.close()


def fewer_volumes(t, version):
    """The number of volumes is only right in the log, after a crash"""
    d = domain(t, version)
    v = d.vols[0]
    first = len(d.log_recs)
    page = 32 * BLK                     # the first one of the RBMT
    at = v.mm.find(struct.pack('<I2H', 0o744, 1, 0), page, page + PG) + 4
    if at < page:
        sys.exit('no number of volumes')
    v.mm[at:at + 2] = struct.pack('<H', 2)
    d.log_done([(SET_ROOT, rsvd_tag(1, M_RBMT), 0,
                 [(at - page, struct.pack('<H', 1))])])
    d.write_log(first)
    out = t.want([v.path], 'verify', 0, '^verify: OK', '1 pages are not')
    if 'has 2 volumes' in out:
        fail('version', version, 'the log was not used', out)
    # The other way round it is the log that says so
    v.mm[at:at + 2] = struct.pack('<H', 1)
    d.log_recs[-1:] = []
    d.log_done([(SET_ROOT, rsvd_tag(1, M_RBMT), 0,
                 [(at - page, struct.pack('<H', 2))])])
    d.write_log(first)
    t.want([v.path], 'verify', 1, 'has 2 volumes, but only 1',
           '^verify: FAIL')
    d.close()


def old_number(t, version):
    """A volume that had the log before still has the old number of volumes"""
    d = domain(t, version, nvols=2, old_log=True)
    d.write_log(0)
    for vols in d.vols, d.vols[::-1]:
        t.want([v.path for v in vols], 'verify', 0, '^verify: OK')
    d.close()


def gap(t, version):
    """Pages at the end of the log that were on their way at the same time"""
    d = domain(t, version)
    bmt = rsvd_tag(1, M_BMT if version >= 4 else M_RBMT)
    first = len(d.log_recs)
    for i in range(2500):
        d.log_done([(SET_ROOT, bmt, 0, [(4000 + 8 * (i % 400), b'%8d' % i)])])
    d.write_log(first)
    v = d.vols[0]
    data, log = bytes(v.mm), d.log_blk * BLK
    path = [v.path]
    last = int(re.search(r'and ends on page (\d+)', t.want(
        path, 'verify', 0))[1])
    if last < 40:
        sys.exit('the log is too short')

    def without(what, new, rc, *texts, back=1):
        bad = bytearray(data)
        at = log + (last - back) * PG
        bad[at:at + PG] = new
        out = t.want(t.write(bad), 'verify', rc,
                     'ends on page %d,' % (last - back - 1), *texts)
        if ('These are many' in out) != (rc == 0 and back > 31):
            fail('version', version, what, out)
        if ('its end is left out' in out) != (rc != 0):
            fail('version', version, what, out)

    # Nothing was there before, or what the log had a round earlier
    new = data[log + (last + 2) * PG:log + (last + 3) * PG]
    for back in (1, 31, 32):
        without('never written', new, 0, 'last write is not complete, and '
                '%d pages at the end are left out' % (back + 1), '^verify: OK',
                back=back)
    old = data[log + PG:log + 2 * PG]
    without('an older one', old, 0, 'last write is not complete',
            '^verify: OK')
    without('damaged', bytes(PG), 1, 'its end is left out',
            '^verify: FAIL')
    d.close()


def random_damage(t, seed, runs):
    rnd = random.Random(seed)
    good = []
    for version in (3, 4):
        d = Case(t.tmp, 'r%d' % version).domain(version=version, log_pages=16)
        small_and_large(FileSet(d, 'set'))
        bmt = rsvd_tag(1, M_BMT if version >= 4 else M_RBMT)
        d.finish(VD_MOUNTED, False)
        for i in range(120):
            what = [(SET_ROOT, bmt, 0, [(4 * i, b'%4d' % i),
                                        (4000 + 8 * i, b'x' * 8)])]
            if i % 3 == 2:
                d.log_done(what, level=1, undo=b'u' * i)
            else:
                d.log_done(what)
        d.write_log(20)
        good.append((bytes(d.vols[0].mm), d.log_blk * BLK))
        d.close()
    found = 0
    for i in range(runs):
        data, log = rnd.choice(good)
        data = bytearray(data)
        for _ in range(rnd.choice((1, 1, 2, 5, 20))):
            at = log + rnd.randrange(6 * PG // 4) * 4
            if rnd.random() < 0.1:
                data[at:at + 512] = bytes(512)
            else:
                data[at:at + 4] = struct.pack('<I', rnd.choice((
                    0, 1, 0xffffffff, 0x7fffffff, rnd.getrandbits(32),
                    rnd.getrandbits(9), 1 << rnd.randrange(32) ^
                    struct.unpack_from('<I', data, at)[0])))
        vols = t.write(data)
        for cmd in ('scan', 'verify', 'dump', 'replay --dry-run'):
            rc, out = t.run(vols, *cmd.split())
            found += rc == 1 and cmd == 'verify'
            if rc not in (0, 1) or 'Sanitizer' in out or \
                    'runtime error' in out:
                fail('run', i, cmd, 'exit status', rc, out[-2000:])
        with open(t.img, 'rb') as f:
            if f.read() != data:
                fail('run', i, 'was written')
    print('%d of %d logs with random damage are not usable' % (found, runs))


def main(argv):
    if len(argv) < 3:
        sys.exit(__doc__)
    os.environ['ASAN_OPTIONS'] = 'exitcode=99'
    os.environ['UBSAN_OPTIONS'] = 'exitcode=98'
    seed = int(argv[3]) if len(argv) > 3 else 1
    runs = int(argv[4]) if len(argv) > 4 else 200
    t = Test(argv[1], argv[2])
    try:
        healthy(t)
        changes(t, 3)
        changes(t, 4)
        gap(t, 3)
        gap(t, 4)
        fewer_volumes(t, 3)
        fewer_volumes(t, 4)
        old_number(t, 3)
        old_number(t, 4)
        random_damage(t, seed, runs)
    finally:
        shutil.rmtree(t.tmp)
    print('FAILED: %d' % nfail if nfail else 'PASS')
    return nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
