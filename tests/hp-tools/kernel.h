/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What HP's recovery needs from the headers of the Tru64 UNIX kernel.  It is
 * included before everything else.
 */
#ifndef KERNEL_H
#define KERNEL_H
#include "tru64.h"

typedef struct {
	int l;
} simple_lock_data_t, udecl_simple_lock_data_t;
typedef struct {
	void *dh_links[2];
	unsigned long dh_key;
} dyn_hashlinks_w_keyT;
typedef void *thread_t, *task_t, *vm_policy_t, *vm_page_t;
typedef unsigned long vm_offset_t, vm_size_t;

enum vtype { VNON, VREG, VDIR, VBLK, VCHR, VLNK, VSOCK, VFIFO, VBAD };
struct vnode {
	enum vtype v_type;
	struct mount *v_mount;
	char v_data[8];
};
struct mount {
	int m_flag;
	struct mount *m_nxt;
	void *m_info;
	struct statfs m_stat;
};

#define M_WAITOK 0
#define ESUCCESS 0
#undef HZ
#define hz 100
#define decl_simple_lock_info(c, n) extern int decl_unused;
#define ADVFtxMutex_lockinfo 0
#define NFS_SERVER_TSD 0
#define CURRENT_UC() ((struct { long ubc_maxpages; } *)&fake_uc)
extern long fake_uc;
#endif
