#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# guard.sh -- Stops test machines while the memory of this computer is nearly full
#
# What the programs of others need cannot be known when guests start. Below 10 GB one machine
# is stopped every 30 seconds, the least important one first. They begin again, the last one
# first, one every 10 minutes while there are more than 40 GB.
MACHINE=guard
. "$(dirname "$0")/common.sh"
ORDER=(advfs-monkey advfs-databases advfs-fuzz-tools advfs-fuzz-volumes advfs-fuzz-faults advfs-chaos-cuts)
stopped=() since=0
[ ! -s "$CT/state/guard.stopped" ] || mapfile -t stopped < "$CT/state/guard.stopped"
while sleep 5; do
	a=$(available)
	if [ "$a" -lt 10 ]; then
		for u in "${ORDER[@]}"; do
			systemctl --user -q is-active "$u" || continue
			systemctl --user stop "$u"
			stopped+=("$u")
			now "stopped $u, only $a GB of memory were available"
			since=$SECONDS
			sleep 25
			break
		done
	elif [ "$a" -gt 40 ] && [ ${#stopped[@]} -gt 0 ] && [ $((SECONDS - since)) -gt 600 ]; then
		u=${stopped[-1]}
		unset "stopped[-1]"
		systemctl --user start "$u"
		now "started $u again, $a GB are available"
		since=$SECONDS
	fi
	printf '%s\n' "${stopped[@]}" | grep . > "$CT/state/guard.stopped"
done
