#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Murus contributors
# SPDX-License-Identifier: Apache-2.0
"""Pack a directory tree into a minimal deterministic ext2 filesystem.

This is a host-independent replacement for mke2fs, which is not part of the
guest build toolchain. The image is intended for the service/ADAS rootfs that
the hypervisor exposes as a virtio-blk disk (e.g. /dev/vda). Only what a
static BusyBox rootfs needs is implemented: 4 KiB blocks, one block group,
128-byte inodes, filetype dirents, regular files, directories, fast/slow
symlinks, single and double indirect blocks. No journals, ACLs, xattrs or
extents.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import stat
import struct
import sys

BLOCK_SIZE = 4096
INODE_COUNT = 128
INODE_SIZE = 128
PTRS_PER_BLOCK = BLOCK_SIZE // 4
FIRST_DATA_BLOCK = 0
DATA_START = 8  # sb/gdt, block bitmap, inode bitmap, 4 inode-table blocks
INCOMPAT_FILETYPE = 0x2
S_IFMT = 0o170000
S_IFREG = 0o100000
S_IFDIR = 0o040000
S_IFLNK = 0o120000
FT_DIR = 2
FT_REG = 1
FT_LNK = 7


def align4(value: int) -> int:
    return (value + 3) & ~3


class Node:
    def __init__(self, rel: str, path: str, kind: str, mode: int, data: bytes = b"", target: str = ""):
        self.rel = rel
        self.path = path
        self.kind = kind
        self.mode = mode
        self.data = data
        self.target = target
        self.inode = 0
        self.children = []
        self.data_blocks = []
        self.indirect_blocks = []
        self.i_block = [0] * 15
        self.links = 1


def collect(root: str) -> dict:
    nodes = {"": Node("", root, "dir", 0o040750, target="")}
    nodes[""].mode = stat.S_IFDIR | 0o755

    def walk(rel: str) -> None:
        directory = os.path.join(root, rel) if rel else root
        for name in sorted(os.listdir(directory)):
            child = name if not rel else rel + "/" + name
            path = os.path.join(directory, name)
            st = os.lstat(path)
            if stat.S_ISDIR(st.st_mode):
                node = Node(child, path, "dir", stat.S_IFDIR | (stat.S_IMODE(st.st_mode) or 0o755))
            elif stat.S_ISLNK(st.st_mode):
                node = Node(child, path, "symlink", stat.S_IFLNK | 0o777, target=os.readlink(path))
            elif stat.S_ISREG(st.st_mode):
                with open(path, "rb") as stream:
                    data = stream.read()
                node = Node(child, path, "file", stat.S_IFREG | stat.S_IMODE(st.st_mode), data=data)
            else:
                raise SystemExit(f"mkrootfs: unsupported file type in rootfs: {path}")
            nodes[child] = node
            if node.kind == "dir":
                walk(child)

    walk("")
    # Build child lists now that all nodes exist.
    for rel, node in nodes.items():
        if rel:
            parent = os.path.dirname(rel)
            nodes[parent].children.append(rel)
    for node in nodes.values():
        node.children.sort(key=lambda r: os.path.basename(r))
        if node.kind == "dir":
            subdirs = sum(1 for child in node.children if nodes[child].kind == "dir")
            node.links = 2 + subdirs
    return nodes


def dirent(name: str, inode: int, file_type: int, length: int | None = None) -> bytes:
    raw = name.encode("utf-8")
    if len(raw) > 255:
        raise SystemExit(f"mkrootfs: directory entry too long: {name!r}")
    need = align4(8 + len(raw))
    rec_len = need if length is None else length
    if rec_len < need:
        raise SystemExit("mkrootfs: invalid directory entry length")
    out = struct.pack("<IHBB", inode, rec_len, len(raw), file_type) + raw
    return out + b"\0" * (rec_len - len(out))


def dir_block(node: Node, nodes: dict) -> bytes:
    entries = [(".", node.inode, FT_DIR), ("..", nodes[os.path.dirname(node.rel) if node.rel else ""].inode, FT_DIR)]
    for child_rel in node.children:
        child = nodes[child_rel]
        file_type = {"dir": FT_DIR, "file": FT_REG, "symlink": FT_LNK}[child.kind]
        entries.append((os.path.basename(child_rel), child.inode, file_type))
    out = b""
    for index, (name, inode, file_type) in enumerate(entries):
        if index == len(entries) - 1:
            out += dirent(name, inode, file_type, BLOCK_SIZE - len(out))
        else:
            out += dirent(name, inode, file_type)
    if len(out) != BLOCK_SIZE:
        raise SystemExit(f"mkrootfs: directory {node.rel!r} does not fit one block")
    return out


def inode_bytes(node: Node, blocks_sectors: int) -> bytes:
    data = bytearray(INODE_SIZE)
    size = len(node.data) if node.kind == "file" else (BLOCK_SIZE if node.kind == "dir" else len(node.target))
    struct.pack_into("<H", data, 0, node.mode)
    struct.pack_into("<H", data, 2, 0)   # uid
    struct.pack_into("<I", data, 4, size)
    struct.pack_into("<I", data, 8, 0)   # atime
    struct.pack_into("<I", data, 12, 0)  # ctime
    struct.pack_into("<I", data, 16, 0)  # mtime
    struct.pack_into("<I", data, 20, 0)  # dtime
    struct.pack_into("<H", data, 24, 0)  # gid
    struct.pack_into("<H", data, 26, node.links)
    struct.pack_into("<I", data, 28, blocks_sectors)
    struct.pack_into("<I", data, 32, 0)  # flags
    for index, pointer in enumerate(node.i_block):
        struct.pack_into("<I", data, 40 + index * 4, pointer)
    struct.pack_into("<I", data, 108, 0)  # size_high
    if node.kind == "symlink" and len(node.target.encode()) <= 60:
        raw = node.target.encode()
        data[40:40 + len(raw)] = raw
    struct.pack_into("<H", data, 26, node.links)
    return bytes(data)


def build(root: str, label: str, out: str) -> None:
    nodes = collect(root)
    node_list = [nodes[""]] + [node for rel, node in sorted(nodes.items()) if rel]
    if len(node_list) + 9 > INODE_COUNT:
        raise SystemExit(f"mkrootfs: at most {INODE_COUNT - 10} nodes are supported")

    # Inodes: 1-10 are reserved (s_first_ino = 11), root is 2, and remaining
    # nodes follow in path order starting at 11.  Ext4 rejects directory
    # entries pointing at reserved inodes 3-10.
    node_list[0].inode = 2
    next_inode = 11
    for node in node_list[1:]:
        node.inode = next_inode
        next_inode += 1

    # Generate directory blocks before allocating data blocks.
    content = {}
    for node in node_list:
        if node.kind == "dir":
            content[node.rel] = dir_block(node, nodes)

    blocks = {}  # absolute block number -> bytes
    next_block = DATA_START

    def alloc(payload: bytes) -> int:
        nonlocal next_block
        if len(payload) > BLOCK_SIZE:
            raise SystemExit("mkrootfs: block payload too large")
        block = next_block
        next_block += 1
        blocks[block] = payload + b"\0" * (BLOCK_SIZE - len(payload))
        return block

    for node in node_list:
        if node.kind in ("dir", "file"):
            payload = content[node.rel] if node.kind == "dir" else node.data
            chunks = [payload[offset:offset + BLOCK_SIZE] for offset in range(0, len(payload), BLOCK_SIZE)]
            if node.kind == "dir" and len(chunks) != 1:
                raise SystemExit(f"mkrootfs: directory {node.rel!r} is unexpectedly large")
            node.data_blocks = [alloc(chunk) for chunk in chunks]
        elif len(node.target.encode()) > 60:
            node.data_blocks = [alloc(node.target.encode())]
        # A fast symlink stores its target in i_block and allocates no data.

    # Attach block pointers, including indirect blocks when needed.
    for node in node_list:
        chunks = node.data_blocks
        count = len(chunks)
        for index in range(min(12, count)):
            node.i_block[index] = chunks[index]
        if count > 12:
            single = chunks[12:12 + PTRS_PER_BLOCK]
            pointers = single + [0] * (PTRS_PER_BLOCK - len(single))
            node.i_block[12] = alloc(struct.pack(f"<{PTRS_PER_BLOCK}I", *pointers))
            node.indirect_blocks.append(node.i_block[12])
        if count > 12 + PTRS_PER_BLOCK:
            double = chunks[12 + PTRS_PER_BLOCK:]
            groups = []
            while double:
                group, double = double[:PTRS_PER_BLOCK], double[PTRS_PER_BLOCK:]
                pointers = group + [0] * (PTRS_PER_BLOCK - len(group))
                block = alloc(struct.pack(f"<{PTRS_PER_BLOCK}I", *pointers))
                groups.append(block)
                node.indirect_blocks.append(block)
            if len(groups) > PTRS_PER_BLOCK:
                raise SystemExit("mkrootfs: file requires triple indirect blocks")
            pointers = groups + [0] * (PTRS_PER_BLOCK - len(groups))
            node.i_block[13] = alloc(struct.pack(f"<{PTRS_PER_BLOCK}I", *pointers))
            node.indirect_blocks.append(node.i_block[13])

    used_blocks = next_block
    total_blocks = ((used_blocks + 16 + 7) // 8) * 8  # keep some free blocks
    if total_blocks > 32768:
        raise SystemExit("mkrootfs: single block group exceeded")
    free_blocks = total_blocks - used_blocks
    used_inodes = next_inode - 1
    dirs = sum(1 for node in node_list if node.kind == "dir")

    image = bytearray(total_blocks * BLOCK_SIZE)
    for block, payload in blocks.items():
        image[block * BLOCK_SIZE:(block + 1) * BLOCK_SIZE] = payload

    # Block bitmap (block 2): blocks 0..used_blocks-1 are allocated. Bits
    # beyond the filesystem's total block count must be set as padding;
    # ext4 rejects a bitmap whose tail padding is clear.
    block_bitmap = bytearray(BLOCK_SIZE)
    for block in range(used_blocks):
        block_bitmap[block // 8] |= 1 << (block % 8)
    for block in range(total_blocks, BLOCK_SIZE * 8):
        block_bitmap[block // 8] |= 1 << (block % 8)
    image[2 * BLOCK_SIZE:3 * BLOCK_SIZE] = block_bitmap

    # Inode bitmap (block 3): inodes 1..used_inodes are allocated (inodes 3-10
    # are reserved but still marked in use) and bits beyond s_inodes_count are
    # padding, also set to one.
    inode_bitmap = bytearray(BLOCK_SIZE)
    for inode in range(1, used_inodes + 1):
        inode_bitmap[(inode - 1) // 8] |= 1 << ((inode - 1) % 8)
    for inode in range(INODE_COUNT + 1, BLOCK_SIZE * 8 + 1):
        inode_bitmap[(inode - 1) // 8] |= 1 << ((inode - 1) % 8)
    image[3 * BLOCK_SIZE:4 * BLOCK_SIZE] = inode_bitmap

    # Inode table (blocks 4..7).
    for node in node_list:
        sectors = (len(node.data_blocks) + len(node.indirect_blocks)) * (BLOCK_SIZE // 512)
        offset = 4 * BLOCK_SIZE + (node.inode - 1) * INODE_SIZE
        image[offset:offset + INODE_SIZE] = inode_bytes(node, sectors)

    # Group descriptor (block 1).
    gdt = struct.pack("<IIIHHH", 2, 3, 4, free_blocks, INODE_COUNT - used_inodes, dirs)
    gdt += b"\0" * (32 - len(gdt))
    image[BLOCK_SIZE:BLOCK_SIZE + 32] = gdt

    # Superblock (offset 1024 inside block 0).
    sb = bytearray(1024)
    struct.pack_into("<I", sb, 0, INODE_COUNT)
    struct.pack_into("<I", sb, 4, total_blocks)
    struct.pack_into("<I", sb, 8, 0)
    struct.pack_into("<I", sb, 12, free_blocks)
    struct.pack_into("<I", sb, 16, INODE_COUNT - used_inodes)
    struct.pack_into("<I", sb, 20, FIRST_DATA_BLOCK)
    struct.pack_into("<I", sb, 24, 2)  # 1024 << 2 = 4096
    struct.pack_into("<I", sb, 28, 2)
    struct.pack_into("<I", sb, 32, 32768)
    struct.pack_into("<I", sb, 36, 32768)
    struct.pack_into("<I", sb, 40, INODE_COUNT)
    struct.pack_into("<I", sb, 44, 0)
    struct.pack_into("<I", sb, 48, 0)
    struct.pack_into("<H", sb, 52, 0)
    struct.pack_into("<H", sb, 54, 0xFFFF)
    struct.pack_into("<H", sb, 56, 0xEF53)
    struct.pack_into("<H", sb, 58, 1)
    struct.pack_into("<H", sb, 60, 1)
    struct.pack_into("<H", sb, 62, 0)
    struct.pack_into("<I", sb, 64, 0)
    struct.pack_into("<I", sb, 68, 0)
    struct.pack_into("<I", sb, 72, 0)
    struct.pack_into("<I", sb, 76, 1)
    struct.pack_into("<H", sb, 80, 0)
    struct.pack_into("<H", sb, 82, 0)
    struct.pack_into("<I", sb, 84, 11)
    struct.pack_into("<H", sb, 88, INODE_SIZE)
    struct.pack_into("<H", sb, 90, 0)
    struct.pack_into("<I", sb, 92, 0)
    struct.pack_into("<I", sb, 96, INCOMPAT_FILETYPE)
    struct.pack_into("<I", sb, 100, 0)
    uuid = hashlib.sha256(("murus-rootfs:" + label).encode()).digest()[:16]
    sb[104:120] = uuid
    raw_label = label.encode("ascii", "replace")[:16]
    sb[120:120 + len(raw_label)] = raw_label
    struct.pack_into("<H", sb, 254, 0)  # 32-byte group descriptors
    image[1024:2048] = sb

    with open(out, "wb") as stream:
        stream.write(image)
    print(f"mkrootfs: {out}")
    print(f"mkrootfs: block_size={BLOCK_SIZE} blocks={total_blocks} free_blocks={free_blocks} "
          f"inodes_used={used_inodes} label={label}")
    print(f"mkrootfs: size={len(image)} sha256={hashlib.sha256(image).hexdigest()}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root_dir")
    parser.add_argument("output")
    parser.add_argument("--label", default="murus-rootfs")
    args = parser.parse_args()
    build(args.root_dir, args.label, args.output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
