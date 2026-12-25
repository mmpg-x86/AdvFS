#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# helpers.sh — Shared functions for AdvFS Linux kernel module tests
# Source this file from each test_*.sh script.
# shellcheck disable=SC2034

# Ensure sbin dirs are in PATH — modinfo, insmod, losetup live there and
# may not be in a non-root user's default PATH (Debian/Ubuntu).
export PATH="$PATH:/sbin:/usr/sbin"

PASS=0
FAIL=1
SKIP=77
# Repo root = two levels above this file (advfs-linux/tests/).
REPO_ROOT="${REPO_ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}"
MODULE_DIR="$REPO_ROOT/advfs-linux/module"
MODULE_NAME="advfs"
MKFS="$REPO_ROOT/tools/mkfs/mkfs_advfs"
ADVFSDB="$REPO_ROOT/tools/advfsdb/advfsdb"
ADVFSIMG_POPULATE="$REPO_ROOT/tools/advfsimg-populate/advfsimg-populate"
ADVFS_DATA_DIR="${ADVFS_DATA_DIR:-/data-srv/advfs-dev}"
if [ -d "/data-srv" ] && [ -w "/data-srv" ]; then
	mkdir -p "$ADVFS_DATA_DIR/images" "$ADVFS_DATA_DIR/tmp"
	export TMPDIR="$ADVFS_DATA_DIR/tmp"
	TEST_IMG_DIR="$ADVFS_DATA_DIR/images"
else
	TEST_IMG_DIR="/tmp"
fi
MOUNT_POINT="/mnt/advfs-test"
TEST_IMG="$TEST_IMG_DIR/advfs-test-$$.img"
DMESG_BEFORE=""

# Unified sanitizer/bug pattern — matches all known kernel error formats.
# Per review M1 / review H2: includes WARNING, Oops, RIP, general protection.
SANITIZER_PATTERN="BUG:|WARNING:|KASAN:|UBSAN:|LOCKDEP|lockdep|Oops:|Call Trace:|call.trace|RIP:|general.protection|unable.to.handle|null.ptr"

# --- Build and load module ---
build_and_load() {
	echo "Building module..."
	if [ ! -d "$MODULE_DIR" ]; then
		echo "FAIL: module source directory not found: $MODULE_DIR"
		return 1
	fi

	local kdir="/lib/modules/$(uname -r)/build"
	local -a llvm_args=()
	if [ -f "$kdir/.config" ] && grep -q '^CONFIG_CC_IS_CLANG=y' "$kdir/.config"; then
		llvm_args=(LLVM=-19)
	fi
	make -C "$kdir" \
		M="$MODULE_DIR" "${llvm_args[@]}" modules 2>&1 \
		|| { echo "FAIL: module build failed"; return 1; }

	if [ ! -f "$MODULE_DIR/${MODULE_NAME}.ko" ]; then
		echo "FAIL: ${MODULE_NAME}.ko not produced"
		return 1
	fi

	echo "Loading module..."
	sudo insmod "$MODULE_DIR/${MODULE_NAME}.ko" \
		|| { echo "FAIL: insmod failed"; return 1; }

	lsmod | grep "$MODULE_NAME" >/dev/null \
		|| { echo "FAIL: module not in lsmod after insmod"; return 1; }
}

# --- Unload module ---
unload_module() {
	if lsmod | grep "$MODULE_NAME" >/dev/null 2>&1; then
		sudo rmmod "$MODULE_NAME" \
			|| { echo "FAIL: rmmod failed"; return 1; }
	fi
}

# --- Save dmesg position (call at start of test) ---
save_dmesg_pos() {
	DMESG_BEFORE=$(sudo dmesg --raw | wc -l)
}

# --- Get new dmesg lines since save_dmesg_pos ---
get_new_dmesg() {
	sudo dmesg --raw | tail -n +"$((DMESG_BEFORE + 1))"
}

# --- Check dmesg for sanitizer/bug output (MANDATORY at end of every test) ---
check_dmesg() {
	local new_dmesg
	new_dmesg=$(get_new_dmesg)
	if echo "$new_dmesg" | grep -qiE "$SANITIZER_PATTERN"; then
		echo "FAIL: kernel sanitizer/bug output detected:"
		echo "$new_dmesg" | grep -iE "$SANITIZER_PATTERN"
		return 1
	fi
}

# --- Check kmemleak for advfs-related leaks (per review) ---
check_kmemleak() {
	local kmemleak="/sys/kernel/debug/kmemleak"
	if [ -f "$kmemleak" ]; then
		echo scan | sudo tee "$kmemleak" >/dev/null
		local i=0
		while [ $i -lt 10 ]; do
			if ! grep -q "scanning" "$kmemleak" 2>/dev/null; then
				break
			fi
			sleep 0.2
			i=$((i + 1))
		done
		if sudo grep -q "advfs" "$kmemleak" 2>/dev/null; then
			echo "FAIL: kmemleak detected advfs-related leaks:"
			sudo grep -A5 "advfs" "$kmemleak"
			return 1
		fi
	fi
}

# --- Create a minimal test image ---
# Per review H3: removed -b 8192 flag (block size is fixed in ODS at 8K).
create_test_image() {
	local img="${1:-$TEST_IMG}"
	local size="${2:-64m}"

	if [ ! -x "$MKFS" ]; then
		echo "FAIL: mkfs_advfs not found at $MKFS"
		return 1
	fi

	"$MKFS" -F -s "$size" -d testdom -f default "$img" \
		|| { echo "FAIL: mkfs_advfs failed"; return 1; }
}

# --- Create a populated test image (with files and dirs) ---
create_populated_image() {
	local img="${1:-$TEST_IMG}"
	local size="${2:-64m}"

	create_test_image "$img" "$size" || return 1

	if [ -x "$ADVFSIMG_POPULATE" ]; then
		"$ADVFSIMG_POPULATE" "$img" \
			|| { echo "FAIL: advfsimg-populate failed"; return 1; }
	else
		echo "FAIL: advfsimg-populate not found at $ADVFSIMG_POPULATE"
		return 1
	fi
}

# --- Setup loopback device ---
setup_loop() {
	local img="${1:-$TEST_IMG}"
	local loopdev
	loopdev=$(sudo losetup --find --show "$img") \
		|| { echo "FAIL: losetup failed"; return 1; }
	echo "$loopdev"
}

# --- Teardown loopback device ---
teardown_loop() {
	local loopdev="$1"
	if [ -n "$loopdev" ]; then
		sudo losetup -d "$loopdev" 2>/dev/null || true
	fi
}

# --- Standard cleanup (call via trap EXIT) ---
# Per review M5: detach loop devices BEFORE removing images (race fix).
# Per review D3: lazy umount as fallback for stuck mounts.
default_cleanup() {
	sudo umount "$MOUNT_POINT" 2>/dev/null || true
	if mount | grep -q "$MOUNT_POINT"; then
		sudo umount -l "$MOUNT_POINT" 2>/dev/null || true
	fi
	[ -n "${LOOPDEV:-}" ] && sudo losetup -d "$LOOPDEV" 2>/dev/null || true
	[ -n "${SCRATCH_LOOPDEV:-}" ] && sudo losetup -d "$SCRATCH_LOOPDEV" 2>/dev/null || true
	for dev in $(losetup -j "$TEST_IMG" 2>/dev/null | cut -d: -f1); do
		sudo losetup -d "$dev" 2>/dev/null || true
	done
	unload_module 2>/dev/null || true
	rm -f /tmp/advfs-test-*.img /tmp/advfs-scratch-*.img
}

# --- Parse advfsdb ls output into name list (per review C4: centralized) ---
advfsdb_list_names() {
	local img="$1"
	"$ADVFSDB" "$img" ls 2>&1 \
		| grep -oP 'tag=\d+\s+\K\S+' \
		| grep -vE '^\.\.$|^\.$' \
		| sort
}

# --- Parse advfsdb ls output into "tag name" pairs ---
advfsdb_list_tags() {
	local img="$1"
	"$ADVFSDB" "$img" ls 2>&1 \
		| grep -oP 'tag=(\d+)\s+(\S+)' \
		| sed 's/tag=//' \
		| grep -vE '\s+\.\.$|\s+\.$' \
		| sort -t$'\t' -k2
}

# --- Get advfsdb entry count (excluding . and ..) ---
advfsdb_count_entries() {
	local img="$1"
	advfsdb_list_names "$img" | wc -l
}
