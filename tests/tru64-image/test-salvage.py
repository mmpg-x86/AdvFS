#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Compare what "fsck_advfs -S" copies out of the images of mktru64.py with
# their listings, then damage the images at random and run it again.
"""Usage: test-salvage.py fsck_advfs image-directory [seed [runs]]"""

import glob
import hashlib
import os
import random
import shutil
import stat
import struct
import subprocess
import sys
import tempfile

PG = 8192
FROM_LOG = 'The last changes of 1 pages are taken from the log'
SET_ID = 0o6000
STICKY = 0o1000
nfail = 0


def fail(*what):
    global nfail
    nfail += 1
    if nfail <= 30:
        print('FAIL:', *what)


def text(b):
    return os.fsdecode(b)


class Test:
    def __init__(self, fsck, images):
        self.fsck = os.path.abspath(fsck)
        self.images = images
        self.tmp = tempfile.mkdtemp(prefix='advfs-tru64-')
        self.out = os.path.join(self.tmp, 'out')

    def clean(self):
        subprocess.run(['chmod', '-R', 'u+rwx', self.tmp], check=True)
        shutil.rmtree(self.tmp)

    def run(self, *args):
        """Exit status, or None if it did not end, and the output"""
        try:
            r = subprocess.run([self.fsck, *args], stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, timeout=300)
        except subprocess.TimeoutExpired:
            return None, 'timeout'
        return r.returncode, r.stdout.decode(errors='replace')

    def salvage(self, *vols):
        if os.path.isdir(self.out):
            subprocess.run(['chmod', '-R', 'u+rwx', self.out], check=True)
            shutil.rmtree(self.out)
        return self.run('-S', self.out, *vols)

    def vols(self, case):
        one = os.path.join(self.images, case + '.img')
        return [one] if os.path.exists(one) else sorted(
            glob.glob(os.path.join(self.images, case + '.[12].img')))


def found(top):
    """Path in the file set -> what is there"""
    res = {}
    for path, dirs, files in os.walk(top):
        for p in [path] + [os.path.join(path, n) for n in files] + [
                os.path.join(path, n) for n in dirs
                if os.path.islink(os.path.join(path, n))]:
            res[p[len(top):] or '/'] = p
    return res


def one_file(name, p, want):
    kind, mode, size, nlink, mtime, target, md5 = (
        want[0], int(want[1], 8), want[4], want[5], want[6], want[7],
        want[8])
    st = os.lstat(p)
    kinds = {stat.S_IFDIR: 'd', stat.S_IFREG: 'f', stat.S_IFLNK: 'l',
             stat.S_IFIFO: 'p'}
    if kinds.get(stat.S_IFMT(st.st_mode)) != kind:
        fail(name, 'has another type')
        return
    if kind == 'l':
        if os.readlink(p) != target:
            fail(name, 'has another target')
        return
    drop = STICKY | (SET_ID if kind != 'd' else 0)
    if (stat.S_IMODE(st.st_mode) | drop) != (mode | drop):
        fail(name, 'has mode %o' % stat.S_IMODE(st.st_mode))
    sec, nsec = mtime.split('.')
    if st.st_mtime_ns != int(sec) * 1000000000 + int(nsec):
        fail(name, 'has another mtime')
    if kind == 'd':
        return
    if st.st_nlink != int(nlink):
        fail(name, 'has', st.st_nlink, 'links')
    if kind == 'f':
        digest = hashlib.md5()
        with open(p, 'rb') as f:
            for chunk in iter(lambda: f.read(1024 * 1024), b''):
                digest.update(chunk)
        if st.st_size != int(size) or digest.hexdigest() != md5:
            fail(name, 'has other data')


def compare(t, case, fset, listing):
    got = found(os.path.join(t.out, fset))
    want = {}
    with open(listing, encoding='utf-8', errors='surrogateescape') as f:
        for line in f:
            path, *rest = line.rstrip('\n').split('|')
            want[path] = rest
    for path, w in want.items():
        name = '%s: %s%s' % (case, fset, path)
        if w[0] in 'bcs':
            if path in got:
                fail(name, 'is a special file')
        elif path not in got:
            fail(name, 'is missing')
        else:
            one_file(name, got[path], w)
    for path in got:
        if path not in want:
            fail('%s: %s%s should not be there' % (case, fset, path))
    return len(want)


def attributes(t, case, fset, listing, log):
    want = {}
    with open(listing, encoding='utf-8', errors='surrogateescape') as f:
        for line in f:
            path, rest = line.rstrip('\n').split(': ', 1)
            name, value = rest.split('=0x')
            # Linux has room for 255 bytes with "user.tru64."
            if len(name) > 244:
                if 'extended attributes are lost' not in log:
                    fail(case, 'does not tell of an attribute')
                continue
            want.setdefault(path, {})['user.tru64.' + name] = bytes.fromhex(value)
    for path, p in found(os.path.join(t.out, fset)).items():
        if os.path.islink(p):
            continue
        have = {n: os.getxattr(p, n) for n in os.listxattr(p)
                if n.startswith('user.')}
        if have != want.get(path, {}):
            fail('%s: %s%s has other attributes' % (case, fset, path))


def good(t, cases, xattrs):
    # What is not copied, or is not sure
    left = {'special': 4, 'proplists': 4}
    for case in cases:
        rc, log = t.salvage(*t.vols(case))
        if case == 'v3-sparse':
            # One file is a hole and nothing else.  Version 3 has no mcell for
            # its map, so it looks like one that lost it.
            ok = rc == 4 and log.count('has a size but no blocks') == 1
        else:
            ok = rc == left.get(case[3:], 0)
        if case.endswith('dirtylog') != (FROM_LOG in log):
            fail(case, 'what it says about the log:', log)
        if not ok:
            fail(case, 'exit status', rc, log)
        for path in sorted(glob.glob(os.path.join(t.images, case + '.*'))):
            fset, *kind = os.path.basename(path)[len(case) + 1:].split('.')
            if kind == ['list']:
                print('%s: %s, %d names' % (
                    case, fset, compare(t, case, fset, path)))
            elif kind == ['xattr'] and xattrs:
                attributes(t, case, fset, path, log)


def no_log(t):
    """Without the log the files are as they were before its changes"""
    path = os.path.join(t.tmp, 'x.img')
    for case in ('v3-dirtylog', 'v4-dirtylog'):
        with open(t.vols(case)[0], 'rb') as f:
            data = bytearray(f.read())
        for i in range(0, len(data), PG):
            # Its pages have their type at both ends
            if data[i + 4:i + 8] == data[i + PG - 12:i + PG - 8] == \
                    b'\3\0\0\0' and any(data[i:i + 4]):
                data[i:i + PG] = b'\xff' * PG
        with open(path, 'wb') as f:
            f.write(data)
        rc, log = t.salvage(path)
        if rc != 4 or 'The log has no record' not in log:
            fail(case, 'with a damaged log: exit status', rc, log)
        compare(t, case, 'dirty', os.path.join(
            t.images, case + '.dirty.norecovery.list'))
        rc, log = t.run('-n', path)
        if rc != 4 or 'The log has no record' not in log:
            fail(case, 'with a damaged log: fsck -n', rc, log)


def refused(t):
    """A volume that is right is not changed, and saved without superblock"""
    path = os.path.join(t.tmp, 'x.img')
    for case in ('v3-basic', 'v4-basic'):
        with open(t.vols(case)[0], 'rb') as f:
            data = f.read()
        for lost in (False, True):
            if lost:        # the superblock
                data = data[:PG] + bytes(PG) + data[2 * PG:]
            with open(path, 'wb') as f:
                f.write(data)
            for mode in ('-p', '-y'):
                rc, log = t.run(mode, path)
                if rc != (4 if lost else 0):
                    fail(case, mode, 'exit status', rc, log)
            rc, log = t.salvage(path)
            if rc != 0:
                fail(case, 'without a superblock', rc, log)
            compare(t, case, 'basic', os.path.join(
                t.images, case + '.basic.list'))
            with open(path, 'rb') as f:
                if f.read() != data:
                    fail(case, 'was changed')
    for case in ('v3-volumes', 'v4-volumes'):
        for vol in t.vols(case):
            rc, log = t.salvage(vol)
            if rc != 4:
                fail(case, 'with one volume: exit status', rc, log)


def lost_directory(t):
    """Without the mcell of its tag directory every file is still found once"""
    path = os.path.join(t.tmp, 'x.img')
    for case in ('v3-basic', 'v4-basic'):
        with open(t.vols(case)[0], 'rb') as f:
            data = bytearray(f.read())
        name = data.find(b'basic\0')
        assert name > 0 and data.find(b'basic\0', name + 1) < 0
        cell = name - (name % PG - 16) % 292
        data[cell:cell + 292] = bytes(292)
        with open(path, 'wb') as f:
            f.write(data)
        rc, log = t.salvage(path)
        if rc != 4 or 'its tag directory are lost' not in log:
            fail(case, 'without a tag directory: exit status', rc, log)
            continue
        fsets = os.listdir(t.out)
        if len(fsets) != 1:
            fail(case, 'without a tag directory:', fsets)
            continue
        compare(t, case, fsets[0], os.path.join(
            t.images, case + '.basic.list'))


def cells(data):
    """Offset of each mcell of a file, and of its records by their type"""
    for page in range(2 * PG, len(data), PG):
        for off in range(page + 16, page + 16 + 28 * 292, 292):
            tag, settag = struct.unpack_from('<I4xI', data, off + 8)
            recs, o = {}, off + 24
            while o + 4 <= off + 292:
                size, kind = struct.unpack_from('<HB', data, o)
                if kind == 0 or size < 4 or o + size > off + 292:
                    break
                recs[kind] = o + 4
                o += (size + 3) & ~3
            if tag != 0 and settag != 0 and recs:
                yield off, recs


def cut(data, kind, at_cell):
    """End the map of the last file at a record: at the mcell that has it, or
    with False at the start of the chain.  What is left looks complete."""
    ends = [off if at_cell else recs[kind] + 4 for off, recs in cells(data)
            if kind in recs]
    at = [o for o in ends if data[o:o + 4] != bytes(4)][-1]
    size = 6 if at_cell else 8
    data[at:at + size] = bytes(size)


def short_map(t):
    """A file that lost a part of its map must not look complete"""
    path = os.path.join(t.tmp, 'x.img')
    for case, kind, at_cell, message in (
            ('v3-extents', 1, False, 'has a size but no blocks'),
            ('v4-extents', 1, False, 'has lost a part of its map'),
            ('v3-extents', 6, True, 'has lost a part of its map'),
            ('v3-extents', 5, True, 'has lost a part of its map'),
            ('v4-extents', 5, True, 'has lost a part of its map')):
        with open(t.vols(case)[0], 'rb') as f:
            data = bytearray(f.read())
        cut(data, kind, at_cell)
        with open(path, 'wb') as f:
            f.write(data)
        rc, log = t.salvage(path)
        if rc != 4 or message not in log:
            fail(case, 'with a cut map (record %d): exit status' % kind, rc,
                 log)


def blocks(t):
    """Maps that make sense, but not with those of others or the bitmap"""
    path = os.path.join(t.tmp, 'x.img')
    for case, kind in (('v3-extents', 6), ('v4-extents', 5)):
        with open(t.vols(case)[0], 'rb') as f:
            good = bytearray(f.read())
        at = [recs[kind] + (8 if kind == 6 else 4)
              for _, recs in cells(good) if kind in recs]
        for name in ('other', 'free'):
            data = bytearray(good)
            # The first page in the map of the last file
            if name == 'other':
                data[at[-1] + 4:at[-1] + 8] = data[at[0] + 4:at[0] + 8]
                text = ('KB belong to more than one file', 'KB are in use, '
                        'but no file has them', 'not complete')
            else:
                end = len(data) // 512 // 16 * 16 - 1024
                data[at[-1] + 4:at[-1] + 8] = end.to_bytes(4, 'little')
                text = ('KB that are free in the storage bitmap',
                        'KB are in use, but no file has them')
            with open(path, 'wb') as f:
                f.write(data)
            rc, log = t.salvage(path)
            if rc != 4 or any(x not in log for x in text):
                fail(case, 'with a block of', name, 'exit status', rc, log)
    # Many files have a part in the frag file, but its map is in no message
    with open(t.vols('v4-basic')[0], 'rb') as f:
        data = bytearray(f.read())
    maps = [(struct.unpack_from('<I', data, off + 8)[0], recs[1] + 64)
            for off, recs in cells(data) if 1 in recs and
            struct.unpack_from('<H', data, recs[1] + 58)[0] == 2]
    frag = [o for tag, o in maps if tag == 1][-1]
    file = [o for tag, o in maps if tag > 5 and
            data[o:o + 4] != b'\xff\xff\xff\xff'][-1]
    data[frag:frag + 4] = data[file:file + 4]
    with open(path, 'wb') as f:
        f.write(data)
    rc, log = t.salvage(path)
    if rc != 4 or 'the frag file has blocks of other files' not in log:
        fail('v4-basic with blocks of the frag file: exit status', rc, log)
    # The device can be larger than the volume
    for case in ('v3-basic', 'v4-basic'):
        shutil.copyfile(t.vols(case)[0], path)
        os.truncate(path, 1 << 30)
        rc, log = t.salvage(path)
        if rc != t.salvage(t.vols(case)[0])[0] or 'bitmap' in log:
            fail(case, 'on a larger device: exit status', rc, log)
    # A fileset in a state that nobody knows
    for case in ('v3-basic', 'v4-basic'):
        with open(t.vols(case)[0], 'rb') as f:
            data = bytearray(f.read())
        at = data.index(b'basic\0') - 40
        assert data[at:at + 2] == b'\1\0'
        data[at] = 7
        with open(path, 'wb') as f:
            f.write(data)
        rc, log = t.salvage(path)
        if rc != 4 or 'has the state 7' not in log:
            fail(case, 'with a state: exit status', rc, log)
        compare(t, case, 'basic', os.path.join(
            t.images, case + '.basic.list'))


def loop(t):
    """A chain of attributes that goes in a circle"""
    path = os.path.join(t.tmp, 'x.img')
    for case in ('v3-proplists', 'v4-proplists'):
        with open(t.vols(case)[0], 'rb') as f:
            data = bytearray(f.read())
        last = [off for off, recs in cells(data)
                if 20 in recs and data[off:off + 6] != bytes(6)]
        # What leads to the next mcell leads from there to itself
        done = False
        for off in last:
            mc, _ = struct.unpack_from('<IH', data, off)
            for o, _ in cells(data):
                if (o % PG - 16) // 292 == mc % 32 and struct.unpack_from(
                        '<I', data, o - o % PG + 12)[0] & 0x7ffffff == (
                        mc >> 5) and data[o + 8:o + 24] == (
                        data[off + 8:off + 24]):
                    data[o:o + 6] = data[off:off + 6]
                    done = True
                    break
            if done:
                break
        assert done
        with open(path, 'wb') as f:
            f.write(data)
        rc, log = t.salvage(path)
        if rc != 4 or 'extended attributes are lost' not in log:
            fail(case, 'with a circle: exit status', rc, log)


def two_domains(t):
    """Disks that do not belong together"""
    path = os.path.join(t.tmp, 'x.img')
    for case in ('v3-volumes', 'v4-volumes'):
        one, two = t.vols(case)
        with open(one, 'rb') as f:
            data = f.read()
        with open(two, 'rb') as f:
            other = bytearray(f.read())
        ids = domain_id(data)
        assert domain_id(other) == ids
        at = other.index(ids + (256).to_bytes(4, 'little'))
        other[at] ^= 1
        with open(path, 'wb') as f:
            f.write(other)
        rc, log = t.salvage(one, path)
        if rc != 4 or 'different domains' not in log:
            fail(case, 'with a disk of another domain: exit status', rc, log)


def domain_id(data):
    """From the record with the id, which has type 4 and 24 bytes"""
    at = data.index(bytes([24, 0, 4, 0]))
    return bytes(data[at + 4:at + 12])


def damage(r, data, used):
    """Change some pages, most of them at the start, where the metadata is"""
    d = bytearray(data)
    for _ in range(r.choice([1, 1, 2, 5, 20])):
        at = r.choice(used if r.random() < .5 else used[:40]) * PG
        how = r.randrange(5)
        if how == 0:
            d[at:at + PG] = bytes(PG)
        elif how == 1:
            d[at:at + PG] = r.randbytes(PG)
        elif how == 2:
            other = r.choice(used[:60]) * PG
            d[at:at + PG] = data[other:other + PG]
        else:
            for _ in range(r.choice([1, 4, 30])):
                off = at + 4 * r.randrange(2048 if r.random() < .6 else 200)
                val = r.choice([0, 1, 0xffffffff, 0x7fffffff,
                                r.randrange(1 << 32), r.randrange(100)])
                d[off:off + 4] = val.to_bytes(4, 'little')
    return d


def damaged(t, cases, seed, runs):
    path = os.path.join(t.tmp, 'x.img')
    data, used = {}, {}
    count = {}
    for n in range(seed, seed + runs):
        r = random.Random(n)
        case = r.choice(cases)
        if case not in data:
            with open(t.vols(case)[0], 'rb') as f:
                data[case] = f.read()
            used[case] = [i for i in range(2, len(data[case]) // PG)
                          if any(data[case][i * PG:(i + 1) * PG])]
        with open(path, 'wb') as f:
            f.write(damage(r, data[case], used[case]))
        rc, log = t.salvage(path)
        count[rc] = count.get(rc, 0) + 1
        if (rc not in (0, 4, 8) or 'Sanitizer' in log or
                'runtime error' in log):
            fail('seed %d, %s: exit status %s\n%s' % (n, case, rc,
                                                      log[-3000:]))
        if os.listdir(t.tmp) != ['x.img'] and sorted(
                os.listdir(t.tmp)) != ['out', 'x.img']:
            fail('seed %d, %s: something outside of the target' % (n, case))
    print('%d runs with damage:' % runs, ', '.join(
        '%d with exit status %s' % (count[rc], rc)
        for rc in sorted(count, key=str)))


def main(argv):
    if len(argv) < 3 or len(argv) > 5:
        print(__doc__, file=sys.stderr)
        return 2
    seed = int(argv[3]) if len(argv) > 3 else 1
    runs = int(argv[4]) if len(argv) > 4 else 200
    t = Test(argv[1], argv[2])
    try:
        cases = sorted(os.path.basename(p)[:-len('.img')].split('.')[0]
                       for p in glob.glob(os.path.join(argv[2], '*.img')))
        cases = sorted(set(cases))
        if len(cases) != 32:
            fail('there are', len(cases), 'images and not 32')
        try:
            os.setxattr(t.tmp, 'user.x', b'y')
            xattrs = True
        except OSError:
            print('SKIP: no extended attributes in', t.tmp)
            xattrs = False
        good(t, cases, xattrs)
        no_log(t)
        refused(t)
        lost_directory(t)
        short_map(t)
        blocks(t)
        loop(t)
        two_domains(t)
        damaged(t, [c for c in cases if not c.endswith('volumes')],
                seed, runs)
    finally:
        t.clean()
    print('FAIL: %d' % nfail if nfail else 'PASS')
    return nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
