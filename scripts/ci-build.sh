#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
out=${EVIDENCE:-evidence}/$1
mkdir -p "$out"
{
    git rev-parse HEAD
    git status --short --untracked-files=no
    uname -srmo
    gcc --version
    dpkg-query -W
} > "$out/environment.txt"
run() {
    printf '%q ' "$@"
    echo
    "$@"
}
{
    case "$1" in
    userspace)
        run make all
        run make test
        ;;
    tru64)
        # All parts below, one after the other
        for part in copy repair tools sim; do
            EVIDENCE=${EVIDENCE:-evidence} run bash "$0" "tru64-$part"
        done
        ;;
    tru64-copy | tru64-repair | tru64-tools)
        # tmpfs supports the complete set of attributes on the salvage target.
        # Keep the large mkfs reference images on disk.
        run make -j2 -C tests/tru64-image "check-${1#tru64-}" \
            SEED=1 RUNS=20 DUMPS=10 SALVAGE_TMPDIR=/dev/shm
        ;;
    tru64-sim)
        dir=$(mktemp -d)
        run sh tests/t64sim/build.sh "$dir"
        run env JOBS=2 sh tests/t64sim/run.sh "$dir" 800 1
        ;;
    kernel)
        dir=$(mktemp -d)
        run pahole --version
        run bash scripts/ci-headers.sh "$dir"
        run make -C advfs-linux/module KDIR="$dir/usr/src/linux-headers-6.18.15+deb13-amd64" -j2
        run test -s advfs-linux/module/advfs.ko
        run sha256sum advfs-linux/module/advfs.ko
        ;;
    *) exit 2 ;;
    esac
} 2>&1 | tee "$out/build.log"
if [[ $1 == userspace ]]; then
    while read -r name; do
        cp "/tmp/$name.log" "$out/"
    done < <(sed -nE "s/^ +([a-z0-9_]+): +(PASS|SKIP)$/\1/p" "$out/build.log")
fi
