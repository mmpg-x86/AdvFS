#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Crash while the journal is written. For scripts/qemu-xfstests.sh, which runs
# it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/torn-log.sh
#
# Many transactions go to the journal in one write. If the system stops in the
# middle of it, any of its pages can be on disk. Here a random part of the pages
# of such a write is put into an image from before it. What the next mount has
# replayed must be the first changes, without a gap: never a later one without
# those before it.
set -u
exec python3 - <<'P'
import os, random, re, subprocess, sys

DEV, M, PG = '/dev/vda', '/mnt/test', 8192
MB = 24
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
    print('FAIL:', msg)

def dmesg():
    return run('dmesg', '-c').stdout

def image():
    """The device as it is now, not the page cache of it"""
    return bytearray(subprocess.run(['dd', 'if=' + DEV, 'bs=1M', 'iflag=direct',
        'count=%d' % MB, 'status=none'], capture_output=True, check=True).stdout)

def restore(img):
    with open(DEV, 'r+b') as f:
        f.write(img)
        f.flush()
        os.fsync(f.fileno())

def fsck(what):
    r = run('/opt/advfs/fsck_advfs', DEV, ok=False)
    if r.returncode:
        fail('%s: fsck: %s' % (what, r.stdout[-1500:]))

def change(n, what):
    """Change number n of this round. Each one is visible on its own."""
    name = '%s/%s.%03d' % (M, what, n)
    if n % 4 == 3:
        os.rename('%s/%s.%03d' % (M, what, n - 1), name)
    elif n % 4 == 1:
        os.symlink('x' * 20, name)
    else:
        os.close(os.open(name, os.O_CREAT | os.O_WRONLY))

def state(k, what):
    """The names there are after the first k changes"""
    names = set()
    for n in range(k):
        if n % 4 == 3:
            names.remove('%s.%03d' % (what, n - 1))
        names.add('%s.%03d' % (what, n))
    return names

force = ['-F'] if '-F' in run('/opt/advfs/mkfs_advfs', ok=False).stderr else []
run('/opt/advfs/mkfs_advfs', *force, '-s', '%dm' % MB, '-d', 'torn', '-f',
    'default', DEV)
run('mount', '-t', 'advfs', DEV, M)
run('umount', M)

gaps = lost = 0
for rnd in range(40):
    what = 'r%02d' % rnd
    before = image()
    dmesg()
    run('mount', '-t', 'advfs', DEV, M)
    log = re.search(r'log: (\d+) pages at block (\d+)', dmesg())
    pages, first = int(log[1]), int(log[2])
    # A round can start behind a checkpoint too, not only with a clean log
    dirty = rnd % 3 == 2
    if dirty:
        open(M + '/' + what + '-first', 'w').close()
        os.sync()
        before = image()
    # All of it in one write, which takes up to 128 pages
    count = random.choice((3, 10, 15, 20))
    for n in range(count):
        change(n, what)
    # The names are in the journal then, and nothing is at its place
    fd = os.open(M, os.O_RDONLY)
    os.fsync(fd)
    os.close(fd)
    after = image()
    run('/xfstests/src/godown', M)
    run('umount', M)

    changed = [p for p in range(first, first + pages)
        if before[p * PG:(p + 1) * PG] != after[p * PG:(p + 1) * PG]]
    if not 0 < len(changed) < 128:
        fail('%s: %d pages of the journal changed' % (what, len(changed)))
        restore(before)
        continue
    mode = rnd % 4
    if mode == 0:
        drop = {random.choice(changed)}
    elif mode == 1:
        drop = set(random.sample(changed, len(changed) // 2))
    elif mode == 2:
        drop = {changed[0]}
    else:
        drop = set()
    img = before
    for p in changed:
        if p not in drop:
            img[p * PG:(p + 1) * PG] = after[p * PG:(p + 1) * PG]
    restore(img)

    r = run('mount', '-t', 'advfs', DEV, M, ok=False)
    log = dmesg()
    if r.returncode or 'read-only' in log:
        sys.exit('%s: mount after the crash: %s%s' % (what, r.stderr, log))
    have = {n for n in os.listdir(M) if n.startswith(what + '.')}
    k = [k for k in range(count + 1) if state(k, what) == have]
    if not k:
        fail('%s: not the first changes: %s' % (what, sorted(have)))
    elif not drop and k[-1] != count:
        fail('%s: %d of %d changes after a whole write' % (what, k[-1], count))
    else:
        gaps += bool(drop)
        lost += count - k[-1]
    for n in have:
        os.lstat(M + '/' + n)
    if dirty and not os.path.exists(M + '/' + what + '-first'):
        fail('%s: a file from before the checkpoint is gone' % what)
    if rnd % 5 == 4:
        for n in os.listdir(M):
            os.unlink(M + '/' + n)
    run('umount', M)
    fsck(what)

print('%d writes with pages missing, %d changes undone, %d failures' %
    (gaps, lost, bad))
if not lost:
    sys.exit('no gap had an effect')
sys.exit(bad != 0)
P
