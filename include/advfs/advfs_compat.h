/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_compat.h -- kernel/userspace compatibility shim.
 *
 * Every .c and .h in lib/advfs/ includes this instead of <stdint.h>,
 * <stddef.h>, <stdbool.h>, or <string.h> directly.
 *
 * Build with -DADVFS_KERNEL when compiling as part of a kernel module.
 * Userspace builds do NOT define ADVFS_KERNEL and get standard C headers.
 */

#ifndef _ADVFS_COMPAT_H_
#define _ADVFS_COMPAT_H_

#ifdef ADVFS_KERNEL

/* Linux kernel headers */
#include <linux/types.h>
#include <linux/stddef.h>
#include <linux/string.h>
#include <linux/kernel.h>

#else /* userspace */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#endif /* ADVFS_KERNEL */

/*
 * ADVFS_STATIC_ASSERT -- compile-time assertion.
 *
 * Kernel: _Static_assert (supported by all kernel-capable compilers).
 * Userspace: negative-size array trick (C99 compatible).
 */
#ifdef ADVFS_KERNEL
#define ADVFS_STATIC_ASSERT(cond, name) \
	_Static_assert((cond), #name)
#else
#define ADVFS_STATIC_ASSERT(cond, name) \
	typedef char advfs_sa_##name[((cond) ? 1 : -1)]
#endif

#endif /* _ADVFS_COMPAT_H_ */
