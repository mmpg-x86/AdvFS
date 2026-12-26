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
import fcntl, itertools, os, struct, subprocess, sys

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

def ring(img, cell=3):
    """The first page of the journal and the number of its pages"""
    off = 32 * PG + 16 + cell * 292 + 24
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
            if u32(img, rec + 36) > 7:  # where the write began
                add(d + 28)
    return img

def five_words(img):
    """Commit records as older modules make them, without the sixth word. The
    pages put together below come from several writes, and that word says so."""
    for p, _, safe in list(pages(img)):
        rec = p + 32
        d = rec + 48
        if safe and u32(img, d) == 0 and u32(img, d + 12) == 0xffffffff and u32(img, rec + 36) == 8:
            struct.pack_into('<II', img, rec + 32, u32(img, rec + 32) - 1, 7)
            struct.pack_into('<I', img, d + 28, 0)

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
            try:
                with open(path, 'rb') as f:
                    out[path[len(M):]] = f.read()
            except OSError as e:
                out[path[len(M):]] = str(e)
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

def small(tag, count):
    """Synced files, too few for a checkpoint"""
    for i in range(count):
        fd = os.open('%s/d/%s%d' % (M, tag, i), os.O_CREAT | os.O_RDWR)
        os.write(fd, b'%d ' % i * 1500)
        os.fsync(fd)
        os.close(fd)

def only_log(img, before):
    """Unmount has written the metadata to its place. Now only the journal has
    it: what is in front of it is as in the image before, and so is the bitmap."""
    first, bitmap = ring(img)[0] * PG, ring(img, 1)[0] * PG
    img[:first] = before[:first]
    img[bitmap:bitmap + PG] = before[bitmap:bitmap + PG]

force = ['-F'] if '-F' in run('/opt/advfs/mkfs_advfs', ok=False).stderr else []
run('/opt/advfs/mkfs_advfs', *force, '-s', '%dm' % MB, '-d', 'num', '-f', 'default', DEV)
# The ring is full once, and then there is a short journal in front of old records
mount('new')
work('first', 400)
os.sync()
full = image()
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
ends = [-300, -100, -20, -8, -3, -2, -1, 0, 1, 2, 40, 100, 300, 2000]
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

print('== older modules: records of the mount before with other numbers')
first, nr = (x * PG for x in ring(dirty))
five_words(dirty)
def part(img, p):
    return img[first + p * PG:first + p * PG + PG]
def renumber(img, p, new):
    """Page p of the journal of img, with that number"""
    one = bytearray(img[:first]) + bytes(nr)
    one[first + p * PG:first + p * PG + PG] = part(img, p)
    return part(shift(one, (new - u32(img, first + p * PG)) & 0xffffffff), p)
start = u32(dirty, first)
last = newest(dirty) - start
older = {(off - first) // PG for off, _, _ in pages(full)}
# The numbers have wrapped around in one mount or in both, or before them. An
# older module that has got to the end twice can also have used higher ones.
for a, b in ((-300, -75), (-300, -1), (-300, -20), (-500, -last - 30), (-100, -400), (-600, -90),
             (900, 1), (3000, 20), (5000, 4000)):
    what = 'mount at %d, then at %d' % (a, b)
    img = shift(dirty, (b - start) & 0xffffffff)
    for p in range(last + 1, nr // PG):
        if p in older:
            img[first + p * PG:first + p * PG + PG] = renumber(full, p, a + p)
    restore(img)
    if not mount(what):
        continue
    same(what, dirty_want)
    work('two', 30)
    now = crash()
    if mount(what + ', crash'):
        same(what + ', crash', now)
        run('umount', M)
        fsck(what)

print('== the same, and the first write of the last mount is torn')
for a, b in ((-300, -75), (-300, -20), (-300, 600), (-600, -80), (900, 1), (5000, 4000)):
    what = 'mount at %d, first write at %d' % (a, b)
    img = bytearray(clean)
    for p in older - {0}:
        img[first + p * PG:first + p * PG + PG] = renumber(full, p, a + p)
    one = bytearray(renumber(dirty, 0, b))
    one[512 * 5:] = bytes(PG - 512 * 5)
    img[first:first + PG] = one
    restore(img)
    if not mount(what):
        continue
    same(what, clean_want)
    work('two', 30)
    now = crash()
    if mount(what + ', crash'):
        same(what + ', crash', now)
        run('umount', M)
        fsck(what)

print('== the last number is in the last page')
restore(clean)
mount('long')
work('long', 400)
long_want = crash()
long = image()
top = newest(long)
head = [(off - first) // PG for off, n, _ in pages(long) if n == top][0]
if len(list(pages(long))) != nr // PG:
    sys.exit('the ring is not full')
for page in (nr // PG - 1, nr // PG - 2, 0, 40):
    for end in (-17, -10, -2, -1, 0, 1):
        what = 'page %d, end%+d' % (page, end)
        img = shift(long, (end - top) & 0xffffffff)
        turn = (nr // PG + page - head) % (nr // PG) * PG
        log = img[first:first + nr]
        img[first:first + nr] = log[nr - turn:] + log[:nr - turn]
        restore(img)
        if not mount(what):
            continue
        same(what, long_want)
        now = crash()               # right after the replay
        if not mount(what + ', crash'):
            continue
        same(what + ', crash', now)
        work('long', 30)
        now = crash()
        if mount(what + ', last'):
            same(what + ', last', now)
            run('umount', M)
            fsck(what)

print('== a crash at each write of the replay')
def rotate(img, by):
    """Each record of the journal is that many pages further on"""
    log, by = img[first:first + nr], by % (nr // PG) * PG
    img[first:first + nr] = log[nr - by:] + log[:nr - by]
def replay_crashes(what, img, want):
    restore(img)
    run('dmsetup', 'create', 'lw', '--table', '0 %d log-writes %s %s' % (MB * 2048, DEV, LOG))
    ok = mount(what, '/dev/mapper/lw')
    if ok:
        same(what, want)
        crash()
    run('dmsetup', 'remove', 'lw')
    with open('/tmp/base.img', 'wb') as f:
        f.write(img)
    writes = int(run(REPLAY, '--log', LOG, '--num-entries').stdout) if ok else 0
    for e in range(writes):
        run(REPLAY, '--log', LOG, '--replay', '/tmp/base.img', '--start-entry', str(e), '--limit', '1')
        with open('/tmp/base.img', 'rb') as f:
            restore(f.read())
        at = '%s, write %d of %d' % (what, e, writes)
        if mount(at):
            same(at, want)
            run('umount', M)
            fsck(at)
    print(what, writes, 'writes', flush=True)

# The last write has gone around the end of the ring, but its record in the first
# page is missing. The others of it must never count.
restore(clean)
mount('around')
work('around', 400)
around_want = files()
around = image()
for i in range(3):
    os.mkdir('%s/d/new%d' % (M, i))
    fd = os.open(M + '/d', os.O_RDONLY)
    os.fsync(fd)
    os.close(fd)
later = image()
run('umount', M)
top = newest(around)
new = {(off - first) // PG: n for off, n, _ in pages(later) if n > top}
if len(new) < 4 or sorted(new.values()) != list(range(top + 1, top + 1 + len(new))):
    sys.exit('not the journal for this: %s' % new)
lost = [p for p in new if new[p] == top + 1][0]
for p in set(new) - {lost}:
    around[first + p * PG:first + p * PG + PG] = part(later, p)
five_words(around)
for end in (1, 2, 100, 400):
    img = shift(around, (end - top - 1) & 0xffffffff)
    rotate(img, -lost)
    replay_crashes('around the end, lost record %d' % end, img, around_want)

# The same with a torn first page, and no numbers left for the next records. The
# pages in front of the end have records of an older mount.
for end, left in ((-6, 9), (-3, 5), (-16, 20), (-6, 3)):
    img = shift(long, (end - newest(long)) & 0xffffffff)
    rotate(img, nr // PG - 1 - left - head)
    for p in range(nr // PG - left, nr // PG):
        img[first + p * PG:first + p * PG + PG] = renumber(img, p, end - 5000 - 3 * p)
    one = renumber(img, 0, end + left + 1)
    img[first:first + 3 * 512] = one[:3 * 512]
    replay_crashes('torn first page, last number %d, %d pages left' % (end, left), img, long_want)

print('== the first page is torn, and the numbers have wrapped around')
restore(dirty)
mount('replayed')
want = crash()          # nothing in front of the last record is needed
replayed = image()
for end in (-1, 0, 1, 2, 40, 90):
    what = 'torn, end%+d' % end
    img = shift(replayed, (end - newest(replayed)) & 0xffffffff)
    img[first + 512 * 3:first + 512 * 5] = bytes(1024)
    restore(img)
    if not mount(what):
        continue
    same(what, want)
    work('torn', 30)
    now = crash()
    if mount(what + ', crash'):
        same(what + ', crash', now)
        run('umount', M)
        fsck(what)

print('== the last write has not got to the first page, and no numbers are left')
top = newest(around)
for end in (-20, -12, -7, -5, -4):
    what = 'around the end, first page lost, end%+d' % end
    img = shift(around, (end - top) & 0xffffffff)
    rotate(img, -lost)
    restore(img)
    if not mount(what):
        continue
    same(what, around_want)
    work('two', 5)
    os.sync()
    before = image()
    small('s', 30)
    now = crash()
    img = image()
    only_log(img, before)
    restore(img)
    if mount(what + ', crash'):
        same(what + ', crash', now)
        run('umount', M)
        fsck(what)

print('== a sector of the first page is damaged')
# More than one write can have, and no checkpoint: nothing is deleted
restore(clean)
mount('needed')
small('n', 42)
needed_want = crash()
needed = image()
last = newest(needed)
for off, n, _ in pages(needed):
    if n == last:
        stable = u32(needed, off + 32 + 48 + 16)
if stable != u32(needed, first) - 1 or last - stable < 240:
    sys.exit('not the journal for this: %d to %d, stable %d' % (u32(needed, first), last, stable))
only_log(needed, clean)
restore(needed)
if mount('not damaged'):
    same('not damaged', needed_want)
    run('umount', M)
    fsck('not damaged')
# The oldest modules did not wait for the last page before they wrote the first
# In its place is nothing, or what an earlier mount had there
for keep, lost, earlier in itertools.product((1, 16), (1, 3), (0, 5000)):
    what = '%d last pages lost, %d sectors of the first one written, earlier %d' % (
        lost, keep, earlier)
    img = needed[:]
    head = [(off - first) // PG for off, n, _ in pages(img) if n == last][0]
    rotate(img, nr // PG - 1 - lost - head)
    for p in range(nr // PG - lost, nr // PG):
        img[first + p * PG:first + p * PG + PG] = (
            renumber(img, nr // PG - 10, last - earlier - 3 * p) if earlier else bytes(PG))
    n = last + lost + 1
    # The mount has begun in the first page, so all others are from it
    have = {(off - first) // PG: num for off, num, _ in pages(img)}
    for p in range(1, nr // PG - lost):
        if have.get(p) != n - nr // PG + p:
            img[first + p * PG:first + p * PG + PG] = renumber(
                img, nr // PG - 10, n - nr // PG + p)
    one = renumber(img, nr // PG - 10, n)
    img[first:first + PG] = renumber(img, nr // PG - 10, n - nr // PG)
    img[first:first + keep * 512] = one[:keep * 512]
    restore(img)
    if mount(what):
        same(what, needed_want)
        run('umount', M)
        fsck(what)
# Zeros in a torn first page are no mark if its last record had the number 0
what = 'first page torn, number 0 below'
img = shift(needed, (nr // PG - 1 - last) & 0xffffffff)
rotate(img, nr // PG - 1 - [(off - first) // PG for off, n, _ in pages(needed) if n == last][0])
img[first:first + 512] = renumber(img, nr // PG - 10, nr // PG)[:512]
img[first + 512:first + PG] = renumber(img, nr // PG - 10, 0)[512:]
restore(img)
if mount(what):
    same(what, needed_want)
    run('umount', M)
    fsck(what)
for fill in (0x99, 0x66, 0x22):
    what = 'filled with %#x' % fill
    img = needed[:]
    img[first + 5 * 512:first + 6 * 512] = bytes([fill]) * 512
    restore(img)
    # Without the page all is there, or nothing is written to the volume
    r = run('mount', '-t', 'advfs', DEV, M, ok=False)
    if not r.returncode and ' rw' in [l for l in open('/proc/mounts') if M in l][0]:
        same(what, needed_want)
        run('umount', M)
        fsck(what)
        continue
    if not r.returncode:
        run('umount', M)
    if image()[first + PG:first + nr] != img[first + PG:first + nr]:
        fail('%s: the journal has changed' % what)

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
prev = base
def torn(new):
    """The last write was to the first page of the journal, and is torn"""
    if part(prev, 0) == part(new, 0):
        return
    for keep in (range(1), range(1, 16), range(0, 16, 2)):
        img = bytearray(prev)
        for i in keep:
            off = first + i * 512
            img[off:off + 512] = new[off:off + 512]
        restore(img)
        what = 'write %d of %d is torn, after change %d' % (e, entries, done)
        if mount(what):
            names = set(files())
            if done and names not in [set(s) for s in states[done:done + 2]]:
                fail('%s: wrong names' % what)
            run('umount', M)
            fsck(what)
            global tears
            tears += 1
tears = 0
for e in range(entries):
    run(REPLAY, '--log', LOG, '--replay', '/tmp/base.img', '--start-entry', str(e), '--limit', '1')
    with open('/tmp/base.img', 'rb') as f:
        now = f.read()
    torn(now)
    prev = now
    done = at.get(e, done)
    restore(now)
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
print('%d states, %d with a torn first page' % (seen, tears))
print('%d failures' % bad)
sys.exit(bad != 0)
P
