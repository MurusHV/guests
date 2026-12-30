<!-- SPDX-FileCopyrightText: 2026 Murus contributors -->
<!-- SPDX-License-Identifier: GPL-2.0-only -->

# Kernel patch queue

This directory is the **target** patch queue for the pinned Linux 6.18.68
tarball. There are currently no target patches, so the queue is empty apart from this
README.

When a target patch is needed:

1. Name it `NNNN-<short-description>.patch` with a zero-padded numeric prefix
   (`0001-...`).
2. Keep it applicable with `patch -p1` from the kernel source root.
3. Add the patch with an SPDX header (`GPL-2.0-only`) and document its purpose
   in the commit message.

`guests/scripts/build-kernel.sh` applies every `*.patch` in lexicographic
order, records a SHA-256 signature of the queue in the build tree and refuses
to double-apply a different queue. Host-only macOS build compatibility fixes
are **not** part of this queue; they live in `../host/macos-compat.patch`.
