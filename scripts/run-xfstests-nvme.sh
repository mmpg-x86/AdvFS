#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# run-xfstests-nvme.sh -- Bare-metal xfstests runner on serial-pinned Samsung NVMe drives.
#
# Uses GPT PARTLABELs on the dedicated 4x Samsung PM9A3 drives so OS disks
# (nvme3n1 / nvme5n1) can never be touched even if NVMe numbers shift across reboots.
#
# Usage:
#   scripts/run-xfstests-nvme.sh [xfstests ./check args...]
#   e.g.: scripts/run-xfstests-nvme.sh -g quick
#         scripts/run-xfstests-nvme.sh generic/001 generic/006 generic/013
set -euo pipefail

ROOT=$(git rev-parse --show-toplevel)
DATA_DIR="${ADVFS_DATA_DIR:-/data-srv/advfs-dev}"
mkdir -p "$DATA_DIR/results" "$DATA_DIR/tmp"
XFSTESTS_DIR="${XFSTESTS_DIR:-$DATA_DIR/xfstests}"
TEST_DEV="${TEST_DEV:-/dev/disk/by-partlabel/advfs-xfs-test}"
SCRATCH_DEV="${SCRATCH_DEV:-/dev/disk/by-partlabel/advfs-xfs-scratch}"
TEST_DIR="${TEST_DIR:-/mnt/advfs-test}"
SCRATCH_MNT="${SCRATCH_MNT:-/mnt/advfs-scratch}"
DRIVES="${ADVFS_TEST_DRIVES:-$DATA_DIR/test-drives}"
EXCLUDE_FILE="$ROOT/advfs-linux/tests/xfstests-exclude.txt"
KREL=$(uname -r)
KDIR="${KDIR:-/lib/modules/$KREL/build}"

die() { echo "run-xfstests-nvme: $*" >&2; exit 2; }

[ -x "$XFSTESTS_DIR/check" ] || die "xfstests not found at $XFSTESTS_DIR"
[ -b "$TEST_DEV" ] || die "TEST_DEV missing: $TEST_DEV"
[ -b "$SCRATCH_DEV" ] || die "SCRATCH_DEV missing: $SCRATCH_DEV"
[ -d "$KDIR" ] || die "kernel build dir missing for running kernel $KREL: $KDIR"

# Safety guard: refuse if either device shares a parent disk with /
ROOT_DEV=$(findmnt -no SOURCE /)
ROOT_PK=$(lsblk -no PKNAME "$ROOT_DEV" 2>/dev/null || true)
for d in "$TEST_DEV" "$SCRATCH_DEV"; do
	real=$(readlink -f "$d")
	pk=$(lsblk -no PKNAME "$real" 2>/dev/null || true)
	if [ -n "$ROOT_PK" ] && [ "$pk" = "$ROOT_PK" ]; then
		die "SAFETY ABORT: $d ($real) is on the OS root disk ($ROOT_PK)!"
	fi
done

# The disks below a file system or a partition, by kernel name
disks_of() {
	lsblk -snro NAME,TYPE "$1" | awk '$2 == "disk" { print $1 }'
}

# Format a partition of a test drive.  -F replaces whatever is there, so look
# at the drive again right before: its serial number has to be in DRIVES, and
# neither / nor the data directory may be on it.
format() {
	local real disk serial fs other
	real=$(readlink -f "$1")
	disk=$(disks_of "$real")
	[ -n "$disk" ] && [ "$(wc -w <<<"$disk")" = 1 ] ||
		die "SAFETY ABORT: cannot tell which drive $1 is on"
	serial=$(lsblk -dnro SERIAL "/dev/$disk")
	[ -n "$serial" ] && grep -qxF -- "$serial" "$DRIVES" ||
		die "SAFETY ABORT: drive $disk (serial '$serial') of $1 is not in $DRIVES"
	for fs in / "$DATA_DIR"; do
		other=$(disks_of "$(findmnt -nvo SOURCE -T "$fs")")
		[ -n "$other" ] || die "SAFETY ABORT: cannot tell which drive holds $fs"
		if grep -qxF -- "$disk" <<<"$other"; then
			die "SAFETY ABORT: $1 is on the drive that holds $fs"
		fi
	done
	sudo /usr/local/bin/mkfs.advfs -F "$real"
}
[ -r "$DRIVES" ] || die "list the serial numbers of the test drives in $DRIVES, one on each line"

# Auto-detect whether running kernel was built with LLVM/Clang
MAKE_EXTRA=()
if [ -f "$KDIR/.config" ] && grep -q '^CONFIG_CC_IS_CLANG=y' "$KDIR/.config"; then
	MAKE_EXTRA+=(LLVM=-19)
fi

echo "=== Building advfs.ko for $KREL (${MAKE_EXTRA[*]:-GCC}) ==="
make -C "$KDIR" M="$ROOT/advfs-linux/module" "${MAKE_EXTRA[@]}" clean >/dev/null
make -C "$KDIR" M="$ROOT/advfs-linux/module" "${MAKE_EXTRA[@]}" -j"$(nproc)" modules

# shellcheck disable=SC2317
cleanup() {
	sudo umount "$TEST_DIR" 2>/dev/null || true
	sudo umount "$SCRATCH_MNT" 2>/dev/null || true
	sudo rmmod advfs 2>/dev/null || true
}
trap cleanup EXIT

sudo umount "$TEST_DIR" 2>/dev/null || true
sudo umount "$SCRATCH_MNT" 2>/dev/null || true
sudo rmmod advfs 2>/dev/null || true
sudo insmod "$ROOT/advfs-linux/module/advfs.ko"
sudo mkdir -p "$TEST_DIR" "$SCRATCH_MNT"

echo "=== Formatting Samsung NVMe TEST_DEV and SCRATCH_DEV ==="
format "$TEST_DEV"
format "$SCRATCH_DEV"

EXCLUDE_ARGS=()
if [ -f "$EXCLUDE_FILE" ]; then
	RUNTIME_EXCLUDE=$(mktemp "$DATA_DIR/tmp/advfs-xfs-excl.XXXXXX")
	grep -v '^[[:space:]]*#' "$EXCLUDE_FILE" | grep -v '^[[:space:]]*$' > "$RUNTIME_EXCLUDE" || true
	if [ -s "$RUNTIME_EXCLUDE" ]; then
		EXCLUDE_ARGS=(-X "$RUNTIME_EXCLUDE")
	fi
fi

DMESG_BEFORE=$(sudo dmesg --raw | wc -l)
RESULTS_DIR="$DATA_DIR/results/xfstests-nvme-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$RESULTS_DIR"

if [ $# -eq 0 ]; then
	set -- -g quick
fi

echo "=== Running xfstests ($*) on Samsung NVMe ==="
XRC=0
(
	cd "$XFSTESTS_DIR"
	sudo -E FSTYP=advfs TEST_DEV="$TEST_DEV" TEST_DIR="$TEST_DIR" \
		SCRATCH_DEV="$SCRATCH_DEV" SCRATCH_MNT="$SCRATCH_MNT" MKFS_OPTIONS=-F \
		RESULT_BASE="$RESULTS_DIR" \
		./check "$@" "${EXCLUDE_ARGS[@]}" 2>&1 | tee "$RESULTS_DIR/output.log"
) || XRC=$?

SAN_PAT="BUG:|WARNING:|KASAN:|UBSAN:|Oops:|Call Trace:|possible circular locking|inconsistent lock state|general protection|unable to handle|null-ptr-deref"
DMESG_NEW=$(sudo dmesg --raw | tail -n +"$((DMESG_BEFORE + 1))")
if echo "$DMESG_NEW" | grep -qE "$SAN_PAT"; then
	echo "FAIL: kernel sanitizer/bug output detected in dmesg:" >&2
	echo "$DMESG_NEW" | grep -E "$SAN_PAT" | head -n 40 >&2
	exit 1
fi

echo "Results saved in $RESULTS_DIR/output.log"
exit "$XRC"
