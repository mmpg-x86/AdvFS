#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# sashiko-review.sh -- C-only cross-model Sashiko review (Codex, Gemini, Claude).
#
# Rules:
#   1. ONLY C source/header files (*.c, *.h) trigger Sashiko reviews.
#      Shell scripts, TOML, Makefiles, docs, and legacy-msfs are skipped.
#   2. Reviewers are GPT-6.2 (codex-cli), Gemini Carbon (agy-cli) and
#      Claude Opus 5.5 (claude-cli).
#   3. Never review with the same model family that wrote the code:
#      set SASHIKO_DEV_MODEL=gemini|claude|codex (default: claude,
#      which leaves codex). agy is opt-in because of its small quota:
#      SASHIKO_MODELS=codex,agy.
#   4. SASHIKO_MIX=both|random controls whether all eligible models run
#      (default: both) or one is chosen at random.
#   5. Compact single-stage mode (--cheap) is enabled by default
#      (set SASHIKO_CHEAP=0 for full multi-stage audit).
#   6. Codex reviews at effort high, and at xhigh what touches the journal,
#      locking, allocation or the disk format (SASHIKO_EFFORT overrides).
#      There is no fallback to another model: a failed review is missing.
#   7. agy skips changes of more than SASHIKO_AGY_MAX lines (default 150), and
#      its failures and limits never block: only the other reviewers gate.
#   8. All worktrees, logs, and reports use /data-srv/advfs-dev (not /).
#
# Profiles (chosen strictly from *.c / *.h files touched by a commit):
#   linux  sashiko --project linux                         advfs-linux/*.[ch], lib/kernel/*.[ch]
#   bsd    sashiko --project qemu --prompts .sashiko/netbsd advfs-bsd/module/*.[ch], tools/*.[ch], tests/*.[ch]
#   both   include/advfs/*.[ch], lib/advfs/*.[ch]
#   none   non-C files (*.sh, *.toml, *.md, Makefile*, etc.)
set -euo pipefail

export PATH="$HOME/.cargo/bin:$HOME/.local/bin:$PATH"

ROOT=$(git rev-parse --show-toplevel)
cd "$ROOT"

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
MIX=${SASHIKO_MIX:-both}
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

# Return eligible "model_key:settings_path" pairs excluding DEV_MODEL family
eligible_models() {
	if [ -n "${SASHIKO_SETTINGS:-}" ]; then
		local key
		key=$(basename "$SASHIKO_SETTINGS" .toml | sed 's/^settings\.//; s/^settings$/claude/')
		echo "$key:$SASHIKO_SETTINGS"
		return
	fi

	local list="${SASHIKO_MODELS:-claude,codex}"
	local item path
	local -a candidates=()
	IFS=',' read -r -a items <<< "$list"
	for item in "${items[@]}"; do
		item=$(echo "$item" | tr -d '[:space:]')
		[ -n "$item" ] || continue
		case "$item" in
		claude|opus*)
			case "$DEV_MODEL" in claude*|opus*|sonnet*) continue ;; esac
			item="claude"
			path="$ROOT/.sashiko/settings.toml"
			;;
		codex|gpt*)
			case "$DEV_MODEL" in codex*|gpt*|openai*) continue ;; esac
			item="codex"
			path="$ROOT/.sashiko/settings.codex-cli.toml"
			;;
		agy|gemini*)
			case "$DEV_MODEL" in agy*|gemini*) continue ;; esac
			item="agy"
			path="$ROOT/.sashiko/settings.agy-cli.toml"
			;;
		*)
			die "unsupported sashiko reviewer '$item' (expected: claude, codex, agy)"
			;;
		esac
		[ -f "$path" ] || die "settings file not found for '$item': $path"
		candidates+=("$item:$path")
	done

	[ ${#candidates[@]} -gt 0 ] || die "no eligible reviewers left after excluding SASHIKO_DEV_MODEL=$DEV_MODEL"

	case "$MIX" in
	both)
		printf '%s\n' "${candidates[@]}"
		;;
	random)
		local idx=$(( RANDOM % ${#candidates[@]} ))
		printf '%s\n' "${candidates[$idx]}"
		;;
	*)
		die "invalid SASHIKO_MIX='$MIX' (expected: both or random)"
		;;
	esac
}

# commit -> "linux", "bsd", "linux bsd" or "" (ONLY *.c and *.h files!)
profiles_for() {
	local linux=0 bsd=0 f p=""
	while IFS= read -r f; do
		case "$f" in
		advfs-bsd/legacy-msfs/*|_localreviews/*)
			;;
		advfs-linux/*.c|advfs-linux/*.h|lib/kernel/*.c|lib/kernel/*.h)
			linux=1
			;;
		include/advfs/*.c|include/advfs/*.h|lib/advfs/*.c|lib/advfs/*.h)
			linux=1
			bsd=1
			;;
		*.c|*.h)
			bsd=1
			;;
		*)
			;;
		esac
	done < <(git diff-tree --no-commit-id --name-only -r --root "$1")
	if [ "$linux" = 1 ]; then p="linux"; fi
	if [ "$bsd" = 1 ]; then p="${p:+$p }bsd"; fi
	echo "$p"
}

# How hard Codex looks at a commit
effort_for() {
	if [ -n "${SASHIKO_EFFORT:-}" ]; then echo "$SASHIKO_EFFORT"; return; fi
	if git diff-tree --no-commit-id --name-only -r --root "$1" | grep -qE \
	    '^advfs-linux/module/advfs_(ftx|log|recovery|alloc)\.c$|^include/advfs/ods|^lib/advfs/|^tools/(mkfs|fsck)/.*\.[ch]$' ||
	   git show --format= -U0 "$1" -- '*.c' '*.h' | grep -qE \
	    '^[-+].*(mutex_|spin_|rwsem|rcu_|_lock\(|_unlock\(|smp_|barrier|advfs_ftx_|sbm_)'; then
		echo xhigh
	else
		echo high
	fi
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

run_profile() {
	local c=$1 prof=$2 mkey=$3 mcfg=$4 id rep log tmp rc
	id=$(patch_id "$c")
	rep="$OUT/$id.$prof.$mkey.json"
	log="$OUT/logs/$(git rev-parse --short=12 "$c").$prof.$mkey.log"
	if [ -s "$rep" ] && [ "${SASHIKO_FORCE:-0}" != 1 ] && [ "${SASHIKO_NO_AI:-0}" != 1 ]; then
		echo "  $prof [$mkey]: already reviewed ($rep)"
		return 0
	fi
	if [ "$mkey" = agy ] && [ "$(changed_lines "$c")" -gt "$AGY_MAX" ]; then
		echo "  $prof [agy]: more than $AGY_MAX lines, left to the other reviewers"
		return 0
	fi
	local effort=
	if [ "$mkey" = codex ] && [ -z "${SASHIKO_SETTINGS:-}" ]; then
		effort=$(effort_for "$c")
		sed "s/^effort = .*/effort = \"$effort\"/" "$mcfg" > "$OUT/.runtime.codex-cli.toml"
		mcfg="$OUT/.runtime.codex-cli.toml"
	fi
	local args=(review --settings "$mcfg" --format json)
	if [ "$CHEAP" = 1 ]; then
		args+=(--cheap)
	fi
	case "$prof" in
	linux) args+=(--project linux --custom-prompt "$(cat "$ROOT/.sashiko/linux-context.md")") ;;
	bsd)   args+=(--project qemu --prompts "$ROOT/.sashiko/netbsd"
		  --custom-prompt "$(cat "$ROOT/.sashiko/bsd-context.md")") ;;
	*)     die "unknown profile: $prof" ;;
	esac
	if [ "${SASHIKO_NO_AI:-0}" = 1 ]; then args+=(--no-ai); fi
	tmp=$(mktemp "$OUT/.tmp.XXXXXX")
	echo "  $prof [$mkey]: running sashiko (${effort:+effort=$effort, }cheap=$CHEAP, timeout=${TIMEOUT}s, log: $log)"
	rc=0
	timeout --kill-after=15 "$TIMEOUT" "$SASHIKO" "${args[@]}" "$c" </dev/null >"$tmp" 2>"$log" || rc=$?
	if [ "${SASHIKO_NO_AI:-0}" = 1 ] && [ "$rc" -eq 0 ]; then
		mv "$tmp" "$OUT/$id.$prof.$mkey.noai.json"
		echo "  $prof [$mkey]: dry run OK (no AI; does not count as a review)"
		return 0
	fi
	# sashiko 0.9+ exits 0 when clean, 1 when High/Critical findings exist
	# (with the valid JSON report on stdout), and 3 when incomplete.
	if [ "$rc" -eq 0 ] || { [ "$rc" -eq 1 ] && [ -s "$tmp" ] && [ "$(blocking "$tmp")" -ge 0 ]; }; then
		mv "$tmp" "$rep"
		local nb
		nb=$(blocking "$rep")
		echo "  $prof [$mkey]: done, $nb blocking finding(s) -> $rep"
		return 0
	fi
	rm -f "$tmp"
	echo "  $prof [$mkey]: sashiko FAILED (exit $rc), see $log" >&2
	return 1
}

review() {
	local spec=${1:-HEAD} commits c profs p pair mkey mcfg rc=0
	local -a models
	mapfile -t models < <(eligible_models)

	if [[ "$spec" == *..* ]]; then
		commits=$(git rev-list --no-merges --reverse "$spec")
	else
		commits=$(git rev-parse --verify "$spec^{commit}")
	fi
	if command -v flock >/dev/null 2>&1; then exec 9>"$OUT/.lock"; flock 9; fi
	for c in $commits; do
		git log -1 --format='%h %s' "$c"
		profs=$(profiles_for "$c")
		if [ -z "$profs" ]; then
			echo "  no C/header (*.c, *.h) changes: skipping sashiko review"
			continue
		fi
		for p in $profs; do
			for pair in "${models[@]}"; do
				mkey="${pair%%:*}"
				mcfg="${pair#*:}"
				run_profile "$c" "$p" "$mkey" "$mcfg" ||
					{ [ "$mkey" = agy ] || rc=1; }
			done
		done
	done
	return $rc
}

check() {
	local status=0 c prof id rep n line pair mkey any_clean
	local -a models
	SASHIKO_MIX=both mapfile -t models < <(SASHIKO_MIX=both eligible_models)
	# agy alone does not gate, so there would be nothing to check
	printf '%s\n' "${models[@]}" | grep -qv '^agy:' ||
		die "no reviewer that can gate in SASHIKO_MODELS=${SASHIKO_MODELS:-}"

	for c in $(git rev-list --no-merges --reverse "$@"); do
		line=$(git log -1 --format='%h %s' "$c" | cut -c1-60)
		profs=$(profiles_for "$c")
		if [ -z "$profs" ]; then
			echo "  skip     none  [non-C]       $line"
			continue
		fi
		for prof in $profs; do
			id=$(patch_id "$c")
			if [ -f "$OUT/$id.$prof.waived" ]; then
				echo "  ok       $prof [all]         $line (waived)"
				continue
			fi
			any_clean=0
			for pair in "${models[@]}"; do
				mkey="${pair%%:*}"
				[ "$mkey" != agy ] || continue
				rep="$OUT/$id.$prof.$mkey.json"
				if [ -f "$OUT/$id.$prof.$mkey.waived" ]; then
					printf "  ok       %-5s [%-10s]  %s (waived)\n" "$prof" "$mkey" "$line"
					any_clean=1
				elif [ ! -s "$rep" ]; then
					if [ "$MIX" = "random" ]; then
						continue
					fi
					printf "  MISSING  %-5s [%-10s]  %s\n" "$prof" "$mkey" "$line"
					status=1
				else
					n=$(blocking "$rep" || echo -1)
					case "$n" in ''|*[!0-9-]*) n=-1 ;; esac
					if [ "$n" -lt 0 ]; then
						printf "  BROKEN   %-5s [%-10s]  %s (unreadable report)\n" "$prof" "$mkey" "$line"
						status=1
					elif [ "$n" -gt 0 ]; then
						printf "  BLOCKED  %-5s [%-10s]  %s (%s at %s: %s)\n" "$prof" "$mkey" "$line" "$n" "$BLOCK" "$rep"
						status=1
					else
						printf "  ok       %-5s [%-10s]  %s\n" "$prof" "$mkey" "$line"
						any_clean=1
					fi
				fi
			done
			if [ "$MIX" = "random" ] && [ "$any_clean" -eq 0 ]; then
				printf "  MISSING  %-5s [random]      %s\n" "$prof" "$line"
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
	sed -n '2,29p' "$0" | sed 's/^# \{0,1\}//' ;;
-*)
	die "unknown option: $1 (see --help)" ;;
*)
	command -v "$SASHIKO" >/dev/null 2>&1 || die "sashiko not found; install with: cargo install sashiko"
	review "${1:-HEAD}" ;;
esac
