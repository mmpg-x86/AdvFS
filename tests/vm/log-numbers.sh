#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The records of the journal have numbers of 32 bits, so they run out one day.
# Here the numbers in the journal of an image are changed, as if there had been
# that many writes before: close to the end, and past it. What was synced must
# be there after a crash, and nothing old may come back. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/log-numbers.sh
set -u
exec python3 - <<'P'
import fcntl, os, struct, subprocess, sys

DEV, LOG, M, PG = '/dev/vda', '/dev/vdb', '/mnt/test', 8192
REPLAY = '/xfstests/src/log-writes/replay-log'
MB = 48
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

SAFE = 16
def pages(img):
    """Offset and number of each record, and of the mark of a clean unmount"""
    first, n = ring(img)
    for p in range(first * PG, (first + n) * PG, PG):
        if u32(img, p + 4) and u32(img, p) == u32(img, p):
            safe, _, last = struct.unpack_from('<HHh', img, p + SAFE)
            if safe or last == -1:
                yield p, u32(img, p), safe

def newest(img):
    first, _ = ring(img)
    top = max(n for _, n, _ in pages(img))
    safe, _, last = struct.unpack_from('<HHh', img, first * PG + SAFE)
    return u32(img, first * PG) if not safe and last == -1 else top

def shift(img, by):
    """All numbers in the journal are higher by that, and wrap around"""
    img = bytearray(img)
    def add(off):
        struct.pack_into('<I', img, off, (u32(img, off) + by) & 0xffffffff)
    for p, _, safe in list(pages(img)):
        add(p)
        if not safe:
            continue
        for i in range(1, 16):
            add(p + i * 512)
        rec = p + 32                    # the header of the record, 48 bytes
        add(rec + 40)
        d = rec + 48
        if u32(img, d) == 0 and u32(img, d + 12) == 0xffffffff:
            add(d + 16)
            add(d + 20)
    return img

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

def work(tag, count):
    """Changes that depend on each other: names and blocks are used again"""
    os.makedirs(M + '/d', exist_ok=True)
    for i in range(count):
        path = '%s/d/f%d' % (M, i % 23)
        if i % 3 == 2 and os.path.exists(path):
            os.unlink(path)
        fd = os.open(path, os.O_CREAT | os.O_RDWR)
        os.pwrite(fd, b'%s %d ' % (tag.encode(), i) * 1500, i % 5 * 8192)
        if i % 4 == 0:
            os.rename(path, '%s/d/g%d' % (M, i % 11))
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

force = ['-F'] if '-F' in run('/opt/advfs/mkfs_advfs', ok=False).stderr else []
run('/opt/advfs/mkfs_advfs', *force, '-s', '%dm' % MB, '-d', 'num', '-f', 'default', DEV)
# The ring is full once, and then there is a short journal in front of old records
mount('new')
work('first', 400)
run('umount', M)
mount('second')
work('second', 60)
clean_want = files()
run('umount', M)
clean = image()
mount('third')
work('third', 40)
dirty_want = crash()
dirty = image()
print('journal: %d pages at %d' % ring(dirty)[::-1], ' newest record: %d' % newest(dirty))

LIMIT = 0xe0000000   # ADVFS_LOG_LSN_LIMIT
ends = [-300, -100, -3, -1, 0, 1, 2, 40, 100, 300, 2000]
cases = [('end%+d' % e, e & 0xffffffff) for e in ends]
cases += [('limit%+d' % e, LIMIT + e) for e in (-150, -20, 0, 5)]
cases += [('middle%+d' % e, 0x80000000 + e) for e in (-20, 20)]
for state, img, want in (('clean', clean, clean_want), ('dirty', dirty, dirty_want)):
    for name, at in cases:
        what = '%s, %s' % (state, name)
        restore(shift(img, (at - newest(img)) & 0xffffffff))
        if not mount(what):
            continue
        same(what, want)
        work('more', 50)
        now = crash()
        if not mount(what + ', crash'):
            continue
        same(what + ', crash', now)
        run('umount', M)
        fsck(what)
        mount(what + ', again')
        same(what + ', again', now)
        work('last', 30)
        now = crash()
        if not mount(what + ', last crash'):
            continue
        same(what + ', last crash', now)
        run('umount', M)
        fsck(what + ', last')
        left = sorted({n for _, n, _ in pages(image())})
        print('ok  ' if not bad else '-   ', what, ' numbers now %#x to %#x' % (left[0], left[-1]), flush=True)

print('== a crash at each write while the numbers start again')
restore(shift(dirty, (LIMIT - 100 - newest(dirty)) & 0xffffffff))
mount('base')
os.sync()
run('umount', M)
base = image()
run('dmsetup', 'create', 'lw', '--table', '0 %d log-writes %s %s' % (MB * 2048, DEV, LOG))
mount('recorded', '/dev/mapper/lw')
states = [files()]
def mark():
    run('dmsetup', 'message', 'lw', '0', 'mark', 'm%d' % len(states))
    states.append(files())
for i in range(40):
    # Every change is one that the crash must keep, or not have begun
    path = '%s/d/s%d' % (M, i % 7)
    if i % 3 == 2:
        os.unlink('%s/d/s%d' % (M, (i - 1) % 7))
        fd = os.open(M + '/d', os.O_RDONLY)
    else:
        fd = os.open(path, os.O_CREAT | os.O_RDWR)
        if os.fstat(fd).st_size == 0:
            os.write(fd, b'%d ' % i * 3000)
    os.fsync(fd)
    os.close(fd)
    mark()
run('umount', M)
run('dmsetup', 'remove', 'lw')
low = min(n for _, n, _ in pages(image()))
if low > 1000:
    fail('the numbers did not start again')
entries = int(run(REPLAY, '--log', LOG, '--num-entries').stdout)
at = {}
for n in range(1, len(states)):
    r = run(REPLAY, '--log', LOG, '--find', '--end-mark', 'm%d' % n)
    at[int(r.stdout.split('@')[0])] = n
with open('/tmp/base.img', 'wb') as f:
    f.write(base)
done = seen = 0
for e in range(entries):
    run(REPLAY, '--log', LOG, '--replay', '/tmp/base.img', '--start-entry', str(e), '--limit', '1')
    done = at.get(e, done)
    with open('/tmp/base.img', 'rb') as f:
        restore(f.read())
    what = 'write %d of %d, after change %d' % (e, entries, done)
    if not mount(what):
        continue
    have = files()
    # A file can be there before its content is
    names = [set(s) for s in states[done:done + 2]]
    if done and set(have) not in names:
        fail('%s: wrong names' % what)
    for k, v in states[done].items():
        if k in have and done + 1 < len(states) and states[done + 1].get(k) == v and have[k] != v:
            fail('%s: wrong content of %s' % (what, k))
    seen += 1
    run('umount', M)
    if e % 5 == 0:
        fsck(what)
print('%d states' % seen)
print('%d failures' % bad)
sys.exit(bad != 0)
P
