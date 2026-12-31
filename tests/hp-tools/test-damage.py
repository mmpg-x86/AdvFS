#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Change one byte in the metadata of the volumes of tests/tru64-image, and
# compare what "fsck_advfs -n" says with HP's fixfdmn.  Damage that only
# fixfdmn finds is a check that we lack.
"""Usage: test-damage.py fsck_advfs image-directory [seed [runs [jobs]]]"""

import concurrent.futures
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
PG = 8192
CASES = ('v3-basic', 'v4-basic', 'v4-sets', 'v3-clone', 'v4-clone',
         'v4-extents', 'v3-extents', 'v4-frags', 'v4-dirs', 'v3-dirs',
         'v4-tags')
# Version 0 of a group of frags is left from version 2 of the domain, and then
# it is right.  fixfdmn does not know such volumes.
KNOWN = "'s version from 0 to 1"


def kind(d, at):
    """What a page is, as far as damage in it can matter"""
    h = struct.unpack_from('<4I', d, at)
    if h[3] >> 27 in (3, 4) and h[2] <= 28 and h[3] & 0x7ffffff < 1000 and \
            h[0] >> 5 in (0, h[3] & 0x7ffffff):
        return 'mcells'
    if h[0] < 20 and h[1] < 20 and h[2] and h[2] & 0xffff <= 1022:
        n = sum(struct.unpack_from('<H', d, at + 16 + i * 8)[0] >> 15
                for i in range(1022))
        if n and n == h[2] >> 16:
            return 'tags'
    if h[1] >> 16 == 1 and d[at + 8:at + 10] == b'.\0':
        return 'directory'
    if h[1] == 3:
        return None             # the log, which fixfdmn does not look at
    n = PG - d.count(0, at, at + PG)
    return 'other' if 0 < n < 2000 else None


def places(d):
    res = {}
    for at in range(2 * PG, len(d) - PG + 1, PG):
        k = kind(d, at)
        if k:
            res.setdefault(k, []).append(at)
    return res


def damage(rnd, d, pages):
    k = rnd.choice(sorted(pages))
    at = rnd.choice(pages[k])
    if k == 'mcells' and rnd.random() < 0.85:
        while True:
            off = at + 16 + rnd.randrange(28) * 292 + (
                rnd.randrange(24) if rnd.random() < 0.4 else
                rnd.randrange(24, 292))
            if d[off] or rnd.random() < 0.1:
                break
    elif k in ('mcells', 'tags'):
        off = at + rnd.randrange(16 if k == 'mcells' else 500)
    else:
        off = rnd.choice([i for i in range(at, at + PG) if d[i]])
    old = d[off]
    new = rnd.choice([v for v in (old ^ 1 << rnd.randrange(8), 0, 255,
                                  (old + 1) & 255, (old - 1) & 255,
                                  rnd.randrange(256)) if v != old])
    return k, off, new


def judge(args):
    """Both verdicts about one volume"""
    fsck, image, tmp, i, (k, off, new) = args
    path = os.path.join(tmp, 'd%d.img' % i)
    with open(image, 'rb') as f:
        d = bytearray(f.read())
    what = '%s, %s: page at block %d, byte %d, %d -> %d' % (
        os.path.basename(image), k, off // PG * 16, off % PG, d[off], new)
    d[off] = new
    with open(path, 'wb') as f:
        f.write(d)
    try:
        r = []
        for cmd in ([fsck, '-n', path], [os.path.join(HERE, 'judge.sh'),
                                         path]):
            r.append(subprocess.run(
                cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                timeout=400, env=dict(os.environ, JUDGE_RUN=path[:-4],
                                       JUDGE_SECONDS='30')))
        out = [x.stdout.decode(errors='replace') for x in r]
    finally:
        os.unlink(path)
        shutil.rmtree(path[:-4], ignore_errors=True)
    return what, r[0].returncode, out[0], r[1].returncode, out[1]


def main(argv):
    if len(argv) < 3:
        sys.exit(__doc__)
    fsck = os.path.abspath(argv[1])
    seed = int(argv[3]) if len(argv) > 3 else 1
    runs = int(argv[4]) if len(argv) > 4 else 200
    jobs = int(argv[5]) if len(argv) > 5 else os.cpu_count()
    rnd = random.Random(seed)
    volumes = []
    for case in CASES:
        path = os.path.join(argv[2], case + '.img')
        with open(path, 'rb') as f:
            d = f.read()
        volumes.append((path, d, places(d)))
    count = dict.fromkeys(('both', 'none', 'ours', 'hp', 'known', 'stuck'), 0)
    nfail = 0
    run = os.path.join(HERE, 'build', 'run')
    os.makedirs(run, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=run) as tmp, \
            concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        work = []
        for i in range(runs):
            path, d, pages = rnd.choice(volumes)
            work.append((fsck, path, tmp, i, damage(rnd, d, pages)))
        for what, rc, ours, hprc, hp in pool.map(judge, work):
            found = rc != 0 or '[LEAK]' in ours
            if rc not in (0, 4, 8):
                nfail += 1
                print('FAIL: %s: exit status %s\n%s' % (what, rc, ours))
            elif hprc == 0:
                count['ours' if found else 'none'] += 1
            elif found:
                count['both'] += 1
            elif hprc == 2:     # it crashes, or does not come to its end
                count['stuck'] += 1
            elif KNOWN in hp:
                count['known'] += 1
            else:
                count['hp'] += 1
                nfail += 1
                print('FAIL: %s: only fixfdmn finds it\n%s' % (what, hp))
    print('%d volumes: both %d, none %d, only fsck_advfs %d, only fixfdmn %d.  '
          'In %d more it finds what is no damage, and %d stopped it.' %
          (runs, *(count[k] for k in ('both', 'none', 'ours', 'hp', 'known',
                                      'stuck'))))
    print('FAILED: %d' % nfail if nfail else 'PASS')
    return nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
