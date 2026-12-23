#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# CI pipeline -- run before every PR merge
# Runs on Debian host; kernel tests require VM to be running
set -e
REPO="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO"

echo "=== 1. Check headers compile standalone ==="
make check-headers

echo "=== 2. Build all userspace tools ==="
make all

echo "=== 3. Run unit tests ==="
make test

echo "=== 4. Lint check ==="
make lint || echo "WARNING: lint issues found"

echo "=== CI passed (userspace) ==="
echo "For kernel tests: make vm-test (requires VM running)"
