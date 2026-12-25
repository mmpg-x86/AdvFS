#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Run the tools on each volume of a collection from make.py, and compare all
# bytes of the volume before and after each run.
"""Usage: run.py directory-of-the-tools collection [-j jobs] [name...]

Without names it takes all volumes.  For each it checks:

- No tool ends with a signal, a message of the sanitizers, or not at all.
- What only reads changes no byte.
- A volume that the tools do not write (of Tru64 UNIX, version 5) never changes.
- Without damage all of our own tools say that all is well (exit status 0), but
  for the copies of files, which need the superuser for owners and devices.
  The first module (9afbe82) has left an error in its own volumes.
- fsck_advfs changes nothing if it says that all is well, but for the replay of
  the journal.
- advfs-replay changes nothing if the journal is clean.
- After fsck_advfs -p or -y says that all is well or repaired (exit status 0 or
  1), -n finds nothing, and the same run again changes nothing."""

import argparse
import collections
import concurrent.futures
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

PG = 8192
TIMEOUT = 300
BAD = re.compile(rb'Sanitizer|runtime error:')

# {v}: the volumes, {o}: -V and the other volumes, {1}: the first one,
# {d}: a new empty directory, {m}: names of new files, one for each volume
READ = (
    'fsck_advfs -n {v}',
    'fsck_advfs -S {d} {v}',
    'advfsdb {o} {1} verify',
    'advfsdb -r {o} {1} verify',
    'advfsdb {o} {1} domain',
    'advfsdb {o} {1} volumes',
    'advfsdb {o} {1} fileset',
    'advfsdb {o} {1} ls -l /',
    'advfsdb {o} {1} names',
    'advfsdb {o} {1} frag',
    'advfsdb {o} {1} orphans',
    'advfsdb {o} {1} log',
    'advfsdb {o} {1} log replay --dry-run',
    'advfsdb {o} {1} export json',
    'advfsdb {o} {1} metadump {m}',
    'advfsdb -r {o} {1} metadump {m}',
    'advfs-replay {o} {1} scan',
    'advfs-replay {o} {1} dump',
    'advfs-replay {o} {1} verify',
    'advfs-replay {o} {1} replay --dry-run',
    'advfs-migrate -l {o} {1}',
    'advfs-migrate -a {o} {1} {d}',
    'advfs-migrate -ai {o} {1} {d}',
    'advfs-vrestore -t {1}',
)
# Tru64 UNIX dumps, and what needs the superuser
NOT_ALL = ('advfs-vrestore', 'advfs-migrate', 'fsck_advfs -S')
WRITE = (
    'fsck_advfs -p {v}',
    'fsck_advfs -y {v}',
    'advfs-replay {o} {1} replay',
)


def changed(old, new):
    """Pages of the file new that are not as in old, or None: its size"""
    if os.path.getsize(old) != os.path.getsize(new):
        return None
    res = []
    with open(old, 'rb') as a, open(new, 'rb') as b:
        at = 0
        while True:
            x, y = a.read(1 << 20), b.read(1 << 20)
            if not x:
                return res
            if x != y:
                res += [(at + o) // PG for o in range(0, len(x), PG)
                        if x[o:o + PG] != y[o:o + PG]]
            at += len(x)


class Volume:
    def __init__(self, tools, name, paths, tmp):
        self.tools, self.name, self.paths = tools, name, paths
        self.tmp = os.path.join(tmp, name)
        self.errors, self.count = [], collections.Counter()
        self.vols = [os.path.join(self.tmp, 'vol%d' % i)
                     for i in range(len(paths))]

    def fail(self, what, log=b''):
        self.errors.append('%s: %s\n%s' % (
            self.name, what, log[-1500:].decode(errors='replace')))

    def fresh(self):
        for old, new in zip(self.paths, self.vols):
            subprocess.run(['cp', '--sparse=always', old, new], check=True)

    def diff(self, old=None):
        """How many pages have changed.  A size that has counts as one."""
        n = 0
        for a, b in zip(old or self.paths, self.vols):
            pages = changed(a, b)
            n += 1 if pages is None else len(pages)
        return n

    def command(self, text):
        """Exit status and output, or None"""
        out = os.path.join(self.tmp, 'out')
        if os.path.exists(out):
            # The copy can have directories without the right to change them
            subprocess.run(['chmod', '-R', 'u+rwx', out], check=True)
            shutil.rmtree(out)
        os.mkdir(out)
        args = []
        for a in text.split():
            args += {
                '{v}': self.vols,
                '{1}': self.vols[:1],
                '{o}': [x for v in self.vols[1:] for x in ('-V', v)],
                '{d}': [out],
                '{m}': [os.path.join(out, 'm%d' % i)
                        for i in range(len(self.vols))],
            }.get(a, [a])
        args[0] = os.path.join(self.tools, args[0])
        try:
            r = subprocess.run(args, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, timeout=TIMEOUT,
                               stdin=subprocess.DEVNULL)
        except subprocess.TimeoutExpired:
            self.fail(text + ': does not end')
            return None, b''
        log = r.stdout[-100000:] + r.stderr
        if r.returncode < 0 or r.returncode > 16 or BAD.search(log):
            self.fail('%s: exit status %d' % (text, r.returncode), log)
        elif 'json' in text and r.returncode == 0:
            try:
                json.loads(r.stdout)
            except ValueError as e:
                self.fail('%s: %s' % (text, e))
        self.count[text, r.returncode] += 1
        return r.returncode, log

    def check(self):
        os.mkdir(self.tmp)
        kept = self.name[0] == 't' or self.name.startswith('v5')
        good = not kept and self.name.endswith(('-clean', '-crash')) and \
            '9afbe82' not in self.name
        self.fresh()
        for text in READ:
            rc, log = self.command(text)
            n = self.diff()
            if n > 0:
                self.fail('%s: exit status %s, changed %d pages' % (
                    text, rc, n), log)
                self.fresh()
            if rc != 0 and good and not text.startswith(NOT_ALL):
                self.fail('%s: exit status %s, without damage' % (text, rc),
                          log)
        for text in WRITE:
            self.fresh()
            rc, log = self.command(text)
            n = self.diff()
            fsck = text.startswith('fsck')
            # A journal that is clean has nothing to replay
            idle = not fsck and self.name.endswith('-clean')
            if n > 0 and (kept or idle or (fsck and rc == 0 and
                                           b'replayed' not in log)):
                self.fail('%s: exit status %s, changed %d pages' % (
                    text, rc, n), log)
            if kept and rc == 0:
                self.fail('%s: exit status 0, and not refused' % text, log)
            if good and rc not in (0, 1):
                self.fail('%s: exit status %s, without damage' % (text, rc),
                          log)
            if not fsck or rc not in (0, 1):
                continue
            rc, log = self.command('fsck_advfs -n {v}')
            if rc != 0:
                self.fail('%s, then -n: exit status %s' % (text, rc), log)
            again = [v + '.1' for v in self.vols]
            for v, w in zip(self.vols, again):
                os.replace(v, w)
                subprocess.run(['cp', '--sparse=always', w, v], check=True)
            rc, log = self.command(text)
            if rc != 0 or self.diff(again) > 0:
                self.fail('%s twice: exit status %s, changed %d pages' % (
                    text, rc, self.diff(again)), log)
        subprocess.run(['chmod', '-R', 'u+rwx', self.tmp], check=True)
        shutil.rmtree(self.tmp)
        return self


def main():
    p = argparse.ArgumentParser(usage=__doc__)
    p.add_argument('tools')
    p.add_argument('volumes')
    p.add_argument('names', nargs='*')
    p.add_argument('-j', type=int, default=os.cpu_count())
    a = p.parse_args()
    vols = {}
    for path in sorted(glob.glob(os.path.join(a.volumes, '*.img'))):
        name = re.sub(r'(\.[12])?\.img$', '', os.path.basename(path))
        if not a.names or name in a.names:
            vols.setdefault(name, []).append(path)
    if not vols:
        sys.exit('no volumes in ' + a.volumes)
    count, nfail = collections.Counter(), 0
    with tempfile.TemporaryDirectory(prefix='advfs-corpus-') as tmp, \
            concurrent.futures.ThreadPoolExecutor(a.j) as pool:
        jobs = [pool.submit(Volume(os.path.abspath(a.tools), n, v, tmp).check)
                for n, v in vols.items()]
        for job in concurrent.futures.as_completed(jobs):
            v = job.result()
            count += v.count
            nfail += len(v.errors)
            for e in v.errors:
                print('FAIL:', e, flush=True)
    print('%-42s exit status: runs' % 'command')
    for text in READ + WRITE:
        print('%-42s %s' % (text, ', '.join(
            '%s: %d' % (rc, n) for (t, rc), n in sorted(count.items())
            if t == text)))
    print('%d volumes, %d failures' % (len(vols), nfail))
    return nfail != 0


if __name__ == '__main__':
    sys.exit(main())
