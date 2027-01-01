# Simulator for the log of Tru64

Runs the code of the kernel module that changes metadata of Tru64 volumes in
userspace: `advfs_tru64_jnl.c` with the transactions and the log,
`advfs_tru64_buf.c` with the pages in memory, and `advfs_tru64_log.c`, which
replays the log. After random crashes it checks what the replay finds.

## Use

    sh tests/t64sim/build.sh /tmp/t64sim
    sh tests/t64sim/run.sh /tmp/t64sim          # must print "no failures"

    /tmp/t64sim/sim 1 10000                     # seeds 1 to 10000
    /tmp/t64sim/sim 1062 1 v                    # a single one, with a trace

`sim-few` keeps few pages in memory and writes few of them to their places at
once, so the limits for that are reached. `sim-san` has the address and undefined
behaviour sanitizers.

Every simulator invocation first checks replay writeback with a clean buffer
and a pinned buffer. It checks the XArray lock at lookup, buffer lifetime at
unlock, unlocked I/O, an I/O failure, retry and reclamation. Run just this
check with `/tmp/t64sim/sim-san 1 0` after building. This is a deterministic
ownership check. Concurrent reclaim still needs kernel testing.

## What a history is

A seed is one history: one or two volumes with a log of 512 pages, and up to 160
pages of metadata of all kinds of files that the log can have. The log is empty
at first, or it has a record with any number, often one that wraps around soon.

Then the domain is mounted and used up to six times. A transaction changes up to
24 pages, and some of them put new file data on a volume first. Some free file
data of an earlier transaction. When the module gives that place back, new data
of another file is written there at once. Some transactions are alone: after
their commit all changes must be durable and in their places. Some are given
up. While the log waits for I/O, other transactions go on. Now and then there is a
sync, or pages are taken out of memory. Most mounts end with a crash, which can
also be in the replay. Writes that no flush has followed are then on the disk,
or lost, or some blocks of 512 bytes of them are there.

After that the metadata must be as they were after one of the transactions, and
not before the last one that a sync has made durable. File data that belong to
these transactions must be there, unless one of them has freed it. In between, some allocations and some writes
fail. After a failed write nothing may change any more, and the next mount has to
be as good as after a crash.

Each page of the log is checked too: Tru64 stops with a panic if a recovery
needs half of the log or more.

## A damaged log

After some crashes one of the last pages of the log is damaged. The simulator
counts how often pages go back to older contents although the disk had all
changes, and how often the replay says so.

Then a page next to the damaged one is made to look as if Tru64 had written it,
with a second record behind the one of the module. This is done once with the
page in front of it and once with the page behind it. Then the replay must find
exactly what a second build of the replay finds that only has the rule of
`fsck_advfs`. `build.sh` makes that build, as `t64_replay_fsck()`. If the replay
begins behind the changed page, it must find what it found without the change.

When the damaged page is two pages before the newest page, the newest page
loses its last block too. The page before it is then the newest complete one.
Tru64 can write many small records to a page, up to 87. So the record on the
newest page gets a later LSN, as if the page before it were full of small records
and more were in front of it. The replay must find the same as without that. It
looks as many LSNs ahead as two full pages can have, as `fsck_advfs` does.

## Limits

There is one thread. Another transaction can come only where the log waits for
I/O, and it is never an alone one. Pages of metadata always belong to the same
file and are never freed. Only file data is freed. The bitmap, extents and
quota of `advfs_tru64_space.c` are not run here. Where the pages of a file are
comes from the simulator, not from mcells. The replay is ours: the
recovery of HP's kernel is compared with it on whole volumes.
