#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# fsck_advfs -y must repair wrong names, link counts and ways up of directories
# on a volume made by Tru64 UNIX, and lose no file.  Wherever the power fails, the
# next run must come to the same result.  -p must write nothing.
"""Usage: test-names.py fsck_trace image-directory [seed [runs]]"""

import importlib
import os
import random
import re
import struct
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

from mktru64 import Case                                        # noqa: E402
from tru64fs import (BLK, PG, VD_DISMOUNTED, FileSet,           # noqa: E402
                     records)

repair = importlib.import_module('test-repair')
fail, states, CHECK = repair.fail, repair.states, repair.CHECK

R_ATTR, R_FS_STAT = 2, 255
R_DIR_INDEX = 249
MODE, SIZE, DIR_TAG, NLINK = 8, 24, 60, 76      # in the attributes


class Entry:
    def __init__(self, at, num, size, name):
        self.at, self.num, self.size, self.name = at, num, size, name
        self.seq_at = at + 8 + (len(name) & ~3) + 4 + 4     # also the number


class Dir:
    def __init__(self, path, tag, pages, ents):
        self.path, self.tag, self.pages, self.ents = path, tag, pages, ents


class Names:
    """A volume with directories, and where their entries are"""

    def __init__(self, tmp, version, big=False):
        self.name = 'version %d' % version
        d = Case(tmp, 'names%d%d' % (version, big)).domain(version=version)
        s = FileSet(d, 'set')
        for i in range(12):
            s.mkdir('/d%d' % i)
            s.mkdir('/d%d/sub' % i)
            s.mkdir('/d%d/sub/deep' % i)
            for k in range(8):
                s.file('/d%d/f%d' % (i, k), 100 + k * 5000)
            s.symlink('/d%d/sub/link' % i, 'target')
            if i:
                s.hardlink('/d%d/other' % i, s.lookup('/d%d/f1' % (i - 1)))
                s.hardlink('/d%d/g%d' % (i, i), s.lookup('/d%d/f2' % i))
        # One where no free place is left.  #TAG needs more than these two
        s.mkdir('/full')
        for name in 'q0', 'q1', 'p' * 160, *('%0228d' % k for k in range(31)):
            s.file('/full/' + name, 0)
        if big:                 # a directory of three pages
            s.mkdir('/big')
            for i in range(70):
                s.file('/big/%0228d' % i, 300)
        v = d.vols[0]
        self.paths = {}
        self.dirs, self.data = [], []

        def walk(path, n):
            self.paths[path or '/'] = n.tag
            if not n.kids and n.mode >> 12 != 4:
                self.data += [n.bf.pg(p)[1] for p in n.bf.map]
                return
            pages, ents = [], []
            for page in range(n.size // PG):
                m, o = n.bf.pg(page)
                pages.append(o)
                for p, num, size, cnt in s.entries(m, o):
                    if num:
                        ents.append(Entry(o + p, num, size,
                                          bytes(m[o + p + 8:o + p + 8 + cnt])))
            self.dirs.append(Dir(path or '/', n.tag, pages, ents))
            for name, c in n.kids.items():
                walk(path + '/' + name, c)
        d.finish(VD_DISMOUNTED)
        walk('', s.root)
        self.entries = s.entries
        self.state = v.vd_attr_off + 8
        self.log = d.log_blk * BLK, d.log_blk * BLK + d.log_pages * PG
        path = v.path
        d.close()
        with open(path, 'rb') as f:
            self.before = f.read()
        # The mcells of the files, with their records
        self.cells = []
        tags = {t[0] for t in self.paths.values()}
        for kind in R_ATTR, R_FS_STAT:
            self.cells += [(c, o) for c, o in records(self.before, kind)
                           if struct.unpack_from('<I', self.before, c + 8)[0]
                           in tags and struct.unpack_from(
                               '<i', self.before, c + 16)[0] > 0]
        self.stat = {}
        for c, o in records(self.before, R_FS_STAT):
            self.stat[struct.unpack_from('<I', self.before, c + 8)[0]] = o
        # Of what has one name, and more than one
        users = {}
        for x in self.dirs:
            for e in x.ents[2:]:
                users.setdefault(e.num, []).append((x, e))
        isdir = {x.tag[0] for x in self.dirs}
        low = lambda n: n > 5
        self.one = [v[0] for n, v in users.items() if len(v) == 1 and low(n)]
        self.more = [p for n, v in users.items() if len(v) > 1 for p in v]
        self.onedir = [p for p in self.one if p[1].num in isdir]
        self.sub = [x for x in self.dirs if x.tag[0] > 5]

    def rest(self, data):
        """Without the log and what says that there is something in it"""
        data = bytearray(data)
        data[self.log[0]:self.log[1]] = bytes(self.log[1] - self.log[0])
        data[self.state:self.state + 4] = bytes(4)
        return bytes(data)

    def without_names(self, data):
        """All but the directories and what the attributes say about them"""
        data = bytearray(self.rest(data))
        for x in self.dirs:
            for o in x.pages:
                data[o:o + PG] = bytes(PG)
        for o in self.stat.values():
            data[o + NLINK:o + NLINK + 2] = bytes(2)
            data[o + DIR_TAG:o + DIR_TAG + 8] = bytes(8)
        return bytes(data)

    def look(self, data):
        """All names with their tags"""
        return sorted((x.tag[0], bytes(data[o + p + 8:o + p + 8 + cnt]), num)
                      for x in self.dirs for o in x.pages
                      for p, num, size, cnt in self.entries(data, o) if num)

    def hurt_attributes(self, data, rng, kind):
        """One wrong value in what belongs to a file, and where it is"""
        x = rng.choice(self.dirs)
        if rng.randrange(3) == 0:
            x = self.dirs[-1]               # the large one
        num = rng.choice((x.tag[0], rng.choice(list(self.stat))))
        o = self.stat[num]
        bit = 1 << rng.randrange(8)
        if kind == 0:           # the type of the record
            at = o - 2
            val = rng.choice((0, 1, 2, 5, 6, 249, 250, 251, 254,
                              data[at] ^ bit))
        elif kind == 1:         # the kind of file and its mode
            at = o + MODE + rng.randrange(2)
            val = data[at] ^ bit
        elif kind == 2:         # the size
            at = o + SIZE + rng.choice((1, 1, 1, rng.randrange(8)))
            val = rng.choice((data[at] ^ bit, data[at] // 2, 0))
        elif kind == 3:         # its directory, or the number of its links
            at = o + rng.choice((DIR_TAG + rng.randrange(8),
                                 NLINK + rng.randrange(4)))
            val = rng.choice((data[at] ^ bit, 0))
        elif kind == 4:         # anything in the attributes
            at = o - 4 + rng.randrange(96)
            val = rng.choice((data[at] ^ bit, rng.randrange(256)))
        elif kind == 5:         # anything in an mcell
            c, _ = rng.choice(self.cells)
            at = c + rng.randrange(292)
            val = rng.choice((data[at] ^ bit, rng.randrange(256)))
        else:                   # a name
            e = rng.choice(x.ents[:3] + x.ents)
            at = e.at + rng.randrange(min(e.size, 20))
            val = rng.choice((data[at] ^ bit, rng.choice(b'aq0f')))
        data[at] = val
        return at

    ATTR_KINDS = 7

    def hurt(self, data, rng, kind):
        """True: nothing is lost by that"""
        def put(at, *vals, size='I'):
            struct.pack_into('<%d%s' % (len(vals), size), data, at, *vals)
        some = rng.getrandbits(31) + 1
        x = rng.choice(self.sub)
        if kind == 0:           # the number of links
            put(rng.choice(list(self.stat.values())) + NLINK,
                rng.choice((0, 1, 2, 3, 99, 65535)), size='H')
        elif kind == 1:         # "."
            e = x.ents[0]
            if rng.randrange(2):
                num = rng.choice((1, 2, 7, some))
                put(e.at, num)
                put(e.seq_at - 4, num)
            elif rng.randrange(2):
                put(e.seq_at, some)
            else:
                data[e.at + 8] = rng.choice(b'abc')
        elif kind == 2:         # ".."
            e = x.ents[1]
            if rng.randrange(2):
                num = rng.choice((1, 2, 7, some))
                put(e.at, num)
                put(e.seq_at - 4, num)
            elif rng.randrange(2):
                put(e.seq_at, some)
            else:
                data[e.at + 9] = rng.choice(b'abc')
        elif kind == 3:         # a directory says that it is somewhere else
            put(self.stat[x.tag[0]] + DIR_TAG + rng.choice((0, 4)),
                rng.choice((0, 1, 2, 7, some)))
        elif kind == 4:         # the sequence number of a name
            _, e = rng.choice(self.one)
            put(e.seq_at, rng.choice((0, 1, some)))
        elif kind == 5:         # the end of a page
            put(rng.choice(x.pages) + PG - 12 + rng.choice((0, 8)), some)
        elif kind == 6:         # no "." or ".."
            put(x.ents[rng.randrange(2)].at, 0)
        elif kind == 7:         # a name that leads nowhere
            x, e = rng.choice(self.more)
            num = rng.choice((4000, some))
            put(e.at, num)
            put(e.seq_at - 4, num)
            return False
        elif kind == 8:         # a second name for a directory
            x, e = rng.choice(self.more)
            y = rng.choice(self.sub)
            put(e.at, y.tag[0])
            put(e.seq_at - 4, *y.tag)
            return False
        elif kind == 9:         # a name twice
            x, e = rng.choice([p for p in self.more if p[0].path != '/' and
                               len(p[1].name) == 2])
            data[e.at + 8:e.at + 10] = b'f%d' % rng.choice((3, 4, 5))
            return False
        elif kind == 10:        # a name that only the root can have
            x, e = rng.choice(self.more)
            put(e.at, 4)
            put(e.seq_at - 4, 4, 0x8001)
            return False
        elif kind == 16:        # a name twice, and no file has another
            x = rng.choice([y for y in self.sub if len(y.ents) > 9])
            e, o = rng.sample([e for y, e in self.one if y is x and
                               len(e.name) == 2], 2)
            data[e.at + 8:e.at + 10] = o.name
            for k in rng.choice(((), (e,), (o,), (e, o))):
                put(self.stat[k.num] + NLINK, 0, size='H')
            return False
        elif kind == 17:        # a directory that is in itself
            x, e = rng.choice([p for p in self.one if p[0].path == '/' and
                               p[1].name != b'full'])
            sub = next(y for y in self.dirs if y.tag[0] == e.num).ents[2]
            deep = next(y for y in self.dirs if y.tag[0] == sub.num).ents[2]
            put(e.at, 0)
            put(deep.at, e.num)
            put(deep.seq_at - 4, *struct.unpack_from('<2I', data,
                                                     e.seq_at - 4))
            return False
        elif kind == 18:        # no room for a new name
            e = next(x for x in self.dirs if x.path == '/full').ents[
                rng.choice((2, 3))]
            put(e.at, 0)
            return False
        elif kind == 19:        # a name three times
            x = rng.choice([y for y in self.sub if len(y.ents) > 9 and
                            y.path != '/full'])
            e = [e for e in x.ents if len(e.name) == 2 and e.name != b'..']
            i = rng.randrange(1, len(e) - 2)
            for o in e[i + 1:i + 3]:
                data[o.at + 8:o.at + 10] = e[i].name
            if rng.randrange(2):
                put(e[rng.choice((i - 1, i))].at, 0)
            return False
        elif kind == 20:        # the first name goes, and ".." before it
            x = rng.choice([y for y in self.sub if len(y.ents) > 9])
            put(x.ents[rng.randrange(2)].at, 0)
            put(x.ents[1].at, 0)
            put(x.ents[2].at, 4000)
            put(x.ents[2].seq_at - 4, 4000)
            return False
        elif kind == 21:        # a wrong sequence number, and no links
            _, e = rng.choice(self.one)
            put(e.seq_at, some)
            put(self.stat[e.num] + NLINK, 0, size='H')
        else:                   # a file that has no name any more
            x, e = rng.choice(self.one)
            if kind >= 14:
                x, e = rng.choice([p for p in self.one if p[0].path == '/'])
                sub = next(y for y in self.dirs if y.tag[0] == e.num).ents[2]
            num = rng.choice((0, 4000, some))
            put(e.at, num)
            put(e.seq_at - 4, num)
            if kind == 12:      # the quota files are only in the root
                e = next(e for y in self.dirs if y.path == '/'
                         for e in y.ents if e.num == 4)
                put(e.at, 0)
            elif kind == 13:    # and nobody knows where it was
                put(self.stat[e.num] + DIR_TAG, rng.choice((0, 1, 7, some)))
            elif kind == 14:    # and one in it has none, too
                put(sub.at, 0)
            elif kind == 15:    # a directory that says that it is in itself
                put(self.stat[e.num] + DIR_TAG, *struct.unpack_from(
                    '<2I', data, sub.seq_at - 4))
            return False
        return True


KINDS = 22


def deleted(out):
    """The files without a link and a name.  Nobody can know whether damage has
    made one or a program had it open when it was deleted."""
    return set(re.findall(r'tag (\d+) was deleted while it was in use', out))


def good(t, what, vol, want, gone=frozenset()):
    """Nothing is left to do, and only names have changed.  want: how it has to
    be, or None.  gone: the files that deleted() gave before"""
    rc, out, _ = t.run('-n', t.img)
    if rc != 0 or not deleted(out) <= gone or \
            out.count('[') != len(deleted(out)):
        fail(what, 'not clean after the repair:', rc, out)
    rc, out, groups = t.run('-y', t.img)
    if rc != 0 or groups != [[]]:
        fail(what, 'a second -y writes something:', rc, out)
    r = subprocess.run([sys.executable, CHECK, t.img], stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT)
    if r.returncode != 0:
        fail(what, 'check.py:', r.stdout.decode(errors='replace'))
    data = t.get()
    if vol.without_names(data) != vol.without_names(vol.before):
        fail(what, 'something else has changed')
    if want is not None and vol.rest(data) != want:
        fail(what, 'it is not as it was before the damage')
    return data


class Indexed:
    """A volume of version 4 with directories that have an index"""

    KINDS = 8

    def __init__(self, tmp):
        d = Case(tmp, 'indexed').domain(version=4)
        s = FileSet(d, 'set')
        for i in range(3):
            s.mkdir('/d%d' % i)
            for k in range(500 + 700 * i):
                s.file('/d%d/a file with the number %d' % (i, k),
                       20000 if k % 100 == 0 else 0)
            # What is in use and has no file could be what this one lacks
            s.file('/d%d/hole' % i, 10 * PG, holes=[(2, 7)])
            s.hardlink('/d%d/other' % i, s.lookup(
                '/d%d/a file with the number 7' % i))
        v = d.vols[0]
        d.finish(VD_DISMOUNTED)
        self.data, self.dirs, self.index = [], [], []
        for n in s.nodes():
            pages = [n.bf.pg(p)[1] for p in sorted(n.bf.map)]
            if n.mode >> 12 == 4:
                self.dirs.append((n.tag, pages))
            else:
                self.data += pages
            if n.index:
                self.index.append([n.index.pg(p)[1]
                                   for p in sorted(n.index.map)])
        self.entries = s.entries
        path = v.path
        d.close()
        with open(path, 'rb') as f:
            self.before = f.read()
        self.refs = [o for _, o in records(self.before, R_DIR_INDEX)]
        self.names = self.look(self.before)
        if len(self.refs) != 3:
            raise SystemExit('%d indexes' % len(self.refs))

    def look(self, data):
        """All names with their tags"""
        return sorted((tag, bytes(data[o + p + 8:o + p + 8 + cnt]), num)
                      for tag, pages in self.dirs for o in pages
                      for p, num, size, cnt in self.entries(data, o) if num)

    def hurt(self, data, rng, kind):
        """Returns how many names are lost by that"""
        some = rng.getrandbits(31) + 1
        ref = rng.choice(self.refs)
        page = rng.choice(rng.choice(self.index))
        if kind == 0:           # a value in the index
            struct.pack_into('<I', data, page + 4 * rng.randrange(60), some)
        elif kind == 1:         # a page of it
            data[page:page + PG] = bytes(PG)
        elif kind == 2:         # no such file
            struct.pack_into('<I', data, ref, rng.choice((0, 7, 9999999)))
        elif kind == 3:         # an older one
            struct.pack_into('<I', data, ref + 4, some)
        elif kind == 4:         # that of another directory
            at = rng.sample(self.refs, 2)
            data[at[0]:at[0] + 8] = data[at[1]:at[1] + 8]
        elif kind == 5:         # the directory has lost it
            size = struct.unpack_from('<H', data, ref - 4)[0]
            size = (size + 3) & ~3
            end = ref - ref % PG + 16
            end += ((ref - end) // 292 + 1) * 292
            data[ref - 4:end] = data[ref - 4 + size:end] + bytes(size)
        else:                   # a name that leads nowhere
            o, p, cnt = rng.choice(
                [(o, p, cnt) for _, pages in self.dirs for o in pages
                 for p, num, _, cnt in self.entries(data, o)
                 if num and cnt > 2 and (kind == 7 or data[
                     o + p + 8:o + p + 8 + cnt].endswith((b'er 7', b'ther')))])
            struct.pack_into('<I', data, o + p, 9999999)
            struct.pack_into('<I', data, o + p + 8 + (cnt & ~3) + 4, 9999999)
            return 1
        return 0


def indexes(t, rng, runs):
    vol = Indexed(t.tmp)
    n = cuts = same = 0
    for i in range(runs):
        data = bytearray(vol.before)
        kind = i % vol.KINDS
        lost = vol.hurt(data, rng, kind)
        what = 'indexes, kind %d, run %d' % (kind, i)
        t.put(data)
        rc, before, _ = t.run('-n', t.img)
        if rc == 0:
            same += 1
            continue
        # A file whose only name is gone gets another one
        gone = lost if 'no name leads' in before else 0
        rc, out, groups = t.run('-p', t.img)
        if rc != 4 or groups != [[]] or 'this needs -y' not in out:
            fail(what, '-p: exit status', rc, out)
        rc, out, groups = t.run('-y', t.img)
        if rc != 1 or 'CLEAN: repaired' not in out:
            fail(what, '-y: exit status', rc, out, '-n says', before)
            continue
        n += 1

        def check(what):
            rc, out, _ = t.run('-n', t.img)
            if rc != 0 or 'CLEAN\n' not in out:
                fail(what, 'not clean after the repair:', rc, out)
            r = subprocess.run([sys.executable, CHECK, t.img],
                               stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT)
            if r.returncode != 0:
                fail(what, 'check.py:', r.stdout.decode(errors='replace'))
            new = t.get()
            left = vol.look(new)
            if len(left) + lost - gone != len(vol.names) or \
                    len(set(left) - set(vol.names)) != gone:
                fail(what, 'names are lost:', len(vol.names), len(left))
            if any(new[o:o + PG] != vol.before[o:o + PG] for o in vol.data):
                fail(what, 'the contents of a file have changed')
        check(what)
        for k, writes in enumerate(states(groups, rng, 6)):
            t.put(repair.patched(bytes(data), writes))
            rc, out, _ = t.run('-y', t.img)
            if rc not in (0, 1):
                fail(what, 'power cut', k, 'exit status', rc, out)
            check('%s, power cut %d' % (what, k))
            cuts += 1
    print('%d volumes with wrong indexes repaired, %d power cuts, %d without '
          'an error' % (n, cuts, same))


def names(t, rng, runs):
    n = cuts = nfailed = 0
    for version in 3, 4:
        vol = Names(t.tmp, version)
        rest = vol.rest(vol.before)
        for i in range(runs // 2):
            data = bytearray(vol.before)
            kinds = [i % KINDS] if i < 4 * KINDS else \
                [rng.randrange(KINDS) for _ in range(rng.choice((1, 2, 3, 6)))]
            lost = [k for k in kinds if not vol.hurt(data, rng, k)]
            data = bytes(data)
            t.put(data)
            what = '%s, %s, run %d' % (vol.name, kinds, i)
            want, before, _ = t.run('-n', t.img)
            if want == 0:
                continue
            gone = deleted(before)
            rc, asked, groups = t.run('-p', t.img)
            if rc != 4 or groups != [[]]:
                fail(what, '-p: exit status', rc, asked)
            rc, out, groups = t.run('-y', t.img)
            if (rc == 1) != ('this needs -y' in asked):
                fail(what, '-p is wrong about -y:', rc, asked)
            # The attributes can be wrong in a file that has to be a directory
            if rc == 4 and groups == [[]] and (len(kinds) > 1 or (
                    kinds[0] in (13, 15) and
                    'which is no directory' in out)):
                continue
            if rc != 1 or 'CLEAN: repaired' not in out:
                fail(what, '-y: exit status', rc, out, '-n says', before)
                continue
            if len(kinds) == 1 and 10 < kinds[0] < 19 and \
                    'without a name the name #TAG' not in out:
                fail(what, 'no file got a name:', out)
            n += 1
            same = rest if not lost and len(kinds) == 1 else None
            done = vol.rest(good(t, what, vol, same, gone))
            if i % 6:
                continue
            if i % 30 == 0:
                nfailed += repair.failures(t, vol, '-y', rest, lambda name:
                                           good(t, what + name, vol, done,
                                                gone), data)
            for k, writes in enumerate(states(groups, rng, 12)):
                t.put(repair.patched(data, writes))
                rc, out, _ = t.run('-y', t.img)
                if rc not in (0, 1):
                    fail(what, 'power cut', k, 'exit status', rc, out)
                good(t, '%s, power cut %d' % (what, k), vol, done, gone)
                cuts += 1
    print('%d volumes with wrong names repaired, %d power cuts, %d failed '
          'writes and flushes' % (n, cuts, nfailed))


def attributes(t, rng, runs):
    """One wrong byte in the attributes of a file must not cost a name or a
    file.  When it is put right after the repair, all has to be as before."""
    n = refused = same = 0
    for version in 3, 4:
        vol = Names(t.tmp, version, True)
        rest, names_before = vol.rest(vol.before), vol.look(vol.before)
        for i in range(runs // 2):
            data = bytearray(vol.before)
            kind = i % vol.ATTR_KINDS
            at = vol.hurt_attributes(data, rng, kind)
            what = '%s, attributes, kind %d, run %d, %d -> %d at %d' % (
                vol.name, kind, i, vol.before[at], data[at], at)
            t.put(bytes(data))
            rc, out, groups = t.run('-y', t.img)
            if rc == 4 and groups == [[]]:
                refused += 1
                continue
            if rc == 0:
                same += 1
                continue
            if rc != 1 or 'CLEAN: repaired' not in out:
                fail(what, '-y: exit status', rc, out)
                continue
            n += 1
            new = bytearray(t.get())
            if kind == 6:       # the file can have another name now
                left = vol.look(new)
                lost = set(names_before) - set(left)
                # Two files with one name: the one that has others loses it
                twice = '" twice.' in out
                if len(lost) > 1 + twice or len(left) < len(names_before) - \
                        ('no name leads' not in out and len(lost) > 0) or \
                        {n for _, _, n in names_before} - \
                        {n for _, _, n in left}:
                    fail(what, 'names are lost:', lost, out)
                if any(new[o:o + PG] != vol.before[o:o + PG]
                       for o in vol.data):
                    fail(what, 'the contents of a file have changed', out)
                r = subprocess.run([sys.executable, CHECK, t.img],
                                   stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT)
                if r.returncode != 0:
                    fail(what, 'check.py:', r.stdout.decode(errors='replace'))
                continue
            if new[at] == data[at]:
                new[at] = vol.before[at]
            # The quotas have followed a wrong owner
            t.put(bytes(new))
            rc, again, _ = t.run('-y', t.img)
            if rc not in (0, 1) or vol.rest(t.get()) != rest:
                fail(what, 'not as before:', rc, out, 'then', again)
    print('%d volumes with wrong attributes repaired, %d refused, %d without '
          'an error' % (n, refused, same))


def main(argv):
    if len(argv) < 3:
        sys.stderr.write(__doc__)
        return 16
    seed = int(argv[3]) if argv[3:] else 1
    runs = int(argv[4]) if argv[4:] else 200
    rng = random.Random(seed)
    with tempfile.TemporaryDirectory(prefix='advfs-names-') as tmp:
        t = repair.Test(argv[1], argv[2], tmp)
        names(t, rng, runs)
        indexes(t, rng, max(runs // 5, Indexed.KINDS))
        attributes(t, rng, runs * 2)
    print('FAIL: %d' % repair.nfail if repair.nfail else 'PASS')
    return repair.nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
