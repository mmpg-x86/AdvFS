# Journal simulator

Runs `advfs_log.c` and `advfs_recovery.c` of the kernel module in userspace,
and checks what a recovery finds after random crashes. It needs no kernel and
no virtual machine, and does thousands of mounts a second.

The files come from two commits, the "new" and the "old" module, so that it
also shows whether one can read the log of the other. Volumes that an older
module has written must keep working.

## Use

    sh tests/logsim/build.sh /tmp/logsim          # working tree against 41b2490
    sh tests/logsim/build.sh /tmp/logsim HEAD~2   # another commit as the new one
    sh tests/logsim/run.sh /tmp/logsim/sim        # must print "no failures"

    /tmp/logsim/sim 1 10001                       # seeds 1 to 10000
    /tmp/logsim/sim -v -s end 1062141             # trace of a single one

`sim` without arguments lists the options. A failure is printed as

    FAIL seed 1062141 mount 4: transaction 119, must be 147 to 149

The metadata are then those of transaction 119, or of none at all, while 147 was
the last that a sync had made durable, and 149 the last one written. An error or a
warning of the module is a failure too, because nothing fails here.

`sim-san` has the address and undefined behaviour sanitizers. Set
`ASAN_OPTIONS=detect_leaks=0`: a crash is a `longjmp` out of the module, which
does not free its memory.

## What a history is

A seed is one history: a log of 40 to 512 pages, sectors of 512 or 4096 bytes,
and 2 to 10 mounts, each with the old or the new module. A mount does up to 300
transactions over 48 metadata blocks, with syncs and with metadata written
early. Most of them crash in a write to the log, in zeroing it, or in a flush
of the metadata, and any part of the sectors of that write can be lost. The
recovery can crash as well.

The device has a cache. A write without `REQ_FUA`, zeroing, and metadata stay in
it until the next flush, and at a crash each of them is on the disk, or lost, or
some of its sectors are. This is also so for a crash right after an unmount.

Before every mount, a full recovery runs on a copy. The metadata must then be
as they were after one of the transactions since the last sync.

## Seeds that have found bugs

They fail with 2e2813d as the new module:

    sim -s end -w old-first -m 90325     # page 0 keeps a high number
    sim -s end -m 2090805                # the last mount is not looked for
    sim -s end 1062141
    sim -m 74345

5037 failed with a first version of the fix. Changes to `sim.c` must not change
the order of the random numbers, or these seeds become other histories. What the
cache loses has its own random numbers for that reason.

## Changes to the recovery

Logs that older modules have left can be ambiguous, and a new rule can make rare
cases worse. With `-w old` only the old module writes the log, and the new one
reads a copy before every mount. So two new modules get the same logs, and the
one with the change must not have failures that the other does not have:

    build.sh /tmp/before HEAD~1; build.sh /tmp/after HEAD
    for d in before after; do
            /tmp/$d/sim -w old -c -s end 1 40001 | grep ^FAIL > /tmp/$d.txt
    done
    diff /tmp/before.txt /tmp/after.txt

Do that with 41b2490 and 1d1c797 as the old module, and with all kinds of `-s`.

## Known failures

Without `-w`, the old and the new module take turns. The old one has bugs that
the new one cannot make good: it uses numbers again after they wrap, for
example. They are rare, about 1 in 25,000 histories, or 1 in 500 with 41b2490
and `-w old -c -s end`. `run.sh` leaves these kinds out. Failures of the old module
itself are only counted. `sim -s low 5483` is a torn mark of a clean log that
cannot be told from a torn record.

## Limits

There is one thread. The redo records are only a block number and a value, so
directories, freed blocks and more than one volume are not covered. No
allocation and no I/O fails.

The file system's record of where the log is, is not there, so nothing shows if
the zeroing of a new log is flushed before that record is written. A sync with
nothing to write does not flush the device here.

When the modules take turns, a failure of the old one is only counted, also if
it was the new one that has written the log. Use `-w new` to see whether an old
module can read the logs of the new one; `run.sh` does.

If a commit uses something of the kernel that `kernel.h` does not have, the
build stops with an implicit declaration. Add it there.
