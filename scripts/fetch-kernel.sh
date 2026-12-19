#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
#
# Ensure the locked Linux 6.18.68 tarball is present and matches the tracked
# SHA-256, then optionally extract it for building. The tarball cache defaults
# to <workspace>/tarball, shared by the kernel and the service-VM rootfs.
set -euo pipefail

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
WORKSPACE_ROOT=${WORKSPACE_ROOT:-$(CDPATH= cd -- "$REPO_ROOT/.." && pwd)}
TARBALL_DIR=${TARBALL_DIR:-$WORKSPACE_ROOT/tarball}
BUILD_DIR=${BUILD_DIR:-$TARBALL_DIR/build}
CHECKSUM=${KERNEL_CHECKSUM:-$REPO_ROOT/kernel/linux-6.18.68.sha256}
TARBALL=${KERNEL_TARBALL:-$TARBALL_DIR/linux-6.18.68.tar.xz}
SOURCE_DIR_NAME=linux-6.18.68
SOURCE_DIR=${KERNEL_SRC:-$BUILD_DIR/$SOURCE_DIR_NAME}

verify_only=0
extract=0
while [ "$#" -gt 0 ]; do
    case "$1" in
        --verify-only) verify_only=1; shift ;;
        --extract) extract=1; shift ;;
        -h|--help)
            echo "usage: fetch-kernel.sh [--verify-only] [--extract]"
            echo "  verifies the tracked SHA-256; downloads only if the tarball is absent"
            echo "  --extract also unpacks the tarball to KERNEL_SRC/BUILD_DIR"
            exit 0 ;;
        *) echo "fetch-kernel: unknown argument: $1" >&2; exit 2 ;;
    esac
done

if [ ! -f "$CHECKSUM" ]; then
    echo "fetch-kernel: checksum file not found: $CHECKSUM" >&2
    exit 1
fi

read -r expected filename < <(awk '!/^#/ && NF >= 2 {print $1, $2; exit}' "$CHECKSUM")
url=$(sed -n 's/^# Upstream URL:[[:space:]]*//p' "$CHECKSUM" | head -n 1)
mirror=$(sed -n 's/^# Mirror URL:[[:space:]]*//p' "$CHECKSUM" | head -n 1)
: "${url:?fetch-kernel: missing Upstream URL in checksum file}"
: "${filename:=linux-6.18.68.tar.xz}"

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}
check_tarball() {
    if [ ! -f "$TARBALL" ]; then
        return 1
    fi
    local actual
    actual=$(sha256_file "$TARBALL")
    if [ "$actual" != "$expected" ]; then
        echo "fetch-kernel: SHA-256 mismatch for $TARBALL" >&2
        echo "  expected $expected" >&2
        echo "  actual   $actual" >&2
        return 2
    fi
    return 0
}

rc=0
check_tarball || rc=$?
if [ "$rc" -ne 0 ]; then
    if [ "$verify_only" -eq 1 ] || [ "$rc" -eq 2 ]; then
        [ "$rc" -eq 2 ] || echo "fetch-kernel: tarball missing: $TARBALL" >&2
        echo "  download it from $url (or the mirror) into $TARBALL" >&2
        exit 1
    fi
    mkdir -p "$TARBALL_DIR"
    tmp="$TARBALL.download.$$"
    rm -f "$tmp"
    got=0
    for candidate in "$url" "$mirror"; do
        [ -n "$candidate" ] || continue
        echo "fetch-kernel: downloading $candidate"
        if command -v curl >/dev/null 2>&1; then
            curl -fL --retry 3 --connect-timeout 20 -o "$tmp" "$candidate" || true
        elif command -v wget >/dev/null 2>&1; then
            wget -O "$tmp" "$candidate" || true
        else
            echo "fetch-kernel: neither curl nor wget found" >&2
            break
        fi
        if [ -f "$tmp" ] && [ "$(sha256_file "$tmp")" = "$expected" ]; then
            mv "$tmp" "$TARBALL"
            got=1
            break
        fi
        rm -f "$tmp"
        echo "fetch-kernel: download failed or checksum mismatch: $candidate" >&2
    done
    if [ "$got" -ne 1 ]; then
        echo "fetch-kernel: could not obtain a verified tarball" >&2
        exit 1
    fi
    check_tarball
fi

echo "fetch-kernel: verified $TARBALL"
echo "fetch-kernel: sha256 $expected"

if [ "$extract" -eq 1 ]; then
    if [ -f "$SOURCE_DIR/Makefile" ]; then
        echo "fetch-kernel: source already present at $SOURCE_DIR"
    else
        mkdir -p "$(dirname -- "$SOURCE_DIR")"
        echo "fetch-kernel: extracting $TARBALL -> $(dirname -- "$SOURCE_DIR")"
        tar -xf "$TARBALL" -C "$(dirname -- "$SOURCE_DIR")"
        if [ ! -d "$SOURCE_DIR" ]; then
            mv "$(dirname -- "$SOURCE_DIR")/$SOURCE_DIR_NAME" "$SOURCE_DIR"
        fi
    fi
    if [ ! -f "$SOURCE_DIR/Makefile" ]; then
        echo "fetch-kernel: extraction did not produce $SOURCE_DIR/Makefile" >&2
        exit 1
    fi
    echo "fetch-kernel: source at $SOURCE_DIR"
fi
