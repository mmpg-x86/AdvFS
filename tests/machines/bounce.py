#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""bounce.py -- a volume goes from the newest module to older ones and back, with crashes

bounce.py <seconds> <seed> <new module> <folder with older builds> <device>...

Each folder in the last one has advfs.ko and fsck_advfs of an older build. In a round the
newest module changes files and is shut down without its log. An older one replays that,
changes files, and is shut down or unmounted, sometimes with the fsck_advfs of its build in
between, which frees what nobody seems to own. This is done once to three times. Then the newest
one mounts the volume. All files must be right after each mount, and fsck_advfs may only find
leaks, which older builds leave.

Runs in a VM, from tests/vm/crash-oldnew.sh.
"""
import collections, fcntl, os, pickle, random, struct, subprocess, sys, time

SECS, SEED, NEW, OLD = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3], sys.argv[4]
DEV = sys.argv[5:]
M, PAGE, WORKERS, FILES = "/mnt/test", 8192, 12, 3
FSCK = "/opt/advfs/fsck_advfs"
ROUNDS_FS = 12      # then a new filesystem
rnd = random.Random(SEED)
count = collections.Counter()
start = time.time()

class Bad(Exception):
    pass

def say(s):
    print(f"[{time.time() - start:.0f}] {s}", flush=True)

def run(*cmd, ok=(0,)):
    p = subprocess.run(cmd, capture_output=True, text=True, errors="replace", stdin=subprocess.DEVNULL)
    if ok and p.returncode not in ok:
        raise Bad(f"{' '.join(cmd)}: exit {p.returncode}\n{(p.stdout + p.stderr)[-2000:]}")
    return p

def shutdown():
    fd = os.open(M, os.O_RDONLY)
    fcntl.ioctl(fd, 0x8004587D, struct.pack("I", rnd.choice((1, 2, 2, 2))))
    os.close(fd)

def module(path):
    run("rmmod", "advfs")
    run("insmod", path, *open("/opt/advfs/module-args").read().split())

def mount():
    more = ["-o", "volumes=" + ":".join(DEV[1:])] if DEV[1:] else []
    run("mount", "-t", "advfs", *more, DEV[0], M)

def page(name, i, ver):
    return (f"{name}/{i}/{ver}|".encode() * PAGE)[:PAGE]

def version(name, i, b):
    """0: a hole. None: not of this place"""
    if not any(b):
        return 0
    try:
        ver = int(b[:60].split(b"|")[0].split(b"/")[2])
    except (IndexError, ValueError):
        return None
    return ver if b == page(name, i, ver)[:len(b)] else None

class File:
    """What must be on the disk, and the one change that may be there or not"""
    def __init__(self, name):
        self.name, self.there, self.size = name, False, 0
        self.pages, self.attrs, self.ver = {}, {}, 0
        self.op = None

    def path(self):
        return f"{M}/{self.name}"

    def do(self, op):
        """(kind, ...): the change, with fsync"""
        self.op = op
        p = self.path()
        if op[0] == "unlink":
            os.unlink(p)
            fd = os.open(M, os.O_RDONLY)
        else:
            fd = os.open(p, os.O_RDWR | os.O_CREAT)
        try:
            if op[0] == "write":
                for i in op[2]:
                    os.pwrite(fd, page(self.name, i, op[1]), i * PAGE)
            elif op[0] == "cut":
                os.ftruncate(fd, op[1] * PAGE)
            elif op[0] == "attr":
                os.setxattr(p, op[1], op[2])
            os.fsync(fd)
        finally:
            os.close(fd)
        self.apply()

    def apply(self):
        op, self.op = self.op, None
        self.there = op[0] != "unlink"
        if op[0] == "unlink":
            self.size, self.pages, self.attrs = 0, {}, {}
        elif op[0] == "write":
            self.pages.update(dict.fromkeys(op[2], op[1]))
            self.size = max(self.size, max(op[2]) + 1)
        elif op[0] == "cut":
            self.size = op[1]
            self.pages = {i: v for i, v in self.pages.items() if i < op[1]}
        elif op[0] == "attr":
            self.attrs[op[1]] = op[2]

    def step(self, r):
        self.ver += 1
        kind = r.random()
        if not self.there or kind < 0.35:       # a mcell for each run, on volumes in turn
            n = r.choice((3, 4, 5, 8, 20, 60, 150))
            self.do(("write", self.ver, [i * 2 for i in range(n)]))
        elif kind < 0.7 and self.size > 2:      # near the start: all mcells behind are new
            at = r.randrange(min(8, self.size - 1))
            self.do(("write", self.ver, [at] if r.random() < 0.7 else [at, at + 1]))
        elif kind < 0.8:
            self.do(("cut", r.choice((0, 1, self.size // 2))))
        elif kind < 0.92:
            self.do(("attr", r.choice(("user.one", "user.two")),
                     (f"{self.name} {self.ver} ".encode() * 300)[:1500]))
        else:
            self.do(("unlink",))

    def check(self):
        """Raises Bad. What there is now is what must be there from here on"""
        op, self.op = self.op, None
        kind = op[0] if op else ""
        try:
            with open(self.path(), "rb") as f:
                got = f.read()
        except FileNotFoundError:
            if self.there and kind != "unlink":
                raise Bad(f"{self.name} is gone")
            self.there, self.size, self.pages, self.attrs = False, 0, {}, {}
            return
        if not self.there and not op:
            raise Bad(f"{self.name} is there again")
        sizes = {self.size}
        if kind == "write":     # the size can be that of each write in between
            sizes |= {max(self.size, i + 1) for i in op[2]}
        elif kind == "cut":
            sizes.add(op[1])
        if len(got) % PAGE or len(got) // PAGE not in sizes:
            raise Bad(f"{self.name} has {len(got)} bytes, it may have {sorted(sizes)} pages, last {op}")
        new = {}
        for i in range(len(got) // PAGE):
            v = version(self.name, i, got[i * PAGE:(i + 1) * PAGE])
            may = {self.pages.get(i, 0)}
            if kind == "write" and i in op[2]:
                may.add(op[1])
            elif kind == "cut" and i >= op[1]:
                may.add(0)
            if v not in may:
                raise Bad(f"{self.name} page {i} is {v} ({got[i * PAGE:i * PAGE + 40]}), "
                          f"it may be {may}, last {op}")
            if v:
                new[i] = v
        for a in "user.one", "user.two":
            try:
                v = os.getxattr(self.path(), a)
            except OSError:
                v = None
            may = [self.attrs.get(a)] + ([op[2]] if kind == "attr" and op[1] == a else [])
            if v not in may:
                raise Bad(f"{self.name}: {a} is {v and v[:40]}, it may be {[m and m[:40] for m in may]}")
            if v is None:
                self.attrs.pop(a, None)
            else:
                self.attrs[a] = v
        self.there, self.size, self.pages = True, len(got) // PAGE, new

def work(secs, crash):
    """All workers, then the end of the filesystem"""
    kids, seed = [], rnd.randrange(1 << 30)
    end = time.time() + secs
    for w in range(WORKERS):
        pid = os.fork()
        if pid:
            kids.append(pid)
            continue
        r, code = random.Random(seed + w), 0
        mine = files[w * FILES:(w + 1) * FILES]
        try:
            while crash or time.time() < end:
                r.choice(mine).step(r)
        except OSError as e:
            code = 0 if crash and e.errno in (5, 108) else 1
            if code:
                print(f"worker {w}: {e}", flush=True)
        except BaseException as e:
            print(f"worker {w}: {e!r}", flush=True)
            code = 1
        with open(f"/tmp/w{w}", "wb") as f:
            pickle.dump(mine, f)
        os._exit(code)
    if crash:
        time.sleep(secs)
        shutdown()
    codes = [os.waitpid(p, 0)[1] for p in kids]
    for w in range(WORKERS):
        with open(f"/tmp/w{w}", "rb") as f:
            files[w * FILES:(w + 1) * FILES] = pickle.load(f)
    if any(codes):
        raise Bad("a worker has failed: " + run("dmesg").stdout[-1500:])

def check(what):
    run("sysctl", "-q", "vm.drop_caches=3")
    try:
        for f in files:
            f.check()
    except (Bad, OSError) as e:
        raise Bad(f"{what}: {e}")
    count["checks of all files"] += 1

def notes():
    """Primary mcells that name mcells which are not in the map (delRst of BSR_XTNTS)"""
    n = 0
    for d in DEV:
        with open(d, "rb") as f:
            while b := f.read(1 << 20):
                for p in range(0, len(b), PAGE):
                    head, _, cnt, number = struct.unpack_from("<4I", b, p)
                    if number >> 27 not in (3, 4, 5) or cnt > 28:
                        continue
                    for c in range(28):
                        at = p + 16 + c * 292
                        size, kind = struct.unpack_from("<HB", b, at + 24)
                        if kind == 1 and size == 78 and any(struct.unpack_from("<I", b, at + 8)) and \
                                struct.unpack_from("<IH", b, at + 28 + 36)[1]:
                            n += 1
    return n

def fsck(prog, *opt):
    p = run(prog, *opt, *DEV, ok=())
    lines = [l for l in p.stdout.splitlines() if l.startswith("[")]
    # An older module leaves mcells that are in no map. fsck_advfs calls them an error if the
    # map has other pages or blocks
    left = ("its extent map leaves out mcell", "there are mcells with the rest",
            "than its extent map")
    other = [l for l in lines if not l.startswith("[LEAK]") and not any(t in l for t in left)]
    if other or p.returncode & ~5:
        raise Bad(f"{prog} {' '.join(opt)}: exit {p.returncode}\n" + "\n".join(lines[:12]) + p.stderr[-500:])
    return len(lines)

def fresh():
    global files
    files = [File(f"w{w}-{i}") for w in range(WORKERS) for i in range(FILES)]
    for d in DEV:
        run("wipefs", "-aq", d)
        run("dd", "if=/dev/zero", f"of={d}", "bs=1M", "count=1", "conv=fsync")
    size = int(run("blockdev", "--getsize64", DEV[0]).stdout) >> 20
    run("/opt/advfs/mkfs_advfs", "-F", "-s", f"{size}m", "-d", "bounce", "-f", "default", DEV[0])
    run("mount", "-t", "advfs", DEV[0], M)
    fd = os.open(M, os.O_RDONLY)
    for d in DEV[1:]:
        fcntl.ioctl(fd, 1 << 30 | 264 << 16 | ord("A") << 8 | 1, struct.pack("256sII", d.encode(), 0, 0))
    os.close(fd)
    run("umount", M)

def bounce(n):
    trace = []
    try:
        mount()
        work(rnd.uniform(0.3, 1.5), True)
        run("umount", M)
        for k in range(rnd.choice((1, 1, 2, 3))):
            b = rnd.choice(olds)
            trace.append(b)
            module(f"{OLD}/{b}/advfs.ko")
            mount()
            check(f"{b} after the crash")
            if not k:
                run("umount", M)
                c = notes()
                count["notes that an old module got"] += c
                count["rounds with notes"] += c > 0
                mount()
            if rnd.random() < 0.4:
                run("umount", M)
                count["leaks that an old fsck freed"] += fsck(f"{OLD}/{b}/fsck_advfs", "-p")
                trace.append("fsck -p")
                mount()
                check(f"{b} after its fsck")
            crash = rnd.random() < 0.7
            work(rnd.uniform(0.3, 1.5), crash)
            trace.append("crash" if crash else "umount")
            run("umount", M)
        module(NEW)
        run("dmesg", "-C")
        mount()
        check("the new module")
        d = run("dmesg").stdout
        count["mounts that found unused mcells"] += "extent mcells they did not use" in d
        if rnd.random() < 0.5:      # what was noted long ago is settled before a change
            work(rnd.uniform(0.2, 0.8), False)
            trace.append("new works")
            run("umount", M)
            mount()
            check("the new module after its work")
        run("umount", M)
        count["leaks at the end"] += fsck(FSCK, "-n")
        fsck(FSCK, "-p")
        mount()
        check("the new module after fsck -p")
        run("umount", M)
    except (Bad, OSError) as e:
        raise Bad(f"round {n}, {' > '.join(trace)}: {e}")

olds = sorted(os.listdir(OLD))
bad = 0
n = 0
module(NEW)
say(f"older builds: {', '.join(olds)}; seed {SEED}")
try:
    while time.time() - start < SECS:
        if n % ROUNDS_FS == 0:
            fresh()
        n += 1
        bounce(n)
        if n % 20 == 0:
            say(f"{n} rounds: " + ", ".join(f"{k} {v}" for k, v in sorted(count.items())))
except (Bad, OSError) as e:
    bad = 1
    say(f"FAIL: {e}")
    run("umount", M, ok=())
    for i, d in enumerate(DEV):
        subprocess.run(f"dd if={d} bs=1M status=none | gzip -1 > /out/bounce-{i}.img.gz", shell=True)
    with open("/out/bounce-files", "wb") as f:
        pickle.dump([vars(f) for f in files], f)
say(f"{n} rounds: " + ", ".join(f"{k} {v}" for k, v in sorted(count.items())))
sys.exit(bad)
