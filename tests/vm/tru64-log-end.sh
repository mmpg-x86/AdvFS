#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The last page of the log of a Tru64 volume is damaged. After a crash that is a
# write that was cut off, and the log ends before it. After a clean unmount it is
# damage: the records before it are older than what is on the disk, and must not
# be applied. For scripts/qemu-xfstests.sh, with the images of tru64-images.sh:
#   ADVFS_TEST_IMAGES=<dir> scripts/qemu-xfstests.sh <bzImage> <advfs.ko> \
#       tests/vm/tru64-log-end.sh
set -u
[ -f /images/v4-basic.img ] && [ -f /images/v4-dirtylog.img ] || exit 77
umount /mnt/test 2>/dev/null
cat > /tmp/logend.py <<'P'
import os, struct, subprocess, sys
VDA, M, PG, LOG = '/dev/vda', '/mnt/test', 8192, 3
bad = 0

def fail(msg):
    global bad
    bad += 1
    print('FAIL: ' + msg, flush=True)

def run(*cmd):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')

def put(img):
    with open(VDA, 'r+b') as f:
        f.write(img)
        os.fsync(f.fileno())

def get(size):
    run('blockdev', '--flushbufs', VDA)
    with open(VDA, 'rb') as f:
        return f.read(size)

def mount(opts, how='-r'):
    run('dmesg', '-C')
    return not run('mount', how, '-t', 'advfs', '-o', opts, VDA, M).returncode

def log_pages(img):
    """The places of the pages of the log, from its first two mcells in the RBMT"""
    at = 32 * 512 + 16 + LOG * 292 + 24
    while True:
        size, kind = struct.unpack_from('<HB', img, at)
        if kind == 1:
            break
        at += (size + 3) // 4 * 4
    vd, mcid = struct.unpack_from('<II', img, at + 8)
    recs = [struct.unpack_from('<%dI' % (2 * struct.unpack_from('<H', img, at + 62)[0]), img, at + 64)]
    if vd:
        e = 32 * 512 + 16 + (mcid & 31) * 292 + 24
        recs.append(struct.unpack_from('<%dI' % (2 * struct.unpack_from('<H', img, e + 6)[0]), img, e + 8))
    return [x[i + 1] * 512 + p * PG for x in recs for i in range(0, len(x) - 2, 2)
            for p in range(x[i + 2] - x[i])]

def lsn(img, at):
    return struct.unpack_from('<I', img, at)[0]

def damage(img, *pages):
    """Another number in block 5 of the page, as if it were from another write"""
    img = bytearray(img)
    for at in pages:
        img[at + 5 * 512 + 1] ^= 0x55
    return bytes(img)

def zero(img, *pages):
    img = bytearray(img)
    for at in pages:
        img[at:at + PG] = bytes(PG)
    return bytes(img)

old = open('/images/v4-basic.img', 'rb').read()
SET = 'fileset=basic'
put(old)
if not mount(SET + ',tru64_write', '-w'):
    sys.exit('FAIL: no mount: ' + run('dmesg').stdout[-400:])
name = next(p for p in (os.path.join(M, n) for n in sorted(os.listdir(M))) if os.path.isfile(p))
for i in range(40):                         # each is a record of its own
    os.chmod(name, 0o400 | i)
    fd = os.open(name, os.O_RDONLY)
    os.fsync(fd)
    os.close(fd)
last = os.stat(name).st_mode & 0o777
crash = get(len(old))
run('umount', M)
clean = get(len(old))

def newest(img, back=0):
    pages = log_pages(img)
    at = max(range(len(pages)), key=lambda i: lsn(img, pages[i]))
    return pages[at - back]

def look(what, img, opts, must, message=''):
    """@must: the modes that can be there. Says if the log was skipped."""
    put(img)
    if not mount(opts):
        fail('%s: no mount: %s' % (what, run('dmesg').stdout[-400:]))
        return False
    log = run('dmesg').stdout
    mode = os.stat(name).st_mode & 0o777
    run('umount', M)
    if mode not in must:
        fail('%s: the mode is %o, not %s' % (what, mode, ' '.join('%o' % x for x in must)))
    if message not in log:
        fail('%s: no message: %s' % (what, log[-400:]))
    if get(len(img)) != img:
        fail(what + ': written to')
    return 'end of the log is damaged' in log

look('clean', clean, SET, [last])
look('crash', crash, SET, [last])
skipped = 0
for how, n in [(how, n) for how in (damage, zero) for n in (1, 2, 3, 5, 9)]:
    what = 'clean, %d pages, %s' % (n, how.__name__)
    img = how(clean, *[newest(clean, k) for k in range(n)])
    # The last records of an unmount have nothing to do. If the end is one of
    # them, the replay is harmless.
    skip = look(what, img, SET, [last])
    skipped += skip
    look(what + ', norecovery', img, SET + ',norecovery', [last])
    put(img)
    if mount(SET + ',tru64_write', '-w'):
        if skip:
            fail(what + ': mounted for writing')
        os.chmod(name, 0o604)
        run('umount', M)
        look(what + ', written', get(len(old)), SET, [0o604])
    elif not skip:
        fail(what + ': cannot be written')
    if n == 9 and not skipped:
        fail(what + ': there was always nothing to do')
    if n == 9:
        skipped = 0
at = log_pages(clean)
other = at[(at.index(newest(clean)) + 5) % len(at)]
if look('clean, a page that is not needed', damage(clean, other), SET, [last]):
    fail('skipped, but for a page that is not needed')
# After a crash it is only the last write that is missing
if look('crash, damaged page', damage(crash, newest(crash)), SET, range(0o400, last + 1)):
    fail('skipped after a crash')
# The first page is the only one that was written
one = bytearray(old)
for k, a in enumerate(at):
    one[a:a + PG] = clean[newest(clean):newest(clean) + PG] if not k else bytes(PG)
put(old)
mount(SET, '-r')
was = os.stat(name).st_mode & 0o777
run('umount', M)
look('only the first page, damaged', damage(one, at[0]), SET, [was], 'is not complete')

def attributes(img, opts):
    put(img)
    if not mount(opts):
        fail('v4-dirtylog: no mount: ' + run('dmesg').stdout[-400:])
        return None, ''
    log = run('dmesg').stdout
    st = [os.stat(os.path.join(d, n)) for d, dirs, names in os.walk(M) for n in sorted(dirs + names)]
    run('umount', M)
    return sorted((x.st_ino, x.st_mode, x.st_uid) for x in st), log

def unmounted(img):
    """The mark that Tru64 makes. It leaves the last changes in the log."""
    at = 32 * 512 + 16 + 6 * 292 + 24       # the attributes of the volume
    while img[at + 2] != 3:
        at += (struct.unpack_from('<H', img, at)[0] + 3) // 4 * 4
    if struct.unpack_from('<I', img, at + 12)[0] != 1:
        sys.exit('FAIL: not marked as mounted')
    return img[:at + 12] + struct.pack('<I', 2) + img[at + 16:]

# A new volume of ours. The page behind the last record was never written, which
# is no damage.
SET = 'fileset=default'
size = 256 << 20
put(bytes(size))
r = run('/opt/advfs/mkfs_advfs', '-F', '-T', '-s', '256m', VDA)
if r.returncode:
    sys.exit('FAIL: mkfs_advfs: ' + r.stdout)
if not mount(SET + ',tru64_write', '-w'):
    sys.exit('FAIL: no mount of a new volume: ' + run('dmesg').stdout[-400:])
os.chmod(M, 0o710)
fd = os.open(M, os.O_RDONLY)
os.fsync(fd)
os.close(fd)
img = unmounted(get(size))
run('umount', M)
put(img)
for how in '-r', '-w':
    if not mount(SET + (',tru64_write' if how == '-w' else ''), how):
        fail('new volume, %s: no mount: %s' % (how, run('dmesg').stdout[-400:]))
        continue
    log = run('dmesg').stdout
    if os.stat(M).st_mode & 0o777 != 0o710 or 'damaged' in log or 'replayed in memory' not in log:
        fail('new volume, %s: mode %o: %s' % (how, os.stat(M).st_mode, log[-400:]))
    run('umount', M)

# A page with several records, and one does not lead to the others any more
SET = 'fileset=dirty'
crash = open('/images/v4-dirtylog.img', 'rb').read()
page = newest(crash)
place, number = struct.unpack_from('<II', crash, page + 32)
if not number or place >> 16 == 0:
    sys.exit('FAIL: v4-dirtylog has one record in the last page')
clean = unmounted(crash)
new, old = attributes(crash, SET)[0], attributes(crash, SET + ',norecovery')[0]
if new == old:
    fail('v4-dirtylog: nothing to replay')
if attributes(clean, SET)[0] != new:
    fail('v4-dirtylog, unmounted: the log was not replayed')
skipped, at = 0, page + 32
while True:
    off, number = struct.unpack_from('<II', clean, at)
    if not number:
        break
    have, log = attributes(clean[:at + 4] + bytes(4) + clean[at + 8:], SET)
    skipped += 'end of the log is damaged' in log
    if have != old:
        fail('v4-dirtylog, unmounted, record %d without the next one: replayed' % ((at - page - 32) // 4))
    at = page + 32 + (off >> 16) * 4
if not skipped:
    fail('v4-dirtylog: there was always nothing to do')
print('v4-dirtylog: skipped with %d damaged records' % skipped)
print('%d failures' % bad)
sys.exit(bad != 0)
P
python3 -u /tmp/logend.py
