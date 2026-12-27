#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Make a collection of small volumes of each format: as the modules and
# generators left them, and damaged.  The same arguments give the same bytes,
# but for the UUIDs and times of new volumes.
"""Usage: make.py repository output-directory [damaged ones of each [seed]]

A volume is a file NAME.img, or NAME.1.img and NAME.2.img.  NAME is
FORMAT-SOURCE-STATE.  FORMAT is v3 or v4 (made by our tools or module), or t2 to
t4 (the layout of Tru64 UNIX, made by tests/tru64-image).  v5 are volumes of
version 4 whose header says that they have version 5.  STATE is clean,
crash (with a journal to replay), or the kind and number of the damage."""

import glob
import lzma
import os
import random
import re
import struct
import subprocess
import sys

PG = 8192
HEADER = 16 * PG                # of our versions
MAGIC4 = 0x11081953
MAGIC5 = 0x53466441


def write(path, data):
    """Without the pages that have only zeros"""
    with open(path, 'wb') as f:
        for at in range(0, len(data), PG):
            page = data[at:at + PG]
            if page.count(0) != len(page):
                f.seek(at)
                f.write(page)
        f.truncate(len(data))


def crc32c(b):
    crc = 0xffffffff
    for x in b:
        crc ^= x
        for _ in range(8):
            crc = crc >> 1 ^ (0x82f63b78 if crc & 1 else 0)
    return crc ^ 0xffffffff


def with_header(data, magic, version):
    data = bytearray(data)
    struct.pack_into('<II', data, HEADER, magic, version)
    struct.pack_into('<I', data, HEADER + 60,
                     crc32c(data[HEADER:HEADER + 60]))
    return data


def used_pages(data):
    return [at for at in range(0, len(data), PG)
            if data.count(0, at, at + PG) != len(data[at:at + PG])]


# What goes wrong with disks and programs.  Each gets the volume, the pages in
# use, those of them that are near the start, and the random numbers.

def pick(r, used, first):
    return r.choice(first if r.random() < .6 else used)


def flip(data, used, first, r):
    """Single bits"""
    for _ in range(r.choice([1, 1, 3, 20])):
        data[pick(r, used, first) + r.randrange(PG)] ^= 1 << r.randrange(8)


def words(data, used, first, r):
    """Numbers that are wrong, at a place where numbers are"""
    at = pick(r, used, first)
    where = [o for o in range(at, min(at + PG, len(data) - 4), 4)
             if any(data[o:o + 4])] or [at]
    for _ in range(r.choice([1, 2, 8])):
        o = r.choice(where)
        old = int.from_bytes(data[o:o + 4], 'little')
        new = r.choice([0, 1, old + 1, old - 1, old ^ 0x10000, 0x7fffffff,
                        0xffffffff, r.randrange(1 << 32), r.randrange(8192)])
        data[o:o + 4] = (new & 0xffffffff).to_bytes(4, 'little')


def zero(data, used, first, r):
    """Pages that were never written"""
    for _ in range(r.choice([1, 1, 3])):
        at = pick(r, used, first)
        data[at:at + PG] = bytes(len(data[at:at + PG]))


def torn(data, used, first, r):
    """Only a part of the sectors was written, the others have something else"""
    at, other = pick(r, used, first), r.choice(used)
    cut = 512 * r.randrange(1, 16)
    data[at + cut:at + PG] = data[other + cut:other + PG]


def place(data, used, first, r):
    """A page that was written to the place of another one"""
    at, other = pick(r, used, first), pick(r, used, first)
    data[at:at + PG] = data[other:other + PG]


def cut(data, used, first, r):
    """The end of the image is missing"""
    del data[pick(r, used, first) + r.choice([0, 512, PG]):]


DAMAGE = (flip, words, zero, torn, place, cut)


class Maker:
    def __init__(self, repo, out, count, seed):
        self.repo, self.out = repo, out
        self.count, self.seed = count, seed
        self.nvol = 0

    def add(self, name, vols, state):
        """vols: what is in each volume"""
        for i, data in enumerate(vols):
            write(os.path.join(self.out, '%s-%s%s.img' % (
                name, state, '.%d' % (i + 1) if len(vols) > 1 else '')), data)
        self.nvol += 1

    def family(self, name, state, vols):
        """A volume and the damaged ones made from it"""
        self.add(name, vols, state)
        for kind in DAMAGE:
            for n in range(self.count):
                r = random.Random('%s %s %s %d %d' % (
                    name, state, kind.__name__, self.seed, n))
                bad = [bytearray(v) for v in vols]
                data = r.choice(bad)
                used = used_pages(data)
                kind(data, used, used[:max(len(used) // 4, 8)], r)
                self.add(name, bad, '%s_%s%d' % (state, kind.__name__, n))

    def tool(self, name, *args):
        subprocess.run([os.path.join(self.repo, 'tools', name,
                        {'mkfs': 'mkfs_advfs'}.get(name, name)), *args],
                       check=True, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)

    def own(self):
        """New volumes, and those that modules of the past have made"""
        path = os.path.join(self.out, 'tmp')
        for name, size, fill in (('empty', '16m', False),
                                 ('files', '32m', True)):
            self.tool('mkfs', '-F', '-s', size, '-l', '272k', path)
            if fill:
                self.tool('advfsimg-populate', path)
            with open(path, 'rb') as f:
                data = f.read()
            self.family('v4-' + name, 'clean', [data])
            os.unlink(path)
        old = os.path.join(self.repo, 'tests/old-volumes')
        for one in sorted(glob.glob(old + '/[0-9]*.img.xz')):
            m = re.fullmatch(r'(\w+)\.(\w+?)(\.1)?\.img\.xz',
                             os.path.basename(one))
            if m is None:
                continue            # the second volume
            names = [one] if m[3] is None else [
                one, one.replace('.1.img', '.2.img')]
            vols = []
            for name in names:
                with lzma.open(name) as f:
                    vols.append(f.read())
            name = m[1] + ('_two' if len(vols) > 1 else '')
            self.family('v4-' + name, 'clean' if m[2] == 'clean' else 'crash',
                        vols)
            # mkfs has never made version 3 of our format, but the module
            # takes it.  It has no attributes, and neither has this one.
            if m[1] == '9afbe82':
                self.family('v3-' + name, 'clean',
                            [with_header(vols[0], MAGIC4, 3)])
            # As during an upgrade: the second old number is there, or not
            if m[1] == '41b2490' and m[2] == 'clean':
                data = with_header(vols[0], MAGIC5, 5)
                self.add('v5-old_number', [data], 'clean')
                struct.pack_into('<I', data, HEADER + 1372, 0)
                self.add('v5-header', [data], 'clean')

    def tru64(self):
        images = os.path.join(self.repo, 'tests/tru64-image/images')
        found = sorted(glob.glob(images + '/v?-*.img'))
        if not found:
            sys.exit('no images in ' + images + ': run make tru64 first')
        for one in found:
            m = re.fullmatch(r'v(\d)-(.*?)(\.1)?\.img', os.path.basename(one))
            if m is None or m[2].endswith('.2'):
                continue
            names = [one] if m[3] is None else [
                one, one.replace('.1.img', '.2.img')]
            vols = []
            for name in names:
                with open(name, 'rb') as f:
                    vols.append(f.read())
            self.family('t%s-%s' % (m[1], m[2].replace('-', '_')),
                        'crash' if 'dirtylog' in m[2] else 'clean', vols)


def main(argv):
    if len(argv) < 3 or len(argv) > 5:
        print(__doc__, file=sys.stderr)
        return 2
    os.makedirs(argv[2])            # it must be new
    m = Maker(argv[1], argv[2], int(argv[3]) if len(argv) > 3 else 2,
              int(argv[4]) if len(argv) > 4 else 1)
    m.own()
    m.tru64()
    print('%d volumes or domains in %s' % (m.nvol, argv[2]))
    return 0


sys.exit(main(sys.argv))
