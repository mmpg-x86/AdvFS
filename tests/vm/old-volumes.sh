#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Volumes that older modules and mkfs have made must keep working: all files as
# they were, also after a replay of the journal, new changes, a crash and
# another mount. And the format on disk stays the old one. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/old-volumes.sh
# What the volumes are is in tests/old-volumes/README.md.
#
# test images: tests/old-volumes
set -u
ls /images/*.xz > /dev/null 2>&1 || { echo "Not run: no volumes"; exit 77; }
umount /mnt/test 2> /dev/null
exec python3 - <<'P'
import fcntl, glob, hashlib, lzma, os, re, struct, subprocess, sys, time

VDA, VDB, M = '/dev/vda', '/dev/vdb', '/mnt/test'
ROOT, TRU64_AT, MAGIC = 131072, 9564, 0x11081953
bad = 0
extra = []        # mount options for a second volume
ring = None       # size and place of the journal

def run(*cmd):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, errors='replace', stdin=subprocess.DEVNULL)

def fail(msg):
    global bad
    bad += 1
    print('FAIL:', msg, flush=True)

def put(imgs):
    for dev, img in zip((VDA, VDB), imgs):
        with open(dev, 'r+b') as f:
            f.write(img)
            f.flush()
            os.fsync(f.fileno())

def get(imgs):
    """What is on the devices now, and not in the page cache"""
    return [subprocess.run(['dd', 'if=' + dev, 'bs=1M', 'iflag=direct', 'status=none',
        'count=%d' % (len(img) >> 20)], stdout=subprocess.PIPE, check=True).stdout
        for dev, img in zip((VDA, VDB), imgs)]

def mount(what, *opts, quiet=False):
    global extra, ring
    run('dmesg', '-C')
    r = run('mount', '-t', 'advfs', *opts, *extra, VDA, M)
    at = re.search(r'log: (\d+) pages at block (\d+)', run('dmesg').stdout)
    ring = [int(x) * 8192 for x in at.groups()] if at else None
    if r.returncode:
        if not quiet:
            fail('%s: no mount: %s\n%s' % (what, r.stdout.strip(), run('dmesg').stdout[-600:]))
        return False
    line = [l for l in open('/proc/mounts') if ' ' + M + ' ' in l][-1]
    if '-r' not in opts and ' rw' not in line:
        fail('%s: mounted read-only' % what)
        umount()
        return False
    return True

def umount():
    r = run('umount', M)
    if r.returncode:
        sys.exit('umount: ' + r.stdout)

def crash():
    os.sync()
    fd = os.open(M, os.O_RDONLY)
    fcntl.ioctl(fd, 0x8004587d, struct.pack('I', 2))    # as if the power failed
    os.close(fd)
    umount()

FSCK = '/opt/advfs/fsck_advfs'
REPLAY = '/opt/advfs/advfs-replay'
new_fsck = '-n ' in run(FSCK).stdout       # else it knows no other options
def fsck(n):
    """The errors it reports"""
    r = run(FSCK, *(['-n'] if new_fsck else []), *(VDA, VDB)[:n])
    if r.returncode and 'ERR' not in r.stdout:
        return {r.stdout[-700:]}
    return {l for l in r.stdout.splitlines() if 'ERR' in l}
def clean(what, n, known):
    new = fsck(n) - known
    if new:
        fail('%s: fsck: %s' % (what, '\n'.join(sorted(new)[:8])))

def listing():
    r = run('python3', '/images/list.py', M)
    return dict((l.split('|')[0], l) for l in r.stdout.splitlines())

def same(what, want, but=()):
    have = listing()
    diff = [k for k in sorted(set(have) | set(want))
            if have.get(k) != want.get(k) and k not in but]
    if diff:
        fail('%s: %d files are different' % (what, len(diff)))
        for k in diff[:4]:
            print('   was', str(want.get(k))[:230])
            print('   is ', str(have.get(k))[:230], flush=True)
    return have

def change(old):
    """Something new, and changes to what is there. Returns what has changed."""
    names = [k for k, l in old.items() if l.split('|')[1:2] == ['f'] and
             int(l.split('|')[5]) in (1, 8193, 70000, 100000)]
    want = {}
    for k in names:
        with open(M + k, 'rb') as f:
            b = bytearray(f.read())
        n = len(b)
        fd = os.open(M + k, os.O_RDWR)
        os.pwrite(fd, b'end' * 9000, n)
        os.pwrite(fd, b'middle', n // 2)
        os.close(fd)
        b += b'end' * 9000
        b[n // 2:n // 2 + 6] = b'middle'
        want[k] = bytes(b)
    for i in range(60):
        k = '/after-%d' % i
        want[k] = b'after %d ' % i * (i * 200)
        with open(M + k, 'wb') as f:
            f.write(want[k])
            if i % 5 == 0:
                os.fsync(f.fileno())
    for i in range(0, 60, 7):
        os.unlink(M + '/after-%d' % i)
        del want['/after-%d' % i]
    if names:
        os.link(M + names[0], M + '/after-link')
        want['/after-link'] = want[names[0]]
        os.unlink(M + '/after-link')
        del want['/after-link']
    return want

def changed(what, want):
    for k, b in want.items():
        try:
            with open(M + k, 'rb') as f:
                if f.read() != b:
                    fail('%s: %s has other contents' % (what, k))
        except OSError as e:
            fail('%s: %s: %s' % (what, k, e))

def without(imgs):
    """All but the journal, the marks in it can be written again"""
    b = bytearray(imgs[0])
    if ring:
        b[ring[1]:ring[1] + ring[0]] = bytes(ring[0])
    return [bytes(b)] + imgs[1:]

def old_volume(name, imgs, want, dirty, known=()):
    """known are errors that the old module has left"""
    global extra
    n, start, began = len(imgs), bad, time.time()
    extra = ['-o', 'volumes=' + VDB] if n > 1 else []
    header = imgs[0][ROOT:ROOT + 60]
    put(imgs)
    if not dirty:
        run('blockdev', '--setro', VDA, VDB)
        if mount(name + ', read-only disk', '-r'):
            same(name + ', read-only disk', want)
            umount()
        run('blockdev', '--setrw', VDA, VDB)
        if get(imgs) != imgs:
            fail(name + ': something has written to a read-only disk')
    if mount(name + ', read-only', '-r'):
        same(name + ', read-only', want)
        umount()
        if not dirty and without(get(imgs)) != without(imgs):
            fail(name + ': a read-only mount has written to it')
    put(imgs)
    if not mount(name):
        return
    same(name, want)
    umount()
    clean(name, n, set(known))
    if not mount(name + ', again'):
        return
    new = change(want)
    but = set(new) | {'/'} | {'/after-%d' % i for i in range(60)}
    now = same(name + ', changed', want, but)
    changed(name + ', changed', new)
    crash()
    if not mount(name + ', crash'):
        return
    same(name + ', crash', now)
    changed(name + ', crash', new)
    umount()
    clean(name + ', crash', n, set(known))
    if mount(name + ', last'):
        same(name + ', last', now)
        umount()
    if get(imgs)[0][ROOT:ROOT + 60] != header:
        fail(name + ': the header of the volume has changed')
    print('ok  ' if bad == start else 'BAD ', name, len(want), 'files, %d s' % (time.time() - began), flush=True)

def crc32c(b):
    crc = 0xffffffff
    for x in b:
        crc ^= x
        for _ in range(8):
            crc = crc >> 1 ^ (0x82f63b78 if crc & 1 else 0)
    return crc ^ 0xffffffff

def with_header(img, magic=MAGIC, version=4):
    img = bytearray(img)
    struct.pack_into('<II', img, ROOT, magic, version)
    struct.pack_into('<I', img, ROOT + 60, crc32c(img[ROOT:ROOT + 60]))
    return img

def load(name):
    with lzma.open('/images/%s.img.xz' % name) as f:
        return f.read()

def load_list(path):
    return dict((l.split('|')[0], l) for l in open(path).read().splitlines())

known = {
    # The first module did not write the end of the list of extents, and left
    # an old end in the list of free tags
    '9afbe82.clean': ['[ERR]  tag directory page 0: the free list has two different heads',
                      '[ERR]  tag 5 has a last extent without an end, behind page 1',
                      '[ERR]  tag 10 has a last extent without an end, behind page 62'],
}
for path in sorted(glob.glob('/images/*.list')):
    name = os.path.basename(path)[:-5]
    if name.startswith('tru64'):
        continue
    parts = [name + '.1', name + '.2'] if os.path.exists('/images/%s.1.img.xz' % name) else [name]
    put([bytes(1 << 26)] * 2)
    old_volume(name, [load(p) for p in parts], load_list(path),
               not name.endswith('clean'), known.get(name, ()))
extra = []

# mkfs has never made version 3 of this layout, only Tru64 has one
name = '9afbe82.clean'
v = bytes(with_header(load(name), version=3))
put([v])
for opts in ([], ['-r'], ['-o', 'format=linux']):
    if mount(name + ' as version 3', *opts, quiet=True):
        fail('version 3 of our layout: mounted with %s' % opts)
        umount()
if get([v])[0] != v:
    fail('version 3 of our layout: written to')

# Version 5 will keep a copy of its header in block 24. It stays there if the
# volume is made again as version 4, and must not matter then.
name = '41b2490.clean'
img, want = bytearray(load(name)), load_list('/images/%s.list' % name)
copy = with_header(img, 0x53466441, 5)[ROOT:ROOT + 8192]
img[24 * 8192:25 * 8192] = copy
old_volume(name + ' with a copy of version 5', [bytes(img)], want, False)

print('== with the signature of Tru64 as well')
name = '41b2490.clean'
img, want = load(name), load_list('/images/%s.list' % name)
both = bytearray(img)
struct.pack_into('<I', both, TRU64_AT, MAGIC)
put([both])
if mount('both', quiet=True):
    fail('both signatures: mounted without format=')
    umount()
if mount('format=linux', '-o', 'format=linux'):
    same('format=linux', want)
    changed('format=linux', change(want))
    umount()

print('== version 5 is refused, and nothing is written to it')
V5 = 0x53466441
new = with_header(img, V5, 5)
other = new[:]                  # an upgrade that has stopped behind the header
struct.pack_into('<I', other, ROOT + 1372, 0)
tru64 = other[:]                # made on a disk that was one of Tru64
struct.pack_into('<I', tru64, TRU64_AT, MAGIC)
os.makedirs('/tmp/salvage', exist_ok=True)
for name, v in (('version 5', other), ('version 5, old second signature', new),
                ('version 5, signature of Tru64', tru64)):
    put([v])
    for opts in ([], ['-r'], ['-o', 'format=linux'], ['-r', '-o', 'norecovery']):
        if mount(name, *opts, quiet=True):
            fail('%s: mounted with %s' % (name, opts))
            umount()
            continue
        log = run('dmesg').stdout
        if 'version 5' not in log and 'signature' not in log:
            fail('%s: no message that says why: %s' % (name, log))
    # -y would make it version 4 again
    cmds = [[FSCK, *opts, VDA] for opts in (['-n'], ['-p'], ['-y'], ['-S', '/tmp/salvage'])]
    cmds += [[REPLAY, VDA, *opts] for opts in (['scan'], ['replay'])]
    for cmd in cmds if new_fsck else [[FSCK, VDA]]:
        r = run(*cmd)
        if new_fsck and 'version 5' not in r.stdout:
            fail('%s: %s does not say why: %s' % (name, ' '.join(cmd), r.stdout[-300:]))
        if r.returncode == 0:
            fail('%s: %s has no error: %s' % (name, ' '.join(cmd), r.stdout[-300:]))
        if get([v])[0] != v:
            fail('%s: %s has written to it' % (name, ' '.join(cmd)))
            put([v])
    if get([v])[0] != v:
        fail('%s: written to' % name)

print('== volumes of Tru64')
for path in sorted(glob.glob('/images/tru64-*.list')):
    case, fileset = os.path.basename(path)[:-5].rsplit('.', 1)
    v = load(case)
    put([v])
    if not mount(case, '-r', '-o', 'fileset=' + fileset):
        continue
    # These listings have no attributes, and an MD5 of the plain contents
    have = run('python3', '/images/list.py', M, 'plain').stdout.splitlines()
    want = open(path, encoding='utf-8', errors='replace').read().splitlines()
    if sorted(have) != sorted(want):
        fail('%s: other files' % case)
        print('\n'.join(sorted(set(have) ^ set(want))[:6]))
    umount()
    if get([v])[0] != v:
        fail(case + ': written to')

print('== version 1 of Tru64, which is a guess')
v = bytearray(load('tru64-v2-frags'))
number, = struct.unpack_from('<I', v, 32 * 512 + 12)
if number >> 27 != 2:
    sys.exit('no version 2')
struct.pack_into('<I', v, 32 * 512 + 12, number & (1 << 27) - 1 | 1 << 27)
v = bytes(v)
put([v])
if mount('version 1', '-r', quiet=True):
    fail('version 1: mounted without the option')
    umount()
elif 'experimental' not in run('dmesg').stdout:
    fail('version 1: no hint at the option')
if mount('version 1', '-r', '-o', 'experimental'):
    if 'is a guess' not in run('dmesg').stdout:
        fail('version 1: no warning')
    have = run('python3', '/images/list.py', M, 'plain').stdout.splitlines()
    want = open('/images/tru64-v2-frags.frags.list').read().splitlines()
    if sorted(have) != sorted(want):
        fail('version 1: other files')
    os.makedirs('/mnt/again', exist_ok=True)
    if run('mount', '-t', 'advfs', '-r', VDA, '/mnt/again').returncode == 0:
        fail('version 1: mounted again without the option')
        run('umount', '/mnt/again')
    umount()
if get([v])[0] != v:
    fail('version 1: written to')
print('%d failures' % bad)
sys.exit(bad != 0)
P
