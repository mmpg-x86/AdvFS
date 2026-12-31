#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A file gets shorter by a hole at its end, and then new blocks. If the power
# fails before its size is stored, what was in the blocks before must not be
# seen. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/crash-hole.sh
set -u
D=/dev/vda M=/mnt/test
umount $M 2>/dev/null
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && F=-F
/opt/advfs/mkfs_advfs ${F:-} -s 100m -d hole -f default $D > /dev/null || exit 1
cat > /tmp/hole.py <<'P'
import mmap, os, subprocess, sys
D, M, SIZE, PG = '/dev/vda', '/mnt/test', 100 << 20, 8192
bad = 0

def run(*cmd):
    subprocess.run(cmd, check=True)

def mount():
    run('mount', '-t', 'advfs', D, M)

def get():
    """What the device has, not what is in its page cache"""
    buf = mmap.mmap(-1, SIZE)
    fd = os.open(D, os.O_RDONLY | os.O_DIRECT)
    at = 0
    while at < SIZE:
        at += os.preadv(fd, [memoryview(buf)[at:at + (1 << 20)]], at)
    os.close(fd)
    return bytes(buf)

def put(img):
    with open(D, 'r+b') as f:
        f.write(img)
        os.fsync(f.fileno())

# No free block is empty
mount()
with open(M + '/file', 'wb'), open(M + '/old', 'wb', buffering=0) as f:
    try:
        while f.write(b'\xa5' * (1 << 20)):
            pass
    except OSError:
        pass
    os.fsync(f.fileno())
os.unlink(M + '/old')
run('umount', M)
clean = get()
if clean.count(b'\xa5' * 512) < 100000:
    sys.exit('FAIL: the free blocks are empty')

shown = 0
for keep, stored in (0, 5 * PG), (0, 77), (PG, 9 * PG), (PG + 100, 40 * PG + 5), (3 * PG, 3 * PG + 1):
    for how in 'write', 'append', 'behind', 'grow':
        put(clean)
        mount()
        path = M + '/file'
        with open(path, 'r+b', buffering=0) as f:
            f.write(b'k' * keep)
            os.truncate(path, stored)
            os.sync()
            os.truncate(path, keep)
            if how == 'grow':
                os.truncate(path, stored - 1)
            at = {'write': keep // PG * PG, 'append': keep, 'behind': keep + 2 * PG + 9, 'grow': keep}[how]
            os.pwrite(f.fileno(), b'n' * (2 * PG + 3), at)
            # The log, but not the file
            with open(M + '/other', 'w') as g:
                os.fsync(g.fileno())
            crash = get()
        run('umount', M)
        put(crash)
        mount()
        have = open(path, 'rb').read()
        if have.strip(b'kn\0'):
            i = next(i for i, c in enumerate(have) if c not in b'kn\0')
            print('FAIL: %d bytes and a hole up to %d, %s: %d bytes, old data at %d: %s' %
                  (keep, stored, how, len(have), i, have[i:i + 16]))
            bad += 1
        shown += 1
        run('umount', M)
print('%d crashes, %d failures' % (shown, bad))
sys.exit(bad != 0)
P
python3 -u /tmp/hole.py
