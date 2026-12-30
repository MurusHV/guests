<!-- SPDX-FileCopyrightText: 2026 Murus contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Guest kernel inputs

- `linux-6.18.68.sha256` — upstream tarball provenance and SHA-256 (kernel is
  never forked; see the guests README).
- `murus-defconfig` — common arm64 `Image` profile for the ADAS and service
  VMs. It includes GICv3, arch timer, PSCI, PL011 console, virtio-mmio/blk/net,
  VSOCKETS with VIRTIO_VSOCKETS, devtmpfs, initramfs/gzip, tmpfs, INET/UNIX/NET,
  printk and ext4-with-ext2 support. External-hardware drivers are disabled.
- `patches/` — numbered target patch queue, currently empty.
- `host/macos-compat.patch` — host-tool-only workarounds for building on
  macOS; not target code and not applied on Linux.

The build script embeds `tarball/artifacts/initramfs.cpio.gz` by overriding
`CONFIG_INITRAMFS_SOURCE` after loading this defconfig, so no initrd is passed
to the hypervisor. The profile itself is GPL-2.0-only; the checksum/provenance
file is Apache-2.0.
