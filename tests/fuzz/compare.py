#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# A new fsck_advfs must not lose a file that an older one keeps.  Both repair
# copies of the same damaged volumes, and the files that are left are compared.
"""Usage: compare.py old-fsck new-fsck [-j jobs] [-k dir|any|map|all] [-o file]
                  [first [count]]

For each number from first on, and for each kind of damage, a volume is
damaged and repaired with -p and -y by both.  The exit status is 1 if the new one
has lost something, or says that nothing is wrong any more with a domain that
cannot be mounted.  The same if only the new one says so after it has changed a
file whose extent map had some mcells of another one.  A repair with -p that the
new one refuses is no loss, as -y is still possible.  With -o there is a line
for each volume with a difference.
"""

import argparse
import collections
import json
import lzma
import multiprocessing
import os
import random
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
OLD_VOLUMES = os.path.join(HERE, '..', 'old-volumes')
EMPTY = os.path.join(HERE, 'fuzz_empty.img')
DAMAGE = os.path.join(HERE, 'damage')
MODULES = '1bbad26', '1d1c797', '41b2490'
NEW_VOLUMES = 60
LONG_VOLUMES = 40
DIR = '40000'
ROOT = '2'


def copy(src, dst):
    for a, b in zip(src, dst):
        subprocess.run(['cp', '--sparse=always', a, b], check=True)


def keep_programs(top):
    """Copies, as these files can be built again during a long run"""
    global DAMAGE
    names = {}
    for who, prog in ('old', args.old), ('new', args.new), ('damage', DAMAGE):
        names[who] = os.path.join(top, who + '.prog')
        shutil.copy(prog, names[who])
    args.old, args.new, DAMAGE = names['old'], names['new'], names['damage']


def make_volumes(top):
    """New small ones, and those of tests/old-volumes with many files"""
    vols = {'new': [], 'long': [], 'clean': [], 'other': []}
    for kind, how, i in [('new', 'build', i) for i in range(NEW_VOLUMES)] + \
            [('long', 'long', i) for i in range(LONG_VOLUMES)]:
        path = os.path.join(top, '%s%d.img' % (kind, i))
        copy([EMPTY], [path])
        subprocess.run([DAMAGE, how, str(i + 1), path], check=True)
        # That did not set the trailers of directories and the link counts
        have = listing([path])
        if fsck(args.old, '-p', [path])[0] not in (0, 1) or \
                fsck(args.new, '-n', [path])[0] != 0 or listing([path]) != have:
            sys.exit('compare: %s volume %d has errors' % (kind, i + 1))
        vols[kind].append([path])
    for m in MODULES:
        for kind, parts in (('clean', ('clean',)), ('other', ('dirty',)),
                            ('other', ('two.1', 'two.2'))):
            paths = []
            for p in parts:
                name = '%s.%s.img' % (m, p)
                paths.append(os.path.join(top, name))
                with lzma.open(os.path.join(OLD_VOLUMES, name + '.xz')) as f, \
                        open(paths[-1] + '.full', 'wb') as g:
                    shutil.copyfileobj(f, g)
                copy([paths[-1] + '.full'], [paths[-1]])
                os.unlink(paths[-1] + '.full')
            vols[kind].append(paths)
    return vols


def listing(vols):
    """Files by tag: type, size and hash.  Names: directory and name."""
    r = subprocess.run([DAMAGE, 'list', *vols], stdout=subprocess.PIPE)
    if r.returncode not in (0, 2):      # 2: it cannot be opened
        raise RuntimeError('damage list: %d' % r.returncode)
    files, names = {}, {}
    for line in r.stdout.decode(errors='surrogateescape').split('\n'):
        w = line.split(' ', 3)
        if w[0] == 'F':
            files[w[1]] = tuple(line.split(' ')[2:])
        elif w[0] == 'N':
            names[w[1], w[3]] = w[2]
    # fsck makes this directory, maybe with the tag of one that is gone
    files.pop(names.pop((ROOT, 'lost+found'), None), None)
    names = {k: v for k, v in names.items() if not k[1].startswith('#')}
    return files, names


def entries(names):
    """What each directory has"""
    out = collections.defaultdict(set)
    for (num, name), tag in names.items():
        out[num].add((name, tag))
    return out


def missing(have, other, first, names, onames):
    """The files of have that other lacks.  A file can have another tag there,
    and so can a directory, with the same names.  Of directories only those count
    that were some before the damage."""
    dirs, odirs = entries(names), entries(onames)
    left = collections.Counter(v for k, v in other.items() if have.get(k) != v)
    out = []
    for tag, x in have.items():
        y = other.get(tag)
        if x == y:
            continue
        if x[0] == DIR:
            if first.get(tag, x)[0] == DIR and (y is None or y[0] != DIR) and \
                    tag in first and not (dirs[tag] and any(
                        dirs[tag] <= d for n, d in odirs.items()
                        if n not in have)):
                out.append((tag, x, y))
        elif left[x] > 0:
            left[x] -= 1
        else:
            out.append((tag, x, y))
    return out


def fsck(prog, mode, vols):
    """The exit status, and whether only the journal was replayed"""
    try:
        r = subprocess.run([prog, mode, *vols], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=300)
    except subprocess.TimeoutExpired:
        return 'timeout', False
    return r.returncode, b'so nothing but the journal was' in r.stdout


def data(vols):
    out = []
    for v in vols:
        with open(v, 'rb') as f:
            out.append(f.read())
    return out


def compare(job):
    kind, seed = job
    rng = random.Random(seed)
    x = rng.random()
    base = rng.choice(volumes['long' if kind == 'map' else
                              'new' if x < .76 else 'clean' if x < .9 else
                              'other'])
    res = {'kind': kind, 'seed': seed,
           'volume': os.path.basename(base[0])}
    with tempfile.TemporaryDirectory(dir=args.tmp) as tmp:
        bad = [os.path.join(tmp, 'bad%d' % i) for i in range(len(base))]
        copy(base, bad)
        first, _ = listing(base)
        r = subprocess.run([DAMAGE, kind, str(seed), *bad],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        res['damage'] = r.stdout.decode(errors='replace').strip()
        if r.returncode in (2, 3):      # nothing suitable in it
            res['skipped'] = r.returncode
            return res
        if r.returncode != 0:
            raise RuntimeError('damage: %d' % r.returncode)
        before = data(bad)
        for mode in '-p', '-y':
            got, wrong = {}, {}
            for who, prog in ('old', args.old), ('new', args.new):
                vols = [os.path.join(tmp, '%s%d' % (who, i))
                        for i in range(len(base))]
                copy(bad, vols)
                rc, journal = fsck(prog, mode, vols)
                got[who] = rc, listing(vols), data(vols) != before
                # It says that all is well, but a file is not what it was
                wrong[who] = kind == 'map' and rc in (0, 1) and \
                    any(got[who][1][0].get(k) != v for k, v in first.items()
                        if v[0] != DIR)
            # Of the new one: a domain without errors that cannot be mounted
            mount = rc in (0, 1) and subprocess.run(
                [DAMAGE, 'supers', *vols]).returncode != 0
            (rc1, (f1, n1), w1), (rc2, (f2, n2), w2) = got['old'], got['new']
            # With 4 or 8 and nothing written the files are as they were, and that
            # is from the new one, too.  8 is for a destroyed superblock.
            refuses = rc2 in (4, 8) and (journal or not w2)
            res[mode] = {
                'old': rc1, 'new': rc2,
                'refuses': refuses and w1,
                'lost': [] if refuses else
                        missing(f1, f2, first, n1, n2),
                'more': missing(f2, f1, first, n2, n1),
                'names': len(set(n1) - set(n2)),
                'writes': w2 and not w1,
                'unmountable': mount,
                'changed before': wrong['old'],
                'changed': wrong['new']}
    return res


def main():
    global args, volumes
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.
                                RawDescriptionHelpFormatter)
    p.add_argument('old')
    p.add_argument('new')
    p.add_argument('-j', dest='jobs', type=int, default=4)
    p.add_argument('-k', dest='kind', choices=('dir', 'any', 'map', 'all'),
                   default='all')
    p.add_argument('-o', dest='log')
    p.add_argument('first', nargs='?', type=int, default=1)
    p.add_argument('count', nargs='?', type=int, default=200)
    args = p.parse_args()
    args.old, args.new = map(os.path.abspath, (args.old, args.new))
    kinds = ('dir', 'any', 'map') if args.kind == 'all' else (args.kind,)
    jobs = [(k, s) for s in range(args.first, args.first + args.count)
            for k in kinds]
    cnt = collections.Counter()
    failed = False
    log = open(args.log, 'w') if args.log else None
    shm = '/dev/shm' if os.access('/dev/shm', os.W_OK) else None
    with tempfile.TemporaryDirectory(prefix='advfs-compare-', dir=shm) as top:
        args.tmp = top
        keep_programs(top)
        volumes = make_volumes(top)
        with multiprocessing.get_context('fork').Pool(args.jobs) as pool:
            for r in pool.imap_unordered(compare, jobs, 4):
                k = r['kind']
                if 'skipped' in r:
                    cnt[k, 'not damaged'] += 1
                    continue
                cnt[k, 'volumes'] += 1
                differ = False
                for m in '-p', '-y':
                    x = r[m]
                    crash = x['new'] not in (0, 1, 4, 8)
                    for what in ('lost', 'more', 'names', 'writes', 'refuses',
                                 'unmountable', 'changed before', 'changed'):
                        cnt[k, '%s: %s' % (m, what)] += bool(x[what])
                    cnt[k, m + ': crashed'] += crash
                    differ |= bool(x['lost'] or x['more'] or x['names'] or
                                   x['writes'] or x['refuses'] or crash or
                                   x['unmountable'] or x['changed'] or
                                   x['old'] != x['new'])
                    worse = x['changed'] and not x['changed before']
                    if x['lost'] or crash or x['unmountable'] or worse:
                        failed = True
                        print('LOST' if x['lost'] else 'CRASH' if crash else
                              'NO MOUNT' if x['unmountable'] else 'CHANGED',
                              k, r['seed'], r['volume'], m,
                              'exit status', x['old'], x['new'],
                              r['damage'], x['lost'][:3], flush=True)
                if differ and log:
                    log.write(json.dumps(r) + '\n')
    for (k, what), n in sorted(cnt.items()):
        print('%s: %-18s %d' % (k, what, n))
    print('FAIL' if failed else 'PASS')
    return failed


if __name__ == '__main__':
    sys.exit(main())
