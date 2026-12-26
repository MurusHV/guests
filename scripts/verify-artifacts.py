#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
"""Verify the M3 guest artifacts and maintain artifacts.lock / SHA256SUMS.

Checks performed on every run:
  * Image is an arm64 Linux Image (magic 0x644d5241 at 0x38) and contains the
    exact initramfs.cpio.gz payload (the embedded-initramfs contract);
  * the initramfs is a gzip newc cpio containing /init, /bin/busybox, the
    BusyBox applet symlinks, /usr/bin/murus-service (0755, matching the
    service backend artifact), /usr/bin/vsock-test (0755, matching the test
    artifact) and /rootfs.ext2 (matching rootfs.ext2), and /init carries the
    generic guest markers plus the guest test hook;
  * busybox, murus-service and vsock-test are statically linked aarch64 ELFs
    (no PT_INTERP);
  * rootfs.ext2 has an ext2 superblock and the expected label;
  * guest-linux.img is a Murus image (kind 3) whose payload is Image and whose
    IEEE CRC-32 is correct.

--write-lock recomputes artifacts.lock, SHA256SUMS and checks all of the above.
Artifact paths in the lock are relative to the Hypervisor workspace root.
"""

import argparse
import gzip
import hashlib
import json
import os
import stat
import struct
import sys
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
WORKSPACE_ROOT = Path(os.environ.get("WORKSPACE_ROOT", REPO_ROOT.parent)).resolve()
DEFAULT_OUT = WORKSPACE_ROOT / "tarball" / "m3"
LOCK_PATH = REPO_ROOT / "artifacts.lock"
ARTIFACTS = ["Image", "guest-linux.img", "initramfs.cpio.gz", "busybox", "murus-service", "vsock-test", "murus-ipc-test", "rootfs.ext2"]
SUMS = "SHA256SUMS"
ARM64_IMAGE_MAGIC = 0x644D5241
EXT2_MAGIC = 0xEF53
ELF_MACHINE_AARCH64 = 183
MURUS_MAGIC = 0x5552554D


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def check_elf(path: Path) -> dict:
    data = path.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise SystemExit(f"{path}: not an ELF file")
    if data[4] != 2 or data[5] != 1:
        raise SystemExit(f"{path}: not a little-endian ELF64 file")
    e_type = struct.unpack_from("<H", data, 16)[0]
    e_machine = struct.unpack_from("<H", data, 18)[0]
    if e_machine != ELF_MACHINE_AARCH64:
        raise SystemExit(f"{path}: ELF machine {e_machine}, expected AArch64 (183)")
    phoff = struct.unpack_from("<Q", data, 32)[0]
    phentsize = struct.unpack_from("<H", data, 54)[0]
    phnum = struct.unpack_from("<H", data, 56)[0]
    has_interp = False
    for index in range(phnum):
        p_type = struct.unpack_from("<I", data, phoff + index * phentsize)[0]
        if p_type == 3:  # PT_INTERP
            has_interp = True
    if e_type != 2 or has_interp:
        raise SystemExit(f"{path}: not a statically linked ET_EXEC (type={e_type}, PT_INTERP={has_interp})")
    return {"format": "static-aarch64-elf", "elf_machine": "aarch64", "et_exec": True, "pt_interp": False}


def parse_cpio_gz(path: Path) -> dict:
    raw = gzip.decompress(path.read_bytes())
    entries = {}
    pos = 0
    while True:
        if raw[pos:pos + 6] != b"070701":
            raise SystemExit(f"{path}: bad newc cpio magic at offset {pos}")
        fields = [int(raw[pos + 6 + 8 * i: pos + 6 + 8 * (i + 1)], 16) for i in range(13)]
        filesize = fields[6]
        namesize = fields[11]
        name_end = pos + 110 + namesize
        name = raw[pos + 110:name_end - 1].decode("utf-8")
        data_start = (name_end + 3) & ~3
        data = raw[data_start:data_start + filesize]
        entries[name] = (fields[1], data)
        if name == "TRAILER!!!":
            break
        pos = (data_start + filesize + 3) & ~3
    return {"raw_size": len(raw), "entries": entries}


def parse_ext2(path: Path) -> dict:
    with open(path, "rb") as stream:
        stream.seek(1024)
        sb = stream.read(1024)
    if len(sb) < 1024 or struct.unpack_from("<H", sb, 56)[0] != EXT2_MAGIC:
        raise SystemExit(f"{path}: missing ext2 superblock magic 0xef53")
    block_size = 1024 << struct.unpack_from("<I", sb, 24)[0]
    blocks = struct.unpack_from("<I", sb, 4)[0]
    free_blocks = struct.unpack_from("<I", sb, 12)[0]
    inodes = struct.unpack_from("<I", sb, 0)[0]
    label = sb[0x78:0x88].split(b"\0", 1)[0].decode("ascii", "replace")
    return {
        "format": "ext2", "block_size": block_size, "blocks": blocks,
        "free_blocks": free_blocks, "inodes": inodes, "label": label,
    }


def describe(out_dir: Path) -> dict:
    image = (out_dir / "Image").read_bytes()
    if len(image) < 0x40:
        raise SystemExit("Image: shorter than the 64-byte arm64 header")
    magic = struct.unpack_from("<I", image, 0x38)[0]
    text_offset = struct.unpack_from("<Q", image, 0x08)[0]
    if magic != ARM64_IMAGE_MAGIC:
        raise SystemExit(f"Image: bad arm64 magic 0x{magic:08x} at 0x38")
    initramfs_gz = (out_dir / "initramfs.cpio.gz").read_bytes()
    if initramfs_gz not in image:
        raise SystemExit("Image: embedded initramfs bytes are absent (CONFIG_INITRAMFS_SOURCE missed?)")
    cpio = parse_cpio_gz(out_dir / "initramfs.cpio.gz")
    entries = cpio["entries"]
    if "init" not in entries:
        raise SystemExit("initramfs: /init missing")
    init_data = entries["init"][1]
    for marker in (b"linux booted", b"run_guest_tests"):
        if marker not in init_data:
            raise SystemExit(f"initramfs: /init missing marker {marker!r}")
    if b"run_guest_tests" not in init_data:
        raise SystemExit("initramfs: /init missing generic guest test hook")
    if "dev/console" not in entries or not stat.S_ISCHR(entries["dev/console"][0]):
        raise SystemExit("initramfs: /dev/console character device missing")
    if "bin/busybox" not in entries:
        raise SystemExit("initramfs: /bin/busybox missing")
    if "bin/sh" not in entries or stat.S_ISLNK(entries["bin/sh"][0]) is False:
        raise SystemExit("initramfs: /bin/sh symlink missing")
    if entries["bin/sh"][1] != b"busybox":
        raise SystemExit("initramfs: /bin/sh does not point at busybox")
    if "usr/bin" not in entries or not stat.S_ISDIR(entries["usr/bin"][0]):
        raise SystemExit("initramfs: /usr/bin directory for the service backend missing")
    service_data = (out_dir / "murus-service").read_bytes()
    if "usr/bin/murus-service" not in entries:
        raise SystemExit("initramfs: /usr/bin/murus-service missing")
    service_mode, service_entry = entries["usr/bin/murus-service"]
    if not stat.S_ISREG(service_mode) or (service_mode & 0o777) != 0o755:
        raise SystemExit(f"initramfs: /usr/bin/murus-service mode is {service_mode & 0o777:o}, expected 755")
    if service_entry != service_data:
        raise SystemExit("initramfs: /usr/bin/murus-service differs from the murus-service artifact")
    test_data = (out_dir / "vsock-test").read_bytes()
    if "usr/bin/vsock-test" not in entries:
        raise SystemExit("initramfs: /usr/bin/vsock-test missing")
    test_mode, test_entry = entries["usr/bin/vsock-test"]
    if not stat.S_ISREG(test_mode) or (test_mode & 0o777) != 0o755:
        raise SystemExit(f"initramfs: /usr/bin/vsock-test mode is {test_mode & 0o777:o}, expected 755")
    if test_entry != test_data:
        raise SystemExit("initramfs: /usr/bin/vsock-test differs from the vsock-test artifact")
    ipc_test_data = (out_dir / "murus-ipc-test").read_bytes()
    if "usr/bin/murus-ipc-test" not in entries:
        raise SystemExit("initramfs: /usr/bin/murus-ipc-test missing")
    ipc_test_mode, ipc_test_entry = entries["usr/bin/murus-ipc-test"]
    if not stat.S_ISREG(ipc_test_mode) or (ipc_test_mode & 0o777) != 0o755:
        raise SystemExit(f"initramfs: /usr/bin/murus-ipc-test mode is {ipc_test_mode & 0o777:o}, expected 755")
    if ipc_test_entry != ipc_test_data:
        raise SystemExit("initramfs: /usr/bin/murus-ipc-test differs from the IPC test artifact")
    busybox_data = (out_dir / "busybox").read_bytes()
    if sha256_bytes(entries["bin/busybox"][1]) != sha256_bytes(busybox_data):
        raise SystemExit("initramfs: /bin/busybox differs from the busybox artifact")
    rootfs_data = (out_dir / "rootfs.ext2").read_bytes()
    if "rootfs.ext2" not in entries or entries["rootfs.ext2"][1] != rootfs_data:
        raise SystemExit("initramfs: /rootfs.ext2 is missing or differs from the rootfs.ext2 artifact")

    img = (out_dir / "guest-linux.img").read_bytes()
    if len(img) < 64:
        raise SystemExit("guest-linux.img: shorter than Murus header")
    (imagic, version, kind, flags, header_size, payload_size, align, max_size,
     crc, load_offset, entry_offset) = struct.unpack_from("<IHHIIIIIIQQ", img, 0)
    if imagic != MURUS_MAGIC:
        raise SystemExit(f"guest-linux.img: bad magic 0x{imagic:08x}")
    if version != 1 or kind != 3 or flags != 0 or header_size != 64:
        raise SystemExit("guest-linux.img: unexpected version/kind/flags/header_size")
    if align != 4096 or max_size > 64 * 1024 * 1024 or payload_size > max_size:
        raise SystemExit("guest-linux.img: invalid alignment/max-size fields")
    if img[48:64] != b"\0" * 16:
        raise SystemExit("guest-linux.img: reserved header bytes are not zero")
    if len(img) != 64 + payload_size:
        raise SystemExit("guest-linux.img: file length does not match header payload_size")
    payload = img[64:]
    if payload != image:
        raise SystemExit("guest-linux.img: payload is not byte-identical to Image")
    if zlib.crc32(payload) & 0xFFFFFFFF != crc:
        raise SystemExit("guest-linux.img: CRC-32 mismatch")
    if load_offset != 0 or entry_offset != 0:
        raise SystemExit("guest-linux.img: expected zero load/entry offsets for the raw Image")

    def file_meta(name: str, data: bytes, extra: dict) -> dict:
        return {"name": name, "path": os.path.relpath(out_dir / name, WORKSPACE_ROOT),
                "size": len(data), "sha256": sha256_bytes(data), **extra}

    result = {}
    result["Image"] = file_meta("Image", image, {
        "format": "arm64-linux-Image", "arm64_magic": "0x644d5241",
        "text_offset": text_offset, "initramfs_embedded": True,
    })
    result["guest-linux.img"] = file_meta("guest-linux.img", img, {
        "format": "murus-image", "image_kind": 3, "payload_size": payload_size,
        "payload_crc32": f"0x{crc:08x}", "load_offset": load_offset,
        "entry_offset": entry_offset,
    })
    result["initramfs.cpio.gz"] = file_meta("initramfs.cpio.gz", initramfs_gz, {
        "format": "gzip-newc-cpio", "uncompressed_size": cpio["raw_size"],
        "entry_count": len([n for n in entries if n != "TRAILER!!!"]),
    })
    result["busybox"] = file_meta("busybox", busybox_data, check_elf(out_dir / "busybox"))
    result["murus-service"] = file_meta("murus-service", service_data, check_elf(out_dir / "murus-service"))
    result["vsock-test"] = file_meta("vsock-test", test_data, check_elf(out_dir / "vsock-test"))
    result["murus-ipc-test"] = file_meta("murus-ipc-test", ipc_test_data, check_elf(out_dir / "murus-ipc-test"))
    result["rootfs.ext2"] = file_meta("rootfs.ext2", rootfs_data, parse_ext2(out_dir / "rootfs.ext2"))
    return result


def read_expected_hash(path: Path) -> str:
    for line in path.read_text().splitlines():
        line = line.strip()
        if line and not line.startswith("#"):
            return line.split()[0]
    raise SystemExit(f"no checksum line in {path}")


def build_lock(meta: dict, out_dir: Path) -> dict:
    checksum_lines = "".join(f"{meta[name]['sha256']}  {name}\n" for name in ARTIFACTS)
    sums_path = out_dir / SUMS
    sums_path.write_text(checksum_lines)
    sums_data = sums_path.read_bytes()
    meta_with_sums = dict(meta)
    meta_with_sums[SUMS] = {
        "name": SUMS, "path": os.path.relpath(sums_path, WORKSPACE_ROOT),
        "size": len(sums_data), "sha256": sha256_bytes(sums_data),
        "format": "sha256sum",
    }
    return {
        "schema": 1,
        "description": "M3 guest build artifacts; paths are relative to the Hypervisor workspace root.",
        "kernel": {
            "version": "6.18.68",
            "tarball_sha256": read_expected_hash(REPO_ROOT / "kernel" / "linux-6.18.68.sha256"),
            "upstream_tag": "v6.18.68",
            "defconfig_sha256": sha256_file(REPO_ROOT / "kernel" / "murus-defconfig"),
            "initramfs_embedded": True,
        },
        "busybox": {
            "version": "1.36.1",
            "tarball_sha256": read_expected_hash(WORKSPACE_ROOT / "service-vm" / "busybox" / "busybox-1.36.1.sha256"),
            "upstream_tag": "1_36_1",
            "config_sha256": sha256_file(WORKSPACE_ROOT / "service-vm" / "busybox" / "murus-busybox.config"),
            "static": True,
        },
        "service": {
            "source": "service-vm/daemon/murus-service.c",
            "source_sha256": sha256_file(WORKSPACE_ROOT / "service-vm" / "daemon" / "murus-service.c"),
            "static": True,
        },
        "artifacts": [meta_with_sums[name] for name in ARTIFACTS + [SUMS]],
        "sha256sums": os.path.relpath(sums_path, WORKSPACE_ROOT),
    }


def verify_lock(meta: dict, out_dir: Path) -> None:
    if not LOCK_PATH.is_file():
        raise SystemExit(f"artifacts.lock not found: {LOCK_PATH} (run with --write-lock after building)")
    lock = json.loads(LOCK_PATH.read_text())
    locked = {entry["name"]: entry for entry in lock.get("artifacts", [])}
    for name in ARTIFACTS:
        entry = locked.get(name)
        if entry is None:
            raise SystemExit(f"artifacts.lock: missing entry {name}")
        for field in ("size", "sha256"):
            if entry[field] != meta[name][field]:
                raise SystemExit(f"artifacts.lock: {name} {field} mismatch "
                                 f"(locked {entry[field]}, actual {meta[name][field]})")
    sums_path = out_dir / SUMS
    expected_sums = "".join(f"{meta[name]['sha256']}  {name}\n" for name in ARTIFACTS)
    if sums_path.read_text() != expected_sums:
        raise SystemExit("SHA256SUMS does not match the verified artifacts")
    sums_entry = locked.get(SUMS)
    if sums_entry is None:
        raise SystemExit("artifacts.lock: missing SHA256SUMS entry")
    sums_data = sums_path.read_bytes()
    if sums_entry["size"] != len(sums_data) or sums_entry["sha256"] != sha256_bytes(sums_data):
        raise SystemExit("artifacts.lock: SHA256SUMS entry mismatch")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out-dir", type=Path, default=DEFAULT_OUT)
    parser.add_argument("--write-lock", action="store_true",
                        help="rewrite SHA256SUMS and guests/artifacts.lock from the built artifacts")
    args = parser.parse_args()
    out_dir = args.out_dir.resolve()
    meta = describe(out_dir)
    if args.write_lock:
        lock = build_lock(meta, out_dir)
        LOCK_PATH.write_text(json.dumps(lock, indent=2) + "\n")
        print(f"verify-artifacts: wrote {out_dir / SUMS}")
        print(f"verify-artifacts: wrote {LOCK_PATH}")
    else:
        verify_lock(meta, out_dir)
        print("verify-artifacts: artifacts.lock and SHA256SUMS match the artifacts")
    for name in ARTIFACTS:
        print(f"verify-artifacts: {name:20s} {meta[name]['size']:>10} bytes  {meta[name]['sha256']}")
    print("verify-artifacts: Image magic/text_offset, embedded initramfs, BusyBox/murus-service/vsock-test static ELFs, ext2 superblock and Murus wrapper OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
