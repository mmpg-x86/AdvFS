#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Compare new volumes of mkfs_advfs -T with those that tru64fs.py makes.
"""Usage: test-mkfs.py mkfs_advfs fsck_advfs"""

import mmap
import os
import struct
import subprocess
import sys
import tempfile

from tru64fs import BLK, MCELL, MR0, PG, Domain, FileSet

MB = 1024 * 1024
ID_OFF = 32 * BLK + 16 + 6 * MCELL + MR0 + 4	# mount id in the RBMT


class Empty(Domain):
    """All times are the one of the domain."""

    def tick(self):
        return self.id[0], self.id[1] * 1000


class Test:
    def __init__(self, mkfs, fsck, tmp):
        self.mkfs, self.fsck = os.path.abspath(mkfs), os.path.abspath(fsck)
        self.img = os.path.join(tmp, 'new.img')
        self.ref = os.path.join(tmp, 'ref.img')
        self.tmp = tmp
        self.nfail = 0

    def check(self, good, *what):
        if not good:
            self.nfail += 1
            print('FAIL', *what)

    def run(self, *args):
        """The exit status and what the program said"""
        p = subprocess.run(args, stdin=subprocess.DEVNULL, text=True,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.check(p.returncode >= 0 and 'Sanitizer' not in p.stdout,
                   *args, p.stdout)
        return p.returncode, p.stdout

    def make(self, *args):
        return self.run(self.mkfs, '-T', *args, self.img)

    def refused(self, what, *args):
        rc, out = self.make(*args)
        self.check(rc == 1 and what in out, args, rc, out)

    def compare(self, size, name, log_pages):
        """Whether the volume is the one that Tru64 would have made"""
        with open(self.img, 'rb') as f:
            f.seek(ID_OFF)
            ident = struct.unpack('<2i', f.read(8))
        dom = Empty([self.ref], size // BLK, id_=ident, mount=ident,
                    now=ident[0], log_pages=log_pages, no_frags=True)
        FileSet(dom, name)
        dom.finish(log=False)
        dom.close()
        same = os.path.getsize(self.img) == os.path.getsize(self.ref)
        with open(self.img, 'rb') as a, open(self.ref, 'rb') as b:
            ma = mmap.mmap(a.fileno(), 0, prot=mmap.PROT_READ)
            mb = mmap.mmap(b.fileno(), 0, prot=mmap.PROT_READ)
            for off in range(0, size, PG) if same else ():
                x, y = ma[off:off + PG], mb[off:off + PG]
                if x != y:
                    n = next(i for i in range(PG) if x[i] != y[i])
                    print('page', off // PG, 'differs from byte', n)
                    same = False
                    break
            ma.close()
            mb.close()
        self.check(same, size, 'is not as tru64fs.py makes it')

    def volume(self, size, name='default', log_pages=512):
        if os.path.exists(self.img):
            os.unlink(self.img)
        args = ['-s', str(size)]
        if name != 'default':
            args += ['-f', name]
        if log_pages != 512:
            args += ['-l', str(log_pages * PG)]
        rc, out = self.make(*args)
        self.check(rc == 0, size, rc, out)
        if rc != 0:
            return
        self.compare(size, name, log_pages)
        files = tempfile.mkdtemp(dir=self.tmp)
        rc, out = self.run(self.fsck, '-S', files, self.img)
        self.check(rc == 0 and ' 0 problems' in out, size, rc, out)


    def bitmap(self, gb):
        """Each page of the storage bitmap is wrong.  The repair has to fit into
        one record of the log, or nothing is written."""
        rc, out = self.make('-F', '-s', '%dg' % gb)
        self.check(rc == 0, gb, 'GB', rc, out)
        dom = Empty([self.ref], gb * 1024 * MB // BLK, no_frags=True)
        at, n = dom.vols[0].sbm * BLK, gb * 2
        dom.close()
        with open(self.img, 'r+b') as f:
            f.seek(at)
            good = f.read(n * PG)
            bad = good
            for i in range(0, (n - 1) * PG, PG):
                bad = bad[:i + 4] + b'\xff' * (PG - 4) + bad[i + PG:]
        for mode in '-p', '-y':
            with open(self.img, 'r+b') as f:
                f.seek(at)
                f.write(bad)
            rc, out = self.run(self.fsck, mode, self.img)
            with open(self.img, 'rb') as f:
                f.seek(at)
                now = f.read(n * PG)
            if gb > 16:
                self.check(rc == 4 and 'more repairs than' in out and
                           now == bad, gb, 'GB', mode, rc, out)
            else:
                self.check(rc == 1 and now == good, gb, 'GB', mode, rc, out)


def main(argv):
    if len(argv) != 3:
        print(__doc__)
        return 2
    with tempfile.TemporaryDirectory(dir=os.environ.get('TMPDIR')) as tmp:
        t = Test(argv[1], argv[2], tmp)
        for mb in (16, 64, 100, 1000, 5000):
            t.volume(mb * MB)
        t.volume(64 * MB + 3 * PG, 'x' * 31)
        t.volume(256 * MB, 'log', 4096)

        t.refused('multiple of 4', '-F', '-s', '64m', '-l', str(514 * PG))
        t.refused('512 to 65532', '-F', '-s', '64m', '-l', '2m')
        t.refused('512 to 65532', '-F', '-s', '9g', '-l', '512m')
        t.refused('too large', '-F', '-s', '2t')
        t.refused('an AdvFS volume of Tru64 UNIX')
        # The smallest one, and one page less
        rc, out = t.make('-F', '-s', '4m')
        t.check(rc == 1 and '(min ' in out, rc, out)
        least = int(out.split('(min ')[1].split()[0])
        t.refused('(min %d pages)' % least, '-F', '-s',
                  str((least - 1) * PG))
        rc, out = t.make('-F', '-s', str(least * PG))
        t.check(rc == 0, 'smallest', rc, out)
        # No larger one has too little room for the log
        for log, first in (('4m', least), ('8m', 2 * least)):
            for pgs in range(first, first + 12):
                rc, out = t.make('-F', '-s', str(pgs * PG), '-l', log)
                t.check(rc == 0 and os.path.getsize(t.img) == pgs * PG,
                        pgs, 'pages', rc, out)

        t.bitmap(10)
        t.bitmap(20)

        # From one layout to the other
        for args in ((), ('-T',)):
            rc, out = t.run(t.mkfs, '-F', '-s', '64m', *args, t.img)
            t.check(rc == 0, args, rc, out)
            rc, out = t.run(t.fsck, '-n', t.img)
            t.check(rc == 0 and 'CLEAN' in out, args, 'fsck -n', rc, out)
            if not args:
                t.refused('has an AdvFS volume on it')
    print('FAILED: %d' % t.nfail if t.nfail else 'PASS')
    return 1 if t.nfail else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
