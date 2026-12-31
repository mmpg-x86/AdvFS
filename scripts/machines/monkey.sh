#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# monkey.sh -- Test job 4: volumes are damaged at random and the tools have to save what
# they can (tests/machines/monkey.py). It has half of the time of the drive that is for
# development:
#
#   hours 0-1, 4-5, 8-9, 12-13, 16-17, 20-21   the monkey, in rounds of 18 minutes
#   the other hours                            development
#
# A round only begins if it can end within these hours, nobody holds the lock of a partition
# of the drive, no partition is mounted, and nothing was read or written for 20 seconds. So
# development that takes longer is never cut off. While a round runs it has the locks that
# qemu-xfstests.sh takes. To keep the drive for longer, for example for a benchmark:
#
#   touch /data-srv/advfs-dev/drive-0004.reserved    until it is removed, 24 hours at most
#
# ALWAYS=1 does not look at the clock. ONCE=1 ends after one round with each format.
MACHINE=monkey
. "$(dirname "$0")/common.sh"
SERIAL=${SERIAL:-S666NE0T340004} MIN=${MIN:-18}
RESERVED=$DATA/drive-0004.reserved
SAN='-O1 -g -std=c99 -fno-omit-frame-pointer -fno-strict-aliasing -fsanitize=address,undefined -static-libasan -static-libubsan'

san() { # tree: its tools with the sanitizers
	local c d t
	c=$(git -C "$T/$1" rev-parse --short=10 HEAD)
	d=$CT/build/san-$1-$c
	if [ ! -f "$d/done" ]; then
		rm -r -f "${d:?}"
		mkdir -p "$d"
		git -C "$T/$1" archive HEAD include lib tools | tar -x -C "$d"
		for t in fsck advfsdb advfs-replay advfs-migrate; do
			make -s -C "$d/tools/$t" CC=gcc CFLAGS="$SAN" >> "$d/log" 2>&1 || return 1
		done
		touch "$d/done"
	fi
	echo "$d"
}

ours() { # is this the time of the monkey, for so many seconds more?
	local h end
	[ "${ALWAYS:-0}" = 0 ] || return 0
	h=$((10#$(date +%H)))
	[ $((h / 2 % 2)) = 0 ] || return 1
	end=$(date -d "$(date +%F) $((h / 2 * 2)):00 2 hours" +%s)
	[ $((end - $(date +%s))) -ge "$1" ]
}

quiet() { # does nobody use the drive?
	local disk=$1 a b p
	[ -z "$(find "$RESERVED" -mmin -1440 2>/dev/null)" ] || { WHY="the drive is reserved"; return 1; }
	[ -z "$(lsblk -nro MOUNTPOINTS "/dev/$disk" | tr -d '[:space:]')" ] || { WHY="it is mounted"; return 1; }
	for p in "/sys/block/$disk"/"$disk"p*/holders; do
		[ -z "$(ls "$p")" ] || { WHY="a partition is in use"; return 1; }
	done
	a=$(awk '{ print $1, $5 }' "/sys/block/$disk/stat")
	sleep 20
	b=$(awk '{ print $1, $5 }' "/sys/block/$disk/stat")
	[ "$a" = "$b" ] || { WHY="somebody reads or writes"; return 1; }
}

# As triage in common.sh, but each kind of problem in each case is a bug of its own
eval "plain_$(declare -f triage)"
triage() {
	local c s n=0 v
	for v in "$1"/tests-vm-machine-monkey*; do
		[ -d "$v" ] || continue
		for c in "$v"/case-*/; do
			[ -f "$c/signatures" ] || continue
			while read -r s; do
				bug "$2-$s" "$2: $s" "$c" "cd ${c%/}; zstd -d volume-*.img.zst   # the damaged volume, see log.txt for the commands
# The same round again: $3 ${v##*/}, with $(cat "$IMG/settings")" >&2
				n=$((n + 1))
			done < "$c/signatures"
		done
		# With cases, the failure of the test says nothing more. The kernel is in them too
		! compgen -G "$v/case-*" > /dev/null ||
		    sed -i -E "s#^fail  (.*${v##*-monkey}( !)?)\$#pass  \1#; s/ !\$//" "$1/summary.txt"
		cp "$v/monkey.txt" "$1/${v##*machine-}.txt"
		cat "$v/counts.json" >> "$CT/state/monkey-counts-$2" 2>/dev/null && echo >> "$CT/state/monkey-counts-$2"
	done
	echo $((n + $(plain_triage "$@")))
}

monkey() { # format
	local mod=main tools=main s p
	[ "$1" = v4 ] || { mod=v5 tools=v5tools; }
	s=$(san $tools) || { bug "san-$tools" "the tools of $tools do not build with sanitizers" "$CT/build" "make"; sleep 600; return; }
	p=$(drive "$SERIAL" 2) || { sleep 300; return; }
	[ -z "${IMG:-}" ] || rm -r -f "${IMG:?}"
	IMG=$(mktemp -d "$CT/state/images.XXXXXX")
	mkdir "$IMG/san"
	cp "$s"/tools/fsck/fsck_advfs "$s"/tools/advfs{db/advfsdb,-replay/advfs-replay,-migrate/advfs-migrate} "$IMG/san/"
	cp "$HARNESS/tests/machines/monkey.py" "$IMG/"
	cp -r --sparse=always "$CT/images/tru64-made" "$IMG/tru64"
	echo "FORMAT=$1 SEED=$(counter monkey-seed)" > "$IMG/settings"
	export ADVFS_TEST_IMAGES=$IMG QEMU_CPUS=3 QEMU_MEM=4096
	run "$1-monkey" ct $mod mainline-advfs-gcc-long $tools -j 4 -t $((MIN * 60)) -s 4G -d "$p" -- \
	    tests/vm/machine-monkey{,-2,-3,-4}.sh
}

main() {
	local disk f=v4 done=0 fd1 fd3 last=
	while :; do
		reload
		WHY="time of development"
		disk=$(lsblk -dnro NAME,SERIAL | awk -v s="$SERIAL" '$2 == s { print $1 }')
		if ours $((MIN * 60 + 180)) && quiet "$disk"; then
			exec {fd1}> "$DATA/qemu/${disk}p1.lock" {fd3}> "$DATA/qemu/${disk}p3.lock"
			if flock -n "$fd1" && flock -n "$fd3"; then
				update
				monkey $f
				[ $f = v4 ] && f=v5 || f=v4
				done=$((done + 1)) WHY="" last=""
			else
				WHY="development tests are running"
			fi
			exec {fd1}>&- {fd3}>&-
			[ "${ONCE:-0}" = 0 ] || [ $done -lt 2 ] || break
			[ -n "$WHY" ] || continue
		fi
		[ "$WHY" = "$last" ] || now "waiting: $WHY"
		last=$WHY
		sleep 60
	done
}
main "$@"; exit
