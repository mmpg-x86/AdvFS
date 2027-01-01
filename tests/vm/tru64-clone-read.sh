#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Files of a clone that cannot be read give an error, and never wrong data: the
# ones that lack blocks which are in the list of deleted files, and all of a clone
# that does not say of what. For scripts/qemu-xfstests.sh, with images that have to be
# named to get made:
#   cd tests/tru64-image && ./mktru64.py <dir> \
#       v{3,4}-cut-clone v{3,4}-bad-clone-{id,orig,list,prev}
#   ADVFS_TEST_IMAGES=<dir> scripts/qemu-xfstests.sh <bzImage> <advfs.ko> \
#       tests/vm/tru64-clone-read.sh
set -u
ls /images/*-cut-clone.img >/dev/null 2>&1 || exit 77
umount /mnt/test 2>/dev/null
cat > /tmp/clone.py <<'P'
import errno, glob, hashlib, mmap, os, subprocess, sys
DEV, M = '/dev/vda', '/mnt/test'
bad = 0

def fail(msg):
    global bad
    bad += 1
    print('FAIL: ' + msg)

def mount(opts):
    # With -w it does not try again without writing
    return subprocess.run(('mount', '-w' if 'tru64_write' in opts else '-r', '-t', 'advfs', '-o', opts, DEV, M),
                          stderr=subprocess.DEVNULL).returncode == 0

def md5(path, direct):
    fd = os.open(path, os.O_RDONLY | (os.O_DIRECT if direct else 0))
    try:
        buf, h, at = mmap.mmap(-1, 1 << 17), hashlib.md5(), 0
        while n := os.preadv(fd, [buf], at):
            h.update(buf[:n])
            at += n
            if at % 512:
                break
        return h.hexdigest()
    finally:
        os.close(fd)

def compare(what, listing, broken):
    """All files are as in the listing, but those in broken give an error"""
    n = 0
    for line in open(listing):
        path, kind, *_, want = line.rstrip('\n').split('|')
        if kind != 'f':
            continue
        n += 1
        for direct in False, True:
            try:
                got = md5(M + path, direct)
            except OSError as e:
                if direct and e.errno == errno.EINVAL:
                    continue            # not for this file
                got = errno.errorcode[e.errno]
            if got != ('EIO' if path in broken else want):
                fail('%s: %s has %s%s' % (what, path, got,
                     ', O_DIRECT' if direct else ''))
    if n < 10:
        fail('%s: only %d files' % (what, n))

for img in sorted(glob.glob('/images/v*-clone*.img')):
    name = os.path.basename(img)[:-4]
    damage = name.rpartition('-')[2] if '-bad-' in name else None
    with open(img, 'rb') as f, open(DEV, 'r+b') as d:
        d.write(f.read())
        d.flush()
        os.fsync(d.fileno())
    # Without a name it is the original, also if the clone is damaged
    for opts in 'nodev', 'fileset=orig':
        if not mount(opts):
            fail('%s: no mount with %s' % (name, opts))
            continue
        compare(name + ' ' + opts, img[:-4] + '.orig.list', ())
        subprocess.check_call(('umount', M))
    if mount('fileset=clone'):
        if damage in ('id', 'orig'):
            fail('%s: the clone can be mounted' % name)
        else:
            broken = ['/cut', '/cut2', '/twice', '/stripes']
            if damage:
                broken += ('/changed', '/copied', '/grown', '/stripes-copied',
                           '/quota.user', '/quota.group')
            compare(name + ' clone', img[:-4] + '.clone.list', broken)
        subprocess.check_call(('umount', M))
    elif damage not in ('id', 'orig'):
        fail('%s: no mount of the clone' % name)
    if mount('tru64_write,fileset=orig'):
        fail('%s: can be written' % name)
        subprocess.check_call(('umount', M))
    print(name)
sys.exit(bad != 0)
P
dmesg -C
python3 /tmp/clone.py || { dmesg | tail -n 40; exit 1; }
dmesg | grep -i 'clone' | sort | uniq -c | head -n 20
