#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
"""Create a deterministic gzip-compressed `newc` cpio archive from a rootfs dir.

This is intentionally self-contained: it avoids host `cpio`, `find -printf`
and filesystem metadata differences so the initramfs is reproducible on macOS
and Linux.  Entries are sorted, owned by root, and stamped from
SOURCE_DATE_EPOCH (default 0).  Device nodes are created as cpio entries and do
not need mknod privileges on the build host.
"""

import argparse
import gzip
import os
import stat
import sys

MAGIC = b"070701"


def pad4(data: bytes) -> bytes:
    return data + b"\0" * ((4 - len(data) % 4) % 4)


def newc_entry(name: str, mode: int, data: bytes, ino: int, mtime: int,
               nlink: int = 1, rdevmajor: int = 0, rdevminor: int = 0) -> bytes:
    name_b = name.encode("utf-8") + b"\0"
    fields = (
        ino, mode, 0, 0, nlink, mtime, len(data),
        0, 0, rdevmajor, rdevminor, len(name_b), 0,
    )
    header = MAGIC + b"".join(f"{value & 0xFFFFFFFF:08X}".encode() for value in fields)
    # Linux's newc parser (init/initramfs.c) computes the next header as
    # header + N_ALIGN(namesize) and requires the fixed header plus the
    # NUL-terminated name to end on a 4-byte boundary.  The 110-byte header
    # is not itself aligned, so the name padding cannot be pad4(name_b).
    name_pad = (4 - (len(header) + len(name_b)) % 4) % 4
    return header + name_b + b"\0" * name_pad + pad4(data)


def walk_root(root: str):
    """Yield (relative-name, absolute-path, lstat) with directories first."""
    yield ".", root, os.lstat(root)
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        filenames.sort()
        for dirname in dirnames:
            path = os.path.join(dirpath, dirname)
            rel = os.path.relpath(path, root).replace(os.sep, "/")
            yield rel, path, os.lstat(path)
        for filename in filenames:
            path = os.path.join(dirpath, filename)
            rel = os.path.relpath(path, root).replace(os.sep, "/")
            yield rel, path, os.lstat(path)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("rootfs", help="rootfs directory to pack")
    parser.add_argument("output", help="output .cpio.gz path")
    parser.add_argument(
        "--dev", action="append", default=[],
        metavar="NAME:MAJOR:MINOR:MODE",
        help="add a char device node (repeatable; example console:5:1:600)",
    )
    args = parser.parse_args()

    root = os.path.abspath(args.rootfs)
    if not os.path.isdir(root):
        parser.error(f"rootfs is not a directory: {root}")
    mtime = int(os.environ.get("SOURCE_DATE_EPOCH", "0") or "0")

    devices = []
    seen = set()
    for spec in args.dev:
        try:
            name, major, minor, mode = spec.rsplit(":", 3)
            devices.append((name.strip("/"), int(major, 0), int(minor, 0), int(mode, 8)))
        except ValueError:
            parser.error(f"bad --dev (want NAME:MAJOR:MINOR:MODE): {spec}")

    out = bytearray()
    ino = 0
    for rel, path, st in walk_root(root):
        if rel == ".":
            mode = stat.S_IFDIR | 0o755
            data = b""
            nlink = 2
            name = "."
        elif stat.S_ISDIR(st.st_mode):
            mode = stat.S_IFDIR | 0o755
            data = b""
            nlink = 2
            name = rel
        elif stat.S_ISLNK(st.st_mode):
            mode = stat.S_IFLNK | 0o777
            data = os.readlink(path).encode("utf-8")
            nlink = 1
            name = rel
        elif stat.S_ISREG(st.st_mode):
            mode = stat.S_IFREG | (0o755 if st.st_mode & stat.S_IXUSR else 0o644)
            with open(path, "rb") as stream:
                data = stream.read()
            nlink = 1
            name = rel
        else:
            print(f"mkcpio: refusing unsupported file type: {path}", file=sys.stderr)
            return 1
        ino += 1
        out += newc_entry(name, mode, data, ino, mtime, nlink=nlink)
        seen.add(rel)

    for name, major, minor, mode in devices:
        if name in seen:
            print(f"mkcpio: duplicate device entry: {name}", file=sys.stderr)
            return 1
        seen.add(name)
        ino += 1
        out += newc_entry(name, stat.S_IFCHR | mode, b"", ino, mtime,
                          nlink=1, rdevmajor=major, rdevminor=minor)

    ino += 1
    out += newc_entry("TRAILER!!!", 0, b"", ino, mtime, nlink=1)

    out_dir = os.path.dirname(os.path.abspath(args.output))
    os.makedirs(out_dir, exist_ok=True)
    with open(args.output, "wb") as raw:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw, compresslevel=9,
                           mtime=0) as gz:
            gz.write(bytes(out))
    print(f"mkcpio: wrote {args.output} ({len(out)} cpio bytes, mtime={mtime})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
