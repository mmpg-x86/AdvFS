#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Blocks close to the last number that a volume of version 4 can have. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/large-volume.sh
#
# The volume is a sparse file of almost 32 TiB. New files would go to its
# start, so the bitmap gets the bits of all blocks but the last ones.
set -u
exec python3 - <<'P'
import fcntl, os, random, struct, subprocess, sys

IMG, M, PG = '/mnt/scratch/large', '/mnt/test', 8192
BITS = (PG - 8) * 8
SIZE = (32 << 40) - (8 << 30)
LAST = SIZE // PG
FREE = LAST - 300000
random.seed(1)
bad = 0

def run(*cmd, ok=True):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if ok and r.returncode:
        sys.exit('%s: %s%s' % (' '.join(cmd), r.stdout, r.stderr))
    return r

def check(good, *msg):
    global bad
    if not good:
        bad += 1
        print('FAIL:', *msg)

def fiemap(path):
    with open(path, 'rb') as f:
        buf = bytearray(struct.pack('=QQLLLL', 0, 1 << 62, 1, 0, 500, 0) +
            bytes(56 * 500))
        fcntl.ioctl(f, 0xC020660B, buf)
    n = struct.unpack_from('=L', buf, 20)[0]
    return [struct.unpack_from('=QQQ', buf, 32 + 56 * i) for i in range(n)]

def mount():
    run('mount', '-t', 'advfs', LOOP, M)

run('mount', '-t', 'tmpfs', '-o', 'size=2g', 'none', '/mnt/scratch')
with open(IMG, 'wb') as f:
    f.truncate(SIZE)
LOOP = run('losetup', '-f', '--show', IMG).stdout.strip()
force = ['-F'] if '-F' in run('/opt/advfs/mkfs_advfs', ok=False).stderr else []
run('/opt/advfs/mkfs_advfs', *force, '-d', 'large', '-f', 'default', LOOP)
mount()                 # makes the journal
run('umount', M)

# The run of the bitmap is in cell 1 of the block behind the reserved ones
with open(LOOP, 'r+b', buffering=0) as f:
    f.seek(32 * PG)
    cell = f.read(PG)[16 + 292:][:292]
    end = struct.pack('<L', 0xffffffff)
    for i in range(0, 276, 2):
        page0, blk, pages, term = struct.unpack_from('<4L', cell, i)
        if page0 == 0 and term == 0xffffffff and pages == -(-LAST // BITS):
            break
    else:
        sys.exit('no bitmap found')
    full = bytes(8) + b'\xff' * (PG - 8)
    for p in range(FREE // BITS + 1):
        f.seek((blk + p) * PG)
        page = bytearray(full if p < FREE // BITS else f.read(PG))
        if p == FREE // BITS:
            for bit in range(FREE % BITS):
                page[8 + bit // 8] |= 1 << bit % 8
        f.seek((blk + p) * PG)
        f.write(page)
    os.fsync(f.fileno())

mount()
free = os.statvfs(M).f_bfree
check(290000 < free <= 300000, 'free blocks:', free)

have = {}
def write(name, pages):
    data = {p: random.randbytes(PG) for p in pages}
    with open(M + '/' + name, 'wb') as f:
        for p in pages:
            f.seek(p * PG)
            f.write(data[p])
    have[name] = data

def compare(when):
    for name, data in have.items():
        with open(M + '/' + name, 'rb') as f:
            for p in data:
                f.seek(p * PG)
                check(f.read(PG) == data[p], when, name, 'page', p)

write('one', range(2000))
write('pieces', range(0, 1200, 3))
# The last page that a file can have
write('far', [0, 1 << 31, (1 << 32) - 2])
for i in range(300):
    write('small%d' % i, [0])
os.mkdir(M + '/dir')
for i in range(500):
    os.close(os.open('%s/dir/%0100d' % (M, i), os.O_CREAT | os.O_WRONLY))
os.sync()
for name in ('one', 'pieces', 'far', 'small7'):
    for pos, at, size in fiemap(M + '/' + name):
        check(FREE <= at // PG and at + size <= SIZE, name, 'at', at)

with open('/proc/sys/vm/drop_caches', 'w') as f:
    f.write('3')
compare('cached maps:')
run('umount', M)
mount()
compare('after a mount:')
check(len(os.listdir(M + '/dir')) == 500, 'names')

# Changes of maps that are on disk: a hole, a cut and a move
fd = os.open(M + '/one', os.O_RDWR)
run('fallocate', '-p', '-o', str(100 * PG), '-l', str(50 * PG), M + '/one')
for p in range(100, 150):
    have['one'][p] = bytes(PG)
os.ftruncate(fd, 1500 * PG)
for p in range(1500, 2000):
    del have['one'][p]
os.close(fd)
run('fallocate', '-c', '-o', '0', '-l', str(3 * PG), M + '/pieces')
have['pieces'] = {p - 3: d for p, d in have['pieces'].items() if p}
run('fstrim', M)
compare('after changes:')
run('umount', M)
mount()
compare('after changes and a mount:')

for name in have:
    os.unlink(M + '/' + name)
run('rm', '-r', M + '/dir')
os.sync()
run('umount', M)
mount()
now = os.statvfs(M).f_bfree
check(free - now < 100, 'free blocks at the end: %d of %d' % (now, free))
run('umount', M)
print(bad, 'failures')
sys.exit(bad != 0)
P
