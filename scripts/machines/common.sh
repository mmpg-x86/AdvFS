# SPDX-License-Identifier: GPL-2.0-only
# shellcheck shell=bash
# common.sh -- What the three test machines share. Sourced.
#
# Each machine is a loop on the host that owns one NVMe drive and starts guests on
# it with scripts/qemu-xfstests.sh. Everything is below $CT:
#   trees/    a worktree for each code that is tested
#   build/    the modules
#   runs/     results. Those of passed tests are removed
#   bugs/     a folder for each different problem, with INDEX.md
#   state/    seeds, counters, what a machine is doing now
set -uo pipefail
DATA=${ADVFS_DATA_DIR:-/data-srv/advfs-dev}
CT=${CT:-$DATA/ct}
T=$CT/trees HARNESS=$CT/trees/ct
export XFSTESTS_DIR=$DATA/xfstests-uring GUEST_TOOLS_DIR=$CT/guest-tools ADVFS_DATA_DIR=$DATA
K() { echo "$DATA/kernels/build-$1/arch/x86/boot/bzImage"; }
MAIN_REF=origin/main
# Of tests/vm: those that take hours, or that need something
NOT_OWN='/(tools-vs-kernel|tru64-(images|write|failed-data|damage|space|crash|log-end|names.*|attrs.*|frags.*|fuse|make-volumes)|posix-.*|bench|speed|v5-long|v5-large|large-volume|v5-damage|kunit|machine-.*|db-.*)\.sh$'
# Tests that do not run on disks of 1 GB
BIG=(generic/{038,048,213,256,273,274,275,312,320,460,590,620,694,701,747,781,793,801})
# These do not end in 3 hours on version 4 with KASAN. They need minutes with this kernel
SLOW=(generic/558 generic/757) FAST=mainline-advfs-gcc-fast
V5_REF=origin/m/v5-features
# shellcheck disable=SC1091
[ ! -f "$CT/ct.conf" ] || . "$CT/ct.conf"

# At the start of each round a machine begins anew if its scripts have changed. By hand they
# would only be stopped in the middle of something.
SELF=$(realpath "$0") ARGS=("$@")
scripts_sum() { cat "$(dirname "$SELF")"/*.sh | sha1sum; }
SUM=$(scripts_sum)
reload() {
	[ "$(scripts_sum)" = "$SUM" ] && return
	bash -n "$SELF" && bash -n "$(dirname "$SELF")/common.sh" || return
	say "the scripts have changed, beginning anew"
	exec "$SELF" "${ARGS[@]}"
}

say() { echo "$(date '+%F %T') $*"; }
now() { echo "$(date '+%F %T') $*" > "$CT/state/$MACHINE.now"; say "$*"; }

# drive <serial> <number of the partition>: prints the partition. The serial has to be
# one of the test drives, and neither / nor the data directory may be on it.
drive() {
	local disk part other fs
	grep -qxF -- "$1" "$DATA/test-drives" || { say "$1 is no test drive" >&2; return 1; }
	disk=$(lsblk -dnro NAME,SERIAL | awk -v s="$1" '$2 == s { print $1 }')
	[ "$(wc -w <<< "$disk")" = 1 ] || { say "no drive $1" >&2; return 1; }
	for fs in / "$DATA"; do
		other=$(lsblk -snro NAME,TYPE "$(findmnt -nvo SOURCE -T "$fs")" |
		    awk '$2 == "disk" { print $1 }')
		[ -n "$other" ] && [ "$other" != "$disk" ] || { say "$fs is on $disk" >&2; return 1; }
	done
	part=/dev/${disk}p$2
	case $(lsblk -dnro PARTLABEL "$part") in
	advfs-*) ;;
	*) say "$part has no label of ours" >&2; return 1 ;;
	esac
	# The access right is gone after a boot
	[ -w "$part" ] || sudo -n setfacl -m "u:$(id -un):rw" "$part" || return 1
	echo "$part"
}

# Take the newest code. A tree that does not change keeps its built modules.
update() {
	local t ref
	# The branches can change while a machine runs
	# shellcheck disable=SC1091
	[ ! -f "$CT/ct.conf" ] || . "$CT/ct.conf"
	(
		flock 8
		git -C "$HARNESS" fetch -q origin || say "no fetch, going on with the old code"
		for t in main:$MAIN_REF v5:$V5_REF; do
			ref=${t#*:} t=${t%%:*}
			[ "$(git -C "$T/$t" rev-parse HEAD)" = "$(git -C "$T/$t" rev-parse "$ref")" ] ||
			    git -C "$T/$t" checkout -q --detach "$ref"
		done
	) 8> "$CT/state/update.lock"
}

# module <tree> <kernel>: builds it and prints its path. The commit is in the name, so a
# machine that still runs an older one is not disturbed.
module() {
	local c d ko
	c=$(git -C "$T/$1" rev-parse --short=10 HEAD)
	d=$CT/build/$1-$c-$2 ko=$CT/build/$1-$c-$2.ko
	(
		flock 8
		[ ! -f "$ko" ] || exit 0
		mkdir -p "$d"
		git -C "$T/$1" archive HEAD advfs-linux include lib tests | tar -x -C "$d"
		local llvm=()
		grep -q '^CONFIG_CC_IS_CLANG=y' "$DATA/kernels/build-$2/.config" && llvm=(LLVM=-19)
		make -s -C "$DATA/kernels/build-$2" M="$d/advfs-linux/module" "${llvm[@]}" -j16 modules \
		    > "$d.log" 2>&1 && cp "$d/advfs-linux/module/advfs.ko" "$ko"
	) 8> "$CT/state/build-$1-$2.lock"
	[ -f "$ko" ] || { say "module of $1 does not build for $2, see $d.log" >&2
		bug "build-$1-$2" "the module of $1 does not build for kernel $2" "$d.log" "make" >&2
		return 1; }
	echo "$ko"
}

# tooldir <tree>: builds the tools and prints their folder. It is for one commit, because make
# does not see changes of the library, and a run can still use older ones.
tooldir() {
	local d t
	d=$CT/build/tools-$1-$(git -C "$T/$1" rev-parse --short=10 HEAD)
	(
		flock 8
		[ ! -f "$d/done" ] || exit 0
		rm -r -f "${d:?}"
		mkdir -p "$d"
		git -C "$T/$1" archive HEAD include lib tools tests | tar -x -C "$d"
		for t in mkfs fsck advfs-replay advfsdb advfsimg-populate; do
			make -s -C "$d/tools/$t" >> "$d/log" 2>&1 || exit 1
		done
		touch "$d/done"
	) 8> "$CT/state/tools-$1.lock"
	[ -f "$d/done" ] || { say "the tools of $1 do not build, see $d/log" >&2; return 1; }
	echo "$d/tools"
}

# bug <name> <one line> <file or folder with evidence> <how to repeat it>
bug() {
	local id d new=
	id=$(tr -cs 'A-Za-z0-9._\n' - <<< "$1" | cut -c1-90 | sed 's/-*$//')
	d=$CT/bugs/$id
	(
		flock 7
		[ -d "$d" ] || new=1
		mkdir -p "$d"
		echo "$(date '+%F %T') $MACHINE $3" >> "$d/hits.txt"
		if [ -n "$new" ]; then
			{
				echo "# $2"
				echo
				echo "- First seen: $(date '+%F %T') by machine $MACHINE"
				echo "- State: new"
				echo "- Every time it was seen: hits.txt"
				echo
				echo "## How to repeat it"
				echo
				echo '```sh'
				echo "$4"
				echo '```'
			} > "$d/README.md"
			[ ! -e "$3" ] || cp -r --sparse=always "$3" "$d/first"
			say "NEW BUG $id: $2"
		elif [ -e "$3" ]; then
			rm -r -f "${d:?}/last"
			cp -r --sparse=always "$3" "$d/last"
		fi
	) 7> "$CT/state/bugs.lock"
	[ -d "$d" ]
}

# Is the kernel report only that a processor of the guest stood still, in its serial console?
# That happens when this computer has too much to do
host_stall() { # folder of a test
	# LTP mounts with an old option, which the kernel calls a WARNING
	[ "$(grep -v 'mand mount option' "$1/kernel-bugs.txt" 2>/dev/null | wc -l)" = 0 ] &&
	    [ -s "$1/kernel-bugs.txt" ] && return
	[ -s "$1/kernel-bugs.txt" ] && ! grep -qv 'Call Trace:' "$1/kernel-bugs.txt" &&
	    awk '/clocksource: Watchdog remote CPU|csd: (Detected|Re-sending)|rcu_preempt (detected stalls|kthread starved)/ { at = NR }
		/Comm: / { serial = /Comm: pr\/ttyS|Comm: swapper/ }
		/RIP: / { if (/io_serial_|serial8250|delay_/) serial = 1 }
		/Call Trace:/ { n++; if (!at || NR - at > 80 || (!serial && n == 1)) bad = 1; at = NR }
		END { exit bad || !n }' "$1/console.log"
}
# Are all kernel reports of the test with injected errors about memory that the kernel itself,
# not AdvFS, did not get? The kernel prints a trace for that, fork() for example
injected_oom() { # folder of a test
	[[ $1 == *machine-faults.sh ]] && [ -s "$1/kernel-bugs.txt" ] &&
	    ! grep -qv 'Call Trace:' "$1/kernel-bugs.txt" &&
	    awk '/allocation failed, mode:|page allocation failure: order:/ { at = NR }
		/Call Trace:/ { n++; if (!at || NR - at > 6) bad = 1; at = 0; trace = 1 }
		trace && /\[advfs\]/ { bad = 1 }
		/<\/TASK>/ { trace = 0 }
		END { exit bad || !n }' "$1/console.log"
}
# The first real line that the kernel has reported, without what changes each time
kernel_line() {
	grep -avE 'Call Trace:' "$1" | head -n 1 | tr -d '\r' |
	    sed -E 's/^\[[^]]*\]( *\[[^]]*\])? *//; s/0x[0-9a-f]+/N/g; s/(CPU|PID|pid)(: *|#)[0-9]+/\1/g; s/[0-9]{3,}/N/g; s/ +/ /g'
}

# triage <results> <label> <command>: a bug for each test that is not right. Prints how many.
triage() {
	local res secs t flag d line name n=0
	[ -f "$1/summary.txt" ] || { bug "no-results-$2" "a run of $2 ended without results" "$1" "$3" >&2; echo 1; return; }
	while read -r res secs t flag; do
		d=$1/${t//\//-}
		if [ "$flag" = "!" ] && [ "$res" = pass ] && host_stall "$d"; then
			say "$t on $2: a processor of the guest stood still, this computer is overloaded" >&2
			continue
		elif [ "$flag" = "!" ] && [ "$res" = pass ] && injected_oom "$d"; then
			say "$t on $2: the kernel says that it got no memory, as the test wants" >&2
			continue
		elif [ "$flag" = "!" ]; then
			line=$(kernel_line "$d/kernel-bugs.txt")
			name="kernel-$2-${line:-$t}"
			line="$t on $2: $line"
		elif [ "$res" = pass ] || [ "$res" = notrun ]; then
			# What it has counted, the number of power cuts say
			grep -ahE '^\[[0-9]+\] [0-9]+ rounds' "$d"/{long,faults}.txt 2>/dev/null |
			    tail -n 1 >> "$1/tally.txt"
			# And which format its volumes had. One mount of version 4 is from before the
			# test, by the harness.
			[ ! -f "$d/console.log" ] || echo "$t: mounts of version 5:" \
			    "$(grep -acE 'version 5, [0-9]+ volumes' "$d/console.log"), of version 4:" \
			    "$(grep -ac 'mounted (ODS v4' "$d/console.log")" >> "$1/tally.txt"
			# Why a test did not run
			[ "$res" != notrun ] || echo "$t|$(grep -ahoE '\[not run\].*' "$d/check.log" |
			    head -n 1 | sed 's/^\[not run\] *//')" >> "$1/notrun.txt"
			rm -r -f "${d:?}"
			continue
		else
			name="$res-$2-$t" line="$t on $2: $res after $secs s"
			# Our own programs say what is wrong
			flag=$(cat "$d"/{long,faults}.txt 2>/dev/null | grep -am 1 'FAIL: ' |
			    sed -E 's/.*FAIL: //; s/\bz[0-9a-f]{12,}/zN/g; s/0x[0-9a-f]+|[0-9]+/N/g' | cut -c1-140)
			[ -z "$flag" ] || name="$2-$flag" line="$2: $flag"
		fi
		n=$((n + 1))
		bug "$name" "$line" "$d" "$3 $t" >&2
	done < "$1/summary.txt"
	# Each reason has to be one that somebody has looked at
	if [ -f "$1/notrun.txt" ] && line=$(cut -d'|' -f2- "$1/notrun.txt" |
	    grep -vEf <(sed -n 's/^[a-z]* *| *//p' "$HARNESS/scripts/machines/notrun-reasons.txt") | sort -u) &&
	    [ -n "$line" ]; then
		n=$((n + 1))
		bug "notrun-$2" "tests on $2 do not run for a new reason: $(head -n 1 <<< "$line")" \
		    "$1/notrun.txt" "$3" >&2
	fi
	echo "$n"
}

# null_blk writes past its cache, see the patch. This builds one that does not, and prints
# where it is
nullblk() { # kernel
	local b=$DATA/kernels/build-$1 src d=$CT/build/null_blk-$1
	src=$(sed -n 's/^include \([^ ]*\).*/\1/p' "$b/Makefile" | head -n 1)
	src=${src%/Makefile}
	if [ ! -f "$d/null_blk.ko" ] || [ "$b/vmlinux" -nt "$d/null_blk.ko" ] ||
	    [ "$HARNESS/tests/machines/null_blk-cache.patch" -nt "$d/null_blk.ko" ]; then
		rm -r -f "${d:?}"
		mkdir -p "$d"
		cp "$src"/drivers/block/null_blk/{Makefile,*.c,*.h} "$d/" &&
		patch -s -d "$d" -p1 < "$HARNESS/tests/machines/null_blk-cache.patch" >&2 &&
		make -s -C "$b" M="$d" CONFIG_BLK_DEV_NULL_BLK=m modules >&2 || return 1
	fi
	echo "$d/null_blk.ko"
}
# Others work on this computer too. RESERVE GB stay available for them when guests start.
# While a branch is tested before a merge, the XFS tests and the monkey wait.
RESERVE=${RESERVE:-24}
available() { awk '/^MemAvailable/ { print int($2 / 1048576) }' /proc/meminfo; }
growth() { # GB that guests will still take, of anybody. On average they get to half of what they may
	ps -eo rss,args | awk '$2 ~ /qemu-system/ && match($0, / -m [0-9]+/) {
		n = substr($0, RSTART + 4, RLENGTH - 4) * 1024 / 2 - $1
		if (n > 0) sum += n } END { print int(sum / 1048576) }'
}
MOST=1
room() { # sets MOST to how many guests there may be, waits until it is one at least
	local each=$(((${QEMU_MEM:-3072} / 2 + 1023) / 1024)) why last=
	while :; do
		# One after the other, or all would count the same memory
		exec 7> "$CT/state/start.lock"
		flock 7
		MOST=$((($(available) - $(growth) - RESERVE) / each))
		if [[ $MACHINE = xfs || $MACHINE = monkey ]] && ! flock -n "$CT/state/gate.lock" true; then
			why="a branch is tested"
		elif [ "$MOST" -ge 1 ]; then
			{ sleep 60 & } 2>/dev/null	# holds the lock while the guests start
			exec 7>&-
			return
		else
			why="$(available) GB of memory are available, guests take $(growth) more, $((RESERVE + each)) have to be left"
		fi
		exec 7>&-	# others may need less
		[ "${why//[0-9]/}" = "$last" ] || now "waiting: $why"
		last=${why//[0-9]/}
		sleep 60
	done
}
# run <label> <tree with the script> <module tree> <kernel> <tools tree> <options> -- <tests>
# Extra settings come from the environment. Sets RUN, BAD.
# AFTER is a function that gets what it wants from the results, before those of passed tests go.
run() {
	local label=$1 tree=$2 mod=$3 kernel=$4 tools=$5 ko cmd opts=() commit td
	shift 5
	room
	while [ "$1" != -- ]; do
		if [ "$1" = -j ] && [ "$2" -gt "$MOST" ]; then
			opts+=(-j "$MOST")
			say "$label: $MOST guests at a time, not $2, for want of memory"
			shift 2
			continue
		fi
		opts+=("$1")
		shift
	done
	shift
	RUN=$CT/runs/$MACHINE/$(date +%m%d-%H%M%S)-$label
	mkdir -p "${RUN%/*}"
	ko=$(module "$mod" "$kernel") || { BAD=1; sleep 60; return 1; }
	td=$(tooldir "$tools") || { BAD=1; sleep 60; return 1; }
	# Another job can change the tree while this runs
	commit=${ko#"$CT/build/$mod-"} commit=${commit:0:8}
	now "$label: $commit on $kernel"
	cmd="cd $T/$tree; ADVFS_FORMAT='${ADVFS_FORMAT:-}' ADVFS_TOOLS_DIR=$td XFSTESTS_DIR=$XFSTESTS_DIR GUEST_TOOLS_DIR=$GUEST_TOOLS_DIR QEMU_CPUS=${QEMU_CPUS:-2} QEMU_MEM=${QEMU_MEM:-3072} scripts/qemu-xfstests.sh -j 1 -t 7200 $(K "$kernel") $ko"
	# KCSAN and KASAN are not possible together, so the script would refuse it
	local any=0
	[[ $kernel != *kcsan* && $kernel != *-fast ]] || any=1
	echo "$RUN" > "$CT/state/$MACHINE.run"
	# qemu-xfstests.sh of another tree removes an image that has not changed for two days,
	# even if guests use it
	(while sleep 600; do
		pgrep -af "qemu-system.*$RUN/" | grep -oE "$DATA/qemu/programs-[0-9a-f]+\.img" |
		    sort -u | xargs -r touch -c
	done) > /dev/null 2>&1 &
	local keep=$!
	(cd "$T/$tree" && ADVFS_ANY_KERNEL=$any ADVFS_TOOLS_DIR=$td scripts/qemu-xfstests.sh -o "$RUN" \
	    "${opts[@]}" "$(K "$kernel")" "$ko" "$@") > "$RUN.log" 2>&1
	pkill -P "$keep" 2>/dev/null
	kill "$keep" 2>/dev/null
	mv "$RUN.log" "$RUN/run.log" 2>/dev/null
	if [ ! -f "$RUN/summary.txt" ]; then
		# Not again and again when something is wrong with this computer
		sleep 120
		if grep -q 'in use by another run' "$RUN/run.log" "$RUN.log" 2>/dev/null; then
			say "$label: the drive is in use, trying again"
			BAD=0
			return
		fi
	fi
	[ -z "${AFTER:-}" ] || "$AFTER"
	BAD=$(triage "$RUN" "$label" "$cmd")
	rm -f "$CT/state/$MACHINE.run"
	say "$label: $(awk '{ n[$1]++ } END { for (r in n) printf "%s %d, ", r, n[r] }' "$RUN/summary.txt" 2>/dev/null)$BAD to look at"
	echo "$(date '+%F %T') $label $commit $kernel: $(awk '{ n[$1]++ } END { for (r in n) printf "%s=%d ", r, n[r] }' "$RUN/summary.txt" 2>/dev/null)bad=$BAD" >> "$CT/state/$MACHINE.history"
	"$HARNESS/scripts/machines/status.sh" > /dev/null || true
	prune
}

# tru64_write <label> <tree> <module tree> <kernel> <tools tree>: writes to copies of made
# Tru64 volumes, with other work each time. Never with the real ones. In that folder are
# also fixfdmn and recover from tests/hp-tools of the same tree, which say if a volume is right.
# HP's source for them is in $CT/state, see "make get" there.
tru64_write() {
	local d g=$T/$2/tests/tru64-image hp=$T/$2/tests/hp-tools
	local hpsrc=("$hp"/{Makefile,messages.py,recover.c,kernel.c,kernel.h,tru64.c,tru64.h})
	d=$CT/images/tru64-$(cat "$g"/{mktru64,tru64fs,check}.py "${hpsrc[@]}" | sha1sum | cut -c1-10)
	(
		flock 8
		[ ! -d "$d" ] || exit 0
		rm -r -f "${d:?}.new"
		mkdir -p "$d.new/all"
		(cd "$g" && PYTHONDONTWRITEBYTECODE=1 python3 mktru64.py "$d.new/all") > "$d.new/log" 2>&1 || exit 1
		mv "$d.new"/all/v4-* "$d.new/" && rm -r -f "${d:?}.new/all"
		mkdir "$d.new/hp"
		cp "${hpsrc[@]}" "$CT/state/advfs_tru64_src_v1.tar.gz" "$d.new/hp/"
		make -C "$d.new/hp" fixfdmn recover >> "$d.new/log" 2>&1 || exit 1
		cp "$d.new/hp/"{fixfdmn,recover} "$g/check.py" "$d.new/" || exit 1
		rm -r -f "${d:?}.new/hp"
		mv "$d.new" "$d"
	) 8> "$CT/state/tru64-made.lock"
	[ -d "$d" ] || { say "no Tru64 volumes, see $d.new/log"; BAD=1; return 1; }
	local -a list
	mapfile -t list < <(cd "$T/$2" && { grep -l '/images/check.py' tests/vm/*.sh
	    ls tests/vm/tru64-{write,log-end}.sh 2>/dev/null; } | grep -v make-volumes | sort -u)
	ADVFS_TEST_IMAGES=$d run "$@" -j 4 -t 7200 -- "${list[@]}"
}

prune() { # the newest 60 runs stay
	find "${CT:?}/runs/${MACHINE:?}" -mindepth 1 -maxdepth 1 -type d | sort | head -n -60 |
	    xargs -r rm -r -f --
}

counter() { # name: prints it and adds one
	local n
	n=$(cat "$CT/state/$1" 2>/dev/null || echo 0)
	echo $((n + 1)) > "$CT/state/$1"
	echo "$n"
}
