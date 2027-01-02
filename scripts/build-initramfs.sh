#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
#
# Assemble a guest initramfs. --role selects the exclusive payload:
#   service  service /init, service-vm /usr overlay, murus-service and the
#            service rootfs.ext2
#   guest1/guest2  guest /init with that role's marker, guest test helpers and
#            that role's rootfs.ext2
#   compat   transitional mixed initramfs for the pre-role shared Linux image
#
# Each role initramfs carries /etc/murus-role and /rootfs.ext2 byte-identical
# to its role rootfs image.
set -euo pipefail

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
WORKSPACE_ROOT=${WORKSPACE_ROOT:-$(CDPATH= cd -- "$REPO_ROOT/.." && pwd)}
OUT_DIR=${OUT_DIR:-$WORKSPACE_ROOT/tarball/artifacts}
SERVICE_VM_DIR=${SERVICE_VM_DIR:-$WORKSPACE_ROOT/service-vm}
BUSYBOX=${BUSYBOX:-$OUT_DIR/busybox}
SERVICE_BINARY=${SERVICE_BINARY:-$OUT_DIR/murus-service}
ROOTFS_IMAGE=${ROOTFS_IMAGE:-}
TEST_BINARY=${TEST_BINARY:-$OUT_DIR/vsock-test}
IPC_TEST_BINARY=${IPC_TEST_BINARY:-$OUT_DIR/murus-ipc-test}
IRQ_TEST_BINARY=${IRQ_TEST_BINARY:-$OUT_DIR/murus-irq-test}
FP_TEST_BINARY=${FP_TEST_BINARY:-$OUT_DIR/murus-fp-test}
OUT=${OUT:-}
PYTHON=${PYTHON:-python3}
ROLE=${ROLE:-compat}
INIT=${INIT:-}
include_service=1
export PYTHONDONTWRITEBYTECODE=1

while [ "$#" -gt 0 ]; do
    case "$1" in
        --role) ROLE=$2; shift 2 ;;
        --busybox) BUSYBOX=$2; shift 2 ;;
        --init) INIT=$2; shift 2 ;;
        --service-binary) SERVICE_BINARY=$2; shift 2 ;;
        --rootfs) ROOTFS_IMAGE=$2; shift 2 ;;
        --test-binary) TEST_BINARY=$2; shift 2 ;;
        --ipc-test-binary) IPC_TEST_BINARY=$2; shift 2 ;;
        --irq-test-binary) IRQ_TEST_BINARY=$2; shift 2 ;;
        --fp-test-binary) FP_TEST_BINARY=$2; shift 2 ;;
        --out) OUT=$2; shift 2 ;;
        --without-service-overlay) include_service=0; shift ;;
        -h|--help)
            sed -n '2,15p' "$0"; exit 0 ;;
        *) echo "build-initramfs: unknown argument: $1" >&2; exit 2 ;;
    esac
done

case "$ROLE" in
    compat)
        : "${INIT:=$REPO_ROOT/rootfs/init}"
        : "${ROOTFS_IMAGE:=$OUT_DIR/rootfs.ext2}"
        : "${OUT:=$OUT_DIR/initramfs.cpio.gz}"
        ;;
    service)
        : "${INIT:=$SERVICE_VM_DIR/rootfs/init}"
        : "${ROOTFS_IMAGE:=$OUT_DIR/rootfs.service.ext2}"
        : "${OUT:=$OUT_DIR/initramfs.service.cpio.gz}"
        ;;
    guest1|guest2)
        : "${INIT:=$REPO_ROOT/rootfs/init.guest}"
        : "${ROOTFS_IMAGE:=$OUT_DIR/rootfs.$ROLE.ext2}"
        : "${OUT:=$OUT_DIR/initramfs.$ROLE.cpio.gz}"
        ;;
    *)
        echo "build-initramfs: unknown role '$ROLE' (use compat, service, guest1 or guest2)" >&2
        exit 2
        ;;
esac

if [ ! -f "$BUSYBOX" ]; then
    echo "build-initramfs: static BusyBox not found at $BUSYBOX" >&2
    echo "  build it with service-vm/scripts/build-busybox.sh or pass --busybox FILE" >&2
    exit 1
fi
if [ ! -f "$INIT" ]; then
    echo "build-initramfs: init not found at $INIT" >&2
    exit 1
fi
if [ ! -f "$ROOTFS_IMAGE" ]; then
    echo "build-initramfs: rootfs image not found at $ROOTFS_IMAGE" >&2
    echo "  run scripts/build-rootfs.sh --role $ROLE first, or pass --rootfs FILE" >&2
    exit 1
fi
if [ ! -f "$TEST_BINARY" ] || [ ! -f "$IPC_TEST_BINARY" ] || [ ! -f "$IRQ_TEST_BINARY" ] || [ ! -f "$FP_TEST_BINARY" ]; then
    if [ "$ROLE" = "compat" ] || [ "$ROLE" = "guest1" ] || [ "$ROLE" = "guest2" ]; then
        echo "build-initramfs: guest test binaries missing (need vsock-test, murus-ipc-test, murus-irq-test, murus-fp-test)" >&2
        echo "  build them with scripts/build-tests.sh or pass --test-binary/--ipc-test-binary/--irq-test-binary/--fp-test-binary" >&2
        exit 1
    fi
fi
if { [ "$ROLE" = "compat" ] || [ "$ROLE" = "service" ]; } && [ ! -f "$SERVICE_BINARY" ]; then
    echo "build-initramfs: service backend not found at $SERVICE_BINARY" >&2
    echo "  build service-vm/daemon/murus-service.c or pass --service-binary FILE" >&2
    exit 1
fi
if ! command -v "$PYTHON" >/dev/null 2>&1; then
    echo "build-initramfs: $PYTHON not found; set PYTHON=/path/to/python3" >&2
    exit 1
fi
# The Murus Python tooling requires Python >= 3.7.
if ! "$PYTHON" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 7) else 1)'; then
    python_version=$("$PYTHON" -c 'import sys; print("%d.%d" % sys.version_info[:2])' 2>/dev/null || echo unknown)
    echo "build-initramfs: $PYTHON is Python $python_version, but Python >= 3.7 is required; set PYTHON=/path/to/python3 (e.g. export PYTHON=/usr/bin/python3)" >&2
    exit 1
fi

ROOTFS=$(mktemp -d "${TMPDIR:-/tmp}/murus-initramfs.XXXXXX")
cleanup() { rm -rf "$ROOTFS"; }
trap cleanup EXIT INT TERM

mkdir -p "$ROOTFS"/bin "$ROOTFS"/sbin "$ROOTFS"/proc "$ROOTFS"/sys \
         "$ROOTFS"/dev "$ROOTFS"/tmp "$ROOTFS"/mnt "$ROOTFS"/run "$ROOTFS"/etc \
         "$ROOTFS"/usr/bin "$ROOTFS"/usr/sbin

install -m 0755 "$BUSYBOX" "$ROOTFS/bin/busybox"
if [ "$ROLE" = "guest1" ] || [ "$ROLE" = "guest2" ]; then
    sed "s/@MURUS_ROLE@/$ROLE/g" "$INIT" > "$ROOTFS/init"
    chmod 0755 "$ROOTFS/init"
else
    install -m 0755 "$INIT" "$ROOTFS/init"
fi

# Applets reachable through argv[0]. The full applet table is inside the one
# static BusyBox binary; these symlinks cover init and useful diagnostics.
for applet in sh ash mount umount sleep cat echo grep ls mkdir rm ln mdev dmesg \
              ip ifconfig udhcpc route poweroff reboot halt ps free uname \
              hostname date id switch_root ping timeout devmem mknod dd; do
    ln -sf busybox "$ROOTFS/bin/$applet"
done

if [ "$include_service" -eq 1 ] && { [ "$ROLE" = "compat" ] || [ "$ROLE" = "service" ]; }; then
    if [ -d "$SERVICE_VM_DIR/rootfs/usr" ]; then
        cp -R "$SERVICE_VM_DIR/rootfs/usr/." "$ROOTFS/usr/"
    fi
fi

if [ "$ROLE" = "compat" ]; then
    install -m 0755 "$SERVICE_BINARY" "$ROOTFS/usr/bin/murus-service"
    install -m 0755 "$TEST_BINARY" "$ROOTFS/usr/bin/vsock-test"
    install -m 0755 "$IPC_TEST_BINARY" "$ROOTFS/usr/bin/murus-ipc-test"
    install -m 0755 "$IRQ_TEST_BINARY" "$ROOTFS/usr/bin/murus-irq-test"
    install -m 0755 "$FP_TEST_BINARY" "$ROOTFS/usr/bin/murus-fp-test"
elif [ "$ROLE" = "service" ]; then
    install -m 0755 "$SERVICE_BINARY" "$ROOTFS/usr/bin/murus-service"
else
    install -m 0755 "$TEST_BINARY" "$ROOTFS/usr/bin/vsock-test"
    install -m 0755 "$IPC_TEST_BINARY" "$ROOTFS/usr/bin/murus-ipc-test"
    install -m 0755 "$IRQ_TEST_BINARY" "$ROOTFS/usr/bin/murus-irq-test"
    install -m 0755 "$FP_TEST_BINARY" "$ROOTFS/usr/bin/murus-fp-test"
fi

if [ "$ROLE" != "compat" ]; then
    printf '%s\n' "$ROLE" > "$ROOTFS/etc/murus-role"
fi
install -m 0644 "$ROOTFS_IMAGE" "$ROOTFS/rootfs.ext2"

# The kernel mounts devtmpfs, but pre-create the console and a few standard
# nodes as well so early init and a failed devtmpfs mount still have a console.
# 204:64 is the arm64 PL011 ttyAMA0 major/minor.
"$PYTHON" "$REPO_ROOT/scripts/mkcpio.py" "$ROOTFS" "$OUT" \
    --dev dev/console:5:1:600 \
    --dev dev/null:1:3:666 \
    --dev dev/zero:1:5:666 \
    --dev dev/ttyAMA0:204:64:660

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}
echo "build-initramfs: role=$ROLE $OUT"
echo "build-initramfs: size $(wc -c < "$OUT") bytes sha256 $(sha256_file "$OUT")"
