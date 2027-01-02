<!-- SPDX-FileCopyrightText: 2026 Murus contributors -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Murus guests

## Workspace checkout

The complete Phase 1 / Phase 1.5 workspace (six repositories) is described by the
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
repository); the guest kernel, per-role initramfs/ext2 rootfs and image
packaging live here. The service VM's BusyBox config, service-only init and
backend daemon source live in the sibling `service-vm` repository. Each of
the four roles has its own identity marker, Linux image, initramfs and rootfs;
the shared compatibility `guest-linux.img` is retained only for compatibility;
since M8 the Murus configurations consume the per-role images and no longer
reference it. The ADR-019 image split (M6–M9) is complete for the QEMU form;
real-board secure loading and image signing remain Phase 2.

## Repository layout

```
kernel/
  linux-6.18.68.sha256   pinned upstream tarball URL, tag and SHA-256
  murus-defconfig        arm64 guest profile (one kernel config, per-role initramfs)
  patches/               numbered target patch queue (Murus IPC platform driver)
  host/macos-compat.patch  host-tool-only build fixes for macOS (not target code)
rootfs/init              compatibility role-aware /init (still used by guest-linux.img)
rootfs/init.guest        guest-only /init for guest1/guest2 images (no service payload)
tests/vsock-echo.c       static AF_VSOCK smoke test (CID 2 port 1234 echo, 1235 test halt)
scripts/
  build-all.sh           end-to-end build: service BusyBox/tests, per-role rootfs/initramfs, kernels, wrappers, primacy stub
  fetch-kernel.sh        verify (and optionally download/extract) the tarball
  build-kernel.sh        build a role Image with its own embedded initramfs
  build-initramfs.sh     assemble a role initramfs (compat/service/guest1/guest2)
  build-tests.sh         build the static guest test binaries
  build-rootfs.sh        assemble a role ext2 rootfs for virtio-blk
  build-primacy-stub.sh  build the primacy bare-metal stub from murus guest-stub
  mkcpio.py              deterministic newc cpio + gzip writer (no cpio needed)
  mkrootfs.py            minimal deterministic ext2 writer (no mke2fs needed)
  wrap-image.py          add the 64-byte Murus image header
  verify-artifacts.py    verify per-role structure/identity and generate SHA256SUMS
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
# one-shot build from the Hypervisor workspace root (the script is working-directory independent)
guests/scripts/build-all.sh
```

`build-all.sh` runs, in order:

1. `service-vm/scripts/build-service.sh` → static `tarball/artifacts/murus-service`
   from `service-vm/daemon/murus-service.c` (skip with `SKIP_SERVICE=1`);
2. `service-vm/scripts/build-busybox.sh` → `tarball/artifacts/busybox`;
3. `build-tests.sh` → static `vsock-test`, `murus-ipc-test`, `murus-irq-test`
   and `murus-fp-test` from `tests/`;
4. `build-rootfs.sh --role <role>` for `compat`, `service`, `guest1` and `guest2`
   → `rootfs.ext2`, `rootfs.service.ext2` and `rootfs.guest{1,2}.ext2`;
5. `build-initramfs.sh --role <role>` for the same roles → `initramfs.cpio.gz`,
   `initramfs.service.cpio.gz` and `initramfs.guest{1,2}.cpio.gz`;
6. `fetch-kernel.sh --extract` if needed, then `build-kernel.sh` for the
   compatibility image and for each role → `Image` (transitional shared image)
   plus `Image.service`, `Image.guest1` and `Image.guest2`, each with its own
   role initramfs embedded through `CONFIG_INITRAMFS_SOURCE`;
7. `wrap-image.py` → `guest-linux.img` (transitional), `service-linux.img`,
   `guest1-linux.img` and `guest2-linux.img` (Murus kind 3, raw payload from
   the corresponding Image, load/entry offsets 0);
8. `build-primacy-stub.sh` → `primacy-stub.img` (Murus kind 2), built from the
   `murus` repository's `guest-stub`;
9. `verify-artifacts.py --write-sums` → `tarball/artifacts/SHA256SUMS` (generated
   build output, not tracked; covers all 22 build artifacts plus itself).

The daemon and test binaries can also be supplied prebuilt with
`SERVICE_BINARY` and `TEST_BINARY`; `SKIP_SERVICE=1` avoids recompiling the
daemon, and `SKIP_KERNEL=1` reuses existing role Images only when all four are
present. Individual steps can be re-run with the role arguments. Build outputs
and the kernel tree are not tracked; `tarball/artifacts` is outside both git
repositories.

Every role image carries `/etc/murus-role` with exactly `compat`, `service`,
`guest1` or `guest2`. Service images contain the service backend and overlay
but no guest test payloads; guest1/guest2 images contain the guest payloads
and tests but no service backend; both guest roles carry their own role value.
The compatibility image remains the single shared image for the 11 existing
scenarios until the separate configuration-switch session, and its build
intentionally preserves the old combined contents. The build writes the role
into each initramfs before kernel embedding, so an Image cannot silently pick
up another role's initramfs.

## Kernel model and provenance

The kernel is never forked or git-submodule-pinned. `kernel/linux-6.18.68.sha256`
records:

- upstream URL `https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.18.68.tar.xz`
  (mirror `https://mirrors.tuna.tsinghua.edu.cn/kernel/v6.x/...`),
- upstream tag `v6.18.68`, release 6.18.68, verification date 2026-12-19,
- SHA-256 `9d7f704852de64d324b3583de3c639762895dfb4a00ef788a7109ac6591e340b`.

`kernel/murus-defconfig` is the arm64 profile generated with
`make ARCH=arm64 savedefconfig`, then made explicit for the required
subsystems. The same kernel source/config is reused to build the role Images;
each Image embeds only its own role initramfs. It includes:

- boot/bus: ARM64, SMP, PSCI, GICv3 (`ARM_GIC_V3`), ARM arch timer, PL011
  console;
- virtio: `VIRTIO`, `VIRTIO_MMIO`, `VIRTIO_BLK`, `VIRTIO_NET`, `VIRTIO_PCI`
  (for QEMU/host PCIe later), `VSOCKETS` and `VIRTIO_VSOCKETS`, plus
  `VSOCKETS_DIAG`/`VSOCKETS_LOOPBACK`;
- rootfs: `BLK_DEV_INITRD`, `RD_GZIP`, embedded initramfs, `DEVTMPFS` +
  `DEVTMPFS_MOUNT`, `TMPFS`, `PROC_FS`, `SYSFS`, `EXT4_FS` with
  `EXT4_USE_FOR_EXT2` (so the ext2 rootfs image mounts);
- stacks: `NET`, `UNIX`, `INET`, `PRINTK`, and `CONFIG_PRINTK_TIME=y` so
  kernel log lines carry `[   x.yyyyyy]` timestamps (the hypervisor's VM tag
  remains the line prefix; shell `/init` echo lines are unchanged);
- guest memory access: `DEVMEM=y` with `STRICT_DEVMEM=n` so the service-VM
  daemon can mmap the virtio register page and peer guest RAM through
  `/dev/mem`;
- external hardware intentionally disabled: modules off, EFI/ACPI, USB, HID,
  sound, GPU, network PHYs, IOMMU (SMMU) and platform device drivers are not
  part of the current Linux guest profile. UART is PL011 only; disk/network are virtio only.

The build script re-runs `olddefconfig` after setting
`CONFIG_INITRAMFS_SOURCE` to the absolute path of the role initramfs, then
checks every required option in the resolved `.config`, including
`CONFIG_PRINTK_TIME=y`. The kernel Makefile consumes a gzipped cpio directly,
so each Image's embedded data is byte-identical to that role's initramfs; no
separate initrd is needed at boot. The role Images are `Image.service`,
`Image.guest1` and `Image.guest2`; the transitional `Image` embeds the
compatibility initramfs.

Target patch queue `kernel/patches/` carries the Murus Linux IPC platform driver
(`0001-murus-ipc.patch`, built-in as `CONFIG_MURUS_IPC=y`). The `<NNNN>-<name>.patch`
naming/order contract lives in `kernel/patches/README.md`. The host-only
`kernel/host/macos-compat.patch` is applied separately on Darwin and is not
part of the target queue.

## Initramfs and rootfs

The role initramfs files are deterministic newc/gzip images assembled with the
in-tree `mkcpio.py` (uid/gid 0, sorted entries, mtime 0), so no host `cpio` or
`gzip` is needed. Every role carries the static BusyBox (including the
`ping`, `timeout`, `devmem`, `mknod` and `switch_root` applet links), basic
`/dev` nodes, `/bin/sh` and `/etc/murus-role`.

- **service role** (`initramfs.service.cpio.gz`, `Image.service`): the
  service-VM `/init`, the service `/usr` overlay, `/usr/bin/murus-service`
  (0755), and that role's `rootfs.service.ext2` at `/rootfs.ext2`. It does
  **not** contain `vsock-test`, `murus-ipc-test`, `murus-irq-test` or
  `murus-fp-test`.
- **guest1 / guest2 roles** (`initramfs.guest{1,2}.cpio.gz`,
  `Image.guest{1,2}`): the guest-only `/init`, the guest test binaries
  (`vsock-test`, `murus-ipc-test`, `murus-irq-test`, `murus-fp-test` at 0755),
  and that role's
  `rootfs.guest{1,2}.ext2` at `/rootfs.ext2`. They do **not** contain the
  service `/usr` overlay or `murus-service`.
- **compatibility role** (`initramfs.cpio.gz`, transitional `Image` and
  `guest-linux.img`): retains the old combined contents (service backend plus
  guest tests) for the 11 existing scenarios until the configuration switch.
  It is not a role image and is deliberately excluded from the four-image
  identity contract.

The role `/init` is baked into each image from `service-vm/rootfs/init` for
service and `guests/rootfs/init.guest` (with the role substituted) for the
guest roles. Both mount proc/sysfs/devtmpfs/tmpfs, switch to a `root=/dev/vd*`
rootfs when present, print `murus-role: <role>`, and then run only the
behavior available in that image. Service role prints `[service] linux
booted`, serves virtio devices only when the command line advertises
`murus.virtio=`, runs the backend for a `murus.console=shell` console, and
otherwise stays alive. Guest roles print `linux booted`, run the generic
guest tests, and honor the existing `murus.console=shell`,
`murus.ipc_test=1`, `murus.irq_test=1`, `murus.fp_test=1` and
`murus.sa004_test=halt` switches.
The compatibility `/init` also accepts `murus.role=service`; role images do
not depend on that token because their role is fixed by their own content and
marker.

The ext2 rootfs images are built with the in-tree Python writer
(`mkrootfs.py`) using another role's exact userspace payload and matching
label (`murus-rootfs`, `murus-service`, `murus-guest1`,
`murus-guest2`; ext2 volume labels are limited to 16 bytes). The rootfs `/etc/murus-role` is identical to the
initramfs marker, and the embedded `/rootfs.ext2` is byte-identical to the
artifact for that role. Guest rootfs images omit the service overlay/backend;
the service rootfs image omits the guest test payloads. The compatibility
`rootfs.ext2` keeps the old combined layout for the transitional shared image.
`/etc/murus-rootfs` prevents recursion after `switch_root`. There is no
systemd.

The compatibility initramfs still contains the service backend, all guest
tests, `/init` and `/rootfs.ext2`; this is the documented transition path for
existing scenarios. Build output and the kernel tree are deterministic for
fixed input binaries.

## Verification

```sh
guests/scripts/verify-artifacts.py
```

It checks the arm64 Image magic at 0x38, the per-role embedded initramfs bytes,
the cpio contents (`/init` with the role-specific behavior, `/etc/murus-role`
exactly `service`/`guest1`/`guest2`, `/bin/busybox`, `/bin/sh` symlink,
matching `/usr/bin/murus-service`, `/usr/bin/vsock-test` (including the
`--halt` handshake markers), `/usr/bin/murus-ipc-test`,
`/usr/bin/murus-irq-test` and `/usr/bin/murus-fp-test` at mode 0755, and the
role's `/rootfs.ext2` matching
that role's artifact). It rejects cross-role payloads (for example tests in
the service image or the service backend in a guest image), checks each ext2
superblock magic 0xef53 and label, and verifies every role Image/wrapper and
the compatibility image/wrapper. The primacy raw stub is checked for size
below `0x1000`, its `primacy` marker and identity bytes, and its kind-2
wrapper/CRC/offsets. BusyBox, `murus-service` and all guest tests are checked
as statically linked AArch64 ET_EXECs with no `PT_INTERP`; every wrapper is
checked for magic/kind/CRC/offsets. If `tarball/artifacts/SHA256SUMS` exists,
it must match every artifact in the list (the generated file is the 23rd
entry). The role marker is also emitted at runtime as `murus-role: <role>`, so
a QEMU scenario can prove which image booted.

Quick smoke tests (not required for the build, and not a hypervisor test):

```sh
export PATH="$HOME/.local/qemu/bin:$PATH"
qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a72 -m 256M -nographic \
  -kernel tarball/artifacts/Image -append "console=ttyAMA0 murus.role=service"
```

The transitional shared image serial console shows `linux booted`; Murus adds
the configured VM name as the log tag. The role images are self-contained and
do not need `murus.role=`, for example:

```sh
for role in service guest1 guest2; do
  qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a72 -m 256M -nographic \
    -kernel "tarball/artifacts/Image.$role" \
    -append "console=ttyAMA0"
done
```

Each console shows `murus-role: <role>`; service additionally shows
`[service] linux booted`. To exercise the ext2 image as a virtio-blk root
(the compatibility layout is shown; role rootfs files are substituted in the
same way):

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
| `Image`, `Image.service`, `Image.guest1`, `Image.guest2` | raw arm64 Linux 6.18.68 Images; the role Images embed only that role's initramfs, `Image` is the transitional compatibility image |
| `guest-linux.img`, `service-linux.img`, `guest1-linux.img`, `guest2-linux.img` | the 64-byte Murus-wrapped kind-3 images (compatibility plus three Linux roles) |
| `primacy-stub.img` | Murus-wrapped kind-2 bare-metal `primacy` stub, built from `murus/crates/guest-stub` with the post-build size check |
| `initramfs.cpio.gz`, `initramfs.service.cpio.gz`, `initramfs.guest1.cpio.gz`, `initramfs.guest2.cpio.gz` | compatibility and per-role initramfs images (each is also embedded in its matching Image) |
| `rootfs.ext2`, `rootfs.service.ext2`, `rootfs.guest1.ext2`, `rootfs.guest2.ext2` | compatibility and per-role ext2 rootfs images for virtio-blk; role rootfs images carry the same role marker and no foreign-role payloads |
| `busybox` | static aarch64 BusyBox 1.36.1 |
| `murus-service` | static aarch64 service-VM virtio backend daemon (blk/net/vsock) |
| `vsock-test` | static aarch64 AF_VSOCK smoke test (CID 2 port 1234 echo; `--halt` test control port 1235) |
| `murus-ipc-test` | static aarch64 Linux IPC sender/receiver smoke test (`/dev/murus-ipcN`) |
| `murus-irq-test` | static aarch64 Linux virtual IRQ smoke test |
| `murus-fp-test` | static aarch64 two-vCPU Linux FP/SIMD register-state test under TDM switches (`murus.fp_test=1`) |
| `SHA256SUMS` | `sha256sum`-compatible sums for the 23 artifacts |

The four role wrappers have distinct payloads and SHA-256 values; all carry
their role marker in both the initramfs and the rootfs. The compatibility
`guest-linux.img`/`Image` remains present until the configuration-switch
session so the existing 11 scenarios keep a valid shared source; it is not
one of the four role images.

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
