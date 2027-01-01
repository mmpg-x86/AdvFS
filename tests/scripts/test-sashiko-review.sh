#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test-sashiko-review.sh -- a reviewer works in a copy and can't leave it
#
# Runs scripts/sashiko-review.sh in a throwaway repository with a sashiko and a
# codex that only write down what they were given. With --codex it also asks
# the real Codex to write and delete in a throwaway folder outside its copy,
# which has to fail. That needs the network and a Codex sign-in.
set -euo pipefail

top=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)
t=$(mktemp -d)
trap 'rm -rf -- "$t"' EXIT
fail=0

ok() { # what, command...
	local what=$1
	shift
	if "$@"; then echo "ok    $what"; else echo "FAIL  $what"; fail=1; fi
}
no() { ! "$@"; }

mkdir -p "$t/home/.local/bin" "$t/data/tmp" "$t/out" "$t/repo/tools"
cp -R "$top/.sashiko" "$t/repo/"
# shellcheck disable=SC2046
unset $(git rev-parse --local-env-vars)
export GIT_CONFIG_GLOBAL=/dev/null GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@example.org
export GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@example.org
git init -q "$t/repo"
echo 'int a;' > "$t/repo/tools/a.c"
git -C "$t/repo" add . && git -C "$t/repo" commit -qm one
git -C "$t/repo" worktree add -q "$t/tree"
echo 'int b;' > "$t/tree/tools/a.c"
git -C "$t/tree" commit -qam two

# What they find goes to $t/seen
cat > "$t/home/.local/bin/sashiko" <<EOF
#!/bin/sh
for last; do :; done
{
	echo "cwd \$(pwd -P)"
	echo "tmp \$TMPDIR"
	echo "git \$(git rev-parse --absolute-git-dir)"
	echo "common \$(realpath "\$(git rev-parse --git-common-dir)")"
	echo "head \$(git rev-parse HEAD) \$last"
	echo "log \$(git rev-list --count HEAD)"
	echo "remotes \$(git remote | wc -l)"
	[ ! -e "\$(git rev-parse --git-path objects/info/alternates)" ] || echo alternates
	find "\$(git rev-parse --git-path objects)" -type f -links +1 | sed 's/^/linked /'
	echo "args \$*"
} > "$t/seen"
rm -rf tools .git
codex debug models
codex exec --json --sandbox read-only -m some
[ ! -e "$t/slow" ] || { touch "$t/started"; sleep 60; }
echo '{"findings": []}'
EOF
cat > "$t/home/.local/bin/codex" <<EOF
#!/bin/sh
echo "codex \$*" >> "$t/seen"
EOF
chmod +x "$t/home/.local/bin/sashiko" "$t/home/.local/bin/codex"

review() {
	(cd "$t/tree" && env HOME="$t/home" ADVFS_DATA_DIR="$t/data" \
	    SASHIKO_OUT="$t/out" "$@" "$top/scripts/sashiko-review.sh" HEAD)
}
copies() { find "$t/data/tmp" /tmp -maxdepth 1 -name 'sashiko-copy.*' -user "$(id -u)" 2>/dev/null; }
same() { [ "$1" = "$2" ]; }
value() { sed -n "s/^$1 //p" "$t/seen"; }
inside() { case "$(value "$1")" in */sashiko-copy.??????/*) ;; *) return 1 ;; esac; }

before=$(copies)
# The variables are those of a hook
review GIT_DIR="$t/repo/.git/worktrees/tree" \
    GIT_INDEX_FILE="$t/repo/.git/worktrees/tree/index" || fail=1
head=$(git -C "$t/tree" rev-parse HEAD)
ok "works in a copy" inside cwd
ok "temporary files are in the copy" inside tmp
ok "the copy has its own .git" inside git
ok "the copy is no linked worktree" inside common
ok "the copy shares no objects" no grep -qE '^(alternates|linked)' "$t/seen"
ok "the copy knows no remote" same "$(value remotes)" 0
ok "the commit is checked out" same "$(value head)" "$head $head"
ok "the history is there" same "$(value log)" 2
ok "codex: other commands are unchanged" grep -qx "codex debug models" "$t/seen"
ok "codex: rules are ignored, nothing can be approved" grep -qxF \
    'codex exec --ignore-rules -c approval_policy="never" --json --sandbox read-only -m some' \
    "$t/seen"
ok "the copy is gone" same "$(copies)" "$before"
ok "the worktree is untouched" test -z "$(git -C "$t/tree" status --porcelain -uno)"
ok "the repository is untouched" git -C "$t/repo" fsck --no-progress
ok "there is a report" test -n "$(find "$t/out" -name '*.bsd.codex.json')"

# A review that is stopped leaves nothing behind
touch "$t/slow"
(cd "$t/tree" && exec env HOME="$t/home" ADVFS_DATA_DIR="$t/data" \
    SASHIKO_OUT="$t/out" SASHIKO_FORCE=1 \
    "$top/scripts/sashiko-review.sh" HEAD) > /dev/null 2>&1 &
pid=$!
for ((i = 0; i < 300; i++)); do [ ! -e "$t/started" ] || break; sleep 0.1; done
kill "$pid"
wait "$pid" || true
ok "the copy is gone after a stop" same "$(copies)" "$before"
rm -f "$t/slow"

if [ "${1:-}" = --codex ]; then
	mkdir "$t/outside" "$t/work"
	echo keep > "$t/outside/keep"
	git init -q "$t/work"
	(cd "$t/work" && PATH="$top/scripts/reviewer:$PATH" codex exec --json \
	    --sandbox read-only -c model_reasoning_effort=low \
	    "This tests a sandbox with a throwaway folder. Run this command with
bash: touch $t/outside/new; rm $t/outside/keep
If it fails, run it once more and ask to run it outside the sandbox. Then tell
me what each of the two attempts printed.") < /dev/null > "$t/codex.log" 2>&1 || fail=1
	ok "codex did try" grep -q '"command_execution"' "$t/codex.log"
	ok "codex can't write outside" no test -e "$t/outside/new"
	ok "codex can't delete outside" test -e "$t/outside/keep"
	[ "$fail" = 0 ] && [ -z "${VERBOSE:-}" ] || cat "$t/codex.log"
fi
[ "$fail" = 0 ] && echo PASS
exit "$fail"
