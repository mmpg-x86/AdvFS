#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# dev-pipeline.sh -- Automated AdvFS Linux development & verification pipeline.
#
# Runs:
#   1. Userspace dual build (GCC 14 + Clang 19 + ASan/UBSan + LSan + unit tests + shellcheck)
#   2. Linux kernel module dual build (GCC 14 + sparse, LLVM 19 / ld.lld)
#   3. QEMU smoke test on BOTH GCC and LLVM debug kernels (KVM if available)
#   4. Cross-model C-only Sashiko code review (Codex GPT-6.2, see sashiko-review.sh)
#   5. Bare-metal Samsung NVMe xfstests (if booted on a 7.1+ AdvFS debug kernel)
#
# Usage:
#   scripts/dev-pipeline.sh [options]
#     --rev <commit|a..b>   Commit or range for Sashiko review (default: HEAD)
#     --skip-userspace      Skip Stage 1
#     --skip-kernel         Skip Stage 2 (and 3, which needs its modules)
#     --skip-smoke          Skip Stage 3 (QEMU smoke)
#     --skip-sashiko        Skip Stage 4 (Sashiko review)
#     --run-xfstests [args] Run Stage 5 bare-metal NVMe xfstests (optional args)
set -euo pipefail

export PATH="$HOME/.cargo/bin:$HOME/.local/bin:$PATH"

ROOT=$(git rev-parse --show-toplevel)
cd "$ROOT"

DATA_DIR="${ADVFS_DATA_DIR:-/data-srv/advfs-dev}"
mkdir -p "$DATA_DIR/tmp" "$DATA_DIR/results"
export TMPDIR="$DATA_DIR/tmp"

# mainline is what the module is developed against; ADVFS_KERNEL=7.1.8 is the
# release to compare with
KERNEL="${ADVFS_KERNEL:-mainline}"
KDIR_GCC="${KDIR_GCC:-$DATA_DIR/kernels/build-$KERNEL-advfs-gcc-debug}"
KDIR_LLVM="${KDIR_LLVM:-$DATA_DIR/kernels/build-$KERNEL-advfs-llvm-debug}"
LLVM_VER="${LLVM_VER:--19}"

REV="HEAD"
SKIP_USER=0
SKIP_KERN=0
SKIP_SMOKE=0
SKIP_SASHIKO=0
RUN_XFSTESTS=0
XFSTESTS_ARGS=()

while [ $# -gt 0 ]; do
	case "$1" in
	--rev)            REV="$2"; shift 2 ;;
	--skip-userspace) SKIP_USER=1; shift ;;
	--skip-kernel)    SKIP_KERN=1; SKIP_SMOKE=1; shift ;;
	--skip-smoke)     SKIP_SMOKE=1; shift ;;
	--skip-sashiko)   SKIP_SASHIKO=1; shift ;;
	--run-xfstests)   RUN_XFSTESTS=1; shift; XFSTESTS_ARGS=("$@"); break ;;
	-h|--help)        sed -n '2,22p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
	*) echo "dev-pipeline: unknown option: $1" >&2; exit 2 ;;
	esac
done

STAGE_DIR=$(mktemp -d "$DATA_DIR/tmp/pipeline.XXXXXX")
trap 'rm -rf "$STAGE_DIR"' EXIT

banner() { printf '\n========== %s ==========\n' "$1"; }

# ---- Stage 1: Userspace dual build + sanitizers + unit tests ----
if [ "$SKIP_USER" -eq 0 ]; then
	banner "Stage 1: Userspace Dual Build (GCC 14 + Clang 19 + ASan/LSan + Tests)"
	make clean >/dev/null
	make check-headers
	make all-gcc
	make test
	make qa
	make clean >/dev/null
	make all-gcc >/dev/null
	if command -v shellcheck >/dev/null 2>&1; then
		shellcheck -x scripts/sashiko-review.sh scripts/qemu-smoke.sh \
			scripts/run-xfstests-nvme.sh scripts/dev-pipeline.sh \
			scripts/qemu-xfstests.sh scripts/configure-debug-kernel.sh
	fi
fi

# ---- Stage 2: Kernel module dual build (GCC + LLVM) ----
KO_GCC="$STAGE_DIR/advfs-gcc.ko"
KO_LLVM="$STAGE_DIR/advfs-llvm.ko"

if [ "$SKIP_KERN" -eq 0 ]; then
	banner "Stage 2a: Kernel Module Build — GCC 14 (+ sparse)"
	[ -d "$KDIR_GCC" ] || { echo "FAIL: missing KDIR_GCC=$KDIR_GCC" >&2; exit 1; }
	make -C "$KDIR_GCC" M="$ROOT/advfs-linux/module" clean >/dev/null
	make -C "$KDIR_GCC" M="$ROOT/advfs-linux/module" -j"$(nproc)" modules
	cp "$ROOT/advfs-linux/module/advfs.ko" "$KO_GCC"
	if command -v sparse >/dev/null 2>&1; then
		echo "--- sparse static analysis (advisory) ---"
		make -C "$KDIR_GCC" M="$ROOT/advfs-linux/module" C=2 -j"$(nproc)" modules 2>&1 | head -n 60 || true
	fi
	make -C "$KDIR_GCC" M="$ROOT/advfs-linux/module" clean >/dev/null

	banner "Stage 2b: Kernel Module Build — LLVM/Clang 19 (LLVM=$LLVM_VER)"
	[ -d "$KDIR_LLVM" ] || { echo "FAIL: missing KDIR_LLVM=$KDIR_LLVM" >&2; exit 1; }
	make -C "$KDIR_LLVM" M="$ROOT/advfs-linux/module" LLVM="$LLVM_VER" clean >/dev/null
	make -C "$KDIR_LLVM" M="$ROOT/advfs-linux/module" LLVM="$LLVM_VER" -j"$(nproc)" modules
	cp "$ROOT/advfs-linux/module/advfs.ko" "$KO_LLVM"
	make -C "$KDIR_LLVM" M="$ROOT/advfs-linux/module" LLVM="$LLVM_VER" clean >/dev/null

	# Restore userspace lib objects so advfs-linux build never leaves kernel .o in lib/advfs/
	make -C "$ROOT/lib/advfs" clean >/dev/null
	make all-gcc >/dev/null
fi

# ---- Stage 3: QEMU smoke gate (GCC + LLVM debug kernels) ----
if [ "$SKIP_SMOKE" -eq 0 ]; then
	banner "Stage 3a: QEMU Smoke Gate — GCC $KERNEL Debug Kernel"
	[ -f "$KO_GCC" ] || { echo "FAIL: KO_GCC missing" >&2; exit 1; }
	scripts/qemu-smoke.sh "$KDIR_GCC/arch/x86/boot/bzImage" "$KO_GCC"

	banner "Stage 3b: QEMU Smoke Gate — LLVM $KERNEL Debug Kernel"
	[ -f "$KO_LLVM" ] || { echo "FAIL: KO_LLVM missing" >&2; exit 1; }
	scripts/qemu-smoke.sh "$KDIR_LLVM/arch/x86/boot/bzImage" "$KO_LLVM"
fi

# ---- Stage 4: Cross-model C-only Sashiko review ----
if [ "$SKIP_SASHIKO" -eq 0 ]; then
	banner "Stage 4: Sashiko C Code Review (models=${SASHIKO_MODELS:-codex}, dev=${SASHIKO_DEV_MODEL:-claude})"
	scripts/sashiko-review.sh "$REV"
	if [[ "$REV" == *..* ]]; then
		scripts/sashiko-review.sh --check "$REV"
	else
		scripts/sashiko-review.sh --check "${REV}~1..${REV}"
	fi
fi

# ---- Stage 5: Bare-metal Samsung NVMe xfstests ----
if [ "$RUN_XFSTESTS" -eq 1 ]; then
	banner "Stage 5: Bare-Metal Samsung NVMe xfstests"
	if [ ${#XFSTESTS_ARGS[@]} -gt 0 ]; then
		scripts/run-xfstests-nvme.sh "${XFSTESTS_ARGS[@]}"
	else
		scripts/run-xfstests-nvme.sh -g quick
	fi
fi

banner "PIPELINE COMPLETE — ALL ENABLED STAGES PASSED"
