#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Copy the metadata of the images of mktru64.py with "advfsdb metadump".  The
# copies need the same tree, and nothing of what is in the files.  Then damage
# the images at random: there still must be nothing of the files.
"""Usage: test-metadump.py advfsdb fsck_advfs image-directory [seed [runs]]"""

import glob
import os
import random
import shutil
import stat
import subprocess
import sys
import tempfile

BLK = 512
PG = 8192
CHUNK = 16
nfail = 0


def fail(*what):
    global nfail
    nfail += 1
    if nfail <= 30:
        print('FAIL:', *what)


def run(*args):
    """Exit status, or None if it did not end, and the output"""
    try:
        r = subprocess.run(args, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=300)
    except subprocess.TimeoutExpired:
        return None, 'timeout'
    return r.returncode, r.stdout.decode(errors='replace')


def read(path):
    with open(path, 'rb') as f:
        return f.read()


def used(data, size):
    """The parts of this size that are not all zeros, with their place"""
    zero = bytes(size)
    return [(i, data[i:i + size]) for i in range(0, len(data), size)
            if data[i:i + size] != zero[:len(data) - i]]


def written(path):
    """The content of a file without its holes, which can be of any size"""
    res = b''
    with open(path, 'rb') as f:
        end = os.fstat(f.fileno()).st_size
        at = 0
        while at < end:
            try:
                at = os.lseek(f.fileno(), at, os.SEEK_DATA)
            except OSError:             # only a hole is left
                break
            to = os.lseek(f.fileno(), at, os.SEEK_HOLE)
            res += os.pread(f.fileno(), to - at, at)
            at = to
    return res


def telling(b):
    """Whether these bytes can only be from a file"""
    return len(set(b)) > 4


class Test:
    def __init__(self, db, fsck, images):
        self.db = os.path.abspath(db)
        self.fsck = os.path.abspath(fsck)
        self.images = images
        self.tmp = tempfile.mkdtemp(prefix='advfs-metadump-')
        self.n = 0

    def clean(self):
        subprocess.run(['chmod', '-R', 'u+rwx', self.tmp], check=True)
        shutil.rmtree(self.tmp)

    def path(self, name):
        self.n += 1
        return os.path.join(self.tmp, '%d.%s' % (self.n, name))

    def vols(self, case):
        one = os.path.join(self.images, case + '.img')
        return [one] if os.path.exists(one) else sorted(
            glob.glob(os.path.join(self.images, case + '.[12].img')))

    def dump(self, vols, *opts):
        out = [self.path('meta') for _ in vols]
        more = [a for v in vols[1:] for a in ('-V', v)]
        rc, log = run(self.db, *more, vols[0], 'metadump', *opts, *out)
        return rc, log, out

    def salvage(self, vols):
        out = self.path('out')
        return (*run(self.fsck, '-S', out, *vols), out)


def tree(top, names):
    """What is there, without the names but for their lengths"""
    res = []
    for path, dirs, files in os.walk(top):
        for p in [path] + [os.path.join(path, f) for f in files] + [
                os.path.join(path, d) for d in dirs
                if os.path.islink(os.path.join(path, d))]:
            st = os.lstat(p)
            rel = os.fsencode(p[len(top):])
            what = [stat.S_IFMT(st.st_mode)]
            if stat.S_ISLNK(st.st_mode):
                t = os.readlink(os.fsencode(p))
                what.append(t if names else len(t))
            else:
                what += [st.st_mode, st.st_nlink]
            if stat.S_ISREG(st.st_mode):
                what.append(st.st_size)
            if rel.count(b'/') > 0:         # not the directory itself
                what.append(st.st_mtime_ns)
            res.append([rel if names else [len(x) for x in rel.split(b'/')]] +
                       what)
    return sorted(res)


class Secrets:
    """What must not be in a copy"""

    def __init__(self, top):
        self.chunks = set()
        self.names = set()              # with a NUL on both sides
        self.other = set()
        for path, dirs, files in os.walk(os.fsencode(top)):
            self.names.update(n for n in dirs + files if len(n) > 4 and
                              n not in (b'quota.user', b'quota.group'))
            for f in files:
                p = os.path.join(path, f)
                if not stat.S_ISREG(os.lstat(p).st_mode):
                    continue
                data = written(p)
                for i in range(0, len(data) - CHUNK + 1, CHUNK):
                    c = data[i:i + CHUNK]
                    if telling(c):
                        self.chunks.add(c)

    def check(self, name, copies, names):
        for path in copies:
            blocks = used(read(path), BLK)
            for i, b in blocks:
                for k in range(0, BLK, CHUNK):
                    if b[k:k + CHUNK] in self.chunks:
                        fail(name, 'the content of a file is in block',
                             i // BLK)
                        return
            if names:
                continue
            some = b''.join(b for _, b in blocks)
            for n in self.names.intersection(some.split(b'\0')) or \
                    {n for n in self.other if n in some}:
                fail(name, 'the name', n, 'is in it')


def attributes(images, case):
    """Names and values of the extended attributes"""
    res = set()
    for path in glob.glob(os.path.join(images, case + '.*.xattr')):
        with open(path, encoding='utf-8', errors='surrogateescape') as f:
            for line in f:
                name, _, value = line.rstrip('\n').rpartition('=')
                res.add(os.fsencode(name.rpartition(': ')[2]))
                res.add(bytes.fromhex(value[2:])[:64])
    return {x for x in res if len(x) > 5 and telling(x)}


def logs(vols):
    """The pages of the logs that were written, with their place"""
    return [[(i, p) for i, p in used(read(v), PG)
             if p[4:8] == p[-12:-8] == b'\3\0\0\0' and any(p[:4])]
            for v in vols]


def good(t, case):
    vols = t.vols(case)
    before = [read(v) for v in vols]
    dirty = case.endswith('dirtylog')
    log_pages = logs(vols)
    if dirty and not any(log_pages):
        fail(case, 'there is nothing in the log')
    if t.dump(vols, '-l')[0] != 1:
        fail(case, 'the log was copied, but not the names')
    rc, _, out = t.salvage(vols)
    secrets = Secrets(out)
    # Without the log its changes are missing
    older = out
    if dirty:
        data = bytearray(before[0])
        for i, _ in log_pages[0]:
            data[i:i + PG] = bytes(PG)
        path = t.path('img')
        with open(path, 'wb') as f:
            f.write(data)
        rc_older, _, older = t.salvage([path])
        os.unlink(path)
        if tree(older, True) == tree(out, True):
            fail(case, 'the log is not used')
    for opts in ((), ('-n',), ('-n', '-l')):
        name = ' '.join((case, *opts))
        st, log, copies = t.dump(vols, *opts)
        if st != dirty:
            fail(name, 'exit status', st, log)
            continue
        if any(os.path.getsize(a) != os.path.getsize(b)
               for a, b in zip(vols, copies)):
            fail(name, 'the copy has another size')
        secrets.other |= attributes(t.images, case)
        secrets.check(name, copies, opts)
        if logs(copies) != (log_pages if '-l' in opts else [[]] * len(vols)):
            fail(name, 'the log is not what it should be')
        if '-l' in opts and 'WARNING: the log' not in log:
            fail(name, 'no warning', log)
        # What is right must not look damaged.  The log is empty in a copy.
        if not dirty or '-l' in opts:
            a, b = (run(t.fsck, '-n', *v) for v in (vols, copies))
            if a[0] != b[0]:
                fail(name, 'fsck_advfs -n:', b[0], 'and not', a[0], b[1])
            if ('without the indexes' in b[1]) != (
                    case.startswith('v4-dirs') and not opts):
                fail(name, 'fsck_advfs -n: the indexes:', b[1])
        rc2, log, out2 = t.salvage(copies)
        # Some attributes have names that Linux cannot have, until they are
        # scrambled
        want = rc_older if dirty and '-l' not in opts else rc
        if rc2 != want and (opts or not case.endswith('proplists')):
            fail(name, 'exit status', rc2, 'of the copy, not', want,
                 log)
        # The file sets have their names, too
        if tree(out if '-l' in opts else older, opts) != tree(out2, opts):
            fail(name, 'the copy has another tree')
    if [read(v) for v in vols] != before:
        fail(case, 'was changed')
    print('%s: %d names, %d pieces of files' % (
        case, len(secrets.names), len(secrets.chunks)))
    return secrets


def damaged(t, cases, seed, runs):
    """Bytes, blocks and pages of the metadata, changed or exchanged"""
    r = random.Random(seed)
    count = {}
    all_meta = {}
    for run_no in range(runs):
        case = r.choice(sorted(cases))
        src = t.vols(case)
        if case not in all_meta:
            copies = t.dump(src, '-n')[2]
            all_meta[case] = [[i for i, _ in used(d, PG)]
                              for d in map(read, copies)]
        vols = []
        for v, meta in zip(src, all_meta[case]):
            d = bytearray(read(v))
            # The log and most of the other pages have little in them
            log = [m for m in meta if d[m + 4:m + 8] == b'\3\0\0\0' and
                   d[m + PG - 12:m + PG - 8] == b'\3\0\0\0']
            meta = [m for m in meta if m not in set(log)]
            for _ in range(r.choice((1, 3, 30))):
                at = r.choice(meta)
                kind = r.randrange(5)
                if kind == 0:
                    d[at + r.randrange(PG)] = r.randrange(256)
                elif kind == 1:         # a word of a map, or a number
                    o = at + r.randrange(PG // 4) * 4
                    d[o:o + 4] = r.randrange(len(d) // BLK).to_bytes(
                        4, 'little')
                elif kind == 2:
                    o = at + r.randrange(16) * BLK
                    d[o:o + BLK] = r.randbytes(BLK)
                elif kind == 3:
                    o = r.choice(meta)
                    d[at:at + PG] = d[o:o + PG]
                else:                   # what is in a file
                    o = r.randrange(len(d) // PG) * PG
                    d[at:at + PG] = d[o:o + PG]
            p = t.path('img')
            with open(p, 'wb') as f:
                f.write(d)
            vols.append(p)
        for opts in ((), ('-n',)):
            name = '%s, seed %d, run %d %s' % (case, seed, run_no,
                                               ' '.join(opts))
            st, log, copies = t.dump(vols, *opts)
            count[st] = count.get(st, 0) + 1
            if st not in (0, 1, 2) or 'Sanitizer' in log or \
                    'runtime error' in log:
                fail(name, 'exit status', st, log[-2000:])
            elif all(os.path.exists(c) for c in copies):
                cases[case].check(name, copies, opts)
            for c in copies:
                if os.path.exists(c):
                    os.unlink(c)
        for p in vols:
            os.unlink(p)
    print('%d damaged copies:' % sum(count.values()), ', '.join(
        '%d with exit status %s' % (count[k], k) for k in sorted(
            count, key=str)))


def main(argv):
    if len(argv) < 4 or len(argv) > 6:
        print(__doc__, file=sys.stderr)
        return 2
    seed = int(argv[4]) if len(argv) > 4 else 1
    runs = int(argv[5]) if len(argv) > 5 else 100
    t = Test(argv[1], argv[2], argv[3])
    try:
        cases = {os.path.basename(p)[:-len('.img')].split('.')[0]
                 for p in glob.glob(os.path.join(argv[3], '*.img'))}
        if len(cases) != 32:
            fail('there are', len(cases), 'images and not 32')
        damaged(t, {c: good(t, c) for c in sorted(cases)}, seed, runs)
    finally:
        t.clean()
    print('FAIL: %d' % nfail if nfail else 'PASS')
    return nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
