# Agy-ShLib — Minimal Single-Copy Shared Libraries & Extended Virtual Memory on Pico 2

Implementation of the architecture specified in [`../agy-shared-lib.md`](../agy-shared-lib.md) ([PDF](../agy-shared-lib.pdf)), [`../agy-sym-db.md`](../agy-sym-db.md) ([PDF](../agy-sym-db.pdf)), and [`../agy-spawn.md`](../agy-spawn.md) ([PDF](../agy-spawn.pdf)) on branch `agy-tlb-smmu-symdb-8.x`.

## Core Properties

- **Pure Relocation Only (`ET_REL`):** Apps (`.elf`) and shared libraries (`.lib`) are compiled with `-fno-pic -r` (no `-fPIC`, no `-shared`, no GOT/PLT) for both ARM Cortex-M33 and RISC-V Hazard3.
- **Single-Copy Shared Libraries:** Every `.lib` is linked **one time in one Flash XIP place (`FK_SHLIB`)** and shared by many apps sequentially or concurrently, with isolated per-app Copy-on-Write globals at fixed VA `0x61B01000+`.
- **All-to-All External Symbols & Reciprocal C++ Virtual Classes (`agy::reloc`):**
  - Unified FNV-1a hashed symbol index with proper C++ ODR precedence (`STB_GLOBAL > STB_WEAK`).
  - **Adaptive SRAM Import Veneers:** unresolved external symbols imported by a single-copy library from an app bind through 16-byte executable SRAM veneers: **Mode A** (~12 ns direct jump) for a single active app, automatically upgrading to **Mode B** (per-ASID `0x61B00000 + k*4`) for concurrent apps with zero Flash rewrites, and guarded `__agy_unresolved_trap` for partial-subset apps.
- **Extended Virtual Data (`libtlb_smmu`):** 32 MB VRAM on base Pico 2 (expanding automatically to **256 MB VRAM** when 8 MB QMI PSRAM is present).
- **Persistent Per-ISA SD Symbol Database (`agy::symdb::sym_db`):** Mini-LSM sorted hash index + append-only CRC32 delta log (`SYMA_A/B.IDX` + `SYMA.LOG` for ARM, `SYMR_A/B.IDX` + `SYMR.LOG` for RISC-V) indexing **all defined non-local symbols** of up to 256 `.lib`/`.elf` modules per ISA. Used as a last-resort fallback in `agy::reloc` (cutting cold-load SD opens up to **9.25×**), with automatic mount sync, lazy CRC self-healing, and interactive `symdb` shell commands (`status`, 30-line paged `dump`, `find`, `sync [--crc]`, `compact`, `rebuild`).
- **Five-Layer Caching:** QMI 16 KB XIP Cache, Soft-TLB, Unified Symbol Index + Flash Export Tables + Persistent SD Symbol DB, 8-sector FAT32 LRU Cache (`sd_fat_cache`), and persistent dual-copy Flash Store (`flash_store`).
- **Unix-Like Multi-App `spawn` & Direct Shared RAM IPC (`agy::shm`):** Background multi-app launcher (`spawn [-w]`, `wait`, `kill`, enhanced `ps`, `agy_should_stop()`) paired with a zero-trap Direct Shared RAM region (**2 KB** SRAM on non-PSRAM Pico 2; **0.5 MB / 512 KB** QMI PSRAM at `0x11180000` on PSRAM boards) exposing both flat (`agy_shm_base`/`size`) and POSIX-like named sub-segments (`agy_shm_open`/`close`/`unlink`), alongside `libtlb_smmu`'s virtual 1 MB SHM (`tlb_shm_*`), inspectable via `shm [rm <name>|clear]`, with example IPC apps `app_prod` + `app_cons`.
- **Unified Dynamic SRAM + PSRAM Extension (`mem_mgr`):** Single 4 KB-page-granular SRAM arena with elastic TLB frame lending (`tlb_frames_lend`/`return`) and seamless runtime Tier 1 PSRAM/SDRAM extension.

## Quick Build & Test

### 1. Run Host + Real ARM/RISC-V `ET_REL` Integration Suite

```sh
make -C agy-shlib/tests test
```

### 2. Build RP2350 Hardware Firmware & SD-Card Modules (`.lib` / `.elf`)

```sh
cd agy-shlib

# Pico 2 ARM Cortex-M33 (4 MB Flash, SRAM-only, 3.5 MB persistent XIP store)
cmake --preset agy-arm && cmake --build --preset agy-arm

# Pico 2 RISC-V Hazard3 (4 MB Flash, SRAM-only, 3.5 MB persistent XIP store)
cmake --preset agy-riscv && cmake --build --preset agy-riscv

# WeAct RP2350B ARM (16 MB Flash, 15.5 MB XIP store)
cmake --preset agy-weact-arm && cmake --build --preset agy-weact-arm

# RP2350B with 8 MB QMI PSRAM enabled (Tier 1 PSRAM + 256 MB VRAM + Tier-1 Swap)
cmake --preset agy-psram-arm && cmake --build --preset agy-psram-arm

# Interactive UART0 shell directly at boot (skip auto-run demos and board tests)
cmake --preset agy-shell-arm   && cmake --build --preset agy-shell-arm
cmake --preset agy-shell-riscv && cmake --build --preset agy-shell-riscv
```

Or launch the interactive shell directly in QEMU without running the full test suite:

```sh
make -C agy-shlib/tests qemu-shell        # SRAM-only Cortex-M33 interactive shell
make -C agy-shlib/tests qemu-shell-psram  # 8 MB PSRAM Cortex-M33 interactive shell
```

Copy `build/agy-arm/sdcard/*` (`libdsp-arm.lib`, `app_alpha-arm.elf`, `app_beta-arm.elf`, `app_gamma-arm.elf`, `app_prod-arm.elf`, `app_cons-arm.elf`, plus the C++20 multi-library template/exception/µOS++ SMP modules `libbroker-arm.lib`, `libcompute-arm.lib`, `app_mt_cpp-arm.elf`, `app_mt_cpp2-arm.elf`) onto the microSD FAT32 Partition 1 and flash `build/agy-arm/agy-shlib-arm.elf`.

`sdcard/` also has `libcxx-arm.lib`, the standard C++ library (`std::vector`, `std::string`, `std::map`, ...), one copy for all apps. Copy it too if an app uses it: [`../cpp-agy.md`](../cpp-agy.md), section 5.5.

### 3. Run the Test on a Board

```sh
cmake --preset agy-arm -DAGY_BOARD_TEST=ON && cmake --build --preset agy-arm
```

The modules are inside this firmware: it writes them to the card, syncs `sym_db`, runs them (including live `spawn`/`kill`/`shm` IPC via `app_prod` + `app_cons`) and prints the result on UART0. Pico 2 & RP2350-PiZero, 2 January 2027, 0 failed: ARM **65 passed**, RISC-V **64 passed** on both boards. All tests in tables: [`../cpp-agy.md`](../cpp-agy.md), section 12. Details, and the rules for libraries: [`../readme-agy-shared.md`](../readme-agy-shared.md), sections 4.3 and 8.1.
