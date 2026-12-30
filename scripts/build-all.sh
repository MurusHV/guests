#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
#
# End-to-end guest build:
#   1. static service-VM backend daemon (service-vm repo)
#   2. static BusyBox (service-vm repo, pinned upstream tarball)
#   3. static guest test programs (vsock smoke test)
#   4. ext2 rootfs for virtio-blk (service backend overlaid)
#   5. common initramfs (embeds rootfs.ext2 and the service backend)
#   6. arm64 Linux 6.18.68 Image with the initramfs embedded
#   7. Murus-wrapped Linux image
#   8. verification + generated SHA256SUMS (not tracked)
#
# The backend daemon is built from service-vm/daemon/murus-service.c unless
# SKIP_SERVICE=1; override the resulting binary with SERVICE_BINARY.
#
# Environment overrides: OUT_DIR, WORKSPACE_ROOT, SERVICE_VM_DIR, KERNEL_SRC,
# JOBS, USER_CROSS_COMPILE, KERNEL_CROSS_COMPILE, SKIP_SERVICE=1,
# SKIP_BUSYBOX=1, SKIP_KERNEL=1.
set -euo pipefail

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
WORKSPACE_ROOT=${WORKSPACE_ROOT:-$(CDPATH= cd -- "$REPO_ROOT/.." && pwd)}
OUT_DIR=${OUT_DIR:-$WORKSPACE_ROOT/tarball/artifacts}
SERVICE_VM_DIR=${SERVICE_VM_DIR:-$WORKSPACE_ROOT/service-vm}
BUILD_DIR=${BUILD_DIR:-$WORKSPACE_ROOT/tarball/build}
KERNEL_SRC=${KERNEL_SRC:-$BUILD_DIR/linux-6.18.68}
PYTHON=${PYTHON:-python3}
SERVICE_BINARY=${SERVICE_BINARY:-$OUT_DIR/murus-service}
TEST_BINARY=${TEST_BINARY:-$OUT_DIR/vsock-test}
IPC_TEST_BINARY=${IPC_TEST_BINARY:-$OUT_DIR/murus-ipc-test}
IRQ_TEST_BINARY=${IRQ_TEST_BINARY:-$OUT_DIR/murus-irq-test}
export WORKSPACE_ROOT OUT_DIR SERVICE_VM_DIR BUILD_DIR KERNEL_SRC PYTHON SERVICE_BINARY TEST_BINARY IPC_TEST_BINARY IRQ_TEST_BINARY
export PYTHONDONTWRITEBYTECODE=1

for dir in "${MUSL_BIN:-/opt/musl/bin}" "${TOOLCHAIN_BIN:-$HOME/.local/aarch64-unknown-linux-gnu/bin}" "${LOCAL_BIN:-$HOME/.local/bin}"; do
    if [ -d "$dir" ]; then
        PATH="$dir:$PATH"
    fi
done
export PATH

# Userland (daemon, BusyBox, test helpers) and the kernel intentionally use
# different cross compilers. Prefer an installed musl compiler for userland;
# the kernel stays on the glibc cross toolchain. A CI runner may expose the musl
# wrapper through GITHUB_PATH only, so /opt/musl/bin is also checked here.
if [ -z "${USER_CROSS_COMPILE:-}" ]; then
    if command -v aarch64-linux-musl-gcc >/dev/null 2>&1; then
        USER_CROSS_COMPILE=aarch64-linux-musl-
    else
        USER_CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
    fi
fi
KERNEL_CROSS_COMPILE=${KERNEL_CROSS_COMPILE:-aarch64-linux-gnu-}
export USER_CROSS_COMPILE KERNEL_CROSS_COMPILE
echo "build-all: userland CROSS_COMPILE=$USER_CROSS_COMPILE; kernel CROSS_COMPILE=$KERNEL_CROSS_COMPILE"

if [ "${SKIP_SERVICE:-0}" != "1" ]; then
    CROSS_COMPILE="$USER_CROSS_COMPILE" "$SERVICE_VM_DIR/scripts/build-service.sh"
fi
if [ "${SKIP_BUSYBOX:-0}" != "1" ]; then
    CROSS_COMPILE="$USER_CROSS_COMPILE" "$SERVICE_VM_DIR/scripts/build-busybox.sh"
fi
CROSS_COMPILE="$USER_CROSS_COMPILE" "$SCRIPT_DIR/build-tests.sh"
"$SCRIPT_DIR/build-rootfs.sh"
"$SCRIPT_DIR/build-initramfs.sh"
if [ "${SKIP_KERNEL:-0}" != "1" ]; then
    if [ ! -f "$KERNEL_SRC/Makefile" ]; then
        "$SCRIPT_DIR/fetch-kernel.sh" --extract
    fi
    CROSS_COMPILE="$KERNEL_CROSS_COMPILE" "$SCRIPT_DIR/build-kernel.sh"
fi
"$PYTHON" "$SCRIPT_DIR/wrap-image.py" "$OUT_DIR/Image" "$OUT_DIR/guest-linux.img" --kind linux
"$PYTHON" "$SCRIPT_DIR/verify-artifacts.py" --out-dir "$OUT_DIR" --write-sums

echo "build-all: artifacts in $OUT_DIR"
ls -l "$OUT_DIR"/Image "$OUT_DIR"/guest-linux.img "$OUT_DIR"/initramfs.cpio.gz \
      "$OUT_DIR"/busybox "$OUT_DIR"/rootfs.ext2 "$OUT_DIR"/vsock-test "$OUT_DIR"/murus-ipc-test "$OUT_DIR"/murus-irq-test \
      "$OUT_DIR"/SHA256SUMS
