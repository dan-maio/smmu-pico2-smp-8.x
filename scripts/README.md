---
title: "Repository helper scripts"
subtitle: "Dependency checkout and microSD swap-card preparation scripts"
date: "21 December 2026"
---


# Repository helper scripts

## What this folder contains

- `clone-deps.sh` fetches the µOS++ IIIe SMP packages required by the CMake
  build into `build/xpacks/@micro-os-plus/...`, mirroring the project's
  package layout, plus SCL (the Shared-Code Loader, `scl::reloc`) into
  `build/xpacks/@dan-maio/SCL-shared-new` at pinned commits; they hold the
  patches of `patches/` for the kernel and the two ports (µOS++ 8.1,
  `smp-development-8.1`); the CMake configure runs it, so they are applied
  at each build. SCL's and common-elf-reader's patches are history (on
  SCL's `master` since 30 December 2026, not applied: `patches.md`).
- `format-sdcard.sh` prepares a microSD card with an MBR layout: a FAT32
  first partition for apps, libraries and data, and a raw second partition
  used by the TLB swap backend as cold swap. The scripts run on the developer host: `clone-deps.sh` materialises the µOS++ dependency tree and `format-sdcard.sh` creates the FAT32 plus raw-swap MBR layout expected by the SD backend.

The current implementation files in this folder are `clone-deps.sh`, `format-sdcard.sh`. These are host-side build, documentation and provisioning helpers rather than code linked into the RP2350 firmware. They run during configure/build, documentation generation or card preparation, so a change here can affect every image or rendered page even though it never appears in a symbol table.

## Why it exists

The source tree is intentionally small and does not vendor the µOS++ kernel
or toolchain dependencies; `clone-deps.sh` makes a fresh checkout bootstrappable.
The microSD raw swap partition is a hard runtime contract (the SD backend
discovers it from the MBR), so formatting it by hand is error-prone. Both operations are prerequisites that are easy to perform inconsistently by hand; the dependency tree must match CMake package expectations and the swap partition must be discoverable from the MBR for paging to work safely.

Keeping generation and validation in scripts avoids duplicating constants and flag lists across profiles and keeps printable documentation reproducible. Failures should surface early at configure/build time or regenerated figures, not as a silently mismatched header or stale PDF.

## How to use it

Run `scripts/clone-deps.sh` once after cloning (or let the documented build
steps fetch dependencies). Use `scripts/format-sdcard.sh` only on the target
card after checking the device name: it destroys the selected card's existing
partition table. Both scripts print usage/help and paths; the card must be
inserted and unmounted before formatting. Run the scripts from the documented root commands, check device paths before destructive formatting, and keep them executable; changes to card layout or dependency versions must be reflected in the root README and board test instructions.

Edit the source of truth (JSON, script or Markdown), regenerate through the normal build/PDF/script command, and verify the generated output and affected tests rather than patching generated files. Commit source changes together with regenerated artifacts that are tracked.
