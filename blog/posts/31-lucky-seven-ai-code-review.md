# We Let 14 AI Agents Cosplay as Linux Kernel Maintainers and Review Our Filesystem Code

## (Or: How Block Reviewer Earned His Way Back from Medium Effort)

*April 4, 2026*

---

We're porting AdvFS — the old Tru64 Advanced File System — to Linux as a
kernel module. It's a multi-volume, journaled, extent-based filesystem with
B-tree metadata, and we recently finished Phase 4.1: the domain layer
refactoring that decomposes single-volume `sbi->io` operations into
per-volume `struct advfs_volume` routing.

Before merging ~2,000 lines of kernel C touching mount, recovery,
allocation, iomap, and inode code, we wanted a code review. A *real* one.
From people who actually know the Linux VFS, block layer, and filesystem
internals.

The problem: those people are busy maintaining actual kernels, not reviewing
our niche Tru64 resurrection project.

The solution: make them. With AI.

---

## The Setup

We wrote a bash script — `run_kernel_review.sh` — that spawns 14 Claude
agents in parallel, each playing a kernel-reviewer persona focused on one area.
Every agent gets:

- The full `git diff` of the branch under review
- A persona prompt in the style of upstream mailing-list review
- Read-only access to the source tree (plus `Write` for their review file)
- A system prompt with the review format template (cached across agents at
  ~10% cost via prompt caching)

The agents run concurrently with staggered 30-second launches (to avoid API
rate limits) and automatic retry with exponential backoff. Each one reads
the diff, then dives into the actual source files to understand context,
then writes a structured review with severity ratings, file references, and
suggested fixes.

The roster:

| Reviewer | Focus | Effort |
|----------|-------|--------|
| Iomap Reviewer | VFS, iomap, filesystem interfaces | max |
| Concurrency Engineer | Concurrency, memory ordering, locking | max |
| Linux Maintainer | Architecture, API design, "this is stupid" | max |
| Senior Kernel Engineer | General coverage, error paths | max |
| Block Reviewer | Block layer, I/O performance, writeback | max |
| XFS Reviewer | XFS, extent trees, on-disk format, xfstests | max |
| Btrfs Reviewer | Btrfs, CoW, space allocation, multi-volume | max |
| Ext4 Reviewer | ext4, journaling, fsck, recovery | max |
| Transaction Reviewer | Btrfs, transaction design, B-trees | max |
| Logging Reviewer | XFS scalability, logging, inode management | max |
| B-tree Reviewer | B-tree design, on-disk structures | medium |
| Folio Reviewer | Page cache, in-memory data structures | medium |
| Fuzzing Reviewer | syzkaller/KASAN/KCSAN, bug hunting, fuzzing | max |
| Security Researcher | Attack surface, untrusted image defense | medium |

After all agents finish, a Sonnet-based summary agent reads all 14 reviews
and produces a consolidated matrix. Then a Haiku agent distills that into a
30-line executive summary for the terminal.

Total cost per run: **~$96 USD** (about $6-8 per reviewer agent, $1.70 for
the summary agent, pennies for the Haiku executive summary).

---

## The Block Reviewer Redemption Arc

Here's where it gets fun.

This script originally reviewed NVMe/PCIe driver code — its roster was
NVMe, driver-core and PCI personas, and other hardware reviewers. When we
pivoted to filesystem work, Block Reviewer was the one reviewer we almost
cut. "That's the block layer persona," we said. "io_uring and NVMe queues. Our
filesystem doesn't *do* io_uring. Maybe medium effort is fine. Actually,
do we even need it?"

We kept him in. At medium effort. 20 turns instead of 30.

**Round 1:** Block Reviewer found the single most critical bug in the entire codebase.

The `advfs_ftx_pin_page()` function maintains a small array of pinned
buffer_heads per transaction slot. It deduplicates by `disk_offset` — if
you've already pinned page 34, it returns the cached buffer_head instead
of reading from disk again. Perfectly fine for a single block device.

But we'd just added multi-volume support. Now page 34 on vol1 and page 34
on vol2 have the same offset. A transaction that pins BMT page 0 on vol1,
then pins BMT page 0 on vol2, silently returns the *vol1* buffer_head for
the vol2 request.

Silent. Data. Corruption.

The fix was trivial (add a `bh->b_bdev` comparison), but the bug was
*invisible* to anyone who wasn't thinking about the block layer abstraction
boundary — which is exactly what Block Reviewer thinks about all day.

He also independently flagged the recovery log I/O routing inconsistency
(`advfs_vol1` vs `advfs_log_vol`), the `vols[256]` allocation issue, and
suggested `kvzalloc` — all of which became consensus critical/high findings
across the full review panel.

**Round 2:** Block Reviewer ran out of turns.

At medium effort (20 turns), he spent *all 21 turns* (including the
initial prompt) reading actual source code. Not just the diff — the actual
`.c` files. `advfs_super.c`. `advfs_alloc.c`. `advfs_log.c`.
`advfs_iomap.c`. `advfs_recovery.c`. `advfs_ftx.c`. `advfs_inode.c`. He
ran grep patterns looking for `vd_count` mutations. He wrote a Python
one-liner to calculate `struct advfs_volume` size. He was literally about
to `mkdir` the review output directory when he hit the turn limit.

Cost: $8.13. Every cent spent on *analysis*. Zero cents on output.

We bumped him back to max effort. He earned it.

---

## What 14 Reviewers Actually Found

The consolidated review produced **24 distinct issues**:

- **3 Critical** — recovery reads log from wrong device; multi-volume RW
  mounts allowed but recovery only rebuilds vol1 SBM; no cross-volume
  bdev dedup check
- **4 High** — tagdir accessor created but never used; log/tagdir
  fallback silently masks errors; iomap RCU comment is wrong about
  writeback; inline `vols[256]` needs dynamic allocation
- **7 Medium** — `atomic_t` overflow at 16 TiB; double accessor calls on
  hot paths; duplicate BSR_VD_ATTR parse; dead store; SBM recovery ignores
  vd_index; uninitialized mutexes in unused slots; `vd_count` never updated
- **5 Low** — unused `domain_lock`; confusing `max_vd_index` semantics;
  hardcoded vd_index=1 in FTX records; missing `set_blocksize` on secondary
  volumes; `vd_count=0` from corrupt image breaks all loops
- **5 Nit** — anonymous scoping blocks; `pr_warn_once` format confusion
  (correct after investigation); `UINT32_MAX` vs `U32_MAX`; `show_options`
  device names; stray `#include`

The `pr_warn_once` format string was my favorite saga: **7 reviewers**
initially flagged it as a bug (wrong argument count). Then Linux Maintainer traced
through the `pr_fmt` macro expansion, confirmed it was correct, and
everyone retracted. "Compile it with `-Wformat`," he said. "If clean,
leave it alone." AI agents arguing with each other about C preprocessor
semantics and reaching the right conclusion is... something.

---

## Surprising Insights

Each reviewer brought something unique that no one else caught:

- **Folio Reviewer** suggested caching the `bdev` pointer in
  `advfs_inode_info` at `fill_inode` time, because `iomap_begin` is the
  hottest path in the filesystem and the current accessor adds a
  bounds-check + array-lookup on every single read/write/writeback.

- **Logging Reviewer** noticed that `ftx_stat_rec`, `ftx_xtnt_rec`, and
  `ftx_mcell_rec` don't carry a `vd_index` field. The SBM record does.
  He recommended adding the field *now* (set to 1, validated) to avoid a
  log format version bump later when Phase 4.2 needs per-volume recovery.

- **B-tree Reviewer** drew from bcachefs experience: "pre-allocated
  fixed-size device arrays were a recurring source of per-device feature
  bloat. Dynamic allocation prevents an entire class of 'how many is the
  max again?' bugs in future contributors."

- **Transaction Reviewer** warned that the tag directory is a single point of
  failure for the entire domain and recommended replication or a recovery
  path for Phase 4.2.

- **Fuzzing Reviewer** (the sanitizer and fuzzing persona) found
  that if a corrupt image has `dr->vd_count == 0`, `max_vd_index` starts
  at 0, and *every* loop bounded by it — statfs, sync_fs, kill_sb — skips
  vol1 entirely, even though vol1 is unconditionally initialized.

- **Security Researcher** pointed out that UUID matching is necessary but
  not sufficient — an attacker with read access can craft a matching
  malicious volume — and recommended logging matched UUIDs for forensic
  auditing.

---

## The Numbers

| Metric | Value |
|--------|-------|
| Reviewers | 14 (13 succeeded, 1 ran out of turns) |
| Total cost | $96.47 |
| Cost per reviewer | ~$5-8 (Opus), $1.70 (Sonnet summary) |
| Input tokens | 18.8M |
| Output tokens | 137K |
| Cache efficiency | System prompt cached across all 14 agents |
| Wall-clock time | ~25 minutes (staggered parallel execution) |
| Issues found | 24 (3 critical, 4 high, 7 medium, 5 low, 5 nit) |
| Issues retracted | 1 (`pr_warn_once` format — correct after analysis) |

The cost breakdown is interesting: the most expensive agents were also the
most thorough. B-tree Reviewer ($8.35), Fuzzing Reviewer ($8.32), Transaction Reviewer
($8.24), and Block Reviewer ($8.13) all burned through their turn budgets
reading source code beyond the diff. The cheapest agents (Iomap Reviewer
at $5.80, kernel engineer at $5.21) focused tightly on the diff itself.

Both strategies found real bugs. The diff-focused reviewers caught
everything visible in the changeset. The source-diving reviewers caught
things that are *invisible* in the diff — like the `vd_count=0` loop
boundary bug, or the missing `vd_index` in FTX records.

---

## What We Learned

**1. Persona diversity matters more than persona accuracy.** We don't know
if a real XFS maintainer would phrase things exactly this way. But having a
"XFS Reviewer-shaped" reviewer who thinks about extent trees and xfstests
catches different bugs than a "Concurrency Engineer-shaped" reviewer who thinks
about RCU and memory ordering. The *framing* drives the *analysis*.

**2. Let them read source, not just diffs.** The most valuable findings
came from agents who went beyond the diff and read the surrounding code.
Block Reviewer reading `advfs_recovery.c` is what found the vol1/log_vol
inconsistency. Fuzzing Reviewer reading `advfs_super.c` top-to-bottom is what found
the `vd_count=0` boundary bug. Give them enough turns to explore.

**3. Don't underestimate "irrelevant" expertise.** We almost cut the block
layer maintainer from a filesystem review. He found the worst bug. Domain
boundaries are where the most interesting defects live — the block/FS
interface, the VFS/page-cache boundary, the userspace/kernel ABI surface.
Reviewers who straddle those boundaries see things that pure FS experts
miss.

**4. Arguments between AI agents are productive.** Seven agents flagged the
`pr_warn_once` format as a bug. One traced through the macro and proved it
correct. All retracted. This is exactly how real LKML review threads work —
someone raises a concern, someone else investigates deeper, the thread
converges on truth. The format (parallel independent reviews + consolidated
summary) naturally produces this dynamic.

**5. $96 for 24 findings is absurdly cheap.** A single senior kernel
developer reviewing this patch set for a day would cost $800-1500 in
salary. We got 14 independent perspectives, 3 critical bugs, and
actionable fix suggestions for the cost of a nice dinner. The
critical-bug-per-dollar ratio is hard to beat.

---

## Do You Actually Need 14 Reviewers? (The Overlap Analysis)

The obvious question: are we burning money on redundant reviews? If 10
reviewers flag the same bug, that's 9 wasted reviews for that bug. We
analyzed the overlap across all 24 issues from the r2 consolidated matrix.

### How Issues Distribute by Overlap

| Overlap Level | Issues | What This Means |
|---------------|--------|-----------------|
| **Unique** (1 reviewer only) | 3 | Would be completely missed with fewer agents |
| **Low overlap** (2-3 reviewers) | 7 | At serious risk of being missed |
| **Medium overlap** (4-6 reviewers) | 7 | Some redundancy, but not excessive |
| **High overlap** (7+ reviewers) | 7 | Clear consensus — high confidence these are real |

The high-overlap items are exactly what you'd want: the 2 Critical bugs
(recovery log routing, `vols[256]` allocation) were flagged by 9-10
reviewers. That's not waste — that's **confidence**. When 10 out of 13
reviewers independently flag the same line, you know it's a real bug, not
a style nitpick.

The interesting value is in the long tail:

- **3 unique issues** found by only one reviewer: `set_blocksize` on
  secondary volumes (only XFS Reviewer — an XFS-focused persona who knows block
  device setup rituals), hardcoded `vd_index=1` in FTX records (only
  Kernel Engineer), stray `#include <linux/falloc.h>` (only Iomap Reviewer).

- **7 low-overlap issues** found by only 2-3 reviewers: dead `bmt_blk`
  store (Linux Maintainer + Folio Reviewer), uninitialized mutexes in unused vol slots
  (Fuzzing Reviewer + Security), iomap RCU data race (Linux Maintainer + Folio Reviewer + Logging Reviewer),
  SBM recovery ignoring vd_index (B-tree Reviewer + Btrfs Reviewer + Logging Reviewer).

These 10 issues would be at high risk of being missed with a smaller panel.

### Per-Reviewer Value

| Reviewer | Issues | Crit | High | Unique* |
|----------|--------|------|------|---------|
| Iomap Reviewer | 13 | 2 | 3 | 2 |
| Fuzzing Reviewer | 12 | 2 | 3 | 2 |
| Logging Reviewer | 11 | 2 | 1 | 1 |
| Kernel Engineer | 11 | 1 | 2 | 2 |
| Linux Maintainer | 10 | 2 | 2 | 1 |
| Btrfs Reviewer | 10 | 2 | 3 | 1 |
| Ext4 Reviewer | 8 | 1 | 0 | 0 |
| Folio Reviewer | 8 | 1 | 0 | 2 |
| B-tree Reviewer | 7 | 1 | 3 | 0 |
| Security Researcher | 7 | 2 | 3 | 1 |
| Transaction Reviewer | 6 | 1 | 2 | 0 |
| Concurrency Engineer | 5 | 1 | 1 | 0 |
| XFS Reviewer | 3 | 1 | 1 | 1 |

*Unique = issues found by <=2 reviewers (likely missed with fewer agents)*

Iomap Reviewer is the coverage king (13 issues), Fuzzing Reviewer is right behind (12).
But XFS Reviewer, despite only flagging 3 issues, found one that **nobody
else caught** — the missing `set_blocksize` on secondary volumes. And
Folio Reviewer's 2 unique contributions (dead store, iomap RCU data race) are
both Medium severity bugs that could have shipped.

### Simulated Coverage: What If We Had Fewer?

We simulated coverage with subsets, choosing the most cost-efficient
combination:

| Panel Size | Issues Found | Critical | Cost (est.) | Missed |
|------------|-------------|----------|-------------|--------|
| 6 (generalists) | 23/24 (96%) | 2/3 | ~$39 | `set_blocksize` (Low) |
| 8 (+ XFS Reviewer, Btrfs Reviewer) | 24/24 (100%) | 2/3 | ~$52 | none |
| 10 (+ Ext4 Reviewer, Transaction Reviewer) | 24/24 (100%) | 2/3 | ~$65 | none |
| **14 (actual)** | **24/24 (100%)** | **2/3** | **~$91** | **none** |

Wait — why do all panels show only 2/3 Critical? Because the third
Critical bug from Round 1 — the **pin-page bdev collision** — was already
*fixed* before Round 2. It doesn't appear in the r2 issue matrix. It
appears in the **praise section**. And it was found by one reviewer: Block Reviewer.

### The Multi-Round Effect

This is the data that made us reconsider the whole "14 is too many"
question.

**Round 1** ran with only 4-5 successful reviewers (the rest hit API rate
limits — we hadn't added staggered launches yet). Block Reviewer was one of the
successful ones. He found the pin-page bdev collision: a silent data
corruption bug where two volumes with the same logical page offset would
return each other's buffer_heads from the transaction dedup cache.

We fixed it. Between Round 1 and Round 2, we also fixed the SBM error
path leak he flagged, and addressed the `kzalloc` → `kvzalloc` concern.

**Round 2** ran with 13/14 successful reviewers (Block Reviewer hit the turn limit
this time — the irony). The r2 consensus matrix doesn't mention the
pin-page bug at all. Instead, 8 reviewers *praised* the fix. The
`bh->b_bdev` comparison in `advfs_ftx_pin_page` is now listed as one of
the best things about the patch.

If we hadn't run Round 1 — or if Block Reviewer had been one of the 10 agents that
failed to rate limits — that bug would have shipped. It's invisible in the
diff if you don't understand block device semantics.

### The Verdict on 14 vs 6

**6 reviewers catch 96% of issues and all Critical/High bugs** — if you
pick the right 6. That's probably the right choice for routine reviews of
well-understood code.

**14 reviewers are worth it when:**
- The code touches multiple subsystems (VFS + block + page cache + recovery)
- You're writing a new filesystem, not modifying an existing one
- The cost of a missed bug is high (kernel data corruption)
- You're running multiple rounds (each round fixes bugs from the previous)

For $91 we got 24 independent findings, 7 with strong consensus, 10 that
would be at risk with a smaller panel, and the confidence to know that
when the summary says "Conditional ACK," it means 13 AI reviewers looked and
agreed — not that one reviewer glanced at the diff.

The extra $52 (14 vs 6 agents) bought us *coverage confidence*, not just
more issues. It's the difference between "one person didn't see a problem"
and "thirteen people didn't see a problem."

---

## The Lucky 7: What We're Doing Next

Based on this analysis, we changed the default behavior. The script now
maintains a full roster of 14 reviewer personas but **randomly picks 7
for each run** — the "Lucky 7."

```bash
# Default: randomly pick 7 reviewers
./run_kernel_review.sh --branch kernel/phase4-domain-layer "Review Phase 4.1"

# Full roster for critical merges
./run_kernel_review.sh --all --branch kernel/phase4-domain-layer "Full review"

# Custom count
./run_kernel_review.sh --reviewers 10 --branch kernel/phase4-domain-layer "Extra coverage"
```

The math supports this:

| Panel | Coverage | Est. Cost | Missed |
|-------|----------|-----------|--------|
| 7 random | ~96-100% | ~$45 | 0-1 Low/Nit items |
| 14 full | 100% | ~$96 | none |

But here's why random is *better* than a fixed subset of 7:

**Each run gets a different combination.** Run it 3 times across
development (design review, implementation review, pre-merge review) and
you've covered ~12-13 unique reviewers across the runs. The issues that
are universally visible (Critical/High) will be caught every time. The
subtle ones (Low/Nit) will be caught by whichever specialist happens to
be in that run's draw.

It's like jury selection — you don't need 14 jurors for every case, but
you want each trial to draw from the full pool. Over multiple trials, you
get complete coverage.

The metadata is saved in each review directory (`run_metadata.txt`) so you
always know exactly who reviewed what:

```
date: 2026-04-04
branch: kernel/phase4-domain-layer
selection: random (7 of 14)
reviewers:
  - Concurrency Engineer (concurrency_engineer, effort=max)
  - Linux Maintainer (linux_maintainer, effort=max)
  - Block Reviewer (block_reviewer, effort=max)
  - Ext4 Reviewer (ext4_reviewer, effort=max)
  - Logging Reviewer (logging_reviewer, effort=max)
  - B-tree Reviewer (btree_reviewer, effort=medium)
  - Fuzzing Reviewer (fuzzing_reviewer, effort=max)
```

For critical merges (`--all`), the full 14-person panel is still there.
For routine reviews, the Lucky 7 gives you 96%+ coverage at half the
cost, with different eyes each time.

---

## The Script

The review script (`run_kernel_review.sh`) is ~1000 lines of bash that
orchestrates the full pipeline:

1. Parse args (branch, base, model, stagger, retries, reviewers)
2. Randomly select N reviewers from the full roster (default: 7)
3. Auto-version review directory (`_r2`, `_r3` on repeat runs)
4. Launch agents with staggered starts and retry-on-failure
5. Wait for completion with per-agent timing
6. Run Sonnet summary agent to consolidate all reviews
7. Generate cost & timing report with per-agent breakdown
8. Run Haiku executive summary (terminal-formatted, ~$0.01)
9. Launch HTML review server on port 8787

It's open to run on any git branch against any base. The reviewer personas
are the only filesystem-specific part — swap them out and it works for any
domain.

---

*Next up: fixing the 3 critical bugs, then running the Lucky 7 again.
Different draw, different eyes, same codebase. And yes — Block Reviewer is still in
the pool. At max effort. He earned it.*
