#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# gate.sh -- May these branches be merged? Tests what main would be after that.
#
#   gate.sh <branch or commit>...      for changes of version 4 and of the tools
#   LEAK=0 gate.sh <branch>            a lost mcell counts too. main still has that bug
#   SHORT=1 gate.sh <branch>           without tests of more than 400 s, for a first look
#
# It runs beside the machines, one gate at a time:
#   - all xfstests that applied in the last full round of main, under KASAN, lockdep and
#     kmemleak. What fails and did not on main runs three more times. Those that need larger
#     disks have a run of their own
#   - generic/558 and 757 with a kernel without KASAN, because they need too long with it
#   - our tests in tests/vm, and those for Tru64 volumes
#   - power cuts for CUT_SECS seconds in two VMs, and 15 minutes with failing memory and disk
# The result is in $CT/gates/<branch>-<commit>/RESULT.txt. Exit status 0: may be merged.
MACHINE=gate
. "$(dirname "$0")/common.sh"
REF=${1:?which branch?} REFS=("$@") CUT_SECS=${CUT_SECS:-3000} LEAK=${LEAK:-1} SHORT=${SHORT:-0}
G=mainline-advfs-gcc-debug L=mainline-advfs-gcc-long
triage() { echo 0; }	# not among the bugs of main

exec 6> "$CT/state/gate.lock"
flock 6
git -C "$HARNESS" fetch -q origin || exit 2
heads=()
for REF in "${REFS[@]}"; do
	heads+=("$(git -C "$HARNESS" rev-parse --verify -q "origin/$REF" || git -C "$HARNESS" rev-parse --verify "$REF")") || exit 2
done
[ -d "$T/gate" ] || git -C "$HARNESS" worktree add -q --detach "$T/gate" "${heads[0]}"
REF=${REFS[*]}
O=$CT/gates/$(tr '/ ' '-+' <<< "$REF")-$(date +%m%d-%H%M)
mkdir -p "$O"
BEGAN=$(date +%s)
(
	git -C "$T/gate" checkout -q --detach origin/main &&
	for head in "${heads[@]}"; do git -C "$T/gate" merge -q --no-edit "$head" || exit 1; done
) > "$O/merge.log" 2>&1 || {
	git -C "$T/gate" merge --abort
	echo "FAIL: $REF cannot be merged with main" | tee "$O/RESULT.txt"
	exit 1
}
# main can move while this runs
main=$(git -C "$T/gate" rev-parse origin/main) built=$(git -C "$T/gate" rev-parse HEAD)
base=$(for f in "$CT"/runs/xfs/*-v4-kasan/summary.txt; do echo "$f"; done | tail -n 1)
own=$(for f in "$CT"/runs/xfs/*-v4-own/summary.txt; do echo "$f"; done | tail -n 1)
if [ ! -f "$base" ] || [ ! -f "$own" ]; then echo "no round of main to compare with"; exit 2; fi
module gate $G > /dev/null && module gate $L > /dev/null && tooldir gate > /dev/null || {
	echo "FAIL: it does not build" | tee "$O/RESULT.txt"
	exit 1
}

# The results of a run. A test that has passed while a processor of its guest stood still gets
# no "!", see host_stall, and the same for injected_oom. It is in stalls.txt
results() {
	local res secs t flag
	while read -r res secs t flag; do
		if [ "$flag" = "!" ] && [ "$res" = pass ] &&
		    { host_stall "$RUN/${t//\//-}" || injected_oom "$RUN/${t//\//-}"; }; then
			echo "$t $RUN" >> "$O/stalls.txt"
			flag=
		fi
		echo "$res $secs $t${flag:+ $flag}"
	done < "$RUN/summary.txt"
}

xfs() {
	local d t i list part small large
	MACHINE=gate-xfs
	# That of machine 1, which waits meanwhile, but first ends what it is doing
	d=$(drive S666NE0T340002 3) || return
	flock "$DATA/qemu/${d#/dev/}.lock" true
	mapfile -t list < <(awk -v short="$SHORT" -v base="$base" '
	    BEGIN { while ((getline l < base) > 0) { split(l, f, " "); res[f[3]] = f[1]; secs[f[3]] = f[2] } }
	    /^[0-9]/ { for (i = 2; i <= NF; i++) if ($i == "auto") { t = "generic/" $1
		if (!(t in res) || (res[t] != "notrun" && (!short || secs[t] <= 400))) print secs[t] + 0, t; break } }' \
	    "$XFSTESTS_DIR/tests/generic/group.list" | sort -rn | cut -d' ' -f2 |
	    grep -vxF "$(printf '%s\n' "${SLOW[@]}")")
	# In four parts, each with the slowest first. The number of guests is fixed when a part begins,
	# and there is more memory when the other tests of the gate have ended
	: > "$O/xfs.txt"
	for i in 0 1 2 3; do
		mapfile -t part < <(printf '%s\n' "${list[@]}" | awk -v i="$i" 'NR % 4 == i')
		[ ${#part[@]} -gt 0 ] || continue
		run xfs gate gate $G gate -j 16 -t 10800 -d "$d" -- "${part[@]}"
		results >> "$O/xfs.txt"
		echo "$RUN" >> "$O/runs"
	done
	QEMU_CPUS=4 run xfs-slow gate gate $FAST gate -j 2 -t 7200 -d "$d" -- "${SLOW[@]}"
	results >> "$O/xfs.txt"
	echo "$RUN" >> "$O/runs"
	run xfs-16g gate gate $G gate -s 16G -j 6 -t 10800 -d "$d" -- "${BIG[@]}"
	results >> "$O/xfs.txt"
	echo "$RUN" >> "$O/runs"
	# Bad, and not known from main. A kernel report counts too
	awk 'NR == FNR { if ($1 !~ /pass|notrun/ || $4 == "!") known[$3] = 1; next }
	    ($1 !~ /pass|notrun/ || $4 == "!") && !($3 in known) { print $3 }' "$base" "$O/xfs.txt" > "$O/xfs-new"
	mapfile -t list < "$O/xfs-new"
	[ ${#list[@]} -gt 0 ] && [ ${#list[@]} -le 30 ] || return 0
	for i in 1 2 3; do
		small=() large=()
		for t in "${list[@]}"; do
			if [[ " ${BIG[*]} " = *" $t "* ]]; then large+=("$t"); else small+=("$t"); fi
		done
		[ ${#small[@]} = 0 ] || again1 "$i" -- "${small[@]}"
		[ ${#large[@]} = 0 ] || again1 "$i" -s 16G -- "${large[@]}"
	done
}

again1() { # round, options, --, tests
	local i=$1
	shift
	run xfs-again gate gate $G gate -j 6 -t 10800 -d "$d" "$@"
	results | sed "s/^/$i /" >> "$O/xfs-again.txt"
	echo "$RUN" >> "$O/runs"
}

own() {
	local list
	MACHINE=gate-own
	mapfile -t list < <(cd "$T/gate" && printf '%s\n' tests/vm/*.sh | grep -vE "$NOT_OWN" |
	    awk -v short="$SHORT" -v base="$own" '
	    BEGIN { while ((getline l < base) > 0) { split(l, f, " "); secs[f[3]] = f[2] } }
	    !short || secs[$1] < 900')
	run own gate gate $G gate -j 4 -t 7200 -- "${list[@]}"
	results > "$O/own.txt"
	echo "$RUN" >> "$O/runs"
	tru64_write tru64 gate gate $G gate
	results > "$O/tru64.txt"
	echo "$RUN" >> "$O/runs"
}

settings() { # program, line
	IMG=$(mktemp -d "$CT/state/images.XXXXXX")
	cp "$HARNESS/tests/machines/$1" "$HARNESS/tests/machines/stale.py" "$IMG/"
	echo "$2" > "$IMG/settings"
	export ADVFS_TEST_IMAGES=$IMG
}

faults() {
	local p
	MACHINE=gate-faults
	p=$(drive S666NE0T340007 1) || return
	settings faults.py "FORMAT=v4 WORK=900 SEED=$((RANDOM * 10))"
	export QEMU_CPUS=4 QEMU_MEM=4096
	run faults ct gate $L gate -j 1 -t 2700 -s 4G -d "$p" -- tests/vm/machine-faults.sh
	results > "$O/faults.txt"
	grep -ah 'FAIL' -A 12 "$RUN"/*/faults.txt > "$O/faults-why.txt"
	echo "$RUN" >> "$O/runs"
	rm -r "${IMG:?}"
}

cuts() { # number
	local end left why
	MACHINE=gate-cuts$1
	export QEMU_CPUS=4 QEMU_MEM=7000
	end=$(($(date +%s) + CUT_SECS))
	# A run ends at the first problem. Go on with another one if main has that too
	while left=$((end - $(date +%s))) && [ "$left" -ge 300 ]; do
		settings load.py "MODE=cuts FORMAT=v4 WORK=0 SEED=$((RANDOM * 10 + $1))"
		cp "$(nullblk $L)" "$IMG/"
		run cuts ct gate $L gate -j 1 -t $((left + 600)) -- tests/vm/machine-load.sh
		rm -r "${IMG:?}"
		echo "$RUN" >> "$O/runs"
		cat "$RUN"/*/long.txt >> "$O/cuts$1.txt" 2> /dev/null
		why=$(grep -a 'FAIL' -A 40 "$RUN"/*/long.txt 2>/dev/null)
		if grep -q '^pass .*sh$' <<< "$(results)"; then
			echo "pass" >> "$O/cuts-ends"
		elif [ "$LEAK" = 1 ] && grep -q 'mcells without owner' <<< "$why" &&
		    ! grep -E '^\[' <<< "$why" | grep -vE 'FAIL: after|\[LEAK\] .*mcells without owner|^\[[0-9]+\] [0-9]+ rounds' | grep -q .; then
			echo "known" >> "$O/cuts-ends"
		else
			{ echo "fail"; } >> "$O/cuts-ends"
			{ cat "$RUN/summary.txt"; echo "$why"; } >> "$O/cuts-why.txt"
			return
		fi
	done
}

rm -f "$O/runs"
xfs & cuts 1 & cuts 2 & own & faults &
wait

bad=0
no() { echo "FAIL: $*"; bad=1; }
{
	echo "$REF (${heads[*]}) merged with main $main: $((($(date +%s) - BEGAN) / 60)) minutes"
	echo "built: $built, the tools and their libraries in a new folder"
	echo "compared with $base"
	for f in xfs own tru64 faults; do
		[ -s "$O/$f.txt" ] || { no "$f has no result"; continue; }
		echo "$f: $(awk '{ n[$1]++ } END { for (r in n) printf "%s %d, ", r, n[r] }' "$O/$f.txt" | sed 's/, $//')"
		[ $f != xfs ] || continue
		grep -vE '^(pass|notrun) .*[^!]$' "$O/$f.txt" && no "$f"
	done
	[ ! -f "$O/stalls.txt" ] || echo "passed, with a processor that stood still (overloaded computer) or memory that the test refused: $(cut -d' ' -f1 "$O/stalls.txt" | xargs)"
	n=$(wc -l < "$O/xfs-new")
	echo "xfstests without a pass, on main too: $(awk 'NR == FNR { new[$1]; next }
	    ($1 !~ /pass|notrun/ || $4 == "!") && !($3 in new) { print $3 " (" $1 ")" }' "$O/xfs-new" "$O/xfs.txt" | xargs)"
	echo "xfstests not run, because they did not apply on main: $(grep -c '^notrun' "$base") minus ${#BIG[@]}"
	echo "own tests not run: $(cd "$T/gate" && printf '%s\n' tests/vm/*.sh | grep -E "$NOT_OWN" | xargs -n1 basename | xargs)"
	if [ "$n" -gt 30 ]; then no "$n xfstests that are fine on main"; fi
	while read -r t; do
		[ "$n" -le 30 ] || break
		k=$(awk -v t="$t" '$4 == t && ($2 !~ /pass|notrun/ || $5 == "!")' "$O/xfs-again.txt" | wc -l)
		if [ "$k" -gt 0 ] || grep -qE " $t !" "$O/xfs.txt"; then no "$t is bad, and $k of 3 more times"
		else echo "LOOK: $t was bad once, then fine 3 times"; fi
	done < "$O/xfs-new"
	echo "power cuts: $(cat "$O"/cuts[12].txt | grep -c 'files are right') rounds fine, runs that ended with: $(sort "$O/cuts-ends" | uniq -c | xargs)"
	grep -q fail "$O/cuts-ends" && no "power cuts, see cuts-why.txt"
	! grep -q known "$O/cuts-ends" || echo "LOOK: lost mcells, as on main without the fix"
	[ "$(cat "$O"/cuts[12].txt | grep -c 'files are right')" -ge 20 ] || no "too few rounds of power cuts"
	[ $bad = 0 ] && echo "RESULT: may be merged" || echo "RESULT: do not merge"
} > "$O/RESULT.txt"
cat "$O/RESULT.txt"
grep -q 'RESULT: may be merged' "$O/RESULT.txt"
