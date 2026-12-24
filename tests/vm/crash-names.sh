#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Crash at many points while names are added, moved and removed, with
# many transactions in the journal that are not written to their place yet. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/crash-names.sh
#
# After a crash the tree must be exactly as after one of the operations, not
# older than the last one before an fsync of any file, which takes all changes to
# the disk. dm-log-writes records the writes and a mark per operation.
set -u
MB=24
DEV=/dev/vda LOG=/dev/vdb M=/mnt/test
REPLAY=/xfstests/src/log-writes/replay-log
OPS=${OPS:-450}
STEP=${STEP:-3}		# mount after every STEPth write, 1 for all

FORCE=
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && FORCE=-F
/opt/advfs/mkfs_advfs $FORCE -s ${MB}m -d crash -f default $DEV >/dev/null || exit 1

cat > /tmp/names.py <<'PY'
import os, pickle, random, subprocess, sys

M = "/mnt/test"

def tree():
    """path -> (type, link count, size or target, value of user.a)"""
    out = {}
    for top, dirs, files in os.walk(M):
        for name in dirs + files:
            p = os.path.join(top, name)
            st = os.lstat(p)
            if os.path.islink(p):
                what = ("l", st.st_nlink, os.readlink(p), None)
            else:
                try:
                    x = os.getxattr(p, "user.a")
                except OSError:
                    x = None
                if os.path.isdir(p):
                    what = ("d", st.st_nlink, 0, x)
                else:
                    with open(p, "rb") as f:
                        what = ("f", st.st_nlink, f.read(), x)
            out[p[len(M):]] = what
    return out

def mark(name):
    subprocess.run(["dmsetup", "message", "lw", "0", "mark", name], check=True)

def record(ops, seed):
    r = random.Random(seed)
    states = [tree()]
    synced = [0]        # the last durable operation when this one was through
    root = os.open(M, os.O_RDONLY)
    serial = 0
    mark("op0")
    done = 0
    while done < ops:
        t = states[-1]
        dirs = [""] + [p for p, w in t.items() if w[0] == "d"]
        files = [p for p, w in t.items() if w[0] != "d"]
        regular = [p for p, w in t.items() if w[0] == "f"]
        serial += 1
        # Names of very different lengths, so that slots are split and joined
        new = M + r.choice(dirs) + "/n%d" % serial + "x" * r.choice((0, 3, 40, 200))
        op = r.choice(("create", "create", "create", "mkdir", "mkdir", "rmdir",
            "rmdir", "unlink", "unlink", "move", "move", "over", "link",
            "symlink", "longlink", "movedir", "write", "write", "xattr"))
        try:
            if op == "create":
                os.close(os.open(new, os.O_CREAT | os.O_EXCL | os.O_WRONLY))
            elif op == "mkdir":
                os.mkdir(new)
            elif op == "rmdir":
                empty = [d for d in dirs[1:]
                    if not any(p.startswith(d + "/") for p in t)]
                os.rmdir(M + r.choice(empty))
            elif op == "unlink":
                os.unlink(M + r.choice(files))
            elif op == "move":
                os.rename(M + r.choice(files), new)
            elif op == "over":
                a, b = r.sample(files, 2)
                os.rename(M + a, M + b)
            elif op == "link":
                os.link(M + r.choice(regular), new)
            elif op == "symlink":
                os.symlink("t%d" % serial, new)
            elif op == "longlink":
                os.symlink("t" * 3000, new)
            elif op == "movedir":
                d = r.choice(dirs[1:])
                if new.startswith(M + d + "/"):
                    continue
                os.rename(M + d, new)
            elif op == "write":
                with open(M + r.choice(regular), "ab", buffering=0) as f:
                    f.write((b"%08d" % serial) * r.choice((10, 1500, 5000)))
                    os.fsync(f.fileno())
            elif op == "xattr":
                os.setxattr(M + r.choice(dirs[1:] + regular), "user.a",
                    b"%d" % serial * r.choice((1, 30)))
        except IndexError:      # nothing to choose from
            continue
        except ValueError:
            continue
        except OSError as e:
            print("FAIL: %s: %s" % (op, e))
            sys.exit(1)
        done += 1
        # Alone, or many operations with one write of the journal
        if op == "write" or r.random() < (0.7 if done // 50 % 2 else 0.1):
            os.fsync(root)
            synced.append(done)
        else:
            synced.append(synced[-1])
        mark("op%d" % done)
        states.append(tree())
    pickle.dump((states, synced), open("/tmp/states", "wb"))

def compare(k):
    states, synced = pickle.load(open("/tmp/states", "rb"))
    have = tree()
    if have in states[synced[k]:k + 2]:
        return 0
    want = states[k:k + 2]
    # An append is not atomic: any part of it can be there
    if len(want) == 2 and have.keys() == want[0].keys() == want[1].keys():
        ok = True
        for p, w in have.items():
            a, b = want[0][p], want[1][p]
            if w in (a, b):
                continue
            ok = ok and w[0] == "f" and w[1] == a[1] and w[3] == a[3] and \
                b[2].startswith(w[2]) and w[2].startswith(a[2])
        if ok:
            return 0
    print("FAIL: not the tree after one of the operations %d to %d" %
        (synced[k], k + 1))
    for w in want:
        for p in sorted(have.keys() | w.keys()):
            if have.get(p) != w.get(p):
                print("  %.60s: %.80r, expected %.80r" % (p, have.get(p), w.get(p)))
        print("  --")
    return 1

if sys.argv[1] == "record":
    record(int(sys.argv[2]), int(sys.argv[3]))
else:
    sys.exit(compare(int(sys.argv[2])))
PY

SEED=${SEED:-$RANDOM}
echo "seed $SEED"
head -c ${MB}M $DEV > /tmp/base.img
dmsetup create lw --table "0 $((MB * 2048)) log-writes $DEV $LOG" || exit 1
mount -t advfs /dev/mapper/lw $M || exit 1
python3 /tmp/names.py record "$OPS" "$SEED" || exit 1
umount $M
dmsetup remove lw

entries=$($REPLAY --log $LOG --num-entries)
echo "$entries writes recorded"
bad=0 k=-1 replayed=0
next=$($REPLAY --log $LOG --find --end-mark op0 | head -n 1); next=${next%%@*}
fail() { echo "FAIL: write $e, seed $SEED: $*"; bad=$((bad + 1)); }
start=$((RANDOM % STEP))
for ((e = 1; e <= entries; e++)); do
	$REPLAY --log $LOG --replay /tmp/base.img --start-entry $((e - 1)) --limit 1 \
	    >/dev/null || { fail "replay-log"; break; }
	while [ -n "$next" ] && [ "$next" -lt "$e" ]; do
		k=$((k + 1))
		next=$($REPLAY --log $LOG --find --end-mark op$((k + 1)) 2>/dev/null | head -n 1)
		next=${next%%@*}
	done
	[ $k -ge 0 ] && [ $((e % STEP)) = $start ] || continue
	cat /tmp/base.img > $DEV
	# fsck replays the journal with code of its own
	if [ $((RANDOM % 4)) = 0 ] && ! /opt/advfs/fsck_advfs -n $DEV > /tmp/fsck.log 2>&1; then
		fail "fsck before the mount"; tail -n 5 /tmp/fsck.log
	fi
	dmesg -c > /dev/null
	mount -t advfs $DEV $M || { fail "does not mount"; dmesg | grep advfs; continue; }
	n=$(dmesg | sed -n 's/.*recovery: \([0-9]*\) transactions.*/\1/p')
	[ "${n:-0}" -le "$replayed" ] || replayed=$n
	! dmesg | grep -q "read-only" || { fail "read-only"; dmesg | grep advfs; }
	python3 /tmp/names.py compare $k || fail "wrong tree"
	umount $M
	if ! /opt/advfs/fsck_advfs -n $DEV > /tmp/fsck.log 2>&1; then
		fail "fsck"; tail -n 5 /tmp/fsck.log
	fi
	if [ $bad -gt 0 ]; then
		gzip -1 < /tmp/base.img > /out/write$e.img.gz
		[ $bad -lt 5 ] || { echo "too many failures"; break; }
	fi
done
echo "up to $replayed transactions replayed, $((k + 1)) operations checked"
echo "$bad failures"
[ $bad = 0 ]
