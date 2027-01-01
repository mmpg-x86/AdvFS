#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# A new fsck_advfs must not lose a file that an older one keeps.  Both repair
# copies of the same damaged volumes, and the files that are left are compared.
"""Usage: compare.py old-fsck new-fsck [-j jobs] [-k kind]
                  [-o file] [first [count]]

The kinds are dir, any, map, tags, first (the first mcells of files with more of
them, also on two volumes), strange (many mcells of such a file have the tags of
others, or lead to theirs), parts (several kinds of damage in such a file),
number (the first mcells of such a file have the same wrong tag number), word
(only one word is wrong) and all.

For each number from first on, and for each kind of damage, a volume is damaged
and repaired with -p and -y by both.  The exit status is 1 if the new one has
lost something, or says that nothing is wrong any more with a domain that cannot
be mounted.  The same if only the new one says so after it has changed a file
with the damage of map or first.  A repair with -p that the new
one refuses is no loss, as -y is still possible.  If the new one ends with 4
and frees nothing, what a file lacks is no loss either, as all blocks are still
there: these are counted as left.  With strange, word and number it also is a
loss if a page that a file had before is in no file any more, and the new one
does not say where it is, but the old one still has it in a file.  If that one ends with 4 and
frees nothing, it is counted as not named.  With damage of the tag directory it
also is a loss if the new one frees a file that was good before the damage and is
still complete, also when the old one does the same.  With -o there is a line for
each volume with a difference.

Both repair each volume twice with -y.  It is a loss if the new one then has
freed a block with a page of a file that the old one keeps, or if only the new
one frees something in its second run.  With parts it also is one if it says that
all is well, but a name leads to nothing that the old one has kept.  It also is
one if after a -y that ended with 0 or 1, and a second -y, -p does not end with 0
for the new one only.
"""

import argparse
import collections
import json
import lzma
import multiprocessing
import os
import random
import re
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
PAGE = 8192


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
    vols = {'new': [], 'long': [], 'clean': [], 'other': [], 'two': []}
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
            if len(paths) > 1:
                vols['two'].append(paths)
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


def cells(vols):
    """The files that the mcells know: tag, hash of the mcells, and the
    type, size and hash of the file.  All mcells that are not free: tag, place
    and hash.  And the tags that are in use."""
    r = subprocess.run([DAMAGE, 'cells', *vols], stdout=subprocess.PIPE)
    if r.returncode not in (0, 2):
        raise RuntimeError('damage cells: %d' % r.returncode)
    lines = [x.split(' ')[1:] for x in r.stdout.decode().split('\n') if x]
    return [(x[0], x[1], tuple(x[2:])) for x in lines
            if len(x) > 3], \
        {tuple(x) for x in lines if len(x) == 3}, \
        {x[0] for x in lines if len(x) == 1}


def file_pages(vols):
    """Which pages the files have, by number and contents"""
    r = subprocess.run([DAMAGE, 'pages', *vols], stdout=subprocess.PIPE)
    if r.returncode not in (0, 2):
        raise RuntimeError('damage pages: %d' % r.returncode)
    out = collections.defaultdict(set)
    for line in r.stdout.decode().split('\n')[:-1]:
        num, page = line.split(' ')
        out[num].add(page)
    return out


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
        if x == y or (x[0] != DIR and y is not None and y == first.get(tag)):
            continue                    # y is what it was before the damage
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


def pages(vols, tmp):
    """What is in the pages of all files, without those that are empty"""
    top = os.path.join(tmp, 'pages')
    subprocess.run([args.new, '-S', top, *vols], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    subprocess.run(['chmod', '-R', 'u+rwX', top], stderr=subprocess.DEVNULL)
    out = set()
    for where, _, files in os.walk(top):
        for name in files:
            path = os.path.join(where, name)
            if os.path.islink(path) or not os.path.isfile(path):
                continue
            with open(path, 'rb', buffering=0) as f:
                at = 0
                while True:
                    # A file can be large, and have nothing but holes
                    try:
                        at = os.lseek(f.fileno(), at, os.SEEK_DATA)
                    except OSError:
                        break
                    end = os.lseek(f.fileno(), at, os.SEEK_HOLE)
                    for i in range(at // PAGE * PAGE, end, PAGE):
                        out.add(os.pread(f.fileno(), PAGE, i).rstrip(b'\0'))
                    at = end
    shutil.rmtree(top, ignore_errors=True)
    return out - {b''}


def told(text, vols):
    """The pages of which fsck says where they are"""
    out = set()
    for m in re.finditer(r'are in blocks (\d+)-(\d+) of volume (\d+)', text):
        first, last, v = map(int, m.groups())
        if not 0 < v <= len(vols):
            continue
        with open(vols[v - 1], 'rb') as f:
            f.seek(first * PAGE)
            for _ in range(first, last + 1):
                page = f.read(PAGE)
                if not page:
                    break
                out.add(page.rstrip(b'\0'))
    return out


def less(before, vols, tmp):
    """How many of these pages only the old one has in a file"""
    there = before & pages(vols['old'], tmp) - pages(vols['new'], tmp)
    if there:
        r = subprocess.run([args.new, '-n', '-v', *vols['new']],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        there -= told(r.stdout.decode(errors='replace'), vols['new'])
    return len(there)


def fsck(prog, mode, vols):
    """The exit status, whether only the journal was replayed, and whether any
    blocks were freed"""
    try:
        r = subprocess.run([prog, mode, *vols], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=300)
    except subprocess.TimeoutExpired:
        return 'timeout', False, True
    return r.returncode, b'so nothing but the journal was' in r.stdout, \
        b'\nFreed ' in r.stdout


def freed(good, parts, rc, vols):
    """The good files that are gone.  After 0 and 1 a file has to be in use,
    after 4 it can wait for another repair.  And the mcells that are free now,
    although their files have a name and are not there."""
    if not good and not parts:
        return []
    found, places, _ = cells(vols)
    files, _ = listing(vols)
    there = set(files.values())
    if rc not in (0, 1):
        there |= {x for t, h, x in found}
    places = {m[1] for m in places}
    return [(t, x) for t, x in good.items() if x not in there] + \
        [m for m in parts if m[1] not in places and m[0] not in files]


def data(vols):
    out = []
    for v in vols:
        with open(v, 'rb') as f:
            out.append(f.read())
    return out


def contents(vols, what):
    """What is in the blocks that are allocated, or that files have.  None: this
    is not known, as a storage bitmap cannot be read."""
    r = subprocess.run([DAMAGE, 'blocks', *vols], stdout=subprocess.PIPE)
    if r.returncode == 3:
        return None
    if r.returncode not in (0, 2):
        raise RuntimeError('damage blocks: %d' % r.returncode)
    out = set()
    fds = [os.open(v, os.O_RDONLY) for v in vols]
    for line in r.stdout.decode().split('\n')[:-1]:
        kind, vd, blk = line.split(' ')
        if kind == 'X' and what == 'F':
            raise RuntimeError('file %s has a damaged map' % vd)
        if kind == what and int(vd) <= len(fds):
            out.add(os.pread(fds[int(vd) - 1], PAGE, int(blk) * PAGE))
    for fd in fds:
        os.close(fd)
    return out - {bytes(PAGE), b''}


file_blocks = {}


def compare(job):
    kind, seed = job
    rng = random.Random(seed)
    x = rng.random()
    base = rng.choice(volumes['long' if kind == 'map' or
                              kind in ('first', 'strange', 'parts', 'number')
                              and
                              x < .3 else
                              'two' if kind in ('first', 'strange', 'parts',
                                                'number')
                              else
                              'new' if x < .76 else 'clean' if x < .9 else
                              'other'])
    res = {'kind': kind, 'seed': seed,
           'volume': os.path.basename(base[0])}
    with tempfile.TemporaryDirectory(dir=args.tmp) as tmp:
        bad = [os.path.join(tmp, 'bad%d' % i) for i in range(len(base))]
        copy(base, bad)
        first, names = listing(base)
        r = subprocess.run([DAMAGE, kind, str(seed), *bad],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        res['damage'] = r.stdout.decode(errors='replace').strip()
        if r.returncode in (2, 3):      # nothing suitable in it
            res['skipped'] = r.returncode
            return res
        if r.returncode != 0:
            raise RuntimeError('damage: %d' % r.returncode)
        before = data(bad)
        good, parts, named, whole = {}, set(), set(), set()
        if kind == 'tags':
            (was, mwas, _), (here, mhere, tags) = cells(base), cells(bad)
            here = set(here)
            good = {t: x for t, h, x in was
                    if (t, h, x) in here and first.get(t) == x and
                    t in names.values()}
            whole = {t for t, h, x in was if (t, h, x) in here}
            # Mcells of files that still have a name, but no tag any more
            named = set(listing(bad)[1].values())
            parts = {m for m in mwas & mhere
                     if m[0] not in tags and m[0] in named}
        if ' its-blocks' in res['damage']:
            # Without a name, and with blocks that others have as well, a file
            # looks like one that was deleted
            good = {t: x for t, x in good.items() if t in named}
        if kind in ('strange', 'word', 'number'):
            had = pages(base, tmp)
        if base[0] not in file_blocks:
            file_blocks[base[0]] = contents(base, 'F')
        for mode in '-p', '-y':
            got, wrong, kept, repaired = {}, {}, {}, {}
            again, blocks, stuck = {}, {}, {}
            for who, prog in ('old', args.old), ('new', args.new):
                vols = [os.path.join(tmp, '%s%d' % (who, i))
                        for i in range(len(base))]
                copy(bad, vols)
                rc, journal, gave = fsck(prog, mode, vols)
                repaired[who] = vols
                got[who] = rc, listing(vols), data(vols) != before, \
                    freed(good, parts, rc, vols)
                # It says that all is well, but a file is not what it was
                wrong[who] = kind in ('map', 'first') and rc in (0, 1) and \
                    any(got[who][1][0].get(k) != v for k, v in first.items()
                        if v[0] != DIR)
                kept[who] = file_pages(vols) if kind == 'map' else {}
                if mode == '-y':
                    was = data(vols)
                    more = fsck(prog, mode, vols)[2]
                    again[who] = data(vols) != was, more
                    blocks[who] = contents(vols, 'A')
                    # As at the next boot.  Nothing is left to do.
                    stuck[who] = rc in (0, 1) and \
                        fsck(prog, '-p', vols)[0] != 0
            # Of the new one: a domain without errors that cannot be mounted
            mount = rc in (0, 1) and subprocess.run(
                [DAMAGE, 'supers', *vols]).returncode != 0
            (rc1, (f1, n1), w1, freed1), (rc2, (f2, n2), w2, freed2) = \
                got['old'], got['new']
            # With 4 or 8 and nothing written the files are as they were, and that
            # is from the new one, too.  8 is for a destroyed superblock.
            refuses = rc2 in (4, 8) and (journal or not w2)
            lost = [] if refuses else missing(f1, f2, first, n1, n2)
            if kind == 'tags':
                # Not what is left of a damaged file, or a second file made from
                # a copy of an mcell
                lost = [x for x in lost if x[1][0] == DIR and
                        x[0] in whole or x[1][0] != DIR and
                        x[1] in first.values() and x[1] not in f2.values()]
            elif kind in ('first', 'parts'):
                # Not a file with the first pages of one that is whole in the
                # new one
                lost = [x for x in lost if x[1][0] == DIR or
                        x[1] in first.values() and x[1] not in f2.values()]
            elif kind == 'map':
                # If neither one has all of a file, its own pages count.  One that
                # two files want can only be in one of them.
                was = file_pages(base)
                n = {w: {t: len(k[t] & was[t]) for t in was}
                     for w, k in kept.items()}
                if sum(n['new'].values()) >= sum(n['old'].values()):
                    lost = [x for x in lost if x[1] == first[x[0]]]
            left = []
            # It says that there are errors, and all blocks are still there
            stays = rc2 == 4 and not gave
            if stays:
                left, lost = lost, []
            gone = kind in ('strange', 'word', 'number') and not refuses and \
                less(had, repaired, tmp)
            if kind in ('strange', 'word', 'number') and not gone:
                # Its pages are in another file, or the new one names them
                lost = [x for x in lost if x[1][0] == DIR]
            unknown = None in blocks.values()
            away = len(file_blocks[base[0]] & blocks['old'] - blocks['new']) \
                if blocks and not unknown else 0
            nameless = [k for k, t in names.items() if kind == 'parts' and
                        rc2 in (0, 1) and n1.get(k) == t and n2.get(k) != t]
            res[mode] = {
                'gave away': away,
                'blocks not known': unknown,
                'nameless': nameless,
                'again': bool(again) and again['new'][1] and
                not again['old'][1],
                'repaired later': bool(again) and again['new'][0],
                'stuck': bool(stuck) and stuck['new'] and not stuck['old'],
                'stuck before': bool(stuck) and stuck['old'],
                'less': gone and not stays,
                'not named': gone and stays,
                'freed': [] if refuses else freed2,
                'old freed': freed1,
                'old': rc1, 'new': rc2,
                'refuses': refuses and w1,
                'lost': lost,
                'left': left,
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
    p.add_argument('-k', dest='kind',
                   choices=('dir', 'any', 'map', 'tags', 'first', 'strange',
                            'parts', 'number', 'word', 'all'),
                   default='all')
    p.add_argument('-o', dest='log')
    p.add_argument('first', nargs='?', type=int, default=1)
    p.add_argument('count', nargs='?', type=int, default=200)
    args = p.parse_args()
    args.old, args.new = map(os.path.abspath, (args.old, args.new))
    kinds = ('dir', 'any', 'map', 'tags', 'first', 'strange', 'parts',
             'number', 'word') if args.kind == 'all' else (args.kind,)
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
                    for what in ('lost', 'left', 'less', 'not named',
                                 'freed', 'old freed', 'more', 'names',
                                 'writes', 'refuses',
                                 'unmountable', 'changed before', 'changed',
                                 'gave away', 'blocks not known',
                                 'nameless', 'again', 'repaired later',
                                 'stuck', 'stuck before'):
                        cnt[k, '%s: %s' % (m, what)] += bool(x[what])
                    cnt[k, m + ': crashed'] += crash
                    differ |= bool(x['lost'] or x['less'] or x['freed'] or
                                   x['not named'] or x['more'] or
                                   x['names'] or x['writes'] or
                                   x['refuses'] or crash or
                                   x['unmountable'] or x['changed'] or
                                   x['gave away'] or x['nameless'] or
                                   x['again'] or x['stuck'] or
                                   x['old'] != x['new'])
                    worse = x['changed'] and not x['changed before']
                    if x['lost'] or x['less'] or x['freed'] or crash or \
                            x['unmountable'] or worse or x['gave away'] or \
                            x['nameless'] or x['again'] or x['stuck']:
                        failed = True
                        print('LOST' if x['lost'] else 'LESS' if x['less']
                              else 'FREED' if x['freed']
                              else 'CRASH' if crash else 'NO MOUNT'
                              if x['unmountable'] else 'CHANGED' if worse
                              else 'GAVE AWAY' if x['gave away']
                              else 'NO NAME' if x['nameless']
                              else 'AGAIN' if x['again'] else 'STUCK',
                              k, r['seed'], r['volume'], m,
                              'exit status', x['old'], x['new'],
                              r['damage'], x['lost'][:3],
                              x['freed'][:3], x['gave away'],
                              x['nameless'][:3], flush=True)
                if differ and log:
                    log.write(json.dumps(r) + '\n')
    for (k, what), n in sorted(cnt.items()):
        print('%s: %-18s %d' % (k, what, n))
    print('FAIL' if failed else 'PASS')
    return failed


if __name__ == '__main__':
    sys.exit(main())
