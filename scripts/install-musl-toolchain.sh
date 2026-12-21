#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
#
# Install a minimal aarch64 musl C sysroot from the Alpine Linux package
# repositories and expose it as an `aarch64-linux-musl-gcc` wrapper around the
# distribution's aarch64-linux-gnu GCC. This avoids depending on a third-party
# prebuilt toolchain download in CI.
set -euo pipefail

ALPINE_BRANCH=${ALPINE_BRANCH:-v3.20}
ALPINE_REPO=${ALPINE_REPO:-https://dl-cdn.alpinelinux.org/alpine}
ALPINE_ARCH=${ALPINE_ARCH:-aarch64}
ALPINE_MUSL_PREFIX=${ALPINE_MUSL_PREFIX:-/opt/alpine-musl}
MUSL_WRAPPER_DIR=${MUSL_WRAPPER_DIR:-/opt/musl/bin}
MUSL_HOST_ARCH=${MUSL_HOST_ARCH:-x86_64}

if ! command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
    echo "install-musl-toolchain: aarch64-linux-gnu-gcc not found" >&2
    exit 1
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/murus-musl.XXXXXX")
trap 'rm -rf "$tmp"' EXIT INT TERM

repo_main="$ALPINE_REPO/$ALPINE_BRANCH/main"
index_url="$repo_main/$MUSL_HOST_ARCH/APKINDEX.tar.gz"
echo "install-musl-toolchain: fetching $index_url"
curl -fsSL --retry 3 --connect-timeout 20 -o "$tmp/APKINDEX.tar.gz" "$index_url"

apk_name=$(tar -xzOf "$tmp/APKINDEX.tar.gz" APKINDEX | awk '
    BEGIN { RS=""; FS="\n" }
    {
        p=""; v="";
        for (i=1; i<=NF; i++) {
            if ($i ~ /^P:/) p=substr($i,3);
            if ($i ~ /^V:/) v=substr($i,3);
        }
        if (p == "apk-tools-static" && v != "") print p "-" v ".apk"
    }' | head -n 1)
if [ -z "$apk_name" ]; then
    echo "install-musl-toolchain: apk-tools-static not found in APKINDEX" >&2
    exit 1
fi

echo "install-musl-toolchain: fetching $apk_name"
curl -fsSL --retry 3 --connect-timeout 20 -o "$tmp/apk-tools-static.apk" \
    "$repo_main/$MUSL_HOST_ARCH/$apk_name"
mkdir -p "$tmp/apk"
tar -xzf "$tmp/apk-tools-static.apk" -C "$tmp/apk"
apk_static="$tmp/apk/sbin/apk.static"
if [ ! -x "$apk_static" ]; then
    echo "install-musl-toolchain: apk.static not found in $apk_name" >&2
    exit 1
fi

mkdir -p "$ALPINE_MUSL_PREFIX" "$MUSL_WRAPPER_DIR"
"$apk_static" --root "$ALPINE_MUSL_PREFIX" --initdb --arch "$ALPINE_ARCH" \
    --allow-untrusted --no-cache --repository "$repo_main" \
    add musl musl-dev linux-headers

for f in "$ALPINE_MUSL_PREFIX/usr/lib/crt1.o" \
         "$ALPINE_MUSL_PREFIX/usr/lib/libc.a" \
         "$ALPINE_MUSL_PREFIX/usr/include/stdio.h" \
         "$ALPINE_MUSL_PREFIX/usr/include/linux/pkt_sched.h"; do
    if [ ! -f "$f" ]; then
        echo "install-musl-toolchain: expected sysroot file missing: $f" >&2
        exit 1
    fi
done
if ! grep -q 'TC_CBQ_MAXPRIO' "$ALPINE_MUSL_PREFIX/usr/include/linux/pkt_sched.h"; then
    echo "install-musl-toolchain: sysroot linux headers lack CBQ definitions" >&2
    exit 1
fi

wrapper="$MUSL_WRAPPER_DIR/aarch64-linux-musl-gcc"
cat > "$wrapper" <<WRAPPER
#!/bin/sh
exec aarch64-linux-gnu-gcc --sysroot="$ALPINE_MUSL_PREFIX" \
  -isystem "$ALPINE_MUSL_PREFIX/usr/include" \
  -L"$ALPINE_MUSL_PREFIX/usr/lib" "\$@"
WRAPPER
chmod 0755 "$wrapper"
# Build systems may use the full CROSS_COMPILE prefix for binutils too. Keep
# the musl prefix pointed at the distribution binutils while GCC carries the
# musl sysroot.
for tool in ar as ld nm objcopy objdump ranlib readelf size strings strip; do
    target=$(command -v "aarch64-linux-gnu-$tool" || true)
    if [ -n "$target" ]; then
        ln -sf "$target" "$MUSL_WRAPPER_DIR/aarch64-linux-musl-$tool"
    fi
done
"$wrapper" --version | head -n 1
echo "install-musl-toolchain: wrapper $wrapper (sysroot $ALPINE_MUSL_PREFIX)"
