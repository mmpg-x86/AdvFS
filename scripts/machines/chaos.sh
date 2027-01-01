#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# chaos.sh -- Test machine 3: work, power cuts, resets and checks, over and over.
#
#   chaos.sh cuts   guests with disks in memory whose write cache is lost, some hours each
#   chaos.sh soak   volumes on the NVMe drive that are used for weeks. The guest resets
#                   itself in the middle of work, and the next one checks everything.
#                   Version 4 is on partition 3, version 5 on partition 2.
MACHINE=chaos-$1
. "$(dirname "$0")/common.sh"
SERIAL=${SERIAL:-S666NE0T340010} HOURS=${HOURS:-3}
G=mainline-advfs-gcc-long
load() { # mode, format, seconds of work, ledger
	[ -z "${IMG:-}" ] || rm -r -f "${IMG:?}"
	IMG=$(mktemp -d "$CT/state/images.XXXXXX")
	cp "$HARNESS"/tests/machines/{load,stale}.py "$IMG/"
	echo "MODE=$1 FORMAT=$2 WORK=$3 SEED=$(counter "$MACHINE-seed")" > "$IMG/settings"
	[ -z "${4:-}" ] || [ ! -d "$4" ] || cp -r "$4" "$IMG/ledger"
	export ADVFS_TEST_IMAGES=$IMG
}

cuts() {
	local f=$1 kernel=$2 mod=main tools=main
	[ "$f" = v4 ] || { mod=v5 tools=v5tools; }
	load cuts "$f" 0
	cp "$(nullblk "$kernel")" "$IMG/" || { sleep 600; return; }
	export QEMU_CPUS=8 QEMU_MEM=10000
	run "$f-cuts" ct $mod "$kernel" $tools -j 1 -t ${CUT_SECS:-$((HOURS * 3600))} -- tests/vm/machine-load.sh
}

# If this script was stopped in the middle, the volume has newer files than the ledger that
# was kept. The run that was stopped has the right one.
resume() {
	local last f
	last=$(cat "$CT/state/$MACHINE.run" 2>/dev/null)/tests-vm-machine-load.sh/ledger
	f=$(sed -nE 's#.*-(v[45])-soak/.*#\1#p' <<< "$last")
	if [ -n "$f" ] && [ -f "$last/made" ]; then
		say "going on with the ledger of a run of $f that was stopped"
		rm -r -f "${CT:?}/state/ledger-$f"
		cp -r "$last" "$CT/state/ledger-$f"
	fi
	rm -f "$CT/state/$MACHINE.run"
}

soak() { # format, partition, size
	local f=$1 mod=main tools=main led=$CT/state/ledger-$1 p secs
	[ "$f" = v4 ] || { mod=v5 tools=v5tools; }
	p=$(drive "$SERIAL" "$2") || { sleep 300; return; }
	secs=${SOAK_SECS:-$((120 + RANDOM % 1500))}
	load soak "$f" $secs "$led"
	export QEMU_CPUS=4 QEMU_MEM=6144 ADVFS_KEEP_DISKS=1
	SOAK=1 run "$f-soak" ct $mod $G $tools -j 1 -t $((secs + 3600)) -s "$3" -d "$p" -- tests/vm/machine-load.sh
}

# As triage in common.sh, but a reset that was ordered is no problem
eval "plain_$(declare -f triage)"
triage() {
	local d=$1/tests-vm-machine-load.sh f=${2%%-*} led n
	[ "${SOAK:-0}" = 1 ] || { plain_triage "$@"; return; }
	led=$CT/state/ledger-$f
	if [ -f "$d/reset" ] && ! [ -f "$d/kernel-bugs.txt" ]; then
		sed -i 's/^crash /pass  /' "$1/summary.txt"
	fi
	if grep -q '^pass .*sh$' "$1/summary.txt" 2>/dev/null; then
		rm -r -f "${led:?}"; cp -r "$d/ledger" "$led"
		tail -n 5 "$d/long.txt" >> "$CT/state/$f-soak.log"
		plain_triage "$@"
		return
	fi
	n=$(plain_triage "$@")
	echo "$n"
	# Keep the volume as it is now, for whoever looks at it, and begin a new one. Only
	# if work had begun: a guest that did not start says nothing about the volume.
	grep -aq XFSTESTS_START "$d/console.log" 2>/dev/null || return 0
	mkdir -p "$CT/bugs/volumes"
	if [ "$(find "$CT/bugs/volumes" -name "$f-*.img" | wc -l)" -lt 3 ]; then
		say "keeping the volume of $f" >&2
		save "$f" "$CT/bugs/volumes/$f-$(date +%m%d-%H%M%S).img" >&2
	fi
	rm -r -f "${led:?}"
}
save() { # format, image: the scratch device is behind the test device
	local p size
	if [ "$1" = v4 ]; then p=$(drive "$SERIAL" 3) size=204800; else p=$(drive "$SERIAL" 2) size=40960; fi
	dd if="$p" of="$2" bs=1M skip=$size count=$size conv=sparse iflag=direct status=none
	# With the ledger, which says what should be in it
	cp -r "$IMG/ledger" "$2.ledger" 2>/dev/null
}

main() {
	local f
	[ "$1" != soak ] || resume
	while :; do
		reload
		update
		n=$(counter "$MACHINE-round")
		case $1 in
		cuts)
			# CUTS in ct.conf can be only one of them, for a long count with one build
			for f in ${CUTS:-v4 v5}; do cuts "$f" $G; done
			[ -n "${CUTS:-}" ] || [ $((n % 3)) != 2 ] || HOURS=1 cuts v4 mainline-advfs-gcc-kcsan ;;
		soak)
			for _ in 1 2 3 4; do soak v4 3 200G; done
			for _ in 1 2 3 4; do soak v5 2 40G; done ;;
		*) echo "usage: $0 cuts|soak" >&2; exit 2 ;;
		esac
		[ "${ONCE:-0}" = 0 ] || break
	done
}
main "$@"; exit
