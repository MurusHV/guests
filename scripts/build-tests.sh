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
OUT_DIR=${OUT_DIR:-$WORKSPACE_ROOT/tarball/artifacts}
OUT=${OUT:-$OUT_DIR/vsock-test}
IPC_TEST_OUT=${IPC_TEST_OUT:-$OUT_DIR/murus-ipc-test}
IRQ_TEST_OUT=${IRQ_TEST_OUT:-$OUT_DIR/murus-irq-test}
FP_TEST_OUT=${FP_TEST_OUT:-$OUT_DIR/murus-fp-test}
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
mkdir -p "$(dirname -- "$OUT")" "$(dirname -- "$IPC_TEST_OUT")" "$(dirname -- "$IRQ_TEST_OUT")" "$(dirname -- "$FP_TEST_OUT")"
"$CC" -std=gnu11 -O2 -Wall -Wextra -static -s -o "$OUT" "$REPO_ROOT/tests/vsock-echo.c"
"$CC" -std=gnu11 -O2 -Wall -Wextra -static -s -I"$REPO_ROOT/include" -o "$IPC_TEST_OUT" "$REPO_ROOT/tests/murus-ipc-test.c"
"$CC" -std=gnu11 -O2 -Wall -Wextra -static -s -I"$REPO_ROOT/include" -pthread -o "$IRQ_TEST_OUT" "$REPO_ROOT/tests/murus-irq-test.c"
"$CC" -std=gnu11 -O2 -Wall -Wextra -static -s -o "$FP_TEST_OUT" "$REPO_ROOT/tests/murus-fp-test.c"

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}
echo "build-tests: $OUT"
echo "build-tests: size $(wc -c < "$OUT") bytes sha256 $(sha256_file "$OUT")"
echo "build-tests: $IRQ_TEST_OUT"
echo "build-tests: size $(wc -c < "$IRQ_TEST_OUT") bytes sha256 $(sha256_file "$IRQ_TEST_OUT")"
echo "build-tests: $IPC_TEST_OUT"
echo "build-tests: size $(wc -c < "$IPC_TEST_OUT") bytes sha256 $(sha256_file "$IPC_TEST_OUT")"
echo "build-tests: $FP_TEST_OUT"
echo "build-tests: size $(wc -c < "$FP_TEST_OUT") bytes sha256 $(sha256_file "$FP_TEST_OUT")"
