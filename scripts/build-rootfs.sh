#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
#
# Assemble a static-BusyBox root filesystem tree and pack it as an ext2 image
# for virtio-blk. --role selects the exclusive payload:
#   service  service /init, service-vm /usr overlay and murus-service only
#   guest1/guest2  guest /init with that role's marker and guest test helpers
#   compat   transitional mixed tree used by the pre-role shared Linux image
#
# Each role image also carries /etc/murus-role so validation and runtime logs
# can identify it without parsing the init script.
set -euo pipefail

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
WORKSPACE_ROOT=${WORKSPACE_ROOT:-$(CDPATH= cd -- "$REPO_ROOT/.." && pwd)}
OUT_DIR=${OUT_DIR:-$WORKSPACE_ROOT/tarball/artifacts}
SERVICE_VM_DIR=${SERVICE_VM_DIR:-$WORKSPACE_ROOT/service-vm}
BUSYBOX=${BUSYBOX:-$OUT_DIR/busybox}
SERVICE_BINARY=${SERVICE_BINARY:-$OUT_DIR/murus-service}
TEST_BINARY=${TEST_BINARY:-$OUT_DIR/vsock-test}
IPC_TEST_BINARY=${IPC_TEST_BINARY:-$OUT_DIR/murus-ipc-test}
IRQ_TEST_BINARY=${IRQ_TEST_BINARY:-$OUT_DIR/murus-irq-test}
FP_TEST_BINARY=${FP_TEST_BINARY:-$OUT_DIR/murus-fp-test}
OUT=${OUT:-}
LABEL=${LABEL:-}
PYTHON=${PYTHON:-python3}
ROLE=${ROLE:-compat}
INIT=${INIT:-}
export PYTHONDONTWRITEBYTECODE=1

while [ "$#" -gt 0 ]; do
    case "$1" in
        --role) ROLE=$2; shift 2 ;;
        --busybox) BUSYBOX=$2; shift 2 ;;
        --init) INIT=$2; shift 2 ;;
        --service-binary) SERVICE_BINARY=$2; shift 2 ;;
        --test-binary) TEST_BINARY=$2; shift 2 ;;
        --ipc-test-binary) IPC_TEST_BINARY=$2; shift 2 ;;
        --irq-test-binary) IRQ_TEST_BINARY=$2; shift 2 ;;
        --fp-test-binary) FP_TEST_BINARY=$2; shift 2 ;;
        --out) OUT=$2; shift 2 ;;
        --label) LABEL=$2; shift 2 ;;
        -h|--help)
            sed -n '2,11p' "$0"; exit 0 ;;
        *) echo "build-rootfs: unknown argument: $1" >&2; exit 2 ;;
    esac
done

case "$ROLE" in
    compat)
        : "${INIT:=$REPO_ROOT/rootfs/init}"
        : "${OUT:=$OUT_DIR/rootfs.ext2}"
        : "${LABEL:=murus-rootfs}"
        ;;
    service)
        : "${INIT:=$SERVICE_VM_DIR/rootfs/init}"
        : "${OUT:=$OUT_DIR/rootfs.service.ext2}"
        : "${LABEL:=murus-service}"
        ;;
    guest1|guest2)
        : "${INIT:=$REPO_ROOT/rootfs/init.guest}"
        : "${OUT:=$OUT_DIR/rootfs.$ROLE.ext2}"
        : "${LABEL:=murus-$ROLE}"
        ;;
    *)
        echo "build-rootfs: unknown role '$ROLE' (use compat, service, guest1 or guest2)" >&2
        exit 2
        ;;
esac

# The Murus Python tooling requires Python >= 3.7.
if ! command -v "$PYTHON" >/dev/null 2>&1; then
    echo "build-rootfs: $PYTHON not found; set PYTHON=/path/to/python3" >&2
    exit 1
fi
if ! "$PYTHON" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 7) else 1)'; then
    python_version=$("$PYTHON" -c 'import sys; print("%d.%d" % sys.version_info[:2])' 2>/dev/null || echo unknown)
    echo "build-rootfs: $PYTHON is Python $python_version, but Python >= 3.7 is required; set PYTHON=/path/to/python3 (e.g. export PYTHON=/usr/bin/python3)" >&2
    exit 1
fi

if [ ! -f "$BUSYBOX" ]; then
    echo "build-rootfs: static BusyBox not found at $BUSYBOX" >&2
    echo "  build it with service-vm/scripts/build-busybox.sh or pass --busybox FILE" >&2
    exit 1
fi
if [ ! -f "$INIT" ]; then
    echo "build-rootfs: init not found at $INIT" >&2
    exit 1
fi

require_file() {
    local what=$1 path=$2 option=$3
    if [ ! -f "$path" ]; then
        echo "build-rootfs: $what not found at $path" >&2
        echo "  build it with scripts/build-tests.sh or pass $option FILE" >&2
        exit 1
    fi
}

case "$ROLE" in
    compat|guest1|guest2)
        require_file "guest test binary" "$TEST_BINARY" "--test-binary"
        require_file "Linux IPC test binary" "$IPC_TEST_BINARY" "--ipc-test-binary"
        require_file "Linux IRQ test binary" "$IRQ_TEST_BINARY" "--irq-test-binary"
        require_file "Linux FP test binary" "$FP_TEST_BINARY" "--fp-test-binary"
        ;;
    service)
        if [ ! -f "$SERVICE_BINARY" ]; then
            echo "build-rootfs: service backend not found at $SERVICE_BINARY" >&2
            echo "  build it with service-vm/scripts/build-service.sh or pass --service-binary FILE" >&2
            exit 1
        fi
        ;;
esac

STAGE=$(mktemp -d "${TMPDIR:-/tmp}/murus-rootfs.XXXXXX")
cleanup() { rm -rf "$STAGE"; }
trap cleanup EXIT INT TERM

mkdir -p "$STAGE"/bin "$STAGE"/sbin "$STAGE"/proc "$STAGE"/sys \
         "$STAGE"/dev "$STAGE"/tmp "$STAGE"/mnt "$STAGE"/run "$STAGE"/etc \
         "$STAGE"/usr/bin "$STAGE"/usr/sbin "$STAGE"/lost+found

install -m 0755 "$BUSYBOX" "$STAGE/bin/busybox"
if [ "$ROLE" = "guest1" ] || [ "$ROLE" = "guest2" ]; then
    sed "s/@MURUS_ROLE@/$ROLE/g" "$INIT" > "$STAGE/init"
    chmod 0755 "$STAGE/init"
else
    install -m 0755 "$INIT" "$STAGE/init"
fi

for applet in sh ash mount umount sleep cat echo grep ls mkdir rm ln mdev dmesg \
              ip ifconfig udhcpc route poweroff reboot halt ps free uname \
              hostname date id switch_root ping timeout devmem mknod dd; do
    ln -sf busybox "$STAGE/bin/$applet"
done
# Common locations expected by scripts and by future backend programs.
ln -sf ../bin/busybox "$STAGE/sbin/init"
ln -sf ../bin/busybox "$STAGE/sbin/mdev"

if [ "$ROLE" = "compat" ] || [ "$ROLE" = "service" ]; then
    if [ -d "$SERVICE_VM_DIR/rootfs/usr" ]; then
        cp -R "$SERVICE_VM_DIR/rootfs/usr/." "$STAGE/usr/"
    fi
fi

if [ "$ROLE" = "compat" ]; then
    install -m 0755 "$TEST_BINARY" "$STAGE/usr/bin/vsock-test"
    install -m 0755 "$IPC_TEST_BINARY" "$STAGE/usr/bin/murus-ipc-test"
    install -m 0755 "$IRQ_TEST_BINARY" "$STAGE/usr/bin/murus-irq-test"
    install -m 0755 "$FP_TEST_BINARY" "$STAGE/usr/bin/murus-fp-test"
elif [ "$ROLE" = "service" ]; then
    install -m 0755 "$SERVICE_BINARY" "$STAGE/usr/bin/murus-service"
else
    install -m 0755 "$TEST_BINARY" "$STAGE/usr/bin/vsock-test"
    install -m 0755 "$IPC_TEST_BINARY" "$STAGE/usr/bin/murus-ipc-test"
    install -m 0755 "$IRQ_TEST_BINARY" "$STAGE/usr/bin/murus-irq-test"
    install -m 0755 "$FP_TEST_BINARY" "$STAGE/usr/bin/murus-fp-test"
fi

if [ "$ROLE" != "compat" ]; then
    printf '%s\n' "$ROLE" > "$STAGE/etc/murus-role"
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
echo "build-rootfs: role=$ROLE $OUT"
echo "build-rootfs: size $(wc -c < "$OUT") bytes sha256 $(sha256_file "$OUT")"
