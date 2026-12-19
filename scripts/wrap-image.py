#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
"""Wrap a raw guest payload in the 64-byte Murus image header.

Format (little-endian, from murus/crates/hv-core/src/image.rs):
magic 0x5552554d ("MURU"), version 1, kind 2=bare-metal / 3=Linux Image,
flags 0, header_size 64, payload_size, payload_align 4096, max_size 64 MiB,
CRC-32 IEEE of the payload, load_offset, entry_offset, 16 reserved zero bytes.

The wrapper itself does not pad or transform the payload. murus-config can
also wrap a raw Image by itself; this script produces the same on-disk image
without depending on the Rust tool.
"""

import argparse
import hashlib
import struct
import sys
import zlib

MAGIC = 0x5552554D
VERSION = 1
KINDS = {"baremetal": 2, "linux": 3}
HEADER_SIZE = 64
ALIGN = 4096
MAX_SIZE = 64 * 1024 * 1024
ARM64_IMAGE_MAGIC = 0x644D5241


def int_auto(text: str) -> int:
    return int(text, 0)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", help="raw payload (for --kind linux, an arm64 Image)")
    parser.add_argument("output", help="output Murus image")
    parser.add_argument("--kind", choices=sorted(KINDS), default="linux")
    parser.add_argument("--load-offset", type=int_auto, default=0,
                        help="payload offset from the partition base (default 0)")
    parser.add_argument("--entry-offset", type=int_auto, default=0,
                        help="entry point offset from the partition base (default 0)")
    args = parser.parse_args()

    with open(args.input, "rb") as stream:
        payload = stream.read()
    if not payload:
        parser.error("input payload is empty")
    if len(payload) > MAX_SIZE:
        parser.error(f"payload is {len(payload)} bytes, over the 64 MiB image limit")
    if args.kind == "linux":
        if len(payload) < 0x40 or struct.unpack_from("<I", payload, 0x38)[0] != ARM64_IMAGE_MAGIC:
            parser.error("--kind linux requires an arm64 Linux Image (magic at offset 0x38)")

    header = struct.pack(
        "<IHHIIIIIIQQ",
        MAGIC, VERSION, KINDS[args.kind], 0, HEADER_SIZE,
        len(payload), ALIGN, MAX_SIZE, zlib.crc32(payload) & 0xFFFFFFFF,
        args.load_offset, args.entry_offset,
    ) + b"\0" * 16
    assert len(header) == HEADER_SIZE

    with open(args.output, "wb") as stream:
        stream.write(header)
        stream.write(payload)

    text_offset = struct.unpack_from("<Q", payload, 0x08)[0] if args.kind == "linux" else None
    print(f"wrap-image: {args.output}")
    print(f"wrap-image: kind={args.kind} payload={len(payload)} crc32=0x{zlib.crc32(payload) & 0xFFFFFFFF:08x} "
          f"load_offset=0x{args.load_offset:x} entry_offset=0x{args.entry_offset:x}")
    if text_offset is not None:
        print(f"wrap-image: raw arm64 header text_offset=0x{text_offset:x}")
    print(f"wrap-image: total={HEADER_SIZE + len(payload)} sha256="
          f"{hashlib.sha256(header + payload).hexdigest()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
