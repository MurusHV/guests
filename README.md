<!-- SPDX-FileCopyrightText: 2026 Murus contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Murus guests

## Workspace checkout

The complete Phase 1 workspace (six repositories) is described by the
[`manifest`](https://github.com/MurusHV/manifest) repository. From a clean
directory:

```sh
repo init -u https://gitee.com/murus/manifest.git -b develop
repo sync -j4
```

This repository is checked out as the sibling `guests/` of `murus/`; the
workspace build order and toolchain requirements are documented in
[`manifest/README.md`](https://github.com/MurusHV/manifest/blob/develop/README.md)
and `docs/murus-archive/design/toolchain-setup.md`.


Build chain and image inputs for the Linux guests of the Murus hypervisor.
The Linux kernel is consumed as an upstream 6.18.68 tarball (no fork
repository); the guest kernel, common initramfs, service/ext2 rootfs and image
packaging live here. The service VM's BusyBox config, service-only init and
backend daemon source live in the sibling `service-vm` repository.

## Repository layout

```
kernel/
  linux-6.18.68.sha256   pinned upstream tarball URL, tag and SHA-256
  murus-defconfig        arm64 guest profile (common Image for generic guest + service)
  patches/               numbered target patch queue (Murus IPC platform driver)
  host/macos-compat.patch  host-tool-only build fixes for macOS (not target code)
rootfs/init              common role-aware /init (generic guest and service VMs)
tests/vsock-echo.c       static AF_VSOCK smoke test (CID 2 port 1234 echo, 1235 test halt)
scripts/
  build-all.sh           end-to-end build: daemon, BusyBox, tests, rootfs, initramfs, kernel, wrapper
  fetch-kernel.sh        verify (and optionally download/extract) the tarball
  build-kernel.sh        build arch/arm64 Image with embedded initramfs
  build-initramfs.sh     assemble the common initramfs from BusyBox + /init
  build-tests.sh         build the static guest test binaries
  build-rootfs.sh        assemble the ext2 rootfs for virtio-blk (with daemon/tests)
  mkcpio.py              deterministic newc cpio + gzip writer (no cpio needed)
  mkrootfs.py            minimal deterministic ext2 writer (no mke2fs needed)
  wrap-image.py          add the 64-byte Murus image header
  verify-artifacts.py    verify artifact structure and generate SHA256SUMS
```

## Prerequisites and toolchain

- Linux/macOS host with GNU make 4.4.1 (some macOS `make` builds are too old),
  `tar`, `patch`, Python 3.9+ and `file`.
- Cross toolchains: an aarch64 musl toolchain for the service-VM userspace (the `guests/scripts/install-musl-toolchain.sh` helper installs the Alpine v3.20 musl 1.2.5 sysroot and an `aarch64-linux-musl-gcc` wrapper)
  (`busybox`, `murus-service`, `vsock-test`) and an aarch64 Linux kernel
  cross-compiler. The workspace currently uses GCC 15.2 from
  `~/.local/aarch64-unknown-linux-gnu` for the kernel and an aarch64 musl
  sysroot/toolchain for userspace. Set the workspace `PATH`:

  ```sh
  export PATH="$HOME/.local/aarch64-unknown-linux-gnu/bin:$HOME/.local/bin:$PATH"
  ```

  `build-all.sh` keeps the two toolchains separate: userland (daemon, BusyBox,
  test helpers) uses `USER_CROSS_COMPILE` and the kernel uses
  `KERNEL_CROSS_COMPILE` (default `aarch64-linux-gnu-`). It automatically
  prefers `aarch64-linux-musl-` for userland when `aarch64-linux-musl-gcc` is
  on `PATH` or in `/opt/musl/bin`; override explicitly when needed, for
  example `USER_CROSS_COMPILE=/opt/musl/bin/aarch64-linux-musl-`.
  Direct `build-busybox.sh` / `build-service.sh` invocations still accept
  `CROSS_COMPILE`.
  `~/.local/bin` contains GNU make 4.4.1 and a `sha1sum` shim on this host.
- The pinned kernel (and BusyBox) tarballs are expected in the workspace
  `tarball/` cache. `fetch-kernel.sh` downloads them only if absent and always
  checks the tracked SHA-256 before use. No network is needed for a normal
  rebuild.
- On macOS, `build-kernel.sh` exports the upstream host-tool workarounds
  (`HOSTCFLAGS`/`HOSTLDFLAGS`) and applies `kernel/host/macos-compat.patch`
  once; the patch touches only host tools, never target code. Linux hosts skip
  both.
- Source trees live under `tarball/build/` (`linux-6.18.68`,
  `busybox-1.36.1`) and are not tracked. Reuse an existing tree with
  `KERNEL_SRC=...`; the build verifies the kernel version before use. The
  earlier `~/.local/src/build` copies can be reused by pointing `KERNEL_SRC`
  at them (write access is required for the build).

## Build

```sh
# one-shot build, from the Hypervisor workspace root
guests/scripts/build-all.sh
```

`build-all.sh` runs, in order:

1. `service-vm/scripts/build-service.sh` → static `tarball/artifacts/murus-service`
   from `service-vm/daemon/murus-service.c` (skip with `SKIP_SERVICE=1`);
2. `service-vm/scripts/build-busybox.sh` → `tarball/artifacts/busybox`;
3. `build-tests.sh` → static `tarball/artifacts/vsock-test` from `tests/vsock-echo.c`;
4. `build-rootfs.sh` → `tarball/artifacts/rootfs.ext2` (the service backend and the
   vsock test are overlaid at `/usr/bin/murus-service` and
   `/usr/bin/vsock-test`);
5. `build-initramfs.sh` → `tarball/artifacts/initramfs.cpio.gz` (embeds the service
   binary, the vsock test and a byte-identical copy of `rootfs.ext2` at
   `/rootfs.ext2`);
6. `fetch-kernel.sh --extract` if needed, then `build-kernel.sh` →
   `tarball/artifacts/Image` (the initramfs is embedded through
   `CONFIG_INITRAMFS_SOURCE`);
7. `wrap-image.py` → `tarball/artifacts/guest-linux.img` (Murus kind 3, raw payload
   `Image`, load/entry offsets 0);
8. `verify-artifacts.py --write-sums` → `tarball/artifacts/SHA256SUMS` (generated
   build output, not tracked).

The daemon and test binaries can also be supplied prebuilt with
`SERVICE_BINARY` and `TEST_BINARY`; `SKIP_SERVICE=1` avoids recompiling the
daemon. Individual steps can be re-run. Build outputs and the kernel tree are
not tracked; `tarball/artifacts` is outside both git repositories.

## Kernel model and provenance

The kernel is never forked or git-submodule-pinned. `kernel/linux-6.18.68.sha256`
records:

- upstream URL `https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.18.68.tar.xz`
  (mirror `https://mirrors.tuna.tsinghua.edu.cn/kernel/v6.x/...`),
- upstream tag `v6.18.68`, release 6.18.68, verification date 2026-12-19,
- SHA-256 `9d7f704852de64d324b3583de3c639762895dfb4a00ef788a7109ac6591e340b`.

`kernel/murus-defconfig` is the arm64 profile generated with
`make ARCH=arm64 savedefconfig`, then made explicit for the required
subsystems. It produces one `Image` shared by both roles. It includes:

- boot/bus: ARM64, SMP, PSCI, GICv3 (`ARM_GIC_V3`), ARM arch timer, PL011
  console;
- virtio: `VIRTIO`, `VIRTIO_MMIO`, `VIRTIO_BLK`, `VIRTIO_NET`, `VIRTIO_PCI`
  (for QEMU/host PCIe later), `VSOCKETS` and `VIRTIO_VSOCKETS`, plus
  `VSOCKETS_DIAG`/`VSOCKETS_LOOPBACK`;
- rootfs: `BLK_DEV_INITRD`, `RD_GZIP`, embedded initramfs, `DEVTMPFS` +
  `DEVTMPFS_MOUNT`, `TMPFS`, `PROC_FS`, `SYSFS`, `EXT4_FS` with
  `EXT4_USE_FOR_EXT2` (so the ext2 rootfs image mounts);
- stacks: `NET`, `UNIX`, `INET`, `PRINTK`;
- guest memory access: `DEVMEM=y` with `STRICT_DEVMEM=n` so the service-VM
  daemon can mmap the virtio register page and peer guest RAM through
  `/dev/mem`;
- external hardware intentionally disabled: modules off, EFI/ACPI, USB, HID,
  sound, GPU, network PHYs, IOMMU (SMMU) and platform device drivers are not
  part of the current Linux guest profile. UART is PL011 only; disk/network are virtio only.

The build script re-runs `olddefconfig` after setting
`CONFIG_INITRAMFS_SOURCE` to the absolute path of `initramfs.cpio.gz`, then
checks every required option in the resolved `.config`. The kernel Makefile
consumes a gzipped cpio directly, so the embedded data is byte-identical to
`tarball/artifacts/initramfs.cpio.gz`; no separate initrd is needed at boot.

Target patch queue `kernel/patches/` carries the Murus Linux IPC platform driver
(`0001-murus-ipc.patch`, built-in as `CONFIG_MURUS_IPC=y`). The `<NNNN>-<name>.patch`
naming/order contract lives in `kernel/patches/README.md`. The host-only
`kernel/host/macos-compat.patch` is applied separately on Darwin and is not
part of the target queue.

## Initramfs and rootfs

`initramfs.cpio.gz` contains the static BusyBox (including the `ping`,
`timeout`, `devmem`, `mknod` and `switch_root` applet links), the common
`/init`, basic `/dev` nodes, the service-VM `/usr` overlay, the static
`/usr/bin/murus-service` daemon (0755), `/usr/bin/vsock-test` (0755) and
`/rootfs.ext2` (0644, byte-identical to the artifact) for the daemon's 64 MiB
RAM disk. It is assembled with the in-tree
`mkcpio.py`, so no host `cpio` or `gzip` is needed and output is deterministic
(uid/gid 0, sorted entries, mtime 0).

The common `/init` mounts proc, sysfs, devtmpfs and tmpfs, reads
`/proc/cmdline`, and selects the role from `murus.role=service` (default generic guest). It prints `linux booted`; the EL2 adds the configured VM name as the log prefix. For the
service role it execs `/usr/bin/murus-service` if executable; otherwise PID 1
sleeps forever. The generic guest role runs two boot-time smoke tests after
`switch_root`: it configures `eth0` with `10.0.2.15/24`, pings the internal
peer `10.0.2.2`, and runs `/usr/bin/vsock-test`, logging
`net test: PASS|FAIL` and `vsock test: PASS|FAIL` (the test
itself prints `vsock ok` on success). `murus-service` keeps a bounded 25-second
readiness retry window inside `vsock-test`, so a service backend that is still
starting does not turn a single early attempt into a permanent failure. In the
fault-isolation test (`murus.sa004_test=halt`) the service daemon listens on the
test-only vsock control port 1235. `vsock-test --halt` sends the halt request
there; guest1 sends it only after its isolation-1 stress completes, and the
daemon replies into the normal isolated EL2/service-fault path by powering the
service VM off. There is no fixed wall-clock poweroff timer. The service role runs from the
initramfs (no `root=`);
the daemon loads `/rootfs.ext2` from that initramfs. The generic guest role uses
`root=/dev/vda`. There is no systemd. If the command line contains
`root=/dev/vda` (or `murus.root=/dev/vda`) and `/dev/vda` is present, `/init`
mounts that ext2 image and `switch_root`s to its `/init`; the ext2 image's
`/etc/murus-rootfs` marker prevents recursion. Without `root=`, the embedded
initramfs stays the root.

`rootfs.ext2` (label `murus-rootfs`) is a 4 KiB-block ext2 image built with
the in-tree Python writer (`mkrootfs.py`) because `mke2fs` is not part of the
toolchain. It carries the same user space (`/bin/busybox`, `/init`, applets,
`/usr/bin/murus-service`, the service `/usr` tree, `/lost+found`) so it can be
attached as a virtio-blk disk for the generic guest role. The image and all generated
cpio/ext2 outputs are deterministic for fixed BusyBox and backend binaries and
tracked inputs.

## Verification

```sh
guests/scripts/verify-artifacts.py
```

It checks the arm64 Image magic at 0x38, the embedded initramfs bytes, the
cpio contents (`/init` with both role markers and the generic guest test hook,
`/bin/busybox`, `/bin/sh` symlink, `/usr/bin/murus-service`,
`/usr/bin/vsock-test` (including the `--halt` handshake markers) and `/usr/bin/murus-ipc-test` at mode 0755 matching their artifacts, `/rootfs.ext2`
matching rootfs.ext2), that BusyBox, `murus-service` and `vsock-test` are
statically linked AArch64 ET_EXECs with no `PT_INTERP`, the ext2 superblock
magic 0xef53 and label, and the Murus wrapper magic/kind/CRC/offsets. If
`tarball/artifacts/SHA256SUMS` exists, it must match the verified artifacts.

Quick smoke tests (not required for the build, and not a hypervisor test):

```sh
export PATH="$HOME/.local/qemu/bin:$PATH"
qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a72 -m 256M -nographic \
  -kernel tarball/artifacts/Image -append "console=ttyAMA0 murus.role=service"
```

The serial console should show `linux booted`; Murus adds the configured VM name
as the log tag. To exercise the ext2 image as a
virtio-blk root:

```sh
qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a72 -m 256M -nographic \
  -kernel tarball/artifacts/Image \
  -drive file=tarball/artifacts/rootfs.ext2,if=virtio,format=raw \
  -append "console=ttyAMA0 root=/dev/vda rw murus.role=service"
```

## Linux IPC driver

`kernel/driver/murus-ipc.c` is a built-in platform driver for Murus universal
IPC endpoints. The host-generated DTB describes each endpoint with
`compatible = "murus,ipc"`, an 8 KiB `reg` window, `murus,channel-id`,
`murus,role` (`sender`/`receiver`) and, for receivers, the virtual GIC SPI.
The driver exposes `/dev/murus-ipcN`; senders write the shared ring and issue
the `HVC #4` doorbell through an ioctl, receivers wait for the injected IRQ and
acknowledge via ioctl. The ABI header is `include/linux/murus_ipc.h`; the
static test program is `tests/murus-ipc-test.c`. With
`murus.ipc_test=1` in the kernel command line, `/init` runs that test on Linux guests; `murus`'s `make test SCENARIO=qemu-4vm-ipc`
drives the hypervisor-side end-to-end check.

## Artifacts

The canonical names are listed below and in the generated `tarball/artifacts/SHA256SUMS`. The build produces:

| Name | Description |
| --- | --- |
| `Image` | raw arm64 Linux 6.18.68 Image with embedded initramfs |
| `guest-linux.img` | `Image` wrapped in the 64-byte Murus image header (kind 3) |
| `initramfs.cpio.gz` | common initramfs (also embedded in `Image`; includes `/usr/bin/murus-service` and `/rootfs.ext2`) |
| `busybox` | static aarch64 BusyBox 1.36.1 |
| `murus-service` | static aarch64 service-VM virtio backend daemon (blk/net/vsock) |
| `vsock-test` | static aarch64 AF_VSOCK smoke test (CID 2 port 1234 echo; `--halt` test control port 1235) |
| `murus-ipc-test` | static aarch64 Linux IPC sender/receiver smoke test (`/dev/murus-ipcN`) |
| `rootfs.ext2` | ext2 rootfs image for virtio-blk (includes daemon and test) |
| `SHA256SUMS` | `sha256sum`-compatible sums for the eight artifacts |

`verify-artifacts.py` checks the SHA-256 of the kernel and BusyBox upstream
tarballs, the checked-in defconfig and BusyBox config, and the service daemon
source; it prints each artifact's name, size, SHA-256 and format-specific
metadata. `murus` config/docs reference these names under `tarball/artifacts/` rather
than hard-coding hashes. The hashes are build output: `SHA256SUMS` is
generated, never committed.

Kernel wrapper format (from `murus/crates/hv-core/src/image.rs`): little-endian
magic `MURU`/0x5552554d, version 1, kind 3 for Linux, flags 0, header size 64,
payload size, 4096 alignment, 64 MiB maximum, IEEE CRC-32 of the payload,
load offset 0, entry offset 0, 16 zero reserved bytes. `wrap-image.py` uses
the same layout; the raw Image remains directly usable by `murus-config`
(which wraps a raw payload and honors the arm64 header's `text_offset`, near
0).

## License map

- Murus-owned scripts, init and docs: Apache-2.0 (see `LICENSE`,
  `LICENSES/Apache-2.0.txt`).
- `kernel/murus-defconfig`, `kernel/host/macos-compat.patch`, and target
  patches if added: GPL-2.0-only (`LICENSES/GPL-2.0-only.txt`), following the
  kernel's licensing.
- Kernel 6.18.68 source: GPL-2.0-only; not vendored.

All files carry SPDX headers; `REUSE.toml` covers the top-level `LICENSE`.
