#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_fsstress.sh — fsstress 30s, umount, advfsdb verify, sanitizer check
# Phase 2 Gate — stress test
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

STRESS_DURATION=30
STRESS_PROCS=4
STRESS_OPS=1000

FSSTRESS=""
for c in /opt/xfstests/ltp/fsstress /usr/local/bin/fsstress fsstress; do
	command -v "$c" >/dev/null 2>&1 && { FSSTRESS="$c"; break; }
	[ -x "$c" ] && { FSSTRESS="$c"; break; }
done
[ -n "$FSSTRESS" ] || { echo "SKIP: fsstress not found"; exit $SKIP; }

setup_rw_test "$TEST_IMG" 256m no || exit $FAIL

sudo mkdir -p "$MOUNT_POINT/stress"

# Per review: use sudo timeout (not timeout sudo) so SIGTERM reaches fsstress
# directly. timeout sudo creates: timeout → sudo → fsstress. SIGTERM from
# timeout hits sudo, which may not forward it. sudo timeout creates:
# sudo → timeout → fsstress. SIGTERM hits fsstress directly.
echo "Running fsstress: ${STRESS_PROCS}p, ${STRESS_OPS}ops, ${STRESS_DURATION}s..."
FSEXIT=0
sudo timeout "$((STRESS_DURATION + 30))" "$FSSTRESS" \
	-d "$MOUNT_POINT/stress" -n "$STRESS_OPS" -p "$STRESS_PROCS" -l 0 \
	2>&1 || FSEXIT=$?
[ "$FSEXIT" -eq 124 ] && FSEXIT=0  # timeout is expected
[ "$FSEXIT" -eq 0 ] || { echo "FAIL: fsstress exit $FSEXIT"; exit $FAIL; }

sync; sudo umount "$MOUNT_POINT" || { echo "FAIL: umount after fsstress"; exit $FAIL; }

"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify after fsstress"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Smoke test: remount and basic ops
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: remount after fsstress"; teardown_loop "$LOOPDEV"; exit $FAIL; }
ls "$MOUNT_POINT" >/dev/null || { echo "FAIL: ls after fsstress"; exit $FAIL; }
sudo umount "$MOUNT_POINT"

teardown_loop "$LOOPDEV"
check_kmemleak || exit $FAIL
check_dmesg || exit $FAIL
echo "PASS: test_fsstress (${STRESS_DURATION}s)"
exit $PASS
