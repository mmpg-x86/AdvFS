#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Make test images in the original Tru64 layout, each with a listing.
"""Usage: mktru64.py [-l] directory [case ...]

Writes for each case:
  CASE.img or CASE.1.img, CASE.2.img ...  the volumes in order
  CASE.SET.list    path|type|mode|uid|gid|size|nlink|mtime|rdev or
                   target|md5, sorted
  CASE.SET.xattr   path: name=0xhex, sorted, if there are any
"""

import os
import stat
import sys

from tru64fs import (M_BMT, M_RBMT, PG, R_DEL_LIST, SET_ROOT, VD_MOUNTED,
                     Domain, FileSet, Mcell, mcid, rsvd_tag)

MB = 2048				# blocks


class Case:
    def __init__(self, outdir, name):
        self.base = os.path.join(outdir, name)
        self.dom = None

    def domain(self, mb=64, nvols=1, **kw):
        names = [self.base + '.img'] if nvols == 1 else \
            ['%s.%d.img' % (self.base, i + 1) for i in range(nvols)]
        self.dom = Domain(names, mb * MB, **kw)
        return self.dom

    def lists(self, suffix=''):
        for s in self.dom.sets:
            files, attrs = s.listing()
            for ext, lines in (('list', files), ('xattr', attrs)):
                if lines:
                    with open('%s.%s%s.%s' % (self.base, s.name, suffix,
                                              ext), 'w') as f:
                        f.write('\n'.join(lines) + '\n')


def small_and_large(s):
    s.file('/empty', 0)
    s.file('/one', 1, 0o600, 100, 15)
    s.mkdir('/dir', 0o750, 100, 15)
    s.file('/dir/page', PG, 0o444, 100, 15)
    s.file('/dir/page+1', PG + 1)
    s.file('/dir/two', 2 * PG, 0o4755)
    # the tail stays in a page: over 7 KB, and under 5 percent
    s.file('/dir/7169', 7169)
    s.file('/dir/200k+100', 200 * 1024 + 100)
    s.mkdir('/dir/sub', 0o1777)
    s.file('/dir/sub/large', 6 * 1024 * 1024 + 4321, 0o640, 3, 4)


def basic(c, **kw):
    s = FileSet(c.domain(**kw), 'basic')
    small_and_large(s)
    c.dom.finish()


def fill_frags(c, **kw):
    s = FileSet(c.domain(**kw), 'frags')
    for k in range(1, 8):
        s.mkdir('/%dk' % k)
        for i in range(140 // k if k > 1 else 130):
            s.file('/%dk/f%03d' % (k, i), k * 1024 - i % 1000)
        s.file('/%dk/exact' % k, k * 1024)
        s.file('/%dk/behind-pages' % k, 3 * PG + k * 1024 - 5)
    # freed slots go to the head of the list and are used again
    for i in (3, 5, 77):
        s.unlink('/1k/f%03d' % i)
    s.unlink('/7k/f000')
    s.file('/1k/again', 1000)
    s.file('/7k/again', 7000)
    return s


def frags(c, **kw):
    """Every frag size, enough of them to cross pages and groups."""
    fill_frags(c, **kw)
    c.dom.finish()


def sparse(c, **kw):
    s = FileSet(c.domain(**kw), 'sparse')
    s.file('/hole-first', 5 * PG, holes=[(0, 3)])
    s.file('/hole-middle', 20 * PG + 77, holes=[(4, 15)])
    s.file('/hole-every-other', 200 * PG,
           holes=[(i, i + 1) for i in range(1, 200, 2)])
    n = s.make('/hole-last', stat.S_IFREG | 0o644)
    s.fill(n, b'x' * PG)
    n.size = 100 * PG + 1
    s.put_stat(n)
    n = s.make('/only-hole', stat.S_IFREG | 0o644)
    n.size = 1 << 33
    s.put_stat(n)
    c.dom.finish()


def extents(c, **kw):
    """Two files that grow in turns, so each page is an extent."""
    s = FileSet(c.domain(**kw), 'extents')
    for name, count in (('few', 3), ('31', 31), ('32', 32), ('33', 33),
                        ('63', 63), ('many', 400)):
        a = s.make('/' + name + '-a', stat.S_IFREG | 0o644)
        b = s.make('/' + name + '-b', stat.S_IFREG | 0o644)
        for p in range(count):
            for n in (a, b):
                n.bf.add_stg(p, 1)
                n.bf.write(p, (b'%s page %d ' % (name.encode(), p)) * 300)
        for n in (a, b):
            n.size = count * PG
            s.put_stat(n)
    c.dom.finish()


def dirs(c, count=1500, **kw):
    s = FileSet(c.domain(**kw), 'dirs')
    s.mkdir('/names')
    for k in (1, 2, 3, 4, 5, 7, 8, 100, 254, 255):
        s.file('/names/' + 'n' * k, k)
    s.file('/names/gr\u00fc\u00dfe', 5)
    s.mkdir('/two-pages')
    for i in range(420):
        s.mknod('/two-pages/entry-%d' % i, stat.S_IFIFO | 0o600)
    s.mkdir('/many')
    keep = s.file('/many/target', 10)
    for i in range(count):
        s.hardlink('/many/%s-%d' % ('link' * (i % 9), i), keep)
    s.mkdir('/removed')
    for i in range(60):
        s.file('/removed/file%02d' % i, 0)
    for i in list(range(0, 60, 7)) + [8, 9, 59, 58]:
        s.unlink('/removed/file%02d' % i)
    s.file('/removed/a-longer-name-after-the-others', 3)
    s.mkdir('/holes')
    for i in range(900):
        s.hardlink('/holes/entry-%03d' % i, keep)
    for i in range(200, 700):
        s.unlink('/holes/entry-%03d' % i)
    p = ''
    for i in range(40):
        p += '/deep%d' % i
        s.mkdir(p)
    s.file(p + '/end', 100)
    c.dom.finish()


def special(c, **kw):
    s = FileSet(c.domain(**kw), 'special')
    s.symlink('/short', 'dir/target')
    s.symlink('/259', 'a' * 259)
    s.symlink('/260', 'b' * 260)
    s.symlink('/261', 'c' * 261, 100, 15)
    s.symlink('/1023', '/' + 'd' * 1022)
    s.mknod('/block', stat.S_IFBLK | 0o600, 19, 65536 + 3)
    s.mknod('/char', stat.S_IFCHR | 0o666, 8, 2)
    s.mknod('/fifo', stat.S_IFIFO | 0o644)
    s.mknod('/socket', stat.S_IFSOCK | 0o755, 0, 0, 7, 8)
    n = s.file('/links', 5000)
    s.mkdir('/d')
    s.hardlink('/d/links2', n)
    s.hardlink('/d/links3', n)
    c.dom.finish()


def proplists(c, **kw):
    s = FileSet(c.domain(**kw), 'proplists')
    n = s.file('/small', 100)
    s.setxattr(n, 'a', b'1')
    s.setxattr(n, 'empty', b'')
    s.setxattr(n, 'eight-by', b'12345678')
    n = s.file('/limit', 100)
    s.setxattr(n, 'name-15-letters', b'x' * 112)	# 16 + 112
    s.setxattr(n, 'name-15-letterz', b'y' * 113)	# large
    n = s.file('/large', 9000)
    s.setxattr(n, 'one-cell', bytes(range(200)))
    s.setxattr(n, 'cells', bytes(i * 7 & 255 for i in range(1200)))
    s.setxattr(n, 'n' * 254, b'z' * 1288)
    n = s.file('/many', 10)
    for i in range(25):
        s.setxattr(n, 'attr%d' % i, b'v' * (i * 13))
    n = s.mkdir('/dir')
    s.setxattr(n, 'on-dir', b'value of a directory')
    # Only the name of the property is known, not what is in it
    s.setxattr(n, 'DEC_ACL_DEF_DIR', b'?')
    s.setxattr(n, 'DEC_ACL_ACC', b'?')
    c.dom.finish()


def sets(c, **kw):
    c.domain(**kw)
    a = FileSet(c.dom, 'first')
    b = FileSet(c.dom, 'second')
    # in turns, so that the mcells of both are in the same pages
    for i in range(30):
        a.file('/a%d' % i, i * 777)
        b.file('/b%d' % i, i * 555)
    small_and_large(b)
    c.dom.finish()


def tags(c, **kw):
    """More than one page of tags, freed tags, a BMT that has grown."""
    s = FileSet(c.domain(**kw), 'tags')
    for d in range(12):
        s.mkdir('/%d' % d)
        for i in range(200):
            s.file('/%d/%d' % (d, i), i % 3)
    for i in range(0, 200, 3):
        s.unlink('/4/%d' % i)
    for i in range(30):
        s.file('/new%d' % i, 20)
    c.dom.finish()


def volumes(c, **kw):
    c.domain(nvols=2, **kw)
    v1, v2 = c.dom.vols
    s = FileSet(c.dom, 'volumes')
    small_and_large(s)
    s.file('/on2', 5 * PG + 100, vol=v2)
    s.file('/begins1', 12 * PG, chunk=2, vol=v1, vols=[v1, v2])
    s.file('/begins2', 12 * PG, chunk=2, vol=v1, vols=[v2, v1])
    s.file('/mixed', 90 * PG, chunk=1, vol=v2, vols=[v2, v2, v1])
    s.file('/sparse2', 9 * PG, vol=v1, vols=[v2], holes=[(0, 2), (4, 6)])
    s.mkdir('/dir2', vol=v2)
    s.place = v2
    for i in range(50):
        s.file('/dir2/f%d' % i, i * 1000)
    t = FileSet(c.dom, 'second', v2)
    small_and_large(t)
    c.dom.finish()


def many_volumes(c, **kw):
    """Four volumes, files with storage on all of them"""
    c.domain(nvols=4, **kw)
    vols = c.dom.vols
    s = FileSet(c.dom, 'volumes')
    small_and_large(s)
    for i in range(24):
        turn = vols[i % 4:] + vols[:i % 4]
        s.file('/turns%d' % i, (i * 5 + 1) * PG, chunk=1 + i % 3,
               vol=vols[i % 3], vols=turn)
    for k, v in enumerate(vols):
        s.mkdir('/dir%d' % k, vol=v)
        s.place = v
        for i in range(60):
            s.file('/dir%d/f%d' % (k, i), i * 900)
    c.dom.finish()


def clone(c, **kw):
    s = FileSet(c.domain(**kw), 'orig')
    small_and_large(s)
    s.file('/holes', 20 * PG, holes=[(2, 10)])
    s.file('/append', 3 * PG)
    s.file('/tail', PG + 3000)
    s.file('/attr', 10)
    n = s.file('/xattr', 10)
    s.setxattr(n, 'before', b'the clone' * 60)
    s.mkdir('/ls')
    for i in range(300):
        s.hardlink('/ls/%d' % i, n)
    s.make_clone('clone')
    n = s.lookup('/dir/sub/large')
    for p in (0, 5, 6, 700):
        n.bf.write(p, b'changed after the clone ' * 341)
    n = s.lookup('/holes')
    n.bf.fill_hole(4, 2)
    n.bf.write(4, b'was a hole ' * 700)
    n.bf.write(5, b'was a hole too ' * 500)
    n = s.lookup('/append')
    n.bf.add_stg(3, 2)
    n.bf.write(3, b'behind the clone ' * 400)
    n.size = 5 * PG
    s.put_stat(n)
    n = s.lookup('/attr')
    n.mode = stat.S_IFREG | 0o600
    n.uid = 42
    s.put_stat(n)
    n = s.lookup('/tail')
    s.frag_write(n.frag[0], b'the frag changed' * 20)
    s.setxattr(s.lookup('/xattr'), 'after', b'only in the original')
    for i in range(20):
        s.file('/later%d' % i, i * 400)
    c.dom.finish()


def cut_clone(c, damage=None, **kw):
    """The machine stopped while the original got shorter.  The clone gets the
    pages when Tru64 mounts the domain.  Until then it lacks those of /cut and
    /cut2, and all others are to be read as before."""
    c.domain(**kw).leftovers = True
    s = FileSet(c.dom, 'orig')
    small_and_large(s)
    for name in '/cut', '/cut2', '/changed':
        s.file(name, 20 * PG)
    cl = s.make_clone('clone')
    s.lookup('/changed').bf.write(5, b'changed after the clone ' * 341)
    for name, pages in ('/cut', 4), ('/cut2', 0):
        n = s.lookup(name)
        n.bf.write(1, b'changed after the clone ' * 341)
        n.bf.cut(pages)
        n.size = pages * PG
        s.put_stat(n)
    if damage == 'id':
        cl.clone_id = 0
        cl.put_attr()
    elif damage == 'orig':
        cl.orig = None
        cl.put_attr()
        cl.orig = s
    elif damage == 'list':
        vol = s.lookup('/cut').bf.vol
        cell = Mcell(vol, mcid(0 if c.dom.version >= 4 else 1, 0))
        vol.mm[cell.find(R_DEL_LIST)[0] + 3] = 0x7f
    c.dom.finish()


def stripe_clone(c, **kw):
    """The same with files that are striped, and more that can happen: a file
    that got two times shorter, and new pages in the original where the clone
    had others, or a hole."""
    c.domain(**kw).leftovers = True
    s = FileSet(c.dom, 'orig')
    small_and_large(s)
    files = (('/cut', (4, 8)), ('/cut2', (3, 8)), ('/once', (4, 8)),
             ('/twice', None), ('/twice2', (2, 8)), ('/grown', None),
             ('/hole', None), ('/stripe-hole', (2, 8)), ('/whole', (2, 8)))
    for name, stripes in files:
        holes = [(40, 50)] if 'hole' in name else []
        n = s.file(name, 64 * PG + 300, holes=holes)
        n.bf.stripes = stripes
    cl = s.make_clone('clone')
    s.lookup('/twice').bf.cut(50)
    s.lookup('/twice2').bf.cut(50)
    s.lookup('/whole').bf.write(5, b'changed after the clone ' * 341)
    # Tru64 compares pages of a stripe with the number of those of the file
    whole = cl.files[s.lookup('/whole').tag]
    whole.perm.update(range(whole.max_clone_pgs, whole.max_clone_pgs + 9))
    whole.npages = whole.max_clone_pgs + 9
    for name, pages in (('/cut', 32), ('/cut2', 0), ('/once', 63),
                        ('/twice', 20), ('/twice2', 20), ('/grown', 20),
                        ('/hole', 32), ('/stripe-hole', 32)):
        n = s.lookup(name)
        n.bf.write(1, b'changed after the clone ' * 341)
        n.bf.cut(pages)
        if name in ('/grown', '/hole', '/stripe-hole'):
            n.bf.regrow(pages, b'new in the original ' * 9000)
        n.size = n.bf.npages * PG
        s.put_stat(n)
    c.dom.finish()


def dirtylog(c, **kw):
    """The last changes are only in the log; not dismounted."""
    s = FileSet(c.domain(**kw), 'dirty')
    small_and_large(s)
    v = c.dom.vols[0]
    bmt = M_BMT if c.dom.version >= 4 else M_RBMT
    for _ in range(4):
        c.dom.log_done()
    c.dom.finish(VD_MOUNTED, False)
    c.lists('.norecovery')
    first = len(c.dom.log_recs)
    changes = (('/one', 0o755, 7), ('/dir', 0o700, 8),
               ('/dir/sub/large', 0o400, 9))
    undo = []
    for path, mode, uid in changes:
        n = s.lookup(path)
        cell, o, ln = n.bf.find_rec(255)
        pg = cell.mc >> 5
        base = v.bmt_off(pg)
        old = v.mm[o:o + ln]
        n.mode = stat.S_IFMT(n.mode) | mode
        n.uid = uid
        s.put_stat(n)
        # mode, uid and gid in one record, as RBF_PIN_FIELD() would
        c.dom.log_done([(SET_ROOT, rsvd_tag(1, bmt), pg,
                         [(o + 8 - base, v.mm[o + 8:o + 20])])], agent=109)
        undo.append((o, old))
    for o, old in undo:
        v.mm[o:o + len(old)] = old
    c.dom.write_log(first)


def fraglog(c, **kw):
    """The ends of two files were written again. The volume has the old ones, and
    only the log the new ones. Not dismounted."""
    s = FileSet(c.domain(**kw), 'frags')
    s.file('/small', 3 * 1024)
    s.file('/behind-pages', 2 * PG + 5 * 1024)
    s.file('/other', 3 * 1024)
    c.dom.log_done()
    c.dom.finish(VD_MOUNTED, False)
    c.lists('.norecovery')
    first = len(c.dom.log_recs)
    before = []
    for path, size in ('/small', 3 * 1024), ('/behind-pages', 5 * 1024):
        at = s.lookup(path).frag[0] * 1024
        new = (b'only the log has this in %-22s\n' % path.encode()) * 128
        for o in range(at, at + size, 1024):
            m, po = s.fragbf.pin(o // PG)
            po += o % PG
            before.append((m, po, m[po:po + 1024]))
            m[po:po + 1024] = new[o - at:o - at + 1024]
            c.dom.log_done([(s.tag, s.frag_tag, o // PG,
                             [(o % PG, m[po:po + 1024])])])
    c.dom.write_log(first)

    def old():
        for m, po, b in before:
            m[po:po + 1024] = b
    return old


def raised(c, first=3, **kw):
    """Raised from version 2 to 3: only page 0 of each BMT has the new number.
    With first=2 the volume was never raised."""
    tags(c, **kw)
    for v in c.dom.vols:
        v.set_page_versions(2)
        v.set_page_versions(first, [0])


def old_frags(c, **kw):
    """The frags of version 2 in all sizes, some of them freed again."""
    frags(c, **kw)
    for v in c.dom.vols:
        v.set_page_versions(2)


def old_clone(c, **kw):
    """A clone whose original got more frags after it was made, so pages of the
    old groups are in both, and the frag file of the clone has gaps."""
    s = fill_frags(c, **kw)
    s.make_clone('clone')
    for k in range(1, 8):
        s.file('/%dk/later' % k, k * 1024 - 10)
    c.dom.finish()
    for v in c.dom.vols:
        v.set_page_versions(2)


def raised_frags(c, **kw):
    """Old frag groups, and new ones that were made after the raise to 3."""
    s = fill_frags(c, **kw)
    s.frag_version = 1
    for i in range(150):
        s.file('/2k/new%03d' % i, 2000 - i)
    s.unlink('/3k/f001')
    s.file('/3k/new', 3000)
    c.dom.finish()
    for v in c.dom.vols:
        v.set_page_versions(2)
        v.set_page_versions(3, [0])


def small_frags(c, new=False, **kw):
    """The same with less in it, for tests/old-volumes."""
    s = FileSet(c.domain(**kw), 'frags')
    s.text = True
    for k in range(1, 8):
        s.mkdir('/%dk' % k)
        for i in range(140 if k == 1 else 25):
            s.file('/%dk/f%03d' % (k, i), k * 1024 - i % 1000)
        s.file('/%dk/behind-pages' % k, 3 * PG + k * 1024 - 5)
        for i in range(0, 25, 4):
            s.unlink('/%dk/f%03d' % (k, i))
    s.file('/1k/again', 1000)
    s.file('/7k/again', 7000)
    if new:
        s.frag_version = 1
        for i in range(140):
            s.file('/2k/new%03d' % i, 2000 - i)
    c.dom.finish()
    for v in c.dom.vols:
        v.set_page_versions(2)
        v.set_page_versions(3 if new else 2, [0])


def half_raised(c, **kw):
    """Two volumes, of which only one was raised"""
    volumes(c, **kw)
    for v in c.dom.vols:
        v.set_page_versions(2)
    c.dom.vols[0].set_page_versions(3, [0])


CASES = {}
for f in (basic, frags, sparse, extents, dirs, special, proplists, sets,
          tags, volumes, clone, dirtylog):
    CASES['v4-' + f.__name__] = (f, {})
    CASES['v3-' + f.__name__] = (f, {'version': 3})
CASES['v3-raised'] = (raised, {'version': 3})
CASES['v2-tags'] = (raised, {'version': 3, 'first': 2})
CASES['v2-small'] = (small_frags, {'version': 3, 'frag_version': 0})
CASES['v3-raised-small'] = (small_frags, {'version': 3, 'frag_version': 0,
                                          'new': True})
CASES['v3-half-raised'] = (half_raised, {'version': 3, 'frag_version': 0})
CASES['v2-frags'] = (old_frags, {'version': 3, 'frag_version': 0})
CASES['v2-clone'] = (old_clone, {'version': 3, 'frag_version': 0})
CASES['v3-raised-frags'] = (raised_frags, {'version': 3, 'frag_version': 0})

# These are only made if they are named. Most of them take long, and the clones
# that were cut are not complete.
LARGE = {'v4-fraglog': (fraglog, {})}
for v, kw in ('v4-', {}), ('v3-', {'version': 3}):
    LARGE[v + 'cut-clone'] = (cut_clone, kw)
    LARGE[v + 'stripe-clone'] = (stripe_clone, kw)
    for d in 'id', 'orig', 'list':
        LARGE[v + 'bad-clone-' + d] = (cut_clone, dict(kw, damage=d))
for v, kw in ('v4-', {}), ('v3-', {'version': 3}):
    LARGE[v + 'large-dirs'] = (dirs, dict(kw, count=20000, mb=256))
    LARGE[v + 'many-volumes'] = (many_volumes, kw)


def main():
    args = sys.argv[1:]
    if args[:1] == ['-l']:
        print('\n'.join([*CASES, *LARGE]))
        return 0
    if not args or args[0].startswith('-') or \
            any(a not in CASES and a not in LARGE for a in args[1:]):
        sys.stderr.write(__doc__)
        return 16
    os.makedirs(args[0], exist_ok=True)
    for name in args[1:] or CASES:
        f, kw = CASES.get(name) or LARGE[name]
        c = Case(args[0], name)
        old = f(c, **kw)
        c.lists()
        if callable(old):
            old()       # what the volume has, if that is something else
        c.dom.close()
        print(name)
    return 0


if __name__ == '__main__':
    sys.exit(main())
