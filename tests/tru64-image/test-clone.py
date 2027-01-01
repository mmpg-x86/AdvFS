#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Clones whose original was in the middle of a truncate when the machine
# stopped.  Their pages are found in the list of deleted files, or the files
# that lack them are named.
"""Usage: test-clone.py fsck_advfs advfs-migrate advfsdb"""

import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile

import mktru64

PG = 8192
MCELL = 292
R_XTNTS, R_ATTR, R_SHADOW, R_DEL_LIST, R_STAT = 1, 2, 6, 14, 255
NOT_COMPLETE = 'not complete: the file is that of a clone'
CUT = ('/cut', '/cut2')
# What cannot be proved: from a damaged list, and where the original has new
# pages
UNSURE = {'bad-clone-list': CUT,
          'stripe-clone': ('/grown', '/hole', '/stripe-hole')}
# The owners are others, because only root can set them
DONE = (0, 4)
nfail = 0


def fail(*what):
    global nfail
    nfail += 1
    if nfail <= 30:
        print('FAIL:', *what)


class Cell:
    """An mcell in an image, with the offsets of its records"""
    def __init__(self, data, off):
        self.off = off
        (self.next, self.vd, _, self.num, self.seq, self.set,
         self.set_seq) = struct.unpack_from('<I2H4I', data, off)
        self.recs = {}
        o = off + 24
        while o + 4 <= off + MCELL:
            size, kind = struct.unpack_from('<HB', data, o)
            if kind == 0 or size < 4 or o + size > off + MCELL:
                break
            self.recs[kind] = o + 4
            o += (size + 3) & ~3

    def word(self, data, kind, at):
        return struct.unpack_from('<I', data, self.recs[kind] + at)[0]


class Image:
    """What the tests change in one of the images"""
    def __init__(self, data, tags):
        self.data = data
        cells = [Cell(data, off) for page in range(2 * PG, len(data), PG)
                 if any(data[page:page + 16])
                 for off in range(page + 16, page + 16 + 28 * MCELL, MCELL)]
        first = [c for c in cells if c.num and c.set in (1, 2) and
                 R_XTNTS in c.recs and R_ATTR in c.recs]
        self.all, self.cells = first, cells
        self.ends = [c for c in first if c.set == 2 and R_STAT not in c.recs]
        self.parts, self.files, self.others = {}, {}, []
        for name in tags:
            mine = [c for c in first if c.set == 2 and c.num == tags[name]]
            part, = [c for c in mine if R_STAT not in c.recs]
            file, = [c for c in mine if R_STAT in c.recs]
            self.parts[name], self.files[name] = part, file
        self.others = [c for c in first if c.set == 1 and R_STAT in c.recs]
        # Its mcell has no tag, unlike data that looks like one
        self.head, = [c.recs[R_DEL_LIST] for c in cells
                      if R_DEL_LIST in c.recs and c.num == 0]

    def mcid(self, cell):
        """Page and number of an mcell, as pointers have them"""
        page = (cell.off - 16) // PG * PG
        num = struct.unpack_from('<I', self.data, page + 12)[0] & 0x7ffffff
        return num << 5 | (cell.off - 16 - page) // MCELL


class Test:
    def __init__(self, fsck, migrate, advfsdb):
        self.tools = [os.path.abspath(p) for p in (fsck, migrate, advfsdb)]
        self.tmp = tempfile.mkdtemp(prefix='advfs-clone-')
        self.out = os.path.join(self.tmp, 'out')

    def remove(self):
        if os.path.isdir(self.out):
            subprocess.run(['chmod', '-R', 'u+rwx', self.out], check=True)
            shutil.rmtree(self.out)

    def run(self, tool, *args):
        r = subprocess.run([self.tools[tool], *args], stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, timeout=300)
        return r.returncode, r.stdout, r.stderr

    def text(self, tool, *args):
        rc, out, err = self.run(tool, *args)
        return rc, (out + err).decode(errors='replace')

    def salvage(self, img):
        self.remove()
        return self.text(0, '-S', self.out, img)

    def listing(self, case, fset):
        """Path -> checksum of the contents"""
        path = os.path.join(self.tmp, '%s.%s.list' % (case, fset))
        with open(path, encoding='utf-8') as f:
            lines = [x.rstrip('\n').split('|') for x in f]
        return {x[0]: x[9] for x in lines if x[1] == 'f'}

    def wrong(self, top, want):
        """The files that have other contents than in the listing"""
        bad = []
        for path, md5 in want.items():
            try:
                with open(top + path, 'rb') as f:
                    if hashlib.md5(f.read()).hexdigest() != md5:
                        bad.append(path)
            except OSError:
                bad.append(path)
        return sorted(bad)


def images(t, v):
    """All are made here, as no other test can use them"""
    for name in ['cut-clone', 'stripe-clone'] + ['bad-clone-' + d for d in
                                 ('id', 'orig', 'list')]:
        case = v + name
        f, kw = mktru64.LARGE[case]
        c = mktru64.Case(t.tmp, case)
        f(c, **kw)
        c.lists()
        c.dom.close()


def whole(t, v):
    """Each page is there, also if the clone or the list is damaged"""
    for name, rc in (('cut-clone', 0), ('stripe-clone', 4),
                     ('bad-clone-id', 4), ('bad-clone-orig', 4),
                     ('bad-clone-list', 4)):
        case = v + name
        img = os.path.join(t.tmp, case + '.img')
        got, log = t.salvage(img)
        if got != rc:
            fail(case, 'exit status', got, log)
        for fset in 'orig', 'clone':
            bad = t.wrong(os.path.join(t.out, fset), t.listing(case, fset))
            if bad:
                fail(case, fset, 'has other contents in', bad, log)
        unsure = UNSURE.get(name, ())
        if log.count(NOT_COMPLETE) != len(unsure) or \
                any('"%s" (tag' % p[1:] not in log for p in unsure):
            fail(case, 'names other files', log)

        # What Tru64 did not clear in the attributes of a part is an error for
        # -n, so this looks at parts in new mcells
        with open(img, 'rb') as f:
            data = bytearray(f.read())
        for c in Image(data, ()).ends:
            at = c.recs[R_ATTR]
            data[at + 4:at + 12] = bytes(8)
            data[at + 16:at + 88] = bytes(72)
        with open(os.path.join(t.tmp, 'x.img'), 'wb') as f:
            f.write(data)
        got, log = t.text(0, '-n', os.path.join(t.tmp, 'x.img'))
        if got != (rc if name != 'stripe-clone' else 0):
            fail(case, '-n: exit status', got, log)
        if name != 'bad-clone-list' and (
                ' ends of files were cut off, but a clone can need their '
                'blocks' not in log or 'deleted files' in log):
            fail(case, '-n says about the list:', log)
        if name == 'bad-clone-orig' and 'frags' in log:
            fail(case, '-n says about the frags:', log)

        t.remove()
        os.mkdir(t.out)
        got, log = t.text(1, '-ai', '-f', 'clone', img, t.out)
        if got not in (DONE if rc == 0 else (4,)):
            fail(case, 'advfs-migrate: exit status', got, log)
        bad = t.wrong(t.out, t.listing(case, 'clone'))
        if bad:
            fail(case, 'advfs-migrate: other contents in', bad, log)

        for path, md5 in t.listing(case, 'clone').items():
            if path not in CUT + unsure + ('/changed', '/once', '/whole'):
                continue
            got, data, _ = t.run(2, '-s', 'clone', img, 'cat', path)
            if (got != 0) != (path in unsure) or \
                    md5 != hashlib.md5(data).hexdigest():
                fail(case, 'advfsdb cat', path, 'exit status', got)


def tags(t, case, paths=CUT):
    img = os.path.join(t.tmp, case + '.img')
    out = t.text(2, '-s', 'clone', img, 'names')[1]
    names = dict(reversed(x.split(None, 1)) for x in out.splitlines())
    return {p: int(names[p]) for p in paths}


def damaged(t, v):
    """A file that lacks pages is named, whatever is damaged"""
    case = v + 'cut-clone'
    with open(os.path.join(t.tmp, case + '.img'), 'rb') as f:
        data = f.read()
    i = Image(data, tags(t, case))
    want = t.listing(case, 'clone')
    img = os.path.join(t.tmp, 'x.img')
    a, b = i.parts['/cut'], i.parts['/cut2']
    if i.mcid(a) != struct.unpack_from('<I', data, i.head)[0]:
        a, b = b, a             # a is the first one in the list
    own = i.files['/cut']
    live = i.others[-1]

    def attr(cell, at, val):
        return cell.recs[R_ATTR] + at, struct.pack('<I', val)

    def link(val):
        return a.recs[R_XTNTS] + 28, struct.pack('<I', val)

    # What is changed, whether the contents are right, and how many are named
    for what, changes, right, named in (
            # As Tru64 makes them in a new mcell, and in one that was in use
            ('new attributes', [(c.recs[R_ATTR] + 4, bytes(8)) for c in (a, b)]
             + [(c.recs[R_ATTR] + 16, bytes(72)) for c in (a, b)], True, 0),
            ('old attributes', [(c.recs[R_ATTR] + 4, b'\x10\0\0\0\x77\x66\0\0')
                                for c in (a, b)] +
             [(c.recs[R_ATTR] + 16, struct.pack('<2I', 7, 99))
              for c in (a, b)], True, 0),
            ('the list ends early', [link(0)], True, 1),
            ('the list goes in a circle', [link(i.mcid(a))], True, 1),
            ('the list goes to a file', [(i.head, struct.pack(
                '<I', i.mcid(live)))], True, 2),
            ('the list is empty', [(i.head, bytes(4))], True, 2),
            ('the state of a part', [attr(a, 0, 2)], False, 1),
            ('a part without clone', [attr(a, 12, 0)], False, 1),
            ('a part of another fileset', [(a.off + 16, b'\1')], False, 1),
            ('a part of no fileset', [(a.off + 16, b'\x55')], False, 1),
            ('a part of another file', [(a.off + 8, b'\x55')], False, 1),
            ('a part of an older file', [(a.off + 12, b'\x55')], False, 1),
            ('a part that is striped', [(a.recs[R_XTNTS], b'\2')], False, 1),
            ('the state of the file', [attr(own, 0, 1)], True, 0),
            ('a file without clone', [attr(own, 12, 0)], False, 1),
            ('a file without pages', [attr(own, 20, 0)], False, 1)):
        new = bytearray(data)
        for at, val in changes:
            new[at:at + len(val)] = val
        with open(img, 'wb') as f:
            f.write(new)
        rc, log = t.salvage(img)
        bad = t.wrong(os.path.join(t.out, 'clone'), want)
        if (right and bad) or not set(bad) <= set(CUT):
            fail(case, what + ': other contents in', bad, log)
        if rc != (4 if named else 0) or \
                log.count(': not complete: the file') != named:
            fail(case, what + ': exit status', rc, log)
        for path in bad:
            if '"%s" (tag' % path[1:] not in log:
                fail(case, what + ':', path, 'is not named', log)


def stripes(t, v):
    """What was cut off from a striped file, and does not say right where its
    pages belong"""
    case = v + 'stripe-clone'
    with open(os.path.join(t.tmp, case + '.img'), 'rb') as f:
        data = f.read()
    want = t.listing(case, 'clone')
    img = os.path.join(t.tmp, 'x.img')
    for a in Image(data, ()).ends:
        if not a.word(data, R_XTNTS, 0):
            continue
        now = a.word(data, R_XTNTS, 12)
        for at, val in ((0, 0), (12, 0), (12, now % 4 + 1), (12, 9),
                        (12, 2**32 - 1), (24, 0), (24, 7), (24, 16)):
            new = bytearray(data)
            struct.pack_into('<I', new, a.recs[R_XTNTS] + at, val)
            with open(img, 'wb') as f:
                f.write(new)
            what = 'tag %d, stripe %d, %d at %d:' % (a.num, now, val, at)
            rc, log = t.salvage(img)
            bad = t.wrong(os.path.join(t.out, 'clone'), want)
            if rc not in (0, 4) or (bad and rc != 4) or len(bad) > 1:
                fail(case, what, 'exit status', rc, bad, log)
            for path in bad:
                if '"%s" (tag' % path[1:] not in log:
                    fail(case, what, path, 'is not named', log)


def whole_file(t, v):
    """What is damaged is the file itself, and not what was cut off"""
    case = v + 'stripe-clone'
    with open(os.path.join(t.tmp, case + '.img'), 'rb') as f:
        data = f.read()
    img = os.path.join(t.tmp, 'x.img')
    num = tags(t, case, ['/whole'])['/whole']
    i = Image(data, ())
    own, = [c for c in i.all if c.num == num and c.set == 2]
    orig, = [c for c in i.all if c.num == num and c.set == 1]
    # The map of the first stripe leads to that of the second one
    lead, = [c for c in i.cells if c.num == num and c.set == 2 and
             R_SHADOW in c.recs and c.vd != 0]
    for what, at, *vals in (
            ('fileset of the clone', own.off + 16, 0x77),
            ('pages in a row in the clone', own.recs[R_XTNTS] + 24, 1),
            ('pages in a row in the original', orig.recs[R_XTNTS] + 24, 1),
            ('volume of the second stripe', lead.off + 4, 0),
            ('second stripe', lead.off, 0, 0)):
        new = bytearray(data)
        struct.pack_into('<%dI' % len(vals), new, at, *vals)
        with open(img, 'wb') as f:
            f.write(new)
        rc, log = t.salvage(img)
        if rc != 4 or '"whole" (tag' not in log:
            fail(case, what + ': /whole is not named', log)


def no_clone(t, v):
    """What was cut off from a striped file without a clone does not say which
    stripe it is.  Its blocks still belong to it."""
    c = mktru64.Case(t.tmp, v + 'stripe-cut')
    s = mktru64.FileSet(c.domain(version=int(v[1])), 'set')
    n = s.file('/cut', 64 * PG)
    n.bf.stripes = (4, 8)
    n.bf.cut(20)
    n.size = n.bf.npages * PG
    s.put_stat(n)
    c.dom.finish()
    c.dom.close()
    got, log = t.text(0, '-n', c.base + '.img')
    if 'no file has' in log or ' deleted files, or ends' not in log:
        fail(v + 'stripe-cut', '-n: exit status', got, log)


def main(argv):
    if len(argv) != 4:
        print(__doc__, file=sys.stderr)
        return 2
    t = Test(*argv[1:])
    try:
        for v in 'v3-', 'v4-':
            images(t, v)
            whole(t, v)
            damaged(t, v)
            stripes(t, v)
            whole_file(t, v)
            no_clone(t, v)
    finally:
        t.remove()
        shutil.rmtree(t.tmp)
    print('FAIL: %d' % nfail if nfail else 'PASS')
    return nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
