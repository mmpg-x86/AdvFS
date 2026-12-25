// SPDX-License-Identifier: GPL-2.0-only
/*
 * sim.c -- random histories of mounts, transactions and crashes for the
 * journal of the kernel module, see README.md.
 *
 * The metadata are BLOCKS words. Every transaction changes some of them, and
 * word 0 to its own number, so the state after a recovery tells which was the
 * last one. All states are kept, for the comparison.
 */
#include <getopt.h>
#include <setjmp.h>
#include "kernel.h"

#define BLOCKS		48
#define MAX_TXNS	40000
#define TXN_RECORDS	32
#define SECTOR		512
#define SECTORS		(ADVFS_PGSZ / SECTOR)
#define LOG_START	1	/* the page of the device where the ring is */

/* Both modules are linked in, build.sh puts new_ or old_ in front of names */
#define MODULE(x)							\
int x##_advfs_log_init(struct advfs_sb_info *sbi);			\
int x##_advfs_recovery(struct advfs_sb_info *sbi);			\
int x##_advfs_log_shutdown(struct advfs_sb_info *sbi);			\
int x##_advfs_log_force(struct advfs_sb_info *sbi);			\
int x##_advfs_log_sync_now(struct advfs_sb_info *sbi);			\
void x##_advfs_log_group_begin(struct advfs_sb_info *sbi);		\
void x##_advfs_log_group_end(struct advfs_sb_info *sbi);		\
void x##_advfs_log_setup(struct advfs_sb_info *sbi);			\
void x##_advfs_log_destroy(struct advfs_sb_info *sbi);			\
void x##_advfs_log_hold(struct advfs_sb_info *sbi,			\
    struct buffer_head *bh, const void *data);				\
int x##_advfs_log_commit_transaction(struct advfs_sb_info *sbi,		\
    uint32_t txn_id, const struct advfs_ftx_rec *records, uint32_t nr,	\
    void (*apply)(struct advfs_sb_info *, struct advfs_ftx_slot *),	\
    struct advfs_ftx_slot *slot)
MODULE(new);
MODULE(old);
#define CALL(fn, ...) (is_new ? new_##fn(__VA_ARGS__) : old_##fn(__VA_ARGS__))

/* Where the numbers of a history start */
enum { START_MIXED, START_END = 2, START_LIMIT, START_LOW };
/* Which modules mount it */
enum { WHO_MIXED, WHO_OLD_FIRST, WHO_NEW, WHO_OLD };

int verbose;
static int old_percent = 50, start_mode = START_MIXED, who = WHO_MIXED;
static bool whole_marks, many_crashes;

/* The device: the ring, and the metadata in their place */
static uint32_t nr_pages;
static uint8_t *ring;
static uint32_t disk[BLOCKS];
static int sector_size;
static struct block_device bdev;

/* The mount */
static bool is_new;
static struct advfs_sb_info sbi;
static struct super_block sb;
static struct advfs_volume vol;
static uint32_t cached[BLOCKS];
static struct buffer_head bufs[BLOCKS];

/* The history: state[n] is the metadata after transaction n */
static uint32_t (*state)[BLOCKS];
static int last_txn, durable_txn;

/* The write that many from now is where the system crashes, 0 is never */
static int crash_in;
static jmp_buf crashed;

struct record {
	uint32_t block, value;
	uint32_t pad[1503];
};
static struct record records[TXN_RECORDS];

/* Nothing fails here, so no error of the module is right */
static int nr_errors, first_error;

static bool worked(const char *what, int err)
{
	if (!err)
		return true;
	if (verbose)
		printf("   %s failed: %d\n", what, err);
	if (!nr_errors++)
		first_error = err;
	return false;
}

void warned(const char *file, int line)
{
	if (verbose || is_new)
		printf("WARNING at %s:%d\n", file, line);
	if (!nr_errors++)
		first_error = -EUCLEAN;
}

struct advfs_ftx_slot {
	int nr;
};

static uint64_t rng;

static uint32_t rnd32(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return rng >> 16;
}

static uint32_t rnd(uint32_t n)
{
	return rnd32() % n;
}

/* For the lost zeroing, so that a seed stays the same history without it */
static uint64_t zero_rng;

static bool zero_coin(void)
{
	zero_rng = zero_rng * 6364136223846793005ULL + 1442695040888963407ULL;
	return zero_rng >> 63;
}

/* ------------------------------------------------------------------ */
/* The device                                                         */
/* ------------------------------------------------------------------ */

uint64_t bdev_nr_bytes(struct block_device *b)
{
	return (uint64_t)(LOG_START + nr_pages) * ADVFS_PGSZ;
}

static bool crash_now(void)
{
	return crash_in > 0 && --crash_in == 0;
}

/*
 * Zeroing can stay in the cache of the device until the next flush. These are
 * the ranges since the last one, and what was there before.
 */
static struct zeroed {
	size_t off, len;
	uint8_t *before;
} zeroed[8];
static int nr_zeroed;

static void zeroing_is_durable(void)
{
	while (nr_zeroed)
		free(zeroed[--nr_zeroed].before);
}

static void remember_zeroing(size_t off, size_t len)
{
	struct zeroed *z = &zeroed[nr_zeroed++];

	if (nr_zeroed > (int)(sizeof(zeroed) / sizeof(zeroed[0])))
		abort();
	z->off = off;
	z->len = len;
	z->before = malloc(len);
	memcpy(z->before, ring + off, len);
}

/*
 * A crash before the next flush: every range is lost, or there, or a part of
 * its sectors. Returns whether there was something to lose.
 */
static bool lose_zeroing(void)
{
	bool any = nr_zeroed;
	size_t o;
	int i;

	for (i = nr_zeroed - 1; i >= 0; i--) {
		bool some = zero_coin(), lost = zero_coin();

		for (o = 0; o < zeroed[i].len; o += sector_size) {
			if (some ? zero_coin() : lost)
				memcpy(ring + zeroed[i].off + o,
				    zeroed[i].before + o, sector_size);
		}
	}
	if (any && verbose)
		printf("      the zeroing before was not flushed\n");
	zeroing_is_durable();
	return any;
}

/* A part of a write, or of zeroing if data is NULL, gets to the ring */
static void write_torn(size_t off, const uint8_t *data, size_t len)
{
	enum { SOME_SECTORS, SOME_PAGES, NOTHING, ALL, FIRST_TORN, ONLY_FIRST };
	int mode = rnd(6);
	uint32_t percent = rnd(100);
	int first = rnd(3);
	size_t o, n;
	bool written;

	for (o = 0; o < len; o += n) {
		n = sector_size;
		if (mode == SOME_SECTORS) {
			written = rnd(100) < percent;
		} else if (mode >= FIRST_TORN && o < ADVFS_PGSZ) {
			/* Its first sector, all others, or some */
			if (first == 0)
				written = o == 0;
			else if (first == 1)
				written = o != 0;
			else
				written = rnd(2);
		} else {
			n = ADVFS_PGSZ;
			if (mode == SOME_PAGES || mode == FIRST_TORN)
				written = rnd(100) < percent;
			else
				written = mode == ALL;
		}
		if (!written)
			continue;
		if (data)
			memcpy(ring + off + o, data + o, n);
		else
			memset(ring + off + o, 0, n);
	}
}

static bool is_mark(const uint8_t *page)
{
	return ((const advfs_log_pg_t *)page)->hdr.curLastRec == -1;
}

static size_t ring_offset(sector_t sector)
{
	return sector * SECTOR - LOG_START * ADVFS_PGSZ;
}

int submit_bio_wait(struct bio *bio)
{
	const int durable = REQ_PREFLUSH | REQ_FUA;
	size_t off = ring_offset(bio->bi_iter.bi_sector);
	uint8_t *data;
	int i;

	if (bio->op == REQ_OP_READ) {
		for (i = 0; i < bio->n; i++)
			memcpy(bio->v[i], ring + off + i * ADVFS_PGSZ,
			    ADVFS_PGSZ);
		return 0;
	}

	/* Every write is durable below, which is only right with both */
	if ((bio->op & durable) != durable) {
		printf("FAIL write to page %zu of the log without%s%s\n",
		    off / ADVFS_PGSZ,
		    bio->op & REQ_PREFLUSH ? "" : " REQ_PREFLUSH",
		    bio->op & REQ_FUA ? "" : " REQ_FUA");
		exit(1);
	}

	if (verbose > 1)
		printf("      write page %zu count %d lsn %x\n",
		    off / ADVFS_PGSZ, bio->n, *(uint32_t *)bio->v[0]);
	if (!crash_now()) {
		for (i = 0; i < bio->n; i++)
			memcpy(ring + off + i * ADVFS_PGSZ, bio->v[i],
			    ADVFS_PGSZ);
		zeroing_is_durable();
		return 0;
	}

	if (verbose)
		printf("      CRASH in that write: page %zu count %d lsn %x\n",
		    off / ADVFS_PGSZ, bio->n, *(uint32_t *)bio->v[0]);
	/* The flush comes before the write, and the crash can be in it */
	if (nr_zeroed && zero_coin() && lose_zeroing())
		longjmp(crashed, 1);
	zeroing_is_durable();
	data = malloc(bio->n * ADVFS_PGSZ);
	for (i = 0; i < bio->n; i++)
		memcpy(data + i * ADVFS_PGSZ, bio->v[i], ADVFS_PGSZ);
	write_torn(off, data, bio->n * ADVFS_PGSZ);
	if (whole_marks && !is_new && is_mark(data))
		memcpy(ring + off, data, SECTOR);
	free(data);
	longjmp(crashed, 1);
}

int blkdev_issue_zeroout(struct block_device *b, sector_t sector,
    sector_t count, int gfp, int flags)
{
	size_t off = ring_offset(sector);

	if (off + count * SECTOR > (size_t)nr_pages * ADVFS_PGSZ)
		abort();
	if (verbose > 1)
		printf("      zero page %zu count %d\n", off / ADVFS_PGSZ,
		    (int)(count / SECTORS));
	if (crash_now()) {
		if (verbose)
			printf("      CRASH in the zeroing\n");
		write_torn(off, NULL, count * SECTOR);
		lose_zeroing();
		longjmp(crashed, 1);
	}
	remember_zeroing(off, count * SECTOR);
	memset(ring + off, 0, count * SECTOR);
	return 0;
}

static void write_buffer(int i)
{
	disk[i] = cached[i];
	bufs[i].dirty = false;
}

static int vol_flush(void *ctx)
{
	bool crash = crash_now();
	int i;

	for (i = 0; i < BLOCKS; i++) {
		if (bufs[i].dirty && (!crash || rnd(2)))
			write_buffer(i);
	}
	if (crash) {
		if (verbose)
			printf("      CRASH while the metadata are written\n");
		lose_zeroing();
		longjmp(crashed, 1);
	}
	zeroing_is_durable();
	return 0;
}

int blkdev_issue_flush(struct block_device *b)
{
	zeroing_is_durable();
	return 0;
}

/* Nothing in the two files calls it, but it tells that writing is possible */
static int vol_write(void *ctx, uint64_t off, const void *data, size_t len)
{
	abort();
}

/* ------------------------------------------------------------------ */
/* Mount and transactions                                             */
/* ------------------------------------------------------------------ */

static int redo(struct super_block *s, const void *data, uint32_t len)
{
	const struct record *r = data;

	if (len < 8 || r->block >= BLOCKS) {
		printf("BAD RECORD\n");
		return -EIO;
	}
	cached[r->block] = r->value;
	bufs[r->block].dirty = true;
	return 0;
}

static int do_mount(void)
{
	int i, err;

	memset(&sbi, 0, sizeof(sbi));
	memset(&vol, 0, sizeof(vol));
	sb.s_id = "sim";
	sb.s_fs_info = &sbi;
	sbi.sb = &sb;
	sbi.vols = &vol;
	sbi.max_vd_index = 1;
	vol.bdev = &bdev;
	vol.io.write = vol_write;
	vol.io.flush = vol_flush;
	vol.state = ADVFS_VDS_ACTIVE;
	vol.vd_index = 1;
	sbi.journal.log_blk = LOG_START;
	sbi.journal.log_pg_count = nr_pages;
	sbi.ftx.agents[1].redo_fn = redo;
	for (i = 0; i < BLOCKS; i++) {
		cached[i] = disk[i];
		bufs[i] = (struct buffer_head){ .b_data = &cached[i],
			.b_size = sizeof(cached[i]) };
	}
	CALL(advfs_log_setup, &sbi);

	err = CALL(advfs_log_init, &sbi);
	return err ? err : CALL(advfs_recovery, &sbi);
}

/* Whether the metadata are as after a transaction that a crash can end with */
static bool state_is_right(void)
{
	int n = cached[0];

	return n >= durable_txn && n <= last_txn &&
	    !memcmp(cached, state[n], sizeof(cached));
}

/* Mount a copy as it is now and compare, without any crash */
static bool try_mount(bool new_module, int *err)
{
	static uint8_t *ring_copy;
	uint32_t disk_copy[BLOCKS];
	bool was_new = is_new, ok;
	int was_verbose = verbose;

	ring_copy = realloc(ring_copy, nr_pages * ADVFS_PGSZ);
	memcpy(ring_copy, ring, nr_pages * ADVFS_PGSZ);
	memcpy(disk_copy, disk, sizeof(disk));
	crash_in = 0;
	is_new = new_module;
	verbose = verbose > 2 ? verbose : 0;

	*err = do_mount();
	ok = !*err && state_is_right();
	CALL(advfs_log_destroy, &sbi);
	zeroing_is_durable();

	verbose = was_verbose;
	is_new = was_new;
	memcpy(ring, ring_copy, nr_pages * ADVFS_PGSZ);
	memcpy(disk, disk_copy, sizeof(disk));
	return ok;
}

static void apply(struct advfs_sb_info *s, struct advfs_ftx_slot *slot)
{
	int i;

	for (i = 0; i < slot->nr; i++)
		CALL(advfs_log_hold, s, &bufs[records[i].block],
		    &records[i].value);
}

static void transaction(void)
{
	struct advfs_ftx_rec recs[TXN_RECORDS];
	struct advfs_ftx_slot slot;
	int i;

	slot.nr = rnd(8) == 0 ? 1 + rnd(31) : 1 + rnd(4);
	if (last_txn + 1 >= MAX_TXNS)
		return;
	last_txn++;
	memcpy(state[last_txn], state[last_txn - 1], sizeof(state[0]));
	for (i = 0; i < slot.nr; i++) {
		records[i].block = i ? 1 + rnd(BLOCKS - 1) : 0;
		records[i].value = i ? rnd32() : last_txn;
		state[last_txn][records[i].block] = records[i].value;
		recs[i].agent_id = 1;
		recs[i].redo_data = &records[i];
		recs[i].redo_len = rnd(4) ? 20 : 6000;
	}
	if (!worked("transaction", CALL(advfs_log_commit_transaction, &sbi,
	    last_txn, recs, slot.nr, apply, &slot)))
		last_txn--;
}

/*
 * What happens in one mount: transactions, syncs, and pages written early.
 * Returns whether an unmount is next, and not a crash between two writes.
 */
static bool work(void)
{
	int count = 0, i, what, b;
	bool to_unmount;
	uint32_t r;

	if (rnd(8)) {
		r = rnd32();
		count = 1 + r % (rnd(3) ? 20 : 300);
	}
	if (rnd(5) && count > 5 && sbi.orphans && rnd(3))
		sbi.orphans = false;
	crash_in = 0;
	if (rnd(5) || many_crashes) {
		r = rnd32();
		crash_in = 1 + r % (rnd(2) ? 8 : 60);
	}
	to_unmount = rnd(4);

	for (i = 0; i < count; i++) {
		if (rnd(10) == 0)
			CALL(advfs_log_group_begin, &sbi);
		transaction();
		if (sbi.journal.groups && rnd(3) == 0)
			CALL(advfs_log_group_end, &sbi);

		what = rnd(30);
		if (what < 5) {
			if (worked("sync", CALL(advfs_log_force, &sbi)))
				durable_txn = last_txn;
		} else if (what == 5) {
			if (worked("sync", CALL(advfs_log_sync_now, &sbi)))
				durable_txn = last_txn;
		} else if (what < 12) {
			b = rnd(BLOCKS);
			if (bufs[b].dirty && !bufs[b].held)
				write_buffer(b);
		}
	}
	return to_unmount;
}

static void unmount(void)
{
	while (sbi.journal.groups)
		CALL(advfs_log_group_end, &sbi);
	if (worked("sync", CALL(advfs_log_sync_now, &sbi)))
		durable_txn = last_txn;
	/* With orphans the log is not marked clean */
	if (rnd(3))
		sbi.orphans = false;
	if (verbose)
		printf("   unmount%s\n",
		    sbi.orphans ? ", files without links are left" : "");
	if (worked("unmount", CALL(advfs_log_shutdown, &sbi)))
		durable_txn = last_txn;
}

/* ------------------------------------------------------------------ */
/* Histories                                                          */
/* ------------------------------------------------------------------ */

/* The numbers in the ring. c is a commit record, runs are left out. */
static void print_ring(void)
{
	uint32_t prev = 0, p;
	int i;

	for (p = 0; p < nr_pages; p++) {
		const uint32_t *w = (uint32_t *)(ring + p * ADVFS_PGSZ);
		const advfs_log_pg_t *pg = (const advfs_log_pg_t *)w;
		const uint32_t *rec = pg->data + ADVFS_LOG_REC_HDR_WORDS;

		for (i = 1; i < SECTORS && w[i * SECTOR / 4] == w[0]; i++)
			;
		if (!memchr_inv(w, 0, ADVFS_PGSZ)) {
			if (p < 4)
				printf(" %u:zero", p);
		} else if (i < SECTORS || pg->hdr.pgSafe != ADVFS_LOG_CLEAN) {
			printf(" [%u:%s", p, is_mark((const uint8_t *)w) ?
			    "mark" : i < SECTORS ? "torn" : "empty");
			for (i = 0; i < SECTORS; i++)
				printf(" %x", w[i * SECTOR / 4]);
			printf("]");
		} else {
			if (p < 5 || p > nr_pages - 3 || w[0] != prev + 1)
				printf(" %u:%x%s", p, w[0], !rec[0] &&
				    rec[3] == 0xFFFFFFFFU ? "c" : "");
			prev = w[0];
		}
	}
	printf("\n");
}

static uint32_t first_number(void)
{
	uint32_t pages;

	/* So that a seed stays the same history: these have used two more */
	if (start_mode != START_MIXED) {
		rnd(1);
		rnd(1);
	}
	switch (start_mode) {
	case START_END:
		pages = nr_pages * (1 + rnd(2));
		return -(pages + rnd(70));
	case START_LIMIT:
		return ADVFS_LOG_LSN_LIMIT - rnd(3 * nr_pages);
	case START_LOW:
		return 1 + rnd(100);
	}
	switch (rnd(6)) {
	case 0:
	case 1:
		return -(1 + rnd(4 * nr_pages));
	case 2:
		return ADVFS_LOG_LSN_WRAPPED - rnd(3 * nr_pages);
	case 3:
		return ADVFS_LOG_LSN_LIMIT - rnd(3 * nr_pages);
	}
	return 1 + rnd(100);
}

/* Mounts that were right and wrong, of the old module and of the new one */
static long right[2], wrong[2];

static void failure(uint64_t seed, int mount, bool new_module, int err)
{
	wrong[new_module]++;
	if (!new_module && who != WHO_NEW)
		return;		/* known, the old module has the bugs */
	printf("FAIL seed %llu mount %d: ", (unsigned long long)seed, mount);
	if (err)
		printf("error %d", err);
	else
		printf("transaction %u, must be %d to %d", cached[0],
		    durable_txn, last_txn);
	printf(new_module ? "\n" : ", old module after the new one\n");
}

static void history(uint64_t seed)
{
	static const int sizes[] = { 40, 64, 64, 128, 256, 512 };
	volatile int m;
	int mounts, err;
	uint32_t lsn;

	rng = seed * 0x9E3779B97F4A7C15ULL + 12345;
	for (m = 0; m < 5; m++)
		rnd(1);
	zero_rng = rng;
	nr_pages = sizes[rnd(6)];
	sector_size = rnd(3) ? SECTOR : 4096;
	ring = calloc(nr_pages, ADVFS_PGSZ);
	memset(disk, 0, sizeof(disk));
	memset(state[0], 0, sizeof(state[0]));
	last_txn = durable_txn = 0;

	lsn = first_number();
	if (start_mode == START_END || rnd(4)) {
		advfs_log_pg_t *pg = (advfs_log_pg_t *)ring;

		pg->hdr.thisPageLSN.num = lsn;
		pg->hdr.pgType = ADVFS_PGT_FTXLOG;
		pg->hdr.curLastRec = -1;
		pg->trlr.pgType = ADVFS_PGT_FTXLOG;
	}

	mounts = 2 + rnd(many_crashes ? 24 : 9);
	for (m = 0; m < mounts; m++) {
		is_new = rnd(100) >= (uint32_t)old_percent;
		if (who == WHO_OLD_FIRST)
			is_new = m > 0;
		else if (who == WHO_NEW)
			is_new = true;
		else if (who == WHO_OLD)
			is_new = false;
		if (verbose) {
			printf("mount %d, %s module, %u pages, sectors of %d, transactions %d to %d:",
			    m, is_new ? "new" : "old", nr_pages, sector_size,
			    durable_txn, last_txn);
			print_ring();
		}

		if (!try_mount(is_new, &err)) {
			failure(seed, m, is_new, err);
			break;
		}
		if (who == WHO_NEW || who == WHO_OLD) {
			if (try_mount(!is_new, &err))
				right[!is_new]++;
			else
				failure(seed, m, !is_new, err);
		}

		/* The recovery can crash as well */
		crash_in = rnd(many_crashes ? 2 : 3) ? 0 : 1 + rnd(8);
		nr_errors = 0;
		if (setjmp(crashed)) {
			CALL(advfs_log_destroy, &sbi);
			if (nr_errors) {
				failure(seed, m, is_new, first_error);
				break;
			}
			continue;
		}
		err = do_mount();
		if (err || !state_is_right()) {
			failure(seed, m, is_new, err);
			CALL(advfs_log_destroy, &sbi);
			break;
		}
		right[is_new]++;
		last_txn = durable_txn = cached[0];
		if (verbose)
			printf("   transaction %d, goes on in page %u with %x\n",
			    last_txn, sbi.journal.tail_pg,
			    sbi.journal.next_lsn);

		if (work())
			unmount();
		else
			lose_zeroing();
		CALL(advfs_log_destroy, &sbi);
		if (nr_errors) {
			failure(seed, m, is_new, first_error);
			break;
		}
	}
	zeroing_is_durable();
	free(ring);
}

static void usage(void)
{
	fprintf(stderr,
	    "usage: sim [-v]... [-o percent] [-s start] [-w who] [-m] [-c] first-seed [end-seed]\n"
	    "  -v   trace of mounts and crashes, -vv: of all writes, -vvv: of the trial mounts\n"
	    "  -o   share of mounts with the old module, 50 if not given\n"
	    "  -s   numbers start: end (of 32 bits), limit (where they start again), low\n"
	    "  -w   old-first: the old module, then only the new one\n"
	    "       new: only the new one, and the old one has to read all as well\n"
	    "       old: only the old one, and the new one has to read all as well\n"
	    "  -m   the first sector of a mark that the old module writes is never lost\n"
	    "  -c   more mounts, and nearly all of them crash\n");
	exit(2);
}

int main(int argc, char **argv)
{
	uint64_t seed, end;
	int c;

	while ((c = getopt(argc, argv, "vo:s:w:mc")) != -1) {
		if (c == 'v')
			verbose++;
		else if (c == 'o')
			old_percent = atoi(optarg);
		else if (c == 's' && !strcmp(optarg, "end"))
			start_mode = START_END;
		else if (c == 's' && !strcmp(optarg, "limit"))
			start_mode = START_LIMIT;
		else if (c == 's' && !strcmp(optarg, "low"))
			start_mode = START_LOW;
		else if (c == 'w' && !strcmp(optarg, "old-first"))
			who = WHO_OLD_FIRST;
		else if (c == 'w' && !strcmp(optarg, "new"))
			who = WHO_NEW;
		else if (c == 'w' && !strcmp(optarg, "old"))
			who = WHO_OLD;
		else if (c == 'm')
			whole_marks = true;
		else if (c == 'c')
			many_crashes = true;
		else
			usage();
	}
	if (optind == argc || argc - optind > 2)
		usage();
	seed = strtoull(argv[optind], NULL, 0);
	end = argc - optind == 2 ? strtoull(argv[optind + 1], NULL, 0) :
	    seed + 1;

	state = malloc(MAX_TXNS * sizeof(*state));
	if (!state)
		return 2;
	for (; seed < end; seed++)
		history(seed);
	printf("mounts of the new module: %ld right, %ld wrong; of the old one: %ld right, %ld wrong\n",
	    right[1], wrong[1], right[0], wrong[0]);
	return wrong[1] || (who == WHO_NEW && wrong[0]);
}
