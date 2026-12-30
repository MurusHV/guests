#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
#
# Assemble a static-BusyBox root filesystem tree and pack it as an ext2 image
# for virtio-blk (for example /dev/vda in the service or ADAS guest). The tree
# is the same one used for the embedded initramfs: common /init, BusyBox
# applets, the service-VM /usr overlay, the service backend binary at
# /usr/bin/murus-service, the guest vsock test at /usr/bin/vsock-test and the
# Linux IPC test at /usr/bin/murus-ipc-test and the Linux IRQ test at
# /usr/bin/murus-irq-test.
set -euo pipefail

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
WORKSPACE_ROOT=${WORKSPACE_ROOT:-$(CDPATH= cd -- "$REPO_ROOT/.." && pwd)}
OUT_DIR=${OUT_DIR:-$WORKSPACE_ROOT/tarball/artifacts}
SERVICE_VM_DIR=${SERVICE_VM_DIR:-$WORKSPACE_ROOT/service-vm}
BUSYBOX=${BUSYBOX:-$OUT_DIR/busybox}
INIT=${INIT:-$REPO_ROOT/rootfs/init}
SERVICE_BINARY=${SERVICE_BINARY:-$OUT_DIR/murus-service}
TEST_BINARY=${TEST_BINARY:-$OUT_DIR/vsock-test}
IPC_TEST_BINARY=${IPC_TEST_BINARY:-$OUT_DIR/murus-ipc-test}
IRQ_TEST_BINARY=${IRQ_TEST_BINARY:-$OUT_DIR/murus-irq-test}
OUT=${OUT:-$OUT_DIR/rootfs.ext2}
LABEL=${LABEL:-murus-rootfs}
PYTHON=${PYTHON:-python3}
export PYTHONDONTWRITEBYTECODE=1

while [ "$#" -gt 0 ]; do
    case "$1" in
        --busybox) BUSYBOX=$2; shift 2 ;;
        --init) INIT=$2; shift 2 ;;
        --service-binary) SERVICE_BINARY=$2; shift 2 ;;
        --test-binary) TEST_BINARY=$2; shift 2 ;;
        --ipc-test-binary) IPC_TEST_BINARY=$2; shift 2 ;;
        --irq-test-binary) IRQ_TEST_BINARY=$2; shift 2 ;;
        --out) OUT=$2; shift 2 ;;
        --label) LABEL=$2; shift 2 ;;
        -h|--help)
            sed -n '2,10p' "$0"; exit 0 ;;
        *) echo "build-rootfs: unknown argument: $1" >&2; exit 2 ;;
    esac
done

if [ ! -f "$BUSYBOX" ]; then
    echo "build-rootfs: static BusyBox not found at $BUSYBOX" >&2
    echo "  build it with service-vm/scripts/build-busybox.sh or pass --busybox FILE" >&2
    exit 1
fi
if [ ! -f "$INIT" ]; then
    echo "build-rootfs: init not found at $INIT" >&2
    exit 1
fi
if [ ! -f "$TEST_BINARY" ]; then
    echo "build-rootfs: guest test binary not found at $TEST_BINARY" >&2
    echo "  build it with scripts/build-tests.sh or pass --test-binary FILE" >&2
    exit 1
fi
if [ ! -f "$IPC_TEST_BINARY" ]; then
    echo "build-rootfs: Linux IPC test binary not found at $IPC_TEST_BINARY" >&2
    echo "  build it with scripts/build-tests.sh or pass --ipc-test-binary FILE" >&2
    exit 1
fi
if [ ! -f "$IRQ_TEST_BINARY" ]; then
    echo "build-rootfs: Linux IRQ test binary not found at $IRQ_TEST_BINARY" >&2
    echo "  build it with scripts/build-tests.sh or pass --irq-test-binary FILE" >&2
    exit 1
fi

STAGE=$(mktemp -d "${TMPDIR:-/tmp}/murus-rootfs.XXXXXX")
cleanup() { rm -rf "$STAGE"; }
trap cleanup EXIT INT TERM

mkdir -p "$STAGE"/bin "$STAGE"/sbin "$STAGE"/proc "$STAGE"/sys \
         "$STAGE"/dev "$STAGE"/tmp "$STAGE"/mnt "$STAGE"/run "$STAGE"/etc \
         "$STAGE"/usr/bin "$STAGE"/usr/sbin "$STAGE"/lost+found

install -m 0755 "$BUSYBOX" "$STAGE/bin/busybox"
install -m 0755 "$INIT" "$STAGE/init"

for applet in sh ash mount umount sleep cat echo grep ls mkdir rm ln mdev dmesg \
              ip ifconfig udhcpc route poweroff reboot halt ps free uname \
              hostname date id switch_root ping timeout devmem mknod; do
    ln -sf busybox "$STAGE/bin/$applet"
done
# Common locations expected by scripts and by future backend programs.
ln -sf ../bin/busybox "$STAGE/sbin/init"
ln -sf ../bin/busybox "$STAGE/sbin/mdev"

if [ -d "$SERVICE_VM_DIR/rootfs/usr" ]; then
    cp -R "$SERVICE_VM_DIR/rootfs/usr/." "$STAGE/usr/"
fi
# A rootfs that is mounted directly still needs its own /init; the common init
# is role-aware and is also what the embedded initramfs uses.
chmod 0755 "$STAGE/init"
install -m 0755 "$TEST_BINARY" "$STAGE/usr/bin/vsock-test"
install -m 0755 "$IPC_TEST_BINARY" "$STAGE/usr/bin/murus-ipc-test"
install -m 0755 "$IRQ_TEST_BINARY" "$STAGE/usr/bin/murus-irq-test"
# Package the compiled service-VM backend if it has been built (or supplied
# via SERVICE_BINARY). A binary dropped in service-vm/rootfs/usr/bin is also
# honored, but the canonical location is the workspace artifact directory.
if [ -f "$SERVICE_BINARY" ]; then
    install -m 0755 "$SERVICE_BINARY" "$STAGE/usr/bin/murus-service"
elif [ -f "$STAGE/usr/bin/murus-service" ]; then
    chmod 0755 "$STAGE/usr/bin/murus-service"
else
    echo "build-rootfs: note: $SERVICE_BINARY not found; rootfs has no murus-service" >&2
fi
# Marker so /init knows it is already running from the ext2 rootfs after a
# switch_root and does not try to switch to /dev/vda again.
printf 'Murus ext2 rootfs\n' > "$STAGE/etc/murus-rootfs"

mkdir -p "$(dirname -- "$OUT")"
"$PYTHON" "$REPO_ROOT/scripts/mkrootfs.py" "$STAGE" "$OUT" --label "$LABEL"

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}
echo "build-rootfs: $OUT"
echo "build-rootfs: size $(wc -c < "$OUT") bytes sha256 $(sha256_file "$OUT")"
