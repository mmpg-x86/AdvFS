#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# status.sh -- What the test machines do and have found: $CT/STATUS.md, bugs/INDEX.md
set -u
CT=${CT:-/data-srv/advfs-dev/ct}
exec 6> "$CT/state/status.lock"
flock 6
{
	echo "# Bugs found by the test machines"
	echo
	echo "The state is a line in the README.md of each folder. Change it there."
	echo
	echo "| Seen | Last | State | What | Folder |"
	echo "|---:|---|---|---|---|"
	for d in "$CT"/bugs/*/; do
		[ -f "$d/README.md" ] || continue
		echo "| $(wc -l < "$d/hits.txt") | $(tail -n 1 "$d/hits.txt" | cut -c6-16) | $(sed -n 's/^- State: //p' "$d/README.md") | $(sed -n '1s/^# //p' "$d/README.md" | tr '|' '/' | cut -c1-160) | $(basename "$d") |"
	done | sort -t'|' -k4,4 -k3,3r
} > "$CT/bugs/INDEX.md.new"
mv "$CT/bugs/INDEX.md.new" "$CT/bugs/INDEX.md"
{
	echo "# Test machines, $(date '+%F %T')"
	echo
	for f in "$CT"/state/*.now; do
		m=$(basename "$f" .now)
		echo "- **$m** ($(systemctl --user is-active "advfs-$m" 2>/dev/null)): $(cat "$f")"
	done
	for f in "$CT"/state/*.history; do
		[ -f "$f" ] || continue
		echo; echo "## $(basename "$f" .history), newest last"; echo
		tail -n 12 "$f" | sed 's/^/    /'
	done
	echo; tail -n +3 "$CT/bugs/INDEX.md"
} > "$CT/STATUS.md.new"
mv "$CT/STATUS.md.new" "$CT/STATUS.md"
cat "$CT/STATUS.md"
