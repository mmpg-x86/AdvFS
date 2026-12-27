/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Functions of the Tru64 UNIX kernel that HP's recovery has a call for.  With
 * one thread, no cluster and nothing written to the log, those of the first
 * list have nothing to do, and those of the second are never called.
 */
#include <stdio.h>
#include <stdlib.h>

#define NOTHING(f) long f(void) { return 0; }
#define NEVER(f) long f(void) { never(#f); return 0; }

static void
never(const char *name)
{
	fprintf(stderr, "recover: HP's code needs %s()\n", name);
	exit(2);
}

NOTHING(CFS_IN_DAEMON)
NOTHING(_cond_broadcast)
NOTHING(_cond_signal)
NOTHING(_lk_set_state)
NOTHING(_lk_signal)
NOTHING(bs_logpage_dirty)
NOTHING(clu_is_ready)
NOTHING(current_thread)
NOTHING(cv_init)
NOTHING(lock_done)
NOTHING(lock_read)
NOTHING(lock_setup)
NOTHING(lock_terminate)
NOTHING(lock_write)
NOTHING(mutex_init3)
NOTHING(simple_lock)
NOTHING(simple_unlock)
NOTHING(thread_wakeup)

long lock_try_write(void) { return 1; }
long SLOCK_HOLDER(void) { return 1; }

NEVER(CC_GETPFSMP_BLOCK)
NEVER(PA_TO_MID)
NEVER(TIME_READ)
NEVER(UNMOUNT_READ_UNLOCK)
NEVER(UNMOUNT_TRY_READ)
NEVER(_cond_wait)
NEVER(aprintf)
NEVER(assert_wait)
NEVER(bfflush)
NEVER(bfflush_sync)
NEVER(bfs_dealloc)
NEVER(bmtr_assign)
NEVER(bmtr_find)
NEVER(bmtr_get_rec_n_lk)
NEVER(bmtr_put_rec_n_unlk)
NEVER(bs_add_stg)
NEVER(bs_bfs_get_set_id)
NEVER(bs_invalidate_rsvd_access_struct)
NEVER(bs_logflush_start)
NEVER(bs_pinblock)
NEVER(bs_pinblock_sync)
NEVER(bs_pinpg)
NEVER(bs_pinpg_ftx)
NEVER(bs_reclaim_cfs_rsvd_vn)
NEVER(current_processor)
NEVER(getvfs)
NEVER(ms_printf)
NEVER(rbf_add_stg)
NEVER(ss_put_rec)
NEVER(thread_block)
NEVER(timeout)
NEVER(trace_hdr)
NEVER(vd_dec_refcnt)
NEVER(vd_htop_already_valid)
NEVER(vtop)
