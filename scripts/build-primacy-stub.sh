#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
#
# Build the bare-metal primacy stub from the Murus guest-stub source and
# flatten it to the raw payload wrapped by build-all.sh. The guest-stub build
# keeps its own Cargo target directory so it never contends with the main Murus
# build. The flattened image must stay below partition offset 0x1000, where the
# guest counter lives.
set -euo pipefail

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
WORKSPACE_ROOT=${WORKSPACE_ROOT:-$(CDPATH= cd -- "$REPO_ROOT/.." && pwd)}
MURUS_DIR=${MURUS_DIR:-$WORKSPACE_ROOT/murus}
BUILD_DIR=${BUILD_DIR:-$WORKSPACE_ROOT/tarball/build}
TARGET_DIR=${TARGET_DIR:-$BUILD_DIR/guest-stub-target}
OUT=${OUT:-$BUILD_DIR/primacy-stub.bin}

for dir in "${CARGO_HOME:-$HOME/.cargo}/bin" "$HOME/.cargo/bin"; do
    if [ -d "$dir" ]; then
        PATH="$dir:$PATH"
    fi
done
export PATH

CARGO=${CARGO:-$(command -v cargo || true)}
RUSTC=${RUSTC:-$(command -v rustc || true)}
if [ -z "$CARGO" ]; then
    echo "build-primacy-stub: cargo not found; install Rust or set CARGO" >&2
    exit 1
fi
if [ -z "$RUSTC" ]; then
    echo "build-primacy-stub: rustc not found; install Rust or set RUSTC" >&2
    exit 1
fi
if [ ! -f "$MURUS_DIR/crates/guest-stub/Cargo.toml" ]; then
    echo "build-primacy-stub: guest-stub source not found under $MURUS_DIR" >&2
    exit 1
fi

# rustup selects the Murus toolchain from the nearest rust-toolchain.toml, so
# run cargo and rustc from inside the Murus checkout rather than from whatever
# directory invoked this script (e.g. the workspace root named in the READMEs).
(
    cd "$MURUS_DIR"
    CARGO_TARGET_DIR="$TARGET_DIR" "$CARGO" build --release \
        --manifest-path "$MURUS_DIR/crates/guest-stub/Cargo.toml" \
        --target aarch64-unknown-none
)
elf=$TARGET_DIR/aarch64-unknown-none/release/guest-stub

objcopy=${OBJCOPY:-}
if [ -z "$objcopy" ]; then
    sysroot=$(cd "$MURUS_DIR" && "$RUSTC" --print sysroot)
    host=$(cd "$MURUS_DIR" && "$RUSTC" -vV | awk '/^host:/{print $2}')
    candidate="$sysroot/lib/rustlib/$host/bin/llvm-objcopy"
    if [ -x "$candidate" ]; then
        objcopy=$candidate
    fi
fi
if [ -z "$objcopy" ] && command -v llvm-objcopy >/dev/null 2>&1; then
    objcopy=$(command -v llvm-objcopy)
fi
if [ -z "$objcopy" ]; then
    echo "build-primacy-stub: llvm-objcopy not found; install the rust llvm-tools component or set OBJCOPY" >&2
    exit 1
fi

mkdir -p "$(dirname -- "$OUT")"
"$objcopy" -O binary "$elf" "$OUT"
size=$(wc -c < "$OUT")
if [ "$size" -ge 4096 ]; then
    echo "build-primacy-stub: flattened stub is $size bytes, must stay below 0x1000 (4096)" >&2
    exit 1
fi
echo "build-primacy-stub: $OUT ($size bytes, limit 4096)"
