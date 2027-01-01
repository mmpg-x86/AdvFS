# Test images in the Tru64 AdvFS layout

## Purpose and independence

`tru64fs.py` writes file domains in the original Tru64 on-disk layout,
versions 3 and 4, and version 2 as far as the number in the BMT pages goes:
Tru64 raises it to 3 in page 0 only (`bs_domain.c`), and accepts the 2 in the
others (`check_BMT_pg` in `bs_bmt_util.c`). `mktru64.py` defines the test cases. `check.py` checks an
image against itself. Each image comes with listings, so that the output of a
separately written reader can be compared with them.

The only source for the layout is the HP code in `advfs-bsd/legacy-msfs/dist`
(called `dist` below). The generator must stay independent of the readers:
do not read any Tru64 reader code, or its tests, when changing it, and do not
change it to agree with a reader unless `dist` supports the change. A mistake
on one side then shows as a difference.

These images are not real Tru64 volumes. What they share with real ones was
checked, see "Compared with real volumes".

## Tests

`make -C tests/tru64-image check`, or `make tru64` in the top directory, makes
the images in `images/`.  `test-salvage.py` compares what `fsck_advfs -S`
copies out with the listings.  `test-migrate.py` runs `advfs-migrate` on the
images.

`test-clone.py` makes the clones that are cut by an unfinished truncate, with
and without damage, and runs `fsck_advfs -S` and `-n`, `advfs-migrate` and
`advfsdb` on them.  There are 10 volumes, 5 each of versions 3 and 4, and the
contents are right.

Apart from this test, each word of the mcells of these files was changed, but
not the file sizes in the attributes, and `fsck_advfs -S` copied the files out.
In 32,239 runs no file was wrong without being named, except for one case in
each version: a permanent hole at the end of the map of a clone was made longer.
Nothing on the volume contradicts that.

## Usage

    mktru64.py [-l] directory [case ...]
    check.py [-c] volume-1 [volume-2 ...]

`mktru64.py -l` lists the case names. Without case names all cases are made, but
not the large ones and the clones that are not complete. The directory is
created if needed, and existing images are overwritten. Each volume is a 64 MB
sparse file, but those of `large-dirs` have 256 MB.

`check.py` takes all volumes of one domain, in order. It prints the number of
file sets and files and exits 0, or prints what failed and exits 1. Both
programs exit 16 on wrong usage.

With `-c`, for a volume after a crash, a file may have blocks behind its end.
In version 4 domains whose fileset is not a clone, `check.py` also compares the
quota files with what each user and each group has.

`check.py` shares the constants and assumptions of the writer. It shows that
an image is consistent with itself, not that the layout is right. It does not
replay the log.

## Cases

Each case exists as `v3-NAME` and `v4-NAME`.

| NAME      | Contents |
|-----------|----------|
| basic     | Empty, small and large files, directories, mode bits |
| frags     | Every frag size over many groups; freed slots used again |
| sparse    | Holes at the start, middle and end; a file that is only a hole |
| extents   | Two files grown in turns, 3 to 400 extents each |
| dirs      | Long names, many entries and links, removed entries, a page without names, deep path |
| special   | Symbolic links, device nodes, fifo, socket, hard links |
| proplists | Property lists from empty values to several mcells |
| sets      | Two file sets with mcells in the same pages |
| tags      | More than one tag page, freed tags, a grown BMT |
| volumes   | Two volumes, two file sets, files with storage on both |
| clone     | A file set, its clone, and changes after the clone was made |
| dirtylog  | Last changes only in the log; the volume is still mounted |

Cases with other names:

| Case | Contents |
|------|----------|
| v2-tags, v3-raised | `tags` with BMT pages of version 2, all or only page 0 raised |
| v2-frags | `frags` with frag groups of version 0 |
| v2-clone | A file set with such groups, its clone, and frags made after it |
| v3-raised-frags | The same, and new groups of version 1 after the raise |
| v2-small, v3-raised-small | The same with less in it, small with `xz` |
| v3-half-raised | `volumes` of version 2, only the first volume raised |

The large cases are only made if they are named:

| Case | Contents |
|------|----------|
| v3-large-dirs, v4-large-dirs | `dirs` with 20,000 names in one directory, with an index in version 4; a 256 MB volume |
| v3-cut-clone, v4-cut-clone | A clone, and a crash in the middle of two truncates of the original. The blocks that were cut off are in the list of deleted files, and belong to the clone (`create_xtnt_map_hdr()` in `bs_stg.c`, `xfer_xtnts_to_clone()` in `bs_delete.c`). The listing of the clone has `/cut` and `/cut2` as they are after the next mount by Tru64 |
| v3-stripe-clone, v4-stripe-clone | The same with striped files, files that were truncated twice, new pages in the original where the clone had data or a hole, and a permanent hole behind `maxClonePgs` (`stripe_clone()` in `mktru64.py`). Only `test-clone.py` uses it |
| v3-bad-clone-*, v4-bad-clone-* | The same with damage. `id`: the clone has 0 as its number. `orig`: it has 0 as the tag of its original. `list`: the list of deleted files goes nowhere |
| v3-many-volumes, v4-many-volumes | Four volumes, files with storage on all of them |

## Output files

`CASE.img`, or `CASE.1.img`, `CASE.2.img` and so on for a domain of several
volumes, are the volumes.
`CASE.SET.list` is written for each file set. It is sorted and has one line
per path, including `/`, `/.tags` and the quota files:

    path|type|mode|uid|gid|size|nlink|mtime|rdev or link target|md5

- `type` is `d`, `f`, `l`, `b`, `c`, `p` or `s`.
- `mode` is the permission bits as four octal digits.
- `mtime` is `sec.nsec`: the fields that are named for microseconds in
  `ods_tru64.h` have nanoseconds.
- The next field is `major:minor` for `b` and `c`, the target for `l`, and
  empty otherwise.
- `md5` is the checksum of the content of a regular file, empty otherwise.

`CASE.SET.xattr` is written only if the set has property lists. It has sorted
lines `path: name=0xhex`.

`dirtylog` has two listings. `CASE.dirty.list` is the state expected after
recovery: `/one`, `/dir` and `/dir/sub/large` have a new mode and uid.
`CASE.dirty.norecovery.list` is the state without recovery. No recovery has
been run on these images to confirm the first one.

## Where the sources leave something open

References are `file:line` in `dist`.

| Question | Reading used | Rests on |
|----------|--------------|----------|
| Quota file format | An entry for each id: 32 bytes in version 3, 48 in version 4, with the 512-byte blocks and files in use. The two quota files are not counted | `msfs/fs_quota.h` is empty; the entries are in `sbin/backup` of the same HP release, and the counts agree with volumes of Tru64 5.1B |
| Group of a file set and of its quota files | 1 and 20 | Volumes of Tru64 5.1B |
| `quotaStatus` | `QSTS_DEFAULT` without `QUOTA_ON` and the two `QUOTA_EN` bits; version 4 adds `QSTS_LARGE_LIMITS` | `fs/fs_dir_init.c:471-474`, `msfs/ms_osf.h:164-181`; the bits that are off: volumes of Tru64 5.1B |
| Quota grace times | 0 | Volumes of Tru64 5.1B |
| `rdev` | `major << 20 \| minor` | Comment above `bs_bfset_get_dev()`, `bs/bs_domain.c:6552`: the high 12 bits are the major number, the low 20 bits the minor one |
| Width of `time_t` | 32 bits | Comment at `bsIdT`: `struct timeval` is 64 bits, `msfs/bs_public.h:70` |
| File that begins with a hole | First extents `{0,-1},{n,-1}` | `bs/bs_create.c:650-655`, `bs/bs_stg.c:4123-4140`, `msfs/bs_ods.h:324` |
| Storage starts on another volume | First record has `xCnt` 1 with `{0,-1}`, then the chain | `bs/bs_create.c:650-655`, `bs/bs_stg.c:3423` and `3520-3557` |
| Index file name hash | `char` is signed | Hash: `bs/bs_index.c:909-929`, plain `char`. That `char` is signed on Alpha: no source found |
| `pl_namelen` | Includes the NUL | `osf/msfs_proplist.c:963-966` |
| Clean log | Volume state is dismounted and `crashRedo` of the last record points to itself | `msfs/bs_public.h:557`, `bs/bs_domain.c:4608`, `bs/ms_logger.c:1361-1372`, `bs/ftx_recovery.c:451` |
| `.tags` | Holds only `.` and `..` | `fs/fs_dir_init.c:546-550` |
| Copy on write for clones | One page at a time; the source copies up to 32 | `bs/bs_bitfile_sets.c:6593-6641` |
| `bs_bfs_clone()` | Copies `fragGrps`, not `freeFragGrps` | `bs/bs_bitfile_sets.c:5095-5096` |
| Removing a directory entry | Merges with free neighbours in the same 512 bytes | `fs/fs_dir_lookup.c:1920` and `2075` |
| Where storage starts | On a page boundary, also in version 3 with its clusters of 1 KB | The bitmaps of version 3 volumes of Tru64 5.1B, and `RBMT/BMT0 xtnt map has a LBN %d which is not on a page boundary` in `fixfdmn_rbmt.c` of the same HP release |
| BMT growth | `bmtXtntPgs` is 128 | `msfs/bs_bmt.h:32`, `bs/bs_init.c:570-571`, `bs/bs_bmt_util.c:2527` |
| Transaction ids, `fsDev`, domain ids, dates | Invented | Fields only: `bs/ftx_routines.c:398-402`, `msfs/bs_ods.h:490`, `msfs/bs_public.h:70` |

## Where the images differ from what the source would build

- Index trees are built in bulk, 300 entries per node. The source converts a
  one page directory into one node (`bs/bs_index.c:4286`), then inserts single
  entries and splits a full node of 510 (`bs/bs_index.c:1478`,
  `msfs/bs_index.h:264`).
- Clones are copied page by page, see the table above.

## Compared with real volumes

On 2026-12-24 `check.py` was run on volumes that Tru64 UNIX 5.1B made: a single
volume, a file set with a clone, and a domain of two volumes, each in versions 3
and 4. They are the test volumes of https://github.com/aspann/advfs-fuse. They
hold Tru64 software, so nothing from them is in this repository, and nothing may
be added.

All six pass every check, without a change of `check.py`: the reserved files,
free lists, storage bitmaps, tag directories, extent maps with their chains,
frag groups, directories and the clone. The content of all files with a recorded
`cksum` is right too, also in the clone.

The volumes have no index files, property lists, symbolic links, devices or logs
that need recovery, and their files are not striped. For these the sources are
the only proof.

On 2026-12-26 the images were given to HP's own `fixfdmn -n`, built for Linux
from HP's release of 2008. It refused most images of version 3, because the BMT
did not start on a page boundary there. That is corrected. It knows only
versions 3 and 4, and a BMT page with a 2 is a fault to it, so it still refuses
the images of version 2, `v3-half-raised` and `v3-raised-small`.

What was different, and what was done:

- Quota files are not empty, and changes of them go through the log
  (`dataSafety` is 2). Changed.
- Cell 0 of the reserved files has the record of `vfast` (22) on the volume with
  the log, and the root directory has the time of the last mount (251). `.tags`
  has no attributes for new files (16), and those of the root are before its
  `fs_stat`. Changed.
- The quota record has no grace times, and other status bits. Changed.
- `mcellCnt` is 0 for the file with the boot blocks and the superblock. Changed.
- Unused extents behind `xCnt` can have old content. A reader must not look at
  them.

## Not covered

- Striped files, apart from `stripe-clone`.  The generator makes them only
  there, with all stripes on one volume, and there is no image from Tru64 to
  compare with.
- How Tru64 itself made frag groups of version 0: only the code that reads and
  changes them is known.
- Deleting a file that a clone still shares. `unlink()` asserts against it.
