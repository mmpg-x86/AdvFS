#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Extract Debian 13 amd64 headers in a private build directory.
set -eu
mkdir -p "$1"
cd "$1"
while read -r checksum file; do
    curl --retry 3 -fsSL "https://snapshot.debian.org/file/$file" -o "$file"
    echo "$checksum  $file" | sha256sum -c -
    dpkg-deb -x "$file" .
done <<'PACKAGES'
1b19c975adf29e89c4cb2680e862db89b787fc5144a638b001854b075b4cc255 2e6c55044ad0ee9a8c87648b4982bb4bb9e6e9cf
a54ed9b3be5247fe2e003423e067cb8e8b06e4a44a09459b85cfec0afbcbd5ef 061673f9d0647ac935e8584c6cd4864f132c6375
5e64129020cdb5effd6ed3895ca89608ef17bcf643eedfc8013dad89bab70a02 6f767ed7c141f4eba55c43d8ddc7ef3021e0ee47
PACKAGES
sed -i "s|/usr/src|$PWD/usr/src|g" usr/src/linux-headers-6.18.15+deb13-amd64/Makefile
