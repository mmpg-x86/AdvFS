// SPDX-License-Identifier: GPL-2.0-only
/*
 * The journal of the kernel module in userspace, see README.md. build.sh puts
 * the two files of one commit into the include path, and kernel.h as their
 * advfs_internal.h.
 */
#include "advfs_log.c"
#include "advfs_recovery.c"
