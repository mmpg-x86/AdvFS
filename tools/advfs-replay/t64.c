/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * t64.c -- the log of a domain made by Tru64 UNIX: show it, and what a recovery
 * would change.  Nothing is written.
 *
 * The library reads the log as fsck_advfs does, and tells here what it finds.
 */

#include <stdio.h>
#include <string.h>

#include "advfs/advfs_errno.h"
#include "advfs/ods_tru64.h"
#include "replay.h"

/* Who wrote a record.  was: ftxAgentIdT, FTA_* in ftx_agents.h */
static const char *const agent_name[] = {
	"null", "bs_bfs_create_v1", "bs_bfs_unlink_clone_v1",
	"bs_bfs_del_list_remove_v1", "bs_bfs_clone_v1", "bs_bmt_put_rec_v1",
	"bs_bmt_free_mcell_v1", "bs_bmt_alloc_mcell_v1",
	"bs_bmt_alloc_link_mcell_v1", "bs_bmt_link_mcells_v1",
	"bs_bmt_unlink_mcells_v1", "bs_bf_create_v1", "bs_cre_mcell_v1",
	"bs_del_delete_v1", "bs_del_deferred_v1", "bs_bmt_free_bf_mcells_v1",
	"bs_xtnt_upd_mcell_cnt_v1", "bs_xtnt_upd_rec_v1", "bs_xtnt_cre_rec",
	"bs_xtnt_cre_xtra_rec_v1", "bs_xtnt_cre_shadow_rec_v1",
	"bs_xtnt_insert_chain_v1", "bs_xtnt_remove_chain_v1",
	"bs_xtnt_zero_map_v1", "bs_mig_migrate_v1", "bs_mig_alloc_v1",
	"bs_mig_cnt_v1", "bs_mig_insert_head_v1", "bs_mig_remove_head_v1",
	"bs_mig_remove_middle_v1", "bs_mig_alloc_link_v1", "bs_sha_shadow_v1",
	"bs_sha_bitfile_type_v1", "bs_sbm_alloc_bits_v1", "bs_stg_add_v1",
	"bs_stg_remove_v1", "bs_sbm_dealloc_bits_v1", "bs_stg_copy_v1",
	"bs_str_stripe_v1", "bs_str_upd_xtnt_rec_v1", "bs_tag_write_v1",
	"bs_tag_extend_tagdir_v1", "bs_tag_patch_freelist_v1", "fs_remove_v1",
	"fs_update_v1", "fs_create_v1", "fs_insert_v1", "fs_link_v1",
	"fs_rename_v1", "fs_dquot_sync_v1", "ter_cre_ter_null",
	"ter_cre_xtra_null", "ter_update_ptr_null", "ter_append_to_ter_null",
	"ter_append_to_xtra_null", "ter_update_total_null",
	"ter_flags_ter_null", "ter_flags_xtra_null", "ter_set_media_null",
	"ter_set_clean_null", "ter_add_stg_null", "ter_zero_xtnt_map_null",
	"ter_trunc_map_null", "ter_set_access_null", "ter_set_dirty_null",
	"bs_close_v1", "bs_xtnt_rewrite_map_v1", "bs_stg_alloc_mcell_v1",
	"bs_cow_pg", "bs_cow", "bfs_create", "bfs_del_pending_add",
	"bfs_delete", "bfs_delete_clone", "bfs_clone",
	"bs_rbmt_alloc_mcell_v1", "bs_bmt_update_rec_v1", "bs_bmt_extend_v1",
	"bs_rbmt_extend_v1", "bs_bmt_clone_recs_v1", "bs_del_add_list_v1",
	"bs_del_rem_list_v1", "bs_del_free_primary_mcell_v1",
	"bs_del_free_mcell_chain_v1", "bs_del_ftx_start_v1", "bs_delete_6",
	"frag_update_group_header", "set_bfset_flag", "punch_hole",
	"bs_tag_switch_root_tagdir_v1", "bs_set_next_tag_v1", "fs_create_1",
	"fs_create_2", "fs_dir_init_1", "fs_dir_lookup_1", "fs_dir_lookup_2",
	"fs_file_sets_1", "fs_init_quotas_v1", "fs_write_add_stg_v1",
	"fs_write_v1", "osf_setattr_1", "osf_fsync_v1", "osf_remove_v1",
	"osf_link_v1", "osf_rename_v1", "osf_rmdir_v1", "ftx_log_data",
	"fs_syscalls_1", "fs_syscalls_2", "mss_common_1",
	"bs_mig_move_metadata_v1", "lgr_switch_vol",
	"bs_xtnt_insert_chain_lock_v1", "bs_xtnt_remove_chain_lock_v1",
	"bs_str_upd_xtnt_rec_lock_v1", "frag_alloc", "ftx_switch_log",
	"ftx_checkpoint_log", "bs_bmt_create_rec", "fs_quota_off_v1",
	"bs_stg_set_alloc_disk_v1", "bs_set_bf_params", "bs_set_bf_iparams",
	"bs_set_bfset_params", "bs_mig_move_metadata_exc_v1",
	"fs_create_root_file", "bs_switch_root_tagdir_v1", "fs_get_quota_v1",
	"fs_set_quota_v1", "fs_set_use_v1", "fs_quota_on_v1",
	"fs_detach_quota_v1", "fs_attach_quota_v1", "fs_get_quota",
	"bfs_dealloc_frag", "fs_create_frag", "bfs_create_2", "osf_setattr_2",
	"osf_syncdata_v1", "fs_dquot_sync_v2", "msfs_setproplist",
	"msfs_delproplist", "bs_bmt_clone_mcell_v1", "frag_alloc2",
	"frag_grp_dealloc", "bs_set_vd_params", "msfs_alloc_mcell",
	"bs_bmt_deferred_mcell_free", "data_logging_write", "tag_to_freelist",
	"fs_write_trunc", "idx_undo_v1", "bs_del_truncate_ddl", "bs_freeze",
	"bs_vd_extend", "ss_dmn_data_write"
};

struct show {
	enum cmd		 what;
	advfs_t64_replay_t	 res;
	uint32_t		 n[ADVFS_T64_LOGPG_BAD + 1U];	/* pages */
	uint32_t		 nrec, nleft;
	bool			 applied;
};

static void
show_page(void *ctx, uint32_t no, uint32_t lsn, enum advfs_t64_logpg what)
{
	static const char *const text[] = {
		"", "", " its last record is not complete",
		" written in part", " not a page of this log"
	};
	struct show *s = ctx;

	s->n[what]++;
	if (what == ADVFS_T64_LOGPG_BLANK || (s->what != CMD_SCAN &&
	    (s->what != CMD_VERIFY || what != ADVFS_T64_LOGPG_BAD)))
		return;
	printf("  page %-5u lsn %-10u%s%s%s\n", no, lsn, text[what],
	    s->res.npages > 0 && s->res.why == NULL && no == s->res.first ?
	    " first" : "", s->res.why == NULL && no == s->res.last ?
	    " last" : "");
}

static void
print_ranges(const advfs_t64_redo_t *redo, const advfs_t64_range_t *x)
{
	const uint32_t n = ADVFS_R32(redo->count);
	uint32_t i;

	for (i = 0; i < n; i++)
		printf("%s%u+%u", i == 0 ? ": bytes " : ", ",
		    ADVFS_R32(x[i].off), ADVFS_R32(x[i].len));
	printf("\n");
}

/* The file whose page a record changes */
static void
print_target(const struct show *s, const advfs_t64_redo_t *redo)
{
	static const char *const rsvd[ADVFS_T64_RSVD_TAGS] = {
		"RBMT", "SBM", "fileset directory", "log", "BMT", "misc file"
	};
	const uint32_t num = ADVFS_R32(redo->tag.num);
	const uint32_t set = ADVFS_R32(redo->set_tag.num);
	uint32_t cell;

	if ((int32_t)num < 0) {
		cell = (0U - num) % ADVFS_T64_RSVD_TAGS;
		if (s->res.version < ADVFS_T64_RBMT_VERSION &&
		    cell == ADVFS_T64_CELL_RBMT)
			cell = ADVFS_T64_CELL_BMT;
		printf("%s of volume %u", rsvd[cell],
		    (0U - num) / ADVFS_T64_RSVD_TAGS);
	} else if ((int32_t)set < 0) {
		printf("tag directory of fileset %u.%x", num,
		    ADVFS_R32(redo->tag.seq));
	} else {
		printf("tag %u.%x of fileset %u.%x", num,
		    ADVFS_R32(redo->tag.seq), set,
		    ADVFS_R32(redo->set_tag.seq));
	}
	printf(" page %u", ADVFS_R32(redo->page));
}

static bool
with_records(const struct show *s)
{
	return s->what == CMD_DUMP || s->what == CMD_REPLAY;
}

static void
show_rec(void *ctx, const advfs_t64_logrec_t *rec)
{
	struct show *s = ctx;

	s->nrec++;
	s->nleft += rec->left_out;
	if (!with_records(s))
		return;
	printf("record lsn %u page %u word %u: change %u level %d member %d "
	    "pass %u agent %u", rec->lsn, rec->page, rec->off, rec->id,
	    rec->level, rec->member, rec->pass, rec->agent);
	if (rec->agent < sizeof(agent_name) / sizeof(agent_name[0]))
		printf(" %s", agent_name[rec->agent]);
	printf("%s\n", rec->left_out ? ", left out" : "");
	if (rec->undo_bytes + (uint64_t)rec->root_done_bytes +
	    rec->op_redo_bytes > 0)
		printf("  %u bytes to undo, %u for the end of the change, %u "
		    "to do again\n", rec->undo_bytes, rec->root_done_bytes,
		    rec->op_redo_bytes);
}

static void
show_change(void *ctx, const advfs_t64_redo_t *redo,
    const advfs_t64_range_t *x)
{
	const struct show *s = ctx;

	if (!with_records(s))
		return;
	/* The Linux module fills pages with these */
	if (redo->count == 0) {
		printf("  an entry without a change\n");
		return;
	}
	printf("  ");
	print_target(s, redo);
	print_ranges(redo, x);
}

static void
show_apply(void *ctx, uint32_t lsn, uint32_t pass,
    const advfs_t64_redo_t *redo, const advfs_t64_range_t *x, uint32_t vd,
    uint64_t off)
{
	struct show *s = ctx;

	(void)pass;
	/* After an unmount the disk can be newer than a log without its end */
	if (s->what != CMD_REPLAY || !s->res.need || (!s->res.crash &&
	    (s->res.cut || s->res.torn)))
		return;
	if (!s->applied)
		printf("Changes in the order of a recovery:\n");
	s->applied = true;
	printf("  lsn %-8u volume %u block %-10llu ", lsn, vd,
	    (unsigned long long)(off / ADVFS_BS_BLKSIZE));
	print_target(s, redo);
	print_ranges(redo, x);
}

/* What the log means for the next mount.  Whether something can be lost. */
static bool
print_state(const struct show *s)
{
	const advfs_t64_replay_t *r = &s->res;

	if (!r->need) {
		printf("log: nothing to replay, %s\n", r->none ?
		    "it was never used" : "the domain was unmounted");
		if (r->why != NULL)
			printf("log: it is damaged, but not needed: %s\n",
			    r->why);
		return false;
	}
	if (r->why != NULL) {
		printf("log: it cannot be used: %s\n", r->why);
		return true;
	}
	if (r->none) {
		printf("log: no page has a record%s\n", r->crash ?
		    ", but the domain was not unmounted" : "");
		return r->crash || r->junk;
	}
	if (!r->crash && (r->cut || r->torn)) {
		printf("log: the domain was unmounted, but it is not sure "
		    "where the log ends.  %u pages are not the same on the "
		    "disk and are left as they are\n", r->pages);
		return r->pages > 0;
	}
	printf("log: %s%u pages are not the same on the disk\n", r->crash ?
	    "the domain was not unmounted, " : "", r->pages);
	if (r->unfinished > 0)
		printf("log: %u changes were not finished, %u records are "
		    "left out\n", r->unfinished, s->nleft);
	if (r->crash && r->newer > 0)
		printf("log: %u pages on the disk already have changes that "
		    "are left out, a recovery sets them back\n", r->newer);
	else if (r->crash && r->maybe > 0)
		printf("log: %u pages on the disk look as if they already have "
		    "changes that are left out, but a crash can leave that\n",
		    r->maybe);
	else if (r->crash && r->unsure)
		printf("log: it is not known whether the disk already has "
		    "changes that are left out\n");
	if (r->cut) {
		printf("log: its end is left out, as something before it is "
		    "damaged or was never written\n");
		return true;
	}
	if (r->torn && r->left == 0)
		printf("log: the last write is not complete and is left "
		    "out\n");
	else if (r->torn)
		printf("log: the last write is not complete, and %u pages at "
		    "the end are left out%s\n", r->left,
		    r->left <= ADVFS_T64_LOG_WRITE ? "" : ".  These are many "
		    "for one write, so the last changes can be missing");
	return r->crash && (r->newer > 0 || r->unsure);
}

int
t64_log(advfs_dom_t *dom, enum cmd what)
{
	struct show s;
	const advfs_t64_watch_t watch = {
		&s, show_page, show_rec, show_change, show_apply
	};
	uint32_t used, nbad;
	bool lost;

	memset(&s, 0, sizeof(s));
	s.what = what;
	if (advfs_t64_log_show(dom, stdout, "[ERR] ", &watch, &s.res) !=
	    ADVFS_E_OK)
		return 1;
	nbad = s.n[ADVFS_T64_LOGPG_BAD];
	used = s.n[ADVFS_T64_LOGPG_OK] + s.n[ADVFS_T64_LOGPG_CUT];
	if (what == CMD_SCAN || what == CMD_VERIFY)
		printf("%u pages, %u with records, %u written in part, %u "
		    "damaged\n", s.res.npages, used,
		    s.n[ADVFS_T64_LOGPG_CUT] + s.n[ADVFS_T64_LOGPG_TORN],
		    nbad);
	if (what == CMD_DUMP)
		printf("dump: %u records\n", s.nrec);
	else if (s.res.why == NULL && !s.res.none)
		printf("log: a recovery starts on page %u and ends on page "
		    "%u, %u records\n", s.res.first, s.res.last, s.nrec);
	lost = print_state(&s);
	if (with_records(&s) && s.nrec > 0 && s.res.why != NULL)
		printf("log: which changes were not finished is not known\n");
	lost |= s.res.nbad > 0;
	if (what == CMD_VERIFY) {
		lost |= nbad > 0 || s.res.why != NULL;
		printf("verify: %s\n", lost ? "FAIL" : "OK");
	}
	return lost;
}
