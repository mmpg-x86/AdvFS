# AdvFS stability roadmap

The first release criterion is that people can still read their older Tru64
volumes. A regression in file contents, names, metadata, recovery or read-only
behavior blocks release. A faster v5 build cannot offset a failed legacy test.
This sequence refines the [Linux roadmap](linux_production_roadmap.md).
It sets no release dates and does not enable writes.

## Evidence by layout

| Layout | Required behavior | Evidence still needed |
|---|---|---|
| Tru64 v1 | Refuse by default. Warn and stay read-only with experimental enabled. | An authentic field-test image. Changing a v2 header tests only the option. |
| Tru64 v2 | Keep read-only. Check old fragments and partially upgraded domains. | An authentic v2 image. Generated cases cannot establish interoperability. |
| Tru64 v3 | Keep read-only while qualifying v4 writes. Preserve fragments and extent maps. | More aged volumes, interrupted upgrades and replay cases. |
| Tru64 v4 | Default read-only. Keep tru64_write confined to tests on disposable copies. | Independent recovery, write and remount evidence from Tru64. |
| Private test v4 | Label separately. Use mkfs_advfs -T for the Tru64 layout. | Run xfstests on the Tru64 layout and document migration before retirement. |
| Refresh v5 | Preserve the paused branches. Require refusal without mutation on main. | A separate qualification matrix before resuming. Never silently upgrade a legacy volume. |

## Order of work

1. **Protect existing data.** Keep the known buffer lifetime problem in
   [the write path](tru64_layout.md#the-eleven-pieces) first in the kernel
   queue. Require VM evidence under KASAN and lockdep before expanding writes.
   Run the legacy image and signature refusal suites on every format change.
2. **Verify recovery independently.** Compare library log records with HP
   recovery, including torn pages and power loss. Check bytes before and after
   every read-only test. Finish non-writing fsck checks before enabling repair.
3. **Complete v4 on disposable images.** Qualify allocation, truncate, holes,
   quotas and metadata growth before directory changes. Check out-of-space
   recovery. Run the first Tru64 xfstests after create and unlink work. Then
   address clones, directory indexes, properties, fragments, multiple volumes
   and stripes. Keep unsupported domains read-only. Leave v3 writes until last.
4. **Qualify a release.** Repeat on real images, compare the results with
   Tru64 and publish failures, skips and configuration alongside successes.
   Require the [release policy](../process/release-policy.md) before claiming
   support. Revisit the [v5 refresh](format_v5.md) separately.

## How to reproduce the evidence

- In a clean Debian 13 checkout run `bash scripts/ci-build.sh tru64` with
  2 GiB available in /dev/shm. Only the salvage test uses tmpfs so it can
  preserve all 25 attributes on one file. Keep mkfs on disk. CI exercises
  generated v2–4 fixtures and 800 simulated histories. These are userspace
  checks. They cannot certify kernel mounts or HP recovery.
- For a local independent check, use an unmodified checkout of
  [aspann/advfs-fuse](https://github.com/aspann/advfs-fuse/tree/328fb34e692a9f6409d127c13e11643137a80d5d)
  at that revision. Install zstd and build the salvage tool. Do not commit
  or upload the original images or extracted files.

  ```sh
  make -C tests/tru64-image fsck_san
  python3 tests/tru64-image/check-public.py /path/to/advfs-fuse tests/tru64-image/fsck_san
  ```

  The local run checked six domains and eight unchanged source copies.
  Twelve recorded POSIX checksums and sizes matched for single-volume and
  clone files. The two striped domains have a presence check only.
  All three v4 domains returned status 4 with the expected log warning.
  Salvage cannot replay the log and may miss recent changes.
- On the development host use [the VM runner](../process/devflow.md#testing)
  with matching kernels and modules. Start with old-volumes.sh and
  tru64-volume.sh, then run tru64-images.sh with generated fixtures. Run
  tru64-write.sh only on disposable copies. Split normal, debug, recovery
  and interoperability runs across the four NVMe drives using isolated
  workspaces and unique result directories. Start with sparse files.
  Raw partition mode discards data. Keep original images outside scratch
  space. Run performance benchmarks separately without competing workloads.
