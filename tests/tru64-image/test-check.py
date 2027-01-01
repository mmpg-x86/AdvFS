#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# "fsck_advfs -n" must find nothing in the images of mktru64.py, must name the
# damage that is made here, and must never crash or write.
"""Usage: test-check.py fsck_advfs image-directory [seed [runs]]"""

import glob
import os
import random
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True

from mktru64 import Case, small_and_large                       # noqa: E402
from tru64fs import (FileSet, Mcell, MR0, R_ATTR, R_BFS_ATTR,   # noqa: E402
                     R_DEL_LIST, R_FS_STAT, R_SHADOW, R_XTNTS, R_XTRA,
                     TERM, VD_MOUNTED, mcid, xtnts_rec)

PG = 8192
# Places in struct fs_stat
MODE, SIZE, DIR, FRAG, NLINK = 8, 24, 60, 68, 76
nfail = 0


def fail(*what):
    global nfail
    nfail += 1
    if nfail <= 30:
        print('FAIL:', *what)


class Test:
    def __init__(self, fsck, images):
        self.fsck = os.path.abspath(fsck)
        self.images = images
        self.tmp = tempfile.mkdtemp(prefix='advfs-tru64-')
        self.img = os.path.join(self.tmp, 'x.img')

    def run(self, *args):
        try:
            r = subprocess.run([self.fsck, '-n', *args],
                               stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, timeout=300)
        except subprocess.TimeoutExpired:
            return None, 'timeout'
        return r.returncode, r.stdout.decode(errors='replace')

    def check(self, data):
        """Look at a volume with these contents, which must stay so"""
        with open(self.img, 'wb') as f:
            f.write(data)
        rc, log = self.run(self.img)
        with open(self.img, 'rb') as f:
            if f.read() != data:
                fail('fsck_advfs -n has changed the volume')
        return rc, log

    def vols(self):
        """The volumes of each domain"""
        for first in sorted(glob.glob(os.path.join(self.images, '*.img'))):
            if first.endswith('.1.img'):
                yield sorted(glob.glob(first[:-5] + '[0-9].img'))
            elif not re.search(r'\.[2-9]\.img$', first):
                yield [first]


def no_superblock(t, vols):
    """All of the superblock is destroyed, on any of several volumes"""
    for i, v in enumerate(vols):
        with open(v, 'rb') as f, open(t.img, 'wb') as g:
            data = bytearray(f.read())
            data[8192:16384] = bytes(8192)
            g.write(data)
        rc, log = t.run(*vols[:i], t.img, *vols[i + 1:])
        if rc != 4 or 'Volume %d: the superblock' % (i + 1) not in log:
            fail(v, 'without a superblock: exit status', rc, log)


def healthy(t):
    n = 0
    for vols in t.vols():
        n += 1
        case = os.path.basename(vols[0])
        rc, log = t.run(*vols)
        # The owners were changed in the log, but not the quota files
        lines = [x for x in log.splitlines()
                 if not ('dirtylog' in case and 'the quota file says' in x)]
        if rc != 0 or any(x.startswith('[') for x in lines) or \
                not lines[-1].startswith('CLEAN'):
            fail(case, 'exit status', rc, log)
        if len(vols) > 1:
            for v in vols:
                rc, log = t.run(v)
                if rc != 8 or 'give all volumes' not in log:
                    fail(case, 'only with', v, 'exit status', rc, log)
            rc, log = t.run(*vols, vols[0])
            if rc != 8 or 'are both volume' not in log:
                fail(case, 'with a volume twice: exit status', rc, log)
            no_superblock(t, vols)
    if n == 0:
        fail('no images in', t.images)


class Volume:
    """A new volume, and the places where it can be damaged"""

    def __init__(self, tmp, version):
        c = Case(tmp, 'new%d' % version)
        self.version = version
        self.dom = c.domain(version=version)
        self.set = FileSet(self.dom, 'set')
        small_and_large(self.set)
        self.set.symlink('/link', '/dir/page')
        self.set.mkdir('/many')
        for i in range(700):
            self.set.mknod('/many/entry-%d' % i, stat.S_IFIFO | 0o600)
        self.dom.finish()
        self.data = bytes(self.dom.vols[0].mm)

    def stat(self, path, off):
        """A field in the attributes of a file"""
        return self.set.lookup(path).bf.find_rec(255)[1] + off

    def page(self, bf, page):
        return bf.pg(page)[1]

    def entry(self, d, name):
        """A name in a directory"""
        for p in range(d.size // PG):
            m, o = d.bf.pg(p)
            for e, num, _, cnt in self.set.entries(m, o):
                if num and m[o + e + 8:o + e + 8 + cnt] == name.encode():
                    return o + e
        raise KeyError(name)

    def damages(self):
        """What it is, place, new value, and the messages, all of them"""
        root, many = self.set.root, self.set.lookup('/many')
        one = self.set.lookup('/one')
        up = struct.pack
        frag = self.page(self.set.fragbf, one.frag[0] // 8 // 16 * 16)
        quota = self.page(self.set.lookup('/quota.user').bf, 0)
        yield ('links', self.stat('/one', NLINK), up('<I', 3),
               ['tag %d has 1 links, but says 3' % one.tag[0]])
        yield ('mode', self.stat('/one', MODE), up('<I', 0o600),
               ['no kind of file'])
        yield ('size', self.stat('/dir/two', SIZE), up('<q', 100),
               ['has 2 pages'])
        yield ('negative size', self.stat('/dir/two', SIZE), up('<q', -1),
               ['has the size -1'])
        yield ('directory of a directory', self.stat('/dir/sub', DIR),
               up('<2I', *root.tag), ['but says'])
        yield ('place of a frag', self.stat('/one', FRAG),
               up('<I', one.frag[0] + 90000), ['is not in the frag file'])
        yield ('size of a frag', self.stat('/one', FRAG + 4), up('<I', 9),
               ['has a size that no frag has'])
        at = self.entry(root, 'one')
        yield ('entry removed', at, up('<I', 0), ['no name leads to tag'])
        yield ('entry of another file', at, up('<I', 5000),
               ['the entry at .* is damaged', 'no name leads to tag'])
        yield ('size of an entry', at + 4, up('<H', 7), ['has a size of 7'])
        yield ('length of a name', at + 6, up('<H', 300), ['is damaged'])
        yield ('dot', self.entry(many, '.'), up('<I', one.tag[0]),
               ['directory %d, page 0: the entry at 0' % many.tag[0]])
        at = self.entry(many, 'entry-1')
        yield ('two names', at + 8, b'entry-2', ['"entry-2" twice'])
        yield ('page of frags', frag + 12, up('<I', 99),
               ['the number of another page'])
        yield ('domain of frags', frag + 24, up('<I', 99),
               ['the id of another domain'])
        yield ('free frags', frag + 20, up('<i', 5),
               ['the group of frags at page'])
        yield ('quota of blocks', quota + (16 if self.version >= 4 else 8),
               up('<I', 77), ['the quota file says'])
        yield ('id of the domain', self.data.index(
            up('<3I', *self.dom.id, 256)), up('<I', 77),
               ['pages of the log have the id of another domain'])
        if self.version < 4:
            return
        ix = many.index
        for what, tree in (('names', 0), ('space', 1)):
            at = self.page(ix, tree)
            yield ('index of the ' + what, at + 32 + 8, up('<Q', 12345),
                   ['the index of directory'])
            yield ('way back in the index of the ' + what, at + 8,
                   up('<i', 0), ['do not lead to the one before'])


def damaged(t):
    for version in (3, 4):
        v = Volume(t.tmp, version)
        rc, log = t.check(v.data)
        if rc != 0 or not log.endswith('CLEAN\n'):
            fail('version', version, 'undamaged: exit status', rc, log)
        for what, at, new, texts in v.damages():
            data = bytearray(v.data)
            assert data[at:at + len(new)] != new, what
            data[at:at + len(new)] = new
            rc, log = t.check(bytes(data))
            leak = '[ERR]' not in log
            if rc != (0 if leak else 4) or 'CLEAN\n' == log[-6:] or \
                    any(not re.search(x, log) for x in texts):
                fail('version %d, %s: exit status' % (version, what), rc, log)
            if leak:
                rc, log = t.run('--strict', t.img)
                if rc != 4:
                    fail('version %d, %s, --strict: exit status' %
                         (version, what), rc, log)


def deleted_file(d, s, part, tag_free=True, path='/gone', size=5 * PG, uid=0,
                 gid=0):
    """What is left when Tru64 stops while it frees blocks: with part those that
    the file has lost, else those of all of it.  Its tag is not in use then, but
    counts as such until the last user of the file is gone, tag_free, who takes
    it off the quotas as well."""
    v4 = d.version >= 4
    n = s.file(path, size, uid=uid, gid=gid)
    vol = n.bf.vol
    if part:
        # was: odm_create_xtnt_rec(), pages 3 and 4 of the file
        cell = vol.alloc_mcell(n.tag, s.tag)
        cell.add(R_ATTR, struct.pack('<6I2h', 3, *[0] * 7) + bytes(60))
        blk = vol.alloc(2)
        if v4:
            cell.add(R_XTNTS, xtnts_rec([(3, blk), (5, TERM)]))
        else:
            more = vol.alloc_mcell(n.tag, s.tag)
            more.add(R_SHADOW, struct.pack('<4H4I', 1, 1, 16, 2, 3, blk, 5,
                                           TERM).ljust(256, b'\0'))
            cell.add(R_XTNTS, xtnts_rec(None, 1, (1, more.mc)))
    else:
        cell, mark = n.bf.prim, vol.mark
        n.bf.sync()
        s.free_mcells = s.frag_free = lambda *args: None
        vol.mark = lambda blk, cnt, val=1: val and mark(blk, cnt, val)
        if not tag_free:
            s.tagdir.remove = s.tagdir.release
            s.deleted.append(n)
        s.unlink(path)
        s.put_stat(n)
        vol.mark = mark
        del s.free_mcells, s.frag_free
        if not tag_free:
            del s.tagdir.remove
        # BSRA_INVALID or BSRA_DELETING
        struct.pack_into('<I', vol.mm, n.bf.attr_off, 0 if tag_free else 2)
    # At the head of the list
    heads = Mcell(vol, mcid(0 if v4 else 1, 0))
    at = heads.find(R_DEL_LIST)[0]
    first, = struct.unpack_from('<I', vol.mm, at)
    struct.pack_into('<I', vol.mm, cell.find(R_XTNTS)[0] + 28, first)
    if first:
        struct.pack_into('<I', vol.mm, Mcell(vol, first).find(R_XTNTS)[0] + 32,
                         cell.mc)
    struct.pack_into('<I', vol.mm, at, cell.mc)
    return n.tag[0]


def special(t):
    """What Tru64 leaves behind, but not often.  It is no damage."""
    def look(what, d, *want):
        rc, log = t.run(d.vols[0].path)
        lines = [x for x in log.splitlines() if x.startswith('[')]
        if rc != 0 or len(lines) != len(want) or \
                any(not re.search(w, x) for w, x in zip(want, lines)):
            fail('version %d, %s: exit status' % (d.version, what), rc, log)

    def domain(name, version, filesets=1):
        d = Case(t.tmp, name).domain(version=version)
        sets = [FileSet(d, 'set%d' % i) for i in range(filesets)]
        for s in sets:
            small_and_large(s)
        return (d, *sets)

    for version in (3, 4):
        d, = domain('empty', version, 0)
        d.finish()
        look('no filesets', d)

        for part, tag_free in (False, True), (False, False), (True, True):
            for clone in (False, True):
                d, s = domain('del%d%d%d' % (part, tag_free, clone), version)
                deleted_file(d, s, part, tag_free)
                if clone:
                    s.make_clone('copy')
                d.finish(state=VD_MOUNTED)
                look('delete list, part %s, tag free %s, clone %s' %
                     (part, tag_free, clone), d,
                     '^.LEAK. .*: 1 deleted files')

        # Until the file is gone its tag must not be given to another one:
        # neither the page nor a free tag leads to it
        for first in (True, False):
            d, s = domain('tagfree%d' % first, version)
            tag = deleted_file(d, s, False, False)
            d.finish(state=VD_MOUNTED)
            m, off = s.dirbf.pg(0)
            slot, = struct.unpack_from('<H', m, off + 8)
            struct.pack_into('<H' if first else '<I', m,
                             off + (8 if first else 12 + 8 * slot), tag + 1)
            rc, log = t.run(d.vols[0].path)
            if rc != 4 or not re.search('^.ERR. .* free tags of page 0 goes to '
                                        'place %d, which is not free' % tag,
                                        log, re.M):
                fail('version %d, tag of a deleted file in the list of free '
                     'ones: exit status' % version, rc, log)

        # It counts as in use without a file in the list
        d, s = domain('tagcount', version)
        tag = s.file('/gone', PG).tag
        s.tagdir.release(tag)
        d.finish(state=VD_MOUNTED)
        rc, log = t.run(d.vols[0].path)
        if rc != 4 or not re.search('^.ERR. .* tags in use and 0 used up, but '
                                    'says', log, re.M):
            fail('version %d, wrong count of tags: exit status' % version, rc,
                 log)

        d, one, two = domain('delset', version, 2)
        d.finish(state=VD_MOUNTED)
        cell, off, _ = two.dirbf.find_rec(R_BFS_ATTR)
        struct.pack_into('<H', cell.vol.mm, off + 48, 3)
        look('fileset that is being deleted', d,
             '^.LEAK. .* in filesets that are being deleted')

        # It keeps the frag if less of it is needed
        d, s = domain('frag', version)
        n = s.file('/short', PG + 3000)
        d.finish()
        cell, off, _ = n.bf.find_rec(R_FS_STAT)
        struct.pack_into('<q', cell.vol.mm, off + SIZE, PG)
        look('frag of a file that got shorter', d)

    # Some of the calls of Tru64 count the index for the owner, others do not
    d, s = domain('index', 4)
    s.mkdir('/many')
    for i in range(700):
        s.mknod('/many/entry-%d' % i, stat.S_IFIFO | 0o600)
    d.finish()
    pages = s.lookup('/many').index.npages
    for name in ('/quota.user', '/quota.group'):
        m, off = s.lookup(name).bf.pg(0)
        blks, = struct.unpack_from('<Q', m, off + 16)
        struct.pack_into('<Q', m, off + 16, blks + 16 * pages)
    look('blocks of an index in the quotas', d)
    for name in ('/quota.user', '/quota.group'):
        m, off = s.lookup(name).bf.pg(0)
        struct.pack_into('<Q', m, off + 16, blks + 16 * pages + 1)
    look('more blocks in the quotas', d, 'user 0 has', 'group 0 has')


def structures(t):
    """Damage that needs more than one field"""
    def look(what, d, *want):
        rc, log = t.run(d.vols[0].path)
        if rc != 4 or any(not re.search(w, log) for w in want):
            fail('version %d, %s: exit status' % (d.version, what), rc, log)

    for version in (3, 4):
        # A chain of extents that leads to itself, where each mcell says that
        # a new map with one mcell begins
        d = Case(t.tmp, 'loop').domain(version=version)
        s = FileSet(d, 'set')
        n = s.file('/holes', 40 * PG, holes=[(i, i + 1)
                                            for i in range(1, 40, 2)])
        d.finish()
        m = n.bf.prim.vol.mm
        vd, mc = struct.unpack_from('<2I', m, n.bf.xt_off + 4)
        c = Mcell(d.vols[vd - 1], mc)
        if version >= 4:
            m[c.off + MR0 + 2] = R_SHADOW
            struct.pack_into('<4H', m, c.off + MR0 + 4, 1, 1, 16, 2)
            struct.pack_into('<H', m, n.bf.xt_off + 56, 1)
        else:
            struct.pack_into('<H', m, c.find(R_SHADOW)[0] + 2, 1)
        c.set_next(c)
        look('chain that leads to itself', d, 'which is there twice')

        # The last entry leaves 4 bytes of its block
        d = Case(t.tmp, 'entry').domain(version=version)
        s = FileSet(d, 'set')
        small_and_large(s)
        d.finish()
        m, off = s.root.bf.pg(0)
        at, = struct.unpack_from('<I', m, off + PG - 12)
        while at < PG - 512:
            size = 512 - at % 512
            struct.pack_into('<I2H', m, off + at, 0, size, 0)
            at += size
        struct.pack_into('<I2H', m, off + at, 0, 508, 0)
        look('entry in front of the end of a page', d,
             'the entry at 8188 has a size of 0')

        # The files of a clone that have blocks of their own
        for what, want in (('order', 'tag %d has a damaged map'),
                           ('count', 'tag %d: a map consists of'),
                           ('state', 'tag %d has the state 0')):
            d = Case(t.tmp, 'clone').domain(version=version)
            s = FileSet(d, 'set')
            n = s.file('/file', 20 * PG)
            s.make_clone('copy')
            for page in (2, 5, 9):
                n.bf.write(page, b'x' * PG)
            d.finish()
            rc, log = t.run(d.vols[0].path)
            if rc != 0 or not log.endswith('CLEAN\n'):
                fail('version', version, 'clone: exit status', rc, log)
            bf = s.clone.files[n.tag]
            m = bf.prim.vol.mm
            vd, mc = struct.unpack_from('<2I', m, bf.xt_off + 4)
            c = Mcell(d.vols[vd - 1], mc)
            rec, _ = c.find(R_XTRA) or c.find(R_SHADOW)
            if what == 'order':
                struct.pack_into('<I', m, rec + (12 if version >= 4 else 16),
                                 0)
            elif what == 'count':
                off = bf.xt_off + 56 if version >= 4 else rec + 2
                cnt, = struct.unpack_from('<H', m, off)
                struct.pack_into('<H', m, off, cnt + 1)
            else:
                struct.pack_into('<I', m, bf.attr_off, 0)
            look('clone, ' + what, d, 'Fileset "copy": ' + want % n.tag[0])


def tag_directory(t):
    """The number of its pages is lost, and its map goes on over the rest of a
    large volume.  To look at all of that once is fast, but not for each tag."""
    d = Case(t.tmp, 'tags').domain(1024, version=4)
    s = FileSet(d, 'set')
    small_and_large(s)
    d.finish()
    m, off = s.dirbf.pg(0)
    struct.pack_into('<I', m, off + 20, 0)      # unInitPg
    off = s.dirbf.xt_off + 60
    page, blk, end, term = struct.unpack_from('<4I', m, off)
    assert (page, term) == (0, TERM) and end > 0
    struct.pack_into('<I', m, off + 8, (len(m) // 512 - blk) // 16)
    start = time.monotonic()
    rc, log = t.run(d.vols[0].path)
    if rc != 4 or time.monotonic() - start > 60:
        fail('long tag directory: exit status', rc, log)


def random_damage(t, seed, runs):
    rnd = random.Random(seed)
    found = 0
    good = {}
    for vols in t.vols():
        if len(vols) == 1 and os.path.getsize(vols[0]) <= 64 << 20:
            with open(vols[0], 'rb') as f:
                data = f.read()
            # Pages with something in them, but not those of large files
            good[vols[0]] = data, [
                p for p in range(2 * PG, len(data) - PG + 1, PG)
                if 0 < PG - data.count(0, p, p + PG) < 6000 and
                data[p + 4:p + 8] != b'\3\0\0\0']     # not the log
    for i in range(runs):
        vol = rnd.choice(sorted(good))
        data, pages = good[vol]
        data = bytearray(data)
        for _ in range(rnd.choice((1, 1, 2, 5, 20))):
            at = rnd.choice(pages) + rnd.randrange(PG // 4) * 4
            if rnd.random() < 0.1:
                data[at:at + 512] = bytes(len(data[at:at + 512]))
            else:
                data[at:at + 4] = struct.pack('<I', rnd.choice((
                    0, 1, 0xffffffff, 0x7fffffff, rnd.getrandbits(32),
                    rnd.getrandbits(9), 1 << rnd.randrange(32) ^
                    struct.unpack_from('<I', data, at)[0])))
        rc, log = t.check(bytes(data))
        found += rc != 0
        if rc not in (0, 4, 8) or 'Sanitizer' in log or \
                'runtime error' in log:
            fail('run', i, os.path.basename(vol), 'exit status', rc,
                 log[-2000:])
    print('%d of %d volumes with random damage are not clean' %
          (found, runs))


def main(argv):
    if len(argv) < 3:
        sys.exit(__doc__)
    seed = int(argv[3]) if len(argv) > 3 else 1
    runs = int(argv[4]) if len(argv) > 4 else 200
    t = Test(argv[1], argv[2])
    try:
        healthy(t)
        damaged(t)
        special(t)
        structures(t)
        tag_directory(t)
        random_damage(t, seed, runs)
    finally:
        shutil.rmtree(t.tmp)
    print('FAILED: %d' % nfail if nfail else 'PASS')
    return nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
