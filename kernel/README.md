<!-- SPDX-FileCopyrightText: 2026 Murus contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Guest kernel inputs

- `linux-6.18.68.sha256` — upstream tarball provenance and SHA-256 (kernel is
  never forked; see the guests README).
- `murus-defconfig` — common arm64 kernel profile reused by the per-role
  Linux Images. It includes GICv3, arch timer, PSCI, PL011 console,
  virtio-mmio/blk/net, VSOCKETS with VIRTIO_VSOCKETS, devtmpfs,
  initramfs/gzip, tmpfs, INET/UNIX/NET, printk and ext4-with-ext2 support.
  `CONFIG_PRINTK_TIME=y` is required, so kernel log lines carry the
  `[   x.yyyyyy]` timestamp after the hypervisor's VM tag. External-hardware
  drivers are disabled.
- `patches/` — numbered target patch queue, currently empty.
- `host/macos-compat.patch` — host-tool-only workarounds for building on
  macOS; not target code and not applied on Linux.

The build script overrides `CONFIG_INITRAMFS_SOURCE` after loading this
defconfig with the absolute path of the role initramfs, producing
`Image.service`, `Image.guest1` and `Image.guest2` (and the transitional
compatibility `Image`). Each Image embeds only its own role initramfs, so no
initrd is passed to the hypervisor. The script checks the resolved config for
`CONFIG_PRINTK_TIME=y` and the other required options. The profile itself is
GPL-2.0-only; the checksum/provenance file is Apache-2.0.
