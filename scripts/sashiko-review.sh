#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# sashiko-review.sh -- C-only Sashiko review (Claude Fable, Codex, Claude Opus, Gemini).
#
# Rules:
#   1. ONLY C source/header files (*.c, *.h) trigger Sashiko reviews.
#      Shell scripts, TOML, Makefiles, docs, and legacy-msfs are skipped.
#   2. Claude writes the code, so other models review it where they can. For
#      tools and tests Codex is asked first, once. OpenAI's security filter
#      refuses nearly all kernel code, so Codex is not asked for that. What is
#      left goes to agy, if the change is small and its quota is not used up,
#      and else to Claude Opus.
#   3. Claude Fable has a small quota and is never asked on its own:
#      SASHIKO_MODELS=fable is for critical bugs, and for changes of the
#      journal, the recovery or the disk format about which the review of Opus
#      leaves real doubt.
#      The first review of a commit looks for everything. Fix what is Critical
#      or High, and what is easy; the rest goes on a list. When a commit with
#      the same subject comes again, with another patch, the reviewer is asked
#      for Critical and High findings only. If a High one from such a later
#      round is doubtful or hard to reach, --waive it with the reason.
#   4. Claude reviews in a session of its own that has not seen the
#      development. The check needs a report of one of these reviewers and
#      prints whose it is. A blocking finding blocks, whoever has it.
#   5. SASHIKO_MODELS=codex,fable,opus,agy asks for certain reviewers instead,
#      for code that Codex or Gemini wrote with SASHIKO_DEV_MODEL=codex|gemini.
#      agy skips changes of more than SASHIKO_AGY_MAX lines (default 150), is
#      stopped as soon as its quota is used up, and is left alone for five
#      hours after it failed.
#   6. Compact single-stage mode (--cheap) is enabled by default
#      (set SASHIKO_CHEAP=0 for full multi-stage audit).
#   7. Codex reviews at effort high, risky changes at xhigh (SASHIKO_EFFORT
#      overrides).
#   8. All worktrees, logs, and reports use /data-srv/advfs-dev (not /).
#   9. The reviewer works in a copy of the repository that is deleted after the
#      review, never in the worktree, and can't run a command outside its
#      sandbox (scripts/reviewer/codex).
#
# Profiles (chosen strictly from *.c / *.h files touched by a commit):
#   linux  sashiko --project linux                         advfs-linux/*.[ch], lib/kernel/*.[ch],
#                                                          include/advfs/*.[ch], lib/advfs/*.[ch]
#   bsd    sashiko --project qemu --prompts .sashiko/netbsd advfs-bsd/module/*.[ch], tools/*.[ch], tests/*.[ch]
#          A commit that has both gets one review, with the first.
#   none   non-C files (*.sh, *.toml, *.md, Makefile*, etc.)
set -euo pipefail

export PATH="$HOME/.cargo/bin:$HOME/.local/bin:$PATH"

ROOT=$(git rev-parse --show-toplevel)
REVIEWER=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)/reviewer
cd "$ROOT"
# A hook has GIT_DIR set, which would lead git in the copy back to this one
# shellcheck disable=SC2046
unset $(git rev-parse --local-env-vars)

DATA_DIR="${ADVFS_DATA_DIR:-/data-srv/advfs-dev}"
if [ -d "/data-srv" ]; then
	mkdir -p "$DATA_DIR/tmp" "$DATA_DIR/reviews/sashiko/logs"
	export TMPDIR="$DATA_DIR/tmp"
	DEFAULT_OUT="$DATA_DIR/reviews/sashiko"
else
	DEFAULT_OUT="$ROOT/_localreviews/sashiko"
fi

SASHIKO=${SASHIKO_BIN:-sashiko}
OUT=${SASHIKO_OUT:-$DEFAULT_OUT}
BLOCK=${SASHIKO_BLOCK:-Critical,High}
DEV_MODEL=$(echo "${SASHIKO_DEV_MODEL:-claude}" | tr '[:upper:]' '[:lower:]')
CHEAP=${SASHIKO_CHEAP:-1}
TIMEOUT=${SASHIKO_TIMEOUT:-5400}
AGY_MAX=${SASHIKO_AGY_MAX:-150}

mkdir -p "$OUT/logs"
if [ "$OUT" != "$ROOT/_localreviews/sashiko" ]; then
	mkdir -p "$ROOT/_localreviews"
	if [ -d "$ROOT/_localreviews/sashiko" ] && [ ! -L "$ROOT/_localreviews/sashiko" ]; then
		cp -rn "$ROOT/_localreviews/sashiko/." "$OUT/" 2>/dev/null || true
		rm -rf "$ROOT/_localreviews/sashiko"
	fi
	ln -sfn "$OUT" "$ROOT/_localreviews/sashiko"
fi

die() { echo "sashiko-review: $*" >&2; exit 2; }

settings_for() { # reviewer
	case "$1" in
	fable|opus) echo "$ROOT/.sashiko/settings.$1.toml" ;;
	codex|agy)  echo "$ROOT/.sashiko/settings.$1-cli.toml" ;;
	*) die "unknown reviewer '$1' (expected: fable, codex, opus, agy)" ;;
	esac
}

# Reviewers whose report the check accepts: not the author. Fable and Opus
# review in fresh sessions, so they count for code that Claude wrote.
gating_reviewers() {
	case "$DEV_MODEL" in
	codex*|gpt*) echo "fable opus agy" ;;
	agy*|gemini*) echo "fable codex opus" ;;
	*) echo "fable codex agy opus" ;;
	esac
}

# commit -> "linux", "bsd" or "" (ONLY *.c and *.h files!)
profiles_for() {
	local linux=0 bsd=0 f
	while IFS= read -r f; do
		case "$f" in
		advfs-bsd/legacy-msfs/*|_localreviews/*)
			;;
		advfs-linux/*.c|advfs-linux/*.h|include/advfs/*.c|include/advfs/*.h|lib/kernel/*.c|lib/kernel/*.h|lib/advfs/*.c|lib/advfs/*.h)
			linux=1
			;;
		*.c|*.h)
			bsd=1
			;;
		*)
			;;
		esac
	done < <(git diff-tree --no-commit-id --name-only -r --root "$1")
	if [ "$linux" = 1 ]; then echo linux
	elif [ "$bsd" = 1 ]; then echo bsd
	fi
}

# Does a commit touch the journal, locking, allocation or the disk format?
# No grep -q: it ends early, and pipefail takes the broken pipe for a "no".
risky() {
	git diff-tree --no-commit-id --name-only -r --root "$1" | grep -E \
	    '^advfs-linux/module/advfs_(ftx|log|recovery|alloc)\.c$|^include/advfs/ods|^lib/advfs/|^tools/(mkfs|fsck)/.*\.[ch]$' >/dev/null ||
	git show --format= -U0 "$1" -- '*.c' '*.h' | grep -E \
	    '^[-+].*(mutex_|spin_|rwsem|rcu_|_lock\(|_unlock\(|smp_|barrier|advfs_ftx_|sbm_)' >/dev/null
}

# Does a commit touch code that runs in a kernel? lib and include do.
kernel_code() {
	git diff-tree --no-commit-id --name-only -r --root "$1" | grep -E \
	    '^(advfs-linux|advfs-bsd|include/advfs|lib)/.*\.[ch]$' >/dev/null
}

# Was a commit with this subject reviewed before, with another patch?
later_round() {
	local id
	id=$(patch_id "$1")
	[ -f "$OUT/.reviewed" ] && git log -1 --format=%s "$1" |
	    awk -v id="$id" 'NR == FNR { s = $0; next }
		{ i = $1; sub(/^[^ ]* /, ""); if ($0 == s && i != id) f = 1 }
		END { exit !f }' - "$OUT/.reviewed"
}

changed_lines() { git show --format= --numstat "$1" -- '*.c' '*.h' | awk '{ n += $1 + $2 } END { print n + 0 }'; }

patch_id() { git show "$1" | git patch-id --stable | cut -c1-16; }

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

COPY=
REVIEW_PID=

drop_copy() {
	[ -z "$REVIEW_PID" ] || kill "$REVIEW_PID" 2>/dev/null || true
	REVIEW_PID=
	case "$COPY" in */sashiko-copy.??????) rm -rf -- "$COPY" ;; esac
	COPY=
}
trap drop_copy EXIT
trap 'exit 143' HUP INT TERM

# A repository of its own with the commit and its history in $COPY/src. Not a
# worktree and not a local clone, so nothing in it leads to the real .git.
make_copy() { # commit
	local sha refs
	sha=$(git rev-parse --verify "$1^{commit}") || return 1
	refs=("$sha:refs/heads/review")
	if git rev-parse -q --verify refs/remotes/origin/main >/dev/null; then
		refs+=("refs/remotes/origin/main:refs/remotes/origin/main")
	fi
	COPY=$(mktemp -d "${TMPDIR:-/tmp}/sashiko-copy.XXXXXX") || return 1
	mkdir "$COPY/tmp" &&
	git init -q --template= "$COPY/src" &&
	git -C "$COPY/src" -c protocol.version=2 -c gc.auto=0 fetch -q --no-tags \
	    "file://$ROOT" "${refs[@]}" &&
	git -C "$COPY/src" checkout -q --detach "$sha" &&
	cp -R "$ROOT/.sashiko/netbsd" "$COPY/prompts"
}

run_profile() {
	local c=$1 prof=$2 mkey=$3 mcfg=$4 id rep log tmp rc
	id=$(patch_id "$c")
	rep="$OUT/$id.$prof.$mkey.json"
	log="$OUT/logs/$(git rev-parse --short=12 "$c").$prof.$mkey.log"
	if [ -s "$rep" ] && [ "${SASHIKO_FORCE:-0}" != 1 ] && [ "${SASHIKO_NO_AI:-0}" != 1 ]; then
		echo "  $prof [$mkey]: already reviewed ($rep)"
		return 0
	fi
	local effort='' limit=$TIMEOUT
	if [ "$mkey" = agy ]; then
		if [ "$(changed_lines "$c")" -gt "$AGY_MAX" ]; then
			echo "  $prof [agy]: more than $AGY_MAX lines, left to the other reviewers"
			return 1
		fi
		if [ -n "$(find "$OUT/.agy-failed" -mmin -300 2>/dev/null)" ]; then
			echo "  $prof [agy]: failed less than five hours ago, probably out of quota"
			return 1
		fi
		limit=1200
	fi
	if [ "$mkey" = codex ] && [ -z "${SASHIKO_SETTINGS:-}" ]; then
		if [ -n "${SASHIKO_EFFORT:-}" ]; then effort=$SASHIKO_EFFORT
		elif risky "$c"; then effort=xhigh
		else effort=high
		fi
		sed "s/^effort = .*/effort = \"$effort\"/" "$mcfg" > "$OUT/.runtime.$effort.codex-cli.toml"
		mcfg="$OUT/.runtime.$effort.codex-cli.toml"
	fi
	if [ ! -x "$REVIEWER/codex" ]; then
		echo "  $prof [$mkey]: $REVIEWER/codex is missing" >&2
		return 1
	fi
	mcfg=$(realpath "$mcfg")
	drop_copy
	if ! make_copy "$c"; then
		echo "  $prof [$mkey]: cannot make a copy of the repository" >&2
		drop_copy
		return 1
	fi
	local args=(review --settings "$mcfg" --format json)
	if [ "$CHEAP" = 1 ]; then
		args+=(--cheap)
	fi
	local round=''
	if later_round "$c"; then
		round=$(printf '\n\n%s' "$(cat "$ROOT/.sashiko/later-round.md")")
		echo "  $prof [$mkey]: reviewed before, asking for Critical and High findings only"
	fi
	case "$prof" in
	linux) args+=(--project linux --custom-prompt "$(cat "$ROOT/.sashiko/linux-context.md")$round") ;;
	bsd)   args+=(--project qemu --prompts "$COPY/prompts"
		  --custom-prompt "$(cat "$ROOT/.sashiko/bsd-context.md")$round") ;;
	*)     die "unknown profile: $prof" ;;
	esac
	if [ "${SASHIKO_NO_AI:-0}" = 1 ]; then args+=(--no-ai); fi
	tmp=$(mktemp "$OUT/.tmp.XXXXXX")
	echo "  $prof [$mkey]: running sashiko (${effort:+effort=$effort, }cheap=$CHEAP, timeout=${limit}s, log: $log)"
	rc=0
	(
		cd "$COPY/src" || exit 2
		export PATH="$REVIEWER:$PATH" TMPDIR="$COPY/tmp"
		exec timeout --kill-after=15 "$limit" "$SASHIKO" "${args[@]}" "$c"
	) </dev/null >"$tmp" 2>"$log" &
	local pid=$!
	REVIEW_PID=$pid
	# sashiko waits for a new quota, which takes hours for agy
	while [ "$mkey" = agy ] && kill -0 "$pid" 2>/dev/null; do
		if grep -q "quota reached" "$log"; then
			echo "  $prof [agy]: out of quota"
			kill "$pid" 2>/dev/null || true
			break
		fi
		sleep 2
	done
	wait "$pid" || rc=$?
	REVIEW_PID=
	drop_copy
	if [ "${SASHIKO_NO_AI:-0}" = 1 ] && [ "$rc" -eq 0 ]; then
		mv "$tmp" "$OUT/$id.$prof.$mkey.noai.json"
		echo "  $prof [$mkey]: dry run OK (no AI; does not count as a review)"
		return 0
	fi
	# sashiko 0.9+ exits 0 when clean, 1 when High/Critical findings exist
	# (with the valid JSON report on stdout), and 3 when incomplete.
	if [ "$rc" -eq 0 ] || { [ "$rc" -eq 1 ] && [ -s "$tmp" ] && [ "$(blocking "$tmp")" -ge 0 ]; }; then
		mv "$tmp" "$rep"
		echo "$id $(git log -1 --format=%s "$c")" >> "$OUT/.reviewed"
		local nb
		nb=$(blocking "$rep")
		echo "  $prof [$mkey]: done, $nb blocking finding(s) -> $rep"
		return 0
	fi
	rm -f "$tmp"
	if [ "$mkey" = codex ] && grep -q "rejected the request" "$log"; then
		date -u +%FT%TZ >> "$OUT/$id.$prof.codex.refused"
	fi
	[ "$mkey" != agy ] || touch "$OUT/.agy-failed"
	echo "  $prof [$mkey]: sashiko FAILED (exit $rc), see $log" >&2
	return 1
}

# commit, profile, reviewer
ask() { run_profile "$1" "$2" "$3" "$(settings_for "$3")"; }

# Codex, unless it has refused this commit before
ask_codex() {
	[ "$DEV_MODEL" != codex ] || return 1
	if [ -f "$OUT/$(patch_id "$1").$2.codex.refused" ]; then
		echo "  $2 [codex]: has refused this commit"
		return 1
	fi
	ask "$1" "$2" codex
}

review_one() { # commit, profile
	local m
	if [ -n "${SASHIKO_MODELS:-}" ]; then
		for m in ${SASHIKO_MODELS//,/ }; do ask "$1" "$2" "$m" || true; done
	elif ! kernel_code "$1" && ask_codex "$1" "$2"; then
		return 0
	else
		ask "$1" "$2" agy || ask "$1" "$2" opus || true
	fi
}

# At most SASHIKO_JOBS reviews at a time, over all worktrees
take_slot() {
	local n
	command -v flock >/dev/null 2>&1 || return 0
	while :; do
		for ((n = 1; n <= ${SASHIKO_JOBS:-4}; n++)); do
			exec 9>"$OUT/.slot.$n"
			flock -n 9 && return 0
		done
		sleep $((5 + RANDOM % 10))
	done
}

review() {
	local spec=${1:-HEAD} commits c profs p mkey rc=0

	if [[ "$spec" == *..* ]]; then
		commits=$(git rev-list --no-merges --reverse "$spec")
	else
		commits=$(git rev-parse --verify "$spec^{commit}")
	fi
	take_slot
	for c in $commits; do
		# One reviewer script per commit; the others then find its report
		if command -v flock >/dev/null 2>&1; then
			exec 8>"$OUT/.lock.$(patch_id "$c")"
			flock 8
		fi
		git log -1 --format='%h %s' "$c"
		profs=$(profiles_for "$c")
		if [ -z "$profs" ]; then
			echo "  no C/header (*.c, *.h) changes: skipping sashiko review"
			continue
		fi
		for p in $profs; do
			if [ -n "${SASHIKO_SETTINGS:-}" ]; then
				mkey=$(basename "$SASHIKO_SETTINGS" .toml | sed 's/^settings\.//; s/-cli$//')
				run_profile "$c" "$p" "$mkey" "$SASHIKO_SETTINGS" || rc=1
				continue
			fi
			if [ -z "${SASHIKO_MODELS:-}" ] && [ "${SASHIKO_FORCE:-0}" != 1 ] &&
			    [ -n "$(reports_for "$(patch_id "$c")" "$p")" ]; then
				echo "  $p: already reviewed by $(reports_for "$(patch_id "$c")" "$p")"
				continue
			fi
			review_one "$c" "$p"
			[ -n "$(reports_for "$(patch_id "$c")" "$p")" ] || [ "${SASHIKO_NO_AI:-0}" = 1 ] || rc=1
		done
	done
	return $rc
}

# patch id, profile -> the gating reviewers that have a report
reports_for() {
	local m l=""
	for m in $(gating_reviewers); do
		[ ! -s "$OUT/$1.$2.$m.json" ] || l="${l:+$l }$m"
	done
	echo "$l"
}

check() {
	local status=0 c prof id n line m models bad p r

	for c in $(git rev-list --no-merges --reverse "$@"); do
		line=$(git log -1 --format='%h %s' "$c" | cut -c1-60)
		profs=$(profiles_for "$c")
		if [ -z "$profs" ]; then
			echo "  skip     none  [non-C]       $line"
			continue
		fi
		id=$(patch_id "$c")
		for prof in $profs; do
			if [ -f "$OUT/$id.$prof.waived" ]; then
				echo "  ok       $prof [all]         $line (waived)"
				continue
			fi
			models=$(reports_for "$id" "$prof")
			if [ -z "$models" ]; then
				printf "  MISSING  %-5s [%-10s]  %s\n" "$prof" "" "$line"
				status=1
				continue
			fi
			# Every report counts, one with the other profile too: a clean
			# one does not outweigh another
			bad=0
			for r in "$OUT/$id".{linux,bsd}.*.json; do
				m=${r#"$OUT/$id".}
				p=${m%%.*} m=${m#*.} m=${m%.json}
				[ -s "$r" ] && [[ " $(gating_reviewers) " == *" $m "* ]] || continue
				[ ! -f "$OUT/$id.$p.waived" ] && [ ! -f "$OUT/$id.$p.$m.waived" ] || continue
				n=$(blocking "$r" || echo -1)
				case "$n" in ''|*[!0-9-]*) n=-1 ;; esac
				[ "$n" -ne 0 ] || continue
				bad=1
				if [ "$n" -lt 0 ]; then
					printf "  BROKEN   %-5s [%-10s]  %s (unreadable report)\n" "$p" "$m" "$line"
				else
					printf "  BLOCKED  %-5s [%-10s]  %s (%s at %s: %s)\n" "$p" "$m" "$line" "$n" "$BLOCK" "$r"
				fi
			done
			if [ "$bad" = 0 ]; then
				printf "  ok       %-5s [%-10s]  %s\n" "$prof" "$models" "$line"
			else
				status=1
			fi
		done
	done
	return $status
}

waive() {
	local c prof=$2 model="" reason id target
	c=$(git rev-parse --verify "$1^{commit}")
	case "$prof" in linux|bsd) ;; *) die "profile must be linux or bsd" ;; esac
	id=$(patch_id "$c")
	if [ $# -eq 4 ]; then
		model=$3
		reason=$4
		target="$OUT/$id.$prof.$model.waived"
	else
		reason=$3
		target="$OUT/$id.$prof.waived"
	fi
	printf 'commit: %s\nprofile: %s\nmodel: %s\nby: %s\ndate: %s\nreason: %s\n' \
	    "$c" "$prof" "${model:-all}" "$(git config user.name || echo unknown)" "$(date -u +%FT%TZ)" "$reason" \
	    >"$target"
	echo "waived $prof (${model:-all}) review findings for $(git log -1 --format='%h %s' "$c")"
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
	[ $# -eq 3 ] || [ $# -eq 4 ] || die 'usage: --waive <commit> <linux|bsd> [<model>] "<reason>"'
	waive "$@" ;;
-h|--help)
	sed -n '2,36p' "$0" | sed 's/^# \{0,1\}//' ;;
-*)
	die "unknown option: $1 (see --help)" ;;
*)
	command -v "$SASHIKO" >/dev/null 2>&1 || die "sashiko not found; install with: cargo install sashiko"
	review "${1:-HEAD}" ;;
esac
