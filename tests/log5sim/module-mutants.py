#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
module-mutants.py - does ksim find bugs that are put into advfs_log5.c?

usage: module-mutants.py <directory> [histories]

Prints how many histories fail with each. Ends with 1 if one is not found.
"""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
CODE = HERE + "/../../advfs-linux/module/advfs_log5.c"

# What is wrong, and the text to replace
MUTANTS = [
	("no flush before recovery writes", [
		("if (blkdev_issue_flush(l->vol->bdev) ||\n"
		 "\t\t    log5_write_anchors(l, g,",
		 "if (log5_write_anchors(l, g,"),
	]),
	("blocks to their place too early", [
		("!advfs5_run_may_place(&l->run, b->last))",
		 "b->last > l->run.durable_seq)"),
		("upto = all ? l->run.known_seq",
		 "upto = all ? l->run.durable_seq"),
		("if (!err && l->run.known_seq < l->run.durable_seq)",
		 "if (0)"),
	]),
	("base stays after placing", [
		("\tb->base = 0;\n\tlist_move_tail(&b->list, &l->placing);",
		 "\tlist_move_tail(&b->list, &l->placing);"),
	]),
	("no flush before tail moves", [
		("if (log5_failed(l) || log5_flush(l, NULL)) {",
		 "if (log5_failed(l)) {"),
	]),
	("no preflush", [
		("s.pos, REQ_PREFLUSH)",
		 "s.pos, 0)"),
	]),
	("freed blocks back at once", [
		("if (!advfs5_run_may_reuse(&l->run, r->seq,\n"
		 "\t\t    r->f.meta ? r->seq - 1 : 0))",
		 "if (0)"),
	]),
	("apply does not lock the buffer", [
		("\tlock_buffer(c->bh);\n",
		 "\tc->bh->locked = true;\n"),
	]),
	("a block is seen as placed with a later change", [
		("if (b->pin > b->place_seq) {",
		 "if (0) {"),
	]),
	("blocks of the open batch are placed", [
		("if (!list_empty(&b->batch) ||\n",
		 "if (\n"),
	]),
	("second part of a segment is not waited for", [
		("\t\tatomic_inc(&s->bios);\n"
		 "\t\tsubmit_bio(bio);",
		 "\t\tif (flags) atomic_inc(&s->bios); else bio->bi_end_io = NULL;\n"
		 "\t\tsubmit_bio(bio);"),
	]),
	("replay writes before the anchors", [
		("\t\t    log5_write_anchors(l, g, &a, first) ||\n"
		 "\t\t    log5_replay_write(l, &rp))",
		 "\t\t    log5_replay_write(l, &rp) ||\n"
		 "\t\t    log5_write_anchors(l, g, &a, first))"),
	]),
	("work goes on after a failed open", [
		("\t\tcancel_delayed_work_sync(&l->tail_work);\n"
		 "\t\tlog5_free_all(l);",
		 "\t\tlog5_free_all(l);"),
	]),
	("fsync does not flush without a batch", [
		("if (!err && !open)",
		 "if (!err && !open && 0)"),
	]),
	("error of a segment is not seen", [
		("\t\tWRITE_ONCE(s->log->io_error, true);",
		 "\t\t;"),
	]),
	("error of a placed block is not seen", [
		("\tif (bio->bi_status)\n"
		 "\t\tWRITE_ONCE(l->io_error, true);\n"
		 "\tunlock_buffer(b->bh)",
		 "\tunlock_buffer(b->bh)"),
	]),
	("no reference on the buffer", [
		("\tget_bh(bh);\n",
		 "\tget_bh(bh); bh->count--;\n"),
	]),
	("room is not checked", [
		("if (advfs5_run_room(&l->run))",
		 "if (1)"),
	]),
	("flight limit is not checked", [
		("while (!advfs5_run_may_write(&l->run))",
		 "while (0)"),
	]),
	("an older segment already unpins a freed block", [
		("if (b->gone && b->last == seq && list_empty(&b->batch)) {",
		 "if (b->gone) {"),
	]),
	("the open batch already unpins a freed block", [
		("b->last == seq && list_empty(&b->batch)) {",
		 "b->last == seq) {"),
	]),
	("a segment is done when its first part is", [
		("\tatomic_set(&seg->bios, 1);",
		 "\tatomic_set(&seg->bios, 0);"),
		("s.pages - first, 0, 0);\n"
		 "\tlog5_seg_put(seg);",
		 "s.pages - first, 0, 0);"),
	]),
	("every error counts as a page that cannot be read", [
		("return err == -ENODATA ? ADVFS5_LOG_MEDIUM : err;",
		 "return err ? ADVFS5_LOG_MEDIUM : 0;"),
	]),
	("the replay works in the buffers", [
		("\t\tr->b.data = kmalloc(l->blk_size, GFP_KERNEL);",
		 "\t\tr->b.data = bh->b_data;"),
		("\tkfree(r->b.data);\n\tr->b.data = NULL;",
		 "\tr->b.data = NULL;"),
		("\t\tkfree(r->b.data);\n", ""),
	]),
	("a failed flush of fsync is forgotten", [
		("\tif (err)\n\t\tlog5_fail(l);\n\treturn err;\n}",
		 "\treturn err;\n}"),
	]),
	("a ring that is half full starts nothing", [
		("if (advfs5_run_half_full(&l->run))", "if (0)"),
	]),
	("the last blocks are never written to their place", [
		("\telse\n\t\tqueue_delayed_work(advfs_log_wq, &l->tail_work, "
		 "PLACE_TIME);\n\treturn 0;",
		 "\treturn 0;"),
	]),
	("fsync waits for the last segment only", [
		("\t\terr = log5_wait_unlocked(l, seq);\n",
		 "\t\twait_event(l->wait, log5_seg(l, seq)->done);\n"),
	]),
	("a block is forgotten while it goes to its place", [
		("if (b->pin || b->refs || b->placing ||",
		 "if (b->pin || b->refs ||"),
	]),
	("a block that is freed and used again takes no room", [
		("if (!b->gone && !b->charged) {",
		 "if (!b->gone && list_empty(&b->batch)) {"),
	]),
	("no flush of the other volumes before a segment", [
		("if (log5_failed(l) || log5_flush(l, l->vol)) {",
		 "if (log5_failed(l)) {"),
	]),
	("only the volume of the log is flushed before the tail moves", [
		("if (log5_failed(l) || log5_flush(l, NULL)) {",
		 "if (log5_failed(l) || blkdev_issue_flush(l->vol->bdev)) {"),
	]),
	("only the volume of the log is flushed after a replay", [
		("\tlog5_wait_placed(l);\n"
		 "\treturn log5_failed(l) || log5_flush(l, NULL) ?",
		 "\tlog5_wait_placed(l);\n"
		 "\treturn log5_failed(l) || blkdev_issue_flush(l->vol->bdev) ?"),
	]),
	("no flush before a read-only mount gets writable", [
		("if (blkdev_issue_flush(l->vol->bdev) ||\n"
		 "\t    log5_write_anchors(l, &l->geo,",
		 "if (log5_write_anchors(l, &l->geo,"),
	]),
	("old anchors when a read-only mount gets writable", [
		("\t    log5_write_anchors(l, &l->geo, &a, first))",
		 "\t    0)"),
	]),
	("what a read-only mount has replayed is not written", [
		("\terr = log5_place_replayed(l);\n",
		 "\terr = 0;\n"),
	]),
	("old records stay in the last segment for a volume that is removed", [
		("\t\terr = advfs_log5_commit(l, NULL, 0, NULL, 0);\n",
		 "\t\t;\n"),
	]),
	("a number of a block that is on another volume", [
		("return advfs5_log_add_whole(build, b->vd,",
		 "return advfs5_log_add_whole(build, 1,"),
	]),
	("a log with other contents is taken after a remount", [
		(" && scan->last.crc == m->crc)", ")"),
	]),
	("a mount in between is not noticed after a remount", [
		("(scan->anchor.generation == m->generation ||\n"
		 "\t    scan->anchor.generation == m->tried)",
		 "true"),
	]),
	("all of a block is taken from a transaction that only has parts", [
		("\tif (!c->part)\n", "\tif (1)\n"),
	]),
	("the parts of other blocks are taken for this one", [
		("if (c->part[i].bh != c->bh)", "if (0)"),
	]),
	("only the first part of a block is taken", [
		("i < c->nr_part; i++)", "i < 1; i++)"),
	]),
]


def main():
	if len(sys.argv) < 2:
		sys.exit(__doc__.strip())
	count = sys.argv[2] if len(sys.argv) > 2 else "200000"
	missed = 0
	with open(CODE) as f:
		good = f.read()
	for n, (what, changes) in enumerate(MUTANTS, 1):
		out = f"{sys.argv[1]}/{n}"
		os.makedirs(out, exist_ok=True)
		bad = good
		for old, new in changes:
			if bad.count(old) != 1:
				sys.exit(f"{n}: advfs_log5.c is not as expected: {old}")
			bad = bad.replace(old, new)
		with open(out + "/mutant.c", "w") as f:
			f.write(bad)
		subprocess.run(["sh", HERE + "/build.sh", out], check=True,
		    env={**os.environ, "KLOG": out + "/mutant.c"})
		log = subprocess.run(["sh", HERE + "/run.sh", out + "/ksim",
		    count], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
		    text=True).stdout
		found = len(set(re.findall(r"^FAIL seed \d+|.* has crashed$", log,
		    re.M)))
		print(f"{n}: {found} of {count}: {what}", flush=True)
		missed += not found
	print(f"{len(MUTANTS) - missed} of {len(MUTANTS)} were found")
	return missed != 0


sys.exit(main())
