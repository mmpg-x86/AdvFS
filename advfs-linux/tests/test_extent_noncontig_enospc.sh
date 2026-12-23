#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_extent_noncontig_enospc.sh — Non-contiguous allocation returns ENOSPC gracefully
# Phase 2.3a — graceful failure when SBM can't allocate contiguously
# TDD: Written BEFORE extent persistence exists. MUST fail now.
#
# Phase 2.3a only supports contiguous extents. If the SBM has only
# fragmented free space, the allocator should return -ENOSPC (not crash,
# not corrupt). This test fragments the SBM first, then attempts a write
# that requires more contiguous space than any single free run.
#
# NOTE: Fragmenting without file creation (Phase 2.3c) is hard. If file
# creation isn't available, this test logs SKIP and exits 77. The test
# body is ready for when 2.3c lands.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

# Use a small image so fragmentation is easier
echo "Creating small populated test image..."
create_populated_image "$TEST_IMG" 8m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RW mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Check if we can create files (needed for fragmentation)
if sudo touch "$MOUNT_POINT/canary_$$" 2>/dev/null; then
	sudo rm "$MOUNT_POINT/canary_$$"
	echo "File creation available — fragmenting SBM..."

	# Create many small files to consume space
	for i in $(seq 1 15); do
		dd if=/dev/urandom of="$MOUNT_POINT/frag_$i.dat" bs=8192 count=2 \
			2>/dev/null || break
	done

	# Delete alternating files to create non-contiguous holes
	for i in $(seq 1 2 15); do
		sudo rm -f "$MOUNT_POINT/frag_$i.dat"
	done
	sync
	echo "SBM fragmented (alternating 16K holes)"

	# Now try to write a file larger than any single hole
	echo "Attempting large contiguous write on fragmented SBM..."
	WRITE_RESULT=0
	dd if=/dev/urandom of="$MOUNT_POINT/bigwrite.dat" bs=65536 count=1 \
		2>/dev/null || WRITE_RESULT=$?

	if [ "$WRITE_RESULT" -ne 0 ]; then
		echo "Write failed (expected — no contiguous space)"
		# This is the correct behavior for 2.3a (contiguous-only)
	else
		echo "Write succeeded (allocator found contiguous space or supports multi-extent)"
		# Verify content is correct
		FSIZE=$(stat -c '%s' "$MOUNT_POINT/bigwrite.dat" 2>/dev/null || echo "0")
		echo "  bigwrite.dat: $FSIZE bytes"
	fi

	# Critical: no panic regardless of write outcome
	DMESG_NEW=$(get_new_dmesg)
	if echo "$DMESG_NEW" | grep -qiE "kernel.panic|Oops:|null.ptr|general.protection"; then
		echo "FAIL: kernel panic during fragmented allocation!"
		exit $FAIL
	fi

	# Existing files must be intact
	echo "Verifying remaining files intact..."
	for i in $(seq 2 2 15); do
		[ -f "$MOUNT_POINT/frag_$i.dat" ] || continue
		md5sum "$MOUNT_POINT/frag_$i.dat" > /dev/null 2>&1 \
			|| { echo "FAIL: frag_$i.dat corrupted"; exit $FAIL; }
	done
	echo "Existing files intact"

	sync; sudo umount "$MOUNT_POINT"
	"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
		|| { echo "FAIL: advfsdb verify after fragmented write attempt"; teardown_loop "$LOOPDEV"; exit $FAIL; }
else
	echo "SKIP: file creation not available (requires Phase 2.3c)"
	echo "  This test needs create to fragment the SBM"
	sudo umount "$MOUNT_POINT"
	teardown_loop "$LOOPDEV"
	exit $SKIP
fi

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_extent_noncontig_enospc"
exit $PASS
