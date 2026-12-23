#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# sashiko-review.sh -- review AdvFS commits with sashiko, one profile per kernel.
#
# Profiles (chosen from the files a commit touches):
#   linux  sashiko --project linux                         advfs-linux/, lib/kernel/
#   bsd    sashiko --project qemu --prompts .sashiko/netbsd advfs-bsd/module/, tools/, tests/, build files
#   both   include/advfs/, lib/advfs/ (compiled into both kernels)
#   none   docs/, blog/, planning/, agents/, *.md, advfs-bsd/legacy-msfs/
#
# Usage:
#   scripts/sashiko-review.sh [<commit>|<a..b>]        review each non-merge commit (default HEAD)
#   scripts/sashiko-review.sh --classify [<commit>]    print the profiles a commit needs
#   scripts/sashiko-review.sh --check <rev-list args>  verify every commit has a clean review
#   scripts/sashiko-review.sh --waive <commit> <linux|bsd> "<reason>"   accept a false positive
#
# Environment:
#   SASHIKO_BIN       sashiko binary (default: sashiko)
#   SASHIKO_SETTINGS  settings file (default: .sashiko/settings.toml)
#   SASHIKO_NO_AI=1   dry run: check patch extraction and arguments, send nothing to a model
#   SASHIKO_FORCE=1   review again even if a report exists
#   SASHIKO_BLOCK     severities that block a push (default: Critical,High)
#   SASHIKO_OUT       report directory (default: _localreviews/sashiko, gitignored)
#
# Reports are stored as <patch-id>.<profile>.json, keyed by `git patch-id --stable`,
# so a rebase that does not change a commit's diff keeps its review.
set -euo pipefail

ROOT=$(git rev-parse --show-toplevel)
cd "$ROOT"
SASHIKO=${SASHIKO_BIN:-sashiko}
SETTINGS=${SASHIKO_SETTINGS:-$ROOT/.sashiko/settings.toml}
OUT=${SASHIKO_OUT:-$ROOT/_localreviews/sashiko}
BLOCK=${SASHIKO_BLOCK:-Critical,High}
mkdir -p "$OUT/logs"

die() { echo "sashiko-review: $*" >&2; exit 2; }

# commit -> "linux", "bsd", "linux bsd" or ""
profiles_for() {
	local linux=0 bsd=0 f p=""
	while IFS= read -r f; do
		case "$f" in
		docs/*|blog/*|planning/*|agents/*|_localreviews/*|advfs-bsd/legacy-msfs/*|*.md|LICENSE|.gitignore) ;;
		advfs-linux/*|lib/kernel/*) linux=1 ;;
		include/advfs/*|lib/advfs/*) linux=1; bsd=1 ;;
		*) bsd=1 ;;
		esac
	done < <(git diff-tree --no-commit-id --name-only -r --root "$1")
	if [ "$linux" = 1 ]; then p="linux"; fi
	if [ "$bsd" = 1 ]; then p="${p:+$p }bsd"; fi
	echo "$p"
}

patch_id() { git show "$1" | git patch-id --stable | cut -c1-16; }

# report -> number of blocking findings (-1 if the report cannot be read)
blocking() {
	python3 -I - "$1" "$BLOCK" <<'EOF'
import json, sys
path, block = sys.argv[1], {s.strip().lower() for s in sys.argv[2].split(",")}
text = open(path, encoding="utf-8").read()
docs = []
try:
    docs = [json.loads(text)]
except ValueError:
    for line in text.splitlines():
        try:
            docs.append(json.loads(line))
        except ValueError:
            pass
if not docs:
    print(-1); sys.exit()
def findings(o):
    if isinstance(o, dict):
        if isinstance(o.get("findings"), list):
            yield from o["findings"]
        else:
            for v in o.values():
                yield from findings(v)
    elif isinstance(o, list):
        for v in o:
            yield from findings(v)
print(sum(1 for d in docs for f in findings(d) if isinstance(f, dict)
          and str(f.get("severity", "")).lower() in block
          and not f.get("preexisting", False)))
EOF
}

run_profile() {
	local c=$1 prof=$2 id rep log tmp rc
	id=$(patch_id "$c")
	rep="$OUT/$id.$prof.json"
	log="$OUT/logs/$(git rev-parse --short=12 "$c").$prof.log"
	if [ -s "$rep" ] && [ "${SASHIKO_FORCE:-0}" != 1 ] && [ "${SASHIKO_NO_AI:-0}" != 1 ]; then
		echo "  $prof: already reviewed (${rep#$ROOT/})"
		return 0
	fi
	local args=(review --settings "$SETTINGS" --format json)
	case "$prof" in
	linux) args+=(--project linux --custom-prompt "$(cat "$ROOT/.sashiko/linux-context.md")") ;;
	bsd)   args+=(--project qemu --prompts "$ROOT/.sashiko/netbsd"
		  --custom-prompt "$(cat "$ROOT/.sashiko/bsd-context.md")") ;;
	*)     die "unknown profile: $prof" ;;
	esac
	if [ "${SASHIKO_NO_AI:-0}" = 1 ]; then args+=(--no-ai); fi
	tmp=$(mktemp "$OUT/.tmp.XXXXXX")
	echo "  $prof: running sashiko (log: ${log#$ROOT/})"
	if "$SASHIKO" "${args[@]}" "$c" >"$tmp" 2>"$log"; then
		if [ "${SASHIKO_NO_AI:-0}" = 1 ]; then
			mv "$tmp" "$OUT/$id.$prof.noai.json"
			echo "  $prof: dry run OK (no AI; does not count as a review)"
			return 0
		fi
		mv "$tmp" "$rep"
		echo "  $prof: done, $(blocking "$rep") blocking finding(s) -> ${rep#$ROOT/}"
	else
		rc=$?
		rm -f "$tmp"
		echo "  $prof: sashiko FAILED (exit $rc), see ${log#$ROOT/}" >&2
		return 1
	fi
}

review() {
	local spec=${1:-HEAD} commits c profs p rc=0
	if [[ "$spec" == *..* ]]; then
		commits=$(git rev-list --no-merges --reverse "$spec")
	else
		commits=$(git rev-parse --verify "$spec^{commit}")
	fi
	# One review at a time: post-commit hooks can overlap.
	if command -v flock >/dev/null 2>&1; then exec 9>"$OUT/.lock"; flock 9; fi
	for c in $commits; do
		git log -1 --format='%h %s' "$c"
		profs=$(profiles_for "$c")
		if [ -z "$profs" ]; then echo "  no code changes: no review needed"; continue; fi
		for p in $profs; do run_profile "$c" "$p" || rc=1; done
	done
	return $rc
}

check() {
	local status=0 c prof id rep n line
	for c in $(git rev-list --no-merges --reverse "$@"); do
		line=$(git log -1 --format='%h %s' "$c" | cut -c1-64)
		for prof in $(profiles_for "$c"); do
			id=$(patch_id "$c")
			rep="$OUT/$id.$prof.json"
			if [ -f "$OUT/$id.$prof.waived" ]; then
				echo "  ok       $prof  $line (waived)"
			elif [ ! -s "$rep" ]; then
				echo "  MISSING  $prof  $line"; status=1
			else
				n=$(blocking "$rep" || echo -1)
				case "$n" in ''|*[!0-9-]*) n=-1 ;; esac
				if [ "$n" -lt 0 ]; then
					echo "  BROKEN   $prof  $line (unreadable report)"; status=1
				elif [ "$n" -gt 0 ]; then
					echo "  BLOCKED  $prof  $line ($n at $BLOCK: ${rep#$ROOT/})"; status=1
				else
					echo "  ok       $prof  $line"
				fi
			fi
		done
	done
	return $status
}

waive() {
	local c prof=$2 reason=$3 id
	c=$(git rev-parse --verify "$1^{commit}")
	case "$prof" in linux|bsd) ;; *) die "profile must be linux or bsd" ;; esac
	id=$(patch_id "$c")
	printf 'commit: %s\nprofile: %s\nby: %s\ndate: %s\nreason: %s\n' \
	    "$c" "$prof" "$(git config user.name || echo unknown)" "$(date -u +%FT%TZ)" "$reason" \
	    >"$OUT/$id.$prof.waived"
	echo "waived $prof review findings for $(git log -1 --format='%h %s' "$c")"
}

case "${1:-}" in
--classify)
	c=$(git rev-parse --verify "${2:-HEAD}^{commit}")
	p=$(profiles_for "$c")
	echo "${p:-none}" ;;
--check)
	shift
	[ $# -gt 0 ] || die "--check needs rev-list arguments, e.g. origin/main..HEAD"
	check "$@" ;;
--waive)
	shift
	[ $# -eq 3 ] || die 'usage: --waive <commit> <linux|bsd> "<reason>"'
	waive "$@" ;;
-h|--help)
	sed -n '2,26p' "$0" | sed 's/^# \{0,1\}//' ;;
-*)
	die "unknown option: $1 (see --help)" ;;
*)
	command -v "$SASHIKO" >/dev/null 2>&1 || die "sashiko not found; install with: cargo install sashiko"
	[ -f "$SETTINGS" ] || die "settings file not found: $SETTINGS"
	review "${1:-HEAD}" ;;
esac
