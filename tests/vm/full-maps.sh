#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Files in many pieces on a full volume keep what write() has taken. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/full-maps.sh
#
# A file gets its blocks when it is written to, but the mcells for its extent map
# when the inode goes to disk. If the BMT cannot grow any more then, blocks that
# have been written are lost.
set -u
exec python3 - <<'P'
import errno, os, random, subprocess, sys

DEV, M, PG = '/dev/vda', '/mnt/test', 8192
random.seed(int(os.environ.get('SEED', '1')))
bad = 0

def run(*cmd, ok=True):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if ok and r.returncode:
        sys.exit('%s: %s%s' % (' '.join(cmd), r.stdout, r.stderr))
    return r

def fail(msg):
    global bad
    bad += 1
    if bad < 20:
        print('FAIL:', msg)

force = ['-F'] if '-F' in run('/opt/advfs/mkfs_advfs', ok=False).stderr else []
for rnd in range(7):
    run('/opt/advfs/mkfs_advfs', *force, '-s', '128m', '-d', 'full', '-f',
        'default', DEV)
    run('mount', '-t', 'advfs', DEV, M)
    # No writeback before everything is written
    for name in ('dirty_writeback_centisecs', 'dirty_expire_centisecs'):
        with open('/proc/sys/vm/' + name, 'w') as f:
            f.write('360000')
    have = {}
    full = made = made_pages = 0
    files = [os.open('%s/f%04d' % (M, i), os.O_RDWR | os.O_CREAT)
             for i in range((500, 900, 40, 200, 300, 60, 100)[rnd])]
    if rnd == 6:    # maps that are on disk change at the start of a full disk
        for page in range(2, 520, 4):
            for i, fd in enumerate(files):
                have[i, page] = data = b'%08d' % random.randrange(10 ** 8) * 512
                os.pwrite(fd, data, page * PG)
        os.sync()
        with open(M + '/fill', 'wb', buffering=0) as f:
            try:
                while True:
                    f.write(b'f' * PG)
            except OSError as e:
                if e.errno != errno.ENOSPC:
                    raise
            f.truncate(max(f.tell() - 150 * PG, 0))
        os.sync()
    while full < 50:
        i = random.randrange(len(files))
        # Every other page, so each one is an extent
        if rnd == 6:
            page = 4 * random.randrange(4)
        elif rnd < 4:
            page = 2 * random.randrange((60, 40, 2000, 300)[rnd])
        else:       # one file after the other: neighbours on disk
            i = min(made_pages // (50, 400)[rnd - 4], len(files) - 1)
            page = 2 * made_pages
            made_pages += 1
        data = b'%08d' % random.randrange(10 ** 8) * 512
        try:
            n = os.pwrite(files[i], data, page * PG)
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
            full += 1
            # New files take mcells as well
            if made < 3000:
                try:
                    for made in range(made, made + 100):
                        os.close(os.open('%s/e%d' % (M, made),
                            os.O_WRONLY | os.O_CREAT))
                except OSError as e:
                    if e.errno != errno.ENOSPC:
                        raise
            continue
        have[i, page] = data[:n]
    for fd in files:
        os.close(fd)
    os.sync()
    with open('/proc/sys/vm/drop_caches', 'w') as f:
        f.write('3')
    for remounted in range(2):
        for (i, page), data in have.items():
            with open('%s/f%04d' % (M, i), 'rb', buffering=0) as f:
                got = os.pread(f.fileno(), len(data), page * PG)
            if got != data:
                fail('round %d: file %d page %d%s' % (rnd, i, page,
                    ' after a remount' if remounted else ''))
        run('umount', M)
        r = run('/opt/advfs/fsck_advfs', '-n', DEV, ok=False)
        if r.returncode:
            fail('fsck: ' + r.stdout[-1000:])
        run('mount', '-t', 'advfs', DEV, M)
    run('umount', M)
    print('round %d: %d pages in %d files' % (rnd, len(have), len(files)))
print(bad, 'failures')
sys.exit(bad != 0)
P
