#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# tools-vs-kernel.sh -- check the userspace tools against the kernel module.
#
# A VM fills one volume and unmounts it, and crashes while it uses a second.
# Then the tools have to agree with the kernel:
#   - advfsdb shows the names, attributes and contents that the kernel had
#   - fsck_advfs -S copies out the same tree
#   - advfs-replay leaves the crashed volume as a mount does
#   - fsck_advfs does not repair a mounted volume
#   - the kernel mounts what advfs-replay and "fsck_advfs -p" wrote
# The same with domains of two volumes, if the module can add a volume.
#
# Usage: tests/vm/tools-vs-kernel.sh <bzImage> <advfs.ko> [timeout_sec]
#
# Needs no root. The tools must be built (make all). The images and logs stay
# in $ADVFS_LOG_DIR, by default a new directory in results/tools/.
set -euo pipefail

[ $# -ge 2 ] || { echo "usage: $0 <bzImage> <advfs.ko> [timeout_sec]" >&2; exit 2; }
ROOT=$(git rev-parse --show-toplevel)
BZIMAGE=$(realpath "$1")
KO=$(realpath "$2")
TIMEOUT=${3:-240}
BUILD=${BZIMAGE%/arch/x86/boot/bzImage}
# shellcheck source=scripts/qemu-lib.sh
. "$ROOT/scripts/qemu-lib.sh"
qemu_kvm_group "$0" "$@"
qemu_accel
qemu_check_config "$BUILD"

MKFS=$ROOT/tools/mkfs/mkfs_advfs
DB=$ROOT/tools/advfsdb/advfsdb
FSCK=$ROOT/tools/fsck/fsck_advfs
REPLAY=$ROOT/tools/advfs-replay/advfs-replay
POPULATE=$ROOT/tools/advfsimg-populate/advfsimg-populate
for t in "$MKFS" "$DB" "$FSCK" "$REPLAY" "$POPULATE"; do
	[ -x "$t" ] || { echo "$t is missing: run make all" >&2; exit 2; }
done

DATA=${ADVFS_DATA_DIR:-/data-srv/advfs-dev}
OUT=${ADVFS_LOG_DIR:-$DATA/results/tools/$(date +%Y%m%d-%H%M%S)-$(basename "$BUILD")}
mkdir -p "$OUT"/initrd/{bin,dev,proc,sys,a,b,tmp}
echo "Logs: $OUT"
{
	echo "commit $(git -C "$ROOT" describe --always --dirty)"
	echo "kernel $BZIMAGE"
	echo "module $KO $(sha256sum < "$KO" | cut -c1-16)"
} > "$OUT/run.txt"

cp "$(command -v busybox)" "$KO" "$OUT/initrd/"
mv "$OUT/initrd/busybox" "$OUT/initrd/bin/"
for c in sh mount umount mkdir rm ls cat dd sync echo grep dmesg insmod poweroff touch ln mv \
    stat sleep tr printf find sort chmod chown mknod mkfifo tar seq truncate wc readlink; do
	ln -sf busybox "$OUT/initrd/bin/$c"
done
# fsck_advfs, and to set extended attributes and ACLs, if they are here
for c in "$FSCK" setfattr getfattr setfacl; do
	f=$(command -v "$c") || continue
	rm -f "$OUT/initrd/bin/${c##*/}"
	cp "$f" "$OUT/initrd/bin/"
	ldd "$f" | grep -o '/[^ ]*' | while read -r l; do
		mkdir -p "$OUT/initrd${l%/*}"
		cp -L "$l" "$OUT/initrd$l"
	done
done
cat > "$OUT/vol.c" <<'C'
/* vol <directory> [device]: add a volume, or balance the domain */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
struct volume { char path[256]; unsigned int index, flags; };
int main(int argc, char **argv)
{
	struct volume v = { .index = 0 };
	unsigned int flags = 0;
	int fd = open(argv[1], O_RDONLY);
	int rc;

	if (argc > 2) {
		strncpy(v.path, argv[2], sizeof(v.path) - 1);
		rc = ioctl(fd, _IOW('A', 1, struct volume), &v);
	} else {
		rc = ioctl(fd, _IOW('A', 3, unsigned int), &flags);
	}
	if (rc != 0)
		perror("vol");
	return rc != 0;
}
C
${CC:-gcc} -static -O -Wall -o "$OUT/initrd/bin/vol" "$OUT/vol.c"
cat > "$OUT/initrd/init" <<'INIT'
#!/bin/sh
export PATH=/bin
mount -t proc proc /proc; mount -t sysfs sysfs /sys; mount -t devtmpfs devtmpfs /dev
fail() { echo "TOOLS_VM_FAIL: $*"; dmesg | grep -i advfs | tail -n 20; poweroff -f; }
fill() { # directory
	cd "$1" || return 1
	: > empty; echo hello > small; seq 1 300000 > big; ln small hard; ln -s some/target sym
	mkdir -p d/e/f "with space" many; echo x > "with space/a b"; echo ü > "ünïcode"
	echo long > "$(printf '%0255d' 0)"
	truncate -s 300000 sparse; printf tail >> sparse
	for i in $(seq 1 12); do seq $i 4000 >> frag.a; sync; seq $i 3000 >> frag.b; sync; done
	for i in $(seq 1 300); do echo "file $i" > "many/f$i"; done
	for i in $(seq 1 3 300); do rm "many/f$i"; done
	mv many/f2 d/e/moved; mkfifo pipe; mknod node c 5 300
	# An older module has no extended attributes
	if setfattr -n user.comment -v "a comment" small 2>/dev/null; then
		setfattr -n user.empty small; setfattr -n trusted.x -v 0x00ff10 d
		for i in 100 470 1500; do
			setfattr -n user.len$i -v "$(printf "%0${i}d" 7)" big || return 1
		done
		for i in $(seq 1 60); do setfattr -n user.many$i -v "$i" frag.a || return 1; done
		for i in $(seq 1 3 60); do setfattr -x user.many$i frag.a; done
		setfattr -n user.len470 -v "$(printf %0900d 8)" big
		setfacl -m u:2000:rwx,g:2001:r-- empty; setfacl -m d:u:2000:rwx "with space"
	fi
	chmod 4751 small; chown 12:34 big; touch -d "2001-02-03 04:05:06" d/e/moved
	cd /
}
list() { (cd "$1" && find . -exec stat -c '%n|%F|%a|%u|%g|%s|%h|%Y' {} \; | sort); }
insmod /advfs.ko || fail insmod
if grep -q tools_mode=fill /proc/cmdline; then
	mount -t advfs /dev/vda /a && mount -t advfs /dev/vdb /b || fail mount
	fill /a || fail "fill a"
	# More than the first pages of the BMT and of the tag directory have
	mkdir /a/lots
	for i in $(seq 1 2500); do echo "$i" > /a/lots/$i || fail "file $i"; done
	# fsck must not write to a volume that is in use
	sync
	for o in -p -y; do
		fsck_advfs $o /dev/vda > /tmp/fsck 2>&1
		rc=$?
		cat /tmp/fsck
		[ $rc = 8 ] || fail "fsck_advfs $o of a mounted volume: exit $rc"
	done
	list /a > /tmp/list; tar -cf /dev/vdc -C /a . || fail tar
	dd if=/tmp/list of=/dev/vdd conv=notrunc 2>/dev/null
	(cd /a && find . | sort | while read -r f; do
		/bin/getfattr -h -d -m - -e hex "$f" 2>/dev/null; done) > /tmp/attrs
	dd if=/tmp/attrs of=/dev/vde conv=notrunc 2>/dev/null
	umount /a || fail umount
	fsck_advfs -p /dev/vda || fail "fsck_advfs -p after umount"
	exec 5> /b/open; echo data >&5; rm /b/open
	fill /b || fail "fill b"; sync
	for i in $(seq 1 120); do
		mkdir /b/x$i; echo "$i" > /b/x$i/f; ln /b/x$i/f /b/x$i/g; mv /b/x$i/g /b/d/g$i
		[ $((i % 4)) != 0 ] || rm -r /b/x$i
	done
	sync /dev/vda /dev/vdc /dev/vdd /dev/vde
elif grep -q tools_mode=volumes /proc/cmdline; then
	mount -t advfs /dev/vda /a && mount -t advfs /dev/vdc /b || fail mount
	if vol /a /dev/vdb && vol /b /dev/vdd; then
		for d in /a /b; do
			fill $d || fail "fill $d"
			# More than the first volume has
			for i in 1 2 3 4 5 6; do
				seq $i 1500000 > $d/large$i || fail "large$i"
			done
			vol $d || fail "balance $d"
			mkdir $d/two && fill $d/two || fail "fill $d/two"
			# Files in many pieces, until both volumes are full
			rm $d/large2; sync
			for i in $(seq 1 400); do
				for f in a b; do
					dd if=$d/large3 bs=256k count=1 skip=$((i % 30)) \
						2>/dev/null >> $d/mix.$f && sync || break 2
				done
			done
			[ $i -gt 40 ] && [ $i -lt 400 ] || fail "$i pieces"
			rm $d/large5; sync
		done
		list /a > /tmp/list; tar -cf /dev/vde -C /a . || fail tar
		dd if=/tmp/list of=/dev/vdf conv=notrunc 2>/dev/null
		umount /a || fail umount
		sync
		for i in $(seq 1 120); do
			mkdir /b/x$i; seq $i 20000 > /b/x$i/f; ln /b/x$i/f /b/x$i/g; mv /b/x$i/g /b/d/g$i
			[ $((i % 4)) != 0 ] || rm -r /b/x$i
		done
		rm /b/large4; sync /dev/vde /dev/vdf
	else
		echo TOOLS_VM_NO_VOLUMES
	fi
elif grep -q tools_mode=pairs /proc/cmdline; then
	for d in "vda vdb" "vdc vdd" "vde vdf" "vdg vdh"; do
		mount -t advfs -o volumes=/dev/${d#* } /dev/${d% *} /a || fail "mount $d"
		echo "after $d" > /a/new && cat /a/large* > /dev/null &&
			rm /a/large1 && umount /a || fail "write $d"
	done
else
	for d in vda vdb vdc; do
		mount -t advfs /dev/$d /a || fail "mount $d"
		echo "after $d" > /a/new && umount /a || fail "write $d"
	done
	mount -t advfs /dev/vdd /a || fail "mount vdd"
	[ "$(find /a | wc -l)" = 120 ] && grep -q nested /a/subdir/nested/testfile.txt &&
		[ "$(readlink /a/link.txt)" = hello.txt ] || fail "files of advfsimg-populate"
	echo more > /a/subdir/new && rm /a/file_000.dat && umount /a || fail "write vdd"
fi
dmesg > /tmp/dmesg; grep -E "$(cat /pat)" /tmp/dmesg && fail "the kernel reports a bug"
echo TOOLS_VM_PASS
poweroff -f
INIT
printf '%s' "$KERNEL_BUG_PAT" > "$OUT/initrd/pat"
chmod +x "$OUT/initrd/init"
(cd "$OUT/initrd" && find . | cpio -o -H newc 2>/dev/null | gzip -1) > "$OUT/initrd.gz"

vm() { # mode disk...
	local mode=$1 d args=()
	shift
	for d in "$@"; do args+=(-drive "file=$OUT/$d,format=raw,if=virtio,cache=writeback"); done
	timeout "$TIMEOUT" qemu-system-x86_64 "${QEMU_ACCEL[@]}" -smp 4 -m 4096 -display none \
		-serial "file:$OUT/console-$mode.log" -no-reboot -kernel "$BZIMAGE" -initrd "$OUT/initrd.gz" \
		-append "console=ttyS0 panic=-1 panic_on_oops=1 no5lvl nokaslr printk.time=1 tools_mode=$mode" \
		"${args[@]}" > "$OUT/qemu-$mode.log" 2>&1 || true
	grep -q TOOLS_VM_PASS "$OUT/console-$mode.log" ||
		{ tail -n 40 "$OUT/console-$mode.log"; echo "FAIL: the VM did not finish ($mode)"; exit 1; }
}

nfail=0
check() { # what, command...
	local what=$1
	shift
	if "$@" > "$OUT/last.log" 2>&1; then
		echo "ok    $what"
	else
		echo "FAIL  $what (exit $?)"
		head -n 20 "$OUT/last.log"
		nfail=$((nfail + 1))
	fi
}

"$MKFS" -s 256m "$OUT/clean.img" > "$OUT/mkfs.log"
"$MKFS" -s 256m "$OUT/crash.img" >> "$OUT/mkfs.log"
truncate -s 64m "$OUT/tree.tar"
truncate -s 1m "$OUT/list.raw"
truncate -s 1m "$OUT/attrs.raw"
vm fill clean.img crash.img tree.tar list.raw attrs.raw

# What the kernel had, against the metadata that advfsdb reads
tr -d '\0' < "$OUT/list.raw" > "$OUT/list.kernel"
"$DB" "$OUT/clean.img" export json > "$OUT/clean.json"
cat > "$OUT/list.py" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
f = {x["tag"]: x for x in d["files"]}
kind = {"file": "regular file", "directory": "directory", "symlink": "symbolic link",
        "fifo": "fifo", "character device": "character special file"}
out = []
def show(path, x):
    k = kind[x["type"]]
    if k == "regular file" and x["size"] == 0:
        k = "regular empty file"
    out.append("%s|%s|%o|%d|%d|%d|%d|%d" % (path, k, x["mode"], x["uid"], x["gid"],
               x["size"], x["nlink"], x["mtime"]))
    for e in x.get("entries", []):
        if e["name"] not in (".", ".."):
            name = e["name"].encode("latin-1").decode("utf-8")
            assert f[e["tag"]]["seq"] == e["seq"]
            show(path + "/" + name, f[e["tag"]])
show(".", f[2])
sys.stdout.write("".join(sorted(x + "\n" for x in out)))
PY
python3 -I "$OUT/list.py" "$OUT/clean.json" > "$OUT/list.tools"
LC_ALL=C sort -o "$OUT/list.kernel" "$OUT/list.kernel"
LC_ALL=C sort -o "$OUT/list.tools" "$OUT/list.tools"
[ "$(wc -l < "$OUT/list.kernel")" -gt 200 ] || { echo "FAIL  the kernel listed too few files"; nfail=1; }
check "names and attributes are the same" diff "$OUT/list.kernel" "$OUT/list.tools"

tr -d '\0' < "$OUT/attrs.raw" | grep -v '^$' > "$OUT/attrs.kernel" || true
cat > "$OUT/attrs.py" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
f = {x["tag"]: x for x in d["files"]}
paths = {}
def walk(path, x):
    paths[path] = x
    for e in x.get("entries", []):
        if e["name"] not in (".", ".."):
            walk(path + "/" + e["name"].encode("latin-1").decode("utf-8"), f[e["tag"]])
walk(".", f[2])
for p in sorted(paths, key=lambda p: p.encode()):
    a = paths[p].get("xattrs", [])
    if a:
        print("# file: " + p)
    for x in a:
        print(x["name"] + "=0x" + x["value"])
PY
python3 -I "$OUT/attrs.py" "$OUT/clean.json" > "$OUT/attrs.tools"
# Each attribute with the name of its file in front, in a fixed order
attr_lines() {
	sed 's|^# file: \./|# file: |' "$1" |
	    awk '/^# file: / { f = substr($0, 9); next } { print f ": " $0 }' |
	    LC_ALL=C sort
}
if [ -s "$OUT/attrs.kernel" ]; then
	check "extended attributes and ACLs are the same" \
		diff <(attr_lines "$OUT/attrs.kernel") \
		<(attr_lines "$OUT/attrs.tools")
else
	echo "skip  extended attributes: the module has none"
fi

mkdir "$OUT/tree.kernel"
# Only root can make the device node
tar -xf "$OUT/tree.tar" -C "$OUT/tree.kernel" 2> "$OUT/tar.log" || true
"$FSCK" -S "$OUT/tree.tools" "$OUT/clean.img" > "$OUT/salvage.log" 2>&1 || true
check "contents are the same" diff -r --no-dereference -x pipe -x node "$OUT/tree.kernel" "$OUT/tree.tools"
check "hard links are kept" test "$OUT/tree.tools/small" -ef "$OUT/tree.tools/hard"
if [ -s "$OUT/attrs.kernel" ]; then
	check "fsck_advfs -S copies extended attributes" test \
		"$(getfattr --absolute-names --only-values -n user.comment "$OUT/tree.tools/small")" = "a comment"
fi
check "advfsdb cat" cmp <("$DB" "$OUT/clean.img" cat /frag.a) "$OUT/tree.kernel/frag.a"
check "the unmounted volume is clean" "$FSCK" --strict "$OUT/clean.img"
grown() {
	python3 -I - "$OUT/clean.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
print(json.dumps({k: v for k, v in d.items() if k != "files"}, indent=1))
sys.exit(max(x["tag"] for x in d["files"]) <= 2044)
PY
}
check "the tag directory has more than two pages" grown
check "advfsdb verify" "$DB" "$OUT/clean.img" verify

# Images without the contents of files. fsck_advfs has to say the same of them,
# but a copy with other names has an empty journal.
metadump() { # name of the copy, option or "", volume...
	local out=$1 opt=$2 i=0 copies=() vols=()
	shift 2
	for v in "$@"; do
		i=$((i + 1))
		copies+=("$OUT/$out$i.meta")
		[ $i = 1 ] || vols+=(-V "$v")
	done
	"$DB" "${vols[@]}" "$1" metadump ${opt:+"$opt"} "${copies[@]}" &&
		diff <("$FSCK" "$@" 2>&1 | grep -v "^The volume was not unmounted") \
			<("$FSCK" "${copies[@]}" 2>&1 | grep -v "^The volume was not unmounted")
}
check "metadump" metadump clean "" "$OUT/clean.img"
check "metadump -n" metadump named -n "$OUT/clean.img"
check "metadump of the crashed volume" metadump crash "" "$OUT/crash.img"
check "metadump -n of the crashed volume" metadump crash-n -n "$OUT/crash.img"
"$DB" "$OUT/named1.meta" export json > "$OUT/named.json"
check "metadump -n has the names and attributes" \
	diff "$OUT/list.tools" <(python3 -I "$OUT/list.py" "$OUT/named.json" | LC_ALL=C sort)
for s in "with space" some/target "a comment"; do
	check "metadump leaves out \"$s\"" \
		sh -c "! grep -a -q '$s' '$OUT/clean1.meta' '$OUT/crash1.meta'"
done

# The crashed volume: by the kernel, by advfs-replay, and by fsck -p
for v in kernel replay preen; do cp --sparse=always "$OUT/crash.img" "$OUT/$v.img"; done
check "the crashed volume needs replay" sh -c "'$REPLAY' '$OUT/crash.img' scan | grep -q 'transactions to replay'"
check "the crashed volume has no errors" "$FSCK" "$OUT/crash.img"
check "advfs-replay" "$REPLAY" "$OUT/replay.img" replay
check "no errors after advfs-replay" "$FSCK" "$OUT/replay.img"
"$FSCK" -p "$OUT/preen.img" > "$OUT/preen.log" 2>&1 || true
check "nothing left after fsck -p" "$FSCK" --strict "$OUT/preen.img"
"$DB" "$OUT/replay.img" export json > "$OUT/replay.json"
"$MKFS" -s 64m "$OUT/populate.img" > "$OUT/populate.log"
"$POPULATE" "$OUT/populate.img" 2>> "$OUT/populate.log"
vm replay kernel.img replay.img preen.img populate.img
# Both had one more file written by the VM, at another time
list_after() { # name of the list, volume, options...
	"$DB" "${@:3}" "$OUT/$2.img" export json > "$OUT/$1.json"
	python3 -I "$OUT/list.py" "$OUT/$1.json" | grep -v '^\./new|' |
		sed 's/^\(\.|.*\)|[0-9]*$/\1/' > "$OUT/list.$1"
}
list_after kernel kernel
list_after replay replay
check "advfs-replay and the kernel agree" diff "$OUT/list.kernel" "$OUT/list.replay"
for v in kernel replay preen populate; do
	check "no errors after the kernel used $v.img" "$FSCK" --strict "$OUT/$v.img"
done

# Domains of two volumes: one unmounted, one crashed
"$MKFS" -s 64m "$OUT/two1.img" >> "$OUT/mkfs.log"
# The kernel wraps around in the smallest journal that there is
"$MKFS" -s 64m -l 272k "$OUT/ctwo1.img" >> "$OUT/mkfs.log"
truncate -s 96m "$OUT/two2.img" "$OUT/ctwo2.img"
truncate -s 192m "$OUT/two.tar"
truncate -s 1m "$OUT/two.raw"
vm volumes two1.img two2.img ctwo1.img ctwo2.img two.tar two.raw
if grep -q TOOLS_VM_NO_VOLUMES "$OUT/console-volumes.log"; then
	echo "skip  two volumes: the module cannot add one"
else
	two=("$OUT/two1.img" "$OUT/two2.img")
	check "two volumes: no errors" "$FSCK" --strict "${two[@]}"
	for v in "${two[@]}"; do
		check "two volumes: only ${v##*/} is not enough" \
			sh -c "'$FSCK' '$v'; [ \$? = 8 ]"
	done
	"$DB" -V "${two[1]}" "${two[0]}" export json > "$OUT/two.json"
	python3 -I "$OUT/list.py" "$OUT/two.json" | LC_ALL=C sort > "$OUT/two.tools"
	tr -d '\0' < "$OUT/two.raw" | LC_ALL=C sort > "$OUT/two.kernel"
	check "two volumes: names and attributes" diff "$OUT/two.kernel" "$OUT/two.tools"
	check "two volumes: metadump" metadump two "" "${two[@]}"
	check "two volumes: metadump after the crash" \
		metadump ctwo "" "$OUT/ctwo1.img" "$OUT/ctwo2.img"
	mkdir "$OUT/two.tree"
	tar -xf "$OUT/two.tar" -C "$OUT/two.tree" 2>> "$OUT/tar.log" || true
	"$FSCK" -S "$OUT/two.salvage" "${two[@]}" > "$OUT/two-salvage.log" 2>&1 || true
	check "two volumes: contents" \
		diff -r --no-dereference -x pipe -x node "$OUT/two.tree" "$OUT/two.salvage"
	for v in kernel replay preen damage; do
		[ $v = damage ] && from=two || from=ctwo
		for i in 1 2; do
			cp --sparse=always "$OUT/$from$i.img" "$OUT/two-$v$i.img"
		done
	done
	# A repair writes the extent maps of files on both volumes again
	cat > "$OUT/damage.py" <<'PY'
import json, re, subprocess, sys
db, one, two = sys.argv[1:4]
def run(*cmd):
    return subprocess.run([db, "-V", two, *cmd], check=True, text=True,
                          stdout=subprocess.PIPE).stdout
bmt, vol = {}, 0
for l in run(one, "volumes").splitlines():
    if m := re.match(r"Volume (\d+): ", l):
        vol = int(m[1])
    if " BMT " in l:
        r = [tuple(map(int, x)) for x in re.findall(r"(\d+)-(\d+)", l)]
        bmt[vol] = [b for x, y in r for b in range(x, y + 1)]
n = 0
for f in json.loads(run(one, "export", "json"))["files"]:
    if len({x["volume"] for x in f.get("extents", [])}) < 2:
        continue
    chain = re.findall(r"  Mcell (\d+)\.(\d+) on volume (\d+)\n.*\n"
                       r"    record: type=XTRA_XTNTS", run(one, "tag", str(f["tag"])))
    if len(chain) < 2:
        continue
    # The last mcell of the map refers to the first one
    page, cell, v = map(int, chain[-1])
    first = [int(x) for x in chain[0]]
    link = (first[1] | first[0] << 5).to_bytes(4, "little") + first[2].to_bytes(2, "little")
    run("--rw", "-v", str(v), one, "poke", str(bmt[v][page]), str(16 + 292 * cell), link.hex())
    n += 1
print(n, "files damaged")
sys.exit(n < 2)
PY
	damaged=("$OUT"/two-damage[12].img)
	check "two volumes: files on both" python3 -I "$OUT/damage.py" "$DB" "${damaged[@]}"
	check "two volumes: the damage is noticed" sh -c "'$FSCK' '${damaged[0]}' '${damaged[1]}'; [ \$? = 4 ]"
	"$FSCK" -y "${damaged[@]}" > "$OUT/two-damage.log" 2>&1 || true
	check "two volumes: no errors after the repair" "$FSCK" --strict "${damaged[@]}"
	"$FSCK" -S "$OUT/two.repaired" "${damaged[@]}" >> "$OUT/two-damage.log" 2>&1 || true
	check "two volumes: contents after the repair" \
		diff -r --no-dereference -x pipe -x node "$OUT/two.tree" "$OUT/two.repaired"
	check "two volumes: advfs-replay" "$REPLAY" -V "$OUT/two-replay2.img" \
		"$OUT/two-replay1.img" replay
	"$FSCK" -p "$OUT"/two-preen[12].img > "$OUT/two-preen.log" 2>&1 || true
	for v in replay preen; do
		check "two volumes: no errors after $v" "$FSCK" "$OUT/two-$v"[12].img
	done
	vm pairs two-{kernel,replay,preen,damage}{1,2}.img
	for v in kernel replay preen damage; do
		check "two volumes: no errors after the kernel used $v" \
			"$FSCK" "$OUT/two-$v"[12].img
	done
	list_after two-kernel two-kernel1 -V "$OUT/two-kernel2.img"
	list_after two-replay two-replay1 -V "$OUT/two-replay2.img"
	check "two volumes: advfs-replay and the kernel agree" \
		diff "$OUT/list.two-kernel" "$OUT/list.two-replay"
fi
rm -r "${OUT:?}/initrd"
[ "$nfail" = 0 ] || { echo "FAIL: $nfail checks"; exit 1; }
echo "PASS"
