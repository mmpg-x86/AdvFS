#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""damage.py -- mount damaged volumes of version 5, and keep those that harm the kernel

damage.py guest <folder> <seed> <seconds> <KiB of a block>
    Runs in a VM, from tests/vm/v5-damage.sh. Fills a new volume, and saves it in
    the folder as it is after an unmount (clean.img) and while it is mounted
    (dirty.img). Then each round changes some bytes in one of them, makes the
    checksums right again and uses the volume. What a round changes is in now.patch
    in the folder before the mount, so it is still there after a crash. It
    gets the name <what>-<round>.patch if something went wrong.
damage.py apply <base image> <patch> <new image>
    Make the image of a round.
damage.py make <base image> <patch> <seed>
    Write only the patch of a round, to try this program without a VM.
"""
import os
import random
import re
import signal
import stat
import struct
import subprocess
import sys
import time

MAGICS = (b"AV5C", b"AV5M", b"AV5F", b"AV5T", b"AV5B", b"AV5S", b"AV5D",
          b"AV5W", b"AV5Q")
HDR_POS, HDR_NEAR = 131072, 196608
PG = 4096                       # of the log
# As KERNEL_BUG_PAT in scripts/qemu-lib.sh
BUGS = re.compile(r"BUG:|WARNING:|KASAN:|UBSAN:|Oops:|possible circular locking|"
                  r"inconsistent lock state|possible recursive locking|"
                  r"suspicious RCU usage|general protection|unable to handle|"
                  r"null-ptr-deref|blocked for more than|soft lockup|Kernel panic")
MNT = "/mnt/test"

TABLE = []
for _i in range(256):
    for _ in range(8):
        _i = _i >> 1 ^ (0x82F63B78 if _i & 1 else 0)
    TABLE.append(_i)


def crc32c(data):
    c, table = 0xFFFFFFFF, TABLE
    for x in data:
        c = c >> 8 ^ table[(c ^ x) & 255]
    return c ^ 0xFFFFFFFF


class Image:
    """The parts of an image that are not a hole"""

    def __init__(self, path):
        self.parts = []
        with open(path, "rb") as f:
            self.size = os.fstat(f.fileno()).st_size
            at = 0
            while True:
                try:
                    at = os.lseek(f.fileno(), at, os.SEEK_DATA)
                except OSError:
                    break
                end = os.lseek(f.fileno(), at, os.SEEK_HOLE)
                f.seek(at)
                self.parts.append((at, f.read(end - at)))
                at = end

    def write(self, path, patch):
        with open(path, "wb") as f:
            f.truncate(self.size)
            for at, data in self.parts + sorted(patch.items()):
                f.seek(at)
                f.write(data)

    def get(self, at, n):
        out = bytearray(n)
        for start, data in self.parts:
            a, b = max(at, start), min(at + n, start + len(data))
            if a < b:
                out[a - at:b - at] = data[a - start:b - start]
        return out


def write_patch(path, patch, text):
    """Lines of text, an empty one, and then offset, length and bytes"""
    with open(path, "wb") as f:
        f.write(text.encode() + b"\n\n")
        for at, data in sorted(patch.items()):
            f.write(struct.pack("<QI", at, len(data)) + data)
        f.flush()
        os.fsync(f.fileno())


def read_patch(path):
    with open(path, "rb") as f:
        text, data = f.read().split(b"\n\n", 1)
    patch, at = {}, 0
    while at < len(data):
        pos, n = struct.unpack_from("<QI", data, at)
        patch[pos] = data[at + 12:at + 12 + n]
        at += 12 + n
    return patch, text.decode()


class Volume:
    """An image, and where its metadata is"""

    def __init__(self, path):
        self.img = img = Image(path)
        hdr = img.get(HDR_POS, 512)
        self.size, = struct.unpack_from("<I", hdr, 64)
        self.far, = struct.unpack_from("<Q", hdr, 128)
        blk, cnt = struct.unpack_from("<QQ", hdr, 104)
        log, end = blk * self.size, (blk + cnt) * self.size
        self.blocks, pages = {}, []
        for start, data in img.parts:
            for i in range(-start % PG, len(data) - 63, PG):
                at = start + i
                if log <= at < end:
                    if data[i:i + 4] == b"AVLP" and i + PG <= len(data):
                        pages.append(at)
                elif at >= 262144 and at % self.size == 0 and data[i:i + 4] in MAGICS \
                        and struct.unpack_from("<Q", data, i + 24)[0] & (1 << 52) - 1 \
                        == at // self.size:
                    self.blocks.setdefault(data[i:i + 4], []).append(at)
        # The segments of the newest epoch in the log, each a list of its pages
        segs = {}
        for at in pages:
            epoch, seq, index = struct.unpack("<QQI", img.get(at + 24, 20))
            segs.setdefault((epoch, seq), {})[index] = at
        top = max(segs, default=(0, 0))[0]
        self.segs = [(seq, [p[i] for i in sorted(p)]) for (epoch, seq), p in
                     sorted(segs.items()) if epoch == top]

    def seal_log(self, changed):
        """The checksums of all segments from the first changed page on"""
        first = min(i for i, (_, pages) in enumerate(self.segs)
                    if any(p in changed for p in pages))
        last_seq = last = None
        for seq, pages in self.segs[max(first - 1, 0):]:
            crcs = b""
            for n, at in enumerate(pages):
                b = changed.get(at) or self.img.get(at, PG)
                if n == 0 and last_seq == seq - 1:
                    struct.pack_into("<I", b, 64 + 28, last)
                if n == len(pages) - 1:
                    struct.pack_into("<I", b, PG - 32 + 24, crc32c(crcs) if crcs else 0)
                b[4:8] = bytes(4)
                last = crc32c(b)
                struct.pack_into("<I", b, 4, last)
                crcs += b[4:8]
                changed[at] = b
            last_seq = seq


def number(rnd, old):
    return rnd.choice((
        0, 1, old + 1, old - 1, old * 2, old ^ 1 << rnd.randrange(64),
        (1 << rnd.randrange(65)) - rnd.randrange(3), rnd.randrange(16),
        rnd.randrange(1 << 16), rnd.randrange(1 << 64), 1 << 52 | rnd.randrange(4096)
    )) & (1 << 64) - 1


def change(rnd, b, first, end):
    """Another number somewhere in b, mostly where there is one"""
    size = rnd.choice((1, 2, 4, 4, 8, 8))
    for _ in range(300):
        at = rnd.randrange(first, end - 7) // size * size
        if at >= first and (any(b[at:at + size]) or rnd.random() < 0.02):
            break
    old = int.from_bytes(b[at:at + size], "little")
    b[at:at + size] = (number(rnd, old) & (1 << 8 * size) - 1).to_bytes(size, "little")
    return at


def damage(vol, rnd):
    """What to change in the image, and a text that tells it"""
    patch, text = {}, []
    many = rnd.choice((1, 1, 1, 2, 3, 8))
    what = rnd.random()
    if vol.segs and what < 0.25:
        for _ in range(many):
            at = rnd.choice(rnd.choice(vol.segs)[1])
            b = patch.setdefault(at, vol.img.get(at, PG))
            text.append(f"log page at {at}: +{change(rnd, b, 24, PG)}")
        vol.seal_log(patch)
    elif what < 0.33:
        b = vol.img.get(HDR_POS, 512)
        old = bytes(b)
        for _ in range(min(many, 3)):
            text.append(f"header: +{change(rnd, b, 4, 508)}")
        for at in HDR_POS, HDR_NEAR, vol.far:
            h = bytearray(b)
            if b[16:24] == old[16:24]:
                struct.pack_into("<Q", h, 16, at)
            struct.pack_into("<I", h, 508, crc32c(h[:508]))
            patch[at] = h
    else:
        for _ in range(many):
            # So that kinds with few blocks are changed as often as the others
            kind = rnd.choice(sorted(vol.blocks))
            at = rnd.choice(vol.blocks[kind])
            b = patch.setdefault(at, vol.img.get(at, vol.size))
            if rnd.random() < 0.1:
                other = rnd.choice(vol.blocks[kind])
                b[128:] = vol.img.get(other, vol.size)[128:]
                text.append(f"{kind.decode()} at {at}: contents of {other}")
            else:
                n = change(rnd, b, rnd.choice((8, 128, 128, 128)), vol.size)
                text.append(f"{kind.decode()} at {at}: +{n}")
        for b in patch.values():
            b[4:8] = bytes(4)
            struct.pack_into("<I", b, 4, crc32c(b))
    return patch, "\n".join(text)


# ----------------------------------------------------------------------
# In the VM

def quiet(func, *args, **kwargs):
    try:
        return func(*args, **kwargs)
    except (OSError, ValueError):
        return None


def fill():
    """Files of all kinds, so that all kinds of metadata exist"""
    rnd = random.Random(1)
    os.chdir(MNT)
    for d in "a/b/c/d", "many", "few":
        os.makedirs(d)
    for i in range(4000):
        os.close(os.open(f"many/{'n' * (i % 40)}{i}", os.O_CREAT | os.O_WRONLY))
    for i in range(40):
        with open(f"few/{i}", "wb") as f:
            f.write(rnd.randbytes(rnd.choice((0, 5, 100, 1500, 9000, 70000))))
        os.chown(f"few/{i}", 1000 + i % 5, 100 + i % 3)
        if i % 3 == 0:
            os.setxattr(f"few/{i}", "user.short", b"value")
        if i % 7 == 0:
            os.setxattr(f"few/{i}", "user.long", rnd.randbytes(3000 + 1000 * i))
    # Many pieces, holes and pieces without contents
    with open("a/pieces", "wb") as f:
        for i in range(1500):
            f.seek(i * 131072)
            f.write(b"p" * 100)
    with open("a/hole", "wb") as f:
        f.seek(1 << 40)
        f.write(b"end")
    fd = os.open("a/reserved", os.O_CREAT | os.O_WRONLY)
    quiet(os.posix_fallocate, fd, 0, 3 << 20)
    os.close(fd)
    os.link("few/1", "a/b/link")
    os.symlink("../few/2", "a/symlink")
    os.symlink("x" * 900, "a/long symlink")
    os.mkfifo("a/fifo")
    quiet(os.mknod, "a/device", 0o600 | stat.S_IFCHR, os.makedev(1, 3))
    os.chdir("/")


def stir(rnd, many):
    """Change something, whatever errors come. It goes on where fill() has ended."""
    folders = [f"{MNT}/{d}" for d in ("", "a", "a/b/c/d", "many", "few")]
    for n in range(many):
        d = rnd.choice(folders)
        names = quiet(os.listdir, d) or ["none"]
        old, new = f"{d}/{rnd.choice(names)}", f"{rnd.choice(folders)}/new{rnd.randrange(50)}"
        what = rnd.randrange(11)
        # Never open the device or the fifo
        mode = getattr(quiet(os.lstat, old), "st_mode", 0)
        if not stat.S_ISREG(mode) and what in (0, 1, 2, 9):
            continue
        if what == 0:
            def append():
                with open(old, "ab") as f:
                    f.write(b"a" * rnd.choice((1, 5000, 200000)))
                    if rnd.random() < 0.3:
                        f.flush()
                        os.fsync(f.fileno())
            quiet(append)
        elif what == 1:
            quiet(os.truncate, old, rnd.choice((0, 1, 5000, 1 << 20, 1 << 33)))
        elif what == 2:
            def write():
                with open(old, "r+b") as f:
                    f.seek(rnd.choice((0, 100, 131072, 1 << 21, 1 << 39)))
                    f.write(b"w" * 6000)
            quiet(write)
        elif what == 3:
            quiet(os.unlink, old)
        elif what == 4:
            quiet(os.rename, old, new)
        elif what == 5:
            quiet(os.mkdir, new)
        elif what == 6:
            quiet(os.link, old, new, follow_symlinks=False)
        elif what == 7:
            quiet(os.setxattr, old, "user.stir", b"s" * rnd.choice((3, 300, 20000)),
                  follow_symlinks=False)
        elif what == 8:
            quiet(os.close, quiet(os.open, new, os.O_CREAT | os.O_EXCL, 0o644) or 1 << 20)
        elif what == 9:
            quiet(os.removexattr, old, rnd.choice(("user.short", "user.long")))
        else:
            quiet(os.chown, old, rnd.randrange(2000), 100, follow_symlinks=False)


def read_all():
    late = time.time() + 6
    for top, _, files in os.walk(MNT, onerror=lambda e: None):
        for name in files[:60]:
            if time.time() > late:
                return
            path = os.path.join(top, name)
            st = quiet(os.lstat, path)
            if st is None:
                continue
            for key in quiet(os.listxattr, path, follow_symlinks=False) or ():
                quiet(os.getxattr, path, key, follow_symlinks=False)
            if stat.S_ISLNK(st.st_mode):
                quiet(os.readlink, path)
            if not stat.S_ISREG(st.st_mode):
                continue
            fd = quiet(os.open, path, os.O_RDONLY)
            if fd is None:
                continue
            for at in 0, 1 << 20, max(0, st.st_size - 70000):
                quiet(os.pread, fd, 70000, at)
            for how in os.SEEK_HOLE, os.SEEK_DATA:
                quiet(os.lseek, fd, 0, how)
            os.close(fd)
    quiet(os.statvfs, MNT)


class Hang(Exception):
    pass


def run(*cmd, limit=60):
    """The exit status. A program that cannot be killed hangs in the kernel."""
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        return p.wait(limit)
    except subprocess.TimeoutExpired:
        p.kill()
    try:
        p.wait(30)
    except subprocess.TimeoutExpired:
        with open("/proc/sysrq-trigger", "w") as f:
            f.write("w")
        time.sleep(2)
        raise Hang(" ".join(cmd)) from None
    raise Hang(" ".join(cmd) + " (it could be killed)")


class Guest:
    def __init__(self, out, seed, seconds, kib):
        self.out, self.seed, self.kib = out, seed, kib
        self.seconds = seconds
        self.image = "/mnt/v5/now.img"
        self.log = os.open("/dev/kmsg", os.O_RDONLY | os.O_NONBLOCK)
        os.lseek(self.log, 0, os.SEEK_END)
        self.kept = 0
        self.fsck = False

    def reports(self):
        """What the kernel has said since the last call"""
        found = []
        while True:
            try:
                line = os.read(self.log, 9000).decode(errors="replace")
            except BlockingIOError:
                return found
            except BrokenPipeError:
                continue        # some lines are gone
            line = line.split(";", 1)[-1].split("\n")[0]
            if BUGS.search(line):
                found.append(line)

    def attach(self):
        self.dev = subprocess.run(["losetup", "-f", "--show", self.image], check=True,
                                  capture_output=True, text=True).stdout.strip()

    def detach(self):
        subprocess.run(["losetup", "-d", self.dev], check=True)

    def check(self):
        """0 if fsck finds nothing wrong"""
        rc = run("/opt/advfs/fsck_advfs", "-n", self.image)
        if rc < 0:
            raise RuntimeError(f"fsck_advfs died with signal {-rc}")
        return rc

    def base(self):
        """Make both images. False if the kernel cannot mount this size of blocks."""
        with open(self.image, "wb") as f:
            f.truncate(600 << 20)
        subprocess.run(["/opt/advfs/mkfs_advfs", "-F", "-x", "v5", "-b", f"{self.kib}k",
                        self.image], check=True, stdout=subprocess.DEVNULL)
        # Folders may have an index with every other seed. An fsck_advfs that does not
        # know the index is of use with the others.
        img = Image(self.image)
        patch = {}
        for at in HDR_POS, HDR_NEAR, struct.unpack("<Q", img.get(HDR_POS + 128, 8))[0]:
            h = img.get(at, 512)
            h[88] |= self.seed & 1
            struct.pack_into("<I", h, 508, crc32c(h[:508]))
            patch[at] = h
        img.write(self.image, patch)
        self.attach()
        if run("mount", "-t", "advfs", "-o", "experimental,usrquota,grpquota,prjquota",
               self.dev, MNT):
            self.detach()
            return False
        fill()
        subprocess.run(["umount", MNT], check=True)
        self.keep_base("clean")
        subprocess.run(["mount", "-t", "advfs", "-o", "experimental", self.dev, MNT],
                       check=True)
        # A file without a name, a long truncate, and changes that are only in the log
        fd = os.open(f"{MNT}/gone", os.O_CREAT | os.O_RDWR)
        os.write(fd, b"g" * 300000)
        os.unlink(f"{MNT}/gone")
        rnd = random.Random(self.seed)
        for _ in range(6):
            stir(rnd, 20)
            os.fsync(fd)
        self.keep_base("dirty")
        os.close(fd)
        subprocess.run(["umount", MNT], check=True)
        self.detach()
        return True

    def keep_base(self, name):
        Image(self.image).write(f"{self.out}/{name}.img", {})

    def keep(self, n, what, why):
        self.kept += 1
        patch, text = read_patch(f"{self.out}/now.patch")
        write_patch(f"{self.out}/{what}-{n}.patch", patch, text + "\n" + "\n".join(why))
        os.unlink(f"{self.out}/now.patch")
        print(f"{what}: round {n}: {why[0]}", flush=True)

    def use(self, rnd, good):
        """Mount it once. False if that is refused."""
        opt = "experimental" + rnd.choice(("", ",usrquota,grpquota,prjquota"))
        writable = rnd.random() < 0.6
        if not writable:
            opt = rnd.choice(("ro", "ro", "ro,norecovery")) + ",experimental"
        if run("mount", "-t", "advfs", "-o", opt, self.dev, MNT):
            # Without the replay, older damage in the blocks is still there
            if good and "norecovery" not in opt:
                raise RuntimeError(f"fsck finds nothing wrong, but no mount with {opt}")
            return False
        try:
            me = [sys.executable, os.path.abspath(__file__)]
            if run(*me, "read") or writable and \
                    run(*me, "stir", str(rnd.randrange(1 << 30))) or \
                    run(*me, "read"):
                raise RuntimeError("the program that uses the files has died")
        finally:
            if run("umount", MNT):
                raise Hang("umount does not work")
        if good and self.fsck and self.check():
            raise RuntimeError(f"fsck found nothing wrong before a mount with {opt}, "
                               "but does after it")
        return True

    def round(self, n, name, vol):
        rnd = random.Random(self.seed * 1000003 + n)
        patch, text = damage(vol, rnd)
        write_patch(f"{self.out}/now.patch", patch, f"base {name}.img\n{text}")
        vol.img.write(self.image, patch)
        with open("/dev/kmsg", "w") as f:
            f.write(f"damage.py: round {n}, {name}: {text[:200]}".replace("\n", ", "))
        mounted, good, why = False, False, []
        self.attach()
        try:
            good = self.fsck and self.check() == 0
            mounted = self.use(rnd, good)
        except RuntimeError as e:
            why = [str(e)]
        finally:
            # After a hang the VM ends
            if not os.path.ismount(MNT):
                self.detach()
        bugs = self.reports()
        if bugs:
            self.keep(n, "report", bugs[:20])
        elif why:
            self.keep(n, "differs", why)
        return mounted, good

    def main(self):
        if not self.base():
            print("this kernel cannot mount this size of blocks")
            return 77
        bugs = self.reports()
        if bugs:
            print("a report without any damage:", bugs[0])
            return 1
        vols = {name: Volume(f"{self.out}/{name}.img") for name in ("clean", "dirty")}
        for name, vol in vols.items():
            print(f"{name}.img:", ", ".join(
                f"{k.decode()} {len(v)}" for k, v in sorted(vol.blocks.items())),
                f", {len(vol.segs)} segments in the log")
        # An older fsck_advfs refuses version 5
        vols["clean"].img.write(self.image, {})
        self.fsck = self.check() == 0
        print("fsck_advfs is", "used" if self.fsck else "not used: it refuses clean.img",
              flush=True)
        n = mounts = goods = 0
        # Filling the volume can take minutes, and does not count
        start = time.time()
        while time.time() < start + self.seconds:
            name = "dirty" if n % 3 else "clean"
            try:
                mounted, good = self.round(n, name, vols[name])
            except Hang as e:
                self.keep(n, "hang", [str(e)] + self.reports()[:20])
                break
            mounts += mounted
            goods += good
            n += 1
            with open(f"{self.out}/rounds.txt", "w") as f:
                f.write(f"{n} {mounts} {goods} {time.time() - start:.0f}\n")
            with open("/proc/lockdep_stats") as f:
                if re.search(r"debug_locks: *0", f.read()):
                    print("lockdep is off now, so this VM ends")
                    break
        if os.path.exists(f"{self.out}/now.patch"):
            os.unlink(f"{self.out}/now.patch")
        print(f"{n} damaged images, {mounts} mounts, {goods} where fsck finds nothing, "
              f"{self.kept} kept")
        return self.kept > 0 or mounts == 0


def main():
    cmd, args = sys.argv[1], sys.argv[2:]
    if cmd == "guest":
        sys.exit(Guest(args[0], *map(int, args[1:])).main())
    elif cmd == "read":
        read_all()
    elif cmd == "stir":
        stir(random.Random(int(args[0])), 25)
        quiet(os.sync)
    elif cmd == "apply":
        Image(args[0]).write(args[2], read_patch(args[1])[0])
    elif cmd == "make":
        write_patch(args[1], *damage(Volume(args[0]), random.Random(int(args[2]))))
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)
    main()
