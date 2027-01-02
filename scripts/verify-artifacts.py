#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
"""Verify the role guest artifacts and generate SHA256SUMS.

Every role has an independent Image, initramfs and rootfs:

  * compat      legacy mixed guest tree, initramfs.cpio.gz and guest-linux.img
  * service     service init + service-vm /usr overlay + murus-service only
  * guest1/2    guest init template + test helpers only (no service backend)
  * primacy     bare-metal guest-stub payload in a Murus image (kind 2)

The checks are deliberately cross-artifact:

  * each Image is an arm64 Linux Image containing exactly its own initramfs;
  * each initramfs embeds exactly its role's /rootfs.ext2, has the matching
    /etc/murus-role marker and its /init carries the role's expected markers;
    a service image must not contain guest test binaries and a guest image
    must not contain the service backend (and vice versa);
  * each role rootfs.ext2 has the expected ext2 label and the role marker;
  * every Murus wrapper (kind 3 for Linux, kind 2 for the primacy stub) has a
    valid header, exact payload copy and IEEE CRC-32;
  * the primacy payload stays below the guest counter at offset 0x1000;
  * busybox, murus-service and the three test helpers are statically linked
    AArch64 ELFs (no PT_INTERP).

--write-sums writes SHA256SUMS after checking all of the above. The sums file is
build output and is not tracked in the repository. Without the flag, an existing
SHA256SUMS must match the verified artifacts.
"""

import argparse
import gzip
import hashlib
import os
import stat
import struct
import sys
import zlib
from pathlib import Path
from typing import Optional

REPO_ROOT = Path(__file__).resolve().parent.parent
WORKSPACE_ROOT = Path(os.environ.get("WORKSPACE_ROOT", REPO_ROOT.parent)).resolve()
DEFAULT_OUT = WORKSPACE_ROOT / "tarball" / "artifacts"
ROLE_NAMES = ["service", "guest1", "guest2"]
ARTIFACTS = [
    "Image", "guest-linux.img", "initramfs.cpio.gz", "busybox", "murus-service",
    "vsock-test", "murus-ipc-test", "murus-irq-test", "murus-fp-test", "rootfs.ext2",
]
for _role in ROLE_NAMES:
    ARTIFACTS.extend([
        f"Image.{_role}", f"initramfs.{_role}.cpio.gz", f"rootfs.{_role}.ext2",
        f"{_role}-linux.img",
    ])
ARTIFACTS.append("primacy-stub.img")
SUMS = "SHA256SUMS"
ARM64_IMAGE_MAGIC = 0x644D5241
EXT2_MAGIC = 0xEF53
ELF_MACHINE_AARCH64 = 183
MURUS_MAGIC = 0x5552554D
TEST_ARTIFACTS = ("vsock-test", "murus-ipc-test", "murus-irq-test", "murus-fp-test")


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


def ext2_read_file(path: Path, parts: tuple) -> Optional[bytes]:
    """Read a small regular file from an ext2 image via its directory tree."""
    data = path.read_bytes()
    sb = data[1024:2048]
    if len(sb) != 1024 or struct.unpack_from("<H", sb, 56)[0] != EXT2_MAGIC:
        return None
    block_size = 1024 << struct.unpack_from("<I", sb, 24)[0]
    first_block = struct.unpack_from("<I", sb, 20)[0]
    inode_size = struct.unpack_from("<H", sb, 88)[0] or 128
    gd_off = (first_block + 1) * block_size
    inode_table = struct.unpack_from("<I", data, gd_off + 8)[0]

    def inode(number: int) -> tuple:
        off = inode_table * block_size + (number - 1) * inode_size
        mode = struct.unpack_from("<H", data, off)[0]
        size = struct.unpack_from("<I", data, off + 4)[0]
        blocks = struct.unpack_from("<15I", data, off + 40)
        return mode, size, blocks

    def block(number: int) -> bytes:
        off = number * block_size
        return data[off:off + block_size]

    def file_data(number: int) -> bytes:
        _mode, size, blocks = inode(number)
        out = bytearray()
        pointers = list(blocks[:12])
        per = block_size // 4
        if size > len(pointers) * block_size and blocks[12]:
            for index in range((size // block_size) - 12):
                pointer = struct.unpack_from(
                    "<I", block(blocks[12]), index % per * 4)[0]
                if index >= per:
                    raise SystemExit(f"{path}: unsupported large ext2 file")
                pointers.append(pointer)
        for pointer in pointers:
            if len(out) >= size:
                break
            if pointer:
                out += block(pointer)
        return bytes(out[:size])

    number = 2  # root directory
    for part in parts:
        _mode, _size, _blocks = inode(number)
        found = None
        for pointer in _blocks[:12]:
            if not pointer:
                continue
            buf = block(pointer)
            pos = 0
            while pos + 8 <= len(buf):
                ino = struct.unpack_from("<I", buf, pos)[0]
                rec_len = struct.unpack_from("<H", buf, pos + 4)[0]
                name_len = buf[pos + 6]
                name = buf[pos + 8:pos + 8 + name_len]
                if rec_len < 8:
                    return None
                if ino and name == part.encode():
                    found = ino
                    break
                pos += rec_len
            if found is not None:
                break
        if found is None:
            return None
        number = found
    return file_data(number)


def require_entry(entries: dict, name: str, path: Path) -> tuple:
    if name not in entries:
        raise SystemExit(f"{path}: /{name} missing")
    return entries[name]


def require_regular(entries: dict, name: str, mode_expected: Optional[int], path: Path) -> bytes:
    mode, data = require_entry(entries, name, path)
    if not stat.S_ISREG(mode):
        raise SystemExit(f"{path}: /{name} is not a regular file")
    if mode_expected is not None and (mode & 0o777) != mode_expected:
        raise SystemExit(f"{path}: /{name} mode is {mode & 0o777:o}, expected {mode_expected:o}")
    return data


def require_absent(entries: dict, names: tuple, path: Path, what: str) -> None:
    for name in names:
        if name in entries:
            raise SystemExit(f"{path}: {what} must not be present (/{name} found)")


def require_marker(data: bytes, markers: dict, path: Path, role: str) -> None:
    for label, marker in markers.items():
        if marker not in data:
            raise SystemExit(f"{path}: /init ({role}) missing {label} marker {marker!r}")


def check_initramfs(out_dir: Path, role: str, initramfs_name: str, rootfs_name: str) -> dict:
    path = out_dir / initramfs_name
    cpio = parse_cpio_gz(path)
    entries = cpio["entries"]
    if "TRAILER!!!" not in entries:
        raise SystemExit(f"{path}: missing cpio trailer")
    init_data = require_regular(entries, "init", 0o755, path)
    if "dev/console" not in entries or not stat.S_ISCHR(entries["dev/console"][0]):
        raise SystemExit(f"{path}: /dev/console character device missing")
    if "bin/busybox" not in entries:
        raise SystemExit(f"{path}: /bin/busybox missing")
    if "bin/sh" not in entries or not stat.S_ISLNK(entries["bin/sh"][0]) or entries["bin/sh"][1] != b"busybox":
        raise SystemExit(f"{path}: /bin/sh symlink to busybox missing")
    if "usr/bin" not in entries or not stat.S_ISDIR(entries["usr/bin"][0]):
        raise SystemExit(f"{path}: /usr/bin directory missing")
    if entries["bin/busybox"][1] != (out_dir / "busybox").read_bytes():
        raise SystemExit(f"{path}: /bin/busybox differs from the busybox artifact")

    role_marker_name = "etc/murus-role"
    if role == "compat":
        require_absent(entries, (role_marker_name,), path, "compat initramfs role marker")
        require_marker(init_data, {
            "generic boot": b"linux booted",
            "guest test hook": b"run_guest_tests",
            "IRQ test": b"murus.irq_test=1",
            "IRQ helper": b"/usr/bin/murus-irq-test",
            "explicit vsock halt": b"/usr/bin/vsock-test --halt",
            "halt result": b"isolation-2 halt request sent",
        }, path, role)
        if b"sleep 45" in init_data or b"isolation-2 poweroff scheduled" in init_data:
            raise SystemExit(f"{path}: /init still contains the fixed 45s service poweroff timer")
        require_regular(entries, "usr/bin/murus-service", 0o755, path)
        for test in TEST_ARTIFACTS:
            data = require_regular(entries, f"usr/bin/{test}", 0o755, path)
            if data != (out_dir / test).read_bytes():
                raise SystemExit(f"{path}: /usr/bin/{test} differs from the {test} artifact")
    elif role == "service":
        require_marker(init_data, {
            "service boot": b"[service] linux booted",
            "service role line": b"murus-role:",
            "service backend launch": b"/usr/bin/murus-service",
            "service virtio gate": b"murus.virtio=",
        }, path, role)
        require_absent(entries, tuple(f"usr/bin/{test}" for test in TEST_ARTIFACTS),
                       path, "guest test binaries in service initramfs")
        service = require_regular(entries, "usr/bin/murus-service", 0o755, path)
        if service != (out_dir / "murus-service").read_bytes():
            raise SystemExit(f"{path}: /usr/bin/murus-service differs from the murus-service artifact")
        if b"run_guest_tests" in init_data or b"murus.vsock_test" in init_data:
            raise SystemExit(f"{path}: service /init still contains guest test logic")
        marker = require_regular(entries, role_marker_name, None, path)
        if marker != b"service\n":
            raise SystemExit(f"{path}: /etc/murus-role is {marker!r}, expected 'service\\n'")
    else:
        if b"@MURUS_ROLE@" in init_data:
            raise SystemExit(f"{path}: /init still contains the @MURUS_ROLE@ placeholder")
        require_marker(init_data, {
            "guest boot": b"linux booted",
            "guest role line": b"murus-role:",
            "guest role default": f"role={role}".encode(),
            "guest test hook": b"run_guest_tests",
            "IRQ test": b"murus.irq_test=1",
            "FP test": b"murus.fp_test=1",
            "FP helper": b"/usr/bin/murus-fp-test",
            "explicit vsock halt": b"/usr/bin/vsock-test --halt",
            "halt result": b"isolation-2 halt request sent",
        }, path, role)
        require_absent(entries, ("usr/bin/murus-service",), path, "service backend in guest initramfs")
        if b"murus-service" in init_data:
            raise SystemExit(f"{path}: guest /init still contains the service backend launch")
        for test in TEST_ARTIFACTS:
            data = require_regular(entries, f"usr/bin/{test}", 0o755, path)
            if data != (out_dir / test).read_bytes():
                raise SystemExit(f"{path}: /usr/bin/{test} differs from the {test} artifact")
        marker = require_regular(entries, role_marker_name, None, path)
        if marker != f"{role}\n".encode():
            raise SystemExit(f"{path}: /etc/murus-role is {marker!r}, expected '{role}\\n'")

    rootfs_data = (out_dir / rootfs_name).read_bytes()
    embedded = require_regular(entries, "rootfs.ext2", None, path)
    if embedded != rootfs_data:
        raise SystemExit(f"{path}: /rootfs.ext2 differs from {rootfs_name}")
    return {
        "format": "gzip-newc-cpio", "role": role,
        "uncompressed_size": cpio["raw_size"],
        "entry_count": len([n for n in entries if n != "TRAILER!!!"]),
        "rootfs": rootfs_name,
        "exclusive_payload": True,
    }


def check_arm64_image(out_dir: Path, name: str, initramfs_name: str) -> dict:
    path = out_dir / name
    image = path.read_bytes()
    if len(image) < 0x40:
        raise SystemExit(f"{path}: shorter than the 64-byte arm64 header")
    magic = struct.unpack_from("<I", image, 0x38)[0]
    text_offset = struct.unpack_from("<Q", image, 0x08)[0]
    if magic != ARM64_IMAGE_MAGIC:
        raise SystemExit(f"{path}: bad arm64 magic 0x{magic:08x} at 0x38")
    if (out_dir / initramfs_name).read_bytes() not in image:
        raise SystemExit(f"{path}: embedded initramfs {initramfs_name} is absent (CONFIG_INITRAMFS_SOURCE missed?)")
    return {
        "format": "arm64-linux-Image", "arm64_magic": "0x644d5241",
        "text_offset": text_offset, "initramfs": initramfs_name,
        "initramfs_embedded": True,
    }


def check_wrapper(out_dir: Path, name: str, kind: int, payload_name: Optional[str],
                  max_payload: Optional[int] = None, markers: tuple = ()) -> dict:
    path = out_dir / name
    img = path.read_bytes()
    if len(img) < 64:
        raise SystemExit(f"{path}: shorter than Murus header")
    (imagic, version, image_kind, flags, header_size, payload_size, align, max_size,
     crc, load_offset, entry_offset) = struct.unpack_from("<IHHIIIIIIQQ", img, 0)
    if imagic != MURUS_MAGIC:
        raise SystemExit(f"{path}: bad magic 0x{imagic:08x}")
    if version != 1 or image_kind != kind or flags != 0 or header_size != 64:
        raise SystemExit(f"{path}: unexpected version/kind/flags/header_size")
    if align != 4096 or max_size > 64 * 1024 * 1024 or payload_size > max_size:
        raise SystemExit(f"{path}: invalid alignment/max-size fields")
    if img[48:64] != b"\0" * 16:
        raise SystemExit(f"{path}: reserved header bytes are not zero")
    if len(img) != 64 + payload_size:
        raise SystemExit(f"{path}: file length does not match header payload_size")
    payload = img[64:]
    if payload_name is not None and payload != (out_dir / payload_name).read_bytes():
        raise SystemExit(f"{path}: payload is not byte-identical to {payload_name}")
    if zlib.crc32(payload) & 0xFFFFFFFF != crc:
        raise SystemExit(f"{path}: CRC-32 mismatch")
    if load_offset != 0 or entry_offset != 0:
        raise SystemExit(f"{path}: expected zero load/entry offsets")
    if max_payload is not None and payload_size >= max_payload:
        raise SystemExit(f"{path}: payload is {payload_size} bytes, must stay below 0x{max_payload:x}")
    for label, marker in markers:
        if marker not in payload:
            raise SystemExit(f"{path}: payload missing {label} marker {marker!r}")
    return {
        "format": "murus-image", "image_kind": image_kind, "payload_size": payload_size,
        "payload_crc32": f"0x{crc:08x}", "load_offset": load_offset,
        "entry_offset": entry_offset, "payload": payload_name,
        "payload_sha256": sha256_bytes(payload),
    }


def describe(out_dir: Path) -> dict:
    images = {}
    initramfs = {}
    rootfs = {}

    legacy_init = check_initramfs(out_dir, "compat", "initramfs.cpio.gz", "rootfs.ext2")
    images["Image"] = check_arm64_image(out_dir, "Image", "initramfs.cpio.gz")
    wrappers = {"guest-linux.img": check_wrapper(out_dir, "guest-linux.img", 3, "Image")}
    wrappers["primacy-stub.img"] = check_wrapper(
        out_dir, "primacy-stub.img", 2, None, max_payload=0x1000,
        markers=(("role", b"primacy"), ("heartbeat", b"stub alive uptime=")),
    )
    initramfs["initramfs.cpio.gz"] = legacy_init

    for role in ROLE_NAMES:
        image_name = f"Image.{role}"
        initramfs_name = f"initramfs.{role}.cpio.gz"
        rootfs_name = f"rootfs.{role}.ext2"
        images[image_name] = check_arm64_image(out_dir, image_name, initramfs_name)
        initramfs[initramfs_name] = check_initramfs(out_dir, role, initramfs_name, rootfs_name)
        rootfs[rootfs_name] = parse_ext2(out_dir / rootfs_name)
        expected_label = f"murus-{role}"
        if rootfs[rootfs_name]["label"] != expected_label:
            raise SystemExit(
                f"{out_dir / rootfs_name}: ext2 label {rootfs[rootfs_name]['label']!r}, "
                f"expected {expected_label!r}")
        rootfs_marker = ext2_read_file(out_dir / rootfs_name, ("etc", "murus-role"))
        if rootfs_marker != f"{role}\n".encode():
            raise SystemExit(
                f"{out_dir / rootfs_name}: /etc/murus-role is {rootfs_marker!r}, "
                f"expected '{role}\\n'")
        boot_marker = ext2_read_file(out_dir / rootfs_name, ("etc", "murus-rootfs"))
        if boot_marker != b"Murus ext2 rootfs\n":
            raise SystemExit(f"{out_dir / rootfs_name}: /etc/murus-rootfs marker missing")
        wrappers[f"{role}-linux.img"] = check_wrapper(
            out_dir, f"{role}-linux.img", 3, image_name)
        # Role rootfs images additionally carry their role marker and no
        # foreign role marker. The initramfs embedding check already ties the
        # rootfs bytes to this role.
        if (out_dir / rootfs_name).read_bytes() == (out_dir / "rootfs.ext2").read_bytes():
            raise SystemExit(f"{out_dir / rootfs_name}: role rootfs is byte-identical to compat rootfs.ext2")

    legacy_rootfs = parse_ext2(out_dir / "rootfs.ext2")
    if legacy_rootfs["label"] != "murus-rootfs":
        raise SystemExit(
            f"{out_dir / 'rootfs.ext2'}: ext2 label {legacy_rootfs['label']!r}, "
            "expected 'murus-rootfs'")
    if ext2_read_file(out_dir / "rootfs.ext2", ("etc", "murus-role")) is not None:
        raise SystemExit(f"{out_dir / 'rootfs.ext2'}: compatibility rootfs has a role marker")
    if ext2_read_file(out_dir / "rootfs.ext2", ("etc", "murus-rootfs")) != b"Murus ext2 rootfs\n":
        raise SystemExit(f"{out_dir / 'rootfs.ext2'}: /etc/murus-rootfs marker missing")
    rootfs["rootfs.ext2"] = legacy_rootfs

    busybox_data = (out_dir / "busybox").read_bytes()
    service_data = (out_dir / "murus-service").read_bytes()
    test_data = {name: (out_dir / name).read_bytes() for name in TEST_ARTIFACTS}
    posix_meta = {
        "busybox": check_elf(out_dir / "busybox"),
        "murus-service": check_elf(out_dir / "murus-service"),
    }
    for name in TEST_ARTIFACTS:
        posix_meta[name] = check_elf(out_dir / name)

    def file_meta(name: str, data: bytes, extra: dict) -> dict:
        return {"name": name, "path": os.path.relpath(out_dir / name, WORKSPACE_ROOT),
                "size": len(data), "sha256": sha256_bytes(data), **extra}

    result = {}
    for name, extra in images.items():
        key = name
        payload_name = "Image" if key == "Image" else key
        data = (out_dir / payload_name).read_bytes()
        result[key] = file_meta(payload_name, data, extra)
    result["guest-linux.img"] = file_meta(
        "guest-linux.img", (out_dir / "guest-linux.img").read_bytes(), wrappers["guest-linux.img"])
    result["primacy-stub.img"] = file_meta(
        "primacy-stub.img", (out_dir / "primacy-stub.img").read_bytes(), wrappers["primacy-stub.img"])
    for role in ROLE_NAMES:
        result[f"{role}-linux.img"] = file_meta(
            f"{role}-linux.img", (out_dir / f"{role}-linux.img").read_bytes(),
            wrappers[f"{role}-linux.img"])
    for name, extra in initramfs.items():
        result[name] = file_meta(name, (out_dir / name).read_bytes(), extra)
    for name, data in test_data.items():
        result[name] = file_meta(name, data, posix_meta[name])
    result["busybox"] = file_meta("busybox", busybox_data, posix_meta["busybox"])
    result["murus-service"] = file_meta("murus-service", service_data, posix_meta["murus-service"])
    for name, extra in rootfs.items():
        result[name] = file_meta(name, (out_dir / name).read_bytes(), extra)
    return result


def build_sums(meta: dict, out_dir: Path) -> None:
    checksum_lines = "".join(f"{meta[name]['sha256']}  {name}\n" for name in ARTIFACTS)
    (out_dir / SUMS).write_text(checksum_lines)


def verify_sums(meta: dict, out_dir: Path) -> None:
    sums_path = out_dir / SUMS
    if not sums_path.is_file():
        return
    expected = "".join(f"{meta[name]['sha256']}  {name}\n" for name in ARTIFACTS)
    if sums_path.read_text() != expected:
        raise SystemExit("SHA256SUMS does not match the verified artifacts")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out-dir", type=Path, default=DEFAULT_OUT)
    parser.add_argument("--write-sums", action="store_true",
                        help="write SHA256SUMS from the built artifacts")
    args = parser.parse_args()
    out_dir = args.out_dir.resolve()
    meta = describe(out_dir)
    if args.write_sums:
        build_sums(meta, out_dir)
        print(f"verify-artifacts: wrote {out_dir / SUMS}")
    else:
        verify_sums(meta, out_dir)
        print("verify-artifacts: artifact structure and SHA256SUMS match")
    for name in ARTIFACTS:
        print(f"verify-artifacts: {name:26s} {meta[name]['size']:>10} bytes  {meta[name]['sha256']}")
    print("verify-artifacts: per-role ARM64 Images/initramfs/rootfs, exclusive payloads, "
          "Murus wrappers, ext2 labels, CRC-32 and primacy size limit OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
