# A model of the log of version 5

The module does not have the log of version 5 yet. This is a small version of it
that runs outside the kernel, and a simulator that cuts the power at any step. It
is there to find gaps in the design before there is kernel code.

Segments, anchors, the scan and the replay are the code that the module will use,
`lib/advfs/advfs5_log.c`, and so are the rules for what may be written when,
`lib/advfs/advfs5_run.c`. The blocks and the writes in `log5.c` are only a model.
`tests/logsim` is the simulator for the log of version 4.

    sh tests/log5sim/build.sh /tmp/log5
    sh tests/log5sim/run.sh /tmp/log5/sim 400000      # must print "no failures"
    ASAN_OPTIONS=detect_leaks=0 /tmp/log5/sim-san 1 1000
    /tmp/log5/sim -v 4336                             # trace of one history
    sh tests/log5sim/mutants.sh /tmp/log5m            # does it find bugs?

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
must have the number of the segment with its last change. With the damage, the mount must be refused if
anything on the disk says that the segment was durable, and otherwise the log ends
in front of it. That can only be so for as many segments at the end as can be
under way at a time.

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

There is one thread, one volume, one open batch, and blocks of 4 KiB. Anchors are
written while nothing else begins. Blocks are not carried forward, there is no
fast commit, and no write fails. A read-only mount is not in it. The unit is never
smaller than a physical sector of the drive, which the module has to check.
