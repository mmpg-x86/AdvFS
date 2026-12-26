# SPDX-License-Identifier: GPL-2.0-only
# fill.py <directory> <call>: files for make.sh, all that version 4 can have
import errno, os, random, socket, stat, sys

top, what = sys.argv[1:3]
random.seed(7)

def write(name, off, n, sync=False):
    fd = os.open(top + '/' + name, os.O_RDWR | os.O_CREAT, 0o644)
    os.pwrite(fd, name[-1:].encode() * n, off)
    if sync:
        os.fsync(fd)
    os.close(fd)

def attr(name, key, value):
    os.setxattr(top + '/' + name, key, value, follow_symlinks=False)

def run(cmd):
    if os.system(cmd.replace('@', top + '/')) != 0:
        sys.exit('failed: ' + cmd)

def kinds():
    # Sizes around the ends of blocks and pages, holes, and blocks behind the end
    write('one', 0, 1)
    write('empty', 0, 0)
    for n in (4095, 4096, 4097, 8191, 8192, 8193, 12288, 12289, 100000):
        write('s%d' % n, 0, n)
    write('hole', 1 << 30, 5000)
    write('hole', 40000, 10)
    write('far', 1 << 40, 100)
    write('onlyhole', 0, 0)
    os.truncate(top + '/onlyhole', 1 << 33)
    write('keep', 0, 10)
    run('fallocate -l 1000000 @alloc && fallocate -n -l 3000000 @keep && fallocate -n -l 100000 @s4097')

    os.mkdir(top + '/d')
    os.mkdir(top + '/d/e')
    os.chmod(top + '/d/e', 0o3751)
    os.chown(top + '/d', 1000, 2000)
    os.link(top + '/one', top + '/d/one2')
    os.link(top + '/one', top + '/d/e/one3')
    for n in (1, 59, 60, 200, 1000, 3000, 4095):
        os.symlink('t' * n if n < 250 else '/'.join(['u' * 100] * 50)[:n], top + '/l%d' % n)
    for i, dev in enumerate(((1, 3), (8, 17), (200, 70000), (4095, 1048575), (0, 0))):
        os.mknod(top + '/c%d' % i, 0o600 | stat.S_IFCHR, os.makedev(*dev))
        os.mknod(top + '/b%d' % i, 0o640 | stat.S_IFBLK, os.makedev(*dev))
    os.mkfifo(top + '/fifo')
    socket.socket(socket.AF_UNIX).bind(top + '/sock')

    for i in range(60):
        write('d/x%d' % i, 0, i * 300)
        for k in range(i % 7):
            attr('d/x%d' % i, 'user.k%d' % k, bytes([65 + k]) * (i * k * 3 % 1500))
    # 1500 is about the most that version 4 can have
    for n in (0, 1, 200, 240, 250, 1000, 1024, 1025, 1500):
        write('v%d' % n, 0, 10)
        attr('v%d' % n, 'user.value', random.randbytes(n))
    write('many', 0, 100)
    for k in range(120):
        attr('many', 'user.name-%d-%s' % (k, 'n' * k), b'v' * k)
    attr('many', 'trusted.t', b'root')
    attr('many', 'security.capability', bytes.fromhex('01000002' + '00040000' + '00' * 12))
    attr('d', 'user.dir', b'folder')
    attr('fifo', 'trusted.f', b'q')
    attr('l3000', 'trusted.f', b'z' * 100)
    run('setfacl -m u:77:rw,g:88:r,u:99:- @s8192 && setfacl -m u:5:rwx @d && setfacl -d -m u:6:rx,g:7:w @d')
    run('chattr +i @s4096 && chattr +a @s8191 && chattr +d @s8193')
    os.utime(top + '/s12288', ns=(-10**18 + 5, 4 * 10**18 + 123456789))
    for n in range(0, 0o10000, 0o437):
        write('m%o' % n, 0, 3)
        os.chmod(top + '/m%o' % n, n)

def names(count):
    """A large folder with free numbers and long names, and a deep one"""
    def name(i):
        return top + '/big/file-%d-%s' % (i, 'y' * (i % 180))
    os.mkdir(top + '/big')
    for i in range(count):
        os.close(os.open(name(i), os.O_CREAT, 0o600))
    for i in range(0, count, 7):
        os.unlink(name(i))
    for i in range(500):
        write('big/again%d' % i, 0, 100)
    path = top
    for i in range(300):
        path += '/d'
        os.mkdir(path)

def pieces(pages):
    """Two files whose pages take turns, one of them with holes"""
    f = [os.open(top + '/f%d' % i, os.O_RDWR | os.O_CREAT) for i in range(3)]
    for i in range(pages):
        for k, fd in enumerate(f):
            os.pwrite(fd, bytes([48 + k]) * 8192, i * 8192 * (1 + (k == 2)))
            os.fsync(fd)
    os.unlink(top + '/f1')

def full(nth):
    i = 0
    try:
        while True:
            write('p%d' % i, 0, 8192 * (1 + i % 3), i % 50 == 0)
            i += 1
    except OSError as e:
        if e.errno != errno.ENOSPC:
            raise
    os.sync()
    for k in range(0, i, nth):
        os.unlink(top + '/p%d' % k)

eval(what)
os.sync()
