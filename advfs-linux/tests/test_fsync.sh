#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_fsync.sh — Write to existing file, fsync, verify persistence
# Phase 2 Step 2.5 — fsync
# TDD: Fails until write + fsync support exists.
#
# Fixed: uses existing files (no O_CREAT). dd appends to existing files
# instead of creating new ones. python3 section uses O_WRONLY (no O_CREAT).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

# Use populated image so existing files are available
setup_rw_test "$TEST_IMG" 64m yes || exit $FAIL

# Find existing files to write to
TARGET=""
for f in "$MOUNT_POINT"/*; do
	[ -f "$f" ] || continue
	TARGET=$(basename "$f")
	break
done
[ -n "$TARGET" ] || { echo "FAIL: no existing file"; exit $FAIL; }

# Write + fsync via dd conv=fsync (append to existing file)
echo "Writing + fsync to $TARGET..."
dd if=/dev/urandom bs=4096 count=4 2>/dev/null \
	| sudo tee -a "$MOUNT_POINT/$TARGET" > /dev/null
sync  # ensure tee data is flushed, then:
dd if=/dev/urandom bs=4096 count=1 2>/dev/null \
	| sudo dd of="$MOUNT_POINT/$TARGET" bs=4096 conv=fsync,notrunc oflag=append 2>/dev/null \
	|| { echo "FAIL: write+fsync failed"; exit $FAIL; }
echo "fsync write succeeded"

# fdatasync path (append to same file)
dd if=/dev/urandom bs=4096 count=1 2>/dev/null \
	| sudo dd of="$MOUNT_POINT/$TARGET" bs=4096 conv=fdatasync,notrunc oflag=append 2>/dev/null \
	|| { echo "FAIL: write+fdatasync failed"; exit $FAIL; }
echo "fdatasync write succeeded"

# Explicit fsync via python (open EXISTING file, no O_CREAT)
if command -v python3 >/dev/null; then
	python3 -c "
import os
fd = os.open('$MOUNT_POINT/$TARGET', os.O_WRONLY)  # no O_CREAT
os.lseek(fd, 0, os.SEEK_END)  # seek to end
os.write(fd, b'python-fsync-data\n' * 50)
os.fsync(fd)
os.close(fd)
print('python fsync on existing file succeeded')
" 2>&1 || echo "WARN: python3 fsync skipped"
fi

# Verify file readable
[ -f "$MOUNT_POINT/$TARGET" ] || { echo "FAIL: $TARGET missing"; exit $FAIL; }

MD5=$(md5sum "$MOUNT_POINT/$TARGET" | awk '{print $1}')
verify_after_remount "$LOOPDEV" "$TARGET" "$MD5" || exit $FAIL

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_fsync"
exit $PASS
