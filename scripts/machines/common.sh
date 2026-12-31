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
V5_REF=origin/m/v5-features
# shellcheck disable=SC1091
[ ! -f "$CT/ct.conf" ] || . "$CT/ct.conf"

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
		for t in advfsdb advfsimg-populate; do
			make -s -C "$T/main/tools/$t" > /dev/null || say "$t does not build"
		done
		for t in main v5tools; do
			make -s -C "$T/$t/tools/mkfs" && make -s -C "$T/$t/tools/fsck" &&
			    make -s -C "$T/$t/tools/advfs-replay" || say "tools of $t do not build"
		done > /dev/null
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

# The first real line that the kernel has reported, without what changes each time
kernel_line() {
	grep -avE 'Call Trace:' "$1" | head -n 1 | tr -d '\r' |
	    sed -E 's/^\[[^]]*\]( *\[[^]]*\])? *//; s/0x[0-9a-f]+/N/g; s/(CPU|PID|pid): *[0-9]+/\1/g; s/[0-9]{3,}/N/g; s/ +/ /g'
}

# triage <results> <label> <command>: a bug for each test that is not right. Prints how many.
triage() {
	local res secs t flag d line name n=0
	[ -f "$1/summary.txt" ] || { bug "no-results-$2" "a run of $2 ended without results" "$1" "$3" >&2; echo 1; return; }
	while read -r res secs t flag; do
		d=$1/${t//\//-}
		if [ "$flag" = "!" ]; then
			line=$(kernel_line "$d/kernel-bugs.txt")
			name="kernel-$2-${line:-$t}"
			line="$t on $2: $line"
		elif [ "$res" = pass ] || [ "$res" = notrun ]; then
			rm -r -f "${d:?}"
			continue
		else
			name="$res-$2-$t" line="$t on $2: $res after $secs s"
			# Our own programs say what is wrong
			flag=$(cat "$d"/{long,faults}.txt 2>/dev/null | grep -am 1 'FAIL: ' |
			    sed -E 's/.*FAIL: //; s/0x[0-9a-f]+|[0-9]+/N/g' | cut -c1-140)
			[ -z "$flag" ] || name="$2-$flag" line="$2: $flag"
		fi
		n=$((n + 1))
		bug "$name" "$line" "$d" "$3 $t" >&2
	done < "$1/summary.txt"
	echo "$n"
}

# run <label> <tree with the script> <module tree> <kernel> <tools tree> <options> -- <tests>
# Extra settings come from the environment. Sets RUN, BAD.
run() {
	local label=$1 tree=$2 mod=$3 kernel=$4 tools=$5 ko cmd opts=() commit
	shift 5
	while [ "$1" != -- ]; do opts+=("$1"); shift; done
	shift
	RUN=$CT/runs/$MACHINE/$(date +%m%d-%H%M%S)-$label
	mkdir -p "${RUN%/*}"
	ko=$(module "$mod" "$kernel") || { BAD=1; sleep 60; return 1; }
	# Another job can change the tree while this runs
	commit=${ko#"$CT/build/$mod-"} commit=${commit:0:8}
	now "$label: $commit on $kernel"
	cmd="cd $T/$tree; ADVFS_FORMAT='${ADVFS_FORMAT:-}' ADVFS_TOOLS_DIR=$T/$tools/tools XFSTESTS_DIR=$XFSTESTS_DIR GUEST_TOOLS_DIR=$GUEST_TOOLS_DIR QEMU_CPUS=${QEMU_CPUS:-2} QEMU_MEM=${QEMU_MEM:-3072} scripts/qemu-xfstests.sh -j 1 -t 7200 $(K "$kernel") $ko"
	# KCSAN and KASAN are not possible together, so the script would refuse it
	local any=0
	[[ $kernel != *kcsan* ]] || any=1
	echo "$RUN" > "$CT/state/$MACHINE.run"
	(cd "$T/$tree" && ADVFS_ANY_KERNEL=$any ADVFS_TOOLS_DIR=$T/$tools/tools scripts/qemu-xfstests.sh -o "$RUN" \
	    "${opts[@]}" "$(K "$kernel")" "$ko" "$@") > "$RUN.log" 2>&1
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
	BAD=$(triage "$RUN" "$label" "$cmd")
	rm -f "$CT/state/$MACHINE.run"
	say "$label: $(awk '{ n[$1]++ } END { for (r in n) printf "%s %d, ", r, n[r] }' "$RUN/summary.txt" 2>/dev/null)$BAD to look at"
	echo "$(date '+%F %T') $label $commit $kernel: $(awk '{ n[$1]++ } END { for (r in n) printf "%s=%d ", r, n[r] }' "$RUN/summary.txt" 2>/dev/null)bad=$BAD" >> "$CT/state/$MACHINE.history"
	"$HARNESS/scripts/machines/status.sh" > /dev/null || true
	prune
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
