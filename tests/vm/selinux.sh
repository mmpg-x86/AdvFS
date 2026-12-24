#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# New files get the label that the SELinux policy has for them, before they have
# a name. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/selinux.sh
# Needs checkpolicy and a kernel with SELinux.
# kernel parameters: security=selinux enforcing=0
set -u
DEV=/dev/vda M=/mnt/test
fails=0
fail() { echo "FAIL: $*"; fails=$((fails + 1)); }

command -v checkpolicy >/dev/null || { echo "no checkpolicy"; exit 1; }
mount -t selinuxfs none /sys/fs/selinux || { echo "no SELinux"; exit 1; }

# The smallest policy that labels files: everything is allowed
cat > /tmp/policy.conf <<'P'
class process
class file
class dir
class lnk_file
class chr_file
class fifo_file
sid kernel
sid security
sid unlabeled
class process { transition dyntransition }
class file { read }
class dir { read }
class lnk_file { read }
class chr_file { read }
class fifo_file { read }
type base_t;
type new_file_t;
type new_dir_t;
type new_link_t;
type new_node_t;
type special_t;
role base_r;
role base_r types base_t;
type_transition base_t base_t:file new_file_t;
type_transition base_t base_t:file special_t "special";
type_transition base_t base_t:dir new_dir_t;
type_transition base_t base_t:lnk_file new_link_t;
type_transition base_t base_t:chr_file new_node_t;
type_transition base_t base_t:fifo_file new_node_t;
allow base_t base_t:file read;
user user_u roles { base_r };
sid kernel user_u:base_r:base_t
sid security user_u:base_r:base_t
sid unlabeled user_u:base_r:base_t
fs_use_xattr advfs user_u:base_r:base_t;
P
checkpolicy -U allow -o /tmp/policy /tmp/policy.conf || exit 1
python3 -c 'open("/sys/fs/selinux/load", "wb", 0).write(open("/tmp/policy", "rb").read())' || exit 1

FORCE=
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && FORCE=-F
/opt/advfs/mkfs_advfs $FORCE -s 256m -d selinux -f default $DEV >/dev/null || exit 1
mount -t advfs $DEV $M || exit 1

label() { # file, type
	local have
	have=$(getfattr -h --only-values -n security.selinux "$1" | tr -d '\0')
	[[ $have == *:"$2" ]] || fail "$1 has the label '$have', not $2"
}
check() {
	label $M/file new_file_t
	label $M/special special_t
	label $M/dir new_dir_t
	label $M/link new_link_t
	label $M/fifo new_node_t
	label $M/char new_node_t
	label $M/acl/file new_file_t
	label $M/tmp new_file_t
	getfacl -cp $M/acl/file | grep -q "^user:1234:r" || fail "no ACL"
}

: > $M/file
: > $M/special
mkdir $M/dir
ln -s target $M/link
mkfifo $M/fifo
mknod $M/char c 1 3
# In a directory with the type of its parent, and with ACLs
mkdir $M/acl
setfattr -n security.selinux -v user_u:object_r:base_t $M/acl
setfacl -d -m u:1234:r $M/acl
: > $M/acl/file
python3 - $M <<'PY'
import ctypes, os, sys
fd = os.open(sys.argv[1], os.O_TMPFILE | os.O_RDWR)
assert ctypes.CDLL(None).linkat(-100, b"/proc/self/fd/%d" % fd, -100,
    (sys.argv[1] + "/tmp").encode(), 0x400) == 0
PY
check

# From the log, and once more from disk
/xfstests/src/godown -f $M
umount $M
mount -t advfs $DEV $M || exit 1
check
umount $M
/opt/advfs/fsck_advfs -n $DEV || fail "fsck"
echo "$fails failures"
[ $fails = 0 ]
