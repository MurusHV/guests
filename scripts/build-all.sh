#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
#
# End-to-end guest build:
#   1. static service-VM backend daemon (service-vm repo)
#   2. static BusyBox (service-vm repo, pinned upstream tarball)
#   3. static guest test programs (vsock smoke test)
#   4. role rootfs images for virtio-blk (service, guest1, guest2) plus the
#      transitional compatibility tree
#   5. role initramfs images embedding their own rootfs image
#   6. arm64 Linux 6.18.68 Images with the role initramfs embedded (compat
#      legacy Image plus Image.service, Image.guest1 and Image.guest2)
#   7. Murus-wrapped role images (primacy-stub.img, service-linux.img,
#      guest1-linux.img, guest2-linux.img) and the transitional guest-linux.img
#   8. verification + generated SHA256SUMS (not tracked)
#
# The backend daemon is built from service-vm/daemon/murus-service.c unless
# SKIP_SERVICE=1; override the resulting binary with SERVICE_BINARY. The
# primacy stub is built from murus/crates/guest-stub; its raw flattened payload
# must stay below the partition counter offset 0x1000.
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
FP_TEST_BINARY=${FP_TEST_BINARY:-$OUT_DIR/murus-fp-test}
export WORKSPACE_ROOT OUT_DIR SERVICE_VM_DIR BUILD_DIR KERNEL_SRC PYTHON SERVICE_BINARY TEST_BINARY IPC_TEST_BINARY IRQ_TEST_BINARY FP_TEST_BINARY
export PYTHONDONTWRITEBYTECODE=1

for dir in "${MUSL_BIN:-/opt/musl/bin}" "${TOOLCHAIN_BIN:-$HOME/.local/aarch64-unknown-linux-gnu/bin}" "${LOCAL_BIN:-$HOME/.local/bin}" "${CARGO_HOME:-$HOME/.cargo}/bin" "$HOME/.cargo/bin"; do
    if [ -d "$dir" ]; then
        PATH="$dir:$PATH"
    fi
done
export PATH

# The Murus Python tooling requires Python >= 3.7.
if ! command -v "$PYTHON" >/dev/null 2>&1; then
    echo "build-all: $PYTHON not found; set PYTHON=/path/to/python3" >&2
    exit 1
fi
if ! "$PYTHON" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 7) else 1)'; then
    python_version=$("$PYTHON" -c 'import sys; print("%d.%d" % sys.version_info[:2])' 2>/dev/null || echo unknown)
    echo "build-all: $PYTHON is Python $python_version, but Python >= 3.7 is required; set PYTHON=/path/to/python3 (e.g. export PYTHON=/usr/bin/python3)" >&2
    exit 1
fi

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

# Build the transitional compatibility tree first; role trees are exclusive
# and never receive another role's payload.
"$SCRIPT_DIR/build-rootfs.sh" --role compat
"$SCRIPT_DIR/build-initramfs.sh" --role compat
for role in service guest1 guest2; do
    "$SCRIPT_DIR/build-rootfs.sh" --role "$role"
    "$SCRIPT_DIR/build-initramfs.sh" --role "$role"
done

if [ "${SKIP_KERNEL:-0}" != "1" ]; then
    if [ ! -f "$KERNEL_SRC/Makefile" ]; then
        "$SCRIPT_DIR/fetch-kernel.sh" --extract
    fi
    CROSS_COMPILE="$KERNEL_CROSS_COMPILE" "$SCRIPT_DIR/build-kernel.sh" --role compat
    for role in service guest1 guest2; do
        CROSS_COMPILE="$KERNEL_CROSS_COMPILE" "$SCRIPT_DIR/build-kernel.sh" --role "$role"
    done
else
    for image in "$OUT_DIR/Image" "$OUT_DIR/Image.service" "$OUT_DIR/Image.guest1" "$OUT_DIR/Image.guest2"; do
        if [ ! -f "$image" ]; then
            echo "build-all: SKIP_KERNEL=1 but $image is missing; build it first" >&2
            exit 1
        fi
    done
fi

"$PYTHON" "$SCRIPT_DIR/wrap-image.py" "$OUT_DIR/Image" "$OUT_DIR/guest-linux.img" --kind linux
for role in service guest1 guest2; do
    "$PYTHON" "$SCRIPT_DIR/wrap-image.py" "$OUT_DIR/Image.$role" "$OUT_DIR/$role-linux.img" --kind linux
done

"$SCRIPT_DIR/build-primacy-stub.sh"
"$PYTHON" "$SCRIPT_DIR/wrap-image.py" "$BUILD_DIR/primacy-stub.bin" "$OUT_DIR/primacy-stub.img" --kind baremetal
"$PYTHON" "$SCRIPT_DIR/verify-artifacts.py" --out-dir "$OUT_DIR" --write-sums

echo "build-all: artifacts in $OUT_DIR"
ls -l "$OUT_DIR"/Image "$OUT_DIR"/Image.service "$OUT_DIR"/Image.guest1 "$OUT_DIR"/Image.guest2 \
      "$OUT_DIR"/primacy-stub.img "$OUT_DIR"/service-linux.img "$OUT_DIR"/guest1-linux.img "$OUT_DIR"/guest2-linux.img \
      "$OUT_DIR"/guest-linux.img "$OUT_DIR"/initramfs.cpio.gz "$OUT_DIR"/initramfs.service.cpio.gz \
      "$OUT_DIR"/initramfs.guest1.cpio.gz "$OUT_DIR"/initramfs.guest2.cpio.gz \
      "$OUT_DIR"/busybox "$OUT_DIR"/rootfs.ext2 "$OUT_DIR"/rootfs.service.ext2 \
      "$OUT_DIR"/rootfs.guest1.ext2 "$OUT_DIR"/rootfs.guest2.ext2 \
      "$OUT_DIR"/vsock-test "$OUT_DIR"/murus-ipc-test "$OUT_DIR"/murus-irq-test \
      "$OUT_DIR"/murus-fp-test \
      "$OUT_DIR"/SHA256SUMS
