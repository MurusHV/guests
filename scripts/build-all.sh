#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
#
# End-to-end M3 guest build:
#   1. static BusyBox (service-vm repo, pinned upstream tarball)
#   2. ext2 rootfs for virtio-blk (optional service backend overlaid)
#   3. common initramfs (embeds rootfs.ext2 and the service backend)
#   4. arm64 Linux 6.18.68 Image with the initramfs embedded
#   5. Murus-wrapped Linux image
#   6. verification + artifacts.lock/SHA256SUMS
#
# The compiled service-VM backend is expected at tarball/m3/murus-service
# (override with SERVICE_BINARY); it is not built by this script.
#
# Environment overrides: OUT_DIR, WORKSPACE_ROOT, SERVICE_VM_DIR, KERNEL_SRC,
# JOBS, CROSS_COMPILE, SKIP_BUSYBOX=1, SKIP_KERNEL=1.
set -euo pipefail

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
WORKSPACE_ROOT=${WORKSPACE_ROOT:-$(CDPATH= cd -- "$REPO_ROOT/.." && pwd)}
OUT_DIR=${OUT_DIR:-$WORKSPACE_ROOT/tarball/m3}
SERVICE_VM_DIR=${SERVICE_VM_DIR:-$WORKSPACE_ROOT/service-vm}
BUILD_DIR=${BUILD_DIR:-$WORKSPACE_ROOT/tarball/build}
KERNEL_SRC=${KERNEL_SRC:-$BUILD_DIR/linux-6.18.68}
PYTHON=${PYTHON:-python3}
SERVICE_BINARY=${SERVICE_BINARY:-$OUT_DIR/murus-service}
export WORKSPACE_ROOT OUT_DIR SERVICE_VM_DIR BUILD_DIR KERNEL_SRC PYTHON SERVICE_BINARY
export PYTHONDONTWRITEBYTECODE=1

for dir in "${TOOLCHAIN_BIN:-$HOME/.local/aarch64-unknown-linux-gnu/bin}" "${LOCAL_BIN:-$HOME/.local/bin}"; do
    if [ -d "$dir" ]; then
        PATH="$dir:$PATH"
    fi
done
export PATH

if [ "${SKIP_BUSYBOX:-0}" != "1" ]; then
    "$SERVICE_VM_DIR/scripts/build-busybox.sh"
fi
"$SCRIPT_DIR/build-rootfs.sh"
"$SCRIPT_DIR/build-initramfs.sh"
if [ "${SKIP_KERNEL:-0}" != "1" ]; then
    if [ ! -f "$KERNEL_SRC/Makefile" ]; then
        "$SCRIPT_DIR/fetch-kernel.sh" --extract
    fi
    "$SCRIPT_DIR/build-kernel.sh"
fi
"$PYTHON" "$SCRIPT_DIR/wrap-image.py" "$OUT_DIR/Image" "$OUT_DIR/guest-linux.img" --kind linux
"$PYTHON" "$SCRIPT_DIR/verify-artifacts.py" --out-dir "$OUT_DIR" --write-lock

echo "build-all: artifacts in $OUT_DIR"
ls -l "$OUT_DIR"/Image "$OUT_DIR"/guest-linux.img "$OUT_DIR"/initramfs.cpio.gz \
      "$OUT_DIR"/busybox "$OUT_DIR"/rootfs.ext2 "$OUT_DIR"/SHA256SUMS
