# SPDX-License-Identifier: GPL-2.0-only
# fill.py <directory> base|more [simple]: files for make.sh. "simple" is for the
# first module, which had no directories below the first and no attributes.
import os, random, sys

top, what = sys.argv[1:3]
simple = len(sys.argv) > 3

def data(tag, n):
    b = ('%s %s ' % (what, tag)).encode()
    return (b * (n // len(b) + 1))[:n]

def write(name, off, n, sync=False):
    fd = os.open(os.path.join(top, name), os.O_CREAT | os.O_RDWR, 0o640)
    os.pwrite(fd, data(name, n), off)
    if sync:
        os.fsync(fd)
    os.close(fd)

def base():
    for n in (0, 1, 100, 8191, 8192, 8193, 70000, 500000):
        write('size-%d' % n, 0, n)
    os.symlink('size-1', top + '/symlink')
    os.link(top + '/size-100', top + '/hardlink')
    os.chown(top + '/size-1', 1000, 70000)
    os.chmod(top + '/size-1', 0o4711)
    if simple:
        return
    # Many extents, with holes
    for i in range(120):
        write('extents-a', i * 16384, 8192, True)
        write('extents-b', i * 24576, 5000, True)
    write('far', 5 << 30, 100)
    os.mkdir(top + '/dir', 0o750)
    long = 'dir/a name that is a bit longer than others %d'
    for i in range(200):
        write(long % i, 0, i % 50)
    for i in range(0, 200, 3):
        os.unlink(os.path.join(top, long % i))
    os.mkdir(top + '/dir/sub')
    write('dir/sub/' + 'n' * 250, 0, 300)
    os.symlink('/' + 'long/' * 100, top + '/symlink-long')
    os.mknod(top + '/null', 0o20666, os.makedev(1, 3))
    os.mkfifo(top + '/fifo')
    os.setxattr(top + '/size-100', 'user.short', b'value')
    os.setxattr(top + '/size-100', 'user.long', data('x', 1000))
    for n in ('size-1', 'size-8193'):
        os.utime(top + '/' + n, ns=(10**18, 10**18 + 123456789))

def more():
    """The last change has to be one that is in the journal when it returns"""
    # The journal goes around the ring
    for i in range(150):
        write('again', i % 7 * 9000, 700, True)
    for i in range(12):
        write('new-%d' % i, i * 3000, 9000, True)
    os.rename(top + '/new-3', top + '/renamed')
    os.unlink(top + '/new-5')
    os.mkdir(top + '/new-dir')
    write('size-70000', 60000, 40000, True)
    fd = os.open(top + '/size-500000', os.O_RDWR)
    os.ftruncate(fd, 200000)
    os.fsync(fd)
    os.close(fd)
    write('last', 0, 20000, True)
    fd = os.open(top, os.O_RDONLY)
    os.fsync(fd)
    os.close(fd)

{'base': base, 'more': more}[what]()
