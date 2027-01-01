#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# fsck_advfs -p writes a record behind the end of the log.  HP's recovery looks
# for the end with a binary search, also after a clean unmount.  So it has to
# find the right one after many more changes, too, or it puts old metadata over
# them.
"""Usage: test-repaired-log.py [seed]"""

import importlib.util
import os
import random
import struct
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
IMAGE = os.path.join(HERE, '..', 'tru64-image')
sys.path.insert(0, IMAGE)
spec = importlib.util.spec_from_file_location(
    'repair', os.path.join(IMAGE, 'test-repair.py'))
repair = importlib.util.module_from_spec(spec)
spec.loader.exec_module(repair)
PG = repair.PG


def more(vol, data, count, rng):
    """The volume after more changes and a clean unmount.  They are in the log
    behind the record with the highest LSN, and also at their places."""
    data = bytearray(data)
    lsn = [struct.unpack_from('<I', data, at)[0] for at in range(*vol.log, PG)]
    vol.dom.vols[0].mm = data
    vol.dom.log_recs = []
    for i in range(count):
        ids = rng.choice(sorted(vol.place))
        page, start = vol.place[ids]
        struct.pack_into('<2I', data, ids, rng.randrange(60000), 1 << 20 | i)
        # So large that each has a page of the log
        vol.dom.log_done([(repair.SET_ROOT, vol.bmt, page,
                           [(0, bytes(data[start:start + 7900]))])])
    vol.dom.write_log(None, lsn.index(max(lsn)) + 1, max(lsn) + 2)
    return bytes(data)


def run(*cmd):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       timeout=300)
    return r.returncode, r.stdout.decode(errors='replace')


def main(argv):
    rng = random.Random(int(argv[1]) if argv[1:] else 1)
    fsck = os.path.join(IMAGE, 'fsck_san')
    n = 0
    with tempfile.TemporaryDirectory(prefix='advfs-log-') as tmp:
        img = os.path.join(tmp, 'x.img')
        # The search looks at these pages, and the last two are where the log
        # goes on at its beginning
        for version in 3, 4:
            for miss in 63, 64, 127, 128, 191, 255, 256, 383, 45, 511, 0:
                full = rng.random() < 0.5 or miss == 0
                left = rng.randrange(1, 5)
                nrec = miss + left + 1 + 512 * full
                seed = rng.random()

                def volume(nrec):
                    return repair.Volume(tmp, version, nrec,
                                         random.Random(seed), True, nrec - 40)
                vol = volume(nrec)
                vol.lose(left, volume(nrec - 20) if full else None,
                         rng.sample(range(16), 5) if rng.random() < 0.5 else ())
                with open(img, 'wb') as f:
                    f.write(vol.before)
                rc, out = run(fsck, '-p', img)
                name = '%s, page %d' % (vol.name, vol.lost)
                if rc != 0:
                    repair.fail(name, 'exit status', rc, out)
                    continue
                with open(img, 'rb') as f:
                    data = f.read()
                for count in 0, 1, 10, rng.randrange(20, 200), \
                        rng.randrange(200, 700):
                    want = more(vol, data, count, rng) if count else data
                    with open(img, 'wb') as f:
                        f.write(want)
                    rc, out = run(os.path.join(HERE, 'recover'), img)
                    with open(img, 'rb') as f:
                        got = f.read()
                    n += 1
                    if rc != 0 or got != want:
                        repair.fail(name, count, 'more changes: exit status',
                                    rc, 'other pages', [
                                        at // PG for at in range(
                                            0, len(want), PG) if
                                        got[at:at + PG] != want[at:at + PG]],
                                    out)
    print('%d recoveries' % n)
    print('FAIL: %d' % repair.nfail if repair.nfail else 'PASS')
    return repair.nfail != 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
