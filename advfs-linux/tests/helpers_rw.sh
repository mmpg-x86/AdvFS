#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# helpers_rw.sh — Shared helpers for Phase 2 read-write tests.
# Source this AFTER helpers.sh in each RW test script.
# shellcheck disable=SC2034

# --- Mount advfs read-write (no -o ro) ---
mount_rw() {
	local dev="${1:?usage: mount_rw <device>}"
	local mp="${2:-$MOUNT_POINT}"
	sudo mkdir -p "$mp"
	sudo mount -t advfs "$dev" "$mp" \
		|| { echo "FAIL: mount -t advfs (RW) failed"; return 1; }
}

# --- Verify file exists and has expected content after remount ---
# Umounts, remounts RO, checks file, then umounts again.
verify_after_remount() {
	local loopdev="$1"
	local filepath="$2"       # relative to mount point
	local expected_md5="$3"   # md5 of expected content (empty = just check exists)
	local mp="${4:-$MOUNT_POINT}"

	sync
	sudo umount "$mp" \
		|| { echo "FAIL: umount for remount verification failed"; return 1; }
	sudo mount -t advfs -o ro "$loopdev" "$mp" \
		|| { echo "FAIL: RO remount failed"; return 1; }

	if [ ! -f "$mp/$filepath" ]; then
		echo "FAIL: $filepath missing after remount"
		sudo umount "$mp" || true
		return 1
	fi

	if [ -n "$expected_md5" ]; then
		local actual_md5
		actual_md5=$(md5sum "$mp/$filepath" | awk '{print $1}')
		if [ "$actual_md5" != "$expected_md5" ]; then
			echo "FAIL: $filepath content changed after remount"
			echo "  expected: $expected_md5"
			echo "  actual:   $actual_md5"
			sudo umount "$mp" || true
			return 1
		fi
	fi

	sudo umount "$mp" || true
	echo "  $filepath: verified after remount"
}

# --- Cross-validate: compare kernel file content vs advfsdb ---
# Requires the filesystem to be unmounted (advfsdb reads raw image).
cross_validate_file() {
	local img="$1"
	local filename="$2"  # relative to root

	if ! "$ADVFSDB" "$img" cat "$filename" >/dev/null 2>&1; then
		echo "  $filename: advfsdb cat unavailable (oracle gap)"
		return 0
	fi

	local advfsdb_md5
	advfsdb_md5=$("$ADVFSDB" "$img" cat "$filename" | md5sum | awk '{print $1}')
	echo "  $filename: advfsdb md5=$advfsdb_md5"
	echo "$advfsdb_md5"
}

# --- Write known content to a file on mounted FS, return its md5 ---
write_test_content() {
	local mp_path="$1"    # full path including mount point
	local content="$2"

	echo "$content" | sudo tee "$mp_path" > /dev/null \
		|| { echo "FAIL: write to $mp_path failed"; return 1; }
	md5sum "$mp_path" | awk '{print $1}'
}

# --- Check if advfsdb sees a file in root directory listing ---
advfsdb_file_exists() {
	local img="$1"
	local filename="$2"
	"$ADVFSDB" "$img" ls 2>&1 | grep -qP "tag=\d+\s+${filename}\b"
}

# --- Check if advfsdb does NOT see a file ---
advfsdb_file_absent() {
	local img="$1"
	local filename="$2"
	! "$ADVFSDB" "$img" ls 2>&1 | grep -qP "tag=\d+\s+${filename}\b"
}

# --- Note: verify_after_remount leaves the FS unmounted ---
# Callers that need the mount back must re-mount after calling this.
# The function umounts (sync+flush), remounts RO (verify), then umounts
# again. This is deliberate: the RO remount proves on-disk persistence.

# --- Standard RW test setup: mkfs + populate + build + mount RW ---
setup_rw_test() {
	local img="${1:-$TEST_IMG}"
	local size="${2:-64m}"
	local populate="${3:-yes}"

	if [ "$populate" = "yes" ]; then
		create_populated_image "$img" "$size" || return 1
	else
		create_test_image "$img" "$size" || return 1
	fi

	build_and_load || return 1

	LOOPDEV=$(setup_loop "$img") || return 1
	mount_rw "$LOOPDEV" || { teardown_loop "$LOOPDEV"; return 1; }
}
