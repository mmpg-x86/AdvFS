#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# fuzz.sh -- Test machine 2: damage and errors on purpose, over and over.
#
#   fuzz.sh volumes  damaged volumes are mounted: the old formats with main, version 5 with
#                    its branch. Checksums are made right again, so the damage gets inside.
#   fuzz.sh faults   allocations and requests to the drive fail during work, on the NVMe
#   fuzz.sh tools    the checker and the library of the tools with damaged input, built
#                    with the address and undefined behaviour sanitizers
MACHINE=fuzz-$1
. "$(dirname "$0")/common.sh"
SERIAL=${SERIAL:-S666NE0T340007} MIN=${MIN:-60}
G=mainline-advfs-gcc-debug L=mainline-advfs-gcc-long

# As triage in common.sh, but the kernel says with a stack trace that it got no memory, which
# is what this test does to it
eval "plain_$(declare -f triage)"
triage() {
	local d
	for d in "$1"/*/; do
		[ -f "$d/kernel-bugs.txt" ] || continue
		awk '/(vmalloc error|allocation failure)/ { ok = NR }
		    /Call Trace:/ && ok && NR - ok < 12 { next }
		    /BUG:|WARNING:|KASAN:|UBSAN:|Oops:|Call Trace:|circular lock|inconsistent lock|recursive lock|suspicious RCU|general protection|unable to handle|blocked for more|soft lockup|unreferenced object|Kernel panic/ { n++ }
		    END { exit !n }' "$d/console.log" ||
		    sed -i "\\#$(cat "$d/test")#s/ !\$//" "$1/summary.txt"
	done
	plain_triage "$@"
}

note() { echo "$(date '+%F %T') $*" >> "$CT/state/$MACHINE.history"; }

mounts() { # label, module tree, tools tree, sizes
	local ko td seed dir f why last cmd
	ko=$(module "$2" $G) || { sleep 60; return; }
	td=$(tooldir "$3") || { sleep 60; return; }
	seed=$(($(counter fuzz-seed) * 1000))
	now "$1: $(git -C "$T/$2" rev-parse --short HEAD), seed $seed"
	dir=$CT/runs/$MACHINE/$(date +%m%d-%H%M%S)-$1
	mkdir -p "$dir"
	cmd="cd $T/fuzz; ADVFS_TOOLS_DIR=$td XFSTESTS_DIR=$XFSTESTS_DIR GUEST_TOOLS_DIR=$GUEST_TOOLS_DIR scripts/fuzz-mounts.sh -m $MIN -s $seed -b '$4' $(K $G) $ko <folder>"
	(cd "$T/fuzz" && ADVFS_TOOLS_DIR=$td scripts/fuzz-mounts.sh -m "$MIN" -s "$seed" \
	    -b "$4" "$(K $G)" "$ko" "$dir") > "$dir/run.log" 2>&1
	last=$(tail -n 1 "$dir/run.log")
	for f in "$dir"/fuzz-mounts-*/found/*.txt; do
		[ -f "$f" ] || continue
		# After what was changed comes the reason
		why=$(grep -aE 'BUG:|WARNING:|KASAN|UBSAN|Oops|circular|fsck|mount|hang|died|protection' "$f" |
		    grep -av '^base ' | head -n 1 |
		    sed -E 's/^\[[^]]*\] *//; s/CPU#[0-9]+/CPU/; s/0x[0-9a-f]+|[0-9]{3,}/N/g' | cut -c1-200)
		f=${f%.txt}
		mkdir -p "$f.bug" && mv "$f".{txt,patch,img} "$f.bug/" 2>/dev/null
		bug "$1-$(sed 's/.*-\(report\|crash\|hang\|differs\).*/\1/' <<< "$f")-${why:-unknown}" \
		    "a damaged volume ($1): ${why:-see the text}" "$f.bug" "$cmd"
	done
	if ! grep -q '^PASS' <<< "$last" && ! compgen -G "$dir/fuzz-mounts-*/found/*.bug" > /dev/null; then
		bug "$1-other-$(tail -n 2 "$dir/run.log" | head -n 1 | sed -E 's/[0-9]+/N/g' | cut -c1-80)" \
		    "$1: $last" "$dir/run.log" "$cmd"
	fi
	# The volumes before the damage are large, and can be made again with the seed
	find "$dir" -name '*.img' -not -path '*/found/*' -delete
	say "$1: $last"
	note "$1 $(git -C "$T/$2" rev-parse --short HEAD) seed $seed: $last"
	"$HARNESS/scripts/machines/status.sh" > /dev/null || true
	prune
}

faults() { # format
	local mod=main tools=main p
	[ "$1" = v4 ] || { mod=v5 tools=v5tools; }
	p=$(drive "$SERIAL" 3) || { sleep 300; return; }
	IMG=$(mktemp -d "$CT/state/images.XXXXXX")
	cp "$HARNESS"/tests/machines/{faults,stale}.py "$IMG/"
	echo "FORMAT=$1 WORK=$((MIN * 60)) SEED=$(counter faults-seed)" > "$IMG/settings"
	export ADVFS_TEST_IMAGES=$IMG QEMU_CPUS=4 QEMU_MEM=4096
	run "$1-faults" ct $mod $L $tools -j 1 -t $((MIN * 60 + 1800)) -s 4G -d "$p" -- \
	    tests/vm/machine-faults.sh
	rm -r "${IMG:?}"
}

tools() {
	local w seed i rc f line
	seed=$(($(counter fuzz-tools-seed) * 100000 + 1))
	now "tools: building"
	# A copy, because the trees change. main has the checker, the other one the library
	w=$(mktemp -d "$CT/build/fuzz-tools.XXXXXX")
	mkdir -p "$w/main" "$w/lib" "$CT/state/corpus"
	git -C "$T/main" archive HEAD | tar -x -C "$w/main"
	git -C "$T/fuzz" archive HEAD | tar -x -C "$w/lib"
	for i in mkfs fsck advfsimg-populate; do make -s -C "$w/main/tools/$i" > /dev/null; done
	now "tools: the checker on main, seed $seed"
	(cd "$w/main/tests/fuzz" && timeout 7200 make check SEED="$seed" RUNS=20000 JOBS=4) \
	    > "$w/checker.log" 2>&1
	rc=$?
	# Some losses are expected, see limit() in fuzz_fsck.c
	line=$(grep -aE 'ERROR:|runtime error|^seed' "$w/checker.log" |
	    grep -av 'undamaged files$' | head -n 1)
	[ $rc = 0 ] || [ $rc = 124 ] ||
	    bug "tools-checker-$(sed -E 's/0x[0-9a-f]+|[0-9]+/N/g' <<< "$line" | cut -c1-70)" \
		"the checker fails with damaged volumes: $line" "$w/checker.log" \
		"cd tests/fuzz; make check SEED=$seed RUNS=20000   # on $(git -C "$T/main" rev-parse --short HEAD)"
	note "checker seed $seed: exit $rc, $(tail -n 1 "$w/checker.log" | cut -c1-120)"
	if make -s -C "$w/lib/tests/fuzz" CLANG=clang > "$w/lib.log" 2>&1; then
		for f in hdr cell folder tree map index log newvol space; do
			now "tools: library, $f"
			mkdir -p "$CT/state/corpus/$f" "$w/found-$f"
			(cd "$w/found-$f" && "$w/lib/tests/fuzz/build/fuzz_$f" \
			    -max_total_time=$((MIN * 10)) -timeout=20 -rss_limit_mb=3000 \
			    -print_final_stats=1 "$CT/state/corpus/$f" \
			    "$w/lib/tests/fuzz/corpus/$f") > "$w/lib-$f.log" 2>&1
			rc=$?
			if [ $rc != 0 ]; then
				cp "$w/lib-$f.log" "$w/found-$f/"
				line=$(grep -aE 'ERROR:|SUMMARY:' "$w/lib-$f.log" | tail -n 1 |
				    sed -E 's/0x[0-9a-f]+|[0-9]{3,}/N/g')
				bug "tools-library-$f-$(cut -c1-70 <<< "$line")" \
				    "the library fails with input for $f: $line" "$w/found-$f" \
				    "cd $T/fuzz; make -C tests/fuzz; tests/fuzz/build/fuzz_$f <the crash file in this folder>"
			fi
			note "library $f: exit $rc, $(grep -a 'number_of_executed' "$w/lib-$f.log")"
		done
	else
		bug tools-library-build "the fuzzers of the library do not build" "$w/lib.log" "make -C tests/fuzz"
	fi
	rm -r -f "${w:?}"
}

main() {
	while :; do
		reload
		update
		case $1 in
		volumes)
			mounts old-main main main old
			# Real and made volumes of Tru64, with another seed each time. Local only.
			ADVFS_TEST_IMAGES=$DATA/images/tru64 run tru64-damage main main $G main \
			    -j 1 -t 3600 -- tests/vm/tru64-damage.sh
			tru64_write tru64-write main main $G main
			mounts v5 v5 v5tools "4 16 64" ;;
		faults) faults v4; faults v5 ;;
		tools) tools ;;
		*) echo "usage: $0 volumes|faults|tools" >&2; exit 2 ;;
		esac
		[ "${ONCE:-0}" = 0 ] || break
	done
}
main "$@"; exit
