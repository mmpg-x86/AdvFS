#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# scripts/qa.sh — AdvFS project health check
#
# Runs up to 11 checks and reports PASS/FAIL/SKIP for each.
# Steps 8-10 (clang/sanitizer) show [SKIP] if clang is absent; overall
# result is still PASS in that case.  Step 11 (TSan) is always [SKIP]
# until concurrent kernel code is introduced.
#
# Usage: bash scripts/qa.sh          (from project root)
#        make qa                     (via root Makefile)

set -euo pipefail

# ------------------------------------------------------------------ #
# Configuration                                                       #
# ------------------------------------------------------------------ #
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MKFS="$ROOT/tools/mkfs/mkfs_advfs"
ADVFSDB="$ROOT/tools/advfsdb/advfsdb"
FSCK="$ROOT/tools/fsck/fsck_advfs"
REPLAY="$ROOT/tools/advfs-replay/advfs-replay"
QA_IMG="/tmp/qa_advfs_test.img"
QA_IMG_SIZE=$((64 * 1024 * 1024))   # 64 MiB == 67108864 bytes
ADVFS_PGSZ=8192
MSFS_FAKE_SB_BLK=16
MSFS_MAGIC=0x11081953
FIRST_VALID_ODS=3
LAST_VALID_ODS=4
RBMT_BLK=32

# ------------------------------------------------------------------ #
# Result tracking                                                     #
# ------------------------------------------------------------------ #
declare -a STEP_NAMES
declare -a STEP_RESULTS
TOTAL=0
PASSED=0

record() {
    local name="$1"
    local result="$2"   # PASS, FAIL, or SKIP
    STEP_NAMES+=("$name")
    STEP_RESULTS+=("$result")
    TOTAL=$((TOTAL + 1))
    if [[ "$result" == "PASS" || "$result" == "SKIP" ]]; then
        PASSED=$((PASSED + 1))
    fi
}

sep() { printf '%s\n' "─────────────────────────────────────────────"; }

# ------------------------------------------------------------------ #
# Shared sanitizer helpers                                            #
# ------------------------------------------------------------------ #

# san_run RESULT_NAMEREF LABEL FAIL_PATTERN CMD [ARGS...]
# Runs CMD, captures stdout+stderr.  Sets *RESULT_NAMEREF=FAIL if
# exit code is non-zero OR output matches FAIL_PATTERN (grep -E).
san_run() {
    local -n _san_res=$1; shift
    local label=$1; shift
    local fail_pat=$1; shift
    local log ec=0
    log=$(mktemp /tmp/qa_san_XXXXXX.log)
    "$@" >"$log" 2>&1 || ec=$?
    if grep -qE "$fail_pat" "$log" 2>/dev/null; then
        echo "  [ERR] $label: sanitizer output detected"
        grep -E "$fail_pat" "$log" | head -3 | sed 's/^/        /'
        _san_res=FAIL
    elif [[ $ec -ne 0 ]]; then
        echo "  [ERR] $label: exited $ec"
        head -3 "$log" | sed 's/^/        /'
        _san_res=FAIL
    else
        echo "  [OK]  $label"
    fi
    rm -f "$log"
}

# san_build RESULT_NAMEREF LABEL CMD [ARGS...]
# Like san_run but for build steps (no sanitizer pattern check, just exit code).
san_build() {
    local -n _build_res=$1; shift
    local label=$1; shift
    local log ec=0
    log=$(mktemp /tmp/qa_sanbuild_XXXXXX.log)
    "$@" >"$log" 2>&1 || ec=$?
    if [[ $ec -ne 0 ]]; then
        echo "  [ERR] $label — build failed:"
        grep -m5 'error:' "$log" | sed 's/^/        /' || head -5 "$log" | sed 's/^/        /'
        _build_res=FAIL
    else
        echo "  [OK]  $label"
    fi
    rm -f "$log"
}

# run_san_suite IMG RESULT_NAMEREF FAIL_PATTERN
# Runs the standard tool+test suite against IMG, checking each
# binary's output for FAIL_PATTERN.  Updates *RESULT_NAMEREF on any failure.
run_san_suite() {
    local img=$1
    local -n _suite_res=$2
    local fail_pat=$3

    san_run _suite_res "advfsdb verify"           "$fail_pat"  "$ADVFSDB" "$img" verify
    san_run _suite_res "advfsdb domain"           "$fail_pat"  "$ADVFSDB" "$img" domain
    san_run _suite_res "advfsdb volumes"          "$fail_pat"  "$ADVFSDB" "$img" volumes
    san_run _suite_res "fsck_advfs"               "$fail_pat"  "$FSCK"    "$img"
    san_run _suite_res "advfs-replay scan"        "$fail_pat"  "$REPLAY"  "$img" scan
    san_run _suite_res "advfs-replay dump"        "$fail_pat"  "$REPLAY"  "$img" dump
    san_run _suite_res "advfs-replay verify"      "$fail_pat"  "$REPLAY"  "$img" verify
    san_run _suite_res "test_mkfs"                "$fail_pat"  "$ROOT/tests/unit/test_mkfs"
    san_run _suite_res "test_layout"              "$fail_pat"  "$ROOT/tests/unit/test_layout"
    san_run _suite_res "test_corrupt"             "$fail_pat"  "$ROOT/tests/unit/test_corrupt"
    san_run _suite_res "test_replay"              "$fail_pat"  "$ROOT/tests/unit/test_replay"
}

# ------------------------------------------------------------------ #
# STEP 1 — Build everything (gcc / default cc)                        #
# ------------------------------------------------------------------ #
sep
echo "STEP 1 — Build (gcc)"

step1_result=PASS

build_one() {
    local target="$1"
    shift
    local log
    log=$(mktemp /tmp/qa_build_XXXXXX.log)
    if make -C "$ROOT" "$@" CC=cc CFLAGS="-std=c99 -Wall -Wextra -Werror -I${ROOT}/include" \
            >"$log" 2>&1; then
        echo "  [OK]  $target"
        rm -f "$log"
    else
        echo "  [ERR] $target — build failed:"
        sed 's/^/        /' "$log"
        rm -f "$log"
        step1_result=FAIL
    fi
}

# Build tools via their own Makefiles (they carry their own CFLAGS)
build_tool() {
    local dir="$1"
    local label="$2"
    local log
    log=$(mktemp /tmp/qa_build_XXXXXX.log)
    if make -C "$ROOT/$dir" >"$log" 2>&1; then
        echo "  [OK]  $label"
        rm -f "$log"
    else
        echo "  [ERR] $label — build failed:"
        sed 's/^/        /' "$log"
        rm -f "$log"
        step1_result=FAIL
    fi
}

build_test() {
    local target="$1"
    local log
    log=$(mktemp /tmp/qa_build_XXXXXX.log)
    if make -C "$ROOT/tests/unit" "$target" >"$log" 2>&1; then
        echo "  [OK]  tests/unit/$target"
        rm -f "$log"
    else
        echo "  [ERR] tests/unit/$target — build failed:"
        sed 's/^/        /' "$log"
        rm -f "$log"
        step1_result=FAIL
    fi
}

build_tool "tools/mkfs"         "tools/mkfs"
build_tool "tools/advfsdb"      "tools/advfsdb"
build_tool "tools/fsck"         "tools/fsck"
build_tool "tools/advfs-replay" "tools/advfs-replay"
build_test "test_mkfs"
build_test "test_layout"
build_test "test_corrupt"
build_test "test_replay"
build_test "test_lib"
build_test "test_regress_001"
if make -C "$ROOT/tests/integration" >"$(mktemp /tmp/qa_intbuild_XXXXXX.log)" 2>&1; then
    echo "  [OK]  tests/integration"
else
    echo "  [ERR] tests/integration — build failed"
    step1_result=FAIL
fi

record "build (gcc)" "$step1_result"
echo "  → $step1_result"

# ------------------------------------------------------------------ #
# STEP 2 — Generate fresh test image                                  #
# ------------------------------------------------------------------ #
sep
echo "STEP 2 — mkfs geometry"

step2_result=PASS
rm -f "$QA_IMG"

if "$MKFS" -s 64m -b 8192 -d qadom -f default "$QA_IMG" >/dev/null 2>&1; then
    echo "  [OK]  mkfs_advfs exited 0"
else
    echo "  [ERR] mkfs_advfs failed (exit $?)"
    step2_result=FAIL
fi

if [[ "$step2_result" == "PASS" ]]; then
    actual_size=$(stat -c %s "$QA_IMG" 2>/dev/null || echo 0)
    if [[ "$actual_size" -eq "$QA_IMG_SIZE" ]]; then
        echo "  [OK]  image size ${actual_size} bytes (expected ${QA_IMG_SIZE})"
    else
        echo "  [ERR] image size ${actual_size} bytes (expected ${QA_IMG_SIZE})"
        step2_result=FAIL
    fi
fi

record "mkfs geometry" "$step2_result"
echo "  → $step2_result"

# ------------------------------------------------------------------ #
# STEP 3 — Byte-level sanity (Python)                                 #
# ------------------------------------------------------------------ #
sep
echo "STEP 3 — Byte-level sanity"

PYTHON_SCRIPT=$(cat <<'PYEOF'
import sys, struct

img   = sys.argv[1]
PGSZ  = 8192
SB_BLK= 16
MSFS_MAGIC    = 0x11081953
FIRST_ODS     = 3
LAST_ODS      = 4
RBMT_BLK_WANT = 32

failures = 0

def chk(label, ok, msg):
    global failures
    status = "[OK] " if ok else "[ERR]"
    print(f"  {status} {label}: {msg}")
    if not ok:
        failures += 1

with open(img, "rb") as f:
    # MSFS_MAGIC at block 16 + 1372
    sb_off = SB_BLK * PGSZ
    f.seek(sb_off + 1372)
    magic_bytes = f.read(4)
    magic_val = struct.unpack("<I", magic_bytes)[0]
    chk("MSFS_MAGIC at +1372",
        magic_val == MSFS_MAGIC,
        f"0x{magic_val:08X} (want 0x{MSFS_MAGIC:08X})")

    # domain_root at byte 0 of fake-sb page
    f.seek(sb_off + 0)
    dr_magic_val = struct.unpack("<I", f.read(4))[0]
    chk("domain_root.magic",
        dr_magic_val == MSFS_MAGIC,
        f"0x{dr_magic_val:08X} (want 0x{MSFS_MAGIC:08X})")

    f.seek(sb_off + 4)
    ods_version = struct.unpack("<I", f.read(4))[0]
    chk("domain_root.ods_version",
        FIRST_ODS <= ods_version <= LAST_ODS,
        f"{ods_version} (want {FIRST_ODS}..{LAST_ODS})")

    # domain_id at off 8 (8 bytes), domain_uuid at off 16 (16 bytes),
    # rbmt_blk at off 32
    f.seek(sb_off + 32)
    rbmt_blk = struct.unpack("<I", f.read(4))[0]
    chk("domain_root.rbmt_blk",
        rbmt_blk == RBMT_BLK_WANT,
        f"{rbmt_blk} (want {RBMT_BLK_WANT})")

    # RBMT page not all zeros
    f.seek(RBMT_BLK_WANT * PGSZ)
    rbmt_bytes = f.read(PGSZ)
    chk("RBMT block not all-zero",
        any(b != 0 for b in rbmt_bytes),
        "ok" if any(b != 0 for b in rbmt_bytes) else "block is all zeros")

sys.exit(0 if failures == 0 else 1)
PYEOF
)

step3_result=PASS
if [[ -f "$QA_IMG" ]]; then
    py_output=$(python3 -c "$PYTHON_SCRIPT" "$QA_IMG" 2>&1)
    py_exit=$?
    echo "$py_output"
    if [[ $py_exit -ne 0 ]]; then
        step3_result=FAIL
    fi
else
    echo "  [ERR] QA image not found (step 2 failed) — skipping byte checks"
    step3_result=FAIL
fi

record "byte sanity" "$step3_result"
echo "  → $step3_result"

# ------------------------------------------------------------------ #
# STEP 4 — advfsdb verify                                             #
# ------------------------------------------------------------------ #
sep
echo "STEP 4 — advfsdb verify"

step4_result=PASS
if [[ -f "$QA_IMG" ]]; then
    verify_out=$(mktemp /tmp/qa_verify_XXXXXX.log)
    if "$ADVFSDB" "$QA_IMG" verify >"$verify_out" 2>&1; then
        # All output lines should start with [OK] (or the summary "verify: OK")
        first_err=$(grep -v '^\[OK\]' "$verify_out" | grep -v '^verify: OK' || true)
        if [[ -z "$first_err" ]]; then
            echo "  [OK]  all verify lines are [OK]"
            # Print summary line
            grep '^verify:' "$verify_out" | sed 's/^/  /'
        else
            echo "  [ERR] advfsdb verify reported errors:"
            echo "$first_err" | head -5 | sed 's/^/        /'
            step4_result=FAIL
        fi
    else
        echo "  [ERR] advfsdb verify exited non-zero"
        cat "$verify_out" | head -10 | sed 's/^/        /'
        step4_result=FAIL
    fi
    rm -f "$verify_out"
else
    echo "  [ERR] QA image not found (step 2 failed) — skipping"
    step4_result=FAIL
fi

record "advfsdb verify" "$step4_result"
echo "  → $step4_result"

# ------------------------------------------------------------------ #
# STEP 5 — advfsdb commands smoke test                               #
# ------------------------------------------------------------------ #
sep
echo "STEP 5 — advfsdb commands"

step5_result=PASS

run_cmd() {
    local label="$1"
    shift
    local log
    log=$(mktemp /tmp/qa_cmd_XXXXXX.log)
    if "$@" >"$log" 2>&1; then
        echo "  [OK]  $label"
    else
        local ec=$?
        echo "  [ERR] $label — exited $ec:"
        head -3 "$log" | sed 's/^/        /'
        step5_result=FAIL
    fi
    rm -f "$log"
}

if [[ -f "$QA_IMG" ]]; then
    run_cmd "advfsdb domain"         "$ADVFSDB" "$QA_IMG" domain
    run_cmd "advfsdb volumes"        "$ADVFSDB" "$QA_IMG" volumes
    run_cmd "advfsdb block 16"       "$ADVFSDB" "$QA_IMG" block 16
    run_cmd "advfsdb block 32 as bmt" "$ADVFSDB" "$QA_IMG" block 32 as bmt
else
    echo "  [ERR] QA image not found (step 2 failed) — skipping"
    step5_result=FAIL
fi

record "advfsdb commands" "$step5_result"
echo "  → $step5_result"

# ------------------------------------------------------------------ #
# STEP 6 — Unit tests                                                 #
# ------------------------------------------------------------------ #
sep
echo "STEP 6 — Unit tests"

step6_result=PASS

run_test() {
    local bin="$1"
    local label="${bin##*/}"
    local log
    log=$(mktemp /tmp/qa_unit_XXXXXX.log)
    if "$bin" >"$log" 2>&1; then
        # Try to extract pass count from output
        count=$(grep -oE '[0-9]+/[0-9]+' "$log" | tail -1 || true)
        if [[ -n "$count" ]]; then
            echo "  [OK]  $label ($count)"
        else
            echo "  [OK]  $label"
        fi
    else
        local ec=$?
        echo "  [ERR] $label exited $ec:"
        grep -E 'FAIL|ERR' "$log" | head -5 | sed 's/^/        /' || \
            head -5 "$log" | sed 's/^/        /'
        step6_result=FAIL
    fi
    rm -f "$log"
}

# test_mkfs generates its own image internally
run_test "$ROOT/tests/unit/test_mkfs"
run_test "$ROOT/tests/unit/test_layout"
run_test "$ROOT/tests/unit/test_corrupt"
run_test "$ROOT/tests/unit/test_replay"
run_test "$ROOT/tests/unit/test_lib"
run_test "$ROOT/tests/unit/test_regress_001"
run_test "$ROOT/tests/integration/test_full_pipeline"

record "unit tests" "$step6_result"
echo "  → $step6_result"

# ------------------------------------------------------------------ #
# STEP 7 — Header compile check                                       #
# ------------------------------------------------------------------ #
sep
echo "STEP 7 — Header compile"

step7_result=PASS
log=$(mktemp /tmp/qa_headers_XXXXXX.log)
if make -C "$ROOT" check-headers >"$log" 2>&1; then
    echo "  [OK]  all headers compile -std=c99 -Wall -Wextra -pedantic -Werror"
    grep 'Headers OK' "$log" | sed 's/^/  /'
else
    echo "  [ERR] header compile failed:"
    cat "$log" | sed 's/^/        /'
    step7_result=FAIL
fi
rm -f "$log"

record "header compile" "$step7_result"
echo "  → $step7_result"

# ------------------------------------------------------------------ #
# STEP 8 — Clang clean build                                          #
# ------------------------------------------------------------------ #
sep
echo "STEP 8 — Clang build"

if ! command -v clang >/dev/null 2>&1; then
    echo "  [SKIP] clang not found"
    record "clang build" "SKIP"
    echo "  → SKIP"
else
    step8_result=PASS
    make -C "$ROOT" clean >/dev/null 2>&1 || true
    san_build step8_result "all-clang"  make -C "$ROOT" all-clang
    record "clang build" "$step8_result"
    echo "  → $step8_result"
fi

# ------------------------------------------------------------------ #
# STEP 9 — ASan + UBSan build and test suite                          #
# ------------------------------------------------------------------ #
sep
echo "STEP 9 — ASan + UBSan suite"

if ! command -v clang >/dev/null 2>&1; then
    echo "  [SKIP] clang not found"
    record "asan+ubsan suite" "SKIP"
    echo "  → SKIP"
else
    step9_result=PASS
    ASAN_IMG="/tmp/qa_advfs_asan.img"
    ASAN_CFLAGS="-std=c99 -Wall -Wextra -Werror -Wshadow \
        -Wstrict-prototypes -Wdouble-promotion -Wformat=2 -Wundef \
        -fsanitize=address,undefined -fno-sanitize-recover=all \
        -g -O1 -I${ROOT}/include -D_POSIX_C_SOURCE=200809L"
    ASAN_PAT="AddressSanitizer|UBSan|runtime error"
    rm -f "$ASAN_IMG"

    # Build tools
    make -C "$ROOT" clean >/dev/null 2>&1 || true
    san_build step9_result "san-asan tools"  make -C "$ROOT" san-asan

    # Build test binaries with matching flags
    if [[ "$step9_result" == "PASS" ]]; then
        san_build step9_result "san-asan tests" \
            make -C "$ROOT/tests/unit" CC=clang CFLAGS="$ASAN_CFLAGS" \
                test_mkfs test_layout test_corrupt test_replay
    fi

    # Generate image with sanitizer-built mkfs
    if [[ "$step9_result" == "PASS" ]]; then
        if "$MKFS" -s 64m -b 8192 -d qadom -f default "$ASAN_IMG" >/dev/null 2>&1; then
            echo "  [OK]  mkfs created sanitizer image"
        else
            echo "  [ERR] mkfs failed under ASan"
            step9_result=FAIL
        fi
    fi

    # Run suite
    if [[ "$step9_result" == "PASS" ]]; then
        run_san_suite "$ASAN_IMG" step9_result "$ASAN_PAT"
    fi

    rm -f "$ASAN_IMG"
    record "asan+ubsan suite" "$step9_result"
    echo "  → $step9_result"
fi

# ------------------------------------------------------------------ #
# STEP 10 — LSan build and test suite                                 #
# ------------------------------------------------------------------ #
sep
echo "STEP 10 — LSan suite"

if ! command -v clang >/dev/null 2>&1; then
    echo "  [SKIP] clang not found"
    record "lsan suite" "SKIP"
    echo "  → SKIP"
else
    step10_result=PASS
    LSAN_IMG="/tmp/qa_advfs_lsan.img"
    LSAN_CFLAGS="-std=c99 -Wall -Wextra -Werror -Wshadow \
        -Wstrict-prototypes -Wdouble-promotion -Wformat=2 -Wundef \
        -fsanitize=leak -fno-sanitize-recover=all \
        -g -O1 -I${ROOT}/include -D_POSIX_C_SOURCE=200809L"
    # Failure pattern: LSan only reports "detected memory leaks" when leaks exist.
    # Plain "LeakSanitizer" can appear in no-leak summaries on some platforms;
    # use the specific error phrase so exit-time false positives are not auto-failed.
    # Any detected leaks must be triaged in docs/50_validation/sanitizer_findings.md.
    LSAN_PAT="detected memory leaks"
    rm -f "$LSAN_IMG"

    # Build tools
    make -C "$ROOT" clean >/dev/null 2>&1 || true
    san_build step10_result "san-lsan tools"  make -C "$ROOT" san-lsan

    # Build test binaries with matching flags
    if [[ "$step10_result" == "PASS" ]]; then
        san_build step10_result "san-lsan tests" \
            make -C "$ROOT/tests/unit" CC=clang CFLAGS="$LSAN_CFLAGS" \
                test_mkfs test_layout test_corrupt test_replay
    fi

    # Generate image
    if [[ "$step10_result" == "PASS" ]]; then
        if "$MKFS" -s 64m -b 8192 -d qadom -f default "$LSAN_IMG" >/dev/null 2>&1; then
            echo "  [OK]  mkfs created sanitizer image"
        else
            echo "  [ERR] mkfs failed under LSan"
            step10_result=FAIL
        fi
    fi

    # Run suite
    if [[ "$step10_result" == "PASS" ]]; then
        run_san_suite "$LSAN_IMG" step10_result "$LSAN_PAT"
    fi

    # Advisory note about LSan false positives at process exit
    if [[ "$step10_result" == "FAIL" ]]; then
        echo "  [INFO] If leaks are from test-harness exit paths (allocations freed"
        echo "         by OS at termination), mark them LSAN-FP in"
        echo "         docs/50_validation/sanitizer_findings.md"
    fi

    rm -f "$LSAN_IMG"
    record "lsan suite" "$step10_result"
    echo "  → $step10_result"
fi

# ------------------------------------------------------------------ #
# STEP 11 — TSan (placeholder — no concurrent code yet)               #
# ------------------------------------------------------------------ #
sep
echo "STEP 11 — TSan"
echo "  [SKIP] TSan — no concurrent code (activate at Stage 4 kernel threading)"
record "tsan" "SKIP"
echo "  → SKIP"

# ------------------------------------------------------------------ #
# Summary table                                                        #
# ------------------------------------------------------------------ #
sep
echo ""
echo "┌──────────────────────┬────────┐"
echo "│ Check                │ Result │"
echo "├──────────────────────┼────────┤"
for i in "${!STEP_NAMES[@]}"; do
    name="${STEP_NAMES[$i]}"
    result="${STEP_RESULTS[$i]}"
    case "$result" in
        PASS) result_str="  PASS  " ;;
        SKIP) result_str="  SKIP  " ;;
        *)    result_str="  FAIL  " ;;
    esac
    printf "│ %-20s │%s│\n" "$name" "$result_str"
done
echo "└──────────────────────┴────────┘"
echo ""

if [[ $PASSED -eq $TOTAL ]]; then
    overall="PASS ($PASSED/$TOTAL)"
    echo "Overall: $overall"
    echo "$(date '+%Y-%m-%d %H:%M')  Overall: $overall" > scripts/.qa_last_result
    rm -f "$QA_IMG"
    exit 0
else
    FAILED=$((TOTAL - PASSED))
    overall="FAIL ($FAILED/$TOTAL checks failed)"
    echo "Overall: $overall"
    echo "$(date '+%Y-%m-%d %H:%M')  Overall: $overall" > scripts/.qa_last_result
    rm -f "$QA_IMG"
    exit 1
fi
