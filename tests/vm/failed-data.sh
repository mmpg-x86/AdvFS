#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The data of new blocks at the end of a file cannot be written. The file must
# not get a size later that has these blocks in it, as they still have what
# another file has left there. For scripts/qemu-xfstests.sh, which runs it in a
# VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/failed-data.sh
# MKFS_OPTIONS are for mkfs.advfs.
set -u
umount /mnt/test 2>/dev/null
cat > /tmp/failed.py <<'P'
import errno, fcntl, os, struct, subprocess, sys
VDA, DEV, M, PG = '/dev/vda', '/dev/mapper/failed', '/mnt/test', 8192
OTHER, OWN = b'other file data ', b'mine '
USED = 100 << 20           # the file gets its blocks there
bad = 0

def fail(msg):
    global bad
    bad += 1
    print('FAIL: ' + msg, flush=True)

def run(*cmd, **kw):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)
    if r.returncode:
        sys.exit('FAIL: %s: %s' % (' '.join(cmd), r.stdout))

size = int(subprocess.check_output(['blockdev', '--getsz', VDA]))

def switch(broken):
    """The disk, with sectors that cannot be written"""
    table, at = '', 0
    for a, n in sorted(broken):
        if a > at:
            table += '%d %d linear %s %d\n' % (at, a - at, VDA, at)
        table += '%d %d error\n' % (a, n)          # not flakey, which fails each flush
        at = a + n
    table += '%d %d linear %s %d\n' % (at, size - at, VDA, at)
    if os.path.exists(DEV):
        run('dmsetup', 'suspend', '--nolockfs', 'failed')
        run('dmsetup', 'load', 'failed', input=table)
        run('dmsetup', 'resume', 'failed')
    else:
        run('dmsetup', 'create', 'failed', input=table)

def blocks(fd, start):
    """Where the file has its blocks from there on, without a sync"""
    arg = bytearray(struct.pack('<QQIIII', start, 1 << 60, 0, 0, 100, 0) + bytes(5600))
    fcntl.ioctl(fd, 0xC020660B, arg)
    out = []
    for i in range(struct.unpack_from('<I', arg, 20)[0]):
        logical, physical, length = struct.unpack_from('<QQQ', arg, 32 + 56 * i)
        skip = max(start - logical, 0)
        out.append(((physical + skip) // 512, (length - skip) // 512))
    return out

def try_fsync(fd):
    try:
        os.fsync(fd)
    except OSError as e:
        return e.errno
    return 0

f = M + '/file'
for how in 'fsync', 'sync', 'write again', 'evicted':
    # Every block has something of another file in it
    with open(VDA, 'r+b') as d:
        for i in range(0, USED, 1 << 20):
            d.write(OTHER * 65536)
        os.fsync(d.fileno())
    switch([])
    run('sh', '-c', 'mkfs.advfs $MKFS_OPTIONS ' + DEV)
    run('mount', '-t', 'advfs', DEV, M)
    fd = os.open(f, os.O_RDWR | os.O_CREAT, 0o644)
    old = OWN * 5000
    os.pwrite(fd, old, 0)
    os.fsync(fd)
    first = (len(old) + PG - 1) // PG * PG
    os.pwrite(fd, OWN * 60000, len(old))
    where = blocks(fd, first)
    if not where or max(a + n for a, n in where) * 512 > USED:
        sys.exit('FAIL: the new blocks of the file: %s' % where)
    switch(where)
    if how != 'fsync':
        run('sh', '-c', 'sync; true')
    if try_fsync(fd) != errno.EIO:
        fail(how + ': no error from fsync')
    switch([])
    # The disk is good again. All of these store the inode.
    if how == 'evicted':
        os.close(fd)
        run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
        fd = os.open(f, os.O_RDWR)
    for mode in 0o600, 0o640:
        os.fchmod(fd, mode)
        if how == 'write again':
            os.pwrite(fd, OWN * 100, os.fstat(fd).st_size)
        run('sync')
        try_fsync(fd)
    os.close(fd)
    run('umount', M)
    run('mount', '-t', 'advfs', DEV, M)
    with open(f, 'rb') as x:
        have = x.read()
    print('%s: %d bytes, %d of them synced before' % (how, len(have), len(old)), flush=True)
    if OTHER in have:
        fail('%s: %d bytes, with old contents of the disk at %d' % (how, len(have), have.find(OTHER)))
    if have[:len(old)] != old:
        fail(how + ': the data from before are wrong')
    if os.stat(f).st_mode & 0o777 not in (0o600, 0o640, 0o644):
        fail(how + ': mode %o' % os.stat(f).st_mode)
    # A new inode works again
    with open(f, 'r+b') as x:
        x.truncate(len(old))
        x.seek(len(old))
        x.write(OWN * 9000)
        x.flush()
        if try_fsync(x.fileno()):
            fail(how + ': fsync after all is good again')
    run('umount', M)
    run('mount', '-t', 'advfs', DEV, M)
    if open(f, 'rb').read() != old + OWN * 9000:
        fail(how + ': new data are lost')
    run('umount', M)
    r = subprocess.run(['fsck_advfs', '-n', DEV], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        fail('%s: fsck: %s' % (how, r.stdout[-500:]))
    run('dmsetup', 'remove', 'failed')
print('%d failures' % bad)
sys.exit(bad != 0)
P
python3 -u /tmp/failed.py
