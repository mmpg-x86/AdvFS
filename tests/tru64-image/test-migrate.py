#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# The options of advfs-migrate, and what it refuses, with the images of
# mktru64.py. Then it copies damaged ones. This needs no root, so owners and
# devices are not the same in the copy: tests/vm/migrate.sh looks at those.
"""Usage: test-migrate.py advfs-migrate image-directory [seed [runs]]"""

import glob
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile

PG = 8192
MARK = 'user.advfs-migrate.unfinished'
nfail = 0


def fail(*what):
    global nfail
    nfail += 1
    if nfail <= 30:
        print('FAIL:', *what)


class Test:
    def __init__(self, tool, images):
        self.tool = os.path.abspath(tool)
        self.images = images
        self.tmp = tempfile.mkdtemp(prefix='advfs-migrate-')
        self.new = os.path.join(self.tmp, 'new')
        os.mkdir(self.new)

    def img(self, name):
        return os.path.join(self.images, name + '.img')

    def remove(self, path):
        subprocess.run(['chmod', '-R', 'u+rwx', path], check=True)
        shutil.rmtree(path)

    def empty(self):
        self.remove(self.new)
        os.mkdir(self.new)

    def run(self, *args):
        """Exit status, or None if it did not end, and the output"""
        try:
            r = subprocess.run([self.tool, *args], stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, timeout=300)
        except subprocess.TimeoutExpired:
            return None, 'timeout'
        return r.returncode, r.stdout.decode(errors='replace')

    def expect(self, status, text, *args):
        """status: one, or a tuple of those that are right"""
        rc, log = self.run(*args)
        if (rc not in (status if isinstance(status, tuple) else (status,)) or
                text not in log):
            fail(' '.join(args), 'exit status', rc, log[-1500:])
        return rc, log

    def refuse(self, status, text, *args):
        """It must not write either"""
        self.expect(status, text, *args)
        if os.listdir(self.new):
            fail(' '.join(args), 'wrote', os.listdir(self.new))
            self.empty()


# 4: the owners are others, because only root can set them
DONE = (0, 4)


def usage(t):
    v3 = t.img('v3-basic')
    for args in ((), (v3,), (v3, t.new, t.new), ('-x', v3, t.new),
                 ('-l', v3, t.new), ('-l', '-c', v3), ('-l', '-d', v3),
                 ('-d', '-c', v3, t.new), ('-c', '-i', v3, t.new),
                 ('-d', '-f', 'basic', v3, t.new)):
        t.refuse(16, 'usage:', *args)


def refused(t):
    v3 = t.img('v3-basic')
    t.refuse(8, 'not a mounted AdvFS volume', v3, t.new)
    t.refuse(8, 'No such file', '-a', v3, os.path.join(t.tmp, 'none'))
    if os.path.exists(os.path.join(t.tmp, 'none')):
        fail('it made the directory')
    t.refuse(8, 'With -i it goes on', '-a', '-f', 'volumes',
             t.img('v3-volumes.1'), t.new)
    t.refuse(8, 'no fileset with the name "none"', '-a', '-f', 'none', v3,
             t.new)
    with open(os.path.join(t.new, 'x'), 'w'):
        pass
    t.expect(8, 'not empty', '-a', v3, t.new)
    if os.listdir(t.new) != ['x']:
        fail('it changed a directory with files')
    t.empty()
    try:
        os.setxattr(t.new, MARK, b'1')
    except OSError:
        print('SKIP: no extended attributes in', t.tmp)
        return
    t.refuse(8, 'an earlier run was interrupted', '-a', v3, t.new)
    t.refuse(8, 'an earlier run was interrupted', '-ac', v3, t.new)
    t.empty()


def copied(t):
    v3 = t.img('v3-basic')
    # What is known before the copy counts as well, and so do the owners
    path = os.path.join(t.tmp, 'x.img')
    with open(t.img('v3-dirtylog'), 'rb') as f:
        data = bytearray(f.read())
    for i in range(0, len(data), PG):
        if data[i + 4:i + 8] == data[i + PG - 12:i + PG - 8] == \
                b'\3\0\0\0' and any(data[i:i + 4]):
            data[i:i + PG] = b'\xff' * PG
    with open(path, 'wb') as f:
        f.write(data)
    t.refuse(8, 'The log has no record', '-a', path, t.new)
    t.expect(4, ' %d problems' % (1 if os.getuid() == 0 else 2), '-ai', path,
             t.new)
    os.unlink(path)
    t.empty()
    # The log is replayed
    for case in ('v3-dirtylog', 'v4-dirtylog', 'v4-basic'):
        t.expect(DONE, 'Comparing the copy', '-a', t.img(case), t.new)
        t.empty()
    rc, _ = t.expect(DONE, 'Comparing the copy', '-a', v3, t.new)
    if not os.path.exists(os.path.join(t.new, 'dir/sub/large')):
        fail('v3-basic: a file is missing')
    if MARK in os.listxattr(t.new):
        fail('v3-basic: it still has the mark')
    t.expect(rc, ' differences', '-ac', v3, t.new)
    with open(os.path.join(t.new, 'dir/7169'), 'r+b') as f:
        f.seek(5000)
        f.write(b'other')
    os.unlink(os.path.join(t.new, 'dir/sub/large'))
    _, log = t.expect(4, 'dir/7169', '-ac', v3, t.new)
    if 'large' not in log:
        fail('v3-basic: it does not see that a file is gone')
    t.empty()
    # The mark has to go also if the owner may not write
    os.chmod(t.new, 0o555)
    t.expect(DONE, 'Comparing the copy', '-ad', v3, t.new)
    if MARK in os.listxattr(t.new) or \
            os.stat(t.new).st_mode & 0o7777 != 0o555:
        fail('v3-basic: the mark or mode of a directory without w is wrong')
    os.chmod(t.new, 0o755)
    t.empty()
    t.expect(4, 'Going on without what is missing', '-ai', '-f', 'volumes',
             t.img('v3-volumes.1'), t.new)
    t.empty()
    t.expect(DONE, 'Comparing the copy', '-a', '-f', 'volumes', '-V',
             t.img('v3-volumes.2'), t.img('v3-volumes.1'), t.new)
    t.empty()


def acls(t):
    # Even if all is copied: the rights are others
    t.expect(4, '1 files or directories had an access control list', '-a',
             t.img('v3-proplists'), t.new)
    t.expect(4, '1 files or directories had an access control list that is '
             'not', '-ac', t.img('v3-proplists'), t.new)
    if 'user.tru64.DEC_ACL_ACC' not in os.listxattr(os.path.join(t.new,
                                                                 'dir')):
        fail('v3-proplists: the list is not kept')
    t.empty()


def filesets(t):
    sets, clone = t.img('v3-sets'), t.img('v3-clone')
    _, log = t.expect(0, 'first', '-l', sets)
    if 'second' not in log:
        fail('v3-sets: -l has not all filesets')
    t.expect(0, 'clone (a clone of orig)', '-l', clone)
    t.refuse(8, 'Copy each to a volume of its own', '-a', sets, t.new)
    t.expect(DONE, 'Comparing the copy', '-ad', sets, t.new)
    if sorted(os.listdir(t.new)) != ['first', 'second']:
        fail('v3-sets: -d made', os.listdir(t.new))
    one = sorted(os.listdir(os.path.join(t.new, 'second')))
    t.empty()
    _, log = t.expect(DONE, 'Comparing the copy', '-a', '-f', 'second', sets,
                      t.new)
    if sorted(os.listdir(t.new)) != one:
        fail('v3-sets: -f second has other files than -d')
    if 'Fileset first is left out' not in log:
        fail('v3-sets: -f second does not name the other fileset')
    t.empty()
    # The clone is only an older state
    t.expect(DONE, 'Fileset clone is a clone, and left out', '-a', clone,
             t.new)
    t.empty()
    t.expect(DONE, 'is a clone, and left out', '-ad', clone, t.new)
    if os.listdir(t.new) != ['orig']:
        fail('v3-clone: -d made', os.listdir(t.new))
    t.empty()
    t.expect(DONE, 'Comparing the copy', '-a', '-f', 'clone', clone, t.new)
    t.empty()


def records(data, kind):
    """Offset of each mcell of a file with such a record, and of that"""
    for page in range(2 * PG, len(data), PG):
        for off in range(page + 16, page + 16 + 28 * 292, 292):
            tag, settag = struct.unpack_from('<I4xI', data, off + 8)
            o = off + 24
            while tag != 0 and settag != 0 and o + 4 <= off + 292:
                size, k = struct.unpack_from('<HB', data, o)
                if k == 0 or size < 4 or o + size > off + 292:
                    break
                if k == kind:
                    yield off, o + 4
                o += (size + 3) & ~3


def lost(t):
    """Damage that leaves a volume that makes sense.  Nothing is copied unless
    somebody wants what is left, and that is never called complete."""
    path = os.path.join(t.tmp, 'x.img')

    def attr(data, name):
        """The attributes of a fileset"""
        return next(o for _, o in records(data, 8)
                    if data[o + 88:].startswith(name + b'\0'))

    def chain(data):
        at = [o for _, o in records(data, 1) if any(data[o + 4:o + 8])][-1]
        data[at + 4:at + 12] = bytes(8)

    def shared(data):
        at = [o + 12 for _, o in records(data, 6)]
        data[at[-1]:at[-1] + 4] = data[at[0]:at[0] + 4]

    def state(data):
        data[attr(data, b'orig') + 48] = 7

    def clone_id(data):
        data[attr(data, b'clone') + 52] = 0

    def orig_tag(data):
        # An ordinary fileset that looks like a clone of the other one
        struct.pack_into('<3I', data, attr(data, b'second') + 32, 1, 0x8001,
                         0)
        struct.pack_into('<I', data, attr(data, b'second') + 52, 1)

    def clones(data):
        data[attr(data, b'orig') + 60] = 2

    def link(data):
        # The first file has lost a second name
        for _, o in records(data, 255):
            mode, n = (struct.unpack_from('<I', data, o + 8)[0],
                       struct.unpack_from('<H', data, o + 76)[0])
            if mode >> 12 == 8 and n == 1:
                data[o + 76] = 2
                return
        assert False

    for case, damage, start, text in (
            ('v3-extents', chain, 8, 'KB are in use, but no file has them'),
            ('v3-extents', shared, 8, 'belong to more than one file'),
            ('v3-clone', state, 8, 'has the state 7'),
            ('v3-clone', clone_id, 8, 'its files can be incomplete'),
            ('v3-sets', orig_tag, 8, 'says that it has 0 clones, and there '
             'are 1'),
            ('v3-clone', clones, 8, 'says that it has 2 clones, and there '
             'are 1'),
            ('v3-basic', link, 4, 'has 1 names, but there were 2')):
        with open(t.img(case), 'rb') as f:
            data = bytearray(f.read())
        damage(data)
        with open(path, 'wb') as f:
            f.write(data)
        if start == 8:
            t.refuse(8, text, '-a', path, t.new)
        t.expect(4, text, '-ai', path, t.new)
        _, log = t.expect(4, '', '-ac', path, t.new)
        if damage is link and 'the volume has 1 names for it' not in log:
            fail(case, 'compared: no message about the lost name')
        t.empty()
    os.unlink(path)


def damaged(t, seed, runs):
    """It must end, and never call a copy good that is not"""
    path = os.path.join(t.tmp, 'x.img')
    with open(t.img('v3-basic'), 'rb') as f:
        data = f.read()
    used = [i for i in range(2, len(data) // PG)
            if any(data[i * PG:(i + 1) * PG])]
    count = {}
    for n in range(seed, seed + runs):
        r = random.Random(n)
        d = bytearray(data)
        for _ in range(r.choice([1, 1, 2, 5])):
            at = r.choice(used if r.random() < .5 else used[:40]) * PG
            if r.random() < .3:
                d[at:at + PG] = bytes(PG)
                continue
            for _ in range(r.choice([1, 4, 30])):
                off = at + 4 * r.randrange(2048)
                val = r.choice([0, 1, 0xffffffff, r.randrange(1 << 32)])
                d[off:off + 4] = val.to_bytes(4, 'little')
        with open(path, 'wb') as f:
            f.write(d)
        rc, log = t.run('-ai', path, t.new)
        count[rc] = count.get(rc, 0) + 1
        if (rc not in (0, 4, 8) or 'Sanitizer' in log or
                'runtime error' in log):
            fail('seed %d: exit status %s\n%s' % (n, rc, log[-3000:]))
        if sorted(os.listdir(t.tmp)) != ['new', 'x.img']:
            fail('seed %d: something outside of the target' % n)
        t.empty()
    print('%d runs with damage:' % runs, ', '.join(
        '%d with exit status %s' % (count[rc], rc)
        for rc in sorted(count, key=str)))


def main(argv):
    if len(argv) < 3 or len(argv) > 5:
        print(__doc__, file=sys.stderr)
        return 2
    seed = int(argv[3]) if len(argv) > 3 else 1
    runs = int(argv[4]) if len(argv) > 4 else 200
    if not glob.glob(os.path.join(argv[2], '*.img')):
        print('no images in', argv[2], file=sys.stderr)
        return 2
    t = Test(argv[1], argv[2])
    try:
        usage(t)
        refused(t)
        copied(t)
        filesets(t)
        acls(t)
        lost(t)
        damaged(t, seed, runs)
    finally:
        t.remove(t.tmp)
    print('FAIL: %d' % nfail if nfail else 'PASS')
    return nfail != 0


sys.exit(main(sys.argv))
