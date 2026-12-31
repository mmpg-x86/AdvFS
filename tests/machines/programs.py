#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""programs.py -- real programs on AdvFS and on ext4, with the same result

programs.py <file system> <folder for the listings> [part...]
    Parts: build    a kernel, from the unpacked source to vmlinux
           git      a repository of that source: commit, gc, clone, branches, worktrees
           sqlite   processes that write to one database, with a rollback journal and with a WAL
           layers   a container on overlayfs: runc, dpkg, files that hide those of lower layers
After each part the file system is stopped without a sync and mounted again. What the program
has finished has to be there. The listing has only what has to be the same on both.

Runs in a VM, from tests/vm/machine-programs.sh. /images has linux.tar.xz and debs/.
"""
import fcntl, glob, hashlib, json, multiprocessing as mp, os, shutil, sqlite3, struct, subprocess, sys, time

M, DEV = "/mnt/test", "/dev/vda"
FS, OUT = sys.argv[1:3]
CPUS = str(os.cpu_count())
ENV = dict(os.environ, HOME="/tmp", LC_ALL="C", KBUILD_BUILD_TIMESTAMP="2026-01-01", KBUILD_BUILD_USER="u",
           KBUILD_BUILD_HOST="h", KBUILD_BUILD_VERSION="1", GIT_CONFIG_GLOBAL="/tmp/gitconfig",
           GIT_AUTHOR_DATE="1700000000 +0000", GIT_COMMITTER_DATE="1700000000 +0000",
           PATH="/usr/sbin:/usr/bin:/sbin:/bin")

def run(cmd, cwd=None, ok=True):
    p = subprocess.run(cmd, cwd=cwd, env=ENV, capture_output=True, text=True, errors="replace",
                       stdin=subprocess.DEVNULL, shell=isinstance(cmd, str))
    if ok and p.returncode:
        raise RuntimeError(f"{cmd}: exit {p.returncode}\n{(p.stdout + p.stderr)[-2500:]}")
    return p.stdout.strip()

def mount():
    run(["mount", "-t", FS, *(["-o", os.environ["OPT"]] if FS == "advfs" and os.environ.get("OPT") else []), DEV, M])

def again():
    """What is not on the disk is lost"""
    fd = os.open(M, os.O_RDONLY)
    fcntl.ioctl(fd, 0x8004587D, struct.pack("I", 2))
    os.close(fd)
    run(["umount", M])
    mount()

def files(top, but=()):
    """Names, kinds, modes and contents"""
    out = []
    for d, dirs, names in os.walk(top):
        dirs[:] = sorted(x for x in dirs if x not in but)
        for n in sorted(names + [x for x in dirs if os.path.islink(f"{d}/{x}")]):
            p = f"{d}/{n}"
            st = os.lstat(p)
            what = os.readlink(p) if os.path.islink(p) else "-"
            if os.path.isfile(p) and not os.path.islink(p):
                with open(p, "rb") as f:
                    what = hashlib.file_digest(f, "sha1").hexdigest()
            out.append(f"{p[len(top):]} {st.st_mode:o} {st.st_size if what != '-' else 0} {what}")
    return out

def same(a, b, what):
    if a != b:
        d = sorted(set(a) ^ set(b))
        raise RuntimeError(f"{what}: {len(d)} differences\n" + "\n".join(d[:10]))

def unpack():
    if not os.path.exists(f"{M}/linux/Makefile"):
        os.makedirs(f"{M}/linux")
        run(f"tar -xJf /images/linux.tar.xz --strip-components=1 -C {M}/linux")

def build():
    unpack()
    s = f"{M}/linux"
    os.makedirs(f"{M}/o")
    run(f"make -s O={M}/o tinyconfig", s)
    run(f"make -s O={M}/o -j{CPUS} vmlinux", s)
    # Nothing is to do the second time, or times or files are wrong
    was = os.stat(f"{M}/o/vmlinux").st_mtime_ns
    run(f"make -s O={M}/o -j{CPUS} vmlinux", s)
    if os.stat(f"{M}/o/vmlinux").st_mtime_ns != was:
        raise RuntimeError("make has made vmlinux again")
    os.sync()
    now = files(f"{M}/o")
    again()
    same(now, files(f"{M}/o"), "the build after a crash")
    was = os.stat(f"{M}/o/vmlinux").st_mtime_ns
    run(f"make -s O={M}/o -j{CPUS} vmlinux", s)
    if os.stat(f"{M}/o/vmlinux").st_mtime_ns != was:
        raise RuntimeError("make has made vmlinux again after the crash")
    run(f"make -s O={M}/o clean", s)
    out = [l for l in now if l.split()[0] in ("/vmlinux", "/System.map", "/.config") or l.split()[0].endswith(".o")]
    shutil.rmtree(f"{M}/o")
    return out

def git():
    unpack()
    s, c = f"{M}/linux", f"{M}/clone"
    open("/tmp/gitconfig", "w").write("[user]\nname = t\nemail = t@example.org\n[init]\ndefaultBranch = main\n"
                                      "[core]\nfsync = all\n[safe]\ndirectory = *\n[gc]\nauto = 0\n[advice]\ndetachedHead = false\n")
    g = lambda a, d=s: run(f"git {a}", d)
    # Half of it is large enough, all of it takes hours
    run("rm -r Documentation drivers/gpu sound; ls -d arch/*/ | grep -v x86 | xargs rm -r", s)
    g("init -q")
    g("add -A -f")
    g("commit -q -m all")
    for i in range(30):     # small commits, many loose objects
        run(f"echo {i} | tee -a $(git ls-files 'kernel/*.c' | sed -n '{i}~9p') > /dev/null", s)
        g(f"commit -q -a -m {i}")
        g(f"branch b{i}")
    g("checkout -q b3")
    run("git mv kernel k2 && git rm -q -r drivers/net && git commit -q -m move", s)
    g("branch side")
    g("checkout -q main")
    g("merge -q -m merge b7")
    g("gc -q")
    g("fsck --full --strict --no-dangling")
    # git says that this is on the disk
    head, refs = g("rev-parse HEAD"), g("for-each-ref")
    again()
    if (head, refs) != (g("rev-parse HEAD"), g("for-each-ref")):
        raise RuntimeError("other references after a crash")
    g("fsck --full --no-dangling")
    g("clone -q --no-hardlinks linux clone", M)
    g("checkout -q side", c)
    g("worktree add -q ../tree b9")
    for d in (s, c, f"{M}/tree"):
        if x := g("status --porcelain", d):
            raise RuntimeError(f"changes in {d}:\n{x[:800]}")
    os.sync()
    now = files(c, (".git",))
    again()
    same(now, files(c, (".git",)), "the clone after a crash")
    for d in (s, c, f"{M}/tree"):
        if x := g("status --porcelain", d):
            raise RuntimeError(f"changes in {d} after a crash:\n{x[:800]}")
        g("fsck --full --no-dangling", d)
    g("repack -q -a -d -f --depth=5 --window=5", c)
    g("fsck --full --no-dangling", c)
    out = [head, refs, g("log --format=%H%T side", c)] + now
    for d in (c, f"{M}/tree", f"{s}/.git"):
        shutil.rmtree(d)
    shutil.rmtree(s)
    return out

def writer(path, me, n, q):
    done = 0
    try:
        db = sqlite3.connect(path, timeout=600, isolation_level=None)
        # With "full", a commit that removes the journal is not on the disk when it returns
        db.execute("pragma synchronous=extra")
        for i in range(n):
            db.execute("begin immediate")
            db.execute("insert into t values(?,?,?)", (me, i, bytes([me]) * (i * 37 % 6000)))
            db.execute("update c set n = n + 1, last = ?", (me,))
            if i % 10 == 9:
                db.execute("delete from t where w = ? and i = ?", (me, i - 5))
            db.execute("rollback" if i % 13 == 5 else "commit")
            done = i
        db.close()
        q.put((me, "ok"))
    except Exception as e:
        q.put((me, f"{e} at {done}"))

def sqlite():
    out = []
    for mode in ("delete", "truncate", "persist", "wal"):
        p = f"{M}/{mode}.db"
        db = sqlite3.connect(p, isolation_level=None)
        if db.execute(f"pragma journal_mode={mode}").fetchone()[0] != mode:
            raise RuntimeError(f"no journal mode {mode}")
        db.execute("create table t(w int, i int, b blob, primary key(w, i))")
        db.execute("create table c(n int, last int)")
        db.execute("insert into c values(0, 0)")
        q = mp.Queue()
        ps = [mp.Process(target=writer, args=(p, k, 400, q)) for k in range(1, 7)]
        for x in ps: x.start()
        for _ in ps:
            if (r := q.get())[1] != "ok":
                raise RuntimeError(f"{mode}: writer {r}")
        for x in ps: x.join()
        if mode != "wal":
            db.close()      # with a WAL the last one to close would clean up
        else:
            db.execute("pragma wal_autocheckpoint=0")
            db.execute("pragma synchronous=extra")
            db.execute("update c set n = n + 0")
            shutil.copy(p, p + ".keep"); shutil.copy(p + "-wal", p + ".keep-wal")
            os.sync()
            db.close()
            db = None
        again()
        for f in (p, p + ".keep") if mode == "wal" else (p,):
            db = sqlite3.connect(f)
            if (r := db.execute("pragma integrity_check").fetchone()[0]) != "ok":
                raise RuntimeError(f"{f}: {r}")
            rows = db.execute("select w, i, b from t order by w, i").fetchall()
            n = db.execute("select n from c").fetchone()[0]
            want = sum(1 for i in range(400) if i % 13 != 5) * 6
            if n != want:
                raise RuntimeError(f"{f}: {n} transactions, not {want}")
            out.append(f"{f} {n} {len(rows)} {hashlib.sha1(repr(rows).encode()).hexdigest()}")
            db.close()
    for f in glob.glob(f"{M}/*.db*"):
        os.unlink(f)
    return out

def layers():
    b = f"{M}/c"
    for d in ("l1", "l2", "up", "work", "root", "b"):
        os.makedirs(f"{b}/{d}")
    # The lowest layer: a small system
    for d in ("bin", "etc", "proc", "sys", "dev", "tmp", "root", "usr/share", "var/lib/dpkg/info", "var/lib/dpkg/updates", "data"):
        os.makedirs(f"{b}/l1/{d}")
    shutil.copy("/opt/busybox", f"{b}/l1/bin/busybox")
    for a in "sh ls cat mv rm cp ln mkdir rmdir tar sha1sum find sort touch chmod seq echo sync".split():
        os.symlink("busybox", f"{b}/l1/bin/{a}")
    for f in ("status", "available"):
        open(f"{b}/l1/var/lib/dpkg/{f}", "w").close()
    for i in range(500):
        os.makedirs(f"{b}/l1/data/{i % 20}", exist_ok=True)
        open(f"{b}/l1/data/{i % 20}/{i}", "w").write(f"{i}\n" * i)
    lay = lambda low, up: run(["mount", "-t", "overlay", "overlay", "-o",
                              f"lowerdir={low},upperdir={up},workdir={b}/work", f"{b}/root"])
    # The second one, made with an overlay as an image is made: dpkg renames and syncs a lot
    lay(f"{b}/l1", f"{b}/l2")
    for d in sorted(glob.glob("/images/debs/*.deb")):
        run(["dpkg", "--root=" + f"{b}/root", "--force-all", "--no-triggers", "--unpack", d])
    run(f"rm -r {b}/root/data/3; mkdir {b}/root/data/3; echo new > {b}/root/data/3/new; rm {b}/root/data/4/4")
    run(["umount", f"{b}/root"])
    os.sync()
    again()
    shutil.rmtree(f"{b}/work"); os.makedirs(f"{b}/work")
    lay(f"{b}/l2:{b}/l1", f"{b}/up")
    if os.listdir(f"{b}/root/data/3") != ["new"] or os.path.exists(f"{b}/root/data/4/4"):
        raise RuntimeError("files of the lower layer are back")
    script = """set -e
cd /data
for i in $(seq 0 19); do for f in $i/*; do echo more >> $f; done; done
mv 5/5 6/moved; rm -r 7; mkdir 7; ln 8/8 8/link; ln -s ../8/8 9/link; chmod 700 10; cp -a 11 copy
tar -cf /tmp/a.tar 12 13; mkdir /tmp/x; tar -xf /tmp/a.tar -C /tmp/x
for i in $(seq 1 300); do echo $i > n.tmp; mv n.tmp n; done
sync
"""
    open(f"{b}/root/run.sh", "w").write(script)
    run(["runc", "spec", "--bundle", f"{b}/b"])
    c = json.load(open(f"{b}/b/config.json"))
    c["root"] = {"path": f"{b}/root", "readonly": False}
    c["process"].update(terminal=False, args=["/bin/sh", "/run.sh"])
    json.dump(c, open(f"{b}/b/config.json", "w"))
    run(["runc", "run", "--no-pivot", "--bundle", f"{b}/b", "test"])
    now = files(f"{b}/root")
    run(["umount", f"{b}/root"])
    os.sync()
    again()
    shutil.rmtree(f"{b}/work"); os.makedirs(f"{b}/work")
    lay(f"{b}/l2:{b}/l1", f"{b}/up")
    same(now, files(f"{b}/root"), "the container after a crash")
    run(["umount", f"{b}/root"])
    shutil.rmtree(b)
    return [l for l in now if "/var/lib/dpkg/" not in l and "/tmp/a.tar" not in l]

bad = 0
run(["mkfs.ext4", "-q", "-F", DEV] if FS == "ext4" else os.environ["MKFS"])
mount()
for part in sys.argv[3:] or ["build", "git", "sqlite", "layers"]:
    began = time.time()
    # In a process of its own, or what it has open would be in the way of the next one
    sys.stdout.flush()
    pid = os.fork()
    if not pid:
        try:
            out = globals()[part]()
            open(f"{OUT}/{FS}.{part}", "w").write("\n".join(out) + "\n")
            print(f"ok   {FS} {part}: {len(out)} lines, {time.time() - began:.0f} s", flush=True)
            os._exit(0)
        except Exception as e:
            print(f"FAIL: {FS} {part}: {e}", flush=True)
            os._exit(1)
    if os.waitpid(pid, 0)[1]:
        bad += 1
        run(f"umount {M}/c/root", ok=False)
run(["umount", M])
if FS == "advfs":
    p = subprocess.run(["/opt/advfs/fsck_advfs", "-n", DEV], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    if p.returncode:
        bad += 1
        print("FAIL: fsck_advfs: " + p.stdout[-1500:])
sys.exit(bool(bad))
