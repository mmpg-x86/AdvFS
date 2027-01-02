#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""dbcuts.py -- lose the power under a database, and check that nothing is lost

dbcuts.py <pg|mysql> <v4|v5|t64|ext4|xfs> <seconds> <seed> [direct] [unsynced]
dbcuts.py size <v4|v5|t64|ext4|xfs> <seconds> <seed>

The disk is in memory (null_blk) and has a write cache that is lost with the power. In each
round clients change tables, and write down what the database has confirmed. Then the disk
is gone in the middle of it. After that the filesystem and the database have to recover:
  - each confirmed transaction is there, and each is there completely or not at all
  - tables that were made or dropped are there or gone
  - the database finds no damage with its own checks, and the filesystem with fsck
Between two disks the settings of the database change, such as how it writes its log.
Runs in a VM, from tests/vm/db-cuts.sh. ext4 and XFS are there to compare. t64 is AdvFS on a
volume in the layout of Tru64 UNIX. What a filesystem cannot do yet is not used.

With O_DIRECT, MySQL never syncs its doublewrite files. ext4 and XFS store the size of a new
file with the next commit of their log, so they have the files anyway. AdvFS stores it when
the inode is written, up to 30 seconds later, and after a power cut they are empty. Then
nothing repairs a page that was written in part. A filesystem may do that, so dblwr-sync.so
from scripts/machines/db.sh syncs them. "direct" takes only O_DIRECT, and "unsynced" leaves
MySQL as it is. "size" needs no database. It shows after how many seconds a new file is there
that was written like these, and fails if it ever is not.

The filesystem is on a dm-linear device. null_blk alone would not do: when its power goes, the
block layer first tells the filesystem on it to write everything, and only then the cache is
lost. So first the device below the filesystem is replaced by one that has only errors. Each
new disk is tested for this. null_blk needs tests/machines/null_blk-cache.patch.
"""
import ctypes, fcntl, glob, hashlib, mmap, os, random, re, shutil, signal, struct, subprocess, sys, threading, time, traceback
DB, FS, SECS, SEED = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
OPTIONS = sys.argv[5:]
CFG, M, DEV = "/sys/kernel/config/nullb/nullb0", "/mnt/cut", "/dev/mapper/cut"
SIZE = 3072
UID = 2000
PG, MY = "/opt/pg/bin", "/mnt/prog/mysql"
SOCK = "/tmp/dbsock"
WRITERS, BANKERS, KEEP = 4, 4, 200
rnd = random.Random(SEED)
count = {}
ENV = dict(os.environ, HOME="/home/fsgqa", USER="fsgqa", LC_ALL="C", PGHOST=SOCK,
           PGUSER="postgres", PGCTLTIMEOUT="900",
           LD_LIBRARY_PATH=f"/opt/pg/lib:{MY}/lib/private:" + os.environ.get("LD_LIBRARY_PATH", ""))

class Bad(Exception):
    pass

def out(*a):
    # On the console "WARNING:" is a message of the kernel for qemu-xfstests.sh
    print(f"[{time.monotonic():.0f}]", " ".join(map(str, a)).replace("WARNING:", "warning:"), flush=True)

def tally(what):
    count[what] = count.get(what, 0) + 1

def run(*cmd, ok=(0,), db=False, timeout=900, inp=None):
    extra = dict(user=UID, group=UID, extra_groups=[], env=ENV) if db else {}
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                           errors="replace", timeout=timeout, input=inp, **extra)
    except subprocess.TimeoutExpired:
        raise Bad(f"{' '.join(cmd)}: not ready after {timeout} s")
    if p.returncode not in ok:
        raise Bad(f"{' '.join(cmd)}: exit {p.returncode}\n" + "\n".join(p.stdout.splitlines()[-40:]))
    return p.stdout

def put(path, v):
    with open(path, "w") as f:
        f.write(str(v))

# ---- the disk

def table(kind):
    n = SIZE * 2048
    if kind == "error":
        # Not the target "error": a flush of the cache is a success there, and a database
        # would confirm what is in the cache and will be lost
        return f"0 {n} flakey /dev/nullb0 0 0 3600 2 error_reads error_writes"
    return f"0 {n} linear /dev/nullb0 0"

def new_disk():
    if os.path.isdir(CFG):
        put(f"{CFG}/power", 0)
        os.rmdir(CFG)
    os.mkdir(CFG)
    cache = rnd.choice((8, 32, 128, 512))
    # The metadata of Tru64 are in pieces of 1024 bytes
    sector = 512 if FS == "t64" else 4096
    for k, v in (("size", SIZE), ("blocksize", sector), ("memory_backed", 1), ("cache_size", cache),
                 ("discard", 1), ("irqmode", 1), ("submit_queues", 4)):
        put(f"{CFG}/{k}", v)
    connect()
    prove()
    return cache

def prove():
    """The disk has to lose what was not flushed, and only that, or a round says nothing"""
    fd = os.open(DEV, os.O_RDWR | os.O_DIRECT)
    buf = mmap.mmap(-1, 4096)
    def write(block, c):
        buf[:] = c * 4096
        os.pwritev(fd, [buf], block * 4096)
    def read(block):
        os.preadv(fd, [buf], block * 4096)
        return buf[:1]
    write(5, b"A")
    os.fsync(fd)
    write(5, b"B")
    write(5, b"C")
    write(9, b"D")
    if read(5) != b"C":
        raise Bad("the disk does not keep what is written")
    cut()
    try:
        os.fsync(fd)
        raise Bad("a flush is a success after the disk has gone")
    except OSError:
        pass
    os.close(fd)
    disconnect()
    connect()
    fd = os.open(DEV, os.O_RDWR | os.O_DIRECT)
    if read(5) != b"A" or read(9) == b"D":
        raise Bad(f"after a power cut the disk has {read(5)}, {read(9)}, not A and nothing")
    os.close(fd)

def connect():
    put(f"{CFG}/power", 1)
    run("dmsetup", "create", "cut", "--table", table("linear"))

def cut():
    """From here on nothing reaches the disk. What was not flushed is lost in disconnect()."""
    run("dmsetup", "suspend", "--noflush", "--nolockfs", "cut")
    run("dmsetup", "load", "cut", "--table", table("error"))
    run("dmsetup", "resume", "cut")

def disconnect():
    run("dmsetup", "remove", "--retry", "cut")
    put(f"{CFG}/power", 0)

# ---- the filesystem

def make():
    if FS == "v4":
        run("/opt/advfs/mkfs_advfs", "-F", "-s", f"{SIZE}m", "-d", "db", "-f", "default", DEV)
    elif FS == "v5":
        run("/opt/advfs/mkfs_advfs", "-F", "-x", "v5", "-b", f"{rnd.choice((4, 4, 16, 64))}k", DEV)
    elif FS == "t64":
        run("/opt/advfs/mkfs_advfs", "-F", "-T", "-l", rnd.choice(("4m", "16m", "64m")), DEV)
    elif FS == "ext4":
        run("mkfs.ext4", "-q", "-F", DEV)
    else:
        run("mkfs.xfs", "-q", "-f", DEV)

def mount():
    os.makedirs(M, exist_ok=True)
    o = {"v5": ["-o", "experimental"], "t64": ["-o", "tru64_write"]}.get(FS, [])
    run("mount", "-t", "advfs" if FS in ("v4", "v5", "t64") else FS, *o, DEV, M)

def can():
    """What the databases use only if the filesystem has it"""
    have, f = set(), f"{M}/probe"
    fd = os.open(f, os.O_RDWR | os.O_CREAT)
    os.write(fd, bytes(65536))
    # Punch a hole
    if ctypes.CDLL(None).fallocate(fd, 3, ctypes.c_long(16384), ctypes.c_long(16384)) == 0:
        have.add("holes")
    os.close(fd)
    try:
        os.close(os.open(f, os.O_RDWR | os.O_DIRECT))
        have.add("direct")
    except OSError:
        pass
    os.unlink(f)
    return have

def umount():
    for i in range(150):
        p = subprocess.run(["umount", M], capture_output=True, text=True)
        if p.returncode == 0:
            return
        time.sleep(0.2)
    raise Bad("umount: " + p.stderr)

LOST = re.compile(r"^\[LEAK\] volume \d+: blocks (\d+)-(\d+) are allocated, but nothing uses them$", re.M)

def lost_blocks():
    """See check() in load.py: version 4 can lose the new blocks of a file that got more than 8
    new areas at one fsync(). That is known, and -p gives the space back. Nothing else may
    be wrong."""
    cmd = ["/opt/advfs/fsck_advfs", "-n", "--strict", DEV]
    text = subprocess.run([cmd[0], "-v", *cmd[1:]], capture_output=True, text=True, errors="replace").stdout
    n = re.search(r"^NOT CLEAN: (\d+) leaks, ", text, re.M)
    odd = [l for l in text.splitlines() if re.match(r"\[(?!OK)", l) and not LOST.match(l)]
    if not n or odd or int(n[1]) != len(LOST.findall(text)):
        return False
    out("known: blocks that no file has:",
        sum(int(b) - int(a) + 1 for a, b in LOST.findall(text)), "in", n[1], "areas")
    tally("checks with lost blocks (known)")
    run(cmd[0], "-p", DEV, ok=(0, 1))
    run(*cmd)
    return True

def fsck(when):
    try:
        if FS in ("v4", "v5"):
            try:
                run("/opt/advfs/fsck_advfs", "-n", "--strict", DEV)
            except Bad:
                if FS != "v4" or not lost_blocks():
                    raise
        elif FS == "t64":
            # A crash can leave blocks behind the end of a file, which Tru64 allows too
            o = run("/opt/advfs/fsck_advfs", "-n", "-v", "--strict", DEV, ok=(0, 4))
            bad = [l for l in o.splitlines() if re.match(r"\s*\[(ERR|LEAK)", l)
                   and not re.search(r"\[LEAK\].* has \d+ pages?, but its size is only ", l)]
            if bad or not re.search(r"^(CLEAN|NOT CLEAN: \d+ leaks?)$", o, re.M):
                raise Bad("\n".join(bad[:40]) or o)
            run("python3", "/images/check.py", "-c", DEV)
        elif FS == "ext4":
            run("e2fsck", "-fn", DEV)
        elif shutil.which("xfs_repair"):
            run("xfs_repair", "-n", DEV)
    except Bad as e:
        raise Bad(f"fsck after {when}: {e}")

BUGS = re.compile(r"BUG:|WARNING:|KASAN|UBSAN|possible circular|blocked for more|Oops|"
                  r"general protection|does not own|run fsck|damaged")

def kernel():
    log = run("dmesg", "-c")
    with open("/out/dmesg-all.txt", "a") as f:
        f.write(log)
    hits = [l for l in log.splitlines() if BUGS.search(l)]
    if hits:
        raise Bad("kernel: " + "\n".join(hits[:10]))

# ---- a new file that nobody syncs

def sizes():
    def write(path, c):
        fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
        buf = mmap.mmap(-1, 1 << 20)
        buf[:] = c * (1 << 20)
        for i in range(4):
            if os.pwritev(fd, [buf], i << 20) != 1 << 20:
                raise Bad(f"short write to {path}")
        os.close(fd)
    lost = 0
    for wait in (0, 1, 6, 45):
        new_disk()
        make()
        mount()
        write(f"{M}/old", b"\0")
        run("sync")
        log = os.open(f"{M}/log", os.O_RDWR | os.O_CREAT, 0o644)
        write(f"{M}/old", b"o")
        write(f"{M}/new", b"n")
        end, n = time.time() + wait, 0
        while n == 0 or time.time() < end:
            os.write(log, b"l" * 512)
            os.fsync(log)
            n += 1
            time.sleep(0.05)
        cut()
        os.close(log)
        umount()
        disconnect()
        connect()
        mount()
        res = []
        for name, size in (("old", 4 << 20), ("new", 4 << 20), ("log", n * 512)):
            data = open(f"{M}/{name}", "rb").read() if os.path.exists(f"{M}/{name}") else b""
            good = data.count(name[:1].encode())
            res.append(f"{name} " + ("right" if good == len(data) == size else f"{good} of {size} bytes, size {len(data)}"))
            if name == "log" and good != size:
                raise Bad("synced data are lost: " + ", ".join(res))
            lost += good != size
        out(f"cut after {wait} s, {n} syncs of log: " + ", ".join(res))
        umount()
        disconnect()
    out("all files are right" if not lost else f"{lost} times a file without a sync was not there")
    sys.exit(bool(lost))

if DB == "size":
    try:
        sizes()
    except Bad as e:
        out("FAIL:", e)
        sys.exit(1)

# ---- the databases

class Client:
    """One connection. do() returns when the database has confirmed all of it."""
    def __init__(self, base="t"):
        if DB == "pg":
            cmd = [f"{PG}/psql", "-qAtX", "-v", "ON_ERROR_STOP=1", base]
        else:
            cmd = [f"{MY}/bin/mysql", "--no-defaults", "-uroot", "-S", f"{SOCK}/my.sock",
                   "-N", "-B", "--unbuffered", base]
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                                  stderr=open("/tmp/clients.err", "a"), bufsize=1, user=UID,
                                  group=UID, extra_groups=[], env=ENV)
        self.n = 0

    def do(self, sql):
        self.n += 1
        # The end is a statement of its own, so it runs after the commit
        try:
            self.p.stdin.write(f"{sql}\nSELECT 'end {self.n}';\n")
            self.p.stdin.flush()
        except (BrokenPipeError, OSError):
            raise EOFError
        rows = []
        while True:
            l = self.p.stdout.readline()
            if not l.endswith("\n"):
                raise EOFError
            l = l.rstrip("\n")
            if l == f"end {self.n}":
                return rows
            rows.append(l)

    def close(self):
        try:
            self.p.stdin.close()
        except OSError:
            pass
        self.p.wait()

def ask(sql, base="t"):
    c = Client(base)
    try:
        return c.do(sql)
    except EOFError:
        raise Bad(f"no answer to {sql[:200]}: " + run("tail", "-n", "5", "/tmp/clients.err"))
    finally:
        c.close()

class Postgres:
    log = f"{M}/d/server.log"
    def settings(self):
        direct = rnd.choice(("", "", "data", "wal", "data,wal,wal_init")) if "direct" in CAN else ""
        s = {"wal_sync_method": rnd.choice(("fdatasync", "fdatasync", "fsync", "open_datasync", "open_sync")),
             "io_method": rnd.choice(("worker", "io_uring", "sync")),
             "wal_init_zero": rnd.choice(("on", "off")), "wal_recycle": rnd.choice(("on", "off")),
             "debug_io_direct": f"'{direct}'", "shared_buffers": rnd.choice(("16MB", "128MB")),
             "checkpoint_timeout": "30s", "max_wal_size": "128MB", "min_wal_size": "32MB",
             "file_copy_method": rnd.choice(("copy", "clone")) if FS in ("xfs", "v5") else "copy",
             "autovacuum_naptime": "3s", "listen_addresses": "''",
             "unix_socket_directories": f"'{SOCK}'", "log_min_messages": "warning",
             "log_checkpoints": "off", "fsync": "on", "full_page_writes": "on"}
        if "wal_init" in direct:
            # Without zeroes PostgreSQL writes one byte, which is not possible with O_DIRECT
            s["wal_init_zero"] = "on"
        self.seg = rnd.choice((1, 16))
        return s

    def create(self):
        s = self.settings()
        run(f"{PG}/initdb", "-D", f"{M}/d/pg", "-U", "postgres", "-A", "trust",
            f"--wal-segsize={self.seg}", "-E", "UTF8", "--no-locale", db=True)
        with open(f"{M}/d/pg/postgresql.conf", "a") as f:
            f.writelines(f"{k} = {v}\n" for k, v in s.items())
            f.flush()
            os.fsync(f.fileno())        # or it is right that it is gone after a cut
        self.start()
        ask("CREATE DATABASE t;", "postgres")
        run(f"{PG}/pgbench", "-i", "-q", "-s", "4", "t", db=True)
        return f"segments {self.seg} MB, " + ", ".join(
            f"{k} {s[k]}" for k in ("wal_sync_method", "io_method", "debug_io_direct", "wal_init_zero",
                                    "wal_recycle", "shared_buffers", "file_copy_method"))

    def start(self):
        try:
            run(f"{PG}/pg_ctl", "-D", f"{M}/d/pg", "-l", self.log, "-w", "-t", "800", "start", db=True)
        except Bad as e:
            raise Bad(f"PostgreSQL does not start: {e}\n" + run("tail", "-n", "40", self.log))

    def stop(self):
        run(f"{PG}/pg_ctl", "-D", f"{M}/d/pg", "-w", "-t", "800", "-m", "fast", "stop", db=True)

    def load(self, secs):
        return [subprocess.Popen([f"{PG}/pgbench", "-n", "-c", "4", "-j", "2", "-T", str(secs), "t"],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, user=UID,
                                 group=UID, extra_groups=[], env=ENV)]

    def extra(self, r, n):
        return r.choice(("CHECKPOINT;", "SELECT 1 FROM pg_switch_wal();", "VACUUM w0;", "VACUUM FULL w1;",
                         "REINDEX TABLE w2;", "CLUSTER bank USING bank_pkey;",
                         f"DROP DATABASE IF EXISTS c;\nCREATE DATABASE c TEMPLATE template0 STRATEGY "
                         f"{r.choice(('file_copy', 'wal_log'))};"))

    def check(self):
        got = ask("SELECT (SELECT sum(abalance) FROM pgbench_accounts), (SELECT sum(tbalance) FROM "
                  "pgbench_tellers), (SELECT sum(bbalance) FROM pgbench_branches), "
                  "(SELECT coalesce(sum(delta), 0) FROM pgbench_history);")[0].split("|")
        if len(set(got)) != 1:
            raise Bad(f"pgbench: the sums are not the same: {got}")
        run(f"{PG}/pg_amcheck", "-a", "--install-missing", "--heapallindexed", "--parent-check", db=True)

    def offline(self):
        run(f"{PG}/pg_checksums", "--check", "-D", f"{M}/d/pg", db=True)

    def complaints(self, text):
        # DROP DATABASE is repeated in the recovery, and its folder can be gone already
        text = re.sub(r'.*WARNING:  could not open directory "base/\d+": No such file.*\n'
                      r'(?=.*CONTEXT:  WAL redo at \S+ for Database/DROP)', "", text)
        # The end of the log can be a record of which only a part was written. verify() finds
        # out if that was too early
        text = re.sub(r".*LOG:  incorrect resource manager data checksum in record.*\n", "", text)
        return [l for l in text.splitlines() if re.search(
            r"PANIC|invalid page|checksum|corrupt|could not (read|open|access|stat|fsync)|missing chunk", l)]

class MySQL:
    log = f"{M}/d/server.log"
    def create(self):
        s = {"innodb_flush_method": rnd.choice(("fsync", "O_DSYNC", *("O_DIRECT",) * 2 * ("direct" in CAN))),
             "innodb_page_size": rnd.choice(("4k", "16k", "16k", "64k")),
             "innodb_use_native_aio": rnd.choice((0, 1, 1)),
             "innodb_buffer_pool_size": rnd.choice(("32M", "128M")),
             "innodb_redo_log_capacity": rnd.choice(("16M", "64M")),
             "innodb_extend_and_initialize": rnd.choice(("ON", "OFF")),
             "innodb_flush_neighbors": rnd.choice((0, 1))}
        if "direct" in OPTIONS:
            s["innodb_flush_method"] = "O_DIRECT"
        self.env = dict(ENV)
        if s["innodb_flush_method"] == "O_DIRECT" and "unsynced" not in OPTIONS:
            self.env["LD_PRELOAD"] = "/images/dblwr-sync.so"
        # Page compression makes holes in the files
        self.holes = "holes" in CAN and s["innodb_page_size"] == "16k" and rnd.random() < 0.6
        shown = ", ".join(f"{k[7:]} {v}" for k, v in s.items()) + (", page compression" if self.holes else "")
        s |= {"innodb_flush_log_at_trx_commit": 1, "sync_binlog": 1, "innodb_doublewrite": "ON",
              "max_binlog_size": "8M", "datadir": f"{M}/d/my", "basedir": MY, "mysqlx": "OFF",
              "skip_networking": "ON", "socket": f"{SOCK}/my.sock", "pid_file": f"{SOCK}/my.pid",
              "log_error": self.log, "max_allowed_packet": "64M", "innodb_buffer_pool_load_at_startup": "OFF",
              "secure_file_priv": "NULL", "performance_schema": "OFF"}
        with open("/tmp/my.cnf", "w") as f:
            f.write("[mysqld]\n" + "".join(f"{k} = {v}\n" for k, v in s.items()))
        run(f"{MY}/bin/mysqld", "--defaults-file=/tmp/my.cnf", "--initialize-insecure", db=True)
        self.start()
        ask("CREATE DATABASE t;", "mysql")
        return shown

    def start(self):
        self.p = subprocess.Popen([f"{MY}/bin/mysqld", "--defaults-file=/tmp/my.cnf"], env=self.env,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, user=UID,
                                  group=UID, extra_groups=[])
        end = time.time() + 800
        while time.time() < end and self.p.poll() is None:
            if subprocess.run([f"{MY}/bin/mysqladmin", "--no-defaults", "-uroot", "-S", f"{SOCK}/my.sock",
                               "ping"], capture_output=True, env=ENV).returncode == 0:
                return
            time.sleep(0.3)
        raise Bad(f"MySQL does not start, exit {self.p.poll()}\n" + run("tail", "-n", "40", self.log))

    def stop(self):
        run(f"{MY}/bin/mysqladmin", "--no-defaults", "-uroot", "-S", f"{SOCK}/my.sock", "shutdown", db=True)
        self.p.wait(800)

    def load(self, secs):
        return []

    def extra(self, r, n):
        return r.choice(("FLUSH LOGS;", "PURGE BINARY LOGS BEFORE NOW();", "OPTIMIZE TABLE w0;",
                         "ALTER TABLE w1 ENGINE=InnoDB;", "ALTER TABLE w2 ADD COLUMN x INT, ALGORITHM=INSTANT;\n"
                         "ALTER TABLE w2 DROP COLUMN x, ALGORITHM=INPLACE;",
                         "FLUSH TABLES;"))

    def check(self):
        o = run(f"{MY}/bin/mysqlcheck", "--no-defaults", "-uroot", "-S", f"{SOCK}/my.sock", "-c", "-e",
                "--all-databases", db=True)
        bad = [l for l in o.splitlines() if not re.search(r"\sOK$", l)]
        if bad:
            raise Bad("mysqlcheck: " + "\n".join(bad[:20]))

    def offline(self):
        for f in glob.glob(f"{M}/d/my/**/*.ibd", recursive=True) + glob.glob(f"{M}/d/my/ibdata*"):
            run(f"{MY}/bin/innochecksum", f, db=True)

    def complaints(self, text):
        return [l for l in text.splitlines() if re.search(r"\[ERROR\]|corrupt|Assertion", l)]

S = Postgres() if DB == "pg" else MySQL()

# ---- clients that know what they did

def pad(k, v, n):
    return (hashlib.md5(f"{k}/{v}".encode()).hexdigest() * (n // 32 + 1))[:n]

def ops(me, n):
    """What transaction n of a writer does: rows (k, v, size), size None to delete"""
    r = random.Random(f"{SEED}/{vol}/{me}/{n}")
    size = lambda: r.choice((0, 10, 500, 500, 5000, 100000))
    w = [(n, n, size())]
    if n > KEEP:
        w.append((n - KEEP, 0, None))
    for _ in range(r.randrange(3)):
        k = r.randrange(max(1, n - KEEP + 1), n + 1)
        w.append((k, n, size()))
    return w

class Writer:
    def __init__(self, me):
        self.me, self.sent, self.done = me, 0, 0

    def sql(self, n):
        q = ["BEGIN;"]
        for k, v, size in ops(self.me, n):
            text = None if size is None else f"left(repeat(md5('{k}/{v}'), {size // 32 + 1}), {size})"
            if size is None:
                q.append(f"DELETE FROM w{self.me} WHERE k = {k};")
            elif k == n and v == n and not any(l.startswith("INSERT") for l in q):
                q.append(f"INSERT INTO w{self.me} VALUES ({k}, {v}, {text});")
            else:
                q.append(f"UPDATE w{self.me} SET v = {v}, pad = {text} WHERE k = {k};")
        q.append(f"UPDATE state SET n = {n} WHERE w = {self.me};\nCOMMIT;")
        return "\n".join(q)

    def work(self):
        try:
            c = self.c = Client()
            while not stop.is_set():
                self.sent = self.done + 1
                c.do(self.sql(self.sent))
                self.done = self.sent
            c.close()
        except EOFError:
            pass

    def verify(self):
        n = int(ask(f"SELECT n FROM state WHERE w = {self.me};")[0])
        if not self.done <= n <= self.sent:
            raise Bad(f"writer {self.me}: {n} transactions are there, {self.done} were confirmed, "
                      f"{self.sent} were sent")
        want = {}
        for i in range(max(1, n - 2 * KEEP), n + 1):
            for k, v, size in ops(self.me, i):
                if size is None:
                    want.pop(k, None)
                else:
                    want[k] = (v, size)
        sep = "|" if DB == "pg" else "\t"
        got = {}
        for l in ask(f"SELECT k, v, length(pad), md5(pad) FROM w{self.me};"):
            k, v, size, h = l.split(sep)
            got[int(k)] = (int(v), int(size), h)
        for k in set(got) | set(want):
            w = want.get(k)
            w = w and (*w, hashlib.md5(pad(k, *w).encode()).hexdigest())
            if got.get(k) != w:
                raise Bad(f"writer {self.me}: after {n} transactions row {k} is {got.get(k)}, "
                          f"but has to be {w}")
        self.done = self.sent = n
        return len(got)

class Banker:
    """Moves money between accounts. The sum stays, and the history says the same."""
    def __init__(self, me):
        self.me = me

    def work(self):
        r = random.Random()
        try:
            c = self.c = Client()
            while not stop.is_set():
                a, b = sorted(r.sample(range(1000), 2))
                x = r.randrange(-500, 500)
                c.do(f"BEGIN;\nUPDATE bank SET bal = bal + {x} WHERE id = {a};\n"
                     f"UPDATE bank SET bal = bal - {x} WHERE id = {b};\n"
                     f"INSERT INTO hist(a, b, x) VALUES ({a}, {b}, {x});\nCOMMIT;")
                self.n = getattr(self, "n", 0) + 1
            c.close()
        except EOFError:
            pass

class Tables:
    """Makes and drops tables, and other work with files"""
    def __init__(self):
        self.n, self.there, self.maybe = 0, {}, {}

    def work(self):
        r = random.Random()
        try:
            c = self.c = Client()
            while not stop.is_set():
                x = r.random()
                if x < 0.4 or not self.there:
                    self.n += 1
                    rows = r.choice((10, 3000))
                    self.maybe[self.n] = rows
                    kind = " COMPRESSION='zlib'" if DB == "mysql" and S.holes and r.random() < 0.5 else ""
                    c.do(f"CREATE TABLE d{self.n} (i INT PRIMARY KEY, t TEXT){kind};\n"
                         f"INSERT INTO d{self.n} SELECT i, repeat(md5('x'), 8) FROM numbers WHERE i < {rows};")
                    del self.maybe[self.n]
                    self.there[self.n] = rows
                elif x < 0.7 and len(self.there) > 3 or len(self.there) > 25:
                    k = r.choice(list(self.there))
                    self.maybe[k] = self.there.pop(k)
                    c.do(f"DROP TABLE d{k};")
                    del self.maybe[k]
                else:
                    c.do(S.extra(r, self.n))
            c.close()
        except EOFError:
            pass

    def verify(self):
        have = {int(t[1:]) for t in ask(
            "SELECT table_name FROM information_schema.tables WHERE table_schema = "
            + ("'public'" if DB == "pg" else "'t'") + ";") if re.fullmatch(r"d\d+", t)}
        if set(self.there) - have or have - set(self.there) - set(self.maybe):
            raise Bad(f"tables: missing {sorted(set(self.there) - have)}, dropped but there "
                      f"{sorted(have - set(self.there) - set(self.maybe))}")
        for k in have:
            n = int(ask(f"SELECT count(*) FROM d{k} WHERE t = repeat(md5('x'), 8);")[0])
            # A table can be there without its rows if both were not confirmed
            if n != self.there.get(k, n) or (k in self.maybe and n not in (0, self.maybe[k])):
                raise Bad(f"table d{k} has {n} rows, {self.there.get(k, self.maybe.get(k))} were put in")
            self.there.setdefault(k, n)
        self.maybe = {}
        return len(have)

# ---- one round

vol = 0
CAN = set()
stop = threading.Event()
workers = []

def fresh():
    global vol, workers, CAN
    vol += 1
    cache = new_disk()
    make()
    mount()
    CAN = can()
    os.makedirs(f"{M}/d")
    os.chown(f"{M}/d", UID, UID)
    os.makedirs(SOCK, exist_ok=True)
    os.chown(SOCK, UID, UID)
    out(f"disk {vol}: write cache {cache} MB, filesystem has {sorted(CAN)}")
    s = S.create()
    kind = "TEXT" if DB == "pg" else "LONGTEXT"
    serial = "BIGSERIAL PRIMARY KEY" if DB == "pg" else "BIGINT AUTO_INCREMENT PRIMARY KEY"
    q = [f"CREATE TABLE w{i} (k BIGINT PRIMARY KEY, v BIGINT, pad {kind});" for i in range(WRITERS)]
    if DB == "pg":
        q += [f"ALTER TABLE w{i} ALTER COLUMN pad SET STORAGE EXTERNAL;" for i in range(0, WRITERS, 2)]
    if DB == "mysql" and S.holes:
        q += [f"ALTER TABLE w{i} COMPRESSION='zlib';\nOPTIMIZE TABLE w{i};" for i in range(0, WRITERS, 2)]
    q += ["CREATE TABLE state (w INT PRIMARY KEY, n BIGINT);",
          "INSERT INTO state VALUES " + ", ".join(f"({i}, 0)" for i in range(WRITERS)) + ";",
          "CREATE TABLE bank (id INT PRIMARY KEY, bal BIGINT);",
          "INSERT INTO bank VALUES " + ", ".join(f"({i}, 0)" for i in range(1000)) + ";",
          f"CREATE TABLE hist (n {serial}, a INT, b INT, x BIGINT);",
          "CREATE TABLE numbers (i INT PRIMARY KEY);",
          "INSERT INTO numbers VALUES " + ", ".join(f"({i})" for i in range(3000)) + ";"]
    ask("\n".join(q))
    workers = [Writer(i) for i in range(WRITERS)] + [Banker(i) for i in range(BANKERS)] + [Tables()]
    out(f"disk {vol}: {s}")

def alive():
    return subprocess.run(["pgrep", "-u", str(UID)], capture_output=True).returncode == 0

def round(n):
    secs = rnd.uniform(3, 25)
    stop.clear()
    logpos = os.path.getsize(S.log)
    threads = [threading.Thread(target=w.work, daemon=True) for w in workers]
    before = sum(w.done for w in workers if isinstance(w, Writer))
    other = S.load(int(secs) + 60)
    for t in threads:
        t.start()
    time.sleep(secs)
    how = rnd.choice(("power",) * 8 + ("shutdown 1", "shutdown 2"))
    if how == "power":
        cut()
    else:
        fd = os.open(M, os.O_RDONLY)
        fcntl.ioctl(fd, 0x8004587D, struct.pack("I", int(how[-1])))
        os.close(fd)
    tally(how)
    # Some time, so that the database sees the errors. It must not confirm anything now
    time.sleep(rnd.choice((0, 0.5, 2)))
    end = time.time() + 300
    while alive():
        subprocess.run(["pkill", "-9", "-u", str(UID)])
        # One that has ended is still in the list until somebody asks for its status
        for p in other + [getattr(S, "p", None)] + [w.c.p for w in workers if hasattr(w, "c")]:
            if p:
                p.poll()
        time.sleep(0.1)
        if time.time() > end:
            raise Bad(f"programs are stuck after {how}: " + run("ps", "-u", str(UID), "-o", "pid,stat,wchan:32,args"))
    stop.set()
    for t in threads:
        t.join(60)
        if t.is_alive():
            raise Bad("a client does not end")
    for p in other:
        p.wait()
    done = sum(w.done for w in workers if isinstance(w, Writer)) - before
    t = [time.monotonic()]
    umount()
    if how == "power":
        disconnect()
        connect()
    mount()
    t.append(time.monotonic())
    # The database reads its files and replays its own log
    size = os.path.getsize(S.log)
    for f in glob.glob(f"{SOCK}/*") + glob.glob(f"{SOCK}/.s*") + glob.glob(f"{M}/d/pg/postmaster.pid"):
        os.unlink(f)
    S.start()
    t.append(time.monotonic())
    rows = sum(w.verify() for w in workers if isinstance(w, Writer))
    tables = workers[-1].verify()
    total, moved, hist = (int(ask(q)[0]) for q in (
        "SELECT sum(bal) FROM bank;", "SELECT count(*) FROM bank;", "SELECT count(*) FROM hist;"))
    wrong = ask("SELECT count(*) FROM bank LEFT JOIN (SELECT id AS i, sum(x) AS s FROM (SELECT a AS id, x "
                "FROM hist UNION ALL SELECT b, -x FROM hist) AS q GROUP BY id) AS h ON h.i = bank.id "
                "WHERE bal <> coalesce(s, 0);")[0]
    if total != 0 or moved != 1000 or wrong != "0":
        raise Bad(f"bank: sum {total}, {moved} accounts, {wrong} differ from the history")
    S.check()
    with open(S.log, errors="replace") as f:
        f.seek(min(size, os.path.getsize(S.log)))
        bad = S.complaints(f.read())
    if bad:
        raise Bad(f"log of the database after {how}: " + "\n".join(bad[:10]))
    t.append(time.monotonic())
    S.stop()
    S.offline()
    umount()
    fsck(how)
    t.append(time.monotonic())
    kernel()
    mount()
    S.start()
    out(f"round {n}: {secs:.0f} s, {done} writes confirmed, {how}: {rows} rows, {tables} tables, "
        f"{hist} transfers are right. mount, recovery, read, check: " +
        ", ".join(f"{b - a:.1f}" for a, b in zip(t, t[1:])))
    tally("rounds")
    count["confirmed"] = count.get("confirmed", 0) + done

def save(why):
    out("FAIL:", why)
    subprocess.run(["pkill", "-9", "-u", str(UID)])
    open("/out/dmesg-all.txt", "a").write(run("dmesg"))
    for f in ("/tmp/clients.err", S.log):
        subprocess.run(["cp", f, "/out/"], capture_output=True)
    with open("/out/ledger.txt", "w") as f:
        for w in workers:
            f.write(f"{type(w).__name__} {vars(w)}\n")
    subprocess.run(["sync"])
    subprocess.run(["umount", M], capture_output=True)
    subprocess.run("dd if=/dev/nullb0 bs=1M iflag=direct status=none | xz -T4 -1 > /out/disk.img.xz", shell=True)

n = 0
try:
    subprocess.run(["dmesg", "-c"], capture_output=True)
    end = time.time() + SECS
    while time.time() < end:
        if n % 6 == 0:
            if n:
                S.stop()
                umount()
                disconnect()
            fresh()
        n += 1
        round(n)
except Exception as e:
    if not isinstance(e, Bad):
        traceback.print_exc()
    save(e)
    sys.exit(1)
finally:
    out(f"{n} rounds:", ", ".join(f"{k} {v}" for k, v in sorted(count.items())))
