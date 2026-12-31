# SPDX-License-Identifier: GPL-2.0-only
# shellcheck shell=bash
# db-lib.sh -- What tests/vm/db-suites.sh and db-cuts.sh share. Sourced in the VM.
# FS is v4, v5, t64, ext4 or xfs. The first three are AdvFS. t64 is the layout of Tru64
# UNIX, on volumes that mkfs_advfs has made.

make_fs() { # device
	case $FS in
	v4) mkfs_advfs -F -s "$(($(blockdev --getsize64 "$1") >> 20))m" -d db -f default "$1" ;;
	v5) mkfs_advfs -F -x v5 "$1" ;;
	t64) mkfs_advfs -F -T -l 64m "$1" ;;
	ext4) mkfs.ext4 -q -F "$1" ;;
	xfs) mkfs.xfs -q -f "$1" ;;
	esac
}
mount_fs() { # device, folder
	mkdir -p "$2"
	case $FS in
	v4) mount -t advfs "$1" "$2" ;;
	v5) mount -t advfs -o experimental "$1" "$2" ;;
	t64) mount -t advfs -o tru64_write "$1" "$2" ;;
	*) mount -t "$FS" "$1" "$2" ;;
	esac
}
check_fs() { # device
	case $FS in
	v[45]) fsck_advfs -n --strict "$1" ;;
	t64) fsck_advfs -n --strict "$1" && python3 /images/check.py "$1" ;;
	ext4) e2fsck -fn "$1" ;;
	xfs) ! command -v xfs_repair >/dev/null || xfs_repair -n "$1" ;;
	esac
}
export PATH=$PATH:/images
unpack() { # archive, folder
	dd if="/images/$1.tar.zst" bs=4M status=none | zstd -dc | tar -xf - -C "$2"
}
# The databases refuse to run as root
as_user() {
	setpriv --reuid 2000 --regid 2000 --clear-groups env HOME=/home/fsgqa USER=fsgqa LC_ALL=C "$@"
}
