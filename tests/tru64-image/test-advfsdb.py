#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Look at the images of mktru64.py with advfsdb: names, attributes and contents
# must be those of the lists, and "owner" must know each block of each file.
# Then damage the images at random: no command may crash or run forever.
"""Usage: test-advfsdb.py advfsdb image-directory [seed [runs]]"""

import glob
import hashlib
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile

BLK = 512
PG = 8192
nfail = 0


def fail(*what):
    global nfail
    nfail += 1
    if nfail <= 30:
        print('FAIL:', *what)


class Test:
    def __init__(self, db, images):
        self.db = os.path.abspath(db)
        self.images = images

    def vols(self, case):
        one = os.path.join(self.images, case + '.img')
        return [one] if os.path.exists(one) else sorted(
            glob.glob(os.path.join(self.images, case + '.[12].img')))

    def run(self, vols, *cmd, opts=()):
        """Exit status, or None if it did not end, output and messages"""
        more = [a for v in vols[1:] for a in ('-V', v)]
        try:
            r = subprocess.run([self.db, *more, *opts, vols[0], *cmd],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                               timeout=300)
        except subprocess.TimeoutExpired:
            return None, b'', 'timeout'
        return r.returncode, r.stdout, r.stderr.decode(errors='replace')

    def good(self, vols, *cmd, opts=()):
        rc, out, err = self.run(vols, *cmd, opts=opts)
        if rc != 0:
            fail(os.path.basename(vols[0]), *opts, *cmd, 'exit', rc, err)
        return out.decode(errors='replace')


def entries(path):
    """The lines of a list whose names advfsdb shows as they are"""
    res = {}
    with open(path, 'rb') as f:
        for line in f.read().split(b'\n'):
            p = line.split(b'|')
            if len(p) == 10 and all(0x20 <= c < 0x7f and c != 0x5c
                                    for c in p[0]):
                res[p[0].decode()] = [x.decode(errors='replace') for x in p]
    return res


def runs_of(out):
    """The extents that "stat" shows: volume, first and last block"""
    return [tuple(map(int, m)) for m in
            re.findall(r'volume (\d+) blocks (\d+)-(\d+)', out)]


def known(name, want):
    """Files that advfsdb has to say something about"""
    return (want[0] == '/only-hole' and name.startswith('v3')) or (
        want[0] == '/large' and 'proplists' in name)


def one_file(t, name, vols, opts, tag, want):
    if known(name, want):
        out = t.run(vols, 'stat', '#' + tag, opts=opts)[1].decode()
        if 'DAMAGED' not in out and '[ERR]' not in out:
            fail(name, want[0], 'has no message', out)
        return runs_of(out)
    out = t.good(vols, 'stat', '#' + tag, opts=opts)
    m = re.search(r'mode=0(\d+) uid=(\d+) gid=(\d+) nlink=(\d+) size=(\d+)',
                  out)
    if m is None:
        fail(name, want[0], 'no attributes', out)
        return []
    if (int(m[1], 8) & 0o7777 != int(want[2], 8) or m[2] != want[3] or
            m[3] != want[4]):
        fail(name, want[0], 'attributes', m[0], 'instead of', want[2:5])
    if want[1] == 'f':
        if m[5] != want[5]:
            fail(name, want[0], 'size', m[5], 'instead of', want[5])
        if int(want[5]) > 1 << 30:
            return runs_of(out)         # a hole, with nothing to read
        rc, data, err = t.run(vols, 'cat', '#' + tag, opts=opts)
        if rc != 0 or hashlib.md5(data).hexdigest() != want[9]:
            fail(name, want[0], 'has other contents, exit', rc, err)
    elif want[1] == 'l' and 'Target: ' + want[8] not in out:
        fail(name, want[0], 'has another target:', out)
    if 'Mcell' not in t.good(vols, 'tag', tag, opts=opts):
        fail(name, want[0], '"tag" shows no mcell')
    return runs_of(out)


def one_set(t, case, fset, listing, opts):
    name = '%s %s' % (case, fset)
    vols = t.vols(case)
    opts = [*opts, '-s', fset]
    want = entries(listing)
    names = {}
    for line in t.good(vols, 'names', opts=opts).splitlines():
        tag, path = line.split(None, 1)
        names[path] = tag
    for p in want:
        if p != '/' and p not in names:
            fail(name, p, 'is missing')
    for p in names:
        if p not in want and p.count('\\') == 0 and \
                p not in ('/quota.user', '/quota.group'):
            fail(name, p, 'is not in the list')
    if case == 'v4-clone' and fset == 'clone':
        # Made in the original after the clone
        out = t.good(vols, 'stat', '/later0', opts=['-s', 'orig'])
        tag = re.search(r'Tag (\d+)', out)[1]
        if t.run(vols, 'stat', '#' + tag, opts=opts)[0] != 1:
            fail(name, 'has a file that was made later')
        out = t.good(vols, 'tag', tag, opts=opts)
        if 'mode=' in out:
            fail(name, '"tag" shows a file that was made later', out)
    out = t.good(vols, 'orphans', opts=opts)
    if not out.startswith('0 files'):
        fail(name, 'orphans', out)

    some = [p for p in want if p in names]
    if len(some) > 60:
        some = random.Random(1).sample(some, 60)
    for p in some:
        runs = one_file(t, name, vols, opts, names[p], want[p])
        for vd, first, last in runs[:2]:
            for b in (first, last):
                rc, out, err = t.run(vols, 'owner', str(b),
                                     opts=[*opts, '-v', str(vd)])
                if p not in out.decode(errors='replace').split() or \
                        b': allocated' not in out or rc is None:
                    # a clone can have the blocks of its original
                    if b', tag ' + names[p].encode() + b',' not in out:
                        fail(name, p, 'owner', vd, b, out, err)


def overview(t, case, opts):
    vols = t.vols(case)
    if 'verify: OK' not in t.good(vols, 'verify'):
        fail(case, 'verify')
    t.good(vols, 'domain', opts=opts)
    t.good(vols, 'fileset', opts=opts)
    out = t.good(vols, 'volumes', opts=opts)
    vd = 0
    for line in out.splitlines():
        m = re.match(r'Volume (\d+)', line)
        if m:
            vd = m[1]
        m = re.match(r'  (RBMT|BMT|storage bitmap|filesets|log) .*?, '
                     r'(\d+)-(\d+)', line)
        if not m:
            continue
        kind = {'RBMT': 'bmt', 'BMT': 'bmt', 'storage bitmap': 'sbm',
                'filesets': 'tagdir', 'log': 'log'}[m[1]]
        page = t.good(vols, 'block', m[2], 'as', kind,
                      opts=[*opts, '-v', vd])
        if len(page.splitlines()) < 2:
            fail(case, 'block', m[2], kind, page)
        out = t.good(vols, 'owner', m[3], opts=[*opts, '-v', vd])
        what = {'bmt': 'BMT', 'sbm': 'storage bitmap', 'log': 'the log',
                'tagdir': 'a tag directory'}[kind]
        if what not in out:
            fail(case, 'owner', m[3], out)
    if 'WRONG' in t.good(vols, 'block', '16', 'as', 'super', opts=opts):
        fail(case, 'superblock')


def refused(t, case):
    """What would write, or needs our own journal"""
    vols = t.vols(case)
    before = [hashlib.md5(open(v, 'rb').read()).digest() for v in vols]
    for cmd in (['log'], ['log', 'replay'], ['export', 'json'], ['frag'],
                ['poke', '100', '0', '00'],
                ['repair', 'tag', '2', 'mode', '0755']):
        for opts in ([], ['--rw']):
            rc, out, err = t.run(vols, *cmd, opts=opts)
            if rc != 2 or out:
                fail(case, *opts, *cmd, 'exit', rc, out, err)
    for opts in (['-s', 'nope'], ['-s', '#77'], ['-v', '9']):
        rc, out, err = t.run(vols, 'ls', opts=opts)
        if rc != 2 or out:
            fail(case, 'ls', *opts, 'exit', rc, out, err)
    if before != [hashlib.md5(open(v, 'rb').read()).digest() for v in vols]:
        fail(case, 'was written')


def records(data, kind):
    """Offset of each record of this kind with data, in any mcell in use"""
    for page in range(2 * PG, len(data), PG):
        for off in range(page + 16, page + 16 + 28 * 292, 292):
            tag, settag = struct.unpack_from('<I4xI', data, off + 8)
            o = off + 24
            while tag != 0 and settag != 0 and o + 4 <= off + 292:
                size, k = struct.unpack_from('<HB', data, o)
                if k == 0 or size < 4 or o + size > off + 292:
                    break
                if k == kind and size > 4:
                    yield o
                o += (size + 3) & ~3


def changed(vols, tmp, change):
    """A copy of a volume with one change"""
    with open(vols[0], 'rb') as f:
        data = bytearray(f.read())
    change(data)
    path = os.path.join(tmp, 'x.img')
    with open(path, 'wb') as f:
        f.write(data)
    return [path]


def lost(t, tmp, version):
    """Without the attributes of the volume, or the end of a link's target"""
    def attributes(data):
        for o in records(bytes(data), 3):
            data[o + 2] = 99

    def target(data):
        for o in records(bytes(data), 254):
            if data[o + 4:o + 14] == b'dir/target':
                struct.pack_into('<H', data, o, 4 + 4)

    case = version + '-basic'
    vols = t.vols(case)
    free = [l for l in t.good(vols, 'volumes').splitlines()
            if l.startswith('  free ')]
    owner = t.good(vols, 'owner', '32')
    vols = changed(vols, tmp, attributes)
    rc, out, err = t.run(vols, 'volumes')
    out = out.decode(errors='replace')
    if rc != 1 or 'MISSING' not in out or len(free) != 1 or \
            free[0] + ' (at most, ' not in out:
        fail(case, 'volumes without attributes', rc, out, err, free)
    rc, out, err = t.run(vols, 'owner', '32')
    if rc != 0 or out.decode(errors='replace') != owner:
        fail(case, 'owner without attributes', rc, out, err)
    # The device is larger than what the storage bitmap has
    with open(vols[0], 'r+b') as f:
        f.truncate(4 << 30)
    rc, out, err = t.run(vols, 'owner', str((4 << 30) // BLK - 1))
    if rc != 1 or out or 'has no block' not in err:
        fail(case, 'owner behind the storage bitmap', rc, out, err)

    case = version + '-special'
    vols = changed(t.vols(case), tmp, target)
    rc, out, err = t.run(vols, 'stat', '/short')
    if 'Target: dir/' + '\\x00' * 6 + '\n' not in \
            out.decode(errors='replace'):
        fail(case, 'a target that is cut off', rc, out, err)


def damaged(t, cases, seed, runs):
    tmp = tempfile.mkdtemp(prefix='advfsdb-tru64-')
    for n in range(seed, seed + runs):
        r = random.Random(n)
        case = r.choice(cases)
        vols = []
        used = []
        for i, v in enumerate(t.vols(case)):
            p = os.path.join(tmp, '%d.img' % i)
            shutil.copyfile(v, p)
            vols.append(p)
            with open(p, 'rb') as f:
                data = f.read()
            zero = bytes(PG)
            used.append([o for o in range(0, len(data), PG)
                         if data[o:o + PG] != zero])
        for _ in range(r.randint(1, 12)):
            i = r.randrange(len(vols))
            # Most of the pages have data of files, the metadata comes first
            off = r.choice(used[i][:40] if r.random() < .7 else used[i])
            with open(vols[i], 'r+b') as f:
                f.seek(off + r.randrange(PG // 4) * 4)
                f.write(r.choice([
                    b'\0\0\0\0', b'\xff\xff\xff\xff', b'\xfe\xff\xff\xff',
                    r.randbytes(4), r.randrange(300).to_bytes(4, 'little'),
                    r.randbytes(64)]))
        sets = [l.split('.')[-2] for l in glob.glob(
            os.path.join(t.images, case + '.*.list'))
            if 'norecovery' not in l]
        some = str(r.choice(used[0]) // BLK)
        for cmd in (['verify'], ['domain'], ['volumes'], ['fileset'],
                    ['ls', '-l'], ['names'], ['orphans'], ['names', '7'],
                    ['tag', str(r.randrange(40))], ['stat', '#7'],
                    ['cat', '#%d' % r.randrange(5, 30)], ['owner', some],
                    ['block', some],
                    *(['block', some, 'as', k] for k in (
                        'bmt', 'tagdir', 'dir', 'sbm', 'log', 'super', 'frag',
                        'index'))):
            opts = [] if cmd == ['verify'] else ['-s', r.choice(sets)]
            if r.random() < .3 and cmd != ['verify']:
                opts.append('-r')
            rc, out, err = t.run(vols, *cmd, opts=opts)
            if rc not in (0, 1, 2) or 'runtime error' in err or \
                    'Sanitizer' in err:
                fail('seed', n, case, *opts, *cmd, 'exit', rc, err[:3000])
    shutil.rmtree(tmp)


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    os.environ['ASAN_OPTIONS'] = 'exitcode=99'
    os.environ['UBSAN_OPTIONS'] = 'exitcode=98'
    t = Test(argv[1], argv[2])
    seed = int(argv[3]) if len(argv) > 3 else 1
    runs = int(argv[4]) if len(argv) > 4 else 50
    cases = set()
    for listing in sorted(glob.glob(os.path.join(argv[2], '*.list'))):
        case, fset, *raw = os.path.basename(listing).split('.')[:-1]
        cases.add(case)
        # With -r what is only in the log is there, too
        opts = [] if raw or 'dirtylog' not in case else ['-r']
        one_set(t, case, fset, listing, opts)
    for case in sorted(cases):
        overview(t, case, ['-r'] if 'dirtylog' in case else [])
    refused(t, 'v4-basic')
    with tempfile.TemporaryDirectory(prefix='advfsdb-tru64-') as tmp:
        lost(t, tmp, 'v3')
        lost(t, tmp, 'v4')
    if nfail == 0:
        damaged(t, sorted(cases), seed, runs)
    print('advfsdb: %d images, %d damaged, %d failures' %
          (len(cases), runs, nfail))
    return nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
