#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""monkey.py -- damage volumes at random, then see what the tools can save

monkey.py <v4|v5> <seconds> <seed> <disk> <disk> <disk>
monkey.py tru64 <seconds> <seed> <folder with images>

A volume is made and filled with files that can be recognized: every 4 KiB of them begin
with the number of the file and of the block. Then, again and again, the monkey damages a
copy: bits, sectors, pages at the wrong place, old pages, torn pages, lost areas. On it run
fsck_advfs -n, all commands of advfsdb, advfs-replay, the copy with fsck_advfs -S and
advfs-migrate, fsck_advfs -p and -y. What was repaired is mounted, compared and used.

Damage can cost files. These are bugs, and get a line "FAIL <what>: <details>" and a folder:
  - a tool crashes, hangs, or a sanitizer or the kernel has something to say
  - a tool that only reads has written
  - a tool says that all is well, but files are gone or wrong that the monkey did not hit
  - fsck_advfs says that it has repaired all, but the next check, the mount, or work on the
    volume says something else
  - fsck_advfs -p has lost a file that could be copied before
  - anything at all is wrong when there was no damage. Every tenth volume has none
Version 4 has no checksums, so a changed byte can stay unseen. What is wrong although a
tool has reported errors is only counted. The disks are overwritten. Runs in a VM, from
tests/vm/machine-monkey.sh; the tools are in /images/san, built with sanitizers.
"""
import fcntl, hashlib, json, os, random, re, shutil, signal, struct, subprocess, sys, time, traceback

FORMAT, SECS, SEED = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
V5 = FORMAT == "v5"
rnd = random.Random(SEED)
TOOLS, OUT, M, COPY = "/images/san", "/out", "/mnt/test", "/tmp/copy"
FSSTRESS = "/xfstests/ltp/fsstress"
BS, MIB = 4096, 1 << 20
MARK = re.compile(rb"MNK([0-9a-f]{8})\.([0-9a-f]{8})\.([0-9a-f]{8})\|")
SAN = re.compile(r"AddressSanitizer|runtime error:|LeakSanitizer|SUMMARY: ")
BUGS = re.compile(r"BUG:|WARNING:|KASAN|UBSAN|possible circular|blocked for more|Oops|"
                  r"general protection")
UNSOUND = re.compile(r"does not own|run fsck|damaged|corrupt")
count, found, took = {}, {}, {}
STOP = time.time() + SECS
CASE = None

def out(*a):
    print(f"[{time.monotonic():.0f}]", *a, flush=True)

def tally(what, n=1):
    count[what] = count.get(what, 0) + n

class Harness(Exception):
    """Something of the test itself does not work"""

def sh(*cmd, ok=(0,)):
    p = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    if p.returncode not in ok:
        raise Harness(f"{' '.join(cmd)}: exit {p.returncode}: {(p.stdout + p.stderr)[-1500:]}")
    return p.stdout

# ---- a case: one damaged copy, and all that was seen with it

class Case:
    def __init__(self, n, base):
        self.n, self.base, self.log, self.damage, self.bad = n, base, [], [], []
        self.hit = set()
        self.saved = False

    def note(self, s):
        self.log.append(s)
        # What there is if the VM dies
        with open(f"{OUT}/now.txt", "a" if len(self.log) > 1 else "w") as f:
            f.write(s + "\n")

    def fail(self, sig, detail=""):
        self.bad.append(sig)
        self.note(f"FAIL {sig}: {detail}")
        found[sig] = found.get(sig, 0) + 1
        out(f"FAIL {sig}: {str(detail)[:300]}")

    def finish(self):
        """The first two of each kind keep their images"""
        new = [s for s in self.bad if found[s] <= 2]
        if not new:
            return
        d = f"{OUT}/case-{self.n:04d}"
        os.makedirs(d, exist_ok=True)
        with open(f"{d}/log.txt", "w") as f:
            f.write("\n".join(self.log) + "\n")
        with open(f"{d}/damage.txt", "w") as f:
            f.write("\n".join(self.damage) + "\n")
        with open(f"{d}/signatures", "w") as f:
            f.write("\n".join(dict.fromkeys(self.bad)) + "\n")
        if self.base.ledger:
            with open(f"{d}/ledger.json", "w") as f:
                json.dump(self.base.ledger, f, indent=0)
        self.base.restore(self)
        for i, v in enumerate(self.base.work):
            subprocess.run(f"dd if={v} bs=1M iflag=direct status=none | "
                           f"zstd -q -T2 -3 -o {d}/volume-{i + 1}.img.zst", shell=True)

ENV = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:exitcode=99:allocator_may_return_null=1:"
           "hard_rss_limit_mb=2500", UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1:exitcode=99")

def signature(text):
    """The function a sanitizer stopped in"""
    for l in text.splitlines():
        m = re.search(r"#\d+ 0x[0-9a-f]+ in (\S+) .*?([\w.-]+\.[ch]):", l)
        if m and "asan" not in l and "interceptor" not in l:
            return f"{m.group(1)} in {m.group(2)}"
    m = re.search(r"([\w.-]+\.[ch]:\d+):\d+: runtime error: (.{0,60})", text)
    return f"{m.group(1)} {m.group(2)}" if m else "unknown place"

def tool(case, name, *args, limit=240, keep=True):
    """Runs a tool. Whatever the volume is like, it must come to an end by itself"""
    cmd = [f"{TOOLS}/{name}", *args]
    t = time.monotonic()
    with open("/tmp/tool.out", "w+b") as f:
        p = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                             env=ENV, start_new_session=True)
        try:
            rc = p.wait(limit)
        except subprocess.TimeoutExpired:
            wchan = open(f"/proc/{p.pid}/stack").read() if os.path.exists(f"/proc/{p.pid}/stack") else ""
            os.killpg(p.pid, signal.SIGKILL)
            p.wait()
            rc = None
        size = f.tell() if False else os.fstat(f.fileno()).st_size
        f.seek(0)
        text = f.read(4 * MIB).decode(errors="replace")
    what = f"{name} {' '.join(a for a in args if not a.startswith('/') and not a[0].isdigit())}"
    what = re.sub(r"#?\d+", "N", what).strip()
    took[name] = took.get(name, 0) + time.monotonic() - t
    shown = "\n".join(text.splitlines()[:60]) if keep else f"({size} bytes)"
    case.note(f"$ {' '.join(cmd)}\nexit {rc}, {time.monotonic() - t:.1f} s\n{shown}")
    tally("runs of tools")
    if rc is None:
        case.fail(f"hang: {what}", f"no end after {limit} s\n{wchan}")
    elif SAN.search(text) or rc == 99:
        at = SAN.search(text)
        case.note(text[max(0, at.start() - 200):at.start() + 6000] if at else text[-4000:])
        case.fail(f"sanitizer: {name}: {signature(text)}", " ".join(cmd))
    elif rc < 0:
        case.fail(f"crash: {what}: signal {-rc}", " ".join(cmd))
    return rc, text

def kernel(case, sound=False):
    """What the kernel says. After a repair it must not complain about the volume"""
    log = sh("dmesg", "-c")
    lines = log.splitlines()
    hits = [l for l in lines if BUGS.search(l)]
    if hits:
        case.note(log[:20000])
        case.fail("kernel: " + re.sub(r"^\[[^]]*\] *|0x[0-9a-f]+|\b\d+\b", "", hits[0])[:100], hits[0])
    if sound:
        hits = [l for l in lines if UNSOUND.search(l) and "advfs" in l.lower()]
        if hits:
            case.note(log[:20000])
            case.fail("the kernel complains about a repaired volume: " +
                      re.sub(r"^\[[^]]*\] *|0x[0-9a-f]+|\d+", "", hits[0])[:100], hits[0])

# ---- volumes

def slices(disk, sizes):
    vols, at = [], 0
    for s in sizes:
        vols.append(sh("losetup", "-f", "--show", "--direct-io=on", "-o", str(at), "--sizelimit",
                       str(s), disk).strip())
        at += 1 << 30
    return vols

def copy(src, dst):
    for a, b in zip(src, dst):
        sh("dd", f"if={a}", f"of={b}", "bs=4M", "iflag=direct", "oflag=direct", "status=none")

def digest(vols):
    h = hashlib.blake2b()
    for v in vols:
        with open(v, "rb") as f:
            os.posix_fadvise(f.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
            while b := f.read(4 * MIB):
                h.update(b)
    return h.hexdigest()

def mount(vols, opts=""):
    o = "usrquota,grpquota" + (",prjquota,experimental" if V5 else "") + opts
    if len(vols) > 1:
        o += ",volumes=" + ":".join(vols[1:])
    p = subprocess.run(["mount", "-t", "advfs", "-o", o, vols[0], M], capture_output=True, text=True)
    return p.returncode, p.stderr

def umount():
    for _ in range(100):
        p = subprocess.run(["umount", M], capture_output=True, text=True)
        if p.returncode == 0:
            return
        time.sleep(0.2)
    raise Harness("umount: " + p.stderr)

# ---- files that can be recognized

UID = 0

def block(fid, n):
    head = b"MNK%08x.%08x.%08x|" % (UID, fid, n)
    return (head * (BS // len(head) + 1))[:BS]

def content(fid, start, end):
    first = start // BS
    b = b"".join(block(fid, n) for n in range(first, (end + BS - 1) // BS))
    return b[start - first * BS:end - first * BS]

class Base:
    """A volume before the damage. There is a copy of an older state, for writes that got
    lost"""
    def __init__(self, disks):
        global UID
        UID = rnd.randrange(1 << 32)
        n = rnd.choice((1, 1, 1, 2, 3))
        self.sizes = [rnd.choice((128, 256, 512)) * MIB for _ in range(n)]
        self.ledger, self.next = {}, 1
        self.room = sum(self.sizes) // 2    # for files. The oldest copies stay in the count
        self.bs = 8192
        subprocess.run(["losetup", "-D"])
        time.sleep(0.2)
        self.work, self.vols, self.old = (slices(d, self.sizes) for d in disks)
        self.make()
        self.map()

    def make(self):
        v = self.vols
        if V5:
            bs = rnd.choice((4, 4, 16, 64))
            self.bs = bs << 10
            sh("/opt/advfs/mkfs_advfs", "-F", "-x", "v5", "-b", f"{bs}k", v[0])
            self.what = f"v5, blocks of {bs} KiB"
        else:
            sh("/opt/advfs/mkfs_advfs", "-F", "-l", "4m", "-s", f"{self.sizes[0] // MIB}m", "-d", "monkey",
               "-f", "default", v[0])
            self.what = "v4"
        self.need(mount(v[:1]))
        for x in v[1:]:
            fd = os.open(M, os.O_RDONLY)
            fcntl.ioctl(fd, 1 << 30 | 264 << 16 | ord("A") << 8 | 1, struct.pack("256sII", x.encode(), 0, 0))
            os.close(fd)
        self.fill(rnd.randrange(40, 300))
        umount()
        copy(self.vols, self.old)
        self.need(mount(v))
        self.change()
        self.fill(rnd.randrange(40, 200))
        os.sync()
        self.end = rnd.choice(("unmounted", "unmounted", "log dirty"))
        if self.end == "log dirty":
            self.stress(rnd.randrange(1, 4))
            fd = os.open(M, os.O_RDONLY)
            fcntl.ioctl(fd, 0x8004587D, struct.pack("I", rnd.choice((0, 1, 2))))
            os.close(fd)
        elif rnd.random() < 0.3:
            self.stress(2)
        umount()
        self.what += f", {' + '.join(str(s // MIB) for s in self.sizes)} MiB, {self.end}"

    def need(self, r):
        if r[0]:
            raise Harness("mount: " + r[1] + sh("dmesg")[-1500:])

    def stress(self, secs):
        os.makedirs(f"{M}/stress", exist_ok=True)
        p = subprocess.Popen([FSSTRESS, "-d", f"{M}/stress", "-p", "3", "-n", "100000", "-f", "mknod=0", "-s",
                              str(rnd.randrange(1 << 30))], stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL, start_new_session=True)
        time.sleep(secs)
        os.killpg(p.pid, signal.SIGKILL)
        p.wait()
        while subprocess.run(["pgrep", "-x", "fsstress"], capture_output=True).returncode == 0:
            subprocess.run(["pkill", "-9", "-x", "fsstress"])
            time.sleep(0.1)

    def dirs(self):
        return [p for p, e in self.ledger.items() if e["kind"] == "dir"]

    def fill(self, n):
        led = self.ledger
        big = None
        if rnd.random() < 0.4:      # a folder of more than one page
            big = f"many{self.next}"
            os.mkdir(f"{M}/{big}")
            led[big] = dict(kind="dir")
            n += rnd.randrange(100, 700)
        writing = []
        for _ in range(n):
            # With blocks of 64 KiB many small files fill a small volume, too
            if self.room < 0:
                break
            self.room -= self.bs
            fid = self.next
            self.next += 1
            top = big if big and rnd.random() < 0.7 else rnd.choice([""] + self.dirs())
            name = f"f{fid}" + rnd.choice(("", "", "", "-" + "long" * 20, " ä"))
            p = f"{top}/{name}" if top else name
            r = rnd.random()
            files = [q for q, e in led.items() if e["kind"] == "file"]
            if r < 0.12 and p.count("/") < 12:
                os.mkdir(f"{M}/{p}")
                led[p] = dict(kind="dir")
            elif r < 0.18:
                led[p] = dict(kind="link", to="x" * rnd.choice((3, 30, 200, 900)) + str(fid))
                os.symlink(led[p]["to"], f"{M}/{p}")
            elif r < 0.22 and files:
                q = rnd.choice(files)
                os.link(f"{M}/{q}", f"{M}/{p}")
                led[p] = led[q]
            else:
                size = rnd.choice((0, 40, 700, 4096, 5000, 9000, 40000, 70000, 70000, 300000, MIB, 3 * MIB))
                size += rnd.randrange(3) if size > 40 else 0
                if size > self.room:
                    size = 40
                self.room -= size // self.bs * self.bs
                e = dict(kind="file", id=fid, size=size, holes=[], mode=rnd.choice((0o644, 0o600, 0o755)),
                         uid=rnd.choice((0, 1000, 2000)))
                if size > 60000 and rnd.random() < 0.2:
                    a = rnd.randrange(1, size // BS - 2)
                    e["holes"] = list(range(a, rnd.randrange(a + 1, size // BS)))
                led[p] = e
                fd = os.open(f"{M}/{p}", os.O_WRONLY | os.O_CREAT | os.O_EXCL)
                os.ftruncate(fd, size)
                writing.append((fd, e, 0))
                os.fchmod(fd, e["mode"])
                os.fchown(fd, e["uid"], e["uid"])
                if rnd.random() < 0.2:
                    os.setxattr(fd, "user.monkey", b"%d" % fid * rnd.choice((1, 30, 200)))
            # Several files get longer in turns, so that they are in pieces
            while len(writing) > 5:
                writing = [w for w in map(self.more, writing) if w]
        while writing:
            writing = [w for w in map(self.more, writing) if w]

    def more(self, w):
        fd, e, at = w
        end = min(e["size"], at + rnd.choice((16, 64, 256)) * BS)
        for n in range(at // BS, (end + BS - 1) // BS):
            if n not in e["holes"]:
                os.pwrite(fd, content(e["id"], n * BS, min(end, (n + 1) * BS)), n * BS)
        if end == e["size"]:
            os.close(fd)
            return None
        if rnd.random() < 0.2:
            os.fsync(fd)
        return fd, e, end

    def change(self):
        """Files go, and others get new names. A second name of a file counts by itself"""
        led = self.ledger
        for p in [p for p, e in led.items() if e["kind"] != "dir"]:
            r = rnd.random()
            if r < 0.25:
                os.unlink(f"{M}/{p}")
                del led[p]
            elif r < 0.35:
                q = p + ".moved"
                if len(os.path.basename(q)) < 200:
                    os.rename(f"{M}/{p}", f"{M}/{q}")
                    led[q] = led.pop(p)

    def map(self):
        """Which blocks have what: our files, something else, nothing"""
        self.other, self.data = [], []
        for i, v in enumerate(self.vols):
            with open(v, "rb") as f:
                n = 0
                while b := f.read(4 * MIB):
                    for k in range(0, len(b), BS):
                        c = b[k:k + BS]
                        if c[:3] == b"MNK" and MARK.match(c):
                            self.data.append((i, n))
                        elif c != c[:1] * BS:       # nothing, or a file of fsstress
                            self.other.append((i, n))
                        n += 1

    def restore(self, case=None):
        copy(self.vols, self.work)
        if case:
            for d in case.writes:
                self.put(*d)
            sh("sync")
            for v in self.work:
                sh("blockdev", "--flushbufs", v)

    def get(self, i, at, n, old=False):
        with open((self.old if old else self.vols)[i], "rb") as f:
            f.seek(at)
            return f.read(n)

    def put(self, i, at, b):
        with open(self.work[i], "r+b", buffering=0) as f:
            f.seek(at)
            f.write(b)

    # ---- the monkey

    def damage(self, case):
        case.writes = []
        r = rnd.random()
        times = 1 if r < 0.25 else rnd.randrange(2, 8) if r < 0.75 else rnd.randrange(6, 80)
        only = rnd.choice(KINDS) if rnd.random() < 0.5 else None
        for _ in range(times):
            self.hurt(case, only or rnd.choice(KINDS))

    def place(self):
        r = rnd.random()
        if r < 0.70 and self.other:
            return rnd.choice(self.other)
        if r < 0.82 and self.data:
            return rnd.choice(self.data)
        i = rnd.randrange(len(self.sizes))
        if r < 0.90:
            return i, rnd.randrange(64)     # superblock, log and the first pages of all
        return i, rnd.randrange(self.sizes[i] // BS)

    def hurt(self, case, kind):
        i, n = self.place()
        at, size = n * BS, BS
        page = at // 8192 * 8192
        if kind == "bit":
            at += rnd.randrange(BS)
            b = bytes([self.get(i, at, 1)[0] ^ 1 << rnd.randrange(8)])
        elif kind == "bytes":
            at += rnd.randrange(BS - 16)
            b = rnd.choice((bytes(8), b"\xff" * 8, rnd.randbytes(rnd.choice((1, 2, 4, 8, 16)))))
        elif kind == "number":          # a field that is a little wrong
            at += rnd.randrange(BS // 4) * 4
            v = int.from_bytes(self.get(i, at, 4), "little")
            b = ((v + rnd.choice((-1, 1, 2, 8, 256))) & 0xffffffff).to_bytes(4, "little")
        elif kind == "sector lost":
            at += rnd.randrange(8) * 512
            b = rnd.choice((bytes(512), rnd.randbytes(512)))
        elif kind == "page lost":
            at, b = page, rnd.choice((bytes(8192), rnd.randbytes(8192), b"\xff" * 8192))
        elif kind == "wrong place":     # what belongs elsewhere
            j, m = self.place()
            at, b = page, self.get(j, m * BS // 8192 * 8192, 8192)
        elif kind == "old":             # the last write of this page has never arrived
            at, b = page, self.get(i, page, 8192, old=True)
        elif kind == "torn":
            cut = rnd.randrange(1, 16) * 512
            a, o = self.get(i, page, 8192), self.get(i, page, 8192, old=True)
            at, b = page, rnd.choice((a[:cut] + o[cut:], o[:cut] + a[cut:], a[:cut] + bytes(8192 - cut)))
        else:                           # an area
            size = rnd.choice((64, 256, 1024)) << 10
            b = rnd.choice((bytes(size), rnd.randbytes(size)))
        b = b[:max(0, self.sizes[i] - at)]
        was = self.get(i, at, len(b))
        if not b or was == b:
            return
        # Blocks of files that are hit may have any content now
        a = max(0, at // BS * BS - BS)
        for m in MARK.finditer(self.get(i, a, (at + len(b) + BS) // BS * BS + BS - a)):
            if int(m.group(1), 16) == UID:
                case.hit.add((int(m.group(2), 16), int(m.group(3), 16)))
        case.writes.append((i, at, b))
        case.damage.append(f"volume {i + 1}, byte {at}, {len(b)} bytes: {kind}: "
                           f"{was[:16].hex()} to {b[:16].hex()}")
        tally(f"damage: {kind}")

KINDS = ("bit", "bit", "bytes", "bytes", "number", "number", "sector lost", "page lost",
         "wrong place", "old", "old", "torn", "torn", "area")

# ---- what is left

def compare(case, top, missing_is):
    """All files below top against the ledger. Returns what is wrong, by kind, and the
    numbers of the files that are all right"""
    led = case.base.ledger
    wrong, good, where, seen = {}, set(), {}, set()
    def bad(kind, path, detail=""):
        wrong.setdefault(kind, []).append(f"{path}: {detail}" if detail else path)
    def read(path, e):
        """None if it is right, or what is wrong"""
        try:
            st = os.lstat(path)
            if not os.path.isfile(path) or os.path.islink(path):
                return "type", "not a file"
            if st.st_size != e["size"]:
                return "size", f"{st.st_size}, not {e['size']}"
            holes, res = set(e["holes"]), None
            with open(path, "rb") as f:
                for n in range((e["size"] + BS - 1) // BS):
                    got = f.read(BS)
                    if (e["id"], n) in case.hit:
                        continue
                    want = bytes(len(got)) if n in holes else content(e["id"], n * BS, min((n + 1) * BS, e["size"]))
                    # A last piece that is too short for a mark can be hit without a trace
                    if got == want or (case.damage and len(got) < 31):
                        continue
                    m = MARK.match(got)
                    if m and int(m.group(2), 16) != e["id"]:
                        return "content of another file", f"block {n} is block {int(m.group(3), 16)} of file {int(m.group(2), 16)}"
                    res = res or (("block is empty" if not any(got) else "content"), f"block {n}: {got[:40]}")
            return res
        except OSError as x:
            return "read error", x.strerror
    gone = set()
    def renamed(p):
        """Is there a name in its folder that nobody gave? Then the damage has hit the name.
        So it is with all below a folder with such a name"""
        up = os.path.dirname(p)
        if up in gone:
            return True
        try:
            return any((f"{up}/{n}" if up else n) not in led for n in os.listdir(f"{top}/{up}")
                       if up or n not in OURS)
        except OSError:
            return False
    for p, e in led.items():
        path = f"{top}/{p}"
        if not os.path.lexists(path):
            if e["kind"] == "file" and e["size"] >= 40:
                where[e["id"]] = p
            elif case.damage and renamed(p):
                gone.add(p)
                bad("other name", p)
            else:
                bad("missing", p)
            continue
        seen.add(path)
        if e["kind"] == "dir":
            if not os.path.isdir(path) or os.path.islink(path):
                bad("type", p)
        elif e["kind"] == "link":
            try:
                if os.readlink(path) != e["to"]:
                    bad("link target", p)
            except OSError as x:
                bad("type", p, x.strerror)
        else:
            r = read(path, e)
            if r:
                bad(r[0], p, r[1])
            else:
                good.add(e["id"])
                if case.base.meta(path) and (os.lstat(path).st_mode & 0o777, os.lstat(path).st_uid) != (e["mode"], e["uid"]):
                    bad("mode or owner", p)
    # A file can be at another place, above all in lost+found
    if where:
        byid = {}
        for d, _, fs in os.walk(top):
            for f in fs:
                path = f"{d}/{f}"
                if path in seen or os.path.islink(path) or not os.path.isfile(path):
                    continue
                try:
                    with open(path, "rb") as h:
                        for _ in range(4):
                            m = MARK.match(h.read(BS))
                            if m:
                                byid.setdefault(int(m.group(2), 16), path)
                                break
                except OSError:
                    pass
        ids = {e["id"]: e for e in led.values() if e["kind"] == "file"}
        for i, p in where.items():
            if i in byid and not read(byid[i], ids[i]):
                bad("other name", p, byid[i])
                good.add(i)
            else:
                bad("missing", p)
    for k, v in wrong.items():
        case.note(f"{missing_is}: {k}: {len(v)}: " + "; ".join(v[:6]))
    return wrong, good

# What is in the root folder beside the files that are compared
OURS = ("stress", "lost+found", "after", ".tags", "quota.user", "quota.group")

Base.meta = lambda self, path: True

def judge(case, who, wrong, silent):
    """silent: the tool said that all is well"""
    if not wrong:
        tally(f"{who}: all files are right")
        return
    for k, v in wrong.items():
        tally(f"{who}: {k}{' without a word' if silent else ''}", len(v))
    if silent and (serious := [k for k in wrong if k not in SMALL or not case.damage]):
        case.fail(f"{who} says nothing, but files are wrong: {serious[0]}",
                  f"{len(wrong[serious[0]])}: " + "; ".join(wrong[serious[0]][:4]))
    for l in wrong.get("content of another file", [])[:2]:
        out(f"  {who}{' (silent)' if silent else ''}: {l}")

# Without checksums nobody can see that these are wrong
SMALL = ("mode or owner", "other name", "link target", "size")

def clear(d):
    subprocess.run(["chmod", "-R", "u+rwx", d], capture_output=True)
    shutil.rmtree(d, ignore_errors=True)

def readers(case, w):
    vol = [x for v in w[1:] for x in ("-V", v)]
    rc, _ = tool(case, "fsck_advfs", "-n", "-v" if rnd.random() < 0.3 else "-n", *w)
    v, _ = tool(case, "advfsdb", *vol, w[0], "verify")
    if rc is not None and v is not None and rc != 99 and v != 99 and (rc == 0) != (v == 0) and rc != 8:
        case.fail("advfsdb verify and fsck_advfs -n do not agree", f"exit {v} and {rc}")
    cmds = [("domain",), ("volumes",), ("fileset",), ("ls", "-l"), ("frag",), ("orphans",), ("log",),
            ("log", "replay", "--dry-run"), ("export", "json"), ("names",)]
    if V5:
        cmds.append(("header",))
    top = case.base.sizes[0] // 8192
    cmds += [("tag", str(rnd.randrange(1, 900))), ("dir", str(rnd.randrange(1, 30))),
             ("stat", f"#{rnd.randrange(1, 900)}"), ("cat", f"#{rnd.randrange(1, 900)}")]
    for _ in range(4):
        # The page that was hit, looked at as every kind of page
        n = str(case.writes[0][1] // 8192 if case.writes and rnd.random() < 0.7 else rnd.randrange(top))
        cmds.append(("block", n, "as", rnd.choice(("bmt", "tagdir", "dir", "sbm", "log", "super"))))
        cmds.append(rnd.choice((("block", n), ("owner", n))))
    for c in rnd.sample(cmds, 9):
        r = ("-r",) if rnd.random() < 0.3 else ()
        rc2, text = tool(case, "advfsdb", *r, *vol, w[0], *c, keep=False)
        if c[0] == "export" and rc2 == 0:
            try:
                json.loads(text) if len(text) < 4 * MIB - 10 else None
            except ValueError as e:
                case.fail("advfsdb export json is no JSON", e)
    for c in ("scan", "verify", "dump"):
        tool(case, "advfs-replay", *vol, w[0], c, keep=c != "dump")
    return rc

def copies(case, w, check):
    vol = [x for v in w[1:] for x in ("-V", v)]
    clear(COPY)
    rc, text = tool(case, "fsck_advfs", "-S", COPY, *w)
    good = None
    if os.path.isdir(COPY) and rc in (0, 4):
        wrong, good = compare(case, COPY, "-S")
        judge(case, "copy with fsck_advfs -S", wrong, rc == 0)
        if not case.damage and rc:
            case.fail("fsck_advfs -S finds problems without damage", text[-300:])
    if not V5 and rnd.random() < 0.4:
        clear(COPY)
        os.mkdir(COPY)
        rc, text = tool(case, "advfs-migrate", *vol, w[0], COPY)
        if rc in (0, 4):
            wrong, _ = compare(case, COPY, "migrate")
            judge(case, "copy with advfs-migrate", wrong, rc == 0)
            c, _ = tool(case, "advfs-migrate", "-c", *vol, w[0], COPY)
            if rc == 0 and c not in (0, None, 99):
                case.fail("advfs-migrate -c does not agree with the copy", f"exit {c}")
    clear(COPY)
    return good

def repair(case, how, check, good):
    base, w = case.base, case.base.work
    base.restore(case)
    rc, text = tool(case, "fsck_advfs", how, *w)
    if rc in (None, 99) or rc < 0:
        return
    tally(f"fsck_advfs {how}: exit {rc}")
    again, text2 = tool(case, "fsck_advfs", "-n", *w)
    if again in (None, 99):
        return
    if rc in (0, 1) and again != 0:
        case.fail(f"fsck_advfs {how} says that all is repaired, the next check finds errors",
                  f"exit {rc}, then {again}: {text2[-300:]}")
    if how == "-p" and good is not None:
        clear(COPY)
        r, _ = tool(case, "fsck_advfs", "-S", COPY, *w)
        if r in (0, 4) and os.path.isdir(COPY):
            _, now = compare(case, COPY, "-S after -p")
            if lost := good - now:
                names = [p for p, e in base.ledger.items() if e.get("id") in lost]
                case.fail("fsck_advfs -p has lost files", f"{len(lost)}: {names[:5]}")
        clear(COPY)
    if again != 0:
        # The kernel has to get along with what is still damaged
        if rnd.random() < 0.5 and mount(w, rnd.choice(("", ",ro")))[0] == 0:
            tally("mounted with errors left")
            subprocess.run(["timeout", "60", "find", M, "-ls"], capture_output=True)
            umount()
        kernel(case)
        return
    r, err = mount(w)
    if r:
        case.note(sh("dmesg")[-3000:])
        case.fail(f"no mount after fsck_advfs {how} without errors left", err.strip()[-200:])
        kernel(case)
        return
    wrong, now = compare(case, M, f"mounted after {how}")
    judge(case, f"mounted after fsck_advfs {how}", wrong, check == 0 and rc in (0, 1))
    if good is not None:
        tally(f"files that -S could save, but that were gone after {how}", len(good - now))
        if how == "-p" and good - now:
            case.fail("files are gone in the kernel after fsck_advfs -p", len(good - now))
    # It has to work like any other volume
    try:
        os.makedirs(f"{M}/after")
        for i in range(60):
            with open(f"{M}/after/{i}", "wb") as f:
                f.write(content(i, 0, rnd.choice((100, 20000, 400000))))
        for d in list(os.listdir(M)):
            if rnd.random() < 0.5:
                subprocess.run(["rm", "-rf", f"{M}/{d}"], capture_output=True)
        base.stress(1)
        fd = os.open(M, os.O_RDONLY)
        os.fsync(fd)
        os.close(fd)
    except OSError as e:
        if e.errno != 28:
            case.fail(f"work fails after fsck_advfs {how}: {os.strerror(e.errno)}", e)
    umount()
    kernel(case, sound=True)
    last, text = tool(case, "fsck_advfs", "-n", *w)
    if last not in (0, None, 99):
        case.fail(f"errors again after fsck_advfs {how} and work", text[-300:])

def one(n, base, hurt=True):
    global CASE
    t = time.monotonic()
    case = CASE = Case(n, base)
    case.note(f"seed {SEED}, case {n}: {base.what}, {len(base.ledger)} names")
    if hurt:
        base.damage(case)
    else:
        case.writes = []
    case.note("\n".join(case.damage))
    base.restore(case)
    w = base.work
    before = digest(w)
    subprocess.run(["dmesg", "-c"], capture_output=True)
    check = readers(case, w)
    good = copies(case, w, check)
    if digest(w) != before:
        case.fail("a tool that only reads has written")
    if not hurt and check != 0:
        case.fail("fsck_advfs -n finds errors without damage")
    if not hurt and good is not None:
        ids = {e["id"] for e in base.ledger.values() if e["kind"] == "file" and e["size"] >= 40}
        if ids - good:
            case.fail("files are wrong without damage", len(ids - good))
    if rnd.random() < 0.4:
        # The replay alone, and then the check
        vol = [x for v in w[1:] for x in ("-V", v)]
        if tool(case, "advfs-replay", *vol, w[0], "replay")[0] == 0 and not hurt:
            if tool(case, "fsck_advfs", "-n", *w)[0]:
                case.fail("errors after advfs-replay without damage")
    # Damage that nobody has seen only needs one of them
    if check or rnd.random() < 0.3:
        repair(case, "-p", check, good)
    if check or rnd.random() < 0.6:
        repair(case, "-y", check, good)
    tally("damaged volumes" if hurt else "volumes without damage")
    tally("damage that fsck_advfs -n does not see" if hurt and check == 0 else "damage that it sees", int(hurt))
    case.finish()
    out(f"case {n}: {len(case.writes)} times damaged, fsck_advfs -n: {check}, {time.monotonic() - t:.0f} s")

def volumes(disks):
    n = 0
    while time.time() < STOP - 60:
        base = Base(disks)
        out(f"new volume: {base.what}, {len(base.ledger)} names, {len(base.other)} blocks of the filesystem")
        for k in range(rnd.randrange(6, 14)):
            if time.time() > STOP - 60:
                break
            n += 1
            one(n, base, hurt=k > 0)

# ---- volumes of Tru64: only copied. Nobody knows here what is in the files

class Image:
    ledger = {}
    def __init__(self, path):
        self.path, self.sizes, self.work = path, [os.path.getsize(path)], ["/tmp/tru64.img"]
        self.what = os.path.basename(path)
        self.other = []
        with open(path, "rb") as f:
            self.all = f.read()
        zero = bytes(BS)
        self.other = [(0, n) for n in range(len(self.all) // BS) if self.all[n * BS:(n + 1) * BS] != zero]
        self.data = []
    def get(self, i, at, n, old=False):
        return self.all[at:at + n]
    def restore(self, case=None):
        with open(self.work[0], "wb") as f:
            f.write(self.all)
            for _, at, b in case.writes if case else ():
                f.seek(at)
                f.write(b)
    place, hurt, damage = Base.place, Base.hurt, Base.damage

def tru64(folder):
    n = 0
    names = sorted(f for f in os.listdir(folder) if f.endswith(".img"))
    while time.time() < STOP - 60:
        n += 1
        base = Image(f"{folder}/{rnd.choice(names)}")
        case = Case(n, base)
        base.damage(case)
        case.note(f"seed {SEED}, case {n}: {base.what}\n" + "\n".join(case.damage))
        base.restore(case)
        w, before = base.work, digest(base.work)
        readers(case, w)
        clear(COPY)
        tool(case, "fsck_advfs", "-S", COPY, *w)
        clear(COPY)
        os.mkdir(COPY)
        tool(case, "advfs-migrate", "-a", w[0], COPY)
        clear(COPY)
        if digest(w) != before:
            case.fail("a tool that only reads has written")
        tally("damaged volumes of Tru64")
        case.finish()

try:
    out(f"{FORMAT}, seed {SEED}, {SECS} s")
    tru64(sys.argv[4]) if FORMAT == "tru64" else volumes(sys.argv[4:7])
except Exception as e:
    traceback.print_exc()
    out(f"FAIL the test itself: {type(e).__name__}: {str(e)[:1500]}")
    found["the test itself"] = 1
    if CASE:
        CASE.bad.append("the test itself")
        try:
            CASE.finish()
        except Exception:
            traceback.print_exc()
out("seconds:", ", ".join(f"{k} {v:.0f}" for k, v in took.items()))
for k, v in sorted(count.items()):
    out(f"  {v:7} {k}")
with open(f"{OUT}/counts.json", "w") as f:
    json.dump(count, f)
out(f"{sum(found.values())} problems of {len(found)} kinds")
sys.exit(1 if found else 0)
