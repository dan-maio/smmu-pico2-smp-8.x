---
title: "RP2350 Software MMU, Soft-TLB & Dual-Root Heterogeneous Unix-Lite OS"
subtitle: "Plain-English Technical Abstract: Virtual Memory, POSIX Shell, Multiplexed Terminals, OpenOCD Workflow, and Userland App Development"
date: "22 December 2026"
---

> **Board profiles note:** This tree builds two no-PSRAM profiles from the same source and the selected JSON: **`pico2`** (default; standard Raspberry Pi Pico 2, RP2350A, 520 KB SRAM, 4 MB QSPI Flash, UART0 GPIO0/1, LED GPIO25, `os_config.json`) and **`weact-rp2350`** (WeAct RP2350B, 520 KB SRAM, 16 MB QSPI Flash, UART0 GPIO0/1, LED GPIO25, `os_config-weact-rp2350.json`). Both use microSD on **SPI0 GPIO16-19 (12 MHz)**; PSRAM-dependent features (PSRAM app area, PSRAM fast swap tier, PSRAM heap, PSRAM library windows) are **disabled** by `PICO2_NO_PSRAM=1`. Both profiles enable the **streamed flash app cache** (SCL patch 0007; code/exports in flash XIP, globals in the 24 KB SRAM cache-globals region) and the **FK_LIBFILE `.lib` cache**; `weact-rp2350` also enables **flash data files** (`flash put`, `sys_flash_map`/`mmap`) in its 12 MB app store at `0x10400000`, while `pico2` keeps data files disabled and uses its 1 MB app store at `0x10300000` for app/unit/libfile entries. Both have a **32 MB VRAM window** with **48 SRAM 2 KB page tables (96 KB)**, SHM at `0x61F00000` (1 MB) and the 4 MB fixed shared-library data window at `0x61B00000`–`0x61EFFFFF`. Both share one SRAM arena between TLB frames and the process pool with a 64 KB TLB floor (`frames_min_kb=64`). Unless stated otherwise, numbers below are the `pico2` profile: `max_procs = 3`, defaults 8 KB main stack / 4 KB heap / 2 KB thread stack, SRAM configured pools 160 KB ARM / 128 KB RISC-V, TLB/pool arena 224 KB ARM / 192 KB RISC-V (56 / 48 × 4 KB frames when the pool is empty), 64 seeded files (`APPS=all`; `--all` adds `bigcpp` and its libraries, `guard` and `files`: 76). The `weact-rp2350` profile has `max_procs = 5`, defaults 12/6/3 KB, `uos_threads_per_proc = 2`, SRAM configured pools 160 KB ARM / 128 KB RISC-V, TLB/pool arena 224 KB ARM / 192 KB RISC-V (56 / 48 × 4 KB frames when the pool is empty), 16 MB Flash, and a 12 MB app store at `0x10400000`; 64 seeded files (`APPS=all`; `--all` adds `bigcpp` and its libraries, `guard` and `files`: 76). Default 64-seed image ends (measured before 25 December 2026): `pico2` ARM `0x100fd9d0`, RISC-V `0x101106b8`; `weact-rp2350` ARM `0x100fe4d0`, RISC-V `0x10111228`; the `--all` (76-file) build ends at `0x1013b4c8` (pico2 ARM) / `0x1014daf0` (pico2 RISC-V); `rv_sup_xip` is in a 64 KB slot at `0x102F0000`. See [`README-PICO2.md`](../README-PICO2.md) for the full profile summary. Build with `cmake --preset weact-arm` / `weact-riscv` or `./shell.sh --board weact-rp2350 --root arm|riscv`.


*This copy belongs to `mmu-pico2`: paths are relative to that folder (paths starting with `mmu/` are in the old `mmu` tree, deleted on 23 Dec 2026; its history is in `~/Downloads/GIT/cortex-m33-mmu.git`), and the OS is built with CMake on µOS++ IIIe SMP, fetched by `scripts/clone-deps.sh` (Section 5.3).*

*Codebase involved:*

- `tlb_smmu/include/tlb_smmu/tlb_smmu.h`
- `tlb_smmu/src/tlb_core.c`
- `tests/rp2350-unix-lite/main.cpp`
- `tests/rp2350-unix-mixt/`

*Explanation: This names a small Unix-like OS for the RP2350 microcontroller. Because the RP2350 has no hardware MMU, the OS implements virtual memory in software using a software TLB (“Soft-TLB”). “Dual-root” means the same OS can boot with either Arm Cortex-M33 or RISC-V Hazard3 as the main architecture, and “heterogeneous” means it can run apps from the other architecture too.*

*Codebase involved:*

- `mmu/docs/TLB-SMMU.md`
- `docs/TLB-SMMU-MIXT.md`
- `mmu/docs/SOFTWARE-MMU.md`
- `shell.sh`
- `mux.py`
- `term.py`
- `xfer.py`

*Explanation: This describes the document’s scope — it explains the virtual-memory engine, the shell, running several terminal windows over one serial port, flashing/debugging with OpenOCD, and writing user applications.*



# 1. Executive Summary

This project turns a **Raspberry Pi RP2350A microcontroller** (standard
Raspberry Pi Pico 2: 520 KB SRAM, 4 MB QSPI Flash, no PSRAM, microSD slot,
**no hardware MMU**) running at **250 MHz** into a Linux-style virtual-memory
operating system (**RP2350-UnixMixt**)

*Codebase involved:*

- `tlb_smmu/src/tlb_mpu.c`
- `tlb_smmu/src/tlb_pmp_rv.c`
- `tlb_smmu/src/tlb_core.c`
- `tests/rp2350-unix-lite/main.cpp`
- `tests/rp2350-unix-mixt/root-rv/unix_rv.ld`

*Explanation: The board is a 250 MHz microcontroller with 520 KB on-chip SRAM, 4 MB external QSPI Flash, no PSRAM, a microSD slot, and no MMU. The project builds an OS called RP2350-UnixMixt on it that fakes Linux-style virtual memory using trap hardware and software emulation.*

that boots from a **single C++ codebase**
as either **2× Arm Cortex-M33 SMP** or **2× Hazard3 RISC-V SMP**,

*Codebase involved:*

- `tests/rp2350-unix-lite/main.cpp` (`ROOT_RV`)
- `tlb_smmu/src/ports/rp2350_uos_smp.cpp`
- `tlb_smmu/src/ports/rp2350_uos_smp_rv.cpp`
- `CMakeLists.txt`, `CMakePresets.json`
- `cmake/board-rp2350-arm.cmake`, `cmake/board-rp2350-riscv.cmake`

*Explanation: One shared OS source (`main.cpp`) is compiled for either two Arm cores in symmetric multiprocessing mode or two Hazard3 RISC-V cores in SMP mode.*

while
transparently running apps compiled for the **other** architecture by
hot-switching Core 1 on the fly without rebooting.

*Codebase involved:*

- `tests/rp2350-unix-mixt/shared/guest_bridge.h`
- `arm_sup/arm_entry.S`
- `arm_sup/arm_sup.c`
- `tests/rp2350-unix-lite/rv_sup/rv_entry.S`
- `rv_sup.c`
- `main.cpp` (`ARCHSEL_NATIVE`/`ARCHSEL_GUEST`, `kOtpArchsel = 0x40120158`)

*Explanation: When an app has the opposite ISA from the booted root, the OS temporarily turns Core 1 into that ISA, runs a small guest supervisor there, and switches back afterwards — no reboot needed and the user just launches the app normally.*

Every process — whether Arm or RISC-V — sees a **27 MB private virtual
address space** (`0x60000000`–`0x61AFFFFF`), **1 MB of global POSIX shared
memory** (`0x61F00000`–`0x61FFFFFF`), a **FAT32 filesystem**, and its own
**interactive terminal window** over a single 115200-baud UART wire.

*Codebase involved:*

- `tlb_smmu/include/tlb_smmu/tlb_smmu.h` (window geometry)
- `tlb_smmu/src/tlb_shm.c` (global SHM region)
- `tests/rp2350-unix-lite/fat32.cpp`
- `tests/rp2350-unix-lite/main.cpp` (`mux` framing)
- `tests/rp2350-unix-mixt/mux.py`

*Explanation: All apps, regardless of ISA, get the same virtual layout: 27 MB of private memory, a shared 1 MB IPC area at the top, files on FAT32, and a private terminal channel multiplexed over one serial UART.*

Every app is an **`.ELF` file**, the compiler's relocatable object, written
as a normal C or C++ program (`main (argc, argv)`, `printf`) with the small
C library libunix. The OS places and links it at `exec` (SCL's
`scl::reloc`). C++ apps of both ISAs get global objects, `new` / `delete`,
exceptions and RTTI on both roots. Apps share libraries (`.lib` files)
that `exec` finds from their symbols and links at run time. On the no-PSRAM
Pico 2 / WeAct profiles the streamed flash cache links the app and its needed
libraries into a flash extent (cached app globals live in the 24 KB SRAM
cache-globals region);
`.unix_share` libraries map fixed VAs in the 4 MB shared-library window.
Among the libraries is all of newlib (`libc-arm.lib`, `libc-riscv.lib`)
(Section 6).

*Codebase involved:*

- `tests/rp2350-unix-lite/main.cpp` (`exec`, `proc_spawn`, `app_link_stream`, the C++ runtime)
- `tests/rp2350-unix-lite/libunix/`, `tests/rp2350-unix-mixt/libs/`

*Explanation: An app is never linked to fixed addresses on the PC: the board does the final link when it starts the app, which is also when it finds and connects the shared libraries the app uses.*

Code and libraries run only from flash; big data lives in VMEM. There is
no RAM loader, no code paging and no overlays (Section 2.8,
`docs/big_code_and_data.md`).

| Capability | Design | Hardware-Verified Result (250 MHz) |
|----------------------|--------------------------------------|----------------------------------------|
| Virtual address window | 32 MB (`0x60000000`–`0x61FFFFFF`), 4 KB pages | 27 MB private / ASID + 1 MB global SHM |
| Page tables & Soft-TLB | 2-level demand `L1 → L2` with L2 table pool in 96 KB SRAM (48 × 2 KB) + per-core 32-entry 2-way ASID TLB | `~2.12 µs` TLB hit; 32 MB virtual window; 96 KB SRAM page-table pool |
| 2-tier memory backing (no PSRAM) | Shared SRAM arena (TLB floor 64 KB / 16 frames; 56/48 Pico 2 ARM/RV, 56/48 WeAct ARM/RV × 4 KB frames when idle) + **1 GB microSD cold swap** (SPI0 @ 12 MHz) | SD SPI0 ~3.44 MB/s read; no PSRAM fast tier; if Partition 2 is absent only the arena's resident frames are available |
| Dual-root SMP + cross-ISA | Unpinned µOS++ IIIe SMP; live `ARCHSEL` Core 1 switch | Lean Pico 2 boot skips the full PSRAM self-test and enters the shell; both roots boot, cross-ISA `hello` and shared-library tests are seeded |
| Big code and big data | Code and libraries linked from the SD card into the flash app store at `exec` (XIP); big data in VMEM | `bigcpp` (a C++ app, three C++ libraries, 2 MB of data in VMEM) passes 24/24 natively and as a guest on both Pico 2 roots (`docs/big_code_and_data.md`) |
| Real 1000×1000 float solvers | `mat-arm.elf` (6.4 MB of VMEM, hw FPU) & `mat-riscv.elf` (4.0 MB of VMEM, soft-float) | seeded by default; they need the raw SD swap partition on Pico 2 (no PSRAM fast tier) and run slowly, especially the soft-float solver |

*Codebase involved:*

- `TLB_PAGE_SHIFT` = 12 (4 KB pages) — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`
- `TLB_MAX_WIN`, `tlb_space_t` (32 MB window geometry / address-space struct) — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`
- `shm_region_base_l()` (global SHM region base) — `tlb_smmu/src/tlb_shm.c`

*Explanation: The virtual window is 32 MB divided into 4 KB pages; almost all is private per process (tagged by ASID), and the last 1 MB is globally shared.*

*Codebase involved:*

- `tlb_l2_table_t`, `tlb_space_t`, `TLB_SETS` = 16, `TLB_WAYS` = 2 — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`
- `tlb_lookup_l()`, `tlb_insert_l()` — `tlb_smmu/src/tlb_core.c`

*Explanation: Page tables are two levels; the second level is allocated only when needed from a 96 KB SRAM pool (48 × 2 KB tables; 32 for the window plus per-space L1/VMA tables, no PSRAM on Pico 2/WeAct). Each CPU core caches 32 translations in a 2-way set-associative software TLB, making hits about 2.12 µs.*

*Codebase involved:*

- `tlb_smmu/src/tlb_core.c` (frames/swap)
- `src/backends/backend_memory.c` (upstream PSRAM DMA CH0; disabled on Pico 2)
- `backend_tiered.c`
- `backend_sdcard.cpp` (SPI0)
- `backend_sdio_pio.cpp` (upstream PIO SDIO; rejected on Pico 2)
- config in `tlb_smmu/include/tlb_smmu/uos_smp.h`

*Explanation: On the no-PSRAM profiles memory is backed in two tiers: hot 4 KB frames in the shared SRAM arena (floor 16 frames = 64 KB; 56/48 Pico 2 ARM/RV, 56/48 WeAct ARM/RV when the process pool is empty), and the 1 GB microSD cold-swap partition accessed over SPI0 at 12 MHz. There is no PSRAM tier; PIO SDIO is not supported on the standard Pico 2 wiring.*

*Codebase involved:*

- `tests/rp2350-unix-lite/main.cpp` (self-test and hetero switch)
- `ARCHSEL` handling in `main.cpp`
- `uos_smp.h`
- ports `rp2350_uos_smp.cpp` and `rp2350_uos_smp_rv.cpp`

*Explanation: Threads are not pinned to one core; µOS++ SMP schedules them on either core. Core 1 can be switched between ISAs at runtime through the `ARCHSEL` register. The lean Pico 2 boot runs a short self-test, then enters the shell; the full tests run from the host via `shell.sh --test`.*

*Codebase involved:*

- `tests/rp2350-unix-mixt/solver/mat_arm.c`
- `mat_rv.c`
- `mat_common.h`
- `tests/rp2350-unix-lite/unix_abi.h` (`vread`/`vwrite`)

*Explanation: Two real numerical workloads test the two ISAs: the Arm build uses hardware floating point, the RISC-V build uses software floating point. Both solve 1000×1000 problems and verify accuracy. On the no-PSRAM profiles their working sets exceed the resident SRAM frames and therefore use the raw SD swap partition (when present).*

# 2. Virtual Memory: Software MMU (`libtlb_smmu`) & Soft-TLB Techniques

## 2.1 Hardware Trap Tripwire (No Hardware MMU Required)

The RP2350 has no hardware MMU, so `libtlb_smmu` turns hardware memory
protection into an invisible trap window covering `0x60000000`–`0x61FFFFFF`:

*Codebase involved:*

- `tlb_smmu/src/tlb_mpu.c`
- `tlb_smmu/src/tlb_pmp_rv.c`
- `tlb_smmu/src/tlb_fault_m33.S`
- `tlb_smmu/src/tlb_core.c`

*Explanation: Since the chip cannot translate addresses in hardware, the library uses the memory-protection unit as a tripwire: every access in the 32 MB virtual window is deliberately blocked so the CPU faults into the library, which emulates the access.*

- **On Arm Cortex-M33:** two overlapping ARMv8-M MPU regions cover the 32 MB
  window; every load, store, FPU load/store (`vldr`/`vstr`), or exclusive atomic
  (`ldrex`/`strex`) raises a synchronous **`MemManage`** fault before hitting
  the bus.

*Codebase involved:*

- `tlb_smmu/src/tlb_mpu.c` (MPU RBAR/RLAR setup)
- `tlb_smmu/src/tlb_fault_m33.S`
- `tlb_smmu/src/tlb_emulate.c` (Handles ARM load/store/FPU/atomic instructions)

*Explanation: On Cortex-M33, the library programs two overlapping PMSAv8 MPU regions over the whole window and enables MemManage faults. Any memory instruction in that window faults immediately, so the handler gets a chance to resolve the virtual page before real bus access happens.*

- **On Hazard3 RISC-V:** a NAPOT PMP entry (not locked; Hazard3's
  `PMPCFGM0` applies it to M-mode too) marks the same
  32 MB window No-Access, raising synchronous Load/Store access faults
  (`mcause = 5` / `7`).

*Codebase involved:*

- `tlb_smmu/src/tlb_pmp_rv.c`
- `tlb_smmu/src/tlb_emulate_rv.c`
- `tlb_smmu/src/ports/rp2350_uos_smp_rv.cpp`

*Explanation: On Hazard3, RISC-V physical-memory-protection entries in machine mode are locked so the window is No-Access. Accesses therefore cause synchronous load or store access faults (`mcause` 5 or 7), which the trap handler decodes and emulates.*

Inside the fault handler, `libtlb_smmu` decodes the faulting Thumb-2 or
RV32I/RV32C instruction, translates the virtual address to a resident 4 KB SRAM
frame (paging in from microSD if needed), emulates the exact memory
access, advances `PC`, and returns seamlessly to user C/C++ code.

*Codebase involved:*

- `tlb_smmu/src/tlb_emulate.c` (Thumb-2 decode/execute)
- `tlb_emulate_rv.c` (RV32I/C decode/execute)
- `tlb_core.c` (`tlb_touch_l`: page walk, frame, swap-in)
- `tlb_fault_m33.S` (exception frame save/restore)

*Explanation: The fault handler inspects the instruction that faulted, extracts its memory operation and address, finds or loads the backing SRAM page, performs the load/store on the real SRAM, skips past the faulting instruction by updating PC, and returns — so the program never knows it was trapped.*

## 2.2 2-Level Demand Page Tables (`L1 → L2`)

A flat page table for 32 MB (`65,536 × 8 B`) would consume 512 KB of SRAM —
almost the entire chip. Like Linux and Arm Cortex-A, `libtlb_smmu` splits the
table into two levels:

*Codebase involved:*

- `TLB_L1_BITS`, `TLB_L2_BITS`, `TLB_MAX_WIN` (page-table geometry) — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`
- `tlb_pte_t`, `tlb_l2_table_t` (PTE and L2 table types) — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`

*Explanation: One flat array covering every 4 KB page would need 65,536 8-byte entries, or 512 KB — too much SRAM. The design instead uses a hierarchical page table so only touched regions allocate lower-level tables.*

- **L1 Directory (`1.5 KB` per address space, in one 2 KB table of the L2 pool):** 256 pointers plus a 16-bit valid count each, each pointer representing
  a 1 MB chunk.

*Codebase involved:*

- `tlb_space_t.l1t` (a `tlb_l1_t`: `l2[TLB_L1_ENTRIES]`, `valid[]`) in `tlb_smmu.h`
- L1 lookup inside `tlb_core.c`

*Explanation: Each process has a small top-level directory of 256 pointers. Each entry covers a 1 MB slice of the address space (256 pages × 4 KB).*

- **L2 Page Tables (`2 KB` each, 256 PTEs):** allocated **lazily on first
  touch** from the shared SRAM L2 pool (`g_l2_sram`, 48 tables = 96 KB).
  Result: 32 MB window with a fixed 96 KB SRAM L2 pool; PSRAM is disabled on
  Pico 2 (the upstream board used a 512 KB, 256-table pool in PSRAM).

*Codebase involved:*

- `tlb_l2_table_t`, `tlb_space_t.l1t` (`tlb_l1_t`) — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`
- `TLB_MAX_L2_TABLES`, `l2_bitmap` (L2 pool state) — `tlb_smmu/src/tlb_internal.h` and `tlb_smmu/src/tlb_core.c`
- pool placement — `tests/rp2350-unix-lite/main.cpp`, `tlb_smmu/include/tlb_smmu/uos_smp.h`
- `tlb_mmap()` — `tlb_smmu/src/tlb_vma.c`

*Explanation: Each 1 MB region gets a 2 KB table of 256 page entries only when a page in that region is first used. On Pico 2/WeAct those tables are carved out of a 96 KB SRAM pool (48 tables: 32 for the 32 MB window plus per-space L1/VMA tables).*

## 2.3 Per-Core 32-Entry ASID Software TLB & Zero-IPI Shootdown

Walking `L1 → L2` in SRAM on every trapped access still costs traps and decoder work. Each CPU core therefore keeps a **32-entry, 2-way set-associative Software TLB** (`16 sets ×
2 ways`) in zero-wait-state SRAM, tagged with **`(ASID, VPN)`**:

*Codebase involved:*

- `tlb_entry_t`, `tlb_set_t` (TLB entry/set types) — `tlb_smmu/src/tlb_internal.h`
- `TLB_SETS` = 16, `TLB_WAYS` = 2 — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`
- `tlb_lookup_l()`, `tlb_insert_l()` — `tlb_smmu/src/tlb_core.c`
- `tlb_set_index()`, `tlb_make_tag()` — `tlb_smmu/src/tlb_internal.h`

*Explanation: Walking the page tables in SRAM for every trapped access is still costly. So each core keeps a small translation cache in fast SRAM with 16 sets of 2 entries; each tag combines a process ID (ASID) and virtual page number (VPN).*

- **No TLB flush on context switch:** because each process carries a unique
  16-bit ASID, µOS++ IIIe SMP thread switches leave both cores' TLBs intact.

*Codebase involved:*

- `tlb_space_t.asid` — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`
- `G.next_asid` — `tlb_smmu/src/tlb_core.c`
- `tlb_port_current_space()` — `tlb_smmu/src/ports/rp2350_uos_smp.cpp`, `tlb_smmu/src/ports/rp2350_uos_smp_rv.cpp`

*Explanation: Each process/address space has a unique 16-bit ASID (1–65535; 0 is reserved for global kernel/SHM pages), and every soft-TLB entry stores it together with the virtual page number as `tag = (ASID << 16) | VPN`. When µOS++ IIIe SMP switches a CPU from thread A to thread B, the kernel simply runs under thread B’s address space (`tlb_port_current_space()` returns its ASID); it does not wipe or rewrite the TLB. Any cached entry belonging to A still sits in SRAM, but a lookup for B computes a different tag/set, so A’s entry is ignored and cannot be used by B. No flush loop and no cross-core IPI are needed on every thread switch, and if A runs again later its translations are still cached. Safety is preserved separately: when a page is unmapped/evicted/protected, `tlb_shootdown_page_l()` clears the exact `(ASID, VPN)` entry in both cores’ TLBs, and when an address space is destroyed `tlb_space_destroy()` unmaps it and calls `tlb_flush_asid_l()` so that freed ASID can be reused safely; global ASID-0 pages are handled by scanning all sets because they can be cached under any lookup ASID.*

- **Zero-IPI cross-core shootdown:** all page-table mutations (`tlb_munmap`,
  `tlb_mprotect`, Clock-LRU eviction) hold RP2350 hardware **SIO spinlock 31**.
  Because both cores' Software TLBs live in shared SRAM, the mutating core
  clears stale entries in **both** Core 0 and Core 1 TLBs directly — no
  inter-processor interrupts required.

*Codebase involved:*

- `tlb_port_lock()`, `tlb_port_unlock()` (SIO lock 31) — `tlb_smmu/src/ports/rp2350_uos_smp.cpp`, `rp2350_uos_smp_rv.cpp`, `tlb_smmu/include/tlb_smmu/port.h`
- `tlb_shootdown_page_l()`, `tlb_flush_asid_l()` — `tlb_smmu/src/tlb_core.c`
- `tlb_munmap()`, `tlb_mprotect()` — `tlb_smmu/src/tlb_vma.c`

*Explanation: When one core changes page tables or evicts a page, it takes a shared hardware spinlock and directly invalidates matching TLB entries in both cores’ SRAM arrays, since both arrays are visible in shared memory. That avoids sending IPIs to tell the other core to flush.*

## 2.4 Two-Tier Physical Memory Hierarchy (Pico 2: no PSRAM)

| Tier | Physical Medium | Capacity | Role & Throughput |
|---|---|---:|---|
| **Tier 1 (Hot)** | Internal SRAM arena | floor `64 KB` (`16 × 4 KB` frames); up to `56` Pico 2 ARM / `48` Pico 2 RV / `56` WeAct ARM / `46` WeAct RV frames when the process pool is empty | Resident active pages, Clock-LRU eviction |
| **Tier 2 (Cold Swap)** | microSD MBR Partition 2 (`0x82`) | **`1 GB`** (`262,080` slots) | Dirty evictions go here when the resident SRAM frames are full; **SPI0 @ 12 MHz** on the external Pico 2 / WeAct adapter (GPIO16 MISO, GPIO17 CS, GPIO18 SCK, GPIO19 MOSI) |

On the standard Pico 2 there is **no PSRAM** and therefore no PSRAM fast
swap tier. `swap_alloc_l()` allocates only SD slots; when the raw swap
Partition 2 is absent the OS boots with no swap backend and is limited to
the arena's resident frames. The 48 page tables (48 × 2 KB = 96 KB) also
live in SRAM, not in PSRAM. The former PSRAM tier (5.5 MB ARM / 6.5 MB
RISC-V) was a feature of the upstream PSRAM board and is compiled out by
`PICO2_NO_PSRAM=1`.

## 2.5 Kernel C++ Virtual Memory & POSIX Virtual-Memory API

- **Linker-placed globals (`TLB_VRAM_BSS` / `TLB_VRAM_DATA`):** linker scripts
  define a `VRAM` region (`0x60000000`, `256M`, `NOLOAD` for `.vram_bss`),
  allowing multi-megabyte C/C++ arrays (e.g. `static float A[2000][2000]`)
  without overflowing Flash or SRAM.

*Codebase involved:*

- `.vram_data`, `.vram_bss (NOLOAD) > VRAM` — `tests/rp2350-unix-lite/unix.ld`, `tests/rp2350-unix-mixt/root-rv/unix_rv.ld`
- linker symbols `__vram_bss_start__`, `__vram_bss_end__` — same linker scripts
- `tlb_uos_smp_init()` boot registration — `tlb_smmu/src/ports/rp2350_uos_smp.cpp`, `rp2350_uos_smp_rv.cpp`
- `TLB_VRAM_BSS`, `TLB_VRAM_DATA` macros — `tlb_smmu/include/tlb_smmu/posix.h`

*Explanation: C++ global arrays can be placed in the virtual-memory window through special linker sections instead of Flash or SRAM. The `NOLOAD` `.vram_bss` section means the binary does not contain megabytes of zero bytes; the OS registers the range as demand-zero virtual memory at boot.*

- **Transparent `new[]` / `delete[]`:** a hybrid µOS++ `pmr::memory_resource`
  routes small allocations (`< 8 KB`) to SRAM and large allocations (`>= 8 KB`)
  to `tlb_vmalloc_global()` with automatic trailing 4 KB guard pages.

*Codebase involved:*

- port implementations `rp2350_uos_smp.cpp`
- `rp2350_uos_smp_rv.cpp` (hybrid `pmr::memory_resource`/`new` hooks)
- `tlb_vmalloc`/`tlb_vmalloc_global` in `tlb_vma.c` and declarations in `posix.h`

*Explanation: C++ heap allocations are intercepted so small objects stay in the normal SRAM heap, while large blocks are allocated from virtual memory with a 4 KB guard page after them to catch overruns.*

- **POSIX VM & Shared Memory IPC (`tlb_smmu/include/tlb_smmu/posix.h`):** `tlb_mmap`,
  `tlb_munmap`, `tlb_mprotect`, `tlb_msync`, `tlb_madvise`, `tlb_vmalloc`,
  `tlb_vfree`, plus **named shared memory** (`tlb_shm_open`/`close`/`unlink`)
  in the global ASID-0 window `0x61F00000`–`0x61FFFFFF` (1 MB) visible at the
  exact same virtual address to all Arm and RISC-V apps.

*Codebase involved:*

- `tlb_smmu/include/tlb_smmu/posix.h`
- implementations in `tlb_smmu/src/tlb_vma.c` and `tlb_smmu/src/tlb_shm.c`
- backend interface `include/tlb_smmu/backend.h`
- syscall wrappers in `unix_abi.h` and `main.cpp`

*Explanation: The library exposes Linux-like memory APIs for mapping ranges, changing protection, syncing, advising, and allocating virtual memory. Named shared-memory segments live in a special global 1 MB region, so processes on either ISA map the same virtual address to the same physical frames. The 4 MB immediately below it is reserved for the fixed virtual data addresses of `.unix_share` shared libraries; each process maps those pages privately copy-on-write.*

*Codebase involved:*

- `tlb_smmu/include/tlb_smmu/posix.h` (`TLB_LIB_FIXED_BASE/SIZE/END`, `TLB_MAP_LIB`)
- `tlb_smmu/src/tlb_vma.c` (`find_free_va_l`, `tlb_mmap_in` overlap guard)
- `tests/rp2350-unix-lite/main.cpp` (`share_map_process`, `share_va_alloc`)

## 2.6 Mechanics & Operation Diagram (With a Real Worked Example)

Inside the 32 MB Pico 2 window, a virtual address splits into a **5-bit L1
index** (0..31, indexing the 256-entry L1 directory), an **8-bit L2 index**
(0..255), and a **12-bit byte offset** inside a 4 KB page (13 VPN bits,
0..8191):

*Codebase involved:*

- address splitting in `tlb_core.c`/`tlb_emulate.c`
- geometry constants in `tlb_smmu.h` (`TLB_PAGE_SHIFT 12`, `TLB_L1_BITS 8`, `TLB_L2_BITS 8`)

*Explanation: Relative to the window base, the 32 MB Pico 2 window has 13 page-number bits: the top 5 (bits 24:20 of the VA) select one of 32 usable entries in the 256-entry L1 directory, the next 8 select the PTE inside the 2 KB L2 table, and the low 12 bits select a byte within the 4 KB page.*

![The 32-bit virtual address: L1 index, L2 index, page offset](figures/va-bits.svg){width=100%}

*Codebase involved:*

- `tlb_port_current_space()` — `tlb_smmu/src/ports/rp2350_uos_smp.cpp`, `rp2350_uos_smp_rv.cpp`
- `shm_region_base_l()` — `tlb_smmu/src/tlb_shm.c`
- `tlb_lookup_l()` (`lookup_asid` vs `owner_asid`) — `tlb_smmu/src/tlb_core.c`

*Explanation: The bottom 27 MB of the window belongs to whichever private process is running, identified by its ASID. The top 1 MB belongs to the global shared-memory space with ASID 0.*

End-to-end operation from hardware trap through Soft-TLB, 2-level walk,
Clock-LRU eviction, zero-IPI shootdown, and SRAM/SD swapping:

![One VRAM access: trap, Soft-TLB, page walk, eviction, swap](figures/trap-flow.svg){width=85%}

*Codebase involved:*

- `tlb_mpu.c`
- `tlb_pmp_rv.c`
- `tlb_fault_m33.S`
- `arm_sup/arm_sup.c` and `rv_sup/rv_sup.c` (RPC bridge via `guest_bridge.h`/`rv_bridge.h`)
- host proxy in `main.cpp`

*Explanation: A floating-point load from the virtual window triggers the protection tripwire before memory is touched. If the code is running as a guest on switched Core 1, the guest supervisor forwards the fault details through a shared mailbox at `0x2007F000` to the host core.*

*Codebase involved:*

- `tlb_emulate.c` / `tlb_emulate_rv.c` decode helpers
- `tlb_emulate.c` (`tlb_fault_dispatch`)
- `tlb_port_lock()` / `tlb_port_unlock()` in `tlb_smmu/src/ports/rp2350_uos_smp.cpp` and `rp2350_uos_smp_rv.cpp` (lock 31), declared in `tlb_smmu/include/tlb_smmu/port.h`

*Explanation: The handler decodes the instruction to find the address, access width, and operation, determines which process/core is active, and acquires the global SIO spinlock that protects page-table/TLB state across both cores.*

*Codebase involved:*

- `tlb_set_index()` and `tlb_make_tag()` in `tlb_internal.h`
- `tlb_lookup_l()` in `tlb_core.c`
- TLB statistics in `tlb_state_t.st`

*Explanation: The handler hashes ASID+VPN to one of 16 sets and compares the full tag against the two cached ways. On a hit, it immediately knows the backing physical SRAM frame and its protection with no page-table walk.*

*Codebase involved:*

- page walk (`tlb_pte_get_l`, from `tlb_touch_l`) — `tlb_smmu/src/tlb_core.c`
- `tlb_space_t`, `tlb_l2_table_t`, `tlb_pte_t` — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`
- L2 pool allocation (`l2_bitmap`) — `tlb_smmu/src/tlb_core.c`

*Explanation: On a TLB miss, the handler indexes the process’s L1 directory, finds (or lazily creates) the L2 table, and reads the PTE that says whether the page is in SRAM, demand-zero/unmapped-but-valid, or swapped to a slot.*

*Codebase involved:*

- `frame_alloc_l()`, `frame_release_l()`, `swap_alloc_l()`, Clock-LRU loop, `tlb_shootdown_page_l()` — `tlb_smmu/src/tlb_core.c`
- write-page backend — `tlb_smmu/src/backends/backend_tiered.c` → `backend_memory.c` / `backend_sdcard.cpp`
- `TLB_PTE_DIRTY`, `TLB_PTE_ACCESSED` — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`

*Explanation: If no free frame exists, the clock algorithm scans frame reference bits and gives recently used pages a second chance until it finds a victim. It invalidates that victim in both cores’ TLBs directly and, if the page was modified, writes it to a raw microSD swap slot (no PSRAM tier on Pico 2).*

*Codebase involved:*

- page population, `swap_alloc_l()` fast-slot threshold, `tlb_insert_l()` — `tlb_smmu/src/tlb_core.c`
- backend page reads (DMA / SD) — `tlb_smmu/src/backends/backend_memory.c`, `backend_sdcard.cpp`
- slot layout constants — `tlb_smmu/include/tlb_smmu/uos_smp.h`, `tlb_smmu/src/tlb_core.c`

*Explanation: The chosen frame is filled with zeros for a fresh anonymous page, or read back from the microSD swap partition. Then the tag/frame/protection is inserted into the current core’s TLB.*

*Codebase involved:*

- emulation implementations in `tlb_emulate.c` and `tlb_emulate_rv.c`
- locking/unlocking and resume in `tlb_core.c` and `tlb_fault_m33.S`
- guest-side emulators in `arm_sup.c`/`rv_sup.c` for cross-ISA apps

*Explanation: The handler now performs the original memory operation against the real SRAM frame plus offset, including FPU or exclusive/atomic instructions, releases the spinlock, advances PC past the faulting instruction, and returns to user code as if nothing happened.*

**Worked path on Pico 2 (`mat-arm.elf`, `ASID = 3`, Core 0, `va = 0x60205028`):**

1. **Bit split:** `rel = 0x00205028` → `VPN = 0x0205` (page 517), `L1 = 2`,
   `L2 = 5`, `offset = 0x028` (byte 40), `tag = 0x00030205`,
   `set = (0x0205 ^ 0x0020 ^ 0x0003) & 0xF = 6`.
2. **Fast path (TLB hit, `~2.12 µs`):** the per-core Soft-TLB matches
   `0x00030205` → SRAM frame (`0x200xxxxx`). The handler reads 4 bytes from
   the frame, advances `PC`, and returns with no SD traffic.
3. **Cold swap path (TLB miss + all resident SRAM frames full):**
   - Page walk reads `space->l1[2]` (SRAM) → L2 table in the 96 KB SRAM L2
     pool → `pte[5]` = `SWAPPED(slot)`.
   - Clock-LRU picks a dirty victim among the resident frames, shoots down its
     tag in both cores' TLBs, and writes the 4 KB page to the SD swap slot
     (`LBA = swap_lba + slot * 8`) with one `CMD25` multi-block write.
   - The required page is read back with `CMD18` into an SRAM frame, its
     PTE becomes resident, the Soft-TLB gets `0x00030205`, and the load
     resumes.
   - `sys_vread (TILE (k, k), C, sizeof (tile_t))` pays this page lookup
     once per 2,500-byte tile instead of 625 individual traps.

## 2.7 How the 1 GB microSD Swap Works

On the no-PSRAM profiles every dirty page evicted from the resident SRAM frames goes to a
dedicated raw partition on the onboard microSD card (for example during
`vtest`'s 1 MiB `new[]`/VRAM test or `vmem-arm.elf`'s 16 MB working set):

*Codebase involved:*

- `backend_tiered.c`
- `tlb_core.c` swap allocation
- `tests/rp2350-unix-lite/apps/vmem.c`/`apps_rv/vmem_rv.c`
- self-test `vtest` in `main.cpp`

*Explanation: Dirty evicted pages go into the raw SD-card partition. The app does not need special code.*

![The microSD card: FAT32 partition, raw swap partition, the swap slots](figures/sd-layout.svg){width=100%}

*Codebase involved:*

- `backend_sdcard.cpp` and `backend_sdio_pio.cpp` (MBR read/scan for type `0x82`)
- `tests/rp2350-unix-lite/fat32.cpp` (Partition 1)
- `scripts/format-sdcard.sh` (card formatting helper)

*Explanation: The card layout has a normal FAT32 partition for apps/files and a separate raw swap partition. The swap driver discovers the second partition from the MBR partition table rather than using a filesystem.*

*Codebase involved:*

- swap bitmap/allocator in `tlb_core.c` and port init
- partition base (`swap_lba` found at probe, `base_lba` in the backend context) in `backend_sdcard.cpp`/`backend_sdio_pio.cpp`
- constants in `tlb_smmu.h` (`TLB_MAX_SWAP_SLOTS`) and `uos_smp.h`

*Explanation: One bitmap tracks free/used status for the swap slots. On Pico 2 every slot maps to a byte offset inside SD Partition 2; dividing by 512 gives the starting sector, and each 4 KB page spans eight 512-byte sectors.*

**How it operates step by step:**

1. **Zero-FS-corruption MBR discovery at boot (`backend_sdcard.cpp`):** the
   driver reads Sector 0 (MBR), checks `0x55AA`, and scans the four primary
   entries for Linux swap (`type == 0x82`, `>= 16 MiB`). It locks onto
   that partition's first sector (`swap_lba`, then `base_lba` of the
   backend; capped at `1,024 MiB`), leaving Partition 1 (`FAT32`, mounted
   by `fat32.cpp`) completely untouched by paging traffic.

*Codebase involved:*

- `tlb_sd_init` (it reads the MBR) in `src/backends/backend_sdcard.cpp` (and mirrored in `backend_sdio_pio.cpp`)
- `fat32.cpp`/`fat32.h` for Partition 1
- `include/tlb_smmu/backend.h` (`tlb_sd_info_t`)

*Explanation: At startup the SD driver reads the MBR signature and partition entries, finds the swap-type partition big enough to use, and records its starting LBA. Swap reads/writes only touch that raw partition, so the FAT32 filesystem remains intact.*

2. **32 KB unified swap bitmap (`g_swap_bitmap[8192]`):** tracks all
   `262,144` × 4 KB slots (`1 bit/slot`); on a 1,024 MiB SD partition the
   backend uses 262,080 slots and reserves the last 256 KB. On every dirty eviction,
   `swap_alloc_l()` allocates an SD slot via a **circular rover**
   (`G.swap_hand`, up to `262,143`), spreading writes evenly across the
   partition on top of the card's internal FTL. There is no PSRAM fast-slot
   range on Pico 2.

*Codebase involved:*

- `swap_alloc_l()`, `swap_free_l()` — `tlb_smmu/src/tlb_core.c`
- `g_swap_bitmap` storage/initialization — platform/SMP ports (`tlb_smmu/src/ports/rp2350_uos_smp*.cpp`)
- swap configuration — `tlb_smmu/include/tlb_smmu/uos_smp.h`

*Explanation: The 32 KB bitmap has one bit per 4 KB slot across the full 1 GB. The allocator walks a rotating pointer through SD slots to avoid repeatedly hitting the same area.*

3. **One multi-block transfer per 4 KB page:** each 4 KB page equals exactly
   **8 consecutive 512-byte sectors** (`LBA = base_lba + (soff >> 9)`),
   transferred in a single SD transaction:

*Codebase involved:*

- `backend_sdcard.cpp` (CMD18/CMD12 read, CMD25 write, SPI FIFO loop)
- `backend_sdio_pio.cpp` (PIO0 SM0/SM1, 4-lane CRC16, CMD18/CMD25)
- `backend_tiered.c` dispatch

*Explanation: Each swapped page maps to eight contiguous sectors and is read or written with SD multi-block commands in one transaction over SPI0 at 12 MHz.*

   - **Swap-in (read):** `CMD18` (Read Multiple Block) + `CMD12` (Stop) on
     hardware SPI0 at the validated 12 MHz.
   - **Swap-out (write):** `CMD25` (Write Multiple Block) + `0xFD` stop token
     on SPI0 at 12 MHz.
   - **Pins & LED:** external microSD adapter: `GPIO16=MISO`, `GPIO17=CS`,
     `GPIO18=SCK`, `GPIO19=MOSI` on hardware SPI0 (`0x40080000`, reset bit 18).
     PIO 4-bit SDIO is rejected on standard Pico 2 wiring. `GPIO25` (onboard
     LED) flickers during SD transfers. SPI0 is independent of QSPI Flash.

*Codebase involved:*

- pin/SPI0 register setup in `backend_sdcard.cpp` (and PIO pins in `backend_sdio_pio.cpp`)
- LED toggling/GPIO config in `tests/rp2350-unix-lite/main.cpp`/platform code
- `main.cpp` SD statistics

*Explanation: SD traffic uses the external SPI0 pins (GPIO16-19), so it is independent of QSPI Flash. GPIO25 (the onboard LED) toggles during SD transfers as a visual activity indicator.*

4. **Immediate reclamation, reboot reset & one-time card setup:** when an app
   calls `munmap`/`vfree` or exits, `swap_free_l()` clears its bitmap bits
   (`free` returns to `0 KB` used). On every reboot, `tlb_init()`
   zeroes the entire 32 KB swap bitmap (freeing all 1 GB instantly) and
   `tlb_sd_clean_swap()` scrubs the first and last 64 KB of Partition 2
   without touching Partition 1 (FAT32). To prepare a blank card once on Linux:

```sh
sudo scripts/format-sdcard.sh /dev/sdX 1024
```

*Codebase involved:*

- `tlb_shm.c`/`tlb_vma.c`/`tlb_core.c` unmap and free paths calling `swap_free_l()`
- `tlb_init()` and `tlb_sd_clean_swap()` in the ports/SMP init and `backend_sdcard.cpp`/`backend_sdio_pio.cpp`
- script `scripts/format-sdcard.sh`

*Explanation: Freeing virtual memory releases its swap slots immediately in the bitmap. At boot the bitmap is cleared so all 1 GB is considered free, and the driver zeroes a small head/tail area of the raw swap partition as a sanity scrub without disturbing FAT32. The shell script creates the two-partition MBR on a new card.*

## 2.8 Executable Code: Flash Only

Code and libraries run only from flash (XIP). App files (`.elf`) and
libraries (`.lib`) are kept on the SD card. At the first `exec` the OS
links the app and the libraries it imports straight into the flash app
store (1 MB on the Pico 2, 12 MB on the WeAct; SCL streams the relocated
code into a flash extent, no copy of the code in RAM), writes the directory
entry last, and runs the app from there; its globals go to the 24 KB SRAM
cache-globals region, its heap and stack to the SRAM pool. Later runs start
from the flash copy without reading the card (the key is the file's size,
CRC-32, ISA, the OS build and the `exec -l` list). A second instance of a running app gets its
own copy; copies that are not running are dropped, oldest first, when the
store needs room. An app that cannot be placed in flash is refused with the
reason: there is no RAM loader, no code paging and no overlays. Big data
goes to VMEM (SRAM frames, then the SD swap partition). The plain
explanation, the `bigcpp` test (a C++ app with three shared C++ libraries
and 2 MB of data in VMEM) and its Pico 2 benchmarks are in
`docs/big_code_and_data.md`.

# 3. Dual-Root Heterogeneous SMP OS & POSIX-Style Shell

## 3.1 One Source File, Two Boots (`ARM Root` or `RISC-V Root`)

`tests/rp2350-unix-lite/main.cpp` compiles for either ISA (`__riscv`
selects `ROOT_RV = 1`):

*Codebase involved:*

- `tests/rp2350-unix-lite/main.cpp` (`#if defined(__riscv) #define ROOT_RV 1`)
- `CMakeLists.txt`, `CMakePresets.json`
- `cmake/board-rp2350-arm.cmake`, `cmake/board-rp2350-riscv.cmake`

*Explanation: The same OS implementation file is compiled by either toolchain; the RISC-V compiler defines `__riscv`, which flips a macro so the correct architecture-specific code, register addresses, and guest-supervisor choice are compiled in.*

- **ARM root (`rp2350-arm:/# `):** 2× Cortex-M33 running µOS++ IIIe SMP from
  SRAM.

*Codebase involved:*

- `cmake/board-rp2350-arm.cmake` (µOS++ Cortex-M33 port + kernel `cortexm-pico2` board files)
- `tlb_smmu/src/ports/rp2350_uos_smp.cpp`
- `tests/rp2350-unix-lite/unix.ld` (hot library sections in RAM)
- `main.cpp` prompt `rp2350-arm:/# `

*Explanation: In the Arm boot, both Cortex-M33 cores run the µOS++ IIIe real-time kernel in symmetric multiprocessing mode, with the hot kernel/MMU code executing from internal SRAM.*

Arm apps (`.ELF`, `e_machine` = ARM) run natively as unpinned SMP threads
  across both cores (`AFF=0+1`).

*Codebase involved:*

- `main.cpp` (`proc_spawn`, `elf_needs`: `e_machine` decides native or guest; process threads and affinity)
- `rp2350_uos_smp.cpp` SMP port
- apps in `tests/rp2350-unix-lite/apps/`

*Explanation: An ARM `.ELF` app executes directly on Cortex-M33 and can run on either core; µOS++ scheduling is not restricted to Core 0.*

Launching a RISC-V app takes Core 1 offline via
  `scheduler::cpu_online(1, false)`, loads the Hazard3 guest supervisor
  (`rv_sup.bin`, 5.5 KB at `0x2007C000`; its C++ runtime runs from flash at
  `0x102F0000`), sets `ARCHSEL = 0x2`, resets Core 1, and
  serves its syscalls/VRAM traps through the shared `0x2007F000` mailbox.

*Codebase involved:*

- `main.cpp` (`ARCHSEL_NATIVE 0x0`, `ARCHSEL_GUEST 0x2`, `kOtpArchsel = 0x40120158`, Core 1 guest launch/proxy thread)
- `tests/rp2350-unix-lite/rv_sup/` (`rv_sup.bin`, `rv_sup.c`, `rv_entry.S`, `rv_bridge.h`)
- `shared/guest_bridge.h`
- linker reservations in `unix.ld`

*Explanation: For a RISC-V guest app on the Arm root, the OS removes Core 1 from the Arm scheduler, copies the small RISC-V supervisor into SRAM, tells the chip’s architecture-select register that Core 1 should next boot as Hazard3, resets Core 1, and then services its syscalls and memory faults via the shared RPC mailbox.*

When
  the last RISC-V app exits or is killed, Core 1 automatically switches back to
  Cortex-M33 SMP.

*Codebase involved:*

- guest-active bookkeeping (`g_core1_is_guest`, `g_guest_active_count`) and switch-back logic in `main.cpp`
- SMP core online/offline hooks in `rp2350_uos_smp.cpp`

*Explanation: Once no RISC-V guest tasks remain, the OS clears core-1 guest mode, restores ARCHSEL to native Arm, resets Core 1 back into the Arm supervisor/kernel path, and brings Core 1 back into µOS++ SMP.*

- **RISC-V root (`rp2350-riscv:/# `):** 2× Hazard3 RV32 running µOS++ IIIe SMP
  from XIP Flash.

*Codebase involved:*

- `cmake/board-rp2350-riscv.cmake` (µOS++ RISC-V port + kernel `riscv-pico2` board files)
- `root-rv/unix_rv.ld` (FLASH text/XIP, RAM `.psram_ram` and hot libtlb_smmu objects (`*/tlb_smmu/src/*`))
- port `rp2350_uos_smp_rv.cpp`
- `main.cpp`

*Explanation: In the RISC-V boot, both Hazard3 cores run the RISC-V µOS++ SMP kernel, with the main code executing in place from QSPI Flash (XIP) while hot library code is copied to SRAM.*

RISC-V apps run natively on both cores; Arm apps hot-switch
  Core 1 to Cortex-M33 via the `arm_sup.bin` supervisor (`0x2007A000`, 20 KB with the C++ runtime of ARM guests;
  `ARCHSEL = 0x1`) and switch back automatically when done.

*Codebase involved:*

- `main.cpp` (`ARCHSEL_NATIVE 0x3`, `ARCHSEL_GUEST 0x1`, Arm guest setup)
- `tests/rp2350-unix-mixt/arm_sup/arm_entry.S`
- `arm_sup.c`
- `arm_sup.ld`
- `shared/guest_bridge.h`
- `root-rv/unix_rv.ld` (0x2007A000 supervisor + 0x2007F000 mailbox reservation)

*Explanation: Native RISC-V apps use both Hazard3 cores. An Arm app causes Core 1 to be taken offline, the Arm Cortex-M33 supervisor is loaded into top SRAM, ARCHSEL is set so Core 1 boots as Arm, and its MemManage/syscall traffic is proxied to Core 0. Afterwards Core 1 returns to RISC-V.*

- **Zero thread pinning:** no user or kernel thread is ever pinned to Core 0;
  µOS++ wake placement dispatches woken threads to idle peer cores via IPI.

*Codebase involved:*

- µOS++ IIIe SMP integration in `tlb_smmu/src/ports/rp2350_uos_smp.cpp`
- `rp2350_uos_smp_rv.cpp`
- include `tlb_smmu/include/tlb_smmu/uos_smp.h`
- build flag `OS_USE_SMP_SCHEDULER=1` in `CMakeLists.txt`

*Explanation: Threads have affinity for either core, not a fixed core. When a thread wakes, the scheduler can select an idle peer core and notify it with an inter-processor interrupt so both cores stay utilized.*

## 3.2 Interactive Shell Commands

The shell provides full line editing (arrow keys, Home/End, Delete, 16-entry
history, `Ctrl-C`, `Ctrl-L`) and non-blocking multitasking for up to **3
concurrent processes** (`max_procs = 3` in `os_config.json`, an admission cap; the descriptor pool bound `kMaxProcSlots` is `MAX_PROC_SLOTS` = 16):

*Codebase involved:*

- shell implementation in `tests/rp2350-unix-lite/main.cpp` (`kMaxProcSlots`, the process table and SRAM pool, line-editor/parser)
- terminal scripts under `rp2350-unix-mixt/`

*Explanation: The shell edits and runs commands interactively with history and control keys, and can keep up to three processes active simultaneously without blocking the prompt on one app.*

| Group | Commands | Purpose |
|------------------|----------------------------------|------------------------------------------------|
| Files (FAT32 Part 1) | `ls`, `cat <f>`, `write <f> <txt>`, `rm <f>` | Inspect and edit files on the SD card |
| Host file transfer | `rx <f> <sz>`, `tx <f>` | CRC32-checked UART0 upload/download (`xfer.py`) |
| Process control | `exec [-u] [-l lib]... <app> [args]`, `spawn <a1..a3>`, `ps`, `kill <id\|name\|all>`, `wait` | Launch any mix of ARM + RV32 `.ELF` apps; prompt returns immediately; `-u`: a native app in user mode |
| Memory & IPC | `free`, `shm [rm\|clear]`, `vtest`, `sdbench`, `flash [ls\|test\|check\|put <f> [name]\|rm <name>\|clear\|evtest\|pctest]`, `lib [ls\|rm <name.lib>]`, `bench <app> [runs]` | Live SRAM/SD/TLB counters, SHM segments, 1 MiB `new[]`/VRAM test, 256 KB SD benchmark, flash app-store/data-file commands (streamed app cache on both profiles; data files disabled on Pico 2) |
| System & terminals | `uname`, `arch`, `echo <txt>`, `mux [on\|off]`, `help`, `exit` | Root ISA/clocks, live `ARCHSEL_STATUS` & switch count, framed mux mode |

*Codebase involved:*

- `tests/rp2350-unix-lite/fat32.cpp`/`fat32.h` (FAT32 directory/file APIs)
- shell command handlers in `main.cpp`

*Explanation: These shell commands list, display, create/overwrite, and delete files inside the FAT32 filesystem on SD Partition 1.*

*Codebase involved:*

- shell handlers in `main.cpp` (rx/tx protocol and CRC32)
- host tools `tests/rp2350-unix-mixt/xfer.py` and `shell.sh --push/--pull`

*Explanation: `rx` receives a file from the host over UART with a size and CRC check; `tx` sends a board file back to the host. In practice the host tools wrap these commands.*

*Codebase involved:*

- process launcher/guest dispatch in `main.cpp` (`proc_slot_t`, `kMaxProcSlots`, native/guest runners)
- shared syscall ABI `unix_abi.h`
- `fat32.cpp` loader

*Explanation: These launch one or several `.ELF` apps (any mix of Arm and RISC-V; `exec` passes `argc` / `argv`), list running processes, terminate them cleanly, or wait for completion. `spawn` can start up to three at once (`max_procs = 3`).*

*Codebase involved:*

- statistics and command handlers in `main.cpp` (`tlb_stats_t` in `tlb_smmu.h`)
- SHM API `tlb_smmu/src/tlb_shm.c` and `posix.h`
- backend benchmarks in `backend_memory.c`/`backend_sdcard.cpp`/`backend_sdio_pio.cpp`

*Explanation: These show SRAM/SD/TLB usage, list or delete named shared-memory segments, run a 1 MiB virtual-memory test, and benchmark SD throughput.*

*Codebase involved:*

- shell handlers in `main.cpp`
- `g_mux_mode` and framing code
- `shell.sh`
- `mux.py`
- `term.py`

*Explanation: These report OS/ISA/build identity, current architecture/clock/ARCHSEL status and switch count, enable or disable framed multiplexing for the host terminal UI, show command help, or leave the shell.*

# 4. Multiplexed Multi-Window Terminals (`mux.py`, `term.py`, `xfer.py`)

## 4.1 One UART Wire, Up to 8 Dynamic App Windows

The RP2350 has a single 115200 8N1 serial link (UART0 on `GPIO0`/`GPIO1`)
bridged to Linux via the Raspberry Pi Debug Probe (CMSIS-DAP `2e8a:000c`; `/dev/ttyACMx`). Terminal
channels are completely decoupled from CPU count:

*Codebase involved:*

- UART board initialization and console output in the µOS++ board sources (`tests/platforms/cortexm-pico2/glue/uart.cpp`, `tests/platforms/riscv-pico2/src/uart.cpp` in the kernel clone)
- `main.cpp`
- host-side serial access in `mux.py`
- `term.py`
- `xfer.py`

*Explanation: All console I/O physically goes through one UART at 115200 baud over USB using the debug probe’s serial bridge. Logical terminal channels are software streams on top of that single wire and are unrelated to how many CPU cores exist.*

- **Channel `0`:** always the root shell (`rp2350-arm:/# ` or
  `rp2350-riscv:/# `).

*Codebase involved:*

- `main.cpp` shell thread and prompt strings
- `mux.py` channel assignment/display

*Explanation: Logical channel zero is reserved for the interactive kernel shell. The prompt text shows which ISA the root kernel booted with.*

- **Channels `1..8`:** assigned lazily on the **first** `puts`/`getc` call of
  an app (ARM or RISC-V) and closed automatically on exit or `kill`. Headless
  apps (like `quiet-arm.elf`) open **zero** windows.

*Codebase involved:*

- per-process channel handling and syscall `puts`/`getc` in `main.cpp`
- `unix_abi.h`
- `tests/rp2350-unix-lite/apps/quiet.c`/`apps_rv/quiet_rv.c`
- `mux.py` open/close frame handling

*Explanation: An app gets a terminal window number only when it first writes or reads console input. Exiting or killing it closes the pane; an app that never touches the terminal consumes no channel.*

- **Atomic framing (`mux on`):** frames are bracketed by ASCII `RS` (`0x1E`)
  and `US` (`0x1F`) under RP2350 SIO spinlock 1 so dual-core prints never
  interleave:

*Codebase involved:*

- framing code and UART lock (SIO lock 1) in `tests/rp2350-unix-lite/main.cpp`
- host parser in `mux.py`

*Explanation: When multiplexing is on, output is wrapped in control-byte frames, and a hardware spinlock serializes frame emission so two cores printing at the same time cannot mix their bytes.*

  - Board → PC: `<RS><ch><text><US>` (data), `<RS>O<ch><pid>:<name><US>`
    (open pane), `<RS>C<ch>[K:]<exit><US>` (close pane).

*Codebase involved:*

- frame emit helpers in `main.cpp`
- frame decoder and pane lifecycle in `tests/rp2350-unix-mixt/mux.py`

*Explanation: The board sends framed messages to the PC: text for a channel, a notification to open a pane with pid/name, or a notification to close a pane including exit status (and a kill marker).*

  - PC → Board: plain bytes go to the root shell; `<RS>I<ch><keys><US>` routes
    keystrokes directly into app `<ch>`'s 64-byte stdin ring (`sys->getc()`).

*Codebase involved:*

- RX state machine and per-channel input queues in `main.cpp`
- `unix_abi.h` (`getc`/`getc_nonblock`)
- host key routing in `mux.py`/`term.py`

*Explanation: Host keystrokes typed with no framing go to the shell; framed input messages carry key bytes destined for a particular app channel’s small input ring buffer, which the app reads via `getc`.*

## 4.2 Host Views & CMSIS-DAP Probe Reliability Fixes

- **Split-screen TUI (`./shell.sh --root arm --mux`):** left pane = shell,
  right stack = live app windows; switch keyboard focus with `Ctrl-W`, `F2`, or
  mouse click; `PgUp`/`PgDn` or the mouse wheel scrolls each pane's own
  scrollback; `Ctrl-K` clears exited panes; a mouse drag copies text
  (OSC 52 / `wl-copy` / `xclip`), a middle or right click or the terminal's
  paste types it into a window, paced; `Ctrl-]` quits cleanly (sends
  `mux off`).

*Codebase involved:*

- `mux.py` TUI implementation and input handling
- `shell.sh` `--mux` flow
- board `mux on|off` command in `main.cpp`

*Explanation: The TUI presents the shell on the left and active app terminal panes stacked on the right, allowing focus switching and pane cleanup from the keyboard or mouse. Quitting sends a command to turn multiplexing off on the board.*

- **Linux PTYs (`./shell.sh --root riscv --pty`):** exposes `/tmp/rp2350-root`
  and dynamic `/tmp/rp2350-tty1..N` for standard terminal tools (`screen`,
  `tio`, `cat`).

*Codebase involved:*

- `mux.py --pty` (PTY creation/forwarding)
- `shell.sh --pty`
- board framing in `main.cpp`

*Explanation: Instead of its own split-screen UI, the host tool can create pseudo-terminal device nodes on Linux so ordinary terminal programs can attach to the root shell or individual app channels.*

- **Plain terminal (`./shell.sh --root arm` / `--attach`) & file transfer
  (`--push` / `--pull` / `--cmd`):** exclusive `TIOCEXCL` serial access via
  `term.py` and `xfer.py`.

*Codebase involved:*

- `shell.sh` (mode selection)
- `term.py`
- `xfer.py`

*Explanation: In plain mode the host gives exclusive access to the serial device and simply relays terminal bytes; upload/download/command helpers use the same exclusive access and device protocol.*

- **XV-Link (`0416:5951`) 1 KB ring-buffer fix:** if >1 KB arrives while
  `/dev/ttyACMx` is closed, XV-Link's internal CDC-ACM ring wraps by 1 KB
  because Linux `cdc_acm` skips USB `SET_LINE_CODING` when reopening at cached
  `115200`.

*Codebase involved:*

- host tools `mux.py`
- `term.py`
- `xfer.py`
- detailed notes in `docs/TLB-SMMU-MIXT.md` and `mmu/docs/RP2350-PIZERO-SDSWAP.md`

*Explanation: The debug probe’s USB-CDC serial endpoint has an internal receive ring that can wrap when the host port is reopened at the same baud without re-sending line settings, causing lost/misaligned boot output.*

All host tools (`mux.py`, `term.py`, `xfer.py`) automatically
  bounce **`9600 → 115200`** on open to force `SET_LINE_CODING` and reset the
  probe to 0-byte lag, `main.cpp` pauses 2 s before printing in `INTERACTIVE_SHELL=ON`
  builds, and `shell.sh` auto-detects
  `/dev/serial/by-id/*Raspberry_Pi_Debug_Probe*` (the probe it flashes with).

*Codebase involved:*

- serial-open routines in `mux.py`
- `term.py`
- `xfer.py`
- `main.cpp` `INTERACTIVE_SHELL` delay
- `shell.sh` device auto-detection

*Explanation: The tools briefly change baud then restore it so Linux sends a line-coding request that resets the probe’s ring. The firmware also delays boot output slightly in interactive builds, giving the host time to attach, and the launcher discovers the probe by stable USB identity.*

# 5. Building, Flashing & OpenOCD Workflow

## 5.1 Everyday Launcher (`shell.sh`)

```sh
cd /home/dan/Downloads/PICO2/mmu-pico2
xpm install                          # once: compilers + OpenOCD (Section 5.3)
scripts/clone-deps.sh                # once: fetch µOS++ (Section 5.3)

./shell.sh --root arm --mux          # ARM root (no PSRAM, SPI0 12 MHz)
./shell.sh --root riscv --mux        # RISC-V root (same defaults)
./shell.sh --root arm                # plain terminal
./shell.sh --root arm --test         # mux.py --test + test-shell.py
./shell.sh --mux                     # attach split-screen UI (no flash)
./shell.sh --push myapp-arm.elf          # upload custom app over UART0
```

*Codebase involved:*

- `shell.sh`
- `mux.py`
- `xfer.py`
- `CMakeLists.txt`, `CMakePresets.json`
- `scripts/clone-deps.sh`

*Explanation: `shell.sh` is the single entry point that chooses the root ISA, builds the right ELF, flashes it through OpenOCD, and optionally starts the host terminal UI or uploads a file to the already-running board. `--mux` attaches split-screen UI, `--test` runs the board tests, and `--push` sends a user app over UART0 without reflashing the OS. `--sdio` is rejected on standard Pico 2 wiring.*

## 5.2 How OpenOCD Safely Flashes Both ARM and RISC-V Images

Switching between ARM and RISC-V firmware uses a **two-step OpenOCD sequence**
through the Raspberry Pi Debug Probe (CMSIS-DAP `2e8a:000c`, SWD 2 MHz,
`FLASHSIZE 0x400000`, `0x1000000` on WeAct, executed automatically by `shell.sh`):

*Codebase involved:*

- `shell.sh` OpenOCD invocations and comments
- OpenOCD target config referenced by the script (`target/rp2350.cfg`)
- hardware probe setup documented in `mmu/docs/RP2350-PIZERO-SDSWAP.md`/`docs/TLB-SMMU-MIXT.md`

*Explanation: The probe talks SWD at 2 MHz to the RP2350 and tells OpenOCD the 4 MB Flash is `0x400000` bytes. Because a running RISC-V image can disable the Arm debug path, flashing uses two OpenOCD invocations: a rescue reset first, then the actual program/verify/run step.*

```sh
# Step 1: Hardware rescue reset (works even if board is running RISC-V)
openocd \
  -f interface/cmsis-dap.cfg -c "cmsis-dap vid_pid 0x2e8a 0x000c" \
  -c "adapter speed 2000" -c "set FLASHSIZE 0x400000" \
  -c "set RESCUE 1" \
  -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled" \
  -f target/rp2350.cfg -c "init; shutdown"

# Step 2: Force ARCHSEL=0, pulse PROC1 reset, program + verify, run
openocd \
  -f interface/cmsis-dap.cfg -c "cmsis-dap vid_pid 0x2e8a 0x000c" \
  -c "adapter speed 2000" -c "set FLASHSIZE 0x400000" \
  -c "set USE_CORE { cm0 cm1 }" -c "set USE_SMP 0" \
  -c "gdb port disabled" -c "telnet port disabled" -c "tcl port disabled" \
  -f target/rp2350.cfg \
  -c "init" \
  -c "targets rp2350.cm0; halt; mww 0x40120158 0; \
      mww 0x40018004 0x01000000; mww 0x40018004 0; \
      rp2350.cm1 arp_examine" \
  -c "reset init" -c "program $ELF verify" -c "reset run" -c "shutdown"
```

**What each step does:**

1. **Rescue reset (`set RESCUE 1`):** halts RP2350 in its boot ROM so the Arm
   debug ports are reachable even if the chip was previously running Hazard3
   RISC-V.

*Codebase involved:*

- `shell.sh` Step 1 command (`set RESCUE 1`)
- this is a probe/ROM feature
- not project firmware

*Explanation: The first OpenOCD run triggers RP2350’s boot-ROM rescue mechanism so the chip halts before user firmware runs and the Arm debug port becomes reachable regardless of the last flashed architecture.*

2. **Clean dual-core program:** halts `rp2350.cm0`, forces `ARCHSEL = 0`
   (`mww 0x40120158 0`), pulses `PSM_FRCE_OFF.PROC1` (`0x40018004` bit 24) so
   Core 1 re-attaches cleanly (`rp2350.cm1 arp_examine`), then runs
   `reset init; program $ELF verify; reset run; shutdown`.

*Codebase involved:*

- `shell.sh` Step 2 OpenOCD command sequence
- register addresses also documented in `main.cpp`/`docs`

*Explanation: The second OpenOCD run halts Core 0, writes zero to the architecture-select register so both cores are treated as Arm for debugging, pulses the Core 1 power/reset force-off bit so it reattaches cleanly, then performs normal reset-init, Flash program+verify, reset-run, and shutdown.*

   - *RISC-V note:* right after `reset run`, a RISC-V `IMAGE_DEF` switches the
     cores to Hazard3 and drops the Arm DAP, so OpenOCD exits with status 1
     even though flashing succeeded; `shell.sh` checks for `Verified OK` in
     OpenOCD's log.

*Codebase involved:*

- `shell.sh` (`OCD_LOG`, `Verified OK` check, exit handling)
- RISC-V boot selection comes from the RP2350 `IMAGE_DEF` embedded by the RISC-V build (`image-def.S` in UOS RISC-V sources)

*Explanation: If the programmed image boots RISC-V, the debug access port disappears when the cores change ISA, making OpenOCD report an error after the successful verify/run. The script therefore ignores OpenOCD’s exit status and greps the log for the Flash verification success message.*

3. **Automated semihosting run & live SWD inspection:** `run.sh` of the wider tree (`mmu/tlb_smmu/tests/rp2350-unix-lite/run.sh`)
   (in the original `mmu/tlb_smmu/tests/` tree, not in this folder) replaces `-c "reset run"` with `-c "reset init" -c "targets rp2350.cm0"
   -c "arm semihosting enable" -c "resume"` for `INTERACTIVE_SHELL=OFF` ARM tests.
   Live status can also be read non-intrusively via `mdw` on `ARCHSEL_STATUS`
   (`0x4012015C`) or `UART0` registers (`0x40070018..30`).

*Codebase involved:*

- `run.sh` of the wider tree (`mmu/tlb_smmu/tests/rp2350-unix-lite/run.sh`; OpenOCD scripts)
- test harness via semihosting
- `ARCHSEL_STATUS`/UART mentions in docs and platform code
- test shell `tests/rp2350-unix-mixt/test-shell.py`

*Explanation: Automated test runs keep the target under OpenOCD with semihosting enabled instead of letting it reset freely, so the test can exit/report through the debugger. Engineers can also inspect architecture-switch status or UART state by reading memory-mapped registers over SWD without stopping or modifying firmware.*

## 5.3 Configuration & Building (Board Shell, Kernel & Userland Apps)

Everything builds with CMake. µOS++ IIIe SMP comes from
`scripts/clone-deps.sh`: it clones, once, only the packages the two roots use
from `github.com/dan-maio` into `build/xpacks/@micro-os-plus/`:
- the kernel `micro-os-plus-iii` (branch `smp-development-8.1`), which holds
  `cpu_online()`, the wake placement and the PSRAM, volatile and mutex fixes,
  with the local patches of `patches/micro-os-plus-iii/` (switch hooks, Core 1's
  `mscratch`, the weak C++ exception globals), applied at each build (the CMake configure runs `clone-deps.sh`);
- `micro-os-plus-iii-cortexm` and `-riscv` (branch `smp-development-8.1`,
  with `patches/micro-os-plus-iii-cortexm/` and `-riscv/`), and
  `-devices-rp2xxx` (branch `smp`, no 8.1 branch);
- SCL (`SCL-shared-new`, branch `master`) into `build/xpacks/@dan-maio/`, with
  `patches/SCL-shared-new/` and, for its `common-elf-reader` submodule,
  `patches/elf32_read_parse-new/` (on SCL's `master` since 30 December
  2026: those two are history, not applied). History (mmu-pico2, no longer used here): kernel `smp-2026-11-27`, ports `smp`, all patches upstream (`patches.md`).

The compilers and OpenOCD are xPacks, pinned in `package.json`: Arm GCC
`15.2.1-1.1.1`, RISC-V GCC `15.2.0-1.1` and OpenOCD `0.12.0-7.1`. `xpm
install` links them into `xpacks/.bin/`, so the project has no
machine-specific paths. One preset per root selects the toolchain and the
build folder, with `xpacks/.bin` first in `PATH`:

```sh
cmake --preset arm   && cmake --build --preset arm     # build/arm/rp2350-unix-lite.elf
cmake --preset riscv && cmake --build --preset riscv   # build/riscv/rp2350-unix-mixt-rv.elf
```

`shell.sh` runs these commands itself. The options are CMake cache variables,
given with `-D` at configure time. Changing one reconfigures the root's
folder, and CMake recompiles only what the change affects:

*Codebase involved:*

- `package.json` (xPack tools)
- `scripts/clone-deps.sh`
- `patches/micro-os-plus-iii/`
- `CMakeLists.txt`
- `CMakePresets.json`
- `cmake/toolchains/`
- `shell.sh`

*Explanation: One CMake configure + build per root, with `-D` options, drives the µOS++ packages, the library, the guest supervisor, the apps, the seeding pack and the final OS ELF. `shell.sh` runs it with the selected options.*

| Option (`-D`) | Default | Effect |
|---------------|------------------|-------------------------------------------------------------------|
| `SYS_KHZ` | `250000` | RP2350 system clock (`250 MHz`); no PSRAM QMI tuning on Pico 2 |
| `SD_PIO_SDIO` | `OFF` | rejected when `ON` on standard Pico 2: external microSD is SPI0 GPIO16-19 only |
| `SD_SPI_MHZ` | `12` | microSD bus clock (12 MHz validated on Pico 2) |
| `INTERACTIVE_SHELL` | `ON` (presets, `shell.sh`) | `ON` = lean Pico 2 boot enters the interactive shell; `OFF` = the short boot self-test, then exit (no shell) |
| `frames_kb`, `frames_min_kb` (`os_config.json`, not `-D`) | `64`, `64` | Shared SRAM arena (floor `64 KB` = 16 × 4 KB frames; pool adds to it) |
| `UNIX_SWAP_KIND` (a `main.cpp` macro, set through `EXTRA_DEFS`; not a cache variable) | `TLB_SWAP_TIERED` (falls back to SD) | On Pico 2 no PSRAM exists, so swap is the 1 GB microSD partition (or none if Partition 2 is absent) |

*Codebase involved:*

- `PICO2_SYS_CLK_KHZ=${SYS_KHZ}` in `cmake/board-rp2350-*.cmake`
- board clock/PSRAM initialization in the µOS++ board sources (`clocks.cpp`, `psram.cpp`)
- `backend_memory.c` QMI tuning

*Explanation: This sets the CPU/system frequency used for clock dividers and timing; PSRAM/QMI setup is compiled out on Pico 2.*

*Codebase involved:*

- `SD_PIO_SDIO` option, used in `tlb_smmu/CMakeLists.txt`
- compile selection between `backend_sdcard.cpp` and `backend_sdio_pio.cpp`
- `uos_smp.h`/port initialization
- `shell.sh --spi/--sdio`

*Explanation: On Pico 2 the external microSD adapter is SPI0 GPIO16-19 only; the PIO 4-bit SDIO mode is rejected.*

*Codebase involved:*

- `SD_SPI_MHZ` option, used in `tlb_smmu/CMakeLists.txt`
- `backend_sdcard.cpp`/`backend_sdio_pio.cpp` clock divider calculation
- `shell.sh --sd-mhz`

*Explanation: Chooses the SD clock divisor. Changing it reconfigures the root's build folder, and CMake recompiles the files it affects.*

*Codebase involved:*

- `INTERACTIVE_SHELL` option in `CMakeLists.txt`
- `main.cpp` self-test and shell loop
- `mmu/tlb_smmu/tests/rp2350-unix-lite/run.sh` (wider tree)
- `test-shell.py`

*Explanation: On the upstream PSRAM build, interactive mode ran the built-in self-test before entering the command shell, and non-interactive mode ran the automated test path via semihosting. On this Pico 2 port `PICO2_NO_PSRAM=1` runs a short boot self-test instead of the full one (`bigcpp` and `exec -l` included): interactive mode then enters the shell, and non-interactive mode exits.*

*Codebase involved:*

- `frames_kb` in `os_config.json` (`cmake/os-config.cmake`)
- `s_sram[(FRAMES_KB + SRAM_POOL_KB) << 10]` in `main.cpp`, `tlb_frames_lend` in `tlb_core.c`
- `TLB_MAX_FRAMES`/frame arena config in `tlb_smmu.h` and ports
- Clock-LRU in `tlb_core.c`

*Explanation: Sets the shared SRAM arena size. The TLB keeps at least `frames_min_kb` = 64 KB (16 × 4 KB frames) and lends the rest to the process pool; the 224/192 KB Pico 2 and 224/192 KB WeAct `s_sram` storage is 56/48 frames (Pico 2) and 56/48 frames (WeAct) when the pool is empty.*

*Codebase involved:*

- `tlb_swap_kind_t` (`TLB_SWAP_NONE/PSRAM/SDCARD/TIERED`) in `tlb_smmu/include/tlb_smmu/uos_smp.h`
- `backend_tiered.c`
- configuration in `rp2350_uos_smp.cpp`/`rp2350_uos_smp_rv.cpp` and `main.cpp`

*Explanation: Selects the swap backend configuration (none, PSRAM, SD card or tiered). On Pico 2 no PSRAM exists, so the tiered default falls back to the SD card or no swap if Partition 2 is absent.*

**What one root build compiles (µOS++-style INTERFACE libraries):**

1. **µOS++ IIIe SMP:** `micro-os-plus::iii` (the kernel), plus
   `micro-os-plus::cortexm-rp2350` and `micro-os-plus::soc-rp2350` (ARM root)
   or `micro-os-plus::riscv` (RISC-V root). The board target
   `micro-os-plus::board` is in `cmake/board-rp2350-arm.cmake` /
   `cmake/board-rp2350-riscv.cmake`. It holds the kernel's
   `tests/platforms/cortexm-pico2` / `riscv-pico2` files, the pins, the clock
   and the CPU flags.

*Codebase involved:*

- `CMakeLists.txt` (adds the clones in `build/xpacks/@micro-os-plus/`)
- `cmake/board-rp2350-arm.cmake`
- `cmake/board-rp2350-riscv.cmake`
- the packages' own `CMakeLists.txt`

*Explanation: The RTOS and the board support are the µOS++ packages' INTERFACE libraries. Their sources are compiled into the one image, with the image's flags.*

2. **MMU library `tlb-smmu::tlb-smmu`** (`tlb_smmu/CMakeLists.txt`): the
   sources for the root's ISA (`tlb_mpu.c` + `tlb_fault_m33.S`, or
   `tlb_pmp_rv.c`), plus the SD backend chosen by `SD_PIO_SDIO`. They are
   compiled into the image; there is no `.a`. The linker script finds their
   objects by path (`*/tlb_smmu/src/*`) and puts that code in SRAM.

*Codebase involved:*

- `tlb_smmu/CMakeLists.txt`
- sources under `tlb_smmu/src/`
- linker scripts `unix.ld` / `root-rv/unix_rv.ld`

*Explanation: The software-MMU library is an INTERFACE library too. The SD mode only changes which backend file it lists, so CMake recompiles what that affects.*

3. **Opposite-ISA guest supervisor:** compiles `rv_sup.bin` (with
   `riscv-none-elf-gcc`, for ARM root) or `arm_sup.bin` (with
   `arm-none-eabi-gcc`, for RISC-V root) and embeds it as a C array.

*Codebase involved:*

- `cmake/guest-apps.cmake` (builds `rv_sup.bin` from `tests/rp2350-unix-lite/rv_sup/`, or `arm_sup.bin` from `tests/rp2350-unix-mixt/arm_sup/`)
- generated header arrays consumed by `main.cpp`

*Explanation: The build always produces the small monitor for the other architecture and converts its raw binary into a C array included in the OS image, so the kernel can copy it into SRAM when it needs to switch Core 1.*

4. **The apps:** `cmake/guest-apps.cmake` (`app_elf()`) builds libunix for
   both ISAs, then every app of `apps/`, `apps_rv/`, `solver/` and
   `tests/rp2350-unix-mixt/` into a relocatable `.ELF` (a seeded app file may be at most the app store size: 1 MB on Pico 2, 12 MB on WeAct; the kernel image must fit below the store).
   Then `cmake/seed-apps.py` packs them into `build/<root>/gen/seed_apps.h`
   (`seed_apps_rv.h` for the RISC-V root), so the board seeds FAT32
   Partition 1 at boot. Only the apps chosen with `APPS` / `EXTRA_APPS` are
   built in (default `all`: 64 files = built-in apps, mat solvers, library test apps and `.lib` fixtures).

*Codebase involved:*

- app sources `tests/rp2350-unix-lite/apps/`, `apps_rv/`, `tests/rp2350-unix-mixt/`
- libunix `tests/rp2350-unix-lite/libunix/`
- the section-merging script `apps/app_elf.ld`
- `cmake/guest-apps.cmake` (`app_elf()`, `sup_bin()`)
- `cmake/seed-apps.py`
- seed loader in `main.cpp`/`fat32.cpp`

*Explanation: The build compiles the apps for their ISA as relocatable ELF objects (`gcc -r`), with libunix, and generates a C header that embeds them in the OS image. At boot the OS writes them into the FAT32 filesystem.*

5. **Board OS & shell ELF:** compiles `main.cpp` and `fat32.cpp` together
   with the libraries above. The result is `build/arm/rp2350-unix-lite.elf`
   (ARM root) or `build/riscv/rp2350-unix-mixt-rv.elf` (RISC-V root).

*Codebase involved:*

- `CMakeLists.txt` (`add_executable`, flags, link options)
- `tests/rp2350-unix-lite/main.cpp`
- `fat32.cpp`
- linker scripts `unix.ld` / `root-rv/unix_rv.ld`

*Explanation: Finally the OS source, the filesystem driver, the RTOS sources and the software-MMU library are linked into the bootable ELF for the selected root architecture.*

**Standalone app iteration without reflashing:** once the board shell is
running, you only rebuild your app (Section 6.4) and upload its `.ELF` live
over UART0 with `./shell.sh --push myapp-arm.elf`, then run `exec myapp-arm.elf`
immediately in the shell.

*Codebase involved:*

- `shell.sh --push`
- `xfer.py` upload protocol (CRC32)
- shell `rx`/`exec` handlers in `main.cpp`
- FAT32 file writes in `fat32.cpp`

*Explanation: App development does not require rebuilding or flashing the OS: build the app's `.ELF`, push it into FAT32 via the serial link, and launch it from the existing shell.*

## 5.4 Board OS / Shell Linker Scripts (`unix.ld` & `unix_rv.ld`)

Both roots (`rp2350-unix-lite/unix.ld` for ARM, `root-rv/unix_rv.ld` for
RISC-V) declare **three** `MEMORY` regions instead of the usual two, adding a
`256M` virtual region (`VRAM`) and reserving top SRAM for the opposite-ISA
guest supervisor + `0x2007F000` mailbox:

*Codebase involved:*

- `tests/rp2350-unix-lite/unix.ld`
- `tests/rp2350-unix-mixt/root-rv/unix_rv.ld`
- mailbox/supervisor symbols in `shared/guest_bridge.h`
- `rv_bridge.h`

*Explanation: Beyond Flash and SRAM, the linker scripts define a 256 MB virtual-memory output region (the software MMU uses its first 32 MB) so large globals can be placed there, and they shrink the usable RAM region to leave room at the top of SRAM for the guest supervisor, shared RPC mailbox, and stack.*

```ld
/* ARM root (unix.ld) — RISC-V root (unix_rv.ld) differs only in sizes */
MEMORY {
  FLASH (rx)  : ORIGIN = 0x10000000, LENGTH = __os_flash_len /* 4M Pico 2, 16M WeAct */
  RAM   (rwx) : ORIGIN = 0x20000000, LENGTH = 496K /* RV32 root: 488K */
  VRAM  (rw)  : ORIGIN = 0x60000000, LENGTH = 256M /* the 32 MB window is in it */
}

SECTIONS {
  .text : ALIGN(4) {
    KEEP(*(.vectors)) KEEP(*(.embedded_block))      /* IMAGE_DEF      */
    *(EXCLUDE_FILE(*/tlb_smmu/src/*) .text*)       /* cold code->XIP */
    *(.rodata*)                                     /* + seed_apps.h  */
  } > FLASH

  /* Hot trap/Soft-TLB engine & .psram_ram copied to 0-wait SRAM!     */
  .data : ALIGN(4) {
    __data_start__ = .;
    *(.data*) *(.sram_text*) *(.psram_ram)
    */tlb_smmu/src/*(.text .text.*)                 /* hot MMU in RAM */
    __data_end__ = .;
  } > RAM AT > FLASH

  .bss  : ALIGN(4)  { *(.bss*) *(COMMON) } > RAM
  .heap (NOLOAD)    : ALIGN(8) { . += 0x8000; } > RAM /* 32 KB SRAM   */
  .stack (NOLOAD)   : ALIGN(8) { . += 0x2000; } > RAM /* RV32: 2x8 KB */

  /* Virtual memory sections: 4 KB aligned, 0 bytes of SRAM at boot!  */
  .vram_data : ALIGN(4096) { *(.vram_data*) } > VRAM AT > FLASH
  .vram_bss (NOLOAD) : ALIGN(4096) {
    __vram_bss_start__ = .;
    *(.vram_bss*)                                   /* e.g. 1 MiB!   */
    __vram_bss_end__ = .;
  } > VRAM
}
```

*Codebase involved:*

- `unix.ld`
- `unix_rv.ld`
- memory geometry also summarized in `tlb_smmu.h` and `docs/TLB-SMMU-MIXT.md`

*Explanation: The memory map matches the RP2350A: 4 MB Flash at its XIP base, SRAM at 0x20000000 with the guest supervisor/mailbox reserved at the top, and a 32 MB virtual window at 0x60000000.*

*Codebase involved:*

- `unix.ld`/`unix_rv.ld` `.text`/`.rodata` sections
- `main.cpp` embedded seed app arrays
- RISC-V `image-def.S`

*Explanation: Boot vectors and the RP2350 image-definition block go into Flash, while ordinary cold code stays in Flash for XIP and hot software-MMU code is excluded so it can be placed separately in RAM. Read-only data, including seeded apps, also lives in Flash.*

*Codebase involved:*

- `unix.ld`/`unix_rv.ld` `.data` section and startup copy code in UOS startup/psram init (`psram.cpp`)
- `tlb_smmu/src/tlb_core.c`
- `tlb_emulate.c`
- `backend_memory.c`
- `mat-arm`/fault timing notes in `mmu/docs/TLB-SMMU.md`

*Explanation: Initialized data is stored in Flash but copied to SRAM at startup. The hot trap handler and soft-TLB code are deliberately linked into this copied region so they execute without Flash XIP latency.*

*Codebase involved:*

- `unix.ld`/`unix_rv.ld`
- `rp2350_uos_smp.cpp` / `rp2350_uos_smp_rv.cpp` (heap/new routing); app stacks in `unix_abi.h` / `main.cpp`

*Explanation: Zero-initialized kernel data goes in SRAM, and small explicit heap/stack regions are reserved. Tiny stack/heap sizes reinforce that large app/kernel allocations must live in virtual memory rather than SRAM.*

*Codebase involved:*

- `.vram_data`, `.vram_bss` sections — `tests/rp2350-unix-lite/unix.ld`, `tests/rp2350-unix-mixt/root-rv/unix_rv.ld`
- `TLB_VRAM_BSS`, `TLB_VRAM_DATA` macros — `tlb_smmu/include/tlb_smmu/posix.h`
- `tlb_uos_smp_init()` registration — `tlb_smmu/src/ports/rp2350_uos_smp.cpp`, `rp2350_uos_smp_rv.cpp`
- `vtest` — `tests/rp2350-unix-lite/main.cpp`

*Explanation: Global data assigned to virtual-memory sections is page-aligned in the 0x60000000 region. `.vram_data` has Flash initial contents to copy in; `.vram_bss` is NOLOAD, meaning the binary stores no zero bytes and the OS register the range as demand-zero at boot.*

**Why each piece matters:**

- **`.embedded_block` in `FLASH`:** carries the RP2350 `IMAGE_DEF` block telling
  the boot ROM whether to start both cores as Arm Cortex-M33 or Hazard3 RISC-V.

*Codebase involved:*

- `unix.ld` / `unix_rv.ld` (`KEEP(*(.embedded_block))`); UOS RISC-V `image-def.S` / build definitions; `cmake/board-rp2350-*.cmake`

*Explanation: The RP2350 boot ROM reads a small metadata block at the start of the image to choose CPU architecture and boot behavior before running any code. Keeping it in Flash ensures the ROM can find it.*

- **Top-of-SRAM reservation:** on the ARM root `RAM` stops at `496K`
  (`0x2007C000`); the next 16 KB (`0x2007C000`–`0x20080000`) hold `rv_sup.bin`
  (8 KB), the mailbox and stack. On the RISC-V root `RAM` stops at `488K`
  (`0x2007A000`); the next 24 KB hold `arm_sup.bin` (20 KB), the mailbox and
  stack. The final 8 KB of the 520 KB SRAM (`0x20080000`–`0x20081FFF`) is not
  referenced by either kernel linker script.

*Codebase involved:*

- `unix.ld` (496K) and `unix_rv.ld` (488K)
- `rv_sup/rv_sup.ld`
- `arm_sup/arm_sup.ld` (load addresses 0x2007C000/0x2007A000)
- `shared/guest_bridge.h` (`GUEST_BRIDGE` at 0x2007F000)

*Explanation: The linker’s RAM limit ends before the reserved top-of-SRAM region so ordinary kernel allocations can never overwrite the guest supervisor image, RPC mailbox, or its stack. Arm root needs less space because the RISC-V supervisor is smaller than the Arm one.*

- **Hot `libtlb_smmu` in `RAM AT > FLASH`:** `EXCLUDE_FILE` moves
  `libtlb_smmu`'s fault handler and Soft-TLB into zero-wait-state SRAM for
  `~2.12 µs` TLB hits. On upstream PSRAM boards `.psram_ram` also keeps
  `psram::init()` in SRAM; on Pico 2 that code is compiled out and on RISC-V
  the `.data.amo`/`.bss.amo` objects fold into `.data`/`.bss`.

*Codebase involved:*

- linker scripts `EXCLUDE_FILE`/section placement
- `unix.ld` / `unix_rv.ld` (`EXCLUDE_FILE`, section placement); `tlb_smmu/src/` fault/TLB code (objects selected by `*/tlb_smmu/src/*`); `.psram_ram` sources in the µOS++ board `psram.cpp`

*Explanation: Time-critical fault-handling code is executed from SRAM to avoid Flash cache latency. PSRAM/QMI initialization is compiled out on Pico 2.*

- **`.vram_bss (NOLOAD) > VRAM`:** marks multi-megabyte virtual globals
  (`TLB_VRAM_BSS`, e.g. `1 MiB` in `vtest`) so OpenOCD never flashes 1 MiB of
  zeroes; at boot `tlb_uos_smp_init()` registers `[__vram_bss_start__ ..
  __vram_bss_end__]` as demand-zero virtual memory (`0 B` SRAM until touched).

*Codebase involved:*

- `__vram_bss_start__`, `__vram_bss_end__` linker symbols — `tests/rp2350-unix-lite/unix.ld`, `tests/rp2350-unix-mixt/root-rv/unix_rv.ld`
- `tlb_uos_smp_init()` — `tlb_smmu/src/ports/rp2350_uos_smp.cpp`, `rp2350_uos_smp_rv.cpp`
- `tlb_mmap()` — `tlb_smmu/src/tlb_vma.c`
- `vtest` — `tests/rp2350-unix-lite/main.cpp`

*Explanation: A huge zero-initialized array costs no Flash image bytes and no SRAM upfront; the OS maps its virtual range as anonymous demand-zero pages, allocating SRAM only when the program first touches each page.*

- **`.heap`:** 32 KB on ARM / remaining SRAM on RISC-V; serves small RTOS/C++ objects; large `new[]` is routed to VRAM.
  `>= 8 KB` from `new[]` is routed automatically to `VRAM` by the hybrid
  `pmr::memory_resource`.

*Codebase involved:*

- linker `.heap`
- port hybrid memory resource/new/delete overrides in `rp2350_uos_smp.cpp`/`rp2350_uos_smp_rv.cpp`
- `tlb_vmalloc`/`tlb_vmalloc_global` in `tlb_vma.c`

*Explanation: The SRAM heap is kept small. Small objects need low latency and fit there; large allocations are redirected through the software MMU to virtual memory so they can spill to SD rather than exhausting SRAM.*

# 6. Userland App Development (`.ELF` apps, ARM & RISC-V)

## 6.1 The App File & Rules

Every app on FAT32 Partition 1 is an **`.ELF` file**: the relocatable object
the compiler makes with `-r` (`ET_REL`), with no packer and no host tool. At
`exec`, the OS:

- on the active **streamed Flash cache** path opens it as a FAT `byte_source`
  and stream-links code/exports directly into the profile's Flash app-store
  extent via SCL patch 0007; writable globals go to a block of the 24 KB
  SRAM cache-globals region and heap + main stack to the shared SRAM pool;
  the file is never read whole into RAM;
- runs it natively if its `e_machine` is the root's ISA, else as a guest on
  Core 1 — the app source does not need to know which root is booted;
- resolves its imports by name and applies its relocations (SCL's
  `scl::reloc`; ARM `SHT_REL`, RISC-V `SHT_RELA`); the streamed cache path
  links needed `.lib` files and `.unix_share` fixed-VA units;
- calls `app_entry (sys, arg)`: libunix's `crt0` keeps `sys` and calls
  `main (argc, argv)`. The value `main` returns is the exit code.

The version-2 28-byte `.unix_needs` record (`UNIX_APP_NEEDS` in libunix)
holds magic/version, stack, heap, thread_stack, flags (0) and a reserved
field (version 1 is accepted).

*Codebase involved:*

- `tests/rp2350-unix-lite/main.cpp` (`proc_spawn`, `cache_build`, `elf_needs`, `proc_slot_t`)
- SCL `scl::reloc` (`build/xpacks/@dan-maio/SCL-shared-new`, patches 0001–0007 including streamed `measure_split_set_no_init` / `load_split_set_stream_no_init`)
- `tests/rp2350-unix-lite/libunix/crt0.c`, `tests/rp2350-unix-lite/unix_abi.h`

*Explanation: The app file is what the compiler produces: sections, symbols and relocations, not yet at an address. On the active no-PSRAM streamed cache path the OS opens it as a FAT byte source, stream-links code and exports into a Flash app-store extent (SCL patch 0007), and keeps only writable globals in the 24 KB SRAM cache-globals region.*

**Stacks & float:** 8 KB main stack, 4 KB heap and 2 KB for a native app's
optional second thread on Pico 2 (an app can ask for other sizes with
`UNIX_APP_NEEDS`; `mat` declares a 16 KB stack). Arm apps use the hardware
single-precision FPU (`-mfloat-abi=hard -mfpu=fpv5-sp-d16`); Hazard3 has no
FPU, so RISC-V apps link libgcc's soft float into the app (`-lgcc`).

*Codebase involved:*

- `proc_slot_t` (`stack_lo`, `stack_sz`, `tstack`), `elf_needs`, `sys_thread_create` in `main.cpp`
- `tests/rp2350-unix-mixt/elf-app.mk` (`ARM_FLAGS`, `RV_LIBS`)

*Explanation: Each app has its own stacks in the SRAM pool. Floating point is done in hardware on Cortex-M33 and by library routines on Hazard3; those routines are inside each RISC-V app, so the same file runs on both roots.*

**C++:** apps of both ISAs may use global objects, `new` / `delete`,
exceptions and RTTI. The runtime is not in the app. It is in the OS of
each root for native apps, in `arm_sup` for ARM guests on the RISC-V root
(100 exported names, `arm_sup_exports.h`) and in `rv_sup` for RISC-V
guests on the ARM root (85 names, `rv_sup_exports.h`; its libsupc++ and
unwinder run from flash at `0x102F0000`). RISC-V unwinds with DWARF frame
tables: RISC-V code built with exceptions links the toolchain's
crtbegin/crtend, which register the module's tables at start.

*Codebase involved:*

- the native runtime and export table (both roots): `main.cpp` (`ELF_NATIVE_RT`, `g_app_exports`, `APP_RT_SYMBOLS`; RISC-V root: `os_eh_frames_init`, `app_register_frame_info`)
- the ARM guests' runtime: `tests/rp2350-unix-mixt/arm_sup/arm_rt.c`, `arm_exports.c`, `shared/arm_sup_exports.h`
- the RISC-V guests' runtime: `tests/rp2350-unix-lite/rv_sup/rv_rt.c`, `rv_exports.c`, `rv_sup.ld` (SRAM and flash parts), `shared/rv_sup_exports.h`
- examples `tests/rp2350-unix-mixt/cppdemo/`, `cppeh/`
- design: `docs/cpp_apps_design.md`, `docs/elf_combinations.md`

*Explanation: The C++ support code (memory allocation, exception unwinding, type information) lives once in the system; each app only names the functions it needs, and the loader connects those names to the system's code. For a guest this code sits in the guest supervisor on Core 1, since the app runs there: `arm_sup` for ARM apps, `rv_sup` for RISC-V apps. RISC-V describes how to unwind each function in DWARF tables, which each module hands to the one unwinder when it starts.*

## 6.2 How an App Is Built (`elf-app.mk`, `apps/app_elf.ld`)

`tests/rp2350-unix-mixt/elf-app.mk` holds the tools and the flags of both
ISAs; CMake builds the built-in apps the same way. The main points:

| | ARM | RISC-V |
|---|---|---|
| CPU flags | `-mcpu=cortex-m33 -mthumb -mfloat-abi=hard -mfpu=fpv5-sp-d16 -mlong-calls` | `-march=rv32imc_zicsr_zifencei_zba_zbb_zbs -mabi=ilp32 -mcmodel=medany -mno-relax -msmall-data-limit=0` |
| link | `-r -nostdlib -Wl,--force-group-allocation -T apps/app_elf.ld` + libunix-arm | same + libunix-rv + `-lgcc` |
| after | `objcopy --strip-unneeded` | same |

- **`-fno-pic`, `-r`:** plain code with relocations; the OS fixes the
  addresses when it places the app, so there is no GOT and no PLT.
- **`-mlong-calls`** (ARM): an imported function is reached through a
  literal word, at any address.
- **`-mno-relax`** (RISC-V): the loader does not shrink code like a linker.
- **`apps/app_elf.ld`** merges the sections into a few (SCL loads at most 64
  per object, and C++ makes one per inline function), puts RISC-V's
  small-data sections into `.data` / `.bss` (apps do not own `gp`) and drops
  `.eh_frame`; `apps/app_elf_eh.ld` keeps it, for RISC-V code built with
  exceptions.
- **libunix** calls the OS only through `sys`, so a C app imports nothing.

*Codebase involved:*

- `tests/rp2350-unix-mixt/elf-app.mk`
- `tests/rp2350-unix-lite/apps/app_elf.ld`, `app_elf_eh.ld`
- `cmake/guest-apps.cmake` (`app_elf()`)
- `tests/rp2350-unix-lite/libunix/` (`Makefile`, `crt0.c`, `stdio.c`, `string.c`, `sys.c`)

*Explanation: A partial link (`-r`) gathers the app's code and libunix into one object without choosing addresses. The flags keep that object simple for the board's loader: no position-independent tricks, no linker-style code shrinking, and few enough sections. Because libunix reaches the OS only through the table it is given at start, a plain C app needs nothing else from the system.*

## 6.3 The 30-Entry System-Call ABI (`unix_abi.h`)

| Category | Calls | Highlights |
|--------------------|--------------------------------|------------------------------------------------|
| Terminal | `puts`, `put_hex`, `put_dec`, `getc`, `getc_nonblock` | First call opens an on-demand `mux.py` window |
| Virtual memory | `mmap`, `munmap`, `mprotect`, `vmalloc`, `vfree` | Up to 27 MB private space at `0x60000000`, auto-freed on exit |
| Bulk VRAM copy | `vread(va, dst, len)`, `vwrite(va, src, len)` | Copies whole 4 KB tiles/rows between VRAM and stack in one call (1 page lookup per page instead of 1 trap per float) |
| Shared memory & atomics | `shm_open`, `shm_close`, `shm_unlink`, `atomic_add` | Coherent 1 MB `0x61F00000` IPC between Arm and RISC-V apps (under SIO spinlock 31) |
| Files, threads & control | `write_file`, `read_file`, `thread_create`/`join` (native), `getpid`/`getcpu`/`getasid`/`cycles`, `sleep_ms`, `yield`, `should_stop` | Check `should_stop()` for clean `kill`; yield/sleep in loops so guest apps share Core 1 cooperatively |
| Flash data files | `flash_map`, `flash_mmap`, `flash_mmap_rw` | Data files in the flash app store (WeAct; disabled on Pico 2): an XIP pointer, or a private read-only / copy-on-write VRAM view |

*Codebase involved:*

- `unix_api_t` and `unix_abi.h`
- syscall implementations and channel allocation in `main.cpp`
- host pane open/framing in `mux.py`
- apps use these through `sys->puts(...)` etc

*Explanation: Apps print text/numbers or read keyboard input through the syscall table rather than direct UART hardware. The first output/input call causes the host multiplexer to allocate a terminal pane for that process.*

*Codebase involved:*

- declarations in `unix_abi.h`
- libtlb_smmu APIs in `tlb_smmu/include/tlb_smmu/posix.h` and implementations `tlb_vma.c`
- per-process space/cleanup in `main.cpp`
- frame/swap reclamation in `tlb_core.c`

*Explanation: Apps can map anonymous pages, change protections, free mappings, and allocate/free blocks from their private virtual address space. When the process ends, the OS unmaps and reclaims its memory automatically.*

*Codebase involved:*

- `unix_api_t.vread`/`vwrite` in `unix_abi.h`
- implementations in `main.cpp` and guest proxy/supervisors (`arm_sup.c`, `rv_sup.c`)
- performance use in `solver/mat_arm.c`
- `mat_rv.c`
- page resolution in `tlb_core.c`

*Explanation: Instead of causing one protected-memory fault for every matrix element, an app asks the OS to copy a whole contiguous buffer in one syscall. The kernel resolves/walks each page endpoint and copies bytes efficiently.*

*Codebase involved:*

- declarations in `unix_abi.h`
- SHM implementation `tlb_shm.c`/`posix.h`
- atomic syscall and proxy in `main.cpp`
- `arm_sup.c`
- `rv_sup.c`
- `tlb_core.c`
- demo `apps/prod.c`+`cons.c`
- `apps_rv/prod_rv.c`+`cons_rv.c`
- `ipc_ring.h`

*Explanation: Apps can create named shared segments in the global window and call an atomic add that is serialized by the hardware SIO lock so Arm and RISC-V apps on different cores observe coherent updates.*

*Codebase involved:*

- declarations in `unix_abi.h`
- handlers and process/thread management in `main.cpp`
- guest cooperative schedulers in `arm_sup.c`/`rv_sup.c`
- file storage in `fat32.cpp`
- timers/DWT CYCCNT in startup/platform code

*Explanation: These syscalls let apps access FAT32 files, spawn/join threads when native SMP is available, query process/core/ASID/time, sleep or yield, and cooperatively notice kill requests so they exit cleanly. Guest apps on a single switched core must yield or sleep so the guest supervisor can schedule other apps and service the host.*

## 6.4 Build & Deploy a Custom App

```sh
cd tests/rp2350-unix-mixt/oper     # an example: one C++ source, both ISAs
make                               # oper-arm.elf (ARM) + oper-riscv.elf (RISC-V)
cd /home/dan/Downloads/PICO2/mmu-pico2
./shell.sh --push tests/rp2350-unix-mixt/oper/oper-arm.elf
./shell.sh --push tests/rp2350-unix-mixt/oper/oper-riscv.elf
# rp2350-arm:/# spawn oper-arm.elf oper-riscv.elf
```

*Codebase involved:*

- `tests/rp2350-unix-mixt/oper/` (`oper.cpp`, `Makefile`), `elf-app.mk`
- `shell.sh --push` → `xfer.py` push protocol
- board `rx` handler and `spawn` command in `main.cpp`
- FAT32 file write in `fat32.cpp`

*Explanation: `make` builds the same source twice, once per ISA, into two `.ELF` files. The host tool sends each over UART to the board's FAT32 filesystem; then the shell runs both at once, one natively and one as a guest on Core 1. A new app: copy the folder, rename, and change the source and the Makefile's names; step by step in `docs/new_app.md`.*

## 6.5 Seeded Apps and Libraries (64 files by default)

By default (`APPS=all`), every boot seeds these files onto FAT32 Partition 1:

- 14 built-in apps from `rp2350-unix-lite`: `hello`, `vmem`, `smp`, `prod`,
  `cons`, `quiet`, `case` for both ARM and RISC-V;
- `mat-arm.elf` / `mat-riscv.elf`: 1000×1000 float solvers (16 KB stack);
- `smp_mat_clean_arm.elf` / `smp_mat_clean_rv.elf` and `smp_mat_cpp_arm.elf` /
  `smp_mat_cpp_rv.elf`: two-thread parallel block solvers (N=1000, B=40;
  native root; 8 KB stack + 8 KB worker stack; the C and C++ versions also
  compile on Linux with threaded stdlib/pthreads);
- 16 shared-library test apps from `tests/rp2350-unix-mixt/libs`: `sa`, `sb`,
  `sh-cppsh`, `cb`, `shx`, `alt`, `myl-fmif-myl1-myl2`, `pc-prov-cons` for both ISAs;
- 26 `.lib` fixtures for both ISAs: `shp`, `shq`, `shc`, `cppsh`, `cbk`,
  `fmif`, `myl1`, `myl2`, `prov`, `cons`, `m`, `alt1`, `alt2`.

The upstream `--all` set (CALC, OPER, TPC, TPC-SPLIT, CPPDEMO, CPPEH, UOSAPI,
FMAP, BIG) is not seeded by default in the
no-PSRAM build; the default seed set is 64 files (14 built-in apps, 6
mat/smp_mat solvers, 2 `shm_cpp` apps, 16 shared-library test apps, 26 `.lib`
fixtures) plus README.TXT; `--all` adds `bigcpp` with its three
libraries for each ISA (76 files). Use `--apps` to choose a subset or
`--app` to add prebuilt files.

## 6.6 Shared Libraries (`.lib` files)

A library (`name-arm.lib`, `name-riscv.lib`) is built like an app, an ELF
relocatable object with libunix and libgcc linked in and made local, but
without crt0. Its defined globals are its exports, its undefined ones its
imports. Nothing is declared ahead of time:

- **Finding:** `exec` takes the app's imports that the OS (or the guest
  supervisor) doesn't give, and looks for them in the card's library files
  of the app's ISA; each library found brings its own imports, until
  nothing more is missing (at most 15 libraries per app). Links go every
  way: app → library, library → library, library → app.
- **Sharing:** on the no-PSRAM profiles the streamed flash cache links the
  app and its needed libraries into a flash extent;
  `.unix_share` self-contained units map fixed
  data VAs in the 4 MB shared-library window (`0x61B00000`–`0x61EFFFFF`). A
  library that imports from the app (a callback) stays with the app; a
  cycle of libraries is linked as one unit. The upstream PSRAM build shares
  units per process slot in flash.
- **Running:** the libraries' constructors run before the app's, a library
  after those it imports from; destructors in reverse at exit. C++
  exceptions cross libraries on both ISAs.
- **newlib:** `libc-arm.lib` and `libc-riscv.lib` are all of newlib-nano's
  libc, with system calls on libunix's API: an app built with crt0 and
  libgcc only gets `printf`, `fopen`, `strtod` and the rest from them.
- **Shell:** `lib ls` / `lib rm` list/remove flash-store library entries. Both
  no-PSRAM profiles cache raw `.lib` files in their app store (`FK_LIBFILE`:
  1 MB at `0x10300000` on `pico2`, 12 MB at `0x10400000` on `weact-rp2350`).

The fixtures (`tests/rp2350-unix-mixt/libs/`): a cycle (`c1`, `c2`,
`cpp3`), exceptions thrown in one library and caught in another (`cppeh`,
`ehx`), an ordinary shared library linked with two apps (`shp`, used by `sa` and
`sb`; upstream per-slot, app-linked on no-PSRAM), fixed-VA globally shared libraries (`shc`, used by `sb`, `cb` and
`shx`, and `cppsh`), one that calls back into its app (`cbk`), libm (`m-arm.lib`,
`m-riscv.lib`) and newlib. Details: `docs/libraries.md`.

*Codebase involved:*

- `tests/rp2350-unix-lite/main.cpp` (`lib_scan`, `app_link`, `unit_get`, `cache_build`, `cache_lookup`, `lib_hdr_t`, `cmd_lib`)
- SCL `load_split_set_no_init` / `load_split_set_stream_no_init` (patch 0007; `build/xpacks/@dan-maio/SCL-shared-new`)
- `tests/rp2350-unix-mixt/libs/` (`Makefile`, the fixtures, `libc/sys.c`)
- `docs/libraries.md`

*Explanation: A library is just more relocatable code. When an app starts, the OS looks at the names the app needs but nobody has given it, finds the library files that define them, and links them; on the upstream PSRAM build libraries used by several apps are linked once per process slot and kept in flash, so the next app in that slot only has to copy their initial variables; on the Pico 2 port the streamed flash cache links the app and its needed libraries into a flash extent (with SRAM cache globals). A library that calls back into one app must be linked with that app, since its code needs that app's addresses.*

# 7. Pico 2 Performance Notes

The Pico 2 port keeps the software-MMU optimizations that do not depend on
PSRAM:

- **32-entry ASID Soft-TLB + zero-IPI shootdown:** translation hits stay in
  zero-wait-state SRAM; the 32 MB window uses 48 SRAM 2 KB page tables
  (96 KB).
- **Bulk VRAM copy (`vread`/`vwrite`) + Arm hardware FPU:** one page lookup
  per tile/row instead of one trap per element.
- **Unpinned µOS++ SMP wake placement:** native threads run on both cores;
  guest apps use Core 1 after the live `ARCHSEL` switch.
- **No PSRAM fast swap tier:** only the shared SRAM arena frames and the raw
  microSD swap partition (SPI0 @ 12 MHz). Workloads larger than the resident
  SRAM working set go to SD; `mat-arm`/`mat-riscv` therefore run slower than
  on the upstream PSRAM board. `vtest` is reduced to 1 MiB, and the PIO
  4-bit SDIO option is rejected on the standard Pico 2 wiring.
- **Serial:** CMSIS-DAP probe serial at 115200; host tools bounce baud to
  reset the probe's UART ring buffer.

*Codebase involved:*

*Explanation: Without PSRAM, everything beyond the resident SRAM frames goes to the SD card; code stays in flash.*

The original upstream benchmark tables (PSRAM QMI 125 MHz, 56 MB/s DMA, 6.5
MB fast tier, PIO SDIO) remain in the upstream project; they do not apply
with `PICO2_NO_PSRAM=1`.

# 8. Further Reading in `docs/`

| Document | Focus |
|-------------------------|---------------------------------------------------------------------------|
| `mmu/docs/SOFTWARE-MMU.md` | Original Cortex-M33 fault-trap SMMU design, instruction decoder, and single-tier benchmarks |
| `mmu/docs/TLB-SMMU.md` | Full `libtlb_smmu` architecture: 2-level tables, 32-entry ASID Soft-TLB, POSIX VM/SHM API, SMP shootdown, and branch roadmap |
| `docs/TLB-SMMU-MIXT.md` | Complete plain-English handbook for `RP2350-UnixMixt`: ARM/RISC-V roots, `mux.py`, XV-Link probe notes, storage benchmarks, OpenOCD scripts, and writing apps |
| `mmu/docs/RP2350-PIZERO-SDSWAP.md` | microSD MBR Partition 1 (FAT32) + Partition 2 (1 GB swap) formatting and hardware wiring |
| `docs/new_app.md` | Writing, building and pushing an app: rules, `UNIX_APP_NEEDS` v2, the streamed flash code cache and data files |
| `docs/libraries.md` | Libraries: building them, finding and sharing them per slot, newlib, the fixtures |
| `docs/cpp_apps_design.md` | The C++ runtime of apps on both roots and in the guest supervisors |
| `docs/elf_combinations.md` | Every app/root combination (native, guest, C, C++) and what it needs |
| `docs/psram_flash_apps_design.md` | Design record: apps in PSRAM (upstream reference), and the active no-PSRAM flash/SRAM layouts |
| `docs/big_code_and_data.md` | Plain-English explanation: code and libraries in flash (from the SD card), big data in VMEM, the `bigcpp` test and its Pico 2 benchmarks |

*Codebase involved:*

- `mmu/smmu/` in the wider tree (older library: `src/smmu-core.c`, `smmu-emulate.c`, `smmu-mpu.c`; not part of this project)
- `tlb_smmu/src/tlb_emulate.c`
- `mmu/docs/SOFTWARE-MMU.md`

*Explanation: This is the earlier design document for the first Arm-only software MMU, explaining the trap approach, decoder, and baseline performance before the newer TLB/smp/heterogeneous features.*

*Codebase involved:*

- `tlb_smmu/src/`
- `tlb_smmu/include/tlb_smmu/`
- `mmu/docs/TLB-SMMU.md`

*Explanation: This is the reference manual for the current software-MMU library and its background-memory, TLB, API, and SMP coherency design.*

*Codebase involved:*

- `shell.sh`, `tests/rp2350-unix-mixt/` (`mux.py`, `term.py`, `xfer.py`, `root-rv/`, `arm_sup/`, `shared/`, `solver/`)
- `tests/rp2350-unix-lite/`
- `docs/TLB-SMMU-MIXT.md`

*Explanation: This is the user/developer handbook for the dual-root OS, host tools, storage tuning, flashing workflow, and app development.*

*Codebase involved:*

- see docs and tlb_smmu/

*Explanation: This covers the two-partition SD card layout and the standard Pico 2 SPI0 GPIO16-19 wiring. Codebase/scripts: `scripts/format-sdcard.sh`, `tlb_smmu/src/backends/backend_sdcard.cpp`, `tests/rp2350-unix-lite/fat32.cpp`.*

*Codebase involved:*

- `tests/rp2350-unix-mixt/bigcpp/`, `tests/rp2350-unix-lite/main.cpp` (`cache_build`, `bigcpp_selftest`)

*Explanation: The plain-English guide to where code and data live: code and libraries in flash (linked from the SD card at `exec`), big data in VMEM, with the `bigcpp` test and its Pico 2 timings.*

# 9. Glossary

- **`ARCHSEL`:** RP2350 register (`0x40120158`) that chooses whether each of the two CPU sockets boots as Arm Cortex-M33 (`0`) or Hazard3 RISC-V (`1`) at its next reset; live state is read from `ARCHSEL_STATUS` (`0x4012015C`).

*Codebase involved:*

- `main.cpp` (`kOtpArchsel`, `ARCHSEL_NATIVE`/`ARCHSEL_GUEST`, status reads)
- `shell.sh` OpenOCD writes
- docs

*Explanation: This hardware register controls the ISA each core boots into on reset; a status register reports the current selection.*

- **ASID (Address Space ID):** A 16-bit tag identifying a process's private virtual address space (`0` = global kernel/SHM, `1..65535` = private app). Lets both cores keep cached TLB entries across context switches without flushing.

*Codebase involved:*

- `tlb_space_t.asid`, address-space lifecycle APIs — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`
- `G.next_asid` — `tlb_smmu/src/tlb_core.c`
- global SHM ASID 0 — `tlb_smmu/src/tlb_shm.c`

*Explanation: An ASID is like a process label included in TLB tags and page-table ownership, so cached translations for one process cannot be mistaken for another after a thread switch.*

- **Clock-LRU:** The page-replacement algorithm that picks which resident SRAM arena frame to evict to swap when all frames are full, scanning frames in a ring and giving recently accessed pages a "second chance."

*Codebase involved:*

- `clock_hand`, frame metadata, eviction loop — `tlb_smmu/src/tlb_core.c` (state in `tlb_smmu/src/tlb_internal.h`)
- `TLB_PTE_ACCESSED`, `TLB_PTE_DIRTY` — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`

*Explanation: Pages have a referenced/accessed bit; the clock hand sweeps the resident arena frames, clearing bits and skipping recently used pages until it finds an unreferenced victim to evict.*

- **CMSIS-DAP probe (Raspberry Pi Debug Probe / XV-Link):** USB debug probe providing SWD flashing/debugging and a USB-to-UART serial bridge (`/dev/ttyACMx`). `shell.sh` uses only the Raspberry Pi Debug Probe (`2e8a:000c`): OpenOCD is pinned to it and the serial port is found via `/dev/serial/by-id/*Raspberry_Pi_Debug_Probe*`.

*Codebase involved:*

- `shell.sh` probe VID/PID and OpenOCD config
- host tools enumeration/auto-detect
- docs

*Explanation: One USB device provides both the debug interface OpenOCD uses and a virtual COM port for shell/terminal traffic.*

- **DMA (Direct Memory Access):** RP2350 hardware engine (`0x50000000`); the Pico 2 port does not use PSRAM DMA for swap (no PSRAM).

*Codebase involved:*

- `src/backends/backend_memory.c` (DMA CH0 registers, transfer and completion polling)
- `backend_tiered.c`

*Explanation: DMA is used by the upstream PSRAM backend; the Pico 2 no-PSRAM port copies SD swap pages through SPI0 in software.*

- **FAT32 (Partition 1):** Standard file-system partition on the microSD card storing the seeded `.ELF` apps, user files, and logs (`ls`, `cat`, `write`, `rm`, `--push`, `--pull`).

*Codebase involved:*

- `tests/rp2350-unix-lite/fat32.cpp`/`fat32.h`
- shell file commands and `rx`/`tx` in `main.cpp`
- host `xfer.py`/`shell.sh`
- partition layout in `backend_sdcard.cpp`/`backend_sdio_pio.cpp`

*Explanation: This is the ordinary filesystem partition where applications and user files live, separate from raw swap storage.*

- **Guest Supervisor:** A small resident monitor (`rv_sup.bin`, 6,140 B / 6.0 KB, `rv_sup_xip.bin` 38,320 B, or `arm_sup.bin`, ~20 KB (20,212 B `pico2` / 20,216 B WeAct) with the C++ runtime of ARM guests) loaded into top SRAM when Core 1 switches to the opposite ISA; it runs guest apps cooperatively and forwards their syscalls and VRAM traps through the shared `0x2007F000` mailbox.

*Codebase involved:*

- `tests/rp2350-unix-lite/rv_sup/` (`rv_sup.c`, `rv_entry.S`, `rv_sup.ld`, `rv_bridge.h`)
- `tests/rp2350-unix-mixt/arm_sup/` (`arm_sup.c`, `arm_entry.S`, `arm_sup.ld`)
- `shared/guest_bridge.h`
- host proxy in `main.cpp`

*Explanation: The guest supervisor is minimal firmware for the “other” ISA running on Core 1. It schedules guest apps, traps their virtual-memory accesses, and asks the host core’s OS to perform syscalls and page operations via shared-memory RPC.*

- **ISA (Instruction Set Architecture):** The machine-language "vocabulary" a CPU understands (its instructions, registers, and binary encoding). The RP2350 supports two different ISAs on the same silicon: **Arm Thumb-2** (Cortex-M33) and **RISC-V RV32** (Hazard3).

*Codebase involved:*

- Arm sources `apps/`
- `arm_sup/`
- `rp2350_uos_smp.cpp` vs RISC-V `apps_rv/`
- `rv_sup/`
- `rp2350_uos_smp_rv.cpp`
- toolchains: `cmake/toolchains/`, `CMakePresets.json`

*Explanation: ISA means which instruction encodings a core can execute. RP2350 hardware can be configured per core as Arm or RISC-V, which is why apps are built with the matching compiler/linker.*

- **L1 / L2 Page Tables:** Two-level virtual-to-physical translation hierarchy: a 1.5 KB L1 directory per space (in one 2 KB pool table) points to 2 KB L2 tables (48 tables = 96 KB in SRAM on Pico 2, allocated lazily on first touch), each mapping 1 MB (256 × 4 KB pages).

*Codebase involved:*

- `tlb_space_t.l1t->l2[]`, `tlb_l2_table_t`, `tlb_pte_t` — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`
- L2 pool/bitmap and page-table lookup — `tlb_smmu/src/tlb_core.c`
- the L1 entries (`tlb_l1_t`, `l1t`) — `tlb_smmu/src/tlb_core.c`, `tlb_smmu.h`

*Explanation: L1 stores pointers for 32 MB in 1 MB chunks; the L2 table for a chunk holds 256 8-byte PTEs for its 1 MB. L2 tables are created only when a page in that chunk is touched and come from the 96 KB SRAM L2 pool.*

- **MMU / SMMU:** Memory Management Unit / Software MMU. Because RP2350 lacks a hardware MMU, `libtlb_smmu` emulates one in software by trapping accesses to `0x60000000`–`0x61FFFFFF` and translating them in software.

*Codebase involved:*

- `tlb_smmu/include/tlb_smmu/tlb_smmu.h`
- `src/tlb_core.c`
- `tlb_emulate.c`/`tlb_emulate_rv.c`
- `tlb_mpu.c`/`tlb_pmp_rv.c`
- `tlb_fault_m33.S`
- older `smmu/` library

*Explanation: A normal MMU maps addresses in hardware; here the “SMMU” (software MMU) implements translation, permissions, paging, and caching through trap handlers and data structures in software.*

- **MPU / PMP:** Hardware memory-protection units on Arm Cortex-M33 (MPU) and Hazard3 RISC-V (PMP), used here as an invisible "tripwire" that traps every access inside the 32 MB virtual window.

*Codebase involved:*

- `src/tlb_mpu.c` (Arm PMSAv8 MPU setup)
- `src/tlb_pmp_rv.c` (RISC-V PMP entries)
- guest copies in `arm_sup.c`/`rv_sup.c`
- fault assembly `tlb_fault_m33.S`

*Explanation: Both ISAs have protection hardware that can block ranges. The software MMU deliberately blocks the whole virtual window so any access generates a fault into its handler, which performs the real emulated access.*

- **`mux` / `RS` & `US`:** Framed serial multiplexing mode (`mux on`) wrapping per-app terminal traffic in ASCII Record Separator (`0x1E`) and Unit Separator (`0x1F`) bytes so up to 8 app windows plus the root shell share one 115200 UART line cleanly.

*Codebase involved:*

- framing/mux code in `main.cpp`
- host `mux.py`/`term.py`
- shell `mux on|off` command

*Explanation: Control bytes delimit each channel’s output and input on the single UART, letting the host split one serial stream into separate terminal panes.*

- **`NOLOAD` / `.vram_bss`:** Linker-script section attribute placing multi-megabyte zero-initialized globals in the `0x60000000` virtual window without writing megabytes of zeroes into Flash or SRAM.

*Codebase involved:*

- `.vram_bss (NOLOAD) > VRAM` — `tests/rp2350-unix-lite/unix.ld`, `tests/rp2350-unix-mixt/root-rv/unix_rv.ld`
- `TLB_VRAM_BSS` macros — `tlb_smmu/include/tlb_smmu/posix.h`
- `tlb_uos_smp_init()` registration — `tlb_smmu/src/ports/rp2350_uos_smp.cpp`, `rp2350_uos_smp_rv.cpp`
- `vtest` — `tests/rp2350-unix-lite/main.cpp`

*Explanation: `NOLOAD` tells the linker/binary format not to store section contents in the image; the OS treats the address range as anonymous zero pages mapped on demand.*

- **OpenOCD & `RESCUE`:** Host flashing/debugging tool talking SWD through the probe. Passing `set RESCUE 1` triggers RP2350's hardware rescue reset so Arm debug ports are reachable even after running a RISC-V image.

*Codebase involved:*

- `shell.sh` OpenOCD commands (`set RESCUE 1`, `mww` ARCHSEL/PROC1, `program`, `reset run`)
- `mmu/tlb_smmu/tests/rp2350-unix-lite/run.sh` (wider tree) semihosting flow

*Explanation: OpenOCD programs/verifies Flash and can inspect the target over SWD. The rescue reset makes the chip halt in boot ROM before firmware can switch architectures, restoring debug access.*

- **ET_REL (relocatable ELF object):** What `gcc -r` produces: sections, symbols and relocations, not yet at a fixed address. Every app is one; on the no-PSRAM profiles the OS places it and its needed libraries in a streamed flash extent (SRAM globals cache) and fixes addresses at `exec`.

*Codebase involved:*

- `-r` in `tests/rp2350-unix-mixt/elf-app.mk` and `cmake/guest-apps.cmake`
- the loader: `app_link_stream` in `main.cpp`, SCL `scl::reloc`

*Explanation: A relocatable object lists every place in it that holds an address. The loader writes the real address there once it knows where the app sits, so the same file runs in any slot.*

- **PIO 4-bit SDIO:** Not supported on the standard Pico 2 wiring; the external microSD adapter uses SPI0 GPIO16-19 only (`--sdio` is rejected).

*Codebase involved:*

- `src/backends/backend_sdio_pio.cpp` (PIO0 program, pin mapping, CRC16, CMD/DAT handling)
- `shell.sh --sdio`
- CMake option `SD_PIO_SDIO`
- docs `mmu/docs/RP2350-PIZERO-SDSWAP.md`

*Explanation: On upstream boards the optional SD driver uses the RP2350 programmable I/O block to clock four data bits at once instead of SPI’s single data line, raising throughput. On standard Pico 2 the external adapter is SPI0 GPIO16-19 only and `--sdio`/`SD_PIO_SDIO=ON` is rejected.*

- **POSIX `mmap` / `shm`:** Unix-style virtual-memory API (`tlb_mmap`, `tlb_vmalloc`, `tlb_shm_open`) giving processes isolated 27 MB mappings plus a 1 MB named shared-memory region at `0x61F00000` coherent across Arm and RISC-V.

*Codebase involved:*

- `tlb_smmu/include/tlb_smmu/posix.h`
- `src/tlb_vma.c`
- `src/tlb_shm.c`
- `src/tlb_core.c`
- app syscall wrappers in `unix_abi.h`/`main.cpp`

*Explanation: The library exposes familiar memory-mapping and named shared-memory calls so processes get private isolated address spaces and a common coherent IPC region across both ISAs.*

- **PSRAM & QMI:** The Pico 2 and WeAct RP2350B profiles have **no PSRAM**; this build sets `PICO2_NO_PSRAM=1`, so QMI PSRAM bring-up and PSRAM L2/table/heap/swap use are compiled out. The streamed flash app cache and `.lib` cache remain active on both profiles.

*Codebase involved:*

- board PSRAM init (µOS++ board `psram.cpp`)
- `src/backends/backend_memory.c` QMI configuration and PSRAM backend
- pool/swap sizing in `tlb_core.c`/`uos_smp.h`
- docs

*Explanation: The Pico 2 and WeAct profiles have no external PSRAM. Their 48 page tables (48 × 2 KB = 96 KB) live in SRAM, the shared arena supplies TLB frames and the process pool, cached apps run from flash extents with globals in the 24 KB SRAM cache region, and swap uses the microSD partition.*

- **PTE (Page Table Entry):** An 8-byte record inside an L2 page table storing a 4 KB page's permissions, state (unmapped, resident in SRAM frame, or paged out to a swap slot), and backing location.

*Codebase involved:*

- `tlb_pte_t` and `TLB_PTE_*` flags — `tlb_smmu/include/tlb_smmu/tlb_smmu.h`
- interpretation/update — `tlb_smmu/src/tlb_core.c`, `tlb_smmu/src/tlb_vma.c`

*Explanation: Each page has a compact descriptor saying whether it is valid/present/swapped, readable/writable/dirty/accessed/CoW, and either which SRAM frame or which swap slot holds it.*

- **PTY (Pseudo-Terminal):** A virtual Linux terminal device (`/tmp/rp2350-root`, `/tmp/rp2350-tty1..N`) created by `mux.py --pty` so standard Linux terminal programs (`screen`, `tio`, `cat`) can attach to individual RP2350 apps.

*Codebase involved:*

- `tests/rp2350-unix-mixt/mux.py` (PTY mode/device creation and forwarding)
- `shell.sh --pty`
- `term.py`
- board framing in `main.cpp`

*Explanation: The host tool creates Linux pseudo-terminal nodes and bridges them to individual multiplexed serial channels, letting normal terminal software see each board app as a local terminal.*

- **`SET_LINE_CODING`:** USB CDC-ACM control request sent when serial baud/framing changes. Bouncing `9600 → 115200` on open forces Linux `cdc_acm` to send it, resetting XV-Link's internal 1 KB UART-RX ring buffer to 0-byte lag.

*Codebase involved:*

- host serial open functions in `mux.py`
- `term.py`
- `xfer.py`
- firmware pause in `main.cpp`
- docs

*Explanation: Changing baud briefly causes the host USB serial driver to send a configuration request to the probe, which resets the probe’s buffered serial receive state so boot output is not misaligned.*

- **SIO Spinlock:** RP2350 hardware atomic lock (`0xD0000100 + 4*n`) shared by both cores across both ISAs: lock 0 = µOS++ scheduler, lock 1 = UART0 console, lock 31 = `libtlb_smmu` page tables & cross-ISA atomics.

*Codebase involved:*

- `tlb_port_lock()`/`tlb_port_unlock()` in `rp2350_uos_smp.cpp`/`rp2350_uos_smp_rv.cpp` and `tlb_smmu/include/tlb_smmu/port.h`
- UART/mux locking and atomic syscall in `main.cpp`
- guest RPC/atomic proxy in supervisors
- SMP RTOS port uses lock 0

*Explanation: SIO spinlocks are hardware mutexes visible to both cores even when they run different ISAs. The project assigns lock 0 to the scheduler, lock 1 to serial framing/output, and lock 31 to page-table/TLB updates and cross-ISA shared-memory atomics.*

- **SMP & Unpinned Threads:** Symmetric Multi-Processing (µOS++ IIIe SMP): one shared ready list served by both cores. Every thread has affinity `0+1` (unpinned) and migrates freely; wake placement dispatches woken threads to idle peer cores via IPI.

*Codebase involved:*

- `rp2350_uos_smp.cpp`
- `rp2350_uos_smp_rv.cpp`
- `uos_smp.h`
- `OS_USE_SMP_SCHEDULER=1` in `CMakeLists.txt`
- test `smpapp.c`/`smpapp_rv.c`
- guest supervisors use cooperative scheduling on the switched core

*Explanation: Both cores share one scheduler and can run any thread. Threads are allowed on either core, and the kernel can send an inter-processor interrupt to wake the other core when work appears.*

- **Soft-TLB & Shootdown:** Per-core 32-entry 2-way SRAM translation cache (`~2.12 µs` hit). On unmap/evict/mprotect, the mutating core clears stale entries directly in both cores' SRAM TLBs under SIO spinlock 31 (**zero-IPI shootdown**).

*Codebase involved:*

- `tlb_set_t`/`tlb_entry_t` in `tlb_internal.h`
- `tlb_lookup_l`/`tlb_insert_l`/`tlb_shootdown_page_l`/`tlb_flush_asid_l` in `tlb_core.c`
- `tlb_munmap`/`tlb_mprotect` in `tlb_vma.c`
- ports lock hooks

*Explanation: The software TLB caches translations in fast SRAM; invalidation is performed by directly editing both cores’ SRAM arrays while holding the common lock, avoiding IPIs.*

- **SPI0:** RP2350 PL022 hardware SPI controller driving microSD at 12 MHz (default: `3.44 MB/s` read, zero reset quirks).

*Codebase involved:*

- `src/backends/backend_sdcard.cpp` (PL022 registers, command/data transfer)
- board pin/clock setup
- CMake option `SD_SPI_MHZ` default 12
- `shell.sh` default SPI mode

*Explanation: SPI0 is the built-in serial peripheral used for the default SD driver, chosen for stable operation at the configured bus speed.*

- **SWD (Serial Wire Debug):** Two-wire debug interface (`SWCLK`/`SWDIO`) used by OpenOCD for flashing, semihosting (`run.sh`), and live memory reads (`mdw`).

*Codebase involved:*

- `shell.sh` OpenOCD pipeline
- `mmu/tlb_smmu/tests/rp2350-unix-lite/run.sh` (wider tree) semihosting scripts
- docs

*Explanation: SWD is the physical JTAG-like debug link to the RP2350 used to halt, program/verify Flash, enable semihosting, and inspect registers/memory.*

- **VPN (Virtual Page Number):** Upper bits of a virtual address (`(va - 0x60000000) >> 12`), identifying one 4 KB page inside the 32 MB virtual window (`0..8191`, 13 bits).

*Codebase involved:*

- `tlb_set_index`/`tlb_make_tag` in `tlb_internal.h`
- address split in `tlb_core.c`/`tlb_emulate.c`
- geometry constants in `tlb_smmu.h`

*Explanation: The VPN is the page index within the 32 MB window after dividing by 4 KB (13 bits, 0..8191); within the 256-entry L1 directory its high 5 bits select one of 32 usable L1 entries, and its low 8 bits index the PTE inside the L2 table.*

- **`vread` / `vwrite`:** Bulk syscalls copying a whole block (e.g. a 4 KB matrix row/tile) between VRAM and stack in one call, avoiding per-element traps.

*Codebase involved:*

- declarations in `unix_abi.h`
- implementations in `main.cpp` and guest proxies `arm_sup.c`/`rv_sup.c`
- used by solver and app workloads

*Explanation: These syscalls resolve/copy many bytes per call instead of trapping once per accessed element, greatly reducing fault overhead for bulk data movement.*

- **XIP (Execute-In-Place):** Executing code directly from external QSPI Flash (`0x10000000`, via RP2350's XIP cache), keeping SRAM free for frames and apps.

*Codebase involved:*

- `FLASH` code placement in `unix.ld`/`unix_rv.ld`
- hot `libtlb_smmu`/`.psram_ram` in RAM
- XIP/board startup in platform/UOS RISC-V sources

*Explanation: Instead of copying all code to SRAM, the CPU runs code from Flash through a cache, saving precious SRAM for pages and apps; only hot MMU/trap routines are copied to SRAM.*
