# A model of the log of version 5

This is a simulator that cuts the power at any step, and two things that it can
run:

- `ksim` has the log of the module, `advfs-linux/module/advfs_log5.c`, with a
  small replacement for what it needs of the kernel (`module5.c`, `kernel5.h`).
- `sim` has a small model of the log, `log5.c`. It was there first, to find gaps
  in the design, and it is easier to change.

Both use the same code for segments, anchors, the scan and the replay,
`lib/advfs/advfs5_log.c`, and for what may be written when,
`lib/advfs/advfs5_run.c`. `tests/logsim` is the simulator for the log of version
4.

    sh tests/log5sim/build.sh /tmp/log5
    sh tests/log5sim/run.sh /tmp/log5/sim 400000      # must print "no failures"
    sh tests/log5sim/run.sh /tmp/log5/ksim 400000     # and here too
    ASAN_OPTIONS=detect_leaks=0 /tmp/log5/sim-san 1 1000
    ASAN_OPTIONS=detect_leaks=0 /tmp/log5/ksim-san 1 1000
    /tmp/log5/sim -v 4336                             # trace of one history
    sh tests/log5sim/mutants.sh /tmp/log5m            # does it find bugs?
    tests/log5sim/module-mutants.py /tmp/log5k        # and in the module?

Mutants 19, 20 and 29 of the module are rare: about 30 of 1,000,000 histories find
19 and 20, and only about one finds 29.

## What a history is

A seed is one history: a ring of 32 to 640 pages, an alignment unit of 4, 16 or
64 KiB, 1 to 4 segments at a time, and 2 to 9 mounts. A mount has up to 400
transactions over 48 blocks. They change metadata, allocate and free blocks, and
write file data into blocks that were metadata before. Segments, blocks that go
to their place, and moves of the tail come in any order, and in one of four
histories the batches fill the ring completely.

Writes can be under way at the same time and arrive in any order. Without FUA
they stay in the cache of the device until a flush. A power cut can come at each
of these steps, also in a recovery. Every write that is not durable is then lost,
or there, or some of its sectors are, and a physical sector of the log can have
any contents or give a read error.

One of three crashes is a reset that keeps the drive running. Then nothing in its
cache is lost, and what was under way can be there, but the next power cut can
still take it away. The next mount reads it like all the rest.

After each mount and each power cut, recovery runs three more times on a copy:
without anchor A, without anchor B, and with damage in the log, which is a wrong
byte or a read error. The blocks must be as after the last transaction in the
log, and that must not be older than the last one that was durable. Each block
must have the number of the segment with its last change. With the damage, the mount must be
refused if anything on the disk says that the segment was durable, and otherwise
the log ends in front of it. That can only be so for as many segments at the end
as can be under way at a time.

In half of the histories of `ksim`, a part of the blocks is on a second volume with a
cache of its own. `sim` has one volume.

In `ksim`, some histories have only 12 blocks, so that a block is freed and used
again while segments with its older contents are still under way.

## What ksim has more

The work that the module queues, programs that wait in fsync, and the
transactions are threads. One runs at a time, and another one can go on at each
lock, each wait and each I/O. In some histories a write or a flush fails, and then
the module must stop, free everything, and leave a disk that the next mount can
use. A mount can run out of memory. One of three mounts on a copy is read-only: it
must not write anything, and the blocks in memory must be right.

In half of the transactions, most changed blocks are given to the log as the module does
it for transactions that run side by side: only as the parts that were changed, in one
list for all blocks. The rest of the copy is filled with trash.

It also checks that a buffer does not change while it is written, that a block
that is given back is not needed by a replay, that all file data from before an
fsync are durable after it, and that nothing is left after an unmount.

In between, somebody else reads blocks of the device into their buffers, as a
backup of the device or a search for filesystems does.

The mount can also be made read-only and writable again. In some of these cases the log
on the device is another one by then, because it was mounted somewhere else or an older
copy came back. Then it must stay read-only and must not write anything.

When a mount begins a new epoch, all blocks that its replay has written must be durable
on every volume. The first segment of the epoch is written after a flush of all
volumes too, so without this check nobody would notice if one of the two flushes was
missing.

The work that moves the tail must be queued as soon as the ring is half full, and
while any block is not in its place. An fsync that failed must not be followed by
one that succeeds. Now and then the filesystem is shut down, and the next mount
has to go on from there.

It does not see what depends on the memory model of the processor, or a missing
wake-up. Nor does it see a record for a block outside the volume, as nothing writes one.

## Rules that the design did not have

The simulator found the first one, and it has failures without the second
(mutants 4 and 18), the fourth (20), the fifth (1) and the sixth (26). The third
comes from writing the model, and the last three from reviews.

1. **A block goes to its place only when something durable says that the segment
   with its last change was durable.** That is a later segment, or the anchors,
   which have a new field for it. With damage in the last segment, the log ends
   in front of it. Blocks with changes from it that were in their place already
   were then newer than all others, and nothing noticed. The same is so for a
   freed block that gets file data.
2. **Recovery writes both anchors before anything else**, the worse one first,
   with the number of the last segment. The design had that only for an anchor
   that is not valid. But if they are different, the new epoch can begin in a
   part of the ring that the older anchor still leads to, and a torn write of the
   newer one then leaves no log.
3. **A batch is opened only when there is room for the largest segment.** Nothing
   is open then, so all blocks can go to their place and the tail can move to the
   newest segment. Otherwise a block that the open batch changes can hold the
   tail, and the batch waits for the room behind it forever.
4. **A recovery flushes the device of the log before it writes anything.** After a
   reset that keeps the drive running, it can read a segment that is only in the
   cache. Its anchors say that this segment was durable, and after a power cut
   they would refuse a healthy volume.
5. **The search behind a missing segment looks at the whole ring up to the tail.**
   The design had a distance of as many largest segments as can be under way at a
   time. The segment at that distance does know of the missing one, but it can be
   torn itself, and the next one that knows is further away.
6. **A read error in what was durable refuses the mount, and one behind it does
   not.** A drive can answer with an error after a torn write.

## Limits

There is one open batch, and blocks of 4 KiB. In `sim` there is one
thread, anchors are written while nothing else begins, no write fails, and blocks
are not carried forward. There is no fast commit. The unit is never smaller
than a physical sector of the drive. The module checks that at a mount.
