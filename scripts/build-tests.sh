#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
#
# Build the static aarch64 guest test programs. The vsock smoke test is run by
# the ADAS init after switch_root; its output is "vsock ok" on success.
set -euo pipefail

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
WORKSPACE_ROOT=${WORKSPACE_ROOT:-$(CDPATH= cd -- "$REPO_ROOT/.." && pwd)}
OUT_DIR=${OUT_DIR:-$WORKSPACE_ROOT/tarball/m3}
OUT=${OUT:-$OUT_DIR/vsock-test}
CROSS_COMPILE=${CROSS_COMPILE:-}

for dir in "${TOOLCHAIN_BIN:-$HOME/.local/aarch64-unknown-linux-gnu/bin}" "${LOCAL_BIN:-$HOME/.local/bin}"; do
    if [ -d "$dir" ]; then
        PATH="$dir:$PATH"
    fi
done
export PATH
if [ -z "${CROSS_COMPILE:-}" ]; then
    if command -v aarch64-linux-musl-gcc >/dev/null 2>&1; then
        CROSS_COMPILE=aarch64-linux-musl-
    else
        CROSS_COMPILE=aarch64-linux-gnu-
    fi
fi
CC=${CC:-${CROSS_COMPILE}gcc}

if ! command -v "$CC" >/dev/null 2>&1; then
    echo "build-tests: $CC not found; set PATH, CROSS_COMPILE or CC" >&2
    exit 1
fi
mkdir -p "$(dirname -- "$OUT")"
"$CC" -std=gnu11 -O2 -Wall -Wextra -static -s -o "$OUT" "$REPO_ROOT/tests/vsock-echo.c"

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}
echo "build-tests: $OUT"
echo "build-tests: size $(wc -c < "$OUT") bytes sha256 $(sha256_file "$OUT")"
