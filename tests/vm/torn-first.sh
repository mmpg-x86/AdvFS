#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A crash in the middle of the first write to the journal after a mount: its
# first page is torn, and any of the others can be there. Behind them are records
# from before the last unmount or replay. All that these have changed is in its
# place, and later changes with it, so none of them may be replayed. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/torn-first.sh
set -u
exec python3 - <<'P'
import fcntl, os, random, struct, subprocess, sys

DEV, M, PG = '/dev/vda', '/mnt/test', 8192
MB = 48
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
    print('FAIL:', msg, flush=True)
    if bad > 12:
        sys.exit('too many failures')

def image():
    """The device as it is now, not the page cache of it"""
    return bytearray(subprocess.run(['dd', 'if=' + DEV, 'bs=1M', 'iflag=direct',
        'count=%d' % MB, 'status=none'], capture_output=True, check=True).stdout)

def restore(img):
    with open(DEV, 'r+b') as f:
        f.write(img)
        f.flush()
        os.fsync(f.fileno())

def u32(img, off):
    return struct.unpack_from('<I', img, off)[0]

def ring(img):
    """The first page of the journal and the number of its pages"""
    off = 32 * PG + 16 + 3 * 292 + 24
    while img[off + 2] != 1:            # the record with the extents
        off += (struct.unpack_from('<H', img, off)[0] + 3) & ~3
    x = off + 4 + 54 + 4
    return u32(img, x + 4), u32(img, x + 8)

def mount(what, dev=DEV):
    r = run('mount', '-t', 'advfs', '-w', dev, M, ok=False)
    if r.returncode:
        fail('%s: no mount: %s' % (what, r.stderr.strip()))
        return False
    if ' rw' not in [l for l in open('/proc/mounts') if M in l][0]:
        fail('%s: mounted read-only' % what)
        run('umount', M)
        return False
    return True

def fsck(what):
    r = run('/opt/advfs/fsck_advfs', '-n', DEV, ok=False)
    if r.returncode:
        fail('%s: fsck: %s' % (what, r.stdout[-600:]))

def files():
    out = {}
    for d, dirs, names in os.walk(M):
        for n in names:
            path = os.path.join(d, n)
            with open(path, 'rb') as f:
                out[path[len(M):]] = f.read()
        for n in dirs:
            out[os.path.join(d, n)[len(M):]] = None
    return out

def same(what, want):
    have = files()
    if have != want:
        keys = sorted(k for k in set(have) | set(want) if have.get(k, 0) != want.get(k, 0))
        fail('%s: %d files are wrong: %s' % (what, len(keys), ' '.join(keys[:6])))

def work(count, sync=True):
    """Changes that depend on each other: names and blocks are used again"""
    global serial
    os.makedirs(M + '/d', exist_ok=True)
    for i in range(count):
        serial += 1
        path = '%s/d/f%d' % (M, serial % 23)
        if serial % 3 == 2 and os.path.exists(path):
            os.unlink(path)
        fd = os.open(path, os.O_CREAT | os.O_RDWR)
        os.pwrite(fd, b'%d ' % serial * 1500, serial % 5 * 8192)
        if serial % 4 == 0:
            os.rename(path, '%s/d/g%d' % (M, serial % 11))
        if sync:
            os.fsync(fd)
        os.close(fd)

def crash():
    want = files()
    fd = os.open(M, os.O_RDONLY)
    os.fsync(fd)
    fcntl.ioctl(fd, 0x8004587d, struct.pack('I', 2))    # as if the power failed
    os.close(fd)
    run('umount', M)
    return want

def torn(before, after):
    """before, with a part of the pages that were written after it"""
    first, n = ring(before)
    img = bytearray(before)
    new = [p for p in range(first * PG, (first + n) * PG, PG)
           if before[p:p + PG] != after[p:p + PG]]
    if not new:
        sys.exit('round %d: nothing was written to the journal' % r)
    for p in new[1:]:
        if random.random() < share:
            img[p:p + PG] = after[p:p + PG]
    sectors = random.sample(range(16), random.randint(1, 15))
    for i in sectors:
        img[new[0] + i * 512:new[0] + (i + 1) * 512] = after[new[0] + i * 512:new[0] + (i + 1) * 512]
    return img, '%d pages from %d, sectors %s' % (len(new), new[0] // PG - first,
        ' '.join(map(str, sorted(sectors))))

def check(what, img, want):
    restore(img)
    if not mount(what):
        return
    same(what, want)
    work(5)
    want = crash()
    if mount(what + ', crash'):
        same(what + ', crash', want)
        run('umount', M)
        fsck(what)

serial = 0
force = ['-F'] if '-F' in run('/opt/advfs/mkfs_advfs', ok=False).stderr else []
run('/opt/advfs/mkfs_advfs', *force, '-s', '%dm' % MB, '-d', 'torn', '-f', 'default', DEV)
mount('new') or sys.exit(1)
run('umount', M)
rounds = int(os.environ.get('ROUNDS', '40'))
for r in range(rounds):
    share = random.choice((0, 0.5, 0.9, 1))
    mount('round %d' % r) or sys.exit(1)
    # The ring has 512 pages. Its last lap can be of any length.
    work(random.choice((3, 20, 60, 100, 140, 180)))
    want = files()
    os.sync()
    used = image()
    run('umount', M)
    before = image()
    first, n = ring(before)
    image_clean = before[:]
    left = before[(first + 1) * PG:(first + n) * PG]
    if left.count(0) != len(left):
        fail('round %d: there are records behind the mark' % r)
    older = None
    if r % 2:
        # As older modules leave it. The next mount has to clean that up.
        before[(first + 1) * PG:(first + n) * PG] = used[(first + 1) * PG:(first + n) * PG]
        mark = before.find(struct.pack('<I', 0x4b43484c), first * PG, first * PG + 512)
        if mark < 0:
            sys.exit('no mark')
        before[mark:mark + 4] = bytes(4)
        older = before[:]
        restore(before)
        mount('round %d, older' % r)
        now = image()
        if now[(first + 1) * PG:(first + n) * PG].count(0) != len(left):
            fail('round %d: old records are still there' % r)
        run('umount', M)
        before = image()
    mount('round %d' % r)
    work(random.randint(2, 10), sync=False)
    work(1)
    crash()
    after = image()
    if older and r % 4 == 1:
        # It was an older module that crashed: its old records still are there
        before = older
        for p in range(first * PG, (first + n) * PG, PG):
            if not any(after[p:p + PG]):
                after[p:p + PG] = before[p:p + PG]
        if r % 8 == 1:
            share = 0
    img, how = torn(before, after)
    check('round %d, after an unmount: %s' % (r, how), img, want)
    before = image_clean

    restore(before)
    mount('round %d' % r)
    work(random.choice((3, 20, 60, 100, 140, 180)))
    want = crash()
    before = image()
    # The start of a page that the crash has cut off must not stay there
    head = max(range(n), key=lambda p: u32(before, (first + p) * PG))
    rest = (first + (head + 3) % n) * PG
    before[rest:rest + PG // 2] = b'\x55' * (PG // 2)
    restore(before)
    mount('round %d' % r)
    crash()
    after = image()
    if after[rest:rest + PG].count(0) < PG - 8:
        fail('round %d: a torn page is still there' % r)
    # What the replay has changed is in its place before it writes to the journal
    first, n = ring(before)
    base = bytearray(after)
    base[first * PG:(first + n) * PG] = before[first * PG:(first + n) * PG]
    for p in range(first * PG, (first + n) * PG, PG):
        if not any(after[p:p + PG]):
            base[p:p + PG] = bytes(PG)      # that comes before the write
    img, how = torn(base, after)
    check('round %d, after a replay: %s' % (r, how), img, want)

    # Older modules wrote that record to page 0
    if head < n - 1:
        img = bytearray(before)
        img[rest:rest + PG] = bytes(PG)
        for i in random.sample(range(16), random.randint(1, 15)):
            off = i * 512
            new = (first + head + 1) * PG + off
            img[first * PG + off:first * PG + off + 512] = after[new:new + 512]
        check('round %d, after a replay by an older module' % r, img, want)
    restore(after)
print('%d rounds' % rounds)
print('%d failures' % bad)
sys.exit(bad != 0)
P
