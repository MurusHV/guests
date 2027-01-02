#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
#
# Build the arm64 guest Image for Linux 6.18.68 with kernel/murus-defconfig and
# embed the packaged initramfs via CONFIG_INITRAMFS_SOURCE. No kernel git
# repository is used: the tarball is verified against the tracked SHA-256 and
# the tracked target patch queue is applied in order.
set -euo pipefail

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
WORKSPACE_ROOT=${WORKSPACE_ROOT:-$(CDPATH= cd -- "$REPO_ROOT/.." && pwd)}
TARBALL_DIR=${TARBALL_DIR:-$WORKSPACE_ROOT/tarball}
BUILD_DIR=${BUILD_DIR:-$TARBALL_DIR/build}
OUT_DIR=${OUT_DIR:-$TARBALL_DIR/artifacts}
KERNEL_SRC=${KERNEL_SRC:-$BUILD_DIR/linux-6.18.68}
KERNEL_TARBALL=${KERNEL_TARBALL:-$TARBALL_DIR/linux-6.18.68.tar.xz}
DEFCONFIG=${DEFCONFIG:-$REPO_ROOT/kernel/murus-defconfig}
PATCH_DIR=${PATCH_DIR:-$REPO_ROOT/kernel/patches}
INITRAMFS_ENV=${INITRAMFS:-}
IMAGE_ENV=${IMAGE:-}
INITRAMFS=${INITRAMFS:-$OUT_DIR/initramfs.cpio.gz}
IMAGE=${IMAGE:-$OUT_DIR/Image}
ROLE=${ROLE:-}
INITRAMFS_ARG=
IMAGE_ARG=
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
ARCH=arm64
PYTHON=${PYTHON:-python3}
export PYTHONDONTWRITEBYTECODE=1
export TARBALL_DIR BUILD_DIR KERNEL_SRC KERNEL_TARBALL
export ARCH CROSS_COMPILE

# Use the local cross toolchain/GNU make when the standard PATH was not set up.
for dir in "${TOOLCHAIN_BIN:-$HOME/.local/aarch64-unknown-linux-gnu/bin}" "${LOCAL_BIN:-$HOME/.local/bin}"; do
    if [ -d "$dir" ]; then
        PATH="$dir:$PATH"
    fi
done
export PATH

while [ "$#" -gt 0 ]; do
    case "$1" in
        --role) ROLE=$2; shift 2 ;;
        --initramfs) INITRAMFS_ARG=$2; shift 2 ;;
        --out) IMAGE_ARG=$2; shift 2 ;;
        --defconfig) DEFCONFIG=$2; shift 2 ;;
        -h|--help)
            echo "usage: build-kernel.sh [--role service|guest1|guest2] [--initramfs FILE] [--out FILE] [--defconfig FILE]"
            echo "role defaults: initramfs.$role.cpio.gz and Image.$role; compat keeps the legacy paths"
            echo "env: KERNEL_SRC (default $KERNEL_SRC), JOBS, CROSS_COMPILE"
            exit 0 ;;
        *) echo "build-kernel: unknown argument: $1" >&2; exit 2 ;;
    esac
done

case "$ROLE" in
    "") ;;
    compat) ;;
    service|guest1|guest2)
        if [ -z "$INITRAMFS_ARG" ] && [ -z "$INITRAMFS_ENV" ]; then
            INITRAMFS_ARG="$OUT_DIR/initramfs.$ROLE.cpio.gz"
        fi
        if [ -z "$IMAGE_ARG" ] && [ -z "$IMAGE_ENV" ]; then
            IMAGE_ARG="$OUT_DIR/Image.$ROLE"
        fi
        ;;
    *)
        echo "build-kernel: unknown role '$ROLE' (use compat, service, guest1 or guest2)" >&2
        exit 2
        ;;
esac
if [ -n "$INITRAMFS_ARG" ]; then INITRAMFS=$INITRAMFS_ARG; fi
if [ -n "$IMAGE_ARG" ]; then IMAGE=$IMAGE_ARG; fi

if ! command -v "${CROSS_COMPILE}gcc" >/dev/null 2>&1; then
    echo "build-kernel: ${CROSS_COMPILE}gcc not found; set PATH (see README.md)" >&2
    exit 1
fi
if ! command -v make >/dev/null 2>&1; then
    echo "build-kernel: make not found; GNU make is required" >&2
    exit 1
fi
if ! command -v "$PYTHON" >/dev/null 2>&1; then
    echo "build-kernel: $PYTHON not found; set PYTHON=/path/to/python3" >&2
    exit 1
fi
if ! "$PYTHON" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 7) else 1)'; then
    python_version=$("$PYTHON" -c 'import sys; print("%d.%d" % sys.version_info[:2])' 2>/dev/null || echo unknown)
    echo "build-kernel: $PYTHON is Python $python_version, but Python >= 3.7 is required; set PYTHON=/path/to/python3 (e.g. export PYTHON=/usr/bin/python3)" >&2
    exit 1
fi
if [ ! -f "$DEFCONFIG" ]; then
    echo "build-kernel: defconfig not found: $DEFCONFIG" >&2
    exit 1
fi
if [ ! -f "$INITRAMFS" ]; then
    echo "build-kernel: initramfs not found: $INITRAMFS" >&2
    echo "  run scripts/build-initramfs.sh first, or pass --initramfs FILE" >&2
    exit 1
fi

"$SCRIPT_DIR/fetch-kernel.sh" --verify-only

if [ ! -f "$KERNEL_SRC/Makefile" ]; then
    echo "build-kernel: kernel source not found at $KERNEL_SRC" >&2
    echo "  run scripts/fetch-kernel.sh --extract, or set KERNEL_SRC" >&2
    exit 1
fi

# Verify the source tree is actually the locked release.
read -r src_version < <(awk '/^VERSION = /{v=$3} /^PATCHLEVEL = /{p=$3} /^SUBLEVEL = /{s=$3} END{print v "." p "." s}' "$KERNEL_SRC/Makefile")
if [ "$src_version" != "6.18.68" ]; then
    echo "build-kernel: $KERNEL_SRC is Linux $src_version, expected 6.18.68" >&2
    exit 1
fi

# Host-only compatibility for the macOS build environment. On Linux hosts
# uname is Linux and this block is skipped; the target code is untouched.
if [ "$(uname -s)" = "Darwin" ]; then
    host_patch="$REPO_ROOT/kernel/host/macos-compat.patch"
    if [ -f "$host_patch" ] && ! grep -q 'kernel_uuid_t' "$KERNEL_SRC/scripts/mod/file2alias.c"; then
        echo "build-kernel: applying macOS host-tool patch"
        patch -p1 -d "$KERNEL_SRC" < "$host_patch"
    fi
    : "${HOSTCFLAGS:=-I$HOME/.local/include -I/usr/local/opt/openssl/include}"
    : "${HOSTLDFLAGS:=-L/usr/local/opt/openssl/lib}"
    export HOSTCFLAGS HOSTLDFLAGS
fi

# Apply the tracked target patch queue. A clean source is expected; a source
# tree previously patched with a different queue is rejected rather than
# double-applied. The empty patch queue has no effect.
patch_sig=$("$PYTHON" - "$PATCH_DIR" <<'PY'
import hashlib, os, sys
root = sys.argv[1]
h = hashlib.sha256()
count = 0
if os.path.isdir(root):
    for name in sorted(os.listdir(root)):
        if name.endswith(".patch"):
            h.update(name.encode() + b"\0")
            with open(os.path.join(root, name), "rb") as f:
                h.update(f.read())
            count += 1
print(f"{count} {h.hexdigest()}")
PY
)
patch_count=${patch_sig%% *}
if [ "$patch_count" -gt 0 ]; then
    marker="$KERNEL_SRC/.murus-patchset.sha256"
    if [ -f "$marker" ] && [ "$(cat "$marker")" = "$patch_sig" ]; then
        echo "build-kernel: target patch queue already applied ($patch_sig)"
    else
        if [ -f "$marker" ]; then
            echo "build-kernel: $KERNEL_SRC already has a different patch set; use a clean extraction" >&2
            exit 1
        fi
        while IFS= read -r p; do
            echo "build-kernel: applying $(basename -- "$p")"
            patch -p1 -d "$KERNEL_SRC" < "$p"
        done < <(find "$PATCH_DIR" -maxdepth 1 -type f -name '*.patch' | LC_ALL=C sort)
        printf '%s\n' "$patch_sig" > "$marker"
    fi
fi

# Build deterministically where the kernel lets us: pin the UTS timestamp and
# builder identity if the caller did not provide them.
: "${KBUILD_BUILD_USER:=murus}"
: "${KBUILD_BUILD_HOST:=murus-builder}"
: "${KBUILD_BUILD_TIMESTAMP:=2026-12-19 00:00:00 UTC}"
export KBUILD_BUILD_USER KBUILD_BUILD_HOST KBUILD_BUILD_TIMESTAMP

if [ -z "${JOBS:-}" ]; then
    JOBS=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
fi

echo "build-kernel: Linux $src_version defconfig $DEFCONFIG"
install -m 0644 "$DEFCONFIG" "$KERNEL_SRC/arch/arm64/configs/murus_defconfig"
make -C "$KERNEL_SRC" ARCH=arm64 CROSS_COMPILE="$CROSS_COMPILE" murus_defconfig
initramfs_abs=$("$PYTHON" -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "$INITRAMFS")
"$KERNEL_SRC/scripts/config" --file "$KERNEL_SRC/.config" --set-str INITRAMFS_SOURCE "$initramfs_abs"
make -C "$KERNEL_SRC" ARCH=arm64 CROSS_COMPILE="$CROSS_COMPILE" olddefconfig

for option in \
    CONFIG_ARM64 CONFIG_SMP CONFIG_ARM_GIC_V3 CONFIG_ARM_ARCH_TIMER \
    CONFIG_ARM_PSCI_FW CONFIG_SERIAL_AMBA_PL011 CONFIG_SERIAL_AMBA_PL011_CONSOLE \
    CONFIG_VIRTIO CONFIG_VIRTIO_MMIO CONFIG_VIRTIO_BLK CONFIG_VIRTIO_NET \
    CONFIG_VSOCKETS CONFIG_VIRTIO_VSOCKETS CONFIG_DEVTMPFS CONFIG_DEVTMPFS_MOUNT \
    CONFIG_BLK_DEV_INITRD CONFIG_RD_GZIP CONFIG_TMPFS CONFIG_PROC_FS \
    CONFIG_SYSFS CONFIG_NET CONFIG_UNIX CONFIG_INET CONFIG_PRINTK CONFIG_PRINTK_TIME \
    CONFIG_DEVMEM CONFIG_MURUS_IPC CONFIG_MURUS_IRQ; do
    if ! grep -q "^$option=y" "$KERNEL_SRC/.config"; then
        echo "build-kernel: required option $option is not enabled" >&2
        exit 1
    fi
done
if grep -q '^CONFIG_STRICT_DEVMEM=y' "$KERNEL_SRC/.config"; then
    echo "build-kernel: CONFIG_STRICT_DEVMEM must be disabled for guest /dev/mem access" >&2
    exit 1
fi
if ! grep -q '^CONFIG_INITRAMFS_SOURCE=".*initramfs' "$KERNEL_SRC/.config"; then
    echo "build-kernel: CONFIG_INITRAMFS_SOURCE was not set to the packaged initramfs" >&2
    exit 1
fi
echo "build-kernel: building Image with -j$JOBS (arch=arm64 cross=${CROSS_COMPILE})"
make -C "$KERNEL_SRC" ARCH=arm64 CROSS_COMPILE="$CROSS_COMPILE" -j"$JOBS" Image

mkdir -p "$(dirname -- "$IMAGE")"
install -m 0644 "$KERNEL_SRC/arch/arm64/boot/Image" "$IMAGE"

"$PYTHON" - "$IMAGE" "$INITRAMFS" <<'PY'
import hashlib, struct, sys
image_path, initramfs_path = sys.argv[1], sys.argv[2]
image = open(image_path, "rb").read()
initramfs = open(initramfs_path, "rb").read()
if len(image) < 0x40:
    raise SystemExit("Image is shorter than the arm64 header")
magic = struct.unpack_from("<I", image, 0x38)[0]
text_offset = struct.unpack_from("<Q", image, 0x08)[0]
if magic != 0x644D5241:
    raise SystemExit(f"bad arm64 Image magic at 0x38: 0x{magic:08x}")
if initramfs not in image:
    raise SystemExit("embedded initramfs bytes were not found in Image")
print(f"build-kernel: Image {len(image)} bytes sha256 {hashlib.sha256(image).hexdigest()}")
print(f"build-kernel: arm64 magic 0x{magic:08x} text_offset 0x{text_offset:x}; initramfs embedded")
PY
