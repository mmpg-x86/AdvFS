# AdvFS releases and test evidence

AdvFS is experimental. No supported release exists. Development branches,
CI builds and successful tests carry no support commitment. Use disposable
images in a VM and keep verified backups. Leave real volumes read-only.

## Experimental releases

Use an annotated tag such as `v0.1.0-rc.1` and mark the GitHub release as a
prerelease. A maintainer reviews the exact commit and the checks below before
tagging. Document the tested kernels, tools, read and write operations by
layout, known defects, recovery steps and unsupported features. Disclose
any failed or skipped tests. Keep `tru64_write` test-only. State explicitly
whether mkfs needs `-T` for Tru64. Keep paused v5 results separate.

## Supported releases

Use a signed tag such as `v1.0.0` only after a maintainer records approval.
Publish the supported platforms, format versions, allowed operations,
maintenance period, reporting contact, upgrade and rollback instructions.
Require passing CI and VM tests for the declared matrix, recovery and repair
evidence, independent compatibility checks for every claimed writable format,
and no unresolved data loss, corruption or memory safety issues in scope.
Account for every xfstests failure and skip. Document out-of-scope cases.

Never move a published tag. If a serious regression appears, flag the release,
publish recovery guidance and issue a corrected version after retesting.

## Evidence for either channel

The Actions workflow runs three isolated jobs on pull requests, pushes to main
and manual dispatch. Each uploads a build log and environment record for
30 days, including failed builds that reached the script. Kernel compilation
does not test a mounted filesystem. Run mount tests only in a disposable VM.
For local reproduction, use three fresh checkouts on Debian 13 amd64. Install
the packages listed in [the workflow](../../.github/workflows/ci.yml).
Run one command per checkout because the two builds share object paths.

```sh
bash scripts/ci-build.sh userspace
bash scripts/ci-build.sh kernel
bash scripts/ci-build.sh tru64
```

The kernel job extracts checksum-pinned Debian 6.18.15 headers and kbuild
without installing or loading the module. Save the runner image digest and
package versions when reproducing a release. The base image can change.

Before CI artifacts expire, attach reviewed logs, source commit, toolchain,
kernel config, reproduction commands, test versions, fixture provenance,
seeds, pass/fail/skip lists and SHA256SUMS to the release. Include VM and
power-cut results separately. Exclude personal data and private volume images.
Verify downloads against the checksums. Record gaps in the release notes.
