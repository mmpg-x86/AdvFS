<!-- SPDX-License-Identifier: GPL-2.0-only -->
# xfstests on version 5 of the format

State of 2026-12-26: Linux 7.4 development kernel, the group `auto` of `generic`,
801 tests, one VM for each. Version 5 is experimental, and so are its numbers.

| Blocks | Kernel | Code | Pass | Fail | Not run |
|---|---|---|---|---|---|
| 4 KiB | without debug options | `m/v5-memory` 26eef226 | 508 | 0 | 293 |
| 4 KiB | KASAN, lockdep, kmemleak | `m/v5-txn-rest` abc3f487 | 507 | 0, and 1 over its time | 293 |
| 16 KiB | without debug options | `m/v5-memory` 26eef226 | 496 | 1 | 304 |
| 64 KiB | without debug options, 8 GiB of memory | `m/v5-memory` 26eef226 | 491 | 3 | 307 |

## How to repeat it

The tests are those of xfstests commit 7164121 with `tests/xfstests-advfs.patch`, built
with liburing. `mkfs_advfs` has to know `-x v5`. The VMs need 16 GiB for each of their disks,
as image files that are sparse, and with blocks of 64 KiB 8 GiB of memory.

```sh
ADVFS_ANY_KERNEL=1 ADVFS_FORMAT="-x v5 -b 4k" XFSTESTS_DIR=<built xfstests> \
    scripts/qemu-xfstests.sh -j 20 -t 3600 -s 16G -o <results> \
    <bzImage> <advfs.ko> -g auto
```

`ADVFS_ANY_KERNEL=1` is for a kernel without debug options. `QEMU_MEM=8192` gives a VM
more memory. `<results>/summary.txt` has a line for each test. With 20 VMs it takes about
ten minutes without debug options, and some hours with KASAN, where 558 needs `-t 7200`.

## Tests that fail

| Test | Blocks | Reason |
|---|---|---|
| generic/042 | 16, 64 KiB | It makes a filesystem of 25 MiB. The smallest log is 8 or 32 MiB with these blocks, and mkfs wants a volume of four times that, 32 or 128 MiB. |
| generic/500 | 64 KiB | A thin pool is full. The part of the log that was never written needs new space in it, so the log cannot go on. |
| generic/563 | 64 KiB | As 042, with a filesystem of 64 MiB. |
| generic/751 | 64 KiB | Fails with 3 GiB of memory and passes with 8 GiB. A block needs 16 pages in a row in memory. If the kernel finds none, the write fails with ENOMEM, and the kernel log has "page allocation failure". That still happens with 8 GiB, but the test does not look at it. XFS with blocks of 64 KiB does the same under this load. |
| generic/558 | 4 KiB, KASAN | Passes with a longer limit, after 70 minutes (`m/v5-memory` 26eef226). It makes 1.8 million files in one folder and removes them, which takes two and a half minutes without debug options. The kernel says that processes waited for more than a minute. |

With blocks of 64 KiB, use at least 4 GiB of memory. Even with more, a write can fail with
"no memory" when memory is fragmented, as on XFS with blocks of that size. Blocks of 4 KiB
do not have this problem.

## Tests that are not run

These are for 4 KiB. The features of the first part are planned, except DAX.

**Shared blocks (reflink, dedupe), 199 tests:**
110 111 115 116 118 119 121 122 134 136 137 138 139 140 142 143 144 145 146 147 148 149
150 151 152 153 154 155 156 157 158 159 160 161 162 163 164 165 166 167 168 170 171 172
173 174 175 176 178 179 180 181 182 183 185 186 187 188 189 190 191 194 195 196 197 199
200 201 202 203 205 206 216 217 218 220 222 227 229 238 242 243 253 254 259 261 262 264
265 266 267 268 271 272 276 278 279 281 282 283 284 287 289 290 291 292 293 295 296 297
298 301 302 303 304 305 326 327 328 329 330 331 332 333 334 352 353 356 357 358 359 370
372 373 374 387 407 408 414 415 447 457 458 463 493 501 513 514 515 516 517 518 540 541
542 543 544 546 559 560 561 562 578 588 612 628 630 648 649 651 652 653 654 655 657 658
659 660 661 662 663 664 665 666 667 668 669 670 671 672 673 674 675 702 733 734 802 807
809

**Encryption, 28 tests:**
368 369 395 396 397 398 399 419 421 429 435 440 548 549 550 580 581 582 583 584 592 593
595 602 613 621 693 739

**fs-verity, 13 tests:**
572 573 574 575 576 577 579 624 625 692 788 808 810

**Exchange of contents between files, 20 tests:**
709 710 711 712 713 714 715 716 717 718 719 720 721 722 723 724 725 726 727 752

**DAX, 7 tests:**
413 462 470 605 606 607 608

**Atomic writes, 10 tests:**
765 767 768 769 770 773 774 775 776 778

**Single ones, 16 tests:**

| Test | Reason |
|---|---|
| 026 | no limit to the number of ACL entries that the test knows |
| 223 | mkfs has no options for the geometry of a RAID |
| 487 | no log on a device of its own |
| 519 | FIBMAP is not supported, as it cannot name a volume |
| 525 | needs a file of 2^63 - 1 bytes; ours end at the last whole block before that |
| 556 | no names without regard to upper and lower case |
| 565 | no copy_file_range() between two filesystems |
| 570 | the kernel of the test has hibernation to a swap file |
| 614 | needs delayed allocation, which AdvFS does not have yet |
| 641 | the test does not know how AdvFS is made with a block size |
| 700 | needs a kernel with SELinux |
| 744 | two filesystems with the same id cannot be mounted |
| 766 | no log on a device of its own |
| 781 | needs a zoned disk |
| 783 | no names without regard to upper and lower case |
| 793 | needs a zoned disk |

Blocks of 16 KiB add 11: swap files (472, 494, 495, 496, 497, 554, 569, 636, 643) and
503 need blocks as large as a page, and 031 blocks of 4 KiB. Blocks of 64 KiB
add these and 204, 536 and 735, whose filesystems are too small for them.
